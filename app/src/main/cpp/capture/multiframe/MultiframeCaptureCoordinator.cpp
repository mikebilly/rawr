#include "capture/multiframe/MultiframeCaptureCoordinator.h"

#include <android/log.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "capture/CaptureRequest.h"
#include "capture/multiframe/BracketExposure.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "imaging/FrameLimits.h"
#include "vulkan/VulkanContext.h"
namespace rawrcam::capture::multiframe {
namespace {
constexpr const char* kTag = "RawrCamNative";
constexpr std::size_t kMultiframeCaptureFrames = 30u;
// A copied RAW slot becomes snapshot-ready only when its preview fence retires.
// Keep one slot of headroom per in-flight preview frame so shutter capture can
// obtain 30 ready frames without waiting on or starving the realtime pipeline.
constexpr std::size_t kMultiframeRingFrames = kMultiframeCaptureFrames + rawrcam::imaging::kRealtimeFramesInFlight;
// The ring is uncompressed RAW16 on the GPU. Its byte budget is the footprint
// tuned on a 12.5 MP sensor; larger sensors get fewer frames, never more memory.
constexpr std::uint64_t kMultiframeRingByteBudget =
    static_cast<std::uint64_t>(kMultiframeRingFrames) * 4096u * 3072u * sizeof(uint16_t);
std::size_t multiframeRingFrames(uint32_t width, uint32_t height) {
    const std::uint64_t frameBytes = static_cast<std::uint64_t>(width) * height * sizeof(uint16_t);
    const std::size_t minimum = 2u + rawrcam::imaging::kRealtimeFramesInFlight;
    if (frameBytes == 0) return minimum;
    return std::clamp<std::size_t>(static_cast<std::size_t>(kMultiframeRingByteBudget / frameBytes), minimum,
                                   kMultiframeRingFrames);
}

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)
}  // namespace
MultiframeCaptureCoordinator::MultiframeCaptureCoordinator(vulkan::VulkanContext& context, std::mutex& queueMutex,
                                                           std::string filesDir, PostGain postGain)
    : vulkanContext_(context),
      postGainFor_(std::move(postGain)),
      mfsrService_(std::make_unique<MfsrCaptureService>(context, queueMutex, std::move(filesDir))) {}
MultiframeCaptureCoordinator::~MultiframeCaptureCoordinator() { shutdown(); }

void MultiframeCaptureCoordinator::recordFrame(VkCommandBuffer command, VkImage rawCopy, uint64_t timestampNs,
                                               const metadata::FrameMetadataSnapshot& metadata,
                                               const color::FrameColorTransform& color) {
    if (multiframeFrameRing_) multiframeFrameRing_->observeSubmit(command, rawCopy, timestampNs, metadata, color);
}
void MultiframeCaptureCoordinator::recordFrameFromBuffer(VkCommandBuffer command, VkBuffer rawBuffer,
                                                         uint32_t rowLengthPixels, uint64_t timestampNs,
                                                         const metadata::FrameMetadataSnapshot& metadata,
                                                         const color::FrameColorTransform& color) {
    if (multiframeFrameRing_)
        multiframeFrameRing_->observeSubmitFromBuffer(command, rawBuffer, rowLengthPixels, timestampNs, metadata, color);
}
void MultiframeCaptureCoordinator::configureFullSize(uint32_t width, uint32_t height, uint32_t cfa) {
    config_ = {width, height, cfa};
    configured_ = true;
    fullSizeOnly_ = true;
    resetZsl();
    // The service skips the warm arena when its layout would be several GiB:
    // a 50 MP frame needs ~3.1 GiB (HDR+ Quality) to ~3.4 GiB (Rexture)
    // before any input frame, and the system kills the app shortly after the
    // camera opens. Small (12.5 MP) geometries still warm as before.
    mfsrService_->configure(config_, experimentalMultiframeEnabled_);
}
void MultiframeCaptureCoordinator::configure(uint32_t width, uint32_t height, uint32_t cfa) {
    config_ = {width, height, cfa};
    configured_ = true;
    fullSizeOnly_ = fullSizeExpected_;
    resetZsl();
    // A capture-stream route is sized by configureFullSize right after (a failed capture window fails the whole
    // camera start): the viewfinder-size ring (~0.8 GB at 12.5 MP) and warm arena would only be built to be torn down.
    if (fullSizeExpected_) return;
    initializeZslIfNeeded();
    mfsrService_->configure(config_, experimentalMultiframeEnabled_);
}
void MultiframeCaptureCoordinator::reset() noexcept {
    abandonActiveBracket();
    if (mfsrService_) mfsrService_->reset();
    resetZsl();
    configured_ = false;
    fullSizeOnly_ = false;
    config_ = {};
}
void MultiframeCaptureCoordinator::shutdown() noexcept {
    reset();
    mfsrService_.reset();
}
void MultiframeCaptureCoordinator::setExperimentalMultiframeEnabled(bool enabled) noexcept {
    if (experimentalMultiframeEnabled_ == enabled) return;
    experimentalMultiframeEnabled_ = enabled;
    // Live multiframe owns an uncompressed RAW16 GPU ring. RZSL persistence is a
    // separate opt-in compressed path and does not keep the RAW ring alive.
    resetZsl();
    if (experimentalMultiframeEnabled_) initializeZslIfNeeded();
}

