#include "video/VideoFilmScale.h"
#include "capture/ReducedRaw.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "capture/single/StillCfaRemosaic.h"
#include "capture/ReducedRawMetadata.h"
#include "diagnostics/timing/GpuTimingTracker.h"
// Composition root: construction, core lifecycle, metadata ingress, shutdown.
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <future>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "camera/NativeCameraController.h"
#include "capture/persistence/AcquiredRawJournal.h"
#include "color/ColorCalibration.h"
#include "color/WhiteBalance.h"
#include "diagnostics/logging/NativeLog.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "diagnostics/timing/CaptureStageTimer.h"
#include "geometry/CfaPattern.h"
#include "geometry/LensDistortion.h"
#include "capture/FullSizeFallbacks.h"
#include "capture/BurstLimits.h"
#include "capture/multiframe/FullSizeBaseFrame.h"
#include "imaging/BinnedCorner.h"
#include "geometry/Stabilizer.h"
#include "imaging/CfaRemosaic.h"
#include "imaging/CfaRemosaicFast.h"
#include "imaging/FrameLimits.h"
#include "imaging/Raw16CpuSnapshot.h"
#include "imaging/RawFrameLease.h"
#include "metadata/MetadataDiagnostics.h"
#include "session/SessionEngine.h"
#include "video/VideoPathState.h"
#include "video/VideoResamplePolicy.h"
#include "video/ContextKeptArea.h"
#include "video_pipeline/VideoCrop.h"
#include "vulkan/VulkanDispatch.h"

namespace rawrcam::session {
namespace {
// `adb shell setprop debug.rawr.still_gpu_direct 0` keeps reduced RAW10 bursts on the CPU decode, to compare.
bool stillGpuDirectEnabled() {
    char value[PROP_VALUE_MAX]{};
    __system_property_get("debug.rawr.still_gpu_direct", value);
    return std::strcmp(value, "0") != 0;
}
// `adb shell setprop debug.rawr.fullres_zero_copy 0` keeps quad 50 MP bursts on the CPU copy into the GPU remosaic.
bool fullResZeroCopyEnabled() {
    char value[PROP_VALUE_MAX]{};
    __system_property_get("debug.rawr.fullres_zero_copy", value);
    return std::strcmp(value, "0") != 0;
}
// `adb shell setprop debug.rawr.fullres_zero_copy_verify 1`: the first zero-copy frames of a burst also take the CPU
// copy path; the diagnostics file gets how many samples differ (expected 0).
bool fullResZeroCopyVerify() {
    char value[PROP_VALUE_MAX]{};
    __system_property_get("debug.rawr.fullres_zero_copy_verify", value);
    return std::strcmp(value, "1") == 0;
}
int64_t steadyMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
std::string jsonEscape(const std::string& value) {
    std::string out;
    for (char ch : value) {
        if (ch == '"' || ch == '\\') out.push_back('\\');
        if (static_cast<unsigned char>(ch) >= 0x20) out.push_back(ch);
    }
    return out;
}
}  // namespace

SessionEngine::SessionEngine(std::string filesDir) : filesDir_(std::move(filesDir)) {
    for (int slot = 0; slot < kRawSlots; ++slot)
        rawIngressSlots_[slot].setTapGate(
            [this, slot] { return frameIngressSlot_.load(std::memory_order_acquire) == slot; });
    diagnosticSink_ = std::make_unique<rawrcam::diagnostics::DiagnosticSink>(filesDir_);
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().configureOutputPath(filesDir_ +
                                                                               "/rawrcam_internal_runtime_trace.txt");
    diagnosticSink_->initialize();
    frameAuditWriter_ =
        std::make_unique<rawrcam::diagnostics::FrameAuditWriter>(filesDir_ + "/rawrcam_frame_audit.jsonl");
    realtime_.coordinator().setTonemapParams(look_.toneParams());
    realtime_.coordinator().setColorMode(colorMode_);
    realtime_.coordinator().setVideoOutput(&videoSession_);
    rawrcam::camera::PreviewCallbacks callbacks{};
    callbacks.configurePreview = [this](uint64_t generation, const rawrcam::metadata::CameraContextMetadata& metadata,
                                        const rawrcam::camera::CameraControlCapabilities& capabilities) {
        LOGI("CONFIGURE_PREVIEW_ENTER generation=%llu", static_cast<unsigned long long>(generation));
        std::lock_guard<std::mutex> lock(mu_);
        LOGI("CONFIGURE_PREVIEW_LOCKED generation=%llu", static_cast<unsigned long long>(generation));
        // A parked lens comes back with its own, older generation (marked standby by unparkRawWindow).
        if (generation < cameraSetupGeneration_ && otherSlotOf(generation) < 0) return false;
        cameraSetupGeneration_ = generation;
        capture_.multiframe().setFullSizeExpected(metadata.photoStream);
        const bool configured = realtime_.configureCamera(generation, metadata);
        lastCameraContext_ = std::make_shared<const rawrcam::metadata::CameraContextMetadata>(metadata);
        // Recordings frame inside the image area: padded raw edges stay out.
        videoSession_.setKeptArea(videoKeptAreaLocked(metadata));
        (void)frameFromActiveShiftLocked();  // the metering bias reads its cache
        // Rawr 17U fork, lens switch while recording: the recording keeps its encoder and rebuilds its RAW stage
        // for this lens (and turns a front/back frame to the orientation it began with).
        videoSession_.setSensorOrientation(metadata.geometry.sensorOrientationDegrees);
        if (configured && videoSession_.ready()) {
            (void)videoSession_.switchLens(metadata.geometry.rawBufferWidth, metadata.geometry.rawBufferHeight);
            // The new lens's first frames follow in ~0.3-0.4 s; until then losses are still the switch's.
            if (lensSwitchDropBase_) lensSwitchUntilMs_ = steadyMillis() + 800;
        }
        // An Open Gate aspect crop follows the new lens's image area. Rawr 17U fork: so does the no-crop frame (Photo,
        // and Open Gate without an aspect), which frames the image area too: it kept the previous lens's, so a lens
        // with padded raw edges (cropEdges) left its crop on the next lens's viewfinder after Video (itzdfplayer,
        // Dec 14: open a cropped-RAW lens, go to Video, back to Photo, select the tele - the tele was cropped too).
        if (configured && videoCropBaseWidth_ == 0) applyVideoCropLocked();
        profileReaderUsage_ = metadata.rawReaderUsage;
        profileMaxImages_ = metadata.rawBufferCount;
        profileReaderProbe_ = metadata.rawBufferTestFirst;
        profileReaderDemote_ = metadata.rawBufferFallBack;
        // The RAW size may have changed (or become known): rebuild the prewarm.
        if (configured) {
            cameraCapabilities_ = capabilities;
            appendDiagnostic(rawrcam::metadata::describe(metadata));
            if (frameAuditWriter_) frameAuditWriter_->recordCameraContext(metadata);
            markVideoPrewarmDirty();
        }
        return configured;
    };
    callbacks.createRawWindow = [this](uint64_t generation, uint32_t width, uint32_t height,
                                       rawrcam::geometry::RawPixelFormat format) {
        std::lock_guard<std::mutex> lock(mu_);
        if (generation != cameraSetupGeneration_) return static_cast<ANativeWindow*>(nullptr);
        // Rawr 17U fork: a camera start runs with no other lens (every retire closes a parked one first): a reader
        // still in the other slot was left by a close that never finished (forced after a provider crash) and kept
        // every later seamless switch refused (retiring_pending, Dec 15). Drop it.
        for (int i = 0; i < kRawSlots; ++i) {
            if (i == activeIngressSlot_ || !otherSlotGeneration_[i]) continue;
            LOGI("RAW_READER_OTHER_SLOT_STALE generation=%llu slot=%d",
                 static_cast<unsigned long long>(otherSlotGeneration_[i]), i);
            freeOtherSlotLocked(i);
        }
        auto* window = createRawInputWindow(generation, width, height, format);
        if (window) {
            cameraReaderGeneration_ = generation;
            constexpr uint64_t kGpuUsage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                           AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
                                           AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
            rawReaderUsage_.readerCreated(
                generation,
                imaging::RawReaderUsageLadder::watchedUsage(profileReaderUsage_.has_value() && !profileReaderDemote_,
                                                            rawFrameIngress().requestedUsage() & kGpuUsage),
                steadyMillis());
        }
        return window;
    };
    callbacks.destroyRawWindow = [this](uint64_t generation) {
        std::lock_guard<std::mutex> lock(mu_);
        // Rawr 17U fork, seamless lens switch: a standby given up, or the reader the switch left behind. Its frames
        // were dropped as they came (held slot) or as stale; the GPU is idled first, as for the viewfinder's.
        if (const int slot = otherSlotOf(generation); slot >= 0) {
            LOGI("RAW_READER_OTHER_SLOT_DESTROYED generation=%llu slot=%d shown=%d",
                 static_cast<unsigned long long>(generation), slot, otherSlotShown_[slot] ? 1 : 0);
            freeOtherSlotLocked(slot);
            return;
        }
        if (generation != cameraReaderGeneration_) return;
        if (videoSession_.ready() && !lensSwitchDropBase_) {
            // A camera restart while recording not announced by noteLensSwitch: its pause is set aside too.
            lensSwitchDropBase_ = videoDropTotalLocked();
            lensSwitchUntilMs_ = steadyMillis() + 3000;
        }
        rawReaderUsage_.readerDestroyed(generation);
        destroyRawInput();
        cameraReaderGeneration_ = 0;
    };
    callbacks.createCaptureWindow = [this](uint64_t generation, uint32_t width, uint32_t height,
                                           rawrcam::geometry::RawPixelFormat format) {
        std::lock_guard<std::mutex> lock(mu_);
        if (generation != cameraSetupGeneration_) return static_cast<ANativeWindow*>(nullptr);
        try {
            // vivo full-size outputs configure only with no usage or GPU_DATA_BUFFER;
            // a lens profile can name another (Xiaomi: CPU read).
            const uint64_t usage = lastCameraContext_ && lastCameraContext_->photoBufferUsage
                                       ? *lastCameraContext_->photoBufferUsage
                                       : uint64_t(AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER);
            const uint32_t count = lastCameraContext_ ? lastCameraContext_->photoBufferCount : 0;
            auto* window = captureFrameIngress_.create(generation, width, height, format, usage, count);
            captureReaderGeneration_ = generation;
            fullSizeFrames_.store(0, std::memory_order_relaxed);
            fullSizeArrivalNs_.store(0, std::memory_order_relaxed);
            fullSizeSensorNs_.store(0, std::memory_order_relaxed);
            // Full size is 2x (50 MP) or 4x (200 MP) the binned pixel array; the buffer may be wider
            // (8192 vs 8160 on vivo).
            if (lastCameraContext_) {
                auto context = std::make_shared<rawrcam::metadata::CameraContextMetadata>(*lastCameraContext_);
                // The photo output may have a different CFA from the binned viewfinder.
                context->binnedFallbackContext = lastCameraContext_;
                context->cfaBlock = context->photoCfaBlock;
                auto& g = context->geometry;
                const uint32_t scale = g.pixelArrayWidth ? std::max(1u, width / g.pixelArrayWidth) : 1u;
                g.rawBufferWidth = std::min(width, scale * g.pixelArrayWidth);
                g.rawBufferHeight = std::min(height, scale * g.pixelArrayHeight);
                capture_.single().configureRawSnapshot(g.rawBufferWidth, g.rawBufferHeight, generation);
                // Reduced output is decided here, once: the merge service is sized for the geometry
                // below. A lens the reducer cannot take (levels, size, device limits) keeps full size.
                // Rawr 17U fork: a quad "half" lens reduces its remosaiced (Bayer) frames; checked as the Bayer frame.
                const bool quadHalf = capture::quadHalfRequested(*context);
                const auto reducedAs = quadHalf ? capture::quadHalfBayerContext(*context) : context;
                if (capture::reducedRawRequested(*reducedAs)) {
                    std::string reason;
                    if (const char* r = capture::reducedRawUnsupportedReason(*reducedAs, g.rawBufferWidth, g.rawBufferHeight))
                        reason = r;
                    else
                        reason = capture::ReducedRaw::deviceUnsupportedReason(vulkanContext_, g.rawBufferWidth,
                                                                              g.rawBufferHeight);
                    if (!reason.empty()) {
                        appendDiagnostic("REDUCED_RAW_FALLBACK full_size reason=" + reason);
                        context->photoReduced = false;
                        context->photoReduced25 = false;
                        context->photoHalf = false;
                        context->photoPhaseFit = false;
                    } else if (!quadHalf && context->photoPhaseFit && context->baselineWhiteLevel > 0.0f &&
                               !capture::reducedRawFitFits(context->baselineWhiteLevel)) {
                        appendDiagnostic("REDUCED_RAW_FIT_OFF reason=white_level");
                        context->photoPhaseFit = false;
                    }
                }
                const auto merged = capture::reducedRawRequested(*context)
                                        ? capture::reducedRawSize(*context, g.rawBufferWidth, g.rawBufferHeight)
                                        : capture::quadHalfRequested(*context)
                                        ? capture::reducedRawSize(*capture::quadHalfBayerContext(*context), g.rawBufferWidth,
                                                                  g.rawBufferHeight)
                                        : capture::ReducedRawSize{g.rawBufferWidth, g.rawBufferHeight};
                capture_.multiframe().configureFullSize(merged.width, merged.height, context->rawPreviewCfa);
                appendDiagnostic("FULL_SIZE_STILL_CONFIG raw=" + std::to_string(g.rawBufferWidth) + "x" +
                                 std::to_string(g.rawBufferHeight) + " buffer=" + std::to_string(width) + "x" +
                                 std::to_string(height));
                std::lock_guard<std::mutex> stillLock(fullSize_.mutex);
                fullSize_.generation = generation;
                fullSize_.readerImages = count ? count : imaging::kRawReaderMaxImages;
                fullSize_.failed = false;
                fullSize_.failures.clear();
                fullSize_.context = std::move(context);
            }
            return window;
        } catch (const std::exception& e) {
            appendDiagnostic(std::string("FULL_SIZE_READER_FAILED error=") + e.what());
            return static_cast<ANativeWindow*>(nullptr);
        }
    };
    callbacks.createStandbyRawWindow = [this](uint64_t generation, uint32_t width, uint32_t height,
                                              rawrcam::geometry::RawPixelFormat format) {
        std::lock_guard<std::mutex> lock(mu_);
        return createStandbyRawWindowLocked(generation, width, height, format);
    };
    callbacks.prepareParkedLens = [this](uint64_t generation, const rawrcam::metadata::CameraContextMetadata& metadata) {
        uint32_t width = 0, height = 0;
        rawrcam::video::VideoKeptArea kept{}, keptHighFps{};
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (otherSlotOf(generation) < 0) return;
            width = metadata.geometry.rawBufferWidth;
            height = metadata.geometry.rawBufferHeight;
            kept = rawrcam::video::contextKeptArea(width, height, metadata, false);
            keptHighFps = rawrcam::video::contextKeptArea(width, height, metadata, true);
            videoSession_.setStagesHighFps(videoHighFps_);
        }
        videoSession_.prebuildLens(width, height, kept, keptHighFps);
    };
    callbacks.unparkRawWindow = [this](uint64_t generation) {
        std::lock_guard<std::mutex> lock(mu_);
        // A parked lens (brought up early, or left behind by a switch) still has its reader in a slot of its own.
        if (otherSlotOf(generation) < 0) {
            LOGE("RAW_READER_UNPARK_REFUSED generation=%llu", static_cast<unsigned long long>(generation));
            return false;
        }
        LOGI("RAW_READER_UNPARKED generation=%llu slot=%d", static_cast<unsigned long long>(generation),
             otherSlotOf(generation));
        return true;
    };
    callbacks.heldRawFrames = [this](uint64_t generation) -> uint64_t {
        // No mu_: the controller calls this with its own lock held.
        for (int i = 0; i < kRawSlots; ++i)
            if (generation != 0 && heldFrameGeneration_[i].load(std::memory_order_acquire) == generation)
                return heldFrameCount_[i].load(std::memory_order_acquire);
        return 0;
    };
    callbacks.promoteStandbyRawWindow = [this](uint64_t generation) {
        std::lock_guard<std::mutex> lock(mu_);
        const int next = otherSlotOf(generation);
        if (next < 0 || generation != cameraSetupGeneration_ || !realtime_.configured() ||
            realtime_.generation() != generation) {
            LOGE("RAW_READER_STANDBY_PROMOTE_REFUSED generation=%llu slot=%d setup=%llu",
                 static_cast<unsigned long long>(generation), next,
                 static_cast<unsigned long long>(cameraSetupGeneration_));
            return false;
        }
        const int previous = activeIngressSlot_;
        if (cameraReaderGeneration_) rawReaderUsage_.readerDestroyed(cameraReaderGeneration_);
        // The reader left behind keeps the old lens (parked, or closing): its frames are dropped from here.
        otherSlotGeneration_[previous] = cameraReaderGeneration_;
        otherSlotShown_[previous] = cameraReaderGeneration_ != 0;
        otherSlotGeneration_[next] = 0;
        otherSlotShown_[next] = false;
        activeIngressSlot_ = next;
        frameIngressSlot_.store(next, std::memory_order_release);
        // The ingress queue's depth fits the reader now shown (a bigger lens has fewer images to spare).
        if (slotIngressImages_[next] != 0) ingressQueue_.setMaxImages(slotIngressImages_[next]);
        ingressQueue_.setActiveGeneration(generation);
        cameraReaderGeneration_ = generation;
        constexpr uint64_t kGpuUsage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER |
                                       AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT;
        rawReaderUsage_.readerCreated(
            generation,
            imaging::RawReaderUsageLadder::watchedUsage(profileReaderUsage_.has_value() && !profileReaderDemote_,
                                                        rawFrameIngress().requestedUsage() & kGpuUsage),
            steadyMillis());
        LOGI("RAW_READER_STANDBY_PROMOTED generation=%llu left=%llu slot=%d", static_cast<unsigned long long>(generation),
             static_cast<unsigned long long>(otherSlotGeneration_[previous]), activeIngressSlot_);
        return true;
    };
    callbacks.destroyCaptureWindow = [this](uint64_t generation) {
        std::lock_guard<std::mutex> lock(mu_);
        if (generation != captureReaderGeneration_) return;
        {
            std::lock_guard<std::mutex> stillLock(fullSize_.mutex);
            fullSize_.frames.clear();
            fullSize_.context.reset();
            fullSize_.requestIds.clear();
            fullSize_.claimedTimestamps.clear();
            fullSize_.burstTags.clear();
            fullSize_.burstResults.clear();
            fullSize_.results.clear();
            fullSize_.generation = 0;
            fullSize_.failed = true;
        }
        fullSize_.arrived.notify_all();
        captureFrameIngress_.destroy();
        captureReaderGeneration_ = 0;
    };
    callbacks.captureFailed = [this](uint64_t generation, int64_t frameNumber) {
        std::lock_guard<std::mutex> lock(mu_);
        rawReaderUsage_.captureFailed(generation, frameNumber);
    };
    callbacks.acquisitionFailed = [this](uint64_t generation, uint64_t tag) {
        // Camera callbacks never acquire the session lock or run teardown.
        if (!tag) failedCameraGeneration_.store(generation);
        {
            std::lock_guard<std::mutex> lock(fullSize_.mutex);
            if (generation != fullSize_.generation) return;
            if (tag)
                fullSize_.failures.insert(tag);
            else {
                fullSize_.failed = true;
                failedCameraGeneration_.store(generation);
            }
        }
        fullSize_.arrived.notify_all();
    };
    callbacks.submitMetadata = [this](const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
        return submitMetadata(metadata);
    };
    callbacks.diagnostic = [this](const std::string& line) { recordDiagnosticLine(line); };
    auto controller = std::make_unique<rawrcam::camera::NativeCameraController>(std::move(callbacks));
    controller->setSensitivityCalibrationStore(filesDir_ + "/rawrcam_iso_calibration.txt");
    controller->setStartLadderStore(filesDir_ + "/rawrcam_start_ladder.txt");
    cameraControls_.attach(std::move(controller));
    look_.start();
    videoSession_.startPrewarm();
    ingressQueue_.start();
}

