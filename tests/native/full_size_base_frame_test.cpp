// The base of a full-size burst: the sharpest of its first frames, never a shaken first frame.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "capture/multiframe/FullSizeBaseFrame.h"

using namespace rawrcam::capture::multiframe;

namespace {
constexpr uint32_t kW = 256, kH = 192;
constexpr float kBlack = 64.0f;

// A textured Bayer scene: squares and thin lines over a gradient, 10-bit codes above black.
std::vector<uint16_t> scene() {
    std::vector<uint16_t> px(size_t(kW) * kH);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            float v = 200.0f + 2.0f * float(x);
            if (((x / 12) + (y / 12)) % 2) v += 300.0f;
            if (x % 37 < 2 || y % 29 < 2) v -= 180.0f;
            px[size_t(y) * kW + x] = static_cast<uint16_t>(kBlack + std::min(900.0f, std::max(20.0f, v)));
        }
    return px;
}

// Horizontal motion blur over `length` pixels of the same colour (step 2 keeps the Bayer phase).
std::vector<uint16_t> shaken(const std::vector<uint16_t>& in, int length) {
    std::vector<uint16_t> out(in.size());
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            float sum = 0.0f;
            int n = 0;
            for (int d = -length; d <= length; d += 2) {
                const int xx = int(x) + d;
                if (xx < 0 || xx >= int(kW)) continue;
                sum += in[size_t(y) * kW + xx];
                ++n;
            }
            out[size_t(y) * kW + x] = static_cast<uint16_t>(sum / float(n) + 0.5f);
        }
    return out;
}

float score(const std::vector<uint16_t>& px) { return bayerSharpness(px.data(), kW, kH, kBlack, 1); }
}  // namespace

int main() {
    const auto sharp = scene();
    const float s0 = score(sharp), s4 = score(shaken(sharp, 4)), s10 = score(shaken(sharp, 10));
    std::printf("sharp=%.4f shaken4=%.4f shaken10=%.4f\n", s0, s4, s10);
    assert(std::isfinite(s0) && s0 > 0.0f);
    assert(s4 < 0.9f * s0 && s10 < s4);  // more shake, lower score

    // Exposure-independent: the same frame twice as bright scores the same.
    auto bright = sharp;
    for (auto& v : bright) v = static_cast<uint16_t>(kBlack + 2 * (v - kBlack));
    assert(std::fabs(score(bright) - s0) < 1e-3f * s0);

    // Black or tiny frames are not scored.
    std::vector<uint16_t> black(size_t(kW) * kH, uint16_t(kBlack));
    assert(std::isnan(score(black)));
    assert(std::isnan(bayerSharpness(sharp.data(), 6, 6, kBlack)));
    assert(std::isnan(bayerSharpness(nullptr, kW, kH, kBlack)));

    const int64_t ms = 1'000'000;
    // A shaken first frame: the sharp second one is the base.
    assert(pickFullSizeBase({s10, s0, s4}, {0, 33 * ms, 67 * ms}) == 1);
    // An even burst keeps the first frame (the earliest on a tie).
    assert(pickFullSizeBase({s0, s0, s0}, {0, 33 * ms, 67 * ms}) == 0);
    // A sharper frame after the window is never the base: the moment stays near the press.
    assert(pickFullSizeBase({s10, s4, s0}, {0, 100 * ms, 900 * ms}) == 1);
    assert(pickFullSizeBase({s4, s0}, {0, 501 * ms}) == 0);
    assert(pickFullSizeBase({s4, s0}, {0, 500 * ms}) == 1);
    // Unscored frames are skipped; nothing scored (reduced bursts) keeps frame 1.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    assert(pickFullSizeBase({nan, s4, s0}, {0, 33 * ms, 67 * ms}) == 2);
    assert(pickFullSizeBase({nan, nan}, {0, 33 * ms}) == 0);
    assert(pickFullSizeBase({}, {}) == 0);
    assert(pickFullSizeBase({s0, s4}, {0}) == 0);  // mismatched sizes
    std::puts("full_size_base_frame_test OK");
    return 0;
}
