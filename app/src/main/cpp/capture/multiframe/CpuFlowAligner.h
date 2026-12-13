#pragma once
#include <rawr/raw_align_cpu/RextureCpuAligner.h>

#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace rawrcam::capture::multiframe {

// Rexture alignment on the CPU while the GPU merges (TRIAL). The burst journal already reads every frame back from the
// GPU; each frame it reads is offered here, and when the aligner is free the frame's alignment pyramid is built from
// that copy before the journal reuses the buffer. A worker then aligns it against the reference. The merge asks for a
// frame's flow when it reaches the frame: a finished one replaces the GPU alignment of that frame, a frame the CPU has
// not taken stays with the GPU. So the CPU only ever removes GPU work, and a slow or busy CPU costs nothing.
class CpuFlowAligner final {
   public:
    struct Setup {
        std::uint32_t width = 0, height = 0;
        std::array<float, 4> black{};  // per raster phase
        float white = 0.0f;
        std::uint32_t reference = 0;
        std::vector<bool> eligible;  // per frame: same levels and exposure as the reference
        int threads = 4;
    };
    struct Stats {
        std::uint32_t cpuFrames = 0, gpuFrames = 0;
        double referenceMs = 0.0, prepareMs = 0.0, alignMs = 0.0, waitMs = 0.0;
    };
    explicit CpuFlowAligner(Setup setup);
    ~CpuFlowAligner();
    CpuFlowAligner(const CpuFlowAligner&) = delete;
    CpuFlowAligner& operator=(const CpuFlowAligner&) = delete;

    // Journal thread. The pixels (packed RAW16) are only read during the call.
    void offerReference(const std::vector<std::uint8_t>& raw16);
    void offer(std::size_t frame, const std::vector<std::uint8_t>& raw16);

    // Merge thread. begin: the merge's noise model. fetch: the frame's flow if the CPU has (or is finishing) it, else
    // nullptr and the frame is the GPU's. The pointer stays valid for the life of this object.
    void begin(float alpha, float beta);
    const float* fetch(std::uint32_t frame, std::uint32_t gridW, std::uint32_t gridH);
    [[nodiscard]] Stats stats();

   private:
    enum class State : std::uint8_t { Free, Cpu, Ready, Gpu };
    void work();

    Setup setup_;
    rawr::raw_align_cpu::RextureCpuAligner aligner_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<State> state_;
    std::vector<std::vector<float>> flow_;
    std::vector<std::array<int, 2>> grid_;
    bool referenceReady_ = false, noiseKnown_ = false, tilesReady_ = false;
    float alpha_ = 0.0f, beta_ = 0.0f;
    bool busy_ = false, prepared_ = false, stop_ = false;
    std::size_t current_ = 0;
    std::uint32_t mergeCursor_ = 0;
    bool mergeStarted_ = false;
    Stats stats_{};
    std::thread worker_;
};

}  // namespace rawrcam::capture::multiframe
