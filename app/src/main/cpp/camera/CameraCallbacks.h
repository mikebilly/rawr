#pragma once
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>

#include <atomic>
#include <string>
#include <vector>

#include "camera/CameraCallbackLifetime.h"
#include "camera/CameraRequest.h"
#include "camera/SessionIdle.h"
namespace rawrcam::camera {
class CameraEventSink {
   public:
    virtual ~CameraEventSink() = default;
    virtual void cameraDeviceEvent(uint64_t generation, const std::string& message) = 0;
    // session: CameraSessionDriver::identity() of the closed session.
    virtual void cameraSessionClosed(uint64_t generation, const void* session) = 0;
    virtual void cameraCaptureCompleted(uint64_t generation, const CameraRequest* request,
                                        const ACameraMetadata* result) = 0;
    // The sensor started exposing a request. Runs on a camera thread.
    virtual void cameraCaptureStarted(uint64_t /*generation*/, const CameraRequest* /*request*/, int64_t /*timestamp*/) {}
    // Every failed capture or lost buffer, unthrottled. Runs on a camera thread.
    virtual void cameraCaptureFailed(uint64_t /*generation*/, int64_t /*frameNumber*/) {}
    // A failed capture or lost buffer of any request; the sink decides whether it was a still. kind is
    // CAMERA_CAPTURE_FAILED or CAMERA_BUFFER_LOST.
    virtual void cameraStillFailed(uint64_t /*generation*/, const CameraRequest* /*request*/, const char* /*kind*/,
                                   int64_t /*frameNumber*/, int /*reason*/) {}
    // deviceError: onError (vs onDisconnected).
    virtual void cameraDeviceFailed(uint64_t /*generation*/, bool /*deviceError*/) {}
    virtual void cameraSequenceEnded(uint64_t /*generation*/, int /*sequenceId*/, bool /*aborted*/) {}
};
using CameraEventLifetime = CameraCallbackLifetime<CameraEventSink>;
struct CameraSessionCallbackContext {
    std::shared_ptr<CameraEventLifetime> lifetime;
    uint64_t generation;
    // Non-empty when the RAW output streams from a physical sub-camera: its
    // per-physical result (matching the frame timestamps) replaces the
    // logical result.
    std::string physicalCameraId = {};
    // The session's output windows in configuration order and what each carries ("raw", "companion",
    // "aux_jpeg", "capture"), so a lost buffer can say which stream it belonged to.
    std::vector<const void*> outputWindows = {};
    std::vector<std::string> outputLabels = {};
    // CameraWorkarounds::ignoreLostCompanion: a lost companion buffer is logged, not a failed frame.
    bool ignoreLostCompanion = false;
    // Rawr 17U fork (Dec 23), camera 0 route: one session streams several lenses of a logical camera, each with its
    // own generation (its reader's). Each physical result is reported with its lens's generation; the other events
    // with the lens in use's (lensGeneration, moved at each switch). `generation` stays the session's (SessionIdle,
    // the close). lensGenerations is set before the session is created and never changes after.
    std::vector<std::pair<std::string, uint64_t>> lensGenerations = {};
    std::atomic<uint64_t> lensGeneration{0};
    uint64_t eventGeneration() const {
        const uint64_t g = lensGeneration.load(std::memory_order_acquire);
        return g ? g : generation;
    }
    const char* outputLabel(size_t index) const {
        return index < outputLabels.size() ? outputLabels[index].c_str() : nullptr;
    }
    const char* outputLabelOf(const void* window) const {
        for (size_t i = 0; i < outputWindows.size(); ++i)
            if (outputWindows[i] == window) return outputLabel(i);
        return nullptr;
    }
};
struct CameraDeviceCallbackContext {
    std::shared_ptr<CameraEventLifetime> lifetime;
    // Atomic: a device kept open across a lens switch (Galaxy S23 Ultra)
    // is moved to the new generation while its HAL callbacks may run.
    std::atomic<uint64_t> generation;
};
class CameraCallbacks final {
   public:
    explicit CameraCallbacks(CameraEventSink& sink) { lifetime_->owner = &sink; }
    ~CameraCallbacks() { revoke(); }
    CameraCallbacks(const CameraCallbacks&) = delete;
    CameraCallbacks& operator=(const CameraCallbacks&) = delete;
    void revoke() noexcept;
    CameraDeviceCallbackContext* deviceContext(uint64_t generation) const;
    CameraSessionCallbackContext* sessionContext(uint64_t generation) const;
    static ACameraDevice_StateCallbacks deviceState(CameraDeviceCallbackContext*);
    static ACameraCaptureSession_stateCallbacks sessionState(CameraSessionCallbackContext*);
    static ACameraCaptureSession_captureCallbacks captures(CameraSessionCallbackContext*);
    static ACameraCaptureSession_logicalCamera_captureCallbacks logicalCaptures(CameraSessionCallbackContext*);
    // The same events for a backend that isn't the NDK (the Java bridge): same guard, same sink calls.
    static void deviceDisconnected(CameraDeviceCallbackContext*);
    static void deviceError(CameraDeviceCallbackContext*, int error);
    static void sessionClosed(CameraSessionCallbackContext*, const void* session);  // deletes the context
    static void captureStarted(CameraSessionCallbackContext*, const CameraRequest*, int64_t timestamp);
    static void captureCompleted(CameraSessionCallbackContext*, const CameraRequest*, const ACameraMetadata*);
    static void captureCompleted(CameraSessionCallbackContext*, const CameraRequest*, const ACameraMetadata*,
                                 uint64_t generation);
    // target: the lost buffer's output label, or null.
    static void captureFailed(CameraSessionCallbackContext*, const char* kind, int64_t frameNumber, int reason,
                              int sequenceId, const CameraRequest*, const char* target = nullptr);
    static void sequenceEnded(CameraSessionCallbackContext*, int sequenceId, bool aborted);

