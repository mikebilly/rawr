#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <vector>

namespace rawrcam::video {

// Rawr 17U fork: the front camera in a box inside the recorded video (picture-in-picture, as the stock camera's dual
// video). The front camera (Kotlin FrontPip) sends small frames here; the recording draws the latest one into each
// encoder buffer (P010/NV12) after the main frame is in it: a box top right, or the second half (dual).
namespace pip {
// Enabled from the UI; frames only arrive while it is on.
void setEnabled(bool enabled) noexcept;
bool enabled() noexcept;
// One front frame, YUV_420_888 (JFIF, full range) converted to sRGB RGBA8 as it comes from the sensor (not turned).
void setFrame(const uint8_t* y, const uint8_t* u, const uint8_t* v, int width, int height, int yRowStride,
              int uvRowStride, int uvPixelStride) noexcept;
// How to turn the front frame upright in the played video: the recording's rotation (clockwise, as the MP4 says),
// the front frame's own clockwise turn to upright in that video, and whether it is mirrored (a selfie).
void setGeometry(int recordingRotation, int frontRotation, bool mirror) noexcept;
// 0: a box in the top right corner (picture-in-picture); 1: dual, the front camera fills the second half of the
// picture as it plays (the bottom half held upright, the right half held sideways), as the stock dual video.
void setLayout(int layout) noexcept;
// The rotation the viewfinder shows the video with now (FrontPipOverlay: the recording's, or the phone's while idle).
void setViewRotation(int rotation) noexcept;
// DUAL in the viewfinder: the main picture keeps its centre in its half, as the recording does (VideoPip). 0: off;
// 1: the main half is the low half of the frame's x (sensor orientation); 2: the high half.
uint32_t dualViewMode() noexcept;
}  // namespace pip

class VideoPip final {
   public:
    VideoPip(VkPhysicalDevice physical, VkDevice device, bool tenBit, uint32_t images);
    ~VideoPip();
    VideoPip(const VideoPip&) = delete;
    VideoPip& operator=(const VideoPip&) = delete;

    struct Target {
        VkBuffer buffer = VK_NULL_HANDLE;
        uint32_t yOffsetWords = 0, yStrideWords = 0, cOffsetWords = 0, cStrideWords = 0, swapUV = 0;
    };
    // Draws the latest front frame into [target] (which holds the frame's Y'CbCr, written by this command buffer
    // before). [outputGamut]/[outputTransfer]: the encoding the main picture is in (tonemap::color ids). No-op when
    // the box is off or no front frame has arrived. Returns whether it drew.
    bool record(VkCommandBuffer command, uint32_t imageIndex, uint32_t width, uint32_t height, const Target& target,
                uint32_t outputGamut, uint32_t outputTransfer);

   private:
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    void destroy() noexcept;
    // DUAL: the main picture moved a quarter in so its centre fills its half (video_pip_shift.comp).
    void recordDualShift(VkCommandBuffer command, uint32_t imageIndex, uint32_t width, uint32_t height, int rotation,
                         const Target& target);
    bool ensureScratch(VkDeviceSize bytes);
    VkPhysicalDevice physical_;
    VkDevice device_;
    bool tenBit_ = true;
    VkDescriptorSetLayout shiftSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout shiftLayout_ = VK_NULL_HANDLE;
    VkPipeline shiftPipeline_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> shiftSets_;
    VkBuffer scratch_ = VK_NULL_HANDLE;
    VkDeviceMemory scratchMemory_ = VK_NULL_HANDLE;
    VkDeviceSize scratchBytes_ = 0;
    bool shiftLogged_ = false;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets_;
    std::vector<HostBuffer> frames_;  // one per output image: the one in flight is never rewritten
    bool logged_ = false;
};

}  // namespace rawrcam::video
