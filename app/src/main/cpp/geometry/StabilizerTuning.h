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
//   debug.rawr.stab_lookahead   0 (default) causal smoothing; N = delay the recording by N frames
//                                (clamped 4..20; 15 simulated best at 60 fps) and smooth with that much
//                                future gyro data. Holds N + 1 RAW frames (~25 MB each at 4K)
//   debug.rawr.stab_ois_diag    1 in debug builds (the app sets it), 0 otherwise: log Xiaomi OIS vendor tags
//                                found in capture results
//   debug.rawr.stab_gyro_offset_us  gyro <-> frame time offset added to every frame's query time (us, default 0;
//                                + = use later gyro). Measured from the stabilisation diagnostic log.
//   debug.rawr.stab_la_cap_ms   look-ahead averaging window cap (ms, default 150, 50..400)
//   debug.rawr.video_ae_fast    Rawr AE in video (not a stabiliser part, it rides the same lab plumbing):
//                                0 upstream: the Slow filter, the sensor follows the eased exposure and the
//                                tone curve eases over 1 s while recording; 1 (default) = responsive: the
//                                Fast filter, the sensor darkens at once when the scene brightens (the
//                                shown exposure still eases: highlights no longer clip during the fade) and
//                                the tone curve keeps its 0.3 s viewfinder pace while recording
//
// Look-ahead and wide roll are fixed for a whole recording (read when it starts): switching
// them mid-clip would reset or snap the stabiliser. The OIS diagnostic applies at once.
namespace rawrcam::geometry {

struct StabilizerTuning {
    bool wideRoll = true;
    int lookaheadFrames = 0;
    bool oisDiagnostics = false;
    bool videoAeResponsive = true;  // the app pushes its lab setting (default on) at start
    int gyroOffsetUs = 0;
    int lookaheadCapMs = 150;
    // Rawr 17U fork, tests only (debug.rawr.stab_zoom, percent 100..125): the crop zoom in place of the mode's.
    int zoomPercent = 0;
    // Rawr 17U fork, tests only (debug.rawr.stab_warp=0): no warp pass, the regular pass's free 2-pixel crop steps
    // (what 4K60 Standard ran before PR #18), to measure what the warp costs. Level horizon keeps its turn pass.
    bool warpOff = false;
    // Rawr 17U fork, tests only (debug.rawr.stab_tight=0): never the ring-less warp pass, for an A/B of its cost.
    bool tightOff = false;
};

[[nodiscard]] inline int clampLookaheadCapMs(int ms) noexcept { return ms < 50 ? 50 : (ms > 400 ? 400 : ms); }
[[nodiscard]] inline int clampGyroOffsetUs(int us) noexcept {
    return us < -50'000 ? -50'000 : (us > 50'000 ? 50'000 : us);
}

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
inline std::atomic<int>& stabilizerOisReported() noexcept {
    static std::atomic<int> reported{-1};
    return reported;
}

// Rawr 17U fork: Lighter stabilisation (the app's setting): the regular pass's 2-pixel crop steps in place of the
// warp pass. On the 17U at 4K60 (Dec 17) the warp drew about 1 W more and warmed the phone 1.4 C a minute; the steps
// do not steady the roll and jump about a pixel between frames. Not with Level horizon (the turn needs the warp).
inline std::atomic<bool>& stabilizerLightSteps() noexcept {
    static std::atomic<bool> light{false};
    return light;
}

// The app's choice (Settings). Applied at once: the next stabilizerTuning() call re-reads.
inline void setAppStabilizerTuning(StabilizerTuning tuning) noexcept {
    tuning.lookaheadFrames = clampLookaheadFrames(tuning.lookaheadFrames);
    tuning.lookaheadCapMs = clampLookaheadCapMs(tuning.lookaheadCapMs);
    tuning.gyroOffsetUs = clampGyroOffsetUs(tuning.gyroOffsetUs);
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
        t.lookaheadFrames =
            clampLookaheadFrames(detail::readIntProperty("debug.rawr.stab_lookahead", t.lookaheadFrames));
        t.oisDiagnostics = detail::readIntProperty("debug.rawr.stab_ois_diag", t.oisDiagnostics ? 1 : 0) != 0;
        t.videoAeResponsive =
            detail::readIntProperty("debug.rawr.video_ae_fast", t.videoAeResponsive ? 1 : 0) != 0;
        t.gyroOffsetUs = clampGyroOffsetUs(detail::readIntProperty("debug.rawr.stab_gyro_offset_us", t.gyroOffsetUs));
        t.lookaheadCapMs = clampLookaheadCapMs(detail::readIntProperty("debug.rawr.stab_la_cap_ms", t.lookaheadCapMs));
        t.zoomPercent = detail::readIntProperty("debug.rawr.stab_zoom", 0);
        t.warpOff = detail::readIntProperty("debug.rawr.stab_warp", 1) == 0;
        t.tightOff = detail::readIntProperty("debug.rawr.stab_tight", 1) == 0;
#endif
        store.cached = t;
    }
    return store.cached;
}

// The stabiliser's crop zoom in use: the mode's, or debug.rawr.stab_zoom's (tests: recorded detail against room).
[[nodiscard]] inline float stabilizerZoomInUse(float modeZoom) noexcept {
    const int percent = stabilizerTuning().zoomPercent;
    if (percent < 100) return modeZoom;
    return float(percent > 125 ? 125 : percent) / 100.0f;
}

}  // namespace rawrcam::geometry
