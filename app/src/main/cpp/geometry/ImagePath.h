#pragma once

// Rawr 17U fork: OIS + image stabilisation (debug.rawr.img_stab=1).
//
// OIS stays on (sharp frames, like the stock camera); the picture's pitch/yaw motion is then taken from the image
// itself (video/ImageMotion.h, measured on look-ahead ring thumbnails), because the gyro does not see what the OIS
// lens does. The worker appends each frame's measured motion here; the recorder, rendering a frame ~10 frames late,
// reads the measured path around it, smooths it and warps by the difference. Roll and the rolling-shutter
// differential still come from the gyro. Every knob is a debug property (read about once a second):
//   debug.rawr.img_stab   1 on (also: thumbnails, OIS kept on, viewfinder OIS-only)
//   debug.rawr.img_kx/ky  share and sign of the image correction, % (default 100); img_kr the same for roll
//   debug.rawr.img_tau_ms slow path smoothing (default 1000: follows where the camera points, keeps it centred)
//   debug.rawr.img_look   centred smoothing half-window, frames (default 6)
//   debug.rawr.img_conf   minimum tracking confidence, % (default 50): below it the frame counts as no motion
//   debug.rawr.img_rs     rolling shutter per slice: 0 none, 1 the gyro's differential (over-corrects with OIS on:
//                         "stretching"), 2 from the measured image speed x readout (default 2)
//   debug.rawr.img_roll   roll: 0 none, 1 the gyro's, 2 the fused path's like pitch/yaw (default 2: the periscope tele
//                         turns the picture slightly with OIS, which the gyro does not see)
//   debug.rawr.img_xover_ms  gyro/image crossover (default 400): below it the gyro's path (no parallax, no walking
//                         bob), above it the measured image (what OIS does); 0 = image only
//   debug.rawr.img_clamp  soft limit of the correction, % of the crop's room (default 80; 0 off): near the edge the
//                         smooth path follows instead of the crop solver scaling the whole warp down (walking)
//   debug.rawr.img_hold   1: a frame without a usable measurement keeps the last measured speed (decaying)
//                         instead of counting as no motion (default 1)
//   debug.rawr.img_algo   2 (default): look-ahead adaptive follower (tuned offline on the Dec 13 clips: walking
//                         footstep shake 2.5-10 Hz at or below the stock camera's, roll 3-5x lower than algo 1);
//                         1: the round-2/3 smoother (centred mean + one-pole + tanh limit, gyro fusion)
//   debug.rawr.img_algo=3 (default): as 2, but pitch/yaw come from a small optimisation re-solved every frame
//                         over the look-ahead (minimise the path's acceleration + img_mu x distance from the actual
//                         camera, inside the crop's room): same footstep shake as 2, half the drift (subject centred)
//   algo 3 knob: img_mu (default 30 = 3e-5) centring weight; higher = more centred, more shake
//   algo 2 knobs: img_tau_ms (default 250) follower time constant; img_taur_ms (600) roll's; img_adapt (100 %)
//                         how strongly a look-ahead that needs the crop's room stiffens the follower; img_lo (65 %)
//                         room use where that starts; img_lin (95 %) linear share of the soft limit; img_center
//                         (100 = 1.0/s) pull of the virtual camera toward the actual one (keeps the subject
//                         centred); img_rroom (40 = 4.0 deg) roll room; img_clamp (90 %) share of the crop's room

#include <sys/system_properties.h>

#include "geometry/StabilizerTuning.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <cmath>
#include <optional>

