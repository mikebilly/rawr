#pragma once

#include <cstdint>
#include <string_view>

namespace rawrcam::pipeline {

// RAW16 geometries whose GPU ingress is known to be unusable on a validated device, so every frame
// reads through the CPU upload instead. Matched by ro.product.device and the RAW width; everywhere
// else the RAW16 ingress is exactly what it was before this policy.
//
// `debug.rawr.raw16_cpu_compat` overrides this on any device: "1" everywhere, "0" nowhere.
// `setting` is that property's first character, or '\0' when it is unset.
//
// Validated:
// - Xiaomi 15 ("dada": 24129PN74G/I/C, Adreno 830, driver 7cd9369a93), 14 mm at 50 MP. The Vulkan
//   driver refuses every RAW16 AHB (vulkan/GlesRawBridgePolicy.h), and the GLES bridge that carries
//   the RAW16 fallback there packs zeroed frames in this geometry (DENSE_STAGE_PROBE rawMin=0
//   rawMax=0, black preview). 4080 is the 14 mm's full RAW width; the 23 mm DCG and the tele read
//   RAW10 at 4096 and keep the GPU path.
[[nodiscard]] inline bool raw16CpuCompat(std::string_view productDevice, uint32_t rawWidth,
                                         char setting) noexcept {
    if (setting == '1') return true;
    if (setting == '0') return false;
    return productDevice == "dada" && rawWidth == 4080u;
}

// The reason the CPU ingress line reports when this policy latched it.
inline constexpr const char* kRaw16CpuCompatReason = "dada_raw16_4080_compat";

}  // namespace rawrcam::pipeline
