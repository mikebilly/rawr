#include "imaging/LoficMergeCore.h"
#include "imaging/LoficStack.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d FAILED: %s\n", __FILE__, __LINE__,      \
                         #condition);                                           \
            return 1;                                                           \
        }                                                                       \
    } while (0)

namespace {

using namespace rawrcam::imaging;

// Pack black-included RAW14 (0..16383) to MIPI RAW14 (7 bytes per 4 pixels).
std::vector<uint8_t> packRaw14(const std::vector<int>& raw, uint32_t width, uint32_t rows) {
    const size_t rowBytes = size_t(width / 4u) * 7u;
    std::vector<uint8_t> out(size_t(rows) * rowBytes, 0u);
    for (uint32_t y = 0; y < rows; ++y) {
        uint8_t* dst = out.data() + size_t(y) * rowBytes;
        const int* src = raw.data() + size_t(y) * width;
        for (uint32_t x = 0; x < width; x += 4u, dst += 7u) {
            uint32_t lsb = 0u;
            for (uint32_t i = 0; i < 4u; ++i) {
                const uint32_t v = uint32_t(std::clamp(src[x + i], 0, 16383));
                dst[i] = uint8_t(v >> 6u);
                lsb |= (v & 63u) << (6u * i);
            }
            dst[4] = uint8_t(lsb & 0xffu);
            dst[5] = uint8_t((lsb >> 8u) & 0xffu);
            dst[6] = uint8_t((lsb >> 16u) & 0xffu);
        }
    }
    return out;
}

// Pack black-included RAW10 (0..1023) to MIPI RAW10 (5 bytes per 4 pixels).
std::vector<uint8_t> packRaw10(const std::vector<int>& raw, uint32_t width, uint32_t rows) {
    const size_t rowBytes = size_t(width / 4u) * 5u;
    std::vector<uint8_t> out(size_t(rows) * rowBytes, 0u);
    for (uint32_t y = 0; y < rows; ++y) {
        uint8_t* dst = out.data() + size_t(y) * rowBytes;
        const int* src = raw.data() + size_t(y) * width;
        for (uint32_t x = 0; x < width; x += 4u, dst += 5u) {
            uint32_t lsb = 0u;
            for (uint32_t i = 0; i < 4u; ++i) {
                const uint32_t v = uint32_t(std::clamp(src[x + i], 0, 1023));
                dst[i] = uint8_t(v >> 2u);
                lsb |= (v & 3u) << (2u * i);
            }
            dst[4] = uint8_t(lsb & 0xffu);
        }
    }
    return out;
}

// Synthesise a noisy Long+Short pair from a ground-truth linear Bayer scene (Long DN above black),
// shifted by (shiftCellsX * 2, shiftCellsY * 2) pixels.
void synthesizePair(const std::vector<float>& truth, uint32_t width, uint32_t rows, float k, float gain,
                    int shiftCellsX, int shiftCellsY, std::mt19937& rng, std::vector<uint8_t>& longPacked,
                    std::vector<uint8_t>& shortPacked) {
    std::normal_distribution<float> norm(0.0f, 1.0f);
    std::vector<int> rawL(size_t(width) * rows);
    std::vector<int> rawS(size_t(width) * rows);
    const int dx = shiftCellsX * 2;
    const int dy = shiftCellsY * 2;
    for (uint32_t y = 0; y < rows; ++y) {
        const int sy = std::clamp(int(y) - dy, 0, int(rows) - 1);
        const uint32_t alignedY = uint32_t((sy & ~1) | int(y & 1u));
        for (uint32_t x = 0; x < width; ++x) {
            const int sx = std::clamp(int(x) - dx, 0, int(width) - 1);
            const uint32_t alignedX = uint32_t((sx & ~1) | int(x & 1u));
            const float Ltrue = truth[size_t(alignedY) * width + alignedX];
            const float Strue = Ltrue / k;
            const float sdL = lofic_merge::longSigma1(Ltrue, gain);
            const float sdS = std::sqrt(std::max(Strue, 0.0f) / lofic_merge::kShortElecPerDn + 0.52f);
            rawL[size_t(y) * width + x] =
                std::clamp(int(std::lround(Ltrue + sdL * norm(rng))) + LoficStack::kLongBlack, 0, 16383);
            rawS[size_t(y) * width + x] =
                std::clamp(int(std::lround(Strue + sdS * norm(rng))) + LoficStack::kShortBlack, 0, 1023);
        }
    }
    longPacked = packRaw14(rawL, width, rows);
    shortPacked = packRaw10(rawS, width, rows);
}

// Compute RMSE against ground truth on a specific Bayer parity (py, px) in [x0, x1) x [y0, y1).
struct ErrorStats {
    double meanBias = 0.0;
    double rmse = 0.0;
    double sd = 0.0;
};

ErrorStats evalChannel(const std::vector<float>& merged, const std::vector<float>& truth, uint32_t width, uint32_t x0,
                       uint32_t y0, uint32_t x1, uint32_t y1, uint32_t px, uint32_t py, float fullScale) {
    double sumErr = 0.0, sumErr2 = 0.0;
    size_t n = 0;
    for (uint32_t y = (y0 & ~1u) + py; y < y1; y += 2u) {
        for (uint32_t x = (x0 & ~1u) + px; x < x1; x += 2u) {
            const double est = double(merged[size_t(y) * width + x]) * double(fullScale);
            const double err = est - double(truth[size_t(y) * width + x]);
            sumErr += err;
            sumErr2 += err * err;
            ++n;
        }
    }
    ErrorStats s;
    if (n > 0) {
        s.meanBias = sumErr / double(n);
        s.rmse = std::sqrt(sumErr2 / double(n));
        s.sd = std::sqrt(std::max(0.0, sumErr2 / double(n) - s.meanBias * s.meanBias));
    }
    return s;
}

// Reference floatToHalf matching LoficDngWriter.floatToHalf and halfToFloat matching DngSource.cpp.
uint16_t floatToHalf(float value) {
    uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof bits);
    if (int32_t(bits) <= 0) return 0u;
    const int exp = int((bits >> 23u) & 0xffu);
    const uint32_t mant = bits & 0x7fffffu;
    const int exp16 = exp - 112;
    if (exp16 >= 1) {
        if (exp16 >= 31) return 0x7bffu;
        const uint32_t halfMant = mant >> 13u;
        const uint32_t rem = mant & 0x1fffu;
        uint32_t h = (uint32_t(exp16) << 10u) | halfMant;
        if (rem > 0x1000u || (rem == 0x1000u && (halfMant & 1u) != 0u)) ++h;
        return uint16_t(h >= 0x7c00u ? 0x7bffu : h);
    }
    if (exp16 < -10) return 0u;
    const uint32_t fullMant = mant | 0x800000u;
    const uint32_t shift = uint32_t(14 - exp16);
    uint32_t h = fullMant >> shift;
    const uint32_t rem = fullMant & ((1u << shift) - 1u);
    const uint32_t mid = 1u << (shift - 1u);
    if (rem > mid || (rem == mid && (h & 1u) != 0u)) ++h;
    return uint16_t(h);
}

float halfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15u) << 31u;
    const uint32_t exp = (h >> 10u) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) bits = sign;
        else return sign ? -std::ldexp(float(mant), -24) : std::ldexp(float(mant), -24);
    } else if (exp == 31u) {
        bits = sign | 0x7f800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}

int testMathAndFloat16() {
    // Adaptive ramp contracts: higher at ISO 50, conservative against clipping bias at ISO 797.
    const auto [lo50, hi50] = lofic_merge::adaptiveRamp(1.0f);
    const auto [lo797, hi797] = lofic_merge::adaptiveRamp(15.94f);
    CHECK(hi50 > 15100.0f && hi50 <= 15200.0f);
    CHECK(hi797 >= 14550.0f && hi797 < 14800.0f);
    CHECK(lo50 < hi50 - 2000.0f && lo797 < hi797 - 2000.0f);

    // Perceptual weight monotonicity and endpoint exactness.
    for (float R : {1.0f, 1.5f, 4.0f, 8.0f, 16.0f}) {
        CHECK(lofic_merge::perceptualWeight(-0.1f, R) == 0.0f);
        CHECK(lofic_merge::perceptualWeight(0.0f, R) == 0.0f);
        CHECK(lofic_merge::perceptualWeight(1.0f, R) == 1.0f);
        CHECK(lofic_merge::perceptualWeight(1.1f, R) == 1.0f);
        float prev = 0.0f;
        for (int i = 1; i <= 100; ++i) {
            const float cur = lofic_merge::perceptualWeight(float(i) / 100.0f, R);
            CHECK(cur >= prev && cur <= 1.0f);
            prev = cur;
        }
    }
    // At R=8, midpoint weight stays below 0.5 (delays injecting noisy Short).
    CHECK(lofic_merge::perceptualWeight(0.5f, 8.0f) < 0.30f);

    // Float16 round-trip exactness (matching LoficDngWriter + DngSource).
    CHECK(floatToHalf(0.0f) == 0x0000u);
    CHECK(floatToHalf(-1.0f) == 0x0000u);
    CHECK(floatToHalf(8.0f) == 0x4800u);
    CHECK(halfToFloat(floatToHalf(8.0f)) == 8.0f);
    CHECK(floatToHalf(64000.0f) == 0x7bd0u);
    CHECK(halfToFloat(floatToHalf(64000.0f)) == 64000.0f);
    CHECK(floatToHalf(70000.0f) == 0x7bffu);
    // Precision near BlackLevel = 8: step <= 0.008 (vs 1.0 in uint16).
    const float v1 = halfToFloat(floatToHalf(8.01f));
    const float v2 = halfToFloat(floatToHalf(8.02f));
    CHECK(std::fabs(v1 - 8.01f) <= 0.004f);
    CHECK(v2 > v1);
    return 0;
}