namespace rawrcam::geometry {

struct ImageStabSettings {
    bool on = false;
    float kx = 1.0f, ky = 1.0f, kr = 1.0f;
    float tauMs = 1000.0f;
    int look = 6;
    float minConfidence = 0.5f;
    int rollingShutter = 2;
    int roll = 2;
    float crossoverMs = 400.0f;
    float clamp = 0.8f;
    bool hold = true;
    int algo = 3;
    float mu = 3.0e-5f;
    float taurMs = 600.0f;
    float adapt = 1.0f, lo = 0.65f, lin = 0.95f, center = 1.0f;
    float rollRoomRad = 0.0698f;
    bool gyroFill = true;
    bool dualScale = true;
};

[[nodiscard]] inline ImageStabSettings imageStabSettings() noexcept {
    static std::mutex mutex;
    static ImageStabSettings cached;
    static int64_t readMs = -1;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    std::lock_guard<std::mutex> lock(mutex);
    if (readMs < 0 || nowMs - readMs > 1000) {
        readMs = nowMs;
        const auto readInt = [](const char* name, int fallback) {
            char value[PROP_VALUE_MAX] = {};
            if (__system_property_get(name, value) <= 0) return fallback;
            char* end = nullptr;
            const long v = std::strtol(value, &end, 10);
            return end && end != value ? int(v) : fallback;
        };
        cached.on = readInt("debug.rawr.img_stab", 0) == 1;
        cached.kx = float(std::clamp(readInt("debug.rawr.img_kx", 100), -300, 300)) / 100.0f;
        cached.ky = float(std::clamp(readInt("debug.rawr.img_ky", 100), -300, 300)) / 100.0f;
        cached.kr = float(std::clamp(readInt("debug.rawr.img_kr", 100), -300, 300)) / 100.0f;
        cached.algo = std::clamp(readInt("debug.rawr.img_algo", 3), 1, 3);
        const bool v2 = cached.algo >= 2;
        cached.mu = float(std::clamp(readInt("debug.rawr.img_mu", 30), 1, 100000)) * 1.0e-6f;
        cached.tauMs = float(std::clamp(readInt("debug.rawr.img_tau_ms", v2 ? 250 : 1000), 50, 20000));
        cached.taurMs = float(std::clamp(readInt("debug.rawr.img_taur_ms", 600), 50, 20000));
        cached.adapt = float(std::clamp(readInt("debug.rawr.img_adapt", 100), 0, 300)) / 100.0f;
        cached.lo = float(std::clamp(readInt("debug.rawr.img_lo", 65), 0, 95)) / 100.0f;
        cached.lin = float(std::clamp(readInt("debug.rawr.img_lin", 95), 10, 100)) / 100.0f;
        cached.center = float(std::clamp(readInt("debug.rawr.img_center", 100), 0, 1000)) / 100.0f;
        cached.rollRoomRad = float(std::clamp(readInt("debug.rawr.img_rroom", 40), 0, 150)) / 10.0f * 0.017453293f;
        cached.crossoverMs = float(std::clamp(readInt("debug.rawr.img_xover_ms", v2 ? 0 : 400), 0, 5000));
        // The look-ahead the ring gives (debug.rawr.stab_lookahead / Settings, 10 by default; 20 measured better).
        cached.look = std::clamp(readInt("debug.rawr.img_look", v2 ? std::clamp(stabilizerTuning().lookaheadFrames, 4, 20) : 6), 0, 20);
        cached.minConfidence = float(std::clamp(readInt("debug.rawr.img_conf", v2 ? 25 : 50), 0, 100)) / 100.0f;
        cached.rollingShutter = std::clamp(readInt("debug.rawr.img_rs", 2), 0, 2);
        cached.roll = std::clamp(readInt("debug.rawr.img_roll", 2), 0, 2);
        cached.clamp = float(std::clamp(readInt("debug.rawr.img_clamp", v2 ? 90 : 80), 0, 100)) / 100.0f;
        cached.hold = readInt("debug.rawr.img_hold", 1) != 0;
        cached.gyroFill = readInt("debug.rawr.img_gyrofill", 1) != 0;
        cached.dualScale = readInt("debug.rawr.img_dual", 1) != 0;
    }
    return cached;
}

// The measured image path: one entry per frame (its row-0 mid-exposure time), the cumulative position of the picture
// (RAW px) from the start of the current run of consecutive measurements.
class ImagePathLog {
   public:
    struct Entry {
        int64_t t = 0;
        float x = 0.0f, y = 0.0f;  // cumulative position
        float r = 0.0f;            // cumulative rotation (rad)
        bool measured = false;     // false: no usable measurement, motion taken as zero
    };