SessionEngine::~SessionEngine() { shutdown(); }

bool SessionEngine::setSurface(JNIEnv* env, jobject surfaceObj, int displayRotationDegrees) {
    if (surfaceObj) ingressQueue_.setLowPowerIdle(false);
    // Retire before detaching presentation, unless a still owns the session.
    // Activation callbacks acquire mu_, so reconcile outside that lock.
    if (!surfaceObj) cameraControls_.setSurfaceReady(false);
    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!surfaceObj) {
            videoSession_.stop();
            videoSession_.releaseProcessing();
            swapchainRenderer_.setVideoFrameSources({});
            // Backgrounding may end the process without a device teardown.
            rawrcam::vulkan::dispatch::savePipelineCache(vulkanContext_.device());
        }
        ready = setPresentationSurface(env, surfaceObj, displayRotationDegrees);
    }
    if (surfaceObj) cameraControls_.setSurfaceReady(ready);
    return ready;
}

bool SessionEngine::setVideoSurface(JNIEnv* env, jobject surfaceObj, uint32_t width, uint32_t height,
                                    uint32_t bitDepth, uint32_t fps) {
    // Reuse a prewarm that is still building instead of building a second copy.
    if (surfaceObj) waitForVideoPrewarmIdle();
    // Stabiliser look-ahead: the last frames of the clip are still in the ring. Let them reach the encoder before
    // it stops (outside mu_: the frame thread keeps submitting meanwhile).
    if (!surfaceObj) realtime_.coordinator().drainLookahead();
    std::lock_guard<std::mutex> lock(mu_);
    const auto restoreFilm = [this] { look_.suppressForVideo(false); };
    try {
        if (!surfaceObj) {
            videoSession_.stop();
            swapchainRenderer_.setVideoFrameSources({});
            restoreFilm();
            // Re-check the cached processing against the current settings.
            markVideoPrewarmDirty();
            return true;
        }
        if (!vulkanContext_.device()) return false;
        look_.suppressForVideo(true);
        realtime_.coordinator().resetVideoCounters();
        videoIngressDrops_.store(0, std::memory_order_relaxed);
        lensSwitchDrops_ = 0;
        lensSwitches_ = 0;
        lensSwitchDropBase_.reset();
        realtime_.timing().resetVideoTiming();
        const auto renderLut = look_.videoRenderLut();
        if (!videoSession_.start(env, surfaceObj, width, height, realtime_.rawWidth(), realtime_.rawHeight(), bitDepth,
                                 renderLut ? &*renderLut : nullptr)) {
            restoreFilm();
            return false;
        }
        // Rawr 17U fork: film in video - with FILM on, the recording runs the frame through its own Spektrafilm
        // engine (built here, ~1 s; the recording keeps the tonemap if it fails), with the effects this recording's
        // size and frame rate can afford (VideoFilmScale.h). Above 30 fps: no film.
        if (look_.requestedFilmEnabled() && !rawrcam::video::videoFilmAllowed(fps))
            appendDiagnostic("VIDEO_FILM_OFF fps=" + std::to_string(fps));
        if (look_.requestedFilmEnabled() && rawrcam::video::videoFilmAllowed(fps)) {
            const auto extent = videoSession_.extent();
            const auto filmT0 = std::chrono::steady_clock::now();
            try {
                // The engine runs at about 1536x864 (VideoFilmScale brings the film back up to the video's size).
                const auto look = rawrcam::video::videoFilmLook(look_.filmLook());
                const auto filmSize = rawrcam::video::videoFilmExtent(extent.width, extent.height, look);
                bool cached = false;
                videoSession_.setFilm(takeVideoFilm(look, filmSize.width, filmSize.height, cached), look, fps);
                appendDiagnostic("VIDEO_FILM_CREATED out=" + std::to_string(extent.width) + "x" +
                                 std::to_string(extent.height) + " film=" + std::to_string(filmSize.width) + "x" +
                                 std::to_string(filmSize.height) + " fps=" + std::to_string(fps) +
                                 " grain=" + std::to_string(look.grainEnabled ? 1 : 0) +
                                 " dir=" + std::to_string(look.dirCouplersAmount) +
                                 " diffusion=" + std::to_string(look.cameraDiffusionEnabled ? 1 : 0) +
                                 " cached=" + std::to_string(cached ? 1 : 0) + " ms=" +
                                 std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - filmT0)
                                                    .count()));
            } catch (const std::exception& error) {
                appendDiagnostic(std::string("VIDEO_FILM_CREATE_FAIL ") + error.what());
            }
        }
        std::array<VkImageView, rawrcam::imaging::kRealtimeFramesInFlight> monitorViews{};
        for (uint32_t i = 0; i < monitorViews.size(); ++i) monitorViews[i] = videoSession_.monitorView(i);
        swapchainRenderer_.setVideoFrameSources(monitorViews);
        return true;
    } catch (const std::exception& error) {
        videoSession_.stop();
        swapchainRenderer_.setVideoFrameSources({});
        restoreFilm();
        LOGE("VIDEO_SURFACE_FAIL %s", error.what());
        appendDiagnostic(std::string("VIDEO_SURFACE_FAIL ") + error.what());
        return false;
    }
}

void SessionEngine::setVideoPreviewCropOut(uint32_t width, uint32_t height, uint32_t aspectNum, uint32_t aspectDen,
                                           bool halve) {
    std::lock_guard<std::mutex> lock(mu_);
    videoCropHalve_ = halve;
    videoCropBaseWidth_ = width;
    videoCropBaseHeight_ = height;
    videoAspectNum_ = aspectNum;
    videoAspectDen_ = aspectDen;
    applyVideoCropLocked();
}

rawrcam::video::VideoKeptArea SessionEngine::videoKeptAreaLocked(
    const rawrcam::metadata::CameraContextMetadata& m) const {
    // Above 30 fps the sensor mode can pad more edges (image.cropEdgesHighFps); one rule, video/ContextKeptArea.h.
    return rawrcam::video::contextKeptArea(realtime_.rawWidth(), realtime_.rawHeight(), m, videoHighFps_);
}

void SessionEngine::setVideoHighFps(bool high) {
    std::lock_guard<std::mutex> lock(mu_);
    if (videoHighFps_ == high) return;
    videoHighFps_ = high;
    realtime_.coordinator().setVideoHighFps(high);
    videoSession_.setStagesHighFps(high);  // audit 12: the other lenses' stages take this fps's image area
    if (!lastCameraContext_) return;
    const auto kept = videoKeptAreaLocked(*lastCameraContext_);
    LOGI("VIDEO_KEPT_AREA highFps=%d kept=%u,%u %ux%u", high ? 1 : 0, kept.x, kept.y, kept.width, kept.height);
    videoSession_.setKeptArea(kept);
    (void)frameFromActiveShiftLocked();  // a kept tap outlives the fps change: the metering bias reads the cache
    applyVideoCropLocked();
}

