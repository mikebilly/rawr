#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>

#include "geometry/LensDistortion.h"
namespace rawrcam::monitoring {
class MonitoringOverlayProcessor;
class ImageScopesProcessor;
}  // namespace rawrcam::monitoring
namespace rawrcam::presentation {
class SwapchainRenderer;
}
namespace rawrcam::diagnostics {
class GpuTimingTracker;
}
namespace rawrcam::pipeline {
struct MonitorFrame {
    VkCommandBuffer command;
    uint32_t slotIndex, swapImageIndex, width, height;
    VkImage linearImage, tonemappedImage;
    VkImageView linearView, tonemappedView;
    uint32_t diagnosticMode;
    int sensorOrientationDegrees, displayRotationDegrees, scopeDeviceRotationDegrees;
    bool renderedExposureFeedbackEnabled;
    float shadowLiftEv, blackPointEv;
    bool overlayPresentationEnabled = true;
    // Lens profile calibration to undistort the viewfinder; null = off.
    const rawrcam::geometry::LensDistortionModel* lensWarp = nullptr;
    // Lens profile mirror of the viewfinder (geometry::kLensMirror* bits).
    uint32_t lensMirror = 0;
    // Scope sampling extent in preview pixels from the top-left (0 = whole
    // frame): keeps padded bottom/right raw edges (blank 60 fps rows) out of
    // the waveform and vectorscope.
    uint32_t scopeWidth = 0, scopeHeight = 0;
    // From apos-fandango's rawr-xiaomi14u: the display (tonemapped) image's look scale: rendered at 1/focusDetailScale and upscaled (peaking).
    float focusDetailScale = 1.0f;
};
class MonitorRecorder final {
   public:
    MonitorRecorder(monitoring::MonitoringOverlayProcessor& overlay, monitoring::ImageScopesProcessor& scopes,
                    presentation::SwapchainRenderer& presentation, diagnostics::GpuTimingTracker& timing)
        : monitoringOverlay_(overlay), imageScopes_(scopes), presentation_(presentation), performance_(timing) {}
    VkImageView rawStateView(uint32_t slot) const;
    void recordOverlays(const MonitorFrame& frame) const;
    void recordSceneExposure(VkCommandBuffer command, uint32_t slotIndex, VkImageView linearView, uint32_t width,
                             uint32_t height, const std::array<float, 3>& lumaWeights, float clipLuma,
                             const std::array<float, 4>& spot = {}, uint32_t weighting = 0,
                             const std::array<float, 3>& channelCeilings = {},
                             const std::array<float, 4>& focus = {},
                             const std::array<float, 4>& sample = {}, float inputScale = 1.0f) const;
    void present(const MonitorFrame& frame, uint32_t cropX = 0, uint32_t cropY = 0, uint32_t cropW = 0,
                 uint32_t cropH = 0) const;
    void recordVideoScopes(VkCommandBuffer command, uint32_t frameSlot, VkImageView monitorView, VkImage monitorImage,
                           uint32_t width, uint32_t height, int sensorOrientationDegrees,
                           int deviceRotationDegrees, bool compute = true) const;
    void restoreVideoScopes(VkCommandBuffer command, uint32_t frameSlot) const;

   private:
    static void transitionImageForSampling(VkCommandBuffer command, VkImage image);
    static void transitionImageForCompute(VkCommandBuffer command, VkImage image);
    monitoring::MonitoringOverlayProcessor& monitoringOverlay_;
    monitoring::ImageScopesProcessor& imageScopes_;
    presentation::SwapchainRenderer& presentation_;
    diagnostics::GpuTimingTracker& performance_;
};
}  // namespace rawrcam::pipeline
