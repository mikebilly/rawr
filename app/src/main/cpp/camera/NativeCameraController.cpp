#include "geometry/StabilizerTuning.h"
#include "camera/CameraRequestCadence.h"
#include "camera/NativeCameraController.h"
#include "camera/SessionIdle.h"
#include "camera/StillLeases.h"
#include "camera/JavaCameraDriver.h"
#include "capture/BurstLimits.h"
#include "capture/multiframe/MergeExposure.h"

#include <android/log.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadataTags.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <optional>
#include <limits>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

#include "camera/CameraCallbacks.h"
#include "camera/CameraControlCapabilities.h"
#include "camera/CameraDeviceSession.h"
#include "camera/DigitalZoom.h"
#include "camera/CameraFocusControls.h"
#include "camera/FlickerPeriod.h"
#include "camera/CameraProfileJson.h"
#include "camera/CameraRequestPipeline.h"
#include "camera/CameraResultProcessor.h"
#include "imaging/LoficGrab.h"
#include "camera/CameraStartLadder.h"
#include "camera/CameraWhiteBalanceControls.h"
#include "camera/LensOpticalGroup.h"
#include "camera/FullSizeSequence.h"
#include "camera/SessionRecipe.h"
#include "camera/VendorGatePreset.h"
#include "camera/SensitivityProbeStartup.h"
#include "camera/StillFocus.h"
#include "camera/StillExposureGuard.h"
#include "camera/ViewfinderExposure.h"
#include "color/RawrAutoExposure.h"
#include "geometry/OrientationTransform.h"
#include "metadata/MetadataDiagnostics.h"
#include "encoding/LensMetadata.h"
#include "video/VideoPip.h"

namespace rawrcam::camera {
namespace {
constexpr const char* kTag = "RawrCamCameraNDK";
#define CAMI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define CAME(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)

std::string systemProperty(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get(name, value);
    return value;
}

// `adb shell setprop debug.rawr.camera_profile generic|<built-in id>|file:<absolute path>`
// overrides the device's matched built-in profile (and any user lens profile)
// for bring-up on new devices. A file is a profile JSON the app can read (its own
// files directory), for running an exact recipe without going through the lens editor.
const std::string& profileIdFromSetprop() {
    static const std::string overridden = [] {
        const std::string value = systemProperty("debug.rawr.camera_profile");
        return isBuiltInProfileId(value) || value.rfind("file:", 0) == 0 ? value : std::string();
    }();
    return overridden;
}

// The profile named by a file: override; nullopt (with the reason) when it can't be read or parsed.
std::optional<CameraProfile> profileFromSetpropFile(std::string* error) {
    const auto& value = profileIdFromSetprop();
    if (value.rfind("file:", 0) != 0) return std::nullopt;
    std::ifstream in(value.substr(5));
    if (!in) {
        *error = "unreadable " + value.substr(5);
        return std::nullopt;
    }
    std::stringstream text;
    text << in.rdbuf();
    return parseCameraProfile(text.str(), error);
}

ProfileMatch deviceProfileMatch() {
    return matchBuiltInProfile([](const std::string& name) { return systemProperty(name.c_str()); });
}

const std::string& activeProfileId(const ProfileMatch& match) {
    const auto& overridden = profileIdFromSetprop();
    return isBuiltInProfileId(overridden) ? overridden : match.profileId;
}

CameraProfile initialProfile(const ProfileMatch& match) {
    std::string error;
    if (auto file = profileFromSetpropFile(&error)) return std::move(*file);
    if (!error.empty()) CAME("CAMERA_PROFILE_FILE_REJECTED %s", error.c_str());
    return builtInCameraProfile(activeProfileId(match));
}

std::string describeRoute(const LensRoute& route) { return serializeCameraProfile({"", {route}}); }

}  // namespace

// Settings > Capture > Lens switch: 0 classic, 1 seamless, 2 seamless keeping the last lens, 3 keeping every lens
// (setLensSwitchMode).
std::atomic<int> gLensSwitchMode{3};

struct NativeCameraController::Impl final : CameraEventSink {
    explicit Impl(PreviewCallbacks cb)
        : callbacks(std::move(cb)),
          ndkCallbacks(*this),
          requests(std::make_unique<CameraRequestPipeline>([this](const std::string& line) { diag(line); })),
          results([this](const std::string& line) { diag(line); }) {
        // Unverified: matched a model nobody has tested these lenses on yet.
        diag("CAMERA_PROFILE_BUILTIN profile=" + builtInMatch.profileId + " model=" + deviceModel +
             " rule=" + builtInMatch.rule + " verified=" + (builtInMatch.verified ? "true" : "false") +
             " override=" + (profileIdFromSetprop().empty() ? "none" : profileIdFromSetprop()));
        publishProfileLocked();
    }
    ~Impl() {
        shutdown();
        ndkCallbacks.revoke();
    }
    // Rawr 17U fork, mikebilly (Dec 15): pointers, so a lens switch can bring the next lens up beside this one
    // and swap (overlapLensSwitchLocked).
    std::unique_ptr<CameraDeviceSession> deviceSession = std::make_unique<CameraDeviceSession>();
    PreviewCallbacks callbacks;
    CameraCallbacks ndkCallbacks;
    std::unique_ptr<CameraRequestPipeline> requests;
    // Seamless lens switch (overlapLensSwitchLocked): the next lens while it warms up, the old one while it closes.
    // Callbacks of their generations reach them (cameraSessionClosed) or count (cameraCaptureCompleted).
    CameraDeviceSession* standbySession = nullptr;
    bool standbyFailed = false;  // its device failed (cameraDeviceFailed) while it warmed up
    CameraDeviceSession* retiringSession = nullptr;
    int standbyResults = 0;
    bool standbyAeSettled = false;
    // Parked: the lens a seamless switch left keeps streaming beside the one in use (its reader's frames dropped), so
    // switching back to it is only the swap (unparkSwitchLocked). Closing one camera while another streamed crashed the
    // 17U's camera provider (its scene segmentation, Dec 15), so a parked lens closes only after the one in use has
    // stopped streaming too (dropParkedLocked, from every retire). One at most ("keep last lens"), or every other lens
    // ("keep all lenses", Dec 15: the 17U runs its three rear lenses at once at 60 fps; opening and closing them was
    // what clicked and froze). `adb shell setprop debug.rawr.park_lens 0` closes the old lens at once instead.
    struct ParkedLens {
        std::unique_ptr<CameraDeviceSession> session;
        std::unique_ptr<CameraRequestPipeline> requests;
        std::string lens;
        LensRoute route;
        bool companionDetach = false;
        bool failed = false;
        bool deviceFailed = false;  // its device failed (cameraDeviceFailed), not only set aside
        // The exposure Rawr AE gave it when it was the lens in use (its request still carries it): back in use it
        // starts from that. Handing it back to the HAL's AE restarted that AE from dark (~7 black frames, Dec 15).
        bool rawrAeActive = false;
        int64_t rawrAeExposureTimeNs = 0;
        int32_t rawrAeSensitivity = 0;
        // The frame-rate range its request carries: back in use with another one, it is not resent beside a streaming
        // lens (the usual switch instead).
        std::optional<std::array<int32_t, 2>> fpsRange;
        // RAW-less parking: its request targets only the companion (CameraDeviceSession::setRawTargeted).
        bool rawless = false;
        // When it went RAW-less, and its held RAW count then: RAW requests already in the camera keep landing for up to
        // a pipeline's depth after (review 3: a swap right behind the prewarm that parked it took them for RAW back).
        int64_t rawlessAtMs = 0;
        uint64_t rawlessHeld = 0;
        // Audit 9: its viewfinder frame time when it parked in M/S/I (its exposure, capped at 1/5 s): the frame-rate
        // range is empty there, and a 33 ms guess made the RAW-back wait give up on a 1/5 s lens.
        int64_t manualFrameMs = 0;
    };
    std::vector<std::unique_ptr<ParkedLens>> parked;
    std::optional<double> opticalZoomCode;  // the tele's optics position, for every session of it
    // Rawr 17U fork (Dec 22): in Video every parked lens streams full RAW at the video's rate too; three at once at
    // 60 fps heated the 17U (CPU 77-90 C) and each reader missed 18-39 sensor frames in 2 s while recording 4K60. One
    // lens parks in Video (at 30 fps too: ~0.75 GB/s of RAW each), the neighbour the zoom moves toward (MainActivity).
    // Not tied to recording itself: the limit changing at REC would trim, and a trim restarts the lens in use.
    // Dec 23 audit: none while the front camera runs as PIP / DUAL (opened from Java, invisible to the close rules).
    // Rawr 17U fork (Dec 23): RAW-less parking (on by default since lens8; `adb shell setprop debug.rawr.rawless_park 0` turns it off; see
    // tmp/audit7/rawless-park.md). A parked lens keeps its session, its 3A and its frame-rate range, but its repeating
    // request targets only the companion (a ~320x240 YUV stream every plain lens's session then carries), so no full
    // RAW frame is written while it waits (~1.5 GB/s each at 4K60). The swap puts RAW back first and waits for its
    // first frame (unparkSwitchLocked). With it, Video keeps two lenses parked: 0.6x, 1x and Tele all switch by swap.
    // candidateRawless: whether the lens about to park can go RAW-less (default: the limit as it stands).
    // Dec 23 lens8 test: on by default (44 seamless switches in 4K60, no 1 s freezes); `setprop debug.rawr.rawless_park 0` turns it off.
    static bool rawlessParkEnabled() { return systemProperty("debug.rawr.rawless_park") != "0"; }
    bool allParkedRawless() const {
        for (const auto& p : parked)
            if (!p->rawless && !p->failed) return false;  // a failed one is paused, closed at the next restart
        return true;
    }
    size_t maxParked(bool candidateRawless = true) const {
        if (rawrcam::video::pip::enabled() || grouped()) return 0;  // camera 0 has the other lenses in its session
        if (!cadencePolicy.videoMode()) return lensSwitchMode() >= 3 ? 2 : 1;
        return lensSwitchMode() >= 3 && rawlessParkEnabled() && candidateRawless && allParkedRawless() ? 2 : 1;
    }
    // A lens that has just parked: RAW off its request (RAW-less parking), or paused and set aside if that fails
    // while the limit counted on it (two RAW lenses parked in Video are what overheated the 17U).
    void parkRawlessLocked(ParkedLens& p) {
        if (!p.session) return;
        const auto diagFn = [this](const std::string& line) { diag(line); };
        // The limit holds whatever the property says now (it may flip between admission and here: review 2).
        // Audit 9: Video only. In Photo the swap then waited for RAW to come back, and a shutter press in that wait was
        // refused (flash, long exposure, night and AEB fell back silently); Photo parks two lenses with RAW anyway.
        p.rawless = cadencePolicy.videoMode() && rawlessParkEnabled() && p.session->canParkRawless() &&
                    p.session->setRawTargeted(false, diagFn);
        if (p.rawless) {
            p.rawlessAtMs = monotonicMs();
            p.rawlessHeld = callbacks.heldRawFrames ? callbacks.heldRawFrames(p.session->generation()) : 0;
        }
        if (p.rawless || parked.size() <= maxParked(false)) return;
        diag("CAMERA_PARKED_RAWLESS_FAILED lens=" + p.lens + " action=pause");
        (void)p.session->stopRepeating(diagFn);
        p.failed = true;  // the next switch or restart closes it
    }
    // Rawr 17U fork (Dec 23): the camera 0 route (`debug.rawr.logical_route 1`). The plain rear lenses stream through
    // the logical camera 0, one session with each lens's RAW as a physical output; a switch moves the request's RAW
    // target (logicalSwitchLocked). No camera ever closes beside another, and lenses not targeted stop their sensors:
    // the probe measured all three ready at 2.8 W against 6.7 W for three devices (dual_probe_20261223_210342).
    bool logicalRouteFailed = false;  // camera 0 refused the layout once: direct routes for the rest of the run
    // Audit 11: a camera 0 start that configures but never delivers a frame (no start ladder on this route) falls back
    // to the direct routes, instead of a black viewfinder until the 8 s stall watchdog reopens camera 0 again.
    std::atomic<uint64_t> logicalWatchGeneration{0};
    int64_t logicalWatchUntilMs = 0;
    bool logicalSwitching = false;    // a camera 0 switch waits for the new lens's first frame (lock let go)
    std::map<std::string, int64_t> logicalLeftAtMs;  // when each camera 0 lens last stopped being the lens in use
    int64_t cameraZeroIdsRetryMs = 0;
    std::optional<std::vector<std::string>> cameraZeroIds;
    int logicalNoFrames = 0;  // audit 12: switches whose new lens never delivered (3 turn camera 0 off for the run)
    void noteLogicalNoFrameLocked() {
        if (++logicalNoFrames < 3 || logicalRouteFailed) return;
        logicalRouteFailed = true;
        diag("CAMERA_LOGICAL_FALLBACK lens=" + lensId + " reason=switch_no_frame count=" + std::to_string(logicalNoFrames));
    }
    uint64_t routeSeed = 0;     // audit 12: prepareControlForRouteLocked's last CAMERA_RAWR_AE_SEED (lock held)
    bool cutRequestLocked = false;  // audit 12: submitCutLocked's request: no AF/AE regions, no AF trigger
    bool grouped() const { return deviceSession && deviceSession->grouped(); }
    // Rawr 17U fork (Dec 23, lens11 phone test): on by default (16 photo and 40+ video switches, no crash, no fallback),
    // but only where it was tested: the 17U's built-in profile matched by its model number (audit 12: three vivo profiles passed
    // every other check). Not `verified`: the 2512BPNDAG under test is not on that list. `adb shell setprop debug.rawr.logical_route 1` forces it on anywhere, `0` off; the Lens
    // switch setting at Classic turns it off too (each switch there closed and reopened camera 0).
    bool logicalRouteWanted() const {
        const std::string v = systemProperty("debug.rawr.logical_route");
        if (v == "0") return false;
        if (v == "1") return true;
        return builtInMatch.rule == "model" && builtInMatch.profileId == "xiaomi_17_ultra" && profile.id == "xiaomi_17_ultra" &&
               lensSwitchMode() != 0;
    }
    // Rawr 17U fork (Dec 23, audit 10): the camera 0 cut (`adb shell setprop debug.rawr.cut_gate`, read per switch).
    // 0: the swap as before (the new lens's first frames shot with the lens in use's exposure). 1: after the new lens's
    // first frame, one request with its controls (and its seeded Rawr AE) goes out beside the lens in use, and the swap
    // waits for the new lens's first result from it. 2, the default: that request moves the RAW target at once, no
    // pre-roll. Either way the lens in use stays on screen until then.
    // Lens11 phone test (4K60, 16 switches a mode): 0 and 1 lost 8-12 frames at every switch (holes of 117-200 ms,
    // 9% of the take); 2 lost at most one (1.4-2.5%), brightness settling within 1-6 frames.
    static int logicalCutMode() {
        const std::string v = systemProperty("debug.rawr.cut_gate");
        return v == "0" ? 0 : v == "1" ? 1 : 2;
    }
    struct LogicalCut {
        bool pending = false;
        const CameraDeviceSession* session = nullptr;
        uint64_t sessionGeneration = 0;
        uint64_t serial = 0;      // the first request carrying the incoming lens's controls
        uint64_t generation = 0;  // the incoming lens's
        bool seen = false;        // its first result from that request
        int64_t seenTimestampNs = 0;
        uint32_t hiddenOld = 0, earlyNew = 0;
        bool deferredSubmit = false;
    } logicalCut;
    // Only while the session that sent the cut is the one streaming (a restart beside the wait starts clean).
    bool logicalCutActiveLocked() const {
        return logicalCut.pending && active && deviceSession && deviceSession.get() == logicalCut.session &&
               deviceSession->sessionGeneration() == logicalCut.sessionGeneration;
    }
    // The incoming lens's controls worked out on the live state and put back (as unparkSwitchLocked does).
    struct IncomingControls {
        CameraControlState control;
        bool halShutter = false, halIso = false;
        uint64_t seed = 0;  // rawrAePending's packing; 0 = none
    };
    // CAMERA_LOGICAL_SEED_RESIDUAL: how far Rawr AE moved from the cut's seed 0.5 s on (a per-lens bias to learn).
    int64_t cutSeedAtMs = -1;
    uint64_t cutSeed = 0;
    std::string cutSeedFrom, cutSeedTo;
    const std::vector<std::string>& cameraZeroPhysicalIds() {
        if (cameraZeroIds && (!cameraZeroIds->empty() || monotonicMs() < cameraZeroIdsRetryMs)) return *cameraZeroIds;
        cameraZeroIds.emplace();
        cameraZeroIdsRetryMs = monotonicMs() + 5000;  // a failed query (provider restarting) is tried again later
        ACameraManager* manager = ACameraManager_create();
        ACameraMetadata* chars = nullptr;
        if (manager && ACameraManager_getCameraCharacteristics(manager, "0", &chars) == ACAMERA_OK && chars) {
            // Audit 12: answered: no physical ids means camera 0 is one sensor, not "ask again in 5 s".
            cameraZeroIdsRetryMs = std::numeric_limits<int64_t>::max();
            ACameraMetadata_const_entry e{};
            if (ACameraMetadata_getConstEntry(chars, ACAMERA_LOGICAL_MULTI_CAMERA_PHYSICAL_IDS, &e) == ACAMERA_OK &&
                e.data.u8) {
                std::string id;
                for (uint32_t i = 0; i < e.count; ++i) {
                    if (e.data.u8[i] == 0) {
                        if (!id.empty()) cameraZeroIds->push_back(id);
                        id.clear();
                    } else {
                        id += char(e.data.u8[i]);
                    }
                }
                if (!id.empty()) cameraZeroIds->push_back(id);
            }
            ACameraMetadata_free(chars);
        }
        if (manager) ACameraManager_delete(manager);
        std::string ids;
        for (const auto& id : *cameraZeroIds) ids += (ids.empty() ? "" : ",") + id;
        diag("CAMERA_LOGICAL_GROUP physicalIds=" + (ids.empty() ? std::string("none") : ids));
        return *cameraZeroIds;
    }
    // A lens camera 0 can carry: a plain route on one of its physical cameras, RAW16, request-scope keys only (the
    // session is shared, so a lens's session keys would hold for every lens).
    bool logicalLensEligible(const LensRoute& r) {
        if (!overlapPlainRoute(r) || r.lensId.rfind("Front", 0) == 0 || r.companionSize ||
            r.preferredStream.format != geometry::RawPixelFormat::Raw16 || r.cameraId.empty() || r.cameraId == "0")
            return false;
        // Review 10: only keys proven on camera 0 (the tele's optics position). Sensor-mode keys (DCG, DSG, ISZ
        // current_mode) fail every capture there (5285b441): those lenses open their own camera.
        for (const auto& k : r.vendorKeys)
            if (k.enabled && (k.scope != CameraKeySetting::Scope::Request || k.tag.rfind("xiaomi.zoomRatio.debug.", 0) != 0))
                return false;
        const auto& ids = cameraZeroPhysicalIds();
        return std::find(ids.begin(), ids.end(), r.cameraId) != ids.end();
    }
    // The route as camera 0 streams it: the logical camera, the lens's own camera as the physical output.
    static LensRoute logicalRouteFor(LensRoute r) {
        r.physicalCameraId = r.cameraId;
        r.cameraId = "0";
        r.disableCompanion = true;
        r.logicalGroup = true;
        return r;
    }
    // Every other lens camera 0 can carry beside `main`: one per physical camera, the profile's first eligible lens.
    std::vector<LensRoute> logicalGroupFor(const LensRoute& main) {
        std::vector<LensRoute> group;
        // Layouts camera 0 isn't given: RAW video's monitor surface, a forced companion (review 10: they latched the
        // fallback for the whole run).
        if (!logicalRouteWanted() || logicalRouteFailed || rawrcam::video::pip::enabled() || !preferredCameraId.empty() ||
            deviceSession->monitorWindow() || systemProperty("debug.rawr.companion_stream") == "1" ||
            !logicalLensEligible(main))
            return group;
        std::set<std::string> cameras{main.cameraId};
        for (const auto& lens : profile.lenses) {
            if (cameras.count(lens.cameraId) || !logicalLensEligible(lens)) continue;
            cameras.insert(lens.cameraId);
            group.push_back(logicalRouteFor(lens));
            if (group.size() >= 2) break;  // SessionEngine's three reader slots: the lens in use and two more
        }
        return group;
    }

    // The routes a seamless switch takes (overlapLensSwitchLocked).
    static bool overlapPlainRoute(const LensRoute& r) {
        return r.physicalCameraId.empty() && !r.photoStream && !r.separatePhotoSession && r.vendorGate.empty() &&
               !r.lofic && !r.auxJpegSize && !r.rawBufferUsage && r.rawBufferCount == 0 && !r.highResLive &&
               effectiveCameraApi(r) != CameraApi::Java;
    }
    // RAW-less parking needs the companion in every plain lens's session (the 17U, a verified model, streams RAW alone):
    // the lens in use only targets it on its first frame (detached after, CAMERA_COMPANION_TARGET_DETACHED).
    bool parkCompanionWanted(const LensRoute& route) const {
        // Rear lenses only: the front never parks (review 2).
        return rawlessParkEnabled() && lensSwitchMode() >= 2 && overlapPlainRoute(route) &&
               route.lensId.rfind("Front", 0) != 0;
    }
    // Rawr 17U fork (Dec 22): on the 17U the tele's pipeline runs Xiaomi's scene segmentation (CamX TrackerNode,
    // libLMSceneSeg_SOT), and another camera closing while the tele was open crashed the provider there (SIGSEGV, 4 of
    // ~12 closes; the tele's own close beside the others never did, 0 of 5). Whenever lenses close together, the tele
    // closes first: parked, it is dropped first; in use, it retires before the parked lenses close.
    static bool closesFirst(const std::string& lens) { return lens.rfind("Tele", 0) == 0; }
    // A capture or its preparation under way: no lens restarts for power (CAMERA_PARKED_IDLE / _SWAP).
    // stillLeases: the still leases too (ZSL / merge bursts collecting off the repeating stream). A switch the user
    // asked for ignores them (it would fall to the classic switch, which closes everything: review 2).
    bool captureBusyLocked(bool stillLeases = true) {
        return (stillLeases && stillCapturesInFlight().load(std::memory_order_relaxed) != 0) ||
               fullSizeSequence.busy() || control.flashSequence || flashFrameTag.load(std::memory_order_relaxed) != 0 ||
               longExposureTag.load(std::memory_order_relaxed) != 0 || photoSessionBusyLocked() || deviceSession->photoSessionOpen() ||
               deviceSession->viewfinderSessionDown() || deviceSession->monitorConfigured() || fullSizeRestorePending ||
               fullSizeRestoreInProgress || retainFullSizeFocus || preparingFocus;
    }
    uint32_t zoomHoldTap = 0;  // setLens's tap, for the swap's release (DigitalZoom.h)
    std::string parkedDropAfterTeardown;  // the retire's prefix, while the lens in use closes before the parked ones
    // An open tele beside a camera that would close alone (closeBesideLocked): the lens in use or a parked one.
    bool teleOpenBesideLocked() {
        if (closesFirst(lensId) && (deviceSession->hasSession() || deviceSession->hasDevice())) return true;
        for (const auto& p : parked)
            if (closesFirst(p->lens) && p->session && (p->session->hasSession() || p->session->hasDevice())) return true;
        return false;
    }
    // Instead of closing beside an open tele: paused and kept as a failed parked lens, so the restart that follows
    // (restartPending) closes it after the tele (dropParkedLocked, finishDeferredParkedDropLocked).
    void setAsideForRestartLocked(std::unique_ptr<CameraDeviceSession> session,
                                  std::unique_ptr<CameraRequestPipeline> sessionRequests, const std::string& lens,
                                  const std::optional<LensRoute>& route) {
        if (session->hasSession()) (void)session->stopRepeating([this](const std::string& l) { diag(l); });
        diag("CAMERA_TELE_OPEN_CLOSE_DEFERRED lens=" + lens + " generation=" + std::to_string(session->generation()));
        auto p = std::make_unique<ParkedLens>();
        p->session = std::move(session);
        p->requests = std::move(sessionRequests);
        p->lens = lens;
        if (route) p->route = *route;
        p->failed = true;
        parked.push_back(std::move(p));
        restartPending = true;
    }
    void finishDeferredParkedDropLocked(std::unique_lock<std::mutex>& lock) {
        if (parkedDropAfterTeardown.empty()) return;
        const std::string reason = std::move(parkedDropAfterTeardown);
        parkedDropAfterTeardown.clear();
        lock.unlock();
        const bool closed = CameraDeviceSession::waitForDetachedCloses(std::chrono::seconds(3));
        lock.lock();
        diag("CAMERA_PARKED_DROP_AFTER_IN_USE reason=" + reason + " inUseClosed=" + (closed ? "1" : "timeout"));
        dropParkedLocked(lock, reason.c_str());
    }
    // The range the request carries: the same rule as applyCameraControlState (CameraRequestControls.cpp): HAL
    // priority AE only for S / I that rawr AE does not own (and with the flash's AE, never).
    static std::optional<std::array<int32_t, 2>> fpsRangeFor(const CameraControlState& state) {
        return cameraTargetFpsRange(state, cameraPriorityFpsRange(state));
    }
    // Rawr 17U fork (Dec 23): the last range sent to the lens in use, per session generation. Any setter that moves
    // it while lenses are parked (Reset controls from M/S/I, UNDO, the flash or rawr AE flipping S/I's priority AE)
    // would crash the 17U's provider: submitRepeatingLocked holds it back and the tick restarts the lens alone.
    uint64_t sentFpsGeneration = 0;
    std::optional<std::array<int32_t, 2>> sentFpsRange;
    bool fpsRestartPending = false;
    std::optional<std::array<int32_t, 2>> currentFpsRangeLocked() const { return fpsRangeFor(control); }
    // Rawr 17U fork (Dec 23, lens6 log): dialing the exposure in S/I flips the priority AE (the camera's or rawr AE's,
    // which engages only once it has a pair), and each flip moves the range: with lenses parked, a restart. The
    // restart reset rawr AE, the lenses parked again, rawr AE engaged, another restart: a loop every ~2 s, each one
    // closing a tele parked ~0.1 s before, and the provider crashed (scene segmentation) 3 times in a minute.
    // No prewarm while the range is about to move (rawr AE about to engage or leave), none for a while after a
    // restart that dropped parked lenses, and the tick's restart waits for a lens just parked to have run a moment.
    static constexpr int64_t kParkedRestartCooldownMs = 4000;
    static constexpr int64_t kParkedMinAgeMs = 1000;
    int64_t lastParkedRestartMs = 0;
    int64_t lastParkedReadyMs = 0;
    ParkedLens* parkedLens(const std::string& lens) {
        for (auto& p : parked)
            if (p->lens == lens) return p.get();
        return nullptr;
    }
    std::unique_ptr<ParkedLens> takeParked(const std::string& lens) {
        for (auto it = parked.begin(); it != parked.end(); ++it)
            if ((*it)->lens == lens) {
                auto p = std::move(*it);
                parked.erase(it);
                return p;
            }
        return nullptr;
    }
    std::optional<LensRoute> activeRoute;  // deviceSession's selected route
    CameraResultProcessor results;

    CameraControlState control{};
    CameraFocusControls focusControls;
    CameraSpotMeteringControls spotMetering;
    // From apos-fandango's rawr-xiaomi14u (b40e9105): the video shutter offers 1/50, 1/100... too (50 Hz banding).
    CameraCadencePolicy cadencePolicy = [] {
        CameraCadencePolicy policy;
        policy.setFlickerShutters(true);
        return policy;
    }();
    mutable std::mutex mutex;
    std::condition_variable captureChanged;
    FullSizeSequence fullSizeSequence;
    bool preparingFocus = false;
    std::optional<float> fullSizeFocusDistance;
    bool retainFullSizeFocus = false;
    // Preview frames left with the lens held after a single full-size still.
    int focusHoldFramesLeft = 0;
    static constexpr int kFocusHoldFrames = 20;
    static constexpr int kFocusHoldHiddenFrames = 4;
    // The decision frame submitted before a full-size still, until its result
    // (or failure) arrives.
    enum class FullSizeDecision : uint8_t { None, Waiting, Seen, Failed };
    FullSizeDecision fullSizeDecision = FullSizeDecision::None;
    // The viewfinder request is replaced (decision request, then nothing) while
    // full-size stills are in flight (CameraDeviceSession::repeatFullSizeDecision).
    bool fullSizeDecisionRepeating = false;
    // Separate-photo-session lenses (CameraDeviceSession::captureFullSizeInPhotoSession): the viewfinder session
    // is configured again on the control tick once a shot's stills are in, never inside a camera callback (which
    // keeps the session alive while its close is awaited).
    bool fullSizeRestorePending = false;
    bool fullSizeRestoreInProgress = false;
    int64_t fullSizeLastCompleteMs = 0;
    // The companion is dropped from the repeating request after the first frame (see startLocked), and again
    // after a photo session.
    bool companionDetachAfterStart = false;
    bool photoSessionBusyLocked() const {
        return fullSizeRestorePending || fullSizeRestoreInProgress || deviceSession->viewfinderSessionDown();
    }
    StillExposureGuard stillExposureGuard;
    std::function<void()> pendingFocus;
    std::function<void()> pendingFocusMode;
    // Bounded retire for worker-driven stop/start-failure paths. Healthy
    // retires complete in ~0.4s; beyond this the HAL is wedged (fatal device
    // error with no onClosed) and the caller force-retires instead of
    // blocking cameraWorker forever.
    static constexpr std::chrono::milliseconds kStopRetireTimeout{4000};
    std::chrono::milliseconds stopRetireTimeout() const {
        const std::string prop = systemProperty("debug.rawr.stop_close_ms");
        const int ms = prop.empty() ? 1200 : std::atoi(prop.c_str());
        return std::chrono::milliseconds(std::clamp(ms, 200, 4000));
    }
    static constexpr std::chrono::milliseconds kFailedDeviceCloseWait{100};
    bool active = false;
    bool starting = false;
    bool shutDown = false;
    // A start rejected because the camera service does not list the camera yet (a device still closing after a
    // forced close: vivo X300 FE, 3x) retries from the control tick every kSelectRetryIntervalMs, not by blocking the
    // camera lane, until kSelectRetryBudgetMs. Without it nothing retried until the session policy's 8 s stall
    // watchdog, so the preview stayed dead for 9-17 s. 0 = no retry pending; any stop, lens switch or start ends it.
    static constexpr int64_t kSelectRetryIntervalMs = 250;
    static constexpr int64_t kSelectRetryBudgetMs = 15000;
    int64_t selectRetryNextMs = 0;
    int64_t selectRetryUntilMs = 0;
    void clearSelectRetryLocked() {
        selectRetryNextMs = 0;
        selectRetryUntilMs = 0;
    }
    // Empty or unknown lens ids resolve to the profile's first lens at start.
    std::string lensId;
    // Exposure/WB/focus intent each physical camera had when the user left it,
    // restored on return (1x at ISO 100, tele at ISO 800 stay as they were).
    std::map<std::string, CameraControlState> controlByCamera;
    // Shared exposure memory: one set of exposure/WB/focus intent carried across every camera (one body).
    bool sharedControls = false;
    // Shared intent restored at app start (the "*" line), before any camera is open.
    std::optional<CameraControlState> sharedStartIntent;
    // Built-in profile for this device model until the app supplies the
    // user's lens profile (setProfile).
    const std::string deviceModel = systemProperty("ro.product.model");
    const ProfileMatch builtInMatch = deviceProfileMatch();
    CameraProfile profile = initialProfile(builtInMatch);
    std::string preferredCameraId;
    // cameraId/physicalCameraId routes whose HAL rejected the companion YUV
    // stream; they start RAW-only for the rest of this process.
    // Configure-time RAW-only retry for routes the start ladder doesn't cover
    // (capture-stream routes, whose companion is required).
    std::set<std::string> rawOnlyRoutes;
    CameraStartLadder startLadder;
    // RAW-only lenses kept across launches (CameraStartLadder::rememberedRawOnly).
    std::string ladderStorePath;
    std::vector<std::string> ladderStoreSaved;
    // Generation whose device reported an error (onError): its session's onClosed
    // only arrives once the device is closed, so retiring it doesn't wait.
    uint64_t failedDeviceGeneration = 0;
    // Audit 9: the lens in use's device failed or was disconnected (another app took the camera): it never goes idle,
    // so no drain waits for it (a disconnect cost 2.5 s per parked lens closing).
    uint64_t deadDeviceGeneration = 0;
    // Generation the start ladder watches for its first frame; 0 = none. Lets
    // per-frame and capture-failure callbacks skip the mutex.
    std::atomic<uint64_t> ladderGeneration{0};
    std::string accessRoute = "direct";
    uint32_t fullSizeBurstLimit = 0;
    bool fullSizeBurstSequential = false;
    bool oisEnabledPreference = true;
    bool faceDetectionPreference = true;
    // User preference to bypass Camera2 AE priority; the HAL's advertised
    // support is kept so the preference can be turned back off live.
    bool aePriorityDisabledPreference = false;
    bool halShutterPriority = false;
    bool halIsoPriority = false;
    uint8_t antibandingPreference = ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    NativeCameraController::RawrAeConfig rawrAeConfig;
    // Frame lane -> camera lane: latest solved pair packed as
    // exposureNs << 24 | ISO, so a tick never reads a torn pair (0 = none).
    std::atomic<uint64_t> rawrAePending{0};
    // Last mains flicker Camera2 detected (1 = 50 Hz, 2 = 60 Hz); sticky,
    // AE OFF frames may stop reporting it.
    std::atomic<int32_t> lastSceneFlicker{0};
    // Flicker period the phone's flicker sensor confirmed (FlickerPeriod.h); 0 = none or not allowed here.
    std::atomic<int64_t> sensedFlickerPeriodNs{0};
    mutable std::mutex rawrAeContextMutex;  // never held across camera calls
    NativeCameraController::RawrAeContext rawrAePublished;
    int autoMinFpsPreference = 15;
    int recordingFpsPreference = 0;
    // Ingress toggle, mirrored from SessionEngine for diagnostics. The bridge
    // allocation / AHB reader usage is fixed at session configure time, so the
    // value logged at SELECTION is the one this session configures with —
    // provided the setter ran before start (guaranteed by the Kotlin
    // start-gate for the initial sync).
    bool experimentalZeroCopyEnabled = false;
    std::atomic<uint64_t> companionDetachGeneration{0};
    void diag(const std::string& line) {
        CAMI("%s", line.c_str());
        if (callbacks.diagnostic) callbacks.diagnostic(line);
    }

    void setActive(bool value) {
        std::unique_lock<std::mutex> lock(mutex);
        if (active == value) return;
        active = value;
        if (!active) clearSelectRetryLocked();
        if (active) {
            startLocked(lock);
            return;
        }
        // Bounded wait: after a fatal device error (e.g. ERROR_CAMERA_DEVICE
        // from a stop racing a start) onClosed may never arrive. An
        // indefinite wait wedged cameraWorker forever -> all later starts
        // queued behind it never ran -> black viewfinder with live UI until
        // process restart. Force retirement so the next start recovers.
        // Rawr 17U fork: the 17U often never reports the session closed on stop (leaving the app): every such stop
        // waited the whole 4 s, and coming straight back (gallery, home) showed a black viewfinder until then (Nov 29:
        // CAMERA_STOP_CLOSE_TIMEOUT on most pauses). The device close below ends the session anyway: wait 1.2 s.
        // debug.rawr.stop_close_ms (200-4000) to tune.
        if (!retireSessionLocked(lock, stopRetireTimeout(), "CAMERA_STOP")) {
            forceRetireSessionLocked(lock, "CAMERA_STOP");
        }
        teardownCameraResourcesLocked(lock);
    }

    // A lens switch within one logical camera keeps the device open on the
    // Galaxy S23 Ultra (SM-S918B), whose HAL refuses to reopen a just-closed camera for
    // 1.5-3.5 s (Android 17, diagnostics from two users). Everywhere else the device closes
    // and reopens as before. debug.rawr.keep_device=1 opts another device in, =0 opts out.
    bool keepDeviceAcrossLensSwitch() const {
        const std::string prop = systemProperty("debug.rawr.keep_device");
        if (prop == "0") return false;
        if (prop == "1") return true;
        return deviceModel == "SM-S918B";
    }

