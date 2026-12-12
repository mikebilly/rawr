#include "capture/multiframe/CpuAlignPolicy.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace rawrcam::capture::multiframe {
namespace {
long readNumber(const std::string& path) {
    std::ifstream in(path);
    long value = -1;
    return (in >> value) ? value : -1;
}
}  // namespace

CpuAlignPolicy::Decision CpuAlignPolicy::decide(Mode mode, int forcedThreads, double gpuMsPerMegapixel, int fastCores) {
    const int auto_ = std::min(kMaxThreads, std::max(fastCores, 1));
    if (mode == Mode::Off) return {false, 0, "off by property"};
    if (mode == Mode::On) return {true, forcedThreads > 0 ? std::min(forcedThreads, 8) : auto_, "on by property"};
    if (fastCores < kMinFastCores) return {false, 0, "fewer than two fast cores"};
    if (gpuMsPerMegapixel < 0.0) return {false, 0, "GPU alignment cost not measured yet"};
    if (gpuMsPerMegapixel < kGateMsPerMegapixel) return {false, 0, "GPU alignment is fast"};
    return {true, auto_, "GPU alignment is slow"};
}

double CpuAlignPolicy::blend(double previous, double sample) {
    if (!(sample > 0.0)) return previous;
    return previous < 0.0 ? sample : 0.6 * previous + 0.4 * sample;
}

int CpuAlignPolicy::fastCoreCount() {
    std::vector<long> capacity, frequency;
    for (int cpu = 0; cpu < 32; ++cpu) {
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
        const long freq = readNumber(base + "/cpufreq/cpuinfo_max_freq");
        const long cap = readNumber(base + "/cpu_capacity");
        if (freq < 0 && cap < 0) {
            if (cpu > 0) break;
            continue;
        }
        capacity.push_back(cap);
        frequency.push_back(freq);
    }
    const bool haveCapacity = !capacity.empty() && *std::max_element(capacity.begin(), capacity.end()) > 0;
    const auto& metric = haveCapacity ? capacity : frequency;
    if (metric.empty()) return 0;
    const long top = *std::max_element(metric.begin(), metric.end());
    if (top <= 0) return 0;
    return int(std::count_if(metric.begin(), metric.end(), [&](long v) { return v * 10 >= top * 6; }));
}

CpuAlignPolicy::Mode CpuAlignPolicy::modeFromProperty(int& forcedThreads, bool& propertySet) {
    forcedThreads = 0;
    propertySet = false;
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.rawr.mf_cpu_align", value) <= 0) return Mode::Auto;
    if (!std::strcmp(value, "auto") || value[0] == '\0') return Mode::Auto;
    if (!std::strcmp(value, "off") || !std::strcmp(value, "0")) {
        propertySet = true;
        return Mode::Off;
    }
    if (!std::strcmp(value, "on")) {
        propertySet = true;
        return Mode::On;
    }
    const int n = std::atoi(value);
    if (n >= 1) {
        forcedThreads = std::min(n, 8);
        propertySet = true;
        return Mode::On;
    }
#endif
    return Mode::Auto;
}

CpuAlignPolicy::Mode CpuAlignPolicy::modeFromSetting(std::uint32_t id) {
    return id == 1u ? Mode::On : (id == 2u ? Mode::Off : Mode::Auto);
}

CpuAlignPolicy& CpuAlignPolicy::instance() {
    static CpuAlignPolicy policy;
    return policy;
}

void CpuAlignPolicy::setStoragePath(std::string path) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = std::move(path);
    loaded_ = false;
}

void CpuAlignPolicy::loadLocked() {
    if (loaded_) return;
    loaded_ = true;
    ema_ = -1.0;
    if (path_.empty()) return;
    std::ifstream in(path_);
    double value = -1.0;
    if (in >> value && value > 0.0 && value < 1.0e6) ema_ = value;
}

void CpuAlignPolicy::recordGpuAlignment(double msPerMegapixel) {
    std::lock_guard<std::mutex> lock(mutex_);
    loadLocked();
    ema_ = blend(ema_, msPerMegapixel);
    if (path_.empty() || !(ema_ > 0.0)) return;
    std::ofstream out(path_, std::ios::trunc);
    out << ema_ << '\n';
}

double CpuAlignPolicy::gpuMsPerMegapixel() {
    std::lock_guard<std::mutex> lock(mutex_);
    loadLocked();
    return ema_;
}

CpuAlignPolicy::Decision CpuAlignPolicy::decideNow(std::uint32_t settingId) {
    int forced = 0;
    bool propertySet = false;
    const Mode property = modeFromProperty(forced, propertySet);
    const Mode mode = resolve(propertySet, property, modeFromSetting(settingId));
    return decide(mode, propertySet ? forced : 0, gpuMsPerMegapixel(), fastCoreCount());
}

}  // namespace rawrcam::capture::multiframe