   private:
    static void onDisconnected(void*, ACameraDevice*);
    static void onError(void*, ACameraDevice*, int);
    static void onClosed(void*, ACameraCaptureSession*);
    // SessionIdle: when the session last went idle (a close beside others waits for it).
    static void onReady(void* context, ACameraCaptureSession*) {
        if (context) SessionIdle::ready(static_cast<CameraSessionCallbackContext*>(context)->generation);
    }
    static void onActive(void* context, ACameraCaptureSession*) {
        if (context) SessionIdle::active(static_cast<CameraSessionCallbackContext*>(context)->generation);
    }
    static void onStarted(void*, ACameraCaptureSession*, const ACaptureRequest*, int64_t);
    static void onCompleted(void*, ACameraCaptureSession*, ACaptureRequest*, const ACameraMetadata*);
    static void onLogicalCompleted(void*, ACameraCaptureSession*, ACaptureRequest*, const ACameraMetadata*, size_t,
                                   const char**, const ACameraMetadata**);
    // Failures only feed diagnostics; a HAL that fails every RAW capture is
    // otherwise indistinguishable from one that never answers.
    static void onFailed(void*, ACameraCaptureSession*, ACaptureRequest*, ACameraCaptureFailure*);
    static void onLogicalFailed(void*, ACameraCaptureSession*, ACaptureRequest*, ALogicalCameraCaptureFailure*);
    static void onBufferLost(void*, ACameraCaptureSession*, ACaptureRequest*, ACameraWindowType*, int64_t);
    static void onSequenceCompleted(void*, ACameraCaptureSession*, int, int64_t);
    static void onSequenceAborted(void*, ACameraCaptureSession*, int);
    std::shared_ptr<CameraEventLifetime> lifetime_ = std::make_shared<CameraEventLifetime>();
};
}  // namespace rawrcam::camera
