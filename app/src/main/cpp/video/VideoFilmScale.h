#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cmath>
#include <cstdint>

#include <spektrafilm/SpektraFilm.h>

#include "imaging/FrameLimits.h"

namespace rawrcam::video {

// Rawr 17U fork: film in video at a reduced size. The Spektrafilm engine runs on the frame reduced to about 960x540
// pixels (1080p: half a side, 4K: a quarter) and video_film_scale.comp carries the film's colour and tone back to full
// size with the full frame's luminance detail. The size is set by power, measured on the 17U in 4K 30 fps 10-bit
// (Dec 12, battery power every 5 s): without the film (the one-pass fast path) about 3.6 W; with the engine at
// 1344x756 7.0-8.8 W (the phone's thermal limit steps in after ~90 s and frames drop), at 960x540 about 5.7 W, at
// 768x432 about 6.1 W, at 576x324 about 4.9 W (samples are noisy, +-1 W). The aim is a peak of 7 W.
inline constexpr uint64_t kFilmPixels = uint64_t(960) * 540;
// The reduction factor for a frame: 1 (the film at full size) up to about 960x540.
inline float filmReduction(uint32_t width, uint32_t height) noexcept {
    const double pixels = double(width) * double(height);
    return pixels <= double(kFilmPixels) * 1.1 ? 1.0f : float(std::sqrt(pixels / double(kFilmPixels)));
}
inline bool filmReducedSize(uint32_t width, uint32_t height) noexcept { return filmReduction(width, height) > 1.0f; }
// A side of the frame at the film's size (rounded up to even).
inline uint32_t filmReduced(uint32_t side, float reduction) noexcept {
    const auto reduced = uint32_t(std::ceil(double(side) / double(reduction)));
    return (reduced + 1u) & ~1u;
}

// What a recording's film keeps: grain, DIR couplers and the camera diffusion (realtime path, +2.5 ms at 1344x756).
// The scanner (+12.6 ms at 1080p), halation (+35.5 ms) and the print diffusion don't fit. Above 30 fps there is no
// film (the tonemap).
inline bool videoFilmAllowed(uint32_t fps) noexcept { return fps == 0 || fps <= 30; }
// The user's look limited for a recording.
inline spektrafilm_native::FilmLook videoFilmLook(spektrafilm_native::FilmLook look) noexcept {
    look.halationEnabled = false;
    look.scannerEnabled = false;
    look.printDiffusionEnabled = false;
    return look;
}
// The engine's size for a [width]x[height] recording with [look] (already limited).
inline VkExtent2D videoFilmExtent(uint32_t width, uint32_t height, const spektrafilm_native::FilmLook& look) noexcept {
    const float reduction = filmReduction(width, height);
    VkExtent2D extent{reduction > 1.0f ? filmReduced(width, reduction) : width,
                      reduction > 1.0f ? filmReduced(height, reduction) : height};
    (void)look;
    return extent;
}

class VideoFilmScale final {
   public:
    // [tenBit]: the encoder's image is RGB10A2 (else RGBA8).
    VideoFilmScale(VkDevice device, bool tenBit);
    ~VideoFilmScale();
    VideoFilmScale(const VideoFilmScale&) = delete;
    VideoFilmScale& operator=(const VideoFilmScale&) = delete;

    // Pass 0: [fullInput] (full size, RGBA16F, GENERAL) area-averaged into [halfInput] (the reduced size).
    void recordDown(VkCommandBuffer command, uint32_t slot, VkImageView fullInput, VkImageView halfInput,
                    uint32_t fullWidth, uint32_t fullHeight, uint32_t reducedWidth = 0, uint32_t reducedHeight = 0);
    // Pass 1: [halfFilm] (the engine's output for [halfInput], RGBA16F) back to full size into [fullFilm] - the
    // encoder's image - with the detail of [fullInput]. All GENERAL.
    void recordUp(VkCommandBuffer command, uint32_t slot, VkImageView fullInput, VkImageView halfInput,
                  VkImageView halfFilm, VkImageView fullFilm, uint32_t fullWidth, uint32_t fullHeight,
                  uint32_t reducedWidth = 0, uint32_t reducedHeight = 0);
    // [reducedWidth]/[reducedHeight]: the film's size when it is not the default for the frame (0).

   private:
    void bind(VkCommandBuffer command, uint32_t set, VkImageView fullInput, VkImageView halfInput,
              VkImageView halfFilm, VkImageView fullFilm);
    void dispatch(VkCommandBuffer command, uint32_t fullWidth, uint32_t fullHeight, uint32_t pass,
                  uint32_t reducedWidth, uint32_t reducedHeight);
    void destroy() noexcept;
    VkDevice device_;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    // Two sets per frame slot (down, up): a set is only rewritten once its slot's previous frame has finished.
    std::array<VkDescriptorSet, 2 * rawrcam::imaging::kRealtimeFramesInFlight> sets_{};
};

}  // namespace rawrcam::video
