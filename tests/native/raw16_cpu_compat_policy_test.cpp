// Where a RAW16 geometry has no usable GPU ingress (pipeline/Raw16CpuCompatPolicy.h): the Xiaomi 15's
// 14 mm 50 MP width, unless debug.rawr.raw16_cpu_compat forces it on ('1') or off ('0').
#include <cassert>
#include <cstdint>
#include <iostream>

#include "pipeline/Raw16CpuCompatPolicy.h"

using rawrcam::pipeline::raw16CpuCompat;

int main() {
    // Xiaomi 15, 14 mm 50 MP (4080 px of RAW16): on by default, and the property can still turn it off.
    assert(raw16CpuCompat("dada", 4080u, '\0'));
    assert(raw16CpuCompat("dada", 4080u, '1'));
    assert(!raw16CpuCompat("dada", 4080u, '0'));
    // The same device's 23 mm DCG and tele read RAW10 at 4096: they keep the GPU path.
    assert(!raw16CpuCompat("dada", 4096u, '\0'));
    // Any other device: off unless opted in by hand. Only the exact codename matches.
    for (const char* device : {"", "other", "dada_eea", "dad", "DADA"}) {
        assert(!raw16CpuCompat(device, 4080u, '\0'));
        assert(raw16CpuCompat(device, 4080u, '1'));
        assert(!raw16CpuCompat(device, 4080u, '0'));
        // Any other value is "unset".
        assert(!raw16CpuCompat(device, 4080u, 'x'));
    }
    // The 50 MP capture geometry (8160 px) and the widths around it are untouched.
    for (uint32_t width : {0u, 1024u, 2048u, 4096u, 8160u, 8161u}) {
        assert(!raw16CpuCompat("dada", width, '\0'));
        assert(raw16CpuCompat("dada", width, '1'));
        assert(!raw16CpuCompat("dada", width, '0'));
    }
    std::cout << "raw16_cpu_compat_policy_test: ok\n";
    return 0;
}
