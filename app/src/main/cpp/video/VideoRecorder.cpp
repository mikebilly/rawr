#include <sys/system_properties.h>
#include "video/VideoRecorder.h"
#include "video/VideoPathState.h"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <atomic>
#include <vector>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <sys/system_properties.h>
#include <optional>
#include <stdexcept>
#include <string>

#include "develop/render/RenderedStillTypes.h"
#include "raw_highlight/Coloropp.hpp"
#include "tonemap_video_linear.h"
#include "tonemap_video_rgb10a2.h"
#include "tonemap_video_rgba8.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerDiag.h"
#include "geometry/ImagePath.h"
#include "geometry/StabilizerTuning.h"
#include "camera/DigitalZoom.h"
#include "video/VideoOutput.h"
#include "vulkan/VulkanContext.h"
#include "color/FilmExposure.h"
namespace rawrcam::video {
bool VideoRecorder::stabilizerWarpPossible() const noexcept {
    const auto* demosaic = resources_.demosaic_.get();
    return demosaic && !(demosaic->resampled() && !demosaic->liveAtBase()) && (demosaic->sensorScale() == 1u || demosaic->sensorScale() == 2u);
}

int VideoRecorder::stabilizerReach(const VideoProcessingConfig& config, bool dcp) const noexcept {
    const auto* demosaic = resources_.demosaic_.get();
    if (!demosaic) return -1;
    // A recording that follows the zoom is built resampled and records its base area 1:1 while at 1x: before the
    // press that is where it will start (the viewfinder is not stabilised with a digital zoom on).
    const bool live = demosaic->liveZoom();
    if (demosaic->resampled() && !live) return 0;
    if (!live && demosaic->sensorScale() != 1u && demosaic->sensorScale() != 2u) return 0;
    const auto* fast = resources_.fast_.get();
    // The full processing path moves the crop in even steps only (record(): fastReason).
    if (!fast || !resources_.fastBake_) return 1;
    if (!(fast->half() ? demosaic->fastHalfGeometry() : demosaic->fastGeometry())) return 1;
    if (config.highlightEnabled || config.waveletDenoiseStrength > 0.0f) return 1;
    if (resources_.processingKey_.fccSteps != 0u || resources_.processingKey_.defringeStrength > 0.0f) return 1;
    if (dcp) return 1;
    if (film_ && !fast->filmAvailable()) return 1;
    if (!live && demosaic->sensorScale() != 1u) return 1;
    const bool level = rawrcam::geometry::stabilizerEngine().levelHorizon();
    if (!level && (rawrcam::geometry::stabilizerTuning().warpOff ||
                   rawrcam::geometry::stabilizerLightSteps().load(std::memory_order_relaxed)))
        return 1;
    const bool film = film_ != nullptr;
    const bool warp = film ? fast->filmWarpAvailable() : fast->warpAvailable();
    const bool turn = film ? fast->filmTurnAvailable() : fast->turnAvailable();
    return (warp || turn) ? 2 : 1;
}

// Rawr 17U fork (Dec 22): the fast pass while zoomed. Off with `adb shell setprop debug.rawr.fast_zoom 0` (the
// full path's Lanczos resample instead; the fast pass's samples are bilinear).
static bool fastZoomEnabled() {
    static std::atomic<uint32_t> calls{0};
    static std::atomic<bool> cached{true};
    if ((calls.fetch_add(1, std::memory_order_relaxed) % 120u) == 0u) {
        char value[PROP_VALUE_MAX]{};
        cached.store(!(__system_property_get("debug.rawr.fast_zoom", value) > 0 && value[0] == '0'),
                     std::memory_order_relaxed);
    }
    return cached.load(std::memory_order_relaxed);
}

// The zoom as a warp plan for the fast pass: every slice the same matrix diag(1/z, 1/z, 1) about the record area's
// centre (sensor pixels), so output pixel o samples c + (o - c) / z: the zoom window, filling the frame.
static VideoFastPath::Warp zoomOnlyWarp(const VideoDemosaic& demosaic, bool half) {
    VideoFastPath::Warp plan{};
    const auto& base = demosaic.baseRect();
    const float s = 1.0f / std::max(demosaic.liveZoomFactor(), 1.0f);
    const uint32_t sourceHeight = half ? 2u * demosaic.outputHeight() : demosaic.outputHeight();
    plan.active = true;
    plan.subpixel = true;
    plan.horizonLevelling = false;
    plan.scale = s;
    plan.centerX = float(base.x) + 0.5f * float(base.width);
    plan.centerY = float(base.y) + 0.5f * float(base.height);
    plan.focalPx = 1000.0f;  // cancels: the third row is (0, 0, 1)
    plan.invOutHeight = 1.0f / float(std::max(1u, sourceHeight));
    for (std::size_t k = 0; k < rawrcam::geometry::kStabilizerSlices; ++k) {
        plan.warpRows[k * 3u + 0] = {s, 0.0f, 0.0f, 0.0f};
        plan.warpRows[k * 3u + 1] = {0.0f, s, 0.0f, 0.0f};
        plan.warpRows[k * 3u + 2] = {0.0f, 0.0f, 1.0f, 0.0f};
    }
    // Same rule as the stabiliser's (Stabilizer.h kTightReach): every sample inside its tile, no ring needed.
    plan.tightTile = s * 15.5f <= 14.25f;
    return plan;
}

std::optional<VideoFastPath::Warp> VideoRecorder::computeStabilizerWarp(bool fastPathActive, bool filmFused) {
    using namespace rawrcam::geometry;
    auto& engine = stabilizerEngine();
    const auto& demosaic = *resources_.demosaic_;
    const auto timing = stabilizerLiveFrame().load();
    // A recording that follows the zoom is built resampled but at 1x records its base area 1:1, so it is stabilised
    // there; zoomed in it is not, and the OIS takes over again (StabilizerState.applied).
    if (!engine.enabled() || !(timing.focalPx > 0.0f) || (demosaic.resampled() && !demosaic.liveAtBase()) ||
        (demosaic.sensorScale() != 1u && demosaic.sensorScale() != 2u)) {
        smoothedLambda_ = 1.0f;
        smoothedRoomX_ = smoothedRoomY_ = smoothedRoomRoll_ = 0.0f;
        stabEnvNs_ = 0;
        lastValidMotion_ = {};
        engine.setRoom(0.0f, 0.0f, 0.0f);
        return std::nullopt;
    }
    const VideoKeptArea& keptArea = resources_.processingKey_.kept;
    const VideoKeptArea kept = keptArea.valid() ? keptArea
                                                : VideoKeptArea{0, 0, demosaic.rawWidth(), demosaic.rawHeight()};

    StabilizerGeometryInput geom{};
    geom.rawWidth = demosaic.rawWidth();
    geom.rawHeight = demosaic.rawHeight();
    geom.keptX = kept.x;
    geom.keptY = kept.y;
    geom.keptWidth = kept.width;
    geom.keptHeight = kept.height;
    geom.cropX = demosaic.cropX();
    geom.cropY = demosaic.cropY();
    geom.sourceWidth = demosaic.sourceWidth();
    geom.sourceHeight = demosaic.sourceHeight();
    // The 2x pass (1080p from the 4K crop) reads a source twice the output a side: the window is that source.
    if (fastPathActive && resources_.fast_ && resources_.fast_->half()) {
        geom.sourceWidth = demosaic.outputWidth() * 2u;
        geom.sourceHeight = demosaic.outputHeight() * 2u;
    }
    geom.outputWidth = demosaic.outputWidth();
    geom.outputHeight = demosaic.outputHeight();
    geom.sensorScale = demosaic.sensorScale();
    geom.resampled = demosaic.resampled() && !demosaic.liveAtBase();
    geom.warpShaderAvailable = fastPathActive && resources_.fast_ && resources_.fast_->warpAvailable();
    geom.turnShaderAvailable = fastPathActive && resources_.fast_ && resources_.fast_->turnAvailable();
    geom.levelHorizon = engine.levelHorizon();
    // Rawr 17U fork: the film's pass has its own warped and turned variants.
    if (filmFused) {
        geom.warpShaderAvailable = fastPathActive && resources_.fast_->filmWarpAvailable();
        geom.turnShaderAvailable = fastPathActive && resources_.fast_->filmTurnAvailable();
    }
    if ((stabilizerTuning().warpOff || stabilizerLightSteps().load(std::memory_order_relaxed)) && !geom.levelHorizon) {
        geom.warpShaderAvailable = false;
        geom.turnShaderAvailable = false;
    }
    engine.setHorizonRenderable(geom.turnShaderAvailable);
    geom.focalPx = timing.focalPx;
    geom.stabZoom = stabilizerZoomInUse(engine.stabZoom());
    // Fixed per recording (a switch mid-clip resets or snaps the stabiliser).
    const int64_t recording = output_.startedAtNs();
    if (recording != tuningRecording_) {
        tuningRecording_ = recording;
        lastValidMotion_ = {};  // never carry a correction over from the previous clip
        tuning_ = stabilizerTuning();
        engine.setLookaheadCap(int64_t(tuning_.lookaheadCapMs) * 1'000'000);
    }
    geom.wideRoll = tuning_.wideRoll;

    constexpr int32_t kApron = 8;
    const int32_t left = int32_t(geom.cropX) - int32_t(kept.x) - kApron;
    const int32_t right = int32_t(kept.x + kept.width) - int32_t(geom.cropX + geom.sourceWidth) - kApron;
    const int32_t top = int32_t(geom.cropY) - int32_t(kept.y) - kApron;
    const int32_t bottom = int32_t(kept.y + kept.height) - int32_t(geom.cropY + geom.sourceHeight) - kApron;
    const float marginX = float(std::max(0, std::min(left, right)));
    const float marginY = float(std::max(0, std::min(top, bottom)));

    auto query = timing.cropQuery(geom.cropY, geom.sourceHeight, geom.rawHeight,
                                  geom.levelHorizon && geom.turnShaderAvailable);
    // Gyro <-> frame time offset (Stabilisation lab / debug.rawr.stab_gyro_offset_us): + reads later gyro.
    const int64_t gyroOffsetNs = int64_t(tuning_.gyroOffsetUs) * 1000;
    if (gyroOffsetNs != 0 && query.midTimeNs > 0) {
        query.midTimeNs += gyroOffsetNs;
        query.rowStartTimeNs += gyroOffsetNs;
        query.rowEndTimeNs += gyroOffsetNs;
    }
    if (geom.levelHorizon && geom.turnShaderAvailable) {
        if (query.midTimeNs - horizonScaleNs_ > 500'000'000 || query.midTimeNs < horizonScaleNs_) {
            horizonScale_ = computeHorizonLevelScale(geom.sourceWidth, geom.sourceHeight, marginX, marginY);
        }
        horizonScaleNs_ = query.midTimeNs;
    }

    auto motion = engine.sampleFrame(query, timing.lookaheadNs);
    // No motion for this frame (gyro gap, stalled stream): keep the last correction and fade it out (0.3 s) instead
    // of snapping to no correction (simulated 186 px -> 41 px on a 1 s gap).
    bool heldMotion = false;
    if (motion.valid) {
        lastValidMotion_ = motion;
        lastValidMotionNs_ = query.midTimeNs;
    } else if (lastValidMotion_.valid && query.midTimeNs >= lastValidMotionNs_ &&
               query.midTimeNs - lastValidMotionNs_ < 300'000'000) {
        motion = lastValidMotion_;
        heldMotion = true;
    }
    if (query.midTimeNs - stabEnvNs_ > 500'000'000 || query.midTimeNs < stabEnvNs_) {
        smoothedLambda_ = 1.0f;
        smoothedRoomX_ = smoothedRoomY_ = smoothedRoomRoll_ = 0.0f;
        stabEnvNs_ = query.midTimeNs;
    }
    const float envDt = std::clamp(float(query.midTimeNs - stabEnvNs_) * 1.0e-9f, 0.0f, 0.1f);
    stabEnvNs_ = query.midTimeNs;
    const float envRecover = 1.0f - std::exp(-envDt / 0.25f);
    const float targetMaxLambda = heldMotion ? smoothedLambda_ * std::exp(-envDt / 0.3f)
                                             : std::min(1.0f, smoothedLambda_ + (1.0f - smoothedLambda_) * envRecover);

    // Rawr 17U fork: OIS + image stabilisation (debug.rawr.img_stab=1, geometry/ImagePath.h). OIS stays on; the
    // pitch/yaw correction is the measured image path around this frame (the worker measured it on the look-ahead
    // thumbnails) minus its smoothed version: a centred mean over +-look frames, then the slow smoothing (tauMs).
    // Roll and the per-slice rolling-shutter differential stay the gyro's. Shift (sx, sy) px <-> rotation
    // (y = -sx/f, x = sy/f), as the solver. A frame not measured yet keeps the gyro correction (state 3, logged).
    float imgCorrX = 0.0f, imgCorrY = 0.0f;
    int imgState = 0;
    // Rawr 17U fork: with Level horizon the roll stays the gyro's, which carries the level from gravity (sampleFrame):
    // the measured roll only smooths the picture's own turn, so with Optical + image stabilisation on (the default)
    // the frame was not levelled.
    const bool levelRoll = geom.levelHorizon && geom.turnShaderAvailable;
    if (const auto img = imageStabSettings(); img.on && img.algo >= 2 && motion.valid && geom.focalPx > 0.0f) {
        // Algorithm 2 (tuned offline on the Dec 13 clips, tmp/sim): the virtual camera is a critically damped
        // follower of the centred mean of the measured path. It stiffens when the look-ahead says the path is about
        // to need more of the crop's room than `lo` (so it follows slow sway early and keeps room for the footstep
        // shake: no edge jerks), and is pulled gently toward the actual camera (`center`, keeps the subject
        // centred). Roll has its own follower and room; its corner use is taken from the translation room.
        imagePathLog().setFocal(geom.focalPx);
        static ImageStabFollower follower;
        float logR = 0.0f, logUseX = 0.0f, logUseY = 0.0f;
        if (const auto win = imagePathLog().window(timing.row0MidExposureNs, img.look)) {
            const auto c = follower.step(*win, query.midTimeNs, 0.5f * float(geom.sourceWidth),
                                         0.5f * float(geom.sourceHeight), marginX, marginY, geom.stabZoom, img);
            const float corrR = c.r;
            logR = c.r;
            logUseX = c.useX;
            logUseY = c.useY;
            imgCorrX = c.x * img.kx;
            imgCorrY = c.y * img.ky;
            imgState = win->measured ? 1 : 2;
            const Vec3 mid = motion.sliceQuats[kStabilizerSlices / 2].logMap();
            const float readoutFrames =
                float(std::max<int64_t>(0, query.rowEndTimeNs - query.rowStartTimeNs)) / std::max(1.0f, win->frameNs);
            for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
                const Vec3 rv = motion.sliceQuats[k].logMap();
                float cx = imgCorrX, cy = imgCorrY;
                if (img.rollingShutter == 2) {
                    const float frac = float(k) / float(kStabilizerSlices - 1) - 0.5f;
                    cx += win->vx * frac * readoutFrames * img.kx;
                    cy += win->vy * frac * readoutFrames * img.ky;
                }
                Vec3 out{};
                out.y = -cx / geom.focalPx;
                out.x = cy / geom.focalPx;
                if (img.rollingShutter == 1) {
                    out.x += rv.x - mid.x;
                    out.y += rv.y - mid.y;
                }
                out.z = levelRoll ? rv.z : (img.roll == 2 ? -corrR * img.kr : (img.roll == 1 ? rv.z : 0.0f));
                motion.sliceQuats[k] = Quat::expMap(out);
            }
            motion.midShake = motion.sliceQuats[kStabilizerSlices / 2].logMap();
        } else {
            imgState = 3;
        }
        auto& diag = stabilizerDiag();
        if (diag.active()) {
            char row[128];
            std::snprintf(row, sizeof row, "I,%lld,%.2f,%.2f,%d,%.5f,%.3f,%.3f",
                          static_cast<long long>(timing.row0MidExposureNs), imgCorrX, imgCorrY, imgState, logR,
                          logUseX, logUseY);
            diag.vendor(row);
        }
    } else if (img.on && motion.valid && geom.focalPx > 0.0f) {
        static uint32_t lastRun = ~0u;
        static float slowX = 0.0f, slowY = 0.0f, slowR = 0.0f;
        static float fuseX = 0.0f, fuseY = 0.0f, fuseR = 0.0f;  // low-passed (gyro path - image path)
        static int64_t lastT = 0;
        if (const auto sample = imagePathLog().at(timing.row0MidExposureNs, img.look)) {
            const bool restart = sample->run != lastRun || lastT == 0 || query.midTimeNs < lastT ||
                                 query.midTimeNs - lastT > 500'000'000;
            const float dt = restart ? 0.0f : float(query.midTimeNs - lastT) * 1.0e-9f;
            lastRun = sample->run;
            lastT = query.midTimeNs;
            // Gyro/image fusion: fused = image + low-pass(gyro - image) = high-pass(image) + low-pass(gyro). The gyro
            // path in the image's units: x = -raw.y * f, y = raw.x * f, rotation = -raw.z (measured on the Dec 13
            // walking clip: image dx ~ -rawY*f, dy ~ rawX*f, rotation ~ -rawZ).
            const Vec3 raw = motion.rawIntegrated;
            const float gx = -raw.y * geom.focalPx, gy = raw.x * geom.focalPx, gr = -raw.z;
            if (img.crossoverMs <= 0.0f) {
                fuseX = fuseY = fuseR = 0.0f;
            } else if (restart) {
                fuseX = gx - sample->x;
                fuseY = gy - sample->y;
                fuseR = gr - sample->r;
            } else {
                const float c = 1.0f - std::exp(-dt * 1000.0f / img.crossoverMs);
                fuseX += ((gx - sample->x) - fuseX) * c;
                fuseY += ((gy - sample->y) - fuseY) * c;
                fuseR += ((gr - sample->r) - fuseR) * c;
            }
            const float px = sample->x + fuseX, py = sample->y + fuseY, pr = sample->r + fuseR;
            const float mx = sample->meanX + fuseX, my = sample->meanY + fuseY, mr = sample->meanR + fuseR;
            if (restart) {
                slowX = mx;
                slowY = my;
                slowR = mr;
            }
            const float a = restart ? 1.0f : 1.0f - std::exp(-dt * 1000.0f / img.tauMs);
            slowX += (mx - slowX) * a;
            slowY += (my - slowY) * a;
            slowR += (mr - slowR) * a;
            float devX = px - slowX, devY = py - slowY;
            const float devR = pr - slowR;
            // Soft limit within the crop's room (as the solver computes it): near the edge the smooth path follows
            // the picture instead of the solver scaling the whole warp down (walking: 72% of frames, to 5%).
            if (img.clamp > 0.0f) {
                const float halfW = 0.5f * float(geom.sourceWidth), halfH = 0.5f * float(geom.sourceHeight);
                const float scale = 1.0f / std::clamp(geom.stabZoom, 1.0f, 1.25f);
                const float roomPxX = std::max(1.0f, halfW + marginX - scale * halfW) * img.clamp;
                const float roomPxY = std::max(1.0f, halfH + marginY - scale * halfH) * img.clamp;
                const float softX = roomPxX * std::tanh(devX / roomPxX), softY = roomPxY * std::tanh(devY / roomPxY);
                slowX += devX - softX;  // the path follows by what was cut
                slowY += devY - softY;
                devX = softX;
                devY = softY;
            }
            imgCorrX = devX * img.kx;
            imgCorrY = devY * img.ky;
            imgState = sample->measured ? 1 : 2;
            const Vec3 mid = motion.sliceQuats[kStabilizerSlices / 2].logMap();
            // Rolling shutter from the measured speed (img_rs 2): rows read later moved further by speed x their
            // readout delay, which already includes what OIS did.
            const float readoutFrames =
                float(std::max<int64_t>(0, query.rowEndTimeNs - query.rowStartTimeNs)) / std::max(1.0f, sample->frameNs);
            for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
                const Vec3 rv = motion.sliceQuats[k].logMap();
                float cx = imgCorrX, cy = imgCorrY;
                if (img.rollingShutter == 2) {
                    const float frac = float(k) / float(kStabilizerSlices - 1) - 0.5f;
                    cx += sample->vx * frac * readoutFrames * img.kx;
                    cy += sample->vy * frac * readoutFrames * img.ky;
                }
                Vec3 out{};
                out.y = -cx / geom.focalPx;
                out.x = cy / geom.focalPx;
                if (img.rollingShutter == 1) {
                    out.x += rv.x - mid.x;
                    out.y += rv.y - mid.y;
                }
                // correction = -(rotation - smooth)
                out.z = levelRoll ? rv.z : (img.roll == 2 ? -devR * img.kr : (img.roll == 1 ? rv.z : 0.0f));
                motion.sliceQuats[k] = Quat::expMap(out);
            }
            motion.midShake = motion.sliceQuats[kStabilizerSlices / 2].logMap();
        } else {
            imgState = 3;
        }
        auto& diag = stabilizerDiag();
        if (diag.active()) {
            char row[128];
            std::snprintf(row, sizeof row, "I,%lld,%.2f,%.2f,%d", static_cast<long long>(timing.row0MidExposureNs),
                          imgCorrX, imgCorrY, imgState);
            diag.vendor(row);
        }
    }

    float roomX = 0.0f, roomY = 0.0f, roomRoll = 0.0f;
    auto plan = solveStabilizerWarp(geom, motion, horizonScale_, roomX, roomY, roomRoll, targetMaxLambda);
    smoothedLambda_ = plan.dampingLambda;

    // Asymmetric room envelope (instant shrink, 0.25 s expand) so roll changes never pulse the soft-pull limit.
    smoothedRoomX_ = (smoothedRoomX_ <= 0.0f || roomX < smoothedRoomX_)
                         ? roomX
                         : smoothedRoomX_ + (roomX - smoothedRoomX_) * envRecover;
    smoothedRoomY_ = (smoothedRoomY_ <= 0.0f || roomY < smoothedRoomY_)
                         ? roomY
                         : smoothedRoomY_ + (roomY - smoothedRoomY_) * envRecover;
    smoothedRoomRoll_ = (smoothedRoomRoll_ <= 0.0f || roomRoll < smoothedRoomRoll_)
                            ? roomRoll
                            : smoothedRoomRoll_ + (roomRoll - smoothedRoomRoll_) * envRecover;
    engine.setRoom(smoothedRoomX_, smoothedRoomY_, smoothedRoomRoll_);
    // Rawr 17U fork: stabilisation diagnostic log (geometry/StabilizerDiag.h), the plan as finally applied.
    auto logDiag = [&](const StabilizerWarpPlan& p) {
        auto& diag = stabilizerDiag();
        if (!diag.active()) return;
        StabDiagWarp w{};
        w.row0MidBootNs = timing.row0MidExposureNs;
        w.midNs = query.midTimeNs;
        w.rowStartNs = query.rowStartTimeNs;
        w.rowEndNs = query.rowEndTimeNs;
        w.lookaheadNs = timing.lookaheadNs;
        w.offsetNs = gyroOffsetNs;
        w.bufferedLeadMs = motion.bufferedLeadMs;
        w.valid = motion.valid;
        w.held = heldMotion;
        w.active = p.active;
        w.subpixel = p.subpixel;
        w.turn = p.horizonLevelling;
        w.shakeX = motion.midShake.x;
        w.shakeY = motion.midShake.y;
        w.shakeZ = motion.midShake.z;
        w.rawX = motion.rawIntegrated.x;
        w.rawY = motion.rawIntegrated.y;
        w.rawZ = motion.rawIntegrated.z;
        w.lambda = p.dampingLambda;
        w.targetLambda = targetMaxLambda;
        w.shiftX = p.subpixel ? p.midShiftX : float(p.evenShiftX);
        w.shiftY = p.subpixel ? p.midShiftY : float(p.evenShiftY);
        w.rollRad = p.appliedRollRad;
        w.marginX = marginX;
        w.marginY = marginY;
        w.roomX = smoothedRoomX_;
        w.roomY = smoothedRoomY_;
        w.roomRoll = smoothedRoomRoll_;
        w.scale = p.scale;
        w.focalPx = geom.focalPx;
        w.cropX = geom.cropX;
        w.cropY = geom.cropY;
        w.srcW = geom.sourceWidth;
        w.srcH = geom.sourceHeight;
        w.outW = geom.outputWidth;
        w.outH = geom.outputHeight;
        w.sensorScale = geom.sensorScale;
        diag.warp(w);
    };
    if (!plan.active) {
        logDiag(plan);
        return std::nullopt;
    }

    if (!plan.subpixel) {
        // 1.5 px hysteresis on even-step crop shifts (1080p 2x reduction or non-fast-path 4K) prevents boundary toggle.
        if (query.midTimeNs - fallbackShiftNs_ > 500'000'000 || query.midTimeNs < fallbackShiftNs_) {
            fallbackShift_[0] = fallbackShift_[1] = 0;
        }
        fallbackShiftNs_ = query.midTimeNs;
        const float rawWant[2] = {plan.midShiftX, plan.midShiftY};
        const int32_t targetEven[2] = {plan.evenShiftX, plan.evenShiftY};
        for (int i = 0; i < 2; ++i) {
            if (std::fabs(rawWant[i] - float(fallbackShift_[i])) > 1.5f) {
                fallbackShift_[i] = targetEven[i];
            }
        }
        plan.evenShiftX = fallbackShift_[0];
        plan.evenShiftY = fallbackShift_[1];
    }

    // Rawr 17U fork, debug.rawr.stab_apply=0: everything computed and logged, nothing applied (an OIS measurement
    // clip: the picture then moves by the rotation minus the OIS only). Read once a second.
    {
        static int64_t checkedNs = 0;
        static bool apply = true;
        if (query.midTimeNs - checkedNs > 1'000'000'000 || query.midTimeNs < checkedNs) {
            checkedNs = query.midTimeNs;
            char value[PROP_VALUE_MAX] = {};
            apply = !(__system_property_get("debug.rawr.stab_apply", value) > 0 && value[0] == '0');
        }
        if (!apply) {
            logDiag(plan);
            return std::nullopt;
        }
    }
    if (stabilizerTuning().tightOff) plan.tightTile = false;
    logDiag(plan);
    if (motion.valid) {
        __android_log_print(ANDROID_LOG_INFO, "RawrStab",
                            "STAB t=%lld want=%.2f,%.2f subpx=%d even=%d,%d room=%.0f,%.0f raw=%.2f,%.2f,%.3f "
                            "focal=%.1f roll=%.3f,%.3f zoom=%.3f maxRoll=%.2f damp=%.3f lead=%.1f pass=%s",
                            static_cast<long long>(query.midTimeNs), -motion.midShake.y * geom.focalPx,
                            motion.midShake.x * geom.focalPx, plan.subpixel ? 1 : 0, plan.evenShiftX, plan.evenShiftY,
                            marginX, marginY, -motion.rawIntegrated.y * geom.focalPx,
                            motion.rawIntegrated.x * geom.focalPx, motion.rawIntegrated.z * 57.29578f, geom.focalPx,
                            -motion.midShake.z * 57.29578f, plan.appliedRollRad * 57.29578f, 1.0f / plan.scale,
                            plan.maxRollRad * 57.29578f, plan.dampingLambda, motion.bufferedLeadMs,
                            !plan.subpixel ? "steps" : plan.horizonLevelling ? "turn" : plan.tightTile ? "tight" : "warp");
    }
    return plan;
}
rawr::post::StillDistortionCorrection VideoRecorder::distortionFor(const rawrcam::geometry::LensDistortionModel& lens,
                                                                  uint32_t rawWidth, uint32_t rawHeight) {
    const auto& demosaic = *resources_.demosaic_;
    // RAW pixels per output pixel: 1, 2 or the fractional reduction's scale.
    const float scale = demosaic.sourceScale();
    const uint32_t cropX = demosaic.cropX(), cropY = demosaic.cropY();
    const uint32_t cropW = demosaic.sourceWidth(), cropH = demosaic.sourceHeight();
    auto& c = distortionCache_;
    const bool same = c.valid && c.rawWidth == rawWidth && c.rawHeight == rawHeight && c.cropX == cropX &&
                      c.cropY == cropY && c.cropW == cropW && c.cropH == cropH && c.lens.k == lens.k &&
                      c.lens.fx == lens.fx && c.lens.cx == lens.cx && c.lens.outputScale == lens.outputScale &&
                      c.lens.width == lens.width && c.lens.height == lens.height;
    if (same) return c.correction;
    c = {lens, rawWidth, rawHeight, cropX, cropY, cropW, cropH, {}, true};
    const auto model = rawrcam::geometry::scaledTo(lens, rawWidth, rawHeight);
    if (!model) {  // another aspect: record as is
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_DISTORTION_SKIPPED lens=%ux%u raw=%ux%u",
                            lens.width, lens.height, rawWidth, rawHeight);
        return c.correction;
    }
    // Only the record crop is demosaiced: zoom just enough that every output
    // pixel samples inside it. The idle video viewfinder uses the same scale.
    const double outputScale = rawrcam::geometry::containedOutputScale(*model, cropX, cropY, cropW, cropH);
    auto& d = c.correction;
    d.enabled = true;
    d.model = rawr::post::StillDistortionCorrection::Model::Rational;
    d.intrinsic = {float(model->fx), float(model->fy), float(model->cx), float(model->cy), 0.0f};
    d.distortion = {float(model->k[0]), float(model->k[1]), float(model->k[2]), float(model->k[3]),
                    float(model->k[4])};
    d.rationalDenominator = {float(model->k[5]), float(model->k[6]), float(model->k[7])};
    d.outputFocal = {float(model->fx * outputScale), float(model->fy * outputScale)};
    d.frameOrigin = {float(cropX), float(cropY)};
    d.frameScale = scale;
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                        "VIDEO_DISTORTION_CORRECTION raw=%ux%u crop=%u,%u %ux%u scale=%.4f outputScale=%.5f", rawWidth,
                        rawHeight, cropX, cropY, cropW, cropH, scale, outputScale);
    return c.correction;
}
namespace {
// Rawr 17U fork: the encoding the frame is written in (tonemap::color gamut/transfer ids), for the front camera box.
std::array<uint32_t, 2> pipEncoding(const tonemap::TonemapParams& p) {
    using tonemap::RenderTransform;
    if (p.renderTransform == RenderTransform::Log)
        return {uint32_t(p.outputSpace.gamut), uint32_t(p.outputSpace.transfer)};
    if (p.renderTransform == RenderTransform::Rec709 ||
        (p.renderTransform == RenderTransform::AgX && p.outputSpace.transfer == tonemap::color::TransferFunction::Rec709))
        return {uint32_t(tonemap::color::Gamut::SRgbRec709), uint32_t(tonemap::color::TransferFunction::Rec709)};
    return {uint32_t(tonemap::color::Gamut::SRgbRec709), uint32_t(tonemap::color::TransferFunction::SRgb)};
}
}  // namespace

