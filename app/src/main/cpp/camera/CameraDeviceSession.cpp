#include "camera/CameraDeviceSession.h"
#include "camera/VendorCameraGate.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <sys/system_properties.h>
#include <camera/NdkCameraMetadataTags.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "camera/CameraControlCapabilities.h"
#include "imaging/LoficGrab.h"
#include "imaging/RawPixelSource.h"
#include "camera/CameraDiscovery.h"
#include "camera/CameraKeyInjection.h"
#include "camera/CompanionStreamSize.h"
#include "camera/JavaCameraDriver.h"
#include "camera/NdkCameraDriver.h"
#include "camera/VendorGatePreset.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "geometry/CfaPattern.h"
#include "metadata/CameraMetadataReader.h"
#include "camera/CameraMetadataTags.h"

namespace rawrcam::camera {
namespace {
bool ok(int status) { return status == ACAMERA_OK; }
std::string statusText(int status) { return std::to_string(status); }

// Detached device closes still in flight. ACameraDevice_close runs on its own thread so a wedged HAL cannot
// stall teardown, but opening the next camera while one is still closing makes some HALs (MediaTek) refuse with
// MAX_CAMERA_IN_USE. open() waits for these, bounded, before it tries.
std::mutex gPendingCloseMutex;
std::condition_variable gPendingCloseCv;
int gPendingCloses = 0;

// Rawr 17U fork, mikebilly (Dec 15): one count for every session object, so the next lens brought up beside the
// one in use (NativeCameraController overlapLensSwitchLocked) never shares a generation with it.
uint64_t nextSessionGeneration() {
    static std::atomic<uint64_t> next{0};
    return next.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Total time open() may spend waiting for closes and retrying an "in use" refusal.
constexpr std::chrono::milliseconds kOpenBudget{3500};
constexpr std::chrono::milliseconds kOpenRetryInitial{40};
// Short enough to catch the camera as soon as the service re-announces it: a Galaxy S23 Ultra needs about
// 1.4 s and a 400 ms step both overshoots that by up to 400 ms and fits only eight tries in the budget.
constexpr std::chrono::milliseconds kOpenRetryMax{120};

// Cameras that could share this camera's sensor: its logical camera's physical ids, then every listed id.
std::vector<std::string> sensorSiblingIds(ACameraManager* manager, const ACameraMetadata* chars, const std::string& self) {
    std::vector<std::string> ids;
    const auto add = [&](const std::string& id) {
        if (!id.empty() && id != self && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    };
    ACameraMetadata_const_entry physical{};
    if (ACameraMetadata_getConstEntry(chars, ACAMERA_LOGICAL_MULTI_CAMERA_PHYSICAL_IDS, &physical) == ACAMERA_OK &&
        physical.data.u8) {
        std::string current;
        for (uint32_t i = 0; i < physical.count; ++i) {
            if (physical.data.u8[i] == 0) { add(current); current.clear(); }
            else current += char(physical.data.u8[i]);
        }
        add(current);
    }
    ACameraIdList* list = nullptr;
    if (ACameraManager_getCameraIdList(manager, &list) == ACAMERA_OK && list) {
        for (int i = 0; i < list->numCameras; ++i) add(list->cameraIds[i]);
        ACameraManager_deleteCameraIdList(list);
    }
    return ids;
}

// Same sensor: same pixel array, same first focal length (the HAL's own 1x physical camera).
bool sameSensor(const ACameraMetadata* a, const ACameraMetadata* b) {
    ACameraMetadata_const_entry pa{}, pb{}, fa{}, fb{};
    if (ACameraMetadata_getConstEntry(a, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, &pa) != ACAMERA_OK ||
        ACameraMetadata_getConstEntry(b, ACAMERA_SENSOR_INFO_PIXEL_ARRAY_SIZE, &pb) != ACAMERA_OK ||
        pa.count < 2 || pb.count < 2 || pa.data.i32[0] != pb.data.i32[0] || pa.data.i32[1] != pb.data.i32[1])
        return false;
    if (ACameraMetadata_getConstEntry(a, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &fa) != ACAMERA_OK ||
        ACameraMetadata_getConstEntry(b, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &fb) != ACAMERA_OK ||
        fa.count < 1 || fb.count < 1)
        return false;
    return std::abs(fa.data.f[0] - fb.data.f[0]) <= 0.01f * std::max(fa.data.f[0], fb.data.f[0]);
}
}  // namespace
CameraDeviceSession::CameraDeviceSession() {
    manager_ = ACameraManager_create();
    if (!manager_) throw std::runtime_error("ACameraManager_create failed");
}
CameraDeviceSession::~CameraDeviceSession() {
    releaseHeldGate();
    releaseCharacteristics();
    if (manager_) ACameraManager_delete(manager_);
}
void CameraDeviceSession::releaseRequestOutputs(bool orphan) noexcept {
    if (orphan) {
        // The orphaned session may still write to the companion and capture windows and use its outputs.
        (void)request_.release();
        (void)sessionParameters_.release();
        (void)closedSession_.release();
        (void)closingSession_.release();
        captureWindow_ = nullptr;
        captureConfigured_ = false;
        separatePhotoSession_ = viewfinderDown_ = photoSessionOpen_ = false;
        companionReader_ = nullptr;
        companionWindow_ = nullptr;
        companionTargeted_ = false;
        rawUntargeted_ = parkCompanionAdded_ = false;
        companionFromProfile_ = false;
        auxJpegReader_ = nullptr;
    monitorConfigured_ = monitorTargeted_ = false;
        auxJpegConfigured_ = false;
        releaseLoficReaders(true);
        return;
    }
    request_.reset();
    sessionParameters_.reset();
    closedSession_.reset();
    closingSession_.reset();
    captureWindow_ = nullptr;
    captureConfigured_ = false;
    separatePhotoSession_ = viewfinderDown_ = photoSessionOpen_ = false;
    viewfinderRoute_.reset();
    viewfinderCallbacks_ = nullptr;
    viewfinderPipeline_ = nullptr;
    stillKeys_.clear();
    companionWindow_ = nullptr;
    companionTargeted_ = false;
    rawUntargeted_ = parkCompanionAdded_ = false;
    monitorConfigured_ = monitorTargeted_ = false;
    if (companionReader_) AImageReader_delete(companionReader_);
    companionReader_ = nullptr;
    companionFromProfile_ = false;
    auxJpegConfigured_ = false;
    if (auxJpegReader_) AImageReader_delete(auxJpegReader_);
    auxJpegReader_ = nullptr;
    releaseLoficReaders(false);
}
void CameraDeviceSession::releaseLoficReaders(bool orphan) noexcept {
    for (AImageReader** reader : {&loficDummyReader_, &loficVideoReader_, &loficShortReader_}) {
        // An orphaned session may still write to them.
        if (*reader && !orphan) AImageReader_delete(*reader);
        *reader = nullptr;
    }
    loficVideoWindow_ = loficShortWindow_ = nullptr;
    imaging::LoficGrab::instance().setActive(false);
}
ANativeWindow* CameraDeviceSession::addDrainedReader(uint32_t width, uint32_t height, int32_t format, uint64_t usage,
                                                     AImageReader*& reader, const char* label, const Diagnostic& diag) {
    const auto fail = [&](const char* stage, int status) -> ANativeWindow* {
        diag(std::string("CAMERA_LOFIC_STREAM output=") + label + " size=" + std::to_string(width) + "x" +
             std::to_string(height) + " stage=" + stage + " status=" + std::to_string(status));
        return nullptr;
    };
    const media_status_t ms = AImageReader_newWithUsage(int32_t(width), int32_t(height), format, usage, 2, &reader);
    if (ms != AMEDIA_OK || !reader) return fail("reader", ms);
    AImageReader_ImageListener listener{};
    listener.onImageAvailable = [](void*, AImageReader* r) {
        AImage* image = nullptr;
        while (AImageReader_acquireNextImage(r, &image) == AMEDIA_OK && image) {
            AImage_delete(image);
            image = nullptr;
        }
    };
    // The Short (RAW10 rows 5120 bytes apart): how many rows it fills, every 90th frame.
    if (std::string(label) == "short_raw") {
        listener.onImageAvailable = [](void*, AImageReader* r) {
            static std::atomic<uint32_t> counter{0};
            AImage* image = nullptr;
            while (AImageReader_acquireNextImage(r, &image) == AMEDIA_OK && image) {
                if (imaging::LoficGrab::instance().wanted()) {
                    uint8_t* data = nullptr;
                    int length = 0;
                    int32_t width = 0, height = 0;
                    int64_t timestampNs = 0;
                    AImage_getWidth(image, &width);
                    AImage_getHeight(image, &height);
                    AImage_getTimestamp(image, &timestampNs);
                    if (AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK && data &&
                        width >= 4 && width % 4 == 0 && height > 0 && length > 0) {
                        const size_t rowBytes = size_t(width) / 4u * 5u;
                        const uint32_t rows = imaging::filledRows(
                            data, rowBytes, uint32_t(std::min<int64_t>(height, int64_t(length) / int64_t(rowBytes))));
                        imaging::LoficGrab::instance().offerShort(timestampNs, data, uint32_t(width), rows);
                    }
                }
                // Metering requires exact timestamps and is independent of display fusion.
                auto& grab = imaging::LoficGrab::instance();
                const bool previewMerge = imaging::LoficGrab::viewfinderMergeEnabled();
                const bool liveMeter = grab.liveMeterWanted();
                if (previewMerge || liveMeter) {
                    uint8_t* data = nullptr;
                    int length = 0;
                    int32_t width = 0, height = 0;
                    int64_t timestampNs = 0;
                    AImage_getWidth(image, &width);
                    AImage_getHeight(image, &height);
                    AImage_getTimestamp(image, &timestampNs);
                    if (AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK && data &&
                        width >= 4 && width % 4 == 0 && height > 0 && length > 0) {
                        const size_t rowBytes = size_t(width) / 4u * 5u;
                        const uint32_t rows = uint32_t(std::min<int64_t>(height, int64_t(length) / int64_t(rowBytes)));
                        if (liveMeter)
                            grab.offerMeterShort(timestampNs, data, rowBytes, uint32_t(width), rows);
                        if (previewMerge)
                            grab.keepViewfinderShort(timestampNs, data, rowBytes, rows);
                    }
                }
                // Rawr 17U fork, adaptive LOFIC exposure: the Short's highlight headroom, every 15th frame (0.5 s).
                if ((counter % 15u) == 0u) {
                    uint8_t* data = nullptr;
                    int length = 0;
                    int32_t width = 0, height = 0;
                    AImage_getWidth(image, &width);
                    AImage_getHeight(image, &height);
                    if (AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK && data && width > 0 && height > 0) {
                        const size_t rowBytes = size_t(width) / 4u * 5u;
                        const uint32_t rows = uint32_t(std::min<int64_t>(height, int64_t(length) / int64_t(rowBytes)));
                        const float ev = imaging::LoficGrab::sampleShortHeadroomEv(data, rowBytes, rows, uint32_t(width));
                        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::steady_clock::now().time_since_epoch())
                                                .count();
                        imaging::LoficGrab::instance().noteShortHeadroom(ev, now);
                        if ((counter % 90u) == 0u)
                            __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "LOFIC_SHORT_HEADROOM ev=%.2f", ev);
                    }
                }
                if ((counter++ % 90u) == 0u) {
                    uint8_t* data = nullptr;
                    int length = 0;
                    int32_t height = 0;
                    AImage_getHeight(image, &height);
                    if (AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK && data && height > 0)
                        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                                            "LOFIC_SHORT_ROWS filled=%u of %d length=%d",
                                            imaging::filledRows(data, 5120, uint32_t(std::min<int64_t>(
                                                                                   height, length / 5120))),
                                            height, length);
                }
                AImage_delete(image);
                image = nullptr;
            }
        };
    }
    if (const auto ls = AImageReader_setImageListener(reader, &listener); ls != AMEDIA_OK) return fail("listener", ls);
    ANativeWindow* window = nullptr;
    if (const auto ws = AImageReader_getWindow(reader, &window); ws != AMEDIA_OK || !window) return fail("window", ws);
    std::ostringstream line;
    line << "CAMERA_LOFIC_STREAM output=" << label << " size=" << width << "x" << height << " format=0x" << std::hex
         << format << " usage=0x" << usage << " status=0";
    diag(line.str());
    return window;
}
void CameraDeviceSession::releaseCharacteristics() noexcept {
    if (characteristics_) ACameraMetadata_free(characteristics_);
    characteristics_ = nullptr;
    vendorTags_.clear();
}
std::optional<int64_t> CameraDeviceSession::vendorResultValue(const ACameraMetadata* result, const std::string& name) {
    if (!result || !characteristics_ || !cameraContext_) return std::nullopt;
    auto it = vendorTags_.find(name);
    if (it == vendorTags_.end())
        it = vendorTags_.emplace(name, resolveMetadataTagByNameCompat(characteristics_, cameraContext_->cameraId.c_str(),
                                                                      name.c_str(), nullptr)).first;
    if (!it->second) return std::nullopt;
    ACameraMetadata_const_entry e{};
    if (ACameraMetadata_getConstEntry(result, *it->second, &e) != ACAMERA_OK || e.count == 0) return std::nullopt;
    switch (e.type) {
        case ACAMERA_TYPE_BYTE: return e.data.u8[0];
        case ACAMERA_TYPE_INT32: return e.data.i32[0];
        case ACAMERA_TYPE_INT64: return e.data.i64[0];
        default: return std::nullopt;
    }
}
std::optional<double> CameraDeviceSession::vendorResultReal(const ACameraMetadata* result, const std::string& name) {
    if (!result || !characteristics_ || !cameraContext_) return std::nullopt;
    auto it = vendorTags_.find(name);
    if (it == vendorTags_.end())
        it = vendorTags_.emplace(name, resolveMetadataTagByNameCompat(characteristics_, cameraContext_->cameraId.c_str(),
                                                                      name.c_str(), nullptr)).first;
    if (!it->second) return std::nullopt;
    ACameraMetadata_const_entry e{};
    if (ACameraMetadata_getConstEntry(result, *it->second, &e) != ACAMERA_OK || e.count == 0) return std::nullopt;
    switch (e.type) {
        case ACAMERA_TYPE_FLOAT: return e.data.f[0];
        case ACAMERA_TYPE_DOUBLE: return e.data.d[0];
        default: return std::nullopt;
    }
}
void CameraDeviceSession::logKeyResultsOnce(const ACameraMetadata* result, const Diagnostic& diag) {
    if (!resultKeysPending_ || !result) return;
    resultKeysPending_ = false;
    logKeyResults(result, characteristics_, resultKeys_, resultKeysCameraId_.c_str(), resultKeysLensId_, diag);
}
void CameraDeviceSession::releaseHeldGate() noexcept {
    if (heldGate_.empty()) return;
    releaseVendorCameraGate(heldGate_);
    heldGate_.clear();
}
void CameraDeviceSession::closeDeviceDetached(std::function<void()> afterClose) {
    std::unique_ptr<CameraDeviceDriver> closing = std::move(device_);
    {
        std::lock_guard<std::mutex> lock(gPendingCloseMutex);
        ++gPendingCloses;
    }
    std::thread([closing = std::move(closing), afterClose = std::move(afterClose)]() mutable {
        if (closing) closing->close();
        closing.reset();
        if (afterClose) afterClose();
        {
            std::lock_guard<std::mutex> lock(gPendingCloseMutex);
            --gPendingCloses;
        }
        gPendingCloseCv.notify_all();
    }).detach();
}