void MultiframeCaptureCoordinator::setPersistZslRingEnabled(bool enabled) noexcept {
    if (persistZslRingEnabled_ == enabled) return;
    persistZslRingEnabled_ = enabled;
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(rawrcam::diagnostics::RuntimeTraceStage::ZslRingState,
                                                                  0, 0, -1, 0, 0, enabled ? 1u : 0u, 0);
}

void MultiframeCaptureCoordinator::initializeZslIfNeeded() noexcept {
    if (!configured_ || fullSizeOnly_) return;
    try {
        if (experimentalMultiframeEnabled_ && !multiframeFrameRing_) {
            const std::size_t ringFrames = multiframeRingFrames(config_.rawWidth, config_.rawHeight);
            multiframeFrameRing_ = std::make_unique<rawrcam::capture::multiframe::MultiframeFrameRing>(
                vulkanContext_.physicalDevice(), vulkanContext_.device(), config_.rawWidth, config_.rawHeight,
                ringFrames);
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslRingReady, 0, 0, -1, 0, 0,
                static_cast<uint32_t>(ringFrames), static_cast<int64_t>(multiframeFrameRing_->usedBytes()));
        }
    } catch (...) {
        multiframeFrameRing_.reset();
        rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
            rawrcam::diagnostics::RuntimeTraceStage::ZslRingRetireFail, 0, 0, -1, 0, 0, 1u, 0);
    }
}

void MultiframeCaptureCoordinator::retireFrame(uint64_t timestampNs) noexcept {
    if (!multiframeFrameRing_) return;
    const auto frameId = multiframeFrameRing_->markReadyForTimestamp(timestampNs);
    if (!frameId || !activeBracket_) return;
    const auto* metadata = multiframeFrameRing_->metadataFor(*frameId);
    if (!metadata || !metadata->optimizedStillRequestId ||
        *metadata->optimizedStillRequestId != activeBracket_->requestId())
        return;
    try {
        auto frame = multiframeFrameRing_->freezeFrame(*frameId);
        const bool accepted = frame && activeBracket_->offer(std::move(*frame));
        LOGI("MULTIFRAME_BRACKET_FRAME request=%llu accepted=%d exposureNs=%lld iso=%d",
             static_cast<unsigned long long>(activeBracket_->requestId()), accepted ? 1 : 0,
             static_cast<long long>(metadata->exposureTimeNs), metadata->sensitivity);
        // A frame that could not be pinned must not close the collector for later frames.
        if ((frame && !accepted) || activeBracket_->full()) activeBracket_.reset();
    } catch (const std::exception& e) {
        LOGE("MULTIFRAME_BRACKET_FRAME_FAIL %s", e.what());
    }
}

void MultiframeCaptureCoordinator::abandonActiveBracket() noexcept {
    if (activeBracket_) activeBracket_->abandon();
    activeBracket_.reset();
}

void MultiframeCaptureCoordinator::abandonBracket(std::uint64_t bracketRequestId) noexcept {
    if (activeBracket_ && activeBracket_->requestId() == bracketRequestId) abandonActiveBracket();
}

