#include <sys/system_properties.h>
#include "video/VideoRecorder.h"
#include "video/VideoPathState.h"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <optional>
#include <stdexcept>
#include <string>

#include "raw_highlight/Coloropp.hpp"
#include "tonemap_video_linear.h"
#include "tonemap_video_rgb10a2.h"
#include "tonemap_video_rgba8.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerDiag.h"
#include "geometry/ImagePath.h"
#include "geometry/OisCentre.h"
#include "geometry/StabilizerTuning.h"
#include "camera/DigitalZoom.h"
#include "video/VideoOutput.h"
#include "vulkan/VulkanContext.h"
namespace rawrcam::video {
bool VideoRecorder::stabilizerWarpPossible() const noexcept {
    const auto* demosaic = resources_.demosaic_.get();
    return demosaic && !(demosaic->resampled() && !demosaic->liveAtBase()) && (demosaic->sensorScale() == 1u || demosaic->sensorScale() == 2u);
}

std::optional<VideoFastPath::Warp> VideoRecorder::computeStabilizerWarp(bool fastPathActive) {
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
    geom.outputWidth = demosaic.outputWidth();
    geom.outputHeight = demosaic.outputHeight();
    geom.sensorScale = demosaic.sensorScale();
    geom.resampled = demosaic.resampled() && !demosaic.liveAtBase();
    geom.warpShaderAvailable = fastPathActive && resources_.fast_ && resources_.fast_->warpAvailable();
    geom.turnShaderAvailable = fastPathActive && resources_.fast_ && resources_.fast_->turnAvailable();
    geom.levelHorizon = engine.levelHorizon();
    engine.setHorizonRenderable(geom.turnShaderAvailable);
    geom.focalPx = timing.focalPx;
    geom.stabZoom = engine.stabZoom();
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

    // Rawr 17U fork: OIS + gyro fusion, split mode (debug.rawr.ois_fusion=2, geometry/OisCentre.h). OIS stays on and
    // takes the fast shake; the warp corrects only the slow path: each slice's pitch/yaw correction is low-passed
    // (lowpassMs) and the low-passed OIS angle (reported principal point minus its resting average, at the slice's
    // time + offsetMs, x k) is taken out of it, before the solver, so its crop margins see what is applied. Roll is
    // left whole: OIS does not turn the image. Shift (sx, sy) px <-> rotation (y = -sx/f, x = sy/f), as the solver.
    float splitOisX = 0.0f, splitOisY = 0.0f;
    bool splitOisFound = false;
    if (const auto fusion = oisFusionSettings(); fusion.split && motion.valid && geom.focalPx > 0.0f) {
        // Centred low-pass, no lag: the frame is rendered ~10 frames late, so the gyro (and the lens reports) around
        // it are known; the correction and the OIS angle are averaged over +-lowpassMs (weights 1 2 3 2 1).
        static constexpr float kOffsets[5] = {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f};
        static constexpr float kWeights[5] = {1.0f / 9.0f, 2.0f / 9.0f, 3.0f / 9.0f, 2.0f / 9.0f, 1.0f / 9.0f};
        std::array<Vec3, kStabilizerSlices> avg{};
        Vec3 ois{};
        float oisWeight = 0.0f;
        for (int j = 0; j < 5; ++j) {
            const int64_t shiftNs = int64_t(kOffsets[j] * fusion.lowpassMs * 1.0e6f);
            StabilizerFrameMotion other = motion;
            if (shiftNs != 0) {
                auto q = query;
                q.midTimeNs += shiftNs;
                q.rowStartTimeNs += shiftNs;
                q.rowEndTimeNs += shiftNs;
                const auto sampled = engine.sampleFrame(q, std::max<int64_t>(0, timing.lookaheadNs - shiftNs));
                if (sampled.valid) other = sampled;
            }
            for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
                const Vec3 rv = other.sliceQuats[k].logMap();
                avg[k].x += rv.x * kWeights[j];
                avg[k].y += rv.y * kWeights[j];
            }
            const int64_t at = query.midTimeNs + shiftNs + int64_t(fusion.offsetMs * 1.0e6f);
            if (const auto shift = oisCentreLog().shiftAt(at)) {
                ois.y += -((*shift)[0] * fusion.kx) / geom.focalPx * kWeights[j];
                ois.x += ((*shift)[1] * fusion.ky) / geom.focalPx * kWeights[j];
                oisWeight += kWeights[j];
            }
        }
        if (oisWeight > 0.0f) {
            ois.x /= oisWeight;
            ois.y /= oisWeight;
            splitOisFound = true;
            splitOisX = -ois.y * geom.focalPx;
            splitOisY = ois.x * geom.focalPx;
        }
        for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
            Vec3 rv = motion.sliceQuats[k].logMap();
            rv.x = avg[k].x - ois.x;
            rv.y = avg[k].y - ois.y;  // rv.z (roll) whole
            motion.sliceQuats[k] = Quat::expMap(rv);
        }
        motion.midShake = motion.sliceQuats[kStabilizerSlices / 2].logMap();
    }

    // Rawr 17U fork: OIS + image stabilisation (debug.rawr.img_stab=1, geometry/ImagePath.h). OIS stays on; the
    // pitch/yaw correction is the measured image path around this frame (the worker measured it on the look-ahead
    // thumbnails) minus its smoothed version: a centred mean over +-look frames, then the slow smoothing (tauMs).
    // Roll and the per-slice rolling-shutter differential stay the gyro's. Shift (sx, sy) px <-> rotation
    // (y = -sx/f, x = sy/f), as the solver. A frame not measured yet keeps the gyro correction (state 3, logged).
    float imgCorrX = 0.0f, imgCorrY = 0.0f;
    int imgState = 0;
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
                out.z = img.roll == 2 ? -corrR * img.kr : (img.roll == 1 ? rv.z : 0.0f);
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
                out.z = img.roll == 2 ? -devR * img.kr : (img.roll == 1 ? rv.z : 0.0f);  // correction = -(rotation - smooth)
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

    // Rawr 17U fork: OIS + gyro fusion (geometry/OisCentre.h). OIS stays on; the frame's content was already moved by
    // the reported lens shift, which the gyro warp would correct again: the warp samples that much further (the
    // homography's source position plus the shift: rows 0/1 += shift/f * row 2, every slice). Clamped to +-200 px.
    if (const auto fusion = oisFusionSettings(); fusion.on && !fusion.split && plan.active && plan.subpixel &&
                                                     geom.focalPx > 0.0f) {
        const auto shift = oisCentreLog().shiftFor(timing.row0MidExposureNs, fusion.delayFrames);
        float dx = 0.0f, dy = 0.0f;
        if (shift) {
            dx = std::clamp((*shift)[0] * fusion.kx, -200.0f, 200.0f);
            dy = std::clamp((*shift)[1] * fusion.ky, -200.0f, 200.0f);
            const float ux = dx / geom.focalPx, uy = dy / geom.focalPx;
            for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
                auto& r0 = plan.warpRows[k * 3u + 0];
                auto& r1 = plan.warpRows[k * 3u + 1];
                const auto& r2 = plan.warpRows[k * 3u + 2];
                for (int c = 0; c < 3; ++c) {
                    r0[c] += ux * r2[c];
                    r1[c] += uy * r2[c];
                }
            }
            plan.midShiftX += dx;
            plan.midShiftY += dy;
        }
        auto& diag = stabilizerDiag();
        if (diag.active()) {
            char row[96];
            std::snprintf(row, sizeof row, "O,%lld,%.2f,%.2f,%d", static_cast<long long>(timing.row0MidExposureNs), dx,
                          dy, shift ? 1 : 0);
            diag.vendor(row);
        }
    }
    if (oisFusionSettings().split) {
        auto& diag = stabilizerDiag();
        if (diag.active()) {
            char row[96];
            std::snprintf(row, sizeof row, "O,%lld,%.2f,%.2f,%d", static_cast<long long>(timing.row0MidExposureNs),
                          splitOisX, splitOisY, splitOisFound ? 2 : 0);
            diag.vendor(row);
        }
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
    logDiag(plan);
    if (motion.valid) {
        __android_log_print(ANDROID_LOG_INFO, "RawrStab",
                            "STAB t=%lld want=%.2f,%.2f subpx=%d even=%d,%d room=%.0f,%.0f raw=%.2f,%.2f,%.3f "
                            "focal=%.1f roll=%.3f,%.3f zoom=%.3f maxRoll=%.2f damp=%.3f lead=%.1f",
                            static_cast<long long>(query.midTimeNs), -motion.midShake.y * geom.focalPx,
                            motion.midShake.x * geom.focalPx, plan.subpixel ? 1 : 0, plan.evenShiftX, plan.evenShiftY,
                            marginX, marginY, -motion.rawIntegrated.y * geom.focalPx,
                            motion.rawIntegrated.x * geom.focalPx, motion.rawIntegrated.z * 57.29578f, geom.focalPx,
                            -motion.midShake.z * 57.29578f, plan.appliedRollRad * 57.29578f, 1.0f / plan.scale,
                            plan.maxRollRad * 57.29578f, plan.dampingLambda, motion.bufferedLeadMs);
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

void VideoRecorder::record(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, uint32_t rawWidth,
                           uint32_t rawHeight, const VideoDemosaic::Frame& rawFrame,
                           const std::array<float, 9>& cameraToAp1, const tonemap::TonemapParams& params,
                           rawrcam::diagnostics::GpuTimingTracker& timing, const VideoProcessingConfig& activeConfig,
                           bool monitorEnabled, const std::function<VkCommandBuffer(VkCommandBuffer)>& splitSubmit,
                           const std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)>& sceneMeter,
                           const rawrcam::geometry::LensDistortionModel* lensDistortion,
                           const color::DcpProfilePtr& dcp, float dcpWeight1, uint32_t lensMirror) {
    if (!resources_.tonemap_ || imageIndex >= output_.images_.size() || frameSlot >= resources_.monitor_.size() ||
        ((rawWidth < output_.extent_.width || rawHeight < output_.extent_.height) &&
         !videoRawUnderfits(rawWidth, rawHeight, output_.extent_.width, output_.extent_.height)))
        throw std::runtime_error("video output unavailable or RAW geometry invalid");
    // Rawr 17U fork: a recording built to follow the zoom takes this frame's (before anything reads its geometry).
    resources_.demosaic_->setLiveZoom(rawrcam::camera::currentDigitalZoom());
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
    if (!resources_.fast_ || !resources_.fastBake_)
        fastReason = "unavailable";
    else if (!resources_.demosaic_->fastGeometry())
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
    else if (resources_.demosaic_->liveZoom() && !resources_.demosaic_->liveAtBase())
        fastReason = "zoom";  // Rawr 17U fork: zoomed in a recording that follows the zoom; back at 1x it returns.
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
    const auto warp = computeStabilizerWarp(fastReason == nullptr);
    if (!fastReason) {
        tonemap::TonemapRecordInfo bakeTone{};
        bakeTone.cameraToWorkingColumnMajor3x3 = cameraToAp1.data();
        bakeTone.params = params;
        const auto& buffer = *output_.yuvFrames_[imageIndex].buffer;
        if (warp && warp->active) {
            // The lens OIS is turned off only while frames are really being warped (NativeStabilizer.applied).
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            rawrcam::geometry::stabilizerAppliedNs().store(int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec,
                                                           std::memory_order_relaxed);
        }
        const VideoFastPath::EncoderTarget target{buffer.buffer,       buffer.yOffsetWords, buffer.yStrideWords,
                                                  buffer.cOffsetWords, buffer.cStrideWords, buffer.swapUV};
        const bool meterEnabled = static_cast<bool>(sceneMeter);
        resources_.fast_->record(command, frameSlot, developedFrame, *resources_.demosaic_, *resources_.fastBake_,
                                 bakeTone, target, output_.context_.queueFamily(),
                                 monitorEnabled ? resources_.monitor_[frameSlot].view : resources_.dummyMonitor_.view,
                                 monitorEnabled, meterEnabled, stagePool, warp ? &*warp : nullptr, [&] {
                                     const auto pipSpace = pipEncoding(params);
                                     output_.recordPip(command, imageIndex, pipSpace[0], pipSpace[1]);
                                 });
        if (sceneMeter)
            sceneMeter(command, resources_.fast_->meterView(frameSlot), resources_.fast_->meterWidth(),
                       resources_.fast_->meterHeight());
        timing.markVideoDemosaicDone(command, frameSlot);
        timing.markVideoPostDone(command, frameSlot);
        resources_.stagePending_[frameSlot] = true;
        finishFrame();
        return;
    }
    const int32_t fallbackShiftX = (warp && warp->active) ? (warp->evenShiftX & ~1) : 0;
    const int32_t fallbackShiftY = (warp && warp->active) ? (warp->evenShiftY & ~1) : 0;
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
    if (rawFrame.noiseProfileValid) {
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
            output_.extent_.width, output_.extent_.height, stage.outputView(), stage.sdrOutputView());
    }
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
}  // namespace rawrcam::video
