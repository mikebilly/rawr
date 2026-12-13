#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

namespace rawrcam::encoding::jpeg {

// Photo aspect ratio (3:2, 16:9, 1:1, XPan...) applied to the JPEG only: the
// rendered RGBA8 (sensor-native, rotation is EXIF) is cropped here, at the
// writer, so every still path (single, Film, Rexture, strip, 200 MP) gets it
// and the DNG stays the full frame.
struct PixelCrop {
    std::uint32_t x = 0, y = 0, width = 0, height = 0;
};

// Largest centred num:den rectangle in width x height, even origin and size.
inline PixelCrop aspectCrop(std::uint32_t width, std::uint32_t height, std::uint32_t num, std::uint32_t den) {
    PixelCrop c{0, 0, width, height};
    if (num == 0 || den == 0 || width < 2 || height < 2) return c;
    const std::uint64_t w = width, h = height;
    if (w * den > h * num) {
        const auto nw = std::uint32_t(h * num / den) & ~1u;
        if (nw >= 2) c = {((width - nw) / 2u) & ~1u, 0, nw, height};
    } else if (w * den < h * num) {
        const auto nh = std::uint32_t(w * den / num) & ~1u;
        if (nh >= 2) c = {0, ((height - nh) / 2u) & ~1u, width, nh};
    }
    return c;
}

// The same window in an image of another size (the Ultra HDR gain map).
inline PixelCrop scaledCrop(const PixelCrop& c, std::uint32_t fromW, std::uint32_t fromH, std::uint32_t toW,
                            std::uint32_t toH) {
    if (fromW == 0 || fromH == 0) return {0, 0, toW, toH};
    const double sx = double(toW) / fromW, sy = double(toH) / fromH;
    PixelCrop out{std::uint32_t(std::lround(c.x * sx)), std::uint32_t(std::lround(c.y * sy)),
                  std::uint32_t(std::lround(c.width * sx)), std::uint32_t(std::lround(c.height * sy))};
    if (out.width == 0) out.width = 1;
    if (out.height == 0) out.height = 1;
    if (out.x + out.width > toW) out.x = toW - out.width;
    if (out.y + out.height > toH) out.y = toH - out.height;
    return out;
}

// Copies the window out of [planes] tightly packed RGBA8 planes laid one after
// the other (the gain map may carry a second, capture-chromaticity plane).
inline std::vector<unsigned char> cropPlanes(const unsigned char* src, std::uint32_t width, std::uint32_t height,
                                             std::uint32_t planes, const PixelCrop& c) {
    const std::size_t srcRow = std::size_t(width) * 4u, dstRow = std::size_t(c.width) * 4u;
    const std::size_t srcPlane = srcRow * height, dstPlane = dstRow * c.height;
    std::vector<unsigned char> out(dstPlane * planes);
    for (std::uint32_t p = 0; p < planes; ++p)
        for (std::uint32_t y = 0; y < c.height; ++y)
            std::memcpy(out.data() + p * dstPlane + std::size_t(y) * dstRow,
                        src + p * srcPlane + std::size_t(c.y + y) * srcRow + std::size_t(c.x) * 4u, dstRow);
    return out;
}


// Rawr 17U fork: digital zoom (camera/DigitalZoom.h). The centred 1/zoom window, even origin and size.
inline PixelCrop zoomCrop(std::uint32_t width, std::uint32_t height, float zoom) {
    if (!(zoom > 1.001f) || width < 4 || height < 4) return {0, 0, width, height};
    const auto w = std::max(2u, std::uint32_t(double(width) / zoom) & ~1u);
    const auto h = std::max(2u, std::uint32_t(double(height) / zoom) & ~1u);
    return {((width - w) / 2u) & ~1u, ((height - h) / 2u) & ~1u, w, h};
}

namespace detail {
inline float catmullRom(float t) {
    t = std::fabs(t);
    if (t < 1.0f) return 1.5f * t * t * t - 2.5f * t * t + 1.0f;
    if (t < 2.0f) return -0.5f * t * t * t + 2.5f * t * t - 4.0f * t + 2.0f;
    return 0.0f;
}
}  // namespace detail

// Rawr 17U fork: scales [planes] packed RGBA8 planes to dstW x dstH with a Catmull-Rom (bicubic) filter, for the
// digital zoom's crop going back to full size. Row by row with four cached source rows per thread, so a 200 MP
// still needs no full-size intermediate.
inline std::vector<unsigned char> resizePlanes(const unsigned char* src, std::uint32_t srcW, std::uint32_t srcH,
                                               std::uint32_t planes, std::uint32_t dstW, std::uint32_t dstH) {
    std::vector<unsigned char> out(std::size_t(dstW) * dstH * 4u * planes);
    if (!src || !srcW || !srcH || !dstW || !dstH) return out;
    struct Tap {
        int i[4];
        float w[4];
    };
    auto taps = [](std::uint32_t from, std::uint32_t to) {
        std::vector<Tap> t(to);
        const double scale = double(from) / to;
        for (std::uint32_t d = 0; d < to; ++d) {
            const double s = (d + 0.5) * scale - 0.5;
            const int base = int(std::floor(s));
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                const int idx = std::clamp(base - 1 + k, 0, int(from) - 1);
                const float wgt = detail::catmullRom(float(s - (base - 1 + k)));
                t[d].i[k] = idx;
                t[d].w[k] = wgt;
                sum += wgt;
            }
            if (sum != 0.0f)
                for (float& w : t[d].w) w /= sum;
        }
        return t;
    };
    const auto tx = taps(srcW, dstW), ty = taps(srcH, dstH);
    const std::size_t srcRow = std::size_t(srcW) * 4u, dstRow = std::size_t(dstW) * 4u;
    auto work = [&](std::uint32_t p, std::uint32_t y0, std::uint32_t y1) {
        const unsigned char* plane = src + p * srcRow * srcH;
        unsigned char* dst = out.data() + p * dstRow * dstH;
        // Horizontally scaled source rows, cached by source row index.
        std::vector<float> cache(4 * dstRow);
        int cached[4] = {-1, -1, -1, -1};
        auto row = [&](int sy) -> const float* {
            const int slot = sy & 3;
            float* r = cache.data() + std::size_t(slot) * dstRow;
            if (cached[slot] != sy) {
                const unsigned char* s = plane + std::size_t(sy) * srcRow;
                for (std::uint32_t x = 0; x < dstW; ++x) {
                    const Tap& t = tx[x];
                    for (int c = 0; c < 4; ++c) {
                        float v = 0.0f;
                        for (int k = 0; k < 4; ++k) v += t.w[k] * s[std::size_t(t.i[k]) * 4u + c];
                        r[std::size_t(x) * 4u + c] = v;
                    }
                }
                cached[slot] = sy;
            }
            return r;
        };
        for (std::uint32_t y = y0; y < y1; ++y) {
            const Tap& t = ty[y];
            const float* r[4];
            for (int k = 0; k < 4; ++k) r[k] = row(t.i[k]);
            unsigned char* d = dst + std::size_t(y) * dstRow;
            for (std::size_t i = 0; i < dstRow; ++i) {
                const float v = t.w[0] * r[0][i] + t.w[1] * r[1][i] + t.w[2] * r[2][i] + t.w[3] * r[3][i];
                d[i] = (unsigned char)std::clamp(int(v + 0.5f), 0, 255);
            }
        }
    };
    const std::uint32_t threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    for (std::uint32_t p = 0; p < planes; ++p) {
        std::vector<std::thread> pool;
        const std::uint32_t chunk = (dstH + threads - 1) / threads;
        for (std::uint32_t t = 0; t < threads; ++t) {
            const std::uint32_t a = t * chunk, b = std::min(dstH, a + chunk);
            if (a < b) pool.emplace_back(work, p, a, b);
        }
        for (auto& th : pool) th.join();
    }
    return out;
}
}  // namespace rawrcam::encoding::jpeg
