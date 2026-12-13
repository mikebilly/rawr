// Rawr 17U fork: RAW video (video/RawVideoWriter) from Kotlin (com.rawr.camera.video.RawVideoNative).
#include <jni.h>

#include <string>

#include "video/RawVideoWriter.h"

namespace {
std::string str(JNIEnv* env, jstring s) {
    if (!s) return {};
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c ? c : "";
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}
}  // namespace

extern "C" JNIEXPORT jboolean JNICALL Java_com_rawr_camera_video_RawVideoNative_nativeStart(
    JNIEnv* env, jclass, jint fd, jstring header, jlong maxFrameBytes, jint fps, jint imageRows, jint imageWidth,
    jint imageX) {
    return rawrcam::video::RawVideoWriter::instance().start(fd, str(env, header), size_t(maxFrameBytes), int(fps), int(imageRows), int(imageWidth),
                                                            int(imageX))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_RawVideoNative_nativeAudio(JNIEnv* env, jclass,
                                                                                        jbyteArray pcm, jint bytes,
                                                                                        jlong timestampNs) {
    if (!pcm || bytes <= 0) return;
    jbyte* data = env->GetByteArrayElements(pcm, nullptr);
    if (!data) return;
    rawrcam::video::RawVideoWriter::instance().offerAudio(reinterpret_cast<const uint8_t*>(data), size_t(bytes),
                                                         int64_t(timestampNs));
    env->ReleaseByteArrayElements(pcm, data, JNI_ABORT);
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_RawVideoNative_nativeViewfinderHidden(JNIEnv*, jclass) {
    rawrcam::video::RawVideoWriter::instance().setViewfinderHidden();
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoNative_nativeStop(JNIEnv* env, jclass) {
    return env->NewStringUTF(rawrcam::video::RawVideoWriter::instance().stop().c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoNative_nativeStats(JNIEnv* env, jclass) {
    return env->NewStringUTF(rawrcam::video::RawVideoWriter::instance().stats().c_str());
}

// RAW video to CinemaDNG (video/RawVideoConvert) from Kotlin (com.rawr.camera.video.RawVideoConvertNative).
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "video/RawVideoConvert.h"

namespace {
rawrcam::video::RawVideoConverter* converter(jlong handle) {
    return reinterpret_cast<rawrcam::video::RawVideoConverter*>(handle);
}
}  // namespace

extern "C" JNIEXPORT jlong JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeOpen(JNIEnv*, jclass,
                                                                                              jint fd) {
    auto* c = new rawrcam::video::RawVideoConverter();
    std::string error;
    if (!c->open(fd, error)) {
        delete c;
        return 0;
    }
    return reinterpret_cast<jlong>(c);
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeInfo(JNIEnv* env, jclass,
                                                                                                jlong handle) {
    auto* c = converter(handle);
    std::string json = "{\"frames\":" + std::to_string(c->frameCount()) +
                       ",\"audioBytes\":" + std::to_string(c->audioBytes()) +
                       ",\"truncated\":" + (c->truncated() ? "true" : "false") +
                       ",\"header\":" + (c->headerJson().empty() ? std::string("{}") : c->headerJson()) + "}";
    return env->NewStringUTF(json.c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeSetup(
    JNIEnv* env, jclass, jlong handle, jintArray ints, jdoubleArray doubles, jobjectArray strings) {
    rawrcam::video::RawDngParams p;
    if (env->GetArrayLength(ints) >= 5) {
        jint i[5];
        env->GetIntArrayRegion(ints, 0, 5, i);
        p.cfa = i[0];
        p.orientation = i[1];
        p.fps = i[2] > 0 ? i[2] : 30;
        p.illuminant1 = i[3];
        p.illuminant2 = i[4];
    }
    if (env->GetArrayLength(doubles) >= 64) {
        jdouble d[64];
        env->GetDoubleArrayRegion(doubles, 0, 64, d);
        // Kotlin order: colorMatrix1, colorMatrix2, forwardMatrix1, forwardMatrix2, calibration1, calibration2.
        std::vector<double>* order[6] = {&p.colorMatrix1, &p.colorMatrix2, &p.forwardMatrix1,
                                         &p.forwardMatrix2, &p.calibration1, &p.calibration2};
        for (int m = 0; m < 6; ++m) {
            bool valid = true;
            for (int k = 0; k < 9; ++k) valid = valid && std::isfinite(d[m * 9 + k]);
            if (valid) order[m]->assign(d + m * 9, d + m * 9 + 9);
        }
        for (int k = 0; k < 4; ++k) p.black[size_t(k)] = d[54 + k];
        p.white = d[58];
        for (int k = 0; k < 3; ++k) p.neutral[size_t(k)] = d[59 + k] > 0 ? d[59 + k] : 1.0;
        p.focalLengthMm = d[62];
        p.aperture = d[63];
    }
    // Rawr 17U fork: [64] 1 = write the lens distortion, then width, height, fx, fy, cx, cy, k[8], outputScale of the
    // profile's model and the raw frame's width and height.
    if (env->GetArrayLength(doubles) >= 82) {
        jdouble d[18];
        env->GetDoubleArrayRegion(doubles, 64, 18, d);
        if (d[0] > 0.5 && d[1] > 0 && d[2] > 0 && d[16] > 0 && d[17] > 0) {
            rawrcam::geometry::LensDistortionModel m;
            m.width = uint32_t(d[1]);
            m.height = uint32_t(d[2]);
            m.fx = d[3];
            m.fy = d[4];
            m.cx = d[5];
            m.cy = d[6];
            for (int k = 0; k < 8; ++k) m.k[size_t(k)] = d[7 + k];
            m.outputScale = d[15] > 0 ? d[15] : 1.0;
            if (rawrcam::geometry::isValid(m)) {
                p.distortion = m;
                p.rawWidth = uint32_t(d[16]);
                p.rawHeight = uint32_t(d[17]);
            }
        }
    }
    std::string* s[4] = {&p.make, &p.model, &p.uniqueModel, &p.software};
    const jsize n = std::min<jsize>(4, env->GetArrayLength(strings));
    for (jsize k = 0; k < n; ++k) {
        auto js = static_cast<jstring>(env->GetObjectArrayElement(strings, k));
        *s[k] = str(env, js);
        if (js) env->DeleteLocalRef(js);
    }
    auto* c = converter(handle);
    c->setParams(p);
    char json[160];
    snprintf(json, sizeof(json), "{\"outputs\":%zu,\"filled\":%zu,\"measuredFps\":%.3f}", c->outputCount(),
             c->filledCount(), c->measuredFps());
    return env->NewStringUTF(json);
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeDng(
    JNIEnv* env, jclass, jlong handle, jint index, jint fd, jboolean compressed) {
    std::string error;
    converter(handle)->writeDng(size_t(index), fd, compressed == JNI_TRUE, error);
    return env->NewStringUTF(error.c_str());
}

extern "C" JNIEXPORT jstring JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeWav(JNIEnv* env, jclass,
                                                                                               jlong handle, jint fd) {
    std::string error;
    if (converter(handle)->writeWav(fd, error) < 0 && error.empty()) error = "write failed";
    return env->NewStringUTF(error.c_str());
}

extern "C" JNIEXPORT void JNICALL Java_com_rawr_camera_video_RawVideoConvertNative_nativeClose(JNIEnv*, jclass,
                                                                                             jlong handle) {
    delete converter(handle);
}