// Look engine: the look's Dynamic Range stage, as in the viewfinder (the slot's previous frame's plan), measured on
// the post-demosaic image and applied to it and to the SDR copy the tonemap reads (when distinct).
void VideoRecorder::recordDynamicRange(VkCommandBuffer command, uint32_t frameSlot,
                                       rawr::post::PostDemosaicProcessor& stage, const std::array<float, 9>& cameraToAp1,
                                       const tonemap::TonemapParams& params) {
    const auto look = resources_.requestedLook();
    const auto dr = look ? tonemap_integration::decodeDynamicRange(*look) : tonemap_integration::LookDynamicRange{};
    if (!look || !dr.active()) {
        if (resources_.dynamicRange_) resources_.dynamicRange_->skip(frameSlot);
        return;
    }
    if (!resources_.dynamicRange_)
        resources_.dynamicRange_ = std::make_unique<develop::rendered::DynamicRangeStage>(
            resources_.context_.gpuContext(), rawrcam::imaging::kRealtimeFramesInFlight, [](const std::string& line) {
                __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "%s", line.c_str());
            },
            /*halfPyramid=*/false);
    develop::rendered::DynamicRangeTargets targets{};
    targets.width = output_.extent_.width;
    targets.height = output_.extent_.height;
    targets.first = {stage.outputImage(), stage.outputView()};
    if (stage.sdrOutputImage() != VK_NULL_HANDLE && stage.sdrOutputImage() != stage.outputImage())
        targets.second = {stage.sdrOutputImage(), stage.sdrOutputView()};
    const auto luma =
        develop::rendered::dynamicRangeLuma(cameraToAp1, params.aePostGain * std::exp2(params.exposureEV));
    resources_.dynamicRange_->recordRealtime(command, frameSlot, targets, luma, dr);
}
void VideoRecorder::record(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, uint32_t rawWidth,
                           uint32_t rawHeight, const VideoDemosaic::Frame& rawFrame,
                           const std::array<float, 9>& cameraToAp1, const tonemap::TonemapParams& params,
                           rawrcam::diagnostics::GpuTimingTracker& timing, const VideoProcessingConfig& activeConfig,
                           bool monitorEnabled, const std::function<VkCommandBuffer(VkCommandBuffer)>& splitSubmit,
                           const std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)>& sceneMeter,
                           const rawrcam::geometry::LensDistortionModel* lensDistortion,
                           const color::DcpProfilePtr& dcp, float dcpWeight1, uint32_t lensMirror) {
    meteredLive_ = false;
    // Taken once: a later record() without a setMeterFrame() call meters its own frame.
    const VideoDemosaic::Frame* meterFrame = meterFrame_;
    meterFrame_ = nullptr;
    if (!resources_.tonemap_ || imageIndex >= output_.images_.size() || frameSlot >= resources_.monitor_.size() ||
        ((rawWidth < output_.extent_.width || rawHeight < output_.extent_.height) &&
         !videoRawUnderfits(rawWidth, rawHeight, output_.extent_.width, output_.extent_.height)))
        throw std::runtime_error("video output unavailable or RAW geometry invalid");
    // Rawr 17U fork: a recording built to follow the zoom takes this frame's (before anything reads its geometry).
    // Dec 23 (audit 10): the rendered frame's own lens's zoom when the caller gave it (setFrameZoom), taken once.
    const float frameZoom = frameZoom_;
    frameZoom_ = -1.0f;
    resources_.demosaic_->setLiveZoom(frameZoom > 0.0f ? frameZoom : rawrcam::camera::currentDigitalZoom());
    std::array<VkImageMemoryBarrier, 4> begins{};
    uint32_t beginCount = 0;
    auto addBegin = [&](VkImage image, VkImageLayout oldLayout, VkAccessFlags access) {
        auto& b = begins[beginCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = oldLayout;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask = access;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    addBegin(output_.images_[imageIndex],
             output_.initialized_[imageIndex] ? output_.restingLayout() : VK_IMAGE_LAYOUT_UNDEFINED, 0);
    if (monitorEnabled)
        addBegin(resources_.monitor_[frameSlot].image,
                 resources_.monitorInitialized_[frameSlot] ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                           : VK_IMAGE_LAYOUT_UNDEFINED,
                 resources_.monitorInitialized_[frameSlot] ? VK_ACCESS_SHADER_READ_BIT : 0);
    else if (!resources_.dummyMonitorInitialized_)
        addBegin(resources_.dummyMonitor_.image, VK_IMAGE_LAYOUT_UNDEFINED, 0);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, beginCount, begins.data());
    if (!monitorEnabled) resources_.dummyMonitorInitialized_ = true;
    // The slot's previous submission has retired before the slot is reused.
    resources_.collectStageTiming(frameSlot);
    // Film in video: the frame this slot held before ran the film; count its time (VIDEO_FILM_TIMING).
    if (resources_.lastFresh_[frameSlot]) {
        resources_.lastFresh_[frameSlot] = false;
        const int v = filmVariantOfSlot_[frameSlot];
        if (v >= 0 && v < int(variantFrames_.size())) {
            variantFilmMs_[v] += resources_.lastToneMs_[frameSlot];
            variantTotalMs_[v] += resources_.lastTotalMs_[frameSlot];
            ++variantFrames_[v];
            // Film governor (VideoRecorder.h): over 93% of the frame's time for a window (15 frames), one step
            // smaller; under 66% for 20 s in a row, one step larger. A step larger that had to be undone within
            // 20 s doubles that wait (up to 4 minutes): on the 17U the first version went up and down every 10-20 s
            // once the phone was hot (vfilm-long, Dec 12). The first 3 s of a recording don't count.
            if (filmGovSkip_ > 0) {
                --filmGovSkip_;
            } else {
                filmGovSumMs_ += resources_.lastTotalMs_[frameSlot];
                if (++filmGovFrames_ >= 15u) {
                    const double avg = filmGovSumMs_ / double(filmGovFrames_);
                    filmGovSumMs_ = 0.0;
                    filmGovFrames_ = 0;
                    const int before = filmLevel_;
                    if (filmGovSinceUp_ < (1 << 20)) ++filmGovSinceUp_;
                    if (avg > 0.93 * filmBudgetMs_ && filmLevel_ < 3) {
                        ++filmLevel_;
                        filmGovCalm_ = 0;
                        if (filmGovSinceUp_ <= 40) filmGovCalmNeeded_ = std::min(filmGovCalmNeeded_ * 2, 480);
                    } else if (avg < 0.66 * filmBudgetMs_ && filmLevel_ > 0) {
                        if (++filmGovCalm_ >= filmGovCalmNeeded_) {
                            --filmLevel_;
                            filmGovCalm_ = 0;
                            filmGovSinceUp_ = 0;
                        }
                    } else {
                        filmGovCalm_ = 0;
                    }
                    if (filmLevel_ != before) {
                        filmGovSkip_ = 6;  // frames in flight still ran the previous size
                        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                                            "VIDEO_FILM_GOVERNOR level=%d was=%d avgMs=%.2f budgetMs=%.2f wait=%d",
                                            filmLevel_, before, avg, double(filmBudgetMs_), filmGovCalmNeeded_);
                    }
                }
            }
        }
    }
    filmVariantOfSlot_[frameSlot] = -1;
    const VkQueryPool stagePool = resources_.stagePools_[frameSlot];
    vkCmdResetQueryPool(command, stagePool, 0, resources_.kStageQueries);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, stagePool, 12);
    if (rawFrame.rawBuffer && rawFrame.rawStridePixels < rawWidth)
        throw std::runtime_error("video RAW buffer stride is invalid");
    if (rawFrame.rawBuffer) {
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.buffer = rawFrame.rawBuffer;
        barrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 1, &barrier, 0, nullptr);
    }
    auto developedFrame = rawFrame;
    if (!activeConfig.lensShadingEnabled) {
        developedFrame.lensShading = nullptr;
        developedFrame.lensShadingCount = 0;
    }
    const auto finishFrame = [&] {
        if (monitorEnabled) {
            VkImageMemoryBarrier monitorReady{};
            monitorReady.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            monitorReady.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            monitorReady.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            monitorReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            monitorReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            monitorReady.image = resources_.monitor_[frameSlot].image;
            monitorReady.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &monitorReady);
            resources_.monitorInitialized_[frameSlot] = true;
        }
        output_.initialized_[imageIndex] = true;
    };
    // 17U fast path: RAW -> P010 in one pass when no stage needs neighbouring
    // pixels after the demosaic (and no DCP/geometry). Otherwise the full path below.
    const char* fastReason = nullptr;
    // Rawr 17U fork: film in video - SDR only (a film print is a display look: LOG and HLG / PQ keep the tonemap),
    // and not with a DCP (its stage rewrites the linear image the film reads).
    using TF = tonemap::color::TransferFunction;
    const TF transfer = params.outputSpace.transfer;
    const bool filmWanted = film_ && params.renderTransform != tonemap::RenderTransform::Log && transfer != TF::Hlg &&
                            transfer != TF::Pq && transfer != TF::HlgOpenDrt && transfer != TF::PqOpenDrt && !dcp;
    if (film_ && !filmLogged_) {
        filmLogged_ = true;
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                            "VIDEO_FILM state=%s film=%d paper=%d out=%ux%u renderTransform=%u transfer=%u dcp=%d",
                            filmWanted ? "on" : "off_for_this_recording", filmLook_.film, filmLook_.paper,
                            output_.extent_.width, output_.extent_.height, uint32_t(params.renderTransform),
                            uint32_t(transfer), dcp ? 1 : 0);
    }
    if (!resources_.fast_ || !resources_.fastBake_)
        fastReason = "unavailable";
    else if (!(resources_.fast_->half() ? resources_.demosaic_->fastHalfGeometry()
                                        : resources_.demosaic_->fastGeometry()))
        fastReason = "raw_geometry";  // Rawr 17U fork: a lens switched while recording to a RAW without the 1:1 crop
    else if (!output_.yuv() || imageIndex >= VideoOutput::kYuvImages || !output_.yuvFrames_[imageIndex].buffer)
        fastReason = "no_yuv";
    else if (activeConfig.highlightEnabled)
        fastReason = "highlight";
    else if (rawFrame.noiseProfileValid && activeConfig.waveletDenoiseStrength > 0.0f)
        fastReason = "denoise";
    else if (resources_.processingKey_.fccSteps != 0u || resources_.processingKey_.defringeStrength > 0.0f)
        fastReason = "fcc_defringe";
    else if (dcp)
        fastReason = "dcp";
    else if (lensDistortion || lensMirror != 0u)
        fastReason = "geometry";
    else if (resources_.demosaic_->liveZoom() && !resources_.demosaic_->liveAtBase() &&
             !(fastZoomEnabled() && resources_.fast_->warpAvailable() &&
               (!filmWanted || resources_.fast_->filmWarpAvailable())))
        fastReason = "zoom";  // Rawr 17U fork: zoomed in a recording that follows the zoom; back at 1x it returns.
    // Rawr 17U fork (Dec 22): zoomed, the fast pass now draws the zoom window itself through its warped variant
    // (a zoom-only homography, below); the full path's 4K demosaic and Lanczos took ~16-24 ms a frame at 4K60,
    // past the 16.7 ms a frame has (Dec 22 recording: ~280 frames dropped by the render loop in 30 s).
    // The film runs inside the fast pass (VideoFastPath's film mode); without it, in the full path below.
    const bool filmFused = filmWanted && !fastReason && resources_.fast_->filmAvailable();
    if (filmWanted && !fastReason && !filmFused) fastReason = "film";
    videoPathState().store(fastReason ? fastReason : "fast", std::memory_order_relaxed);
    if (!resources_.fastLogged_) {
        resources_.fastLogged_ = true;
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_FAST_PATH active=%d reason=%s live=%d",
                            fastReason ? 0 : 1, fastReason ? fastReason : "none",
                            resources_.demosaic_->liveZoom() ? 1 : 0);
        resources_.fastZoomed_ = fastReason && std::strcmp(fastReason, "zoom") == 0;
    } else if (resources_.fast_ && resources_.demosaic_->liveZoom()) {
        const bool zoomed = fastReason && std::strcmp(fastReason, "zoom") == 0;
        if (zoomed != resources_.fastZoomed_) {
            resources_.fastZoomed_ = zoomed;
            __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_FAST_PATH switch active=%d reason=%s",
                                fastReason ? 0 : 1, fastReason ? fastReason : "none");
        }
    }
    // With the film the fast pass has its own warped variants (Paulo, Dec 13: film recordings were not levelled;
    // Dec 17: with the film the crop moved in 2 px steps, ~12 times a second, which showed as shake).
    const auto warp = computeStabilizerWarp(fastReason == nullptr, filmFused);
    // Zoomed on the fast pass: the stabiliser is off there (OIS takes over, as on the full path); the window is a
    // zoom about the record area's centre, q = c + (o - c) / zoom.
    std::optional<VideoFastPath::Warp> zoomWarp;
    if (!fastReason && !(warp && warp->active) && resources_.demosaic_->liveZoom() &&
        !resources_.demosaic_->liveAtBase())
        zoomWarp = zoomOnlyWarp(*resources_.demosaic_, resources_.fast_->half());
    const VideoFastPath::Warp* fastWarp = zoomWarp ? &*zoomWarp : (warp ? &*warp : nullptr);
    if (!fastReason) {
        tonemap::TonemapRecordInfo bakeTone{};
        bakeTone.cameraToWorkingColumnMajor3x3 = cameraToAp1.data();
        bakeTone.params = params;
        const auto& buffer = *output_.yuvFrames_[imageIndex].buffer;
        VideoFastPath::FilmPass filmPass{};
        if (filmFused) {
            const VkExtent2D filmSize = videoFilmExtent(output_.extent_.width, output_.extent_.height, filmLook_);
            filmPass.width = filmSize.width;
            filmPass.height = filmSize.height;
            filmPass.run = [&, filmSize](VkCommandBuffer cmd, uint32_t slot, VkImageView in, VkImageView out) {
                const bool ok = runFilmEngine(cmd, slot, in, out, VK_FORMAT_R16G16B16A16_SFLOAT, filmSize,
                                              rawFrame.cameraToLinearSrgb, params);
                if (ok) ++filmFrames_;
                return ok;
            };
        }
        if (warp && warp->active) {
            // The lens OIS is turned off only while frames are really being warped (NativeStabilizer.applied).
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            rawrcam::geometry::stabilizerAppliedNs().store(int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec,
                                                           std::memory_order_relaxed);
        }
        const VideoFastPath::EncoderTarget target{buffer.buffer,       buffer.yOffsetWords, buffer.yStrideWords,
                                                  buffer.cOffsetWords, buffer.cStrideWords, buffer.swapUV};
        resources_.fast_->record(command, frameSlot, developedFrame, *resources_.demosaic_, *resources_.fastBake_,
                                 bakeTone, target, output_.context_.queueFamily(),
                                 monitorEnabled ? resources_.monitor_[frameSlot].view : resources_.dummyMonitor_.view,
                                 monitorEnabled, stagePool, fastWarp, [&] {
                                     const auto pipSpace = pipEncoding(params);
                                     output_.recordPip(command, imageIndex, pipSpace[0], pipSpace[1]);
                                 },
                                 filmFused ? &filmPass : nullptr, bool(sceneMeter), meterFrame);
        meteredLive_ = bool(sceneMeter) && resources_.fast_->meteredLive();
        // Rawr 17U fork: the scene meter (auto exposure while recording) on the pass's small camera-colour image -
        // the fast pass has no demosaiced frame for it, and without it the exposure froze when the recording began.
        if (sceneMeter) {
            const auto meterImage = resources_.fast_->meterImage(frameSlot);
            if (meterImage.view != VK_NULL_HANDLE)
                sceneMeter(command, meterImage.view, meterImage.width, meterImage.height);
        }
        timing.markVideoDemosaicDone(command, frameSlot);
        timing.markVideoPostDone(command, frameSlot);
        resources_.stagePending_[frameSlot] = true;
        finishFrame();
        return;
    }
    const int32_t fallbackShiftX = (warp && warp->active) ? (warp->evenShiftX & ~1) : 0;
    const int32_t fallbackShiftY = (warp && warp->active) ? (warp->evenShiftY & ~1) : 0;
    // Rawr 17U fork: the full path moves the crop from the gyro too, so the lens OIS must stay off here as in the
    // fast path (NativeStabilizer.applied). It was not marked: OIS came back on at REC (the recording screen showed
    // STAB OIS, Dec 17, highlight reconstruction on) while the crop still followed the gyro - both correcting the
    // same shake.
    if (warp && warp->active) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        rawrcam::geometry::stabilizerAppliedNs().store(int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec,
                                                       std::memory_order_relaxed);
    }
    resources_.demosaic_->record(command, frameSlot, developedFrame, fallbackShiftX, fallbackShiftY);
    if (sceneMeter)
        sceneMeter(command, resources_.demosaic_->outputView(frameSlot), output_.extent_.width, output_.extent_.height);
    timing.markVideoDemosaicDone(command, frameSlot);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, stagePool, 13);
    // Submitting the frame in parts lets the GPU run the encoder's own
    // input conversion between them instead of queueing it behind one long
    // command buffer.
    if (splitSubmit) command = splitSubmit(command);
    const std::array<float, 3> gains{rawFrame.wb[0], 0.5f * (rawFrame.wb[1] + rawFrame.wb[2]), rawFrame.wb[3]};
    auto& stage = *resources_.post_[frameSlot];
    rawr::post::DenoiseRequest denoise{};
    if (activeConfig.waveletDenoiseStrength > 0.0f && !develop::rendered::legacyDenoiseRequested()) {
        // Chroma denoise: the level is measured from the frames themselves and smoothed over time. The device noise profile is
        // not used (it is far off), so the first frame of a slot passes through nearly untouched.
        denoise.chroma = true;
        denoise.chromaTemporal = true;
    } else if (rawFrame.noiseProfileValid) {
        denoise.strength = activeConfig.waveletDenoiseStrength;
        denoise.detail = activeConfig.waveletDenoiseDetail;
        denoise.forceY = activeConfig.waveletDenoiseForceY;
        denoise.maxScale = activeConfig.waveletDenoiseScales;
        denoise.noiseA = rawFrame.noiseA;
        denoise.noiseB = rawFrame.noiseB;
    }
    rawr::shading::LensShadingMapView shading{};
    if (developedFrame.lensShading) {
        shading = {developedFrame.lensShadingWidth, developedFrame.lensShadingHeight, developedFrame.lensShading,
                   developedFrame.lensShadingCount};
    }
    // A fractional scale goes as 8.8 fixed point (ColoroppSensorGeometry::scale).
    const auto& demosaicGeometry = *resources_.demosaic_;
    const uint32_t coloroppScale = demosaicGeometry.resampled()
                                       ? uint32_t(std::lround(demosaicGeometry.sourceScale() * 256.0f))
                                       : demosaicGeometry.sensorScale();
    const int32_t maxGeomCropX = std::max(0, int32_t(rawWidth) - int32_t(demosaicGeometry.sourceWidth())) & ~1;
    const int32_t maxGeomCropY = std::max(0, int32_t(rawHeight) - int32_t(demosaicGeometry.sourceHeight())) & ~1;
    const uint32_t shiftedGeomCropX =
        uint32_t(std::clamp(int32_t(demosaicGeometry.cropX()) + fallbackShiftX, 0, maxGeomCropX));
    const uint32_t shiftedGeomCropY =
        uint32_t(std::clamp(int32_t(demosaicGeometry.cropY()) + fallbackShiftY, 0, maxGeomCropY));
    const rawr::highlight::ColoroppSensorGeometry geometry{rawWidth, rawHeight, shiftedGeomCropX, shiftedGeomCropY,
                                                           coloroppScale};
    auto lensCorrection =
        lensDistortion ? distortionFor(*lensDistortion, rawWidth, rawHeight) : rawr::post::StillDistortionCorrection{};
    if (lensCorrection.enabled) {
        lensCorrection.frameOrigin = {float(shiftedGeomCropX), float(shiftedGeomCropY)};
    }
    lensCorrection.mirror = lensMirror;
    stage.record(command, resources_.demosaic_->outputImage(frameSlot), resources_.demosaic_->outputView(frameSlot),
                 resources_.demosaic_->clipStateImage(frameSlot), resources_.demosaic_->clipStateView(frameSlot), gains,
                 activeConfig.highlightEnabled, lensCorrection, stagePool, false, activeConfig.highlightMethod,
                 activeConfig.highlightThreshold, activeConfig.highlightCompression,
                 std::max(params.aePostGain * std::exp2(params.exposureEV), 1.0e-6f), shading, rawFrame.cfa, denoise,
                 geometry, rawFrame.cameraToLinearSrgb.data());
    if (dcp) {
        auto& processor = resources_.dcp_[frameSlot];
        if (!processor) processor = std::make_unique<develop::rendered::DcpRenderStage>(
            resources_.context_.physicalDevice(), resources_.context_.device());
        processor->record(command, dcp, rawFrame.cameraToLinearSrgb, dcpWeight1,
            output_.extent_.width, output_.extent_.height, stage.outputView(), stage.sdrOutputView(),
            !resources_.tonemap_->lookEngine());
    }
    if (resources_.tonemap_->lookEngine()) recordDynamicRange(command, frameSlot, stage, cameraToAp1, params);
    timing.markVideoPostDone(command, frameSlot);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, stagePool, 14);
    if (splitSubmit) command = splitSubmit(command);
    VkImageMemoryBarrier postReady{};
    postReady.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postReady.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    postReady.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    postReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    postReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    postReady.image = stage.sdrOutputImage();
    postReady.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &postReady);
    tonemap::TonemapRecordInfo tone{};
    tone.commandBuffer = command;
    tone.input = {stage.sdrOutputView(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, output_.extent_.width,
                  output_.extent_.height};
    tone.output = {output_.views_[imageIndex], output_.outputFormat_, VK_IMAGE_LAYOUT_GENERAL, output_.extent_.width,
                   output_.extent_.height};
    tone.monitor = {monitorEnabled ? resources_.monitor_[frameSlot].view : resources_.dummyMonitor_.view,
                    VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, (output_.extent_.width + 1u) / 2u,
                    (output_.extent_.height + 1u) / 2u};
    tone.monitorEnabled = monitorEnabled;
    if (stage.coloroppToneRequired() && params.renderTransform == tonemap::RenderTransform::Existing) {
        tone.highlightCompression = rawr::highlight::coloroppToneCompression(activeConfig.highlightCompression);
        tone.highlightExposureGain = rawr::highlight::coloroppToneExposureGain(
            std::max(params.aePostGain * std::exp2(params.exposureEV), 1.0e-6f));
    }
    tone.frameSlot = frameSlot;
    tone.cameraToWorkingColumnMajor3x3 = cameraToAp1.data();
    tone.params = params;
    // Look engine: sync the look before recording (rextone; no-op when no look is active).
    if (resources_.lookSync_)
        if (auto look = resources_.requestedLook()) {
            // The camera profile's own tone curve is what the Profile curve tonemap uses.
            if (dcp) look->profileToneCurve = dcp->toneCurve;
            resources_.lookSync_->sync(*look);
        }
    // Rawr 17U fork: film in video in place of the tonemap; the tonemap if the film can't run this frame.
    if (!filmWanted ||
        !recordFilm(command, frameSlot, imageIndex, stage.sdrOutputView(), rawFrame.cameraToLinearSrgb, params,
                    monitorEnabled))
        resources_.tonemap_->record(tone);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, stagePool, 15);
    resources_.stagePending_[frameSlot] = true;
    if (output_.yuv()) {
        // YUV encoder input: pack the tonemapped frame into the encoder buffer.
        const auto pipSpace = pipEncoding(params);
        output_.recordYuvPack(command, imageIndex, pipSpace[0], pipSpace[1]);
    } else {
        VkImageMemoryBarrier end{};
        end.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        end.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        end.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        end.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        end.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        end.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        end.image = output_.images_[imageIndex];
        end.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &end);
    }
    finishFrame();
}

