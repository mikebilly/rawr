package com.rawr.camera.integration

import android.view.Surface
import com.rawr.camera.location.CaptureGps

/**
 * Thin JNI boundary for the application imaging engine.
 *
 * Native C++ owns Camera2 NDK, AImageReader/AHardwareBuffer, Vulkan, raw_preview,
 * TonemapEngine, synchronization and presentation. Kotlin passes only lifecycle,
 * semantic lens-selection and diagnostic intent.
 */
class NativePreviewEngine {
    companion object {
        init {
            System.loadLibrary("rawrcam_native")
        }
    }

    external fun installCameraTagResolver(resolver: CameraTagResolver)

    /** Installed once per process, before any camera opens. */
    external fun installVendorCameraGate(gate: VendorCameraGate)

    /** Installed once per process, before any camera opens: runs lenses that need Camera2-only features. */
    external fun installJavaCameraBackend(backend: JavaCameraBackend)

    external fun create(filesDir: String, nativeLibraryDir: String, customDriverPath: String): Long

    external fun destroy(handle: Long)

    external fun setSurface(handle: Long, surface: Surface?, displayRotationDegrees: Int): Boolean
    external fun setVideoSurface(handle: Long, surface: Surface?, width: Int, height: Int, bitDepth: Int, fps: Int): Boolean
    /** Photo aspect for the next shutters (JPEG crop); 0:0 = full frame. Thread-safe, no posting needed. */
    external fun setPhotoAspect(num: Int, den: Int)
    /** Rawr 17U fork: how long a tap's focus holds in continuous AF (ms; 0 = until the next tap). Thread-safe. */
    external fun setTapFocusHold(holdMs: Int)
    /** Rawr 17U fork: digital zoom for the viewfinder and the next shutters (1 = none). Thread-safe. */
    external fun setDigitalZoom(zoom: Float)
    /** Bracket preview (from apos-fandango's rawr-xiaomi14u): the held frame's EV from the meter; NaN = off. */
    external fun setBracketPreviewEv(ev: Float)
    /** Rawr 17U fork: AUTO TRIGGER. mode 0 off, 1 motion, 2 lightning; sensitivity 0 low, 1 medium, 2 high. */
    external fun autoTriggerArm(mode: Int, sensitivity: Int)
    external fun autoTriggerDisarm()
    /** How many times the trigger has fired since the process started (the app fires the shutter on a rise). */
    external fun autoTriggerCount(): Int
    // NIGHT STAR TRAILS (from apos-fandango's Rawr X14U): the running combine beside a run of long stills.
    external fun trailsArm(frameExposureNs: Long, previewWidth: Int)
    external fun trailsDisarm()
    /** [frames used, refused, hot pixels, last add ms, frames taken in (used or left out as smeared)]. */
    external fun trailsStatus(): IntArray
    /** [width, height, frames, version, ARGB...] when newer than [sinceVersion], else null. */
    external fun trailsPreview(sinceVersion: Int): IntArray?
    external fun trailsRequestResult(): Boolean
    /** Rawr 17U fork: DRIVE on DOUBLE (kind 1) / DIPTYCH (kind 2), native CombineSession. */
    external fun combineArm(kind: Int, previewWidth: Int)
    external fun combineDisarm()
    /** [frames kept, refused, kind (0 = not armed), result pending]. */
    external fun combineStatus(): IntArray
    /** The first frame's picture: [width, height, 1, version, ARGB...], or null when none newer. */
    external fun combinePreview(sinceVersion: Int): IntArray?
    external fun combineRequestResult(): Boolean
    /** Rawr 17U fork: the next frames show the zoom as set, without easing toward it (camera/DigitalZoom.h). */
    external fun snapDigitalZoom()

