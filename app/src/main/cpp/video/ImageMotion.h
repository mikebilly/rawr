#pragma once

// Rawr 17U fork: frame-to-frame image motion from small luma thumbnails (OIS + image stabilisation, step 1).
//
// With OIS on, the lens moves the picture in ways the gyro does not see (its own re-centring and 12-30 Hz flicker);
// only the image shows them. This measures the global motion between two consecutive thumbnails (~1/8 of the RAW
// frame per side): corners on a grid (Shi-Tomasi), pyramidal Lucas-Kanade, then a RANSAC fit of a rigid motion
// (translation + small rotation) that ignores points moving on their own (people, cars). Self-contained, no
// OpenCV; offline-tested against OpenCV's LK on the Dec 13 tele clips (tmp/cal2).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rawrcam::video {

struct ImageMotionResult {
    bool valid = false;
    float dx = 0.0f, dy = 0.0f;  // motion of the picture's centre from the previous frame to this one (thumbnail px)
    float rotation = 0.0f;       // radians, counter-clockwise in image coordinates
    float confidence = 0.0f;     // share of tracked points that agree with the fit (0..1)
    int tracked = 0;             // points tracked
};

namespace image_motion_detail {

struct Plane {
    int w = 0, h = 0;
    std::vector<float> px;
    [[nodiscard]] float at(int x, int y) const noexcept {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return px[size_t(y) * size_t(w) + size_t(x)];
    }
    [[nodiscard]] float sample(float x, float y) const noexcept {
        const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
        const float fx = x - float(x0), fy = y - float(y0);
        const float a = at(x0, y0), b = at(x0 + 1, y0), c = at(x0, y0 + 1), d = at(x0 + 1, y0 + 1);
        return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
    }
};

inline Plane fromBytes(const uint8_t* data, int w, int h) {
    Plane p;
    p.w = w;
    p.h = h;
    p.px.resize(size_t(w) * size_t(h));
    for (size_t i = 0; i < p.px.size(); ++i) p.px[i] = float(data[i]);
    return p;
}

inline Plane half(const Plane& s) {
    Plane p;
    p.w = std::max(1, s.w / 2);
    p.h = std::max(1, s.h / 2);
    p.px.resize(size_t(p.w) * size_t(p.h));
    for (int y = 0; y < p.h; ++y)
        for (int x = 0; x < p.w; ++x)
            p.px[size_t(y) * size_t(p.w) + size_t(x)] =
                0.25f * (s.at(2 * x, 2 * y) + s.at(2 * x + 1, 2 * y) + s.at(2 * x, 2 * y + 1) + s.at(2 * x + 1, 2 * y + 1));
    return p;
}

// Best Shi-Tomasi corner per grid cell (minimum eigenvalue of the 2x2 structure tensor over a 5x5 window).
inline std::vector<std::array<float, 2>> corners(const Plane& p, int cellsX, int cellsY, float minScore) {
    std::vector<std::array<float, 2>> out;
    const int border = 12;
    const float cw = float(p.w - 2 * border) / float(cellsX), ch = float(p.h - 2 * border) / float(cellsY);
    for (int cy = 0; cy < cellsY; ++cy) {
        for (int cx = 0; cx < cellsX; ++cx) {
            const int x0 = border + int(float(cx) * cw), x1 = border + int(float(cx + 1) * cw);
            const int y0 = border + int(float(cy) * ch), y1 = border + int(float(cy + 1) * ch);
            float best = minScore;
            int bx = -1, by = -1;
            for (int y = y0; y < y1; y += 2) {
                for (int x = x0; x < x1; x += 2) {
                    float sxx = 0, syy = 0, sxy = 0;
                    for (int v = -2; v <= 2; ++v) {
                        for (int u = -2; u <= 2; ++u) {
                            const float gx = 0.5f * (p.at(x + u + 1, y + v) - p.at(x + u - 1, y + v));
                            const float gy = 0.5f * (p.at(x + u, y + v + 1) - p.at(x + u, y + v - 1));
                            sxx += gx * gx;
                            syy += gy * gy;
                            sxy += gx * gy;
                        }
                    }
                    const float tr = 0.5f * (sxx + syy);
                    const float det = std::sqrt(std::max(0.0f, 0.25f * (sxx - syy) * (sxx - syy) + sxy * sxy));
                    const float lmin = tr - det;
                    if (lmin > best) {
                        best = lmin;
                        bx = x;
                        by = y;
                    }
                }
            }
            if (bx >= 0) out.push_back({float(bx), float(by)});
        }
    }
    return out;
}

// One Lucas-Kanade solve at one pyramid level: refines `guess` (displacement) for the point at (x, y).
inline bool lkLevel(const Plane& a, const Plane& b, float x, float y, float& gx, float& gy) {
    constexpr int R = 7;  // 15x15 window
    float ixx = 0, iyy = 0, ixy = 0;
    float ix[2 * R + 1][2 * R + 1], iy[2 * R + 1][2 * R + 1], ia[2 * R + 1][2 * R + 1];
    for (int v = -R; v <= R; ++v) {
        for (int u = -R; u <= R; ++u) {
            const float px = x + float(u), py = y + float(v);
            const float dx = 0.5f * (a.sample(px + 1, py) - a.sample(px - 1, py));
            const float dy = 0.5f * (a.sample(px, py + 1) - a.sample(px, py - 1));
            ix[v + R][u + R] = dx;
            iy[v + R][u + R] = dy;
            ia[v + R][u + R] = a.sample(px, py);
            ixx += dx * dx;
            iyy += dy * dy;
            ixy += dx * dy;
        }
    }
    const float det = ixx * iyy - ixy * ixy;
    if (det < 1e-3f) return false;
    for (int it = 0; it < 12; ++it) {
        float bx = 0, by = 0;
        for (int v = -R; v <= R; ++v) {
            for (int u = -R; u <= R; ++u) {
                const float diff = ia[v + R][u + R] - b.sample(x + float(u) + gx, y + float(v) + gy);
                bx += diff * ix[v + R][u + R];
                by += diff * iy[v + R][u + R];
            }
        }
        const float ux = (iyy * bx - ixy * by) / det;
        const float uy = (ixx * by - ixy * bx) / det;
        gx += ux;
        gy += uy;
        if (ux * ux + uy * uy < 1e-4f) break;
    }
    return std::isfinite(gx) && std::isfinite(gy);
}

}  // namespace image_motion_detail

