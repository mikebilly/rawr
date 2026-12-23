#pragma once
#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <spektrafilm/SpektraFilm.h>
#include <tonemap/TonemapEngine.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <deque>
#include <limits>
#include <string>
#include <utility>

#include "color/FrameColorTransform.h"
#include "imaging/FrameLimits.h"
#include "imaging/FramePairer.h"
#include "imaging/RawFrameIngress.h"
#include "metadata/FrameMetadataSnapshot.h"
#include "pipeline/FrameCapturePort.h"
#include "pipeline/FrameDiagnosticsPort.h"
#include "pipeline/FrameLifecyclePort.h"
#include "pipeline/RawCpuUploadPool.h"
#include "pipeline/RealtimeResources.h"
#include "vulkan/GlesRawBridge.h"

struct AAssetManager;

namespace raw_preview {
class RawPreview;
}
namespace rawrcam::imaging {
class FramePairer;
}
namespace rawrcam::presentation {
class SwapchainRenderer;
}
namespace rawrcam::vulkan {
class RawAhbImporter;
struct ImportedRaw;
class VulkanContext;
}  // namespace rawrcam::vulkan
namespace rawrcam::video {
class VideoSession;
class VideoLookahead;
}

namespace rawrcam::video {
class ImageMotionWorker;
}
namespace rawrcam::pipeline {
struct FrameSlot;
class FrameSlotPool;
}  // namespace rawrcam::pipeline
namespace rawrcam::geometry {
struct NormalizedPoint;
}  // namespace rawrcam::geometry
namespace rawrcam::diagnostics {
class GpuTimingTracker;
}
namespace rawrcam::pipeline {
class RawDevelopRecorder;

struct FrameSubmitConfiguration {
    uint64_t generation = 0;
    uint32_t rawWidth = 0;
    uint32_t rawHeight = 0;
    uint32_t previewWidth = 0;
    uint32_t previewHeight = 0;
    uint32_t cfa = 0;
    // Same-colour block side of the camera's RAW; >1 routes ingress through
    // the GPU remosaic so every consumer reads Bayer in `cfa` order.
    uint32_t cfaBlock = 1;
    uint32_t cfaQuality = 1;  // imaging::CfaRemosaicQuality: Fast 0 / Standard 1 / Detail 3
    int sensorOrientationDegrees = 0;
    uint32_t diagnosticMode = 0;
    bool experimentalZeroCopy = false;
    bool lensShadingCorrectionEnabled = false;
    float cfaBlack = 0.0f;  // raw black level in sample units (Detail remosaic regulariser)
};

// Owns the runtime state machine after Camera2 RAW/metadata enter the app and
// before a completed slot is retired. Resource creation/destruction and Android
// surface/session lifecycle remain SessionEngine responsibilities.
class FrameSubmitCoordinator final {
   public:
    FrameSubmitCoordinator(rawrcam::vulkan::VulkanContext& vulkanContext, pipeline::FrameSlotPool& frameSlots,
                           rawrcam::diagnostics::GpuTimingTracker& performanceTracker, RealtimeResources& resources,
                           rawrcam::presentation::SwapchainRenderer& presentationRenderer,
                           FrameLifecyclePort& lifecyclePort, FrameCapturePort& capturePort,
                           FrameDiagnosticsPort& diagnosticsPort, std::mutex& queueSubmitMutex, std::string filesDir);
    ~FrameSubmitCoordinator();

    FrameSubmitCoordinator(const FrameSubmitCoordinator&) = delete;
    FrameSubmitCoordinator& operator=(const FrameSubmitCoordinator&) = delete;

    void configure(const FrameSubmitConfiguration& config);
    void resetConfiguration() noexcept;
    // Destroy device-owned background still resources before VulkanContext.
    void shutdownDeviceResources() noexcept;
    // Stopping a recording with stabiliser look-ahead: lets the frames still in the ring reach the encoder (the
    // frames that keep arriving push them out; they are not encoded themselves). Blocks, bounded by the window
    // plus a margin; returns at once when the recording has no look-ahead. Any thread; call before the stop.
    void drainLookahead() noexcept;
    void clearPairing() noexcept;

