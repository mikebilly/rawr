#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

#include <android/log.h>
#include <sys/system_properties.h>

namespace rawrcam::camera {
// Rawr 17U fork: digital zoom, GCam style - a pinch on the viewfinder crops the lens in use, 1x to 16x. The app
// does it all: the viewfinder shows the centre window and the JPEG is that window scaled back to the full size. The
// DNG stays the whole frame, uncropped (editors treat a DefaultCrop as the image's edge, so a raw shooter would lose
// the rest); its EXIF records the zoom. No camera keys, so it behaves the same on every phone.
// HEVC / APV video records it too (video_pipeline VideoCrop.h videoZoomRect), read at the recording's start; RAW
// video stays whole (Kotlin sends 1 there). Each shutter freezes the value it reads.
inline constexpr float kDigitalZoomMax = 28.1f;  // 120x on the 4.27x tele
inline std::atomic<float>& digitalZoomSetting() {
    static std::atomic<float> zoom{1.0f};
    return zoom;
}
// Rawr 17U fork, mikebilly (Dec 14): eased zoom, iPhone style. The pinch sets digitalZoomSetting() (the target) from
// every touch event, finger tremor and uneven event timing included; applied as is, the zoom moved in little jolts
// and stopped dead. What the frames use follows the target along a critically damped path in log zoom (equal speed
// at 1.5x and at 12x), time constant kDigitalZoomEaseSec: a pinch glides in and settles in about 0.2 s, without
// overshoot. snapDigitalZoom() jumps to the target (another lens, the gesture turned off).
inline constexpr double kDigitalZoomEaseSec = 0.045;
struct DigitalZoomEase {
    std::mutex mutex;
    double value = 0.0, velocity = 0.0;  // log2 zoom, per second
    std::int64_t lastNs = 0;
    bool primed = false, snap = false;
};
inline DigitalZoomEase& digitalZoomEase() {
    static DigitalZoomEase ease;
    return ease;
}
inline void snapDigitalZoom() {
    auto& e = digitalZoomEase();
    std::lock_guard<std::mutex> lock(e.mutex);
    e.snap = true;
}
// Rawr 17U fork, mikebilly (Dec 15): the zoom held at a lens tap. The app sets the next lens's zoom as the lens is
// picked, but the old lens stays on screen until the next one streams (NativeCameraController's seamless switch):
// its frames keep the zoom they had. Let go when the switch is done (snapping to the new lens's zoom); a hold older
// than 2.5 s is ignored, whatever happened to the switch.
// Dec 22: one hold, many taps. A second lens picked while the first switch runs keeps the hold (the lens on screen
// has not changed); each tap is numbered, and a switch lets go only if no tap came after its own. An earlier one
// instead moves the hold to the zoom of the lens it brought in: the setting as the next tap found it.
struct DigitalZoomHold {
    std::atomic<float> zoom{0.0f};
    std::atomic<std::int64_t> sinceNs{0};
    std::atomic<std::uint32_t> taps{0};
    std::atomic<float> settingAtTap[8]{};
    std::mutex mutex;  // hold vs release (one per tap or switch; never on the frame path)
};
inline DigitalZoomHold& digitalZoomHold() {
    static DigitalZoomHold hold;
    return hold;
}
inline std::int64_t digitalZoomNowNs() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return std::int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}
// Rawr 17U fork (Dec 23, audit 10): the zoom per lens (`debug.rawr.zoom_per_lens`, on unless "0"; read once). Each
// frame takes the zoom of the lens that made it (its context's lensId), each lens easing on its own, so the old lens's
// frames (viewfinder, recording, look-ahead) keep its zoom to the last one and the new lens's first frame starts on its
// own. No hold: the app keeps a left lens's zoom until none of its frames is drawn (MainActivity leaveLens). Off: the
// one zoom and the tap hold below, as before.
inline bool zoomPerLens() {
    static const bool on = [] {
        char v[PROP_VALUE_MAX]{};
        return !(__system_property_get("debug.rawr.zoom_per_lens", v) > 0 && v[0] == '0');
    }();
    return on;
}
enum class ZoomReader : int { Viewfinder = 0, Video = 1, Peek = 2 };  // Peek: no ease step, not "drawn"
inline constexpr std::int64_t kLensZoomIdleNs = 150'000'000;          // no frame for this long: off screen (re-primed)
struct LensZoom {
    std::string lens;
    float target = 1.0f;
    double value = 0.0, velocity = 0.0;  // log2 zoom, per second
    std::int64_t lastNs = 0;             // the last frame drawn with it
    std::int64_t intervalNs = 0;         // between its last two frames (a slow shutter's viewfinder: ~200 ms)
    bool primed = false, snap = false;
};
struct LensZoomTable {
    std::mutex mutex;
    std::vector<LensZoom> lenses;
    std::string shown[2];  // per reader (Viewfinder, Video): the lens of its last frame
    std::string active;    // the lens in use (the controller's): its stills take its zoom
    int logFrames[2]{};
};
inline LensZoomTable& lensZoomTable() {
    static LensZoomTable t;
    return t;
}
// Off screen once no frame came for 3 of its frame intervals (never under 150 ms, at most 1 s): a 1/5 s viewfinder
// (5 fps) read as off screen between frames (final review).
inline std::int64_t lensZoomIdleNs(const LensZoom& z) {
    return std::clamp<std::int64_t>(3 * z.intervalNs, kLensZoomIdleNs, 1'000'000'000);
}
inline LensZoom* findLensZoomLocked(LensZoomTable& t, const std::string& lens) {
    for (auto& z : t.lenses)
        if (z.lens == lens) return &z;
    return nullptr;
}
inline LensZoom& lensZoomLocked(LensZoomTable& t, const std::string& lens) {
    if (auto* z = findLensZoomLocked(t, lens)) return *z;
    t.lenses.emplace_back();
    t.lenses.back().lens = lens;
    return t.lenses.back();
}
inline float lensZoomShown(const LensZoom& z) {
    const float v = z.primed ? float(std::exp2(z.value)) : z.target;
    return v > 1.001f ? std::min(v, kDigitalZoomMax) : 1.0f;
}
inline void setDigitalZoomForLens(const std::string& lens, float zoom) {
    auto& t = lensZoomTable();
    std::lock_guard<std::mutex> guard(t.mutex);
    lensZoomLocked(t, lens).target = std::isfinite(zoom) ? std::clamp(zoom, 1.0f, kDigitalZoomMax) : 1.0f;
}
inline void snapDigitalZoomAllLenses() {
    auto& t = lensZoomTable();
    std::lock_guard<std::mutex> guard(t.mutex);
    for (auto& z : t.lenses) z.snap = true;
}
// Whether a frame of this lens was drawn lately (viewfinder or recording): the app's "still on screen".
inline bool digitalZoomLensDrawn(const std::string& lens) {
    auto& t = lensZoomTable();
    const std::int64_t ns = digitalZoomNowNs();
    std::lock_guard<std::mutex> guard(t.mutex);
    const auto* z = findLensZoomLocked(t, lens);
    return z && z->lastNs != 0 && ns - z->lastNs < lensZoomIdleNs(*z);
}
inline float digitalZoomForLens(const std::string& lens, ZoomReader reader) {
    auto& t = lensZoomTable();
    const std::int64_t ns = digitalZoomNowNs();
    std::lock_guard<std::mutex> guard(t.mutex);
    auto& z = lensZoomLocked(t, lens);
    if (reader == ZoomReader::Peek) return lensZoomShown(z);
    const double target = std::log2(double(z.target));
    if (!z.primed || z.snap || ns - z.lastNs > lensZoomIdleNs(z)) {
        z.value = target;  // first frame of this lens (again): its own zoom, no glide from another's
        z.velocity = 0.0;
        z.primed = true;
        z.snap = false;
    } else if (ns > z.lastNs) {  // same critically damped step as currentDigitalZoom
        const double dt = double(ns - z.lastNs) * 1e-9, w = 1.0 / kDigitalZoomEaseSec;
        const double y = z.value - target, c = z.velocity + w * y, decay = std::exp(-w * dt);
        z.value = target + (y + c * dt) * decay;
        z.velocity = (c - w * (y + c * dt)) * decay;
        if (std::abs(z.value - target) < 1e-4 && std::abs(z.velocity) < 1e-3) {
            z.value = target;
            z.velocity = 0.0;
        }
    }
    if (z.lastNs != 0 && ns > z.lastNs) z.intervalNs = ns - z.lastNs;
    z.lastNs = std::max(z.lastNs, ns);
    const float out = lensZoomShown(z);
    const std::size_t r = reader == ZoomReader::Viewfinder ? 0u : 1u;
    const char* name = r == 0u ? "vf" : "video";
    if (t.shown[r] != lens) {
        const LensZoom* from = t.shown[r].empty() ? nullptr : findLensZoomLocked(t, t.shown[r]);
        const double zoomFrom = from ? double(lensZoomShown(*from)) : 0.0;
        __android_log_print(ANDROID_LOG_INFO, "RawrZoom",
                            "ZOOM_LENS_CHANGE reader=%s from=%s to=%s zoomFrom=%.3f zoomTo=%.3f", name,
                            t.shown[r].c_str(), lens.c_str(), zoomFrom, double(out));
        t.shown[r] = lens;
        t.logFrames[r] = 8;
    } else if (t.logFrames[r] > 0) {
        --t.logFrames[r];
        __android_log_print(ANDROID_LOG_INFO, "RawrZoom", "ZOOM_FRAME reader=%s lens=%s zoom=%.3f", name, lens.c_str(),
                            double(out));
    }
    return out;
}
inline float currentDigitalZoom();
inline std::uint32_t digitalZoomHoldTaps() { return digitalZoomHold().taps.load(std::memory_order_acquire); }
inline void holdDigitalZoom() {
    if (zoomPerLens()) return;  // per lens: nothing to hold (each frame takes its own lens's zoom)
    auto& h = digitalZoomHold();
    std::lock_guard<std::mutex> guard(h.mutex);
    const float z = currentDigitalZoom();  // the held one while held
    const std::uint32_t tap = h.taps.load(std::memory_order_relaxed) + 1;
    h.settingAtTap[tap & 7u].store(digitalZoomSetting().load(std::memory_order_relaxed), std::memory_order_relaxed);
    h.sinceNs.store(digitalZoomNowNs(), std::memory_order_relaxed);
    h.zoom.store(z, std::memory_order_release);
    h.taps.store(tap, std::memory_order_release);
}
// tap: digitalZoomHoldTaps() as the switch began.
inline void releaseDigitalZoomHold(std::uint32_t tap) {
    if (zoomPerLens()) return;  // per lens: nothing to hold (each frame takes its own lens's zoom)
    auto& h = digitalZoomHold();
    std::lock_guard<std::mutex> guard(h.mutex);
    const std::uint32_t now = h.taps.load(std::memory_order_acquire);
    if (now != tap && now - tap < 8u) {
        if (h.zoom.load(std::memory_order_acquire) > 0.0f) {
            const float next = h.settingAtTap[(tap + 1u) & 7u].load(std::memory_order_relaxed);
            h.zoom.store(std::clamp(next, 1.0f, kDigitalZoomMax), std::memory_order_release);
            h.sinceNs.store(digitalZoomNowNs(), std::memory_order_relaxed);
        }
        return;
    }
    if (h.zoom.exchange(0.0f, std::memory_order_acq_rel) > 0.0f) snapDigitalZoom();
}
// The lens in use, as the controller names it at each start and switch (audit 11).
inline void setDigitalZoomActiveLens(const std::string& lens) {
    auto& t = lensZoomTable();
    std::lock_guard<std::mutex> guard(t.mutex);
    t.active = lens;
}
inline float currentDigitalZoom();
// A still's crop: the lens in use's zoom. Its frames are that lens's even in the frame between a swap and that lens's
// first drawn frame, where the last drawn lens is still the old one (audit 11: a tele still cropped x3.2).
inline float stillDigitalZoom() {
    if (zoomPerLens()) {
        std::string lens;
        {
            auto& t = lensZoomTable();
            std::lock_guard<std::mutex> guard(t.mutex);
            lens = t.active;
        }
        if (!lens.empty()) return digitalZoomForLens(lens, ZoomReader::Peek);
    }
    return currentDigitalZoom();
}
inline float currentDigitalZoom() {
    // Per lens: the zoom of the lens the viewfinder (else the recording) last drew - stills, DNG / JPEG, the
    // recording's zoom key, frames that name no lens. None drawn yet: the one zoom below.
    if (zoomPerLens()) {
        std::string lens;
        {
            auto& t = lensZoomTable();
            std::lock_guard<std::mutex> guard(t.mutex);
            lens = !t.shown[0].empty() ? t.shown[0] : t.shown[1];
        }
        if (!lens.empty()) return digitalZoomForLens(lens, ZoomReader::Peek);
    }
    if (const float held = digitalZoomHold().zoom.load(std::memory_order_acquire);
        held > 0.0f && digitalZoomNowNs() - digitalZoomHold().sinceNs.load(std::memory_order_relaxed) < 2'500'000'000)
        return held;
    const float raw = digitalZoomSetting().load(std::memory_order_relaxed);
    const double target = std::log2(double(raw > 1.001f ? std::min(raw, kDigitalZoomMax) : 1.0f));
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const std::int64_t ns = std::int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
    auto& e = digitalZoomEase();
    std::lock_guard<std::mutex> lock(e.mutex);
    if (!e.primed || e.snap || ns - e.lastNs > 1'000'000'000) {
        // First use, a snap, or nothing asked for a second (no frames: nothing to glide on screen).
        e.value = target;
        e.velocity = 0.0;
        e.primed = true;
        e.snap = false;
    } else if (ns > e.lastNs) {
        const double dt = double(ns - e.lastNs) * 1e-9;
        const double w = 1.0 / kDigitalZoomEaseSec;
        const double y = e.value - target, c = e.velocity + w * y, decay = std::exp(-w * dt);
        e.value = target + (y + c * dt) * decay;
        e.velocity = (c - w * (y + c * dt)) * decay;
        if (std::abs(e.value - target) < 1e-4 && std::abs(e.velocity) < 1e-3) {
            e.value = target;
            e.velocity = 0.0;
        }
    }
    e.lastNs = std::max(e.lastNs, ns);
    const float z = float(std::exp2(e.value));
    return z > 1.001f ? std::min(z, kDigitalZoomMax) : 1.0f;
}
// The zoom for a frame of `lens` (its context's lensId); the one zoom when per-lens is off or the frame names no lens.
inline float frameDigitalZoom(const std::string& lens, ZoomReader reader) {
    return zoomPerLens() && !lens.empty() ? digitalZoomForLens(lens, reader) : currentDigitalZoom();
}
// Rawr 17U fork: zoom while recording (the Photography Kit's stock-camera zoom). On, an HEVC / APV recording is
// built to follow the digital zoom frame by frame (video_pipeline VideoDemosaic live zoom: the record area is
// demosaiced 1:1 and resampled, so gyro stabilisation and the 17U fast path are off for it).
inline std::atomic<bool>& videoLiveZoom() {
    static std::atomic<bool> on{false};
    return on;
}
// The zoom a recording is built with: -1 when it follows the zoom live, else the zoom at its start.
inline float recordingZoomKey() {
    return videoLiveZoom().load(std::memory_order_relaxed) ? -1.0f : currentDigitalZoom();
}
}  // namespace rawrcam::camera
