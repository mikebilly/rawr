#pragma once
#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/zsl_ring/RawImageRing.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "color/FrameColorTransform.h"
#include "metadata/FrameMetadataSnapshot.h"
namespace rawrcam::capture::persistence {
class AcquiredRawJournal;
}
namespace rawrcam::capture::multiframe {
class BracketCollector;
class CpuFlowAligner;
struct FrozenBurst {
    // Live Rexture bursts (TRIAL): alignment on the CPU from the journal's frame copies; unset = all on the GPU.
    std::shared_ptr<CpuFlowAligner> cpuFlow;
    int cpuAlignedFrames = -1, gpuAlignedFrames = 0;  // set by the merge when cpuFlow was used
    std::shared_ptr<persistence::AcquiredRawJournal> acquiredJournal;
    std::shared_ptr<void> recoveryImages;  // Owns uploaded disk-backed inputs through the final GPU fence.
    std::unique_ptr<rawr::zsl_ring::RawImageRing::Snapshot> snapshot;
    // Pins of frames appended after the freeze (HDR+ bracket dark frames).
    std::vector<std::unique_ptr<rawr::zsl_ring::RawImageRing::Snapshot>> extraSnapshots;
    // Set while post-shutter bracket frames are still arriving; the spool
    // worker appends them before the burst becomes durable.
    std::shared_ptr<BracketCollector> pendingBracket;
    // Frames held outside the GPU (full-size bursts): fills the packed RAW16 of
    // frame i (buffer sized by the caller), once, when the burst is journaled;
    // frames[i].raw then carries only its ref. The source owns the camera
    // images until the burst is released.
    std::function<void(std::size_t, std::vector<std::uint8_t>&)> cpuFrame;
    // Journal-backed bursts (lazy load): makes frames[i].raw usable / drops it.
    // Unset: frames are resident.
    std::function<void(std::size_t)> loadFrame;
    std::function<void(std::size_t)> releaseFrame;
    // Reads frame i's packed RAW16 (width * height * 2 bytes) from the burst's durable journal file, for outputs that
    // need the bytes on the CPU anyway (the base DNG): no GPU upload + readback. Live bursts: valid once the journal
    // is durable (after awaitDurable). Unset: no journal to read.
    std::function<void(std::size_t, std::vector<std::uint8_t>&)> readJournalFrame;
    // Journal-backed bursts: one TIMINGS line about reloading frames from the journal onto the GPU (empty: none).
    std::function<std::string()> loadSummary;
    // Journal-backed: later loads read only rows [y0, y0 + rows) of each
    // frame (strip merge); drops every loaded frame. rows 0 = whole frames.
    std::function<void(std::uint32_t y0, std::uint32_t rows)> setRowWindow;
    // Journal-backed: copies frame i's whole packed RAW16 (width * 2 bytes per row) straight from the journal,
    // without the GPU. Used for the 200 MP base DNG. Unset otherwise.
    std::function<void(std::size_t, std::vector<std::uint8_t>&)> readFrameHost;
    // Live bursts merged while their journal is still being written: the ring pins may only be released once this
    // says the journal no longer reads the frames. Unset: release freely.
    std::function<bool()> pinsMayRelease;
    std::vector<rawr::zsl_ring::RawImageRef> refs;
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> frames;
    std::vector<rawrcam::metadata::FrameMetadataSnapshot> metadata;
    std::vector<rawrcam::color::FrameColorTransform> colors;
    std::uint32_t referenceIndex = 0;
    // Live ZSL capture only: this many trailing frames were collected after the shutter and cannot be the base.
    std::uint32_t rextureLongFrameCount = 0;
    // Full-size bursts start after the shutter press (a separate photo session can take ~0.6 s to open), so the
    // base is the sharpest of their first frames (FullSizeBaseFrame.h): the closest to the press without trusting
    // the first one, which the press can shake. The middle one would land the moment about half a burst later.
    bool pressWindowBase = false;
    // Their per-frame Bayer sharpness (NaN: not measured), index-aligned with frames.
    std::vector<float> pressWindowScores;
    rawrcam::metadata::FrameMetadataSnapshot referenceMetadata{};
    rawrcam::color::FrameColorTransform referenceColor{};
};
}  // namespace rawrcam::capture::multiframe
