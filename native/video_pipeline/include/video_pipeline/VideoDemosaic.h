#pragma once

#include "video_pipeline/VideoCrop.h"

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "rawr/vk/GpuContext.h"
#include "rawr/vk/OwnedImage.h"

namespace rawrcam::video {

// Recording-owned single-frame RAW stage. Its images and descriptors never
// depend on the preview swapchain or preview's half-resolution linear image.
class VideoDemosaic final {
   public:
    // Per-frame-slot resources; the app asserts this matches its realtime
    // frames-in-flight contract.
    static constexpr uint32_t kFramesInFlight = 3;

    // allowResample: the fractional reduction (VideoCrop.h videoResampleRect) may replace the 1:1 crop.
    // zoom (Rawr 17U fork): digital zoom of the recording (VideoCrop.h videoZoomRect); 1 = none; below 0 the
    // recording follows the zoom live (setLiveZoom each frame).
    VideoDemosaic(const rawr::vk::GpuContext& context, uint32_t rawWidth, uint32_t rawHeight, uint32_t outputWidth,
                  uint32_t outputHeight, const VideoKeptArea& kept = {}, bool allowResample = false,
                  float zoom = 1.0f);
    ~VideoDemosaic();
    VideoDemosaic(const VideoDemosaic&) = delete;
    VideoDemosaic& operator=(const VideoDemosaic&) = delete;

    struct Frame {
        VkImageView rawView = VK_NULL_HANDLE;
        VkBuffer rawBuffer = VK_NULL_HANDLE;
        uint32_t rawStridePixels = 0;
        std::array<float, 4> black{};
        std::array<float, 4> wb{};
        float white = 0.0f;
        uint32_t cfa = 0;
        const float* lensShading = nullptr;
        size_t lensShadingCount = 0;
        uint32_t lensShadingWidth = 0;
        uint32_t lensShadingHeight = 0;
        bool noiseProfileValid = false;
        float noiseA = 0.0f;
        float noiseB = 0.0f;
        // Row-major post-WB camera->linear-sRGB; drives the Lab defringe.
        std::array<float, 9> cameraToLinearSrgb{};
    };

    void record(VkCommandBuffer command, uint32_t frameSlot, const Frame& frame, int32_t cropShiftX = 0,
                int32_t cropShiftY = 0);
    VkImageView outputView(uint32_t frameSlot) const noexcept { return outputs_[frameSlot].view; }
    VkImage outputImage(uint32_t frameSlot) const noexcept { return outputs_[frameSlot].image; }
    VkImageView clipStateView(uint32_t frameSlot) const noexcept { return clipStates_[frameSlot].view; }
    VkImage clipStateImage(uint32_t frameSlot) const noexcept { return clipStates_[frameSlot].image; }
    uint32_t outputWidth() const noexcept { return outputWidth_; }
    uint32_t outputHeight() const noexcept { return outputHeight_; }
    uint32_t rawWidth() const noexcept { return rawWidth_; }
    uint32_t rawHeight() const noexcept { return rawHeight_; }
    uint32_t cropX() const noexcept { return cropX_; }
    uint32_t cropY() const noexcept { return cropY_; }
    // Integer scale of the 1:1 and 2x paths; 1 under the fractional reduction too, so check resampled().
    uint32_t sensorScale() const noexcept { return reduceCfa_ ? 2u : 1u; }
    // Fractional reduction: the record area (sourceWidth x sourceHeight RAW pixels from cropX, cropY) is
    // demosaiced 1:1 and resampled down by sourceScale() to the output.
    bool resampled() const noexcept { return resample_; }
    uint32_t sourceWidth() const noexcept { return sourceWidth_; }
    uint32_t sourceHeight() const noexcept { return sourceHeight_; }
    // RAW pixels per output pixel across: 1, 2 or the fractional scale.
    float sourceScale() const noexcept { return float(sourceWidth_) / float(outputWidth_); }
    // Rawr 17U fork, zoom while recording: the window of this frame's zoom (1 to 16) inside the record area; no
    // effect unless the recording was built to follow the zoom. Call before record() and before reading the geometry.
    void setLiveZoom(float zoom) noexcept;
    bool liveZoom() const noexcept { return live_; }
    // Rawr 17U fork (Dec 22): the whole record area and this frame's zoom (1 at the base), for the fast pass, which
    // samples the zoom window from the base area itself (VideoRecorder's zoom plan) instead of resampling.
    const VideoSourceRect& baseRect() const noexcept { return base_; }
    float liveZoomFactor() const noexcept { return liveZoomFactor_; }
    // Rawr 17U fork: the record area is the plain 1:1 quad crop (no 2x, no fractional reduction): what the
    // 17U fast path needs. A recording that follows the zoom qualifies when its base area is that crop.
    bool fastGeometry() const noexcept {
        if (!quad_) return false;
        if (live_) return !base_.reduceCfa && !base_.resample;
        return !reduceCfa_ && !resample_;
    }
    // Rawr 17U fork: the record area is a quad crop reduced exactly 2x by the resample (1080p from the 4K crop):
    // what the fast path's 2x variant takes (it averages each 2x2 of demosaiced pixels itself).
    bool fastHalfGeometry() const noexcept {
        if (!quad_) return false;
        // A recording that follows the zoom qualifies when its base area is that 2x crop (used while at 1x); its
        // base rect is the 2x Bayer reduction's (reduceCfa), which the live recording demosaics 1:1 and resamples.
        if (live_) return base_.width == 2u * outputWidth_ && base_.height == 2u * outputHeight_;
        return (reduceCfa_ || resample_) && sourceWidth_ == 2u * outputWidth_ && sourceHeight_ == 2u * outputHeight_;
    }
    // A recording that follows the zoom, at this frame's 1x: the window is the base area itself.
    bool liveAtBase() const noexcept {
        return live_ && cropX_ == base_.x && cropY_ == base_.y && sourceWidth_ == base_.width &&
               sourceHeight_ == base_.height;
    }
    // Re-reads the 2x reduction filter at recording start. Debug A/B:
    // `adb shell setprop debug.rawr.video_downscale box` restores the former
    // 2x2 box average; anything else uses the anti-aliasing filter.
    void selectDownscaleFilter();
    void setAntiAlias(bool enabled) noexcept { antiAlias_ = enabled; }
    const char* method() const noexcept {
        if (resample_) return quad_ ? "quad_guided_chroma+lanczos2_resample" : "tiled_mhc_5x5+lanczos2_resample";
        if (!reduceCfa_) return quad_ ? "quad_guided_chroma" : "tiled_mhc_5x5";
        return antiAlias_ ? "strip_mhc_lanczos3_2x+chroma420" : "tiled_mhc_fused_2x_area";
    }