    /** Rawr 17U fork: holds the frames' zoom until the lens picked is switched in (camera/DigitalZoom.h). */
    external fun holdDigitalZoom()
    /** Rawr 17U fork (Dec 23, audit 10): each frame takes its own lens's zoom (debug.rawr.zoom_per_lens, read once). */
    external fun zoomPerLens(): Boolean
    external fun setDigitalZoomForLens(lensId: String, zoom: Float)
    external fun snapDigitalZoomAllLenses()
    /** Whether a frame of this lens was drawn in the last 150 ms (viewfinder or recording). */
    external fun digitalZoomLensDrawn(lensId: String): Boolean
    /** Rawr 17U fork: HEVC / APV recordings follow the digital zoom live (the grip's zoom while recording). */
    external fun setVideoLiveZoom(on: Boolean)
    /** JPEG output primaries for the next shutters: false = sRGB, true = Display P3. Thread-safe. */
    external fun setPhotoDisplayP3(enabled: Boolean)
    external fun setVideoPreviewCrop(handle: Long, width: Int, height: Int, aspectNum: Int, aspectDen: Int, halve: Boolean)
    external fun prewarmVideo(handle: Long, width: Int, height: Int, bitDepth: Int)
    /** Rawr 17U fork: Open Gate's stabilisation crop, sixty-fourths a side kept (0 = none; video/VideoStabCrop). */
    external fun setVideoStabCrop(handle: Long, sixtyFourths: Int)
    external fun releaseVideoProcessing(handle: Long)
    /** Process-wide: prepares the HEVC encoder the next recording takes. */
    external fun prewarmVideoEncoder(width: Int, height: Int, fps: Int, bitrate: Int, intraFrames: Int,
                                     bitrateMode: Int, maxBFrames: Int, bitDepth: Int)
    external fun releaseVideoEncoderPrewarm()
    external fun videoStats(handle: Long): String
    /** Night Astro's probe (Dec 9): the latest viewfinder frame's exposure and scene median, as JSON. */
    external fun nightProbe(handle: Long): String
    external fun setNightProbeActive(handle: Long, on: Boolean)
    external fun setVideoImageSettings(handle: Long, lensShadingEnabled: Boolean,
        highlightEnabled: Boolean, highlightMethod: Int, highlightThreshold: Float,
        highlightCompression: Float, fccSteps: Int, defringeStrength: Float,
        waveletDenoiseStrength: Float, waveletDenoiseDetail: Float,
        waveletDenoiseLuma: Float, waveletDenoiseScales: Int, distortionEnabled: Boolean)
    external fun setRecordingFps(handle: Long, fps: Int): Boolean
    /** Rawr 17U fork: RAW video's monitor surface (a SurfaceView sized to a camera output size); null removes it. */
    external fun setRawVideoMonitor(handle: Long, surface: android.view.Surface?)
    external fun setRawVideoMonitorActive(handle: Long, on: Boolean): Boolean

    external fun setScopeDeviceRotationDegrees(handle: Long, deviceRotationDegrees: Int)

    external fun setCameraActive(handle: Long, active: Boolean)
    external fun setPreviewForeground(handle: Long, foreground: Boolean)
    external fun setUiPresentationActive(handle: Long, active: Boolean)
    external fun setInitialConfigReady(handle: Long)
    external fun setStillCaptureInFlight(handle: Long, begin: Boolean)
    external fun tickCameraSession(handle: Long)

    external fun flushDiagnostics(handle: Long)
    external fun canRecoverStills(handle: Long): Boolean
    external fun setVideoMode(handle: Long, video: Boolean, fps: Int)

    external fun setOisEnabled(handle: Long, enabled: Boolean)


    external fun setAntibandingMode(handle: Long, mode: Int)

    /** Period of the flicker the phone's flicker sensor confirmed, 0 = none; rawr AE keeps its shutter in step. */
    external fun setSensedFlickerPeriodNs(handle: Long, periodNs: Long)

    external fun selectLens(handle: Long, lensId: String)
    // Rawr 17U fork: the zoom nears this lens (bring it up early); Settings > Capture > Lens switch (0, 1, 2).
    external fun prewarmLens(handle: Long, lensId: String)
    external fun setLensSwitchMode(mode: Int)
    /** Rawr 17U fork: whether the lens's RAW fills the running recording's frame (true when not recording). */
    external fun videoLensFits(handle: Long, lensId: String): Boolean

    /** Lens profile JSON (native CameraProfileJson); false when malformed or pinned by a debug setprop. */
    external fun setCameraProfile(handle: Long, json: String): Boolean

    /** This device's built-in lens profile JSON (matched natively from system properties). */
    external fun builtInCameraProfile(): String
    external fun deviceCameraProfiles(): Array<String>

    /** A lens camera profile (.dcp) file: [error, name, summary]; error is empty when the app can use it. */
    external fun inspectCameraProfile(path: String): Array<String>

