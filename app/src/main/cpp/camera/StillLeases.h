#pragma once

#include <atomic>

namespace rawrcam::camera {

// Still captures in flight that collect frames off the repeating stream (ZSL, merge: CameraControlSurface's still
// leases). The controller reads it too: no lens restart (parked-lens drop, range restart, swap, trim) may cut one short.
inline std::atomic<unsigned>& stillCapturesInFlight() {
    static std::atomic<unsigned> count{0};
    return count;
}

}  // namespace rawrcam::camera
