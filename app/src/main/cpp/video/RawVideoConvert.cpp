// Rawr 17U fork: see RawVideoConvert.h.
#include "video/RawVideoConvert.h"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "tiny_dng_ljpeg92_v2.h"

namespace rawrcam::video {
namespace {

struct Tiff {
    struct Entry {
        uint16_t tag, type;
        uint32_t count;
        std::vector<uint8_t> data;
    };
    std::vector<Entry> entries;

    template <typename T>
    static void put(std::vector<uint8_t>& v, T x) {
        const auto* p = reinterpret_cast<const uint8_t*>(&x);
        v.insert(v.end(), p, p + sizeof(T));
    }
    void add(uint16_t tag, uint16_t type, uint32_t count, std::vector<uint8_t> data) {
        entries.push_back({tag, type, count, std::move(data)});
    }
    void shorts(uint16_t tag, std::initializer_list<uint32_t> v) {
        std::vector<uint8_t> d;
        for (auto x : v) put<uint16_t>(d, uint16_t(x));
        add(tag, 3, uint32_t(v.size()), std::move(d));
    }
    void longs(uint16_t tag, const std::vector<uint32_t>& v) {
        std::vector<uint8_t> d;
        for (auto x : v) put<uint32_t>(d, x);
        add(tag, 4, uint32_t(v.size()), std::move(d));
    }
    void bytes(uint16_t tag, std::initializer_list<uint8_t> v) { add(tag, 1, uint32_t(v.size()), std::vector<uint8_t>(v)); }
    void ascii(uint16_t tag, const std::string& s) {
        std::vector<uint8_t> d(s.begin(), s.end());
        d.push_back(0);
        const auto count = uint32_t(d.size());
        add(tag, 2, count, std::move(d));
    }
    void rationals(uint16_t tag, bool sign, const std::vector<double>& v, int32_t den = 1000000) {
        std::vector<uint8_t> d;
        for (double x : v) {
            if (sign) {
                put<int32_t>(d, int32_t(std::lround(x * den)));
                put<int32_t>(d, den);
            } else {
                put<uint32_t>(d, uint32_t(std::lround(std::max(0.0, x) * den)));
                put<uint32_t>(d, uint32_t(den));
            }
        }
        add(tag, sign ? 10 : 5, uint32_t(v.size()), std::move(d));
    }

    /** Header + IFD + values; [patch] is called with the data offset to fill the offsets' entries first. */
    template <typename Patch>
    std::vector<uint8_t> build(Patch patch) {
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
        const size_t ifdBytes = 2 + entries.size() * 12 + 4;
        size_t extra = 0;
        for (auto& e : entries)
            if (e.data.size() > 4) extra += (e.data.size() + 1) & ~size_t(1);
        const uint32_t dataOffset = uint32_t(8 + ifdBytes + extra);
        patch(*this, dataOffset);
        std::vector<uint8_t> out;
        out.reserve(dataOffset);
        out.push_back('I');
        out.push_back('I');
        put<uint16_t>(out, 42);
        put<uint32_t>(out, 8);
        put<uint16_t>(out, uint16_t(entries.size()));
        uint32_t valueOffset = uint32_t(8 + ifdBytes);
        std::vector<uint8_t> values;
        for (auto& e : entries) {
            put<uint16_t>(out, e.tag);
            put<uint16_t>(out, e.type);
            put<uint32_t>(out, e.count);
            if (e.data.size() <= 4) {
                uint8_t inl[4] = {0, 0, 0, 0};
                std::memcpy(inl, e.data.data(), e.data.size());
                out.insert(out.end(), inl, inl + 4);
            } else {
                put<uint32_t>(out, valueOffset);
                values.insert(values.end(), e.data.begin(), e.data.end());
                if (e.data.size() & 1) values.push_back(0);
                valueOffset += uint32_t((e.data.size() + 1) & ~size_t(1));
            }
        }
        put<uint32_t>(out, 0);
        out.insert(out.end(), values.begin(), values.end());
        return out;
    }
    Entry* find(uint16_t tag) {
        for (auto& e : entries)
            if (e.tag == tag) return &e;
        return nullptr;
    }
};

bool writeAll(int fd, const uint8_t* p, size_t n) {
    while (n > 0) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += w;
        n -= size_t(w);
    }
    return true;
}

uint8_t bcd(int v) { return uint8_t(((v / 10) << 4) | (v % 10)); }

int intField(const std::string& json, const char* key, int fallback) {
    const std::string k = std::string("\"") + key + "\":";
    const size_t at = json.find(k);
    if (at == std::string::npos) return fallback;
    return std::atoi(json.c_str() + at + k.size());
}

}  // namespace

