// Semantic test for the multiframe EXIF description blocks: totals must
// equal the sum of the printed stages, and mode-dependent lines must render.
#include <cassert>
#include <iostream>
#include <string>

#include "encoding/jpeg/JpegTimingsFormat.h"
#include "capture/multiframe/MultiframeDescription.h"

using namespace rawrcam::capture::multiframe;
using rawrcam::encoding::jpeg::formatImageProcessing;
using rawrcam::encoding::jpeg::formatJpegEncoding;
using rawrcam::encoding::jpeg::imageProcessingTotalMs;
using rawrcam::encoding::jpeg::overallTotalMs;

namespace {
bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

MultiframeStageTimings fixtureStages() {
    MultiframeStageTimings stages{};
    stages.baseReadMs = 24.8;
    stages.sharpnessMs = 18.3;
    stages.initMs = 45.2;
    stages.refPrepareMs = 12.4;
    stages.refStatsMs = 8.1;
    stages.companionPrepareMs = 96.3;
    stages.alignMs = 783.9;
    stages.kernelMs = 210.5;
    stages.robustnessMs = 1180.2;
    stages.accumMs = 745.8;
    stages.finalizeMs = 19.6;
    stages.projectMs = 31.2;
    stages.rgbPrepMs = 96.4;
    stages.initNote = "pipelines warm";
    return stages;
}
}  // namespace

