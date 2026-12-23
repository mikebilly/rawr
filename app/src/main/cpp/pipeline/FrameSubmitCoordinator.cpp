#include "video/VideoPathState.h"
#include "pipeline/BracketPreview.h"
#include "capture/single/AutoTrigger.h"
#include "pipeline/FrameSubmitCoordinator.h"
#include "video/ImageMotionWorker.h"
#include "geometry/ImagePath.h"
#include "pipeline/RingFillPolicy.h"
#include "camera/DigitalZoom.h"
#include "geometry/StabilizerDiag.h"
#include "geometry/StabilizerTuning.h"

#include <chrono>

#include "video/ContextKeptArea.h"
#include "video/VideoResamplePolicy.h"

#include <android/log.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <utility>

#include "color/ColorCalibration.h"
#include "develop/render/DenoiseProfile.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "diagnostics/probes/RawImportProbeOptions.h"
#include "diagnostics/timing/GpuTimingTracker.h"
#include "imaging/FrameLimits.h"
#include "imaging/FramePairer.h"
#include "imaging/Raw16CpuSnapshot.h"
#include "metadata/MetadataDiagnostics.h"
#include "pipeline/FrameSlotPool.h"
#include "pipeline/RawCpuUploadPool.h"
#include "pipeline/Raw16CpuCompatPolicy.h"
#include "pipeline/RawDevelopRecorder.h"
#include "presentation/SwapchainRenderer.h"
#include "raw_preview/RawPreview.hpp"
#include "imaging/LoficGrab.h"
#include "imaging/LoficViewfinderMerge.h"
#include "tonemap/TonemapMath.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "video/VideoLookahead.h"
#include "video/VideoSession.h"
#include "video_pipeline/VideoCrop.h"
#include "vulkan/GlesRawBridgePolicy.h"
#include "vulkan/RawAhbImporter.h"
#include "vulkan/Synchronization.h"
#include "vulkan/VulkanContext.h"

namespace rawrcam::pipeline {
namespace {
constexpr const char* kTag = "RawrCamNative";
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)

void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
    }
}

int64_t clockNs(clockid_t clock) {
    timespec now{};
    clock_gettime(clock, &now);
    return int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

// The sensor timestamp on the encoder's clock (CLOCK_MONOTONIC), so the
// encoded PTS records capture time rather than when the frame was queued.
int64_t encoderTimestampNs(const rawrcam::metadata::FrameMetadataSnapshot& metadata, uint64_t sensorNs) {
    const bool boottime = metadata.cameraContext && metadata.cameraContext->sensorTimestampRealtime;
    const int64_t offset = boottime ? clockNs(CLOCK_BOOTTIME) - clockNs(CLOCK_MONOTONIC) : 0;
    return static_cast<int64_t>(sensorNs) - offset;
}

// Gyro stabilisation looks up the 3D rotation across each frame's rolling-shutter readout window on CLOCK_BOOTTIME,
// updates camera sensor orientation / facing, and resolves live focal length in RAW pixels (supporting continuous zoom).
// recorded: false for a viewfinder-only frame, which stays out of the diagnostic log (one F row per video frame).
void markStabilizerFrame(const rawrcam::metadata::FrameMetadataSnapshot& metadata, uint64_t sensorNs,
                         uint32_t rawWidth, uint32_t rawHeight, bool recorded = true) {
    auto& engine = rawrcam::geometry::stabilizerEngine();
    auto& diag = rawrcam::geometry::stabilizerDiag();
    const bool logging = recorded && diag.active();
    if (!engine.enabled() && !logging) return;
    const auto* c = metadata.cameraContext.get();
    if (c && engine.enabled()) {
        engine.setCameraAxes(c->geometry.sensorOrientationDegrees, c->lensFacing);
    }
    const bool boottime = c && c->sensorTimestampRealtime;
    const int64_t toBoot = boottime ? 0 : clockNs(CLOCK_BOOTTIME) - clockNs(CLOCK_MONOTONIC);
    const int64_t row0MidExposureNs = static_cast<int64_t>(sensorNs) + toBoot + metadata.exposureTimeNs / 2;
    const int64_t skewNs = metadata.rollingShutterSkewNs > 0 ? metadata.rollingShutterSkewNs : 8'000'000LL;
    float focalPx = 0.0f;
    if (c && c->sensorPhysicalSizeMm[0] > 0.0f && rawWidth > 0) {
        const float focalMm = (metadata.focalLengthMm && *metadata.focalLengthMm > 0.0f)
                                  ? *metadata.focalLengthMm
                                  : (!c->availableFocalLengthsMm.empty() ? c->availableFocalLengthsMm.front() : 0.0f);
        float activeWidthMm = c->sensorPhysicalSizeMm[0];
        if (c->geometry.pixelArrayWidth > 0 && rawrcam::metadata::validRect(c->geometry.activeArray)) {
            const uint32_t activeW = rawrcam::metadata::rectWidth(c->geometry.activeArray);
            if (activeW > 0 && activeW <= c->geometry.pixelArrayWidth) {
                activeWidthMm *= float(activeW) / float(c->geometry.pixelArrayWidth);
            }
        }
        if (focalMm > 0.0f && activeWidthMm > 0.0f) {
            focalPx = focalMm / activeWidthMm * float(rawWidth);
        }
        // Rawr 17U fork: the lens's own calibration (LENS_INTRINSIC_CALIBRATION fx, active-array pixels) when it
        // has one: the nominal focal length was 3.4% short on the 17U 1x (2722 vs 2816 px; the video measured
        // ~2800 px/rad, Dec 12). Scaled by the frame's focal length over the nominal one for zoom lenses.
        const auto& in = c->lensIntrinsicCalibration;
        const uint32_t activeW = rawrcam::metadata::validRect(c->geometry.activeArray)
                                     ? rawrcam::metadata::rectWidth(c->geometry.activeArray)
                                     : c->geometry.pixelArrayWidth;
        const float nominalMm = !c->availableFocalLengthsMm.empty() ? c->availableFocalLengthsMm.front() : 0.0f;
        if (in.size() == 5 && in[0] > 0.0f && activeW > 0 && focalPx > 0.0f) {
            const float zoomRatio = (nominalMm > 0.0f && focalMm > 0.0f) ? focalMm / nominalMm : 1.0f;
            const float calibrated = in[0] * float(rawWidth) / float(activeW) * zoomRatio;
            // Only a plausible calibration (within 15% of the nominal one) replaces it.
            if (std::fabs(calibrated / focalPx - 1.0f) < 0.15f) focalPx = calibrated;
        }
    }
    if (logging) {
        // Rawr 17U fork: stabilisation diagnostic log (geometry/StabilizerDiag.h).
        if (c) {
            char ctx[768];
            const auto& in = c->lensIntrinsicCalibration;
            const auto& d = c->lensDistortion;
            std::snprintf(ctx, sizeof ctx,
                          "# camera id=%s lens=%s orientation=%d facing=%d ts_realtime=%d phys_mm=%.4f,%.4f "
                          "pixel_array=%u active=%d,%d,%d,%d focal_list=%.4f intrinsic=%s%.2f,%.2f,%.2f,%.2f,%.4f "
                          "distortion=%s%.5f,%.5f,%.5f,%.5f,%.5f raw=%ux%u",
                          c->cameraId.c_str(), c->lensId.c_str(), c->geometry.sensorOrientationDegrees, c->lensFacing,
                          c->sensorTimestampRealtime ? 1 : 0, c->sensorPhysicalSizeMm[0], c->sensorPhysicalSizeMm[1],
                          c->geometry.pixelArrayWidth, c->geometry.activeArray.left, c->geometry.activeArray.top,
                          c->geometry.activeArray.right, c->geometry.activeArray.bottom,
                          c->availableFocalLengthsMm.empty() ? 0.0f : c->availableFocalLengthsMm.front(),
                          in.size() == 5 ? "" : "none:", in.size() == 5 ? in[0] : 0.0f, in.size() == 5 ? in[1] : 0.0f,
                          in.size() == 5 ? in[2] : 0.0f, in.size() == 5 ? in[3] : 0.0f, in.size() == 5 ? in[4] : 0.0f,
                          d.size() == 5 ? "" : "none:", d.size() == 5 ? d[0] : 0.0f, d.size() == 5 ? d[1] : 0.0f,
                          d.size() == 5 ? d[2] : 0.0f, d.size() == 5 ? d[3] : 0.0f, d.size() == 5 ? d[4] : 0.0f,
                          rawWidth, rawHeight);
            diag.context(ctx);
        }
        rawrcam::geometry::StabDiagFrame f{};
        f.sensorNs = static_cast<int64_t>(sensorNs);
        f.row0MidBootNs = row0MidExposureNs;
        f.encoderNs = encoderTimestampNs(metadata, sensorNs);
        f.exposureNs = metadata.exposureTimeNs;
        f.skewNs = metadata.rollingShutterSkewNs;
        f.ordinal = metadata.frameOrdinal;
        f.focalMm = metadata.focalLengthMm ? *metadata.focalLengthMm : 0.0f;
        f.focalPx = focalPx;
        f.rawWidth = rawWidth;
        f.rawHeight = rawHeight;
        f.ois = rawrcam::geometry::stabilizerOisReported().load(std::memory_order_relaxed);
        f.zoom = rawrcam::camera::frameDigitalZoom(c ? c->lensId : std::string(), rawrcam::camera::ZoomReader::Peek);
        f.iso = int(metadata.sensitivity);
        diag.frame(f);
    }
    if (!engine.enabled()) return;
    rawrcam::geometry::stabilizerLiveFrame().store({row0MidExposureNs, skewNs, focalPx, 0});
}
}  // namespace

FrameSubmitCoordinator::FrameSubmitCoordinator(rawrcam::vulkan::VulkanContext& vulkanContext,
                                               pipeline::FrameSlotPool& frameSlots,
                                               rawrcam::diagnostics::GpuTimingTracker& performanceTracker,
                                               RealtimeResources& resources,
                                               rawrcam::presentation::SwapchainRenderer& presentationRenderer,
                                               FrameLifecyclePort& lifecyclePort, FrameCapturePort& capturePort,
                                               FrameDiagnosticsPort& diagnosticsPort, std::mutex& queueSubmitMutex,
                                               std::string filesDir)
    : vulkanContext_(vulkanContext),
      frameSlots_(frameSlots),
      performanceTracker_(performanceTracker),
      resources_(resources),
      swapchainRenderer_(presentationRenderer),
      lifecyclePort_(lifecyclePort),
      capturePort_(capturePort),
      diagnosticsPort_(diagnosticsPort),
      queueSubmitMutex_(queueSubmitMutex),
      filesDir_(std::move(filesDir)),
      framePairer_(std::make_unique<rawrcam::imaging::FramePairer>()) {}

FrameSubmitCoordinator::~FrameSubmitCoordinator() = default;

void FrameSubmitCoordinator::configure(const FrameSubmitConfiguration& config) {
    config_ = config;
    config_.diagnosticMode = diagnosticMode_;
    config_.experimentalZeroCopy = experimentalZeroCopy_;
    configured_ = true;
    cpuUpload_.initialize(vulkanContext_.physicalDevice(), vulkanContext_.device(), vulkanContext_.queueFamily());
    // `adb shell setprop debug.rawr.force_cpu_ingress 1` exercises the CPU
    // upload path on devices whose GPU import works.
    {
        char value[PROP_VALUE_MAX]{};
        const bool forced = __system_property_get("debug.rawr.force_cpu_ingress", value) > 0 && value[0] == '1';
        if (forced) forceCpuIngress_.store(true, std::memory_order_relaxed);
        // Exercises the RAW16 GPU buffer copy on devices whose image import works.
        if (__system_property_get("debug.rawr.raw16_buffer_ingress", value) > 0 && value[0] == '1')
            raw16ImageImportLatched_.store(true, std::memory_order_relaxed);
        // GLES bridge for drivers whose Vulkan refuses RAW16 AHBs (vulkan/GlesRawBridge.h): only on
        // the devices it was validated on, unless `debug.rawr.gles_bridge` says otherwise
        // (vulkan/GlesRawBridgePolicy.h). Off, the RAW16 ingress below is unchanged.
        char device[PROP_VALUE_MAX]{};
        char bridge[PROP_VALUE_MAX]{};
        __system_property_get("ro.product.device", device);
        const char setting = __system_property_get("debug.rawr.gles_bridge", bridge) > 0 ? bridge[0] : '\0';
        bridgeEnabled_.store(rawrcam::vulkan::glesBridgeAllowed(device, setting));
        if (!bridgeEnabled_.load()) bridgeSelected_.store(false);
        // The RAW10 half of the bridge decodes packed MIPI bytes in a compute shader; one property can
        // take it out on data that misbehaves while the RAW16 pack keeps working.
        char raw10Bridge[PROP_VALUE_MAX]{};
        const bool raw10Off =
            __system_property_get("debug.rawr.gles_bridge_raw10", raw10Bridge) > 0 && raw10Bridge[0] == '0';
        raw10BridgeEnabled_.store(rawrcam::vulkan::glesBridgeAllowed(device, setting) && !raw10Off);
        if (!raw10BridgeEnabled_.load()) raw10BridgeSelected_.store(false);
        // A new configuration gets one more chance at the bridge, as the RAW16 path does.
        if (raw10BridgeEnabled_.load()) raw10BridgeBroken_.store(false, std::memory_order_relaxed);
        raw10ParityEnabled_ = __system_property_get("debug.rawr.raw10_parity", value) > 0 && value[0] == '1';
        // One bridge report per configuration: a lens switch reopens at another stride and should say so.
        raw10BridgeLogged_ = false;
        raw10GpuUnpackLogged_ = false;
    }
    packed14GpuUnpackLogged_ = false;
    cpuUpload_.configure(config_.rawWidth, config_.rawHeight);
    cpuUpload_.configureRemosaic(config_.cfaBlock, config_.cfa, config_.cfaQuality, config_.cfaBlack);
    cpuIngressActive_.store(false, std::memory_order_relaxed);
    // RAW16 geometries with no usable GPU ingress on this device read on the CPU for this
    // configuration only (pipeline/Raw16CpuCompatPolicy.h); a lens switch re-evaluates it.
    {
        char device[PROP_VALUE_MAX]{};
        char compat[PROP_VALUE_MAX]{};
        __system_property_get("ro.product.device", device);
        const char setting = __system_property_get("debug.rawr.raw16_cpu_compat", compat) > 0 ? compat[0] : '\0';
        raw16CpuCompatLatched_.store(
            rawrcam::pipeline::raw16CpuCompat(device, config_.rawWidth, setting), std::memory_order_relaxed);
    }
    raw16GpuCopyDeferredLogged_ = false;
    pipelineAuditMetadataCount_ = 0;
    capturePort_.configureMultiframe(config_.rawWidth, config_.rawHeight, config_.cfa);
    pipelineAuditPairCount_ = 0;
    pipelineAuditSubmitCount_ = 0;
    metadataDiagnosticCount_ = 0;
    framePairer_->clear();
}

void FrameSubmitCoordinator::releaseLookahead() noexcept {
    if (lookahead_) {
        (void)vulkanContext_.waitIdle();
        lookahead_.reset();
    }
    lookaheadRecording_ = -1;
    lookaheadIdleFrames_ = 0;
    lookaheadDrainBudgetNs_.store(0, std::memory_order_relaxed);
}