RawVideoConverter::~RawVideoConverter() { close(); }

void RawVideoConverter::setParams(const RawDngParams& params) {
    params_ = params;
    timeline_.clear();
    if (frames_.empty()) return;
    const double fps = std::max(1, params_.fps);
    const int64_t t0 = frames_.front().ts;
    for (uint32_t i = 0; i < frames_.size(); ++i) {
        const auto slot = size_t(std::max<int64_t>(0, std::llround(double(frames_[i].ts - t0) * fps / 1e9)));
        if (slot < timeline_.size()) continue;  // (two frames on one slot: timing jitter; keep the first)
        while (timeline_.size() < slot) timeline_.push_back(timeline_.empty() ? i : timeline_.back());
        timeline_.push_back(i);
    }
}

double RawVideoConverter::measuredFps() const {
    if (frames_.size() < 2) return 0;
    return double(frames_.size() - 1) * 1e9 / double(frames_.back().ts - frames_.front().ts);
}

void RawVideoConverter::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    frames_.clear();
    metas_.clear();
    audio_.clear();
}

bool RawVideoConverter::readAt(uint64_t offset, void* dst, size_t bytes) const {
    auto* p = static_cast<uint8_t*>(dst);
    while (bytes > 0) {
        const ssize_t r = ::pread(fd_, p, bytes, off_t(offset));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r;
        offset += uint64_t(r);
        bytes -= size_t(r);
    }
    return true;
}

bool RawVideoConverter::open(int fd, std::string& error) {
    close();
    fd_ = fd;
    const off_t end = ::lseek(fd_, 0, SEEK_END);
    uint8_t head[12];
    if (end < 12 || !readAt(0, head, 12) || std::memcmp(head, "RRAW", 4) != 0) {
        error = "not a Rawr RAW video";
        return false;
    }
    uint32_t headerBytes;
    std::memcpy(&headerBytes, head + 8, 4);
    if (uint64_t(12) + headerBytes > uint64_t(end)) {
        error = "header truncated";
        return false;
    }
    header_.assign(headerBytes, '\0');
    if (!readAt(12, header_.data(), headerBytes)) {
        error = "header unreadable";
        return false;
    }
    // "audio":{"rate":48000,"channels":2,...}
    const size_t audioAt = header_.find("\"audio\":");
    if (audioAt != std::string::npos) {
        const std::string audio = header_.substr(audioAt, 80);
        audioRate_ = intField(audio, "rate", 48000);
        audioChannels_ = intField(audio, "channels", 2);
    }
    uint64_t at = 12 + headerBytes;
    while (at + 16 <= uint64_t(end)) {
        uint8_t rec[16];
        if (!readAt(at, rec, 16)) break;
        uint32_t bytes;
        int64_t ts;
        std::memcpy(&bytes, rec + 4, 4);
        std::memcpy(&ts, rec + 8, 8);
        const uint64_t payload = at + 16;
        if (payload + bytes > uint64_t(end)) {
            truncated_ = true;  // the recording stopped mid-record (a crash): keep what is whole
            break;
        }
        if (std::memcmp(rec, "VFRM", 4) == 0) {
            frames_.push_back({payload, bytes, ts});
        } else if (std::memcmp(rec, "META", 4) == 0 && bytes >= 44) {
            uint8_t m[44];
            if (readAt(payload, m, 44)) {
                Meta meta{};
                meta.ts = ts;
                std::memcpy(meta.blackRggb.data(), m, 16);
                std::memcpy(&meta.white, m + 16, 4);
                std::memcpy(meta.neutral.data(), m + 20, 12);
                std::memcpy(&meta.iso, m + 32, 4);
                std::memcpy(&meta.exposureNs, m + 36, 8);
                metas_.push_back(meta);
            }
        } else if (std::memcmp(rec, "AUDI", 4) == 0) {
            audio_.push_back({payload, bytes, ts});
            audioBytes_ += bytes;
        } else if (std::memcmp(rec, "END ", 4) != 0) {
            truncated_ = true;  // unknown record: the rest cannot be trusted
            break;
        }
        at = payload + bytes;
    }
    std::sort(metas_.begin(), metas_.end(), [](const Meta& a, const Meta& b) { return a.ts < b.ts; });
    if (frames_.empty()) {
        error = "no frames";
        return false;
    }
    return true;
}

