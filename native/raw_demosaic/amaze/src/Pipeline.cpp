// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan host for the AMaZE GPU port (Emil Martinec; optimizations Ingo Weyrich).
// Provenance and credits: shaders/amaze.wgsl and ../NOTICE.md.
#include "amaze/Amaze.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace amaze {
namespace {

void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(what);
}

uint32_t memoryType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties m{};
    vkGetPhysicalDeviceMemoryProperties(pd, &m);
    for (uint32_t i = 0; i < m.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (m.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw std::runtime_error("AMaZE: no compatible Vulkan memory type");
}

// librtprocess amaze.cc tiling: ts = 160 with a 16 px margin, stepping ts - 32.
constexpr int kTile = 160;
constexpr int kMargin = 16;
constexpr int kStep = kTile - 2 * kMargin;
constexpr uint32_t kLocal = 16;   // @workgroup_size(16,16) everywhere
// Per-tile slot sizes and scalar scratch channels; must match amaze.wgsl
// (SRC_PIX, CHANNELS) and amaze_tile.glsl.
constexpr VkDeviceSize kSrcPix = VkDeviceSize(kTile) * kTile;
constexpr VkDeviceSize kChannels = 13;

// Recorded in this order; must match tools/build_spv.sh. Import first, reconstruct and export in finish.
constexpr std::array<const char*, 17> kPasses = {
    "amaze_import",   "amaze_gradients", "amaze_candidates", "amaze_choose",
    "amaze_weights",  "amaze_nyquist",   "amaze_nyquist_vote", "amaze_area",       "amaze_hvwt_seq",
    "amaze_green",    "amaze_refine",    "amaze_diagonal",   "amaze_pmwt_seq",     "amaze_rbint",
    "amaze_correct",  "amaze_chroma",    "amaze_finish"};
// Serial-chain passes: choose runs one invocation per (row|column, parity) in
// workgroups of 64; the row-sequential refinements run as one workgroup per tile.
// Every pass is one dispatch per tile batch, with workgroup z selecting the tile.
constexpr size_t kChoosePass = 3, kHvwtPass = 8, kPmwtPass = 12;
constexpr uint32_t kChooseLocal = 64;
static_assert(kTile <= 256, "row-sequential passes use one lane per tile column");
// The GLSL import pass uses "main"; naga keeps the WGSL entry point name.
bool isGlsl(size_t pass) { return pass == 0; }
// Passes whose threads cover one R/B site per pixel pair (x dimension halved): green sites only carry the raw green
// value, which finish reads directly, so these passes skip them.
bool halfWidth(size_t pass) {
    static constexpr std::array<bool, 17> half = {false, false, false, false, true,  true,  true,  true,  false,
                                                  true,  true,  true,  false, true,  true,  true,  false};
    return half[pass];
}
// Only finish covers the output region of the tile.
bool coversOutput(size_t pass) { return pass + 1 == kPasses.size(); }

// Mirrors amaze.wgsl Params / amaze_tile.glsl TileParams.
struct TileParams {
    uint32_t srcOriginX, srcOriginY, srcWidth, srcHeight;
    uint32_t outOriginX, outOriginY, outWidth, outHeight;
    uint32_t cfa00, cfa10, cfa01, cfa11;
    float blackR, blackG0, blackG1, blackB;
    float white, wbR, wbG, wbB;
    float color[9];
    float sourceIsFloat, outputScale, outputAlpha;
    float inputMode, inputWidth, pattern, reserved;
};
static_assert(sizeof(TileParams) == 144, "AMaZE tile ABI changed");

struct Tile {
    uint32_t srcX, srcY, srcW, srcH, outX, outY, outW, outH;
};

std::vector<Tile> tileGrid(uint32_t width, uint32_t height) {
    auto axis = [](uint32_t n) {
        std::vector<std::array<uint32_t, 4>> spans;  // src start, src size, out start, out size
        for (int t = -kMargin; t + kMargin < int(n); t += kStep) {
            const int s0 = std::max(t, 0), s1 = std::min(t + kTile, int(n));
            const int o0 = std::max(t + kMargin, 0), o1 = std::min(t + kTile - kMargin, int(n));
            spans.push_back({uint32_t(s0), uint32_t(s1 - s0), uint32_t(o0), uint32_t(o1 - o0)});
        }
        return spans;
    };
    std::vector<Tile> tiles;
    for (const auto& y : axis(height))
        for (const auto& x : axis(width)) tiles.push_back({x[0], y[0], x[1], y[1], x[2], y[2], x[3], y[3]});
    return tiles;
}

// Colour (0 R, 1 G, 2 B) at (x&1, y&1) for a BayerPattern code.
std::array<uint32_t, 4> cfaColours(BayerPattern p) {
    switch (p) {
        case BayerPattern::RGGB: return {0, 1, 1, 2};
        case BayerPattern::GRBG: return {1, 0, 2, 1};
        case BayerPattern::GBRG: return {1, 2, 0, 1};
        default: return {2, 1, 1, 0};
    }
}

struct OwnedBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint64_t allocationBytes = 0;
};
struct OwnedImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint64_t allocationBytes = 0;
};

}  // namespace

struct AmazePipeline::Impl {
    VulkanContext ctx{};
    ShaderProvider shaders;
    PipelineConfig cfg{};
    std::function<void()> passBoundary;
    std::function<void(VkCommandBuffer, uint32_t)> passHook;
    std::function<VkCommandBuffer()> commandBoundary;

    std::vector<Tile> tiles;
    uint32_t batchTiles = 0;          // tiles per dispatch (slots)
    VkDeviceSize batchParamStride = 0;  // aligned bytes per batch of TileParams

    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::array<VkShaderModule, kPasses.size()> modules{};
    std::array<VkPipeline, kPasses.size()> pipelines{};
    VkSampler packedSampler = VK_NULL_HANDLE;

