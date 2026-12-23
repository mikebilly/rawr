#pragma once

#include <android/native_window.h>
#include <jni.h>
#include <tonemap/TonemapEngine.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include <android/log.h>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "diagnostics/timing/GpuTimingTracker.h"
#include "geometry/LensDistortion.h"
#include "imaging/FrameLimits.h"
#include "video/VideoOutput.h"
#include "video/VideoProcessingResources.h"
#include "video/VideoRecorder.h"
#include "video_pipeline/VideoDemosaic.h"
#include "video_pipeline/VideoProcessingConfig.h"
#include "vulkan/ImageResources.h"

static_assert(rawrcam::video::VideoDemosaic::kFramesInFlight == rawrcam::imaging::kRealtimeFramesInFlight,
              "VideoDemosaic slot count must follow the realtime frames-in-flight contract");

namespace rawrcam::vulkan {
class VulkanContext;
}

namespace rawrcam::video {

// Owns RAW development and tonemap into the encoder Surface and a monitor
// image. The monitor never feeds the encoder.
class VideoSession final {
   public:
    VideoSession(vulkan::VulkanContext& context, std::mutex& transitionMutex, std::function<VkExtent2D()> rawExtent,
                 std::function<std::optional<rawrcam::tonemap_integration::RenderTransformLut>()> renderLut,
                 std::function<void(const std::string&)> diagnostic);
    void startPrewarm();
    void stopPrewarm();
    void requestVideoPrewarm(uint32_t width, uint32_t height, uint32_t bitDepth);
    void releaseVideoProcessing();
    void markVideoPrewarmDirty();
    void waitForVideoPrewarmIdle();
    void renderLutChanged() noexcept { ++videoLutGeneration_; }
    const std::string& prewarmStatus() const noexcept { return videoPrewarmStatus_; }
    ~VideoSession();
    VideoSession(const VideoSession&) = delete;
    VideoSession& operator=(const VideoSession&) = delete;

    using ProcessingKey = VideoProcessingResources::ProcessingKey;
    using Prepared = VideoProcessingResources::Prepared;
    // The key a recording at this size and bit depth will use, assuming the
    // encoder Surface offers the preferred format.
    ProcessingKey predictedKey(uint32_t width, uint32_t height, uint32_t rawWidth, uint32_t rawHeight,
                               uint32_t bitDepth) const;
    bool hasProcessing(const ProcessingKey& key) const noexcept { return resources_.hasProcessing(key); }
    // Thread-safe: touches no VideoOutput state.
    static Prepared prepare(rawrcam::vulkan::VulkanContext& context, const ProcessingKey& key,
                            const VideoProcessingConfig& config, const rawrcam::tonemap_integration::RenderTransformLut* renderLut);
    // Replaces the cached processing; ignored while recording.
    void install(Prepared&& prepared);
    // Frees the cached processing (leaving Video mode). Ignored while recording.
    void releaseProcessing() noexcept;
    const VideoProcessingConfig& desiredProcessingConfig() const noexcept { return desiredConfig_; }

