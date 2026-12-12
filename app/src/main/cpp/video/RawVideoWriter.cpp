// Rawr 17U fork: RAW video writer (see RawVideoWriter.h).
#include "video/RawVideoWriter.h"

#include <android/log.h>
#include <fcntl.h>
#include <sys/resource.h>
#ifdef __ANDROID__
#include <android/performance_hint.h>
#include <sys/system_properties.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <new>
#include <sstream>

#include "jni/RawLj92Fast.h"
#include "tiny_dng_ljpeg92_v2.h"
#include "video/RawVideoGpu.h"
#include "vulkan/SharedComputeDevice.h"

namespace rawrcam::video {
namespace {
constexpr const char* kTag = "RawrRawVideo";
// Rawr 17U fork: frames waiting for the encoder/storage, 2 GB by default (was 1 GB, then 48 GPU slots ~830 MB): when
// the storage slows after ~35 GB in a row the queue fills at 100-150 MB/s, so it buys seconds before frames drop.
// debug.rawr.rawvideo.buffermb (256-4096).
constexpr int kQueueBudgetMbDefault = 2048;
constexpr size_t kMaxQueueSlots = 240;
// Rawr 17U fork (Dec 7): the GPU queue's first slots; the rest come while recording (growLoop). All 123 slots of 2 GB
// at the press held the start up by 3.2 s and made Android close background apps (rawstart1).
constexpr int kStartSlots = 24;
// One slot at a time, at low priority and paced: all of them in one go (2 GB the kernel has to clear, sometimes by
// pushing other apps out first) slowed the compression enough to back 70 frames up at 60 fps (rawstart3).
constexpr int kGrowNice = 10;
constexpr int kGrowPaceMs = 40;
constexpr int kMaxWorkers = 8;

// Test tunables (adb shell setprop debug.rawr.rawvideo.workers N / debug.rawr.rawvideo.nice N), read at start.
int intProperty(const char* name, int fallback, int lo, int hi) {
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {0};
    if (__system_property_get(name, value) > 0) return std::clamp(std::atoi(value), lo, hi);
#else
    (void)name;
#endif
    return std::clamp(fallback, lo, hi);
}

// Rows the HAL left empty at the bottom (the >30 fps sensor mode fills 2560 of 3072 rows): the last row with data,
// rounded up to the CFA period. Rows of an image are never all zero (the black level is above 0).
uint32_t keptRowsOf(const uint8_t* src, uint32_t stride, uint32_t rowBytes, uint32_t height) {
    uint32_t y = height;
    while (y > height / 2) {
        const uint8_t* row = src + size_t(y - 1) * stride;
        bool empty = true;
        for (uint32_t i = 0; i < rowBytes && empty; ++i) empty = row[i] == 0;
        if (!empty) break;
        --y;
    }
    return std::min(height, (y + 1) & ~1u);
}
constexpr size_t kInflight = 3;  // frames being compressed at once (tiles of the next start while one finishes)
constexpr size_t kMaxTiles = 64;
constexpr uint32_t kWholeFrame = 0xFFFFFFFFu;  // a job for the whole frame (GPU)
// Compressed frames and records waiting for the storage (its stalls of up to ~0.3 s), apart from the RAW queue.
constexpr size_t kIoBudgetBytes = size_t(256) << 20;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

bool writeAll(int fd, const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (bytes > 0) {
        const ssize_t n = ::write(fd, p, bytes);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n;
        bytes -= size_t(n);
    }
    return true;
}

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i)));
}
template <typename T>
void putRaw(std::vector<uint8_t>& v, const T& x) {
    const auto* p = reinterpret_cast<const uint8_t*>(&x);
    v.insert(v.end(), p, p + sizeof(T));
}

// One row of packed sensor data to 16-bit samples; returns the row's largest sample.
uint16_t unpackRow(const uint8_t* src, uint16_t* dst, uint32_t width, uint32_t bits) {
    if (bits == 10) {
        for (uint32_t x = 0; x + 3 < width; x += 4, src += 5) {
            const uint8_t low = src[4];
            dst[x] = uint16_t((src[0] << 2) | (low & 3));
            dst[x + 1] = uint16_t((src[1] << 2) | ((low >> 2) & 3));
            dst[x + 2] = uint16_t((src[2] << 2) | ((low >> 4) & 3));
            dst[x + 3] = uint16_t((src[3] << 2) | ((low >> 6) & 3));
        }
        return 1023;
    }
    std::memcpy(dst, src, size_t(width) * 2);
    uint16_t mx = 0;
    for (uint32_t x = 0; x < width; ++x) mx = std::max(mx, dst[x]);
    return mx;
}

// Rows per tile: a multiple of 16 that divides the height (DNG tiles), 24 to 64 tiles; else about 16 even-row tiles.
uint32_t tileRowsFor(uint32_t height) {
    uint32_t best = 0;
    for (uint32_t r = 16; r <= height; r += 16) {
        if (height % r) continue;
        const uint32_t tiles = height / r;
        if (tiles >= 24 && tiles <= kMaxTiles) best = r;
    }
    if (best) return best;
    uint32_t r = (height + 15) / 16;
    return r + (r & 1u);
}
}  // namespace

RawVideoWriter& RawVideoWriter::instance() {
    static RawVideoWriter writer;
    return writer;
}

