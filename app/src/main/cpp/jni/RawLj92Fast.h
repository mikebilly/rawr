// Rawr 17U fork: a fast single-purpose lossless JPEG (ITU T.81 process 14, SOF3) encoder for Bayer RAW tiles.
//
// Encodes a tile the way DNG writers store a CFA: each row of W samples as W/2 samples of 2 interleaved
// components, predictor 1 (the previous sample of the same colour), one Huffman table built from the tile's own
// histogram. Output is a complete JPEG stream (SOI ... EOI) that any DNG reader decodes. Written for speed: one
// pass to histogram the differences, one pass to emit bits through a 64-bit accumulator.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace rawr::lj92 {

namespace detail {

// Differences are taken modulo 2^16 (T.81 H.1.2.1), as signed values in -32767..32768.
inline int wrap16(int d) {
    d &= 0xFFFF;
    return d >= 32768 ? d - 65536 : d;
}

inline int ssssOf(int diff) {
    const unsigned a = static_cast<unsigned>(diff < 0 ? -diff : diff);
    return a == 0 ? 0 : 32 - __builtin_clz(a);
}

// Code lengths limited to 16 bits (ITU T.81 Annex K.2, with the reserved all-ones code).
inline void buildCodeLengths(const std::array<uint32_t, 17>& freq, std::array<uint8_t, 17>& sizes,
                             std::array<uint8_t, 33>& bits) {
    std::array<int64_t, 18> f{};
    for (int i = 0; i < 17; ++i) f[i] = freq[i];
    f[17] = 1;  // reserved symbol so no code is all ones
    std::array<int, 18> codesize{};
    std::array<int, 18> others;
    others.fill(-1);
    for (;;) {
        int v1 = -1, v2 = -1;
        for (int i = 0; i < 18; ++i) {
            if (f[i] == 0) continue;
            if (v1 < 0 || f[i] <= f[v1]) v1 = i;
        }
        for (int i = 0; i < 18; ++i) {
            if (f[i] == 0 || i == v1) continue;
            if (v2 < 0 || f[i] <= f[v2]) v2 = i;
        }
        if (v2 < 0) break;
        f[v1] += f[v2];
        f[v2] = 0;
        ++codesize[v1];
        while (others[v1] >= 0) {
            v1 = others[v1];
            ++codesize[v1];
        }
        others[v1] = v2;
        ++codesize[v2];
        while (others[v2] >= 0) {
            v2 = others[v2];
            ++codesize[v2];
        }
    }
    bits.fill(0);
    for (int i = 0; i < 18; ++i)
        if (codesize[i]) ++bits[codesize[i]];
    for (int i = 32; i > 16; --i) {
        while (bits[i] > 0) {
            int j = i - 2;
            while (bits[j] == 0) --j;
            bits[i] -= 2;
            ++bits[i - 1];
            bits[j + 1] += 2;
            --bits[j];
        }
    }
    int i = 16;
    while (bits[i] == 0) --i;
    --bits[i];  // drop the reserved symbol
    // Assign lengths to real symbols: most frequent first get the shortest codes.
    std::array<int, 17> order;
    for (int k = 0; k < 17; ++k) order[k] = k;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return freq[a] > freq[b]; });
    sizes.fill(0);
    int len = 1;
    std::array<uint8_t, 33> left = bits;
    for (int k = 0; k < 17; ++k) {
        const int s = order[k];
        if (freq[s] == 0) break;
        while (len <= 16 && left[len] == 0) ++len;
        if (len > 16) break;
        sizes[s] = static_cast<uint8_t>(len);
        --left[len];
    }
}