// Rawr 17U fork: film in video.
void VideoRecorder::setFilm(std::shared_ptr<spektrafilm_native::SpektraFilm> engine,
                            const spektrafilm_native::FilmLook& look, uint32_t fps) {
    if (!engine) freeFilmImages();
    filmBudgetMs_ = 1000.0f / float(fps ? fps : 30u);
    filmLevel_ = filmGovCalm_ = 0;
    filmGovSkip_ = 90;
    filmGovCalmNeeded_ = 40;
    filmGovSinceUp_ = 1 << 20;
    filmGovSumMs_ = 0.0;
    filmGovFrames_ = 0;
    film_ = std::move(engine);
    filmLook_ = look;
    filmLogged_ = false;
    filmFrames_ = 0;
    filmVariantOfSlot_.fill(-1);
    variantFilmMs_.fill(0.0);
    variantTotalMs_.fill(0.0);
    variantFrames_.fill(0);
    lastLoggedVariant_ = -1;
}

void VideoRecorder::freeFilmImages() noexcept {
    const VkDevice device = resources_.context_.device();
    bool any = false;
    for (auto& image : filmOut_) any = any || image.image != VK_NULL_HANDLE;
    if (any && device) vkDeviceWaitIdle(device);
    for (auto* images : {&filmOut_, &filmIn_})
        for (auto& image : *images)
            if (image.image != VK_NULL_HANDLE) rawrcam::vulkan::destroyOwnedImage(device, image);
    filmOut_ = {};
    filmIn_ = {};
    filmScale_.reset();
    filmOutFormat_ = VK_FORMAT_UNDEFINED;
    filmOutExtent_ = {};
    filmBlitChecked_ = filmBlitOk_ = false;
}