int testDoorGradientAndStacking() {
    // 256x256 BGGR neutral gradient sweeping G from 10,000 to 22,000 Long DN at ISO 797 (4 frames with shifts).
    const uint32_t W = 256u, H = 256u;
    const int iso = 797;
    const float gain = 15.94f;
    const float k = 3327.0f;
    const float fullScale = k * lofic_merge::kShortClip;
    const std::array<float, 3> neutral{0.474f, 1.0f, 0.647f};

    std::vector<float> truth(size_t(W) * H);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            // Diagonal door-like gradient plus a horizontal moulding band in the upper half so both X and Y shifts
            // are strongly constrained inside the central globalShift window, leaving y=128..236 as clean door panel.
            float gTrue = 10000.0f + 12000.0f * (float(x) / float(W - 1u)) + 800.0f * (float(y) / float(H - 1u));
            if (y >= 80u && y < 100u) gTrue *= 0.35f;
            const bool ey = (y & 1u) == 0u, ex = (x & 1u) == 0u;
            float v = gTrue;
            if (ey && ex) v = gTrue * neutral[2];         // B
            else if (!ey && !ex) v = gTrue * neutral[0];  // R
            truth[size_t(y) * W + x] = v;
        }
    }

    std::mt19937 rng(42u);
    std::array<std::pair<int, int>, 4> shifts{{{0, 0}, {2, -1}, {-1, 2}, {1, 1}}};
    std::vector<std::vector<uint8_t>> longs(4), shorts(4);
    for (int f = 0; f < 4; ++f) {
        synthesizePair(truth, W, H, k, gain, shifts[size_t(f)].first, shifts[size_t(f)].second, rng, longs[size_t(f)],
                       shorts[size_t(f)]);
    }

    auto runStack = [&](bool guided, std::vector<float>& out) {
        LoficStack stack(W, H);
        for (int f = 0; f < 4; ++f) stack.add(longs[size_t(f)].data(), longs[size_t(f)].size(),
                                              shorts[size_t(f)].data(), shorts[size_t(f)].size());
        const std::string rep = stack.merge(0u, gain, k);
        const std::string mrep = stack.prepareMerge(k, iso, neutral, 0.0f, 0.0f, guided);
        std::printf("  door(guided=%d): %s | %s\n", int(guided), rep.c_str(), mrep.c_str());
        CHECK(stack.meanWeight() > 3.7f);
        out.resize(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y) stack.mergedRow(y, k, 0.0f, 0.0f, out.data() + size_t(y) * W);
        return 0;
    };

    std::vector<float> outUnguided, outGuided;
    CHECK(runStack(false, outUnguided) == 0);
    CHECK(runStack(true, outGuided) == 0);

    // Upper door region: x = 140..230, y = 128..236 -> G = 16,900..21,500 Long DN (pure Short G, pure Long R&B).
    const auto errU = evalChannel(outUnguided, truth, W, 140u, 128u, 230u, 236u, 1u, 0u, fullScale);
    const auto errG = evalChannel(outGuided, truth, W, 140u, 128u, 230u, 236u, 1u, 0u, fullScale);
    std::printf("  upper door G1: unguided sd=%.1f bias=%.1f | guided sd=%.1f bias=%.1f\n", errU.sd, errU.meanBias,
                errG.sd, errG.meanBias);
    CHECK(errU.sd > 1000.0);
    CHECK(errG.sd < 280.0);                                // > 5x noise reduction!
    CHECK(std::fabs(errG.meanBias - errU.meanBias) < 40.0);  // Guided introduces < 0.2% bias vs unguided!
    CHECK(std::fabs(errG.meanBias) < 150.0);
    return 0;
}

