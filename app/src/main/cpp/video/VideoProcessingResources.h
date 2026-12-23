#pragma once
#include <tonemap/TonemapEngine.h>

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "diagnostics/timing/RecentPeak.h"
#include "develop/render/DcpRenderStage.h"
#include "develop/render/DynamicRangeStage.h"
#include "imaging/FrameLimits.h"
#include "tonemap/LookEngineSync.h"
#include "tonemap/RenderTransformLut.h"
#include "post_demosaic/PostDemosaicProcessor.h"
#include "video/VideoFastPath.h"
#include "video_pipeline/VideoDemosaic.h"
#include <mutex>
#include <vector>
#include "video_pipeline/VideoProcessingConfig.h"
#include "vulkan/ImageResources.h"
namespace rawrcam::vulkan {
class VulkanContext;
}
namespace rawrcam::video {
class VideoProcessingResources final {
   public:
    explicit VideoProcessingResources(vulkan::VulkanContext& context) : context_(context) {}
    ~VideoProcessingResources();
    struct ProcessingKey {
        uint32_t width = 0, height = 0, rawWidth = 0, rawHeight = 0;
        VkFormat outputFormat = VK_FORMAT_UNDEFINED;
        uint32_t fccSteps = 0;
        float defringeStrength = 0.0f;
        // Image area without padded raw edges (lens profile image.cropEdges); empty = whole RAW.
        VideoKeptArea kept{};
        // Rawr 17U fork: digital zoom of the recording (camera/DigitalZoom.h), frozen at its start; 1 = none; -1 = it
        // follows the zoom live (camera/DigitalZoom.h videoLiveZoom).
        float zoom = 1.0f;
        bool operator==(const ProcessingKey& o) const noexcept {
            return width == o.width && height == o.height && rawWidth == o.rawWidth && rawHeight == o.rawHeight &&
                   outputFormat == o.outputFormat && fccSteps == o.fccSteps && defringeStrength == o.defringeStrength &&
                   kept == o.kept && zoom == o.zoom;
        }
        bool operator!=(const ProcessingKey& o) const noexcept { return !(*this == o); }
        std::string describe() const {
            return std::to_string(width) + "x" + std::to_string(height) + " raw " + std::to_string(rawWidth) + "x" +
                   std::to_string(rawHeight) + " fmt " + std::to_string(outputFormat) + " fcc " +
                   std::to_string(fccSteps) + " defringe " + std::to_string(defringeStrength) +
                   (kept.valid() ? " kept " + std::to_string(kept.x) + "," + std::to_string(kept.y) + " " +
                                       std::to_string(kept.width) + "x" + std::to_string(kept.height)
                                 : std::string()) +
                   (zoom < 0.0f ? std::string(" zoom live") : zoom > 1.001f ? " zoom " + std::to_string(zoom) : std::string());
        }
    };
    // Processing built ahead of a recording, possibly off the engine lock.
    struct Prepared {
        ProcessingKey key{};
        VkDevice device = VK_NULL_HANDLE;
        std::unique_ptr<tonemap::TonemapEngine> tonemap;
        std::unique_ptr<rawrcam::tonemap_integration::LookEngineSync> lookSync;  // after tonemap: destroyed first
        std::unique_ptr<VideoDemosaic> demosaic;
        // 17U fast path (RAW -> P010 in one pass) and the RGBA16F tonemap that bakes its LUT.
        std::unique_ptr<tonemap::TonemapEngine> fastBake;
        std::unique_ptr<VideoFastPath> fast;
        std::array<std::unique_ptr<rawr::post::PostDemosaicProcessor>, rawrcam::imaging::kRealtimeFramesInFlight>
            post{};
        std::array<rawrcam::vulkan::OwnedImage, rawrcam::imaging::kRealtimeFramesInFlight> monitor{};
        rawrcam::vulkan::OwnedImage dummyMonitor{};
        std::array<VkQueryPool, rawrcam::imaging::kRealtimeFramesInFlight> stagePools{};
        std::array<VkQueryPool, rawrcam::imaging::kRealtimeFramesInFlight> monitorPools{};
        Prepared() = default;
        Prepared(Prepared&&) = default;
        Prepared& operator=(Prepared&&) = delete;
        ~Prepared();
    };
    static Prepared prepare(vulkan::VulkanContext& context, const ProcessingKey& key,
                            const VideoProcessingConfig& config, const rawrcam::tonemap_integration::RenderTransformLut* renderLut);
    void install(Prepared&& prepared);
    void release() noexcept;
    void updateRenderLut(const rawrcam::tonemap_integration::RenderTransformLut* renderLut, bool recording);
    // The look the next frames render (look engine; VideoRecorder syncs it). Any thread.
    void requestLook(const rawrcam::tonemap_integration::LookSpec& spec) {
        std::lock_guard<std::mutex> lock(lookMutex_);
        requestedLook_ = spec;
    }
    std::optional<rawrcam::tonemap_integration::LookSpec> requestedLook() const {
        std::lock_guard<std::mutex> lock(lookMutex_);
        return requestedLook_;
    }
    bool hasProcessing(const ProcessingKey& key) const noexcept { return tonemap_ && processingKey_ == key; }
    // Rawr 17U fork: processing that matches the key in all but the RAW size and image area (another lens of the same
    // video settings): switchRaw serves it and keeps the other lenses' prebuilt stages, which a full rebuild drops.
    bool differsOnlyInRaw(const ProcessingKey& key) const noexcept {
        if (!tonemap_ || !demosaic_) return false;
        auto same = key;
        same.rawWidth = processingKey_.rawWidth;
        same.rawHeight = processingKey_.rawHeight;
        same.kept = processingKey_.kept;
        return processingKey_ == same;
    }
    void beginRecording();
    // Rawr 17U fork, lens switch while recording: rebuilds only the RAW stage for the new lens's RAW size and image
    // area (same output size, zoom and the rest); a no-op when they match. Throws if the new RAW cannot fill the
    // output. Idles the GPU first.
    void switchRaw(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept);
    // Rawr 17U fork (Dec 24, stab-tele-ring): the RAW stage for the frame about to be rendered, taken from the cache
    // only (never built here, no GPU idle): with the stabiliser look-ahead a lens switch reaches the encoder a ring
    // later than the camera, so the frames of the lens left behind still need its stage after switchLens swapped
    // it out. keptKnown = false matches the RAW size only. A stage of another image area of the same size is taken
    // when no exact one is cached (the right RAW size is what the stage must fit). Missing: no stage of that size.
    enum class RawSelect { Current, Swapped, Missing };
    RawSelect selectRaw(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept, bool keptKnown);
    // Rawr 17U fork (Dec 15): builds the RAW stage of a lens running beside the recording's (Lens switch: Seamless),
    // so the switch to it only swaps stages: rebuilding it there took ~260 ms at 4K60, every frame of it dropped.
    // Any thread; no lock held while it builds.
    void prebuildRaw(uint32_t rawWidth, uint32_t rawHeight, const VideoKeptArea& kept);
    // Rawr 17U fork (audit 12): the cached stages none of `wanted` names are dropped (a stage built for another fps's
    // image area, or a lens no longer asked for), so prebuildRaw has room for the right ones. Idles the GPU when it
    // drops any: not while recording.
    struct RawStageWant {
        uint32_t rawWidth = 0, rawHeight = 0;
        VideoKeptArea kept{};
    };
    void pruneRaw(const std::vector<RawStageWant>& wanted);
    const char* rawStageMethod() const noexcept { return demosaic_ ? demosaic_->method() : "none"; }
    VkImageView monitorView(uint32_t slot) const noexcept { return monitor_[slot].view; }
    VkImage monitorImage(uint32_t slot) const noexcept { return monitor_[slot].image; }
    void beginMonitorTiming(VkCommandBuffer command, uint32_t slot);
    void endMonitorTiming(VkCommandBuffer command, uint32_t slot);
    std::string stageTimingJson() const;

