#pragma once

// Rawr 17U fork: RAW video (Settings > Video > Codec: RAW). While a RAW recording runs, every RAW frame the camera
// delivers to the viewfinder's reader is also copied here (RawFrameIngress), compressed with lossless JPEG (LJ92,
// as CinemaDNG stores it: tiles of two half-width components) by a pool of worker threads and appended to one file,
// with the microphone's PCM and each frame's capture result (levels, white balance, ISO, shutter) between the
// frames. The file (.rraw) is the recording; RawVideoConvert turns it into CinemaDNG.
//
// File layout (little endian):
//   "RRAW" u32 version(1) u32 headerBytes, then the header JSON (camera, levels, CFA, colour, fps, audio format).
//   Records: 4-byte type, u32 payloadBytes, i64 timestampNs (sensor / audio clock, ns), payload.
//     "VFRM": u32 width, u32 height, u32 bits (LJ92 precision), u32 tileRows, u32 tileCount,
//             u32 tileBytes[tileCount], then the tiles' JPEG streams back to back (each a full SOI..EOI).
//     "META": f32 black[4] (R, Gr, Gb, B), f32 white, f32 asShotNeutral[3], i32 iso, i64 exposureNs - the capture
//             result of the frame with this timestamp (it may come before or after the frame). 44 bytes; then, only
//             when the camera's lens shading map changed since the last META that carried one (always on the first):
//             u32 cols, u32 rows, f32 gains[rows][cols][4] (R, G even rows, G odd rows, B: Camera2's
//             STATISTICS_LENS_SHADING_MAP, gains >= 1 that remove the lens vignetting). A META of 44 bytes keeps the
//             last map. The map spans the header's "shadingMapArea" (x, y, width, height in raw-frame pixels; the
//             stored frames are the header's "area" of it). Readers that take the first 44 bytes skip the map.
//     "AUDI": PCM, signed 16-bit interleaved (rate and channels in the header).
//     "END ": the recording's stats as JSON.

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

namespace rawrcam::video {

class RawVideoWriter final {
   public:
    static RawVideoWriter& instance();

    /**
     * Takes ownership of [fd] (closed by stop()). [maxFrameBytes]: the largest frame expected (rows x row bytes);
     * about 1 GB of such frames can wait. [fps]: frames are kept only once the sensor runs at this rate (the switch
     * to the video rate leaves a gap of a few frames). [imageRows]: rows with image (the lens profile's bottom padding at
     * this rate), 0 = find them on the first frame. [imageWidth] with [imageRows]: the queue's frames go straight into
     * GPU-visible buffers for the GPU encoder. [imageX] > 0: only [imageWidth] columns from there are kept (a centred
     * crop; both multiples of 4). False when a recording already runs.
     */
    bool start(int fd, const std::string& headerJson, size_t maxFrameBytes, int fps, int imageRows = 0,
               int imageWidth = 0, int imageX = 0);
    [[nodiscard]] bool active() const noexcept { return active_.load(std::memory_order_acquire); }
    /** The viewfinder takes 1 frame in this many while recording (debug.rawr.rawvideo.vfskip; 2 above 30 fps). */
    [[nodiscard]] uint32_t viewfinderEvery() const noexcept { return vfEvery_.load(std::memory_order_relaxed); }
    /** The RAW viewfinder is hidden under the monitor: it only needs frames for metering (unless the property says). */
    void setViewfinderHidden() {
        if (!viewfinderPropertySet_) vfEvery_.store(std::max<uint32_t>(vfEvery_.load(), 4u), std::memory_order_relaxed);
    }
    /** The recording's frame rate (while active). */
    [[nodiscard]] int fps() const noexcept { return fps_.load(std::memory_order_relaxed); }
    /** Ingress thread: copies the frame (the image stays the caller's). Never blocks; drops when the queue is full. */
    void offerFrame(AImage* image, AHardwareBuffer* ahb, int acquireFenceFd, int64_t timestampNs);
    /** Result thread: the frame's levels and colour (see "META"). */
    void offerMeta(int64_t timestampNs, const std::array<float, 4>& blackRggb, float white,
                   const std::array<float, 3>& neutral, int32_t iso, int64_t exposureNs,
                   const std::vector<float>* shading = nullptr, uint32_t shadingCols = 0, uint32_t shadingRows = 0);
    /** Microphone thread: signed 16-bit interleaved PCM. */
    void offerAudio(const uint8_t* data, size_t bytes, int64_t timestampNs);
    /** Writes what is queued, closes the file; returns the stats JSON ("ok": true/false). */
    std::string stop();
    std::string stats() const;

