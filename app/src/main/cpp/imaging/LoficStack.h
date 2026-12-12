#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include "imaging/LoficMergeCore.h"

namespace rawrcam::imaging {
// Rawr 17U fork, LOFIC multi-frame & guided merge: one or more Long/Short pairs of the "1x LOFIC" lens, taken at one
// exposure, stacked into one pair with less noise and merged with cross-channel Long-guided reconstruction
// (imaging/LoficMergeCore.h). Anton Tretiakov's (@designation_zero) suggestion: the Long and the Short stacked with
// the same alignment. Each frame is aligned to the reference (the steadiest one) on log-compressed merged luma (so
// both shadows and Long-clipped highlights align) — one shift for the whole frame, then one per field tile, then one
// per 64-px tile, in whole Bayer cells so every pixel keeps its colour — and averaged with it where the two agree
// within the sensor noise; where they do not, the reference stands alone.
//
// Self-contained (no part of the app's multi-frame merge). Values are black-subtracted: Long -1024..15359, Short
// -64..959. Rawr 17U fork: the black is per Bayer channel (B, G1, G2, R) and values under it stay negative, as in
// LoficMerge / LoficBlack.kt (debug.rawr.lofic_black_long / _short override the defaults).
class LoficStack {
   public:
    static constexpr int kLongBlack = 1024, kShortBlack = 64, kLongClip = 15359, kShortClip = 959;
    static constexpr int kTileCells = 32;    // tile side, in Bayer cells (64 pixels)
    static constexpr int kTileSearch = 3;    // cells searched around the frame's shift, each way
    static constexpr int kCoarse = 16;       // coarse level: cells per sample
    static constexpr int kCoarseSearch = 8;  // coarse samples searched each way (128 cells, 256 pixels)
    static constexpr int kFieldFactor = 4;   // the shift field is found on a picture this many times smaller
    static constexpr int kFieldTile = 32;    // field tile side, in those samples (128 cells, 256 pixels)
    static constexpr int kFieldSearch = 6;   // samples searched around the frame's shift (24 cells, 48 pixels)

    LoficStack(uint32_t width, uint32_t rows) : width_(width & ~3u), rows_(rows & ~1u) {
        readBlack("debug.rawr.lofic_black_long", kLongBlack, longBlack_);
        readBlack("debug.rawr.lofic_black_short", kShortBlack, shortBlack_);
    }

    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t rows() const noexcept { return rows_; }
    [[nodiscard]] size_t frames() const noexcept { return frames_.size(); }

    // One pair: packed MIPI RAW14 (7 bytes per 4 pixels) and RAW10 (5 bytes per 4 pixels), rows back to back.
    void add(const uint8_t* longPacked, size_t longBytes, const uint8_t* shortPacked, size_t shortBytes) {
        if (longBytes < size_t(rows_) * (width_ / 4u) * 7u || shortBytes < size_t(rows_) * (width_ / 4u) * 5u) return;
        Frame f;
        f.l.reset(new int16_t[size_t(width_) * rows_]);
        f.s.reset(new int16_t[size_t(width_) * rows_]);
        const size_t longRow = size_t(width_ / 4u) * 7u, shortRow = size_t(width_ / 4u) * 5u;
        parallelRows(rows_, [&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const uint8_t* lp = longPacked + size_t(y) * longRow;
                const uint8_t* sp = shortPacked + size_t(y) * shortRow;
                int16_t* lo = f.l.get() + size_t(y) * width_;
                int16_t* so = f.s.get() + size_t(y) * width_;
                const int* lb = longBlack_.data() + ((y & 1u) << 1);
                const int* sb = shortBlack_.data() + ((y & 1u) << 1);
                for (uint32_t x = 0; x < width_; x += 4, lp += 7, sp += 5) {
                    const uint32_t lsb = uint32_t(lp[4]) | (uint32_t(lp[5]) << 8) | (uint32_t(lp[6]) << 16);
                    for (uint32_t i = 0; i < 4; ++i) {
                        const int lv = int((uint32_t(lp[i]) << 6) | ((lsb >> (6u * i)) & 63u)) - lb[i & 1u];
                        const int sv = int((uint32_t(sp[i]) << 2) | ((uint32_t(sp[4]) >> (2u * i)) & 3u)) - sb[i & 1u];
                        lo[x + i] = int16_t(std::clamp(lv, -kLongBlack, kLongClip));
                        so[x + i] = int16_t(std::clamp(sv, -kShortBlack, kShortClip));
                    }
                }
            }
        });
        frames_.push_back(std::move(f));
    }

