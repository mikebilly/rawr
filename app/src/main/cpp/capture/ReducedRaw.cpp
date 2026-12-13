#include "capture/ReducedRaw.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include <vulkan/vulkan_android.h>

#include "capture/ReducedRawMetadata.h"
#include "diagnostics/timing/CaptureStageTimer.h"
#include "geometry/CfaPattern.h"
#include "vulkan/RawImportEvidence.h"
#include "vulkan/Synchronization.h"
namespace rawrcam::capture {
namespace {
void check(VkResult r) {
    if (r != VK_SUCCESS) throw std::runtime_error("reduced_raw_vulkan_" + std::to_string(r));
}
}  // namespace
ReducedRaw::ReducedRaw(const vulkan::VulkanContext& vk, const metadata::CameraContextMetadata& c, uint32_t w,
                       uint32_t h, uint32_t slots)
    : vk_(vk), width_(w), height_(h), bytes_(size_t(w) * h * 2) {
    const auto size = reducedRawSize(c, w, h);
    outWidth_ = size.width;
    outHeight_ = size.height;
    direct3x_ = reducedRawDirect3x(c);
    half_ = reducedRawHalf(c);
    try {
        initialize(slots);
        if (c.cfaBlock != 1) remosaic_ = rawr::raw_ingress::RawRemosaicker::create(vk_.gpuContext(), vk_.remosaicPipelines());
        // The Bayer bins, and the 4x4 mode's 25 MP resample.
        if (c.cfaBlock == 1 || c.photoReduced25) binner_ = rawr::raw_ingress::BayerBinner::create(vk_.gpuContext());
    } catch (...) {
        destroy();
        throw;
    }
}
ReducedRaw::~ReducedRaw() { destroy(); }
std::string ReducedRaw::deviceUnsupportedReason(const vulkan::VulkanContext& vk, uint32_t width, uint32_t height) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(vk.physicalDevice(), &props);
    if (size_t(width) * height * 2 > props.limits.maxStorageBufferRange) return "storage_buffer_range";
    if (width / 2 > props.limits.maxImageDimension2D || height / 2 > props.limits.maxImageDimension2D)
        return "image_dimension";
    return {};
}
void ReducedRaw::allocate(Buffer& b, size_t bytes, VkBufferUsageFlags usage) {
    VkBufferCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = bytes;
    ci.usage = usage;
    check(vkCreateBuffer(vk_.device(), &ci, nullptr, &b.buffer));
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(vk_.device(), b.buffer, &req);
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(vk_.physicalDevice(), &props);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = UINT32_MAX;
    constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
            ai.memoryTypeIndex = i;
            break;
        }
    if (ai.memoryTypeIndex == UINT32_MAX) throw std::runtime_error("reduced_raw_memory_type");
    check(vkAllocateMemory(vk_.device(), &ai, nullptr, &b.memory));
    check(vkBindBufferMemory(vk_.device(), b.buffer, b.memory, 0));
    check(vkMapMemory(vk_.device(), b.memory, 0, bytes, 0, &b.mapped));
}
void ReducedRaw::initialize(uint32_t count) {
    if (!width_ || !height_ || width_ % 8 || height_ % 8 || count < 1 || count > 2)
        throw std::runtime_error("reduced_raw_geometry");
    if (!deviceUnsupportedReason(vk_, width_, height_).empty()) throw std::runtime_error("reduced_raw_device_limit");
    VkCommandPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.queueFamilyIndex = vk_.queueFamily();
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    check(vkCreateCommandPool(vk_.device(), &pi, nullptr, &pool_));
    for (uint32_t i = 0; i < count; ++i) {
        auto& s = slots_[i];
        // The source upload buffer is made on first CPU use (ensureSource): a zero-copy burst never needs it.
        allocate(s.result, size_t(outWidth_) * outHeight_ * 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        s.output =
            rawr::vk::createOwnedImage(vk_.physicalDevice(), vk_.device(), outWidth_, outHeight_, VK_FORMAT_R16_UINT,
                                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        // Rawr 17U fork, "half": the full-size Bayer is copied into an image and resampled from there.
        if (half_)
            s.half = rawr::vk::createOwnedImage(vk_.physicalDevice(), vk_.device(), width_, height_, VK_FORMAT_R16_UINT,
                                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        // The 4x4 mode's 25 MP output is resampled from a half-size image; the Bayer bins write directly.
        else if (!direct3x_ && (outWidth_ != width_ / 2 || outHeight_ != height_ / 2))
            s.half = rawr::vk::createOwnedImage(vk_.physicalDevice(), vk_.device(), width_ / 2, height_ / 2,
                                                VK_FORMAT_R16_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool_;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(vk_.device(), &ai, &s.command));
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        check(vkCreateFence(vk_.device(), &fi, nullptr, &s.fence));
    }
}
void ReducedRaw::submit(uint32_t index, const std::vector<uint8_t>& pixels, const metadata::FrameMetadataSnapshot& m) {
    diagnostics::CaptureStageTimer timing("reduced_upload_and_submit", m.timestampNs, index);
    auto& s = slots_.at(index);
    if (pixels.size() != bytes_) throw std::runtime_error("reduced_raw_submit_invalid");
    const float limit = sourceCodeLimit(s, m);
    ensureSource(s);
    // Copy and validate in one pass; phase-fit integer statistics require bounded source codes.
    auto* out = static_cast<uint16_t*>(s.source.mapped);
    const auto* in = reinterpret_cast<const uint16_t*>(pixels.data());
    uint16_t maximum = 0;
    for (size_t i = 0; i < bytes_ / 2; ++i) {
        out[i] = in[i];
        maximum = std::max(maximum, in[i]);
    }
    if (maximum > limit) throw std::runtime_error("reduced_raw_source_code_out_of_range");
    record(s, index, m, s.source.buffer, width_ * 2, false);
}
uint16_t* ReducedRaw::uploadBuffer(uint32_t index) {
    auto& s = slots_.at(index);
    if (!s.command || s.pending) throw std::runtime_error("reduced_raw_upload_buffer_busy");
    ensureSource(s);
    return static_cast<uint16_t*>(s.source.mapped);
}
void ReducedRaw::submitUploaded(uint32_t index, const metadata::FrameMetadataSnapshot& m, uint16_t sourceMaximum) {
    diagnostics::CaptureStageTimer timing("reduced_submit_uploaded", m.timestampNs, index);
    auto& s = slots_.at(index);
    if (sourceMaximum > sourceCodeLimit(s, m)) throw std::runtime_error("reduced_raw_source_code_out_of_range");
    record(s, index, m, s.source.buffer, width_ * 2, false);
}
bool ReducedRaw::submitImported(uint32_t index, AHardwareBuffer* ahb, uint32_t rowStrideBytes,
                                const metadata::FrameMetadataSnapshot& m, std::string* error, bool raw10) {
    diagnostics::CaptureStageTimer timing("reduced_import_and_submit", m.timestampNs, index);
    auto& s = slots_.at(index);
    try {
        // RAW10 codes never exceed 1023, below both limits. A RAW16 code is not checked: the Bayer bin works in
        // float and clamps its result to the white level, so a stray high code cannot overflow anything.
        const float limit = sourceCodeLimit(s, m);
        if (raw10 && 1023.0f > limit) throw std::runtime_error("reduced_raw_source_code_out_of_range");
        // RAW10 goes to the 4x4 remosaic reduction, RAW16 to the Bayer bin; the other pairing takes the CPU paths.
        if (raw10 ? !readsRaw10InPlace() : !readsRaw16InPlace()) throw std::runtime_error("reduced_raw_import_mode");
        if (!ahb || rowStrideBytes < (raw10 ? width_ / 4 * 5 : width_ * 2) || (!raw10 && (rowStrideBytes & 1u)))
            throw std::runtime_error("reduced_raw_import_layout");
        const auto getProperties = vk_.getAhbProperties();
        if (!getProperties) throw std::runtime_error("reduced_raw_import_unsupported");
        VkAndroidHardwareBufferFormatPropertiesANDROID fp{};
        fp.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID hp{};
        hp.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        hp.pNext = &fp;
        check(getProperties(vk_.device(), ahb, &hp));
        if (hp.memoryTypeBits == 0 || hp.allocationSize < VkDeviceSize(rowStrideBytes) * height_)
            throw std::runtime_error("reduced_raw_import_size");
        // As RawAhbImporter::ensureBufferImport, proven on the Adreno 840: a plain buffer bound to the AHB's
        // memory reads the camera data; one created with VkExternalMemoryBufferCreateInfo reads it back black.
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = hp.allocationSize;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(vk_.device(), &bi, nullptr, &s.imported));
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(vk_.device(), s.imported, &req);
        if (req.size > hp.allocationSize) throw std::runtime_error("reduced_raw_import_requirements");
        VkImportAndroidHardwareBufferInfoANDROID import{};
        import.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        import.buffer = ahb;
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.pNext = &import;
        dedicated.buffer = s.imported;
        VkMemoryAllocateInfo ma{};
        ma.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ma.pNext = &dedicated;
        ma.allocationSize = hp.allocationSize;
        ma.memoryTypeIndex = vulkan::findImportMemoryType(vk_.physicalDevice(), hp.memoryTypeBits, 0);
        check(vkAllocateMemory(vk_.device(), &ma, nullptr, &s.importedMemory));
        check(vkBindBufferMemory(vk_.device(), s.imported, s.importedMemory, 0));
        record(s, index, m, s.imported, rowStrideBytes, raw10);
        return true;
    } catch (const std::exception& e) {
        if (!s.pending) releaseImport(s);
        if (error) *error = e.what();
        return false;
    }
}
void ReducedRaw::ensureSource(Slot& s) {
    // Storage reads (Hexadeca reduction), transfers into the bin's strip image.
    if (!s.source.buffer)
        allocate(s.source, bytes_, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
}
void ReducedRaw::releaseImport(Slot& s) noexcept {
    if (s.imported) vkDestroyBuffer(vk_.device(), s.imported, nullptr);
    if (s.importedMemory) vkFreeMemory(vk_.device(), s.importedMemory, nullptr);
    s.imported = VK_NULL_HANDLE;
    s.importedMemory = VK_NULL_HANDLE;
}
float ReducedRaw::sourceCodeLimit(const Slot& s, const metadata::FrameMetadataSnapshot& m) const {
    if (!s.command || s.pending || !m.cameraContext || !reducedRawRequested(*m.cameraContext))
        throw std::runtime_error("reduced_raw_submit_invalid");
    const auto& c = *m.cameraContext;
    // A frame whose levels are too deep for the fit still reduces, without it.
    const bool bayer = c.cfaBlock == 1;
    const bool fit = !bayer && c.photoPhaseFit && reducedRawFitFits(m.effectiveWhiteLevel);
    const float limit = fit ? kReducedRawMaxFitCode : kReducedRawMaxCode;
    if (!std::isfinite(m.effectiveWhiteLevel) || m.effectiveWhiteLevel <= 0 || m.effectiveWhiteLevel > limit)
        throw std::runtime_error("reduced_raw_unsupported_white_level");
    if (bayer == bool(remosaic_) || direct3x_ != reducedRawDirect3x(c) || half_ != reducedRawHalf(c) || reducedRawSize(c, width_, height_).width != outWidth_ ||
        reducedRawSize(c, width_, height_).height != outHeight_)
        throw std::runtime_error("reduced_raw_mode_changed");
    return limit;
}
void ReducedRaw::record(Slot& s, uint32_t index, const metadata::FrameMetadataSnapshot& m, VkBuffer source,
                        uint32_t rowStrideBytes, bool raw10) {
    const auto& c = *m.cameraContext;
    const bool bayer = c.cfaBlock == 1;
    const bool fit = !bayer && c.photoPhaseFit && reducedRawFitFits(m.effectiveWhiteLevel);
    check(vkResetCommandBuffer(s.command, 0));
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(s.command, &bi));
    if (half_) {
        // Rawr 17U fork, "half": the full-size Bayer (RAW16 rows) into an image, then the same-phase Catmull-Rom
        // resample straight to half its pixels (25 MP from 50 MP). Codes are kept (x1).
        VkImageMemoryBarrier h[2]{};
        for (auto& x : h) {
            x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            x.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            x.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        h[0].image = s.half.image;
        h[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        h[1].image = s.output.image;
        h[1].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 2, h);
        VkBufferImageCopy in{};
        in.bufferRowLength = rowStrideBytes / 2;
        in.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        in.imageExtent = {width_, height_, 1};
        vkCmdCopyBufferToImage(s.command, source, s.half.image, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        VkMemoryBarrier toResample{};
        toResample.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        toResample.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toResample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                             &toResample, 0, nullptr, 0, nullptr);
        binner_->resample(s.command, index,
                          {s.half.view, s.output.view, width_, height_, outWidth_, outHeight_,
                           std::min(65535.0f, m.effectiveWhiteLevel)});
    } else {
        const bool resample = bool(s.half.image);
        VkImageMemoryBarrier b[2]{};
        for (auto& x : b) {
            x.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            x.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            x.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            x.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            x.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        b[0].image = s.output.image;
        b[1].image = s.half.image;
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, resample ? 2 : 1, b);
        const VkImageView half = resample ? s.half.view : s.output.view;
        // A camera buffer read in place is taken from, and handed back to, the foreign queue (as the viewfinder's
        // GPU RAW10 ingress does).
        const bool camera = source == s.imported && s.imported != VK_NULL_HANDLE;
        if (camera)
            vulkan::acquireForeignBuffer(s.command, source, vk_.queueFamily(),
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        if (bayer) {
            rawr::raw_ingress::BayerBinner::Bin f;
            f.source = source;
            f.destination = half;
            f.width = width_;
            f.height = height_;
            f.rowStrideBytes = rowStrideBytes;
            // Black levels and colours in buffer phase order (2*(y&1)+(x&1)) for the frame's Bayer order.
            const auto black = geometry::reorderRggbByCode(m.blackLevelPhysicalRggb, c.rawPreviewCfa);
            static constexpr uint8_t kColours[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
            const uint32_t order = std::min<uint32_t>(c.rawPreviewCfa, 3);
            // Camera-neutral gains (green / channel); the frame's own colour gains when no neutral was read.
            const auto gains = reducedRawWhiteBalance(m);
            for (int i = 0; i < 4; ++i) {
                f.black[i] = black[i];
                f.wbGains[i] = gains[kColours[order][i]];
            }
            f.white = m.effectiveWhiteLevel;
            f.order = order;
            f.codeGain = 4.0f;   // the x4 code scale applyReducedRawMetadata records
            f.ratio = direct3x_ ? 3 : 2;
            binner_->bin(s.command, index, f);
        } else {
            rawr::raw_ingress::RawRemosaicker::Frame f;
            f.source = source;
            f.destination = half;
            f.width = width_;
            f.height = height_;
            f.rowStrideBytes = rowStrideBytes;
            f.raw10 = raw10;
            f.block = 4;
            f.order = c.rawPreviewCfa;
            f.quality = rawr::raw_ingress::RawRemosaicker::Quality::Detail;
            f.hexadecaToQuad = true;
            f.phaseFit = fit;
            f.blackLevel = (m.blackLevelPhysicalRggb[0] + m.blackLevelPhysicalRggb[1] + m.blackLevelPhysicalRggb[2] +
                            m.blackLevelPhysicalRggb[3]) *
                           .25f;
            remosaic_->record(s.command, index, f);
        }
        if (camera)
            vulkan::releaseForeignBuffer(s.command, source, vk_.queueFamily(), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         VK_ACCESS_SHADER_READ_BIT);
        if (resample) {
            VkMemoryBarrier toResample{};
            toResample.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            toResample.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toResample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                 &toResample, 0, nullptr, 0, nullptr);
            // Codes are x4 the source's (Hexadeca sums and the bin alike).
            binner_->resample(s.command, index,
                              {s.half.view, s.output.view, width_ / 2, height_ / 2, outWidth_, outHeight_,
                               std::min(65535.0f, m.effectiveWhiteLevel * 4.0f)});
        }
    }
    VkImageMemoryBarrier toCopy{};
    toCopy.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toCopy.oldLayout = toCopy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toCopy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toCopy.image = s.output.image;
    toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &toCopy);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {outWidth_, outHeight_, 1};
    vkCmdCopyImageToBuffer(s.command, s.output.image, VK_IMAGE_LAYOUT_GENERAL, s.result.buffer, 1, &region);
    VkMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr,
                         0, nullptr);
    check(vkEndCommandBuffer(s.command));
    check(vkResetFences(vk_.device(), 1, &s.fence));
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.command;
    {
        std::lock_guard<std::mutex> lock(vk_.mfSubmitMutex());
        check(vkQueueSubmit(vk_.multiframeQueue(), 1, &si, s.fence));
    }
    s.pending = true;
}
void ReducedRaw::collect(uint32_t index, std::vector<uint8_t>& pixels) {
    diagnostics::CaptureStageTimer timing("reduced_wait_and_readback", 0, index);
    auto& s = slots_.at(index);
    if (!s.pending) throw std::runtime_error("reduced_raw_collect_without_submit");
    check(vkWaitForFences(vk_.device(), 1, &s.fence, VK_TRUE, UINT64_MAX));
    pixels.resize(size_t(outWidth_) * outHeight_ * 2);
    std::memcpy(pixels.data(), s.result.mapped, pixels.size());
    releaseImport(s);
    s.pending = false;
}
void ReducedRaw::destroy() noexcept {
    for (auto& s : slots_)
        if (s.pending) vkWaitForFences(vk_.device(), 1, &s.fence, VK_TRUE, UINT64_MAX);
    for (auto& s : slots_) releaseImport(s);
    remosaic_.reset();
    binner_.reset();
    for (auto& s : slots_) {
        rawr::vk::destroyOwnedImage(vk_.device(), s.output);
        rawr::vk::destroyOwnedImage(vk_.device(), s.half);
        for (auto* b : {&s.source, &s.result}) {
            if (b->mapped) vkUnmapMemory(vk_.device(), b->memory);
            if (b->buffer) vkDestroyBuffer(vk_.device(), b->buffer, nullptr);
            if (b->memory) vkFreeMemory(vk_.device(), b->memory, nullptr);
        }
        if (s.fence) vkDestroyFence(vk_.device(), s.fence, nullptr);
    }
    if (pool_) vkDestroyCommandPool(vk_.device(), pool_, nullptr);
}
}  // namespace rawrcam::capture
