#pragma once

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "imaging/BinnedCorner.h"
#include "imaging/RawPixelSource.h"
#include "imaging/RawSnapshot.h"

namespace rawrcam::imaging {

struct Raw16CpuSnapshotResult {
    bool success = false;
    int gpuAcquireFenceFd = -1;
    int32_t sourceRowStrideBytes = 0;
    int32_t sourcePixelStrideBytes = 0;
    double lockMs = 0.0;
    double copyMs = 0.0;
    double unlockMs = 0.0;
    uint16_t sourceMaximum = 0;  // upper bound of the copied codes, only when measured (see copyCompletedRaw16AhbToMemory)
    std::string error;
};

// False when the buffer has no CPU read usage (vivo full-size readers take only GPU_DATA_BUFFER): the NDK's AImage
// plane queries then lock the buffer, fail and log an error on every call, so callers describe the layout from the
// buffer instead. A null buffer answers true (the queries decide).
[[nodiscard]] inline bool bufferCpuReadable(AHardwareBuffer* ahb) noexcept {
    if (!ahb) return true;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(ahb, &desc);
    return (desc.usage & AHARDWAREBUFFER_USAGE_CPU_READ_MASK) != 0;
}

// Low-level RAW (RAW16 or RAW10, decoded to packed RAW16) ownership transfer used by both the feasibility probe and
// production still snapshotting. The caller owns acquireFenceFd. On success,
// gpuAcquireFenceFd is the CPU-unlock release fence that subsequent Vulkan work
// must wait on (-1 means immediately available). Destination storage must
// already be sized to width * height * sizeof(uint16_t).
Raw16CpuSnapshotResult copyRaw16AhbToPacked(AImage* image, AHardwareBuffer* ahb, int acquireFenceFd, uint32_t width,
                                            uint32_t height, std::vector<uint8_t>& destination) noexcept;

// Worker still copy. The caller must retain the AImage lease throughout the read.
// After preview retirement pass -1; for an unsubmitted camera frame pass its
// acquire fence. Fence ownership remains with the caller. Pass the frame's
// AImage so RAW10 and padded rows are decoded from the image's plane layout.
Raw16CpuSnapshotResult copyCompletedRaw16AhbToPacked(AHardwareBuffer* ahb, uint32_t width, uint32_t height,
                                                     std::vector<uint8_t>& destination, int acquireFenceFd = -1,
                                                     AImage* image = nullptr,
                                                     bool readerCpuReadable = true) noexcept;

// The same into caller-owned storage of destinationBytes (exactly width * height * 2), such as a mapped
// upload buffer, so a frame headed for the GPU is decoded once instead of decoded and copied again.
// readerCpuReadable false (the reader was created without CPU usage; the buffer's own usage bits can still claim it)
// skips the AImage plane queries. measureMaximum fills sourceMaximum (see copyRawToPackedRaw16) while the rows are copied.
Raw16CpuSnapshotResult copyCompletedRaw16AhbToMemory(AHardwareBuffer* ahb, uint32_t width, uint32_t height,
                                                     uint16_t* destination, size_t destinationBytes,
                                                     int acquireFenceFd = -1, AImage* image = nullptr,
                                                     bool measureMaximum = false,
                                                     bool readerCpuReadable = true) noexcept;

// fullSizeBinnedCorner for a RAW10 or RAW16 camera frame the GPU will read in place: the same decision, taking the
// 128 grid samples through a short CPU lock instead of a decoded copy. Also returns the frame's row stride.
// nullopt when the frame cannot be described or locked (the caller falls back to the CPU copy). The frame
// must have no pending acquire fence.
struct SampledFullSizeCheck {
    BinnedCornerCheck check;
    uint32_t rowStrideBytes = 0;
};
[[nodiscard]] std::optional<SampledFullSizeCheck> sampleFullSizeBinnedCorner(
    AImage* image, AHardwareBuffer* ahb, uint32_t width, uint32_t height, uint32_t pixelArrayWidth,
    uint32_t pixelArrayHeight, std::optional<int64_t> seamlessMode, bool readerCpuReadable = true) noexcept;

// RAW_CONTENT_STATS for a completed still snapshot (packed RAW16), logged so
// device logs show whether a dark still had dark sensor data.
[[nodiscard]] std::string stillRawContentStatsLine(const RawSnapshot& snapshot);

// Camera RAW pixel layout of an AImage, from its AHB format (RAW16 or RAW10).
[[nodiscard]] std::optional<RawPixelFormat> rawPixelFormatOf(AImage* image) noexcept;

// Read-only CPU sample of a live camera frame for RAW_CONTENT_STATS. Requires a
// CPU-readable reader; otherwise returns a line describing why it could not
// sample. acquireFenceFd stays owned by the caller.
[[nodiscard]] std::optional<std::array<float, 4>> sampleRawBlackFloor(
    AImage* image, AHardwareBuffer* ahb, int acquireFenceFd, int cfa);

[[nodiscard]] std::string sampleRawContentStats(AImage* image, AHardwareBuffer* ahb, int acquireFenceFd,
                                                const RawContentStatsInput& input);

}  // namespace rawrcam::imaging
