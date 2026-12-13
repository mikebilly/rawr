#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rawrcam::develop {

// Rawr 17U fork (Dec 10): hot pixels learned from long-exposure bursts, for the single frames that can't find them.
// A burst proves a site is a sensor defect (it stands out on the same site in its first and last frame); a single frame
// can't tell a defect from a star or a far light. Sites the bursts find are kept per camera and RAW size (a file in the
// app's files folder) and repaired in single frames' JPEG copies. One burst is proof enough: it already saw the site
// stand out alone in its first and last frame, and a repair where none was needed only evens one pixel with its
// neighbours (hot9b, Dec 10: with two bursts required, 32 of 174 hot pixels were left).
namespace HotPixelMemory {

// Adds the sites ([x0, y0, x1, y1, ...]) one burst found, then saves.
void learn(const std::string& cameraId, std::uint32_t width, std::uint32_t height, const std::vector<std::int32_t>& sites);

// The sites found by [minHits] bursts or more, [x0, y0, ...]; empty when none.
std::vector<std::int32_t> sites(const std::string& cameraId, std::uint32_t width, std::uint32_t height, int minHits = 1);

}  // namespace HotPixelMemory
}  // namespace rawrcam::develop
