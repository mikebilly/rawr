#pragma once

#include <android/log.h>
#include <memory>
#include <utility>

#include "capture/FullSizeFallbacks.h"
#include "imaging/BinnedCorner.h"
#include "imaging/RawSnapshot.h"

namespace rawrcam::capture {
// A failed full-size sensor switch can leave the base readout in the corner.
// Its CFA belongs to the base stream, not to the requested photo mode.
inline void keepBinnedCorner(imaging::RawSnapshot& frame) {
    const auto context = frame.metadata.cameraContext;
    if (!context) return;
    const auto check = imaging::fullSizeBinnedCorner(frame.raw16, frame.width, frame.height,
                                                     context->geometry.pixelArrayWidth,
                                                     context->geometry.pixelArrayHeight,
                                                     frame.metadata.vendorSeamlessMode);
    const uint32_t d = check.divisor;
    if (d <= 1) return;
    const uint32_t width = frame.width / d, height = frame.height / d;
    const auto& base = context->binnedFallbackContext;
    // Crop every detected corner, whatever its size. The full-size context carries the photo
    // stream's CFA (photoCfaBlock), but a corner frame is binned base-stream data, so when a
    // base context was recorded (separate photo stream) its CFA is restored, including for
    // block-CFA photo streams. Without one, the frame's own CFA is kept.
    auto cropped = std::make_shared<metadata::CameraContextMetadata>(*context);
    // Rawr 17U fork: a corner-photo lens (photoKeepsCorner) asked for that corner; it keeps the photo stream's CFA
    // (Bayer for the 15U 95mm 50MP HR, the 2x2 quad for its HR Q, remosaiced next by StillCfaRemosaic).
    if (base && !context->photoKeepsCorner) cropped->cfaBlock = base->cfaBlock;
    cropped->photoReduced25 = false;
    // Rawr 17U fork: a corner of 25 MP or more is the photo the lens asks for (15U 95mm 50MP HR), already Bayer:
    // a 50>25 lens still halves it.
    const bool deliberate = uint64_t(width) * height >= 25'000'000ull;
    cropped->photoHalf = deliberate && context->photoHalf;
    cropped->photoReduced = cropped->photoHalf;  // the reducer runs on photoReduced (ReducedRawMetadata.h)
    if (!context->photoKeepsCorner) cropped->photoPhaseFit = false;
    cropped->geometry.rawBufferWidth = width;
    cropped->geometry.rawBufferHeight = height;
    __android_log_print(ANDROID_LOG_WARN, "RawrCamNative",
                        "FULL_SIZE_BINNED_CORNER requestId=%llu raw=%ux%u kept=%ux%u reason=%s seamlessMode=%lld",
                        static_cast<unsigned long long>(frame.requestId), frame.width, frame.height, width, height,
                        check.reason, static_cast<long long>(frame.metadata.vendorSeamlessMode.value_or(-1)));
    imaging::cropPackedRaw16ToCorner(frame.raw16, frame.width, frame.height, d);
    frame.width = width;
    frame.height = height;
    frame.packedRowStrideBytes = width * 2;
    frame.metadata.cameraContext = std::move(cropped);
    // Rawr 17U fork: a corner of 25 MP or more is the photo the lens asks for, not a fallback (the 15U's
    // 95mm 50MP HR: the HAL returns its remosaiced 8160x6144 frame in the 16320x12288 buffer). Only a smaller
    // corner counts, so the capture screen does not say "saved at 12 MP" over a 50 MP photo.
    if (uint64_t(width) * height < 25'000'000ull)
        fullSizeFallbacks().binnedStills.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace rawrcam::capture
