#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "camera/CameraCadencePolicy.h"
#include "metadata/CameraContextMetadata.h"

namespace rawrcam::camera {

enum class ExposureControlMode : uint8_t {
    Auto = 0,
    Manual = 1,
    ShutterPriority = 2,
    IsoPriority = 3,
};
enum class FocusControlMode : uint8_t { Continuous = 0, LockedAuto = 1, Manual = 2 };

// Face detection from STATISTICS_FACE_RECTANGLES/SCORES, normalized 0..1 in
// the standard active-array space (SENSOR_INFO_ACTIVE_ARRAY_SIZE — the
// coordinate system face rects are reported in). Sorted by score, strongest
// first; capped at kMaxFaceDetections.
struct FaceDetection {
    float x = 0.0f;  // left
    float y = 0.0f;  // top
    float w = 0.0f;
    float h = 0.0f;
    uint8_t score = 0;  // 1..100, higher is more confident
    // FULL-only metadata; eyes use the same normalized coordinates as the box.
    int32_t id = -1;
    std::array<std::optional<std::array<float, 2>>, 2> eyes{};
    // Published by focus steering, rather than inferred from confidence rank.
    bool afTarget = false;
    std::optional<std::array<float, 2>> afEye{};
};
inline constexpr size_t kMaxFaceDetections = 4;

// White-balance request mode. Values 0..8 mirror ACAMERA_CONTROL_AWB_MODE so
// the request writer can pass presets straight through to the HAL.
// ManualTempTint is a Rawr-side sentinel (no NDK counterpart in the pinned
// headers): AWB OFF + COLOR_CORRECTION TRANSFORM_MATRIX with in-app
// Kelvin/tint-derived gains and the last HAL color transform as seed.
enum class WhiteBalanceControlMode : uint8_t {
    Auto = 1,
    Incandescent = 2,
    Fluorescent = 3,
    WarmFluorescent = 4,
    Daylight = 5,
    CloudyDaylight = 6,
    Twilight = 7,
    Shade = 8,
    ManualTempTint = 9,
};

// rawr auto exposure preferences (NativeCameraController::setRawrAeConfig).
struct RawrAeConfig {
    bool enabled = false;
    int nightLook = 1;  // rawr_ae::NightLook id
    // User limits; 0 = automatic (sensor range / handheld policy).
    int32_t isoMin = 0, isoMax = 0;
    int64_t shutterStartNs = 0;  // ISO rises once the shutter would be slower
    int64_t shutterMaxNs = 0;
    float balanceEv = 0.0f;
    float maxDigitalGainEv = 2.0f;
    int speed = 1;  // 0 slow, 1 normal, 2 fast
    int metering = 0;  // rawr_ae::Metering id
};

struct CameraProfileLens {
    std::string id;
    std::string label;
    std::string cameraId;
    std::string physicalCameraId;
    // Rawr 17U fork: optical group (lenses on the same physical optics).
    std::string group;
};

struct CameraControlCapabilities {
    uint64_t generation = 0;
    std::string cameraId;
    std::string lensId;
    int32_t rawWidth = 0;
    int32_t rawHeight = 0;
    // RAW image area without padded edges (lens profile image.cropEdges);
    // equal to rawWidth/rawHeight when nothing is dropped. Open Gate size.
    int32_t keptWidth = 0;
    int32_t keptHeight = 0;
    // Same above 30 fps (image.cropEdgesHighFps, max with cropEdges): Open Gate at 60 fps.
    int32_t keptWidthHighFps = 0;
    int32_t keptHeightHighFps = 0;
    // Rawr 17U fork: the row past the last image row (the HAL pads the bottom; above 30 fps more), for RAW video.
    int32_t keptRowsEnd = 0;
    int32_t keptRowsEndHighFps = 0;
    // Active camera profile and the route used by each of its lenses (Rawr 17U fork: with its optical group).
    std::string cameraProfileId;
    std::vector<CameraProfileLens> profileLenses;

