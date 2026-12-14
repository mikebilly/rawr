#pragma once
#include <algorithm>
#include <functional>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <memory>

#include <tonemap/TonemapEngine.h>

#include "geometry/Stabilizer.h"
#include "imaging/FrameLimits.h"
#include "video_pipeline/VideoDemosaic.h"
#include "vulkan/ImageResources.h"

namespace rawrcam::video {

// 17U fast recording path (fork-owned): RAW -> P010 encoder buffer in one
// dispatch, with the render baked into a small per-frame LUT by the regular
// video tonemap (an RGBA16F engine instance). Replaces demosaic, WB, tonemap
// and the YUV pack for frames that need none of the neighbourhood stages
// (highlight reconstruction, denoise, defringe, FCC, distortion, DCP).
class VideoFastPath final {
   public:
    static constexpr uint32_t kLutSize = 65;
    static constexpr uint32_t kSlots = rawrcam::imaging::kRealtimeFramesInFlight;

    // tenBit: P010 encoder input, otherwise NV12.
    // half (Rawr 17U fork): the output is the source reduced 2x in the pass itself (1080p from the 4K crop), with its
    // own warped variants.
    VideoFastPath(VkPhysicalDevice physical, VkDevice device, uint32_t width, uint32_t height, bool tenBit,
                  bool half = false);
    bool half() const noexcept { return half_; }
    ~VideoFastPath();
    VideoFastPath(const VideoFastPath&) = delete;
    VideoFastPath& operator=(const VideoFastPath&) = delete;

    // Stabilisation for one frame (geometry/Stabilizer.h, Rawr 17U fork, mikebilly): with a sub-pixel plan, the 3D
    // homography per rolling-shutter slice in the warped variant (the turned one, wider, for horizon levelling);
    // otherwise evenShiftX/Y move the crop.
    using Warp = rawrcam::geometry::StabilizerWarpPlan;
    bool warpAvailable() const noexcept { return warpPipeline_ != VK_NULL_HANDLE; }
    bool turnAvailable() const noexcept { return turnPipeline_ != VK_NULL_HANDLE; }

    // Rawr 17U fork: film in video inside this pass. A small pass bins the RAW into a [width]x[height] linear,
    // white-balanced image; [run] has the Spektrafilm engine film it (input and output views, RGBA16F, GENERAL; it may
    // bind its own pipelines); the RAW -> YUV pass then gives each pixel the film's colour and tone with its own
    // luminance detail in place of the tone LUT. One 4K pass in all instead of the five of the full path (demosaic,
    // white balance, reduction, back to full size, YUV pack): on the 17U in 4K 30 fps that path cost 3.5-5 W more
    // than a recording without the film even with the engine at 960x540 (Dec 12). Stabilised by its own warped
    // variants (the turned one for horizon levelling).
    struct FilmPass {
        uint32_t width = 0, height = 0;
        std::function<bool(VkCommandBuffer, uint32_t slot, VkImageView input, VkImageView output)> run;
    };
    bool filmAvailable() const noexcept { return filmPipeline_ != VK_NULL_HANDLE && filmLowPipeline_ != VK_NULL_HANDLE; }
    // Film with horizon levelling (the turned film variant).
    bool filmTurnAvailable() const noexcept { return filmAvailable() && filmTurnPipeline_ != VK_NULL_HANDLE; }
    // Film with the stabilisation warp (sub-pixel, as recordings without the film).
    bool filmWarpAvailable() const noexcept { return filmAvailable() && filmWarpPipeline_ != VK_NULL_HANDLE; }

    // Rawr 17U fork: the scene meter's image (auto exposure while recording). The full path meters its demosaiced
    // frame; this pass has none, so with [meter] it bins the RAW into a quarter-size linear camera-colour image
    // (RGBA16F, GENERAL, ready for compute reads) the caller hands to the meter. Without it Rawr AE got no frames
    // while recording and the exposure stayed where the recording began (Paulo, Dec 13).
    struct MeterImage {
        VkImageView view = VK_NULL_HANDLE;
        uint32_t width = 0, height = 0;
    };
    MeterImage meterImage(uint32_t slot) const noexcept {
        if (slot >= kSlots || meter_[slot].view == VK_NULL_HANDLE) return {};
        return {meter_[slot].view, meterWidth(), meterHeight()};
    }