    // Rawr 17U fork (Dec 18): how long a lens switch takes and where, logged once the new lens's first frame is in
    // (LENS_SWITCH_TIMING), to decide how to make switching faster, also while recording.
    int64_t lensSwitchStartMs = -1, lensSwitchClosedMs = -1, lensSwitchOpenedMs = -1;
    std::string lensSwitchFrom;
    // Rawr 17U fork, mikebilly (Dec 15): seamless lens switch, make before break. The lens in use keeps the viewfinder
    // while the next one opens beside it on its own camera, streams into a standby reader (frames dropped) and its
    // exposure settles; then the viewfinder is rebuilt for it (~45 ms), its reader takes over and the old lens closes
    // behind it. The usual switch showed a frozen or black viewfinder for ~660 ms on the 17U (close 245 ms, rebuild
    // 45, open and configure 90, first frame 190). Two cameras stream side by side there (Settings > Capture >
    // Dual-lens probe: main and tele at 60 + 60 fps). Only between plain lenses of two cameras (not the 50 MP, LOFIC,
    // Java API or capture-stream lenses), not during a photo or RAW video's monitor (recording: yes); anything else, and any
    // failure before the swap, takes the usual switch. `adb shell setprop debug.rawr.overlap_switch 0` turns it off.
    static constexpr int kOverlapWarmResults = 3;
    static constexpr std::chrono::milliseconds kOverlapSettleWait{350};
    static constexpr std::chrono::milliseconds kOverlapMaxWait{1200};
    // RAW-less parking: the longest a swap waits for a parked lens's RAW to come back (~4-7 frames: 70-120 ms at
    // 60 fps, 130-230 ms at 30); past it the swap goes on (the viewfinder then waits for that lens's first frame).
    static constexpr std::chrono::milliseconds kRearmMaxWait{300};
    // RAW frames that may still land after a lens goes RAW-less (the camera's pipeline depth; 8 is the usual maximum).
    static constexpr uint64_t kTrailingRawFrames = 8;
    // The slowest frame a parked lens may run: its range's floor, or its own rawr AE exposure (AE off: the frame lasts
    // the exposure, up to 1/5 s, whatever the range says).
    static int64_t parkedFrameMs(const ParkedLens& p) {
        int64_t ms = p.fpsRange ? 1000 / std::max<int32_t>((*p.fpsRange)[0], 1) : 33;
        if (p.rawrAeActive) ms = std::max<int64_t>(ms, p.rawrAeExposureTimeNs / 1'000'000);
        ms = std::max<int64_t>(ms, p.manualFrameMs);
        return std::max<int64_t>(ms, 33);
    }
    static int64_t manualFrameMsFor(const CameraControlState& c) {
        // M and S set the shutter; I's stored one is left over from them (the AE picks it there).
        if (c.exposureMode == ExposureControlMode::Auto || c.exposureMode == ExposureControlMode::IsoPriority ||
            c.requestedExposureTimeNs <= 0)
            return 0;
        return std::min(c.requestedExposureTimeNs, kViewfinderShutterMaxNs) / 1'000'000;
    }
    // prewarmOnly: the next lens is brought up and parked, not swapped in (prewarmLens: the zoom nears it).
    // swapParked: a prewarm from the zoom nearing this lens (MainActivity sends it with a '+'): in Video, where one
    // lens parks, it may replace the parked one.
    bool overlapLensSwitchLocked(std::unique_lock<std::mutex>& lock, const std::string& value, bool prewarmOnly = false,
                                 bool swapParked = false) {
        const auto diagFn = [this](const std::string& line) { diag(line); };
        const auto skip = [&](const char* reason) {
            diag(std::string(prewarmOnly ? "CAMERA_PREWARM_SKIP" : "CAMERA_OVERLAP_SWITCH_SKIP") + " from=" + lensId +
                 " to=" + value + " reason=" + reason);
            return false;
        };
        if (lensSwitchMode() == 0) return skip("off");
        if (grouped()) return skip("camera0");  // a lens outside camera 0's session: the usual switch
        // Audit 12: camera 0 left with this lens alone (its group's readers refused) is still camera 0: no device of
        // its own beside it (untested, the provider crash's layout); the usual switch.
        if (activeRoute && activeRoute->logicalGroup) return skip("camera0_alone");
        // A lens camera 0 carries starts there (the usual switch), not as a device of its own beside this one.
        if (logicalRouteWanted() && !logicalRouteFailed) {
            const auto to = routeForLens(profile, value);
            if (to && !logicalGroupFor(*to).empty()) return skip("camera0_start");
        }
        if (!callbacks.createStandbyRawWindow || !callbacks.promoteStandbyRawWindow || !callbacks.configurePreview ||
            !callbacks.destroyRawWindow)
            return skip("callbacks");
        if (!active || starting || shutDown || standbySession || retiringSession || !preferredCameraId.empty() ||
            !deviceSession->hasSession() || !deviceSession->hasDevice() || !deviceSession->cameraContext())
            return skip("state");
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || deviceSession->photoSessionOpen() ||
            deviceSession->viewfinderSessionDown() || deviceSession->monitorConfigured() || fullSizeRestorePending ||
            fullSizeRestoreInProgress || retainFullSizeFocus || preparingFocus ||
            captureBusyLocked(/*stillLeases=*/prewarmOnly))
            return skip("busy");
        // A frame-rate change held back for the tick's restart: the lens going out would park with a range its
        // request never carried (and the swap would drop the restart). The usual switch instead.
        if (fpsRestartPending) return skip("fps_pending");
        // Rawr 17U fork (Dec 23): a prewarm beside a range about to move, or soon after a restart that dropped parked
        // lenses, fed a restart loop (kParkedRestartCooldownMs). A switch the user asked for still overlaps.
        if (prewarmOnly && lastParkedRestartMs != 0 && monotonicMs() - lastParkedRestartMs < kParkedRestartCooldownMs)
            return skip("restart_cooldown");
        const std::string forcedFormat = systemProperty("debug.rawr.raw_format");
        if (!forcedFormat.empty()) return skip("raw_format_prop");
        const auto from = routeForLens(profile, lensId);
        auto to = routeForLens(profile, value);
        if (!from || !to) return skip("route");
        const auto plain = [](const LensRoute& r) { return overlapPlainRoute(r); };
        (void)applyCameraApiOverride(*to, systemProperty("debug.rawr.camera_api"));
        if (!plain(*from) || !plain(*to)) return skip("lens_mode");
        // Audit 9: the front never runs beside a rear lens (a front->rear switch parked the front, streaming RAW10;
        // front and rear together were never tested against the provider's crash).
        if (from->lensId.rfind("Front", 0) == 0 || to->lensId.rfind("Front", 0) == 0) return skip("front");
        if (from->cameraId.empty() || to->cameraId.empty() || from->cameraId == to->cameraId)
            return skip("same_camera");
        if (const ParkedLens* p = parkedLens(value); p && !p->failed) {
            if (prewarmOnly) return true;
            return unparkSwitchLocked(lock, value);
        }
        // Another mode of a parked lens's camera (its DCG beside its Normal): one camera opens once.
        for (const auto& p : parked)
            if (p->route.cameraId == to->cameraId) return skip("parked_same_camera");
        if (parked.size() >= maxParked()) {
            // Two lenses run at most. On the 17U a lens that ran beside one that closed must restart too (resuming
            // it crashed the provider ~0.2 s later, Dec 15): the usual switch restarts everything. A prewarm leaves
            // the parked lens be. `debug.rawr.close_resume 1`: close the parked lens and resume (test).
            if (!resumeAfterClose()) {
                // Rawr 17U fork (Dec 22): one lens parks in Video; the zoom heading the other way asks for the other
                // neighbour. Not recording and nothing being shot, the lens in use restarts alone (dropping the
                // parked one, the way a closing lens must) and the next prewarm parks the one asked for; recording,
                // that lens comes by the usual switch.
                if (prewarmOnly && swapParked && maxParked() > 0 && cadencePolicy.videoMode() &&
                    !cadencePolicy.recording() && !captureBusyLocked()) {
                    restartCurrentLensLocked(lock, "CAMERA_PARKED_SWAP", /*waitBeside=*/true);
                    return false;
                }
                return skip(prewarmOnly ? "parked_full" : "third_lens");
            }
            const std::string before = lensId;
            dropParkedLocked(lock, prewarmOnly ? "prewarm" : "third_lens", /*resume=*/true);
            if (!active || shutDown || lensId != before || !deviceSession->hasSession()) return skip("state");
        }

        const int64_t t0 = monotonicMs();
        const std::string fromLens = lensId;
        auto next = std::make_unique<CameraDeviceSession>();
        next->setOpticalZoomCode(opticalZoomCode);  // a new session starts without it (the tele's optics position)
        auto nextRequests = std::make_unique<CameraRequestPipeline>(diagFn);
        const std::optional<LensRoute> selected = next->select(*to, diagFn, /*retry=*/false);
        if (!selected || !next->cameraContext()) return skip("select");
        const LensRoute& route = *selected;
        if (route.stream.format != geometry::RawPixelFormat::Raw16 || !plain(route)) return skip("selected_mode");
        const uint64_t standbyGeneration = next->generation();

        // The next lens's controls, worked out as startLocked would; the live lens keeps its own until the swap.
        const CameraControlState liveControl = control;
        const bool liveHalShutter = halShutterPriority, liveHalIso = halIsoPriority;
        const auto liveCadence = cadencePolicy;  // the shutter angle the lens in use holds (prepare binds a new one)
        // prepare seeds the next lens's Rawr AE for the usual switch (CAMERA_RAWR_AE_SEED): here the lens in use keeps
        // streaming, and the seed would land on it; the next lens settles on its own exposure beside it instead.
        const uint64_t livePending = rawrAePending.load(std::memory_order_relaxed);
        prepareControlForRouteLocked(route, *next);
        rawrAePending.store(livePending, std::memory_order_relaxed);
        const CameraControlState nextControl = control;
        const bool nextHalShutter = halShutterPriority, nextHalIso = halIsoPriority;
        const auto nextCadence = cadencePolicy;
        control = liveControl;
        halShutterPriority = liveHalShutter;
        halIsoPriority = liveHalIso;
        cadencePolicy = liveCadence;

        const CameraWorkarounds workarounds = effectiveWorkarounds(route);
        const std::string companionOverride = systemProperty("debug.rawr.companion_stream");
        const std::string companionRouteKey = route.cameraId + '/' + route.physicalCameraId;
        const bool companionByRule = !route.disableCompanion && companionOverride != "0" &&
                                     (!builtInMatch.verified || parkCompanionWanted(route)) &&
                                     !workarounds.noAutoCompanion;
        const std::string ladderKey = route.lensId + '|' + describeRoute(route);
        const SessionRecipe recipe = resolveSessionRecipe(
            route, RecipeInputs{companionOverride == "1", companionByRule && !startLadder.rawOnly(ladderKey) &&
                                                              !rawOnlyRoutes.count(companionRouteKey)});

        ANativeWindow* window = nullptr;
        // Gives the next lens up: closes it, drops its reader, and leaves the usual switch to run.
        const auto abandon = [&](const char* reason) {
            diag(std::string("CAMERA_OVERLAP_SWITCH_ABANDONED from=") + fromLens + " to=" + value + " reason=" + reason +
                 " afterMs=" + std::to_string(monotonicMs() - t0));
            standbySession = nullptr;
            captureChanged.notify_all();
            // An opened device closes beside the lens in use like a session would (a camera closing while another
            // streamed crashed the 17U's provider); closeBesideLocked frees its reader once the device has closed.
            if ((next->hasSession() || next->hasDevice()) && !closesFirst(value) && teleOpenBesideLocked()) {
                setAsideForRestartLocked(std::move(next), std::move(nextRequests), value, route);
            } else if (next->hasSession() || next->hasDevice()) {
                closeBesideLocked(lock, std::move(next), std::move(nextRequests), "CAMERA_OVERLAP_STANDBY",
                                  resumeAfterClose(), standbyFailed);
                if (!resumeAfterClose()) restartPending = true;  // prewarmLens or the usual switch restarts it
            } else {
                (void)next->release(diagFn);
                nextRequests->retire();
                lock.unlock();
                if (window) callbacks.destroyRawWindow(standbyGeneration);
                lock.lock();
            }
            control.capabilities = liveControl.capabilities;  // what Kotlin was last shown is the live lens's
            publishProfileLocked();
            return false;
        };
        if (recipe.lofic || recipe.auxJpeg || !recipe.gate.empty()) return abandon("recipe");
        // RAW-less parking: Video's second parked lens only if this one can go RAW-less too (it has a companion).
        if (prewarmOnly && parked.size() >= maxParked(rawlessParkEnabled() && recipe.companion.has_value()))
            return abandon("parked_full_raw");

        lock.unlock();
        window = callbacks.createStandbyRawWindow(standbyGeneration, route.stream.width, route.stream.height,
                                                  route.stream.format);
        lock.lock();
        if (!window) return abandon("standby_reader");
        if (!active || shutDown || lensId != fromLens) return abandon("superseded");
        next->setRawWindow(window);
        standbySession = next.get();
        standbyFailed = false;
        standbyResults = 0;
        standbyAeSettled = false;
        const auto stillCurrent = [&] {
            return active && !shutDown && standbySession == next.get() && !standbyFailed;
        };
        if (!next->open(route, ndkCallbacks, diagFn, lock, stillCurrent)) return abandon("open");
        if (!stillCurrent()) return abandon("superseded");
        const int64_t opened = monotonicMs();
        const bool created =
            next->createSession(window, selected, recipe, nextControl, CameraMeteringRequest{}, ndkCallbacks,
                                *nextRequests, diagFn, [&](int32_t delayMs) {
                                    captureChanged.wait_for(lock, std::chrono::milliseconds(delayMs),
                                                            [&] { return !stillCurrent(); });
                                    return stillCurrent();
                                });
        if (!created) return abandon("session");
        if (!stillCurrent()) return abandon("superseded");
        const int64_t configuredAt = monotonicMs();
        // Streaming: wait for its first results and its exposure, a while at most; the old lens is on screen meanwhile.
        const auto begin = std::chrono::steady_clock::now();
        captureChanged.wait_until(lock, begin + kOverlapMaxWait, [&] {
            if (!stillCurrent()) return true;
            if (standbyResults >= kOverlapWarmResults && standbyAeSettled) return true;
            return standbyResults >= kOverlapWarmResults &&
                   std::chrono::steady_clock::now() - begin >= kOverlapSettleWait;
        });
        if (!stillCurrent()) return abandon("superseded");
        if (standbyResults == 0) return abandon("no_frames");
        const int64_t warmAt = monotonicMs();
        if (prewarmOnly) {
            // Parked until the zoom reaches it (or the lens in use stops): its reader stays the standby.
            auto p = std::make_unique<ParkedLens>();
            p->session = std::move(next);
            p->requests = std::move(nextRequests);
            p->lens = value;
            p->route = route;
            p->companionDetach = recipe.companion.has_value() && recipe.companion->detach;
            p->fpsRange = fpsRangeFor(nextControl);
            p->manualFrameMs = manualFrameMsFor(nextControl);
            parked.push_back(std::move(p));
            standbySession = nullptr;
            // Warmed up with RAW (its 3A settled as it will be used); parked, the companion alone.
            parkRawlessLocked(*parked.back());
            publishProfileLocked();  // the lens in use's again
            lastParkedReadyMs = monotonicMs();
            diag("CAMERA_PREWARM_DONE lens=" + value + " openMs=" + std::to_string(opened - t0) + " configureMs=" +
                 std::to_string(configuredAt - opened) + " warmMs=" + std::to_string(warmAt - configuredAt) +
                 " rawless=" + (parkedLens(value) && parkedLens(value)->rawless ? "1" : "0"));
            return true;
        }

        SwapIn in;
        in.session = std::move(next);
        in.requests = std::move(nextRequests);
        in.route = route;
        in.control = nextControl;
        in.incomingFpsRange = fpsRangeFor(nextControl);
        in.halShutter = nextHalShutter;
        in.halIso = nextHalIso;
        in.cadence = nextCadence;
        in.companionDetach = recipe.companion.has_value() && recipe.companion->detach;
        in.lens = value;
        in.fromLens = fromLens;
        in.timing = " openMs=" + std::to_string(opened - t0) + " configureMs=" + std::to_string(configuredAt - opened) +
                    " warmMs=" + std::to_string(warmAt - configuredAt) + " results=" + std::to_string(standbyResults) +
                    " aeSettled=" + (standbyAeSettled ? "1" : "0");
        return swapInLocked(lock, std::move(in));
    }

