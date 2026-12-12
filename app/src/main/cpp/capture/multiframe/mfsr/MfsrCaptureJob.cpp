#include "capture/multiframe/mfsr/MfsrCaptureJob.h"
#include "diagnostics/timing/CaptureStageTimer.h"
#include "capture/multiframe/MultiframeReadbackPolicy.h"

#include <android/log.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "capture/multiframe/BracketExposure.h"
#include "capture/multiframe/MergeArenaEstimate.h"
#include "capture/multiframe/MergedEdgeCrop.h"
#include "capture/multiframe/MultiframeDescription.h"
#include "capture/multiframe/MultiframeQueueHelpers.h"
#include "capture/multiframe/RzslCaptureWriter.h"
#include "capture/multiframe/StripMerge.h"
#include "capture/multiframe/mfsr/MergeProcessor.h"
#include "capture/persistence/CaptureJob.h"
#include "capture/persistence/FrameRecipe.h"
#include "capture/persistence/ProcessingRecipe.h"
#include "capture/single/SingleFrameCaptureContextBuilder.h"
#include "capture/single/SingleFrameCaptureDevelop.h"
#include "capture/single/SingleFrameCaptureOutputs.h"
#include "capture/single/StillEdgeCrop.h"
#include "color/ColorMath.h"
#include "color/FilmExposure.h"
#include "color/WhiteBalance.h"
#include "develop/DevelopContextBuilder.h"
#include "develop/demosaic/AmazeStillProcessor.h"
#include "develop/demosaic/DualStillProcessor.h"
#include "develop/demosaic/RcdStillProcessor.h"
#include "develop/highlight/LensShadingMapSnapshot.h"
#include "develop/render/StillImageRenderer.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "encoding/dng/DngCaptureWriter.h"
#include "encoding/SoftwareName.h"
#include "encoding/jpeg/JpegPublicDescription.h"
#include "encoding/jpeg/JpegCaptureWriter.h"
#include "encoding/jpeg/JpegLensMetadata.h"
#include "encoding/jpeg/JpegTimingsFormat.h"
#include "encoding/rzsl/RzslBundleSink.h"
#include "geometry/CfaPattern.h"
#include "geometry/OrientationTransform.h"
#include "geometry/RawGeometry.h"
#include "imaging/RawSnapshot.h"
#include "rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h"
#include "rawr/raw_gpu_pipeline/ReplayMetadata.h"
#include "rawr/raw_multiframe_output/MultiframeOutputAdapter.h"
#include "rawr/zsl_codec/ZslCodec.h"
#include "rawr/zsl_ring/RawImageRing.h"
#include "rawr/zsl_ring/ZslRing.h"

namespace rawrcam::capture::multiframe {
namespace {
// The frame was lit by the flash strobe (FIRED / PARTIAL); the torch is not a flash.
bool flashStrobeFired(const metadata::FrameMetadataSnapshot& m) {
    return (m.flashState == 3 /* FIRED */ || m.flashState == 4 /* PARTIAL */) && m.flashMode != 2 /* TORCH */;
}
// Largest frame whose demosaic workspace is allocated during the merge (beside the merge arena): 12 MP-class sizes.
constexpr std::uint64_t kDemosaicPrewarmWorkspacePixels = 16'000'000u;
// The journal is written beside the merge and the outputs wait for it, so it is not part of the stage sum above.
std::string formatDemosaicPrewarm(double ms) {
    if (ms < 0.0) return {};
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << "- JPEG demosaic engine built during the merge: " << ms
        << " ms (not in the total)\n";
    return out.str();
}
std::string formatLoadSummary(const FrozenBurst& burst) { return burst.loadSummary ? burst.loadSummary() : std::string(); }
std::string formatJournalTimings(const std::function<JournalTimings()>& source) {
    if (!source) return {};
    const JournalTimings t = source();
    if (!t.valid) return {};
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << "- Journal (RAW frames saved beside the merge): " << t.totalMs << " ms";
    if (t.gpuReadback)
        out << " (GPU readback " << t.readbackMs << " ms, " << (t.cachedReadback ? "cached" : "uncached")
            << " memory; not in the total)\n";
    else
        out << " (not in the total)\n";
    return out.str();
}
constexpr const char* kTag = "RawrCamNative";
// Whole-frame merge window. The arena is laid out for the window, so this
// threshold bounds the per-window arena (~3.40 GiB HDR+ / ~3.4 GiB Rexture at
// 56 MP, ~0.77 / ~1.26 GiB at 12.5 MP). It is not a memory budget by itself.
constexpr std::uint64_t kStripMergePixels = 56'000'000;
static_assert(kRextureMaxPixels >= kStripMergePixels, "a strip window must fit a Rexture merge");
// Smallest window the memory plan will choose: below it the overlap re-merged by every strip costs more than it saves.
constexpr std::uint64_t kMinStripPixels = 16'000'000;
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)

void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
    }
}

// /proc MemAvailable; 0 when unreadable (callers log it, never gate on 0).
std::uint64_t readMemAvailableBytes() {
    std::ifstream in("/proc/meminfo");
    std::string key, unit;
    std::uint64_t kb = 0;
    while (in >> key >> kb >> unit)
        if (key == "MemAvailable:") return kb * 1024u;
    return 0;
}

}  // namespace

void MfsrCaptureJob::run() noexcept {
    const std::uint64_t requestId = work_->requestId;
    diagnostics::CaptureStageTimer jobTiming("burst_process_and_outputs", requestId);
    const std::string baseName = work_->baseDng.displayName, mergedName = work_->mergedDng.displayName,
                      jpegName = work_->mergedJpeg.output.displayName;
    const bool wantBase = work_->baseDng.outputFd.valid(), wantMerged = work_->mergedDng.outputFd.valid(),
               wantJpeg = work_->jpegRequested;
    Published published;
    std::string error;
    try {
        runStages(published);
        return;
    } catch (const std::exception& e) {
        error = std::string("multiframe_job_failed: ") + e.what();
    } catch (...) {
        error = "multiframe_job_failed";
    }
    LOGE("MULTIFRAME_JOB_FAIL requestId=%llu %s", static_cast<unsigned long long>(requestId), error.c_str());
    // Unwinding closed every output descriptor the stages still held.
    const std::string prefix = std::to_string(requestId) + "\t0\t";
    try {
        if (wantBase && !published.base) context_.dngBox.push(prefix + baseName + "\t" + error);
        if (wantMerged && !published.merged) context_.dngBox.push(prefix + mergedName + "\t" + error);
        if (wantJpeg && !published.jpeg) context_.jpegBox.push(prefix + jpegName + "\t" + error + "\t0");
    } catch (...) {
        LOGE("MULTIFRAME_JOB_FAIL completions not published requestId=%llu", static_cast<unsigned long long>(requestId));
    }
}