void FrameSubmitCoordinator::drainLookahead() noexcept {
    const int64_t windowNs = lookaheadDrainBudgetNs_.load(std::memory_order_relaxed);
    if (windowNs <= 0) return;  // no ring in this recording, or its drain already ran
    std::unique_lock<std::mutex> lock(lookaheadDrainMutex_);
    lookaheadDrain_.store(1);
    const auto budget = std::chrono::nanoseconds(std::min<int64_t>(windowNs + 400'000'000, 2'000'000'000));
    const bool done = lookaheadDrainCv_.wait_for(lock, budget, [&] { return lookaheadDrain_.load() == 3; });
    lookaheadDrain_.store(0);
    lookaheadDrainBudgetNs_.store(0, std::memory_order_relaxed);  // this recording is ending: no second wait
    lifecyclePort_.postDiagnostic(done ? "STAB_LOOKAHEAD_DRAINED" : "STAB_LOOKAHEAD_DRAIN_TIMEOUT");
}

void FrameSubmitCoordinator::resetConfiguration() noexcept {
    // Teardown / background release: the look-ahead ring holds hundreds of MB.
    releaseLookahead();
    capturePort_.resetMultiframe();
    configured_ = false;
    config_ = {};
    framePairer_->clear();
}

rawrcam::video::VideoLookahead* FrameSubmitCoordinator::lookaheadForRecording() {
    const int64_t recording = videoOutput_ ? videoOutput_->startedAtNs() : -1;
    lookaheadIdleFrames_ = 0;
    // (Re)builds the ring for the current RAW geometry. The GPU may still read the old ring: wait for it first.
    const auto build = [&](uint32_t count) -> rawrcam::video::VideoLookahead* {
        try {
            if (lookahead_) {
                (void)vulkanContext_.waitIdle();
                lookahead_.reset();
            }
            lookaheadWarmupFrames_ = 0;  // a new ring fills again
            lookaheadInWidth_ = lookaheadOutWidth_ = 0;
            const uint32_t capacity = lookaheadCapacityWidth();
            const int64_t buildStartNs = clockNs(CLOCK_MONOTONIC);
            // debug.rawr.img_motion=1: thumbnails for the image-motion tracker (OIS + image stabilisation, step 1).
            char imgMotion[PROP_VALUE_MAX] = {};
            const bool thumbs = (__system_property_get("debug.rawr.img_motion", imgMotion) > 0 && imgMotion[0] == '1') ||
                                rawrcam::geometry::imageStabSettings().on;
            pendingThumbs_.clear();
            lookahead_ = std::make_unique<rawrcam::video::VideoLookahead>(
                vulkanContext_.physicalDevice(), vulkanContext_.device(), capacity, config_.rawHeight, count, thumbs);
            lookaheadBuildMs_ = (clockNs(CLOCK_MONOTONIC) - buildStartNs) / 1'000'000;
            lifecyclePort_.postDiagnostic("STAB_LOOKAHEAD active frames=" + std::to_string(count) +
                                          " raw=" + std::to_string(config_.rawWidth) + "x" +
                                          std::to_string(config_.rawHeight) + " capacity=" + std::to_string(capacity));
            return lookahead_.get();
        } catch (const std::exception& e) {
            lookahead_.reset();
            lookaheadFailed_ = true;
            lookaheadDrainBudgetNs_.store(0, std::memory_order_relaxed);
            LOGE("STAB_LOOKAHEAD_FAILED %s", e.what());
            lifecyclePort_.postDiagnostic(std::string("STAB_LOOKAHEAD_FAILED ") + e.what());
            return nullptr;
        }
    };
    // The frame count is latched for the whole recording (switching mid-clip would drop or repeat frames), but the
    // ring must always hold the RAW it copies: a geometry change mid-clip it cannot hold (another height, a wider RAW)
    // rebuilds it and warms up again. Rawr 17U fork (Dec 24): a narrower RAW of the same height (camera 0's Tele,
    // 4080 wide beside 4096) fits, so a Tele switch keeps the buffered frames.
    if (recording == lookaheadRecording_) {
        if (lookaheadFailed_ || !lookahead_) return nullptr;
        if (lookahead_->accepts(config_.rawWidth, config_.rawHeight, lookahead_->frames()) &&
            (lookahead_->capacityWidth() == config_.rawWidth || stabRingShared()))
            return lookahead_.get();
        LOGI("STAB_LOOKAHEAD_REBUILD raw=%ux%u ring=%ux%u (does not fit: buffered frames dropped)", config_.rawWidth,
             config_.rawHeight, lookahead_->capacityWidth(), lookahead_->ringHeight());
        return build(lookahead_->frames());
    }
    lookaheadRecording_ = recording;
    lookaheadFailed_ = false;
    lookaheadLastRow0Ns_ = 0;
    lookaheadIntervalNs_ = 0.0;
    lookaheadIntervalRejects_ = 0;
    lookaheadDrained_ = false;
    lookaheadWarmupFrames_ = 0;
    lookaheadDrainBudgetNs_.store(0, std::memory_order_relaxed);
    {
        // A drain left over from the previous recording (timed out mid-step) must not stop this one.
        std::lock_guard<std::mutex> lock(lookaheadDrainMutex_);
        if (lookaheadDrain_.load() != 1) lookaheadDrain_.store(0);
    }
    // Image stabilisation needs a 20-frame look-ahead (geometry/ImagePath.h); the gyro-only one keeps its setting.
    const int frames = rawrcam::geometry::imageStabSettings().on
                           ? std::max(rawrcam::geometry::stabilizerTuning().lookaheadFrames,
                                      rawrcam::geometry::kImageStabLookaheadFrames)
                           : rawrcam::geometry::stabilizerTuning().lookaheadFrames;
    // Only when the warp can apply to this recording's geometry: otherwise the ring would cost memory, a late
    // viewfinder and the clip's last frames for nothing.
    const bool wanted = frames > 0 && rawrcam::geometry::stabilizerEngine().enabled() && videoOutput_ &&
                        videoOutput_->yuvOutput() && videoOutput_->stampsPresentTime() &&
                        videoOutput_->stabilizerWarpPossible();
    if (!wanted) {
        if (lookahead_) {
            (void)vulkanContext_.waitIdle();  // first frame of a recording: the old ring may still be read
            lookahead_.reset();
        }
        lookaheadFailed_ = true;
        return nullptr;
    }
    const uint32_t count = static_cast<uint32_t>(frames);
    if (lookahead_ && lookahead_->accepts(lookaheadCapacityWidth(), config_.rawHeight, count)) {
        lookahead_->reset();
        lookaheadInWidth_ = lookaheadOutWidth_ = 0;
        return lookahead_.get();
    }
    return build(count);
}

uint32_t FrameSubmitCoordinator::lookaheadCapacityWidth() const {
    // The widest RAW of this height the recording can switch to: this lens's, or another camera 0 lens's whose stage
    // was asked for (VideoSession::prebuildLens). Bounded to 1/8 wider than this lens's (a few MB a slot at 4K).
    // `adb shell setprop debug.rawr.stab_ring 0`: the ring holds only its own lens's width (rebuilt at a Tele switch).
    uint32_t capacity = config_.rawWidth;
    if (videoOutput_ && stabRingShared()) {
        const uint32_t other = videoOutput_->lensRawWidthMax(config_.rawHeight);
        if (other > capacity && other <= config_.rawWidth + config_.rawWidth / 8u) capacity = other;
    }
    return capacity;
}

bool FrameSubmitCoordinator::stabRingShared() {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get("debug.rawr.stab_ring", value);
    return value[0] != '0';
}

bool FrameSubmitCoordinator::selectVideoRawStage(uint32_t rawWidth, uint32_t rawHeight,
                                                 const rawrcam::metadata::CameraContextMetadata* context) {
    if (!videoOutput_) return true;
    const auto kept = context ? rawrcam::video::contextKeptArea(rawWidth, rawHeight, *context,
                                                                videoHighFps_.load(std::memory_order_relaxed))
                              : rawrcam::video::VideoKeptArea{};
    return videoOutput_->selectRawStage(rawWidth, rawHeight, kept, context != nullptr);
}

void FrameSubmitCoordinator::shutdownDeviceResources() noexcept {
    lookahead_.reset();
    resetConfiguration();
    releaseCpuUpload();
    capturePort_.shutdownMultiframe();
}

void FrameSubmitCoordinator::clearPairing() noexcept { framePairer_->clear(); }

bool FrameSubmitCoordinator::videoActive() const noexcept {
    return videoOutput_ && videoOutput_->ready() && config_.diagnosticMode == 0u;
}

void FrameSubmitCoordinator::trimPairer() {
    // While a full-size still is in flight, hold its viewfinder copy (and the
    // frames behind it) until the still's late result pairs it.
    // Rawr 17U fork: the LOFIC lens (Camera2 Java session) delivers each frame's result about a frame after its
    // RAW, so with one waiting image the next RAW evicted it before its result came: PAIRER_PRESSURE ~28 drops/s,
    // a 3-9 fps viewfinder from a 30 fps camera. It keeps up to kMaxPairerImagesLofic waiting (the reader's ingress
    // queue gives them up, SessionSurfaces createRawReader). The 15U's 95mm 50MP HR (a photo output plus a fixed
    // companion) does the same: PAIRER_PRESSURE logged every 4 s, ~30 drops/s, a stuttering viewfinder.
    // Rawr 17U fork, from mikebilly's PR #18 (Dec 13): until a session's first frame pairs, the companion YUV stream
    // is still in the requests (NativeCameraController::framePaired detaches it on that first pair) and it makes the
    // results late. At 60 fps a result more than one frame late meant every RAW was evicted before its result came:
    // nothing paired, so the companion was never detached and the viewfinder stayed black for seconds to minutes
    // after a resume (17U, video mode). Nothing is in flight before the first pair, so those images may wait here.
    const bool firstPairPending = firstPairGeneration_.load(std::memory_order_relaxed) != config_.generation;
    const bool late = packed14_.load(std::memory_order_relaxed) || lateResults_.load(std::memory_order_relaxed) ||
                      firstPairPending;
    // Audit 12 (frame loss): while recording, a RAW whose result is more than a frame late was evicted (~0.3-0.4% of a
    // 4K60 take). `adb shell setprop debug.rawr.video_pairer 2` lets two wait while recording (it takes the readers'
    // last spare image); on by default since the lens13 phone test (54 vs 64 frames lost over 3 takes, no maxImages
    // starvation); `0` turns it off.
    static std::atomic<int64_t> pairerPropAtMs{-1};
    static std::atomic<int> pairerPropValue{2};
    if (const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        nowMs - pairerPropAtMs.load(std::memory_order_relaxed) > 2000) {
        char value[PROP_VALUE_MAX] = {};
        __system_property_get("debug.rawr.video_pairer", value);
        pairerPropValue.store(value[0] == '0' ? 0 : 2, std::memory_order_relaxed);
        pairerPropAtMs.store(nowMs, std::memory_order_relaxed);
    }
    const size_t videoPairer = videoActive() && pairerPropValue.load(std::memory_order_relaxed) == 2 ? 2 : 0;
    const size_t maxImages = capturePort_.fullSizeStillPending() ? kMaxPairerImagesFullSize
                             : late ? kMaxPairerImagesLofic
                                    : std::max(kMaxPairerImages, videoPairer);
    const uint64_t dropped = framePairer_->trim(maxImages, kMaxPairerMetadata);
    performanceTracker_.recordDropped(dropped);
    if (videoActive()) videoDropReasons_.pairer += dropped;
    if (dropped > 0 && pairerPressureLogCount_ % 120 == 0) {
        LOGI("PAIRER_PRESSURE dropped=%llu pendingImages=%zu pendingMetadata=%zu", (unsigned long long)dropped,
             framePairer_->imageCount(), framePairer_->metadataCount());
    }
    if (dropped > 0) ++pairerPressureLogCount_;
}

bool FrameSubmitCoordinator::submitMetadata(const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
    if (!configured_ || !metadata.cameraContext ||
        metadata.cameraContext->cameraContextGeneration != config_.generation) {
        return false;
    }
    if (metadata.cameraContext->geometry.rawBufferWidth != config_.rawWidth ||
        metadata.cameraContext->geometry.rawBufferHeight != config_.rawHeight ||
        metadata.cameraContext->rawPreviewCfa != config_.cfa) {
        return false;
    }

    const auto colorState =
        rawrcam::color::deriveFrameColorTransform(metadata, rawrcam::color::parsePreviewColorMode(colorMode_));
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().setCurrentCameraId(
        std::atoi(metadata.cameraContext->cameraId.c_str()));
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
        rawrcam::diagnostics::RuntimeTraceStage::Metadata, metadata.timestampNs, metadata.frameOrdinal, -1,
        metadata.exposureTimeNs, metadata.sensitivity, 0, 0, std::atoi(metadata.cameraContext->cameraId.c_str()));
    framePairer_->putMetadata(metadata.timestampNs, rawrcam::imaging::FrameRenderMetadata{metadata, colorState});

    if (pipelineAuditMetadataCount_ < 6) {
        ++pipelineAuditMetadataCount_;
        lifecyclePort_.postAudit(
            "PIPELINE_METADATA_ACCEPTED generation=" + std::to_string(metadata.cameraContext->cameraContextGeneration) +
            " timestampNs=" + std::to_string(metadata.timestampNs) +
            " raw=" + std::to_string(metadata.cameraContext->geometry.rawBufferWidth) + "x" +
            std::to_string(metadata.cameraContext->geometry.rawBufferHeight) + " whiteSource=" +
            rawrcam::metadata::effectiveWhiteLevelSourceName(metadata.effectiveWhiteLevelSource));
    }
    if (metadataDiagnosticCount_ < 3) {
        lifecyclePort_.postDiagnostic(rawrcam::metadata::describe(metadata));
        lifecyclePort_.postDiagnostic(rawrcam::color::describe(colorState, metadata));
        ++metadataDiagnosticCount_;
    }

    tryPair(metadata.timestampNs);
    trimPairer();
    return true;
}

void FrameSubmitCoordinator::onRawFrame(rawrcam::imaging::RawFrameLease frame) {
    if (!configured_ || frame.get().generation != config_.generation) {
        performanceTracker_.recordDropped();
        if (videoActive()) ++videoDropReasons_.stale;
        return;
    }

    const uint64_t key = frame.get().timestampNs;
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(rawrcam::diagnostics::RuntimeTraceStage::RawImage,
                                                                  key);
    framePairer_->putImage(key, std::move(frame));
    tryPair(key);
    trimPairer();
}

void FrameSubmitCoordinator::tryPair(uint64_t timestampNs) {
    rawrcam::imaging::MatchedFrame matched{};
    if (!framePairer_->takeMatched(timestampNs, &matched)) return;
    pairedGeneration_.store(config_.generation, std::memory_order_release);
    firstPairGeneration_.store(config_.generation, std::memory_order_relaxed);  // mikebilly's PR #18, see trimPairer
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
        rawrcam::diagnostics::RuntimeTraceStage::Paired, matched.timestampNs, matched.metadata.snapshot.frameOrdinal,
        -1, matched.metadata.snapshot.exposureTimeNs, matched.metadata.snapshot.sensitivity, 0, 0,
        std::atoi(matched.metadata.snapshot.cameraContext->cameraId.c_str()));

    if (pipelineAuditPairCount_ < 6) {
        ++pipelineAuditPairCount_;
        lifecyclePort_.postAudit("PIPELINE_FRAME_PAIR_MATCHED generation=" + std::to_string(config_.generation) +
                                 " timestampNs=" + std::to_string(timestampNs) + " effectiveWhiteLevel=" +
                                 std::to_string(matched.metadata.snapshot.effectiveWhiteLevel) + " whiteSource=" +
                                 rawrcam::metadata::effectiveWhiteLevelSourceName(
                                     matched.metadata.snapshot.effectiveWhiteLevelSource));
    }

    (void)submitMatchedFrame(matched);
}