bool RawVideoWriter::start(int fd, const std::string& headerJson, size_t maxFrameBytes, int fps, int imageRows,
                           int imageWidth, int imageX) {
    if (active_.load() || writer_.joinable() || fd < 0 || maxFrameBytes == 0) {
        if (fd >= 0) ::close(fd);
        return false;
    }
    // The GPU encoder first (before the queue's lock: its release takes the GPU lock then the queue's), with the queue's
    // slots as its input buffers: the camera's frames are copied once, straight to where the GPU reads them.
    gpuWanted_ = intProperty("debug.rawr.rawvideo.gpu", 1, 0, 1) == 1;
    const size_t kQueueBudgetBytes =
        size_t(intProperty("debug.rawr.rawvideo.buffermb", kQueueBudgetMbDefault, 256, 4096)) << 20;
    bool gpuOk = false;
    std::string gpuWhy;
    slotsInvalid_.store(false);
    if (gpuWanted_ && imageWidth > 0 && imageRows > 0) {
        const uint32_t rows = uint32_t(imageRows) & ~1u;
        const size_t frameBytes = size_t(imageWidth) * rows * 2;
        const int inputs = int(std::clamp<size_t>(kQueueBudgetBytes / frameBytes, 4, kMaxQueueSlots));
        growTarget_ = inputs;
        std::unique_lock gpuLock(gpuMutex_);
        if (const auto device = vulkan::SharedComputeDevice::instance().get()) {
            gpu_ = std::make_unique<RawVideoGpu>();
            gpuOk = gpu_->init(*device, uint32_t(imageWidth), rows, tileRowsFor(rows), int(kInflight) + 1,
                               std::min(inputs, kStartSlots), gpuWhy, inputs);
            if (!gpuOk) gpu_.reset();
        } else {
            gpuWhy = "no viewfinder device";
        }
        gpuReady_.store(gpuOk, std::memory_order_release);
    }
    {
        std::lock_guard lock(mutex_);
        if (gpuSlots_ || gpuOk) {  // GPU-backed slots last one recording
            slots_.clear();
            slotBytes_ = 0;
            gpuSlots_ = false;
        }
        if (gpuOk) {
            for (int i = 0; i < gpu_->inputCount(); ++i) {
                auto slot = std::make_unique<Slot>();
                slot->mem = gpu_->input(i);
                slot->gpuInput = i;
                slots_.push_back(std::move(slot));
            }
            slotBytes_ = gpu_->inputBytes();
            maxFrameBytes = slotBytes_;
            gpuSlots_ = true;
        }
        free_.clear();
        full_.clear();
        records_.clear();
        jobs_.clear();
        inflight_.clear();
        outFree_.clear();
        for (auto& b : outBuffers_) outFree_.push_back(b.get());
        if (slotBytes_ != maxFrameBytes) slots_.clear();
        slotBytes_ = maxFrameBytes;
        const size_t count = std::clamp<size_t>(kQueueBudgetBytes / maxFrameBytes, 4, kMaxQueueSlots);
        while (!gpuSlots_ && slots_.size() < count) {
            auto slot = std::make_unique<Slot>();
            slot->data.reset(new (std::nothrow) uint8_t[maxFrameBytes]);
            if (!slot->data) break;
            slot->mem = slot->data.get();
            slots_.push_back(std::move(slot));
        }
        if (slots_.size() < 2) {
            ::close(fd);
            return false;
        }
        for (auto& s : slots_) free_.push_back(s.get());
        if (tables_.empty())
            for (size_t i = 0; i < kMaxTiles; ++i) tables_.push_back(std::make_unique<TileTable>());
        for (auto& t : tables_) t->valid = false;
        received_ = written_ = dropped_ = audioBytes_ = rawBytes_ = fileBytes_ = metas_ = 0;
        shadingMaps_ = 0;
        lastShading_.clear();
        encodeMsTotal_ = encodeMsMax_ = encodeMsLast_ = 0;
        maxQueued_ = 0;
        firstTs_ = lastTs_ = 0;
        startedMs_ = nowMs();
        audioRmsDbfs_ = -120.f;
        failure_.clear();
        format_.clear();
        armed_ = false;
        stableIntervals_ = 0;
        lastArrivalNs_ = 0;
        skippedAtStart_ = 0;
        fps_ = fps > 0 ? fps : 30;
        keptRows_ = 0;
        cameraGaps_ = cameraMissed_ = 0;
        copyMsTotal_ = copyMsMax_ = 0;
        copies_ = 0;
        io_.clear();
        ioBytes_ = ioPeakBytes_ = 0;
        writeMsMax_ = writeMBpsMin_ = 0;
        encoded_ = 0;
        verify_.clear();
        workerCount_ = intProperty("debug.rawr.rawvideo.workers", kMaxWorkers, 1, kMaxWorkers);
        workerNice_ = intProperty("debug.rawr.rawvideo.nice", 5, -10, 19);
        vfEvery_ = uint32_t(intProperty("debug.rawr.rawvideo.vfskip", fps_ > 30 ? 2 : 1, 1, 8));
        viewfinderPropertySet_ = intProperty("debug.rawr.rawvideo.vfskip", 0, 0, 8) > 0;
        imageRowsHint_ = imageRows > 0 ? (imageRows & ~1) : 0;
        // A column crop only when it is one (an offset, both multiples of 4: whole RAW10 groups, same CFA phase).
        colX_ = imageX > 0 && imageWidth > 0 ? uint32_t(imageX) & ~3u : 0;
        colWidth_ = colX_ > 0 ? uint32_t(imageWidth) & ~3u : 0;
        gpuTried_ = gpuOk;
        gpuState_ = gpuOk ? "on (frames copied into GPU memory)"
                    : !gpuWanted_ ? "off (debug.rawr.rawvideo.gpu 0)"
                    : gpuWhy.empty() ? "pending" : "pending (" + gpuWhy + ")";
        gpuFrames_ = cpuFrames_ = 0;
        gpuMsTotal_ = gpuMsMax_ = 0;
        workerTids_.clear();
    }
    fd_ = fd;
    std::vector<uint8_t> head = {'R', 'R', 'A', 'W'};
    put32(head, 1);
    put32(head, uint32_t(headerJson.size()));
    if (!writeAll(fd_, head.data(), head.size()) || !writeAll(fd_, headerJson.data(), headerJson.size())) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    fileBytes_ = head.size() + headerJson.size();
    stopping_.store(false);
    workersStop_.store(false);
    for (int i = 0; i < workerCount_; ++i) workers_.emplace_back([this] { workerLoop(); });
    ioStop_.store(false);
    io_thread_ = std::thread([this] { ioLoop(); });
    writer_ = std::thread([this] { writerLoop(); });
#ifdef __ANDROID__
    {
        std::unique_lock lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return int(workerTids_.size()) >= workerCount_; });
        if (APerformanceHintManager* manager = APerformanceHint_getManager()) {
            hint_ = APerformanceHint_createSession(manager, workerTids_.data(), workerTids_.size(),
                                                   int64_t(kInflight) * 1'000'000'000LL / fps_);
        }
    }
