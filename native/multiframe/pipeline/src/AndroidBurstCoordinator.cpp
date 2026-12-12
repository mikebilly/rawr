#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/raw_gpu_pipeline/BurstNoiseEstimate.h>
#include <rawr/raw_gpu_pipeline/HdrPlusRecorder.h>
#include <rawr/raw_gpu_pipeline/RextureRecorder.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif
namespace rawr::raw_gpu_pipeline {
namespace {
constexpr std::uint32_t kTimestampQueryCapacity = 64u;
void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(what);
}
struct NoiseEstimatePc {
    float referenceBlack[4];
    float neighbourBlack[4];
    float referenceWhite, neighbourWhite;
    std::int32_t width, height, blocksX;
};
// Uniform HDR+ merges: gain that scales frame i to the reference exposure
// (AE may still be settling across the ZSL ring). Upstream compensates any
// exposure-time x ISO difference; unequal frames merged as equal leave a
// half-tile grid in the frequency merge. 1 when unknown or within 0.1%.
float exposureGain(const std::vector<BurstFrame>& frames, std::uint32_t ref, std::uint32_t i) {
    const float r = frames[ref].exposure, e = frames[i].exposure;
    if (!(r > 0.0f) || !(e > 0.0f)) return 1.0f;
    const float gain = r / e;
    return std::fabs(gain - 1.0f) > 1.0e-3f ? gain : 1.0f;
}
}  // namespace
void AndroidBurstCoordinator::ensureHostBuffer(HostBuffer& hb, VkDeviceSize bytes) {
    if (hb.buffer && hb.bytes >= bytes) return;
    destroyHostBuffer(hb);
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &bi, nullptr, &hb.buffer), "multiframe host buffer");
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(device_, hb.buffer, &mr);
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &props);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::uint32_t type = UINT32_MAX;
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    if (type == UINT32_MAX) {
        destroyHostBuffer(hb);
        throw std::runtime_error("multiframe host buffer: no host-visible memory");
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    check(vkAllocateMemory(device_, &ai, nullptr, &hb.memory), "multiframe host buffer memory");
    check(vkBindBufferMemory(device_, hb.buffer, hb.memory, 0), "multiframe host buffer bind");
    check(vkMapMemory(device_, hb.memory, 0, VK_WHOLE_SIZE, 0, &hb.mapped), "multiframe host buffer map");
    hb.bytes = bytes;
}
void AndroidBurstCoordinator::destroyHostBuffer(HostBuffer& hb) noexcept {
    if (!device_) return;
    if (hb.mapped) vkUnmapMemory(device_, hb.memory);
    if (hb.buffer) vkDestroyBuffer(device_, hb.buffer, nullptr);
    if (hb.memory) vkFreeMemory(device_, hb.memory, nullptr);
    hb = {};
}
void AndroidBurstCoordinator::destroyHostBuffers() noexcept {
    destroyHostBuffer(noiseStats_);
    destroyHostBuffer(hotPixels_);
    destroyHostBuffer(hotList_);
    destroyHostBuffer(effectiveFrames_);
    destroyHostBuffer(externalFlow_);
}
void AndroidBurstCoordinator::warmPipelines(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf) {
    if (!physical || !device) throw std::invalid_argument("multiframe burst: invalid warmup handles");
    std::lock_guard<std::mutex> lock(initMutex_);
    if (!(executionReady_ && device_ == device && queueFamily_ == qf)) {
        // New (or no) device: everything device-bound, including any arena, is stale.
        resetLocked();
    }
    ensureExecutionInfra(physical, device, qf);
}

void AndroidBurstCoordinator::warmAll(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf, std::uint32_t w,
                                      std::uint32_t h) {
    if (!physical || !device || !w || !h) throw std::invalid_argument("multiframe burst: invalid warmup handles");
    // A burst already merging owns the arena; the burst itself leaves it ready, so there is nothing to warm.
    std::unique_lock<std::mutex> runLock(runMutex_, std::try_to_lock);
    if (!runLock.owns_lock()) return;
    std::lock_guard<std::mutex> lock(initMutex_);
    if (!(executionReady_ && device_ == device && queueFamily_ == qf)) {
        resetLocked();
    }
    ensureExecutionInfra(physical, device, qf);
    algorithm_ = lastAlgorithm_;
    hdrplus_ = lastHdrPlus_;
    if (arenaReady_ && width_ == w && height_ == h && arenaMatchesSelection()) return;
    width_ = w;
    height_ = h;
    initializeArenaLocked(physical, device);
    arenaReady_ = true;
    layoutsInitialized_ = false;
}

void AndroidBurstCoordinator::resetInfraLocked() noexcept {
    destroyHostBuffers();
    executor_.reset();
    if (device_ && timestampPool_) vkDestroyQueryPool(device_, timestampPool_, nullptr);
    for (auto& f : fences_) {
        if (device_ && f) vkDestroyFence(device_, f, nullptr);
        f = VK_NULL_HANDLE;
    }
    if (device_ && commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);   // frees commands_
    commandPool_ = VK_NULL_HANDLE;
    for (auto& c : commands_) c = VK_NULL_HANDLE;
    for (auto& q : queued_) q = {};
    slot_ = queryBase_ = 0;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    initialWait_ = VK_NULL_HANDLE;
    executionReady_ = false;
    timestampPool_ = VK_NULL_HANDLE;
    timestampPeriodNs_ = 0.0f;
    timestampsSupported_ = false;
    physical_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    queueFamily_ = 0;
}

void AndroidBurstCoordinator::ensureExecutionInfra(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf) {
    if (executionReady_ && device_ == device && queueFamily_ == qf) return;
    resetInfraLocked();
    physical_ = physical;
    device_ = device;
    queueFamily_ = qf;
    executor_.initialize(device, false);
    VkCommandPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = qf;
    check(vkCreateCommandPool(device, &pi, nullptr, &commandPool_), "multiframe command pool");
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = commandPool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 2;
    check(vkAllocateCommandBuffers(device, &ai, commands_), "multiframe command buffer");
    VkFenceCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (auto& f : fences_) check(vkCreateFence(device, &fi, nullptr, &f), "multiframe fence");
    slot_ = 0;
    command_ = commands_[0];
    fence_ = fences_[0];
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    std::uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
    timestampsSupported_ = qf < familyCount && families[qf].timestampValidBits != 0u;
    timestampPeriodNs_ = properties.limits.timestampPeriod;
    if (timestampsSupported_) {
        VkQueryPoolCreateInfo qi{};
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kTimestampQueryCapacity;
        check(vkCreateQueryPool(device, &qi, nullptr, &timestampPool_), "multiframe timestamp query pool");
    }
    executionReady_ = true;
}