   private:
    RawVideoWriter() = default;
    struct Slot {
        std::unique_ptr<uint8_t[]> data;  // owner when in app memory
        uint8_t* mem = nullptr;           // rows back to back, packed as the sensor sent them
        int gpuInput = -1;                // >= 0: the GPU encoder's input buffer [mem] is
        size_t bytes = 0;
        uint32_t width = 0, height = 0, rowBytes = 0, bits = 0;
        int64_t timestampNs = 0;
    };
    // A frame being compressed: its tiles are jobs for the workers.
    struct Frame {
        Slot* slot = nullptr;
        uint32_t tileRows = 0, tileCount = 0;
        size_t tileCap = 0;
        uint8_t* out = nullptr;  // tileCount x tileCap, from outPool_
        std::vector<uint32_t> lengths;
        std::atomic<uint32_t> remaining{0};
        std::atomic<bool> failed{false};
        std::chrono::steady_clock::time_point queuedAt;
    };
    struct Job {
        Frame* frame;
        uint32_t tile;
    };
    struct Record {
        char type[4];
        int64_t timestampNs;
        std::vector<uint8_t> payload;
    };
    // The last statistics per tile position (consecutive frames are alike): the next frame's table comes from them.
    struct TileTable {
        std::mutex mutex;
        std::array<uint32_t, 17> freq{};
        int bits = 0;
        bool narrow = false;
        bool valid = false;
    };
    void writerLoop();
    void workerLoop();
    void encodeTile(Frame& frame, uint32_t tile);
    // Rawr 17U fork: the whole frame on the GPU (RawVideoGpu); false = not done (the caller codes it on the CPU).
    bool encodeFrameGpu(Frame& frame);
    void startGpu(uint32_t width, uint32_t rows, uint32_t tileRows);
    bool writeRecord(const char type[4], int64_t timestampNs, const uint8_t* data, size_t bytes);
    Record packFrame(const Frame& frame);
    bool verifyFrame(const Frame& frame);
    void ioLoop();
    void fail(const std::string& why);

    std::atomic<bool> active_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> workersStop_{false};
    int fd_ = -1;
    std::atomic<int> fps_{30};
    std::thread writer_;
    std::thread io_thread_;  // writes records in order; a slow write never holds up the compression
    std::atomic<bool> ioStop_{false};
    std::condition_variable ioCv_;
    std::deque<Record> io_;
    size_t ioBytes_ = 0, ioPeakBytes_ = 0;
    // The fuller of the frame queue and the write queue (0..1) since stats() last read it (the REC warning).
    mutable float pressureSinceRead_ = 0.f;
    double writeMsMax_ = 0, writeMBpsMin_ = 0;
    uint64_t encoded_ = 0;
    std::string verify_;  // the first frame decoded back: "ok" / "FAILED"
    std::vector<std::thread> workers_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;      // writer: queued frames, finished frames, records, stop
    std::condition_variable jobsCv_;  // workers
    std::vector<Slot*> free_;
    std::deque<Slot*> full_;
    std::deque<Record> records_;
    std::deque<Job> jobs_;
    std::deque<std::unique_ptr<Frame>> inflight_;
    std::vector<std::unique_ptr<uint8_t[]>> outBuffers_;
    std::vector<uint8_t*> outFree_;
    size_t outBufferBytes_ = 0;
    std::vector<std::unique_ptr<Slot>> slots_;
    size_t slotBytes_ = 0;
    std::vector<std::unique_ptr<TileTable>> tables_;
    // Start: frames are kept once the sensor's interval matches the rate.
    bool armed_ = false;
    int stableIntervals_ = 0;
    int64_t lastArrivalNs_ = 0;
    uint64_t skippedAtStart_ = 0;
    std::atomic<uint32_t> keptRows_{0};  // image rows of the frames (0 = not known yet)
    uint64_t cameraGaps_ = 0, cameraMissed_ = 0, copies_ = 0;
    double copyMsTotal_ = 0, copyMsMax_ = 0;
    int workerCount_ = 8, workerNice_ = 5;
    std::atomic<uint32_t> vfEvery_{1};
    bool viewfinderPropertySet_ = false;
    int imageRowsHint_ = 0;
    // Kept columns (0 width = all): set at start, read by offerFrame.
    uint32_t colX_ = 0, colWidth_ = 0;
    // Android's performance hint for the compression threads (APerformanceHintSession*): they report how long a frame
    // took against 3 frame periods, so the CPU runs as fast as the rate needs and no faster.
    void* hint_ = nullptr;
    bool hintCreated_ = false;
    std::vector<int32_t> workerTids_;
    // GPU encoding (RAW16 frames): started on the first frame, released when the viewfinder's device goes.
    std::unique_ptr<class RawVideoGpu> gpu_;
    std::shared_mutex gpuMutex_;  // workers encode under a shared lock; init and release take it alone
    std::atomic<bool> gpuReady_{false};
    bool gpuWanted_ = true, gpuTried_ = false;
    bool gpuSlots_ = false;                  // the queue's slots are the GPU encoder's input buffers
    std::atomic<bool> slotsInvalid_{false};  // ... and the device took them back
    std::thread gpuInit_;
    // Rawr 17U fork: the GPU queue starts with kStartSlots and grows to growTarget_ while recording (growLoop).
    std::thread grow_;
    int growTarget_ = 0;
    void growLoop();
    std::string gpuState_;
    uint64_t gpuFrames_ = 0, cpuFrames_ = 0;
    double gpuMsTotal_ = 0, gpuMsMax_ = 0;
    // Stats (under mutex_).
    uint64_t received_ = 0, written_ = 0, dropped_ = 0, audioBytes_ = 0, rawBytes_ = 0, fileBytes_ = 0, metas_ = 0;
    uint64_t shadingMaps_ = 0;          // METAs that carried a lens shading map
    std::vector<float> lastShading_;    // the last one written (a META repeats it only when it changes)
    double encodeMsTotal_ = 0, encodeMsMax_ = 0, encodeMsLast_ = 0;
    uint32_t maxQueued_ = 0;
    int64_t firstTs_ = 0, lastTs_ = 0, startedMs_ = 0;
    float audioRmsDbfs_ = -120.f;
    std::string failure_;
    std::string format_;
};

}  // namespace rawrcam::video
