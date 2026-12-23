#include "RawFrameIngress.h"

#include <android/log.h>
#include <unistd.h>

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "imaging/FrameLimits.h"
#include "imaging/Raw16CpuSnapshot.h"
#ifdef __ANDROID__
#include <poll.h>

#include <chrono>

#include "imaging/LoficGrab.h"
#include "imaging/RawPixelSource.h"
#include "video/RawVideoWriter.h"
#endif

namespace rawrcam::imaging {
namespace {
constexpr const char* kTag = "RawrCamNative";
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)

#ifdef __ANDROID__
bool isAcquireFenceReady(int fenceFd) {
    if (fenceFd < 0) return true;
    pollfd fence{fenceFd, POLLIN, 0};
    return poll(&fence, 1, 0) == 1 && fence.revents == POLLIN;
}

// The reader still owns the producer fence. A successful lock must be unlocked
// before the frame goes downstream, even if the mapping has no address.
class LoficCpuRead final {
   public:
    LoficCpuRead(AHardwareBuffer* buffer, int fenceFd) {
        const int fence = fenceFd >= 0 ? dup(fenceFd) : -1;
        if (fenceFd >= 0 && fence < 0) return;
        void* address = nullptr;
        if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, fence, nullptr, &address) != 0) return;
        buffer_ = buffer;
        data_ = static_cast<const uint8_t*>(address);
    }
    ~LoficCpuRead() {
        if (buffer_) AHardwareBuffer_unlock(buffer_, nullptr);
    }
    LoficCpuRead(const LoficCpuRead&) = delete;
    LoficCpuRead& operator=(const LoficCpuRead&) = delete;

    const uint8_t* data() const { return data_; }

   private:
    AHardwareBuffer* buffer_ = nullptr;
    const uint8_t* data_ = nullptr;
};
#endif
}  // namespace

RawFrameIngress::RawFrameIngress(FrameCallback frameCallback, Diagnostic diagnostic, Diagnostic pipelineAudit)
    : frameCallback_(std::move(frameCallback)),
      diagnostic_(std::move(diagnostic)),
      pipelineAudit_(std::move(pipelineAudit)) {}

RawFrameIngress::~RawFrameIngress() { destroy(); }

ANativeWindow* RawFrameIngress::create(uint64_t generation, uint32_t width, uint32_t height,
                                       geometry::RawPixelFormat format, uint64_t ahbUsage, uint32_t maxImages) {
    destroy();
    std::unique_lock<std::mutex> lock(drainMutex_);
    generation_ = generation;
    usage_ = ahbUsage;
    maxImages_ = maxImages ? maxImages : uint32_t(kRawReaderMaxImages);
    imageDescriptionLogged_ = false;
    auditImageCount_ = 0;
    readerStats_ = {};
    loficMeterStats_ = {};
    acquiredCount_ = releasedCount_ = slotLimitHits_ = 0;

    const int32_t imageFormat = format == geometry::RawPixelFormat::Raw10 ? AIMAGE_FORMAT_RAW10 : AIMAGE_FORMAT_RAW16;
    const media_status_t status = AImageReader_newWithUsage(static_cast<int32_t>(width), static_cast<int32_t>(height),
                                                            imageFormat, ahbUsage, int32_t(maxImages_), &reader_);
    if (status != AMEDIA_OK || !reader_) {
        std::ostringstream oss;
        oss << "AImageReader_newWithUsage " << geometry::rawPixelFormatName(format) << " failed status=" << status
            << " requestedUsage=0x" << std::hex << ahbUsage;
        throw std::runtime_error(oss.str());
    }

    lock.unlock();
    AImageReader_ImageListener listener{};
    listener.context = this;
    listener.onImageAvailable = &RawFrameIngress::imageAvailableThunk;
    if (AImageReader_setImageListener(reader_, &listener) != AMEDIA_OK) {
        destroy();
        throw std::runtime_error("AImageReader_setImageListener failed");
    }

    ANativeWindow* inputWindow = nullptr;
    if (AImageReader_getWindow(reader_, &inputWindow) != AMEDIA_OK || !inputWindow) {
        destroy();
        throw std::runtime_error("AImageReader_getWindow failed");
    }

    std::ostringstream d;
    d << "RAW_READER_CREATED_NATIVE format=AIMAGE_FORMAT_" << geometry::rawPixelFormatName(format) << " dims=" << width
      << "x" << height << " requestedUsage=0x" << std::hex << ahbUsage << std::dec << " maxImages=" << maxImages_;
    LOGI("%s", d.str().c_str());
    if (diagnostic_) diagnostic_(d.str());
    return inputWindow;
}

