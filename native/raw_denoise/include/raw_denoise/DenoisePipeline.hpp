#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>
#include <vulkan/vulkan.h>

namespace raw_denoise {

// Profiled wavelet denoise for production stills (DT-denoiseprofile
// wavelets/Y0U0V0/new-VST port). Operates pre-WB camera-linear RGBA16F.
//
// Tiling: undecimated a-trous support radius is 2*2^s per scale, so exact
// tiles carry halo H = 2*(2^maxScale-1) per side (254px at 7 scales).
// Thresholds are per-tile (darktable-tiled equivalent): each tile's detail
// sums reduce on-GPU, so no host round-trip exists anywhere in record().
// All profile math (VST p, WB-adaptive matrices) is float32, mirroring the
// float32-pinned Python oracle.

struct DenoiseSpirv {
    const uint32_t* words = nullptr;
    size_t wordCount = 0;
};

struct DenoiseShaders {
    DenoiseSpirv precondition;
    DenoiseSpirv atrous;
    DenoiseSpirv threshold;
    DenoiseSpirv backtransform;
};

struct DenoiseParams {
    // Raw profiled strength multiplier (validated 1..2, up to 8).
    // strength <= 0 bypasses: the caller must skip record() instead.
    float strength = 1.0f;
    // Shadow-preservation fulcrum (higher preserves more texture).
    float shadows = 1.0f;
    // Normalized-domain noise model (green channel): variance = a*x + b.
    float noiseA = 0.0f;
    float noiseB = 0.0f;
    // Rawr 17U fork: a second noise part (LOFIC merge, k x Short above the Long
    // part): variance = a*x + noiseB2 for x >= noiseThreshold (same domain as
    // noiseA/noiseB). The variance-stabilizing transform is piecewise there,
    // continuous at the threshold, with unit noise on both sides. 0 = off.
    float noiseB2 = 0.0f;
    float noiseThreshold = 0.0f;
    // Camera white-balance multipliers (green = 1), pre-WB domain.
    std::array<float, 3> whiteBalance{1.0f, 1.0f, 1.0f};
    int maxScale = 7;
    float forceY = 0.25f;
    float forceUv = 0.75f;
    // Edge-stop sharpness of the a-trous weights (e = |d|^2/sigma^2 * edgeK - 9). 0.02 is the darktable value
    // (single-frame default, parity-gated). Higher values stop averaging across weaker edges: the multiframe
    // chroma denoise uses 0.2 (with wbColourAxes) so colour edges (blue/yellow above all) do not bleed.
    float edgeK = 0.02f;
    // Colour axes of the white-balanced image on an exact variance-stabilized input (see DenoisePipeline.cpp):
    // U0 = V0 = 0 on white-balanced grey, unit noise in Y0/U0/V0 at every level. Off (the shipped, parity-gated
    // single-frame behaviour: darktable's rows, built for white-balanced input, on the pre-WB image) the colour axes
    // leave pre-WB grey alone, which is magenta / green after white balance, so a chroma-only denoise (forceY 0)
    // keeps that noise at every scale.
    bool wbColourAxes = false;
    // > 0 (with wbColourAxes): the U0/V0 (colour) threshold of each band is this many times the band's noise instead
    // of darktable's BayesShrink, which takes the signal from the whole tile and so removes
    // every colour detail of a mostly neutral tile (small coloured objects, thin coloured lines) whatever forceUv is.
    // 0 keeps BayesShrink (single-frame, parity-gated).
    float noiseThresholdUv = 0.0f;
    // Shrink rule of the kept detail: false = soft threshold (darktable, d - t), true = non-negative garrote
    // (d - t^2 / d): detail well above the threshold passes almost whole, so object colour is not drained.
    bool garrote = false;
    // Lens-shading gains the input already carries (Camera2 layout: R, G_even, G_odd, B per map cell, row-major; the map
    // spans the whole image, sampled bilinearly as the multiframe output's prepare stage applies it). Non-null: each
    // pixel's noise model is scaled by its gain (the input is divided by the gain before the variance-stabilising
    // transform and multiplied back after), so shaded corners, whose noise is the gain times higher, are denoised as
    // much as the centre. Null: no shading (the shipped single-frame behaviour, bit-identical).
    const float* shadingGains = nullptr;
    uint32_t shadingWidth = 0;
    uint32_t shadingHeight = 0;
    // Inner tile extent; extended buffers are (tile+2H)^2.
    uint32_t tileSize = 1536;
};

// Maps a Camera2 SENSOR_NOISE_PROFILE (S,O) pair to the normalized domain:
// raw x_raw in [black, white], normalized x=(x_raw-black)/range gives
// a = S/range, b = (S*black+O)/range^2. Same formula as the oracle.
inline void CfaNoiseToNormalized(float s, float o, float black, float white, float& a,
                                 float& b) {
    const float range = white - black;
    a = (range > 0.0f) ? s / range : 0.0f;
    b = (range > 0.0f) ? (s * black + o) / (range * range) : 0.0f;
}

// Green-channel noise model from a SENSOR_NOISE_PROFILE / DNG NoiseProfile
// laid out per CFA site in row-major 2x2 order (S0,O0,..,S3,O3). The two green
// sites (by CFA code: 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR) are averaged and mapped
// with the caller's normalization levels. Returns false (a/b untouched) when
// the profile or levels are invalid; callers then disable denoise rather than
// guess a model.
inline bool GreenNoiseToNormalized(const double* profile, size_t count, uint32_t cfa, float black,
                                   float white, float& a, float& b) {
    if (!profile || count < 8 || !(white > black) || !(black >= 0.0f)) return false;
    const size_t g0 = (cfa == 1u || cfa == 2u) ? 0 : 1;
    const size_t g1 = (cfa == 1u || cfa == 2u) ? 3 : 2;
    const float s = float(profile[g0 * 2] + profile[g1 * 2]) * 0.5f;
    const float o = float(profile[g0 * 2 + 1] + profile[g1 * 2 + 1]) * 0.5f;
    if (!std::isfinite(s) || !std::isfinite(o) || !(s >= 0.0f)) return false;
    CfaNoiseToNormalized(s, o, black, white, a, b);
    return true;
}

class DenoisePipeline {
   public:
    // Shaders are the default 16x16 builds of shaders/denoise_img_*.comp.
    DenoisePipeline(VkPhysicalDevice physicalDevice, VkDevice device, DenoiseShaders shaders);
    ~DenoisePipeline();
    DenoisePipeline(const DenoisePipeline&) = delete;
    DenoisePipeline& operator=(const DenoisePipeline&) = delete;

    // Denoises pre-WB linear srcView into dstView (RGBA16F GENERAL images,
    // caller-owned transitions; src and dst must be distinct images).
    // Writes timingPool queries 10->11 when non-null (matches the still
    // pipeline's denoiseMs slot). One submit by the caller covers everything.
    void record(VkCommandBuffer command, VkImageView srcView, VkImageView dstView, uint32_t width,
                uint32_t height, const DenoiseParams& params,
                VkQueryPool timingPool = VK_NULL_HANDLE);

    // Optional hook run between tiles; the caller may submit and re-begin the
    // same command buffer (with a memory barrier) so one still is not a single
    // long GPU submission that starves the viewfinder. Empty = one submission.
    void setTileBoundary(std::function<void()> boundary) { tileBoundary_ = std::move(boundary); }

    // Debug: preconditioned first-tile image + extent (for offline diagnosis).
    VkImage debugFineImage() const noexcept;
    uint32_t debugFineExtent() const noexcept;

   private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::function<void()> tileBoundary_;
};

}  // namespace raw_denoise
