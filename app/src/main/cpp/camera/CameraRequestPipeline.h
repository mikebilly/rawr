#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

#include "camera/CameraBackend.h"
#include "camera/CameraCallbacks.h"
#include "camera/CameraRequestControls.h"
#include "camera/CameraRequestProvenance.h"
namespace rawrcam::camera {
class CameraRequestPipeline final {
   public:
    using Diagnostic = std::function<void(const std::string&)>;
    explicit CameraRequestPipeline(Diagnostic diagnostic) : diagnostic_(std::move(diagnostic)) {}
    bool submit(CameraSessionDriver*, CameraRequest*, const CameraControlState&, const CameraMeteringRequest&);
    RequestStatus applySessionCadence(CameraRequest*, const CameraControlState&);
    // One-off burst of AE-off copies of the repeating request (HDR+ bracket
    // dark frames), tagged with optimizedStillRequestId = tagId. The
    // repeating request keeps running and resumes after the burst.
    struct BracketExposure {
        int64_t exposureTimeNs = 0;
        int32_t sensitivity = 0;  // request coordinate
    };
    // prepare (optional) adjusts each copy before submit, e.g. full-size still
    // targets and keys; false aborts the burst.
    using PrepareRequest = std::function<bool(CameraRequest*)>;
    bool captureBracket(CameraSessionDriver*, const CameraRequest* repeating, const CameraControlState&, const std::vector<BracketExposure>&, uint64_t tagId,
                        const PrepareRequest& prepare = {});
    // The same AE-off copy (one exposure) as the new repeating request, tagged
    // tagId. The caller restores the normal repeating request with submit().
    bool repeatBracket(CameraSessionDriver*, const CameraRequest* repeating, const CameraControlState&, const BracketExposure&, uint64_t tagId,
                       const PrepareRequest& prepare = {});
    // One-shot copy of the repeating request carrying an AF trigger. The
    // repeating request itself stays at IDLE: a trigger left in it repeats on
    // every frame until replaced and restarts the AF scan (vivo X300 Ultra:
    // the provider crashes in the restarted low-light scan).
    bool captureAfTrigger(CameraSessionDriver*, const CameraRequest* repeating, const CameraControlState&,
                          CameraFocusTrigger trigger);
    // Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5): a one-shot copy of the repeating request as it is (its AE mode kept), adjusted by prepare,
    // tagged tagId when non-zero (0: an untagged trigger frame, e.g. the AE precapture).
    bool captureOneShot(CameraSessionDriver*, const CameraRequest* repeating, const CameraControlState&, uint64_t tagId,
                        const PrepareRequest& prepare, const char* what);
    // Flash burst: [count] one-shot copies of the repeating request (its flash AE mode kept), submitted
    // together and all tagged tagId; the camera keeps the flash lit across them.
    bool captureOneShotBurst(CameraSessionDriver*, const CameraRequest* repeating, const CameraControlState&,
                             uint64_t tagId, uint32_t count, const PrepareRequest& prepare, const char* what);
    uint64_t latestSubmittedSerial() const noexcept { return latestSubmittedRequestSerial_; }
    int lastCaptureSequence() const noexcept { return lastCaptureSequence_; }
    void retire() noexcept { provenance_.clear(); }

   private:
    const CameraRequestProvenance* attach(CameraRequest*, const CameraControlState&, bool focusStart = false);
    bool prepareBracketRequest(CameraRequest*, const CameraControlState&, const BracketExposure&, uint64_t tagId,
                               const PrepareRequest&);
    void diag(const std::string& line) const {
        if (diagnostic_) diagnostic_(line);
    }
    Diagnostic diagnostic_;
    int lastCaptureSequence_ = -1;
    uint64_t nextRequestSerial_ = 1, latestSubmittedRequestSerial_ = 0;
    std::vector<std::unique_ptr<CameraRequestProvenance>> provenance_;
};
}  // namespace rawrcam::camera
