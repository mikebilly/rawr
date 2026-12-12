#include "camera/CameraResultReader.h"

#include <android/log.h>
#include <camera/NdkCameraMetadataTags.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/system_properties.h>

#include "camera/Camera2PriorityCompat.h"
#include "geometry/OisCentre.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerDiag.h"
#include "geometry/StabilizerTuning.h"

namespace rawrcam::camera {
namespace {

std::optional<ACameraMetadata_const_entry> entry(const ACameraMetadata* metadata, uint32_t tag) {
    if (!metadata) return std::nullopt;
    ACameraMetadata_const_entry value{};
    if (ACameraMetadata_getConstEntry(metadata, tag, &value) != ACAMERA_OK) return std::nullopt;
    return value;
}

// Xiaomi OIS vendor tags seen in the 17U's camera dump (not in availableResultKeys, so not promised to apps).
// If readHallX/Y come back with values that move with the lens, a precise OIS+EIS hybrid is possible.
struct VendorTag {
    uint32_t tag;
    const char* name;
};
// Rawr 17U fork: the section numbers follow the firmware's registration order and move between builds: the old
// ids (0x81aa.., 0x81f6.., 0x8007..) were an earlier firmware's; OS4.0.6.0 (dumpsys media.camera, Dec 13) has these.
// The debug.rawr.ois_dump rows record every vendor tag whatever its number.
constexpr VendorTag kOisVendorTags[] = {
    {0x81ab0000u, "OIS.debug.readHallX"}, {0x81ab0001u, "OIS.debug.readHallY"},
    {0x81ab0002u, "OIS.debug.setHallX"},  {0x81ab0003u, "OIS.debug.setHallY"},
    {0x81ab0004u, "OIS.debug.gyroDataX"}, {0x81ab0005u, "OIS.debug.gyroDataY"},
    {0x80620001u, "oisverify.oisState"},  {0x80620002u, "oisverify.oisXAxisSR"},
    {0x80620003u, "oisverify.oisYAxisSR"}, {0x81f80000u, "EISSensorMeta.isOisSupported"},
    {0x81f80002u, "EISSensorMeta.ApoisXGain"}, {0x81f80003u, "EISSensorMeta.ApoisYGain"},
    {0x81f80004u, "EISSensorMeta.ApoisSyncMode"}, {0x81f80005u, "EISSensorMeta.HWOisSyncMode"},
    {0x80150006u, "quic.eisrealtime.EISOISMode"}, {0x822e0000u, "ThridPartyGyroState.gyroData"},
};

// Rawr 17U fork, debug.rawr.ois_dump=1: while a recording's stabilisation log runs, every vendor tag of every result
// whose value changed (small numeric entries only), as "V,sensor_ns,tag,type,values" rows of <clip>.stab.csv, beside
// the gyro: a tag that follows the OIS lens shows up correlated with the hand's motion.
void dumpVendorTags(const ACameraMetadata* result) {
    static std::atomic<int64_t> checkedMs{0};
    static std::atomic<bool> enabled{false};
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    if (nowMs - checkedMs.load(std::memory_order_relaxed) > 1000) {
        checkedMs.store(nowMs, std::memory_order_relaxed);
        char value[PROP_VALUE_MAX] = {};
        enabled.store(__system_property_get("debug.rawr.ois_dump", value) > 0 && value[0] == '1',
                      std::memory_order_relaxed);
    }
    if (!result || !enabled.load(std::memory_order_relaxed)) return;
    auto& diag = rawrcam::geometry::stabilizerDiag();
    static std::mutex lastMutex;
    static std::unordered_map<uint32_t, std::string> last;
    std::lock_guard<std::mutex> lock(lastMutex);
    if (!diag.active()) {
        last.clear();  // each recording's log starts with every tag's value
        return;
    }
    int32_t tagCount = 0;
    const uint32_t* tags = nullptr;
    if (ACameraMetadata_getAllTags(result, &tagCount, &tags) != ACAMERA_OK || !tags) return;
    int64_t sensorNs = 0;
    ACameraMetadata_const_entry ts{};
    if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_TIMESTAMP, &ts) == ACAMERA_OK && ts.count >= 1)
        sensorNs = ts.data.i64[0];
    static uint32_t resultTick = 0;
    ++resultTick;
    // Android's own per-frame lens state ("S" rows, on change): with OIS the principal point of the intrinsic
    // calibration may follow the lens (the spec allows it per frame), and the pose with it.
    for (const uint32_t tag : {uint32_t(ACAMERA_LENS_INTRINSIC_CALIBRATION), uint32_t(ACAMERA_LENS_POSE_TRANSLATION),
                               uint32_t(ACAMERA_LENS_POSE_ROTATION), uint32_t(ACAMERA_LENS_DISTORTION),
                               uint32_t(ACAMERA_LENS_FOCUS_DISTANCE), uint32_t(ACAMERA_LENS_FOCAL_LENGTH)}) {
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(result, tag, &e) != ACAMERA_OK || e.count == 0 ||
            e.type != ACAMERA_TYPE_FLOAT)
            continue;
        std::string values;
        char buf[40];
        for (uint32_t k = 0; k < e.count && k < 16; ++k) {
            std::snprintf(buf, sizeof buf, ",%.7g", double(e.data.f[k]));
            values += buf;
        }
        auto& prev = last[tag];
        if (prev == values) continue;
        prev = values;
        std::snprintf(buf, sizeof buf, "S,%lld,%08x", (long long)sensorNs, tag);
        diag.vendor(buf + values);
    }
    // Every tag of the result, Android's own and the vendor's (ACAMERA_SENSOR_TIMESTAMP aside: on every row).
    for (int32_t i = 0; i < tagCount; ++i) {
        if (tags[i] == uint32_t(ACAMERA_SENSOR_TIMESTAMP)) continue;
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(result, tags[i], &e) != ACAMERA_OK || e.count == 0) continue;
        if (e.count > 16) {
            // Large entries in full, as hex ("B" rows): com.xiaomi.ThridPartyGyroState.gyroData (0x822e0000, ~4 KB
            // when the HAL fills it in answer to the request) on every result, the others on one result in 30 and the
            // first time each is seen.
            char head[64];
            const bool firstSeen = last.find(tags[i]) == last.end();
            if (firstSeen) last[tags[i]] = "seen";
            const bool every = tags[i] == 0x822e0000u;
            if (every || firstSeen || (resultTick % 30u) == 0u) {
                // B,sensor_ns,tag,type,count,hex of the raw little-endian values
                static const uint32_t typeSize[] = {1, 4, 4, 8, 8, 8};  // byte, int32, float, int64, double, rational
                const uint32_t size = e.type < 6 ? typeSize[e.type] : 1;
                const uint32_t bytes = std::min<uint32_t>(e.count * size, 64u * 1024u);
                std::snprintf(head, sizeof head, "B,%lld,%08x,%u,%u,", (long long)sensorNs, tags[i], unsigned(e.type),
                              unsigned(e.count));
                std::string row(head);
                row.reserve(row.size() + bytes * 2);
                static const char* hex = "0123456789abcdef";
                const auto* raw = static_cast<const uint8_t*>(static_cast<const void*>(e.data.u8));
                for (uint32_t k = 0; k < bytes; ++k) {
                    row += hex[raw[k] >> 4];
                    row += hex[raw[k] & 15];
                }
                diag.vendor(row);
            }
            continue;
        }
        std::string values;
        char buf[40];
        for (uint32_t k = 0; k < e.count; ++k) {
            switch (e.type) {
                case ACAMERA_TYPE_BYTE: std::snprintf(buf, sizeof buf, ",%u", unsigned(e.data.u8[k])); break;
                case ACAMERA_TYPE_INT32: std::snprintf(buf, sizeof buf, ",%d", e.data.i32[k]); break;
                case ACAMERA_TYPE_INT64: std::snprintf(buf, sizeof buf, ",%lld", (long long)e.data.i64[k]); break;
                case ACAMERA_TYPE_FLOAT: std::snprintf(buf, sizeof buf, ",%.6g", double(e.data.f[k])); break;
                case ACAMERA_TYPE_DOUBLE: std::snprintf(buf, sizeof buf, ",%.9g", e.data.d[k]); break;
                default: buf[0] = '\0'; break;
            }
            values += buf;
        }
        if (values.empty()) continue;
        auto& prev = last[tags[i]];
        if (prev == values) continue;
        prev = values;
        std::snprintf(buf, sizeof buf, "V,%lld,%08x,%u", (long long)sensorNs, tags[i], unsigned(e.type));
        diag.vendor(buf + values);
    }
}

