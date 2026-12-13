#pragma once
#include <rawr/raw_gpu_pipeline/FrameParameters.h>
#include <rawr/raw_merge_hdrplus_gpu/RawMergeHdrPlusGpu.h>
#ifdef RAWR_HDRB
#include <rawr/raw_gpu_pipeline/ScratchLayout.h>
#endif
#include <rawr/zsl_ring/RawImageRing.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <chrono>
#include <functional>
#include <utility>
#include <mutex>
#include <optional>
#include <vector>

namespace rawr::raw_gpu_pipeline {
// HdrPlusFrequency: HDR+ per-frequency Wiener merge (upstream "Higher quality"). Rexture: kernel-regression Bayer merge
// (module merge_rexture). Both write Bayer values into the RGBA16F output at 1x.
enum class MergeAlgorithm : std::uint32_t { HdrPlusFrequency = 2, Rexture = 4 };

inline constexpr bool rexturePrefetchEnabled(std::uint32_t width, std::uint32_t height) {
    return std::uint64_t(width) * height >= 12'000'000u;
}

struct BurstFrame {
    rawr::zsl_ring::GpuRawImageView raw{};
    MultiframeFrameParameters parameters{};
    // Linear exposure (exposure time x gain, any consistent unit); only ratios
    // to the reference are used, by the HDR+ merges. <= 0 = unknown, treated
    // as the reference exposure.
    float exposure = 0.0f;
};
struct BurstStageTimings {
    double initializeMs = 0.0;
    double referencePrepareMs = 0.0;
    double referenceStatsMs = 0.0;
    double companionPrepareMs = 0.0;
    double alignmentMs = 0.0;
    double kernelStatsMs = 0.0;
    double robustnessMs = 0.0;
    double accumulationMs = 0.0;
    double finalizeMs = 0.0;
    double noiseEstimateMs = 0.0;
    double totalMs = 0.0;
    // Companions whose alignment ran on the GPU (not supplied through setExternalFlow): their prepare + alignment/robustness chunks'
    // GPU time summed, and their count. The app's CPU-alignment gate reads the cost per frame from these.
    double gpuAlignedMs = 0.0;
    std::uint32_t gpuAlignedCompanions = 0;
    // Where the wall time of the run goes. The stage timings above are GPU timestamps; the host side of every
    // submission (record, submit, fence wait, query readback) and the host work between submissions are not in them.
    // chunkWallMs = chunkRecordMs + chunkSubmitMs + chunkWaitMs + readback; totalMs - chunkWallMs = host time between
    // submissions (frame loads, pairing, noise fit setup, ...).
    std::uint32_t chunkCount = 0;
    double chunkWallMs = 0.0, chunkRecordMs = 0.0, chunkSubmitMs = 0.0, chunkWaitMs = 0.0, chunkGpuMs = 0.0;
    // Part of the host time: the merge thread blocked on frame loads (journal-backed bursts: file read + upload, or
    // waiting for the prefetched next companion). 0 when every frame was resident.
    double frameLoadWaitMs = 0.0;
    [[nodiscard]] double alignmentTotalMs() const noexcept {
        return referencePrepareMs + companionPrepareMs + alignmentMs;
    }
    [[nodiscard]] double mergeTotalMs() const noexcept {
        return referenceStatsMs + kernelStatsMs + robustnessMs + accumulationMs + finalizeMs;
    }
};
struct BurstRunResult {
    std::uint32_t referenceIndex = 0;
    std::uint32_t frameCount = 0;
    VkImage output = VK_NULL_HANDLE;
    VkImageView outputView = VK_NULL_HANDLE;
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
    Extent2D outputExtent{};
    VkDeviceSize physicalImageBytes = 0;
    VkDeviceSize physicalBufferBytes = 0;
    std::uint32_t submissionCount = 0;
    bool resourcesReused = false;
    bool pipelineCacheReused = false;
    BurstStageTimings timings{};
    // HDR+ only: normalized full-precision R32F CFA plane (same extent as
    // output) for the 16-bit merged DNG projection. HDR+ Quality only (null for Rexture).
    VkImage cfaImage = VK_NULL_HANDLE;
    VkImageView cfaView = VK_NULL_HANDLE;
    // Set when estimateNoiseFromBurst produced the profile this run merged with.
    bool noiseEstimated = false;
    rawr::raw_merge_common::CfaNoiseProfile estimatedNoise{};
    // HDR+ Quality: frames' worth of averaging the merged image actually got (harmonic mean over tiles of 1 + frames that
    // merged). Frames gated out of moving tiles do not count, so it is below frameCount when the scene moved; 0 = not reported.
    float effectiveFrames = 0.0f;
    // Rawr 17U fork, HDR+ Bracketed (Steve's v26) with a highlight layer: the output was scaled down by this many EV to hold
    // the range the layer adds (the DNG and the render lift it back); 0 = not scaled (every other merge).
    float outputScaleEv = 0.0f;
};
// Synchronous correctness executor. The app runs it on a background worker while
// borrowing pinned RAW16 images from RawImageRing. It uses the app's existing Vulkan queue via Submit.
class AndroidBurstCoordinator final {
   public:
    enum class Stage : std::uint32_t {
        ArenaInitializeBegin = 1,
        ArenaInitializeEnd = 2,
        RecordBegin = 3,
        RecordEnd = 4,
        SubmitBegin = 5,
        SubmitEnd = 6,
        FenceWaitBegin = 7,
        FenceWaitEnd = 8,
        ChunkBegin = 9,
        ChunkEnd = 10,
    };
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;
    using StageSink = std::function<void(Stage, VkDeviceSize, VkDeviceSize)>;
    using FrameConsumed = std::function<void(std::uint32_t)>;
    // Makes frames[i].raw usable (idempotent). Rexture may load one companion on
    // a worker while the merge thread consumes an earlier one. Loads are serial.
    // Leave unset when all frames are already resident.
    using FrameLoad = std::function<void(std::uint32_t)>;
    // Debug/verification hook for the Rexture merge: called after each stage group has finished on the GPU (the
    // arena's images then hold that stage's results). Unset in production.
    using RextureObserver = std::function<void(const char* stage, std::uint32_t frame, const ResourceArena&)>;
    // Set before initialize(): an observer also makes the arena include the verification-only debug images.
    void setRextureObserver(RextureObserver observer) {
        rextureObserver_ = std::move(observer);
        rextureDebug_ = static_cast<bool>(rextureObserver_);
    }
    // Tools only: the same stage callbacks on the production path (no verification kernels or images).
    void setRextureProbe(RextureObserver observer) {
        rextureObserver_ = std::move(observer);
        rextureDebug_ = false;
    }
    // Rexture alignment computed outside (on the CPU, overlapped with the merge). begin() is called once per run, before
    // any companion, with the noise model the merge uses. fetch(frame, gridW, gridH) is asked before a companion is
    // processed: a pointer to that frame's finest-level flow (gridW x gridH cells, x and y per cell, full-resolution
    // pixels; it must stay valid until run() returns) makes the merge take it instead of aligning the frame, nullptr
    // leaves the frame to the GPU. Cleared with empty functions.
    using ExternalFlowBegin = std::function<void(float noiseAlpha, float noiseBeta)>;
    using ExternalFlowFetch = std::function<const float*(std::uint32_t frame, std::uint32_t gridW, std::uint32_t gridH)>;
    void setExternalFlow(ExternalFlowBegin begin, ExternalFlowFetch fetch) {
        externalFlowBegin_ = std::move(begin);
        externalFlowFetch_ = std::move(fetch);
    }
    AndroidBurstCoordinator() = default;
    ~AndroidBurstCoordinator() { reset(); }
    AndroidBurstCoordinator(const AndroidBurstCoordinator&) = delete;
    AndroidBurstCoordinator& operator=(const AndroidBurstCoordinator&) = delete;
    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit,
                    std::uint32_t width, std::uint32_t height, StageSink stageSink = {},
                    rawr::raw_merge_common::Config merge = {}, MergeAlgorithm algorithm = MergeAlgorithm::Rexture,
                    rawr::raw_merge_hdrplus_gpu::Config hdrplus = {});
    // Pre-creates pipelines, command pool, fence and timestamp pool on a
    // background thread so the first burst skips cold init. Arena images
    // (~1.3GB) stay lazy. Safe to call before initialize(); initialize()
    // reuses the warmed infrastructure. Never throws-fatal: callers log.
    void warmPipelines(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily);
    // warmPipelines plus arena creation for the last-used merge algorithm and
    // output scale . Makes even the first burst fully warm when geometry
    // matches. Holds ~1.3GB while the camera is open; reset()/resetConfiguration
    // release it. Same reuse rules as initialize().
    // Merge algorithm id (MergeAlgorithm) the next warmAll / burst will lay its arena out for.
    std::uint32_t nextAlgorithmId() const noexcept { return static_cast<std::uint32_t>(lastAlgorithm_); }
    void warmAll(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, std::uint32_t width,
                 std::uint32_t height);
    // A live preview shares the GPU. Yield between the Rexture final image, grain and restoration passes.
    BurstRunResult run(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                       FrameConsumed frameConsumed = {}, FrameLoad frameLoad = {}, bool livePreview = false);
    // One-shot wait inserted on the next submitted chunk (cross-queue memory
    // edge, e.g. prior-queue writes to borrowed inputs). The coordinator does
    // not own the semaphore; the caller signals it before run() and destroys
    // it after. Cleared after first use; no-op when VK_NULL_HANDLE.
    void setInitialWaitSemaphore(VkSemaphore semaphore) noexcept { initialWait_ = semaphore; }
    // Rexture detail fit (raw_merge_rexture_gpu::Config::detailRestore, "Rexturation") for the next run(); off by default.
    void setRextureDetailRestore(bool on) noexcept { rextureDetailRestore_ = on; }
    // Rawr 17U fork: long-exposure bursts (NIGHT): hot pixels found in the first and last frame are repaired in every
    // frame before the Rexture merge (rx_hot_detect / rx_hot_conceal). Sites repaired in the last run: lastHotPixels().
    void setHotPixelConceal(bool on) noexcept { hotPixelConceal_ = on; }
    [[nodiscard]] std::uint32_t lastHotPixels() const noexcept { return lastHotPixels_; }
    // Their sites in the last run, [x0, y0, x1, y1, ...] (empty when none were looked for).
    [[nodiscard]] const std::vector<std::int32_t>& lastHotSites() const noexcept { return lastHotSites_; }
    // Rexturation's step at full strength (raw_merge_rexture_gpu::Config::fullDetailStep) for the next run(); off by default.
    void setRextureFullDetailStep(bool on) noexcept { rextureFullDetailStep_ = on; }
    // Rexture moving-texture restore (raw_merge_rexture_gpu::Config::movingRestore) for the next run(); on by default.
    void setRextureMovingRestore(bool on) noexcept { rextureMovingRestore_ = on; }
    // Rexture companions: submit each chunk while the previous one still runs, so the GPU does not idle between them (on
    // Adreno 840 the synchronous submit / wait cost ~140 ms of a 30-frame 12 MP merge, and the GPU clocked lower). Only
    // where the merge queue has a lower priority than the preview's, so the preview still runs at every chunk boundary.
    void setPipelinedChunks(bool on) noexcept { pipelinedChunks_ = on; }
    // Captures provide the start of their tagged suffix. Replay can opt in for every brighter companion.
    void setRextureShadowWeighting(bool on, std::optional<std::uint32_t> firstLongFrame = {}) noexcept {
        rextureShadowWeighting_ = on;
        rextureFirstLongFrame_ = firstLongFrame;
    }
    // Frees the large per-geometry image/buffer arena after the merged output
    // has been projected, while retaining pipelines and command infrastructure.
    void releaseScratch() noexcept;
    void reset() noexcept;

