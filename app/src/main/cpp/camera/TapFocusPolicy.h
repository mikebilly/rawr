#pragma once

#include <cstdint>
#include <optional>

namespace rawrcam::camera {

// Native AF region lifetime. Locked AF has no deadline; a new tap replaces the
// continuous-AF dwell. Resource retirement and mode changes cancel the timer.
class TapFocusPolicy final {
   public:
    // [holdMs]: how long a continuous-AF tap holds (4 s by default); 0 = until the next tap.
    // Rawr 17U fork: from apos-fandango's Rawr X14U (dd8556fa, "Tap focus holds for").
    void acceptedTap(bool continuous, int64_t nowMs, int holdMs = 4000) {
        deadline_ = continuous && holdMs > 0 ? std::optional<int64_t>{nowMs + holdMs} : std::nullopt;
    }
    void clear() { deadline_.reset(); }
    bool shouldClear(int64_t nowMs) {
        if (!deadline_ || nowMs < *deadline_) return false;
        deadline_.reset();
        return true;
    }

   private:
    std::optional<int64_t> deadline_;
};

}  // namespace rawrcam::camera
