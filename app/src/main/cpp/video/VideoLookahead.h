#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include <tonemap/TonemapMath.h>

#include "color/FrameColorTransform.h"
#include "geometry/Stabilizer.h"
#include "metadata/FrameMetadataSnapshot.h"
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
//
// Rawr 17U fork (Dec 24, stab-tele-ring): the ring is sized for a capacity width (the widest RAW of this height the
// recording may switch to: camera 0's 0.6x and 1x are 4096 wide, the Tele 4080) and takes any frame of that height
// up to that width. Each slot keeps its frame's own RAW size (Delayed::rawWidth/rawHeight, its rows packed at that
// width), so a Tele switch while recording keeps the buffered frames of the lens left behind (it rebuilt the ring
// before: ~20 frames lost, and the stabiliser warmed up again). A wider or other-height RAW still rebuilds it.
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
        // The frame's own RAW size (its lens's), which may be narrower than the ring's capacity.
        uint32_t rawWidth = 0, rawHeight = 0;
        // What scene metering and the AE / auto-key feedback must pair the rendered image with: this frame's
        // own exposure metadata, colour state, WB gains and camera matrix, not the live frame's.
        std::optional<metadata::FrameMetadataSnapshot> metadata;
        std::optional<color::FrameColorTransform> colorState;
        std::array<float, 4> wb{};
        std::array<float, 9> sensorToSrgb{};
    };

    // thumbnails (debug.rawr.img_motion): each push also writes an 8-bit luma thumbnail of the frame (1/8 of the
    // RAW per side) into host-visible memory, for the image-motion tracker (video/ImageMotion.h).
    // rawWidth is the capacity: frames of rawHeight up to that width fit (accepts).
    VideoLookahead(VkPhysicalDevice physical, VkDevice device, uint32_t rawWidth, uint32_t rawHeight,
                   uint32_t frames, bool thumbnails = false);
    ~VideoLookahead();
    VideoLookahead(const VideoLookahead&) = delete;
    VideoLookahead& operator=(const VideoLookahead&) = delete;

    // A frame of this RAW size fits the ring (same height, at most its capacity width).
    [[nodiscard]] bool accepts(uint32_t rawWidth, uint32_t rawHeight, uint32_t frames) const noexcept {
        return rawWidth != 0 && rawWidth <= rawWidth_ && rawHeight == rawHeight_ && frames == frames_;
    }
    [[nodiscard]] uint32_t capacityWidth() const noexcept { return rawWidth_; }
    [[nodiscard]] uint32_t ringHeight() const noexcept { return rawHeight_; }
    [[nodiscard]] uint32_t frames() const noexcept { return frames_; }
    // Thumbnails: the slot the last push wrote, its size, and its pixels (valid once that push's submission has
    // completed on the GPU, until the slot is pushed again: frames() + 1 pushes later).
    [[nodiscard]] bool thumbnails() const noexcept { return thumbW_ != 0; }
    [[nodiscard]] uint32_t lastPushSlot() const noexcept {
        return slots_.empty() ? 0u : (head_ + uint32_t(slots_.size()) - 1u) % uint32_t(slots_.size());
    }
    // A slot's thumbnail width (its frame's width / 8, a multiple of 4); the height is the same for every slot.
    [[nodiscard]] uint32_t thumbWidth(uint32_t slot) const noexcept {
        return slot < slots_.size() ? slots_[slot].thumbW : 0u;
    }
    [[nodiscard]] uint32_t thumbHeight() const noexcept { return thumbH_; }
    [[nodiscard]] uint32_t thumbBlock() const noexcept { return kThumbBlock; }
    [[nodiscard]] const uint8_t* thumbnail(uint32_t slot) const noexcept;
    // Forget buffered frames (new recording). GPU buffers are kept.
    void reset() noexcept {
        head_ = 0;
        count_ = 0;
        for (auto& slot : slots_) slot.written = false;
    }
    // Undoes the last push() when its command buffer was never submitted (the copy never ran).
    void rollback() noexcept;

    // Records the copy of `frame`'s RAW (rawWidth x rawHeight, accepts() must hold) into the next ring slot and
    // stores `meta` for it (its frame's RAW fields are replaced by the ring buffer, its size by this one). Returns the
    // frame now due for rendering (N frames old), or nullptr while the ring is still filling. The returned pointer
    // stays valid until the next push.
    const Delayed* push(VkCommandBuffer command, const VideoDemosaic::Frame& frame, uint32_t rawWidth,
                        uint32_t rawHeight, Delayed meta);

   private:
    void destroy() noexcept;

    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t rawWidth_ = 0, rawHeight_ = 0, frames_ = 0, stridePixels_ = 0;  // capacity
    struct Slot {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkBuffer thumbBuffer = VK_NULL_HANDLE;
        VkDeviceMemory thumbMemory = VK_NULL_HANDLE;
        void* thumbMapped = nullptr;
        VkDescriptorSet thumbSet = VK_NULL_HANDLE;
        uint32_t thumbW = 0;  // the thumbnail of the frame it holds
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
    bool lastPushInitializedDummy_ = false;
    bool lastPushIncremented_ = false;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    // Thumbnails (thumbW_ == 0: off).
    static constexpr uint32_t kThumbBlock = 8;
    uint32_t thumbW_ = 0, thumbH_ = 0;  // at capacity width (the buffers' size)
    bool thumbCoherent_ = true;
    VkDescriptorSetLayout thumbSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout thumbPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline thumbPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool thumbPool_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
};

}  // namespace rawrcam::video