   private:
    friend class VideoRecorder;
    vulkan::VulkanContext& context_;
    ProcessingKey processingKey_{};
    std::unique_ptr<tonemap::TonemapEngine> tonemap_;
    // Look engine: keeps tonemap_ in step with requestedLook_ (VideoRecorder syncs it per frame).
    // Reset before tonemap_.
    std::unique_ptr<rawrcam::tonemap_integration::LookEngineSync> lookSync_;
    mutable std::mutex lookMutex_;
    std::optional<rawrcam::tonemap_integration::LookSpec> requestedLook_;
    std::unique_ptr<VideoDemosaic> demosaic_;
    // RAW stages of the other lenses (prebuilt, or left by a switch), for this processing (size, zoom, resample).
    struct CachedRawStage {
        uint32_t rawWidth = 0, rawHeight = 0;
        VideoKeptArea kept{};
        uint32_t width = 0, height = 0;
        float zoom = 1.0f;
        std::unique_ptr<VideoDemosaic> demosaic;
    };
    std::mutex rawCacheMutex_;  // rawCache_, and processingKey_'s RAW fields as prebuildRaw reads them
    std::vector<CachedRawStage> rawCache_;
    static constexpr size_t kRawCacheSize = 2;  // the other rear lenses (17U: 3 in all); ~250 MB a stage at 4K
    std::unique_ptr<tonemap::TonemapEngine> fastBake_;
    std::unique_ptr<VideoFastPath> fast_;
    bool fastLogged_ = false;
    bool fastZoomed_ = false;  // Rawr 17U fork: last frame of a zoom-following recording left the fast path for zoom
    std::array<std::unique_ptr<rawr::post::PostDemosaicProcessor>, rawrcam::imaging::kRealtimeFramesInFlight> post_{};
    std::array<std::unique_ptr<develop::rendered::DcpRenderStage>, rawrcam::imaging::kRealtimeFramesInFlight> dcp_{};
    // Look engine Dynamic Range stage, one slot per frame slot; built on the first frame that needs it.
    std::unique_ptr<develop::rendered::DynamicRangeStage> dynamicRange_;
    std::array<rawrcam::vulkan::OwnedImage, rawrcam::imaging::kRealtimeFramesInFlight> monitor_{};
    std::array<bool, rawrcam::imaging::kRealtimeFramesInFlight> monitorInitialized_{};
    // Per-slot timestamps: 0-5 and 10-11 are written by PostDemosaicProcessor,
    // 12-15 bracket demosaic, post and tonemap. Read back when a slot is reused.
    // PostDemosaicProcessor also writes 16-17 (defringe + tone tap).
    static constexpr uint32_t kStageQueries = 18;
    static constexpr uint32_t kStageCount = 8;
    void collectStageTiming(uint32_t frameSlot);
    std::array<VkQueryPool, rawrcam::imaging::kRealtimeFramesInFlight> stagePools_{};
    std::array<VkQueryPool, rawrcam::imaging::kRealtimeFramesInFlight> monitorPools_{};
    std::array<bool, rawrcam::imaging::kRealtimeFramesInFlight> monitorPending_{};
    double monitorSumMs_ = 0.0;
    uint64_t monitorSamples_ = 0;
    std::array<bool, rawrcam::imaging::kRealtimeFramesInFlight> stagePending_{};
    std::array<double, kStageCount> stageSumMs_{};
    // Rawr 17U fork: film in video timing - the last collected frame of each slot (tone stage = the film; total).
    std::array<double, rawrcam::imaging::kRealtimeFramesInFlight> lastToneMs_{}, lastTotalMs_{};
    std::array<bool, rawrcam::imaging::kRealtimeFramesInFlight> lastFresh_{};
    uint64_t stageSamples_ = 0;
    rawrcam::diagnostics::RecentPeak totalPeak_;
    double timestampPeriodNs_ = 1.0;
    rawrcam::vulkan::OwnedImage dummyMonitor_{};
    bool dummyMonitorInitialized_ = false;
};
}  // namespace rawrcam::video
