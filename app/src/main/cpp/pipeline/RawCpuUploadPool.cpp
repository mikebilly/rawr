#include "pipeline/RawCpuUploadPool.h"

#include <android/log.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <string>

#include "imaging/Raw16CpuSnapshot.h"
#include "imaging/LoficGrab.h"
#include "imaging/LoficViewfinderMerge.h"
#include "imaging/RawPixelSource.h"
#include "tonemap/TonemapMath.h"
#include "vulkan/Synchronization.h"

namespace rawrcam::pipeline {
namespace {
void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
}
uint32_t hostVisibleType(VkPhysicalDevice physical, uint32_t bits) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical, &mp);
    constexpr VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    throw std::runtime_error("RAW CPU upload: no host-visible coherent memory type");
}
constexpr uint32_t kParityRows = 32;
uint32_t parityOrigin(uint32_t index, uint32_t height) { return index == 0 ? 0u : (height / 2u) & ~1u; }
}  // namespace

static_assert(rawr::raw_ingress::Raw10Unpacker::kSlots == rawrcam::imaging::kRealtimeFramesInFlight,
              "RAW10 unpacker descriptor slots must match the realtime frame slots");

RawCpuUploadPool::~RawCpuUploadPool() { destroy(); }

void RawCpuUploadPool::initialize(VkPhysicalDevice physical, VkDevice device, uint32_t queueFamily) noexcept {
    if (device != device_) {
        destroy();
        unpacker_.reset();
        remosaicker_.reset();
    }
    physical_ = physical;
    device_ = device;
    queueFamily_ = queueFamily;
}

void RawCpuUploadPool::configure(uint32_t width, uint32_t height) noexcept {
    if (width == width_ && height == height_) return;
    destroy();
    width_ = width;
    height_ = height;
}

void RawCpuUploadPool::configureRemosaic(uint32_t block, uint32_t order, uint32_t quality, float black) noexcept {
    remosaicBlock_ = block == 2u || block == 4u ? block : 1u;
    remosaicOrder_ = order & 3u;
    // Fast 0, Standard 1, Detail 3 (quad only; the remosaicker rejects it for other blocks, so fall back).
    remosaicQuality_ = quality == 0u ? 0u : (quality == 3u && remosaicBlock_ == 2u ? 3u : 1u);
    remosaicBlack_ = black;
}

void RawCpuUploadPool::applyRemosaic(rawrcam::vulkan::ImportedRaw& raw, bool sourceRaw10) {
    raw.remosaicker = nullptr;
    raw.cfaBlock = 1;
    if (remosaicBlock_ <= 1u) return;
    if (!remosaicker_) remosaicker_ = rawr::raw_ingress::RawRemosaicker::create({physical_, device_, queueFamily_});
    raw.remosaicker = remosaicker_.get();
    raw.cfaBlock = remosaicBlock_;
    raw.cfaOrder = remosaicOrder_;
    raw.cfaQuality = remosaicQuality_;
    raw.cfaBlack = remosaicBlack_;
    raw.sourceRaw10 = sourceRaw10;
    raw.unpacker = nullptr;
}

void RawCpuUploadPool::destroy() noexcept {
    for (auto& slot : slots_) release(slot);
    releaseParity();
    // Their descriptor sets reference slot images and camera buffers.
    unpacker_.reset();
    remosaicker_.reset();
}

void RawCpuUploadPool::releaseShort(Slot& slot) noexcept {
    if (!device_) return;
    if (slot.shortMapped) vkUnmapMemory(device_, slot.shortMemory);
    if (slot.shortBuffer) vkDestroyBuffer(device_, slot.shortBuffer, nullptr);
    if (slot.shortMemory) vkFreeMemory(device_, slot.shortMemory, nullptr);
    slot.shortMapped = nullptr;
    slot.shortBuffer = VK_NULL_HANDLE;
    slot.shortMemory = VK_NULL_HANDLE;
    slot.shortCapacity = 0;
}

