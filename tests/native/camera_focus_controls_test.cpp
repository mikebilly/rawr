#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>

#include "camera/CameraFocusControls.h"
#include "camera/CameraRequestProvenance.h"
#include "camera/CameraResultState.h"

using namespace rawrcam::camera;

CameraControlState controls() {
    CameraControlState state;
    state.capabilities.tapAfSupported = true;
    state.capabilities.manualFocusSupported = true;
    state.capabilities.minimumFocusDistance = 10;
    state.capabilities.faceDetectSupported = true;
    state.capabilities.maxAfRegions = 1;
    state.capabilities.maxAeRegions = 1;
    state.capabilities.priorityAeTargetFpsMin = 5;
    state.capabilities.priorityAeTargetFpsMax = 30;
    state.requestedSensitivity = 100;
    state.requestedExposureTimeNs = 10000000;
    return state;
}

rawrcam::metadata::SensorGeometry geometry() {
    rawrcam::metadata::SensorGeometry geometry;
    geometry.activeArray = {0, 0, 1000, 2000, true};
    geometry.preCorrectionActiveArray = {100, 200, 1100, 2200, true};
    return geometry;
}

void regionGeometry() {
    auto g = geometry();
    const auto tap = tapFocusRegion(g, {0.5f, 0.5f});
    assert(tap && *tap == (CameraMeteringRegion{550, 1100, 650, 1300, 1000}));
    assert(*tapFocusRegion(g, {0, 0}) == (CameraMeteringRegion{100, 200, 150, 300, 1000}));
    assert(*tapFocusRegion(g, {1, 1}) == (CameraMeteringRegion{1049, 2099, 1100, 2200, 1000}));
    assert(tapFocusRegion(g, {-10, 20}) == tapFocusRegion(g, {0, 1}));
    assert(!tapFocusRegion(g, {std::numeric_limits<float>::quiet_NaN(), 0.5f}));
    assert(!tapFocusRegion(g, {0.5f, std::numeric_limits<float>::infinity()}));
    const FaceDetection face{0.4f, 0.4f, 0.2f, 0.2f, 80};
    // Regression: a non-zero array origin must be added for face regions too.
    assert(*faceFocusRegion(g, face) == (CameraMeteringRegion{475, 950, 725, 1450, 1000}));
    g.preCorrectionActiveArray.valid = false;
    assert(*faceFocusRegion(g, face) == (CameraMeteringRegion{375, 750, 625, 1250, 1000}));
    assert(*tapFocusRegion(g, {0.5f, 0.5f}) == (CameraMeteringRegion{450, 900, 550, 1100, 1000}));
    g.activeArray = {10, 20, 11, 21, true};
    assert(*tapFocusRegion(g, {0.5f, 0.5f}) == (CameraMeteringRegion{10, 20, 11, 21, 1000}));
    g.activeArray = {10, 20, 10, 21, true};
    assert(!tapFocusRegion(g, {0.5f, 0.5f}));
    assert(!faceFocusRegion(g, face));
    assert(!faceFocusRegion(geometry(), FaceDetection{0.5f, 0.5f, 0, 0.1f, 80}));
    assert(!faceFocusRegion(geometry(), FaceDetection{0.5f, 0.5f, std::numeric_limits<float>::max(), 0.1f, 80}));
}