void formatEntry(std::string& out, const ACameraMetadata_const_entry& e) {
    const uint32_t shown = e.count < 6u ? e.count : 6u;
    for (uint32_t i = 0; i < shown; ++i) {
        char buf[32];
        switch (e.type) {
            case ACAMERA_TYPE_BYTE: std::snprintf(buf, sizeof(buf), "%u", unsigned(e.data.u8[i])); break;
            case ACAMERA_TYPE_INT32: std::snprintf(buf, sizeof(buf), "%d", int(e.data.i32[i])); break;
            case ACAMERA_TYPE_FLOAT: std::snprintf(buf, sizeof(buf), "%.4f", double(e.data.f[i])); break;
            case ACAMERA_TYPE_INT64: std::snprintf(buf, sizeof(buf), "%lld", (long long)e.data.i64[i]); break;
            case ACAMERA_TYPE_DOUBLE: std::snprintf(buf, sizeof(buf), "%.4f", e.data.d[i]); break;
            default: std::snprintf(buf, sizeof(buf), "?"); break;
        }
        out += (i ? "," : "");
        out += buf;
    }
    if (e.count > shown) out += ",...(" + std::to_string(e.count) + ")";
}

// Once per second at most: which vendor tags the result carries (list logged when it changes) and the OIS
// tags' values. Logcat tag RawrOisDiag; off with debug.rawr.stab_ois_diag=0.
void logVendorOisDiagnostics(const ACameraMetadata* result) {
    if (!result || !rawrcam::geometry::stabilizerTuning().oisDiagnostics) return;
    static std::atomic<int64_t> lastMs{0};
    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    int64_t previous = lastMs.load(std::memory_order_relaxed);
    if (nowMs - previous < 1000 || !lastMs.compare_exchange_strong(previous, nowMs)) return;

    int32_t tagCount = 0;
    const uint32_t* tags = nullptr;
    if (ACameraMetadata_getAllTags(result, &tagCount, &tags) == ACAMERA_OK && tags) {
        std::string vendor;
        int32_t vendorCount = 0;
        uint64_t hash = 1469598103934665603ull;  // FNV-1a over the vendor tag ids
        for (int32_t i = 0; i < tagCount; ++i) {
            if (tags[i] < 0x80000000u) continue;
            ++vendorCount;
            hash = (hash ^ tags[i]) * 1099511628211ull;
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%s%08x", vendor.empty() ? "" : ",", tags[i]);
            vendor += buf;
        }
        // Logged once per distinct list (preview and still results carry different ones: no ping-pong).
        static std::mutex seenMutex;
        static std::vector<uint64_t> seen;
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lock(seenMutex);
            if (std::find(seen.begin(), seen.end(), hash) == seen.end() && seen.size() < 16) {
                seen.push_back(hash);
                fresh = true;
            }
        }
        if (fresh) {
            // Long lists are split so logcat does not truncate them.
            for (size_t at = 0; at < vendor.size(); at += 900)
                __android_log_print(ANDROID_LOG_INFO, "RawrOisDiag", "VENDOR_TAGS total=%d vendor=%d part=%zu %s",
                                    tagCount, vendorCount, at / 900, vendor.substr(at, 900).c_str());
            if (vendor.empty())
                __android_log_print(ANDROID_LOG_INFO, "RawrOisDiag", "VENDOR_TAGS total=%d vendor=0", tagCount);
        }
    }
    std::string line;
    for (const auto& v : kOisVendorTags) {
        ACameraMetadata_const_entry e{};
        if (ACameraMetadata_getConstEntry(result, v.tag, &e) != ACAMERA_OK || e.count == 0) continue;
        line += line.empty() ? "" : " ";
        line += v.name;
        line += "=";
        formatEntry(line, e);
    }
    int64_t sensorNs = 0;
    if (const auto ts = entry(result, ACAMERA_SENSOR_TIMESTAMP); ts && ts->count >= 1) sensorNs = ts->data.i64[0];
    uint8_t oisMode = 255;
    if (const auto m = entry(result, ACAMERA_LENS_OPTICAL_STABILIZATION_MODE); m && m->count >= 1) oisMode = m->data.u8[0];
    __android_log_print(ANDROID_LOG_INFO, "RawrOisDiag", "OIS_TAGS t=%lld oisMode=%u stab=%d %s",
                        static_cast<long long>(sensorNs), unsigned(oisMode),
                        rawrcam::geometry::stabilizerEngine().enabled() ? 1 : 0, line.empty() ? "none" : line.c_str());
}

}  // namespace