    external fun setPreferredCameraId(handle: Long, cameraId: String?)

    external fun setPreferredAccessRoute(handle: Long, route: String?)

    external fun setPreferredColorMode(handle: Long, mode: String?)


    external fun setPipelineDiagnostic(handle: Long, mode: Int)

    external fun setExperimentalZeroCopy(handle: Long, enabled: Boolean)

    external fun setExperimentalMultiframeEnabled(handle: Long, enabled: Boolean)
    external fun setHdrPlusHeadroomMaxEv(handle: Long, maxEv: Float)

    external fun setPersistentEngineEnabled(handle: Long, enabled: Boolean)

    external fun setAssetManager(handle: Long, assetManager: android.content.res.AssetManager)

    external fun setFilmSimEnabled(handle: Long, enabled: Boolean)

    external fun setViewfinderDivisor(handle: Long, divisor: Int)

    external fun setFilmSimLook(handle: Long, values: FloatArray, enums: IntArray)

    /** Rawr 17U fork: split compare while a film-sheet card is held; null arrays end it. */
    external fun setFilmCompareLook(handle: Long, values: FloatArray?, enums: IntArray?, mode: Int)

    external fun setLensShadingCorrectionEnabled(handle: Long, enabled: Boolean)

    external fun setHighlightReconstructionEnabled(handle: Long, enabled: Boolean)

    /** Undistorts the photo viewfinder with the lens profile calibration (photo Distortion correction). */
    external fun setDistortionCorrectionEnabled(handle: Long, enabled: Boolean)

    external fun setMaxAePostGain(handle: Long, gain: Float)

    external fun setPostGainKneeWidthEv(handle: Long, widthEv: Float)

    external fun setAutoKeyMode(handle: Long, mode: Int)
    external fun setLocalTone(handle: Long, shadowsEv: Float, highlightsEv: Float, sigma: Float, coarsestMip: Int, boostLocalContrast: Boolean, shadowDetail: Float)

    external fun setExpectedMergeFrames(handle: Long, frames: Int)

    external fun setAutoMinFps(handle: Long, fps: Int)
    external fun setAePriorityDisabled(handle: Long, disabled: Boolean)
    external fun setFaceDetectionEnabled(handle: Long, enabled: Boolean)
    external fun setRawrAutoExposure(
        handle: Long,
        enabled: Boolean,
        nightLook: Int,
        isoMin: Int,
        isoMax: Int,
        shutterStartNs: Long,
        shutterMaxNs: Long,
        balanceEv: Float,
        maxDigitalGainEv: Float,
        speed: Int,
        metering: Int,
        tuned17u: Boolean
    )

    external fun setPersistentDiagnosticsEnabled(handle: Long, enabled: Boolean)

    external fun setPersistZslRingEnabled(handle: Long, enabled: Boolean)



    external fun prepareExperimentalMultiframe(handle: Long, maxFrames: Int, longFrames: Int, rextureLongFrame: Boolean, quadMerge: Boolean): Int

    /** Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5): 0 off, 1 auto, 2 on, 3 torch. */
    external fun setFlashMode(handle: Long, mode: Int)

    /** From apos-fandango's rawr-xiaomi14u (Night): ends a long-exposure burst now (the frames in are merged). */
    external fun stopLongExposureBurst(handle: Long): Boolean