void SessionEngine::setVideoStabCrop(uint32_t sixtyFourths) {
    std::lock_guard<std::mutex> lock(mu_);
    if (sixtyFourths >= 64u) sixtyFourths = 0;
    if (videoStabCrop_ == sixtyFourths) return;
    videoStabCrop_ = sixtyFourths;
    LOGI("VIDEO_STAB_CROP %u/64", sixtyFourths);
    videoSession_.setStabCrop(sixtyFourths);
    applyVideoCropLocked();
}

void SessionEngine::setVideoRawFrame(bool raw) {
    std::lock_guard<std::mutex> lock(mu_);
    if (videoRawFrame_ == raw) return;
    videoRawFrame_ = raw;
    LOGI("VIDEO_RAW_FRAME %d", raw ? 1 : 0);
    applyVideoCropLocked();
}

void SessionEngine::videoFrameLocked(uint32_t& width, uint32_t& height) const {
    // Rawr 17U fork: the RAW codec records Open Gate whatever the resolution and aspect chosen (above 30 fps the
    // same centred crop to the 30 fps aspect, Kotlin's RawVideoArea): the viewfinder shows that area.
    if (videoRawFrame_) width = height = 0;
    if (width == 0 || height == 0) {
        // Open Gate: the image area, padded raw edges left out (as VideoSession resolves it).
        const uint32_t rawW = realtime_.rawWidth(), rawH = realtime_.rawHeight();
        const auto kept = lastCameraContext_ ? videoKeptAreaLocked(*lastCameraContext_) : rawrcam::video::VideoKeptArea{};
        width = (kept.valid() ? kept.width : rawW) & ~1u;
        height = (kept.valid() ? kept.height : rawH) & ~1u;
        if (videoHighFps_ && (videoRawFrame_ || videoAspectNum_ == 0 || videoAspectDen_ == 0) && lastCameraContext_) {
            // Above 30 fps keep the 30 fps Open Gate aspect (centred crop), as
            // Kotlin's VideoResolutionMode.openGateSize does for the recording.
            const auto& m = *lastCameraContext_;
            const auto normal = rawrcam::video::videoKeptArea(rawW, rawH, m.cropLeft, m.cropTop, m.cropRight,
                                                              m.cropBottom);
            const uint32_t nw = normal.valid() ? normal.width : rawW, nh = normal.valid() ? normal.height : rawH;
            rawrcam::video::videoAspectFit(width, height, nw, nh);
        }
        // Rawr 17U fork: with the gyro stabilisation, a centred crop that leaves it room (Kotlin's VideoStabCrop).
        if (!videoRawFrame_) rawrcam::video::videoStabCrop(width, height, videoStabCrop_);
    }
    if (videoRawFrame_) return;
    rawrcam::video::videoAspectFit(width, height, videoAspectNum_, videoAspectDen_);
    // Same as Kotlin's VideoCropRequest.resolve: halved, each side a multiple of 16.
    if (videoCropHalve_) {
        width = (width / 2u) & ~15u;
        height = (height / 2u) & ~15u;
    }
}

void SessionEngine::applyVideoCropLocked() {
    uint32_t width = videoCropBaseWidth_, height = videoCropBaseHeight_;
    const bool aspect = videoAspectNum_ != 0 && videoAspectDen_ != 0;
    if (!videoRawFrame_ && ((width != 0 && height != 0) || aspect)) {
        videoFrameLocked(width, height);
    } else {
        // Open Gate: crop the viewfinder to the image area when padded edges
        // are dropped (60 fps modes pad the bottom rows); full frame otherwise.
        videoFrameLocked(width, height);
        const uint32_t rawW = realtime_.rawWidth() & ~1u, rawH = realtime_.rawHeight() & ~1u;
        if (width >= rawW && height >= rawH) width = height = 0;
    }
    videoCropOutWidth_ = width;
    videoCropOutHeight_ = height;
    realtime_.coordinator().setVideoPreviewCropOut(width, height);
    swapchainRenderer_.resetLogging();
}

rawrcam::geometry::NormalizedPoint SessionEngine::frameFromActiveShiftLocked() const {
    rawrcam::geometry::NormalizedPoint shift{0.0f, 0.0f};
    const auto none = [&] {
        frameShiftX_.store(0.0f, std::memory_order_relaxed);
        frameShiftY_.store(0.0f, std::memory_order_relaxed);
        return shift;
    };
    if (!lastCameraContext_ || !realtime_.configured()) return none();
    const uint32_t rawW = realtime_.rawWidth();
    const uint32_t rawH = realtime_.rawHeight();
    if (rawW < 2 || rawH < 2) return none();
    const auto kept = videoKeptAreaLocked(*lastCameraContext_);
    if (!kept.valid()) return none();
    // The image area holds the sensor's centre (a higher frame rate reads fewer rows, from the middle): its offset
    // from where a centred area of that size would sit. Symmetric edges give none.
    shift.x = (float(kept.x) - 0.5f * float(rawW - kept.width)) / float(rawW);
    shift.y = (float(kept.y) - 0.5f * float(rawH - kept.height)) / float(rawH);
    frameShiftX_.store(shift.x, std::memory_order_relaxed);
    frameShiftY_.store(shift.y, std::memory_order_relaxed);
    return shift;
}

rawrcam::geometry::SourceCropRect SessionEngine::previewVideoCropRectLocked() const {
    rawrcam::geometry::SourceCropRect crop{};
    if (videoCropOutWidth_ == 0 || videoCropOutHeight_ == 0 || !realtime_.configured()) {
        return crop;
    }
    const uint32_t rawW = realtime_.rawWidth();
    const uint32_t rawH = realtime_.rawHeight();
    const uint32_t previewW = realtime_.previewWidth();
    const uint32_t previewH = realtime_.previewHeight();
    if (rawW < 2 || rawH < 2 || previewW == 0 || previewH == 0) return crop;
    const auto kept = lastCameraContext_ ? videoKeptAreaLocked(*lastCameraContext_) : rawrcam::video::VideoKeptArea{};
    auto full = rawrcam::video::videoSourceRect(rawW, rawH, videoCropOutWidth_, videoCropOutHeight_, kept,
                                                rawrcam::video::videoResampleEnabled());
    if (full.width == 0) return crop;
    auto scaled = rawrcam::video::scaleVideoSourceRect(full, rawW, rawH, previewW, previewH);
    if (scaled.width == 0) return crop;
    const uint32_t mirror = lastCameraContext_ ? lastCameraContext_->profileMirror : 0u;
    // Rawr 17U fork: the gyro stabilisation zooms the video viewfinder and the recording into the window's centre
    // (stabZoom, 1.20x Standard; RawDevelopRecorder idleStabilizerWarp, solveStabilizerWarp): face boxes and
    // tap-to-focus map through that zoom too (they sat off-centre and too small). The per-frame shake correction
    // (a few pixels) is left out.
    const auto& engine = rawrcam::geometry::stabilizerEngine();
    // Not where the viewfinder is shown unstabilised: lens undistort (RawDevelopRecorder) or a mirrored lens.
    const bool undistorted = realtime_.coordinator().distortionCorrectionEnabled() && lastCameraContext_ &&
                             lastCameraContext_->profileDistortion;
    // Only where the recording zooms (geometry::stabilizerReachHint): the warp, 1080p's 2x pass included; not known,
    // as before (not the 2x reduction).
    const int reach = rawrcam::geometry::stabilizerReachHint().load(std::memory_order_relaxed);
    const bool zooms = reach == 2 || (reach < 0 && !full.reduceCfa);
    // The zoom the viewfinder was last shown with (Level horizon's included, up to 1.25x); before any stabilised
    // frame was shown, the mode's zoom where the take zooms.
    const float shownScale = rawrcam::geometry::stabilizerViewfinderScale().load(std::memory_order_relaxed);
    const float zoomIn = shownScale > 0.0f ? 1.0f / std::max(shownScale, 0.5f)
                                           : (zooms ? rawrcam::geometry::stabilizerZoomInUse(engine.stabZoom()) : 1.0f);
    if (engine.enabled() && mirror == 0u && !undistorted && !full.resample && zoomIn > 1.0f) {
        const float z = std::min(zoomIn, 1.25f);
        const uint32_t w = uint32_t(float(scaled.width) / z) & ~1u;
        const uint32_t h = uint32_t(float(scaled.height) / z) & ~1u;
        if (w >= 2 && h >= 2) {
            scaled.x += (scaled.width - w) / 2u;
            scaled.y += (scaled.height - h) / 2u;
            scaled.width = w;
            scaled.height = h;
        }
    }
    // The window the preview presents: mirrored with the lens, as RawDevelopRecorder passes it.
    scaled = rawrcam::video::mirrorVideoSourceRect(scaled, previewW, previewH,
                                                   (mirror & rawrcam::geometry::kLensMirrorHorizontal) != 0u,
                                                   (mirror & rawrcam::geometry::kLensMirrorVertical) != 0u);
    crop = {scaled.x, scaled.y, scaled.width, scaled.height, true};
    return crop;
}

bool SessionEngine::videoLensFits(const std::string& lensId) {
    VkExtent2D extent{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!videoSession_.ready()) return true;
        extent = videoSession_.extent();
    }
    // Outside mu_: the controller must never nest under it.
    const auto size = cameraControls_.lensRawSize(lensId);
    return !size || (size->first >= extent.width && size->second >= extent.height) ||
           rawrcam::video::videoRawUnderfits(size->first, size->second, extent.width, extent.height);
}

void SessionEngine::noteLensSwitch(const std::string& lensId) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!videoSession_.ready() || (lastCameraContext_ && lastCameraContext_->lensId == lensId)) return;
    // From here the old lens's last frames in flight are dropped while its session closes.
    settleLensSwitchDropsLocked();
    if (!lensSwitchDropBase_) lensSwitchDropBase_ = videoDropTotalLocked();
    lensSwitchUntilMs_ = steadyMillis() + 3000;
    ++lensSwitches_;
}

uint64_t SessionEngine::videoDropTotalLocked() {
    const auto& reasons = realtime_.coordinator().videoDropReasons();
    // Every camera frame that never reached the encoder, whatever the stage.
    return videoIngressDrops_.load(std::memory_order_relaxed) + reasons.noSlot + reasons.encoderBusy +
           reasons.presentFail + reasons.pairer + reasons.stale + reasons.submitFail + reasons.geometry;
}

void SessionEngine::settleLensSwitchDropsLocked() {
    if (!lensSwitchDropBase_ || steadyMillis() < lensSwitchUntilMs_) return;
    const uint64_t total = videoDropTotalLocked();
    if (total > *lensSwitchDropBase_) lensSwitchDrops_ += total - *lensSwitchDropBase_;
    lensSwitchDropBase_.reset();
}
std::string SessionEngine::nightProbe() const { return pipelineCallbacks_.nightProbe(); }


std::string SessionEngine::videoStats() {
    std::lock_guard<std::mutex> lock(mu_);
    const auto timing = realtime_.timing().snapshot();
    const auto& processing = videoSession_.activeProcessingConfig();
    const auto& reasons = realtime_.coordinator().videoDropReasons();
    const auto yuv = videoSession_.encoderYuvStats();
    const uint64_t ingressDrops = videoIngressDrops_.load(std::memory_order_relaxed);
    // Rawr 17U fork: frames lost in a lens switch's pause are reported apart (lensSwitchDrops), not as drops.
    settleLensSwitchDropsLocked();
    const uint64_t total = videoDropTotalLocked();
    const uint64_t pending = lensSwitchDropBase_ && total > *lensSwitchDropBase_ ? total - *lensSwitchDropBase_ : 0;
    const uint64_t dropped = total - std::min(total, lensSwitchDrops_ + pending);
    return std::string("{\"submitted\":") + std::to_string(realtime_.coordinator().videoSubmitted()) +
           ",\"dropped\":" + std::to_string(dropped) +
           ",\"lensSwitches\":" + std::to_string(lensSwitches_) +
           ",\"lensSwitchDrops\":" + std::to_string(lensSwitchDrops_ + pending) +
           ",\"ptsSource\":\"" + (videoSession_.stampsPresentTime() ? "sensor" : "queue") + "\"" +
           ",\"previewDropped\":" + std::to_string(timing.dropped) +
           ",\"previewSkippedDuringVideo\":" + std::to_string(realtime_.coordinator().previewSkippedDuringVideo()) +
           ",\"gpuMs\":" + std::to_string(timing.avgTotalGpuMs) +
           // Rawr 17U fork: "fast" or why the frame took the full path (highlight, denoise, fcc_defringe, dcp, ...).
           ",\"videoPath\":\"" + std::string(rawrcam::video::videoPathState().load(std::memory_order_relaxed)) + "\"" +
           ",\"videoProcessMs\":" + std::to_string(timing.avgVideoProcessMs) +
           ",\"videoDemosaicMs\":" + std::to_string(timing.avgVideoDemosaicMs) +
           ",\"videoPostMs\":" + std::to_string(timing.avgVideoPostMs) +
           ",\"videoRenderMs\":" + std::to_string(timing.avgVideoRenderMs) +
           ",\"rawMs\":" + std::to_string(timing.avgRawMs) + ",\"tonemapMs\":" + std::to_string(timing.avgTonemapMs) +
           ",\"highlightMethod\":" + std::to_string(processing.highlightMethod) +
           ",\"fccSteps\":" + std::to_string(processing.fccSteps) +
           ",\"defringeStrength\":" + std::to_string(processing.defringeStrength) +
           ",\"waveletDenoiseStrength\":" + std::to_string(processing.waveletDenoiseStrength) +
           ",\"processingRestartRequired\":" + (videoSession_.processingRestartRequired() ? "true" : "false") +
           ",\"encoderSurfaceFormat\":\"" + videoSession_.outputFormatName() + "\"" +
           ",\"rawStage\":\"" + videoSession_.rawStageMethod() + "\"" + ",\"encoderSurfaceOffered\":\"" +
           videoSession_.offeredFormats() + "\"" +
           ",\"encoderImages\":" + std::to_string(videoSession_.encoderImageCount()) +
           ",\"encoderNoReady\":" + std::to_string(yuv.noReady) +
           ",\"encoderNoImage\":" + std::to_string(yuv.noImage) +
           ",\"encoderNoBuffer\":" + std::to_string(yuv.noBuffer) +
           ",\"encoderAcquires\":" + std::to_string(yuv.acquires) +
           ",\"encoderDequeues\":" + std::to_string(yuv.dequeues) +
           ",\"encoderQueued\":" + std::to_string(yuv.queued) +
           ",\"encoderDequeueMs\":" + std::to_string(yuv.dequeueMs) +
           ",\"encoderDequeueMaxMs\":" + std::to_string(yuv.dequeueMaxMs) +
           ",\"encoderFenceMs\":" + std::to_string(yuv.fenceMs) +
           ",\"encoderFenceMaxMs\":" + std::to_string(yuv.fenceMaxMs) +
           ",\"dropReasons\":{\"ingress\":" + std::to_string(ingressDrops) +
           ",\"noSlot\":" + std::to_string(reasons.noSlot) + ",\"encoderBusy\":" + std::to_string(reasons.encoderBusy) +
           ",\"presentFail\":" + std::to_string(reasons.presentFail) + ",\"pairer\":" + std::to_string(reasons.pairer) +
           ",\"stale\":" + std::to_string(reasons.stale) + ",\"submitFail\":" + std::to_string(reasons.submitFail) +
           ",\"geometry\":" + std::to_string(reasons.geometry) + "}" +
           ",\"stageMs\":" + videoSession_.stageTimingJson() + ",\"startMs\":" + videoSession_.startTimingJson() +
           ",\"prewarm\":\"" + jsonEscape(videoSession_.prewarmStatus()) + "\"" + ",\"submitFailure\":\"" +
           jsonEscape(realtime_.coordinator().lastVideoSubmitFailure()) + "\"" +
           ",\"active\":" + (videoSession_.ready() ? "true" : "false") + "}";
}