    int32_t sensitivityMin = 0;
    int32_t sensitivityMax = 0;
    int64_t exposureTimeMinNs = 0;
    int64_t exposureTimeMaxNs = 0;
    int64_t maxFrameDurationNs = 0;
    // Every request must carry CONTROL_AE_TARGET_FPS_RANGE, even with AE off: the
    // vivo X300 Ultra provider crashes on a full-size mode request without it.
    bool targetFpsRangeRequired = false;
    // Lens profile's fixed AE target fps (LensRoute::frameRate); 0 = the app's cadence.
    int32_t frameRate = 0;
    // Lens profile's request defaults are minimal (LensRoute::requestDefaults): the face-detect and AE priority
    // entries are left to the template.
    bool minimalRequestDefaults = false;
    // What the camera advertises; the bounds above may be widened by the
    // lens profile's extended exposure (extendedExposure).
    int32_t advertisedSensitivityMax = 0;
    int64_t advertisedExposureTimeMaxNs = 0;
    bool extendedExposure = false;
    int32_t priorityAeTargetFpsMin = 0;
    int32_t priorityAeTargetFpsMax = 0;
    std::vector<std::array<int32_t, 2>> aeTargetFpsRanges;
    // Highest rate above 30 fps the RAW stream's size has a sensor mode for (SensorModeFpsPolicy.h);
    // aeTargetFpsRanges then holds no range past it. 0 = no limit.
    int32_t sensorModeFpsCeiling = 0;
    // Why the ceiling is that number, for CAMERA_CONTROL_CAPS: the table entry behind it, the mode
    // a request key holds the sensor in, the stream and kept rows, the parsed table. Empty when the
    // policy never ran (other device, opted out, no vendor table).
    std::string sensorModeFpsDetail;

    int32_t evMinSteps = 0;
    int32_t evMaxSteps = 0;
    int32_t evStepNumerator = 0;
    int32_t evStepDenominator = 1;

