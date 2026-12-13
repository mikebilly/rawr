// CPU port of the finest alignment level (candidate selection, radius-1 block match, Lucas-Kanade), prototype.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>
// stride = row pitch in floats (0: tightly packed). Row pitches that are a multiple of 4 KB (a 4096-wide plane is 16 KB per row) make all rows of a tile map to the
// same L1 set and the kernels thrash the cache (20x slower), so the planes built here are padded.
struct Plane { int w = 0, h = 0; std::vector<float> p; int stride = 0; int pitch() const { return stride ? stride : w; } float at(int x, int y) const { return p[size_t(y) * pitch() + x]; } };
inline int paddedPitch(int w) { return ((w + 15) & ~15) + 16; }
struct Cfg { float alpha, beta; float sd3 = 1.110085583e+01f; };
struct V2 { float x, y; };
struct Tiles { int w, h; std::vector<float> a00, a01, a11, mode; };

// bilinear block 16x16 of `mov` at integer origin (x0 + ix, y0 + iy), fraction (fx, fy); clamp=true: clamped coords (cand), false: zero outside (LK)
static inline void fetchWin(const Plane& m, int ox, int oy, int n, float* win, bool clamp) {
    for (int j = 0; j < n; ++j) {
        const int y = oy + j;
        float* row = win + j * n;
        if (clamp) {
            const int yc = std::min(std::max(y, 0), m.h - 1);
            const float* src = &m.p[size_t(yc) * m.pitch()];
            for (int i = 0; i < n; ++i) row[i] = src[std::min(std::max(ox + i, 0), m.w - 1)];
        } else {
            if (y < 0 || y >= m.h) { for (int i = 0; i < n; ++i) row[i] = 0.f; continue; }
            const float* src = &m.p[size_t(y) * m.pitch()];
            for (int i = 0; i < n; ++i) { const int x = ox + i; row[i] = (x < 0 || x >= m.w) ? 0.f : src[x]; }
        }
    }
}
// cost sum |ref - bilinear(mov at q + c)| over the 16x16 tile at (tx*16, ty*16); c arbitrary float shift
static inline float tileCostBil(const Plane& ref, const Plane& mov, int tx, int ty, V2 c, bool clamp, float* sumRef = nullptr) {
    const float fxF = std::floor(c.x), fyF = std::floor(c.y); const int ix = int(fxF), iy = int(fyF); const float fx = c.x - fxF, fy = c.y - fyF;
    float win[17 * 17]; fetchWin(mov, tx * 16 + ix, ty * 16 + iy, 17, win, clamp);
    float acc = 0.f;
    for (int j = 0; j < 16; ++j) {
        const float* r0 = win + j * 17; const float* r1 = r0 + 17; const float* rr = &ref.p[size_t(ty * 16 + j) * ref.w + tx * 16];
        float rowacc = 0.f;
        for (int i = 0; i < 16; ++i) {
            const float a = r0[i], b = r0[i + 1], c2 = r1[i], d = r1[i + 1];
            const float top = a + (b - a) * fx, bot = c2 + (d - c2) * fx; const float s = top + (bot - top) * fy;
            rowacc += std::fabs(rr[i] - s);
        }
        acc += rowacc;
    }
    return acc;
}
void alignL3(const Plane& ref, const Plane& mov, const Plane& coarseX, const Plane& coarseY, const Tiles& tiles, const Cfg& cfg, int threads,
             std::vector<V2>& outPrior, std::vector<V2>& outBm, std::vector<V2>& outLk);
void alignL3neon(const Plane& ref, const Plane& mov, const Plane& coarseX, const Plane& coarseY, const Tiles& tiles, const Cfg& cfg, int threads,
                 std::vector<V2>& outPrior, std::vector<V2>& outBm, std::vector<V2>& outLk);
