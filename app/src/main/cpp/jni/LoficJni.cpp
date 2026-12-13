// LOFIC photos of the "1x LOFIC" lens: the shutter asks for the next Long/Short pair of one frame and waits
// for it (imaging/LoficGrab). Xiaomi 17 Ultra, from Anton Tretiakov's (@designation_zero) X17U LOFIC RAW v1.0 spec.
#include <jni.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>

#include "imaging/LoficGrab.h"
#include "imaging/LoficStack.h"

using rawrcam::imaging::LoficGrab;

extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_lofic_LoficNative_active(JNIEnv*, jobject) {
    return LoficGrab::instance().active() ? JNI_TRUE : JNI_FALSE;
}

// Rows the Long fills in the viewfinder (0 until known): 3072 with the root module, 2304 without it.
extern "C" JNIEXPORT jint JNICALL Java_com_rawr_camera_lofic_LoficNative_viewfinderRows(JNIEnv*, jobject) {
    return jint(LoficGrab::instance().lastRows());
}

// Rawr 17U fork: the shutter's own exposure for the LOFIC lens, AE off; (0, 0) gives the camera back to its AE.
extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_lofic_LoficNative_setCaptureExposure(JNIEnv*, jobject,
                                                                                           jlong exposureNs, jint iso) {
    LoficGrab::instance().setCaptureExposure(exposureNs, iso);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_lofic_LoficNative_request(JNIEnv*, jobject) {
    LoficGrab::instance().request();
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_lofic_LoficNative_follow(JNIEnv*, jobject, jint depth) {
    LoficGrab::instance().follow(uint32_t(std::max(depth, 0)));
}

// [ByteArray long, ByteArray short, IntArray{width, rows, iso, matched}, LongArray{timestampNs, exposureNs},
//  FloatArray neutral, FloatArray lensShading (R, G_even, G_odd, B interleaved; empty = none),
//  IntArray{lensShadingCols, lensShadingRows}] or null when no pair came in time.
extern "C" JNIEXPORT jobjectArray JNICALL Java_com_rawr_camera_lofic_LoficNative_waitPair(JNIEnv* env, jobject,
                                                                                         jint timeoutMs) {
    auto pair = LoficGrab::instance().wait(std::chrono::milliseconds(timeoutMs));
    if (!pair) return nullptr;
    jclass objectClass = env->FindClass("java/lang/Object");
    jobjectArray out = env->NewObjectArray(7, objectClass, nullptr);
    if (!out) return nullptr;
    jbyteArray longs = env->NewByteArray(jsize(pair->longBytes.size()));
    jbyteArray shorts = env->NewByteArray(jsize(pair->shortBytes.size()));
    if (!longs || !shorts) return nullptr;
    env->SetByteArrayRegion(longs, 0, jsize(pair->longBytes.size()),
                            reinterpret_cast<const jbyte*>(pair->longBytes.data()));
    env->SetByteArrayRegion(shorts, 0, jsize(pair->shortBytes.size()),
                            reinterpret_cast<const jbyte*>(pair->shortBytes.data()));
    const jint ints[4] = {jint(pair->width), jint(pair->rows), jint(pair->iso), pair->resultMatched ? 1 : 0};
    jintArray intArray = env->NewIntArray(4);
    env->SetIntArrayRegion(intArray, 0, 4, ints);
    const jlong longsValues[2] = {jlong(pair->timestampNs), jlong(pair->exposureNs)};
    jlongArray longArray = env->NewLongArray(2);
    env->SetLongArrayRegion(longArray, 0, 2, longsValues);
    jfloatArray neutral = env->NewFloatArray(3);
    env->SetFloatArrayRegion(neutral, 0, 3, pair->neutral.data());
    env->SetObjectArrayElement(out, 0, longs);
    env->SetObjectArrayElement(out, 1, shorts);
    env->SetObjectArrayElement(out, 2, intArray);
    env->SetObjectArrayElement(out, 3, longArray);
    env->SetObjectArrayElement(out, 4, neutral);
    jfloatArray shading = env->NewFloatArray(jsize(pair->lensShading.size()));
    if (shading && !pair->lensShading.empty())
        env->SetFloatArrayRegion(shading, 0, jsize(pair->lensShading.size()), pair->lensShading.data());
    const jint dims[2] = {jint(pair->lensShadingCols), jint(pair->lensShadingRows)};
    jintArray dimArray = env->NewIntArray(2);
    if (dimArray) env->SetIntArrayRegion(dimArray, 0, 2, dims);
    env->SetObjectArrayElement(out, 5, shading);
    env->SetObjectArrayElement(out, 6, dimArray);
    return out;
}

// Rawr 17U fork, LOFIC multi-frame (imaging/LoficStack.h): the pairs of one photo, stacked into one. One stack at a
// time: LoficSaver takes one photo at a time.
namespace {
std::mutex gStackMutex;
std::unique_ptr<rawrcam::imaging::LoficStack> gStack;
}  // namespace

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_lofic_LoficNative_stackBegin(JNIEnv*, jobject, jint width,
                                                                                   jint rows) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    gStack.reset();
    if (width >= 16 && rows >= 16) gStack = std::make_unique<rawrcam::imaging::LoficStack>(uint32_t(width), uint32_t(rows));
}

// Adds one pair (the packed Long and Short as waitPair gives them); returns the number of frames held.
extern "C" JNIEXPORT jint JNICALL Java_com_rawr_camera_lofic_LoficNative_stackAdd(JNIEnv* env, jobject,
                                                                                 jbyteArray longBytes,
                                                                                 jbyteArray shortBytes) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    if (!gStack || !longBytes || !shortBytes) return 0;
    const jsize longSize = env->GetArrayLength(longBytes), shortSize = env->GetArrayLength(shortBytes);
    jbyte* l = env->GetByteArrayElements(longBytes, nullptr);
    jbyte* s = env->GetByteArrayElements(shortBytes, nullptr);
    if (l && s) {
        try {
            gStack->add(reinterpret_cast<const uint8_t*>(l), size_t(longSize), reinterpret_cast<const uint8_t*>(s),
                        size_t(shortSize));
        } catch (...) {
            // Out of memory: the frames already held still make a photo.
        }
    }
    if (l) env->ReleaseByteArrayElements(longBytes, l, JNI_ABORT);
    if (s) env->ReleaseByteArrayElements(shortBytes, s, JNI_ABORT);
    return jint(gStack->frames());
}