#endif
    active_.store(true, std::memory_order_release);
    hintCreated_ = hint_ != nullptr;
    // The viewfinder's device can go while recording (the app leaves): free the GPU objects first, carry on on the CPU.
    vulkan::SharedComputeDevice::instance().setRelease([this] {
        std::unique_lock lock(gpuMutex_);
        gpuReady_.store(false, std::memory_order_release);
        if (gpuSlots_) slotsInvalid_.store(true);  // the queue's memory goes with the device
        if (gpu_) gpu_->destroy();
        gpu_.reset();
        std::lock_guard l(mutex_);
        gpuState_ = "released (viewfinder device gone)";
        if (gpuSlots_ && failure_.empty()) failure_ = "the viewfinder's GPU device went away while recording";
    });
    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "RAW_VIDEO_START slots=%zu (growing to %d) slotMB=%.1f fps=%d workers=%d nice=%d perfHint=%d "
                        "vfEvery=%u rows=%d",
                        slots_.size(), gpuSlots_ ? growTarget_ : int(slots_.size()), double(maxFrameBytes) / 1e6,
                        fps_.load(), workerCount_, workerNice_, hintCreated_ ? 1 : 0, vfEvery_.load(), imageRowsHint_);
    if (gpuSlots_ && int(slots_.size()) < growTarget_) grow_ = std::thread([this] { growLoop(); });
    return true;
}

void RawVideoWriter::offerFrame(AImage* image, AHardwareBuffer* ahb, int acquireFenceFd, int64_t timestampNs) {
    if (!active() || !image || !ahb) return;
    int32_t width = 0, height = 0, format = 0, stride = 0;
    if (AImage_getWidth(image, &width) != AMEDIA_OK || AImage_getHeight(image, &height) != AMEDIA_OK ||
        AImage_getFormat(image, &format) != AMEDIA_OK || AImage_getPlaneRowStride(image, 0, &stride) != AMEDIA_OK ||
        width <= 0 || height <= 0 || stride <= 0)
        return;
    const uint32_t bits = format == AIMAGE_FORMAT_RAW10 ? 10u : format == AIMAGE_FORMAT_RAW16 ? 16u : 0u;
    Slot* slot = nullptr;
    {
        std::lock_guard lock(mutex_);
        // Start: keep frames once three intervals in a row match the rate (or after 1.5 s whatever they are).
        if (!armed_) {
            const int64_t period = 1'000'000'000LL / fps_;
            if (lastArrivalNs_ != 0) {
                const int64_t d = timestampNs - lastArrivalNs_;
                stableIntervals_ = std::llabs(d - period) * 100 < period * 12 ? stableIntervals_ + 1 : 0;
            }
            lastArrivalNs_ = timestampNs;
            if (stableIntervals_ >= 3 || nowMs() - startedMs_ > 1500) {
                armed_ = true;
            } else {
                ++skippedAtStart_;
                return;
            }
        }
        // The camera's own gaps (frames it never delivered), apart from the writer's drops.
        {
            const int64_t period = 1'000'000'000LL / fps_;
            if (lastTs_ != 0 && timestampNs - lastTs_ > period * 3 / 2) {
                ++cameraGaps_;
                cameraMissed_ += uint64_t(std::llround(double(timestampNs - lastTs_) / double(period))) - 1;
            }
            lastTs_ = timestampNs;
            if (firstTs_ == 0) firstTs_ = timestampNs;
        }
        ++received_;
        if (bits == 0) {
            if (failure_.empty()) failure_ = "unsupported RAW format " + std::to_string(format);
            ++dropped_;
            return;
        }
        if (free_.empty()) {
            ++dropped_;
            return;
        }
        slot = free_.back();
        free_.pop_back();
    }
    // The kept columns (a centred crop at start) when they fit this frame, else the whole width.
    const bool cropCols = colWidth_ > 0 && colX_ + colWidth_ <= uint32_t(width);
    const uint32_t keptWidth = cropCols ? colWidth_ : uint32_t(width);
    const size_t colOffset = !cropCols ? 0 : bits == 10 ? size_t(colX_) / 4u * 5u : size_t(colX_) * 2u;
    const uint32_t rowBytes = bits == 10 ? keptWidth / 4u * 5u : keptWidth * 2u;
    const uint32_t srcRowBytes = bits == 10 ? uint32_t(width) / 4u * 5u : uint32_t(width) * 2u;
    uint32_t rows = uint32_t(height);
    // Only the image's rows are kept (the slots may hold no more: the GPU's are sized to them); checked once known.
    const uint32_t hinted = imageRowsHint_ > 0 ? std::min<uint32_t>(rows, uint32_t(imageRowsHint_)) : rows;
    bool ok = size_t(rowBytes) * hinted <= slotBytes_ && uint32_t(stride) >= srcRowBytes;
    const auto copyStart = std::chrono::steady_clock::now();
    // A GPU-backed slot is only written while the device lends its memory (see the release in start()).
    std::shared_lock<std::shared_mutex> gpuLock(gpuMutex_, std::defer_lock);
    if (ok && slot->gpuInput >= 0) {
        gpuLock.lock();
        if (slotsInvalid_.load()) ok = false;
    }
    if (ok) {
        const int fence = acquireFenceFd >= 0 ? dup(acquireFenceFd) : -1;
        void* address = nullptr;
        ok = AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, fence, nullptr, &address) == 0 && address;
        if (ok) {
            const auto* src = static_cast<const uint8_t*>(address);
            // The image's rows, found on the first frame (the sensor mode does not change while recording).
            // The lens profile's rows when given (the HAL may leave stale rows from an earlier mode in the padding);
            // else the rows found on the first frame.
            uint32_t kept = keptRows_.load(std::memory_order_relaxed);
            if (kept == 0 || kept > rows) {
                kept = imageRowsHint_ > 0 ? std::min<uint32_t>(rows, uint32_t(imageRowsHint_))
                                          : keptRowsOf(src, uint32_t(stride), srcRowBytes, rows);
                keptRows_.store(kept, std::memory_order_relaxed);
            }
            rows = kept;
            if (size_t(rowBytes) * rows > slotBytes_) {
                ok = false;
            } else if (colOffset == 0 && uint32_t(stride) == rowBytes) {
                std::memcpy(slot->mem, src, size_t(rowBytes) * rows);
            } else {
                for (uint32_t y = 0; y < rows; ++y)
                    std::memcpy(slot->mem + size_t(y) * rowBytes, src + size_t(y) * uint32_t(stride) + colOffset,
                                rowBytes);
            }
            int release = -1;
            AHardwareBuffer_unlock(ahb, &release);
            if (release >= 0) ::close(release);
        }
    }
    if (gpuLock.owns_lock()) gpuLock.unlock();
    const size_t bytes = size_t(rowBytes) * rows;
    const double copyMs = msSince(copyStart);
    std::lock_guard lock(mutex_);
    if (!ok) {
        if (failure_.empty())
            failure_ = "could not read a RAW frame (" + std::to_string(width) + "x" + std::to_string(height) +
                       " stride " + std::to_string(stride) + ")";
        ++dropped_;
        free_.push_back(slot);
        return;
    }
    copyMsTotal_ += copyMs;
    copyMsMax_ = std::max(copyMsMax_, copyMs);
    ++copies_;
    slot->bytes = bytes;
    slot->width = keptWidth;
    slot->height = rows;
    slot->rowBytes = rowBytes;
    slot->bits = bits;
    slot->timestampNs = timestampNs;
    if (format_.empty())
        format_ = (bits == 10 ? "RAW10 " : "RAW16 ") + std::to_string(keptWidth) + "x" + std::to_string(rows) +
                  (rows < uint32_t(height) || keptWidth < uint32_t(width)
                       ? " (of " + std::to_string(width) + "x" + std::to_string(height) +
                             (cropCols ? ", from column " + std::to_string(colX_) : std::string()) + ")"
                       : std::string());
    full_.push_back(slot);
    maxQueued_ = std::max<uint32_t>(maxQueued_, uint32_t(full_.size() + inflight_.size()));
    if (!slots_.empty())
        pressureSinceRead_ = std::max(pressureSinceRead_, float(full_.size() + inflight_.size()) /
                                      // against the queue it grows to (its first slots alone read near 100%)
                                      float(gpuSlots_ ? std::max<size_t>(slots_.size(), size_t(growTarget_))
                                                      : slots_.size()));
    cv_.notify_all();
}

