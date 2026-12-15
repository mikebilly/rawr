#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <mutex>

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
struct DigitalZoomHold {
    std::atomic<float> zoom{0.0f};
    std::atomic<std::int64_t> sinceNs{0};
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
inline float currentDigitalZoom();
inline void holdDigitalZoom() {
    auto& h = digitalZoomHold();
    if (h.zoom.load(std::memory_order_acquire) > 0.0f &&
        digitalZoomNowNs() - h.sinceNs.load(std::memory_order_relaxed) < 2'500'000'000) return;  // already held
    const float z = currentDigitalZoom();
    h.sinceNs.store(digitalZoomNowNs(), std::memory_order_relaxed);
    h.zoom.store(z, std::memory_order_release);
}
inline void releaseDigitalZoomHold() {
    if (digitalZoomHold().zoom.exchange(0.0f, std::memory_order_acq_rel) > 0.0f) snapDigitalZoom();
}
inline float currentDigitalZoom() {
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
