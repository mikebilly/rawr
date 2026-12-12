#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

namespace rawrcam::imaging {

// Rawr 17U fork: LOFIC Long (DCG, RAW14) + Short (LOFIC overflow, RAW10) merge core.
//
// Solves the sharp noise-level border that appears where a channel (usually Green) crosses
// the Long clip at high ISO (e.g. ISO 797, k ~ 3327, where Short read+quant noise is ~8x Long noise
// even after multi-frame stacking):
//   1. Noise-adaptive ramp ceiling (`rampHi = clamp(kLongClip - 2.2 * sigmaL1, 14550, 15200)`) so
//      low-ISO shots use Long almost up to 15359 while high-ISO shots avoid single-frame clipping bias.
//   2. Cross-channel Long-guided reconstruction in raw BGGR Bayer space: whenever a channel enters
//      the Short zone while >= 1 sibling color channel is still cleanly unclipped in Long (+0.6..+1.1 EV
//      above Green clip on neutral/daylight highlights), the local color ratio k*S / L_sibling is
//      estimated via a joint-bilateral filter whose range & color-ratio weights depend strictly on the
//      clean Long channels. Directional gradient weighting prevents edge halos, continuous variance
//      weighting protects saturated pure-color lights, and a 3x3 residual chi-square gate protects
//      isoluminant chromatic edges.
//   3. Perceptual log-SD smoothstep blend w(t) = (R^s - 1) / (R - 1), s = t^2*(3 - 2*t), driven by
//      a locally smoothed control signal so noise transitions smoothly without rectification flicker.
//
// Portable C++17 (no Android-only dependencies) so it compiles identically on device and in host tests.
namespace lofic_merge {

inline constexpr float kLongClip = 15359.0f;
inline constexpr float kShortClip = 959.0f;
// Measured 29 Nov 2026 on Xiaomi 17 Ultra OV50X mode 5: Short read var 0.52 + RAW10 quantization 1/12.
inline constexpr float kShortReadQuantVar = 0.52f + 1.0f / 12.0f;
inline constexpr float kShortElecPerDn = 480.0f;

// Single-frame Long noise variance (in Long DN^2) at black-subtracted signal L and analog gain = min(ISO/50, 15.94).
inline float longVar1(float L, float gain) noexcept {
    const float shot = 0.43f * gain;
    const float readSd = 0.45f + 0.45f * gain;
    return shot * std::max(L, 0.0f) + readSd * readSd;
}

inline float longSigma1(float L, float gain) noexcept { return std::sqrt(longVar1(L, gain)); }

// Single-frame Short noise variance (in Short DN^2) at black-subtracted signal S.
inline float shortVar1(float S) noexcept { return std::max(S, 0.0f) / kShortElecPerDn + kShortReadQuantVar; }

// Noise-adaptive default merge band in black-subtracted Long DN.
inline std::pair<float, float> adaptiveRamp(float gain) noexcept {
    const float sdClip = longSigma1(15000.0f, gain);
    const float hi = std::clamp(kLongClip - 2.2f * sdClip, 14550.0f, 15200.0f);
    const float lo = std::max(10000.0f, hi - 2200.0f);
    return {lo, hi};
}

inline float smoothstep01(float t) noexcept {
    const float c = std::clamp(t, 0.0f, 1.0f);
    return c * c * (3.0f - 2.0f * c);
}

// Perceptual log-SD smoothstep weight:
//   - exact 0 at t <= 0, exact 1 at t >= 1, C1-smooth zero slope at both endpoints;
//   - as noiseRatio R -> 1, reduces continuously to cubic smoothstep s = t^2 * (3 - 2*t);
//   - for R > 1, rises as (R^s - 1) / (R - 1) so log(sigma) grows smoothly across the band.
inline float perceptualWeight(float t, float noiseRatio) noexcept {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    const float s = t * t * (3.0f - 2.0f * t);
    if (noiseRatio <= 1.05f) return s;
    const float r = std::min(noiseRatio, 32.0f);
    return (std::pow(r, s) - 1.0f) / (r - 1.0f);
}

// Fast rational approximation to exp(-d2) (matches exp(-d2) within ~2% out to d2 = 3, no exp() calls).
inline float fastWeight(float d2) noexcept {
    const float u = 1.0f + 0.5f * d2 + 0.125f * d2 * d2;
    return 1.0f / (u * u);
}

struct Params {
    float k = 207.0f;
    float gain = 1.0f;
    // Camera AsShotNeutral {nR, nG, nB}; zeros or non-positive fall back to unity WB.
    std::array<float, 3> neutral{1.0f, 1.0f, 1.0f};
    // <= 0 selects noise-adaptive defaults from `gain`.
    float rampLo = 0.0f;
    float rampHi = 0.0f;
    bool guided = true;
};

struct Stats {
    float rampLo = 0.0f;
    float rampHi = 0.0f;
    uint32_t activeTiles = 0;
    uint32_t totalTiles = 0;
    uint64_t guidedPixels = 0;
    uint64_t fallbackShortPixels = 0;
};

namespace detail {

// Interpolates the two sibling color channels of a BGGR pixel from `meanL`, plus directional gradients.
// BGGR layout:
//   (even y, even x) = B   -> diag R (A), axial G (B)
//   (even y, odd  x) = G1  -> vert R (A), horiz B (B)
//   (odd  y, even x) = G2  -> horiz R (A), vert B (B)
//   (odd  y, odd  x) = R   -> axial G (A), diag B (B)
struct SiblingGuides {
    float valA = 0.0f;
    float valB = 0.0f;
    float gradA = 0.0f;
    float gradB = 0.0f;
    float cleanA = 0.0f;
    float cleanB = 0.0f;
    float varScaleA = 0.5f;
    float varScaleB = 0.5f;
};

inline float channelCleanWeight(float maxSample, float cleanLo, float cleanHi) noexcept {
    if (maxSample <= cleanLo) return 1.0f;
    if (maxSample >= cleanHi) return 0.0f;
    return 1.0f - smoothstep01((maxSample - cleanLo) / std::max(1.0f, cleanHi - cleanLo));
}

inline SiblingGuides sampleSiblings(const float* meanL, uint32_t width, uint32_t x, uint32_t y, float cleanLo,
                                    float cleanHi, float minGuideVal, float wbR, float wbB) noexcept {
    SiblingGuides g;
    const size_t idx = size_t(y) * width + x;
    const bool ey = (y & 1u) == 0u;
    const bool ex = (x & 1u) == 0u;

    if (ey && !ex) {
        // G1: vertical neighbors are R (A), horizontal neighbors are B (B).
        const float rT = meanL[idx - width], rB = meanL[idx + width];
        const float bL = meanL[idx - 1u], bR = meanL[idx + 1u];
        g.valA = 0.5f * (rT + rB);
        g.valB = 0.5f * (bL + bR);
        g.gradA = std::fabs(rT - rB) * wbR;
        g.gradB = std::fabs(bL - bR) * wbB;
        g.cleanA = g.valA > minGuideVal ? channelCleanWeight(std::max(rT, rB), cleanLo, cleanHi) : 0.0f;
        g.cleanB = g.valB > minGuideVal ? channelCleanWeight(std::max(bL, bR), cleanLo, cleanHi) : 0.0f;
        g.varScaleA = 0.5f;
        g.varScaleB = 0.5f;
    } else if (!ey && ex) {
        // G2: horizontal neighbors are R (A), vertical neighbors are B (B).
        const float rL = meanL[idx - 1u], rR = meanL[idx + 1u];
        const float bT = meanL[idx - width], bB = meanL[idx + width];
        g.valA = 0.5f * (rL + rR);
        g.valB = 0.5f * (bT + bB);
        g.gradA = std::fabs(rL - rR) * wbR;
        g.gradB = std::fabs(bT - bB) * wbB;
        g.cleanA = g.valA > minGuideVal ? channelCleanWeight(std::max(rL, rR), cleanLo, cleanHi) : 0.0f;
        g.cleanB = g.valB > minGuideVal ? channelCleanWeight(std::max(bT, bB), cleanLo, cleanHi) : 0.0f;
        g.varScaleA = 0.5f;
        g.varScaleB = 0.5f;
    } else if (ey && ex) {
        // B: diagonal neighbors are R (A), axial neighbors are G (B).
        const float rTL = meanL[idx - width - 1u], rTR = meanL[idx - width + 1u];
        const float rBL = meanL[idx + width - 1u], rBR = meanL[idx + width + 1u];
        const float d1 = std::fabs(rTL - rBR), d2 = std::fabs(rTR - rBL);
        const float w1 = 1.0f / (d1 * d1 + 400.0f), w2 = 1.0f / (d2 * d2 + 400.0f);
        g.valA = (w1 * 0.5f * (rTL + rBR) + w2 * 0.5f * (rTR + rBL)) / (w1 + w2);
        g.gradA = std::min(d1, d2) * wbR;
        const float rMax = std::max(std::max(rTL, rTR), std::max(rBL, rBR));
        g.cleanA = g.valA > minGuideVal ? channelCleanWeight(rMax, cleanLo, cleanHi) : 0.0f;
        g.varScaleA = 0.35f;

        const float gL = meanL[idx - 1u], gR = meanL[idx + 1u];
        const float gT = meanL[idx - width], gB = meanL[idx + width];
        const float dh = std::fabs(gL - gR), dv = std::fabs(gT - gB);
        const float wh = 1.0f / (dh * dh + 400.0f), wv = 1.0f / (dv * dv + 400.0f);
        g.valB = (wh * 0.5f * (gL + gR) + wv * 0.5f * (gT + gB)) / (wh + wv);
        g.gradB = std::min(dh, dv);
        const float gMax = std::max(std::max(gL, gR), std::max(gT, gB));
        g.cleanB = g.valB > minGuideVal ? channelCleanWeight(gMax, cleanLo, cleanHi) : 0.0f;
        g.varScaleB = 0.35f;
    } else {
        // R: axial neighbors are G (A), diagonal neighbors are B (B).
        const float gL = meanL[idx - 1u], gR = meanL[idx + 1u];
        const float gT = meanL[idx - width], gB = meanL[idx + width];
        const float dh = std::fabs(gL - gR), dv = std::fabs(gT - gB);
        const float wh = 1.0f / (dh * dh + 400.0f), wv = 1.0f / (dv * dv + 400.0f);
        g.valA = (wh * 0.5f * (gL + gR) + wv * 0.5f * (gT + gB)) / (wh + wv);
        g.gradA = std::min(dh, dv);
        const float gMax = std::max(std::max(gL, gR), std::max(gT, gB));
        g.cleanA = g.valA > minGuideVal ? channelCleanWeight(gMax, cleanLo, cleanHi) : 0.0f;
        g.varScaleA = 0.35f;

        const float bTL = meanL[idx - width - 1u], bTR = meanL[idx - width + 1u];
        const float bBL = meanL[idx + width - 1u], bBR = meanL[idx + width + 1u];
        const float d1 = std::fabs(bTL - bBR), d2 = std::fabs(bTR - bBL);
        const float w1 = 1.0f / (d1 * d1 + 400.0f), w2 = 1.0f / (d2 * d2 + 400.0f);
        g.valB = (w1 * 0.5f * (bTL + bBR) + w2 * 0.5f * (bTR + bBL)) / (w1 + w2);
        g.gradB = std::min(d1, d2) * wbB;
        const float bMax = std::max(std::max(bTL, bTR), std::max(bBL, bBR));
        g.cleanB = g.valB > minGuideVal ? channelCleanWeight(bMax, cleanLo, cleanHi) : 0.0f;
        g.varScaleB = 0.35f;
    }
    return g;
}

// Edge-preserving 5-point same-color smoothing of Long around (x, y) to drive the merge ramp
// without single-pixel noise rectification. Hard-clipped pixels still force full Short transition.
inline float smoothControlLong(const float* meanL, uint32_t width, uint32_t rows, uint32_t x, uint32_t y,
                               float sigmaL, float rampHi) noexcept {
    const float c = meanL[size_t(y) * width + x];
    if (c >= rampHi) return c;
    if (x < 2u || y < 2u || x + 2u >= width || y + 2u >= rows) return c;
    const float invSig2 = 1.0f / std::max(1.0f, 9.0f * sigmaL * sigmaL);
    float sum = c;
    float wSum = 1.0f;
    const float nbs[4] = {
        meanL[size_t(y) * width + (x - 2u)],
        meanL[size_t(y) * width + (x + 2u)],
        meanL[size_t(y - 2u) * width + x],
        meanL[size_t(y + 2u) * width + x],
    };
    for (float nb : nbs) {
        const float d = nb - c;
        const float w = 1.0f / (1.0f + d * d * invSig2);
        sum += w * nb;
        wSum += w;
    }
    return sum / wSum;
}

}  // namespace detail

// Merges averaged Long (`meanL`) and averaged Short (`meanS`) into normalized linear output `out`
// (where 1.0 = k * 959 Long DN).
// - `cellWeight`: optional half-res (`(width/2) * (rows/2)`) effective frames per 2x2 Bayer cell (null => 1.0).
// - `clippedL`: optional full-res count of constituent frames that hit `kLongClip` at each pixel (null => none).
inline Stats mergeImage(const float* meanL, const float* meanS, const float* cellWeight, const uint8_t* clippedL,
                        uint32_t width, uint32_t rows, const Params& params, float* out) {
    Stats stats{};
    if (!meanL || !meanS || !out || width < 4u || rows < 4u) return stats;

    const float k = std::max(params.k, 1.0f);
    const float gain = std::clamp(params.gain, 1.0f, 15.94f);
    const auto [defLo, defHi] = adaptiveRamp(gain);
    const float rampLo = params.rampLo > 0.0f ? std::clamp(params.rampLo, 1000.0f, 15100.0f) : defLo;
    const float rampHi =
        params.rampHi > 0.0f ? std::clamp(params.rampHi, rampLo + 200.0f, 15300.0f) : std::max(rampLo + 200.0f, defHi);
    const float span = std::max(1.0f, rampHi - rampLo);
    const float scale = 1.0f / (k * kShortClip);
    const uint32_t cw = width / 2u;

    float wbR = 1.0f, wbB = 1.0f;
    if (params.neutral[0] > 1e-4f && params.neutral[1] > 1e-4f && params.neutral[2] > 1e-4f) {
        wbR = std::clamp(params.neutral[1] / params.neutral[0], 0.3f, 5.0f);
        wbB = std::clamp(params.neutral[1] / params.neutral[2], 0.3f, 5.0f);
    }

    const float sdClip1 = longSigma1(15000.0f, gain);
    // Clean guide channel comes directly from raw Long (`meanL`), which stays linear up to rampHi:
    // fade smoothly from 1.0 at cleanLo down to 0.0 at cleanHi before any sibling clips.
    const float cleanHi = std::min(rampHi, kLongClip - 2.2f * sdClip1);
    const float cleanLo = std::max(1000.0f, cleanHi - 1400.0f);
    const float minGuideFloor = std::max(120.0f, 3.0f * sdClip1);

    constexpr uint32_t kTile = 64u;
    constexpr int kRadius = 8;
    constexpr uint32_t kHalo = uint32_t(kRadius);
    constexpr uint32_t kScratchSide = kTile + 2u * kHalo;  // 80 x 80 fits in L1/L2 cache
    const uint32_t tilesX = (width + kTile - 1u) / kTile;
    const uint32_t tilesY = (rows + kTile - 1u) / kTile;
    stats.rampLo = rampLo;
    stats.rampHi = rampHi;
    stats.totalTiles = tilesX * tilesY;

    const auto runThreads = [](uint32_t count, auto&& fn) {
        const uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        const uint32_t step = std::max(1u, (count + threads - 1u) / threads);
        if (threads <= 1u || count <= 1u) {
            fn(0u, count);
            return;
        }
        std::vector<std::thread> pool;
        pool.reserve(threads);
        for (uint32_t y0 = 0u; y0 < count; y0 += step) {
            pool.emplace_back([&fn, y0, y1 = std::min(count, y0 + step)] { fn(y0, y1); });
        }
        for (auto& t : pool) t.join();
    };

    // Step 1: Identify tiles containing any pixel that enters the merge band; fast-copy pure Long tiles.
    std::vector<uint8_t> tileActive(size_t(tilesX) * tilesY, 0u);
    runThreads(tilesY, [&](uint32_t ty0, uint32_t ty1) {
        for (uint32_t ty = ty0; ty < ty1; ++ty) {
            const uint32_t y0 = ty * kTile;
            const uint32_t y1 = std::min(rows, y0 + kTile);
            for (uint32_t tx = 0u; tx < tilesX; ++tx) {
                const uint32_t x0 = tx * kTile;
                const uint32_t x1 = std::min(width, x0 + kTile);
                bool active = false;
                for (uint32_t y = y0; y < y1 && !active; ++y) {
                    const float* rowL = meanL + size_t(y) * width;
                    const uint8_t* rowClip = clippedL ? (clippedL + size_t(y) * width) : nullptr;
                    for (uint32_t x = x0; x < x1; ++x) {
                        if (rowL[x] > rampLo || (rowClip && rowClip[x] > 0u)) {
                            active = true;
                            break;
                        }
                    }
                }
                if (active) {
                    tileActive[size_t(ty) * tilesX + tx] = 1u;
                } else {
                    for (uint32_t y = y0; y < y1; ++y) {
                        const float* rowL = meanL + size_t(y) * width;
                        float* rowO = out + size_t(y) * width;
                        for (uint32_t x = x0; x < x1; ++x) rowO[x] = rowL[x] * scale;
                    }
                }
            }
        }
    });

    for (uint8_t a : tileActive) stats.activeTiles += a;
    if (stats.activeTiles == 0u) return stats;

    // Guided filter parameters:
    //   - Radius 8 px (step 2 => 9x9 = 81 same-parity sites = 17x17 px Bayer footprint).
    //   - Spatial sigma = 4.5 px, clean-guide relative intensity sigma = 4.5%, color-ratio sigma = 5.0%.
    constexpr float kInvSp2 = 1.0f / (2.0f * 4.5f * 4.5f);
    constexpr float kInvRngRel2 = 1.0f / (2.0f * 0.045f * 0.045f);
    constexpr float kInvColRel2 = 1.0f / (2.0f * 0.050f * 0.050f);
    const float k2 = k * k;

    std::vector<uint64_t> rowGuided(tilesY, 0u);
    std::vector<uint64_t> rowFallback(tilesY, 0u);

    // Step 2: Process active tiles in parallel with a thread-local 80x80 sibling cache.
    runThreads(tilesY, [&](uint32_t ty0, uint32_t ty1) {
        std::vector<float> bufValA(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufValB(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufCleanA(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufCleanB(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufGradA(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufGradB(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufVarA(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufVarB(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufSig(size_t(kScratchSide) * kScratchSide);
        std::vector<float> bufKS(size_t(kScratchSide) * kScratchSide);
        std::vector<uint8_t> bufInShort(size_t(kScratchSide) * kScratchSide);

        for (uint32_t ty = ty0; ty < ty1; ++ty) {
            uint64_t localGuided = 0u;
            uint64_t localFallback = 0u;
            const uint32_t y0 = ty * kTile;
            const uint32_t y1 = std::min(rows, y0 + kTile);
            for (uint32_t tx = 0u; tx < tilesX; ++tx) {
                if (!tileActive[size_t(ty) * tilesX + tx]) continue;
                const uint32_t x0 = tx * kTile;
                const uint32_t x1 = std::min(width, x0 + kTile);

                // Populate tile + halo scratch buffers once per active tile (~50x fewer sibling samples).
                const uint32_t hx0 = x0 > kHalo ? (x0 - kHalo) : 0u;
                const uint32_t hy0 = y0 > kHalo ? (y0 - kHalo) : 0u;
                const uint32_t hx1 = std::min(width, x1 + kHalo);
                const uint32_t hy1 = std::min(rows, y1 + kHalo);
                const uint32_t sw = hx1 - hx0;
                const uint32_t sh = hy1 - hy0;

                if (params.guided) {
                    for (uint32_t sy = 0u; sy < sh; ++sy) {
                        const uint32_t py = hy0 + sy;
                        const bool yInterior = py >= 1u && py + 1u < rows;
                        const size_t sRow = size_t(sy) * sw;
                        const size_t pRow = size_t(py) * width;
                        for (uint32_t sx = 0u; sx < sw; ++sx) {
                            const uint32_t px = hx0 + sx;
                            const size_t si = sRow + sx;
                            const size_t pi = pRow + px;
                            const float pL = meanL[pi];
                            const float pKS = k * meanS[pi];
                            const bool pClip = clippedL && clippedL[pi] > 0u;
                            const bool inShort = (pL >= rampLo) || pClip;
                            bufKS[si] = pKS;
                            bufSig[si] = inShort ? pKS : pL;
                            bufInShort[si] = inShort ? 1u : 0u;
                            if (yInterior && px >= 1u && px + 1u < width) {
                                const auto sib = detail::sampleSiblings(meanL, width, px, py, cleanLo, cleanHi,
                                                                        minGuideFloor, wbR, wbB);
                                bufValA[si] = sib.valA;
                                bufValB[si] = sib.valB;
                                bufCleanA[si] = sib.cleanA;
                                bufCleanB[si] = sib.cleanB;
                                bufGradA[si] = sib.gradA;
                                bufGradB[si] = sib.gradB;
                                bufVarA[si] = sib.varScaleA;
                                bufVarB[si] = sib.varScaleB;
                            } else {
                                bufCleanA[si] = 0.0f;
                                bufCleanB[si] = 0.0f;
                            }
                        }
                    }
                }

                for (uint32_t y = y0; y < y1; ++y) {
                    const size_t rowOff = size_t(y) * width;
                    const float* rowCW = cellWeight ? (cellWeight + size_t(y >> 1u) * cw) : nullptr;
                    const uint32_t sy = y - hy0;
                    const size_t sRowOff = size_t(sy) * sw;
                    for (uint32_t x = x0; x < x1; ++x) {
                        const size_t idx = rowOff + x;
                        const float lv = meanL[idx];
                        const uint8_t clipCnt = clippedL ? clippedL[idx] : 0u;
                        if (lv <= rampLo && clipCnt == 0u) {
                            out[idx] = lv * scale;
                            continue;
                        }

                        const float wFrames = rowCW ? std::max(1.0f, rowCW[x >> 1u]) : 1.0f;
                        const float invW = 1.0f / wFrames;
                        const float sv = meanS[idx];
                        const float ks = k * sv;
                        const float varL = longVar1(std::max(lv, 0.0f), gain) * invW;
                        const float sdL = std::sqrt(varL);
                        const float varKS = k2 * shortVar1(sv) * invW;

                        float sEst = ks;
                        float varEst = varKS;

                        // Layer 1: Cross-channel Long-guided reconstruction when >= 1 sibling is clean Long
                        // and Short is significantly noisier than Long (R > ~1.35).
                        if (params.guided && varKS > 1.8f * varL) {
                            const uint32_t sx = x - hx0;
                            const size_t cSi = sRowOff + sx;
                            const float cCleanA = bufCleanA[cSi];
                            const float cCleanB = bufCleanB[cSi];
                            const bool useA = cCleanA > 0.0f;
                            const bool useB = cCleanB > 0.0f;

                            if (useA || useB) {
                                const float cValA = bufValA[cSi];
                                const float cValB = bufValB[cSi];
                                const float rbCenter = (useA && useB) ? (cValA / std::max(cValB, 1.0f)) : 0.0f;
                                const float invCenterA = useA ? (1.0f / cValA) : 0.0f;
                                const float invCenterB = useB ? (1.0f / cValB) : 0.0f;

                                float sumWS_A = 0.0f, sumWL_A = 0.0f, sumW_A = 0.0f;
                                float sumWS_B = 0.0f, sumWL_B = 0.0f, sumW_B = 0.0f;
                                float locS_A = 0.0f, locL_A = 0.0f, locN_A = 0.0f;
                                float locS_B = 0.0f, locL_B = 0.0f, locN_B = 0.0f;

                                const int minSy = std::max(0, int(sy) - kRadius);
                                const int maxSy = std::min(int(sh) - 1, int(sy) + kRadius);
                                const int minSx = std::max(0, int(sx) - kRadius);
                                const int maxSx = std::min(int(sw) - 1, int(sx) + kRadius);
                                // Align to the exact same Bayer parity as (sx, sy).
                                const int ny0 = ((minSy & 1) == (int(sy) & 1)) ? minSy : (minSy + 1);
                                const int nx0 = ((minSx & 1) == (int(sx) & 1)) ? minSx : (minSx + 1);

                                for (int ny = ny0; ny <= maxSy; ny += 2) {
                                    const int dy = ny - int(sy);
                                    const bool in3y = (dy >= -2 && dy <= 2);
                                    const float dy2 = float(dy * dy);
                                    const size_t nRow = size_t(ny) * sw;
                                    for (int nx = nx0; nx <= maxSx; nx += 2) {
                                        const size_t ni = nRow + size_t(nx);
                                        const float nCleanA = bufCleanA[ni];
                                        const float nCleanB = bufCleanB[ni];
                                        if (nCleanA <= 0.0f && nCleanB <= 0.0f) continue;

                                        const int dx = nx - int(sx);
                                        const float sp2 = (float(dx * dx) + dy2) * kInvSp2;
                                        const float nSig = bufSig[ni];
                                        const bool in3 = in3y && (dx >= -2 && dx <= 2) && (bufInShort[ni] != 0u);

                                        float colDist2 = 0.0f;
                                        if (useA && useB && nCleanA > 0.0f && nCleanB > 0.0f) {
                                            const float rb = bufValA[ni] / std::max(bufValB[ni], 1.0f);
                                            const float rbd = (rb - rbCenter) / std::max(rbCenter, 0.1f);
                                            colDist2 = rbd * rbd * kInvColRel2;
                                        }

                                        if (useA && nCleanA > 0.0f) {
                                            const float nValA = bufValA[ni];
                                            const float rel = (nValA - cValA) * invCenterA;
                                            const float d2 = sp2 + rel * rel * kInvRngRel2 + colDist2;
                                            const float w = nCleanA * fastWeight(d2);
                                            sumWS_A += w * nSig;
                                            sumWL_A += w * nValA;
                                            sumW_A += w;
                                            if (in3 && rel * rel < 0.01f) {
                                                locS_A += bufKS[ni];
                                                locL_A += nValA;
                                                locN_A += 1.0f;
                                            }
                                        }
                                        if (useB && nCleanB > 0.0f) {
                                            const float nValB = bufValB[ni];
                                            const float rel = (nValB - cValB) * invCenterB;
                                            const float d2 = sp2 + rel * rel * kInvRngRel2 + colDist2;
                                            const float w = nCleanB * fastWeight(d2);
                                            sumWS_B += w * nSig;
                                            sumWL_B += w * nValB;
                                            sumW_B += w;
                                            if (in3 && rel * rel < 0.01f) {
                                                locS_B += bufKS[ni];
                                                locL_B += nValB;
                                                locN_B += 1.0f;
                                            }
                                        }
                                    }
                                }

                                const float gradFloor2 = std::max(400.0f, 16.0f * varL);
                                float predNum = 0.0f, predDen = 0.0f, predVarNum = 0.0f;
                                float maxChromaZ2 = 0.0f;

                                const auto accumGuide = [&](bool ok, float cleanW, float cVal, float grad,
                                                            float varScale, float sumWS, float sumWL, float sumW,
                                                            float locS, float locL, float locN) {
                                    if (!ok || sumWL <= 1e-3f || sumW < 1.5f) return;
                                    const float rho = std::clamp(sumWS / sumWL, 0.05f, 20.0f);
                                    const float gHat = cVal * rho;
                                    const float guideVar =
                                        rho * rho * varScale * longVar1(cVal, gain) * invW + varKS / std::max(1.0f, sumW);
                                    const float dirW = 1.0f / (grad * grad + gradFloor2);
                                    const float wt = cleanW * dirW / std::max(1.0f, guideVar);
                                    predNum += wt * gHat;
                                    predDen += wt;
                                    predVarNum += wt * wt * guideVar;
                                    if (locN >= 3.0f) {
                                        const float meanRes = (locS - rho * locL) / locN;
                                        const float z2 = (meanRes * meanRes) / std::max(1.0f, varKS / locN);
                                        maxChromaZ2 = std::max(maxChromaZ2, z2);
                                    }
                                };

                                accumGuide(useA, cCleanA, cValA, bufGradA[cSi], bufVarA[cSi], sumWS_A, sumWL_A, sumW_A,
                                           locS_A, locL_A, locN_A);
                                accumGuide(useB, cCleanB, cValB, bufGradB[cSi], bufVarB[cSi], sumWS_B, sumWL_B, sumW_B,
                                           locS_B, locL_B, locN_B);

                                if (predDen > 0.0f) {
                                    const float gGuided = predNum / predDen;
                                    const float varGuided = predVarNum / (predDen * predDen);
                                    // Gate 1: isoluminant chroma-edge check (1 up to z=3.5 sigma, 0 from z=5.0 sigma;
                                    // avoids false triggers on normal Short noise while catching real chroma steps).
                                    const float chromaTrust = std::clamp((25.0f - maxChromaZ2) / 12.75f, 0.0f, 1.0f);
                                    // Gate 2: cleanliness envelope (smooth fade out as last sibling nears rampLo).
                                    const float cleanTrust = std::max(cCleanA, cCleanB);
                                    // Gate 3: continuous variance trust (1 when varGuided << varKS, 0 when >= varKS).
                                    const float varTrust = std::clamp(1.0f - varGuided / std::max(1.0f, varKS), 0.0f, 1.0f);
                                    const float trust = chromaTrust * cleanTrust * varTrust;
                                    if (trust > 0.01f) {
                                        sEst = trust * gGuided + (1.0f - trust) * ks;
                                        varEst = trust * trust * varGuided + (1.0f - trust) * (1.0f - trust) * varKS;
                                        ++localGuided;
                                    } else {
                                        ++localFallback;
                                    }
                                } else {
                                    ++localFallback;
                                }
                            } else {
                                ++localFallback;
                            }
                        } else {
                            ++localFallback;
                        }

                        // Blend Long with (Guided) Short using smoothed Long control & perceptual log-SD ramp.
                        const float lCtrl = detail::smoothControlLong(meanL, width, rows, x, y, sdL, rampHi);
                        float t = (lCtrl - rampLo) / span;
                        if (lv >= kLongClip - 0.5f) {
                            t = 1.0f;
                        } else if (clipCnt > 0u) {
                            const float clipFrac = std::min(1.0f, float(clipCnt) * invW);
                            t = std::max(t, std::min(1.0f, 1.5f * clipFrac));
                        }
                        const float noiseRatio = std::sqrt(std::max(1.0f, varEst / std::max(1.0f, varL)));
                        const float w = perceptualWeight(t, noiseRatio);
                        out[idx] = ((1.0f - w) * lv + w * sEst) * scale;
                    }
                }
            }
            rowGuided[ty] = localGuided;
            rowFallback[ty] = localFallback;
        }
    });

    for (uint32_t ty = 0u; ty < tilesY; ++ty) {
        stats.guidedPixels += rowGuided[ty];
        stats.fallbackShortPixels += rowFallback[ty];
    }
    return stats;
}

}  // namespace lofic_merge
}  // namespace rawrcam::imaging