    // The motion from the frame at previousT to the one at t. A frame that does not follow the last one starts a
    // new run (its position is 0).
    // gyroDx/gyroDy: the body motion over the same interval from the gyro (RAW px; gyroValid false if unknown).
    // An unreadable frame keeps the last speed (fading); when the body moves fast (OIS out of travel, so the
    // picture follows the gyro: measured on the Dec 13 clips, gain 0.13 at 5 thumbnail px a frame up to 0.85 at 20)
    // it is the mean of that and the gyro's estimate (error 40 -> 25 px on fast frames; hold stays better below).
    void add(int64_t previousT, int64_t t, float dx, float dy, float dr, float confidence, bool valid,
             float minConfidence, bool hold, float gyroDx = 0.0f, float gyroDy = 0.0f, bool gyroValid = false,
             float block = 8.0f, float gyroDr = 0.0f, bool gyroRollValid = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool usable = valid && confidence >= minConfidence;
        if (!entries_.empty() && entries_.back().t != previousT && previousT > entries_.back().t &&
            previousT - entries_.back().t < 300'000'000) {
            // A gap (a thumbnail the worker could not take): bridge it at the held speed instead of restarting, so
            // the frames the recorder has not rendered yet keep their path (no snap, no fallback).
            const auto last = entries_.back();
            const float frameNs = entries_.size() >= 2
                                      ? float(last.t - entries_[entries_.size() - 2].t)
                                      : 16'666'667.0f;
            const float steps = std::max(1.0f, std::round(float(previousT - last.t) / std::max(1.0f, frameNs)));
            entries_.push_back({previousT, last.x + lastDx_ * steps, last.y + lastDy_ * steps, last.r, false});
        }
        if (entries_.empty() || entries_.back().t != previousT) {
            entries_.clear();
            ++run_;
            lastDx_ = lastDy_ = 0.0f;
            entries_.push_back({previousT, 0.0f, 0.0f, 0.0f, true});
        }
        // Roll on an unreadable frame: the gyro's (OIS does not turn the picture; Dec 13 clips: gain ~1.1, corr 0.7).
        if (!usable) dr = gyroRollValid ? gyroDr : 0.0f;
        if (usable) {
            lastDx_ = dx;
            lastDy_ = dy;
        } else {
            // No usable measurement (walking blur, parallax): keep the last speed, fading, rather than a stop.
            lastDx_ *= 0.8f;
            lastDy_ *= 0.8f;
            dx = hold ? lastDx_ : 0.0f;
            dy = hold ? lastDy_ : 0.0f;
            const float speed = std::hypot(gyroDx, gyroDy) / std::max(1.0f, block);  // thumbnail px a frame
            if (gyroValid && speed > 12.0f) {
                const float gain = std::min(0.9f, 0.47f + (speed - 12.5f) * (0.85f - 0.47f) / 7.5f);
                dx = 0.5f * dx + 0.5f * gain * gyroDx;
                dy = 0.5f * dy + 0.5f * gain * gyroDy;
            }
        }
        const auto& last = entries_.back();
        entries_.push_back({t, last.x + dx, last.y + dy, last.r + dr, usable});
        while (entries_.size() > 240) entries_.pop_front();
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
    }

