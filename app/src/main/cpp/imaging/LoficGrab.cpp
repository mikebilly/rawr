#include "imaging/LoficGrab.h"

#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

namespace rawrcam::imaging {
namespace {

struct Frame {
    int64_t timestampNs = 0;
    std::vector<uint8_t> bytes;
    uint32_t width = 0, rows = 0;
};
struct Result {
    int64_t timestampNs = 0;
    int32_t iso = 0;
    int64_t exposureNs = 0;
    std::array<float, 3> neutral{0, 0, 0};
    std::vector<float> lensShading;
    uint32_t lensShadingCols = 0, lensShadingRows = 0;
};

std::mutex mutex;
std::condition_variable changed;
bool wanting = false;
bool sessionActive = false;
uint32_t viewfinderRows = 0;
std::deque<Frame> longs, shorts;  // a few recent frames of each while a grab is wanted
std::deque<Result> results;       // recent results, always (they arrive about a frame after the RAWs)

constexpr size_t kFrames = 3;
// Rawr 17U fork, LOFIC multi-frame: after a pair is taken the frames that follow it are kept too (up to followDepth
// pairs, oldest first), so a burst is made of consecutive frames instead of one in three.
constexpr size_t kFollowMax = 4;
size_t followDepth = 0;
bool following = false;

bool hasFrame(const std::deque<Frame>& list, int64_t timestampNs) {
    for (const auto& f : list)
        if (f.timestampNs == timestampNs) return true;
    return false;
}
constexpr size_t kResults = 16;

// A burst's frame: kept in order while there is room. A full list makes room only by dropping a front frame whose
// other half never came (lost on the way), once 150 ms have gone by.
void followKeep(std::deque<Frame>& list, const std::deque<Frame>& other, int64_t timestampNs, const uint8_t* data,
                size_t bytes, uint32_t width, uint32_t rows) {
    if (hasFrame(list, timestampNs)) return;
    if (list.size() >= followDepth) {
        if (list.empty() || hasFrame(other, list.front().timestampNs) ||
            timestampNs - list.front().timestampNs < 150'000'000)
            return;
        list.pop_front();
    }
    Frame f;
    f.timestampNs = timestampNs;
    f.width = width;
    f.rows = rows;
    f.bytes.assign(data, data + bytes);
    list.push_back(std::move(f));
}

void keep(std::deque<Frame>& list, int64_t timestampNs, const uint8_t* data, size_t bytes, uint32_t width,
          uint32_t rows) {
    Frame f;
    f.timestampNs = timestampNs;
    f.width = width;
    f.rows = rows;
    f.bytes.assign(data, data + bytes);
    list.push_back(std::move(f));
    while (list.size() > kFrames) list.pop_front();
}

}  // namespace

LoficGrab& LoficGrab::instance() {
    static LoficGrab grab;
    return grab;
}

void LoficGrab::request() {
    std::lock_guard<std::mutex> lock(mutex);
    longs.clear();
    shorts.clear();
    wanting = true;
    following = false;
}

void LoficGrab::follow(uint32_t depth) {
    std::lock_guard<std::mutex> lock(mutex);
    followDepth = std::min<size_t>(depth, kFollowMax);
    if (followDepth == 0 && following) {
        following = false;
        wanting = false;
        longs.clear();
        shorts.clear();
    }
}

namespace {
std::atomic<uint64_t> gCaptureExposure{0};  // exposureNs << 24 | iso
}  // namespace

namespace {
// The last shot's exposure (kept after it is cleared: its frames are still on their way) and the viewfinder's
// exposure just before it.
std::atomic<uint64_t> gShotExposure{0};  // exposureNs << 24 | iso
std::atomic<double> gShotViewfinder{0.0};
}  // namespace

void LoficGrab::setCaptureExposure(int64_t exposureNs, int32_t iso) {
    const bool valid = exposureNs > 0 && exposureNs < (int64_t(1) << 40) && iso > 0 && iso <= 0xFFFFFF;
    const uint64_t packed = valid ? (uint64_t(exposureNs) << 24 | uint64_t(iso)) : 0u;
    if (valid) {
        double viewfinder = 0.0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // The newest result that is not the shot's own exposure: what the viewfinder showed before the shutter.
            for (auto r = results.rbegin(); r != results.rend(); ++r) {
                if (r->iso > 0 && r->exposureNs > 0 && !(r->iso == iso && r->exposureNs == exposureNs)) {
                    viewfinder = double(r->iso) * double(r->exposureNs);
                    break;
                }
            }
        }
        if (viewfinder > 0.0) {
            gShotViewfinder.store(viewfinder, std::memory_order_relaxed);
            gShotExposure.store(packed, std::memory_order_relaxed);
        }
    }
    gCaptureExposure.store(packed, std::memory_order_relaxed);
}