void SessionEngine::setVideoImageSettings(const rawrcam::video::VideoProcessingConfig& config) {
    std::lock_guard<std::mutex> lock(mu_);
    videoSession_.setProcessingConfig(config);
    // The same user settings select and tune preview highlight rendering, so
    // the viewfinder shows the method stills and video will use.
    realtime_.coordinator().setHighlightMethod(config.highlightMethod, config.highlightThreshold,
                                               config.highlightCompression);
}

void SessionEngine::setScopeDeviceRotationDegrees(int rotation) {
    std::lock_guard<std::mutex> lock(mu_);
    realtime_.setScopeDeviceRotationDegrees(rotation);
}

bool SessionEngine::submitMetadata(const metadata::FrameMetadataSnapshot& metadata) {
    cameraControls_.noteFrameResult();
    if (metadata.optimizedStillRequestId && metadata.cameraContext) {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        const auto tag = *metadata.optimizedStillRequestId;
        if (fullSize_.context && metadata.cameraContext->cameraContextGeneration == fullSize_.generation &&
            (fullSize_.requestIds.count(tag) || fullSize_.burstTags.count(tag))) {
            fullSize_.results.insert_or_assign(metadata.timestampNs, metadata);
            return true;
        }
    }
    return ingressQueue_.enqueue(metadata);
}
void SessionEngine::enqueueRawFrame(imaging::AcquiredRawFrame frame) { ingressQueue_.enqueue(std::move(frame)); }
// Rawr 17U fork, mikebilly (Dec 15): a held reader's frames (the next lens warming up, or the lens left behind) go
// straight back to the camera; the viewfinder's go on as before.
void SessionEngine::onRawIngressFrame(int slot, imaging::AcquiredRawFrame frame) {
    if (frameIngressSlot_.load(std::memory_order_acquire) != slot) {
        // RAW-less parking: the controller watches a parked lens's RAW come back here before it swaps the lens in.
        if (heldFrameGeneration_[slot].load(std::memory_order_relaxed) != frame.generation) {
            heldFrameCount_[slot].store(0, std::memory_order_relaxed);
            heldFrameGeneration_[slot].store(frame.generation, std::memory_order_release);
        }
        heldFrameCount_[slot].fetch_add(1, std::memory_order_release);
        if (frame.acquireFenceFd >= 0) close(frame.acquireFenceFd);
        if (frame.image) AImage_delete(frame.image);
        return;
    }
    enqueueRawFrame(std::move(frame));
}
// The next lens's reader, beside the viewfinder's: the same usage (it works on this phone), the size of that lens.
// Not while another switch is still settling. While recording too (Dec 15): the swap's configurePreview rebuilds the
// recording's RAW stage for the new lens (videoSession_.switchLens), as the usual switch's does.
ANativeWindow* SessionEngine::createStandbyRawWindowLocked(uint64_t generation, uint32_t width, uint32_t height,
                                                           rawrcam::geometry::RawPixelFormat format) {
    const uint64_t usage = rawFrameIngress().requestedUsage();
    int slot = -1;
    for (int i = 0; i < kRawSlots && slot < 0; ++i)
        if (i != activeIngressSlot_ && !otherSlotGeneration_[i]) slot = i;
    const char* refused = generation == 0                    ? "generation"
                          : slot < 0                         ? "slots_full"
                          : cameraReaderGeneration_ == 0     ? "no_reader"
                          : usage == 0                       ? "no_usage"
                          : profileReaderUsage_.has_value()  ? "profile_usage"
                                                             : nullptr;
    if (refused) {
        LOGI("RAW_READER_STANDBY_REFUSED generation=%llu reason=%s", static_cast<unsigned long long>(generation), refused);
        return nullptr;
    }
    const std::size_t maxImages =
        imaging::realtimeRawReaderMaxImages(0, std::uint64_t(width) * height * 2u);
    try {
        ANativeWindow* window =
            rawIngressSlots_[slot].create(generation, width, height, format, usage, uint32_t(maxImages));
        otherSlotGeneration_[slot] = generation;
        otherSlotShown_[slot] = false;
        slotIngressImages_[slot] = imaging::ingressImageCapacity(maxImages);
        LOGI("RAW_READER_STANDBY_CREATED generation=%llu %ux%u usage=0x%llx slot=%d",
             static_cast<unsigned long long>(generation), width, height, static_cast<unsigned long long>(usage), slot);
        return window;
    } catch (const std::exception& e) {
        LOGE("RAW_READER_STANDBY_FAILED generation=%llu reason=%s", static_cast<unsigned long long>(generation), e.what());
        return nullptr;
    }
}
// A lens beside the viewfinder's goes: one the viewfinder showed may still be read by the GPU, idled first.
void SessionEngine::freeOtherSlotLocked(int slot) {
    if (otherSlotShown_[slot] && vulkanContext_.device()) vulkanContext_.waitIdle();
    rawIngressSlots_[slot].destroy();
    otherSlotGeneration_[slot] = 0;
    otherSlotShown_[slot] = false;
}
void SessionEngine::stopIngress() { ingressQueue_.stop(); }
void SessionEngine::tickRawReaderUsage() {
    const auto failed = failedCameraGeneration_.exchange(0);
    if (failed) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (failed != cameraReaderGeneration_) return;
            capture_.single().failAcquisition(0, "camera_device_failed");
        }
        cameraControls_.requestSessionRestart();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!rawReaderUsage_.advance(steadyMillis())) return;
        std::ostringstream out;
        out << "RAW_READER_USAGE_DEMOTED to=cpu_read_only noRawFrameWithinMs="
            << imaging::RawReaderUsageLadder::kFirstFrameDeadlineMs << " requestedUsage=0x" << std::hex
            << rawFrameIngress().requestedUsage();
        const std::string line = out.str();
        LOGE("%s", line.c_str());
        appendDiagnostic(line);
    }
    // Outside mu_: the restart reconfigures through callbacks that take it.
    cameraControls_.requestSessionRestart();
}
void SessionEngine::consumeIngress(imaging::FrameIngressQueue::Event event, imaging::FrameIngressQueue::Drops drops) {
    const bool raw = std::holds_alternative<imaging::RawFrameLease>(event.payload);
    if (!std::holds_alternative<std::monostate>(event.payload)) {
        const auto delay =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - event.enqueuedAt)
                .count();
        if (delay > 50 && (++ingressSlowReports_ % 120u) == 1u)
            LOGI("INGRESS_QUEUE_SLOW delayMs=%lld kind=%s", static_cast<long long>(delay), raw ? "raw" : "metadata");
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (raw && lastCameraContext_ &&
            (lastCameraContext_->cfaBlock > 1u || lastCameraContext_->photoCfaBlock > 1u)) {
            try { vulkanContext_.prepareRemosaic(); }
            catch (const std::exception& e) { LOGE("REMOSAIC_PREWARM_START_FAILED %s", e.what()); }
        }
        if (raw) rawReaderUsage_.rawArrived(std::get<imaging::RawFrameLease>(event.payload).get().generation);
        drainFullSizeStills();
        if (drops.images) realtime_.timing().recordDropped(drops.images);
        if (drops.images && videoSession_.ready() && realtime_.coordinator().videoSubmitted() > 0)
            videoIngressDrops_.fetch_add(drops.images, std::memory_order_relaxed);
        if (drops.images || drops.metadata)
            LOGI("INGRESS_QUEUE_PRESSURE rawDropped=%llu metadataDropped=%llu",
                 static_cast<unsigned long long>(drops.images), static_cast<unsigned long long>(drops.metadata));
        // Paused presentation still receives metadata. Retire completed image
        // leases on those events rather than depending on an idle ingress poll.
        realtime_.coordinator().releaseCompletedSlots(false);
        if (realtime_.coordinator().takeBridgeRequest()) realtime_.ensureMultiframeBridge(/*frameNeedsIt=*/true);
        if (raw)
            realtime_.coordinator().onRawFrame(std::move(std::get<imaging::RawFrameLease>(event.payload)));
        else if (const auto* metadata = std::get_if<metadata::FrameMetadataSnapshot>(&event.payload))
            (void)realtime_.coordinator().submitMetadata(*metadata);
        else {
            capture_.single().advance();
        }
    }
    // Outside mu_: the controller takes its own lock and must never nest under it. A session has
    // started when an image and its metadata paired, not when a buffer merely arrived.
    if (const uint64_t paired = realtime_.coordinator().takePairedGeneration()) cameraControls_.framePaired(paired);
}

void SessionEngine::shutdown() {
    dropVideoFilm();
    videoSession_.stopPrewarm();
    look_.stop();
    cameraControls_.shutdown();
    stopIngress();
    std::lock_guard<std::mutex> lock(mu_);
    videoSession_.stop();
    videoSession_.releaseProcessing();
    {
        capture_.single().shutdown();
        if (vulkanContext_.device()) vulkanContext_.waitIdle();
        captureFrameIngress_.destroy();
        captureReaderGeneration_ = 0;
        destroyRawInputInternal();
        realtime_.shutdown();
        swapchainRenderer_.destroySwapchain();
        presentationSurface_.reset();
        vulkanContext_.shutdown();
    }
}

void SessionEngine::requestVideoPrewarm(uint32_t width, uint32_t height, uint32_t bitDepth) {
    {
        // The recording will use the aspect-cropped frame: prewarm exactly that.
        std::lock_guard<std::mutex> lock(mu_);
        // Kotlin sends the base size; the crop request (set just before) knows the turned aspect and
        // halving, which VideoSession applies when the prewarm runs (after any lens change).
        const bool aspect = videoAspectNum_ != 0 && videoAspectDen_ != 0;
        videoSession_.setAspect(aspect ? videoAspectNum_ : 0u, aspect ? videoAspectDen_ : 0u,
                                aspect && videoCropHalve_);
        if (aspect) {
            width = videoCropBaseWidth_;
            height = videoCropBaseHeight_;
        }
    }
    videoSession_.requestVideoPrewarm(width, height, bitDepth);
    prewarmVideoFilm(width, height);
}
void SessionEngine::releaseVideoProcessing() {
    dropVideoFilm();
    videoSession_.releaseVideoProcessing();
}

// Rawr 17U fork: film in video - the engine takes 1-3 s to build; built ahead it is ready when the recording starts.
void SessionEngine::prewarmVideoFilm(uint32_t width, uint32_t height) {
    spektrafilm_native::FilmLook look{};
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!width || !height || !vulkanContext_.device() || !look_.requestedFilmEnabled()) return;
        look = rawrcam::video::videoFilmLook(look_.filmLook());
    }
    const auto size = rawrcam::video::videoFilmExtent(width, height, look);
    {
        std::lock_guard<std::mutex> lock(videoFilmMu_);
        if (videoFilmCache_ && pipeline::PreviewLookController::filmBakeMatches(videoFilmCacheLook_, look) &&
            videoFilmCacheW_ >= size.width && videoFilmCacheH_ >= size.height)
            return;
    }
    if (videoFilmThread_.joinable()) videoFilmThread_.join();
    videoFilmThread_ = std::thread([this, look, size] {
        try {
            auto engine = look_.createVideoFilm(look, size.width, size.height);
            std::lock_guard<std::mutex> lock(videoFilmMu_);
            videoFilmCache_ = std::move(engine);
            videoFilmCacheLook_ = look;
            videoFilmCacheW_ = size.width;
            videoFilmCacheH_ = size.height;
        } catch (const std::exception& error) {
            LOGE("VIDEO_FILM_PREWARM_FAIL %s", error.what());
        }
    });
}