void RawVideoWriter::offerMeta(int64_t timestampNs, const std::array<float, 4>& blackRggb, float white,
                               const std::array<float, 3>& neutral, int32_t iso, int64_t exposureNs,
                               const std::vector<float>* shading, uint32_t shadingCols, uint32_t shadingRows) {
    if (!active()) return;
    Record r{{'M', 'E', 'T', 'A'}, timestampNs, {}};
    for (float b : blackRggb) putRaw(r.payload, b);
    putRaw(r.payload, white);
    for (float n : neutral) putRaw(r.payload, n);
    putRaw(r.payload, iso);
    putRaw(r.payload, exposureNs);
    const bool mapValid = shading && shadingCols >= 2 && shadingRows >= 2 &&
                          shading->size() == size_t(shadingCols) * shadingRows * 4u;
    std::lock_guard lock(mutex_);
    // Rawr 17U fork: the lens shading map rides on the META when it changed (see the file layout above).
    if (mapValid && *shading != lastShading_) {
        putRaw(r.payload, shadingCols);
        putRaw(r.payload, shadingRows);
        for (float g : *shading) putRaw(r.payload, g);
        lastShading_ = *shading;
        ++shadingMaps_;
    }
    ++metas_;
    records_.push_back(std::move(r));
    cv_.notify_all();
}

void RawVideoWriter::offerAudio(const uint8_t* data, size_t bytes, int64_t timestampNs) {
    if (!active() || !data || bytes == 0) return;
    double sum = 0;
    const auto* s = reinterpret_cast<const int16_t*>(data);
    const size_t n = bytes / 2;
    for (size_t i = 0; i < n; ++i) sum += double(s[i]) * s[i];
    const float dbfs = n ? float(10.0 * std::log10(std::max(sum / double(n), 1e-9) / (32768.0 * 32768.0))) : -120.f;
    Record r{{'A', 'U', 'D', 'I'}, timestampNs, std::vector<uint8_t>(data, data + bytes)};
    std::lock_guard lock(mutex_);
    audioBytes_ += bytes;
    audioRmsDbfs_ = dbfs;
    records_.push_back(std::move(r));
    cv_.notify_all();
}

bool RawVideoWriter::writeRecord(const char type[4], int64_t timestampNs, const uint8_t* data, size_t bytes) {
    uint8_t head[16];
    std::memcpy(head, type, 4);
    const uint32_t payload = uint32_t(bytes);
    std::memcpy(head + 4, &payload, 4);
    std::memcpy(head + 8, &timestampNs, 8);
    if (!writeAll(fd_, head, sizeof(head)) || (bytes && !writeAll(fd_, data, bytes))) return false;
    std::lock_guard lock(mutex_);
    fileBytes_ += sizeof(head) + payload;
    return true;
}