bool CameraDeviceSession::waitForDetachedCloses(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(gPendingCloseMutex);
    return gPendingCloseCv.wait_for(lock, timeout, [] { return gPendingCloses == 0; });
}

std::optional<std::pair<uint32_t, uint32_t>> CameraDeviceSession::negotiatedRawSize(const LensRoute& route) const {
    if (!manager_) return std::nullopt;
    if (route.highResLive && route.preferredStream.width && route.preferredStream.height)
        return std::make_pair(uint32_t(route.preferredStream.width), uint32_t(route.preferredStream.height));
    const std::string& id = route.physicalCameraId.empty() ? route.cameraId : route.physicalCameraId;
    ACameraMetadata* chars = nullptr;
    if (!ok(ACameraManager_getCameraCharacteristics(manager_, id.c_str(), &chars)) || !chars) return std::nullopt;
    const auto negotiated = geometry::negotiateRawStream(rawOutputStreams(chars), route.preferredStream);
    ACameraMetadata_free(chars);
    if (!negotiated) return std::nullopt;
    return std::make_pair(uint32_t(negotiated->width), uint32_t(negotiated->height));
}
std::optional<LensRoute> CameraDeviceSession::select(const LensRoute& requested, const Diagnostic& diag, bool retry) {
    generation_ = nextSessionGeneration();
    selectRejectedTransient_ = false;
    if (!retry) emitCameraDiscovery(manager_, diag);
    ACameraMetadata* chars = nullptr;
    const camera_status_t cs = ACameraManager_getCameraCharacteristics(manager_, requested.cameraId.c_str(), &chars);
    if (!ok(cs) || !chars) {
        // The service answers INVALID_PARAMETER for an id it does not list. An id that listed before and is gone now
        // is a device still closing (a forced close leaves it unlisted for seconds), not a camera that is absent.
        selectRejectedTransient_ = cs == ACAMERA_ERROR_INVALID_PARAMETER && seenCameraIds_.count(requested.cameraId) > 0;
        if (!retry)
            diag("CAMERA_NDK_SELECTION_REJECT cameraId=" + requested.cameraId +
                 " stage=characteristics status=" + statusText(cs) + (selectRejectedTransient_ ? " transient=1" : ""));
        return std::nullopt;
    }
    seenCameraIds_.insert(requested.cameraId);
    if (retry) emitCameraDiscovery(manager_, diag);

    // A physical sub-camera streams through its logical parent: the device,
    // controls and vendor keys stay on the logical camera, while the RAW
    // stream sizes and sensor/color metadata come from the physical camera.
    ACameraMetadata* sensorChars = chars;
    if (!requested.physicalCameraId.empty()) {
        sensorChars = nullptr;
        const camera_status_t ps = ACameraManager_getCameraCharacteristics(
            manager_, requested.physicalCameraId.c_str(), &sensorChars);
        if (!ok(ps) || !sensorChars) {
            ACameraMetadata_free(chars);
            diag("CAMERA_NDK_SELECTION_REJECT cameraId=" + requested.cameraId +
                 " physicalCameraId=" + requested.physicalCameraId + " stage=physical_characteristics status=" +
                 statusText(ps));
            return std::nullopt;
        }
    }
    const auto releaseSensorChars = [&] {
        if (sensorChars != chars) ACameraMetadata_free(sensorChars);
        sensorChars = nullptr;
    };

    // An unlisted (vendor full-size) stream is configured as the profile says; the HAL decides at configure time.
    const auto negotiated =
        requested.highResLive && requested.preferredStream.width && requested.preferredStream.height
            ? std::optional<geometry::RawStreamOption>(geometry::RawStreamOption{requested.preferredStream.format,
                                                                                requested.preferredStream.width,
                                                                                requested.preferredStream.height})
            : geometry::negotiateRawStream(rawOutputStreams(sensorChars), requested.preferredStream);
    if (!negotiated) {
        releaseSensorChars();
        ACameraMetadata_free(chars);
        diag("CAMERA_NDK_SELECTION_REJECT cameraId=" + requested.cameraId + " stage=raw_stream reason=no_usable_raw");
        return std::nullopt;
    }
    LensRoute route = requested;
    route.stream = *negotiated;
    {
        const auto& p = requested.preferredStream;
        std::ostringstream line;
        line << "CAMERA_NDK_RAW_STREAM_NEGOTIATED cameraId=" << route.cameraId
             << " physicalCameraId=" << (route.physicalCameraId.empty() ? "none" : route.physicalCameraId)
             << " lensId=" << route.lensId
             << " requested=" << geometry::rawPixelFormatName(p.format) << ':' << p.width << 'x' << p.height
             << " selected=" << geometry::rawPixelFormatName(route.stream.format) << ':' << route.stream.width << 'x'
             << route.stream.height;
        diag(line.str());
    }

    std::string metadataError;
    auto parsed = metadata::readCameraContextMetadata(sensorChars,
                                                      route.logicalGroup ? route.physicalCameraId : route.cameraId,
                                                      route.lensId, generation_,
                                                      route.stream.width, route.stream.height, &metadataError);
    releaseSensorChars();
    if (!parsed) {
        ACameraMetadata_free(chars);

        diag("CAMERA_NDK_SELECTION_REJECT cameraId=" + route.cameraId + " stage=metadata error=" + metadataError);
        return std::nullopt;
    }
    parsed->rawFormat = route.stream.format;
    parsed->rawReaderUsage = route.rawBufferUsage;
    parsed->rawBufferCount = route.rawBufferCount;
    parsed->rawBufferTestFirst = route.rawBufferTestFirst;
    parsed->rawBufferFallBack = route.rawBufferFallBack;
    parsed->photoBufferUsage = route.photoBufferUsage;
    parsed->photoBufferCount = route.photoBufferCount;
    parsed->photoStream = route.photoStream.has_value();
    parsed->guardStillExposure = requiresStillExposureGuard(route);
    parsed->cfaBlock = route.sensorLayoutBlock;
    parsed->rawPacked14 = route.lofic;
    parsed->lateViewfinderResults = route.photoStream.has_value() && route.companionSize.has_value();
    parsed->photoKeepsCorner = route.photoStream.has_value() && route.photoKeepsCorner;
    parsed->photoCfaBlock = route.photoSensorLayoutBlock;
    parsed->cropLeft = route.cropLeft;
    parsed->cropTop = route.cropTop;
    parsed->cropRight = route.cropRight;
    parsed->cropBottom = route.cropBottom;
    parsed->highFpsCropLeft = route.highFpsCropLeft;
    parsed->highFpsCropTop = route.highFpsCropTop;
    parsed->highFpsCropRight = route.highFpsCropRight;
    parsed->highFpsCropBottom = route.highFpsCropBottom;
    parsed->photoReduced = route.photoReduced;
    parsed->photoReduced25 = route.photoReduced25;
    parsed->photoHalf = route.photoHalf;
    parsed->photoPhaseFit = route.photoPhaseFit;
    // Rawr 17U fork: the 17 Ultra's main sensor at 50 MP (1x 50MP Q) has one lens per 2x2 block, whose halves see the
    // image apart by depth: its samples are placed (QuadPlacement.h). By sensor, not by profile, so lens profiles
    // saved earlier get it too. The 200 MP tele and every other phone keep Ed's correction.
    {
        char device[PROP_VALUE_MAX] = {};
        __system_property_get("ro.product.device", device);
        parsed->photoPlacement = route.photoPhaseFit && route.photoSensorLayoutBlock == 2u && !route.photoHalf &&
                                 !route.photoReduced && !route.photoReduced25 && route.cameraId == "2" &&
                                 std::string(device) == "nezha";
    }
    parsed->cfaLiveQuality = route.liveRemosaic;
    parsed->cfaPhotoQuality = route.photoRemosaic;
    parsed->profileDistortion = route.distortion;
    parsed->profileMirror = route.mirror;
    if (const int repaired = color::repairPlaceholderForwardMatrices(parsed->color); repaired > 0)
        diag("CAMERA_FORWARD_MATRIX_PLACEHOLDER cameraId=" + route.cameraId + " lens=" + route.lensId +
             " replaced=" + std::to_string(repaired) + " source=color_matrix");
    // A logical camera can publish no camera colour at all (OPPO Find X9 Ultra 1x: the ColorMatrix is sRGB with
    // white balance baked in), while the physical camera behind it has the real calibration. Borrow that.
    if (route.physicalCameraId.empty() && color::hasPlaceholderForwardMatrix(parsed->color)) {
        bool borrowed = false;
        for (const auto& id : sensorSiblingIds(manager_, chars, route.cameraId)) {
            ACameraMetadata* donorChars = nullptr;
            if (!ok(ACameraManager_getCameraCharacteristics(manager_, id.c_str(), &donorChars)) || !donorChars) continue;
            std::string donorError;
            std::optional<metadata::CameraContextMetadata> donor;
            if (sameSensor(chars, donorChars))
                donor = metadata::readCameraContextMetadata(donorChars, id, route.lensId, generation_, route.stream.width,
                                                            route.stream.height, &donorError);
            ACameraMetadata_free(donorChars);
            if (!donor) continue;
            color::repairPlaceholderForwardMatrices(donor->color);
            if (color::hasPlaceholderForwardMatrix(donor->color)) continue;
            parsed->color = donor->color;
            diag("CAMERA_COLOR_BORROWED cameraId=" + route.cameraId + " lens=" + route.lensId + " from=" + id +
                 " reason=placeholder_forward_matrix");
            borrowed = true;
            break;
        }
        // No real calibration for this sensor anywhere (vivo V2562 and OPPO PKJ110 front cameras: ColorMatrix and
        // ForwardMatrix are all sRGB placeholders, and the ISP's per-frame matrix is identity). Camera RGB shown
        // as sRGB is visibly dull, so use the phone's main back camera calibration as a generic one. Its
        // CameraCalibration is that unit's own sensor trim, so it is reset to identity.
        if (!borrowed) {
            ACameraIdList* list = nullptr;
            if (ACameraManager_getCameraIdList(manager_, &list) == ACAMERA_OK && list) {
                for (int i = 0; i < list->numCameras && !borrowed; ++i) {
                    const std::string id = list->cameraIds[i];
                    if (id == route.cameraId) continue;
                    ACameraMetadata* donorChars = nullptr;
                    if (!ok(ACameraManager_getCameraCharacteristics(manager_, id.c_str(), &donorChars)) || !donorChars)
                        continue;
                    std::string donorError;
                    auto donor = metadata::readCameraContextMetadata(donorChars, id, route.lensId, generation_,
                                                                     route.stream.width, route.stream.height,
                                                                     &donorError);
                    ACameraMetadata_free(donorChars);
                    if (!donor || donor->lensFacing != ACAMERA_LENS_FACING_BACK) continue;
                    color::repairPlaceholderForwardMatrices(donor->color);
                    if (color::hasPlaceholderForwardMatrix(donor->color) || !donor->color.forwardMatrix1.valid)
                        continue;
                    metadata::Matrix3x3 identity{};   // rowMajor defaults to identity
                    identity.valid = true;
                    donor->color.calibrationTransform1 = identity;
                    donor->color.calibrationTransform2 = identity;
                    parsed->color = donor->color;
                    diag("CAMERA_COLOR_BORROWED cameraId=" + route.cameraId + " lens=" + route.lensId + " from=" + id +
                         " reason=generic_main_camera");
                    borrowed = true;
                }
                ACameraManager_deleteCameraIdList(list);
            }
        }
        if (!borrowed)
            diag("CAMERA_COLOR_PLACEHOLDER_UNRESOLVED cameraId=" + route.cameraId + " lens=" + route.lensId);
    }
    parsed->colourMatrix = route.colourMatrix;
    if (route.dcp) {
        if (auto calibration = color::dcpColorCalibration(*route.dcp)) {
            parsed->color = *calibration;
            parsed->dcpProfile = route.dcp;
            diag("DCP_PROFILE_APPLY lens=" + route.lensId + " " + color::describe(*route.dcp));
        }
    } else if (!route.dcpPath.empty()) {
        diag("DCP_PROFILE_SKIP lens=" + route.lensId + " error=" + route.dcpError);
    }
    if (route.colourOrder && int32_t(*route.colourOrder) != parsed->camera2Cfa) {
        // The black pattern is per sensor position: undo the reported order, apply the profile's.
        const auto pattern = geometry::reorderRggbByCode(parsed->baselineBlackLevelPhysicalRggb, parsed->camera2Cfa);
        parsed->baselineBlackLevelPhysicalRggb = geometry::reorderRggbByCode(pattern, *route.colourOrder);
        parsed->camera2Cfa = int32_t(*route.colourOrder);
        parsed->rawPreviewCfa = *route.colourOrder;
    }
    if (route.sensorLayoutBlock > 1 || route.colourOrder)
        diag("CAMERA_CFA_OVERRIDE lens=" + route.lensId + " block=" + std::to_string(route.sensorLayoutBlock) +
             " order=" + std::to_string(parsed->rawPreviewCfa) + " live=" + std::to_string(route.liveRemosaic) +
             " photo=" + std::to_string(route.photoRemosaic));

    cameraContext_ = std::make_shared<const metadata::CameraContextMetadata>(std::move(*parsed));
    characteristics_ = chars;
    diag(std::string("CAMERA_ZSL_PROBE enableZslInSessionKeys=") +
         (containsI32Tag(chars, ACAMERA_REQUEST_AVAILABLE_SESSION_KEYS, ACAMERA_CONTROL_ENABLE_ZSL) ? "true"
                                                                                                          : "false") +
         " repeatingIntent=PREVIEW enableZslRequest=false");

    return route;
}
CameraControlState CameraDeviceSession::initialControls(const LensRoute& route) const {
    return readInitialCameraControlState(characteristics_, route, generation_);
}
CameraControlState CameraDeviceSession::physicalInitialControls(const LensRoute& route) const {
    CameraControlState state = readInitialCameraControlState(characteristics_, route, generation_);
    if (route.physicalCameraId.empty()) return state;
    state.capabilities.cameraId = route.physicalCameraId;  // its controls are remembered per lens, not per camera 0
    if (!manager_) return state;
    ACameraMetadata* physical = nullptr;
    if (!ok(ACameraManager_getCameraCharacteristics(manager_, route.physicalCameraId.c_str(), &physical)) || !physical)
        return state;
    // The lens's own sensor and optics limits; modes, ranges and the rest stay the logical camera's (what its
    // requests are checked against).
    const CameraControlState own = readInitialCameraControlState(physical, route, generation_);
    ACameraMetadata_free(physical);
    auto& c = state.capabilities;
    const auto& o = own.capabilities;
    // The request goes to camera 0, which checks it against its own ranges: the lens's limits within those.
    if (o.sensitivityMax > 0 && std::max(c.sensitivityMin, o.sensitivityMin) <= std::min(c.sensitivityMax, o.sensitivityMax)) {
        c.sensitivityMin = std::max(c.sensitivityMin, o.sensitivityMin);
        c.sensitivityMax = std::min(c.sensitivityMax, o.sensitivityMax);
        c.advertisedSensitivityMax = std::min(c.advertisedSensitivityMax, o.advertisedSensitivityMax);
    }
    if (o.exposureTimeMaxNs > 0 &&
        std::max(c.exposureTimeMinNs, o.exposureTimeMinNs) <= std::min(c.exposureTimeMaxNs, o.exposureTimeMaxNs)) {
        c.exposureTimeMinNs = std::max(c.exposureTimeMinNs, o.exposureTimeMinNs);
        c.exposureTimeMaxNs = std::min(c.exposureTimeMaxNs, o.exposureTimeMaxNs);
        c.advertisedExposureTimeMaxNs = std::min(c.advertisedExposureTimeMaxNs, o.advertisedExposureTimeMaxNs);
    }
    if (o.maxFrameDurationNs > 0) c.maxFrameDurationNs = std::min(c.maxFrameDurationNs, o.maxFrameDurationNs);
    if (o.aperture > 0.0f) c.aperture = o.aperture;
    c.minimumFocusDistance = o.minimumFocusDistance;
    c.hyperfocalDistance = o.hyperfocalDistance;
    c.manualFocusSupported = o.manualFocusSupported;
    c.focusDistanceReadoutTrustworthy = o.focusDistanceReadoutTrustworthy;
    c.oisSupported = o.oisSupported;
    c.tapAfSupported = o.tapAfSupported;
    return state;
}
CameraDeviceSession::GroupLens CameraDeviceSession::takeSelectedAsGroupLens(const LensRoute& selected) const {
    GroupLens g;
    g.route = selected;
    g.generation = generation_;
    g.context = cameraContext_;
    g.staticLevels = staticLevelsForStream(selected, false);
    g.captureStaticLevels = staticLevelsForStream(selected, true);
    g.control = physicalInitialControls(selected);
    return g;
}
bool CameraDeviceSession::setGroupLensTargeted(const std::string& lensId, bool targeted, const Diagnostic& diag,
                                               bool resubmit) {
    if (!session_ || !request_) return false;
    ANativeWindow* window = nullptr;
    if (viewfinderRoute_ && viewfinderRoute_->lensId == lensId) window = rawWindow_;
    for (const auto& g : groupLenses_)
        if (g.route.lensId == lensId) window = g.window;
    if (!window) return false;
    RequestStatus s = targeted ? request_->addTarget(window) : request_->removeTarget(window);
    if (!ok(s)) {
        diag("CAMERA_LOGICAL_TARGET lens=" + lensId + " targeted=" + (targeted ? "1" : "0") +
             " stage=target status=" + statusText(s));
        return false;
    }
    if (!resubmit) return true;  // the caller's next submit sends it
    int sequenceId = 0;
    s = session_->setRepeating(*request_, &sequenceId);
    if (!ok(s)) {
        (void)(targeted ? request_->removeTarget(window) : request_->addTarget(window));
        diag("CAMERA_LOGICAL_TARGET lens=" + lensId + " targeted=" + (targeted ? "1" : "0") +
             " stage=repeating status=" + statusText(s));
        return false;
    }
    return true;
}
std::optional<LensRoute> CameraDeviceSession::activateGroupLens(const std::string& lensId, const Diagnostic& diag) {
    if (!viewfinderRoute_ || !cameraContext_) return std::nullopt;
    auto it = std::find_if(groupLenses_.begin(), groupLenses_.end(),
                           [&](const GroupLens& g) { return g.route.lensId == lensId; });
    if (it == groupLenses_.end()) return std::nullopt;
    GroupLens out;
    out.route = *viewfinderRoute_;
    out.generation = generation_;
    out.context = cameraContext_;
    out.window = rawWindow_;
    out.staticLevels = staticLevels_;
    out.captureStaticLevels = captureStaticLevels_;
    // Its own limits: known from its last activation, else read now (generation_ is still its own here).
    out.control = activeLensControl_ ? *activeLensControl_ : physicalInitialControls(out.route);
    activeLensControl_ = it->control;
    GroupLens in = std::move(*it);
    *it = std::move(out);
    const LensRoute leaving = it->route;
    viewfinderRoute_ = in.route;
    generation_ = in.generation;
    readerGeneration_ = in.generation;
    cameraContext_ = in.context;
    rawWindow_ = in.window;
    staticLevels_ = in.staticLevels;
    captureStaticLevels_ = in.captureStaticLevels;
    if (sessionContext_) sessionContext_->lensGeneration.store(generation_, std::memory_order_release);
    if (deviceContext_) deviceContext_->generation.store(generation_, std::memory_order_release);
    // Its request-scope keys (the tele's optics position) on the request, the lens left's off it (one request for
    // every lens: the tele's zoom code stayed on the 1x's frames); the next submit sends them.
    if (request_) {
        const auto keys = keysForLens(in.route);
        const int cleared = clearCameraKeySettings(request_.get(), characteristics_, resultKeys_, keys,
                                                   in.route.cameraId.c_str(), CameraKeySetting::Scope::Request);
        if (cleared > 0) diag("CAMERA_LOGICAL_KEYS_CLEARED lens=" + leaving.lensId + " count=" + std::to_string(cleared));
        (void)applyCameraKeySettings(request_.get(), characteristics_, keys, in.route.cameraId.c_str(),
                                     CameraKeySetting::Scope::Request, "lens", diag);
        resultKeys_ = keys;
        resultKeysLensId_ = in.route.lensId;
        resultKeysCameraId_ = in.route.cameraId;
        resultKeysPending_ = !resultKeys_.empty();
    }
    diag("CAMERA_LOGICAL_ACTIVE lens=" + in.route.lensId + " physicalCameraId=" + in.route.physicalCameraId +
         " generation=" + std::to_string(generation_) + " from=" + leaving.lensId);
    return leaving;
}
bool CameraDeviceSession::applyGroupLensKeys(const std::string& lensId, const Diagnostic& diag) {
    if (!request_) return false;
    for (const auto& g : groupLenses_) {
        if (g.route.lensId != lensId) continue;
        const auto keys = keysForLens(g.route);
        // The lens in use's off too, as activateGroupLens does: its frames from the cut request on are not shown.
        const int cleared = clearCameraKeySettings(request_.get(), characteristics_, resultKeys_, keys,
                                                   g.route.cameraId.c_str(), CameraKeySetting::Scope::Request);
        if (cleared > 0) diag("CAMERA_LOGICAL_KEYS_CLEARED lens=" + resultKeysLensId_ + " count=" +
                              std::to_string(cleared) + " stage=cut");
        if (keys.empty()) return true;
        const auto applied = applyCameraKeySettings(request_.get(), characteristics_, keys, g.route.cameraId.c_str(),
                                                    CameraKeySetting::Scope::Request, "lens", diag);
        return applied.failures.empty();
    }
    return false;
}
bool CameraDeviceSession::restoreActiveLensKeys(const std::string& lensId, const Diagnostic& diag) {
    if (!request_) return false;
    for (const auto& g : groupLenses_) {
        if (g.route.lensId != lensId) continue;
        const auto keys = keysForLens(g.route);
        (void)clearCameraKeySettings(request_.get(), characteristics_, keys, resultKeys_, g.route.cameraId.c_str(),
                                     CameraKeySetting::Scope::Request);
        if (!resultKeys_.empty())
            (void)applyCameraKeySettings(request_.get(), characteristics_, resultKeys_, resultKeysCameraId_.c_str(),
                                         CameraKeySetting::Scope::Request, "lens", diag);
        (void)applyOpticalZoomCode(diag);  // resultKeys_ holds the zoom code it was activated with
        return true;
    }
    return false;
}
void CameraDeviceSession::closeKeptDevice(const Diagnostic& diag, const std::string& reason) {
    if (!deviceKept_) return;
    deviceKept_ = false;
    diag("CAMERA_NDK_DEVICE_KEPT_CLOSE cameraId=" + keptCameraId_ + " " + reason);
    CameraDeviceCallbackContext* const closingContext = std::exchange(deviceContext_, nullptr);
    std::string gate = std::exchange(heldGate_, std::string());
    if (device_) {
        closeDeviceDetached([closingContext, gate] {
            delete closingContext;
            if (!gate.empty()) releaseVendorCameraGate(gate);
        });
    } else {
        delete closingContext;
        if (!gate.empty()) releaseVendorCameraGate(gate);
    }
}
bool CameraDeviceSession::open(const LensRoute& route, CameraCallbacks& callbacks, const Diagnostic& diag,
                               std::unique_lock<std::mutex>& controllerLock,
                               const std::function<bool()>& stillCurrent) {
    const auto deadline = std::chrono::steady_clock::now() + kOpenBudget;
    lastOpenReused_ = false;
    if (deviceKept_) {
        const bool reuse = device_ && keptCameraId_ == route.cameraId && heldGate_ == route.vendorGate &&
                           effectiveCameraApi(route) != CameraApi::Java;
        if (reuse) {
            deviceKept_ = false;
            if (deviceContext_) deviceContext_->generation.store(generation_, std::memory_order_release);
            diag("CAMERA_NDK_DEVICE_REUSED cameraId=" + route.cameraId + " lensId=" + route.lensId +
                 " generation=" + std::to_string(generation_));
            lastOpenReused_ = true;
            return true;
        }
        // Not the same camera after all: close the kept device as release() would have.
        closeKeptDevice(diag, "next=" + route.cameraId);
    }
    {
        std::unique_lock<std::mutex> lock(gPendingCloseMutex);
        if (gPendingCloses > 0) {
            diag("CAMERA_NDK_OPEN_WAIT_CLOSE pending=" + std::to_string(gPendingCloses) +
                 " cameraId=" + route.cameraId);
            // Device close drains callbacks that also need the controller lock.
            controllerLock.unlock();
            gPendingCloseCv.wait_until(lock, deadline, [] { return gPendingCloses == 0; });
            // Never reacquire the controller lock while holding the close lock:
            // a concurrent teardown takes them in the opposite order.
            lock.unlock();
            controllerLock.lock();
        }
    }

    // Vendor state the route needs while open; released when the device has closed.
    if (!route.vendorGate.empty() && heldGate_ != route.vendorGate) {
        releaseHeldGate();
        std::string gateError;
        if (!acquireVendorCameraGate(route.vendorGate, &gateError)) {
            diag("CAMERA_NDK_VENDOR_GATE_REFUSED gate=" + route.vendorGate + " cameraId=" + route.cameraId +
                 " reason=" + gateError);
            return false;
        }
        heldGate_ = route.vendorGate;
        diag("CAMERA_NDK_VENDOR_GATE_ACQUIRED gate=" + route.vendorGate + " cameraId=" + route.cameraId +
             " " + describeVendorCameraGate(route.vendorGate));
    }

    const bool java = effectiveCameraApi(route) == CameraApi::Java;
    auto backoff = kOpenRetryInitial;
    for (int attempt = 1;; ++attempt) {
        if (!stillCurrent()) return false;
        auto* deviceContext = callbacks.deviceContext(generation_);
        deviceContext_ = deviceContext;
        int os = ACAMERA_OK;
        if (java) {
            std::string error;
            device_ = openJavaCamera(route.cameraId, deviceContext, &os, &error);
            if (!device_) diag("CAMERA_JAVA_OPEN_FAILURE cameraId=" + route.cameraId + " status=" + statusText(os) +
                               " reason=" + error);
        } else {
            auto state = CameraCallbacks::deviceState(deviceContext);
            ACameraDevice* device = nullptr;
            os = ACameraManager_openCamera(manager_, route.cameraId.c_str(), &state, &device);
            if (ok(os) && device) device_ = std::make_unique<NdkDeviceDriver>(device);
        }
        if (ok(os) && device_) {
            keptOrOpenCameraId_ = route.cameraId;
            if (java) diag("CAMERA_API lens=" + route.lensId + " cameraApi=java available=1");
            if (attempt > 1) {
                diag("CAMERA_NDK_OPEN_RECOVERED cameraId=" + route.cameraId + " attempts=" + std::to_string(attempt));
            }
            return true;
        }
        // A failed open has no live device that can retain the context.
        delete deviceContext_;
        deviceContext_ = nullptr;
        diag("CAMERA_NDK_OPEN_FAILURE cameraId=" + route.cameraId + " status=" + statusText(os) +
             " attempt=" + std::to_string(attempt));

        // The HAL can keep reporting the previous camera as in use for a moment after its close returns.
        // ACameraManager can also briefly drop the id after a close ("Camera ID 0 does not exist!",
        // reported as ACAMERA_ERROR_UNKNOWN) until the service re-announces it; Samsung hits this
        // on most lens switches, and without a retry the watchdog restarts the camera 8 s later.
        // Android 17 on a Galaxy S23 Ultra (SM-S918B) reports that same transient drop as
        // ACAMERA_ERROR_INVALID_PARAMETER instead, on an id enumerated moments earlier and openable again
        // a few seconds later: without it here the open is given up at once and the watchdog restarts the
        // camera, which is the ~8 s every lens switch cost. The same switch can also report
        // ACAMERA_ERROR_CAMERA_DISCONNECTED mid-sequence on a camera this app itself just closed and
        // reopens moments later. Retrying costs at most kOpenBudget, still under that watchdog.
        const bool busy = os == ACAMERA_ERROR_MAX_CAMERA_IN_USE || os == ACAMERA_ERROR_CAMERA_IN_USE ||
                          os == ACAMERA_ERROR_UNKNOWN || os == ACAMERA_ERROR_INVALID_PARAMETER ||
                          os == ACAMERA_ERROR_CAMERA_DISCONNECTED;
        if (!busy || std::chrono::steady_clock::now() + backoff >= deadline) {
            releaseHeldGate();
            return false;
        }
        controllerLock.unlock();
        std::this_thread::sleep_for(backoff);
        controllerLock.lock();
        backoff = std::min(backoff * 2, kOpenRetryMax);
    }
}
bool CameraDeviceSession::addCompanionStream(const std::string& physicalCameraId,
                                             uint32_t rawWidth, uint32_t rawHeight,
                                             const CompanionRecipe& companion, int64_t streamUseCase,
                                             std::vector<SessionOutput>& outputs, const Diagnostic& diag) {
    const auto& profileSize = companion.size;
    const bool privateFormat = companion.privateFormat;
    CompanionSizeChoice size;
    if (profileSize) {
        size = {int32_t(profileSize->first), int32_t(profileSize->second)};
        size.sameShape = sameAspect(size.width, size.height, int32_t(rawWidth), int32_t(rawHeight));
    } else {
        // A physical output must use a size the physical camera advertises; the
        // logical camera's list can differ and the HAL rejects the configure.
        ACameraMetadata* sizeChars = characteristics_;
        if (!physicalCameraId.empty() &&
            !ok(ACameraManager_getCameraCharacteristics(manager_, physicalCameraId.c_str(), &sizeChars)))
            sizeChars = nullptr;
        if (sizeChars)
            size = pickCompanionSize(yuvOutputSizes(sizeChars), int32_t(rawWidth), int32_t(rawHeight), companion.fallback);
        if (sizeChars && sizeChars != characteristics_) ACameraMetadata_free(sizeChars);
    }
    const int32_t width = size.width, height = size.height;
    const auto fail = [&](const std::string& stage, int status) {
        diag("CAMERA_COMPANION_STREAM size=" + std::to_string(width) + "x" + std::to_string(height) +
             " stage=" + stage + " status=" + std::to_string(status) + " fallback=raw_only");
        return false;
    };
    if (width <= 0 || height <= 0) return fail("size", 0);
    const int32_t maxImages = int32_t(companion.maxImages);
    // The defaults reproduce the old readers: PRIVATE samples on the GPU, YUV keeps the reader's own usage.
    const media_status_t ms =
        companion.usage ? AImageReader_newWithUsage(width, height, privateFormat ? AIMAGE_FORMAT_PRIVATE : AIMAGE_FORMAT_YUV_420_888,
                                                    *companion.usage, maxImages, &companionReader_)
        : privateFormat ? AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_PRIVATE,
                                                    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, maxImages, &companionReader_)
                        : AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, maxImages, &companionReader_);
    if (ms != AMEDIA_OK || !companionReader_) return fail("reader", ms);
    // Frames exist only to keep the HAL streaming; drop each one on arrival.
    AImageReader_ImageListener listener{};
    listener.onImageAvailable = [](void*, AImageReader* reader) {
        AImage* image = nullptr;
        while (AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK && image) {
            AImage_delete(image);
            image = nullptr;
        }
    };
    if (const auto ls = AImageReader_setImageListener(companionReader_, &listener); ls != AMEDIA_OK)
        return fail("listener", ls);
    ANativeWindow* window = nullptr;
    if (const auto ws = AImageReader_getWindow(companionReader_, &window); ws != AMEDIA_OK || !window)
        return fail("window", ws);
    outputs.push_back({window, physicalCameraId, streamUseCase});
    companionWindow_ = window;
    companionFromProfile_ = profileSize.has_value();
    companionDetachable_ = companion.detach;
    std::string tuning = ":images=" + std::to_string(maxImages) + ":detach=" + (companion.detach ? "1" : "0");
    if (companion.usage) {
        char usageText[24];
        std::snprintf(usageText, sizeof(usageText), "0x%llx", static_cast<unsigned long long>(*companion.usage));
        tuning += std::string(":usage=") + usageText;
    }
    if (companion.physical) tuning += *companion.physical ? ":physical=1" : ":physical=0";
    if (companion.fallback != CompanionFallback::Base)
        tuning += companion.fallback == CompanionFallback::Nearest ? ":fallback=nearest" : ":fallback=none";
    companionFacts_ = SessionRecipeFacts::Companion{privateFormat ? "PRIVATE" : "YUV_420_888", width, height, true,
                                                    profileSize ? "profile" : "automatic",
                                                    size.sameShape ? "raw" : "fallback", tuning};
    diag("CAMERA_COMPANION_STREAM size=" + std::to_string(width) + "x" + std::to_string(height) +
         std::string(privateFormat ? " format=PRIVATE" : " format=YUV_420_888") + " status=0 source=" + std::string(profileSize ? "profile" : "automatic") +
         " shape=" + (size.sameShape ? "raw" : "fallback"));
    return true;
}
bool CameraDeviceSession::addAuxJpegStream(const std::pair<uint32_t, uint32_t>& size, std::optional<uint64_t> usage,
                                           int64_t streamUseCase, std::vector<SessionOutput>& outputs,
                                           const Diagnostic& diag) {
    const auto fail = [&](const std::string& stage, int status) {
        diag("CAMERA_AUX_JPEG_STREAM size=" + std::to_string(size.first) + "x" + std::to_string(size.second) +
             " stage=" + stage + " status=" + std::to_string(status));
        return false;
    };
    const media_status_t ms =
        usage ? AImageReader_newWithUsage(int32_t(size.first), int32_t(size.second), AIMAGE_FORMAT_JPEG, *usage, 2,
                                          &auxJpegReader_)
              : AImageReader_new(int32_t(size.first), int32_t(size.second), AIMAGE_FORMAT_JPEG, 2, &auxJpegReader_);
    if (ms != AMEDIA_OK || !auxJpegReader_) return fail("reader", ms);
    // No request targets it; drop anything the HAL still writes.
    AImageReader_ImageListener listener{};
    listener.onImageAvailable = [](void*, AImageReader* reader) {
        AImage* image = nullptr;
        while (AImageReader_acquireNextImage(reader, &image) == AMEDIA_OK && image) {
            AImage_delete(image);
            image = nullptr;
        }
    };
    if (const auto ls = AImageReader_setImageListener(auxJpegReader_, &listener); ls != AMEDIA_OK)
        return fail("listener", ls);
    ANativeWindow* window = nullptr;
    if (const auto ws = AImageReader_getWindow(auxJpegReader_, &window); ws != AMEDIA_OK || !window)
        return fail("window", ws);
    outputs.push_back({window, std::string(), streamUseCase});
    auxJpegConfigured_ = true;
    diag("CAMERA_AUX_JPEG_STREAM size=" + std::to_string(size.first) + "x" + std::to_string(size.second) +
         " status=0 targeted=0");
    return true;
}
bool CameraDeviceSession::detachCompanionTarget(const Diagnostic& diag) {
    if (!companionDetachable_ || !companionTargeted_ || !request_ || !companionWindow_) return false;
    const RequestStatus s = request_->removeTarget(companionWindow_);
    diag("CAMERA_COMPANION_TARGET_DETACHED status=" + statusText(s));
    if (!ok(s)) return false;
    companionTargeted_ = false;
    return true;
}
// Rawr 17U fork (Dec 23), RAW-less parking. Only the targets change: the request object keeps the controls and the
// frame-rate range it was last sent with (a range change beside another streaming camera crashed the 17U's provider).
// The companion is added before RAW goes, so the request never has no target; on failure the targets are put back.
bool CameraDeviceSession::setRawTargeted(bool targeted, const Diagnostic& diag) {
    if (!session_ || !request_ || !rawWindow_) return false;
    if (targeted == !rawUntargeted_) return true;
    if (!targeted && !canParkRawless()) return false;
    RequestStatus s = ACAMERA_OK;
    bool companionAdded = false, companionRemoved = false;
    const auto undo = [&] {
        if (targeted) {
            (void)request_->removeTarget(rawWindow_);
            if (companionRemoved) (void)request_->addTarget(companionWindow_);
        } else {
            (void)request_->addTarget(rawWindow_);
            if (companionAdded) (void)request_->removeTarget(companionWindow_);
        }
    };
    const auto fail = [&](const char* stage) {
        diag(std::string("CAMERA_PARK_RAW_TARGET targeted=") + (targeted ? "1" : "0") + " stage=" + stage +
             " status=" + statusText(s) + " generation=" + std::to_string(generation_));
        return false;
    };
    if (targeted) {
        s = request_->addTarget(rawWindow_);
        if (!ok(s)) return fail("add_raw");
        if (parkCompanionAdded_ && companionWindow_) {
            s = request_->removeTarget(companionWindow_);
            if (!ok(s)) {
                (void)request_->removeTarget(rawWindow_);
                return fail("remove_companion");
            }
            companionRemoved = true;
        }
    } else {
        if (!companionTargeted_) {
            s = request_->addTarget(companionWindow_);
            if (!ok(s)) return fail("add_companion");
            companionAdded = true;
        }
        s = request_->removeTarget(rawWindow_);
        if (!ok(s)) {
            if (companionAdded) (void)request_->removeTarget(companionWindow_);
            return fail("remove_raw");
        }
    }
    int sequenceId = 0;
    s = session_->setRepeating(*request_, &sequenceId);
    if (!ok(s)) {
        undo();
        return fail("repeating");
    }
    rawUntargeted_ = !targeted;
    if (companionAdded) {
        companionTargeted_ = true;
        parkCompanionAdded_ = true;
    }
    if (companionRemoved) {
        companionTargeted_ = false;
        parkCompanionAdded_ = false;
    }
    diag(std::string("CAMERA_PARK_RAW_TARGET targeted=") + (targeted ? "1" : "0") + " status=0 companion=" +
         (companionTargeted_ ? "1" : "0") + " generation=" + std::to_string(generation_) +
         " sequenceId=" + std::to_string(sequenceId));
    return true;
}
bool CameraDeviceSession::setMonitorTargeted(bool targeted, const Diagnostic& diag) {
    if (!monitorConfigured_ || !monitorWindow_ || !request_ || monitorTargeted_ == targeted) return false;
    const RequestStatus s = targeted ? request_->addTarget(monitorWindow_) : request_->removeTarget(monitorWindow_);
    diag(std::string("CAMERA_RAW_VIDEO_MONITOR targeted=") + (targeted ? "1" : "0") + " status=" + statusText(s));
    if (!ok(s)) return false;
    // Rawr 17U fork: the monitor's tone (the camera's processed picture, brighter than the RAW viewfinder's look).
    // Gamma 1.8 while recording (tested 1.8-5.0: 5.0 was the closest in low light but far too bright in normal light;
    // 1.8 chosen; a gamma cannot match the viewfinder's curve exactly).
    // debug.rawr.rawvideo.monitorgamma = gamma x10 (10-80) overrides; 0 = the camera's own.
    // Only processed outputs take a tonemap: the RAW frames being recorded are untouched.
    {
        char value[PROP_VALUE_MAX] = {};
        const int gammaX10 = __system_property_get("debug.rawr.rawvideo.monitorgamma", value) > 0 ? std::atoi(value) : 18;
        if (gammaX10 >= 10 && gammaX10 <= 80) {
            const uint8_t mode = targeted ? uint8_t(ACAMERA_TONEMAP_MODE_GAMMA_VALUE) : uint8_t(ACAMERA_TONEMAP_MODE_FAST);
            const RequestStatus m = request_->setU8(ACAMERA_TONEMAP_MODE, 1, &mode);
            RequestStatus g = m;
            if (targeted) {
                const float gamma = float(gammaX10) / 10.f;
                g = request_->setFloat(ACAMERA_TONEMAP_GAMMA, 1, &gamma);
            }
            diag("CAMERA_RAW_VIDEO_MONITOR_TONE gamma=" + std::to_string(targeted ? gammaX10 : 0) +
                 " mode=" + statusText(m) + " value=" + statusText(g));
        }
    }
    monitorTargeted_ = targeted;
    return true;
}
SessionRecipeFacts CameraDeviceSession::recipeFacts(const std::optional<LensRoute>& selected,
                                                    const SessionRecipe& recipe,
                                                    RequestTemplate repeatingTemplate) const {
    SessionRecipeFacts f;
    f.stillStrategy = stillStrategyName(recipe.still);
    f.gateHold = gateHoldName(recipe.gateHold);
    f.sessionParams = sessionParamsName(recipe.sessionParams);
    f.requestDefaults = requestDefaultsName(recipe.requestDefaults);
    f.cameraApi = backendName();
    f.opMode = recipe.opMode;
    f.rawUseCase = recipe.rawStreamUseCase;
    f.photoUseCase = recipe.photoStreamUseCase;
    f.companionUseCase = recipe.companionStreamUseCase;
    f.auxJpegUseCase = recipe.auxJpegStreamUseCase;
    f.requestTemplate = repeatingTemplate == RequestTemplate::StillCapture ? "still"
                        : repeatingTemplate == RequestTemplate::Record    ? "record"
                                                                          : "preview";
    f.fpsRange = "none";
    if (RequestEntry e{};
        sessionParameters_ && sessionParameters_->get(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, &e) == ACAMERA_OK &&
        e.count >= 2 && e.data.i32)
        f.fpsRange = std::to_string(e.data.i32[0]) + ".." + std::to_string(e.data.i32[1]);
    if (companionFacts_) {
        f.companion = *companionFacts_;
        f.companion->targeted = companionWindow_ && companionTargeted_;
    }
    if (!selected) return f;
    f.lensId = selected->lensId;
    f.cameraId = selected->cameraId;
    f.physicalCameraId = selected->physicalCameraId;
    f.rawFormat = geometry::rawPixelFormatName(selected->stream.format);
    f.rawWidth = selected->stream.width;
    f.rawHeight = selected->stream.height;
    for (const auto& key : selected->vendorKeys) {
        if (!key.enabled) continue;
        switch (key.scope) {
            case CameraKeySetting::Scope::Session: ++f.sessionKeys; break;
            case CameraKeySetting::Scope::Request: ++f.requestKeys; break;
            case CameraKeySetting::Scope::Still: ++f.stillKeys; break;
            case CameraKeySetting::Scope::Decision: ++f.decisionKeys; break;
            case CameraKeySetting::Scope::SessionAndRequest: ++f.sessionKeys; ++f.requestKeys; break;
        }
    }
    if (auxJpegConfigured_ && selected->auxJpegSize) f.auxJpeg = selected->auxJpegSize;
    if (captureConfigured_ && selected->photoStream)
        f.photoStream = std::make_pair(selected->photoStream->width, selected->photoStream->height);
    f.rawBufferUsage = selected->rawBufferUsage;
    f.photoBufferUsage = selected->photoBufferUsage;
    f.startupDelayMs = selected->startupDelayMs;
    f.frameRate = selected->frameRate;
    f.vendorGate = selected->vendorGate;
    f.stopViewfinderForPhotos = selected->stopViewfinderForPhotos;
    return f;
}
bool CameraDeviceSession::createSession(ANativeWindow* window, const std::optional<LensRoute>& selected,
                                        const SessionRecipe& recipe, const CameraControlState& control,
                                        const CameraMeteringRequest& metering, CameraCallbacks& callbacks,
                                        CameraRequestPipeline& pipeline, const Diagnostic& diag,
                                        const std::function<bool(int32_t)>& waitForStartup) {
    rawWindow_ = window;
    companionFacts_.reset();
    companionDetachable_ = false;
    rawUntargeted_ = parkCompanionAdded_ = false;  // a new request_ below targets RAW
    stillGate_ = recipe.gate;

    if (!device_ || !rawWindow_) {
        return false;
    }

    auto fail = [&](const std::string& stage, const std::string& detail) -> bool {
        diag("CAMERA_NDK_SESSION_FAILURE stage=" + stage + " " + detail);

        return false;
    };

    RequestStatus s = ACAMERA_OK;
    const std::string physicalCameraId = selected ? selected->physicalCameraId : std::string();
    std::vector<SessionOutput> outputs;
    const uint32_t rawWidth = selected ? selected->stream.width : 0, rawHeight = selected ? selected->stream.height : 0;
    // LOFIC (Anton Tretiakov's X17U LOFIC RAW v1.0 spec): a drained dummy RAW comes first and the two LOFIC RAW
    // outputs last, the Long in the last one (measured on the LOFIC screen: always the last RAW output). The
    // viewfinder reads the Long, so rawWindow_ goes last.
    const bool lofic = recipe.lofic && selected;
    if (lofic) {
        if (!physicalCameraId.empty()) return fail("lofic", "reason=physical_camera_unsupported");
        ANativeWindow* dummy = addDrainedReader(rawWidth, rawHeight, AIMAGE_FORMAT_RAW16,
                                                AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, loficDummyReader_, "dummy_raw", diag);
        if (!dummy) return fail("lofic", "reason=dummy_raw");
        outputs.push_back({dummy, std::string(), 0});
    } else {
        outputs.push_back({rawWindow_, physicalCameraId, recipe.rawStreamUseCase});
    }
    profileCompanionTargeted_ = !selected || selected->companionTargeted;
    stopViewfinderForPhotos_ = selected && selected->stopViewfinderForPhotos;
    separatePhotoSession_ = selected && selected->separatePhotoSession && captureWindow_;
    viewfinderDown_ = photoSessionOpen_ = false;
    viewfinderRoute_ = selected;
    viewfinderRecipe_ = recipe;
    viewfinderCallbacks_ = &callbacks;
    viewfinderPipeline_ = &pipeline;
    captureStillTemplate_ = recipe.captureStillTemplate;
    photoIncludePreview_ = recipe.photoIncludePreview;
    const bool companionStream = recipe.companion.has_value();
    const auto companionSize = recipe.companion ? recipe.companion->size : std::nullopt;
    // The companion follows the route's physical camera unless the recipe says otherwise.
    const std::string companionPhysicalId =
        companionStream && !recipe.companion->physical.value_or(true) ? std::string() : physicalCameraId;
    if (companionStream && !addCompanionStream(companionPhysicalId, rawWidth, rawHeight, *recipe.companion,
                                               recipe.companionStreamUseCase, outputs, diag)) {
        // The profile's companion is part of its mode: never run without it.
        if (companionSize) return fail("companion", "reason=profile_companion_unavailable");
        // RAW-only still works on most devices; never block the start on it.
        companionWindow_ = nullptr;
        if (companionReader_) AImageReader_delete(companionReader_);
        companionReader_ = nullptr;
        companionFacts_.reset();
    }

    // Rawr 17U fork: RAW video's monitor surface (sized by the app to an output size the camera lists).
    monitorConfigured_ = monitorTargeted_ = false;
    if (monitorWindow_ && !lofic && selected) {
        outputs.push_back({monitorWindow_, physicalCameraId, 0});
        monitorConfigured_ = true;
        diag("CAMERA_RAW_VIDEO_MONITOR configured size=" + std::to_string(ANativeWindow_getWidth(monitorWindow_)) + "x" +
             std::to_string(ANativeWindow_getHeight(monitorWindow_)));
    }

    if (lofic) {
        // The spec's video output: PRIVATE with video-encode usage, 4:3 2880x2160 or 16:10 3840x2160.
        const bool wide = rawHeight && double(rawWidth) / rawHeight > 1.45;
        loficVideoWindow_ = addDrainedReader(wide ? 3840u : 2880u, 2160u, AIMAGE_FORMAT_PRIVATE,
                                             AHARDWAREBUFFER_USAGE_VIDEO_ENCODE, loficVideoReader_, "video", diag);
        if (!loficVideoWindow_) return fail("lofic", "reason=video");
        outputs.push_back({loficVideoWindow_, std::string(), 0});
    }

    if (recipe.auxJpeg) {
        if (!physicalCameraId.empty()) return fail("aux_jpeg", "reason=physical_camera_unsupported");
        if (!addAuxJpegStream(*recipe.auxJpeg, recipe.auxJpegBufferUsage, recipe.auxJpegStreamUseCase, outputs, diag))
            return fail("aux_jpeg", "reason=output");
    }

    if (captureWindow_) {
        // Physical outputs would need the physical camera's sizes; capture routes name a camera directly.
        if (!physicalCameraId.empty()) return fail("capture_output", "reason=physical_camera_unsupported");
        // A separate photo session configures the photo stream at the shutter instead.
        if (!separatePhotoSession_) outputs.push_back({captureWindow_, std::string(), recipe.photoStreamUseCase});
        stillHoldsViewfinderWb_ = false;
        if (selected) {
            stillKeys_ = keysForLens(*selected);
            stillKeysCameraId_ = selected->cameraId;
            stillHoldsViewfinderWb_ =
                selected->photoSensorLayoutBlock == 2u && (!selected->photoReduced || selected->photoHalf) &&
                std::any_of(stillKeys_.begin(), stillKeys_.end(), [](const CameraKeySetting& k) {
                    return k.enabled && k.scope == CameraKeySetting::Scope::Still;
                });
        }
    }

    if (lofic) {
        loficShortWindow_ = addDrainedReader(rawWidth, rawHeight, AIMAGE_FORMAT_RAW16,
                                             AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, loficShortReader_, "short_raw", diag);
        if (!loficShortWindow_) return fail("lofic", "reason=short_raw");
        outputs.push_back({loficShortWindow_, std::string(), 0});
        outputs.push_back({rawWindow_, std::string(), recipe.rawStreamUseCase});
        diag("CAMERA_LOFIC_LAYOUT outputs=" + std::to_string(outputs.size()) + " long=last template=record");
        imaging::LoficGrab::instance().setActive(true);
    }

    // Camera 0 route: the other lenses' RAW, one physical output each (no request targets them until a switch).
    for (const auto& g : groupLenses_) {
        if (!g.window || g.route.physicalCameraId.empty() || lofic || companionWindow_ || captureWindow_ ||
            monitorConfigured_ || recipe.auxJpeg)
            return fail("logical_group", "reason=unsupported_layout lens=" + g.route.lensId);
        outputs.push_back({g.window, g.route.physicalCameraId, recipe.rawStreamUseCase});
    }
    auto* callbackContext = callbacks.sessionContext(generation_);
    sessionGeneration_ = groupLenses_.empty() ? 0 : generation_;
    callbackContext->physicalCameraId = physicalCameraId;
    if (!groupLenses_.empty()) {
        callbackContext->lensGenerations.emplace_back(physicalCameraId, generation_);
        for (const auto& g : groupLenses_)
            callbackContext->lensGenerations.emplace_back(g.route.physicalCameraId, g.generation);
        callbackContext->lensGeneration.store(generation_, std::memory_order_release);
    }
    callbackContext->outputWindows.clear();
    callbackContext->outputLabels.clear();
    for (const auto& o : outputs) {
        callbackContext->outputWindows.push_back(o.window);
        const bool groupRaw = std::any_of(groupLenses_.begin(), groupLenses_.end(),
                                          [&](const GroupLens& g) { return g.window == o.window; });
        callbackContext->outputLabels.push_back(o.window == rawWindow_ || groupRaw ? "raw"
                                                : o.window == companionWindow_ ? "companion"
                                                : o.window == monitorWindow_ && monitorConfigured_ ? "raw_video_monitor"
                                                : o.window == captureWindow_   ? "capture"
                                                : o.window == loficVideoWindow_ ? "lofic_video"
                                                : o.window == loficShortWindow_ ? "lofic_short"
                                                : lofic && o.window == outputs.front().window ? "lofic_dummy"
                                                                               : "aux_jpeg");
    }
    callbackContext->ignoreLostCompanion = selected && effectiveWorkarounds(*selected).ignoreLostCompanion;
    sessionContext_ = callbackContext;
    staticLevels_.reset();
    captureStaticLevels_.reset();
    sessionKeysApplied_ = false;

    // Camera2 explicitly recommends supplying a non-template AE target FPS
    // range as a session parameter. Doing this only on the repeating request
    // is too late on some HALs: the session may remain configured around the
    // TEMPLATE_PREVIEW 30/30 assumption and clamp shutter priority near 1/30.
    // Build one session-parameter request, then add the lens profile's
    // session keys (e.g. a vendor sensor/readout mode).
    const RequestTemplate repeatingTemplate = lofic                          ? RequestTemplate::Record
                                              : recipe.repeatingStillTemplate ? RequestTemplate::StillCapture
                                                                              : RequestTemplate::Preview;
    const bool minimalDefaults = recipe.requestDefaults == RequestDefaults::Minimal;
    const auto joined = [](const std::vector<std::string>& items) {
        std::string out;
        for (const auto& item : items) out += (out.empty() ? "" : ",") + item;
        return out;
    };
    if (recipe.sessionParams != SessionParamsPolicy::None) {
        sessionParameters_ = device_->createRequest(repeatingTemplate, &s);
        if (!ok(s) || !sessionParameters_) {
            return fail("session_request", "status=" + statusText(s));
        }
        s = pipeline.applySessionCadence(sessionParameters_.get(), control);
        if (!ok(s)) {
            return fail("priority_session_fps", "status=" + statusText(s));
        }
        if (recipe.sessionParams == SessionParamsPolicy::Full) {
            // The whole repeating request, built the way the repeating request will be: defaults, the lens's
            // request-scope keys and the control state. The HAL only reads the keys it lists as session keys.
            applyPreviewRequestDefaults(sessionParameters_.get(), *cameraContext_, minimalDefaults);
            if (selected) {
                const auto requestKeys = applyCameraKeySettings(sessionParameters_.get(), characteristics_, keysForLens(*selected),
                                                                selected->cameraId.c_str(),
                                                                CameraKeySetting::Scope::Request, "lens_in_session", diag);
                if (!requestKeys.failures.empty())
                    return fail("lens_request_keys_in_session",
                                "lensId=" + selected->lensId + " failed=" + joined(requestKeys.failures));
            }
            (void)applyCameraControlState(sessionParameters_.get(), control, metering);
        }
    } else if (selected) {
        // Session-scope keys travel in the session parameters; without them the key would be dropped silently.
        for (const auto& key : selected->vendorKeys) {
            if (key.enabled && keyAppliesIn(key.scope, CameraKeySetting::Scope::Session))
                return fail("session_params", "reason=none_conflicts_with_session_key tag=" + key.tag);
        }
    }
    if (selected) {
        // The user configured these keys; a lens that can't get them (e.g. a
        // crop-readout mode) would produce wrong frames, so fail loudly.
        if (sessionParameters_) {
            const auto lensKeys = applyCameraKeySettings(sessionParameters_.get(), characteristics_, selected->vendorKeys,
                                                         selected->cameraId.c_str(), CameraKeySetting::Scope::Session,
                                                         "lens", diag);
            if (!lensKeys.failures.empty())
                return fail("lens_session_keys", "lensId=" + selected->lensId + " failed=" + joined(lensKeys.failures));
            sessionKeysApplied_ = lensKeys.applied > 0;
        }
        staticLevels_ = staticLevelsForStream(*selected, false);
        captureStaticLevels_ = staticLevelsForStream(*selected, true);
    }

    // cameraserver reads the vendor gate (vivo key 40) only while it
    // configures the streams, which this call does synchronously: hold it for
    // the call alone, so a killed process can't leave it set behind a running
    // session. A later session on the same device takes it again.
    if (selected && !selected->vendorGate.empty() && heldGate_.empty()) {
        std::string gateError;
        if (!acquireVendorCameraGate(selected->vendorGate, &gateError))
            return fail("vendor_gate", "gate=" + selected->vendorGate + " reason=" + gateError);
        heldGate_ = selected->vendorGate;
    }
    session_ = device_->createSession(outputs, sessionParameters_.get(), int32_t(recipe.opMode), callbackContext, &s);
    captureConfigured_ = session_ && captureWindow_;
    if (!heldGate_.empty())
        diag("CAMERA_NDK_VENDOR_GATE_STATE gate=" + heldGate_ + " stage=configured session=" + (session_ ? "yes" : "no") +
             " " + describeVendorCameraGate(heldGate_));
    // The recipe says how long the gate is held; capture-stream routes keep it until the device closes
    // (see defaultGateHold).
    if (!heldGate_.empty() && recipe.gateHold == GateHold::UntilConfigured) {
        diag("CAMERA_NDK_VENDOR_GATE_RELEASED gate=" + heldGate_ + " after=configure");
        releaseHeldGate();
    }
    if (!ok(s) || !session_) {
        return fail(sessionKeysApplied_      ? "create_with_session_keys"
                    : sessionParameters_     ? "create_standard_with_session_parameters"
                                             : "create_without_session_parameters",
                    "status=" + statusText(s));
    }

    const std::string lensDescription = "cameraId=" + (selected ? selected->cameraId : std::string("unknown")) +
                                        " lensId=" + (selected ? selected->lensId : std::string("unknown"));
    for (const auto& [streamName, levels] : {std::pair{"viewfinder", staticLevels_},
                                            std::pair{"capture", captureStaticLevels_}}) {
        if (!levels) continue;
        const auto& l = *levels;
        diag("CAMERA_PROFILE_STATIC_LEVELS stream=" + std::string(streamName) + " " + lensDescription +
             " black=" + std::to_string(l.blackRggb[0]) + "," + std::to_string(l.blackRggb[1]) + "," +
             std::to_string(l.blackRggb[2]) + "," + std::to_string(l.blackRggb[3]) +
             " white=" + std::to_string(l.white));
    }

    if (recipe.startupDelayMs > 0) {
        diag("CAMERA_STARTUP_DELAY ms=" + std::to_string(recipe.startupDelayMs));
        if (!waitForStartup(recipe.startupDelayMs)) return false;
    }

    request_ = device_->createRequest(repeatingTemplate, &s);
    if (!ok(s) || !request_) {
        return fail("request", "status=" + statusText(s));
    }

    s = request_->addTarget(rawWindow_);
    if (!ok(s)) {
        return fail("add_target", "status=" + statusText(s));
    }
    if (companionWindow_ && profileCompanionTargeted_) {
        s = request_->addTarget(companionWindow_);
        if (!ok(s)) return fail("add_companion_target", "status=" + statusText(s));
        companionTargeted_ = true;
    }
    // The spec targets the video and both LOFIC RAW outputs on every repeating request.
    for (ANativeWindow* window : {loficVideoWindow_, loficShortWindow_}) {
        if (!window) continue;
        s = request_->addTarget(window);
        if (!ok(s)) return fail("add_lofic_target", "status=" + statusText(s));
    }

    applyPreviewRequestDefaults(request_.get(), *cameraContext_, minimalDefaults);
    // Stills, multiframe bursts and video all come from this repeating RAW
    // request, so request-scope keys only need to be set here.
    if (selected) {
        const auto keys = keysForLens(*selected);
        const auto lensKeys = applyCameraKeySettings(request_.get(), characteristics_, keys, selected->cameraId.c_str(),
                                                     CameraKeySetting::Scope::Request, "lens", diag);
        if (!lensKeys.failures.empty())
            return fail("lens_request_keys", "lensId=" + selected->lensId + " failed=" + joined(lensKeys.failures));
        logCarriedKeys(sessionParameters_.get(), request_.get(), characteristics_, keys, selected->cameraId.c_str(), diag);
        resultKeys_ = keys;
        resultKeysLensId_ = selected->lensId;
        resultKeysCameraId_ = selected->cameraId;
        resultKeysPending_ = !resultKeys_.empty();
    }
    if (!pipeline.submit(session_.get(), request_.get(), control, metering))
        return fail("initial_repeating", "status=control_or_submit_rejected");
    diag(describeSessionRecipe(recipeFacts(selected, recipe, repeatingTemplate)));
    // Lenses that carry keys or recipe fields: what the HAL was actually sent, for comparing devices and builds.
    if (selected && carriesRecipe(*selected)) {
        dumpCaptureRequest(sessionParameters_.get(), "session_start", diag);
        dumpCaptureRequest(request_.get(), "repeating_start", diag);
    }
    diag("CAMERA_NDK_SESSION_RUNNING companion=" + std::string(companionWindow_ ? "1" : "0") +
         " rawVideoMonitor=" + (monitorConfigured_ ? "1" : "0") +
         " photoStream=" + (captureConfigured_ ? (separatePhotoSession_ ? "separate" : "1") : "0") + " auxJpeg=" + (auxJpegConfigured_ ? "1" : "0") +
         " template=" + (repeatingTemplate == RequestTemplate::StillCapture ? "still"
                         : repeatingTemplate == RequestTemplate::Record    ? "record"
                                                                           : "preview"));
    const auto& raw = cameraContext_->geometry;
    diagnostics::RuntimeTraceRecorder::instance().record(
        diagnostics::RuntimeTraceStage::CameraSessionCreated, 0, generation_, -1, 0, 0, companionWindow_ ? 1u : 0u,
        (static_cast<int64_t>(raw.rawBufferWidth) << 32) | static_cast<int64_t>(raw.rawBufferHeight),
        std::atoi(control.capabilities.cameraId.c_str()));
    return true;
}
bool CameraDeviceSession::retire(std::unique_lock<std::mutex>& lock, std::optional<std::chrono::milliseconds> timeout,
                                 const char* diagnosticPrefix, const Diagnostic& diag, bool closeUnlocked) {
    if (!session_ && closingSession_) {
        // Another caller is closing it unlocked: wait for that close.
        const auto generation = closeGeneration_;
        const auto done = [this, generation] { return !closingSession_ || !closePending_ || closeGeneration_ != generation; };
        return timeout ? closed_.wait_for(lock, *timeout, done) : (closed_.wait(lock, done), true);
    }
    if (!session_) return true;

    CameraSessionDriver* const retiringSession = session_.get();
    const uint64_t retiringGeneration = sessionGeneration();
    closePending_ = true;
    closeGeneration_ = retiringGeneration;

    const RequestStatus stopStatus = retiringSession->stopRepeating();
    diag(std::string(diagnosticPrefix) + "_RETIRE generation=" + std::to_string(retiringGeneration) +
         " stopRepeatingStatus=" + statusText(stopStatus));

    if (closeUnlocked) {
        closingSession_ = std::move(session_);
        sessionContext_ = nullptr;
        lock.unlock();
        closingSession_->close();
        lock.lock();
    } else {
        retiringSession->close();
    }

    const auto closedPredicate = [this, retiringGeneration] {
        return !closePending_ || closeGeneration_ != retiringGeneration;
    };

    bool closed = true;
    if (timeout) {
        closed = closed_.wait_for(lock, *timeout, closedPredicate);
    } else {
        closed_.wait(lock, closedPredicate);
    }
    if (!closed) {
        diag(std::string(diagnosticPrefix) + "_CLOSE_TIMEOUT generation=" + std::to_string(retiringGeneration));
        // Back where forceRetire and teardown look for it.
        if (closingSession_ && !session_) session_ = std::move(closingSession_);
        return false;
    }

    // onClosed owns/deletes its callback context and signals only after its
    // final access to the event sink. Once the predicate is satisfied there can be no
    // late session-state callback dereference through this context.
    if (closingSession_) closedSession_ = std::move(closingSession_);
    if (session_) closedSession_ = std::move(session_);
    sessionContext_ = nullptr;
    diag(std::string(diagnosticPrefix) + "_CLOSED generation=" + std::to_string(retiringGeneration));
    return true;
}
void CameraDeviceSession::forceRetire(const char* diagnosticPrefix, const Diagnostic& diag) {
    if (!session_ && !closePending_) return;
    diag(std::string(diagnosticPrefix) + "_CLOSE_FORCED generation=" + std::to_string(generation_));
    // A session that never reported closed may still call back and write to its outputs: leak it.
    (void)session_.release();
    sessionContext_ = nullptr;
    closePending_ = false;
    closed_.notify_all();
    forcedRetire_ = true;
}
CameraReaderRetirement CameraDeviceSession::release(const Diagnostic& diag) {
    // A live session must be retired before request/output/device state and
    // callback provenance are released.
    if (session_) {
        diag("CAMERA_NDK_TEARDOWN_DEFERRED reason=session_not_retired");
        return {};
    }
    diag("CAMERA_NDK_TEARDOWN_BEGIN hasDevice=" + std::string(device_ ? "true" : "false") +
         " generation=" + std::to_string(generation_));

    generation_ = nextSessionGeneration();
    const bool minimal = forcedRetire_;
    forcedRetire_ = false;
    if (minimal) {
        diag("CAMERA_NDK_TEARDOWN_MINIMAL reason=forced_retire generation=" + std::to_string(generation_));
        rawWindow_ = nullptr;
    }
    releaseRequestOutputs(minimal);
    staticLevels_.reset();
    captureStaticLevels_.reset();
    sessionKeysApplied_ = false;
    const std::string keepFor = std::exchange(keepForCameraId_, std::string());
    if (device_ && !minimal && !deviceKept_ && !keepFor.empty() && keepFor == keptOrOpenCameraId_ &&
        std::string(device_->backendName()) == "native") {
        // Keep the device for the next lens of the same logical camera. Its callback
        // context moves to the new generation so device errors still reach the controller.
        deviceKept_ = true;
        keptCameraId_ = keepFor;
        if (deviceContext_) deviceContext_->generation.store(generation_, std::memory_order_release);
        diag("CAMERA_NDK_DEVICE_KEPT cameraId=" + keptCameraId_ + " generation=" + std::to_string(generation_));
    } else if (device_) {
        deviceKept_ = false;
        // ACameraDevice_close() can hang forever on a HAL-wedged device
        // (observed after ERROR_CAMERA_DEVICE with no onClosed: the
        // worker wedged here and every later start queued behind it
        // forever -> black viewfinder with live UI). Close on a detached
        // thread and continue teardown immediately; the orphaned close is
        // bounded to one thread per wedge and the next start reopens the
        // device (retrying via the generation watchdog if the HAL still
        // reports the camera as in use).
        CameraDeviceCallbackContext* const closingContext = deviceContext_;
        deviceContext_ = nullptr;
        diag("CAMERA_NDK_DEVICE_CLOSE_DETACHED generation=" + std::to_string(generation_));
        // The vendor gate goes back only after ACameraDevice_close has returned.
        std::string gate = std::exchange(heldGate_, std::string());
        closeDeviceDetached([closingContext, gate] {
            delete closingContext;
            if (!gate.empty()) releaseVendorCameraGate(gate);
        });
    } else {
        if (deviceContext_) {
            delete deviceContext_;
            deviceContext_ = nullptr;
        }
        releaseHeldGate();
    }
    releaseCharacteristics();
    cameraContext_.reset();
    auto reader = CameraReaderRetirement{readerGeneration_, !minimal, {}};
    // A forced close may still write to them: the next start's stale-slot sweep frees those (as the main reader's).
    if (!minimal)
        for (const auto& g : groupLenses_) reader.others.push_back(g.generation);
    groupLenses_.clear();
    activeLensControl_.reset();
    sessionGeneration_ = 0;
    rawWindow_ = nullptr;
    diag("CAMERA_NDK_STOP generation=" + std::to_string(generation_));
    return reader;
}
void CameraDeviceSession::rollbackUnacceptedContext() noexcept {
    if (!session_ && sessionContext_) {
        delete sessionContext_;
        sessionContext_ = nullptr;
    }
}
void CameraDeviceSession::sessionClosed(uint64_t callbackGeneration, const void* closedSession) {
    if (session_ && session_->identity() == closedSession && callbackGeneration == sessionGeneration()) {
        closedSession_ = std::move(session_);
        sessionContext_ = nullptr;
    }
    if (closePending_ && closeGeneration_ == callbackGeneration) {
        closePending_ = false;
        closed_.notify_all();
    }
}

}  // namespace rawrcam::camera

