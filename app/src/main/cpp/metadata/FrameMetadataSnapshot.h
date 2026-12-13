#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "metadata/CameraContextMetadata.h"

namespace rawrcam::metadata {

// Separate preview-stream bracket tags from single-photo IDs and full-size burst tags.
inline constexpr uint64_t kFirstMultiframeBracketRequestId = uint64_t{1} << 61u;
inline constexpr bool isMultiframeBracketRequest(uint64_t tag) noexcept {
    return tag >= kFirstMultiframeBracketRequestId && tag < (kFirstMultiframeBracketRequestId << 1u);
}

inline constexpr uint64_t kSensitivityProbeRequestId = ~uint64_t{0};
// One-shot frame before full-size stills (CameraDeviceSession::submitFullSizeDecision).
inline constexpr uint64_t kFullSizeDecisionRequestId = ~uint64_t{0} - 1;

// Preview-stream brackets, calibration and decision requests are not images from the still-only stream.
inline bool isCaptureStreamStill(bool photoStream, uint64_t tag) {
    return photoStream && tag != 0 && !isMultiframeBracketRequest(tag) &&
           tag != kSensitivityProbeRequestId && tag != kFullSizeDecisionRequestId;
}

enum class EffectiveWhiteLevelSource : std::uint8_t {
    StaticCharacteristics = 0,
    ReportedDynamic = 1,
    ProfileStatic = 2,  // Lens profile static levels (vendor sensor modes, DCG).
};

inline const char* effectiveWhiteLevelSourceName(EffectiveWhiteLevelSource source) noexcept {
    switch (source) {
        case EffectiveWhiteLevelSource::StaticCharacteristics:
            return "static_characteristics";
        case EffectiveWhiteLevelSource::ReportedDynamic:
            return "reported_dynamic";
        case EffectiveWhiteLevelSource::ProfileStatic:
            return "profile_static";
    }
    return "unknown";
}

// Authoritative metadata snapshot for exactly one delivered RAW frame.
// The shared cameraContext pins the immutable camera state that produced this
// frame, so later asynchronous consumers never consult mutable live state.
struct FrameMetadataSnapshot {
    // Transient startup routing only; deliberately omitted from capture journals.
    bool suppressPreview = false;
    // Developed (stills, scopes) but not presented: the viewfinder holds its
    // last image, e.g. during and for a long exposure.
    bool hidePreview = false;
    CameraContextMetadataPtr cameraContext;
    uint64_t frameOrdinal = 0;
    uint64_t timestampNs = 0;  // SENSOR_TIMESTAMP; AImage/CaptureResult pairing key.

    std::array<float, 4> blackLevelPhysicalRggb{0, 0, 0, 0};

    // Preserve white-level provenance per frame. reportedDynamicWhiteLevel is
    // evidence from Camera2, not an assertion that it is sensor-truth under all
    // operating modes (notably future DCG modes). effectiveWhiteLevel is the
    // processing value actually supplied to raw_preview for this frame.
    float staticWhiteLevel = 0.0f;
    std::optional<float> reportedDynamicWhiteLevel;
    float effectiveWhiteLevel = 0.0f;
    EffectiveWhiteLevelSource effectiveWhiteLevelSource = EffectiveWhiteLevelSource::StaticCharacteristics;
    // No longer populated (static levels now come from lens profiles; see
    // effectiveWhiteLevelSource). Kept so the capture-journal layout is stable.
    std::optional<int32_t> forcedSensorModeId;

    std::array<float, 4> colorCorrectionGainsRggb{1, 1, 1, 1};
    std::array<float, 3> neutralColorPoint{1, 1, 1};
    bool hasNeutralColorPoint = false;
    Matrix3x3 colorCorrectionTransform{};
    int32_t colorCorrectionMode = -1;
    int32_t awbMode = -1;
    int32_t aeMode = -1;
    int32_t aeState = -1;
    int32_t awbState = -1;
    int32_t postRawSensitivityBoost = 100;  // Camera2 value; 100 == 1x.
    // CONTROL_AE_EXPOSURE_COMPENSATION result, in compensation steps. Live
    // routing only (HDR+ headroom lift); deliberately omitted from capture
    // journals, which persist the capture's headroom in MultiframeTuning.
    std::optional<int32_t> aeCompensationSteps;
    // STATISTICS_SCENE_FLICKER (NONE=0, 50HZ=1, 60HZ=2), -1 = unreported.
    // Live routing only (rawr AE flicker period); not journaled.
    int32_t sceneFlicker = -1;

    RectI scalerCropRegion{};
    RectI rawCropRegion{};
    int64_t exposureTimeNs = 0;
    int64_t rollingShutterSkewNs = 0;  // SENSOR_ROLLING_SHUTTER_SKEW (0 = unreported).
    int32_t sensitivity = 0;  // CaptureResult reported sensitivity.

    // Exact settings from the framework-owned copy of ACaptureRequest that
    // produced this frame. These are deliberately separate from CaptureResult
    // values because forced high-bit/DCG modes report a different sensitivity
    // coordinate.
    std::optional<int64_t> requestedExposureTimeNs;
    std::optional<int32_t> requestedSensitivity;
    // Non-zero only for the tagged one-shot request issued for this app capture.
    std::optional<uint64_t> optimizedStillRequestId;
    // Full-size stills on vivo: how the HAL served the frame
    // (vcf.parameter.seamlessMode); nullopt when the camera has no such tag.
    std::optional<int64_t> vendorSeamlessMode;
    std::optional<float> aperture;
    std::optional<float> focalLengthMm;
    std::optional<float> focusDistanceDiopters;
    // Capture-result flash state (ACAMERA_FLASH_STATE). -1 = unknown.
    int32_t flashState = -1;
    // From apos-fandango's rawr-xiaomi14u (Dec 5): capture-result FLASH_MODE (2 = torch); -1 unknown. Tells a torch-lit frame from a flash.
    int32_t flashMode = -1;
    // From apos-fandango's rawr-xiaomi14u (Dec 5): capture-result CONTROL_CAPTURE_INTENT (2 = still capture); -1 unknown.
    int32_t captureIntent = -1;
    // Hot-pixel map from STATISTICS_HOT_PIXEL_MAP as flat [x0,y0,x1,y1,...]
    // in active-array pixels. Empty = unknown / not requested. Capped at read.
    std::vector<int32_t> hotPixelMap;
    // Camera2 SENSOR_NOISE_PROFILE order: [S,O] for each CFA channel in row-major 2x2 order.
    std::vector<double> sensorNoiseProfile;
    // Camera2 interleaved [R,G_even,G_odd,B], row-major grid. Present only when requested.
    uint32_t lensShadingMapWidth = 0;
    uint32_t lensShadingMapHeight = 0;
    std::vector<float> lensShadingMap;
};

}  // namespace rawrcam::metadata
