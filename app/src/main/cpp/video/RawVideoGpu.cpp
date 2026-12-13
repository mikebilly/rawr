// Rawr 17U fork: see RawVideoGpu.h.
#include "video/RawVideoGpu.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "raw_video_lj92_count.h"
#include "raw_video_lj92_emit.h"
#include "raw_video_lj92_scan.h"

namespace rawrcam::video {
namespace {
constexpr uint32_t kBlock = 1024;  // samples per workgroup (256 threads x 4), as in the shaders
constexpr uint32_t kTableWords = 34;
struct Push {
    uint32_t width, height, tileRows, tileCount, initial, blocksPerTile, wordsPerTile;
};
std::string vkError(const char* what, VkResult r) { return std::string(what) + " VkResult=" + std::to_string(r); }
}  // namespace

RawVideoGpu::~RawVideoGpu() { destroy(); }

bool RawVideoGpu::makeBuffer(Buffer& b, VkDeviceSize bytes, bool hostRead, std::string& why) {
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (VkResult r = vkCreateBuffer(dev_.device, &info, nullptr, &b.buffer); r != VK_SUCCESS) {
        why = vkError("vkCreateBuffer", r);
        return false;
    }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(dev_.device, b.buffer, &req);
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(dev_.physical, &props);
    // Read back on the CPU: cached memory where there is some (much faster to read); written by the CPU: coherent.
    const VkMemoryPropertyFlags wanted[] = {
        hostRead ? VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                 : VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT};
    uint32_t type = UINT32_MAX;
    for (VkMemoryPropertyFlags flags : wanted) {
        for (uint32_t i = 0; i < props.memoryTypeCount && type == UINT32_MAX; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) type = i;
        if (type != UINT32_MAX) break;
    }
    if (type == UINT32_MAX) {
        why = "no host-visible memory";
        return false;
    }
    b.coherent = (props.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type;
    if (VkResult r = vkAllocateMemory(dev_.device, &alloc, nullptr, &b.memory); r != VK_SUCCESS) {
        why = vkError("vkAllocateMemory", r);
        return false;
    }
    if (VkResult r = vkBindBufferMemory(dev_.device, b.buffer, b.memory, 0); r != VK_SUCCESS) {
        why = vkError("vkBindBufferMemory", r);
        return false;
    }
    if (VkResult r = vkMapMemory(dev_.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped); r != VK_SUCCESS) {
        why = vkError("vkMapMemory", r);
        return false;
    }
    b.bytes = bytes;
    return true;
}

bool RawVideoGpu::addInput(std::string& why) {
    const int n = inputCount();
    if (size_t(n) >= inputs_.size()) {
        why = "full";
        return false;
    }
    if (!makeBuffer(inputs_[size_t(n)], VkDeviceSize(width_) * rows_ * 2, false, why)) {
        destroyBuffer(inputs_[size_t(n)]);
        return false;
    }
    inputCount_.store(n + 1, std::memory_order_release);
    return true;
}

void RawVideoGpu::destroyBuffer(Buffer& b) {
    if (b.mapped) vkUnmapMemory(dev_.device, b.memory);
    if (b.buffer) vkDestroyBuffer(dev_.device, b.buffer, nullptr);
    if (b.memory) vkFreeMemory(dev_.device, b.memory, nullptr);
    b = {};
}

VkPipeline RawVideoGpu::makePipeline(const unsigned char* spv, size_t size, std::string& why) {
    VkShaderModuleCreateInfo moduleInfo{};
    moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    moduleInfo.codeSize = size;
    moduleInfo.pCode = reinterpret_cast<const uint32_t*>(spv);
    VkShaderModule module = VK_NULL_HANDLE;
    if (VkResult r = vkCreateShaderModule(dev_.device, &moduleInfo, nullptr, &module); r != VK_SUCCESS) {
        why = vkError("vkCreateShaderModule", r);
        return VK_NULL_HANDLE;
    }
    VkComputePipelineCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.layout = layout_;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult r = vkCreateComputePipelines(dev_.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    vkDestroyShaderModule(dev_.device, module, nullptr);
    if (r != VK_SUCCESS) {
        why = vkError("vkCreateComputePipelines", r);
        return VK_NULL_HANDLE;
    }
    return pipeline;
}

bool RawVideoGpu::init(const vulkan::ComputeDevice& device, uint32_t width, uint32_t rows, uint32_t tileRows,
                       int contexts, int inputs, std::string& why, int maxInputs) {
    destroy();
    if (!device.device || !device.queue || !device.queueMutex || width < 4 || rows == 0 || tileRows == 0) {
        why = "no device";
        return false;
    }
    dev_ = device;
    width_ = width;
    rows_ = rows;
    tileRows_ = tileRows;
    tileCount_ = (rows + tileRows - 1) / tileRows;
    const uint64_t samplesPerTile = uint64_t(width) * tileRows;
    blocksPerTile_ = uint32_t((samplesPerTile + kBlock - 1) / kBlock);
    // Worst case 31 bits a sample (16-bit code + 15 extra bits), plus a word for the straddle.
    wordsPerTile_ = uint32_t((samplesPerTile * 31 + 31) / 32 + 2);

    std::array<VkDescriptorSetLayoutBinding, 6> bindings{};
    for (uint32_t i = 0; i < bindings.size(); ++i)
        bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo setInfo{};
    setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    setInfo.bindingCount = uint32_t(bindings.size());
    setInfo.pBindings = bindings.data();
    if (VkResult r = vkCreateDescriptorSetLayout(dev_.device, &setInfo, nullptr, &setLayout_); r != VK_SUCCESS) {
        why = vkError("vkCreateDescriptorSetLayout", r);
        destroy();
        return false;
    }
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &setLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &push;
    if (VkResult r = vkCreatePipelineLayout(dev_.device, &layoutInfo, nullptr, &layout_); r != VK_SUCCESS) {
        why = vkError("vkCreatePipelineLayout", r);
        destroy();
        return false;
    }
    count_ = makePipeline(raw_video_lj92_count_spv, raw_video_lj92_count_spv_size, why);
    scan_ = count_ ? makePipeline(raw_video_lj92_scan_spv, raw_video_lj92_scan_spv_size, why) : VK_NULL_HANDLE;
    emit_ = scan_ ? makePipeline(raw_video_lj92_emit_spv, raw_video_lj92_emit_spv_size, why) : VK_NULL_HANDLE;
    if (!emit_) {
        destroy();
        return false;
    }
    VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, uint32_t(6 * contexts)};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = uint32_t(contexts);
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &poolSize;
    VkCommandPoolCreateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    commandInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    commandInfo.queueFamilyIndex = dev_.queueFamily;
    if (vkCreateDescriptorPool(dev_.device, &poolInfo, nullptr, &pool_) != VK_SUCCESS) {
        why = "descriptor pool";
        destroy();
        return false;
    }
    inputs_.resize(size_t(std::max({0, inputs, maxInputs})));
    for (int i = 0; i < inputs; ++i) {
        if (!makeBuffer(inputs_[size_t(i)], VkDeviceSize(width) * rows * 2, false, why)) {
            destroy();
            return false;
        }
        inputCount_.store(i + 1, std::memory_order_release);
    }
    contexts_.resize(size_t(contexts));
    for (Context& c : contexts_) {
        // Frames come in the input buffers when there are some; else each context gets its own copy of the frame.
        const bool ok = (!inputs_.empty() || makeBuffer(c.src, VkDeviceSize(width) * rows * 2, false, why)) &&
                        makeBuffer(c.tables, VkDeviceSize(tileCount_) * kTableWords * 4, false, why) &&
                        makeBuffer(c.blocks, VkDeviceSize(tileCount_) * blocksPerTile_ * 4, true, why) &&
                        makeBuffer(c.tileBits, VkDeviceSize(tileCount_) * 4, true, why) &&
                        makeBuffer(c.freq, VkDeviceSize(tileCount_) * 18 * 4, true, why) &&
                        makeBuffer(c.bits, VkDeviceSize(tileCount_) * wordsPerTile_ * 4, true, why);
        if (!ok) {
            destroy();
            return false;
        }
        VkDescriptorSetAllocateInfo setAlloc{};
        setAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        setAlloc.descriptorPool = pool_;
        setAlloc.descriptorSetCount = 1;
        setAlloc.pSetLayouts = &setLayout_;
        VkCommandBufferAllocateInfo cmdAlloc{};
        cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdAlloc.commandBufferCount = 1;
        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        const bool poolOk = vkCreateCommandPool(dev_.device, &commandInfo, nullptr, &c.commandPool) == VK_SUCCESS;
        cmdAlloc.commandPool = c.commandPool;
        if (!poolOk || vkAllocateDescriptorSets(dev_.device, &setAlloc, &c.set) != VK_SUCCESS ||
            vkAllocateCommandBuffers(dev_.device, &cmdAlloc, &c.command) != VK_SUCCESS ||
            vkCreateFence(dev_.device, &fenceInfo, nullptr, &c.fence) != VK_SUCCESS) {
            why = "descriptor set, command pool, command buffer or fence";
            destroy();
            return false;
        }
        const Buffer* buffers[6] = {inputs_.empty() ? &c.src : &inputs_[0], &c.tables, &c.blocks, &c.tileBits, &c.freq,
                                    &c.bits};
        std::array<VkDescriptorBufferInfo, 6> infos{};
        std::array<VkWriteDescriptorSet, 6> writes{};
        for (uint32_t i = 0; i < 6; ++i) {
            infos[i] = {buffers[i]->buffer, 0, VK_WHOLE_SIZE};
            writes[i] = VkWriteDescriptorSet{};
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = c.set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[i].pBufferInfo = &infos[i];
        }
        vkUpdateDescriptorSets(dev_.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    }
    ready_ = true;
    return true;
}

int RawVideoGpu::acquireContext() {
    std::unique_lock lock(mutex_);
    freeCv_.wait(lock, [&] {
        for (const Context& c : contexts_)
            if (!c.busy) return true;
        return false;
    });
    for (size_t i = 0; i < contexts_.size(); ++i)
        if (!contexts_[i].busy) {
            contexts_[i].busy = true;
            return int(i);
        }
    return -1;
}

std::optional<RawVideoGpu::FrameResult> RawVideoGpu::encode(const uint16_t* samples,
                                                           const std::vector<std::array<uint32_t, 34>>& tables,
                                                           std::string& why) {
    if (!ready_ || tables.size() != tileCount_ || !inputs_.empty()) {
        why = "not ready";
        return std::nullopt;
    }
    const int index = acquireContext();
    Context& c = contexts_[size_t(index)];
    std::memcpy(c.src.mapped, samples, size_t(width_) * rows_ * 2);
    if (!c.src.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = c.src.memory;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(dev_.device, 1, &range);
    }
    return run(index, c.src.buffer, tables, why);
}

std::optional<RawVideoGpu::FrameResult> RawVideoGpu::encodeInput(int input,
                                                                const std::vector<std::array<uint32_t, 34>>& tables,
                                                                std::string& why) {
    if (!ready_ || tables.size() != tileCount_ || input < 0 || input >= inputCount()) {
        why = "not ready";
        return std::nullopt;
    }
    const Buffer& in = inputs_[size_t(input)];
    if (!in.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = in.memory;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(dev_.device, 1, &range);
    }
    return run(acquireContext(), in.buffer, tables, why);
}

std::optional<RawVideoGpu::FrameResult> RawVideoGpu::run(int index, VkBuffer src,
                                                        const std::vector<std::array<uint32_t, 34>>& tables,
                                                        std::string& why) {
    Context& c = contexts_[size_t(index)];
    const auto t0 = std::chrono::steady_clock::now();
    // The frame's buffer at binding 0 (the context is idle: its set can change).
    VkDescriptorBufferInfo srcInfo{src, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet srcWrite{};
    srcWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    srcWrite.dstSet = c.set;
    srcWrite.dstBinding = 0;
    srcWrite.descriptorCount = 1;
    srcWrite.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    srcWrite.pBufferInfo = &srcInfo;
    vkUpdateDescriptorSets(dev_.device, 1, &srcWrite, 0, nullptr);
    for (uint32_t t = 0; t < tileCount_; ++t)
        std::memcpy(static_cast<uint32_t*>(c.tables.mapped) + size_t(t) * kTableWords, tables[t].data(), kTableWords * 4);
    if (!c.tables.coherent) {
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = c.tables.memory;
        range.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(dev_.device, 1, &range);
    }

    VkCommandBuffer cmd = c.command;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    vkCmdFillBuffer(cmd, c.bits.buffer, 0, VK_WHOLE_SIZE, 0);
    vkCmdFillBuffer(cmd, c.freq.buffer, 0, VK_WHOLE_SIZE, 0);
    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    const Push push{width_, rows_, tileRows_, tileCount_, 32768u, blocksPerTile_, wordsPerTile_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &c.set, 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    VkMemoryBarrier step{};
    step.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    step.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    step.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, count_);
    vkCmdDispatch(cmd, blocksPerTile_, tileCount_, 1);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &step, 0,
                         nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scan_);
    vkCmdDispatch(cmd, tileCount_, 1, 1);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &step, 0,
                         nullptr, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, emit_);
    vkCmdDispatch(cmd, blocksPerTile_, tileCount_, 1);
    VkMemoryBarrier toHost{};
    toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr,
                         0, nullptr);
    vkEndCommandBuffer(cmd);

    vkResetFences(dev_.device, 1, &c.fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    VkResult r;
    {
        std::lock_guard queueLock(*dev_.queueMutex);
        r = vkQueueSubmit(dev_.queue, 1, &submit, c.fence);
    }
    if (r == VK_SUCCESS) r = vkWaitForFences(dev_.device, 1, &c.fence, VK_TRUE, 2'000'000'000ULL);
    if (r != VK_SUCCESS) {
        why = vkError(r == VK_TIMEOUT ? "GPU frame timed out" : "vkQueueSubmit/vkWaitForFences", r);
        release(index);
        return std::nullopt;
    }
    if (!c.bits.coherent || !c.freq.coherent || !c.tileBits.coherent) {
        VkMappedMemoryRange ranges[3] = {
            {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, c.bits.memory, 0, VK_WHOLE_SIZE},
            {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, c.freq.memory, 0, VK_WHOLE_SIZE},
            {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, c.tileBits.memory, 0, VK_WHOLE_SIZE}};
        vkInvalidateMappedMemoryRanges(dev_.device, 3, ranges);
    }
    FrameResult out;
    out.context = index;
    out.tiles.resize(tileCount_);
    out.freq.resize(tileCount_);
    const auto* tileBits = static_cast<const uint32_t*>(c.tileBits.mapped);
    const auto* freq = static_cast<const uint32_t*>(c.freq.mapped);
    const auto* words = static_cast<const uint32_t*>(c.bits.mapped);
    for (uint32_t t = 0; t < tileCount_; ++t) {
        out.tiles[t] = {words + size_t(t) * wordsPerTile_, tileBits[t]};
        std::copy(freq + size_t(t) * 18, freq + size_t(t) * 18 + 17, out.freq[t].begin());
        out.maxValue = std::max(out.maxValue, freq[size_t(t) * 18 + 17]);
    }
    out.gpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out;
}

void RawVideoGpu::release(int context) {
    if (context < 0) return;
    std::lock_guard lock(mutex_);
    if (size_t(context) < contexts_.size()) contexts_[size_t(context)].busy = false;
    freeCv_.notify_all();
}

void RawVideoGpu::destroy() {
    if (!dev_.device) return;
    {
        // Frames in flight finish first (each encode waits for its fence before it returns).
        std::unique_lock lock(mutex_);
        freeCv_.wait(lock, [&] {
            for (const Context& c : contexts_)
                if (c.busy) return false;
            return true;
        });
        ready_ = false;
    }
    for (Context& c : contexts_) {
        if (c.fence) vkDestroyFence(dev_.device, c.fence, nullptr);
        if (c.commandPool) vkDestroyCommandPool(dev_.device, c.commandPool, nullptr);  // frees its command buffer
        destroyBuffer(c.src);
        destroyBuffer(c.tables);
        destroyBuffer(c.blocks);
        destroyBuffer(c.tileBits);
        destroyBuffer(c.freq);
        destroyBuffer(c.bits);
    }
    contexts_.clear();
    for (Buffer& b : inputs_) destroyBuffer(b);
    inputs_.clear();
    inputCount_.store(0, std::memory_order_release);
    if (pool_) vkDestroyDescriptorPool(dev_.device, pool_, nullptr);
    for (VkPipeline p : {count_, scan_, emit_})
        if (p) vkDestroyPipeline(dev_.device, p, nullptr);
    if (layout_) vkDestroyPipelineLayout(dev_.device, layout_, nullptr);
    if (setLayout_) vkDestroyDescriptorSetLayout(dev_.device, setLayout_, nullptr);
    pool_ = VK_NULL_HANDLE;
    count_ = scan_ = emit_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    dev_ = {};
}

}  // namespace rawrcam::video
