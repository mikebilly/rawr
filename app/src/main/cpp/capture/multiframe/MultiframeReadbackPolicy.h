#pragma once

#include <sys/system_properties.h>

namespace rawrcam::capture::multiframe {

// Multiframe copy savings, all byte-identical:
// - readbacks (journal frames, base and merged DNG) land in CPU-cached memory;
// - the live journal writes each frame straight from that mapped memory (no copy into a vector);
// - the base DNG comes from the journal file instead of a GPU upload + readback of the same frame;
// - frames reloaded from the journal are read straight into the GPU upload buffer.
// debug.rawr.mf_copy_fixes=0 restores the previous copies for A/B timing.
inline bool multiframeCopyFixes() {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get("debug.rawr.mf_copy_fixes", value) <= 0 || value[0] != '0';
}

// Journal-backed bursts: after each frame load, ask the kernel to start reading the next few frames from storage
// (posix_fadvise WILLNEED), so they come from the page cache instead of stalling the merge on flash reads.
// debug.rawr.journal_readahead=0 turns it off for A/B timing.
inline bool multiframeJournalReadahead() {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get("debug.rawr.journal_readahead", value) <= 0 || value[0] != '0';
}

// The multiframe JPEG's demosaicer builds its GPU pipelines (and at 12 MP-class sizes its workspace) on another thread
// while the merge runs, instead of after it. debug.rawr.prewarm_demosaic=0 turns it off for A/B timing.
inline bool multiframePrewarmDemosaic() {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get("debug.rawr.prewarm_demosaic", value) <= 0 || value[0] != '0';
}

}  // namespace rawrcam::capture::multiframe