namespace rawrcam::camera {
bool CameraDeviceSession::hasFullSizeDecision() const noexcept {
    if (!captureConfigured_ || !companionWindow_ || !profileCompanionTargeted_) return false;
    return std::any_of(stillKeys_.begin(), stillKeys_.end(), [](const CameraKeySetting& k) {
        return k.enabled && k.scope == CameraKeySetting::Scope::Decision;
    });
}
bool CameraDeviceSession::repeatFullSizeDecision(CameraRequestPipeline& pipeline, const CameraControlState& control,
                                                 uint64_t tagId, const Diagnostic& diag) {
    if (!session_ || !request_ || !sessionContext_ || !hasFullSizeDecision()) return false;
    // The viewfinder's own shutter keeps the stream cadence; only the gain decides.
    const int64_t exposureNs = control.appliedExposureTimeNs.value_or(33'333'333);
    const int32_t sensitivity = std::max(1, control.capabilities.sensitivityMin);
    return pipeline.repeatBracket(session_.get(), request_.get(), control, {exposureNs, sensitivity}, tagId,
                                  [&](CameraRequest* request) {
        if (request->removeTarget(rawWindow_) != ACAMERA_OK) return false;
        if (!companionTargeted_ && request->addTarget(companionWindow_) != ACAMERA_OK) return false;
        // Long stills also need the widest advertised fps range on these frames
        // (none, or a narrower one, fails the same way).
        const auto& caps = control.capabilities;
        if (caps.priorityAeTargetFpsMin > 0 && caps.priorityAeTargetFpsMax >= caps.priorityAeTargetFpsMin) {
            const int32_t fps[2] = {caps.priorityAeTargetFpsMin, caps.priorityAeTargetFpsMax};
            if (request->setI32(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps) != ACAMERA_OK)
                return false;
        }
        const auto keys = applyCameraKeySettings(request, characteristics_, stillKeys_, stillKeysCameraId_.c_str(),
                                                 CameraKeySetting::Scope::Decision, "lens", diag);
        return keys.applied > 0 && keys.failures.empty();
    });
}
bool CameraDeviceSession::stopRepeating(const Diagnostic& diag) {
    if (!session_) return false;
    const RequestStatus s = session_->stopRepeating();
    diag("CAMERA_REPEATING_STOPPED status=" + statusText(s));
    return ok(s);
}
bool CameraDeviceSession::captureFullSize(CameraRequestPipeline& pipeline, const CameraControlState& control,
                                          const std::vector<CameraRequestPipeline::BracketExposure>& exposures,
                                          uint64_t tagId, const Diagnostic& diag) {
    if (!session_ || !request_ || !captureConfigured_ || !sessionContext_) return false;
    bool keysLogged = false;
    // Per-still ids some vendors need come from the gate's preset (see VendorGatePreset.h).
    int64_t stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
    // Build from the still template, not the repeating request: a copy of the
    // preview request (rawr's statistics / map / region settings) crashes the
    // provider's request metadata handling on these stills.
    RequestStatus created = ACAMERA_OK;
    const auto owned = device_->createRequest(
        captureStillTemplate_ ? RequestTemplate::StillCapture : RequestTemplate::Preview, &created);
    CameraRequest* const base = owned.get();
    if (!ok(created) || !base) return false;
    if (control.capabilities.frameRate > 0 && !ok(pipeline.applySessionCadence(base, control))) return false;
    if (photoIncludePreview_ && !ok(base->addTarget(rawWindow_))) return false;
    // A profile companion rides on every request of its mode, stills included.
    if (companionFromProfile_ && profileCompanionTargeted_ && companionWindow_ && !ok(base->addTarget(companionWindow_)))
        return false;
    // A gate's per-still keys exist only on that vendor's cameras; elsewhere their lookup would fail the still.
    const GatePreset& gate = gatePreset(stillGate_);
    const bool gateStillKeys =
        !gate.stillKeys.empty() &&
        resolveMetadataTagByNameCompat(characteristics_, stillKeysCameraId_.c_str(), gate.stillKeys.front().tag.c_str(), nullptr)
            .has_value();
    const auto requestKeys = applyCameraKeySettings(base, characteristics_, stillKeys_, stillKeysCameraId_.c_str(),
                                                    CameraKeySetting::Scope::Request, "lens",
                                                    [](const std::string&) {});
    if (!requestKeys.failures.empty()) return false;
    return pipeline.captureBracket(session_.get(), base, control, exposures, tagId,
                                   [&](CameraRequest* request) {
        if (request->addTarget(captureWindow_) != ACAMERA_OK) return false;
        const uint8_t intent = captureStillTemplate_ ? ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE
                                                     : ACAMERA_CONTROL_CAPTURE_INTENT_PREVIEW;
        (void)request->setU8(ACAMERA_CONTROL_CAPTURE_INTENT, 1, &intent);
        // Keep the preview's OIS mode on the fresh still template: its implicit
        // default can move the optical framing when the full-size mode returns.
        RequestEntry ois{};
        if (request_->get(ACAMERA_LENS_OPTICAL_STABILIZATION_MODE, &ois) == ACAMERA_OK &&
            ois.count == 1 && ois.data.u8) {
            const auto status = request->setU8(ACAMERA_LENS_OPTICAL_STABILIZATION_MODE, 1, ois.data.u8);
            // Optional control: retain the previous template behaviour if this
            // camera rejects it, rather than refusing an otherwise valid photo.
            if (!ok(status)) diag("CAMERA_STILL_OIS_COPY_FAILED status=" + statusText(status));
        }
        // Preserve the actual preview AF mode and retained tap region. Changing
        // AUTO/CONTINUOUS to OFF for one still resets AF and can move the lens.
        // Copy only these focus keys onto the fresh template: cloning the whole
        // preview request is unsafe on this vendor's full-size path.
        RequestEntry af{};
        if (request_->get(ACAMERA_CONTROL_AF_MODE, &af) != ACAMERA_OK || af.count != 1 ||
            !af.data.u8)
            return false;
        const uint8_t afMode = af.data.u8[0];
        if (request->setU8(ACAMERA_CONTROL_AF_MODE, 1, &afMode) != ACAMERA_OK) return false;
        RequestEntry region{};
        if (request_->get(ACAMERA_CONTROL_AF_REGIONS, &region) == ACAMERA_OK &&
            region.count == 5 && region.data.i32) {
            if (request->setI32(ACAMERA_CONTROL_AF_REGIONS, 5, region.data.i32) != ACAMERA_OK)
                return false;
        }
        // A white balance the viewfinder fixed (Manual WB, or the 12 MP view's gains carried into 3x 50 MP) goes
        // on the still too: the fresh template runs the camera's AWB, which in the 3x 50 MP session never moves
        // from its start gains (yellow indoors, Nov 27). Auto white balance leaves the template as it was.
        RequestEntry awb{};
        if (request_->get(ACAMERA_CONTROL_AWB_MODE, &awb) == ACAMERA_OK && awb.count == 1 && awb.data.u8 &&
            awb.data.u8[0] == ACAMERA_CONTROL_AWB_MODE_OFF) {
            RequestEntry color{}, gains{}, transform{};
            const bool have = request_->get(ACAMERA_COLOR_CORRECTION_GAINS, &gains) == ACAMERA_OK &&
                              gains.count == 4 && gains.data.f &&
                              request_->get(ACAMERA_COLOR_CORRECTION_TRANSFORM, &transform) == ACAMERA_OK &&
                              transform.count == 9 && transform.data.r;
            bool copied = have;
            if (have) {
                const uint8_t colorMode =
                    request_->get(ACAMERA_COLOR_CORRECTION_MODE, &color) == ACAMERA_OK && color.count == 1 &&
                            color.data.u8
                        ? color.data.u8[0]
                        : uint8_t(ACAMERA_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX);
                copied = ok(request->setU8(ACAMERA_CONTROL_AWB_MODE, 1, awb.data.u8)) &&
                         ok(request->setU8(ACAMERA_COLOR_CORRECTION_MODE, 1, &colorMode)) &&
                         ok(request->setFloat(ACAMERA_COLOR_CORRECTION_GAINS, 4, gains.data.f)) &&
                         ok(request->setRational(ACAMERA_COLOR_CORRECTION_TRANSFORM, 9, transform.data.r));
            }
            if (!keysLogged)
                diag(std::string("CAMERA_STILL_WB_COPY ") + (copied ? "ok" : "failed") +
                     (have ? " gains=" + std::to_string(gains.data.f[0]) + "," + std::to_string(gains.data.f[3])
                           : std::string(" missing")));
        } else if (stillHoldsViewfinderWb_ && control.hasLastHalAwbGains &&
                   control.hasManualWhiteBalanceTransformSeed) {
            // Auto WB on a quad still of its own sensor mode (stillHoldsViewfinderWb_): the viewfinder's AWB result.
            const uint8_t off = ACAMERA_CONTROL_AWB_MODE_OFF;
            const uint8_t colorMode = ACAMERA_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
            RequestRational transform[9];
            for (size_t i = 0; i < 9; ++i) {
                transform[i].numerator =
                    static_cast<int32_t>(std::lround(control.manualWhiteBalanceTransformSeed[i] * 10000.0f));
                transform[i].denominator = 10000;
            }
            const bool copied = ok(request->setU8(ACAMERA_CONTROL_AWB_MODE, 1, &off)) &&
                                ok(request->setU8(ACAMERA_COLOR_CORRECTION_MODE, 1, &colorMode)) &&
                                ok(request->setFloat(ACAMERA_COLOR_CORRECTION_GAINS, 4, control.lastHalAwbGains.data())) &&
                                ok(request->setRational(ACAMERA_COLOR_CORRECTION_TRANSFORM, 9, transform));
            diag(std::string("CAMERA_STILL_WB_HOLD ") + (copied ? "ok" : "failed") + " gains=" +
                 std::to_string(control.lastHalAwbGains[0]) + "," + std::to_string(control.lastHalAwbGains[3]));
        }
        // Only the user's MF mode owns a lens-distance request. An AF result's
        // distance is telemetry, not a reason to switch to manual on shutter.
        if (afMode == ACAMERA_CONTROL_AF_MODE_OFF && control.capabilities.manualFocusSupported) {
            if (!control.stillFocusDistance || !std::isfinite(*control.stillFocusDistance)) return false;
            const float distance = *control.stillFocusDistance;
            if (request->setFloat(ACAMERA_LENS_FOCUS_DISTANCE, 1, &distance) != ACAMERA_OK)
                return false;
        }
        auto keys = stillKeys_;
        const double id = double(stamp++);
        if (gateStillKeys)
            for (auto& k : materializeStillKeys(gate.stillKeys, id)) keys.push_back(std::move(k));
        // Log the still keys once per burst.
        const auto result = applyCameraKeySettings(request, characteristics_, keys, stillKeysCameraId_.c_str(),
                                                   CameraKeySetting::Scope::Still, "lens",
                                                   keysLogged ? Diagnostic([](const std::string&) {}) : diag);
        // Every entry the session, the viewfinder and the first still carry
        // (diagnostics: comparing full-size stills with a known-good request).
        if (!keysLogged) {
            diag("CAMERA_STILL_TARGETS raw=" + std::to_string(photoIncludePreview_) +
                 " capture=1 companion=" +
                 std::to_string(companionFromProfile_ && profileCompanionTargeted_ && companionWindow_));
            dumpCaptureRequest(sessionParameters_.get(), "session", diag);
            dumpCaptureRequest(request_.get(), "repeating", diag);
            dumpCaptureRequest(request, "still", diag);
        }
        keysLogged = true;
        return result.failures.empty();
    });
}

void CameraDeviceSession::releaseViewfinderOutputs() noexcept {
    // The closed viewfinder session's outputs go before the readers behind them.
    closedSession_.reset();
    request_.reset();
    sessionParameters_.reset();
    companionWindow_ = nullptr;
    companionTargeted_ = false;
    companionFromProfile_ = false;
    companionDetachable_ = false;
    monitorConfigured_ = monitorTargeted_ = false;
    if (companionReader_) AImageReader_delete(companionReader_);
    companionReader_ = nullptr;
    auxJpegConfigured_ = false;
    if (auxJpegReader_) AImageReader_delete(auxJpegReader_);
    auxJpegReader_ = nullptr;
    releaseLoficReaders(false);
}
bool CameraDeviceSession::openPhotoSession(std::unique_lock<std::mutex>& lock, const Diagnostic& diag) {
    if (!device_ || !captureWindow_ || !viewfinderCallbacks_) return false;
    const auto started = std::chrono::steady_clock::now();
    const auto elapsedMs = [&] {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    };
    viewfinderDown_ = true;
    const uint64_t generation = generation_;
    if (session_ || closePending_) {
        if (!retire(lock, std::chrono::milliseconds(2500), "CAMERA_VIEWFINDER_FOR_PHOTO", diag, true)) return false;
    }
    // The lock was released while the viewfinder closed: a stop may own the device now.
    if (generation != generation_) return false;
    releaseViewfinderOutputs();
    if (!device_ || !captureWindow_) return false;
    RequestStatus s = ACAMERA_OK;
    const auto params = device_->createRequest(RequestTemplate::StillCapture, &s);
    if (!ok(s) || !params) {
        diag("CAMERA_PHOTO_SESSION stage=session_request status=" + statusText(s));
        return false;
    }
    // The lens's still- and session-scope keys go in the session parameters too: the HAL picks the sensor mode when
    // the streams are configured (the framework passes on only the keys it lists as session keys).
    for (const auto scope : {CameraKeySetting::Scope::Session, CameraKeySetting::Scope::Still})
        (void)applyCameraKeySettings(params.get(), characteristics_, stillKeys_, stillKeysCameraId_.c_str(), scope,
                                     "photo_session", diag);
    // A gate released after the viewfinder configured is taken again for this configure.
    const std::string gate = viewfinderRoute_ ? viewfinderRoute_->vendorGate : std::string();
    bool gateTaken = false;
    if (!gate.empty() && heldGate_.empty()) {
        std::string gateError;
        if (!acquireVendorCameraGate(gate, &gateError)) {
            diag("CAMERA_PHOTO_SESSION stage=vendor_gate gate=" + gate + " reason=" + gateError);
            return false;
        }
        heldGate_ = gate;
        gateTaken = true;
    }
    auto* callbackContext = viewfinderCallbacks_->sessionContext(generation_);
    callbackContext->physicalCameraId.clear();
    callbackContext->outputWindows = {captureWindow_};
    callbackContext->outputLabels = {"capture"};
    sessionContext_ = callbackContext;
    const std::vector<SessionOutput> outputs{{captureWindow_, std::string(), viewfinderRecipe_.photoStreamUseCase}};
    session_ = device_->createSession(outputs, params.get(), int32_t(viewfinderRecipe_.opMode), callbackContext, &s);
    if (gateTaken && viewfinderRecipe_.gateHold == GateHold::UntilConfigured) releaseHeldGate();
    if (!ok(s) || !session_) {
        rollbackUnacceptedContext();
        diag("CAMERA_PHOTO_SESSION stage=create status=" + statusText(s) + " ms=" + elapsedMs());
        return false;
    }
    photoSessionOpen_ = true;
    diag("CAMERA_PHOTO_SESSION stage=configured ms=" + elapsedMs());
    return true;
}
bool CameraDeviceSession::captureFullSizeInPhotoSession(std::unique_lock<std::mutex>& lock, CameraRequestPipeline& pipeline,
                                                        const CameraControlState& control,
                                                        const std::vector<CameraRequestPipeline::BracketExposure>& exposures,
                                                        uint64_t tagId, const Diagnostic& diag) {
    if (!separatePhotoSession_ || !captureWindow_) return false;
    if (!photoSessionOpen_ && !openPhotoSession(lock, diag)) return false;
    if (!session_ || !sessionContext_ || !device_) return false;
    RequestStatus created = ACAMERA_OK;
    const auto owned = device_->createRequest(RequestTemplate::StillCapture, &created);
    CameraRequest* const base = owned.get();
    if (!ok(created) || !base || !ok(base->addTarget(captureWindow_))) return false;
    const auto requestKeys = applyCameraKeySettings(base, characteristics_, stillKeys_, stillKeysCameraId_.c_str(),
                                                    CameraKeySetting::Scope::Request, "lens", [](const std::string&) {});
    if (!requestKeys.failures.empty()) return false;
    // The sensor needs longer per frame at full size than the viewfinder cadence the bracket starts from: 1/7 s at
    // 200 MP (vivo X200 Ultra HP9). The HAL clamps to its own minimum otherwise.
    const int64_t minFrameNs =
        viewfinderRoute_ && viewfinderRoute_->photoStream &&
                uint64_t(viewfinderRoute_->photoStream->width) * viewfinderRoute_->photoStream->height > 100'000'000ull
            ? 142'857'143
            : 0;
    bool keysLogged = false;
    return pipeline.captureBracket(session_.get(), base, control, exposures, tagId, [&](CameraRequest* request) {
        const uint8_t intent = ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        (void)request->setU8(ACAMERA_CONTROL_CAPTURE_INTENT, 1, &intent);
        // A fresh session has no AF history: continuous AF would scan again. The stills take the lens distance the
        // viewfinder had (control.stillFocusDistance), or the template's focus when there is none.
        if (control.stillFocusDistance && std::isfinite(*control.stillFocusDistance)) {
            const uint8_t afOff = ACAMERA_CONTROL_AF_MODE_OFF;
            const float distance = *control.stillFocusDistance;
            if (request->setU8(ACAMERA_CONTROL_AF_MODE, 1, &afOff) != ACAMERA_OK ||
                request->setFloat(ACAMERA_LENS_FOCUS_DISTANCE, 1, &distance) != ACAMERA_OK)
                return false;
        }
        // The viewfinder's request went away with its session, so the still names the user's OIS choice itself: left
        // to the template, a HAL may default it off and every frame of a long full-size burst blurs.
        if (control.capabilities.oisSupported) {
            const uint8_t ois = control.oisEnabled ? ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_ON
                                                   : ACAMERA_LENS_OPTICAL_STABILIZATION_MODE_OFF;
            const auto status = request->setU8(ACAMERA_LENS_OPTICAL_STABILIZATION_MODE, 1, &ois);
            if (!keysLogged) diag("CAMERA_PHOTO_SESSION_OIS mode=" + std::to_string(ois) + " status=" + statusText(status));
        } else if (!keysLogged) {
            diag("CAMERA_PHOTO_SESSION_OIS unsupported");
        }
        if (minFrameNs > 0) {
            RequestEntry duration{};
            const int64_t current = request->get(ACAMERA_SENSOR_FRAME_DURATION, &duration) == ACAMERA_OK &&
                                            duration.count == 1 && duration.data.i64
                                        ? duration.data.i64[0]
                                        : 0;
            if (current < minFrameNs) (void)request->setI64(ACAMERA_SENSOR_FRAME_DURATION, 1, &minFrameNs);
        }
        // Only the lens's own still keys: a photo-only session is not the vendor camera app's still pipeline, so the
        // gate preset's per-still ids stay out (the X200 Ultra takes its full-size stills without them).
        const auto result = applyCameraKeySettings(request, characteristics_, stillKeys_, stillKeysCameraId_.c_str(),
                                                   CameraKeySetting::Scope::Still, "lens",
                                                   keysLogged ? Diagnostic([](const std::string&) {}) : diag);
        if (!keysLogged) dumpCaptureRequest(request, "photo_session_still", diag);
        keysLogged = true;
        return result.failures.empty();
    });
}
bool CameraDeviceSession::restoreViewfinderSession(std::unique_lock<std::mutex>& lock, const CameraControlState& control,
                                                   const CameraMeteringRequest& metering, const Diagnostic& diag) {
    if (!viewfinderDown_) return true;
    const auto started = std::chrono::steady_clock::now();
    const uint64_t generation = generation_;
    if (session_ || closePending_) {
        if (!retire(lock, std::chrono::milliseconds(2500), "CAMERA_PHOTO_SESSION", diag, true)) return false;
    }
    if (generation != generation_) return false;
    photoSessionOpen_ = false;
    if (!device_ || !rawWindow_ || !viewfinderCallbacks_ || !viewfinderPipeline_) return false;
    // The photo session's outputs go with it; the viewfinder session builds its own.
    closedSession_.reset();
    releaseViewfinderOutputs();
    SessionRecipe recipe = viewfinderRecipe_;
    recipe.startupDelayMs = 0;
    const auto route = viewfinderRoute_;
    const bool created = createSession(rawWindow_, route, recipe, control, metering, *viewfinderCallbacks_,
                                       *viewfinderPipeline_, diag, [](int32_t) { return true; });
    diag("CAMERA_PHOTO_SESSION stage=viewfinder_restored ok=" + std::string(created ? "1" : "0") + " ms=" +
         std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()));
    return created;
}
// Rawr 17U fork: the tele's optical zoom position (see CameraDeviceSession.h). The key and its use are from the
// Telezoom module's work on the 17 Ultra (the vendor tags found by Anton Tretiakov, @designation_zero).
namespace {
constexpr const char* kOpticalZoomTag = "xiaomi.zoomRatio.debug.setZoomRatioCode";
}

