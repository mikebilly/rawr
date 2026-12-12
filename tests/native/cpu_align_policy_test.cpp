// The CPU-alignment gate: it must stay off on a fast GPU and with too few fast cores, switch on where the GPU's alignment is slow,
// and honour the property overrides; the learned cost is an exponential average that survives a restart.
#include "capture/multiframe/CpuAlignPolicy.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

using rawrcam::capture::multiframe::CpuAlignPolicy;
using Mode = CpuAlignPolicy::Mode;

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
}  // namespace

int main() {
    // Auto: the GPU's own cost decides.
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, -1.0, 8).enabled, "unknown cost: GPU aligns");
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, 1.7, 8).enabled, "V2562-like cost: GPU aligns");
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, 2.2, 8).enabled, "V2562 hot: GPU aligns");
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, 2.99, 8).enabled, "just under the gate: GPU aligns");
    expect(CpuAlignPolicy::decide(Mode::Auto, 0, 3.0, 8).enabled, "at the gate: CPU aligns");
    const auto slow = CpuAlignPolicy::decide(Mode::Auto, 0, 80.0, 8);
    expect(slow.enabled && slow.threads == 4, "Mali-like cost: CPU aligns with 4 threads");
    expect(CpuAlignPolicy::decide(Mode::Auto, 0, 80.0, 3).threads == 3, "threads follow the fast cores");
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, 80.0, 1).enabled, "one fast core is not enough");
    expect(!CpuAlignPolicy::decide(Mode::Auto, 0, 80.0, 0).enabled, "no core information: stay on the GPU");
    // Overrides.
    expect(!CpuAlignPolicy::decide(Mode::Off, 0, 80.0, 8).enabled, "off wins over a slow GPU");
    expect(CpuAlignPolicy::decide(Mode::On, 0, 0.5, 8).enabled, "on wins over a fast GPU");
    expect(CpuAlignPolicy::decide(Mode::On, 2, 0.5, 8).threads == 2, "forced thread count");
    expect(CpuAlignPolicy::decide(Mode::On, 99, 0.5, 8).threads == 8, "forced thread count is capped");
    // Setting and property.
    expect(CpuAlignPolicy::modeFromSetting(0) == Mode::Auto, "setting 0 = Auto");
    expect(CpuAlignPolicy::modeFromSetting(1) == Mode::On, "setting 1 = always on");
    expect(CpuAlignPolicy::modeFromSetting(2) == Mode::Off, "setting 2 = off");
    expect(CpuAlignPolicy::modeFromSetting(7) == Mode::Auto, "unknown setting reads as Auto");
    expect(CpuAlignPolicy::resolve(false, Mode::Off, Mode::On) == Mode::On, "no property: the setting decides");
    expect(CpuAlignPolicy::resolve(true, Mode::Off, Mode::On) == Mode::Off, "a set property overrides the setting");
    {
        int forced = -1;
        bool propertySet = true;
        const auto mode = CpuAlignPolicy::modeFromProperty(forced, propertySet);   // host build: no property
        expect(mode == Mode::Auto && forced == 0 && !propertySet, "no property on the host");
    }
    // Average.
    expect(CpuAlignPolicy::blend(-1.0, 10.0) == 10.0, "first sample");
    expect(std::abs(CpuAlignPolicy::blend(10.0, 20.0) - 14.0) < 1e-9, "blend 0.6 / 0.4");
    expect(CpuAlignPolicy::blend(10.0, -5.0) == 10.0, "a bad sample is ignored");
    // Persistence.
    const std::string path = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") + "/cpu_align_policy_test.txt";
    std::remove(path.c_str());
    {
        CpuAlignPolicy policy;
        policy.setStoragePath(path);
        expect(policy.gpuMsPerMegapixel() < 0.0, "nothing stored yet");
        policy.recordGpuAlignment(50.0);
        policy.recordGpuAlignment(100.0);
        expect(std::abs(policy.gpuMsPerMegapixel() - 70.0) < 1e-6, "average of two samples");
    }
    {
        CpuAlignPolicy policy;
        policy.setStoragePath(path);
        expect(std::abs(policy.gpuMsPerMegapixel() - 70.0) < 1e-3, "restored after a restart");
    }
    std::remove(path.c_str());
    expect(CpuAlignPolicy::fastCoreCount() >= 0, "core count is readable");
    if (failures == 0) std::printf("cpu_align_policy_test: ok\n");
    return failures == 0 ? 0 : 1;
}
