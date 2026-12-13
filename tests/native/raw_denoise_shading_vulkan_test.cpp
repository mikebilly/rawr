// Shading-aware noise model of the wavelet denoise (raw_denoise::DenoiseParams::shadingGains), multiframe chroma settings:
//  - a map of gain 1 everywhere is bit-identical to no map (the shading path changes nothing but the gain);
//  - an input shaded by a uniform gain G, denoised with that map, is G times the unshaded input's result: a shaded corner
//    is denoised exactly like the centre;
//  - the same shaded input without the map (the old model, blind to the gain) keeps clearly more colour noise.
// Requires a Vulkan device (MoltenVK on macOS).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>

#include "denoise_img_atrous.h"
#include "denoise_img_backtransform.h"
#include "denoise_img_precondition.h"
#include "denoise_img_threshold.h"
#include "raw_denoise/DenoisePipeline.hpp"
#include "vk_test_common.hpp"

namespace {

constexpr uint32_t kW = 640, kH = 480;
constexpr float kA = 0.0054f / 4.0f, kB = 0.000126f / 4.0f;   // a weak sensor's model over a 4-frame merge
constexpr float kWb[3] = {2.0f, 1.0f, 1.6666667f};

uint16_t toHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int exp = int((x >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = x & 0x7fffffu;
    if (exp <= 0) return uint16_t(sign);   // flush tiny values (the test stays far above them)
    if (exp >= 31) return uint16_t(sign | 0x7c00u);
    const uint32_t round = mant & 0x1fffu;
    mant >>= 13;
    uint32_t h = sign | (uint32_t(exp) << 10) | mant;
    if (round > 0x1000u || (round == 0x1000u && (mant & 1u))) ++h;   // round to nearest even
    return uint16_t(h);
}

// Neutral grey under the white balance (two levels) with a coloured patch, plus noise of the model, pre-WB linear RGBA.
std::vector<float> scene() {
    std::vector<float> img(size_t(kW) * kH * 4);
    std::mt19937 rng(1234u);
    std::normal_distribution<float> n(0.0f, 1.0f);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const float level = x < kW / 2 ? 0.02f : 0.08f;
            float wbRgb[3] = {level, level, level};
            if (x > 400 && x < 480 && y > 200 && y < 280) wbRgb[0] *= 1.6f;   // a reddish patch
            float* p = &img[(size_t(y) * kW + x) * 4];
            for (int c = 0; c < 3; ++c) {
                const float v = wbRgb[c] / kWb[c];
                p[c] = v + std::sqrt(kA * v + kB) * n(rng);
            }
            p[3] = 1.0f;
        }
    return img;
}

struct Runner {
    vktest::Ctx c = vktest::ctx();
    std::unique_ptr<raw_denoise::DenoisePipeline> pipeOwner = std::make_unique<raw_denoise::DenoisePipeline>(
        c.pd, c.dev,
                                      raw_denoise::DenoiseShaders{
                                          {reinterpret_cast<const uint32_t*>(denoise_img_precondition_spv),
                                           denoise_img_precondition_spv_size / 4u},
                                          {reinterpret_cast<const uint32_t*>(denoise_img_atrous_spv),
                                           denoise_img_atrous_spv_size / 4u},
                                          {reinterpret_cast<const uint32_t*>(denoise_img_threshold_spv),
                                           denoise_img_threshold_spv_size / 4u},
                                          {reinterpret_cast<const uint32_t*>(denoise_img_backtransform_spv),
                                           denoise_img_backtransform_spv_size / 4u}});
    raw_denoise::DenoisePipeline& pipe = *pipeOwner;
    ~Runner() {
        pipeOwner.reset();   // before the device goes
        vktest::delCtx(c);
    }