std::vector<CameraKeySetting> CameraDeviceSession::keysForLens(const LensRoute& route) const {
    auto keys = route.vendorKeys;
    // Rawr 17U fork, Dec 15 (test): Xiaomi's camera service turns scene detection on for apps
    // (CameraImpl executeSceneIdentify, MiStreamUsecase 2, trdCloudSwitch 120), and its CamX TrackerNode scene
    // segmentation crashed the provider whenever one of two cameras closed. These props set those keys ourselves,
    // on the session and every request: debug.rawr.xm_usecase, debug.rawr.xm_cloud, debug.rawr.tracker (0/1).
    const auto debugKey = [&](const char* prop, const char* tag, CameraKeySetting::Type type) {
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get(prop, value) <= 0) return;
        CameraKeySetting key;
        key.tag = tag;
        key.type = type;
        key.scope = CameraKeySetting::Scope::SessionAndRequest;
        key.values = {std::strtod(value, nullptr)};
        keys.push_back(std::move(key));
    };
    debugKey("debug.rawr.xm_usecase", "com.xiaomi.sessionparams.MiStreamUsecase", CameraKeySetting::Type::Int32);
    debugKey("debug.rawr.xm_cloud", "com.xiaomi.sessionparams.trdCloudSwitch", CameraKeySetting::Type::Int64);
    debugKey("debug.rawr.tracker", "org.quic.camera2.objectTrackingResults.TrackerEnable", CameraKeySetting::Type::Byte);
    if (!opticalZoomCode_) return keys;
    for (auto& key : keys)
        if (key.enabled && key.tag == kOpticalZoomTag && !key.values.empty()) key.values = {*opticalZoomCode_};
    return keys;
}

bool CameraDeviceSession::applyOpticalZoomCode(const Diagnostic& diag) {
    if (!request_ || !opticalZoomCode_) return false;
    // resultKeys_ holds the running lens's keys (read by the result logging): only a copy is changed here.
    for (const auto& sent : resultKeys_) {
        if (!sent.enabled || sent.tag != kOpticalZoomTag || sent.values.empty()) continue;
        auto key = sent;
        key.values = {*opticalZoomCode_};
        const auto applied = applyCameraKeySettings(request_.get(), characteristics_, {key}, resultKeysCameraId_.c_str(),
                                                    CameraKeySetting::Scope::Request, "optical_zoom", diag);
        for (auto& still : stillKeys_)
            if (still.enabled && still.tag == kOpticalZoomTag && !still.values.empty()) still.values = key.values;
        return applied.failures.empty() && applied.applied > 0;
    }
    return false;
}

}  // namespace rawrcam::camera