    bool manualExposureSupported = false;
    bool shutterPrioritySupported = false;
    bool isoPrioritySupported = false;
    // The HAL's own priority modes (the two above may also be rawr AE's).
    bool halShutterPrioritySupported = false;
    bool halIsoPrioritySupported = false;
    // The HAL advertises any AE priority mode. Requests then always write the
    // priority tag (OFF when unused) so a reused request never keeps a stale
    // S/I value after priority is hidden by preference or debug override.
    bool aePriorityTagAvailable = false;
    // Raw NDK antibanding modes from ACAMERA_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES.
    // Values mirror ACAMERA_CONTROL_AE_ANTIBANDING_MODE_* (OFF=0, 50HZ=1, 60HZ=2, AUTO=3).
    // All four when the tag is missing (most HALs accept them).
    std::vector<uint8_t> supportedAntibandingModes;
    // Raw NDK AWB mode values from ACAMERA_CONTROL_AWB_AVAILABLE_MODES.
    // Empty when the tag is missing (assume Auto only).
    std::vector<uint8_t> supportedAwbModes;
    // True when manual temp/tint gains may be used (implied by the
    // MANUAL_SENSOR capability; FULL devices always include TRANSFORM_MATRIX).
    bool manualGainsSupported = false;
    // Static device color calibration for the AUTO/preset WB display readout.
    // The generic slider gains model is not calibrated to any sensor (its
    // cool-end red gain peaks near 1.26 while this HAL reports ~2.5 for an
    // ~8K scene), so the gains inverse pins at the 10K corner and stops
    // tracking. The snapshot display estimate instead solves CCT from the
    // HAL neutral through this calibration, matching dedicated camera apps.
    // Empty/invalid when the tags are missing: the display falls back to
    // the uncalibrated gains inverse.
    metadata::StaticColorCalibration wbDisplayCalibration{};
    bool tapAfSupported = false;
    // The lens advertises CONTINUOUS_VIDEO: video mode uses it instead of
    // CONTINUOUS_PICTURE, whose fast sweeps show as hunting in a recording.
    bool continuousVideoAfSupported = false;
    // A tap's focus holds until the next tap instead of returning to continuous
    // AF after a dwell: on vivo-gated routes the AUTO -> continuous switch in a
    // dim scene crashes the X300 Ultra camera provider (vivo's camera never
    // makes it either).
    bool tapAfHoldsUntilNextTap = false;
    // Requests without a tap region keep the template's own AF/AE regions (CameraWorkarounds::keepTemplateRegions).
    bool keepTemplateRegions = false;
    // No request clears an entry the template set (CameraWorkarounds::keepTemplateEntries).
    bool keepTemplateEntries = false;
    // Continuous AF follows the first detected face. Off on vivo-gated routes:
    // moving or clearing the region there crashes the same AF publisher.
    bool faceAfSteering = true;
    // Stills save DNG only: a JPEG develop of a 200 MP full-size still
    // doesn't fit in memory.
    bool dngOnly = false;
    // Rawr 17U fork: the lens streams a wide RAW (16:9, e.g. the 17U's Front DAG at 4096x2304), so its Full photo is
    // wide too and the capture screen frames it like a 16:9 photo (full width) instead of inside the 3:4 box.
    bool wideRaw = false;
    // The lens's session never delivered a frame and recovery gave up; the
    // camera is stopped until a lens or profile switch.
    bool lensUnavailable = false;
    // Why the last lens profile the app sent was refused; the previous profile stays in force. Empty when none.
    std::string profileError;
    bool manualFocusSupported = false;
    // True when the HAL advertises STATISTICS face detection (FULL preferred,
    // SIMPLE accepted). Powers the face boxes + face-steered continuous AF.
    bool faceDetectSupported = false;
    bool faceDetectFullMode = false;
    bool focusDistanceReadoutTrustworthy = false;
    bool oisSupported = false;
    float minimumFocusDistance = 0.0f;
    // LENS_INFO_HYPERFOCAL_DISTANCE in diopters; 0 when unreported.
    float hyperfocalDistance = 0.0f;
    int32_t maxAfRegions = 0;
    int32_t maxAeRegions = 0;
};

struct CameraControlState {
    CameraControlCapabilities capabilities;
    ExposureControlMode exposureMode = ExposureControlMode::Auto;
    // Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5): 0 off, 1 auto, 2 on (stills: the camera's AE runs its flash modes and meters with a
    // pre-flash; M fires FLASH_MODE_SINGLE on the still), 3 torch (video).
    uint8_t flashMode = 0;
    // Auto / On run the camera's flash AE only from the press to the still (Dec 5 test: with it on the repeating
    // request the 0.5x and 3x viewfinders hunted).
    int32_t flashTorchLevel = 0;
    bool flashSequence = false;
    FocusControlMode focusMode = FocusControlMode::Continuous;
    bool tapAfActive = false;
    // A continuous-AF tap past its dwell whose area AF still follows (faces do not take it over).
    bool tapKept = false;
    uint64_t focusRequestId = 0;
    bool spotAeActive = false;
    // Snapshot projection of native cadence/angle intent, copied under the
    // controller mutex alongside requested/applied camera state.
    bool videoMode = false;
    int videoPreviewFps = 30;
    // Long exposure (ViewfinderExposure.h): the capture's shutter when it is
    // longer than the viewfinder runs (0 = none); the one in flight and when
    // the sensor started it (CLOCK_MONOTONIC ms; 0 submitted, -1 none); and
    // whether the last one was honored (-1 none yet, 0 shortened, 1 honored).
    int64_t deferredCaptureExposureNs = 0;
    // Its ISO on the CaptureResult (reported) scale, like the applied readout.
    int32_t deferredCaptureReportedSensitivity = 0;
    int64_t longExposureNs = 0;
    int64_t longExposureStartMs = -1;
    // Predicted hold the ring fills over (queue estimate + exposure +
    // readout, CLOCK_MONOTONIC ms); corrected to the true total once the
    // sensor timestamp is known.
    int64_t longExposureTotalMs = 0;
    uint64_t fullSizeCaptureSerial = 0;
    int64_t fullSizeLastExposureTimestamp = 0;
    bool fullSizeExposurePending = false;
    int lastLongExposureHonored = -1;
    std::optional<double> requestedShutterAngleDegrees;
    std::vector<ShutterAngleChoice> shutterAngleChoices;
    WhiteBalanceControlMode whiteBalanceMode = WhiteBalanceControlMode::Auto;
    // ManualTempTint request coordinates. Kelvin in [2000, 10000], tint in
    // [-50, 50] (green-magenta axis, 0 neutral). Gains are derived at request
    // time; the RAW bytes are never touched (DNG carries AsShotNeutral only).
    int32_t requestedWhiteBalanceTemperatureK = 5200;
    int32_t requestedWhiteBalanceTint = 0;
    // Last HAL COLOR_CORRECTION_TRANSFORM result, seeding the manual-gains
    // request so switching AUTO->MANUAL keeps the current color rendering and
    // only moves the white point. Updated from repeating-request results while
    // not in manual (frozen for the manual session). Per the Camera2 docs,
    // switching to TRANSFORM_MATRIX with the HAL-provided gains + transform
    // reproduces the previous white point; slider moves then apply relative
    // ratios on top (see manualWhiteBalanceEntryGains).
    std::array<float, 9> manualWhiteBalanceTransformSeed{1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool hasManualWhiteBalanceTransformSeed = false;
    // Rawr 17U fork: results seen while Manual WB falls back to the camera's AWB for want of a seed
    // (observeWhiteBalanceResult seeds from them only once the AWB has settled).
    uint32_t manualWbFallbackFrames = 0;
    // Manual-gains entry baseline for relative white-point shifts. Captured
    // once on AUTO/preset->MANUAL from the live HAL AWB gains (raw RGGB),
    // with manualWhiteBalanceEntryTempK/Tint holding the neutral temp/tint
    // estimate they correspond to. Slider rendering is per-channel
    // entry x forward(requested)/forward(entry), so the first manual frame
    // matches the preset/auto it came from exactly and moving sliders back
    // restores it. Frozen for the manual session; refreshed on next entry.
    std::array<float, 4> manualWhiteBalanceEntryGains{1, 1, 1, 1};
    bool hasManualWhiteBalanceEntryGains = false;
    int32_t manualWhiteBalanceEntryTempK = 5200;
    int32_t manualWhiteBalanceEntryTint = 0;
    // Last HAL AWB gains (RGGB) observed while not in manual-gains mode.
    // Copied per CaptureResult (4-float copy, negligible); used only to seed
    // AUTO->MANUAL temp/tint so sliders begin at the current neutral state.
    // No per-frame estimation runs here — inversion happens once on manual
    // entry and in the 10 Hz snapshot serialization at most.
    std::array<float, 4> lastHalAwbGains{1, 1, 1, 1};
    bool hasLastHalAwbGains = false;
    // Last HAL neutral color point (sensor RGB, 1/gains) observed while not
    // in manual-gains mode. Feeds the calibrated display estimate
    // (neutral + wbDisplayCalibration -> CCT/tint); frozen in manual like
    // the gains above so our own echoed rendering can't overwrite the seed.
    std::array<float, 3> lastHalNeutral{1, 1, 1};
    bool hasLastHalNeutral = false;
    // Native display/entry estimate: calibrated when possible, gains inverse otherwise.
    // Published at UI snapshot cadence, never calculated on the per-frame callback.
    int32_t autoWbTemperatureK = 5200;
    int32_t autoWbTint = 0;
    bool hasAutoWbEstimate = false;
    bool autoWbEstimateCalibrated = false;
    // Acknowledges accepted and rejected UI commands, including slider gestures.
    int64_t whiteBalanceRequestId = 0;

    int64_t requestedExposureTimeNs = 0;
    int32_t requestedSensitivity = 0;
    int32_t requestedEvSteps = 0;
    // HDR+ Bracketed highlight headroom (<= 0 steps), added to the user's EV
    // compensation in Auto exposure so the ZSL burst protects highlights; the
    // viewfinder and stills lift it back. Previous value kept while frames
    // from before a change are still arriving.
    int32_t hdrHeadroomSteps = 0;
    int32_t previousHdrHeadroomSteps = 0;
    // Rawr 17U fork: adaptive LOFIC exposure (>= 0 steps), added to the EV compensation in Auto exposure on the
    // LOFIC lens while its Short keeps highlight headroom; the viewfinder darkens it back.
    int32_t loficBiasSteps = 0;
    // rawr auto exposure (opt-in): in Auto mode the app solves shutter + ISO
    // (color/RawrAutoExposure.h) and the repeating request runs AE OFF with
    // this pair, in the request ISO coordinate.
    bool rawrAeActive = false;
    int64_t rawrAeExposureTimeNs = 0;
    int32_t rawrAeSensitivity = 0;
    // Requested AE antibanding mode (NDK values OFF=0, 50HZ=1, 60HZ=2, AUTO=3).
    uint8_t requestedAntibandingMode = 3;
    float requestedManualFocusNormalized = 1.0f;
    bool oisEnabled = true;
    // Auto-AE FPS floor for all Auto modes (5..30, default 15).
    // 30 == no override (template default). <30 writes
    // AE_TARGET_FPS_RANGE [floor, max] so the HAL can prefer longer
    // exposure over post-raw digital boost in low light.
    int32_t autoMinFps = 15;
    // A fixed recording cadence overrides the ordinary Auto exposure floor.
    // Zero restores the still/viewfinder request policy.
    int32_t recordingFps = 0;

    std::optional<int64_t> appliedExposureTimeNs;
    std::optional<int32_t> appliedSensitivity;
    std::optional<int32_t> appliedEvSteps;
    std::optional<uint8_t> afState;
    std::optional<float> appliedFocusDistance;
    uint64_t focusEpoch = 0;
    uint64_t focusObservedEpoch = 0;
    uint64_t focusTimestampNs = 0;
    uint64_t focusTriggerTimestampNs = 0;
    int64_t focusObservedAtMs = 0;
    std::optional<uint8_t> appliedAfMode;
    std::optional<uint8_t> lensState;
    // Populated only in a still request snapshot, never in live preview controls.
    std::optional<float> stillFocusDistance;
    // Live preview only. Right after a single full-size still in continuous AF, the
    // viewfinder holds the lens at the pre-still distance (diopters) for a few frames: a remosaic still
    // switches the sensor mode and the HAL resets the lens, so continuous AF hunted from infinity.
    std::optional<float> viewfinderFocusHold;
    // X14U (Nov 29): AF-L held by distance (diopters). On the combined camera 0 (1x DCG / other apertures, 0.5x) the
    // Xiaomi driver lets go of AF_MODE_AUTO after ~3-4 s and refocuses; once the lock has focused, the lens is held
    // with AF off at the distance it reported. Cleared by a new tap or a focus mode change (invalidateFocus).
    std::optional<float> afLockHoldDiopters;
    // Camera2 CONTROL_POST_RAW_SENSITIVITY_BOOST result (100 == 1x).
    // Copied per repeating CaptureResult alongside appliedSensitivity so the
    // monitor can show the boost multiplier; null before the first result.
    std::optional<int32_t> appliedPostRawSensitivityBoost;
    // Sensor-reported frame rate: 1e9 / SENSOR_FRAME_DURATION result when the
    // HAL mirrors it, else the AE_TARGET_FPS_RANGE result upper bound.
    std::optional<double> appliedRawFps;
    // Measured viewfinder rate: EMA of SENSOR_TIMESTAMP deltas at full frame
    // rate, sampled by the 10 Hz UI snapshot. Null until enough frames arrive.
    std::optional<double> measuredViewfinderFps;
    // Latest face detections (strongest first). Updated from every repeating
    // CaptureResult while face detection is enabled; empty when unsupported,
    // disabled, or no faces in frame. Sensor-normalized; SessionEngine converts
    // to display coordinates for the UI snapshot.
    std::vector<FaceDetection> faceDetections;
};

}  // namespace rawrcam::camera