std::shared_ptr<spektrafilm_native::SpektraFilm> SessionEngine::takeVideoFilm(
    const spektrafilm_native::FilmLook& look, uint32_t width, uint32_t height, bool& cached) {
    if (videoFilmThread_.joinable()) videoFilmThread_.join();
    {
        std::lock_guard<std::mutex> lock(videoFilmMu_);
        if (videoFilmCache_ && pipeline::PreviewLookController::filmBakeMatches(videoFilmCacheLook_, look) &&
            videoFilmCacheW_ >= width && videoFilmCacheH_ >= height) {
            cached = true;
            return videoFilmCache_;
        }
    }
    cached = false;
    auto engine = look_.createVideoFilm(look, width, height);
    std::lock_guard<std::mutex> lock(videoFilmMu_);
    videoFilmCache_ = engine;
    videoFilmCacheLook_ = look;
    videoFilmCacheW_ = width;
    videoFilmCacheH_ = height;
    return engine;
}

void SessionEngine::dropVideoFilm() {
    if (videoFilmThread_.joinable()) videoFilmThread_.join();
    std::lock_guard<std::mutex> lock(videoFilmMu_);
    videoFilmCache_.reset();
    videoFilmCacheW_ = videoFilmCacheH_ = 0;
}
void SessionEngine::markVideoPrewarmDirty() { videoSession_.markVideoPrewarmDirty(); }
void SessionEngine::waitForVideoPrewarmIdle() { videoSession_.waitForVideoPrewarmIdle(); }
}  // namespace rawrcam::session