    // Stacks every frame onto frame `reference`. gain = min(ISO / 50, 15.94) (the Long's analog gain), for the noise
    // the frames are compared against. When only 1 frame was added, skips alignment/merging and prepares the buffers
    // directly for `prepareMerge`. Returns a line for the log.
    std::string merge(size_t reference, float gain, float kHint = 0.0f) {
        if (frames_.empty()) return "frames=0";
        reference = std::min(reference, frames_.size() - 1);
        gain_ = std::clamp(gain, 1.0f, 15.94f);
        const float alignK = kHint > 1.0f ? kHint : (207.0f * gain_);
        const size_t n = size_t(width_) * rows_;
        const uint32_t cw = width_ / 2u, ch = rows_ / 2u;
        const size_t nc = size_t(cw) * ch;
        sumL_.resize(n);
        sumS_.resize(n);
        clippedL_.resize(n);
        cellWeight_.assign(nc, 1.0f);
        merged_.clear();
        prepared_ = false;

        const Frame& ref = frames_[reference];
        parallelRows(rows_, [&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const size_t o = size_t(y) * width_;
                for (uint32_t x = 0; x < width_; ++x) {
                    const int16_t lv = ref.l[o + x];
                    sumL_[o + x] = float(lv);
                    sumS_[o + x] = float(ref.s[o + x]);
                    clippedL_[o + x] = (lv >= kLongClip) ? 1u : 0u;
                }
            }
        });

