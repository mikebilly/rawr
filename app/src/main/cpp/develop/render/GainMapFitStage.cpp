#include "develop/render/GainMapFitStage.h"

#include <gainmap_fit.h>

#include <cmath>
#include <cstddef>
#include <utility>
#include <stdexcept>

#include "vulkan/HostMemory.h"

namespace rawrcam::develop::rendered {
namespace {
struct Scratch {
    uint32_t histogram[766];
    float ceiling;
    int32_t lowQuarter, highQuarter;
    uint32_t requant[256];
    float linearSrgb[256];
};
static_assert(offsetof(Scratch, linearSrgb) == (766 + 3 + 256) * sizeof(uint32_t));
struct Push {
    uint32_t count, target, width, captureColor;
    float wideMax, margin, step, floor, cap, shoulderWidth, kneeBelow, chromaKnee, baseShare, baseExponent, offsetSdr,
        offsetHdr;
};
static_assert(sizeof(Push) == 16 * sizeof(uint32_t));
void check(VkResult result) {
    if (result != VK_SUCCESS) throw std::runtime_error("gain map fit setup: " + std::to_string(result));
}
void computeBarrier(VkCommandBuffer command, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess) {
    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command, srcStage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0,
                         nullptr);
}
}  // namespace

GainMapFitStage::GainMapFitStage(VkPhysicalDevice physical, VkDevice device) : objects_(device) {
    const VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    di.bindingCount = 3;
    di.pBindings = bindings;
    VkDescriptorSetLayout dsl;
    check(vkCreateDescriptorSetLayout(device, &di, nullptr, &dsl));
    objects_.adoptDescriptorSetLayout(dsl);
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    li.setLayoutCount = 1;
    li.pSetLayouts = &dsl;
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &range;
    check(vkCreatePipelineLayout(device, &li, nullptr, &layout_));
    objects_.adoptPipelineLayout(layout_);
    VkShaderModuleCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    si.codeSize = gainmap_fit_spv_size;
    si.pCode = reinterpret_cast<const uint32_t*>(gainmap_fit_spv);
    VkShaderModule module;
    check(vkCreateShaderModule(device, &si, nullptr, &module));
    objects_.adoptShaderModule(module);
    VkSpecializationMapEntry entry{0, 0, sizeof(uint32_t)};
    for (uint32_t pass = 0; pass < passes_.size(); ++pass) {
        VkSpecializationInfo spec{1, &entry, sizeof(pass), &pass};
        VkComputePipelineCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pi.layout = layout_;
        pi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    nullptr,
                    0,
                    VK_SHADER_STAGE_COMPUTE_BIT,
                    module,
                    "main",
                    &spec};
        check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pi, nullptr, &passes_[pass]));
        objects_.adoptPipeline(passes_[pass]);
    }
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    VkDescriptorPool pool;
    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
    objects_.adoptDescriptorPool(pool);
    VkDescriptorSetAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc.descriptorPool = pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &dsl;
    check(vkAllocateDescriptorSets(device, &alloc, &set_));

    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = sizeof(Scratch);
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    rawr::vk::DeviceObjects bufferOwner(device);
    check(vkCreateBuffer(device, &bi, nullptr, &scratch_));
    bufferOwner.adoptBuffer(scratch_);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, scratch_, &req);
    VkMemoryAllocateInfo mi{};
    mi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mi.allocationSize = req.size;
    mi.memoryTypeIndex = vulkan::findCoherentHostMemoryType(physical, req.memoryTypeBits);
    VkDeviceMemory memory;
    check(vkAllocateMemory(device, &mi, nullptr, &memory));
    objects_.adoptMemory(memory);
    objects_.append(std::move(bufferOwner));
    check(vkBindBufferMemory(device, scratch_, memory, 0));
    void* ptr = nullptr;
    check(vkMapMemory(device, memory, 0, sizeof(Scratch), 0, &ptr));
    mapped_ = ptr;
    auto* data = static_cast<Scratch*>(ptr);
    for (unsigned i = 0; i < 256; ++i) {
        const float c = float(i) / 255.f;
        data->linearSrgb[i] = c <= .04045f ? c / 12.92f : std::pow((c + .055f) / 1.055f, 2.4f);
    }
}
void GainMapFitStage::record(VkCommandBuffer cmd, VkImageView map, VkImageView base, uint32_t width, uint32_t height,
                             bool captureColor, const color::UltraHdrParams& params) {
    VkDescriptorImageInfo images[] = {{VK_NULL_HANDLE, map, VK_IMAGE_LAYOUT_GENERAL},
                                      {VK_NULL_HANDLE, base, VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorBufferInfo buffer{scratch_, 0, sizeof(Scratch)};
    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        auto& w = writes[i];
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set_;
        w.dstBinding = i;
        w.descriptorCount = 1;
        w.descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (i < 2)
            w.pImageInfo = &images[i];
        else
            w.pBufferInfo = &buffer;
    }
    vkUpdateDescriptorSets(objects_.device(), 3, writes, 0, nullptr);
    const uint32_t count = width * height;
    const Push push{count,
                    uint32_t(double(count) * .999),
                    width,
                    uint32_t(captureColor),
                    params.gainMapMaxLog2,
                    params.gainMapFitMargin,
                    params.gainMapFitStep,
                    params.gainMapFitFloor,
                    params.gainMapDisplayCap,
                    params.shoulderWidth,
                    params.shoulderKneeBelowMax,
                    params.chromaKnee,
                    params.baseShare,
                    params.baseExponent,
                    params.offsetSdr,
                    params.offsetHdr};
    vkCmdFillBuffer(cmd, scratch_, 0, offsetof(Scratch, linearSrgb), 0);
    computeBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set_, 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const uint32_t passCount = captureColor ? 5 : 3;
    for (uint32_t pass = 0; pass < passCount; ++pass) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, passes_[pass]);
        if (pass == 0)
            vkCmdDispatch(cmd, (count + 4095) / 4096, 1, 1);
        else if (pass == 2 || pass == 4)
            vkCmdDispatch(cmd, (width + 31) / 32, (height + 3) / 4, 1);
        else
            vkCmdDispatch(cmd, 1, 1, 1);
        if (pass + 1 < passCount) computeBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
        if (timestamps_)
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, timestamps_, firstTimestamp_ + pass);
    }
    VkMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr,
                         0, nullptr);
}
color::GainMapFitResult GainMapFitStage::result(bool captureColor) const {
    const auto& s = *static_cast<const Scratch*>(mapped_);
    return {s.ceiling, captureColor ? s.lowQuarter * .25f : 0.f, captureColor ? s.highQuarter * .25f : s.ceiling,
            captureColor};
}
}  // namespace rawrcam::develop::rendered