void RawVideoWriter::encodeTile(Frame& frame, uint32_t tile) {
    thread_local std::vector<uint16_t> pixels;
    const Slot& slot = *frame.slot;
    const uint32_t width = slot.width;
    const uint32_t y0 = tile * frame.tileRows;
    const uint32_t rows = std::min(frame.tileRows, slot.height - y0);
    uint16_t mx = 0;
    const uint16_t* src = nullptr;
    if (slot.bits == 16) {
        // RAW16 rows are already 16-bit samples: encoded in place (only their largest value is needed).
        src = reinterpret_cast<const uint16_t*>(slot.mem + size_t(y0) * slot.rowBytes);
        const size_t count = size_t(width) * rows;
        for (size_t i = 0; i < count; ++i) mx = std::max(mx, src[i]);
    } else {
        pixels.resize(size_t(width) * rows);
        for (uint32_t r = 0; r < rows; ++r)
            mx = std::max(mx, unpackRow(slot.mem + size_t(y0 + r) * slot.rowBytes,
                                        pixels.data() + size_t(r) * width, width, slot.bits));
        src = pixels.data();
    }
    const int bits = int(slot.bits);
    const bool narrow = bits < 16 || mx < 32768;
    // The table from this tile position's last statistics (lossless whatever the new data: every SSSS it can hold
    // has a code); the tile's own histogram only for the first frame.
    TileTable& tt = *tables_[tile];
    rawr::lj92::Table table;
    {
        std::lock_guard lock(tt.mutex);
        if (tt.valid && tt.bits == bits && (tt.narrow || !narrow))
            // (SSSS 16 too at 16 bits: a 0 on a tile's first row is 2^15 from its predictor.)
            table = rawr::lj92::makeSafeTable(tt.freq, bits == 16 ? 16 : rawr::lj92::maxSsssFor(bits, narrow));
    }
    if (!table.valid)
        table = rawr::lj92::makeTable(rawr::lj92::histogram(src, int(width), int(rows), int(width), bits,
                                                            narrow));
    std::array<uint32_t, 17> sample{};
    uint8_t* dst = frame.out + size_t(tile) * frame.tileCap;
    const size_t length = rawr::lj92::encodeWithTable(src, int(width), int(rows), int(width), bits, dst,
                                                      narrow, table, &sample);
    if (length > frame.tileCap) frame.failed = true;  // (cannot happen for real data: 5 bytes per sample reserved)
    frame.lengths[tile] = uint32_t(length);
    {
        std::lock_guard lock(tt.mutex);
        tt.freq = sample;
        tt.bits = bits;
        tt.narrow = narrow;
        tt.valid = true;
    }
}

void RawVideoWriter::growLoop() {
    const int64_t started = nowMs();
    int added = 0;
    std::string why;
#ifdef __ANDROID__
    setpriority(PRIO_PROCESS, 0, kGrowNice);
#endif
    while (active_.load(std::memory_order_acquire)) {
        uint8_t* mem = nullptr;
        int index = -1;
        {
            // Shared, as the workers: a new buffer is not read before it is counted; release (alone) waits for this.
            std::shared_lock gpuLock(gpuMutex_);
            if (!gpu_ || !gpuReady_.load(std::memory_order_acquire) || slotsInvalid_.load()) break;
            if (gpu_->inputCount() >= growTarget_) break;
            if (!gpu_->addInput(why)) break;
            index = gpu_->inputCount() - 1;
            mem = gpu_->input(index);
        }
        {
            std::lock_guard lock(mutex_);
            if (!gpuSlots_ || slotsInvalid_.load()) break;
            auto slot = std::make_unique<Slot>();
            slot->mem = mem;
            slot->gpuInput = index;
            free_.push_back(slot.get());
            slots_.push_back(std::move(slot));
        }
        cv_.notify_all();
        ++added;
        std::this_thread::sleep_for(std::chrono::milliseconds(kGrowPaceMs));
    }
    size_t total;
    {
        std::lock_guard lock(mutex_);
        total = slots_.size();
    }
    __android_log_print(ANDROID_LOG_INFO, kTag, "RAW_VIDEO_QUEUE_GROWN added=%d slots=%zu of %d in %lld ms%s%s", added,
                        total, growTarget_, (long long)(nowMs() - started), why.empty() ? "" : " stopped: ",
                        why.c_str());
}

void RawVideoWriter::startGpu(uint32_t width, uint32_t rows, uint32_t tileRows) {
    if (gpuInit_.joinable()) gpuInit_.join();
    gpuState_ = "starting";
    // Off the writer thread: building the pipelines and buffers takes a moment; frames go to the CPU meanwhile.
    gpuInit_ = std::thread([this, width, rows, tileRows] {
        std::string why;
        bool ok = false;
        {
            std::unique_lock lock(gpuMutex_);
            if (const auto device = vulkan::SharedComputeDevice::instance().get()) {
                gpu_ = std::make_unique<RawVideoGpu>();
                ok = gpu_->init(*device, width, rows, tileRows, int(kInflight), 0, why);
                if (!ok) gpu_.reset();
            } else {
                why = "no viewfinder device";
            }
            gpuReady_.store(ok, std::memory_order_release);
        }
        std::lock_guard lock(mutex_);
        gpuState_ = ok ? "on" : "failed: " + why;
        __android_log_print(ANDROID_LOG_INFO, kTag, "RAW_VIDEO_GPU %s", gpuState_.c_str());
    });
}

bool RawVideoWriter::encodeFrameGpu(Frame& frame) {
    const Slot& slot = *frame.slot;
    if (slot.bits != 16) return false;
    // Each tile's table: from the last frame's statistics at this tile position, else from its own histogram.
    std::vector<rawr::lj92::Table> tables(frame.tileCount);
    std::vector<std::array<uint32_t, 34>> gpuTables(frame.tileCount);
    const auto* samples = reinterpret_cast<const uint16_t*>(slot.mem);
    for (uint32_t t = 0; t < frame.tileCount; ++t) {
        TileTable& tt = *tables_[t];
        {
            std::lock_guard lock(tt.mutex);
            if (tt.valid && tt.bits == 16) tables[t] = rawr::lj92::makeSafeTable(tt.freq, 16);
        }
        if (!tables[t].valid) {
            const uint32_t y0 = t * frame.tileRows, rows = std::min(frame.tileRows, slot.height - y0);
            tables[t] = rawr::lj92::makeSafeTable(
                rawr::lj92::histogram(samples + size_t(y0) * slot.width, int(slot.width), int(rows), int(slot.width), 16,
                                      true),
                16);
        }
        rawr::lj92::gpuTable(tables[t], gpuTables[t].data());
    }
    std::shared_lock lock(gpuMutex_);
    if (!gpu_ || !gpuReady_.load(std::memory_order_acquire) || gpu_->width() != slot.width ||
        gpu_->rows() != slot.height || gpu_->tileRows() != frame.tileRows)
        return false;
    std::string why;
    if (slot.gpuInput >= 0 && slotsInvalid_.load()) return false;
    auto result = slot.gpuInput >= 0 ? gpu_->encodeInput(slot.gpuInput, gpuTables, why)
                                     : gpu_->encode(samples, gpuTables, why);
    if (!result) {
        gpuReady_.store(false, std::memory_order_release);
        std::lock_guard l(mutex_);
        gpuState_ = "failed: " + why;
        __android_log_print(ANDROID_LOG_WARN, kTag, "RAW_VIDEO_GPU %s", gpuState_.c_str());
        return false;
    }
    // A sample at 2^15 or more: differences can wrap modulo 2^16, which the GPU passes do not code.
    if (result->maxValue >= 32768u) {
        gpu_->release(result->context);
        return false;
    }
    bool fits = true;
    for (uint32_t t = 0; t < frame.tileCount; ++t) {
        const uint32_t y0 = t * frame.tileRows, rows = std::min(frame.tileRows, slot.height - y0);
        uint8_t* dst = frame.out + size_t(t) * frame.tileCap;
        // (bitstream bytes + their 0x00 after 0xFF, at most twice, plus the head: within the 5 bytes a sample.)
        uint8_t* p = rawr::lj92::writeHeader(dst, int(slot.width), int(rows), 16, tables[t]);
        p = rawr::lj92::appendBits(p, result->tiles[t].words, result->tiles[t].bits);
        frame.lengths[t] = uint32_t(p - dst);
        if (size_t(p - dst) > frame.tileCap) fits = false;
        TileTable& tt = *tables_[t];
        std::lock_guard l(tt.mutex);
        tt.freq = result->freq[t];
        tt.bits = 16;
        tt.narrow = true;
        tt.valid = true;
    }
    gpu_->release(result->context);
    if (!fits) frame.failed = true;
    std::lock_guard l(mutex_);
    ++gpuFrames_;
    gpuMsTotal_ += result->gpuMs;
    gpuMsMax_ = std::max(gpuMsMax_, result->gpuMs);
    return true;
}