// Writes into a buffer sized for the worst case up front (no per-byte growth checks in the hot loop).
class BitWriter {
public:
    explicit BitWriter(uint8_t* p) : p_(p) {}
    inline void put(uint32_t code, int len) {
        acc_ = (acc_ << len) | code;
        n_ += len;
        if (n_ >= 32) flush32();
    }
    uint8_t* finish() {
        while (n_ >= 8) emitByte();
        if (n_ > 0) {
            const int pad = 8 - n_;
            acc_ = (acc_ << pad) | ((1u << pad) - 1);
            n_ = 8;
            emitByte();
        }
        return p_;
    }

private:
    inline void emitByte() {
        const uint8_t b = static_cast<uint8_t>(acc_ >> (n_ - 8));
        *p_++ = b;
        if (b == 0xFF) *p_++ = 0;
        n_ -= 8;
    }
    inline void flush32() {
        const uint32_t word = static_cast<uint32_t>(acc_ >> (n_ - 32));
        // Fast path: no 0xFF byte in the word (classic "has a byte equal to 0xFF" test on the complement).
        const uint32_t inv = ~word;
        if (((inv - 0x01010101u) & ~inv & 0x80808080u) == 0) {
            p_[0] = static_cast<uint8_t>(word >> 24);
            p_[1] = static_cast<uint8_t>(word >> 16);
            p_[2] = static_cast<uint8_t>(word >> 8);
            p_[3] = static_cast<uint8_t>(word);
            p_ += 4;
            n_ -= 32;
        } else {
            for (int k = 0; k < 4; ++k) emitByte();
        }
    }
    uint8_t* p_;
    uint64_t acc_ = 0;
    int n_ = 0;
};

}  // namespace detail

/** Worst-case output size of encodeBayerTile for a tile: 32 bits per sample, every byte stuffed, plus headers. */
inline size_t maxEncodedSize(int width, int rows) { return static_cast<size_t>(width) * rows * 8 + 256; }

/** A Huffman table for SSSS 0..16 (code lengths limited to 16 bits) and its DHT form. */
struct Table {
    std::array<uint8_t, 17> sizes{};
    std::array<uint32_t, 17> code{};
    std::array<uint8_t, 33> counts{};
    std::array<uint8_t, 17> symbols{};
    int symbolCount = 0;
    bool valid = false;
};

/** The optimal table for [freq]. Symbols with frequency 0 get no code. */
inline Table makeTable(const std::array<uint32_t, 17>& freq) {
    Table t;
    detail::buildCodeLengths(freq, t.sizes, t.counts);
    uint32_t c = 0;
    for (int len = 1; len <= 16; ++len) {
        for (int sym = 0; sym < 17; ++sym) {
            if (t.sizes[sym] == len) {
                t.code[sym] = c++;
                t.symbols[t.symbolCount++] = static_cast<uint8_t>(sym);
            }
        }
        c <<= 1;
    }
    t.valid = t.symbolCount > 0;
    return t;
}

/**
 * A table built from an earlier tile's statistics that can code every difference this tile may hold: each SSSS up to
 * [maxSsss] gets at least one count, so it has a code. Lossless whatever the new tile holds; only the size depends on
 * how alike the two tiles are (consecutive video frames: very).
 */
inline Table makeSafeTable(std::array<uint32_t, 17> freq, int maxSsss) {
    for (int k = 0; k <= maxSsss && k < 17; ++k) freq[k] += 1;
    return makeTable(freq);
}

/** Largest SSSS a tile of [bits]-bit samples can hold ([narrow]: all samples below 2^15). */
inline int maxSsssFor(int bits, bool narrow) { return bits < 16 ? bits : (narrow ? 15 : 16); }

namespace detail {
template <typename F>
inline int firstDiffs(const uint16_t* image, int stride, int y, int x, int initial) {
    const uint16_t* row = image + static_cast<size_t>(y) * stride;
    int pred;
    if (x >= 2) {
        pred = row[x - 2];
    } else if (y > 0) {
        pred = image[static_cast<size_t>(y - 1) * stride + x];
    } else {
        pred = initial;
    }
    return wrap16(static_cast<int>(row[x]) - pred);
}
}  // namespace detail

