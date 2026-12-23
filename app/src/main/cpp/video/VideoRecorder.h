#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <spektrafilm/SpektraFilm.h>

#include "diagnostics/timing/GpuTimingTracker.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "geometry/LensDistortion.h"
#include "video/VideoFilmScale.h"
#include "video/VideoProcessingResources.h"
namespace rawrcam::video {
class VideoOutput;
class VideoRecorder final {
   public:
    VideoRecorder(VideoProcessingResources& resources, VideoOutput& output) : resources_(resources), output_(output) {}
    void record(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, uint32_t rawWidth, uint32_t rawHeight,
                const VideoDemosaic::Frame& rawFrame, const std::array<float, 9>& cameraToAp1,
                const tonemap::TonemapParams& params, rawrcam::diagnostics::GpuTimingTracker& timing,
                const VideoProcessingConfig& activeConfig, bool monitorEnabled,
                const std::function<VkCommandBuffer(VkCommandBuffer)>& splitSubmit,
                const std::function<void(VkCommandBuffer, VkImageView, uint32_t, uint32_t)>& sceneMeter,
                const rawrcam::geometry::LensDistortionModel* lensDistortion = nullptr,
                const color::DcpProfilePtr& dcp = {}, float dcpWeight1 = 1.0f, uint32_t lensMirror = 0);
    // Whether this recording's geometry lets the gyro stabiliser warp at all (same checks as the warp itself;
    // per-frame conditions such as a missing focal length aside).
    bool stabilizerWarpPossible() const noexcept;
    // Rawr 17U fork: what the stabiliser can do in this recording as it is set up now, by the checks record() makes
    // per frame (geometry::stabilizerReachHint has the values). `dcp`: the lens has a DCP profile.
    int stabilizerReach(const VideoProcessingConfig& config, bool dcp) const noexcept;
    // Rawr 17U fork: the live frame the scene meter should read while the look-ahead ring renders an older one
    // (nullptr: meter the rendered frame). meteredLive(): whether the last record() did.
    void setMeterFrame(const VideoDemosaic::Frame* frame) noexcept { meterFrame_ = frame; }
    bool meteredLive() const noexcept { return meteredLive_; }
    // Rawr 17U fork (Dec 23, audit 10): the zoom of the frame the next record() draws (its own lens's, camera/
    // DigitalZoom.h frameDigitalZoom); taken once, as setMeterFrame. <= 0: the one zoom (currentDigitalZoom).
    void setFrameZoom(float zoom) noexcept { frameZoom_ = zoom; }

    // Rawr 17U fork: film in video. With an engine set, SDR recordings (not LOG, HLG or PQ, no DCP) run the frame
    // through the Spektrafilm engine instead of the tonemap, and the film frame is blitted into the encoder's image
    // and the viewfinder's monitor. Null clears it (and frees its images: call with the GPU idle).
    // [fps]: the recording's frame rate (0 = 30), the film governor's budget.
    void setFilm(std::shared_ptr<spektrafilm_native::SpektraFilm> engine, const spektrafilm_native::FilmLook& look,
                 uint32_t fps = 0);
    bool filmSet() const noexcept { return film_ != nullptr; }

   private:
    const VideoDemosaic::Frame* meterFrame_ = nullptr;
    float frameZoom_ = -1.0f;
    bool meteredLive_ = false;
    bool runFilmEngine(VkCommandBuffer command, uint32_t frameSlot, VkImageView input, VkImageView output,
                       VkFormat outputFormat, VkExtent2D size, const std::array<float, 9>& cameraToLinearSrgb,
                       const tonemap::TonemapParams& params);
    bool recordFilm(VkCommandBuffer command, uint32_t frameSlot, uint32_t imageIndex, VkImageView input,
                    const std::array<float, 9>& cameraToLinearSrgb, const tonemap::TonemapParams& params,
                    bool monitorEnabled);
    void freeFilmImages() noexcept;
    std::shared_ptr<spektrafilm_native::SpektraFilm> film_;
    spektrafilm_native::FilmLook filmLook_{};
    std::array<rawrcam::vulkan::OwnedImage, rawrcam::imaging::kRealtimeFramesInFlight> filmOut_{};
    // Above 1080p: the half-size input the engine reads (VideoFilmScale writes the encoder's image itself).
    std::array<rawrcam::vulkan::OwnedImage, rawrcam::imaging::kRealtimeFramesInFlight> filmIn_{};
    std::unique_ptr<VideoFilmScale> filmScale_;
    VkFormat filmOutFormat_ = VK_FORMAT_UNDEFINED;
    VkExtent2D filmOutExtent_{};
    bool filmBlitChecked_ = false, filmBlitOk_ = false, filmLogged_ = false;
    uint64_t filmFrames_ = 0;
    // The film's GPU time, averaged and logged every 300 frames (two alternating periods).
    std::array<int, rawrcam::imaging::kRealtimeFramesInFlight> filmVariantOfSlot_{-1, -1, -1};
    std::array<double, 8> variantFilmMs_{}, variantTotalMs_{};
    std::array<uint32_t, 8> variantFrames_{};
    int lastLoggedVariant_ = -1;
    // Film governor: when the GPU slows down in a long recording (the 17U's thermal step at ~90 s of 4K 30 fps with
    // the film: every stage +25%, 27 -> 34 ms a frame, frames dropped) the engine runs a step smaller, and a step
    // larger again once there is room. Levels scale the engine's size a side; windows of 15 frames.
    float filmBudgetMs_ = 33.3f;
    int filmLevel_ = 0, filmGovSkip_ = 0, filmGovCalm_ = 0, filmGovCalmNeeded_ = 40, filmGovSinceUp_ = 1 << 20;
    double filmGovSumMs_ = 0.0;
    uint32_t filmGovFrames_ = 0;
    // Undistort for the record crop, cached per calibration and crop.
    rawr::post::StillDistortionCorrection distortionFor(const rawrcam::geometry::LensDistortionModel& lens,
                                                       uint32_t rawWidth, uint32_t rawHeight);
    void recordDynamicRange(VkCommandBuffer command, uint32_t frameSlot, rawr::post::PostDemosaicProcessor& stage,
                            const std::array<float, 9>& cameraToAp1, const tonemap::TonemapParams& params);
    struct DistortionCache {
        rawrcam::geometry::LensDistortionModel lens{};
        uint32_t rawWidth = 0, rawHeight = 0, cropX = 0, cropY = 0, cropW = 0, cropH = 0;
        rawr::post::StillDistortionCorrection correction{};
        bool valid = false;
    } distortionCache_;
    std::optional<VideoFastPath::Warp> computeStabilizerWarp(bool fastPathActive, bool filmFused = false);
    float horizonScale_ = 1.0f / 1.10f;
    int64_t horizonScaleNs_ = 0;
    float smoothedLambda_ = 1.0f;
    float smoothedRoomX_ = 0.0f, smoothedRoomY_ = 0.0f, smoothedRoomRoll_ = 0.0f;
    int64_t stabEnvNs_ = 0;
    rawrcam::geometry::StabilizerFrameMotion lastValidMotion_{};  // held (fading) over frames with no motion
    int64_t lastValidMotionNs_ = 0;
    int64_t tuningRecording_ = -1;  // recording the tuning below was read for (VideoOutput::startedAtNs)
    rawrcam::geometry::StabilizerTuning tuning_{};
    int32_t fallbackShift_[2] = {0, 0};
    int64_t fallbackShiftNs_ = 0;
    VideoProcessingResources& resources_;
    VideoOutput& output_;
};
}  // namespace rawrcam::video