const RawVideoConverter::Meta* RawVideoConverter::metaFor(int64_t ts) const {
    auto it = std::lower_bound(metas_.begin(), metas_.end(), ts, [](const Meta& m, int64_t t) { return m.ts < t; });
    const Meta* best = nullptr;
    int64_t bestDiff = 0;
    for (auto c : {it, it == metas_.begin() ? metas_.end() : it - 1}) {
        if (c == metas_.end()) continue;
        const int64_t d = std::llabs(c->ts - ts);
        if (!best || d < bestDiff) {
            best = &*c;
            bestDiff = d;
        }
    }
    // The frame's own result (same timestamp); else a neighbour's (the last frames' results can come after the
    // recording stopped), within two frames.
    const int64_t tolerance = 2'000'000'000LL / std::max(1, params_.fps);
    return best && bestDiff <= tolerance ? best : nullptr;
}

bool RawVideoConverter::writeDng(size_t index, int outFd, bool compressed, std::string& error) {
    if (timeline_.empty()) setParams(params_);
    if (index >= timeline_.size()) {
        error = "frame out of range";
        return false;
    }
    const FrameRef& f = frames_[timeline_[index]];
    std::vector<uint8_t> payload(f.bytes);
    if (!readAt(f.offset, payload.data(), payload.size())) {
        error = "frame unreadable";
        return false;
    }
    uint32_t h5[5];
    if (payload.size() < 20) {
        error = "frame header";
        return false;
    }
    std::memcpy(h5, payload.data(), 20);
    const uint32_t width = h5[0], height = h5[1], bits = h5[2], tileRows = h5[3], tileCount = h5[4];
    if (width == 0 || height == 0 || tileRows == 0 || tileCount == 0 || payload.size() < 20 + 4ull * tileCount ||
        uint64_t(tileRows) * tileCount < height) {
        error = "frame layout";
        return false;
    }
    std::vector<uint32_t> lengths(tileCount), offsets(tileCount);
    std::memcpy(lengths.data(), payload.data() + 20, 4ull * tileCount);
    size_t tileAt = 20 + 4ull * tileCount;
    for (uint32_t i = 0; i < tileCount; ++i) {
        offsets[i] = uint32_t(tileAt);
        tileAt += lengths[i];
    }
    if (tileAt > payload.size()) {
        error = "frame tiles";
        return false;
    }

    // Levels: the frame's own result, else the recording's.
    const RawDngParams& p = params_;
    std::array<double, 4> black = p.black;
    double white = p.white > 0 ? p.white : double((1u << bits) - 1);
    std::array<double, 3> neutral = p.neutral;
    int iso = 0;
    int64_t exposureNs = 0;
    if (const Meta* m = metaFor(f.ts)) {
        // R, Gr, Gb, B to the CFA's positions (row-major 2x2).
        static const int kPos[4][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {2, 3, 0, 1}, {3, 2, 1, 0}};
        const int cfa = std::clamp(p.cfa, 0, 3);
        if (m->blackRggb[0] > 0 || m->blackRggb[1] > 0 || m->blackRggb[2] > 0 || m->blackRggb[3] > 0)
            for (int i = 0; i < 4; ++i) black[size_t(i)] = m->blackRggb[size_t(kPos[cfa][i])];
        if (m->white > 0) white = m->white;
        if (m->neutral[0] > 0 && m->neutral[1] > 0 && m->neutral[2] > 0)
            neutral = {m->neutral[0], m->neutral[1], m->neutral[2]};
        iso = m->iso;
        exposureNs = m->exposureNs;
    }
    // Levels given for a deeper stream than the one stored (e.g. 14-bit levels on RAW10): scale them down.
    const double maxCode = double((1u << bits) - 1);
    if (white > maxCode) {
        double depth = 1;
        while (depth <= white) depth *= 2;
        const double k = (maxCode + 1) / depth;
        white = std::min(maxCode, std::round(white * k));
        for (auto& b : black) b *= k;
    }

    Tiff t;
    t.longs(254, {0});
    t.longs(256, {width});
    t.longs(257, {height});
    t.shorts(258, {compressed ? bits : 16u});
    t.shorts(259, {compressed ? 7u : 1u});
    t.shorts(262, {32803});
    t.ascii(271, p.make);
    t.ascii(272, p.model);
    t.shorts(274, {uint32_t(std::clamp(p.orientation, 1, 8))});
    t.shorts(277, {1});
    t.shorts(284, {1});
    t.ascii(305, p.software);
    if (compressed) {
        t.longs(322, {width});
        t.longs(323, {tileRows});
        t.longs(324, std::vector<uint32_t>(tileCount, 0));  // patched
        t.longs(325, lengths);
    } else {
        t.longs(273, {0});  // patched
        t.longs(278, {height});
        t.longs(279, {width * height * 2});
    }
    t.shorts(33421, {2, 2});
    static const uint8_t kCfa[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
    const auto& c = kCfa[std::clamp(p.cfa, 0, 3)];
    t.bytes(33422, {c[0], c[1], c[2], c[3]});
    if (exposureNs > 0) t.rationals(33434, false, {double(exposureNs) / 1e9}, 1000000000);
    if (p.aperture > 0) t.rationals(33437, false, {p.aperture}, 100);
    if (iso > 0) t.shorts(34855, {uint32_t(std::min(iso, 65535))});
    if (p.focalLengthMm > 0) t.rationals(37386, false, {p.focalLengthMm}, 1000);
    t.bytes(50706, {1, 4, 0, 0});
    t.bytes(50707, {1, 4, 0, 0});
    t.ascii(50708, p.uniqueModel);
    t.shorts(50710, {0, 1, 2});
    t.shorts(50713, {2, 2});
    t.rationals(50714, false, {black[0], black[1], black[2], black[3]}, 1000);  // RATIONAL: every reader takes it
    t.longs(50717, {uint32_t(std::lround(white))});
    auto matrix = [&](uint16_t tag, const std::vector<double>& m) {
        if (m.size() == 9) t.rationals(tag, true, m);
    };
    matrix(50721, p.colorMatrix1);
    matrix(50722, p.colorMatrix2);
    matrix(50723, p.calibration1);
    matrix(50724, p.calibration2);
    t.rationals(50728, false, {neutral[0], neutral[1], neutral[2]});
    if (p.illuminant1 > 0) t.shorts(50778, {uint32_t(p.illuminant1)});
    if (p.illuminant2 > 0) t.shorts(50779, {uint32_t(p.illuminant2)});
    matrix(50964, p.forwardMatrix1);
    matrix(50965, p.forwardMatrix2);
    // CinemaDNG: SMPTE time code of the frame (BCD frames, seconds, minutes, hours) and the frame rate.
    {
        const int fps = std::max(1, p.fps);
        const int64_t n = int64_t(index);
        const int frames = int(n % fps), seconds = int((n / fps) % 60), minutes = int((n / fps / 60) % 60),
                  hours = int((n / fps / 3600) % 24);
        t.add(51043, 1, 8, {bcd(frames), bcd(seconds), bcd(minutes), bcd(hours), 0, 0, 0, 0});
        t.rationals(51044, true, {double(fps)}, 1);
    }

    std::vector<uint8_t> pixels;
    if (!compressed) {
        pixels.resize(size_t(width) * height * 2);
        auto* dst = reinterpret_cast<uint16_t*>(pixels.data());
        for (uint32_t i = 0; i < tileCount; ++i) {
            const uint32_t row0 = i * tileRows;
            if (row0 >= height) break;
            const uint32_t rows = std::min(tileRows, height - row0);
            tdng_lj92 lj = nullptr;
            int w2 = 0, h2 = 0, bd = 0, comps = 0;
            if (tdng_lj92_open(&lj, payload.data() + offsets[i], int(lengths[i]), &w2, &h2, &bd, &comps) != 0) {
                error = "tile " + std::to_string(i) + " unreadable";
                return false;
            }
            const bool ok = uint32_t(w2) * 2 == width && uint32_t(h2) == rows &&
                            tdng_lj92_decode(lj, dst + size_t(row0) * width, int(width), 0, nullptr, 0) == 0;
            tdng_lj92_close(lj);
            if (!ok) {
                error = "tile " + std::to_string(i) + " decode";
                return false;
            }
        }
    }

    const std::vector<uint8_t> head = t.build([&](Tiff& tiff, uint32_t dataOffset) {
        if (compressed) {
            std::vector<uint8_t> d;
            uint32_t at = dataOffset;
            for (uint32_t i = 0; i < tileCount; ++i) {
                Tiff::put<uint32_t>(d, at);
                at += lengths[i];
            }
            tiff.find(324)->data = std::move(d);
        } else {
            std::vector<uint8_t> d;
            Tiff::put<uint32_t>(d, dataOffset);
            tiff.find(273)->data = std::move(d);
        }
    });
    if (!writeAll(outFd, head.data(), head.size())) {
        error = "write failed";
        return false;
    }
    const bool ok = compressed ? writeAll(outFd, payload.data() + offsets[0], tileAt - offsets[0])
                               : writeAll(outFd, pixels.data(), pixels.size());
    if (!ok) error = "write failed";
    return ok;
}

int64_t RawVideoConverter::writeWav(int outFd, std::string& error) {
    const int channels = std::max(1, audioChannels_), rate = std::max(1, audioRate_);
    const int frameBytes = 2 * channels;
    // Align to the first video frame: silence before the first chunk, or skip what came before the video.
    int64_t lead = 0;
    if (!audio_.empty())
        lead = (audio_.front().ts - frames_.front().ts) * rate / 1'000'000'000LL * frameBytes;
    // The video's length decides the WAV's.
    if (timeline_.empty()) setParams(params_);
    const double seconds = double(timeline_.size()) / std::max(1, params_.fps);
    const uint64_t total = uint64_t(seconds * rate) * uint64_t(frameBytes);
    std::vector<uint8_t> head(44);
    auto put32 = [&](size_t at, uint32_t v) { std::memcpy(head.data() + at, &v, 4); };
    auto put16 = [&](size_t at, uint16_t v) { std::memcpy(head.data() + at, &v, 2); };
    std::memcpy(head.data(), "RIFF", 4);
    put32(4, uint32_t(36 + total));
    std::memcpy(head.data() + 8, "WAVEfmt ", 8);
    put32(16, 16);
    put16(20, 1);
    put16(22, uint16_t(channels));
    put32(24, uint32_t(rate));
    put32(28, uint32_t(rate * frameBytes));
    put16(32, uint16_t(frameBytes));
    put16(34, 16);
    std::memcpy(head.data() + 36, "data", 4);
    put32(40, uint32_t(total));
    if (!writeAll(outFd, head.data(), head.size())) {
        error = "write failed";
        return -1;
    }
    uint64_t written = 0;
    std::vector<uint8_t> zero(65536, 0);
    auto silence = [&](uint64_t n) {
        while (n > 0 && written < total) {
            const size_t k = size_t(std::min<uint64_t>({n, zero.size(), total - written}));
            if (!writeAll(outFd, zero.data(), k)) return false;
            written += k;
            n -= k;
        }
        return true;
    };
    int64_t skip = 0;
    if (lead > 0) {
        if (!silence(uint64_t(lead))) return -1;
    } else {
        skip = -lead;
    }
    std::vector<uint8_t> chunk;
    for (const auto& a : audio_) {
        if (written >= total) break;
        chunk.resize(a.bytes);
        if (!readAt(a.offset, chunk.data(), a.bytes)) break;
        size_t from = 0;
        if (skip > 0) {
            from = size_t(std::min<int64_t>(skip, int64_t(a.bytes)));
            skip -= int64_t(from);
        }
        const size_t k = size_t(std::min<uint64_t>(a.bytes - from, total - written));
        if (k > 0 && !writeAll(outFd, chunk.data() + from, k)) {
            error = "write failed";
            return -1;
        }
        written += k;
    }
    if (!silence(total - written)) {
        error = "write failed";
        return -1;
    }
    return int64_t(44 + written);
}

}  // namespace rawrcam::video
