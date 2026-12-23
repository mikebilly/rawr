#pragma once

#include <android/native_window.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "camera/CameraControlTypes.h"
#include "camera/CameraSessionPolicy.h"

namespace rawrcam::camera {
class NativeCameraController;
}  // namespace rawrcam::camera

namespace rawrcam::camera {

// Sole owner of the Camera2 NDK controller and the pure camera-domain
// controls (activation, selection, preferences, OIS/DCG, snapshot).
// Cross-domain flows (spot-AE dual routing, still arming/submission,
// shutdown sequencing) reach the controller through controller(); all other
// access stays inside this class. Null-safe exactly like the previous
// inline unique_ptr checks: controller() returns nullptr until attach().
class CameraControlSurface final {
   public:
    CameraControlSurface() = default;

    // Takes ownership of a fully constructed controller (PreviewCallbacks
    // are built by SessionEngine, which owns the callback targets).
    void attach(std::unique_ptr<rawrcam::camera::NativeCameraController> controller);
    void shutdown();

    [[nodiscard]] rawrcam::camera::NativeCameraController* controller() noexcept;
    [[nodiscard]] const rawrcam::camera::NativeCameraController* controller() const noexcept;

    void setCameraActive(bool active);
    // Atomic inputs/readouts, safe on Main while the operation lane is blocked.
    void setForeground(bool foreground);
    void setStillCaptureInFlight(bool begin);
    bool canRecoverStills() const;
    // Capture callback input: timestamp publication only.
    void noteFrameResult() noexcept;
    // All remaining policy and resource operations require the serial JNI lane.
    void setSurfaceReady(bool ready);
    void setInitialConfigReady();
    void tickSession();
    // Rebuilds the running camera session on a following tick.
    void requestSessionRestart();
    void setZeroCopy(bool enabled);
    void framePaired(uint64_t generation);
    void setInternalTraceCaptureEnabled(bool enabled);
    void setOisEnabled(bool enabled);
    void setAntibandingMode(uint8_t mode);
    void setSensedFlickerPeriodNs(int64_t periodNs);
    void setRawrAeConfig(const RawrAeConfig& config);
    void setAutoMinFps(int fps);
    void setAePriorityDisabled(bool disabled);
    void setFaceDetectionEnabled(bool enabled);
    void setVideoMode(bool video, int fps);
    bool setRecordingFps(int fps);
    // Rawr 17U fork: RAW video's monitor surface (ownership passes on; nullptr removes it) and its targeting.
    void setRawVideoMonitor(ANativeWindow* window);
    bool setRawVideoMonitorActive(bool on);
    void setShutterAngleDegrees(double degrees);
    void selectLens(const std::string& lensId);
    void prewarmLens(const std::string& lensId);
    // Lens profile JSON (CameraProfileJson); false when it is malformed or
    // a debug setprop pins a built-in profile.
    bool setCameraProfile(const std::string& json);
    std::string cameraControlSnapshot() const;
    // Rawr 17U fork: the RAW size the lens streams (nullopt = not known).
    std::optional<std::pair<uint32_t, uint32_t>> lensRawSize(const std::string& lensId) const;
    std::string exportCameraControls();
    void importCameraControls(const std::string& text, bool applyOpen);
    void resetCameraControls(bool allCameras);
    void setSharedCameraControls(bool shared);
    int videoRotationDegrees(int deviceRotationDegrees) const;
    void setPreferredCameraId(const std::string& cameraId);
    void setCameraAccessRoute(const std::string& route);

   private:
    void applyCameraActive(bool active);
    std::unique_ptr<rawrcam::camera::NativeCameraController> cameraController_;
    std::mutex rawFrameMutex_;
    // Policy/configuration actions share the adapter's serial lane. Immediate
    // Android intent and capture callback time cross threads through atomics.
    rawrcam::camera::CameraSessionPolicy sessionPolicy_;
    std::atomic<int64_t> lastFrameTime_{0};
    std::atomic<bool> foregroundDesired_{false};
    std::atomic<bool> surfaceReady_{false};
    std::atomic<unsigned> stillLeases_{0};
};

}  // namespace rawrcam::camera
