// CPU alignment feed for AndroidBurstCoordinator::setExternalFlow, shared by the replay and the device check tools. The merge asks
// for companions in ascending order; a worker thread aligns them from the other end (descending), so the two meet in the middle.
#pragma once

#include <rawr/raw_align_cpu/RextureCpuAligner.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

// fetch() never waits: a frame whose flow is ready is taken from the CPU, any other is claimed by the GPU (the worker skips
// claimed frames).
class CpuAlignFeed {
   public:
    // raw: one pointer per frame (the caller keeps the pixels alive for the life of the feed).
    CpuAlignFeed(std::vector<const std::uint16_t*> raw, std::vector<std::array<float, 4>> black, std::vector<float> white,
                 std::uint32_t ref, int width, int height, int threads)
        : raw_(std::move(raw)), ref_(ref), aligner_(width, height, black[ref].data(), white[ref], threads), flows_(raw_.size()),
          state_(new std::atomic<int>[raw_.size()]), usable_(raw_.size(), false) {
        for (std::size_t i = 0; i < raw_.size(); ++i) usable_[i] = i != ref && black[i] == black[ref] && white[i] == white[ref];
    }
    ~CpuAlignFeed() {
        if (worker_.joinable()) worker_.join();
    }
    void begin(float alpha, float beta) {
        if (worker_.joinable()) worker_.join();   // a repeated run starts over
        for (std::size_t i = 0; i < raw_.size(); ++i) state_[i] = kFree;
        cpuFrames_ = 0;
        cpuMs_ = 0.0;
        gpuFrames_ = 0;
        aligner_.setReference(raw_[ref_]);
        aligner_.setNoise(alpha, beta);
        worker_ = std::thread([this] {
            for (std::size_t k = raw_.size(); k-- > 0;) {
                if (!usable_[k]) continue;
                int expected = kFree;
                if (!state_[k].compare_exchange_strong(expected, kComputing)) continue;   // the GPU has it
                const auto t0 = std::chrono::steady_clock::now();
                aligner_.prepare(raw_[k]);
                std::vector<float> flow;
                int gw = 0, gh = 0;
                aligner_.align(flow, gw, gh);
                cpuMs_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                flows_[k] = std::move(flow);
                gridW_ = gw;
                gridH_ = gh;
                expected = kComputing;
                if (state_[k].compare_exchange_strong(expected, kReady)) ++cpuFrames_;   // else the GPU took it meanwhile
            }
        });
    }
    const float* fetch(std::uint32_t frame, std::uint32_t gw, std::uint32_t gh) {
        if (frame >= raw_.size() || !usable_[frame]) return nullptr;
        int expected = kFree;
        if (state_[frame].compare_exchange_strong(expected, kGpu)) { ++gpuFrames_; return nullptr; }
        if (expected == kComputing && state_[frame].compare_exchange_strong(expected, kGpu)) { ++gpuFrames_; return nullptr; }
        if (state_[frame].load() != kReady) { ++gpuFrames_; return nullptr; }
        if (std::uint32_t(gridW_) != gw || std::uint32_t(gridH_) != gh) return nullptr;
        return flows_[frame].data();
    }
    void report() const {
        std::cerr << "cpu_align cpu_frames=" << cpuFrames_ << " gpu_frames=" << gpuFrames_ << " cpu_ms_total=" << cpuMs_ << '\n';
    }

   private:
    static constexpr int kFree = 0, kComputing = 1, kReady = 2, kGpu = 3;
    std::vector<const std::uint16_t*> raw_;
    std::uint32_t ref_;
    rawr::raw_align_cpu::RextureCpuAligner aligner_;
    std::vector<std::vector<float>> flows_;
    std::unique_ptr<std::atomic<int>[]> state_;
    std::vector<bool> usable_;
    std::thread worker_;
    std::atomic<int> cpuFrames_{0}, gpuFrames_{0};
    int gridW_ = 0, gridH_ = 0;
    double cpuMs_ = 0.0;
};
