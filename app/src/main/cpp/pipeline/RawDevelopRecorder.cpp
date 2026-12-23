#include "pipeline/RawDevelopRecorder.h"

#include "develop/render/DynamicRangeStage.h"

#include "video/ContextKeptArea.h"
#include "camera/DigitalZoom.h"
#include "geometry/Stabilizer.h"
#include "video/VideoResamplePolicy.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <utility>

#include "color/ColorMath.h"
#include "color/ColorCalibration.h"
#include "color/FilmExposure.h"
#include "diagnostics/probes/PipelineDiagnostics.h"
#include "diagnostics/probes/RawIntegrityProbe.h"
#include "diagnostics/probes/RawIntegrityProbePolicy.h"
#include "geometry/LensDistortion.h"
#include "geometry/OrientationTransform.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "geometry/ImagePath.h"
#include "monitoring/ImageScopesProcessor.h"
#include "monitoring/MonitoringOverlayProcessor.h"
#include "pipeline/RawCpuUploadPool.h"
#include "presentation/SwapchainRenderer.h"
#include "raw_preview/RawPreview.hpp"
#include "tonemap/TonemapEngine.h"
#include "video_pipeline/VideoCrop.h"
#include "vulkan/RawAhbImporter.h"
#include "vulkan/Synchronization.h"

