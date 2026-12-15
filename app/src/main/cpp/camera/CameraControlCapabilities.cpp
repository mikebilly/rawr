#include "camera/CameraControlCapabilities.h"

#include <camera/NdkCameraMetadataTags.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>

#include "camera/Camera2PriorityCompat.h"
#include "camera/CameraAePriority.h"
#include "camera/CameraMetadataTags.h"
#include "camera/SensorModeFpsPolicy.h"

namespace rawrcam::camera {
namespace {

std::optional<ACameraMetadata_const_entry> entry(const ACameraMetadata* metadata, uint32_t tag) {
    if (!metadata) return std::nullopt;
    ACameraMetadata_const_entry value{};
    if (ACameraMetadata_getConstEntry(metadata, tag, &value) != ACAMERA_OK) return std::nullopt;
    return value;
}

bool containsU8(const std::optional<ACameraMetadata_const_entry>& e, uint8_t value) {
    if (!e || !e->data.u8) return false;
    for (uint32_t i = 0; i < e->count; ++i) {
        if (e->data.u8[i] == value) return true;
    }
    return false;
}

// `adb shell setprop debug.rawr.disable_ae_priority 1|ss|iso` hides the HAL's
// AE priority modes (both, shutter, ISO) to exercise the no-priority fallback
// on a device that has them. Read on camera open.
std::string disabledAePriority() {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get("debug.rawr.disable_ae_priority", value);
    return value;
}

void readWbMatrix(const ACameraMetadata* characteristics, uint32_t tag,
                  rawrcam::metadata::Matrix3x3& out) {
    const auto e = entry(characteristics, tag);
    if (!e || !e->data.r || e->count < 9) return;
    for (size_t i = 0; i < 9; ++i) {
        const auto& r = e->data.r[i];
        if (r.denominator == 0) return;
        out.rowMajor[i] = static_cast<float>(r.numerator) / static_cast<float>(r.denominator);
    }
    out.valid = true;
}

int32_t readIlluminant(const ACameraMetadata* characteristics, uint32_t tag) {
    const auto e = entry(characteristics, tag);
    if (!e || e->count == 0) return -1;
    return e->data.u8 ? static_cast<int32_t>(e->data.u8[0]) : -1;
}

}  // namespace

CameraControlState readInitialCameraControlState(const ACameraMetadata* characteristics, const LensRoute& route,
                                                 uint64_t generation) {
    CameraControlState state{};
    state.capabilities.generation = generation;
    state.capabilities.cameraId = route.cameraId;
    state.capabilities.lensId = route.lensId;
    state.capabilities.rawWidth = static_cast<int32_t>(route.stream.width);
    state.capabilities.rawHeight = static_cast<int32_t>(route.stream.height);
    {
        const uint64_t dropX = uint64_t(route.cropLeft) + route.cropRight;
        const uint64_t dropY = uint64_t(route.cropTop) + route.cropBottom;
        const bool crop = (dropX || dropY) && dropX < route.stream.width && dropY < route.stream.height;
        state.capabilities.keptWidth = static_cast<int32_t>(crop ? route.stream.width - dropX : route.stream.width);
        state.capabilities.keptHeight = static_cast<int32_t>(crop ? route.stream.height - dropY : route.stream.height);
        const uint64_t hiX = uint64_t(std::max(route.cropLeft, route.highFpsCropLeft)) +
                             std::max(route.cropRight, route.highFpsCropRight);
        const uint64_t hiY = uint64_t(std::max(route.cropTop, route.highFpsCropTop)) +
                             std::max(route.cropBottom, route.highFpsCropBottom);
        const bool hiCrop = (hiX || hiY) && hiX < route.stream.width && hiY < route.stream.height;
        state.capabilities.keptWidthHighFps =
            static_cast<int32_t>(hiCrop ? route.stream.width - hiX : route.stream.width);
        state.capabilities.keptHeightHighFps =
            static_cast<int32_t>(hiCrop ? route.stream.height - hiY : route.stream.height);
        state.capabilities.keptRowsEnd =
            static_cast<int32_t>(route.stream.height - std::min<uint32_t>(route.stream.height, route.cropBottom));
        state.capabilities.keptRowsEndHighFps = static_cast<int32_t>(
            route.stream.height -
            std::min<uint32_t>(route.stream.height, std::max(route.cropBottom, route.highFpsCropBottom)));
    }

    if (const auto e = entry(characteristics, ACAMERA_SENSOR_INFO_SENSITIVITY_RANGE);
        e && e->data.i32 && e->count >= 2) {
        state.capabilities.sensitivityMin = e->data.i32[0];
        state.capabilities.sensitivityMax = e->data.i32[1];
    }
    if (const auto e = entry(characteristics, ACAMERA_SENSOR_INFO_EXPOSURE_TIME_RANGE);
        e && e->data.i64 && e->count >= 2) {
        state.capabilities.exposureTimeMinNs = e->data.i64[0];
        state.capabilities.exposureTimeMaxNs = e->data.i64[1];
    }
    if (const auto e = entry(characteristics, ACAMERA_SENSOR_INFO_MAX_FRAME_DURATION);
        e && e->data.i64 && e->count >= 1) {
        state.capabilities.maxFrameDurationNs = e->data.i64[0];
    }
    auto& caps = state.capabilities;
    caps.advertisedSensitivityMax = caps.sensitivityMax;
    caps.advertisedExposureTimeMaxNs = caps.exposureTimeMaxNs;
    // Lens profile opt-in: request past the advertised bounds.
    if (route.exposure.extended && caps.sensitivityMax > 0 && caps.exposureTimeMaxNs > 0) {
        caps.extendedExposure = true;
        // Rawr 17U fork: a "Highest ISO" below the advertised one still caps it (NIGHT turns the extended shutter on
        // for every lens; a dual-gain mode's lower ISO ceiling must stay).
        if (route.exposure.isoMax > 0 && route.exposure.isoMax < caps.sensitivityMax &&
            route.exposure.isoMax >= caps.sensitivityMin)
            caps.sensitivityMax = route.exposure.isoMax;
        else
            caps.sensitivityMax = std::max(caps.sensitivityMax, std::min(route.exposure.isoMax, kExtendedIsoMax));
        caps.exposureTimeMaxNs =
            std::max(caps.exposureTimeMaxNs, std::min(route.exposure.shutterMaxNs, kExtendedShutterMaxNs));
        caps.maxFrameDurationNs = std::max(caps.maxFrameDurationNs, caps.exposureTimeMaxNs);
    } else if (route.exposure.isoMax > 0 && caps.sensitivityMax > route.exposure.isoMax &&
               route.exposure.isoMax >= caps.sensitivityMin) {
        // Without the extended opt-in, "Highest ISO" caps the range instead: dual-gain modes (17U DCG/DSG/DAG)
        // advertise the sensor's full ISO but their gain stops lower, and a lock above it is never honoured.
        caps.sensitivityMax = route.exposure.isoMax;
    }

    // Fixed rates above 30 fps need a sensor mode at the RAW stream's own size (SensorModeFpsPolicy.h).
    // The ranges past the ceiling are left out, so neither the viewfinder nor a recording asks for them.
    {
        char device[PROP_VALUE_MAX]{};
        char setting[PROP_VALUE_MAX]{};
        __system_property_get("ro.product.device", device);
        __system_property_get("debug.rawr.sensor_mode_fps", setting);
        bool applied = sensorModeFpsCeilingAllowed(device, setting[0]);
        // The diagnosis is collected wherever the vendor table is exposed, applied or not: a lens held in
        // a 30 fps mode has to name that entry even on a device the ceiling has not been validated on.
        const auto tag =
            resolveMetadataTagByNameCompat(characteristics, route.cameraId.c_str(), kQuicSensorModeTableKey, nullptr);
        const auto table = tag ? entry(characteristics, *tag) : std::nullopt;
        if (table && table->type == ACAMERA_TYPE_INT32 && table->data.i32) {
            // A profile key that holds the sensor in one mode on the session or every request.
            std::optional<int32_t> forcedMode;
            for (const auto& key : route.vendorKeys) {
                if (key.enabled && key.tag == kQuicCurrentModeKey && !key.values.empty() &&
                    key.scope != CameraKeySetting::Scope::Still && key.scope != CameraKeySetting::Scope::Decision)
                    forcedMode = static_cast<int32_t>(key.values.front());
            }
            const auto keptRowsEnd = static_cast<int32_t>(
                route.stream.height - std::min(route.stream.height, std::max(route.cropBottom, route.highFpsCropBottom)));
            const auto modes = parseQuicSensorModeTable(table->data.i32, table->count);
            const auto decision = sensorModeFpsDecision(modes, caps.rawWidth, caps.rawHeight, keptRowsEnd, forcedMode);
            // Rawr 17U fork: a lens held in one mode gets that mode's ceiling on the 17 Ultra too (SensorModeFpsPolicy.h).
            if (decision.reason == SensorModeFpsReason::kForcedMode &&
                sensorModeForcedFpsCeilingAllowed(device, setting[0]))
                applied = true;
            if (applied) caps.sensorModeFpsCeiling = decision.ceiling;
            // Name the cause next to the number: which table entry the ceiling comes from, which mode the
            // lens holds the sensor in, and the whole table so the index can be read back.
            std::ostringstream detail;
            detail << "applied=" << (applied ? "yes" : "no") << " ceiling=" << decision.ceiling << " mode="
                   << decision.modeIndex << (decision.reason == SensorModeFpsReason::kForcedMode ? "(forced)" : "");
            if (decision.modeIndex >= 0 && static_cast<size_t>(decision.modeIndex) < modes.size()) {
                const auto& served = modes[static_cast<size_t>(decision.modeIndex)];
                detail << " spec=" << served.width << 'x' << served.height << '@' << served.fps;
            }
            detail << " reason=" << sensorModeFpsReasonName(decision.reason) << " stream=" << route.stream.width << 'x'
                   << route.stream.height << " keptRowsEnd=" << keptRowsEnd << " forcedMode="
                   << (forcedMode ? std::to_string(*forcedMode) : std::string("-"))
                   << " table=" << (modes.empty() ? std::string("unparsed") : describeSensorModeTable(modes));
            caps.sensorModeFpsDetail = detail.str();
        }
    }

    // Pick the broadest advertised normal-AE FPS range for Camera2 priority
    // modes. TEMPLATE_PREVIEW commonly defaults to 30/30; that silently caps
    // shutter-priority exposure near 1/30 even though the new priority mode
    // promises application ownership of SENSOR_EXPOSURE_TIME. Prefer a range
    // whose upper bound is <=30 fps (normal preview), then the fastest upper
    // bound, then the smallest lower bound for long priority exposures. The
    // upper bound comes first: a HAL listing [10,10] beside [15,30] (MT6789)
    // otherwise pins the viewfinder at 10 fps.
    if (const auto e = entry(characteristics, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        e && e->data.i32 && e->count >= 2) {
        bool havePreferred = false;
        int32_t bestMin = 0;
        int32_t bestMax = 0;
        for (uint32_t i = 0; i + 1 < e->count; i += 2) {
            const int32_t lo = e->data.i32[i];
            const int32_t hi = e->data.i32[i + 1];
            if (lo <= 0 || hi < lo) continue;
            if (caps.sensorModeFpsCeiling > 0 && hi > caps.sensorModeFpsCeiling) continue;
            state.capabilities.aeTargetFpsRanges.push_back({lo, hi});
            const bool preferred = hi <= 30;
            if (bestMin == 0 || (preferred && !havePreferred) ||
                (preferred == havePreferred && (hi > bestMax || (hi == bestMax && lo < bestMin)))) {
                havePreferred = preferred;
                bestMin = lo;
                bestMax = hi;
            }
        }
        state.capabilities.priorityAeTargetFpsMin = bestMin;
        state.capabilities.priorityAeTargetFpsMax = bestMax;
    }
    if (const auto e = entry(characteristics, ACAMERA_CONTROL_AE_COMPENSATION_RANGE);
        e && e->data.i32 && e->count >= 2) {
        state.capabilities.evMinSteps = e->data.i32[0];
        state.capabilities.evMaxSteps = e->data.i32[1];
    }
    if (const auto e = entry(characteristics, ACAMERA_CONTROL_AE_COMPENSATION_STEP); e && e->data.r && e->count >= 1) {
        state.capabilities.evStepNumerator = e->data.r[0].numerator;
        state.capabilities.evStepDenominator = std::max(1, e->data.r[0].denominator);
    }

    // AE antibanding modes. Missing tag implies the full set (OFF/50/60/AUTO);
    // per the Camera2 docs AUTO is default when available, else 50/60.
    if (const auto e = entry(characteristics, ACAMERA_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES);
        e && e->data.u8 && e->count >= 1) {
        for (uint32_t i = 0; i < e->count; ++i) {
            const uint8_t mode = e->data.u8[i];
            if (mode <= 3 && std::find(state.capabilities.supportedAntibandingModes.begin(),
                                       state.capabilities.supportedAntibandingModes.end(),
                                       mode) == state.capabilities.supportedAntibandingModes.end()) {
                state.capabilities.supportedAntibandingModes.push_back(mode);
            }
        }
    }
    if (state.capabilities.supportedAntibandingModes.empty()) {
        state.capabilities.supportedAntibandingModes = {0, 1, 2, 3};
    }

    const auto requestCaps = entry(characteristics, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES);
    state.capabilities.manualExposureSupported =
        containsU8(requestCaps, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_MANUAL_SENSOR);

    const auto aePriorityModes = entry(characteristics, camera2_priority::kAeAvailablePriorityModesTag);
    state.capabilities.shutterPrioritySupported =
        containsU8(aePriorityModes, camera2_priority::kSensorExposureTimePriority);
    state.capabilities.isoPrioritySupported = containsU8(aePriorityModes, camera2_priority::kSensorSensitivityPriority);
    state.capabilities.aePriorityTagAvailable =
        state.capabilities.shutterPrioritySupported || state.capabilities.isoPrioritySupported;
    if (const auto disabled = disabledAePriority(); !disabled.empty()) {
        if (disabled != "iso") state.capabilities.shutterPrioritySupported = false;
        if (disabled != "ss") state.capabilities.isoPrioritySupported = false;
    }

    // White balance: gate presets on AWB_AVAILABLE_MODES and manual gains on
    // COLOR_CORRECTION TRANSFORM_MATRIX. Missing tags fall back to Auto-only /
    // manual-supported (a RAW-capable device without the tag is still expected
    // to honor TRANSFORM_MATRIX; the request echo + result validation confirm).
    if (const auto e = entry(characteristics, ACAMERA_CONTROL_AWB_AVAILABLE_MODES);
        e && e->data.u8 && e->count >= 1) {
        for (uint32_t i = 0; i < e->count; ++i) {
            const uint8_t mode = e->data.u8[i];
            if ((mode >= 1 && mode <= 8) &&
                std::find(state.capabilities.supportedAwbModes.begin(),
                          state.capabilities.supportedAwbModes.end(),
                          mode) == state.capabilities.supportedAwbModes.end()) {
                state.capabilities.supportedAwbModes.push_back(mode);
            }
        }
    }
    if (state.capabilities.supportedAwbModes.empty()) {
        state.capabilities.supportedAwbModes.push_back(ACAMERA_CONTROL_AWB_MODE_AUTO);
    }
    // The NDK exposes no COLOR_CORRECTION available-modes tag; TRANSFORM_MATRIX
    // (FULL devices always include it) is implied by the MANUAL_SENSOR
    // capability this RAW pipeline already requires for manual exposure. The
    // request echo and result gains confirm at runtime.
    state.capabilities.manualGainsSupported = state.capabilities.manualExposureSupported;

    if (const auto e = entry(characteristics, ACAMERA_CONTROL_MAX_REGIONS); e && e->data.i32 && e->count >= 3) {
        state.capabilities.maxAeRegions = e->data.i32[0];
        state.capabilities.maxAfRegions = e->data.i32[2];
    }

    const auto afModes = entry(characteristics, ACAMERA_CONTROL_AF_AVAILABLE_MODES);
    const bool hasAutoAf = containsU8(afModes, ACAMERA_CONTROL_AF_MODE_AUTO) ||
                           containsU8(afModes, ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    state.capabilities.tapAfSupported = state.capabilities.maxAfRegions > 0 && hasAutoAf;
    state.capabilities.continuousVideoAfSupported =
        containsU8(afModes, ACAMERA_CONTROL_AF_MODE_CONTINUOUS_VIDEO);

    // Face detection for face-priority AF. FULL carries scores; SIMPLE only
    // rectangles. Either is usable (SIMPLE faces steer with equal weight).
    const auto faceModes = entry(characteristics, ACAMERA_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES);
    state.capabilities.faceDetectFullMode = containsU8(faceModes, ACAMERA_STATISTICS_FACE_DETECT_MODE_FULL);
    const bool faceSimple = containsU8(faceModes, ACAMERA_STATISTICS_FACE_DETECT_MODE_SIMPLE);
    // Rawr 17U fork, Dec 15: `adb shell setprop debug.rawr.face_detect 0` leaves face detection off (a test of what
    // wakes the 17U provider's scene segmentation, which crashed closing one camera beside another).
    char faceProp[PROP_VALUE_MAX] = {};
    const bool facesOff = __system_property_get("debug.rawr.face_detect", faceProp) > 0 && faceProp[0] == '0';
    state.capabilities.faceDetectSupported = (state.capabilities.faceDetectFullMode || faceSimple) && !facesOff;

    float minimumFocusDistance = 0.0f;
    if (const auto e = entry(characteristics, ACAMERA_LENS_INFO_MINIMUM_FOCUS_DISTANCE);
        e && e->data.f && e->count >= 1) {
        minimumFocusDistance = e->data.f[0];
    }
    state.capabilities.minimumFocusDistance = std::max(0.0f, minimumFocusDistance);
    state.capabilities.manualFocusSupported =
        minimumFocusDistance > 0.0f && containsU8(afModes, ACAMERA_CONTROL_AF_MODE_OFF);
    state.capabilities.hyperfocalDistance = 0.0f;
    if (const auto e = entry(characteristics, ACAMERA_LENS_INFO_HYPERFOCAL_DISTANCE);
        e && e->data.f && e->count >= 1 && std::isfinite(e->data.f[0])) {
        state.capabilities.hyperfocalDistance = std::clamp(e->data.f[0], 0.0f, state.capabilities.minimumFocusDistance);
    }

    if (const auto e = entry(characteristics, ACAMERA_LENS_INFO_FOCUS_DISTANCE_CALIBRATION);
        e && e->data.u8 && e->count >= 1) {
        state.capabilities.focusDistanceReadoutTrustworthy =
            e->data.u8[0] != ACAMERA_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED;
    }

    state.capabilities.oisSupported =
        containsU8(entry(characteristics, ACAMERA_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION),
                   ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_ON);

    // Static color calibration for the calibrated AUTO WB display readout
    // (neutral -> CCT through the device matrices). Absent tags leave the
    // calibration invalid and the UI falls back to the gains inverse.
    auto& wbCal = state.capabilities.wbDisplayCalibration;
    wbCal.referenceIlluminant1 = readIlluminant(characteristics, ACAMERA_SENSOR_REFERENCE_ILLUMINANT1);
    wbCal.referenceIlluminant2 = readIlluminant(characteristics, ACAMERA_SENSOR_REFERENCE_ILLUMINANT2);
    readWbMatrix(characteristics, ACAMERA_SENSOR_COLOR_TRANSFORM1, wbCal.colorTransform1);
    readWbMatrix(characteristics, ACAMERA_SENSOR_COLOR_TRANSFORM2, wbCal.colorTransform2);
    readWbMatrix(characteristics, ACAMERA_SENSOR_CALIBRATION_TRANSFORM1, wbCal.calibrationTransform1);
    readWbMatrix(characteristics, ACAMERA_SENSOR_CALIBRATION_TRANSFORM2, wbCal.calibrationTransform2);
    readWbMatrix(characteristics, ACAMERA_SENSOR_FORWARD_MATRIX1, wbCal.forwardMatrix1);
    readWbMatrix(characteristics, ACAMERA_SENSOR_FORWARD_MATRIX2, wbCal.forwardMatrix2);

    state.exposureMode = ExposureControlMode::Auto;
    state.focusMode = FocusControlMode::Continuous;
    state.requestedSensitivity =
        std::clamp(100, state.capabilities.sensitivityMin,
                   std::max(state.capabilities.sensitivityMin, state.capabilities.sensitivityMax));
    constexpr int64_t kTenMillisecondsNs = 10000000LL;
    state.requestedExposureTimeNs =
        std::clamp(kTenMillisecondsNs, state.capabilities.exposureTimeMinNs,
                   std::max(state.capabilities.exposureTimeMinNs, state.capabilities.exposureTimeMaxNs));
    state.requestedEvSteps = std::clamp(0, state.capabilities.evMinSteps, state.capabilities.evMaxSteps);
    state.requestedManualFocusNormalized = 1.0f;
    state.autoMinFps = 15;
    return state;
}

std::string describeCameraControlCapabilities(const CameraControlState& state) {
    const auto& c = state.capabilities;
    std::ostringstream out;
    out << "CAMERA_CONTROL_CAPS cameraId=" << c.cameraId << " generation=" << c.generation
        << " isoRange=" << c.sensitivityMin << ".." << c.sensitivityMax << " exposureNsRange=" << c.exposureTimeMinNs
        << ".." << c.exposureTimeMaxNs << " priorityAeFps=" << c.priorityAeTargetFpsMin << ".."
        << c.priorityAeTargetFpsMax << " raw=" << c.rawWidth << 'x' << c.rawHeight
        << " sensorModeFpsCeiling=" << c.sensorModeFpsCeiling;
    if (!c.sensorModeFpsDetail.empty()) out << " sensorModeFps=" << c.sensorModeFpsDetail;
    out << " evSteps=" << c.evMinSteps << ".." << c.evMaxSteps
        << " evStep=" << c.evStepNumerator << '/' << c.evStepDenominator
         << " manualExposure=" << c.manualExposureSupported << " shutterPriority=" << c.shutterPrioritySupported
         << " isoPriority=" << c.isoPrioritySupported << " tapAf=" << c.tapAfSupported
         << " faceDetect=" << c.faceDetectSupported << (c.faceDetectFullMode ? "(full)" : "(simple)")
          << " manualFocus=" << c.manualFocusSupported << " focusCalibrated=" << c.focusDistanceReadoutTrustworthy
         << " ois=" << c.oisSupported << " awbModes=[";
    for (size_t i = 0; i < c.supportedAwbModes.size(); ++i) {
        if (i) out << ',';
        out << static_cast<int>(c.supportedAwbModes[i]);
    }
    out << "] manualGains=" << c.manualGainsSupported;
    return out.str();
}

}  // namespace rawrcam::camera
