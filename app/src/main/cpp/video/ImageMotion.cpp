#include "video/ImageMotion.h"

#include <cmath>
#include <vector>

namespace rawrcam::video {

ImageMotionResult measureImageMotion(const uint8_t* previous, const uint8_t* current, int w, int h) {
    return estimateImageMotion(previous, current, w, h);
}

namespace {
// Rows from the top that hold picture: the bottom rows of the 60 fps tele RAW are padding (all black).
int validRows(const uint8_t* p, int w, int h) {
    for (int y = h - 1; y >= h / 2; --y) {
        uint32_t sum = 0;
        const uint8_t* row = p + size_t(y) * size_t(w);
        for (int x = 0; x < w; ++x) sum += row[x];
        if (sum >= uint32_t(w)) return y + 1;  // mean >= 1
    }
    return h;
}
// 2x2 binning in the linear domain (the thumbnail stores sqrt of the RAW level).
void bin2(const uint8_t* src, int w, int h, std::vector<uint8_t>& out) {
    const int w2 = w / 2, h2 = h / 2;
    out.resize(size_t(w2) * size_t(h2));
    for (int y = 0; y < h2; ++y) {
        const uint8_t* a = src + size_t(2 * y) * size_t(w);
        const uint8_t* b = a + w;
        for (int x = 0; x < w2; ++x) {
            const float s = float(a[2 * x]) * a[2 * x] + float(a[2 * x + 1]) * a[2 * x + 1] + float(b[2 * x]) * b[2 * x] +
                            float(b[2 * x + 1]) * b[2 * x + 1];
            out[size_t(y) * size_t(w2) + size_t(x)] = uint8_t(std::min(255.0f, std::sqrt(0.25f * s) + 0.5f));
        }
    }
}
}  // namespace

ImageMotionResult measureImageMotionRobust(const uint8_t* previous, const uint8_t* current, int w, int h, bool dual) {
    int hv = std::min(validRows(previous, w, h), validRows(current, w, h));
    hv -= hv % 2;
    auto r = estimateImageMotion(previous, current, w, hv);
    if (!dual || (r.valid && r.confidence >= 0.25f)) return r;
    std::vector<uint8_t> a, b;
    bin2(previous, w, hv, a);
    bin2(current, w, hv, b);
    auto r2 = estimateImageMotion(a.data(), b.data(), w / 2, hv / 2, 5.0f);
    if (r2.valid && (!r.valid || r2.confidence > r.confidence)) {
        r2.dx *= 2.0f;
        r2.dy *= 2.0f;
        r2.tracked = r2.tracked;
        return r2;
    }
    return r;
}

}  // namespace rawrcam::video