void RawFrameIngress::destroy() {
    AImageReader* retired = nullptr;
    {
        // Wait for active drains, then prevent callbacks/retries from touching the retiring reader.
        std::lock_guard<std::mutex> lock(drainMutex_);
        retired = std::exchange(reader_, nullptr);
        generation_ = 0;
        imageDescriptionLogged_ = false;
        auditImageCount_ = 0;
    }
    if (!retired) return;
    // Deletion can wait for listener callbacks: never hold their drain mutex here.
    AImageReader_ImageListener listener{};
    AImageReader_setImageListener(retired, &listener);
    AImageReader_delete(retired);
}

void RawFrameIngress::resumeAfterRelease(uint64_t generation) {
    std::lock_guard<std::mutex> lock(drainMutex_);
    if (!reader_ || generation != generation_) return;
    ++releasedCount_;
    const auto before = acquiredCount_;
    drainLocked(reader_);
    LOGI("RAW_READER_RELEASE_DRAIN generation=%llu acquired=%llu released=%llu resumed=%llu slotLimitHits=%llu",
         static_cast<unsigned long long>(generation_), static_cast<unsigned long long>(acquiredCount_),
         static_cast<unsigned long long>(releasedCount_), static_cast<unsigned long long>(acquiredCount_ - before),
         static_cast<unsigned long long>(slotLimitHits_));
}

void RawFrameIngress::imageAvailableThunk(void* context, AImageReader* reader) {
    static_cast<RawFrameIngress*>(context)->onImageAvailable(reader);
}

void RawFrameIngress::onImageAvailable(AImageReader* reader) {
    std::lock_guard<std::mutex> lock(drainMutex_);
    if (!reader_ || reader != reader_) return;
    drainLocked(reader);
}

