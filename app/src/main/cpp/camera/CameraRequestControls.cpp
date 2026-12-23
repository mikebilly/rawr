#include <sys/system_properties.h>
#include "camera/CameraRequestControls.h"

#include <camera/NdkCameraMetadataTags.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "camera/Camera2PriorityCompat.h"
#include "camera/CameraAePriority.h"
#include "camera/CameraWorkarounds.h"
#include "camera/CameraRequestCadence.h"
#include "camera/StillFocus.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"
#include "camera/ViewfinderExposure.h"
#include "camera/WhiteBalanceMath.h"
#include "color/WbDisplayEstimate.h"

namespace rawrcam::camera {
namespace {

float clampGain(float value) { return std::clamp(value, 1.0f, 4.0f); }

bool awbModeAdvertised(const CameraControlState& state, uint8_t awb) {
    const auto& modes = state.capabilities.supportedAwbModes;
    return std::find(modes.begin(), modes.end(), awb) != modes.end();
}

}  // namespace

void applyPreviewRequestDefaults(CameraRequest* request, const metadata::CameraContextMetadata& context,
                                 bool minimal) {
    if (!request) return;
    const uint8_t shadingMap = context.lensShadingMapWidth >= 2 && context.lensShadingMapHeight >= 2
                                   ? ACAMERA_STATISTICS_LENS_SHADING_MAP_MODE_ON
                                   : ACAMERA_STATISTICS_LENS_SHADING_MAP_MODE_OFF;
    const uint8_t distortion = ACAMERA_DISTORTION_CORRECTION_MODE_OFF;
    const uint8_t hotPixel = ACAMERA_HOT_PIXEL_MODE_OFF;
    const uint8_t hotPixelMap = ACAMERA_STATISTICS_HOT_PIXEL_MAP_MODE_ON;
    // Keep metadata enabled for every RAW frame without request swaps during bursts.
    (void)request->setU8(ACAMERA_STATISTICS_LENS_SHADING_MAP_MODE, 1, &shadingMap);
    if (minimal) return;
    (void)request->setU8(ACAMERA_DISTORTION_CORRECTION_MODE, 1, &distortion);
    (void)request->setU8(ACAMERA_HOT_PIXEL_MODE, 1, &hotPixel);
    (void)request->setU8(ACAMERA_STATISTICS_HOT_PIXEL_MAP_MODE, 1, &hotPixelMap);
}

CameraSessionCadenceApplyResult applyCameraSessionCadence(CameraRequest* request, const CameraControlState& state) {
    CameraSessionCadenceApplyResult result;
    if (!request) {
        result.status = kRequestInvalidParameter;
        return result;
    }
    const bool priority = state.exposureMode == ExposureControlMode::ShutterPriority ||
                          state.exposureMode == ExposureControlMode::IsoPriority;
    result.fpsRange = cameraTargetFpsRange(state, priority);
    if (result.fpsRange) {
        result.status =
            request->setI32(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, result.fpsRange->data());
    }
    return result;
}

uint8_t continuousAfMode(const CameraControlState& state) {
    return state.videoMode && state.capabilities.continuousVideoAfSupported ? ACAMERA_CONTROL_AF_MODE_CONTINUOUS_VIDEO
                                                                            : ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
}

CameraControlApplyResult applyCameraControlState(CameraRequest* request, const CameraControlState& state,
                                                 const CameraMeteringRequest& metering) {
    CameraControlApplyResult result{};
    if (!request) return result;

    const uint8_t controlMode = ACAMERA_CONTROL_MODE_AUTO;
    (void)request->setU8(ACAMERA_CONTROL_MODE, 1, &controlMode);

    // Flash (from apos-fandango's rawr-xiaomi14u) auto / on (not M): the camera's AE runs its flash mode, so it meters the flash (pre-flash) and fires
    // it on the still; rawr AE steps aside for it.
    // Dec 5 test: flash AE only from the press didn't fire at all (nor the AF assist): this camera wants the flash AE
    // mode settled on the repeating request. Back to always while Auto / On is set (0.5x / 3x viewfinders hunt in Auto).
    const bool aeFlash = state.exposureMode != ExposureControlMode::Manual && (state.flashMode == 1 || state.flashMode == 2);
    const bool rawrAe = state.exposureMode != ExposureControlMode::Manual && state.rawrAeActive && !aeFlash &&
                        state.rawrAeExposureTimeNs > 0 && state.rawrAeSensitivity > 0;
    // rawr AE is AE OFF with the app-solved pair: the same sensor ownership as M.
    const bool manual = state.exposureMode == ExposureControlMode::Manual || rawrAe;
    const uint8_t ae = manual ? ACAMERA_CONTROL_AE_MODE_OFF
                       : aeFlash && state.flashMode == 1 ? ACAMERA_CONTROL_AE_MODE_ON_AUTO_FLASH
                       : aeFlash && state.flashMode == 2 ? ACAMERA_CONTROL_AE_MODE_ON_ALWAYS_FLASH
                                                         : ACAMERA_CONTROL_AE_MODE_ON;
    (void)request->setU8(ACAMERA_CONTROL_AE_MODE, 1, &ae);
    // Torch (video) or off; the still's single flash is set on the still request itself.
    const uint8_t flash = state.flashMode == 3 ? ACAMERA_FLASH_MODE_TORCH : ACAMERA_FLASH_MODE_OFF;
    (void)request->setU8(ACAMERA_FLASH_MODE, 1, &flash);
    // The torch at its brightest (a merged flash burst wants all the light it can get).
    if (state.flashMode == 3 && state.flashTorchLevel > 1) {
        const int32_t level = state.flashTorchLevel;
        (void)request->setI32(ACAMERA_FLASH_STRENGTH_LEVEL, 1, &level);
    }

    // AE priority is a distinct Camera2 mode (API 36). Explicitly write OFF for
    // ordinary Auto/Manual requests because this ACaptureRequest object is reused.
    uint8_t aePriority = camera2_priority::kOff;
    // rawr AE owns S/I itself (AE OFF); otherwise only the HAL's own modes.
    // S/I with neither owner (rawr ineligible, e.g. video) runs as Auto.
    if (!rawrAe && state.exposureMode == ExposureControlMode::ShutterPriority &&
        state.capabilities.halShutterPrioritySupported) {
        aePriority = camera2_priority::kSensorExposureTimePriority;
    } else if (!rawrAe && state.exposureMode == ExposureControlMode::IsoPriority &&
               state.capabilities.halIsoPrioritySupported) {
        aePriority = camera2_priority::kSensorSensitivityPriority;
    }
    result.halPriorityMode = aePriority != camera2_priority::kOff;
    if (state.capabilities.aePriorityTagAvailable) {
        if (state.capabilities.minimalRequestDefaults && aePriority == camera2_priority::kOff) {
            // Not asking for HAL priority AE: leave the tag to the template (and clear one set earlier).
            (void)request->setU8(camera2_priority::kAePriorityModeTag, 0, nullptr);
        } else {
            result.aePriorityRequested = true;
            result.aePriorityStatus =
                request->setU8(camera2_priority::kAePriorityModeTag, 1, &aePriority);
        }
    }

    // Priority AE still obeys CONTROL_AE_TARGET_FPS_RANGE. TEMPLATE_PREVIEW can
    // default to a 30/30 range, which prevents exposure-time priority from ever
    // going longer than ~33 ms. Give S/I the broadest advertised <=30 fps range.
    // Auto gets the user-configured floor (default 15) so the HAL can prefer
    // longer exposure over post-raw digital boost in low light; 30 == off and
    // restores template behavior. Manual removes the entry.
    // Rawr 17U fork: S / I's range whoever runs their AE (cameraPriorityFpsRange; rawr AE is AE OFF, the HAL ignores it).
    if (const auto fps = cameraTargetFpsRange(state, cameraPriorityFpsRange(state))) {
        result.aeTargetFpsRequested = true;
        result.aeTargetFpsStatus =
            request->setI32(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps->data());
    } else if (!state.capabilities.keepTemplateEntries) {
        (void)request->setI32(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 0, nullptr);
    }

    // rawr AE in video mode holds the video preview cadence, as recording does.
    const int64_t framePeriodNs = state.recordingFps > 0 ? 1'000'000'000LL / state.recordingFps
                                  : rawrAe && state.videoMode && cameraVideoPreviewFps(state) > 0
                                      ? 1'000'000'000LL / cameraVideoPreviewFps(state)
                                      : 0;
    // Rawr 17U fork (Dec 7): a shutter as long as the frame stretches the sensor's frame by its blanking. In the dark
    // at 4K60 rawr AE asked 1/60 s and the sensor ran 16.78 ms frames (59.6 fps): one frame lost every 2.5 s (v60a).
    // 300 us short of the period (-0.03 EV at 60 fps) keeps the frame at the period.
    constexpr int64_t kFrameBlankingMarginNs = 300'000;
    const int64_t exposureMaximum = framePeriodNs > 0
        ? std::min(state.capabilities.exposureTimeMaxNs, framePeriodNs - kFrameBlankingMarginNs)
        : state.capabilities.exposureTimeMaxNs;
    // M: shutters past the viewfinder cap run only on capture (ViewfinderExposure.h).
    const auto manualPair = viewfinderManualPair(state);
    const bool manualMode = state.exposureMode == ExposureControlMode::Manual;
    const int64_t exposure = std::clamp(rawrAe       ? state.rawrAeExposureTimeNs
                                        : manualMode ? manualPair.exposureTimeNs
                                                     : state.requestedExposureTimeNs,
                                        state.capabilities.exposureTimeMinNs,
                                        std::max(state.capabilities.exposureTimeMinNs, exposureMaximum));
    const int32_t sensitivity = std::clamp(rawrAe       ? state.rawrAeSensitivity
                                           : manualMode ? manualPair.sensitivity
                                                        : state.requestedSensitivity,
                                           state.capabilities.sensitivityMin, state.capabilities.sensitivityMax);

    // The repeating ACaptureRequest is reused. Normalize SENSOR_* ownership on
    // every mode so stale values from M/S/I cannot leak into a different AE mode.
    // Camera2 NDK removes an entry when count=0 and data=nullptr.
    if (manual) {
        (void)request->setI64(ACAMERA_SENSOR_EXPOSURE_TIME, 1, &exposure);
        (void)request->setI32(ACAMERA_SENSOR_SENSITIVITY, 1, &sensitivity);

        if (state.capabilities.maxFrameDurationNs > 0) {
            constexpr int64_t kThirtyFpsFrameNs = 33333333LL;
            const int64_t frameDuration = framePeriodNs > 0 ? framePeriodNs :
                std::min(state.capabilities.maxFrameDurationNs, std::max(kThirtyFpsFrameNs, exposure));
            (void)request->setI64(ACAMERA_SENSOR_FRAME_DURATION, 1, &frameDuration);
        }
    } else if (aePriority == camera2_priority::kSensorExposureTimePriority) {
        // S: app owns shutter; AE owns ISO + frame duration.
        (void)request->setI64(ACAMERA_SENSOR_EXPOSURE_TIME, 1, &exposure);
        if (!state.capabilities.keepTemplateEntries) {
            (void)request->setI32(ACAMERA_SENSOR_SENSITIVITY, 0, nullptr);
            (void)request->setI64(ACAMERA_SENSOR_FRAME_DURATION, 0, nullptr);
        }
    } else if (aePriority == camera2_priority::kSensorSensitivityPriority) {
        // I: app owns ISO; AE owns shutter + frame duration.
        (void)request->setI32(ACAMERA_SENSOR_SENSITIVITY, 1, &sensitivity);
        if (!state.capabilities.keepTemplateEntries) {
            (void)request->setI64(ACAMERA_SENSOR_EXPOSURE_TIME, 0, nullptr);
            (void)request->setI64(ACAMERA_SENSOR_FRAME_DURATION, 0, nullptr);
        }
    } else if (!state.capabilities.keepTemplateEntries) {
        // A: return all sensor exposure ownership to Camera2 AE.
        (void)request->setI64(ACAMERA_SENSOR_EXPOSURE_TIME, 0, nullptr);
        (void)request->setI32(ACAMERA_SENSOR_SENSITIVITY, 0, nullptr);
        (void)request->setI64(ACAMERA_SENSOR_FRAME_DURATION, 0, nullptr);
    }

    // AE antibanding. The repeating request is reused so normalize every
    // time; unsupported values fall back to AUTO (or the first advertised).
    // No effect in Manual (AE OFF) per Camera2 docs, but harmless to write.
    {
        uint8_t banding = state.requestedAntibandingMode;
        const auto& supported = state.capabilities.supportedAntibandingModes;
        if (!supported.empty() &&
            std::find(supported.begin(), supported.end(), banding) == supported.end()) {
            const auto autoIt = std::find(supported.begin(), supported.end(),
                                          static_cast<uint8_t>(ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO));
            banding = autoIt != supported.end() ? *autoIt : supported.front();
        }
        (void)request->setU8(ACAMERA_CONTROL_AE_ANTIBANDING_MODE, 1, &banding);
    }

    if (!manual) {
        const uint8_t aeLock = ACAMERA_CONTROL_AE_LOCK_OFF;
        (void)request->setU8(ACAMERA_CONTROL_AE_LOCK, 1, &aeLock);

        const int32_t ev = std::clamp(state.requestedEvSteps + std::min(0, state.hdrHeadroomSteps) +
                                          std::max(0, state.loficBiasSteps),
                                      state.capabilities.evMinSteps, state.capabilities.evMaxSteps);
        (void)request->setI32(ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION, 1, &ev);
    }

    // White balance. The repeating ACaptureRequest is reused, so every branch
    // normalizes full ownership: presets write AWB + HIGH_QUALITY and remove
    // stale manual GAINS/TRANSFORM; manual writes AWB OFF + TRANSFORM_MATRIX +
    // relative GAINS + the frozen HAL transform. Removal uses count=0/data=null.
    //
    // Manual gains are relative to the entry baseline captured on
    // AUTO/preset->MANUAL (Camera2-endorsed: TRANSFORM_MATRIX with the
    // HAL-provided gains+transform reproduces the previous white point).
    // Rendering = entry x forward(requested)/forward(entry), so entering
    // manual is seamless and returning sliders to the entry values restores
    // the preset/auto look exactly. Absolute Helland gains are the fallback
    // when no entry baseline exists (e.g. entered before any HAL result).
    result.wbManualRequested = state.whiteBalanceMode == WhiteBalanceControlMode::ManualTempTint;
    if (result.wbManualRequested && state.capabilities.manualGainsSupported &&
        state.hasManualWhiteBalanceTransformSeed) {
        const uint8_t awb = ACAMERA_CONTROL_AWB_MODE_OFF;
        const uint8_t color = ACAMERA_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
        result.wbStatus = request->setU8(ACAMERA_CONTROL_AWB_MODE, 1, &awb);
        (void)request->setU8(ACAMERA_COLOR_CORRECTION_MODE, 1, &color);
        const std::array<float, 4> fwdNew =
            whiteBalanceGainsForTempTint(state.requestedWhiteBalanceTemperatureK, state.requestedWhiteBalanceTint);
        std::array<float, 4> gains = fwdNew;
        if (state.hasManualWhiteBalanceEntryGains) {
            const std::array<float, 4> fwdEntry = whiteBalanceGainsForTempTint(
                state.manualWhiteBalanceEntryTempK, state.manualWhiteBalanceEntryTint);
            const float entryR = state.manualWhiteBalanceEntryGains[0];
            const float entryG = 0.5f * (state.manualWhiteBalanceEntryGains[1] +
                                         state.manualWhiteBalanceEntryGains[2]);
            const float entryB = state.manualWhiteBalanceEntryGains[3];
            if (fwdEntry[0] > 1.0e-6f && fwdEntry[1] > 1.0e-6f && fwdEntry[3] > 1.0e-6f &&
                std::isfinite(entryR) && std::isfinite(entryG) && std::isfinite(entryB)) {
                gains = {clampGain(entryR * fwdNew[0] / fwdEntry[0]),
                         clampGain(entryG * fwdNew[1] / fwdEntry[1]),
                         clampGain(entryG * fwdNew[1] / fwdEntry[1]),
                         clampGain(entryB * fwdNew[3] / fwdEntry[3])};
            }
        }
        // Rawr 17U fork: through the device calibration when it has one, the temperature and tint give the same
        // white on every lens and in every session (the inverse of the readout's estimate, so entering Manual from
        // AWB keeps the picture). The relative gains above hang on the baseline the session's AWB saw: a MEM
        // restored on the tele, or the app reopened, came out green or just different (Dec 12).
        if (const auto neutral = color::cameraNeutralForWbTempTint(state.requestedWhiteBalanceTemperatureK,
                                                                  state.requestedWhiteBalanceTint,
                                                                  state.capabilities.wbDisplayCalibration)) {
            gains = {clampGain(1.0f / (*neutral)[0]), 1.0f, 1.0f, clampGain(1.0f / (*neutral)[2])};
        }
        (void)request->setFloat(ACAMERA_COLOR_CORRECTION_GAINS, 4, gains.data());
        // COLOR_CORRECTION_TRANSFORM is rational[9]; carry the HAL seed at
        // 1e-4 precision (magnitude stays within [-1.5, 3.0], fitting int32).
        RequestRational transform[9];
        for (size_t i = 0; i < 9; ++i) {
            transform[i].numerator = static_cast<int32_t>(std::lround(state.manualWhiteBalanceTransformSeed[i] * 10000.0f));
            transform[i].denominator = 10000;
        }
        (void)request->setRational(ACAMERA_COLOR_CORRECTION_TRANSFORM, 9, transform);
    } else {
        if (result.wbManualRequested) result.wbManualFallbackToAuto = true;
        uint8_t awb = static_cast<uint8_t>(state.whiteBalanceMode);
        if (state.whiteBalanceMode == WhiteBalanceControlMode::ManualTempTint || !awbModeAdvertised(state, awb)) {
            awb = ACAMERA_CONTROL_AWB_MODE_AUTO;
        }
        const uint8_t color = ACAMERA_COLOR_CORRECTION_MODE_HIGH_QUALITY;
        result.wbStatus = request->setU8(ACAMERA_CONTROL_AWB_MODE, 1, &awb);
        (void)request->setU8(ACAMERA_COLOR_CORRECTION_MODE, 1, &color);
        if (!state.capabilities.keepTemplateEntries) {
            (void)request->setFloat(ACAMERA_COLOR_CORRECTION_GAINS, 0, nullptr);
            (void)request->setRational(ACAMERA_COLOR_CORRECTION_TRANSFORM, 0, nullptr);
        }
    }

    uint8_t af = continuousAfMode(state);
    const bool focusHold = state.viewfinderFocusHold && std::isfinite(*state.viewfinderFocusHold) &&
                           state.focusMode == FocusControlMode::Continuous && !state.tapAfActive &&
                           state.capabilities.manualFocusSupported;
    // AF-L that has focused: held by its distance (the driver may drop an AUTO lock on some routes).
    const bool lockHold = state.focusMode == FocusControlMode::LockedAuto && state.afLockHoldDiopters &&
                          std::isfinite(*state.afLockHoldDiopters) && state.capabilities.manualFocusSupported;
    if (state.focusMode == FocusControlMode::Manual || focusHold || lockHold) {
        af = ACAMERA_CONTROL_AF_MODE_OFF;
    } else if (state.focusMode == FocusControlMode::LockedAuto || state.tapAfActive) {
        af = ACAMERA_CONTROL_AF_MODE_AUTO;
    }
    result.focusStatus = request->setU8(ACAMERA_CONTROL_AF_MODE, 1, &af);

    // Face detection feeds the face boxes + face-steered continuous AF. FULL
    // carries per-face scores; fall back to SIMPLE. The repeating request is
    // reused, so explicitly write OFF when unsupported.
    const uint8_t faceDetect = !state.capabilities.faceDetectSupported || !state.faceDetectionEnabled
                                   ? ACAMERA_STATISTICS_FACE_DETECT_MODE_OFF
                                   : (state.capabilities.faceDetectFullMode
                                          ? ACAMERA_STATISTICS_FACE_DETECT_MODE_FULL
                                          : ACAMERA_STATISTICS_FACE_DETECT_MODE_SIMPLE);
    // Minimal-defaults devices keep the template's mode, unless the user turned face detection off.
    if (state.capabilities.minimalRequestDefaults && state.faceDetectionEnabled)
        (void)request->setU8(ACAMERA_STATISTICS_FACE_DETECT_MODE, 0, nullptr);
    else
        (void)request->setU8(ACAMERA_STATISTICS_FACE_DETECT_MODE, 1, &faceDetect);

    // The app turns OIS off while the gyro stabilisation is applied to recorded frames (OIS + full EIS doubled the
    // fine jitter): CaptureSettingsSync, StabilizerState.applied.
    // Optical + image stabilisation (geometry/ImagePath.h) keeps OIS on: the app's setting does that through
    // oisEnabled (CaptureSettingsSync, respecting the OIS setting); debug.rawr.img_stab=1 forces it for tests.
    char imgStabValue[PROP_VALUE_MAX] = {};
    const bool imgStab = __system_property_get("debug.rawr.img_stab", imgStabValue) > 0 && imgStabValue[0] == '1';
    const uint8_t ois = (state.capabilities.oisSupported && (state.oisEnabled || imgStab))
                            ? ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_ON
                            : ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    (void)request->setU8(ACAMERA_LENS_OPTICAL_STABILIZATION_MODE, 1, &ois);

    if (focusHold) {
        const float diopters = *state.viewfinderFocusHold;
        const auto status = request->setFloat(ACAMERA_LENS_FOCUS_DISTANCE, 1, &diopters);
        if (status != kRequestOk) result.focusStatus = status;
    } else if (lockHold) {
        const float diopters = *state.afLockHoldDiopters;
        const auto status = request->setFloat(ACAMERA_LENS_FOCUS_DISTANCE, 1, &diopters);
        if (status != kRequestOk) result.focusStatus = status;
    } else if ((state.focusMode == FocusControlMode::Manual) && state.capabilities.manualFocusSupported) {
        const float diopters = requestedFocusDiopters(state);
        const auto status = request->setFloat(ACAMERA_LENS_FOCUS_DISTANCE, 1, &diopters);
        if (status != kRequestOk) result.focusStatus = status;
    }
    // keepTemplateRegions: with no tap region the request keeps the template's own, never an emptied one.
    if (writesRegionEntry(metering.afRegion.has_value(), state.capabilities.keepTemplateRegions))
        (void)request->setI32(ACAMERA_CONTROL_AF_REGIONS, metering.afRegion ? 5 : 0,
                                           metering.afRegion ? metering.afRegion->data() : nullptr);
    if (writesRegionEntry(metering.aeRegion.has_value(), state.capabilities.keepTemplateRegions))
        (void)request->setI32(ACAMERA_CONTROL_AE_REGIONS, metering.aeRegion ? 5 : 0,
                                           metering.aeRegion ? metering.aeRegion->data() : nullptr);
    const uint8_t trigger =
        metering.trigger == CameraFocusTrigger::Start ? ACAMERA_CONTROL_AF_TRIGGER_START
        : metering.trigger == CameraFocusTrigger::Cancel && !state.capabilities.tapAfHoldsUntilNextTap
            ? ACAMERA_CONTROL_AF_TRIGGER_CANCEL
            : ACAMERA_CONTROL_AF_TRIGGER_IDLE;
    (void)request->setU8(ACAMERA_CONTROL_AF_TRIGGER, 1, &trigger);
    return result;
}

}  // namespace rawrcam::camera
