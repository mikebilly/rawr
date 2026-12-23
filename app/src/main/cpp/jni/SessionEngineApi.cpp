#include "capture/CaptureRequest.h"
#include "capture/FullSizeFallbacks.h"

#include <algorithm>
#include <cmath>
// SessionEngine C-API forwards (SessionEngineApi.h).
// Split from SessionEngine.cpp; pure code motion.
#include "diagnostics/logging/NativeLog.h"
#include "jni/SessionEngineApi.h"
#include "session/SessionEngine.h"

namespace rawrcam::session {
namespace {
SessionEngine* engine(EngineHandle h) noexcept { return reinterpret_cast<SessionEngine*>(h); }
}  // namespace
EngineHandle createEngine(std::string filesDir) noexcept {
    try {
        return new SessionEngine(std::move(filesDir));
    } catch (const std::exception& e) {
        LOGE("create failed: %s", e.what());
        return nullptr;
    }
}
void destroyEngine(EngineHandle h) noexcept { delete engine(h); }
bool setSurface(EngineHandle h, JNIEnv* env, jobject surface, int rotation) noexcept {
    return h && engine(h)->setSurface(env, surface, rotation);
}
bool setVideoSurface(EngineHandle h, JNIEnv* env, jobject surface, uint32_t width, uint32_t height,
                     uint32_t bitDepth, uint32_t fps) noexcept {
    return h && engine(h)->setVideoSurface(env, surface, width, height, bitDepth, fps);
}
void requestVideoPrewarm(EngineHandle h, uint32_t width, uint32_t height, uint32_t bitDepth) noexcept {
    if (h) engine(h)->requestVideoPrewarm(width, height, bitDepth);
}
void releaseVideoProcessing(EngineHandle h) noexcept {
    if (h) engine(h)->releaseVideoProcessing();
}
void setVideoPreviewCropOut(EngineHandle h, uint32_t width, uint32_t height, uint32_t aspectNum,
                            uint32_t aspectDen, bool halve) noexcept {
    if (h) engine(h)->setVideoPreviewCropOut(width, height, aspectNum, aspectDen, halve);
}
void setVideoStabCrop(EngineHandle h, uint32_t sixtyFourths) noexcept {
    if (h) engine(h)->setVideoStabCrop(sixtyFourths);
}
std::string videoStats(EngineHandle h) { return h ? engine(h)->videoStats() : std::string("{}"); }
void setNightProbeActive(EngineHandle h, bool on) {
    if (h) engine(h)->setNightProbeActive(on);
}
std::string nightProbe(EngineHandle h) { return h ? engine(h)->nightProbe() : std::string("{\"valid\":false}"); }
void setVideoImageSettings(EngineHandle h, const rawrcam::video::VideoProcessingConfig& config) noexcept {
    if (h) engine(h)->setVideoImageSettings(config);
}
void setScopeDeviceRotationDegrees(EngineHandle h, int rotation) noexcept {
    if (h) engine(h)->setScopeDeviceRotationDegrees(rotation);
}
void setCameraActive(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->cameraControls().setCameraActive(v);
}
void setOisEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->cameraControls().setOisEnabled(v);
}
void setAntibandingMode(EngineHandle h, uint8_t mode) noexcept {
    if (h) engine(h)->cameraControls().setAntibandingMode(mode);
}
void setSensedFlickerPeriodNs(EngineHandle h, int64_t periodNs) noexcept {
    if (h) engine(h)->cameraControls().setSensedFlickerPeriodNs(periodNs);
}
void setRawrAutoExposure(EngineHandle h, bool enabled, int nightLook, int isoMin, int isoMax, int64_t shutterStartNs,
                         int64_t shutterMaxNs, float balanceEv, float maxDigitalGainEv, int speed,
                         int metering, bool tuned17u) noexcept {
    if (!h) return;
    rawrcam::camera::RawrAeConfig c;
    c.enabled = enabled;
    c.nightLook = std::clamp(nightLook, 0, 2);
    c.isoMin = std::max(0, isoMin);
    c.isoMax = std::max(0, isoMax);
    c.shutterStartNs = std::max<int64_t>(0, shutterStartNs);
    c.shutterMaxNs = std::max<int64_t>(0, shutterMaxNs);
    c.balanceEv = std::isfinite(balanceEv) ? std::clamp(balanceEv, -2.0f, 2.0f) : 0.0f;
    c.maxDigitalGainEv = std::isfinite(maxDigitalGainEv) ? std::clamp(maxDigitalGainEv, 0.0f, 16.0f) : 2.0f;
    c.speed = std::clamp(speed, 0, 2);
    c.metering = std::clamp(metering, 0, 3);
    c.tuned17u = tuned17u;
    engine(h)->cameraControls().setRawrAeConfig(c);
}
std::string exportCameraControls(EngineHandle h) noexcept {
    return h ? engine(h)->cameraControls().exportCameraControls() : std::string();
}
void importCameraControls(EngineHandle h, const std::string& text, bool applyOpen) noexcept {
    if (h) engine(h)->cameraControls().importCameraControls(text, applyOpen);
}
void resetCameraControls(EngineHandle h, bool allCameras) noexcept {
    if (h) engine(h)->cameraControls().resetCameraControls(allCameras);
}
void setSharedCameraControls(EngineHandle h, bool shared) noexcept {
    if (h) engine(h)->cameraControls().setSharedCameraControls(shared);
}
void selectLens(EngineHandle h, const std::string& v) noexcept {
    if (!h) return;
    engine(h)->noteLensSwitch(v);  // Rawr 17U fork: a switch while recording
    engine(h)->cameraControls().selectLens(v);
}
void prewarmLens(EngineHandle h, const std::string& v) noexcept {
    if (h) engine(h)->cameraControls().prewarmLens(v);
}
bool videoLensFits(EngineHandle h, const std::string& v) noexcept { return !h || engine(h)->videoLensFits(v); }
bool setCameraProfile(EngineHandle h, const std::string& json) noexcept {
    return h && engine(h)->cameraControls().setCameraProfile(json);
}
void setPreferredCameraId(EngineHandle h, const std::string& v) noexcept {
    if (h) engine(h)->cameraControls().setPreferredCameraId(v);
}
void setPreferredAccessRoute(EngineHandle h, const std::string& v) noexcept {
    if (h) engine(h)->cameraControls().setCameraAccessRoute(v);
}
void setPreferredColorMode(EngineHandle h, const std::string& v) noexcept {
    if (h) engine(h)->setColorMode(v);
}
void setPipelineDiagnostic(EngineHandle h, uint32_t v) noexcept {
    if (h) engine(h)->setPipelineDiagnostic(v);
}
void setPersistentDiagnosticsEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setPersistentDiagnosticsEnabled(v);
}
void setPersistZslRingEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setPersistZslRingEnabled(v);
}
uint32_t prepareExperimentalMultiframe(EngineHandle h, uint32_t maxFrames, uint32_t longFrames, bool rextureLongFrame,
                                       bool quadMerge) noexcept {
    if (!h) return 0u;
    try {
        return engine(h)->prepareExperimentalMultiframe(maxFrames, longFrames, rextureLongFrame, quadMerge);
    } catch (const std::exception& e) {
        LOGE("MULTIFRAME_PREPARATION_FAILED error=%s", e.what());
        return UINT32_MAX;
    } catch (...) {
        return UINT32_MAX;  // jint -1: failed acquisition, not an unavailable ZSL ring
    }
}
bool stopLongExposureBurst(EngineHandle h) noexcept {
    if (!h) return false;
    try {
        return engine(h)->stopLongExposureBurst();
    } catch (...) {
        return false;
    }
}
void setFlashMode(EngineHandle h, int mode) noexcept {
    if (!h) return;
    try {
        engine(h)->setFlashMode(mode);
    } catch (...) {
    }
}
uint64_t startPreparedMultiframeCapture(EngineHandle h, rawrcam::encoding::dng::DngCaptureContext baseDng,
                                        rawrcam::encoding::dng::DngCaptureContext mergedDng,
                                        rawrcam::capture::JpegCaptureRequest mergedJpeg, bool dumpRzslRequested,
                                        rawrcam::capture::multiframe::MultiframeTuning tuning,
                                        rawrcam::capture::multiframe::MultiframeBaseFrameMode baseFrameMode) noexcept {
    // The contexts own their destinations: whoever holds them when a request
    // is rejected or throws closes them exactly once.
    if (!h) return 0u;
    try {
        return engine(h)->startPreparedMultiframeCapture(
            std::move(baseDng), std::move(mergedDng), std::move(mergedJpeg), dumpRzslRequested, tuning, baseFrameMode);
    } catch (...) {
        return 0u;
    }
}
void cancelPreparedMultiframeCapture(EngineHandle h) noexcept {
    if (h) engine(h)->cancelPreparedMultiframeCapture();
}
void setInternalTraceCaptureEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->cameraControls().setInternalTraceCaptureEnabled(v);
}
void setExperimentalZeroCopy(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setExperimentalZeroCopy(v);
}
void setExperimentalMultiframeEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setExperimentalMultiframeEnabled(v);
}
void setHdrPlusHeadroomMaxEv(EngineHandle h, float v) noexcept {
    if (h) engine(h)->setHdrPlusHeadroomMaxEv(v);
}
void setPersistentEngineEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setPersistentEngineEnabled(v);
}
void setLensShadingCorrectionEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setLensShadingCorrectionEnabled(v);
}
void setDistortionCorrectionEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setDistortionCorrectionEnabled(v);
}
void setHighlightReconstructionEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setHighlightReconstructionEnabled(v);
}
void setMaxAePostGain(EngineHandle h, float gain) noexcept {
    if (h) engine(h)->setMaxAePostGain(gain);
}
void setPostGainKneeWidthEv(EngineHandle h, float widthEv) noexcept {
    if (h) engine(h)->setPostGainKneeWidthEv(widthEv);
}
void setLocalTone(EngineHandle h, float shadowsEv, float highlightsEv, float sigma, unsigned coarsestMip, bool boostLocalContrast,
                  float shadowDetail) noexcept {
    if (h) engine(h)->setLocalTone(shadowsEv, highlightsEv, sigma, coarsestMip, boostLocalContrast, shadowDetail);
}
void setExpectedMergeFrames(EngineHandle h, uint32_t frames) noexcept {
    if (h) engine(h)->setExpectedMergeFrames(frames);
}
void setAutoKeyMode(EngineHandle h, int mode) noexcept {
    if (h) engine(h)->setAutoKeyMode(mode);
}
void setAutoMinFps(EngineHandle h, int fps) noexcept {
    if (h) engine(h)->cameraControls().setAutoMinFps(fps);
}
void setAePriorityDisabled(EngineHandle h, bool disabled) noexcept {
    if (h) engine(h)->cameraControls().setAePriorityDisabled(disabled);
}
void setFaceDetectionEnabled(EngineHandle h, bool enabled) noexcept {
    if (h) engine(h)->cameraControls().setFaceDetectionEnabled(enabled);
}
bool setRecordingFps(EngineHandle h, int fps) noexcept { return h && engine(h)->cameraControls().setRecordingFps(fps); }
void setRawVideoMonitor(EngineHandle h, ANativeWindow* window) noexcept {
    if (!h) {
        if (window) ANativeWindow_release(window);
        return;
    }
    // Present while video mode has the RAW codec: the viewfinder frames what RAW records.
    engine(h)->setVideoRawFrame(window != nullptr);
    engine(h)->cameraControls().setRawVideoMonitor(window);
}
bool setRawVideoMonitorActive(EngineHandle h, bool on) noexcept {
    return h && engine(h)->cameraControls().setRawVideoMonitorActive(on);
}
void setPreviewForeground(EngineHandle h, bool foreground) noexcept {
    if (h) engine(h)->cameraControls().setForeground(foreground);
}
void setUiPresentationActive(EngineHandle h, bool active) noexcept {
    if (h) engine(h)->setUiPresentationActive(active);
}
void setInitialConfigReady(EngineHandle h) noexcept {
    if (h) engine(h)->cameraControls().setInitialConfigReady();
}
void setStillCaptureInFlight(EngineHandle h, bool begin) noexcept {
    if (h) engine(h)->cameraControls().setStillCaptureInFlight(begin);
}
void tickCameraSession(EngineHandle h) noexcept {
    if (!h) return;
    engine(h)->tickRawReaderUsage();
    engine(h)->cameraControls().tickSession();
}
void flushDiagnostics(EngineHandle h) noexcept {
    if (h) engine(h)->flushDiagnostics();
}
bool canRecoverStills(EngineHandle h) noexcept { return h && engine(h)->cameraControls().canRecoverStills(); }
void setVideoMode(EngineHandle h, bool video, int fps) noexcept {
    if (!h) return;
    engine(h)->cameraControls().setVideoMode(video, fps);
    engine(h)->setVideoHighFps(video && fps > 30);
}
void setShutterAngleDegrees(EngineHandle h, double degrees) noexcept {
    if (h) engine(h)->cameraControls().setShutterAngleDegrees(degrees);
}
void setCpuRawCopyProbeFrames(EngineHandle h, uint32_t v) noexcept {
    if (h) engine(h)->setCpuRawCopyProbeFrames(v);
}
void setMonitoringOverlay(EngineHandle h, uint32_t mode, float sensitivity) noexcept {
    if (h) engine(h)->setMonitoringOverlay(mode, sensitivity);
}
void setScopePresentationState(EngineHandle h, const rawrcam::monitoring::ScopePresentationState& state) noexcept {
    if (h) engine(h)->setScopePresentationState(state);
}
uint64_t requestRawStillCapture(EngineHandle h, rawrcam::encoding::dng::DngCaptureContext dngContext,
                                rawrcam::capture::JpegCaptureRequest jpegContext) noexcept {
    // As above: the contexts close their own destinations on rejection.
    if (!h) return 0;
    try {
        return engine(h)->requestRawStillCapture(std::move(dngContext), std::move(jpegContext));
    } catch (...) {
        return 0;
    }
}
std::string pollDngWriteCompletion(EngineHandle h) { return h ? engine(h)->pollDngWriteCompletion() : std::string{}; }
bool stillCaptureHoldsCamera(EngineHandle h) { return h && engine(h)->stillCaptureHoldsCamera(); }
std::string pollJpegWriteCompletion(EngineHandle h) { return h ? engine(h)->pollJpegWriteCompletion() : std::string{}; }
uint64_t recoverStill(EngineHandle h, const std::string& name, bool multiframe, int dng, int merged, int jpeg) {
    if (h) return engine(h)->recoverStill(name, multiframe, dng, merged, jpeg);
    for (int fd : {dng, merged, jpeg})
        if (fd >= 0) close(fd);
    return 0;
}
std::string runHighlightReplay(EngineHandle h, const std::string& inputPath) {
    return h ? engine(h)->runHighlightReplay(inputPath) : std::string("HIGHLIGHT_REPLAY_FAIL native=null");
}
std::string cameraControlSnapshot(EngineHandle h) {
    if (!h) return "{}";
    auto json = engine(h)->cameraControls().cameraControlSnapshot();
    // Ingress and the bracket hold live in the pipeline, not the camera controller; append them here.
    if (json.size() > 2 && json.back() == '}') {
        json.pop_back();
        const auto hold = engine(h)->bracketHold();

        const auto [previewGeneration, previewTimestamp] = engine(h)->livePreviewState();
        const auto [fullSize, acquiring] = engine(h)->fullSizeCaptureState();
        json += std::string(",\"rawCpuIngress\":") + (engine(h)->rawCpuIngressActive() ? "true" : "false") +
                ",\"livePreviewGeneration\":" + std::to_string(previewGeneration) +
                ",\"livePreviewTimestamp\":" + std::to_string(previewTimestamp) +
                ",\"fullSizeCapture\":" + (fullSize ? "true" : "false") +
                ",\"fullSizeCapturePending\":" + (acquiring ? "true" : "false") +
                ",\"bracketHoldOpened\":" + std::to_string(hold.opened) +
                ",\"bracketHoldDone\":" + std::to_string(hold.done) +
                ",\"fullSizeBinnedStills\":" +
                std::to_string(rawrcam::capture::fullSizeFallbacks().binnedStills.load(std::memory_order_relaxed)) +
                ",\"fullSizeBurstsToSingle\":" +
                std::to_string(rawrcam::capture::fullSizeFallbacks().burstsToSingle.load(std::memory_order_relaxed)) + "}";
    }
    return json;
}
int videoRotationDegrees(EngineHandle h, int deviceRotationDegrees) {
    return h ? engine(h)->cameraControls().videoRotationDegrees(deviceRotationDegrees) : -1;
}
std::string faceDetectionsSnapshot(EngineHandle h) { return h ? engine(h)->faceDetectionsDisplaySnapshot() : "[]"; }
void setExposureMode(EngineHandle h, int v) noexcept {
    if (h) engine(h)->setExposureMode(v);
}
void setWhiteBalanceMode(EngineHandle h, int v, int64_t requestId) noexcept {
    if (h) engine(h)->setWhiteBalanceMode(v, requestId);
}
void setWhiteBalanceTempTint(EngineHandle h, int32_t temperatureK, int32_t tint, int32_t editedAxes,
                             int64_t requestId) noexcept {
    if (h) engine(h)->setWhiteBalanceTempTint(temperatureK, tint, editedAxes, requestId);
}
void setWhiteBalanceLocked(EngineHandle h, int32_t temperatureK, int32_t tint, int64_t requestId) noexcept {
    if (h) engine(h)->setWhiteBalanceLocked(temperatureK, tint, requestId);
}
void setManualExposureTimeNs(EngineHandle h, int64_t v) noexcept {
    if (h) engine(h)->setManualExposureTimeNs(v);
}
void setManualSensitivity(EngineHandle h, int32_t v) noexcept {
    if (h) engine(h)->setManualSensitivity(v);
}
void setExposureCompensationSteps(EngineHandle h, int32_t v) noexcept {
    if (h) engine(h)->setExposureCompensationSteps(v);
}
void setOpticalZoomCode(EngineHandle h, double code) noexcept {
    if (h) engine(h)->setOpticalZoomCode(code);
}
void setSpotAeTarget(EngineHandle h, bool active, float x, float y) noexcept {
    if (h) engine(h)->setSpotAeDisplay(active, x, y);
}
void pickWhiteBalance(EngineHandle h, float x, float y) noexcept {
    if (h) engine(h)->pickWhiteBalanceDisplay(x, y);
}
void setFocusMode(EngineHandle h, int v, float x, float y, uint64_t requestId) noexcept {
    if (h) engine(h)->setFocusMode(v, x, y, requestId);
}
void focusAt(EngineHandle h, float x, float y, uint64_t requestId) noexcept {
    if (h) engine(h)->focusAtDisplay(x, y, requestId);
}
void clearTapAf(EngineHandle h, uint64_t requestId) noexcept {
    if (h) engine(h)->clearTapAf(requestId);
}
void setManualFocusNormalized(EngineHandle h, float v, uint64_t requestId) noexcept {
    if (h) engine(h)->setManualFocusNormalized(v, requestId);
}
void setQuickToneNativeValue(EngineHandle h, int target, float v) noexcept {
    if (h) engine(h)->setQuickToneNativeValue(target, v);
}
void setColorRenderProfile(EngineHandle h, uint32_t v, std::string importedProfileId) noexcept {
    if (h) engine(h)->setColorRenderProfile(v, std::move(importedProfileId));
}
void setLookEngineEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setLookEngineEnabled(v);
}
void setTonemapParameters(EngineHandle h, float a, float b, float c, float d, float e, float f, float g, float i,
                          float j) noexcept {
    if (h) engine(h)->setTonemapParameters(a, b, c, d, e, f, g, i, j);
}
void setLook(EngineHandle h, rawrcam::tonemap_integration::LookSpec spec) noexcept {
    if (!h) return;
    try {
        engine(h)->setLook(std::move(spec));
    } catch (const std::exception& e) {
        LOGW("setLook failed: %s", e.what());
    }
}
void setAgxParameters(EngineHandle h, const float* values) noexcept {
    if (h) engine(h)->setAgxParameters(values);
}
void setAssetManager(EngineHandle h, AAssetManager* assetManager) noexcept {
    if (h) engine(h)->setAssetManager(assetManager);
}
void setFilmSimEnabled(EngineHandle h, bool v) noexcept {
    if (h) engine(h)->setFilmSimEnabled(v);
}
void setViewfinderDivisor(EngineHandle h, uint32_t divisor) noexcept {
    if (h) engine(h)->setViewfinderDivisor(divisor);
}
void setFilmSimLook(EngineHandle h, spektrafilm_native::FilmLook look) noexcept {
    if (h) engine(h)->setFilmSimLook(look);
}
void setFilmCompareLook(EngineHandle h, const spektrafilm_native::FilmLook* look, int mode) noexcept {
    if (h) engine(h)->setFilmCompareLook(look, mode);
}
}  // namespace rawrcam::session