void RawCpuUploadPool::release(Slot& slot) noexcept {
    if (!device_) return;
    releaseShort(slot);
    if (slot.mapped) vkUnmapMemory(device_, slot.bufferMemory);
    if (slot.buffer) vkDestroyBuffer(device_, slot.buffer, nullptr);
    if (slot.bufferMemory) vkFreeMemory(device_, slot.bufferMemory, nullptr);
    rawrcam::vulkan::destroyOwnedImage(device_, slot.image);
    slot = Slot{};
}

void RawCpuUploadPool::allocateImage(Slot& slot) {
    if (slot.image.image) return;
    slot.image = rawrcam::vulkan::createOwnedImage(physical_, device_, width_, height_, VK_FORMAT_R16_UINT,
                                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT);
}

void RawCpuUploadPool::allocateBuffer(Slot& slot) {
    allocateImage(slot);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width_) * height_ * sizeof(uint16_t);
    try {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vkCheck(vkCreateBuffer(device_, &bi, nullptr, &slot.buffer), "RAW CPU upload buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, slot.buffer, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = hostVisibleType(physical_, req.memoryTypeBits);
        vkCheck(vkAllocateMemory(device_, &ai, nullptr, &slot.bufferMemory), "RAW CPU upload memory");
        vkCheck(vkBindBufferMemory(device_, slot.buffer, slot.bufferMemory, 0), "RAW CPU upload bind");
        vkCheck(vkMapMemory(device_, slot.bufferMemory, 0, VK_WHOLE_SIZE, 0, &slot.mapped), "RAW CPU upload map");
    } catch (...) {
        release(slot);
        throw;
    }
    slot.raw = {};
    slot.raw.cpuUploaded = true;
    slot.raw.image = slot.image.image;
    slot.raw.memory = slot.image.memory;
    slot.raw.view = slot.image.view;
    slot.raw.importBuffer = slot.buffer;
    slot.raw.importBufferStridePixels = width_;
    slot.raw.importBufferAvailable = true;
    slot.raw.importBufferAttempted = true;
}

rawrcam::vulkan::ImportedRaw& RawCpuUploadPool::upload(uint32_t slotIndex, AImage* image, AHardwareBuffer* ahb,
                                                       int acquireFenceFd) {
    if (!device_ || slotIndex >= slots_.size() || !width_ || !height_)
        throw std::runtime_error("RAW CPU upload: pool not configured");
    if (!image || !ahb) throw std::runtime_error("RAW CPU upload: missing camera image");
    Slot& slot = slots_[slotIndex];
    if (!slot.buffer) allocateBuffer(slot);

    auto format = rawrcam::imaging::rawPixelFormatOf(image);
    int32_t rowStride = 0;
    if (!format || AImage_getPlaneRowStride(image, 0, &rowStride) != AMEDIA_OK || rowStride <= 0)
        throw std::runtime_error("RAW CPU upload: unsupported camera image layout");
    if (packed14_ && *format == rawrcam::imaging::RawPixelFormat::Raw16) {
        // The LOFIC Long ignores the plane's row stride: its rows are packed back to back.
        format = rawrcam::imaging::RawPixelFormat::Raw14Packed;
        rowStride = int32_t(rawrcam::imaging::minimumRowBytes(*format, width_));
    }
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahb, &desc);
    if (desc.width != width_ || desc.height != height_)
        throw std::runtime_error("RAW CPU upload: frame dimensions do not match configured RAW geometry");
    if (!(desc.usage & AHARDWAREBUFFER_USAGE_CPU_READ_MASK))
        throw std::runtime_error("RAW CPU upload: camera reader is not CPU-readable");

    const int fence = acquireFenceFd >= 0 ? dup(acquireFenceFd) : -1;
    void* address = nullptr;
    const int lockResult = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, fence, nullptr, &address);
    if (lockResult != 0 || !address)
        throw std::runtime_error("RAW CPU upload: AHB lock failed status=" + std::to_string(lockResult));
    const rawrcam::imaging::RawPixelSource source{static_cast<const uint8_t*>(address), *format, width_, height_,
                                                  static_cast<size_t>(rowStride)};
    // The LOFIC photo's Long is taken in RawFrameIngress, from every frame (this upload drops frames under load).
    if (packed14_ && (loficLogCounter_++ % 90u) == 0u) {
        const uint32_t filled = rawrcam::imaging::filledRows(static_cast<const uint8_t*>(address),
                                                             static_cast<size_t>(rowStride), height_);
        rawrcam::imaging::LoficGrab::instance().noteRows(filled);
        const uint32_t filledAtPlaneStride =
            rawrcam::imaging::filledRows(static_cast<const uint8_t*>(address), size_t(width_) * 2u, height_);
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                            "LOFIC_LONG_ROWS filled=%u of %u rowBytes=%d planeStrideRowsFilled=%u bufferStride=%u",
                            filled, height_, rowStride, filledAtPlaneStride, desc.stride);
    }
    const bool copied = rawrcam::imaging::copyRawToPackedRaw16(source, static_cast<uint16_t*>(slot.mapped));
    int releaseFence = -1;
    AHardwareBuffer_unlock(ahb, &releaseFence);
    if (releaseFence >= 0) close(releaseFence);
    if (!copied) throw std::runtime_error("RAW CPU upload: invalid source stride");

    slot.raw.ahb = ahb;
    slot.raw.desc = desc;
    applyRemosaic(slot.raw, false);
    slot.raw.unpackSlot = slotIndex;
    // Consumers must read the remosaiced image, never the uploaded block mosaic.
    slot.raw.importBufferAvailable = slot.raw.remosaicker == nullptr;
    return slot.raw;
}