/** SSSS histogram of a tile (see encodeBayerTile). */
inline std::array<uint32_t, 17> histogram(const uint16_t* image, int width, int rows, int stride, int bits,
                                          bool narrow) {
    using namespace detail;
    const int initial = 1 << (bits - 1);
    std::array<uint32_t, 17> freq{};
    std::array<std::array<uint32_t, 17>, 4> part{};
    for (int y = 0; y < rows; ++y) {
        const uint16_t* row = image + static_cast<size_t>(y) * stride;
        freq[ssssOf(firstDiffs<int>(image, stride, y, 0, initial))]++;
        freq[ssssOf(firstDiffs<int>(image, stride, y, 1, initial))]++;
        if (narrow) {
            int x = 2;
            for (; x + 3 < width; x += 4) {
                part[0][ssssOf(static_cast<int>(row[x]) - row[x - 2])]++;
                part[1][ssssOf(static_cast<int>(row[x + 1]) - row[x - 1])]++;
                part[2][ssssOf(static_cast<int>(row[x + 2]) - row[x])]++;
                part[3][ssssOf(static_cast<int>(row[x + 3]) - row[x + 1])]++;
            }
            for (; x < width; ++x) freq[ssssOf(static_cast<int>(row[x]) - row[x - 2])]++;
        } else {
            for (int x = 2; x < width; ++x) freq[ssssOf(wrap16(static_cast<int>(row[x]) - row[x - 2]))]++;
        }
    }
    for (int k = 0; k < 17; ++k) freq[k] += part[0][k] + part[1][k] + part[2][k] + part[3][k];
    return freq;
}

/**
 * Encodes a tile with [table] (which must code every SSSS the tile holds: makeTable of its own histogram, or
 * makeSafeTable). [sampleFreq], when given, receives the SSSS counts of every 8th row, for the next tile's table.
 */
namespace detail {
// Code (Huffman code then the difference's low bits, merged) and length of n samples: cur[x] - prev[x], each
// difference in -32767..32767. shifted[k] = code[k] << k, totalLen[k] = size[k] + k (k = SSSS, 0..15).
inline void codeRow(const uint16_t* cur, const uint16_t* prev, int n, const std::array<uint32_t, 17>& shifted,
                    const std::array<uint8_t, 17>& totalLen, uint32_t* vals, uint8_t* lens, uint8_t* szs) {
    int x = 0;
#if defined(__aarch64__)
    // Tables for the byte lookups: the code's low and high bytes and the total length per SSSS.
    uint8_t codeLo[16], codeHi[16], lenTab[16];
    for (int k = 0; k < 16; ++k) {
        const uint32_t c = shifted[k] >> k;  // the code itself (up to 16 bits)
        codeLo[k] = static_cast<uint8_t>(c);
        codeHi[k] = static_cast<uint8_t>(c >> 8);
        lenTab[k] = totalLen[k];
    }
    const uint8x16_t tLo = vld1q_u8(codeLo), tHi = vld1q_u8(codeHi), tLen = vld1q_u8(lenTab);
    const uint16x8_t one = vdupq_n_u16(1);
    for (; x + 8 <= n; x += 8) {
        const int16x8_t d = vreinterpretq_s16_u16(vsubq_u16(vld1q_u16(cur + x), vld1q_u16(prev + x)));
        const uint16x8_t a = vreinterpretq_u16_s16(vabsq_s16(d));
        const uint16x8_t sz = vsubq_u16(vdupq_n_u16(16), vclzq_u16(a));
        const uint16x8_t mask = vsubq_u16(vshlq_u16(one, vreinterpretq_s16_u16(sz)), one);
        // Negative differences store d - 1 (T.81 F.1.2.1.1): d + (d >> 15).
        const uint16x8_t extra = vandq_u16(vreinterpretq_u16_s16(vaddq_s16(d, vshrq_n_s16(d, 15))), mask);
        const uint8x8_t sz8 = vmovn_u16(sz);
        const uint16x8_t code = vorrq_u16(vmovl_u8(vqtbl1_u8(tLo, sz8)), vshlq_n_u16(vmovl_u8(vqtbl1_u8(tHi, sz8)), 8));
        vst1_u8(lens + x, vqtbl1_u8(tLen, sz8));
        vst1_u8(szs + x, sz8);
        const int32x4_t shLo = vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(sz)));
        const int32x4_t shHi = vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(sz)));
        const uint32x4_t vLo = vorrq_u32(vshlq_u32(vmovl_u16(vget_low_u16(code)), shLo), vmovl_u16(vget_low_u16(extra)));
        const uint32x4_t vHi =
            vorrq_u32(vshlq_u32(vmovl_u16(vget_high_u16(code)), shHi), vmovl_u16(vget_high_u16(extra)));
        vst1q_u32(vals + x, vLo);
        vst1q_u32(vals + x + 4, vHi);
    }