std::shared_ptr<BracketCollector> MultiframeCaptureCoordinator::armLongExposureBurst(std::uint32_t maxFrames) noexcept {
    if (!experimentalMultiframeEnabled_ || !multiframeFrameRing_ || pendingMultiframeCapture_ || config_.cfa > 3u) {
        LOGW("MULTIFRAME_LONG_BURST_REFUSED enabled=%d ring=%d pending=%d cfa=%u", experimentalMultiframeEnabled_ ? 1 : 0,
             multiframeFrameRing_ ? 1 : 0, pendingMultiframeCapture_ ? 1 : 0, config_.cfa);
        return nullptr;
    }
    // Pinned long frames share the ring with the preview frames in flight.
    const std::size_t capacity = multiframeRingFrames(config_.rawWidth, config_.rawHeight);
    const std::size_t free = capacity > rawrcam::imaging::kRealtimeFramesInFlight + 1u
                                 ? capacity - rawrcam::imaging::kRealtimeFramesInFlight - 1u
                                 : 0u;
    const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(maxFrames, free));
    if (frames < 2u) {
        LOGW("MULTIFRAME_LONG_BURST_SKIP freeSlots=%zu", free);
        return nullptr;
    }
    try {
        abandonActiveBracket();
        bracketHold_->opened.fetch_add(1, std::memory_order_acq_rel);
        activeBracket_ = std::make_shared<BracketCollector>(
            nextBracketRequestId_++, frames,
            [hold = bracketHold_] { hold->done.fetch_add(1, std::memory_order_acq_rel); });
        LOGI("MULTIFRAME_LONG_BURST_ARMED request=%llu frames=%u",
             static_cast<unsigned long long>(activeBracket_->requestId()), frames);
        return activeBracket_;
    } catch (...) {
        activeBracket_.reset();
        return nullptr;
    }
}

std::shared_ptr<BracketCollector> MultiframeCaptureCoordinator::armRextureLongFrames(std::uint32_t maxFrames) noexcept {
    if (!pendingMultiframeCapture_ || !multiframeFrameRing_) return nullptr;
    const auto capacity = multiframeRingFrames(config_.rawWidth, config_.rawHeight);
    const auto reserved = pendingMultiframeCapture_->frames.size() + rawrcam::imaging::kRealtimeFramesInFlight;
    const auto freeSlots = capacity > reserved ? static_cast<std::uint32_t>(capacity - reserved) : 0u;
    const auto count = rextureLongFrameBudget(maxFrames, freeSlots);
    if (count == 0u) return nullptr;
    try {
        abandonActiveBracket();
        activeBracket_ = std::make_shared<BracketCollector>(
            nextBracketRequestId_++, count, [hold = bracketHold_] { hold->done.fetch_add(1, std::memory_order_acq_rel); });
        bracketHold_->opened.fetch_add(1, std::memory_order_acq_rel);
        return activeBracket_;
    } catch (...) {
        return nullptr;
    }
}

bool MultiframeCaptureCoordinator::appendRextureLongFrame(FrozenBurst frame, std::uint32_t maxFrames) noexcept {
    auto* burst = pendingMultiframeCapture_.get();
    if (!burst || !burst->snapshot ||
        burst->rextureLongFrameCount >= rextureLongFrameBudget(maxFrames, kMaxRextureLongFrames) ||
        frame.frames.size() != 1u || frame.refs.size() != 1u || frame.metadata.size() != 1u ||
        frame.colors.size() != 1u || !frame.snapshot)
        return false;
    const auto& base = burst->referenceMetadata;
    const auto& longer = frame.metadata.front();
    if (!base.cameraContext || !longer.cameraContext ||
        base.cameraContext->cameraContextGeneration != longer.cameraContext->cameraContextGeneration ||
        frame.refs.front().width != burst->refs.front().width || frame.refs.front().height != burst->refs.front().height ||
        !usableRextureLongFrame(base, longer))
        return false;
    try {
        const bool replace = burst->frames.size() >= maxFrames;
        const auto count = burst->frames.size() + (replace ? 0u : 1u);
        burst->extraSnapshots.reserve(burst->extraSnapshots.size() + 1u);
        burst->refs.reserve(count);
        burst->frames.reserve(count);
        burst->metadata.reserve(count);
        burst->colors.reserve(count);
        if (replace) {
            // The maximum includes the long frames. Keep the frozen reference and the newest normal candidates.
            const std::uint32_t oldest = burst->referenceIndex == 0u ? 1u : 0u;
            burst->snapshot->release(burst->refs[oldest].frameId);
            burst->refs.erase(burst->refs.begin() + oldest);
            burst->frames.erase(burst->frames.begin() + oldest);
            burst->metadata.erase(burst->metadata.begin() + oldest);
            burst->colors.erase(burst->colors.begin() + oldest);
            if (burst->referenceIndex > oldest) --burst->referenceIndex;
        }
        burst->extraSnapshots.push_back(std::move(frame.snapshot));
        burst->refs.push_back(frame.refs.front());
        burst->frames.push_back(frame.frames.front());
        burst->metadata.push_back(std::move(frame.metadata.front()));
        burst->colors.push_back(std::move(frame.colors.front()));
        ++burst->rextureLongFrameCount;
        return true;
    } catch (const std::exception& e) {
        LOGW("MULTIFRAME_REXTURE_LONG_FRAME_APPEND_FAIL %s", e.what());
        return false;
    }
}