CameraRequestObservation readCameraRequestObservation(const CameraRequest* requestCopy) {
    CameraRequestObservation observation;
    if (!requestCopy) return observation;
    RequestEntry value{};
    if (requestCopy->get(ACAMERA_SENSOR_EXPOSURE_TIME, &value) == ACAMERA_OK &&
        value.data.i64 && value.count >= 1)
        observation.exposureTimeNs = value.data.i64[0];
    value = {};
    if (requestCopy->get(ACAMERA_SENSOR_SENSITIVITY, &value) == ACAMERA_OK &&
        value.data.i32 && value.count >= 1)
        observation.sensitivity = value.data.i32[0];
    value = {};
    if (requestCopy->get(ACAMERA_CONTROL_AF_MODE, &value) == ACAMERA_OK && value.data.u8 &&
        value.count >= 1)
        observation.afMode = value.data.u8[0];
    void* userContext = nullptr;
    if (requestCopy->userContext(&userContext) == ACAMERA_OK && userContext) {
        observation.provenance = *static_cast<const CameraRequestProvenance*>(userContext);
    }
    return observation;
}

CameraControlResult readCameraControlResult(const ACameraMetadata* result,
                                            const CameraControlCapabilities& capabilities,
                                            const metadata::SensorGeometry& geometry) {
    CameraControlResult observation;
    if (const auto e = entry(result, ACAMERA_LENS_OPTICAL_STABILIZATION_MODE); e && e->data.u8 && e->count >= 1)
        rawrcam::geometry::stabilizerOisReported().store(e->data.u8[0] != 0 ? 1 : 0, std::memory_order_relaxed);
    logVendorOisDiagnostics(result);
    dumpVendorTags(result);
    // Rawr 17U fork: OIS + gyro fusion (geometry/OisCentre.h): the reported principal point per frame, keyed like
    // the recorder's frame timing (sensor time + half the exposure; the 17U stamps on CLOCK_BOOTTIME).
    if (rawrcam::geometry::oisFusionSettings().on) {
        const auto intrinsic = entry(result, ACAMERA_LENS_INTRINSIC_CALIBRATION);
        const auto sensorTs = entry(result, ACAMERA_SENSOR_TIMESTAMP);
        const auto exposure = entry(result, ACAMERA_SENSOR_EXPOSURE_TIME);
        if (intrinsic && intrinsic->count >= 4 && intrinsic->type == ACAMERA_TYPE_FLOAT && sensorTs &&
            sensorTs->count >= 1) {
            const int64_t half = exposure && exposure->count >= 1 ? exposure->data.i64[0] / 2 : 0;
            rawrcam::geometry::oisCentreLog().push(sensorTs->data.i64[0] + half, intrinsic->data.f[2],
                                                   intrinsic->data.f[3]);
        }
    }
    if (const auto e = entry(result, ACAMERA_CONTROL_AF_MODE); e && e->data.u8 && e->count >= 1)
        observation.afMode = e->data.u8[0];
    if (const auto e = entry(result, ACAMERA_LENS_STATE); e && e->data.u8 && e->count >= 1)
        observation.lensState = e->data.u8[0];
    if (const auto e = entry(result, ACAMERA_SENSOR_FRAME_DURATION); e && e->data.i64 && e->count >= 1)
        observation.frameDurationNs = e->data.i64[0];
    if (const auto e = entry(result, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE); e && e->data.i32 && e->count >= 2)
        observation.targetFpsRange = std::array<int32_t, 2>{e->data.i32[0], e->data.i32[1]};
    if (const auto e = entry(result, camera2_priority::kAePriorityModeTag); e && e->data.u8 && e->count >= 1)
        observation.aePriority = e->data.u8[0];
    if (const auto e = entry(result, ACAMERA_CONTROL_AE_EXPOSURE_COMPENSATION); e && e->data.i32 && e->count >= 1)
        observation.evSteps = e->data.i32[0];
    if (const auto e = entry(result, ACAMERA_CONTROL_AF_STATE); e && e->data.u8 && e->count >= 1)
        observation.afState = e->data.u8[0];
    if (const auto e = entry(result, ACAMERA_LENS_FOCUS_DISTANCE); e && e->data.f && e->count >= 1)
        observation.focusDistance = e->data.f[0];
    if (capabilities.faceDetectSupported) {
        const auto rects = entry(result, ACAMERA_STATISTICS_FACE_RECTANGLES);
        const auto scores = entry(result, ACAMERA_STATISTICS_FACE_SCORES);
        const auto mode = entry(result, ACAMERA_STATISTICS_FACE_DETECT_MODE);
        const bool full = mode && mode->data.u8 && mode->count &&
                          mode->data.u8[0] == ACAMERA_STATISTICS_FACE_DETECT_MODE_FULL;
        const auto landmarks = full ? entry(result, ACAMERA_STATISTICS_FACE_LANDMARKS) : std::nullopt;
        const auto ids = full ? entry(result, ACAMERA_STATISTICS_FACE_IDS) : std::nullopt;
        if (rects && rects->data.i32) {
            observation.faces = normalizeCameraFaces(geometry.activeArray, rects->data.i32, rects->count,
                                                     scores ? scores->data.u8 : nullptr, scores ? scores->count : 0,
                                                     landmarks ? landmarks->data.i32 : nullptr, landmarks ? landmarks->count : 0,
                                                     ids ? ids->data.i32 : nullptr, ids ? ids->count : 0);
        }
    }
    return observation;
}

}  // namespace rawrcam::camera
