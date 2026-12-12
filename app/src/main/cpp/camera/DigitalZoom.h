#pragma once
#include <atomic>

namespace rawrcam::camera {
// Rawr 17U fork: digital zoom, GCam style - a pinch on the viewfinder crops the lens in use, 1x to 16x. The app
// does it all: the viewfinder shows the centre window and the JPEG is that window scaled back to the full size. The
// DNG stays the whole frame, uncropped (editors treat a DefaultCrop as the image's edge, so a raw shooter would lose
// the rest); its EXIF records the zoom. No camera keys, so it behaves the same on every phone.
// HEVC / APV video records it too (video_pipeline VideoCrop.h videoZoomRect), read at the recording's start; RAW
// video stays whole (Kotlin sends 1 there). Each shutter freezes the value it reads.
inline constexpr float kDigitalZoomMax = 16.0f;
inline std::atomic<float>& digitalZoomSetting() {
    static std::atomic<float> zoom{1.0f};
    return zoom;
}
inline float currentDigitalZoom() {
    const float z = digitalZoomSetting().load(std::memory_order_relaxed);
    return (z > 1.001f && z <= kDigitalZoomMax) ? z : 1.0f;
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