    // The swap of a seamless switch: the next lens (warmed up, or parked) is the camera in use from here; the old one
    // is parked, or closes behind it.
    struct SwapIn {
        std::unique_ptr<CameraDeviceSession> session;
        std::unique_ptr<CameraRequestPipeline> requests;
        LensRoute route;
        CameraControlState control;
        bool halShutter = false, halIso = false, companionDetach = false;
        std::string lens, fromLens, timing;
        bool resubmit = false;  // a parked lens's request still carries the controls it was left with
        std::optional<CameraCadencePolicy> cadence;  // the next lens's, worked out beside the lens in use
        uint64_t rawrAeSeed = 0;  // a parked lens's Rawr AE pair (rawrAePending's packing), kept until AE solves anew
        // The lens going out's Rawr AE, when control already holds the incoming lens's (unparkSwitchLocked).
        bool outgoingSet = false, outgoingRawrAe = false;
        std::optional<std::array<int32_t, 2>> outgoingFpsRange;
        int64_t outgoingManualFrameMs = 0;
        std::optional<std::array<int32_t, 2>> incomingFpsRange;  // what the next lens's request carries
        int64_t outgoingExposureNs = 0;
        int32_t outgoingSensitivity = 0;
    };
    // Rawr 17U fork (Dec 23, audit 10): the incoming lens's controls (prepareControlForRouteLocked on the live state,
    // all put back as unparkSwitchLocked does), with the seeded Rawr AE pair on them when Rawr AE can take it.
    IncomingControls incomingControlsLocked(const CameraDeviceSession::GroupLens& g, CameraDeviceSession& session) {
        const CameraControlState savedControl = control;
        const bool savedShutter = halShutterPriority, savedIso = halIsoPriority;
        const auto savedCadence = cadencePolicy;
        const uint64_t livePending = rawrAePending.load(std::memory_order_relaxed);
        const auto savedOis = rawrcam::geometry::stabilizerOisReported().load(std::memory_order_relaxed);
        rawrAePending.store(0, std::memory_order_relaxed);
        const CameraControlState initial = g.control;
        routeSeed = 0;
        prepareControlForRouteLocked(g.route, session, &initial);  // seeds rawrAePending (CAMERA_RAWR_AE_SEED)
        // The session's context is still the lens in use's here; the incoming lens's manual WB uses its own white.
        if (g.context) control.capabilities.wbDisplayCalibration = g.context->color;
        IncomingControls in;
        // Audit 12: the seed as prepare computed it (routeSeed, under this lock), not read back from rawrAePending,
        // which the frame lane writes without the lock (an AE step of the lens in use landed in between: ~1 EV off).
        in.seed = routeSeed;
        if (in.seed && control.exposureMode != ExposureControlMode::Manual && rawrAeEligibleLocked()) {
            control.rawrAeActive = true;
            control.rawrAeExposureTimeNs = static_cast<int64_t>(in.seed >> 24);
            control.rawrAeSensitivity = static_cast<int32_t>(in.seed & 0xFFFFFFu);
        } else {
            in.seed = 0;
        }
        in.control = control;
        in.halShutter = halShutterPriority;
        in.halIso = halIsoPriority;
        control = savedControl;
        halShutterPriority = savedShutter;
        halIsoPriority = savedIso;
        cadencePolicy = savedCadence;
        rawrAePending.store(livePending, std::memory_order_relaxed);
        rawrcam::geometry::stabilizerOisReported().store(savedOis, std::memory_order_relaxed);
        publishProfileLocked();  // the lens in use's again (prepareControlForRouteLocked published the incoming's)
        return in;
    }
    // The repeating request once with the incoming lens's controls; control stays the lens in use's (its in-flight
    // results are still processed against it). Starts the cut: the serial the swap waits for.
    bool submitCutLocked(const IncomingControls& in, const CameraDeviceSession* session, uint64_t generation) {
        const CameraControlState kept = control;
        const bool keptShutter = halShutterPriority, keptIso = halIsoPriority;
        control = in.control;
        halShutterPriority = in.halShutter;
        halIsoPriority = in.halIso;
        logicalCut = {};
        // Audit 12: the lens in use's tap regions are its own frame's coordinates, and a pending AF trigger would be
        // spent on the new lens's first frames: the cut goes without both (the swap's submit sends the new lens's).
        cutRequestLocked = true;
        const bool sent = submitRepeatingLocked();
        cutRequestLocked = false;
        const uint64_t serial = requests->latestSubmittedSerial();
        control = kept;
        halShutterPriority = keptShutter;
        halIsoPriority = keptIso;
        if (!sent) return false;
        logicalCut.pending = true;
        logicalCut.session = session;
        logicalCut.sessionGeneration = session->sessionGeneration();
        logicalCut.serial = serial;
        logicalCut.generation = generation;
        return true;
    }
    // Lock let go: the incoming lens's first result from the cut request, and a RAW of it held. Capped at the trailing
    // frames' bound plus 4 frames (250 ms at 60 fps, 450 ms at 30 fps).
    template <typename Current>
    bool waitLogicalCutLocked(std::unique_lock<std::mutex>& lock, uint64_t generation, uint64_t heldAtCut,
                              int64_t frameMs, const Current& stillCurrent) {
        const auto ready = [&] { return logicalCut.seen && callbacks.heldRawFrames(generation) > heldAtCut; };
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::clamp<int64_t>(
                                  int64_t(kTrailingRawFrames + 4) * frameMs + 50, 300, 1500));
        while (stillCurrent() && !ready() && std::chrono::steady_clock::now() < deadline)
            captureChanged.wait_for(lock, std::chrono::milliseconds(4));  // results wake it; frames are polled
        return ready();
    }
    // Camera 0 switch: the new lens's RAW joins the request beside the lens in use's, the swap waits for its first
    // frame (the lens in use on screen and recording meanwhile), then the viewfinder takes its reader and the request
    // goes out with its controls and its RAW alone. One session throughout: nothing opens or closes.
    // Audit 10 (debug.rawr.cut_gate, logicalCutMode): 1 adds the cut after that first frame, 2 replaces both with it.
    bool logicalSwitchLocked(std::unique_lock<std::mutex>& lock, const std::string& value) {
        const auto diagFn = [this](const std::string& line) { diag(line); };
        const auto skip = [&](const char* reason) {
            diag("CAMERA_LOGICAL_SWITCH_SKIP from=" + lensId + " to=" + value + " reason=" + reason);
            return false;
        };
        if (!deviceSession->groupLens(value)) return skip("not_in_group");
        if (lensSwitchMode() == 0) return skip("off");  // Classic (or overlap_switch 0): the usual switch, camera 0 too
        if (!callbacks.configurePreview || !callbacks.promoteStandbyRawWindow || !callbacks.heldRawFrames)
            return skip("callbacks");
        if (!active || starting || shutDown || !deviceSession->hasSession() || !deviceSession->hasDevice() ||
            !activeRoute)
            return skip("state");
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || deviceSession->photoSessionOpen() ||
            deviceSession->viewfinderSessionDown() || fullSizeRestorePending || fullSizeRestoreInProgress ||
            retainFullSizeFocus || preparingFocus || captureBusyLocked(/*stillLeases=*/false))
            return skip("busy");
        const int64_t t0 = monotonicMs();
        const std::string fromLens = lensId;
        CameraDeviceSession* const session = deviceSession.get();
        const uint64_t sessionGeneration = session->sessionGeneration();
        // The lens in use's frame time (its range's slowest, or a manual shutter's): its request paces both lenses.
        int64_t frameMs = manualFrameMsFor(control);
        if (const auto range = currentFpsRangeLocked(); range && (*range)[0] > 0)
            frameMs = std::max<int64_t>(frameMs, 1000 / (*range)[0]);
        frameMs = std::max<int64_t>(frameMs, 1);
        const auto stillCurrent = [&] {
            return active && !shutDown && lensId == fromLens && deviceSession.get() == session &&
                   deadDeviceGeneration != session->generation() &&
                   session->sessionGeneration() == sessionGeneration;
        };
        logicalSwitching = true;
        unparkRearming = true;  // no capture starts on the lens in use until the swap is sent (reviews 10)
        struct Done {
            Impl* self;
            ~Done() {
                self->logicalSwitching = false;
                self->unparkRearming = false;
                self->logicalCut.pending = false;  // audit 10: every way out ends the cut
                self->captureChanged.notify_all();
            }
        } done{this};
        // Just left (A -> B -> A): its own frames still in flight would count as its RAW back. They stop within the
        // camera's pipeline depth; wait that out first, the lens in use on screen meanwhile.
        if (const auto left = logicalLeftAtMs.find(value); left != logicalLeftAtMs.end()) {
            const int64_t until = left->second + 8 * frameMs + 50;
            while (stillCurrent() && monotonicMs() < until)
                captureChanged.wait_for(lock, std::chrono::milliseconds(4));
        }
        if (!stillCurrent()) return false;  // the usual switch decides (a stop or restart took the session)
        const CameraDeviceSession::GroupLens* g = session->groupLens(value);
        if (!g) return skip("not_in_group");
        const uint64_t generation = g->generation;
        const LensRoute route = g->route;
        const CameraControlState incomingControl = g->control;
        const uint64_t heldBefore = callbacks.heldRawFrames(generation);
        const int cutMode = logicalCutMode();
        IncomingControls incoming;
        bool cutSent = false;
        int64_t cutWaitMs = 0;
        uint64_t heldAtSeen = 0;
        int64_t rearmMs = 0;
        // The cut's request failed or found no frame: the lens in use's keys and controls back on the request.
        const auto restoreLensInUse = [&] {
            (void)session->restoreActiveLensKeys(value, diagFn);
            (void)submitRepeatingLocked();
        };
        if (cutMode == 2) {
            // Audit 10, mode 2: no pre-roll. One request moves the RAW target and carries the new lens's controls.
            incoming = incomingControlsLocked(*g, *session);
            (void)session->applyGroupLensKeys(value, diagFn);
            if (!session->setGroupLensTargeted(value, true, diagFn, /*resubmit=*/false)) {
                (void)session->restoreActiveLensKeys(value, diagFn);
                return skip("target");
            }
            (void)session->setGroupLensTargeted(fromLens, false, diagFn, /*resubmit=*/false);
            const int64_t c0 = monotonicMs();
            const uint64_t heldAtCut = callbacks.heldRawFrames(generation);
            if (!submitCutLocked(incoming, session, generation)) {
                (void)session->setGroupLensTargeted(value, false, diagFn, /*resubmit=*/false);
                (void)session->setGroupLensTargeted(fromLens, true, diagFn, /*resubmit=*/false);
                restoreLensInUse();
                return skip("cut_submit");
            }
            cutSent = true;
            // Audit 12: the new lens's first frame is paced by the slowest of: the lens in use's frame time, the new
            // lens's manual shutter, the seeded exposure and the lens in use's Rawr AE exposure (up to 200 ms in Photo).
            int64_t cutFrameMs = std::max<int64_t>(frameMs, manualFrameMsFor(incomingControl));
            if (incoming.seed) cutFrameMs = std::max<int64_t>(cutFrameMs, int64_t(incoming.seed >> 24) / 1000000 + 1);
            if (control.rawrAeActive && control.rawrAeExposureTimeNs > 0)
                cutFrameMs = std::max<int64_t>(cutFrameMs, control.rawrAeExposureTimeNs / 1000000 + 1);
            bool cut = waitLogicalCutLocked(lock, generation, heldAtCut, cutFrameMs, stillCurrent);
            cutWaitMs = monotonicMs() - c0;
            rearmMs = monotonicMs() - t0;
            if (!stillCurrent()) {
                logicalCut.pending = false;
                diag("CAMERA_LOGICAL_SWITCH_SUPERSEDED from=" + fromLens + " to=" + value + " stage=cut");
                return false;  // the usual switch (or nothing, once stopped) brings the lens asked for
            }
            if (!cut && (logicalCut.seen || callbacks.heldRawFrames(generation) > heldAtCut)) {
                // Audit 12: half of it came (its result, or a RAW a few ms late at the deadline): the new lens streams,
                // so the swap goes ahead (a restart from scratch would freeze for ~1 s).
                diag("CAMERA_LOGICAL_CUT_LATE from=" + fromLens + " to=" + value + " waitMs=" +
                     std::to_string(cutWaitMs) + " seen=" + (logicalCut.seen ? "1" : "0"));
                cut = true;
            }
            if (!cut) {
                logicalCut.pending = false;
                (void)session->setGroupLensTargeted(fromLens, true, diagFn, /*resubmit=*/false);
                (void)session->setGroupLensTargeted(value, false, diagFn, /*resubmit=*/false);
                restoreLensInUse();  // the lens in use's controls again
                noteLogicalNoFrameLocked();
                diag("CAMERA_LOGICAL_SWITCH_NO_FRAME from=" + fromLens + " to=" + value + " mode=2 waitMs=" +
                     std::to_string(cutWaitMs) + " seen=" + (logicalCut.seen ? "1" : "0"));
                return false;  // the usual switch (camera 0 again, from scratch)
            }
        } else {
            if (!session->setGroupLensTargeted(value, true, diagFn)) return skip("target");
            const auto arrived = [&] { return callbacks.heldRawFrames(generation) > heldBefore; };
            // ~8 of its frames, longer for a slow manual shutter (review 10: 1.5 s was short of a 1/4 s exposure's).
            const int64_t waitMs =
                std::clamp<int64_t>(8 * frameMs + 50, 300, std::max<int64_t>(1500, 4 * frameMs + 500));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
            while (stillCurrent() && !arrived() && std::chrono::steady_clock::now() < deadline)
                captureChanged.wait_for(lock, std::chrono::milliseconds(4));  // results wake it; frames are polled
            rearmMs = monotonicMs() - t0;
            if (!stillCurrent()) {
                diag("CAMERA_LOGICAL_SWITCH_SUPERSEDED from=" + fromLens + " to=" + value);
                return false;  // the usual switch (or nothing, once stopped) brings the lens asked for
            }
            if (!arrived()) {
                (void)session->setGroupLensTargeted(value, false, diagFn);
                noteLogicalNoFrameLocked();
                diag("CAMERA_LOGICAL_SWITCH_NO_FRAME from=" + fromLens + " to=" + value + " waitMs=" +
                     std::to_string(rearmMs));
                return false;  // the usual switch (camera 0 again, from scratch)
            }
            if (cutMode == 1) {
                // Audit 10, mode 1: the pre-roll warmed the new sensor's 3A. Now one request with its controls and
                // seeded Rawr AE, both RAW targets still on; the lens in use stays on screen until the new lens's
                // first result from it (the lens in use's frames from it on carry the new exposure: not shown).
                const CameraDeviceSession::GroupLens* cutLens = session->groupLens(value);
                if (!cutLens) return skip("not_in_group");
                incoming = incomingControlsLocked(*cutLens, *session);
                (void)session->applyGroupLensKeys(value, diagFn);  // the tele's optics position from the cut's frame
                const int64_t c0 = monotonicMs();
                const uint64_t heldAtCut = callbacks.heldRawFrames(generation);
                if (submitCutLocked(incoming, session, generation)) {
                    cutSent = true;
                    const bool cut = waitLogicalCutLocked(lock, generation, heldAtCut, frameMs, stillCurrent);
                    cutWaitMs = monotonicMs() - c0;
                    if (!stillCurrent()) {
                        logicalCut.pending = false;
                        diag("CAMERA_LOGICAL_SWITCH_SUPERSEDED from=" + fromLens + " to=" + value + " stage=cut");
                        return false;  // as the pre-roll's: the usual switch brings the lens asked for
                    }
                    if (!cut)
                        diag("CAMERA_LOGICAL_CUT_TIMEOUT from=" + fromLens + " to=" + value +
                             " waitMs=" + std::to_string(cutWaitMs));  // the swap goes ahead: today's
                } else {
                    (void)session->restoreActiveLensKeys(value, diagFn);  // the activation below moves them
                    diag("CAMERA_LOGICAL_CUT_SKIP from=" + fromLens + " to=" + value + " reason=submit");
                }
            }
        }
        if (cutSent) {
            heldAtSeen = callbacks.heldRawFrames(generation);
            diag("CAMERA_LOGICAL_CUT from=" + fromLens + " to=" + value + " mode=" + std::to_string(cutMode) +
                 " serial=" + std::to_string(logicalCut.serial) + " waitMs=" + std::to_string(cutWaitMs) +
                 " seen=" + (logicalCut.seen ? "1" : "0") + " seenTsNs=" + std::to_string(logicalCut.seenTimestampNs) +
                 " hiddenOld=" + std::to_string(logicalCut.hiddenOld) + " earlyNew=" +
                 std::to_string(logicalCut.earlyNew) + " deferred=" + (logicalCut.deferredSubmit ? "1" : "0") +
                 " seed=" + std::to_string(incoming.seed >> 24) + "ns/iso" + std::to_string(incoming.seed & 0xFFFFFFu));
        }
        logicalCut.pending = false;  // before the activation: from here results are matched by generation alone
        const int64_t s0 = monotonicMs();
        if (!session->activateGroupLens(value, diagFn)) {
            if (cutMode == 2) (void)session->setGroupLensTargeted(fromLens, true, diagFn, /*resubmit=*/false);
            if (cutSent) {
                (void)session->setGroupLensTargeted(value, false, diagFn, /*resubmit=*/false);
                restoreLensInUse();  // the cut left the new lens's controls on the request
            } else {
                (void)session->setGroupLensTargeted(value, false, diagFn);
            }
            return skip("activate");
        }
        // The lens in use's controls are remembered under its camera; the incoming lens's come back (or start fresh).
        // Review 10: the AE seed prepareControlForRouteLocked computes stays (it was reset after it).
        rawrAePending.store(0, std::memory_order_relaxed);
        prepareControlForRouteLocked(route, *session, &incomingControl);
        if (cutSent && incoming.seed && control.exposureMode != ExposureControlMode::Manual) {
            // Audit 10: what the cut request sent; the swap's submit below must not change the exposure again.
            control.rawrAeActive = true;
            control.rawrAeExposureTimeNs = incoming.control.rawrAeExposureTimeNs;
            control.rawrAeSensitivity = incoming.control.rawrAeSensitivity;
        }
        activeRoute = route;
        lensId = value;
        stillExposureGuard.setActive(session->generation());
        results.reset();
        syncSensitivityCacheLocked();  // audit 10, as swapInLocked: the lens's ISO coordinate, known from before
        sensitivityStartup.reset();
        publishRawrAeContextLocked(rawrAeEligibleLocked());
        if (cutSent && incoming.seed && control.exposureMode != ExposureControlMode::Manual) {
            // Audit 10: kept until the new lens's Rawr AE solves (swapInLocked's rawrAeSeed), set after the context
            // names the new lens (frame-lane steps of the lens left are ignored from there).
            rawrAePending.store(incoming.seed, std::memory_order_relaxed);
            cutSeed = incoming.seed;
            cutSeedFrom = fromLens;
            cutSeedTo = value;
            cutSeedAtMs = monotonicMs();
        } else {
            cutSeedAtMs = -1;
        }
        focusControls.reset(control);
        preparingFocus = false;
        retainFullSizeFocus = false;
        pendingFocus = {};
        pendingFocusMode = {};
        fullSizeFocusDistance.reset();
        focusHoldFramesLeft = 0;
        fullSizeBurstLimit = route.mergeFrameLimit;
        fullSizeBurstSequential = route.mergeFramesOneByOne;
        ladderGeneration.store(0, std::memory_order_release);
        publishProfileLocked();
        captureChanged.notify_all();
        const uint64_t newGeneration = session->generation();
        const auto newContext = session->cameraContext();
        const auto newCapabilities = control.capabilities;
        lock.unlock();
        bool configured = false, promoted = false;
        try {
            configured = callbacks.configurePreview(newGeneration, *newContext, newCapabilities);
            promoted = configured && callbacks.promoteStandbyRawWindow(newGeneration);
        } catch (...) {
        }
        releaseDigitalZoomHold(zoomHoldTap);
        lock.lock();
        if (!stillCurrentAfterSwap(session, sessionGeneration, value)) {
            diag("CAMERA_LOGICAL_SWITCH_SUPERSEDED from=" + fromLens + " to=" + value + " stage=promote");
            return true;  // lensId is the new lens already: whatever took the session starts it
        }
        // The lens left behind stops: its RAW off the request, which goes out once with the new lens's controls.
        // Mode 2's cut took it off already.
        if (cutMode != 2 || !cutSent)
            (void)session->setGroupLensTargeted(fromLens, false, diagFn, /*resubmit=*/false);
        logicalLeftAtMs[fromLens] = monotonicMs();
        if (opticalZoomCode) (void)session->applyOpticalZoomCode(diagFn);
        unparkRearming = false;  // submitRepeatingLocked sends what a capture would copy from now on
        const bool submitted = submitRepeatingLocked();
        diag("CAMERA_LOGICAL_SWITCH_DONE from=" + fromLens + " to=" + value + " generation=" +
             std::to_string(newGeneration) + " rearmMs=" + std::to_string(rearmMs) + " cutMs=" +
             std::to_string(cutWaitMs) + " swapMs=" + std::to_string(monotonicMs() - s0) + " lostNew=" +
             std::to_string(cutSent ? callbacks.heldRawFrames(newGeneration) - heldAtSeen : uint64_t{0}) +
             " promoted=" + (promoted ? "1" : "0") + " submitted=" + (submitted ? "1" : "0"));
        if (!promoted || !submitted) restartCurrentLensLocked(lock, "CAMERA_LOGICAL_RECOVER");
        return true;
    }
    bool stillCurrentAfterSwap(const CameraDeviceSession* session, uint64_t sessionGeneration,
                               const std::string& lens) const {
        return active && !shutDown && lensId == lens && deviceSession.get() == session &&
               session->sessionGeneration() == sessionGeneration;
    }

    bool swapInLocked(std::unique_lock<std::mutex>& lock, SwapIn in) {
        const int64_t swapStart = monotonicMs();
        const auto oldFpsRange = in.outgoingSet ? in.outgoingFpsRange : currentFpsRangeLocked();
        const int64_t oldManualFrameMs = in.outgoingSet ? in.outgoingManualFrameMs : manualFrameMsFor(control);
        const bool oldRawrAe = in.outgoingSet ? in.outgoingRawrAe : control.rawrAeActive;
        const int64_t oldRawrAeExposure = in.outgoingSet ? in.outgoingExposureNs : control.rawrAeExposureTimeNs;
        const int32_t oldRawrAeSensitivity = in.outgoingSet ? in.outgoingSensitivity : control.rawrAeSensitivity;
        std::unique_ptr<CameraDeviceSession> old = std::move(deviceSession);
        std::unique_ptr<CameraRequestPipeline> oldRequests = std::move(requests);
        const std::optional<LensRoute> oldRoute = activeRoute;
        const bool oldCompanionDetach = companionDetachAfterStart;
        deviceSession = std::move(in.session);
        requests = std::move(in.requests);
        pausedBeside = false;  // the lens paused (if any) is the old one now
        stillExposureGuard.setActive(deviceSession->generation());
        activeRoute = in.route;
        standbySession = nullptr;
        retiringSession = old.get();
        control = in.control;
        halShutterPriority = in.halShutter;
        halIsoPriority = in.halIso;
        if (in.cadence) cadencePolicy = *in.cadence;
        cadencePolicy.setRecordingFps(control.recordingFps);
        lensId = in.lens;
        results.reset();
        syncSensitivityCacheLocked();  // the lens's ISO coordinate, known from before: Rawr AE stays engaged
        sensitivityStartup.reset();
        rawrAePending.store(in.rawrAeSeed, std::memory_order_relaxed);
        // The frame lane learns the lens in use now, not at the next tick: until then the old lens's in-flight
        // frames could still set the new lens's exposure.
        publishRawrAeContextLocked(rawrAeEligibleLocked());
        focusControls.reset(control);
        fullSizeSequence.reset();
        fullSizeMoreExposures = false;
        fullSizeLastExposureTimestamp = 0;
        fullSizeDecisionRepeating = false;
        fullSizeRestorePending = fullSizeRestoreInProgress = false;
        fullSizeLastCompleteMs = 0;
        preparingFocus = false;
        retainFullSizeFocus = false;
        pendingFocus = {};
        pendingFocusMode = {};
        fullSizeFocusDistance.reset();
        focusHoldFramesLeft = 0;
        fullSizeBurstLimit = in.route.mergeFrameLimit;
        fullSizeBurstSequential = in.route.mergeFramesOneByOne;
        ladderGeneration.store(0, std::memory_order_release);
        companionDetachAfterStart = in.companionDetach;
        companionDetachGeneration.store(companionDetachAfterStart ? deviceSession->generation() : 0,
                                        std::memory_order_release);
        publishProfileLocked();
        captureChanged.notify_all();
        const uint64_t newGeneration = deviceSession->generation();
        // The range it streams with (its own request, sent beside the old lens): the parked-lens guard starts there.
        sentFpsGeneration = newGeneration;
        sentFpsRange = in.incomingFpsRange;
        fpsRestartPending = false;
        const auto newContext = deviceSession->cameraContext();
        const auto newCapabilities = control.capabilities;
        lock.unlock();
        bool configured = false, promoted = false;
        try {
            configured = callbacks.configurePreview(newGeneration, *newContext, newCapabilities);
            promoted = configured && callbacks.promoteStandbyRawWindow(newGeneration);
        } catch (...) {
        }
        releaseDigitalZoomHold(zoomHoldTap);
        lock.lock();
        const int64_t swappedAt = monotonicMs();
        // The tele's optical zoom as it is now (it may have changed while the lens was parked).
        const bool zoomApplied = promoted && lensId == in.lens && opticalZoomCode &&
                                 deviceSession->applyOpticalZoomCode([this](const std::string& line) { diag(line); });
        if (promoted && (in.resubmit || zoomApplied) && lensId == in.lens) (void)submitRepeatingLocked();

        // The old lens: parked beside this one, or closed behind it (its frames are dropped as stale).
        // RAW-less parking: Video's second parked lens only if the old one can go RAW-less (its session has a companion).
        const bool oldRawless = rawlessParkEnabled() && old->canParkRawless();
        const bool park =
            promoted && oldRoute && !shutDown && parked.size() < maxParked(oldRawless) && lensSwitchMode() >= 2;
        if (park) {
            auto p = std::make_unique<ParkedLens>();
            p->session = std::move(old);
            p->requests = std::move(oldRequests);
            p->lens = in.fromLens;
            p->route = *oldRoute;
            p->companionDetach = oldCompanionDetach;
            p->rawrAeActive = oldRawrAe;
            p->rawrAeExposureTimeNs = oldRawrAeExposure;
            p->rawrAeSensitivity = oldRawrAeSensitivity;
            p->fpsRange = oldFpsRange;
            p->manualFrameMs = oldManualFrameMs;
            parked.push_back(std::move(p));
            retiringSession = nullptr;
            // The lens now in use (just opened, or unparked) runs beside the parked one from here: a range restart
            // waits as after a prewarm (kParkedMinAgeMs).
            lastParkedReadyMs = monotonicMs();
            // Its request as it was (controls, range), RAW off: its frames were dropped from the promote anyway.
            parkRawlessLocked(*parked.back());
        } else if (!closesFirst(in.fromLens) && teleOpenBesideLocked()) {
            setAsideForRestartLocked(std::move(old), std::move(oldRequests), in.fromLens, oldRoute);
            retiringSession = nullptr;
        } else {
            // Not parked (it failed to promote, or parking is off): it closes beside the new lens, which pauses, then
            // restarts unless close_resume is on (a lens that ran beside one that closed crashed the 17U's provider).
            closeBesideLocked(lock, std::move(old), std::move(oldRequests), "CAMERA_OVERLAP_OLD", resumeAfterClose());
            if (!resumeAfterClose()) restartPending = true;
        }
        diag("CAMERA_OVERLAP_SWITCH_DONE from=" + in.fromLens + " to=" + in.lens + " generation=" +
             std::to_string(newGeneration) + in.timing + " swapMs=" + std::to_string(swappedAt - swapStart) +
             " oldCloseMs=" + std::to_string(monotonicMs() - swappedAt) + " promoted=" + (promoted ? "1" : "0") +
             " parked=" + (park ? (parked.back()->rawless ? "rawless" : "1") : "0"));
        if (promoted && !restartPending) return true;
        if (promoted) {
            restartCurrentLensLocked(lock, "CAMERA_OVERLAP_RESTART");
            return true;
        }

        // The viewfinder did not take the new reader: start this lens the usual way.
        diag(std::string("CAMERA_OVERLAP_SWITCH_RECOVER reason=") + (configured ? "promote" : "configure_preview"));
        if (!active || shutDown || lensId != in.lens) return true;
        active = false;
        if (!retireSessionLocked(lock, std::chrono::seconds(3), "CAMERA_OVERLAP_RECOVER"))
            forceRetireSessionLocked(lock, "CAMERA_OVERLAP_RECOVER");
        teardownCameraResourcesLocked(lock);
        active = true;
        startLocked(lock);
        return true;
    }

    // Back to the parked lens: it is streaming already, so only its controls (as they are now) and the swap.
    bool unparkSwitchLocked(std::unique_lock<std::mutex>& lock, const std::string& value) {
        const int64_t t0 = monotonicMs();
        std::unique_ptr<ParkedLens> p = takeParked(value);
        if (!p) return false;
        const std::string fromLens = lensId;
        const uint64_t generation = p->session->generation();
        lock.unlock();
        const bool marked = callbacks.unparkRawWindow && callbacks.unparkRawWindow(generation);
        lock.lock();
        if (!marked || !active || shutDown || lensId != fromLens) {
            diag("CAMERA_UNPARK_REFUSED lens=" + value + " marked=" + (marked ? "1" : "0"));
            parked.push_back(std::move(p));
            return false;  // the usual switch, which closes the parked lenses first
        }
        // RAW-less parking: RAW back on its request first (the same request, targets only: no range change), and the
        // swap waits for its first RAW frame, the lens in use on screen meanwhile. Swapped at once, the viewfinder and
        // the recording would wait out the camera's pipeline (~4-7 frames) with no frame. Before control becomes the
        // incoming lens's: the lock is let go here, and anything submitting meanwhile must send the lens in use's.
        const auto diagFn = [this](const std::string& line) { diag(line); };
        std::string rearmTiming;
        // Its range with today's controls, decided before RAW goes back on (review 3: refused after the re-arm wait,
        // the switch waited up to 1.5 s for nothing, and RAW went on and off beside the streaming lens).
        if (p->rawless) {
            const CameraControlState savedControl = control;
            const bool savedShutter = halShutterPriority, savedIso = halIsoPriority;
            const auto savedCadence = cadencePolicy;
            const uint64_t livePending = rawrAePending.load(std::memory_order_relaxed);
            const auto savedOis = rawrcam::geometry::stabilizerOisReported().load(std::memory_order_relaxed);
            prepareControlForRouteLocked(p->route, *p->session);
            rawrAePending.store(livePending, std::memory_order_relaxed);
            rawrcam::geometry::stabilizerOisReported().store(savedOis, std::memory_order_relaxed);  // still this lens's
            if (p->rawrAeActive && p->rawrAeExposureTimeNs > 0 && p->rawrAeSensitivity > 0 &&
                control.exposureMode != ExposureControlMode::Manual) {
                control.rawrAeActive = true;
                control.rawrAeExposureTimeNs = p->rawrAeExposureTimeNs;
                control.rawrAeSensitivity = p->rawrAeSensitivity;
            }
            const bool rangeOk = currentFpsRangeLocked() == p->fpsRange;
            control = savedControl;
            halShutterPriority = savedShutter;
            halIsoPriority = savedIso;
            cadencePolicy = savedCadence;
            publishProfileLocked();  // the lens in use's again (prepareControlForRouteLocked published the incoming's)
            if (!rangeOk) {
                diag("CAMERA_UNPARK_REFUSED lens=" + value + " reason=fps_range rearm=0");
                parked.push_back(std::move(p));  // still RAW-less; its reader stays marked (the usual switch frees it)
                return false;
            }
        }
        if (p->rawless) {
            const int64_t r0 = monotonicMs();
            uint64_t heldBefore = callbacks.heldRawFrames ? callbacks.heldRawFrames(generation) : 0;
            // Only frames past the RAW asked before it went RAW-less count (review 3).
            const int64_t frameMs = parkedFrameMs(*p);
            const bool trailing = monotonicMs() < p->rawlessAtMs + int64_t(kTrailingRawFrames) * frameMs + 50;
            if (trailing) heldBefore = std::max(heldBefore, p->rawlessHeld + kTrailingRawFrames);
            if (!p->session->setRawTargeted(true, diagFn)) {
                diag("CAMERA_UNPARK_REFUSED lens=" + value + " reason=raw_target");
                p->failed = true;  // its request is unknown now: the usual switch closes it
                (void)p->session->stopRepeating(diagFn);  // failed lenses are paused (review 5: the limits count on it)
                parked.push_back(std::move(p));
                return false;
            }
            p->rawless = false;
            unparkRearming = true;  // no capture starts on the lens in use until the swap (review 3)
            CameraDeviceSession* const rearming = p->session.get();
            standbySession = rearming;  // a device failure (cameraDeviceFailed) and its results reach it as a standby's
            standbyFailed = false;
            standbyResults = 0;
            const auto stillCurrent = [&] {
                return active && !shutDown && lensId == fromLens && standbySession == rearming && !standbyFailed;
            };
            // Review 4: the 8 trailing frames are a bound, not a count (usually 4-7 land): once the window has passed,
            // a frame past the count then is RAW back (without it, a trailing unpark often ran to its timeout).
            const int64_t trailingEndMs = p->rawlessAtMs + int64_t(kTrailingRawFrames) * frameMs + 50;
            std::optional<uint64_t> heldAtTrailingEnd;
            const auto rawBack = [&] {
                if (!callbacks.heldRawFrames) return false;
                const uint64_t held = callbacks.heldRawFrames(generation);
                if (held > heldBefore) return true;
                if (!trailing) return false;
                if (!heldAtTrailingEnd) {
                    if (monotonicMs() < trailingEndMs + frameMs) return false;  // a frame's margin (review 5)
                    heldAtTrailingEnd = held;
                    return false;
                }
                return held > *heldAtTrailingEnd;
            };
            // ~8 frames of this lens's own range (its slowest frame), never under kRearmMaxWait (review 2: a 1/7 s
            // parked lens in Photo's low light never made 300 ms).
            // (review 3: and its own rawr AE exposure, which can outlast the range's floor.)
            const auto rearmWait = std::chrono::milliseconds(
                std::clamp<int64_t>(8 * frameMs + 50, kRearmMaxWait.count(), 1500));
            const auto deadline = std::chrono::steady_clock::now() + rearmWait;
            while (stillCurrent() && !rawBack() && std::chrono::steady_clock::now() < deadline)
                captureChanged.wait_for(lock, std::chrono::milliseconds(4));  // results wake it; frames are polled
            unparkRearming = false;
            const bool back = rawBack();
            const bool current = stillCurrent();
            const int rearmResults = standbyResults;
            if (standbySession == rearming) standbySession = nullptr;
            if (!current) {
                diag("CAMERA_UNPARK_REFUSED lens=" + value + " reason=rearm_superseded failed=" +
                     (standbyFailed ? "1" : "0"));
                p->failed = true;
                p->deviceFailed = standbyFailed;
                if (!standbyFailed) (void)p->session->stopRepeating(diagFn);  // paused, as every failed lens (review 5)
                parked.push_back(std::move(p));
                return false;
            }
            rearmTiming = " rearmMs=" + std::to_string(monotonicMs() - r0) + " rawBack=" + (back ? "1" : "0") +
                          " rearmResults=" + std::to_string(rearmResults) + " trailing=" + (trailing ? "1" : "0");
        }
        const bool outRawrAe = control.rawrAeActive;
        const int64_t outExposure = control.rawrAeExposureTimeNs;
        const int32_t outSensitivity = control.rawrAeSensitivity;
        const CameraControlState outControl = control;
        const bool outHalShutter = halShutterPriority, outHalIso = halIsoPriority;
        const auto outCadence = cadencePolicy;
        const uint64_t livePending = rawrAePending.load(std::memory_order_relaxed);  // see overlapLensSwitchLocked
        prepareControlForRouteLocked(p->route, *p->session);
        rawrAePending.store(livePending, std::memory_order_relaxed);
        // Its own rawr AE first: the range below is the one its request will carry (fpsRangeFor counts rawr AE).
        if (p->rawrAeActive && p->rawrAeExposureTimeNs > 0 && p->rawrAeSensitivity > 0 &&
            control.exposureMode != ExposureControlMode::Manual) {
            control.rawrAeActive = true;
            control.rawrAeExposureTimeNs = p->rawrAeExposureTimeNs;
            control.rawrAeSensitivity = p->rawrAeSensitivity;
        }
        {  // as submitRepeatingLocked refreshes it, for this lens's flash
            const auto& context = p->session->cameraContext();
            control.flashMode =
                context && context->hasFlashInfoAvailable && !context->flashInfoAvailable ? 0 : flashModeWanted;
        }
        // Its request goes out again with today's controls while the lens left still streams: a different frame-rate
        // range there crashed the 17U's provider. Then the usual switch (which drops the parked lenses first).
        if (currentFpsRangeLocked() != p->fpsRange) {
            diag("CAMERA_UNPARK_REFUSED lens=" + value + " reason=fps_range");
            control = outControl;
            halShutterPriority = outHalShutter;
            halIsoPriority = outHalIso;
            cadencePolicy = outCadence;
            publishProfileLocked();  // the lens in use's again
            parked.push_back(std::move(p));  // its reader stays marked: the usual switch frees it with the lens
            if (!rearmTiming.empty()) parkRawlessLocked(*parked.back());  // RAW off again until the usual switch
            return false;
        }
        SwapIn in;
        in.incomingFpsRange = p->fpsRange;
        in.outgoingSet = true;
        in.outgoingFpsRange = fpsRangeFor(outControl);
        in.outgoingManualFrameMs = manualFrameMsFor(outControl);
        in.outgoingRawrAe = outRawrAe;
        in.outgoingExposureNs = outExposure;
        in.outgoingSensitivity = outSensitivity;
        if (control.rawrAeActive)
            in.rawrAeSeed = (static_cast<uint64_t>(control.rawrAeExposureTimeNs) << 24) |
                            (static_cast<uint64_t>(control.rawrAeSensitivity) & 0xFFFFFFu);
        in.session = std::move(p->session);
        in.requests = std::move(p->requests);
        in.route = p->route;
        in.control = control;
        in.halShutter = halShutterPriority;
        in.halIso = halIsoPriority;
        in.companionDetach = p->companionDetach;
        in.lens = value;
        in.fromLens = fromLens;
        in.resubmit = true;
        in.timing = " unparked=1 prepareMs=" + std::to_string(monotonicMs() - t0) + rearmTiming;
        return swapInLocked(lock, std::move(in));
    }

    // Closes a lens beside the one in use. The 17U's camera provider crashed (scene segmentation) closing one camera
    // while another streamed: the lens in use pauses (its repeating request stops) while the other closes, with the
    // lock let go (a session that has gone idle runs its onClosed, which takes this lock, inside the close), and its
    // device closes (on its own thread, draining callbacks that take this lock: closing the lens in use under the lock
    // meanwhile deadlocked). resume: the lens in use streams again after. `adb shell setprop debug.rawr.park_quiesce 0`
    // keeps it streaming (a test of the crash).
    // failed: its device already failed (cameraDeviceFailed): its session's onClosed comes only once the device
    // closes, so the session retire takes the short failed-device wait (kFailedDeviceCloseWait); the device close
    // keeps its 3 s (the next lens must not stream while this one is still closing).
    void closeBesideLocked(std::unique_lock<std::mutex>& lock, std::unique_ptr<CameraDeviceSession> other,
                           std::unique_ptr<CameraRequestPipeline> otherRequests, const char* prefix, bool resume,
                           bool failed = false, const std::vector<uint64_t>& alsoDrain = {}) {
        const auto closeWait = failed ? std::chrono::milliseconds(kFailedDeviceCloseWait)
                                      : std::chrono::milliseconds(3000);
        const auto diagFn = [this](const std::string& line) { diag(line); };
        const bool pause = deviceSession->hasSession() && (other->hasSession() || other->hasDevice()) &&
                           systemProperty("debug.rawr.park_quiesce") != "0";
        const int64_t t0 = monotonicMs();
        const uint64_t otherGeneration = other->generation();
        ++closingBeside;
        if (pause) (void)deviceSession->stopRepeating(diagFn);
        // Lenses still parked (a prewarm given up, or an old lens not parked, beside them) stop too: a camera closing
        // while any other streamed crashed the 17U's provider. They ran beside a close: the restart that follows drops
        // them (restartPending; their retire closes them).
        if (!parked.empty() && systemProperty("debug.rawr.park_quiesce") != "0") {
            for (auto& p : parked)
                if (p->session && p->session->hasSession()) (void)p->session->stopRepeating(diagFn);
            restartPending = true;  // paused, they never stream again: the restart drops them
        }
        retiringSession = other.get();
        // Every camera beside the close is idle before it closes (SessionIdle: a close while one still delivered
        // frames crashed the provider).
        if (pause || !parked.empty() || !alsoDrain.empty()) {
            if (other->hasSession()) (void)other->stopRepeating(diagFn);
            // A failed device never reports idle (review 3: the drain ran to its timeout, the worker blocked).
            std::vector<uint64_t> drain{other->hasSession() && !failed ? otherGeneration : 0};
            if (pause && deviceSession->hasSession() && deviceSession->generation() != deadDeviceGeneration)
                drain.push_back(deviceSession->generation());  // a failed device never goes idle (review 4)
            for (const auto& p : parked)
                if (p->session && p->session->hasSession() && !p->deviceFailed) drain.push_back(p->session->generation());
            drain.insert(drain.end(), alsoDrain.begin(), alsoDrain.end());  // parked lenses still to close after
            drainBeforeCloseLocked(lock, drain, prefix);
        }
        if (!other->retire(lock, closeWait, prefix, diagFn, /*closeUnlocked=*/true))
            other->forceRetire(prefix, diagFn);
        const auto retired = other->release(diagFn);
        if (otherRequests) otherRequests->retire();
        retiringSession = nullptr;
        lock.unlock();
        if (callbacks.destroyRawWindow && retired.destroy) callbacks.destroyRawWindow(retired.generation);
        const bool closed = CameraDeviceSession::waitForDetachedCloses(std::chrono::seconds(3));
        // A forced close gives no destroy: its reader goes once the device is closed (a reader left in the other slot
        // refused every later seamless switch). Still open after the wait, the camera may yet write to it: the next
        // createRawWindow's stale sweep frees it at the restart.
        if (callbacks.destroyRawWindow && closed && (!retired.destroy || retired.generation != otherGeneration))
            callbacks.destroyRawWindow(otherGeneration);
        lock.lock();
        // Review 3: only now, its device closed too (the close runs on a detached thread after release()): a capture
        // or a resubmit while it was still closing put frames in flight beside a closing camera.
        --closingBeside;
        if (pause) pausedBeside = true;  // until it streams again (submitRepeatingLocked) or retires
        const bool resumed = pause && resume && active && !shutDown && deviceSession->hasSession() &&
                             submitRepeatingLocked();
        if (resumed) pausedBeside = false;
        diag(std::string(prefix) + "_CLOSED_BESIDE paused=" + (pause ? "1" : "0") + " resumed=" + (resumed ? "1" : "0") +
             " deviceClosed=" + (closed ? "1" : "timeout") + " ms=" + std::to_string(monotonicMs() - t0));
    }

    // Waits (lock let go) until every session in generations has gone idle, plus a margin: a camera closing while
    // another still delivered frames crashed the 17U's provider (SessionIdle.h). The timeout follows the slowest
    // frame in flight (a 1/7 s viewfinder shutter drained in 651 ms). `debug.rawr.close_drain 0` skips it (test).
    void drainBeforeCloseLocked(std::unique_lock<std::mutex>& lock, const std::vector<uint64_t>& generations,
                                const char* prefix) {
        size_t sessions = 0;
        for (const auto g : generations) sessions += g != 0;
        // Review 4: none, not under 2: a closing camera with a device but no session is a 0, and the lens in use must
        // still be idle before that device closes.
        if (sessions == 0 || systemProperty("debug.rawr.close_drain") == "0") return;
        // A generous cap costs nothing (waitAll returns as soon as all are idle). Review 3: it was sized from the lens
        // in use, but parked lenses run their own AE (one in M at 1/5 s outran the 1 s floor) and those being dropped
        // are no longer in `parked`: always the cap. A failed device is never in the list (it never goes idle).
        const auto timeout = std::chrono::milliseconds(2500);
        const int64_t t0 = monotonicMs();
        lock.unlock();
        const bool idle = SessionIdle::waitAll(generations, timeout, kCloseDrainMarginMs);
        lock.lock();
        diag(std::string(prefix) + "_CLOSE_DRAIN idle=" + (idle ? "1" : "timeout") + " sessions=" +
             std::to_string(sessions) + " ms=" + std::to_string(monotonicMs() - t0));
    }
    static constexpr int64_t kCloseDrainMarginMs = 100;
    // > 0 while a camera closes beside the paused lens in use (closeBesideLocked, the tele-first retire): the lens in
    // use must stay idle meanwhile (callbacks resubmitting it during the drain defeated it: review 2).
    int closingBeside = 0;
    // A RAW-less parked lens getting RAW back before its swap (unparkSwitchLocked; review 3: a capture started in that
    // wait was reset under it by the swap).
    bool unparkRearming = false;
    bool captureBlockedLocked() const { return closingBeside > 0 || unparkRearming || logicalCutActiveLocked(); }

    // Closes the parked lenses (closeBesideLocked); resume: the lens in use is not being retired. Every parked lens
    // stops streaming before any closes (a camera closing while another streamed crashed the 17U's provider).
    void dropParkedLocked(std::unique_lock<std::mutex>& lock, const char* reason, bool resume = false) {
        if (parked.empty()) return;
        const auto diagFn = [this](const std::string& line) { diag(line); };
        std::vector<std::unique_ptr<ParkedLens>> all = std::move(parked);
        parked.clear();
        std::stable_partition(all.begin(), all.end(), [](const auto& p) { return closesFirst(p->lens); });
        if (all.size() > 1)
            for (auto& p : all)
                if (p->session->hasSession()) (void)p->session->stopRepeating(diagFn);
        for (size_t i = 0; i < all.size(); ++i) {
            auto& p = all[i];
            // The parked lenses closing after this one drain with it (review 2: they were out of the list).
            std::vector<uint64_t> rest;
            for (size_t j = i + 1; j < all.size(); ++j)
                if (all[j]->session && all[j]->session->hasSession() && !all[j]->deviceFailed)
                    rest.push_back(all[j]->session->generation());
            diag(std::string("CAMERA_PARKED_DROP lens=") + p->lens + " reason=" + reason +
                 " generation=" + std::to_string(p->session->generation()));
            closeBesideLocked(lock, std::move(p->session), std::move(p->requests), "CAMERA_PARKED",
                              resume && i + 1 == all.size(), p->deviceFailed, rest);
        }
    }

    // A lens that ran beside one that closed is restarted (closed and opened again): resuming it crashed the 17U's
    // camera provider ~0.2 s later (CamX TrackerNode scene segmentation, Dec 15). `debug.rawr.close_resume 1` resumes.
    bool restartPending = false;
    // A failed prewarm's restart, put off while recording or shooting (prewarmLens); the tick runs it once idle.
    bool busyRestartPending = false;
    // The lens in use was paused beside a close and not resumed: its session is idle, so its close must run with the
    // lock let go (its onClosed takes the lock inside ACameraCaptureSession_close).
    bool pausedBeside = false;
    bool resumeAfterClose() const { return systemProperty("debug.rawr.close_resume") == "1"; }
    // A lens started beside the one in use (prewarm, swap) runs kParkedMinAgeMs before a restart closes it: the lens6
    // crashes were teles closed ~0.1 s after they started. The lock is let go meanwhile.
    void waitBesideMinAgeLocked(std::unique_lock<std::mutex>& lock) {
        const int64_t left = kParkedMinAgeMs - (monotonicMs() - lastParkedReadyMs);
        if (left > 0)
            captureChanged.wait_for(lock, std::chrono::milliseconds(left), [&] {
                return shutDown || !active || monotonicMs() - lastParkedReadyMs >= kParkedMinAgeMs;
            });
    }
    // waitBeside: only from callers that may let the lock go here (top-level setters, the tick, a prewarm).
    // rangeRestart: a restart for a frame-rate range (the loop's kind): prewarms then wait kParkedRestartCooldownMs.
    void restartCurrentLensLocked(std::unique_lock<std::mutex>& lock, const char* prefix, bool waitBeside = false,
                                  bool rangeRestart = false) {
        restartPending = false;
        if (!active || shutDown) return;
        if (waitBeside && !parked.empty()) {
            waitBesideMinAgeLocked(lock);
            restartPending = false;
            if (!active || shutDown) return;
            // A capture started while the lock was let go: the tick restarts once it is done (review 2).
            if (captureBusyLocked() || starting || standbySession || retiringSession) {
                fpsRestartPending = true;
                diag(std::string(prefix) + "_DEFERRED reason=busy_after_wait lens=" + lensId);
                return;
            }
        }
        if (rangeRestart && !parked.empty()) lastParkedRestartMs = monotonicMs();
        diag(std::string(prefix) + " lens=" + lensId);
        active = false;
        if (!retireSessionLocked(lock, std::chrono::seconds(3), prefix)) forceRetireSessionLocked(lock, prefix);
        teardownCameraResourcesLocked(lock);
        active = true;
        startLocked(lock);
    }

    // Settings > Capture > Lens switch (setLensSwitchMode); the debug props still override it.
    int lensSwitchMode() const {
        if (systemProperty("debug.rawr.overlap_switch") == "0") return 0;
        const int mode = gLensSwitchMode.load(std::memory_order_relaxed);
        if (mode >= 2 && systemProperty("debug.rawr.park_lens") == "0") return 1;
        return mode;
    }

    // The zoom nears another lens (the dial or the grip lever): bring it up beside the one in use, parked, so the
    // switch to it is only the swap. Same camera worker as setLens, so never during a switch.
    void prewarmLens(const std::string& asked) {
        const bool approach = !asked.empty() && asked[0] == '+';
        const std::string value = approach ? asked.substr(1) : asked;
        std::unique_lock<std::mutex> lock(mutex);
        if (grouped()) {
            // Camera 0 has every lens ready in its session; only its recording stage may be missing (review 10: the
            // start's prebuild runs before video processing exists after a cold start).
            const auto* g = deviceSession->groupLens(value);
            if (!g || !g->context || !callbacks.prepareParkedLens) return;
            const uint64_t generation = g->generation;
            const auto context = g->context;
            lock.unlock();
            callbacks.prepareParkedLens(generation, *context);
            return;
        }
        // The Lens switch setting lowered (Classic, or two lenses after all): the lenses over the new limit stop now,
        // not at the next switch. The lens in use restarts alone (a lens closing beside it crashed the provider).
        // Review 3: a lens that failed to go RAW-less is paused (failed) and no longer counts against the limit: counted,
        // it restarted the lens in use at every prewarm (each second) until the idle stop.
        size_t streamingParked = 0;
        for (const auto& p : parked) streamingParked += !p->failed;
        const size_t overLimit = lensSwitchMode() >= 2 ? streamingParked : parked.size();
        if (!parked.empty() && active && !starting && !shutDown && !cadencePolicy.recording() && !captureBusyLocked() &&
            overLimit > (lensSwitchMode() >= 2 ? maxParked() : 0)) {
            restartCurrentLensLocked(lock, "CAMERA_PARKED_MODE_TRIM", /*waitBeside=*/true);
            return;
        }
        if (value.empty()) return;  // only the trim (the Lens switch setting changed)
        // Rawr 17U fork (Dec 22, power): the app is idle (MainActivity, a minute without a touch or a zoom): the
        // parked lenses stop, through the restart a closing lens needs. Never while recording (a gap in the file).
        if (value != "-idle" && captureBusyLocked()) return;  // never opens a lens during a capture
        if (value != "-idle" && busyRestartPending) return;  // set-aside lenses close first (tickControls)
        if (value == "-idle") {
            if (!parked.empty() && active && !starting && !shutDown && !cadencePolicy.recording() &&
                !captureBusyLocked() && monotonicMs() - lastParkedReadyMs >= kParkedMinAgeMs)
                restartCurrentLensLocked(lock, "CAMERA_PARKED_IDLE");
            return;
        }
        if (lensSwitchMode() < 2 || value == lensId || !active || starting || shutDown) return;
        if (const ParkedLens* p = parkedLens(value); !p || p->failed) {
            if (!overlapLensSwitchLocked(lock, value, /*prewarmOnly=*/true, /*swapParked=*/approach)) {
                if (restartPending) {
                    // Audit 9: a prewarm that failed while recording or shooting does not restart the lens in use (a
                    // hole in the file, a lost photo) when it streams again: the lenses it paused are set aside
                    // (failed: never unparked, closed at the next restart).
                    // Review: its own flag (restartPending left set restarted the next switch mid-recording); the tick
                    // restarts once nothing is busy, and no lens opens meanwhile.
                    if ((cadencePolicy.recording() || captureBusyLocked()) && !pausedBeside &&
                        deviceSession->hasSession()) {
                        for (auto& p : parked) {
                            if (p->session && p->session->hasSession())
                                (void)p->session->stopRepeating([this](const std::string& l) { diag(l); });
                            p->failed = true;
                        }
                        restartPending = false;
                        busyRestartPending = true;
                        diag("CAMERA_PREWARM_RESTART_DEFERRED lens=" + value);
                    } else {
                        restartCurrentLensLocked(lock, "CAMERA_PREWARM_RESTART");
                    }
                }
                return;
            }
        }
        // Running beside the lens in use: what depends on its size is built ahead (once; asked again each time).
        const ParkedLens* p = parkedLens(value);
        if (!p || p->failed || !p->session || !callbacks.prepareParkedLens) return;
        const uint64_t generation = p->session->generation();
        const auto context = p->session->cameraContext();
        if (!context) return;
        lock.unlock();
        callbacks.prepareParkedLens(generation, *context);
    }

    void setLens(const std::string& value) {
        // Rawr 17U fork: the app holds the frames' digital zoom from the tap (RawPreviewCoordinator.selectLens) so the
        // old lens does not jump to the new one's zoom while it is still on screen; let go once this lens is in.
        // The tap this switch answers (a later one keeps the hold: DigitalZoom.h).
        const uint32_t tap = digitalZoomHoldTaps();
        struct ZoomHoldRelease {
            uint32_t tap;
            ~ZoomHoldRelease() { releaseDigitalZoomHold(tap); }
        } zoomHoldRelease{tap};
        std::unique_lock<std::mutex> lock(mutex);
        // One camera 0 switch at a time: the next waits for the one still waiting for its lens's first frame.
        captureChanged.wait(lock, [this] { return !logicalSwitching; });
        zoomHoldTap = tap;
        if (lensId == value) return;
        startLadder.resetGivenUp();
        clearSelectRetryLocked();
        lensSwitchStartMs = monotonicMs();
        lensSwitchClosedMs = lensSwitchOpenedMs = -1;
        lensSwitchFrom = lensId;

        const bool restart = active;
        if (!restart) {
            lensId = value;
            return;
        }
        if (grouped() ? logicalSwitchLocked(lock, value) : overlapLensSwitchLocked(lock, value)) return;
        if (lensId == value || !active || shutDown) return;

        // Reject any late result from the retiring lens while its session drains.
        active = false;
        // A session that won't close (after a device error) is force-retired, as
        // a stop does: aborting here dropped the switch and left the old session
        // holding the camera until the stall watchdog fired.
        if (!retireSessionLocked(lock, std::chrono::seconds(3), "CAMERA_LENS_SWITCH")) {
            diag("CAMERA_LENS_SWITCH_FORCED from=" + lensId + " to=" + value + " reason=session_close_timeout");
            forceRetireSessionLocked(lock, "CAMERA_LENS_SWITCH");
        } else if (keepDeviceAcrossLensSwitch() && preferredCameraId.empty()) {
            // Same logical camera -> keep the device open, rebuild only the session.
            const auto from = routeForLens(profile, lensId);
            const auto to = routeForLens(profile, value);
            if (from && to && !to->cameraId.empty() && from->cameraId == to->cameraId)
                deviceSession->keepDeviceForNextOpen(to->cameraId);
        }

        // Session is now closed or force-retired. It is safe to release the remaining
        // old-camera resources and create an independent vendor-session context.
        teardownCameraResourcesLocked(lock);
        lensSwitchClosedMs = monotonicMs();
        lensId = value;
        active = true;
        diag("CAMERA_LENS_SWITCH_RESTART lensId=" + lensId +
             " generation=" + std::to_string(deviceSession->generation()));
        startLocked(lock);
        lensSwitchOpenedMs = monotonicMs();
    }

    // Rawr 17U fork, lens switch while recording: each lens's RAW size, read once per profile from the camera
    // characteristics, so the app can tell at once whether a lens fills the recording (rawSizesMutex only).
    mutable std::mutex rawSizesMutex;
    std::map<std::string, std::pair<uint32_t, uint32_t>> rawSizes;
    std::string rawSizesKey;  // guarded by mutex
    std::optional<std::pair<uint32_t, uint32_t>> lensRawSize(const std::string& id) const {
        std::lock_guard<std::mutex> guard(rawSizesMutex);
        const auto it = rawSizes.find(id);
        if (it == rawSizes.end()) return std::nullopt;
        return it->second;
    }

    void publishProfileLocked() {
        setDigitalZoomActiveLens(lensId);  // stills take the lens in use's zoom (audit 11)
        const std::string sizesKey = profile.id + "#" + std::to_string(profile.lenses.size());
        if (sizesKey != rawSizesKey) {
            std::map<std::string, std::pair<uint32_t, uint32_t>> sizes;
            for (const auto& lens : profile.lenses)
                if (const auto size = deviceSession->negotiatedRawSize(lens)) sizes[lens.lensId] = *size;
            if (!sizes.empty()) rawSizesKey = sizesKey;  // none read (no camera manager yet): try again next time
            std::lock_guard<std::mutex> guard(rawSizesMutex);
            rawSizes = std::move(sizes);
        }
        control.capabilities.cameraProfileId = profile.id;
        control.capabilities.profileLenses.clear();
        for (const auto& lens : profile.lenses) {
            control.capabilities.profileLenses.push_back(
                {lens.lensId, lens.lensId, lens.cameraId, lens.physicalCameraId, lensOpticalGroup(lens)});
        }
    }

    // Replaces the lens profile. Restarts the camera only when the running
    // lens's route actually changed (or the lens is gone).
    // A profile the app sent could not be applied. The running profile stays; the reason goes to the log
    // and, through the control state, to the viewfinder, so the user is never left believing it took effect.
    void rejectProfile(const std::string& error) {
        std::lock_guard<std::mutex> lock(mutex);
        profileError = error.empty() ? "invalid lens profile" : error;
        diag("CAMERA_PROFILE_REJECTED error=" + profileError + " keeping=" + profile.id);
        CAME("CAMERA_PROFILE_REJECTED error=%s keeping=%s", profileError.c_str(), profile.id.c_str());
    }
    std::string profileError;  // guarded by mutex

    bool setProfile(CameraProfile next) {
        std::unique_lock<std::mutex> lock(mutex);
        if (!profileIdFromSetprop().empty()) {
            diag("CAMERA_PROFILE_USER_IGNORED reason=setprop_override profile=" + profile.id);
            return false;
        }
        const auto before = routeForLens(profile, lensId);
        // Camera 0's other lenses run the routes they started with (review 10): a changed one re-forms the group.
        std::vector<std::string> groupRoutesBefore;
        if (grouped())
            for (const auto& g : deviceSession->groupLenses()) {
                const auto route = routeForLens(profile, g.route.lensId);
                groupRoutesBefore.push_back(route ? describeRoute(*route) : std::string());
            }
        std::vector<std::string> parkedRoutesBefore;
        for (const auto& p : parked) {
            const auto route = routeForLens(profile, p->lens);
            parkedRoutesBefore.push_back(route ? describeRoute(*route) : std::string());
        }
        startLadder.resetGivenUp();
        profileError.clear();
        profile = std::move(next);
        publishProfileLocked();
        auto after = routeForLens(profile, lensId);
        if (!after && !profile.lenses.empty()) after = defaultLensRoute(profile);
        const bool routeChanged = !before || !after || describeRoute(*before) != describeRoute(*after);
        diag("CAMERA_PROFILE_APPLIED profile=" + profile.id + " lenses=" + std::to_string(profile.lenses.size()) +
             " lensId=" + lensId + " routeChanged=" + (routeChanged ? "true" : "false"));
        // One line per lens (logcat truncates long lines): enough to rebuild
        // the profile JSON from a diagnostics bundle or `adb logcat`.
        for (const auto& lens : profile.lenses) diag("CAMERA_PROFILE_LENS " + describeRoute(lens));
        if (!routeChanged && active && grouped()) {
            const auto& lenses = deviceSession->groupLenses();
            bool changed = lenses.size() != groupRoutesBefore.size();
            // Audit 12: a lens the edit made eligible (or took out) changes the group camera 0 would form now.
            if (!changed && activeRoute) {
                std::set<std::string> running, wanted;
                for (const auto& l : lenses) running.insert(l.route.lensId);
                if (const auto mainRoute = routeForLens(profile, lensId))
                    for (const auto& other : logicalGroupFor(*mainRoute)) wanted.insert(other.lensId);
                changed = running != wanted;
            }
            for (size_t i = 0; !changed && i < lenses.size(); ++i) {
                const auto route = routeForLens(profile, lenses[i].route.lensId);
                changed = !route || describeRoute(*route) != groupRoutesBefore[i] || !logicalLensEligible(*route);
            }
            if (changed) {
                restartCurrentLensLocked(lock, "CAMERA_LOGICAL_PROFILE_RESTART");
                return true;
            }
        }
        if (!routeChanged && active) {
            // Parked lenses run their old routes (keys, size): a changed one restarts without them.
            for (size_t i = 0; i < parked.size() && i < parkedRoutesBefore.size(); ++i) {
                const auto route = routeForLens(profile, parked[i]->lens);
                if (!route || describeRoute(*route) != parkedRoutesBefore[i]) {
                    restartCurrentLensLocked(lock, "CAMERA_PARKED_PROFILE_RESTART");
                    return true;
                }
            }
        }
        if (!routeChanged || !active || !preferredCameraId.empty()) return true;
        active = false;
        if (!retireSessionLocked(lock, std::chrono::seconds(3), "CAMERA_PROFILE_SWITCH")) {
            diag("CAMERA_PROFILE_SWITCH_FORCED reason=session_close_timeout");
            forceRetireSessionLocked(lock, "CAMERA_PROFILE_SWITCH");
        }
        teardownCameraResourcesLocked(lock);
        active = true;
        startLocked(lock);
        return true;
    }

    std::optional<LensRoute> selectedRouteLocked() const {
        auto route = !preferredCameraId.empty() ? std::optional<LensRoute>(routeForCameraId(profile, preferredCameraId))
                                                : routeForLens(profile, lensId);
        // `adb shell setprop debug.rawr.raw_format raw10|raw16` forces the
        // stream format (largest size) to exercise both ingress paths.
        const std::string forcedFormat = systemProperty("debug.rawr.raw_format");
        if (route && (forcedFormat == "raw10" || forcedFormat == "raw16")) {
            route->preferredStream = {
                forcedFormat == "raw10" ? geometry::RawPixelFormat::Raw10 : geometry::RawPixelFormat::Raw16, 0, 0};
        }
        return route;
    }

    // Long frames are capped by the handheld shutter limit and the manual
    // gain range; Camera2 AE's own frames may go further with digital gain.
    static constexpr int64_t kLongFrameMaxNs = 66'666'667;  // OIS keeps 1/15 s sharp
    static constexpr double kMinLongFrameGainEv = 0.5;
    // Most a long frame can gain over a frame at (exposure, reported ISO),
    // in EV; nullopt when unknown (no session, unknown ISO coordinate).
    std::optional<double> longFrameRoomEvLocked(int64_t exposureTimeNs, int32_t reportedSensitivity) const {
        if (!deviceSession->hasSession() || !control.capabilities.manualExposureSupported || exposureTimeNs <= 0 ||
            reportedSensitivity <= 0)
            return std::nullopt;
        double sensitivity = reportedSensitivity;
        if (const auto ratio = results.sensitivityReportedPerRequest(); ratio && *ratio > 0.0)
            sensitivity /= *ratio;
        else if (deviceSession->sensorModeOverridden())
            return std::nullopt;
        const auto& caps = control.capabilities;
        const int64_t timeMax = std::max(caps.exposureTimeMinNs, std::min(exposureTimeNs, caps.exposureTimeMaxNs));
        const int64_t longTimeMax = std::max(timeMax, std::min(kLongFrameMaxNs, caps.exposureTimeMaxNs));
        const double isoMax = std::max(caps.sensitivityMin, caps.sensitivityMax);
        return std::log2(double(longTimeMax) * isoMax / (double(exposureTimeNs) * sensitivity));
    }
    // Long exposure in flight: tag, length, CLOCK_MONOTONIC ms the press was
    // submitted (the ring runs from here; -1 = none).
    bool fullSizeMoreExposures = false;
    uint64_t fullSizeCaptureSerial = 0;
    int64_t fullSizeLastExposureTimestamp = 0;
    std::atomic<uint64_t> longExposureTag{0};
    std::atomic<int64_t> longExposureNs{0};
    std::atomic<int64_t> longExposureStartMs{-1};
    // MONOTONIC ms the press was submitted; the ring runs from here so the
    // user holds still through the sensor-switch queue, not just the exposure.
    std::atomic<int64_t> longExposureSubmitMs{-1};
    // Predicted hold (queue + exposure + readout) the ring fills over. The
    // started callback can arrive a full exposure late (HAL reports at
    // readout), so the total starts as queue-estimate + exposure + readout and
    // is corrected to the true total once the sensor timestamp is known. The
    // ring never jumps backwards: only the denominator changes.
    std::atomic<int64_t> longExposureTotalMs{0};
    // EMA of submit-to-exposure-start (sensor switch + preview drain, ~0.6 s
    // at 15 fps on V2562); seeds the predicted total for the next capture.
    std::atomic<int64_t> longExposureQueueEstMs{600};
    // Tagged frames still to come before the cue ends (a full-size burst has several).
    std::atomic<int32_t> longExposureFramesLeft{0};
    // A burst's frames go to the ZSL ring through the preview submit, which
    // drops hidden frames: only a single long frame freezes the viewfinder.
    std::atomic<bool> longExposureHidesPreview{true};
    // Frames the long exposure submitted: only the first start samples the queue.
    std::atomic<int32_t> longExposureCount{0};
    // The cue ends when the sensor is done with the last tagged frame, not at
    // its result: vivo's 200 MP main-camera result comes ~4 s after the
    // exposure (HAL processing), and the user need not hold still for that.
    std::atomic<int32_t> longExposureStartsLeft{0};
    std::atomic<int64_t> longExposureEndMs{-1};
    static constexpr int64_t kReadoutMarginMs = 150;  // after the last frame's exposure
    // EMA of the gap a burst leaves between one frame's exposure end and the
    // next one's start, measured from sensor timestamps: ~20 ms on the
    // viewfinder stream, 1-2 s between 200 MP stills. [0] viewfinder stream,
    // [1] capture stream (full size).
    std::array<std::atomic<int64_t>, 2> longExposureGapEstMs{150, 150};
    // Exposure start of the burst's previous frame (MONOTONIC ms; -1 none).
    std::atomic<int64_t> longExposureLastStartMs{-1};
    std::atomic<int32_t> longExposureGapSlot{0};
    int64_t burstGapEstMs(bool photoStream) const {
        return longExposureGapEstMs[photoStream ? 1 : 0].load(std::memory_order_relaxed);
    }
    std::atomic<int> lastLongExposureHonored{-1};  // -1 none yet, 0 shortened, 1 honored
    std::chrono::steady_clock::time_point longExposureSubmitted{};
    static int64_t monotonicMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
    // CLOCK_BOOTTIME (sensor/sensor-timestamp domain) for converting capture
    // timestamps to the MONOTONIC domain the UI renders.
    static int64_t bootMs() {
        struct timespec ts {};
        clock_gettime(CLOCK_BOOTTIME, &ts);
        return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
    }
    std::optional<NativeCameraController::LongExposure> deferredCaptureExposureLocked() const {
        if (!deviceSession->session() || !control.capabilities.manualExposureSupported) return std::nullopt;
        const auto& caps = control.capabilities;
        const int64_t shutter = std::clamp(control.requestedExposureTimeNs, caps.exposureTimeMinNs,
                                           std::max(caps.exposureTimeMinNs, caps.exposureTimeMaxNs));
        if (!deferredLongExposure(shutter)) return std::nullopt;
        const int32_t isoMin = std::max(1, caps.sensitivityMin);
        const int32_t isoMax = std::max(isoMin, caps.sensitivityMax);
        if (control.exposureMode == ExposureControlMode::Manual)
            return NativeCameraController::LongExposure{shutter,
                                                        std::clamp(control.requestedSensitivity, isoMin, isoMax)};
        // rawr S: the viewfinder runs the capped shutter at the solved
        // exposure; the capture keeps that exposure at the user's shutter.
        if (control.exposureMode == ExposureControlMode::ShutterPriority && control.rawrAeActive &&
            control.rawrAeExposureTimeNs > 0 && control.rawrAeSensitivity > 0) {
            const double product = double(control.rawrAeExposureTimeNs) * double(control.rawrAeSensitivity);
            const auto iso = int32_t(std::clamp<double>(std::llround(product / double(shutter)), isoMin, isoMax));
            return NativeCameraController::LongExposure{shutter, iso};
        }
        return std::nullopt;
    }
    std::optional<NativeCameraController::LongExposure> deferredCaptureExposure() const {
        std::lock_guard<std::mutex> lock(mutex);
        return deferredCaptureExposureLocked();
    }
    // Full-size stills of a capture-stream route at the viewfinder's exposure.
    bool captureFullSize(uint64_t requestId, uint32_t count, bool retainFocus, bool moreExposures) {
        std::unique_lock<std::mutex> lock(mutex);
        if (captureBlockedLocked()) return false;  // the lens in use stays idle while a camera closes beside it
        // Queue the whole burst as one sequence. Only an unrelated capture is
        // blocked while that sequence remains unresolved.
        if (requestId == 0 || count == 0 || count > capture::kMaxBurstFrames || fullSizeSequence.busy() || fullSizeSequence.failed() ||
            fullSizeRestorePending || fullSizeRestoreInProgress || !deviceSession->hasCaptureStream())
            return false;
        const auto generation = deviceSession->generation();
        if (!fullSizeSequence.begin(generation, requestId)) return false;
        fullSizeMoreExposures = moreExposures;
        ++fullSizeCaptureSerial;
        fullSizeLastExposureTimestamp = 0;
        longExposureEndMs.store(-1, std::memory_order_relaxed);
        preparingFocus = true;
        retainFullSizeFocus = retainFocus;
        const auto valid = [&] {
            return !fullSizeSequence.failed() && generation == deviceSession->generation() && active;
        };
        const auto abandon = [&] {
            // A photo session releases the lock while sessions close: a stop or restart may own this generation now.
            if (generation != deviceSession->generation() || !active) return false;
            fullSizeSequence.abandonPreparation();
            fullSizeMoreExposures = false;
            fullSizeLastExposureTimestamp = 0;
            if (deviceSession->viewfinderSessionDown()) {
                // Failing here, the tick tries again and restarts the device if that fails too.
                if (!restoreViewfinderSessionLocked(lock) && generation == deviceSession->generation() && active)
                    fullSizeRestorePending = true;
                if (generation != deviceSession->generation() || !active) return false;
            } else {
                restoreViewfinderLocked();
            }
            preparingFocus = false;
            fullSizeFocusDistance.reset();
            retainFullSizeFocus = false;
            captureChanged.notify_all();
            return false;
        };
        // Observe the existing preview AF. Shutter must not switch repeating
        // requests to MF, issue START/CANCEL, or refocus after the still.
        // Every request in the burst uses the same focus plan. Capture proceeds
        // without waiting for an AF scan or manual lens movement to settle.
        if (!valid()) return abandon();
        if (!fullSizeFocusDistance) {
            if (control.capabilities.manualFocusSupported) {
                if (control.focusMode == FocusControlMode::Manual)
                    fullSizeFocusDistance = requestedFocusDiopters(control);
                else if (control.appliedFocusDistance)
                    fullSizeFocusDistance = *control.appliedFocusDistance;
            }
        }
        // This copy belongs only to the still; preview controls remain untouched.
        auto stillControl = control;
        stillControl.viewfinderFocusHold.reset();  // the still uses its own focus plan
        stillControl.stillFocusDistance = fullSizeFocusDistance;
        diag("CAMERA_STILL_FOCUS tag=" + std::to_string(requestId) + " epoch=" + std::to_string(control.focusEpoch) +
             " mode=" + std::to_string(int(control.focusMode)) +
             " distance=" + std::to_string(fullSizeFocusDistance.value_or(0)) +
             " observed=" + std::to_string(control.appliedFocusDistance.value_or(-1)) +
             " timestampNs=" + std::to_string(control.focusTimestampNs) +
             " ageMs=" + std::to_string(monotonicMs() - control.focusObservedAtMs));
        preparingFocus = false;
        CameraRequestPipeline::BracketExposure e{};
        const auto pickExposure = [&] {
            CameraRequestPipeline::BracketExposure x{};
            // Past the viewfinder cap, the stills take the capture's own pair.
            if (const auto deferred = deferredCaptureExposureLocked()) {
                x = {deferred->exposureTimeNs, deferred->sensitivity};
            } else if (control.exposureMode == ExposureControlMode::Manual) {
                x = {control.requestedExposureTimeNs, control.requestedSensitivity};
            } else if (control.rawrAeActive && control.rawrAeExposureTimeNs > 0 && control.rawrAeSensitivity > 0) {
                x = {control.rawrAeExposureTimeNs, control.rawrAeSensitivity};
            } else if (control.appliedExposureTimeNs && control.appliedSensitivity) {
                x = {*control.appliedExposureTimeNs, *control.appliedSensitivity};
            }
            return x;
        };
        e = pickExposure();
        // Rawr 17U fork (Dec 18, vtele50: a photo taken right after switching to a 50 MP lens was dropped with
        // reason=no_exposure, silently): the new lens's viewfinder has not reported an exposure yet. Wait for it,
        // up to 2 s, instead of dropping the photo.
        if (e.exposureTimeNs <= 0 || e.sensitivity <= 0) {
            const int64_t waitFrom = monotonicMs();
            while ((e.exposureTimeNs <= 0 || e.sensitivity <= 0) && monotonicMs() - waitFrom < 2000) {
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                lock.lock();
                if (!valid()) return abandon();
                e = pickExposure();
            }
            diag("CAMERA_FULL_SIZE_WAIT_EXPOSURE tag=" + std::to_string(requestId) +
                 " waitedMs=" + std::to_string(monotonicMs() - waitFrom) +
                 " found=" + std::to_string(e.exposureTimeNs > 0 && e.sensitivity > 0 ? 1 : 0));
        }
        // With levels the viewfinder's black floor confirms, the still takes that checked frame's exposure. Unconfirmed
        // or mismatched levels never cancel the still: it goes out with the normal exposure and the log says so, since
        // a full-size frame with a doubtful exposure is still evidence and a cancelled one is none.
        if (deviceSession->cameraContext()->guardStillExposure && control.exposureMode != ExposureControlMode::Manual) {
            const auto checked = stillExposureGuard.checked(generation, monotonicMs());
            const auto measured = checked ? StillExposureGuard::requestExposure(*checked,
                results.sensitivityReportedPerRequest().value_or(1.0),
                control.exposureMode == ExposureControlMode::ShutterPriority ? control.requestedExposureTimeNs : 0,
                control.exposureMode == ExposureControlMode::IsoPriority ? control.requestedSensitivity : 0)
                                          : std::nullopt;
            if (measured) {
                e = {measured->exposureTimeNs, measured->sensitivity};
                diag("CAMERA_STILL_EXPOSURE_CHECK timestampNs=" + std::to_string(checked->timestampNs) + " levels=consistent");
            } else {
                diag("CAMERA_STILL_EXPOSURE_CHECK levels=unverified tag=" + std::to_string(requestId) +
                     " exposure=normal " + stillExposureGuard.describe(generation, monotonicMs()));
            }
        }
        if (e.exposureTimeNs <= 0 || e.sensitivity <= 0) {
            diag("CAMERA_FULL_SIZE_SUBMIT sent=0 reason=no_exposure tag=" + std::to_string(requestId));
            return abandon();
        }
        // The HAL keeps its last full-size/binned choice until a decision frame
        // (see CameraDeviceSession::repeatFullSizeDecision): repeat it until
        // one is in, then nothing repeats until the stills are in. A missing
        // result still takes the still: a binned answer is caught when the
        // frame comes in.
        const bool photoSession = deviceSession->separatePhotoSession();
        if (!photoSession && deviceSession->hasFullSizeDecision()) {
            fullSizeDecision = FullSizeDecision::Waiting;
            const bool decisionSent = deviceSession->repeatFullSizeDecision(
                *requests, control, metadata::kFullSizeDecisionRequestId,
                [this](const std::string& line) { diag(line); });
            fullSizeDecisionRepeating = decisionSent;
            const bool answered =
                decisionSent && captureChanged.wait_for(lock, std::chrono::milliseconds(2000), [&] {
                    return !valid() || fullSizeDecision != FullSizeDecision::Waiting;
                });
            diag("CAMERA_FULL_SIZE_DECISION tag=" + std::to_string(requestId) +
                 " sent=" + std::to_string(decisionSent ? 1 : 0) +
                 " result=" + (fullSizeDecision == FullSizeDecision::Seen     ? "seen"
                               : fullSizeDecision == FullSizeDecision::Failed ? "failed"
                               : answered                                     ? "invalid"
                                                                              : "timeout"));
            fullSizeDecision = FullSizeDecision::None;
            if (!valid()) return abandon();
            if (fullSizeDecisionRepeating) (void)deviceSession->stopRepeating([this](const std::string& line) { diag(line); });
        }
        if (!photoSession && deviceSession->stopViewfinderForPhotos() && !fullSizeDecisionRepeating) {
            if (!deviceSession->stopRepeating([this](const std::string& line) { diag(line); })) return abandon();
            fullSizeDecisionRepeating = true;  // Existing completion/abandon path restores the viewfinder.
        }
        const std::vector<CameraRequestPipeline::BracketExposure> exposures(count, e);
        // The ring runs from the press over queue + exposure + readout: the
        // started callback can arrive a full exposure late, so waiting for it
        // would show a spinner through the whole exposure and flash the ring.
        const int64_t submitMs = monotonicMs();
        longExposureTag.store(requestId, std::memory_order_relaxed);
        longExposureNs.store(e.exposureTimeNs, std::memory_order_relaxed);
        longExposureFramesLeft.store(int32_t(count), std::memory_order_relaxed);
        longExposureStartsLeft.store(int32_t(count), std::memory_order_relaxed);
        longExposureCount.store(int32_t(count), std::memory_order_relaxed);
        longExposureLastStartMs.store(-1, std::memory_order_relaxed);
        longExposureHidesPreview.store(true, std::memory_order_relaxed);
        longExposureGapSlot.store(1, std::memory_order_relaxed);
        longExposureEndMs.store(-1, std::memory_order_relaxed);
        longExposureSubmitMs.store(submitMs, std::memory_order_relaxed);
        longExposureStartMs.store(submitMs, std::memory_order_relaxed);
        longExposureTotalMs.store(
            longExposureQueueEstMs.load(std::memory_order_relaxed) + int64_t(count) * (e.exposureTimeNs / 1000000) +
                int64_t(count - 1) * burstGapEstMs(true) + kReadoutMarginMs,
            std::memory_order_relaxed);
        longExposureSubmitted = std::chrono::steady_clock::now();
        // The still queues behind the in-flight preview requests (~0.6 s at
        // 15 fps on V2562). abortCaptures would skip them, but the camera then
        // hands out new buffers, which the RAW import and descriptor caches
        // can't absorb shot after shot.
        const bool sent =
            photoSession ? deviceSession->captureFullSizeInPhotoSession(lock, *requests, stillControl, exposures, requestId,
                                                                       [this](const std::string& line) { diag(line); })
                         : deviceSession->captureFullSize(*requests, stillControl, exposures, requestId,
                                                         [this](const std::string& line) { diag(line); });
        if (photoSession && !valid()) {
            // The lock was released while the viewfinder session closed; a stop or failure owns the state now.
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            return false;
        }
        if (!sent) {
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            abandon();
        } else {
            fullSizeSequence.submitted(requests->lastCaptureSequence(), monotonicMs(), e.exposureTimeNs, count);
        }
        diag("CAMERA_FULL_SIZE_SUBMIT sent=" + std::to_string(sent ? 1 : 0) + " tag=" + std::to_string(requestId) +
             " count=" + std::to_string(count) + " exposureNs=" + std::to_string(e.exposureTimeNs) +
             " iso=" + std::to_string(e.sensitivity));
        return sent;
    }
    bool waitFullSizeIdle(int64_t timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex);
        return captureChanged.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
            return (!fullSizeSequence.busy() && !fullSizeRestorePending && !fullSizeRestoreInProgress) ||
                   fullSizeSequence.failed();
        }) && !fullSizeSequence.failed();
    }
    bool fullSizeSequenceRunning() const {
        std::lock_guard<std::mutex> lock(mutex);
        return fullSizeSequence.busy() && !fullSizeSequence.failed();
    }
    bool hasFullSizeCapture() const {
        std::lock_guard<std::mutex> lock(mutex);
        return deviceSession->hasCaptureStream();
    }

    bool captureLongExposure(uint64_t requestId, NativeCameraController::LongExposure* submitted, uint32_t count) {
        std::lock_guard<std::mutex> lock(mutex);
        if (captureBlockedLocked()) return false;  // the lens in use stays idle while a camera closes beside it
        const auto pair = deferredCaptureExposureLocked();
        if (!pair || requestId == 0 || count == 0 || count > capture::kMaxBurstFrames || !deviceSession->request())
            return false;
        longExposureTag.store(requestId, std::memory_order_relaxed);
        longExposureNs.store(pair->exposureTimeNs, std::memory_order_relaxed);
        longExposureFramesLeft.store(int32_t(count), std::memory_order_relaxed);
        longExposureStartsLeft.store(int32_t(count), std::memory_order_relaxed);
        longExposureCount.store(int32_t(count), std::memory_order_relaxed);
        longExposureLastStartMs.store(-1, std::memory_order_relaxed);
        longExposureHidesPreview.store(count == 1, std::memory_order_relaxed);
        longExposureGapSlot.store(0, std::memory_order_relaxed);
        longExposureEndMs.store(-1, std::memory_order_relaxed);
        // Ring runs from the press (see captureFullSize): the started callback
        // can arrive a full exposure late.
        const int64_t submitMs = monotonicMs();
        longExposureSubmitMs.store(submitMs, std::memory_order_relaxed);
        longExposureStartMs.store(submitMs, std::memory_order_relaxed);
        longExposureTotalMs.store(
            longExposureQueueEstMs.load(std::memory_order_relaxed) +
                int64_t(count) * (pair->exposureTimeNs / 1000000) + int64_t(count - 1) * burstGapEstMs(false) +
                kReadoutMarginMs,
            std::memory_order_relaxed);
        longExposureSubmitted = std::chrono::steady_clock::now();
        const std::vector<CameraRequestPipeline::BracketExposure> exposures(
            count, CameraRequestPipeline::BracketExposure{pair->exposureTimeNs, pair->sensitivity});
        const bool sent = requests->captureBracket(deviceSession->session(), deviceSession->request(), control, exposures, requestId);
        diag("CAMERA_LONG_EXPOSURE_SUBMIT sent=" + std::to_string(sent ? 1 : 0) + " tag=" + std::to_string(requestId) +
             " count=" + std::to_string(count) +
             " exposureNs=" + std::to_string(pair->exposureTimeNs) + " iso=" + std::to_string(pair->sensitivity) +
             " advertisedMaxNs=" + std::to_string(control.capabilities.advertisedExposureTimeMaxNs));
        if (!sent) {
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            return false;
        }
        if (submitted) *submitted = *pair;
        return true;
    }
    // From apos-fandango's rawr-xiaomi14u (Night): stop early. Drops the long frames still exposing / queued and restarts the viewfinder.
    bool abortLongExposure() {
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t tag = longExposureTag.load(std::memory_order_relaxed);
        if (tag == 0 || !deviceSession->session()) return false;
        const int status = deviceSession->session()->abortCaptures();
        longExposureTag.store(0, std::memory_order_relaxed);
        longExposureFramesLeft.store(0, std::memory_order_relaxed);
        longExposureStartMs.store(-1, std::memory_order_relaxed);
        longExposureSubmitMs.store(-1, std::memory_order_relaxed);
        const bool resumed = submitRepeatingLocked();
        diag("CAMERA_LONG_EXPOSURE_ABORT tag=" + std::to_string(tag) + " status=" + std::to_string(status) +
             " repeating=" + std::to_string(resumed ? 1 : 0));
        return status == 0;
    }
    // ---- Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5) ----
    uint8_t flashModeWanted = 0;
    // The photo is the frame the flash lit (Dec 5 test: the tagged frame was often not the lit one). From the still's
    // submit until [flashFrameDeadline], the first result with FLASH_STATE fired / partial takes the photo's tag, and
    // the tagged frame itself, if unlit, loses it; past the deadline the tagged frame stands.
    std::atomic<uint64_t> flashFrameTag{0};
    std::chrono::steady_clock::time_point flashFrameDeadline{};
    void armFlashFrameLocked(uint64_t tag, int64_t exposureNs) {
        flashFrameDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500 + exposureNs / 1'000'000);
        flashFrameTag.store(tag, std::memory_order_relaxed);
    }
    std::atomic<int32_t> lastAeState{-1};
    // The tag of a flash burst under way: every frame of it logs its flash state (is the flash lit across the burst?).
    std::atomic<uint64_t> flashBurstTag{0};
    void setFlashMode(int mode) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto m = uint8_t(std::clamp(mode, 0, 3));
        if (m == flashModeWanted) return;
        flashModeWanted = m;
        diag("CAMERA_FLASH_MODE mode=" + std::to_string(m) + " available=" +
             std::to_string(deviceSession->cameraContext() ? int(deviceSession->cameraContext()->flashInfoAvailable) : -1));
        submitRepeatingLocked();
    }
    // A flash still is under way: from the precapture until the lit frame has arrived (or the wait gave up).
    bool flashHoldsTapLocked() const {
        return control.flashSequence || flashFrameTag.load(std::memory_order_relaxed) != 0;
    }
    // A still will fire the flash (auto / on, on a lens with one, outside video).
    bool flashStillArmed() const {
        std::lock_guard<std::mutex> lock(mutex);
        return (control.flashMode == 1 || control.flashMode == 2) && !control.videoMode && deviceSession->session() != nullptr;
    }
    // The flash still, tagged requestId. M: one AE-off frame at the user's shutter / ISO with FLASH_MODE_SINGLE (full
    // power). Otherwise the camera's AE flash: a precapture trigger (the pre-flash meters), wait for AE to settle
    // (up to 1.5 s), then a still-intent copy of the repeating request; the camera sets the exposure and fires.
    // Runs on the capture worker; the lock is not held across the wait.
    bool captureFlash(uint64_t requestId, uint32_t count) {
        count = std::clamp<uint32_t>(count, 1u, 30u);
        bool manual = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // Checked in the scope that submits (review 3: a close starting between two scopes went unseen).
            if (captureBlockedLocked() || !deviceSession->session() || !deviceSession->request() || requestId == 0)
                return false;
            manual = control.exposureMode == ExposureControlMode::Manual;
            if (manual) {
                const auto& caps = control.capabilities;
                const int64_t shutter = std::clamp(control.requestedExposureTimeNs, caps.exposureTimeMinNs,
                                                   std::max(caps.exposureTimeMinNs, caps.exposureTimeMaxNs));
                const int32_t isoMin = std::max(1, caps.sensitivityMin);
                const int32_t iso = std::clamp(control.requestedSensitivity, isoMin, std::max(isoMin, caps.sensitivityMax));
                const std::vector<CameraRequestPipeline::BracketExposure> exposures(count, {shutter, iso});
                const bool sent = requests->captureBracket(deviceSession->session(), deviceSession->request(), control,
                    exposures, requestId, [](CameraRequest* r) {
                        const uint8_t single = ACAMERA_FLASH_MODE_SINGLE;
                        const uint8_t intent = ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
                        (void)r->setU8(ACAMERA_CONTROL_CAPTURE_INTENT, 1, &intent);
                        return r->setU8(ACAMERA_FLASH_MODE, 1, &single) == ACAMERA_OK;
                    });
                if (count > 1) flashBurstTag.store(requestId, std::memory_order_relaxed);
                else if (sent) armFlashFrameLocked(requestId, shutter);
                diag("CAMERA_FLASH_STILL manual=1 sent=" + std::to_string(sent ? 1 : 0) + " tag=" +
                     std::to_string(requestId) + " shutterNs=" + std::to_string(shutter) + " iso=" + std::to_string(iso));
                return sent;
            }
            // The camera's flash AE on the repeating request for this press only (restored after the still).
            control.flashSequence = true;
            submitRepeatingLocked();
            lastAeState.store(-2, std::memory_order_relaxed);
            const bool trig = requests->captureOneShot(deviceSession->session(), deviceSession->request(), control, 0,
                [](CameraRequest* r) {
                    const uint8_t start = ACAMERA_CONTROL_AE_PRECAPTURE_TRIGGER_START;
                    return r->setU8(ACAMERA_CONTROL_AE_PRECAPTURE_TRIGGER, 1, &start) == ACAMERA_OK;
                }, "flash_precapture");
            if (!trig) diag("CAMERA_FLASH_PRECAPTURE_FAILED tag=" + std::to_string(requestId));
        }
        // AE through its precapture (the pre-flash): PRECAPTURE, then CONVERGED / FLASH_REQUIRED. Dec 5 log: AE sat at
        // FLASH_REQUIRED before the pre-flash, the old 0.4 s shortcut sent the still mid-pre-flash and a pre-flash frame
        // (ambient exposure, LED on) became the photo, overexposed. Now: wait to see PRECAPTURE and its end; without
        // PRECAPTURE by 1.2 s, go anyway; at most 2.5 s.
        const auto start = std::chrono::steady_clock::now();
        bool sawPrecapture = false;
        int32_t state = -1;
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2500)) {
            state = lastAeState.load(std::memory_order_relaxed);
            if (state == ACAMERA_CONTROL_AE_STATE_PRECAPTURE) sawPrecapture = true;
            const bool settled = state == ACAMERA_CONTROL_AE_STATE_CONVERGED ||
                                 state == ACAMERA_CONTROL_AE_STATE_FLASH_REQUIRED ||
                                 state == ACAMERA_CONTROL_AE_STATE_LOCKED;
            if (settled && (sawPrecapture || std::chrono::steady_clock::now() - start > std::chrono::milliseconds(1200)))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        std::lock_guard<std::mutex> lock(mutex);
        if (captureBlockedLocked() || !deviceSession->session() || !deviceSession->request()) {
            control.flashSequence = false;
            (void)submitRepeatingLocked();  // the flash AE off the repeating request again (refused while closing)
            return false;
        }
        // A merged burst keeps the camera's flash exposure but caps the frame time through the frame rate range: its
        // own pick for a far scene is a slow shutter (handshake blur), and the merge cleans the noise. Ed's #202 asks
        // 60 fps (1/60 s); Rawr 17U fork: on the 17 Ultra a 60 fps request moves the main sensor to its 4096x2560
        // 60 fps mode, so the 4096x3072 frames came with their last 512 rows empty (a black band on the merged photo).
        // 30 fps keeps the viewfinder's sensor mode (frame time capped at 1/30 s).
        const bool fastBurst = count > 1;
        // Rawr 17U fork (Dec 23): never beside other cameras (a range change on the lens in use beside them crashed the
        // provider): the burst then keeps the repeating request's range.
        const bool besideOthers = !parked.empty() || standbySession != nullptr || retiringSession != nullptr;
        const auto stillIntent = [fastBurst, besideOthers](CameraRequest* r) {
            const uint8_t intent = ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
            if (fastBurst && !besideOthers) {
                const int32_t fps[2] = {30, 30};
                (void)r->setI32(ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, fps);
            }
            return r->setU8(ACAMERA_CONTROL_CAPTURE_INTENT, 1, &intent) == ACAMERA_OK;
        };
        if (count > 1) flashBurstTag.store(requestId, std::memory_order_relaxed);
        const bool sent = count > 1
            ? requests->captureOneShotBurst(deviceSession->session(), deviceSession->request(), control, requestId, count,
                                           stillIntent, "flash_burst")
            : requests->captureOneShot(deviceSession->session(), deviceSession->request(), control, requestId,
                                      stillIntent, "flash_still");
        // The still is queued (it carries its own flash AE mode); release the tap regions.
        control.flashSequence = false;
        submitRepeatingLocked();
        // Flash Auto with AE settled on CONVERGED (not FLASH_REQUIRED): the scene is bright enough, the flash will not
        // fire, so the tagged frame is the photo; waiting for a lit frame would only delay it.
        const bool flashSkipped = control.flashMode == 1 && state == ACAMERA_CONTROL_AE_STATE_CONVERGED;
        if (sent && count == 1 && !flashSkipped) armFlashFrameLocked(requestId, 0);
        diag("CAMERA_FLASH_STILL manual=0 sent=" + std::to_string(sent ? 1 : 0) + " tag=" + std::to_string(requestId) +
             " mode=" + std::to_string(int(control.flashMode)) + " aeState=" + std::to_string(state) + " flashSkipped=" + std::to_string(flashSkipped ? 1 : 0) +
             " sawPrecapture=" + std::to_string(sawPrecapture ? 1 : 0) + " waitedMs=" + std::to_string(waitedMs));
        return sent;
    }
    bool captureRextureLongFrames(uint64_t requestId, const metadata::FrameMetadataSnapshot& base, uint32_t count) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto& context = deviceSession->cameraContext();
        const auto& caps = control.capabilities;
        if (captureBlockedLocked() || !requestId || count == 0u || count > capture::multiframe::kMaxRextureLongFrames ||
            !active || control.videoMode || !deviceSession->session() || !deviceSession->request() ||
            deviceSession->hasCaptureStream() || !caps.manualExposureSupported || !context || !base.cameraContext ||
            context->cameraContextGeneration != base.cameraContext->cameraContextGeneration ||
            base.exposureTimeNs <= 0 || base.sensitivity <= 0)
            return false;
        const auto ceiling = std::min(kLongFrameMaxNs, caps.exposureTimeMaxNs);
        const double target = std::min(double(ceiling), 4.0 * double(base.exposureTimeNs));
        if (target < double(caps.exposureTimeMinNs) ||
            target < capture::multiframe::kRextureLongFrameMinRatio * double(base.exposureTimeNs))
            return false;

        auto requestIso = base.aeMode == ACAMERA_CONTROL_AE_MODE_OFF ? base.requestedSensitivity : std::nullopt;
        if (!requestIso) {
            const auto ratio = results.sensitivityReportedPerRequest();
            if (!ratio && deviceSession->sensorModeOverridden()) return false;
            const double iso = double(base.sensitivity) / ratio.value_or(1.0);
            if (!std::isfinite(iso) || iso < 1.0 || iso > double(caps.sensitivityMax) + 0.5) return false;
            requestIso = static_cast<int32_t>(std::lround(iso));
        }
        if (*requestIso < caps.sensitivityMin || *requestIso > caps.sensitivityMax) return false;
        const int64_t shutter = static_cast<int64_t>(target);
        const std::vector<CameraRequestPipeline::BracketExposure> exposures(count, {shutter, *requestIso});
        const bool sent = requests->captureBracket(deviceSession->session(), deviceSession->request(), control, exposures, requestId);
        diag("CAMERA_REXTURE_LONG_FRAME sent=" + std::to_string(sent ? 1 : 0) + " tag=" + std::to_string(requestId) +
             " count=" + std::to_string(count) + " exposureNs=" + std::to_string(shutter) + " iso=" + std::to_string(*requestIso));
        return sent;
    }
    std::optional<double> longFrameRoomEv() const {
        std::lock_guard<std::mutex> lock(mutex);
        if (!control.appliedExposureTimeNs || !control.appliedSensitivity) return std::nullopt;
        return longFrameRoomEvLocked(*control.appliedExposureTimeNs, *control.appliedSensitivity);
    }

    bool captureExposureBracket(uint64_t requestId, int64_t baseExposureTimeNs, int32_t baseReportedSensitivity,
                                const std::vector<float>& evOffsets) {
        std::lock_guard<std::mutex> lock(mutex);
        if (captureBlockedLocked()) {
            diag(std::string("CAMERA_BRACKET_REJECTED reason=") + (closingBeside > 0 ? "closing_beside" : "unpark_rearm"));
            return false;
        }
        if (!deviceSession->hasSession() || !deviceSession->request() || !control.capabilities.manualExposureSupported ||
            baseExposureTimeNs <= 0 || baseReportedSensitivity <= 0 || evOffsets.empty()) {
            diag("CAMERA_BRACKET_REJECTED session=" + std::to_string(deviceSession->hasSession() ? 1 : 0) +
                 " manual=" + std::to_string(control.capabilities.manualExposureSupported ? 1 : 0));
            return false;
        }
        // CaptureResult ISO -> request coordinate (a vendor sensor mode may
        // report a different scale, e.g. DCG; same conversion as the M/I seed).
        int32_t sensitivity = baseReportedSensitivity;
        if (const auto ratio = results.sensitivityReportedPerRequest(); ratio && *ratio > 0.0) {
            sensitivity = static_cast<int32_t>(std::llround(baseReportedSensitivity / *ratio));
        } else if (deviceSession->sensorModeOverridden()) {
            diag("CAMERA_BRACKET_REJECTED reportedPerRequest=unavailable sensorModeKeys=on");
            return false;
        }
        const auto& caps = control.capabilities;
        const int32_t isoMin = caps.sensitivityMin, isoMax = std::max(caps.sensitivityMin, caps.sensitivityMax);
        const int64_t timeMin = caps.exposureTimeMinNs;
        // Never longer than the preview frame (motion blur, capture time).
        const int64_t timeMax = std::max(timeMin, std::min(baseExposureTimeNs, caps.exposureTimeMaxNs));
        // Long frames may exceed it, up to a handheld limit.
        const int64_t longTimeMax = std::max(timeMax, std::min(kLongFrameMaxNs, caps.exposureTimeMaxNs));
        std::vector<CameraRequestPipeline::BracketExposure> exposures;
        // Long frames the shutter/gain limits leave nearly as dark as the
        // burst add little shadow signal but still cost the user a 15 fps
        // hold: skip them (the merge stays a uniform burst merge). The shutter
        // usually checks first (longFrameRoomEv) and freezes a longer burst.
        double bestLongEv = 0.0;
        bool anyLong = false;
        for (const float ev : evOffsets) {
            if (ev > 0.0f) {
                // Longer shutter first at the reference gain (more light, not
                // more gain), then gain for what the handheld limit leaves.
                const double target = double(baseExposureTimeNs) * double(sensitivity) * std::exp2(ev);
                const int32_t baseIso = std::clamp(sensitivity, isoMin, isoMax);
                const int64_t time =
                    std::clamp<int64_t>(std::llround(target / double(baseIso)), timeMin, longTimeMax);
                const auto iso = static_cast<int32_t>(
                    std::clamp<double>(std::round(target / double(time)), double(isoMin), double(isoMax)));
                exposures.push_back({time, iso});
                anyLong = true;
                bestLongEv = std::max(bestLongEv, std::log2(double(time) * double(iso) /
                                                            (double(baseExposureTimeNs) * double(sensitivity))));
                continue;
            }
            // Lower gain first, down to base ISO: at high ISO highlights clip
            // in the gain stage, so the same shutter at lower gain keeps all
            // the light and only adds headroom. A shorter shutter takes the
            // rest. The preview ISO may exceed the manual maximum (AE digital
            // gain), so the product, not the ISO, is matched.
            const double target = double(baseExposureTimeNs) * double(sensitivity) * std::exp2(ev);
            const auto iso = static_cast<int32_t>(std::clamp<double>(
                std::round(target / double(timeMax)), double(isoMin), double(isoMax)));
            const int64_t time = std::clamp<int64_t>(std::llround(target / double(iso)), timeMin, timeMax);
            exposures.push_back({time, iso});
        }
        if (anyLong && bestLongEv < kMinLongFrameGainEv) {
            char gain[16];
            std::snprintf(gain, sizeof(gain), "%.2f", bestLongEv);
            diag(std::string("CAMERA_BRACKET_SKIPPED longEv=") + gain + " limit=exposure");
            return false;
        }
        return requests->captureBracket(deviceSession->session(), deviceSession->request(), control, exposures, requestId);
    }

    // Calibration is part of lens startup, before any preview is published.
    SensitivityProbeStartup sensitivityStartup;
    bool sensitivityCalibrationWanted = false;
    // Reported/requested ISO ratios already measured, per camera, lens,
    // profile and the exact session keys applied: the ratio belongs to the
    // sensor mode those keys select, so editing a key value re-probes. A
    // device constant otherwise: later sessions skip the probe.
    std::map<std::string, double> sensitivityRatioCache;
    std::string sensitivityCacheKeyLocked() const {
        const auto& context = deviceSession->cameraContext();
        if (!context || !deviceSession->sensorModeOverridden()) return {};
        std::string key = context->cameraId + "/" + context->lensId + "/" + profile.id;
        // Older LOFIC entries can contain the base-ISO clamp as a learned sensitivity ratio.
        if (context->rawPacked14) key += "/lofic-iso-v2";
        if (const auto route = selectedRouteLocked()) {
            std::ostringstream keys;
            keys.precision(17);
            for (const auto& setting : route->vendorKeys) {
                if (!setting.enabled || !keyAppliesIn(setting.scope, CameraKeySetting::Scope::Session)) continue;
                keys << '|' << setting.tag << '=';
                for (std::size_t i = 0; i < setting.values.size(); ++i) keys << (i ? "," : "") << setting.values[i];
            }
            key += keys.str();
        }
        return key;
    }
    // Saved across launches so the probe runs once per camera, ever.
    std::string sensitivityStorePath;
    void loadSensitivityStoreLocked() {
        std::ifstream in(sensitivityStorePath);
        std::string key;
        double ratio = 0.0;
        while (in >> std::quoted(key) >> ratio)
            if (std::isfinite(ratio) && ratio > 0.0) sensitivityRatioCache[key] = ratio;
    }
    void loadLadderStoreLocked() {
        std::ifstream in(ladderStorePath);
        std::string key;
        while (in >> std::quoted(key))
            if (!key.empty()) startLadder.restoreRawOnly(key);
        ladderStoreSaved = startLadder.rememberedRawOnly();
        if (!ladderStoreSaved.empty())
            diag("CAMERA_START_LADDER_RESTORED rawOnlyLenses=" + std::to_string(ladderStoreSaved.size()));
    }
    void syncLadderStoreLocked() {
        if (ladderStorePath.empty()) return;
        auto remembered = startLadder.rememberedRawOnly();
        if (remembered == ladderStoreSaved) return;
        const std::string temp = ladderStorePath + ".tmp";
        {
            std::ofstream out(temp, std::ios::trunc);
            for (const auto& key : remembered) out << std::quoted(key) << '\n';
            if (!out) return;
        }
        if (std::rename(temp.c_str(), ladderStorePath.c_str()) != 0) return;
        ladderStoreSaved = std::move(remembered);
        diag("CAMERA_START_LADDER_STORED rawOnlyLenses=" + std::to_string(ladderStoreSaved.size()));
    }
    void saveSensitivityStoreLocked() const {
        if (sensitivityStorePath.empty()) return;
        const std::string temp = sensitivityStorePath + ".tmp";
        {
            std::ofstream out(temp, std::ios::trunc);
            out.precision(9);
            for (const auto& [key, ratio] : sensitivityRatioCache) out << std::quoted(key) << ' ' << ratio << '\n';
            if (!out) return;
        }
        std::rename(temp.c_str(), sensitivityStorePath.c_str());
    }
    // Seeds this session from the cache, or records a fresh measurement.
    void syncSensitivityCacheLocked() {
        const std::string key = sensitivityCacheKeyLocked();
        if (key.empty()) return;
        if (const auto measured = results.sensitivityReportedPerRequest()) {
            auto& cached = sensitivityRatioCache[key];
            if (std::abs(cached - *measured) > 1e-6) {
                cached = *measured;
                saveSensitivityStoreLocked();
            }
        } else if (const auto it = sensitivityRatioCache.find(key); it != sensitivityRatioCache.end()) {
            results.seedSensitivityRatio(it->second);
            diag("CAMERA_SENSITIVITY_RATIO_CACHED ratio=" + std::to_string(it->second));
        }
    }
    bool sensitivityProbeEligibleLocked() const {
        // rawr AE needs the coordinate too: it refuses to run without it.
        return rawrAeConfig.enabled && deviceSession->sensorModeOverridden() &&
               control.capabilities.manualExposureSupported && !control.videoMode && control.recordingFps <= 0;
    }
    bool probeSensitivityCoordinateLocked() {
        if (!control.appliedExposureTimeNs || *control.appliedExposureTimeNs <= 0) return false;
        const int64_t exposure =
            std::clamp(*control.appliedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                       std::max(control.capabilities.exposureTimeMinNs, control.capabilities.exposureTimeMaxNs));
        const auto& caps = control.capabilities;
        // Geometric midpoint avoids the manual endpoints that can be clamped.
        // The 17 Ultra advertises 12750, but LOFIC accepts only 50..797. Its
        // old probe asked for 798 and could never calibrate a fresh session.
        const auto& context = deviceSession->cameraContext();
        const int32_t probeMax = context && context->rawPacked14 ? caps.sensitivityMax : caps.advertisedSensitivityMax;
        const int32_t probeIso = static_cast<int32_t>(std::llround(
            std::sqrt(double(std::max(1, caps.sensitivityMin)) * double(std::max(1, probeMax)))));
        const bool sent = requests->captureBracket(deviceSession->session(), deviceSession->request(), control,
                                                  {{exposure, probeIso}}, metadata::kSensitivityProbeRequestId);
        diag(std::string("CAMERA_SENSITIVITY_PROBE sent=") + (sent ? "1" : "0") + " exposureNs=" +
             std::to_string(exposure) + " iso=" + std::to_string(probeIso));
        return sent;
    }

    void restartForSensitivityCalibrationLocked(std::unique_lock<std::mutex>& lock) {
        syncSensitivityCacheLocked();
        if (!active || starting || !sensitivityStartup.finished() || !sensitivityProbeEligibleLocked() ||
            results.sensitivityReportedPerRequest()) return;
        // Enabling bracket mode after preview appeared must use a new startup,
        // never insert a calibration flash into the running viewfinder.
        active = false;
        if (!retireSessionLocked(lock, kStopRetireTimeout, "CAMERA_CALIBRATION_RESTART")) {
            forceRetireSessionLocked(lock, "CAMERA_CALIBRATION_RESTART");
        }
        teardownCameraResourcesLocked(lock);
        active = true;
        startLocked(lock);
    }

    bool submitRepeatingLocked() {
        // Rawr 17U fork (Dec 23, audit 10): during the camera 0 cut nothing but the cut request goes out (the lens in
        // use's controls on a request that streams the incoming lens would be the flash the cut removes). The swap's
        // own submit follows (closingBeside's precedent: refused, deferred).
        if (logicalCutActiveLocked()) {
            logicalCut.deferredSubmit = true;
            return false;
        }
        if (fullSizeSequence.failed() || (fullSizeSequence.busy() && !preparingFocus)) return false;
        if (deviceSession->viewfinderSessionDown()) return false;
        if (closingBeside > 0) return false;  // resumed (or restarted) once the close is done
        publishHeadroomLocked();
        // Flash (from apos-fandango's rawr-xiaomi14u): the wanted mode rides every repeating request (kept across sessions; no flash, none).
        control.flashMode = deviceSession->cameraContext() && deviceSession->cameraContext()->hasFlashInfoAvailable &&
                !deviceSession->cameraContext()->flashInfoAvailable ? 0 : flashModeWanted;
        control.flashTorchLevel = deviceSession->cameraContext() ? deviceSession->cameraContext()->flashStrengthMaxLevel : 0;
        const auto fpsRange = fpsRangeFor(control);
        const uint64_t fpsGeneration = deviceSession->generation();
        // Every other camera streaming counts: parked, warming up beside (standby), or the one a swap leaves.
        const bool besideOthers = !parked.empty() || standbySession != nullptr || retiringSession != nullptr;
        if (besideOthers && sentFpsGeneration == fpsGeneration && fpsRange != sentFpsRange) {
            if (!fpsRestartPending) diag("CAMERA_PARKED_FPS_DEFERRED lens=" + lensId);
            fpsRestartPending = true;
            return false;
        }
        // Back to the range the camera already has (A -> S -> A, flash on then off): nothing to restart for.
        if (fpsRestartPending && sentFpsGeneration == fpsGeneration && fpsRange == sentFpsRange) {
            diag("CAMERA_PARKED_FPS_DEFER_CLEARED lens=" + lensId);
            fpsRestartPending = false;
        }
        // AF triggers go out once, as a one-shot copy after the repeating
        // request (which keeps the new AF mode / region at IDLE).
        auto metering = cutRequestLocked ? CameraMeteringRequest{} : meteringRequestLocked();
        const auto trigger = metering.trigger;
        metering.trigger = CameraFocusTrigger::Idle;
        const bool submitted = requests->submit(deviceSession->session(), deviceSession->request(), control, metering);
        if (submitted) {
            sentFpsGeneration = fpsGeneration;
            sentFpsRange = fpsRange;
        }
        if (submitted && trigger != CameraFocusTrigger::Idle) {
            if (requests->captureAfTrigger(deviceSession->session(), deviceSession->request(), control, trigger))
                focusControls.finishTrigger();
            else
                diag(std::string("CAMERA_AF_TRIGGER_FAILED trigger=") +
                     (trigger == CameraFocusTrigger::Start ? "start" : "cancel"));
        }
        return submitted;
    }

    // Separate photo session: configures the viewfinder session again with the current controls. Releases the lock
    // while the photo session closes.
    bool restoreViewfinderSessionLocked(std::unique_lock<std::mutex>& lock) {
        const auto generation = deviceSession->generation();
        fullSizeDecisionRepeating = false;
        if (!deviceSession->restoreViewfinderSession(lock, control, meteringRequestLocked(),
                                                    [this](const std::string& line) { diag(line); }))
            return false;
        if (generation != deviceSession->generation() || !active) return false;
        fullSizeRestorePending = false;
        // The restored session targets the companion again: drop it after its first frame, as after the start.
        // Kept on every frame, it holds each capture result back and the preview pairer drops frames.
        if (companionDetachAfterStart) companionDetachGeneration.store(generation, std::memory_order_release);
        const bool sent = submitRepeatingLocked();
        diag(std::string("CAMERA_FULL_SIZE_VIEWFINDER_RESTORED session=1 sent=") + (sent ? "1" : "0"));
        return true;
    }

    // Back to the normal viewfinder request after full-size stills.
    void restoreViewfinderLocked() {
        if (!fullSizeDecisionRepeating) return;
        fullSizeDecisionRepeating = false;
        diag(std::string("CAMERA_FULL_SIZE_VIEWFINDER_RESTORED sent=") + (submitRepeatingLocked() ? "1" : "0"));
    }

    CameraMeteringRequest meteringRequestLocked() const {
        return focusControls.request(spotMetering.region(
            control, deviceSession->cameraContext() ? &deviceSession->cameraContext()->geometry : nullptr));
    }

    void rollbackCameraStartLocked(std::unique_lock<std::mutex>& lock, const std::string& reason) {
        active = false;
        starting = false;
        clearSelectRetryLocked();
        if (deviceSession->hasSession()) {
            if (!retireSessionLocked(lock, kStopRetireTimeout, "CAMERA_START_FAILURE"))
                forceRetireSessionLocked(lock, "CAMERA_START_FAILURE");
        } else
            deviceSession->rollbackUnacceptedContext();
        teardownCameraResourcesLocked(lock);
        diag("CAMERA_NDK_START_ROLLBACK reason=" + reason);
    }

    // The controls a lens starts with (its own, or the ones it was left with, or the shared ones), from the camera
    // session that selected it. Sets control and the HAL priority flags. Was inline in startLocked.
    void prepareControlForRouteLocked(const LensRoute& route, CameraDeviceSession& session,
                                      const CameraControlState* initial = nullptr) {
        const CameraControlState previousControl = control;
        // Camera 0 lenses are remembered by their own camera (initial names it), not by camera 0.
        const std::string cameraKey = initial ? initial->capabilities.cameraId : route.cameraId;
        const bool sameCameraRestart =
            !previousControl.capabilities.cameraId.empty() && previousControl.capabilities.cameraId == cameraKey;
        // Leaving a camera remembers its controls; returning to one restores them (clamped below).
        if (!previousControl.capabilities.cameraId.empty() && !sameCameraRestart)
            controlByCamera[previousControl.capabilities.cameraId] = previousControl;
        const auto saved = controlByCamera.find(cameraKey);
        const bool hadCamera = !previousControl.capabilities.cameraId.empty();
        const CameraControlState* restore = sameCameraRestart ? &previousControl
            : sharedControls ? (hadCamera ? &previousControl : (sharedStartIntent ? &*sharedStartIntent : nullptr))
            : saved != controlByCamera.end() ? &saved->second : nullptr;
        control = initial ? *initial : session.initialControls(route);
        rawrcam::geometry::stabilizerOisReported().store(-1, std::memory_order_relaxed);  // new camera: unknown
        // The first repeating request is built before the next tick refreshes these: a reopen in video mode
        // must not start (and possibly record) with photo cadence and CONTINUOUS_PICTURE AF.
        control.videoMode = cadencePolicy.videoMode();
        control.videoPreviewFps = cadencePolicy.videoFps();
        // Vendor full-size modes: the HAL's S/I priority AE crashes the camera
        // provider once it raises gain (vivo X300 Ultra 50 MP); only rawr AE
        // may own S/I there.
        const CameraWorkarounds workarounds = effectiveWorkarounds(route);
        halShutterPriority = control.capabilities.shutterPrioritySupported && !workarounds.appPriorityAe;
        halIsoPriority = control.capabilities.isoPrioritySupported && !workarounds.appPriorityAe;
        applyAePriorityPreferenceLocked();
        publishProfileLocked();
        control.focusRequestId = previousControl.focusRequestId;
        control.whiteBalanceRequestId = previousControl.whiteBalanceRequestId;

        if (restore) {
            const auto mode = restore->exposureMode;
            const bool modeSupported =
                mode == ExposureControlMode::Auto ||
                (mode == ExposureControlMode::Manual && control.capabilities.manualExposureSupported) ||
                (mode == ExposureControlMode::ShutterPriority && control.capabilities.shutterPrioritySupported) ||
                (mode == ExposureControlMode::IsoPriority && control.capabilities.isoPrioritySupported);
            control.exposureMode = modeSupported ? mode : ExposureControlMode::Auto;
            control.requestedExposureTimeNs =
                std::clamp(restore->requestedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                           control.capabilities.exposureTimeMaxNs);
            control.requestedSensitivity =
                std::clamp(restore->requestedSensitivity, control.capabilities.sensitivityMin,
                           control.capabilities.sensitivityMax);
            control.requestedEvSteps = std::clamp(restore->requestedEvSteps, control.capabilities.evMinSteps,
                                                  control.capabilities.evMaxSteps);
            // Preserve white-balance intent across same-camera restarts (e.g.
            // sensor-mode key changes). A lens/camera change gets fresh WB state because
            // the newly read capabilities/seed may differ.
            const auto wbMode = restore->whiteBalanceMode;
            const bool wbSupported =
                wbMode == WhiteBalanceControlMode::Auto ||
                (wbMode == WhiteBalanceControlMode::ManualTempTint && control.capabilities.manualGainsSupported) ||
                std::find(control.capabilities.supportedAwbModes.begin(), control.capabilities.supportedAwbModes.end(),
                          static_cast<uint8_t>(wbMode)) != control.capabilities.supportedAwbModes.end();
            control.whiteBalanceMode = wbSupported ? wbMode : WhiteBalanceControlMode::Auto;
            control.requestedWhiteBalanceTemperatureK =
                std::clamp(restore->requestedWhiteBalanceTemperatureK, 2000, 10000);
            control.requestedWhiteBalanceTint = std::clamp(restore->requestedWhiteBalanceTint, -50, 50);
            // Same-sensor restart keeps the manual entry baseline so an
            // in-progress manual session doesn't snap to absolute gains.
            // A new camera gets fresh state from readInitial (above).
            // Shared memory carrying another camera's intent: its WB entry gains and focus belong to that sensor
            // and lens, so only the semantic values (mode, ISO, shutter, EV, temperature/tint) follow.
            const bool foreignRestore = restore == &previousControl && !sameCameraRestart;
            if (!foreignRestore) {
                control.manualWhiteBalanceEntryGains = restore->manualWhiteBalanceEntryGains;
                control.hasManualWhiteBalanceEntryGains = restore->hasManualWhiteBalanceEntryGains;
                control.manualWhiteBalanceEntryTempK = restore->manualWhiteBalanceEntryTempK;
                control.manualWhiteBalanceEntryTint = restore->manualWhiteBalanceEntryTint;
                control.focusMode = restore->focusMode;
                control.requestedManualFocusNormalized = restore->requestedManualFocusNormalized;
                // From apos-fandango's Rawr X14U (rawr-xiaomi14u 3e49437a, Dec 19): the AF-L distance went with the old
                // session, so after a trip to Settings AF-L was a plain AUTO lock the driver refocused. The held
                // distance is the user's choice: keep it, as invalidateFocusKeepingAfLock does for a failed still.
                if (sameCameraRestart && control.focusMode == FocusControlMode::LockedAuto &&
                    restore->afLockHoldDiopters && std::isfinite(*restore->afLockHoldDiopters) &&
                    control.capabilities.manualFocusSupported &&
                    control.capabilities.focusDistanceReadoutTrustworthy) {
                    control.afLockHoldDiopters = restore->afLockHoldDiopters;
                    control.afState = ACAMERA_CONTROL_AF_STATE_FOCUSED_LOCKED;
                    diag("CAMERA_CONTROL_REQUEST afLockHold diopters=" + std::to_string(*control.afLockHoldDiopters) +
                         " restored=1");
                }
            }
            diag(std::string("CAMERA_CONTROL_INTENT_RESTORED source=") + (sameCameraRestart ? "restart" : foreignRestore ? "shared" : "lens_return") +
                 " cameraId=" + route.cameraId +
                 " exposureMode=" + std::to_string(static_cast<int>(control.exposureMode)) +
                 " shutterNs=" + std::to_string(control.requestedExposureTimeNs) +
                 " sensitivity=" + std::to_string(control.requestedSensitivity) +
                 " wbMode=" + std::to_string(static_cast<int>(control.whiteBalanceMode)));
        }
        // Rawr 17U fork (Dec 18, vlens1: in a 4K60 take the new lens's first frames came out brighter, then settled,
        // over 0.1-0.3 s after each switch): a lens switch in Video, on Rawr AE, starts the new lens at the scene's
        // exposure as the last lens saw it - the same shutter, the ISO scaled by the two apertures, the shutter
        // stretched up to a frame if the ISO runs out - instead of from the camera's own start. Rawr AE then takes
        // over from there as its frames come in (applyRawrAeLocked; it is dropped if Rawr AE isn't eligible).
        // Rawr 17U fork (Dec 23, audit 10): the camera 0 route (initial set) with the cut on seeds Photo too (the cut
        // request goes out with AE off), from the last result when the lens going out ran no Rawr AE; S keeps the
        // user's shutter and scales the ISO, I keeps the user's ISO and scales the shutter. Video elsewhere as before.
        const bool logicalSeed = initial != nullptr && logicalCutMode() != 0;
        int64_t prevExposure = previousControl.rawrAeActive ? previousControl.rawrAeExposureTimeNs : 0;
        int32_t prevIso = previousControl.rawrAeActive ? previousControl.rawrAeSensitivity : 0;
        if (logicalSeed && (prevExposure <= 0 || prevIso <= 0) && previousControl.appliedExposureTimeNs &&
            previousControl.appliedSensitivity) {
            prevExposure = *previousControl.appliedExposureTimeNs;
            prevIso = *previousControl.appliedSensitivity;
        }
        const bool shutterKept = logicalSeed && control.exposureMode == ExposureControlMode::ShutterPriority &&
                                 control.requestedExposureTimeNs > 0;
        const bool isoKept = logicalSeed && control.exposureMode == ExposureControlMode::IsoPriority &&
                             control.requestedSensitivity > 0;
        if (hadCamera && !sameCameraRestart && (cadencePolicy.videoMode() || logicalSeed) && rawrAeConfig.enabled &&
            (control.exposureMode == ExposureControlMode::Auto || shutterKept || isoKept) && prevExposure > 0 &&
            prevIso > 0 && previousControl.capabilities.aperture > 0.0f && control.capabilities.aperture > 0.0f) {
            const auto& caps = control.capabilities;
            const double ratio = double(caps.aperture) * caps.aperture /
                                 (double(previousControl.capabilities.aperture) * previousControl.capabilities.aperture);
            double iso = double(prevIso) * ratio;
            int64_t exposure = prevExposure;
            const int32_t fps = std::max(1, cadencePolicy.videoFps());
            int64_t longest = cadencePolicy.videoMode() ? int64_t(1'000'000'000LL / fps) : kViewfinderShutterMaxNs;
            if (caps.exposureTimeMaxNs > 0) longest = std::min(longest, caps.exposureTimeMaxNs);
            if (isoKept) {
                iso = double(control.requestedSensitivity);
                exposure = int64_t(double(prevExposure) * double(prevIso) * ratio / iso);
            } else if (shutterKept) {
                exposure = control.requestedExposureTimeNs;
                iso = double(prevExposure) * double(prevIso) * ratio / double(exposure);
            }
            if (!shutterKept && !isoKept && caps.sensitivityMax > 0 && iso > caps.sensitivityMax) {
                exposure = std::min<int64_t>(longest, int64_t(double(exposure) * iso / caps.sensitivityMax));
                iso = caps.sensitivityMax;
            }
            // Final review: a kept shutter past what the viewfinder runs moves its exposure onto the ISO (it was
            // clamped below with the ISO left as is: ~1.3 EV under at S 1/2 s).
            if (!isoKept && exposure > longest && longest > 0) {
                iso *= double(exposure) / double(longest);
                exposure = longest;
            }
            if (caps.sensitivityMax > 0 && iso > caps.sensitivityMax) iso = caps.sensitivityMax;
            if (caps.sensitivityMin > 0 && iso < caps.sensitivityMin) iso = caps.sensitivityMin;
            if (caps.exposureTimeMinNs > 0) exposure = std::max(exposure, caps.exposureTimeMinNs);
            exposure = std::min(exposure, longest);
            const auto sensitivity = static_cast<int32_t>(std::lround(iso));
            if (exposure > 0 && sensitivity > 0 && sensitivity <= 0xFFFFFF) {
                rawrAePending.store(uint64_t(exposure) << 24 | uint64_t(sensitivity), std::memory_order_relaxed);
                routeSeed = uint64_t(exposure) << 24 | uint64_t(sensitivity);
                diag("CAMERA_RAWR_AE_SEED from=" + previousControl.capabilities.cameraId + " to=" + route.cameraId +
                     " prev=" + std::to_string(prevExposure) + "ns/iso" + std::to_string(prevIso) +
                     (previousControl.rawrAeActive ? "" : " source=result") + " f/" +
                     std::to_string(previousControl.capabilities.aperture) + " seed=" + std::to_string(exposure) +
                     "ns/iso" + std::to_string(sensitivity) + " f/" + std::to_string(caps.aperture));
            }
        }
        control.oisEnabled = oisEnabledPreference;
        control.faceDetectionEnabled = faceDetectionPreference;
        control.requestedAntibandingMode = antibandingPreference;
        control.autoMinFps = std::clamp(autoMinFpsPreference, 5, 30);
        const auto fixedFpsSupported = [&] {
            return std::any_of(control.capabilities.aeTargetFpsRanges.begin(),
                               control.capabilities.aeTargetFpsRanges.end(), [&](const auto& range) {
                                   return range[0] == recordingFpsPreference && range[1] == recordingFpsPreference;
                               });
        };
        control.recordingFps = recordingFpsPreference > 0 && fixedFpsSupported() ? recordingFpsPreference : 0;
        cadencePolicy.setRecordingFps(control.recordingFps);
        // Rawr 17U fork: the fresh controls above start in Photo; Video mode and its fps must be in the session
        // parameters. Without this the session opened at 10..30 fps and the 17U's 1x switched sensor mode
        // (full rows -> 60 fps padded rows) a few frames later: the viewfinder jumped ~12% sideways at 4K60.
        control.videoMode = cadencePolicy.videoMode();
        control.videoPreviewFps = cadencePolicy.videoFps();
        if (!sameCameraRestart) cadencePolicy.clearShutterAngle();
        applyHeldShutterLocked();
        // Vendor full-size modes (vivo X300 Ultra 50 MP) crash the camera
        // provider on an AF region change (its focus search, in dim scenes) and
        // on a request without a target fps range (AE off). Continuous AF
        // without regions and manual focus stay.
        // Device safety survives imported/user-edited lens profiles.
        control.capabilities.tapAfHoldsUntilNextTap = workarounds.holdTapFocus;
        control.capabilities.keepTemplateRegions = workarounds.keepTemplateRegions || workarounds.keepTemplateEntries;
        control.capabilities.keepTemplateEntries = workarounds.keepTemplateEntries;
        control.capabilities.faceAfSteering = !control.capabilities.tapAfHoldsUntilNextTap;
        control.capabilities.dngOnly = photoOutputDngOnly(route);
        control.capabilities.wideRaw = route.stream.width > 0 && route.stream.height > 0 &&
                                       route.stream.width * 9u >= route.stream.height * 15u;
        control.capabilities.frameRate = route.frameRate;
        control.capabilities.minimalRequestDefaults = route.requestDefaults == RequestDefaults::Minimal;
        if (workarounds.noTapFocus) {
            control.capabilities.tapAfSupported = false;
            control.capabilities.maxAfRegions = 0;
        }
        if (workarounds.alwaysSendFrameRate) control.capabilities.targetFpsRangeRequired = true;
        // The white-balance readout and Manual WB translate the camera's white through the same calibration the
        // render uses (placeholder repair, borrowed sibling colour, selected lens profile), so the temperature shown
        // describes the picture.
        control.capabilities.wbDisplayCalibration = deviceSession->cameraContext()->color;
        diag(describeCameraControlCapabilities(control));
    }

    void startLocked(std::unique_lock<std::mutex>& lock) {
        if (!active || deviceSession->hasDevice() || starting || shutDown) return;
        pausedBeside = false;  // a new session starts streaming
        fullSizeSequence.reset();
        fullSizeMoreExposures = false;
        fullSizeLastExposureTimestamp = 0;
        fullSizeDecisionRepeating = false;
        fullSizeRestorePending = fullSizeRestoreInProgress = false;
        fullSizeLastCompleteMs = 0;
        if (preferredCameraId.empty() && !routeForLens(profile, lensId) && !profile.lenses.empty()) {
            if (!lensId.empty())
                diag("CAMERA_LENS_FALLBACK from=" + lensId + " to=" + defaultLensRoute(profile).lensId +
                     " reason=lens_not_in_profile");
            lensId = defaultLensRoute(profile).lensId;
        }
        const auto requested = selectedRouteLocked();
        if (!requested) {
            diag("CAMERA_NDK_SELECTION_REJECT lensId=" + lensId + " profile=" + profile.id +
                 " reason=lens_not_in_profile");
            active = false;
            deviceSession->closeKeptDevice([this](const std::string& line) { diag(line); }, "reason=lens_not_in_profile");
            return;
        }
        requests->retire();
        results.reset();
        sensitivityStartup.reset();
        rawrAePending.store(0, std::memory_order_relaxed);
        focusControls.reset(control);
        starting = true;
        LensRoute requestedRoute = *requested;
        if (const auto outcome = applyCameraApiOverride(requestedRoute, systemProperty("debug.rawr.camera_api"));
            !outcome.empty())
            diag("CAMERA_API_OVERRIDE lens=" + requestedRoute.lensId + " " + outcome);
        // Camera 0 route: the other lenses first (their characteristics only); any refused, the lens starts direct.
        std::vector<CameraDeviceSession::GroupLens> group;
        try {
            for (const auto& want : logicalGroupFor(requestedRoute)) {
                CameraDeviceSession probe;
                const auto chosen = probe.select(want, [this](const std::string& line) { diag(line); }, /*retry=*/true);
                if (!chosen) {
                    diag("CAMERA_LOGICAL_GROUP_REFUSED lens=" + want.lensId + " reason=select");
                    group.clear();
                    break;
                }
                group.push_back(probe.takeSelectedAsGroupLens(*chosen));
            }
        } catch (...) {
            diag("CAMERA_LOGICAL_GROUP_REFUSED lens=" + requestedRoute.lensId + " reason=exception");
            group.clear();
        }
        const bool logicalStart = !group.empty();
        if (logicalStart) requestedRoute = logicalRouteFor(requestedRoute);
        const std::optional<LensRoute> selected =
            deviceSession->select(requestedRoute, [this](const std::string& line) { diag(line); },
                                 /*retry=*/selectRetryUntilMs != 0);
        if (!selected) {
            starting = false;
            if (deviceSession->lastSelectRejectedTransient()) {
                const int64_t now = monotonicMs();
                if (selectRetryUntilMs == 0) {
                    selectRetryUntilMs = now + kSelectRetryBudgetMs;
                    diag("CAMERA_NDK_SELECTION_RETRY lens=" + lensId + " budgetMs=" + std::to_string(kSelectRetryBudgetMs));
                }
                if (now < selectRetryUntilMs) {
                    selectRetryNextMs = now + kSelectRetryIntervalMs;  // active stays set: the tick starts it again
                    return;
                }
                diag("CAMERA_NDK_SELECTION_RETRY_GAVE_UP lens=" + lensId);
            }
            clearSelectRetryLocked();
            active = false;
            deviceSession->closeKeptDevice([this](const std::string& line) { diag(line); }, "reason=selection_rejected");
            return;
        }
        const LensRoute& route = *selected;
        // Session recreation (notably sensor-mode key changes) must not erase the user's
        // semantic exposure intent. Preserve request-side controls only when
        // reopening the same physical camera; a lens/camera change gets a fresh
        // control state because its legal ranges and capabilities may differ.
        if (logicalStart) {
            const CameraControlState own = deviceSession->physicalInitialControls(route);
            prepareControlForRouteLocked(route, *deviceSession, &own);
        } else {
            prepareControlForRouteLocked(route, *deviceSession);
        }
        activeRoute = route;
        restartPending = false;
        busyRestartPending = false;  // a start drops every parked lens anyway
        const CameraWorkarounds workarounds = effectiveWorkarounds(route);

        diag(metadata::describe(*deviceSession->cameraContext()));
        // Verified models stream RAW alone. Elsewhere a small YUV stream rides
        // along: some HALs (MediaTek) accept a RAW-only session but never
        // deliver a RAW buffer. Vendor full-size modes (unlisted streams) are
        // always RAW-only: the HAL can't scale an 8160-wide readout down to the
        // companion size and fails every request (X300 Ultra CN, Android 17).
        // `debug.rawr.companion_stream 0|1` overrides.
        const std::string companionOverride = systemProperty("debug.rawr.companion_stream");
        const std::string companionRouteKey = route.cameraId + '/' + route.physicalCameraId;
        // Capture-stream routes default to a YUV output: vivo seamless stills
        // require it. Other recipes can explicitly opt out.
        // The companion the unverified-device rule adds may be dropped by the
        // start ladder; a forced one (override, capture-stream route) may not.
        // RAW-less parking needs it on every plain lens, verified models too (parkCompanionWanted).
        const bool companionByRule = !route.disableCompanion && companionOverride != "0" &&
                                     (!builtInMatch.verified || parkCompanionWanted(route)) &&
                                     !workarounds.noAutoCompanion;
        const bool ladderEligible = CameraStartLadder::eligible(companionByRule, route.photoStream.has_value(),
                                                                route.companionSize.has_value(), companionOverride == "1");
        const std::string ladderKey = route.lensId + '|' + describeRoute(route);
        const int64_t viewfinderExposureNs =
            control.exposureMode == ExposureControlMode::Auto ? 0 : control.requestedExposureTimeNs;
        if (effectiveCameraApi(route) == CameraApi::Java && !javaCameraBackendInstalled()) {
            // Operating mode and stream use case exist only on the Java API. Fail visibly; running the lens without
            // them would give a different mode with no explanation.
            diag("CAMERA_API lens=" + route.lensId + " cameraApi=java available=0 reason=not_installed");
            control.capabilities.lensUnavailable = true;
            rollbackCameraStartLocked(lock, "backend_unavailable");
            return;
        }
        const auto ladderPlan =
            startLadder.begin(ladderKey, deviceSession->generation(), monotonicMs(), viewfinderExposureNs, ladderEligible);
        ladderGeneration.store(startLadder.watching(deviceSession->generation()) ? deviceSession->generation() : 0,
                               std::memory_order_release);
        if (ladderPlan == CameraStartLadder::Plan::GaveUp) {
            diag("CAMERA_START_LADDER lens=" + route.lensId + " step=gave_up action=not_started");
            control.capabilities.lensUnavailable = true;
            rollbackCameraStartLocked(lock, "start_ladder_gave_up");
            return;
        }
        const SessionRecipe recipe = resolveSessionRecipe(
            route, RecipeInputs{companionOverride == "1",
                                companionByRule && ladderPlan != CameraStartLadder::Plan::RawOnly &&
                                    !rawOnlyRoutes.count(companionRouteKey)});
        const bool companionStream = recipe.companion.has_value();
        if (route.disableCompanion)
            diag("CAMERA_COMPANION_DISABLED lens=" + route.lensId + " source=profile");
        if (ladderPlan == CameraStartLadder::Plan::RawOnly)
            diag("CAMERA_START_LADDER lens=" + route.lensId + " step=raw_only companion=0");
        std::ostringstream selection;
        selection << "CAMERA_NDK_SELECTION profile=" << profile.id << " model=" << deviceModel
                  << " lensId=" << route.lensId << " cameraId=" << route.cameraId
                  << " physicalCameraId=" << (route.physicalCameraId.empty() ? "none" : route.physicalCameraId)
                  << " generation=" << deviceSession->generation() << " raw=" << route.stream.width << 'x'
                  << route.stream.height << " rawFormat=" << geometry::rawPixelFormatName(route.stream.format)
                  << " ingress=" << (experimentalZeroCopyEnabled ? "imported_AHB_STORAGE_direct" : "vkCmdCopyImage")
                  << " zeroCopy=" << (experimentalZeroCopyEnabled ? "true" : "false") << " accessRoute=" << accessRoute
                  << " companion=" << (companionStream ? 1 : 0);
        diag(selection.str());
        const auto setupGeneration = deviceSession->generation();
        const auto setupContext = deviceSession->cameraContext();
        const auto setupCapabilities = control.capabilities;
        diag("CAMERA_START_CONFIGURE_BEGIN generation=" + std::to_string(setupGeneration));
        // Session-facing operations must never run under the camera mutex.
        lock.unlock();
        bool configured = false;
        ANativeWindow* window = nullptr;
        ANativeWindow* captureWindow = nullptr;
        try {
            configured = callbacks.configurePreview &&
                         callbacks.configurePreview(setupGeneration, *setupContext, setupCapabilities);
            if (configured && callbacks.createRawWindow)
                window = callbacks.createRawWindow(setupGeneration, route.stream.width, route.stream.height,
                                                   route.stream.format);
            if (configured && window && route.photoStream && callbacks.createCaptureWindow)
                captureWindow = callbacks.createCaptureWindow(setupGeneration, route.photoStream->width,
                                                              route.photoStream->height,
                                                              route.photoStream->format);
            // Camera 0: each other lens's reader beside the viewfinder's (it holds their frames until a switch).
            for (auto& g : group) {
                if (!configured || !window || !callbacks.createStandbyRawWindow) break;
                g.window = callbacks.createStandbyRawWindow(g.generation, g.route.stream.width, g.route.stream.height,
                                                            g.route.stream.format);
                if (!g.window) break;
            }
        } catch (...) {
            configured = false;
        }
        const auto destroyGroupWindows = [&] {  // lock let go
            for (auto& g : group)
                if (g.window && callbacks.destroyRawWindow) callbacks.destroyRawWindow(g.generation);
            group.clear();
        };
        const bool groupReaderRefused =
            logicalStart && std::any_of(group.begin(), group.end(), [](const auto& g) { return !g.window; });
        if (groupReaderRefused) destroyGroupWindows();  // camera 0 with this lens alone: switches take the usual path
        lock.lock();
        if (groupReaderRefused) {
            diag("CAMERA_LOGICAL_GROUP_REFUSED lens=" + route.lensId + " reason=reader");
            logicalRouteFailed = true;  // audit 12: the next start goes direct (a lone camera 0 escapes its guards)
        }
        if (!active || shutDown || setupGeneration != deviceSession->generation()) {
            lock.unlock();
            if (window && callbacks.destroyRawWindow) callbacks.destroyRawWindow(setupGeneration);
            if (captureWindow && callbacks.destroyCaptureWindow) callbacks.destroyCaptureWindow(setupGeneration);
            destroyGroupWindows();
            lock.lock();
            return;
        }
        if (!configured || !window || (route.photoStream && !captureWindow)) {
            // Not handed to the device session yet: nothing else owns them.
            lock.unlock();
            if (configured && window && callbacks.destroyRawWindow) callbacks.destroyRawWindow(setupGeneration);
            if (captureWindow && callbacks.destroyCaptureWindow) callbacks.destroyCaptureWindow(setupGeneration);
            destroyGroupWindows();
            lock.lock();
            rollbackCameraStartLocked(lock, !configured ? "configure_preview"
                                            : !window   ? "create_raw_window"
                                                        : "create_capture_window");
            return;
        }
        deviceSession->setRawWindow(window);
        deviceSession->setCaptureWindow(captureWindow);
        std::vector<std::pair<uint64_t, std::shared_ptr<const metadata::CameraContextMetadata>>> groupStages;
        for (const auto& g : group) groupStages.emplace_back(g.generation, g.context);
        if (logicalStart) {
            std::string lenses;
            for (const auto& g : group) lenses += (lenses.empty() ? "" : ",") + g.route.lensId;
            diag("CAMERA_LOGICAL_START lens=" + route.lensId + " physicalCameraId=" + route.physicalCameraId +
                 " group=" + (lenses.empty() ? std::string("none") : lenses));
        }
        deviceSession->setGroupLenses(std::move(group));  // the session owns their readers from here (release)
        fullSizeBurstLimit = route.mergeFrameLimit;
        fullSizeBurstSequential = route.mergeFramesOneByOne;
        const auto stillCurrent = [&] {
            return active && !shutDown && setupGeneration == deviceSession->generation();
        };
        const bool opened = deviceSession->open(route, ndkCallbacks,
            [this](const std::string& line) { diag(line); }, lock, stillCurrent);
        // A stop or lens switch may have retired this start while open waited.
        // Its teardown owns the old window; do not roll back a newer generation.
        if (!stillCurrent()) return;
        const bool sessionCreated = opened && deviceSession->createSession(window, selected, recipe, control, meteringRequestLocked(),
                                         ndkCallbacks, *requests, [this](const std::string& line) { diag(line); },
                                         [&](int32_t delayMs) {
                                             captureChanged.wait_for(lock, std::chrono::milliseconds(delayMs),
                                                                     [&] { return !stillCurrent(); });
                                             return stillCurrent();
                                         });
        if (!stillCurrent()) return;
        if (!sessionCreated && opened && deviceSession->lastOpenReused()) {
            // A kept device can fail its next configure (S23 Ultra, once after a launch:
            // device error, then "Broken pipe" on configure). That says nothing about the route's companion
            // stream: close the device and start this lens again with a fresh open, with no RAW-only penalty.
            diag("CAMERA_NDK_DEVICE_REUSE_FAILED lensId=" + lensId + " retry=fresh_open");
            rollbackCameraStartLocked(lock, "reused_device_session");
            // The dead device drops the camera id from the service for a moment (characteristics
            // -10001), so an immediate start is rejected at selection and only the stall watchdog
            // (~8 s) would bring the camera back. Retry the start for up to the open budget instead.
            const std::string retryLens = lensId;
            const auto retryDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
            for (int attempt = 1;; ++attempt) {
                if (shutDown || lensId != retryLens) return;
                active = true;
                startLocked(lock);
                if (deviceSession->hasDevice() || starting || shutDown) {
                    if (attempt > 1) diag("CAMERA_NDK_DEVICE_REUSE_RECOVERED attempts=" + std::to_string(attempt));
                    return;
                }
                if (std::chrono::steady_clock::now() >= retryDeadline) {
                    diag("CAMERA_NDK_DEVICE_REUSE_RETRY_GAVE_UP attempts=" + std::to_string(attempt));
                    return;
                }
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                lock.lock();
            }
        }
        // Audit 11: only a refused layout, not a camera that died while configuring (evicted, provider restart).
        if (!sessionCreated && logicalStart && opened && deadDeviceGeneration != deviceSession->generation()) {
            // Camera 0 refused the layout: direct routes from here on (the usual switch, parked lenses).
            logicalRouteFailed = true;
            diag("CAMERA_LOGICAL_FALLBACK lens=" + lensId + " reason=session");
            rollbackCameraStartLocked(lock, "logical_session_rejected");
            if (shutDown) return;
            active = true;
            startLocked(lock);
            return;
        }
        if (!sessionCreated) {
            // Some HALs reject RAW + YUV at configure time (observed: physical
            // RAW16 + YUV on a Xiaomi logical camera). Retry this route once
            // RAW-only through a full reopen: the failed configure can take
            // the device down with it.
            const bool retryRawOnly =
                opened && companionStream && companionOverride != "1" && !route.companionSize &&
                (ladderEligible ? !startLadder.rawOnly(ladderKey) : rawOnlyRoutes.insert(companionRouteKey).second);
            if (retryRawOnly) {
                if (ladderEligible) startLadder.configureRejected(ladderKey);
                rollbackCameraStartLocked(lock, "companion_session_rejected");
                if (shutDown) return;
                diag("CAMERA_COMPANION_FALLBACK route=" + companionRouteKey + " retry=raw_only");
                active = true;
                startLocked(lock);
                return;
            }
            rollbackCameraStartLocked(lock, "device_or_session");
            return;
        }
        starting = false;
        if (selectRetryUntilMs != 0) {
            diag("CAMERA_NDK_SELECTION_RETRY_RECOVERED lens=" + lensId + " afterMs=" +
                 std::to_string(monotonicMs() - (selectRetryUntilMs - kSelectRetryBudgetMs)));
            clearSelectRetryLocked();
        }
        // The companion only has to start the pipeline. Producing it on every
        // frame holds each capture result back about a frame behind its RAW
        // image, which starves the preview pairer.
        // A profile companion stays targeted: the mode needs it on every frame.
        companionDetachAfterStart = companionStream && recipe.companion->detach;
        companionDetachGeneration.store(companionDetachAfterStart ? deviceSession->generation() : 0,
                                        std::memory_order_release);
        diag("CAMERA_START_DONE generation=" + std::to_string(deviceSession->generation()));
        if (deviceSession->grouped() || (activeRoute && activeRoute->logicalGroup)) {
            logicalWatchUntilMs = monotonicMs() + 2500 + std::min<int64_t>(manualFrameMsFor(control) * 4, 4000);
            logicalWatchGeneration.store(deviceSession->generation(), std::memory_order_release);
        } else {
            logicalWatchGeneration.store(0, std::memory_order_release);
        }
        // The range its first request carried (createSession): the parked-lens guard holds from the first submit.
        sentFpsGeneration = deviceSession->generation();
        sentFpsRange = fpsRangeFor(control);
        // Rawr 17U fork (Dec 23): the AE context names this camera now, not at the next 100 ms tick: until then its
        // frames counted as another lens's (no residual, steps dropped: dark or bright first frames on every restart).
        publishRawrAeContextLocked(rawrAeEligibleLocked());
        // Camera 0: each other lens's recording stage built now, not at its first switch.
        if (!groupStages.empty() && callbacks.prepareParkedLens) {
            lock.unlock();
            for (const auto& [generation, context] : groupStages)
                if (context) callbacks.prepareParkedLens(generation, *context);
            lock.lock();
        }
    }

    bool retireSessionLocked(std::unique_lock<std::mutex>& lock, std::optional<std::chrono::milliseconds> timeout,
                             const char* prefix) {
        // With a parked lens both cameras stopped streaming first: the session's close then completes at once on
        // this thread, and its onClosed (which takes this lock) runs inside ACameraCaptureSession_close. Closing
        // under the lock deadlocked the switch to a third lens (Dec 15, 17U); close with it let go.
        // The lens in use paused beside a close (closeBesideLocked, not resumed) is idle too: same deadlock.
        const bool closeUnlocked = !parked.empty() || pausedBeside;
        pausedBeside = false;
        const bool teleFirst = !parked.empty() && closesFirst(lensId);
        if (teleFirst) ++closingBeside;  // as closeBesideLocked: nothing lands on a camera beside this close
        if (teleFirst) {
            // The lens in use closes first (closesFirst): the parked lenses stop streaming now and close once its
            // device has (teardownCameraResourcesLocked, finishDeferredParkedDropLocked).
            std::vector<uint64_t> drain;
            for (auto& p : parked)
                if (p->session && p->session->hasSession()) {
                    (void)p->session->stopRepeating([this](const std::string& l) { diag(l); });
                    if (!p->deviceFailed) drain.push_back(p->session->generation());  // never idle
                }
            parkedDropAfterTeardown = prefix;
            // Every camera idle before the lens in use closes (SessionIdle).
            if (deviceSession->hasSession()) {
                (void)deviceSession->stopRepeating([this](const std::string& l) { diag(l); });
                if (deviceSession->generation() != deadDeviceGeneration) drain.push_back(deviceSession->generation());
            }
            drainBeforeCloseLocked(lock, drain, prefix);
        } else {
            dropParkedLocked(lock, prefix);
        }
        // After a device error (onError) the HAL sends the session's onClosed only once the device
        // is closed (OPPO CPH2841: it arrived after teardown), so the full wait always timed out and
        // every failed start cost 4 s. Wait briefly, then let the caller force-retire, as it did after
        // the timeout. A plain disconnect keeps the full wait.
        if (failedDeviceGeneration != 0 && failedDeviceGeneration == deviceSession->generation()) {
            diag(std::string(prefix) + "_CLOSE_WAIT_SHORT reason=device_failed generation=" +
                 std::to_string(failedDeviceGeneration));
            timeout = std::min(timeout.value_or(kFailedDeviceCloseWait), kFailedDeviceCloseWait);
        }
        const bool retired = deviceSession->retire(lock, timeout, prefix,
                                                   [this](const std::string& line) { diag(line); }, closeUnlocked);
        if (teleFirst) --closingBeside;
        return retired;
    }

    // Last-resort recovery when onClosed never arrives (observed after
    // ACAMERA_ERROR_CAMERA_DEVICE from a stop racing a start). Orphans the
    // closing session: onSessionClosed only clears matching pointers and
    // deletes its own context, so a late arrival stays harmless, while the
    // leaked context is bounded to one small struct per wedge. Must be
    // followed by teardownCameraResourcesLocked() so the next start reopens
    // the device instead of no-op'ing on the leaked handle.
    // Logs a start-ladder step. Returns true when the start failed and the
    // caller must request a restart (a device error restarts on its own).
    bool noteLadderOutcomeLocked(CameraStartLadder::Outcome outcome, const char* reason) {
        using Outcome = CameraStartLadder::Outcome;
        if (outcome == Outcome::None) return false;
        ladderGeneration.store(0, std::memory_order_release);
        if (outcome == Outcome::GaveUp) syncLadderStoreLocked();  // a remembered lens is forgotten
        const char* step = outcome == Outcome::Retry          ? "retry"
                           : outcome == Outcome::RetryRawOnly ? "raw_only"
                                                              : "gave_up";
        diag("CAMERA_START_LADDER lens=" + lensId + " step=" + step + " reason=" + reason +
             " generation=" + std::to_string(deviceSession->generation()));
        return true;
    }

    void forceRetireSessionLocked(std::unique_lock<std::mutex>&, const char* prefix) {
        deviceSession->forceRetire(prefix, [this](const std::string& line) { diag(line); });
    }

    void teardownCameraResourcesLocked(std::unique_lock<std::mutex>& lock) {
        if (deviceSession->hasSession()) {
            diag("CAMERA_NDK_TEARDOWN_DEFERRED reason=session_not_retired");
            finishDeferredParkedDropLocked(lock);
            return;
        }
        fullSizeSequence.reset();
        longExposureTag.store(0, std::memory_order_relaxed);  // its timeout clear rides fullSizeSequence (Dec 23 audit)
        flashFrameTag.store(0, std::memory_order_relaxed);
        fpsRestartPending = false;
        fullSizeMoreExposures = false;
        fullSizeLastExposureTimestamp = 0;
        fullSizeDecisionRepeating = false;
        fullSizeRestorePending = fullSizeRestoreInProgress = false;
        fullSizeLastCompleteMs = 0;
        preparingFocus = false;
        retainFullSizeFocus = false;
        pendingFocus = {};
        pendingFocusMode = {};
        fullSizeFocusDistance.reset();
        control.viewfinderFocusHold.reset();
        focusHoldFramesLeft = 0;
        // From apos-fandango's Rawr X14U (91ead44f, Dec 19): keep an AF-L distance through the teardown so a
        // same-camera restart (back from Settings) can restore it.
        invalidateFocusKeepingAfLock(control);
        captureChanged.notify_all();
        focusControls.reset(control);
        const auto retired = deviceSession->release([this](const std::string& line) { diag(line); });
        requests->retire();
        starting = false;
        // Session cleanup takes its mutex. Generation scopes cleanup to its reader.
        lock.unlock();
        if (retired.destroy && callbacks.destroyRawWindow) callbacks.destroyRawWindow(retired.generation);
        if (retired.destroy && callbacks.destroyCaptureWindow) callbacks.destroyCaptureWindow(retired.generation);
        for (const auto other : retired.others)  // camera 0's other lenses' readers (none after a forced close)
            if (retired.destroy && callbacks.destroyRawWindow) callbacks.destroyRawWindow(other);
        lock.lock();
        finishDeferredParkedDropLocked(lock);
    }

    void shutdown() {
        std::unique_lock<std::mutex> lock(mutex);
        if (shutDown) return;
        shutDown = true;
        active = false;

        // Callback contexts retain CallbackLifetime, whose owner is revoked in
        // ~Impl. A broken HAL must not block app shutdown indefinitely.
        if (!retireSessionLocked(lock, kStopRetireTimeout, "CAMERA_SHUTDOWN")) {
            forceRetireSessionLocked(lock, "CAMERA_SHUTDOWN");
        }
        teardownCameraResourcesLocked(lock);
    }

    void steerAfToFacesLocked() {
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) return;
        const auto change = focusControls.steerFaces(
            control, deviceSession->cameraContext() ? &deviceSession->cameraContext()->geometry : nullptr,
            deviceSession->request() && deviceSession->session());
        if (change == FaceFocusChange::None) return;
        submitRepeatingLocked();
        if (change == FaceFocusChange::Cleared) {
            diag("CAMERA_FACE_AF_REGION cleared reason=no_faces");
            return;
        }
        const auto selected = std::find_if(control.faceDetections.begin(), control.faceDetections.end(),
                                           [](const auto& f) { return f.afTarget; });
        if (selected == control.faceDetections.end()) return;
        const auto& face = *selected;
        const auto region = focusControls.request(std::nullopt).afRegion;
        std::ostringstream d;
        d << "CAMERA_FACE_AF_REGION face=" << face.x << ',' << face.y << ',' << face.w << ',' << face.h
          << " score=" << static_cast<int>(face.score) << " eye=" << face.afEye.has_value() << " region=" << (*region)[0] << ',' << (*region)[1] << ','
          << (*region)[2] << ',' << (*region)[3];
        diag(d.str());
    }

    void cameraDeviceEvent(uint64_t callbackGeneration, const std::string& message) override {
        // Diagnostic publication does not enter the session mutex.
        std::lock_guard<std::mutex> lock(mutex);
        if (callbackGeneration == deviceSession->generation()) diag(message);
    }
    void cameraCaptureStarted(uint64_t callbackGeneration, const CameraRequest* requestCopy, int64_t sensorTimestamp) override {
        // Validate before reading borrowed provenance, including late callbacks
        // from a forcibly retired session whose request storage is gone.
        std::lock_guard<std::mutex> lock(mutex);
        if (callbackGeneration != deviceSession->generation() || !active) return;
        const uint64_t tag = longExposureTag.load(std::memory_order_relaxed);
        if (tag == 0) return;
        void* userContext = nullptr;
        if (!requestCopy || requestCopy->userContext(&userContext) != ACAMERA_OK || !userContext) return;
        if (static_cast<const CameraRequestProvenance*>(userContext)->optimizedStillRequestId != tag) return;
        if (deviceSession->hasCaptureStream())
            fullSizeLastExposureTimestamp = sensorTimestamp + longExposureNs.load(std::memory_order_relaxed);
        const int64_t now = monotonicMs();
        // The started callback can arrive after the sensor already exposed:
        // this HAL reports a long/full-size start at readout, ~one exposure
        // late. The timestamp param is the exposure start (BOOTTIME, like
        // SENSOR_TIMESTAMP): convert it to the MONOTONIC domain, correct the
        // predicted total to the true hold, and feed the queue estimate. Only
        // the total changes, so the ring never jumps backwards.
        int64_t frameStartMs = now;
        if (sensorTimestamp > 0) {
            const int64_t sensorBootMs = sensorTimestamp / 1000000;
            const int64_t suspendSkewMs = bootMs() - now;
            const int64_t candidate = sensorBootMs - suspendSkewMs;
            if (candidate > 0 && candidate <= now) frameStartMs = candidate;
        }
        // Rawr 17U fork: the 17U calls back at the end of a 30 s frame with a timestamp ~4 s before the callback (not
        // the exposure start): the ring then added another exposure and counted ~25 s past the photo. A callback a
        // whole exposure (or more) after the submit means the frame is over: it cannot have started later than
        // one exposure before now. The burst's first frame only (later ones start an exposure or more after it).
        if (const int64_t submitAtMs = longExposureSubmitMs.load(std::memory_order_relaxed);
            submitAtMs > 0 && now - submitAtMs >= longExposureNs.load(std::memory_order_relaxed) / 1000000 &&
            longExposureStartsLeft.load(std::memory_order_relaxed) >= longExposureCount.load(std::memory_order_relaxed))
            frameStartMs = std::max(submitAtMs,
                                    std::min(frameStartMs, now - longExposureNs.load(std::memory_order_relaxed) / 1000000));
        // Ring start stays at the press (first submit wins); only correct the
        // total to submit-to-true-end. The end is set on the last start of a
        // burst (see StartsLeft below).
        // Frames of the burst still to expose, this one included.
        const int32_t framesLeft = std::max(1, longExposureStartsLeft.fetch_sub(1, std::memory_order_relaxed));
        const int64_t frameMs = longExposureNs.load(std::memory_order_relaxed) / 1000000;
        // Measure the burst's gap between frames (start to start, minus the
        // exposure) for the frames still to come and the next capture.
        auto& gapEst = longExposureGapEstMs[longExposureGapSlot.load(std::memory_order_relaxed) ? 1 : 0];
        const int64_t lastStartMs = longExposureLastStartMs.exchange(frameStartMs, std::memory_order_relaxed);
        if (lastStartMs > 0 && frameStartMs > lastStartMs) {
            const int64_t gapMs = frameStartMs - lastStartMs - frameMs;
            if (gapMs >= 0 && gapMs <= 10000) {
                const int64_t prev = gapEst.load(std::memory_order_relaxed);
                gapEst.store((prev + gapMs * 3) / 4, std::memory_order_relaxed);
            }
        }
        const int64_t gapMs = gapEst.load(std::memory_order_relaxed);
        const int64_t submitMs = longExposureSubmitMs.load(std::memory_order_relaxed);
        if (submitMs > 0 && frameStartMs >= submitMs) {
            const int64_t queueSampleMs = frameStartMs - submitMs;
            if (queueSampleMs <= 10000 && framesLeft >= longExposureCount.load(std::memory_order_relaxed)) {
                const int64_t prev = longExposureQueueEstMs.load(std::memory_order_relaxed);
                longExposureQueueEstMs.store((prev * 7 + queueSampleMs) / 8, std::memory_order_relaxed);
            }
            longExposureTotalMs.store(frameStartMs - submitMs + framesLeft * frameMs + (framesLeft - 1) * gapMs +
                                          kReadoutMarginMs,
                                      std::memory_order_relaxed);
        }
        if (framesLeft <= 1)
            longExposureEndMs.store(frameStartMs + frameMs + kReadoutMarginMs, std::memory_order_relaxed);
        // Rawr 17U fork: the ring's timing per long frame (the 17U's 30 s shot finished while the ring still counted).
        diag("CAMERA_LONG_EXPOSURE_STARTED tag=" + std::to_string(tag) + " callbackAfterSubmitMs=" +
             std::to_string(submitMs > 0 ? now - submitMs : -1) + " startAfterSubmitMs=" +
             std::to_string(submitMs > 0 ? frameStartMs - submitMs : -1) + " fromSensor=" +
             std::string(frameStartMs != now ? "1" : "0") + " ringTotalMs=" +
             std::to_string(longExposureTotalMs.load(std::memory_order_relaxed)) + " nowMs=" + std::to_string(now) +
             " endMs=" + std::to_string(longExposureEndMs.load(std::memory_order_relaxed)) + " framesLeft=" +
             std::to_string(framesLeft));
    }
    void cameraCaptureFailed(uint64_t callbackGeneration, int64_t frameNumber) override {
        // Set once at construction; the receiver checks the generation.
        if (callbacks.captureFailed) callbacks.captureFailed(callbackGeneration, frameNumber);
        if (ladderGeneration.load(std::memory_order_acquire) != callbackGeneration) return;
        bool restart = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (callbackGeneration != deviceSession->generation()) return;
            restart = noteLadderOutcomeLocked(startLadder.captureFailed(callbackGeneration, frameNumber), "capture_failed");
        }
        if (restart && callbacks.acquisitionFailed) callbacks.acquisitionFailed(callbackGeneration, 0);
    }
    void cameraStillFailed(uint64_t generation, const CameraRequest* request, const char* kind, int64_t frameNumber,
                           int reason) override {
        uint64_t tag = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (generation != deviceSession->generation()) return;
            void* provenance = nullptr;
            if (!request || request->userContext(&provenance) != ACAMERA_OK || !provenance) return;
            tag = static_cast<const CameraRequestProvenance*>(provenance)->optimizedStillRequestId;
            if (!tag) return;
            // Every failed still is logged, past the per-session cap on failure lines: it is what the bundle is for.
            diag(std::string("CAMERA_STILL_FAILED tag=") + std::to_string(tag) + " kind=" + kind +
                 " frame=" + std::to_string(frameNumber) + " reason=" + std::to_string(reason) +
                 " lens=" + control.capabilities.lensId);
            if (tag == metadata::kFullSizeDecisionRequestId) {
                // Not a capture: the still that follows is still submitted.
                if (fullSizeDecision == FullSizeDecision::Waiting) fullSizeDecision = FullSizeDecision::Failed;
                captureChanged.notify_all();
                return;
            }
            invalidateFocusKeepingAfLock(control);  // apos-fandango's 7faaa4f8: a failed still keeps AF-L's distance
            // A failed still must not leave the shutter ring spinning: a
            // pending cue (startMs 0, end -1) would otherwise never expire.
            if (tag == longExposureTag.load(std::memory_order_relaxed)) {
                longExposureTag.store(0, std::memory_order_relaxed);
                longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            }
            captureChanged.notify_all();
        }
        if (callbacks.acquisitionFailed) callbacks.acquisitionFailed(generation, tag);
    }
    void cameraDeviceFailed(uint64_t generation, bool deviceError) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (standbySession && generation == standbySession->generation()) {
                // The next lens failed while it warmed up: the switch gives it up (stillCurrent) instead of swapping
                // a dead device in.
                standbyFailed = true;
                diag("CAMERA_STANDBY_FAILED generation=" + std::to_string(generation));
                captureChanged.notify_all();
                return;
            }
            for (auto& p : parked)
                if (p->session && generation == p->session->generation()) {
                    p->failed = true;  // the next switch closes it
                    p->deviceFailed = true;
                    diag("CAMERA_PARKED_FAILED lens=" + p->lens + " generation=" + std::to_string(generation));
                    return;
                }
            if (generation != deviceSession->generation()) return;
            if (deviceError) failedDeviceGeneration = generation;
            deadDeviceGeneration = generation;
            // The restart that follows (acquisitionFailed below) uses the new step.
            (void)noteLadderOutcomeLocked(startLadder.deviceFailed(generation), "device_error");
            fullSizeSequence.fail();
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            invalidateFocusKeepingAfLock(control);  // apos-fandango's 7faaa4f8
            captureChanged.notify_all();
        }
        if (callbacks.acquisitionFailed) callbacks.acquisitionFailed(generation, 0);
    }
    void cameraSequenceEnded(uint64_t generation, int sequence, bool aborted) override {
        uint64_t failedTag = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (generation != deviceSession->generation()) return;
            const auto tag = fullSizeSequence.complete(generation, sequence);
            if (!tag) return;
            if (aborted) {
                failedTag = *tag;
                fullSizeMoreExposures = false;
                fullSizeLastExposureTimestamp = 0;
                if (*tag == longExposureTag.load(std::memory_order_relaxed)) {
                    longExposureTag.store(0, std::memory_order_relaxed);
                    longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
                }
            }
            if (deviceSession->separatePhotoSession()) {
                // The next stills of the same shot reuse the photo session; the tick restores the viewfinder.
                fullSizeLastCompleteMs = monotonicMs();
                if (aborted || !fullSizeMoreExposures) fullSizeRestorePending = true;
            } else {
                restoreViewfinderLocked();
                // A remosaic still (1x 50 MP single frame) switches the sensor mode and the HAL
                // resets the lens when the preview mode comes back; continuous AF then hunted from infinity.
                // Hold the preview at the pre-still distance for a few frames, then hand back to continuous AF.
                if (!aborted && !retainFullSizeFocus && fullSizeFocusDistance && std::isfinite(*fullSizeFocusDistance) &&
                    control.focusMode == FocusControlMode::Continuous && !control.tapAfActive &&
                    control.capabilities.manualFocusSupported) {
                    control.viewfinderFocusHold = *fullSizeFocusDistance;
                    focusHoldFramesLeft = kFocusHoldFrames;
                    diag("CAMERA_FOCUS_HOLD diopters=" + std::to_string(*fullSizeFocusDistance) +
                         " frames=" + std::to_string(kFocusHoldFrames) +
                         " sent=" + (submitRepeatingLocked() ? "1" : "0"));
                }
            }
            if (!retainFullSizeFocus || aborted) {
                fullSizeFocusDistance.reset();
                retainFullSizeFocus = false;
            }
            captureChanged.notify_all();
        }
        if (failedTag && callbacks.acquisitionFailed) callbacks.acquisitionFailed(generation, failedTag);
    }
    void cameraSessionClosed(uint64_t callbackGeneration, const void* session) override {
        std::lock_guard<std::mutex> lock(mutex);
        diag("CAMERA_NDK_SESSION_CLOSED generation=" + std::to_string(callbackGeneration));
        deviceSession->sessionClosed(callbackGeneration, session);
        // Each matches its own generation.
        if (standbySession) standbySession->sessionClosed(callbackGeneration, session);
        if (retiringSession) retiringSession->sessionClosed(callbackGeneration, session);
        for (auto& p : parked)
            if (p->session) p->session->sessionClosed(callbackGeneration, session);
    }
    void cameraCaptureCompleted(uint64_t callbackGeneration, const CameraRequest* requestCopy,
                                const ACameraMetadata* result) override {
        std::unique_lock<std::mutex> lock(mutex);
        // Seamless lens switch: the next lens's results only say it is streaming, and whether its exposure settled.
        if (standbySession && result && callbackGeneration == standbySession->generation()) {
            ++standbyResults;
            ACameraMetadata_const_entry mode{}, state{};
            const bool aeOff = ACameraMetadata_getConstEntry(result, ACAMERA_CONTROL_AE_MODE, &mode) == ACAMERA_OK &&
                               mode.count && mode.data.u8[0] == ACAMERA_CONTROL_AE_MODE_OFF;
            const bool aeDone = ACameraMetadata_getConstEntry(result, ACAMERA_CONTROL_AE_STATE, &state) == ACAMERA_OK &&
                                state.count && (state.data.u8[0] == ACAMERA_CONTROL_AE_STATE_CONVERGED ||
                                                state.data.u8[0] == ACAMERA_CONTROL_AE_STATE_LOCKED ||
                                                state.data.u8[0] == ACAMERA_CONTROL_AE_STATE_FLASH_REQUIRED);
            if (aeOff || aeDone) standbyAeSettled = true;
            captureChanged.notify_all();
            return;
        }
        // Rawr 17U fork (Dec 23, audit 10), camera 0 cut: before its swap the incoming lens's results only say when the
        // cut request's frames arrive; the lens in use's frames from that request on carry the incoming lens's
        // controls: not shown (no metadata, their RAW is trimmed unpaired) and kept out of control's applied state,
        // AF/AE and the sensitivity startup. Provenance is read only while the session that owns it is the one cutting.
        // Final review: only results of the two lenses the cut watches (a late result of a session still closing
        // may carry a provenance pointer already freed).
        if (result && logicalCutActiveLocked() &&
            (callbackGeneration == logicalCut.generation || callbackGeneration == deviceSession->generation())) {
            void* userContext = nullptr;
            const auto* provenance = requestCopy && requestCopy->userContext(&userContext) == ACAMERA_OK && userContext
                                         ? static_cast<const CameraRequestProvenance*>(userContext)
                                         : nullptr;
            const bool cutRequest = provenance && provenance->requestSerial >= logicalCut.serial;
            if (callbackGeneration == logicalCut.generation) {
                if (cutRequest && !logicalCut.seen) {
                    logicalCut.seen = true;
                    ACameraMetadata_const_entry ts{};
                    if (ACameraMetadata_getConstEntry(result, ACAMERA_SENSOR_TIMESTAMP, &ts) == ACAMERA_OK && ts.count)
                        logicalCut.seenTimestampNs = ts.data.i64[0];
                    captureChanged.notify_all();
                } else if (!cutRequest) {
                    ++logicalCut.earlyNew;
                }
                return;
            }
            // Audit 11: not while a still waits for a frame of the lens in use (it would fail on the new lens's).
            if (callbackGeneration == deviceSession->generation() && cutRequest &&
                stillCapturesInFlight().load(std::memory_order_relaxed) == 0) {
                ++logicalCut.hiddenOld;
                return;
            }
        }
        results.auditCallback(callbackGeneration, deviceSession->generation(), active,
                              bool(deviceSession->cameraContext()), result != nullptr);
        // Validate before decoding a request's borrowed provenance pointer.
        if (!active || callbackGeneration != deviceSession->generation() || !deviceSession->cameraContext() || !result)
            return;
        deviceSession->logKeyResultsOnce(result, [this](const std::string& line) { diag(line); });
        auto actions = results.process(requestCopy, result, control, deviceSession->cameraContext(),
                                       deviceSession->staticLevels(), deviceSession->captureStaticLevels(), deviceSession->hasCaptureStream(), deviceSession->sensorModeOverridden(),
                                       requests->latestSubmittedSerial());
        captureChanged.notify_all();
        if (!actions.frame) return;
        // Rawr 17U fork: on the tele, the HAL reports the 75 mm focal length and f/2.39 whatever position the optics
        // were sent to (xiaomi.zoomRatio.debug.setZoomRatioCode, 3.2 = 75 mm to 4.3 = 100 mm, 0.044 per mm as in
        // Telezoom). The frame's focal length and aperture follow the position its own result carries, from the stock
        // camera's EXIF at 75/85/90/100 mm (encoding/LensMetadata.h): EXIF and DNG name the real ones.
        // Only while the HAL still reports the 75 mm end (19.9 mm on the 17 Ultra), so a HAL that reports the real
        // focal length is never scaled twice.
        if (actions.frame->focalLengthMm && *actions.frame->focalLengthMm < 21.0f) {
            if (const auto code = deviceSession->vendorResultReal(result, "xiaomi.zoomRatio.debug.setZoomRatioCode");
                code && *code >= 3.2 && *code <= 4.31) {
                const double mm = 75.0 + (*code - 3.2) / 0.044;
                const auto zoomExif = rawrcam::encoding::teleZoomExif(mm);
                actions.frame->focalLengthMm = zoomExif.focalMm;
                actions.frame->aperture = zoomExif.fNumber;
            }
        }
        // The decision frame only fills the discarded companion: no viewfinder
        // or capture consumer may see its metadata.
        if (actions.frame->optimizedStillRequestId == metadata::kFullSizeDecisionRequestId) {
            diag("CAMERA_FULL_SIZE_DECISION_RESULT iso=" + std::to_string(actions.frame->sensitivity) +
                 " exposureNs=" + std::to_string(actions.frame->exposureTimeNs));
            if (fullSizeDecision == FullSizeDecision::Waiting) fullSizeDecision = FullSizeDecision::Seen;
            captureChanged.notify_all();
            return;
        }
        {
            // Rawr 17U fork: the OIS mode the HAL reports, logged when it changes (does a lens ignore OIS off?).
            static int lastOisResult = -2;
            static bool lastOisRequest = true;
            ACameraMetadata_const_entry oisNow{};
            const int reportedOis = ACameraMetadata_getConstEntry(result, ACAMERA_LENS_OPTICAL_STABILIZATION_MODE,
                                                                  &oisNow) == ACAMERA_OK && oisNow.count == 1
                                        ? int(oisNow.data.u8[0]) : -1;
            if (reportedOis != lastOisResult || control.oisEnabled != lastOisRequest) {
                lastOisResult = reportedOis;
                lastOisRequest = control.oisEnabled;
                diag("CAMERA_OIS_RESULT requested=" + std::string(control.oisEnabled ? "on" : "off") +
                     " result=" + (reportedOis < 0 ? std::string("missing") : std::to_string(reportedOis)) +
                     " supported=" + (control.capabilities.oisSupported ? "1" : "0") +
                     " cameraId=" + control.capabilities.cameraId);
            }
        }
        if (actions.optimizedStill && actions.frame->optimizedStillRequestId) {
            // OIS as the HAL applied it to this still (the preview's mode is copied onto the still request).
            ACameraMetadata_const_entry oisResult{};
            const bool reported = ACameraMetadata_getConstEntry(result, ACAMERA_LENS_OPTICAL_STABILIZATION_MODE,
                                                                &oisResult) == ACAMERA_OK && oisResult.count == 1;
            diag("CAMERA_STILL_OIS tag=" + std::to_string(*actions.frame->optimizedStillRequestId) +
                 " preference=" + (control.oisEnabled ? "on" : "off") +
                 " supported=" + (control.capabilities.oisSupported ? "1" : "0") +
                 " result=" + (reported ? std::to_string(oisResult.data.u8[0]) : "missing"));
        }
        // The first preview frames after the still still show the HAL's reset lens (one frame on the Xiaomi 17 Ultra):
        // keep them off the viewfinder, as Rexture's frozen preview already does for its burst.
        if (control.viewfinderFocusHold && !actions.optimizedStill &&
            focusHoldFramesLeft > kFocusHoldFrames - kFocusHoldHiddenFrames)
            actions.frame->hidePreview = true;
        if (control.viewfinderFocusHold && !control.loficCapture && !actions.optimizedStill && --focusHoldFramesLeft <= 0) {
            control.viewfinderFocusHold.reset();
            focusHoldFramesLeft = 0;
            diag(std::string("CAMERA_FOCUS_HOLD_RELEASED sent=") + (submitRepeatingLocked() ? "1" : "0"));
        }
        if (actions.optimizedStill && deviceSession->hasCaptureStream()) {
            // What the HAL reports it did with a full-size still: some vendors
            // skip the sensor switch and return the binned readout in the
            // corner of the full-size buffer.
            std::string line = "CAMERA_FULL_SIZE_RESULT tag=" +
                               std::to_string(actions.frame->optimizedStillRequestId.value_or(0)) +
                               " timestampNs=" + std::to_string(actions.frame->timestampNs);
            for (const auto& probe : gatePreset(deviceSession->stillGate()).resultProbes) {
                const auto value = deviceSession->vendorResultValue(result, probe.tag);
                line += " " + probe.tag + "=" + (value ? std::to_string(*value) : "missing");
                if (probe.alias == "seamlessMode") actions.frame->vendorSeamlessMode = value;
            }
            diag(line);
        }
        if (const uint64_t btag = flashBurstTag.load(std::memory_order_relaxed);
            btag != 0 && actions.frame->optimizedStillRequestId == btag) {
            diag("CAMERA_FLASH_BURST_FRAME tag=" + std::to_string(btag) + " flashState=" + std::to_string(actions.frame->flashState) +
                 " exposureNs=" + std::to_string(actions.frame->exposureTimeNs) +
                 " iso=" + std::to_string(actions.frame->sensitivity) +
                 " timestampNs=" + std::to_string(actions.frame->timestampNs));
        }
        if (const uint64_t ftag = flashFrameTag.load(std::memory_order_relaxed); ftag != 0) {
            const int32_t fs = actions.frame->flashState;
            const bool tagged = actions.frame->optimizedStillRequestId == ftag;
            // Only the still's own frame (still-capture intent): pre-flash frames report FIRED too (Dec 5 log).
            const bool lit = (fs == ACAMERA_FLASH_STATE_FIRED || fs == ACAMERA_FLASH_STATE_PARTIAL) &&
                             (tagged || actions.frame->captureIntent == ACAMERA_CONTROL_CAPTURE_INTENT_STILL_CAPTURE);
            if (lit) {
                actions.frame->optimizedStillRequestId = ftag;
                flashFrameTag.store(0, std::memory_order_relaxed);
                diag("CAMERA_FLASH_FRAME tag=" + std::to_string(ftag) + " lit=1 wasTagged=" + std::to_string(tagged ? 1 : 0) +
                     " flashState=" + std::to_string(fs) + " timestampNs=" + std::to_string(actions.frame->timestampNs));
            } else if (tagged) {
                if (std::chrono::steady_clock::now() < flashFrameDeadline) {
                    actions.frame->optimizedStillRequestId.reset();
                    diag("CAMERA_FLASH_FRAME tag=" + std::to_string(ftag) + " lit=0 skip=1 flashState=" + std::to_string(fs));
                } else {
                    flashFrameTag.store(0, std::memory_order_relaxed);
                    diag("CAMERA_FLASH_FRAME tag=" + std::to_string(ftag) + " lit=0 keep=1 flashState=" + std::to_string(fs));
                }
            } else if (std::chrono::steady_clock::now() >= flashFrameDeadline + std::chrono::milliseconds(1500)) {
                flashFrameTag.store(0, std::memory_order_relaxed);
                diag("CAMERA_FLASH_FRAME tag=" + std::to_string(ftag) + " expired=1");
            }
        }
        const uint64_t longTag = longExposureTag.load(std::memory_order_relaxed);
        // Freeze the viewfinder on the press until a single long frame is in,
        // and never show it (burst frames must reach the ZSL ring).
        if (longTag != 0 && longExposureHidesPreview.load(std::memory_order_relaxed)) actions.frame->hidePreview = true;
        if (const uint64_t tag = longTag; tag != 0 && actions.frame->optimizedStillRequestId == tag &&
                                              longExposureFramesLeft.fetch_sub(1, std::memory_order_relaxed) <= 1) {
            // Honored when the sensor reports the shutter and the frame took
            // about that long; a HAL that clamps returns early.
            const auto requested = longExposureNs.load(std::memory_order_relaxed);
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - longExposureSubmitted)
                                       .count();
            const bool honored = actions.frame->exposureTimeNs >= requested * 9 / 10 &&
                                 elapsedMs * 1'000'000LL >= requested * 8 / 10;
            diag("CAMERA_LONG_EXPOSURE_RESULT tag=" + std::to_string(tag) + " requestedNs=" + std::to_string(requested) +
                 " reportedNs=" + std::to_string(actions.frame->exposureTimeNs) +
                 " iso=" + std::to_string(actions.frame->sensitivity) + " elapsedMs=" + std::to_string(elapsedMs) +
                 " honored=" + std::to_string(honored ? 1 : 0));
            lastLongExposureHonored.store(honored ? 1 : 0, std::memory_order_relaxed);
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
        }
        if (actions.fallbackToAuto) {
            // A HAL S/I priority that ignores the user's axis (17U 1x: ISO priority keeps the HAL's own ISO)
            // falls back to rawr's app-side priority when it can run, so the lock holds; otherwise Auto.
            const auto failed = control.exposureMode;
            const bool coordinateKnown =
                results.sensitivityReportedPerRequest().has_value() || !deviceSession->sensorModeOverridden();
            const bool rawrPriority =
                rawrAeConfig.enabled && control.capabilities.manualExposureSupported && coordinateKnown;
            // Results still in flight from the HAL-priority requests may report the same violation once more:
            // after the demotion they are ignored instead of dropping the lock.
            if (rawrPriority && failed == ExposureControlMode::IsoPriority) {
                if (halIsoPriority) {
                    halIsoPriority = false;
                    applyAePriorityPreferenceLocked();
                    diag("CAMERA_AE_PRIORITY_HAL_DEMOTED axis=iso cameraId=" + control.capabilities.cameraId +
                         " now=app_priority");
                }
            } else if (rawrPriority && failed == ExposureControlMode::ShutterPriority) {
                if (halShutterPriority) {
                    halShutterPriority = false;
                    applyAePriorityPreferenceLocked();
                    diag("CAMERA_AE_PRIORITY_HAL_DEMOTED axis=shutter cameraId=" + control.capabilities.cameraId +
                         " now=app_priority");
                }
            } else {
                control.exposureMode = ExposureControlMode::Auto;
            }
            submitRepeatingLocked();
        }
        if (actions.manualWbSeeded) {
            diag(std::string("CAMERA_WB_MANUAL_SEEDED sent=") + (submitRepeatingLocked() ? "1" : "0"));
        }
        if (actions.expectedStillFocus && actions.frame->optimizedStillRequestId) {
            const auto observed = actions.frame->focusDistanceDiopters;
            const auto tag = *actions.frame->optimizedStillRequestId;
            diag("CAMERA_STILL_FOCUS_RESULT tag=" + std::to_string(tag) +
                 " requested=" + std::to_string(*actions.expectedStillFocus) +
                 " observed=" + (observed ? std::to_string(*observed) : "missing") +
                 " requestAfMode=" + std::to_string(actions.requestAfMode.value_or(255)) +
                 " resultAfMode=" + std::to_string(actions.resultAfMode.value_or(255)) +
                 " lensState=" + std::to_string(actions.resultLensState.value_or(255)));
            if (observed && !focusDistanceMatches(*observed, *actions.expectedStillFocus))
                diag("CAMERA_STILL_FOCUS_DIFFERENCE tag=" + std::to_string(tag) + " action=keep_frame");
        }
        if (!actions.optimizedStill) steerAfToFacesLocked();
        const auto& frame = *actions.frame;
        if (frame.sceneFlicker == ACAMERA_STATISTICS_SCENE_FLICKER_50HZ ||
            frame.sceneFlicker == ACAMERA_STATISTICS_SCENE_FLICKER_60HZ)
            lastSceneFlicker.store(frame.sceneFlicker, std::memory_order_relaxed);
        const bool autoSettled = frame.aeMode > ACAMERA_CONTROL_AE_MODE_OFF &&
            (frame.aeState == ACAMERA_CONTROL_AE_STATE_CONVERGED ||
             frame.aeState == ACAMERA_CONTROL_AE_STATE_LOCKED ||
             frame.aeState == ACAMERA_CONTROL_AE_STATE_FLASH_REQUIRED || frame.aeState < 0);
        lastAeState.store(frame.aeState, std::memory_order_relaxed);
        const bool wasReady = sensitivityStartup.finished();
        syncSensitivityCacheLocked();
        const auto decision = sensitivityStartup.observe(frame, sensitivityProbeEligibleLocked(),
            results.sensitivityReportedPerRequest().has_value(), autoSettled, SensitivityProbeStartup::Clock::now());
        actions.frame->suppressPreview = decision.suppressPreview;
        if (decision.requestProbe && !probeSensitivityCoordinateLocked()) sensitivityStartup.submissionFailed();
        if (frame.optimizedStillRequestId == metadata::kSensitivityProbeRequestId)
            diag("CAMERA_SENSITIVITY_PROBE_RESULT requested=" + std::to_string(frame.requestedSensitivity.value_or(0)) +
                 " reported=" + std::to_string(frame.sensitivity) + " ratio=" +
                 std::to_string(results.sensitivityReportedPerRequest().value_or(0.0)));
        if (!wasReady && sensitivityStartup.finished())
            diag("CAMERA_CALIBRATION_PREVIEW_READY timeout=" + std::to_string(sensitivityStartup.timedOut()) +
                 " timestampNs=" + std::to_string(frame.timestampNs));
        lock.unlock();
        if (callbacks.submitMetadata) (void)callbacks.submitMetadata(*actions.frame);
        lock.lock();
        if (!active || callbackGeneration != deviceSession->generation()) return;
    }

    bool stillMetadataReady() {
        std::lock_guard<std::mutex> lock(mutex);
        return !fullSizeSequence.failed() && !photoSessionBusyLocked() && deviceSession->request() && deviceSession->session() &&
               deviceSession->cameraContext();
    }

    CameraControlState getControlState() const {
        std::lock_guard<std::mutex> lock(mutex);
        CameraControlState snapshot = control;
        snapshot.capabilities.profileError = profileError;
        // From apos-fandango's Rawr X14U (91ead44f, Dec 19): AF-L held by distance has AF off, so no AF result ever
        // refreshes it; its state is the lock's own, never stale (the AF-L square pulsed orange while the lens held).
        if (!control.afLockHoldDiopters &&
            (control.focusObservedEpoch != control.focusEpoch || control.focusObservedAtMs <= 0 ||
             monotonicMs() - control.focusObservedAtMs > 1500))
            snapshot.afState.reset();
        snapshot.videoMode = cadencePolicy.videoMode();
        snapshot.videoPreviewFps = cadencePolicy.videoFps();
        if (const auto deferred = deferredCaptureExposureLocked()) {
            snapshot.deferredCaptureExposureNs = deferred->exposureTimeNs;
            const double ratio = results.sensitivityReportedPerRequest().value_or(1.0);
            snapshot.deferredCaptureReportedSensitivity = int32_t(std::llround(deferred->sensitivity * ratio));
        }
        snapshot.fullSizeCaptureSerial = fullSizeCaptureSerial;
        snapshot.fullSizeLastExposureTimestamp = fullSizeSequence.failed() ? 0 : fullSizeLastExposureTimestamp;
        const auto exposureEnd = longExposureEndMs.load(std::memory_order_relaxed);
        snapshot.fullSizeExposurePending = !fullSizeSequence.failed() &&
            ((fullSizeSequence.busy() && (exposureEnd < 0 || monotonicMs() < exposureEnd)) ||
             fullSizeMoreExposures);
        snapshot.longExposureNs = longExposureNs.load(std::memory_order_relaxed);
        snapshot.longExposureStartMs = longExposureStartMs.load(std::memory_order_relaxed);
        snapshot.longExposureTotalMs = longExposureTotalMs.load(std::memory_order_relaxed);
        // Exposure over: the frame is in the sensor's hands no longer; the
        // result (and the viewfinder freeze) may still be on its way.
        if (const int64_t end = longExposureEndMs.load(std::memory_order_relaxed); end >= 0 && monotonicMs() >= end)
            snapshot.longExposureStartMs = -1;
        snapshot.lastLongExposureHonored = lastLongExposureHonored.load(std::memory_order_relaxed);
        snapshot.requestedShutterAngleDegrees = cadencePolicy.shutterAngle();
        snapshot.shutterAngleChoices = cadencePolicy.shutterChoices(control.capabilities.exposureTimeMinNs,
                                                                    control.capabilities.exposureTimeMaxNs);
        publishWhiteBalanceEstimate(snapshot);
        return snapshot;
    }

    bool setExposureModeValue(ExposureControlMode mode) {
        std::unique_lock<std::mutex> lock(mutex);
        if (mode == ExposureControlMode::Manual && !control.capabilities.manualExposureSupported) {
            diag("CAMERA_CONTROL_REQUEST exposureMode=M rejected=unsupported");
            return false;
        }
        if (mode == ExposureControlMode::ShutterPriority && !control.capabilities.shutterPrioritySupported) {
            diag("CAMERA_CONTROL_REQUEST exposureMode=S rejected=unsupported");
            return false;
        }
        if (mode == ExposureControlMode::IsoPriority && !control.capabilities.isoPrioritySupported) {
            diag("CAMERA_CONTROL_REQUEST exposureMode=I rejected=unsupported");
            return false;
        }
        const auto sensitivityReportedPerRequest = results.sensitivityReportedPerRequest();
        if (mode != ExposureControlMode::Auto && control.exposureMode != mode) {
            // Seed application-owned axes from the most recently applied exposure.
            // Shutter is already in one coordinate. Sensitivity may not be: a
            // vendor sensor mode (e.g. DCG) can report roughly 8x the request coordinate, so convert it through the
            // provenance-learned ratio instead of copying CaptureResult ISO verbatim.
            // An axis the previous mode already owned keeps the user's value:
            // past the viewfinder cap the applied shutter is the cap, not theirs.
            const auto previous = control.exposureMode;
            const bool ownedShutter =
                previous == ExposureControlMode::Manual || previous == ExposureControlMode::ShutterPriority;
            const bool ownedIso = previous == ExposureControlMode::Manual || previous == ExposureControlMode::IsoPriority;
            if (control.appliedExposureTimeNs && !ownedShutter) {
                control.requestedExposureTimeNs =
                    std::clamp(*control.appliedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                               control.capabilities.exposureTimeMaxNs);
            }
            if ((mode == ExposureControlMode::Manual || mode == ExposureControlMode::IsoPriority) &&
                control.appliedSensitivity && !ownedIso) {
                if (sensitivityReportedPerRequest && *sensitivityReportedPerRequest > 0.0) {
                    const auto inferredRequestSensitivity = static_cast<int32_t>(std::llround(
                        static_cast<double>(*control.appliedSensitivity) / *sensitivityReportedPerRequest));
                    control.requestedSensitivity =
                        std::clamp(inferredRequestSensitivity, control.capabilities.sensitivityMin,
                                   control.capabilities.sensitivityMax);
                    diag("CAMERA_SENSITIVITY_COORDINATE_SEED reported=" + std::to_string(*control.appliedSensitivity) +
                         " request=" + std::to_string(control.requestedSensitivity) +
                         " reportedPerRequest=" + std::to_string(*sensitivityReportedPerRequest));
                } else if (!deviceSession->sensorModeOverridden()) {
                    control.requestedSensitivity =
                        std::clamp(*control.appliedSensitivity, control.capabilities.sensitivityMin,
                                   control.capabilities.sensitivityMax);
                } else {
                    diag("CAMERA_SENSITIVITY_COORDINATE_SEED retainedRequest=" +
                         std::to_string(control.requestedSensitivity) + " reported=" +
                         std::to_string(*control.appliedSensitivity) + " reportedPerRequest=unavailable sensorModeKeys=on");
                }
            }
        }
        control.exposureMode = mode;
        if (mode != ExposureControlMode::Auto) control.spotAeActive = false;
        if (mode == ExposureControlMode::Manual || mode == ExposureControlMode::ShutterPriority) {
            cadencePolicy.bindShutter(control.requestedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                                      control.capabilities.exposureTimeMaxNs);
            applyHeldShutterLocked();
        }
        const char* modeName = mode == ExposureControlMode::Manual            ? "M"
                               : mode == ExposureControlMode::ShutterPriority ? "S"
                               : mode == ExposureControlMode::IsoPriority     ? "I"
                                                                              : "A";
        diag(std::string("CAMERA_CONTROL_REQUEST exposureMode=") + modeName);
        // Auto <-> M moves the frame-rate range, which beside a parked lens crashed the 17U's provider:
        // submitRepeatingLocked holds it back, and the lens in use restarts alone here (Night, AEB and bracket preview
        // post their manual values right after: they must land on the restarted lens), once a lens just parked has
        // run a moment (waitBeside: a tele closed ~0.1 s after it started crashed the provider).
        if (!submitRepeatingLocked() && fpsRestartPending && !parked.empty() && active && !starting &&
            !captureBusyLocked() && !cadencePolicy.recording()) {
            fpsRestartPending = false;
            restartCurrentLensLocked(lock, "CAMERA_PARKED_MODE_RESTART", /*waitBeside=*/true, /*rangeRestart=*/true);
        }
        return true;
    }
    void setManualExposure(int64_t value) {
        std::lock_guard<std::mutex> lock(mutex);
        cadencePolicy.clearShutterAngle();
        control.requestedExposureTimeNs = cadencePolicy.heldExposure(value, control.capabilities.exposureTimeMinNs,
                                                                     control.capabilities.exposureTimeMaxNs);
        diag("CAMERA_CONTROL_REQUEST shutterNs=" + std::to_string(control.requestedExposureTimeNs));
        submitRepeatingLocked();
    }
    void setManualIso(int32_t value) {
        std::lock_guard<std::mutex> lock(mutex);
        if (control.capabilities.sensitivityMax > 0)
            control.requestedSensitivity =
                std::clamp(value, control.capabilities.sensitivityMin, control.capabilities.sensitivityMax);
        diag("CAMERA_CONTROL_REQUEST sensitivity=" + std::to_string(control.requestedSensitivity));
        submitRepeatingLocked();
    }
    // Per-camera control intent kept across app restarts. One line per physical camera:
    // "id mode shutterNs iso evSteps wbMode tempK tint focusMode focusNormalized".
    std::string exportCameraControlsText() {
        std::lock_guard<std::mutex> lock(mutex);
        auto all = controlByCamera;
        if (!control.capabilities.cameraId.empty()) all[control.capabilities.cameraId] = control;
        // "*" = the shared intent (the open camera's, else the one restored at start).
        if (!control.capabilities.cameraId.empty()) all["*"] = control;
        else if (sharedStartIntent) all["*"] = *sharedStartIntent;
        std::ostringstream out;
        for (const auto& [id, c] : all) {
            if (id.empty() || id.find_first_of(" \t\n") != std::string::npos) continue;
            out << id << ' ' << static_cast<int>(c.exposureMode) << ' ' << c.requestedExposureTimeNs << ' '
                << c.requestedSensitivity << ' ' << c.requestedEvSteps << ' ' << static_cast<int>(c.whiteBalanceMode)
                << ' ' << c.requestedWhiteBalanceTemperatureK << ' ' << c.requestedWhiteBalanceTint << ' '
                << static_cast<int>(c.focusMode) << ' ' << c.requestedManualFocusNormalized << '\n';
        }
        return out.str();
    }
    // Before the first camera opens: fills the per-camera memory the start path restores from.
    // applyOpen (UNDO after a reset) also puts the open camera's line back on the live session.
    void importCameraControlsText(const std::string& text, bool applyOpen) {
        std::lock_guard<std::mutex> lock(mutex);
        std::optional<CameraControlState> openLine;
        std::istringstream in(text);
        std::string line;
        int count = 0;
        while (std::getline(in, line)) {
            std::istringstream fields(line);
            std::string id;
            int mode = 0, wb = 0, focus = 0;
            CameraControlState c;
            if (!(fields >> id >> mode >> c.requestedExposureTimeNs >> c.requestedSensitivity >> c.requestedEvSteps >> wb >>
                  c.requestedWhiteBalanceTemperatureK >> c.requestedWhiteBalanceTint >> focus >>
                  c.requestedManualFocusNormalized))
                continue;
            if (id.empty()) continue;
            if (id == "*") {
                c.exposureMode = mode >= 0 && mode <= 3 ? static_cast<ExposureControlMode>(mode) : ExposureControlMode::Auto;
                c.whiteBalanceMode = wb >= 1 && wb <= 255 ? static_cast<WhiteBalanceControlMode>(wb) : WhiteBalanceControlMode::Auto;
                // Focus belongs to one lens: the shared start intent opens with continuous AF.
                c.focusMode = FocusControlMode::Continuous;
                if (control.capabilities.cameraId.empty()) sharedStartIntent = c;
                continue;
            }
            c.exposureMode = mode >= 0 && mode <= 3 ? static_cast<ExposureControlMode>(mode) : ExposureControlMode::Auto;
            c.whiteBalanceMode = wb >= 1 && wb <= 255 ? static_cast<WhiteBalanceControlMode>(wb) : WhiteBalanceControlMode::Auto;
            // A tap-AF lock has no tap point after a restart: continuous AF instead.
            c.focusMode = focus == static_cast<int>(FocusControlMode::Manual) ? FocusControlMode::Manual
                                                                              : FocusControlMode::Continuous;
            if (!std::isfinite(c.requestedManualFocusNormalized)) c.requestedManualFocusNormalized = 1.0f;
            // The open camera keeps its live state unless this is an UNDO.
            if (id == control.capabilities.cameraId) {
                if (applyOpen) openLine = c;
                continue;
            }
            controlByCamera[id] = c;
            ++count;
        }
        diag("CAMERA_CONTROL_INTENT_IMPORTED cameras=" + std::to_string(count) +
             " open=" + (openLine ? "applied" : "kept"));
        if (openLine) applyControlIntentLocked(*openLine);
    }
    void applyControlIntentLocked(const CameraControlState& s) {
        const auto& caps = control.capabilities;
        const auto mode = s.exposureMode;
        const bool modeSupported = mode == ExposureControlMode::Auto ||
                                   (mode == ExposureControlMode::Manual && caps.manualExposureSupported) ||
                                   (mode == ExposureControlMode::ShutterPriority && caps.shutterPrioritySupported) ||
                                   (mode == ExposureControlMode::IsoPriority && caps.isoPrioritySupported);
        control.exposureMode = modeSupported ? mode : ExposureControlMode::Auto;
        control.requestedExposureTimeNs = std::clamp(s.requestedExposureTimeNs, caps.exposureTimeMinNs,
                                                     std::max(caps.exposureTimeMinNs, caps.exposureTimeMaxNs));
        control.requestedSensitivity =
            std::clamp(s.requestedSensitivity, caps.sensitivityMin, std::max(caps.sensitivityMin, caps.sensitivityMax));
        control.requestedEvSteps =
            std::clamp(s.requestedEvSteps, std::min(caps.evMinSteps, caps.evMaxSteps), caps.evMaxSteps);
        if (control.exposureMode == ExposureControlMode::Manual ||
            control.exposureMode == ExposureControlMode::ShutterPriority) {
            cadencePolicy.bindShutter(control.requestedExposureTimeNs, caps.exposureTimeMinNs, caps.exposureTimeMaxNs);
            applyHeldShutterLocked();
        }
        if (requestWhiteBalanceMode(control, s.whiteBalanceMode, control.whiteBalanceRequestId) &&
            s.whiteBalanceMode == WhiteBalanceControlMode::ManualTempTint) {
            control.requestedWhiteBalanceTemperatureK = std::clamp(s.requestedWhiteBalanceTemperatureK, 2000, 10000);
            control.requestedWhiteBalanceTint = std::clamp(s.requestedWhiteBalanceTint, -50, 50);
        }
        if (focusControls.requestMode(control, s.focusMode, control.focusRequestId) &&
            s.focusMode == FocusControlMode::Manual)
            control.requestedManualFocusNormalized = std::clamp(s.requestedManualFocusNormalized, 0.0f, 1.0f);
        diag("CAMERA_CONTROL_INTENT_RESTORED source=undo cameraId=" + caps.cameraId +
             " exposureMode=" + std::to_string(static_cast<int>(control.exposureMode)) +
             " sensitivity=" + std::to_string(control.requestedSensitivity));
        submitRepeatingLocked();
    }
    // Back to automatic exposure, WB and focus: the open camera, or every camera.
    void setSharedControlsValue(bool shared) {
        std::lock_guard<std::mutex> lock(mutex);
        sharedControls = shared;
        diag(std::string("CAMERA_CONTROL_MEMORY mode=") + (shared ? "shared" : "per_camera"));
    }
    void resetCameraControlsValue(bool allCameras) {
        std::lock_guard<std::mutex> lock(mutex);
        // Shared memory has one set: a reset is always for every camera.
        if (allCameras || sharedControls) {
            controlByCamera.clear();
            sharedStartIntent.reset();
        }
        const std::string id = control.capabilities.cameraId;
        if (id.empty()) return;
        controlByCamera.erase(id);
        const auto& caps = control.capabilities;
        control.exposureMode = ExposureControlMode::Auto;
        cadencePolicy.clearShutterAngle();
        control.requestedSensitivity =
            std::clamp(100, caps.sensitivityMin, std::max(caps.sensitivityMin, caps.sensitivityMax));
        control.requestedExposureTimeNs = std::clamp<int64_t>(
            10'000'000, caps.exposureTimeMinNs, std::max(caps.exposureTimeMinNs, caps.exposureTimeMaxNs));
        control.requestedEvSteps = std::clamp(0, std::min(caps.evMinSteps, caps.evMaxSteps), caps.evMaxSteps);
        requestWhiteBalanceMode(control, WhiteBalanceControlMode::Auto, control.whiteBalanceRequestId);
        focusControls.requestMode(control, FocusControlMode::Continuous, control.focusRequestId);
        diag(std::string("CAMERA_CONTROL_INTENT_RESET cameraId=") + id + " all=" + (allCameras ? "true" : "false"));
        submitRepeatingLocked();
    }
    void setEvSteps(int32_t value) {
        std::lock_guard<std::mutex> lock(mutex);
        control.requestedEvSteps = std::clamp(value, control.capabilities.evMinSteps, control.capabilities.evMaxSteps);
        diag("CAMERA_CONTROL_REQUEST evSteps=" + std::to_string(control.requestedEvSteps));
        submitRepeatingLocked();
    }
    // Rawr 17U fork: the tele's optical zoom position (CameraDeviceSession::setOpticalZoomCode); <= 0 gives the
    // lens profile's value back at the next session.
    void setOpticalZoomCode(double code) {
        std::lock_guard<std::mutex> lock(mutex);
        opticalZoomCode = code > 0 ? std::optional<double>(code) : std::nullopt;
        deviceSession->setOpticalZoomCode(opticalZoomCode);
        // Parked lenses get it too (sent when each is back in use): Kotlin sends a code only when it changes.
        for (auto& p : parked)
            if (p->session) p->session->setOpticalZoomCode(opticalZoomCode);
        const bool applied = code > 0 && deviceSession->applyOpticalZoomCode([this](const std::string& line) { diag(line); });
        std::ostringstream line;
        line << "CAMERA_CONTROL_REQUEST opticalZoomCode=" << code << " applied=" << (applied ? "true" : "false");
        diag(line.str());
        if (applied) submitRepeatingLocked();
    }
    float evStepEvLocked() const {
        const auto& caps = control.capabilities;
        return caps.evStepDenominator > 0 && caps.evStepNumerator > 0
                   ? float(caps.evStepNumerator) / float(caps.evStepDenominator)
                   : 0.0f;
    }
    // Frame-lane requests land here; the camera lane applies them on its tick.
    std::atomic<float> pendingHdrHeadroomEv{0.0f};
    void applyHdrHeadroomLocked() {
        // Stills only: video keeps Camera2 AE exposure.
        const bool video = control.videoMode || control.recordingFps > 0;
        const float ev = video ? 0.0f : pendingHdrHeadroomEv.load(std::memory_order_relaxed);
        const float step = evStepEvLocked();
        const int32_t target =
            step > 0.0f ? std::clamp(int32_t(std::lround(std::min(0.0f, ev) / step)),
                                     control.capabilities.evMinSteps - control.capabilities.evMaxSteps, 0)
                        : 0;
        if (target == control.hdrHeadroomSteps) return;
        // Glide at most 0.2 EV per tick (100 ms): each step re-converges AE a
        // little instead of all at once; the viewfinder normalizes per frame.
        const int32_t maxStep = step > 0.0f ? std::max(1, int32_t(std::lround(0.2f / step))) : 1;
        const int32_t steps = control.hdrHeadroomSteps +
                              std::clamp(target - control.hdrHeadroomSteps, -maxStep, maxStep);
        control.previousHdrHeadroomSteps = control.hdrHeadroomSteps;
        control.hdrHeadroomSteps = steps;
        if (steps == target) diag("CAMERA_CONTROL_REQUEST hdrHeadroomSteps=" + std::to_string(steps));
        if (control.exposureMode == ExposureControlMode::Auto && deviceSession->request() && deviceSession->session())
            submitRepeatingLocked();
        else
            publishHeadroomLocked();
    }
    // Rawr 17U fork, adaptive LOFIC exposure. The LOFIC lens's Long is ~1 stop noisier than the 1x DCG at the same
    // exposure (measured 28/11: SNR 0.72x at every level), while its Short keeps ~6.8 EV above the Long's clip. In
    // Auto exposure this adds EV while the Short's bright end (99.9th percentile) stays at least kLoficShortMarginEv
    // below its clip, up to a cap (debug.rawr.lofic_ev_cap, default 1 EV, 0..3): cleaner shadows, highlights kept.
    static constexpr float kLoficShortMarginEv = 1.0f;
    float loficBiasTargetEv = 0.0f;
    std::atomic<int32_t> publishedLoficBiasSteps{0};
    static float loficEvCap() {
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get("debug.rawr.lofic_ev_cap", value) > 0) {
            const float cap = std::strtof(value, nullptr);
            if (std::isfinite(cap)) return std::clamp(cap, 0.0f, 3.0f);
        }
        return 1.0f;
    }
    void applyLoficBiasLocked() {
        const float step = evStepEvLocked();
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        const auto headroom = imaging::LoficGrab::instance().shortHeadroomEv(now);
        const bool eligible = headroom && step > 0.0f && control.exposureMode == ExposureControlMode::Auto &&
                              !control.rawrAeActive && !control.videoMode && control.recordingFps <= 0;
        float target = 0.0f;
        if (eligible) {
            // The measured headroom already includes the bias in effect: move by what is left above the margin.
            const float current = float(control.loficBiasSteps) * step;
            const float wanted = std::clamp(current + *headroom - kLoficShortMarginEv, 0.0f, loficEvCap());
            // Hysteresis: keep the last target unless the scene moved by a third of a stop or more.
            target = std::abs(wanted - loficBiasTargetEv) >= 0.34f ? wanted : loficBiasTargetEv;
            // Never past the margin, whatever the hysteresis kept.
            target = std::min(target, std::max(0.0f, current + *headroom - kLoficShortMarginEv));
        }
        loficBiasTargetEv = target;
        const int32_t room = std::max(0, control.capabilities.evMaxSteps - control.requestedEvSteps);
        const int32_t targetSteps = std::min(room, int32_t(std::floor(target / std::max(step, 1e-3f) + 1e-3f)));
        if (targetSteps == control.loficBiasSteps) return;
        // Up gently (0.2 EV per 100 ms tick), down at once so a bright light never clips while AE follows.
        const int32_t maxUp = std::max(1, int32_t(std::lround(0.2f / std::max(step, 1e-3f))));
        const int32_t steps = targetSteps < control.loficBiasSteps
                                  ? targetSteps
                                  : control.loficBiasSteps + std::min(targetSteps - control.loficBiasSteps, maxUp);
        control.loficBiasSteps = steps;
        publishedLoficBiasSteps.store(steps, std::memory_order_relaxed);
        std::ostringstream line;
        line << "LOFIC_EV_BIAS steps=" << steps << " ev=" << float(steps) * step << " target=" << target
             << " shortHeadroom=" << (headroom ? *headroom : -1.0f) << " cap=" << loficEvCap();
        diag(line.str());
        if (control.exposureMode == ExposureControlMode::Auto && deviceSession->request() && deviceSession->session())
            submitRepeatingLocked();
        else
            publishHeadroomLocked();
    }
    // EV the LOFIC bias added to this frame (its reported compensation steps above the user's), for the viewfinder.
    float loficBiasEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const {
        if (!appliedSteps || aeMode == ACAMERA_CONTROL_AE_MODE_OFF || !imaging::LoficGrab::instance().active()) return 0.0f;
        const int32_t user = publishedUserEvSteps.load(std::memory_order_relaxed);
        return float(std::max(0, *appliedSteps - user)) * publishedEvStepEv.load(std::memory_order_relaxed);
    }
    // Lock-free mirror for the per-frame lift (the frame lane must not wait
    // on camera calls holding mutex). Published whenever these inputs change.
    std::atomic<int32_t> publishedUserEvSteps{0};
    std::atomic<int32_t> publishedHeadroomFloorSteps{0};
    std::atomic<float> publishedEvStepEv{0.0f};
    void publishHeadroomLocked() {
        publishedUserEvSteps.store(
            std::clamp(control.requestedEvSteps, control.capabilities.evMinSteps, control.capabilities.evMaxSteps),
            std::memory_order_relaxed);
        publishedHeadroomFloorSteps.store(std::min(control.hdrHeadroomSteps, control.previousHdrHeadroomSteps),
                                          std::memory_order_relaxed);
        publishedEvStepEv.store(evStepEvLocked(), std::memory_order_relaxed);
    }
    float hdrHeadroomEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const {
        const int32_t floor = publishedHeadroomFloorSteps.load(std::memory_order_relaxed);
        if (floor >= 0 || !appliedSteps || aeMode == ACAMERA_CONTROL_AE_MODE_OFF) return 0.0f;
        const int32_t user = publishedUserEvSteps.load(std::memory_order_relaxed);
        return float(std::clamp(*appliedSteps - user, floor, 0)) * publishedEvStepEv.load(std::memory_order_relaxed);
    }
    bool setWhiteBalanceModeValue(WhiteBalanceControlMode mode, int64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        const bool accepted = requestWhiteBalanceMode(control, mode, requestId);
        diag("CAMERA_CONTROL_REQUEST wbMode=" + std::to_string(static_cast<int>(mode)) +
             " accepted=" + (accepted ? "true" : "false"));
        if (accepted) submitRepeatingLocked();
        return accepted;
    }
    void setWhiteBalanceTempTint(int32_t temperatureK, int32_t tint, int32_t editedAxes, int64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        const bool accepted = requestWhiteBalanceTempTint(control, temperatureK, tint, editedAxes, requestId);
        diag("CAMERA_CONTROL_REQUEST wbTempK=" + std::to_string(control.requestedWhiteBalanceTemperatureK) +
             " wbTint=" + std::to_string(control.requestedWhiteBalanceTint) +
             " accepted=" + (accepted ? "true" : "false"));
        if (accepted) submitRepeatingLocked();
    }
    bool pickWhiteBalance(float ratioR, float ratioB) {
        std::lock_guard<std::mutex> lock(mutex);
        const bool accepted = requestWhiteBalancePick(control, ratioR, ratioB);
        diag("CAMERA_CONTROL_REQUEST wbPick ratioR=" + std::to_string(ratioR) + " ratioB=" + std::to_string(ratioB) +
             " tempK=" + std::to_string(control.requestedWhiteBalanceTemperatureK) +
             " tint=" + std::to_string(control.requestedWhiteBalanceTint) +
             " accepted=" + (accepted ? "true" : "false"));
        if (accepted) submitRepeatingLocked();
        return accepted;
    }
    void setWhiteBalanceLockedValue(int32_t temperatureK, int32_t tint, int64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        const bool accepted = requestWhiteBalanceLocked(control, temperatureK, tint, requestId);
        diag("CAMERA_CONTROL_REQUEST wbLocked tempK=" + std::to_string(control.requestedWhiteBalanceTemperatureK) +
             " tint=" + std::to_string(control.requestedWhiteBalanceTint) +
             " accepted=" + (accepted ? "true" : "false"));
        if (accepted) submitRepeatingLocked();
    }
    void applyAePriorityPreferenceLocked() {
        // rawr AE solves S/I itself wherever the sensor takes manual exposure,
        // once the request ISO coordinate is known (calibrated when keys apply).
        const bool coordinateKnown =
            results.sensitivityReportedPerRequest().has_value() || !deviceSession->sensorModeOverridden();
        const bool rawrPriority =
            rawrAeConfig.enabled && control.capabilities.manualExposureSupported && coordinateKnown;
        control.capabilities.shutterPrioritySupported = (halShutterPriority || rawrPriority) && !aePriorityDisabledPreference;
        control.capabilities.isoPrioritySupported = (halIsoPriority || rawrPriority) && !aePriorityDisabledPreference;
        control.capabilities.halShutterPrioritySupported = halShutterPriority && !aePriorityDisabledPreference;
        control.capabilities.halIsoPrioritySupported = halIsoPriority && !aePriorityDisabledPreference;
    }
    void setAePriorityDisabledValue(bool disabled) {
        std::lock_guard<std::mutex> lock(mutex);
        if (aePriorityDisabledPreference == disabled) return;
        aePriorityDisabledPreference = disabled;
        applyAePriorityPreferenceLocked();
        // A running S/I mode the HAL may no longer own drops to Auto, as on restore.
        const bool priorityMode = control.exposureMode == ExposureControlMode::ShutterPriority ||
                                  control.exposureMode == ExposureControlMode::IsoPriority;
        if (disabled && priorityMode) control.exposureMode = ExposureControlMode::Auto;
        diag(std::string("CAMERA_AE_PRIORITY_PREFERENCE disabled=") + (disabled ? "true" : "false"));
        submitRepeatingLocked();
    }
    void setFaceDetectionEnabledValue(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex);
        if (faceDetectionPreference == enabled) return;
        faceDetectionPreference = enabled;
        control.faceDetectionEnabled = enabled;
        if (!enabled) control.faceDetections.clear();
        diag(std::string("CAMERA_FACE_DETECTION enabled=") + (enabled ? "true" : "false"));
        submitRepeatingLocked();
    }
    void setOisEnabledValue(bool enabled) {
        std::lock_guard<std::mutex> lock(mutex);
        oisEnabledPreference = enabled;
        control.oisEnabled = enabled;
        // Unknown until a result shows the new mode: a recording starting meanwhile must not trust the old one.
        rawrcam::geometry::stabilizerOisReported().store(-1, std::memory_order_relaxed);
        diag(std::string("CAMERA_OIS_PREFERENCE enabled=") + (enabled ? "true" : "false") +
             " supported=" + (control.capabilities.oisSupported ? "true" : "false"));
        submitRepeatingLocked();
    }

    void setSensedFlickerPeriodValue(int64_t periodNs) {
        static const bool allowed = [] {
            char device[PROP_VALUE_MAX]{};
            char setting[PROP_VALUE_MAX]{};
            __system_property_get("ro.product.device", device);
            __system_property_get("debug.rawr.sensed_flicker", setting);
            return sensedFlickerAllowed(device, setting[0]);
        }();
        const int64_t next = allowed && periodNs >= kMinSensedFlickerPeriodNs && periodNs <= kMaxSensedFlickerPeriodNs
                                 ? periodNs
                                 : 0;
        if (sensedFlickerPeriodNs.exchange(next, std::memory_order_relaxed) == next) return;
        diag("CAMERA_SENSED_FLICKER periodNs=" + std::to_string(next) + " requestedNs=" + std::to_string(periodNs) +
             " allowed=" + (allowed ? "true" : "false"));
    }
    void setAntibandingModeValue(uint8_t mode) {
        std::lock_guard<std::mutex> lock(mutex);
        if (mode > 3) mode = ACAMERA_CONTROL_AE_ANTIBANDING_MODE_AUTO;
        if (antibandingPreference == mode) return;
        antibandingPreference = mode;
        control.requestedAntibandingMode = mode;
        diag("CAMERA_ANTIBANDING_PREFERENCE mode=" + std::to_string(mode));
        submitRepeatingLocked();
    }
    bool updatePreviewFloorLocked() {
        if (cadencePolicy.recording()) return false;
        const auto fps = std::clamp(cadencePolicy.previewFloor(), 5, 30);
        if (autoMinFpsPreference == fps) return false;
        autoMinFpsPreference = fps;
        control.autoMinFps = fps;
        diag("CAMERA_AUTO_MIN_FPS_PREFERENCE fps=" + std::to_string(fps));
        return true;
    }
    void setAutoMinFpsValue(int fps) {
        std::unique_lock<std::mutex> lock(mutex);
        cadencePolicy.setPhotoFloor(fps);
        if (!updatePreviewFloorLocked()) return;
        if (!parked.empty()) restartCurrentLensLocked(lock, "CAMERA_PARKED_MODE_RESTART", /*waitBeside=*/true);  // see setVideoModeValue
        else submitRepeatingLocked();
    }
    bool holdsShutter() const {
        return control.exposureMode == ExposureControlMode::Manual ||
               control.exposureMode == ExposureControlMode::ShutterPriority;
    }
    void applyHeldShutterLocked() {
        if (!holdsShutter()) return;
        control.requestedExposureTimeNs =
            cadencePolicy.resolveHeldExposure(control.requestedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                                              control.capabilities.exposureTimeMaxNs);
    }
    void setVideoModeValue(bool video, int fps) {
        std::unique_lock<std::mutex> lock(mutex);
        const auto sanitizedFps = fps > 0 ? fps : 30;
        if (cadencePolicy.videoMode() == video && cadencePolicy.videoFps() == sanitizedFps) return;
        const bool enteringVideo = video && !cadencePolicy.videoMode();
        cadencePolicy.setVideoMode(video, fps);
        control.videoMode = cadencePolicy.videoMode();
        control.videoPreviewFps = cadencePolicy.videoFps();
        if (enteringVideo)
            cadencePolicy.bindShutter(control.requestedExposureTimeNs, control.capabilities.exposureTimeMinNs,
                                      control.capabilities.exposureTimeMaxNs);
        updatePreviewFloorLocked();
        applyHeldShutterLocked();
        // Rawr 17U fork: a new frame-rate range with a lens parked beside crashed the 17U's camera provider ~0.4 s
        // later (Dec 15, twice, on tapping Video): restart without the parked lens instead.
        if (!parked.empty()) {
            restartCurrentLensLocked(lock, "CAMERA_PARKED_MODE_RESTART", /*waitBeside=*/true);
            return;
        }
        submitRepeatingLocked();
        if (!video) restartForSensitivityCalibrationLocked(lock);
    }
    void setShutterAngle(double degrees) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!holdsShutter() || !cadencePolicy.selectShutterAngle(degrees, control.capabilities.exposureTimeMinNs,
                                                                 control.capabilities.exposureTimeMaxNs))
            return;
        applyHeldShutterLocked();
        diag("CAMERA_CONTROL_REQUEST shutterAngle=" + std::to_string(degrees) +
             " shutterNs=" + std::to_string(control.requestedExposureTimeNs));
        submitRepeatingLocked();
    }
    // Rawr 17U fork: RAW video's monitor surface (CameraDeviceSession::setMonitorWindow). A new window (or none) needs
    // a new session; the old window is released once the session no longer uses it. Takes ownership of [window].
    void setRawVideoMonitorValue(ANativeWindow* window) {
        std::unique_lock<std::mutex> lock(mutex);
        ANativeWindow* old = deviceSession->monitorWindow();
        if (window == old) {
            if (window) ANativeWindow_release(window);
            return;
        }
        deviceSession->setMonitorWindow(window);
        diag(std::string("CAMERA_RAW_VIDEO_MONITOR window=") + (window ? "set" : "none") + " restart=" +
             (active && !starting ? "1" : "0"));
        if (active && !starting) {
            active = false;
            if (!retireSessionLocked(lock, kStopRetireTimeout, "CAMERA_RAW_VIDEO_MONITOR_RESTART"))
                forceRetireSessionLocked(lock, "CAMERA_RAW_VIDEO_MONITOR_RESTART");
            teardownCameraResourcesLocked(lock);
            active = true;
            startLocked(lock);
        }
        if (old) ANativeWindow_release(old);
    }
    bool setRawVideoMonitorActiveValue(bool on) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!deviceSession->setMonitorTargeted(on, [this](const std::string& line) { diag(line); })) return false;
        (void)submitRepeatingLocked();
        return true;
    }

    bool setRecordingFpsValue(int fps) {
        std::unique_lock<std::mutex> lock(mutex);
        // A new frame-rate range beside a parked lens crashed the 17U's provider (setVideoModeValue): then the lens in
        // use restarts alone instead of taking the new range beside them.
        const auto rangeBefore = currentFpsRangeLocked();
        const auto restartsAlone = [&] {
            // Audit 9: also a restart still deferred (the sent range is not the wanted one), or Record was refused.
            if (parked.empty() || !active ||
                (currentFpsRangeLocked() == rangeBefore &&
                 !(fpsRestartPending && sentFpsGeneration == deviceSession->generation() &&
                   currentFpsRangeLocked() != sentFpsRange)))
                return false;
            restartCurrentLensLocked(lock, "CAMERA_PARKED_MODE_RESTART", /*waitBeside=*/true);
            return true;
        };
        if (fps == 0) {
            recordingFpsPreference = 0;
            control.recordingFps = 0;
            cadencePolicy.setRecordingFps(0);
            updatePreviewFloorLocked();
            applyHeldShutterLocked();
            publishRawrAeContextLocked(rawrAeEligibleLocked());
            if (restartsAlone()) return true;
            if (deviceSession->session()) (void)submitRepeatingLocked();
            return true;
        }
        if (fps < 1 || control.capabilities.exposureTimeMinNs > 1'000'000'000LL / fps ||
            !std::any_of(control.capabilities.aeTargetFpsRanges.begin(), control.capabilities.aeTargetFpsRanges.end(),
                         [fps](const auto& range) { return range[0] == fps && range[1] == fps; })) {
            diag("CAMERA_RECORDING_FPS_UNSUPPORTED fps=" + std::to_string(fps));
            return false;
        }
        if (recordingFpsPreference == fps) return true;
        const int previous = recordingFpsPreference;
        const auto previousCadence = cadencePolicy;
        const auto previousExposure = control.requestedExposureTimeNs;
        recordingFpsPreference = fps;
        control.recordingFps = fps;
        cadencePolicy.setRecordingFps(fps);
        applyHeldShutterLocked();
        publishRawrAeContextLocked(rawrAeEligibleLocked());
        diag("CAMERA_RECORDING_FPS fps=" + std::to_string(fps));
        if (restartsAlone()) return true;
        if (submitRepeatingLocked()) return true;
        recordingFpsPreference = previous;
        control.recordingFps = previous;
        cadencePolicy = previousCadence;
        control.requestedExposureTimeNs = previousExposure;
        publishRawrAeContextLocked(rawrAeEligibleLocked());
        (void)submitRepeatingLocked();
        return false;
    }
    void setSpotMeteringTarget(float nx, float ny, bool active) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!spotMetering.requestTarget(control, active, {nx, ny})) return;
        const auto point = spotMetering.point();
        if (active) {
            diag("CAMERA_AE_REGION_REQUEST active=true source=" + std::to_string(point.x) + "," +
                 std::to_string(point.y) + " maxRegions=" + std::to_string(control.capabilities.maxAeRegions));
        } else
            diag("CAMERA_AE_REGION_REQUEST active=false");
        submitRepeatingLocked();
    }

    bool setFocusModeValue(FocusControlMode mode, uint64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) {
            pendingFocusMode = [this, mode, requestId] { setFocusModeValue(mode, requestId); };
            pendingFocus = {};
            return true;
        }
        if (!focusControls.requestMode(control, mode, requestId)) return false;
        diag("CAMERA_CONTROL_REQUEST focusMode=" + std::to_string(static_cast<int>(mode)));
        if (mode == FocusControlMode::Continuous)
            diag("CAMERA_CONTROL_REQUEST tapAfCleared reason=focus_mode_continuous");
        submitRepeatingLocked();
        return true;
    }
    void setManualFocus(float normalized, uint64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) {
            pendingFocusMode = [this, normalized, requestId] { setManualFocus(normalized, requestId); };
            pendingFocus = {};
            return;
        }
        if (!focusControls.requestManualFocus(control, normalized, requestId)) return;
        diag("CAMERA_CONTROL_REQUEST manualFocusNormalized=" + std::to_string(control.requestedManualFocusNormalized));
        submitRepeatingLocked();
    }
    void clearTapAf(uint64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) {
            pendingFocus = [this, requestId] { clearTapAf(requestId); };
            return;
        }
        // Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5, user: "tap to focus breaks exposure"): the tap's AE / AF regions stay until the flash
        // still is taken. Dropping them between the precapture and the still left the camera at its ambient exposure
        // with the full flash on top (1x 1/17 s ISO 3200, 5x 1/14 s ISO 1113: clipped).
        if (flashHoldsTapLocked()) {
            pendingFocus = [this, requestId] { clearTapAf(requestId); };
            return;
        }
        control.focusRequestId = std::max(control.focusRequestId, requestId);
        // A held tap stays until the next tap: returning to continuous AF after
        // a tap scan crashes the vivo provider (the lens switch sends this clear).
        if (control.capabilities.tapAfHoldsUntilNextTap && control.tapAfActive) {
            diag("CAMERA_CONTROL_REQUEST tapAfClearSkipped reason=held_until_next_tap");
            return;
        }
        focusControls.clearTap(control);
        if (deviceSession->request() && deviceSession->session()) {
            diag("CAMERA_CONTROL_REQUEST tapAfCleared reason=explicit_clear");
            submitRepeatingLocked();
        }
    }
    bool flashOwnsAeLocked() const { return control.flashMode == 1 || control.flashMode == 2; }
    bool rawrAeEligibleLocked() const {
        const bool coordinateKnown =
            results.sensitivityReportedPerRequest().has_value() || !deviceSession->sensorModeOverridden();
        const bool rawrMode = control.exposureMode == ExposureControlMode::Auto ||
                              control.exposureMode == ExposureControlMode::ShutterPriority ||
                              control.exposureMode == ExposureControlMode::IsoPriority;
        // Flash (from apos-fandango's rawr-xiaomi14u) auto / on: the camera's own flash AE runs (Dec 5 log: rawr AE stayed engaged beside it and the
        // 0.5x / 3x viewfinders pumped).
        return rawrAeConfig.enabled && rawrMode && !flashOwnsAeLocked() &&
               control.capabilities.manualExposureSupported && control.capabilities.sensitivityMax > 0 &&
               coordinateKnown &&
               deviceSession->request() && deviceSession->session();
    }
    void publishRawrAeContextLocked(bool engaged) {
        NativeCameraController::RawrAeContext c;
        c.engaged = engaged;
        c.config = rawrAeConfig;
        c.mode = control.exposureMode == ExposureControlMode::ShutterPriority ? 1
                 : control.exposureMode == ExposureControlMode::IsoPriority   ? 2
                                                                              : 0;
        c.lockedShutterNs = control.requestedExposureTimeNs;
        c.lockedIso = control.requestedSensitivity;
        const auto& caps = control.capabilities;
        const int32_t sensorIsoMin = std::max(1, caps.sensitivityMin);
        const int32_t sensorIsoMax = std::max(sensorIsoMin, caps.sensitivityMax);
        const auto& context = deviceSession->cameraContext();
        // Extended ISO (lens profile opt-in) is the sensor's real gain by assertion.
        const int32_t analog = caps.sensitivityMax > caps.advertisedSensitivityMax ? sensorIsoMax
                               : context && context->maxAnalogSensitivity > 0
                                   ? std::clamp(context->maxAnalogSensitivity, sensorIsoMin, sensorIsoMax)
                                   : sensorIsoMax;
        c.isoMin = rawrAeConfig.isoMin > 0 ? std::clamp(rawrAeConfig.isoMin, sensorIsoMin, sensorIsoMax) : sensorIsoMin;
        c.isoMax = rawrAeConfig.isoMax > 0 ? std::clamp(rawrAeConfig.isoMax, c.isoMin, sensorIsoMax) : sensorIsoMax;
        c.isoAnalogMax = std::clamp(analog, c.isoMin, c.isoMax);
        c.shutterMinNs = std::max<int64_t>(1, caps.exposureTimeMinNs);
        // Video: never longer than the frame, starting from a 180 degree shutter.
        c.video = cadencePolicy.videoMode() || control.recordingFps > 0;
        const int videoFps = control.recordingFps > 0 ? control.recordingFps : cadencePolicy.videoFps();
        const int64_t framePeriodNs = c.video && videoFps > 0 ? 1'000'000'000LL / videoFps : 0;
        int64_t sensorShutterMax = std::max(c.shutterMinNs, caps.exposureTimeMaxNs);
        if (framePeriodNs > 0) sensorShutterMax = std::clamp(framePeriodNs, c.shutterMinNs, sensorShutterMax);
        // Longer S shutters run only on capture (ViewfinderExposure.h).
        sensorShutterMax = std::clamp(kViewfinderShutterMaxNs, c.shutterMinNs, sensorShutterMax);
        c.sensorShutterMaxNs = sensorShutterMax;
        int64_t ceiling = rawrAeConfig.shutterMaxNs;
        if (framePeriodNs > 0) {
            ceiling = ceiling > 0 ? std::min(ceiling, framePeriodNs) : framePeriodNs;
        } else if (ceiling <= 0) {
            // Handheld ceiling (OIS keeps 1/15 s sharp). Auto Minimum FPS is the
            // camera AE's ceiling only; rawr AE's is Longest Shutter.
            ceiling = kLongFrameMaxNs;
        }
        c.shutterMaxNs = std::clamp(ceiling, c.shutterMinNs, sensorShutterMax);
        const int64_t start = framePeriodNs > 0                ? framePeriodNs / 2
                              : rawrAeConfig.shutterStartNs > 0 ? rawrAeConfig.shutterStartNs
                                                                : 33'333'333;
        c.shutterStartNs = std::clamp<int64_t>(start, c.shutterMinNs, c.shutterMaxNs);
        c.flickerPeriodNs = rawrAeFlickerPeriodNs(antibandingPreference, lastSceneFlicker.load(std::memory_order_relaxed),
                                                  sensedFlickerPeriodNs.load(std::memory_order_relaxed));
        c.userEv = float(std::clamp(control.requestedEvSteps, caps.evMinSteps, caps.evMaxSteps)) * evStepEvLocked();
        c.reportedPerRequest = results.sensitivityReportedPerRequest().value_or(0.0);
        c.manualActive = control.exposureMode == ExposureControlMode::Manual;
        c.manualExposureNs = control.requestedExposureTimeNs;
        c.manualIso = control.requestedSensitivity;
        c.spotActive = control.spotAeActive && control.exposureMode == ExposureControlMode::Auto;
        c.spotX = spotMetering.point().x;
        c.spotY = spotMetering.point().y;
        // Rawr 17U fork (Paulo, Dec 23): a tap's area kept past its hold keeps steering the autofocus (PR #18) but no longer
        // the exposure, as in Ed's, where the area goes with the hold. Matrix kept leaning to a wall tapped long before.
        if (const auto& af = focusControls.afRegion(); af && !control.tapKept && deviceSession->cameraContext())
            c.focusArea = normalizedRegion(deviceSession->cameraContext()->geometry, *af);
        c.generation = deviceSession->generation();
        {
            std::lock_guard<std::mutex> published(rawrAeContextMutex);
            rawrAePublished = c;
        }
        if (imaging::LoficGrab::instance().active()) {
            const bool flashAe = flashOwnsAeLocked();
            using imaging::lofic_ae::ExposureRoute;
            const auto route = imaging::lofic_ae::exposureRoute(control.exposureMode == ExposureControlMode::Auto,
                                                               engaged, c.spotActive, flashAe || c.video);
            const bool useViewfinderExposure = route == ExposureRoute::Viewfinder;
            const bool paired = engaged && !useViewfinderExposure && imaging::LoficGrab::captureAeEnabled();
            const bool deferShutter = !paired && engaged && !c.video &&
                                      control.exposureMode == ExposureControlMode::ShutterPriority;
            const auto deferred = deferShutter ? deferredCaptureExposureLocked() : std::nullopt;
            const float maxShutterDropEv = engaged ? imaging::lofic_ae::maxShutterDropEvForMetering(c.config.metering)
                                                   : imaging::lofic_ae::kDefaultMaxShutterDropEv;
            imaging::LoficGrab::instance().setExposureIntent({
                static_cast<int32_t>(control.exposureMode), control.requestedExposureTimeNs,
                control.requestedSensitivity, std::max<int64_t>(20'000, caps.exposureTimeMinNs),
                std::max<int64_t>(caps.exposureTimeMinNs, caps.exposureTimeMaxNs), useViewfinderExposure,
                deferred ? deferred->exposureTimeNs : 0, deferred ? deferred->sensitivity : 0,
                // Share DCG's resolved Slowest Shutter limit. Device AE ignores saved Rawr AE settings.
                c.config.enabled ? c.shutterMaxNs : kLongFrameMaxNs,
                c.config.enabled ? c.isoMin : sensorIsoMin, c.config.enabled ? c.isoAnalogMax : analog,
                c.flickerPeriodNs, c.reportedPerRequest > 0.0 ? c.reportedPerRequest : 1.0,
                paired && imaging::LoficGrab::liveAeEnabled(), maxShutterDropEv, c.config.metering});
        }
    }
    void applyRawrAeLocked() {
        // rawr S/I appear once the session's ISO coordinate is known.
        applyAePriorityPreferenceLocked();
        control.videoMode = cadencePolicy.videoMode();
        control.videoPreviewFps = cadencePolicy.videoFps();
        const bool eligible = rawrAeEligibleLocked();
        publishRawrAeContextLocked(eligible);
        const uint64_t pending = rawrAePending.load(std::memory_order_relaxed);
        auto exposure = static_cast<int64_t>(pending >> 24);
        auto sensitivity = static_cast<int32_t>(pending & 0xFFFFFFu);
        bool want = eligible && exposure > 0 && sensitivity > 0;
        bool capturing = false;
        // Rawr 17U fork, LOFIC exposure at the shutter (imaging/LoficGrab setCaptureExposure): while the shutter holds
        // one, the camera takes it with AE off (the Rawr AE path), whatever Rawr AE would do; Auto/S/I stays as is in the UI.
        if (const auto lofic = imaging::LoficGrab::instance().captureExposure();
            lofic.first > 0 && lofic.second > 0 && imaging::LoficGrab::instance().active() &&
            (control.exposureMode == ExposureControlMode::Auto ||
             control.exposureMode == ExposureControlMode::ShutterPriority ||
             control.exposureMode == ExposureControlMode::IsoPriority) &&
            !control.videoMode && control.recordingFps <= 0 && !flashOwnsAeLocked()) {
            exposure = lofic.first;
            sensitivity = lofic.second;
            want = true;
            capturing = true;
        }
        const bool captureChangedState = control.loficCapture != capturing;
        if (captureChangedState) {
            // A brighter still can lose all contrast on Long. Keep the observed continuous-AF
            // distance through the switch and any refinement. Leave tap, AF-L and MF alone.
            control.loficCapture = capturing;
            if (!capturing) {
                control.viewfinderFocusHold.reset();
            } else if (control.focusMode == FocusControlMode::Continuous && !control.tapAfActive &&
                       control.capabilities.manualFocusSupported && control.capabilities.focusDistanceReadoutTrustworthy &&
                       stillFocusReady(control, monotonicMs())) {
                control.viewfinderFocusHold = control.appliedFocusDistance;
            }
            CAMI("LOFIC_CAPTURE active=%d af=%d focusD=%.3f holdD=%.3f t=%lld iso=%d",
                 int(capturing), control.afState ? int(*control.afState) : -1,
                 double(control.appliedFocusDistance.value_or(-1.0f)),
                 double(control.viewfinderFocusHold.value_or(-1.0f)), (long long)exposure, sensitivity);
        }
        // A pair solved before eligibility was lost is stale when it returns.
        if (!eligible) rawrAePending.store(0, std::memory_order_relaxed);
        if (!want) {
            if (control.rawrAeActive) {
                control.rawrAeActive = false;
                diag("CAMERA_RAWR_AE active=false");
                if (deviceSession->request() && deviceSession->session()) submitRepeatingLocked();
            }
            return;
        }
        if (!captureChangedState && control.rawrAeActive && control.rawrAeExposureTimeNs == exposure &&
            control.rawrAeSensitivity == sensitivity)
            return;
        if (!control.rawrAeActive) diag("CAMERA_RAWR_AE active=true");
        control.rawrAeActive = true;
        control.rawrAeExposureTimeNs = exposure;
        control.rawrAeSensitivity = sensitivity;
        if (!submitRepeatingLocked() && (capturing || captureChangedState)) {
            // Retry next tick. A driver rejecting the focus distance can still apply exposure alone.
            control.viewfinderFocusHold.reset();
            control.rawrAeExposureTimeNs = 0;
            diag("LOFIC_CAPTURE retry=1");
        }
    }
    void setRawrAeConfigValue(const NativeCameraController::RawrAeConfig& config) {
        std::unique_lock<std::mutex> lock(mutex);
        const bool toggled = rawrAeConfig.enabled != config.enabled;
        rawrAeConfig = config;
        if (!config.enabled) rawrAePending.store(0, std::memory_order_relaxed);
        if (toggled) {
            diag(std::string("CAMERA_RAWR_AE_PREFERENCE enabled=") + (config.enabled ? "true" : "false"));
            // rawr owns S/I on cameras without HAL priority: the UI's modes change.
            applyAePriorityPreferenceLocked();
            const bool priorityMode = control.exposureMode == ExposureControlMode::ShutterPriority ||
                                      control.exposureMode == ExposureControlMode::IsoPriority;
            const bool supported = control.exposureMode == ExposureControlMode::ShutterPriority
                                       ? control.capabilities.shutterPrioritySupported
                                       : control.capabilities.isoPrioritySupported;
            if (priorityMode && !supported) control.exposureMode = ExposureControlMode::Auto;
        }
        applyRawrAeLocked();
        // Sensor-mode keys with an unmeasured ISO coordinate: probe once (cached
        // per camera and key values across launches), as HDR+ Bracketed does.
        if (toggled && config.enabled) restartForSensitivityCalibrationLocked(lock);
    }
    void tickControls(int64_t nowMs) {
        std::unique_lock<std::mutex> lock(mutex);
        // Rawr 17U fork (Dec 23, audit 10): the camera 0 cut is short (capped, ~250 ms at 60 fps); its swap submits the
        // state as it stands when it ends.
        if (logicalCutActiveLocked()) return;
        if (cutSeedAtMs >= 0 && monotonicMs() - cutSeedAtMs >= 500) {
            if (lensId == cutSeedTo && control.rawrAeActive && cutSeed && control.rawrAeExposureTimeNs > 0 &&
                control.rawrAeSensitivity > 0) {
                const double seedLog = std::log2(double(cutSeed >> 24) * double(cutSeed & 0xFFFFFFu));
                const double nowLog =
                    std::log2(double(control.rawrAeExposureTimeNs) * double(control.rawrAeSensitivity));
                diag("CAMERA_LOGICAL_SEED_RESIDUAL from=" + cutSeedFrom + " to=" + cutSeedTo + " ev=" +
                     std::to_string(nowLog - seedLog));
            }
            cutSeedAtMs = -1;
        }
        if (busyRestartPending && active && !starting && !shutDown && !cadencePolicy.recording() && !captureBusyLocked()) {
            busyRestartPending = false;
            if (!parked.empty()) {
                restartCurrentLensLocked(lock, "CAMERA_PREWARM_RESTART", /*waitBeside=*/true);
                return;
            }
        }
        // Rawr 17U fork (Dec 23 audit): a long exposure on the repeating session clears its tag only on its last
        // paired frame; one frame the pairer dropped left it set for good, and captureBusyLocked() with it (nothing
        // parked, no idle stop, a pending range restart never ran: controls frozen). It expires 3 s past its hold.
        if (const int64_t submit = longExposureSubmitMs.load(std::memory_order_relaxed);
            longExposureTag.load(std::memory_order_relaxed) != 0 && submit >= 0 && !fullSizeSequence.busy() &&
            // Audit 9: twice its estimate past the hold (a HAL's long-exposure post-process outran 3 s; a capture still
            // running, not busy, could be restarted under it).
            monotonicMs() - submit > 2 * longExposureTotalMs.load(std::memory_order_relaxed) + 3000) {
            diag("CAMERA_LONG_EXPOSURE_EXPIRED tag=" + std::to_string(longExposureTag.load(std::memory_order_relaxed)));
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
        }
        // Recording too (review 3): pending means the sent range is not the wanted one (it clears when the range comes
        // back), so the file would run at the wrong rate; a gap at its start is the lesser harm.
        // Review 4: only when the range sent really is not the wanted one (a deferred trim or swap restart leaves the
        // flag with the range right, and the file would get a gap for nothing).
        if (fpsRestartPending && !captureBusyLocked() && !standbySession && !retiringSession &&
            (!cadencePolicy.recording() || currentFpsRangeLocked() != sentFpsRange) &&
            monotonicMs() - lastParkedReadyMs >= kParkedMinAgeMs) {
            fpsRestartPending = false;
            if (!parked.empty() && active && !starting && !shutDown) {
                restartCurrentLensLocked(lock, "CAMERA_PARKED_FPS_RESTART", /*waitBeside=*/false,
                                         /*rangeRestart=*/true);
                return;
            }
            if (active && deviceSession->session()) (void)submitRepeatingLocked();
        }
        if (selectRetryNextMs != 0 && nowMs >= selectRetryNextMs) {
            selectRetryNextMs = 0;
            if (active && !shutDown && !starting && !deviceSession->hasDevice())
                startLocked(lock);
            else
                clearSelectRetryLocked();
            return;
        }
        if (const auto watched = logicalWatchGeneration.load(std::memory_order_acquire);
            watched != 0 && nowMs > logicalWatchUntilMs && active && !starting && !shutDown) {
            logicalWatchGeneration.store(0, std::memory_order_release);
            if (watched == deviceSession->generation() &&
                (deviceSession->grouped() || (activeRoute && activeRoute->logicalGroup))) {
                logicalRouteFailed = true;
                diag("CAMERA_LOGICAL_FALLBACK lens=" + lensId + " reason=no_first_frame");
                restartCurrentLensLocked(lock, "CAMERA_LOGICAL_NO_FIRST_FRAME");
                return;
            }
        }
        // Rawr 17U fork (Dec 23, audit 11): front PIP/DUAL turned on while camera 0 runs. The front camera opens ~1.2 s
        // later beside it; the back goes to its own camera first (logicalGroupFor refuses camera 0 while PIP is on).
        if (rawrcam::video::pip::enabled() && deviceSession->grouped() && active && !starting && !shutDown &&
            !cadencePolicy.recording() && !captureBusyLocked() && !logicalSwitching) {
            diag("CAMERA_LOGICAL_PIP lens=" + lensId);
            restartCurrentLensLocked(lock, "CAMERA_LOGICAL_PIP");
            return;
        }
        if (const auto watched = ladderGeneration.load(std::memory_order_acquire);
            watched != 0 && watched == deviceSession->generation() &&
            noteLadderOutcomeLocked(startLadder.tick(watched, nowMs), "no_first_frame")) {
            lock.unlock();
            if (callbacks.acquisitionFailed) callbacks.acquisitionFailed(watched, 0);
            return;
        }
        if (fullSizeSequence.failed()) return;
        if (fullSizeRestoreInProgress) return;
        // A shot that announced more stills but sent none for a while gets its viewfinder back.
        if (!fullSizeRestorePending && fullSizeMoreExposures && !fullSizeSequence.busy() &&
            deviceSession->photoSessionOpen() && fullSizeLastCompleteMs > 0 && nowMs - fullSizeLastCompleteMs > 2500) {
            diag("CAMERA_FULL_SIZE_BURST_IDLE action=restore_viewfinder");
            fullSizeMoreExposures = false;
            fullSizeRestorePending = true;
        }
        if (fullSizeRestorePending && !fullSizeSequence.busy()) {
            const auto generation = deviceSession->generation();
            fullSizeRestoreInProgress = true;
            const bool restored = restoreViewfinderSessionLocked(lock);
            // A stop or restart may have retired this generation while the photo session closed.
            if (generation != deviceSession->generation() || !active) return;
            fullSizeRestoreInProgress = false;
            if (!restored) {
                fullSizeRestorePending = false;
                fullSizeSequence.fail();
                diag("CAMERA_FULL_SIZE_RESTORE_FAILED recovery=device_restart");
                captureChanged.notify_all();
                lock.unlock();
                if (callbacks.acquisitionFailed) callbacks.acquisitionFailed(generation, 0);
                return;
            }
            captureChanged.notify_all();
        }
        if (fullSizeSequence.expire(nowMs)) {
            invalidateFocusKeepingAfLock(control);  // apos-fandango's 7faaa4f8: an expired still keeps AF-L's distance
            captureChanged.notify_all();
            longExposureTag.store(0, std::memory_order_relaxed);
            longExposureStartMs.store(-1, std::memory_order_relaxed);
            longExposureSubmitMs.store(-1, std::memory_order_relaxed);
            const auto generation = deviceSession->generation();
            fullSizeRestorePending = false;
            diag("CAMERA_FULL_SIZE_SEQUENCE_TIMEOUT recovery=session_retirement");
            lock.unlock();
            if (callbacks.acquisitionFailed) callbacks.acquisitionFailed(generation, 0);
            return;
        }
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) return;
        if (pendingFocus || pendingFocusMode) {
            auto pending = std::move(pendingFocus);
            auto mode = std::move(pendingFocusMode);
            pendingFocus = {};
            pendingFocusMode = {};
            lock.unlock();
            if (mode) mode();
            if (pending) pending();
            lock.lock();
            if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) return;
        }
        applyRawrAeLocked();
        applyHdrHeadroomLocked();
        applyLoficBiasLocked();
        if (!flashHoldsTapLocked() && focusControls.expireTap(control, nowMs) && deviceSession->request() &&
            deviceSession->session()) {
            diag("CAMERA_CONTROL_REQUEST tapAfCleared reason=explicit_clear");
            submitRepeatingLocked();
        }
        holdLockedFocusLocked();
    }
    // X14U (Nov 29): AF-L, once its scan has ended (focused or not), holds the lens at the distance it reported, with
    // AF off: on camera 0 routes the driver refocused an AUTO lock after ~3-4 s. Only where the distance readout is
    // calibrated (otherwise the lens would move); elsewhere AF-L stays the plain AUTO lock.
    void holdFocusHere() {
        std::lock_guard<std::mutex> lock(mutex);
        if (fullSizeSequence.busy() || retainFullSizeFocus) {
            pendingFocus = [this] { holdFocusHere(); };
            return;
        }
        auto& c = control;
        if (c.focusMode != FocusControlMode::LockedAuto) return;
        // Without a calibrated readout: the plain AUTO lock with no trigger (the lens stays unless the driver moves it).
        if (!c.capabilities.manualFocusSupported || !c.capabilities.focusDistanceReadoutTrustworthy ||
            !c.appliedFocusDistance || !std::isfinite(*c.appliedFocusDistance)) return;
        c.afLockHoldDiopters = *c.appliedFocusDistance;
        c.afState = ACAMERA_CONTROL_AF_STATE_FOCUSED_LOCKED;
        diag("CAMERA_CONTROL_REQUEST afLockHold diopters=" + std::to_string(*c.afLockHoldDiopters) + " inPlace=1");
        if (deviceSession->request() && deviceSession->session()) submitRepeatingLocked();
    }
    void holdLockedFocusLocked() {
        auto& c = control;
        if (c.focusMode != FocusControlMode::LockedAuto || c.afLockHoldDiopters) return;
        if (!c.capabilities.manualFocusSupported || !c.capabilities.focusDistanceReadoutTrustworthy) return;
        if (c.focusObservedEpoch != c.focusEpoch || c.focusTriggerTimestampNs == 0 ||
            c.focusTimestampNs <= c.focusTriggerTimestampNs) return;
        if (!c.afState || (*c.afState != ACAMERA_CONTROL_AF_STATE_FOCUSED_LOCKED &&
                           *c.afState != ACAMERA_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED)) return;
        if (!c.appliedFocusDistance || !std::isfinite(*c.appliedFocusDistance)) return;
        if (!deviceSession->request() || !deviceSession->session()) return;
        c.afLockHoldDiopters = *c.appliedFocusDistance;
        diag("CAMERA_CONTROL_REQUEST afLockHold diopters=" + std::to_string(*c.afLockHoldDiopters));
        submitRepeatingLocked();
    }
    void focusAt(float nx, float ny, uint64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex);
        if (fullSizeSequence.busy() || photoSessionBusyLocked() || retainFullSizeFocus) {
            pendingFocus = [this, nx, ny, requestId] { focusAt(nx, ny, requestId); };
            return;
        }
        control.focusRequestId = std::max(control.focusRequestId, requestId);
        if (!std::isfinite(nx) || !std::isfinite(ny) || !deviceSession->request() || !deviceSession->cameraContext() ||
            !control.capabilities.tapAfSupported) {
            diag(std::string("CAMERA_CONTROL_REQUEST tapAfIgnored hasRequest=") +
                 (deviceSession->request() ? "true" : "false") +
                 " hasContext=" + (deviceSession->cameraContext() ? "true" : "false") +
                 " supported=" + (control.capabilities.tapAfSupported ? "true" : "false"));
            return;
        }
        const auto plan = focusControls.planTap(control, deviceSession->cameraContext()->geometry, {nx, ny});
        if (!plan) {
            diag("CAMERA_CONTROL_REQUEST tapAfIgnored reason=bad_crop");
            return;
        }
        // Keep the two submissions ordered: CANCEL the existing trigger first,
        // then install the new region/START using the same controller lock.
        // A START from a locked AF state begins a new scan anyway; on vivo-gated
        // routes the CANCEL itself crashes the provider in a dim scene.
        if (plan->cancelFirst && !control.capabilities.tapAfHoldsUntilNextTap) {
            focusControls.cancelTrigger();
            submitRepeatingLocked();
        }
        focusControls.acceptTap(
            control, *plan,
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
        std::ostringstream d;
        d << "CAMERA_CONTROL_REQUEST tapAfSensor=" << std::clamp(nx, 0.0f, 1.0f) << ',' << std::clamp(ny, 0.0f, 1.0f)
          << " region=" << plan->region[0] << ',' << plan->region[1] << ',' << plan->region[2] << ','
          << plan->region[3];
        diag(d.str());
        submitRepeatingLocked();
    }
};