rawrcam::vulkan::ImportedRaw& RawCpuUploadPool::gpuUnpack(uint32_t slotIndex,
                                                          const rawrcam::vulkan::ImportedRaw& camera, uint32_t bits,
                                                          int64_t timestampNs, float viewfinderGain) {
    if (!device_ || slotIndex >= slots_.size() || !width_ || !height_)
        throw std::runtime_error("RAW GPU unpack: pool not configured");
    if (!camera.gpuUnpack || !camera.importBufferAvailable || !camera.importBuffer)
        throw std::runtime_error("RAW GPU unpack: camera buffer not imported");
    if (camera.desc.width != width_ || camera.desc.height != height_)
        throw std::runtime_error("RAW GPU unpack: frame dimensions do not match configured RAW geometry");
    if (!unpacker_) unpacker_ = rawr::raw_ingress::Raw10Unpacker::create({physical_, device_, queueFamily_});
    Slot& slot = slots_[slotIndex];
    allocateImage(slot);
    auto& raw = slot.gpuRaw;
    raw = {};
    raw.ahb = camera.ahb;
    raw.desc = camera.desc;
    raw.image = slot.image.image;
    raw.memory = slot.image.memory;
    raw.view = slot.image.view;
    // Consumers read the unpacked image; the packed buffer is not RAW16.
    raw.importBufferAvailable = false;
    raw.importBufferAttempted = true;
    raw.gpuUnpack = true;
    raw.rowStrideBytes = camera.rowStrideBytes;
    raw.unpackSource = camera.importBuffer;
    raw.unpacker = unpacker_.get();
    raw.unpackSlot = slotIndex;
    raw.unpackBits = bits;
    // Rawr 17U fork, LOFIC viewfinder (phase 2): the Short of this frame (or the nearest within 70 ms) goes to this
    // slot's buffer; the unpack merges it into the Long's highlights.
    // A frame under the parity probe is left as the Long alone, so it can be compared with the CPU's unpack.
    const bool parityFrame = parity_.armed && !parity_.recorded && parity_.slot == slotIndex;
    if (bits == 14u && !parityFrame && rawrcam::imaging::LoficGrab::viewfinderMergeEnabled()) {
        auto& grab = rawrcam::imaging::LoficGrab::instance();
        const int32_t iso = grab.viewfinderIso();
        const float k = 207.0f * std::min(float(iso > 0 ? iso : 50) / 50.0f, 15.94f);
        const auto range = rawrcam::imaging::loficViewfinderRange(k, viewfinderGain, tonemap::kMaxAePostGain);
        const auto t0 = std::chrono::steady_clock::now();
        bool merged = false;
        try {
            const auto keep = [&](const uint8_t* s, size_t rowBytes, uint32_t rows) {
                const VkDeviceSize bytes = VkDeviceSize(rowBytes) * rows;
                if (bytes > slot.shortCapacity) {
                    releaseShort(slot);
                    VkBufferCreateInfo bi{};
                    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                    bi.size = bytes;
                    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                    vkCheck(vkCreateBuffer(device_, &bi, nullptr, &slot.shortBuffer), "LOFIC Short buffer");
                    VkMemoryRequirements req{};
                    vkGetBufferMemoryRequirements(device_, slot.shortBuffer, &req);
                    VkMemoryAllocateInfo ai{};
                    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    ai.allocationSize = req.size;
                    ai.memoryTypeIndex = hostVisibleType(physical_, req.memoryTypeBits);
                    vkCheck(vkAllocateMemory(device_, &ai, nullptr, &slot.shortMemory), "LOFIC Short memory");
                    vkCheck(vkBindBufferMemory(device_, slot.shortBuffer, slot.shortMemory, 0), "LOFIC Short bind");
                    vkCheck(vkMapMemory(device_, slot.shortMemory, 0, VK_WHOLE_SIZE, 0, &slot.shortMapped),
                            "LOFIC Short map");
                    slot.shortCapacity = bytes;
                }
                std::memcpy(slot.shortMapped, s, size_t(bytes));
                raw.loficShortBuffer = slot.shortBuffer;
                raw.loficShortRowBytes = uint32_t(rowBytes);
                raw.loficShortRows = rows;
            };
            merged = range.merging() && grab.withViewfinderShort(timestampNs, keep);
        } catch (const std::exception& e) {
            releaseShort(slot);
            merged = false;
            raw.loficShortBuffer = VK_NULL_HANDLE;
            __android_log_print(ANDROID_LOG_WARN, "RawrCamNative", "LOFIC_VF_MERGE_FAILED %s", e.what());
        }
        if (merged && raw.loficShortBuffer) {
            raw.loficK = k;
            raw.loficHeadroom = range.headroom;
            raw.loficOutScale = range.outScale;
        } else {
            raw.loficShortBuffer = VK_NULL_HANDLE;
            if (range.merging()) ++loficMergeMissed_;  // no Short for this frame: shown as the Long alone
        }
        if ((loficMergeLogCounter_++ % 60u) == 0u) {
            __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                                "LOFIC_VF_MERGE gpu=1 merged=%d iso=%d k=%.0f gain=%.2f headroom=%.2f (%.2f EV) "
                                "outScale=%.3f missed=%u copyMs=%.1f",
                                merged ? 1 : 0, iso, double(k), double(viewfinderGain), double(range.headroom),
                                double(std::log2(std::max(range.headroom, 1.0f))), double(range.outScale),
                                loficMergeMissed_,
                                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            loficMergeMissed_ = 0;
        }
    }
    applyRemosaic(raw, true);
    if (parity_.armed && !parity_.recorded && parity_.slot == slotIndex) {
        const VkBuffer source = camera.importBuffer;
        const VkImage image = raw.image;
        raw.afterUnpack = [this, source, image](VkCommandBuffer command) {
            if (parity_.recorded) return;
            parity_.recorded = true;
            VkImageMemoryBarrier toCopy{};
            toCopy.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toCopy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toCopy.oldLayout = toCopy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            toCopy.srcQueueFamilyIndex = toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toCopy.image = image;
            toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toCopy);
            const VkDeviceSize rowBytes = parity_.strideBytes;
            for (uint32_t i = 0; i < 2; ++i) {
                const uint32_t y = parityOrigin(i, height_);
                VkBufferCopy bc{VkDeviceSize(y) * rowBytes, VkDeviceSize(i) * kParityRows * rowBytes,
                                kParityRows * rowBytes};
                vkCmdCopyBuffer(command, source, parity_.packed, 1, &bc);
                VkBufferImageCopy ic{};
                ic.bufferOffset = VkDeviceSize(i) * kParityRows * width_ * 2u;
                ic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                ic.imageOffset = {0, int32_t(y), 0};
                ic.imageExtent = {width_, kParityRows, 1};
                vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_GENERAL, parity_.unpacked, 1, &ic);
            }
            VkMemoryBarrier toHost{};
            toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0,
                                 nullptr, 0, nullptr);
        };
    }
    return raw;
}

