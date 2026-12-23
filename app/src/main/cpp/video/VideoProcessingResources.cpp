#include "video/VideoProcessingResources.h"
#include "video/VideoResamplePolicy.h"

#include <android/log.h>
#include <android/native_window_jni.h>
#include <vulkan/vulkan_android.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>

#include "raw_highlight/Coloropp.hpp"
#include "tonemap_video_linear.h"
#include "tonemap_video_rgb10a2.h"
#include "tonemap_video_rgba8.h"
#include "tonemap_video_linear_path.h"
#include "tonemap_video_linear_texture.h"
#include "tonemap_video_rgb10a2_path.h"
#include "tonemap_video_rgba8_path.h"
#include "tonemap_video_rgb10a2_texture.h"
#include "tonemap_video_rgba8_texture.h"
#include "tonemap_video_linear_usertex.h"
#include "tonemap_video_rgb10a2_usertex.h"
#include "tonemap_video_rgba8_usertex.h"
#include "tonemap_video_linear_userlinear.h"
#include "tonemap_video_rgb10a2_userlinear.h"
#include "tonemap_video_rgba8_userlinear.h"
#include <sys/system_properties.h>
#include "vulkan/VulkanContext.h"
namespace {
int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
}  // namespace

namespace rawrcam::video {
namespace {
void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
}
constexpr const char* kStageNames[] = {"demosaic", "preWb", "wb", "hlGuide", "hl", "fcc", "postTail", "tonemap"};
}  // namespace
namespace {
std::unique_ptr<tonemap::TonemapEngine> makeTonemap(rawrcam::vulkan::VulkanContext& context, VkFormat format,
                                                    const rawrcam::tonemap_integration::RenderTransformLut* renderLut) {
    tonemap::TonemapCreateInfo tone{};
    tone.context.physicalDevice = context.physicalDevice();
    tone.context.device = context.device();
    // Promote only the device/path that passed repeated GPU timing gates.
    // Custom LUT chains retain buffer storage: texture variants regressed in
    // the four-stage test. Other GPUs still receive the matrix optimization.
    const bool useTexture = !renderLut && context.gpuName() == "Adreno (TM) 840" &&
        tonemap::TonemapEngine::supportsNeutralLutTexture(context.physicalDevice());
    // Look engine: one pipeline per render path (the unused paths cost ~2x on Adreno 840); other engines keep the
    // generic video shader exactly as before.
    const bool lookEngine = renderLut && renderLut->lookStage;
    tone.specializeRenderPath = lookEngine;
    auto selectShader = [&](bool texture) {
        tone.neutralLutTexture = texture;
        if (lookEngine) {
            if (format == VK_FORMAT_R8G8B8A8_UNORM) {
                tone.shaderSpirv = reinterpret_cast<const uint32_t*>(tonemap_video_rgba8_path_spv);
                tone.shaderSpirvBytes = tonemap_video_rgba8_path_spv_size;
            } else if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
                tone.shaderSpirv = reinterpret_cast<const uint32_t*>(tonemap_video_rgb10a2_path_spv);
                tone.shaderSpirvBytes = tonemap_video_rgb10a2_path_spv_size;
            } else {
                tone.shaderSpirv = reinterpret_cast<const uint32_t*>(tonemap_video_linear_path_spv);
                tone.shaderSpirvBytes = tonemap_video_linear_path_spv_size;
            }
        } else if (format == VK_FORMAT_R8G8B8A8_UNORM) {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(texture ? tonemap_video_rgba8_texture_spv : tonemap_video_rgba8_spv);
            tone.shaderSpirvBytes = texture ? tonemap_video_rgba8_texture_spv_size : tonemap_video_rgba8_spv_size;
        } else if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(texture ? tonemap_video_rgb10a2_texture_spv : tonemap_video_rgb10a2_spv);
            tone.shaderSpirvBytes = texture ? tonemap_video_rgb10a2_texture_spv_size : tonemap_video_rgb10a2_spv_size;
        } else {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(texture ? tonemap_video_linear_texture_spv : tonemap_video_linear_spv);
            tone.shaderSpirvBytes = texture ? tonemap_video_linear_texture_spv_size : tonemap_video_linear_spv_size;
        }
    };
    selectShader(useTexture);
    // Experiment: debug.rawr.video.lut = texel | linear keeps the render LUT
    // chain in 3D textures (tetrahedral texelFetch, or hardware trilinear).
    char lutMode[PROP_VALUE_MAX] = {};
    __system_property_get("debug.rawr.video.lut", lutMode);
    // Adreno 840 default: hardware trilinear (measured 8.4 -> 5.8 ms per 4K frame
    // vs buffer). "buffer" restores the tetrahedral buffer path.
    std::string userMode = lutMode;
    if (userMode.empty() && context.gpuName() == "Adreno (TM) 840") userMode = "linear";
    const bool userTexture = renderLut && (userMode == "texel" || userMode == "linear") &&
                             tonemap::TonemapEngine::supportsNeutralLutTexture(context.physicalDevice());
    if (userTexture) {
        const bool lin = userMode == "linear";
        tone.neutralLutTexture = true;
        tone.userLutTexture = true;
        tone.userLutLinear = lin;
        if (format == VK_FORMAT_R8G8B8A8_UNORM) {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(lin ? tonemap_video_rgba8_userlinear_spv : tonemap_video_rgba8_usertex_spv);
            tone.shaderSpirvBytes = lin ? tonemap_video_rgba8_userlinear_spv_size : tonemap_video_rgba8_usertex_spv_size;
        } else if (format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(lin ? tonemap_video_rgb10a2_userlinear_spv : tonemap_video_rgb10a2_usertex_spv);
            tone.shaderSpirvBytes = lin ? tonemap_video_rgb10a2_userlinear_spv_size : tonemap_video_rgb10a2_usertex_spv_size;
        } else {
            tone.shaderSpirv = reinterpret_cast<const uint32_t*>(lin ? tonemap_video_linear_userlinear_spv : tonemap_video_linear_usertex_spv);
            tone.shaderSpirvBytes = lin ? tonemap_video_linear_userlinear_spv_size : tonemap_video_linear_usertex_spv_size;
        }
    }
    tone.lutUploadQueue = context.queue();
    tone.lutUploadQueueFamily = context.queueFamily();
    tone.outputFormat = format;
    tone.videoMonitorOutput = true;
    tone.workgroupSizeX = 8;
    tone.workgroupSizeY = 8;
    tone.maxFramesInFlight = rawrcam::imaging::kRealtimeFramesInFlight;
    tone.lutChain = renderLut ? &renderLut->chain : nullptr;
    rawrcam::tonemap_integration::applyLookEngine(renderLut, tone);
    if (userTexture) {
        try {
            std::lock_guard<std::mutex> lock(context.primaryQueue().mutex());
            auto engine = std::make_unique<tonemap::TonemapEngine>(tone);
            __android_log_print(ANDROID_LOG_INFO, "RawrNative", "VIDEO_TONEMAP_LUT backend=user_%s stages=%zu",
                                userMode.c_str(), renderLut->chain.stages.size());
            return engine;
        } catch (const std::exception& error) {
            __android_log_print(ANDROID_LOG_WARN, "RawrNative", "VIDEO_TONEMAP_LUT user texture fallback: %s", error.what());
            tone.neutralLutTexture = tone.userLutTexture = tone.userLutLinear = false;
            selectShader(false);
        }
    }
    if (useTexture) {
        try {
            // Share the queue's submission authority with preview and recording.
            std::lock_guard<std::mutex> lock(context.primaryQueue().mutex());
            auto engine = std::make_unique<tonemap::TonemapEngine>(tone);
            __android_log_print(ANDROID_LOG_INFO, "RawrNative", "VIDEO_TONEMAP_LUT backend=neutral_texture custom=0");
            return engine;
        } catch (const std::exception& error) {
            __android_log_print(ANDROID_LOG_WARN, "RawrNative", "VIDEO_TONEMAP_LUT texture fallback: %s", error.what());
            selectShader(false);
        }
    }
    __android_log_print(ANDROID_LOG_INFO, "RawrNative", "VIDEO_TONEMAP_LUT backend=buffer chain=%d stages=%zu", renderLut ? 1 : 0,
                        renderLut ? renderLut->chain.stages.size() : size_t(0));
    return std::make_unique<tonemap::TonemapEngine>(tone);
}
std::unique_ptr<rawrcam::tonemap_integration::LookEngineSync> makeLookSync(
    tonemap::TonemapEngine& tone, const rawrcam::tonemap_integration::RenderTransformLut* renderLut) {
    if (!renderLut || !renderLut->lookStage) return nullptr;
    return std::make_unique<rawrcam::tonemap_integration::LookEngineSync>(
        tone, *renderLut, rawrcam::tonemap_integration::LookEngineSync::Mode::Worker, [](const std::string& line) {
            __android_log_print(ANDROID_LOG_INFO, "RawrNative", "VIDEO_%s", line.c_str());
        });
}
}  // namespace

