// Aspect crops: video frames (VideoCrop.h videoAspectFit, mirrored by Kotlin's VideoCropRequest.aspectFit; the
// same table is in VideoAspectTest.kt) and the JPEG window (JpegAspectCrop.h).
#include <cassert>
#include <cstdint>
#include <iostream>

#include "encoding/jpeg/JpegAspectCrop.h"
#include "video_pipeline/VideoCrop.h"

using rawrcam::encoding::jpeg::aspectCrop;
using rawrcam::encoding::jpeg::cropPlanes;
using rawrcam::encoding::jpeg::scaledCrop;
using rawrcam::video::videoAspectFit;

namespace {
void fit(uint32_t w, uint32_t h, uint32_t n, uint32_t d, uint32_t ew, uint32_t eh) {
    videoAspectFit(w, h, n, d);
    assert(w == ew && h == eh);
}
}  // namespace

int main() {
    fit(3840, 2160, 239, 100, 3840, 1600);  // scope: height floored to 16
    fit(1920, 1080, 2, 1, 1920, 960);
    fit(1920, 1080, 143, 100, 1536, 1080);  // taller than the frame: width is cropped
    fit(4000, 3000, 16, 9, 4000, 2240);
    fit(1920, 1080, 16, 9, 1920, 1080);     // already that ratio
    fit(1920, 1080, 0, 0, 1920, 1080);      // none

    auto c = aspectCrop(4000, 3000, 3, 2);
    assert(c.x == 0 && c.y == 166 && c.width == 4000 && c.height == 2666);
    c = aspectCrop(4000, 3000, 1, 1);
    assert(c.x == 500 && c.y == 0 && c.width == 3000 && c.height == 3000);
    c = aspectCrop(4000, 3000, 16, 9);
    assert(c.x == 0 && c.y == 374 && c.width == 4000 && c.height == 2250);
    c = aspectCrop(4000, 3000, 4, 3);
    assert(c.x == 0 && c.y == 0 && c.width == 4000 && c.height == 3000);
    c = aspectCrop(4000, 3000, 0, 0);
    assert(c.width == 4000 && c.height == 3000);

    // The gain map (a quarter size) gets the same window, scaled, and stays inside its image.
    const auto m = scaledCrop(aspectCrop(4000, 3000, 3, 2), 4000, 3000, 1000, 750);
    assert(m.x == 0 && m.y == 42 && m.width == 1000 && m.height == 667);
    assert(m.x + m.width <= 1000 && m.y + m.height <= 750);

    // Two planes are cropped together, each plane from its own rows.
    const std::uint32_t w = 4, h = 4;
    std::vector<unsigned char> src(w * h * 4 * 2);
    for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<unsigned char>(i < w * h * 4 ? 1 : 2);
    const auto out = cropPlanes(src.data(), w, h, 2, {0, 1, 4, 2});
    assert(out.size() == std::size_t(4) * 2 * 4 * 2);
    assert(out.front() == 1 && out.back() == 2);

    std::cout << "aspect_crop_test ok\n";
}
