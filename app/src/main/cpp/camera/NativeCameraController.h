#pragma once

#include <android/native_window.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <array>
#include <optional>
#include <string>
#include <vector>

#include "camera/CameraControlTypes.h"
#include "camera/CameraRouting.h"
#include "metadata/CameraContextMetadata.h"
#include "metadata/FrameMetadataSnapshot.h"

namespace rawrcam::camera {

struct PreviewCallbacks {
    // Rawr 17U fork (Dec 15): a lens parked beside the one in use (Lens switch: Seamless): what depends on its size can
    // be built ahead (the recording's RAW stage). Called with no lock held; may take a while once per lens.
    std::function<void(uint64_t generation, const metadata::CameraContextMetadata& metadata)> prepareParkedLens;
    std::function<bool(uint64_t, const metadata::CameraContextMetadata&, const CameraControlCapabilities&)>
        configurePreview;
    std::function<ANativeWindow*(uint64_t, uint32_t, uint32_t, geometry::RawPixelFormat)> createRawWindow;
    std::function<void(uint64_t)> destroyRawWindow;
    // Rawr 17U fork, mikebilly (Dec 15), seamless lens switch: the next lens's RAW reader, made beside the one in use
    // (same buffer usage) before its preview is configured; its frames are dropped until promoteStandbyRawWindow,
    // called after configurePreview of that generation, makes it the viewfinder's reader. destroyRawWindow takes
    // either generation (a standby given up, or the reader left behind).
    std::function<ANativeWindow*(uint64_t, uint32_t, uint32_t, geometry::RawPixelFormat)> createStandbyRawWindow;
    std::function<bool(uint64_t)> promoteStandbyRawWindow;
    // Parked lens: the reader a switch left behind (its frames still dropped) is the standby again, to be configured
    // and promoted as one; false when it is not that reader.
    std::function<bool(uint64_t)> unparkRawWindow;
    // Rawr 17U fork (Dec 23), RAW-less parking (debug.rawr.rawless_park): the RAW frames that have reached this
    // generation's reader while it was not the viewfinder's (0 when none yet). Lock-free: called with the controller's
    // lock held, to see a parked lens's RAW come back before the swap.
    std::function<uint64_t(uint64_t)> heldRawFrames;
    // Full-size still reader of a LensRoute::photoStream route (same
    // generation lifecycle as the RAW window).
    std::function<ANativeWindow*(uint64_t, uint32_t, uint32_t, geometry::RawPixelFormat)> createCaptureWindow;
    std::function<void(uint64_t)> destroyCaptureWindow;
    std::function<void(uint64_t, int64_t)> captureFailed;  // generation, frame number
    std::function<void(uint64_t, uint64_t)> acquisitionFailed;  // tag 0 = device failure
    std::function<bool(const metadata::FrameMetadataSnapshot&)> submitMetadata;
    std::function<void(const std::string&)> diagnostic;
};

// Owns Camera2 NDK lifecycle and request/result acquisition only.
// It does not interpret color calibration and it does not own Vulkan/UI state.
class NativeCameraController {
   public:
    explicit NativeCameraController(PreviewCallbacks callbacks);
    ~NativeCameraController();

    NativeCameraController(const NativeCameraController&) = delete;
    NativeCameraController& operator=(const NativeCameraController&) = delete;

    void setActive(bool active);
    void setLensId(const std::string& lensId);
    // Rawr 17U fork: the zoom nears this lens; with the lens switch keeping the last lens, it is brought up beside the
    // one in use (parked) so the switch to it is only the swap.
    void prewarmLens(const std::string& lensId);
    // Replaces the lens profile (user configuration). Returns false when a
    // debug setprop pins a built-in profile.
    bool setProfile(CameraProfile profile);
    // Records why a profile was refused (log and control state); the running profile is kept.
    void rejectProfile(const std::string& error);
    void setPreferredCameraId(const std::string& cameraId);
    void setAccessRoute(const std::string& route);

