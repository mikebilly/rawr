// On-device (and desktop) check of the Rexture merge: runs a burst in the replay tool's `rawburst:` layout through the
// production coordinator, optionally dumps every stage for the NumPy comparison, or times the merge
// against HDR+ Quality. No camera, no app: an NDK executable pushed with adb.
//   rexture_device_check DIR [--merge rexture|hdrplus-freq] [--frames N] [--noise-ab A,B] [--dump-stages OUT] [--dump-final OUT] [--lazy 0|1]
//                        [--inject-flow DUMPDIR] [--repeat K] [--scores] [--detail-restore 0|1] [--native-rgb 0|1]
// --native-rgb times the app's native-RGB JPEG input step after the merge (prepareRgb, site chroma off / on), K times.
// --frames N cycles the burst's frames to N (timing only: repeated frames align trivially but cost the same).
#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/raw_gpu_pipeline/RextureFrameScorer.h>
#include <rawr/raw_gpu_pipeline/RextureRecorder.h>
#include <rawr/raw_multiframe_output/MultiframeOutputAdapter.h>
#include <raw_demosaic/EmbeddedShaders.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <atomic>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#ifdef RAWR_HAVE_ALIGN_CPU
#include "CpuAlignFeed.h"
#endif
#include "RextureStageObserver.h"
#include "StageDump.h"
#include "vk_test_common.hpp"

namespace {
using Clock = std::chrono::steady_clock;
using namespace rawr::raw_gpu_pipeline;

// --lazy loads frames on the prefetch thread while the merge submits on the same queue.
std::mutex& queueMutex() {
    static std::mutex m;
    return m;
}

struct Commands {
    std::mutex commandMutex;
    VkDevice device{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fence{};
    explicit Commands(const vktest::Ctx& c) : device(c.dev) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = c.qf;
        vktest::ck(vkCreateCommandPool(device, &pi, nullptr, &pool), "command pool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vktest::ck(vkAllocateCommandBuffers(device, &ai, &command), "command buffer");
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vktest::ck(vkCreateFence(device, &fi, nullptr, &fence), "fence");
    }
    ~Commands() {
        if (fence) vkDestroyFence(device, fence, nullptr);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
    }
    template <typename F> void submit(VkQueue queue, F&& record) {
        // Lazy frame uploads and stage readbacks share this command buffer and fence.
        std::lock_guard<std::mutex> commandLock(commandMutex);
        vktest::ck(vkResetCommandBuffer(command, 0), "reset command");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vktest::ck(vkBeginCommandBuffer(command, &bi), "begin command");
        record(command);
        vktest::ck(vkEndCommandBuffer(command), "end command");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command;
        vktest::ck(vkResetFences(device, 1, &fence), "reset fence");
        {
            std::lock_guard<std::mutex> lock(queueMutex());
            vktest::ck(vkQueueSubmit(queue, 1, &si, fence), "queue submit");
        }
        vktest::ck(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "fence wait");
    }
};

std::map<std::string, std::string> keyValues(const std::string& path, char sep) {
    std::map<std::string, std::string> out;
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::string line;
    while (std::getline(in, line)) {
        const auto at = line.find(sep);
        if (at != std::string::npos) out[line.substr(0, at)] = line.substr(at + 1);
    }
    return out;
}

std::vector<float> csvFloats(const std::string& text, std::size_t n) {
    std::vector<float> v;
    std::istringstream in(text);
    std::string item;
    while (std::getline(in, item, ',') && v.size() < n) v.push_back(std::stof(item));
    if (v.size() != n) throw std::runtime_error("bad list: " + text);
    return v;
}

long peakRssKb() {  // VmHWM of this process (Linux / Android); 0 elsewhere
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line))
        if (line.rfind("VmHWM:", 0) == 0) return std::stol(line.substr(6));
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    try {
        std::string dir, merge = "rexture", dumpDir, dumpFinalDir, dumpFlagsDir, inject, noiseAb;
        int frames = 0, repeat = 1;
        bool pipelined = false;
        bool scores = false;
        bool lazy = false;           // --lazy: load and release frames on demand, as the app does from its journal
        bool detailRestore = false;   // --detail-restore (the app's Rexturation, off by default)
        bool movingRestore = true;    // --moving (moving-texture restore, on by default)
        int nativeRgb = -1;           // --native-rgb 0|1: time the native-RGB prepare step after the merge
        bool amazePath = false;       // --amaze-path: time the other JPEG input (re-mosaic prepare + AMaZE) after the merge
        int cpuAlign = 0;             // --cpu-align N: companions aligned on the CPU (N threads) from the far end of the burst, the GPU does the rest
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto need = [&]() { if (i + 1 >= argc) throw std::invalid_argument("missing value for " + a); return std::string(argv[++i]); };
            if (a == "--merge") merge = need();
            else if (a == "--frames") frames = std::stoi(need());
            else if (a == "--noise-ab") noiseAb = need();
            else if (a == "--dump-stages") dumpDir = need();
            else if (a == "--dump-final") dumpFinalDir = need();
            else if (a == "--dump-flags") dumpFlagsDir = need();
            else if (a == "--inject-flow") inject = need();
            else if (a == "--repeat") repeat = std::stoi(need());
            else if (a == "--pipelined") pipelined = std::stoi(need()) != 0;   // queued companion chunks, as the app on Adreno
            else if (a == "--scores") scores = true;
            else if (a == "--lazy") lazy = std::stoi(need()) != 0;
            else if (a == "--detail-restore") detailRestore = std::stoi(need()) != 0;
            else if (a == "--moving") movingRestore = std::stoi(need()) != 0;
            else if (a == "--native-rgb") nativeRgb = std::stoi(need());
            else if (a == "--amaze-path") amazePath = true;
            else if (a == "--cpu-align") cpuAlign = std::stoi(need());
            else if (a == "--strip-rows")   // the grain pass's strip height: the output must not depend on it
                rawr::raw_gpu_pipeline::RextureRecorder::setStripRowsForTesting(std::uint32_t(std::stoul(need())));
            else if (a.rfind("--", 0) == 0) throw std::invalid_argument("unknown flag " + a);
            else dir = a;
        }
        if (dir.empty()) throw std::invalid_argument("usage: rexture_device_check DIR [options]");
        const auto info = keyValues(dir + "/bundle.txt", '=');
        const std::uint32_t width = std::stoul(info.at("width")), height = std::stoul(info.at("height"));
        const std::uint32_t cfa = std::stoul(info.at("cfa"));
        const int stored = std::stoi(info.at("frames"));
        const int count = frames > 0 ? frames : stored;

