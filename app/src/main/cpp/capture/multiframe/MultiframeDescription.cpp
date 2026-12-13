#include <algorithm>
#include "capture/multiframe/MultiframeDescription.h"

#include <cmath>
#include <iomanip>
#include <sstream>

#include "capture/multiframe/FullSizeBaseFrame.h"
#include "encoding/SoftwareName.h"

namespace rawrcam::capture::multiframe {
namespace {

std::string ms1(double value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << value;
    return out.str();
}

std::string f3(float value) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << value;
    return out.str();
}

}  // namespace

std::string buildExifHeader(bool torch, bool flashFired) {
    return std::string(rawrcam::encoding::kCapturedWith) + "\nMultiframe GPU merge" + (torch ? ", torch on" : "") +
           (flashFired ? ", flash fired" : "") + "\n";
}

std::string buildParametersBlock(const MultiframeTuningView& tuning, const MultiframeOutputInfo& output,
                                 const TonemapUiValues& tonemap, const std::string& filmDescription, bool filmRendered,
                                 std::uint32_t frameCount, std::uint32_t outWidth, std::uint32_t outHeight) {
    std::ostringstream out;
    out << "\nPARAMETERS\nMultiframe parameters:\n"
        << "- Frames: " << frameCount << '\n';
    {
        std::ostringstream scale;
        scale << std::fixed << std::setprecision(2) << tuning.outputScale;
        const double megapixels = std::round(double(outWidth) * double(outHeight) / 1.0e5) / 10.0;
        std::ostringstream mp;
        mp << std::fixed << std::setprecision(1) << megapixels;
        out << "- Output: " << outWidth << 'x' << outHeight << " (" << scale.str() << "x, ~" << mp.str() << " MP)\n";
    }
    if (tuning.mergeAlgorithm == 4u) {
        out << "- Merge: Rexture (kernel-regression merge of the whole burst; base = best of the last 0.25 s)\n";
    } else if (tuning.mergeAlgorithm == 3u) {
        const auto f3 = [](float v) {
            std::ostringstream s;
            s << std::fixed << std::setprecision(3) << v;
            return s.str();
        };
        out << "- Merge: HDR+ bracketed (frequency merge, darkest-frame reference)\n"
            << "- HDR+ strength: " << f3(tuning.hdrplusStrength) << '\n'
            << "- HDR+ tile size: " << tuning.hdrplusTileSize << '\n';
        if (tuning.bracketCapture == 1u) {
            out << "- Highlight headroom: up to " << f3(tuning.bracketEv) << " EV, lifted "
                << (tuning.bracketLiftEv > 0.0f ? f3(tuning.bracketLiftEv) + " EV" : std::string("none")) << '\n'
                << "- Long frames: " << tuning.bracketFrames << " x "
                << (tuning.longFrameEv > 0.0f ? "AE +" + f3(tuning.longFrameEv) + " EV" : std::string("AE")) << '\n';
            if (tuning.underFrames > 0u)
                out << "- Under frames: " << tuning.underFrames
                    << " (highlight layer: blended in where the merge reaches the burst's clip point; output scaled down "
                    << f3(tuning.underOutputEv) << " EV)\n";
            if (!tuning.bracketAchieved.empty()) out << "- Exposures received: " << tuning.bracketAchieved << '\n';
        } else {
            out << "- Bracket: " << tuning.bracketFrames << " x " << f3(tuning.bracketEv) << " EV\n"
                << "- Bracket lift: "
                << (tuning.bracketLiftEv > 0.0f ? f3(tuning.bracketLiftEv) + " EV" : std::string("none (no dark frames)"))
                << '\n';
        }
    } else {
        out << "- Merge: HDR+ frequency (tile alignment + per-frequency Wiener merge; frames that moved are gated out per tile; "
               "base = best of the last 0.25 s)\n";
    }
    out << "\nMultiframe Reconstruction inputs:\n"
        << "- Noise profile: " << output.noiseProfile << '\n'
        << "- JPEG input: " << output.jpegInput << '\n';
    out << '\n' << encoding::formatOutputParameters(output) << '\n' << encoding::formatAdaptiveTone(tonemap);
    if (filmRendered && !filmDescription.empty()) {
        // Kotlin-curated film summary (stock/paper names live there); kept
        // verbatim so EXIF matches the app's film vocabulary.
        out << '\n' << filmDescription << '\n';
    } else {
        out << '\n' << encoding::formatToneParameters(tonemap);
    }
    return out.str();
}