void modeAndManualFocus() {
    CameraFocusControls focus;
    auto state = controls();
    state.capabilities.manualFocusSupported = false;
    assert(!focus.requestMode(state, FocusControlMode::Manual, 1));
    assert(state.focusMode == FocusControlMode::Continuous && state.focusRequestId == 1);
    state.capabilities.tapAfSupported = false;
    assert(!focus.requestMode(state, FocusControlMode::LockedAuto, 2));
    assert(state.focusRequestId == 2);
    state.capabilities.manualFocusSupported = true;
    state.appliedFocusDistance = 4;
    assert(focus.requestMode(state, FocusControlMode::Manual, 3));
    assert(std::abs(state.requestedManualFocusNormalized - 0.6f) < 1e-6f);
    // AF off ends AF; a cancel would go out as a continuous-AF frame and refocus.
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);
    assert(!focus.request(std::nullopt).afRegion && !state.tapAfActive);
    assert(focus.requestManualFocus(state, 2, 4));
    assert(state.requestedManualFocusNormalized == 1);
    assert(focus.requestManualFocus(state, -2, 5));
    assert(state.requestedManualFocusNormalized == 0);
    assert(!focus.requestManualFocus(state, std::numeric_limits<float>::quiet_NaN(), 6));
    assert(state.focusRequestId == 6 && state.requestedManualFocusNormalized == 0);
    assert(!focus.finishTrigger());
    // Scrubbing MF right after a tap: one cancel releases the scan's lens
    // position, then no more (each would be its own frame).
    state.focusMode = FocusControlMode::Continuous;
    const auto tap = focus.planTap(state, geometry(), {0.5f, 0.5f});
    focus.acceptTap(state, *tap, 100);
    assert(focus.finishTrigger());
    assert(focus.requestManualFocus(state, 0.2f, 7));
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Cancel);
    assert(focus.finishTrigger());
    for (float n : {0.3f, 0.4f}) {
        assert(focus.requestManualFocus(state, n, 8));
        assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);
    }
}

void tapSequenceAndExpiry() {
    CameraFocusControls focus;
    auto state = controls();
    const auto first = focus.planTap(state, geometry(), {0.2f, 0.2f});
    assert(first && !first->cancelFirst);
    focus.acceptTap(state, *first, 100);
    assert(state.tapAfActive && focus.request(std::nullopt).trigger == CameraFocusTrigger::Start);
    assert(focus.request(std::nullopt).afRegion == first->region);
    assert(!focus.expireTap(state, 4099));
    const auto retap = focus.planTap(state, geometry(), {0.8f, 0.8f});
    assert(retap && retap->cancelFirst);
    focus.cancelTrigger();
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Cancel);
    assert(focus.request(std::nullopt).afRegion == first->region);  // CANCEL retains old region until START commit.
    focus.acceptTap(state, *retap, 3000);
    assert(focus.request(std::nullopt).afRegion == retap->region);
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Start);
    assert(focus.finishTrigger() && focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);
    assert(!focus.expireTap(state, 6999));
    assert(focus.expireTap(state, 7000));
    // The dwell keeps the tapped area for continuous AF.
    assert(!state.tapAfActive && focus.request(std::nullopt).afRegion == retap->region);
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Cancel);
    assert(!focus.expireTap(state, 8000));
    const auto afterCancel = focus.planTap(state, geometry(), {0.5f, 0.5f});
    assert(afterCancel && afterCancel->cancelFirst);  // Pending CANCEL still needs an ordered new START.
    focus.reset(state);
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);
    assert(!focus.request(std::nullopt).afRegion && !focus.expireTap(state, 100000));
    state.capabilities.tapAfSupported = false;
    assert(!focus.planTap(state, geometry(), {0.5f, 0.5f}));
}

void lockedTapAndModeCleanup() {
    CameraFocusControls focus;
    auto state = controls();
    assert(focus.requestMode(state, FocusControlMode::LockedAuto, 1));
    // No tap scan ran: nothing to cancel before the first locked tap.
    auto locked = focus.planTap(state, geometry(), {0.5f, 0.5f});
    assert(locked && !locked->cancelFirst);
    focus.acceptTap(state, *locked, 100);
    assert(!focus.expireTap(state, 1000000));
    assert(focus.requestMode(state, FocusControlMode::Manual, 2));
    assert(!state.tapAfActive && !focus.request(std::nullopt).afRegion && !focus.expireTap(state, 1000000));
    // Leaving the live tap for MF cancels its scan once (the HAL holds its lens position until then).
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Cancel);
    assert(focus.finishTrigger());
    assert(focus.requestMode(state, FocusControlMode::Continuous, 3));
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);
    // Leaving a live tap for AF-C cancels its scan.
    assert(focus.requestMode(state, FocusControlMode::LockedAuto, 4));
    focus.acceptTap(state, *focus.planTap(state, geometry(), {0.5f, 0.5f}), 100);
    assert(focus.requestMode(state, FocusControlMode::Continuous, 5));
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Cancel);
    focus.finishTrigger();
    const auto tap = focus.planTap(state, geometry(), {0.5f, 0.5f});
    focus.acceptTap(state, *tap, 100);
    focus.clearTap(state);
    assert(!state.tapAfActive && !focus.expireTap(state, 1000000));
}

