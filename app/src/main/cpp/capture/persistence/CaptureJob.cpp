#include "capture/persistence/CaptureJob.h"

#include <chrono>
#ifdef __ANDROID__
#include <android/log.h>
#endif
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>

#include "capture/CaptureRequest.h"
#include "capture/BurstLimits.h"
#include "capture/persistence/AcquiredRawJournal.h"
#include "color/DcpProfile.h"

namespace rawrcam::capture::persistence {
namespace {
constexpr uint64_t legacyMagic = 0x524157524a4f4201ull;
constexpr uint64_t magicV2 = 0x524157524a4f4202ull;
constexpr uint64_t magicV3 = 0x524157524a4f4203ull;
// v4 appended the wavelet luma force + band count to the JPEG tail.
constexpr uint64_t magicV4 = 0x524157524a4f4204ull;
// v5 drops the per-capture noise-model selection (multiframe always fits
// noise from the burst) and carries the fallback-cleanup tuning. Writes are
// v5; v4 and older load through their frozen head layout (readLegacyJob).
constexpr uint64_t magicV5 = 0x524157524a4f4205ull;
// v6 appends the UltraHDR intent and the highlight method/threshold/
// compression to the JPEG tail (v5 and older reloaded them as defaults, so
// queued multiframe JPEGs lost UltraHDR and the chosen HL method).
constexpr uint64_t magicV6 = 0x524157524a4f4206ull;
// v7 appends the multiframe chroma-denoise flag to the JPEG tail.
constexpr uint64_t magicV7 = 0x524157524a4f4207ull;
// v8 appends the base/merged DNG compression (v7 and older reloaded them as
// the lossless default, so "Uncompressed" was ignored for multiframe DNGs).
constexpr uint64_t magicV8 = 0x524157524a4f4208ull;
// v9 preserves a separate friendly EXIF model without changing RAW identity.
constexpr uint64_t magicV9 = 0x524157524a4f4209ull;
// v10 acquisition journals place packed frames first and the finalized v9
// metadata at the end. The prefix stores its offset; RAW never has to move.
constexpr uint64_t acquisitionMagicV10 = 0x524157524a4f420aull;
// v11/v12 append capture-sharpening iterations to ordinary/acquisition metadata.
constexpr uint64_t magicV11 = 0x524157524a4f420bull;
constexpr uint64_t acquisitionMagicV12 = 0x524157524a4f420cull;
// v13/v14 append the lens profile's distortion calibration (camera context
// profileDistortion, one per job: every frame shares the lens).
constexpr uint64_t magicV13 = 0x524157524a4f420dull;
constexpr uint64_t acquisitionMagicV14 = 0x524157524a4f420eull;
// v15/v16 append the lens's camera profile (.dcp bytes, empty for none); the
// context's color already holds its calibration.
constexpr uint64_t magicV15 = 0x524157524a4f420full;
constexpr uint64_t acquisitionMagicV16 = 0x524157524a4f4210ull;
// v17/v18 append the lens profile's mirror (geometry::LensMirror bits).
constexpr uint64_t magicV17 = 0x524157524a4f4211ull;
constexpr uint64_t acquisitionMagicV18 = 0x524157524a4f4212ull;
constexpr uint64_t magic = 0x524157524a4f4213ull;
constexpr uint64_t acquisitionMagic = 0x524157524a4f4214ull;
constexpr uint64_t acquisitionPrefixBytes = 2 * (sizeof(uint32_t) + sizeof(uint64_t));
std::mutex acquisitionMutex;
constexpr uint64_t footer = 0x434f4d4d49545445ull;
constexpr uint64_t MiB = 1024ull * 1024;
std::mutex budgetMutex;
uint64_t reservedDisk = 0, reservedCpu = 0;
struct Reservation {
    uint64_t disk, cpu;
    ~Reservation() {
        std::lock_guard<std::mutex> lock(budgetMutex);
        reservedDisk -= disk;
        reservedCpu -= cpu;
    }
};
void syncFile(const std::string& path, bool directory = false) {
    int fd = open(path.c_str(), O_RDONLY | (directory ? O_DIRECTORY : 0));
    if (fd < 0) throw std::runtime_error("capture_job_sync_open_failed");
    const auto begin = std::chrono::steady_clock::now();
    int result = fsync(fd);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "CAPTURE_JOB_FSYNC path=%s directory=%d ms=%.1f result=%d",
        path.c_str(), directory ? 1 : 0,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count(), result);
#else
    (void)begin;
#endif
    close(fd);
    if (result != 0) throw std::runtime_error("capture_job_sync_failed");
}
template <class A>
void fields(A& a, metadata::CameraContextMetadata& v) {
    a(v.cameraContextGeneration, v.cameraId, v.lensId, v.geometry, v.rawPreviewCfa, v.camera2Cfa, v.lensFacing,
      v.baselineBlackLevelPhysicalRggb, v.baselineWhiteLevel, v.color, v.sensorPhysicalSizeMm,
      v.availableFocalLengthsMm, v.availableApertures, v.lensShadingMapWidth, v.lensShadingMapHeight,
      v.maxPostRawSensitivityBoost, v.hasLensShadingApplied, v.lensShadingApplied, v.maxAnalogSensitivity,
      v.hasGreenSplit, v.greenSplit, v.opticalBlackRegions, v.lensDistortion, v.lensIntrinsicCalibration,
      v.hasFlashInfoAvailable, v.flashInfoAvailable);
}
template <class A>
void fields(A& a, metadata::FrameMetadataSnapshot& v) {
    a(v.cameraContext, v.frameOrdinal, v.timestampNs, v.blackLevelPhysicalRggb, v.staticWhiteLevel,
      v.reportedDynamicWhiteLevel, v.effectiveWhiteLevel, v.effectiveWhiteLevelSource, v.forcedSensorModeId,
      v.colorCorrectionGainsRggb, v.neutralColorPoint, v.hasNeutralColorPoint, v.colorCorrectionTransform,
      v.colorCorrectionMode, v.awbMode, v.aeMode, v.aeState, v.awbState, v.postRawSensitivityBoost, v.scalerCropRegion,
      v.rawCropRegion, v.exposureTimeNs, v.sensitivity, v.requestedExposureTimeNs, v.requestedSensitivity,
      v.optimizedStillRequestId, v.aperture, v.focalLengthMm, v.focusDistanceDiopters, v.flashState, v.hotPixelMap,
      v.sensorNoiseProfile, v.lensShadingMapWidth, v.lensShadingMapHeight, v.lensShadingMap);
}
template <class A>
void fields(A& a, color::FrameColorTransform& v) {
    a(v.baselineWbRggb, v.cameraToLinearSrgbRowMajor, v.source, v.baselineWbAppliedByRawPreview, v.hasEstimatedWhite,
      v.estimatedWhiteX, v.estimatedWhiteY, v.estimatedCctKelvin, v.calibrationWeight1);
}
template <class A>
void fields(A& a, rawrcam::imaging::RawSnapshot& v) {
    a(v.requestId, v.timestampNs, v.width, v.height, v.packedRowStrideBytes, v.sourceRowStrideBytes,
      v.sourcePixelStrideBytes, v.metadata, v.colorState);
}
template <class A>
void fields(A& a, encoding::dng::DngCaptureContext& v) {
    a(v.deviceRotationDegrees, v.wallClockUnixMillis, v.utcOffsetMinutes, v.deviceMake, v.deviceModel, v.displayName,
      v.imageDescription, v.baselineExposureEV, v.reconstructedGeometry);
}
template <class A>
void fields(A& a, rawrcam::capture::JpegCaptureRequest& v) {
    a(v.output.deviceRotationDegrees, v.output.wallClockUnixMillis, v.output.utcOffsetMinutes, v.output.deviceMake,
      v.output.deviceModel, v.output.displayName, v.output.quality, v.output.subsampling,
      v.develop.pipelineDiagnosticsEnabled, v.develop.colorRenderProfile, v.develop.importedLutProfileId,
      v.output.rendererDisplayName, v.develop.demosaicAlgorithm, v.develop.dualAutoContrast,
      v.develop.dualContrastPercent, v.develop.fccSteps, v.develop.lensShadingCorrectionEnabled,
      v.develop.highlightReconstructionEnabled, v.develop.distortionCorrectionEnabled, v.output.exifOrientation,
      v.output.exposureTimeNs, v.output.sensitivity, v.output.aperture, v.output.focalLengthMm,
      v.output.imageDescription, v.output.filmDescription, v.output.demosaicMs, v.output.colorProcessingMs,
      v.output.highlightReconstructionMs, v.output.refinementMs, v.output.tonemapMs, v.output.renderTotalMs,
      v.output.filmRendered, v.output.renderSetupMs, v.output.queueGapsMs, v.output.readbackMs);
}
template <class A>
void fields(A& a, CaptureJob& v) {
    a(v.frame, v.dng, v.mergedDng, v.jpeg, v.tone, v.gain, v.filmEnabled, v.jpegRequested, v.multiframe, v.film,
      v.tuning, v.baseFrameMode, v.sharpnessScores, v.sharpnessMs, v.referenceIndex, v.metadata, v.parameters);
}
// Private same-schema archive. Size prefixes on PODs detect incompatible ABI/layout
// changes; incompatible files are retained, never interpreted as current data.
struct Writer {
    std::ostream& stream;
    template <class... T>
    void operator()(T&... v) {
        (one(v), ...);
    }
    void bytes(const void* p, size_t n) {
        stream.write(static_cast<const char*>(p), n);
        if (!stream) throw std::runtime_error("capture_job_write_failed");
    }
    template <class T>
    void one(T& v) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            uint32_t n = sizeof(T);
            bytes(&n, sizeof(n));
            bytes(&v, n);
        } else
            fields(*this, v);
    }
    void one(std::string& v) {
        uint64_t n = v.size();
        one(n);
        bytes(v.data(), n);
    }
    template <class T>
    void one(std::vector<T>& v) {
        uint64_t n = v.size();
        one(n);
        for (auto& x : v) one(x);
    }
    template <class T>
    void one(std::optional<T>& v) {
        bool present = v.has_value();
        one(present);
        if (present) one(*v);
    }
    void one(metadata::CameraContextMetadataPtr& v) {
        bool present = bool(v);
        one(present);
        if (present) {
            auto copy = *v;
            fields(*this, copy);
        }
    }
};
struct Reader {
    std::istream& stream;
    template <class... T>
    void operator()(T&... v) {
        (one(v), ...);
    }
    void bytes(void* p, size_t n) {
        stream.read(static_cast<char*>(p), n);
        if (!stream) throw std::runtime_error("capture_job_truncated");
    }
    template <class T>
    void one(T& v) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            uint32_t n = 0;
            bytes(&n, sizeof(n));
            if (n != sizeof(T)) throw std::runtime_error("capture_job_schema_mismatch offset=" + std::to_string(static_cast<long long>(stream.tellg())) + " stored=" + std::to_string(n) + " expected=" + std::to_string(sizeof(T)));
            bytes(&v, n);
        } else
            fields(*this, v);
    }
    // Render profiles appended three words to TonemapParams without changing the
    // journal version. Adaptive tone appends another three words, then AgX its
    // parameters. Accept known layouts; never read a short POD into
    // the current struct or discard newly saved profile selection.
    void one(tonemap::TonemapParams& v) {
        uint32_t n = 0;
        bytes(&n, sizeof(n));
        if (n == sizeof(v)) {
            bytes(&v, sizeof(v));
        } else if (n == offsetof(tonemap::TonemapParams, localTone) + offsetof(tonemap::LocalToneParams, sigma)) {
            v = {};
            bytes(&v, n);  // Two-field local tone recipe; new controls keep their defaults.
        } else if (n == offsetof(tonemap::TonemapParams, localTone)) {
            v = {};
            bytes(&v, n);  // Before local tone mapping; it stays off.
        } else if (n == offsetof(tonemap::TonemapParams, agx)) {
            v = {};
            bytes(&v, n);  // Pre-AgX layout; AgX keeps its defaults.
        } else if (n == offsetof(tonemap::TonemapParams, adaptiveTone)) {
            v = {};
            bytes(&v, n);  // Historical profile-aware layout; adaptive curve stays disabled.
        } else if (n == 11u * sizeof(float)) {
            std::array<float, 11> old{};
            bytes(old.data(), sizeof(old));
            v = {};
            v.exposureEV = old[0];
            v.blackPointEV = old[1];
            v.shadowLiftEV = old[2];
            v.midtoneLiftEV = old[3];
            v.contrast = old[4];
            v.whitePointEV = old[6];
            v.highlightBiasEV = old[7];
            v.saturation = old[8];
            v.vibrance = old[9];
            v.aePostGain = old[10];
        } else {
            throw std::runtime_error("capture_job_tonemap_schema_mismatch");
        }
    }
    // Merge algorithm, HDR+ strength, tile size, the bracket fields and the
    // long-frame/headroom fields and the Rexture detail-restoration flag and the CPU-alignment mode were appended to MultiframeTuning without a
    // journal bump; older jobs carry a shorter prefix (88 bytes: before the merge algorithm,
    // 96: before the tile size, 100: before the bracket fields, 108: before
    // the long-frame fields, read as legacy dark-frame captures; 124: before the detail restoration, read as on; 128: before
    // the under frames, read as none).
    void one(multiframe::MultiframeTuning& v) {
        constexpr uint32_t kPrefixBytes = 2u * sizeof(uint32_t) + 20u * sizeof(float);
        static_assert(offsetof(multiframe::MultiframeTuning, mergeAlgorithm) == kPrefixBytes,
                      "MultiframeTuning journal prefix layout");
        uint32_t n = 0;
        bytes(&n, sizeof(n));
        constexpr uint32_t kBeforeTileBytes = kPrefixBytes + 2u * sizeof(uint32_t);
        static_assert(offsetof(multiframe::MultiframeTuning, hdrplusTileSize) == kBeforeTileBytes,
                      "MultiframeTuning journal tile-size layout");
        constexpr uint32_t kBeforeBracketBytes = kBeforeTileBytes + sizeof(uint32_t);
        static_assert(offsetof(multiframe::MultiframeTuning, bracketEv) == kBeforeBracketBytes,
                      "MultiframeTuning journal bracket layout");
        constexpr uint32_t kBeforeLongFrameBytes = kBeforeBracketBytes + sizeof(float) + sizeof(uint32_t);
        static_assert(offsetof(multiframe::MultiframeTuning, longFrameEv) == kBeforeLongFrameBytes,
                      "MultiframeTuning journal long-frame layout");
        static_assert(offsetof(multiframe::MultiframeTuning, rextureLongFrameCount) == kBeforeLongFrameBytes + sizeof(float),
                      "MultiframeTuning journal long-frame count layout");
        constexpr uint32_t kBeforeCurveShareBytes = kBeforeLongFrameBytes + 2u * sizeof(float) + sizeof(uint32_t);
        static_assert(offsetof(multiframe::MultiframeTuning, bracketCurveEv) == kBeforeCurveShareBytes,
                      "MultiframeTuning journal curve-share layout");
        constexpr uint32_t kBeforeDetailRestoreBytes = kBeforeCurveShareBytes + sizeof(float);
        static_assert(offsetof(multiframe::MultiframeTuning, rextureDetailRestore) == kBeforeDetailRestoreBytes,
                      "MultiframeTuning journal detail-restore layout");
        constexpr uint32_t kBeforeUnderBytes = kBeforeDetailRestoreBytes + sizeof(uint32_t);
        static_assert(offsetof(multiframe::MultiframeTuning, underFrames) == kBeforeUnderBytes,
                      "MultiframeTuning journal under-frame layout");
        constexpr uint32_t kBeforeCpuAlignBytes = kBeforeUnderBytes + sizeof(uint32_t) + sizeof(float);
        static_assert(offsetof(multiframe::MultiframeTuning, cpuAlignMode) == kBeforeCpuAlignBytes,
                      "MultiframeTuning journal CPU-alignment layout");
        if (n != sizeof(v) && n != kPrefixBytes && n != kBeforeTileBytes && n != kBeforeBracketBytes &&
            n != kBeforeLongFrameBytes && n != kBeforeCurveShareBytes && n != kBeforeDetailRestoreBytes &&
            n != kBeforeUnderBytes && n != kBeforeCpuAlignBytes)
            throw std::runtime_error("capture_job_tuning_schema_mismatch");
        v = {};
        bytes(&v, n);
    }
    void one(std::string& v) {
        uint64_t n = 0;
        one(n);
        if (n > MiB) throw std::runtime_error("capture_job_string_invalid");
        v.resize(n);
        bytes(v.data(), n);
    }
    template <class T>
    void one(std::vector<T>& v) {
        uint64_t n = 0;
        one(n);
        if (n > 65536) throw std::runtime_error("capture_job_vector_invalid");
        v.resize(n);
        for (auto& x : v) one(x);
    }
    template <class T>
    void one(std::optional<T>& v) {
        bool present = false;
        one(present);
        if (present) {
            v.emplace();
            one(*v);
        } else
            v.reset();
    }
    void one(metadata::CameraContextMetadataPtr& v) {
        bool present = false;
        one(present);
        if (present) {
            auto copy = std::make_shared<metadata::CameraContextMetadata>();
            fields(*this, *copy);
            v = copy;
        }
    }
};
uint64_t payloadSize(const CaptureJob& job) {
    const auto& f = job.frame;
    uint64_t n = uint64_t(f.width) * f.height * 2;
    // A 200 MP RAW16 frame is 382 MiB.
    if (!f.width || !f.height || n > 1024 * MiB || f.packedRowStrideBytes != f.width * 2 || !f.metadata.cameraContext)
        throw std::runtime_error("capture_job_geometry_invalid");
    if (job.multiframe && (job.metadata.size() < 2 || job.metadata.size() > 30 ||
                           job.parameters.size() != job.metadata.size() || job.referenceIndex >= job.metadata.size()))
        throw std::runtime_error("capture_job_burst_invalid");
    return n;
}
}  // namespace
void markFilmFallback(const std::string& path) {
    const auto marker = path + ".fallback";
    std::ofstream out(marker + ".tmp", std::ios::trunc);
    out << "film_memory\n";
    out.close();
    if (!out) throw std::runtime_error("capture_fallback_commit_failed");
    syncFile(marker + ".tmp");
    std::filesystem::rename(marker + ".tmp", marker);
    syncFile(std::filesystem::path(path).parent_path().string(), true);
}
std::string jobPath(const std::string& filesDir, const std::string& name) {
    if (name.empty() || name.find('/') != std::string::npos || name.find("..") != std::string::npos)
        throw std::runtime_error("capture_job_name_invalid");
    return filesDir + "/still_jobs/" + name + ".job";
}
namespace {
// MemAvailable from /proc/meminfo; 0 when unreadable.
uint64_t availableMemory() {
    std::ifstream in("/proc/meminfo");
    std::string key;
    uint64_t kib = 0;
    std::string unit;
    while (in >> key >> kib >> unit)
        if (key == "MemAvailable:") return kib * 1024;
    return 0;
}
// Called with budgetMutex held.
bool admitLocked(const std::string& filesDir, uint64_t rawBytes, bool cpuAcquisition, uint64_t& storage,
                 uint64_t& cpu) {
    struct statvfs disk{};
    const long pages = sysconf(_SC_PHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
    // Disk-backed bursts may contain up to 30 independently validated 1 GiB frames.
    // This bounds arithmetic; actual admission still checks available disk and CPU memory below.
    constexpr uint64_t maxBurstBytes = uint64_t(capture::kMaxBurstFrames) * 1024 * MiB;
    if (!rawBytes || rawBytes > maxBurstBytes || statvfs(filesDir.c_str(), &disk) != 0) return false;
    uint64_t cpuLimit = 128 * MiB;
    const uint64_t physical = pages > 0 && pageSize > 0 ? uint64_t(pages) * uint64_t(pageSize) : 0;
    if (physical) cpuLimit = std::clamp(physical / 32, 64 * MiB, 256 * MiB);
    cpu = cpuAcquisition ? rawBytes : 0;
    // One frame alone is always admitted when it fits in an eighth of RAM:
    // a 200 MP RAW16 frame (382 MiB) is larger than the queue budget.
    if (!reservedCpu) cpuLimit = std::max(cpuLimit, std::min(cpu, physical / 8));
    // More while the system keeps an eighth of RAM (at least 1 GiB) available
    // after this frame, up to a quarter of RAM reserved: back-to-back 200 MP
    // stills on large-RAM phones instead of a refused press.
    if (cpu + reservedCpu > cpuLimit && physical && cpu + reservedCpu <= physical / 4) {
        const uint64_t available = availableMemory();
        if (available >= cpu + std::max<uint64_t>(1024 * MiB, physical / 8)) cpuLimit = cpu + reservedCpu;
    }
    storage = rawBytes * 2 + 32 * MiB;
    const uint64_t free = uint64_t(disk.f_bavail) * disk.f_frsize;
    return cpu + reservedCpu <= cpuLimit && free >= reservedDisk + storage + 512 * MiB;
}
}  // namespace
std::shared_ptr<void> reserve(const std::string& filesDir, uint64_t rawBytes, bool cpuAcquisition) {
    std::lock_guard<std::mutex> lock(budgetMutex);
    uint64_t storage = 0, cpu = 0;
    if (!admitLocked(filesDir, rawBytes, cpuAcquisition, storage, cpu)) return {};
    auto token = std::shared_ptr<Reservation>(new Reservation{storage, cpu});
    reservedCpu += cpu;
    reservedDisk += storage;
    return token;
}
bool canReserve(const std::string& filesDir, uint64_t rawBytes, bool cpuAcquisition) {
    std::lock_guard<std::mutex> lock(budgetMutex);
    uint64_t storage = 0, cpu = 0;
    return admitLocked(filesDir, rawBytes, cpuAcquisition, storage, cpu);
}
// Frozen pre-v5 head layout, read-only: the 20-value tuning, the resolved
// noise selection and the DNG noise-mode byte (both now unused, discarded).
struct LegacyMultiframeTuning {
    float outputScale = 1.0f;
    std::uint32_t lkIterations = 3;
    float hessianEpsilon, kDetail, kDenoise, dThreshold, dTransition, kStretch, kShrink, flatSigma, detailFloorSigma,
        scaleBandwidthGain, coverageNeffLo, coverageNeffHi, coverageMassLo, coverageMassHi, robustnessT, robustnessS1,
        robustnessS2, motionThreshold;
};
static_assert(sizeof(LegacyMultiframeTuning) == 80, "pre-v5 tuning layout");
void readLegacyDng(Reader& a, encoding::dng::DngCaptureContext& v) {
    std::uint8_t noiseProfileMode = 0;
    a(v.deviceRotationDegrees, v.wallClockUnixMillis, v.utcOffsetMinutes, v.deviceMake, v.deviceModel, v.displayName,
      v.imageDescription, v.baselineExposureEV, noiseProfileMode, v.reconstructedGeometry);
}
void readLegacyJob(Reader& a, CaptureJob& v) {
    LegacyMultiframeTuning t{};
    a(v.frame);
    readLegacyDng(a, v.dng);
    readLegacyDng(a, v.mergedDng);
    a(v.jpeg, v.tone, v.gain, v.filmEnabled, v.jpegRequested, v.multiframe, v.film, t, v.baseFrameMode,
      v.sharpnessScores, v.sharpnessMs);
    // v1 originally stored two calibrated profiles and knee values (120 bytes).
    // Later pre-v5 jobs stored one resolved profile (36 bytes). Both are obsolete;
    // consume only these known layouts, leaving the following fields aligned.
    uint32_t noiseBytes = 0;
    a.bytes(&noiseBytes, sizeof(noiseBytes));
    if (noiseBytes != 36 && noiseBytes != 120) throw std::runtime_error("capture_job_noise_schema_mismatch");
    std::array<uint8_t, 120> noise{};
    a.bytes(noise.data(), noiseBytes);
    a(v.referenceIndex, v.metadata, v.parameters);
    auto& n = v.tuning;
    n.outputScale = t.outputScale;
    n.lkIterations = t.lkIterations;
    n.hessianEpsilon = t.hessianEpsilon;
    n.kDetail = t.kDetail;
    n.kDenoise = t.kDenoise;
    n.dThreshold = t.dThreshold;
    n.dTransition = t.dTransition;
    n.kStretch = t.kStretch;
    n.kShrink = t.kShrink;
    n.flatSigma = t.flatSigma;
    n.detailFloorSigma = t.detailFloorSigma;
    n.scaleBandwidthGain = t.scaleBandwidthGain;
    n.coverageNeffLo = t.coverageNeffLo;
    n.coverageNeffHi = t.coverageNeffHi;
    n.coverageMassLo = t.coverageMassLo;
    n.coverageMassHi = t.coverageMassHi;
    n.robustnessT = t.robustnessT;
    n.robustnessS1 = t.robustnessS1;
    n.robustnessS2 = t.robustnessS2;
    n.motionThreshold = t.motionThreshold;
    (void)noise;  // multiframe now always fits noise from the burst
}
// Journal slots of the removed second denoiser: still written (zeros) and
// read (discarded) so the on-disk layout and versions stay unchanged.
struct RetiredDenoise {
    int rawMode = 0;
    float rawStrength = 1.0f, rawLuma = 1.0f, rawChroma = 1.0f;
    int yuvMode = 0;
    float yuvStrengthY = 1.0f, yuvStrengthC = 1.0f;
};
namespace {
void writeHeader(Writer& w, CaptureJob& job) {
    RetiredDenoise retired{};
    fields(w, job);
    w(job.dng.processingRecipe, job.dng.resolvedRecipe, job.dng.sourceRole, job.mergedDng.processingRecipe,
      job.mergedDng.resolvedRecipe, job.mergedDng.sourceRole, job.jpeg.develop.fccEdgeSigma,
      job.jpeg.develop.fccChromaBound, job.jpeg.develop.defringeStrength, job.jpeg.develop.defringeEdgeThreshold,
      job.jpeg.develop.defringeLumaFloor, job.jpeg.develop.denoiseStrength, job.jpeg.develop.denoiseDetail,
      job.jpeg.develop.denoiseForceY, job.jpeg.develop.denoiseMaxScale, retired.rawMode, retired.rawStrength,
      retired.rawLuma, retired.rawChroma, retired.yuvMode, retired.yuvStrengthY, retired.yuvStrengthC,
      job.jpeg.output.ultraHdr, job.jpeg.develop.highlightReconstructionMethod, job.jpeg.develop.highlightThreshold,
      job.jpeg.develop.highlightCompression, job.jpeg.develop.multiframeChromaDenoise, job.dng.compression,
      job.mergedDng.compression);
    w(job.dng.deviceDisplayModel, job.mergedDng.deviceDisplayModel);
    w(job.jpeg.develop.captureSharpenIterations);
    const auto& context = job.frame.metadata.cameraContext
                              ? job.frame.metadata.cameraContext
                              : (job.metadata.empty() ? nullptr : job.metadata.front().cameraContext);
    auto distortion = context ? context->profileDistortion : std::nullopt;
    w(distortion);
    // As a string: one length-prefixed block instead of a prefix per byte.
    std::string dcp;
    if (context && context->dcpProfile) dcp.assign(context->dcpProfile->bytes.begin(), context->dcpProfile->bytes.end());
    w(dcp);
    uint32_t mirror = context ? context->profileMirror : 0u;
    w(mirror);
    w(job.dng.gps);
}
// The context fields predate the lens profile ones; put the job's back on every frame.
void attachLensProfile(CaptureJob& job, const std::optional<geometry::LensDistortionModel>& distortion,
                       const color::DcpProfilePtr& dcp, uint32_t mirror) {
    if (!distortion && !dcp && !mirror) return;
    const auto attach = [&](metadata::CameraContextMetadataPtr& context) {
        if (!context) return;
        auto copy = std::make_shared<metadata::CameraContextMetadata>(*context);
        copy->profileDistortion = distortion;
        copy->dcpProfile = dcp;
        copy->profileMirror = mirror;
        context = std::move(copy);
    };
    attach(job.frame.metadata.cameraContext);
    for (auto& m : job.metadata) attach(m.cameraContext);
}
}  // namespace

AcquiredRawJournal::AcquiredRawJournal(const std::string& filesDir, uint64_t frameBytes, uint32_t frames)
    : bytes_(frameBytes), expected_(frames) {
    if (!bytes_ || bytes_ > 1024 * MiB || frames < 2 || frames > 30)
        throw std::runtime_error("capture_job_acquisition_geometry_invalid");
    const auto directory = std::filesystem::path(filesDir) / "still_jobs";
    std::filesystem::create_directories(directory);
    std::lock_guard<std::mutex> lock(acquisitionMutex);
    // Process death releases flock. Remove only abandoned, uncommitted inputs;
    // active journals keep their lock until committed or discarded.
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const auto name = entry.path().filename().string();
        if (name.size() != 21 || name.compare(0, 11, ".acquiring-") != 0 ||
            name.compare(name.size() - 4, 4, ".tmp") != 0)
            continue;
        support::UniqueFd stale(open(entry.path().c_str(), O_RDWR | O_CLOEXEC));
        if (stale.valid() && flock(stale.get(), LOCK_EX | LOCK_NB) == 0) {
            std::error_code ignored;
            std::filesystem::remove(entry.path(), ignored);
        }
    }
    reservation_ = reserve(filesDir, bytes_ * frames, false);
    if (!reservation_) throw std::runtime_error("capture_job_acquisition_budget_exceeded frames=" +
                                               std::to_string(frames) + " rawBytes=" + std::to_string(bytes_ * frames));
    auto name = (directory / ".acquiring-XXXXXX.tmp").string();
    fd_.reset(mkstemps(name.data(), 4));
    if (!fd_.valid()) throw std::runtime_error("capture_job_acquisition_create_failed");
    if (flock(fd_.get(), LOCK_EX | LOCK_NB) != 0 || ftruncate(fd_.get(), acquisitionPrefixBytes) != 0) {
        unlink(name.c_str());
        throw std::runtime_error("capture_job_acquisition_create_failed");
    }
    path_ = std::move(name);
}
AcquiredRawJournal::~AcquiredRawJournal() {
    if (!path_.empty()) unlink(path_.c_str());
}
void AcquiredRawJournal::append(const uint8_t* pixels, size_t size) {
    uint32_t index = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (path_.empty() || count_ >= expected_ || !pixels || size != bytes_)
            throw std::runtime_error("capture_job_acquisition_frame_invalid");
        index = count_;
    }
    size_t done = 0;
    while (done < bytes_) {
        const auto n =
            pwrite(fd_.get(), pixels + done, bytes_ - done, acquisitionPrefixBytes + index * bytes_ + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("capture_job_acquisition_write_failed");
        done += size_t(n);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++count_;
}
void AcquiredRawJournal::commit(const std::string& path, CaptureJob& job) {
    if (path_.empty() || !job.multiframe || payloadSize(job) != bytes_ || count_ != expected_ ||
        job.metadata.size() != count_)
        throw std::runtime_error("capture_job_acquisition_incomplete");
    const auto directory = std::filesystem::path(path).parent_path();
    if (directory != std::filesystem::path(path_).parent_path())
        throw std::runtime_error("capture_job_acquisition_directory_mismatch");
    uint64_t headerOffset = acquisitionPrefixBytes + bytes_ * count_;
    if (std::filesystem::file_size(path_) != headerOffset)
        throw std::runtime_error("capture_job_acquisition_extent_invalid");
    std::fstream stream(path_, std::ios::binary | std::ios::in | std::ios::out);
    Writer w{stream};
    stream.seekp(std::streamoff(headerOffset));
    writeHeader(w, job);
    auto end = footer;
    w(end);
    stream.seekp(0);
    auto version = acquisitionMagic;
    w(version, headerOffset);
    stream.flush();
    if (!stream) throw std::runtime_error("capture_job_flush_failed");
    stream.close();
    syncFile(path_);
    std::filesystem::rename(path_, path);
    path_.clear();  // the committed journal now owns the file, even if directory fsync fails
    fd_.reset();
    syncFile(directory.string(), true);
}

namespace {
void save(const std::string& path, CaptureJob& job, const std::function<std::vector<uint8_t>(size_t)>& readFrame,
          const std::function<void(size_t, std::vector<uint8_t>&)>* fillFrame, std::vector<uint8_t>* buffer,
          bool overlapWrites = false, const FrameSlotFill* fillSlot = nullptr);

// Journal payload with the read of frame i+1 overlapping the write of frame i: two slots, one being filled by the
// caller's thread while the writer thread stores the other. A slot goes back to the reader only once it is written.
void writeFramesOverlapped(std::ostream& stream, size_t count, uint64_t frameBytes, const FrameSlotFill& fillSlot) {
    std::array<const uint8_t*, 2> slots{};
    std::mutex mutex;
    std::condition_variable changed;
    int ready = -1;  // the buffer handed to the writer, -1 once it is stored
    bool finished = false;
    std::exception_ptr writeError;
    std::thread writer([&] {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return ready >= 0 || finished; });
            if (ready < 0) return;
            const uint8_t* pixels = slots[static_cast<size_t>(ready)];
            lock.unlock();
            std::exception_ptr error;
            try {
                stream.write(reinterpret_cast<const char*>(pixels), std::streamsize(frameBytes));
                if (!stream) throw std::runtime_error("capture_job_write_failed");
            } catch (...) {
                error = std::current_exception();
            }
            lock.lock();
            ready = -1;
            if (error) writeError = error;
            changed.notify_all();
            if (error) return;
        }
    });
    struct Join {  // also on a read failure: the writer finishes its frame before the stream goes away
        std::thread& thread;
        std::mutex& mutex;
        std::condition_variable& changed;
        bool& finished;
        ~Join() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                finished = true;
            }
            changed.notify_all();
            thread.join();
        }
    };
    {
        Join join{writer, mutex, changed, finished};
        for (size_t i = 0; i < count; ++i) {
            slots[i & 1u] = fillSlot(i, static_cast<unsigned>(i & 1u));
            if (!slots[i & 1u]) throw std::runtime_error("capture_job_raw_size");
            std::unique_lock<std::mutex> lock(mutex);
            changed.wait(lock, [&] { return ready < 0; });
            if (writeError) break;
            ready = static_cast<int>(i & 1u);
            changed.notify_all();
        }
        std::unique_lock<std::mutex> lock(mutex);
        changed.wait(lock, [&] { return ready < 0; });
    }
    if (writeError) std::rethrow_exception(writeError);
}
}  // namespace
void save(const std::string& path, CaptureJob& job,
          const std::function<void(size_t, std::vector<uint8_t>&)>& fillFrame) {
    std::vector<uint8_t> buffer;
    save(path, job, std::function<std::vector<uint8_t>(size_t)>{}, &fillFrame, &buffer);
}
void saveOverlapped(const std::string& path, CaptureJob& job,
                    const std::function<void(size_t, std::vector<uint8_t>&)>& fillFrame) {
    save(path, job, std::function<std::vector<uint8_t>(size_t)>{}, &fillFrame, nullptr, true);
}
void saveOverlappedSlots(const std::string& path, CaptureJob& job, const FrameSlotFill& fillSlot) {
    save(path, job, std::function<std::vector<uint8_t>(size_t)>{}, nullptr, nullptr, true, &fillSlot);
}
void save(const std::string& path, CaptureJob& job, const std::function<std::vector<uint8_t>(size_t)>& readFrame) {
    save(path, job, readFrame, nullptr, nullptr);
}
namespace {
void save(const std::string& path, CaptureJob& job, const std::function<std::vector<uint8_t>(size_t)>& readFrame,
          const std::function<void(size_t, std::vector<uint8_t>&)>* fillFrame, std::vector<uint8_t>* buffer,
          bool overlapWrites, const FrameSlotFill* fillSlot) {
    const uint64_t n = payloadSize(job);
    const auto dir = std::filesystem::path(path).parent_path();
    std::filesystem::create_directories(dir);
    const auto temporary = path + ".tmp";
    try {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        Writer w{stream};
        auto version = magic;
        w(version);
        writeHeader(w, job);
        const size_t count = job.multiframe ? job.metadata.size() : 1;
        if (overlapWrites && fillSlot) {
            writeFramesOverlapped(stream, count, n, *fillSlot);
        } else if (overlapWrites && fillFrame) {
            // The caller fills vectors: two of them stand for the slots.
            std::array<std::vector<uint8_t>, 2> buffers;
            writeFramesOverlapped(stream, count, n, [&](size_t i, unsigned slot) -> const uint8_t* {
                auto& pixels = buffers[slot];
                (*fillFrame)(i, pixels);
                return pixels.size() == n ? pixels.data() : nullptr;
            });
        }
        for (size_t i = 0; i < count && !overlapWrites; ++i) {
            if (fillFrame) {
                buffer->resize(n);
                (*fillFrame)(i, *buffer);
                w.bytes(buffer->data(), n);
            } else if (readFrame) {
                auto raw = readFrame(i);
                if (raw.size() != n) throw std::runtime_error("capture_job_raw_size");
                w.bytes(raw.data(), raw.size());
            } else {
                if (job.frame.raw16.size() != n) throw std::runtime_error("capture_job_raw_size");
                w.bytes(job.frame.raw16.data(), n);
            }
        }
        auto end = footer;
        w(end);
        stream.flush();
        if (!stream) throw std::runtime_error("capture_job_flush_failed");
        stream.close();
        syncFile(temporary);
        std::filesystem::rename(temporary, path);
        syncFile(dir.string(), true);
    } catch (...) {
        std::error_code ec;
        std::filesystem::remove(temporary, ec);
        throw;
    }
}
}  // namespace
namespace {
CaptureJob loadImpl(const std::string& path,
                    const std::function<void(CaptureJob&, size_t, const std::vector<uint8_t>&)>& consume,
                    uint64_t* framesOffset);
}  // namespace
CaptureJob load(const std::string& path,
                const std::function<void(CaptureJob&, size_t, const std::vector<uint8_t>&)>& consume) {
    return loadImpl(path, consume, nullptr);
}
CaptureJob loadHeader(const std::string& path, uint64_t& framesOffset) { return loadImpl(path, {}, &framesOffset); }
std::function<void(std::size_t, std::vector<uint8_t>&)> journalFrameReader(const std::string& path) {
    struct State {
        std::string path;
        std::mutex mutex;
        std::ifstream file;
        uint64_t offset = 0, bytes = 0;
        std::size_t frames = 0;
        bool opened = false;
    };
    auto state = std::make_shared<State>();
    state->path = path;
    return [state](std::size_t i, std::vector<uint8_t>& pixels) {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->opened) {
            const auto header = loadHeader(state->path, state->offset);
            state->bytes = uint64_t(header.frame.width) * header.frame.height * sizeof(uint16_t);
            state->frames = header.multiframe ? header.metadata.size() : 1;
            state->file.open(state->path, std::ios::binary);
            if (!state->file) throw std::runtime_error("capture_job_open_failed");
            state->opened = true;
        }
        if (i >= state->frames) throw std::out_of_range("capture_job_frame_index");
        pixels.resize(static_cast<std::size_t>(state->bytes));
        state->file.seekg(std::streamoff(state->offset + i * state->bytes));
        state->file.read(reinterpret_cast<char*>(pixels.data()), std::streamsize(state->bytes));
        if (!state->file) throw std::runtime_error("capture_job_frame_read_failed");
    };
}
namespace {
CaptureJob loadImpl(const std::string& path,
                    const std::function<void(CaptureJob&, size_t, const std::vector<uint8_t>&)>& consume,
                    uint64_t* framesOffset) {
    std::ifstream stream(path, std::ios::binary);
    Reader r{stream};
    RetiredDenoise retired{};
    uint64_t version = 0;
    r(version);
    const bool acquisition = version == acquisitionMagic || version == acquisitionMagicV18 || version == acquisitionMagicV16 ||
                             version == acquisitionMagicV14 || version == acquisitionMagicV12 ||
                             version == acquisitionMagicV10;
    const bool hasGps = version == magic || version == acquisitionMagic;
    const bool hasMirror = hasGps || version == magicV17 || version == acquisitionMagicV18;
    const bool hasDcp = hasMirror || version == magicV15 || version == acquisitionMagicV16;
    const bool hasDistortion = hasDcp || version == magicV13 || version == acquisitionMagicV14;
    const bool hasSharpening = hasDistortion || version == magicV11 || version == acquisitionMagicV12;
    const bool hasDisplayModel = hasSharpening || version == magicV9 || version == acquisitionMagicV10;
    if (!hasDisplayModel && version != magicV8 && version != magicV7 &&
        version != magicV6 && version != magicV5 && version != magicV4 && version != magicV3 && version != magicV2 &&
        version != legacyMagic)
        throw std::runtime_error("capture_job_version_unsupported");
    uint64_t headerOffset = 0;
    if (acquisition) {
        r(headerOffset);
        const auto extent = std::filesystem::file_size(path);
        if (headerOffset < acquisitionPrefixBytes || headerOffset >= extent)
            throw std::runtime_error("capture_job_acquisition_offset_invalid");
        stream.seekg(std::streamoff(headerOffset));
    }
    CaptureJob job;
    if (hasDisplayModel || version == magicV8 || version == magicV7 ||
        version == magicV6 || version == magicV5) {
        fields(r, job);
        // Same order as save().
        r(job.dng.processingRecipe, job.dng.resolvedRecipe, job.dng.sourceRole, job.mergedDng.processingRecipe,
          job.mergedDng.resolvedRecipe, job.mergedDng.sourceRole, job.jpeg.develop.fccEdgeSigma,
          job.jpeg.develop.fccChromaBound, job.jpeg.develop.defringeStrength, job.jpeg.develop.defringeEdgeThreshold,
          job.jpeg.develop.defringeLumaFloor, job.jpeg.develop.denoiseStrength, job.jpeg.develop.denoiseDetail,
          job.jpeg.develop.denoiseForceY, job.jpeg.develop.denoiseMaxScale, retired.rawMode,
          retired.rawStrength, retired.rawLuma, retired.rawChroma, retired.yuvMode, retired.yuvStrengthY,
          retired.yuvStrengthC);
        if (hasDisplayModel || version == magicV8 || version == magicV7 ||
            version == magicV6)
            r(job.jpeg.output.ultraHdr, job.jpeg.develop.highlightReconstructionMethod,
              job.jpeg.develop.highlightThreshold, job.jpeg.develop.highlightCompression);
        if (hasDisplayModel || version == magicV8 || version == magicV7)
            r(job.jpeg.develop.multiframeChromaDenoise);
        if (hasDisplayModel || version == magicV8)
            r(job.dng.compression, job.mergedDng.compression);
        if (hasDisplayModel)
            r(job.dng.deviceDisplayModel, job.mergedDng.deviceDisplayModel);
        if (hasSharpening)
            r(job.jpeg.develop.captureSharpenIterations);
        if (hasDistortion) {
            std::optional<geometry::LensDistortionModel> distortion;
            r(distortion);
            std::string dcpBytes;
            if (hasDcp) r(dcpBytes);
            color::DcpProfilePtr dcp;
            // Saved from a parsed profile, so this parses; if not, the context's
            // calibration still renders and the DNG falls back to plain matrices.
            if (!dcpBytes.empty())
                if (auto parsed = color::parseDcp(std::vector<uint8_t>(dcpBytes.begin(), dcpBytes.end())))
                    dcp = std::make_shared<const color::DcpProfile>(std::move(*parsed));
            uint32_t mirror = 0;
            if (hasMirror) r(mirror);
            attachLensProfile(job, distortion, dcp, mirror & geometry::kLensMirrorMask);
        }
        if (hasGps) {
            std::optional<tinydng_gps> gps;
            r(gps);
            job.dng.gps = gps ? metadata::sanitizeGps(*gps) : std::nullopt;
            job.mergedDng.gps = job.dng.gps;
            job.jpeg.output.gps = job.dng.gps;
        }
    } else {
        readLegacyJob(r, job);
        if (version == magicV4 || version == magicV3 || version == magicV2)
            r(job.dng.processingRecipe, job.dng.resolvedRecipe, job.dng.sourceRole, job.mergedDng.processingRecipe,
              job.mergedDng.resolvedRecipe, job.mergedDng.sourceRole, job.jpeg.develop.fccEdgeSigma,
              job.jpeg.develop.fccChromaBound, job.jpeg.develop.defringeStrength,
              job.jpeg.develop.defringeEdgeThreshold, job.jpeg.develop.defringeLumaFloor);
        // v4 save() wrote force/max-scale between the wavelet pair and the
        // retired denoise block; read in that order (the old reader read them last).
        if (version == magicV4)
            r(job.jpeg.develop.denoiseStrength, job.jpeg.develop.denoiseDetail, job.jpeg.develop.denoiseForceY,
              job.jpeg.develop.denoiseMaxScale);
        else if (version == magicV3)
            r(job.jpeg.develop.denoiseStrength, job.jpeg.develop.denoiseDetail);
        if (version == magicV4 || version == magicV3)
            r(retired.rawMode, retired.rawStrength, retired.rawLuma, retired.rawChroma, retired.yuvMode,
              retired.yuvStrengthY, retired.yuvStrengthC);
        if (version == legacyMagic && job.multiframe) {
            job.dng.sourceRole = "base";
            job.mergedDng.sourceRole = "merged";
        }
    }
    const auto n = payloadSize(job);
    const size_t count = job.multiframe ? job.metadata.size() : 1;
    // Validate file extent before allocating or uploading anything.
    const auto metadataEnd = stream.tellg();
    const auto pos = acquisition ? std::streampos(acquisitionPrefixBytes) : metadataEnd;
    const auto footerPos = acquisition ? metadataEnd : pos + std::streamoff(count * n);
    stream.seekg(0, std::ios::end);
    const auto end = stream.tellg();
    if (metadataEnd < 0 || footerPos < 0 || end - footerPos != std::streamoff(sizeof(uint32_t) + sizeof(uint64_t)) ||
        (acquisition &&
         (headerOffset != acquisitionPrefixBytes + count * n || metadataEnd <= std::streampos(headerOffset))))
        throw std::runtime_error("capture_job_extent_invalid");
    stream.seekg(pos);
    if (framesOffset) {
        *framesOffset = uint64_t(pos);
        stream.seekg(footerPos);
        uint64_t marker = 0;
        r(marker);
        if (marker != footer) throw std::runtime_error("capture_job_commit_invalid");
        job.dng.appLensShadingCorrection = job.jpeg.develop.lensShadingCorrectionEnabled;
        job.dng.appDistortionCorrection = job.jpeg.develop.distortionCorrectionEnabled;
        job.mergedDng.appLensShadingCorrection = job.jpeg.develop.lensShadingCorrectionEnabled;
        job.mergedDng.appDistortionCorrection = job.jpeg.develop.distortionCorrectionEnabled;
        return job;
    }
    std::vector<uint8_t> raw(n);
    for (size_t i = 0; i < count; ++i) {
        r.bytes(raw.data(), n);
        if (consume) consume(job, i, raw);
    }
    if (!consume && !job.multiframe) job.frame.raw16 = std::move(raw);
    stream.seekg(footerPos);
    uint64_t marker = 0;
    r(marker);
    if (marker != footer) throw std::runtime_error("capture_job_commit_invalid");
    // Not persisted: the DNG shading decision follows the job's develop setting.
    job.dng.appLensShadingCorrection = job.jpeg.develop.lensShadingCorrectionEnabled;
    job.dng.appDistortionCorrection = job.jpeg.develop.distortionCorrectionEnabled;
    job.mergedDng.appLensShadingCorrection = job.jpeg.develop.lensShadingCorrectionEnabled;
    job.mergedDng.appDistortionCorrection = job.jpeg.develop.distortionCorrectionEnabled;
    return job;
}
}  // namespace
}  // namespace rawrcam::capture::persistence