bool FrameSubmitCoordinator::submitMatchedFrame(rawrcam::imaging::MatchedFrame& matched) {
    auto& image = matched.image;
    auto& meta = matched.metadata;
    const uint64_t timestampNs = matched.timestampNs;

    // Calibration and its transition frames must never reach presentation,
    // scopes, the ZSL ring, or a pending single-frame capture. The camera has
    // already consumed their results for ISO calibration. Keep the previous
    // displayed image; the lease releases the camera buffer/fence unimported.
    if (meta.snapshot.suppressPreview ||
        meta.snapshot.optimizedStillRequestId == metadata::kSensitivityProbeRequestId) {
        return false;
    }

    auto applyCpuSnapshotFence = [&](int gpuAcquireFenceFd, const char* failureTag) -> bool {
        if (gpuAcquireFenceFd == -2) {
            lifecyclePort_.postDiagnostic(std::string(failureTag) + " timestampNs=" + std::to_string(timestampNs));
            image.reset();
            performanceTracker_.recordDropped();
            return false;
        }
        image.resetFence(gpuAcquireFenceFd);
        return true;
    };

    capturePort_.advanceStill();
    lifecyclePort_.finalizeDetachedStill();
    if (diagnosticsPort_.cpuCopyNeedsSample()) {
        const auto outcome = diagnosticsPort_.sampleCpuCopy(image.image(), image.ahb(), image.fence(), timestampNs);
        if (!applyCpuSnapshotFence(outcome.frameRejected ? -2 : outcome.fenceFd,
                                   "CPU_RAW_COPY_PROBE_FRAME_REJECTED reason=cpu_unlock_failed")) {
            return false;
        }
        if (!outcome.copied) {
            lifecyclePort_.postDiagnostic("CPU_RAW_COPY_PROBE_FRAME_NOT_SAMPLED timestampNs=" +
                                          std::to_string(timestampNs));
        }
    }

    const bool fullSizeCopy = capturePort_.isFullSizeStillCopy(meta.snapshot);
    if (fullSizeCopy) capturePort_.observeFullSizeStillCopy(meta.snapshot, meta.colorState);
    const bool accepted = !fullSizeCopy &&
                          submitAhb(timestampNs, image, meta.snapshot.blackLevelPhysicalRggb,
                                    meta.snapshot.effectiveWhiteLevel, meta.colorState.baselineWbRggb,
                                    meta.colorState.cameraToLinearSrgbRowMajor, meta.snapshot, meta.colorState);
    if (capturePort_.isStillCaptureRequested() &&
        !metadata::isMultiframeBracketRequest(meta.snapshot.optimizedStillRequestId.value_or(0))) {
        const bool claimed =
            capturePort_.deferSubmittedFrame(meta.snapshot, meta.colorState, tonemapParams_,
                                             lifecyclePort_.postGainFor(meta.snapshot), filmSimEnabled_, filmLook_);
        if (claimed && !accepted &&
            capturePort_.beginDeferredSnapshot(image.image(), image.ahb(), timestampNs, image.fence())) {
            // An unavailable/background swapchain must not prevent RAW acquisition.
            // The worker waits on the camera fence, then releases the image it now owns.
            (void)image.takeImage().release();
        }
        lifecyclePort_.finalizeDetachedStill();
    }
    if (pipelineAuditSubmitCount_ < kPipelineAuditFrames) {
        ++pipelineAuditSubmitCount_;
        lifecyclePort_.postAudit(std::string("PIPELINE_GPU_SUBMIT_RESULT generation=") +
                                 std::to_string(config_.generation) + " timestampNs=" + std::to_string(timestampNs) +
                                 " accepted=" + (accepted ? "true" : "false"));
    }

    image.reset();
    return accepted;
}

// Rawr 17U fork (Dec 23, audit 10): log only. With the PTS guard on this never fires; if it does, something reorders
// frames after the acquire (the look-ahead) and the guard belongs at the present.
void FrameSubmitCoordinator::notePresentedPts(uint64_t pts) {
    if (lastPresentedPtsNs_ != 0 && pts <= lastPresentedPtsNs_)
        lifecyclePort_.postDiagnostic("VIDEO_PTS_NONMONOTONIC_PRESENT pts=" + std::to_string(pts) +
                                      " last=" + std::to_string(lastPresentedPtsNs_));
    lastPresentedPtsNs_ = pts;
}

std::optional<FrameSubmitCoordinator::AcquiredSubmit> FrameSubmitCoordinator::acquireSubmitSlot(
    const SubmitParams& params, pipeline::FrameSlot* slot, uint32_t slotIndex) {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    const auto& metadata = *params.metadata;

    if (!params.ahb || !resources_.importer()) {
        throw std::runtime_error("RAW AHardwareBuffer/importer is null");
    }
    rawrcam::vulkan::ImportedRaw& raw = ingestRaw(params, slotIndex);

    std::optional<uint32_t> videoIndex;
    // Frames captured before the encoder swapchain existed predate the
    // recording; stamping them would put PTS before the file's start.
    const int64_t liveEncoderNs = encoderTimestampNs(metadata, params.timestampNs);
    const bool preRoll = videoOutput_ && videoOutput_->ready() && videoOutput_->stampsPresentTime() &&
                         liveEncoderNs < videoOutput_->startedAtNs();
    if (videoOutput_ && videoOutput_->ready() && config_.diagnosticMode == 0u && !preRoll) {
        if (videoPtsRecording_ != videoOutput_->startedAtNs()) {  // a new recording
            videoPtsRecording_ = videoOutput_->startedAtNs();
            lastVideoPtsNs_ = std::numeric_limits<int64_t>::min();
            lastPresentedPtsNs_ = 0;
            videoPtsGuardLogged_ = 0;
            char value[PROP_VALUE_MAX]{};
            videoPtsGuard_ = !(__system_property_get("debug.rawr.pts_guard", value) > 0 && value[0] == '0');
        }
        const auto videoExtent = videoOutput_->extent();
        // Rawr 17U fork (Dec 23, audit 10): a frame at or before the last one encoded is dropped (MediaMuxer refuses a
        // PTS that goes back; at a camera 0 switch the new lens's first frames can be older than the old lens's last).
        // Its time span is covered by the frames already encoded: no hole in the timeline. Counted as stale.
        if (videoPtsGuard_ && liveEncoderNs <= lastVideoPtsNs_) {
            ++videoDrops_;
            ++videoDropReasons_.stale;
            if (videoPtsGuardLogged_++ < 16)
                lifecyclePort_.postDiagnostic("VIDEO_PTS_GUARD_DROP encoderNs=" + std::to_string(liveEncoderNs) +
                                              " lastNs=" + std::to_string(lastVideoPtsNs_) + " behindUs=" +
                                              std::to_string((lastVideoPtsNs_ - liveEncoderNs) / 1000) +
                                              " generation=" + std::to_string(config_.generation) +
                                              " ordinal=" + std::to_string(metadata.frameOrdinal));
        } else if ((videoExtent.width <= config_.rawWidth && videoExtent.height <= config_.rawHeight) ||
                   rawrcam::video::videoRawUnderfits(config_.rawWidth, config_.rawHeight, videoExtent.width,
                                                     videoExtent.height)) {
            // Rawr 17U fork: a lens switched in while recording may be a little short of the frame (resampled up).
            uint32_t index = 0;
            if (videoOutput_->acquire(slotIndex, &index, metadata.frameOrdinal, params.timestampNs)) {
                videoIndex = index;
                lastVideoPtsNs_ = liveEncoderNs;
            } else {
                ++videoDrops_;
                ++videoDropReasons_.encoderBusy;
            }
        } else {
            ++videoDrops_;
            ++videoDropReasons_.geometry;
        }
    }
    std::optional<uint32_t> swapIndex;
    if (slot->previewSubmitted) {
        const VkResult preview = vkGetFenceStatus(vulkanContext_.device(), slot->previewFence);
        if (preview == VK_SUCCESS)
            slot->previewSubmitted = false;
        else if (preview != VK_NOT_READY)
            vkCheck(preview, "video preview fence status");
    }
    const bool uiActive = uiPresentationActive_.load(std::memory_order_relaxed) || capturePort_.multiframeEnabled();
    // Recording above 30 fps: refresh the viewfinder on every other frame. The
    // recorded video is untouched; the skipped frames save the monitor write
    // in the tonemap plus the scopes/present pass (~1.2 ms GPU at 4K60).
    // Rawr 17U fork: the look-ahead ring is still filling (lookaheadHoldMonitor_): keep the last picture.
    const bool monitorHeld = videoIndex && lookaheadHoldMonitor_;
    const bool monitorThrottled = monitorHeld ||
        (videoIndex && videoHighFps_.load(std::memory_order_relaxed) && ((videoMonitorTick_++ & 1u) != 0u));
    if (uiActive && !presentationPaused_ && !metadata.hidePreview && swapchainRenderer_.ready() && !slot->previewSubmitted &&
        !monitorThrottled) {
        uint32_t index = 0;
        const VkResult acquire = swapchainRenderer_.acquireNextImage(slot->imageAvailable, &index);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::SwapAcquire, params.timestampNs, metadata.frameOrdinal,
                     static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity, 0u, acquire);
        if (acquire == VK_SUCCESS || acquire == VK_SUBOPTIMAL_KHR) {
            swapIndex = index;
        } else if (acquire == VK_NOT_READY || acquire == VK_TIMEOUT || acquire == VK_ERROR_OUT_OF_DATE_KHR) {
            if (acquire == VK_ERROR_OUT_OF_DATE_KHR) lifecyclePort_.notifySwapchainOutOfDate();
            if (videoIndex)
                ++previewSkippedDuringVideo_;
            else {
                performanceTracker_.recordDropped();
                return std::nullopt;
            }
        } else {
            vkCheck(acquire, "vkAcquireNextImageKHR");
        }
    } else if (videoIndex && !monitorThrottled) {
        ++previewSkippedDuringVideo_;
    }
    if (!swapIndex && !videoIndex) {
        performanceTracker_.recordDropped();
        return std::nullopt;
    }
    return AcquiredSubmit{slot, slotIndex, swapIndex, videoIndex, &raw};
}

