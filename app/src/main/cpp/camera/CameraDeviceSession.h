#pragma once
#include <android/native_window.h>
#include <camera/NdkCameraManager.h>
#include <media/NdkImageReader.h>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "camera/CameraBackend.h"
#include "camera/CameraCallbacks.h"
#include "camera/CameraRequestPipeline.h"
#include "camera/SessionRecipe.h"
#include "camera/SessionRecipeLog.h"
#include "camera/CameraRouting.h"
#include "metadata/CameraContextMetadata.h"
namespace rawrcam::camera {
struct CameraReaderRetirement {
    uint64_t generation = 0;
    bool destroy = false;
    std::vector<uint64_t> others;  // camera 0 route: the other lenses' readers (destroy them too)
};
class CameraDeviceSession final {
   public:
    using Diagnostic = std::function<void(const std::string&)>;
    CameraDeviceSession();
    ~CameraDeviceSession();
    CameraDeviceSession(const CameraDeviceSession&) = delete;
    CameraDeviceSession& operator=(const CameraDeviceSession&) = delete;
    // Reads characteristics and negotiates the RAW stream. Returns the route
    // with `stream` resolved, or nullopt when the camera can't be used.
    // retry = a repeat of a start the camera service rejected as unlisted: no discovery sweep and no reject line per
    // attempt (the sweep probes up to 63 ids and logs each), it runs once for the attempt that finds the camera.
    std::optional<LensRoute> select(const LensRoute&, const Diagnostic&, bool retry = false);
    // Rawr 17U fork: the RAW size a route would stream, negotiated as select() does, without selecting it.
    std::optional<std::pair<uint32_t, uint32_t>> negotiatedRawSize(const LensRoute& route) const;
    // True when the last select() failed only because the camera service does not list a camera id this process
    // has opened before: the id comes back once the HAL finishes closing the device (after a forced close).
    bool lastSelectRejectedTransient() const noexcept { return selectRejectedTransient_; }
    CameraControlState initialControls(const LensRoute& route) const;

