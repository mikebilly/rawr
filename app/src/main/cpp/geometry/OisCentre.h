#pragma once

// Rawr 17U fork: OIS + gyro stabilisation fusion (experiment, debug.rawr.ois_fusion=1).
//
// The 17U reports the OIS lens position through Android's own per-frame lens calibration: the principal point of
// CaptureResult android.lens.intrinsicCalibration moves with the lens (+-170 px on the tele while the hand moves,
// 2-5 px still; 0.95-0.97 correlated with the gyro, Dec 13), about 3 frames after the frame it describes. With OIS
// left on (sharp frames, like the stock camera) the gyro warp would correct the motion twice; the recorder, which
// renders a frame ~10 frames late (look-ahead), adds the reported lens shift back to its warp instead.
//
// Switches (read about once a second): debug.rawr.ois_fusion 1, debug.rawr.ois_kx / ois_ky the share of the
// reported shift applied in percent (default 100, negative allowed), debug.rawr.ois_d the report delay in frames
// (default 3).

#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>

namespace rawrcam::geometry {

struct OisFusionSettings {
    bool on = false;
    // Mode 2 ("split"): OIS takes the fast shake, the gyro warp only the slow path (its correction low-passed,
    // lowpassMs), minus the low-passed reported OIS angle, looked up by time (offsetMs after the frame's own time).
    bool split = false;
    float kx = 1.0f, ky = 1.0f;
    int delayFrames = 3;
    float offsetMs = 20.0f;
    float lowpassMs = 60.0f;
};

[[nodiscard]] inline OisFusionSettings oisFusionSettings() noexcept {
    static std::mutex mutex;
    static OisFusionSettings cached;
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
        const int mode = readInt("debug.rawr.ois_fusion", 0);
        cached.on = mode == 1 || mode == 2;
        cached.split = mode == 2;
        cached.offsetMs = float(std::clamp(readInt("debug.rawr.ois_off_ms", 20), -100, 200));
        cached.lowpassMs = float(std::clamp(readInt("debug.rawr.ois_lp_ms", 60), 0, 1000));
        cached.kx = float(std::clamp(readInt("debug.rawr.ois_kx", 100), -300, 300)) / 100.0f;
        cached.ky = float(std::clamp(readInt("debug.rawr.ois_ky", 100), -300, 300)) / 100.0f;
        cached.delayFrames = std::clamp(readInt("debug.rawr.ois_d", 3), -2, 8);
    }
    return cached;
}

// The reported principal point per frame, keyed by the frame's row-0 mid-exposure time (CLOCK_BOOTTIME), with a
// slow average of it as the lens's resting centre.
class OisCentreLog {
   public:
    void push(int64_t row0MidNs, float cx, float cy) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ > 0) {
            const auto& last = entries_[(head_ + kSize - 1) % kSize];
            if (row0MidNs <= last.t) return;  // out of order or repeated
            const float dt = std::clamp(float(row0MidNs - last.t) * 1.0e-9f, 0.0f, 0.2f);
            const float a = 1.0f - std::exp(-dt / 2.0f);  // 2 s resting-centre average
            restX_ += (cx - restX_) * a;
            restY_ += (cy - restY_) * a;
        } else {
            restX_ = cx;
            restY_ = cy;
        }
        entries_[head_] = {row0MidNs, cx, cy};
        head_ = (head_ + 1) % kSize;
        count_ = std::min(count_ + 1, kSize);
    }

    // Lens shift (sensor px, reported centre minus resting centre) for the frame at row0MidNs, read from the report
    // `delay` frames later. Nothing when that frame or its later report is not in.
    [[nodiscard]] std::optional<std::array<float, 2>> shiftFor(int64_t row0MidNs, int delay) const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == 0) return std::nullopt;
        int found = -1;
        int64_t bestDiff = 4'000'000;  // within 4 ms
        for (int i = 0; i < count_; ++i) {
            const int idx = (head_ + kSize - 1 - i) % kSize;
            const int64_t diff = std::llabs(entries_[idx].t - row0MidNs);
            if (diff < bestDiff) {
                bestDiff = diff;
                found = i;  // age: 0 = newest
            }
        }
        if (found < 0) return std::nullopt;
        const int age = found - delay;  // the later report
        if (age < 0 || age >= count_) return std::nullopt;
        const auto& e = entries_[(head_ + kSize - 1 - age) % kSize];
        return std::array<float, 2>{e.cx - restX_, e.cy - restY_};
    }

    // Lens shift (sensor px, minus the resting centre) at a time, interpolated between reports; nothing outside them.
    [[nodiscard]] std::optional<std::array<float, 2>> shiftAt(int64_t t) const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ < 2) return std::nullopt;
        for (int i = 0; i + 1 < count_; ++i) {
            const auto& newer = entries_[(head_ + kSize - 1 - i) % kSize];
            const auto& older = entries_[(head_ + kSize - 2 - i) % kSize];
            if (t <= newer.t && t >= older.t) {
                const float u = newer.t > older.t ? float(t - older.t) / float(newer.t - older.t) : 0.0f;
                return std::array<float, 2>{older.cx + (newer.cx - older.cx) * u - restX_,
                                            older.cy + (newer.cy - older.cy) * u - restY_};
            }
        }
        return std::nullopt;
    }

   private:
    struct Entry {
        int64_t t = 0;
        float cx = 0.0f, cy = 0.0f;
    };
    static constexpr int kSize = 96;
    mutable std::mutex mutex_;
    std::array<Entry, kSize> entries_{};
    int head_ = 0, count_ = 0;
    float restX_ = 0.0f, restY_ = 0.0f;
};

inline OisCentreLog& oisCentreLog() noexcept {
    static OisCentreLog log;
    return log;
}

}  // namespace rawrcam::geometry
