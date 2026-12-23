#include "video/VideoSession.h"
#include "camera/DigitalZoom.h"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>

#include "diagnostics/logging/NativeLog.h"
#include "raw_highlight/Coloropp.hpp"
#include "tonemap_video_linear.h"
#include "tonemap_video_rgb10a2.h"
#include "tonemap_video_rgba8.h"
#include "vulkan/VulkanContext.h"
namespace rawrcam::video {
VideoSession::VideoSession(vulkan::VulkanContext& context, std::mutex& transitionMutex,
                           std::function<VkExtent2D()> rawExtent,
                           std::function<std::optional<rawrcam::tonemap_integration::RenderTransformLut>()> renderLut,
                           std::function<void(const std::string&)> diagnostic)
    : context_(context),
      transitionMutex_(transitionMutex),
      rawExtent_(std::move(rawExtent)),
      renderLut_(std::move(renderLut)),
      diagnostic_(std::move(diagnostic)),
      resources_(context),
      output_(context) {}
VideoSession::~VideoSession() {
    stopPrewarm();
    stop();
}
void VideoSession::startPrewarm() {
    prewarmThread_ = std::thread([this] { videoPrewarmLoop(); });
}
void VideoSession::stopPrewarm() {
    {
        std::lock_guard<std::mutex> lock(prewarmMutex_);
        prewarmStop_ = true;
    }
    prewarmCv_.notify_all();
    if (prewarmThread_.joinable()) prewarmThread_.join();
}
VideoSession::Prepared VideoSession::prepare(vulkan::VulkanContext& context, const ProcessingKey& key,
                                             const VideoProcessingConfig& config, const rawrcam::tonemap_integration::RenderTransformLut* lut) {
    return VideoProcessingResources::prepare(context, key, config, lut);
}
void VideoSession::install(Prepared&& prepared) {
    if (!ready()) resources_.install(std::move(prepared));
}
void VideoSession::releaseProcessing() noexcept {
    if (!ready()) resources_.release();
}
void VideoSession::updateRenderLut(const rawrcam::tonemap_integration::RenderTransformLut* lut) { resources_.updateRenderLut(lut, ready()); }
void VideoSession::stop() noexcept {
    output_.stop();
    // Rawr 17U fork: film in video - the engine and its frames go with the recording.
    if (recorder_.filmSet()) recorder_.setFilm(nullptr, {});
}
bool VideoSession::acquire(uint32_t slot, uint32_t* index, uint64_t frameOrdinal, uint64_t timestampNs) {
    return output_.acquire(slot, index, frameOrdinal, timestampNs);
}
VkResult VideoSession::present(VkQueue queue, uint32_t slot, uint32_t index, uint64_t presentTimeNs) {
    return output_.present(queue, slot, index, presentTimeNs);
}
std::string VideoSession::stageTimingJson() const { return resources_.stageTimingJson(); }
void VideoSession::beginMonitorTiming(VkCommandBuffer command, uint32_t slot) {
    resources_.beginMonitorTiming(command, slot);
}
void VideoSession::endMonitorTiming(VkCommandBuffer command, uint32_t slot) {
    resources_.endMonitorTiming(command, slot);
}
VideoSession::ProcessingKey VideoSession::predictedKey(uint32_t width, uint32_t height, uint32_t rawWidth,
                                                       uint32_t rawHeight, uint32_t bitDepth) const {
    return ProcessingKey{width,
                         height,
                         rawWidth,
                         rawHeight,
                         output_.preferredFormat(bitDepth),
                         desiredConfig_.fccSteps,
                         desiredConfig_.defringeStrength,
                         kept_,
                         rawrcam::camera::recordingZoomKey()};
}
void VideoSession::setProcessingConfig(const VideoProcessingConfig& config) noexcept {
    desiredConfig_ = config;
    if (!ready()) return;
    // FCC capacity and the defringe pipeline are allocated at recording start.
    // Keep those settings latched; per-frame values can change without an idle.
    activeConfig_.lensShadingEnabled = config.lensShadingEnabled;
    activeConfig_.distortionEnabled = config.distortionEnabled;
    activeConfig_.highlightEnabled = config.highlightEnabled;
    activeConfig_.highlightMethod = config.highlightMethod;
    activeConfig_.highlightThreshold = config.highlightThreshold;
    activeConfig_.highlightCompression = config.highlightCompression;
    activeConfig_.waveletDenoiseStrength = config.waveletDenoiseStrength;
    activeConfig_.waveletDenoiseDetail = config.waveletDenoiseDetail;
    activeConfig_.waveletDenoiseForceY = config.waveletDenoiseForceY;
    activeConfig_.waveletDenoiseScales = config.waveletDenoiseScales;
}
bool VideoSession::start(JNIEnv* env, jobject javaSurface, uint32_t width, uint32_t height, uint32_t rawWidth,
                         uint32_t rawHeight, uint32_t bitDepth, const rawrcam::tonemap_integration::RenderTransformLut* renderLut) {
    stop();
    recordingTone_.reset();
    recordingOrientation_ = sensorOrientation_;
    rawStageFailedWidth_ = rawStageFailedHeight_ = 0;
    if (rawWidth < width || rawHeight < height) return false;
    const auto startedAt = std::chrono::steady_clock::now();
    const auto sinceStartMs = [&] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count();
    };
    try {
        if (!output_.start(env, javaSurface, width, height, bitDepth)) return false;
        const double swapchainMs = sinceStartMs();
        activeConfig_ = desiredConfig_;
        ProcessingKey key{width,
                          height,
                          rawWidth,
                          rawHeight,
                          output_.format(),
                          activeConfig_.fccSteps,
                          activeConfig_.defringeStrength,
                          kept_,
                          rawrcam::camera::recordingZoomKey()};
        const bool reused = hasProcessing(key);
        if (!reused) {
            resources_.release();
            resources_.install(prepare(context_, key, activeConfig_, renderLut));
            requestStageReplay();  // audit 12: the rebuild emptied the other lenses' stages
        }
        resources_.beginRecording();
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                            "VIDEO_POST_CONFIG highlight=%u fccSteps=%u defringe=%.3f denoise=%.3f "
                            "bitDepth=%u surface=%s reused=%d",
                            activeConfig_.highlightMethod, activeConfig_.fccSteps, activeConfig_.defringeStrength,
                            activeConfig_.waveletDenoiseStrength, bitDepth, outputFormatName(), reused ? 1 : 0);
        const double doneMs = sinceStartMs();
        startTimingJson_ = "{\"swapchain\":" + std::to_string(swapchainMs) +
                           ",\"processing\":" + std::to_string(doneMs - swapchainMs) +
                           ",\"reused\":" + (reused ? "true" : "false") + ",\"key\":\"" + key.describe() + "\"" +
                           ",\"total\":" + std::to_string(doneMs) + "}";
        return true;
    } catch (...) {
        stop();
        throw;
    }
}
void VideoSession::record(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, uint32_t rawWidth,
                          uint32_t rawHeight, const VideoDemosaic::Frame& rawFrame,
                          const std::array<float, 9>& cameraToAp1, const tonemap::TonemapParams& params,
                          rawrcam::diagnostics::GpuTimingTracker& timing, bool monitorEnabled,
                          const std::function<VkCommandBuffer(VkCommandBuffer)>& splitSubmit,
                          const std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)>& sceneMeter) {
    if (!recordingTone_) {
        recordingTone_ = params;
        // Once per recording: why the idle viewfinder and the file may frame differently.
        if (lensDistortion_)
            __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                                "VIDEO_DISTORTION_STATE enabled=%d lens=%ux%u raw=%ux%u", activeConfig_.distortionEnabled ? 1 : 0,
                                lensDistortion_->width, lensDistortion_->height, rawWidth, rawHeight);
        else
            __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_DISTORTION_STATE enabled=%d lens=none",
                                activeConfig_.distortionEnabled ? 1 : 0);
    }
    auto frozen = params;
    frozen.renderTransform = recordingTone_->renderTransform;
    frozen.outputSpace = recordingTone_->outputSpace;
    recorder_.record(command, frameSlot, imageIndex, rawWidth, rawHeight, rawFrame, cameraToAp1, frozen, timing,
                     activeConfig_, monitorEnabled, splitSubmit, sceneMeter,
                     activeConfig_.distortionEnabled && lensDistortion_ ? &*lensDistortion_ : nullptr,
                     dcpProfile_, dcpWeight1_, lensMirror_ ^ orientationMirror());
}
bool VideoSession::switchLens(uint32_t rawWidth, uint32_t rawHeight) {
    if (!ready()) return true;
    const auto out = output_.extent();
    try {
        resources_.switchRaw(rawWidth, rawHeight, kept_);
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                            "VIDEO_LENS_SWITCH raw=%ux%u out=%ux%u orientation=%d recording=%d mirror=%u method=%s",
                            rawWidth, rawHeight, out.width, out.height, sensorOrientation_, recordingOrientation_,
                            orientationMirror(), resources_.rawStageMethod());
        return true;
    } catch (const std::exception& error) {
        __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "VIDEO_LENS_SWITCH_FAIL raw=%ux%u out=%ux%u %s",
                            rawWidth, rawHeight, out.width, out.height, error.what());
        diagnostic_(std::string("VIDEO_LENS_SWITCH_FAIL ") + error.what());
        return false;
    }
}
bool VideoSession::selectRawStage(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept, bool keptKnown) {
    if (!ready()) return true;
    if (resources_.selectRaw(rawWidth, rawHeight, kept, keptKnown) != VideoProcessingResources::RawSelect::Missing)
        return true;
    if (rawWidth == rawStageFailedWidth_ && rawHeight == rawStageFailedHeight_) return false;
    // No stage of that size anywhere (switchLens leaves the one it swaps out in the cache, so this is rare): build it
    // as switchLens would.
    try {
        resources_.switchRaw(rawWidth, rawHeight, keptKnown ? kept : kept_);
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_RAW_STAGE_SELECT_BUILT raw=%ux%u", rawWidth,
                            rawHeight);
        return true;
    } catch (const std::exception& error) {
        rawStageFailedWidth_ = rawWidth;
        rawStageFailedHeight_ = rawHeight;
        __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "VIDEO_RAW_STAGE_SELECT_FAIL raw=%ux%u %s", rawWidth,
                            rawHeight, error.what());
        diagnostic_(std::string("VIDEO_RAW_STAGE_SELECT_FAIL ") + error.what());
        return false;
    }
}
bool VideoSession::prewarmVideo(uint32_t width, uint32_t height, uint32_t bitDepth) {
    VideoSession::ProcessingKey key{};
    video::VideoProcessingConfig config{};
    std::optional<rawrcam::tonemap_integration::RenderTransformLut> renderLut;
    uint64_t lutGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(transitionMutex_);
        if (!context_.device() || ready() || (bitDepth != 8 && bitDepth != 10)) return false;
        const auto extent = rawExtent_();
        const uint32_t rawWidth = extent.width, rawHeight = extent.height;
        if (width == 0 || height == 0) {
            // Open Gate: the whole image area, padded raw edges left out.
            width = (kept_.valid() ? kept_.width : rawWidth) & ~1u;
            height = (kept_.valid() ? kept_.height : rawHeight) & ~1u;
            videoStabCrop(width, height, stabCrop_);
        }
        if (aspectNum_ != 0 && aspectDen_ != 0) {
            videoAspectFit(width, height, aspectNum_, aspectDen_);
            if (aspectHalve_) {
                width = (width / 2u) & ~15u;
                height = (height / 2u) & ~15u;
            }
        }
        if (width == 0 || height == 0 || width > rawWidth || height > rawHeight) {
            videoPrewarmStatus_ = "skipped: raw " + std::to_string(rawWidth) + "x" + std::to_string(rawHeight);
            return false;
        }
        key = predictedKey(width, height, rawWidth, rawHeight, bitDepth);
        if (hasProcessing(key)) {
            videoPrewarmStatus_ = "cached " + key.describe();
            return true;
        }
        if (resources_.differsOnlyInRaw(key)) {
            // Another lens, same video settings (the Tele's 4080-wide RAW): swap the RAW stage only, so the stages
            // prebuilt for the other lenses survive and a switch back while recording stays a swap.
            try {
                resources_.switchRaw(rawWidth, rawHeight, kept_);
                if (hasProcessing(key)) {
                    videoPrewarmStatus_ = "raw swap " + key.describe();
                    return true;
                }
            } catch (const std::exception& error) {
                LOGE("VIDEO_PREWARM_RAW_SWAP_FAIL %s", error.what());
            }
        }
        config = desiredProcessingConfig();
        renderLut = renderLut_();
        lutGeneration = videoLutGeneration_;
    }
    try {
        auto prepared = VideoSession::prepare(context_, key, config, renderLut ? &*renderLut : nullptr);
        std::lock_guard<std::mutex> lock(transitionMutex_);
        if (ready()) return false;
        install(std::move(prepared));
        videoPrewarmStatus_ = "installed " + key.describe();
        if (lutGeneration != videoLutGeneration_) {
            const auto current = renderLut_();
            updateRenderLut(current ? &*current : nullptr);
        }
        return true;
    } catch (const std::exception& error) {
        LOGE("VIDEO_PREWARM_FAIL %s", error.what());
        std::lock_guard<std::mutex> lock(transitionMutex_);
        videoPrewarmStatus_ = std::string("failed: ") + error.what();
        diagnostic_(std::string("VIDEO_PREWARM_FAIL ") + error.what());
        return false;
    }
}
void VideoSession::requestVideoPrewarm(uint32_t width, uint32_t height, uint32_t bitDepth) {
    {
        std::lock_guard<std::mutex> lock(prewarmMutex_);
        prewarmWanted_ = true;
        prewarmDirty_ = true;
        prewarmWidth_ = width;
        prewarmHeight_ = height;
        prewarmBitDepth_ = bitDepth;
    }
    prewarmCv_.notify_all();
}
void VideoSession::markVideoPrewarmDirty() {
    {
        std::lock_guard<std::mutex> lock(prewarmMutex_);
        if (!prewarmWanted_) return;
        prewarmDirty_ = true;
    }
    prewarmCv_.notify_all();
}
void VideoSession::waitForVideoPrewarmIdle() {
    std::unique_lock<std::mutex> lock(prewarmMutex_);
    prewarmCv_.wait_for(lock, std::chrono::seconds(2), [this] { return !prewarmBusy_ || prewarmStop_; });
}
void VideoSession::videoPrewarmLoop() {
    for (;;) {
        uint32_t width = 0, height = 0, bitDepth = 10;
        bool doPrewarm = false;
        {
            std::unique_lock<std::mutex> lock(prewarmMutex_);
            prewarmCv_.wait(lock, [this] {
                return prewarmStop_ || (prewarmWanted_ && prewarmDirty_) || replayWanted_;
            });
            if (prewarmStop_) return;
            doPrewarm = prewarmWanted_ && prewarmDirty_;
            if (doPrewarm) {
                prewarmDirty_ = false;
                prewarmBusy_ = true;
            }
            replayWanted_ = false;
            width = prewarmWidth_;
            height = prewarmHeight_;
            bitDepth = prewarmBitDepth_;
        }
        const bool prewarmed = doPrewarm && prewarmVideo(width, height, bitDepth);
        if (doPrewarm) {
            // Audit 12: busy ends before the stages build (a record tap waits on busy, not on them).
            {
                std::lock_guard<std::mutex> lock(prewarmMutex_);
                prewarmBusy_ = false;
            }
            prewarmCv_.notify_all();
        }
        // The other lenses' stages, after a prewarm or when asked (no-ops for stages already built; prebuildRaw does
        // nothing before the processing exists, and the next prewarm replays them).
        if (prewarmed || !doPrewarm) replayLensStages();
    }
}
void VideoSession::replayLensStages() {
    std::vector<LensStage> stages;
    {
        std::lock_guard<std::mutex> lock(lensStagesMutex_);
        stages = lensStages_;
    }
    const bool high = stagesHighFps_.load();
    std::vector<VideoProcessingResources::RawStageWant> wanted;
    for (const auto& s : stages) wanted.push_back({s.rawWidth, s.rawHeight, high ? s.keptHighFps : s.kept});
    {
        std::lock_guard<std::mutex> lock(transitionMutex_);
        if (!ready()) resources_.pruneRaw(wanted);  // a recording keeps what it has (its cache was just rebuilt)
    }
    for (const auto& w : wanted) resources_.prebuildRaw(w.rawWidth, w.rawHeight, w.kept);
}
void VideoSession::releaseVideoProcessing() {
    {
        std::lock_guard<std::mutex> lock(prewarmMutex_);
        prewarmWanted_ = false;
        prewarmDirty_ = false;
    }
    waitForVideoPrewarmIdle();
    std::lock_guard<std::mutex> lock(transitionMutex_);
    releaseProcessing();
    videoPrewarmStatus_ = "released";
}
}  // namespace rawrcam::video