double LoficGrab::shotViewfinderExposure(int32_t iso, int64_t exposureNs) const {
    const uint64_t shot = gShotExposure.load(std::memory_order_relaxed);
    if (shot == 0 || iso <= 0 || exposureNs <= 0) return 0.0;
    // The camera can report the exposure it took a little off the one asked for (rounded to its line time): the first
    // shot of loficvf4 was not recognised for that. Within 2% (and the same ISO) is the shot.
    const int64_t asked = int64_t(shot >> 24);
    if (int32_t(shot & 0xFFFFFFu) != iso || std::llabs(exposureNs - asked) > std::max<int64_t>(asked / 50, 20000))
        return 0.0;
    return gShotViewfinder.load(std::memory_order_relaxed);
}

std::pair<int64_t, int32_t> LoficGrab::captureExposure() const {
    const uint64_t v = gCaptureExposure.load(std::memory_order_relaxed);
    return {int64_t(v >> 24), int32_t(v & 0xFFFFFFu)};
}

namespace detail {
ViewfinderShorts& viewfinderShorts() {
    static ViewfinderShorts shorts;
    return shorts;
}
}  // namespace detail

namespace {
std::atomic<int32_t> gViewfinderIso{0};
}  // namespace

void LoficGrab::keepViewfinderShort(int64_t timestampNs, const uint8_t* data, size_t rowBytes, uint32_t rows) {
    if (!data || rows == 0 || rowBytes == 0) return;
    auto& kept = detail::viewfinderShorts();
    std::lock_guard<std::mutex> lock(kept.mutex);
    auto& slot = kept.ring[kept.next];
    kept.next = (kept.next + 1u) % 3u;
    slot.bytes.resize(rowBytes * rows);
    std::memcpy(slot.bytes.data(), data, rowBytes * rows);
    slot.timestampNs = timestampNs;
    slot.rowBytes = rowBytes;
    slot.rows = rows;
}

int32_t LoficGrab::viewfinderIso() const { return gViewfinderIso.load(std::memory_order_relaxed); }

bool LoficGrab::viewfinderMergeEnabled() {
    static std::atomic<uint32_t> calls{0};
    static std::atomic<bool> enabled{true};
    if ((calls.fetch_add(1, std::memory_order_relaxed) % 60u) == 0u) {
        char value[PROP_VALUE_MAX] = {};
        enabled.store(!(__system_property_get("debug.rawr.lofic_vf_merge", value) > 0 && value[0] == '0'),
                      std::memory_order_relaxed);
    }
    return enabled.load(std::memory_order_relaxed);
}

void LoficGrab::setActive(bool active) {
    std::lock_guard<std::mutex> lock(mutex);
    sessionActive = active;
    viewfinderRows = 0;
    if (!active) {
        wanting = false;
        following = false;
        followDepth = 0;
        longs.clear();
        shorts.clear();
    }
}

void LoficGrab::noteRows(uint32_t rows) {
    std::lock_guard<std::mutex> lock(mutex);
    if (sessionActive) viewfinderRows = rows;
}