    // The frame at t (within 2 ms) and the centred mean of the positions within +-look frames of it, symmetric: as
    // many on each side as both sides have. Nothing when the frame has not been measured (yet).
    struct Sample {
        float x = 0.0f, y = 0.0f;          // the frame's position
        float r = 0.0f, meanR = 0.0f;      // its rotation, centred mean
        float meanX = 0.0f, meanY = 0.0f;  // centred mean
        int half = 0;                      // half-window used
        bool measured = false;
        uint32_t run = 0;                  // changes when the path restarts (new recording, a gap)
        float vx = 0.0f, vy = 0.0f;        // the picture's speed at this frame, px per frame (central difference)
        float frameNs = 16'666'667.0f;     // frame interval there
    };
    [[nodiscard]] std::optional<Sample> at(int64_t t, int look) const {
        std::lock_guard<std::mutex> lock(mutex_);
        int index = -1;
        for (int i = int(entries_.size()) - 1; i >= 0; --i) {
            if (std::llabs(entries_[size_t(i)].t - t) < 2'000'000) {
                index = i;
                break;
            }
        }
        if (index < 0) return std::nullopt;
        const int half = std::min({look, index, int(entries_.size()) - 1 - index});
        Sample s;
        s.x = entries_[size_t(index)].x;
        s.y = entries_[size_t(index)].y;
        s.r = entries_[size_t(index)].r;
        s.measured = entries_[size_t(index)].measured;
        s.half = half;
        s.run = run_;
        const int lo = std::max(0, index - 1), hi = std::min(int(entries_.size()) - 1, index + 1);
        if (hi > lo) {
            const float steps = float(hi - lo);
            s.vx = (entries_[size_t(hi)].x - entries_[size_t(lo)].x) / steps;
            s.vy = (entries_[size_t(hi)].y - entries_[size_t(lo)].y) / steps;
            s.frameNs = float(entries_[size_t(hi)].t - entries_[size_t(lo)].t) / steps;
        }
        for (int i = index - half; i <= index + half; ++i) {
            s.meanX += entries_[size_t(i)].x;
            s.meanY += entries_[size_t(i)].y;
            s.meanR += entries_[size_t(i)].r;
        }
        s.meanX /= float(2 * half + 1);
        s.meanY /= float(2 * half + 1);
        s.meanR /= float(2 * half + 1);
        return s;
    }

    // The path around the frame at t, one value per frame step k = -look..+look (index k + look): positions found by
    // time (interpolated between neighbours when the frame itself has no entry) and, past the newest measured frame,
    // extrapolated at the recent speed (a fixed window: no jumps when the worker runs a frame or two behind).
    struct Window {
        static constexpr int kMax = 20;
        float x[2 * kMax + 1] = {}, y[2 * kMax + 1] = {}, r[2 * kMax + 1] = {};
        int look = 0;
        int future = 0;  // measured frames after t
        uint32_t run = 0;
        bool measured = false;
        float vx = 0.0f, vy = 0.0f;   // px per frame at t (central difference)
        float frameNs = 16'666'667.0f;
    };
    [[nodiscard]] std::optional<Window> window(int64_t t, int look) const {
        std::lock_guard<std::mutex> lock(mutex_);
        look = std::clamp(look, 0, Window::kMax);
        const int n = int(entries_.size());
        if (n < 2 || t < entries_.front().t - 2'000'000 || t > entries_.back().t + 2'000'000) return std::nullopt;
        int index = n - 1;
        while (index > 0 && entries_[size_t(index)].t > t + 2'000'000) --index;
        // index: last entry at or before t (within 2 ms)
        const auto& e = entries_[size_t(index)];
        Window w;
        w.look = look;
        w.run = run_;
        w.measured = e.measured;
        const int lo = std::max(0, index - 1), hi = std::min(n - 1, index + 1);
        w.frameNs = hi > lo ? float(entries_[size_t(hi)].t - entries_[size_t(lo)].t) / float(hi - lo) : 16'666'667.0f;
        float base[3] = {e.x, e.y, e.r};
        if (std::llabs(e.t - t) >= 2'000'000 && index + 1 < n) {  // between two entries: interpolate
            const auto& f = entries_[size_t(index + 1)];
            const float a = float(t - e.t) / float(std::max<int64_t>(1, f.t - e.t));
            base[0] = e.x + (f.x - e.x) * a;
            base[1] = e.y + (f.y - e.y) * a;
            base[2] = e.r + (f.r - e.r) * a;
        }
        w.future = n - 1 - index;
        // speed over the last few measured frames, for extrapolation
        const int s0 = std::max(0, n - 4);
        const float span = float(std::max(1, n - 1 - s0));
        const float ex = (entries_[size_t(n - 1)].x - entries_[size_t(s0)].x) / span;
        const float ey = (entries_[size_t(n - 1)].y - entries_[size_t(s0)].y) / span;
        for (int k = -look; k <= look; ++k) {
            const int i = index + k;
            float px, py, pr;
            if (i < 0) {
                px = entries_.front().x;
                py = entries_.front().y;
                pr = entries_.front().r;
            } else if (i >= n) {
                const auto& b = entries_[size_t(n - 1)];
                px = b.x + ex * float(i - (n - 1));
                py = b.y + ey * float(i - (n - 1));
                pr = b.r;
            } else {
                px = entries_[size_t(i)].x;
                py = entries_[size_t(i)].y;
                pr = entries_[size_t(i)].r;
            }
            if (k == 0) {
                px = base[0];
                py = base[1];
                pr = base[2];
            }
            w.x[k + look] = px;
            w.y[k + look] = py;
            w.r[k + look] = pr;
        }
        if (look >= 1) {
            w.vx = 0.5f * (w.x[look + 1] - w.x[look - 1]);
            w.vy = 0.5f * (w.y[look + 1] - w.y[look - 1]);
        }
        return w;
    }