    external fun startPreparedMultiframeCapture(
        handle: Long,
        baseDngOutputFd: Int,
        mergedDngOutputFd: Int,
        jpegOutputFd: Int,
        jpegQuality: Int,
        jpegChromaSubsampling: Int,
        pipelineDiagnosticsEnabled: Boolean,
        colorRenderProfile: Int,
        importedLutProfileId: String,
        rendererDisplayName: String,
        demosaicAlgorithm: Int,
        dualAutoContrast: Boolean,
        dualContrastPercent: Float,
        fccSteps: Int,
        lensShadingCorrectionEnabled: Boolean,
        highlightReconstructionEnabled: Boolean,
        deviceRotationDegrees: Int,
        wallClockMillis: Long,
        utcOffsetMinutes: Int,
        deviceMake: String,
        deviceModel: String,
        baseDngDisplayName: String,
        mergedDngDisplayName: String,
        jpegDisplayName: String,
        dumpRzslRequested: Boolean,
        tuningValues: FloatArray,
        baseFrameMode: Int,
        distortionCorrectionEnabled: Boolean,
        filmDescription: String?,
        defringeEnabled: Boolean,
        defringeStrength: Float,
        defringeEdgeThreshold: Float,
        defringeLumaFloor: Float,
        // Collapsed denoise spec (see DenoiseConfig.toModesArray /
        // toStrengthsArray): modes[master, waveletScales],
        // strengths[waveletStrength, waveletDetail, waveletLuma].
        denoiseModes: IntArray,
        denoiseStrengths: FloatArray,
        captureRecipe: String = "",
        captureTone: FloatArray? = null,
        captureFilmValues: FloatArray? = null,
        captureFilmEnums: IntArray? = null,
        captureFilmEnabled: Boolean = false,
        ultraHdrEnabled: Boolean = false,
        // Fixed at 95: no UI setting exists yet, StillCaptureCoordinator never
        // forwards a quality. q95 keeps JPEG contours down in sky gradients.
        ultraHdrGainmapQuality: Int = 95,
        dngCompression: Int = 0,
        gps: CaptureGps? = null,
        // {pitch, roll} degrees, NaN roll = absent; null = no reading. See CaptureLevel.toNative.
        level: FloatArray? = null,
        // {lux, cctK, flickerHz, flickerRawHz}, NaN = unknown; null = no light sensor. See AuxSensorReading.toNative.
        ambient: FloatArray? = null,
        // Shutter press, SystemClock.elapsedRealtimeNanos (CLOCK_BOOTTIME); 0 = unknown.
        pressedAtNs: Long = 0L
    ): Long

    external fun cancelPreparedMultiframeCapture(handle: Long)

    external fun setInternalTraceCaptureEnabled(handle: Long, enabled: Boolean)

    external fun setCpuRawCopyProbeFrames(handle: Long, frames: Int)

    external fun setMonitoringOverlay(handle: Long, mode: Int, focusSensitivity: Float)

    external fun setScopePresentationState(
        handle: Long,
        types: IntArray,
        modes: IntArray,
        rotations: IntArray,
        rects: FloatArray
    )

    external fun requestRawStillCapture(
        handle: Long,
        dngOutputFd: Int,
        jpegOutputFd: Int,
        jpegQuality: Int,
        jpegChromaSubsampling: Int,
        pipelineDiagnosticsEnabled: Boolean,
        colorRenderProfile: Int,
        importedLutProfileId: String,
        rendererDisplayName: String,
        demosaicAlgorithm: Int,
        dualAutoContrast: Boolean,
        dualContrastPercent: Float,
        fccSteps: Int,
        lensShadingCorrectionEnabled: Boolean,
        highlightReconstructionEnabled: Boolean,
        deviceRotationDegrees: Int,
        wallClockMillis: Long,
        utcOffsetMinutes: Int,
        deviceMake: String,
        deviceModel: String,
        dngDisplayName: String,
        jpegDisplayName: String,
        distortionCorrectionEnabled: Boolean,
        filmDescription: String?,
        defringeEnabled: Boolean,
        defringeStrength: Float,
        defringeEdgeThreshold: Float,
        defringeLumaFloor: Float,
        // Collapsed denoise spec (see DenoiseConfig.toModesArray /
        // toStrengthsArray): modes[master, waveletScales],
        // strengths[waveletStrength, waveletDetail, waveletLuma].
        denoiseModes: IntArray,
        denoiseStrengths: FloatArray,
        captureRecipe: String = "",
        captureTone: FloatArray? = null,
        captureFilmValues: FloatArray? = null,
        captureFilmEnums: IntArray? = null,
        captureFilmEnabled: Boolean = false,
        ultraHdrEnabled: Boolean = false,
        // Fixed at 95: no UI setting exists yet, StillCaptureCoordinator never
        // forwards a quality. q95 keeps JPEG contours down in sky gradients.
        ultraHdrGainmapQuality: Int = 95,
        dngCompression: Int = 0,
        gps: CaptureGps? = null,
        // {pitch, roll} degrees, NaN roll = absent; null = no reading. See CaptureLevel.toNative.
        level: FloatArray? = null,
        // {lux, cctK, flickerHz, flickerRawHz}, NaN = unknown; null = no light sensor. See AuxSensorReading.toNative.
        ambient: FloatArray? = null
    ): Long