void RawCpuUploadPool::releaseParity() noexcept {
    if (device_) {
        if (parity_.packedMapped) vkUnmapMemory(device_, parity_.packedMemory);
        if (parity_.unpackedMapped) vkUnmapMemory(device_, parity_.unpackedMemory);
        if (parity_.packed) vkDestroyBuffer(device_, parity_.packed, nullptr);
        if (parity_.unpacked) vkDestroyBuffer(device_, parity_.unpacked, nullptr);
        if (parity_.packedMemory) vkFreeMemory(device_, parity_.packedMemory, nullptr);
        if (parity_.unpackedMemory) vkFreeMemory(device_, parity_.unpackedMemory, nullptr);
    }
    parity_ = Parity{};
}

void RawCpuUploadPool::armRaw10Parity(uint32_t slotIndex, AImage* image, AHardwareBuffer* ahb, int acquireFenceFd,
                                      uint32_t bits, uint32_t rowStrideBytes) {
    int32_t rowStride = int32_t(rowStrideBytes);
    if (!ahb) return;
    if (rowStride <= 0 && (!image || AImage_getPlaneRowStride(image, 0, &rowStride) != AMEDIA_OK || rowStride <= 0))
        return;
    const auto makeHost = [&](VkDeviceSize bytes, VkBuffer& buffer, VkDeviceMemory& memory, void*& mapped) {
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vkCheck(vkCreateBuffer(device_, &bi, nullptr, &buffer), "RAW10 parity buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device_, buffer, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = hostVisibleType(physical_, req.memoryTypeBits);
        vkCheck(vkAllocateMemory(device_, &ai, nullptr, &memory), "RAW10 parity memory");
        vkCheck(vkBindBufferMemory(device_, buffer, memory, 0), "RAW10 parity bind");
        vkCheck(vkMapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, &mapped), "RAW10 parity map");
    };
    try {
        releaseParity();
        parity_.strideBytes = static_cast<uint32_t>(rowStride);
        makeHost(VkDeviceSize(2) * kParityRows * parity_.strideBytes, parity_.packed, parity_.packedMemory,
                 parity_.packedMapped);
        makeHost(VkDeviceSize(2) * kParityRows * width_ * 2u, parity_.unpacked, parity_.unpackedMemory,
                 parity_.unpackedMapped);
        const int fence = acquireFenceFd >= 0 ? dup(acquireFenceFd) : -1;
        void* address = nullptr;
        if (AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, fence, nullptr, &address) != 0 || !address)
            throw std::runtime_error("lock");
        parity_.cpuPacked.resize(size_t(2) * kParityRows * parity_.strideBytes);
        for (uint32_t i = 0; i < 2; ++i)
            std::memcpy(parity_.cpuPacked.data() + size_t(i) * kParityRows * parity_.strideBytes,
                        static_cast<const uint8_t*>(address) + size_t(parityOrigin(i, height_)) * parity_.strideBytes,
                        size_t(kParityRows) * parity_.strideBytes);
        int releaseFence = -1;
        AHardwareBuffer_unlock(ahb, &releaseFence);
        if (releaseFence >= 0) close(releaseFence);
        parity_.armed = true;
        parity_.slot = slotIndex;
        parity_.bits = bits;
    } catch (...) {
        releaseParity();
    }
}

