#pragma once

// Rawr 17U fork: runs the image-motion tracker (video/ImageMotion.h) on its own thread, off the frame loop
// (debug.rawr.img_motion). FrameSubmitCoordinator hands it each recorded frame's thumbnail once the GPU has written
// it; the worker measures the motion from the previous thumbnail and logs it to the stabilisation diagnostic log as
//   M,row0mid_ns,previous_row0mid_ns,dx,dy,rotation,confidence,tracked,ms
// with dx/dy in RAW pixels (thumbnail pixels x block). Step 1: measurement only, nothing is corrected yet.

#include <chrono>
#include <cmath>
#include <sys/system_properties.h>

#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "geometry/ImagePath.h"
#include "geometry/Stabilizer.h"
#include "geometry/StabilizerDiag.h"
#include "video/ImageMotion.h"

namespace rawrcam::video {

class ImageMotionWorker final {
   public:
    ImageMotionWorker() : thread_([this] { run(); }) {}
    ~ImageMotionWorker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    ImageMotionWorker(const ImageMotionWorker&) = delete;
    ImageMotionWorker& operator=(const ImageMotionWorker&) = delete;

    // A frame's thumbnail (copied). Frames must come in capture order; a gap restarts the pairing.
    void submit(int64_t row0MidNs, const uint8_t* pixels, uint32_t w, uint32_t h, uint32_t block) {
        Job job;
        job.t = row0MidNs;
        job.w = int(w);
        job.h = int(h);
        job.block = float(block);
        job.pixels.assign(pixels, pixels + size_t(w) * size_t(h));
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.size() >= 6) {
                queue_.clear();  // fell behind: drop and restart the pairing rather than lag further
                restart_ = true;
            }
            queue_.push_back(std::move(job));
        }
        cv_.notify_one();
    }

    // A new recording or a lost frame: the next thumbnail starts a new pair.
    void restart() {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        restart_ = true;
    }

   private:
    struct Job {
        int64_t t = 0;
        int w = 0, h = 0;
        float block = 8.0f;
        std::vector<uint8_t> pixels;
    };

    void run() {
        Job previous;
        bool havePrevious = false;
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
                if (stop_) return;
                if (restart_) {
                    havePrevious = false;
                    restart_ = false;
                }
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            dumpThumbnail(job);
            if (havePrevious && previous.w == job.w && previous.h == job.h && job.t > previous.t &&
                job.t - previous.t < 120'000'000) {
                const auto start = std::chrono::steady_clock::now();
                const auto r = measureImageMotionRobust(previous.pixels.data(), job.pixels.data(), job.w, job.h,
                                                       geometry::imageStabSettings().dualScale);
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                // The measured path for OIS + image stabilisation (geometry/ImagePath.h), in RAW px.
                // Body motion from the gyro over the same interval (camera axes; the gyro's clock runs ~16 ms behind
                // the frames' row-0 times: measured on the Dec 13 clips), in RAW px as the picture would move.
                float gdx = 0.0f, gdy = 0.0f, gdr = 0.0f;
                bool gyroOk = false, rollOk = false;
                const float focal = geometry::imagePathLog().focal();
                if (geometry::imageStabSettings().gyroFill && focal > 0.0f) {
                    geometry::Vec3 a{}, b{};
                    constexpr int64_t kGyroLagNs = 16'000'000;
                    if (geometry::stabilizerEngine().rawIntegratedAt(job.t - kGyroLagNs, a) &&
                        geometry::stabilizerEngine().rawIntegratedAt(previous.t - kGyroLagNs, b)) {
                        gdx = -(a.y - b.y) * focal;
                        gdy = (a.x - b.x) * focal;
                        gyroOk = std::isfinite(gdx) && std::isfinite(gdy);
                    }
                    constexpr int64_t kRollLeadNs = 4'000'000;  // roll lines up 4 ms the other way (same clips)
                    if (geometry::stabilizerEngine().rawIntegratedAt(job.t + kRollLeadNs, a) &&
                        geometry::stabilizerEngine().rawIntegratedAt(previous.t + kRollLeadNs, b)) {
                        gdr = -(a.z - b.z);
                        rollOk = std::isfinite(gdr);
                    }
                }
                geometry::imagePathLog().add(previous.t, job.t, r.dx * job.block, r.dy * job.block, r.rotation, r.confidence,
                                             r.valid, geometry::imageStabSettings().minConfidence,
                                             geometry::imageStabSettings().hold, gdx, gdy, gyroOk, job.block, gdr,
                                             rollOk);
                auto& diag = geometry::stabilizerDiag();
                if (diag.active()) {
                    char row[160];
                    std::snprintf(row, sizeof row, "M,%lld,%lld,%.3f,%.3f,%.6f,%.3f,%d,%.2f",
                                  static_cast<long long>(job.t), static_cast<long long>(previous.t),
                                  r.valid ? r.dx * job.block : 0.0f, r.valid ? r.dy * job.block : 0.0f,
                                  r.valid ? r.rotation : 0.0f, r.valid ? r.confidence : 0.0f, r.tracked, ms);
                    diag.vendor(row);
                }
            }
            previous = std::move(job);
            havePrevious = true;
        }
    }

    // debug.rawr.img_dump=1: every thumbnail to the app's private files (adb exec-out run-as <pkg> cat files/...),
    // so tracker changes can be replayed offline on the phone's real thumbnails. Debug only; at most 3000 frames
    // (~50 s, ~600 MB) per file; a new file whenever the stream restarts or jumps by more than 0.5 s.
    void dumpThumbnail(const Job& job) {
        char value[PROP_VALUE_MAX] = {};
        const bool on = __system_property_get("debug.rawr.img_dump", value) > 0 && value[0] == '1';
        if (!on) {
            if (dumpFile_) {
                std::fclose(dumpFile_);
                dumpFile_ = nullptr;
            }
            return;
        }
        if (dumpFile_ && (job.t < dumpLastT_ || job.t - dumpLastT_ > 500'000'000 || dumpFrames_ >= 3000)) {
            std::fclose(dumpFile_);
            dumpFile_ = nullptr;
        }
        if (!dumpFile_) {
            if (dumpFrames_ >= 3000 && job.t - dumpLastT_ <= 500'000'000) return;  // capped: wait for the next recording
            char path[256];
            std::snprintf(path, sizeof path, "/data/data/x17u.rawr.camera.debug/files/thumbs_%lld.bin",
                          static_cast<long long>(job.t));
            dumpFile_ = std::fopen(path, "wb");
            dumpFrames_ = 0;
            if (!dumpFile_) return;
        }
        const int64_t t = job.t;
        const int32_t dims[3] = {int32_t(job.w), int32_t(job.h), int32_t(job.block)};
        std::fwrite(&t, sizeof t, 1, dumpFile_);
        std::fwrite(dims, sizeof dims, 1, dumpFile_);
        std::fwrite(job.pixels.data(), 1, job.pixels.size(), dumpFile_);
        dumpLastT_ = job.t;
        ++dumpFrames_;
    }
    std::FILE* dumpFile_ = nullptr;
    int64_t dumpLastT_ = 0;
    int dumpFrames_ = 0;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Job> queue_;
    bool stop_ = false;
    bool restart_ = false;
    std::thread thread_;
};

}  // namespace rawrcam::video