VideoProcessingResources::Prepared::~Prepared() {
    if (!device) return;
    for (auto& image : monitor) rawrcam::vulkan::destroyOwnedImage(device, image);
    rawrcam::vulkan::destroyOwnedImage(device, dummyMonitor);
    for (auto pool : stagePools)
        if (pool) vkDestroyQueryPool(device, pool, nullptr);
    for (auto pool : monitorPools)
        if (pool) vkDestroyQueryPool(device, pool, nullptr);
}
VideoProcessingResources::~VideoProcessingResources() { release(); }
void VideoProcessingResources::beginRecording() {
    if (demosaic_) demosaic_->selectDownscaleFilter();
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(context_.physicalDevice(), &properties);
    timestampPeriodNs_ = properties.limits.timestampPeriod;
    monitorInitialized_.fill(false);
    dummyMonitorInitialized_ = false;
    monitorPending_.fill(false);
    monitorSumMs_ = 0.0;
    monitorSamples_ = 0;
    fastLogged_ = false;
    fastZoomed_ = false;
    stagePending_.fill(false);
    stageSumMs_.fill(0.0);
    stageSamples_ = 0;
    totalPeak_.reset();
    // A new recording: no slot has a previous frame's plan.
    if (dynamicRange_)
        for (uint32_t slot = 0; slot < rawrcam::imaging::kRealtimeFramesInFlight; ++slot) dynamicRange_->skip(slot);
}
void VideoProcessingResources::switchRaw(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept) {
    if (!demosaic_ || (processingKey_.rawWidth == rawWidth && processingKey_.rawHeight == rawHeight &&
                       processingKey_.kept == kept))
        return;
    std::unique_ptr<VideoDemosaic> next;
    {
        std::lock_guard<std::mutex> lock(rawCacheMutex_);
        for (auto it = rawCache_.begin(); it != rawCache_.end(); ++it)
            if (it->rawWidth == rawWidth && it->rawHeight == rawHeight && it->kept == kept &&
                it->width == processingKey_.width && it->height == processingKey_.height &&
                it->zoom == processingKey_.zoom) {
                next = std::move(it->demosaic);
                rawCache_.erase(it);
                break;
            }
    }
    const bool cached = next != nullptr;
    if (!next)
        next = std::make_unique<VideoDemosaic>(context_.gpuContext(), rawWidth, rawHeight, processingKey_.width,
                                               processingKey_.height, kept,
                                               videoResampleEnabled(), processingKey_.zoom);
    next->selectDownscaleFilter();
    // The stage left behind stays (the GPU may still be reading it; a switch back takes it again).
    std::lock_guard<std::mutex> lock(rawCacheMutex_);
    std::unique_ptr<VideoDemosaic> evicted;
    if (rawCache_.size() >= kRawCacheSize) {
        evicted = std::move(rawCache_.front().demosaic);
        rawCache_.erase(rawCache_.begin());
    }
    rawCache_.push_back({processingKey_.rawWidth, processingKey_.rawHeight, processingKey_.kept, processingKey_.width,
                         processingKey_.height, processingKey_.zoom, std::move(demosaic_)});
    if (evicted) (void)context_.waitIdle();
    evicted.reset();
    demosaic_ = std::move(next);
    processingKey_.rawWidth = rawWidth;
    processingKey_.rawHeight = rawHeight;
    processingKey_.kept = kept;
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_RAW_STAGE_SWAP raw=%ux%u cached=%d", rawWidth,
                        rawHeight, cached ? 1 : 0);
    fastLogged_ = false;  // log the fast path state of the new lens
    fastZoomed_ = false;
}
VideoProcessingResources::RawSelect VideoProcessingResources::selectRaw(uint32_t rawWidth, uint32_t rawHeight,
                                                                       const VideoKeptArea& kept, bool keptKnown) {
    if (!demosaic_) return RawSelect::Current;
    const bool sameSize = processingKey_.rawWidth == rawWidth && processingKey_.rawHeight == rawHeight;
    if (sameSize && (!keptKnown || processingKey_.kept == kept)) return RawSelect::Current;
    std::lock_guard<std::mutex> lock(rawCacheMutex_);
    const auto fits = [&](const CachedRawStage& c) {
        return c.demosaic && c.rawWidth == rawWidth && c.rawHeight == rawHeight && c.width == processingKey_.width &&
               c.height == processingKey_.height && c.zoom == processingKey_.zoom;
    };
    auto it = std::find_if(rawCache_.begin(), rawCache_.end(),
                           [&](const CachedRawStage& c) { return fits(c) && (!keptKnown || c.kept == kept); });
    const bool exact = it != rawCache_.end();
    if (!exact && !sameSize) it = std::find_if(rawCache_.begin(), rawCache_.end(), fits);
    if (it == rawCache_.end()) return sameSize ? RawSelect::Current : RawSelect::Missing;
    // Swapped in place: the stage left behind takes the cache entry (nothing evicted; the GPU may still read it).
    std::unique_ptr<VideoDemosaic> next = std::move(it->demosaic);
    const VideoKeptArea nextKept = it->kept;
    it->rawWidth = processingKey_.rawWidth;
    it->rawHeight = processingKey_.rawHeight;
    it->kept = processingKey_.kept;
    it->demosaic = std::move(demosaic_);
    demosaic_ = std::move(next);
    demosaic_->selectDownscaleFilter();
    processingKey_.rawWidth = rawWidth;
    processingKey_.rawHeight = rawHeight;
    processingKey_.kept = nextKept;
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo",
                        "VIDEO_RAW_STAGE_SELECT raw=%ux%u kept=%u,%u %ux%u exact=%d (the rendered frame's lens)",
                        rawWidth, rawHeight, nextKept.x, nextKept.y, nextKept.width, nextKept.height, exact ? 1 : 0);
    fastLogged_ = false;
    fastZoomed_ = false;
    return RawSelect::Swapped;
}
void VideoProcessingResources::prebuildRaw(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept) {
    uint32_t width = 0, height = 0;
    float zoom = 1.0f;
    {
        std::lock_guard<std::mutex> lock(rawCacheMutex_);
        if (!demosaic_ || !tonemap_) return;
        if (processingKey_.rawWidth == rawWidth && processingKey_.rawHeight == rawHeight && processingKey_.kept == kept)
            return;
        width = processingKey_.width;
        height = processingKey_.height;
        zoom = processingKey_.zoom;
        for (const auto& c : rawCache_)
            if (c.rawWidth == rawWidth && c.rawHeight == rawHeight && c.kept == kept && c.width == width &&
                c.height == height && c.zoom == zoom)
                return;
        // Audit 12: a full cache would drop it after the build (~250 MB built for nothing): pruneRaw makes room.
        if (rawCache_.size() >= kRawCacheSize) return;
    }
    std::unique_ptr<VideoDemosaic> built;
    try {
        built = std::make_unique<VideoDemosaic>(context_.gpuContext(), rawWidth, rawHeight, width, height, kept,
                                                videoResampleEnabled(), zoom);
        built->selectDownscaleFilter();
    } catch (const std::exception& error) {
        __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "VIDEO_RAW_STAGE_PREBUILD_FAIL raw=%ux%u %s",
                            rawWidth, rawHeight, error.what());
        return;
    }
    std::lock_guard<std::mutex> lock(rawCacheMutex_);
    // The processing changed meanwhile (another recording): this stage fits none.
    if (!demosaic_ || processingKey_.width != width || processingKey_.height != height || processingKey_.zoom != zoom)
        return;
    if (rawCache_.size() >= kRawCacheSize) return;  // never evicts here: an evicted stage needs the GPU idle
    // Built meanwhile (the stage in use, or another prebuild for the same lens): no second copy.
    if (processingKey_.rawWidth == rawWidth && processingKey_.rawHeight == rawHeight && processingKey_.kept == kept)
        return;
    for (const auto& c : rawCache_)
        if (c.rawWidth == rawWidth && c.rawHeight == rawHeight && c.kept == kept && c.width == width &&
            c.height == height && c.zoom == zoom)
            return;
    rawCache_.push_back({rawWidth, rawHeight, kept, width, height, zoom, std::move(built)});
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_RAW_STAGE_PREBUILT raw=%ux%u out=%ux%u kept=%u,%u %ux%u",
                        rawWidth, rawHeight, width, height, kept.x, kept.y, kept.width, kept.height);
}
void VideoProcessingResources::pruneRaw(const std::vector<RawStageWant>& wanted) {
    std::vector<std::unique_ptr<VideoDemosaic>> dropped;
    {
        std::lock_guard<std::mutex> lock(rawCacheMutex_);
        for (auto it = rawCache_.begin(); it != rawCache_.end();) {
            bool keep = it->width == processingKey_.width && it->height == processingKey_.height &&
                        it->zoom == processingKey_.zoom;
            if (keep) {
                keep = false;
                for (const auto& w : wanted)
                    if (w.rawWidth == it->rawWidth && w.rawHeight == it->rawHeight && w.kept == it->kept) keep = true;
            }
            if (keep) {
                ++it;
            } else {
                dropped.push_back(std::move(it->demosaic));
                it = rawCache_.erase(it);
            }
        }
    }
    if (dropped.empty()) return;
    (void)context_.waitIdle();  // a stage just switched away from may still be read
    __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_RAW_STAGE_PRUNED count=%zu", dropped.size());
}
VideoProcessingResources::Prepared VideoProcessingResources::prepare(rawrcam::vulkan::VulkanContext& context,
                                                                     const ProcessingKey& key,
                                                                     const VideoProcessingConfig& config,
                                                                     const rawrcam::tonemap_integration::RenderTransformLut* renderLut) {
    Prepared out;
    out.key = key;
    out.device = context.device();
    for (auto& image : out.monitor)
        image = rawrcam::vulkan::createOwnedImage(context.physicalDevice(), context.device(), (key.width + 1u) / 2u,
                                                  (key.height + 1u) / 2u, VK_FORMAT_R8G8B8A8_UNORM,
                                                  // Rawr 17U fork: TRANSFER_DST for film in video (the film frame
                                                  // is blitted down into the monitor).
                                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    out.dummyMonitor = rawrcam::vulkan::createOwnedImage(context.physicalDevice(), context.device(), 1, 1,
                                                         VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
    VkQueryPoolCreateInfo queryInfo{};
    queryInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    queryInfo.queryCount = kStageQueries;
    for (auto& pool : out.stagePools)
        check(vkCreateQueryPool(context.device(), &queryInfo, nullptr, &pool), "video stage query pool");
    queryInfo.queryCount = 2;
    for (auto& pool : out.monitorPools)
        check(vkCreateQueryPool(context.device(), &queryInfo, nullptr, &pool), "video monitor query pool");
    out.demosaic =
        std::make_unique<VideoDemosaic>(context.gpuContext(), key.rawWidth, key.rawHeight, key.width, key.height,
                                        key.kept, videoResampleEnabled(), key.zoom);
    for (auto& stage : out.post) {
        stage = std::make_unique<rawr::post::PostDemosaicProcessor>(
            context.physicalDevice(), context.device(), context.queueFamily(), key.width, key.height, key.fccSteps,
            false, 0.0f, 0.0f, key.defringeStrength, 0.02f, 0.08f);
        // Edge/luma args feed only the legacy defringe; video always runs Lab repair.
        // The video tonemap applies the Inpaint Opposed tone tap on load.
        stage->setDeferColoroppTone(true);
        // Build Inpaint Opposed now rather than on the first recorded frame.
        if (config.highlightEnabled && config.highlightMethod == 1u) stage->prepareColoropp();
    }
    out.tonemap = makeTonemap(context, key.outputFormat, renderLut);
    // 17U fast path: 1:1 quad demosaic into a YUV encoder (P010 or NV12). Off with
    // `adb shell setprop debug.rawr.video.fast 0`.
    char fastProp[PROP_VALUE_MAX] = {};
    __system_property_get("debug.rawr.video.fast", fastProp);
    const bool fastTenBit = key.outputFormat == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    // Rawr 17U fork: a recording that follows the zoom (Photography Kit, Leitz ring) gets it too when its base
    // area is the 1:1 crop, used while the zoom is at 1x (it lost the fast path at 4K60: 23% frames dropped).
    if (fastProp[0] != '0' && (fastTenBit || key.outputFormat == VK_FORMAT_R8G8B8A8_UNORM) &&
        (out.demosaic->fastGeometry() || out.demosaic->fastHalfGeometry())) {
        try {
            out.fastBake = makeTonemap(context, VK_FORMAT_R16G16B16A16_SFLOAT, renderLut);
            out.fast = std::make_unique<VideoFastPath>(context.physicalDevice(), context.device(), key.width,
                                                       key.height, fastTenBit,
                                                       out.demosaic->fastHalfGeometry());
        } catch (const std::exception& error) {
            __android_log_print(ANDROID_LOG_WARN, "RawrNativeVideo", "VIDEO_FAST_PATH unavailable: %s", error.what());
            out.fast.reset();
            out.fastBake.reset();
        }
    }
    out.lookSync = makeLookSync(*out.tonemap, renderLut);
    return out;
}
void VideoProcessingResources::install(Prepared&& prepared) {
    if (!prepared.tonemap) return;
    release();
    std::lock_guard<std::mutex> cacheLock(rawCacheMutex_);
    processingKey_ = prepared.key;
    tonemap_ = std::move(prepared.tonemap);
    lookSync_ = std::move(prepared.lookSync);
    demosaic_ = std::move(prepared.demosaic);
    fastBake_ = std::move(prepared.fastBake);
    fast_ = std::move(prepared.fast);
    post_ = std::move(prepared.post);
    for (uint32_t i = 0; i < monitor_.size(); ++i) {
        monitor_[i] = prepared.monitor[i];
        prepared.monitor[i] = {};
        stagePools_[i] = prepared.stagePools[i];
        prepared.stagePools[i] = VK_NULL_HANDLE;
        monitorPools_[i] = prepared.monitorPools[i];
        prepared.monitorPools[i] = VK_NULL_HANDLE;
    }
    dummyMonitor_ = prepared.dummyMonitor;
    prepared.dummyMonitor = {};
    monitorInitialized_.fill(false);
    dummyMonitorInitialized_ = false;
    monitorPending_.fill(false);
    stagePending_.fill(false);
}
void VideoProcessingResources::release() noexcept {
    const VkDevice device = context_.device();
    if (device && tonemap_) (void)context_.waitIdle();
    for (auto& stage : dcp_) stage.reset();
    dynamicRange_.reset();
    lookSync_.reset();
    fast_.reset();
    fastBake_.reset();
    for (auto& stage : post_) stage.reset();
    {
        std::lock_guard<std::mutex> cacheLock(rawCacheMutex_);
        // prebuildRaw reads the key under this lock: tonemap_ and the key change under it too.
        tonemap_.reset();
        demosaic_.reset();
        rawCache_.clear();  // after the waitIdle above
        processingKey_ = {};
    }
    if (device) {
        for (auto& monitor : monitor_) rawrcam::vulkan::destroyOwnedImage(device, monitor);
        rawrcam::vulkan::destroyOwnedImage(device, dummyMonitor_);
        for (auto& pool : stagePools_)
            if (pool) vkDestroyQueryPool(device, pool, nullptr);
        for (auto& pool : monitorPools_)
            if (pool) vkDestroyQueryPool(device, pool, nullptr);
    }
    stagePools_.fill(VK_NULL_HANDLE);
    monitorPools_.fill(VK_NULL_HANDLE);
    monitorInitialized_.fill(false);
    dummyMonitorInitialized_ = false;
}
void VideoProcessingResources::updateRenderLut(const rawrcam::tonemap_integration::RenderTransformLut* renderLut, bool recording) {
    // Also refreshes cached processing between recordings.
    if (!tonemap_) return;
    if (recording) check(context_.waitIdle(), "video LUT wait");
    lookSync_.reset();
    auto tonemap = makeTonemap(context_, processingKey_.outputFormat, renderLut);
    {
        std::lock_guard<std::mutex> cacheLock(rawCacheMutex_);  // prebuildRaw reads tonemap_ under it
        tonemap_ = std::move(tonemap);
    }
    if (fastBake_) fastBake_ = makeTonemap(context_, VK_FORMAT_R16G16B16A16_SFLOAT, renderLut);
    lookSync_ = makeLookSync(*tonemap_, renderLut);
}
void VideoProcessingResources::collectStageTiming(uint32_t frameSlot) {
    if (!stagePending_[frameSlot]) return;
    stagePending_[frameSlot] = false;
    // Queries 6-9 are never written; read the two written ranges separately.
    std::array<uint64_t, kStageQueries> t{};
    const VkDevice device = context_.device();
    if (vkGetQueryPoolResults(device, stagePools_[frameSlot], 0, 6, 6 * sizeof(uint64_t), t.data(), sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT) != VK_SUCCESS ||
        vkGetQueryPoolResults(device, stagePools_[frameSlot], 10, 6, 6 * sizeof(uint64_t), t.data() + 10,
                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    const auto ms = [&](uint32_t from, uint32_t to) {
        return t[to] > t[from] ? double(t[to] - t[from]) * timestampPeriodNs_ / 1.0e6 : 0.0;
    };
    // preWb covers Inpaint Opposed pre-WB and wavelet denoise; postTail covers
    // defringe and the Inpaint Opposed tone tap.
    const std::array<double, kStageCount> stage{ms(12, 13), ms(13, 0), ms(0, 1),  ms(1, 2),
                                                ms(2, 3),   ms(4, 5),  ms(5, 14), ms(14, 15)};
    double total = 0.0;
    for (uint32_t i = 0; i < kStageCount; ++i) {
        stageSumMs_[i] += stage[i];
        total += stage[i];
    }
    ++stageSamples_;
    totalPeak_.add(steadyNs(), total);
    lastToneMs_[frameSlot] = stage[7];
    lastTotalMs_[frameSlot] = total;
    lastFresh_[frameSlot] = true;
    // Recording-only GPU cost per stage, every 2 s at 60 fps (averages since record start).
    if (stageSamples_ % 120 == 0)
        __android_log_print(ANDROID_LOG_INFO, "RawrNativeVideo", "VIDEO_GPU_STAGES %s", stageTimingJson().c_str());
}
void VideoProcessingResources::beginMonitorTiming(VkCommandBuffer command, uint32_t frameSlot) {
    if (frameSlot >= monitorPools_.size() || !monitorPools_[frameSlot]) return;
    if (monitorPending_[frameSlot]) {
        uint64_t t[2]{};
        // Skipped rather than waited on when the previous submission is still running.
        if (vkGetQueryPoolResults(context_.device(), monitorPools_[frameSlot], 0, 2, sizeof(t), t, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
            t[1] > t[0]) {
            monitorSumMs_ += double(t[1] - t[0]) * timestampPeriodNs_ / 1.0e6;
            ++monitorSamples_;
        }
        monitorPending_[frameSlot] = false;
    }
    vkCmdResetQueryPool(command, monitorPools_[frameSlot], 0, 2);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, monitorPools_[frameSlot], 0);
}
void VideoProcessingResources::endMonitorTiming(VkCommandBuffer command, uint32_t frameSlot) {
    if (frameSlot >= monitorPools_.size() || !monitorPools_[frameSlot]) return;
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, monitorPools_[frameSlot], 1);
    monitorPending_[frameSlot] = true;
}
std::string VideoProcessingResources::stageTimingJson() const {
    std::string json = "{\"samples\":" + std::to_string(stageSamples_);
    double total = 0.0;
    for (uint32_t i = 0; i < kStageCount; ++i) {
        const double avg = stageSamples_ ? stageSumMs_[i] / double(stageSamples_) : 0.0;
        total += avg;
        json += ",\"" + std::string(kStageNames[i]) + "\":" + std::to_string(avg);
    }
    json += ",\"monitor\":" + std::to_string(monitorSamples_ ? monitorSumMs_ / double(monitorSamples_) : 0.0);
    return json + ",\"total\":" + std::to_string(total) + ",\"totalPeak\":" +
           std::to_string(totalPeak_.peak(steadyNs())) + ",\"totalMax\":" + std::to_string(totalPeak_.max()) + "}";
}
}  // namespace rawrcam::video