std::string RawCpuUploadPool::takeRaw10ParityReport(uint32_t slotIndex) {
    if (!parity_.armed || !parity_.recorded || parity_.slot != slotIndex) return {};
    const uint32_t stride = parity_.strideBytes;
    const auto* gpuPacked = static_cast<const uint8_t*>(parity_.packedMapped);
    const auto* gpuUnpacked = static_cast<const uint16_t*>(parity_.unpackedMapped);
    size_t packedDiff = 0, firstPacked = SIZE_MAX, unpackDiff = 0, firstUnpack = SIZE_MAX, cpuVsGpuBytes = 0;
    const bool raw14 = parity_.bits == 14u;
    const size_t rowBytes = size_t(width_) / 4u * (raw14 ? 7u : 5u);
    std::vector<uint16_t> expected(width_);
    // MIPI RAW14: four MSB bytes, then 24 bits with the four 6-bit LSBs (as imaging/RawPixelSource Raw14Packed).
    const auto unpackRow = [&](const uint8_t* row, uint16_t* dst) {
        if (!raw14) {
            rawrcam::imaging::unpackRaw10Row(row, width_, dst);
            return;
        }
        for (uint32_t x = 0; x + 3 < width_; x += 4) {
            const uint8_t* g = row + size_t(x / 4u) * 7u;
            const uint32_t lsb = uint32_t(g[4]) | (uint32_t(g[5]) << 8) | (uint32_t(g[6]) << 16);
            for (uint32_t i = 0; i < 4; ++i) dst[x + i] = uint16_t((uint32_t(g[i]) << 6) | ((lsb >> (6u * i)) & 63u));
        }
    };
    for (uint32_t r = 0; r < 2u * kParityRows; ++r) {
        const uint8_t* cpuRow = parity_.cpuPacked.data() + size_t(r) * stride;
        const uint8_t* gpuRow = gpuPacked + size_t(r) * stride;
        for (size_t b = 0; b < rowBytes; ++b)
            if (cpuRow[b] != gpuRow[b] && packedDiff++ == 0) firstPacked = size_t(r) * stride + b;
        // Unpack check against what the GPU itself read, so layout and
        // shader errors are told apart.
        unpackRow(gpuRow, expected.data());
        for (uint32_t x = 0; x < width_; ++x)
            if (gpuUnpacked[size_t(r) * width_ + x] != expected[x] && unpackDiff++ == 0)
                firstUnpack = size_t(r) * width_ + x;
        cpuVsGpuBytes += rowBytes;
    }
    std::ostringstream out;
    out << (raw14 ? "RAW14_PARITY stride=" : "RAW10_PARITY stride=") << stride << " rows=" << 2u * kParityRows << " packedBytesDiff=" << packedDiff << "/"
        << cpuVsGpuBytes;
    if (firstPacked != SIZE_MAX) {
        out << " firstPacked=(row" << firstPacked / stride << ",byte" << firstPacked % stride << ") cpu=";
        for (size_t i = firstPacked; i < std::min(firstPacked + 8, parity_.cpuPacked.size()); ++i)
            out << std::hex << int(parity_.cpuPacked[i]) << ' ';
        out << "gpu=";
        for (size_t i = firstPacked; i < std::min(firstPacked + 8, parity_.cpuPacked.size()); ++i)
            out << std::hex << int(gpuPacked[i]) << ' ';
        out << std::dec;
    }
    out << " unpackDiff=" << unpackDiff;
    if (firstUnpack != SIZE_MAX) out << " firstUnpack=(" << firstUnpack % width_ << "," << firstUnpack / width_ << ")";
    {
        // First row's mismatches as x:expected/got, to show the pattern.
        unpackRow(gpuPacked, expected.data());
        out << " row0:";
        uint32_t shown = 0;
        uint32_t byK[4] = {};
        for (uint32_t x = 0; x < width_; ++x)
            if (gpuUnpacked[x] != expected[x]) {
                ++byK[x % 4u];
                if (shown++ < 10) out << ' ' << x << ':' << expected[x] << '/' << gpuUnpacked[x];
            }
        out << " byK=" << byK[0] << ',' << byK[1] << ',' << byK[2] << ',' << byK[3];
    }
    if (raw14) {
        // The data itself: the mean of each column modulo 16, over the even and the odd rows (one CFA colour per
        // column parity in each), less the mean of the columns of the same parity. A column pattern of the sensor
        // or of the readout shows here whatever the unpack does.
        for (uint32_t parity = 0; parity < 2; ++parity) {
            double sum[16] = {};
            uint32_t count[16] = {};
            for (uint32_t r = parity; r < 2u * kParityRows; r += 2)
                for (uint32_t x = 0; x < width_; ++x) {
                    sum[x & 15u] += gpuUnpacked[size_t(r) * width_ + x];
                    ++count[x & 15u];
                }
            double mean[2] = {};
            for (uint32_t c = 0; c < 16; ++c) mean[c & 1u] += sum[c] / std::max(1u, count[c]) / 8.0;
            out << (parity ? " oddRows(mean " : " evenRows(mean ") << std::lround(mean[0]) << '/' << std::lround(mean[1])
                << "):";
            for (uint32_t c = 0; c < 16; ++c)
                out << ' ' << std::lround((sum[c] / std::max(1u, count[c]) - mean[c & 1u]) * 10.0) / 10.0;
        }
    }
    releaseParity();
    return out.str();
}