    // Rawr 17U fork (Dec 23), camera 0 route: one session on a logical camera streams the RAW of several of its lenses
    // (one physical output each, its own reader and generation); the repeating request targets the lens in use only,
    // and a switch only moves the target (no second device, so none of the provider's close-beside crashes). The
    // session's own fields are the lens in use's; groupLenses_ holds the others and trades places at a switch.
    struct GroupLens {
        LensRoute route;  // as select() resolved it (cameraId = the logical camera, physicalCameraId = the lens)
        uint64_t generation = 0;
        metadata::CameraContextMetadataPtr context;
        ANativeWindow* window = nullptr;
        std::optional<LevelOverride> staticLevels, captureStaticLevels;
        CameraControlState control;  // its initial controls (its own physical camera's limits)
    };
    // The other lenses, before createSession (their readers already made). Cleared by release().
    void setGroupLenses(std::vector<GroupLens> lenses) { groupLenses_ = std::move(lenses); }
    bool grouped() const noexcept { return !groupLenses_.empty(); }
    const std::vector<GroupLens>& groupLenses() const noexcept { return groupLenses_; }
    const GroupLens* groupLens(const std::string& lensId) const noexcept {
        for (const auto& g : groupLenses_)
            if (g.route.lensId == lensId) return &g;
        return nullptr;
    }
    // A selected route as a group lens (its generation, context and levels), for another session's group: this
    // object only selected it, it never opens.
    GroupLens takeSelectedAsGroupLens(const LensRoute& selected) const;
    // Adds (or takes off) a group lens's output on the repeating request and sends it again as it is (targets only).
    bool setGroupLensTargeted(const std::string& lensId, bool targeted, const Diagnostic&, bool resubmit = true);
    // The group lens becomes the lens in use: its generation, context, window, levels and route trade places with the
    // lens in use's; its request-scope keys go on the request. The request's targets do not change, nothing is sent.
    // Returns the route of the lens that went out.
    std::optional<LensRoute> activateGroupLens(const std::string& lensId, const Diagnostic&);
    // Rawr 17U fork (Dec 23, audit 10): a group lens's request-scope keys (the tele's optics position) on the request
    // before it is the lens in use (the camera 0 cut request streams it already). Nothing is sent; activateGroupLens
    // applies the same keys again. restoreActiveLensKeys undoes it when the cut is given up: that lens's keys off the
    // request (those the lens in use shares stay), the lens in use's back on.
    bool applyGroupLensKeys(const std::string& lensId, const Diagnostic&);
    bool restoreActiveLensKeys(const std::string& lensId, const Diagnostic&);
    // The session's own generation (its callbacks' SessionIdle and close key): the lens in use's until a switch.
    uint64_t sessionGeneration() const noexcept { return sessionGeneration_ ? sessionGeneration_ : generation_; }
    // A lens's initial controls from its own physical camera (a logical camera's limits are its main lens's).
    CameraControlState physicalInitialControls(const LensRoute& route) const;
    // Releases the controller lock while waiting; stillCurrent is checked with
    // that lock held before touching session state after each wait.
    bool open(const LensRoute&, CameraCallbacks&, const Diagnostic&, std::unique_lock<std::mutex>&,
              const std::function<bool()>& stillCurrent);
    // The recipe fixes the session's structure: templates, the companion (a small discarded output next to
    // RAW; some HALs, MediaTek among them, accept a RAW-only session but never deliver a RAW buffer), the
    // aux JPEG, the startup delay and how long the vendor gate is held.
    bool createSession(ANativeWindow*, const std::optional<LensRoute>&, const SessionRecipe&, const CameraControlState&,
                       const CameraMeteringRequest&, CameraCallbacks&, CameraRequestPipeline&, const Diagnostic&,
                       const std::function<bool(int32_t)>& waitForStartup);
    // closeUnlocked: the session is closed with the lock released (hidden from session() meanwhile), for a close
    // that can wait on camera callbacks still in flight, which take the controller lock (photo-session switches).
    bool retire(std::unique_lock<std::mutex>&, std::optional<std::chrono::milliseconds>, const char*,
                const Diagnostic&, bool closeUnlocked = false);
    void forceRetire(const char*, const Diagnostic&);
    CameraReaderRetirement release(const Diagnostic&);
    void sessionClosed(uint64_t generation, const void* session);
    void rollbackUnacceptedContext() noexcept;
    void setRawWindow(ANativeWindow* window) noexcept {
        rawWindow_ = window;
        readerGeneration_ = generation_;
    }
    // Window of LensRoute::photoStream: a session output no repeating request targets.
    void setCaptureWindow(ANativeWindow* window) noexcept { captureWindow_ = window; }
    bool stopViewfinderForPhotos() const noexcept { return stopViewfinderForPhotos_; }
    // LensRoute::separatePhotoSession: the viewfinder session runs without the photo stream, and full-size
    // stills go through captureFullSizeInPhotoSession.
    bool separatePhotoSession() const noexcept { return separatePhotoSession_; }
    // The viewfinder session is down for a photo-only session (open, or between the two).
    bool viewfinderSessionDown() const noexcept { return viewfinderDown_; }
    bool photoSessionOpen() const noexcept { return photoSessionOpen_; }
    bool hasCaptureStream() const noexcept { return captureConfigured_; }
    // Burst of full-size stills (one per exposure, tagged tagId): copies of the
    // repeating request that also fill the capture stream, with STILL_CAPTURE
    // intent and the lens's still-scope keys.
    bool captureFullSize(CameraRequestPipeline&, const CameraControlState&,
                         const std::vector<CameraRequestPipeline::BracketExposure>&, uint64_t tagId, const Diagnostic&);
    // Separate-photo-session lenses: closes the viewfinder session and configures one holding only the photo
    // stream (a shot of several captureFullSize calls keeps it open), then sends the stills there: the
    // still template, the lens's request- and still-scope keys, the focus distance the viewfinder had. Releases
    // the lock while sessions close. On false the caller restores the viewfinder (restoreViewfinderSession).
    bool captureFullSizeInPhotoSession(std::unique_lock<std::mutex>&, CameraRequestPipeline&, const CameraControlState&,
                                       const std::vector<CameraRequestPipeline::BracketExposure>&, uint64_t tagId,
                                       const Diagnostic&);
    // Closes the photo-only session and configures the viewfinder session again, as it was started but with the
    // given controls and no startup delay. True when the viewfinder session was already up.
    bool restoreViewfinderSession(std::unique_lock<std::mutex>&, const CameraControlState&, const CameraMeteringRequest&,
                                  const Diagnostic&);
    // A lens with decision-scope keys repeats a decision request before its
    // full-size stills: a copy of the repeating request at the lowest ISO
    // carrying those keys, filling only the companion YUV. The vivo HAL
    // decides between the full-size and the binned readout only on a
    // viewfinder frame with com.vivo.current_ui_module 74, from that frame's
    // gain, and keeps the decision for later stills (of any app). The RAW
    // viewfinder stream must not receive such frames (device error). Once a
    // decision frame is in, the caller stops repeating for the stills
    // (stopRepeating) and restores the normal repeating request after them:
    // a still over ~4 s fails (device error) while the RAW viewfinder repeats,
    // and frames repeating through it complete before it, so the NDK drops
    // the still's out-of-order result.
    bool hasFullSizeDecision() const noexcept;
    bool repeatFullSizeDecision(CameraRequestPipeline&, const CameraControlState&, uint64_t tagId, const Diagnostic&);
    bool stopRepeating(const Diagnostic&);
    // A device kept open for the next lens (keepDeviceForNextOpen) is not "the open device":
    // a start must still run and reuse it through open().
    bool hasDevice() const noexcept { return device_ != nullptr && !deviceKept_; }
    // The next release() keeps the device open when the next open() is for the same
    // cameraId, so a lens switch between physical cameras of one logical camera only rebuilds the
    // capture session. Samsung (S23 Ultra) blocks reopening a just-closed camera for 1.5-3.5 s.
    void keepDeviceForNextOpen(const std::string& cameraId) { keepForCameraId_ = cameraId; }
    // Closes a device kept for the next lens when that lens will not open after all (its start bailed out
    // before open()), so the camera is not held with nobody using it. No-op when none is kept.
    void closeKeptDevice(const Diagnostic&, const std::string& reason);
    bool deviceKept() const noexcept { return deviceKept_; }
    // True when the last successful open() reused a kept device instead of opening one.
    bool lastOpenReused() const noexcept { return lastOpenReused_; }
    bool hasSession() const noexcept { return session_ != nullptr || closingSession_ != nullptr; }
    CameraRequest* request() const noexcept { return request_.get(); }
    CameraSessionDriver* session() const noexcept { return session_.get(); }
    // The camera API of the open device ("native" or "java").
    const char* backendName() const noexcept { return device_ ? device_->backendName() : "none"; }
    CameraSessionCallbackContext* callbackContext() const noexcept { return sessionContext_; }
    uint64_t generation() const noexcept { return generation_; }
    const metadata::CameraContextMetadataPtr& cameraContext() const noexcept { return cameraContext_; }
    // Static black/white levels for the running session (from the lens
    // profile); nullopt means dynamic levels.
    const std::optional<LevelOverride>& captureStaticLevels() const noexcept { return captureStaticLevels_; }
    const std::optional<LevelOverride>& staticLevels() const noexcept { return staticLevels_; }
    // True when profile session keys changed the sensor readout, so reported
    // sensitivity no longer maps 1:1 onto requested sensitivity.
    bool sensorModeOverridden() const noexcept { return sessionKeysApplied_; }
    // Removes the companion target from the repeating request; the stream stays
    // configured. True when a target was removed (resubmit to apply).
    bool detachCompanionTarget(const Diagnostic&);
    // Rawr 17U fork (Dec 23), RAW-less parking: a parked lens's repeating request targets only the companion (the
    // small YUV stream, configured already), so the lens keeps its session, its 3A and its frame-rate range while no
    // full RAW frame is written. The same request object is sent again with the targets changed and nothing else
    // (no control, no range): setRawTargeted(true) puts RAW back (and takes off a companion it added).
    bool canParkRawless() const noexcept {
        return session_ && request_ && rawWindow_ && companionWindow_ && !monitorConfigured_ && !loficVideoWindow_ &&
               !captureConfigured_;
    }
    bool rawTargeted() const noexcept { return !rawUntargeted_; }
    bool setRawTargeted(bool targeted, const Diagnostic&);
    // Integer value of a vendor result tag, looked up by name once per open
    // camera; nullopt when the camera or this result lacks it.
    std::optional<int64_t> vendorResultValue(const ACameraMetadata* result, const std::string& name);
    // Rawr 17U fork: the same for a float / double vendor result tag.
    std::optional<double> vendorResultReal(const ACameraMetadata* result, const std::string& name);
    const std::string& stillGate() const noexcept { return stillGate_; }
    // Logs, once per session, what the first capture result returned for each
    // profile key (CAMERA_KEY_RESULT).
    void logKeyResultsOnce(const ACameraMetadata* result, const Diagnostic& diag);
    // Rawr 17U fork: the tele's optical zoom position (xiaomi.zoomRatio.debug.setZoomRatioCode, 3.2 = 75 mm to
    // 4.3 = 100 mm) in place of the lens profile's value, on lenses that carry that key. nullopt gives the profile's
    // value back. Kept across sessions (a photo session, a restart) until changed; applyOpticalZoomCode puts it on
    // the running repeating request (resubmit to send it). False when the lens has no such key.
    void setOpticalZoomCode(std::optional<double> code) { opticalZoomCode_ = code; }
    bool applyOpticalZoomCode(const Diagnostic& diag);
    // Rawr 17U fork: RAW video's monitor - a display surface (the app's SurfaceView) the camera's ISP fills while a RAW
    // recording runs, so the viewfinder needs no RAW development then. Configured with the next session (not owned);
    // targeted only while recording (setMonitorTargeted, then resubmit). Not with LOFIC.
    void setMonitorWindow(ANativeWindow* window) noexcept { monitorWindow_ = window; }
    [[nodiscard]] ANativeWindow* monitorWindow() const noexcept { return monitorWindow_; }
    [[nodiscard]] bool monitorConfigured() const noexcept { return monitorConfigured_; }
    bool setMonitorTargeted(bool targeted, const Diagnostic& diag);

