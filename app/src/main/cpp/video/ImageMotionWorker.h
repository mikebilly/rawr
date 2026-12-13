#pragma once

// Rawr 17U fork: runs the image-motion tracker (video/ImageMotion.h) on its own thread, off the frame loop
// (debug.rawr.img_motion). FrameSubmitCoordinator hands it each recorded frame's thumbnail once the GPU has written
// it; the worker measures the motion from the previous thumbnail and logs it to the stabilisation diagnostic log as
//   M,row0mid_ns,previous_row0mid_ns,dx,dy,rotation,confidence,tracked,ms
// with dx/dy in RAW pixels (thumbnail pixels x block). Step 1: measurement only, nothing is corrected yet.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "geometry/ImagePath.h"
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
            if (havePrevious && previous.w == job.w && previous.h == job.h && job.t > previous.t &&
                job.t - previous.t < 120'000'000) {
                const auto start = std::chrono::steady_clock::now();
                const auto r = measureImageMotion(previous.pixels.data(), job.pixels.data(), job.w, job.h);
                const double ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                // The measured path for OIS + image stabilisation (geometry/ImagePath.h), in RAW px.
                geometry::imagePathLog().add(previous.t, job.t, r.dx * job.block, r.dy * job.block, r.rotation, r.confidence,
                                             r.valid, geometry::imageStabSettings().minConfidence,
                                             geometry::imageStabSettings().hold);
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

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Job> queue_;
    bool stop_ = false;
    bool restart_ = false;
    std::thread thread_;
};

}  // namespace rawrcam::video
