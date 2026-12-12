#pragma once
#include <atomic>

namespace rawrcam::video {
// Rawr 17U fork: the last recorded frame's processing path for the diagnostics (CHECKPOINT videoPath=...): "fast" on
// the 17U fast path, else the reason the full path was taken (highlight, denoise, fcc_defringe, dcp, geometry, zoom,
// ...), "-" when no frame was recorded since the app started. Release builds cannot read the logcat, where
// VIDEO_FAST_PATH says the same, so a user's diagnostics file carries it this way. Points to string literals only.
inline std::atomic<const char*>& videoPathState() noexcept {
    static std::atomic<const char*> state{"-"};
    return state;
}
}  // namespace rawrcam::video