        std::string report = "frames=" + std::to_string(frames_.size()) + " reference=" + std::to_string(reference);
        double weightTotal = double(nc);
        if (frames_.size() > 1u) {
            std::vector<float> refAlign(nc), align(nc);
            alignLuma(ref, alignK, refAlign);
            const std::vector<float> refSmall = shrink(refAlign, int(cw), int(ch), kFieldFactor);
            for (size_t fi = 0; fi < frames_.size(); ++fi) {
                if (fi == reference) continue;
                const Frame& f = frames_[fi];
                alignLuma(f, alignK, align);
                int gx = 0, gy = 0;
                globalShift(refAlign, align, cw, ch, gx, gy);
                const Field field = shiftField(refSmall, align, cw, ch, gx, gy);
                const double addedCells = mergeFrame(ref, f, refAlign, align, cw, ch, field, gain_);
                weightTotal += addedCells;
                report += " [" + std::to_string(fi) + ": shift " + std::to_string(gx * 2) + "," +
                          std::to_string(gy * 2) + " px, used " +
                          std::to_string(int(std::lround(100.0 * addedCells / double(nc)))) + "%]";
            }
            // Normalise accumulators to per-pixel means in-place.
            parallelRows(rows_, [&](uint32_t y0, uint32_t y1) {
                for (uint32_t y = y0; y < y1; ++y) {
                    const size_t o = size_t(y) * width_;
                    const float* wRow = cellWeight_.data() + size_t(y >> 1u) * cw;
                    for (uint32_t x = 0; x < width_; ++x) {
                        const float inv = 1.0f / wRow[x >> 1u];
                        sumL_[o + x] *= inv;
                        sumS_[o + x] *= inv;
                    }
                }
            });
        }
        meanWeight_ = float(weightTotal / double(nc));
        frames_.clear();
        frames_.shrink_to_fit();
        merged_ready_ = true;
        report += " meanFrames=" + std::to_string(std::lround(meanWeight_ * 100.0f) / 100.0);
        return report;
    }

    // Runs the full 2D guided Long+Short merge in parallel and releases the intermediate accumulators.
    // Returns a short summary string for the log.
    std::string prepareMerge(float k, int iso, const std::array<float, 3>& neutral, float rampLo, float rampHi,
                             bool guided = true) {
        if (!merged_ready_) return "not_merged";
        lofic_merge::Params p;
        p.k = k;
        p.gain = std::clamp(float(std::max(iso, 50)) / 50.0f, 1.0f, 15.94f);
        p.neutral = neutral;
        p.rampLo = rampLo;
        p.rampHi = rampHi;
        p.guided = guided;

        const size_t n = size_t(width_) * rows_;
        merged_.resize(n);
        lastStats_ = lofic_merge::mergeImage(sumL_.data(), sumS_.data(), cellWeight_.data(), clippedL_.data(), width_,
                                             rows_, p, merged_.data());
        // Release intermediate buffers (~125 MB) before DNG I/O begins.
        sumL_.clear();
        sumL_.shrink_to_fit();
        sumS_.clear();
        sumS_.shrink_to_fit();
        cellWeight_.clear();
        cellWeight_.shrink_to_fit();
        clippedL_.clear();
        clippedL_.shrink_to_fit();
        prepared_ = true;

        return "ramp=" + std::to_string(int(std::lround(lastStats_.rampLo))) + "-" +
               std::to_string(int(std::lround(lastStats_.rampHi))) + " guided=" + (guided ? "1" : "0") +
               " activeTiles=" + std::to_string(lastStats_.activeTiles) + "/" +
               std::to_string(lastStats_.totalTiles) + " guidedPx=" + std::to_string(lastStats_.guidedPixels) +
               " shortPx=" + std::to_string(lastStats_.fallbackShortPixels);
    }

    [[nodiscard]] bool merged() const noexcept { return merged_ready_; }
    [[nodiscard]] bool prepared() const noexcept { return prepared_; }
    [[nodiscard]] const lofic_merge::Stats& lastStats() const noexcept { return lastStats_; }
    // Frames averaged per pixel, over the picture: what the noise variance is divided by.
    [[nodiscard]] float meanWeight() const noexcept { return meanWeight_; }

    // One row of the merged pair (1.0 = k x 959). Reads directly from the prepared buffer when `prepareMerge` ran,
    // otherwise falls back to direct per-row perceptual blending.
    void mergedRow(uint32_t y, float k, float rampLo, float rampHi, float* out) const {
        if (!merged_ready_ || y >= rows_ || !out) return;
        const size_t o = size_t(y) * width_;
        if (prepared_) {
            std::memcpy(out, merged_.data() + o, size_t(width_) * sizeof(float));
            return;
        }
        const float scale = 1.0f / (k * float(kShortClip));
        const float span = std::max(1.0f, rampHi - rampLo);
        const float k2 = k * k;
        const uint32_t cw = width_ / 2u;
        const float* wRow = cellWeight_.data() + size_t(y >> 1u) * cw;
        for (uint32_t x = 0; x < width_; ++x) {
            const float lv = sumL_[o + x], sv = sumS_[o + x];
            const float invW = 1.0f / std::max(1.0f, wRow[x >> 1u]);
            const float t = (lv - rampLo) / span;
            const float varL = lofic_merge::longVar1(lv, gain_) * invW;
            const float varKS = k2 * lofic_merge::shortVar1(sv) * invW;
            const float ratio = std::sqrt(std::max(1.0f, varKS / std::max(1.0f, varL)));
            const float w = lofic_merge::perceptualWeight(t, ratio);
            out[x] = ((1.0f - w) * lv + w * k * sv) * scale;
        }
    }

   private:
    // Rawr 17U fork: per-channel blacks (B, G1, G2, R), from a "b,g1,g2,r" debug property or the default.
    static void readBlack(const char* key, int fallback, std::array<int, 4>& out) {
        out.fill(fallback);
#ifdef __ANDROID__
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get(key, value) <= 0) return;
        std::array<int, 4> parsed{};
        const char* p = value;
        for (int i = 0; i < 4; ++i) {
            char* end = nullptr;
            const long v = std::strtol(p, &end, 10);
            if (end == p || v < fallback - 200 || v > fallback + 200) return;
            parsed[size_t(i)] = int(v);
            p = (*end == ',') ? end + 1 : end;
        }
        out = parsed;
#else
        (void)key;
