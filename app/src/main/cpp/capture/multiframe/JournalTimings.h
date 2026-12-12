#pragma once

namespace rawrcam::capture::multiframe {

// How long the burst journal (the RAW frames saved for recovery) took, for the JPEG's TIMINGS block. Written while the
// merge runs; the outputs wait for it.
struct JournalTimings {
    bool valid = false;
    double totalMs = 0.0;
    double readbackMs = 0.0;     // reading the frames off the GPU (0 when they were on the CPU already)
    bool gpuReadback = false;    // frames came from GPU images (the live ring)
    bool cachedReadback = false;  // ... through CPU-cached memory
};

}  // namespace rawrcam::capture::multiframe