void RawVideoWriter::workerLoop() {
    // Ahead of the app's other work where Android lets an app ask (it is a recording); fine if refused.
    setpriority(PRIO_PROCESS, 0, workerNice_);
    {
        std::lock_guard lock(mutex_);
        workerTids_.push_back(int32_t(gettid()));
        cv_.notify_all();
    }
    for (;;) {
        Job job{};
        {
            std::unique_lock lock(mutex_);
            jobsCv_.wait(lock, [&] { return !jobs_.empty() || workersStop_.load(); });
            if (jobs_.empty()) return;
            job = jobs_.front();
            jobs_.pop_front();
        }
        if (job.frame->slot->gpuInput >= 0 && slotsInvalid_.load()) {
            job.frame->failed = true;  // its memory went with the device
        } else if (job.tile == kWholeFrame) {
            if (!encodeFrameGpu(*job.frame))
                for (uint32_t t = 0; t < job.frame->tileCount; ++t) encodeTile(*job.frame, t);
        } else {
            encodeTile(*job.frame, job.tile);
        }
        if (job.frame->remaining.fetch_sub(1) == 1) {
            std::lock_guard lock(mutex_);
            cv_.notify_all();
        }
    }
}

RawVideoWriter::Record RawVideoWriter::packFrame(const Frame& frame) {
    const Slot& slot = *frame.slot;
    Record r{{'V', 'F', 'R', 'M'}, slot.timestampNs, {}};
    size_t total = 0;
    for (uint32_t len : frame.lengths) total += len;
    r.payload.reserve(20 + 4 * frame.tileCount + total);
    put32(r.payload, slot.width);
    put32(r.payload, slot.height);
    put32(r.payload, slot.bits);
    put32(r.payload, frame.tileRows);
    put32(r.payload, frame.tileCount);
    for (uint32_t len : frame.lengths) put32(r.payload, len);
    for (uint32_t t = 0; t < frame.tileCount; ++t) {
        const uint8_t* tile = frame.out + size_t(t) * frame.tileCap;
        r.payload.insert(r.payload.end(), tile, tile + frame.lengths[t]);
    }
    return r;
}

// The first frame of a recording decoded back (tinydng, the converter's decoder) against the frame as received.
bool RawVideoWriter::verifyFrame(const Frame& frame) {
    const Slot& slot = *frame.slot;
    std::vector<uint16_t> expect(size_t(slot.width) * frame.tileRows), got(size_t(slot.width) * frame.tileRows);
    for (uint32_t t = 0; t < frame.tileCount; ++t) {
        const uint32_t y0 = t * frame.tileRows;
        const uint32_t rows = std::min(frame.tileRows, slot.height - y0);
        for (uint32_t r = 0; r < rows; ++r)
            unpackRow(slot.mem + size_t(y0 + r) * slot.rowBytes, expect.data() + size_t(r) * slot.width,
                      slot.width, slot.bits);
        tdng_lj92 lj = nullptr;
        int w = 0, h = 0, b = 0, c = 0;
        if (tdng_lj92_open(&lj, frame.out + size_t(t) * frame.tileCap, int(frame.lengths[t]), &w, &h, &b, &c) != 0)
            return false;
        const bool ok = uint32_t(w) * 2 == slot.width && uint32_t(h) == rows &&
                        tdng_lj92_decode(lj, got.data(), int(slot.width), 0, nullptr, 0) == 0 &&
                        std::equal(got.begin(), got.begin() + size_t(slot.width) * rows, expect.begin());
        tdng_lj92_close(lj);
        if (!ok) return false;
    }
    return true;
}