void RawFrameIngress::drainLocked(AImageReader* reader) {
    // Drain a short burst per callback. A callback is not a promise that a
    // second notification will arrive for an image already queued here.
    for (int drained = 0; drained < static_cast<int>(maxImages_); ++drained) {
        AImage* image = nullptr;
        int fenceFd = -1;
        // Acquire in sensor order. acquireLatestImageAsync silently discards queued
        // frames, so neither recording nor diagnostics can account for those gaps.
        // The downstream bounded queue decides which frame to discard under load.
        const media_status_t status = AImageReader_acquireNextImageAsync(reader, &image, &fenceFd);
        if (status == AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED) {
            ++readerStats_.maxImagesHits;
            ++slotLimitHits_;
        }
        if (status != AMEDIA_OK || !image) return;

        ++acquiredCount_;
        if (!imageDescriptionLogged_) logImageDescription(image);

        int64_t timestamp = 0;
        AHardwareBuffer* ahb = nullptr;
        if (AImage_getTimestamp(image, &timestamp) != AMEDIA_OK || AImage_getHardwareBuffer(image, &ahb) != AMEDIA_OK ||
            !ahb) {
            if (fenceFd >= 0) close(fenceFd);
            AImage_delete(image);
            continue;
        }

        if (auditImageCount_ < 6) {
            ++auditImageCount_;
            int32_t actualWidth = 0;
            int32_t actualHeight = 0;
            int32_t actualFormat = 0;
            int32_t actualPlanes = 0;
            const media_status_t widthStatus = AImage_getWidth(image, &actualWidth);
            const media_status_t heightStatus = AImage_getHeight(image, &actualHeight);
            const media_status_t formatStatus = AImage_getFormat(image, &actualFormat);
            const media_status_t planesStatus = AImage_getNumberOfPlanes(image, &actualPlanes);
            AHardwareBuffer_Desc desc{};
            AHardwareBuffer_describe(ahb, &desc);
            if (pipelineAudit_) {
                pipelineAudit_(
                    "PIPELINE_AIMAGE_ACCEPTED generation=" + std::to_string(generation_) +
                    " timestampNs=" + std::to_string(timestamp) + " widthStatus=" + std::to_string(widthStatus) +
                    " width=" + std::to_string(actualWidth) + " heightStatus=" + std::to_string(heightStatus) +
                    " height=" + std::to_string(actualHeight) + " formatStatus=" + std::to_string(formatStatus) +
                    " format=" + std::to_string(actualFormat) + " planesStatus=" + std::to_string(planesStatus) +
                    " planes=" + std::to_string(actualPlanes) + " ahbWidth=" + std::to_string(desc.width) +
                    " ahbHeight=" + std::to_string(desc.height) + " ahbStridePixels=" + std::to_string(desc.stride) +
                    " ahbFormat=" + std::to_string(desc.format) + " ahbUsage=" + std::to_string(desc.usage));
            }
        }

        recordReaderStats(static_cast<uint64_t>(timestamp));
        // Rawr 17U fork: a LOFIC photo takes its Long here, from every frame in sensor order, not from the CPU
        // upload, which drops frames under load (the debug build's unoptimised unpack kept ~1 Long in 18, so none
        // met the Shorts' timestamps: LOFIC_NO_PAIR, video 49261). Only while a photo waits (LoficGrab::wanted).
#ifdef __ANDROID__  // (the host reader test builds this file with stubs, without LoficGrab)
        const bool tapped = !tapGate_ || tapGate_();  // a parked lens's frames: neither RAW video nor LOFIC
        if (!tapped) {
        } else if (LoficGrab::instance().wanted()) {
            offerLoficLong(image, ahb, fenceFd, timestamp);
        } else if (LoficGrab::instance().active()) {
            sampleLoficPreview(image, ahb, fenceFd, timestamp);
        }
        // Rawr 17U fork: RAW video copies every frame here, in sensor order, before the viewfinder takes it.
        if (tapped && video::RawVideoWriter::instance().active())
            video::RawVideoWriter::instance().offerFrame(image, ahb, fenceFd, timestamp);
        // Rawr 17U fork: RAW video above 30 fps - the viewfinder takes every other frame (debug.rawr.rawvideo.vfskip) (half its GPU and memory work;
        // the camera missed frames while both took 60 fps), the recorder every frame.
        if (tapped && video::RawVideoWriter::instance().active() && video::RawVideoWriter::instance().viewfinderEvery() > 1 &&
            (rawVideoViewfinderSkip_++ % video::RawVideoWriter::instance().viewfinderEvery()) != 0u) {
            if (fenceFd >= 0) close(fenceFd);
            AImage_delete(image);
            continue;
        }
#endif
        if (frameCallback_) {
            frameCallback_(AcquiredRawFrame{image, ahb, fenceFd, static_cast<uint64_t>(timestamp), generation_});
        } else {
            if (fenceFd >= 0) close(fenceFd);
            AImage_delete(image);
        }
    }
}

