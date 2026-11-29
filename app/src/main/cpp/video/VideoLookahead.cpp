#include "video/VideoLookahead.h"
#include "vulkan/VulkanDispatch.h"

#include <android/log.h>

#include <stdexcept>
#include <string>

#include "video_lookahead_copy.h"

namespace rawrcam::video {
namespace {
void check(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(result));
}

uint32_t deviceLocalType(VkPhysicalDevice physical, uint32_t bits) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    throw std::runtime_error("lookahead: no memory type");
}

struct CopyPush {
    uint32_t width, height, sourceStridePixels, sourceIsBuffer;
};
}  // namespace

VideoLookahead::VideoLookahead(VkPhysicalDevice physical, VkDevice device, uint32_t rawWidth, uint32_t rawHeight,
                               uint32_t frames)
    : device_(device), rawWidth_(rawWidth), rawHeight_(rawHeight), frames_(frames) {
    if (rawWidth == 0 || rawHeight == 0 || frames == 0) throw std::runtime_error("lookahead: invalid geometry");
    stridePixels_ = (rawWidth + 1u) & ~1u;
    try {
        const uint32_t slotCount = frames + 1u;
        slots_.resize(slotCount);
        const VkDeviceSize bytes = VkDeviceSize(stridePixels_) * rawHeight * sizeof(uint16_t);
        for (auto& slot : slots_) {
            VkBufferCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            info.size = bytes;
            info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            check(vkCreateBuffer(device, &info, nullptr, &slot.buffer), "lookahead buffer");
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(device, slot.buffer, &req);
            VkMemoryAllocateInfo alloc{};
            alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            alloc.allocationSize = req.size;
            alloc.memoryTypeIndex = deviceLocalType(physical, req.memoryTypeBits);
            check(vkAllocateMemory(device, &alloc, nullptr, &slot.memory), "lookahead memory");
            check(vkBindBufferMemory(device, slot.buffer, slot.memory, 0), "lookahead bind");
        }

        // 1x1 R16 storage image: the image binding when the source is a buffer.
        VkImageCreateInfo image{};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R16_UINT;
        image.extent = {1, 1, 1};
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_STORAGE_BIT;
        image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check(vkCreateImage(device, &image, nullptr, &dummyImage_), "lookahead dummy image");
        VkMemoryRequirements imageReq{};
        vkGetImageMemoryRequirements(device, dummyImage_, &imageReq);
        VkMemoryAllocateInfo imageAlloc{};
        imageAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        imageAlloc.allocationSize = imageReq.size;
        imageAlloc.memoryTypeIndex = deviceLocalType(physical, imageReq.memoryTypeBits);
        check(vkAllocateMemory(device, &imageAlloc, nullptr, &dummyMemory_), "lookahead dummy memory");
        check(vkBindImageMemory(device, dummyImage_, dummyMemory_, 0), "lookahead dummy bind");
        VkImageViewCreateInfo view{};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = dummyImage_;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R16_UINT;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device, &view, nullptr, &dummyView_), "lookahead dummy view");

        VkDescriptorSetLayoutBinding bindings[3]{};
        const VkDescriptorType types[3] = {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                           VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
        for (uint32_t i = 0; i < 3; ++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType = types[i];
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        layoutInfo.bindingCount = 3;
        layoutInfo.pBindings = bindings;
        check(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout_), "lookahead set layout");
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CopyPush)};
        VkPipelineLayoutCreateInfo pipelineLayout{};
        pipelineLayout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pipelineLayout.setLayoutCount = 1;
        pipelineLayout.pSetLayouts = &setLayout_;
        pipelineLayout.pushConstantRangeCount = 1;
        pipelineLayout.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &pipelineLayout, nullptr, &pipelineLayout_), "lookahead layout");

        VkShaderModuleCreateInfo module{};
        module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module.codeSize = video_lookahead_copy_spv_size;
        module.pCode = reinterpret_cast<const uint32_t*>(video_lookahead_copy_spv);
        VkShaderModule shader = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device, &module, nullptr, &shader), "lookahead shader");
        VkComputePipelineCreateInfo pipeline{};
        pipeline.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = shader;
        pipeline.stage.pName = "main";
        pipeline.layout = pipelineLayout_;
        const VkResult created = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipeline_);
        vkDestroyShaderModule(device, shader, nullptr);
        check(created, "lookahead pipeline");

        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, slotCount},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * slotCount}};
        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = slotCount;
        poolInfo.poolSizeCount = 2;
        poolInfo.pPoolSizes = sizes;
        check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool_), "lookahead pool");
        std::vector<VkDescriptorSetLayout> layouts(slotCount, setLayout_);
        std::vector<VkDescriptorSet> sets(slotCount);
        VkDescriptorSetAllocateInfo allocate{};
        allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocate.descriptorPool = pool_;
        allocate.descriptorSetCount = slotCount;
        allocate.pSetLayouts = layouts.data();
        check(vkAllocateDescriptorSets(device, &allocate, sets.data()), "lookahead sets");
        for (uint32_t i = 0; i < slotCount; ++i) slots_[i].set = sets[i];
        __android_log_print(ANDROID_LOG_INFO, "RawrStab", "LOOKAHEAD_READY frames=%u raw=%ux%u ringMB=%.0f", frames,
                            rawWidth, rawHeight, double(bytes) * slotCount / (1024.0 * 1024.0));
    } catch (...) {
        destroy();
        throw;
    }
}

VideoLookahead::~VideoLookahead() { destroy(); }