rawrcam::vulkan::ImportedRaw& RawCpuUploadPool::gpuCopy(uint32_t slotIndex, const rawrcam::vulkan::ImportedRaw& camera) {
    if (!device_ || slotIndex >= slots_.size() || !width_ || !height_)
        throw std::runtime_error("RAW GPU copy: pool not configured");
    if (!camera.gpuUnpack || !camera.importBufferAvailable || !camera.importBuffer)
        throw std::runtime_error("RAW GPU copy: camera buffer not imported");
    if (camera.desc.width != width_ || camera.desc.height != height_)
        throw std::runtime_error("RAW GPU copy: frame dimensions do not match configured RAW geometry");
    Slot& slot = slots_[slotIndex];
    allocateImage(slot);
    auto& raw = slot.gpuRaw;
    raw = {};
    raw.ahb = camera.ahb;
    raw.desc = camera.desc;
    raw.image = slot.image.image;
    raw.memory = slot.image.memory;
    raw.view = slot.image.view;
    // Consumers read the owned image, not the foreign camera buffer.
    raw.importBufferAvailable = false;
    raw.importBufferAttempted = true;
    raw.gpuUnpack = true;
    raw.rowStrideBytes = camera.rowStrideBytes;
    raw.unpackSource = camera.importBuffer;
    raw.unpackSlot = slotIndex;
    applyRemosaic(raw, false);
    return raw;
}