void tapLeavesManualFocus() {
    CameraFocusControls focus;
    auto state = controls();
    assert(focus.requestManualFocus(state, 1.0f, 1));
    assert(state.focusMode == FocusControlMode::Manual);
    const auto tap = focus.planTap(state, geometry(), {0.3f, 0.6f});
    assert(tap);
    focus.acceptTap(state, *tap, 100);
    assert(state.focusMode == FocusControlMode::Continuous && state.tapAfActive);
    assert(focus.request(std::nullopt).afRegion == tap->region);
    assert(focus.expireTap(state, 4100) && !state.tapAfActive);
    // The kept area is published (the app shows it and watches the framing) until it is released.
    assert(state.tapKept);
    focus.clearTap(state);
    assert(!state.tapKept);
}

// vivo-gated routes: leaving a tap for MF or AF-C neither cancels AF nor drops
// the tap's region (either crashes the provider after a tap scan).
void heldTapRegionOutlivesTheTap() {
    CameraFocusControls focus;
    auto state = controls();
    state.capabilities.tapAfHoldsUntilNextTap = true;
    const auto tap = focus.planTap(state, geometry(), {0.3f, 0.6f});
    assert(tap);
    focus.acceptTap(state, *tap, 100);
    assert(focus.finishTrigger());
    assert(focus.requestManualFocus(state, 0.5f, 2));
    assert(state.focusMode == FocusControlMode::Manual && !state.tapAfActive);
    auto request = focus.request(std::nullopt);
    assert(request.trigger == CameraFocusTrigger::Idle && request.afRegion == tap->region);
    assert(focus.requestMode(state, FocusControlMode::Continuous, 3));
    request = focus.request(std::nullopt);
    assert(request.trigger == CameraFocusTrigger::Idle && request.afRegion == tap->region);
}

void faceHysteresisAndTapOwnership() {
    CameraFocusControls focus;
    auto state = controls();
    auto g = geometry();
    state.faceDetections = {FaceDetection{0.4f, 0.4f, 0.2f, 0.2f, 80}};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(focus.request(std::nullopt).trigger == CameraFocusTrigger::Idle);  // Face tracking never starts a trigger.
    const auto initial = focus.request(std::nullopt).afRegion;
    state.faceDetections.front().x += 0.01f;
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(focus.request(std::nullopt).afRegion == initial);
    state.faceDetections.front().x += 0.03f;
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    state.faceDetections.clear();
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Cleared);
    assert(!focus.request(std::nullopt).afRegion);
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    state.faceDetections = {FaceDetection{0.4f, 0.4f, 0.2f, 0.2f, 80}};
    const auto tap = focus.planTap(state, g, {0.2f, 0.2f});
    focus.acceptTap(state, *tap, 100);
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(focus.request(std::nullopt).afRegion == tap->region);
    focus.expireTap(state, 4100);
    // The expired tap keeps its area: a face does not take it over until the tap is released.
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(focus.request(std::nullopt).afRegion == tap->region);
    focus.clearTap(state);
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(focus.requestMode(state, FocusControlMode::Manual, 1));
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(!focus.request(std::nullopt).afRegion);
    focus.reset(state);
    state.focusMode = FocusControlMode::Continuous;
    assert(focus.steerFaces(state, nullptr, true) == FaceFocusChange::None);
    assert(focus.steerFaces(state, &g, false) == FaceFocusChange::None);
    state.capabilities.maxAfRegions = 0;
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    // vivo-gated routes keep tap AF but never steer to faces (provider crash).
    state.capabilities.maxAfRegions = 1;
    state.capabilities.faceAfSteering = false;
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(!focus.request(std::nullopt).afRegion);
}

