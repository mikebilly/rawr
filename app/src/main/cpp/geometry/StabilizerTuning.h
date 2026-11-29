#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

// Runtime switches for the gyro stabiliser, read from debug.rawr.stab_* system properties so each
// part can be A/B tested on the phone without a reinstall (adb shell setprop, then restart the camera
// or start a new recording). Values are re-read at most once per second.
//
//   debug.rawr.stab_roll        1 (default) wide roll budget; 0 = the old ~1.1 deg roll cap
//   debug.rawr.stab_ois_hybrid  0 (default) OIS off while stabilising; 1 = keep OIS on and let the
//                                gyro warp correct only slow pitch/yaw plus all roll (approximate
//                                OIS+EIS hybrid: there is no lens-position feedback on the 17U)
//   debug.rawr.stab_lookahead   0 (default) causal smoothing; N = delay the recording by N frames
//                                (clamped 4..20; 15 simulated best at 60 fps) and smooth with that much
//                                future gyro data. Holds N + 1 RAW frames (~25 MB each at 4K)
//   debug.rawr.stab_ois_diag    1 (default) log Xiaomi OIS vendor tags found in capture results
namespace rawrcam::geometry {

struct StabilizerTuning {
    bool wideRoll = true;
    bool oisHybrid = false;
    int lookaheadFrames = 0;
    bool oisDiagnostics = true;
};

[[nodiscard]] inline int clampLookaheadFrames(int frames) noexcept {
    if (frames <= 0) return 0;
    return frames < 4 ? 4 : (frames > 20 ? 20 : frames);
}

#if defined(__ANDROID__)
namespace detail {
inline int readIntProperty(const char* name, int fallback) noexcept {
    char value[PROP_VALUE_MAX]{};
    if (__system_property_get(name, value) <= 0) return fallback;
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    return end != value ? static_cast<int>(parsed) : fallback;
}
}  // namespace detail
#endif

[[nodiscard]] inline StabilizerTuning stabilizerTuning() noexcept {
    static std::mutex mutex;
    static StabilizerTuning cached{};
    static int64_t readAtMs = -1;
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    std::lock_guard<std::mutex> lock(mutex);
    if (readAtMs < 0 || nowMs - readAtMs >= 1000) {
        readAtMs = nowMs;
#if defined(__ANDROID__)
        cached.wideRoll = detail::readIntProperty("debug.rawr.stab_roll", 1) != 0;
        cached.oisHybrid = detail::readIntProperty("debug.rawr.stab_ois_hybrid", 0) != 0;
        cached.lookaheadFrames = clampLookaheadFrames(detail::readIntProperty("debug.rawr.stab_lookahead", 0));
        cached.oisDiagnostics = detail::readIntProperty("debug.rawr.stab_ois_diag", 1) != 0;
#endif
    }
    return cached;
}

}  // namespace rawrcam::geometry
