#include "capture/multiframe/CpuFlowAligner.h"
#include "capture/multiframe/MultiframeReadbackPolicy.h"
#include "diagnostics/timing/CaptureStageTimer.h"
#include <android/log.h>
#include <fcntl.h>
#include <unistd.h>
#include <rawr/raw_multiframe_output/MultiframeOutputAdapter.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "capture/multiframe/RawBurstUpload.h"
#include "capture/persistence/AcquiredRawJournal.h"
#include "capture/persistence/CaptureJob.h"
#include "capture/persistence/ProcessingRecipe.h"
#include "vulkan/VulkanContext.h"

namespace rawrcam::capture::persistence {

namespace {
void check(VkResult r) {
    if (r != VK_SUCCESS) throw std::runtime_error("capture_job_vulkan_" + std::to_string(r));
}
}  // namespace
CaptureJob makeBurstJob(multiframe::MultiframeWorkItem& work) {
    // Sharpest-reference selection already ran on the GPU in the spool thread
    // before this call (MfsrCaptureService::spoolLoop), so the persisted
    // reference is final here. Each frame is synchronously read back before
    // its bytes are written; this is not one batched GPU transfer.
    auto& burst = *work.capture;
    CaptureJob job;
    job.multiframe = true;
    job.frame.width = burst.frames.front().raw.ref.width;
    job.frame.height = burst.frames.front().raw.ref.height;
    job.frame.packedRowStrideBytes = job.frame.width * 2;
    job.frame.metadata = burst.referenceMetadata;
    job.frame.colorState = burst.referenceColor;
    job.frame.requestId = work.requestId;
    work.baseDng.resolvedRecipe = resolvedRecipe(work.frozenTonemap, work.frozenTonemap.aePostGain,
                                                work.filmEnabled, work.filmLook);
    work.mergedDng.resolvedRecipe = work.baseDng.resolvedRecipe;
    job.dng = work.baseDng;
    job.mergedDng = work.mergedDng;
    job.jpeg = work.mergedJpeg;
    job.jpegRequested = work.jpegRequested;
    job.tone = work.frozenTonemap;
    job.filmEnabled = work.filmEnabled;
    job.film = work.filmLook;
    job.tuning = work.tuning;
    job.baseFrameMode = work.baseFrameMode;
    // Never persist a score vector that disagrees with the burst; a size
    // mismatch means a bug upstream, and readers treat empty as "unmeasured".
    job.sharpnessScores =
        (work.sharpnessScores.size() == burst.frames.size()) ? work.sharpnessScores : std::vector<float>{};
    job.sharpnessMs = work.sharpnessMs;
    job.referenceIndex = burst.referenceIndex;
    job.metadata = burst.metadata;
    for (auto& f : burst.frames) job.parameters.push_back(f.parameters);
    return job;
}
multiframe::JournalTimings saveBurstFrames(const std::string& path, CaptureJob& job, multiframe::FrozenBurst& burst,
                                           std::uint64_t requestId, const vulkan::VulkanContext& vk, std::mutex& mutex,
                                           multiframe::CpuFlowAligner* cpuFlow) {
    const auto started = std::chrono::steady_clock::now();
    double readbackMs = 0.0;
    if (burst.acquiredJournal) {
        burst.acquiredJournal->commit(path, job);
        const double totalMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        __android_log_print(
            ANDROID_LOG_INFO, "RawrCamNative",
            "BURST_SAVE requestId=%llu frames=%zu source=acquisition_journal payloadRewrittenBytes=0 totalMs=%.1f",
            static_cast<unsigned long long>(requestId), burst.frames.size(), totalMs);
        return {true, totalMs, 0.0, false, false};
    }
    // CPU-held frames are journaled straight from their source (no GPU readback).
    if (burst.cpuFrame) {
        double readMs = 0.0;
        save(path, job, std::function<void(size_t, std::vector<uint8_t>&)>([&](size_t i, std::vector<uint8_t>& pixels) {
            const auto begin = std::chrono::steady_clock::now();
            burst.cpuFrame(i, pixels);
            readMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        }));
        const double totalMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
            "BURST_SAVE requestId=%llu frames=%zu source=cpu totalMs=%.1f readMs=%.1f",
            static_cast<unsigned long long>(requestId), burst.frames.size(), totalMs, readMs);
        return {true, totalMs, readMs, false, false};
    }
    rawr::raw_multiframe_output::MultiframeOutputAdapter adapter;
    adapter.setPreferCachedReadback(multiframe::multiframeCopyFixes());
    adapter.initialize(
        vk.physicalDevice(), vk.device(), vk.queueFamily(),
        [&](const VkSubmitInfo& info, VkFence fence) {
            std::lock_guard<std::mutex> lock(mutex);
            check(vkQueueSubmit(vk.queue(), 1, &info, fence));
        },
        job.frame.width, job.frame.height);
    // CPU alignment (trial): the reference first, out of journal order, so that companions can be aligned as they come.
    if (cpuFlow) {
        std::vector<uint8_t> reference;
        adapter.readBaseInto(burst.frames[burst.referenceIndex].raw.image, reference);
        cpuFlow->offerReference(reference);
    }
    // Frame i+1 is read back while frame i is written: the journal has to be durable before the merge's outputs.
    // The writer stores each frame straight from the adapter's mapped readback (two slots); the CPU-alignment trial
    // needs its own copy, so it keeps the vector path (as does debug.rawr.mf_copy_fixes=0, for A/B).
    if (!cpuFlow && multiframe::multiframeCopyFixes()) {
        saveOverlappedSlots(path, job, [&](size_t i, unsigned slot) {
            const auto begin = std::chrono::steady_clock::now();
            const uint8_t* pixels = adapter.readBaseToSlot(burst.frames[i].raw.image, slot);
            readbackMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            return pixels;
        });
    } else {
        saveOverlapped(path, job, [&](size_t i, std::vector<uint8_t>& pixels) {
            const auto begin = std::chrono::steady_clock::now();
            adapter.readBaseInto(burst.frames[i].raw.image, pixels);
            readbackMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
            if (cpuFlow) cpuFlow->offer(i, pixels);
        });
    }
    const double totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
        "BURST_SAVE requestId=%llu frames=%zu bytes=%llu totalMs=%.1f readbackMs=%.1f storageAndSetupMs=%.1f "
        "cachedReadback=%d",
        static_cast<unsigned long long>(requestId), burst.frames.size(),
        static_cast<unsigned long long>(uint64_t(job.frame.width) * job.frame.height * 2 * burst.frames.size()),
        totalMs, readbackMs, totalMs - readbackMs, adapter.readbackCached() ? 1 : 0);
    return {true, totalMs, readbackMs, true, adapter.readbackCached()};
}
void saveBurst(const std::string& path, multiframe::MultiframeWorkItem& work, const vulkan::VulkanContext& vk,
               std::mutex& mutex) {
    auto job = makeBurstJob(work);
    saveBurstFrames(path, job, *work.capture, work.requestId, vk, mutex);
}
namespace {
// Frames read from the journal on demand (lazy loadBurst).
// Frames handed to the kernel's read-ahead past the one just loaded (~100 MB each at 50 MP, page cache only).
constexpr size_t kJournalReadAheadFrames = 3;
struct JournalFrames {
    std::ifstream file;
    uint64_t offset = 0;
    size_t bytes = 0;
    uint32_t windowY0 = 0, windowRows = 0;  // 0 rows: whole frames
    std::vector<uint8_t> buffer;
    // One byte per frame (not vector<bool>): the prefetch thread loads one frame while the merge releases another.
    std::vector<uint8_t> loaded;
    double readMs = 0.0;  // file reads into `buffer` (the copy-saving path reads inside the upload's fill instead)
    unsigned loads = 0;
    bool direct = false;  // last load read the file straight into the upload's staging memory
    unsigned advised = 0;  // frames handed to the kernel's read-ahead
    int adviceFd = -1;    // read-ahead hints only (the frames are read through `file`)
    JournalFrames() = default;
    JournalFrames(const JournalFrames&) = delete;
    JournalFrames& operator=(const JournalFrames&) = delete;
    ~JournalFrames() {
        if (adviceFd >= 0) ::close(adviceFd);
    }
    // Starts the storage reads of the next `count` frames not yet loaded after `from` (the merge loads in index
    // order), so they land in the page cache while the GPU merges.
    void readAhead(size_t from, size_t count, size_t frameCount) {
        if (adviceFd < 0 || !multiframe::multiframeJournalReadahead()) return;
        for (size_t i = from, hinted = 0; i < frameCount && hinted < count; ++i) {
            if (loaded[i]) continue;
            // Strip merges read only their window's rows of each frame.
            const uint64_t start = offset + i * bytes + uint64_t(windowY0) * rowBytes;
            const uint64_t length = windowRows ? uint64_t(windowRows) * rowBytes : bytes;
            (void)::posix_fadvise(adviceFd, off_t(start), off_t(length), POSIX_FADV_WILLNEED);
            ++hinted;
            ++advised;
        }
    }
    uint64_t rowBytes = 0;  // one row of a frame
};
}  // namespace
std::unique_ptr<multiframe::MultiframeWorkItem> loadBurst(const std::string& path, const vulkan::VulkanContext& vk,
                                                          std::mutex& mutex, bool lazy) {
    const auto started = std::chrono::steady_clock::now();
    double uploadMs = 0.0;
    auto work = std::make_unique<multiframe::MultiframeWorkItem>();
    work->capture = std::make_unique<multiframe::PendingMultiframeCapture>();
    auto uploaded = std::make_shared<multiframe::RawBurstUpload>();
    CaptureJob job;
    if (lazy) {
        auto source = std::make_shared<JournalFrames>();
        job = loadHeader(path, source->offset);
        if (!job.multiframe) throw std::runtime_error("capture_job_not_burst");
        const uint32_t width = job.frame.width, height = job.frame.height;
        source->bytes = size_t(width) * height * sizeof(uint16_t);
        source->file.open(path, std::ios::binary);
        if (!source->file) throw std::runtime_error("capture_job_open_failed");
        source->loaded.assign(job.metadata.size(), uint8_t{0});
        source->rowBytes = uint64_t(width) * sizeof(uint16_t);
        source->adviceFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);  // -1: no hints, loads still work
        uploaded->initialize(vk, source->bytes);
        auto* burst = work->capture.get();
        for (size_t i = 0; i < job.metadata.size(); ++i) {
            rawr::raw_gpu_pipeline::BurstFrame frame;
            frame.raw.ref = {i + 1, job.metadata[i].timestampNs, width, height};
            frame.parameters = job.parameters[i];
            burst->frames.push_back(frame);
            burst->refs.push_back(frame.raw.ref);
        }
        const auto* vulkan = &vk;
        auto* queueMutex = &mutex;
        burst->loadFrame = [source, uploaded, burst, vulkan, queueMutex, width, height, requestId = job.frame.requestId](std::size_t i) {
            if (i >= source->loaded.size() || source->loaded[i]) return;
            diagnostics::CaptureStageTimer frameTiming("burst_lazy_frame", requestId, i + 1);
            const uint32_t rows = source->windowRows ? source->windowRows : height;
            CAPTURE_TIMING_LOG("BURST_LAZY_FRAME requestId=%llu frame=%zu y0=%u rows=%u",
                static_cast<unsigned long long>(requestId), i + 1, source->windowY0, rows);
            const size_t rowBytes = size_t(width) * sizeof(uint16_t), bytes = rowBytes * rows;
            const auto position = std::streamoff(source->offset + i * source->bytes + source->windowY0 * rowBytes);
            auto& frame = burst->frames[i];
            ++source->loads;
            source->direct = multiframe::multiframeCopyFixes();
            if (source->direct) {
                // The file goes straight into the upload's staging memory: no intermediate copy of the frame.
                diagnostics::CaptureStageTimer uploadTiming("burst_frame_read_and_upload", requestId, i + 1);
                frame.raw = uploaded->addFilled(*vulkan, *queueMutex, width, rows, frame.raw.ref.timestampNs,
                                                [&](uint8_t* staging) {
                                                    source->file.seekg(position);
                                                    source->file.read(reinterpret_cast<char*>(staging),
                                                                      std::streamsize(bytes));
                                                    if (!source->file)
                                                        throw std::runtime_error("capture_job_frame_read_failed");
                                                });
            } else {
                diagnostics::CaptureStageTimer readTiming("burst_frame_storage_read", requestId, i + 1);
                const auto readBegin = std::chrono::steady_clock::now();
                source->buffer.resize(bytes);
                source->file.seekg(position);
                source->file.read(reinterpret_cast<char*>(source->buffer.data()), std::streamsize(bytes));
                if (!source->file) throw std::runtime_error("capture_job_frame_read_failed");
                source->readMs +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readBegin).count();
                readTiming.finish();
                diagnostics::CaptureStageTimer uploadTiming("burst_frame_gpu_upload", requestId, i + 1);
                frame.raw = uploaded->add(*vulkan, *queueMutex, width, rows, frame.raw.ref.timestampNs,
                                          source->buffer.data(), bytes);
            }
            source->loaded[i] = 1;
            source->readAhead(i + 1, kJournalReadAheadFrames, source->loaded.size());
        };
        burst->releaseFrame = [source, uploaded, burst](std::size_t i) {
            if (i >= source->loaded.size() || !source->loaded[i]) return;
            auto& raw = burst->frames[i].raw;
            uploaded->release(raw);
            raw.image = VK_NULL_HANDLE;
            raw.view = VK_NULL_HANDLE;
            source->loaded[i] = 0;
        };
        burst->setRowWindow = [source, burst, height](uint32_t y0, uint32_t rows) {
            if (rows && (y0 + rows > height || (y0 & 1u))) throw std::runtime_error("capture_job_row_window_invalid");
            for (size_t i = 0; i < source->loaded.size(); ++i) burst->releaseFrame(i);
            source->windowY0 = rows ? y0 : 0;
            source->windowRows = rows;
            // The merge checks each frame's size before it loads it.
            for (auto& frame : burst->frames) frame.raw.ref.height = rows ? rows : height;
            source->buffer = {};  // whole-frame capacity no longer needed
        };
        burst->readFrameHost = [source](std::size_t i, std::vector<uint8_t>& out) {
            if (i >= source->loaded.size()) throw std::runtime_error("capture_job_frame_index_invalid");
            out.resize(source->bytes);
            source->file.seekg(std::streamoff(source->offset + i * source->bytes));
            source->file.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size()));
            if (!source->file) throw std::runtime_error("capture_job_frame_read_failed");
        };
        burst->readJournalFrame = journalFrameReader(path);
        burst->loadSummary = [source, uploaded]() -> std::string {
            if (source->loads == 0) return {};
            double fillMs = 0.0, gpuMs = 0.0;
            {
                std::lock_guard<std::mutex> lock(uploaded->imagesMutex);
                fillMs = uploaded->fillMs;
                gpuMs = uploaded->gpuMs;
            }
            char line[320];
            if (source->direct)
                std::snprintf(line, sizeof line,
                              "- Frame loads from the journal: %u, %.1f ms (file read into the upload buffer %.1f, "
                              "GPU copy incl. queue wait %.1f; read-ahead %s; not in the total)\n",
                              source->loads, fillMs + gpuMs, fillMs, gpuMs, source->advised ? "on" : "off");
            else
                std::snprintf(line, sizeof line,
                              "- Frame loads from the journal: %u, %.1f ms (file read %.1f, copy to the upload buffer "
                              "%.1f, GPU copy incl. queue wait %.1f; read-ahead %s; not in the total)\n",
                              source->loads, source->readMs + fillMs + gpuMs, source->readMs, fillMs, gpuMs,
                              source->advised ? "on" : "off");
            return line;
        };
        // The reference stays resident: the base DNG and the clip map read it. Frames too big for one merge
        // (200 MP, merged in strips; Rawr 17U fork) skip it: every strip reloads its rows and the base DNG reads the
        // journal.
        constexpr uint64_t kWholeMergePixels = 56'000'000;  // MfsrCaptureJob kStripMergePixels
        if (uint64_t(width) * height <= kWholeMergePixels) {
            const auto begin = std::chrono::steady_clock::now();
            burst->loadFrame(job.referenceIndex);
            source->readAhead(0, kJournalReadAheadFrames, source->loaded.size());  // the first companions
            uploadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        }
    } else job = load(path, [&](CaptureJob& j, size_t i, const std::vector<uint8_t>& raw) {
        if (!j.multiframe) throw std::runtime_error("capture_job_not_burst");
        const auto begin = std::chrono::steady_clock::now();
        if (i == 0) uploaded->initialize(vk, raw.size());
        rawr::raw_gpu_pipeline::BurstFrame frame;
        frame.raw = uploaded->add(vk, mutex, j.frame.width, j.frame.height, j.metadata[i].timestampNs, raw);
        frame.parameters = j.parameters[i];
        work->capture->frames.push_back(frame);
        work->capture->refs.push_back(frame.raw.ref);
        uploadMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    });
    auto& b = *work->capture;
    b.recoveryImages = uploaded;
    b.metadata = job.metadata;
    b.referenceIndex = job.referenceIndex;
    b.referenceMetadata = job.frame.metadata;
    b.referenceColor = job.frame.colorState;
    work->requestId = job.frame.requestId;
    work->baseDng = job.dng;
    work->mergedDng = job.mergedDng;
    work->mergedJpeg = job.jpeg;
    work->jpegRequested = job.jpegRequested;
    work->frozenTonemap = job.tone;
    work->filmEnabled = job.filmEnabled;
    work->filmLook = job.film;
    work->tuning = job.tuning;
    work->baseFrameMode = job.baseFrameMode;
    work->sharpnessScores = job.sharpnessScores;
    work->sharpnessMs = job.sharpnessMs;
    const double totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
        "BURST_LOAD requestId=%llu frames=%zu lazy=%d totalMs=%.1f uploadMs=%.1f storageAndSetupMs=%.1f",
        static_cast<unsigned long long>(work->requestId), b.frames.size(), lazy ? 1 : 0, totalMs, uploadMs,
        totalMs - uploadMs);
    return work;
}
}  // namespace rawrcam::capture::persistence