void RawVideoWriter::ioLoop() {
    bool broken = false;
    int64_t windowStartMs = nowMs();
    uint64_t windowBytes = 0;
    // Rawr 17U fork: written data leaves memory as it goes. Left to the kernel, minutes of 300 MB/s pile up as dirty
    // pages until it throttles all at once (the third back-to-back 60 fps take: copies and GPU frames slowed, frames
    // dropped with the write queue nearly empty). Every chunk: start its write-back now, wait for the chunk before
    // it (long done by then) and drop it from the page cache. debug.rawr.rawvideo.writeback = chunk MB, 0 = off.
    const off_t chunk = off_t(intProperty("debug.rawr.rawvideo.writeback", 64, 0, 1024)) << 20;
    off_t kicked = lseek(fd_, 0, SEEK_CUR), settled = kicked;
    if (kicked < 0) kicked = settled = 0;
    __android_log_print(ANDROID_LOG_INFO, kTag, "RAW_VIDEO_WRITEBACK chunkMB=%d", int(chunk >> 20));
    for (;;) {
        Record r;
        {
            std::unique_lock lock(mutex_);
            ioCv_.wait(lock, [&] { return !io_.empty() || ioStop_.load(); });
            if (io_.empty()) return;
            r = std::move(io_.front());
            io_.pop_front();
        }
        const auto t0 = std::chrono::steady_clock::now();
        if (!broken && !writeRecord(r.type, r.timestampNs, r.payload.data(), r.payload.size())) {
            broken = true;
            fail("write failed: " + std::string(strerror(errno)));
        }
        const double ms = msSince(t0);  // the write itself (the write-back wait below is apart)
        if (chunk > 0 && !broken) {
            const off_t at = lseek(fd_, 0, SEEK_CUR);
            if (at >= kicked + chunk) {
                (void)sync_file_range(fd_, kicked, at - kicked, SYNC_FILE_RANGE_WRITE);
                if (kicked > settled) {
                    (void)sync_file_range(fd_, settled, kicked - settled,
                                          SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                              SYNC_FILE_RANGE_WAIT_AFTER);
                    (void)posix_fadvise(fd_, settled, kicked - settled, POSIX_FADV_DONTNEED);
                    settled = kicked;
                }
                kicked = at;
            }
        }
        const int64_t now = nowMs();
        std::lock_guard lock(mutex_);
        ioBytes_ -= std::min(ioBytes_, r.payload.size());
        writeMsMax_ = std::max(writeMsMax_, ms);
        windowBytes += r.payload.size() + 16;
        // The storage's slowest second while frames were waiting for it.
        if (now - windowStartMs >= 1000) {
            const double mbps = double(windowBytes) / 1e6 * 1000.0 / double(now - windowStartMs);
            if (!io_.empty() && (writeMBpsMin_ == 0 || mbps < writeMBpsMin_)) writeMBpsMin_ = mbps;
            windowStartMs = now;
            windowBytes = 0;
        }
        if (r.type[0] == 'V') ++written_;
        cv_.notify_all();  // room in the I/O queue
    }
}

void RawVideoWriter::fail(const std::string& why) {
    std::lock_guard lock(mutex_);
    if (failure_.empty()) failure_ = why;
}

void RawVideoWriter::writerLoop() {
    for (;;) {
        std::unique_ptr<Frame> done;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [&] {
                return !records_.empty() ||
                       (!full_.empty() && inflight_.size() < kInflight && ioBytes_ < kIoBudgetBytes) ||
                       (!inflight_.empty() && inflight_.front()->remaining.load() == 0) ||
                       (stopping_.load() && full_.empty() && inflight_.empty());
            });
            // Records in arrival order, ahead of the frames still being compressed (the converter pairs them by time).
            while (!records_.empty()) {
                ioBytes_ += records_.front().payload.size();
                io_.push_back(std::move(records_.front()));
                records_.pop_front();
            }
            // Start compressing queued frames: their tiles go to the workers.
            while (!full_.empty() && inflight_.size() < kInflight && ioBytes_ < kIoBudgetBytes) {
                Slot* slot = full_.front();
                full_.pop_front();
                auto frame = std::make_unique<Frame>();
                frame->slot = slot;
                frame->tileRows = tileRowsFor(slot->height);
                frame->tileCount = (slot->height + frame->tileRows - 1) / frame->tileRows;
                frame->tileCap = size_t(slot->width) * frame->tileRows * 5 + 4096;
                const size_t need = frame->tileCap * frame->tileCount;
                if (need > outBufferBytes_) {  // (a larger frame than before: new buffers)
                    outBuffers_.clear();
                    outFree_.clear();
                    outBufferBytes_ = need;
                }
                if (outFree_.empty()) {
                    outBuffers_.emplace_back(new (std::nothrow) uint8_t[outBufferBytes_]);
                    if (!outBuffers_.back()) {
                        outBuffers_.pop_back();
                        if (failure_.empty()) failure_ = "out of memory";
                        ++dropped_;
                        free_.push_back(slot);
                        continue;
                    }
                    outFree_.push_back(outBuffers_.back().get());
                }
                frame->out = outFree_.back();
                outFree_.pop_back();
                frame->lengths.assign(frame->tileCount, 0);
                frame->queuedAt = std::chrono::steady_clock::now();
                // RAW16 frames go to the GPU once it is ready (set up on the first such frame); until then, and for
                // other formats, each tile is a CPU job.
                if (slot->bits == 16 && gpuWanted_ && !gpuTried_) {
                    gpuTried_ = true;
                    startGpu(slot->width, slot->height, frame->tileRows);
                }
                if (slot->bits == 16 && gpuReady_.load(std::memory_order_acquire)) {
                    frame->remaining = 1;
                    jobs_.push_back(Job{frame.get(), kWholeFrame});
                } else {
                    frame->remaining = frame->tileCount;
                    for (uint32_t t = 0; t < frame->tileCount; ++t) jobs_.push_back(Job{frame.get(), t});
                }
                inflight_.push_back(std::move(frame));
                jobsCv_.notify_all();
            }
            if (!inflight_.empty() && inflight_.front()->remaining.load() == 0) {
                done = std::move(inflight_.front());
                inflight_.pop_front();
            }
            ioCv_.notify_all();
            if (!done && records_.empty() && stopping_.load() && full_.empty() && inflight_.empty()) break;
        }
        if (done) {
            const double ms = msSince(done->queuedAt);
            Record r;
            const bool ok = !done->failed;
            if (ok) r = packFrame(*done);
            if (ok && verify_.empty() && !(done->slot->gpuInput >= 0 && slotsInvalid_.load())) {
                verify_ = verifyFrame(*done) ? "ok" : "FAILED";
                __android_log_print(ANDROID_LOG_INFO, kTag, "RAW_VIDEO_VERIFY first frame %s", verify_.c_str());
            }
            std::lock_guard lock(mutex_);
            if (ok) {
                rawBytes_ += done->slot->bytes;
                encodeMsTotal_ += ms;
                ++encoded_;
                encodeMsLast_ = ms;
                encodeMsMax_ = std::max(encodeMsMax_, ms);
#ifdef __ANDROID__
                if (hint_)
                    APerformanceHint_reportActualWorkDuration(static_cast<APerformanceHintSession*>(hint_),
                                                              std::max<int64_t>(1, int64_t(ms * 1e6)));
#endif
                ioBytes_ += r.payload.size();
                ioPeakBytes_ = std::max(ioPeakBytes_, ioBytes_);
                pressureSinceRead_ = std::max(pressureSinceRead_, float(ioBytes_) / float(kIoBudgetBytes));
                io_.push_back(std::move(r));
                ioCv_.notify_all();
            } else if (failure_.empty()) {
                failure_ = "a tile did not fit";
            }
            free_.push_back(done->slot);
            outFree_.push_back(done->out);
        }
    }
}