        auto ctx = vktest::ctx();
        std::cout << "device=" << ctx.prop.deviceName << " shared_kb=" << ctx.prop.limits.maxComputeSharedMemorySize / 1024u
                  << " geometry=" << width << 'x' << height << " frames=" << count << " merge=" << merge << '\n';
        auto commandsHolder = std::make_unique<Commands>(ctx);
        Commands& commands = *commandsHolder;
        std::vector<vktest::Img> images(count);
        std::vector<BurstFrame> burst;
        std::vector<std::vector<std::uint8_t>> raws(stored);
        MultiframeFrameParameters params{};
        std::array<float, 4> blackSeen{};
        float whiteSeen = 0;
        std::uint32_t ref = 0;
        auto staging = vktest::mkBuf(ctx.pd, ctx.dev, VkDeviceSize(width) * height * 2u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        auto frameName = [&](int src) {
            char name[32];
            std::snprintf(name, sizeof(name), "/frame_%02d", src);
            return std::string(name);
        };
        {   // metadata of the first stored frame (the burst's black / white level, white balance and reference)
            const auto meta = keyValues(dir + frameName(0) + ".meta", '\t');
            const auto black = csvFloats(meta.at("blackLevelPhysicalRggb"), 4);
            const auto gains = csvFloats(meta.at("colorCorrectionGainsRggb"), 4);
            std::copy(black.begin(), black.end(), blackSeen.begin());
            whiteSeen = std::stof(meta.at("effectiveWhiteLevel"));
            params.whiteBalance = {gains[0], .5f * (gains[1] + gains[2]), gains[3]};
            ref = static_cast<std::uint32_t>(std::stoul(meta.at("rawrReferenceIndex")));
        }
        std::atomic<int> liveFrames{0}, maxLiveFrames{0};   // --lazy: frame images resident at once
        std::vector<std::uint8_t> lazyBuffer;   // lazy mode reads the file again for every load, like the journal
        // Reads frame i from disk, uploads it into its own image and points burst[i] at it.
        auto loadFrame = [&](int i) {
            const int src = i % stored;
            std::vector<std::uint8_t>& raw = lazy ? lazyBuffer : raws[src];
            if (lazy || raw.empty()) {
                std::ifstream f(dir + frameName(src) + ".raw16", std::ios::binary | std::ios::ate);
                if (!f) throw std::runtime_error(frameName(src) + ".raw16: cannot open");
                const auto bytes = static_cast<std::size_t>(f.tellg());
                if (bytes != std::size_t(width) * height * 2u) throw std::runtime_error("raw16 size mismatch");
                f.seekg(0);
                raw.resize(bytes);
                f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(bytes));
            }
            images[i] = vktest::mkImg(ctx.pd, ctx.dev, width, height, VK_FORMAT_R16_UINT,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            void* mapped = nullptr;
            vktest::ck(vkMapMemory(ctx.dev, staging.m, 0, raw.size(), 0, &mapped), "map staging");
            std::memcpy(mapped, raw.data(), raw.size());
            vkUnmapMemory(ctx.dev, staging.m);
            auto& im = images[i];
            commands.submit(ctx.q, [&](VkCommandBuffer c) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = im.i;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                     nullptr, 1, &b);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {width, height, 1};
                vkCmdCopyBufferToImage(c, staging.b, im.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                     nullptr, 1, &b);
            });
            burst[i].raw.image = im.i;
            burst[i].raw.view = im.v;
            const int live = ++liveFrames;
            int seen = maxLiveFrames.load();
            while (live > seen && !maxLiveFrames.compare_exchange_weak(seen, live)) {}
        };
        for (int i = 0; i < count; ++i) {
            MultiframeFrameParameters fp = params;
            fp.normalization.blackByPhase = blackSeen;
            fp.normalization.whiteLevel = whiteSeen;
            rawr::zsl_ring::GpuRawImageView raw{{std::uint64_t(i + 1), 1000000000ull + std::uint64_t(i) * 33333333ull, width, height},
                                                VK_NULL_HANDLE, VK_NULL_HANDLE, VK_FORMAT_R16_UINT, VkDeviceSize(width) * height * 2u};
            burst.push_back({raw, fp});
        }
        if (!lazy)
            for (int i = 0; i < count; ++i) loadFrame(i);
        else
            loadFrame(int(ref < std::uint32_t(count) ? ref : std::uint32_t(count / 2)));   // the base stays resident
        if (!lazy) vktest::delBuf(ctx.dev, staging);
        if (ref >= burst.size()) ref = std::uint32_t(burst.size() / 2);

        rawr::raw_merge_common::Config cfg{};
        cfg.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(cfa);
        if (!noiseAb.empty()) {
            const auto comma = noiseAb.find(',');
            cfg.noiseAlpha = std::stof(noiseAb.substr(0, comma));
            cfg.noiseBeta = std::stof(noiseAb.substr(comma + 1));
        }
        const MergeAlgorithm algorithm = merge == "hdrplus-freq" ? MergeAlgorithm::HdrPlusFrequency : MergeAlgorithm::Rexture;
        AndroidBurstCoordinator coordinator;
        std::unique_ptr<stagedump::StageDump> dump;
        if (!dumpDir.empty()) {
            dump = std::make_unique<stagedump::StageDump>(ctx, dumpDir, [&](const stagedump::StageDump::Record& r) {
                commands.submit(ctx.q, r);
            });
            coordinator.setRextureObserver(stagedump::makeRextureObserver(*dump, inject));
        }
        if (!dumpFlagsDir.empty()) {   // production path: the fallback tile flags and the sums they come from, after the merge
            dump = std::make_unique<stagedump::StageDump>(ctx, dumpFlagsDir, [&](const stagedump::StageDump::Record& r) {
                commands.submit(ctx.q, r);
            });
            coordinator.setRextureProbe([&](const char* stage, std::uint32_t, const ResourceArena& arena) {
                if (std::string(stage) == "final") dump->image("fb_tiles", arena.image("rx_fb_tiles"), 1);
                if (std::string(stage) != "companions_done") return;   // the grain pass reuses the accumulators later
                dump->image("acc_a", arena.image("rx_acc_a"), 4);
                dump->image("acc_b", arena.image("rx_acc_b"), 2);
                dump->image("acc_c", arena.image("rx_acc_c"), 3);
                dump->image("support", arena.image("rx_support"), 1);
            });
        }
