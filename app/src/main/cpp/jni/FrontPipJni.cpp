// Rawr 17U fork: the front camera box (FrontPip.kt -> video/VideoPip).
#include <jni.h>

#include <cstdint>

#include "video/VideoPip.h"

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_FrontPip_nativeSetEnabled(JNIEnv*, jclass,
                                                                                    jboolean enabled) {
    rawrcam::video::pip::setEnabled(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_FrontPip_nativeSetFrame(
    JNIEnv* env, jclass, jobject y, jobject u, jobject v, jint width, jint height, jint yRowStride, jint uvRowStride,
    jint uvPixelStride) {
    const auto* yp = static_cast<const uint8_t*>(env->GetDirectBufferAddress(y));
    const auto* up = static_cast<const uint8_t*>(env->GetDirectBufferAddress(u));
    const auto* vp = static_cast<const uint8_t*>(env->GetDirectBufferAddress(v));
    if (!yp || !up || !vp) return;
    rawrcam::video::pip::setFrame(yp, up, vp, width, height, yRowStride, uvRowStride, uvPixelStride);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_FrontPip_nativeSetGeometry(JNIEnv*, jclass,
                                                                                     jint recordingRotation,
                                                                                     jint frontRotation,
                                                                                     jboolean mirror) {
    rawrcam::video::pip::setGeometry(recordingRotation, frontRotation, mirror == JNI_TRUE);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_FrontPip_nativeSetLayout(JNIEnv*, jclass, jint layout) {
    rawrcam::video::pip::setLayout(layout);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_FrontPip_nativeSetViewRotation(JNIEnv*, jclass,
                                                                                         jint rotation) {
    rawrcam::video::pip::setViewRotation(rotation);
}
