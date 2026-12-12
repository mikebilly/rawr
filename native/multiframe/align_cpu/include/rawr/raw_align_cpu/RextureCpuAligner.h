#pragma once
#include <cstdint>
#include <memory>
#include <vector>

namespace rawr::raw_align_cpu {

// Rexture's alignment of one companion frame against the reference on the CPU: the finest-level flow the GPU alignment
// levels would produce. One frame at a time; the calls of one object must not overlap (they share a worker pool).
class RextureCpuAligner final {
   public:
    // black: per raster phase (y & 1) * 2 + (x & 1); white: the frames' white level; threads: worker pool size.
    RextureCpuAligner(int width, int height, const float black[4], float white, int threads);
    ~RextureCpuAligner();
    RextureCpuAligner(const RextureCpuAligner&) = delete;
    RextureCpuAligner& operator=(const RextureCpuAligner&) = delete;

    // The reference frame's alignment pyramid. raw is only read during the call.
    void setReference(const std::uint16_t* raw);
    // The noise model of the merge; needs the reference. Does not use the worker pool.
    void setNoise(float alpha, float beta);
    // A companion's alignment pyramid. raw is only read during the call.
    void prepare(const std::uint16_t* raw);
    // Aligns the prepared companion: gridW x gridH cells, x and y per cell, in full-resolution pixels.
    void align(std::vector<float>& flow, int& gridW, int& gridH);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rawr::raw_align_cpu