    external fun pollDngWriteCompletion(handle: Long): String

    external fun stillCaptureHoldsCamera(handle: Long): Boolean

    external fun pollJpegWriteCompletion(handle: Long): String

    external fun recoverStill(handle: Long, name: String, multiframe: Boolean, dng: Int, merged: Int, jpeg: Int): Long
    external fun runHighlightReplay(handle: Long, inputPath: String): String

    external fun cameraControlSnapshot(handle: Long): String

    /** Per-camera exposure/WB/focus memory as text (one line per camera). */
    external fun exportCameraControls(handle: Long): String

    /** Restores that memory; [applyOpen] also applies the open camera's line (UNDO). */
    external fun importCameraControls(handle: Long, text: String, applyOpen: Boolean)

    /** Back to automatic exposure, WB and focus: the open camera, or every camera. */
    external fun resetCameraControls(handle: Long, allCameras: Boolean)

    /** One exposure/WB/focus set for every camera (true) or one per camera (false). */
    external fun setSharedCameraControls(handle: Long, shared: Boolean)

    /** Read-only camera discovery; no preview handle or open camera is required. */
    external fun cameraVideoCapabilitiesSnapshot(): String

    /** Camera inventory for lens settings (native CameraProbe); does not open any camera. */
    external fun probeCameras(): String

    /** Opens [cameraId] briefly to read default request keys and resolve [names] to tag ids. */
    external fun probeCameraKeys(cameraId: String, names: Array<String>): String

    /** Container orientation from the selected native camera context; -1 means unavailable. */
    external fun videoRotationDegrees(handle: Long, deviceRotationDegrees: Int): Int

    /** Face detections in display-normalized coords as JSON [[x,y,w,h,score],...]. */
    external fun faceDetectionsSnapshot(handle: Long): String

    external fun setExposureMode(handle: Long, mode: Int)

    external fun setManualExposureTimeNs(handle: Long, exposureTimeNs: Long)
    external fun setShutterAngleDegrees(handle: Long, degrees: Double)

    external fun setManualSensitivity(handle: Long, sensitivity: Int)

    external fun setExposureCompensationSteps(handle: Long, steps: Int)
    /** Rawr 17U fork: the tele's optical zoom position (3.2 = 75 mm to 4.3 = 100 mm); <= 0 gives the profile's back. */
    external fun setOpticalZoomCode(handle: Long, code: Double)

    external fun setWhiteBalanceMode(handle: Long, mode: Int, requestId: Long)

    external fun setWhiteBalanceTempTint(handle: Long, temperatureK: Int, tint: Int, editedAxes: Int, requestId: Long)
    external fun pickWhiteBalance(handle: Long, x: Float, y: Float)

    external fun setWhiteBalanceLocked(handle: Long, temperatureK: Int, tint: Int, requestId: Long)

    external fun setSpotAeTarget(handle: Long, active: Boolean, x: Float, y: Float)

    external fun setFocusMode(handle: Long, mode: Int, x: Float, y: Float, requestId: Long)

    external fun focusAt(handle: Long, x: Float, y: Float, requestId: Long)

    external fun clearTapAf(handle: Long, requestId: Long)

    external fun setManualFocusNormalized(handle: Long, normalized: Float, requestId: Long)

    external fun setQuickToneNativeValue(handle: Long, target: Int, value: Float)

    external fun setColorRenderProfile(handle: Long, profile: Int, importedLutProfileId: String)

    external fun setLookEngineEnabled(handle: Long, enabled: Boolean)
    /** Look engine look: LookSettings.toControls() + the Look LUT's imported profile id ("" = none). */
    external fun setLook(handle: Long, controls: FloatArray, lookLutId: String)

    /** All AgX controls in AgxParameter (native AgxControl) order. */
    external fun setAgxParameters(handle: Long, controls: FloatArray)

    external fun setTonemapParameters(
        handle: Long,
        exposureEV: Float,
        blackPointEV: Float,
        shadowLiftEV: Float,
        midtoneLiftEV: Float,
        contrast: Float,
        whitePointEV: Float,
        highlightBiasEV: Float,
        saturation: Float,
        vibrance: Float
    )

}
