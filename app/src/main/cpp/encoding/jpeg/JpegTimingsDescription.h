#pragma once

#include <algorithm>
#include <sstream>
#include <string>
#include <time.h>

#include "encoding/jpeg/JpegCaptureContext.h"
#include "encoding/jpeg/JpegTimingsFormat.h"

namespace rawrcam::encoding::jpeg {

// Sub-items of Demosaic / Render setup (already counted there): how much of
// each was engine building (pipeline compile + allocation) vs GPU work.
inline std::string setupBreakdown(const JpegCaptureContext& c) {
    if (!(c.demosaicSetupMs > 0.0) && !(c.renderEngineBuildMs > 0.0)) return {};
    // Only measured parts: the Renderer's demosaic has no separate engine build.
    std::string parts;
    if (c.demosaicSetupMs > 0.0) parts += "demosaic " + formatMs1(c.demosaicSetupMs) + " ms";
    if (c.renderEngineBuildMs > 0.0) parts += (parts.empty() ? "" : ", ") + std::string("render ") +
                                               formatMs1(c.renderEngineBuildMs) + " ms";
    return "- Engine build (in stages above): " + parts + "\n";
}

// The settings description plus its TIMINGS section. One layout for every
// mode: multiframe adds its Multiframe block and the base readback / CFA
// projection lines, which single-frame and Renderer outputs do not have.
// TOTAL is the exact sum of the printed stages; UltraHDR mux, file write and
// fsync complete after EXIF assembly and stay in the device log.
// Milliseconds since a CLOCK_BOOTTIME timestamp (Android elapsedRealtimeNanos); negative when unknown.
inline double msSinceBoottimeNs(int64_t boottimeNs) {
    if (boottimeNs <= 0) return -1.0;
    timespec now{};
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &now);
#else
    clock_gettime(CLOCK_MONOTONIC, &now);
#endif
    const int64_t nowNs = int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
    return nowNs >= boottimeNs ? double(nowNs - boottimeNs) / 1e6 : -1.0;
}

inline std::string appendProcessingTimes(const JpegCaptureContext& c, double jpegEncodingMs,
                                         double gainmapEncodeMs = 0.0, bool ultraHdr = false) {
    std::ostringstream out;
    out << c.imageDescription;
    // One blank line before TIMINGS whether or not the settings block ends its last line.
    if (!c.imageDescription.empty() && c.imageDescription.back() != '\n') out << '\n';
    const bool multiframe = c.hasMultiframeTimings;
    const double baseReadMs = multiframe ? c.mfBaseReadMs : 0.0;
    const double projectMs = multiframe ? c.mfProjectMs : 0.0;
    const bool directRgb = multiframe && c.mfDirectRgb;
    // Same rule as formatImageProcessing: the tail counts only when its line prints.
    const double tailMs = c.highlightStage >= 0 && *postTailLabel(c.highlightStage, c.defringeEnabled)
                              ? std::max(c.postTailMs, 0.0)
                              : 0.0;
    const double imageTotal = imageProcessingTotalMs(
        0.0, 0.0, directRgb ? c.mfRgbPrepMs : c.demosaicMs, c.renderSetupMs, c.highlightReconstructionMs,
        c.refinementMs, c.colorProcessingMs, c.tonemapMs, c.queueGapsMs, c.readbackMs, c.gainmapMs, c.denoiseMs,
        tailMs, c.captureSharpenMs);
    const double total =
        overallTotalMs((multiframe ? c.multiframeTotalMs : 0.0) + baseReadMs + projectMs, imageTotal, jpegEncodingMs);
    out << "\nTIMINGS: " << formatMs1(total)
        << (ultraHdr ? " ms (sum of stages below; mux + final sync in device log)\n"
                     : " ms (sum of stages below; final sync in device log)\n")
        << (msSinceBoottimeNs(c.pressedAtBoottimeNs) >= 0.0
                ? "Elapsed since shutter press: " + formatMs1(msSinceBoottimeNs(c.pressedAtBoottimeNs)) +
                      " ms (also counts the burst capture and saving its frames; gallery publish in device log)\n"
                : std::string())
        << (c.acceptedAt != std::chrono::steady_clock::time_point{}
                ? "Elapsed since capture accepted: " +
                      formatMs1(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c.acceptedAt)
                                    .count()) +
                      " ms (also counts base selection, queue wait and GPU idle, which the stages below do not)\n"
                : std::string())
        << (multiframe ? c.multiframeTimingsBlock + formatOutputProjection(baseReadMs, projectMs) : std::string())
        << formatImageProcessing(directRgb, c.demosaicMs, c.mfRgbPrepMs, c.renderSetupMs,
                                 c.highlightReconstructionMs, c.appliedLensShadingCorrection, c.appliedFccSteps,
                                 c.refinementMs, c.colorProcessingMs, c.tonemapMs, c.filmRendered, c.queueGapsMs,
                                 c.readbackMs, multiframe, c.gainmapMs, c.denoiseMs, c.highlightStage,
                                 c.postTailMs, c.defringeEnabled, c.captureSharpenMs, c.captureSharpenCached)
        << setupBreakdown(c) << formatJpegEncoding(jpegEncodingMs);
    if (ultraHdr)
        out << "- UltraHDR gain map JPEG: " << formatMs1(gainmapEncodeMs) << " ms (included in JPEG encoding)\n";
    return out.str();
}

}  // namespace rawrcam::encoding::jpeg