    void setDisplayRotationDegrees(int value) noexcept { displayRotationDegrees_ = value; }
    void setPresentationPaused(bool value) noexcept { presentationPaused_ = value; }
    void setUiPresentationActive(bool value) noexcept { uiPresentationActive_.store(value, std::memory_order_relaxed); }
    void setVideoOutput(rawrcam::video::VideoSession* value) noexcept { videoOutput_ = value; }
    // Where recording frames are lost. Only counted while the encoder Surface is attached.
    struct VideoDropReasons {
        uint64_t noSlot = 0;       // all GPU frame slots still in flight
        uint64_t encoderBusy = 0;  // encoder swapchain had no free image
        uint64_t presentFail = 0;  // vkQueuePresentKHR to the encoder failed
        uint64_t pairer = 0;       // RAW image or metadata trimmed before pairing
        uint64_t stale = 0;        // frame from an old camera configuration
        uint64_t submitFail = 0;   // exception while recording or submitting
        uint64_t geometry = 0;     // video extent larger than the RAW frame
    };
    void resetVideoCounters() noexcept {
        videoSubmitted_ = 0;
        videoDrops_ = 0;
        previewSkippedDuringVideo_ = 0;
        videoDropReasons_ = {};
        lastVideoSubmitFailure_.clear();
    }
    [[nodiscard]] const VideoDropReasons& videoDropReasons() const noexcept { return videoDropReasons_; }
    // Error text of the submit failure that stopped the last recording, if any.
    [[nodiscard]] const std::string& lastVideoSubmitFailure() const noexcept { return lastVideoSubmitFailure_; }
    [[nodiscard]] uint64_t videoSubmitted() const noexcept { return videoSubmitted_; }
    [[nodiscard]] uint64_t videoDrops() const noexcept { return videoDrops_; }
    [[nodiscard]] uint64_t previewSkippedDuringVideo() const noexcept { return previewSkippedDuringVideo_; }
    void setScopeDeviceRotationDegrees(int value) noexcept { scopeDeviceRotationDegrees_ = value; }
    void setTonemapParams(const tonemap::TonemapParams& value) { tonemapParams_ = value; }
    void setFilmSimEnabled(bool value) noexcept { filmSimEnabled_ = value; }
    void setFilmSimLook(const spektrafilm_native::FilmLook& value) { filmLook_ = value; }
    // Idle video-mode preview crop: recording output size (0 = full frame).
    // Written on the camera worker, read on the submit thread.
    // Video mode above 30 fps: frame inside the high-fps sensor mode's image area.
    void setVideoHighFps(bool value) noexcept { videoHighFps_.store(value, std::memory_order_relaxed); }
    void setVideoPreviewCropOut(uint32_t width, uint32_t height) noexcept {
        videoCropOutWidth_.store(width, std::memory_order_relaxed);
        videoCropOutHeight_.store(height, std::memory_order_relaxed);
    }
    // Preview-only downsample divisor (2..4, default 2). Per-frame, no
    // restart or engine rebuild: the arena stays sized for 2.
    void setViewfinderDivisor(uint32_t value) noexcept { viewfinderDivisor_ = std::clamp(value, 1u, 4u); }
    void setColorMode(std::string value) { colorMode_ = std::move(value); }
    void setDiagnosticMode(uint32_t mode) noexcept {
        diagnosticMode_ = mode;
        config_.diagnosticMode = mode;
    }
    [[nodiscard]] uint32_t diagnosticMode() const noexcept { return diagnosticMode_; }
    void setExperimentalZeroCopy(bool enabled) noexcept {
        experimentalZeroCopy_ = enabled;
        config_.experimentalZeroCopy = enabled;
    }
    [[nodiscard]] bool experimentalZeroCopy() const noexcept { return experimentalZeroCopy_; }
    void setLensShadingCorrectionEnabled(bool enabled) noexcept {
        lensShadingCorrectionEnabled_ = enabled;
        config_.lensShadingCorrectionEnabled = enabled;
    }
    void setHighlightReconstructionEnabled(bool enabled) noexcept { highlightReconstructionEnabled_ = enabled; }
    void setDistortionCorrectionEnabled(bool enabled) noexcept {
        distortionCorrectionEnabled_.store(enabled, std::memory_order_relaxed);
    }
    [[nodiscard]] bool distortionCorrectionEnabled() const noexcept {
        return distortionCorrectionEnabled_.load(std::memory_order_relaxed);
    }
    void setHighlightMethod(uint32_t method, float threshold, float compression) noexcept {
        highlightMethod_ = method;
        highlightThreshold_ = threshold;
        highlightCompression_ = compression;
    }
    [[nodiscard]] bool lensShadingCorrectionEnabled() const noexcept { return lensShadingCorrectionEnabled_; }

