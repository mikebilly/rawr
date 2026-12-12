#include "develop/HotPixelConceal.h"

#include <algorithm>
#include <array>

namespace rawrcam::develop {

std::size_t concealHotPixelsInPackedRaw16(std::vector<uint8_t>& raw16, uint32_t width, uint32_t height,
                                          const std::vector<int32_t>& hotPixelMap) noexcept {
    if (width == 0 || height == 0 || hotPixelMap.size() < 2) return 0;
    const std::size_t expectBytes = static_cast<std::size_t>(width) * height * sizeof(uint16_t);
    if (raw16.size() != expectBytes) return 0;
    auto* pixels = reinterpret_cast<uint16_t*>(raw16.data());

    std::size_t concealed = 0;
    const int32_t w = static_cast<int32_t>(width);
    const int32_t h = static_cast<int32_t>(height);
    for (std::size_t i = 0; i + 1 < hotPixelMap.size(); i += 2) {
        const int32_t x = hotPixelMap[i];
        const int32_t y = hotPixelMap[i + 1];
        if (x < 0 || y < 0 || x >= w || y >= h) continue;
        // Same Bayer-phase neighbors at distance 2 so color plane is preserved.
        std::array<uint16_t, 4> candidates{};
        std::size_t n = 0;
        if (x - 2 >= 0) candidates[n++] = pixels[static_cast<std::size_t>(y) * width + (x - 2)];
        if (x + 2 < w) candidates[n++] = pixels[static_cast<std::size_t>(y) * width + (x + 2)];
        if (y - 2 >= 0) candidates[n++] = pixels[static_cast<std::size_t>(y - 2) * width + x];
        if (y + 2 < h) candidates[n++] = pixels[static_cast<std::size_t>(y + 2) * width + x];
        if (n == 0) continue;
        std::sort(candidates.begin(), candidates.begin() + n);
        const uint16_t median = (n % 2 == 1)
                                    ? candidates[n / 2]
                                    : static_cast<uint16_t>((candidates[n / 2 - 1] + candidates[n / 2] + 1) / 2);
        pixels[static_cast<std::size_t>(y) * width + x] = median;
        ++concealed;
    }
    return concealed;
}

std::vector<int32_t> findIsolatedHotPixels(const std::vector<uint8_t>& raw16, uint32_t width, uint32_t height, float black,
                                           float white) noexcept {
    std::vector<int32_t> out;
    if (width < 5 || height < 5) return out;
    if (raw16.size() != static_cast<std::size_t>(width) * height * sizeof(uint16_t)) return out;
    const auto* px = reinterpret_cast<const uint16_t*>(raw16.data());
    // Measured on the 17 Ultra (hot10/hot11, 1/4 s, ISO 800): defects stand 20 or more 10-bit steps over black with every
    // neighbour within a few steps; 3x the brightest neighbour keeps texture and lights out. A few defects come as a pair
    // (one touching pixel of another colour also lit, up to as bright - hot13 HDR+ B: 47 and 43): allow one such
    // neighbour up to v and repair both pixels.
    const float scale = std::max(1.0f, (white - black) / 959.0f);
    const float minLevel = 20.0f * scale;
    const float floorLevel = 2.0f * scale;
    const int32_t w = static_cast<int32_t>(width), h = static_cast<int32_t>(height);
    for (int32_t y = 2; y < h - 2; ++y) {
        const uint16_t* row = px + static_cast<std::size_t>(y) * width;
        for (int32_t x = 2; x < w - 2; ++x) {
            const float v = float(row[x]) - black;
            if (v <= minLevel) continue;
            const float limit = v / 3.0f;
            const float pairLimit = v;
            bool hot = true;
            int32_t partners = 0, partnerX = 0, partnerY = 0;
            for (int32_t dy = -2; dy <= 2 && hot; ++dy) {
                const uint16_t* r = px + static_cast<std::size_t>(y + dy) * width;
                for (int32_t dx = -2; dx <= 2; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    const bool same = (dx & 1) == 0 && (dy & 1) == 0;
                    const bool near = dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1;
                    if (!same && !near) continue;
                    const float n = std::max(float(r[x + dx]) - black, floorLevel);
                    if (n < limit) continue;
                    if (!same && n <= pairLimit && partners == 0) {
                        partners = 1;
                        partnerX = x + dx;
                        partnerY = y + dy;
                        continue;
                    }
                    hot = false;
                    break;
                }
            }
            if (hot) {
                out.push_back(x);
                out.push_back(y);
                if (partners) {
                    out.push_back(partnerX);
                    out.push_back(partnerY);
                }
            }
        }
    }
    return out;
}

}  // namespace rawrcam::develop