int testSharpColoredEdgeAndGuards() {
    const uint32_t W = 192u, H = 192u;
    const int iso = 797;
    const float gain = 15.94f;
    const float k = 3327.0f;
    const float fullScale = k * lofic_merge::kShortClip;
    const std::array<float, 3> neutral{0.474f, 1.0f, 0.647f};
    std::mt19937 rng(123u);

    auto runSingle = [&](const std::vector<float>& truth, std::vector<float>& out) {
        std::vector<uint8_t> lp, sp;
        synthesizePair(truth, W, H, k, gain, 0, 0, rng, lp, sp);
        LoficStack stack(W, H);
        stack.add(lp.data(), lp.size(), sp.data(), sp.size());
        stack.merge(0u, gain, k);
        stack.prepareMerge(k, iso, neutral, 0.0f, 0.0f, true);
        out.resize(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y) stack.mergedRow(y, k, 0.0f, 0.0f, out.data() + size_t(y) * W);
    };

    // Case 1: Sharp vertical edge (x < 96 dark, x >= 96 bright warm beige with G=18000, R=10800, B=9000).
    // Directional weighting must prevent dark halo on the bright side right next to x=96.
    {
        std::vector<float> truth(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool bright = x >= 96u;
                const bool ey = (y & 1u) == 0u, ex = (x & 1u) == 0u;
                float v = bright ? 18000.0f : 4000.0f;
                if (ey && ex) v = bright ? 9000.0f : 2600.0f;       // B
                else if (!ey && !ex) v = bright ? 10800.0f : 2000.0f;  // R
                truth[size_t(y) * W + x] = v;
            }
        std::vector<float> out;
        runSingle(truth, out);
        // Check G1 at x = 97 (literally 1 pixel inside bright side of vertical edge!).
        const auto edgeErr = evalChannel(out, truth, W, 96u, 20u, 98u, H - 20u, 1u, 0u, fullScale);
        std::printf("  sharp vertical edge G1 at x=97: meanBias=%.1f sd=%.1f\n", edgeErr.meanBias, edgeErr.sd);
        CHECK(std::fabs(edgeErr.meanBias) < 800.0);  // No 4000-DN dark halo!
    }

    // Case 2: Zone 2 (BOTH G=24000 and B=16500 clipped, ONLY R=11000 clean Long!).
    {
        std::vector<float> truth(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool ey = (y & 1u) == 0u, ex = (x & 1u) == 0u;
                truth[size_t(y) * W + x] = (ey && ex) ? 16500.0f : ((!ey && !ex) ? 11000.0f : 24000.0f);
            }
        std::vector<float> out;
        runSingle(truth, out);
        const auto gErr = evalChannel(out, truth, W, 24u, 24u, W - 24u, H - 24u, 1u, 0u, fullScale);
        const auto bErr = evalChannel(out, truth, W, 24u, 24u, W - 24u, H - 24u, 0u, 0u, fullScale);
        std::printf("  zone 2 (only R clean): G1 sd=%.1f bias=%.1f | B sd=%.1f bias=%.1f\n", gErr.sd, gErr.meanBias,
                    bErr.sd, bErr.meanBias);
        // Single-frame Short SD is ~2600 Long DN; guided must be much cleaner on BOTH G and B!
        CHECK(gErr.sd < 900.0);
        CHECK(bErr.sd < 700.0);
        CHECK(std::fabs(gErr.meanBias) < 350.0);
        CHECK(std::fabs(bErr.meanBias) < 350.0);
    }

    // Case 3: Saturated pure-green LED (G=22000, R=150, B=150) — must not blow up noise!
    {
        std::vector<float> truth(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool ey = (y & 1u) == 0u, ex = (x & 1u) == 0u;
                truth[size_t(y) * W + x] = (ey == ex) ? 150.0f : 22000.0f;
            }
        std::vector<float> out;
        runSingle(truth, out);
        const auto gErr = evalChannel(out, truth, W, 24u, 24u, W - 24u, H - 24u, 1u, 0u, fullScale);
        std::printf("  saturated green LED: G1 sd=%.1f bias=%.1f\n", gErr.sd, gErr.meanBias);
        CHECK(gErr.sd < 3200.0);  // Must stay near 1-frame Short SD (~2600), never explode!
        CHECK(std::fabs(gErr.meanBias) < 400.0);
    }

    // Case 4: Isoluminant pure-chroma step (R=8000, B=8000 everywhere; G jumps 16000 -> 30000 at x=96).
    {
        std::vector<float> truth(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const bool ey = (y & 1u) == 0u, ex = (x & 1u) == 0u;
                truth[size_t(y) * W + x] = (ey == ex) ? 8000.0f : (x < 96u ? 16000.0f : 30000.0f);
            }
        std::vector<float> out;
        runSingle(truth, out);
        // Right next to the isoluminant boundary (x=98..102), chroma guard must preserve ~30000!
        const auto nearEdge = evalChannel(out, truth, W, 98u, 24u, 104u, H - 24u, 1u, 0u, fullScale);
        std::printf("  isoluminant chroma edge (x=98..104): bias=%.1f sd=%.1f\n", nearEdge.meanBias, nearEdge.sd);
        CHECK(std::fabs(nearEdge.meanBias) < 2500.0);  // Must not smear 14000-DN step!
    }
    return 0;
}