    // The encoder receives dithered RGBA8 (8-bit) or A2B10G10R10 (10-bit)
    // when the Surface offers them as storage images, otherwise RGBA16F.
    bool start(JNIEnv* env, jobject surface, uint32_t width, uint32_t height, uint32_t rawWidth, uint32_t rawHeight,
               uint32_t bitDepth, const rawrcam::tonemap_integration::RenderTransformLut* renderLut);
    void updateRenderLut(const rawrcam::tonemap_integration::RenderTransformLut* renderLut);
    void requestLook(const rawrcam::tonemap_integration::LookSpec& spec) { resources_.requestLook(spec); }
    void setProcessingConfig(const VideoProcessingConfig& config) noexcept;
    const VideoProcessingConfig& activeProcessingConfig() const noexcept { return activeConfig_; }
    bool processingRestartRequired() const noexcept {
        return ready() && (desiredConfig_.fccSteps != activeConfig_.fccSteps ||
                           desiredConfig_.defringeStrength != activeConfig_.defringeStrength);
    }
    void stop() noexcept;
    bool ready() const noexcept { return output_.ready(); }
    VkExtent2D extent() const noexcept { return output_.extent(); }
    // The on-screen monitor is written at half resolution (one pixel per 2x2).
    VkExtent2D monitorExtent() const noexcept {
        const auto e = output_.extent();
        return {(e.width + 1u) / 2u, (e.height + 1u) / 2u};
    }
    // VkFormat ids the encoder Surface offered at start(), for diagnostics.
    const std::string& offeredFormats() const noexcept { return output_.offeredFormats(); }
    const std::string& startTimingJson() const noexcept { return startTimingJson_; }
    const char* outputFormatName() const noexcept { return output_.outputFormatName(); }
    const char* rawStageMethod() const noexcept { return resources_.rawStageMethod(); }
    VkImageView monitorView(uint32_t slot) const noexcept { return resources_.monitorView(slot); }
    // Rawr 17U fork: film in video (VideoRecorder::setFilm); set after start(), cleared by stop().
    void setFilm(std::shared_ptr<spektrafilm_native::SpektraFilm> engine, const spektrafilm_native::FilmLook& look,
                 uint32_t fps = 0) {
        recorder_.setFilm(std::move(engine), look, fps);
    }
    VkImage monitorImage(uint32_t slot) const noexcept { return resources_.monitorImage(slot); }
    // Waits briefly for an encoder buffer; still none is a video drop. The
    // wait stays short because it holds the frame submit path.
    bool acquire(uint32_t frameSlot, uint32_t* imageIndex, uint64_t frameOrdinal = 0,
                 uint64_t timestampNs = 0);
    uint32_t encoderImageCount() const noexcept { return output_.encoderImageCount(); }
    VideoOutput::YuvStats encoderYuvStats() const noexcept { return output_.yuvStats(); }
    void record(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, uint32_t rawWidth, uint32_t rawHeight,
                const VideoDemosaic::Frame& rawFrame, const std::array<float, 9>& cameraToAp1,
                const tonemap::TonemapParams& params, rawrcam::diagnostics::GpuTimingTracker& timing,
                bool monitorEnabled = true, const std::function<VkCommandBuffer(VkCommandBuffer)>& splitSubmit = {},
                const std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)>& sceneMeter = {});
    // The lens profile calibration of the frames being recorded (nullopt =
    // none); undistorts them when the video Distortion correction is on.
    void setLensDistortion(const std::optional<rawrcam::geometry::LensDistortionModel>& model) {
        lensDistortion_ = model;
    }
    // The lens profile mirror (geometry::kLensMirror* bits) of those frames.
    void setLensMirror(uint32_t mirror) { lensMirror_ = mirror; }
    // Rawr 17U fork: see VideoRecorder::setMeterFrame.
    void setMeterFrame(const VideoDemosaic::Frame* frame) noexcept { recorder_.setMeterFrame(frame); }
    // Rawr 17U fork (Dec 23, audit 10): see VideoRecorder::setFrameZoom.
    void setFrameZoom(float zoom) noexcept { recorder_.setFrameZoom(zoom); }
    bool meteredLive() const noexcept { return recorder_.meteredLive(); }
    // Padded raw edges of the active lens (image.cropEdges). Set under the
    // transition mutex when the camera is configured; recordings and the
    // prewarm crop inside it, and Open Gate records just this area.
    void setKeptArea(const VideoKeptArea& kept) noexcept { kept_ = kept; }
    // Rawr 17U fork, lens switch while recording. The active lens's sensor orientation, set with the kept area when
    // the camera is configured; start() latches it as the recording's. A lens turned 180 degrees from it (front vs
    // back) is turned back in the recorder (both mirror bits), and the viewfinder shows the recording as it began.
    void setSensorOrientation(int degrees) noexcept { sensorOrientation_ = ((degrees % 360) + 360) % 360; }
    int monitorOrientation(int current) const noexcept { return ready() ? recordingOrientation_ : current; }
    // Rebuilds the RAW stage for the new lens while recording (no-op when idle or unchanged). False, with the
    // reason in the log, when the new lens cannot fill the recording (its frames are then left out).
    bool switchLens(uint32_t rawWidth, uint32_t rawHeight);
    // Rawr 17U fork (Dec 24, stab-tele-ring): while recording, makes the RAW stage the one of the frame about to be
    // rendered (the look-ahead hands back the lens left behind for a ring after a switch). Takes a cached stage;
    // builds one only when no stage of that RAW size exists (once per size and recording: a size that cannot be
    // built is refused from then on). False: no stage fits that frame (it must not be rendered). Frame path.
    bool selectRawStage(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept, bool keptKnown);
    // Rawr 17U fork (Dec 24, stab-tele-ring): the widest RAW of this height among the other lenses' stages asked for
    // (prebuildLens: camera 0's lenses), 0 if none. The look-ahead ring is sized to hold them too.
    uint32_t lensRawWidthMax(uint32_t rawHeight) {
        std::lock_guard<std::mutex> lock(lensStagesMutex_);
        uint32_t widest = 0;
        for (const auto& s : lensStages_)
            if (s.rawHeight == rawHeight) widest = std::max(widest, s.rawWidth);
        return widest;
    }
    // Rawr 17U fork: the RAW stage of a lens running beside this one, built ahead (VideoProcessingResources::prebuildRaw).
    // Lens12 phone test (Dec 23): camera 0 asks at its start, which after a cold start in Video comes before the video
    // processing exists, so the request did nothing and the first Tele switch while recording built its stage then
    // (283 ms of frames lost). The request is kept, and replayed once the prewarm has built the processing.
    // Audit 12: both image areas are kept (the high-fps one crops the padded rows), the one used follows
    // setStagesHighFps, so an fps change after the ask still builds the right stage.
    void prebuildLens(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept, const VideoKeptArea& keptHighFps) {
        {
            std::lock_guard<std::mutex> lock(lensStagesMutex_);
            for (auto it = lensStages_.begin(); it != lensStages_.end(); ++it)
                if (it->rawWidth == rawWidth && it->rawHeight == rawHeight) {
                    lensStages_.erase(it);
                    break;
                }
            lensStages_.push_back({rawWidth, rawHeight, kept, keptHighFps});
            // The RAW stage cache holds two (VideoProcessingResources kRawCacheSize): only the latest asks are kept.
            if (lensStages_.size() > 2) lensStages_.erase(lensStages_.begin());
        }
        requestStageReplay();  // prunes stale stages first, then builds: once the video processing exists
    }
    // The recording's fps decides which image area the other lenses' stages use.
    void setStagesHighFps(bool high) {
        if (stagesHighFps_.exchange(high) != high) requestStageReplay();
    }
    void requestStageReplay() {
        {
            std::lock_guard<std::mutex> lock(prewarmMutex_);
            replayWanted_ = true;
        }
        prewarmCv_.notify_all();
    }
    void replayLensStages();
    // Aspect crop (num:den, 0:0 = none) and the 2x halving the prewarm applies
    // to its base size, resolved when it runs so a lens change never leaves a
    // stale size. Same rule as SessionEngine::videoFrameLocked. Transition mutex.
    void setAspect(uint32_t num, uint32_t den, bool halve) noexcept {
        aspectNum_ = num;
        aspectDen_ = den;
        aspectHalve_ = halve;
    }
    // Rawr 17U fork: Open Gate's stabilisation crop (sixty-fourths a side kept, 0 = none), applied to the Open Gate
    // base before the aspect. Same rule as SessionEngine::videoFrameLocked. Transition mutex.
    void setStabCrop(uint32_t sixtyFourths) noexcept { stabCrop_ = sixtyFourths; }
    void setDcpProfile(color::DcpProfilePtr profile, float weight1) {
        dcpProfile_ = std::move(profile);
        dcpWeight1_ = weight1;
    }
    VkSemaphore available(uint32_t frameSlot) const { return output_.available(frameSlot); }
    VkSemaphore rendered(uint32_t frameSlot) const { return output_.rendered(frameSlot); }
    VkResult present(VkQueue queue, uint32_t frameSlot, uint32_t imageIndex, uint64_t presentTimeNs);
    bool cancel(VkQueue queue, uint32_t imageIndex) { return output_.cancel(queue, imageIndex); }
    bool yuvOutput() const noexcept { return output_.yuv(); }
    bool stabilizerWarpPossible() const noexcept { return recorder_.stabilizerWarpPossible(); }
    // Rawr 17U fork: for the take being prepared - the settings as asked for (the active ones follow only when a
    // recording starts) and the resources the prewarm installed. Called on the frame path, which holds the session's
    // lock (SessionEngine's ingress loop), the one the prewarm installs under: no lock is taken here (a try_lock
    // from the thread that holds it never succeeds - the Dec 17 16:14 build answered "not known" every time).
    int stabilizerReach(bool dcp) noexcept {
        const int reach = recorder_.stabilizerReach(ready() ? activeConfig_ : desiredConfig_, dcp);
        if (reach != lastReach_) {
            lastReach_ = reach;
            __android_log_print(ANDROID_LOG_INFO, "RawrStab", "STAB_REACH %d (2 warp, 1 steps, 0 none, -1 not known)", reach);
        }
        return reach;
    }
    bool stampsPresentTime() const noexcept { return output_.stampsPresentTime(); }
    int64_t startedAtNs() const noexcept { return output_.startedAtNs(); }
    // Average GPU ms per recording stage since start(), as a JSON object.
    std::string stageTimingJson() const;
    // Brackets the viewfinder/scopes submission that reads the monitor image.
    void beginMonitorTiming(VkCommandBuffer command, uint32_t frameSlot);
    void endMonitorTiming(VkCommandBuffer command, uint32_t frameSlot);