    // Denoises rgba (pre-WB linear) with the multiframe chroma settings and an optional shading map.
    std::vector<float> run(const std::vector<float>& rgba, const std::vector<float>* map, uint32_t mapW, uint32_t mapH) {
        const VkImageUsageFlags usage =
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        vktest::Img in = vktest::mkImg(c.pd, c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
        vktest::Img out = vktest::mkImg(c.pd, c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
        const VkDeviceSize bytes = VkDeviceSize(kW) * kH * 8u;
        vktest::Buf stage = vktest::mkBuf(c.pd, c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        void* mapped = nullptr;
        vktest::ck(vkMapMemory(c.dev, stage.m, 0, bytes, 0, &mapped), "map");
        auto* h = static_cast<uint16_t*>(mapped);
        for (size_t i = 0; i < rgba.size(); ++i) h[i] = toHalf(rgba[i]);
        VkCommandPool pool{};
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.queueFamilyIndex = c.qf;
        vktest::ck(vkCreateCommandPool(c.dev, &pci, nullptr, &pool), "pool");
        VkCommandBuffer cmd{};
        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        vktest::ck(vkAllocateCommandBuffers(c.dev, &cai, &cmd), "cmd");
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        vktest::ck(vkBeginCommandBuffer(cmd, &bi), "begin");
        auto layout = [&](VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = src;
            b.dstAccessMask = dst;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &b);
        };
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {kW, kH, 1};
        layout(in.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdCopyBufferToImage(cmd, stage.b, in.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        layout(in.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_ACCESS_SHADER_READ_BIT);
        layout(out.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
        raw_denoise::DenoiseParams p{};
        p.strength = 1.0f;
        p.shadows = 1.0f;
        p.noiseA = kA;
        p.noiseB = kB;
        p.whiteBalance = {kWb[0], kWb[1], kWb[2]};
        p.maxScale = 7;
        p.forceY = 0.0f;
        p.edgeK = 0.2f;
        p.wbColourAxes = true;
        p.noiseThresholdUv = 0.75f;
        p.garrote = true;
        p.tileSize = 256;   // several tiles: the gain is sampled per tile in both passes
        if (map) {
            p.shadingGains = map->data();
            p.shadingWidth = mapW;
            p.shadingHeight = mapH;
        }
        pipe.record(cmd, in.v, out.v, kW, kH, p);
        layout(out.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
               VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(cmd, out.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage.b, 1, &region);
        vktest::ck(vkEndCommandBuffer(cmd), "end");
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
        vktest::ck(vkQueueWaitIdle(c.q), "wait");
        std::vector<float> res(rgba.size());
        for (size_t i = 0; i < res.size(); ++i) res[i] = vktest::halfToFloat(h[i]);
        vkUnmapMemory(c.dev, stage.m);
        vkDestroyCommandPool(c.dev, pool, nullptr);
        vktest::delBuf(c.dev, stage);
        vktest::delImg(c.dev, in);
        vktest::delImg(c.dev, out);
        return res;
    }
};

// Colour noise left: rms of the white-balanced colour (each channel minus the mean of the three) minus its 9 x 9 mean,
// over the flat grey of the right half (the reddish patch excluded).
double colourNoise(const std::vector<float>& img, float scale) {
    std::vector<double> chroma(size_t(kW) * kH * 3);
    for (size_t i = 0; i < size_t(kW) * kH; ++i) {
        double v[3];
        for (int c = 0; c < 3; ++c) v[c] = img[i * 4 + c] * kWb[c] / scale;
        const double m = (v[0] + v[1] + v[2]) / 3.0;
        for (int c = 0; c < 3; ++c) chroma[i * 3 + c] = v[c] - m;
    }
    double sum = 0.0;
    size_t n = 0;
    for (uint32_t y = 20; y < kH - 20; ++y)
        for (uint32_t x = kW / 2 + 20; x < kW - 20; ++x) {
            if (x > 380 && x < 500 && y > 180 && y < 300) continue;
            for (int c = 0; c < 3; ++c) {
                double mean = 0.0;
                for (int dy = -4; dy <= 4; ++dy)
                    for (int dx = -4; dx <= 4; ++dx) mean += chroma[(size_t(y + dy) * kW + (x + dx)) * 3 + c];
                const double d = chroma[(size_t(y) * kW + x) * 3 + c] - mean / 81.0;
                sum += d * d;
                ++n;
            }
        }
    return std::sqrt(sum / double(n));
}

}  // namespace

int main() {
    try {
        Runner r;
        const std::vector<float> base = scene();
        int failures = 0;

        // 1. Unit map: bit-identical to no map.
        const std::vector<float> plain = r.run(base, nullptr, 0, 0);
        const std::vector<float> unit(5 * 4 * 4, 1.0f);
        const std::vector<float> withUnit = r.run(base, &unit, 5, 4);
        size_t differ = 0;
        for (size_t i = 0; i < plain.size(); ++i) differ += plain[i] != withUnit[i];
        std::printf("unit map vs no map: %zu values differ\n", differ);
        if (differ) ++failures;

        // 2. Uniform gain G with the map = G x the unshaded result.
        const float G = 2.5f;
        std::vector<float> shaded = base;
        for (size_t i = 0; i < shaded.size(); ++i)
            if (i % 4 != 3) shaded[i] *= G;
        const std::vector<float> map(5 * 4 * 4, G);
        const std::vector<float> aware = r.run(shaded, &map, 5, 4);
        // Not exact: the shaded input rounds to fp16 differently, which can move a coefficient across a threshold.
        std::vector<double> rels;
        double sumRel = 0.0;
        for (size_t i = 0; i < aware.size(); ++i) {
            if (i % 4 == 3) continue;
            const double ref = double(plain[i]) * G;
            rels.push_back(std::abs(aware[i] - ref) / std::max(std::abs(ref), 0.005 * G));   // floor: values near 0
            sumRel += rels.back();
        }
        const size_t k = size_t(0.99 * double(rels.size()));
        std::nth_element(rels.begin(), rels.begin() + long(k), rels.end());
        const double meanRel = sumRel / double(rels.size()), p99 = rels[k];
        std::printf("gain %.1f with the map vs gain x unshaded: mean rel %.2e p99 rel %.2e\n", G, meanRel, p99);
        if (!(meanRel < 2e-3 && p99 < 0.01)) ++failures;

        // 3. Without the map the shaded input keeps clearly more colour noise (the blotchy corners the map fixes).
        const std::vector<float> blind = r.run(shaded, nullptr, 0, 0);
        const double nPlain = colourNoise(plain, 1.0f), nAware = colourNoise(aware, G), nBlind = colourNoise(blind, G);
        std::printf("colour noise left (unshaded units): unshaded %.3e  shaded+map %.3e  shaded without map %.3e\n", nPlain,
                    nAware, nBlind);
        if (!(std::abs(nAware - nPlain) < 0.02 * nPlain && nBlind > 1.2 * nPlain)) ++failures;

        std::printf(failures ? "FAIL\n" : "PASS\n");
        return failures ? 1 : 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL %s\n", e.what());
        return 1;
    }
}