    void setFocal(float focalPx) { focal_.store(focalPx); }
    [[nodiscard]] float focal() const { return focal_.load(); }

   private:
    std::atomic<float> focal_{0.0f};
    mutable std::mutex mutex_;
    std::deque<Entry> entries_;
    uint32_t run_ = 0;
    float lastDx_ = 0.0f, lastDy_ = 0.0f;
};

// Algorithm 3's per-frame optimisation, one axis: over the window [t-K .. t+L] plus a tail of T frames extrapolated
// at the recent speed, find the virtual path v minimising sum (second difference of v)^2 + mu * w * (p - v)^2 with
// v fixed on the K past frames and |p - v| <= room (1.5 x room on the tail). The constraint is a box, solved
// exactly by an active set (validated against OSQP on the Dec 13 clips: within 0.5 px; 1-3 solves a frame).
class PathQp {
   public:
    static constexpr int K = 3, T = 30, kMaxL = 20, kMaxN = kMaxL + 1 + T;
    void configure(int L, float mu) {
        if (L == L_ && mu == mu_) return;
        L_ = L;
        mu_ = mu;
        n_ = L + 1 + T;
        const int N = K + n_;
        // H = 2 Af'Af + 2 mu W (free part), C = 2 Af'Ap (coupling to the fixed past)
        for (int i = 0; i < n_; ++i) {
            for (int j = 0; j < n_; ++j) H_[i][j] = 0.0;
            for (int j = 0; j < K; ++j) C_[i][j] = 0.0;
        }
        for (int r = 0; r + 2 < N; ++r) {
            const int c[3] = {r, r + 1, r + 2};
            const double d[3] = {1.0, -2.0, 1.0};
            for (int a = 0; a < 3; ++a) {
                if (c[a] < K) continue;
                for (int b = 0; b < 3; ++b) {
                    if (c[b] < K)
                        C_[c[a] - K][c[b]] += 2.0 * d[a] * d[b];
                    else
                        H_[c[a] - K][c[b] - K] += 2.0 * d[a] * d[b];
                }
            }
        }
        for (int i = 0; i < n_; ++i) {
            w_[i] = i <= L ? 1.0 : 0.3;
            H_[i][i] += 2.0 * double(mu) * w_[i];
        }
        // H^-1, column by column through the same solver (no constraint active: the usual case is one product).
        bool none[kMaxN] = {};
        double zero[kMaxN] = {}, e[kMaxN], col[kMaxN];
        for (int c = 0; c < n_; ++c) {
            for (int i = 0; i < n_; ++i) e[i] = i == c ? -1.0 : 0.0;
            solveFree(e, none, zero, col);
            for (int i = 0; i < n_; ++i) Hinv_[i][c] = col[i];
        }
    }
    // p: K + n values (past, current, future, tail); vPast: K values. Returns v at the current frame.
    double solve(const double* p, const double* vPast, double room) {
        double g[kMaxN], lo[kMaxN], hi[kMaxN], x[kMaxN], val[kMaxN];
        bool fixed[kMaxN];
        for (int i = 0; i < n_; ++i) {
            double cv = 0.0;
            for (int j = 0; j < K; ++j) cv += C_[i][j] * vPast[j];
            g[i] = cv - 2.0 * double(mu_) * w_[i] * p[K + i];
            const double b = i <= L_ ? room : 1.5 * room;
            lo[i] = p[K + i] - b;
            hi[i] = p[K + i] + b;
            fixed[i] = false;
            val[i] = 0.0;
        }
        bool inside = true;
        for (int i = 0; i < n_; ++i) {
            double v = 0.0;
            for (int j = 0; j < n_; ++j) v -= Hinv_[i][j] * g[j];
            x[i] = v;
            inside = inside && v >= lo[i] - 1e-9 && v <= hi[i] + 1e-9;
        }
        if (inside) return x[0];
        for (int it = 0; it < 40; ++it) {
            if (!solveFree(g, fixed, val, x)) return x[0];
            int worst = -1;
            double worstEx = 1e-9;
            for (int i = 0; i < n_; ++i) {
                if (fixed[i]) continue;
                const double ex = x[i] < lo[i] ? lo[i] - x[i] : (x[i] > hi[i] ? x[i] - hi[i] : 0.0);
                if (ex > worstEx) {
                    worstEx = ex;
                    worst = i;
                }
            }
            if (worst >= 0) {
                fixed[worst] = true;
                val[worst] = x[worst] < lo[worst] ? lo[worst] : hi[worst];
                continue;
            }
            int release = -1;
            double best = 0.0;
            for (int i = 0; i < n_; ++i) {
                if (!fixed[i]) continue;
                double grad = g[i];
                for (int j = 0; j < n_; ++j) grad += H_[i][j] * x[j];
                const bool atLo = val[i] <= lo[i] + 1e-9;
                if ((atLo && grad < 0.0) || (!atLo && grad > 0.0)) {
                    if (std::fabs(grad) > best) {
                        best = std::fabs(grad);
                        release = i;
                    }
                }
            }
            if (release < 0) break;
            fixed[release] = false;
        }
        return x[0];
    }
    [[nodiscard]] int horizon() const { return L_; }

