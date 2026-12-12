#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace rawrcam::capture::multiframe {
// The base frame of a full-size burst. The burst starts right after the shutter press, so its first frames are
// the ones closest to the moment, but they are also the ones the press shakes: always taking the first frame left
// a shaken base that every other frame is aligned to (doubled edges). The base is the sharpest frame of the first
// kFullSizeBaseWindowNs instead.
inline constexpr int64_t kFullSizeBaseWindowNs = 500'000'000;

// Sharpness of a Bayer RAW16 frame (any colour order): the RMS difference between neighbouring 4x4 cell sums,
// horizontally and vertically, on every `rowStep`-th row of cells, over the mean cell level above black. The
// 16-pixel cells average the noise out and the squares weight edges over flat areas, so motion and focus blur
// lower it even at high ISO (on Q35 at ISO ~230, ~17% between a shaken and a steady frame). Frames of one burst
// share exposure and noise, so their scores compare. NaN when the frame is too small or black.
inline float bayerSharpness(const uint16_t* pixels, uint32_t width, uint32_t height, float black,
                            uint32_t rowStep = 4) {
    constexpr uint32_t k = 4;
    if (!pixels || width < 2 * k || height < 2 * k) return std::numeric_limits<float>::quiet_NaN();
    if (rowStep < 1) rowStep = 1;
    const uint32_t cellsX = width / k;
    std::vector<float> top(cellsX), bottom(cellsX);
    // Sums of the 4x4 cells of cell row `cy` (pixel rows 4cy .. 4cy+3), black removed.
    const auto cellRow = [&](uint32_t cy, std::vector<float>& out) {
        std::fill(out.begin(), out.end(), -float(k * k) * black);
        for (uint32_t r = 0; r < k; ++r) {
            const uint16_t* row = pixels + size_t(cy * k + r) * width;
            for (uint32_t cx = 0; cx < cellsX; ++cx) {
                const uint16_t* p = row + cx * k;
                out[cx] += float(p[0]) + float(p[1]) + float(p[2]) + float(p[3]);
            }
        }
    };
    double squares = 0.0, level = 0.0;
    uint64_t samples = 0;
    for (uint32_t cy = 0; (cy + 2) * k <= height; cy += rowStep) {
        cellRow(cy, top);
        cellRow(cy + 1, bottom);
        for (uint32_t cx = 0; cx + 1 < cellsX; ++cx) {
            const double gx = double(top[cx + 1]) - top[cx], gy = double(bottom[cx]) - top[cx];
            squares += gx * gx + gy * gy;
            level += top[cx];
            ++samples;
        }
    }
    if (!samples || !(level > 0.0)) return std::numeric_limits<float>::quiet_NaN();
    return float(std::sqrt(squares / double(samples)) / (level / double(samples)));
}

// Index of the base frame: the sharpest scored frame taken within `windowNs` of the first frame (the earliest one
// on a tie). Frames without a finite score are skipped; 0 when none is scored.
inline uint32_t pickFullSizeBase(const std::vector<float>& scores, const std::vector<int64_t>& timestampsNs,
                                 int64_t windowNs = kFullSizeBaseWindowNs) {
    if (scores.empty() || scores.size() != timestampsNs.size()) return 0;
    uint32_t best = 0;
    float bestScore = -1.0f;
    for (size_t i = 0; i < scores.size(); ++i) {
        if (timestampsNs[i] - timestampsNs[0] > windowNs) break;
        if (std::isfinite(scores[i]) && scores[i] > bestScore) {
            bestScore = scores[i];
            best = static_cast<uint32_t>(i);
        }
    }
    return best;
}
}  // namespace rawrcam::capture::multiframe
