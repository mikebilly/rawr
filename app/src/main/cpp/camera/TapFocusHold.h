#pragma once

#include <atomic>

namespace rawrcam::camera {

// Rawr 17U fork: how long a tap's focus holds in continuous AF before AF goes back to the whole frame
// (Settings > Capture > Tap focus holds for); 0 = until the next tap. Ported from apos-fandango's Rawr X14U
// (dd8556fa), where it sits with the face options.
inline std::atomic<int>& tapFocusHoldMs() {
    static std::atomic<int> value{4000};
    return value;
}

}  // namespace rawrcam::camera
