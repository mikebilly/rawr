#include <jni.h>

#include <ctime>

#include "geometry/Stabilizer.h"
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
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_pushGravity(JNIEnv*, jobject,
                                                                                        jlong timeNs, jfloat gx,
                                                                                        jfloat gy, jfloat gz) {
    rawrcam::geometry::stabilizerEngine().pushGravity(int64_t(timeNs), float(gx), float(gy), float(gz));
}

// Rawr 17U fork: the stabilisation was applied to a recorded frame in the last half second.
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
                                                                                      jboolean videoAeResponsive) {
    rawrcam::geometry::StabilizerTuning tuning;
    tuning.wideRoll = wideRoll == JNI_TRUE;
    tuning.lookaheadFrames = int(lookaheadFrames);
    tuning.oisDiagnostics = oisDiagnostics == JNI_TRUE;
    tuning.videoAeResponsive = videoAeResponsive == JNI_TRUE;
    rawrcam::geometry::setAppStabilizerTuning(tuning);
}

// What is actually used (app values with any adb property on top): {wideRoll, lookahead, diag, videoAe}.
extern "C" JNIEXPORT jintArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_effectiveTuning(JNIEnv* env,
                                                                                                 jobject) {
    const auto t = rawrcam::geometry::stabilizerTuning();
    const jint values[4] = {t.wideRoll ? 1 : 0, jint(t.lookaheadFrames), t.oisDiagnostics ? 1 : 0,
                            t.videoAeResponsive ? 1 : 0};
    jintArray out = env->NewIntArray(4);
    if (out) env->SetIntArrayRegion(out, 0, 4, values);
    return out;
}