   private:
    // The lens's profile keys with the optical zoom position above applied.
    std::vector<CameraKeySetting> keysForLens(const LensRoute& route) const;
    std::optional<double> opticalZoomCode_;
    std::vector<GroupLens> groupLenses_;
    std::optional<CameraControlState> activeLensControl_;  // the lens in use's initial controls, after a switch
    uint64_t sessionGeneration_ = 0;
    void releaseRequestOutputs(bool orphan) noexcept;
    // After the viewfinder session has closed for a photo session: its requests and the outputs only it uses
    // (companion, aux JPEG). The RAW and photo windows stay.
    void releaseViewfinderOutputs() noexcept;
    bool openPhotoSession(std::unique_lock<std::mutex>&, const Diagnostic&);
    void releaseCharacteristics() noexcept;
    // Adds the companion YUV output and request target; false leaves the session RAW-only.
    // size: the lens profile's companion size; nullopt uses the RAW-aspect companion choice.
    bool addCompanionStream(const std::string& physicalCameraId, uint32_t rawWidth, uint32_t rawHeight,
                            const CompanionRecipe& companion, int64_t streamUseCase, std::vector<SessionOutput>& outputs,
                            const Diagnostic&);
    // Adds an output no request targets (LensRoute::auxJpegSize).
    bool addAuxJpegStream(const std::pair<uint32_t, uint32_t>& size, std::optional<uint64_t> usage,
                          int64_t streamUseCase, std::vector<SessionOutput>& outputs, const Diagnostic&);
    // A reader whose frames are dropped on arrival (LOFIC dummy RAW, video and Short outputs).
    ANativeWindow* addDrainedReader(uint32_t width, uint32_t height, int32_t format, uint64_t usage,
                                    AImageReader*& reader, const char* label, const Diagnostic&);
    void releaseLoficReaders(bool orphan) noexcept;
    // The configured session as facts for the CAMERA_SESSION_RECIPE line.
    SessionRecipeFacts recipeFacts(const std::optional<LensRoute>& selected, const SessionRecipe& recipe,
                                   RequestTemplate repeatingTemplate) const;
    void closeDeviceDetached(std::function<void()> afterClose);

