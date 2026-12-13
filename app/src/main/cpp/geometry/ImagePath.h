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

#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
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
        cached.tauMs = float(std::clamp(readInt("debug.rawr.img_tau_ms", 1000), 100, 20000));
        cached.crossoverMs = float(std::clamp(readInt("debug.rawr.img_xover_ms", 400), 0, 5000));
        cached.look = std::clamp(readInt("debug.rawr.img_look", 6), 0, 9);
        cached.minConfidence = float(std::clamp(readInt("debug.rawr.img_conf", 50), 0, 100)) / 100.0f;
        cached.rollingShutter = std::clamp(readInt("debug.rawr.img_rs", 2), 0, 2);
        cached.roll = std::clamp(readInt("debug.rawr.img_roll", 2), 0, 2);
        cached.clamp = float(std::clamp(readInt("debug.rawr.img_clamp", 80), 0, 100)) / 100.0f;
        cached.hold = readInt("debug.rawr.img_hold", 1) != 0;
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
    void add(int64_t previousT, int64_t t, float dx, float dy, float dr, float confidence, bool valid,
             float minConfidence, bool hold) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool usable = valid && confidence >= minConfidence;
        if (entries_.empty() || entries_.back().t != previousT) {
            entries_.clear();
            ++run_;
            lastDx_ = lastDy_ = 0.0f;
            entries_.push_back({previousT, 0.0f, 0.0f, 0.0f, true});
        }
        if (!usable) dr = 0.0f;
        if (usable) {
            lastDx_ = dx;
            lastDy_ = dy;
        } else {
            // No usable measurement (walking blur, parallax): keep the last speed, fading, rather than a stop.
            lastDx_ *= 0.8f;
            lastDy_ *= 0.8f;
            dx = hold ? lastDx_ : 0.0f;
            dy = hold ? lastDy_ : 0.0f;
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

   private:
    mutable std::mutex mutex_;
    std::deque<Entry> entries_;
    uint32_t run_ = 0;
    float lastDx_ = 0.0f, lastDy_ = 0.0f;
};

inline ImagePathLog& imagePathLog() noexcept {
    static ImagePathLog log;
    return log;
}

}  // namespace rawrcam::geometry
