#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <mutex>

#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

// Runtime switches for the gyro stabiliser, so each part can be A/B tested on the phone without a reinstall.
// The app sets them from Settings > Video encoder > Stabilisation lab (setAppStabilizerTuning, via JNI); a
// debug.rawr.stab_* system property, when set (adb shell setprop), overrides the app's value. Properties are
// re-read at most once per second.
//
//   debug.rawr.stab_roll        1 (default) wide roll budget; 0 = the old ~1.1 deg roll cap
//   debug.rawr.stab_ois_hybrid  0 (default) OIS off while stabilising; 1 = keep OIS on and let the
//                                gyro warp correct only slow pitch/yaw plus all roll. EXPERIMENTAL: an
//                                estimated split (no lens-position feedback on the 17U); it simulated worse
//                                and looked worse on the phone (Nov 30). Kept for anyone with OIS data.
//   debug.rawr.stab_lookahead   0 (default) causal smoothing; N = delay the recording by N frames
//                                (clamped 4..20; 15 simulated best at 60 fps) and smooth with that much
//                                future gyro data. Holds N + 1 RAW frames (~25 MB each at 4K)
//   debug.rawr.stab_ois_diag    1 in debug builds (the app sets it), 0 otherwise: log Xiaomi OIS vendor tags
//                                found in capture results
//   debug.rawr.video_ae_fast    Rawr AE in video (not a stabiliser part, it rides the same lab plumbing):
//                                0 (native default) upstream: the Slow filter, the sensor follows the eased
//                                exposure and the tone curve eases over 1 s while recording; 1 = responsive:
//                                the user's AE speed, the sensor darkens at once when the scene brightens (the
//                                shown exposure still eases: highlights no longer clip during the fade) and
//                                the tone curve keeps its 0.3 s viewfinder pace while recording
//
// Look-ahead, wide roll and the OIS hybrid are fixed for a whole recording (read when it starts): switching
// them mid-clip would reset or snap the stabiliser. The OIS diagnostic applies at once.
namespace rawrcam::geometry {

struct StabilizerTuning {
    bool wideRoll = true;
    bool oisHybrid = false;
    int lookaheadFrames = 0;
    bool oisDiagnostics = false;
    bool videoAeResponsive = false;
};

[[nodiscard]] inline int clampLookaheadFrames(int frames) noexcept {
    if (frames <= 0) return 0;
    return frames < 4 ? 4 : (frames > 20 ? 20 : frames);
}

namespace detail {
struct TuningStore {
    std::mutex mutex;
    StabilizerTuning app{};     // from the app's settings
    StabilizerTuning cached{};  // app values with any system property applied on top
    int64_t readAtMs = -1;
};
inline TuningStore& tuningStore() noexcept {
    static TuningStore store;
    return store;
}
}  // namespace detail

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

// Whether the camera reports lens OIS on (LENS_OPTICAL_STABILIZATION_MODE of the latest result): -1 unknown.
// The OIS hybrid only splits the work with the lens when the lens really stabilises.
inline std::atomic<int>& stabilizerOisReported() noexcept {
    static std::atomic<int> reported{-1};
    return reported;
}

// The app's choice (Settings). Applied at once: the next stabilizerTuning() call re-reads.
inline void setAppStabilizerTuning(StabilizerTuning tuning) noexcept {
    tuning.lookaheadFrames = clampLookaheadFrames(tuning.lookaheadFrames);
    auto& store = detail::tuningStore();
    std::lock_guard<std::mutex> lock(store.mutex);
    store.app = tuning;
    store.readAtMs = -1;
}

[[nodiscard]] inline StabilizerTuning stabilizerTuning() noexcept {
    auto& store = detail::tuningStore();
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    std::lock_guard<std::mutex> lock(store.mutex);
    if (store.readAtMs < 0 || nowMs - store.readAtMs >= 1000) {
        store.readAtMs = nowMs;
        StabilizerTuning t = store.app;
#if defined(__ANDROID__)
        t.wideRoll = detail::readIntProperty("debug.rawr.stab_roll", t.wideRoll ? 1 : 0) != 0;
        t.oisHybrid = detail::readIntProperty("debug.rawr.stab_ois_hybrid", t.oisHybrid ? 1 : 0) != 0;
        t.lookaheadFrames =
            clampLookaheadFrames(detail::readIntProperty("debug.rawr.stab_lookahead", t.lookaheadFrames));
        t.oisDiagnostics = detail::readIntProperty("debug.rawr.stab_ois_diag", t.oisDiagnostics ? 1 : 0) != 0;
        t.videoAeResponsive =
            detail::readIntProperty("debug.rawr.video_ae_fast", t.videoAeResponsive ? 1 : 0) != 0;
#endif
        store.cached = t;
    }
    return store.cached;
}

}  // namespace rawrcam::geometry