// The Spektrafilm engine on one frame: [input] (camera-linear, white-balanced RGBA16F) to [output], both [size].
bool VideoRecorder::runFilmEngine(VkCommandBuffer command, uint32_t frameSlot, VkImageView input, VkImageView output,
                                  VkFormat outputFormat, VkExtent2D size,
                                  const std::array<float, 9>& cameraToLinearSrgb,
                                  const tonemap::TonemapParams& params) {
    spektrafilm_native::SpektraFilmRecordInfo info{};
    info.commandBuffer = command;
    info.input = {input, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, size.width, size.height};
    info.output = {output, outputFormat, VK_IMAGE_LAYOUT_GENERAL, size.width, size.height};
    info.frameSlot = frameSlot;
    info.look = filmLook_;
    // The look arrives already limited for this recording (videoFilmLook, VideoFilmScale.h). Diffusion runs the
    // realtime path: components blurred on 1/4 and (the widest) 1/16 images, merged at a sigma ratio of 0.3 (about
    // 1% error in the glow's profile), one full-resolution resolve.
    info.diffusionReducedScale = 4u;
    info.diffusionClusterRatio = 0.3f;
    // The film's average GPU time over every 300 frames (10 s at 30 fps), logged as VIDEO_FILM_TIMING.
    const int period = int((filmFrames_ / 300u) % 2u);
    filmVariantOfSlot_[frameSlot] = period;
    if (period != lastLoggedVariant_) {
        if (lastLoggedVariant_ >= 0 && variantFrames_[lastLoggedVariant_] > 0) {
            const auto n = double(variantFrames_[lastLoggedVariant_]);
            __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                                "VIDEO_FILM_TIMING frames=%u filmMs=%.2f totalMs=%.2f out=%ux%u film=%ux%u level=%d",
                                variantFrames_[lastLoggedVariant_], variantFilmMs_[lastLoggedVariant_] / n,
                                variantTotalMs_[lastLoggedVariant_] / n, output_.extent_.width, output_.extent_.height,
                                size.width, size.height, filmLevel_);
            variantFilmMs_[lastLoggedVariant_] = variantTotalMs_[lastLoggedVariant_] = 0.0;
            variantFrames_[lastLoggedVariant_] = 0;
        }
        lastLoggedVariant_ = period;
    }
    // Rawr 17U fork: in a recording the grain is new on every frame (Paulo, Dec 13: with Animate off it was the same
    // grain on every frame, like dirt on the lens, and on it stepped at 24/s). The engine picks the grain seed from
    // floor(time * 24): one step of 1/24 s per filmed frame.
    info.look.grainAnimate = true;
    info.timeSec = double(filmFrames_) / 24.0;
    // As the live viewfinder: diffusion moves to the reduced-resolution blur sooner.
    info.diffusionDownsampleBias = 4.0f;
    info.look.filmExposureEv = rawrcam::color::filmExposureEv(filmLook_, params.aePostGain, params.exposureEV);
    info.adaptiveTone = {params.adaptiveTone.liftEv, params.adaptiveTone.keyEv, params.adaptiveTone.highlightEv,
                         params.aePostGain};
    std::memcpy(info.sensorToLinearSrgb, cameraToLinearSrgb.data(), sizeof(info.sensorToLinearSrgb));
    try {
        film_->record(info);
    } catch (const std::exception& e) {
        __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "VIDEO_FILM_FALLBACK error=%s", e.what());
        return false;
    }
    return true;
}

