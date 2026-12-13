#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "geometry/LensDistortion.h"
#include "geometry/RawGeometry.h"
#include "metadata/MetadataTypes.h"

namespace rawrcam::color {
struct DcpProfile;
}

namespace rawrcam::metadata {

struct StaticColorCalibration {
    int32_t referenceIlluminant1 = -1;
    int32_t referenceIlluminant2 = -1;
    Matrix3x3 colorTransform1{};
    Matrix3x3 colorTransform2{};
    Matrix3x3 calibrationTransform1{};
    Matrix3x3 calibrationTransform2{};
    Matrix3x3 forwardMatrix1{};
    Matrix3x3 forwardMatrix2{};
};

// Immutable metadata for one opened camera context. Created once per context
// generation, then pinned by every frame captured from that context.
struct CameraContextMetadata {
    uint64_t cameraContextGeneration = 0;
    std::string cameraId;
    std::string lensId;
    SensorGeometry geometry{};
    // Layout of the configured RAW stream; downstream consumers always see
    // unpacked RAW16 after ingress, but CPU readers must decode RAW10 groups.
    geometry::RawPixelFormat rawFormat = geometry::RawPixelFormat::Raw16;
    // The lens profile's RAW reader usage (LensRoute::rawBufferUsage), if any.
    std::optional<uint64_t> rawReaderUsage;
    // The lens profile's viewfinder reader tuning (LensRoute::rawBufferCount, rawBufferTestFirst, rawBufferFallBack).
    uint32_t rawBufferCount = 0;
    bool rawBufferTestFirst = false;
    bool rawBufferFallBack = false;
    // The lens profile's capture-stream reader usage (LensRoute::photoBufferUsage), if any.
    std::optional<uint64_t> photoBufferUsage;
    uint32_t photoBufferCount = 0;  // 0 keeps the reader default.
    // The lens route has a separate full-size capture stream (LensRoute::photoStream): merges take its bursts, so
    // the viewfinder-size multiframe ring and warm arena would never be used.
    bool photoStream = false;
    // Recipe capture streams require a measured viewfinder floor before borrowing exposure.
    bool guardStillExposure = false;
    uint32_t rawPreviewCfa = 0;  // RGGB=0, GRBG=1, GBRG=2, BGGR=3.
    int32_t camera2Cfa = -1;
    // Side of the same-colour blocks in the camera's RAW (LensRoute::cfaBlock):
    // >1 means ingress remosaics each frame to Bayer in the rawPreviewCfa
    // order before anything else reads it. Never persisted: stored frames
    // are already Bayer.
    uint32_t cfaBlock = 1;
    uint32_t photoCfaBlock = 1;
    // LensRoute::lofic: the viewfinder RAW16 buffer holds packed 14-bit samples (4 MSB bytes, then 3 bytes of
    // 6-bit LSBs per 4 pixels); ingress unpacks them on the CPU.
    bool rawPacked14 = false;  // CFA of the separate photo output before remosaic.
    // Rawr 17U fork: a lens with a separate photo output and a fixed companion (the 15U's 95mm 50MP HR): its
    // viewfinder results come a frame or more after the RAW, so the pairer keeps more images waiting.
    bool lateViewfinderResults = false;
    // Rawr 17U fork: merged bursts keep the photo stream's top-left corner (LensRoute::photoKeepsCorner).
    bool photoKeepsCorner = false;
    // Raw columns/rows the HAL pads with no image (LensRoute::crop*). All four
    // are multiples of the CFA period, so the kept area keeps the camera's own
    // colour order. Zeroed on a frame whose edges have already been dropped.
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t cropRight = 0;
    uint32_t cropBottom = 0;
    // LensRoute::highFpsCrop*: padded edges of the >30 fps sensor mode.
    uint32_t highFpsCropLeft = 0;
    uint32_t highFpsCropTop = 0;
    uint32_t highFpsCropRight = 0;
    uint32_t highFpsCropBottom = 0;
    // Photo frames are reduced to a quarter of the pixels at ingress (LensRoute::photoReduced); only with
    // photoCfaBlock 4. Reduced frames are Bayer in quarter-DN units: levels are scaled by 4 (reduction x4 sum).
    bool photoReduced = false;
    bool photoHalf = false;       // Rawr 17U fork: Bayer resampled to half its pixels, codes kept (LensRoute::photoHalf)
    bool photoReduced25 = false;  // smaller reduced size: Bayer 3x bin (22 MP), 4x4 resampled to 25 MP (LensRoute::photoReduced25)
    bool photoPhaseFit = false;
    // Photo contexts pin their original base-stream layout for a HAL binned-corner fallback.
    // Transient only: journaled pixels have already been cropped and remosaiced to Bayer.
    std::shared_ptr<const CameraContextMetadata> binnedFallbackContext;
    // imaging::CfaRemosaicQuality for live frames (ingress) and single stills.
    uint32_t cfaLiveQuality = 1;
    uint32_t cfaPhotoQuality = 3;  // CameraRoute::photoRemosaic (3 Detail, 4 Detail+: Detail and the thin-feature stage)
    int32_t lensFacing = -1;
    std::array<float, 4> baselineBlackLevelPhysicalRggb{0, 0, 0, 0};
    float baselineWhiteLevel = 0.0f;
    StaticColorCalibration color{};
    std::array<float, 2> sensorPhysicalSizeMm{0.0f, 0.0f};
    std::vector<float> availableFocalLengthsMm;
    std::vector<float> availableApertures;
    uint32_t lensShadingMapWidth = 0;
    uint32_t lensShadingMapHeight = 0;
    // Maximum Camera2 processed-output boost. RAW samples never contain this gain;
    // preview rendering reproduces the per-frame CaptureResult value explicitly.
    int32_t maxPostRawSensitivityBoost = 100;
    // Pure-metadata probe fields. All optional; absent = unknown / omit from DNG.
    bool hasLensShadingApplied = false;
    bool lensShadingApplied = false;
    int32_t maxAnalogSensitivity = -1;
    bool hasGreenSplit = false;
    float greenSplit = 0.0f;
    std::vector<RectI> opticalBlackRegions;
    std::vector<float> lensDistortion;            // float[5] [k1,k2,k3,p1,p2], empty = unknown
    std::vector<float> lensIntrinsicCalibration;  // float[5] [fx,fy,cx,cy,s], empty = unknown
    // Lens profile calibration (LensRoute::distortion) for a camera that
    // reports none; wins over lensDistortion for photo undistort and the DNG.
    std::optional<geometry::LensDistortionModel> profileDistortion;
    // Lens profile mirror (LensRoute::mirror, geometry::kLensMirror* bits).
    uint32_t profileMirror = 0;
    // Lens profile camera profile (LensRoute::dcp). When set, `color` holds
    // its calibration (color::dcpColorCalibration) instead of the camera's,
    // and the DNG embeds the profile's own tags.
    std::shared_ptr<const color::DcpProfile> dcpProfile;
    bool hasFlashInfoAvailable = false;
    bool flashInfoAvailable = false;
    // FLASH_INFO_STRENGTH_MAXIMUM_LEVEL (0 / 1 = the torch has a single brightness).
    std::int32_t flashStrengthMaxLevel = 0;
    // SENSOR_INFO_TIMESTAMP_SOURCE: REALTIME stamps frames in CLOCK_BOOTTIME,
    // UNKNOWN in CLOCK_MONOTONIC.
    bool sensorTimestampRealtime = false;
};

using CameraContextMetadataPtr = std::shared_ptr<const CameraContextMetadata>;

// Rawr 17U fork: the lens distortion the DNGs carry as WarpRectilinear (photos, RAW video's CinemaDNGs): the lens
// profile's calibration, else the camera's own LENS_DISTORTION with LENS_INTRINSIC_CALIBRATION when it reports a
// non-zero one (on the 17 Ultra only the 0.6x does). Camera2's [k1,k2,k3,p1,p2] map corrected -> sampled pixels as
// OpenCV's [k1,k2,p1,p2,k3] do, on the pixel array.
inline std::optional<geometry::LensDistortionModel> dngLensDistortion(const CameraContextMetadata& c) {
    if (c.profileDistortion) return c.profileDistortion;
    if (c.lensDistortion.size() != 5 || c.lensIntrinsicCalibration.size() != 5) return std::nullopt;
    bool any = false;
    for (float v : c.lensDistortion) any = any || v != 0.0f;
    if (!any) return std::nullopt;
    const auto& in = c.lensIntrinsicCalibration;
    geometry::LensDistortionModel m;
    m.width = c.geometry.pixelArrayWidth;
    m.height = c.geometry.pixelArrayHeight;
    m.fx = in[0];
    m.fy = in[1];
    m.cx = in[2];
    m.cy = in[3];
    const auto& d = c.lensDistortion;
    m.k = {d[0], d[1], d[3], d[4], d[2], 0.0, 0.0, 0.0};
    m.outputScale = 1.0;
    if (!geometry::isValid(m)) return std::nullopt;
    return m;
}

}  // namespace rawrcam::metadata