   private:
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    HostBuffer makeHostBuffer(VkDeviceSize bytes);
    void destroyHostBuffer(HostBuffer& buffer) noexcept;
    void destroy() noexcept;
    void createDownscale();
    void recordVertical(VkCommandBuffer command, uint32_t frameSlot, const Frame& frame);
    void createResample();
    void recordResample(VkCommandBuffer command, uint32_t frameSlot);

    rawr::vk::GpuContext context_;
    uint32_t rawWidth_ = 0, rawHeight_ = 0;
    uint32_t outputWidth_ = 0, outputHeight_ = 0;
    uint32_t cropX_ = 0, cropY_ = 0;
    // Rawr 17U fork, zoom while recording: built for the whole record area (base_), resampled; each frame's zoom
    // picks its window inside it.
    bool live_ = false;
    VideoSourceRect base_{};
    float liveZoomFactor_ = 1.0f;
    bool reduceCfa_ = false;
    bool resample_ = false;
    uint32_t sourceWidth_ = 0, sourceHeight_ = 0;
    bool quad_ = false;  // 1:1 recording runs the quad-per-thread shader
    VkDescriptorSetLayout descriptorLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kFramesInFlight> descriptors_{};
    std::array<rawr::vk::OwnedImage, kFramesInFlight> outputs_{};
    std::array<rawr::vk::OwnedImage, kFramesInFlight> clipStates_{};
    std::array<HostBuffer, kFramesInFlight> lscBuffers_{};
    rawr::vk::OwnedImage dummyRaw_{};
    std::array<bool, kFramesInFlight> initialized_{};
    bool dummyInitialized_ = false;
    // Anti-aliased 2x reduction in two separable passes. The strip pass
    // demosaics wide 4-row strips and filters them horizontally into the
    // half-width luma/chroma images (plus the clip state); the vertical pass
    // filters those into outputs_. The intermediates are shared by all slots;
    // a barrier orders each frame after the previous one's reads.
    bool antiAlias_ = true;
    static constexpr uint32_t kStripColumns = 128, kStripRows = 4, kRowApron = 16;
    uint32_t stripHeight_ = 0;  // crop rows plus the apron above and below
    rawr::vk::OwnedImage lumaChroma_{};
    rawr::vk::OwnedImage lumaHigh_{};
    bool stripImagesInitialized_ = false;
    VkDescriptorSetLayout stripLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout stripPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline stripPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool stripPool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kFramesInFlight> stripSets_{};
    VkDescriptorSetLayout verticalLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout verticalPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline verticalPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool verticalPool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kFramesInFlight> verticalSets_{};
    // Fractional reduction: the 1:1 demosaic of the record area and its clip state, the column pass's
    // output, and the two resample passes. The intermediates are shared by all slots, like the strip
    // images above.
    rawr::vk::OwnedImage fullRgb_{};
    rawr::vk::OwnedImage fullClip_{};
    rawr::vk::OwnedImage columnsRgb_{};
    bool resampleImagesInitialized_ = false;
    VkDescriptorSetLayout resampleHLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout resampleHPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline resampleHPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool resampleHPool_ = VK_NULL_HANDLE;
    VkDescriptorSet resampleHSet_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout resampleVLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout resampleVPipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline resampleVPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool resampleVPool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kFramesInFlight> resampleVSets_{};
};
}  // namespace rawrcam::video
