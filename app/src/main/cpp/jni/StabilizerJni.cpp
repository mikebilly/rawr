#include <jni.h>

#include "geometry/Stabilizer.h"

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
