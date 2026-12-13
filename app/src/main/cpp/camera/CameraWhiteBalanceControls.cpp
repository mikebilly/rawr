#include "camera/CameraWhiteBalanceControls.h"

#include <algorithm>
#include <cmath>

#include "camera/WhiteBalanceMath.h"
#include "color/WbDisplayEstimate.h"

namespace rawrcam::camera {
namespace {

bool validGains(const CameraControlState& state) {
    return state.hasLastHalAwbGains && std::all_of(state.lastHalAwbGains.begin(), state.lastHalAwbGains.end(),
                                                   [](float value) { return std::isfinite(value); });
}

std::optional<WhiteBalanceEstimate> captureEntry(CameraControlState& state) {
    state.hasManualWhiteBalanceEntryGains = false;
    if (!validGains(state)) return std::nullopt;
    const auto estimate = estimateWhiteBalance(state);
    if (!estimate) return std::nullopt;
    state.manualWhiteBalanceEntryGains = state.lastHalAwbGains;
    state.hasManualWhiteBalanceEntryGains = true;
    state.manualWhiteBalanceEntryTempK = estimate->temperatureK;
    state.manualWhiteBalanceEntryTint = estimate->tint;
    return estimate;
}

}  // namespace

std::optional<WhiteBalanceEstimate> estimateWhiteBalance(const CameraControlState& state) {
    if (state.hasLastHalNeutral) {
        if (const auto estimate =
                color::estimateWbDisplayTempTint(state.lastHalNeutral, state.capabilities.wbDisplayCalibration)) {
            return WhiteBalanceEstimate{(*estimate)[0], (*estimate)[1], true};
        }
    }
    if (!validGains(state)) return std::nullopt;
    const auto& gains = state.lastHalAwbGains;
    const auto estimate = whiteBalanceTempTintForGains(gains[0], 0.5f * (gains[1] + gains[2]), gains[3]);
    return WhiteBalanceEstimate{estimate[0], estimate[1], false};
}

void observeWhiteBalanceResult(CameraControlState& state, const metadata::FrameMetadataSnapshot& frame) {
    // Seed the manual-gains color transform from live HAL results so
    // AUTO->MANUAL keeps the current rendering and only moves white.
    // Frozen while in manual: the result then echoes our own
    // TRANSFORM_MATRIX seed, and re-seeding from it would feed the
    // manual rendering back into the baseline and drift.
    const bool inManualWb = state.whiteBalanceMode == WhiteBalanceControlMode::ManualTempTint;
    // Rawr 17U fork: Manual WB with no seed yet (a lens switch into a fresh session) runs the camera's AWB until
    // there is one (CAMERA_WB_MANUAL_FALLBACK_TO_AUTO). Those frames are the camera's own (AWB on, awbMode != 0),
    // not our echo, so they seed it too; without this the seed never came and Manual WB stayed on auto, and a Q
    // lens's still took the camera's AWB of the quad frame (green, Tele 50>25 Q, Dec 12).
    // Only once that AWB has settled (CONVERGED or LOCKED, or after about a second at 30 fps): a fresh session's
    // first results carry its start transform, and a seed from them stays frozen (green viewfinder after opening
    // the app and restoring a MEM with Manual WB on the tele, Dec 12).
    const bool halAwb = frame.awbMode != 0;
    bool fallbackSettled = true;
    if (inManualWb && halAwb && !state.hasManualWhiteBalanceTransformSeed) {
        ++state.manualWbFallbackFrames;
        constexpr int32_t kAwbConverged = 2, kAwbLocked = 3;  // ACAMERA_CONTROL_AWB_STATE_CONVERGED / _LOCKED
        fallbackSettled = frame.awbState == kAwbConverged || frame.awbState == kAwbLocked ||
                          state.manualWbFallbackFrames >= 30;
    }
    if ((!inManualWb || (halAwb && fallbackSettled)) && frame.colorCorrectionTransform.valid) {
        state.manualWhiteBalanceTransformSeed = frame.colorCorrectionTransform.rowMajor;
        state.hasManualWhiteBalanceTransformSeed = true;
    }
    // Seed AUTO->MANUAL temp/tint from live HAL AWB gains. Cheap 4-float
    // copy per frame only; inversion runs once on manual entry, never
    // here. Skip while in manual so our own echoed gains don't overwrite
    // the auto seed. frame.awbMode==0 means AWB OFF (manual).
    if (halAwb && fallbackSettled) {
        const auto& g = frame.colorCorrectionGainsRggb;
        if (g[0] > 0.0f && g[1] > 0.0f && g[2] > 0.0f && g[3] > 0.0f && std::isfinite(g[0]) &&
            std::isfinite(g[1]) && std::isfinite(g[2]) && std::isfinite(g[3])) {
            state.lastHalAwbGains = g;
            state.hasLastHalAwbGains = true;
        }
        // Neutral for the calibrated display estimate (CCT through the
        // device calibration). Same freeze-in-manual policy as the
        // gains: our own echoed rendering must not overwrite the seed.
        if (frame.hasNeutralColorPoint) {
            const auto& n = frame.neutralColorPoint;
            if (n[0] > 0.0f && n[1] > 0.0f && n[2] > 0.0f && std::isfinite(n[0]) &&
                std::isfinite(n[1]) && std::isfinite(n[2])) {
                state.lastHalNeutral = n;
                state.hasLastHalNeutral = true;
            }
        }
    }
    // Rawr 17U fork: Manual WB restored without its entry baseline (a MEM, the app reopened, another camera's
    // values) rendered with absolute textbook gains, far from this sensor's (the tele came out green, Dec 12; before
    // the fallback seed it silently stayed on auto). The settled AWB result that seeded it is the baseline, as on a
    // live AUTO->MANUAL entry: the requested temperature and tint then move white relative to it.
    if (inManualWb && halAwb && fallbackSettled && state.hasManualWhiteBalanceTransformSeed &&
        !state.hasManualWhiteBalanceEntryGains)
        (void)captureEntry(state);
}

void publishWhiteBalanceEstimate(CameraControlState& snapshot) {
    const auto estimate = estimateWhiteBalance(snapshot);
    snapshot.hasAutoWbEstimate = estimate.has_value();
    snapshot.autoWbEstimateCalibrated = estimate && estimate->calibrated;
    snapshot.autoWbTemperatureK = estimate ? estimate->temperatureK : 5200;
    snapshot.autoWbTint = estimate ? estimate->tint : 0;
}

bool requestWhiteBalanceMode(CameraControlState& state, WhiteBalanceControlMode mode, int64_t requestId) {
    state.whiteBalanceRequestId = std::max(state.whiteBalanceRequestId, requestId);
    if (mode == WhiteBalanceControlMode::ManualTempTint) {
        if (!state.capabilities.manualGainsSupported) return false;
        if (state.whiteBalanceMode != mode) {
            if (const auto estimate = captureEntry(state)) {
                state.requestedWhiteBalanceTemperatureK = estimate->temperatureK;
                state.requestedWhiteBalanceTint = estimate->tint;
            }
        }
    } else if (mode != WhiteBalanceControlMode::Auto) {
        const auto& modes = state.capabilities.supportedAwbModes;
        if (std::find(modes.begin(), modes.end(), static_cast<uint8_t>(mode)) == modes.end()) return false;
    }
    state.whiteBalanceMode = mode;
    return true;
}

bool requestWhiteBalancePick(CameraControlState& state, float ratioR, float ratioB) {
    if (!state.capabilities.manualGainsSupported) return false;
    if (!(ratioR > 0.0f) || !(ratioB > 0.0f) || !std::isfinite(ratioR) || !std::isfinite(ratioB)) return false;
    int32_t baseTemp = state.requestedWhiteBalanceTemperatureK;
    int32_t baseTint = state.requestedWhiteBalanceTint;
    if (state.whiteBalanceMode != WhiteBalanceControlMode::ManualTempTint) {
        const auto estimate = captureEntry(state);
        if (!estimate) return false;
        baseTemp = estimate->temperatureK;
        baseTint = estimate->tint;
    }
    // Keep some of the light's warmth: when the picked area is warm (the pick
    // would cool the picture), correct only kWarmPickStrength of the way (50%), in
    // log space, as stock cameras leave tungsten slightly warm. A fully
    // neutral warm-lit scene looked too cold on the 17U. A second pick moves
    // closer to neutral. Cool or green/magenta-only corrections stay full.
    constexpr float kWarmPickStrength = 0.5f;
    ratioR = std::clamp(ratioR, 0.33f, 3.0f);
    ratioB = std::clamp(ratioB, 0.33f, 3.0f);
    if (ratioR < 1.0f && ratioB > 1.0f) {
        ratioR = std::pow(ratioR, kWarmPickStrength);
        ratioB = std::pow(ratioB, kWarmPickStrength);
    }
    // Manual renders entry x forward(new) / forward(entry): asking forward(new)
    // = forward(current) x ratio moves the rendered gains by the ratio.
    const auto fwd = whiteBalanceGainsForTempTint(baseTemp, baseTint);
    float r = fwd[0] * ratioR;
    float g = fwd[1];
    float b = fwd[3] * ratioB;
    const float lowest = std::min({r, g, b});
    if (!(lowest > 0.0f)) return false;
    r /= lowest;
    g /= lowest;
    b /= lowest;
    const auto tt = whiteBalanceTempTintForGains(r, g, b);
    state.requestedWhiteBalanceTemperatureK = tt[0];
    state.requestedWhiteBalanceTint = tt[1];
    state.whiteBalanceMode = WhiteBalanceControlMode::ManualTempTint;
    return true;
}

bool requestWhiteBalanceTempTint(CameraControlState& state, int32_t temperatureK, int32_t tint, int32_t editedAxes,
                                 int64_t requestId) {
    state.whiteBalanceRequestId = std::max(state.whiteBalanceRequestId, requestId);
    if (!state.capabilities.manualGainsSupported || editedAxes < WbSeedBoth || editedAxes > WbBoth) return false;
    auto requestedTemp = std::clamp(temperatureK, 2000, 10000);
    auto requestedTint = std::clamp(tint, -50, 50);
    if (state.whiteBalanceMode != WhiteBalanceControlMode::ManualTempTint) {
        if (const auto estimate = captureEntry(state)) {
            if (!(editedAxes & WbTemperature)) requestedTemp = estimate->temperatureK;
            if (!(editedAxes & WbTint)) requestedTint = estimate->tint;
        }
    }
    state.requestedWhiteBalanceTemperatureK = requestedTemp;
    state.requestedWhiteBalanceTint = requestedTint;
    state.whiteBalanceMode = WhiteBalanceControlMode::ManualTempTint;
    return true;
}

bool requestWhiteBalanceLocked(CameraControlState& state, int32_t temperatureK, int32_t tint, int64_t requestId) {
    state.whiteBalanceRequestId = std::max(state.whiteBalanceRequestId, requestId);
    if (!state.capabilities.manualGainsSupported) return false;
    const auto requestedTemp = std::clamp(temperatureK, 2000, 10000);
    const auto requestedTint = std::clamp(tint, -50, 50);
    state.requestedWhiteBalanceTemperatureK = requestedTemp;
    state.requestedWhiteBalanceTint = requestedTint;
    if (!captureEntry(state)) {
        state.manualWhiteBalanceEntryGains = whiteBalanceGainsForTempTint(requestedTemp, requestedTint);
        state.manualWhiteBalanceEntryTempK = requestedTemp;
        state.manualWhiteBalanceEntryTint = requestedTint;
        state.hasManualWhiteBalanceEntryGains = true;
    }
    state.whiteBalanceMode = WhiteBalanceControlMode::ManualTempTint;
    return true;
}

}  // namespace rawrcam::camera
