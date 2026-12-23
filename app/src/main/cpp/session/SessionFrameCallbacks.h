#pragma once
#include "color/AutoKeyExposure.h"
#include "color/ExposureNormalizer.h"
#include "color/HdrHeadroomMeter.h"
#include "color/RawrAutoExposure.h"
#include "imaging/LoficAutoExposure.h"

#include <atomic>
#include <mutex>
#include <utility>
#include <vector>
#include <memory>
#include <optional>
#include "image_scopes/types.h"
#include "pipeline/FrameCapturePort.h"
#include "pipeline/FrameDiagnosticsPort.h"
#include "pipeline/FrameLifecyclePort.h"
namespace rawrcam::session {
class SessionEngine;
class SessionFrameCallbacks final : public pipeline::FrameLifecyclePort,
                                    public pipeline::FrameCapturePort,
                                    public pipeline::FrameDiagnosticsPort {
   public:
    explicit SessionFrameCallbacks(SessionEngine* engine);
    void postDiagnostic(const std::string& line) override;
    // Night Astro's probe (Dec 9): the latest viewfinder frame's exposure and scene brightness, as JSON
    // {"valid","ageMs","shutterNs","iso","keyEv","p90Ev","clipEv"} (log2 luma, relative to the frame's clip luma).
    std::string nightProbe() const;
    // Rawr 17U fork: what the RAWR 17U LUMA look does to the scene now (0, 0 when it does not apply).
    struct Daylight17u {
        float liftEv = 0.0f, shadows = 0.0f, rangeCut = 0.0f, highlightsCut = 0.0f;
    };
    Daylight17u daylight17u() const;
    // While on, the scene meter runs on every viewfinder frame even with rawr AE off (Night's manual exposure).
    void setNightProbeActive(bool on) {
        nightProbeActive_.store(on, std::memory_order_relaxed);
        if (on) {
            std::lock_guard<std::mutex> lock(probeMutex_);
            probe_ = NightProbe{};
        }
    }
    void observePreviewBlackFloor(const metadata::FrameMetadataSnapshot& frame,
                                   const std::optional<std::array<float, 4>>& floor) override;
    void postAudit(const std::string& line) override;
    void notifySwapchainOutOfDate() override;
    void finalizeDetachedStill() override;
    float postGainFor(const rawrcam::metadata::FrameMetadataSnapshot& metadata) override;
    // HDR+ Bracketed: the lift (EV) the viewfinder showed this frame with.
    std::optional<float> normalizedLiftEv(std::uint64_t timestampNs) const;
    // Rawr AE's highlight headroom (<= 0 EV: how far under the shown exposure the sensor runs), nullopt when Rawr AE is
    // not driving the exposure.
    std::optional<float> rawrHeadroomEv() const;
    void applyAutoKey(tonemap::TonemapParams& tone, const rawrcam::metadata::FrameMetadataSnapshot& metadata) override;
    void advanceStill() override;
    bool isStillCaptureRequested() override;
    bool isFullSizeStillCopy(const rawrcam::metadata::FrameMetadataSnapshot& metadata) override;
    void observeFullSizeStillCopy(const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                                  const rawrcam::color::FrameColorTransform& color) override;
    bool fullSizeStillPending() override;
    bool deferSubmittedFrame(const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                             const rawrcam::color::FrameColorTransform& colorState,
                             const tonemap::TonemapParams& tonemapParams, float aePostGain, bool filmEnabled,
                             const spektrafilm_native::FilmLook& filmLook) override;
    bool beginDeferredSnapshot(AImage* imageLease, AHardwareBuffer* ahb, std::uint64_t timestampNs,
                               int acquireFenceFd = -1) override;
    void discardScopesSlot(std::uint32_t slotIndex) override;
    void retireScopesSlot(std::uint32_t slotIndex) override;
    std::optional<RenderedFeedback> consumeExposureFeedback(std::uint32_t slotIndex) override;
    bool sceneKeyMeteringEnabled() override;
    std::array<float, 4> sceneMeteringSpot() override;
    uint32_t sceneMeteringWeighting() override;
    std::array<float, 4> sceneMeteringFocus() override;
    std::array<float, 4> sceneWbSample() override;
    std::optional<SceneKeyFeedback> updateSceneKey(std::uint32_t slotIndex,
                                                   const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                                                   std::uint64_t timestampNs, bool recording) override;
    bool overlayNeedsRawState() override;
    void recordAuditFrame(const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                          const rawrcam::color::FrameColorTransform& colorState) override;
    void integrityComplete(std::uint32_t slotIndex) override;
    bool cpuCopyNeedsSample() override;
    CpuCopyOutcome sampleCpuCopy(AImage* image, AHardwareBuffer* ahb, int acquireFenceFd,
                                 std::uint64_t timestampNs) override;

    bool detachedCaptureActive() const noexcept override;
    void resetStillProcessing() noexcept override;
    void configureStillSnapshot(uint32_t width, uint32_t height, uint64_t generation) override;
    void configureMultiframe(uint32_t width, uint32_t height, uint32_t cfa) override;
    void resetMultiframe() noexcept override;
    void shutdownMultiframe() noexcept override;
    bool multiframeEnabled() const noexcept override;
    void recordMultiframeFrame(VkCommandBuffer command, VkImage rawCopy, uint64_t timestampNs,
                               const metadata::FrameMetadataSnapshot& metadata,
                               const color::FrameColorTransform& color) override;
    void recordMultiframeFrameFromBuffer(VkCommandBuffer command, VkBuffer rawBuffer, uint32_t rowLengthPixels,
                                         uint64_t timestampNs, const metadata::FrameMetadataSnapshot& metadata,
                                         const color::FrameColorTransform& color) override;
    void commitMultiframeFrame(uint64_t timestampNs) noexcept override;
    void discardMultiframeFrame(uint64_t timestampNs) noexcept override;
    void retireMultiframeFrame(uint64_t timestampNs) noexcept override;

   private:
    SessionEngine* engine_;
    // Frame-thread only (slot retire).
    rawrcam::color::AutoKeySmoother autoKeySmoother_;
    rawrcam::color::AutoKeySmoother keySmoother_, highlightSmoother_;
    rawrcam::color::HdrHeadroomMeter headroomMeter_;
    // Frame lane and still admission both ask for lifts.
    mutable std::mutex normalizerMutex_;
    rawrcam::color::ExposureNormalizer normalizer_;
    // rawr auto exposure: metered at slot retire, read by postGainFor.
    mutable std::mutex rawrAeMutex_;
    struct NightProbe {
        std::uint64_t timestampNs = 0;
        double shutterNs = 0, iso = 0;
        float keyEv = 0, p90Ev = 0, clipEv = 0;
        bool valid = false;
    };
    mutable std::mutex probeMutex_;
    NightProbe probe_;
    std::atomic<bool> nightProbeActive_{false};
    // Rawr 17U fork (Dec 15): one controller per lens (camera generation). A lens switch keeps the one it leaves (the
    // lens stays parked at that controller's last request) and takes back the one of the lens it returns to, so
    // fast dialing never starts a lens's exposure over; the in-flight frames of the lens left meter their own.
    std::unique_ptr<rawrcam::color::rawr_ae::Controller> rawrAe_ = std::make_unique<rawrcam::color::rawr_ae::Controller>();
    rawrcam::imaging::lofic_ae::LiveController loficAe_;
    rawrcam::imaging::lofic_ae::PreviewIso loficPreviewIso_;
    rawrcam::color::rawr_ae::ExposureFilter loficNormal_;
    std::uint32_t loficAeLogCounter_ = 0;
    std::uint32_t rawrAeLogCounter_ = 0;
    std::uint64_t rawrAeCameraGeneration_ = 0;
    // Rawr 17U fork: what the scene does to the look's Local tone now (rawrAeMutex_).
    float sceneShadows_ = 0.0f, sceneRangeCut_ = 0.0f, sceneHighlightsCut_ = 0.0f;
    std::uint64_t sceneToneNs_ = 0;
    void setSceneTone(float shadows, float rangeCut, float highlightsCut, std::uint64_t timestampNs);
    std::vector<std::pair<std::uint64_t, std::unique_ptr<rawrcam::color::rawr_ae::Controller>>> rawrAeStash_;
    // Makes `generation`'s controller current (guarded by rawrAeMutex_); returns false when it starts fresh.
    bool selectRawrAeLocked(std::uint64_t generation);
    std::optional<float> lastShownResidualEv_;  // guarded by rawrAeMutex_; the viewfinder's last Rawr AE lift
    std::uint64_t lastShownResidualNs_ = 0;     // its frame's sensor timestamp
    bool rawrAeEngaged() const;
    // WB sampler: turns the measured sample into a Manual WB request. Rawr 17U fork.
    void updateWbPick(const image_scopes::SceneExposureStatsData* stats);
    void updateRawrAe(const image_scopes::SceneExposureStatsData* stats, float clipLuma, float meterScale,
                      const rawrcam::metadata::FrameMetadataSnapshot& metadata, std::uint64_t timestampNs);
    void updateHdrHeadroom(const image_scopes::SceneExposureStatsData* stats, float clipLuma,
                           const rawrcam::metadata::FrameMetadataSnapshot& metadata, std::uint64_t timestampNs);
};

}  // namespace rawrcam::session