int testHighlightOnlyAlignment() {
    // Entire frame has Long completely saturated (> 30,000 Long DN), while Short has sharp bright texture
    // shifted by (+4, -2) Bayer cells (+8, -4 pixels). Log-merged alignLuma must lock onto Short texture!
    const uint32_t W = 256u, H = 256u;
    const float gain = 15.94f;
    const float k = 3327.0f;
    // Non-periodic bright highlight window-frame cross (both levels 100% clipped in Long, 24 vs 120 in Short!).
    // The third bar is diagonal (Anton Tretiakov, Dec 6): three axis-aligned edges all missed globalShift's every-3rd-cell
    // sampling phase, so 6,-4 and 8,-4 tied at zero error and the result depended on the standard library's normal_distribution.
    std::vector<float> truth(size_t(W) * H);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const bool frameBar = (x >= 108u && x < 140u) || (y >= 96u && y < 124u) ||
                                  (x + y >= 256u && x + y < 288u);
            truth[size_t(y) * W + x] = frameBar ? 80000.0f : 400000.0f;
        }
    std::mt19937 rng(777u);
    std::vector<uint8_t> l0, s0, l1, s1;
    synthesizePair(truth, W, H, k, gain, 0, 0, rng, l0, s0);
    synthesizePair(truth, W, H, k, gain, 4, -2, rng, l1, s1);

    LoficStack stack(W, H);
    stack.add(l0.data(), l0.size(), s0.data(), s0.size());
    stack.add(l1.data(), l1.size(), s1.data(), s1.size());
    const std::string rep = stack.merge(0u, gain, k);
    std::printf("  highlight-only alignment: %s\n", rep.c_str());
    CHECK(rep.find("shift 8,-4 px") != std::string::npos);
    CHECK(stack.meanWeight() > 1.85f);
    return 0;
}

}  // namespace

int main() {
    if (testMathAndFloat16() != 0) return 1;
    if (testDoorGradientAndStacking() != 0) return 1;
    if (testSharpColoredEdgeAndGuards() != 0) return 1;
    if (testHighlightOnlyAlignment() != 0) return 1;
    std::puts("lofic_merge_test ok");
    return 0;
}
