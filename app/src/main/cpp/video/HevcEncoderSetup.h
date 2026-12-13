#pragma once

#include <media/NdkMediaCodec.h>

#include <cstdint>
#include <string>

#include "video/VideoEncoderPrewarmPolicy.h"

namespace rawrcam::video {

constexpr int kHevcMainProfile = 1;    // HEVCProfileMain.
constexpr int kHevcMain10Profile = 2;  // HEVCProfileMain10.

// How opening the encoder went: the codec to drive and whether it accepted the format.
// [codec] is nullptr when the device has no HEVC encoder at all.
struct HevcEncoderOpening final {
    AMediaCodec* codec = nullptr;
    media_status_t configureStatus = AMEDIA_OK;
    std::string codecName;
    // Rawr 17U fork: the encoder took Main10 HDR10 with static metadata (its SPS already says BT.2020/PQ).
    bool hdr10 = false;
};

// Creates the platform HEVC encoder and configures it exactly as a recording does:
// realtime hints first, then — if the codec refuses them — a fresh instance of the same
// encoder without them, because a refused configure leaves no promise about the codec's
// state (the NDK has no reset). Throws for a software implementation, which cannot keep
// up with a 4K surface feed, exactly as the recorder always has.
// Rawr 17U fork: spec.hdr 1 (PQ) asks first for HEVC Main10 HDR10 with static metadata, then plain Main10.
HevcEncoderOpening prepareHevcEncoder(const HevcVideoEncoderSpec& spec);

// Rawr 17U fork: Dolby Vision profile 8.4 (HLG base layer) on the hardware Dolby Vision encoder; realtime hints first.
// [codec] is nullptr when there is none.
HevcEncoderOpening prepareDolbyVisionEncoder(const HevcVideoEncoderSpec& spec);

// Rawr 17U fork: Dolby Vision chosen in Settings > Video > Codec (NativeAvEngine.nativeSetDolbyVision); used when the
// recording profile is HDR HLG.
void setDolbyVisionChoice(bool dolbyVision) noexcept;
bool dolbyVisionSelected() noexcept;

// Rawr 17U fork: APV (Advanced Professional Video, RFC 9924) on the phone's hardware encoder (c2.qti.apv.encoder on
// the Xiaomi 17 Ultra), profile 422-10, VBR at [bitrate] (bits/s). Same Surface input and colour signalling as HEVC;
// realtime hints first, then a fresh instance without them. [codec] is nullptr when there is no hardware APV encoder.
HevcEncoderOpening prepareApvEncoder(const HevcVideoEncoderSpec& spec, int64_t bitrate);

// Rawr 17U fork, test switch: setprop debug.rawr.video_codec apv records APV instead of HEVC. Its bitrate follows the
// stock camera's APV (about 3.7 bits per pixel per frame: 4K60 ~1.85 Gb/s), at most 2.1 Gb/s (MediaFormat's bitrate
// is a 32-bit int); setprop debug.rawr.apv_mbps <n> sets it.
bool apvRequested() noexcept;
int64_t apvBitrate(int width, int height, int fps) noexcept;

// Rawr 17U fork: the codec chosen in Settings > Video > Codec (NativeAvEngine.nativeSetCodec): APV, and its bits per
// pixel per frame in hundredths (0 = 3.7). [apvSelected] also counts the test switch; [resolvedApvBitrate] is what a
// recording at that size asks for (debug.rawr.apv_mbps first, then the bits per pixel), at most 2.1 Gb/s.
void setApvChoice(bool apv, int bppHundredths) noexcept;
bool apvSelected() noexcept;
int64_t resolvedApvBitrate(int width, int height, int fps) noexcept;

}  // namespace rawrcam::video