#ifdef __ANDROID__
void RawFrameIngress::offerLoficLong(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs) {
    int32_t width = 0, height = 0;
    if (AImage_getWidth(image, &width) != AMEDIA_OK || AImage_getHeight(image, &height) != AMEDIA_OK || width <= 0 ||
        height <= 0)
        return;
    const LoficCpuRead mapped(ahb, fenceFd);
    const auto* base = mapped.data();
    if (!base) return;
    // The Long is packed RAW14, its rows back to back (7 bytes per 4 pixels), whatever the plane's row stride.
    const size_t rowBytes = size_t(width) / 4u * 7u;
    const uint32_t rows = filledRows(base, rowBytes, uint32_t(height));
    if (timestampNs >= 0) {
        LoficGrab::instance().offerLong(timestampNs, base, uint32_t(width), rows);
    } else {
        // Sampling only (timestampNs < 0): 3072 rows with the root module, 2304 without it.
        LoficGrab::instance().noteRows(rows);
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "LOFIC_LONG_ROWS filled=%u of %d (ingress)", rows, height);
    }
}

void RawFrameIngress::sampleLoficPreview(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs) {
    const uint32_t tick = loficRowsCounter_++;
    const bool checkRows = (tick % 90u) == 0u;
    auto& meter = loficMeterStats_;
    if (!LoficGrab::instance().liveMeterWanted()) {
        if (meter.attempted != 0u) meter = {};
        if (checkRows) sampleLoficLong(image, ahb, fenceFd, timestampNs, true, false);
        return;
    }

    ++meter.attempted;
    const bool scheduled = (tick % 6u) == 0u;
    if (!scheduled && !isAcquireFenceReady(fenceFd)) {
        ++meter.fenceSkipped;
    } else {
        // Wait on scheduled samples as before. An intervening frame can be
        // mapped without a fence once the borrowed producer fence is signaled.
        const auto start = std::chrono::steady_clock::now();
        if (sampleLoficLong(image, ahb, scheduled ? fenceFd : -1, timestampNs, checkRows, true)) {
            ++meter.sampled;
            meter.sampleNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count();
        }
    }

    if (meter.attempted == 120u) {
        const double meanUs = meter.sampled ? double(meter.sampleNs) / (1000.0 * meter.sampled) : 0.0;
        LOGI("LOFIC_LONG_METER attempted=%u sampled=%u fenceSkipped=%u failed=%u meanSampleUs=%.1f", meter.attempted,
             meter.sampled, meter.fenceSkipped, meter.attempted - meter.sampled - meter.fenceSkipped, meanUs);
        meter = {};
    }
}

bool RawFrameIngress::sampleLoficLong(AImage* image, AHardwareBuffer* ahb, int fenceFd, int64_t timestampNs,
                                     bool checkRows, bool checkMeter) {
    int32_t width = 0, height = 0;
    if (AImage_getWidth(image, &width) != AMEDIA_OK || AImage_getHeight(image, &height) != AMEDIA_OK || width < 4 ||
        width % 4 != 0 || height <= 0)
        return false;
    const LoficCpuRead mapped(ahb, fenceFd);
    const auto* base = mapped.data();
    if (!base) return false;
    const size_t rowBytes = size_t(width) / 4u * 7u;
    uint32_t rows = LoficGrab::instance().lastRows();
    if (checkRows || rows == 0u) {
        rows = filledRows(base, rowBytes, uint32_t(height));
        LoficGrab::instance().noteRows(rows);
        if (checkRows)
            __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "LOFIC_LONG_ROWS filled=%u of %d (ingress)", rows,
                                height);
    }
    const uint32_t sampleRows = std::min(rows, uint32_t(height));
    if (!checkMeter || sampleRows < 16u || timestampNs <= 0) return false;
    LoficGrab::instance().sampleLiveMeter(timestampNs, base, uint32_t(width), sampleRows);
    return true;
}
#endif