uint32_t MultiframeCaptureCoordinator::prepareExperimentalMultiframeOnShutter(uint32_t maxFrames) noexcept {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    if (!experimentalMultiframeEnabled_ || !multiframeFrameRing_ || pendingMultiframeCapture_) {
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeTrigger, 0, 0, -1, 0, 0, 1u, 0);
        return 0u;
    }
    // The merge handles every 2x2 Bayer arrangement (codes 0..3); anything else
    // (e.g. MONO) has no CFA phases to merge, so say why instead of going quiet.
    if (config_.cfa > 3u) {
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 5u, config_.cfa);
        LOGW("MULTIFRAME_UNAVAILABLE reason=cfa code=%u", config_.cfa);
        return 0u;
    }
    try {
        auto frozen = multiframeFrameRing_->freeze(maxFrames);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeSnapshot, 0, 0, -1, 0, 0,
                     static_cast<uint32_t>(frozen ? frozen->refs.size() : 0),
                     static_cast<int64_t>(multiframeFrameRing_->usedBytes()));
        if (!frozen) {
            trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 4u, 0);
            return 0u;
        }
        auto pending = std::make_unique<rawrcam::capture::multiframe::PendingMultiframeCapture>();
        pending->snapshot = std::move(frozen->snapshot);
        pending->refs = std::move(frozen->refs);
        pending->frames = std::move(frozen->frames);
        pending->metadata = std::move(frozen->metadata);
        pending->colors = std::move(frozen->colors);
        pending->referenceIndex = frozen->referenceIndex;
        pending->referenceMetadata = frozen->referenceMetadata;
        pending->referenceColor = frozen->referenceColor;
        const uint32_t frameCount = static_cast<uint32_t>(pending->frames.size());
        const std::uint64_t referenceId = pending->refs[pending->referenceIndex].frameId;
        pendingMultiframeCapture_ = std::move(pending);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeTrigger, 0, referenceId, -1, 0, 0, 0u,
                     frameCount);
        return frameCount;
    } catch (const std::exception& e) {
        pendingMultiframeCapture_.reset();
        LOGE("MULTIFRAME_GPU_PREPARE_FAIL %s", e.what());
        return 0u;
    } catch (...) {
        pendingMultiframeCapture_.reset();
        LOGE("MULTIFRAME_GPU_PREPARE_FAIL unknown exception");
        return 0u;
    }
}

void MultiframeCaptureCoordinator::cancelPreparedMultiframeCapture() noexcept {
    abandonActiveBracket();
    pendingMultiframeCapture_.reset();
}
bool MultiframeCaptureCoordinator::adoptPreparedCapture(std::unique_ptr<PendingMultiframeCapture> capture) noexcept {
    if (!capture || capture->frames.size() < 2 || pendingMultiframeCapture_) return false;
    pendingMultiframeCapture_ = std::move(capture);
    return true;
}

std::string MultiframeCaptureCoordinator::pollMultiframeDngCompletion() { return mfsrService_->pollDngCompletion(); }