rawrcam::vulkan::ImportedRaw& FrameSubmitCoordinator::ingestRaw(const SubmitParams& params, uint32_t slotIndex) {
    const auto format = rawrcam::imaging::rawPixelFormatOf(params.lease->image());
    const bool raw10 = format == rawrcam::geometry::RawPixelFormat::Raw10;
    // A block-CFA lens skips the zero-copy image import: consumers must read
    // the remosaiced copy, never the camera's block mosaic.
    if (!raw10 && !cpuIngressRequired() && !raw16CpuCompatRequired() &&
        !raw16ImageImportLatched_.load(std::memory_order_relaxed) && config_.cfaBlock <= 1u) {
        try {
            rawrcam::vulkan::ImportedRaw& raw =
                resources_.importer()->import(params.ahb, config_.rawWidth, config_.rawHeight, importedRawUsage(),
                                              diagnostics::rawImportProbeOptions(config_.diagnosticMode));
            if (config_.diagnosticMode == 16u || config_.diagnosticMode == 0u)
                resources_.importer()->ensureBufferImport(params.ahb);
            return raw;
        } catch (const rawrcam::vulkan::RawImportCacheFull& e) {
            // Transient: this frame uploads; the zero-copy import resumes once the old set is evicted.
            if (config_.diagnosticMode != 0u) throw;
            const std::string line = std::string("RAW_INGRESS_TRANSIENT path=image_import reason=") + e.what();
            LOGE("%s", line.c_str());
            lifecyclePort_.postDiagnostic(line);
            return cpuUpload_.upload(slotIndex, params.lease->image(), params.ahb, params.acquireFenceFd);
        } catch (const std::exception& e) {
            // Diagnostic modes exist to exercise the import itself; never mask them.
            if (config_.diagnosticMode != 0u) throw;
            // Some drivers reject the R16 image import of camera AHBs but accept
            // the buffer import: try the GPU copy before the CPU upload.
            raw16ImageImportLatched_.store(true, std::memory_order_relaxed);
            const std::string line = std::string("RAW_INGRESS_FALLBACK to=gpu_copy reason=") + e.what();
            LOGE("%s", line.c_str());
            lifecyclePort_.postDiagnostic(line);
        }
    }
    // RAW16 whose image import was rejected: copy the imported camera buffer
    // into the pool's owned R16 image on the GPU.
    if (!raw10 && !cpuIngressRequired() && !raw16CpuCompatRequired() && config_.diagnosticMode == 0u) {
        auto pack = [&]() -> rawrcam::vulkan::ImportedRaw& {
            auto twin = bridge_.pack(vulkanContext_.device(), vulkanContext_.getAhbProperties(), slotIndex,
                                     params.ahb, params.acquireFenceFd, config_.rawWidth, config_.rawHeight);
            return cpuUpload_.gpuCopy(slotIndex, twin);
        };
        try {
            if (bridgeSelected_.load()) return pack();
            const auto& camera =
                resources_.importer()->importRaw16Buffer(params.ahb, config_.rawWidth, config_.rawHeight);
            rawrcam::vulkan::ImportedRaw& raw = cpuUpload_.gpuCopy(slotIndex, camera);
            if (!raw16GpuCopyLogged_) {
                raw16GpuCopyLogged_ = true;
                const std::string line =
                    std::string(raw.remosaicker ? "RAW_INGRESS_GPU_REMOSAIC" : "RAW_INGRESS_GPU_COPY") +
                    " format=RAW16 rowStrideBytes=" + std::to_string(camera.rowStrideBytes) +
                    " cfaBlock=" + std::to_string(config_.cfaBlock) + " quality=" +
                    (config_.cfaQuality == 0   ? "fast"
                     : config_.cfaQuality == 3 ? "detail"
                                               : "standard");
                LOGI("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
            return raw;
        } catch (const std::exception& e) {
            if (bridgeSelected_.load()) {
                // The bridge itself failed: give the frame to the CPU upload and stop bridging.
                bridgeSelected_.store(false);
                bridgeEnabled_.store(false);
                const std::string line = std::string("RAW_INGRESS_GLES_BRIDGE_FAILED reason=") + e.what();
                LOGE("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            } else if (bridgeEnabled_.load()) {
                // The camera buffer import failed too. If the driver refuses RAW16 buffers outright
                // (asked once with an AHB of our own), no reader can make the buffer copy work: the
                // bridge takes over for good and readers keep image usage, which the GLES import
                // reads through. Otherwise it only covers this session, and the next reader asks for
                // buffer usage so the driver's own buffer copy gets its chance first.
                if (!bridgeNativeChecked_) {
                    bridgeNativeChecked_ = true;
                    bridgeNativeRefused_ =
                        !resources_.importer()->raw16BufferImportWorks(config_.rawWidth, config_.rawHeight);
                }
                try {
                    auto& raw = pack();
                    if (bridgeNativeRefused_) bridgeSelected_.store(true);
                    if (!bridgeLogged_) {
                        bridgeLogged_ = true;
                        const std::string line = "RAW_INGRESS_GLES_BRIDGE format=RAW16 rowStrideBytes=" +
                                                 std::to_string(raw.rowStrideBytes) +
                                                 (bridgeNativeRefused_ ? " mode=sticky" : " mode=session");
                        LOGI("%s", line.c_str());
                        lifecyclePort_.postDiagnostic(line);
                    }
                    return raw;
                } catch (const std::exception& failure) {
                    bridgeEnabled_.store(false);
                    const std::string line = std::string("RAW_INGRESS_GLES_BRIDGE_FAILED reason=") + failure.what();
                    LOGE("%s", line.c_str());
                    lifecyclePort_.postDiagnostic(line);
                }
            }
            // A reader configured before the latch has no GPU buffer usage, so
            // its failure says nothing about the driver: upload this session
            // and retry once the reader is reconfigured for buffer access.
            AHardwareBuffer_Desc desc{};
            if (params.ahb) AHardwareBuffer_describe(params.ahb, &desc);
            const bool bufferReader = (desc.usage & AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER) != 0 ||
                                      cpuOnlyReader_.load(std::memory_order_relaxed);
            if (bufferReader) cpuIngressLatched_.store(true, std::memory_order_relaxed);
            if (bufferReader || !raw16GpuCopyDeferredLogged_) {
                raw16GpuCopyDeferredLogged_ = true;
                const std::string line = std::string("RAW_INGRESS_FALLBACK from=gpu_copy to=cpu_upload latched=") +
                                         (bufferReader ? "true" : "false") + " reason=" + e.what();
                LOGE("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
        }
    }
    // RAW10: the camera plane is packed MIPI bytes, so the Vulkan unpack reads it as a storage buffer
    // (importRaw10Buffer -> Raw10Unpacker). A driver that refuses that AHB goes through the GLES bridge,
    // whose compute shader decodes the packed groups into the slot BLOB the GPU copy takes: the same
    // downstream R16 image, still no CPU pixel copy. Diagnostic modes keep the CPU route they were built
    // on, and the latch is separate from the RAW16 one so a RAW16 fallback cannot strand RAW10.
    if (raw10 && !cpuIngressRequired() && config_.diagnosticMode == 0u) {
        int32_t rowStride = 0;
        const bool strideKnown = params.lease->image() &&
                                 AImage_getPlaneRowStride(params.lease->image(), 0, &rowStride) == AMEDIA_OK &&
                                 rowStride > 0;
        auto bridgePack = [&](const char* mode) -> rawrcam::vulkan::ImportedRaw& {
            std::string parity;
            // The parity readback copies the whole slot BLOB back, so sample it once per second rather than
            // on every frame while the debug property is on.
            const bool wantParity = raw10ParityEnabled_ && (++raw10BridgeParityFrame_ % 30u) == 0u;
            auto packed = bridge_.packRaw10(vulkanContext_.device(), vulkanContext_.getAhbProperties(), slotIndex,
                                            params.ahb, params.acquireFenceFd, config_.rawWidth, config_.rawHeight,
                                            static_cast<uint32_t>(rowStride), wantParity ? &parity : nullptr);
            if (!parity.empty()) {
                LOGI("%s", parity.c_str());
                lifecyclePort_.postDiagnostic(parity);
            }
            raw10BridgeSelected_.store(true, std::memory_order_relaxed);
            if (!raw10BridgeLogged_) {
                raw10BridgeLogged_ = true;
                const std::string line = std::string("RAW_INGRESS_GLES_BRIDGE format=RAW10 rowStrideBytes=") +
                                         std::to_string(rowStride) + " mode=" + mode;
                LOGI("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
            return cpuUpload_.gpuCopy(slotIndex, packed);
        };
        // Sticky: the bridge already carried a frame, and the Vulkan import was given up on.
        if (raw10BridgeSelected_.load(std::memory_order_relaxed) && strideKnown) {
            try {
                return bridgePack("sticky");
            } catch (const std::exception& e) {
                raw10BridgeSelected_.store(false, std::memory_order_relaxed);
                raw10BridgeBroken_.store(true, std::memory_order_relaxed);
                const std::string line = std::string("RAW_INGRESS_GLES_BRIDGE_FAILED format=RAW10 reason=") + e.what();
                LOGE("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
        }
        if (!raw10GpuUnpackLatched_.load(std::memory_order_relaxed)) {
            try {
                if (!strideKnown) throw std::runtime_error("RAW10 row stride unavailable");
                const auto& camera = resources_.importer()->importRaw10Buffer(
                    params.ahb, config_.rawWidth, config_.rawHeight, static_cast<uint32_t>(rowStride));
                if (raw10ParityEnabled_) {
                    const std::string report = cpuUpload_.takeRaw10ParityReport(slotIndex);
                    if (!report.empty()) {
                        LOGI("%s", report.c_str());
                        lifecyclePort_.postDiagnostic(report);
                    }
                    if (cpuUpload_.raw10ParityIdle() && (++raw10ParityFrame_ % 30u) == 0u)
                        cpuUpload_.armRaw10Parity(slotIndex, params.lease->image(), params.ahb, params.acquireFenceFd);
                }
                rawrcam::vulkan::ImportedRaw& raw = cpuUpload_.gpuUnpack(slotIndex, camera);
                if (!raw10GpuUnpackLogged_) {
                    raw10GpuUnpackLogged_ = true;
                    const std::string line =
                        "RAW_INGRESS_GPU_UNPACK format=RAW10 rowStrideBytes=" + std::to_string(rowStride);
                    LOGI("%s", line.c_str());
                    lifecyclePort_.postDiagnostic(line);
                }
                return raw;
            } catch (const std::exception& e) {
                raw10GpuUnpackLatched_.store(true, std::memory_order_relaxed);
                const std::string line = std::string("RAW_INGRESS_GPU_UNPACK_FAILED format=RAW10 reason=") + e.what();
                LOGE("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
        }
        // The driver's own unpack is out of the picture: decode the packed plane on the GPU through GLES.
        if (raw10GlesBridgeWanted() && strideKnown) {
            try {
                return bridgePack("session");
            } catch (const std::exception& e) {
                raw10BridgeBroken_.store(true, std::memory_order_relaxed);
                const std::string line = std::string("RAW_INGRESS_GLES_BRIDGE_FAILED format=RAW10 reason=") + e.what();
                LOGE("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
        }
    }
    // Rawr 17U fork: the LOFIC lens's Long is packed MIPI RAW14. The CPU upload read and unpacked 22 MB of camera
    // memory per frame and the viewfinder lagged far behind the 30 fps the camera delivers; the RAW10 GPU unpack
    // (Raw10Unpacker, bits 14) reads the camera buffer as a storage buffer instead. A refused import latches back to
    // the CPU upload for this process. The LOFIC photo's Long is taken in RawFrameIngress, not here.
    if (packed14_.load(std::memory_order_relaxed) && !packed14GpuUnpackLatched_.load(std::memory_order_relaxed) &&
        config_.diagnosticMode == 0u && config_.cfaBlock <= 1u) {  // the remosaic would read the source as RAW10
        try {
            const uint32_t rowStride = config_.rawWidth / 4u * 7u;
            const auto& camera =
                resources_.importer()->importRaw10Buffer(params.ahb, config_.rawWidth, config_.rawHeight, rowStride);
            // debug.rawr.raw10_parity 1: the RAW14 unpack against the CPU's, and the columns' means (RAW14_PARITY).
            if (raw10ParityEnabled_) {
                const std::string report = cpuUpload_.takeRaw10ParityReport(slotIndex);
                if (!report.empty()) {
                    LOGI("%s", report.c_str());
                    lifecyclePort_.postDiagnostic(report);
                }
                if (cpuUpload_.raw10ParityIdle() && (++raw10ParityFrame_ % 30u) == 0u)
                    cpuUpload_.armRaw10Parity(slotIndex, params.lease->image(), params.ahb, params.acquireFenceFd, 14u,
                                              rowStride);
            }
            // The gain of the last viewfinder frame sizes the merged range (LoficViewfinderMerge.h).
            const int32_t frameIso =
                params.metadata && params.metadata->sensitivity > 0 ? params.metadata->sensitivity : 0;
            rawrcam::vulkan::ImportedRaw& raw =
                cpuUpload_.gpuUnpack(slotIndex, camera, 14u, int64_t(params.timestampNs), lastRepeatingGain_, frameIso);
            if (!packed14GpuUnpackLogged_) {
                packed14GpuUnpackLogged_ = true;
                const std::string line = "RAW_INGRESS_GPU_UNPACK format=RAW14_PACKED rowStrideBytes=" + std::to_string(rowStride);
                LOGI("%s", line.c_str());
                lifecyclePort_.postDiagnostic(line);
            }
            return raw;
        } catch (const std::exception& e) {
            packed14GpuUnpackLatched_.store(true, std::memory_order_relaxed);
            const std::string line = std::string("RAW_INGRESS_GPU_UNPACK_FAILED format=RAW14_PACKED reason=") + e.what();
            LOGE("%s", line.c_str());
            lifecyclePort_.postDiagnostic(line);
        }
    }
    cpuIngressActive_.store(true, std::memory_order_relaxed);
    if (!cpuIngressLogged_) {
        cpuIngressLogged_ = true;
        const std::string line = std::string("RAW_INGRESS_CPU_UPLOAD active=true format=") +
                                 (raw10 ? "RAW10" : "RAW16") +
                                 " forced=" + (forceCpuIngress_.load(std::memory_order_relaxed) ? "true" : "false") +
                                 (raw16CpuCompatRequired() ? std::string(" reason=") + rawrcam::pipeline::kRaw16CpuCompatReason
                                                           : std::string());
        LOGI("%s", line.c_str());
        lifecyclePort_.postDiagnostic(line);
    }
    return cpuUpload_.upload(slotIndex, params.lease->image(), params.ahb, params.acquireFenceFd);
}

void FrameSubmitCoordinator::submitSplitVideoAndMonitor(const SubmitParams& params, const AcquiredSubmit& acquired,
                                                        bool& submitted) {
    auto* slot = acquired.slot;
    const uint32_t slotIndex = acquired.slotIndex;
    const auto& metadata = *params.metadata;
    const bool directBuffer = acquired.raw->importBufferAvailable;
    const bool bridgeCopy = !directBuffer && slot->rawCopy.image != VK_NULL_HANDLE;
    // A GPU-unpacked frame reads the camera buffer in a compute dispatch
    // ahead of any bridge copy, so the camera fence must gate compute too.
    const VkPipelineStageFlags rawWaitStage =
        (bridgeCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) |
        (acquired.raw->gpuUnpack ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT : 0u);
    vkCheck(vkResetFences(vulkanContext_.device(), 1, &slot->fence), "video reset fence");
    vkCheck(vkResetCommandBuffer(slot->videoCommand, 0), "video reset command");
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkCheck(vkBeginCommandBuffer(slot->videoCommand, &begin), "video begin command");
    performanceTracker_.beginFrame(slot->videoCommand, slotIndex, false);

    if (bridgeCopy) {
        acquireRawInputImage(slot->videoCommand, *acquired.raw, vulkanContext_.queueFamily(),
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        rawrcam::vulkan::recordImageCopy(slot->videoCommand, acquired.raw->image, slot->rawCopy.image, config_.rawWidth,
                                         config_.rawHeight);
        rawrcam::vulkan::transferWriteToComputeRead(slot->videoCommand, slot->rawCopy.image);
        releaseRawInputImage(slot->videoCommand, *acquired.raw, vulkanContext_.queueFamily(),
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    } else if (!directBuffer) {
        if (!acquired.raw->view) throw std::runtime_error("video RAW image view is unavailable");
        acquireRawInputImage(slot->videoCommand, *acquired.raw, vulkanContext_.queueFamily(),
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    performanceTracker_.markRawInputReady(slot->videoCommand, slotIndex);

    rawrcam::video::VideoDemosaic::Frame frame{};
    frame.rawView = bridgeCopy ? slot->rawCopy.view : acquired.raw->view;
    frame.rawBuffer = directBuffer ? acquired.raw->importBuffer : VK_NULL_HANDLE;
    frame.rawStridePixels = directBuffer ? acquired.raw->importBufferStridePixels : 0u;
    const LoficView lofic = loficView(params, *acquired.raw);
    frame.black = lofic.black;
    frame.wb = params.wb;
    frame.white = lofic.white;
    frame.cfa = config_.cfa;
    frame.cameraToLinearSrgb = params.sensorToSrgb;
    if (config_.lensShadingCorrectionEnabled && !metadata.lensShadingMap.empty()) {
        frame.lensShading = metadata.lensShadingMap.data();
        frame.lensShadingCount = metadata.lensShadingMap.size();
        frame.lensShadingWidth = metadata.lensShadingMapWidth;
        frame.lensShadingHeight = metadata.lensShadingMapHeight;
    }
    frame.noiseProfileValid = rawrcam::develop::rendered::resolveDenoiseNoise(metadata, frame.noiseA, frame.noiseB);
    auto tone = tonemapParams_;
    tone.aePostGain = previewPostGain(metadata);
    lifecyclePort_.applyAutoKey(tone, metadata);
    tone.aePostGain = std::min(tonemap::kMaxAePostGain, tone.aePostGain * lofic.headroom);
    const auto cameraToAp1 = RawDevelopRecorder::composeCameraToAp1(params.sensorToSrgb);

    // The first submission waits for the camera buffer and the encoder image
    // (its layout transition is recorded at the start of the frame).
    std::array<VkSemaphore, 2> waits{};
    std::array<VkPipelineStageFlags, 2> stages{};
    uint32_t waitCount = 0;
    if (params.acquireFenceFd >= 0) {
        const int fd = dup(params.acquireFenceFd);
        if (fd < 0) throw std::runtime_error("dup video camera fence failed");
        VkImportSemaphoreFdInfoKHR import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        import.semaphore = slot->cameraAcquire;
        import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        import.fd = fd;
        const VkResult result = vulkanContext_.importSemaphoreFd()(vulkanContext_.device(), &import);
        if (result != VK_SUCCESS) {
            close(fd);
            vkCheck(result, "video import camera fence");
        }
        waits[waitCount] = slot->cameraAcquire;
        stages[waitCount++] = rawWaitStage;
    }
    if (const VkSemaphore available = videoOutput_->available(slotIndex)) {
        waits[waitCount] = available;
        stages[waitCount++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }

    // Each frame goes to the queue in three parts (demosaic, post, tonemap).
    VkCommandBuffer current = slot->videoCommand;
    uint32_t partsSubmitted = 0;
    const auto submitPart = [&](VkCommandBuffer command, const VkSemaphore* signal, VkFence fence) {
        VkSubmitInfo part{};
        part.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (partsSubmitted == 0) {
            part.waitSemaphoreCount = waitCount;
            part.pWaitSemaphores = waits.data();
            part.pWaitDstStageMask = stages.data();
        }
        part.commandBufferCount = command ? 1u : 0u;
        part.pCommandBuffers = &command;
        part.signalSemaphoreCount = signal ? 1u : 0u;
        part.pSignalSemaphores = signal;
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        vkCheck(vkQueueSubmit(vulkanContext_.queue(), 1, &part, fence), "video queue submit");
        ++partsSubmitted;
    };
    const auto splitSubmit = [&](VkCommandBuffer command) -> VkCommandBuffer {
        vkCheck(vkEndCommandBuffer(command), "video end partial command");
        submitPart(command, nullptr, VK_NULL_HANDLE);
        current = slot->videoStageCommands.at(partsSubmitted - 1);
        vkCheck(vkResetCommandBuffer(current, 0), "video reset partial command");
        vkCheck(vkBeginCommandBuffer(current, &begin), "video begin partial command");
        return current;
    };
    // Stabiliser look-ahead: while the ring fills, the live frame is rendered (viewfinder, metering) but not encoded;
    // afterwards the frame from N frames ago is rendered and encoded with its own timestamp.
    bool lookaheadWarmup = false;
    bool lookaheadPushed = false;
    bool lookaheadDrainLastDue = false;  // this frame is the stop frame: the drain ends once it is queued
    bool liveMonitor = false;            // the viewfinder shows the live frame (submitLiveMonitor)
    bool thumbPending = false;           // the ring push wrote a thumbnail (debug.rawr.img_motion)
    uint32_t thumbSlot = 0;
    int64_t thumbRow0Ns = 0;
    const rawrcam::video::VideoLookahead::Delayed* delayed = nullptr;
    bool sceneMeteredLive = false;  // the scene meter read the live frame, not the delayed one it rendered
    uint64_t presentTimestampNs = static_cast<uint64_t>(encoderTimestampNs(metadata, params.timestampNs));
    try {
        performanceTracker_.markVideoProcessBegin(current, slotIndex, true);
        markStabilizerFrame(metadata, params.timestampNs, config_.rawWidth, config_.rawHeight);
        const rawrcam::video::VideoDemosaic::Frame* renderFrame = &frame;
        // The rendered frame's own RAW size: the delayed frame's with look-ahead (a lens switch reaches the encoder a
        // ring later than the camera, and camera 0's Tele RAW is narrower than the other lenses').
        uint32_t renderRawWidth = config_.rawWidth, renderRawHeight = config_.rawHeight;
        const std::array<float, 9>* renderAp1 = &cameraToAp1;
        const tonemap::TonemapParams* renderTone = &tone;
        rawrcam::video::VideoDemosaic::Frame delayedFrame{};
        lookaheadHoldMonitor_ = false;
        if (auto* ring = lookaheadForRecording()) {
            auto timing = rawrcam::geometry::stabilizerLiveFrame().load();  // this frame's, just stored
            // With the engine off nothing was stored for this frame: no motion rather than the previous frame's.
            if (!rawrcam::geometry::stabilizerEngine().enabled()) timing = {};
            // Frame interval from the sensor timestamps (start of exposure: unlike the mid-exposure time, an
            // exposure change does not shift them).
            if (const auto sensorNs = int64_t(params.timestampNs); sensorNs > 0) {
                if (lookaheadLastRow0Ns_ > 0) {
                    const double interval = double(sensorNs - lookaheadLastRow0Ns_);
                    if (interval > 3.0e6 && interval < 1.0e8) {
                        if (lookaheadIntervalNs_ <= 0.0 || interval < 0.75 * lookaheadIntervalNs_ ||
                            lookaheadIntervalRejects_ >= 3) {
                            // First estimate; the earlier one spanned a dropped frame or the rate went up; or
                            // three long intervals in a row: the cadence really slowed down.
                            lookaheadIntervalNs_ = interval;
                            lookaheadIntervalRejects_ = 0;
                        } else if (interval < 1.5 * lookaheadIntervalNs_) {
                            lookaheadIntervalNs_ += (interval - lookaheadIntervalNs_) * 0.05;
                            lookaheadIntervalRejects_ = 0;
                        } else {
                            ++lookaheadIntervalRejects_;  // a gap of 1.5 intervals or more: a dropped frame
                        }
                    }
                }
                lookaheadLastRow0Ns_ = sensorNs;
            }
            int drain = lookaheadDrain_.load();
            if (drain == 1) {
                // Stop requested: this live frame is the last one the clip gets. (A timed-out drain may have
                // reset the request meanwhile: only take it if it is still there.)
                int expected = 1;
                if (lookaheadDrain_.compare_exchange_strong(expected, 2)) {
                    lookaheadDrainLastPts_ = presentTimestampNs;
                    drain = 2;
                } else {
                    drain = expected;
                }
            }
            rawrcam::video::VideoLookahead::Delayed meta{};
            meta.cameraToAp1 = cameraToAp1;
            meta.tone = tone;
            meta.timing = timing;
            meta.encoderTimestampNs = presentTimestampNs;
            meta.frameOrdinal = metadata.frameOrdinal;
            meta.metadata = metadata;
            meta.colorState = *params.colorState;
            meta.wb = params.wb;
            meta.sensorToSrgb = params.sensorToSrgb;
            if (lookaheadInWidth_ != 0 && lookaheadInWidth_ != config_.rawWidth) {
                LOGI("STAB_LOOKAHEAD_WIDTH_IN raw=%ux%u was=%u capacity=%u frames=%u (kept: no rebuild)",
                     config_.rawWidth, config_.rawHeight, lookaheadInWidth_, ring->capacityWidth(), ring->frames());
                lifecyclePort_.postDiagnostic("STAB_LOOKAHEAD_WIDTH_IN raw=" + std::to_string(config_.rawWidth) + "x" +
                                              std::to_string(config_.rawHeight) +
                                              " was=" + std::to_string(lookaheadInWidth_));
            }
            lookaheadInWidth_ = config_.rawWidth;
            const auto* due = ring->push(current, frame, config_.rawWidth, config_.rawHeight, std::move(meta));
            if (ring->thumbnails()) {
                thumbPending = true;
                thumbSlot = ring->lastPushSlot();
                thumbRow0Ns = timing.row0MidExposureNs;
            }
            lookaheadPushed = true;
            if (due && (lookaheadDrained_ || (drain == 2 && due->encoderTimestampNs > lookaheadDrainLastPts_))) {
                // Past the stop point: rendered for the viewfinder only.
                lookaheadDrained_ = true;
                due = nullptr;
            }
            // Rawr 17U fork (Dec 24, stab-tele-ring): the delayed frame renders with its own lens's RAW stage (the
            // switch swapped in the new lens's a ring earlier). None fits it (its lens could not fill the
            // recording): left out, as such a lens's frames are without look-ahead.
            if (due && !selectVideoRawStage(due->rawWidth, due->rawHeight,
                                            due->metadata ? due->metadata->cameraContext.get() : nullptr)) {
                LOGE("STAB_LOOKAHEAD_FRAME_SKIPPED raw=%ux%u (no RAW stage fits it)", due->rawWidth, due->rawHeight);
                due = nullptr;
            }
            delayed = due;
            if (!due) {
                lookaheadWarmup = true;
                if (!lookaheadDrained_) ++lookaheadWarmupFrames_;
                // The live frame is rendered (viewfinder only): its own lens's stage.
                (void)selectVideoRawStage(config_.rawWidth, config_.rawHeight, metadata.cameraContext.get());
            } else {
                renderRawWidth = due->rawWidth;
                renderRawHeight = due->rawHeight;
                if (lookaheadOutWidth_ != 0 && lookaheadOutWidth_ != due->rawWidth) {
                    LOGI("STAB_LOOKAHEAD_WIDTH_OUT raw=%ux%u was=%u live=%ux%u stride=%u ordinal=%llu", due->rawWidth,
                         due->rawHeight, lookaheadOutWidth_, config_.rawWidth, config_.rawHeight,
                         due->frame.rawStridePixels, static_cast<unsigned long long>(due->frameOrdinal));
                    lifecyclePort_.postDiagnostic("STAB_LOOKAHEAD_WIDTH_OUT raw=" + std::to_string(due->rawWidth) +
                                                  "x" + std::to_string(due->rawHeight) +
                                                  " was=" + std::to_string(lookaheadOutWidth_));
                }
                lookaheadOutWidth_ = due->rawWidth;
                delayedFrame = due->frame;
                delayedFrame.rawView = frame.rawView;  // unused (the ring buffer is read), but a live handle
                renderFrame = &delayedFrame;
                renderAp1 = &due->cameraToAp1;
                renderTone = &due->tone;
                presentTimestampNs = due->encoderTimestampNs;
                auto delayedTiming = due->timing;
                // A constant window (smoothed frame interval): a window that varied with arrival jitter would
                // shift the virtual camera by pan speed x jitter.
                const double interval = lookaheadIntervalNs_ > 0.0 ? lookaheadIntervalNs_ : 16666667.0;
                delayedTiming.lookaheadNs = int64_t(interval * double(ring->frames()));
                rawrcam::geometry::stabilizerLiveFrame().store(delayedTiming);
                if (drain == 2 && due->encoderTimestampNs == lookaheadDrainLastPts_) lookaheadDrainLastDue = true;
            }
            // push() returns nothing for the first frames() frames: hold the viewfinder while the next one is too.
            lookaheadHoldMonitor_ = !(liveMonitorEnabled() && directBuffer) && lookaheadWarmup && !lookaheadDrained_ &&
                                    lookaheadWarmupFrames_ < ring->frames();
            if (!lookaheadDrained_ && drain == 0) {
                const double interval = lookaheadIntervalNs_ > 0.0 ? lookaheadIntervalNs_ : 16666667.0;
                lookaheadDrainBudgetNs_.store(int64_t(interval * double(ring->frames() + 2u)),
                                              std::memory_order_relaxed);
            }
        }
        // Lens profile, mirror and DCP describe the frame actually rendered (the delayed one with look-ahead).
        const auto& renderMeta = delayed && delayed->metadata ? *delayed->metadata : metadata;
        videoOutput_->setLensDistortion(renderMeta.cameraContext ? renderMeta.cameraContext->profileDistortion
                                                                 : std::nullopt);
        videoOutput_->setLensMirror(renderMeta.cameraContext ? renderMeta.cameraContext->profileMirror : 0u);
        videoOutput_->setDcpProfile(renderMeta.cameraContext ? renderMeta.cameraContext->dcpProfile : nullptr,
                                    delayed && delayed->colorState ? delayed->colorState->calibrationWeight1
                                                                   : params.colorState->calibrationWeight1);
        // Rawr 17U fork (Dec 23, audit 10): the zoom of the rendered frame's own lens (camera/DigitalZoom.h), so the
        // old lens's frames the look-ahead hands back after a switch keep its zoom. Off: the one zoom, as before.
        if (rawrcam::camera::zoomPerLens())
            videoOutput_->setFrameZoom(rawrcam::camera::frameDigitalZoom(
                renderMeta.cameraContext ? renderMeta.cameraContext->lensId : std::string(),
                rawrcam::camera::ZoomReader::Video));
        std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)> sceneMeter;
        if (diagnosticsPort_.sceneKeyMeteringEnabled()) {
            const auto outExtent = videoOutput_->extent();
            sceneMeter = [&](VkCommandBuffer cmd, VkImageView view, uint32_t width, uint32_t height) {
                // Spot, focus, and WB sample are on the full frame; the video image is its record crop
                // (computed against the full video output extent, even when `view` is the half-res meter target).
                const auto* cc = renderMeta.cameraContext.get();
                const auto kept = cc ? rawrcam::video::contextKeptArea(renderRawWidth, renderRawHeight, *cc,
                                                                        videoHighFps_.load(std::memory_order_relaxed))
                                     : rawrcam::video::VideoKeptArea{};
                const auto crop = rawrcam::video::videoSourceRect(
                    renderRawWidth, renderRawHeight, outExtent.width, outExtent.height, kept,
                    rawrcam::video::videoResampleEnabled());
                const auto toCrop = [&](const std::array<float, 4>& source) {
                    std::array<float, 4> out{};
                    if (!(source[2] > source[0]) || crop.width <= 0 || crop.height <= 0) return out;
                    for (int i = 0; i < 4; ++i) {
                        const bool x = (i % 2) == 0;
                        const float raw = source[i] * float(x ? renderRawWidth : renderRawHeight);
                        const float origin = float(x ? crop.x : crop.y);
                        const float extent = float(x ? crop.width : crop.height);
                        out[i] = std::clamp((raw - origin) / extent, 0.0f, 1.0f);
                    }
                    if (!(out[2] > out[0] && out[3] > out[1])) out = {};
                    return out;
                };
                // The live frame's own colour when the meter read it (VideoRecorder::setMeterFrame).
                const bool live = !delayed || videoOutput_->meteredLive();
                resources_.recorder()->recordSceneExposure(
                    cmd, slotIndex, view, width, height, live ? params.sensorToSrgb : delayed->sensorToSrgb,
                    live ? params.wb : delayed->wb,
                    toCrop(diagnosticsPort_.sceneMeteringSpot()), diagnosticsPort_.sceneMeteringWeighting(),
                    toCrop(diagnosticsPort_.sceneMeteringFocus()), toCrop(diagnosticsPort_.sceneWbSample()),
                    lofic.headroom);
            };
        }
        // Rawr 17U fork, mikebilly (Dec 14): auto exposure meters the live frame, not the delayed one the ring hands
        // back (a third of a second late); only a RAW buffer can be read again here.
        // Rawr 17U fork (Dec 24): only a live frame of the rendered one's RAW size (the meter crops it with the
        // rendered frame's stage); for a ring after a Tele switch the delayed frame is metered.
        videoOutput_->setMeterFrame(delayed && directBuffer && renderRawWidth == config_.rawWidth &&
                                            renderRawHeight == config_.rawHeight
                                        ? &frame
                                        : nullptr);
        videoOutput_->record(current, slotIndex, *acquired.videoIndex, renderRawWidth, renderRawHeight,
                             *renderFrame, *renderAp1, *renderTone, performanceTracker_,
                             acquired.swapIndex.has_value(), splitSubmit, sceneMeter);
        sceneMeteredLive = delayed != nullptr && videoOutput_->meteredLive();
        if (!directBuffer && !bridgeCopy) {
            releaseRawInputImage(current, *acquired.raw, vulkanContext_.queueFamily(),
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        performanceTracker_.markVideoProcessDone(current, slotIndex);
        performanceTracker_.markRawDone(current, slotIndex);
        performanceTracker_.markTonemapInputReady(current, slotIndex);
        performanceTracker_.markTonemapDone(current, slotIndex);
        performanceTracker_.markTonemapRepeatInputReady(current, slotIndex);
        performanceTracker_.markTonemapRepeatDone(current, slotIndex);
        performanceTracker_.markScopesDone(current, slotIndex);
        performanceTracker_.markOverlayDone(current, slotIndex);
        performanceTracker_.markPresentationDone(current, slotIndex);
        performanceTracker_.markFrameDone(current, slotIndex);
        vkCheck(vkEndCommandBuffer(current), "video end command");
        const VkSemaphore rendered = videoOutput_->rendered(slotIndex);
        // A live viewfinder pass follows (submitLiveMonitor): it carries the slot fence, which then also covers
        // these parts (a fence covers everything submitted before it on the queue).
        // Direct buffer reads only: with the bridge copy both passes would write and read the slot's copy image.
        liveMonitor = lookaheadPushed && acquired.swapIndex.has_value() && directBuffer && liveMonitorEnabled();
        submitPart(current, lookaheadWarmup ? nullptr : &rendered, liveMonitor ? VK_NULL_HANDLE : slot->fence);
    } catch (...) {
        // The ring copy is in the first part: if no part was queued it never ran.
        if (lookaheadPushed && partsSubmitted == 0 && lookahead_) lookahead_->rollback();
        {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            (void)videoOutput_->cancel(vulkanContext_.queue(), *acquired.videoIndex);
        }
        // Earlier parts are already queued: retire the slot fence behind them
        // so the slot is not reused while they run.
        // The camera image stays leased to the slot until then.
        if (partsSubmitted > 0) {
            submitPart(VK_NULL_HANDLE, nullptr, slot->fence);
            submitted = true;
            slot->submitted = true;
            slot->imageLease = params.lease->takeImage();
            slot->timestampNs = params.timestampNs;
        }
        throw;
    }
    submitted = true;
    slot->submitted = true;
    slot->imageLease = params.lease->takeImage();
    slot->timestampNs = params.timestampNs;
    // The thumbnail is read once this slot's fence signals (drainThumbnails, before a later frame).
    if (thumbPending && lookahead_) pendingThumbs_.push_back({lookahead_.get(), thumbSlot, slot->fence, thumbRow0Ns, ++thumbSeq_});
    // Scene-key / AE feedback pairs this slot's meter reading with the metadata of the image it measured.
    slot->metadataSnapshot = delayed && delayed->metadata ? *delayed->metadata : metadata;
    // ... unless the meter read the live frame: then AE pairs it with the live metadata.
    if (sceneMeteredLive) slot->sceneMetadataSnapshot = metadata;
    else slot->sceneMetadataSnapshot.reset();
    slot->colorStateSnapshot = delayed && delayed->colorState ? *delayed->colorState : *params.colorState;
    performanceTracker_.recordSubmitted();

    VkResult videoPresent = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        if (lookaheadWarmup) {
            // Not encoded: the ring is still filling, or the frame is past a stop point.
            (void)videoOutput_->cancel(vulkanContext_.queue(), *acquired.videoIndex);
        } else {
            notePresentedPts(presentTimestampNs);
            videoPresent = videoOutput_->present(vulkanContext_.queue(), slotIndex, *acquired.videoIndex,
                                                 presentTimestampNs);
        }
    }
    if (lookaheadDrainLastDue) lookaheadDrained_ = true;  // only once its frame really went to the encoder
    if (lookaheadDrained_ && lookaheadDrain_.load() == 2) {
        {
            std::lock_guard<std::mutex> lock(lookaheadDrainMutex_);
            if (lookaheadDrain_.load() == 2) lookaheadDrain_.store(3);
        }
        lookaheadDrainCv_.notify_all();
    }
    if (lookaheadWarmup) {
    } else if (videoPresent == VK_SUCCESS || videoPresent == VK_SUBOPTIMAL_KHR)
        ++videoSubmitted_;
    else {
        ++videoDrops_;
        ++videoDropReasons_.presentFail;
        lifecyclePort_.postDiagnostic("VIDEO_PRESENT_FAIL result=" + std::to_string(videoPresent));
    }

    if (liveMonitor) {
        try {
            submitLiveMonitor(params, acquired);
        } catch (const std::exception& error) {
            ++previewSkippedDuringVideo_;
            lifecyclePort_.postDiagnostic(std::string("VIDEO_LIVE_MONITOR_FAIL ") + error.what());
            // The slot fence was left for the live pass: retire it behind the video parts. The acquired swapchain
            // image was never presented: the swapchain is rebuilt.
            {
                std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
                VkSubmitInfo empty{};
                empty.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                if (!liveMonitorFenceQueued_)
                    (void)vkQueueSubmit(vulkanContext_.queue(), 1, &empty, slot->fence);
            }
            liveMonitorFenceQueued_ = false;
            (void)vulkanContext_.waitIdle();
            try {
                lifecyclePort_.notifySwapchainOutOfDate();
                frameSlots_.recreatePreviewSyncObjects(slotIndex);
            } catch (const std::exception& recovery) {
                lifecyclePort_.postDiagnostic(std::string("VIDEO_MONITOR_RECOVERY_FAIL ") + recovery.what());
            }
        }
        return;
    }
    if (!acquired.swapIndex) return;
    try {
        vkCheck(vkResetCommandBuffer(slot->command, 0), "video monitor reset command");
        vkCheck(vkBeginCommandBuffer(slot->command, &begin), "video monitor begin command");
        videoOutput_->beginMonitorTiming(slot->command, slotIndex);
        const auto extent = videoOutput_->monitorExtent();
        // Rawr 17U fork: the recording's frames stand as its first lens did, also after a lens switch.
        const int monitorOrientation = videoOutput_->monitorOrientation(config_.sensorOrientationDegrees);
        // Scopes while recording: each slot recomputes at most every 300 ms (~10
        // scope updates/s over the rotating slots); other frames reuse the slot's
        // last scope image. Saves ~2 ms GPU per shown frame at 342 MHz.
        const int64_t scopeNow = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t& scopeLast = videoScopeLastNs_[slotIndex % videoScopeLastNs_.size()];
        const bool scopeCompute = scopeNow - scopeLast >= 300'000'000;
        if (scopeCompute) scopeLast = scopeNow;
        resources_.recorder()->recordVideoScopes(slot->command, slotIndex, videoOutput_->monitorView(slotIndex),
                                                 videoOutput_->monitorImage(slotIndex), extent.width, extent.height,
                                                 monitorOrientation, scopeDeviceRotationDegrees_,
                                                 scopeCompute);
        swapchainRenderer_.record(slot->command, slotIndex, *acquired.swapIndex, extent.width, extent.height,
                                  monitorOrientation, displayRotationDegrees_, 0u, false, 0u, true);
        resources_.recorder()->restoreVideoScopes(slot->command, slotIndex);
        videoOutput_->endMonitorTiming(slot->command, slotIndex);
        vkCheck(vkEndCommandBuffer(slot->command), "video monitor end command");
        vkCheck(vkResetFences(vulkanContext_.device(), 1, &slot->previewFence), "video monitor reset fence");
        const VkPipelineStageFlags previewStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo preview{};
        preview.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        preview.waitSemaphoreCount = 1;
        preview.pWaitSemaphores = &slot->imageAvailable;
        preview.pWaitDstStageMask = &previewStage;
        preview.commandBufferCount = 1;
        preview.pCommandBuffers = &slot->command;
        preview.signalSemaphoreCount = 1;
        preview.pSignalSemaphores = &slot->renderFinished;
        {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            vkCheck(vkQueueSubmit(vulkanContext_.queue(), 1, &preview, slot->previewFence),
                    "video monitor queue submit");
        }
        slot->previewSubmitted = true;
        VkResult present;
        {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            present = swapchainRenderer_.present(vulkanContext_.queue(), slot->renderFinished, *acquired.swapIndex);
        }
        if (present == VK_ERROR_OUT_OF_DATE_KHR) {
            ++previewSkippedDuringVideo_;
            lifecyclePort_.notifySwapchainOutOfDate();
        } else if (present != VK_SUCCESS && present != VK_SUBOPTIMAL_KHR) {
            vkCheck(present, "video monitor present");
        }
    } catch (const std::exception& error) {
        ++previewSkippedDuringVideo_;
        lifecyclePort_.postDiagnostic(std::string("VIDEO_MONITOR_FAIL ") + error.what());
        (void)vulkanContext_.waitIdle();
        try {
            lifecyclePort_.notifySwapchainOutOfDate();
            frameSlots_.recreatePreviewSyncObjects(slotIndex);
        } catch (const std::exception& recovery) {
            lifecyclePort_.postDiagnostic(std::string("VIDEO_MONITOR_RECOVERY_FAIL ") + recovery.what());
        }
    }
}

void FrameSubmitCoordinator::drainThumbnails() noexcept {
    // In capture order: a thumbnail is ready once its frame's fence has signalled (read before the slot is reset for
    // reuse: findAvailable runs after this), and must be read before the ring overwrites its slot.
    while (!pendingThumbs_.empty()) {
        const auto e = pendingThumbs_.front();
        if (!lookahead_ || lookahead_.get() != e.ring) {
            pendingThumbs_.clear();
            if (imageMotion_) imageMotion_->restart();
            return;
        }
        if (thumbSeq_ - e.seq >= lookahead_->frames()) {
            pendingThumbs_.pop_front();  // too late: its slot is about to be rewritten
            if (imageMotion_) imageMotion_->restart();
            continue;
        }
        const VkResult status = vkGetFenceStatus(vulkanContext_.device(), e.fence);
        if (status == VK_NOT_READY) return;
        if (status == VK_SUCCESS) {
            if (!imageMotion_) imageMotion_ = std::make_unique<rawrcam::video::ImageMotionWorker>();
            if (const uint8_t* pixels = lookahead_->thumbnail(e.slot))
                imageMotion_->submit(e.row0Ns, pixels, lookahead_->thumbWidth(e.slot), lookahead_->thumbHeight(),
                                     lookahead_->thumbBlock());
        }
        pendingThumbs_.pop_front();
    }
}

bool FrameSubmitCoordinator::liveMonitorEnabled() noexcept {
    static const bool enabled = [] {
        char value[PROP_VALUE_MAX] = {};
        return !(__system_property_get("debug.rawr.live_monitor", value) > 0 && value[0] == '0');
    }();
    return enabled;
}

void FrameSubmitCoordinator::submitLiveMonitor(const SubmitParams& params, const AcquiredSubmit& acquired) {
    auto* slot = acquired.slot;
    const auto& metadata = *params.metadata;
    liveMonitorFenceQueued_ = false;
    // The preview pass of this (live) frame, as with no recording: no encoder image, its own command buffer.
    AcquiredSubmit live = acquired;
    live.videoIndex.reset();
    liveMonitorPass_ = true;
    RecordedSubmit recorded{};
    try {
        recorded = recordSubmitCommands(params, live);
    } catch (...) {
        liveMonitorPass_ = false;
        throw;
    }
    liveMonitorPass_ = false;

    // Waits for the swapchain image and (again) for the camera buffer: the video parts waited for it in their own
    // batch, which does not order this one's reads.
    std::array<VkSemaphore, 2> waits{};
    std::array<VkPipelineStageFlags, 2> stages{};
    uint32_t waitCount = 0;
    waits[waitCount] = slot->imageAvailable;
    stages[waitCount++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (params.acquireFenceFd >= 0) {
        const int fd = dup(params.acquireFenceFd);
        if (fd < 0) throw std::runtime_error("dup live monitor camera fence failed");
        VkImportSemaphoreFdInfoKHR import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        import.semaphore = slot->cameraAcquire;
        import.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        import.fd = fd;
        const VkResult result = vulkanContext_.importSemaphoreFd()(vulkanContext_.device(), &import);
        if (result != VK_SUCCESS) {
            close(fd);
            vkCheck(result, "live monitor import camera fence");
        }
        waits[waitCount] = slot->cameraAcquire;
        stages[waitCount++] = recorded.rawWaitStage;
    }
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waits.data();
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot->command;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &slot->renderFinished;
    {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        // The slot fence: it retires the video parts too, and with them the camera buffer both passes read.
        vkCheck(vkQueueSubmit(vulkanContext_.queue(), 1, &si, slot->fence), "live monitor queue submit");
    }
    liveMonitorFenceQueued_ = true;
    VkResult present;
    {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        present = swapchainRenderer_.present(vulkanContext_.queue(), slot->renderFinished, *acquired.swapIndex);
    }
    if ((present == VK_SUCCESS || present == VK_SUBOPTIMAL_KHR) && !metadata.hidePreview && metadata.cameraContext) {
        swapchainRenderer_.noteLivePresentation(metadata.cameraContext->cameraContextGeneration, params.timestampNs);
    }
    if (present == VK_ERROR_OUT_OF_DATE_KHR) {
        ++previewSkippedDuringVideo_;
        lifecyclePort_.notifySwapchainOutOfDate();
    } else if (present != VK_SUCCESS && present != VK_SUBOPTIMAL_KHR) {
        vkCheck(present, "live monitor present");
    }
    liveMonitorFenceQueued_ = false;
}

FrameSubmitCoordinator::RecordedSubmit FrameSubmitCoordinator::recordSubmitCommands(const SubmitParams& params,
                                                                                    const AcquiredSubmit& acquired) {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    const auto& metadata = *params.metadata;
    const auto& colorState = *params.colorState;
    auto* slot = acquired.slot;
    const uint32_t slotIndex = acquired.slotIndex;

    vkCheck(vkResetFences(vulkanContext_.device(), 1, &slot->fence), "vkResetFences");
    vkCheck(vkResetCommandBuffer(slot->command, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkCheck(vkBeginCommandBuffer(slot->command, &bi), "vkBeginCommandBuffer");
    if (!resources_.recorder()) {
        throw std::runtime_error("RawDevelopRecorder is not configured");
    }

    auto frameTonemapParams = tonemapParams_;
    frameTonemapParams.aePostGain = previewPostGain(metadata);
    lifecyclePort_.applyAutoKey(frameTonemapParams, metadata);
    // Rawr 17U fork, LOFIC viewfinder: a merged frame is normalised to its own (higher) white, so it is lifted back
    // by the same factor after the noise-limited key has seen the real gain. Stills keep previewPostGain's value.
    const LoficView lofic = loficView(params, *acquired.raw);
    frameTonemapParams.aePostGain = std::min(tonemap::kMaxAePostGain, frameTonemapParams.aePostGain * lofic.headroom);
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::PostGain, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity, 0,
                 static_cast<int64_t>(std::llround(frameTonemapParams.aePostGain * 1000000.0f)));
    constexpr bool renderedExposureFeedbackEnabled = false;
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RecordBegin, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    rawrcam::pipeline::RawDevelopRecordInput recordInput{*slot,
                                                         slotIndex,
                                                         acquired.swapIndex.value_or(0u),
                                                         *acquired.raw,
                                                         config_.generation,
                                                         params.timestampNs,
                                                         config_.rawWidth,
                                                         config_.rawHeight,
                                                         config_.previewWidth,
                                                         config_.previewHeight,
                                                         config_.cfa,
                                                         config_.diagnosticMode,
                                                         config_.experimentalZeroCopy,
                                                         config_.lensShadingCorrectionEnabled,
                                                         highlightReconstructionEnabled_,
                                                         vulkanContext_.queueFamily(),
                                                         config_.sensorOrientationDegrees,
                                                         displayRotationDegrees_,
                                                         scopeDeviceRotationDegrees_,
                                                         lofic.black,
                                                         lofic.white,
                                                         params.wb,
                                                         params.sensorToSrgb,
                                                         metadata,
                                                         frameTonemapParams,
                                                         renderedExposureFeedbackEnabled,
                                                         false,
                                                         false,
                                                         {},
                                                         2u,
                                                         true,
                                                         {}};
    recordInput.meterScale = lofic.headroom;
    // The live viewfinder of a recording frame: the recording's own pass meters and owns the multiframe ring.
    recordInput.multiframeEnabled = !liveMonitorPass_ && capturePort_.multiframeEnabled();
    const bool ringDirect = recordInput.multiframeEnabled && config_.diagnosticMode == 0u &&
                            acquired.raw->importBufferAvailable && ringFromImportBuffer();
    // A frame the ring can only take through the bridge, while the bridge images are not allocated (skipped at
    // configure because frames normally fill the ring from their import buffer): this frame records as without
    // multiframe and skips the ring; the session allocates the bridge before the next frame.
    bool ringStarved = false;
    if (recordInput.multiframeEnabled && !ringDirect && slot->rawCopy.image == VK_NULL_HANDLE) {
        recordInput.multiframeEnabled = false;
        ringStarved = true;
        bridgeRequested_.store(true, std::memory_order_release);
        if (multiframeStarveLoggedGeneration_ != config_.generation) {
            multiframeStarveLoggedGeneration_ = config_.generation;
            lifecyclePort_.postDiagnostic(
                "MULTIFRAME_RING_STARVED reason=bridge_not_allocated importBuffer=" +
                std::string(acquired.raw->importBufferAvailable ? "yes" : "no") + " remedy=allocate_bridge");
        }
    }
    if (ringDirect) {
        recordInput.pushMultiframeFromBuffer = [&, command = slot->command](VkBuffer buffer, uint32_t rowLengthPixels) {
            capturePort_.recordMultiframeFrameFromBuffer(command, buffer, rowLengthPixels, params.timestampNs, metadata,
                                                         colorState);
        };
    }
    recordInput.distortionCorrectionEnabled = distortionCorrectionEnabled_.load(std::memory_order_relaxed);
    recordInput.videoCropOutWidth = videoCropOutWidth_.load(std::memory_order_relaxed);
    recordInput.videoCropOutHeight = videoCropOutHeight_.load(std::memory_order_relaxed);
    recordInput.videoHighFps = videoHighFps_.load(std::memory_order_relaxed);
    recordInput.filmEnabled = filmSimEnabled_;
    recordInput.filmLook = filmLook_;
    recordInput.viewfinderDivisor = viewfinderDivisor_;
    recordInput.presentationEnabled = acquired.swapIndex.has_value();
    recordInput.highlightMethod = highlightMethod_;
    recordInput.highlightThreshold = highlightThreshold_;
    recordInput.highlightCompression = highlightCompression_;
    recordInput.sceneExposureEnabled = !liveMonitorPass_ && diagnosticsPort_.sceneKeyMeteringEnabled();
    if (recordInput.sceneExposureEnabled) {
        recordInput.sceneSpot = diagnosticsPort_.sceneMeteringSpot();
        recordInput.sceneWeighting = diagnosticsPort_.sceneMeteringWeighting();
        recordInput.sceneFocus = diagnosticsPort_.sceneMeteringFocus();
        recordInput.sceneSample = diagnosticsPort_.sceneWbSample();
    }
    if (acquired.videoIndex && videoOutput_) {
        const auto cameraToAp1 = RawDevelopRecorder::composeCameraToAp1(params.sensorToSrgb);
        rawrcam::video::VideoDemosaic::Frame videoFrame{};
        const bool directBuffer = acquired.raw->importBufferAvailable;
        videoFrame.rawView = (directBuffer || config_.experimentalZeroCopy) ? acquired.raw->view : slot->rawCopy.view;
        if (directBuffer) {
            videoFrame.rawBuffer = acquired.raw->importBuffer;
            videoFrame.rawStridePixels = acquired.raw->importBufferStridePixels;
        }
        videoFrame.black = lofic.black;
        videoFrame.wb = params.wb;
        videoFrame.white = lofic.white;
        videoFrame.cfa = config_.cfa;
        videoFrame.cameraToLinearSrgb = params.sensorToSrgb;
        if (config_.lensShadingCorrectionEnabled && !metadata.lensShadingMap.empty()) {
            videoFrame.lensShading = metadata.lensShadingMap.data();
            videoFrame.lensShadingCount = metadata.lensShadingMap.size();
            videoFrame.lensShadingWidth = metadata.lensShadingMapWidth;
            videoFrame.lensShadingHeight = metadata.lensShadingMapHeight;
        }
        videoFrame.noiseProfileValid =
            rawrcam::develop::rendered::resolveDenoiseNoise(metadata, videoFrame.noiseA, videoFrame.noiseB);
        recordInput.recordPrimaryVideo = [&, videoFrame, cameraToAp1, frameTonemapParams] {
            videoOutput_->setLensDistortion(metadata.cameraContext ? metadata.cameraContext->profileDistortion
                                                                   : std::nullopt);
            videoOutput_->setLensMirror(metadata.cameraContext ? metadata.cameraContext->profileMirror : 0u);
            videoOutput_->setDcpProfile(metadata.cameraContext ? metadata.cameraContext->dcpProfile : nullptr,
                                        params.colorState->calibrationWeight1);
            if (rawrcam::camera::zoomPerLens())  // audit 10: this frame's own lens's zoom (see the look-ahead path)
                videoOutput_->setFrameZoom(rawrcam::camera::frameDigitalZoom(
                    metadata.cameraContext ? metadata.cameraContext->lensId : std::string(),
                    rawrcam::camera::ZoomReader::Video));
            markStabilizerFrame(metadata, params.timestampNs, config_.rawWidth, config_.rawHeight);
            videoOutput_->record(slot->command, slotIndex, *acquired.videoIndex, config_.rawWidth, config_.rawHeight,
                                 videoFrame, cameraToAp1, frameTonemapParams, performanceTracker_);
        };
    }
    // Rawr 17U fork: the idle video viewfinder is stabilised too (RawDevelopRecorder): its frame timing and focal.
    // With no recording, or before its first frame (the encoder starting: 0.2 s of unstabilised, 1.2x wider
    // viewfinder at the press otherwise), not for a frame dropped mid-recording: the recorder owns the engine's
    // room then.
    const bool recordingStarted =
        videoOutput_ && videoOutput_->ready() &&
        !(videoOutput_->stampsPresentTime() &&
          encoderTimestampNs(metadata, params.timestampNs) < videoOutput_->startedAtNs());
    recordInput.idleVideoStabilize = !recordInput.recordPrimaryVideo && recordInput.videoCropOutWidth != 0 &&
                                     config_.diagnosticMode == 0u && (!recordingStarted || liveMonitorPass_);
    recordInput.stabilizeOwnsEngine = !liveMonitorPass_;
    // Rawr 17U fork: the viewfinder shows what the take being prepared will do (geometry::stabilizerReachHint).
    rawrcam::geometry::stabilizerReachHint().store(
        videoOutput_ ? videoOutput_->stabilizerReach(metadata.cameraContext && metadata.cameraContext->dcpProfile) : -1,
        std::memory_order_relaxed);
    if (recordInput.idleVideoStabilize)
        markStabilizerFrame(metadata, params.timestampNs, config_.rawWidth, config_.rawHeight, false);
    const auto recordResult = resources_.recorder()->record(recordInput, pipelineAuditSubmitCount_);
    if (capturePort_.multiframeEnabled() && !recordResult.multiframePushed && !ringStarved) {
        capturePort_.recordMultiframeFrame(slot->command, slot->rawCopy.image, params.timestampNs, metadata,
                                           colorState);
    }
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RecordEnd, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    vkCheck(vkEndCommandBuffer(slot->command), "vkEndCommandBuffer");
    // The GPU RAW10 unpack (compute) or RAW16 copy (transfer) reads the camera
    // buffer before the recorder's own first RAW access.
    return RecordedSubmit{recordResult.rawWaitStage |
                          (acquired.raw->gpuUnpack ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT
                                                   : 0u)};
}

void FrameSubmitCoordinator::submitAndPresent(const SubmitParams& params, const AcquiredSubmit& acquired,
                                              const RecordedSubmit& recorded, bool& submitted) {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    const auto& metadata = *params.metadata;
    auto* slot = acquired.slot;
    const uint32_t slotIndex = acquired.slotIndex;

    std::array<VkSemaphore, 3> waits{};
    std::array<VkPipelineStageFlags, 3> stages{};
    uint32_t waitCount = 0;
    if (acquired.swapIndex) {
        waits[waitCount] = slot->imageAvailable;
        stages[waitCount++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if (params.acquireFenceFd >= 0) {
        int fd = dup(params.acquireFenceFd);
        if (fd < 0) throw std::runtime_error("dup acquire fence failed");
        VkImportSemaphoreFdInfoKHR ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        ii.semaphore = slot->cameraAcquire;
        ii.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        ii.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        ii.fd = fd;
        const VkResult ir = vulkanContext_.importSemaphoreFd()(vulkanContext_.device(), &ii);
        if (ir != VK_SUCCESS) {
            close(fd);
            vkCheck(ir, "vkImportSemaphoreFdKHR");
        }
        waits[waitCount] = slot->cameraAcquire;
        stages[waitCount++] = recorded.rawWaitStage;
    }
    if (acquired.videoIndex && videoOutput_) {
        if (const VkSemaphore available = videoOutput_->available(slotIndex)) {
            waits[waitCount] = available;
            stages[waitCount++] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
    }

    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = waitCount;
    si.pWaitSemaphores = waits.data();
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &slot->command;
    std::array<VkSemaphore, 2> signals{};
    uint32_t signalCount = 0;
    if (acquired.swapIndex) signals[signalCount++] = slot->renderFinished;
    if (acquired.videoIndex && videoOutput_) signals[signalCount++] = videoOutput_->rendered(slotIndex);
    si.signalSemaphoreCount = signalCount;
    si.pSignalSemaphores = signals.data();
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::QueueSubmitBegin, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::QueueMutexWait, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    {
        std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::QueueMutexAcquired, params.timestampNs,
                     metadata.frameOrdinal, static_cast<int32_t>(slotIndex), metadata.exposureTimeNs,
                     metadata.sensitivity);
        vkCheck(vkQueueSubmit(vulkanContext_.queue(), 1, &si, slot->fence), "vkQueueSubmit");
    }
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::QueueMutexReleased, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::QueueSubmitEnd, params.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
    submitted = true;
    // The GPU now reads the camera buffer: the slot owns it before anything
    // else can throw, so an accepted frame is always retired by its fence.
    slot->submitted = true;
    slot->imageLease = params.lease->takeImage();
    slot->timestampNs = params.timestampNs;
    capturePort_.commitMultiframeFrame(params.timestampNs);

    slot->metadataSnapshot = metadata;
    slot->colorStateSnapshot = *params.colorState;
    performanceTracker_.recordSubmitted();

    if (acquired.videoIndex && videoOutput_) {
        VkResult videoPresent = VK_SUCCESS;
        {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            const auto pts = static_cast<uint64_t>(encoderTimestampNs(metadata, params.timestampNs));
            notePresentedPts(pts);
            videoPresent = videoOutput_->present(vulkanContext_.queue(), slotIndex, *acquired.videoIndex, pts);
        }
        if (videoPresent == VK_SUCCESS || videoPresent == VK_SUBOPTIMAL_KHR)
            ++videoSubmitted_;
        else {
            ++videoDrops_;
            ++videoDropReasons_.presentFail;
            lifecyclePort_.postDiagnostic("VIDEO_PRESENT_FAIL result=" + std::to_string(videoPresent));
        }
    }
    if (acquired.swapIndex) {
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::PresentBegin, params.timestampNs, metadata.frameOrdinal,
                     static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity);
        VkResult presentResult;
        {
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            presentResult =
                swapchainRenderer_.present(vulkanContext_.queue(), slot->renderFinished, *acquired.swapIndex);
        }
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::PresentEnd, params.timestampNs, metadata.frameOrdinal,
                     static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity, 0u, presentResult);
        if ((presentResult == VK_SUCCESS || presentResult == VK_SUBOPTIMAL_KHR) &&
            !metadata.hidePreview && !metadata.optimizedStillRequestId.value_or(0) && metadata.cameraContext) {
            swapchainRenderer_.noteLivePresentation(metadata.cameraContext->cameraContextGeneration, params.timestampNs);
        }
        if (presentResult == VK_ERROR_OUT_OF_DATE_KHR) {
            lifecyclePort_.notifySwapchainOutOfDate();
            if (acquired.videoIndex) ++previewSkippedDuringVideo_;
        } else if (presentResult != VK_SUCCESS && presentResult != VK_SUBOPTIMAL_KHR) {
            vkCheck(presentResult, "vkQueuePresentKHR");
        }
    }
}

void FrameSubmitCoordinator::recoverFailedSubmit(uint32_t slotIndex, bool slotSelected, bool queueSubmitted,
                                                 bool swapchainImageAcquired, const char* error) {
    if (slotSelected && !queueSubmitted) {
        diagnosticsPort_.discardScopesSlot(slotIndex);
    }
    // Repeated identical failures are rate-limited: vendor builds mute an app's
    // logcat after heavy logging, which would hide the first (useful) lines.
    // The key drops the per-buffer facts suffix (" | ...") so rotating AHBs count as one failure.
    std::string failureKey(error);
    if (const auto facts = failureKey.find(" | "); facts != std::string::npos) failureKey.resize(facts);
    if (lastSubmitFailure_ == failureKey) {
        ++repeatedSubmitFailures_;
    } else {
        lastSubmitFailure_ = std::move(failureKey);
        repeatedSubmitFailures_ = 0;
    }
    // VK_ERROR_SURFACE_LOST_KHR on acquire: the preview surface went away under a camera session reconfigure (lens or
    // mode switch). Expected and recovered below, so it is not logged as an error.
    const bool surfaceLost = std::strstr(error, "vkAcquireNextImageKHR VkResult=-1000000000") != nullptr;
    if (repeatedSubmitFailures_ < 3 || repeatedSubmitFailures_ % 300 == 0) {
        if (surfaceLost)
            LOGI("PREVIEW_SURFACE_LOST (repeat %llu): preview frame dropped during a session reconfigure",
                 static_cast<unsigned long long>(repeatedSubmitFailures_));
        else
            LOGE("submit failed (repeat %llu): %s", static_cast<unsigned long long>(repeatedSubmitFailures_), error);
    }
    if (videoActive()) lastVideoSubmitFailure_ = error;
    lifecyclePort_.postDiagnostic(std::string("SUBMIT_FAILURE ") + error);
    if (queueSubmitted) return;

    // A successful acquire signals imageAvailable and transfers one
    // swapchain image to the application. If command recording/import fails
    // before submit, neither can be reused as though acquire never happened.
    // Recreate the swapchain to release the acquired image, then replace the
    // slot's binary synchronization objects so the signaled semaphore and
    // reset-but-unsignaled fence cannot leak into a later frame.
    if (swapchainImageAcquired) {
        try {
            lifecyclePort_.notifySwapchainOutOfDate();
            frameSlots_.recreateSyncObjects(slotIndex);
            lifecyclePort_.postDiagnostic("SWAPCHAIN_PRE_SUBMIT_RECOVERY_PASS slot=" + std::to_string(slotIndex));
        } catch (const std::exception& recoveryError) {
            lifecyclePort_.postDiagnostic(std::string("SWAPCHAIN_PRE_SUBMIT_RECOVERY_FAIL slot=") +
                                          std::to_string(slotIndex) + " error=" + recoveryError.what());
        }
    }
    if (videoOutput_ && videoOutput_->ready()) {
        // A video acquire can have signaled a binary semaphore even when
        // recording fails before queue submission. Retire that swapchain.
        videoOutput_->stop();
        ++videoDropReasons_.submitFail;
        lifecyclePort_.postDiagnostic("VIDEO_STOPPED_AFTER_PRE_SUBMIT_FAILURE");
    }

    performanceTracker_.recordDropped();
}

FrameSubmitCoordinator::LoficView FrameSubmitCoordinator::loficView(const SubmitParams& params,
                                                                    const rawrcam::vulkan::ImportedRaw& raw) {
    if (!(raw.loficHeadroom > 1.0f) || !raw.loficShortBuffer) return {params.black, params.white, 1.0f};
    const rawrcam::imaging::LoficViewfinderRange range{raw.loficHeadroom, raw.loficOutScale};
    return {rawrcam::imaging::loficViewfinderBlack(params.black, range),
            rawrcam::imaging::loficViewfinderWhite(params.white, range), raw.loficHeadroom};
}

float FrameSubmitCoordinator::previewPostGain(const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
    const float gain = lifecyclePort_.postGainFor(metadata);
    const double exposure = double(metadata.exposureTimeNs) * double(metadata.sensitivity);
    if (!(exposure > 0.0)) return gain;
    // Bracket preview, from apos-fandango's rawr-xiaomi14u (BracketPreview.h): while a frame of the set is held, the
    // viewfinder at that frame's exposure, its gain frozen at the press, so the picture shows the frame darker or
    // brighter instead of being brought back to the meter's brightness (the repeating seed stays as it was).
    {
        const float previewEv = x14u::bracketPreviewEv().load(std::memory_order_relaxed);
        const bool untagged = !metadata.optimizedStillRequestId || *metadata.optimizedStillRequestId == 0;
        if (untagged && std::isfinite(previewEv)) {
            if (!(bracketPreviewRefExposure_ > 0.0)) {
                bracketPreviewRefExposure_ = lastRepeatingExposure_ > 0.0 ? lastRepeatingExposure_ : exposure;
                bracketPreviewRefGain_ = lastRepeatingExposure_ > 0.0 ? lastRepeatingGain_ : gain;
                LOGI("BRACKET_PREVIEW_START refExposureIso=%.0f refGain=%.3f", bracketPreviewRefExposure_ / 1000.0,
                     double(bracketPreviewRefGain_));
            }
            const double wanted = bracketPreviewRefExposure_ * std::exp2(double(previewEv));
            return std::clamp(float(double(bracketPreviewRefGain_) * wanted / exposure), 0.01f, tonemap::kMaxAePostGain);
        }
        if (untagged && bracketPreviewRefExposure_ > 0.0) bracketPreviewRefExposure_ = 0.0;
    }
    // Rawr 17U fork, LOFIC photo (Paulo, Dec 8): the shutter takes its own exposure on the repeating frames (AE off,
    // ISO 469 0.8 ms -> ISO 50 23 ms here), and once it is given back the camera's AE re-converges for about a second
    // through a cycle of exposures (ISO 350 0.22 ms, 50 2.9 ms, 681 0.22 ms, 397 0.39 ms...) whose preview gain does
    // not follow them: the viewfinder flashed bright, dipped, then flickered every other frame. From the shot's first
    // frame until the exposure settles back near the viewfinder's own, every frame is shown at the brightness the
    // viewfinder had just before the shutter (its exposure x gain held), and none of them reseeds that.
    // Live LOFIC ETTR can run up to +7 EV above the display target (e.g. Highlight -5 EV + sensor lift).
    const auto loficGainFloor = [](bool live) { return live ? 1.0f / 128.0f : 1.0f / 32.0f; };
    if (rawrcam::imaging::LoficGrab::instance().shotViewfinderExposure(metadata.sensitivity, metadata.exposureTimeNs) > 0.0)
        loficHoldFrames_ = 60;  // 2 s at the most
    if (loficHoldFrames_ > 0 && lastRepeatingExposure_ > 0.0) {
        const double ratio = exposure / lastRepeatingExposure_;
        const bool settled = !rawrcam::imaging::LoficGrab::instance().shotViewfinderExposure(metadata.sensitivity,
                                                                                            metadata.exposureTimeNs) &&
                             ratio > 0.75 && ratio < 1.33 && exposure == loficPreviousExposure_;
        loficPreviousExposure_ = exposure;
        if (settled) {
            LOGI("LOFIC_HOLD_END frames_left=%u iso=%d exposureNs=%lld gain=%.3f", loficHoldFrames_,
                 (int)metadata.sensitivity, (long long)metadata.exposureTimeNs, double(gain));
            loficHoldFrames_ = 0;
        } else {
            --loficHoldFrames_;
            const bool live = rawrcam::imaging::LoficGrab::instance().exposureIntent().liveMeterEnabled;
            const float held = std::clamp(lastRepeatingGain_ * float(lastRepeatingExposure_ / exposure),
                                          loficGainFloor(live), tonemap::kMaxAePostGain);
            LOGI("LOFIC_HOLD iso=%d exposureNs=%lld gain=%.3f -> %.3f", (int)metadata.sensitivity,
                 (long long)metadata.exposureTimeNs, double(gain), double(held));
            rawrcam::imaging::LoficGrab::instance().noteViewfinderExposure(exposure, held);
            return held;
        }
    }
    if (!metadata.optimizedStillRequestId || *metadata.optimizedStillRequestId == 0) {
        lastRepeatingExposure_ = exposure;
        lastRepeatingGain_ = gain;
        // Rawr 17U fork, LOFIC viewfinder (Paulo, Dec 9, loficvf6/7): with no shot at all the camera's AE keeps
        // cycling on the LOFIC lens (ISO 50 <-> ~141 every ~1.7 s, with or without the adaptive +EV), and the preview
        // gain does not follow it: the viewfinder dipped ~1 EV and back. On this lens the brightness shown (exposure x
        // gain) is smoothed over about a second, so a step in exposure alone no longer shows while the scene still
        // moves the viewfinder within a second.
        if (rawrcam::imaging::LoficGrab::instance().active()) {
            const double product = double(gain) * exposure;
            const bool live = rawrcam::imaging::LoficGrab::instance().exposureIntent().liveMeterEnabled;
            if (live)
                loficShownProduct_ = rawrcam::imaging::loficPreviewProduct(loficShownProduct_, product, loficShownNs_,
                                                                         metadata.timestampNs);
            else if (!(loficShownProduct_ > 0.0)) loficShownProduct_ = product;
            else loficShownProduct_ = std::exp(std::log(loficShownProduct_) + 0.06 * (std::log(product) - std::log(loficShownProduct_)));
            loficShownNs_ = metadata.timestampNs;
            const float shown = std::clamp(float(loficShownProduct_ / exposure), loficGainFloor(live), tonemap::kMaxAePostGain);
            lastRepeatingGain_ = shown;
            // Publish the gain actually shown after smoothing for the next DNG's exposure compensation.
            rawrcam::imaging::LoficGrab::instance().noteViewfinderExposure(exposure, shown);
            return shown;
        }
        loficShownProduct_ = 0.0;
        loficShownNs_ = 0;
        return gain;
    }
    if (lastRepeatingExposure_ <= 0.0) return gain;
    // From apos-fandango's rawr-xiaomi14u: a flash-lit still is darker in exposure only because the flash
    // supplies the light. Scaling it back up to the ambient preview's
    // brightness double-exposes the subject (blown close-ups on 1x/5x).
    if (metadata.flashState == 3 /* ACAMERA_FLASH_STATE_FIRED */ && metadata.flashMode != 2 /* ACAMERA_FLASH_MODE_TORCH */) {
        LOGI("FLASH_STILL_GAIN stillExposureNs=%lld stillIso=%d previewExposureIso=%.0f previewGain=%.3f ambientMatch=%.3f used=1.0",
             (long long)metadata.exposureTimeNs, (int)metadata.sensitivity, lastRepeatingExposure_ / 1000.0,
             double(lastRepeatingGain_), double(lastRepeatingGain_ * float(lastRepeatingExposure_ / exposure)));
        return 1.0f;
    }
    // Interior-ISO calibration probes and HDR+ long frames can also be
    // brighter than preview. Match the repeating frames' rendered brightness
    // (their gain includes any HDR+ headroom lift) without changing the
    // repeating seed. Same ceiling the tonemap engine enforces.
    return std::min(tonemap::kMaxAePostGain, lastRepeatingGain_ * float(lastRepeatingExposure_ / exposure));
}

bool FrameSubmitCoordinator::submitAhb(uint64_t timestampNs, rawrcam::imaging::RawFrameLease& lease,
                                       const std::array<float, 4>& black, float white,
                                       const std::array<float, 4>& wb, const std::array<float, 9>& sensorToSrgb,
                                       const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                                       const rawrcam::color::FrameColorTransform& colorState) {
    AImage* const imageLease = lease.image();
    AHardwareBuffer* const ahb = lease.ahb();
    const int acquireFenceFd = lease.fence();
    const bool videoReady = videoOutput_ && videoOutput_->ready() && config_.diagnosticMode == 0u;
    const bool uiActive = uiPresentationActive_.load(std::memory_order_relaxed) || capturePort_.multiframeEnabled();
    if (!configured_ || ((!uiActive || !swapchainRenderer_.ready() || presentationPaused_) && !videoReady)) return false;
    // Stabiliser look-ahead ring (hundreds of MB): free it once frames flow without a recording for long enough that
    // every frame slot has been reused, i.e. the GPU has finished the last recorded frame that read it.
    if (lookahead_ && !videoReady && ++lookaheadIdleFrames_ > 4 * rawrcam::imaging::kRealtimeFramesInFlight + 8) {
        releaseLookahead();  // waits for the GPU: the count alone does not prove the last reader finished
    }
    // Rawr 17U fork: build the ring on the press, during the encoder's pre-roll (frames before its start are not
    // recorded), not on the first recorded frame: the 40-90 ms build there stalled the slots and every clip lost
    // 2-4 frames at its start (VIDEO_START_DIAG noSlot=3-4, Dec 13). lookaheadForRecording latches the recording,
    // so its first frame finds the ring built and empty.
    if (videoReady && videoOutput_->stampsPresentTime() && lookaheadRecording_ != videoOutput_->startedAtNs() &&
        encoderTimestampNs(metadata, timestampNs) < videoOutput_->startedAtNs()) {
        (void)lookaheadForRecording();
    }

    if (metadata.cameraContext && metadata.cameraContext->guardStillExposure && !metadata.optimizedStillRequestId) {
        lifecyclePort_.observePreviewBlackFloor(metadata, rawrcam::imaging::sampleRawBlackFloor(
            imageLease, ahb, acquireFenceFd, int(metadata.cameraContext->rawPreviewCfa)));
    }

    // Rawr 17U fork: AUTO TRIGGER reads a coarse grid of each viewfinder RAW frame while it is armed (Photo only).
    if (!videoReady && imageLease && metadata.cameraContext && !metadata.optimizedStillRequestId &&
        rawrcam::capture::AutoTrigger::instance().armed()) {
        rawrcam::capture::AutoTrigger::instance().observeFrame(
            imageLease, ahb, acquireFenceFd, float(*std::min_element(black.begin(), black.end())), float(white),
            metadata.exposureTimeNs, metadata.sensitivity, timestampNs);
    }

    // The CPU read below waits on the camera fence and touches the whole RAW
    // buffer; during recording that stall lands in the encoder's frame cadence.
    // On by default (bring-up logs rely on RAW_CONTENT_STATS); `setprop debug.rawr.raw_content_stats 0` before
    // launch turns it off. Read once per process, not per frame.
    static const bool rawStatsEnabled = [] {
        char value[PROP_VALUE_MAX] = {};
        return !(__system_property_get("debug.rawr.raw_content_stats", value) > 0 && value[0] == '0');
    }();
    if (rawStatsEnabled && !videoReady && imageLease && metadata.cameraContext &&
        (lastRawContentStatsNs_ == 0 || timestampNs < lastRawContentStatsNs_ ||
         timestampNs - lastRawContentStatsNs_ >= 1'000'000'000ull)) {
        lastRawContentStatsNs_ = timestampNs;
        rawrcam::imaging::RawContentStatsInput statsInput;
        statsInput.cfa = static_cast<int>(metadata.cameraContext->rawPreviewCfa);
        statsInput.blackLevel = *std::min_element(black.begin(), black.end());
        statsInput.whiteLevel = white;
        statsInput.quadStep = 16;
        const std::string stats = "PREVIEW " +
                                  rawrcam::imaging::sampleRawContentStats(imageLease, ahb, acquireFenceFd, statsInput) +
                                  " frame=" + std::to_string(metadata.frameOrdinal) +
                                  " exposureTimeNs=" + std::to_string(metadata.exposureTimeNs) +
                                  " sensitivity=" + std::to_string(metadata.sensitivity);
        LOGI("%s", stats.c_str());
        lifecyclePort_.postDiagnostic(stats);
    }

    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::SubmitBegin, timestampNs, metadata.frameOrdinal, -1,
                 metadata.exposureTimeNs, metadata.sensitivity);
    // Rawr 17U fork: every clip lost 2-17 frames in its first 0.1-0.3 s (round 3, Dec 13). For the first 1.5 s of
    // each recording: which frames reached this point (ordinal gaps were lost before it), how long after the
    // previous one, and the drop reasons counted meanwhile; logged once (logcat VIDEO_START_DIAG).
    if (videoReady && videoOutput_) {
        const int64_t rec = videoOutput_->startedAtNs();
        const int64_t wallNs = clockNs(CLOCK_MONOTONIC);
        if (rec != startDiagRecording_) {
            startDiagRecording_ = rec;
            startDiagBeginNs_ = wallNs;
            startDiagLastNs_ = 0;
            startDiagDone_ = false;
            startDiagLine_.clear();
        }
        if (!startDiagDone_) {
            if (startDiagLine_.size() < 3000) {
                startDiagLine_ += " " + std::to_string(metadata.frameOrdinal % 10000) + "@" +
                                  std::to_string(startDiagLastNs_ ? (wallNs - startDiagLastNs_) / 1'000'000 : 0);
            }
            startDiagLastNs_ = wallNs;
            if (wallNs - startDiagBeginNs_ > 1'500'000'000) {
                startDiagDone_ = true;
                const auto& r = videoDropReasons_;
                LOGI("VIDEO_START_DIAG noSlot=%llu encoderBusy=%llu presentFail=%llu pairer=%llu stale=%llu "
                     "submitFail=%llu geometry=%llu ringBuildMs=%lld frames(ordinal@msSincePrev):%s",
                     (unsigned long long)r.noSlot, (unsigned long long)r.encoderBusy,
                     (unsigned long long)r.presentFail, (unsigned long long)r.pairer, (unsigned long long)r.stale,
                     (unsigned long long)r.submitFail, (unsigned long long)r.geometry,
                     (long long)lookaheadBuildMs_, startDiagLine_.c_str());
            }
        }
        // Rawr 17U fork (Dec 22): the reasons for the whole recording, every 2 s (running totals; only the first
        // 1.5 s were logged, so ~280 render-loop drops in a 4K60 take could not be told apart).
        if (startDiagDone_ && wallNs - dropDiagNs_ > 2'000'000'000) {
            dropDiagNs_ = wallNs;
            const auto& r = videoDropReasons_;
            LOGI("VIDEO_DROP_REASONS noSlot=%llu encoderBusy=%llu presentFail=%llu pairer=%llu stale=%llu "
                 "submitFail=%llu geometry=%llu submitted=%llu path=%s",
                 (unsigned long long)r.noSlot, (unsigned long long)r.encoderBusy, (unsigned long long)r.presentFail,
                 (unsigned long long)r.pairer, (unsigned long long)r.stale, (unsigned long long)r.submitFail,
                 (unsigned long long)r.geometry, (unsigned long long)videoSubmitted_,
                 rawrcam::video::videoPathState().load(std::memory_order_relaxed));
        }
    }
    const SubmitParams params{timestampNs, ahb, acquireFenceFd, &lease,    black,
                              white,       wb,  sensorToSrgb,   &metadata, &colorState};
    uint32_t slotIndex = 0;
    bool slotSelected = false;
    bool swapchainImageAcquired = false;
    bool queueSubmitted = false;
    try {
        releaseCompletedSlots(false);
        drainThumbnails();
        auto* slot = frameSlots_.findAvailable(&slotIndex);
        if (!slot) {
            trace.record(rawrcam::diagnostics::RuntimeTraceStage::SlotUnavailable, timestampNs, metadata.frameOrdinal);
            performanceTracker_.recordDropped();
            if (videoReady) {
                ++videoDrops_;
                ++videoDropReasons_.noSlot;
            }
            return false;
        }
        slotSelected = true;
        auto acquired = acquireSubmitSlot(params, slot, slotIndex);
        if (!acquired) return false;
        swapchainImageAcquired = acquired->swapIndex.has_value();
        if (acquired->videoIndex && (acquired->raw->importBufferAvailable || slot->rawCopy.image != VK_NULL_HANDLE ||
                                     acquired->raw->view != VK_NULL_HANDLE)) {
            submitSplitVideoAndMonitor(params, *acquired, queueSubmitted);
            return true;
        }
        if (acquired->videoIndex && lookahead_ && !lookaheadFailed_ && videoOutput_ &&
            lookaheadRecording_ == videoOutput_->startedAtNs()) {
            // A live frame between delayed ones would put its timestamp out of order: skip it in the clip.
            std::lock_guard<std::mutex> queueLock(queueSubmitMutex_);
            if (videoOutput_->cancel(vulkanContext_.queue(), *acquired->videoIndex)) acquired->videoIndex.reset();
        }
        const auto recorded = recordSubmitCommands(params, *acquired);
        submitAndPresent(params, *acquired, recorded, queueSubmitted);
        return true;
    } catch (const std::exception& e) {
        if (!queueSubmitted) capturePort_.discardMultiframeFrame(timestampNs);
        recoverFailedSubmit(slotIndex, slotSelected, queueSubmitted, swapchainImageAcquired, e.what());
        return queueSubmitted;
    }
}

bool FrameSubmitCoordinator::pollSlotFence(pipeline::FrameSlot& slot, bool force) {
    if (!slot.submitted) return false;
    const VkResult result = force ? vkWaitForFences(vulkanContext_.device(), 1, &slot.fence, VK_TRUE, UINT64_MAX)
                                  : vkGetFenceStatus(vulkanContext_.device(), slot.fence);
    if (result == VK_SUCCESS) {
        return true;
    }
    if (result != VK_NOT_READY) vkCheck(result, "slot fence status");
    return false;
}

void FrameSubmitCoordinator::reportRenderedFeedback(uint32_t slotIndex, const pipeline::FrameSlot& slot) {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    const auto* traceMeta = slot.metadataSnapshot ? &*slot.metadataSnapshot : nullptr;
    const auto rendered = diagnosticsPort_.consumeExposureFeedback(slotIndex);
    if (!rendered) return;

    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderP50, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->lumaP50 * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderP95, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->lumaP95 * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderP99, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->lumaP99 * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderBright90, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->brightFraction90 * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderBright96, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->brightFraction96 * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::RenderClip, slot.timestampNs,
                 traceMeta ? traceMeta->frameOrdinal : 0, static_cast<int32_t>(slotIndex), 0, 0, 0,
                 static_cast<int64_t>(std::llround(rendered->anyChannelClippedFraction * 1000000.0f)));
}

void FrameSubmitCoordinator::reportSceneKey(uint32_t slotIndex, const pipeline::FrameSlot& slot) {
    if (!slot.metadataSnapshot) return;
    const auto& metadata = slot.sceneMetadataSnapshot ? *slot.sceneMetadataSnapshot : *slot.metadataSnapshot;
    const auto key = diagnosticsPort_.updateSceneKey(slotIndex, metadata, slot.timestampNs, videoActive());
    if (!key) return;
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::SceneKeyEv, slot.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity, 0,
                 static_cast<int64_t>(std::llround(key->keyEv * 1000000.0f)));
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::AutoKeyEv, slot.timestampNs, metadata.frameOrdinal,
                 static_cast<int32_t>(slotIndex), metadata.exposureTimeNs, metadata.sensitivity, 0,
                 static_cast<int64_t>(std::llround(key->autoKeyEv * 1000000.0f)));
}

void FrameSubmitCoordinator::reportAuditFrame(const pipeline::FrameSlot& slot) {
    if (!slot.metadataSnapshot || !slot.colorStateSnapshot) {
        return;
    }
    diagnosticsPort_.recordAuditFrame(*slot.metadataSnapshot, *slot.colorStateSnapshot);
}

void FrameSubmitCoordinator::retireSlot(uint32_t slotIndex, pipeline::FrameSlot& slot) {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    const auto frameOrdinal = slot.metadataSnapshot ? slot.metadataSnapshot->frameOrdinal : 0;
    const auto exposureTimeNs = slot.metadataSnapshot ? slot.metadataSnapshot->exposureTimeNs : 0;
    const auto sensitivity = slot.metadataSnapshot ? slot.metadataSnapshot->sensitivity : 0;
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::FenceComplete, slot.timestampNs, frameOrdinal,
                 static_cast<int32_t>(slotIndex), exposureTimeNs, sensitivity);
    performanceTracker_.consumeCompleted(slotIndex, resources_.importer() ? resources_.importer()->size() : 0,
                                         resources_.preview() ? resources_.preview()->cachedDescriptorSetCount() : 0,
                                         diagnosticsPort_.overlayNeedsRawState());
    diagnosticsPort_.integrityComplete(slotIndex);
    capturePort_.retireMultiframeFrame(slot.timestampNs);
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::ScopesBegin, slot.timestampNs, frameOrdinal,
                 static_cast<int32_t>(slotIndex));
    diagnosticsPort_.retireScopesSlot(slotIndex);
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::ScopesEnd, slot.timestampNs, frameOrdinal,
                 static_cast<int32_t>(slotIndex));
    reportRenderedFeedback(slotIndex, slot);
    reportSceneKey(slotIndex, slot);
    slot.sceneMetadataSnapshot.reset();
    reportAuditFrame(slot);

    if (slot.imageLease) {
        AHardwareBuffer* completedAhb = nullptr;
        if (AImage_getHardwareBuffer(slot.imageLease.image(), &completedAhb) == AMEDIA_OK && completedAhb != nullptr &&
            capturePort_.beginDeferredSnapshot(slot.imageLease.image(), completedAhb, slot.timestampNs)) {
            (void)slot.imageLease.release();  // The capture worker now owns the image.
        }
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::ImageRelease, slot.timestampNs, frameOrdinal,
                     static_cast<int32_t>(slotIndex));
        slot.imageLease.reset();
    }
    slot.metadataSnapshot.reset();
    slot.colorStateSnapshot.reset();
    slot.submitted = false;
    trace.record(rawrcam::diagnostics::RuntimeTraceStage::FrameRetired, slot.timestampNs, frameOrdinal,
                 static_cast<int32_t>(slotIndex));
}

void FrameSubmitCoordinator::releaseCompletedSlots(bool force) {
    for (uint32_t i = 0; i < rawrcam::imaging::kRealtimeFramesInFlight; ++i) {
        auto& slot = frameSlots_[i];
        if (pollSlotFence(slot, force)) {
            retireSlot(i, slot);
        }
    }
}

VkImageUsageFlags FrameSubmitCoordinator::importedRawUsage() const noexcept {
    if (config_.diagnosticMode == 8u) return VK_IMAGE_USAGE_SAMPLED_BIT;
    if (config_.diagnosticMode == 0u) {
        if (!config_.experimentalZeroCopy) return VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        // The multiframe ring is fed from the owned bridge copy via
        // vkCmdCopyImage, which requires TRANSFER_SRC on the import. Preview
        // itself keeps reading the import buffer (zero-copy). Request the
        // union regardless of the multiframe toggle: reader usage is fixed
        // at configure time and the toggle must not force a restart.
        return VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (config_.diagnosticMode == 9u) return VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (config_.diagnosticMode == 11u || config_.diagnosticMode == 12u)
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (config_.diagnosticMode == 13u || config_.diagnosticMode == 14u)
        return VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (config_.diagnosticMode == 16u) return VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (config_.diagnosticMode == 15u)
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    return VK_IMAGE_USAGE_STORAGE_BIT;
}

}  // namespace rawrcam::pipeline
