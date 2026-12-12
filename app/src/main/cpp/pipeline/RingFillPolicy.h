#pragma once

#include <sys/system_properties.h>

namespace rawrcam::pipeline {

// The multiframe ring copies a buffer-direct frame straight from its import buffer: one GPU copy per frame instead
// of the bridge copy plus the ring's copy of the bridge, and no bridge images while every frame is buffer-direct.
// Frames without an import buffer (RAW10 unpack, block-CFA remosaic, failed imports) still go through the bridge,
// allocated on the first such frame. debug.rawr.ring_from_buffer=0 restores the bridge for every frame (A/B).
inline bool ringFromImportBuffer() {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get("debug.rawr.ring_from_buffer", value) <= 0 || value[0] != '0';
}

}  // namespace rawrcam::pipeline