NativeCameraController::NativeCameraController(PreviewCallbacks callbacks)
    : impl_(std::make_unique<Impl>(std::move(callbacks))) {}
NativeCameraController::~NativeCameraController() = default;
void NativeCameraController::setActive(bool active) { impl_->setActive(active); }
void NativeCameraController::setLensId(const std::string& lensId) { impl_->setLens(lensId); }
void NativeCameraController::prewarmLens(const std::string& lensId) { impl_->prewarmLens(lensId); }
void setLensSwitchMode(int mode) { gLensSwitchMode.store(mode, std::memory_order_relaxed); }
const CameraProfile& deviceBuiltInCameraProfile() { return builtInCameraProfile(activeProfileId(deviceProfileMatch())); }

bool NativeCameraController::setProfile(CameraProfile profile) { return impl_->setProfile(std::move(profile)); }
void NativeCameraController::rejectProfile(const std::string& error) { impl_->rejectProfile(error); }
void NativeCameraController::setExperimentalZeroCopyEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->experimentalZeroCopyEnabled = enabled;
}
void NativeCameraController::framePaired(uint64_t generation) {
    if (uint64_t watchedLogical = generation; generation != 0)
        (void)impl_->logicalWatchGeneration.compare_exchange_strong(watchedLogical, 0, std::memory_order_acq_rel);
    if (uint64_t watched = generation;
        generation != 0 && impl_->ladderGeneration.compare_exchange_strong(watched, 0, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->startLadder.firstFrame(generation);
        impl_->syncLadderStoreLocked();
        if (impl_->lensSwitchStartMs >= 0 && impl_->lensSwitchOpenedMs >= 0) {
            const int64_t now = Impl::monotonicMs(), t0 = impl_->lensSwitchStartMs;
            impl_->diag("LENS_SWITCH_TIMING from=" + impl_->lensSwitchFrom + " to=" + impl_->lensId +
                        " totalMs=" + std::to_string(now - t0) +
                        " closeMs=" + std::to_string(impl_->lensSwitchClosedMs - t0) +
                        " openMs=" + std::to_string(impl_->lensSwitchOpenedMs - impl_->lensSwitchClosedMs) +
                        " firstFrameMs=" + std::to_string(now - impl_->lensSwitchOpenedMs) +
                        " video=" + std::to_string(impl_->control.videoMode ? 1 : 0));
            impl_->lensSwitchStartMs = -1;
        }
    }
    uint64_t expected = generation;
    if (generation == 0 || impl_->companionDetachGeneration.load(std::memory_order_acquire) != generation ||
        !impl_->companionDetachGeneration.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
        return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->active || generation != impl_->deviceSession->generation()) return;
    if (impl_->deviceSession->detachCompanionTarget([this](const std::string& line) { impl_->diag(line); }))
        impl_->submitRepeatingLocked();
}
void NativeCameraController::setPreferredCameraId(const std::string& id) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->preferredCameraId = id;
}
void NativeCameraController::setAccessRoute(const std::string& route) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->accessRoute = route.empty() ? "direct" : route;
}
CameraControlState NativeCameraController::controlState() const { return impl_->getControlState(); }
std::optional<std::pair<uint32_t, uint32_t>> NativeCameraController::lensRawSize(const std::string& lensId) const {
    return impl_->lensRawSize(lensId);
}
std::optional<double> NativeCameraController::longFrameRoomEv() const { return impl_->longFrameRoomEv(); }
std::optional<NativeCameraController::LongExposure> NativeCameraController::deferredCaptureExposure() const {
    return impl_->deferredCaptureExposure();
}
bool NativeCameraController::captureFullSize(uint64_t requestId, uint32_t count, bool retainFocus, bool moreExposures) {
    return impl_->captureFullSize(requestId, count, retainFocus, moreExposures);
}
bool NativeCameraController::waitFullSizeIdle(int64_t timeoutMs) { return impl_->waitFullSizeIdle(timeoutMs); }
bool NativeCameraController::fullSizeSequenceRunning() const { return impl_->fullSizeSequenceRunning(); }
void NativeCameraController::releaseFullSizeFocus() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Releasing a software snapshot never changes AF mode or triggers a scan.
    impl_->fullSizeFocusDistance.reset();
    impl_->retainFullSizeFocus = false;
    impl_->fullSizeMoreExposures = false;
}
bool NativeCameraController::hasFullSizeCapture() const { return impl_->hasFullSizeCapture(); }
uint32_t NativeCameraController::fullSizeBurstLimit() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->fullSizeBurstLimit;
}
bool NativeCameraController::fullSizeBurstSequential() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->fullSizeBurstSequential;
}
bool NativeCameraController::captureLongExposure(uint64_t requestId, LongExposure* submitted, uint32_t count) {
    return impl_->captureLongExposure(requestId, submitted, count);
}
bool NativeCameraController::longFramesWorthwhile() const {
    const auto room = impl_->longFrameRoomEv();
    return !room || *room >= Impl::kMinLongFrameGainEv;
}
bool NativeCameraController::captureRextureLongFrames(uint64_t requestId, const metadata::FrameMetadataSnapshot& base, uint32_t count) {
    return impl_->captureRextureLongFrames(requestId, base, count);
}
bool NativeCameraController::abortLongExposure() { return impl_->abortLongExposure(); }
void NativeCameraController::setFlashMode(int mode) { impl_->setFlashMode(mode); }
bool NativeCameraController::flashStillArmed() const { return impl_->flashStillArmed(); }
bool NativeCameraController::captureFlash(uint64_t requestId, uint32_t count) { return impl_->captureFlash(requestId, count); }
int NativeCameraController::videoRotationDegrees(int deviceRotationDegrees) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->deviceSession->cameraContext() || impl_->deviceSession->cameraContext()->lensFacing < 0) return -1;
    return geometry::videoRotationDegrees(
        impl_->deviceSession->cameraContext()->geometry.sensorOrientationDegrees, deviceRotationDegrees,
        impl_->deviceSession->cameraContext()->lensFacing == ACAMERA_LENS_FACING_FRONT);
}
std::string NativeCameraController::profileDistortionJson() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto& ctx = impl_->deviceSession->cameraContext();
    if (!ctx) return {};
    const auto model = metadata::dngLensDistortion(*ctx);
    if (!model) return {};
    const auto& m = *model;
    std::ostringstream s;
    s << std::setprecision(17) << "{\"width\":" << m.width << ",\"height\":" << m.height << ",\"fx\":" << m.fx
      << ",\"fy\":" << m.fy << ",\"cx\":" << m.cx << ",\"cy\":" << m.cy << ",\"k\":[";
    for (size_t i = 0; i < m.k.size(); ++i) s << (i ? "," : "") << m.k[i];
    s << "],\"outputScale\":" << m.outputScale << "}";
    return s.str();
}
bool NativeCameraController::setExposureMode(ExposureControlMode mode) { return impl_->setExposureModeValue(mode); }
void NativeCameraController::setManualExposureTimeNs(int64_t value) { impl_->setManualExposure(value); }
void NativeCameraController::setManualSensitivity(int32_t value) { impl_->setManualIso(value); }
bool NativeCameraController::captureExposureBracket(uint64_t requestId, int64_t baseExposureTimeNs,
                                                    int32_t baseReportedSensitivity, const std::vector<float>& evOffsets) {
    return impl_->captureExposureBracket(requestId, baseExposureTimeNs, baseReportedSensitivity, evOffsets);
}
void NativeCameraController::setSensitivityCalibrationStore(const std::string& path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->sensitivityStorePath = path;
    impl_->loadSensitivityStoreLocked();
}
void NativeCameraController::setSensitivityCalibrationWanted(bool wanted) {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool changed = impl_->sensitivityCalibrationWanted != wanted;
    impl_->sensitivityCalibrationWanted = wanted;
    if (changed && wanted) impl_->restartForSensitivityCalibrationLocked(lock);
}
void NativeCameraController::setStartLadderStore(const std::string& path) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->ladderStorePath = path;
    impl_->loadLadderStoreLocked();
}
void NativeCameraController::setExposureCompensationSteps(int32_t value) { impl_->setEvSteps(value); }
void NativeCameraController::setOpticalZoomCode(double code) { impl_->setOpticalZoomCode(code); }
std::string NativeCameraController::exportCameraControls() { return impl_->exportCameraControlsText(); }
void NativeCameraController::importCameraControls(const std::string& text, bool applyOpen) {
    impl_->importCameraControlsText(text, applyOpen);
}
void NativeCameraController::resetCameraControls(bool allCameras) { impl_->resetCameraControlsValue(allCameras); }
void NativeCameraController::setSharedCameraControls(bool shared) { impl_->setSharedControlsValue(shared); }
void NativeCameraController::setRawrAeConfig(const RawrAeConfig& config) { impl_->setRawrAeConfigValue(config); }
NativeCameraController::RawrAeContext NativeCameraController::rawrAeContext() const {
    std::lock_guard<std::mutex> lock(impl_->rawrAeContextMutex);
    return impl_->rawrAePublished;
}
void NativeCameraController::observePreviewBlackFloor(const metadata::FrameMetadataSnapshot& frame,
                                                       const std::optional<std::array<float, 4>>& floor) {
    if (!frame.cameraContext || !frame.cameraContext->guardStillExposure || frame.optimizedStillRequestId) return;
    const bool manualResult = frame.aeMode == 0 && frame.requestedSensitivity && frame.requestedExposureTimeNs;
    const auto four = [](const std::array<float, 4>& v) {
        char text[64];
        std::snprintf(text, sizeof(text), "%.0f,%.0f,%.0f,%.0f", v[0], v[1], v[2], v[3]);
        return std::string(text);
    };
    char white[24];
    std::snprintf(white, sizeof(white), "%.0f", frame.effectiveWhiteLevel);
    impl_->stillExposureGuard.observe(frame.cameraContext->cameraContextGeneration,
        {manualResult ? *frame.requestedExposureTimeNs : frame.exposureTimeNs,
         manualResult ? *frame.requestedSensitivity : frame.sensitivity, !manualResult, frame.timestampNs},
        Impl::monotonicMs(), blackFloorAgrees(floor, frame.blackLevelPhysicalRggb, frame.effectiveWhiteLevel),
        "floor=" + (floor ? four(*floor) : std::string("none")) + " black=" + four(frame.blackLevelPhysicalRggb) +
            " white=" + white);
}
void NativeCameraController::setRawrAeRequest(int64_t exposureTimeNs, int32_t sensitivity) {
    if (exposureTimeNs <= 0 || exposureTimeNs >= (int64_t(1) << 40) || sensitivity <= 0 || sensitivity > 0xFFFFFF)
        return;
    impl_->rawrAePending.store(uint64_t(exposureTimeNs) << 24 | uint64_t(sensitivity), std::memory_order_relaxed);
}
void NativeCameraController::setHdrHeadroomEv(float ev) {
    impl_->pendingHdrHeadroomEv.store(std::isfinite(ev) ? std::min(0.0f, ev) : 0.0f, std::memory_order_relaxed);
}
float NativeCameraController::hdrHeadroomEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const {
    return impl_->hdrHeadroomEvFor(aeMode, appliedSteps);
}
float NativeCameraController::loficBiasEvFor(int32_t aeMode, std::optional<int32_t> appliedSteps) const {
    return impl_->loficBiasEvFor(aeMode, appliedSteps);
}
bool NativeCameraController::setWhiteBalanceMode(WhiteBalanceControlMode mode, int64_t requestId) {
    return impl_->setWhiteBalanceModeValue(mode, requestId);
}
void NativeCameraController::setWhiteBalanceTempTint(int32_t temperatureK, int32_t tint, int32_t editedAxes,
                                                     int64_t requestId) {
    impl_->setWhiteBalanceTempTint(temperatureK, tint, editedAxes, requestId);
}
bool NativeCameraController::pickWhiteBalance(float ratioR, float ratioB) {
    return impl_->pickWhiteBalance(ratioR, ratioB);
}
void NativeCameraController::setWhiteBalanceLocked(int32_t temperatureK, int32_t tint, int64_t requestId) {
    impl_->setWhiteBalanceLockedValue(temperatureK, tint, requestId);
}
void NativeCameraController::setOisEnabled(bool enabled) { impl_->setOisEnabledValue(enabled); }
void NativeCameraController::setAntibandingMode(uint8_t mode) { impl_->setAntibandingModeValue(mode); }
void NativeCameraController::setSensedFlickerPeriodNs(int64_t periodNs) { impl_->setSensedFlickerPeriodValue(periodNs); }
void NativeCameraController::setAutoMinFps(int fps) { impl_->setAutoMinFpsValue(fps); }
void NativeCameraController::setAePriorityDisabled(bool disabled) { impl_->setAePriorityDisabledValue(disabled); }
void NativeCameraController::setFaceDetectionEnabled(bool enabled) { impl_->setFaceDetectionEnabledValue(enabled); }
void NativeCameraController::setVideoMode(bool video, int fps) { impl_->setVideoModeValue(video, fps); }
void NativeCameraController::setShutterAngleDegrees(double degrees) { impl_->setShutterAngle(degrees); }
void NativeCameraController::tickControls(int64_t nowMs) { impl_->tickControls(nowMs); }
void NativeCameraController::setRawVideoMonitor(ANativeWindow* window) { impl_->setRawVideoMonitorValue(window); }
bool NativeCameraController::setRawVideoMonitorActive(bool on) { return impl_->setRawVideoMonitorActiveValue(on); }
bool NativeCameraController::setRecordingFps(int fps) {
    // Camera route/DCG setup can expose control capabilities before the first
    // repeating request is accepted. Retry a bounded number of times without
    // holding the camera mutex; unsupported FPS still returns false.
    for (int attempt = 0; attempt < (fps > 0 ? 8 : 1); ++attempt) {
        if (impl_->setRecordingFpsValue(fps)) return true;
        if (fps > 0 && attempt < 7) std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return false;
}
void NativeCameraController::setSpotMeteringTargetSensorNormalized(bool active, float x, float y) {
    impl_->setSpotMeteringTarget(x, y, active);
}
void NativeCameraController::holdFocusHere() { impl_->holdFocusHere(); }
bool NativeCameraController::setFocusMode(FocusControlMode mode, uint64_t requestId) {
    return impl_->setFocusModeValue(mode, requestId);
}
void NativeCameraController::focusAtSensorNormalized(float x, float y, uint64_t requestId) {
    impl_->focusAt(x, y, requestId);
}
void NativeCameraController::acknowledgeFocusRequest(uint64_t requestId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->control.focusRequestId = std::max(impl_->control.focusRequestId, requestId);
}
void NativeCameraController::clearTapAf(uint64_t requestId) { impl_->clearTapAf(requestId); }
void NativeCameraController::setManualFocusNormalized(float value, uint64_t requestId) {
    impl_->setManualFocus(value, requestId);
}
bool NativeCameraController::stillCaptureMetadataReady() { return impl_->stillMetadataReady(); }
void NativeCameraController::shutdown() { impl_->shutdown(); }

}  // namespace rawrcam::camera
