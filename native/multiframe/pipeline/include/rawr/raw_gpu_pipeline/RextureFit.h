#pragma once

#include <cstdint>

// Rexture detail fit (rx_fit.comp, with the green sums rx_accumulate keeps): the push constants and the tuning shared by
// RextureRecorder and the tests.
namespace rawr::raw_gpu_pipeline::rexture_fit {
struct PushConstants {  // as rx_fit.comp declares it
    float black[4];
    float white;
    std::int32_t w, h, cfa, op;  // op 0: base green plane, 1: fitted green, 2: its detail added to the output,
                                 // 3: a companion's motion weight
    float omega, delta;
    float iwb[3];                // 1 / white balance per channel
    float alpha, beta;           // op 3: single-frame noise model
    float gain;                  // op 3: reference exposure / the companion's exposure
    float grainFloor;            // op 2: the step's gain where it is only noise (1 = no noise gain)
    float grainLo, grainHi;      // op 2: step energy over its modelled noise energy where the gain leaves the floor / reaches 1
};
static_assert(sizeof(PushConstants) <= 128);
// One over-relaxed step: 2 recovers what three plain steps do (half-burst shared detail on a daylight street: brick, slats
// and foliage within 5% of three steps, the same noise).
constexpr float kOmega = 2.0f;
// Damping, in frames of weight: a pixel that few samples reach keeps the merge.
constexpr float kDelta = 1.0f;
// Op 1's step is limited to this fraction of the pixel's merged green plus 4 single-frame noise SDs (REL in rx_fit.comp: a steep
// edge otherwise overshoots to black on every other pixel), and fades out within 2 px of a (nearly) clipped pixel.
constexpr float kStepBoundRel = 0.12f;
// Op 2 scales the step by a gain from its energy over the 15 x 15 around the pixel against the energy its own noise would have
// (op 1 stores the noise SD next to the step): gain = mix(FLOOR, 1, smoothstep(LO, HI, energy / noise)). Without it the fit turns
// the samples' noise into pixel-level green grain that falls slowly with the frame count (smooth synthetic scene with known truth:
// green noise 0.0042 against 0.0025 with the fit off at 16 frames; real bursts: flat walls +46% fine noise).
// The modelled noise is about 10x the step's real energy where the step is only noise (e / n ~ 0.1 on flat walls, 0.3 - 1 on fabric
// and plaster): the merge already holds the samples the step is fitted to. The earlier gain max(0, 1 - k^2 n / e) over 7 x 7 with
// k = 0.3 cut exactly at that noise level, so neighbouring windows flipped between grain and none at random: islands of grain on
// flat walls (mottle). Here the window is wider (its energy fluctuates less), the ramp sits above the noise level and pure noise
// keeps an even FLOOR of the step: faint real texture (a knit pillow at ISO 3200) keeps at least that, evenly, and flat areas get
// an even fine grain (+19% fine noise against the fit off on a dark wall, against +46% with no gain) instead of islands.
constexpr float kStepGrainFloor = 0.45f;
constexpr float kStepGrainLo = 0.15f, kStepGrainHi = 0.45f;
}  // namespace rawr::raw_gpu_pipeline::rexture_fit