uint32_t LoficGrab::lastRows() const {
    std::lock_guard<std::mutex> lock(mutex);
    return viewfinderRows;
}

namespace {
std::atomic<float> shortHeadroom{0.0f};
std::atomic<int64_t> shortHeadroomAtNs{0};
}  // namespace

void LoficGrab::noteShortHeadroom(float ev, int64_t nowNs) {
    shortHeadroom.store(ev, std::memory_order_relaxed);
    shortHeadroomAtNs.store(nowNs, std::memory_order_relaxed);
}

std::optional<float> LoficGrab::shortHeadroomEv(int64_t nowNs) const {
    const int64_t at = shortHeadroomAtNs.load(std::memory_order_relaxed);
    if (at <= 0 || nowNs - at > 1'500'000'000LL || !active()) return std::nullopt;
    return shortHeadroom.load(std::memory_order_relaxed);
}

float LoficGrab::sampleShortHeadroomEv(const uint8_t* data, size_t rowBytes, uint32_t rows, uint32_t width) {
    // RAW10: 4 pixels in 5 bytes, bytes 0..3 hold each pixel's top 8 bits. Black 64, clip 1023.
    if (!data || rows == 0 || width < 4) return 0.0f;
    uint32_t histogram[256] = {};
    uint32_t count = 0;
    const size_t groups = width / 4u;
    for (uint32_t y = 1; y < rows; y += 12)
        for (size_t g = 0; g < groups; g += 6) {
            const uint8_t* p = data + size_t(y) * rowBytes + g * 5u;
            for (int k = 0; k < 4; ++k) ++histogram[p[k]];
            count += 4;
        }
    if (count == 0) return 0.0f;
    const uint32_t above = std::max<uint32_t>(1u, count / 1000u);  // 99.9th percentile
    uint32_t seen = 0;
    int msb = 255;
    for (; msb > 0; --msb) {
        seen += histogram[msb];
        if (seen >= above) break;
    }
    const float peak = float(msb) * 4.0f + 2.0f;
    return std::max(0.0f, std::log2((1023.0f - 64.0f) / std::max(1.0f, peak - 64.0f)));
}

bool LoficGrab::active() const {
    std::lock_guard<std::mutex> lock(mutex);
    return sessionActive;
}

bool LoficGrab::wanted() const {
    std::lock_guard<std::mutex> lock(mutex);
    return wanting;
}

void LoficGrab::offerLong(int64_t timestampNs, const uint8_t* data, uint32_t width, uint32_t rows) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!wanting || !data) return;
    if (following) {
        followKeep(longs, shorts, timestampNs, data, size_t(rows) * width / 4u * 7u, width, rows);
        changed.notify_all();
        return;
    }
    keep(longs, timestampNs, data, size_t(rows) * width / 4u * 7u, width, rows);
    changed.notify_all();
}

void LoficGrab::offerShort(int64_t timestampNs, const uint8_t* data, uint32_t width, uint32_t rows) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!wanting || !data) return;
    // The Short arrives straight from its reader, the Long only after the CPU upload unpacks it, which can run
    // several frames behind (the debug build's unoptimised native code: "no Long/Short pair" there, never in the
    // optimised builds). So the first Shorts after the request are kept for their Long to catch up; they are
    // replaced only once a newer Long shows that theirs was dropped.
    if (following) {
        followKeep(shorts, longs, timestampNs, data, size_t(rows) * width / 4u * 5u, width, rows);
        changed.notify_all();
        return;
    }
    if (shorts.size() >= kFrames) {
        if (longs.empty() || longs.back().timestampNs <= shorts.back().timestampNs) return;
        shorts.clear();
    }
    keep(shorts, timestampNs, data, size_t(rows) * width / 4u * 5u, width, rows);
    changed.notify_all();
}