// Global motion between two thumbnails (8-bit luma, w x h, rows packed).
inline ImageMotionResult estimateImageMotion(const uint8_t* previous, const uint8_t* current, int w, int h,
                                             float minCornerScore = 20.0f) {
    using namespace image_motion_detail;
    ImageMotionResult r;
    if (!previous || !current || w < 64 || h < 48) return r;
    constexpr int kLevels = 3;
    std::array<Plane, kLevels> pa, pb;
    pa[0] = fromBytes(previous, w, h);
    pb[0] = fromBytes(current, w, h);
    for (int l = 1; l < kLevels; ++l) {
        pa[l] = half(pa[l - 1]);
        pb[l] = half(pb[l - 1]);
    }
    const auto pts = corners(pa[0], 16, 12, minCornerScore);
    if (pts.size() < 8) return r;
    std::vector<std::array<float, 4>> tracks;  // x0, y0, x1, y1
    tracks.reserve(pts.size());
    for (const auto& p : pts) {
        float gx = 0, gy = 0;
        bool ok = true;
        for (int l = kLevels - 1; l >= 0 && ok; --l) {
            const float s = float(1 << l);
            ok = lkLevel(pa[l], pb[l], p[0] / s, p[1] / s, gx, gy);
            if (l > 0) {
                gx *= 2.0f;
                gy *= 2.0f;
            }
        }
        if (ok && std::fabs(gx) < float(w) / 4 && std::fabs(gy) < float(h) / 4)
            tracks.push_back({p[0], p[1], p[0] + gx, p[1] + gy});
    }
    r.tracked = int(tracks.size());
    if (tracks.size() < 8) return r;
    // RANSAC on translation (1-point samples, deterministic stride), threshold 1 px, then a rigid least-squares fit.
    const float thr2 = 1.0f;
    int bestCount = -1;
    float bdx = 0, bdy = 0;
    const size_t n = tracks.size();
    for (size_t s = 0; s < n; s += std::max<size_t>(1, n / 48)) {
        const float tx = tracks[s][2] - tracks[s][0], ty = tracks[s][3] - tracks[s][1];
        int count = 0;
        for (const auto& t : tracks) {
            const float ex = t[2] - t[0] - tx, ey = t[3] - t[1] - ty;
            if (ex * ex + ey * ey < 4.0f * thr2) ++count;  // generous here: rotation is fitted after
        }
        if (count > bestCount) {
            bestCount = count;
            bdx = tx;
            bdy = ty;
        }
    }
    const float cx = 0.5f * float(w), cy = 0.5f * float(h);
#ifdef RAWR_TRACKER_RSFIT  // opt-in: not proven better (tmp/sim/trk benchmark: neutral; real video: mixed)
    // Refine with rolling shutter in the model (Dec 13 walk: on fast vertical jolts the rows, read ~9 ms apart,
    // stretch the frame by a few px top to bottom; a rigid fit then rejects most points and measures wrong).
    // About the frame centre (X, Y):  dx = tx - rot*Y + kx*Y,  dy = ty + rot*X + ky*Y. Linear least squares,
    // inliers re-chosen each round with a tightening threshold. (tx, ty) is the centre row's motion; rotation comes
    // from the rot*X term alone, which rolling shutter (a function of Y) cannot fake.
    {
        double p[5] = {bdx, bdy, 0.0, 0.0, 0.0};  // tx, ty, rot, kx, ky  (kx absorbs -rot*Y + shear in x)
        std::vector<char> in(n, 0);
        int count = 0;
        const float thr[4] = {9.0f, 4.0f, 2.25f, 1.0f};
        for (int round = 0; round < 4; ++round) {
            double A[5][5] = {}, b[5] = {};
            count = 0;
            for (size_t i = 0; i < n; ++i) {
                const double X = tracks[i][0] - cx, Y = tracks[i][1] - cy;
                const double mx = tracks[i][2] - tracks[i][0], my = tracks[i][3] - tracks[i][1];
                const double ex = mx - (p[0] + p[3] * Y), ey = my - (p[1] + p[2] * X + p[4] * Y);
                in[i] = ex * ex + ey * ey < thr[round] * thr2;
                if (!in[i]) continue;
                ++count;
                // rows: x-eq [1,0,0,Y,0], y-eq [0,1,X,0,Y]
                const double rx[5] = {1, 0, 0, Y, 0}, ry[5] = {0, 1, X, 0, Y};
                for (int u = 0; u < 5; ++u) {
                    b[u] += rx[u] * mx + ry[u] * my;
                    for (int v = 0; v < 5; ++v) A[u][v] += rx[u] * rx[v] + ry[u] * ry[v];
                }
            }
            if (count < 8) return r;
            // solve 5x5 (Gaussian elimination with partial pivoting)
            double M[5][6];
            for (int u = 0; u < 5; ++u) {
                for (int v = 0; v < 5; ++v) M[u][v] = A[u][v];
                M[u][5] = b[u];
            }
            bool singular = false;
            for (int c = 0; c < 5 && !singular; ++c) {
                int piv = c;
                for (int u = c + 1; u < 5; ++u)
                    if (std::fabs(M[u][c]) > std::fabs(M[piv][c])) piv = u;
                if (std::fabs(M[piv][c]) < 1e-9) {
                    singular = true;
                    break;
                }
                for (int v = 0; v < 6; ++v) std::swap(M[c][v], M[piv][v]);
                for (int u = 0; u < 5; ++u) {
                    if (u == c) continue;
                    const double f = M[u][c] / M[c][c];
                    for (int v = c; v < 6; ++v) M[u][v] -= f * M[c][v];
                }
            }
            if (singular) return r;
            for (int u = 0; u < 5; ++u) p[u] = M[u][5] / M[u][u];
        }
        r.confidence = float(count) / float(n);
        r.valid = true;
        r.dx = float(p[0]);
        r.dy = float(p[1]);
        r.rotation = float(p[2]);
        return r;
    }
#endif
    // Refine: rigid fit (rotation + translation about the centroid) on the inliers, two rounds.
    float rot = 0.0f, tx = bdx, ty = bdy;
    std::vector<char> inlier(n, 0);
    for (int round = 0; round < 2; ++round) {
        const float c = std::cos(rot), sn = std::sin(rot);
        int count = 0;
        double mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;
        for (size_t i = 0; i < n; ++i) {
            const float x = tracks[i][0] - cx, y = tracks[i][1] - cy;
            const float px = c * x - sn * y + tx + cx, py = sn * x + c * y + ty + cy;
            const float ex = tracks[i][2] - px, ey = tracks[i][3] - py;
            inlier[i] = ex * ex + ey * ey < (round == 0 ? 4.0f : 1.0f) * thr2;
            if (!inlier[i]) continue;
            ++count;
            mx0 += tracks[i][0];
            my0 += tracks[i][1];
            mx1 += tracks[i][2];
            my1 += tracks[i][3];
        }
        if (count < 6) return r;
        mx0 /= count;
        my0 /= count;
        mx1 /= count;
        my1 /= count;
        double sxx = 0, sxy = 0;
        for (size_t i = 0; i < n; ++i) {
            if (!inlier[i]) continue;
            const double ax = tracks[i][0] - mx0, ay = tracks[i][1] - my0;
            const double bx = tracks[i][2] - mx1, by = tracks[i][3] - my1;
            sxx += ax * bx + ay * by;
            sxy += ax * by - ay * bx;
        }
        rot = float(std::atan2(sxy, sxx));
        const float c2 = std::cos(rot), s2 = std::sin(rot);
        // translation that maps the inlier centroid, expressed about the frame centre
        const float ax = float(mx0) - cx, ay = float(my0) - cy;
        tx = float(mx1) - (c2 * ax - s2 * ay + cx);
        ty = float(my1) - (s2 * ax + c2 * ay + cy);
        r.confidence = float(count) / float(n);
    }
    r.valid = true;
    r.dx = tx;
    r.dy = ty;
    r.rotation = rot;
    return r;
}

// The same, compiled -O3 in its own file (video/ImageMotion.cpp): the one to call from Debug builds.
ImageMotionResult measureImageMotion(const uint8_t* previous, const uint8_t* current, int w, int h);

// What the worker uses (Dec 13 real thumbnails, tmp/r9): (1) only the rows that hold picture: at 60 fps the tele's
// RAW has padding rows at the bottom, black in the thumbnail, whose edge pulls the fit toward no motion (unreadable
// frames 7.4% -> 6.8%); (2) when the fit is weak (confidence < 0.25), again on 2x2-binned thumbnails (16x16 RAW per
// pixel: 4x the light, half the motion in pixels) with a lower corner threshold, kept if it agrees better. Readable
// frames 93% -> 96%, fast frames 55% -> 73%, very fast 8% -> 35%, agreement with the gyro on fast frames unchanged
// (r 0.91); the binned pass runs on ~7% of frames. `dual` false: the plain fit on the valid rows.
ImageMotionResult measureImageMotionRobust(const uint8_t* previous, const uint8_t* current, int w, int h, bool dual);

}  // namespace rawrcam::video