   private:
    std::optional<rawrcam::geometry::LensDistortionModel> lensDistortion_;
    uint32_t lensMirror_ = 0;
    int sensorOrientation_ = 90;
    int recordingOrientation_ = 90;
    // Mirror bits that turn the active lens's frames to the recording's orientation (3 = 180 degrees).
    uint32_t orientationMirror() const noexcept {
        return ((sensorOrientation_ - recordingOrientation_ + 360) % 360) == 180 ? 3u : 0u;
    }
    VideoKeptArea kept_{};
    // selectRawStage: a RAW size whose stage could not be built in this recording (0 = none).
    uint32_t rawStageFailedWidth_ = 0, rawStageFailedHeight_ = 0;
    uint32_t aspectNum_ = 0, aspectDen_ = 0;
    bool aspectHalve_ = false;
    uint32_t stabCrop_ = 0;
    color::DcpProfilePtr dcpProfile_;
    float dcpWeight1_ = 1.0f;
    bool prewarmVideo(uint32_t width, uint32_t height, uint32_t bitDepth);
    void videoPrewarmLoop();
    vulkan::VulkanContext& context_;
    std::mutex& transitionMutex_;
    std::function<VkExtent2D()> rawExtent_;
    std::function<std::optional<rawrcam::tonemap_integration::RenderTransformLut>()> renderLut_;
    std::function<void(const std::string&)> diagnostic_;
    VideoProcessingResources resources_;
    VideoOutput output_;
    VideoRecorder recorder_{resources_, output_};
    std::optional<tonemap::TonemapParams> recordingTone_;
    VideoProcessingConfig desiredConfig_{}, activeConfig_{};
    int lastReach_ = -2;  // stabilizerReach's last answer (-2: none yet, so the first one is logged)
    std::string startTimingJson_ = "{}";
    std::mutex prewarmMutex_;
    struct LensStage {
        uint32_t rawWidth = 0, rawHeight = 0;
        VideoKeptArea kept{}, keptHighFps{};
    };
    std::atomic<bool> stagesHighFps_{false};
    bool replayWanted_ = false;  // prewarmMutex_: replayLensStages on the prewarm thread
    std::mutex lensStagesMutex_;
    std::vector<LensStage> lensStages_;  // the other lenses' RAW stages asked for (prebuildLens), newest last
    std::condition_variable prewarmCv_;
    bool prewarmWanted_ = false, prewarmDirty_ = false, prewarmBusy_ = false, prewarmStop_ = false;
    uint32_t prewarmWidth_ = 0, prewarmHeight_ = 0, prewarmBitDepth_ = 10;
    std::thread prewarmThread_;
    uint64_t videoLutGeneration_ = 0;
    std::string videoPrewarmStatus_ = "none";
};
}  // namespace rawrcam::video
