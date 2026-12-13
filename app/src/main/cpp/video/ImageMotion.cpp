#include "video/ImageMotion.h"

namespace rawrcam::video {

ImageMotionResult measureImageMotion(const uint8_t* previous, const uint8_t* current, int w, int h) {
    return estimateImageMotion(previous, current, w, h);
}

}  // namespace rawrcam::video