   public:
    // Waits, bounded, for every detached device close; true when none is left. Call without the controller lock:
    // a close drains callbacks that take it.
    static bool waitForDetachedCloses(std::chrono::milliseconds timeout);

   private:
    // Releases a vendor gate taken for a device that never opened or is already gone.
    void releaseHeldGate() noexcept;
    ACameraManager* manager_ = nullptr;
    std::unique_ptr<CameraDeviceDriver> device_;
    std::unique_ptr<CameraSessionDriver> session_;
    // A session that has reported closed (or was retired), kept until teardown frees its outputs.
    std::unique_ptr<CameraSessionDriver> closedSession_;
    // A session retire() is closing with the lock released (closeUnlocked).
    std::unique_ptr<CameraSessionDriver> closingSession_;
    std::unique_ptr<CameraRequest> request_;
    std::unique_ptr<CameraRequest> sessionParameters_;
    ANativeWindow* captureWindow_ = nullptr;
    bool captureConfigured_ = false;
    std::vector<CameraKeySetting> stillKeys_;
    // Rawr 17U fork: the still asks for its own sensor mode and hands over a quad (2x2) frame that Rawr remosaics
    // (1x 50MP Q, Tele 50MP Q). The camera's AWB measures that frame as if it were Bayer and lands yellow, so in Auto
    // WB the still takes the viewfinder's AWB gains and transform (the viewfinder streams plain Bayer).
    bool stillHoldsViewfinderWb_ = false;
    std::string stillKeysCameraId_;
    std::string stillGate_;  // the recipe's vendor gate: its preset adds per-still keys and result probes
    ANativeWindow* monitorWindow_ = nullptr;  // Rawr 17U fork: RAW video monitor (see setMonitorWindow)
    bool monitorConfigured_ = false, monitorTargeted_ = false;
    AImageReader* companionReader_ = nullptr;
    ANativeWindow* companionWindow_ = nullptr;  // set once the companion is part of the session
    bool companionTargeted_ = false;
    // RAW-less parking (setRawTargeted): RAW taken off the repeating request; the companion added for it.
    bool rawUntargeted_ = false;
    bool parkCompanionAdded_ = false;
    // What addCompanionStream configured, for the session recipe log line.
    std::optional<SessionRecipeFacts::Companion> companionFacts_;
    // The lens profile's companion: also targeted by full-size stills.
    bool companionFromProfile_ = false;
    bool companionDetachable_ = false;
    bool profileCompanionTargeted_ = true;
    bool captureStillTemplate_ = true;
    bool photoIncludePreview_ = true;
    bool stopViewfinderForPhotos_ = false;
    bool separatePhotoSession_ = false;
    bool viewfinderDown_ = false;
    bool photoSessionOpen_ = false;
    // How the viewfinder session was created, to configure it again after a photo session.
    std::optional<LensRoute> viewfinderRoute_;
    SessionRecipe viewfinderRecipe_;
    CameraCallbacks* viewfinderCallbacks_ = nullptr;
    CameraRequestPipeline* viewfinderPipeline_ = nullptr;
    AImageReader* auxJpegReader_ = nullptr;
    // LensRoute::lofic outputs. The Long arrives in rawWindow_, the last output; the Short is requested on every
    // frame but not read yet.
    AImageReader* loficDummyReader_ = nullptr;
    AImageReader* loficVideoReader_ = nullptr;
    AImageReader* loficShortReader_ = nullptr;
    ANativeWindow* loficVideoWindow_ = nullptr;
    ANativeWindow* loficShortWindow_ = nullptr;
    bool auxJpegConfigured_ = false;
    ACameraMetadata* characteristics_ = nullptr;
    ANativeWindow* rawWindow_ = nullptr;
    CameraSessionCallbackContext* sessionContext_ = nullptr;
    CameraDeviceCallbackContext* deviceContext_ = nullptr;
    metadata::CameraContextMetadataPtr cameraContext_;
    std::optional<LevelOverride> staticLevels_, captureStaticLevels_;
    bool sessionKeysApplied_ = false;
    uint64_t generation_ = 0, readerGeneration_ = 0, closeGeneration_ = 0;
    bool closePending_ = false, forcedRetire_ = false;
    std::string heldGate_;  // LensRoute::vendorGate held for the open device.
    std::string keepForCameraId_;  // set by keepDeviceForNextOpen, consumed by release()
    bool deviceKept_ = false;      // device_ stays open between release() and the next open()
    bool lastOpenReused_ = false;
    bool selectRejectedTransient_ = false;
    std::set<std::string> seenCameraIds_;  // camera ids whose characteristics were read in this process
    std::string keptCameraId_;
    std::string keptOrOpenCameraId_;  // cameraId of device_ (open or kept)
    std::map<std::string, std::optional<uint32_t>> vendorTags_;  // name -> tag of the open camera
    // Profile keys of the running session, read back from its first capture result.
    std::vector<CameraKeySetting> resultKeys_;
    std::string resultKeysLensId_;
    std::string resultKeysCameraId_;
    bool resultKeysPending_ = false;
    std::condition_variable closed_;
};
}  // namespace rawrcam::camera