namespace rawrcam::session {
void SessionEngine::onFullSizeFrame(imaging::AcquiredRawFrame frame) {
#ifndef NDEBUG
    const int64_t arrivalNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto previousArrival = fullSizeArrivalNs_.exchange(arrivalNs, std::memory_order_relaxed);
    const auto previousSensor = fullSizeSensorNs_.exchange(frame.timestampNs, std::memory_order_relaxed);
    CAPTURE_DEBUG_LOG("FULLRES_ARRIVAL generation=%llu sensorTimestampNs=%llu monoMs=%.3f arrivalDeltaMs=%.3f sensorDeltaMs=%.3f",
         static_cast<unsigned long long>(frame.generation), static_cast<unsigned long long>(frame.timestampNs),
         double(arrivalNs) / 1e6, previousArrival ? double(arrivalNs - previousArrival) / 1e6 : -1.0,
         previousSensor && frame.timestampNs >= previousSensor ? double(frame.timestampNs - previousSensor) / 1e6 : -1.0);
#endif
    imaging::RawFrameLease lease(frame);
    const auto n = fullSizeFrames_.fetch_add(1, std::memory_order_relaxed) + 1;
    appendDiagnostic("FULL_SIZE_FRAME n=" + std::to_string(n) + " timestampNs=" + std::to_string(frame.timestampNs) +
                     " generation=" + std::to_string(frame.generation));
    {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        if (frame.generation != fullSize_.generation || fullSize_.failed) return;
        fullSize_.frames.push_back(std::move(lease));
        // The reader holds few images: never keep more than it can lend. Rawr 17U fork: as many as this reader
        // lends - with a lens's 8 photo buffers a 6 cap dropped frames the burst waited on, and it hung (Dec 12).
        while (fullSize_.frames.size() > fullSize_.readerImages) fullSize_.frames.pop_front();
    }
    fullSize_.arrived.notify_all();
}
void SessionEngine::drainFullSizeStills() {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    if (!fullSize_.context) return;
    if (fullSize_.failed) {
        capture_.single().failAcquisition(0, "camera_device_failed");
        fullSize_.requestIds.clear();
        fullSize_.frames.clear();
        fullSize_.results.clear();
        return;
    }
    for (const auto tag : fullSize_.failures) {
        if (fullSize_.requestIds.erase(tag)) capture_.single().failAcquisition(tag, "camera_capture_failed");
    }
    for (auto it = fullSize_.results.begin(); it != fullSize_.results.end();) {
        auto full = it->second;
        const auto tag = full.optimizedStillRequestId.value_or(0);
        if (fullSize_.failures.count(tag)) {
            it = fullSize_.results.erase(it);
            continue;
        }
        full.cameraContext = fullSize_.context;
        const auto color = color::deriveFrameColorTransform(full, color::parsePreviewColorMode(colorMode_));
        if (fullSize_.burstTags.count(tag)) {
            fullSize_.burstResults.insert_or_assign(it->first, std::make_pair(std::move(full), color));
            it = fullSize_.results.erase(it);
            fullSize_.arrived.notify_all();
            continue;
        }
        if (!fullSize_.requestIds.count(tag)) {
            it = fullSize_.results.erase(it);
            continue;
        }
        const auto frame = std::find_if(fullSize_.frames.begin(), fullSize_.frames.end(),
                                        [&](const auto& f) { return f.get().timestampNs == it->first; });
        if (frame == fullSize_.frames.end()) {
            ++it;
            continue;
        }
        auto tone = look_.toneParams();
        const float gain = pipelineCallbacks_.postGainFor(full);
        applyAutoKey(tone, liftNoiseFor(full, gain * std::exp2(tone.exposureEV), 1u));
        if (!capture_.single().deferSubmittedFrame(full, color, tone, gain, look_.requestedFilmEnabled(),
                                                   look_.filmLook())) {
            ++it;  // asynchronous shot preparation may not have finished yet
            continue;
        }
        if (capture_.single().beginDeferredSnapshot(frame->image(), frame->ahb(), it->first, frame->fence())) {
            (void)frame->takeImage().release();
            appendDiagnostic("FULL_SIZE_DIRECT_SNAPSHOT tag=" + std::to_string(tag) +
                             " timestampNs=" + std::to_string(it->first));
        } else {
            capture_.single().failAcquisition(tag, "full_size_snapshot_failed");
        }
        fullSize_.frames.erase(frame);
        fullSize_.requestIds.erase(tag);
        it = fullSize_.results.erase(it);
    }
}
rawrcam::metadata::CameraContextMetadataPtr SessionEngine::claimFullSizeStill(
    const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    if (!fullSize_.context || !metadata.optimizedStillRequestId ||
        !fullSize_.requestIds.count(*metadata.optimizedStillRequestId))
        return nullptr;
    fullSize_.requestIds.erase(*metadata.optimizedStillRequestId);
    fullSize_.claimedTimestamps.insert(metadata.timestampNs);
    return fullSize_.context;
}
std::pair<bool, bool> SessionEngine::fullSizeCaptureState() {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    return {fullSize_.context != nullptr, !fullSize_.requestIds.empty() || !fullSize_.burstTags.empty()};
}
bool SessionEngine::fullSizeStillPending() {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    return !fullSize_.requestIds.empty() || !fullSize_.burstTags.empty();
}
bool SessionEngine::fullSizeStillsOnly() {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    return fullSize_.context != nullptr;
}
bool SessionEngine::isFullSizeStillCopy(const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    return fullSize_.context && metadata.optimizedStillRequestId &&
           (fullSize_.requestIds.count(*metadata.optimizedStillRequestId) ||
            fullSize_.burstTags.count(*metadata.optimizedStillRequestId));
}
void SessionEngine::observeFullSizeBurstFrame(const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                                              const rawrcam::color::FrameColorTransform& color) {
    {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        if (!fullSize_.context || !metadata.optimizedStillRequestId ||
            !fullSize_.burstTags.count(*metadata.optimizedStillRequestId))
            return;
        auto full = metadata;
        full.cameraContext = fullSize_.context;
        fullSize_.burstResults.insert_or_assign(metadata.timestampNs, std::make_pair(std::move(full), color));
    }
    fullSize_.arrived.notify_all();
}
uint32_t SessionEngine::prepareFullSizeBurst(uint32_t maxFrames, bool quadMerge) {
    auto* controller = cameraControls_.controller();
    if (!controller) return 0u;
    // Rawr 17U fork: corner-photo lenses take their own burst (session/SessionCornerBurst.cpp).
    bool keepsCorner = false;
    {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        keepsCorner = fullSize_.context && fullSize_.context->photoKeepsCorner;
    }
    if (keepsCorner) return prepareCornerBurst(maxFrames);
    uint32_t count = std::clamp<uint32_t>(maxFrames, 2u, capture::kMaxBurstFrames);
    rawrcam::metadata::CameraContextMetadataPtr context;
    uint64_t tag = 0;
    {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        context = fullSize_.context;
        if (!context) return 0u;
        tag = nextFullSizeBurstTag_++;
        fullSize_.burstTags.insert(tag);
    }
    diagnostics::CaptureStageTimer acquisitionTiming("fullres_acquire", tag);
    CAPTURE_DEBUG_LOG("FULLRES_BURST_BEGIN tag=%llu generation=%llu frames=%u raw=%ux%u cfaBlock=%u",
         static_cast<unsigned long long>(tag), static_cast<unsigned long long>(context->cameraContextGeneration),
         count, context->geometry.rawBufferWidth, context->geometry.rawBufferHeight, context->cfaBlock);
    const auto forget = [&] {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        fullSize_.burstTags.erase(tag);
        for (auto it = fullSize_.burstResults.begin(); it != fullSize_.burstResults.end();)
            it = it->second.first.optimizedStillRequestId == tag ? fullSize_.burstResults.erase(it) : std::next(it);
    };
    struct Cleanup {
        std::function<void()> release;
        ~Cleanup() { release(); }
    } cleanup{[&] {
        forget();
        controller->releaseFullSizeFocus();
    }};
    const uint32_t width = context->geometry.rawBufferWidth, height = context->geometry.rawBufferHeight;
    const size_t bytes = size_t(width) * height * sizeof(uint16_t);
    diagnostics::CaptureStageTimer allocationTiming("fullres_allocate", tag);
    // Rawr 17U fork: a quad "half" lens (1x 50>25 Q) remosaics each frame as the 50MP Q lenses do, then reduces the
    // Bayer result: it runs the reduced path below, with the remosaic before the reducer and no GPU-direct or upload.
    const bool quadHalf = capture::quadHalfRequested(*context);
    const rawrcam::metadata::CameraContextMetadataPtr reducedContext =
        quadHalf ? rawrcam::metadata::CameraContextMetadataPtr(capture::quadHalfBayerContext(*context)) : context;
    const bool reduced = capture::reducedRawRequested(*reducedContext);
    const auto output = reduced ? capture::reducedRawSize(*reducedContext, width, height) : capture::ReducedRawSize{width, height};
    const uint32_t outputWidth = output.width, outputHeight = output.height;
    // Quad merge: the frames stay quad (gain field, disparity where the lens has it, hot pixels;
    // capture::quadOutBlockCfaBuffer) for Rexture's quad mode. Only a full-resolution quad lens; anything else
    // remosaics as before.
    const bool quadOut = quadMerge && !reduced && !quadHalf && context->cfaBlock == 2u && width % 4u == 0 &&
                         height % 4u == 0;

    // The merge reads the quad samples themselves: without the per-position gain field the blocks' gain differences
    // would print as a grid, and the hot pixel tests take their noise model from its fit. So quad merge applies the
    // gain field whatever the lens's "Correct per-position response". The disparity correction still follows the
    // lens's own setting (quadDisparity): it is for one lens per 2x2 block, and elsewhere it flattens the blocks along
    // edges into stair steps the merge keeps. Only this burst's processing sees the forced setting: the frames keep the
    // lens's own context (reducedContext, taken above). A separate pointer: `context` itself is the session identity
    // the frame loop compares against.
    const bool quadDisparity = capture::quadDisparityFor(*context);
    if (quadMerge)
        appendDiagnostic("QUAD_MERGE tag=" + std::to_string(tag) + " on=" + (quadOut ? "1" : "0") +
                         " cfaBlock=" + std::to_string(context->cfaBlock) + " phaseFit=" +
                         (context->photoPhaseFit ? "1" : "0") + " disparity=" + (quadDisparity ? "1" : "0") +
                         " reduced=" + (reduced ? "1" : "0") + " half=" + (quadHalf ? "1" : "0"));
    rawrcam::metadata::CameraContextMetadataPtr quadContext = context;
    if (quadOut && !context->photoPhaseFit) {
        auto corrected = std::make_shared<rawrcam::metadata::CameraContextMetadata>(*context);
        corrected->photoPhaseFit = true;
        quadContext = std::move(corrected);
    }
    // Per kept frame: the relaxed hot pixel test's pixels (steady defects are those listed in enough frames).
    std::vector<std::vector<uint32_t>> quadCandidates;
    auto journal = std::make_shared<capture::persistence::AcquiredRawJournal>(
        filesDir_, size_t(outputWidth) * outputHeight * sizeof(uint16_t), count);
    // Camera frames the GPU reads in place (zero copy) stay leased until their slot is collected. Declared
    // before the reducer, whose destructor waits for outstanding GPU work, so they outlive it.
    std::array<std::optional<imaging::RawFrameLease>, 2> heldLeases;
    Cleanup releaseHeld{[&] {
        bool released = false;
        for (auto& held : heldLeases)
            if (held) {
                held.reset();
                released = true;
            }
        if (released) captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
    }};
    const bool gpuDirect = reduced && !quadHalf && stillGpuDirectEnabled();
    // The capture reader's usage (GPU_DATA_BUFFER unless the profile names another) decides whether the AImage plane
    // queries can lock; the buffers' own usage bits (0x20103) claim CPU read even when the reader has none.
    const bool captureReaderCpuReadable =
        context->photoBufferUsage && (*context->photoBufferUsage & AHARDWAREBUFFER_USAGE_CPU_READ_MASK) != 0;
    std::unique_ptr<capture::ReducedRaw> reducer;
    if (reduced) reducer = std::make_unique<capture::ReducedRaw>(vulkanContext_, *reducedContext, width, height);
    std::vector<uint8_t> reducedPixels;
    size_t reducedSubmitted = 0, reducedCollected = 0;
    const auto collectReduced = [&] {
        const auto slot = reducedCollected % 2;
        reducer->collect(slot, reducedPixels);
        if (heldLeases[slot]) {
            heldLeases[slot].reset();
            captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
        }
        journal->append(reducedPixels);
        ++reducedCollected;
    };
    // Allocated on first use: a reduced burst of RAW10 frames decodes straight into the reducer's upload buffers.
    // The plain path alternates two buffers: frame N is copied and remosaiced while frame N-1 is still being written
    // to the journal. The writes are declared after the buffers, so they are waited for before the buffers go.
    std::array<std::vector<uint8_t>, 2> packedBuffers;
    // Bayer sharpness of each kept frame (multiframe::bayerSharpness) for the base choice, written by the journal
    // write that reads the same buffer; NaN when not measured (reduced bursts, frames past the base window). Sized
    // up front and declared before the writes, which may still fill it until they are waited for.
    std::vector<float> sharpness(count, std::numeric_limits<float>::quiet_NaN());
    // Per-frame costs (ms) for the diagnostics file, where vivo's log muting cannot hide them: journal backpressure,
    // copy, remosaic on the burst thread; sharpness score and journal append on the write task.
    struct FrameCost {
        float journalWait = 0, copy = 0, remosaic = 0, score = 0, append = 0;
    };
    std::vector<FrameCost> costs(count);
    const auto msSince = [](std::chrono::steady_clock::time_point t) {
        return std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t).count();
    };
    std::array<std::future<void>, 2> journalWrites;
    size_t writeSeq = 0;  // journal writes launched; slot = writeSeq & 1
    // A second buffer costs one more frame of RAM: only frames up to 128 MiB (a 50 MP RAW16 is 100 MB) overlap. A
    // 200 MP frame is 400 MB and keeps the one-buffer, write-in-place order.
    const bool overlapWrites = !reduced && bytes <= (size_t(128) << 20);
    const auto waitWrite = [&](size_t slot) {
        if (journalWrites[slot].valid()) journalWrites[slot].get();
    };
    std::unique_ptr<capture::BlockRemosaicGpu> gpuRemosaic;  // created at the first block-CFA frame
    // Journal writes may read gpuRemosaic's zero-copy results: they finish before it goes, on every exit.
    Cleanup finishWrites{[&] {
        for (auto& write : journalWrites)
            if (write.valid()) write.wait();
    }};
    bool zeroCopy = fullResZeroCopyEnabled();  // off for the rest of the burst after a refusal
    // Debug check of one zero-copy frame against the copy path, compared once the burst is in.
    const bool verifyPending = zeroCopy && fullResZeroCopyVerify() && !quadOut;
    struct ZeroCopyVerify {
        uint32_t frame = 0;
        bool copied = false;
        std::vector<uint8_t> raw, result;
        decltype(rawrcam::metadata::FrameMetadataSnapshot{}.blackLevelPhysicalRggb) black{};
        decltype(rawrcam::metadata::FrameMetadataSnapshot{}.effectiveWhiteLevel) white{};
    };
    std::optional<ZeroCopyVerify> verify;
    std::optional<imaging::QuadGainField> gainField;  // quad per-position response, fitted on the first frame
    bool gpuRemosaicTried = false;
    allocationTiming.finish();
    struct Frame {
        imaging::RawFrameLease lease{imaging::AcquiredRawFrame{}};
        rawrcam::metadata::FrameMetadataSnapshot metadata;
        rawrcam::color::FrameColorTransform color;
    };
    std::vector<Frame> frames;
    uint32_t binnedCorners = 0;
    const uint32_t requestedCount = count;
    bool salvaged = false;
    // Submit all exposures before copying or writing any frame. The camera can
    // schedule the burst consecutively while we drain its completed buffers.
    // A sequential lens gets one still now and each next one once the
    // previous frame is in.
    const bool sequential = controller->fullSizeBurstSequential();
    {
        diagnostics::CaptureStageTimer submitTiming("fullres_submit", tag);
        if (!controller->captureFullSize(tag, sequential ? 1u : count, true, sequential && count > 1))
            return UINT32_MAX;  // acquisition failed; never submit a replacement capture
    }
    const auto exposure = controller->deferredCaptureExposure();
    const int64_t exposureMs = exposure ? exposure->exposureTimeNs / 1'000'000 : 0;
    const auto budgetMs = count * (8000 + exposureMs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    const auto remainingMs = [&] {
        return std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - std::chrono::steady_clock::now()).count());
    };
    // After a failed request, how long the burst waits for a next frame while the camera's sequence still runs.
    const auto failureGrace = std::chrono::milliseconds(1500 + exposureMs);
    std::string waitMsList;  // per-frame waits for the diagnostics file (stage timers are logcat only)
    for (uint32_t index = 0; index < count; ++index) {
        diagnostics::CaptureStageTimer frameTiming("fullres_frame", tag, index + 1);
        diagnostics::CaptureStageTimer waitTiming("fullres_wait_buffer_and_result", tag, index + 1);
        std::unique_lock<std::mutex> lock(fullSize_.mutex);
        const auto ready = [&] {
            uint32_t n = 0;
            for (const auto& [ts, result] : fullSize_.burstResults) {
                if (result.first.optimizedStillRequestId != tag) continue;
                if (std::any_of(fullSize_.frames.begin(), fullSize_.frames.end(),
                                [&, ts = ts](const auto& f) { return f.get().timestampNs == ts; }))
                    ++n;
            }
            return n;
        };
        const auto waitBegin = std::chrono::steady_clock::now();
        const auto outcome = [&] { return ready() >= 1 || fullSize_.failed || fullSize_.context != context; };
        bool received = fullSize_.arrived.wait_until(lock, deadline, [&] {
            return outcome() || fullSize_.failures.count(tag) != 0;
        });
        // A failed request does not end the burst: the camera can fail some requests and still deliver the ones
        // after them, their results well over a second behind the images. While its sequence runs, wait until the
        // grace passes with no new image or result; salvage only after that.
        if (received && !outcome()) {
            const auto progress = [&] {
                return fullSize_.burstResults.size() + fullSizeFrames_.load(std::memory_order_relaxed);
            };
            auto seen = progress();
            auto graceEnd = std::min(deadline, std::chrono::steady_clock::now() + failureGrace);
            while (!outcome() && std::chrono::steady_clock::now() < graceEnd) {
                lock.unlock();  // the controller takes its own lock; never nest it under fullSize_
                const bool running = controller->fullSizeSequenceRunning();
                lock.lock();
                if (!running) break;
                if (const auto now = progress(); now != seen) {
                    seen = now;
                    graceEnd = std::min(deadline, std::chrono::steady_clock::now() + failureGrace);
                }
                fullSize_.arrived.wait_until(
                    lock, std::min(graceEnd, std::chrono::steady_clock::now() + std::chrono::milliseconds(100)),
                    outcome);
            }
        }
        {
            char item[24];
            std::snprintf(item, sizeof item, "%s%lld", index ? "," : "",
                          static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                     std::chrono::steady_clock::now() - waitBegin)
                                                     .count()));
            waitMsList += item;
        }
        // A flushed, failed or timed-out burst keeps every frame the camera already delivered: frames in hand are
        // still processed, and a burst that ends early with two or more saved frames merges those.
        const bool contextLost = fullSize_.context != context;
        const bool failedNow = fullSize_.failed || fullSize_.failures.count(tag) != 0;
        if (contextLost || !received || (failedNow && (fullSize_.failed || ready() == 0))) {
            lock.unlock();
            failedCameraGeneration_.store(context->cameraContextGeneration);
            if (!contextLost && frames.size() >= 2u) {
                appendDiagnostic("FULL_SIZE_BURST_SALVAGED tag=" + std::to_string(tag) +
                                 " requested=" + std::to_string(requestedCount) + " kept=" + std::to_string(frames.size()) +
                                 " binnedCorners=" + std::to_string(binnedCorners) + " waitMs=" + waitMsList);
                for (; count > index; --count) journal->dropExpected();
                salvaged = true;
                break;
            }
            forget();
            return UINT32_MAX;
        }
        for (auto it = fullSize_.burstResults.begin(); it != fullSize_.burstResults.end();) {
            if (it->second.first.optimizedStillRequestId != tag) {
                ++it;
                continue;
            }
            const auto frame = std::find_if(fullSize_.frames.begin(), fullSize_.frames.end(),
                                            [&](const auto& f) { return f.get().timestampNs == it->first; });
            if (frame != fullSize_.frames.end()) {
                frames.push_back({std::move(*frame), std::move(it->second.first), it->second.second});
                fullSize_.frames.erase(frame);
                fullSize_.burstResults.erase(it);
                break;
            }
            ++it;  // retain metadata whose RAW buffer has not arrived yet
        }
        lock.unlock();
        waitTiming.finish();
        if (frames.size() + binnedCorners != index + 1) return UINT32_MAX;
        // The journal buffer this frame uses: its last write (two frames back) must be done.
        auto& packed = packedBuffers[overlapWrites ? (writeSeq & 1u) : 0u];
        CAPTURE_DEBUG_LOG("FULLRES_FRAME tag=%llu frame=%u sensorTimestampNs=%llu",
             static_cast<unsigned long long>(tag), index + 1,
             static_cast<unsigned long long>(frames.back().metadata.timestampNs));
        // Next still goes in before this frame is copied: the copy overlaps
        // the sensor switch. A refused submission ends the burst with the
        // frames already in.
        diagnostics::CaptureStageTimer nextSubmitTiming("fullres_next_submit", tag, index + 1);
        if (sequential && index + 1 < count &&
            (!controller->waitFullSizeIdle(remainingMs()) || !controller->captureFullSize(tag, 1u, true, index + 2 < count))) {
            appendDiagnostic("FULL_SIZE_BURST_SEQUENTIAL_STOPPED tag=" + std::to_string(tag) +
                             " requested=" + std::to_string(count) + " submitted=" + std::to_string(index + 1));
            for (; count > index + 1; --count) journal->dropExpected();
        }
        nextSubmitTiming.finish();
        auto& lease = frames.back().lease;
        // Scores (base candidates only) and journals one finished Bayer frame. With overlapping writes this runs beside
        // the next frame: `pixels` (slot writeSeq & 1) stays untouched until waitWrite of that slot.
        const auto journalFrame = [&](const uint8_t* pixels) {
            // Only frames that can be the base are scored (FullSizeBaseFrame.h): those within the window of the first.
            const auto& black = frames.back().metadata.blackLevelPhysicalRggb;
            const float blackMean = 0.25f * (black[0] + black[1] + black[2] + black[3]);
            const size_t kept = frames.size() - 1;  // this frame's index among the kept frames (later drops are newer)
            const bool scored = kept < sharpness.size() &&
                                static_cast<int64_t>(frames.back().metadata.timestampNs) -
                                        static_cast<int64_t>(frames.front().metadata.timestampNs) <=
                                    capture::multiframe::kFullSizeBaseWindowNs;
            const auto score = [&sharpness, pixels, width, height, blackMean, tag, kept] {
                diagnostics::CaptureStageTimer sharpnessTiming("fullres_sharpness", tag, static_cast<uint32_t>(kept + 1));
                sharpness[kept] = capture::multiframe::bayerSharpness(reinterpret_cast<const uint16_t*>(pixels),
                                                                      width, height, blackMean);
            };
            // The journal takes frames in order: the previous write finishes first, then this one runs beside the next
            // frame's copy and remosaic. The score reads the same buffer on the same thread, off the burst's path.
            if (overlapWrites) {
                const auto orderBegin = std::chrono::steady_clock::now();
                waitWrite((writeSeq + 1u) & 1u);
                costs[index].journalWait += msSince(orderBegin);
                journalWrites[writeSeq & 1u] = std::async(
                    std::launch::async, [&journal, pixels, bytes, &costs, &msSince, tag, frame = index + 1, scored, score] {
                        auto& cost = costs[frame - 1];
                        auto begin = std::chrono::steady_clock::now();
                        if (scored) score();
                        cost.score = msSince(begin);
                        begin = std::chrono::steady_clock::now();
                        diagnostics::CaptureStageTimer journalTiming("fullres_journal_append", tag, frame);
                        journal->append(pixels, bytes);
                        cost.append = msSince(begin);
                    });
                ++writeSeq;
            } else {
                if (scored) score();
                diagnostics::CaptureStageTimer journalTiming("fullres_journal_append", tag, index + 1);
                journal->append(pixels, bytes);
            }
        };
        // Zero copy: a reduced RAW10 or RAW16 frame is imported and reduced in place by the GPU; only the 128 binned-corner
        // samples are read on the CPU. Any refusal (fence, layout, import) falls back to the CPU decode below.
        // A RAW16 frame (F35/F85's 200 MP stream) takes the same route into the Bayer bin.
        const auto cameraFormat = imaging::rawPixelFormatOf(lease.image());
        const bool inPlaceFormat =
            reducer && ((cameraFormat == imaging::RawPixelFormat::Raw10 && reducer->readsRaw10InPlace()) ||
                        (cameraFormat == imaging::RawPixelFormat::Raw16 && reducer->readsRaw16InPlace()));
        if (gpuDirect && lease.fence() < 0 && inPlaceFormat) {
            diagnostics::CaptureStageTimer directTiming("fullres_gpu_direct", tag, index + 1);
            const uint32_t slot = reducedSubmitted % 2;
            const auto sampled = imaging::sampleFullSizeBinnedCorner(
                lease.image(), lease.ahb(), width, height, context->geometry.pixelArrayWidth,
                context->geometry.pixelArrayHeight, frames.back().metadata.vendorSeamlessMode, captureReaderCpuReadable);
            if (sampled && sampled->check.divisor > 1) {
                appendDiagnostic("FULL_SIZE_BINNED_CORNER tag=" + std::to_string(tag) +
                                 " timestampNs=" + std::to_string(frames.back().metadata.timestampNs) +
                                 " burst=1 reason=" + sampled->check.reason + " seamlessMode=" +
                                 std::to_string(frames.back().metadata.vendorSeamlessMode.value_or(-1)));
                frames.pop_back();
                captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
                journal->dropExpected();
                ++binnedCorners;
                continue;
            }
            std::string error = sampled ? std::string() : std::string("binned_corner_sample_failed");
            if (sampled && reducer->submitImported(slot, lease.ahb(), sampled->rowStrideBytes, frames.back().metadata,
                                                   &error, cameraFormat == imaging::RawPixelFormat::Raw10)) {
                CAPTURE_DEBUG_LOG("FULLRES_GPU_DIRECT tag=%llu frame=%u rowStride=%u slot=%u",
                     static_cast<unsigned long long>(tag), index + 1, sampled->rowStrideBytes, slot);
                heldLeases[slot].emplace(std::move(lease));
                ++reducedSubmitted;
                capture::applyReducedRawMetadata(frames.back().metadata);
                if (reducedSubmitted - reducedCollected == 2) collectReduced();
                continue;
            }
            appendDiagnostic("FULLRES_GPU_DIRECT_FALLBACK tag=" + std::to_string(tag) +
                             " frame=" + std::to_string(index + 1) + " reason=" + error);
        }
        // Zero copy (quad RAW16, GPU remosaic): the GPU reads the camera buffer in place and writes the Bayer frame
        // into the buffer the journal writes from: no CPU copy in or out, and the camera buffer goes back as soon as
        // the GPU is done. The first frame takes the copy below (it fits the gain field and creates the GPU
        // remosaic); a refusal falls back to the copy for this and every later frame of the burst.
        // Rawr 17U fork: a quad "half" lens (50>25 Q) takes this path too, its remosaiced frame then going to the
        // Bayer reducer below instead of the journal: no CPU copy of the camera frame, no upload for the remosaic.
        if (zeroCopy && (quadHalf || (overlapWrites && !reducer)) && gpuRemosaic && context->cfaBlock > 1u &&
            (gainField.has_value() || !(quadContext->photoPhaseFit && context->cfaBlock == 2u)) && lease.fence() < 0 &&
            imaging::rawPixelFormatOf(lease.image()) == imaging::RawPixelFormat::Raw16 &&
            capture::BlockRemosaicGpu::supports(context->cfaBlock, capture::photoRemosaicQuality(*context))) {
            const auto sampled = imaging::sampleFullSizeBinnedCorner(
                lease.image(), lease.ahb(), width, height, context->geometry.pixelArrayWidth,
                context->geometry.pixelArrayHeight, frames.back().metadata.vendorSeamlessMode, captureReaderCpuReadable);
            if (sampled && sampled->check.divisor > 1) {
                appendDiagnostic("FULL_SIZE_BINNED_CORNER tag=" + std::to_string(tag) +
                                 " timestampNs=" + std::to_string(frames.back().metadata.timestampNs) +
                                 " burst=1 reason=" + sampled->check.reason + " seamlessMode=" +
                                 std::to_string(frames.back().metadata.vendorSeamlessMode.value_or(-1)));
                frames.pop_back();
                captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
                journal->dropExpected();
                ++binnedCorners;
                continue;
            }
            std::string error = sampled ? std::string() : std::string("binned_corner_sample_failed");
            if (sampled) {
                diagnostics::CaptureStageTimer zeroCopyTiming("fullres_zero_copy_remosaic", tag, index + 1);
                auto zeroCopyBegin = std::chrono::steady_clock::now();
                waitWrite(writeSeq & 1u);  // the result slot's previous journal write
                costs[index].journalWait += msSince(zeroCopyBegin);
                // That write may have read this slot's copy buffer (the first frame's): zero copy never uses it, so
                // its 100 MB goes back now rather than at the end of the burst. A fallback reallocates it.
                std::vector<uint8_t>().swap(packedBuffers[writeSeq & 1u]);
                zeroCopyBegin = std::chrono::steady_clock::now();
                const auto quality = capture::photoRemosaicQuality(*context);
                const bool disparity = quadDisparity;
                const auto& black = frames.back().metadata.blackLevelPhysicalRggb;
                std::vector<uint32_t> candidates;
                capture::BlockRemosaicGpu::QuadOut quadOutRun;
                quadOutRun.candidates = &candidates;
                try {
                    gpuRemosaic->runImported(lease.ahb(), sampled->rowStrideBytes, writeSeq & 1u, context->cfaBlock,
                                             context->rawPreviewCfa, quality,
                                             0.25f * (black[0] + black[1] + black[2] + black[3]),
                                             gainField ? &*gainField : nullptr, disparity,
                                             capture::photoThinStage(*context), quadOut ? &quadOutRun : nullptr);
                } catch (const std::exception& e) {
                    error = e.what();
                }
                if (error.empty() && quadOut) {
                    quadCandidates.resize(frames.size());
                    quadCandidates.back() = std::move(candidates);
                }
                if (error.empty()) {
                    costs[index].remosaic = msSince(zeroCopyBegin);
                    if (verifyPending && !verify) {
                        // Keep the camera frame and the zero-copy result (~20 ms of copies); the reference remosaic
                        // and the comparison run after the burst, so the check never stalls the camera.
                        verify.emplace();
                        verify->frame = index + 1;
                        verify->black = black;
                        verify->white = frames.back().metadata.effectiveWhiteLevel;
                        verify->raw.resize(bytes);
                        verify->copied = imaging::copyCompletedRaw16AhbToPacked(lease.ahb(), width, height, verify->raw,
                                                                                lease.fence(), lease.image())
                                             .success;
                        const auto* result = gpuRemosaic->result(writeSeq & 1u);
                        verify->result.assign(result, result + bytes);
                    }
                    lease = imaging::RawFrameLease(imaging::AcquiredRawFrame{});
                    captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
                    if (quadHalf && reducer) {
                        // The Bayer frame into the reducer's upload buffer (its largest code for the range check).
                        const auto slot = static_cast<uint32_t>(reducedSubmitted % 2);
                        const auto* src = reinterpret_cast<const uint16_t*>(gpuRemosaic->result(writeSeq & 1u));
                        uint16_t* dst = reducer->uploadBuffer(slot);
                        uint16_t maximum = 0;
                        for (size_t i = 0; i < bytes / 2; ++i) {
                            dst[i] = src[i];
                            maximum = std::max(maximum, src[i]);
                        }
                        frames.back().metadata.cameraContext = reducedContext;
                        try {
                            reducer->submitUploaded(slot, frames.back().metadata, maximum);
                        } catch (const std::exception& e) {
                            appendDiagnostic("REDUCED_RAW_FRAME_DROPPED tag=" + std::to_string(tag) +
                                             " frame=" + std::to_string(index + 1) + " error=" + e.what());
                            frames.pop_back();
                            journal->dropExpected();
                            ++binnedCorners;
                            continue;
                        }
                        ++reducedSubmitted;
                        capture::applyReducedRawMetadata(frames.back().metadata);
                        if (reducedSubmitted - reducedCollected == 2) collectReduced();
                        continue;
                    }
                    journalFrame(gpuRemosaic->result(writeSeq & 1u));
                    continue;
                }
            }
            zeroCopy = false;
            appendDiagnostic("FULLRES_ZERO_COPY_FALLBACK tag=" + std::to_string(tag) + " frame=" +
                             std::to_string(index + 1) + " reason=" + error);
        }
        diagnostics::CaptureStageTimer copyTiming("fullres_copy_raw_to_u16", tag, index + 1);
        // A reduced frame is decoded once, straight into the upload buffer the reduce reads: no CPU frame buffer
        // and no second pass over it. RAW10 codes never exceed 1023; a RAW16 frame's largest code is taken while
        // its rows are copied.
        uint16_t* upload = nullptr;
        if (reducer && !quadHalf && imaging::rawPixelFormatOf(lease.image()).has_value())
            upload = reducer->uploadBuffer(reducedSubmitted % 2);
        auto costBegin = std::chrono::steady_clock::now();
        if (overlapWrites) waitWrite(writeSeq & 1u);
        costs[index].journalWait += msSince(costBegin);
        costBegin = std::chrono::steady_clock::now();
        if (!upload && packed.size() != bytes) packed.resize(bytes);
        const auto copy = upload ? imaging::copyCompletedRaw16AhbToMemory(lease.ahb(), width, height, upload, bytes,
                                                                          lease.fence(), lease.image(), true, captureReaderCpuReadable)
                                 : imaging::copyCompletedRaw16AhbToPacked(lease.ahb(), width, height, packed,
                                                                          lease.fence(), lease.image(),
                                                                          captureReaderCpuReadable);
        copyTiming.finish();
        costs[index].copy = msSince(costBegin);
        CAPTURE_DEBUG_LOG("FULLRES_COPY tag=%llu frame=%u lockMs=%.3f decodeMs=%.3f unlockMs=%.3f rowStride=%d success=%d target=%s",
             static_cast<unsigned long long>(tag), index + 1, copy.lockMs, copy.copyMs, copy.unlockMs,
             copy.sourceRowStrideBytes, copy.success ? 1 : 0, upload ? "upload" : "packed");
        diagnostics::CaptureStageTimer releaseTiming("fullres_release_and_resume_reader", tag, index + 1);
        lease = imaging::RawFrameLease(imaging::AcquiredRawFrame{});
        // A queued burst may have filled every reader lease while this frame was copied.
        // Returning a lease does not promise a new image-available notification.
        // No fullSize_ or session mutex is held while the reader dispatches pending frames.
        captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
        releaseTiming.finish();
        if (!copy.success) throw std::runtime_error("full_size_copy_failed:" + copy.error);
        // A frame the HAL returned binned (corner of the buffer) would wreck
        // the merge: leave it out and merge the full-size ones.
        diagnostics::CaptureStageTimer checkTiming("fullres_validate_buffer", tag, index + 1);
        if (const auto check = upload ? imaging::fullSizeBinnedCorner(upload, size_t(width) * height, width, height,
                                                                     context->geometry.pixelArrayWidth,
                                                                     context->geometry.pixelArrayHeight,
                                                                     frames.back().metadata.vendorSeamlessMode)
                                      : imaging::fullSizeBinnedCorner(packed, width, height, context->geometry.pixelArrayWidth,
                                                             context->geometry.pixelArrayHeight,
                                                             frames.back().metadata.vendorSeamlessMode);
            check.divisor > 1) {
            appendDiagnostic("FULL_SIZE_BINNED_CORNER tag=" + std::to_string(tag) +
                             " timestampNs=" + std::to_string(frames.back().metadata.timestampNs) +
                             " burst=1 reason=" + check.reason + " seamlessMode=" +
                             std::to_string(frames.back().metadata.vendorSeamlessMode.value_or(-1)));
            frames.pop_back();
            journal->dropExpected();
            ++binnedCorners;
            continue;
        }
        checkTiming.finish();
        if (reducer && quadHalf) {
            // The 50MP Q remosaic (Ed's Detail+, his per-position correction fitted on the first frame), then the
            // frame goes to the Bayer reducer as a Bayer frame.
            diagnostics::CaptureStageTimer remosaicTiming("fullres_remosaic", tag, index + 1);
            const auto remosaicBegin = std::chrono::steady_clock::now();
            if (!gpuRemosaicTried) {
                gpuRemosaicTried = true;
                try {
                    gpuRemosaic = std::make_unique<capture::BlockRemosaicGpu>(vulkanContext_, width, height);
                } catch (const std::exception& e) {
                    appendDiagnostic("FULLRES_REMOSAIC_GPU_UNAVAILABLE tag=" + std::to_string(tag) + " error=" + e.what());
                }
            }
            capture::remosaicBlockCfaBuffer(packed, width, height, *context, frames.back().metadata.blackLevelPhysicalRggb,
                                            gpuRemosaic.get(), frames.back().metadata.effectiveWhiteLevel, &gainField);
            costs[index].remosaic = msSince(remosaicBegin);
            frames.back().metadata.cameraContext = reducedContext;
        }
        if (reducer) {
            diagnostics::CaptureStageTimer reduceTiming("fullres_reduce_gpu_submit", tag, index + 1);
            try {
                if (upload)
                    reducer->submitUploaded(reducedSubmitted % 2, frames.back().metadata, copy.sourceMaximum);
                else
                    reducer->submit(reducedSubmitted % 2, packed, frames.back().metadata);
            } catch (const std::exception& e) {
                // This frame cannot be reduced; reduced and full-size frames never mix in one merge.
                // Drop it like a binned-corner frame: fewer than two left falls back to a single still.
                appendDiagnostic("REDUCED_RAW_FRAME_DROPPED tag=" + std::to_string(tag) +
                                 " frame=" + std::to_string(index + 1) + " error=" + e.what());
                frames.pop_back();
                journal->dropExpected();
                ++binnedCorners;
                continue;
            }
            ++reducedSubmitted;
            capture::applyReducedRawMetadata(frames.back().metadata);
            // Submit N before collecting N-1: CPU upload overlaps the ordered GPU work.
            if (reducedSubmitted - reducedCollected == 2) collectReduced();
            continue;
        }
        if (context->cfaBlock > 1u) {
            diagnostics::CaptureStageTimer remosaicTiming("fullres_remosaic", tag, index + 1);
            const auto remosaicBegin = std::chrono::steady_clock::now();
            // 4x4 blocks (Xiaomi 200 MP): the fast path, as single stills use (~0.7 s instead of ~16 s a frame).
            if (context->cfaBlock == 4u && packed.size() >= size_t(width) * height * 2u) {
                const auto threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
                const auto& b = context->baselineBlackLevelPhysicalRggb;
                imaging::remosaicBlockCfaFast(reinterpret_cast<uint16_t*>(packed.data()), width, height,
                                              context->cfaBlock, context->rawPreviewCfa,
                                              0.25f * (b[0] + b[1] + b[2] + b[3]), context->baselineWhiteLevel,
                                              threads);
            } else {
                // GPU first: the 50 MP Detail pass is ~40 ms there against ~300 ms on eight CPU cores.
                // A device that cannot hold the buffers (or a lens/quality the shader lacks) uses the CPU.
                if (!gpuRemosaicTried) {
                    gpuRemosaicTried = true;
                    try {
                        gpuRemosaic = std::make_unique<capture::BlockRemosaicGpu>(vulkanContext_, width, height);
                    } catch (const std::exception& e) {
                        appendDiagnostic("FULLRES_REMOSAIC_GPU_UNAVAILABLE tag=" + std::to_string(tag) +
                                         " error=" + e.what());
                    }
                }
                // Ed's #164: white level and the quad per-position gain field (fitted on the first frame).
                // Ed's #214: a quad merge keeps the frame quad (gain field, disparity and hot pixels corrected).
                bool onGpu = false;
                if (quadOut) {
                    std::vector<uint32_t> candidates;
                    onGpu = capture::quadOutBlockCfaBuffer(packed, width, height, *quadContext,
                                                           frames.back().metadata.blackLevelPhysicalRggb, gpuRemosaic.get(),
                                                           frames.back().metadata.effectiveWhiteLevel, &gainField,
                                                           &candidates, quadDisparity);
                    quadCandidates.resize(frames.size());
                    quadCandidates.back() = std::move(candidates);
                } else {
                    onGpu = capture::remosaicBlockCfaBuffer(packed, width, height, *context,
                                                            frames.back().metadata.blackLevelPhysicalRggb, gpuRemosaic.get(),
                                                            frames.back().metadata.effectiveWhiteLevel, &gainField);
                }
                CAPTURE_DEBUG_LOG("FULLRES_REMOSAIC tag=%llu frame=%u block=%u quality=%s gpu=%d",
                                  static_cast<unsigned long long>(tag), index + 1, context->cfaBlock,
                                  quadOut ? "quad-out"
                                          : capture::remosaicQualityName(capture::photoRemosaicQuality(*context)),
                                  onGpu ? 1 : 0);
                (void)onGpu;
            }
            costs[index].remosaic = msSince(remosaicBegin);
        }
        journalFrame(packed.data());
    }
    waitWrite(0);
    waitWrite(1);
    // Quad merge: the steady (weak, always-on) hot pixels are those the relaxed test listed in enough frames; they are
    // repaired in every journaled frame, a block at a time in the file (no frame comes back into memory).
    if (quadOut && !frames.empty()) {
        const auto steadyBegin = std::chrono::steady_clock::now();
        quadCandidates.resize(frames.size());
        const auto minFrames = std::max<uint32_t>(3u, (static_cast<uint32_t>(frames.size()) + 3u) / 4u);
        const auto steady = imaging::steadyQuadDefects(quadCandidates, minFrames);
        size_t listed = 0, blocks = 0;
        for (const auto& c : quadCandidates) listed += c.size();
        try {
            const uint32_t appended = journal->appended();
            for (uint32_t k = 0; k < appended && !steady.empty(); ++k)
                blocks += imaging::repairQuadPixelsBlockwise(
                    width, steady, [&](uint32_t x0, uint32_t y0, uint16_t* codes, bool write) {
                        for (uint32_t row = 0; row < 2u; ++row) {
                            const uint64_t offset = (uint64_t(y0 + row) * width + x0) * sizeof(uint16_t);
                            if (write)
                                journal->writeAt(k, offset, codes + 2u * row, 2u * sizeof(uint16_t));
                            else
                                journal->readAt(k, offset, codes + 2u * row, 2u * sizeof(uint16_t));
                        }
                    });
        } catch (const std::exception& e) {
            // The frames are still the per-frame repaired quad samples: merge them without the steady repair.
            appendDiagnostic("QUAD_MERGE_STEADY_FAILED tag=" + std::to_string(tag) + " error=" + e.what());
        }
        char line[200];
        std::snprintf(line, sizeof line, "QUAD_MERGE_STEADY tag=%llu frames=%zu minFrames=%u listed=%zu steady=%zu blocks=%zu ms=%.1f",
                      static_cast<unsigned long long>(tag), frames.size(), minFrames, listed, steady.size(), blocks,
                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - steadyBegin).count());
        appendDiagnostic(line);
    }
    {
        std::string line = "FULL_SIZE_BURST_COSTS tag=" + std::to_string(tag) + " frames(jwait/copy/remosaic/score/append)=";
        for (size_t i = 0; i < costs.size() && i < frames.size() + binnedCorners; ++i) {
            char item[64];
            const auto& c = costs[i];
            std::snprintf(item, sizeof item, "%s%.0f/%.0f/%.0f/%.0f/%.0f", i ? "," : "", c.journalWait, c.copy,
                          c.remosaic, c.score, c.append);
            line += item;
        }
        appendDiagnostic(line);
    }
    while (reducedCollected < reducedSubmitted) collectReduced();
    reducer.reset();
    std::vector<uint8_t>().swap(reducedPixels);
    // Completion belongs to the whole burst, never to each individual frame.
    diagnostics::CaptureStageTimer idleTiming("fullres_wait_sequence_end", tag);
    int64_t idleBudgetMs = remainingMs();
    if (salvaged) {
        // A salvaged burst already holds its frames. Frames still arriving would fill the reader and stall the
        // camera before its sequence ends: hand them back while it finishes, and never hold the press for the
        // whole burst budget.
        idleBudgetMs = std::min<int64_t>(idleBudgetMs, 3000 + exposureMs);
        const auto idleEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(idleBudgetMs);
        size_t late = 0;
        while (controller->fullSizeSequenceRunning() && std::chrono::steady_clock::now() < idleEnd) {
            {
                std::unique_lock<std::mutex> lock(fullSize_.mutex);
                late += fullSize_.frames.size();
                fullSize_.frames.clear();
                fullSize_.arrived.wait_until(
                    lock, std::min(idleEnd, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
            }
            captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
        }
        idleBudgetMs = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                                idleEnd - std::chrono::steady_clock::now()).count());
        appendDiagnostic("FULL_SIZE_BURST_LATE_FRAMES tag=" + std::to_string(tag) + " released=" + std::to_string(late) +
                         " sequenceRunning=" + (controller->fullSizeSequenceRunning() ? "1" : "0"));
    }
    if (!controller->waitFullSizeIdle(idleBudgetMs)) {
        failedCameraGeneration_.store(context->cameraContextGeneration);
        if (!salvaged) return UINT32_MAX;
    }
    idleTiming.finish();
    if (verify) {
        size_t differing = 0;
        int maxDiff = 0;
        if (verify->copied && gpuRemosaic) {
            capture::remosaicBlockCfaBuffer(verify->raw, width, height, *context, verify->black, gpuRemosaic.get(),
                                            verify->white, &gainField);
            const auto* a = reinterpret_cast<const uint16_t*>(verify->raw.data());
            const auto* b = reinterpret_cast<const uint16_t*>(verify->result.data());
            for (size_t i = 0; i < bytes / 2; ++i)
                if (a[i] != b[i]) {
                    ++differing;
                    maxDiff = std::max(maxDiff, std::abs(int(a[i]) - int(b[i])));
                }
        }
        appendDiagnostic("FULLRES_ZERO_COPY_VERIFY tag=" + std::to_string(tag) + " frame=" +
                         std::to_string(verify->frame) + " copied=" + (verify->copied ? "1" : "0") +
                         " differing=" + std::to_string(differing) + " maxDiff=" + std::to_string(maxDiff) +
                         " of=" + std::to_string(bytes / 2));
        verify.reset();
    }
    gpuRemosaic.reset();
    forget();
    appendDiagnostic("FULL_SIZE_BURST_FRAMES tag=" + std::to_string(tag) + " requested=" + std::to_string(requestedCount) +
                     " received=" + std::to_string(frames.size()) + " binnedCorners=" + std::to_string(binnedCorners) +
                     " waitMs=" + waitMsList);
    if (frames.size() + binnedCorners != count) return UINT32_MAX;
    // Fewer than two full-size frames is no merge: the press falls back to a
    // single still, which also retries the sensor switch.
    if (frames.size() < 2u) {
        capture::fullSizeFallbacks().burstsToSingle.fetch_add(1, std::memory_order_relaxed);
        return 0u;
    }
    // Camera buffers are released as they are copied. Reuse one CPU frame buffer
    // and keep the journal in place for the existing strip merge.
    for (auto& buffer : packedBuffers) std::vector<uint8_t>().swap(buffer);
    auto pending = std::make_unique<rawrcam::capture::multiframe::PendingMultiframeCapture>();
    for (size_t i = 0; i < frames.size(); ++i) {
        auto& f = frames[i];
        rawr::raw_gpu_pipeline::BurstFrame frame{};
        frame.raw.ref = {i + 1, f.metadata.timestampNs, outputWidth, outputHeight};
        const std::uint32_t cfa = context->rawPreviewCfa;
        frame.parameters.normalization.blackByPhase =
            rawrcam::geometry::reorderRggbByCode(f.metadata.blackLevelPhysicalRggb, cfa);
        frame.parameters.normalization.whiteLevel = f.metadata.effectiveWhiteLevel;
        frame.parameters.whiteBalance = rawrcam::color::collapseRggbToRgb(f.color.baselineWbRggb);
        pending->refs.push_back(frame.raw.ref);
        pending->frames.push_back(frame);
        pending->metadata.push_back(f.metadata);
        pending->colors.push_back(f.color);
    }
    pending->acquiredJournal = std::move(journal);
    pending->quadMerge = quadOut;
    // The sharpest frame just after the press is the base (FrozenBurst::pressWindowBase): the first frames are the
    // closest to the moment, but the press can shake them.
    std::vector<float> scores;
    std::vector<int64_t> timestamps;
    for (size_t i = 0; i < frames.size(); ++i) {
        scores.push_back(i < sharpness.size() ? sharpness[i] : std::numeric_limits<float>::quiet_NaN());
        timestamps.push_back(static_cast<int64_t>(frames[i].metadata.timestampNs));
    }
    pending->referenceIndex = capture::multiframe::pickFullSizeBase(scores, timestamps);
    pending->pressWindowBase = true;
    pending->pressWindowScores = scores;
    {
        std::string line = "FULL_SIZE_BASE tag=" + std::to_string(tag) + " base=" +
                           std::to_string(pending->referenceIndex + 1) + " windowMs=" +
                           std::to_string(capture::multiframe::kFullSizeBaseWindowNs / 1'000'000) + " frames=";
        for (size_t i = 0; i < frames.size(); ++i) {
            char item[48];
            std::snprintf(item, sizeof item, "%s%zu@%lldms:%.4f", i ? "," : "", i + 1,
                          static_cast<long long>((timestamps[i] - timestamps[0]) / 1'000'000), scores[i]);
            line += item;
        }
        appendDiagnostic(line);
    }
    pending->referenceMetadata = pending->metadata[pending->referenceIndex];
    pending->referenceColor = pending->colors[pending->referenceIndex];
    const auto prepared = static_cast<uint32_t>(pending->frames.size());
    std::lock_guard<std::mutex> lock(mu_);
    bracketSkippedForPending_ = true;  // no binned long frames for a full-size burst
    return capture_.multiframe().adoptPreparedCapture(std::move(pending)) ? prepared : UINT32_MAX;
}
bool SessionEngine::fullSizeStillClaimed(uint64_t timestampNs) {
    std::lock_guard<std::mutex> lock(fullSize_.mutex);
    return fullSize_.claimedTimestamps.count(timestampNs) != 0;
}
bool SessionEngine::snapshotFullSizeStill(AImage* binned, uint64_t timestampNs) {
    // Both copies come from one capture: the full-size frame is at most a
    // moment behind the binned one.
    constexpr auto kWait = std::chrono::milliseconds(1500);
    imaging::RawFrameLease full{imaging::AcquiredRawFrame{}};
    {
        std::unique_lock<std::mutex> lock(fullSize_.mutex);
        const auto find = [&] {
            return std::find_if(fullSize_.frames.begin(), fullSize_.frames.end(),
                                [&](const auto& f) { return f.get().timestampNs == timestampNs; });
        };
        fullSize_.arrived.wait_for(lock, kWait, [&] { return find() != fullSize_.frames.end(); });
        fullSize_.claimedTimestamps.erase(timestampNs);
        const auto it = find();
        if (it == fullSize_.frames.end()) {
            appendDiagnostic("FULL_SIZE_STILL_MISSING timestampNs=" + std::to_string(timestampNs));
            return false;
        }
        full = std::move(*it);
        fullSize_.frames.erase(it);
    }
    if (!capture_.single().beginDeferredSnapshot(full.image(), full.ahb(), timestampNs, full.fence())) return false;
    (void)full.takeImage().release();  // the capture worker owns the full-size image now
    AImage_delete(binned);             // and the caller hands the binned copy over
    appendDiagnostic("FULL_SIZE_STILL_SNAPSHOT timestampNs=" + std::to_string(timestampNs));
    return true;
}
}  // namespace rawrcam::session