void eyeTargetAndFallback() {
    CameraFocusControls focus;
    auto state = controls();
    auto g = geometry();
    FaceDetection face{0.4f, 0.4f, 0.2f, 0.2f, 80};
    face.id = 7;
    face.eyes[0] = std::array<float, 2>{0.45f, 0.46f};
    face.eyes[1] = std::array<float, 2>{0.55f, 0.46f};
    state.faceDetections = {face};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(state.faceDetections[0].afTarget && state.faceDetections[0].afEye == face.eyes[0]);
    const auto eyeRegion = *focus.afRegion();
    const auto faceRegion = *faceFocusRegion(g, face);
    assert(eyeRegion[2] - eyeRegion[0] < faceRegion[2] - faceRegion[0]);
    // Ranking changes do not switch identities.
    auto other = face;
    other.id = 8;
    other.score = 99;
    state.faceDetections = {other, face};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::None);
    assert(!state.faceDetections[0].afTarget && state.faceDetections[1].afTarget);
    // Eye movement must update even when the face rectangle stays still.
    state.faceDetections[1].eyes[0] = std::array<float, 2>{0.47f, 0.46f};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    state.faceDetections[1].eyes[0].reset();
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(state.faceDetections[1].afEye == face.eyes[1]);
    state.faceDetections[1].eyes = {};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(!state.faceDetections[1].afEye && state.faceDetections[1].afTarget);
    assert(focus.afRegion() == faceRegion);
    const auto tap = focus.planTap(state, g, {0.2f, 0.2f});
    focus.acceptTap(state, *tap, 100);
    focus.steerFaces(state, &g, true);
    assert(!state.faceDetections[1].afTarget && !state.faceDetections[1].afEye);
    assert(focus.afRegion() == tap->region);
}

void smallEyeMotionAndSwitch() {
    CameraFocusControls focus;
    auto state = controls();
    auto g = geometry();
    g.activeArray = g.preCorrectionActiveArray = {0, 0, 8000, 6000, true};
    FaceDetection face{.4f, .4f, .02f, .03f, 90};
    face.id = 1;
    face.eyes[0] = std::array<float, 2>{.405f, .41f};
    state.faceDetections = {face};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    state.faceDetections[0].eyes[0] = std::array<float, 2>{.409f, .41f};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert((*focus.afRegion())[2] >= 3272);
    // A nearby replacement eye must bypass motion hysteresis.
    state.faceDetections[0].eyes[0].reset();
    state.faceDetections[0].eyes[1] = std::array<float, 2>{.4091f, .41f};
    assert(focus.steerFaces(state, &g, true) == FaceFocusChange::Updated);
    assert(state.faceDetections[0].afEye == state.faceDetections[0].eyes[1]);
}

void spotMeteringOwnership() {
    CameraSpotMeteringControls spot;
    auto state = controls();
    auto g = geometry();
    assert(!spot.region(state, &g));
    assert(spot.requestTarget(state, true, {0.5f, 0.5f}));
    assert(*spot.region(state, &g) == (CameraMeteringRegion{538, 1075, 662, 1325, 1000}));
    assert(!spot.region(state, nullptr));
    state.capabilities.maxAeRegions = 0;
    assert(!spot.region(state, &g));
    state.capabilities.maxAeRegions = 1;
    state.exposureMode = ExposureControlMode::ShutterPriority;
    assert(!spot.region(state, &g));
    assert(!spot.requestTarget(state, true, {0, 0}));
    assert(spot.point().x == 0.5f);
    assert(spot.requestTarget(state, false, {std::numeric_limits<float>::quiet_NaN(), 0}));
    assert(!state.spotAeActive);
    state.exposureMode = ExposureControlMode::Auto;
    assert(!spot.requestTarget(state, true, {std::numeric_limits<float>::infinity(), 0}));
    assert(!state.spotAeActive);
    assert(spot.requestTarget(state, true, {-2, 2}));
    assert(spot.point().x == 0 && spot.point().y == 1);
}

