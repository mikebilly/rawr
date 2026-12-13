#pragma once
#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <vector>
namespace rawr::raw_gpu_pipeline {
enum class ShaderId : std::uint32_t {
    NoiseEstimate,
    // HDR+ spatial merge (merge_hdrplus/).
    HdrpPrepare,
    HdrpHotPixel,
    HdrpAvgPool,
    HdrpBlur,
    HdrpUpsampleAlign,
    HdrpCorrectUpsampling,
    HdrpTileDiff,
    HdrpBestTile,
    HdrpFinalize,
    // HDR+ frequency-domain merge (merge_hdrplus/hdrq_*).
    HdrqToRgba,
    HdrqWarpRgba,
    HdrqRms,
    HdrqMismatch,
    HdrqRegionMean,
    HdrqMismatchNorm,
    HdrqForwardDft,
    HdrqMerge,
    HdrqDeconvolute,
    HdrqBackwardDft,
    HdrqBorder,
    HdrqAccumulate,
    HdrqShiftTable,
    HdrqSeedDft,
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed (Steve's v26 patch)
#include <rawr/raw_gpu_pipeline/HdrBracketShaderIds.inc>
#endif
    RxFramePrep,
    RxPyramid,
    RxKernelBlur,
    RxKernelCov,
    RxQinvDebug,
    RxRcdBound,
    RxRefTiles,
    RxCandSelect,
    RxBlockMatch,
    RxBlockMatchR1,
    RxBlockMatchR4,
    RxLk,
    RxLkFine,
    RxFill,
    RxRobust,
    RxAccumulate,
    RxFinalize,
    RxRcdDirection,
    RxRcdGreen,
    RxRcdDiagonal,
    RxRcdGreenSites,
    RxRcdExport,
    RxEven,
    RxFbFlags,
    RxFit,
    RxMoving,
    RxAccumulateLean,
    RxCandSelectLean,
    RxAccumulateLeanFit,
    RxFitMotion,
    RxMergedCfa,
    RxAccumulateFitUniformBlack,
    RxRobustShadow,
    RxAccumulateShadow,
    // Rawr 17U fork: hot pixels of long-exposure bursts (NIGHT).
    RxHotDetect,
    RxHotConceal,
    Count
};
struct ImageBinding {
    std::uint32_t binding;
    VkImageView view;
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
};
struct BufferBinding {
    std::uint32_t binding;
    VkBuffer buffer;
    VkDeviceSize offset = 0;
    VkDeviceSize range = VK_WHOLE_SIZE;
};
struct DispatchBindings {
    std::vector<ImageBinding> images;
    std::vector<BufferBinding> buffers;
};
struct TraceTarget {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize range = VK_WHOLE_SIZE;
};
class VulkanExecutor final {
   public:
    VulkanExecutor() = default;
    ~VulkanExecutor() { reset(); };
    VulkanExecutor(const VulkanExecutor&) = delete;
    VulkanExecutor& operator=(const VulkanExecutor&) = delete;
    void initialize(VkDevice device, bool enableTracePipelines);
    void reset() noexcept;
    // Call only when all command buffers recorded by the previous batch in the same slot have completed.
    // Resets that slot's transient descriptor allocations so every recorded dispatch receives an
    // immutable descriptor-set snapshot for its lifetime. Two slots let one batch be recorded while the
    // other is still executing (slot 1's pools are created on first use).
    static constexpr std::uint32_t kBatchSlots = 2;
    void beginBatch(std::uint32_t slot = 0);
    void record(VkCommandBuffer cmd, ShaderId shader, const DispatchBindings& bindings, const void* push,
                std::uint32_t pushBytes, std::uint32_t groupsX, std::uint32_t groupsY, std::uint32_t groupsZ = 1,
                const TraceTarget* trace = nullptr);

   private:
    struct Program {
        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipeline prod = VK_NULL_HANDLE;
        VkPipeline trace = VK_NULL_HANDLE;
        VkDescriptorPool pools[kBatchSlots]{};
        std::vector<VkDescriptorPoolSize> poolSizes;
    };
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t batchSlot_ = 0;
    bool trace_ = false;
    Program programs_[static_cast<std::size_t>(ShaderId::Count)]{};
};
void computeWriteBarrier(VkCommandBuffer cmd);
}  // namespace rawr::raw_gpu_pipeline
