#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include "capture/multiframe/FrozenBurst.h"

namespace rawrcam::capture::multiframe {

// Post-shutter frames for an HDR+ bracketed capture: what to request from
// the camera. Exposure/sensitivity are the reference ZSL frame's
// CaptureResult values; the camera owner converts them to its request
// coordinate and applies evOffsets per frame (> 0: long frames over the
// underexposed burst; <= 0: older dark-frame captures).
struct BracketPlan {
    std::uint64_t requestId = 0;  // tags the one-shot requests (optimizedStillRequestId)
    std::int64_t baseExposureTimeNs = 0;
    std::int32_t baseSensitivity = 0;
    std::vector<float> evOffsets;
};

// Hands tagged frames from the frame lane (as single-frame frozen
// bursts, pinned in the ZSL ring) to the spool worker, which waits for them
// with a deadline before the burst is made durable. Thread-safe.
class BracketCollector final {
   public:
    // onDone runs once, when the last frame arrives, the collector is
    // abandoned, or the spool worker stops waiting (the user may move).
    BracketCollector(std::uint64_t requestId, std::uint32_t expected, std::function<void()> onDone = {})
        : requestId_(requestId), expected_(expected), onDone_(std::move(onDone)) {}
    ~BracketCollector() { doneLocked(); }  // dropped unconsumed: never leave a hold open
    BracketCollector(const BracketCollector&) = delete;
    BracketCollector& operator=(const BracketCollector&) = delete;
    std::uint64_t requestId() const noexcept { return requestId_; }
    std::uint32_t expected() const noexcept { return expected_; }
    // False once full or closed (the caller drops the frame and its pin).
    bool offer(FrozenBurst&& frame) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_ || frames_.size() >= expected_) return false;
            frames_.push_back(std::move(frame));
            lastOffer_ = std::chrono::steady_clock::now();
            if (frames_.size() >= expected_) doneLocked();
        }
        changed_.notify_all();
        return true;
    }
    // Camera submit failed or the capture was cancelled: stop waiting.
    void abandon() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
            doneLocked();
        }
        changed_.notify_all();
    }
    bool full() {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_.size() >= expected_;
    }
    // Waits until every expected frame arrived, the collector was abandoned,
    // or the deadline passed; closes it and returns what arrived (possibly
    // a partial set).
    std::vector<FrozenBurst> take(std::chrono::steady_clock::time_point deadline) {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_until(lock, deadline, [&] { return closed_ || frames_.size() >= expected_; });
        closed_ = true;
        doneLocked();
        return std::move(frames_);
    }

    // Like take(), but once frames have started arriving it stops waiting when none comes for [idle]: a burst
    // that lost a frame ends shortly after its last one instead of at the deadline.
    std::vector<FrozenBurst> takeUntilIdle(std::chrono::steady_clock::time_point deadline,
                                           std::chrono::milliseconds idle) {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!closed_ && frames_.size() < expected_) {
            auto until = deadline;
            if (!frames_.empty()) until = std::min(until, lastOffer_ + idle);
            if (std::chrono::steady_clock::now() >= until) break;
            const auto seen = frames_.size();
            changed_.wait_until(lock, until, [&] { return closed_ || frames_.size() != seen; });
        }
        closed_ = true;
        doneLocked();
        return std::move(frames_);
    }

   private:
    void doneLocked() {
        if (done_) return;
        done_ = true;
        if (onDone_) onDone_();
    }
    const std::uint64_t requestId_;
    const std::uint32_t expected_;
    const std::function<void()> onDone_;
    bool done_ = false;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool closed_ = false;
    std::chrono::steady_clock::time_point lastOffer_{};
    std::vector<FrozenBurst> frames_;
};

}  // namespace rawrcam::capture::multiframe