// Stacks the frames onto frame `reference`; the report for the log, or null when it could not be done.
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_lofic_LoficNative_stackMerge(JNIEnv* env, jobject,
                                                                                      jint reference, jint iso,
                                                                                      jfloat k) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    if (!gStack || gStack->frames() == 0) return nullptr;
    try {
        const float gain = std::min(float(std::max(iso, 50)) / 50.0f, 15.94f);
        const std::string report = gStack->merge(size_t(std::max(reference, 0)), gain, k);
        return env->NewStringUTF(report.c_str());
    } catch (...) {
        gStack.reset();
        return nullptr;
    }
}

// Runs the parallel 2D guided Long+Short merge on the stacked (or single) pair and releases the intermediate
// accumulators; returns a log summary or null on failure.
extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_lofic_LoficNative_stackPrepare(
    JNIEnv* env, jobject, jfloat k, jint iso, jfloatArray neutralArray, jfloat rampLo, jfloat rampHi,
    jboolean guided) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    if (!gStack || !gStack->merged()) return nullptr;
    try {
        std::array<float, 3> neutral{1.0f, 1.0f, 1.0f};
        if (neutralArray && env->GetArrayLength(neutralArray) >= 3) {
            jfloat vals[3] = {};
            env->GetFloatArrayRegion(neutralArray, 0, 3, vals);
            neutral = {vals[0], vals[1], vals[2]};
        }
        const std::string report =
            gStack->prepareMerge(k, iso, neutral, rampLo, rampHi, guided == JNI_TRUE);
        return env->NewStringUTF(report.c_str());
    } catch (...) {
        return nullptr;
    }
}

// Frames averaged per pixel over the picture (1 when nothing was stacked).
extern "C" JNIEXPORT jfloat JNICALL Java_com_rawr_camera_lofic_LoficNative_stackMeanFrames(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    return gStack && gStack->merged() ? gStack->meanWeight() : 1.0f;
}

// One merged row of the stacked pair (1.0 = k x 959), as LoficMerge.mergeRow gives it for one frame.
extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_lofic_LoficNative_stackRow(JNIEnv* env, jobject, jint y,
                                                                                    jfloat k, jfloat rampLo,
                                                                                    jfloat rampHi, jfloatArray out) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    if (!gStack || !gStack->merged() || !out || y < 0 || uint32_t(y) >= gStack->rows() ||
        uint32_t(env->GetArrayLength(out)) < gStack->width())
        return JNI_FALSE;
    jfloat* row = env->GetFloatArrayElements(out, nullptr);
    if (!row) return JNI_FALSE;
    gStack->mergedRow(uint32_t(y), k, rampLo, rampHi, row);
    env->ReleaseFloatArrayElements(out, row, 0);
    return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_lofic_LoficNative_stackEnd(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> lock(gStackMutex);
    gStack.reset();
}
