// Rawr 17U fork: RAW video lossless JPEG (LJ92) on the GPU - shared by the three passes.
// A frame is cut into tiles of whole rows; each tile is one LJ92 stream (2 components of half width, predictor 1:
// the previous sample of the same colour, the sample above for the first two of a row, 2^(bits-1) on the tile's first
// row), its samples coded in row order. Values stay under 2^15: a difference fits 16 bits; SSSS 16 only for a 0 on
// a tile's first row (predicted from 2^15), coded without extra bits.
layout(push_constant) uniform PC {
    uint width;          // samples per row
    uint height;         // rows in the frame
    uint tileRows;       // rows per tile (the last tile may have fewer)
    uint tileCount;
    uint initial;        // 2^(bits-1)
    uint blocksPerTile;  // blocks of 1024 samples
    uint wordsPerTile;   // bitstream capacity per tile (32-bit words)
}
pc;
layout(set = 0, binding = 0, std430) readonly buffer Src { uint src[]; };          // RAW16 frame, 2 samples per word
layout(set = 0, binding = 1, std430) readonly buffer Tables { uint tables[]; };    // per tile: 17 codes << SSSS, 17 lengths
layout(set = 0, binding = 2, std430) buffer Blocks { uint blocks[]; };             // per tile and block: bits, then offsets
layout(set = 0, binding = 3, std430) buffer TileBits { uint tileBits[]; };         // per tile: total bits
layout(set = 0, binding = 4, std430) buffer Freq { uint freq[]; };                 // per tile: 17 SSSS counts, then max
layout(set = 0, binding = 5, std430) buffer Bits { uint bits[]; };                 // per tile: big-endian bit words

const uint kThreads = 256u;
const uint kPerThread = 4u;
const uint kBlock = kThreads * kPerThread;

uint sampleAt(uint row, uint x) {
    uint i = row * pc.width + x;
    return (src[i >> 1u] >> ((i & 1u) * 16u)) & 0xFFFFu;
}

uint tileSamples(uint tile) {
    uint row0 = tile * pc.tileRows;
    return min(pc.tileRows, pc.height - row0) * pc.width;
}

// The difference of sample s (row order inside the tile) from its predictor.
int diffAt(uint tile, uint s) {
    uint y = s / pc.width, x = s - y * pc.width, row = tile * pc.tileRows + y;
    uint v = sampleAt(row, x);
    uint p = x >= 2u ? sampleAt(row, x - 2u) : (y == 0u ? pc.initial : sampleAt(row - 1u, x));
    return int(v) - int(p);
}

uint ssssOf(int d) {
    uint a = uint(abs(d));
    return a == 0u ? 0u : uint(findMSB(a)) + 1u;
}

const uint kTable = 34u;
// Code (Huffman code then the difference's low bits) and its length.
void codeOf(uint tile, int d, out uint value, out uint len) {
    uint sz = ssssOf(d);
    uint extra = sz == 16u ? 0u : uint(d + (d >> 31)) & ((1u << sz) - 1u);
    value = tables[tile * kTable + sz] | extra;
    len = tables[tile * kTable + 17u + sz];
}
