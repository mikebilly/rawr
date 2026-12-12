#include "capture/multiframe/CpuFlowAligner.h"

#include <chrono>
#include <utility>

namespace rawrcam::capture::multiframe {
namespace {
double msSince(std::chrono::steady_clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
}
}  // namespace

CpuFlowAligner::CpuFlowAligner(Setup setup)
    : setup_(std::move(setup)),
      aligner_(int(setup_.width), int(setup_.height), setup_.black.data(), setup_.white, setup_.threads),
      state_(setup_.eligible.size(), State::Free),
      flow_(setup_.eligible.size()),
      grid_(setup_.eligible.size()) {
    worker_ = std::thread([this] { work(); });
}

CpuFlowAligner::~CpuFlowAligner() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void CpuFlowAligner::offerReference(const std::vector<std::uint8_t>& raw16) {
    if (raw16.size() != std::size_t(setup_.width) * setup_.height * 2u) return;
    const auto begin = std::chrono::steady_clock::now();
    aligner_.setReference(reinterpret_cast<const std::uint16_t*>(raw16.data()));
    bool tiles = false;
    float alpha = 0.0f, beta = 0.0f;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        referenceReady_ = true;
        stats_.referenceMs = msSince(begin);
        tiles = noiseKnown_ && !tilesReady_;
        alpha = alpha_;
        beta = beta_;
    }
    if (!tiles) return;
    aligner_.setNoise(alpha, beta);  // the merge began before the reference was in
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tilesReady_ = true;
    }
    changed_.notify_all();
}

void CpuFlowAligner::offer(std::size_t frame, const std::vector<std::uint8_t>& raw16) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Not a frame the merge is about to reach: it would only wait for the CPU.
        const bool ahead = !mergeStarted_ || frame > std::size_t(mergeCursor_) + 1u;
        if (stop_ || !referenceReady_ || busy_ || frame >= state_.size() || frame == setup_.reference ||
            !setup_.eligible[frame] || state_[frame] != State::Free || !ahead ||
            raw16.size() != std::size_t(setup_.width) * setup_.height * 2u)
            return;
        state_[frame] = State::Cpu;
        busy_ = true;
        current_ = frame;
    }
    const auto begin = std::chrono::steady_clock::now();
    aligner_.prepare(reinterpret_cast<const std::uint16_t*>(raw16.data()));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.prepareMs += msSince(begin);
        prepared_ = true;
    }
    changed_.notify_all();
}

void CpuFlowAligner::work() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        changed_.wait(lock, [&] { return stop_ || (prepared_ && tilesReady_); });
        if (stop_) return;
        const std::size_t frame = current_;
        lock.unlock();
        const auto begin = std::chrono::steady_clock::now();
        std::vector<float> flow;
        int gridW = 0, gridH = 0;
        aligner_.align(flow, gridW, gridH);
        lock.lock();
        stats_.alignMs += msSince(begin);
        flow_[frame] = std::move(flow);
        grid_[frame] = {gridW, gridH};
        state_[frame] = State::Ready;
        prepared_ = false;
        busy_ = false;
        changed_.notify_all();
    }
}

void CpuFlowAligner::begin(float alpha, float beta) {
    bool tiles = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        alpha_ = alpha;
        beta_ = beta;
        noiseKnown_ = true;
        tiles = referenceReady_ && !tilesReady_;
    }
    if (!tiles) return;
    aligner_.setNoise(alpha, beta);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tilesReady_ = true;
    }
    changed_.notify_all();
}

const float* CpuFlowAligner::fetch(std::uint32_t frame, std::uint32_t gridW, std::uint32_t gridH) {
    std::unique_lock<std::mutex> lock(mutex_);
    mergeStarted_ = true;
    mergeCursor_ = frame;
    if (frame >= state_.size()) return nullptr;
    if (state_[frame] == State::Free) state_[frame] = State::Gpu;
    if (state_[frame] == State::Cpu) {
        // Taken by the CPU and not finished: wait for it only when it can finish (the noise model and the reference
        // are in), which is the usual case since the journal reads ahead of the merge.
        if (!tilesReady_) {
            ++stats_.gpuFrames;  // its flow is simply not used
            return nullptr;
        }
        const auto begin = std::chrono::steady_clock::now();
        changed_.wait(lock, [&] { return stop_ || state_[frame] != State::Cpu; });
        stats_.waitMs += msSince(begin);
    }
    if (state_[frame] == State::Ready && std::uint32_t(grid_[frame][0]) == gridW &&
        std::uint32_t(grid_[frame][1]) == gridH) {
        ++stats_.cpuFrames;
        return flow_[frame].data();
    }
    ++stats_.gpuFrames;
    return nullptr;
}

CpuFlowAligner::Stats CpuFlowAligner::stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace rawrcam::capture::multiframe
