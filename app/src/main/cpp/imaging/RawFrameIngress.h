#pragma once

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "geometry/RawGeometry.h"

namespace rawrcam::imaging {

struct AcquiredRawFrame {
    AImage* image = nullptr;
    AHardwareBuffer* ahb = nullptr;
    int acquireFenceFd = -1;
    uint64_t timestampNs = 0;
    uint64_t generation = 0;
};

class RawFrameIngress final {
   public:
    using FrameCallback = std::function<void(AcquiredRawFrame)>;
    using Diagnostic = std::function<void(const std::string&)>;

    RawFrameIngress(FrameCallback frameCallback, Diagnostic diagnostic, Diagnostic pipelineAudit);
    ~RawFrameIngress();

    RawFrameIngress(const RawFrameIngress&) = delete;
    RawFrameIngress& operator=(const RawFrameIngress&) = delete;

    // maxImages: images the reader holds; 0 keeps kRawReaderMaxImages (a profile may ask for 2 to 16; below the app's 6 the realtime frame slots can starve the reader, so fewer is for a lens probing the HAL).
    ANativeWindow* create(uint64_t generation, uint32_t width, uint32_t height, geometry::RawPixelFormat format,
                          uint64_t ahbUsage, uint32_t maxImages = 0);
    void destroy();
    // The full-size capture worker calls this after returning an AImage lease.
    // Drain on that worker, serialized with arrival callbacks. A retired generation is a no-op.
    void resumeAfterRelease(uint64_t generation);
    // AHardwareBuffer usage the live reader requested (0 when none).
    [[nodiscard]] uint64_t requestedUsage() const noexcept { return reader_ ? usage_ : 0; }

    // Rawr 17U fork: false for a reader whose frames the viewfinder does not show (a parked lens): RAW video and
    // LOFIC then leave its frames alone. Set once, before frames flow.
    void setTapGate(std::function<bool()> gate) { tapGate_ = std::move(gate); }

   private:
    static void imageAvailableThunk(void* context, AImageReader* reader);
    void onImageAvailable(AImageReader* reader);
    void drainLocked(AImageReader* reader);
    std::mutex drainMutex_;
    uint32_t rawVideoViewfinderSkip_ = 0;  // Rawr 17U fork: RAW video, viewfinder at half rate
    uint64_t acquiredCount_ = 0, releasedCount_ = 0, slotLimitHits_ = 0;
    uint32_t loficRowsCounter_ = 0;  // Rawr 17U fork: samples the LOFIC Long's rows every 90th frame
    void logImageDescription(AImage* image);
    // Logs RAW_READER_STATS every 120 frames: reader starvation and sensor drops.
    // Rawr 17U fork: hands the LOFIC Long of this frame to LoficGrab while a LOFIC photo waits,
    // or sparse-samples it for live LOFIC AE / module row checks.
    void offerLoficLong(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs);
    void sampleLoficPreview(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs);
    bool sampleLoficLong(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs, bool checkRows,
                         bool checkMeter);
    void recordReaderStats(uint64_t timestampNs);

    struct ReaderStats {
        std::array<uint64_t, 120> intervalsNs{};
        uint32_t count = 0;
        uint32_t maxImagesHits = 0;
        uint64_t lastTimestampNs = 0;
    };
    ReaderStats readerStats_;

    struct LoficMeterStats {
        uint32_t attempted = 0;
        uint32_t sampled = 0;
        uint32_t fenceSkipped = 0;
        int64_t sampleNs = 0;
    };
    LoficMeterStats loficMeterStats_;
    FrameCallback frameCallback_;
    std::function<bool()> tapGate_;
    Diagnostic diagnostic_;
    Diagnostic pipelineAudit_;
    AImageReader* reader_ = nullptr;
    uint64_t generation_ = 0;
    uint64_t usage_ = 0;
    uint32_t maxImages_ = 0;
    bool imageDescriptionLogged_ = false;
    uint32_t auditImageCount_ = 0;
};

}  // namespace rawrcam::imaging