bool VideoRecorder::recordFilm(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, VkImageView input,
                               const std::array<float, 9>& cameraToLinearSrgb, const tonemap::TonemapParams& params,
                               bool monitorEnabled) {
    if (!film_ || frameSlot >= filmOut_.size() || imageIndex >= output_.images_.size()) return false;
    const VkExtent2D extent = output_.extent_;
    // The engine runs at about 1536x864 and VideoFilmScale brings the film back to full size (VideoFilmScale.h).
    const bool half = filmReducedSize(extent.width, extent.height);
    const VkExtent2D filmExtent = half ? videoFilmExtent(extent.width, extent.height, filmLook_) : extent;
    // 10-bit recordings get a half-float film frame (no 8-bit steps in the gradients), 8-bit ones RGBA8 - but at half
    // size always half-float (the way back to full size reads and writes RGBA16F).
    const VkFormat outFormat = !half && output_.outputFormat_ == VK_FORMAT_R8G8B8A8_UNORM
                                   ? VK_FORMAT_R8G8B8A8_UNORM
                                   : VK_FORMAT_R16G16B16A16_SFLOAT;
    const VkPhysicalDevice physical = resources_.context_.physicalDevice();
    const VkDevice device = resources_.context_.device();
    if (!filmBlitChecked_) {
        filmBlitChecked_ = true;
        VkFormatProperties src{}, dst{}, mon{};
        vkGetPhysicalDeviceFormatProperties(physical, outFormat, &src);
        vkGetPhysicalDeviceFormatProperties(physical, output_.outputFormat_, &dst);
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &mon);
        filmBlitOk_ = (src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                      (dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
                      (mon.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_FILM_BLIT ok=%d film=%d encoder=%d",
                            filmBlitOk_ ? 1 : 0, int(outFormat), int(output_.outputFormat_));
    }
    if (!filmBlitOk_) return false;
    if (filmOutFormat_ != outFormat || filmOutExtent_.width != extent.width || filmOutExtent_.height != extent.height) {
        for (auto* images : {&filmOut_, &filmIn_})
            for (auto& image : *images)
                if (image.image != VK_NULL_HANDLE) rawrcam::vulkan::destroyOwnedImage(device, image);
        std::vector<VkImageMemoryBarrier> init;
        const auto make = [&](rawrcam::vulkan::OwnedImage& image, VkExtent2D size, VkFormat format,
                              VkImageUsageFlags usage) {
            image = rawrcam::vulkan::createOwnedImage(physical, device, size.width, size.height, format, usage);
            // First use: UNDEFINED -> GENERAL for the shader writes.
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            init.push_back(b);
        };
        for (uint32_t i = 0; i < filmOut_.size(); ++i) {
            make(filmOut_[i], filmExtent, outFormat, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            if (!half) continue;
            make(filmIn_[i], filmExtent, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
        }
        if (half && !filmScale_)
            filmScale_ =
                std::make_unique<VideoFilmScale>(device, output_.outputFormat_ == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
        filmOutFormat_ = outFormat;
        filmOutExtent_ = extent;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, uint32_t(init.size()), init.data());
    }
    auto& out = filmOut_[frameSlot];
    // This slot's previous frame was blitted out (transfer read) before the film writes it again.
    VkImageMemoryBarrier reuse{};
    reuse.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    reuse.oldLayout = reuse.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    reuse.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    reuse.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    reuse.srcQueueFamilyIndex = reuse.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    reuse.image = out.image;
    reuse.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // At half size the slot's half input is rewritten too (last read by this slot's previous frame's way back up).
    std::array<VkImageMemoryBarrier, 2> reuses{reuse, reuse};
    uint32_t reuseCount = 1;
    if (half) reuses[reuseCount++].image = filmIn_[frameSlot].image;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, reuseCount, reuses.data());
    const auto computeToCompute = [&](VkImage image) {
        VkImageMemoryBarrier b = reuse;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.image = image;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
    };
    // The governor's size for this frame (the engine records any size up to its own).
    static constexpr float kFilmLevels[] = {1.0f, 0.857f, 0.714f, 0.571f};
    VkExtent2D runExtent = filmExtent;
    if (half && filmLevel_ > 0)
        runExtent = {(uint32_t(float(filmExtent.width) * kFilmLevels[filmLevel_]) + 1u) & ~1u,
                     (uint32_t(float(filmExtent.height) * kFilmLevels[filmLevel_]) + 1u) & ~1u};
    if (half) {
        filmScale_->recordDown(command, frameSlot, input, filmIn_[frameSlot].view, extent.width, extent.height,
                               runExtent.width, runExtent.height);
        computeToCompute(filmIn_[frameSlot].image);
    }

    if (!runFilmEngine(command, frameSlot, half ? filmIn_[frameSlot].view : input, out.view, outFormat, runExtent,
                       cameraToLinearSrgb, params))
        return false;

    auto add = [](VkImageMemoryBarrier& b, VkImage image, VkAccessFlags src, VkAccessFlags dst) {
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    if (half) {
        // Back to full size straight into the encoder's image (no full-size copy, no blit).
        std::array<VkImageMemoryBarrier, 2> up{};
        add(up[0], out.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        add(up[1], output_.images_[imageIndex], VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, uint32_t(up.size()), up.data());
        filmScale_->recordUp(command, frameSlot, input, filmIn_[frameSlot].view, out.view,
                             output_.views_[imageIndex], extent.width, extent.height, runExtent.width,
                             runExtent.height);
        VkImageMemoryBarrier done{};
        add(done, output_.images_[imageIndex], VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &done);
    }
    // Film frame -> encoder image (1080p) and monitor, then back to compute for the YUV pack / the viewfinder.
    std::array<VkImageMemoryBarrier, 3> pre{};
    uint32_t preCount = 0;
    add(pre[preCount++], out.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    if (!half)
        add(pre[preCount++], output_.images_[imageIndex], VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (monitorEnabled)
        add(pre[preCount++], resources_.monitor_[frameSlot].image, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, preCount, pre.data());
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {int32_t(runExtent.width), int32_t(runExtent.height), 1};
    blit.dstSubresource = blit.srcSubresource;
    blit.dstOffsets[1] = blit.srcOffsets[1];
    if (!half)
        vkCmdBlitImage(command, out.image, VK_IMAGE_LAYOUT_GENERAL, output_.images_[imageIndex],
                       VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    if (monitorEnabled) {
        // The viewfinder is half size: from the half-size film frame itself when the film ran at half size.
        blit.dstOffsets[1] = {int32_t((extent.width + 1u) / 2u), int32_t((extent.height + 1u) / 2u), 1};
        vkCmdBlitImage(command, out.image, VK_IMAGE_LAYOUT_GENERAL, resources_.monitor_[frameSlot].image,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    }
    std::array<VkImageMemoryBarrier, 2> post{};
    uint32_t postCount = 0;
    if (!half)
        add(post[postCount++], output_.images_[imageIndex], VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    if (monitorEnabled)
        add(post[postCount++], resources_.monitor_[frameSlot].image, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_WRITE_BIT);
    if (postCount)
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, postCount, post.data());
    ++filmFrames_;
    return true;
}
}  // namespace rawrcam::video