std::string RawVideoWriter::stats() const {
    std::lock_guard lock(mutex_);
    const double seconds = lastTs_ > firstTs_ ? double(lastTs_ - firstTs_) / 1e9 : 0.0;
    const double wall = std::max(0.001, double(nowMs() - startedMs_) / 1000.0);
    std::ostringstream s;
    s << "{\"codec\":\"RAW\",\"format\":\"" << format_ << "\",\"received\":" << received_ << ",\"written\":" << written_
      << ",\"dropped\":" << dropped_ << ",\"skippedAtStart\":" << skippedAtStart_ << ",\"queued\":" << full_.size()
      << ",\"inflight\":" << inflight_.size() << ",\"maxQueued\":" << maxQueued_ << ",\"metas\":" << metas_ << ",\"shadingMaps\":" << shadingMaps_
      << ",\"cameraGaps\":" << cameraGaps_ << ",\"cameraMissed\":" << cameraMissed_
      // Rawr 17U fork: the first and last kept frame's sensor time (CLOCK_BOOTTIME): the Gyroflow log's t = 0.
      << ",\"firstFrameNs\":" << firstTs_ << ",\"lastFrameNs\":" << lastTs_
      << ",\"copyMsAvg\":" << (copies_ ? copyMsTotal_ / double(copies_) : 0.0) << ",\"copyMsPeak\":" << copyMsMax_
      << ",\"workers\":" << workerCount_ << ",\"nice\":" << workerNice_ << ",\"perfHint\":" << (hintCreated_ ? 1 : 0)
      << ",\"viewfinderEvery\":" << vfEvery_.load()
      << ",\"currentFps\":" << (seconds > 0 && received_ > 1 ? double(received_ - 1) / seconds : 0.0)
      << ",\"encoderLatencyMs\":" << encodeMsLast_ << ",\"encoderLatencyPeakMs\":" << encodeMsMax_
      << ",\"latencyMsAvg\":" << (encoded_ ? encodeMsTotal_ / double(encoded_) : 0.0)
      << ",\"verify\":\"" << verify_ << "\""
      << ",\"gpu\":\"" << gpuState_ << "\",\"gpuFrames\":" << gpuFrames_
      << ",\"gpuMsAvg\":" << (gpuFrames_ ? gpuMsTotal_ / double(gpuFrames_) : 0.0) << ",\"gpuMsPeak\":" << gpuMsMax_
      << ",\"writeMsPeak\":" << writeMsMax_ << ",\"writeMBpsMin1s\":" << writeMBpsMin_
      << ",\"ioQueuePeakMB\":" << double(ioPeakBytes_) / 1e6 << ",\"ioQueueMB\":" << double(ioBytes_) / 1e6
      << ",\"ioQueueBudgetMB\":" << double(kIoBudgetBytes) / 1e6
      << ",\"bufferPct\":" << int(std::lround(pressureSinceRead_ * 100.f))
      << ",\"ratio\":" << (rawBytes_ ? double(fileBytes_) / double(rawBytes_) : 0.0)
      << ",\"fileMB\":" << double(fileBytes_) / 1e6 << ",\"MBps\":" << double(fileBytes_) / 1e6 / wall
      << ",\"audioBytes\":" << audioBytes_ << ",\"audioRmsDbfs\":" << audioRmsDbfs_ << ",\"dropReason\":\""
      << (dropped_ ? (failure_.empty() ? "writer behind" : "error") : "") << "\""
      << ",\"failure\":\"" << failure_ << "\"}";
    pressureSinceRead_ = 0.f;
    return s.str();
}

std::string RawVideoWriter::stop() {
    if (!writer_.joinable()) return "{\"ok\":false,\"failure\":\"not recording\"}";
    active_.store(false, std::memory_order_release);
    stopping_.store(true);
    {
        std::lock_guard lock(mutex_);
        cv_.notify_all();
    }
    writer_.join();
    if (grow_.joinable()) grow_.join();
    workersStop_.store(true);
    {
        std::lock_guard lock(mutex_);
        jobsCv_.notify_all();
    }
    for (auto& w : workers_) w.join();
    workers_.clear();
    if (gpuInit_.joinable()) gpuInit_.join();
    vulkan::SharedComputeDevice::instance().setRelease({});
    {
        std::unique_lock lock(gpuMutex_);
        gpuReady_.store(false, std::memory_order_release);
        if (gpu_) gpu_->destroy();
        gpu_.reset();
    }
    if (gpuSlots_) {  // their memory went with the GPU encoder
        std::lock_guard lock(mutex_);
        free_.clear();
        full_.clear();
        slots_.clear();
        slotBytes_ = 0;
        gpuSlots_ = false;
    }
#ifdef __ANDROID__
    if (hint_) APerformanceHint_closeSession(static_cast<APerformanceHintSession*>(hint_));
#endif
    hint_ = nullptr;
    ioStop_.store(true);
    {
        std::lock_guard lock(mutex_);
        ioCv_.notify_all();
    }
    io_thread_.join();
    std::string stats = this->stats();
    bool ok;
    {
        std::lock_guard lock(mutex_);
        ok = failure_.empty() && written_ > 0;
    }
    if (fd_ >= 0) {
        if (!writeRecord("END ", 0, reinterpret_cast<const uint8_t*>(stats.data()), stats.size())) ok = false;
        if (::fsync(fd_) != 0) ok = false;
        ::close(fd_);
        fd_ = -1;
    }
    __android_log_print(ANDROID_LOG_INFO, kTag, "RAW_VIDEO_STOP %s", stats.c_str());
    return "{\"ok\":" + std::string(ok ? "true" : "false") + ",\"stats\":" + stats + "}";
}

}  // namespace rawrcam::video