    CameraControlState controlState() const;
    // Rawr 17U fork: the RAW size the lens streams (nullopt = not known); no lock on the camera.
    std::optional<std::pair<uint32_t, uint32_t>> lensRawSize(const std::string& lensId) const;
    // -1 while no selected camera context is available.
    int videoRotationDegrees(int deviceRotationDegrees) const;
    // Rawr 17U fork: the lens profile's distortion model of the camera in use as JSON ("" = none), for RAW video.
    std::string profileDistortionJson() const;
    bool setExposureMode(ExposureControlMode mode);
    void setManualExposureTimeNs(int64_t exposureTimeNs);
    void setManualSensitivity(int32_t sensitivity);
    // Per-camera exposure/WB/focus memory, as text, so the app can keep it across restarts.
    std::string exportCameraControls();
    void importCameraControls(const std::string& text, bool applyOpen);
    // Back to automatic: the open camera, or every camera.
    void resetCameraControls(bool allCameras);
    // One exposure/WB/focus set for every camera (true) or one per camera (false, default).
    void setSharedCameraControls(bool shared);
    // HDR+ bracketed: submits one AE-off frame per evOffsets entry (> 0: a
    // long frame, shutter first up to 1/15 s; <= 0: a dark frame, gain
    // first) relative to a delivered frame's CaptureResult exposure/sensitivity,
    // tagged with requestId. The repeating request is untouched. False when
    // nothing was submitted (no session, no manual exposure support, unknown
    // sensitivity coordinate).
    bool captureExposureBracket(uint64_t requestId, int64_t baseExposureTimeNs, int32_t baseReportedSensitivity,
                                const std::vector<float>& evOffsets);
    // Long exposure: the (shutter, ISO) a capture needs when M or rawr S asks
    // for a shutter past the viewfinder cap (ViewfinderExposure.h); nullopt
    // when the viewfinder frames are the capture.
    struct LongExposure {
        int64_t exposureTimeNs = 0;
        int32_t sensitivity = 0;
    };
    std::optional<LongExposure> deferredCaptureExposure() const;
    // Submits that exposure as `count` AE-off one-shot requests tagged with
    // requestId; the viewfinder stalls until the last returns. False when not
    // needed or not submitted.
    bool captureLongExposure(uint64_t requestId, LongExposure* submitted, uint32_t count = 1);
    // A tagged same-ISO burst on the preview RAW stream, based on a frozen ZSL frame.
    bool captureRextureLongFrames(uint64_t requestId, const metadata::FrameMetadataSnapshot& base, uint32_t count);
    // Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5): 0 off, 1 auto, 2 on, 3 torch; whether a still fires it; the flash still itself.
    void setFlashMode(int mode);
    // From apos-fandango's rawr-xiaomi14u (Night): drops a long-exposure burst's frames still to come (stop and merge).
    bool abortLongExposure();
    bool flashStillArmed() const;
    // count > 1: a burst of that many frames under one lit flash window (for the multiframe merge).
    bool captureFlash(uint64_t requestId, uint32_t count = 1);
    // Capture-stream routes (LensRoute::photoStream): `count` full-size
    // stills at the viewfinder's exposure, tagged requestId.
    bool captureFullSize(uint64_t requestId, uint32_t count, bool retainFocus = false, bool moreExposures = false);
    bool waitFullSizeIdle(int64_t timeoutMs);
    // The submitted full-size sequence has not ended (and has not failed): more of its frames can still arrive.
    bool fullSizeSequenceRunning() const;
    void releaseFullSizeFocus();
    bool hasFullSizeCapture() const;
    // LensRoute::mergeFrameLimit of the open route (0 = no profile limit).
    uint32_t fullSizeBurstLimit() const;
    // LensRoute::mergeFramesOneByOne of the open route.
    bool fullSizeBurstSequential() const;
    // Most a positive-EV long frame can gain over the current repeating
    // exposure (EV); nullopt when unknown.
    std::optional<double> longFrameRoomEv() const;
    // False when the shutter/gain limits would leave long frames under
    // 0.5 EV brighter (they are skipped); true when unknown.
    bool longFramesWorthwhile() const;
    // Measures the reported/requested ISO ratio during startup when lens
    // session keys change the sensor mode (a ratio of 1 is a valid result;
    // keys do not imply DCG), before exposing the viewfinder.
    // Enabling it on an uncalibrated live session restarts that session.
    // Off unless HDR+ Bracketed is selected; never probes during video.
    void setSensitivityCalibrationWanted(bool wanted);
    // File keeping measured calibrations across launches (once per camera).
    void setSensitivityCalibrationStore(const std::string& path);
    // File keeping, across launches, the lenses the start ladder proved need RAW-only (no companion).
    void setStartLadderStore(const std::string& path);
    void setExposureCompensationSteps(int32_t steps);
    // HDR+ Bracketed highlight headroom (EV <= 0), rounded to compensation
    // steps and added to the user's EV in Auto exposure. Lock-free: any
    // thread may call it; the camera lane applies it on its next tick.
    void setHdrHeadroomEv(float ev);
    // Headroom EV (<= 0) a delivered frame was exposed with: its applied
    // compensation minus the user's, bounded by the current/previous headroom
    // request. 0 for manual exposure or unknown compensation.
    float hdrHeadroomEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const;
    // Rawr 17U fork: EV the adaptive LOFIC exposure added to a frame (>= 0), for the viewfinder to take back.
    float loficBiasEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const;
    // Rawr 17U fork: the tele's optical zoom position (3.2 to 4.3); <= 0 gives the lens profile's value back.
    void setOpticalZoomCode(double code);
    // rawr auto exposure (opt-in, color/RawrAutoExposure.h). When enabled
    // and eligible (A/S/I mode, manual sensor control, stills, no spot AE,
    // known ISO coordinate) the repeating request runs AE OFF with the pair
    // the frame lane solves; S and I are then available on any camera with
    // manual sensor control. Lock-free for the frame lane: rawrAeContext and
    // setRawrAeRequest never wait on camera calls; the camera lane applies
    // requests on its tick.
    using RawrAeConfig = camera::RawrAeConfig;
    struct RawrAeContext {
        bool engaged = false;
        // The lens in use (its camera generation): only its frames ask for an exposure (0: unknown).
        uint64_t generation = 0;
        RawrAeConfig config;
        // 0 Auto, 1 shutter priority, 2 ISO priority (rawr_ae::Mode).
        int mode = 0;
        int64_t lockedShutterNs = 0;
        int32_t lockedIso = 0;
        // Effective solver limits, request ISO coordinate.
        int32_t isoMin = 0, isoMax = 0, isoAnalogMax = 0;
        int64_t shutterMinNs = 0, shutterMaxNs = 0, shutterStartNs = 0;
        // Sensor's longest exposure: bounds a user-locked S shutter, which the
        // handheld shutterMaxNs (Auto/I only) must not shorten.
        int64_t sensorShutterMaxNs = 0;
        int64_t flickerPeriodNs = 0;
        float userEv = 0.0f;
        // CaptureResult ISO / request ISO; 0 when unknown (taken as 1 without
        // sensor-mode keys; with them rawr AE waits for the probe).
        double reportedPerRequest = 0.0;
        // M's requested (capture) pair; the viewfinder may run a shorter one.
        bool manualActive = false;
        int64_t manualExposureNs = 0;
        int32_t manualIso = 0;
        // Video mode or recording: shutter bound to the frame, slower filter.
        bool video = false;
        // Spot AE target (source-normalized centre) rawr meters instead of the frame.
        bool spotActive = false;
        float spotX = 0.5f, spotY = 0.5f;
        // Tap or face autofocus area (source-normalized x0,y0,x1,y1); Matrix
        // leans its key toward it.
        std::optional<std::array<float, 4>> focusArea;
    };
    void setRawrAeConfig(const RawrAeConfig& config);
    [[nodiscard]] RawrAeContext rawrAeContext() const;
    void setRawrAeRequest(int64_t exposureTimeNs, int32_t sensitivity);
    // White balance. setWhiteBalanceMode returns false when the requested
    // preset/manual mode is not advertised (caller keeps previous UI state;
    // the snapshot confirms accepted values). setWhiteBalanceTempTint clamps
    // into range and enters manual-gains mode.
    bool setWhiteBalanceMode(WhiteBalanceControlMode mode, int64_t requestId);
    void setWhiteBalanceTempTint(int32_t temperatureK, int32_t tint, int32_t editedAxes, int64_t requestId);
    // WB sampler: change the rendered gains by ratioR/ratioB (green fixed), in Manual. Rawr 17U fork.
    bool pickWhiteBalance(float ratioR, float ratioB);
    // Locked entry preserves the displayed coordinates while capturing the
    // live HAL gains baseline. Uses absolute gains when no HAL seed exists.
    void setWhiteBalanceLocked(int32_t temperatureK, int32_t tint, int64_t requestId);
    void setOisEnabled(bool enabled);
    // NDK antibanding values OFF=0, 50HZ=1, 60HZ=2, AUTO=3. Out-of-range clamps to AUTO.
    void setAntibandingMode(uint8_t mode);
    // Period of the flicker the phone's flicker sensor confirmed, 0 = none (FlickerPeriod.h).
    void setSensedFlickerPeriodNs(int64_t periodNs);
    void setAutoMinFps(int fps);
    // Hides the HAL's shutter/ISO priority modes so S/I locks fall back to Manual.
    void setAePriorityDisabled(bool disabled);
    void setFaceDetectionEnabled(bool enabled);
    void setVideoMode(bool video, int fps);
    void setShutterAngleDegrees(double degrees);
    bool setRecordingFps(int fps);
    // Rawr 17U fork: RAW video's monitor surface (owned from here; nullptr removes it) and whether it is targeted.
    void setRawVideoMonitor(ANativeWindow* window);
    bool setRawVideoMonitorActive(bool on);
    // Diagnostic mirror of the SessionEngine ingress toggle so SELECTION logs
    // the effective per-session value. CameraSessionPolicy owns restarts.
    void setExperimentalZeroCopyEnabled(bool enabled);
    // The pipeline reports each accepted image+metadata pair. The first one of a generation marks the
    // start as proven and drops an automatic companion from the repeating request; a buffer that
    // arrives without usable results does neither.
    void framePaired(uint64_t generation);
    void observePreviewBlackFloor(const metadata::FrameMetadataSnapshot& frame,
                                   const std::optional<std::array<float, 4>>& floor);
    // Camera2-native spot metering used only when ordinary Camera2 Auto AE owns
    // exposure. Coordinates are normalized in sensor/source space.
    void setSpotMeteringTargetSensorNormalized(bool active, float x, float y);
    bool setFocusMode(FocusControlMode mode, uint64_t requestId);
    /** X14U: AF-L at the lens's current distance (no scan); needs a calibrated distance readout. */
    void holdFocusHere();
    void focusAtSensorNormalized(float x, float y, uint64_t requestId);
    void acknowledgeFocusRequest(uint64_t requestId);
    void clearTapAf(uint64_t requestId);
    void setManualFocusNormalized(float normalized, uint64_t requestId);
    // Called on the serial camera lane; independent of UI snapshot polling.
    void tickControls(int64_t nowMs);
    // True once the repeating request (which always carries the lens-shading
    // map when supported) is running, so a still can claim upcoming results.
    bool stillCaptureMetadataReady();

    void shutdown();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// This device's built-in lens profile (system-property match, or the
// debug.rawr.camera_profile override); the Lens settings start from it.
[[nodiscard]] const CameraProfile& deviceBuiltInCameraProfile();

// Rawr 17U fork: Settings > Capture > Lens switch: 0 classic, 1 seamless, 2 seamless keeping the last lens
// (and bringing the next one up as the zoom nears it). Global, set by the app at start and on change.
void setLensSwitchMode(int mode);

}  // namespace rawrcam::camera