    // Slot-strided tile buffers shared by one batch (the bulk of the footprint).
    OwnedBuffer source, scratch;
    VkDescriptorSet set = VK_NULL_HANDLE;
    OwnedBuffer params;
    void* paramsMapped = nullptr;
    // Binding placeholders for the input the configured mode does not read.
    OwnedImage dummyPacked;
    OwnedBuffer dummyNormalized;
    bool dummyLayoutReady = false;

    uint64_t liveBytes = 0;
    uint64_t peakBytes = 0;

    Impl(VulkanContext c, ShaderProvider sp, PipelineConfig pc) : ctx(c), shaders(std::move(sp)), cfg(pc) {
        const char* why = nullptr;
        if (!AmazePipeline::validateConfig(cfg, &why))
            throw std::runtime_error(std::string("AMaZE configuration invalid: ") + (why ? why : "unknown"));
        if (ctx.physicalDevice == VK_NULL_HANDLE || ctx.device == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE VulkanContext requires physicalDevice and device");
        if (!shaders) throw std::runtime_error("AMaZE ShaderProvider is empty");
        tiles = tileGrid(cfg.width, cfg.height);
        try {
            createResources();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Impl() { cleanup(); }

    OwnedBuffer makeBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags) {
        OwnedBuffer o{};
        o.size = bytes;
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = usage;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(ctx.device, &bi, ctx.allocator, &o.buffer), "AMaZE vkCreateBuffer failed");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(ctx.device, o.buffer, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = memoryType(ctx.physicalDevice, mr.memoryTypeBits, flags);
        check(vkAllocateMemory(ctx.device, &ai, ctx.allocator, &o.memory), "AMaZE vkAllocateMemory failed");
        check(vkBindBufferMemory(ctx.device, o.buffer, o.memory, 0), "AMaZE vkBindBufferMemory failed");
        o.allocationBytes = mr.size;
        liveBytes += mr.size;
        peakBytes = std::max(peakBytes, liveBytes);
        return o;
    }
    OwnedImage makeDummyImage() {
        OwnedImage o{};
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ci.extent = {1, 1, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check(vkCreateImage(ctx.device, &ci, ctx.allocator, &o.image), "AMaZE vkCreateImage failed");
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(ctx.device, o.image, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = memoryType(ctx.physicalDevice, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(ctx.device, &ai, ctx.allocator, &o.memory), "AMaZE vkAllocateMemory(image) failed");
        check(vkBindImageMemory(ctx.device, o.image, o.memory, 0), "AMaZE vkBindImageMemory failed");
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = o.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ci.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(ctx.device, &vi, ctx.allocator, &o.view), "AMaZE vkCreateImageView failed");
        o.allocationBytes = mr.size;
        liveBytes += mr.size;
        peakBytes = std::max(peakBytes, liveBytes);
        return o;
    }
    void destroy(OwnedImage& o) {
        if (o.view) vkDestroyImageView(ctx.device, o.view, ctx.allocator);
        if (o.image) vkDestroyImage(ctx.device, o.image, ctx.allocator);
        if (o.memory) vkFreeMemory(ctx.device, o.memory, ctx.allocator);
        liveBytes -= o.allocationBytes;
        o = {};
    }
    void destroy(OwnedBuffer& o) {
        if (o.buffer) vkDestroyBuffer(ctx.device, o.buffer, ctx.allocator);
        if (o.memory) vkFreeMemory(ctx.device, o.memory, ctx.allocator);
        liveBytes -= o.allocationBytes;
        o = {};
    }

    void createResources() {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(ctx.physicalDevice, &props);
        batchTiles = std::min<uint32_t>(cfg.tileSlots, uint32_t(tiles.size()));
        const VkDeviceSize align = std::max<VkDeviceSize>(props.limits.minStorageBufferOffsetAlignment, 16);
        batchParamStride = (sizeof(TileParams) * batchTiles + align - 1) / align * align;
        const VkDeviceSize batches = (tiles.size() + batchTiles - 1) / batchTiles;
        params = makeBuffer(batchParamStride * batches, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkMapMemory(ctx.device, params.memory, 0, VK_WHOLE_SIZE, 0, &paramsMapped), "AMaZE map params failed");

        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(ctx.device, &si, ctx.allocator, &packedSampler), "AMaZE vkCreateSampler failed");
        if (cfg.inputMode == InputMode::NormalizedFloatBuffer)
            dummyPacked = makeDummyImage();
        else
            dummyNormalized = makeBuffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        // One layout for every pass; each module declares the subset it uses.
        std::array<VkDescriptorSetLayoutBinding, 6> b{};
        b[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};          // source
        b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};  // batch params
        b[2] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};          // scratch
        b[3] = {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};  // packed CFA
        b[4] = {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};           // output
        b[5] = {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};          // float CFA
        VkDescriptorSetLayoutCreateInfo sl{};
        sl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        sl.bindingCount = uint32_t(b.size());
        sl.pBindings = b.data();
        check(vkCreateDescriptorSetLayout(ctx.device, &sl, ctx.allocator, &setLayout), "AMaZE set layout failed");
        VkPipelineLayoutCreateInfo pl{};
        pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &setLayout;
        check(vkCreatePipelineLayout(ctx.device, &pl, ctx.allocator, &pipelineLayout), "AMaZE pipeline layout failed");

        std::array<VkDescriptorPoolSize, 4> ps{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1},
                                                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}}};
        VkDescriptorPoolCreateInfo dpi{};
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = 1;
        dpi.poolSizeCount = uint32_t(ps.size());
        dpi.pPoolSizes = ps.data();
        check(vkCreateDescriptorPool(ctx.device, &dpi, ctx.allocator, &descriptorPool), "AMaZE descriptor pool failed");

        ensureScratch();
        VkDescriptorSetAllocateInfo dai{};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = descriptorPool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &setLayout;
        check(vkAllocateDescriptorSets(ctx.device, &dai, &set), "AMaZE descriptor set allocation failed");

        for (size_t i = 0; i < kPasses.size(); ++i) {
            const std::string name = std::string(kPasses[i]) + (isGlsl(i) ? ".comp" : cfg.halfScratch ? "_h.wgsl" : ".wgsl");
            auto words = shaders(name);
            if (words.empty()) throw std::runtime_error("AMaZE empty SPIR-V: " + name);
            VkShaderModuleCreateInfo sm{};
            sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            sm.codeSize = words.size() * sizeof(uint32_t);
            sm.pCode = words.data();
            check(vkCreateShaderModule(ctx.device, &sm, ctx.allocator, &modules[i]), "AMaZE shader module failed");
            VkComputePipelineCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = modules[i];
            ci.stage.pName = isGlsl(i) ? "main" : kPasses[i];
            ci.layout = pipelineLayout;
            check(vkCreateComputePipelines(ctx.device, ctx.pipelineCache, 1, &ci, ctx.allocator, &pipelines[i]),
                  ("AMaZE compute pipeline failed: " + name).c_str());
        }
    }

    // Slot-strided tile buffers for one batch (the bulk of the footprint).
    void ensureScratch() {
        if (source.buffer) return;
        const VkDeviceSize n = batchTiles;
        source = makeBuffer(n * kSrcPix * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        scratch = makeBuffer(n * kChannels * kSrcPix * (cfg.halfScratch ? 2 : 4), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    void releaseScratch() noexcept {
        destroy(scratch);
        destroy(source);
    }

    void cleanup() noexcept {
        if (ctx.device == VK_NULL_HANDLE) return;
        for (auto& p : pipelines)
            if (p) vkDestroyPipeline(ctx.device, p, ctx.allocator), p = VK_NULL_HANDLE;
        for (auto& m : modules)
            if (m) vkDestroyShaderModule(ctx.device, m, ctx.allocator), m = VK_NULL_HANDLE;
        if (descriptorPool)
            vkDestroyDescriptorPool(ctx.device, descriptorPool, ctx.allocator), descriptorPool = VK_NULL_HANDLE;
        if (pipelineLayout)
            vkDestroyPipelineLayout(ctx.device, pipelineLayout, ctx.allocator), pipelineLayout = VK_NULL_HANDLE;
        if (setLayout) vkDestroyDescriptorSetLayout(ctx.device, setLayout, ctx.allocator), setLayout = VK_NULL_HANDLE;
        if (packedSampler) vkDestroySampler(ctx.device, packedSampler, ctx.allocator), packedSampler = VK_NULL_HANDLE;
        releaseScratch();
        set = VK_NULL_HANDLE;
        destroy(dummyPacked);
        destroy(dummyNormalized);
        if (paramsMapped) vkUnmapMemory(ctx.device, params.memory), paramsMapped = nullptr;
        destroy(params);
    }

    void writeParams(const std::array<float, 3>& wb) {
        const float inputMode = float(static_cast<uint32_t>(cfg.inputMode));
        const auto colours = cfaColours(cfg.pattern);
        for (size_t i = 0; i < tiles.size(); ++i) {
            const Tile& t = tiles[i];
            TileParams p{};
            p.srcOriginX = t.srcX, p.srcOriginY = t.srcY, p.srcWidth = t.srcW, p.srcHeight = t.srcH;
            p.outOriginX = t.outX, p.outOriginY = t.outY, p.outWidth = t.outW, p.outHeight = t.outH;
            p.cfa00 = colours[0], p.cfa10 = colours[1], p.cfa01 = colours[2], p.cfa11 = colours[3];
            p.white = 1.0f;
            p.wbR = wb[0], p.wbG = wb[1], p.wbB = wb[2];
            p.color[0] = p.color[4] = p.color[8] = 1.0f;
            p.sourceIsFloat = 1.0f;
            p.outputScale = cfg.outputScale;
            p.outputAlpha = cfg.outputAlpha;
            p.inputMode = inputMode;
            p.inputWidth = float(cfg.width);
            p.pattern = float(static_cast<uint32_t>(cfg.pattern));
            p.reserved = float(cfg.height);  // finish: the image border
            const VkDeviceSize offset = (i / batchTiles) * batchParamStride + (i % batchTiles) * sizeof(TileParams);
            std::memcpy(static_cast<char*>(paramsMapped) + offset, &p, sizeof(p));
        }
    }

    // packedView == VK_NULL_HANDLE selects the float buffer input.
    void bindBatch(VkImageView packedView, VkImageLayout packedLayout, const BufferView& floatInput,
                   const LinearRgbImage& out) {
        VkDescriptorBufferInfo src{source.buffer, 0, VK_WHOLE_SIZE};
        VkDescriptorBufferInfo prm{params.buffer, 0, sizeof(TileParams) * batchTiles};
        VkDescriptorBufferInfo scr{scratch.buffer, 0, VK_WHOLE_SIZE};
        VkDescriptorImageInfo packed{packedSampler, packedView ? packedView : dummyPacked.view,
                                     packedView ? packedLayout : VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo cfa{floatInput.buffer ? floatInput.buffer : dummyNormalized.buffer,
                                   floatInput.buffer ? floatInput.offset : 0,
                                   floatInput.buffer ? floatInput.range : VK_WHOLE_SIZE};
        VkDescriptorImageInfo target{VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL};
        std::array<VkWriteDescriptorSet, 6> w{};
        const std::array<uint32_t, 6> bindings{0, 1, 3, 5, 6, 7};
        for (uint32_t i = 0; i < w.size(); ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = bindings[i];
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        w[0].pBufferInfo = &src;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        w[1].pBufferInfo = &prm;
        w[2].pBufferInfo = &scr;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[3].pImageInfo = &packed;
        w[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[4].pImageInfo = &target;
        w[5].pBufferInfo = &cfa;
        vkUpdateDescriptorSets(ctx.device, uint32_t(w.size()), w.data(), 0, nullptr);
    }

    static void computeBarrier(VkCommandBuffer cmd) {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb,
                             0, nullptr, 0, nullptr);
    }

    void record(VkCommandBuffer cmd, const PackedCfaImageView& in, const LinearRgbImage& out,
                const std::array<float, 3>& wb) {
        if (cmd == VK_NULL_HANDLE) throw std::runtime_error("AMaZE command buffer is null");
        if (cfg.inputMode != InputMode::PackedCfaRgba16fImage)
            throw std::runtime_error("AMaZE pipeline not configured for packed CFA input");
        if (in.rawWidth != cfg.width || in.rawHeight != cfg.height || in.pattern != cfg.pattern)
            throw std::runtime_error("AMaZE packed CFA raw dimensions/pattern mismatch");
        if (in.width != cfg.width / 2u || in.height != cfg.height / 2u)
            throw std::runtime_error("AMaZE packed CFA dimensions must be rawWidth/2 x rawHeight/2");
        if (in.image == VK_NULL_HANDLE || in.view == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE packed CFA image/view is null");
        if (in.format != VK_FORMAT_R16G16B16A16_SFLOAT) throw std::runtime_error("AMaZE packed CFA must be RGBA16F");
        if (in.layout != VK_IMAGE_LAYOUT_GENERAL) throw std::runtime_error("AMaZE packed CFA must be GENERAL");
        recordTiles(cmd, in.view, in.layout, {}, out, wb);
    }

    void record(VkCommandBuffer cmd, const NormalizedBayerBufferView& in, const LinearRgbImage& out,
                const std::array<float, 3>& wb) {
        if (cmd == VK_NULL_HANDLE) throw std::runtime_error("AMaZE command buffer is null");
        if (cfg.inputMode != InputMode::NormalizedFloatBuffer)
            throw std::runtime_error("AMaZE pipeline not configured for normalized buffer input");
        if (in.width != cfg.width || in.height != cfg.height || in.pattern != cfg.pattern)
            throw std::runtime_error("AMaZE normalized input mismatch");
        if (in.buffer.buffer == VK_NULL_HANDLE) throw std::runtime_error("AMaZE normalized input buffer is null");
        const VkDeviceSize needed = VkDeviceSize(cfg.width) * cfg.height * sizeof(float);
        BufferView view = in.buffer;
        if (view.range == VK_WHOLE_SIZE) view.range = needed;
        if (view.range < needed) throw std::runtime_error("AMaZE normalized input buffer is too small");
        recordTiles(cmd, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, view, out, wb);
    }

    void recordTiles(VkCommandBuffer cmd, VkImageView packedView, VkImageLayout packedLayout, const BufferView& floatInput,
                     const LinearRgbImage& out, const std::array<float, 3>& wb) {
        if (out.image == VK_NULL_HANDLE || out.view == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE output image/view is null");
        if (out.width != cfg.width || out.height != cfg.height)
            throw std::runtime_error("AMaZE output dimensions do not match pipeline");
        if (out.format != VK_FORMAT_R16G16B16A16_SFLOAT) throw std::runtime_error("AMaZE output must be RGBA16F");
        if (out.layout != VK_IMAGE_LAYOUT_GENERAL) throw std::runtime_error("AMaZE output must be GENERAL");
        for (float g : wb)
            if (!std::isfinite(g) || !(g > 0.0f)) throw std::runtime_error("AMaZE white balance must be finite > 0");
        if (dummyPacked.image && !dummyLayoutReady) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dummyPacked.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &b);
            dummyLayoutReady = true;
        }
        writeParams(wb);
        bindBatch(packedView, packedLayout, floatInput, out);
        computeBarrier(cmd);  // covers scratch reuse after a preceding frame
        for (size_t first = 0; first < tiles.size(); first += batchTiles) {
            const uint32_t count = uint32_t(std::min<size_t>(batchTiles, tiles.size() - first));
            // Each dispatch covers the batch's largest tile; shaders bound-check per tile.
            uint32_t srcW = 0, srcH = 0, outW = 0, outH = 0;
            for (size_t k = 0; k < count; ++k) {
                const Tile& t = tiles[first + k];
                srcW = std::max(srcW, t.srcW), srcH = std::max(srcH, t.srcH);
                outW = std::max(outW, t.outW), outH = std::max(outH, t.outH);
            }
            const uint32_t offset = uint32_t((first / batchTiles) * batchParamStride);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 1, &offset);
            for (size_t pass = 0; pass < kPasses.size(); ++pass) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[pass]);
                if (pass == kChoosePass) {
                    vkCmdDispatch(cmd, (2 * (srcW + srcH) + kChooseLocal - 1) / kChooseLocal, 1, count);
                } else if (pass == kHvwtPass || pass == kPmwtPass) {
                    vkCmdDispatch(cmd, 1, 1, count);
                } else {
                    const uint32_t w = coversOutput(pass) ? outW : srcW;
                    const uint32_t h = coversOutput(pass) ? outH : srcH;
                    const uint32_t threadsX = halfWidth(pass) ? (w + 1) / 2 : w;
                    vkCmdDispatch(cmd, (threadsX + kLocal - 1) / kLocal, (h + kLocal - 1) / kLocal, count);
                }
                computeBarrier(cmd);
                if (passHook) passHook(cmd, uint32_t(pass));
            }
            if (commandBoundary)
                cmd = commandBoundary();
            else if (passBoundary)
                passBoundary();
        }
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Fast path: AMaZE passes derived from PhotonCamera by Eszdman (shaders/fast, see ../NOTICE.md) on large tiles. Twelve parallel passes per tile, packed
// half storage buffers, no in-place chains. One window is the tile interior plus a 32 px skirt on every side.
// ---------------------------------------------------------------------------------------------------------------
struct AmazePipeline::FastImpl {
    static constexpr int kSkirt = 32;
    static constexpr uint32_t kLocalX = 16, kLocalY = 8;
    enum Res : int { Grad, CdA, Cd2, CdB, Nyq, Wt, Nt, kResCount, kInput = 100, kOutput = 101 };
    enum class Kind { Buffer, Sampler, Image };
    struct Binding {
        Kind kind;
        int res;
    };
    enum class Extent { Window, Pairs, Interior };
    struct PassSpec {
        const char* shader;
        Extent extent;
        std::vector<Binding> bindings;
    };
    struct Push {
        int32_t window[2], image[2], origin[2], tile[2], inner[2], pad[2];
        int32_t fc[4], comp[4];
        float wb[4], out[4];
    };
    static_assert(sizeof(Push) == 112, "AMaZE fast push constants changed");

    VulkanContext ctx{};
    ShaderProvider shaders;
    PipelineConfig cfg{};
    std::function<void()> passBoundary;
    std::function<void(VkCommandBuffer, uint32_t)> passHook;
    std::function<VkCommandBuffer()> commandBoundary;

    uint32_t interiorX = 0, interiorY = 0, windowX = 0, windowY = 0;
    std::vector<PassSpec> specs;
    std::array<OwnedBuffer, kResCount> res{};
    OwnedBuffer dummyBuffer;
    OwnedImage dummyImage;
    bool dummyReady = false;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSetLayout> setLayouts;
    std::vector<VkPipelineLayout> pipeLayouts;
    std::vector<VkShaderModule> modules;
    std::vector<VkPipeline> pipelines;
    std::vector<VkDescriptorSet> sets;
    uint64_t liveBytes = 0, peakBytes = 0;

    static uint32_t interiorLength(uint32_t length, uint32_t tile) {
        const uint32_t tiles = 1 + (length - 1) / tile;
        return 2 * (1 + (length / 2 - 1) / tiles);
    }

    FastImpl(VulkanContext c, ShaderProvider sp, PipelineConfig pc) : ctx(c), shaders(std::move(sp)), cfg(pc) {
        if (ctx.physicalDevice == VK_NULL_HANDLE || ctx.device == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE VulkanContext requires physicalDevice and device");
        if (!shaders) throw std::runtime_error("AMaZE ShaderProvider is empty");
        const uint32_t tile = std::max<uint32_t>(64u, cfg.fastTile & ~1u);
        interiorX = interiorLength(cfg.width, tile);
        interiorY = interiorLength(cfg.height, tile);
        windowX = interiorX + 2 * kSkirt;
        windowY = interiorY + 2 * kSkirt;
        try {
            create();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~FastImpl() { cleanup(); }

    OwnedBuffer makeBuffer(VkDeviceSize bytes) {
        OwnedBuffer o{};
        o.size = bytes;
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(ctx.device, &bi, ctx.allocator, &o.buffer), "AMaZE vkCreateBuffer failed");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(ctx.device, o.buffer, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = memoryType(ctx.physicalDevice, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(ctx.device, &ai, ctx.allocator, &o.memory), "AMaZE vkAllocateMemory failed");
        check(vkBindBufferMemory(ctx.device, o.buffer, o.memory, 0), "AMaZE vkBindBufferMemory failed");
        o.allocationBytes = mr.size;
        liveBytes += mr.size;
        peakBytes = std::max(peakBytes, liveBytes);
        return o;
    }
    void destroy(OwnedBuffer& o) {
        if (o.buffer) vkDestroyBuffer(ctx.device, o.buffer, ctx.allocator);
        if (o.memory) vkFreeMemory(ctx.device, o.memory, ctx.allocator);
        liveBytes -= o.allocationBytes;
        o = {};
    }
    OwnedImage makeDummyImage() {
        OwnedImage o{};
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        ci.extent = {1, 1, 1};
        ci.mipLevels = ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check(vkCreateImage(ctx.device, &ci, ctx.allocator, &o.image), "AMaZE vkCreateImage failed");
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(ctx.device, o.image, &mr);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = memoryType(ctx.physicalDevice, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkAllocateMemory(ctx.device, &ai, ctx.allocator, &o.memory), "AMaZE vkAllocateMemory(image) failed");
        check(vkBindImageMemory(ctx.device, o.image, o.memory, 0), "AMaZE vkBindImageMemory failed");
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = o.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ci.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(ctx.device, &vi, ctx.allocator, &o.view), "AMaZE vkCreateImageView failed");
        o.allocationBytes = mr.size;
        liveBytes += mr.size;
        peakBytes = std::max(peakBytes, liveBytes);
        return o;
    }
    void destroy(OwnedImage& o) {
        if (o.view) vkDestroyImageView(ctx.device, o.view, ctx.allocator);
        if (o.image) vkDestroyImage(ctx.device, o.image, ctx.allocator);
        if (o.memory) vkFreeMemory(ctx.device, o.memory, ctx.allocator);
        liveBytes -= o.allocationBytes;
        o = {};
    }

    void buildSpecs() {
        const bool packed = cfg.inputMode == InputMode::PackedCfaRgba16fImage;
        const Binding in = packed ? Binding{Kind::Sampler, kInput} : Binding{Kind::Buffer, kInput};
        auto B = [](int r) { return Binding{Kind::Buffer, r}; };
        specs = {
            {packed ? "amazef_gradcd_packed.comp" : "amazef_gradcd.comp", Extent::Window, {in, B(Grad), B(CdA), B(CdB)}},
            {"amazef_bound.comp", Extent::Window, {B(CdA), B(Grad), B(Cd2)}},
            {"amazef_hvwt.comp", Extent::Pairs, {B(Cd2), B(CdB), B(Grad), B(Wt), B(Nt)}},
            {"amazef_nyq2.comp", Extent::Pairs, {B(Nt), B(Nyq)}},
            {"amazef_area.comp", Extent::Pairs, {B(Nyq), B(Grad), B(Wt)}},
            {"amazef_green.comp", Extent::Pairs, {B(Wt), B(Cd2), B(Nyq), B(Grad), B(CdA), B(Nt)}},
            {"amazef_nyqref.comp", Extent::Pairs, {B(CdA), B(Cd2), B(Nyq), B(Grad), B(CdB)}},
            {"amazef_rbpm.comp", Extent::Pairs, {B(Grad), B(Cd2)}},
            {"amazef_pmrbint.comp", Extent::Pairs, {B(Cd2), B(Grad), B(Nyq)}},
            {"amazef_gcorr.comp", Extent::Pairs, {B(Nyq), B(CdB), B(Nt), B(Grad), B(Cd2)}},
            {"amazef_chroma.comp", Extent::Pairs, {B(Cd2), B(Grad)}},
            {"amazef_final.comp", Extent::Interior, {B(Grad), B(Nt), {Kind::Image, kOutput}}},
        };
    }

    void create() {
        buildSpecs();
        const VkDeviceSize win = VkDeviceSize(windowX) * windowY;
        const VkDeviceSize pairs = VkDeviceSize(windowX / 2) * windowY;
        res[Grad] = makeBuffer(win * 8);
        res[CdA] = makeBuffer(win * 8);
        res[Cd2] = makeBuffer(win * 8);
        res[CdB] = makeBuffer(win * 4);
        res[Nyq] = makeBuffer(win * 4);  // scalar flags (pairs) first, later reused as the packed half pair plane
        res[Wt] = makeBuffer(pairs * 4);
        res[Nt] = makeBuffer(pairs * 4);
        dummyBuffer = makeBuffer(16);
        dummyImage = makeDummyImage();

        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = si.minFilter = VK_FILTER_NEAREST;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(ctx.device, &si, ctx.allocator, &sampler), "AMaZE vkCreateSampler failed");

        const size_t n = specs.size();
        setLayouts.assign(n, VK_NULL_HANDLE);
        pipeLayouts.assign(n, VK_NULL_HANDLE);
        modules.assign(n, VK_NULL_HANDLE);
        pipelines.assign(n, VK_NULL_HANDLE);
        sets.assign(n, VK_NULL_HANDLE);
        uint32_t buffers = 0;
        for (const auto& sp : specs)
            for (const auto& b : sp.bindings) buffers += b.kind == Kind::Buffer;
        std::array<VkDescriptorPoolSize, 3> ps{{{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, buffers},
                                                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
                                                {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}}};
        VkDescriptorPoolCreateInfo dpi{};
        dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpi.maxSets = uint32_t(n);
        dpi.poolSizeCount = uint32_t(ps.size());
        dpi.pPoolSizes = ps.data();
        check(vkCreateDescriptorPool(ctx.device, &dpi, ctx.allocator, &pool), "AMaZE descriptor pool failed");

        for (size_t i = 0; i < n; ++i) {
            std::vector<VkDescriptorSetLayoutBinding> lb;
            for (size_t k = 0; k < specs[i].bindings.size(); ++k) {
                const Kind kind = specs[i].bindings[k].kind;
                const VkDescriptorType type = kind == Kind::Buffer    ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                              : kind == Kind::Sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                                      : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                lb.push_back({uint32_t(k), type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
            }
            VkDescriptorSetLayoutCreateInfo sl{};
            sl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            sl.bindingCount = uint32_t(lb.size());
            sl.pBindings = lb.data();
            check(vkCreateDescriptorSetLayout(ctx.device, &sl, ctx.allocator, &setLayouts[i]), "AMaZE set layout failed");
            VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
            VkPipelineLayoutCreateInfo pl{};
            pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pl.setLayoutCount = 1;
            pl.pSetLayouts = &setLayouts[i];
            pl.pushConstantRangeCount = 1;
            pl.pPushConstantRanges = &pcr;
            check(vkCreatePipelineLayout(ctx.device, &pl, ctx.allocator, &pipeLayouts[i]), "AMaZE pipeline layout failed");
            VkDescriptorSetAllocateInfo dai{};
            dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dai.descriptorPool = pool;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &setLayouts[i];
            check(vkAllocateDescriptorSets(ctx.device, &dai, &sets[i]), "AMaZE descriptor set allocation failed");

            auto words = shaders(specs[i].shader);
            if (words.empty()) throw std::runtime_error(std::string("AMaZE empty SPIR-V: ") + specs[i].shader);
            VkShaderModuleCreateInfo sm{};
            sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            sm.codeSize = words.size() * sizeof(uint32_t);
            sm.pCode = words.data();
            check(vkCreateShaderModule(ctx.device, &sm, ctx.allocator, &modules[i]), "AMaZE shader module failed");
            VkComputePipelineCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = modules[i];
            ci.stage.pName = "main";
            ci.layout = pipeLayouts[i];
            check(vkCreateComputePipelines(ctx.device, ctx.pipelineCache, 1, &ci, ctx.allocator, &pipelines[i]),
                  (std::string("AMaZE compute pipeline failed: ") + specs[i].shader).c_str());
        }
    }

    void cleanup() noexcept {
        if (ctx.device == VK_NULL_HANDLE) return;
        for (auto& p : pipelines)
            if (p) vkDestroyPipeline(ctx.device, p, ctx.allocator), p = VK_NULL_HANDLE;
        for (auto& m : modules)
            if (m) vkDestroyShaderModule(ctx.device, m, ctx.allocator), m = VK_NULL_HANDLE;
        if (pool) vkDestroyDescriptorPool(ctx.device, pool, ctx.allocator), pool = VK_NULL_HANDLE;
        for (auto& l : pipeLayouts)
            if (l) vkDestroyPipelineLayout(ctx.device, l, ctx.allocator), l = VK_NULL_HANDLE;
        for (auto& l : setLayouts)
            if (l) vkDestroyDescriptorSetLayout(ctx.device, l, ctx.allocator), l = VK_NULL_HANDLE;
        if (sampler) vkDestroySampler(ctx.device, sampler, ctx.allocator), sampler = VK_NULL_HANDLE;
        for (auto& r : res)
            if (r.buffer) destroy(r);
        if (dummyBuffer.buffer) destroy(dummyBuffer);
        if (dummyImage.image) destroy(dummyImage);
    }

    static void computeBarrier(VkCommandBuffer cmd) {
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb,
                             0, nullptr, 0, nullptr);
    }

    // Points every pass's descriptor set at the scratch buffers and this call's input and output.
    void bind(VkImageView packedView, VkImageLayout packedLayout, const BufferView& floatInput, const LinearRgbImage& out) {
        std::vector<VkDescriptorBufferInfo> bufInfos;
        std::vector<VkDescriptorImageInfo> imgInfos;
        std::vector<VkWriteDescriptorSet> writes;
        size_t total = 0;
        for (const auto& sp : specs) total += sp.bindings.size();
        bufInfos.reserve(total);
        imgInfos.reserve(total);
        writes.reserve(total);
        for (size_t i = 0; i < specs.size(); ++i) {
            for (size_t k = 0; k < specs[i].bindings.size(); ++k) {
                const Binding& b = specs[i].bindings[k];
                VkWriteDescriptorSet w{};
                w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w.dstSet = sets[i];
                w.dstBinding = uint32_t(k);
                w.descriptorCount = 1;
                if (b.kind == Kind::Buffer) {
                    if (b.res == kInput)
                        bufInfos.push_back({floatInput.buffer ? floatInput.buffer : dummyBuffer.buffer,
                                            floatInput.buffer ? floatInput.offset : 0,
                                            floatInput.buffer ? floatInput.range : VK_WHOLE_SIZE});
                    else
                        bufInfos.push_back({res[size_t(b.res)].buffer, 0, VK_WHOLE_SIZE});
                    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    w.pBufferInfo = &bufInfos.back();
                } else if (b.kind == Kind::Sampler) {
                    imgInfos.push_back({sampler, packedView ? packedView : dummyImage.view,
                                        packedView ? packedLayout : VK_IMAGE_LAYOUT_GENERAL});
                    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    w.pImageInfo = &imgInfos.back();
                } else {
                    imgInfos.push_back({VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL});
                    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    w.pImageInfo = &imgInfos.back();
                }
                writes.push_back(w);
            }
        }
        vkUpdateDescriptorSets(ctx.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
    }

    void recordTiles(VkCommandBuffer cmd, VkImageView packedView, VkImageLayout packedLayout, const BufferView& floatInput,
                     const LinearRgbImage& out, const std::array<float, 3>& wb) {
        if (cmd == VK_NULL_HANDLE) throw std::runtime_error("AMaZE command buffer is null");
        if (out.image == VK_NULL_HANDLE || out.view == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE output image/view is null");
        if (out.width != cfg.width || out.height != cfg.height)
            throw std::runtime_error("AMaZE output dimensions do not match pipeline");
        if (out.format != VK_FORMAT_R16G16B16A16_SFLOAT) throw std::runtime_error("AMaZE output must be RGBA16F");
        if (out.layout != VK_IMAGE_LAYOUT_GENERAL) throw std::runtime_error("AMaZE output must be GENERAL");
        for (float g : wb)
            if (!std::isfinite(g) || !(g > 0.0f)) throw std::runtime_error("AMaZE white balance must be finite > 0");
        if (!dummyReady) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = dummyImage.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
            dummyReady = true;
        }
        bind(packedView, packedLayout, floatInput, out);

        Push push{};
        push.window[0] = int32_t(windowX), push.window[1] = int32_t(windowY);
        push.image[0] = int32_t(cfg.width), push.image[1] = int32_t(cfg.height);
        push.inner[0] = push.inner[1] = kSkirt;
        const auto colours = cfaColours(cfg.pattern);
        for (int i = 0; i < 4; ++i) push.fc[i] = int32_t(colours[size_t(i)]);
        static constexpr int kComp[4][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {2, 3, 0, 1}, {3, 2, 1, 0}};
        const int pat = std::min<int>(static_cast<int>(static_cast<uint32_t>(cfg.pattern)), 3);
        for (int i = 0; i < 4; ++i) push.comp[i] = kComp[pat][i];
        push.wb[0] = wb[0], push.wb[1] = wb[1], push.wb[2] = wb[2];
        push.wb[3] = cfg.inputMode == InputMode::NormalizedFloatBuffer ? 1.0f / 255.0f : 1.0f;
        push.out[0] = cfg.outputScale, push.out[1] = cfg.outputAlpha;

        computeBarrier(cmd);  // covers scratch reuse after a preceding frame
        for (uint32_t y = 0; y < cfg.height; y += interiorY) {
            for (uint32_t x = 0; x < cfg.width; x += interiorX) {
                push.origin[0] = int32_t(x), push.origin[1] = int32_t(y);
                push.tile[0] = int32_t(std::min(interiorX, cfg.width - x));
                push.tile[1] = int32_t(std::min(interiorY, cfg.height - y));
                for (size_t pass = 0; pass < specs.size(); ++pass) {
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[pass]);
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayouts[pass], 0, 1, &sets[pass], 0,
                                            nullptr);
                    vkCmdPushConstants(cmd, pipeLayouts[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push), &push);
                    uint32_t ex = windowX, ey = windowY;
                    if (specs[pass].extent == Extent::Pairs) ex = windowX / 2;
                    if (specs[pass].extent == Extent::Interior) ex = interiorX, ey = interiorY;
                    vkCmdDispatch(cmd, (ex + kLocalX - 1) / kLocalX, (ey + kLocalY - 1) / kLocalY, 1);
                    computeBarrier(cmd);
                    if (passHook) passHook(cmd, uint32_t(pass));
                }
                if (commandBoundary)
                    cmd = commandBoundary();
                else if (passBoundary)
                    passBoundary();
            }
        }
    }

    void record(VkCommandBuffer cmd, const PackedCfaImageView& in, const LinearRgbImage& out,
                const std::array<float, 3>& wb) {
        if (cfg.inputMode != InputMode::PackedCfaRgba16fImage)
            throw std::runtime_error("AMaZE pipeline not configured for packed CFA input");
        if (in.rawWidth != cfg.width || in.rawHeight != cfg.height || in.pattern != cfg.pattern)
            throw std::runtime_error("AMaZE packed CFA raw dimensions/pattern mismatch");
        if (in.width != cfg.width / 2u || in.height != cfg.height / 2u)
            throw std::runtime_error("AMaZE packed CFA dimensions must be rawWidth/2 x rawHeight/2");
        if (in.image == VK_NULL_HANDLE || in.view == VK_NULL_HANDLE)
            throw std::runtime_error("AMaZE packed CFA image/view is null");
        if (in.format != VK_FORMAT_R16G16B16A16_SFLOAT) throw std::runtime_error("AMaZE packed CFA must be RGBA16F");
        if (in.layout != VK_IMAGE_LAYOUT_GENERAL) throw std::runtime_error("AMaZE packed CFA must be GENERAL");
        recordTiles(cmd, in.view, in.layout, {}, out, wb);
    }
    void record(VkCommandBuffer cmd, const NormalizedBayerBufferView& in, const LinearRgbImage& out,
                const std::array<float, 3>& wb) {
        if (cfg.inputMode != InputMode::NormalizedFloatBuffer)
            throw std::runtime_error("AMaZE pipeline not configured for normalized buffer input");
        if (in.width != cfg.width || in.height != cfg.height || in.pattern != cfg.pattern)
            throw std::runtime_error("AMaZE normalized input mismatch");
        if (in.buffer.buffer == VK_NULL_HANDLE) throw std::runtime_error("AMaZE normalized input buffer is null");
        const VkDeviceSize needed = VkDeviceSize(cfg.width) * cfg.height * sizeof(float);
        BufferView view = in.buffer;
        if (view.range == VK_WHOLE_SIZE) view.range = needed;
        if (view.range < needed) throw std::runtime_error("AMaZE normalized input buffer is too small");
        recordTiles(cmd, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, view, out, wb);
    }
};


bool AmazePipeline::validateConfig(const PipelineConfig& c, const char** reason) noexcept {
    const char* why = nullptr;
    if (c.width < 32u || c.height < 32u)
        why = "AMaZE requires width and height >= 32";
    else if (c.inputMode == InputMode::PackedCfaRgba16fImage && ((c.width & 1u) || (c.height & 1u)))
        why = "AMaZE packed CFA input requires even raw dimensions";
    else if (c.tileSlots == 0u)
        why = "AMaZE requires at least one tile slot";
    else if (!std::isfinite(c.outputScale) || !std::isfinite(c.outputAlpha))
        why = "outputScale and outputAlpha must be finite";
    if (reason) *reason = why;
    return why == nullptr;
}

AmazePipeline::AmazePipeline(VulkanContext c, ShaderProvider s, PipelineConfig p) {
    // The fast path needs an even size of at least two windows' worth of margin; anything else uses the exact path.
    if (p.fast && !(p.width & 1u) && !(p.height & 1u) && p.width >= 64u && p.height >= 64u) {
        fast_ = std::make_unique<FastImpl>(c, std::move(s), p);
    } else {
        p.fast = false;
        impl_ = std::make_unique<Impl>(c, std::move(s), p);
    }
}
AmazePipeline::~AmazePipeline() = default;
void AmazePipeline::record(VkCommandBuffer c, const PackedCfaImageView& i, const LinearRgbImage& o,
                           const std::array<float, 3>& wb) {
    if (fast_) return fast_->record(c, i, o, wb);
    impl_->record(c, i, o, wb);
}
void AmazePipeline::record(VkCommandBuffer c, const NormalizedBayerBufferView& i, const LinearRgbImage& o,
                           const std::array<float, 3>& wb) {
    if (fast_) return fast_->record(c, i, o, wb);
    impl_->record(c, i, o, wb);
}
void AmazePipeline::setPassBoundary(std::function<void()> boundary) {
    (fast_ ? fast_->passBoundary : impl_->passBoundary) = std::move(boundary);
}
void AmazePipeline::setPassHook(std::function<void(VkCommandBuffer, uint32_t)> hook) {
    (fast_ ? fast_->passHook : impl_->passHook) = std::move(hook);
}
void AmazePipeline::setCommandBoundary(std::function<VkCommandBuffer()> boundary) {
    (fast_ ? fast_->commandBoundary : impl_->commandBoundary) = std::move(boundary);
}
const PipelineConfig& AmazePipeline::config() const { return fast_ ? fast_->cfg : impl_->cfg; }
uint64_t AmazePipeline::currentAllocatedBytes() const { return fast_ ? fast_->liveBytes : impl_->liveBytes; }
uint64_t AmazePipeline::peakAllocatedBytes() const { return fast_ ? fast_->peakBytes : impl_->peakBytes; }

}  // namespace amaze