   private:
    // Solves the free variables with the fixed ones at val (Cholesky on the reduced system).
    bool solveFree(const double* g, const bool* fixed, const double* val, double* x) {
        int idx[kMaxN], m = 0;
        for (int i = 0; i < n_; ++i) {
            if (fixed[i])
                x[i] = val[i];
            else
                idx[m++] = i;
        }
        if (m == 0) return true;
        static thread_local double A[kMaxN][kMaxN], b[kMaxN];
        for (int a = 0; a < m; ++a) {
            double r = -g[idx[a]];
            for (int j = 0; j < n_; ++j)
                if (fixed[j]) r -= H_[idx[a]][j] * val[j];
            b[a] = r;
            for (int c = 0; c < m; ++c) A[a][c] = H_[idx[a]][idx[c]];
        }
        for (int j = 0; j < m; ++j) {  // Cholesky in place (lower)
            double d = A[j][j];
            for (int k = 0; k < j; ++k) d -= A[j][k] * A[j][k];
            if (d <= 1e-12) return false;
            d = std::sqrt(d);
            A[j][j] = d;
            for (int i = j + 1; i < m; ++i) {
                double s = A[i][j];
                for (int k = 0; k < j; ++k) s -= A[i][k] * A[j][k];
                A[i][j] = s / d;
            }
        }
        for (int i = 0; i < m; ++i) {
            double s = b[i];
            for (int k = 0; k < i; ++k) s -= A[i][k] * b[k];
            b[i] = s / A[i][i];
        }
        for (int i = m - 1; i >= 0; --i) {
            double s = b[i];
            for (int k = i + 1; k < m; ++k) s -= A[k][i] * b[k];
            b[i] = s / A[i][i];
        }
        for (int a = 0; a < m; ++a) x[idx[a]] = b[a];
        return true;
    }
    int L_ = -1, n_ = 0;
    float mu_ = -1.0f;
    double H_[kMaxN][kMaxN] = {}, Hinv_[kMaxN][kMaxN] = {}, C_[kMaxN][K] = {}, w_[kMaxN] = {};
};

// Algorithm 2's virtual camera (debug.rawr.img_algo=2): a critically damped follower of the centred mean of the
// measured path, stiffened when the look-ahead says the path is about to need more of the crop's room than `lo` (it
// follows slow sway early and keeps room for the footstep shake: no edge jerks), pulled gently toward the actual
// camera (`center`: keeps the subject centred). Roll has its own follower and room; its corner use comes off the
// translation room. Returns the correction (path - virtual) in source px and rad. Tuned offline on the Dec 13 clips
// (tmp/sim): walking 2.5-10 Hz shake at or below the stock camera's, roll 3-5x below algorithm 1.
class ImageStabFollower {
   public:
    struct Out {
        float x = 0.0f, y = 0.0f, r = 0.0f;
        float useX = 0.0f, useY = 0.0f;  // look-ahead room use (1 = all of it)
    };
    Out step(const ImagePathLog::Window& win, int64_t midTimeNs, float halfW, float halfH, float marginX,
             float marginY, float stabZoom, const ImageStabSettings& img) {
        const int L = win.look, h = std::max(0, L / 2);
        const float* X = win.x + L;
        const float* Y = win.y + L;
        const float* R = win.r + L;
        float sx = 0, sy = 0, sr = 0;
        for (int k = -h; k <= h; ++k) {
            sx += X[k];
            sy += Y[k];
            sr += R[k];
        }
        sx /= float(2 * h + 1);
        sy /= float(2 * h + 1);
        sr /= float(2 * h + 1);
        const bool restart =
            win.run != run_ || lastT_ == 0 || midTimeNs < lastT_ || midTimeNs - lastT_ > 500'000'000;
        const float dt =
            restart ? win.frameNs * 1.0e-9f : std::clamp(float(midTimeNs - lastT_) * 1.0e-9f, 0.001f, 0.1f);
        run_ = win.run;
        lastT_ = midTimeNs;
        const float wMax = 0.5f / dt;  // explicit integration stays stable
        if (restart) {
            posX_ = sx;
            posY_ = sy;
            velX_ = velY_ = 0;
            posR_ = sr;
            velR_ = 0;
            wX_ = wY_ = 1000.0f / img.tauMs;
        }
        Out out;
        if (img.roll == 2) {
            const float w = std::min(1000.0f / img.taurMs, wMax);
            velR_ += (w * w * (sr - posR_) - 2.0f * w * velR_) * dt;
            posR_ += velR_ * dt;
            const float dev = R[0] - posR_;
            out.r = softLimit(dev, img.rollRoomRad, 0.8f);
            posR_ += dev - out.r;
        }
        const float scale = 1.0f / std::clamp(stabZoom, 1.0f, 1.25f);
        const float share = img.clamp > 0.0f ? img.clamp : 1.0f;
        const float roomX = std::max(30.0f, halfW + marginX - scale * halfW - std::fabs(out.r) * halfH) * share;
        const float roomY = std::max(30.0f, halfH + marginY - scale * halfH - std::fabs(out.r) * halfW) * share;
        if (img.algo == 3 && L >= 1 && L <= PathQp::kMaxL) {
            if (restart) histN_ = 0;
            // The weight is per frame step; the smoothness term scales with the step^4, so it is tuned at 60 fps and
            // scaled by the nominal rate (rounded: the matrices are rebuilt only when the rate changes). Without this
            // 30 fps drifted 6x more (synthetic walks, tmp/sim/syn).
            const float fps = std::clamp(std::round(1.0e9f / std::max(1.0f, win.frameNs)), 15.0f, 240.0f);
            const float muEff = img.mu * std::pow(60.0f / fps, 4.0f);
            qpX_.configure(L, muEff);
            qpY_.configure(L, muEff);
            const auto axis = [&](PathQp& qp, const float* P, float* hist, float room) {
                constexpr int K = PathQp::K, T = PathQp::T;
                double p[K + PathQp::kMaxL + 1 + T], vp[K];
                const int lb = std::min(K, L);  // window has `look` frames of past
                for (int k = -K; k <= L; ++k) p[K + k] = P[std::max(k, -lb)];
                const int s0 = std::max(-lb, L - 5);
                const double sp = (double(P[L]) - double(P[s0])) / double(std::max(1, L - s0));
                for (int k = 1; k <= T; ++k) p[K + L + k] = double(P[L]) + sp * k;
                for (int j = 0; j < K; ++j) {
                    const int back = K - j;  // frames before t
                    vp[j] = back <= histN_ ? double(hist[K - back]) : p[j];
                }
                const double v = qp.solve(p, vp, double(room));
                for (int j = 0; j + 1 < K; ++j) hist[j] = hist[j + 1];
                hist[K - 1] = float(v);
                return float(double(P[0]) - v);
            };
            out.x = axis(qpX_, X, histX_, roomX);
            out.y = axis(qpY_, Y, histY_, roomY);
            histN_ = std::min(histN_ + 1, PathQp::K);
            posX_ = X[0] - out.x;
            posY_ = Y[0] - out.y;
            velX_ = velY_ = 0.0f;
            return out;
        }
        for (int k = 0; k <= L; ++k) {
            const float tk = float(k) * dt;
            out.useX = std::max(out.useX, std::fabs(X[k] - (posX_ + velX_ * tk)) / roomX);
            out.useY = std::max(out.useY, std::fabs(Y[k] - (posY_ + velY_ * tk)) / roomY);
        }
        const auto stiffness = [&](float use) {
            const float frac =
                std::clamp(1.0f - img.adapt * (use - img.lo) / std::max(0.05f, 1.0f - img.lo), 0.1f, 1.0f);
            return 1000.0f / (img.tauMs * frac);
        };
        wX_ += (stiffness(out.useX) - wX_) * 0.2f;
        wY_ += (stiffness(out.useY) - wY_) * 0.2f;
        const float wx = std::min(wX_, wMax), wy = std::min(wY_, wMax);
        velX_ += (wx * wx * (sx - posX_) - 2.0f * wx * velX_) * dt;
        velY_ += (wy * wy * (sy - posY_) - 2.0f * wy * velY_) * dt;
        posX_ += velX_ * dt;
        posY_ += velY_ * dt;
        if (img.center > 0.0f) {
            const float c = std::min(1.0f, img.center * dt);
            posX_ += (sx - posX_) * c;
            posY_ += (sy - posY_) * c;
        }
        const float devX = X[0] - posX_, devY = Y[0] - posY_;
        out.x = softLimit(devX, roomX, img.lin);
        out.y = softLimit(devY, roomY, img.lin);
        posX_ += devX - out.x;
        posY_ += devY - out.y;
        return out;
    }

   private:
    static float softLimit(float dev, float lim, float lin) {
        lim = std::max(lim, 1.0e-6f);
        const float l = lim * lin, ad = std::fabs(dev);
        if (ad <= l) return dev;
        const float rest = std::max(lim - l, 1.0e-6f);
        return std::copysign(l + rest * std::tanh((ad - l) / rest), dev);
    }
    uint32_t run_ = ~0u;
    int64_t lastT_ = 0;
    float posX_ = 0, posY_ = 0, velX_ = 0, velY_ = 0, wX_ = 0, wY_ = 0;
    float posR_ = 0, velR_ = 0;
    PathQp qpX_, qpY_;
    float histX_[PathQp::K] = {}, histY_[PathQp::K] = {};
    int histN_ = 0;
};

inline ImagePathLog& imagePathLog() noexcept {
    static ImagePathLog log;
    return log;
}

}  // namespace rawrcam::geometry
