#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <vector>

#include <tonemap/TonemapMath.h>

#include "geometry/Stabilizer.h"
#include "video_pipeline/VideoDemosaic.h"

namespace rawrcam::video {

// Stabiliser look-ahead (debug.rawr.stab_lookahead = N frames, geometry/StabilizerTuning.h).
//
// Each recorded frame's RAW is copied into an app-owned ring of N + 1 buffers (one compute dispatch, from
// whichever RAW source the frame has). Once N frames are buffered, every new frame renders the frame from N
// frames ago instead of itself, with that frame's own metadata, tone, stabiliser timing and encoder timestamp:
// the gyro has by then recorded N frames of where the camera went next, so the stabiliser can smooth with future
// motion (StabilizerFrameQuery::lookaheadNs). The file keeps the original timestamps, so audio stays in sync.
//
// Costs while on: (N + 1) RAW frames of GPU memory, one RAW copy per frame, the viewfinder and scene metering
// running N frames late during recording, and the last N frames of each clip not encoded.
class VideoLookahead final {
   public:
    // One buffered frame: everything the recorder needs to render it later. The frame's rawBuffer points at the
    // ring slot; lens shading is copied (the metadata it came from is gone by then).
    struct Delayed {
        VideoDemosaic::Frame frame{};
        std::vector<float> lensShading;
        std::array<float, 9> cameraToAp1{};
        tonemap::TonemapParams tone{};
        geometry::StabilizerFrameTiming timing{};
        uint64_t encoderTimestampNs = 0;
        uint64_t frameOrdinal = 0;
        int64_t frameDurationNs = 0;
    };

    VideoLookahead(VkPhysicalDevice physical, VkDevice device, uint32_t rawWidth, uint32_t rawHeight,
                   uint32_t frames);
    ~VideoLookahead();
    VideoLookahead(const VideoLookahead&) = delete;
    VideoLookahead& operator=(const VideoLookahead&) = delete;

    [[nodiscard]] bool matches(uint32_t rawWidth, uint32_t rawHeight, uint32_t frames) const noexcept {
        return rawWidth == rawWidth_ && rawHeight == rawHeight_ && frames == frames_;
    }
    [[nodiscard]] uint32_t frames() const noexcept { return frames_; }
    // Forget buffered frames (new recording, lens or geometry change). GPU buffers are kept.
    void reset() noexcept {
        head_ = 0;
        count_ = 0;
    }

    // Records the copy of `frame`'s RAW into the next ring slot and stores `meta` for it (its frame's RAW
    // fields are replaced by the ring buffer). Returns the frame now due for rendering (N frames old), or
    // nullptr while the ring is still filling. The returned pointer stays valid until the next push.
    const Delayed* push(VkCommandBuffer command, const VideoDemosaic::Frame& frame, Delayed meta);

   private:
    void destroy() noexcept;

    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t rawWidth_ = 0, rawHeight_ = 0, frames_ = 0, stridePixels_ = 0;
    struct Slot {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        Delayed meta{};
        bool written = false;
    };
    std::vector<Slot> slots_;
    uint32_t head_ = 0;   // next slot to write
    uint32_t count_ = 0;  // buffered frames, at most frames_ + 1
    VkImage dummyImage_ = VK_NULL_HANDLE;
    VkDeviceMemory dummyMemory_ = VK_NULL_HANDLE;
    VkImageView dummyView_ = VK_NULL_HANDLE;
    bool dummyInitialized_ = false;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
};

}  // namespace rawrcam::video