void LoficGrab::offerResult(int64_t timestampNs, int32_t iso, int64_t exposureNs, const std::array<float, 3>& neutral,
                            const std::vector<float>& lensShading, uint32_t lensShadingCols, uint32_t lensShadingRows) {
    if (iso > 0) gViewfinderIso.store(iso, std::memory_order_relaxed);
    const bool shading = lensShadingCols >= 2 && lensShadingRows >= 2 &&
                         lensShading.size() == size_t(lensShadingCols) * lensShadingRows * 4u;
    std::lock_guard<std::mutex> lock(mutex);
    results.push_back({timestampNs, iso, exposureNs, neutral, shading ? lensShading : std::vector<float>{},
                       shading ? lensShadingCols : 0u, shading ? lensShadingRows : 0u});
    while (results.size() > kResults) results.pop_front();
    changed.notify_all();
}

std::optional<LoficPair> LoficGrab::wait(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(mutex);
    const auto findPair = [&]() -> std::optional<std::pair<size_t, size_t>> {
        if (following) {  // the oldest pair: the frames in the order they were taken
            for (size_t l = 0; l < longs.size(); ++l)
                for (size_t s = 0; s < shorts.size(); ++s)
                    if (shorts[s].timestampNs == longs[l].timestampNs) return std::make_pair(l, s);
            return std::nullopt;
        }
        for (size_t l = longs.size(); l-- > 0;)
            for (size_t s = 0; s < shorts.size(); ++s)
                if (shorts[s].timestampNs == longs[l].timestampNs) return std::make_pair(l, s);
        return std::nullopt;
    };
    std::optional<std::pair<size_t, size_t>> found;
    changed.wait_until(lock, deadline, [&] { return (found = findPair()).has_value(); });
    if (!found) {
        __android_log_print(ANDROID_LOG_WARN, "RawrLofic",
                            "LOFIC_NO_PAIR longs=%zu [%lld..%lld] shorts=%zu [%lld..%lld]", longs.size(),
                            longs.empty() ? 0LL : (long long)longs.front().timestampNs,
                            longs.empty() ? 0LL : (long long)longs.back().timestampNs, shorts.size(),
                            shorts.empty() ? 0LL : (long long)shorts.front().timestampNs,
                            shorts.empty() ? 0LL : (long long)shorts.back().timestampNs);
        wanting = following;  // a burst goes on waiting for its next frame
        longs.clear();
        shorts.clear();
        return std::nullopt;
    }
    LoficPair pair;
    Frame& l = longs[found->first];
    Frame& s = shorts[found->second];
    pair.timestampNs = l.timestampNs;
    pair.width = l.width;
    pair.rows = std::min(l.rows, s.rows);
    pair.longBytes = std::move(l.bytes);
    pair.shortBytes = std::move(s.bytes);
    if (followDepth > 0) {
        // The frames after this one stay (and keep coming) for the next wait.
        following = true;
        const auto older = [&](const Frame& f) { return f.timestampNs <= pair.timestampNs; };
        longs.erase(std::remove_if(longs.begin(), longs.end(), older), longs.end());
        shorts.erase(std::remove_if(shorts.begin(), shorts.end(), older), shorts.end());
    } else {
        wanting = false;
        longs.clear();
        shorts.clear();
    }
    // The frame's result follows its RAWs by about a frame: wait for it, up to 500 ms more.
    const auto resultDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    const auto findResult = [&]() -> const Result* {
        for (const auto& r : results)
            if (r.timestampNs == pair.timestampNs) return &r;
        return nullptr;
    };
    const Result* result = nullptr;
    changed.wait_until(lock, resultDeadline, [&] { return (result = findResult()) != nullptr; });
    if (!result && !results.empty()) result = &results.back();  // nearest in time: the latest
    if (result) {
        pair.iso = result->iso;
        pair.exposureNs = result->exposureNs;
        pair.neutral = result->neutral;
        pair.lensShading = result->lensShading;
        pair.lensShadingCols = result->lensShadingCols;
        pair.lensShadingRows = result->lensShadingRows;
        pair.resultMatched = result->timestampNs == pair.timestampNs;
    }
    return pair;
}

}  // namespace rawrcam::imaging