    struct EncoderTarget {
        VkBuffer buffer = VK_NULL_HANDLE;
        uint32_t yOffsetWords = 0, yStrideWords = 0, cOffsetWords = 0, cStrideWords = 0, swapUV = 0;
    };
    // `tone` carries the frame's matrix, params and highlight tap; its command
    // buffer, input, output, monitor and slot are filled in here.
    void record(VkCommandBuffer command, uint32_t frameSlot, const VideoDemosaic::Frame& frame,
                const VideoDemosaic& geometry, tonemap::TonemapEngine& bake, tonemap::TonemapRecordInfo tone,
                const EncoderTarget& target, uint32_t queueFamily, VkImageView monitorView, bool monitorEnabled, VkQueryPool stagePool,
                const Warp* warp = nullptr, const std::function<void()>& beforeRelease = {},
                const FilmPass* film = nullptr, bool meter = false, const VideoDemosaic::Frame* meterFrame = nullptr);
    // Rawr 17U fork: whether the last record() metered `meterFrame` (the live frame) rather than `frame`.
    bool meteredLive() const noexcept { return meteredLive_; }

   private:
    bool meteredLive_ = false;
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
    };
    HostBuffer makeHostBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage);
    void destroyHostBuffer(HostBuffer& buffer) noexcept;
    void destroy() noexcept;

    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t width_ = 0, height_ = 0;
    bool half_ = false;
    float shaperC_ = 0.0f, shaperLog2C_ = 0.0f, shaperScale_ = 0.0f;

    rawrcam::vulkan::OwnedImage grid_{};        // bake input: shaper grid, n x n*n RGBA16F
    rawrcam::vulkan::OwnedImage lut_{};         // bake output, sampled by the fused pass
    rawrcam::vulkan::OwnedImage bakeMonitor_{};  // unused monitor target the engine requires
    rawrcam::vulkan::OwnedImage dummyRaw_{};
    HostBuffer gridUpload_{};
    bool imagesInitialized_ = false;
    VkSampler sampler_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkPipeline warpPipeline_ = VK_NULL_HANDLE;   // stabilisation warp: 3D homography + rolling shutter
    VkPipeline turnPipeline_ = VK_NULL_HANDLE;   // the same with a wider tile ring (horizon levelling: turn and zoom)
    VkPipeline tightPipeline_ = VK_NULL_HANDLE;  // the warp with no tile ring (Rawr 17U fork: zoomed plans, 4K only)
    VkPipeline filmPipeline_ = VK_NULL_HANDLE;     // RAW -> YUV with the film sampled (film mode)
    VkPipeline filmTurnPipeline_ = VK_NULL_HANDLE;  // the same, turned and zoomed (film with horizon levelling)
    VkPipeline filmWarpPipeline_ = VK_NULL_HANDLE;  // film with the stabilisation warp
    VkPipeline filmLowPipeline_ = VK_NULL_HANDLE;  // RAW -> the small image the engine films
    // Film mode, per frame slot: the image the engine films and its film frame (RGBA16F, sampled by the pass).
    std::array<rawrcam::vulkan::OwnedImage, kSlots> filmIn_{}, filmOut_{};
    // The scene meter's image per slot, and the descriptor sets that write it (binding 8).
    VkPipeline meterLowPipeline_ = VK_NULL_HANDLE;
    std::array<rawrcam::vulkan::OwnedImage, kSlots> meter_{};
    std::array<VkDescriptorSet, kSlots> meterSets_{};
    uint32_t meterWidth() const noexcept { return std::max(1u, width_ / 4u); }
    uint32_t meterHeight() const noexcept { return std::max(1u, height_ / 4u); }
    bool filmLogged_ = false;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kSlots> sets_{};
    std::array<HostBuffer, kSlots> params_{};
    std::array<HostBuffer, kSlots> lsc_{};
};
}  // namespace rawrcam::video