#endif
    for (; x < n; ++x) {
        const int d = static_cast<int>(cur[x]) - prev[x];
        const int sz = ssssOf(d);
        szs[x] = static_cast<uint8_t>(sz);
        lens[x] = totalLen[sz];
        vals[x] = shifted[sz] | (static_cast<uint32_t>(d + (d >> 31)) & ((1u << sz) - 1));
    }
}
}  // namespace detail

/** SOI, SOF3 (2 components of [width]/2 samples, [rows] rows), the table (DHT) and SOS (predictor 1): the stream's
 *  head, up to its entropy-coded data. Returns the end. */
inline uint8_t* writeHeader(uint8_t* dst, int width, int rows, int bits, const Table& table) {
    const int half = width / 2;
    uint8_t* p = dst;
    auto b = [&](int v) { *p++ = static_cast<uint8_t>(v); };
    auto w16 = [&](int v) { b(v >> 8); b(v & 0xFF); };
    b(0xFF); b(0xD8);  // SOI
    b(0xFF); b(0xC3);  // SOF3
    w16(8 + 3 * 2);
    b(bits);
    w16(rows);
    w16(half);
    b(2);
    for (int c = 0; c < 2; ++c) { b(c); b(0x11); b(0); }
    b(0xFF); b(0xC4);  // DHT
    w16(2 + 1 + 16 + table.symbolCount);
    b(0x00);
    for (int len = 1; len <= 16; ++len) b(table.counts[len]);
    for (int k = 0; k < table.symbolCount; ++k) b(table.symbols[k]);
    b(0xFF); b(0xDA);  // SOS
    w16(6 + 2 * 2);
    b(2);
    for (int c = 0; c < 2; ++c) { b(c); b(0x00); }
    b(1);  // predictor 1
    b(0);
    b(0);
    return p;
}

/** The GPU encoder's table for one tile: for SSSS 0..16 the code shifted left by SSSS, then the total lengths. */
inline void gpuTable(const Table& table, uint32_t out[34]) {
    for (int k = 0; k < 17; ++k) {
        out[k] = k < 16 ? (static_cast<uint32_t>(table.code[k]) << k) : table.code[16];
        out[17 + k] = k < 16 ? static_cast<uint32_t>(table.sizes[k] + k) : table.sizes[16];
    }
}

/** Appends [bitCount] bits held big-endian in [words] (bit 0 = the first word's top bit) as entropy-coded data: a
 *  0x00 after each 0xFF byte, the last byte padded with ones, then EOI. Returns the end. */
inline uint8_t* appendBits(uint8_t* p, const uint32_t* words, uint64_t bitCount) {
    const uint64_t whole = bitCount / 8;
    for (uint64_t i = 0; i < whole; ++i) {
        const uint8_t b = static_cast<uint8_t>(words[i >> 2] >> (24 - 8 * (i & 3)));
        *p++ = b;
        if (b == 0xFF) *p++ = 0;
    }
    if (const uint32_t rest = static_cast<uint32_t>(bitCount & 7)) {
        const uint8_t b = static_cast<uint8_t>((words[whole >> 2] >> (24 - 8 * (whole & 3))) | (0xFFu >> rest));
        *p++ = b;
        if (b == 0xFF) *p++ = 0;
    }
    *p++ = 0xFF;
    *p++ = 0xD9;  // EOI
    return p;
}

