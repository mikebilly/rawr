#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
#include <amaze/Amaze.hpp>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace rawrcam::develop {

// AMaZE runs the fast large-tile path (PhotonCamera-derived passes, see native/raw_demosaic/amaze/shaders/fast) by default;
// `setprop debug.rawr.amaze_exact 1` selects the exact librtprocess-faithful path instead. The fast path is about twice
// as fast and about 0.02-0.1 dB PSNR below the exact one against ground truth.
inline void applyAmazeFastPolicy(::amaze::PipelineConfig& cfg) {
    bool exact = false;
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {};
    exact = __system_property_get("debug.rawr.amaze_exact", value) > 0 && value[0] == '1';
#endif
    cfg.fast = !exact;
    cfg.fastTile = 1024;  // about 42 MB of scratch, the same tile size PhotonCamera uses (512 is ~8% slower for ~12 MB)
}

}  // namespace rawrcam::develop
