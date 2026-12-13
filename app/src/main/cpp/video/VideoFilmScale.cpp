#include "video/VideoFilmScale.h"

#include <stdexcept>
#include <tuple>
#include <string>

#include "video_film_scale_8.h"
#include "video_film_scale_10.h"

namespace rawrcam::video {
namespace {
void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string("film scale: ") + what);
}
struct Push {
    uint32_t size[4];
    float detail[4];
};
static_assert(sizeof(Push) == 32, "film scale push constants");
}  // namespace

VideoFilmScale::VideoFilmScale(VkDevice device, bool tenBit) : device_(device) {
    try {
        std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
        for (uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo setInfo{};
        setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        setInfo.bindingCount = uint32_t(bindings.size());
        setInfo.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device_, &setInfo, nullptr, &setLayout_), "set layout");
        VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layoutInfo.setLayoutCount = 1;
        layoutInfo.pSetLayouts = &setLayout_;
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(device_, &layoutInfo, nullptr, &layout_), "pipeline layout");
        VkShaderModuleCreateInfo shaderInfo{};
        shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        shaderInfo.codeSize = tenBit ? video_film_scale_10_spv_size : video_film_scale_8_spv_size;
        shaderInfo.pCode = reinterpret_cast<const uint32_t*>(tenBit ? video_film_scale_10_spv : video_film_scale_8_spv);
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device_, &shaderInfo, nullptr, &module), "shader");
        VkComputePipelineCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = layout_;
        const VkResult made = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &pipeline_);
        vkDestroyShaderModule(device_, module, nullptr);
        check(made, "pipeline");
        VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, uint32_t(4 * sets_.size())};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = uint32_t(sets_.size());
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &size;
        check(vkCreateDescriptorPool(device_, &poolInfo, nullptr, &pool_), "pool");
        std::array<VkDescriptorSetLayout, std::tuple_size<decltype(sets_)>::value> layouts{};
        layouts.fill(setLayout_);
        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = pool_;
        allocInfo.descriptorSetCount = uint32_t(sets_.size());
        allocInfo.pSetLayouts = layouts.data();
        check(vkAllocateDescriptorSets(device_, &allocInfo, sets_.data()), "sets");
    } catch (...) {
        destroy();
        throw;
    }
}

VideoFilmScale::~VideoFilmScale() { destroy(); }

void VideoFilmScale::destroy() noexcept {
    if (pool_) vkDestroyDescriptorPool(device_, pool_, nullptr);
    if (pipeline_) vkDestroyPipeline(device_, pipeline_, nullptr);
    if (layout_) vkDestroyPipelineLayout(device_, layout_, nullptr);
    if (setLayout_) vkDestroyDescriptorSetLayout(device_, setLayout_, nullptr);
    pool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
}

void VideoFilmScale::bind(VkCommandBuffer command, uint32_t set, VkImageView fullInput, VkImageView halfInput,
                          VkImageView halfFilm, VkImageView fullFilm) {
    // Unused bindings in a pass still need a valid view: the pass's own images stand in.
    const std::array<VkImageView, 4> views{fullInput, halfInput, halfFilm ? halfFilm : halfInput,
                                           fullFilm ? fullFilm : fullInput};
    std::array<VkDescriptorImageInfo, 4> infos{};
    std::array<VkWriteDescriptorSet, 4> writes{};
    for (uint32_t i = 0; i < 4; ++i) {
        infos[i] = {VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = sets_[set];
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(device_, uint32_t(writes.size()), writes.data(), 0, nullptr);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &sets_[set], 0, nullptr);
}

void VideoFilmScale::dispatch(VkCommandBuffer command, uint32_t fullWidth, uint32_t fullHeight, uint32_t pass,
                              uint32_t reducedWidth, uint32_t reducedHeight) {
    const float reduction = filmReduction(fullWidth, fullHeight);
    const uint32_t halfWidth = reducedWidth ? reducedWidth : filmReduced(fullWidth, reduction);
    const uint32_t halfHeight = reducedHeight ? reducedHeight : filmReduced(fullHeight, reduction);
    // Detail exponent 1 (the full frame's luminance ratio as is, in linear light), ratio kept within 1/4..4.
    Push push{{fullWidth, fullHeight, halfWidth, halfHeight}, {1.0f, 0.25f, 4.0f, float(pass)}};
    vkCmdPushConstants(command, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const uint32_t w = pass ? fullWidth : halfWidth, h = pass ? fullHeight : halfHeight;
    vkCmdDispatch(command, (w + 15u) / 16u, (h + 15u) / 16u, 1);
}

void VideoFilmScale::recordDown(VkCommandBuffer command, uint32_t slot, VkImageView fullInput, VkImageView halfInput,
                                uint32_t fullWidth, uint32_t fullHeight, uint32_t reducedWidth,
                                uint32_t reducedHeight) {
    bind(command, 2 * slot, fullInput, halfInput, VK_NULL_HANDLE, VK_NULL_HANDLE);
    dispatch(command, fullWidth, fullHeight, 0, reducedWidth, reducedHeight);
}

void VideoFilmScale::recordUp(VkCommandBuffer command, uint32_t slot, VkImageView fullInput, VkImageView halfInput,
                              VkImageView halfFilm, VkImageView fullFilm, uint32_t fullWidth, uint32_t fullHeight,
                              uint32_t reducedWidth, uint32_t reducedHeight) {
    bind(command, 2 * slot + 1, fullInput, halfInput, halfFilm, fullFilm);
    dispatch(command, fullWidth, fullHeight, 1, reducedWidth, reducedHeight);
}

}  // namespace rawrcam::video