namespace rawrcam::pipeline {

namespace {

VkImageMemoryBarrier generalImageBarrier(VkImage image, VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return barrier;
}

// Linear-filter blit between GENERAL-layout images, fenced from the compute
// work around it: both images are shader-readable when it returns.
void recordScaledBlit(VkCommandBuffer command, VkImage src, uint32_t srcWidth, uint32_t srcHeight,
                      VkAccessFlags srcAccess, VkImage dst, uint32_t dstWidth, uint32_t dstHeight,
                      VkAccessFlags dstAccess) {
    const VkImageMemoryBarrier before[2] = {generalImageBarrier(src, srcAccess, VK_ACCESS_TRANSFER_READ_BIT),
                                            generalImageBarrier(dst, dstAccess, VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, before);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<int32_t>(srcWidth), static_cast<int32_t>(srcHeight), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(dstWidth), static_cast<int32_t>(dstHeight), 1};
    vkCmdBlitImage(command, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    const VkImageMemoryBarrier after[2] = {
        generalImageBarrier(dst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        generalImageBarrier(src, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, after);
}

// Rawr 17U fork: blits the second half (rows) of src over the second half of dst - the split compare of the
// film sheet. Same barriers as recordScaledBlit.
void recordSecondHalfBlit(VkCommandBuffer command, VkImage src, uint32_t srcWidth, uint32_t srcHeight,
                          VkAccessFlags srcAccess, VkImage dst, uint32_t dstWidth, uint32_t dstHeight,
                          VkAccessFlags dstAccess) {
    const VkImageMemoryBarrier before[2] = {generalImageBarrier(src, srcAccess, VK_ACCESS_TRANSFER_READ_BIT),
                                            generalImageBarrier(dst, dstAccess, VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, before);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, static_cast<int32_t>(srcHeight / 2u), 0};
    blit.srcOffsets[1] = {static_cast<int32_t>(srcWidth), static_cast<int32_t>(srcHeight), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, static_cast<int32_t>(dstHeight / 2u), 0};
    blit.dstOffsets[1] = {static_cast<int32_t>(dstWidth), static_cast<int32_t>(dstHeight), 1};
    vkCmdBlitImage(command, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    const VkImageMemoryBarrier after[2] = {
        generalImageBarrier(dst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        generalImageBarrier(src, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, after);
}

// Rawr 17U fork: grain loupe - blits the centred region [cropWidth x cropHeight] of src over the whole of dst
// (linear filter). Same barriers as recordScaledBlit.
void recordCenterCropBlit(VkCommandBuffer command, VkImage src, uint32_t srcWidth, uint32_t srcHeight,
                          uint32_t cropWidth, uint32_t cropHeight, VkAccessFlags srcAccess, VkImage dst,
                          uint32_t dstWidth, uint32_t dstHeight, VkAccessFlags dstAccess) {
    const VkImageMemoryBarrier before[2] = {generalImageBarrier(src, srcAccess, VK_ACCESS_TRANSFER_READ_BIT),
                                            generalImageBarrier(dst, dstAccess, VK_ACCESS_TRANSFER_WRITE_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, before);
    const uint32_t x0 = (srcWidth - std::min(cropWidth, srcWidth)) / 2u;
    const uint32_t y0 = (srcHeight - std::min(cropHeight, srcHeight)) / 2u;
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {static_cast<int32_t>(x0), static_cast<int32_t>(y0), 0};
    blit.srcOffsets[1] = {static_cast<int32_t>(x0 + std::min(cropWidth, srcWidth)),
                          static_cast<int32_t>(y0 + std::min(cropHeight, srcHeight)), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {static_cast<int32_t>(dstWidth), static_cast<int32_t>(dstHeight), 1};
    vkCmdBlitImage(command, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    const VkImageMemoryBarrier after[2] = {
        generalImageBarrier(dst, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        generalImageBarrier(src, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT)};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 2, after);
}

// Grain loupe: the film runs on the middle of the frame enlarged so that one output pixel is about one pixel of a
// 4096-wide photo (the 12.6 MP JPEG), at least x2. The film model sees it as an enlarger magnification
// (enlargerScale), so grain, halation and diffusion are sized for that print.
constexpr float kLoupePhotoLongEdge = 4096.0f;

// Rawr 17U fork: the idle video viewfinder's gyro stabilisation, the way VideoRecorder::computeStabilizerWarp
// does it for the recording (same engine, record window, crop zoom and limits; causal, as nothing is recorded to
// look ahead for). `full` is the record window in RAW pixels. Render thread only. False: show it unstabilised.
bool idleStabilizerWarp(uint32_t rawWidth, uint32_t rawHeight, const rawrcam::video::VideoKeptArea& keptArea,
                        const rawrcam::video::VideoSourceRect& full, uint32_t outWidth, uint32_t outHeight,
                        rawrcam::geometry::PresentStabilizerWarp& out, bool ownsEngine) {
    using namespace rawrcam::geometry;
    struct State {
        float lambda = 1.0f, roomX = 0.0f, roomY = 0.0f, roomRoll = 0.0f;
        int64_t envNs = 0;
        StabilizerFrameMotion last{};
        int64_t lastNs = 0;
        int32_t even[2] = {0, 0};
        int64_t evenNs = 0;
        float horizonScale = 1.0f;
        int64_t horizonNs = 0;
    };
    static State st;
    auto& engine = stabilizerEngine();
    const auto timing = stabilizerLiveFrame().load();
    if (!engine.enabled() || !(timing.focalPx > 0.0f) || full.width == 0 || full.height == 0 || full.resample ||
        rawWidth == 0 || rawHeight == 0) {
        st = {};
        return false;
    }
    const auto kept = keptArea.valid() ? keptArea : rawrcam::video::VideoKeptArea{0, 0, rawWidth, rawHeight};
    const auto tuning = stabilizerTuning();
    StabilizerGeometryInput geom{};
    geom.rawWidth = rawWidth;
    geom.rawHeight = rawHeight;
    geom.keptX = kept.x;
    geom.keptY = kept.y;
    geom.keptWidth = kept.width;
    geom.keptHeight = kept.height;
    geom.cropX = full.x;
    geom.cropY = full.y;
    geom.sourceWidth = full.width;
    geom.sourceHeight = full.height;
    geom.outputWidth = outWidth;
    geom.outputHeight = outHeight;
    // Rawr 17U fork: as the recording will do it (stabilizerReachHint): 1080p from the 4K crop is warped and zoomed
    // by the 2x pass, so the viewfinder is too; a take on the full path moves in even steps with no zoom, so the
    // viewfinder shows no zoom either. Not known: as before.
    const int reach = stabilizerReachHint().load(std::memory_order_relaxed);
    geom.sensorScale = (reach == 2) ? 1u : (full.reduceCfa ? 2u : 1u);
    geom.warpShaderAvailable = reach != 1;  // the present shader takes any homography
    geom.turnShaderAvailable = reach != 1;
    geom.levelHorizon = engine.levelHorizon() && reach != 1;  // the full path cannot turn the frame
    geom.focalPx = timing.focalPx;
    geom.stabZoom = stabilizerZoomInUse(engine.stabZoom());
    geom.wideRoll = tuning.wideRoll;

    constexpr int32_t kApron = 8;
    const int32_t left = int32_t(geom.cropX) - int32_t(kept.x) - kApron;
    const int32_t right = int32_t(kept.x + kept.width) - int32_t(geom.cropX + geom.sourceWidth) - kApron;
    const int32_t top = int32_t(geom.cropY) - int32_t(kept.y) - kApron;
    const int32_t bottom = int32_t(kept.y + kept.height) - int32_t(geom.cropY + geom.sourceHeight) - kApron;
    const float marginX = float(std::max(0, std::min(left, right)));
    const float marginY = float(std::max(0, std::min(top, bottom)));

    auto query = timing.cropQuery(geom.cropY, geom.sourceHeight, geom.rawHeight, geom.levelHorizon);
    const int64_t gyroOffsetNs = int64_t(tuning.gyroOffsetUs) * 1000;
    if (gyroOffsetNs != 0 && query.midTimeNs > 0) {
        query.midTimeNs += gyroOffsetNs;
        query.rowStartTimeNs += gyroOffsetNs;
        query.rowEndTimeNs += gyroOffsetNs;
    }
    if (geom.levelHorizon) {
        if (query.midTimeNs - st.horizonNs > 500'000'000 || query.midTimeNs < st.horizonNs)
            st.horizonScale = computeHorizonLevelScale(geom.sourceWidth, geom.sourceHeight, marginX, marginY);
        st.horizonNs = query.midTimeNs;
    }
    auto motion = engine.sampleFrame(query, 0);
    // Optical + image stabilisation (geometry/ImagePath.h): OIS stays on and the picture's motion is measured ~20
    // frames late, too late for the screen: the viewfinder shows the OIS alone (as the stock camera's does), with the
    // recording's zoom.
    if (imageStabSettings().on) {
        motion = {};
        st.last = {};  // no held correction either
    }
    bool held = false;
    if (motion.valid) {
        st.last = motion;
        st.lastNs = query.midTimeNs;
    } else if (st.last.valid && query.midTimeNs >= st.lastNs && query.midTimeNs - st.lastNs < 300'000'000) {
        motion = st.last;
        held = true;
    }
    if (query.midTimeNs - st.envNs > 500'000'000 || query.midTimeNs < st.envNs) {
        st.lambda = 1.0f;
        st.roomX = st.roomY = st.roomRoll = 0.0f;
        st.envNs = query.midTimeNs;
    }
    const float envDt = std::clamp(float(query.midTimeNs - st.envNs) * 1.0e-9f, 0.0f, 0.1f);
    st.envNs = query.midTimeNs;
    const float envRecover = 1.0f - std::exp(-envDt / 0.25f);
    const float maxLambda = held ? st.lambda * std::exp(-envDt / 0.3f)
                                 : std::min(1.0f, st.lambda + (1.0f - st.lambda) * envRecover);
    float roomX = 0.0f, roomY = 0.0f, roomRoll = 0.0f;
    const auto plan = solveStabilizerWarp(geom, motion, st.horizonScale, roomX, roomY, roomRoll, maxLambda);
    st.lambda = plan.dampingLambda;
    st.roomX = (st.roomX <= 0.0f || roomX < st.roomX) ? roomX : st.roomX + (roomX - st.roomX) * envRecover;
    st.roomY = (st.roomY <= 0.0f || roomY < st.roomY) ? roomY : st.roomY + (roomY - st.roomY) * envRecover;
    st.roomRoll = (st.roomRoll <= 0.0f || roomRoll < st.roomRoll) ? roomRoll
                                                                  : st.roomRoll + (roomRoll - st.roomRoll) * envRecover;
    if (ownsEngine) engine.setRoom(st.roomX, st.roomY, st.roomRoll);  // a recording sets its own
    if (!plan.active) return false;

    out = {};
    out.active = true;
    out.cu = plan.centerX / float(rawWidth);
    out.cv = plan.centerY / float(rawHeight);
    out.fu = plan.focalPx / float(rawWidth);
    out.fv = plan.focalPx / float(rawHeight);
    out.scale = plan.subpixel ? plan.scale : 1.0f;  // even crop shifts do not zoom
    if (plan.subpixel) {
        // The middle slice: the screen has no rolling-shutter rows to correct one by one.
        constexpr std::size_t mid = (kStabilizerSlices / 2) * 3;
        for (std::size_t r = 0; r < 3; ++r)
            for (std::size_t c = 0; c < 3; ++c) out.rows[r * 3 + c] = plan.warpRows[mid + r][c];
    } else {
        // Even-pixel crop shifts with the recorder's 1.5 px hysteresis (1080p from the 2x Bayer reduction).
        if (query.midTimeNs - st.evenNs > 500'000'000 || query.midTimeNs < st.evenNs) st.even[0] = st.even[1] = 0;
        st.evenNs = query.midTimeNs;
        const float want[2] = {plan.midShiftX, plan.midShiftY};
        const int32_t target[2] = {plan.evenShiftX, plan.evenShiftY};
        for (int i = 0; i < 2; ++i)
            if (std::fabs(want[i] - float(st.even[i])) > 1.5f) st.even[i] = target[i];
        out.rows = {1.0f, 0.0f, float(st.even[0]) / plan.focalPx, 0.0f, 1.0f, float(st.even[1]) / plan.focalPx,
                    0.0f, 0.0f, 1.0f};
    }
    // The lens OIS goes off now, before the press, not 0.3 s into the clip (NativeStabilizer.applied).
    if (ownsEngine) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        stabilizerAppliedNs().store(int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec, std::memory_order_relaxed);
    }
    return true;
}

}  // namespace

RawDevelopRecorder::RawDevelopRecorder(raw_preview::RawPreview& rawPreview, tonemap::TonemapEngine& tonemap,
                                       std::function<std::shared_ptr<spektrafilm_native::SpektraFilm>()> acquireFilm,
                                       rawrcam::diagnostics::PipelineDiagnostics& diagnostics,
                                       rawrcam::diagnostics::RawIntegrityProbe& integrityProbe,
                                       rawrcam::monitoring::MonitoringOverlayProcessor& monitoringOverlay,
                                       rawrcam::monitoring::ImageScopesProcessor& imageScopes,
                                       rawrcam::presentation::SwapchainRenderer& presentation,
                                       rawrcam::diagnostics::GpuTimingTracker& performance, Audit audit,
                                       rawr::local_tone::ExposureFusionProcessor* localTone,
                                       rawrcam::develop::rendered::DynamicRangeStage* dynamicRange,
                                       std::function<std::optional<tonemap_integration::LookDynamicRange>()> lookDynamicRange,
                                       std::function<void(const color::DcpProfilePtr&)> onDcpProfile)
    : rawPreview_(rawPreview),
      tonemap_(tonemap),
      acquireFilm_(std::move(acquireFilm)),
      diagnostics_(diagnostics),
      integrityProbe_(integrityProbe),
      monitor_(monitoringOverlay, imageScopes, presentation, performance),
      performance_(performance),
      audit_(std::move(audit)),
      localTone_(localTone),
      dynamicRange_(dynamicRange),
      lookDynamicRange_(std::move(lookDynamicRange)),
      onDcpProfile_(std::move(onDcpProfile)) {}

RawDevelopRecordResult RawDevelopRecorder::record(const RawDevelopRecordInput& in, uint32_t auditSubmitCount) const {
    auto& slot = in.slot;
    const MonitorFrame monitorFrame{slot.command,
                                    in.slotIndex,
                                    in.swapImageIndex,
                                    in.previewWidth,
                                    in.previewHeight,
                                    slot.linear.image,
                                    slot.tonemapped.image,
                                    slot.linear.view,
                                    slot.tonemapped.view,
                                    in.diagnosticMode,
                                    in.sensorOrientationDegrees,
                                    in.displayRotationDegrees,
                                    in.scopeDeviceRotationDegrees,
                                    in.renderedExposureFeedbackEnabled,
                                    in.tonemapParams.shadowLiftEV,
                                    in.tonemapParams.blackPointEV};

    const bool rawStorageViz = in.diagnosticMode == 7u;
    const bool rawSampledViz = in.diagnosticMode == 8u;
    const bool zeroCopySweep = in.diagnosticMode >= 11u && in.diagnosticMode <= 15u;
    const bool separateTransferReference = zeroCopySweep && in.raw.referenceTransferAvailable;
    // Mode 16 runs the production bridge path plus a byte-addressed
    // buffer-view parity probe of the same camera AHB (no sampler involved).
    const bool bufferImportParity = in.diagnosticMode == 16u;
    // The multiframe ring consumes the owned bridge copy, so the bridge must
    // be filled even when experimentalZeroCopy would otherwise skip the
    // transfer path entirely. Preview keeps reading the import buffer
    // (useBufferDirect) while the bridge feeds the ring.
    const bool multiframeBridgeFill = in.diagnosticMode == 0u && in.multiframeEnabled && in.experimentalZeroCopy;
    const bool rawTransferCopy = (in.diagnosticMode == 0u && !in.experimentalZeroCopy) || in.diagnosticMode == 9u ||
                                 zeroCopySweep || bufferImportParity || multiframeBridgeFill;
    const VkPipelineStageFlags rawReadStage =
        separateTransferReference
            ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
            : (rawTransferCopy ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    const VkAccessFlags rawReadAccess =
        separateTransferReference ? VK_ACCESS_SHADER_READ_BIT
                                  : (rawTransferCopy ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT);

    bool multiframePushed = false;
    acquireRawInputImage(slot.command, in.raw, in.queueFamily, rawReadStage, rawReadAccess);
    if (separateTransferReference) {
        rawrcam::vulkan::acquireForeignImage(slot.command, in.raw.referenceTransferImage, in.queueFamily,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (zeroCopySweep && in.raw.linearCandidateAvailable) {
        rawrcam::vulkan::acquireForeignImage(slot.command, in.raw.linearImage, in.queueFamily,
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (in.diagnosticMode == 15u && in.raw.externalFormatCandidateAvailable) {
        rawrcam::vulkan::acquireForeignImage(slot.command, in.raw.externalFormatImage, in.queueFamily,
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    if (in.diagnosticMode == 15u && in.raw.drmCandidateAvailable) {
        rawrcam::vulkan::acquireForeignImage(slot.command, in.raw.drmImage, in.queueFamily,
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    const bool repeatProbe = (auditSubmitCount < 6u) && in.diagnosticMode == 0u;
    performance_.beginFrame(slot.command, in.slotIndex, repeatProbe);

    if (rawStorageViz || rawSampledViz) {
        performance_.markRawInputReady(slot.command, in.slotIndex);
        performance_.markVideoProcessBegin(slot.command, in.slotIndex, false);
        performance_.markVideoProcessDone(slot.command, in.slotIndex);
        diagnostics_.recordRawVisualization(slot.command, in.slotIndex, in.raw.view, rawSampledViz, in.black, in.white);
        performance_.markRawDone(slot.command, in.slotIndex);
        performance_.markTonemapInputReady(slot.command, in.slotIndex);
        performance_.markTonemapDone(slot.command, in.slotIndex);
        performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
        performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
        releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_SHADER_READ_BIT);
        auto diagnosticMonitor = monitorFrame;
        diagnosticMonitor.overlayPresentationEnabled = false;
        monitor_.present(diagnosticMonitor);
        performance_.markScopesDone(slot.command, in.slotIndex);
        performance_.markOverlayDone(slot.command, in.slotIndex);
        performance_.markPresentationDone(slot.command, in.slotIndex);
        performance_.markFrameDone(slot.command, in.slotIndex);
        return {rawReadStage, multiframePushed};
    }

    VkImageView rawPreviewInputView = in.raw.view;
    const VkImage transferOracleImage = separateTransferReference ? in.raw.referenceTransferImage : in.raw.image;
    // Buffer-direct ingress: demosaic reads the imported AHB words
    // (exact on every stride); the bridge copy is then redundant. Active in
    // production and in the mode-16 parity harness whenever the buffer import
    // succeeded; otherwise the legacy bridge path runs unchanged.
    const bool useBufferDirect = (in.diagnosticMode == 0u || in.diagnosticMode == 16u) && in.raw.importBufferAvailable;
    // The multiframe ring consumes the owned copy, so the bridge must run
    // whenever multiframe is enabled even though compute reads the buffer.
    const bool skipBridgeCopy = in.diagnosticMode == 0u && in.raw.importBufferAvailable && !in.multiframeEnabled;
    // Bridge was released at configure time (e.g. multiframe enabled
    // mid-session without reconfigure) but preview can still use the import
    // buffer: keep preview alive and let the ring starve into a single-frame
    // fallback (coordinator logs MULTIFRAME_RING_STARVED) instead of dropping
    // every frame until the next reconfigure.
    const bool bridgeMissingPreviewOnly =
        in.diagnosticMode == 0u && useBufferDirect && !skipBridgeCopy && slot.rawCopy.image == VK_NULL_HANDLE;
    // In production the bridge copies from the import buffer, addressed by the
    // AHB row stride: the R16 image import can bind yet sample with the
    // driver's own pitch (e.g. 4096 for 4080-px rows), striping the ring.
    const bool bridgeFromBuffer = in.diagnosticMode == 0u && useBufferDirect;
    // The ring can read the import buffer itself: no bridge copy at all (the bridge exists only to feed the ring here).
    const bool ringFromBuffer = bridgeFromBuffer && in.multiframeEnabled && static_cast<bool>(in.pushMultiframeFromBuffer);
    if (useBufferDirect) {
        // Imported camera memory was written externally; make it visible to
        // the bridge copy and the compute stages that read it below. Covers
        // demosaic and (in mode 16) the parity probe's own dispatch as well.
        VkBufferMemoryBarrier importBarrier{};
        importBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        importBarrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        importBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        importBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        importBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        importBarrier.buffer = in.raw.importBuffer;
        importBarrier.offset = 0;
        importBarrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1,
                             &importBarrier, 0, nullptr);
    }
    if (in.diagnosticMode == 6u) {
        if (slot.rawCopy.image == VK_NULL_HANDLE)
            throw std::runtime_error(
                "raw_copy visualization requested without owned image (relaunch in this diagnostic mode)");
        diagnostics_.recordRawCopy(slot.command, in.slotIndex, in.raw.view);
        rawrcam::vulkan::computeWriteToComputeRead(slot.command, slot.rawCopy.image);
        releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_SHADER_READ_BIT);
        rawPreviewInputView = slot.rawCopy.view;
    } else if (rawTransferCopy) {
        if (auditSubmitCount < kPipelineAuditFrames && audit_) {
            audit_("PIPELINE_RAW_TRANSFER_RECORDED generation=" + std::to_string(in.generation) +
                   " timestampNs=" + std::to_string(in.timestampNs) + " raw=" + std::to_string(in.rawWidth) + "x" +
                   std::to_string(in.rawHeight));
        }
        if (in.diagnosticMode == 15u && in.raw.copyBufferAvailable)
            integrityProbe_.beginProductionRawBenchmark(slot.command, in.slotIndex);
        if (ringFromBuffer) {
            in.pushMultiframeFromBuffer(in.raw.importBuffer, in.raw.importBufferStridePixels);
            multiframePushed = true;
            if (auditSubmitCount < 3u && audit_) {
                audit_("MULTIFRAME_RING_FROM_BUFFER generation=" + std::to_string(in.generation) +
                       " timestampNs=" + std::to_string(in.timestampNs) +
                       " stridePixels=" + std::to_string(in.raw.importBufferStridePixels) + " bridgeSkipped=true");
            }
        } else if (skipBridgeCopy || bridgeMissingPreviewOnly) {
            if (auditSubmitCount < 3u && audit_) {
                if (bridgeMissingPreviewOnly) {
                    audit_("MULTIFRAME_BRIDGE_MISSING generation=" + std::to_string(in.generation) +
                           " timestampNs=" + std::to_string(in.timestampNs) + " fallback=preview_only_single_frame");
                } else {
                    audit_("RAW_INGRESS_BUFFER_DIRECT generation=" + std::to_string(in.generation) +
                           " stridePixels=" + std::to_string(in.raw.importBufferStridePixels) + " bridgeSkipped=true");
                }
            }
        } else {
            if (slot.rawCopy.image == VK_NULL_HANDLE)
                throw std::runtime_error(
                    "bridge copy requested without owned image (bridge image "
                    "released; relaunch/reconfigure the session with multiframe enabled "
                    "so FRAME_SLOTS_BRIDGE_COPY is retained)");
            if (multiframeBridgeFill && auditSubmitCount < 3u && audit_) {
                audit_("MULTIFRAME_BRIDGE_FILL generation=" + std::to_string(in.generation) +
                       " timestampNs=" + std::to_string(in.timestampNs) + " zeroCopyBackground=true" +
                       " source=" + (bridgeFromBuffer ? "import_buffer" : "import_image"));
            }
            if (bridgeFromBuffer) {
                VkBufferImageCopy region{};
                region.bufferRowLength = in.raw.importBufferStridePixels;
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {in.rawWidth, in.rawHeight, 1};
                vkCmdCopyBufferToImage(slot.command, in.raw.importBuffer, slot.rawCopy.image, VK_IMAGE_LAYOUT_GENERAL,
                                       1, &region);
            } else {
                rawrcam::vulkan::recordImageCopy(slot.command, transferOracleImage, slot.rawCopy.image, in.rawWidth,
                                                 in.rawHeight);
            }
            rawrcam::vulkan::transferWriteToComputeRead(slot.command, slot.rawCopy.image);
        }
        if (zeroCopySweep) {
            if (!separateTransferReference) {
                VkImageMemoryBarrier directRead{};
                directRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                directRead.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                directRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                directRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                directRead.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                directRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                directRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                directRead.image = in.raw.image;
                directRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &directRead);
            }
        } else {
            releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_ACCESS_TRANSFER_READ_BIT);
        }
        // Without the bridge the owned copy is stale; point image consumers
        // at the fresh import (compute stages read the buffer instead).
        rawPreviewInputView =
            (skipBridgeCopy || bridgeMissingPreviewOnly || ringFromBuffer) ? in.raw.view : slot.rawCopy.view;
    }
    if (bufferImportParity && in.raw.importBufferAvailable) {
        integrityProbe_.recordBufferImportParity(slot.command, slot.rawCopy.view, in.raw.importBuffer,
                                                 in.raw.importBufferStridePixels, in.slotIndex, in.timestampNs);
    }

    performance_.markRawInputReady(slot.command, in.slotIndex);

    performance_.markVideoProcessBegin(slot.command, in.slotIndex, static_cast<bool>(in.recordPrimaryVideo));
    if (in.recordPrimaryVideo) in.recordPrimaryVideo();
    performance_.markVideoProcessDone(slot.command, in.slotIndex);

    if (!in.presentationEnabled && in.diagnosticMode == 0u) {
        // A temporarily unavailable viewfinder must not consume the rest of
        // this frame's GPU budget. The encoder work above is already recorded.
        if (!rawTransferCopy) {
            releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_ACCESS_SHADER_READ_BIT);
        }
        performance_.markRawDone(slot.command, in.slotIndex);
        performance_.markTonemapInputReady(slot.command, in.slotIndex);
        performance_.markTonemapDone(slot.command, in.slotIndex);
        performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
        performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
        performance_.markScopesDone(slot.command, in.slotIndex);
        performance_.markOverlayDone(slot.command, in.slotIndex);
        performance_.markPresentationDone(slot.command, in.slotIndex);
        performance_.markFrameDone(slot.command, in.slotIndex);
        return {rawReadStage, multiframePushed};
    }

    raw_preview::RawFrameParameters params{};
    for (size_t i = 0; i < 4; ++i) {
        params.blackLevel[i] = in.black[i];
        params.whiteBalance[i] = in.whiteBalance[i];
    }
    params.whiteLevel = in.white;
    params.pattern = static_cast<raw_preview::BayerPattern>(in.cfa);
    params.highlightReconstructionEnabled = in.highlightReconstructionEnabled;
    params.highlightMethod = in.highlightMethod;
    params.highlightThreshold = in.highlightThreshold;
    params.highlightCompression = in.highlightCompression;
    params.bypassHighlightTone = in.tonemapParams.renderTransform != tonemap::RenderTransform::Existing;
    // The tone tap must see the exposure of the render that follows it: film
    // folds render exposure into its own exposure EV.
    const std::shared_ptr<spektrafilm_native::SpektraFilm> film = acquireFilm_();
    const bool useFilm = in.diagnosticMode == 0u && in.filmEnabled && film != nullptr;
    params.highlightExposureGain =
        useFilm ? std::exp2(rawrcam::color::filmExposureEv(in.filmLook, in.tonemapParams.aePostGain, in.tonemapParams.exposureEV))
                : std::max(in.tonemapParams.aePostGain * std::exp2(in.tonemapParams.exposureEV), 1.0e-6f);
    raw_preview::RawPreviewRecordInfo rawRecord{};
    rawRecord.commandBuffer = slot.command;
    if (const auto pool = performance_.rawCfaQueryPool(); pool != VK_NULL_HANDLE) {
        rawRecord.cfaTimingPool = pool;
        rawRecord.cfaTimingQuery = performance_.rawCfaQueryIndex(in.slotIndex);
        rawRecord.highlightPrepareTimingQuery = performance_.rawHighlightPrepareQueryIndex(in.slotIndex);
        rawRecord.guideSeedTimingQuery = performance_.rawGuideSeedQueryIndex(in.slotIndex);
        rawRecord.guidePropagationTimingQuery = performance_.rawGuidePropagationQueryIndex(in.slotIndex);
    }
    rawRecord.inputRawR16UintView = rawPreviewInputView;
    rawRecord.inputRawImportBuffer = useBufferDirect ? in.raw.importBuffer : VK_NULL_HANDLE;
    rawRecord.inputRawStridePixels = useBufferDirect ? in.raw.importBufferStridePixels : 0u;
    rawRecord.outputLinearRgba16fView = slot.linear.view;
    // Always retain sensor-domain clipping provenance. RAW overlays and the
    // post-RGB recovery share this classification; the reconstruction toggle
    // does not alter what the sensor reported as clipped.
    rawRecord.outputCfaStateR16UintView = monitor_.rawStateView(in.slotIndex);
    rawRecord.width = in.rawWidth;
    rawRecord.height = in.rawHeight;
    // The preview is the RAW binned by 2 * cellScale (RealtimePipeline picks it).
    rawRecord.cellScale = std::max(1u, in.rawWidth / std::max(1u, 2u * in.previewWidth));
    // Audit 10: RawPreview's per-output caches (Inpaint Opposed images, highlight guide) follow the slot images, which
    // may be wider than this lens's output (debug.rawr.vf_max_extent), so a wider lens never overruns them.
    rawRecord.outputCapacityWidth = slot.linear.width;
    rawRecord.outputCapacityHeight = slot.linear.height;
    rawRecord.parameters = params;
    if (in.lensShadingCorrectionEnabled && !in.metadata.lensShadingMap.empty()) {
        if (auditSubmitCount < 3u && audit_) {
            const auto mm = std::minmax_element(in.metadata.lensShadingMap.begin(), in.metadata.lensShadingMap.end());
            audit_("LENS_SHADING_GPU_ACTIVE map=" + std::to_string(in.metadata.lensShadingMapWidth) + "x" +
                   std::to_string(in.metadata.lensShadingMapHeight) + " gainMin=" + std::to_string(*mm.first) +
                   " gainMax=" + std::to_string(*mm.second) + " domain=post_black_pre_wb fused=true");
        }
        rawRecord.lensShadingMapWidth = in.metadata.lensShadingMapWidth;
        rawRecord.lensShadingMapHeight = in.metadata.lensShadingMapHeight;
        rawRecord.lensShadingMap = in.metadata.lensShadingMap.data();
        rawRecord.lensShadingMapFloatCount = in.metadata.lensShadingMap.size();
    }
    const raw_preview::RawPreviewRecordResult previewResult = rawPreview_.record(rawRecord);
    // Display input: the linear image, or its SDR highlight-compressed copy
    // under Inpaint Opposed. RAW-domain consumers keep reading slot.linear.
    // The linear test pattern (diagnostic mode 3) replaces the preview content.
    const bool displaySdr = previewResult.sdrImage != VK_NULL_HANDLE && in.diagnosticMode != 3u;
    const VkImage displayImage = displaySdr ? previewResult.sdrImage : slot.linear.image;
    const VkImageView displayView = displaySdr ? previewResult.sdrView : slot.linear.view;
    if (in.diagnosticMode == 15u && in.raw.copyBufferAvailable) {
        integrityProbe_.endProductionRawBenchmark(slot.command, in.slotIndex);
        rawrcam::diagnostics::RawIntegrityProbe::BufferPreviewParams bufferParams{};
        for (size_t i = 0; i < 4; ++i) {
            bufferParams.black[i] = params.blackLevel[i];
            bufferParams.whiteBalance[i] = params.whiteBalance[i];
        }
        bufferParams.whiteLevel = params.whiteLevel;
        bufferParams.clipThreshold = params.clipThreshold;
        bufferParams.edgeStrength = params.edgeStrength;
        bufferParams.chromaBlend = params.chromaBlend;
        bufferParams.highlightWarningThreshold = params.highlightWarningThreshold;
        bufferParams.shadowWarningThreshold = params.shadowWarningThreshold;
        bufferParams.pattern = static_cast<uint32_t>(params.pattern);
        integrityProbe_.recordBufferPreviewBenchmark(slot.command, in.slotIndex, transferOracleImage, in.raw.copyBuffer,
                                                     bufferParams);
    }
    if (auditSubmitCount < kPipelineAuditFrames && audit_) {
        audit_("PIPELINE_RAW_PREVIEW_RECORDED generation=" + std::to_string(in.generation) +
               " timestampNs=" + std::to_string(in.timestampNs) + " input=" + std::to_string(rawRecord.width) + "x" +
               std::to_string(rawRecord.height) + " whiteLevel=" + std::to_string(params.whiteLevel));
    }
    performance_.markRawDone(slot.command, in.slotIndex);

    if (in.diagnosticMode == 3u) {
        rawrcam::vulkan::computeWriteToComputeWrite(slot.command, slot.linear.image);
        diagnostics_.recordLinearPattern(slot.command, in.slotIndex);
    }

    VkImageMemoryBarrier linearBarrier{};
    linearBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    linearBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    linearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    linearBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    linearBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    linearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    linearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    linearBarrier.image = slot.linear.image;
    linearBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier displayBarrier = linearBarrier;
    displayBarrier.image = displayImage;
    const VkImageMemoryBarrier linearBarriers[2] = {linearBarrier, displayBarrier};
    vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, displayImage == slot.linear.image ? 1u : 2u, linearBarriers);

    if (in.sceneExposureEnabled && in.diagnosticMode == 0u) {
        recordSceneExposure(slot.command, in.slotIndex, slot.linear.view, in.previewWidth, in.previewHeight,
                            in.sensorToLinearSrgb, in.whiteBalance, in.sceneSpot, in.sceneWeighting, in.sceneFocus,
                            in.sceneSample, in.meterScale);
    }

    if (onDcpProfile_) onDcpProfile_(in.metadata.cameraContext ? in.metadata.cameraContext->dcpProfile : nullptr);
    if (in.diagnosticMode == 0u && in.metadata.cameraContext && in.metadata.cameraContext->dcpProfile) {
        if (!slot.dcpStage) slot.dcpStage = std::make_unique<develop::rendered::DcpRenderStage>(slot.physicalDevice, slot.device);
        const auto color = color::deriveFrameColorTransform(in.metadata, color::PreviewColorMode::Auto);
        slot.dcpStage->record(slot.command, in.metadata.cameraContext->dcpProfile, in.sensorToLinearSrgb,
                              color.calibrationWeight1, in.previewWidth, in.previewHeight, slot.linear.view, displayView,
                              !tonemap_.lookEngine());
    }

    // Look engine: the look's Dynamic Range stage (dehaze + local Laplacian) in fusion's place, on the same two
    // images, applied with the slot's previous frame's plan (stills plan from the image itself).
    if (tonemap_.lookEngine()) {
        const auto look = lookDynamicRange_ ? lookDynamicRange_() : std::nullopt;
        if (dynamicRange_ && in.diagnosticMode == 0u && look && look->active()) {
            develop::rendered::DynamicRangeTargets targets{};
            targets.width = in.previewWidth;
            targets.height = in.previewHeight;
            targets.first = {slot.linear.image, slot.linear.view};
            if (displayImage != slot.linear.image) targets.second = {displayImage, displayView};
            const auto luma = develop::rendered::dynamicRangeLuma(
                composeCameraToAp1(in.sensorToLinearSrgb),
                in.tonemapParams.aePostGain * std::exp2(in.tonemapParams.exposureEV));
            const auto dr = dynamicRange_->recordRealtime(slot.command, in.slotIndex, targets, luma, *look);
            if (auditSubmitCount < kPipelineAuditFrames && audit_) {
                audit_("PIPELINE_DYNAMIC_RANGE slot=" + std::to_string(in.slotIndex) +
                       " target=" + std::to_string(look->target) + " shadows=" + std::to_string(look->shadows) +
                       " highlights=" + std::to_string(look->highlights) + " detail=" + std::to_string(look->detail) +
                       " dehaze=" + std::to_string(look->dehazeStrength) + " recorded=" + (dr.dehaze ? "dehaze," : "") +
                       (dr.analysed ? "analyse," : "") + (dr.applied ? "apply" : "") + (dr.identity ? "identity" : "") +
                       " baseRange=" + std::to_string(dr.stats.baseRange) + " beta=" + std::to_string(dr.plan.beta) +
                       " anchors=" + std::to_string(dr.plan.anchors) +
                       " targets=" + (targets.second.view ? "2" : "1"));
            }
        } else if (dynamicRange_) {
            dynamicRange_->skip(in.slotIndex);
        }
    }

    // Local tone mapping (exposure fusion): after the scene meter read the
    // unlifted linear image, before film/tonemap; in place on the display
    // input and the linear image (stills apply it to both copies too).
    const auto& localTone = in.tonemapParams.localTone;
    if (localTone_ && in.diagnosticMode == 0u && !tonemap_.lookEngine() &&
        rawr::local_tone::fusionActive(localTone.shadowsEv)) {
        VkMemoryBarrier readDone{};
        readDone.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        readDone.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        readDone.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             1, &readDone, 0, nullptr, 0, nullptr);
        rawr::local_tone::FusionRecordInfo lt{};
        lt.commandBuffer = slot.command;
        lt.width = in.previewWidth;
        lt.height = in.previewHeight;
        lt.measure = {slot.linear.image, slot.linear.view};
        lt.targets[0] = lt.measure;
        lt.targetCount = 1;
        if (displayImage != slot.linear.image) {
            lt.targets[1] = {displayImage, displayView};
            lt.targetCount = 2;
        }
        lt.cameraToWorking = composeCameraToAp1(in.sensorToLinearSrgb);
        lt.renderGain = in.tonemapParams.aePostGain * std::exp2(in.tonemapParams.exposureEV);
        lt.params = rawr::local_tone::fusionParams(localTone.shadowsEv, localTone.highlightsEv, localTone.sigma, localTone.coarsestMip, localTone.boostLocalContrast != 0,
                                                       localTone.shadowDetail);
        lt.slot = in.slotIndex;
        localTone_->record(lt);
    }

    performance_.markTonemapInputReady(slot.command, in.slotIndex);

    // The look stage (film or tonemap) runs at the preview size divided by
    // the viewfinder divisor, then upscales into slot.tonemapped so every
    // downstream consumer (scopes, overlay, probe, presentation) works
    // unchanged. slot.linear stays at preview size: peaking and RAW-domain
    // overlays keep full detail. Film never runs above half preview size
    // (2 = its quarter-res default; the scaled images are sized for that).
    // `film` (snapshotted above, before the RAW record) keeps the engine alive
    // for this frame even if it is retired on another thread mid-record.
    const uint32_t lookDivisor = std::clamp(in.viewfinderDivisor, useFilm ? 2u : 1u, 4u);
    const uint32_t lookWidth = std::max(1u, in.previewWidth / lookDivisor);
    const uint32_t lookHeight = std::max(1u, in.previewHeight / lookDivisor);
    if (useFilm) {
        // Linear -> film input (linear filter blit at the divisor scale).
        recordScaledBlit(slot.command, displayImage, in.previewWidth, in.previewHeight, VK_ACCESS_SHADER_WRITE_BIT,
                         slot.lookScaledLinear.image, lookWidth, lookHeight, 0);

        spektrafilm_native::SpektraFilmRecordInfo filmRecord{};
        filmRecord.commandBuffer = slot.command;
        filmRecord.input = {slot.lookScaledLinear.view, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL,
                            lookWidth, lookHeight};
        filmRecord.output = {slot.lookScaledOut.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL, lookWidth,
                             lookHeight};
        filmRecord.frameSlot = in.slotIndex;
        filmRecord.look = in.filmLook;
        filmRecord.timeSec = static_cast<double>(in.timestampNs) / 1e9;
        // Realtime only: diffusion components move to the reduced-resolution
        // blur 4x sooner (-27% frame time on the heavy look, <=2/255 change).
        // Stills keep the exact path (bias 1).
        filmRecord.diffusionDownsampleBias = 4.0f;
        filmRecord.look.filmExposureEv = rawrcam::color::filmExposureEv(in.filmLook, in.tonemapParams.aePostGain,
                                                                in.tonemapParams.exposureEV);
        filmRecord.adaptiveTone = {in.tonemapParams.adaptiveTone.liftEv, in.tonemapParams.adaptiveTone.keyEv,
                                   in.tonemapParams.adaptiveTone.highlightEv, in.tonemapParams.aePostGain};
        // The film input buffer holds sensor-native linear; the film model
        // declares LinearRec709 input, so convert on load (same matrix the
        // tonemap path uses in-shader).
        static_assert(sizeof(filmRecord.sensorToLinearSrgb) == sizeof(in.sensorToLinearSrgb),
                      "sensor matrix size mismatch");
        std::memcpy(filmRecord.sensorToLinearSrgb, in.sensorToLinearSrgb.data(), sizeof(filmRecord.sensorToLinearSrgb));
        // False only when the fallback below ran instead of the film chain.
        bool filmOk = true;
        try {
            film->record(filmRecord);
        } catch (const std::exception& e) {
            // Never let a bad look kill preview: fall back to tonemap for
            // this frame at full preview size, straight into slot.tonemapped.
            if (audit_) audit_(std::string("PIPELINE_FILM_SIM_FALLBACK error=") + e.what());
            const auto cameraToAp1 = composeCameraToAp1(in.sensorToLinearSrgb);
            tonemap::TonemapRecordInfo toneRecord{};
            toneRecord.commandBuffer = slot.command;
            toneRecord.input = {displayView, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, in.previewWidth,
                                in.previewHeight};
            toneRecord.output = {slot.tonemapped.view, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_LAYOUT_GENERAL,
                                 in.previewWidth, in.previewHeight};
            toneRecord.frameSlot = in.slotIndex;
            toneRecord.cameraToWorkingColumnMajor3x3 = cameraToAp1.data();
            toneRecord.params = in.tonemapParams;
            tonemap_.record(toneRecord);
            performance_.markTonemapDone(slot.command, in.slotIndex);
            performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
            performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
            filmOk = false;
        }
        if (filmOk) {
            recordScaledBlit(slot.command, slot.lookScaledOut.image, lookWidth, lookHeight, VK_ACCESS_SHADER_WRITE_BIT,
                             slot.tonemapped.image, in.previewWidth, in.previewHeight,
                             VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
            // Rawr 17U fork: split compare - the held card's engine renders the same input again and its second
            // half goes over the second half of the frame (its own frame slots, so both looks stay intact).
            if (acquireCompare_) {
                const auto compare = acquireCompare_();
                if (compare.engine) {
                    auto compareRecord = filmRecord;
                    compareRecord.look = compare.look;
                    compareRecord.look.filmExposureEv = rawrcam::color::filmExposureEv(
                        compare.look, in.tonemapParams.aePostGain, in.tonemapParams.exposureEV);
                    try {
                        if (compare.mode == 2) {
                            // grain loupe: the film input becomes the middle of the frame, enlarged
                            const float zoom = std::max(2.0f, kLoupePhotoLongEdge /
                                                                  static_cast<float>(std::max(lookWidth, lookHeight)));
                            const uint32_t cropW = std::max(1u, static_cast<uint32_t>(in.previewWidth / zoom));
                            const uint32_t cropH = std::max(1u, static_cast<uint32_t>(in.previewHeight / zoom));
                            recordCenterCropBlit(slot.command, displayImage, in.previewWidth, in.previewHeight, cropW,
                                                 cropH, VK_ACCESS_SHADER_WRITE_BIT, slot.lookScaledLinear.image,
                                                 lookWidth, lookHeight, VK_ACCESS_SHADER_READ_BIT);
                            compareRecord.look.enlargerScale = std::clamp(compare.look.enlargerScale * zoom, 1.0f, 32.0f);
                            compareRecord.look.enlargerOffsetXPercent = 0.0f;
                            compareRecord.look.enlargerOffsetYPercent = 0.0f;
                        }
                        compare.engine->record(compareRecord);
                        // whole viewfinder (halation) or loupe: the held look over the whole frame
                        if (compare.mode != 0)
                            recordScaledBlit(slot.command, slot.lookScaledOut.image, lookWidth, lookHeight,
                                             VK_ACCESS_SHADER_WRITE_BIT, slot.tonemapped.image, in.previewWidth,
                                             in.previewHeight, VK_ACCESS_SHADER_READ_BIT);
                        else recordSecondHalfBlit(slot.command, slot.lookScaledOut.image, lookWidth, lookHeight,
                                             VK_ACCESS_SHADER_WRITE_BIT, slot.tonemapped.image, in.previewWidth,
                                             in.previewHeight, VK_ACCESS_SHADER_READ_BIT);
                    } catch (const std::exception& e) {
                        if (audit_) audit_(std::string("PIPELINE_FILM_COMPARE_FALLBACK error=") + e.what());
                    }
                }
            }
            performance_.markTonemapDone(slot.command, in.slotIndex);
            performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
            performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
            if (filmOk && auditSubmitCount < kPipelineAuditFrames && audit_) {
                audit_("PIPELINE_FILM_SIM_RECORDED generation=" + std::to_string(in.generation) +
                       " timestampNs=" + std::to_string(in.timestampNs) + " input=" + std::to_string(lookWidth) + "x" +
                       std::to_string(lookHeight));
            }
        }  // end if (filmOk): upscale film output, else fallback already ran
    } else {
        const bool scaled = lookDivisor > 1u;
        if (scaled) {
            recordScaledBlit(slot.command, displayImage, in.previewWidth, in.previewHeight, VK_ACCESS_SHADER_WRITE_BIT,
                             slot.lookScaledLinear.image, lookWidth, lookHeight, 0);
        }
        const VkImage toneTarget = scaled ? slot.lookScaledOut.image : slot.tonemapped.image;
        const auto cameraToAp1 = composeCameraToAp1(in.sensorToLinearSrgb);
        tonemap::TonemapRecordInfo toneRecord{};
        toneRecord.commandBuffer = slot.command;
        toneRecord.input = {scaled ? slot.lookScaledLinear.view : displayView, VK_FORMAT_R16G16B16A16_SFLOAT,
                            VK_IMAGE_LAYOUT_GENERAL, lookWidth, lookHeight};
        toneRecord.output = {scaled ? slot.lookScaledOut.view : slot.tonemapped.view, VK_FORMAT_R8G8B8A8_UNORM,
                             VK_IMAGE_LAYOUT_GENERAL, lookWidth, lookHeight};
        toneRecord.frameSlot = in.slotIndex;
        toneRecord.cameraToWorkingColumnMajor3x3 = cameraToAp1.data();
        toneRecord.params = in.tonemapParams;
        tonemap_.record(toneRecord);
        if (scaled) {
            recordScaledBlit(slot.command, slot.lookScaledOut.image, lookWidth, lookHeight, VK_ACCESS_SHADER_WRITE_BIT,
                             slot.tonemapped.image, in.previewWidth, in.previewHeight,
                             VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
        }
        performance_.markTonemapDone(slot.command, in.slotIndex);
        if (repeatProbe) {
            // Timing probe: repeats the tonemap dispatch only.
            rawrcam::vulkan::computeWriteToComputeWrite(slot.command, toneTarget);
            performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
            tonemap_.record(toneRecord);
            performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
        } else {
            performance_.markTonemapRepeatInputReady(slot.command, in.slotIndex);
            performance_.markTonemapRepeatDone(slot.command, in.slotIndex);
        }
    }  // else: tonemap path

    {
        // 17U: scopes skip padded bottom/right raw edges (the 512 blank rows of
        // the 60 fps modes). Top/left padding, if any, is still sampled.
        MonitorFrame scopeFrame = monitorFrame;
        // Audit 10: this lens's extent, not the images' (0 = the whole image, whose right-hand columns a narrower
        // lens leaves unwritten under debug.rawr.vf_max_extent).
        scopeFrame.scopeWidth = in.previewWidth;
        scopeFrame.scopeHeight = in.previewHeight;
        const auto* context = in.metadata.cameraContext.get();
        if (in.diagnosticMode == 0u && context && in.rawWidth && in.rawHeight) {
            const auto kept = rawrcam::video::contextKeptArea(in.rawWidth, in.rawHeight, *context, in.videoHighFps);
            if (kept.valid()) {
                const uint64_t right = uint64_t(kept.x) + kept.width, bottom = uint64_t(kept.y) + kept.height;
                if (right < in.rawWidth || bottom < in.rawHeight) {
                    scopeFrame.scopeWidth = std::max<uint32_t>(1u, uint32_t(right * in.previewWidth / in.rawWidth));
                    scopeFrame.scopeHeight = std::max<uint32_t>(1u, uint32_t(bottom * in.previewHeight / in.rawHeight));
                }
            }
        }
        // Peaking reads the look image, which ran at 1/lookDivisor and was upscaled: tell it how much
        // (from apos-fandango's rawr-xiaomi14u 13ca6b92).
        scopeFrame.focusDetailScale = static_cast<float>(lookDivisor);
        monitor_.recordOverlays(scopeFrame);
    }

    if (in.diagnosticMode == 2u) {
        rawrcam::vulkan::computeWriteToComputeWrite(slot.command, slot.tonemapped.image);
        diagnostics_.recordTonePattern(slot.command, in.slotIndex);
    }

    if (integrityProbe_.readyForCapture() &&
        rawrcam::diagnostics::RawIntegrityProbePolicy::shouldCapture(in.diagnosticMode)) {
        rawrcam::diagnostics::RawIntegrityProbe::AdvancedCandidates advanced{};
        if (in.diagnosticMode == 15u) {
            advanced.drmImage = in.raw.drmImage;
            advanced.drmView = in.raw.drmView;
            advanced.drmUsage = in.raw.drmUsage;
            advanced.drmAvailable = in.raw.drmCandidateAvailable;
            advanced.copyBuffer = in.raw.copyBuffer;
            advanced.copyBufferAvailable = in.raw.copyBufferAvailable;
            advanced.externalFormatImage = in.raw.externalFormatImage;
            advanced.externalFormatAvailable = in.raw.externalFormatCandidateAvailable;
            advanced.externalFormat = in.raw.externalFormat;
            advanced.externalFormatFeatures = in.raw.externalFormatFeatures;
            advanced.externalComponents = in.raw.externalComponents;
            advanced.externalModel = in.raw.externalSuggestedModel;
            advanced.externalRange = in.raw.externalSuggestedRange;
            advanced.externalX = in.raw.externalSuggestedX;
            advanced.externalY = in.raw.externalSuggestedY;
        }
        integrityProbe_.record(slot.command, zeroCopySweep ? in.raw.view : rawPreviewInputView, rawPreviewInputView,
                               zeroCopySweep, in.raw.linearCandidateAvailable ? in.raw.linearView : rawPreviewInputView,
                               zeroCopySweep && in.raw.linearCandidateAvailable, advanced, slot.linear.view,
                               slot.tonemapped.view, slot.linear.image, slot.tonemapped.image, in.slotIndex,
                               in.timestampNs);
    }

    if (zeroCopySweep) {
        if (separateTransferReference) {
            rawrcam::vulkan::releaseForeignImage(slot.command, in.raw.referenceTransferImage, in.queueFamily,
                                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        }
        if (in.raw.linearCandidateAvailable) {
            rawrcam::vulkan::releaseForeignImage(slot.command, in.raw.linearImage, in.queueFamily,
                                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        if (in.diagnosticMode == 15u && in.raw.externalFormatCandidateAvailable) {
            rawrcam::vulkan::releaseForeignImage(slot.command, in.raw.externalFormatImage, in.queueFamily,
                                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        if (in.diagnosticMode == 15u && in.raw.drmCandidateAvailable) {
            rawrcam::vulkan::releaseForeignImage(slot.command, in.raw.drmImage, in.queueFamily,
                                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_SHADER_READ_BIT);
    } else if (in.diagnosticMode != 6u && !rawTransferCopy) {
        releaseRawInputImage(slot.command, in.raw, in.queueFamily, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_SHADER_READ_BIT);
    }
    // Idle video-mode crop window in preview-source pixels. Shares the exact
    // record rect (VideoCrop.h), so the idle preview frames what the recorder
    // will write and focus/face mapping can track it. Diagnostic
    // visualizations always show the full frame.
    rawrcam::video::VideoSourceRect previewCrop{};
    rawrcam::video::VideoSourceRect recordWindow{};  // RAW pixels (idle stabilisation)
    rawrcam::video::VideoKeptArea recordKept{};
    if (in.diagnosticMode == 0u && in.videoCropOutWidth != 0 && in.videoCropOutHeight != 0) {
        // Centred on the image area, like the recorder: padded raw edges stay out.
        const auto* context = in.metadata.cameraContext.get();
        const auto kept = context ? rawrcam::video::contextKeptArea(in.rawWidth, in.rawHeight, *context, in.videoHighFps)
                                  : rawrcam::video::VideoKeptArea{};
        const auto full = rawrcam::video::videoSourceRect(in.rawWidth, in.rawHeight, in.videoCropOutWidth,
                                                          in.videoCropOutHeight, kept,
                                                          rawrcam::video::videoResampleEnabled());
        if (full.width != 0) {
            // The zoom the stabilisation will add is shown by the idle viewfinder's own warp (idleStabilizerWarp,
            // mikebilly's PR #18), which took the place of this fork's stabilizerPreviewZoom window.
            previewCrop = rawrcam::video::scaleVideoSourceRect(full, in.rawWidth, in.rawHeight, in.previewWidth,
                                                               in.previewHeight);
            recordWindow = full;
            recordKept = kept;
        }
    }
    // Padded raw edges (lens profile image.cropEdges, and image.cropEdgesHighFps
    // above 30 fps): the frame is still processed whole, so the metering and the
    // scopes keep seeing the padding; this only keeps it off the screen. Stills
    // drop it for real (capture/single/StillEdgeCrop.h). An idle video crop
    // already frames tighter than the padding, so it wins.
    if (previewCrop.width == 0 && in.diagnosticMode == 0u && in.metadata.cameraContext) {
        const auto kept = rawrcam::video::contextKeptArea(in.rawWidth, in.rawHeight, *in.metadata.cameraContext,
                                                          in.videoHighFps);
        if (kept.valid()) {
            const rawrcam::video::VideoSourceRect rect{kept.x, kept.y, kept.width, kept.height, false};
            previewCrop = rawrcam::video::scaleVideoSourceRect(rect, in.rawWidth, in.rawHeight, in.previewWidth,
                                                               in.previewHeight);
        }
    }
    // Rawr 17U fork (Dec 23, audit 10): the zoom of this frame's own lens (DigitalZoom.h frameDigitalZoom), read once.
    const float frameZoom = rawrcam::camera::frameDigitalZoom(
        in.metadata.cameraContext ? in.metadata.cameraContext->lensId : std::string(),
        rawrcam::camera::ZoomReader::Viewfinder);
    // Rawr 17U fork: digital zoom (camera/DigitalZoom.h): the centre 1/zoom of whatever the screen would show.
    if (in.diagnosticMode == 0u && in.previewWidth >= 2 && in.previewHeight >= 2) {
        const float zoom = frameZoom;
        if (zoom > 1.0f) {
            auto base = previewCrop;
            if (base.width == 0) {
                base.x = 0;
                base.y = 0;
                base.width = uint32_t(in.previewWidth);
                base.height = uint32_t(in.previewHeight);
            }
            const uint32_t w = std::max(2u, uint32_t(float(base.width) / zoom) & ~1u);
            const uint32_t h = std::max(2u, uint32_t(float(base.height) / zoom) & ~1u);
            base.x += ((base.width - w) / 2u) & ~1u;
            base.y += ((base.height - h) / 2u) & ~1u;
            base.width = w;
            base.height = h;
            previewCrop = base;
        }
    }
    // Framing matches the undistorted photo or recording (Kotlin sends the
    // current mode's setting); diagnostics show the sensor image as is. The
    // idle video crop zooms like the recorder, which only demosaics the crop.
    auto presented = monitorFrame;
    // The mirror applies regardless of the distortion setting, like the recorder and stills.
    if (in.diagnosticMode == 0u && in.metadata.cameraContext)
        presented.lensMirror = in.metadata.cameraContext->profileMirror;
    std::optional<rawrcam::geometry::LensDistortionModel> cropWarp;
    if (in.distortionCorrectionEnabled && in.diagnosticMode == 0u && in.metadata.cameraContext &&
        in.metadata.cameraContext->profileDistortion) {
        const auto& lens = *in.metadata.cameraContext->profileDistortion;
        if (previewCrop.width == 0) {
            presented.lensWarp = &lens;
        } else if ((cropWarp = rawrcam::geometry::scaledTo(lens, in.previewWidth, in.previewHeight))) {
            cropWarp->outputScale = rawrcam::geometry::containedOutputScale(*cropWarp, previewCrop.x, previewCrop.y,
                                                                            previewCrop.width, previewCrop.height);
            presented.lensWarp = &*cropWarp;
        }
    }
    // The present shader mirrors the whole source after mapping the crop window into it (present.frag),
    // so a window off the frame centre (a kept area that drops only the bottom rows of a 60 fps mode)
    // would show the mirrored side. Mirror the window too: it then frames the rows the recorder writes.
    // The lens warp above keeps the unmirrored window, which is what it sees after the mirror.
    previewCrop = rawrcam::video::mirrorVideoSourceRect(
        previewCrop, in.previewWidth, in.previewHeight,
        (presented.lensMirror & rawrcam::geometry::kLensMirrorHorizontal) != 0u,
        (presented.lensMirror & rawrcam::geometry::kLensMirrorVertical) != 0u);
    // Rawr 17U fork: the idle video viewfinder is gyro-stabilised and zoomed like the recording (present.frag
    // stabSource), so OIS is off before the press and the screen does not change when it is pressed. Only where the
    // recording is stabilised the same way: its window at 1x, no lens undistort or mirror (VideoRecorder fast path).
    auto& stab = rawrcam::geometry::presentStabilizerWarp();
    stab.active = false;
    if (in.idleVideoStabilize && recordWindow.width != 0 && !presented.lensWarp &&
        presented.lensMirror == 0u &&
        !((rawrcam::camera::zoomPerLens() ? frameZoom : rawrcam::camera::currentDigitalZoom()) > 1.0f)) {
        (void)idleStabilizerWarp(in.rawWidth, in.rawHeight, recordKept, recordWindow, in.videoCropOutWidth,
                                 in.videoCropOutHeight, stab, in.stabilizeOwnsEngine);
    }
    // Only for frames shown stabilised or not by the viewfinder's own choice: a recording's frame outside the live
    // pass (one the encoder refused) leaves it, so the screen's zoom stands.
    if (in.idleVideoStabilize)
        rawrcam::geometry::stabilizerViewfinderScale().store(stab.active ? stab.scale : 1.0f,
                                                             std::memory_order_relaxed);
    monitor_.present(presented, previewCrop.x, previewCrop.y, previewCrop.width, previewCrop.height);
    stab.active = false;
    performance_.markPresentationDone(slot.command, in.slotIndex);
    performance_.markFrameDone(slot.command, in.slotIndex);
    return {rawReadStage, multiframePushed};
}

std::array<float, 9> RawDevelopRecorder::composeCameraToAp1(const std::array<float, 9>& matrix) {
    return rawrcam::color::math::toColumnMajor(
        rawrcam::color::math::multiply(rawrcam::color::math::kLinearSrgbToAcesAp1, matrix));
}

void RawDevelopRecorder::recordSceneExposure(VkCommandBuffer command, uint32_t frameSlot, VkImageView view,
                                             uint32_t width, uint32_t height, const std::array<float, 9>& sensorToSrgb,
                                             const std::array<float, 4>& wb,
                                             const std::array<float, 4>& spot, uint32_t weighting,
                                             const std::array<float, 4>& focus,
                                             const std::array<float, 4>& sample, float inputScale) const {
    // Luma row = AP1 luma . camera->AP1 (column-major), the same working
    // space the render applies its gain in. White is the WB ceiling.
    constexpr std::array<float, 3> ap1Luma{0.2722287168f, 0.6740817658f, 0.0536895174f};
    const auto cameraToAp1 = composeCameraToAp1(sensorToSrgb);
    std::array<float, 3> lumaRow{};
    for (size_t c = 0; c < 3; ++c)
        for (size_t r = 0; r < 3; ++r) lumaRow[c] += ap1Luma[r] * cameraToAp1[c * 3 + r];
    const std::array<float, 3> ceilings{wb[0], 0.5f * (wb[1] + wb[2]), wb[3]};
    float whiteLuma = 0.0f;
    for (size_t c = 0; c < 3; ++c) whiteLuma += lumaRow[c] * ceilings[c];
    monitor_.recordSceneExposure(command, frameSlot, view, width, height, lumaRow, 0.9f * whiteLuma, spot, weighting,
                                 ceilings, focus, sample, inputScale);
}

void RawDevelopRecorder::recordVideoScopes(VkCommandBuffer command, uint32_t slot, VkImageView view, VkImage image,
                                           uint32_t width, uint32_t height, int sensor, int rotation,
                                           bool compute) const {
    monitor_.recordVideoScopes(command, slot, view, image, width, height, sensor, rotation, compute);
}
void RawDevelopRecorder::restoreVideoScopes(VkCommandBuffer command, uint32_t slot) const {
    monitor_.restoreVideoScopes(command, slot);
}
}  // namespace rawrcam::pipeline