std::string MultiframeCaptureCoordinator::pollMultiframeJpegCompletion() { return mfsrService_->pollJpegCompletion(); }

uint64_t MultiframeCaptureCoordinator::startPreparedMultiframeCapture(
    rawrcam::encoding::dng::DngCaptureContext baseDng, rawrcam::encoding::dng::DngCaptureContext mergedDng,
    rawrcam::capture::JpegCaptureRequest mergedJpeg, bool dumpRzslRequested,
    rawrcam::capture::multiframe::MultiframeTuning tuning,
    rawrcam::capture::multiframe::MultiframeBaseFrameMode baseFrameMode, const tonemap::TonemapParams& tone,
    bool filmEnabled, const spektrafilm_native::FilmLook& filmLook, std::optional<BracketPlan>* bracketPlan) noexcept {
    // A rejected request closes its destinations as the contexts go out of scope.
    const bool jpegRequested = mergedJpeg.output.outputFd.valid();
    if (!pendingMultiframeCapture_ || (!baseDng.outputFd.valid() && !mergedDng.outputFd.valid() && !jpegRequested) ||
        (jpegRequested && (mergedJpeg.output.quality < 95 || mergedJpeg.output.quality > 100))) {
        pendingMultiframeCapture_.reset();
        return 0u;
    }

    // Admission must never throw out of this noexcept entry point: a failure
    // rejects the capture, and the contexts close their outputs on unwinding.
    std::shared_ptr<BracketCollector> collector;
    try {
        auto frozenTonemap = baseDng.captureTone ? *baseDng.captureTone : tone;
        frozenTonemap.aePostGain = postGainFor_(pendingMultiframeCapture_->referenceMetadata);
        // AE OFF bursts (rawr auto exposure; Manual's gain is 1x): the frozen
        // gain is the app's digital gain past analog ISO plus the smoothed
        // target residual. RAW samples stay unscaled; DNGs carry it.
        if (pendingMultiframeCapture_->referenceMetadata.aeMode == 0 && frozenTonemap.aePostGain > 0.0f) {
            const float gainEv = std::log2(frozenTonemap.aePostGain);
            if (std::abs(gainEv) > 1.0e-3f) {
                mergedDng.baselineExposureEV = mergedDng.baselineExposureEV.value_or(0.0f) + gainEv;
                baseDng.baselineExposureEV = baseDng.baselineExposureEV.value_or(0.0f) + gainEv;
            }
        }
        // HDR+ bracketed: arm a collector for the post-shutter frames (darker ones for the highlights first, then the
        // long frames). The caller submits the camera requests (outside the session lock); the spool worker waits for
        // the frames before the burst becomes durable.
        abandonActiveBracket();
        if (bracketPlan && tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusBracketed &&
            (tuning.bracketFrames > 0u || tuning.underFrames > 0u)) {
            const auto& reference = pendingMultiframeCapture_->referenceMetadata;
            // Frozen frames stay pinned; the post-shutter frames need free ring slots
            // beyond the preview frames in flight.
            const std::size_t capacity = multiframeRingFrames(config_.rawWidth, config_.rawHeight);
            const std::size_t used = pendingMultiframeCapture_->frames.size() + rawrcam::imaging::kRealtimeFramesInFlight;
            // Where the ZSL burst sits against Camera2 AE (the headroom it took); the planned exposures follow from it.
            const double referenceExposure = linearExposure(reference);
            const float liftEv = tuning.aeLinearExposure > 0.0f && referenceExposure > 0.0
                                     ? std::max(0.0f, float(std::log2(double(tuning.aeLinearExposure) / referenceExposure)))
                                     : 0.0f;
            // Under frames feed the highlight layer. Their setting is EV under Camera2 AE, so against the ZSL reference it is
            // underEv + liftEv; a burst already that far down (within 3/4 EV of it) needs none.
            const float underRelEv = tuning.underEv + liftEv;
            const std::uint32_t wantUnder =
                tuning.underFrames > 0u && underRelEv <= -0.75f ? std::min<std::uint32_t>(tuning.underFrames, 2u) : 0u;
            const std::size_t freeSlots = capacity > used ? capacity - used : 0u;
            const auto frames =
                static_cast<std::uint32_t>(std::min<std::size_t>(std::size_t(wantUnder) + tuning.bracketFrames, freeSlots));
            const std::uint32_t underN = std::min(wantUnder, frames);
            const std::uint32_t longN = frames - underN;
            if (frames > 0u && reference.exposureTimeNs > 0 && reference.sensitivity > 0) {
                bracketHold_->opened.fetch_add(1, std::memory_order_acq_rel);
                collector = std::make_shared<BracketCollector>(
                    nextBracketRequestId_++, frames,
                    [hold = bracketHold_] { hold->done.fetch_add(1, std::memory_order_acq_rel); });
                BracketPlan plan{};
                plan.requestId = collector->requestId();
                plan.baseExposureTimeNs = reference.exposureTimeNs;
                plan.baseSensitivity = reference.sensitivity;
                // Long frames: the setting is EV over Camera2 AE (the user's
                // exposure in manual), so over the burst it adds the burst's
                // headroom; at least +1 EV over the burst so they add shadow signal.
                const float longEv = std::clamp(liftEv + std::max(0.0f, tuning.longFrameEv), 1.0f, 6.0f);
                plan.evOffsets.assign(underN, std::max(underRelEv, -6.0f));  // darker frames first, then the long ones
                plan.evOffsets.insert(plan.evOffsets.end(), longN, longEv);
                LOGI("MULTIFRAME_BRACKET_PLAN frames=%u under=%u underEv=%.2f long=%u longEv=%.2f headroomLift=%.2f "
                     "baseExposureNs=%lld baseIso=%d",
                     frames, underN, underN ? std::max(underRelEv, -6.0f) : 0.0f, longN, longEv, liftEv,
                     static_cast<long long>(plan.baseExposureTimeNs), plan.baseSensitivity);
                *bracketPlan = plan;
                pendingMultiframeCapture_->pendingBracket = collector;
                activeBracket_ = collector;
            } else {
                LOGW("MULTIFRAME_BRACKET_SKIP freeSlots=%u exposureNs=%lld iso=%d", frames,
                     static_cast<long long>(reference.exposureTimeNs), reference.sensitivity);
            }
        }
        const bool captureFilmEnabled = baseDng.captureFilm ? baseDng.captureFilmEnabled : filmEnabled;
        const auto captureFilm = baseDng.captureFilm ? *baseDng.captureFilm : filmLook;
        auto capture = std::move(pendingMultiframeCapture_);
        // Rawr 17U fork: only Rexture owns this slot; HDR+ Bracketed keeps its bracketCapture flag in it.
        if (tuning.mergeAlgorithm == kMergeAlgorithmRexture) tuning.rextureLongFrameCount = capture->rextureLongFrameCount;
        const uint64_t requestId =
            mfsrService_->start(std::move(capture), std::move(baseDng), std::move(mergedDng), std::move(mergedJpeg),
                                dumpRzslRequested, frozenTonemap, tuning, baseFrameMode, captureFilmEnabled, captureFilm);
        if (requestId == 0u) {
            // The service owned and closed the outputs on rejection; nothing pending remains.
            if (collector) abandonBracket(collector->requestId());
            if (bracketPlan) bracketPlan->reset();
            return 0u;
        }
        return requestId;
    } catch (const std::exception& e) {
        LOGW("MULTIFRAME_START_REJECTED %s", e.what());
    } catch (...) {
        LOGW("MULTIFRAME_START_REJECTED unknown");
    }
    pendingMultiframeCapture_.reset();
    if (collector) abandonBracket(collector->requestId());
    if (bracketPlan) bracketPlan->reset();
    return 0u;
}

void MultiframeCaptureCoordinator::resetZsl() noexcept {
    cancelPreparedMultiframeCapture();
    // Ring destruction waits its GPU copy fences before codec source buffers disappear.
    multiframeFrameRing_.reset();
}

void MultiframeCaptureCoordinator::commitFrame(uint64_t timestampNs) noexcept {
    if (multiframeFrameRing_) multiframeFrameRing_->commitTimestamp(timestampNs);
}
void MultiframeCaptureCoordinator::discardFrame(uint64_t timestampNs) noexcept {
    if (multiframeFrameRing_) multiframeFrameRing_->discardTimestamp(timestampNs);
}
}  // namespace rawrcam::capture::multiframe