namespace {
void recordRemosaic(VkCommandBuffer command, const rawrcam::vulkan::ImportedRaw& raw, VkBuffer source,
                    uint32_t rowStrideBytes) {
    rawr::raw_ingress::RawRemosaicker::Frame f;
    f.source = source;
    f.destination = raw.view;
    f.width = raw.desc.width;
    f.height = raw.desc.height;
    f.rowStrideBytes = rowStrideBytes;
    f.raw10 = raw.sourceRaw10;
    f.block = raw.cfaBlock;
    f.order = raw.cfaOrder;
    f.quality = raw.cfaQuality == 0u   ? rawr::raw_ingress::RawRemosaicker::Quality::Fast
                : raw.cfaQuality == 3u ? rawr::raw_ingress::RawRemosaicker::Quality::Detail
                                       : rawr::raw_ingress::RawRemosaicker::Quality::Standard;
    f.blackLevel = raw.cfaBlack;
    raw.remosaicker->record(command, raw.unpackSlot, f);
}
}  // namespace

void acquireRawInputImage(VkCommandBuffer command, const rawrcam::vulkan::ImportedRaw& raw, uint32_t queueFamily,
                          VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    if (raw.gpuUnpack) {
        rawrcam::vulkan::acquireForeignBuffer(command, raw.unpackSource, queueFamily,
                                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
        VkImageMemoryBarrier toWrite{};
        toWrite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toWrite.srcAccessMask = 0;
        toWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toWrite.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toWrite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toWrite.image = raw.image;
        toWrite.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (raw.remosaicker) {
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &toWrite);
            recordRemosaic(command, raw, raw.unpackSource, raw.rowStrideBytes);
            VkImageMemoryBarrier toRead = toWrite;
            toRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toRead.dstAccessMask = dstAccess;
            toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1,
                                 &toRead);
            return;
        }
        if (!raw.unpacker) {
            // RAW16 buffer ingress: the rows are already R16, copy them in.
            toWrite.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &toWrite);
            VkBufferImageCopy region{};
            region.bufferRowLength = raw.rowStrideBytes / static_cast<uint32_t>(sizeof(uint16_t));
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {raw.desc.width, raw.desc.height, 1};
            vkCmdCopyBufferToImage(command, raw.unpackSource, raw.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            VkImageMemoryBarrier toRead = toWrite;
            toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toRead.dstAccessMask = dstAccess;
            toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1,
                                 &toRead);
            return;
        }
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toWrite);
        raw.unpacker->record(command, raw.unpackSlot, raw.unpackSource, raw.view, raw.desc.width, raw.desc.height,
                             raw.rowStrideBytes, raw.unpackBits,
                             {raw.loficShortBuffer, raw.loficShortRowBytes, raw.loficShortRows, raw.loficK,
                              raw.loficOutScale});
        if (raw.afterUnpack) raw.afterUnpack(command);
        VkImageMemoryBarrier toRead = toWrite;
        toRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toRead.dstAccessMask = dstAccess;
        toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage,
                             0, 0, nullptr, 0, nullptr, 1, &toRead);
        return;
    }
    if (!raw.cpuUploaded) {
        rawrcam::vulkan::acquireForeignImage(command, raw.image, queueFamily, dstStage, dstAccess);
        return;
    }
    // Fill the owned image from this frame's buffer. Contents are fully
    // replaced, so the previous layout can be discarded.
    if (raw.remosaicker) {
        VkImageMemoryBarrier toWrite{};
        toWrite.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toWrite.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toWrite.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toWrite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toWrite.image = raw.image;
        toWrite.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        // The host wrote the buffer before submission (coherent memory).
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &toWrite);
        recordRemosaic(command, raw, raw.importBuffer, raw.importBufferStridePixels * 2u);
        VkImageMemoryBarrier toRead = toWrite;
        toRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toRead.dstAccessMask = dstAccess;
        toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1,
                             &toRead);
        return;
    }
    VkImageMemoryBarrier toTransfer{};
    toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toTransfer.srcAccessMask = 0;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toTransfer.image = raw.image;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toTransfer);
    VkBufferImageCopy region{};
    region.bufferRowLength = raw.importBufferStridePixels;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {raw.desc.width, raw.desc.height, 1};
    vkCmdCopyBufferToImage(command, raw.importBuffer, raw.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    VkImageMemoryBarrier toRead = toTransfer;
    toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toRead.dstAccessMask = dstAccess;
    toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, 0, 0, nullptr, 0, nullptr, 1, &toRead);
}

void releaseRawInputImage(VkCommandBuffer command, const rawrcam::vulkan::ImportedRaw& raw, uint32_t queueFamily,
                          VkPipelineStageFlags srcStage, VkAccessFlags srcAccess) {
    // App-owned images stay with this queue; the slot fence guards reuse.
    // A GPU-unpacked frame hands the camera buffer back after the unpack read it.
    if (raw.gpuUnpack) {
        if (!raw.unpacker && !raw.remosaicker)
            rawrcam::vulkan::releaseForeignBuffer(command, raw.unpackSource, queueFamily,
                                                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        else
            rawrcam::vulkan::releaseForeignBuffer(command, raw.unpackSource, queueFamily,
                                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        return;
    }
    if (!raw.cpuUploaded) rawrcam::vulkan::releaseForeignImage(command, raw.image, queueFamily, srcStage, srcAccess);
}

}  // namespace rawrcam::pipeline
