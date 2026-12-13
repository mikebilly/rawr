#pragma once

#include <cstdint>

namespace rawrcam::capture::multiframe {

// Immutable shutter-time settings. The app only transports these values;
// raw_gpu_pipeline validates them and owns their algorithmic interpretation.
struct MultiframeTuning {
    float outputScale = 1.0f;
    std::uint32_t lkIterations = 3;
    float hessianEpsilon = 1.0e-10f;
    float kDetail = 0.08f;
    float kDenoise = 5.0f;
    float dThreshold = 0.25f;
    float dTransition = 0.30f;
    float kStretch = 1.0f;
    float kShrink = 8.0f;
    float flatSigma = 0.5f;
    float detailFloorSigma = 0.0f;
    float scaleBandwidthGain = 1.0f;
    float coverageNeffLo = 1.0f;
    float coverageNeffHi = 3.0f;
    float coverageMassLo = 0.001f;
    float coverageMassHi = 0.03f;
    float robustnessT = 0.09f;
    float robustnessS1 = 1.5f;
    float robustnessS2 = 9.0f;
    float motionThreshold = 0.65f;
    // Support-aware cleanup of fallback (motion/rejected) areas at finalize.
    float fallbackChromaGain = 0.0f;
    float fallbackLumaGain = 0.0f;
    // Appended (journal prefix-compatible): 2 = HDR+ Quality (frequency merge), 3 = HDR+ Bracketed (Rawr 17U fork, Steve's
    // v26 patch: the frequency merge on an underexposed burst plus post-shutter frames; uses the hdrplus*, bracket* and
    // under* fields), 4 = Rexture. Journals written by older builds can hold 0 (super-resolution) or 1 (HDR+): those merges
    // no longer exist and the capture is not merged. Only the hdrplus* fields are read for HDR+ Quality; the other fields
    // below are unused there (journal layout).
    std::uint32_t mergeAlgorithm = 4;
    float hdrplusStrength = 13.0f;
    std::uint32_t hdrplusTileSize = 32;  // 16 tracks small motion better, 32 steadier in heavy noise
    // Appended (journal prefix-compatible), used by mergeAlgorithm 3 only:
    // the most highlight headroom the ZSL burst may be underexposed by
    // (legacy captures: the post-shutter dark frames' EV), and how many
    // post-shutter long frames to capture.
    float bracketEv = -2.0f;
    std::uint32_t bracketFrames = 2;
    // Appended (journal prefix-compatible), mergeAlgorithm 3 only. Long-frame
    // exposure over Camera2 AE (the user's exposure in manual) in EV; 0 = at
    // Camera2 AE. Always at least +1 EV over the ZSL reference.
    float longFrameEv = 0.0f;
    // One slot, two meanings by mergeAlgorithm (journal layout). Rexture (Ed's #180): the number of validated
    // post-shutter long frames at the end of the journal. Rawr 17U fork, HDR+ Bracketed (mergeAlgorithm 3): set at the
    // shutter, not from settings; 1 = underexposed ZSL burst plus post-shutter long frames, 0 = older journals' dark
    // post-shutter frames.
    union {
        std::uint32_t rextureLongFrameCount = 0;
        std::uint32_t bracketCapture;
    };
    // Camera2 AE exposure the ZSL burst was underexposed from (exposure time
    // ns x ISO of the prepared reference, times 2^-headroom); 0 = unknown.
    // The merged DNGs lift their reference back to it.
    float aeLinearExposure = 0.0f;
    // Unused (a reverted tone split); kept so the journal layout is stable.
    float bracketCurveEv = 0.0f;
    // Appended (journal prefix-compatible): Rexturation, Rexture's detail fit (1 = on, 2 = on with the step at full strength, the look
    // before the noise gain; off by default). Journals without it read the default (off: older builds had no such pass).
    std::uint32_t rextureDetailRestore = 0;
    // Appended (journal prefix-compatible), mergeAlgorithm 3 only: post-shutter frames taken darker than the ZSL burst to
    // recover the highlights (the merge keeps them as a highlight layer rather than merging them), and their exposure in EV
    // relative to Camera2 AE (< 0). Older journals carry none.
    std::uint32_t underFrames = 0;
    float underEv = -3.0f;
    // Appended after the under frames (journal prefix-compatible), from Ed's #183: Rexture CPU alignment, 0 = Auto (by the
    // GPU's measured alignment cost), 1 = always on, 2 = off. Journals without it read Auto. (Ed's layout puts it right after
    // rextureDetailRestore; this fork's HDR+ Bracketed under frames came first.)
    std::uint32_t cpuAlignMode = 0;
};

}  // namespace rawrcam::capture::multiframe
