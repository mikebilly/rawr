#include "pipeline/BracketPreview.h"
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <sys/system_properties.h>
#include <tonemap/TonemapMath.h>
#include "camera/DigitalZoom.h"
#include "encoding/ProcessingParameters.h"
#include "encoding/SoftwareName.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "camera/TapFocusHold.h"
#include "camera/CameraProbe.h"
#include "camera/CameraMetadataTags.h"
#include "camera/VendorCameraGate.h"
#include "camera/JavaCameraDriver.h"
#include "camera/CameraProfileJson.h"
#include "camera/CameraVideoCapabilities.h"
#include "camera/NativeCameraController.h"
#include "capture/CaptureRequest.h"
#include "capture/single/TrailsSession.h"
#include "capture/single/CombineSession.h"
#include "capture/single/AutoTrigger.h"
#include "color/DcpProfile.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "jni/CaptureGps.h"
#include "metadata/LevelMetadata.h"
#include "metadata/AmbientMetadata.h"
#include "jni/DevelopSettingsReader.h"
#include "jni/SessionEngineApi.h"
#include "tonemap/ColorRenderProfile.h"
#include "video/HevcEncoderSetup.h"
#include "video/VideoEncoderPrewarm.h"
#include "vulkan/VulkanDispatch.h"

namespace {
using rawrcam::session::EngineHandle;
EngineHandle handle(jlong h) noexcept { return reinterpret_cast<EngineHandle>(static_cast<intptr_t>(h)); }
std::string jString(JNIEnv* env, jstring value) {
    if (!value) return {};
    const char* c = env->GetStringUTFChars(value, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(value, c);
    return out;
}
bool multiframeChromaDenoise(JNIEnv* env, jfloatArray values) {
    const jsize count = values ? env->GetArrayLength(values) : 0;
    if (count != 23 && count != 25 && count != 26 && count != 28 && count != 29 && count != 30 && count != 32 && count != 33) return false;
    jfloat flag = 0.0f;
    env->GetFloatArrayRegion(values, 22, 1, &flag);
    return flag > 0.5f;
}
rawrcam::capture::multiframe::MultiframeTuning multiframeTuning(JNIEnv* env, jfloatArray values) {
    rawrcam::capture::multiframe::MultiframeTuning out{};
    if (!values) return out;
    const jsize count = env->GetArrayLength(values);
    // 22 tuning values, optionally followed by the multiframe chroma-denoise
    // flag (read separately by multiframeChromaDenoise()), then the merge
    // algorithm, HDR+ strength, (optionally) HDR+ tile size and (optionally)
    // the bracket EV (headroom limit), long-frame count and (optionally) the
    // long-frame EV, then (optionally) the Rexture detail-restoration flag (index 29), the HDR+ Bracketed under frames
    // (30-31) and the CPU-alignment mode (index 32, Ed's #183; his index 30).
    // A length not listed here falls back to every default, so each appended value needs its own entry.
    if (count != 22 && count != 23 && count != 25 && count != 26 && count != 28 && count != 29 && count != 30 && count != 32 && count != 33)
        return out;
    std::array<jfloat, 22> v{};
    env->GetFloatArrayRegion(values, 0, 22, v.data());
    out.outputScale = v[0];
    out.lkIterations = static_cast<std::uint32_t>(std::max(0L, std::lround(v[1])));
    out.hessianEpsilon = v[2];
    out.kDetail = v[3];
    out.kDenoise = v[4];
    out.dThreshold = v[5];
    out.dTransition = v[6];
    out.kStretch = v[7];
    out.kShrink = v[8];
    out.flatSigma = v[9];
    out.detailFloorSigma = v[10];
    out.scaleBandwidthGain = v[11];
    out.coverageNeffLo = v[12];
    out.coverageNeffHi = v[13];
    out.coverageMassLo = v[14];
    out.coverageMassHi = v[15];
    out.robustnessT = v[16];
    out.robustnessS1 = v[17];
    out.robustnessS2 = v[18];
    out.motionThreshold = v[19];
    out.fallbackChromaGain = v[20];
    out.fallbackLumaGain = v[21];
    const auto inRange = [](float value, float minimum, float maximum) noexcept {
        return std::isfinite(value) && value >= minimum && value <= maximum;
    };
    if (!inRange(out.outputScale, 1.0f, 1.386f) || out.lkIterations < 2u || out.lkIterations > 5u ||
        !inRange(out.hessianEpsilon, 1.0e-12f, 1.0e-7f) || !inRange(out.kDetail, 0.08f, 0.33f) ||
        !inRange(out.kDenoise, 1.0f, 8.0f) || !inRange(out.dThreshold, 0.20f, 1.0f) ||
        !inRange(out.dTransition, 0.30f, 2.0f) || !inRange(out.kStretch, 1.0f, 6.0f) ||
        !inRange(out.kShrink, 1.0f, 10.0f) || !inRange(out.robustnessT, 0.05f, 0.25f) ||
        !inRange(out.robustnessS1, 1.0f, 4.0f) || !inRange(out.robustnessS2, 6.0f, 24.0f) ||
        !inRange(out.motionThreshold, 0.5f, 1.0f))
        return {};
    if (!inRange(out.flatSigma, -1.0f, 2.0f) || !inRange(out.detailFloorSigma, 0.0f, 0.25f) ||
        !inRange(out.scaleBandwidthGain, 0.0f, 2.0f) || !inRange(out.coverageNeffLo, 0.0f, 6.0f) ||
        !inRange(out.coverageNeffHi, 0.0f, 6.0f) || out.coverageNeffHi < out.coverageNeffLo ||
        !inRange(out.coverageMassLo, 0.0f, 0.1f) || !inRange(out.coverageMassHi, 0.0f, 0.1f) ||
        out.coverageMassHi < out.coverageMassLo)
        return {};
    if (!inRange(out.fallbackChromaGain, 0.0f, 8.0f) || !inRange(out.fallbackLumaGain, 0.0f, 8.0f)) return {};
    if (count >= 25) {
        std::array<jfloat, 6> merge{4.0f, 13.0f, 32.0f, -2.0f, 2.0f, 0.0f};
        env->GetFloatArrayRegion(values, 23, std::min<jsize>(count - 23, jsize(merge.size())), merge.data());
        // 9 / 10 / 11: LONG's Smooth, Light trails and Smooth handheld (apos-fandango's native/astro_stack).
        if (!(merge[0] == 2.0f || merge[0] == 3.0f || merge[0] == 4.0f || merge[0] == 9.0f || merge[0] == 10.0f ||
              merge[0] == 11.0f) ||
            !inRange(merge[1], 1.0f, 22.0f) || !(merge[2] == 16.0f || merge[2] == 32.0f) ||
            !inRange(merge[3], -4.0f, 0.0f) || !inRange(merge[4], 0.0f, 16.0f) || !inRange(merge[5], 0.0f, 3.0f))
            return {};
        out.longFrameEv = merge[5];
        out.mergeAlgorithm = static_cast<std::uint32_t>(merge[0]);
        out.hdrplusStrength = merge[1];
        out.hdrplusTileSize = static_cast<std::uint32_t>(merge[2]);
        out.bracketEv = merge[3];
        out.bracketFrames = static_cast<std::uint32_t>(std::lround(merge[4]));
    }
    if (count >= 30) {
        jfloat detail = 1.0f;
        env->GetFloatArrayRegion(values, 29, 1, &detail);
        if (!(detail == 0.0f || detail == 1.0f || detail == 2.0f)) return {};
        out.rextureDetailRestore = static_cast<std::uint32_t>(detail);
    }
    if (count >= 32) {
        std::array<jfloat, 2> under{0.0f, -3.0f};
        env->GetFloatArrayRegion(values, 30, 2, under.data());
        if (!inRange(under[0], 0.0f, 2.0f) || !inRange(under[1], -4.0f, -1.0f)) return {};
        out.underFrames = static_cast<std::uint32_t>(std::lround(under[0]));
        out.underEv = under[1];
    }
    if (count >= 33) {
        // Ed's #183 (his index 30): Rexture CPU alignment mode.
        jfloat mode = 0.0f;
        env->GetFloatArrayRegion(values, 32, 1, &mode);
        if (!(mode == 0.0f || mode == 1.0f || mode == 2.0f)) return {};
        out.cpuAlignMode = static_cast<std::uint32_t>(mode);
    }
    return out;
}

// Shared shutter-time capture-context builders for single-frame and
// prepared-multiframe entry points. Field-for-field identical to the
// previously duplicated inline blocks; argument evaluation order across
// distinct jstrings carries no dependencies.
rawrcam::encoding::dng::DngCaptureContext makeDngContext(jint fd, jint rotation, int64_t wallClockMillis,
                                                         int16_t utcOffsetMinutes, std::string make, std::string model,
                                                         std::string displayName) {
    rawrcam::encoding::dng::DngCaptureContext out{};
    out.outputFd = rawrcam::encoding::OutputFd(fd);
    out.deviceRotationDegrees = rotation;
    out.digitalZoom = rawrcam::camera::stillDigitalZoom();
    out.wallClockUnixMillis = wallClockMillis;
    out.utcOffsetMinutes = utcOffsetMinutes;
    out.deviceMake = std::move(make);
    // Capture DNG identity stays stable even when JPEG uses a marketing name.
    char rawModel[PROP_VALUE_MAX]{};
    __system_property_get("ro.product.model", rawModel);
    out.deviceModel = rawModel[0] ? std::string(rawModel) : model;
    out.deviceDisplayModel = std::move(model);
    out.displayName = std::move(displayName);
    return out;
}
// Collapsed denoise intent at the JNI boundary (see DenoiseConfig
// toModesArray/toStrengthsArray): modes[master, waveletMaxScale],
// strengths[waveletStrength, waveletDetail, waveletForceY]. One IntArray +
// one FloatArray instead of positional params.
using rawrcam::jni::DenoiseIntent;
// Photo aspect ratio for the next shutters (Kotlin sets it with the top bar choice); frozen
// into each capture's JPEG context at the shutter, so a later change never reaches it.
std::atomic<uint32_t> gPhotoAspectNum{0};
std::atomic<uint32_t> gPhotoAspectDen{0};
// JPEG output primaries (Display P3 when set), frozen into each capture at the shutter the same way.
std::atomic<bool> gPhotoDisplayP3{false};
using rawrcam::jni::parseDenoiseSpec;
void fillJpegContext(JNIEnv* env, rawrcam::capture::JpegCaptureRequest& jpeg, jint fd, jint rotation,
                     int64_t wallClockMillis, int16_t utcOffsetMinutes, const std::string& make,
                     const std::string& model, jstring displayName, jint quality, jboolean pipelineDiagnosticsEnabled,
                     jint colorRenderProfile, jstring importedLutProfileId, jstring rendererDisplayName,
                     jint demosaicAlgorithm, jboolean dualAutoContrast, jfloat dualContrastPercent, jint fccSteps,
                     jboolean lensShadingCorrectionEnabled, jboolean highlightReconstructionEnabled,
                     jint jpegSubsampling, jboolean distortionCorrectionEnabled, jstring filmDescription,
                     jboolean defringeEnabled, jfloat defringeStrength, jfloat defringeEdgeThreshold,
                     jfloat defringeLumaFloor, const DenoiseIntent& denoise, jboolean ultraHdrEnabled,
                     jint ultraHdrGainmapQuality) {
    jpeg.output.outputFd = rawrcam::encoding::OutputFd(fd);
    jpeg.output.filmDescription = jString(env, filmDescription);
    jpeg.output.deviceRotationDegrees = rotation;
    jpeg.output.wallClockUnixMillis = wallClockMillis;
    jpeg.output.utcOffsetMinutes = utcOffsetMinutes;
    jpeg.output.deviceMake = make;
    jpeg.output.deviceModel = model;
    jpeg.output.displayName = jString(env, displayName);
    jpeg.output.quality = quality;
    jpeg.output.aspectNum = gPhotoAspectNum.load(std::memory_order_relaxed);
    jpeg.output.aspectDen = gPhotoAspectDen.load(std::memory_order_relaxed);
    jpeg.output.digitalZoom = rawrcam::camera::stillDigitalZoom();
    jpeg.develop = rawrcam::jni::readCaptureDevelopSettings(
        {pipelineDiagnosticsEnabled, colorRenderProfile, jString(env, importedLutProfileId), dualAutoContrast,
         dualContrastPercent, fccSteps, defringeEnabled, defringeStrength, defringeEdgeThreshold, defringeLumaFloor,
         denoise, lensShadingCorrectionEnabled, highlightReconstructionEnabled, distortionCorrectionEnabled,
         demosaicAlgorithm});
    jpeg.output.rendererDisplayName = jString(env, rendererDisplayName);
    jpeg.output.subsampling = jpegSubsampling == 0
                                  ? rawrcam::encoding::jpeg::ChromaSubsampling::Yuv444
                                  : (jpegSubsampling == 1 ? rawrcam::encoding::jpeg::ChromaSubsampling::Yuv422
                                                          : rawrcam::encoding::jpeg::ChromaSubsampling::Yuv420);
    jpeg.output.outputGamut = gPhotoDisplayP3.load(std::memory_order_relaxed)
                                  ? rawrcam::encoding::jpeg::OutputGamut::DisplayP3
                                  : rawrcam::encoding::jpeg::OutputGamut::SRgb;
    jpeg.output.ultraHdr.enabled = ultraHdrEnabled == JNI_TRUE;
    jpeg.output.ultraHdr.gainmapQuality = std::clamp(static_cast<int>(ultraHdrGainmapQuality), 1, 100);
}
}  // namespace

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setPhotoAspect(
    JNIEnv*, jobject, jint num, jint den) {
    const bool valid = num > 0 && den > 0;
    gPhotoAspectNum.store(valid ? static_cast<uint32_t>(num) : 0u, std::memory_order_relaxed);
    gPhotoAspectDen.store(valid ? static_cast<uint32_t>(den) : 0u, std::memory_order_relaxed);
}
// Rawr 17U fork: digital zoom for the viewfinder and the next shutters (camera/DigitalZoom.h). Thread-safe.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setDigitalZoom(JNIEnv*, jobject,
                                                                                                     jfloat zoom) {
    rawrcam::camera::digitalZoomSetting().store(zoom, std::memory_order_relaxed);
}
// Rawr 17U fork: a lens tap holds the frames' zoom until the lens is switched (camera/DigitalZoom.h).
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_holdDigitalZoom(JNIEnv*, jobject) {
    rawrcam::camera::holdDigitalZoom();
}
// Rawr 17U fork: the next frames take the zoom as set, without easing toward it (another lens). Thread-safe.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_snapDigitalZoom(JNIEnv*,
                                                                                                      jobject) {
    rawrcam::camera::snapDigitalZoom();
}
// Rawr 17U fork (Dec 23, audit 10): the zoom per lens (camera/DigitalZoom.h zoomPerLens). Thread-safe.
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_zoomPerLens(JNIEnv*,
                                                                                                  jobject) {
    return rawrcam::camera::zoomPerLens() ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setDigitalZoomForLens(
    JNIEnv* env, jobject, jstring lens, jfloat zoom) {
    rawrcam::camera::setDigitalZoomForLens(jString(env, lens), zoom);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_snapDigitalZoomAllLenses(
    JNIEnv*, jobject) {
    rawrcam::camera::snapDigitalZoomAllLenses();
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_digitalZoomLensDrawn(
    JNIEnv* env, jobject, jstring lens) {
    return rawrcam::camera::digitalZoomLensDrawn(jString(env, lens)) ? JNI_TRUE : JNI_FALSE;
}
// Rawr 17U fork: recordings follow the digital zoom live (camera/DigitalZoom.h videoLiveZoom). Thread-safe.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoLiveZoom(JNIEnv*, jobject,
                                                                                                       jboolean on) {
    rawrcam::camera::videoLiveZoom().store(on == JNI_TRUE, std::memory_order_relaxed);
}
// Rawr 17U fork: Settings > Capture > Tap focus holds for (ms; 0 = until the next tap). From apos-fandango's X14U (dd8556fa).
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setTapFocusHold(JNIEnv*, jobject,
                                                                                                     jint holdMs) {
    rawrcam::camera::tapFocusHoldMs().store(holdMs > 0 ? int(holdMs) : 0, std::memory_order_relaxed);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setPhotoDisplayP3(
    JNIEnv*, jobject, jboolean enabled) {
    gPhotoDisplayP3.store(enabled == JNI_TRUE, std::memory_order_relaxed);
}
extern "C" JNIEXPORT jlong JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_create(
    JNIEnv* env, jobject, jstring filesDir, jstring nativeLibraryDir, jstring customDriverPath) {
    rawrcam::vulkan::dispatch::configure(jString(env, nativeLibraryDir), jString(env, customDriverPath));
    const std::string files = jString(env, filesDir);
    if (!files.empty()) rawrcam::vulkan::dispatch::setPipelineCacheFile(files + "/vk_pipeline_cache.bin");
    return static_cast<jlong>(reinterpret_cast<intptr_t>(rawrcam::session::createEngine(files)));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_destroy(JNIEnv*, jobject,
                                                                                               jlong h) {
    rawrcam::session::destroyEngine(handle(h));
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setSurface(JNIEnv* env,
                                                                                                      jobject, jlong h,
                                                                                                      jobject surface,
                                                                                                      jint rotation) {
    return rawrcam::session::setSurface(handle(h), env, surface, rotation) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoSurface(
    JNIEnv* env, jobject, jlong h, jobject surface, jint width, jint height, jint bitDepth, jint fps) {
    return rawrcam::session::setVideoSurface(handle(h), env, surface, static_cast<uint32_t>(std::max(width, 0)),
                                             static_cast<uint32_t>(std::max(height, 0)),
                                             static_cast<uint32_t>(std::max(bitDepth, 0)),
                                             static_cast<uint32_t>(std::max(fps, 0)))
               ? JNI_TRUE
               : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_prewarmVideo(JNIEnv*, jobject,
                                                                                                    jlong h, jint width,
                                                                                                    jint height,
                                                                                                    jint bitDepth) {
    rawrcam::session::requestVideoPrewarm(handle(h), static_cast<uint32_t>(std::max(width, 0)),
                                          static_cast<uint32_t>(std::max(height, 0)),
                                          static_cast<uint32_t>(std::max(bitDepth, 0)));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_releaseVideoProcessing(JNIEnv*,
                                                                                                              jobject,
                                                                                                              jlong h) {
    rawrcam::session::releaseVideoProcessing(handle(h));
}
// The encoder prewarm is process-wide, not per session: it is the same pool the
// recording start takes from, and the property debug.rawr.video_encoder_prewarm
// decides whether anything is built at all.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_prewarmVideoEncoder(
    JNIEnv*, jobject, jint width, jint height, jint fps, jint bitrate, jint intraFrames, jint bitrateMode,
    jint maxBFrames, jint bitDepth) {
    rawrcam::video::HevcVideoEncoderSpec spec;
    spec.width = std::max(width, 0);
    spec.height = std::max(height, 0);
    spec.fps = std::max(fps, 0);
    spec.bitrate = std::max(bitrate, 0);
    spec.intraFrames = std::max(intraFrames, 1);
    spec.bitrateMode = std::max(bitrateMode, -1);
    spec.maxBFrames = std::max(maxBFrames, -1);
    spec.bitDepth = std::max(bitDepth, 0);
    // Rawr 17U fork: with APV chosen, the APV encoder is prepared (always, not only with the prewarm property):
    // starting it at the shutter cost about 10 frames of a 4K60 recording.
    if (rawrcam::video::apvSelected()) {
        spec.apv = true;
        spec.bitrate = static_cast<int>(rawrcam::video::resolvedApvBitrate(spec.width, spec.height, spec.fps));
    } else if (rawrcam::video::dolbyVisionSelected()) {
        // Rawr 17U fork: with DV chosen (it always records an HLG profile), the Dolby Vision encoder is prepared too,
        // always: built at the shutter, its first frame was lost.
        spec.hdr = 2;
    }
    rawrcam::video::VideoEncoderPrewarm::instance().warm(spec);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_releaseVideoEncoderPrewarm(
    JNIEnv*, jobject) {
    rawrcam::video::VideoEncoderPrewarm::instance().release();
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoPreviewCrop(
    JNIEnv*, jobject, jlong h, jint width, jint height, jint aspectNum, jint aspectDen, jboolean halve) {
    rawrcam::session::setVideoPreviewCropOut(handle(h), static_cast<uint32_t>(std::max(width, 0)),
                                             static_cast<uint32_t>(std::max(height, 0)),
                                             static_cast<uint32_t>(std::max(aspectNum, 0)),
                                             static_cast<uint32_t>(std::max(aspectDen, 0)), halve == JNI_TRUE);
}
// Rawr 17U fork: Open Gate's stabilisation crop (Kotlin's VideoStabCrop).
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoStabCrop(
    JNIEnv*, jobject, jlong h, jint sixtyFourths) {
    rawrcam::session::setVideoStabCrop(handle(h), static_cast<uint32_t>(std::clamp(sixtyFourths, 0, 63)));
}
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_videoStats(JNIEnv* env,
                                                                                                     jobject, jlong h) {
    return env->NewStringUTF(rawrcam::session::videoStats(handle(h)).c_str());
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setNightProbeActive(JNIEnv*,
                                                                                                          jobject, jlong h,
                                                                                                          jboolean on) {
    rawrcam::session::setNightProbeActive(handle(h), on == JNI_TRUE);
}
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_nightProbe(JNIEnv* env,
                                                                                                     jobject, jlong h) {
    return env->NewStringUTF(rawrcam::session::nightProbe(handle(h)).c_str());
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoImageSettings(
    JNIEnv*, jobject, jlong h, jboolean lensShadingEnabled, jboolean highlightEnabled, jint highlightMethod,
    jfloat highlightThreshold, jfloat highlightCompression, jint fccSteps, jfloat defringeStrength,
    jfloat waveletDenoiseStrength, jfloat waveletDenoiseDetail,
    jfloat waveletDenoiseForceY, jint waveletDenoiseScales, jboolean distortionEnabled) {
    const auto finiteClamped = [](float value, float fallback, float lo, float hi) {
        return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
    };
    rawrcam::video::VideoProcessingConfig config{};
    config.lensShadingEnabled = lensShadingEnabled == JNI_TRUE;
    config.distortionEnabled = distortionEnabled == JNI_TRUE;
    config.highlightEnabled = highlightEnabled == JNI_TRUE;
    config.highlightMethod = static_cast<uint32_t>(std::clamp(static_cast<int>(highlightMethod), 0, 1));
    config.highlightThreshold = finiteClamped(highlightThreshold, 1.0f, 0.5f, 2.0f);
    config.highlightCompression = finiteClamped(highlightCompression, 100.0f, 0.0f, 500.0f);
    config.fccSteps = static_cast<uint32_t>(std::clamp(static_cast<int>(fccSteps), 0, 1));
    config.defringeStrength = finiteClamped(defringeStrength, 0.0f, 0.0f, 1.0f);
    config.waveletDenoiseStrength = finiteClamped(waveletDenoiseStrength, 0.0f, 0.0f, 8.0f);
    config.waveletDenoiseDetail = finiteClamped(waveletDenoiseDetail, 1.0f, 0.0f, 1.8f);
    config.waveletDenoiseForceY = finiteClamped(waveletDenoiseForceY, 0.25f, 0.0f, 1.0f);
    config.waveletDenoiseScales = std::clamp(static_cast<int>(waveletDenoiseScales), 1, 7);
    rawrcam::session::setVideoImageSettings(handle(h), config);
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setRecordingFps(JNIEnv*,
                                                                                                           jobject,
                                                                                                           jlong h,
                                                                                                           jint fps) {
    return rawrcam::session::setRecordingFps(handle(h), fps) ? JNI_TRUE : JNI_FALSE;
}
// Rawr 17U fork: RAW video's monitor surface (the app's SurfaceView, sized to a camera output size); null removes it.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setRawVideoMonitor(
    JNIEnv* env, jobject, jlong h, jobject surface) {
    ANativeWindow* window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    rawrcam::session::setRawVideoMonitor(handle(h), window);
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setRawVideoMonitorActive(
    JNIEnv*, jobject, jlong h, jboolean on) {
    return rawrcam::session::setRawVideoMonitorActive(handle(h), on == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setScopeDeviceRotationDegrees(
    JNIEnv*, jobject, jlong h, jint rotation) {
    rawrcam::session::setScopeDeviceRotationDegrees(handle(h), rotation);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setCameraActive(JNIEnv*, jobject,
                                                                                                       jlong h,
                                                                                                       jboolean v) {
    rawrcam::session::setCameraActive(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPreviewForeground(JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setPreviewForeground(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setInitialConfigReady(JNIEnv*,
                                                                                                             jobject,
                                                                                                             jlong h) {
    rawrcam::session::setInitialConfigReady(handle(h));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setUiPresentationActive(JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setUiPresentationActive(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setStillCaptureInFlight(
    JNIEnv*, jobject, jlong h, jboolean begin) {
    rawrcam::session::setStillCaptureInFlight(handle(h), begin == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_flushDiagnostics(JNIEnv*,
                                                                                                        jobject,
                                                                                                        jlong h) {
    rawrcam::session::flushDiagnostics(handle(h));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_tickCameraSession(JNIEnv*,
                                                                                                         jobject,
                                                                                                         jlong h) {
    rawrcam::session::tickCameraSession(handle(h));
}
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_canRecoverStills(JNIEnv*,
                                                                                                            jobject,
                                                                                                            jlong h) {
    return rawrcam::session::canRecoverStills(handle(h)) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setVideoMode(JNIEnv*, jobject,
                                                                                                    jlong h,
                                                                                                    jboolean video,
                                                                                                    jint fps) {
    rawrcam::session::setVideoMode(handle(h), video == JNI_TRUE, fps);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setOisEnabled(JNIEnv*, jobject,
                                                                                                     jlong h,
                                                                                                     jboolean v) {
    rawrcam::session::setOisEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAntibandingMode(JNIEnv*,
                                                                                                          jobject,
                                                                                                          jlong h,
                                                                                                          jint v) {
    rawrcam::session::setAntibandingMode(handle(h), static_cast<uint8_t>(std::clamp(v, 0, 3)));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setSensedFlickerPeriodNs(
    JNIEnv*, jobject, jlong h, jlong periodNs) {
    rawrcam::session::setSensedFlickerPeriodNs(handle(h), static_cast<int64_t>(periodNs));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setRawrAutoExposure(
    JNIEnv*, jobject, jlong h, jboolean enabled, jint nightLook, jint isoMin, jint isoMax, jlong shutterStartNs,
    jlong shutterMaxNs, jfloat balanceEv, jfloat maxDigitalGainEv, jint speed, jint metering, jboolean tuned17u) {
    rawrcam::session::setRawrAutoExposure(handle(h), enabled == JNI_TRUE, nightLook, isoMin, isoMax, shutterStartNs,
                                          shutterMaxNs, balanceEv, maxDigitalGainEv, speed, metering,
                                          tuned17u == JNI_TRUE);
}
// Rawr 17U fork: lens switch while recording.
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_videoLensFits(JNIEnv* env,
                                                                                                         jobject, jlong h,
                                                                                                         jstring v) {
    return rawrcam::session::videoLensFits(handle(h), jString(env, v)) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_prewarmLens(JNIEnv* env, jobject,
                                                                                                   jlong h, jstring v) {
    rawrcam::session::prewarmLens(handle(h), jString(env, v));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setLensSwitchMode(JNIEnv*, jobject,
                                                                                                         jint mode) {
    rawrcam::camera::setLensSwitchMode(mode);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_selectLens(JNIEnv* env, jobject,
                                                                                                  jlong h, jstring v) {
    rawrcam::session::selectLens(handle(h), jString(env, v));
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setCameraProfile(JNIEnv* env, jobject, jlong h, jstring json) {
    return rawrcam::session::setCameraProfile(handle(h), jString(env, json)) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_builtInCameraProfile(JNIEnv* env, jobject) {
    const auto& profile = rawrcam::camera::deviceBuiltInCameraProfile();
    return env->NewStringUTF(rawrcam::camera::serializeCameraProfile(profile).c_str());
}
// Flat records: id, display name, description, default flag, lens document.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_deviceCameraProfiles(JNIEnv* env, jobject) {
    const auto profiles = rawrcam::camera::matchingBuiltInProfiles([](const std::string& name) {
        char value[PROP_VALUE_MAX] = {};
        __system_property_get(name.c_str(), value);
        return std::string(value);
    });
    const auto selected = rawrcam::camera::matchBuiltInProfile([](const std::string& name) {
        char value[PROP_VALUE_MAX] = {};
        __system_property_get(name.c_str(), value);
        return std::string(value);
    });
    auto result = env->NewObjectArray(profiles.size() * 5, env->FindClass("java/lang/String"), nullptr);
    jsize index = 0;
    for (const auto* p : profiles) {
        for (const auto& value : {p->profile.id, p->name, p->description,
                                 std::string(p->profile.id == selected.profileId ? "true" : "false"),
                                 rawrcam::camera::serializeCameraProfile(p->profile)}) {
            auto text = env->NewStringUTF(value.c_str());
            env->SetObjectArrayElement(result, index++, text);
            env->DeleteLocalRef(text);
        }
    }
    return result;
}

// [error, name, summary] for a lens camera profile (.dcp) file; error is empty
// when the app can use it. DCP names are free-form bytes: ASCII only, so
// NewStringUTF never sees invalid modified UTF-8.
extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_inspectCameraProfile(JNIEnv* env, jobject, jstring path) {
    std::string error;
    auto profile = rawrcam::color::loadDcp(jString(env, path), &error);
    if (profile && !profile->embeddable()) error = "This profile doesn't allow embedding in DNG files";
    if (profile && error.empty() && !rawrcam::color::dcpColorCalibration(*profile))
        error = "The profile's matrices are not invertible";
    const auto ascii = [](std::string s) {
        for (auto& c : s)
            if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7e) c = '?';
        return s;
    };
    const std::string fields[3] = {ascii(error), profile ? ascii(profile->name) : std::string(),
                                   profile ? ascii(rawrcam::color::describe(*profile)) : std::string()};
    jobjectArray out = env->NewObjectArray(3, env->FindClass("java/lang/String"), nullptr);
    for (jsize i = 0; i < 3; ++i) {
        jstring value = env->NewStringUTF(fields[i].c_str());
        env->SetObjectArrayElement(out, i, value);
        env->DeleteLocalRef(value);
    }
    return out;
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setPreferredCameraId(JNIEnv* env,
                                                                                                            jobject,
                                                                                                            jlong h,
                                                                                                            jstring v) {
    rawrcam::session::setPreferredCameraId(handle(h), jString(env, v));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPreferredAccessRoute(JNIEnv* env, jobject, jlong h, jstring v) {
    rawrcam::session::setPreferredAccessRoute(handle(h), jString(env, v));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPreferredColorMode(JNIEnv* env, jobject, jlong h, jstring v) {
    rawrcam::session::setPreferredColorMode(handle(h), jString(env, v));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setPipelineDiagnostic(JNIEnv*,
                                                                                                             jobject,
                                                                                                             jlong h,
                                                                                                             jint v) {
    rawrcam::session::setPipelineDiagnostic(handle(h), static_cast<uint32_t>(std::max(v, 0)));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setPersistentDiagnosticsEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setPersistentDiagnosticsEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPersistZslRingEnabled(JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setPersistZslRingEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT jint JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_prepareExperimentalMultiframe(
    JNIEnv*, jobject, jlong h, jint maxFrames, jint longFrames, jboolean rextureLongFrame, jboolean quadMerge) {
    return static_cast<jint>(rawrcam::session::prepareExperimentalMultiframe(
        handle(h), static_cast<uint32_t>(std::clamp(maxFrames, 2, 30)), static_cast<uint32_t>(std::clamp(longFrames, 0, 28)),
        rextureLongFrame == JNI_TRUE, quadMerge == JNI_TRUE));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setFlashMode(JNIEnv*, jobject, jlong h, jint mode) {
    rawrcam::session::setFlashMode(handle(h), mode);
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_stopLongExposureBurst(JNIEnv*, jobject, jlong h) {
    return rawrcam::session::stopLongExposureBurst(handle(h)) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_cancelPreparedMultiframeCapture(JNIEnv*, jobject, jlong h) {
    rawrcam::session::cancelPreparedMultiframeCapture(handle(h));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setInternalTraceCaptureEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setInternalTraceCaptureEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setDistortionCorrectionEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setDistortionCorrectionEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setLensShadingCorrectionEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setLensShadingCorrectionEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setHighlightReconstructionEnabled(JNIEnv*, jobject, jlong h,
                                                                                       jboolean v) {
    rawrcam::session::setHighlightReconstructionEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setMaxAePostGain(JNIEnv*,
                                                                                                        jobject,
                                                                                                        jlong h,
                                                                                                        jfloat v) {
    rawrcam::session::setMaxAePostGain(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAePriorityDisabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setAePriorityDisabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setFaceDetectionEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setFaceDetectionEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAutoMinFps(JNIEnv*, jobject,
                                                                                                     jlong h, jint v) {
    rawrcam::session::setAutoMinFps(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPostGainKneeWidthEv(JNIEnv*, jobject, jlong h, jfloat v) {
    rawrcam::session::setPostGainKneeWidthEv(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAutoKeyMode(JNIEnv*, jobject,
                                                                                                      jlong h, jint v) {
    rawrcam::session::setAutoKeyMode(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setLocalTone(
    JNIEnv*, jobject, jlong h, jfloat shadowsEv, jfloat highlightsEv, jfloat sigma, jint coarsestMip, jboolean boostLocalContrast,
    jfloat shadowDetail) {
    rawrcam::session::setLocalTone(handle(h), shadowsEv, highlightsEv, sigma, static_cast<unsigned>(coarsestMip), boostLocalContrast == JNI_TRUE,
                                   shadowDetail);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setExpectedMergeFrames(
    JNIEnv*, jobject, jlong h, jint frames) {
    rawrcam::session::setExpectedMergeFrames(handle(h), static_cast<uint32_t>(std::clamp(frames, 1, 30)));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setExperimentalZeroCopy(JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setExperimentalZeroCopy(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setExperimentalMultiframeEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setExperimentalMultiframeEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setHdrPlusHeadroomMaxEv(
    JNIEnv*, jobject, jlong h, jfloat v) {
    rawrcam::session::setHdrPlusHeadroomMaxEv(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setPersistentEngineEnabled(JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setPersistentEngineEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setCpuRawCopyProbeFrames(JNIEnv*, jobject, jlong h, jint v) {
    rawrcam::session::setCpuRawCopyProbeFrames(handle(h), static_cast<uint32_t>(std::max(v, 0)));
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setMonitoringOverlay(
    JNIEnv*, jobject, jlong h, jint mode, jfloat sensitivity) {
    rawrcam::session::setMonitoringOverlay(handle(h), static_cast<uint32_t>(std::max(mode, 0)), sensitivity);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setScopePresentationState(
    JNIEnv* env, jobject, jlong h, jintArray types, jintArray modes, jintArray rotations, jfloatArray rects) {
    rawrcam::monitoring::ScopePresentationState state{};
    if (types && modes && rotations && rects && env->GetArrayLength(types) >= 3 && env->GetArrayLength(modes) >= 3 &&
        env->GetArrayLength(rotations) >= 3 && env->GetArrayLength(rects) >= 15) {
        jint tv[3]{};
        jint mv[3]{};
        jint qv[3]{};
        jfloat rv[15]{};
        env->GetIntArrayRegion(types, 0, 3, tv);
        env->GetIntArrayRegion(modes, 0, 3, mv);
        env->GetIntArrayRegion(rotations, 0, 3, qv);
        env->GetFloatArrayRegion(rects, 0, 15, rv);
        for (uint32_t i = 0; i < 3; ++i) {
            const int t = std::clamp(static_cast<int>(tv[i]), 0, 2);
            state.placements[i].type = static_cast<rawrcam::monitoring::ScopeType>(t);
            const auto finiteUnit = [](float value) noexcept {
                return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
            };
            state.placements[i].x = finiteUnit(rv[i * 5 + 0]);
            state.placements[i].y = finiteUnit(rv[i * 5 + 1]);
            state.placements[i].width = finiteUnit(rv[i * 5 + 2]);
            state.placements[i].height = finiteUnit(rv[i * 5 + 3]);
            state.placements[i].cornerRadius = std::clamp(finiteUnit(rv[i * 5 + 4]), 0.0f, 0.5f);
            // 0 luma, 1 RGB, 2 parade (Rawr 17U fork)
            state.placements[i].variant = static_cast<uint32_t>(std::clamp(static_cast<int>(mv[i]), 0, 2));
            state.placements[i].presentationQuarterTurns =
                static_cast<uint32_t>(((static_cast<int>(qv[i]) % 4) + 4) % 4);
        }
    }
    rawrcam::session::setScopePresentationState(handle(h), state);
}
static std::optional<spektrafilm_native::FilmLook> decodeFilmLook(JNIEnv* env, jfloatArray values, jintArray enums) {
    constexpr jsize kFloatCount = 98;
    constexpr jsize kIntCount = 27;
    if (!values || !enums || env->GetArrayLength(values) != kFloatCount || env->GetArrayLength(enums) != kIntCount) {
        return std::nullopt;
    }
    jfloat f[kFloatCount];
    jint e[kIntCount];
    env->GetFloatArrayRegion(values, 0, kFloatCount, f);
    env->GetIntArrayRegion(enums, 0, kIntCount, e);
    for (jsize i = 0; i < kFloatCount; ++i) {
        if (!std::isfinite(f[i])) return std::nullopt;
    }
    spektrafilm_native::FilmLook look{};
    look.filmExposureEv = f[0];
    look.printExposureEv = f[1];
    look.filmPushPullStops = f[2];
    look.filmGamma = f[3];
    look.printPushPullStops = f[4];
    look.printGamma = f[5];
    look.printShadowShape = f[6];
    look.printHighlightShape = f[7];
    look.negativeBleachBypassAmount = f[8];
    look.negativeLeucoCyanCoupling = f[9];
    look.printBleachBypassAmount = f[10];
    look.preflashExposure = f[11];
    look.preflashMFilterShift = f[12];
    look.preflashYFilterShift = f[13];
    look.filterC = f[14];
    look.filterMShift = f[15];
    look.filterYShift = f[16];
    look.printerLightsR = f[17];
    look.printerLightsG = f[18];
    look.printerLightsB = f[19];
    look.enlargerScale = f[20];
    look.enlargerOffsetXPercent = f[21];
    look.enlargerOffsetYPercent = f[22];
    look.grainAmount = f[23];
    look.grainSaturation = f[24];
    look.grainParticleAreaUm2 = f[25];
    look.grainParticleScaleR = f[26];
    look.grainParticleScaleG = f[27];
    look.grainParticleScaleB = f[28];
    look.grainParticleScaleLayer0 = f[29];
    look.grainParticleScaleLayer1 = f[30];
    look.grainParticleScaleLayer2 = f[31];
    look.grainDensityMinR = f[32];
    look.grainDensityMinG = f[33];
    look.grainDensityMinB = f[34];
    look.grainUniformityR = f[35];
    look.grainUniformityG = f[36];
    look.grainUniformityB = f[37];
    look.grainFinalBlurUm = f[38];
    look.grainBlurDyeCloudsUm = f[39];
    look.grainMicroStructureScale = f[40];
    look.grainMicroStructureSigmaNm = f[41];
    look.cameraUvCutNm = f[42];
    look.cameraIrCutNm = f[43];
    look.dirCouplersAmount = std::clamp(f[44], 0.0f, 1.0f);
    look.dirCouplersDiffusionUm = f[45];
    look.dirCouplersDiffusionTailUm = f[46];
    look.dirCouplersDiffusionTailWeight = f[47];
    look.dirCouplersInhibitionSameLayer = f[48];
    look.dirCouplersInhibitionInterlayer = f[49];
    look.dirCouplersGammaSameLayerR = f[50];
    look.dirCouplersGammaSameLayerG = f[51];
    look.dirCouplersGammaSameLayerB = f[52];
    look.dirCouplersGammaRToG = f[53];
    look.dirCouplersGammaRToB = f[54];
    look.dirCouplersGammaGToR = f[55];
    look.dirCouplersGammaGToB = f[56];
    look.dirCouplersGammaBToR = f[57];
    look.dirCouplersGammaBToG = f[58];
    look.scannerWhiteLevel = f[59];
    look.scannerBlackLevel = f[60];
    look.glarePercent = f[61];
    look.glareRoughness = f[62];
    look.glareBlur = f[63];
    look.scannerMtf50LpMm = f[64];
    look.scannerUnsharpRadiusUm = f[65];
    look.scannerUnsharpAmount = f[66];
    look.scatterAmount = f[67];
    look.scatterScale = f[68];
    look.halationAmount = f[69];
    look.halationScale = f[70];
    look.halationStrengthR = f[71];
    look.halationStrengthG = f[72];
    look.halationStrengthB = f[73];
    look.halationFirstSigmaUmR = f[74];
    look.halationFirstSigmaUmG = f[75];
    look.halationFirstSigmaUmB = f[76];
    look.halationBoostEv = f[77];
    look.halationBoostRange = f[78];
    look.halationProtectEv = f[79];
    look.cameraDiffusionStrength = f[80];
    look.cameraDiffusionSpatialScale = f[81];
    look.cameraDiffusionHaloWarmth = f[82];
    look.cameraDiffusionCoreIntensity = f[83];
    look.cameraDiffusionCoreSize = f[84];
    look.cameraDiffusionHaloIntensity = f[85];
    look.cameraDiffusionHaloSize = f[86];
    look.cameraDiffusionBloomIntensity = f[87];
    look.cameraDiffusionBloomSize = f[88];
    look.printDiffusionStrength = f[89];
    look.printDiffusionSpatialScale = f[90];
    look.printDiffusionHaloWarmth = f[91];
    look.printDiffusionCoreIntensity = f[92];
    look.printDiffusionCoreSize = f[93];
    look.printDiffusionHaloIntensity = f[94];
    look.printDiffusionHaloSize = f[95];
    look.printDiffusionBloomIntensity = f[96];
    look.printDiffusionBloomSize = f[97];
    look.film = e[0];
    look.paper = e[1];
    look.inputColorSpace = e[2];
    look.outputColorSpace = e[3];
    look.rgbToRawMethod = e[4];
    look.filmPushPullMode = e[5];
    look.printerLightsGang = e[6] != 0;
    look.printerLightCalibration = e[7] != 0;
    look.grainEnabled = e[8] != 0;
    look.grainModel = e[9];
    look.filmFormat = e[10];
    look.grainSublayersEnabled = e[11] != 0;
    look.grainSubLayerCount = e[12];
    look.grainSeed = static_cast<uint32_t>(e[13]);
    look.grainAnimate = e[14] != 0;
    look.cameraUvFilterEnabled = e[15] != 0;
    look.cameraIrFilterEnabled = e[16] != 0;
    look.process = e[17];
    look.scanNegativeInvert = e[18] != 0;
    look.scannerEnabled = e[19] != 0;
    look.scannerWhiteCorrection = e[20] != 0;
    look.scannerBlackCorrection = e[21] != 0;
    look.halationEnabled = e[22] != 0;
    look.cameraDiffusionEnabled = e[23] != 0;
    look.cameraDiffusionFamily = e[24];
    look.printDiffusionEnabled = e[25] != 0;
    look.printDiffusionFamily = e[26];
    return look;
}
static void freezeCaptureIntent(JNIEnv* env, rawrcam::encoding::dng::DngCaptureContext& context, jfloatArray toneValues,
                                jfloatArray filmValues, jintArray filmEnums, bool filmEnabled) {
    if (auto film = decodeFilmLook(env, filmValues, filmEnums))
        context.captureFilm = std::make_shared<spektrafilm_native::FilmLook>(*film);
    context.captureFilmEnabled = filmEnabled;
    if (toneValues && env->GetArrayLength(toneValues) >= 9) {
        jfloat values[9];
        env->GetFloatArrayRegion(toneValues, 0, 9, values);
        auto tone = tonemap::TonemapPresets::NeutralBaseline().params;
        tone.exposureEV = values[0];
        tone.blackPointEV = values[1];
        tone.shadowLiftEV = values[2];
        tone.midtoneLiftEV = values[3];
        tone.contrast = values[4];
        tone.whitePointEV = values[5];
        tone.highlightBiasEV = values[6];
        tone.saturation = values[7];
        tone.vibrance = values[8];
        // Optional AgX tail after the three highlight values: the
        // tonemap_integration::kAgxControlCount controls.
        constexpr jsize kAgxOffset = 12;
        constexpr auto kAgxCount = static_cast<jsize>(rawrcam::tonemap_integration::kAgxControlCount);
        if (env->GetArrayLength(toneValues) >= kAgxOffset + kAgxCount) {
            jfloat agx[kAgxCount];
            env->GetFloatArrayRegion(toneValues, kAgxOffset, kAgxCount, agx);
            (void)rawrcam::tonemap_integration::agxFromControls(agx, &tone.agx);
        }
        context.captureTone = std::make_shared<tonemap::TonemapParams>(tone);
    }
}
static void fillHighlightIntent(JNIEnv* env, rawrcam::capture::JpegCaptureRequest& jpeg, jfloatArray toneValues) {
    // The first nine values are the stable tone contract; three optional values
    // carry the still highlight method and its RawTherapee controls.
    if (!toneValues || env->GetArrayLength(toneValues) < 12) return;
    jfloat values[3];
    env->GetFloatArrayRegion(toneValues, 9, 3, values);
    jpeg.develop.highlightReconstructionMethod = std::isfinite(values[0]) && values[0] >= 0.5f ? 1u : 0u;
    jpeg.develop.highlightThreshold = std::isfinite(values[1]) ? std::clamp(values[1], 0.5f, 2.0f) : 1.0f;
    jpeg.develop.highlightCompression = std::isfinite(values[2]) ? std::clamp(values[2], 0.0f, 300.0f) : 45.0f;
}
// A DNG written without a JPEG has no render to describe, but it still records the look the capture was taken with
// (the recipe's look text), so the metadata says what a render of it would apply.
static void describeLookForDng(JNIEnv* env, rawrcam::encoding::dng::DngCaptureContext& dng, jstring captureRecipe) {
    if (!captureRecipe) return;
    rawrcam::jni::Json recipe(env, captureRecipe);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return;
    }
    if (!recipe.flag("lookEngine", false)) return;
    rawrcam::encoding::ToneParameters tone;
    tone.lookDescription = recipe.text("lookDescription");
    if (tone.lookDescription.empty()) return;
    tone.exposureEV = dng.captureTone ? dng.captureTone->exposureEV : 0.0f;
    dng.imageDescription = std::string(rawrcam::encoding::kCapturedWith) + "\nSingle frame\n\nPARAMETERS\n" +
                           rawrcam::encoding::formatLookParameters(tone, false);
}
// Capture sharpening travels in the capture recipe (render intent, also
// frozen into the DNG so the Renderer starts from the captured level).
static void fillCaptureSharpening(JNIEnv* env, rawrcam::capture::JpegCaptureRequest& jpeg, jstring captureRecipe) {
    if (!captureRecipe) return;
    rawrcam::jni::Json recipe(env, captureRecipe);
    if (env->ExceptionCheck()) {  // malformed recipe: keep the stage off
        env->ExceptionClear();
        return;
    }
    jpeg.develop.captureSharpenIterations = rawrcam::jni::captureSharpenIterations(recipe);
    jpeg.develop.captureSharpenFineDetail = rawrcam::jni::captureSharpenFineDetail(recipe);
    jpeg.develop.multiframeNativeRgb = recipe.flag("rextureNativeRgb", false);
    jpeg.develop.look = rawrcam::jni::readLook(recipe);
    rawrcam::jni::readLookDescription(recipe, jpeg.develop);
}
static std::optional<tinydng_gps> captureGps(JNIEnv* env, jobject value) {
    const auto gps = rawrcam::jni::readCaptureGps(env, value);
    if (!gps) return std::nullopt;
    auto record = rawrcam::metadata::makeGps(gps->latitude, gps->longitude, gps->altitude, gps->accuracy,
                                             gps->fixTimeMillis, gps->providerCode);
    if (record && gps->imageDirectionDeg)
        record = rawrcam::metadata::withImageDirection(*record, *gps->imageDirectionDeg, gps->imageDirectionTrue ? 'T' : 'M');
    return record;
}

// {pitch, roll} in degrees, NaN roll = absent; null array = no level was measured.
static std::optional<rawrcam::metadata::CaptureLevel> captureLevel(JNIEnv* env, jfloatArray value) {
    if (!value || env->GetArrayLength(value) < 2) return std::nullopt;
    float v[2];
    env->GetFloatArrayRegion(value, 0, 2, v);
    return rawrcam::metadata::captureLevelFromValues(v, 2);
}

// {lux, cctK, flickerHz, flickerRawHz, tofDistanceMm, pressureHpa}, NaN = unknown; null = no auxiliary sensors.
static std::optional<rawrcam::metadata::CaptureAmbient> captureAmbient(JNIEnv* env, jfloatArray value) {
    if (!value) return std::nullopt;
    const jsize count = std::min<jsize>(env->GetArrayLength(value), 6);
    if (count < 4) return std::nullopt;
    float v[6];
    env->GetFloatArrayRegion(value, 0, count, v);
    return rawrcam::metadata::captureAmbientFromValues(v, static_cast<std::size_t>(count));
}

extern "C" JNIEXPORT jlong JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_requestRawStillCapture(
    JNIEnv* env, jobject, jlong h, jint dngFd, jint jpegFd, jint jpegQuality, jint jpegSubsampling,
    jboolean pipelineDiagnosticsEnabled, jint colorRenderProfile, jstring importedLutProfileId,
    jstring rendererDisplayName, jint demosaicAlgorithm, jboolean dualAutoContrast, jfloat dualContrastPercent,
    jint fccSteps, jboolean lensShadingCorrectionEnabled, jboolean highlightReconstructionEnabled, jint rotation,
    jlong wallClockMillis, jint utcOffsetMinutes, jstring make, jstring model, jstring dngDisplayName,
    jstring jpegDisplayName, jboolean distortionCorrectionEnabled, jstring filmDescription, jboolean defringeEnabled,
    jfloat defringeStrength, jfloat defringeEdgeThreshold, jfloat defringeLumaFloor, jintArray denoiseModes,
    jfloatArray denoiseStrengths, jstring captureRecipe, jfloatArray captureTone, jfloatArray captureFilmValues,
    jintArray captureFilmEnums, jboolean captureFilmEnabled, jboolean ultraHdrEnabled, jint ultraHdrGainmapQuality,
    jint dngCompression, jobject gps, jfloatArray level, jfloatArray ambient) {
    const std::string deviceMake = jString(env, make);
    const std::string deviceModel = jString(env, model);
    const DenoiseIntent denoise = parseDenoiseSpec(env, denoiseModes, denoiseStrengths);
    rawrcam::encoding::dng::DngCaptureContext dng =
        makeDngContext(dngFd, rotation, static_cast<int64_t>(wallClockMillis), static_cast<int16_t>(utcOffsetMinutes),
                       deviceMake, deviceModel, jString(env, dngDisplayName));
    dng.compression = dngCompression == 1 ? rawrcam::encoding::dng::DngCompression::Uncompressed
                                          : rawrcam::encoding::dng::DngCompression::LosslessJpeg;
    dng.processingRecipe = jString(env, captureRecipe);
    dng.gps = captureGps(env, gps);
    dng.level = captureLevel(env, level);
    dng.ambient = captureAmbient(env, ambient);
    dng.appLensShadingCorrection = lensShadingCorrectionEnabled == JNI_TRUE;
    dng.appDistortionCorrection = distortionCorrectionEnabled == JNI_TRUE;
    freezeCaptureIntent(env, dng, captureTone, captureFilmValues, captureFilmEnums, captureFilmEnabled == JNI_TRUE);
    describeLookForDng(env, dng, captureRecipe);
    rawrcam::capture::JpegCaptureRequest jpeg{};
    fillJpegContext(env, jpeg, jpegFd, rotation, static_cast<int64_t>(wallClockMillis),
                    static_cast<int16_t>(utcOffsetMinutes), dng.deviceMake, deviceModel, jpegDisplayName,
                    jpegQuality, pipelineDiagnosticsEnabled, colorRenderProfile, importedLutProfileId,
                    rendererDisplayName, demosaicAlgorithm, dualAutoContrast, dualContrastPercent, fccSteps,
                    lensShadingCorrectionEnabled, highlightReconstructionEnabled, jpegSubsampling,
                    distortionCorrectionEnabled, filmDescription, defringeEnabled, defringeStrength,
                    defringeEdgeThreshold, defringeLumaFloor, denoise, ultraHdrEnabled, ultraHdrGainmapQuality);
    fillHighlightIntent(env, jpeg, captureTone);
    fillCaptureSharpening(env, jpeg, captureRecipe);
    jpeg.output.gps = dng.gps;
    jpeg.output.level = dng.level;
    jpeg.output.ambient = dng.ambient;
    jpeg.output.processingRecipe = dng.processingRecipe;  // Rawr 17U fork: the recipe in the JPEG too.
    return static_cast<jlong>(rawrcam::session::requestRawStillCapture(handle(h), std::move(dng), std::move(jpeg)));
}
extern "C" JNIEXPORT jlong JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_startPreparedMultiframeCapture(
    JNIEnv* env, jobject, jlong h, jint baseDngFd, jint mergedDngFd, jint jpegFd, jint jpegQuality,
    jint jpegSubsampling, jboolean pipelineDiagnosticsEnabled, jint colorRenderProfile, jstring importedLutProfileId,
    jstring rendererDisplayName, jint demosaicAlgorithm, jboolean dualAutoContrast, jfloat dualContrastPercent,
    jint fccSteps, jboolean lensShadingCorrectionEnabled, jboolean highlightReconstructionEnabled, jint rotation,
    jlong wallClockMillis, jint utcOffsetMinutes, jstring make, jstring model, jstring baseDngDisplayName,
    jstring mergedDngDisplayName, jstring jpegDisplayName, jboolean dumpRzslRequested, jfloatArray tuningValues,
    jint baseFrameMode, jboolean distortionCorrectionEnabled, jstring filmDescription, jboolean defringeEnabled,
    jfloat defringeStrength, jfloat defringeEdgeThreshold, jfloat defringeLumaFloor, jintArray denoiseModes,
    jfloatArray denoiseStrengths, jstring captureRecipe, jfloatArray captureTone, jfloatArray captureFilmValues,
    jintArray captureFilmEnums, jboolean captureFilmEnabled, jboolean ultraHdrEnabled, jint ultraHdrGainmapQuality,
    jint dngCompression, jobject gps, jfloatArray level, jfloatArray ambient, jlong pressedAtNs) {
    const std::string deviceMake = jString(env, make);
    const std::string deviceModel = jString(env, model);
    const DenoiseIntent denoise = parseDenoiseSpec(env, denoiseModes, denoiseStrengths);
    rawrcam::encoding::dng::DngCaptureContext base = makeDngContext(
        baseDngFd, rotation, static_cast<int64_t>(wallClockMillis), static_cast<int16_t>(utcOffsetMinutes), deviceMake,
        deviceModel, jString(env, baseDngDisplayName));
    base.compression = dngCompression == 1 ? rawrcam::encoding::dng::DngCompression::Uncompressed
                                           : rawrcam::encoding::dng::DngCompression::LosslessJpeg;
    base.sourceRole = "base";
    base.processingRecipe = jString(env, captureRecipe);
    base.gps = captureGps(env, gps);
    base.level = captureLevel(env, level);
    base.ambient = captureAmbient(env, ambient);
    base.appLensShadingCorrection = lensShadingCorrectionEnabled == JNI_TRUE;
    base.appDistortionCorrection = distortionCorrectionEnabled == JNI_TRUE;
    freezeCaptureIntent(env, base, captureTone, captureFilmValues, captureFilmEnums, captureFilmEnabled == JNI_TRUE);
    rawrcam::encoding::dng::DngCaptureContext merged = base;
    merged.outputFd = rawrcam::encoding::OutputFd(mergedDngFd);
    merged.sourceRole = "merged";
    merged.displayName = jString(env, mergedDngDisplayName);
    rawrcam::capture::JpegCaptureRequest jpeg{};
    fillJpegContext(env, jpeg, jpegFd, rotation, static_cast<int64_t>(wallClockMillis),
                    static_cast<int16_t>(utcOffsetMinutes), deviceMake, deviceModel, jpegDisplayName, jpegQuality,
                    pipelineDiagnosticsEnabled, colorRenderProfile, importedLutProfileId, rendererDisplayName,
                    demosaicAlgorithm, dualAutoContrast, dualContrastPercent, fccSteps, lensShadingCorrectionEnabled,
                    highlightReconstructionEnabled, jpegSubsampling, distortionCorrectionEnabled, filmDescription,
                    defringeEnabled, defringeStrength, defringeEdgeThreshold, defringeLumaFloor, denoise,
                    ultraHdrEnabled, ultraHdrGainmapQuality);
    fillHighlightIntent(env, jpeg, captureTone);
    fillCaptureSharpening(env, jpeg, captureRecipe);
    jpeg.develop.multiframeChromaDenoise = multiframeChromaDenoise(env, tuningValues);
    jpeg.output.gps = base.gps;
    jpeg.output.level = base.level;
    jpeg.output.ambient = base.ambient;
    jpeg.output.processingRecipe = base.processingRecipe;  // Rawr 17U fork: the recipe in the JPEG too.
    jpeg.output.pressedAtBoottimeNs = static_cast<int64_t>(pressedAtNs);
    auto baseMode = rawrcam::capture::multiframe::MultiframeBaseFrameMode::Sharpest;
    if (baseFrameMode == 0) baseMode = rawrcam::capture::multiframe::MultiframeBaseFrameMode::Middle;
    return static_cast<jlong>(rawrcam::session::startPreparedMultiframeCapture(
        handle(h), std::move(base), std::move(merged), std::move(jpeg), dumpRzslRequested == JNI_TRUE,
        multiframeTuning(env, tuningValues), baseMode));
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_pollDngWriteCompletion(JNIEnv* env, jobject, jlong h) {
    auto s = rawrcam::session::pollDngWriteCompletion(handle(h));
    return env->NewStringUTF(s.c_str());
}
extern "C" JNIEXPORT jboolean JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_stillCaptureHoldsCamera(JNIEnv*, jobject, jlong h) {
    return rawrcam::session::stillCaptureHoldsCamera(handle(h)) ? JNI_TRUE : JNI_FALSE;
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_pollJpegWriteCompletion(JNIEnv* env, jobject, jlong h) {
    auto s = rawrcam::session::pollJpegWriteCompletion(handle(h));
    return env->NewStringUTF(s.c_str());
}
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_runHighlightReplay(
    JNIEnv* env, jobject, jlong h, jstring inputPath) {
    auto r = rawrcam::session::runHighlightReplay(handle(h), jString(env, inputPath));
    return env->NewStringUTF(r.c_str());
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_exportCameraControls(JNIEnv* env, jobject, jlong h) {
    auto s = rawrcam::session::exportCameraControls(handle(h));
    return env->NewStringUTF(s.c_str());
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_importCameraControls(JNIEnv* env, jobject, jlong h, jstring text,
                                                                                jboolean applyOpen) {
    rawrcam::session::importCameraControls(handle(h), jString(env, text), applyOpen == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_resetCameraControls(JNIEnv*, jobject, jlong h, jboolean all) {
    rawrcam::session::resetCameraControls(handle(h), all == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setSharedCameraControls(JNIEnv*, jobject, jlong h, jboolean shared) {
    rawrcam::session::setSharedCameraControls(handle(h), shared == JNI_TRUE);
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_cameraControlSnapshot(JNIEnv* env, jobject, jlong h) {
    auto s = rawrcam::session::cameraControlSnapshot(handle(h));
    return env->NewStringUTF(s.c_str());
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_cameraVideoCapabilitiesSnapshot(JNIEnv* env, jobject) {
    const auto snapshot = rawrcam::camera::cameraVideoCapabilitiesSnapshot();
    return env->NewStringUTF(snapshot.c_str());
}
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_probeCameras(JNIEnv* env,
                                                                                                     jobject) {
    return env->NewStringUTF(rawrcam::camera::probeCamerasJson().c_str());
}
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_probeCameraKeys(
    JNIEnv* env, jobject, jstring cameraId, jobjectArray names) {
    std::vector<std::string> keyNames;
    const jsize count = names ? env->GetArrayLength(names) : 0;
    for (jsize i = 0; i < count; ++i) {
        auto* name = static_cast<jstring>(env->GetObjectArrayElement(names, i));
        keyNames.push_back(jString(env, name));
        env->DeleteLocalRef(name);
    }
    return env->NewStringUTF(rawrcam::camera::probeCameraKeysJson(jString(env, cameraId), keyNames).c_str());
}
extern "C" JNIEXPORT jint JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_videoRotationDegrees(JNIEnv*, jobject, jlong h, jint degrees) {
    return rawrcam::session::videoRotationDegrees(handle(h), degrees);
}
extern "C" JNIEXPORT jstring JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_faceDetectionsSnapshot(JNIEnv* env, jobject, jlong h) {
    auto s = rawrcam::session::faceDetectionsSnapshot(handle(h));
    return env->NewStringUTF(s.c_str());
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setExposureMode(JNIEnv*, jobject,
                                                                                                       jlong h,
                                                                                                       jint v) {
    rawrcam::session::setExposureMode(handle(h), v);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setManualExposureTimeNs(JNIEnv*, jobject, jlong h, jlong v) {
    rawrcam::session::setManualExposureTimeNs(handle(h), static_cast<int64_t>(v));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setShutterAngleDegrees(
    JNIEnv*, jobject, jlong h, jdouble degrees) {
    rawrcam::session::setShutterAngleDegrees(handle(h), degrees);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setManualSensitivity(JNIEnv*,
                                                                                                            jobject,
                                                                                                            jlong h,
                                                                                                            jint v) {
    rawrcam::session::setManualSensitivity(handle(h), static_cast<int32_t>(v));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setExposureCompensationSteps(JNIEnv*, jobject, jlong h, jint v) {
    rawrcam::session::setExposureCompensationSteps(handle(h), static_cast<int32_t>(v));
}
// Rawr 17U fork: the tele's optical zoom position (3.2 = 75 mm to 4.3 = 100 mm); <= 0 gives the profile's value back.
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setOpticalZoomCode(JNIEnv*, jobject, jlong h, jdouble code) {
    rawrcam::session::setOpticalZoomCode(handle(h), static_cast<double>(code));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setWhiteBalanceMode(
    JNIEnv*, jobject, jlong h, jint v, jlong requestId) {
    rawrcam::session::setWhiteBalanceMode(handle(h), v, requestId);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setWhiteBalanceTempTint(
    JNIEnv*, jobject, jlong h, jint temperatureK, jint tint, jint editedAxes, jlong requestId) {
    rawrcam::session::setWhiteBalanceTempTint(handle(h), temperatureK, tint, editedAxes, requestId);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setWhiteBalanceLocked(
    JNIEnv*, jobject, jlong h, jint temperatureK, jint tint, jlong requestId) {
    rawrcam::session::setWhiteBalanceLocked(handle(h), temperatureK, tint, requestId);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_pickWhiteBalance(
    JNIEnv*, jobject, jlong h, jfloat x, jfloat y) {
    rawrcam::session::pickWhiteBalance(handle(h), static_cast<float>(x), static_cast<float>(y));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setSpotAeTarget(
    JNIEnv*, jobject, jlong h, jboolean active, jfloat x, jfloat y) {
    rawrcam::session::setSpotAeTarget(handle(h), active == JNI_TRUE, static_cast<float>(x), static_cast<float>(y));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setFocusMode(JNIEnv*, jobject,
                                                                                                    jlong h, jint v,
                                                                                                    jfloat x, jfloat y,
                                                                                                    jlong requestId) {
    rawrcam::session::setFocusMode(handle(h), v, x, y, static_cast<uint64_t>(requestId));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_focusAt(JNIEnv*, jobject,
                                                                                               jlong h, jfloat x,
                                                                                               jfloat y,
                                                                                               jlong requestId) {
    rawrcam::session::focusAt(handle(h), x, y, static_cast<uint64_t>(requestId));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_clearTapAf(JNIEnv*, jobject,
                                                                                                  jlong h,
                                                                                                  jlong requestId) {
    rawrcam::session::clearTapAf(handle(h), static_cast<uint64_t>(requestId));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setManualFocusNormalized(
    JNIEnv*, jobject, jlong h, jfloat v, jlong requestId) {
    rawrcam::session::setManualFocusNormalized(handle(h), v, static_cast<uint64_t>(requestId));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setQuickToneNativeValue(
    JNIEnv*, jobject, jlong h, jint target, jfloat v) {
    rawrcam::session::setQuickToneNativeValue(handle(h), target, v);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setColorRenderProfile(
    JNIEnv* env, jobject, jlong h, jint v, jstring profileId) {
    rawrcam::session::setColorRenderProfile(handle(h), static_cast<uint32_t>(std::max(v, 0)), jString(env, profileId));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setLookEngineEnabled(
    JNIEnv*, jobject, jlong h, jboolean v) {
    rawrcam::session::setLookEngineEnabled(handle(h), v == JNI_TRUE);
}
// Look engine look: look_controls::kCount values (tonemap/LookSpec.h) + the Look LUT's imported profile id.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setLook(
    JNIEnv* env, jobject, jlong h, jfloatArray controls, jstring lookLutId) {
    rawrcam::tonemap_integration::LookSpec spec{};
    if (controls) {
        const jsize n = std::min<jsize>(env->GetArrayLength(controls),
                                        static_cast<jsize>(rawrcam::tonemap_integration::look_controls::kCount));
        spec.controls.resize(static_cast<size_t>(n));
        env->GetFloatArrayRegion(controls, 0, n, spec.controls.data());
    }
    spec.lookLutId = jString(env, lookLutId);
    rawrcam::session::setLook(handle(h), std::move(spec));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setTonemapParameters(
    JNIEnv*, jobject, jlong h, jfloat a, jfloat b, jfloat c, jfloat d, jfloat e, jfloat f, jfloat g, jfloat i,
    jfloat j) {
    rawrcam::session::setTonemapParameters(handle(h), a, b, c, d, e, f, g, i, j);
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAgxParameters(
    JNIEnv* env, jobject, jlong h, jfloatArray controls) {
    constexpr auto kCount = static_cast<jsize>(rawrcam::tonemap_integration::kAgxControlCount);
    if (!controls || env->GetArrayLength(controls) != kCount) return;
    float values[kCount];
    env->GetFloatArrayRegion(controls, 0, kCount, values);
    rawrcam::session::setAgxParameters(handle(h), values);
}
// Film simulation (neutral naming; Experimental placement is UI-only).
// Float array contract (must be FILM_LOOK_FLOAT_COUNT):
// 0 filmExposureEv, 1 printExposureEv, 2 filmPushPullStops, 3 filmGamma,
// 4 printPushPullStops, 5 printGamma, 6 printShadowShape, 7 printHighlightShape,
// 8 negativeBleachBypassAmount, 9 negativeLeucoCyanCoupling, 10 printBleachBypassAmount,
// 11 preflashExposure, 12 preflashMFilterShift, 13 preflashYFilterShift,
// 14 filterC, 15 filterMShift, 16 filterYShift,
// 17 printerLightsR, 18 printerLightsG, 19 printerLightsB,
// 20 enlargerScale, 21 enlargerOffsetXPercent, 22 enlargerOffsetYPercent,
// 23 grainAmount, 24 grainSaturation, 25 grainParticleAreaUm2,
// 26 grainParticleScaleR, 27 grainParticleScaleG, 28 grainParticleScaleB,
// 29 grainParticleScaleLayer0, 30 grainParticleScaleLayer1, 31 grainParticleScaleLayer2,
// 32 grainDensityMinR, 33 grainDensityMinG, 34 grainDensityMinB,
// 35 grainUniformityR, 36 grainUniformityG, 37 grainUniformityB,
// 38 grainFinalBlurUm, 39 grainBlurDyeCloudsUm,
// 40 grainMicroStructureScale, 41 grainMicroStructureSigmaNm,
// 42 cameraUvCutNm, 43 cameraIrCutNm,
// 44 dirCouplersAmount, 45 dirCouplersDiffusionUm, 46 dirCouplersDiffusionTailUm,
// 47 dirCouplersDiffusionTailWeight, 48 dirCouplersInhibitionSameLayer,
// 49 dirCouplersInhibitionInterlayer, 50 dirCouplersGammaSameLayerR,
// 51 dirCouplersGammaSameLayerG, 52 dirCouplersGammaSameLayerB,
// 53 dirCouplersGammaRToG, 54 dirCouplersGammaRToB, 55 dirCouplersGammaGToR,
// 56 dirCouplersGammaGToB, 57 dirCouplersGammaBToR, 58 dirCouplersGammaBToG,
// 59 scannerWhiteLevel, 60 scannerBlackLevel, 61 glarePercent,
// 62 glareRoughness, 63 glareBlur, 64 scannerMtf50LpMm,
// 65 scannerUnsharpRadiusUm, 66 scannerUnsharpAmount,
// 67 scatterAmount, 68 scatterScale, 69 halationAmount, 70 halationScale,
// 71 halationStrengthR, 72 halationStrengthG, 73 halationStrengthB,
// 74 halationFirstSigmaUmR, 75 halationFirstSigmaUmG, 76 halationFirstSigmaUmB,
// 77 halationBoostEv, 78 halationBoostRange, 79 halationProtectEv,
// 80 cameraDiffusionStrength, 81 cameraDiffusionSpatialScale,
// 82 cameraDiffusionHaloWarmth, 83 cameraDiffusionCoreIntensity,
// 84 cameraDiffusionCoreSize, 85 cameraDiffusionHaloIntensity,
// 86 cameraDiffusionHaloSize, 87 cameraDiffusionBloomIntensity,
// 88 cameraDiffusionBloomSize,
// 89 printDiffusionStrength, 90 printDiffusionSpatialScale,
// 91 printDiffusionHaloWarmth, 92 printDiffusionCoreIntensity,
// 93 printDiffusionCoreSize, 94 printDiffusionHaloIntensity,
// 95 printDiffusionHaloSize, 96 printDiffusionBloomIntensity,
// 97 printDiffusionBloomSize.
// Int array contract (must be FILM_LOOK_INT_COUNT):
// 0 film, 1 paper, 2 inputColorSpace, 3 outputColorSpace, 4 rgbToRawMethod,
// 5 filmPushPullMode, 6 printerLightsGang, 7 printerLightCalibration,
// 8 grainEnabled, 9 grainModel, 10 filmFormat, 11 grainSublayersEnabled,
// 12 grainSubLayerCount, 13 grainSeed, 14 grainAnimate,
// 15 cameraUvFilterEnabled, 16 cameraIrFilterEnabled,
// 17 process (0=print, 1=scan), 18 scanNegativeInvert,
// 19 scannerEnabled, 20 scannerWhiteCorrection, 21 scannerBlackCorrection,
// 22 halationEnabled, 23 cameraDiffusionEnabled, 24 cameraDiffusionFamily,
// 25 printDiffusionEnabled, 26 printDiffusionFamily.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setAssetManager(
    JNIEnv* env, jobject, jlong h, jobject assetManager) {
    rawrcam::session::setAssetManager(handle(h), AAssetManager_fromJava(env, assetManager));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setFilmSimEnabled(JNIEnv*,
                                                                                                         jobject,
                                                                                                         jlong h,
                                                                                                         jboolean v) {
    rawrcam::session::setFilmSimEnabled(handle(h), v == JNI_TRUE);
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_setViewfinderDivisor(JNIEnv*, jobject, jlong h, jint v) {
    rawrcam::session::setViewfinderDivisor(handle(h), static_cast<uint32_t>(v < 1 ? 1 : (v > 4 ? 4 : v)));
}
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setFilmSimLook(
    JNIEnv* env, jobject, jlong h, jfloatArray values, jintArray enums) {
    if (auto look = decodeFilmLook(env, values, enums)) {
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                            "FILM_SIM_LOOK film=%d paper=%d method=%d process=%d scanInvert=%d", (int)look->film,
                            (int)look->paper, (int)look->rgbToRawMethod, (int)look->process,
                            (int)look->scanNegativeInvert);
        rawrcam::session::setFilmSimLook(handle(h), *look);
    }
}

// Rawr 17U fork: split compare while a film-sheet card is held; null arrays end it.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setFilmCompareLook(
    JNIEnv* env, jobject, jlong h, jfloatArray values, jintArray enums, jint mode) {
    if (!values || !enums) {
        rawrcam::session::setFilmCompareLook(handle(h), nullptr, 0);
        return;
    }
    if (auto look = decodeFilmLook(env, values, enums))
        rawrcam::session::setFilmCompareLook(handle(h), &*look, static_cast<int>(mode));
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_InternalTraceNative_recordZslArtifactPublished(
    JNIEnv*, jobject, jboolean success, jlong bytes) {
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
        rawrcam::diagnostics::RuntimeTraceStage::ZslArtifactPublished, 0, 0, -1, 0, 0, success == JNI_TRUE ? 1u : 0u,
        static_cast<int64_t>(bytes));
}

extern "C" JNIEXPORT jlong JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_recoverStill(
    JNIEnv* env, jobject, jlong h, jstring name, jboolean multiframe, jint dng, jint merged, jint jpeg) {
    return static_cast<jlong>(
        rawrcam::session::recoverStill(handle(h), jString(env, name), multiframe == JNI_TRUE, dng, merged, jpeg));
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_integration_SystemPropertiesUtil_read(
    JNIEnv* env, jobject, jstring key) {
    char value[PROP_VALUE_MAX]{};
    __system_property_get(jString(env, key).c_str(), value);
    return env->NewStringUTF(value);
}

extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_installCameraTagResolver(JNIEnv* env, jobject, jobject resolver) {
    rawrcam::camera::installCameraTagResolver(env, resolver);
}

extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_installVendorCameraGate(JNIEnv* env, jobject, jobject gate) {
    rawrcam::camera::installVendorCameraGate(env, gate);
}

extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_installJavaCameraBackend(JNIEnv* env, jobject, jobject backend) {
    rawrcam::camera::installJavaCameraBackend(env, backend);
}

// Bracket preview (from apos-fandango's rawr-xiaomi14u): the held frame's EV from the meter (NaN = off).
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_integration_NativePreviewEngine_setBracketPreviewEv(
    JNIEnv*, jobject, jfloat ev) {
    x14u::bracketPreviewEv().store(float(ev), std::memory_order_relaxed);
}

// ---- Rawr 17U fork: AUTO TRIGGER (Photo): fires the shutter when the scene moves or flashes. ---------------------------
// mode 0 off, 1 motion, 2 lightning; sensitivity 0 low, 1 medium, 2 high.
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_autoTriggerArm(JNIEnv*, jobject, jint mode, jint sensitivity) {
    rawrcam::capture::AutoTrigger::instance().arm(int(mode), int(sensitivity));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_autoTriggerDisarm(JNIEnv*, jobject) {
    rawrcam::capture::AutoTrigger::instance().disarm();
}
extern "C" JNIEXPORT jint JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_autoTriggerCount(JNIEnv*, jobject) {
    return jint(rawrcam::capture::AutoTrigger::instance().triggerCount());
}

// ---- NIGHT STAR TRAILS (from apos-fandango's Rawr X14U, Dec 17) ---------------------------------------------------
// The run's stills are ordinary long exposures; while armed, each one's RAW also goes into the running combine.
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_trailsArm(JNIEnv*, jobject, jlong frameExposureNs, jint previewWidth) {
    rawrcam::capture::TrailsSession::instance().arm(frameExposureNs, static_cast<uint32_t>(std::max(64, previewWidth)));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_trailsDisarm(JNIEnv*, jobject) {
    rawrcam::capture::TrailsSession::instance().disarm();
}
// [frames, refused, hotPixels, lastAddMs, offered] (offered: this fork, frames taken in, used or left out as smeared)
extern "C" JNIEXPORT jintArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_trailsStatus(JNIEnv* env, jobject) {
    const auto s = rawrcam::capture::TrailsSession::instance().status();
    const jint v[5] = {jint(s.frames), jint(s.refused), jint(s.hotPixels), jint(std::lround(s.lastAddMs)), jint(s.offered)};
    jintArray out = env->NewIntArray(5);
    if (out) env->SetIntArrayRegion(out, 0, 5, v);
    return out;
}
// The live build-up newer than `sinceVersion`: [width, height, frames, version, ARGB pixels...], or null.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_trailsPreview(JNIEnv* env, jobject, jint sinceVersion) {
    rawrcam::capture::TrailsSession::Preview p;
    if (!rawrcam::capture::TrailsSession::instance().preview(static_cast<uint32_t>(sinceVersion), p)) return nullptr;
    const std::size_t n = std::size_t(p.width) * p.height;
    if (n == 0 || p.rgba.size() < n * 4) return nullptr;
    std::vector<jint> v(n + 4);
    v[0] = jint(p.width);
    v[1] = jint(p.height);
    v[2] = jint(p.frames);
    v[3] = jint(p.version);
    for (std::size_t i = 0; i < n; ++i) {
        const uint8_t* px = &p.rgba[i * 4];
        v[i + 4] = jint((0xFFu << 24) | (uint32_t(px[0]) << 16) | (uint32_t(px[1]) << 8) | uint32_t(px[2]));
    }
    jintArray out = env->NewIntArray(jsize(v.size()));
    if (out) env->SetIntArrayRegion(out, 0, jsize(v.size()), v.data());
    return out;
}
// The run is over: the next still request takes the result. False when no frame was added.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_trailsRequestResult(JNIEnv*, jobject) {
    return rawrcam::capture::TrailsSession::instance().requestResult() ? JNI_TRUE : JNI_FALSE;
}
// Rawr 17U fork: DRIVE on DOUBLE (kind 1) / DIPTYCH (kind 2), CombineSession.
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_combineArm(JNIEnv*, jobject, jint kind, jint previewWidth) {
    rawrcam::capture::CombineSession::instance().arm(
        kind == 2 ? rawrcam::capture::CombineSession::Kind::Diptych : rawrcam::capture::CombineSession::Kind::Double,
        static_cast<uint32_t>(std::max(64, previewWidth)));
}
extern "C" JNIEXPORT void JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_combineDisarm(JNIEnv*, jobject) {
    rawrcam::capture::CombineSession::instance().disarm();
}
// [frames kept, frames refused, kind (0 = not armed), result pending].
extern "C" JNIEXPORT jintArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_combineStatus(JNIEnv* env, jobject) {
    const auto s = rawrcam::capture::CombineSession::instance().status();
    const jint v[4] = {jint(s.frames), jint(s.refused), jint(s.kind), s.resultPending ? 1 : 0};
    jintArray out = env->NewIntArray(4);
    if (out) env->SetIntArrayRegion(out, 0, 4, v);
    return out;
}
// The first frame's picture newer than `sinceVersion`: [width, height, 1, version, ARGB pixels...], or null.
extern "C" JNIEXPORT jintArray JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_combinePreview(JNIEnv* env, jobject, jint sinceVersion) {
    rawrcam::capture::CombineSession::Preview p;
    if (!rawrcam::capture::CombineSession::instance().preview(static_cast<uint32_t>(sinceVersion), p)) return nullptr;
    const std::size_t n = std::size_t(p.width) * p.height;
    if (n == 0 || p.rgba.size() < n * 4) return nullptr;
    std::vector<jint> v(n + 4);
    v[0] = jint(p.width);
    v[1] = jint(p.height);
    v[2] = 1;
    v[3] = jint(p.version);
    for (std::size_t i = 0; i < n; ++i) {
        const uint8_t* px = &p.rgba[i * 4];
        v[i + 4] = jint((0xFFu << 24) | (uint32_t(px[0]) << 16) | (uint32_t(px[1]) << 8) | uint32_t(px[2]));
    }
    jintArray out = env->NewIntArray(jsize(v.size()));
    if (out) env->SetIntArrayRegion(out, 0, jsize(v.size()), v.data());
    return out;
}
// Both frames are in: the next still request takes the result.
extern "C" JNIEXPORT jboolean JNICALL
Java_com_rawr_camera_integration_NativePreviewEngine_combineRequestResult(JNIEnv*, jobject) {
    return rawrcam::capture::CombineSession::instance().requestResult() ? JNI_TRUE : JNI_FALSE;
}
