#include "capture/BlockRemosaicGpu.h"

static_assert(rawr::raw_ingress::RawRemosaicker::kGainFieldFloats == rawrcam::imaging::QuadGainField::kFloats);

#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#include "vulkan/RawImportEvidence.h"

namespace rawrcam::capture {
namespace {
void check(VkResult r) {
    if (r != VK_SUCCESS) throw std::runtime_error("block_remosaic_vulkan_" + std::to_string(r));
}
}  // namespace
BlockRemosaicGpu::BlockRemosaicGpu(const vulkan::VulkanContext& vk, uint32_t w, uint32_t h, uint32_t strips)
    : vk_(vk), width_(w), height_(h), frameBytes_(size_t(w) * h * 2) {
    try {
        if (!w || !h || w % 2 || h % 2) throw std::runtime_error("block_remosaic_geometry");
        layoutPlain_ = StripLayout::make(h, strips);
        layoutConvert_ = StripLayout::make(h, strips, StripLayout::kConvertMargin);
        layout_ = layoutPlain_;
        windowHeight_ = std::max(layoutPlain_.window, layoutConvert_.window);
        windowRows_ = layoutPlain_.window;
        bytes_ = size_t(w) * windowHeight_ * 2;
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(vk_.physicalDevice(), &props);
        if (bytes_ > props.limits.maxStorageBufferRange || w > props.limits.maxImageDimension2D ||
            windowHeight_ > props.limits.maxImageDimension2D)
            throw std::runtime_error("block_remosaic_device_limit");
        for (uint32_t s = 0; s < kSlots; ++s) {
            allocateHostBuffer(bytes_,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               buffer_[s], memory_[s], mapped_[s]);
            output_[s] = rawr::vk::createOwnedImage(vk_.physicalDevice(), vk_.device(), w, windowHeight_,
                                                    VK_FORMAT_R16_UINT,
                                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        }
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.queueFamilyIndex = vk_.queueFamily();
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        check(vkCreateCommandPool(vk_.device(), &pi, nullptr, &pool_));
        VkCommandBufferAllocateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ci.commandPool = pool_;
        ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ci.commandBufferCount = kSlots;
        check(vkAllocateCommandBuffers(vk_.device(), &ci, command_));
        for (uint32_t s = 0; s < kSlots; ++s) {
            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            check(vkCreateFence(vk_.device(), &fi, nullptr, &fence_[s]));
        }
        remosaic_ = rawr::raw_ingress::RawRemosaicker::create(vk_.gpuContext(), vk_.remosaicPipelines());
    } catch (...) {
        destroy();
        throw;
    }
}
BlockRemosaicGpu::~BlockRemosaicGpu() { destroy(); }
void BlockRemosaicGpu::allocateHostBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkBuffer& buffer,
                                          VkDeviceMemory& memory, void*& mapped) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = usage;
    check(vkCreateBuffer(vk_.device(), &bi, nullptr, &buffer));
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(vk_.device(), buffer, &req);
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(vk_.physicalDevice(), &mem);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = UINT32_MAX;
    // The host reads the result back: cached memory reads at memcpy speed, uncached does not.
    constexpr VkMemoryPropertyFlags coherent = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (const VkMemoryPropertyFlags flags : {coherent | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, coherent})
        for (uint32_t i = 0; i < mem.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; ++i)
            if ((req.memoryTypeBits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & flags) == flags)
                ai.memoryTypeIndex = i;
    if (ai.memoryTypeIndex == UINT32_MAX) throw std::runtime_error("block_remosaic_memory_type");
    check(vkAllocateMemory(vk_.device(), &ai, nullptr, &memory));
    check(vkBindBufferMemory(vk_.device(), buffer, memory, 0));
    check(vkMapMemory(vk_.device(), memory, 0, bytes, 0, &mapped));
}
bool BlockRemosaicGpu::supports(uint32_t block, imaging::CfaRemosaicQuality quality) {
    using Q = imaging::CfaRemosaicQuality;
    if (block == 2u) return true;
    return block == 4u && (quality == Q::Fast || quality == Q::Standard);
}
bool BlockRemosaicGpu::prepareRun(uint32_t block, imaging::CfaRemosaicQuality quality, const imaging::QuadGainField* fit,
                                  bool& disparity, bool convert, const imaging::QuadGainField*& field) {
    field = fit && fit->active && block == 2 ? fit : nullptr;
    if (block != 2) disparity = false;
    // The thin-feature stage: quad Detail, 4-aligned frame (a window starts on a multiple of 8 rows, or is the frame).
    convert = convert && block == 2 && quality == imaging::CfaRemosaicQuality::Detail && width_ % 4 == 0 &&
              height_ % 4 == 0 && width_ >= 32 && height_ >= 32;
    layout_ = convert ? layoutConvert_ : layoutPlain_;
    windowRows_ = layout_.window;
    if (field) {
        fieldUpload_.assign(field->coef.begin(), field->coef.end());
        fieldUpload_.insert(fieldUpload_.end(), field->grid.begin(), field->grid.end());
    }
    return convert;
}
void BlockRemosaicGpu::run(std::vector<uint8_t>& pixels, uint32_t block, uint32_t order,
                           imaging::CfaRemosaicQuality quality, float black, const imaging::QuadGainField* fit,
                           bool disparity, bool convert) {
    if (pixels.size() != frameBytes_ || !supports(block, quality)) throw std::runtime_error("block_remosaic_invalid");
    const imaging::QuadGainField* field = nullptr;
    convert = prepareRun(block, quality, fit, disparity, convert, field);
    const float noiseSlope = fit ? fit->noiseSlope : 0.0f, noiseFloor = fit ? fit->noiseFloor : 0.0f;
    // Strips are written back only after their wait: until the first wait succeeds, `pixels` is untouched.
    bool written = false;
    uint8_t* const windows[kSlots] = {static_cast<uint8_t*>(mapped_[0]), static_cast<uint8_t*>(mapped_[1])};
    try {
        remosaicInStripsOverlapped(
            pixels, width_, height_, layout_, windows,
            [&](uint8_t*, uint32_t slot, uint32_t, uint32_t firstRow) {
                // The window is staged in the slot's buffer; the whole window image goes back into it.
                const WindowIo io{buffer_[slot], 0, VK_WHOLE_SIZE, width_ * 2, buffer_[slot], 0, 0, windowRows_};
                submitWindow(slot, block, order, quality, black, field, disparity, convert, noiseSlope, noiseFloor,
                             firstRow, io);
            },
            [&](uint32_t slot) {
                waitSlot(slot);
                written = true;
            });
    } catch (...) {
        waitAll();  // nothing may still read or write the windows
        if (!written) throw;
        throw PartialFailure("block_remosaic_strip_failed");
    }
}
void BlockRemosaicGpu::runImported(AHardwareBuffer* ahb, uint32_t rowStrideBytes, uint32_t resultSlot, uint32_t block,
                                   uint32_t order, imaging::CfaRemosaicQuality quality, float black,
                                   const imaging::QuadGainField* fit, bool disparity, bool convert) {
    if (!ahb || rowStrideBytes < width_ * 2 || rowStrideBytes % 4 || !supports(block, quality))
        throw std::runtime_error("block_remosaic_import_invalid");
    const auto getProperties = vk_.getAhbProperties();
    if (!getProperties) throw std::runtime_error("block_remosaic_import_unsupported");
    resultSlot %= kSlots;
    if (!result_[resultSlot])
        allocateHostBuffer(frameBytes_, VK_BUFFER_USAGE_TRANSFER_DST_BIT, result_[resultSlot],
                           resultMemory_[resultSlot], resultMapped_[resultSlot]);
    VkAndroidHardwareBufferFormatPropertiesANDROID fp{};
    fp.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID hp{};
    hp.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    hp.pNext = &fp;
    check(getProperties(vk_.device(), ahb, &hp));
    if (hp.memoryTypeBits == 0 || hp.allocationSize < VkDeviceSize(rowStrideBytes) * height_)
        throw std::runtime_error("block_remosaic_import_size");
    // Each strip reads its window at an offset into the camera buffer.
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(vk_.physicalDevice(), &props);
    const VkDeviceSize alignment = std::max<VkDeviceSize>(4, props.limits.minStorageBufferOffsetAlignment);
    VkBuffer imported = VK_NULL_HANDLE;
    VkDeviceMemory importedMemory = VK_NULL_HANDLE;
    const auto release = [&]() noexcept {
        waitAll();  // nothing may still read the camera buffer
        if (imported) vkDestroyBuffer(vk_.device(), imported, nullptr);
        if (importedMemory) vkFreeMemory(vk_.device(), importedMemory, nullptr);
    };
    try {
        // As ReducedRaw::submitImported (RawAhbImporter::ensureBufferImport, proven on the Adreno 840): a plain buffer
        // bound to the AHB's memory reads the camera data; one created with VkExternalMemoryBufferCreateInfo reads black.
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = hp.allocationSize;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(vk_.device(), &bi, nullptr, &imported));
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(vk_.device(), imported, &req);
        if (req.size > hp.allocationSize) throw std::runtime_error("block_remosaic_import_requirements");
        VkImportAndroidHardwareBufferInfoANDROID import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        import.buffer = ahb;
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.pNext = &import;
        dedicated.buffer = imported;
        VkMemoryAllocateInfo ma{};
        ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ma.pNext = &dedicated;
        ma.allocationSize = hp.allocationSize;
        ma.memoryTypeIndex = vulkan::findImportMemoryType(vk_.physicalDevice(), hp.memoryTypeBits, 0);
        check(vkAllocateMemory(vk_.device(), &ma, nullptr, &importedMemory));
        check(vkBindBufferMemory(vk_.device(), imported, importedMemory, 0));

        const imaging::QuadGainField* field = nullptr;
        convert = prepareRun(block, quality, fit, disparity, convert, field);
        const float noiseSlope = fit ? fit->noiseSlope : 0.0f, noiseFloor = fit ? fit->noiseFloor : 0.0f;
        const uint32_t strips = layout_.count(height_);
        const VkDeviceSize rowBytes = VkDeviceSize(width_) * 2;
        for (uint32_t i = 0; i < strips; ++i) {
            const uint32_t slot = i % kSlots;
            waitSlot(slot);  // the slot's image, command buffer and descriptors are free again
            const uint32_t start = layout_.windowStart(i, height_);
            const uint32_t coreStart = layout_.coreStart(i), coreEnd = layout_.coreEnd(i, height_);
            const VkDeviceSize sourceOffset = VkDeviceSize(start) * rowStrideBytes;
            if (sourceOffset % alignment) throw std::runtime_error("block_remosaic_import_alignment");
            // The window's rows only: a whole 50 MP buffer can exceed the device's storage buffer range.
            const VkDeviceSize sourceRange = VkDeviceSize(windowRows_) * rowStrideBytes;
            if (sourceRange > props.limits.maxStorageBufferRange)
                throw std::runtime_error("block_remosaic_import_range");
            const WindowIo io{imported,           sourceOffset,          sourceRange, rowStrideBytes,
                              result_[resultSlot], coreStart * rowBytes, coreStart - start, coreEnd - coreStart};
            submitWindow(slot, block, order, quality, black, field, disparity, convert, noiseSlope, noiseFloor, start,
                         io);
        }
        for (uint32_t s = 0; s < kSlots; ++s) waitSlot(s);
    } catch (...) {
        release();
        throw;
    }
    release();
}
void BlockRemosaicGpu::submitWindow(uint32_t slot, uint32_t block, uint32_t order, imaging::CfaRemosaicQuality quality,
                                    float black, const imaging::QuadGainField* field, bool disparity,
                                    bool convert, float noiseSlope, float noiseFloor, uint32_t firstRow,
                                    const WindowIo& io) {
    using Q = imaging::CfaRemosaicQuality;
    VkCommandBuffer command = command_[slot];
    check(vkResetCommandBuffer(command, 0));
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command, &bi));
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = output_[slot].image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
    rawr::raw_ingress::RawRemosaicker::Frame f;
    f.source = io.source;
    f.sourceOffset = io.sourceOffset;
    f.sourceRange = io.sourceRange;
    f.destination = output_[slot].view;
    f.width = width_;
    f.height = windowRows_;
    f.rowStrideBytes = io.rowStrideBytes;
    f.block = block;
    f.order = order;
    f.quality = quality == Q::Detail     ? rawr::raw_ingress::RawRemosaicker::Quality::Detail
                : quality == Q::High     ? rawr::raw_ingress::RawRemosaicker::Quality::High
                : quality == Q::Fast     ? rawr::raw_ingress::RawRemosaicker::Quality::Fast
                                         : rawr::raw_ingress::RawRemosaicker::Quality::Standard;
    f.blackLevel = black;
    if (field) {
        f.gainField = fieldUpload_.data();
        f.fieldRow0 = firstRow;
        f.fieldHeight = height_;
    }
    f.disparity = disparity;
    f.convert = convert;
    f.convertClip = std::max(black + 1.0f, 1020.0f);
    f.noiseSlope = noiseSlope;
    f.noiseFloor = noiseFloor;
    // The remosaicker's scratch is shared by both slots; its recorded barriers order them on the queue.
    remosaic_->record(command, slot, f);
    // The shader reads the source buffer only in its first (copy) pass, so the
    // Bayer result can go back into the same buffer.
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.bufferOffset = io.copyOffset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, static_cast<int32_t>(io.copyFirstRow), 0};
    region.imageExtent = {width_, io.copyRows, 1};
    vkCmdCopyImageToBuffer(command, output_[slot].image, VK_IMAGE_LAYOUT_GENERAL, io.copyTo, 1, &region);
    VkMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr,
                         0, nullptr);
    check(vkEndCommandBuffer(command));
    check(vkResetFences(vk_.device(), 1, &fence_[slot]));
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &command;
    {
        std::lock_guard<std::mutex> lock(vk_.mfSubmitMutex());
        check(vkQueueSubmit(vk_.multiframeQueue(), 1, &si, fence_[slot]));
    }
    pending_[slot] = true;
}
void BlockRemosaicGpu::waitSlot(uint32_t slot) {
    if (!pending_[slot]) return;
    const VkResult r = vkWaitForFences(vk_.device(), 1, &fence_[slot], VK_TRUE, UINT64_MAX);
    pending_[slot] = false;
    check(r);
}
void BlockRemosaicGpu::waitAll() noexcept {
    for (uint32_t s = 0; s < kSlots; ++s)
        if (pending_[s] && fence_[s]) {
            vkWaitForFences(vk_.device(), 1, &fence_[s], VK_TRUE, UINT64_MAX);
            pending_[s] = false;
        }
}
void BlockRemosaicGpu::destroy() noexcept {
    waitAll();
    remosaic_.reset();
    for (uint32_t s = 0; s < kSlots; ++s) {
        if (fence_[s]) vkDestroyFence(vk_.device(), fence_[s], nullptr);
        rawr::vk::destroyOwnedImage(vk_.device(), output_[s]);
        if (mapped_[s]) vkUnmapMemory(vk_.device(), memory_[s]);
        if (buffer_[s]) vkDestroyBuffer(vk_.device(), buffer_[s], nullptr);
        if (memory_[s]) vkFreeMemory(vk_.device(), memory_[s], nullptr);
        if (resultMapped_[s]) vkUnmapMemory(vk_.device(), resultMemory_[s]);
        if (result_[s]) vkDestroyBuffer(vk_.device(), result_[s], nullptr);
        if (resultMemory_[s]) vkFreeMemory(vk_.device(), resultMemory_[s], nullptr);
        fence_[s] = {};
        mapped_[s] = nullptr;
        buffer_[s] = {};
        memory_[s] = {};
        resultMapped_[s] = nullptr;
        result_[s] = {};
        resultMemory_[s] = {};
    }
    if (pool_) vkDestroyCommandPool(vk_.device(), pool_, nullptr);
    pool_ = {};
}
}  // namespace rawrcam::capture
