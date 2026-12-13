#include "camera/CameraDiscovery.h"

#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <media/NdkImage.h>

#include <algorithm>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>

#include "camera/CameraMetadataTags.h"

namespace rawrcam::camera {
namespace {

std::optional<ACameraMetadata_const_entry> entry(const ACameraMetadata* metadata, uint32_t tag) {
    if (!metadata) return std::nullopt;
    ACameraMetadata_const_entry value{};
    if (ACameraMetadata_getConstEntry(metadata, tag, &value) != ACAMERA_OK) return std::nullopt;
    return value;
}

std::string formatRawSizeList(const ACameraMetadata* characteristics) {
    const auto e = entry(characteristics, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    if (!e || !e->data.i32 || e->count < 4) return {};

    std::ostringstream out;
    bool first = true;
    for (uint32_t i = 0; i + 3 < e->count; i += 4) {
        const int32_t format = e->data.i32[i];
        if ((format != AIMAGE_FORMAT_RAW16 && format != AIMAGE_FORMAT_RAW10) ||
            e->data.i32[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) {
            continue;
        }
        if (!first) out << ',';
        first = false;
        out << e->data.i32[i + 1] << 'x' << e->data.i32[i + 2] << (format == AIMAGE_FORMAT_RAW10 ? ":RAW10" : "");
    }
    return out.str();
}

// Vendor characteristics that say which sensor modes and stream sizes a camera really has. They are
// not in the framework's key list, so they are looked up by name and logged once per camera and process.
constexpr const char* kVendorCharacteristicKeys[] = {
    "org.quic.camera2.sensormode.info.SensorModeTable",
    "org.codeaurora.qcamera3.quadra_cfa.is_qcfa_sensor",
    "org.codeaurora.qcamera3.quadra_cfa.availableStreamConfigurations",
    "xiaomi.scaler.availableStreamConfigurations",
    "xiaomi.scaler.availableLimitStreamConfigurations",
    "xiaomi.scaler.availableSuperResolutionStreamConfigurations",
    "com.xiaomi.scaler.availableManualRawStreamConfigurations",
};
constexpr uint32_t kVendorKeyValueLimit = 400;

void emitVendorCharacteristics(const ACameraMetadata* characteristics, const std::string& cameraId,
                               const CameraDiagnostic& diagnostic) {
    static std::mutex mutex;
    static std::set<std::string> done;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (done.count(cameraId)) return;
    }
    bool logged = false;
    for (const char* name : kVendorCharacteristicKeys) {
        const auto tag = resolveMetadataTagByNameCompat(characteristics, cameraId.c_str(), name, nullptr);
        if (!tag) continue;
        const auto e = entry(characteristics, *tag);
        if (!e) continue;
        std::ostringstream line;
        line << "CAMERA_VENDOR_CHARACTERISTIC cameraId=" << cameraId << " name=" << name << " count=" << e->count
             << " values=";
        const uint32_t shown = std::min(e->count, kVendorKeyValueLimit);
        for (uint32_t i = 0; i < shown; ++i) {
            if (i) line << ',';
            if (e->type == ACAMERA_TYPE_INT32 && e->data.i32) line << e->data.i32[i];
            else if (e->type == ACAMERA_TYPE_BYTE && e->data.u8) line << static_cast<int>(e->data.u8[i]);
            else line << '?';
        }
        if (shown < e->count) line << ",...";
        diagnostic(line.str());
        logged = true;
    }
    // A camera with none of these keys (or a resolver not installed yet) is tried again next time.
    if (logged) {
        std::lock_guard<std::mutex> lock(mutex);
        done.insert(cameraId);
    }
}

}  // namespace

std::set<std::string> enumeratedCameraIds(ACameraManager* manager) {
    if (!manager) return {};
    ACameraIdList* list = nullptr;
    std::set<std::string> enumerated;
    if (ACameraManager_getCameraIdList(manager, &list) == ACAMERA_OK && list) {
        for (int i = 0; i < list->numCameras; ++i) {
            if (list->cameraIds[i]) enumerated.insert(list->cameraIds[i]);
        }
    }
    if (list) ACameraManager_deleteCameraIdList(list);
    return enumerated;
}
namespace {
// Hidden vendor ids are not always contiguous (some phones expose 14..23 with
// gaps below), so probing keeps going until kHiddenIdGap ids in a row past the
// last hit are missing, up to kHiddenIdMax.
constexpr int kHiddenIdGap = 16;
constexpr int kHiddenIdMax = 63;

bool hasCharacteristics(ACameraManager* manager, const std::string& id) {
    ACameraMetadata* characteristics = nullptr;
    const bool ok = ACameraManager_getCameraCharacteristics(manager, id.c_str(), &characteristics) == ACAMERA_OK &&
                    characteristics;
    if (characteristics) ACameraMetadata_free(characteristics);
    return ok;
}

// The hidden ids of a device never change while the listed ones stay the same, but finding them costs a failed
// binder lookup per missing id (28 or more) on every camera start. The result is kept for as long as the listed ids
// are the same; an empty list (the camera service restarting) is never kept.
std::mutex gCandidatesMutex;
std::set<std::string> gCandidatesFor;
std::vector<std::string> gCandidates;
std::set<std::string> gEmittedFor;  // the listed ids the discovery lines were last written for

std::vector<std::string> discoveryCandidates(ACameraManager* manager, const std::set<std::string>& enumerated) {
    if (!enumerated.empty()) {
        std::lock_guard<std::mutex> lock(gCandidatesMutex);
        if (enumerated == gCandidatesFor && !gCandidates.empty()) return gCandidates;
    }
    std::vector<std::string> ids;
    int lastHit = -1;
    for (int id = 0; id <= kHiddenIdMax && id - lastHit <= kHiddenIdGap; ++id) {
        const auto name = std::to_string(id);
        if (enumerated.count(name) || hasCharacteristics(manager, name)) {
            ids.push_back(name);
            lastHit = id;
        }
    }
    for (const auto& id : enumerated) {
        if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    }
    if (!enumerated.empty()) {
        std::lock_guard<std::mutex> lock(gCandidatesMutex);
        gCandidatesFor = enumerated;
        gCandidates = ids;
    }
    return ids;
}
}  // namespace

std::vector<std::string> cameraDiscoveryCandidates(ACameraManager* manager) {
    if (!manager) return {};
    return discoveryCandidates(manager, enumeratedCameraIds(manager));
}

void emitCameraDiscovery(ACameraManager* manager, const CameraDiagnostic& diagnostic) {
    if (!manager || !diagnostic) return;
    const auto enumerated = enumeratedCameraIds(manager);
    {
        // One write per process (and per change of the listed ids): every camera start would repeat the same lines.
        std::lock_guard<std::mutex> lock(gCandidatesMutex);
        if (!enumerated.empty() && enumerated == gEmittedFor) return;
    }
    bool complete = true;
    for (const auto& cameraId : discoveryCandidates(manager, enumerated)) {
        ACameraMetadata* characteristics = nullptr;
        if (ACameraManager_getCameraCharacteristics(manager, cameraId.c_str(), &characteristics) != ACAMERA_OK ||
            !characteristics) {
            complete = false;  // the service is not steady yet: the next start writes the lines again
            continue;
        }

        const auto facing = entry(characteristics, ACAMERA_LENS_FACING);
        const auto focal = entry(characteristics, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        const auto pixel = entry(characteristics, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE);

        std::ostringstream line;
        line << "CAMERA_NDK_DISCOVERY cameraId=" << cameraId
             << " enumerated=" << (enumerated.count(cameraId) ? "true" : "false")
             << " facing=" << (facing && facing->count ? static_cast<int>(facing->data.u8[0]) : -1) << " focalLengths=";
        if (focal && focal->data.f) {
            for (uint32_t i = 0; i < focal->count; ++i) {
                if (i) line << ',';
                line << focal->data.f[i];
            }
        }
        line << " rawSizes=" << formatRawSizeList(characteristics);
        if (pixel && pixel->data.i32 && pixel->count >= 2) {
            line << " pixelArray=" << pixel->data.i32[0] << 'x' << pixel->data.i32[1];
        }
        diagnostic(line.str());
        emitVendorCharacteristics(characteristics, cameraId, diagnostic);
        ACameraMetadata_free(characteristics);
    }
    if (complete && !enumerated.empty()) {
        std::lock_guard<std::mutex> lock(gCandidatesMutex);
        gEmittedFor = enumerated;
    }
}

std::vector<geometry::RawStreamOption> rawOutputStreams(const ACameraMetadata* characteristics) {
    std::vector<geometry::RawStreamOption> out;
    const auto e = entry(characteristics, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    if (!e || !e->data.i32) return out;

    for (uint32_t i = 0; i + 3 < e->count; i += 4) {
        if (e->data.i32[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT) continue;
        const int32_t format = e->data.i32[i];
        if (format != AIMAGE_FORMAT_RAW16 && format != AIMAGE_FORMAT_RAW10) continue;
        if (e->data.i32[i + 1] <= 0 || e->data.i32[i + 2] <= 0) continue;
        out.push_back(
            {format == AIMAGE_FORMAT_RAW10 ? geometry::RawPixelFormat::Raw10 : geometry::RawPixelFormat::Raw16,
             static_cast<uint32_t>(e->data.i32[i + 1]), static_cast<uint32_t>(e->data.i32[i + 2])});
    }
    return out;
}

std::vector<std::pair<int32_t, int32_t>> yuvOutputSizes(const ACameraMetadata* characteristics) {
    std::vector<std::pair<int32_t, int32_t>> out;
    const auto e = entry(characteristics, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
    if (!e || !e->data.i32) return out;
    for (uint32_t i = 0; i + 3 < e->count; i += 4) {
        if (e->data.i32[i] != AIMAGE_FORMAT_YUV_420_888 ||
            e->data.i32[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT)
            continue;
        out.emplace_back(e->data.i32[i + 1], e->data.i32[i + 2]);
    }
    return out;
}

}  // namespace rawrcam::camera