int main() {
    const auto stages = fixtureStages();
    // Totals equal the sum of their parts (EXIF contract: TOTAL adds up).
    assert(stages.alignmentTotalMs() == 12.4 + 96.3 + 783.9);
    assert(stages.mergeTotalMs() == 8.1 + 210.5 + 1180.2 + 745.8 + 19.6);
    assert(stages.multiframeTotalMs() == 45.2 + 18.3 + stages.alignmentTotalMs() + stages.mergeTotalMs());
    assert(imageProcessingTotalMs(24.8, 31.2, 96.4, 6400.0, 210.7, 88.3, 342.9, 906.8, 12.5, 85.2) ==
           24.8 + 31.2 + 96.4 + 6400.0 + 210.7 + 88.3 + 342.9 + 906.8 + 12.5 + 85.2);
    assert(overallTotalMs(stages.multiframeTotalMs(), 1701.1, 142.6) ==
           stages.multiframeTotalMs() + 1701.1 + 142.6);
    assert(dngSubtotalMs(24.8, stages.multiframeTotalMs(), 31.2) == 24.8 + stages.multiframeTotalMs() + 31.2);

    MultiframeTuningView tuning{};
    tuning.mergeAlgorithm = 4;
    MultiframeOutputInfo output{};
    TonemapUiValues tone{};
    const std::string params =
        buildParametersBlock(tuning, output, tone, "Film\nStock: C200\n", false, 22, 5088, 3816);
    assert(contains(params, "Multiframe parameters:"));
    assert(contains(params, "Multiframe Reconstruction inputs:"));
    assert(contains(params, "JPEG output parameters:"));
    assert(contains(params, "Tonemap parameters:"));
    assert(contains(params, "Merge: Rexture"));
    assert(!contains(params, "Stock: C200"));
    const std::string filmParams =
        buildParametersBlock(tuning, output, tone, "Film\nStock: C200\n", true, 22, 5088, 3816);
    assert(contains(filmParams, "Stock: C200"));
    assert(!contains(filmParams, "Tonemap parameters:"));
    MultiframeTuningView defaults{};
    const std::string defaultParams = buildParametersBlock(defaults, output, tone, "", false, 30, 4096, 3072);
    MultiframeTuningView quality = defaults;
    quality.mergeAlgorithm = 2;
    const std::string qualityParams = buildParametersBlock(quality, output, tone, "", false, 19, 4096, 3072);
    assert(contains(qualityParams, "HDR+ frequency"));
    assert(contains(defaultParams, "Rexture"));
    assert(!contains(defaultParams, "Low support rescue"));

    const std::string middle = buildSharpnessSection(MultiframeBaseFrameMode::Middle, {}, 1, 4);
    assert(contains(middle, "Mode: middle"));
    assert(contains(middle, "frame 2 of 4"));
    const std::vector<float> scores{0.5f, 2.0f, 1.0f, 1.5f};
    const std::string sharp = buildSharpnessSection(MultiframeBaseFrameMode::Sharpest, scores, 1, 4);
    assert(contains(sharp, "Mode: sharpest"));
    assert(contains(sharp, "- Reference: frame 2 of 4 (base)\n"));
    assert(contains(sharp, "- Average sharpness: 0.625 (relative to base)\n"));
    assert(!contains(sharp, "F1:") && !contains(sharp, "F2:"));
    const std::string fallback = buildSharpnessSection(MultiframeBaseFrameMode::Sharpest, {}, 2, 4);
    assert(contains(fallback, "middle fallback"));
    // Full-size bursts: the sharpest frame just after the press is the base, whatever the merge.
    const std::string early = buildSharpnessSection(MultiframeBaseFrameMode::Sharpest, {}, 0, 16, true, true);
    assert(contains(early, "Mode: sharpest just after the shutter press") && contains(early, "first 500 ms"));
    assert(contains(early, "- Reference: frame 1 of 16\n") && !contains(early, "First frame sharpness"));
    assert(!contains(early, "shutter press (best") && !contains(early, "middle"));
    const std::string shaken =
        buildSharpnessSection(MultiframeBaseFrameMode::Middle, {0.5f, 2.0f, 1.0f}, 1, 3, false, true);
    assert(contains(shaken, "- Reference: frame 2 of 3\n"));
    assert(contains(shaken, "- First frame sharpness: 0.250 (relative to base)\n"));

    const std::string timings = formatMultiframeTimings(stages, MultiframeBaseFrameMode::Sharpest);
    assert(contains(timings, "Multiframe: 3120.3 ms"));
    assert(contains(timings, "Sharpness: 18.3 ms"));
    for (const char* label :
         {"Reference prepare:", "Reference stats:", "Companion prepare:", "Block/LK align:", "Noise estimate:",
          "Kernel stats:", "Robustness:", "Accumulation:", "Finalize:"}) {
        assert(contains(timings, label));
    }
    const std::string timingsMiddle = formatMultiframeTimings(stages, MultiframeBaseFrameMode::Middle);
    assert(contains(timingsMiddle, "skipped (middle)"));
    // Rexture: press-time scoring is reported (not "skipped"), and the merge wall time is split from its GPU stages.
    auto rexture = stages;
    rexture.sharpnessMs = 0.0;
    rexture.baseSelectMs = 41.5;
    rexture.baseSelectFrames = 8;
    rexture.mergeWallMs = 2249.6;
    rexture.mergeGpuMs = 1440.7;
    rexture.mergeWaitMs = 2174.5;
    const std::string timingsRexture = formatMultiframeTimings(rexture, MultiframeBaseFrameMode::Middle);
    assert(!contains(timingsRexture, "skipped (middle)"));
    assert(contains(timingsRexture, "Base selection: 41.5 ms (press-time scoring of 8 frames"));
    assert(contains(timingsRexture, "Merge wall time: 2249.6 ms (GPU 1440.7, queue/GPU idle 733.8, host 75.1;"));
    assert(!contains(timings, "Merge wall time"));

    const std::string imageProc =
        formatImageProcessing(true, 0.0, 96.4, 6400.0, 210.7, false, 1, 88.3, 342.9, 906.8, false, 12.5,
                              85.2);
    assert(contains(imageProc, "Image Processing: 8142.8 ms"));
    assert(contains(imageProc, "Merged RGB prep: 96.4 ms"));
    assert(contains(imageProc, "Render setup: 6400.0 ms"));
    assert(contains(imageProc, "Submit/fence gaps: 12.5 ms"));
    assert(contains(imageProc, "Readback: 85.2 ms"));
    assert(!contains(imageProc, "JPEG encoding"));
    assert(contains(formatJpegEncoding(142.6), "\nJPEG encoding: 142.6 ms"));
    // UltraHDR: GPU gain map stage joins the total and prints its own line.
    // Zero keeps legacy output byte-identical.
    assert(imageProcessingTotalMs(0.0, 0.0, 1113.5, 3598.2, 2.6, 16.7, 10.8, 553.7, 5.1, 87.9) ==
           1113.5 + 3598.2 + 2.6 + 16.7 + 10.8 + 553.7 + 5.1 + 87.9);
    assert(imageProcessingTotalMs(0.0, 0.0, 1113.5, 3598.2, 2.6, 16.7, 10.8, 553.7, 5.1, 87.9, 3.2) ==
           1113.5 + 3598.2 + 2.6 + 16.7 + 10.8 + 553.7 + 3.2 + 5.1 + 87.9);
    const std::string uhdr =
        formatImageProcessing(false, 1113.5, 0.0, 3598.2, 2.6, false, 1, 16.7, 10.8, 553.7, false, 5.1,
                              87.9, false, 3.2);
    assert(contains(uhdr, "Image Processing: 5391.7 ms"));
    assert(contains(uhdr, "- Gain map (GPU): 3.2 ms"));
    const std::string remosaic = formatImageProcessing(false, 400.0, 0.0, 35.0, 210.7, true, 2, 88.3,
                                                       342.9, 906.8, false, 4.1, 60.3);
    // Single-frame: no base/projection lines, totals still exact.
    const std::string single =
        formatImageProcessing(false, 1113.5, 0.0, 3598.2, 2.6, false, 1, 16.7, 10.8, 553.7, true, 5.1,
                              87.9, false);
    assert(!contains(single, "Base readback:"));
    assert(!contains(single, "CFA projection:"));
    assert(!contains(single, "Gain map (GPU):"));
    assert(contains(single, "Image Processing: 5388.5 ms"));
    assert(contains(single, "Film record: 553.7 ms"));
    assert(contains(remosaic, "Demosaic: 400.0 ms"));
    assert(contains(remosaic, "on (time in Demosaic)"));
    assert(contains(remosaic, "2 steps"));

    // Described highlight stage: off prints "off", Inpaint Opposed points at
    // colour processing, and defringe/tone time gets its own line in the total.
    const std::string hlOff = formatImageProcessing(false, 100.0, 0.0, 10.0, 0.4, true, 1, 20.0, 5.0,
                                                    30.0, false, 2.0, 8.0, false, 0.0, 0.0, 0, 0.0, false);
    assert(contains(hlOff, "- HL reconstruction: off\n"));
    assert(!contains(hlOff, "Defringe"));
    assert(contains(hlOff, "Image Processing: 175.4 ms"));
    const std::string io = formatImageProcessing(false, 100.0, 0.0, 10.0, 0.1, true, 1, 20.0, 6.0,
                                                 30.0, false, 2.0, 8.0, false, 0.0, 0.0, 2, 3.5, true);
    assert(contains(io, "- HL reconstruction (Inpaint Opposed): in Color processing\n"));
    assert(contains(io, "- Color processing (WB + Inpaint Opposed): 6.0 ms"));
    assert(contains(io, "- Defringe + highlight tone: 3.5 ms"));
    assert(contains(io, "Image Processing: 179.6 ms"));
    const std::string propagation = formatImageProcessing(false, 100.0, 0.0, 10.0, 4.2, true, 1, 20.0,
                                                          5.0, 30.0, false, 2.0, 8.0, false, 0.0, 0.0, 1,
                                                          1.5, true);
    assert(contains(propagation, "- HL reconstruction (color propagation): 4.2 ms"));
    assert(contains(propagation, "- Defringe: 1.5 ms"));
    assert(contains(propagation, "- Color processing: 5.0 ms"));
    const std::string opposed = formatImageProcessing(false, 100.0, 0.0, 10.0, 0.1, true, 1, 20.0, 6.0,
                                                      30.0, false, 2.0, 8.0, false, 0.0, 0.0, 2, 2.4, false);
    assert(contains(opposed, "- HL reconstruction (Inpaint Opposed): in Color processing"));
    assert(contains(opposed, "- Highlight tone (Inpaint Opposed): 2.4 ms"));

    assert(contains(formatOutputProjection(24.8, 31.2), "CFA projection: 31.2 ms"));
    assert(contains(formatOutputProjection(24.8, 31.2), "\nOutput projection: 56.0 ms\n- Base readback: 24.8 ms\n"));
    assert(contains(buildExifHeader(), "Multiframe GPU merge"));
    assert(buildExifHeader().rfind("Captured with Rawr v", 0) == 0);

    std::cout << "Multiframe EXIF description tests passed\n";
}