#endif
    }
    std::array<int, 4> longBlack_{}, shortBlack_{};

    struct Frame {
        std::unique_ptr<int16_t[]> l, s;
    };

    template <typename Fn>
    static void parallelRows(uint32_t rows, Fn&& fn) {
        const uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        const uint32_t step = ((rows / threads) + 2u) & ~1u;
        if (threads <= 1u || step >= rows) {
            fn(0u, rows);
            return;
        }
        std::vector<std::thread> pool;
        for (uint32_t y0 = 0; y0 < rows; y0 += step)
            pool.emplace_back([&fn, y0, y1 = std::min(rows, y0 + step)] { fn(y0, y1); });
        for (auto& t : pool) t.join();
    }

    // Log-compressed merged luma over each 2x2 Bayer cell: keeps both shadow detail and Long-clipped highlight
    // texture (from the Short stream) visible to coarse/field/tile alignment.
    void alignLuma(const Frame& f, float alignK, std::vector<float>& out) const {
        const uint32_t cw = width_ / 2u, ch = rows_ / 2u;
        parallelRows(ch, [&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const size_t o0 = size_t(2u * y) * width_;
                const size_t o1 = o0 + width_;
                const int16_t* la = f.l.get() + o0;
                const int16_t* lb = f.l.get() + o1;
                const int16_t* sa = f.s.get() + o0;
                const int16_t* sb = f.s.get() + o1;
                float* o = out.data() + size_t(y) * cw;
                auto pix = [&](int16_t lv, int16_t sv) noexcept -> float {
                    if (lv < 14000) return float(lv);
                    return std::max(float(lv), alignK * float(sv));
                };
                for (uint32_t x = 0; x < cw; ++x) {
                    const uint32_t x2 = 2u * x;
                    const float sum = pix(la[x2], sa[x2]) + pix(la[x2 + 1u], sa[x2 + 1u]) +
                                      pix(lb[x2], sb[x2]) + pix(lb[x2 + 1u], sb[x2 + 1u]);
                    o[x] = std::log2(1.0f + std::max(sum, 0.0f) * 0.004f);
                }
            }
        });
    }

    // Mean absolute difference of b shifted by (dx, dy) against a, over a window; samples outside b are skipped.
    static double windowDifference(const float* a, const float* b, int w, int h, int x0, int y0, int x1, int y1, int dx,
                                   int dy, int step = 1) {
        double sum = 0.0;
        long count = 0;
        for (int y = y0; y < y1; y += step) {
            const int by = y + dy;
            if (by < 0 || by >= h) continue;
            const int xa = std::max(x0, -dx), xb = std::min(x1, w - dx);
            const float* ra = a + size_t(y) * w;
            const float* rb = b + size_t(by) * w;
            for (int x = xa; x < xb; x += step) {
                sum += std::fabs(ra[x] - rb[x + dx]);
                ++count;
            }
        }
        return count > 0 ? sum / double(count) : 1e30;
    }

    // A picture `factor` times smaller, each sample the mean of its block.
    static std::vector<float> shrink(const std::vector<float>& src, int w, int h, int factor) {
        const int sw = w / factor, sh = h / factor;
        std::vector<float> dst(size_t(sw) * sh);
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x) {
                double sum = 0.0;
                for (int j = 0; j < factor; ++j) {
                    const float* row = src.data() + size_t(y * factor + j) * w + size_t(x) * factor;
                    for (int i = 0; i < factor; ++i) sum += row[i];
                }
                dst[size_t(y) * sw + x] = float(sum / double(factor * factor));
            }
        return dst;
    }

    // The frame's shift against the reference, in cells, coarse to fine on averaged pictures (16x and 4x smaller,
    // then the cells themselves): each level looks around the one before, so a fine repeating pattern (a blind, a
    // fence) cannot pull the search onto its next period.
    static void globalShift(const std::vector<float>& ref, const std::vector<float>& frame, uint32_t cw, uint32_t ch,
                            int& outX, int& outY) {
        int fx = 0, fy = 0;
        for (const int factor : {kCoarse, 4, 1}) {
            const int reach = factor == kCoarse ? kCoarseSearch : 3;
            const int w = int(cw) / factor, h = int(ch) / factor;
            if (w < 8 || h < 8) continue;
            std::vector<float> smallA, smallB;
            if (factor > 1) {
                smallA = shrink(ref, int(cw), int(ch), factor);
                smallB = shrink(frame, int(cw), int(ch), factor);
            }
            const float* a = factor > 1 ? smallA.data() : ref.data();
            const float* b = factor > 1 ? smallB.data() : frame.data();
            const int margin = std::min((kCoarseSearch * kCoarse) / factor + 4, std::min(w, h) / 4);
            const int maxReach = std::min(reach, std::max(1, margin - 1));
            const int step = factor == 1 ? 3 : 1;  // the full picture every third sample: plenty for one shift
            const int baseX = fx / factor, baseY = fy / factor;
            int bx = baseX, by = baseY;
            double best = 1e30;
            for (int dy = -maxReach; dy <= maxReach; ++dy)
                for (int dx = -maxReach; dx <= maxReach; ++dx) {
                    const double d = windowDifference(a, b, w, h, margin, margin, w - margin, h - margin, baseX + dx,
                                                      baseY + dy, step) *
                                     (1.0 + 0.002 * (std::abs(dx) + std::abs(dy)));
                    if (d < best) {
                        best = d;
                        bx = baseX + dx;
                        by = baseY + dy;
                    }
                }
            fx = bx * factor;
            fy = by * factor;
        }
        outX = fx;
        outY = fy;
    }

    // The frame's shift over the picture, in cells: one per field tile, read between tile centres.
    struct Field {
        int tilesX = 0, tilesY = 0;
        std::vector<float> x, y;
        void at(float cx, float cy, int& outX, int& outY) const {
            const float span = float(kFieldTile * kFieldFactor);
            const float fx = std::clamp(cx / span - 0.5f, 0.0f, float(tilesX - 1));
            const float fy = std::clamp(cy / span - 0.5f, 0.0f, float(tilesY - 1));
            const int x0 = std::min(int(fx), tilesX - 1), y0 = std::min(int(fy), tilesY - 1);
            const int x1 = std::min(x0 + 1, tilesX - 1), y1 = std::min(y0 + 1, tilesY - 1);
            const float ax = fx - float(x0), ay = fy - float(y0);
            const auto mix = [&](const std::vector<float>& v) {
                const float top = v[size_t(y0) * tilesX + x0] * (1.0f - ax) + v[size_t(y0) * tilesX + x1] * ax;
                const float bottom = v[size_t(y1) * tilesX + x0] * (1.0f - ax) + v[size_t(y1) * tilesX + x1] * ax;
                return top * (1.0f - ay) + bottom * ay;
            };
            outX = int(std::lround(mix(x)));
            outY = int(std::lround(mix(y)));
        }
    };

    static Field shiftField(const std::vector<float>& refSmall, const std::vector<float>& align, uint32_t cw,
                            uint32_t ch, int gx, int gy) {
        const int w = int(cw) / kFieldFactor, h = int(ch) / kFieldFactor;
        Field field;
        if (w < kFieldTile || h < kFieldTile) {
            field.tilesX = 1;
            field.tilesY = 1;
            field.x = {float(gx)};
            field.y = {float(gy)};
            return field;
        }
        const std::vector<float> small = shrink(align, int(cw), int(ch), kFieldFactor);
        field.tilesX = std::max(1, w / kFieldTile);
        field.tilesY = std::max(1, h / kFieldTile);
        const size_t count = size_t(field.tilesX) * field.tilesY;
        std::vector<float> rawX(count), rawY(count);
        const int baseX = int(std::lround(float(gx) / kFieldFactor)), baseY = int(std::lround(float(gy) / kFieldFactor));
        parallelTiles(field.tilesY, [&](int ty0, int ty1) {
            for (int ty = ty0; ty < ty1; ++ty)
                for (int tx = 0; tx < field.tilesX; ++tx) {
                    const int x0 = tx * kFieldTile, y0 = ty * kFieldTile;
                    int bx = baseX, by = baseY;
                    double best = 1e30;
                    for (int dy = -kFieldSearch; dy <= kFieldSearch; ++dy)
                        for (int dx = -kFieldSearch; dx <= kFieldSearch; ++dx) {
                            const double d = windowDifference(refSmall.data(), small.data(), w, h, x0, y0,
                                                              x0 + kFieldTile, y0 + kFieldTile, baseX + dx, baseY + dy) *
                                             (1.0 + 0.01 * (std::abs(dx) + std::abs(dy)));
                            if (d < best) {
                                best = d;
                                bx = baseX + dx;
                                by = baseY + dy;
                            }
                        }
                    rawX[size_t(ty) * field.tilesX + tx] = float(bx * kFieldFactor);
                    rawY[size_t(ty) * field.tilesX + tx] = float(by * kFieldFactor);
                }
        });
        field.x.resize(count);
        field.y.resize(count);
        for (int ty = 0; ty < field.tilesY; ++ty)
            for (int tx = 0; tx < field.tilesX; ++tx) {
                float nx[9], ny[9];
                int n = 0;
                for (int j = std::max(0, ty - 1); j <= std::min(field.tilesY - 1, ty + 1); ++j)
                    for (int i = std::max(0, tx - 1); i <= std::min(field.tilesX - 1, tx + 1); ++i) {
                        nx[n] = rawX[size_t(j) * field.tilesX + i];
                        ny[n] = rawY[size_t(j) * field.tilesX + i];
                        ++n;
                    }
                std::nth_element(nx, nx + n / 2, nx + n);
                std::nth_element(ny, ny + n / 2, ny + n);
                field.x[size_t(ty) * field.tilesX + tx] = nx[n / 2];
                field.y[size_t(ty) * field.tilesX + tx] = ny[n / 2];
            }
        return field;
    }

    // Adds one frame to the accumulators; returns the weight it added, summed over Bayer cells.
    double mergeFrame(const Frame& ref, const Frame& f, const std::vector<float>& refAlign,
                      const std::vector<float>& align, uint32_t cw, uint32_t ch, const Field& field, float gain) {
        const int tilesX = int((cw + kTileCells - 1) / kTileCells), tilesY = int((ch + kTileCells - 1) / kTileCells);
        // Long noise, in DN^2: 0.43 x gain per DN of signal, plus read noise (0.45 + 0.45 x gain)^2.
        // Short noise: 1 DN is ~480 electrons, read + RAW10 quantization variance 0.52 + 1/12 = 0.6033.
        const float shot = 0.43f * gain, readSd = 0.45f + 0.45f * gain, readVar1 = readSd * readSd;
        std::vector<double> added(size_t(tilesY), 0.0);
        parallelTiles(tilesY, [&](int ty0, int ty1) {
            std::vector<float> ratio(size_t(kTileCells) * kTileCells);
            for (int ty = ty0; ty < ty1; ++ty)
                for (int tx = 0; tx < tilesX; ++tx) {
                    const int x0 = tx * kTileCells, y0 = ty * kTileCells;
                    const int x1 = std::min(int(cw), x0 + kTileCells), y1 = std::min(int(ch), y0 + kTileCells);
                    int gx = 0, gy = 0;
                    field.at(0.5f * float(x0 + x1), 0.5f * float(y0 + y1), gx, gy);
                    int sx = gx, sy = gy;
                    double best = 1e30;
                    for (int dy = -kTileSearch; dy <= kTileSearch; ++dy)
                        for (int dx = -kTileSearch; dx <= kTileSearch; ++dx) {
                            const double d = windowDifference(refAlign.data(), align.data(), int(cw), int(ch), x0, y0,
                                                              x1, y1, gx + dx, gy + dy) *
                                             (1.0 + 0.01 * (std::abs(dx) + std::abs(dy)));
                            if (d < best) {
                                best = d;
                                sx = gx + dx;
                                sy = gy + dy;
                            }
                        }
                    // Compare each 2x2 cell against the exact noise between two frames, testing unclipped Long
                    // channels and (when any channel nears clip) Short channels separately so single-channel Green
                    // clipping does not mask motion or trigger false rejections.
                    const int tw = x1 - x0, th = y1 - y0;
                    for (int y = y0; y < y1; ++y)
                        for (int x = x0; x < x1; ++x) {
                            const int fx = x + sx, fy = y + sy;
                            float r = 1e9f;
                            if (fx >= 0 && fy >= 0 && fx < int(cw) && fy < int(ch)) {
                                const size_t o0 = size_t(2 * y) * width_ + size_t(2 * x);
                                const size_t o1 = o0 + width_;
                                const size_t p0 = size_t(2 * fy) * width_ + size_t(2 * fx);
                                const size_t p1 = p0 + width_;
                                const int16_t rl[4] = {ref.l[o0], ref.l[o0 + 1], ref.l[o1], ref.l[o1 + 1]};
                                const int16_t fl[4] = {f.l[p0], f.l[p0 + 1], f.l[p1], f.l[p1 + 1]};
                                const int16_t rs[4] = {ref.s[o0], ref.s[o0 + 1], ref.s[o1], ref.s[o1 + 1]};
                                const int16_t fs[4] = {f.s[p0], f.s[p0 + 1], f.s[p1], f.s[p1 + 1]};

                                float sumLA = 0.0f, sumLB = 0.0f;
                                float sumSA = 0.0f, sumSB = 0.0f;
                                int nLong = 0, nShort = 0;
                                for (int c = 0; c < 4; ++c) {
                                    if (rl[c] < 14500 && fl[c] < 14500) {
                                        sumLA += float(rl[c]);
                                        sumLB += float(fl[c]);
                                        ++nLong;
                                    } else {
                                        sumSA += float(rs[c]);
                                        sumSB += float(fs[c]);
                                        ++nShort;
                                    }
                                }
                                float rSum = 0.0f;
                                int rParts = 0;
                                if (nLong > 0) {
                                    const float d = sumLB - sumLA;
                                    const float var2 =
                                        2.0f * (shot * std::max(sumLA, 0.0f) + float(nLong) * readVar1);
                                    rSum += d * d / var2;
                                    ++rParts;
                                }
                                if (nShort > 0) {
                                    const float d = sumSB - sumSA;
                                    const float var2 = 2.0f * (std::max(sumSA, 0.0f) / lofic_merge::kShortElecPerDn +
                                                               float(nShort) * lofic_merge::kShortReadQuantVar);
                                    rSum += d * d / var2;
                                    ++rParts;
                                }
                                r = rParts > 0 ? (rSum / float(rParts)) : 0.0f;
                            }
                            ratio[size_t(y - y0) * kTileCells + (x - x0)] = r;
                        }
                    for (int y = 0; y < th; ++y)
                        for (int x = 0; x < tw; ++x) {
                            // The mean over 3x3 cells: noise alone gives about 1, a real difference much more.
                            float sum = 0.0f;
                            int count = 0;
                            for (int j = std::max(0, y - 1); j <= std::min(th - 1, y + 1); ++j)
                                for (int i = std::max(0, x - 1); i <= std::min(tw - 1, x + 1); ++i) {
                                    sum += ratio[size_t(j) * kTileCells + i];
                                    ++count;
                                }
                            const float mean = sum / float(count);
                            const float w = std::clamp((4.0f - mean) / 2.0f, 0.0f, 1.0f);  // 1 up to 2, 0 from 4
                            if (w <= 0.0f) continue;
                            const int cx = x0 + x, cy = y0 + y, fx = cx + sx, fy = cy + sy;
                            cellWeight_[size_t(cy) * cw + size_t(cx)] += w;
                            for (int j = 0; j < 2; ++j) {
                                const size_t o = size_t(2 * cy + j) * width_ + size_t(2 * cx);
                                const size_t p = size_t(2 * fy + j) * width_ + size_t(2 * fx);
                                for (int i = 0; i < 2; ++i) {
                                    const int16_t lv = f.l[p + i];
                                    sumL_[o + i] += w * float(lv);
                                    sumS_[o + i] += w * float(f.s[p + i]);
                                    if (lv >= kLongClip && w >= 0.5f && clippedL_[o + i] < 255u) ++clippedL_[o + i];
                                }
                            }
                            added[size_t(ty)] += double(w);
                        }
                }
        });
        double total = 0.0;
        for (double a : added) total += a;
        return total;
    }

    template <typename Fn>
    static void parallelTiles(int tilesY, Fn&& fn) {
        const int threads = int(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
        const int step = std::max(1, (tilesY + threads - 1) / threads);
        if (threads <= 1 || step >= tilesY) {
            fn(0, tilesY);
            return;
        }
        std::vector<std::thread> pool;
        for (int y0 = 0; y0 < tilesY; y0 += step)
            pool.emplace_back([&fn, y0, y1 = std::min(tilesY, y0 + step)] { fn(y0, y1); });
        for (auto& t : pool) t.join();
    }

    uint32_t width_, rows_;
    std::vector<Frame> frames_;
    std::vector<float> sumL_, sumS_, cellWeight_, merged_;
    std::vector<uint8_t> clippedL_;
    lofic_merge::Stats lastStats_{};
    float gain_ = 1.0f;
    float meanWeight_ = 1.0f;
    bool merged_ready_ = false;
    bool prepared_ = false;
};
}  // namespace rawrcam::imaging
