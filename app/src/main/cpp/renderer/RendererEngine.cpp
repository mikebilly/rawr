#include "color/FilmExposure.h"
#include "RendererEngine.h"
#include "capture_sharpening/CaptureSharpening.h"
#include "develop/demosaic/AmazeFastPolicy.h"
#include <android/log.h>
#include <sstream>
#include <iomanip>
#include <rcd/Balance.hpp>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <exception>
#include <mutex>
#include <atomic>
#include <amaze/Amaze.hpp>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dual/Pipeline.hpp>
#include <filesystem>
#include <map>
#include <quadfix/Pipeline.hpp>
#include "BayerTilePadding.h"
#include <raw_denoise/DenoisePipeline.hpp>
#include <rcd/Pipeline.hpp>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <vng4/Pipeline.hpp>

#include "LinearResample.h"
#include "image_scopes/image_scopes.h"
#include "color/ColorMath.h"
#include "raw_demosaic/EmbeddedShaders.hpp"
#include "vulkan/VulkanDispatch.h"
#include "vulkan/HostMemory.h"

namespace rawrcam::renderer {
namespace {
void vkOk(VkResult result) {
    if (result != VK_SUCCESS) throw std::runtime_error("Renderer GPU failure: " + std::to_string(result));
}
struct MappedFile {
    int fd = -1;
    size_t size = 0;
    void* data = MAP_FAILED;
    MappedFile(const std::string& path, size_t length, bool create) : size(length) {
        fd = ::open(path.c_str(), create ? O_RDWR | O_CREAT | O_TRUNC : O_RDONLY, 0600);
        if (fd < 0) throw std::runtime_error("Cannot open renderer cache");
        if (create && (posix_fallocate(fd, 0, off_t(size)) != 0 || ftruncate(fd, off_t(size)) != 0)) {
            close(fd);
            throw std::runtime_error("Not enough storage for renderer cache");
        }
        struct stat st{};
        if (fstat(fd, &st) || uint64_t(st.st_size) < size) {
            close(fd);
            throw std::runtime_error("Incomplete renderer cache");
        }
        data = mmap(nullptr, size, create ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            close(fd);
            throw std::runtime_error("Cannot map renderer cache");
        }
    }
    ~MappedFile() {
        if (data != MAP_FAILED) munmap(data, size);
        if (fd >= 0) close(fd);
    }
};
struct Commands {
    VkDevice device;
    VkQueue queue;
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fence{};
    explicit Commands(const vulkan::VulkanContext& v) : device(v.device()), queue(v.queue()) {
        try {
            VkCommandPoolCreateInfo p{};
            p.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            p.queueFamilyIndex = v.queueFamily();
            p.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            vkOk(vkCreateCommandPool(device, &p, nullptr, &pool));
            VkCommandBufferAllocateInfo a{};
            a.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            a.commandPool = pool;
            a.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            a.commandBufferCount = 1;
            vkOk(vkAllocateCommandBuffers(device, &a, &command));
            VkFenceCreateInfo f{};
            f.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            vkOk(vkCreateFence(device, &f, nullptr, &fence));
        } catch (...) {
            vkDestroyCommandPool(device, pool, nullptr);
            throw;
        }
    }
    ~Commands() {
        vkDestroyFence(device, fence, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
    }
    void begin() {
        vkOk(vkResetCommandBuffer(command, 0));
        VkCommandBufferBeginInfo b{};
        b.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        vkOk(vkBeginCommandBuffer(command, &b));
    }
    void submit() {
        vkOk(vkEndCommandBuffer(command));
        vkOk(vkResetFences(device, 1, &fence));
        VkSubmitInfo s{};
        s.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        s.commandBufferCount = 1;
        s.pCommandBuffers = &command;
        vkOk(vkQueueSubmit(queue, 1, &s, fence));
        vkOk(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
    }
};
struct Buffer {
    VkDevice device;
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    void* data = nullptr;
    bool coherent = true;
    Buffer(const vulkan::VulkanContext& v, size_t size, bool cpuReadback = false) : device(v.device()) {
        try {
            VkBufferCreateInfo b{};
            b.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            b.size = size;
            b.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            vkOk(vkCreateBuffer(device, &b, nullptr, &buffer));
            VkMemoryRequirements r{};
            vkGetBufferMemoryRequirements(device, buffer, &r);
            VkPhysicalDeviceMemoryProperties props{};
            vkGetPhysicalDeviceMemoryProperties(v.physicalDevice(), &props);
            // Upload-only allocations keep their coherent write path. CPU
            // readback prefers cached memory, with a coherent portable fallback.
            const auto selected = vulkan::selectReadbackMemoryType(props, r.memoryTypeBits, cpuReadback);
            coherent = selected.coherent;
            VkMemoryAllocateInfo a{};
            a.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            a.allocationSize = r.size;
            a.memoryTypeIndex = selected.index;
            vkOk(vkAllocateMemory(device, &a, nullptr, &memory));
            vkOk(vkBindBufferMemory(device, buffer, memory, 0));
            vkOk(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &data));
        } catch (...) {
            vkDestroyBuffer(device, buffer, nullptr);
            vkFreeMemory(device, memory, nullptr);
            throw;
        }
    }
    void prepareHostRead(VkCommandBuffer command) const {
        VkBufferMemoryBarrier host{};
        host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = buffer;
        host.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, nullptr, 1, &host, 0, nullptr);
    }
    // Call only after the submission fence has completed. Mapping the entire
    // dedicated allocation permits WHOLE_SIZE without atom-size rounding.
    void invalidate() const {
        if (coherent) return;
        VkMappedMemoryRange range{};
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = memory;
        range.size = VK_WHOLE_SIZE;
        vkOk(vkInvalidateMappedMemoryRanges(device, 1, &range));
    }
    ~Buffer() {
        if (data) vkUnmapMemory(device, memory);
        vkDestroyBuffer(device, buffer, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }
};
struct Image {
    VkDevice device;
    vulkan::OwnedImage value;
    Image(const vulkan::VulkanContext& v, uint32_t w, uint32_t h)
        : device(v.device()),
          value(vulkan::createOwnedImage(
              v.physicalDevice(), device, w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {}
    ~Image() { vulkan::destroyOwnedImage(device, value); }
};
void barrier(VkCommandBuffer c, VkImage image, VkImageLayout oldLayout, VkImageLayout layout) {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.oldLayout = oldLayout;
    b.newLayout = layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = oldLayout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}
float lanczos(float x) {
    x = std::abs(x);
    if (x < 1e-6f) return 1;
    if (x >= 3) return 0;
    float p = 3.14159265358979323846f * x;
    return std::sin(p) * std::sin(p / 3) / (p * p / 3);
}
}  // namespace
RendererEngine::RendererEngine(const std::string& dir, const std::string& lib, AAssetManager* assets)
    : filesDir_(dir), processor_(dir, [this](const std::string& message) {
          __android_log_print(ANDROID_LOG_INFO, "RawrRenderer", "%s", message.c_str());
          if (message == "STILL_RENDER_STAGE tone") progress = 82;
          else if (message == "STILL_RENDER_STAGE gainmap") progress = 90;
      }) {
    if (!vkCreateInstance) vulkan::dispatch::configure(lib, "");
    vulkan_.createInstance();
    vulkan_.createDeviceForSurface(VK_NULL_HANDLE);
    processor_.setAssetManager(assets);
    processor_.setEnginePersistenceEnabled(true);
}
RendererEngine::~RendererEngine() {
    captureSharpening_.reset();
    scopeEngine_.reset();
    vulkan::destroyOwnedImage(vulkan_.device(), scopeImage_);
    processor_.reset();
    processor_.shutdownFilm();
    vulkan::destroyOwnedImage(vulkan_.device(), overviewWorking_);
    vulkan::destroyOwnedImage(vulkan_.device(), overviewInput_);
}
void RendererEngine::renderWaveform(uint32_t width, uint32_t height, uint32_t orientation) {
    // Same GPU measurement/render backend, target size and defaults as ImageScopesProcessor.
    constexpr uint32_t scopeWidth = 512, scopeHeight = 384;
    if (!scopeEngine_) {
        image_scopes::CreateInfo create{};
        create.context.physicalDevice = vulkan_.physicalDevice();
        create.context.device = vulkan_.device();
        create.maxFramesInFlight = 1;
        scopeEngine_ = std::make_unique<image_scopes::ImageScopes>(create);
    }
    const bool newTarget = scopeImage_.image == VK_NULL_HANDLE;
    if (newTarget) scopeImage_ = vulkan::createOwnedImage(vulkan_.physicalDevice(), vulkan_.device(), scopeWidth,
        scopeHeight, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Commands commands(vulkan_);
    Buffer readback(vulkan_, scopeWidth * scopeHeight * 4, true);
    const auto inputLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    commands.begin();
    barrier(commands.command, processor_.outputImage(), inputLayout, VK_IMAGE_LAYOUT_GENERAL);
    barrier(commands.command, scopeImage_.image, newTarget ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        VK_IMAGE_LAYOUT_GENERAL);
    image_scopes::DisplayWaveformRecordInfo info{};
    info.commandBuffer = commands.command;
    info.input = {processor_.outputImageView(), VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, width, height};
    info.renderTarget = {scopeImage_.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, scopeWidth, scopeHeight};
    info.render.mode = image_scopes::WaveformMode::RgbOverlay;
    info.samplingMode = image_scopes::SamplingMode::FullReference;
    info.sourceQuarterTurns = orientation == 5 || orientation == 6 ? 1 : orientation == 3 || orientation == 4 ? 2 : orientation == 7 || orientation == 8 ? 3 : 0;
    struct PendingScopeFrame {
        image_scopes::ImageScopes& engine;
        bool retired = false;
        ~PendingScopeFrame() {
            if (!retired) engine.discardFrameSlotRecordings(0);
        }
    } pendingFrame{*scopeEngine_};
    scopeEngine_->recordDisplayWaveform(info);
    barrier(commands.command, scopeImage_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {scopeWidth, scopeHeight, 1};
    vkCmdCopyImageToBuffer(commands.command, scopeImage_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
    barrier(commands.command, processor_.outputImage(), VK_IMAGE_LAYOUT_GENERAL, inputLayout);
    VkBufferMemoryBarrier host{};
    host.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    host.buffer = readback.buffer;
    host.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(commands.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
    commands.submit();  // Waits for the fence before this slot can be reused.
    readback.invalidate();
    scopeEngine_->retireFrameSlot(0);
    pendingFrame.retired = true;
    const auto* rgba = static_cast<const uint8_t*>(readback.data);
    waveformPixels_.resize(scopeWidth * scopeHeight);
    const bool mirror = orientation == 2 || orientation == 4 || orientation == 5 || orientation == 7;
    for (uint32_t y = 0; y < scopeHeight; ++y)
        for (uint32_t x = 0; x < scopeWidth; ++x) {
            const size_t index = (size_t(y) * scopeWidth + (mirror ? scopeWidth - 1 - x : x)) * 4;
            waveformPixels_[size_t(y) * scopeWidth + x] = (uint32_t(rgba[index + 3]) << 24) |
                (uint32_t(rgba[index]) << 16) | (uint32_t(rgba[index + 1]) << 8) | rgba[index + 2];
        }
}

void RendererEngine::check() {
    if (cancelled.load()) throw std::runtime_error("Cancelled");
}
void RendererEngine::prepare(DngSource& source, const std::string& path, const RenderOptions& options) {
    const bool shading = options.shading;
    const uint32_t w = source.info().width / (options.bayerBin2x ? 2u : 1u);
    const uint32_t h = source.info().height / (options.bayerBin2x ? 2u : 1u);
    auto normalized = [&](uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
        return options.bayerBin2x ? source.binnedNormalized(x, y, width, height, shading)
                                  : source.normalized(x, y, width, height, shading);
    };
    lastDemosaicMs_ = 0.0;
    if (std::filesystem::exists(path) && std::filesystem::file_size(path) == uint64_t(w) * h * 8) return;
    const auto demosaicBegin = std::chrono::steady_clock::now();
    const auto temporary = path + ".tmp";
    try {
        MappedFile file(temporary, size_t(w) * h * 8, true);
        auto* dst = static_cast<uint16_t*>(file.data);
        // Estimate one frame balance with a bounded row buffer, then reuse it
        // across every tile. Independent tile estimates leave chroma seams.
        const bool dualDemosaic = options.demosaic == "DualRcdVng4" || options.demosaic == "DualAmazeVng4";
        rcd::BalanceAccumulator balance;
        if (!dualDemosaic) {
            for (uint32_t y = 0; y < h; y += 64) {
                check();
                uint32_t rows = std::min(64u, h - y);
                auto raw = normalized(0, y, w, rows);
                for (uint32_t by = 0; by < rows; by += 8)
                    for (uint32_t x = 0; x < w; x += 8)
                        balance.addBlock(raw.data() + size_t(by) * w + x, w, std::min(8u, w - x),
                                         std::min(8u, rows - by), static_cast<rcd::BayerPattern>(source.cfa));
            }
        }
        const auto frameBalance = balance.gains();
        // Dual auto contrast uses image-wide statistics: keep it a single frame.
        const uint32_t tile = dualDemosaic ? std::max(w, h) : 1024, halo = 16;
        // quadfix adapt004 pre-filter halo, frozen after host measurement
        // (tiled-vs-full sky delta: H=96 max 0.076 DN, H=128 max 0.021 DN,
        // interior tiles ~0 with real neighbor data). Must stay % 16 == 0 so
        // the expanded tile keeps quadfix plane-block alignment.
        const uint32_t quadHalo = 128;
        Commands commands(vulkan_);
        std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<rcd::RcdPipeline>> pipelines;
        std::map<std::pair<uint32_t, uint32_t>, std::unique_ptr<amaze::AmazePipeline>> amazePipelines;
        std::map<std::tuple<uint32_t, uint32_t, bool>, std::unique_ptr<quadfix::QuadfixPipeline>> quadPipes;
        // Recorded commands reference these buffers until submit's fence completes.
        std::vector<std::unique_ptr<Buffer>> quadBuffers;
        // Filters the expanded quadfix tile covering core [cx0,cx0+cw) x
        // [cy0,cy0+ch) and copies the core rows into dst (row pitch dstStride,
        // placed at (dstX,dstY)). Records into the already-begun command
        // buffer; the caller submits. Pad the image edge to the filter's
        // 16-pixel alignment instead of silently skipping the filter.
        auto quadfixCore = [&](uint32_t cx0, uint32_t cy0, uint32_t cw, uint32_t ch, VkBuffer dst, uint32_t dstStride,
                               uint32_t dstX, uint32_t dstY) {
            uint32_t qleft = cx0 > quadHalo ? cx0 - quadHalo : 0, qtop = cy0 > quadHalo ? cy0 - quadHalo : 0,
                     qright = std::min(cx0 + cw + quadHalo, w), qbottom = std::min(cy0 + ch + quadHalo, h);
            const uint32_t sourceWidth = qright - qleft, sourceHeight = qbottom - qtop;
            const uint32_t qw = std::max(64u, (sourceWidth + 15u) & ~15u);
            const uint32_t qh = std::max(64u, (sourceHeight + 15u) & ~15u);
            auto sourceTile = normalized(qleft, qtop, sourceWidth, sourceHeight);
            auto qraw = padBayerTile(sourceTile, sourceWidth, sourceHeight, qw, qh);
            const VkDeviceSize qbytes = VkDeviceSize(size_t(qw) * qh * 4);
            auto uploadBuffer = std::make_unique<Buffer>(vulkan_, size_t(qbytes));
            auto filteredBuffer = std::make_unique<Buffer>(vulkan_, size_t(qbytes));
            auto& qUpload = *uploadBuffer;
            auto& qFiltered = *filteredBuffer;
            quadBuffers.push_back(std::move(uploadBuffer));
            quadBuffers.push_back(std::move(filteredBuffer));
            std::memcpy(qUpload.data, qraw.data(), size_t(qbytes));
            quadfix::PipelineConfig qcfg{};
            qcfg.width = qw;
            qcfg.height = qh;
            qcfg.fastMedian = options.quadfixFastMedian;
            auto& qpipe = quadPipes[{qw, qh, qcfg.fastMedian}];
            if (!qpipe)
                qpipe = std::make_unique<quadfix::QuadfixPipeline>(
                    quadfix::VulkanContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily(), nullptr},
                    raw_demosaic::embeddedQuadfixShaders(), qcfg);
            qpipe->record(commands.command, quadfix::BayerBufferView{{qUpload.buffer, 0, qbytes}, qw, qh},
                          quadfix::BayerBufferView{{qFiltered.buffer, 0, qbytes}, qw, qh});
            std::vector<VkBufferCopy> regions;
            regions.reserve(ch);
            for (uint32_t yy = 0; yy < ch; ++yy)
                regions.push_back({VkDeviceSize(size_t(cy0 - qtop + yy) * qw + (cx0 - qleft)) * 4,
                                   VkDeviceSize(size_t(dstY + yy) * dstStride + dstX) * 4,
                                   VkDeviceSize(size_t(cw)) * 4});
            vkCmdCopyBuffer(commands.command, qFiltered.buffer, dst, uint32_t(regions.size()), regions.data());
            VkBufferMemoryBarrier bb{};
            bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bb.buffer = dst;
            bb.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(commands.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 1, &bb, 0, nullptr);
            return true;
        };
        // Dual demosaics a single full-frame tile, but quadfix scratch for a
        // 200MP frame (~2.7GB) exceeds device limits. Pre-pass: tile the
        // filter over the frame into a full-frame filtered buffer, then run
        // dual once from it. Interior tiles see real neighbor data, so the
        // result matches the tiled RCD/VNG4 path up to frame-border clamping.
        std::unique_ptr<Buffer> dualFiltered;
        if (options.quadfix && dualDemosaic) {
            dualFiltered = std::make_unique<Buffer>(vulkan_, size_t(w) * h * 4);
            const uint32_t qtile = 1024;
            bool ok = true;
            for (uint32_t y = 0; y < h && ok; y += qtile)
                for (uint32_t x = 0; x < w && ok; x += qtile) {
                    check();
                    commands.begin();
                    ok = quadfixCore(x, y, std::min(qtile, w - x), std::min(qtile, h - y), dualFiltered->buffer, w, x,
                                     y);
                    commands.submit();
                    quadBuffers.clear();
                    progress = 5 + int(15.0 * (size_t(y) * w + x) / (size_t(w) * h));
                }
            if (!ok) dualFiltered.reset();  // aligned frame checked above; paranoia only
        }
        const int mainBase = dualFiltered ? 20 : 5, mainSpan = dualFiltered ? 25 : 40;
        double readMs = 0.0;  // Rawr 17U fork: the RAW read and normalisation of the tiles (WORKING_RAW_READ)
        for (uint32_t y = 0; y < h; y += tile)
            for (uint32_t x = 0; x < w; x += tile) {
                check();
                uint32_t left = x > halo ? x - halo : 0, top = y > halo ? y - halo : 0,
                         right = std::min(x + tile + halo, w), bottom = std::min(y + tile + halo, h);
                uint32_t tw = right - left, th = bottom - top, cw = std::min(tile, w - x), ch = std::min(tile, h - y);
                // quadfix runs on an expanded tile and compacts its core back
                // to tw x th, so demosaic work is unchanged. The dual
                // full-frame tile is served from the pre-pass buffer above;
                // image borders are padded with same-CFA-color samples.
                const bool quad = options.quadfix && !dualFiltered && !dualDemosaic;
                const VkDeviceSize bayerBytes = VkDeviceSize(size_t(tw) * th * 4);
                Buffer upload(vulkan_, size_t(bayerBytes)), download(vulkan_, size_t(tw) * th * 8, true);
                Image output(vulkan_, tw, th);
                commands.begin();
                if (quad) {
                    if (!quadfixCore(left, top, tw, th, upload.buffer, tw, 0, 0))
                        throw std::runtime_error("quadfix tile rejected after alignment check");
                } else if (dualFiltered) {
                    // Full-frame filtered input: copy this tile's region.
                    std::vector<VkBufferCopy> regions;
                    regions.reserve(th);
                    for (uint32_t yy = 0; yy < th; ++yy)
                        regions.push_back({VkDeviceSize(size_t(top + yy) * w + left) * 4,
                                           VkDeviceSize(size_t(yy) * tw) * 4, VkDeviceSize(size_t(tw)) * 4});
                    vkCmdCopyBuffer(commands.command, dualFiltered->buffer, upload.buffer, uint32_t(regions.size()),
                                    regions.data());
                    VkBufferMemoryBarrier bb{};
                    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    bb.buffer = upload.buffer;
                    bb.size = bayerBytes;
                    vkCmdPipelineBarrier(commands.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
                } else {
                    const auto readBegin = std::chrono::steady_clock::now();
                    auto raw = normalized(left, top, tw, th);
                    std::memcpy(upload.data, raw.data(), raw.size() * 4);
                    readMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readBegin)
                                  .count();
                }
                barrier(commands.command, output.value.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                std::unique_ptr<vng4::Vng4Pipeline> vng;
                std::unique_ptr<dual::DualDemosaicPipeline> dualPipeline;
                rcd::RcdPipeline* rcdPipeline = nullptr;
                // AMaZE needs >= 32 px per side; a smaller edge tile uses RCD. The float
                // input takes odd sizes (only packed input needs the 2x2 pairing).
                const bool amazeTile = options.demosaic == "Amaze" && tw >= 32u && th >= 32u;
                if (amazeTile) {
                    amaze::PipelineConfig cfg{};
                    cfg.width = tw;
                    cfg.height = th;
                    cfg.pattern = static_cast<amaze::BayerPattern>(source.cfa);
                    cfg.inputMode = amaze::InputMode::NormalizedFloatBuffer;
                    cfg.halfScratch = vulkan_.float16ComputeEnabled();
                    rawrcam::develop::applyAmazeFastPolicy(cfg);
                    auto& pipeline = amazePipelines[{tw, th}];
                    if (!pipeline)
                        pipeline = std::make_unique<amaze::AmazePipeline>(
                            amaze::VulkanContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily(),
                                                 nullptr},
                            raw_demosaic::embeddedAmazeShaders(), cfg);
                    // AMaZE's highlight logic expects white-balanced data
                    // (DNG AsShotNeutral gains, green = 1); export removes it.
                    pipeline->record(
                        commands.command,
                        amaze::NormalizedBayerBufferView{{upload.buffer, 0, size_t(bayerBytes)}, tw, th, cfg.pattern},
                        {output.value.image, output.value.view, output.value.format, VK_IMAGE_LAYOUT_GENERAL, tw, th},
                        source.wb);
                } else if (options.demosaic == "Vng4") {
                    vng4::PipelineConfig cfg{};
                    cfg.width = tw;
                    cfg.height = th;
                    cfg.pattern = static_cast<vng4::BayerPattern>(source.cfa);
                    cfg.inputMode = vng4::InputMode::NormalizedFloatBuffer;
                    vng = std::make_unique<vng4::Vng4Pipeline>(
                        vng4::VulkanContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily(), nullptr},
                        raw_demosaic::embeddedVng4Shaders(), cfg);
                    vng->record(
                        commands.command,
                        vng4::NormalizedBayerBufferView{{upload.buffer, 0, size_t(bayerBytes)}, tw, th, cfg.pattern},
                        {output.value.image, output.value.view, output.value.format, VK_IMAGE_LAYOUT_GENERAL, tw, th});
                } else if (dualDemosaic) {
                    dual::PipelineConfig cfg{};
                    cfg.autoBalance = true;
                    cfg.width = tw;
                    cfg.height = th;
                    cfg.pattern = static_cast<dual::BayerPattern>(source.cfa);
                    cfg.inputMode = dual::InputMode::NormalizedFloatBuffer;
                    cfg.autoContrast = options.dualAutoContrast;
                    cfg.contrastPercent = options.dualContrastPercent;
                    // Dual demosaics one full-frame tile; AMaZE needs >= 32 px per side.
                    if (options.demosaic == "DualAmazeVng4" && tw >= 32 && th >= 32)
                        cfg.primary = dual::Primary::Amaze;
                    dualPipeline = std::make_unique<dual::DualDemosaicPipeline>(
                        dual::VulkanContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily(), nullptr},
                        raw_demosaic::embeddedDualShaders(), cfg);
                    // AMaZE primary: AsShotNeutral gains (green = 1), as in the Amaze branch.
                    if (cfg.primary == dual::Primary::Amaze) dualPipeline->setWhiteBalance(source.wb);
                    // Dual runs the whole frame as one tile: one submission per
                    // pass, like the capture path, so a 50 MP frame cannot trip
                    // the GPU watchdog (VK_ERROR_DEVICE_LOST) in a single submit.
                    const auto flush = [&commands, this] {
                        commands.submit();
                        check();
                        commands.begin();
                    };
                    dualPipeline->setPassBoundary(flush);
                    dualPipeline->setCommandBoundary([&commands, flush] {
                        flush();
                        return commands.command;
                    });
                    dualPipeline->record(
                        commands.command,
                        dual::NormalizedBayerBufferView{{upload.buffer, 0, size_t(bayerBytes)}, tw, th, cfg.pattern},
                        {output.value.image, output.value.view, output.value.format, VK_IMAGE_LAYOUT_GENERAL, tw, th});
                } else {
                    rcd::PipelineConfig cfg{};
                    cfg.inputBalance = frameBalance;
                    cfg.width = tw;
                    cfg.height = th;
                    cfg.pattern = static_cast<rcd::BayerPattern>(source.cfa);
                    cfg.inputMode = rcd::InputMode::NormalizedFloatBuffer;
                    auto& pipeline = pipelines[{tw, th}];
                    if (!pipeline)
                        pipeline = std::make_unique<rcd::RcdPipeline>(
                            rcd::VulkanContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily(),
                                               nullptr},
                            raw_demosaic::embeddedRcdShaders(), cfg);
                    rcdPipeline = pipeline.get();
                    pipeline->record(
                        commands.command,
                        rcd::NormalizedBayerBufferView{{upload.buffer, 0, size_t(bayerBytes)}, tw, th, cfg.pattern},
                        {output.value.image, output.value.view, output.value.format, VK_IMAGE_LAYOUT_GENERAL, tw, th});
                }
                barrier(commands.command, output.value.image, VK_IMAGE_LAYOUT_GENERAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkBufferImageCopy region{};
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {tw, th, 1};
                vkCmdCopyImageToBuffer(commands.command, output.value.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       download.buffer, 1, &region);
                download.prepareHostRead(commands.command);
                commands.submit();
                download.invalidate();
                quadBuffers.clear();
                auto* pixels = static_cast<uint16_t*>(download.data);
                for (uint32_t yy = 0; yy < ch; ++yy)
                    std::memcpy(dst + (size_t(y + yy) * w + x) * 4, pixels + (size_t(y - top + yy) * tw + x - left) * 4,
                                size_t(cw) * 8);
                if (rcdPipeline) rcdPipeline->forgetExternalImageView(output.value.view);
                progress = mainBase + int(double(mainSpan) * (size_t(y) * w + x) / (size_t(w) * h));
            }
        const auto writeBegin = std::chrono::steady_clock::now();
        if (msync(file.data, file.size, MS_SYNC) || fsync(file.fd))
            throw std::runtime_error("Cannot persist renderer cache");
        std::filesystem::rename(temporary, path);
        lastDemosaicMs_ =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - demosaicBegin).count();
        __android_log_print(ANDROID_LOG_INFO, "RawrRenderer", "WORKING_RAW_READ %ux%u demosaic=%s readMs=%.0f syncMs=%.0f totalMs=%.0f",
                            w, h, options.demosaic.c_str(), readMs,
                            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - writeBegin).count(),
                            lastDemosaicMs_);
    } catch (...) {
        std::filesystem::remove(temporary);
        throw;
    }
}
void RendererEngine::prepareProxy(DngSource& source, const std::string& path, bool shading) {
    const auto sw = source.info().width, sh = source.info().height;
    const uint32_t w = std::min(2048u, sw / 2), h = std::max(1u, uint32_t(uint64_t(sh) * w / sw));
    if (std::filesystem::exists(path) && std::filesystem::file_size(path) == uint64_t(w) * h * 8) return;
    const auto temporary = path + ".tmp";
    try {
        MappedFile file(temporary, size_t(w) * h * 8, true);
        auto* dst = static_cast<_Float16*>(file.data);
        // LJPEG is independently compressed by tile or strip. Reading only
        // two sensor rows per output row decodes the same segment hundreds of
        // times. Decode a bounded band, then consume every preview row it
        // covers before moving to the next band.
        constexpr uint32_t bandHeight = 1024;
        uint32_t y = 0;
        for (uint32_t top = 0; top < sh && y < h; top += bandHeight) {
            check();
            const uint32_t lines = std::min(bandHeight, sh - top);
            // Raw codes only: normalizing every band pixel cost ~16x the
            // ~6% of 2x2 cells the overview actually samples.
            const auto band = source.read(0, top, sw, lines);
            for (; y < h; ++y) {
                const uint32_t sy = std::min(sh - 2, uint32_t(uint64_t(y) * sh / h) & ~1u);
                if (sy + 1 >= top + lines) break;
                const auto* row = band.data() + size_t(sy - top) * sw;
                for (uint32_t x = 0; x < w; ++x) {
                    const uint32_t sx = std::min(sw - 2, uint32_t(uint64_t(x) * sw / w) & ~1u);
                    float rgb[3]{};
                    for (uint32_t yy = 0; yy < 2; ++yy)
                        for (uint32_t xx = 0; xx < 2; ++xx) {
                            auto c = source.pattern()[yy * 2 + xx];
                            const float v =
                                source.normalizedSample(row[size_t(yy) * sw + sx + xx], sx + xx, sy + yy, shading);
                            rgb[c] += v / 255.0f * (c == 1 ? .5f : 1.0f);
                        }
                    for (int c = 0; c < 3; ++c) dst[(size_t(y) * w + x) * 4 + c] = _Float16(rgb[c]);
                    dst[(size_t(y) * w + x) * 4 + 3] = 1;
                }
                progress = int(40.0 * y / h);
            }
        }
        if (y != h) throw std::runtime_error("Incomplete overview decode");
        if (msync(file.data, file.size, MS_SYNC) || fsync(file.fd))
            throw std::runtime_error("Cannot save overview cache");
        std::filesystem::rename(temporary, path);
    } catch (...) {
        std::filesystem::remove(temporary);
        throw;
    }
}
std::string RendererEngine::captureSharpened(const DngSource& source, const std::string& path, uint32_t w,
                                             uint32_t h, uint32_t iterations) {
    const std::string sharpened = path + "-cs" + std::to_string(iterations) + "-v1";
    const size_t bytes = size_t(w) * h * 8;
    lastCaptureSharpenMs_ = 0.0;
    lastCaptureSharpenCached_ = std::filesystem::exists(sharpened) && std::filesystem::file_size(sharpened) == bytes;
    if (lastCaptureSharpenCached_) return sharpened;
    check();
    const auto begin = std::chrono::steady_clock::now();
    if (!captureSharpening_)
        captureSharpening_ = std::make_unique<rawr::capsharp::CaptureSharpening>(
            rawr::vk::GpuContext{vulkan_.physicalDevice(), vulkan_.device(), vulkan_.queueFamily()});
    Buffer staging(vulkan_, bytes);
    {
        MappedFile input(path, bytes, false);
        std::memcpy(staging.data, input.data, bytes);
    }
    Image image(vulkan_, w, h);
    Commands commands(vulkan_);
    commands.begin();
    barrier(commands.command, image.value.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(commands.command, staging.buffer, image.value.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &region);
    barrier(commands.command, image.value.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    rawr::capsharp::RecordInfo info{};
    info.commandBuffer = commands.command;
    info.width = w;
    info.height = h;
    info.image = image.value.image;
    info.view = image.value.view;
    // No sensor clip state here: sites at >= 0.95 of white count as clipped.
    info.cfaPattern = source.cfa;
    for (int c = 0; c < 3; ++c) info.whiteBalance[c] = source.wb[c];
    info.params.iterations = iterations;
    // Bands keep each submission short; the Renderer shares the GPU with the UI.
    info.deconvBandRows = 16;
    captureSharpening_->setTileBoundary([&] {
        commands.submit();
        check();
        commands.begin();
    });
    bool recorded = false;
    try {
        recorded = captureSharpening_->record(info);
    } catch (...) {
        captureSharpening_->setTileBoundary({});
        throw;
    }
    captureSharpening_->setTileBoundary({});
    if (!recorded) throw std::runtime_error("Capture sharpening rejected the renderer cache");
    barrier(commands.command, image.value.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(commands.command, image.value.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1,
                           &region);
    commands.submit();
    const auto result = captureSharpening_->lastResult();
    const auto strips = captureSharpening_->lastStripCount();
    captureSharpening_->releaseScratch();
    const auto temporary = sharpened + ".tmp";
    try {
        MappedFile output(temporary, bytes, true);
        std::memcpy(output.data, staging.data, bytes);
        if (msync(output.data, output.size, MS_SYNC) || fsync(output.fd))
            throw std::runtime_error("Cannot persist sharpened renderer cache");
        std::filesystem::rename(temporary, sharpened);
    } catch (...) {
        std::filesystem::remove(temporary);
        throw;
    }
    __android_log_print(ANDROID_LOG_INFO, "RawrRenderer",
                        "CAPTURE_SHARPENING renderer iterations=%u radius=%.4f contrast=%.1f strips=%u dims=%ux%u "
                        "wallMs=%lld",
                        iterations, result.radius, result.contrast, strips, w, h,
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - begin)
                                                   .count()));
    lastCaptureSharpenMs_ =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    return sharpened;
}
std::vector<uint8_t> RendererEngine::render(DngSource& source, const std::string& path, const RenderOptions& options) {
    check();
    stage = 4;
    progress = 45;
    // Overview previews never feed the JPEG writer; keep stale export
    // timings from leaking into a later export's attribution.
    if (options.overview) lastDemosaicMs_ = 0.0;
    const uint32_t w = options.width, h = options.height;
    const uint32_t sw = options.quickProxy ? std::min(2048u, source.info().width / 2)
                                         : source.info().width / (options.bayerBin2x ? 2u : 1u);
    const uint32_t sh = options.quickProxy
                            ? std::max(1u, uint32_t(uint64_t(source.info().height) * sw / source.info().width))
                            : source.info().height / (options.bayerBin2x ? 2u : 1u);
    auto crop = source.crop;
    if (options.region[2]) {
        crop[0] += options.region[0]; crop[1] += options.region[1];
        crop[2] = options.region[2]; crop[3] = options.region[3];
    }
    if (options.bayerBin2x)
        for (auto& component : crop) component /= 2u;
    if (options.quickProxy) {
        crop[0] = uint32_t(uint64_t(crop[0]) * sw / source.info().width);
        crop[1] = uint32_t(uint64_t(crop[1]) * sh / source.info().height);
        crop[2] = std::min(sw - crop[0], uint32_t(uint64_t(crop[2]) * sw / source.info().width));
        crop[3] = std::min(sh - crop[1], uint32_t(uint64_t(crop[3]) * sh / source.info().height));
    }
    if (!w || !h || uint64_t(w) * h > 250000000) throw std::runtime_error("Invalid export dimensions");
    // Renderer-only pre-work before the shared still stages: reduced-image
    // resample, distortion warp, and GPU upload. Folded into the Demosaic
    // EXIF line so the format keeps its fixed stage set; still captures
    // have no equivalent step.
    const auto preBegin = std::chrono::steady_clock::now();
    const std::string reducedPath = path + "-" + std::to_string(crop[0]) + "-" + std::to_string(crop[1]) + "-" +
                                    std::to_string(crop[2]) + "-" + std::to_string(crop[3]) + "-" + std::to_string(w) +
                                    "x" + std::to_string(h);
    const std::string inputKey = reducedPath + (options.distortion ? "-warp" : "-straight");
    const bool reuseOverview = options.overview && overviewInput_.image && overviewInputKey_ == inputKey;
    if (!reuseOverview && !std::filesystem::exists(reducedPath)) {
        const auto temporary = reducedPath + ".tmp";
        try {
            // The 200MP source can be >1 GB mapped. Release it as soon as
            // resampling finishes, before allocating the film GPU arena.
            MappedFile file(path, size_t(sw) * sh * 8, false);
            const auto* input = static_cast<const _Float16*>(file.data);
            MappedFile reduced(temporary, size_t(w) * h * 8, true);
            resampleLinear(input, sw, sh, static_cast<_Float16*>(reduced.data), w, h, crop, [&](uint32_t y) {
                check();
                progress = 45 + int(25.0 * y / h);
            });
            if (msync(reduced.data, reduced.size, MS_SYNC) || fsync(reduced.fd))
                throw std::runtime_error("Cannot persist reduced RAW");
            std::filesystem::rename(temporary, reducedPath);
        } catch (...) {
            std::filesystem::remove(temporary);
            throw;
        }
    }
    progress = 70;
    std::unique_ptr<Image> transientImage;

    vulkan::OwnedImage* preparedImage = &overviewInput_;
    if (!reuseOverview) {
        auto reduced = std::make_unique<MappedFile>(reducedPath, size_t(w) * h * 8, false);
        auto upload = std::make_unique<Buffer>(vulkan_, size_t(w) * h * 8);
        auto* dst = static_cast<_Float16*>(upload->data);
        const auto* pixels = static_cast<const _Float16*>(reduced->data);
        if (!options.distortion || source.info().raw.warp_count == 0)
            std::memcpy(dst, pixels, size_t(w) * h * 8);
        else {
            // Rawr 17U fork: the warp (DngCreator DNGs carry the lens distortion: the multi-lens camera's) ran on
            // one core, ~10 s on 12 MP; rows are independent, so they are shared among the cores.
            const auto warpBegin = std::chrono::steady_clock::now();
            std::atomic<uint32_t> nextRow{0};
            std::atomic<bool> failed{false};
            std::exception_ptr failure;
            std::mutex failureMutex;
            auto warpRows = [&] {
              try {
                for (uint32_t y = nextRow++; y < h && !failed.load(std::memory_order_relaxed); y = nextRow++) {
                if ((y & 63u) == 0u) check();
                for (uint32_t x = 0; x < w; ++x) {
                    double px = crop[0] + (x + .5) * crop[2] / w, py = crop[1] + (y + .5) * crop[3] / h;
                    for (size_t i = 0; i < source.info().raw.warp_count; ++i) {
                        auto& warp = source.info().raw.warps[i];
                        if (warp.plane_count != 1) throw std::runtime_error("Unsupported multi-plane distortion");
                        auto* k = warp.coeff[0];
                        double cx = warp.center[0] * sw, cy = warp.center[1] * sh,
                               norm = std::hypot(std::max(cx, sw - cx), std::max(cy, sh - cy));
                        double u = (px - cx) / norm, v = (py - cy) / norm, r = u * u + v * v,
                               f = k[0] + r * (k[1] + r * (k[2] + r * k[3]));
                        px = cx + norm * (u * f + 2 * k[4] * u * v + k[5] * (r + 2 * u * u));
                        py = cy + norm * (v * f + k[4] * (r + 2 * v * v) + 2 * k[5] * u * v);
                    }
                    px = (px - crop[0]) * w / crop[2] - .5;
                    py = (py - crop[1]) * h / crop[3] - .5;
                    float sum[3]{}, lo[3]{INFINITY, INFINITY, INFINITY}, hi[3]{-INFINITY, -INFINITY, -INFINITY};
                    double weights = 0;
                    for (int yy = int(std::ceil(py - 3)); yy <= int(std::floor(py + 3)); ++yy)
                        for (int xx = int(std::ceil(px - 3)); xx <= int(std::floor(px + 3)); ++xx) {
                            float wt = lanczos(float(yy - py)) * lanczos(float(xx - px));
                            if (std::abs(wt) < 1e-8) continue;
                            auto* p = pixels +
                                      (size_t(std::clamp(yy, 0, int(h) - 1)) * w + std::clamp(xx, 0, int(w) - 1)) * 4;
                            for (int c = 0; c < 3; ++c) {
                                float v = float(p[c]);
                                sum[c] += wt * v;
                                lo[c] = std::min(lo[c], v);
                                hi[c] = std::max(hi[c], v);
                            }
                            weights += wt;
                        }
                    for (int c = 0; c < 3; ++c)
                        dst[(size_t(y) * w + x) * 4 + c] = _Float16(std::clamp(float(sum[c] / weights), lo[c], hi[c]));
                    dst[(size_t(y) * w + x) * 4 + 3] = 1;
                }
                }
              } catch (...) {
                std::lock_guard<std::mutex> lock(failureMutex);
                if (!failure) failure = std::current_exception();
                failed = true;
              }
            };
            const unsigned cores = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
            std::vector<std::thread> workers;
            for (unsigned i = 1; i < cores; ++i) workers.emplace_back(warpRows);
            warpRows();
            for (auto& worker : workers) worker.join();
            if (failure) std::rethrow_exception(failure);
            __android_log_print(ANDROID_LOG_INFO, "RawrRenderer", "RENDER_WARP %ux%u threads=%u ms=%lld", w, h, cores,
                                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - warpBegin).count()));
        }
        transientImage = std::make_unique<Image>(vulkan_, w, h);
        Commands commands(vulkan_);
        commands.begin();
        barrier(commands.command, transientImage->value.image, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(commands.command, upload->buffer, transientImage->value.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(commands.command, transientImage->value.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_GENERAL);
        commands.submit();
        if (options.overview) {
            vulkan::destroyOwnedImage(vulkan_.device(), overviewInput_);
            overviewInput_ = transientImage->value;
            transientImage->value = {};
            overviewInputKey_ = inputKey;
        } else {
            preparedImage = &transientImage->value;
        }
    }
    // Viewport reductions are transient: retaining every pan position on disk
    // would grow the cache without bound.
    const bool fullFrame = !options.region[2] ||
        (options.region[0] == 0 && options.region[1] == 0 &&
         options.region[2] == source.crop[2] && options.region[3] == source.crop[3]);
    // HD preview supplies an explicit full-image region to request real demosaic.
    // Retain its reduction; only moving detail crops should be transient.
    if (!fullFrame) std::filesystem::remove(reducedPath);
    lastDemosaicMs_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - preBegin).count();
    __android_log_print(ANDROID_LOG_INFO, "RawrRenderer", "RENDER_PRE %ux%u overview=%d ms=%.0f", w, h,
                        options.overview ? 1 : 0,
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - preBegin).count());
    auto context = options.context;
    context.width = w;
    context.height = h;
    context.whiteBalanceRgb = source.wb;
    context.cfaPattern = source.cfa;
    // Profiled denoise model from the source DNG NoiseProfile (green S,O,
    // CFA-aware pick) with the renderer normalization (black[site]/white).
    // Absent or invalid profiles force strength 0 (never hallucinate).
    context.denoiseNoiseA = 0.0f;
    context.denoiseNoiseB = 0.0f;
    context.denoiseNoiseB2 = 0.0f;
    context.denoiseNoiseThreshold = 0.0f;
    if (context.denoiseStrength > 0.0f) {
        const int g0 = (source.cfa == 1u || source.cfa == 2u) ? 0 : 1;
        const int g1 = (source.cfa == 1u || source.cfa == 2u) ? 3 : 2;
        double white = source.whiteLevel;
        if (!(white > 0.0)) {
            const auto bits = source.info().bits_per_sample;
            if (bits >= 8 && bits <= 16) white = double((1u << bits) - 1u);
        }
        const double black = 0.5 * (source.black[size_t(g0)] + source.black[size_t(g1)]);
        float na = 0.0f, nb = 0.0f;
        if (source.noiseProfileCount == 8 &&
            raw_denoise::GreenNoiseToNormalized(source.noiseProfile.data(), source.noiseProfile.size(), source.cfa,
                                                float(black), float(white), na, nb)) {
            context.denoiseNoiseA = na;
            context.denoiseNoiseB = nb;
            // Rawr 17U fork: LOFIC merge, second noise part (same normalized domain: black subtracted,
            // white 1.0). The pedestal DNGs (02/12 on) have a black level: no longer required to be 0.
            if (source.loficNoiseThreshold > 0.0) {
                context.denoiseNoiseB2 = float(source.loficNoiseB2);
                context.denoiseNoiseThreshold = float(source.loficNoiseThreshold);
            }
        } else {
            context.denoiseStrength = 0.0f;
        }
    }
    context.whiteBalanceRgb[0] *= std::exp2(options.temperature / 100.0f);
    context.whiteBalanceRgb[1] *= std::exp2(-options.tint / 100.0f);
    context.whiteBalanceRgb[2] *= std::exp2(-options.temperature / 100.0f);
    context.sensorToLinearSrgb = source.cameraToSrgb;
    context.dcpProfile = source.dcpProfile;
    context.dcpWeight1 = source.dcpWeight1;
    context.cameraToWorkingColumnMajor = color::math::cameraToWorkingColumnMajor(source.cameraToSrgb);
    // UltraHDR (JPEG_R): preview/overview never allocates map resources,
    // matching the still-capture contract where preview skips the half-res
    // map. The HDR-tap CST is the same calibrated matrix the tonemap/film
    // path uses (never the AP1->sRGB default); source.cameraToSrgb is final
    // here (JNI applies resolvedFrame before render()).
    if (options.overview) {
        context.ultraHdrEnabled = false;
    }
    if (context.ultraHdrEnabled) {
        context.gainmapCstRowMajor = source.cameraToSrgb;
        context.hasGainmapCst = true;
    }
    // reset() destroys persisted engines. Only release the previous output;
    // successful calls have already consumed the worker completion.
    processor_.releasePixels();
    std::ostringstream linearKey;
    linearKey << std::setprecision(9) << inputKey << ':';
    for (float f : context.whiteBalanceRgb) linearKey << f << ',';
    for (float f : context.sensorToLinearSrgb) linearKey << f << ',';
    linearKey << context.dcpWeight1 << ',';
    linearKey << context.fccSteps << ',' << context.normalizedFcc << ',' << context.fccEdgeSigma << ','
        << context.fccChromaBound << ',' << context.defringeStrength << ',' << context.defringeEdgeThreshold << ','
        << context.defringeLumaFloor << ',' << context.highlightReconstructionEnabled << ','
        << context.highlightReconstructionMethod << ',' << context.highlightThreshold << ',' << context.highlightCompression << ','
        << context.denoiseStrength << ',' << context.denoiseDetail << ',' << context.denoiseForceY << ','
        << context.denoiseMaxScale << ',' << context.denoiseNoiseA << ',' << context.denoiseNoiseB << ',' << context.denoiseEdgeK
        << ',' << context.denoiseWbColourAxes << ',' << context.denoiseNoiseThresholdUv << ','
        << context.denoiseGarrote << ',' << context.denoiseShadingAware;
    if (context.highlightReconstructionEnabled && context.highlightReconstructionMethod == 1u)
        linearKey << ',' << (context.filmEnabled ? color::filmExposureEv(context.filmLook, context.tonemapParams.aePostGain,
                                                                context.tonemapParams.exposureEV)
            : context.tonemapParams.exposureEV + std::log2(std::max(context.tonemapParams.aePostGain, 1e-6f)));
    // Local tone mapping is baked into the linear result, measured as rendered.
    if (context.tonemapParams.localTone.shadowsEv > 0.0f)
        linearKey << ",lt:" << context.tonemapParams.localTone.shadowsEv << ',' << context.tonemapParams.localTone.highlightsEv
                  << ',' << context.tonemapParams.localTone.sigma << ',' << context.tonemapParams.localTone.coarsestMip
                  << ',' << context.tonemapParams.localTone.boostLocalContrast << ',' << context.tonemapParams.localTone.shadowDetail
                  << ',' << context.tonemapParams.aePostGain << ',' << context.tonemapParams.exposureEV;
    // A linear result rendered without the SDR tone tap cannot serve a profile that reads it.
    linearKey << ",tap:" << develop::rendered::sdrToneTapUnused(context);
    context.reuseLinearResult = options.overview && linearResultKey_ == linearKey.str();
    linearResultKey_.clear();
    if (options.overview && !context.reuseLinearResult) {
        // PostDemosaicProcessor writes highlight recovery and defringe into
        // its source image. Keep the uploaded overview pristine and copy it
        // on the GPU for every slider render.
        const bool freshWorking = !overviewWorking_.image || overviewWorkingKey_ != inputKey;
        if (freshWorking) {
            vulkan::destroyOwnedImage(vulkan_.device(), overviewWorking_);
            Image image(vulkan_, w, h);
            overviewWorking_ = image.value; image.value = {};
            overviewWorkingKey_ = inputKey;
        }
        Commands commands(vulkan_);
        commands.begin();
        barrier(commands.command, overviewWorking_.image, freshWorking ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {w, h, 1};
        vkCmdCopyImage(commands.command, overviewInput_.image, VK_IMAGE_LAYOUT_GENERAL, overviewWorking_.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(commands.command, overviewWorking_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_GENERAL);
        commands.submit();
        preparedImage = &overviewWorking_;
    }
    if (options.overview) preparedImage = &overviewWorking_;
    stage = 5;
    progress = 75;
    if (!processor_.start(vulkan_, queueMutex_, context, preparedImage->image, preparedImage->view))
        throw std::runtime_error("Renderer is busy");
    try {
        std::optional<develop::rendered::RenderedStillCompletion> completion;
        while (!(completion = processor_.pollCompletion())) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check();
        if (!completion->success) throw std::runtime_error(completion->error);
        lastCompletion_ = *completion;
        if (options.overview) linearResultKey_ = linearKey.str();
        if (options.waveform) renderWaveform(w, h, source.orientation);
        else waveformPixels_.clear();
        auto* bytes = static_cast<const uint8_t*>(processor_.pixelData());
        std::vector<uint8_t> result(bytes, bytes + processor_.pixelBytes());
        // Stable gain-map copy for the JPEG exporter (processor memory is
        // unmapped by releasePixels() below). Empty when SDR/preview.
        if (context.ultraHdrEnabled && processor_.gainmapPixelData() && processor_.gainmapPixelBytes() > 0 &&
            processor_.gainmapWidth() > 0 && processor_.gainmapHeight() > 0) {
            const auto* mapBytes = static_cast<const uint8_t*>(processor_.gainmapPixelData());
            lastGainmap_.assign(mapBytes, mapBytes + processor_.gainmapPixelBytes());
            lastGainmapWidth_ = processor_.gainmapWidth();
            lastGainmapHeight_ = processor_.gainmapHeight();
        } else {
            lastGainmap_.clear();
            lastGainmapWidth_ = 0;
            lastGainmapHeight_ = 0;
        }
        processor_.releasePixels();
        progress = 95;
        return result;
    } catch (...) {
        linearResultKey_.clear();
        // Never wedge the session: an abort (slider cancel) or render
        // failure must not leave mapped pixels behind to reject the next
        // start(). The worker has always published its completion before
        // the poll loop can exit, so no GPU work is still in flight here.
        lastGainmap_.clear();
        lastGainmapWidth_ = 0;
        lastGainmapHeight_ = 0;
        processor_.releasePixels();
        throw;
    }
}
}  // namespace rawrcam::renderer
