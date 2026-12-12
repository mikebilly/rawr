#pragma once

#include <array>

#include "color/UltraHdrParams.h"
#include "rawr/vk/DeviceObjects.h"

namespace rawrcam::develop::rendered {
// Per-renderer pipelines and scratch. Record only after the previous capture's fence.
class GainMapFitStage {
   public:
    GainMapFitStage(VkPhysicalDevice physical, VkDevice device);
    void record(VkCommandBuffer cmd, VkImageView map, VkImageView base, uint32_t width, uint32_t height,
                bool captureColor, const color::UltraHdrParams& params);
    color::GainMapFitResult result(bool captureColor) const;
    // Validation only: record() writes a timestamp after each pass at queries first..first+4.
    void setTimestampQueries(VkQueryPool pool, uint32_t first) noexcept {
        timestamps_ = pool;
        firstTimestamp_ = first;
    }

   private:
    rawr::vk::DeviceObjects objects_;
    VkDescriptorSet set_{};
    VkPipelineLayout layout_{};
    std::array<VkPipeline, 5> passes_{};
    VkBuffer scratch_{};
    const void* mapped_{};
    VkQueryPool timestamps_{};
    uint32_t firstTimestamp_{};
};
}  // namespace rawrcam::develop::rendered
