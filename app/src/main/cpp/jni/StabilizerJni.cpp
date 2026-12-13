#include <jni.h>

#include <ctime>
#include <string>

#include "geometry/ImagePath.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerDiag.h"
#include "geometry/StabilizerTuning.h"

// JNI bridge for 3D quaternion gyro video stabilisation (geometry/Stabilizer.h).
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_setEnabled(JNIEnv*, jobject,
                                                                                       jboolean enabled) {
    rawrcam::geometry::stabilizerEngine().setEnabled(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_configure(JNIEnv*, jobject,
                                                                                      jfloat smoothingSeconds,
                                                                                      jboolean levelHorizon,
                                                                                      jfloat zoom) {
    rawrcam::geometry::stabilizerEngine().setConfig(float(smoothingSeconds), levelHorizon == JNI_TRUE, float(zoom));
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_pushGyro(JNIEnv*, jobject, jlong timeNs,
                                                                                     jfloat gx, jfloat gy, jfloat gz) {
    rawrcam::geometry::stabilizerEngine().pushGyro(int64_t(timeNs), float(gx), float(gy), float(gz));
    rawrcam::geometry::stabilizerDiag().gyro(int64_t(timeNs), float(gx), float(gy), float(gz));
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_pushGravity(JNIEnv*, jobject,
                                                                                        jlong timeNs, jfloat gx,
                                                                                        jfloat gy, jfloat gz) {
    rawrcam::geometry::stabilizerEngine().pushGravity(int64_t(timeNs), float(gx), float(gy), float(gz));
    rawrcam::geometry::stabilizerDiag().gravityAt(int64_t(timeNs), float(gx), float(gy), float(gz));
}

// Rawr 17U fork: Optical + image stabilisation (geometry/ImagePath.h), the app's setting.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_setImageStab(JNIEnv*, jobject,
                                                                                         jboolean on) {
    rawrcam::geometry::appImageStab().store(on == JNI_TRUE);
}

// Rawr 17U fork: the stabilisation was applied to a frame in the last half second - a recorded one, or the
// stabilised idle viewfinder's (RawDevelopRecorder), so OIS is already off before REC (no jump as a take starts).
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_video_NativeStabilizer_applied(JNIEnv*, jobject) {
    const int64_t last = rawrcam::geometry::stabilizerAppliedNs().load(std::memory_order_relaxed);
    if (last == 0) return JNI_FALSE;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const int64_t age = int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec - last;
    return age >= 0 && age < 500'000'000 ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jfloatArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_room(JNIEnv* env, jobject) {
    const auto r = rawrcam::geometry::stabilizerEngine().room();
    const jfloat values[3] = {r[0], r[1], r[2]};
    jfloatArray out = env->NewFloatArray(3);
    if (out) env->SetFloatArrayRegion(out, 0, 3, values);
    return out;
}

// Stabilisation lab (Settings): wide roll, look-ahead frames, OIS diagnostics, video AE.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_setTuning(JNIEnv*, jobject,
                                                                                      jboolean wideRoll,
                                                                                      jint lookaheadFrames,
                                                                                      jboolean oisDiagnostics,
                                                                                      jboolean videoAeResponsive,
                                                                                      jint gyroOffsetUs,
                                                                                      jint lookaheadCapMs) {
    rawrcam::geometry::StabilizerTuning tuning;
    tuning.wideRoll = wideRoll == JNI_TRUE;
    tuning.lookaheadFrames = int(lookaheadFrames);
    tuning.oisDiagnostics = oisDiagnostics == JNI_TRUE;
    tuning.videoAeResponsive = videoAeResponsive == JNI_TRUE;
    tuning.gyroOffsetUs = int(gyroOffsetUs);
    tuning.lookaheadCapMs = int(lookaheadCapMs);
    rawrcam::geometry::setAppStabilizerTuning(tuning);
}

// What is actually used (app values with any adb property on top):
// {wideRoll, lookahead, diag, videoAe, gyroOffsetUs, lookaheadCapMs}.
extern "C" JNIEXPORT jintArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_effectiveTuning(JNIEnv* env,
                                                                                                 jobject) {
    const auto t = rawrcam::geometry::stabilizerTuning();
    const jint values[6] = {t.wideRoll ? 1 : 0, jint(t.lookaheadFrames), t.oisDiagnostics ? 1 : 0,
                            t.videoAeResponsive ? 1 : 0, jint(t.gyroOffsetUs), jint(t.lookaheadCapMs)};
    jintArray out = env->NewIntArray(6);
    if (out) env->SetIntArrayRegion(out, 0, 6, values);
    return out;
}

// Rawr 17U fork: stabilisation diagnostic log (geometry/StabilizerDiag.h), one per recording.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_diagBegin(JNIEnv* env, jobject,
                                                                                      jstring header) {
    std::string text;
    if (header) {
        const char* chars = env->GetStringUTFChars(header, nullptr);
        if (chars) {
            text = chars;
            env->ReleaseStringUTFChars(header, chars);
        }
    }
    rawrcam::geometry::stabilizerDiag().begin(text);
}

// The finished log as UTF-8 bytes (it can be tens of MB: no modified-UTF-8 string), or null when none ran.
extern "C" JNIEXPORT jbyteArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_diagFinish(JNIEnv* env, jobject) {
    const std::string text = rawrcam::geometry::stabilizerDiag().finish();
    if (text.empty()) return nullptr;
    jbyteArray out = env->NewByteArray(jsize(text.size()));
    if (out) env->SetByteArrayRegion(out, 0, jsize(text.size()), reinterpret_cast<const jbyte*>(text.data()));
    return out;
}
