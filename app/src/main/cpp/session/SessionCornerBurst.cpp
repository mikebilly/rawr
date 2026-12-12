// Rawr 17U fork: merged bursts for a lens whose photo stream returns its frame in the buffer's top-left corner
// (LensRoute::photoKeepsCorner). The Xiaomi 15 Ultra's 95mm 50MP HR asks for the tele's 16320x12288 size with
// current_mode 1 on the still, and the HAL returns its remosaiced 8160x6144 frame in the corner of that buffer.
// Ed's full-size burst (SessionEngine::prepareFullSizeBurst) drops such corner frames as binned fallbacks; this burst
// keeps the corner of each frame instead and merges those at the corner size. It is a separate copy of the plain
// (no reduce, no remosaic) path of Ed's burst, so his code stays as it is: every other lens takes his burst.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "camera/NativeCameraController.h"
#include "capture/BurstLimits.h"
#include "capture/FullSizeFallbacks.h"
#include "capture/multiframe/FullSizeBaseFrame.h"
#include "capture/BlockRemosaicGpu.h"
#include "capture/single/StillCfaRemosaic.h"
#include "capture/persistence/AcquiredRawJournal.h"
#include "color/WhiteBalance.h"
#include "diagnostics/logging/NativeLog.h"
#include "diagnostics/timing/CaptureStageTimer.h"
#include "geometry/CfaPattern.h"
#include "imaging/BinnedCorner.h"
#include "imaging/Raw16CpuSnapshot.h"
#include "imaging/RawFrameLease.h"
#include "session/SessionEngine.h"