void MfsrCaptureJob::runStages(Published& published) {
    auto& ctx = context_;
    auto& work = work_;
    const std::uint64_t requestId = work->requestId;
    auto job = std::move(work->capture);
    // Merging on the live frames while the journal is written: the capture (and its ring pins) must outlive the
    // journal writer, so wait for it on every exit path, before `job` goes.
    struct DurableGuard {
        std::function<void()> wait;
        ~DurableGuard() {
            if (wait) wait();
        }
    } durableGuard{work->awaitDurable};
    auto baseDng = std::move(work->baseDng);
    auto mergedDng = std::move(work->mergedDng);
    auto mergedJpeg = std::move(work->mergedJpeg);
    // A burst too large for one merge arena (vivo 200 MP: ~8 GB) merges in
    // overlapping strips the size of a 50 MP merge, stitched on the CPU.
    // DNG only: the merged CFA never exists on the GPU whole.
    // The window follows the memory the phone has right now: a frame whose arena (plus its resident frames) fits
    // merges whole at full speed, one that does not is split into the tallest windows that do. The arena is sized
    // by the window geometry, not the frame count, so splitting is the only lever that shortens it. A 12 GB 17U at
    // 8160x6144 needs ~3.8 GB with ~2.8 GB available and was killed. debug.rawr.strip_mp (16..56 MP) overrides.
    const auto residentFrames = [&](std::uint32_t rows) -> std::size_t {
        if (!job) return 0;
        // Rawr 17U fork: HDR+ Bracketed (3, Steve's patch) keeps every frame resident too.
        if (!job->loadFrame || work->tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusQuality ||
            work->tuning.mergeAlgorithm == 3u)
            return job->frames.size();
        // Rexture holds the base, up to two companions for accumulation, and optionally one frame ahead.
        const unsigned companions = rawr::raw_gpu_pipeline::rexturePrefetchEnabled(ctx.rawWidth, rows) ? 3u : 2u;
        // The noise fit loads the base's neighbour before the first pair. It stays resident until its turn.
        const unsigned noiseNeighbour = job->referenceIndex >= companions ? 1u : 0u;
        return std::min<std::size_t>(job->frames.size(), 1u + companions + noiseNeighbour);
    };
    std::uint64_t memAvailable = readMemAvailableBytes();
    std::uint64_t stripPixels = kStripMergePixels;
    const char* stripReason = "whole";
    {
        char value[PROP_VALUE_MAX] = {};
        // debug.rawr.mem_avail_mb (256..65536) replaces the measured MemAvailable in the plan only, to exercise the
        // memory-fit choice on a phone with plenty of memory. The merge still runs on the real memory.
        if (__system_property_get("debug.rawr.mem_avail_mb", value) > 0) {
            const long mb = std::atol(value);
            if (mb >= 256 && mb <= 65536) memAvailable = std::uint64_t(mb) * 1024u * 1024u;
        }
        value[0] = '\0';
        const int mp = __system_property_get("debug.rawr.strip_mp", value) > 0 ? std::atoi(value) : 0;
        if (mp >= 16 && mp <= 56) {
            stripPixels = std::uint64_t(mp) * 1'000'000u;
            stripReason = "property";
        } else if (job && job->setRowWindow && memAvailable != 0) {
            // Merging next to the system's own working set: leave the rest of what is available to it, and to the
            // stitched frame and the JPEG develop that follow.
            const std::uint64_t budget = memAvailable / 4u * 3u;
            const std::uint64_t fit = memoryFitStripPixels(
                ctx.rawWidth, ctx.rawHeight, kStripMergePixels, kMinStripPixels, budget, [&](std::uint32_t rows) {
                    return estimateMergeArenaBytes(ctx.rawWidth, rows, work->tuning.mergeAlgorithm) +
                           std::uint64_t(ctx.rawWidth) * rows * sizeof(std::uint16_t) * residentFrames(rows);
                });
            if (fit < kStripMergePixels) {
                stripPixels = fit;
                stripReason = "memory";
            }
        }
    }
    const auto strips = job && job->setRowWindow
                            ? stripWindows(ctx.rawWidth, ctx.rawHeight, stripPixels, 256, 128,
                                           /*balanced=*/std::strcmp(stripReason, "memory") == 0)
                            : std::vector<StripWindow>{};
    const bool stripMode = strips.size() > 1;
    const bool jpegRequested = work->jpegRequested && !stripMode;
    // A frame split only to fit memory (<= 56 MP) still gets its JPEG: the stitched CFA is on the CPU at full size and
    // develops like a single still once the arena is released. Larger frames (vivo 200 MP) stay DNG-only.
    const bool stripJpeg =
        stripMode && work->jpegRequested && std::uint64_t(ctx.rawWidth) * ctx.rawHeight <= kStripMergePixels;
    bool stripJpegPublished = !stripJpeg;
    // Rexture JPEG from its own RGB (setting "JPEG demosaic: Rexture native"); the DNG is the mosaic either way.
    const bool nativeRgb = work->tuning.mergeAlgorithm == kMergeAlgorithmRexture && jpegRequested &&
                           mergedJpeg.develop.multiframeNativeRgb;
    const bool dumpRzslRequested = work->dumpRzslRequested;
    {
        // Pre-merge footprint: the arena grows with the window geometry, and
        // HDR+ Quality/Bracketed keep every journaled frame resident (Wronski
        // and HDR+ stream one companion). Logged so a device trace shows which
        // side of the limit a failed burst ran on.
        const std::uint32_t mergeRows = stripMode ? strips.front().rows : ctx.rawHeight;
        const std::uint64_t arenaEstimate = estimateMergeArenaBytes(ctx.rawWidth, mergeRows, work->tuning.mergeAlgorithm);
        const std::uint64_t frameBytes = std::uint64_t(ctx.rawWidth) * mergeRows * sizeof(std::uint16_t);
        LOGI("MULTIFRAME_MEMORY_PLAN raw=%ux%u mergeRows=%u frames=%zu strips=%zu stripMP=%.1f reason=%s "
             "arena1xMaxMB=%.0f residentFrameMB=%.0f availMB=%.0f",
             ctx.rawWidth, ctx.rawHeight, mergeRows, job->frames.size(), strips.size(), double(stripPixels) / 1e6,
             stripReason, double(arenaEstimate) / (1024.0 * 1024.0),
             double(frameBytes * residentFrames(mergeRows)) / (1024.0 * 1024.0), double(memAvailable) / (1024.0 * 1024.0));
    }
    // Both merges work on the RAW grid.
    const auto tuning = [&] {
        auto t = work->tuning;
        t.outputScale = 1.0f;
        return t;
    }();
    // Bracketed bursts merge onto their darkest frame and are lifted back.
    // Underexposed-ZSL captures (bracketCapture 1) carry the lift in the
    // frozen AE post-gain already, like the viewfinder; only the DNGs need it
    // as BaselineExposure. Older dark-frame captures lift the render too.
    const bool bracketed = tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusBracketed && job &&
                           job->metadata.size() == job->frames.size() && job->referenceIndex < job->metadata.size();
    const bool headroomCapture = bracketed && tuning.bracketCapture == 1u;
    const float dngLiftEv = !bracketed ? 0.0f
                            : headroomCapture
                                ? headroomLiftEv(tuning.aeLinearExposure, job->metadata[job->referenceIndex])
                            : isExposureBracketed(job->metadata) ? bracketLiftEv(job->metadata, job->referenceIndex)
                                                                 : 0.0f;
    const float liftEv = headroomCapture ? 0.0f : dngLiftEv;
    auto frozenTonemap = work->frozenTonemap;
    frozenTonemap.exposureEV += liftEv;
    if (liftEv > 0.0f) {
        // Older dark-frame captures lift the render through exposureEV, which
        // DNG re-renders do not read: fold it into the recipe's post-gain.
        const float liftedGain = std::min(tonemap::kMaxAePostGain, frozenTonemap.aePostGain * std::exp2(liftEv));
        mergedDng.resolvedRecipe =
            persistence::resolvedRecipe(work->frozenTonemap, liftedGain, work->filmEnabled, work->filmLook);
        baseDng.resolvedRecipe = mergedDng.resolvedRecipe;
    }
    // AE OFF (Rawr AE): the frozen post-gain already carries the headroom and the capture added it to the DNGs'
    // BaselineExposure, so the bracket's own lift would count it twice. It is still reported (dngLiftEv).
    const bool referenceAeOff = bracketed && job->metadata[job->referenceIndex].aeMode == 0;
    if (dngLiftEv > 0.0f && !referenceAeOff) {
        mergedDng.baselineExposureEV = mergedDng.baselineExposureEV.value_or(0.0f) + dngLiftEv;
        baseDng.baselineExposureEV = baseDng.baselineExposureEV.value_or(0.0f) + dngLiftEv;  // base = dark reference
        LOGI("MULTIFRAME_BRACKET lift=%.2fEV render=%.2fEV reference=%u capture=%u", dngLiftEv, liftEv,
             job->referenceIndex, tuning.bracketCapture);
    }
    const auto baseFrameMode = work->baseFrameMode;
    const auto sharpnessScores = work->sharpnessScores;
    const double sharpnessMs = work->sharpnessMs;
    double baseReadMs = 0.0, projectMs = 0.0, rgbPrepMs = 0.0;
    auto wallMs = [](const std::chrono::steady_clock::time_point& t0) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    // Shared EXIF inputs (capture settings; timings attach per file horizon).
    MultiframeTuningView tuningView{};
    tuningView.outputScale = tuning.outputScale;
    tuningView.mergeAlgorithm = tuning.mergeAlgorithm;
    tuningView.hdrplusStrength = tuning.hdrplusStrength;
    tuningView.hdrplusTileSize = tuning.hdrplusTileSize;
    tuningView.bracketEv = tuning.bracketEv;
    tuningView.bracketFrames = tuning.bracketFrames;
    tuningView.bracketLiftEv = dngLiftEv;
    tuningView.bracketCapture = tuning.bracketCapture;
    tuningView.longFrameEv = tuning.longFrameEv;
    if (tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusBracketed && job->metadata.size() == job->frames.size() &&
        job->referenceIndex < job->metadata.size()) {
        // The requested long-frame exposure is a target: shutter and ISO limits can leave the real one lower, and the
        // headroom may be 0. This records what arrived, against the reference frame.
        const double refExposure = linearExposure(job->metadata[job->referenceIndex]);
        std::size_t brighter = 0;
        double maxRatio = 1.0, minRatio = 1.0;
        if (refExposure > 0.0) {
            for (const auto& m : job->metadata) {
                const double e = linearExposure(m);
                if (!(e > 0.0)) continue;
                const double ratio = e / refExposure;
                if (ratio > 1.0905) ++brighter;  // more than 1/8 EV above the reference
                maxRatio = std::max(maxRatio, ratio);
                minRatio = std::min(minRatio, ratio);
            }
            char achieved[200];
            std::snprintf(achieved, sizeof(achieved),
                          "%zu of %zu frames brighter than the reference, brightest %+.2f EV, darkest %+.2f EV", brighter,
                          job->metadata.size(), std::log2(maxRatio), std::log2(minRatio));
            tuningView.bracketAchieved = achieved;
            // What the camera said about AE on the reference frame: AE OFF means Rawr AE or manual exposure, where the
            // headroom meter does not run; compensation steps carry the headroom when it does.
            const auto& rm = job->referenceMetadata;
            tuningView.bracketAchieved += std::string("; reference frame AE ") +
                                          (rm.aeMode == 0 ? "OFF (Rawr AE or manual exposure)" : "ON") +
                                          ", AE compensation " +
                                          (rm.aeCompensationSteps ? std::to_string(*rm.aeCompensationSteps)
                                                                  : std::string("not reported"));
        }
    }
    tuningView.baseFrameMode = baseFrameMode;
    MultiframeOutputInfo outputInfo{};
    outputInfo.noiseProfile = "Burst (fitted per capture)";
    if (nativeRgb) outputInfo.jpegInput = "merged RGB (Rexture native, no re-demosaic)";
    outputInfo.demosaicLabel = "n/a";
    outputInfo.dualLabel = "n/a";
    outputInfo.fccSteps = mergedJpeg.develop.fccSteps;
    outputInfo.captureSharpenIterations = mergedJpeg.develop.captureSharpenIterations;
    outputInfo.lscEnabled = mergedJpeg.develop.lensShadingCorrectionEnabled;
    outputInfo.highlightReconstructionEnabled = mergedJpeg.develop.highlightReconstructionEnabled;
    outputInfo.highlightMethodLabel =
        rawrcam::encoding::highlightMethodLabel(mergedJpeg.develop.highlightReconstructionMethod);
    outputInfo.jpegQuality = mergedJpeg.output.quality;
    outputInfo.subsampling = rawrcam::encoding::jpeg::subsamplingLabel(mergedJpeg.output.subsampling);
    outputInfo.colorProfile = mergedJpeg.output.rendererDisplayName;
    const TonemapUiValues toneUi =
        rawrcam::encoding::jpeg::toneParametersFrom(frozenTonemap, mergedJpeg.develop.colorRenderProfile);
    MultiframeStageTimings mfStages{};
    mfStages.sharpnessMs = sharpnessMs;
    mfStages.baseSelectMs = work->baseSelectMs;
    mfStages.baseSelectFrames = work->baseSelectFrames;
    using rawr::raw_multiframe_output::MultiframeOutputAdapter;
    using rawrcam::develop::rendered::RenderedStillCompletion;
    using rawrcam::develop::rendered::RenderedStillContext;
    using rawrcam::develop::rendered::StillImageRenderer;
    using rawrcam::encoding::dng::DngCaptureWriter;
    using rawrcam::encoding::dng::DngWriteCompletion;
    using rawrcam::encoding::jpeg::JpegCaptureWriter;
    using rawrcam::encoding::jpeg::JpegWriteCompletion;
    using rawrcam::imaging::RawSnapshot;

    const std::string baseDisplayName = baseDng.displayName;
    const std::string mergedDisplayName = mergedDng.displayName;
    const std::string jpegDisplayName = mergedJpeg.output.displayName;
    auto publishDng = [&](const DngWriteCompletion& done) {
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
            "BURST_DNG_DONE requestId=%llu name=%s success=%d writeMs=%.1f fsyncMs=%.1f",
            static_cast<unsigned long long>(done.requestId), done.displayName.c_str(),
            done.success ? 1 : 0, done.writeMs, done.fsyncMs);
        std::ostringstream out;
        out << done.requestId << '\t' << (done.success ? 1 : 0) << '\t' << done.displayName << '\t' << done.error;
        ctx.dngBox.push(out.str());
        if (done.displayName == baseDisplayName) published.base = true;
        if (done.displayName == mergedDisplayName) published.merged = true;
    };
    const bool wantBase = baseDng.outputFd.valid(), wantMerged = mergedDng.outputFd.valid();
    auto failDng = [&](const std::string& displayName, const std::string& error) {
        if ((displayName == baseDisplayName && !wantBase) || (displayName == mergedDisplayName && !wantMerged)) return;
        DngWriteCompletion done{};
        done.requestId = requestId;
        done.displayName = displayName;
        done.error = error;
        publishDng(done);
    };
    auto publishJpeg = [&](const JpegWriteCompletion& done) {
        std::ostringstream out;
        out << done.requestId << '\t' << (done.success ? 1 : 0) << '\t' << done.displayName << '\t' << done.error
            << '\t' << (done.filmFallbackMemory ? 1 : 0);
        ctx.jpegBox.push(out.str());
        published.jpeg = true;
    };
    auto failJpeg = [&](const std::string& error) {
        JpegWriteCompletion done{};
        done.requestId = requestId;
        done.displayName = jpegDisplayName;
        done.error = error;
        publishJpeg(done);
    };
    if (stripMode && work->jpegRequested && !stripJpeg) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("strip_merge_dng_only");
    }
    auto makeCaptured = [&](rawr::raw_multiframe_output::PackedRaw16 packed) {
        auto captured = std::make_shared<rawrcam::imaging::RawSnapshot>();
        captured->requestId = requestId;
        captured->timestampNs = job->referenceMetadata.timestampNs;
        captured->width = packed.width;
        captured->height = packed.height;
        captured->packedRowStrideBytes = packed.rowStrideBytes;
        captured->sourceRowStrideBytes = static_cast<int32_t>(packed.rowStrideBytes);
        captured->sourcePixelStrideBytes = static_cast<int32_t>(sizeof(std::uint16_t));
        captured->metadata = job->referenceMetadata;
        captured->colorState = job->referenceColor;
        captured->raw16 = std::move(packed.pixels);
        // Padded raw edges (lens profile image.cropEdges) leave the base,
        // merged and strip DNGs like a single still's. Only on the raw grid:
        // a super-resolved merge has no raw-edge coordinates.
        if (captured->width == ctx.rawWidth && captured->height == ctx.rawHeight)
            rawrcam::capture::keepCroppedEdges(*captured);
        return captured;
    };
    auto queueSubmit = [&](const VkSubmitInfo& info, VkFence fence) {
        vkCheck(ctx.vulkan.primaryQueue().submit(info, fence), "multiframe output queue submit");
    };
    // Merge compute targets the second same-family queue when present so
    // preview submits no longer wait behind whole merge chunks in one FIFO.
    // Same family => no queue-ownership transfers for any image.
    const bool useMfQueue = ctx.vulkan.hasMultiframeQueue();
    const VkQueue mfQueue = ctx.vulkan.multiframeQueue();
    auto mfQueueSubmit = [&](const VkSubmitInfo& info, VkFence fence) {
        vkCheck(ctx.vulkan.multiframeSubmission().submit(info, fence), "multiframe queue submit");
    };
    rawr::raw_gpu_pipeline::AndroidBurstCoordinator::Submit mergeSubmit = queueSubmit;
    if (useMfQueue) mergeSubmit = mfQueueSubmit;

    DngCaptureWriter baseWriter;
    DngCaptureWriter mergedWriter;
    bool baseStarted = false;
    bool mergedStarted = false;
    const bool baseRequested = baseDng.outputFd.valid();
    const bool mergedRequested = mergedDng.outputFd.valid();
    bool basePublished = !baseRequested;
    bool mergedPublished = !mergedRequested;
    bool jpegPublished = !jpegRequested;
    bool rzslDumpAttempted = false;
    // Noise is fitted from the burst at merge time; offline replay re-fits it
    // (--noise-source burst), so the replay record carries the legacy model.
    rawr::raw_merge_common::Config resolvedNoise{};
    std::ostringstream replayMetadata;
    replayMetadata << rawr::raw_gpu_pipeline::serializeReplayNoise(resolvedNoise) << "rawrReferenceIndex\t"
                   << job->referenceIndex << '\n';
    // HDR+ Bracketed: the Camera2 AE exposure the burst was underexposed from,
    // so offline replays lift the merged DNG like the app.
    if (tuning.bracketCapture == 1u && tuning.aeLinearExposure > 0.0f)
        replayMetadata << std::setprecision(9) << "rawrAeLinearExposure\t" << tuning.aeLinearExposure << '\n';
    auto dumpRzsl = [&]() {
        if (!dumpRzslRequested || rzslDumpAttempted) return;
        rzslDumpAttempted = true;
        const std::filesystem::path failedPath =
            std::filesystem::path(ctx.filesDir) / "rawrcam_zsl_bundle_latest.failed";
        std::error_code removeError;
        std::filesystem::remove(failedPath, removeError);
        try {
            writePostShutterRzsl(ctx.vulkan, ctx.queue0Mutex, ctx.filesDir, ctx.cfa, job->frames, job->metadata,
                                 sharpnessScores, replayMetadata.str());
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslDumpComplete, 0, 0, -1, 0, 0,
                static_cast<uint32_t>(job->frames.size()), 0);
        } catch (const std::exception& e) {
            std::ofstream failed(failedPath, std::ios::trunc);
            failed << e.what() << '\n';
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslDumpFail, 0, 0, -1, 0, 0, 1u, 0);
            LOGE("POST_SHUTTER_RZSL_FAIL %s", e.what());
        }
    };
    MultiframeOutputAdapter outputAdapter;
    outputAdapter.setPreferCachedReadback(multiframeCopyFixes());
    // The JPEG's demosaicer, per capture. Configured before the merge so its GPU pipelines are built on another thread
    // while the merge runs (CPU work beside GPU work); frame-sized workspaces too where they fit (see below).
    std::optional<develop::demosaic::amaze::AmazeStillProcessor> mergedAmazeSlot;
    std::optional<develop::demosaic::dual::DualStillProcessor> mergedDualSlot;
    std::optional<develop::demosaic::rcd::RcdStillProcessor> mergedRcdSlot;
    std::future<double> demosaicPrewarm;  // its wall time, or < 0 when it failed (the demosaic then builds as before)
    double demosaicPrewarmMs = -1.0;
    const auto joinDemosaicPrewarm = [&] {
        if (!demosaicPrewarm.valid()) return;
        demosaicPrewarmMs = demosaicPrewarm.get();
    };
    bool outputAdapterReady = false;
    // The base DNG is published like every output, only once the journal is durable. The journal is written while the
    // merge runs, so the base writer starts after the merge (or on the way out when the merge fails) instead of holding
    // the merge back until the journal is in.
    std::function<void()> startBaseDng;
    // The base frame's bytes are in the journal (the live journal wrote them from this very GPU image; a reloaded
    // burst uploaded its reference from that file): read them there once the journal is durable instead of a
    // GPU readback (a reloaded burst's would be an upload and readback of the same file bytes). The GPU readback
    // stays the fallback while the base image is still resident.
    auto readBaseOnGpu = [&]() {
        MultiframeOutputAdapter baseAdapter;
        baseAdapter.setPreferCachedReadback(multiframeCopyFixes());
        baseAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(), queueSubmit,
                               ctx.rawWidth, ctx.rawHeight);
        return baseAdapter.readBase(job->frames[job->referenceIndex].raw.image);
    };
    if (baseRequested) try {
            const bool baseFromJournal = multiframeCopyFixes() && static_cast<bool>(job->readJournalFrame);
            std::shared_ptr<rawrcam::imaging::RawSnapshot> baseFrame;
            if (!baseFromJournal) {
                const auto baseReadBegin = std::chrono::steady_clock::now();
                baseFrame = makeCaptured(readBaseOnGpu());
                baseReadMs = wallMs(baseReadBegin);
            }
            baseDng.imageDescription = std::string(rawrcam::encoding::kCapturedWith) + "\nMultiframe base frame\n";
            auto context = std::make_shared<rawrcam::encoding::dng::DngCaptureContext>(std::move(baseDng));
            startBaseDng = [&, baseFrame, context]() mutable {
                if (work->awaitDurable) work->awaitDurable();  // publishing: the journal must be durable first
                try {
                    if (!baseFrame) {
                        const auto baseReadBegin = std::chrono::steady_clock::now();
                        rawr::raw_multiframe_output::PackedRaw16 packed{};
                        packed.width = ctx.rawWidth;
                        packed.height = ctx.rawHeight;
                        packed.rowStrideBytes = ctx.rawWidth * static_cast<std::uint32_t>(sizeof(std::uint16_t));
                        try {
                            job->readJournalFrame(job->referenceIndex, packed.pixels);
                            if (packed.pixels.size() != std::size_t(packed.rowStrideBytes) * packed.height)
                                throw std::runtime_error("journal frame size");
                        } catch (const std::exception& e) {
                            if (!job->frames[job->referenceIndex].raw.image) throw;
                            LOGE("MULTIFRAME_BASE_FROM_JOURNAL_FAILED %s; reading the GPU image", e.what());
                            packed = readBaseOnGpu();
                        }
                        baseFrame = makeCaptured(std::move(packed));
                        baseReadMs = wallMs(baseReadBegin);
                    }
                    rawrcam::capture::persistence::attachFrameRecipes(*context, *baseFrame);
                    baseStarted = baseWriter.start(baseFrame, std::move(*context));
                    if (!baseStarted) {
                        failDng(baseDisplayName, "base_dng_start_rejected");
                        basePublished = true;
                    }
                } catch (const std::exception& e) {
                    context->outputFd.reset();
                    failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
                    basePublished = true;
                }
            };
        } catch (const std::exception& e) {
            baseDng.outputFd.reset();
            failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
            basePublished = true;
        }

    std::optional<rawr::raw_gpu_pipeline::BurstRunResult> mergeResult;
    std::shared_ptr<rawrcam::imaging::RawSnapshot> mergedFrame;
    // project_cfa_u16 indexes black by physical position (colour order in metadata).
    // 16-bit merged DNG: widen codes so white maps to 65535 and the merge's
    // sub-code precision survives; HDR+ also projects from its full-precision
    // R32F CFA plane instead of the RGBA16F output.
    auto projectionFor = [&](const rawr::raw_gpu_pipeline::BurstRunResult& merged) {
        rawr::raw_multiframe_output::CfaProjectionParameters projection{};
        projection.blackByPhase =
            rawrcam::geometry::reorderRggbByCode(job->referenceMetadata.blackLevelPhysicalRggb, ctx.cfa);
        projection.whiteLevel = job->referenceMetadata.effectiveWhiteLevel;
        projection.cfa = ctx.cfa;
        projection.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(projection.whiteLevel);
        projection.sourceIsCfaR32f = merged.cfaView != VK_NULL_HANDLE;
        return projection;
    };
    auto projectMerged = [&](const rawr::raw_gpu_pipeline::BurstRunResult& merged) {
        const auto projection = projectionFor(merged);
        return projection.sourceIsCfaR32f ? outputAdapter.projectMerged(merged.cfaImage, merged.cfaView, projection)
                                          : outputAdapter.projectMerged(merged.output, merged.outputView, projection);
    };
    std::optional<rawr::raw_multiframe_output::PackedRaw16> stitched;
    // Strip merge JPEG: the stitched CFA in the merged DNG's widened 16-bit codes, developed and written like a single
    // still after the merge arena is released, so the peak is the frame plus the develop. The develop normalizes with
    // the frame's black/white, so they are widened with the codes. Rounding back to sensor codes would throw away the
    // merge's sub-code precision: on a 10-bit sensor the denoised shadows collapse onto black and one-code steps
    // (flat black patches and single-colour speckle once the render lifts them).
    std::shared_ptr<rawrcam::imaging::RawSnapshot> stripJpegFrame;
    auto stripWideCodes = [&](const rawr::raw_multiframe_output::PackedRaw16& full) {
        auto captured = makeCaptured(full);
        const float codeScale =
            rawr::raw_multiframe_output::sixteenBitCodeScale(job->referenceMetadata.effectiveWhiteLevel);
        for (auto& black : captured->metadata.blackLevelPhysicalRggb) black *= codeScale;
        captured->metadata.effectiveWhiteLevel *= codeScale;
        return captured;
    };
    auto renderStripJpeg = [&](std::shared_ptr<rawrcam::imaging::RawSnapshot> captured) {
        const auto begin = std::chrono::steady_clock::now();
        rawrcam::capture::SingleFrameCaptureDevelop develop(
            ctx.vulkan, ctx.queue0Mutex, ctx.filesDir,
            [](const std::string& line) { __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "%s", line.c_str()); });
        develop.setAssetManager(ctx.assetManager);
        if (!develop.start(captured, frozenTonemap, frozenTonemap.aePostGain, work->filmEnabled, work->filmLook,
                           mergedJpeg)) {
            throw std::runtime_error("strip_jpeg_develop_rejected");
        }
        std::optional<rawrcam::capture::SingleFrameDevelopResult> result;
        while (!(result = develop.pollCompletion())) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto& completed = result->completion;
        if (!completed.success) {
            develop.shutdown();
            throw std::runtime_error("strip_jpeg_render_failed: " + completed.error);
        }
        auto jpegContext = std::move(mergedJpeg);
        // EXIF orientation, exposure and lens tags (the merged-JPEG block that sets them does not run for strips).
        rawrcam::capture::applySingleFrameCaptureMetadata(jpegContext.output, *captured);
        jpegContext.output.appliedLensShadingCorrection = jpegContext.develop.lensShadingCorrectionEnabled;
        jpegContext.output.appliedFccSteps = jpegContext.develop.fccSteps;
        // The develop's stage timings: without them the TIMINGS Image Processing block reads all zeros.
        rawrcam::capture::applySingleFrameDevelopTimings(jpegContext.output, *result);
        outputInfo.demosaicLabel = "single-frame demosaic on the stitched merge";
        outputInfo.jpegInput = "stitched strip merge CFA";
        {
            const bool filmActual = completed.filmRendered && !jpegContext.output.filmDescription.empty();
            jpegContext.output.imageDescription =
                buildExifHeader(job->referenceMetadata.flashMode == 2 /* TORCH */, flashStrobeFired(job->referenceMetadata)) +
                buildParametersBlock(tuningView, outputInfo, toneUi, filmActual ? jpegContext.output.filmDescription : "",
                                     filmActual, mergeResult->frameCount, ctx.rawWidth, ctx.rawHeight) +
                buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                      static_cast<std::uint32_t>(job->frames.size()),
                                      tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase);
            jpegContext.output.hasMultiframeTimings = mergeResult.has_value();
            jpegContext.output.multiframeTimingsBlock =
                formatMultiframeTimings(mfStages, baseFrameMode) + formatJournalTimings(work->journalTimings) +
                formatLoadSummary(*job);
            jpegContext.output.multiframeTotalMs = mfStages.multiframeTotalMs();
            jpegContext.output.mfBaseReadMs = baseReadMs;
            jpegContext.output.mfProjectMs = projectMs;
            jpegContext.output.acceptedAt = work->acceptedAt;
        }
        JpegCaptureWriter writer;
        const auto& px = result->pixels;
        const bool ultraHdr = jpegContext.output.ultraHdr.enabled && px.gainmapPixels && px.gainmapBytes > 0;
        const bool accepted =
            ultraHdr ? writer.startUltraHdr(requestId, px.pixels, px.bytes, completed.width, completed.height,
                                            px.gainmapPixels, px.gainmapBytes, px.gainmapWidth, px.gainmapHeight,
                                            std::move(jpegContext.output))
                     : writer.start(requestId, px.pixels, px.bytes, completed.width, completed.height,
                                    std::move(jpegContext.output));
        if (!accepted) {
            develop.shutdown();
            throw std::runtime_error("strip_jpeg_writer_start_rejected");
        }
        std::optional<JpegWriteCompletion> done;
        while (!(done = writer.pollCompletion())) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        develop.releasePixels();
        develop.shutdown();
        publishJpeg(*done);
        LOGI("MULTIFRAME_STRIP_JPEG requestId=%llu success=%d totalMs=%.1f", static_cast<unsigned long long>(requestId),
             done->success ? 1 : 0, wallMs(begin));
    };
    auto runStripJpeg = [&]() {
        if (!stripJpegFrame) return;
        try {
            renderStripJpeg(std::move(stripJpegFrame));
        } catch (const std::exception& e) {
            mergedJpeg.output.outputFd.reset();
            failJpeg(std::string("strip_jpeg_failed: ") + e.what());
            LOGE("MULTIFRAME_STRIP_JPEG_FAIL %s", e.what());
        }
        stripJpegFrame.reset();
        stripJpegPublished = true;
    };
    try {
        auto& coordinator = ctx.burstCoordinator;
        if (stripMode) {
            // Each window: its rows of every frame from the journal, merged and
            // projected like a whole burst, then crossfaded into the full CFA.
            const auto stripsBegin = std::chrono::steady_clock::now();
            rawr::raw_multiframe_output::PackedRaw16 packed;
            packed.width = ctx.rawWidth;
            packed.height = ctx.rawHeight;
            packed.rowStrideBytes = ctx.rawWidth * sizeof(std::uint16_t);
            packed.pixels.resize(std::size_t(packed.rowStrideBytes) * ctx.rawHeight);
            auto* full = reinterpret_cast<std::uint16_t*>(packed.pixels.data());
            const auto hotPixels = job->referenceMetadata.hotPixelMap;
            rawr::raw_gpu_pipeline::BurstStageTimings total{};
            for (const auto& window : strips) {
                diagnostics::CaptureStageTimer stripTiming("merge_strip", requestId, window.y0);
                CAPTURE_DEBUG_LOG("MERGE_STRIP_BEGIN requestId=%llu y0=%u rows=%u frames=%zu algorithm=%u",
                     static_cast<unsigned long long>(requestId), window.y0, window.rows, job->frames.size(), tuning.mergeAlgorithm);
                job->setRowWindow(window.y0, window.rows);
                auto& stripHot = job->referenceMetadata.hotPixelMap;
                stripHot.clear();
                for (std::size_t i = 0; i + 1 < hotPixels.size(); i += 2)
                    if (hotPixels[i + 1] >= int32_t(window.y0) && hotPixels[i + 1] < int32_t(window.y0 + window.rows)) {
                        stripHot.push_back(hotPixels[i]);
                        stripHot.push_back(hotPixels[i + 1] - int32_t(window.y0));
                    }
                diagnostics::CaptureStageTimer mergeTiming("merge_strip_compute_and_load", requestId, window.y0);
                auto merged = MergeProcessor::run(ctx.vulkan, coordinator, *job, ctx.rawWidth, window.rows, ctx.cfa,
                                                  job->referenceColor.baselineWbRggb, tuning, false, queueSubmit,
                                                  mergeSubmit);
                mergeTiming.finish();
                diagnostics::CaptureStageTimer projectionTiming("merge_strip_project_and_stitch", requestId, window.y0);
                if (!outputAdapterReady) {
                    outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(),
                                             ctx.vulkan.queueFamily(), mergeSubmit, ctx.rawWidth, window.rows);
                    outputAdapterReady = true;
                }
                const auto projectBegin = std::chrono::steady_clock::now();
                const auto packed = projectMerged(merged);
                projectMs += wallMs(projectBegin);
                writeStrip(full, ctx.rawWidth, window, reinterpret_cast<const std::uint16_t*>(packed.pixels.data()));
                projectionTiming.finish();
                const auto& t = merged.timings;
                CAPTURE_DEBUG_LOG("MERGE_STRIP_STAGES requestId=%llu y0=%u initMs=%.3f noiseMs=%.3f refMs=%.3f prepMs=%.3f alignMs=%.3f kernelMs=%.3f robustMs=%.3f accumMs=%.3f finalizeMs=%.3f totalMs=%.3f",
                     static_cast<unsigned long long>(requestId), window.y0, t.initializeMs, t.noiseEstimateMs,
                     t.referencePrepareMs + t.referenceStatsMs, t.companionPrepareMs, t.alignmentMs,
                     t.kernelStatsMs, t.robustnessMs, t.accumulationMs, t.finalizeMs, t.totalMs);
                total.initializeMs += t.initializeMs;
                total.noiseEstimateMs += t.noiseEstimateMs;
                total.referencePrepareMs += t.referencePrepareMs;
                total.referenceStatsMs += t.referenceStatsMs;
                total.companionPrepareMs += t.companionPrepareMs;
                total.alignmentMs += t.alignmentMs;
                total.kernelStatsMs += t.kernelStatsMs;
                total.robustnessMs += t.robustnessMs;
                total.accumulationMs += t.accumulationMs;
                total.finalizeMs += t.finalizeMs;
                total.totalMs += t.totalMs;
                // Where each strip's wall time went: without these the TIMINGS merge line reads GPU 0.0.
                total.chunkCount += t.chunkCount;
                total.chunkWallMs += t.chunkWallMs;
                total.chunkRecordMs += t.chunkRecordMs;
                total.chunkSubmitMs += t.chunkSubmitMs;
                total.chunkWaitMs += t.chunkWaitMs;
                total.chunkGpuMs += t.chunkGpuMs;
                total.frameLoadWaitMs += t.frameLoadWaitMs;
                LOGI("MULTIFRAME_STRIP y0=%u rows=%u write=%u..%u blend=%u mergeMs=%.1f", window.y0, window.rows,
                     window.writeBegin, window.writeEnd, window.blendEnd - window.writeBegin, t.totalMs);
                mergeResult = std::move(merged);
            }
            job->referenceMetadata.hotPixelMap = hotPixels;
            job->setRowWindow(0, 0);
            mergeResult->timings = total;
            mergeResult->outputExtent = {ctx.rawWidth, ctx.rawHeight};
            stitched = std::move(packed);
            LOGI("MULTIFRAME_STRIPS count=%zu totalMs=%.1f", strips.size(), wallMs(stripsBegin));
        } else {
            if (jpegRequested && !nativeRgb && multiframePrewarmDemosaic() && job->referenceMetadata.cameraContext)
                try {
                    const auto& camera = *job->referenceMetadata.cameraContext;
                    const auto geometry = develop::StillDemosaicGeometry::SensorNative;
                    VkQueue demosaicQueue = useMfQueue ? mfQueue : VK_NULL_HANDLE;
                    std::mutex* demosaicMutex = useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr;
                    // Frame-sized workspaces only at 12 MP-class sizes: at 50 MP they would sit beside the merge arena.
                    const bool workspace = std::uint64_t(ctx.rawWidth) * ctx.rawHeight <= kDemosaicPrewarmWorkspacePixels;
                    const auto algorithm = mergedJpeg.develop.demosaicAlgorithm;
                    std::function<void()> build;
                    if (algorithm == develop::DemosaicAlgorithm::Amaze) {
                        auto& amaze = mergedAmazeSlot.emplace();
                        amaze.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                        ctx.rawWidth, ctx.rawHeight, ctx.cfa, geometry, demosaicQueue, demosaicMutex,
                                        /*externalPackedInput=*/true);
                        build = [&amaze, workspace] { amaze.prewarm(workspace); };
                    } else if (!workspace) {
                        // RCD and Dual keep frame-sized buffers in their pipelines: nothing light to build early.
                    } else if (algorithm == develop::DemosaicAlgorithm::Rcd) {
                        auto& rcd = mergedRcdSlot.emplace();
                        rcd.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                      ctx.rawWidth, ctx.rawHeight, ctx.cfa,
                                      develop::demosaic::rcd::RcdStillInputMode::SharedHighlightPacked, geometry,
                                      demosaicQueue, demosaicMutex, /*externalPackedInput=*/true);
                        build = [&rcd] { rcd.prewarm(); };
                    } else {
                        auto& dual = mergedDualSlot.emplace();
                        dual.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                       ctx.rawWidth, ctx.rawHeight, ctx.cfa, mergedJpeg.develop.dualAutoContrast,
                                       mergedJpeg.develop.dualContrastPercent,
                                       mergedJpeg.develop.pipelineDiagnosticsEnabled, geometry, demosaicQueue,
                                       demosaicMutex, /*externalPackedInput=*/true,
                                       algorithm == develop::DemosaicAlgorithm::DualAmazeVng4 ? ::dual::Primary::Amaze
                                                                                              : ::dual::Primary::Rcd);
                        build = [&dual] { dual.prewarm(); };
                    }
                    if (build)
                        demosaicPrewarm = std::async(std::launch::async, [build = std::move(build)] {
                            const auto begin = std::chrono::steady_clock::now();
                            try {
                                build();
                            } catch (const std::exception& e) {
                                LOGE("MULTIFRAME_DEMOSAIC_PREWARM_FAILED %s", e.what());
                                return -1.0;
                            }
                            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
                                .count();
                        });
                } catch (const std::exception& e) {
                    LOGE("MULTIFRAME_DEMOSAIC_PREWARM_SKIPPED %s", e.what());
                    mergedAmazeSlot.reset();
                    mergedRcdSlot.reset();
                    mergedDualSlot.reset();
                }
            diagnostics::CaptureStageTimer mergeTiming("merge_whole_compute_and_load", requestId);
            mergeResult = MergeProcessor::run(ctx.vulkan, coordinator, *job, ctx.rawWidth, ctx.rawHeight, ctx.cfa,
                                              job->referenceColor.baselineWbRggb, tuning, dumpRzslRequested, queueSubmit,
                                              mergeSubmit);
        }
        if (work->awaitDurable) work->awaitDurable();  // outputs follow: the journal must be durable first
        if (startBaseDng) std::exchange(startBaseDng, {})();
        if (stripJpeg && stitched) try {
                stripJpegFrame = stripWideCodes(*stitched);  // before the merged DNG consumes the stitched CFA
                outputAdapter.releaseDngResources();  // per-strip projection buffers: nothing reads them any more
            } catch (const std::exception& e) {
                mergedJpeg.output.outputFd.reset();
                failJpeg(std::string("strip_jpeg_failed: ") + e.what());
                LOGE("MULTIFRAME_STRIP_JPEG_FAIL %s", e.what());
                stripJpegPublished = true;
            }
        // Merge timings feed both horizons (merged DNG and JPEG). Populate
        // here — not inside the merged-DNG gate below — so JPEG-only captures
        // (no merged DNG requested) still report the merge/alignment stages
        // instead of an all-zero block.
        {
            mfStages.baseReadMs = baseReadMs;
            mfStages.initMs = mergeResult->timings.initializeMs;
            mfStages.noiseMs = mergeResult->timings.noiseEstimateMs;
            mfStages.refPrepareMs = mergeResult->timings.referencePrepareMs;
            mfStages.refStatsMs = mergeResult->timings.referenceStatsMs;
            mfStages.companionPrepareMs = mergeResult->timings.companionPrepareMs;
            mfStages.alignMs = mergeResult->timings.alignmentMs;
            mfStages.kernelMs = mergeResult->timings.kernelStatsMs;
            mfStages.robustnessMs = mergeResult->timings.robustnessMs;
            mfStages.accumMs = mergeResult->timings.accumulationMs;
            mfStages.finalizeMs = mergeResult->timings.finalizeMs;
            const auto& t = mergeResult->timings;
            const auto& n = mergeResult->estimatedNoise;
            LOGI(
                "MULTIFRAME_MERGE_TIMING frames=%u noiseMs=%.1f refMs=%.1f prepMs=%.1f alignMs=%.1f "
                "kernelMs=%.1f robustMs=%.1f accumMs=%.1f finalizeMs=%.1f totalMs=%.1f noiseBurst=%d "
                "slope=%g offset=%g arenaImgMB=%.0f arenaBufMB=%.0f",
                mergeResult->frameCount, t.noiseEstimateMs, t.referencePrepareMs + t.referenceStatsMs,
                t.companionPrepareMs, t.alignmentMs, t.kernelStatsMs, t.robustnessMs, t.accumulationMs, t.finalizeMs,
                t.totalMs, mergeResult->noiseEstimated ? 1 : 0,
                .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]),
                .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]),
                double(mergeResult->physicalImageBytes) / (1024.0 * 1024.0),
                double(mergeResult->physicalBufferBytes) / (1024.0 * 1024.0));
            // Wall time versus the GPU-timestamp stages above: chunks = submissions, gpu = summed GPU intervals, wait =
            // host blocked on the fence (GPU work plus queue latency), rec/sub = host recording and queue submit,
            // between = host time outside any submission.
            LOGI("MULTIFRAME_MERGE_WALL chunks=%u wallMs=%.1f chunkWallMs=%.1f gpuMs=%.1f waitMs=%.1f recMs=%.1f "
                 "subMs=%.1f betweenMs=%.1f idleMs=%.1f",
                 t.chunkCount, t.totalMs, t.chunkWallMs, t.chunkGpuMs, t.chunkWaitMs, t.chunkRecordMs, t.chunkSubmitMs,
                 t.totalMs - t.chunkWallMs, t.chunkWaitMs - t.chunkGpuMs);
            mfStages.mergeWallMs = t.totalMs;
            mfStages.mergeGpuMs = t.chunkGpuMs;
            mfStages.mergeWaitMs = t.chunkWaitMs;
            mfStages.frameLoadWaitMs = t.frameLoadWaitMs;
            mfStages.cpuAlignedFrames = job->cpuAlignedFrames;
            mfStages.gpuAlignedFrames = job->gpuAlignedFrames;
            mfStages.initNote = mergeResult->resourcesReused
                                    ? "pipelines warm"
                                    : (mergeResult->pipelineCacheReused ? "pipeline cache reused" : "cold");
        }
        // 1A: the reference RAW stays pinned until prepareRgb consumes it for
        // the sensor-clip OR below. Non-reference frames were released by the
        // run callback; the reference release happens after prepareRgb (or
        // here on early exit paths that skip prepareRgb).
        bool referenceReleased = false;
        auto releaseReference = [&]() {
            if (!dumpRzslRequested && !referenceReleased && job->snapshot &&
                (!job->pinsMayRelease || job->pinsMayRelease())) {
                job->snapshot->release(job->frames[job->referenceIndex].raw.ref.frameId);
                referenceReleased = true;
            }
        };
        auto& workerTrace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
        workerTrace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeComplete,
                           job->referenceMetadata.timestampNs, job->refs[job->referenceIndex].frameId, -1, 0, 0,
                           mergeResult->frameCount,
                           static_cast<int64_t>((mergeResult->physicalImageBytes * 1000ull) / (1024ull * 1024ull)));

        if (!stripMode) try {
            // Projection reads merge-arena output: keep it on the merge queue
            // so no cross-queue handoff is needed (host fence covers readback).
            outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                     mergeSubmit, mergeResult->outputExtent.width, mergeResult->outputExtent.height);
            outputAdapterReady = true;
        } catch (const std::exception& e) {
            LOGE("MULTIFRAME_OUTPUT_INIT_FAIL %s", e.what());
        }

        if (mergedRequested && outputAdapterReady) {
            try {
                const auto projection = projectionFor(*mergeResult);
                const auto projectBegin = std::chrono::steady_clock::now();
                auto mergedPacked = stitched ? std::move(*stitched) : projectMerged(*mergeResult);
                if (!stitched) projectMs = wallMs(projectBegin);
                mergedFrame = makeCaptured(std::move(mergedPacked));
                // DNG BlackLevel/WhiteLevel follow the widened code range.
                for (auto& black : mergedFrame->metadata.blackLevelPhysicalRggb) black *= projection.codeScale;
                mergedFrame->metadata.effectiveWhiteLevel *= projection.codeScale;
                LOGI("MULTIFRAME_DNG_16BIT scale=%.3f white=%.0f source=%s", projection.codeScale,
                     mergedFrame->metadata.effectiveWhiteLevel, projection.sourceIsCfaR32f ? "r32f" : "rgba16f");
                mergedDng.reconstructedGeometry = false;
                // HDR+ Bracketed highlight layer: the merge scaled its output down by outputScaleEv to hold the range the
                // layer adds. The merged DNG lifts it back through BaselineExposure and its recipe's post-gain (the render
                // below does the same); the base DNG is the unscaled reference.
                tuningView.underFrames = tuning.underFrames;
                tuningView.underOutputEv = mergeResult->outputScaleEv;
                if (mergeResult->outputScaleEv > 0.0f) {
                    mergedDng.baselineExposureEV = mergedDng.baselineExposureEV.value_or(0.0f) + mergeResult->outputScaleEv;
                    const float scaledGain = std::min(
                        tonemap::kMaxAePostGain, frozenTonemap.aePostGain * std::exp2(liftEv + mergeResult->outputScaleEv));
                    mergedDng.resolvedRecipe =
                        persistence::resolvedRecipe(work->frozenTonemap, scaledGain, work->filmEnabled, work->filmLook);
                    LOGI("MULTIFRAME_UNDER_LAYER frames=%u outputScale=-%.2fEV", tuning.underFrames, mergeResult->outputScaleEv);
                }
                // HDR+ Quality is an exposure-weighted mean on the raw grid; Rexture (per-pixel weights) has no
                // closed-form noise, keep the reference profile there.
                if (tuning.mergeAlgorithm != kMergeAlgorithmRexture && job->metadata.size() == job->frames.size()) {
                    mergedDng.noiseVarianceScale = mergedNoiseVarianceScale(
                        job->metadata, job->referenceIndex, tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusBracketed);
                    if (mergeResult->outputScaleEv > 0.0f) {
                        // The data are scaled by s: variance S x + O becomes s S y + s^2 O.
                        const double s = std::exp2(-double(mergeResult->outputScaleEv));
                        (*mergedDng.noiseVarianceScale)[0] *= s;
                        (*mergedDng.noiseVarianceScale)[1] *= s * s;
                    }
                    LOGI("MULTIFRAME_DNG_NOISE shot=%.4f read=%.4f", (*mergedDng.noiseVarianceScale)[0],
                         (*mergedDng.noiseVarianceScale)[1]);
                }
                {
                    // Core merge/alignment stages were populated right after
                    // coordinator.run() (shared by both horizons); only the
                    // DNG-horizon projection time attaches here.
                    mfStages.baseReadMs = baseReadMs;
                    mfStages.projectMs = projectMs;
                    const std::string filmBlock = (work->filmEnabled && !mergedJpeg.output.filmDescription.empty())
                                                      ? mergedJpeg.output.filmDescription
                                                      : "";
                    mergedDng.imageDescription =
                        buildExifHeader(job->referenceMetadata.flashMode == 2 /* TORCH */, flashStrobeFired(job->referenceMetadata)) +
                        buildParametersBlock(tuningView, outputInfo, toneUi, filmBlock, work->filmEnabled,
                                             mergeResult->frameCount, mergeResult->outputExtent.width,
                                             mergeResult->outputExtent.height) +
                        buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                              static_cast<std::uint32_t>(job->frames.size()),
                                              tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase) +
                        "\nTIMINGS (through CFA projection): " +
                        rawrcam::encoding::jpeg::formatMs1(
                            dngSubtotalMs(baseReadMs, mfStages.multiframeTotalMs(), projectMs)) +
                        " ms\n" + formatMultiframeTimings(mfStages, baseFrameMode) +
                        formatOutputProjection(baseReadMs, projectMs) +
                        "\n(Processing subtotal excludes capture, queue, burst save/load and output encoding/write.)\n" +
                        (work->acceptedAt != std::chrono::steady_clock::time_point{}
                             ? "Elapsed since capture accepted (before DNG encoding/write): " +
                                   rawrcam::encoding::jpeg::formatMs1(wallMs(work->acceptedAt)) + " ms\n"
                             : "");
                }
                auto context = std::move(mergedDng);
                rawrcam::capture::persistence::attachFrameRecipes(context, *mergedFrame);
                mergedStarted = mergedWriter.start(mergedFrame, std::move(context));
                if (!mergedStarted) {
                    failDng(mergedDisplayName, "merged_dng_start_rejected");
                    mergedPublished = true;
                }
            } catch (const std::exception& e) {
                mergedDng.outputFd.reset();
                failDng(mergedDisplayName, std::string("merged_projection_failed: ") + e.what());
                mergedPublished = true;
            }
        } else if (mergedRequested) {
            mergedDng.outputFd.reset();
            failDng(mergedDisplayName, "merged_projection_unavailable");
            mergedPublished = true;
        }

        // Keep only the packed merged CFA + clip mask for multiframe JPEG, so merge
        // scratch can be released before the demosaic/render allocations. The
        // JPEG path demosaics the merged mosaic with the still Dual demosaicer:
        // the merge's own per-channel reconstruction is softer on fine texture.
        // DNG stays CFA (host copy in mergedFrame already done by
        // projectMerged/copyMapped). A prepare failure must only fail JPEG: the
        // DNG writer already holds a valid host copy, so never let it reach the
        // outer catch (which would mark the DNG as merge_failed).
        bool rgbPrepareFailed = false;
        bool sensorClipOrApplied = false;
        if (jpegRequested && outputAdapterReady) {
            try {
                const auto lsc = rawrcam::develop::highlight::LensShadingMapSnapshot::fromMetadata(
                    job->referenceMetadata, mergedJpeg.develop.lensShadingCorrectionEnabled);
                {
                    const auto& g = job->referenceMetadata.lensShadingMap;
                    float lo = 0.0f, hi = 0.0f;
                    std::size_t bad = 0, finite = 0;
                    for (const float v : g) {
                        if (!std::isfinite(v)) {
                            ++bad;
                            continue;
                        }
                        lo = (finite == 0 || v < lo) ? v : lo;
                        hi = (finite == 0 || v > hi) ? v : hi;
                        ++finite;
                    }
                    LOGI("MULTIFRAME_LSC_MAP enabled=%d map=%ux%u values=%zu min=%.3f max=%.3f nonfinite=%zu used=%d",
                         mergedJpeg.develop.lensShadingCorrectionEnabled ? 1 : 0, job->referenceMetadata.lensShadingMapWidth,
                         job->referenceMetadata.lensShadingMapHeight, g.size(), lo, hi, bad, lsc.valid() ? 1 : 0);
                }
                outputAdapter.releaseDngResources();
                // 1A sensor OR: reference RAW (R16U, pre-LSC/WB) supplies
                // per-phase truth that merge dilution can hide. Applied only
                // when reference geometry matches the merged grid (scale 1x);
                // otherwise the adapter keeps derived-only behavior.
                rawr::raw_multiframe_output::SensorClipParams sensorClip{};
                // HDR+ Bracketed highlight layer: no reference clip mask (below), but the adapter still needs the CFA.
                if (mergeResult->outputScaleEv > 0.0f) {
                    sensorClip.cfa = ctx.cfa;
                    sensorClip.cfaWithoutClip = true;
                }
                // With a highlight layer (outputScaleEv > 0) the pixels the reference clipped hold real data from the under
                // frames, so the reference's clip mask would send them through highlight reconstruction: the merged data's own
                // clip state is right instead (the output is scaled so the under frames' clip point lands at white).
                if (job->referenceIndex < job->frames.size() &&
                    job->frames[job->referenceIndex].raw.view != VK_NULL_HANDLE && !(mergeResult->outputScaleEv > 0.0f)) {
                    sensorClip.refRawView = job->frames[job->referenceIndex].raw.view;
                    sensorClip.refWidth = ctx.rawWidth;
                    sensorClip.refHeight = ctx.rawHeight;
                    sensorClip.cfa = ctx.cfa;
                    sensorClip.blackByPhase = job->referenceMetadata.blackLevelPhysicalRggb;
                    sensorClip.whiteLevel = job->referenceMetadata.effectiveWhiteLevel;
                    sensorClip.clipThreshold = 0.995f;
                }
                const auto rgbPrepBegin = std::chrono::steady_clock::now();
                if (nativeRgb) {
                    // Rexture's red / blue between their own CFA sites alias into broad false-colour bands on fine
                    // texture; prepareRgb takes their smooth colour from the sites (see SiteChromaParams).
                    const auto wb = rawrcam::color::collapseRggbToRgb(job->referenceColor.baselineWbRggb);
                    rawr::raw_multiframe_output::SiteChromaParams siteChroma{};
                    siteChroma.enabled = wb[1] > 0.0f;
                    siteChroma.cfa = ctx.cfa;
                    siteChroma.whiteBalanceR = siteChroma.enabled ? wb[0] / wb[1] : 1.0f;
                    siteChroma.whiteBalanceB = siteChroma.enabled ? wb[2] / wb[1] : 1.0f;
                    if (mergeResult->noiseEstimated) {   // merged noise: burst fit / frames, as the multiframe chroma denoise
                        const float frames = mergeResult->effectiveFrames > 0.0f
                                                 ? std::max(mergeResult->effectiveFrames, 1.0f)
                                                 : float(std::max<std::uint32_t>(mergeResult->frameCount, 1u));
                        const auto& n = mergeResult->estimatedNoise;
                        siteChroma.noiseSlope =
                            .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
                        siteChroma.noiseOffset =
                            .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / frames;
                    }
                    outputAdapter.prepareRgb(mergeResult->outputView, lsc.width, lsc.height, lsc.gains, sensorClip,
                                             siteChroma);
                } else
                    outputAdapter.preparePackedCfa(mergeResult->outputView, lsc.width, lsc.height, lsc.gains, sensorClip);
                rgbPrepMs = wallMs(rgbPrepBegin);
                sensorClipOrApplied = outputAdapter.sensorClipOrApplied();
                LOGI("MULTIFRAME_SENSOR_CLIP applied=%d ref=%ux%u out=%ux%u", sensorClipOrApplied ? 1 : 0,
                     sensorClip.refWidth, sensorClip.refHeight, mergeResult->outputExtent.width,
                     mergeResult->outputExtent.height);
            } catch (const std::exception& e) {
                LOGE("MULTIFRAME_RGB_PREPARE_FAIL %s (DNG unaffected)", e.what());
                rgbPrepareFailed = true;
            }
            // Reference pin held for the sensor OR above; release now that
            // prepareRgb has fence-waited the merged+raw reads.
            releaseReference();
        } else {
            outputAdapter.reset();
            outputAdapterReady = false;
            releaseReference();
        }
        {
            // ORDERING: prepareRgb above synchronously copies linear_output
            // (fence-waited inside prepareRgb) before releaseScratch below
            // destroys the merge arena. Do not swap: the merge output view
            // must be consumed before the arena is released (UAF otherwise).
            const long pages = sysconf(_SC_PHYS_PAGES);
            const long pageSize = sysconf(_SC_PAGESIZE);
            const unsigned long long totalRam =
                (pages > 0 && pageSize > 0)
                    ? static_cast<unsigned long long>(pages) * static_cast<unsigned long long>(pageSize)
                    : 0ull;
            // Retain only what the next burst can use without starving the
            // still render that follows this one. The old freeram test ignores
            // reclaimable cache and would keep a multi-GiB 50 MP arena next to
            // the JPEG render. Arena bytes are the merge run's own report.
            constexpr std::uint64_t kMaxRetainedArenaBytes = 1536ull * 1024u * 1024u;
            constexpr std::uint64_t kRetainHeadroomBytes = 4ull * 1024u * 1024u * 1024u;
            const std::uint64_t arenaBytes = mergeResult->physicalImageBytes + mergeResult->physicalBufferBytes;
            const std::uint64_t availRam = readMemAvailableBytes();
            const bool retainArena = totalRam >= 12ull * 1024ull * 1024ull * 1024ull &&
                                     arenaBytes <= kMaxRetainedArenaBytes &&
                                     availRam >= arenaBytes + kRetainHeadroomBytes;
            LOGI("MULTIFRAME_ARENA retain=%d totalRamGB=%.1f availMB=%.0f arenaMB=%.0f", retainArena ? 1 : 0,
                 double(totalRam) / (1024.0 * 1024.0 * 1024.0), double(availRam) / (1024.0 * 1024.0),
                 double(arenaBytes) / (1024.0 * 1024.0));
            if (!retainArena || stripJpeg) coordinator.releaseScratch();
        }

        if (jpegRequested) {
            // Declared outside try so the catch below can release mapped
            // pixels after a worker exception (persistent-engine poison).
            develop::rendered::StillImageRenderer localRendered(ctx.filesDir);
            // Per capture, like the single-frame still demosaicers. VNG4 alone
            // has no merged-CFA entry point and falls back to RCD+VNG4.
            // (Possibly configured and prewarmed during the merge; destroyed at the end of this block as before.)
            joinDemosaicPrewarm();  // the build never runs beside the demosaic itself
            if (mergeResult && (mergeResult->outputExtent.width != ctx.rawWidth ||
                                mergeResult->outputExtent.height != ctx.rawHeight)) {
                // Prewarmed for the raw size; a merge at another size configures its own demosaicer.
                mergedAmazeSlot.reset();
                mergedDualSlot.reset();
                mergedRcdSlot.reset();
                demosaicPrewarmMs = -1.0;
            }
            if (!mergedAmazeSlot) mergedAmazeSlot.emplace();
            if (!mergedDualSlot) mergedDualSlot.emplace();
            if (!mergedRcdSlot) mergedRcdSlot.emplace();
            auto& mergedAmaze = *mergedAmazeSlot;
            auto& mergedDual = *mergedDualSlot;
            auto& mergedRcd = *mergedRcdSlot;
            struct ReleaseDemosaicers {
                std::function<void()> release;
                ~ReleaseDemosaicers() { release(); }
            } releaseDemosaicers{[&] {
                mergedAmazeSlot.reset();
                mergedDualSlot.reset();
                mergedRcdSlot.reset();
            }};
            develop::rendered::StillImageRenderer& rendered =
                ctx.persistentEngine ? ctx.renderedStill : localRendered;
            try {
                if (!job->referenceMetadata.cameraContext) {
                    throw std::runtime_error("missing_camera_context");
                }
                const auto& camera = *job->referenceMetadata.cameraContext;
                const uint32_t turns = rawrcam::geometry::presentationQuarterTurns(
                    camera.geometry.sensorOrientationDegrees, mergedJpeg.output.deviceRotationDegrees);
                mergedJpeg.output.exifOrientation = turns == 1u ? 6u : (turns == 2u ? 3u : (turns == 3u ? 8u : 1u));
                mergedJpeg.output.exposureTimeNs = job->referenceMetadata.exposureTimeNs;
                if (job->referenceMetadata.flashState >= 0)
                    mergedJpeg.output.exifFlash = flashStrobeFired(job->referenceMetadata) ? 1 : 0;
                mergedJpeg.output.sensitivity = job->referenceMetadata.sensitivity;
                mergedJpeg.output.aperture = job->referenceMetadata.aperture;
                mergedJpeg.output.focalLengthMm = job->referenceMetadata.focalLengthMm;
                mergedJpeg.output.digitalZoomRatio = rawrcam::encoding::jpeg::captureDigitalZoomRatio(
                    camera.geometry.activeArray, job->referenceMetadata.scalerCropRegion);
                mergedJpeg.output.captureSensorSizeMm = camera.sensorPhysicalSizeMm;
                mergedJpeg.output.captureLensFacing = camera.lensFacing;
                const auto widestAperture = rawrcam::encoding::widestLensAperture(camera.availableApertures);
                mergedJpeg.output.captureLensOptics =
                    rawrcam::encoding::lensIdentityOptics(camera.availableFocalLengthsMm, widestAperture);
                mergedJpeg.output.lensSpecification =
                    rawrcam::encoding::lensSpecification(camera.availableFocalLengthsMm, widestAperture);
                mergedJpeg.output.maxApertureValue = rawrcam::encoding::lensApertureValue(widestAperture);
                if (rgbPrepareFailed) {
                    throw std::runtime_error("merged_rgb_prepare_failed");
                }
                if (outputAdapter.rgbImage() == VK_NULL_HANDLE || outputAdapter.clipView() == VK_NULL_HANDLE) {
                    throw std::runtime_error("merged_cfa_unavailable");
                }
                const std::uint32_t mergedW = mergeResult->outputExtent.width;
                const std::uint32_t mergedH = mergeResult->outputExtent.height;
                const auto demosaicBegin = std::chrono::steady_clock::now();
                const auto geometry = develop::StillDemosaicGeometry::SensorNative;
                VkQueue demosaicQueue = useMfQueue ? mfQueue : VK_NULL_HANDLE;
                std::mutex* demosaicMutex = useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr;
                std::optional<develop::demosaic::StillCompletion> demosaicDone;
                VkImage demosaicedImage = VK_NULL_HANDLE;
                VkImageView demosaicedView = VK_NULL_HANDLE;
                auto runDemosaic = [&](auto& processor, auto&& start) {
                    if (!start()) throw std::runtime_error("merged_demosaic_start_rejected");
                    while (!(demosaicDone = processor.pollCompletion())) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                    if (!demosaicDone->success)
                        throw std::runtime_error("merged_demosaic_failed: " + demosaicDone->error);
                    processor.releaseWorkspaceKeepOutput();
                    demosaicedImage = processor.outputImage();
                    demosaicedView = processor.outputView();
                };
                const auto algorithm = mergedJpeg.develop.demosaicAlgorithm;
                if (nativeRgb) {
                    // The merged RGB (LSC applied, clamped) is already the render input.
                    demosaicDone.emplace();
                    demosaicDone->success = true;
                    demosaicedImage = outputAdapter.rgbImage();
                    demosaicedView = outputAdapter.rgbView();
                    outputInfo.demosaicLabel = "none (Rexture merged RGB)";
                    outputInfo.dualLabel = "n/a";
                } else if (algorithm == develop::DemosaicAlgorithm::Amaze) {
                    if (!mergedAmaze.configured())
                        mergedAmaze.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration,
                                          camera.cameraId, mergedW, mergedH, ctx.cfa, geometry, demosaicQueue,
                                          demosaicMutex, /*externalPackedInput=*/true);
                    runDemosaic(mergedAmaze, [&] {
                        return mergedAmaze.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                         job->referenceColor.baselineWbRggb, requestId,
                                                         job->referenceMetadata.timestampNs);
                    });
                    outputInfo.demosaicLabel = "AMaZE (merged CFA)";
                    outputInfo.dualLabel = "n/a";
                } else if (algorithm == develop::DemosaicAlgorithm::Rcd) {
                    if (!mergedRcd.configured())
                        mergedRcd.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                        mergedW, mergedH, ctx.cfa,
                                        develop::demosaic::rcd::RcdStillInputMode::SharedHighlightPacked, geometry,
                                        demosaicQueue, demosaicMutex, /*externalPackedInput=*/true);
                    runDemosaic(mergedRcd, [&] {
                        return mergedRcd.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                             requestId, job->referenceMetadata.timestampNs);
                    });
                    outputInfo.demosaicLabel = "RCD (merged CFA)";
                    outputInfo.dualLabel = "n/a";
                } else {
                    const bool amazePrimary = algorithm == develop::DemosaicAlgorithm::DualAmazeVng4;
                    if (!mergedDual.configured())
                        mergedDual.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                         mergedW, mergedH, ctx.cfa, mergedJpeg.develop.dualAutoContrast,
                                         mergedJpeg.develop.dualContrastPercent,
                                         mergedJpeg.develop.pipelineDiagnosticsEnabled, geometry, demosaicQueue,
                                         demosaicMutex, /*externalPackedInput=*/true,
                                         amazePrimary ? ::dual::Primary::Amaze : ::dual::Primary::Rcd);
                    runDemosaic(mergedDual, [&] {
                        return mergedDual.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                              requestId, job->referenceMetadata.timestampNs,
                                                              job->referenceColor.baselineWbRggb);
                    });
                    outputInfo.demosaicLabel = std::string(mergedDual.algorithmName()) + " (merged CFA)";
                    outputInfo.dualLabel =
                        mergedJpeg.develop.dualAutoContrast
                            ? std::string("auto")
                            : rawrcam::encoding::jpeg::formatMs1(mergedJpeg.develop.dualContrastPercent) + "%";
                }
                const double demosaicMs = wallMs(demosaicBegin);
                VkImage clipStateImage = outputAdapter.clipImage();
                VkImageView clipStateView = outputAdapter.clipView();
                if (demosaicedImage == VK_NULL_HANDLE || demosaicedView == VK_NULL_HANDLE ||
                    clipStateView == VK_NULL_HANDLE) {
                    throw std::runtime_error("merged_demosaic_output_unavailable");
                }
                LOGI("MULTIFRAME_JPEG_INPUT mode=merged_cfa demosaic=%s requestId=%llu raw=%ux%u setupMs=%.1f demosaicMs=%.1f",
                     outputInfo.demosaicLabel.c_str(), static_cast<unsigned long long>(requestId), mergedW, mergedH,
                     demosaicDone->setupMs, demosaicMs);

                const rawrcam::color::math::Vec3 whiteBalanceRgb =
                    rawrcam::color::collapseRggbToRgb(job->referenceColor.baselineWbRggb);
                RenderedStillContext renderedContext{};
                if (job->referenceMetadata.cameraContext)
                    renderedContext.dcpProfile = job->referenceMetadata.cameraContext->dcpProfile;
                renderedContext.dcpWeight1 = job->referenceColor.calibrationWeight1;
                renderedContext.requestId = requestId;
                renderedContext.timestampNs = job->referenceMetadata.timestampNs;
                renderedContext.width = mergeResult->outputExtent.width;
                renderedContext.height = mergeResult->outputExtent.height;
                renderedContext.presentationQuarterTurns = turns;
                renderedContext.whiteBalanceRgb = whiteBalanceRgb;
                renderedContext.cameraToWorkingColumnMajor =
                    rawrcam::color::math::cameraToWorkingColumnMajor(job->referenceColor.cameraToLinearSrgbRowMajor);
                renderedContext.tonemapParams = frozenTonemap;
                // The merged CFA was scaled down to hold the highlight layer's range: the render lifts it back.
                if (mergeResult->outputScaleEv > 0.0f) {
                    renderedContext.tonemapParams.aePostGain = std::min(
                        tonemap::kMaxAePostGain, frozenTonemap.aePostGain * std::exp2(mergeResult->outputScaleEv));
                    // ... and its extra highlight range is rolled off under display white (tonemap.comp), not clipped at it.
                    renderedContext.tonemapParams.highlightShoulderEv = mergeResult->outputScaleEv;
                }
                // Film state rides the merge job (same shutter-time snapshot
                // semantics as single-frame): full look + sensor matrix.
                renderedContext.filmEnabled = work->filmEnabled;
                renderedContext.filmTiled = uint64_t(renderedContext.width) * renderedContext.height >= 12000000u &&
                                            (!work->filmLook.grainEnabled || work->filmLook.grainModel != 2);
                renderedContext.filmLook = work->filmLook;
                // Bracket lift is exposure normalization, not a creative film lift (uncapped).
                renderedContext.filmLook.filmExposureEv += liftEv;
                renderedContext.sensorToLinearSrgb = job->referenceColor.cameraToLinearSrgbRowMajor;
                develop::applyDevelopSettings(renderedContext, mergedJpeg.develop);
                // The single-frame denoisers (Image > Denoise: wavelet) never
                // runs here; Kotlin resolves them off and native
                // enforces it. The multiframe Chroma Denoise toggle instead runs
                // the profiled wavelet chroma-only (forceY 0: luma untouched) on
                // the merged image, with the burst-fitted green noise divided by
                // the merged frame count (the merged noise level). A larger
                // assumed noise makes the wavelet's per-band thresholds erase
                // texture, so the single-frame profile is never used.
                renderedContext.denoiseStrength = 0.0f;
                outputInfo.chromaDenoiseLabel = "off";
                if (mergedJpeg.develop.multiframeChromaDenoise) {
                    const auto& n = mergeResult->estimatedNoise;
                    // HDR+ Quality reports the frames' worth of averaging the merged image got: frames gated out of moving
                    // tiles do not lower the noise there. Rexture divides by the burst, but at most by
                    // kRextureChromaModelFrames: its grain evening (rx_even) already holds the merged colour noise at one
                    // level from about 4 frames on (a 12-frame burst left as much as a 4-frame one), so dividing by the
                    // whole burst weakened this denoise 3x from 4 to 12 frames and 12-frame shots kept 2.6x the colour
                    // noise of 4-frame ones. Capped, 8 and 12 frames come out as clean as 4 and keep more colour detail;
                    // 2 and 4 frames are unchanged. (Ed's #170)
                    constexpr std::uint32_t kRextureChromaModelFrames = 4u;
                    const float frames =
                        mergeResult->effectiveFrames > 0.0f
                            ? std::max(mergeResult->effectiveFrames, 1.0f)
                            : float(std::clamp<std::uint32_t>(mergeResult->frameCount, 1u, kRextureChromaModelFrames));
                    // Rawr 17U fork: the fit is in the reference's units; a scaled output (s) has variance s a y + s^2 b.
                    const float outScale = std::exp2(-mergeResult->outputScaleEv);
                    const float a = .5f * (n.slopeBySite[1] + n.slopeBySite[2]) / frames * outScale;
                    const float b = .5f * (n.offsetBySite[1] + n.offsetBySite[2]) / frames * outScale * outScale;
                    if (mergeResult->noiseEstimated && std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f) {
                        renderedContext.denoiseStrength = 1.0f;
                        renderedContext.denoiseDetail = 1.0f;
                        renderedContext.denoiseForceY = 0.0f;
                        // 5 wavelet scales (about 1 to 32 px), not 7: the 64 and 128 px scales cost about half the denoise
                        // (12 MP on the Mac: 142 -> 69 ms) and change nothing visible on 2-4 frame ISO 700-1300 bursts (large
                        // flat areas 2-5 % more colour variation, chart noise within 3 %, colour kept and edges slightly better).
                        renderedContext.denoiseMaxScale = 5;
                        // Colour axes of the white-balanced image on an exact VST: darktable's rows (built for
                        // white-balanced input) on this pre-WB image left pre-WB grey alone, magenta / green after
                        // white balance, so with luma untouched that noise survived at every scale as blotches.
                        renderedContext.denoiseWbColourAxes = true;
                        // Colour thresholds from the noise (k x band noise) with the garrote shrink, not darktable's
                        // BayesShrink: that takes the signal from the whole tile, ~0 in a mostly neutral tile, so every
                        // colour detail went (small coloured objects kept 7-45% of their colour) whatever the force.
                        // k 0.75 on synthetic 7-frame Rexture noise, deep / dark / mid grey (tmp/crush/tradeoff.py):
                        // colour noise left 7 / 6 / 5% (shipping 13 / 11 / 9%), at the 32 px blotch scale 4 / 3 / 3%
                        // (36 / 11 / 6%); object colour kept 29-64 / 39-83 / 43-92% (17-30 / 8-33 / 7-45%); edge bleed
                        // as without denoise.
                        renderedContext.denoiseNoiseThresholdUv = 0.75f;
                        renderedContext.denoiseGarrote = true;
                        // The merged image reaching the render carries lens shading (prepareRgb / preparePackedCfa apply
                        // renderedContext.lensShading): a corner with gain g holds g to g^2 times the noise variance the
                        // burst model gives, and was left blotchy. Scale the model by the gain.
                        renderedContext.denoiseShadingAware = true;
                        renderedContext.denoiseEdgeK = 0.2f;
                        renderedContext.denoiseNoiseA = a;
                        renderedContext.denoiseNoiseB = b;
                        outputInfo.chromaDenoiseLabel =
                            "wavelet chroma (burst noise / " + std::to_string(frames) + ")";
                    } else {
                        outputInfo.chromaDenoiseLabel = "skipped (no burst noise fit)";
                    }
                }
                renderedContext.multiframeSensorClipOrApplied = sensorClipOrApplied;
                renderedContext.clipFromMultiframe = true;
                renderedContext.diagnosticsEnabled = mergedJpeg.develop.pipelineDiagnosticsEnabled;
                renderedContext.cfaPattern = camera.rawPreviewCfa;
                renderedContext.lensShading = develop::highlight::LensShadingMapSnapshot::fromMetadata(
                    job->referenceMetadata, mergedJpeg.develop.lensShadingCorrectionEnabled);
                // Lens profile calibration scaled to the merge output (Camera2's
                // pixel-array model doesn't fit merged or super-resolved grids).
                if (capture::applyProfileLensDistortion(renderedContext, *job->referenceMetadata.cameraContext,
                                                        renderedContext.width, renderedContext.height,
                                                        mergedJpeg.develop.distortionCorrectionEnabled) &&
                    renderedContext.distortionCorrectionEnabled)
                    LOGI("DISTORTION_CORRECTION_APPLY model=rational source=profile merged=%ux%u",
                         renderedContext.width, renderedContext.height);
                renderedContext.ultraHdrEnabled = mergedJpeg.output.ultraHdr.enabled;
                const auto& uh = mergedJpeg.output.ultraHdr;
                renderedContext.gainmapParams = uh.toGainmapParams();
                const auto& crop = job->referenceMetadata.cameraContext;
                // Fit the same pixels the JPEG writer will encode. Diagnostics sample the original wide map.
                const bool cropEdges = crop && (crop->cropLeft || crop->cropRight || crop->cropTop || crop->cropBottom);
                const uint64_t pixels = uint64_t(renderedContext.width) * renderedContext.height;
                if (tuning.mergeAlgorithm == kMergeAlgorithmRexture && uh.enabled && uh.fullResMap &&
                    uh.gamma == 1.f && uh.gainMapMinLog2 == 0.f && uh.gainMapMaxLog2 > 0.f &&
                    uh.offsetSdr > 0.f && uh.offsetHdr > 0.f &&
                    !cropEdges && !renderedContext.diagnosticsEnabled && pixels <= 13'000'000)
                    renderedContext.gainMapFitParams = uh;
                // HDR gainmap input is camera RGB: same calibrated matrix the
                // tonemap/film path uses (never the AP1->sRGB default).
                renderedContext.gainmapCstRowMajor = job->referenceColor.cameraToLinearSrgbRowMajor;
                renderedContext.hasGainmapCst = true;
                // Scene-exposure match (see SingleFrameCoordinator): the SDR
                // base contains the capture exposure gain, the HDR tap does
                // not. frozenTonemap carries aePostGain + exposureEV for the
                // tonemap path; the film path mirrors its folded EV.
                if (renderedContext.filmEnabled) {
                    renderedContext.gainmapParams.hdrExposure =
                        std::exp2(rawrcam::color::filmExposureEv(renderedContext.filmLook, frozenTonemap.aePostGain));
                } else {
                    renderedContext.gainmapParams.hdrExposure =
                        std::max(frozenTonemap.aePostGain, 1.0e-6f) * std::exp2(frozenTonemap.exposureEV);
                }
                // Persistent-engine toggle (Settings > Experimental > Persistent
                // Engine): member reuse across captures vs. a function-local
                // with today's per-capture lifecycle, bit-for-bit. On the
                // persistent path release pixels only so cached engines
                // survive; reset() would recompile the gainmap compute
                // pipeline every shot. reset() still self-heals leaked
                // busy/completion state on the per-capture path.
                LOGI("MULTIFRAME_RENDER_ENGINE mode=%s", ctx.persistentEngine ? "persistent" : "per-capture");
                if (ctx.persistentEngine) {
                    rendered.releasePixels();
                } else {
                    rendered.reset();
                }
                rendered.setAssetManager(ctx.assetManager);
                // Still chain on the multiframe queue when present: the film
                // render alone holds the GPU ~500ms, which would stall every
                // preview submit behind it in queue0's FIFO. Same family, so
                // no ownership transfers; CPU fence-waits already order the
                // demosaic -> render handoff across queues.
                if (!rendered.start(ctx.vulkan, ctx.queue0Mutex, renderedContext, demosaicedImage, demosaicedView,
                                    clipStateImage, clipStateView, useMfQueue ? mfQueue : VK_NULL_HANDLE,
                                    useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr)) {
                    throw std::runtime_error("merged_render_start_rejected");
                }
                std::optional<RenderedStillCompletion> renderedDone;
                while (!renderedDone) {
                    renderedDone = rendered.pollCompletion();
                    if (!renderedDone) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }
                if (renderedDone->filmFallbackMemory) {
                    persistence::markFilmFallback(persistence::jobPath(ctx.filesDir, baseDisplayName));
                    mergedJpeg.output.outputFd.reset();
                    JpegWriteCompletion fallback{};
                    fallback.requestId = requestId;
                    fallback.displayName = jpegDisplayName;
                    fallback.error = "film_memory_saved_as_dng";
                    fallback.filmFallbackMemory = true;
                    publishJpeg(fallback);
                    jpegPublished = true;
                    rendered.releasePixels();
                } else {
                    if (!renderedDone->success) {
                        throw std::runtime_error(renderedDone->error);
                    }
                    mergedJpeg.output.colorProcessingMs = renderedDone->colorProcessingMs;
                    mergedJpeg.output.highlightReconstructionMs = renderedDone->highlightReconstructionMs;
                    mergedJpeg.output.refinementMs = renderedDone->refinementMs;
                    mergedJpeg.output.tonemapMs = renderedDone->tonemapMs;
                    mergedJpeg.output.denoiseMs = renderedDone->denoiseMs;
                    mergedJpeg.output.gainmapMs = renderedDone->gainmapMs;
                    mergedJpeg.output.postTailMs = renderedDone->postTailMs;
                    mergedJpeg.output.captureSharpenMs = renderedDone->captureSharpenMs;
                    mergedJpeg.output.highlightStage = renderedDone->highlightStage;
                    mergedJpeg.output.defringeEnabled = renderedDone->defringeEnabled;
                    mergedJpeg.output.renderSetupMs = renderedDone->renderSetupMs;
                    mergedJpeg.output.renderEngineBuildMs = renderedDone->engineBuildMs;
                    mergedJpeg.output.demosaicSetupMs = demosaicDone->setupMs;
                    mergedJpeg.output.queueGapsMs = renderedDone->queueGapsMs;
                    mergedJpeg.output.readbackMs = renderedDone->readbackMs;
                    mergedJpeg.output.filmRendered = renderedDone->filmRendered;
                    mergedJpeg.output.filmFallbackMemory = renderedDone->filmFallbackMemory;
                    // Demosaic covers the CFA packing and the merged-CFA demosaic.
                    mergedJpeg.output.demosaicMs = rgbPrepMs + demosaicMs;
                    mergedJpeg.output.renderTotalMs = mergedJpeg.output.demosaicMs + renderedDone->totalMs;
                    // The JPEG description is what gallery apps (e.g. Google Photos)
                    // show. Assembled here — after render — so the film block
                    // reflects what actually rendered rather than what was
                    // requested: film can fall back to tonemap (RAM gate, record
                    // fault) after the intent was frozen. The writer appends the
                    // unified TIMINGS section post-encode. (The merged DNG keeps
                    // the shutter-time intent: it is written before render runs.)
                    {
                        const bool filmActual =
                            mergedJpeg.output.filmRendered && !mergedJpeg.output.filmDescription.empty();
                        const std::string filmBlock = filmActual ? mergedJpeg.output.filmDescription : "";
                        mergedJpeg.output.imageDescription =
                            buildExifHeader(job->referenceMetadata.flashMode == 2 /* TORCH */, flashStrobeFired(job->referenceMetadata)) +
                            buildParametersBlock(tuningView, outputInfo, toneUi, filmBlock, filmActual,
                                                 mergeResult->frameCount, mergeResult->outputExtent.width,
                                                 mergeResult->outputExtent.height) +
                            buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                                  static_cast<std::uint32_t>(job->frames.size()),
                                                  tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase);
                        // mergeResult is engaged here (a run failure jumps to the
                        // outer catch); guard anyway so a future early-exit path
                        // can never emit an all-zero multiframe block.
                        mergedJpeg.output.hasMultiframeTimings = mergeResult.has_value();
                        mergedJpeg.output.multiframeTimingsBlock = formatMultiframeTimings(mfStages, baseFrameMode) +
                                                                   formatJournalTimings(work->journalTimings) +
                                                                   formatLoadSummary(*job) +
                                                                   formatDemosaicPrewarm(demosaicPrewarmMs);
                        mergedJpeg.output.multiframeTotalMs = mfStages.multiframeTotalMs();
                        mergedJpeg.output.mfBaseReadMs = baseReadMs;
                        mergedJpeg.output.mfProjectMs = projectMs;
                        mergedJpeg.output.mfRgbPrepMs = rgbPrepMs;
                        mergedJpeg.output.mfDirectRgb = nativeRgb;
                        mergedJpeg.output.acceptedAt = work->acceptedAt;
                    }
                    JpegCaptureWriter jpegWriter;
                    auto jpegContext = std::move(mergedJpeg);
                    jpegContext.output.appliedLensShadingCorrection = jpegContext.develop.lensShadingCorrectionEnabled;
                    jpegContext.output.appliedFccSteps = jpegContext.develop.fccSteps;
                    const bool mfUltraHdr = jpegContext.output.ultraHdr.enabled && rendered.gainmapPixelData() &&
                                            rendered.gainmapPixelBytes() > 0;
                    bool mfWriterAccepted = false;
                    // Padded raw edges: the merge and render ran on the whole
                    // frame; drop them from the JPEG like a single still does.
                    std::uint32_t cropL = 0, cropT = 0, cropR = 0, cropB = 0;
                    if (const auto& cc = job->referenceMetadata.cameraContext) {
                        cropL = cc->cropLeft;
                        cropT = cc->cropTop;
                        cropR = cc->cropRight;
                        cropB = cc->cropBottom;
                    }
                    const auto keptMain = keepRgba8Edges(rendered.pixelData(), rendered.pixelBytes(),
                                                         renderedDone->width, renderedDone->height, ctx.rawWidth,
                                                         ctx.rawHeight, cropL, cropT, cropR, cropB);
                    if (keptMain.cropped)
                        LOGI("MULTIFRAME_EDGE_CROP requestId=%llu jpeg=%ux%u kept=%ux%u left=%u top=%u right=%u bottom=%u",
                             static_cast<unsigned long long>(requestId), renderedDone->width, renderedDone->height,
                             keptMain.width, keptMain.height, cropL, cropT, cropR, cropB);
                    // Declared here, not in the branch: the writer encodes
                    // after start() returns, so kept storage must outlive it.
                    const auto keptMap = mfUltraHdr ? keepRgba8Edges(rendered.gainmapPixelData(),
                                                                     rendered.gainmapPixelBytes(), rendered.gainmapWidth(),
                                                                     rendered.gainmapHeight(), ctx.rawWidth,
                                                                     ctx.rawHeight, cropL, cropT, cropR, cropB)
                                                    : KeptRgba8{};
                    if (mfUltraHdr) {
                        jpegContext.output.fittedGainMap = renderedDone->fittedGainMap;
                        mfWriterAccepted = jpegWriter.startUltraHdr(
                            requestId, keptMain.data, keptMain.bytes, keptMain.width, keptMain.height, keptMap.data,
                            keptMap.bytes, keptMap.width, keptMap.height, std::move(jpegContext.output));
                    } else {
                        if (jpegContext.output.ultraHdr.enabled)
                            LOGI("ULTRAHDR_MAP_MISSING requestId=%llu fallback=legacy_jpeg",
                                 static_cast<unsigned long long>(requestId));
                        mfWriterAccepted = jpegWriter.start(requestId, keptMain.data, keptMain.bytes, keptMain.width,
                                                            keptMain.height, std::move(jpegContext.output));
                    }
                    if (!mfWriterAccepted) {
                        throw std::runtime_error("merged_jpeg_writer_start_rejected");
                    }
                    std::optional<JpegWriteCompletion> jpegDone;
                    while (!jpegDone) {
                        jpegDone = jpegWriter.pollCompletion();
                        if (!jpegDone) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                    publishJpeg(*jpegDone);
                    jpegPublished = true;
                    rendered.releasePixels();
                }
            } catch (const std::exception& e) {
                mergedJpeg.output.outputFd.reset();
                // Release mapped pixels so a worker exception cannot poison
                // the persistent engine: start() rejects while mapped_ is set.
                rendered.releasePixels();
                failJpeg(std::string("merged_jpeg_failed: ") + e.what());
                jpegPublished = true;
            }
        }
        dumpRzsl();
    } catch (const std::exception& e) {
        mergedDng.outputFd.reset();
        if (!mergedPublished) {
            failDng(mergedDisplayName, std::string("merge_failed: ") + e.what());
            mergedPublished = true;
        }
        mergedJpeg.output.outputFd.reset();
        if (!jpegPublished) {
            failJpeg(std::string("merge_failed: ") + e.what());
            jpegPublished = true;
        }
        rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
            rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 1u, 0);
        LOGE("MULTIFRAME_GPU_FAIL %s", e.what());
    }
    dumpRzsl();

    auto awaitDng = [&](DngCaptureWriter& writer, bool started, bool& published) {
        if (!started || published) return;
        std::optional<DngWriteCompletion> done;
        while (!done) {
            done = writer.pollCompletion();
            if (!done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        publishDng(*done);
        published = true;
    };
    // The strip JPEG develops while the merged DNG writes (the writer keeps its own reference to the frame).
    if (stripJpegFrame) {
        mergedFrame.reset();
        stitched.reset();
        runStripJpeg();
    }
    if (startBaseDng) std::exchange(startBaseDng, {})();  // the merge failed before it: the base frame still goes out
    awaitDng(baseWriter, baseStarted, basePublished);
    awaitDng(mergedWriter, mergedStarted, mergedPublished);
    if (!basePublished) failDng(baseDisplayName, "base_dng_not_started");
    if (!mergedPublished) {
        mergedDng.outputFd.reset();
        failDng(mergedDisplayName, "merged_dng_not_started");
    }
    if (!jpegPublished && jpegRequested) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("merged_jpeg_not_started");
    }
    if (!stripJpegPublished) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("strip_jpeg_not_started");
    }
    job->snapshot.reset();
}

}  // namespace rawrcam::capture::multiframe