#ifdef RAWR_HAVE_ALIGN_CPU
        std::unique_ptr<CpuAlignFeed> cpuFeed;
        if (cpuAlign > 0) {
            if (merge != "rexture" || lazy || !dumpDir.empty()) throw std::invalid_argument("--cpu-align needs --merge rexture, no --lazy and no --dump-stages");
            std::vector<const std::uint16_t*> rawPointers;
            for (int i = 0; i < count; ++i) rawPointers.push_back(reinterpret_cast<const std::uint16_t*>(raws[i % stored].data()));
            cpuFeed = std::make_unique<CpuAlignFeed>(std::move(rawPointers), std::vector<std::array<float, 4>>(count, blackSeen),
                                                     std::vector<float>(count, whiteSeen), ref, int(width), int(height), cpuAlign);
            coordinator.setExternalFlow([&](float alpha, float beta) { cpuFeed->begin(alpha, beta); },
                                        [&](std::uint32_t frame, std::uint32_t gw, std::uint32_t gh) { return cpuFeed->fetch(frame, gw, gh); });
        }
#endif
        coordinator.setRextureDetailRestore(detailRestore);
        coordinator.setPipelinedChunks(pipelined);
        coordinator.setRextureMovingRestore(movingRestore);
        coordinator.initialize(ctx.pd, ctx.dev, ctx.qf,
                               [&](const VkSubmitInfo& si, VkFence f) {
                                   std::lock_guard<std::mutex> lock(queueMutex());
                                   vktest::ck(vkQueueSubmit(ctx.q, 1, &si, f), "burst submit");
                               },
                               width, height, {}, cfg, algorithm, {});
        if (scores) {
            RextureFrameScorer scorer;
            scorer.initialize(ctx.pd, ctx.dev, ctx.qf, [&](const VkSubmitInfo& si, VkFence f) { vktest::ck(vkQueueSubmit(ctx.q, 1, &si, f), "score submit"); });
            const auto t0 = Clock::now();
            const auto s = scorer.score(burst, width, height, cfa, cfg.noiseAlpha, cfg.noiseBeta);
            std::printf("score_ms=%.2f\n", std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
            for (std::size_t i = 0; i < s.size(); ++i) std::printf("score frame=%zu sharp=%.9g sat=%.6f\n", i, s[i].sharp, s[i].sat);
        }
        BurstRunResult result;
        for (int it = 0; it < repeat; ++it) {
            AndroidBurstCoordinator::FrameLoad load;
            AndroidBurstCoordinator::FrameConsumed consumed;
            if (lazy) {   // the app's journal loader: a frame is uploaded when the merge reaches it and freed once merged
                load = [&](std::uint32_t i) {
                    if (!images[i].i) loadFrame(int(i));
                };
                consumed = [&](std::uint32_t i) {
                    if (i == ref) return;   // the base stays resident
                    vktest::delImg(ctx.dev, images[i]);
                    --liveFrames;
                    burst[i].raw.image = VK_NULL_HANDLE;
                    burst[i].raw.view = VK_NULL_HANDLE;
                };
            }
            result = coordinator.run(burst, ref, consumed, load);
#ifdef RAWR_HAVE_ALIGN_CPU
            if (cpuFeed) cpuFeed->report();
#endif
            const auto& t = result.timings;
            std::printf("run=%d frames=%d total_ms=%.2f base_prepare_ms=%.2f base_kernel_rcd_ms=%.2f companion_prepare_ms=%.2f "
                        "alignment_ms=%.2f robustness_ms=%.2f accumulation_ms=%.2f finalize_ms=%.2f init_ms=%.2f "
                        "arena_image_mib=%.1f arena_buffer_mib=%.1f peak_rss_mib=%.1f\n",
                        it, count, t.totalMs, t.referencePrepareMs, t.referenceStatsMs, t.companionPrepareMs, t.alignmentMs,
                        t.robustnessMs, t.accumulationMs, t.finalizeMs, t.initializeMs,
                        double(result.physicalImageBytes) / 1048576.0, double(result.physicalBufferBytes) / 1048576.0,
                        double(peakRssKb()) / 1024.0);
            std::printf("chunks n=%u wall=%.2f record=%.2f submit=%.2f wait=%.2f gpu=%.2f\n", unsigned(t.chunkCount), t.chunkWallMs,
                        t.chunkRecordMs, t.chunkSubmitMs, t.chunkWaitMs, t.chunkGpuMs);
        }
        // The app's dispatch layer gives every pipeline its shared, disk-backed cache, so pipelines are compiled once: the
        // native RGB / AMaZE path timings below share one cache across runs (run 0 is the cold compile).
        VkPipelineCache pipelineCache = VK_NULL_HANDLE;
        {
            VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            vktest::ck(vkCreatePipelineCache(ctx.dev, &pci, nullptr, &pipelineCache), "pipeline cache");
        }
        if (nativeRgb >= 0) {
            // As MfsrCaptureJob: no lens shading here; white balance and the merged noise from the burst.
            rawr::raw_multiframe_output::SiteChromaParams site{};
            site.enabled = nativeRgb != 0;
            site.cfa = cfa;
            site.whiteBalanceR = params.whiteBalance[0] / params.whiteBalance[1];
            site.whiteBalanceB = params.whiteBalance[2] / params.whiteBalance[1];
            const float nf = result.effectiveFrames > 0.0f ? std::max(result.effectiveFrames, 1.0f) : float(std::max<std::uint32_t>(result.frameCount, 1u));
            if (result.noiseEstimated) {
                const auto& n = result.estimatedNoise;
                site.noiseSlope = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / nf;
                site.noiseOffset = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / nf;
            } else {
                site.noiseSlope = cfg.noiseAlpha / nf;
                site.noiseOffset = cfg.noiseBeta / nf;
            }
            for (int it = 0; it < repeat; ++it) {
                rawr::raw_multiframe_output::MultiframeOutputAdapter adapter;
                adapter.setPipelineCache(pipelineCache);
                adapter.initialize(ctx.pd, ctx.dev, ctx.qf, [&](const VkSubmitInfo& info, VkFence fence) {
                    std::lock_guard<std::mutex> lock(queueMutex());
                    vktest::ck(vkQueueSubmit(ctx.q, 1, &info, fence), "native rgb submit");
                }, result.outputExtent.width, result.outputExtent.height);
                const auto t0 = Clock::now();
                adapter.prepareRgb(result.outputView, 0, 0, {}, {}, site);
                const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                const double px = double(result.outputExtent.width) * result.outputExtent.height;
                // Allocations of the step: RGBA16F output, R16 clip state (quarter size), R16F re-estimated green (site chroma).
                const double mib = (px * 8.0 + px / 4.0 * 2.0 + (site.enabled ? px * 2.0 : 2.0)) / 1048576.0;
                std::printf("native_rgb site=%d run=%d prepare_ms=%.2f setup_ms=%.2f pipeline_ms=%.2f gpu_ms=%.2f prepare_alloc_mib=%.1f peak_rss_mib=%.1f\n", nativeRgb, it, ms,
                            adapter.lastSetupMs(), adapter.lastPipelineMs(), adapter.lastGpuMs(), mib,
                            double(peakRssKb()) / 1024.0);
            }
        }
        if (amazePath) {
            // As MfsrCaptureJob with Native RGB off: preparePackedCfa (re-mosaic, LSC, clip state), then AMaZE on it. The app
            // keeps its AMaZE pipeline across captures (warm pipeline cache), so its creation is reported apart.
            const std::uint32_t ow = result.outputExtent.width, oh = result.outputExtent.height;
            ::amaze::PipelineConfig acfg{};
            acfg.width = ow;
            acfg.height = oh;
            acfg.pattern = static_cast<::amaze::BayerPattern>(cfa);
            acfg.inputMode = ::amaze::InputMode::PackedCfaRgba16fImage;
            const auto c0 = Clock::now();
            ::amaze::AmazePipeline amaze(::amaze::VulkanContext{ctx.pd, ctx.dev, ctx.qf, nullptr, pipelineCache},
                                         raw_demosaic::embeddedAmazeShaders(), acfg);
            const double createMs = std::chrono::duration<double, std::milli>(Clock::now() - c0).count();
            auto amazeOut = vktest::mkImg(ctx.pd, ctx.dev, ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT);
            commands.submit(ctx.q, [&](VkCommandBuffer c) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = amazeOut.i;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                                     nullptr, 1, &b);
            });
            for (int it = 0; it < repeat; ++it) {
                rawr::raw_multiframe_output::MultiframeOutputAdapter adapter;
                adapter.setPipelineCache(pipelineCache);
                adapter.initialize(ctx.pd, ctx.dev, ctx.qf, [&](const VkSubmitInfo& info, VkFence fence) {
                    std::lock_guard<std::mutex> lock(queueMutex());
                    vktest::ck(vkQueueSubmit(ctx.q, 1, &info, fence), "packed submit");
                }, ow, oh);
                const auto t0 = Clock::now();
                adapter.preparePackedCfa(result.outputView, 0, 0, {});
                const double prepMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                const auto t1 = Clock::now();
                commands.submit(ctx.q, [&](VkCommandBuffer c) {
                    ::amaze::PackedCfaImageView in{adapter.rgbImage(), adapter.rgbView(), VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL,
                                                   ow / 2, oh / 2, ow, oh, static_cast<::amaze::BayerPattern>(cfa)};
                    ::amaze::LinearRgbImage out{amazeOut.i, amazeOut.v, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, ow, oh};
                    amaze.record(c, in, out, {params.whiteBalance[0] / params.whiteBalance[1], 1.0f, params.whiteBalance[2] / params.whiteBalance[1]});
                });
                const double amazeMs = std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
                const double px = double(ow) * oh;
                std::printf("amaze_path run=%d packed_prepare_ms=%.2f setup_ms=%.2f pipeline_ms=%.2f gpu_ms=%.2f amaze_ms=%.2f amaze_create_ms=%.2f "
                            "packed_alloc_mib=%.1f amaze_out_mib=%.1f amaze_peak_mib=%.1f\n", it, prepMs, adapter.lastSetupMs(), adapter.lastPipelineMs(),
                            adapter.lastGpuMs(), amazeMs, createMs, (px / 4.0 * 8.0 + px / 4.0 * 2.0) / 1048576.0, px * 8.0 / 1048576.0,
                            double(amaze.peakAllocatedBytes()) / 1048576.0);
            }
            vktest::delImg(ctx.dev, amazeOut);
        }
        vkDestroyPipelineCache(ctx.dev, pipelineCache, nullptr);
        if (lazy) std::printf("max_live_frames=%d (%.0f MiB of frame images)\n", maxLiveFrames.load(), maxLiveFrames.load() * double(width) * height * 2.0 / 1048576.0);
        if (!dumpFinalDir.empty()) {
            // Production-path merge output (no observer, so no verification kernels): for bit-identity checks between builds.
            stagedump::StageDump finalDump(ctx, dumpFinalDir, [&](const stagedump::StageDump::Record& r) { commands.submit(ctx.q, r); });
            ArenaImage out;
            out.image = result.output;
            out.view = result.outputView;
            out.format = result.outputFormat;
            out.extent = result.outputExtent;
            finalDump.image("final", out, 3);
            finalDump.finish();
        }
        if (dump) dump->finish();
        coordinator.reset();
        for (auto& im : images) vktest::delImg(ctx.dev, im);
        dump.reset();
        commandsHolder.reset();  // before the device goes away
        vktest::delCtx(ctx);
        std::fflush(stdout);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "ERROR " << e.what() << '\n';
        return 1;
    }
}
