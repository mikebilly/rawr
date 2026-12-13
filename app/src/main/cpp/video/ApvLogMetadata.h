#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rawrcam::video {

// Rawr 17U fork: LOG signalling inside an APV access unit (RFC 9924). The hardware encoder writes BT.709 primaries and
// transfer into every frame header; LOG footage says "unspecified" for both, as the HEVC path rewrites its SPS
// (HevcLogMetadata), and keeps the BT.709 matrix and the range. The fields are fixed-width, so they are rewritten in
// place. Layout: optional 32-bit au_size, signature 'aPv1', then PBUs: pbu_size u32, pbu_type u8, group_id u16,
// reserved u8; a frame PBU (type 1-2, 25-27) starts with frame_info (12 bytes), reserved u8, then the bits
// color_description_present_flag u1, color_primaries u8, transfer_characteristics u8, matrix_coefficients u8,
// full_range_flag u1. Returns the number of frame headers rewritten.
inline int apvLogAccessUnitInPlace(uint8_t* data, size_t size, uint8_t primaries = 2, uint8_t transfer = 2,
                                   uint8_t matrix = 1) noexcept {
    const auto be32 = [](const uint8_t* p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    };
    size_t pos = 0;
    if (size >= 8 && std::memcmp(data + 4, "aPv1", 4) == 0) pos = 8;
    else if (size >= 4 && std::memcmp(data, "aPv1", 4) == 0) pos = 4;
    else return 0;
    // Writes [count] bits of [value] starting [bit] bits after data[at] (MSB first).
    const auto putBits = [data](size_t at, unsigned bit, uint32_t value, unsigned count) {
        for (unsigned i = 0; i < count; ++i, ++bit) {
            uint8_t& byte = data[at + bit / 8];
            const uint8_t mask = uint8_t(0x80u >> (bit % 8));
            if ((value >> (count - 1 - i)) & 1u) byte |= mask;
            else byte &= uint8_t(~mask);
        }
    };
    int rewritten = 0;
    while (pos + 8 <= size) {
        const uint32_t pbuSize = be32(data + pos);
        const size_t pbu = pos + 4;
        if (pbuSize < 4 || pbuSize > size - pbu) break;
        const uint8_t type = data[pbu];
        const bool frame = (type >= 1 && type <= 2) || (type >= 25 && type <= 27);
        const size_t flags = pbu + 4 + 12 + 1;  // after pbu_header, frame_info and reserved_zero_8bits
        if (frame && flags + 4 <= pbu + pbuSize && (data[flags] & 0x80u)) {
            putBits(flags, 1, primaries, 8);  // color_primaries: unspecified (LOG) or BT.2020 (HLG)
            putBits(flags, 9, transfer, 8);   // transfer_characteristics: unspecified (LOG) or HLG
            putBits(flags, 17, matrix, 8);    // matrix_coefficients: BT.709 (LOG) or BT.2020 (HLG/PQ, Rawr 17U fork)
            ++rewritten;
        }
        pos = pbu + pbuSize;
    }
    return rewritten;
}

// The same for the encoder's APVDecoderConfigurationRecord (csd-0, written in 'apvC'), which repeats each frame's
// colour: configurationVersion u8, number_of_configuration_entry u8, then per entry pbu_type u8,
// number_of_frame_info u8, and per frame info: flags u8 (bit 1 = color_description_present_flag), profile_idc u8,
// level_idc u8, band_idc u8, frame_width u32, frame_height u32, chroma_format_idc and bit_depth_minus8 (u8),
// capture_time_distance u8, color_primaries u8, transfer_characteristics u8, matrix_coefficients u8,
// full_range_flag u8 (layout read from the 17 Ultra encoder's record). Returns the number of entries rewritten.
inline int apvLogConfigInPlace(uint8_t* data, size_t size, uint8_t primaries = 2, uint8_t transfer = 2,
                               uint8_t matrix = 1) noexcept {
    if (size < 2 || data[0] != 1) return 0;
    size_t pos = 2;
    int rewritten = 0;
    for (unsigned entry = 0; entry < data[1] && pos + 2 <= size; ++entry) {
        const unsigned frames = data[pos + 1];
        pos += 2;
        for (unsigned f = 0; f < frames; ++f) {
            if (pos + 14 > size) return rewritten;
            const bool color = (data[pos] & 0x02u) != 0;
            pos += 14;  // flags .. capture_time_distance
            if (color) {
                if (pos + 4 > size) return rewritten;
                data[pos] = primaries;     // color_primaries: unspecified (LOG) or BT.2020 (HLG)
                data[pos + 1] = transfer;  // transfer_characteristics: unspecified (LOG) or HLG
                data[pos + 2] = matrix;    // matrix_coefficients: BT.709 (LOG) or BT.2020 (HLG/PQ)
                pos += 4;
                ++rewritten;
            }
        }
    }
    return rewritten;
}

}  // namespace rawrcam::video