bool AndroidBurstCoordinator::arenaMatchesSelection() const noexcept {
    if (arenaAlgorithm_ != algorithm_) return false;
    if (algorithm_ == MergeAlgorithm::Rexture) return arenaRextureDebug_ == rextureDebug_ && arenaRextureDetail_ == rextureDetailRestore_;
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed has its own arena layout (Steve's v26)
    if (arenaHdrPlus_.bracketed != hdrplus_.bracketed) return false;
#endif
    return arenaHdrPlus_.tileSize == hdrplus_.tileSize && arenaHdrPlus_.searchDistance == hdrplus_.searchDistance;
}
void AndroidBurstCoordinator::initializeArenaLocked(VkPhysicalDevice physical, VkDevice device) {
    if (algorithm_ == MergeAlgorithm::Rexture) {
        arena_.initialize(physical, device,
                          makeRextureScratchLayout(makeMultiframeGeometry(width_, height_, 1.0f), rextureDebug_, rextureDetailRestore_));
        arenaRextureDebug_ = rextureDebug_;
        arenaRextureDetail_ = rextureDetailRestore_;
    } else {
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed (Steve's v26): + its highlight layer and per-bin weights
        if (hdrplus_.bracketed) arena_.initialize(physical, device, bracketScratchLayout(width_, height_, hdrplus_)); else
#endif
        arena_.initialize(physical, device,
                          makeHdrPlusFrequencyScratchLayout(
                              rawr::raw_merge_hdrplus_gpu::makeFrequencyGeometry(width_, height_, hdrplus_), width_, height_));
        arenaHdrPlus_ = hdrplus_;
    }
    arenaAlgorithm_ = algorithm_;
}
void AndroidBurstCoordinator::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf, Submit submit,
                                         std::uint32_t w, std::uint32_t h, StageSink stageSink,
                                         rawr::raw_merge_common::Config merge, MergeAlgorithm algorithm,
                                         rawr::raw_merge_hdrplus_gpu::Config hdrplus) {
    if (!physical || !device || !submit || !w || !h)
        throw std::invalid_argument("multiframe burst: invalid initialize");
    if (!rawr::raw_merge_hdrplus_gpu::valid(hdrplus))
        throw std::invalid_argument("multiframe burst: invalid HDR+ tuning");
    if (!rawr::raw_merge_common::valid(merge)) throw std::invalid_argument("multiframe burst: invalid tuning");
    std::lock_guard<std::mutex> lock(initMutex_);
    lastAlgorithm_ = algorithm;
    lastHdrPlus_ = hdrplus;
    if (device_ == device && physical_ == physical && queueFamily_ == qf && width_ == w && height_ == h) {
        merge_ = merge;
        algorithm_ = algorithm;
        hdrplus_ = hdrplus;
        submit_ = std::move(submit);
        stageSink_ = std::move(stageSink);
        pipelineCacheReused_ = executionReady_;
        if (arenaReady_ && !arenaMatchesSelection()) {
            arena_.reset();
            arenaReady_ = false;
            layoutsInitialized_ = false;
        }
        resourcesReused_ = arenaReady_;
        if (!arenaReady_) {
            const auto initializeBegin = std::chrono::steady_clock::now();
            if (stageSink_) stageSink_(Stage::ArenaInitializeBegin, 0, 0);
            initializeArenaLocked(physical, device);
            arenaReady_ = true;
            layoutsInitialized_ = false;
            if (stageSink_)
                stageSink_(Stage::ArenaInitializeEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
            pendingInitializeMs_ = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - initializeBegin)
                                       .count();
        } else {
            pendingInitializeMs_ = 0.0;
        }
        return;
    }
    // Full path: geometry (arena) always rebuilt. Warmed pipelines/pools on the
    // same device are preserved; everything else is torn down. Stale semaphore
    // arms are always cleared (a previous failed run must not inject a wait).
    waitAllSubmissions();
    const bool warmedInfra = executionReady_ && device_ == device && physical_ == physical && queueFamily_ == qf;
    if (!warmedInfra) resetInfraLocked();
    initialWait_ = VK_NULL_HANDLE;
    arena_.reset();
    arenaReady_ = false;
    layoutsInitialized_ = false;
    submissionInFlight_ = false;
    resourcesReused_ = false;
    pipelineCacheReused_ = false;
    pendingInitializeMs_ = 0.0;
    submit_ = {};
    stageSink_ = {};
    const auto initializeBegin = std::chrono::steady_clock::now();
    merge_ = merge;
    algorithm_ = algorithm;
    hdrplus_ = hdrplus;
    submit_ = std::move(submit);
    stageSink_ = std::move(stageSink);
    width_ = w;
    height_ = h;
    if (stageSink_) stageSink_(Stage::ArenaInitializeBegin, 0, 0);
    ensureExecutionInfra(physical, device, qf);
    initializeArenaLocked(physical, device);
    arenaReady_ = true;
    if (stageSink_) stageSink_(Stage::ArenaInitializeEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
    resourcesReused_ = false;
    pipelineCacheReused_ = warmedInfra;
    pendingInitializeMs_ =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - initializeBegin).count();
}
AndroidBurstCoordinator::ChunkTiming AndroidBurstCoordinator::executeChunk(std::uint32_t chunkCode,
                                                                          std::uint32_t frameIndex,
                                                                          std::uint32_t queryCount,
                                                                          const std::function<void()>& record) {
    if (queryCount == 0u || queryCount > kTimestampQueryCapacity) throw std::invalid_argument("multiframe timestamp query count");
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    Clock::time_point submitBegin = begin, waitBegin = begin;
    if (stageSink_) stageSink_(Stage::ChunkBegin, chunkCode, frameIndex);
    try {
        finishQueuedChunks(true);   // a synchronous chunk follows everything queued before it
        queryBase_ = 0;
        if (submissionInFlight_) {
            const VkResult prior = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
            submissionInFlight_ = false;
            check(prior, "multiframe prior fence");
        }
        check(vkResetCommandBuffer(command_, 0), "multiframe reset command buffer");
        executor_.beginBatch();
        if (stageSink_) stageSink_(Stage::RecordBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command_, &bi), "multiframe begin");
        if (timestampsSupported_) vkCmdResetQueryPool(command_, timestampPool_, 0u, queryCount);
        record();
        check(vkEndCommandBuffer(command_), "multiframe end");
        if (stageSink_) stageSink_(Stage::RecordEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command_;
        // One-shot cross-queue edge (e.g. prior-queue writes to borrowed
        // inputs before a multiframe queue takes over). Consumed once.
        // NB: stage/semaphore must be locals: pWaitSemaphores must stay
        // valid through submit_, so they cannot alias the cleared member.
        VkSemaphore initialWait = initialWait_;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        initialWait_ = VK_NULL_HANDLE;
        if (initialWait != VK_NULL_HANDLE) {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &initialWait;
            si.pWaitDstStageMask = &waitStage;
        }
        check(vkResetFences(device_, 1, &fence_), "multiframe reset fence");
        if (stageSink_) stageSink_(Stage::SubmitBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        submitBegin = Clock::now();
        submit_(si, fence_);
        submissionInFlight_ = true;
        waitBegin = Clock::now();
        if (stageSink_) stageSink_(Stage::SubmitEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        if (stageSink_)
            stageSink_(Stage::FenceWaitBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        const VkResult executed = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        submissionInFlight_ = false;
        if (stageSink_) stageSink_(Stage::FenceWaitEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        check(executed, "multiframe execute");
    } catch (const std::exception& e) {
        throw std::runtime_error("multiframe chunk=" + std::to_string(chunkCode) +
                                 " frame=" + std::to_string(frameIndex) + ": " + e.what());
    }
    if (stageSink_) stageSink_(Stage::ChunkEnd, chunkCode, frameIndex);
    std::vector<double> gpuIntervals;
    if (timestampsSupported_ && queryCount > 1u) {
        std::array<std::uint64_t, kTimestampQueryCapacity> values{};
        check(vkGetQueryPoolResults(device_, timestampPool_, 0u, queryCount, queryCount * sizeof(values[0]),
                                    values.data(), sizeof(values[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "multiframe timestamp results");
        gpuIntervals.reserve(queryCount - 1u);
        for (std::uint32_t i = 1u; i < queryCount; ++i) {
            gpuIntervals.push_back(double(values[i] - values[i - 1u]) * double(timestampPeriodNs_) / 1.0e6);
        }
    }
    const auto end = Clock::now();
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const double wall = ms(end - begin);
    ++chunkStats_.chunkCount;
    chunkStats_.chunkWallMs += wall;
    chunkStats_.chunkRecordMs += ms(submitBegin - begin);
    chunkStats_.chunkSubmitMs += ms(waitBegin - submitBegin);
    chunkStats_.chunkWaitMs += ms(end - waitBegin);
    for (const double g : gpuIntervals) chunkStats_.chunkGpuMs += g;
    return std::pair<double, std::vector<double>>(wall, std::move(gpuIntervals));
}
void AndroidBurstCoordinator::recordTimestamp(std::uint32_t query) {
    if (timestampsSupported_)
        vkCmdWriteTimestamp(command_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestampPool_, queryBase_ + query);
}
void AndroidBurstCoordinator::queueChunk(std::uint32_t chunkCode, std::uint32_t frameIndex, const std::function<void()>& record,
                                         std::function<void(double)> done) {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const auto begin = Clock::now();
    Clock::time_point submitBegin = begin, recordBegin = begin;
    if (stageSink_) stageSink_(Stage::ChunkBegin, chunkCode, frameIndex);
    try {
        if (submissionInFlight_) {   // a synchronous chunk always waits for itself; kept for safety
            const VkResult prior = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
            submissionInFlight_ = false;
            check(prior, "multiframe prior fence");
        }
        const std::uint32_t s = slot_ ^ 1u;
        finishQueuedSlot(s, true);   // the chunk two back: its command buffer, descriptor sets and queries are reused
        recordBegin = Clock::now();  // that wait is counted as chunk wait time
        slot_ = s;
        command_ = commands_[s];
        fence_ = fences_[s];
        queryBase_ = 2u * s;
        check(vkResetCommandBuffer(command_, 0), "multiframe reset command buffer");
        executor_.beginBatch(s);
        if (stageSink_) stageSink_(Stage::RecordBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command_, &bi), "multiframe begin");
        if (timestampsSupported_) vkCmdResetQueryPool(command_, timestampPool_, queryBase_, 2u);
        record();
        check(vkEndCommandBuffer(command_), "multiframe end");
        if (stageSink_) stageSink_(Stage::RecordEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command_;
        VkSemaphore initialWait = initialWait_;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        initialWait_ = VK_NULL_HANDLE;
        if (initialWait != VK_NULL_HANDLE) {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &initialWait;
            si.pWaitDstStageMask = &waitStage;
        }
        check(vkResetFences(device_, 1, &fence_), "multiframe reset fence");
        if (stageSink_) stageSink_(Stage::SubmitBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        submitBegin = Clock::now();
        submit_(si, fence_);
        queued_[s].busy = true;
        queued_[s].done = std::move(done);
        queued_[s].submitted = Clock::now();
        if (stageSink_) stageSink_(Stage::SubmitEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
    } catch (const std::exception& e) {
        queryBase_ = 0;
        throw std::runtime_error("multiframe chunk=" + std::to_string(chunkCode) + " frame=" + std::to_string(frameIndex) +
                                 ": " + e.what());
    }
    queryBase_ = 0;
    if (stageSink_) stageSink_(Stage::ChunkEnd, chunkCode, frameIndex);
    const auto end = Clock::now();
    ++chunkStats_.chunkCount;
    chunkStats_.chunkWallMs += ms(end - begin);
    chunkStats_.chunkRecordMs += ms(submitBegin - recordBegin);
    chunkStats_.chunkSubmitMs += ms(end - submitBegin);
}
void AndroidBurstCoordinator::finishQueuedSlot(std::uint32_t s, bool runCompletion) {
    auto& q = queued_[s];
    if (!q.busy) return;
    using Clock = std::chrono::steady_clock;
    const auto waitBegin = Clock::now();
    const VkResult executed = vkWaitForFences(device_, 1, &fences_[s], VK_TRUE, UINT64_MAX);
    q.busy = false;
    auto done = std::move(q.done);
    q.done = {};
    chunkStats_.chunkWaitMs += std::chrono::duration<double, std::milli>(Clock::now() - waitBegin).count();
    check(executed, "multiframe queued chunk");
    double gpu = std::chrono::duration<double, std::milli>(Clock::now() - q.submitted).count();
    if (timestampsSupported_) {
        std::uint64_t values[2]{};
        check(vkGetQueryPoolResults(device_, timestampPool_, 2u * s, 2u, sizeof(values), values, sizeof(values[0]),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "multiframe timestamp results");
        gpu = double(values[1] - values[0]) * double(timestampPeriodNs_) / 1.0e6;
        chunkStats_.chunkGpuMs += gpu;
    }
    if (runCompletion && done) done(gpu);
}
void AndroidBurstCoordinator::finishQueuedChunks(bool runCompletions) {
    finishQueuedSlot(slot_ ^ 1u, runCompletions);   // submission order: the other slot was queued first
    finishQueuedSlot(slot_, runCompletions);
}
void AndroidBurstCoordinator::waitAllSubmissions() noexcept {
    if (!device_) return;
    for (std::uint32_t s = 0; s < 2u; ++s)
        if (queued_[s].busy && fences_[s]) {
            (void)vkWaitForFences(device_, 1, &fences_[s], VK_TRUE, UINT64_MAX);
            queued_[s].busy = false;
            queued_[s].done = {};
        }
    if (fence_ && submissionInFlight_) (void)vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    submissionInFlight_ = false;
}
// Burst noise estimation: fits the noise profile from the reference and a neighbouring frame (flat static blocks). Sets
// merge_.sensorNoiseProfile on success; the caller restores merge_ afterwards. Returns whether a fit was used.
bool AndroidBurstCoordinator::estimateNoiseFromBurst(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                     const FrameLoad& frameLoad, BurstStageTimings& timings) {
    const auto timestamp = [&](std::uint32_t query) { recordTimestamp(query); };
    bool noiseEstimated = false;
    const auto normalCount = algorithm_ == MergeAlgorithm::Rexture && rextureShadowWeighting_ && rextureFirstLongFrame_
                                 ? std::min<std::size_t>(*rextureFirstLongFrame_, frames.size()) : frames.size();
    if (merge_.estimateNoiseFromBurst && normalCount >= 2u && ref < normalCount) {
        std::uint32_t neighbour = ref + 1u < normalCount ? ref + 1u : ref - 1u;
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed (Steve's v26)
        if (hdrplus_.bracketed) neighbour = bracketNoiseNeighbour(frames, ref, neighbour);
#endif
        if (frameLoad) {
            const auto loadBegin = std::chrono::steady_clock::now();
            frameLoad(neighbour);
            timings.frameLoadWaitMs +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - loadBegin).count();
        }
        const std::uint32_t blocksX = (width_ + kNoiseBlockSize - 1u) / kNoiseBlockSize;
        const std::uint32_t blocksY = (height_ + kNoiseBlockSize - 1u) / kNoiseBlockSize;
        ensureHostBuffer(noiseStats_, VkDeviceSize(blocksX) * blocksY * kNoiseBlockFloats * sizeof(float));
        NoiseEstimatePc pc{};
        for (std::size_t s = 0; s < 4u; ++s) {
            pc.referenceBlack[s] = frames[ref].parameters.normalization.blackByPhase[s];
            pc.neighbourBlack[s] = frames[neighbour].parameters.normalization.blackByPhase[s];
        }
        pc.referenceWhite = frames[ref].parameters.normalization.whiteLevel;
        pc.neighbourWhite = frames[neighbour].parameters.normalization.whiteLevel;
        pc.width = std::int32_t(width_);
        pc.height = std::int32_t(height_);
        pc.blocksX = std::int32_t(blocksX);
        const auto noiseTiming = executeChunk(2u, neighbour, 2u, [&] {
            timestamp(0u);
            executor_.record(command_, ShaderId::NoiseEstimate,
                             {{{0u, frames[ref].raw.view}, {1u, frames[neighbour].raw.view}},
                              {{2u, noiseStats_.buffer}}},
                             &pc, sizeof(pc), blocksX, blocksY, 1u);
            VkMemoryBarrier toHost{};
            toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                                 &toHost, 0, nullptr, 0, nullptr);
            timestamp(1u);
        });
        timings.noiseEstimateMs = noiseTiming.second.empty() ? noiseTiming.first : noiseTiming.second.front();
        const auto fit = fitBurstNoise(static_cast<const float*>(noiseStats_.mapped), blocksX * blocksY);
        if (fit) {
            merge_.sensorNoiseProfile = fit->profile;
            merge_.highSignalNoiseProfile.reset();
            merge_.noiseKneeBySite.fill(0.0f);
            noiseEstimated = true;
        }
    }
    return noiseEstimated;
}
BurstRunResult AndroidBurstCoordinator::run(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                            FrameConsumed frameConsumed, FrameLoad frameLoad, bool livePreview) {
    std::lock_guard<std::mutex> runLock(runMutex_);
    if (!device_ || !arenaReady_ || frames.size() < 2 || ref >= frames.size())
        throw std::invalid_argument("multiframe burst: invalid run");
    if (frames[ref].raw.ref.width != width_ || frames[ref].raw.ref.height != height_)
        throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    // Chunk codes are stable trace ABI for device diagnostics. Companion work
    // deliberately remains split at scheduling boundaries so preview submits can
    // interleave on the shared graphics queue. Alignment is additionally split
    // per coarse-to-fine level (chunk 11 repeats): a whole companion's
    // alignment holds the GPU for ~35ms, starving 30/60fps preview, while a
    // single level holds it for ~1-20ms. Recorded commands are unchanged.
    // 1=reference, 11=prepare/alignment, 12=kernel/stats,
    // 13=robustness, 14=accumulate, 20=finalize.
    chunkStats_ = {};
    if (algorithm_ == MergeAlgorithm::Rexture) return runRexture(frames, ref, frameConsumed, frameLoad, livePreview);
#ifdef RAWR_HDRB  // Rawr 17U fork: HDR+ Bracketed, its own run (AndroidBurstCoordinatorBracket.cpp, Steve's v26)
    if (hdrplus_.bracketed) return runHdrPlusBracketed(frames, ref, frameConsumed, frameLoad);
#endif
    return runHdrPlusFrequency(frames, ref, frameConsumed, frameLoad);
}
// Rawr 17U fork: hot pixels of a long-exposure burst, repaired in place in every RAW frame before anything reads them
// (Rexture since Dec 6, HDR+ and HDR+ Bracketed since Dec 10). Resident frames only.
void AndroidBurstCoordinator::concealHotPixels(const std::vector<BurstFrame>& frames, std::uint32_t ref) {
    constexpr std::uint32_t kMaxHot = 65536u;
    ensureHostBuffer(hotList_, 16u + VkDeviceSize(kMaxHot) * 2u * sizeof(std::int32_t));
    std::memset(hotList_.mapped, 0, 16);
    struct DetectPc {
        float black[4];
        float white;
        std::int32_t w, h, maxCount;
        float alpha, beta, ratio, sigmas;
        std::int32_t leak;
        std::int32_t single;
    } dpc{};
    const auto& n0 = frames.front().parameters.normalization;
    for (int i = 0; i < 4; ++i) dpc.black[i] = n0.blackByPhase[std::size_t(i)];
    dpc.white = n0.whiteLevel;
    dpc.w = std::int32_t(width_);
    dpc.h = std::int32_t(height_);
    dpc.maxCount = std::int32_t(kMaxHot);
    dpc.alpha = merge_.noiseAlpha;
    dpc.beta = merge_.noiseBeta;
    if (merge_.sensorNoiseProfile) {
        const auto& n = *merge_.sensorNoiseProfile;
        dpc.alpha = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]);
        dpc.beta = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]);
    }
    dpc.ratio = 1.5f;
    dpc.sigmas = 10.0f;
    // Rawr 17U fork (Dec 7): against the second brightest same-colour neighbour, so pairs of defects are found too
    // (hot1: groups of neighbouring dots were left). debug.rawr.hot.leak 0 = the brightest, as before (A/B).
    dpc.leak = 1;
#if defined(__ANDROID__)
    {
        char value[PROP_VALUE_MAX] = {0};
        if (__system_property_get("debug.rawr.hot.leak", value) > 0) dpc.leak = std::atoi(value) != 0 ? 1 : 0;
    }
#endif
    struct ConcealPc {
        std::int32_t w, h, maxCount;
    } cpc{std::int32_t(width_), std::int32_t(height_), std::int32_t(kMaxHot)};
    const auto groups = [](std::uint32_t n, std::uint32_t g) { return (n + g - 1u) / g; };
    const auto computeBarrier = [&](VkAccessFlags dst, VkPipelineStageFlags dstStage) {
        VkMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask = dst;
        vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, dstStage, 0, 1, &b, 0, nullptr, 0,
                             nullptr);
    };
    executeChunk(9u, ref, 1u, [&] {
        // Rawr 17U fork (Dec 10): first and last frame, and with three frames or more also the middle one against each:
        // a site that stands out in any two of the three is hot, so defects that flicker are found too (hot10).
        // A site found by two pairs is listed twice; repairing it twice changes nothing.
        const auto detect = [&](const BurstFrame& a, const BurstFrame& b) {
            executor_.record(command_, ShaderId::RxHotDetect,
                             {{{0u, a.raw.view, VK_IMAGE_LAYOUT_GENERAL}, {1u, b.raw.view, VK_IMAGE_LAYOUT_GENERAL}},
                              {BufferBinding{2u, hotList_.buffer}}},
                             &dpc, sizeof(dpc), groups(width_, 16u), groups(height_, 16u));
        };
        detect(frames.front(), frames.back());
        if (frames.size() >= 3u) {
            const auto& middle = frames[frames.size() / 2u];
            detect(frames.front(), middle);
            detect(middle, frames.back());
        }
        // Rawr 17U fork (hot12): and the reference alone with the single-frame rule, for defects lit only in it (they
        // pass straight into the merged picture: HDR+ B left 44 visible dots at 1x, 1/4 s, ISO 800).
        dpc.single = 1;
        detect(frames[ref], frames[ref]);
        dpc.single = 0;
        computeBarrier(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        for (const auto& f : frames)
            executor_.record(command_, ShaderId::RxHotConceal,
                             {{{0u, f.raw.view, VK_IMAGE_LAYOUT_GENERAL}}, {BufferBinding{1u, hotList_.buffer}}},
                             &cpc, sizeof(cpc), kMaxHot / 64u, 1u);
        computeBarrier(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT);
    });
    const std::uint32_t listed = std::min(*static_cast<const std::uint32_t*>(hotList_.mapped), kMaxHot);
    // The sites, once each (two pairs can list the same one), for the single frames (HotPixelMemory, MergeProcessor).
    const auto* sites = reinterpret_cast<const std::int32_t*>(static_cast<const char*>(hotList_.mapped) + 16);
    std::vector<std::uint64_t> unique;
    unique.reserve(listed);
    for (std::uint32_t i = 0; i < listed; ++i)
        unique.push_back((std::uint64_t(std::uint32_t(sites[2u * i + 1u])) << 32) | std::uint32_t(sites[2u * i]));
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    lastHotPixels_ = std::uint32_t(unique.size());
    lastHotSites_.clear();
    lastHotSites_.reserve(unique.size() * 2u);
    for (const auto site : unique) {
        lastHotSites_.push_back(std::int32_t(site & 0xffffffffu));
        lastHotSites_.push_back(std::int32_t(site >> 32));
    }
}
BurstRunResult AndroidBurstCoordinator::runRexture(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                   const FrameConsumed& frameConsumed, const FrameLoad& frameLoad, bool livePreview) {
    // The journal loader replaces the entire RAW view, including its geometry, on the prefetch thread.
    for (const auto& frame : frames) {
        if (frame.raw.ref.width != width_ || frame.raw.ref.height != height_)
            throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    }
    if (frameLoad) frameLoad(ref);
    using Clock = std::chrono::steady_clock;
    const auto runBegin = Clock::now();
    BurstStageTimings timings{};
    timings.initializeMs = pendingInitializeMs_;
    const auto gpuOrWall = [](const ChunkTiming& t) { return t.second.empty() ? t.first : t.second.front(); };
    // The burst-fitted noise profile (when it fits) replaces the configured one for this run only.
    struct RestoreMerge {
        rawr::raw_merge_common::Config& target;
        rawr::raw_merge_common::Config saved;
        ~RestoreMerge() { target = saved; }
    } restoreMerge{merge_, merge_};
    // Rawr 17U fork: hot pixels of a long-exposure burst (NIGHT, long exposures), repaired before anything reads the
    // frames (concealHotPixels). Resident frames only (a journal-backed burst loads one frame at a time).
    lastHotPixels_ = 0;
    lastHotSites_.clear();
    if (hotPixelConceal_ && !frameLoad && frames.size() >= 2u) concealHotPixels(frames, ref);
    const bool noiseFitted = estimateNoiseFromBurst(frames, ref, frameLoad, timings);
    // Large frames: the next companion (journal read, staging copy, upload and its fence wait, ~100 ms at 50 MP) loads on a
    // worker while the GPU merges the current one, instead of between the chunks. One frame more is resident. The loader
    // is only ever called by one thread at a time: this one up to here (the base and the noise neighbour), then the worker,
    // which starts with the first companion while the base frame is prepared.
    const bool prefetchEnabled = frameLoad && rexturePrefetchEnabled(width_, height_);
    std::future<void> prefetch;
    std::uint32_t prefetchIndex = UINT32_MAX;
    if (prefetchEnabled) {
        const std::uint32_t first = ref == 0u ? 1u : 0u;
        if (first < frames.size()) {
            prefetchIndex = first;
            prefetch = std::async(std::launch::async, [&frameLoad, first] { frameLoad(first); });
        }
    }
    // Scalar noise model: the mean of the four CFA-site pairs (the alignment convention), else the configured pair.
    rawr::raw_merge_rexture_gpu::Config config{};
    config.cfa = static_cast<rawr::raw_merge_rexture_gpu::CfaPattern>(static_cast<std::uint32_t>(merge_.cfa));
    config.noiseAlpha = merge_.noiseAlpha;
    config.noiseBeta = merge_.noiseBeta;
    if (merge_.sensorNoiseProfile) {
        const auto& n = *merge_.sensorNoiseProfile;
        config.noiseAlpha = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]);
        config.noiseBeta = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]);
    }
    config.whiteBalance = frames[ref].parameters.whiteBalance;
    config.burstFrames = float(frames.size());
    config.detailRestore = rextureDetailRestore_;
    config.fullDetailStep = rextureFullDetailStep_;
    config.movingRestore = rextureMovingRestore_;
    config.shadowWeighting = rextureShadowWeighting_;
    RextureRecorder recorder(arena_, executor_, config);
    // Alignment from outside (setExternalFlow): a frame whose flow is supplied skips the GPU alignment levels; the flow is
    // uploaded into the finest-level flow image where level 3 would have written it. A pair uses one half of the buffer per slot.
    const bool externalFlow = static_cast<bool>(externalFlowFetch_) && !rextureObserver_;
    if (externalFlow && externalFlowBegin_) externalFlowBegin_(config.noiseAlpha, config.noiseBeta);
    const auto uploadFlow = [&](const float* flow, std::uint32_t slot) {
        const auto& image = arena_.image(slot == 1u ? std::string("rx_flow_l3_b") : std::string("rx_flow_l3"));
        const VkDeviceSize bytes = VkDeviceSize(image.extent.width) * image.extent.height * 2u * sizeof(float);
        ensureHostBuffer(externalFlow_, 2u * bytes);
        std::memcpy(static_cast<char*>(externalFlow_.mapped) + slot * bytes, flow, static_cast<std::size_t>(bytes));
        VkMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier,
                             0, nullptr, 0, nullptr);
        VkBufferImageCopy copy{};
        copy.bufferOffset = slot * bytes;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {image.extent.width, image.extent.height, 1};
        vkCmdCopyBufferToImage(command_, externalFlow_.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier,
                             0, nullptr, 0, nullptr);
    };
    // RAWR_REXTURE_PROFILE: GPU time per dispatch group (timestamps after each group), per-chunk wall time and the host time
    // between chunks, printed at the end. Never set in production.
    const bool profile = std::getenv("RAWR_REXTURE_PROFILE") != nullptr;
    std::map<std::string, double> profGpu;
    double wallInChunks = 0.0, gpuInChunks = 0.0, hostLoad = 0.0;
    std::uint32_t chunkCount = 0;
    const auto profiled = [&](std::uint32_t code, std::uint32_t frame, std::uint32_t marks, const std::function<void()>& rec) {
        ++chunkCount;
        if (!profile) return gpuOrWall(executeChunk(code, frame, 2u, [&] {
            recordTimestamp(0u);
            rec();
            recordTimestamp(1u);
        }));
        std::vector<const char*> names;
        std::uint32_t q = 0;
        recorder.setMark([&](const char* n) {
            names.push_back(n);
            recordTimestamp(++q);
        });
        const auto t = executeChunk(code, frame, marks + 1u, [&] {
            recordTimestamp(0u);
            rec();
        });
        recorder.setMark({});
        double gpu = 0.0;
        for (std::size_t k = 0; k < t.second.size() && k < names.size(); ++k) {
            profGpu[names[k]] += t.second[k];
            gpu += t.second[k];
        }
        wallInChunks += t.first;
        gpuInChunks += gpu;
        return gpu > 0.0 ? gpu : t.first;
    };
    const bool initializeLayouts = !layoutsInitialized_;
    const std::uint32_t fitMark = rextureDetailRestore_ ? 1u : 0u;  // the detail fit's own profiling marks
    timings.referencePrepareMs = profiled(1u, ref, 3u + fitMark, [&] {
        if (initializeLayouts) arena_.recordInitializeLayouts(command_);
        recorder.recordBurstClear(command_);
        recorder.recordPrepare(command_, true, frames[ref].raw.view, frames[ref].parameters);
    });
    if (initializeLayouts) layoutsInitialized_ = true;
    if (rextureObserver_) rextureObserver_("base_prepare", ref, arena_);
    timings.referenceStatsMs = profiled(2u, ref, rextureDebug_ ? 5u : 4u, [&] {
        recorder.recordBaseKernel(command_, rextureDebug_);
        recorder.recordBaseTiles(command_);
    });
    if (rextureObserver_) rextureObserver_("base_kernel", ref, arena_);
    // Fallback demosaic of the base: production runs it strip by strip inside the final pass; the verification build runs it
    // once on the whole frame here so that it can be dumped.
    if (rextureDebug_) {
        timings.referenceStatsMs += profiled(3u, ref, 6u, [&] {
            recorder.recordBaseDemosaic(command_, frames[ref].raw.view, frames[ref].parameters);
        });
        if (rextureObserver_) rextureObserver_("base_demosaic", ref, arena_);
    }
    bool samePairLevels = true;  // pair accumulation needs one black / white level set for the burst
    for (const auto& fr : frames)
        samePairLevels = samePairLevels && fr.parameters.normalization.whiteLevel == frames[ref].parameters.normalization.whiteLevel &&
                         fr.parameters.normalization.blackByPhase == frames[ref].parameters.normalization.blackByPhase;
    // AE may still be settling while the ZSL ring fills: every companion is scaled to the base's exposure, as in the HDR+ path.
    const auto gainOf = [&](std::uint32_t i) { return exposureGain(frames, ref, i); };
    const auto allowShadow = [&](std::uint32_t i) { return !rextureFirstLongFrame_ || i >= *rextureFirstLongFrame_; };
    // Production companions: queued one ahead (setPipelinedChunks) or one synchronous submission per chunk.
    const bool pipelined = pipelinedChunks_ && !profile;
    struct QueuedChunksGuard {   // an error leaves nothing in flight; completions (frame releases) are dropped
        AndroidBurstCoordinator& c;
        ~QueuedChunksGuard() { c.waitAllSubmissions(); }
    } queuedChunksGuard{*this};
    const auto companionChunk = [&](std::uint32_t code, std::uint32_t frame, std::uint32_t marks,
                                    const std::function<void()>& rec, std::function<void(double)> done) {
        if (!pipelined) {
            done(profiled(code, frame, marks, rec));
            return;
        }
        ++chunkCount;
        queueChunk(code, frame, [&] {
            recordTimestamp(0u);
            rec();
            recordTimestamp(1u);
        }, std::move(done));
    };
    int pending = -1;  // first frame of a pair waiting for its partner (production path)
    std::uint32_t companions = 0;
    for (std::uint32_t i = 0; i < frames.size(); ++i) {
        if (i == ref) continue;
        const auto loadBegin = Clock::now();
        if (prefetch.valid() && prefetchIndex == i) {
            prefetch.get();  // rethrows a load failure here, as the synchronous load would
            prefetchIndex = UINT32_MAX;
        } else if (frameLoad) {
            frameLoad(i);
        }
        hostLoad += std::chrono::duration<double, std::milli>(Clock::now() - loadBegin).count();
        if (prefetchEnabled) {
            std::uint32_t next = i + 1u;
            if (next == ref) ++next;
            if (next < frames.size()) {
                prefetchIndex = next;
                prefetch = std::async(std::launch::async, [&frameLoad, next] { frameLoad(next); });
            }
        }
        const float* suppliedFlow = nullptr;
        if (externalFlow) {
            const auto& grid = arena_.image("rx_flow_l3").extent;
            suppliedFlow = externalFlowFetch_(i, grid.width, grid.height);
        }
        if (rextureObserver_) {
            // Verification build: one submission per stage group so every stage can be dumped.
            timings.companionPrepareMs += profiled(11u, i, 3u, [&] {
                recorder.recordPrepare(command_, false, frames[i].raw.view, frames[i].parameters, gainOf(i));
            });
            rextureObserver_("companion_prepare", i, arena_);
            for (std::uint32_t level = 0; level < 4u; ++level)
                timings.alignmentMs += profiled(11u, i, RextureRecorder::alignmentMarks(level), [&] {
                    recorder.recordAlignmentLevel(command_, level, rextureDebug_);
                });
            rextureObserver_("companion_align", i, arena_);
            timings.robustnessMs += profiled(13u, i, 1u + fitMark, [&] {
                recorder.recordRobustness(command_, rextureDebug_, 0, gainOf(i), allowShadow(i));
                recorder.recordFitMotion(command_, frames[i].raw.view, frames[i].parameters, gainOf(i));
            });
            rextureObserver_("companion_robust", i, arena_);
            timings.accumulationMs += profiled(14u, i, 1u, [&] {
                recorder.recordAccumulate(command_, frames[i].raw.view, frames[i].parameters, rextureDebug_, gainOf(i), allowShadow(i));
            });
        } else if (!samePairLevels) {
            const double prepareChunkMs = profiled(11u, i, suppliedFlow ? 3u : 3u + recorder.levelMarks(0) + recorder.levelMarks(1) + recorder.levelMarks(2), [&] {
                recorder.recordPrepare(command_, false, frames[i].raw.view, frames[i].parameters, gainOf(i));
                if (suppliedFlow) return;
                for (std::uint32_t level = 0; level < 3u; ++level) recorder.recordAlignmentLevel(command_, level, false);
            });
            const double alignChunkMs = profiled(11u, i, (suppliedFlow ? 0u : 3u) + 1u + fitMark, [&] {
                if (suppliedFlow) uploadFlow(suppliedFlow, 0u);
                else recorder.recordAlignmentLevel(command_, 3u, false);
                recorder.recordRobustness(command_, false, 0, gainOf(i), allowShadow(i));
                recorder.recordFitMotion(command_, frames[i].raw.view, frames[i].parameters, gainOf(i));
            });
            timings.companionPrepareMs += prepareChunkMs;
            timings.alignmentMs += alignChunkMs;
            if (!suppliedFlow) {
                timings.gpuAlignedMs += prepareChunkMs + alignChunkMs;
                ++timings.gpuAlignedCompanions;
            }
            timings.accumulationMs += profiled(14u, i, 1u, [&] {
                recorder.recordAccumulate(command_, frames[i].raw.view, frames[i].parameters, false, gainOf(i), allowShadow(i));
            });
        } else {
            // Three submissions per companion (a submission costs ~1.4 ms of GPU idle on Adreno, and the preview needs a gap
            // at least every ~25 ms): prepare + coarse alignment (~15 ms), finest level + robustness (~20 ms), accumulate
            // (~24 ms, one dispatch).
            // Companions are accumulated in pairs: the per-pixel state is read and written once per two frames. The first
            // of a pair waits (its raw stays pinned) while the second is prepared and aligned.
            const std::uint32_t slot = pending < 0 ? 0u : 1u;  // pairing is only used when every frame shares the levels
            const std::uint32_t kMarks1 = 3u + recorder.levelMarks(0) + recorder.levelMarks(1) + recorder.levelMarks(2);
            const bool gpuAligned = suppliedFlow == nullptr;
            companionChunk(11u, i, suppliedFlow ? 3u : kMarks1, [&] {
                recorder.recordPrepare(command_, false, frames[i].raw.view, frames[i].parameters, gainOf(i));
                if (suppliedFlow) return;
                for (std::uint32_t level = 0; level < 3u; ++level) recorder.recordAlignmentLevel(command_, level, false);
            }, [&timings, gpuAligned](double ms) {
                timings.companionPrepareMs += ms;
                if (gpuAligned) timings.gpuAlignedMs += ms;
            });
            companionChunk(11u, i, (suppliedFlow ? 0u : 3u) + 1u + fitMark, [&] {
                if (suppliedFlow) uploadFlow(suppliedFlow, slot);
                else recorder.recordAlignmentLevel(command_, 3u, false, slot);
                recorder.recordRobustness(command_, false, slot, gainOf(i), allowShadow(i));
                recorder.recordFitMotion(command_, frames[i].raw.view, frames[i].parameters, gainOf(i), slot);
            }, [&timings, gpuAligned](double ms) {
                timings.alignmentMs += ms;
                if (gpuAligned) timings.gpuAlignedMs += ms;
            });
            if (gpuAligned) ++timings.gpuAlignedCompanions;
            if (pending < 0) {
                pending = static_cast<int>(i);
                continue;
            }
            const auto first = static_cast<std::uint32_t>(pending);
            // Both frames are released only once the pass that reads them has finished on the GPU.
            companionChunk(14u, i, 1u, [&] {
                const int shadowMask = (allowShadow(first) ? 1 : 0) | (allowShadow(i) ? 2 : 0);
                recorder.recordAccumulatePair(command_, frames[first].raw.view, frames[i].raw.view, frames[i].parameters,
                                              gainOf(first), gainOf(i), shadowMask);
            }, [&timings, &frameConsumed, first, i](double ms) {
                timings.accumulationMs += ms;
                if (frameConsumed) {
                    frameConsumed(first);
                    frameConsumed(i);
                }
            });
            companions += 2u;
            pending = -1;
            continue;
        }
        ++companions;
        if (frameConsumed) frameConsumed(i);
    }
    if (pending >= 0) {  // odd companion count: the last frame alone
        const auto i = static_cast<std::uint32_t>(pending);
        timings.accumulationMs += profiled(14u, i, 1u, [&] {
            recorder.recordAccumulate(command_, frames[i].raw.view, frames[i].parameters, false, gainOf(i), allowShadow(i));
        });
        ++companions;
        if (frameConsumed) frameConsumed(i);
    }
    if (rextureObserver_) rextureObserver_("companions_done", ref, arena_);
    const auto& base = frames[ref];
    if (!livePreview || rextureDebug_) {
        const auto marks = RextureRecorder::finalizeMarks(height_, rextureDebug_, config.detailRestore, config.movingRestore);
        timings.finalizeMs = profiled(20u, ref, marks, [&] {
            recorder.recordFinalize(command_, base.raw.view, base.parameters, rextureDebug_);
        });
    } else {
        // A single full-image finalization can hold the GPU for several preview frames.
        // Fence each dependent group so pending preview work can run between them.
        timings.finalizeMs = profiled(20u, ref, RextureRecorder::finalImageMarks(height_, false), [&] {
            recorder.recordFinalImage(command_, base.raw.view, base.parameters, false);
        });
        timings.finalizeMs += profiled(20u, ref, 1u, [&] { recorder.recordGrainPass(command_); });
        const std::uint32_t restoreMarks = (config.detailRestore ? 2u : 0u) + (config.movingRestore ? 1u : 0u);
        if (restoreMarks > 0u) {
            timings.finalizeMs += profiled(20u, ref, restoreMarks, [&] {
                recorder.recordRestoration(command_, base.raw.view, base.parameters);
            });
        }
    }
    if (profile) {
        std::fprintf(stderr, "rexture_profile companions=%u chunks=%u gpu_ms=%.2f chunk_wall_ms=%.2f frame_load_ms=%.2f stages:",
                     companions, chunkCount, gpuInChunks, wallInChunks, hostLoad);
        for (const auto& kv : profGpu) std::fprintf(stderr, " %s=%.2f", kv.first.c_str(), kv.second);
        std::fprintf(stderr, "\n");
    }
    if (rextureObserver_) rextureObserver_("final", ref, arena_);
    timings.totalMs = std::chrono::duration<double, std::milli>(Clock::now() - runBegin).count();
    timings.chunkCount = chunkStats_.chunkCount;
    timings.chunkWallMs = chunkStats_.chunkWallMs;
    timings.chunkRecordMs = chunkStats_.chunkRecordMs;
    timings.chunkSubmitMs = chunkStats_.chunkSubmitMs;
    timings.frameLoadWaitMs += hostLoad;
    timings.chunkWaitMs = chunkStats_.chunkWaitMs;
    timings.chunkGpuMs = chunkStats_.chunkGpuMs;
    const auto& out = arena_.image("linear_output");
    BurstRunResult result{ref,
                          std::uint32_t(frames.size()),
                          out.image,
                          out.view,
                          out.format,
                          out.extent,
                          arena_.physicalImageBytes(),
                          arena_.physicalBufferBytes(),
                          1u + companions,
                          resourcesReused_,
                          pipelineCacheReused_,
                          timings};
    result.noiseEstimated = noiseFitted;
    if (noiseFitted) result.estimatedNoise = *merge_.sensorNoiseProfile;
    return result;
}
BurstRunResult AndroidBurstCoordinator::runHdrPlusFrequency(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                            const FrameConsumed& frameConsumed,
                                                            const FrameLoad& frameLoad) {
    // Four passes revisit every companion: all frames stay resident.
    const auto loadsBegin = std::chrono::steady_clock::now();
    if (frameLoad)
        for (std::uint32_t i = 0; i < frames.size(); ++i) frameLoad(i);
    const double loadsMs =
        frameLoad ? std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - loadsBegin).count() : 0.0;
    // Rawr 17U fork (Dec 10): hot pixels repaired as for Rexture, now that every frame is resident.
    lastHotPixels_ = 0;
    lastHotSites_.clear();
    if (hotPixelConceal_ && frames.size() >= 2u) concealHotPixels(frames, ref);
    // Four half-tile-shifted passes. Companions are aligned in pass 0 only
    // (align-once, default) or re-aligned on each pass's padding (upstream).
    // Chunk codes: 1=pass reference, 11=companion prepare/alignment,
    // 14=frequency merge, 15=pass finish, 20=finalize. Ring frames are
    // consumed only after the last pass.
    using Clock = std::chrono::steady_clock;
    const auto runBegin = Clock::now();
    BurstStageTimings timings{};
    timings.frameLoadWaitMs = loadsMs;  // before the run's clock: all frames load first
    timings.initializeMs = pendingInitializeMs_;
    const auto gpuOrWall = [](const ChunkTiming& t) { return t.second.empty() ? t.first : t.second.front(); };
    const auto geometry = rawr::raw_merge_hdrplus_gpu::makeFrequencyGeometry(width_, height_, hdrplus_);
    HdrPlusFrequencyRecorder recorder(arena_, executor_, hdrplus_, geometry);
    // Noise model for the displacement statistic: the burst-fitted profile when it fits (as the Rexture merge does),
    // else the configured one; converted from normalized units to the merge's raw units. The fit also goes to the result,
    // for the JPEG chroma denoise.
    bool noiseFitted = false;
    rawr::raw_merge_common::CfaNoiseProfile fittedNoise{};
    {
        struct RestoreMerge {
            rawr::raw_merge_common::Config& target;
            rawr::raw_merge_common::Config saved;
            ~RestoreMerge() { target = saved; }
        } restoreMerge{merge_, merge_};
        noiseFitted = estimateNoiseFromBurst(frames, ref, frameLoad, timings);
        if (noiseFitted && merge_.sensorNoiseProfile) fittedNoise = *merge_.sensorNoiseProfile;
        float alpha = merge_.noiseAlpha, beta = merge_.noiseBeta;
        if (merge_.sensorNoiseProfile) {
            const auto& n = *merge_.sensorNoiseProfile;
            alpha = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]);
            beta = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]);
        }
        const auto& norm = frames[ref].parameters.normalization;
        const float black = .25f * (norm.blackByPhase[0] + norm.blackByPhase[1] + norm.blackByPhase[2] + norm.blackByPhase[3]);
        const float range = std::max(1.0f, norm.whiteLevel - black);
        recorder.setNoise(alpha * range, beta * range * range);
    }
    {
        std::vector<float> gains(frames.size(), 1.0f);
        for (std::uint32_t i = 0; i < frames.size(); ++i) gains[i] = exposureGain(frames, ref, i);
        recorder.setExposureNormalization(std::move(gains));
    }
    const std::size_t pairs = std::min<std::size_t>(merge_.hotPixels.size() / 2u, 1u << 20);
    if (pairs > 0u) {
        ensureHostBuffer(hotPixels_, VkDeviceSize(pairs) * 2u * sizeof(std::int32_t));
        std::memcpy(hotPixels_.mapped, merge_.hotPixels.data(), pairs * 2u * sizeof(std::int32_t));
        recorder.alignment().setHotPixels(hotPixels_.buffer, std::uint32_t(pairs));
    }
    const auto frameCount = std::uint32_t(frames.size());
    for (std::uint32_t i = 0; i < frameCount; ++i)
        if (frames[i].raw.ref.width != width_ || frames[i].raw.ref.height != height_)
            throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < frameCount; ++i)
        if (i != ref) order.push_back(i);
    std::uint32_t companions = 0;
    float effectiveFrames = 0.0f;
    for (std::uint32_t pass = 0; pass < 4u; ++pass) {
        recorder.beginPass(pass);
        const bool initializeLayouts = !layoutsInitialized_;
        timings.referencePrepareMs += gpuOrWall(executeChunk(1u, ref, 2u, [&] {
            recordTimestamp(0u);
            if (initializeLayouts) arena_.recordInitializeLayouts(command_);
            recorder.recordReference(command_, frames[ref].raw.view, frames[ref].parameters.normalization);
            recordTimestamp(1u);
        }));
        if (initializeLayouts) layoutsInitialized_ = true;
        for (const std::uint32_t i : order) {
            // Aligning passes: prepare + coarse levels, then the finest level
            // (+ shift store) as its own submission. One submission held the
            // GPU ~70 ms per companion on Adreno and dropped preview frames.
            // Other passes: only the padded frame.
            const bool aligns = recorder.alignsThisPass();
            double alignMs = 0.0;
            if (aligns) {
                alignMs += gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    recorder.recordCompanionAlignCoarse(command_, frames[i].raw.view,
                                                        frames[i].parameters.normalization, i);
                    recordTimestamp(1u);
                }));
                alignMs += gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    recorder.recordCompanionAlignFinest(command_, i);
                    recordTimestamp(1u);
                }));
            } else {
                alignMs = gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    recorder.recordCompanionAlign(command_, frames[i].raw.view, frames[i].parameters.normalization, i);
                    recordTimestamp(1u);
                }));
            }
            (aligns ? timings.alignmentMs : timings.companionPrepareMs) += alignMs;
            const bool profile = std::getenv("RAWR_HDRP_PROFILE") != nullptr;
            // Query order: 0 start, 1 warp, [2 mismatch when profiling], then fft, norm, merge.
            const auto mergeTiming = executeChunk(14u, i, profile ? 6u : 5u, [&] {
                recordTimestamp(0u);
                recorder.recordCompanionMerge(command_, frameCount, i, [&](std::uint32_t k) {
                    if (k == 5u) {
                        if (profile) recordTimestamp(2u);  // mismatch boundary, profiling only
                    } else {
                        recordTimestamp(profile && k >= 2u ? k + 1u : k);
                    }
                });
                recordTimestamp(profile ? 5u : 4u);
            });
            double mergeMs = mergeTiming.first;
            if (!mergeTiming.second.empty()) {
                mergeMs = 0.0;
                for (const double ms : mergeTiming.second) mergeMs += ms;
            }
            timings.accumulationMs += mergeMs;
            if (profile && mergeTiming.second.size() == 5u)
                std::fprintf(stderr, "hdrq_profile pass=%u frame=%u warp=%.3f mismatch=%.3f fft=%.3f norm=%.3f merge=%.3f\n",
                             pass, i, mergeTiming.second[0], mergeTiming.second[1], mergeTiming.second[2],
                             mergeTiming.second[3], mergeTiming.second[4]);
            if (pass == 3u) {
                ++companions;
                if (frameConsumed) frameConsumed(i);
            }
        }
        if (pass == 3u) {
            const auto tiles = recorder.tileCount();
            const VkDeviceSize bytes = VkDeviceSize(tiles.first) * tiles.second * sizeof(float);
            ensureHostBuffer(effectiveFrames_, bytes);
            executeChunk(32u, ref, 2u, [&] {
                recordTimestamp(0u);
                recorder.recordEffectiveFramesCopy(command_, effectiveFrames_.buffer);
                recordTimestamp(1u);
            });
            check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "multiframe effective frames fence");
            submissionInFlight_ = false;
            const auto* acc = static_cast<const float*>(effectiveFrames_.mapped);
            double inverse = 0.0;
            const std::size_t count = std::size_t(tiles.first) * tiles.second;
            for (std::size_t t = 0; t < count; ++t) inverse += 1.0 / (1.0 + double(std::max(acc[t], 0.0f)));
            effectiveFrames = count ? float(double(count) / inverse) : 0.0f;
        }
        timings.finalizeMs += gpuOrWall(executeChunk(15u, ref, 2u, [&] {
            recordTimestamp(0u);
            recorder.recordPassFinish(command_, frameCount);
            recordTimestamp(1u);
        }));
    }
    timings.finalizeMs += gpuOrWall(executeChunk(20u, ref, 2u, [&] {
        recordTimestamp(0u);
        recorder.recordFinalize(command_);
        recordTimestamp(1u);
    }));
    timings.totalMs = std::chrono::duration<double, std::milli>(Clock::now() - runBegin).count();
    timings.chunkCount = chunkStats_.chunkCount;
    timings.chunkWallMs = chunkStats_.chunkWallMs;
    timings.chunkRecordMs = chunkStats_.chunkRecordMs;
    timings.chunkSubmitMs = chunkStats_.chunkSubmitMs;
    timings.chunkWaitMs = chunkStats_.chunkWaitMs;
    timings.chunkGpuMs = chunkStats_.chunkGpuMs;
    const auto& out = arena_.image("hdrp_output");
    const auto& cfa = arena_.image("hdrp_cfa");
    BurstRunResult result{ref,
                          frameCount,
                          out.image,
                          out.view,
                          out.format,
                          out.extent,
                          arena_.physicalImageBytes(),
                          arena_.physicalBufferBytes(),
                          4u * (2u + companions * 2u) + 1u,
                          resourcesReused_,
                          pipelineCacheReused_,
                          timings};
    result.cfaImage = cfa.image;
    result.cfaView = cfa.view;
    result.noiseEstimated = noiseFitted;
    if (noiseFitted) result.estimatedNoise = fittedNoise;
    result.effectiveFrames = effectiveFrames;
    return result;
}
void AndroidBurstCoordinator::releaseScratch() noexcept {
    waitAllSubmissions();
    destroyHostBuffers();
    arena_.reset();
    arenaReady_ = false;
    layoutsInitialized_ = false;
    resourcesReused_ = false;
    pendingInitializeMs_ = 0.0;
}
void AndroidBurstCoordinator::reset() noexcept {
    std::lock_guard<std::mutex> lock(initMutex_);
    resetLocked();
}
void AndroidBurstCoordinator::resetLocked() noexcept {
    waitAllSubmissions();
    resetInfraLocked();
    arena_.reset();
    queueFamily_ = width_ = height_ = 0;
    arenaReady_ = false;
    layoutsInitialized_ = false;
    submissionInFlight_ = false;
    resourcesReused_ = false;
    pipelineCacheReused_ = false;
    pendingInitializeMs_ = 0.0;
    submit_ = {};
    stageSink_ = {};
}
}  // namespace rawr::raw_gpu_pipeline