   private:
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t queueFamily_ = 0, width_ = 0, height_ = 0;
    Submit submit_{};
    StageSink stageSink_{};
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;   // the slot being recorded (commands_[slot_])
    VkFence fence_ = VK_NULL_HANDLE;             // its fence
    // Two submission slots: a queued chunk (queueChunk) runs in one while the next is recorded in the other.
    VkCommandBuffer commands_[2]{};
    VkFence fences_[2]{};
    struct QueuedChunk {
        bool busy = false;
        std::function<void(double)> done;   // GPU ms (wall from submission when timestamps are unsupported)
        std::chrono::steady_clock::time_point submitted{};
    };
    QueuedChunk queued_[2]{};
    std::uint32_t slot_ = 0, queryBase_ = 0;
    bool pipelinedChunks_ = false;
    VkSemaphore initialWait_ = VK_NULL_HANDLE;
    // Last merge selection seen (survives reset: self-tuning warmup heuristic, so warmAll builds the arena the next burst
    // will use).
    MergeAlgorithm lastAlgorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config lastHdrPlus_{};
    // Guards initialize/warmPipelines/reset (pipelines + pools + handles).
    // run() is called after initialize() returns on the same worker.
    std::mutex initMutex_;
    std::mutex runMutex_;  // held for a whole run(): the warm-up must not replace the arena under a merge
    bool executionReady_ = false;
    void resetLocked() noexcept;
    void resetInfraLocked() noexcept;
    void ensureExecutionInfra(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily);
    VkQueryPool timestampPool_ = VK_NULL_HANDLE;
    float timestampPeriodNs_ = 0.0f;
    bool timestampsSupported_ = false;
    ResourceArena arena_{};
    VulkanExecutor executor_{};
    rawr::raw_merge_common::Config merge_{};
    MergeAlgorithm algorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config hdrplus_{};
    // Which layout arena_ currently holds (HDR+ geometry depends on its config).
    MergeAlgorithm arenaAlgorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config arenaHdrPlus_{};
    [[nodiscard]] bool arenaMatchesSelection() const noexcept;
    void initializeArenaLocked(VkPhysicalDevice physical, VkDevice device);
    // One recorded submission, fence-waited; returns wall ms and GPU timestamp intervals.
    using ChunkTiming = std::pair<double, std::vector<double>>;
    ChunkTiming executeChunk(std::uint32_t chunkCode, std::uint32_t frameIndex, std::uint32_t queryCount,
                             const std::function<void()>& record);
    void recordTimestamp(std::uint32_t query);
    // Records and submits a chunk without waiting; done(gpu ms) runs once its fence has been seen (by a later queueChunk,
    // executeChunk or finishQueuedChunks). Two timestamps (0, 1).
    void queueChunk(std::uint32_t chunkCode, std::uint32_t frameIndex, const std::function<void()>& record,
                    std::function<void(double)> done);
    // Waits for the queued chunks in submission order; runs their completions unless discarding (error / teardown paths).
    void finishQueuedChunks(bool runCompletions);
    void finishQueuedSlot(std::uint32_t slot, bool runCompletion);
    void waitAllSubmissions() noexcept;   // teardown: every in-flight submission, completions dropped
    bool estimateNoiseFromBurst(const std::vector<BurstFrame>& frames, std::uint32_t ref, const FrameLoad& frameLoad,
                                BurstStageTimings& timings);
    RextureObserver rextureObserver_{};
    ExternalFlowBegin externalFlowBegin_{};
    ExternalFlowFetch externalFlowFetch_{};
    bool rextureDebug_ = false, arenaRextureDebug_ = false;
    bool rextureDetailRestore_ = false;
    bool rextureFullDetailStep_ = false;
    bool rextureMovingRestore_ = true;
    bool rextureShadowWeighting_ = false;
    std::optional<std::uint32_t> rextureFirstLongFrame_;
    bool arenaRextureDetail_ = false;
    void concealHotPixels(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex);
    BurstRunResult runRexture(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                              const FrameConsumed& frameConsumed, const FrameLoad& frameLoad, bool livePreview);
    BurstRunResult runHdrPlusFrequency(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                                       const FrameConsumed& frameConsumed, const FrameLoad& frameLoad);
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed (Steve's v26), in AndroidBurstCoordinatorBracket.cpp
    BurstRunResult runHdrPlusBracketed(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                                       const FrameConsumed& frameConsumed, const FrameLoad& frameLoad);
    static std::uint32_t bracketNoiseNeighbour(const std::vector<BurstFrame>& frames, std::uint32_t ref, std::uint32_t fallback);
    static ScratchLayout bracketScratchLayout(std::uint32_t width, std::uint32_t height,
                                              const rawr::raw_merge_hdrplus_gpu::Config& hdrplus);
#endif
    bool arenaReady_ = false;
    bool layoutsInitialized_ = false;
    bool submissionInFlight_ = false;
    BurstStageTimings chunkStats_{};  // per-run accumulation of the chunk fields, copied into the result's timings
    bool resourcesReused_ = false;
    bool pipelineCacheReused_ = false;
    double pendingInitializeMs_ = 0.0;
    // Small host-visible coherent buffers: burst noise block statistics
    // (GPU -> host) and the hot-pixel list (host -> GPU).
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        void* mapped = nullptr;
    };
    HostBuffer noiseStats_{};
    HostBuffer hotPixels_{};
    HostBuffer hotList_{};  // Rawr 17U fork: rx_hot_detect's list (count, then sites)
    bool hotPixelConceal_ = false;
    std::uint32_t lastHotPixels_ = 0;
    std::vector<std::int32_t> lastHotSites_;
    HostBuffer effectiveFrames_{};
    HostBuffer externalFlow_{};  // two flow grids (one per pair slot), host -> GPU
    void ensureHostBuffer(HostBuffer& buffer, VkDeviceSize bytes);
    void destroyHostBuffer(HostBuffer& buffer) noexcept;
    void destroyHostBuffers() noexcept;
};
}  // namespace rawr::raw_gpu_pipeline
