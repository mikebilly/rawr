#pragma once

#include <atomic>
#include <functional>
#include <optional>

#include "capture/CaptureRequest.h"
#include "capture/multiframe/BracketCollector.h"
#include "capture/multiframe/MultiframeFrameRing.h"
#include "capture/multiframe/mfsr/MfsrCaptureService.h"

namespace rawrcam::capture::multiframe {
// Owns ZSL ring, frozen shutter burst and MFSR service; called on the session frame lane.
class MultiframeCaptureCoordinator final {
   public:
    using PostGain = std::function<float(const metadata::FrameMetadataSnapshot&)>;
    MultiframeCaptureCoordinator(vulkan::VulkanContext& context, std::mutex& queueMutex, std::string filesDir,
                                 PostGain postGain);
    ~MultiframeCaptureCoordinator();
    // Set before configure() when the camera route has a capture stream: configureFullSize follows within the same
    // camera start, so configure() builds neither the viewfinder-size ZSL ring nor a warm arena for that size.
    void setFullSizeExpected(bool expected) noexcept { fullSizeExpected_ = expected; }
    void configure(uint32_t width, uint32_t height, uint32_t cfa);
    // Capture-stream lens: merges take full-size bursts (adoptPreparedCapture)
    // at this size, and the viewfinder ZSL ring stays unallocated.
    void configureFullSize(uint32_t width, uint32_t height, uint32_t cfa);
    void reset() noexcept;
    void shutdown() noexcept;
    void recordFrame(VkCommandBuffer command, VkImage rawCopy, uint64_t timestampNs,
                     const metadata::FrameMetadataSnapshot& metadata, const color::FrameColorTransform& color);
    void recordFrameFromBuffer(VkCommandBuffer command, VkBuffer rawBuffer, uint32_t rowLengthPixels,
                               uint64_t timestampNs, const metadata::FrameMetadataSnapshot& metadata,
                               const color::FrameColorTransform& color);
    void commitFrame(uint64_t timestampNs) noexcept;
    void discardFrame(uint64_t timestampNs) noexcept;
    void retireFrame(uint64_t timestampNs) noexcept;
    void setPersistZslRingEnabled(bool enabled) noexcept;
    void setExperimentalMultiframeEnabled(bool enabled) noexcept;
    bool experimentalMultiframeEnabled() const noexcept { return experimentalMultiframeEnabled_; }
    bool multiframeWorkActive() const noexcept { return mfsrService_ && mfsrService_->isWorkerActive(); }
    // A started burst not yet saved still needs the camera (see MfsrCaptureService::spoolingActive).
    bool holdsCameraFrames() const noexcept { return mfsrService_ && mfsrService_->spoolingActive(); }
    uint32_t prepareExperimentalMultiframeOnShutter(uint32_t maxFrames = 30u) noexcept;
    uint64_t startPreparedMultiframeCapture(encoding::dng::DngCaptureContext baseDng,
                                            encoding::dng::DngCaptureContext mergedDng,
                                            rawrcam::capture::JpegCaptureRequest mergedJpeg, bool dumpRzslRequested,
                                            MultiframeTuning tuning, MultiframeBaseFrameMode baseFrameMode,
                                            const tonemap::TonemapParams& tone, bool filmEnabled,
                                            const spektrafilm_native::FilmLook& filmLook,
                                            std::optional<BracketPlan>* bracketPlan = nullptr) noexcept;
    void cancelPreparedMultiframeCapture() noexcept;
    // A burst assembled outside the ring (full-size stills); false when one is pending.
    bool adoptPreparedCapture(std::unique_ptr<PendingMultiframeCapture> capture) noexcept;
    // Reference of the burst frozen by prepareExperimentalMultiframeOnShutter.
    std::uint32_t preparedFrameCount() const {
        return pendingMultiframeCapture_ ? static_cast<std::uint32_t>(pendingMultiframeCapture_->frames.size()) : 0u;
    }
    std::optional<metadata::FrameMetadataSnapshot> preparedReferenceMetadata() const {
        if (!pendingMultiframeCapture_) return std::nullopt;
        return pendingMultiframeCapture_->referenceMetadata;
    }
    // HDR+ bracketed post-shutter frames: brackets armed / finished (all
    // frames in, abandoned, or timed out). opened != done: hold still.
    struct BracketHold {
        std::uint64_t opened = 0, done = 0;
    };
    BracketHold bracketHold() const noexcept {
        const auto done = bracketHold_->done.load(std::memory_order_acquire);
        return {bracketHold_->opened.load(std::memory_order_acquire), done};
    }
    // The camera rejected the bracket requests: stop waiting for them.
    void abandonBracket(std::uint64_t bracketRequestId) noexcept;
    // Long exposure burst (shutter past the viewfinder cap): a collector for
    // up to maxFrames post-shutter frames tagged with its requestId, sized to
    // the free ring slots. Null when the ring cannot take a burst.
    std::shared_ptr<BracketCollector> armLongExposureBurst(std::uint32_t maxFrames) noexcept;
    std::shared_ptr<BracketCollector> armRextureLongFrames(std::uint32_t maxFrames) noexcept;
    bool appendRextureLongFrame(FrozenBurst frame, std::uint32_t maxFrames) noexcept;
    std::string pollMultiframeDngCompletion();
    std::string pollMultiframeJpegCompletion();
    void setFilmAssetManager(AAssetManager* assets) {
        if (mfsrService_) mfsrService_->setFilmAssetManager(assets);
    }
    void setPersistentEngineEnabled(bool enabled) {
        if (mfsrService_) mfsrService_->setPersistentEngineEnabled(enabled);
    }

   private:
    void initializeZslIfNeeded() noexcept;
    void resetZsl() noexcept;
    vulkan::VulkanContext& vulkanContext_;
    PostGain postGainFor_;
    MfsrCaptureService::Geometry config_{};
    bool configured_ = false;
    bool persistZslRingEnabled_ = false;
    bool fullSizeOnly_ = false;
    bool fullSizeExpected_ = false;
    bool experimentalMultiframeEnabled_ = false;
    std::unique_ptr<MultiframeFrameRing> multiframeFrameRing_;
    std::unique_ptr<MfsrCaptureService> mfsrService_;
    std::unique_ptr<PendingMultiframeCapture> pendingMultiframeCapture_;
    // Collector awaiting tagged post-shutter frames, under the session lock like the ring.
    std::shared_ptr<BracketCollector> activeBracket_;
    std::uint64_t nextBracketRequestId_ = metadata::kFirstMultiframeBracketRequestId;
    struct BracketHoldCounters {
        std::atomic<std::uint64_t> opened{0}, done{0};
    };
    // Shared with collectors, which may outlive a session reconfigure.
    std::shared_ptr<BracketHoldCounters> bracketHold_ = std::make_shared<BracketHoldCounters>();
    void abandonActiveBracket() noexcept;
};
}  // namespace rawrcam::capture::multiframe
