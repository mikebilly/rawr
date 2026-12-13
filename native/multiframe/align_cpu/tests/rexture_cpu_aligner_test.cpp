// The CPU alignment on synthetic frames: a smooth textured scene sampled with a known sub-pixel shift. Checks that the finest-level
// flow recovers the shift (companion sample at o + flow equals the reference at o) and that the result does not depend on the
// number of worker threads.
#include <rawr/raw_align_cpu/RextureCpuAligner.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

namespace {
constexpr int kW = 1024, kH = 768;
constexpr float kBlack = 64.0f, kWhite = 1023.0f;

struct Scene {
    struct Wave { float fx, fy, phase, amp; };
    std::vector<Wave> waves;
    explicit Scene(unsigned seed) {
        std::mt19937 rng(seed);
        std::uniform_real_distribution<float> period(7.0f, 70.0f), angle(0.0f, 6.2831853f), phase(0.0f, 6.2831853f), amp(0.4f, 1.0f);
        for (int i = 0; i < 18; ++i) {
            const float p = period(rng), a = angle(rng);
            waves.push_back({std::cos(a) * 6.2831853f / p, std::sin(a) * 6.2831853f / p, phase(rng), amp(rng) / (1.0f + p / 20.0f)});
        }
    }
    float at(float x, float y) const {
        float v = 0.0f;
        for (const auto& w : waves) v += w.amp * std::sin(w.fx * x + w.fy * y + w.phase);
        return 0.45f + 0.12f * v;
    }
};

// RGGB mosaic of the scene shifted by (sx, sy): the sample at pixel (x, y) is the scene at (x + sx, y + sy).
std::vector<std::uint16_t> mosaic(const Scene& scene, float sx, float sy, unsigned noiseSeed) {
    std::mt19937 rng(noiseSeed);
    std::normal_distribution<float> noise(0.0f, 2.0f);
    std::vector<std::uint16_t> raw(std::size_t(kW) * kH);
    for (int y = 0; y < kH; ++y)
        for (int x = 0; x < kW; ++x) {
            const bool red = (y & 1) == 0 && (x & 1) == 0, blue = (y & 1) == 1 && (x & 1) == 1;
            const float gain = red ? 0.8f : (blue ? 0.7f : 1.0f);
            const float code = kBlack + scene.at(float(x) + sx, float(y) + sy) * gain * (kWhite - kBlack) + noise(rng);
            raw[std::size_t(y) * kW + x] = std::uint16_t(std::lround(std::clamp(code, 0.0f, kWhite)));
        }
    return raw;
}

bool align(int threads, const std::vector<std::uint16_t>& ref, const std::vector<std::uint16_t>& mov, std::vector<float>& flow, int& gw, int& gh) {
    const float black[4] = {kBlack, kBlack, kBlack, kBlack};
    rawr::raw_align_cpu::RextureCpuAligner aligner(kW, kH, black, kWhite, threads);
    aligner.setReference(ref.data());
    aligner.setNoise(3.0e-4f, 2.0e-7f);
    aligner.prepare(mov.data());
    aligner.align(flow, gw, gh);
    return gw > 0 && gh > 0 && flow.size() == std::size_t(gw) * gh * 2;
}
}  // namespace

int main() {
    const Scene scene(7);
    const float sx = 2.37f, sy = -1.61f;
    const auto ref = mosaic(scene, 0.0f, 0.0f, 1), mov = mosaic(scene, sx, sy, 2);
    std::vector<float> one, three;
    int gw = 0, gh = 0, gw3 = 0, gh3 = 0;
    if (!align(1, ref, mov, one, gw, gh) || !align(3, ref, mov, three, gw3, gh3)) {
        std::fprintf(stderr, "alignment produced no flow\n");
        return 1;
    }
    if (gw != gw3 || gh != gh3 || one != three) {
        std::fprintf(stderr, "flow depends on the thread count (grid %dx%d vs %dx%d)\n", gw, gh, gw3, gh3);
        return 1;
    }
    // The companion shows the scene at x + s, so the reference pixel o appears in the companion at o - s: flow = -s. Interior cells only.
    std::vector<float> errors;
    for (int y = 2; y < gh - 2; ++y)
        for (int x = 2; x < gw - 2; ++x) {
            const float fx = one[2 * (std::size_t(y) * gw + x)], fy = one[2 * (std::size_t(y) * gw + x) + 1];
            errors.push_back(std::hypot(fx - (-sx), fy - (-sy)));
        }
    std::sort(errors.begin(), errors.end());
    const float median = errors[errors.size() / 2], p90 = errors[errors.size() * 9 / 10];
    std::printf("grid %dx%d, median error %.3f px, p90 %.3f px\n", gw, gh, median, p90);
    if (!(median < 0.1f) || !(p90 < 0.3f)) {
        std::fprintf(stderr, "flow does not recover the shift\n");
        return 1;
    }
    return 0;
}