void RawFrameIngress::recordReaderStats(uint64_t timestampNs) {
    auto& s = readerStats_;
    if (s.lastTimestampNs != 0 && timestampNs > s.lastTimestampNs && s.count < s.intervalsNs.size())
        s.intervalsNs[s.count++] = timestampNs - s.lastTimestampNs;
    s.lastTimestampNs = timestampNs;
    if (s.count < s.intervalsNs.size()) return;
    // A sensor interval over 1.5x the window's shortest is a frame the camera dropped.
    const uint64_t shortest = *std::min_element(s.intervalsNs.begin(), s.intervalsNs.end());
    uint32_t gaps = 0;
    uint64_t longest = 0;
    for (const uint64_t interval : s.intervalsNs) {
        if (interval * 2 > shortest * 3) ++gaps;
        longest = std::max(longest, interval);
    }
    std::ostringstream d;
    d << "RAW_READER_STATS frames=" << s.count << " maxImagesHits=" << s.maxImagesHits << " sensorGaps=" << gaps
      << " frameMs=" << shortest / 1'000'000.0 << " longestMs=" << longest / 1'000'000.0;
    LOGI("%s", d.str().c_str());
    s.count = 0;
    s.maxImagesHits = 0;
}

void RawFrameIngress::logImageDescription(AImage* image) {
    int32_t format = 0;
    int32_t width = 0;
    int32_t height = 0;
    int32_t planes = 0;
    const media_status_t formatStatus = AImage_getFormat(image, &format);
    const media_status_t widthStatus = AImage_getWidth(image, &width);
    const media_status_t heightStatus = AImage_getHeight(image, &height);
    const media_status_t planesStatus = AImage_getNumberOfPlanes(image, &planes);

    std::ostringstream d;
    d << "RAW_AIMAGE_DESCRIPTION formatStatus=" << formatStatus << " format=" << format << " formatHex=0x" << std::hex
      << static_cast<uint32_t>(format) << std::dec
      << " isRAW16=" << ((formatStatus == AMEDIA_OK && format == AIMAGE_FORMAT_RAW16) ? "yes" : "no")
      << " widthStatus=" << widthStatus << " width=" << width << " heightStatus=" << heightStatus
      << " height=" << height << " planesStatus=" << planesStatus << " planes=" << planes;
    LOGI("%s", d.str().c_str());
    if (diagnostic_) diagnostic_(d.str());

    AHardwareBuffer* buffer = nullptr;
    // The reader's own usage decides: the buffers it hands out carry extra usage bits (0x20103) that claim CPU read.
    const bool readerCpuReadable = (usage_ & AHARDWAREBUFFER_USAGE_CPU_READ_MASK) != 0;
    if (planesStatus == AMEDIA_OK && planes > 0 &&
        (!readerCpuReadable || AImage_getHardwareBuffer(image, &buffer) != AMEDIA_OK || !bufferCpuReadable(buffer))) {
        // The reader has no CPU read usage: the plane queries would only fail (and log an NDK error per frame).
        const std::string skipped = "RAW_AIMAGE_PLANE skipped=no_cpu_read_usage planes=" + std::to_string(planes);
        LOGI("%s", skipped.c_str());
        if (diagnostic_) diagnostic_(skipped);
    } else if (planesStatus == AMEDIA_OK && planes > 0) {
        for (int32_t i = 0; i < planes; ++i) {
            int32_t rowStride = 0;
            int32_t pixelStride = 0;
            const media_status_t rowStatus = AImage_getPlaneRowStride(image, i, &rowStride);
            const media_status_t pixelStatus = AImage_getPlanePixelStride(image, i, &pixelStride);
            std::ostringstream pd;
            pd << "RAW_AIMAGE_PLANE index=" << i << " rowStrideStatus=" << rowStatus << " rowStrideBytes=" << rowStride
               << " pixelStrideStatus=" << pixelStatus << " pixelStrideBytes=" << pixelStride << " dataPointerRead=NO";
            LOGI("%s", pd.str().c_str());
            if (diagnostic_) diagnostic_(pd.str());
        }
    }
    imageDescriptionLogged_ = true;
}

}  // namespace rawrcam::imaging
