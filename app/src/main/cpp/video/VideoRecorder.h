#pragma once
#include <cstdint>
#include <functional>
#include <optional>

#include "diagnostics/timing/GpuTimingTracker.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "geometry/LensDistortion.h"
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

   private:
    // Undistort for the record crop, cached per calibration and crop.
    rawr::post::StillDistortionCorrection distortionFor(const rawrcam::geometry::LensDistortionModel& lens,
                                                       uint32_t rawWidth, uint32_t rawHeight);
    struct DistortionCache {
        rawrcam::geometry::LensDistortionModel lens{};
        uint32_t rawWidth = 0, rawHeight = 0, cropX = 0, cropY = 0, cropW = 0, cropH = 0;
        rawr::post::StillDistortionCorrection correction{};
        bool valid = false;
    } distortionCache_;
    std::optional<VideoFastPath::Warp> computeStabilizerWarp(bool fastPathActive);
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