void sharedRequestCadence() {
    auto state = controls();
    assert(cameraTargetFpsRange(state, false) == (std::array<int32_t, 2>{15, 30}));
    state.autoMinFps = 30;
    assert(!cameraTargetFpsRange(state, false));
    state.exposureMode = ExposureControlMode::ShutterPriority;
    assert(cameraTargetFpsRange(state, true) == (std::array<int32_t, 2>{5, 30}));
    state.autoMinFps = 15;
    assert(cameraTargetFpsRange(state, true) == (std::array<int32_t, 2>{15, 30}));
    auto request = CameraRequestProvenance::from(state, 1);
    assert(request.targetFpsMin == 15 && request.targetFpsMax == 30);  // Actual floor, not raw capability minimum.
    state.capabilities.priorityAeTargetFpsMax = 10;
    assert(cameraTargetFpsRange(state, true) == (std::array<int32_t, 2>{10, 10}));
    state.recordingFps = 24;
    assert(cameraTargetFpsRange(state, true) == (std::array<int32_t, 2>{24, 24}));
    request = CameraRequestProvenance::from(state, 2);
    assert(request.targetFpsMin == 24 && request.targetFpsMax == 24);
    CameraResultState results;
    rawrcam::metadata::FrameMetadataSnapshot frame;
    frame.exposureTimeNs = request.requestedExposureTimeNs;
    frame.sensitivity = request.requestedSensitivity;
    CameraControlResult result;
    result.targetFpsRange = cameraTargetFpsRange(state, true);
    const auto audit = results.observe(state, frame, result, &request, 2, false);
    assert(audit && !audit->fpsMismatch && !audit->fallbackToAuto);
    const auto oldMaxDuration = state.capabilities.maxFrameDurationNs;
    state.capabilities.maxFrameDurationNs = 0;
    assert(cameraBracketFrameDuration(state, 10000000) == 33333333);
    state.capabilities.frameRate = 24;
    assert(cameraBracketFrameDuration(state, 10000000) == 41666666);
    assert(cameraBracketFrameDuration(state, 100000000) == 100000000);
    state.capabilities.maxFrameDurationNs = 50000000;
    assert(cameraBracketFrameDuration(state, 100000000) == 50000000);
    state.capabilities.maxFrameDurationNs = oldMaxDuration;
    state.capabilities.frameRate = 30;
    assert(cameraTargetFpsRange(state, true) == (std::array<int32_t, 2>{30, 30}));
    request = CameraRequestProvenance::from(state, 3);
    assert(request.targetFpsMin == 30 && request.targetFpsMax == 30);
    state.capabilities.frameRate = 0;
    state.recordingFps = 0;
    state.exposureMode = ExposureControlMode::Manual;
    assert(!cameraTargetFpsRange(state, false));
    state.exposureMode = ExposureControlMode::Auto;
    state.capabilities.priorityAeTargetFpsMax = 0;
    assert(cameraTargetFpsRange(state, false) == (std::array<int32_t, 2>{15, 30}));
}

// A RAW size with no 60 fps sensor mode (SensorModeFpsPolicy.h) keeps the idle video cadence at the
// ceiling, even with a fixed 60 fps range advertised. The chosen rate stays in the state.
void sensorModeFpsCeilingHoldsVideoCadence() {
    auto state = controls();
    state.videoMode = true;
    state.videoPreviewFps = 60;
    state.capabilities.aeTargetFpsRanges = {{15, 30}, {30, 30}, {60, 60}};
    assert(cameraVideoPreviewFps(state) == 60);
    assert(cameraTargetFpsRange(state, false) == (std::array<int32_t, 2>{60, 60}));
    state.capabilities.sensorModeFpsCeiling = 30;
    assert(cameraVideoPreviewFps(state) == 30);
    assert(state.videoPreviewFps == 60);
    // Rawr 17U fork: idle video at 30 fps and below holds the fixed rate too (no range change at the press).
    assert(cameraTargetFpsRange(state, false) == (std::array<int32_t, 2>{30, 30}));
    state.videoPreviewFps = 24;
    assert(cameraVideoPreviewFps(state) == 24);
    state.capabilities.sensorModeFpsCeiling = 120;
    state.videoPreviewFps = 60;
    assert(cameraVideoPreviewFps(state) == 60);
    assert(cameraTargetFpsRange(state, false) == (std::array<int32_t, 2>{60, 60}));
}

int main() {
    regionGeometry();
    modeAndManualFocus();
    tapLeavesManualFocus();
    heldTapRegionOutlivesTheTap();
    tapSequenceAndExpiry();
    lockedTapAndModeCleanup();
    faceHysteresisAndTapOwnership();
    eyeTargetAndFallback();
    smallEyeMotionAndSwitch();
    spotMeteringOwnership();
    sharedRequestCadence();
    sensorModeFpsCeilingHoldsVideoCadence();
    std::cout << "CAMERA_FOCUS_CONTROLS_PASS\n";
}