std::string buildSharpnessSection(MultiframeBaseFrameMode mode, const std::vector<float>& scores,
                                  std::uint32_t referenceIndex, std::uint32_t frameCount, bool pressSelected,
                                  bool pressWindowBase) {
    std::ostringstream out;
    out << "\nBase Frame Selection:\n";
    if (pressWindowBase) {
        out << "- Mode: sharpest just after the shutter press (full-size burst, first "
            << kFullSizeBaseWindowNs / 1'000'000 << " ms)\n"
            << "- Reference: frame " << (referenceIndex + 1u) << " of " << frameCount << '\n';
        if (scores.size() == frameCount && referenceIndex < scores.size() && std::isfinite(scores[referenceIndex]) &&
            scores[referenceIndex] > 0.0f && std::isfinite(scores[0]))
            out << "- First frame sharpness: " << f3(scores[0] / scores[referenceIndex]) << " (relative to base)\n";
        return out.str();
    }
    if (pressSelected) {
        out << "- Mode: shutter press (best sharpness and exposure of the last 0.25 s)\n"
            << "- Reference: frame " << (referenceIndex + 1u) << " of " << frameCount << '\n';
        return out.str();
    }
    if (mode != MultiframeBaseFrameMode::Sharpest || scores.size() != frameCount) {
        out << "- Mode: middle\n"
            << "- Reference: chronological middle (frame " << (referenceIndex + 1u) << " of " << frameCount << ")\n";
        if (mode == MultiframeBaseFrameMode::Sharpest) {
            out << "- Note: scoring unavailable, middle fallback\n";
        }
        return out.str();
    }
    float maxScore = 0.0f;
    for (float score : scores) {
        if (std::isfinite(score) && score > maxScore) maxScore = score;
    }
    // Per-frame scores stay in RZSL; the description keeps their mean,
    // relative to the sharpest frame (the base).
    double sum = 0.0;
    for (float score : scores)
        sum += maxScore > 0.0f && std::isfinite(score) ? double(score) / double(maxScore) : 0.0;
    out << "- Mode: sharpest\n"
        << "- Reference: frame " << (referenceIndex + 1u) << " of " << frameCount << " (base)\n"
        << "- Average sharpness: " << f3(float(sum / double(frameCount))) << " (relative to base)\n";
    return out.str();
}

std::string formatMultiframeTimings(const MultiframeStageTimings& stages, MultiframeBaseFrameMode mode) {
    std::ostringstream out;
    out << "\nMultiframe: " << ms1(stages.multiframeTotalMs()) << " ms\n"
        << "- Initialization: " << ms1(stages.initMs) << " ms (" << stages.initNote << ")\n";
    if (stages.mergeWallMs > 0.0) {
        out << "- Merge wall time: " << ms1(stages.mergeWallMs) << " ms (GPU " << ms1(stages.mergeGpuMs)
            << ", queue/GPU idle " << ms1(std::max(stages.mergeWaitMs - stages.mergeGpuMs, 0.0)) << ", host "
            << ms1(std::max(stages.mergeWallMs - stages.mergeWaitMs, 0.0))
            << "; the stages below are GPU-timestamped)\n";
        if (stages.frameLoadWaitMs > 0.0)
            out << "- Waiting for frame loads: " << ms1(stages.frameLoadWaitMs)
                << " ms (merge blocked on frames from the journal; part of the wall time)\n";
    }
    if (mode == MultiframeBaseFrameMode::Sharpest && stages.sharpnessMs > 0.0) {
        out << "- Sharpness: " << ms1(stages.sharpnessMs) << " ms\n";
    } else if (stages.baseSelectMs > 0.0) {
        out << "- Base selection: " << ms1(stages.baseSelectMs) << " ms (press-time scoring of "
            << stages.baseSelectFrames << " frames, not in the total)\n";
    } else {
        out << "- Sharpness: skipped (middle)\n";
    }
    // Each subtotal is followed by exactly the stages it sums.
    out << "- Alignment: " << ms1(stages.alignmentTotalMs()) << " ms\n"
        << "  - Reference prepare: " << ms1(stages.refPrepareMs) << " ms\n"
        << "  - Companion prepare: " << ms1(stages.companionPrepareMs) << " ms\n"
        << "  - Block/LK align: " << ms1(stages.alignMs) << " ms\n";
    if (stages.cpuAlignedFrames >= 0)
        out << "  - CPU alignment: " << stages.cpuAlignedFrames << " frames on the CPU, " << stages.gpuAlignedFrames
            << " on the GPU\n";
    else
        out << "  - CPU alignment: off\n";
    out << "- Merge: " << ms1(stages.mergeTotalMs()) << " ms\n"
        << "  - Noise estimate: " << ms1(stages.noiseMs) << " ms\n"
        << "  - Reference stats: " << ms1(stages.refStatsMs) << " ms\n"
        << "  - Kernel stats: " << ms1(stages.kernelMs) << " ms\n"
        << "  - Robustness: " << ms1(stages.robustnessMs) << " ms\n"
        << "  - Accumulation: " << ms1(stages.accumMs) << " ms\n"
        << "  - Finalize: " << ms1(stages.finalizeMs) << " ms\n";
    return out.str();
}

}  // namespace rawrcam::capture::multiframe