inline size_t encodeWithTable(const uint16_t* image, int width, int rows, int stride, int bits, uint8_t* dst,
                              bool narrow, const Table& table, std::array<uint32_t, 17>* sampleFreq = nullptr) {
    using namespace detail;
    const int initial = 1 << (bits - 1);
    const auto& sizes = table.sizes;
    const auto& code = table.code;
    uint8_t* p = writeHeader(dst, width, rows, bits, table);
    BitWriter bw(p);
    auto emit = [&](int d) {
        const int sz = ssssOf(d);
        if (sz == 16) {
            bw.put(code[16], sizes[16]);
            return;
        }
        const int v = d < 0 ? d - 1 : d;
        bw.put((code[sz] << sz) | (static_cast<uint32_t>(v) & ((1u << sz) - 1)), sizes[sz] + sz);
    };
    // Code and extra bits merged per SSSS: one shift-or per sample.
    std::array<uint32_t, 17> shifted{};
    std::array<uint8_t, 17> totalLen{};
    for (int k = 0; k < 16; ++k) {
        shifted[k] = code[k] << k;
        totalLen[k] = static_cast<uint8_t>(sizes[k] + k);
    }
    std::array<uint32_t, 17> sample{};
    thread_local std::vector<uint32_t> vals;
    thread_local std::vector<uint8_t> lens, szs;
    if (narrow && vals.size() < static_cast<size_t>(width)) {
        vals.resize(width);
        lens.resize(width);
        szs.resize(width);
    }
    for (int y = 0; y < rows; ++y) {
        const uint16_t* row = image + static_cast<size_t>(y) * stride;
        emit(firstDiffs<int>(image, stride, y, 0, initial));
        emit(firstDiffs<int>(image, stride, y, 1, initial));
        if (narrow) {
            // Two passes per row: every sample's code and length first (independent, 8 at a time with NEON), then the
            // bits in order. The differences fit 16 bits (no sample reaches 2^15).
            const int n = width - 2;
            codeRow(row + 2, row, n, shifted, totalLen, vals.data(), lens.data(), szs.data());
            if (sampleFreq && (y & 7) == 0)
                for (int x = 0; x < n; ++x) sample[szs[x]]++;
            for (int x = 0; x < n; ++x) bw.put(vals[x], lens[x]);
        } else {
            for (int x = 2; x < width; ++x) {
                const int d = wrap16(static_cast<int>(row[x]) - row[x - 2]);
                if (sampleFreq && (y & 7) == 0) sample[ssssOf(d)]++;
                emit(d);
            }
        }
    }
    p = bw.finish();
    *p++ = 0xFF;
    *p++ = 0xD9;  // EOI
    if (sampleFreq) *sampleFreq = sample;
    return static_cast<size_t>(p - dst);
}

/**
 * Encodes [rows] rows of [width] 16-bit samples (width even; row stride [stride] samples) holding [bits]-bit
 * values into [dst] (at least maxEncodedSize bytes), with the tile's own optimal table. Returns the JPEG stream's
 * length. [valuesBelow32768]: every sample is under 2^15 (a 16-bit buffer holding 10-14 bit sensor data), so the fast
 * path applies at 16 bits too.
 */
inline size_t encodeBayerTile(const uint16_t* image, int width, int rows, int stride, int bits, uint8_t* dst,
                              bool valuesBelow32768 = false) {
    const bool narrow = bits < 16 || valuesBelow32768;  // no difference can wrap modulo 2^16
    const Table table = makeTable(histogram(image, width, rows, stride, bits, narrow));
    return encodeWithTable(image, width, rows, stride, bits, dst, narrow, table);
}

}  // namespace rawr::lj92