namespace rawrcam::session {
namespace {
// The top-left width/d x height/d of a packed RAW16 frame, in place; the buffer keeps its capacity for the next frame.
void keepTopLeftCorner(std::vector<uint8_t>& raw16, uint32_t width, uint32_t height, uint32_t d) {
    const size_t srcStride = size_t(width) * 2, dstStride = size_t(width / d) * 2;
    for (uint32_t y = 0; y < height / d; ++y)
        std::memmove(raw16.data() + y * dstStride, raw16.data() + y * srcStride, dstStride);
    raw16.resize(dstStride * (height / d));
}
}  // namespace

uint32_t SessionEngine::prepareCornerBurst(uint32_t maxFrames) {
    auto* controller = cameraControls_.controller();
    if (!controller) return 0u;
    uint32_t count = std::clamp<uint32_t>(maxFrames, 2u, capture::kMaxBurstFrames);
    rawrcam::metadata::CameraContextMetadataPtr context;
    uint64_t tag = 0;
    {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        context = fullSize_.context;
        if (!context) return 0u;
        tag = nextFullSizeBurstTag_++;
        fullSize_.burstTags.insert(tag);
    }
    const auto forget = [&] {
        std::lock_guard<std::mutex> lock(fullSize_.mutex);
        fullSize_.burstTags.erase(tag);
        for (auto it = fullSize_.burstResults.begin(); it != fullSize_.burstResults.end();)
            it = it->second.first.optimizedStillRequestId == tag ? fullSize_.burstResults.erase(it) : std::next(it);
    };
    struct Cleanup {
        std::function<void()> release;
        ~Cleanup() { release(); }
    } cleanup{[&] {
        forget();
        controller->releaseFullSizeFocus();
    }};
    // The requested buffer and the corner each frame keeps (half of each side, as the HR lens returns it).
    const uint32_t width = context->geometry.rawBufferWidth, height = context->geometry.rawBufferHeight;
    constexpr uint32_t kDivisor = 2;
    const uint32_t keptWidth = width / kDivisor, keptHeight = height / kDivisor;
    const size_t bytes = size_t(width) * height * sizeof(uint16_t);
    // The context of the kept frames: corner size and the photo stream's CFA, as a single corner still of such a lens
    // (capture/single/StillBinnedCorner.h): Bayer when the HAL remosaics (current_mode 1), the 2x2 quad otherwise,
    // remosaiced below with Ed's block remosaic (photoRemosaic, photoPhaseFit as the lens sets them).
    auto cropped = std::make_shared<metadata::CameraContextMetadata>(*context);
    cropped->photoReduced25 = false;
    cropped->photoHalf = false;
    cropped->photoReduced = false;
    cropped->geometry.rawBufferWidth = keptWidth;
    cropped->geometry.rawBufferHeight = keptHeight;
    const metadata::CameraContextMetadataPtr keptContext = cropped;
    LOGI("CORNER_BURST_BEGIN tag=%llu frames=%u raw=%ux%u kept=%ux%u cfaBlock=%u",
         static_cast<unsigned long long>(tag), count, width, height, keptWidth, keptHeight, keptContext->cfaBlock);
    auto journal = std::make_shared<capture::persistence::AcquiredRawJournal>(
        filesDir_, size_t(keptWidth) * keptHeight * sizeof(uint16_t), count);
    // One CPU buffer of the full request: each frame is copied in, its corner moved to the front and appended.
    std::vector<uint8_t> packed;
    std::vector<float> sharpness;  // Bayer sharpness of the kept frames in the base window (NaN: not scored)
    std::unique_ptr<capture::BlockRemosaicGpu> gpuRemosaic;  // created at the first quad frame
    std::optional<imaging::QuadGainField> gainField;          // quad per-position response, fitted on the first frame
    bool gpuRemosaicTried = false;
    struct Frame {
        imaging::RawFrameLease lease{imaging::AcquiredRawFrame{}};
        rawrcam::metadata::FrameMetadataSnapshot metadata;
        rawrcam::color::FrameColorTransform color;
    };
    std::vector<Frame> frames;
    uint32_t dropped = 0;
    const uint32_t requestedCount = count;
    bool salvaged = false;
    const bool sequential = controller->fullSizeBurstSequential();
    if (!controller->captureFullSize(tag, sequential ? 1u : count, true, sequential && count > 1)) return UINT32_MAX;
    const auto exposure = controller->deferredCaptureExposure();
    const auto budgetMs = count * (8000 + (exposure ? exposure->exposureTimeNs / 1'000'000 : 0));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);
    const auto remainingMs = [&] {
        return std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - std::chrono::steady_clock::now()).count());
    };
    const auto started = std::chrono::steady_clock::now();
    for (uint32_t index = 0; index < count; ++index) {
        std::unique_lock<std::mutex> lock(fullSize_.mutex);
        const auto ready = [&] {
            uint32_t n = 0;
            for (const auto& [ts, result] : fullSize_.burstResults) {
                if (result.first.optimizedStillRequestId != tag) continue;
                if (std::any_of(fullSize_.frames.begin(), fullSize_.frames.end(),
                                [&, ts = ts](const auto& f) { return f.get().timestampNs == ts; }))
                    ++n;
            }
            return n;
        };
        const bool received = fullSize_.arrived.wait_until(lock, deadline, [&] {
            return ready() >= 1 || fullSize_.failed || fullSize_.failures.count(tag) || fullSize_.context != context;
        });
        const bool contextLost = fullSize_.context != context;
        const bool failedNow = fullSize_.failed || fullSize_.failures.count(tag) != 0;
        if (contextLost || !received || (failedNow && (fullSize_.failed || ready() == 0))) {
            lock.unlock();
            failedCameraGeneration_.store(context->cameraContextGeneration);
            if (!contextLost && frames.size() >= 2u) {
                appendDiagnostic("CORNER_BURST_SALVAGED tag=" + std::to_string(tag) + " requested=" +
                                 std::to_string(requestedCount) + " kept=" + std::to_string(frames.size()));
                for (; count > index; --count) journal->dropExpected();
                salvaged = true;
                break;
            }
            appendDiagnostic("CORNER_BURST_FAILED tag=" + std::to_string(tag) + " frame=" + std::to_string(index + 1) +
                             " contextLost=" + std::to_string(contextLost ? 1 : 0) +
                             " received=" + std::to_string(received ? 1 : 0));
            forget();
            return UINT32_MAX;
        }
        for (auto it = fullSize_.burstResults.begin(); it != fullSize_.burstResults.end();) {
            if (it->second.first.optimizedStillRequestId != tag) {
                ++it;
                continue;
            }
            const auto frame = std::find_if(fullSize_.frames.begin(), fullSize_.frames.end(),
                                            [&](const auto& f) { return f.get().timestampNs == it->first; });
            if (frame != fullSize_.frames.end()) {
                frames.push_back({std::move(*frame), std::move(it->second.first), it->second.second});
                fullSize_.frames.erase(frame);
                fullSize_.burstResults.erase(it);
                break;
            }
            ++it;
        }
        lock.unlock();
        if (frames.size() + dropped != index + 1) return UINT32_MAX;
        // The next still goes in before this frame is copied, as in Ed's burst.
        if (sequential && index + 1 < count &&
            (!controller->waitFullSizeIdle(remainingMs()) || !controller->captureFullSize(tag, 1u, true, index + 2 < count))) {
            appendDiagnostic("CORNER_BURST_SEQUENTIAL_STOPPED tag=" + std::to_string(tag) +
                             " requested=" + std::to_string(count) + " submitted=" + std::to_string(index + 1));
            for (; count > index + 1; --count) journal->dropExpected();
        }
        auto& lease = frames.back().lease;
        if (packed.size() != bytes) packed.resize(bytes);
        const auto copy = imaging::copyCompletedRaw16AhbToPacked(lease.ahb(), width, height, packed, lease.fence(),
                                                                lease.image());
        lease = imaging::RawFrameLease(imaging::AcquiredRawFrame{});
        captureFrameIngress_.resumeAfterRelease(context->cameraContextGeneration);
        if (!copy.success) throw std::runtime_error("corner_burst_copy_failed:" + copy.error);
        // Only a frame with its picture in the corner is kept: a full buffer (another sensor mode) would not match.
        const auto check = imaging::fullSizeBinnedCorner(packed, width, height, context->geometry.pixelArrayWidth,
                                                         context->geometry.pixelArrayHeight,
                                                         frames.back().metadata.vendorSeamlessMode);
        if (check.divisor != kDivisor) {
            appendDiagnostic("CORNER_BURST_FRAME_DROPPED tag=" + std::to_string(tag) + " frame=" +
                             std::to_string(index + 1) + " divisor=" + std::to_string(check.divisor));
            frames.pop_back();
            journal->dropExpected();
            ++dropped;
            continue;
        }
        keepTopLeftCorner(packed, width, height, kDivisor);
        frames.back().metadata.cameraContext = keptContext;
        if (keptContext->cfaBlock > 1u) {
            // Ed's block remosaic, as his burst runs it on a quad photo stream (GPU first, CPU otherwise).
            if (!gpuRemosaicTried) {
                gpuRemosaicTried = true;
                try {
                    gpuRemosaic = std::make_unique<capture::BlockRemosaicGpu>(vulkanContext_, keptWidth, keptHeight);
                } catch (const std::exception& e) {
                    appendDiagnostic("CORNER_BURST_REMOSAIC_GPU_UNAVAILABLE tag=" + std::to_string(tag) +
                                     " error=" + e.what());
                }
            }
            const bool onGpu = capture::remosaicBlockCfaBuffer(
                packed, keptWidth, keptHeight, *keptContext, frames.back().metadata.blackLevelPhysicalRggb,
                gpuRemosaic.get(), frames.back().metadata.effectiveWhiteLevel, &gainField);
            LOGI("CORNER_BURST_REMOSAIC tag=%llu frame=%u block=%u quality=%s gpu=%d",
                 static_cast<unsigned long long>(tag), index + 1, keptContext->cfaBlock,
                 capture::remosaicQualityName(capture::photoRemosaicQuality(*keptContext)), onGpu ? 1 : 0);
        }
        // Ed's base choice (#171, FullSizeBaseFrame.h): frames within the window of the first are scored for
        // sharpness, after the remosaic, on the kept corner. Inline: the corner burst has no overlapped journal write.
        if (static_cast<int64_t>(frames.back().metadata.timestampNs) -
                static_cast<int64_t>(frames.front().metadata.timestampNs) <=
            capture::multiframe::kFullSizeBaseWindowNs) {
            const auto& black = frames.back().metadata.blackLevelPhysicalRggb;
            const float blackMean = 0.25f * (black[0] + black[1] + black[2] + black[3]);
            sharpness.resize(frames.size(), std::numeric_limits<float>::quiet_NaN());
            sharpness.back() = capture::multiframe::bayerSharpness(reinterpret_cast<const uint16_t*>(packed.data()),
                                                                   keptWidth, keptHeight, blackMean);
        }
        journal->append(packed);
        LOGI("CORNER_BURST_FRAME tag=%llu frame=%u ms=%lld", static_cast<unsigned long long>(tag), index + 1,
             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - started).count()));
    }
    std::vector<uint8_t>().swap(packed);
    gpuRemosaic.reset();
    if (!controller->waitFullSizeIdle(remainingMs())) {
        failedCameraGeneration_.store(context->cameraContextGeneration);
        if (!salvaged) return UINT32_MAX;
    }
    forget();
    appendDiagnostic("CORNER_BURST_FRAMES tag=" + std::to_string(tag) + " requested=" + std::to_string(requestedCount) +
                     " kept=" + std::to_string(frames.size()) + " dropped=" + std::to_string(dropped) + " ms=" +
                     std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - started).count()));
    if (frames.size() + dropped != count) return UINT32_MAX;
    if (frames.size() < 2u) {
        capture::fullSizeFallbacks().burstsToSingle.fetch_add(1, std::memory_order_relaxed);
        return 0u;
    }
    auto pending = std::make_unique<rawrcam::capture::multiframe::PendingMultiframeCapture>();
    for (size_t i = 0; i < frames.size(); ++i) {
        auto& f = frames[i];
        rawr::raw_gpu_pipeline::BurstFrame frame{};
        frame.raw.ref = {i + 1, f.metadata.timestampNs, keptWidth, keptHeight};
        const std::uint32_t cfa = keptContext->rawPreviewCfa;
        frame.parameters.normalization.blackByPhase =
            rawrcam::geometry::reorderRggbByCode(f.metadata.blackLevelPhysicalRggb, cfa);
        frame.parameters.normalization.whiteLevel = f.metadata.effectiveWhiteLevel;
        frame.parameters.whiteBalance = rawrcam::color::collapseRggbToRgb(f.color.baselineWbRggb);
        pending->refs.push_back(frame.raw.ref);
        pending->frames.push_back(frame);
        pending->metadata.push_back(f.metadata);
        pending->colors.push_back(f.color);
    }
    pending->acquiredJournal = std::move(journal);
    // The sharpest frame just after the press is the base, as in Ed's burst (#171).
    std::vector<float> scores;
    std::vector<int64_t> timestamps;
    for (size_t i = 0; i < frames.size(); ++i) {
        scores.push_back(i < sharpness.size() ? sharpness[i] : std::numeric_limits<float>::quiet_NaN());
        timestamps.push_back(static_cast<int64_t>(frames[i].metadata.timestampNs));
    }
    pending->referenceIndex = capture::multiframe::pickFullSizeBase(scores, timestamps);
    pending->pressWindowBase = true;
    pending->pressWindowScores = scores;
    {
        std::string line = "CORNER_BURST_BASE tag=" + std::to_string(tag) + " base=" +
                           std::to_string(pending->referenceIndex + 1) + " frames=";
        for (size_t i = 0; i < frames.size(); ++i)
            line += (i ? "," : "") + std::to_string(i + 1) + ":" + std::to_string(scores[i]);
        appendDiagnostic(line);
    }
    pending->referenceMetadata = pending->metadata[pending->referenceIndex];
    pending->referenceColor = pending->colors[pending->referenceIndex];
    const auto prepared = static_cast<uint32_t>(pending->frames.size());
    std::lock_guard<std::mutex> lock(mu_);
    bracketSkippedForPending_ = true;
    return capture_.multiframe().adoptPreparedCapture(std::move(pending)) ? prepared : UINT32_MAX;
}
}  // namespace rawrcam::session
