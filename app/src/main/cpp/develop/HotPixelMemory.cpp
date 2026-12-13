#include "develop/HotPixelMemory.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>

namespace rawrcam::develop::HotPixelMemory {
namespace {

// Sites kept per camera and size; past it the sites seen least are dropped.
constexpr std::size_t kMaxSites = 16384;
constexpr std::uint32_t kMagic = 0x52484d31u;  // "RHM1"

struct Store {
    std::unordered_map<std::uint64_t, std::uint8_t> hits;  // (y << 32 | x) -> bursts that found it
    bool loaded = false;
};

std::mutex& lock() {
    static std::mutex m;
    return m;
}
std::map<std::string, Store>& stores() {
    static std::map<std::string, Store> s;
    return s;
}

// The app's own files folder, from the process name (the package; a ":service" suffix dropped).
std::string directory() {
    static const std::string dir = [] {
        std::string name;
        if (std::FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
            char buf[256] = {0};
            const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
            std::fclose(f);
            name.assign(buf, strnlen(buf, n));
        }
        name = name.substr(0, name.find(':'));
        return name.empty() ? std::string() : "/data/user/0/" + name + "/files";
    }();
    return dir;
}

std::string key(const std::string& cameraId, std::uint32_t w, std::uint32_t h) {
    std::string safe;
    for (char c : cameraId) safe += (std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
    return safe + "_" + std::to_string(w) + "x" + std::to_string(h);
}

std::string path(const std::string& k) {
    const auto dir = directory();
    return dir.empty() ? std::string() : dir + "/hot_pixels_" + k + ".bin";
}

Store& load(const std::string& k) {
    Store& s = stores()[k];
    if (s.loaded) return s;
    s.loaded = true;
    const auto p = path(k);
    if (p.empty()) return s;
    std::ifstream in(p, std::ios::binary);
    std::uint32_t magic = 0, count = 0;
    if (!in.read(reinterpret_cast<char*>(&magic), 4) || magic != kMagic) return s;
    if (!in.read(reinterpret_cast<char*>(&count), 4)) return s;
    for (std::uint32_t i = 0; i < count && i < kMaxSites; ++i) {
        std::uint64_t site = 0;
        std::uint8_t hit = 0;
        if (!in.read(reinterpret_cast<char*>(&site), 8) || !in.read(reinterpret_cast<char*>(&hit), 1)) break;
        s.hits[site] = hit;
    }
    return s;
}

void save(const std::string& k, const Store& s) {
    const auto p = path(k);
    if (p.empty()) return;
    std::ofstream out(p + ".tmp", std::ios::binary | std::ios::trunc);
    if (!out) return;
    const std::uint32_t count = std::uint32_t(s.hits.size());
    out.write(reinterpret_cast<const char*>(&kMagic), 4);
    out.write(reinterpret_cast<const char*>(&count), 4);
    for (const auto& [site, hit] : s.hits) {
        out.write(reinterpret_cast<const char*>(&site), 8);
        out.write(reinterpret_cast<const char*>(&hit), 1);
    }
    out.close();
    if (out) std::rename((p + ".tmp").c_str(), p.c_str());
}

}  // namespace

void learn(const std::string& cameraId, std::uint32_t width, std::uint32_t height, const std::vector<std::int32_t>& found) {
    if (found.size() < 2 || width == 0 || height == 0) return;
    std::lock_guard<std::mutex> guard(lock());
    const auto k = key(cameraId, width, height);
    Store& s = load(k);
    for (std::size_t i = 0; i + 1 < found.size(); i += 2) {
        const std::int32_t x = found[i], y = found[i + 1];
        if (x < 0 || y < 0 || std::uint32_t(x) >= width || std::uint32_t(y) >= height) continue;
        auto& hit = s.hits[(std::uint64_t(std::uint32_t(y)) << 32) | std::uint32_t(x)];
        if (hit < 255) ++hit;
    }
    if (s.hits.size() > kMaxSites) {
        std::vector<std::pair<std::uint64_t, std::uint8_t>> all(s.hits.begin(), s.hits.end());
        std::nth_element(all.begin(), all.begin() + kMaxSites, all.end(),
                         [](const auto& a, const auto& b) { return a.second > b.second; });
        all.resize(kMaxSites);
        s.hits = {all.begin(), all.end()};
    }
    save(k, s);
}

std::vector<std::int32_t> sites(const std::string& cameraId, std::uint32_t width, std::uint32_t height, int minHits) {
    std::vector<std::int32_t> out;
    if (width == 0 || height == 0) return out;
    std::lock_guard<std::mutex> guard(lock());
    const Store& s = load(key(cameraId, width, height));
    for (const auto& [site, hit] : s.hits) {
        if (hit < minHits) continue;
        out.push_back(std::int32_t(site & 0xffffffffu));
        out.push_back(std::int32_t(site >> 32));
    }
    return out;
}

}  // namespace rawrcam::develop::HotPixelMemory
