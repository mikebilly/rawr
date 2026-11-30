#include <jni.h>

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

extern "C" JNIEXPORT jfloatArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_room(JNIEnv* env, jobject) {
    const auto r = rawrcam::geometry::stabilizerEngine().room();
    const jfloat values[3] = {r[0], r[1], r[2]};
    jfloatArray out = env->NewFloatArray(3);
    if (out) env->SetFloatArrayRegion(out, 0, 3, values);
    return out;
}

// Stabilisation lab (Settings): wide roll, OIS hybrid, look-ahead frames, OIS diagnostics.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_NativeStabilizer_setTuning(JNIEnv*, jobject,
                                                                                      jboolean wideRoll,
                                                                                      jboolean oisHybrid,
                                                                                      jint lookaheadFrames,
                                                                                      jboolean oisDiagnostics,
                                                                                      jboolean videoAeResponsive) {
    rawrcam::geometry::StabilizerTuning tuning;
    tuning.wideRoll = wideRoll == JNI_TRUE;
    tuning.oisHybrid = oisHybrid == JNI_TRUE;
    tuning.lookaheadFrames = int(lookaheadFrames);
    tuning.oisDiagnostics = oisDiagnostics == JNI_TRUE;
    tuning.videoAeResponsive = videoAeResponsive == JNI_TRUE;
    rawrcam::geometry::setAppStabilizerTuning(tuning);
    // The engine follows the hybrid setting outside recordings too, so a recording that keeps it does not start
    // with a reset (switching the mode clears the stabiliser's history).
    // Same gate as the recorder's latch (VideoRecorder.cpp): the lens must not be reported without OIS.
    rawrcam::geometry::stabilizerEngine().setOisHybrid(
        rawrcam::geometry::stabilizerTuning().oisHybrid &&
        rawrcam::geometry::stabilizerOisReported().load(std::memory_order_relaxed) != 0);
}

// What is actually used (app values with any adb property on top): {wideRoll, oisHybrid, lookahead, diag, videoAe}.
extern "C" JNIEXPORT jintArray JNICALL Java_com_rawr_camera_video_NativeStabilizer_effectiveTuning(JNIEnv* env,
                                                                                                 jobject) {
    const auto t = rawrcam::geometry::stabilizerTuning();
    const jint values[5] = {t.wideRoll ? 1 : 0, t.oisHybrid ? 1 : 0, jint(t.lookaheadFrames), t.oisDiagnostics ? 1 : 0,
                            t.videoAeResponsive ? 1 : 0};
    jintArray out = env->NewIntArray(5);
    if (out) env->SetIntArrayRegion(out, 0, 5, values);
    return out;
}
