#pragma once
#include <android/asset_manager.h>
#include <android/native_window.h>
#include <jni.h>
#include <spektrafilm/SpektraFilm.h>

#include <cstdint>
#include <string>

#include "capture/CaptureRequest.h"
#include "capture/multiframe/MultiframeBaseFrame.h"
#include "capture/multiframe/MultiframeTuning.h"
#include "encoding/dng/DngCaptureContext.h"
#include "encoding/jpeg/JpegCaptureContext.h"
#include "monitoring/MonitoringState.h"
#include "tonemap/LookSpec.h"
#include "video_pipeline/VideoProcessingConfig.h"

namespace rawrcam::session {
using EngineHandle = void*;

EngineHandle createEngine(std::string filesDir) noexcept;
void destroyEngine(EngineHandle handle) noexcept;
bool setSurface(EngineHandle handle, JNIEnv* env, jobject surface, int rotation) noexcept;
bool setVideoSurface(EngineHandle handle, JNIEnv* env, jobject surface, uint32_t width, uint32_t height,
                     uint32_t bitDepth,
                     uint32_t fps) noexcept;
void setVideoPreviewCropOut(EngineHandle handle, uint32_t width, uint32_t height, uint32_t aspectNum = 0,
                            uint32_t aspectDen = 0, bool halve = false) noexcept;
void requestVideoPrewarm(EngineHandle handle, uint32_t width, uint32_t height, uint32_t bitDepth) noexcept;
// Rawr 17U fork: Open Gate's stabilisation crop, sixty-fourths a side kept (0 = none).
void setVideoStabCrop(EngineHandle handle, uint32_t sixtyFourths) noexcept;
void releaseVideoProcessing(EngineHandle handle) noexcept;
std::string videoStats(EngineHandle handle);
std::string nightProbe(EngineHandle handle);
void setNightProbeActive(EngineHandle handle, bool on);
void setVideoImageSettings(EngineHandle handle, const rawrcam::video::VideoProcessingConfig& config) noexcept;
void setScopeDeviceRotationDegrees(EngineHandle handle, int rotation) noexcept;
void setCameraActive(EngineHandle handle, bool active) noexcept;
void setOisEnabled(EngineHandle handle, bool enabled) noexcept;
void setAntibandingMode(EngineHandle handle, uint8_t mode) noexcept;
void setSensedFlickerPeriodNs(EngineHandle handle, int64_t periodNs) noexcept;
// rawr auto exposure: opt-in app-owned AE (NativeCameraController::RawrAeConfig).
void setRawrAutoExposure(EngineHandle handle, bool enabled, int nightLook, int isoMin, int isoMax,
                         int64_t shutterStartNs, int64_t shutterMaxNs, float balanceEv, float maxDigitalGainEv,
                         int speed, int metering, bool tuned17u) noexcept;
void selectLens(EngineHandle handle, const std::string& lensId) noexcept;
// Rawr 17U fork: the zoom nears this lens (NativeCameraController::prewarmLens).
void prewarmLens(EngineHandle handle, const std::string& lensId) noexcept;
// Rawr 17U fork: whether the lens's RAW fills the running recording (true when not recording).
bool videoLensFits(EngineHandle handle, const std::string& lensId) noexcept;
bool setCameraProfile(EngineHandle handle, const std::string& json) noexcept;
void setPreferredCameraId(EngineHandle handle, const std::string& cameraId) noexcept;
void setPreferredAccessRoute(EngineHandle handle, const std::string& route) noexcept;
void setPreferredColorMode(EngineHandle handle, const std::string& mode) noexcept;
void setPipelineDiagnostic(EngineHandle handle, uint32_t mode) noexcept;
void setPersistentDiagnosticsEnabled(EngineHandle handle, bool enabled) noexcept;
void setPersistZslRingEnabled(EngineHandle handle, bool enabled) noexcept;
uint32_t prepareExperimentalMultiframe(EngineHandle handle, uint32_t maxFrames, uint32_t longFrames,
                                       bool rextureLongFrame, bool quadMerge = false) noexcept;
void setFlashMode(EngineHandle handle, int mode) noexcept;
bool stopLongExposureBurst(EngineHandle handle) noexcept;
uint64_t startPreparedMultiframeCapture(EngineHandle handle, rawrcam::encoding::dng::DngCaptureContext baseDng,
                                        rawrcam::encoding::dng::DngCaptureContext mergedDng,
                                        rawrcam::capture::JpegCaptureRequest mergedJpeg, bool dumpRzslRequested,
                                        rawrcam::capture::multiframe::MultiframeTuning tuning,
                                        rawrcam::capture::multiframe::MultiframeBaseFrameMode baseFrameMode) noexcept;
void cancelPreparedMultiframeCapture(EngineHandle handle) noexcept;
void setInternalTraceCaptureEnabled(EngineHandle handle, bool enabled) noexcept;
void setExperimentalZeroCopy(EngineHandle handle, bool enabled) noexcept;
void setExperimentalMultiframeEnabled(EngineHandle handle, bool enabled) noexcept;
// HDR+ Bracketed: most ZSL highlight headroom in EV (< 0), or 0 when off.
void setHdrPlusHeadroomMaxEv(EngineHandle handle, float maxEv) noexcept;
void setPersistentEngineEnabled(EngineHandle handle, bool enabled) noexcept;
void setLensShadingCorrectionEnabled(EngineHandle handle, bool enabled) noexcept;
void setHighlightReconstructionEnabled(EngineHandle handle, bool enabled) noexcept;
void setDistortionCorrectionEnabled(EngineHandle handle, bool enabled) noexcept;
void setMaxAePostGain(EngineHandle handle, float gain) noexcept;
void setPostGainKneeWidthEv(EngineHandle handle, float widthEv) noexcept;
void setAutoKeyMode(EngineHandle handle, int mode) noexcept;
// HDR+ Bracketed local tone mapping (strength 0..1, detail 0.8..1.3).
void setLocalTone(EngineHandle handle, float shadowsEv, float highlightsEv, float sigma, unsigned coarsestMip, bool boostLocalContrast,
                  float shadowDetail) noexcept;
void setExpectedMergeFrames(EngineHandle handle, uint32_t frames) noexcept;
void setAutoMinFps(EngineHandle handle, int fps) noexcept;
void setAePriorityDisabled(EngineHandle handle, bool disabled) noexcept;
void setFaceDetectionEnabled(EngineHandle handle, bool enabled) noexcept;
bool setRecordingFps(EngineHandle handle, int fps) noexcept;
// Rawr 17U fork: RAW video's monitor surface (ownership passes on) and its targeting.
void setRawVideoMonitor(EngineHandle handle, ANativeWindow* window) noexcept;
bool setRawVideoMonitorActive(EngineHandle handle, bool on) noexcept;
void setPreviewForeground(EngineHandle handle, bool foreground) noexcept;
void setUiPresentationActive(EngineHandle handle, bool active) noexcept;
void setInitialConfigReady(EngineHandle handle) noexcept;
void setStillCaptureInFlight(EngineHandle handle, bool begin) noexcept;
void tickCameraSession(EngineHandle handle) noexcept;
void flushDiagnostics(EngineHandle handle) noexcept;
bool canRecoverStills(EngineHandle handle) noexcept;
void setVideoMode(EngineHandle handle, bool video, int fps) noexcept;
void setShutterAngleDegrees(EngineHandle handle, double degrees) noexcept;
void setCpuRawCopyProbeFrames(EngineHandle handle, uint32_t frames) noexcept;
void setMonitoringOverlay(EngineHandle handle, uint32_t mode, float focusSensitivity) noexcept;
void setScopePresentationState(EngineHandle handle, const rawrcam::monitoring::ScopePresentationState& state) noexcept;
uint64_t requestRawStillCapture(EngineHandle handle, rawrcam::encoding::dng::DngCaptureContext dngContext,
                                rawrcam::capture::JpegCaptureRequest jpegContext) noexcept;
std::string pollDngWriteCompletion(EngineHandle handle);
bool stillCaptureHoldsCamera(EngineHandle handle);
std::string pollJpegWriteCompletion(EngineHandle handle);
uint64_t recoverStill(EngineHandle handle, const std::string& name, bool multiframe, int dng, int merged, int jpeg);
std::string runHighlightReplay(EngineHandle handle, const std::string& inputPath);
std::string cameraControlSnapshot(EngineHandle handle);
std::string exportCameraControls(EngineHandle handle) noexcept;
void importCameraControls(EngineHandle handle, const std::string& text, bool applyOpen) noexcept;
void resetCameraControls(EngineHandle handle, bool allCameras) noexcept;
void setSharedCameraControls(EngineHandle handle, bool shared) noexcept;
int videoRotationDegrees(EngineHandle handle, int deviceRotationDegrees);
std::string faceDetectionsSnapshot(EngineHandle handle);
void setExposureMode(EngineHandle handle, int mode) noexcept;
void setWhiteBalanceMode(EngineHandle handle, int mode, int64_t requestId) noexcept;
void setWhiteBalanceTempTint(EngineHandle handle, int32_t temperatureK, int32_t tint, int32_t editedAxes,
                             int64_t requestId) noexcept;
void setWhiteBalanceLocked(EngineHandle handle, int32_t temperatureK, int32_t tint, int64_t requestId) noexcept;
void setManualExposureTimeNs(EngineHandle handle, int64_t value) noexcept;
void setManualSensitivity(EngineHandle handle, int32_t value) noexcept;
void setExposureCompensationSteps(EngineHandle handle, int32_t value) noexcept;
void setOpticalZoomCode(EngineHandle handle, double code) noexcept;  // Rawr 17U fork
void setSpotAeTarget(EngineHandle handle, bool active, float x, float y) noexcept;
void pickWhiteBalance(EngineHandle handle, float x, float y) noexcept;
void setFocusMode(EngineHandle handle, int mode, float x, float y, uint64_t requestId) noexcept;
void focusAt(EngineHandle handle, float x, float y, uint64_t requestId) noexcept;
void clearTapAf(EngineHandle handle, uint64_t requestId) noexcept;
void setManualFocusNormalized(EngineHandle handle, float value, uint64_t requestId) noexcept;
void setQuickToneNativeValue(EngineHandle handle, int target, float value) noexcept;
void setColorRenderProfile(EngineHandle handle, uint32_t profile, std::string importedProfileId) noexcept;
void setLookEngineEnabled(EngineHandle handle, bool enabled) noexcept;
void setLook(EngineHandle handle, rawrcam::tonemap_integration::LookSpec spec) noexcept;
void setTonemapParameters(EngineHandle handle, float exposureEV, float blackPointEV, float shadowLiftEV,
                          float midtoneLiftEV, float contrast, float whitePointEV, float highlightBiasEV,
                          float saturation, float vibrance) noexcept;
// values: tonemap_integration::kAgxControlCount AgX controls.
void setAgxParameters(EngineHandle handle, const float* values) noexcept;
void setAssetManager(EngineHandle handle, AAssetManager* assetManager) noexcept;
void setFilmSimEnabled(EngineHandle handle, bool enabled) noexcept;
void setViewfinderDivisor(EngineHandle handle, uint32_t divisor) noexcept;
void setFilmSimLook(EngineHandle handle, spektrafilm_native::FilmLook look) noexcept;
// Rawr 17U fork: split compare of the film sheet; null ends it.
void setFilmCompareLook(EngineHandle handle, const spektrafilm_native::FilmLook* look, int mode) noexcept;
}  // namespace rawrcam::session