void VideoLookahead::destroy() noexcept {
    if (!device_) return;
    if (pool_) vkDestroyDescriptorPool(device_, pool_, nullptr);
    if (pipeline_) vkDestroyPipeline(device_, pipeline_, nullptr);
    if (pipelineLayout_) vkDestroyPipelineLayout(device_, pipelineLayout_, nullptr);
    if (setLayout_) vkDestroyDescriptorSetLayout(device_, setLayout_, nullptr);
    if (dummyView_) vkDestroyImageView(device_, dummyView_, nullptr);
    if (dummyImage_) vkDestroyImage(device_, dummyImage_, nullptr);
    if (dummyMemory_) vkFreeMemory(device_, dummyMemory_, nullptr);
    for (auto& slot : slots_) {
        if (slot.buffer) vkDestroyBuffer(device_, slot.buffer, nullptr);
        if (slot.memory) vkFreeMemory(device_, slot.memory, nullptr);
    }
    slots_.clear();
    pool_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    dummyView_ = VK_NULL_HANDLE;
    dummyImage_ = VK_NULL_HANDLE;
    dummyMemory_ = VK_NULL_HANDLE;
}

const VideoLookahead::Delayed* VideoLookahead::push(VkCommandBuffer command, const VideoDemosaic::Frame& frame,
                                                    Delayed meta) {
    const bool sourceIsBuffer = frame.rawBuffer != VK_NULL_HANDLE && frame.rawStridePixels >= rawWidth_;
    if (!sourceIsBuffer && !frame.rawView) throw std::runtime_error("lookahead: frame has no RAW source");
    Slot& slot = slots_[head_];

    lastPushInitializedDummy_ = !dummyInitialized_;
    if (!dummyInitialized_) {
        VkImageMemoryBarrier toGeneral{};
        toGeneral.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toGeneral.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGeneral.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toGeneral.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGeneral.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGeneral.image = dummyImage_;
        toGeneral.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toGeneral);
        dummyInitialized_ = true;
    }

    // The slot was last read by the previous frame's render (it was then the oldest) and last written by the copy
    // N + 1 frames ago: both must be done before this copy overwrites it (read and write before write).
    VkMemoryBarrier reuse{};
    reuse.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    reuse.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    reuse.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                         &reuse, 0, nullptr, 0, nullptr);
    if (sourceIsBuffer) {
        // The camera buffer was written outside this queue's view (camera, CPU upload or unpack): make it visible.
        VkBufferMemoryBarrier visible{};
        visible.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        visible.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        visible.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        visible.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        visible.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        visible.buffer = frame.rawBuffer;
        visible.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 1, &visible, 0, nullptr);
    }

    VkDescriptorImageInfo imageInfo{VK_NULL_HANDLE, sourceIsBuffer ? dummyView_ : frame.rawView,
                                    VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo sourceInfo{sourceIsBuffer ? frame.rawBuffer : slot.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo destinationInfo{slot.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = slot.set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].pImageInfo = &imageInfo;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &sourceInfo;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[2].pBufferInfo = &destinationInfo;
    vkUpdateDescriptorSets(device_, 3, writes, 0, nullptr);

    const CopyPush params{rawWidth_, rawHeight_, sourceIsBuffer ? frame.rawStridePixels : 0u, sourceIsBuffer ? 1u : 0u};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &slot.set, 0, nullptr);
    vkCmdPushConstants(command, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    vkCmdDispatch(command, (stridePixels_ / 2u + 15u) / 16u, (rawHeight_ + 15u) / 16u, 1);

    // The copy must land before the render that reads the ring (frames_ submissions later on this queue; the
    // recorder's own RAW-buffer barrier covers it too, this one keeps the ring self-contained).
    VkMemoryBarrier written{};
    written.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                         &written, 0, nullptr, 0, nullptr);

    // Store the frame as the ring slot now holds it.
    meta.frame = frame;
    meta.frame.rawBuffer = slot.buffer;
    meta.frame.rawStridePixels = stridePixels_;
    if (frame.lensShading && frame.lensShadingCount > 0) {
        meta.lensShading.assign(frame.lensShading, frame.lensShading + frame.lensShadingCount);
    } else {
        meta.lensShading.clear();
    }
    slot.meta = std::move(meta);
    slot.meta.frame.lensShading = slot.meta.lensShading.empty() ? nullptr : slot.meta.lensShading.data();
    slot.meta.frame.lensShadingCount = slot.meta.lensShading.size();
    slot.written = true;

    head_ = (head_ + 1u) % uint32_t(slots_.size());
    lastPushIncremented_ = count_ < slots_.size();
    if (lastPushIncremented_) ++count_;
    if (count_ <= frames_) return nullptr;
    // Oldest buffered frame: frames_ pushes ago. head_ now points at it (the ring holds frames_ + 1 slots).
    Slot& due = slots_[head_];
    return due.written ? &due.meta : nullptr;
}

void VideoLookahead::rollback() noexcept {
    if (slots_.empty()) return;
    head_ = (head_ + uint32_t(slots_.size()) - 1u) % uint32_t(slots_.size());
    slots_[head_].written = false;  // its previous content (rendered already) is gone too
    if (lastPushIncremented_ && count_ > 0) --count_;
    // A full ring keeps its count: the next push rewrites this slot and finds the same frame due again (its slot is
    // untouched), so that frame is still encoded; only the failed frame itself is lost.
    if (lastPushInitializedDummy_) dummyInitialized_ = false;
    lastPushIncremented_ = false;
    lastPushInitializedDummy_ = false;
}

}  // namespace rawrcam::video