    bool submitMetadata(const rawrcam::metadata::FrameMetadataSnapshot& metadata);
    // The generation of the newest image+metadata pair accepted since the last call, or 0. A buffer that
    // arrives without usable results never counts, so it cannot mark a session as started.
    // A multiframe frame needed the bridge images that were skipped at configure; read once by the session, which
    // then allocates them (RealtimePipeline::ensureMultiframeBridge) outside the frame's recording.
    [[nodiscard]] bool takeBridgeRequest() noexcept { return bridgeRequested_.exchange(false, std::memory_order_acq_rel); }
    [[nodiscard]] uint64_t takePairedGeneration() noexcept {
        return pairedGeneration_.exchange(0, std::memory_order_acq_rel);
    }

    void onRawFrame(rawrcam::imaging::RawFrameLease frame);
    void releaseCompletedSlots(bool force);

    [[nodiscard]] VkImageUsageFlags importedRawUsage() const noexcept;

    // CPU RAW ingress: latched for the process after the first failed GPU
    // import (the driver rejects this device's camera AHBs), or forced for
    // testing. Readers must then be CPU-readable; RAW10 streams always are.
    [[nodiscard]] bool cpuIngressRequired() const noexcept {
        return cpuIngressLatched_.load(std::memory_order_relaxed) || forceCpuIngress_.load(std::memory_order_relaxed) ||
               packed14_.load(std::memory_order_relaxed);
    }
    // LOFIC lens (CameraContextMetadata::rawPacked14): the RAW16 buffers hold packed 14-bit samples, so every
    // frame goes through the CPU upload, which unpacks them. Set before the RAW reader is created.
    void setPacked14(bool packed) noexcept {
        // Rawr 17U fork: leaving the LOFIC lens, the CPU ingress it used must not count for the next lens (it is
        // cleared again with the geometry, but the UI could read the flag in between: "CPU copy path" notice).
        if (packed14_.exchange(packed, std::memory_order_relaxed) != packed)
            cpuIngressActive_.store(false, std::memory_order_relaxed);
        cpuUpload_.setPacked14(packed);
    }
    [[nodiscard]] bool packed14() const noexcept { return packed14_.load(std::memory_order_relaxed); }
    // Rawr 17U fork: viewfinder results arrive late (CameraContextMetadata::lateViewfinderResults), see trimPairer.
    void setLateResults(bool late) noexcept { lateResults_.store(late, std::memory_order_relaxed); }
    // True once this configuration delivered a frame through CPU upload
    // (latched fallback, forced, or a RAW10 stream). Surfaced to the UI.
    // RAW16 readers then need GPU buffer access instead of image usage. A
    // block-CFA lens always does: the remosaic reads the camera buffer.
    [[nodiscard]] bool raw16BufferIngressRequired() const noexcept {
        return !bridgeSelected_.load(std::memory_order_relaxed) &&
               (raw16ImageImportLatched_.load(std::memory_order_relaxed) || config_.cfaBlock > 1u);
    }
    // This configuration's RAW16 geometry has no usable GPU ingress on this device
    // (pipeline/Raw16CpuCompatPolicy.h): every RAW16 frame of it uploads on the CPU, while the
    // other lenses keep the GPU path. Cleared by every configure().
    [[nodiscard]] bool raw16CpuCompatRequired() const noexcept {
        return raw16CpuCompatLatched_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool cpuIngressActive() const noexcept { return cpuIngressActive_.load(std::memory_order_relaxed); }
    // Rawr 17U fork: the LOFIC lens (packed RAW14) goes through the CPU upload by design.
    [[nodiscard]] bool packed14Active() const noexcept { return packed14_.load(std::memory_order_relaxed); }
    // True while the GLES bridge (GlesRawBridge.h) may still take a RAW10 frame. The reader setup asks
    // this too: the bridge imports the packed plane as a storage buffer, so the camera AHB needs GPU
    // buffer usage even after the RAW16 latch already sent this process to the CPU.
    [[nodiscard]] bool raw10GlesBridgeWanted() const noexcept {
        return raw10BridgeEnabled_.load(std::memory_order_relaxed) &&
               !raw10BridgeBroken_.load(std::memory_order_relaxed);
    }
    void setForceCpuIngress(bool enabled) noexcept { forceCpuIngress_.store(enabled, std::memory_order_relaxed); }
    // Skips the R16 image import: readers without GPU image usage can only be
    // read through the buffer import (GPU copy) or the CPU upload.
    void latchRaw16BufferIngress() noexcept {
        raw16ImageImportLatched_.store(true, std::memory_order_relaxed);
        cpuOnlyReader_.store(true, std::memory_order_relaxed);
    }
    // Frees CPU-upload resources. Caller must have the GPU idle.
    void releaseCpuUpload() noexcept { bridge_.reset(); cpuUpload_.destroy(); }

   private:
    void tryPair(uint64_t timestampNs);
    bool submitMatchedFrame(rawrcam::imaging::MatchedFrame& matched);
    // Pairer backlog cap + pressure trim. The camera reader owns maxImages=6
    // AImages while slots lease up to 3; capping pairer backlog at 2 keeps
    // total live <= 5 with headroom, so a backlog can never wedge the
    // reader's BufferQueue (self-sustaining freeze, app alive).
    // Three GPU slots + one ingress image + one unmatched image leave one
    // AImageReader lease free (maxImages=6) during ordinary preview operation.
    static constexpr size_t kMaxPairerImages = imaging::kMaxPairerImages;
    static constexpr size_t kMaxPairerImagesFullSize = 3;  // of the viewfinder reader's 6
    static constexpr size_t kMaxPairerImagesLofic = 3;     // Rawr 17U fork: late results (trimPairer)
    static constexpr size_t kMaxPairerMetadata = imaging::kMaxPairerMetadata;
    void trimPairer();

    // submitAhb phases. Acquire may clean-drop (nullopt, no recovery); record
    // and submit throw on failure so the orchestrator runs recovery once.
    struct SubmitParams {
        std::uint64_t timestampNs = 0;
        AHardwareBuffer* ahb = nullptr;
        int acquireFenceFd = -1;
        // Caller's lease. A queued submission moves its image into the slot.
        rawrcam::imaging::RawFrameLease* lease = nullptr;
        std::array<float, 4> black{};
        float white = 0.0f;
        std::array<float, 4> wb{};
        std::array<float, 9> sensorToSrgb{};
        const rawrcam::metadata::FrameMetadataSnapshot* metadata = nullptr;
        const rawrcam::color::FrameColorTransform* colorState = nullptr;
    };
    struct AcquiredSubmit {
        pipeline::FrameSlot* slot = nullptr;
        std::uint32_t slotIndex = 0;
        std::optional<std::uint32_t> swapIndex;
        std::optional<std::uint32_t> videoIndex;
        rawrcam::vulkan::ImportedRaw* raw = nullptr;
    };
    struct RecordedSubmit {
        VkPipelineStageFlags rawWaitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    };
    std::optional<AcquiredSubmit> acquireSubmitSlot(const SubmitParams& params, pipeline::FrameSlot* slot,
                                                    uint32_t slotIndex);
    RecordedSubmit recordSubmitCommands(const SubmitParams& params, const AcquiredSubmit& acquired);
    // Rawr 17U fork, LOFIC viewfinder (phase 2): the levels a frame is read with. A frame merged with its Short
    // (imaging/LoficViewfinderMerge.h) has its own black and white and is lifted back by `headroom`; any other
    // frame keeps the camera's levels (headroom 1).
    struct LoficView {
        std::array<float, 4> black{};
        float white = 0.0f;
        float headroom = 1.0f;
    };
    static LoficView loficView(const SubmitParams& params, const rawrcam::vulkan::ImportedRaw& raw);
    // Live post gain; tagged one-shot frames (HDR+ bracket dark frames) are
    // lifted to the last repeating frame's exposure so the viewfinder does
    // not flash dark while they pass through.
    float previewPostGain(const rawrcam::metadata::FrameMetadataSnapshot& metadata);
    void submitSplitVideoAndMonitor(const SubmitParams& params, const AcquiredSubmit& acquired, bool& submitted);
    // Rawr 17U fork: while a look-ahead recording renders a frame from 0.17 s ago, the viewfinder shows the live
    // frame through the preview pass (stabilised in real time), as the stock camera does. Submitted last, it carries
    // the slot fence. debug.rawr.live_monitor 0: the delayed recorded frame, as before.
    void submitLiveMonitor(const SubmitParams& params, const AcquiredSubmit& acquired);
    [[nodiscard]] static bool liveMonitorEnabled() noexcept;
    // Stabiliser look-ahead ring for the current recording, or nullptr when off (video/VideoLookahead.h).
    rawrcam::video::VideoLookahead* lookaheadForRecording();
    // Sets submitted=true once the queue submit succeeds; a later present
    // failure still leaves the slot submitted (recovered by fence retire).
    void submitAndPresent(const SubmitParams& params, const AcquiredSubmit& acquired, const RecordedSubmit& recorded,
                          bool& submitted);
    void recoverFailedSubmit(std::uint32_t slotIndex, bool slotSelected, bool queueSubmitted,
                             bool swapchainImageAcquired, const char* error);
    // On acceptance the slot owns lease's image; lease keeps the fence.
    bool submitAhb(uint64_t timestampNs, rawrcam::imaging::RawFrameLease& lease, const std::array<float, 4>& black, float white, const std::array<float, 4>& wb,
                   const std::array<float, 9>& sensorToSrgb, const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                   const rawrcam::color::FrameColorTransform& colorState);

    // Slot retirement phases. pollSlotFence reports readiness; retireSlot
    // reclaims the slot; the report* helpers fan retired-frame feedback out.
    bool pollSlotFence(pipeline::FrameSlot& slot, bool force);
    void retireSlot(std::uint32_t slotIndex, pipeline::FrameSlot& slot);
    void reportRenderedFeedback(std::uint32_t slotIndex, const pipeline::FrameSlot& slot);
    void reportAuditFrame(const pipeline::FrameSlot& slot);
    void reportSceneKey(std::uint32_t slotIndex, const pipeline::FrameSlot& slot);

    rawrcam::vulkan::VulkanContext& vulkanContext_;
    pipeline::FrameSlotPool& frameSlots_;
    rawrcam::diagnostics::GpuTimingTracker& performanceTracker_;
    RealtimeResources& resources_;
    rawrcam::presentation::SwapchainRenderer& swapchainRenderer_;
    FrameLifecyclePort& lifecyclePort_;
    FrameCapturePort& capturePort_;
    FrameDiagnosticsPort& diagnosticsPort_;
    std::mutex& queueSubmitMutex_;
    std::string filesDir_;

    std::unique_ptr<rawrcam::imaging::FramePairer> framePairer_;
    // Generation of the latest accepted image+metadata pair; read once by takePairedGeneration().
    std::atomic<uint64_t> pairedGeneration_{0};
    // Rawr 17U fork, from mikebilly's PR #18: the generation whose first frame has paired (trimPairer).
    std::atomic<uint64_t> firstPairGeneration_{0};
    std::atomic<bool> bridgeRequested_{false};
    FrameSubmitConfiguration config_{};
    bool configured_ = false;
    bool presentationPaused_ = true;
    std::atomic<bool> uiPresentationActive_{true};
    rawrcam::video::VideoSession* videoOutput_ = nullptr;
    uint64_t videoSubmitted_ = 0;
    uint64_t videoDrops_ = 0;
    // Live RAW content sampling (logcat, at most once per second of sensor time).
    uint64_t lastRawContentStatsNs_ = 0;
    double lastRepeatingExposure_ = 0.0;  // exposure time x sensitivity of the last untagged frame
    float lastRepeatingGain_ = 1.0f;
    // Bracket preview (from apos-fandango's rawr-xiaomi14u): the repeating exposure and gain at the press (0 = off).
    double bracketPreviewRefExposure_ = 0.0;
    float bracketPreviewRefGain_ = 1.0f;      // its preview post-gain
    uint32_t loficHoldFrames_ = 0;        // Rawr 17U fork: frames left to hold the pre-shot brightness (LOFIC photo)
    double loficPreviousExposure_ = 0.0;  // the previous frame's exposure x ISO while held
    double loficShownProduct_ = 0.0;  // LOFIC viewfinder: exposure x gain shown, smoothed (Rawr 17U fork)
    uint64_t loficShownNs_ = 0;
    std::string lastSubmitFailure_;
    uint64_t repeatedSubmitFailures_ = 0;
    RawCpuUploadPool cpuUpload_;
    // Stabiliser look-ahead (debug.rawr.stab_lookahead): latched per recording (videoOutput_->startedAtNs()).
    std::unique_ptr<rawrcam::video::VideoLookahead> lookahead_;
    int64_t lookaheadRecording_ = -1;
    bool lookaheadFailed_ = false;
    int64_t lookaheadLastRow0Ns_ = 0;
    double lookaheadIntervalNs_ = 0.0;  // smoothed frame interval: sizes the look-ahead window
    int lookaheadIntervalRejects_ = 0;  // consecutive intervals rejected as dropped frames
    uint32_t lookaheadIdleFrames_ = 0;  // frames since the last recorded one (frees the ring)
    void releaseLookahead() noexcept;
    // Stop drain (drainLookahead): 0 none, 1 requested, 2 draining up to lookaheadDrainLastPts_, 3 done.
    std::mutex lookaheadDrainMutex_;
    std::condition_variable lookaheadDrainCv_;
    std::atomic<int> lookaheadDrain_{0};
    std::atomic<int64_t> lookaheadDrainBudgetNs_{0};  // > 0 while a recording runs with a ring
    uint64_t lookaheadDrainLastPts_ = 0;
    bool lookaheadDrained_ = false;  // the stop point was reached: later ring output is not encoded
    // Rawr 17U fork: warm-up frames pushed so far in this recording, and whether the next frame is one too. While
    // the ring fills the viewfinder keeps its last picture (acquireSubmitSlot): showing the live warm-up frames
    // and then the delayed ones replayed the first 0.17 s and snapped by the warp difference at the switch.
    uint32_t lookaheadWarmupFrames_ = 0;
    // Rawr 17U fork (Dec 24, stab-tele-ring): the RAW width of the last frame pushed into the ring and of the last one
    // rendered from it (0 = none yet in this ring), for the lens-switch log lines; and the ring's capacity width.
    uint32_t lookaheadInWidth_ = 0, lookaheadOutWidth_ = 0;
    uint32_t lookaheadCapacityWidth() const;
    static bool stabRingShared();  // debug.rawr.stab_ring (default on; "0" off), read when the ring is built or checked
    // The RAW stage for the frame about to be rendered (VideoSession::selectRawStage). False: none fits it.
    bool selectVideoRawStage(uint32_t rawWidth, uint32_t rawHeight,
                             const rawrcam::metadata::CameraContextMetadata* context);
    bool lookaheadHoldMonitor_ = false;
    bool liveMonitorPass_ = false;  // recordSubmitCommands is rendering the live viewfinder of a recording frame
    bool liveMonitorFenceQueued_ = false;  // submitLiveMonitor queued the slot fence (its failure path must not)
    // Image-motion tracker (debug.rawr.img_motion): ring thumbnails waiting for their frame's fence, and the worker.
    struct PendingThumb {
        const rawrcam::video::VideoLookahead* ring = nullptr;
        uint32_t slot = 0;
        VkFence fence = VK_NULL_HANDLE;
        int64_t row0Ns = 0;
        uint64_t seq = 0;
    };
    std::deque<PendingThumb> pendingThumbs_;
    uint64_t thumbSeq_ = 0;
    std::unique_ptr<rawrcam::video::ImageMotionWorker> imageMotion_;
    void drainThumbnails() noexcept;
    // VIDEO_START_DIAG (submit): the first 1.5 s of each recording.
    int64_t startDiagRecording_ = -1, startDiagBeginNs_ = 0, startDiagLastNs_ = 0, lookaheadBuildMs_ = -1;
    int64_t dropDiagNs_ = 0;  // Rawr 17U fork: VIDEO_DROP_REASONS every 2 s while recording
    bool startDiagDone_ = true;
    std::string startDiagLine_;
    // RAW16 through GLES when the driver's Vulkan refuses the camera buffer (vulkan/GlesRawBridge.h).
    rawrcam::vulkan::GlesRawBridge bridge_;
    // Set in configure(), read and cleared on the ingest thread.
    std::atomic<bool> bridgeEnabled_{false};
    bool bridgeNativeChecked_ = false;
    bool bridgeNativeRefused_ = false;  // the driver imports no RAW16 AHB as a buffer
    bool bridgeLogged_ = false;
    std::atomic<bool> bridgeSelected_{false};  // sticky: readers keep image usage
    std::atomic<bool> cpuIngressLatched_{false};
    // RAW16 CPU compat for this configuration only (pipeline/Raw16CpuCompatPolicy.h). Separate from
    // cpuIngressLatched_ so a 14 mm geometry cannot strand the RAW10 lenses on the CPU upload.
    std::atomic<bool> raw16CpuCompatLatched_{false};
    std::atomic<bool> packed14_{false};
    std::atomic<bool> lateResults_{false};
    std::atomic<bool> forceCpuIngress_{false};
    std::atomic<bool> cpuIngressActive_{false};
    bool cpuIngressLogged_ = false;
    // Set when the RAW10 GPU unpack failed once; RAW10 then stays on the CPU upload.
    std::atomic<bool> raw10GpuUnpackLatched_{false};
    // Rawr 17U fork: the LOFIC Long's GPU unpack was refused once; it stays on the CPU upload.
    std::atomic<bool> packed14GpuUnpackLatched_{false};
    bool packed14GpuUnpackLogged_ = false;
    bool raw10GpuUnpackLogged_ = false;
    // RAW10 through the same GLES bridge, configured in configure() and dead after one GLES refusal.
    // Its latch is separate from the RAW16 one so a RAW16 fallback cannot strand RAW10 on the CPU.
    std::atomic<bool> raw10BridgeEnabled_{false};
    std::atomic<bool> raw10BridgeBroken_{false};
    std::atomic<bool> raw10BridgeSelected_{false};  // sticky: readers keep GPU buffer usage
    bool raw10BridgeLogged_ = false;
    // Set when the RAW16 image import failed once; RAW16 then goes through the
    // GPU buffer copy (or, if that fails too, the CPU upload).
    std::atomic<bool> raw16ImageImportLatched_{false};
    // Readers carry no GPU usage (demoted): a buffer-import failure is final.
    std::atomic<bool> cpuOnlyReader_{false};
    bool raw16GpuCopyLogged_ = false;
    bool raw16GpuCopyDeferredLogged_ = false;
    bool raw10ParityEnabled_ = false;  // debug.rawr.raw10_parity
    uint32_t raw10ParityFrame_ = 0;
    uint32_t raw10BridgeParityFrame_ = 0;
    rawrcam::vulkan::ImportedRaw& ingestRaw(const SubmitParams& params, uint32_t slotIndex);
    VideoDropReasons videoDropReasons_{};
    // Rawr 17U fork (Dec 23, audit 10): the last encoder PTS this recording acquired (keyed by its startedAtNs). A
    // frame at or before it is never encoded: camera 0 lenses' timestamps cross by up to ~60 ms at a switch (probe S).
    // `adb shell setprop debug.rawr.pts_guard 0` turns it off (read once per recording).
    int64_t videoPtsRecording_ = -1;
    int64_t lastVideoPtsNs_ = std::numeric_limits<int64_t>::min();
    uint64_t lastPresentedPtsNs_ = 0;  // log only (VIDEO_PTS_NONMONOTONIC_PRESENT): what reached the encoder last
    uint32_t videoPtsGuardLogged_ = 0;
    bool videoPtsGuard_ = true;
    void notePresentedPts(uint64_t pts);
    std::string lastVideoSubmitFailure_;
    [[nodiscard]] bool videoActive() const noexcept;
    uint64_t previewSkippedDuringVideo_ = 0;
    int displayRotationDegrees_ = 0;
    int scopeDeviceRotationDegrees_ = 0;
    tonemap::TonemapParams tonemapParams_{};
    // Written on the camera worker, read on the submit thread.
    std::atomic<bool> filmSimEnabled_ = false;
    std::atomic<uint32_t> videoCropOutWidth_{0};
    std::atomic<bool> videoHighFps_{false};
    uint32_t videoMonitorTick_ = 0;  // viewfinder throttle while recording above 30 fps
    std::array<int64_t, 8> videoScopeLastNs_{};  // per-slot scope refresh while recording
    std::atomic<uint32_t> videoCropOutHeight_{0};
    spektrafilm_native::FilmLook filmLook_{};
    uint32_t viewfinderDivisor_ = 2;
    std::string colorMode_ = "auto";
    uint32_t pipelineAuditMetadataCount_ = 0;
    uint32_t pipelineAuditPairCount_ = 0;
    uint32_t pipelineAuditSubmitCount_ = 0;
    uint32_t metadataDiagnosticCount_ = 0;
    uint32_t pairerPressureLogCount_ = 0;
    uint64_t multiframeStarveLoggedGeneration_ = 0;
    uint32_t diagnosticMode_ = 0;
    bool experimentalZeroCopy_ = false;
    bool lensShadingCorrectionEnabled_ = false;
    std::atomic<bool> distortionCorrectionEnabled_{false};
    // User settings outlive per-camera geometry and resource reconfiguration.
    bool highlightReconstructionEnabled_ = true;
    uint32_t highlightMethod_ = 0;
    float highlightThreshold_ = 1.0f;
    float highlightCompression_ = 100.0f;
};

}  // namespace rawrcam::pipeline
