package com.rawr.camera.integration

import com.rawr.camera.architecture.*
import com.rawr.camera.model.*
import com.rawr.camera.model.TonemapControlContract
import com.rawr.camera.ui.isFrontLens
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Production capture-screen application adapter.
 *
 * Kotlin owns only UI/application state and semantic dispatch. Camera legality, Camera2
 * request/result state, AF regions and manual controls are native C++ responsibilities.
 */
class NativeCaptureScreenController(
    private val coordinator: RawPreviewCoordinator,
    private val requestStillCapture: (CaptureOutputFormat) -> Long,
    private val onCaptureQueued: (CaptureOutputFormat) -> Unit = {},
    private val pollStillCompletion: () -> List<StillCaptureCoordinator.CompletionEvent>,
    private val onToneScrubbed: (ToneParameter, Int) -> Unit = { _, _ -> },
    private val onRenderExposureScrubbed: (Int) -> Unit = {},
    private val onAgxControl: (com.rawr.camera.settings.model.AgxParameter, Float?) -> Unit = { _, _ -> },
    private val onCapturePreferencesChanged: (CaptureUiState, CaptureUiState) -> Unit = { _, _ -> },
    private val videoLocked: () -> Boolean = { false },
    private val onRawCpuIngress: () -> Unit = {},
    /** A lens switch was accepted (persisted as the next launch's lens). */
    private val onLensSelected: (String) -> Unit = {},
    /** A continuous-AF tap was accepted / ended (FramingChangeWatcher releases it when the framing changes). */
    private val onTapFocusStarted: () -> Unit = {},
    private val onTapFocusEnded: () -> Unit = {},
    /** Native kept the tap past its dwell (continuous AF follows it until it is released). */
    private val onTapFocusKept: () -> Unit = {},
    /** Rawr 17U fork: the last lens of each mode (Photo, Video), restored when the mode changes. */
    private val modeLens: (CaptureMode) -> String? = { null },
    private val rememberModeLens: (CaptureMode, String) -> Unit = { _, _ -> },
    dispatcher: CoroutineDispatcher = Dispatchers.Default,
    private val foregroundToken: () -> Any?
) : CaptureScreenController {
    private val mutableState =
        MutableStateFlow(
            CaptureUiState(
                capabilities = NativeCapabilityProjection.pending(),
                // Empty until native reports the lens it opened.
                selectedLensId = "",
                exposureApplied = ExposureAppliedState.pending(),
                focus = FocusUiState(status = TargetStatus.Hidden)
            )
        )
    override val state: StateFlow<CaptureUiState> = mutableState.asStateFlow()

    private companion object NightConstants {
        /** The 1x at its widest (from apos-fandango's rawr-xiaomi14u; the 17 Ultra's 1x is about f/1.67). */
        const val NIGHT_F_NUMBER = 1.67
        const val NIGHT_SETTLE_MS = 600L
        /** STAR TRAILS (from apos-fandango's Rawr X14U): the live build-up's width (the viewfinder's). */
        const val TRAILS_PREVIEW_WIDTH = 1440
        /** STAR TRAILS ends by itself at this phone temperature, keeping what it has. */
        const val TRAILS_STOP_TEMP_C = 45f
        /** A frame not in by its exposure plus this is counted lost (three in a row end the run). */
        const val TRAILS_FRAME_MARGIN_MS = 15_000L
        /** DRIVE on DOUBLE: the first photo's ghost width; a set's photo given up after this long. */
        const val COMBINE_PREVIEW_WIDTH = 960
        const val COMBINE_FRAME_MARGIN_MS = 10_000L
        /** A press during a lens switch waits this long at most for the new lens's first exposure. */
        const val PRESS_WAIT_FOR_LENS_MS = 3_000L
    }

    private val scope = CoroutineScope(SupervisorJob() + dispatcher)
    private val captureQueue = StillCaptureDispatchQueue(scope, onCaptureQueued, ::captureStill,
        onRejected = { format, error ->
            if (error != null) android.util.Log.e("RawrCamCapture", "Could not start photo processing", error)
            if (state.value.bracketHoldPresses > 0) update { it.copy(bracketHoldPresses = it.bracketHoldPresses - 1) }
            capturePresentation.rejected(format.jpeg)
        })
    private val overlayTriggers = OverlayTriggerManager(scope, coordinator::setMonitoringOverlay)
    private val focusRequestIds = java.util.concurrent.atomic.AtomicLong()
    private val snapshotPresentation = NativeCaptureSnapshotPresentation()
    private val whiteBalanceRequestIds = java.util.concurrent.atomic.AtomicLong()
    private val capturePresentation = StillCapturePresentation(scope, ::update)
    private val selfTimer = CaptureSelfTimer(scope, state, ::update, ::enqueueStillCapture, foregroundToken)
    // Once per process: the CPU path is a device/stream property, not a per-frame event.
    private var rawCpuIngressNotified = false
    private var rawCpuIngressSeen = 0

    init {
        // Native starts on the first lens of its profile; the snapshot's
        // profile lenses then reconcile selectedLensId.
        scope.launch {
            while (isActive) {
                // Rawr 17U fork: the snapshot only feeds the capture screen - while the app is in the background
                // (and nothing is being captured) it waits instead of polling and parsing 10 times a second.
                if (foregroundToken() == null && state.value.pendingCaptures.none { !it.terminal } &&
                    !state.value.bracketHoldActive && !state.value.longExposure.active) {
                    delay(250L)
                    continue
                }
                val snapshotStart = android.os.SystemClock.uptimeMillis()
                val snapshotJson = coordinator.cameraControlSnapshot()
                // Rawr 17U fork: a snapshot that waits on a busy lock leaves the hold-still pill behind (Dec 12).
                val snapshotMs = android.os.SystemClock.uptimeMillis() - snapshotStart
                if (snapshotMs >= 100L) android.util.Log.i("RawrCamCapture", "UI_SNAPSHOT_SLOW ms=$snapshotMs uptimeMs=$snapshotStart")
                val snapshot = NativeCameraUiSnapshot.parse(snapshotJson)
                if (snapshot != null) {
                    // Rawr 17U fork: only a lasting CPU ingress (3 snapshots in a row), not a lens switch's moment.
                    rawCpuIngressSeen = if (snapshot.rawCpuIngress) rawCpuIngressSeen + 1 else 0
                    if (rawCpuIngressSeen >= 3 && !rawCpuIngressNotified) {
                        rawCpuIngressNotified = true
                        onRawCpuIngress()
                    }
                    applyNativeSnapshot(snapshot)
                    applySlowShutterPending()
                    // NIGHT plans within the lens's longest shutter.
                    snapshotPresentation.exposureProjectionFor(state.value)?.let { p ->
                        p.shutterValuesNs.values.maxOrNull()?.let { com.rawr.camera.night.NightSettings.setMaxShutter(it / 1e9) }
                        p.isoValues.values.maxOrNull()?.let { com.rawr.camera.night.NightSettings.setMaxIso(it) }
                    }
                    val focus = state.value.focus
                    overlayTriggers.autofocusStatus(focus.status, focus.mode == FocusMode.Mf)
                    overlayTriggers.setManualFocus(focus.mode == FocusMode.Mf)
                }
                updateFaces(NativeCameraUiSnapshot.parseFaces(coordinator.faceDetectionsSnapshot()))

                // Applied exposure is display telemetry, not part of the AE loop.
                // 10 Hz is responsive enough and avoids unnecessary JNI/JSON/UI churn;
                // a bracket hold, a long exposure, or preview recovery polls faster
                // so the shutter ring start/end is shown promptly.
                delay(if (state.value.bracketHoldActive || state.value.restoringPreview ||
                    state.value.longExposure.active) 33 else 100)
            }
        }
        scope.launch {
            while (isActive) {
                captureQueue.poll { capturePresentation.completed(pollStillCompletion()) }
                // A finished capture is only published when this loop sees it: poll fast while one is in flight
                // (the 100 ms idle period added 50 ms on average to every capture), slowly otherwise.
                delay(if (state.value.pendingCaptures.any { !it.terminal }) 15 else 100)
            }
        }
    }

    override fun dispatch(action: CaptureAction) {
        if (videoLocked() && (action is SetCaptureMode || action is ToggleVideoLog || action is SetVideoAspect ||
                action is CycleVideoResolution || action is CycleVideoFps ||
                action is com.rawr.camera.architecture.SetVideoResolution || action is com.rawr.camera.architecture.SetVideoFps)) return
        if ((action is ScrubTone || action is ScrubRenderExposure || action is SetAgxControl ||
                action is SetRenderExposureTenths) &&
            state.value.captureMode == CaptureMode.Video && state.value.videoLogEnabled) return
        when (action) {
            is PresentationCaptureAction -> {
                val before = state.value
                update { CaptureReducer.reduce(it, action) }
                if (action is ToggleOverlayArmed || action is ToggleFalseColor ||
                    action is RestoreCapturePreferences
                ) {
                    syncOverlayArming()
                }
                selfTimer.reconcile()
                if (action is SetCaptureMode || action is CycleVideoFps || action is com.rawr.camera.architecture.SetVideoFps ||
                    action is RestoreCapturePreferences) {
                    val current = state.value
                    coordinator.setVideoMode(current.captureMode == CaptureMode.Video, current.videoFps)
                }
                // Rawr 17U fork: each mode keeps its own lens (Paulo: 1x DCG in Photo went with him to Video).
                if (action is SetCaptureMode && before.captureMode != state.value.captureMode) {
                    if (before.selectedLensId.isNotEmpty()) rememberModeLens(before.captureMode, before.selectedLensId)
                    val target = modeLens(state.value.captureMode)
                    if (target != null && target != state.value.selectedLensId) selectLens(target)
                }
                if (action !is RestoreCapturePreferences && action.isDurableCapturePreference()) {
                    onCapturePreferencesChanged(before, state.value)
                }
            }

            is ApplicationCaptureAction -> {
                dispatchApplication(action)
            }
        }
    }

    private fun dispatchApplication(action: ApplicationCaptureAction) {
        when (action) {
            is SetExposureMode -> {
                setExposureMode(action.mode)
            }

            is SetWhiteBalanceMode -> {
                setWhiteBalanceMode(action.mode)
            }

            is SetWhiteBalanceTempTint -> {
                setWhiteBalanceTempTint(action.temperatureK, action.tint)
            }

            is LockWhiteBalance -> {
                lockWhiteBalance(action.temperatureK, action.tint)
            }

            is SetExposureCandidate -> {
                setExposureCandidate(action)
            }

            // Rawr 17U fork: the S/I priority switch.
            is com.rawr.camera.architecture.TogglePriority -> togglePriority(action)

            is SyncToneControls -> {
                update {
                    it.copy(
                        blacks = action.blacks.coerceIn(-100, 100),
                        shadows = action.shadows.coerceIn(-100, 100),
                        contrast = action.contrast.coerceIn(-100, 100),
                        midtones = action.midtones.coerceIn(-100, 100),
                        highlights = action.highlights.coerceIn(-100, 100),
                        whites = action.whites.coerceIn(-100, 100),
                        saturation = action.saturation.coerceIn(-100, 100),
                        vibrance = action.vibrance.coerceIn(-100, 100),
                        renderExposureTenths = action.renderExposureTenths.coerceIn(
                            TonemapControlContract.EXPOSURE_MIN_TENTHS,
                            TonemapControlContract.EXPOSURE_MAX_TENTHS
                        )
                    )
                }
            }

            // Persisted by CaptureViewModel; LiveTonemapState applies it natively.
            is SetAgxControl -> onAgxControl(action.parameter, action.value)

            is SetRenderExposureTenths ->
                dispatchApplication(ScrubRenderExposure(action.tenths - state.value.renderExposureTenths))

            is ScrubRenderExposure -> {
                val next = CaptureTransitions.scrubRenderExposure(state.value, action.deltaTenths)
                mutableState.value = next
                // Persisted by CaptureViewModel; the settings publish applies the
                // complete ImageToneState to TonemapEngine.
                onRenderExposureScrubbed(next.renderExposureTenths)
            }

            is ScrubTone -> {
                val next = CaptureTransitions.scrubTone(state.value, action.target, action.delta)
                mutableState.value = next
                val value = next.toneValueFor(action.target)
                // Preserve the low-latency native shortcut for the two original quick controls.
                // All parameters are persisted/published by CaptureViewModel, which applies the
                // complete ImageToneState atomically to TonemapEngine.
                when (action.target) {
                    ToneParameter.Shadows -> {
                        coordinator.setQuickToneNativeValue(
                            0,
                            TonemapControlContract.shadowNativeFromUi(value.toFloat())
                        )
                    }

                    ToneParameter.Highlights -> {
                        coordinator.setQuickToneNativeValue(
                            1,
                            TonemapControlContract.highlightNativeFromUi(value.toFloat())
                        )
                    }

                    else -> {
                        Unit
                    }
                }
                onToneScrubbed(action.target, value)
                if (action.target == ToneParameter.Shadows || action.target == ToneParameter.Blacks) {
                    overlayTriggers.pulseShadow()
                }
            }

            is SelectLens -> {
                selectLens(action.id)
            }

            is PrewarmLens -> {
                // The lens in use too: native prewarmLens first stops parked lenses over the Lens switch limit.
                coordinator.prewarmLens(action.id)
            }

            is SetManualFocus -> {
                setManualFocus(action.normalized)
            }

            is ApplyCameraCapabilities -> {
                Unit
            }

            // Native snapshots are the only production capability authority.
            is FocusAt -> {
                focusAt(action.point)
            }

            is PickWhiteBalanceAt -> {
                update { it.copy(whiteBalancePickArmed = false) }
                if (state.value.capabilities.manualWhiteBalanceSupported) {
                    val p = action.point.clamped(0f)
                    coordinator.pickWhiteBalance(p.x, p.y)
                }
            }

            Refocus -> {
                focusAt(state.value.focus.target)
            }

            ClearAutofocus -> {
                clearAutofocus()
            }

            is SetFocusMode -> {
                setFocusMode(action.mode)
            }

            is ActivateSpotAe -> {
                android.util.Log.i("RawrTap", "SPOT_AE_ACTIVATE x=${action.point.x} y=${action.point.y} " +
                    "mode=${state.value.exposureControl.mode} wasActive=${state.value.spotAe.active}")
                if (state.value.exposureControl.mode == ExposureMode.Auto) {
                    update { CaptureTransitions.beginSpotAe(it, action.point) }
                    coordinator.setSpotAeTarget(true, action.point.x, action.point.y)
                }
            }

            is MoveSpotAe -> {
                if (state.value.exposureControl.mode == ExposureMode.Auto && state.value.spotAe.active) {
                    update { CaptureTransitions.moveSpotAe(it, action.point) }
                    coordinator.setSpotAeTarget(true, action.point.x, action.point.y)
                }
            }

            FinishSpotAeMove -> {
                if (state.value.exposureControl.mode == ExposureMode.Auto && state.value.spotAe.active) {
                    val target = state.value.spotAe.target
                    coordinator.setSpotAeTarget(true, target.x, target.y)
                }
            }

            CancelSpotAe -> {
                update(CaptureTransitions::cancelSpotAe)
                coordinator.setSpotAeTarget(false, 0.5f, 0.5f)
            }

            TriggerCapture -> {
                // Rawr 17U fork (Dec 19, vrel35): a press while the camera switches lenses (no exposure from the new
                // lens yet) was taken on the closing camera and lost without a word: 1x -> 50MP Q, the shutter
                // pressed 0.3 s after, no photo. It now waits for the new lens's first exposure (up to 3 s), then goes.
                if (state.value.exposureApplied.shutter == null) {
                    scope.launch {
                        val started = android.os.SystemClock.uptimeMillis()
                        while (state.value.exposureApplied.shutter == null &&
                            android.os.SystemClock.uptimeMillis() - started < PRESS_WAIT_FOR_LENS_MS) delay(30L)
                        android.util.Log.i("RawrCamCapture", "CAPTURE_PRESS_DEFERRED waitedMs=" +
                            "${android.os.SystemClock.uptimeMillis() - started} ready=${state.value.exposureApplied.shutter != null} " +
                            "lens=${state.value.selectedLensId}")
                        selfTimer.trigger()
                    }
                } else {
                    selfTimer.trigger()
                }
            }

            is SetFlashMode -> {
                com.rawr.camera.flash.FlashSettings.applied = action.mode
                coordinator.setFlashMode(action.mode)
            }
            is StartNight -> startNight(action)
            StopNight -> stopNight()
            is StartBracket -> startBracket(action)
            is com.rawr.camera.architecture.PreviewBracketFrame -> previewBracket(action.ev)
            is com.rawr.camera.architecture.PressCombine -> pressCombine(action.kind)
            com.rawr.camera.architecture.CancelCombine -> cancelCombine()
        }
    }

    private fun PresentationCaptureAction.isDurableCapturePreference(): Boolean = when (this) {
        CycleOutputFormat, is SetOutputFormat, ToggleWaveformMode, is SetWaveformMode -> true
        is ToggleOverlayArmed, is ToggleFalseColor, is ToggleScope -> true
        ToggleFilmSim, ToggleMultiframe -> true
        is SetCaptureLayout, is SetCaptureGrid -> true
        is SetCaptureMode, CycleVideoResolution, CycleVideoFps, is com.rawr.camera.architecture.SetVideoResolution,
        is com.rawr.camera.architecture.SetVideoFps, ToggleVideoLog, is SetVideoAspect, is SetPhotoAspect, is SetTeleZoomMm -> true
        CycleSelfTimer, is SetCaptureSelfTimer -> true
        else -> false
    }

    private fun syncOverlayArming() {
        overlayTriggers.setArmed(state.value.armedOverlays)
        overlayTriggers.setFalseColor(state.value.falseColorManual)
    }

    private fun setExposureMode(mode: ExposureMode) {
        if (mode !in state.value.capabilities.supportedExposureModes) return
        // Native camera state is authoritative for mode acceptance. The next
        // snapshot performs the UI transition only after Camera2/RAW-AE ownership
        // accepted the requested semantic mode.
        coordinator.setExposureMode(mode.ordinal)
    }

    private fun setWhiteBalanceMode(mode: WhiteBalanceMode) {
        val current = state.value
        val next = CaptureTransitions.requestWhiteBalanceMode(current, mode)
        if (next == current) return
        val requestId = whiteBalanceRequestIds.incrementAndGet()
        update {
            if (mode == WhiteBalanceMode.ManualTempTint) CaptureTransitions.requestWhiteBalanceMode(it, mode)
            else CaptureTransitions.snapWhiteBalanceDisplayToMode(it, mode, it.whiteBalanceTemperatureK, it.whiteBalanceTint)
        }
        coordinator.setWhiteBalanceMode(mode.awbValue, requestId)
    }

    private fun setWhiteBalanceTempTint(temperatureK: Int, tint: Int) {
        val current = state.value
        val next = CaptureTransitions.setWhiteBalanceTempTint(current, temperatureK, tint)
        if (next == current) return
        // Report gesture intent against what the user saw, not the native
        // request coordinate. Native seeds the untouched axis from live AWB.
        val editedAxes = if (current.whiteBalanceMode == WhiteBalanceMode.ManualTempTint) 3 else
            (if (temperatureK != current.whiteBalanceTemperatureK) 1 else 0) or
                (if (tint != current.whiteBalanceTint) 2 else 0)
        val requestId = whiteBalanceRequestIds.incrementAndGet()
        update { CaptureTransitions.setWhiteBalanceTempTint(it, temperatureK, tint) }
        coordinator.setWhiteBalanceTempTint(temperatureK, tint, editedAxes, requestId)
    }

    private fun lockWhiteBalance(temperatureK: Int, tint: Int) {
        val current = state.value
        val next = CaptureTransitions.lockWhiteBalance(current, temperatureK, tint)
        if (next == current) return
        val requestId = whiteBalanceRequestIds.incrementAndGet()
        update { CaptureTransitions.lockWhiteBalance(it, temperatureK, tint) }
        coordinator.setWhiteBalanceLocked(temperatureK, tint, requestId)
    }

    /**
     * Rawr 17U fork: the S/I priority switch (model/PriorityToggle.kt). S goes to I, anything else to S, each with the saved
     * value of that side (Settings > Photo > Capture > S/I Toggle), the nearest this lens offers; toAuto = back to Auto.
     * The mode request seeds the other axes from the live exposure (native), then the saved value replaces the fixed one.
     */
    private fun togglePriority(action: com.rawr.camera.architecture.TogglePriority) {
        val current = state.value
        val supported = current.capabilities.supportedExposureModes
        if (action.toAuto) {
            if (current.exposureControl.mode != ExposureMode.Auto) setExposureMode(ExposureMode.Auto)
            return
        }
        val target =
            if (current.exposureControl.mode == ExposureMode.ShutterPriority) ExposureMode.IsoPriority else ExposureMode.ShutterPriority
        if (target !in supported) return
        setExposureMode(target)
        val p = snapshotPresentation.exposureProjectionFor(state.value) ?: return
        val presets = com.rawr.camera.model.PriorityTogglePresets
        if (target == ExposureMode.IsoPriority) {
            presets.nearest(p.isoValues, com.rawr.camera.ui.PriorityToggleState.isoValue.toDouble())?.let { (id, iso) ->
                coordinator.setManualSensitivity(iso)
                update { CaptureTransitions.requestExposureCandidate(it, ExposureParameter.Iso, id) }
            }
        } else {
            presets.nearest(p.shutterValuesNs, com.rawr.camera.ui.PriorityToggleState.shutterNs.toDouble())?.let { (id, ns) ->
                coordinator.setManualExposureTimeNs(ns)
                update { CaptureTransitions.requestExposureCandidate(it, ExposureParameter.Shutter, id) }
            }
        }
    }

    private fun setExposureCandidate(action: SetExposureCandidate) {
        val p = snapshotPresentation.exposureProjectionFor(state.value) ?: return
        when (action.parameter) {
            ExposureParameter.Iso -> {
                p.isoValues[action.candidateId]?.let(coordinator::setManualSensitivity)
            }

            ExposureParameter.Shutter -> {
                // Rawr 17U fork: 1/50 or 1/30 past 30 fps: the recording goes to 30 fps, then that shutter is set.
                if (action.candidateId.startsWith(SLOW_SHUTTER_PREFIX)) {
                    val d = action.candidateId.removePrefix(SLOW_SHUTTER_PREFIX).toIntOrNull() ?: return
                    slowShutterPending = d
                    val before = state.value
                    update { it.copy(videoFps = 30) }
                    coordinator.setVideoMode(true, 30)
                    onCapturePreferencesChanged(before, state.value)
                    android.util.Log.i("RawrCamVideo", "VIDEO_SLOW_SHUTTER 1/$d -> 30 fps")
                    return
                }
                p.shutterAnglesDeg[action.candidateId]?.let(coordinator::setShutterAngleDegrees)
                    ?: p.shutterValuesNs[action.candidateId]?.let(coordinator::setManualExposureTimeNs)
            }

            ExposureParameter.Ev -> {
                p.evSteps[action.candidateId]?.let(coordinator::setExposureCompensationSteps)
            }
        } ?: return
        update { CaptureTransitions.requestExposureCandidate(it, action.parameter, action.candidateId) }
        overlayTriggers.pulseRawHighlight()
    }

    /** Rawr 17U fork: the slow shutter picked past 30 fps, set once the camera runs 30 fps (its angle exists then). */
    private var slowShutterPending: Int? = null

    private fun applySlowShutterPending() {
        val d = slowShutterPending ?: return
        val current = state.value
        if (current.captureMode != CaptureMode.Video || current.videoFps > 30) {
            if (current.captureMode != CaptureMode.Video) slowShutterPending = null
            return
        }
        val p = snapshotPresentation.exposureProjectionFor(current) ?: return
        val angle = 360.0 * current.videoFps / d
        val match = p.shutterAnglesDeg.entries.firstOrNull { kotlin.math.abs(it.value - angle) < 0.01 } ?: run {
            slowShutterPending = null
            android.util.Log.w("RawrCamVideo", "VIDEO_SLOW_SHUTTER no angle for 1/$d at ${current.videoFps} fps")
            return
        }
        slowShutterPending = null
        coordinator.setShutterAngleDegrees(match.value)
        update { CaptureTransitions.requestExposureCandidate(it, ExposureParameter.Shutter, match.key) }
    }

    // Rawr 17U fork: a lens tapped while a photo's frames are still coming in ("Hold still": a full-size burst of the
    // 50 MP lenses, HDR+ Bracketed's post-shutter frames) waits for them. Switching at once closed the camera under
    // the burst: the photo was lost ("Full-resolution acquisition failed") and the hold never ended, so the shutter
    // kept spinning. At most 5 s, so a hold that never ends cannot keep the lens.
    @Volatile private var pendingLensId: String? = null
    private var pendingLensJob: kotlinx.coroutines.Job? = null

    private fun selectLens(lensId: String) {
        if (state.value.bracketHoldActive) {
            pendingLensId = lensId
            if (pendingLensJob?.isActive != true) {
                pendingLensJob = scope.launch {
                    val deadline = android.os.SystemClock.uptimeMillis() + 5_000L
                    while (state.value.bracketHoldActive && android.os.SystemClock.uptimeMillis() < deadline) delay(50)
                    pendingLensId?.let {
                        pendingLensId = null
                        selectLensNow(it)
                    }
                }
            }
            return
        }
        pendingLensId = null
        selectLensNow(lensId)
    }

    private fun selectLensNow(lensId: String) {
        val target = state.value.capabilities.lenses.firstOrNull { it.id == lensId } ?: return
        if (videoLocked()) {
            // Rawr 17U fork, lens switch while recording: not in RAW video, not to a lens whose RAW is smaller than
            // the recording's frame (Open Gate: the tele's 4080 against 4096), and not to the front camera while it is
            // already in the picture (PIP/DUAL holds it).
            if (com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw) return
            if (!coordinator.videoLensFits(lensId)) return
            if (com.rawr.camera.video.FrontPip.enabled && target.isFrontLens()) return
        }
        // Rawr 17U fork (Dec 22): the old lens's zoom is held before the state names the new lens: the zoom collector
        // runs inline on that update and sends the new lens's zoom, which the hold (taken after it) froze on the old
        // lens's frames for the whole switch.
        coordinator.holdDigitalZoom()
        snapshotPresentation.invalidate()
        // Invalidate pending gestures and acknowledge their clear before the
        // new lens is selected. Older tap snapshots cannot reopen its box.
        coordinator.clearFocus(focusRequestIds.incrementAndGet())
        onTapFocusEnded()
        selfTimer.cancel()
        update { current ->
            val pending = CaptureTransitions.applyCameraCapabilities(
                current, NativeCapabilityProjection.pending(current.capabilities.lenses)
            )
            CaptureTransitions.selectLens(pending, lensId).copy(
                exposureApplied = ExposureAppliedState.pending(),
                sensitivityBoost = null,
                rawFps = null,
                viewfinderFps = null,
                faceDetections = emptyList(),
                focus =
                    pending.focus.copy(
                        status = TargetStatus.Hidden,
                        appliedFocusDiopters = null,
                        backendNativeReadout = null
                    )
            )
        }
        coordinator.selectLens(lensId)
        onLensSelected(lensId)
        rememberModeLens(state.value.captureMode, state.value.selectedLensId)
    }

    private fun focusAt(point: NormalizedPoint) {
        if (!state.value.capabilities.tapAfSupported) return
        val p = point.clamped(0f)
        val requestId = focusRequestIds.incrementAndGet()
        update { CaptureTransitions.beginAutofocus(it, p) }
        overlayTriggers.autofocusStart()
        coordinator.focusAt(p.x, p.y, requestId)
        // Continuous AF holds the tap until the framing changes; a locked AF tap holds regardless.
        if (state.value.focus.mode == FocusMode.Af) onTapFocusStarted() else onTapFocusEnded()
    }

    /**
     * Back to full auto (retap on the box / auto-dismiss / Af entry): hides
     * the box and drops the native tap region + trigger so continuous AF
     * meters the full frame again.
     */
    private fun clearAutofocus() {
        val requestId = focusRequestIds.incrementAndGet()
        update(CaptureTransitions::clearAutofocus)
        overlayTriggers.autofocusCancel()
        coordinator.clearFocus(requestId)
        onTapFocusEnded()
    }

    /** Face boxes are ephemeral display data: replace when changed, never accumulate. */
    private fun updateFaces(faces: List<FaceDetection>) {
        if (state.value.faceDetections != faces) {
            update { it.copy(faceDetections = faces) }
        }
    }

    private fun setFocusMode(mode: FocusMode) {
        val state = state.value
        if (mode == FocusMode.Mf && !state.capabilities.manualFocus.supported) return
        if (mode == FocusMode.AfLock && !state.capabilities.tapAfSupported) return
        val requestId = focusRequestIds.incrementAndGet()
        val nativeMode =
            when (mode) {
                FocusMode.Af -> 0
                FocusMode.AfLock -> 1
                FocusMode.Mf -> 2
            }
        val target = state.focus.target.clamped(0f)
        coordinator.setFocusMode(nativeMode, target.x, target.y, requestId)
        onTapFocusEnded()
        if (mode == FocusMode.AfLock) overlayTriggers.autofocusStart()
        update { NativeFocusPresentation.requestMode(it, mode) }
    }

    private fun setManualFocus(normalized: Float) {
        if (!state.value.capabilities.manualFocus.supported) return
        val requestId = focusRequestIds.incrementAndGet()
        update { NativeFocusPresentation.requestManualFocus(it, normalized) }
        coordinator.setManualFocusNormalized(normalized, requestId)
        onTapFocusEnded()
        overlayTriggers.pulsePeakManual()
    }

    // ---- Night (from apos-fandango's rawr-xiaomi14u, Dec 4-5) -----------------------------------------------------
    // The press plans the shot from the viewfinder's own exposure (NightPlanner), sets that shutter and ISO manually,
    // and takes one merged still of the planned frame count: a shutter past the viewfinder cap goes through the
    // long-exposure burst, so the frames are taken after the press. When the frames are in, the exposure goes back.
    private var nightJob: Job? = null

    private fun stopNight() {
        val run = com.rawr.camera.night.NightRun.run.value ?: return
        if (run.acquired || run.stopping) return
        com.rawr.camera.night.NightRun.stopping()
        // STAR TRAILS: the run loop sees it, lets the frame in flight finish and saves what it has.
        if (com.rawr.camera.night.NightRun.trailsFrames) return
        scope.launch(Dispatchers.IO) {
            val stopped = coordinator.stopLongExposureBurst()
            android.util.Log.i("RawrNight", "NIGHT_STOP stopped=$stopped")
        }
    }

    private fun startNight(action: StartNight) {
        if (nightJob?.isActive == true || com.rawr.camera.night.NightRun.run.value != null) return
        val token = foregroundToken() ?: return
        val current = state.value
        val p = snapshotPresentation.exposureProjectionFor(current) ?: return
        val shutterNs = current.exposureApplied.shutter?.sourceCandidateId?.let { p.shutterValuesNs[it] }
        val iso = current.exposureApplied.iso?.sourceCandidateId?.let { p.isoValues[it] }
        if (shutterNs == null || iso == null) {
            android.util.Log.w("RawrNight", "NIGHT_NO_METER shutter=${current.exposureApplied.shutter} iso=${current.exposureApplied.iso}")
            return
        }
        val motion = com.rawr.camera.night.NightMotion.reading.value
        val maxShutterS = p.shutterValuesNs.values.maxOrNull()?.let { it / 1e9 } ?: Double.MAX_VALUE
        // The viewfinder's AE at its limit: within 1/3 stop of the highest ISO, at 1/20 s or longer.
        val atLimit = com.rawr.camera.night.NightSettings.meterAtLimit(shutterNs / 1e9, iso, p.isoValues.values.maxOrNull())
        val shot = com.rawr.camera.night.NightPlanner.plan(action.plan, action.timeS, NIGHT_F_NUMBER, shutterNs / 1e9, iso,
            maxShutterS, atLimit)
        android.util.Log.i("RawrNight", "NIGHT_PLAN asked=${action.plan} time=${action.timeS} meter=${shutterNs / 1e9}s/iso$iso " +
            "max=${maxShutterS}s atLimit=$atLimit lift=${"%.2f".format(java.util.Locale.ROOT, com.rawr.camera.night.NightPlanner.brightenEv(com.rawr.camera.night.NightPlanner.ev100(NIGHT_F_NUMBER, shutterNs / 1e9, iso), atLimit))} -> ${shot.plan} ${shot.frames} x ${shot.frameShutterS}s iso${shot.iso} handheld=${shot.handheld} tooBright=${shot.tooBright} steady=${motion.steady} shake=${motion.shakeRadS}")
        // LONG (from apos-fandango's rawr-xiaomi14u): Light trails in a scene too bright for frames past 1/5 s (the plan
        // line says so): no shot.
        if (shot.tooBright) {
            android.util.Log.i("RawrNight", "NIGHT_TOO_BRIGHT ${shot.plan}: no run")
            return
        }
        val priorMode = current.exposureControl.mode
        // What Photo had set (M / S / I), put back after the shot.
        val priorShutterNs = p.shutterValuesNs[current.exposureControl.requestedShutterId]
        val priorIso = p.isoValues[current.exposureControl.requestedIsoId]
        if (shot.plan == com.rawr.camera.night.NightPlan.StarTrails) {
            nightJob = scope.launch {
                val probed = trailsProbe(shot)
                com.rawr.camera.night.NightRun.arm(probed, android.os.SystemClock.uptimeMillis())
                com.rawr.camera.night.NightRun.takeShot()  // no Night merge: the run takes single frames
                try {
                    // Rawr 17U fork (Dec 19): OIS off for the run. On the tripod the frames jumped 1-2 px against each
                    // other (the house in frames 1-3), the trails zigzagged with it; put back after.
                    coordinator.setOisEnabled(false)
                    android.util.Log.i("RawrNight", "TRAILS_OIS off")
                    coordinator.setExposureMode(ExposureMode.Manual.ordinal)
                    coordinator.setManualExposureTimeNs((probed.frameShutterS * 1e9).toLong())
                    coordinator.setManualSensitivity(probed.iso)
                    delay(NIGHT_SETTLE_MS)
                    runTrails(probed, token)
                } finally {
                    withContext(NonCancellable) {
                        coordinator.setOisEnabled(com.rawr.camera.video.StabilizerState.ois.value)
                        coordinator.setExposureMode(priorMode.ordinal)
                        if (priorMode != ExposureMode.Auto) {
                            priorShutterNs?.let(coordinator::setManualExposureTimeNs)
                            priorIso?.let(coordinator::setManualSensitivity)
                        }
                        com.rawr.camera.night.NightRun.clear()
                    }
                }
            }
            return
        }
        nightJob = scope.launch {
            com.rawr.camera.night.NightRun.arm(shot, android.os.SystemClock.uptimeMillis())
            try {
                coordinator.setExposureMode(ExposureMode.Manual.ordinal)
                coordinator.setManualExposureTimeNs((shot.frameShutterS * 1e9).toLong())
                coordinator.setManualSensitivity(shot.iso)
                // Let the camera take the new exposure before the press (a frame at the old one is still in flight).
                // LONG's short Smooth frames (up to the viewfinder's 1/5 s) are the viewfinder's own: wait until the
                // ring holds the planned count at the new exposure (from apos-fandango's rawr-xiaomi14u).
                val viewfinderFrames = shot.frameShutterS <= com.rawr.camera.night.NightPlanner.VIEWFINDER_MAX_S + 1e-9
                delay(NIGHT_SETTLE_MS + if (viewfinderFrames) (shot.totalS * 1000).toLong() + 150L else 0L)
                enqueueStillCapture(token)
                // The frames are in (or the shot failed): back to the viewfinder's exposure.
                val limitMs = (shot.totalS * 1000).toLong() + shot.frames * 1000L + 30_000L
                val done = withTimeoutOrNull(limitMs) {
                    com.rawr.camera.night.NightRun.run.first { it == null || it.acquired }
                }
                android.util.Log.i("RawrNight", "NIGHT_ACQUIRED hold=${done?.holdMs ?: -1}")
                done?.holdMs?.takeIf { it > 0 }?.let { delay(it) }
            } finally {
                withContext(NonCancellable) {
                    coordinator.setExposureMode(priorMode.ordinal)
                    if (priorMode != ExposureMode.Auto) {
                        priorShutterNs?.let(coordinator::setManualExposureTimeNs)
                        priorIso?.let(coordinator::setManualSensitivity)
                    }
                    com.rawr.camera.night.NightRun.clear()
                }
            }
        }
    }

    /**
     * STAR TRAILS' probe at the press (from apos-fandango's Rawr X14U, Dec 9 / Dec 17, his astroProbe): waits (up to
     * 2 s) for two viewfinder frames, reads the second's scene median and replans with it (NightPlanner.trailsForProbe:
     * a bright sky gets a lower ISO, then shorter frames). Here the frames are the viewfinder's own AE exposure, not a
     * Night one: the level is scaled by the exposure ratio. The plan as it was when no reading comes.
     */
    private suspend fun trailsProbe(shot: com.rawr.camera.night.NightShot): com.rawr.camera.night.NightShot {
        coordinator.setNightProbeActive(true)
        try {
            val started = android.os.SystemClock.uptimeMillis()
            var seen = 0
            var last: org.json.JSONObject? = null
            var lastKey = Double.NaN
            while (android.os.SystemClock.uptimeMillis() - started < 2_000L) {
                delay(100L)
                val j = runCatching { org.json.JSONObject(coordinator.nightProbe()) }.getOrNull() ?: continue
                if (!j.optBoolean("valid")) continue
                val key = j.optDouble("keyEv")
                if (key == lastKey) continue  // the same frame again
                lastKey = key
                last = j
                if (++seen >= 2) break
            }
            val j = last ?: run {
                android.util.Log.i("RawrNight", "NIGHT_PROBE none (no viewfinder frame): plan kept")
                return shot
            }
            val keyRel = j.optDouble("keyEv") - j.optDouble("clipEv")
            val (out, level) = com.rawr.camera.night.NightPlanner.trailsForProbe(
                shot, j.optDouble("shutterNs") / 1e9, j.optDouble("iso"), keyRel)
            android.util.Log.i("RawrNight", "NIGHT_PROBE shutter=${j.optDouble("shutterNs") / 1e9}s iso=${j.optDouble("iso")} " +
                "key=${"%.2f".format(java.util.Locale.ROOT, keyRel)}EV p90=${"%.2f".format(java.util.Locale.ROOT, j.optDouble("p90Ev") - j.optDouble("clipEv"))}EV " +
                "frames=$seen level=${"%.4f".format(java.util.Locale.ROOT, level)} -> ${out.frames} x ${out.frameShutterS}s " +
                "iso${out.iso} tooBright=${out.tooBright}${if (out == shot) " (kept)" else ""}")
            return out
        } finally {
            coordinator.setNightProbeActive(false)
        }
    }

    /**
     * NIGHT STAR TRAILS (from apos-fandango's Rawr X14U, Dec 17, his runTrails; here on this fork's still path): long
     * stills one at a time (the next asked for when the last one's RAW is in), each added to the native running combine,
     * the live build-up shown after each. Ends at the TIME, on the shutter, at 45 °C or when frames stop coming; then
     * the result is saved as the run's photo (DNG / JPEG as Photo's format). The frames are DNGs in their own folder,
     * Documents/Rawr Night/TRAILS_<date> (out of the galleries), for other stacking software.
     */
    private suspend fun runTrails(shot: com.rawr.camera.night.NightShot, token: Any) {
        val frameNs = (shot.frameShutterS * 1e9).toLong()
        val stamp = java.text.SimpleDateFormat("yyyyMMdd_HHmmss", java.util.Locale.US).format(java.util.Date())
        val started = android.os.SystemClock.uptimeMillis()
        var frames = 0  // frames the camera gave (used, or left out by the combine as smeared)
        var lost = 0
        var version = 0
        var reason = "time"
        coordinator.trailsArm(frameNs, TRAILS_PREVIEW_WIDTH)
        com.rawr.camera.night.NightRun.trailsFrames = true
        com.rawr.camera.night.NightRun.trails(com.rawr.camera.night.NightRun.Trails(0, 0L))
        // Documents, out of the galleries (vstar2: in DCIM every frame showed in Google Photos' timeline).
        com.rawr.camera.storage.CaptureFileNames.stillFolder = "Documents/Rawr Night/TRAILS_$stamp"
        android.util.Log.i("RawrNight", "TRAILS_START frame=${shot.frameShutterS}s iso=${shot.iso} frames=${shot.frames} folder=TRAILS_$stamp")
        try {
            while (currentCoroutineContext().isActive) {
                val run = com.rawr.camera.night.NightRun.run.value
                if (run == null || run.stopping) { reason = "stop"; break }
                if (shot.frames in 1..frames) { reason = "time"; break }
                val temp = com.rawr.camera.night.NightRun.phoneTempC
                if (temp.isFinite() && temp >= TRAILS_STOP_TEMP_C) { reason = "heat ${"%.1f".format(java.util.Locale.ROOT, temp)}C"; break }
                if (lost >= 3) { reason = "frames lost"; break }
                val before = coordinator.trailsStatus()
                com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("_TRAILS_%04d".format(java.util.Locale.US, frames + lost + 1))
                enqueueStillCapture(token, CaptureOutputFormat.Dng)
                // This frame's RAW in (used, left out as smeared, or refused), or given up after its exposure and a margin.
                // vstar2 (Dec 18): a frame the combine left out as smeared didn't change the used count, so the run
                // waited the whole margin for it and counted it lost: the frames taken in are counted now.
                val limit = android.os.SystemClock.uptimeMillis() + (shot.frameShutterS * 1000).toLong() + TRAILS_FRAME_MARGIN_MS
                var got = false
                while (android.os.SystemClock.uptimeMillis() < limit) {
                    delay(100L)
                    val s = coordinator.trailsStatus()
                    if (s[4] > before[4]) { got = true; break }
                    if (s[1] > before[1]) break
                }
                if (got) { frames++; lost = 0 } else lost++
                // The build-up after this frame (or the last one again when the frame was refused).
                val p = coordinator.trailsPreview(version)
                if (p != null) version = p[3]
                val prev = com.rawr.camera.night.NightRun.trails.value
                com.rawr.camera.night.NightRun.trails(com.rawr.camera.night.NightRun.Trails(
                    frames, android.os.SystemClock.uptimeMillis() - started,
                    p?.get(0) ?: prev?.width ?: 0, p?.get(1) ?: prev?.height ?: 0,
                    p?.copyOfRange(4, p.size) ?: prev?.argb, version))
                android.util.Log.i("RawrNight", "TRAILS_FRAME n=$frames got=$got lost=$lost status=${coordinator.trailsStatus().joinToString(",")}")
            }
        } finally {
            withContext(NonCancellable) {
                com.rawr.camera.night.NightRun.trails(com.rawr.camera.night.NightRun.trails.value?.copy(finishing = true, stopReason = reason))
                // A frame still on its way (the stop came mid-exposure): let it in, up to its exposure.
                val waitUntil = android.os.SystemClock.uptimeMillis() + (shot.frameShutterS * 1000).toLong() + 3_000L
                while (coordinator.stillCaptureHoldsCamera() && android.os.SystemClock.uptimeMillis() < waitUntil) delay(200L)
                com.rawr.camera.storage.CaptureFileNames.stillFolder = null
                com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("")
                val status = coordinator.trailsStatus()
                android.util.Log.i("RawrNight", "TRAILS_END reason=$reason frames=${status[0]} refused=${status[1]} hot=${status[2]} " +
                    "minutes=${"%.1f".format(java.util.Locale.ROOT, (android.os.SystemClock.uptimeMillis() - started) / 60000.0)}")
                // The result: the next still adopts it (in Photo's format, among the photos).
                if (status[0] > 0 && coordinator.trailsRequestResult()) {
                    // It needs no camera frame: back to the viewfinder's exposure first, so the still doesn't ask the
                    // camera for another long one.
                    coordinator.setExposureMode(ExposureMode.Auto.ordinal)
                    delay(300L)
                    com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("_TRAILS")
                    enqueueStillCapture(token)
                    delay(1_500L)
                }
                com.rawr.camera.night.NightRun.trailsFrames = false
                coordinator.trailsDisarm()
            }
        }
    }

    // ---- DRIVE on DOUBLE / DIPTYCH (Rawr 17U fork) ----------------------------------------------------------------
    // Two presses, two ordinary photos (single frames, saved as usual, named _1 / _2); native keeps both RAWs
    // (CombineSession) and after the second the combined one is taken as a third still that adopts the result, as
    // NIGHT STAR TRAILS' result is (runTrails above, from apos-fandango's Rawr X14U). DOUBLE shows the first photo as a
    // ghost over the viewfinder while the second is framed.
    private var combineJob: Job? = null

    private fun pressCombine(kind: Int) {
        val drive = com.rawr.camera.burst.CombineDrive
        if (combineJob?.isActive == true || nightJob?.isActive == true || bracketJob?.isActive == true) return
        val token = foregroundToken() ?: return
        val run = drive.run.value
        val name = com.rawr.camera.burst.CombineDrive.name(kind)
        if (run == null || run.kind != kind) {
            // Not on the full-size (50 MP / 200 MP) routes: their frames don't come through as one packed RAW.
            if (state.value.fullSizeCapture) {
                android.util.Log.i("RawrCombine", "COMBINE_REFUSED full-size route")
                drive.finished("NOT ON 50 MP")
                return
            }
            coordinator.combineArm(kind, COMBINE_PREVIEW_WIDTH)
        }
        val shot = (run?.takeIf { it.kind == kind }?.taken ?: 0) + 1
        drive.set((run?.takeIf { it.kind == kind } ?: com.rawr.camera.burst.CombineDrive.Run(kind)).copy(busy = true))
        combineJob = scope.launch {
            var ok = false
            try {
                val before = coordinator.combineStatus()
                drive.shooting = true
                com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("_${name}_$shot")
                enqueueStillCapture(token)
                // This photo's RAW kept (or refused), or given up after a margin.
                val limit = android.os.SystemClock.uptimeMillis() + COMBINE_FRAME_MARGIN_MS
                while (android.os.SystemClock.uptimeMillis() < limit) {
                    delay(100L)
                    val s = coordinator.combineStatus()
                    if (s[0] > before[0]) { ok = true; break }
                    if (s[1] > before[1]) break
                }
                android.util.Log.i("RawrCombine", "COMBINE_SHOT kind=$name n=$shot kept=$ok status=${coordinator.combineStatus().joinToString(",")}")
                if (!ok) {
                    coordinator.combineDisarm()
                    drive.finished("NOT KEPT")
                    return@launch
                }
                if (shot == 1) {
                    val p = if (kind == com.rawr.camera.burst.CombineDrive.DOUBLE) coordinator.combinePreview(0) else null
                    drive.set(com.rawr.camera.burst.CombineDrive.Run(kind, taken = 1,
                        ghostWidth = p?.get(0) ?: 0, ghostHeight = p?.get(1) ?: 0,
                        ghost = p?.copyOfRange(4, p.size), version = p?.get(3) ?: 0))
                    return@launch
                }
                // Both in: the result is the next still's frame (no camera frame is waited for).
                while (coordinator.stillCaptureHoldsCamera()) delay(100L)
                if (!coordinator.combineRequestResult()) {
                    coordinator.combineDisarm()
                    drive.finished("NO RESULT")
                    return@launch
                }
                com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("_$name")
                enqueueStillCapture(token)
                delay(1_500L)
                drive.finished("$name · SAVED")
            } finally {
                withContext(NonCancellable) {
                    drive.shooting = false
                    com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("")
                    if (drive.run.value?.busy == true) {
                        coordinator.combineDisarm()
                        drive.finished("STOPPED")
                    }
                }
            }
        }
    }

    private fun cancelCombine() {
        if (combineJob?.isActive == true) return
        if (com.rawr.camera.burst.CombineDrive.run.value == null) return
        coordinator.combineDisarm()
        com.rawr.camera.burst.CombineDrive.finished("CANCELLED")
    }

    // ---- DRIVE on BRACKET (Rawr 17U fork; the idea and choices from apos-fandango's rawr-xiaomi14u) ----------------
    // One set per press: a photo per offset from the metered exposure, darkest first. Each is an ordinary photo (its
    // own DNG / JPEG in the gallery) taken as NIGHT takes its shot: the exposure set by hand, a moment for the camera
    // to take it, the press, and the next once that photo is saved. The ISO stays at the metered value and the
    // shutter changes; a shutter outside what the lens takes is clamped and the ISO makes up the rest. Merging is
    // off for these (one frame each). A press during a set stops it after the photo in flight.
    private var bracketJob: Job? = null

    // BRACKET preview (Oleg Seknin's idea; apos-fandango's rawr-xiaomi14u does it with a held frame on his ruler): the
    // meter and the exposure mode at the press, given back at the release.
    private data class BracketPreviewHold(val meterNs: Long, val meterIso: Int, val priorMode: ExposureMode,
                                          val priorNs: Long?, val priorIso: Int?)
    private var bracketPreview: BracketPreviewHold? = null

    private fun previewBracket(ev: Double?) {
        if (ev == null || bracketJob?.isActive == true) {
            val hold = bracketPreview ?: return
            bracketPreview = null
            coordinator.setBracketPreviewEv(Float.NaN)
            coordinator.setExposureMode(hold.priorMode.ordinal)
            if (hold.priorMode != ExposureMode.Auto) {
                hold.priorNs?.let(coordinator::setManualExposureTimeNs)
                hold.priorIso?.let(coordinator::setManualSensitivity)
            }
            android.util.Log.i("RawrBracket", "BRACKET_PREVIEW_END")
            return
        }
        val current = state.value
        val p = snapshotPresentation.exposureProjectionFor(current) ?: return
        val hold = bracketPreview ?: run {
            if (current.fullSizeCapture) return
            val ns = current.exposureApplied.shutter?.sourceCandidateId?.let { p.shutterValuesNs[it] } ?: return
            val iso = current.exposureApplied.iso?.sourceCandidateId?.let { p.isoValues[it] } ?: return
            if (ns <= 0L || iso <= 0) return
            BracketPreviewHold(ns, iso, current.exposureControl.mode,
                p.shutterValuesNs[current.exposureControl.requestedShutterId],
                p.isoValues[current.exposureControl.requestedIsoId]).also {
                bracketPreview = it
                coordinator.setExposureMode(ExposureMode.Manual.ordinal)
            }
        }
        // The camera at that frame's exposure as the set takes it (shutter first, ISO for the rest); the render gain
        // frozen at the press shows it darker or brighter.
        val minNs = p.shutterValuesNs.values.minOrNull() ?: hold.meterNs
        val maxNs = p.shutterValuesNs.values.maxOrNull() ?: hold.meterNs
        val minIso = p.isoValues.values.minOrNull() ?: hold.meterIso
        val maxIso = p.isoValues.values.maxOrNull() ?: hold.meterIso
        val want = hold.meterNs * Math.pow(2.0, ev)
        // The viewfinder runs at most 1/30 s a frame: a longer shutter is made up with ISO (shown, not taken).
        val ns = want.toLong().coerceIn(minNs, minOf(maxNs, 33_000_000L))
        val iso = Math.round(hold.meterIso * want / ns).toInt().coerceIn(minIso, maxIso)
        coordinator.setManualExposureTimeNs(ns)
        coordinator.setManualSensitivity(iso)
        coordinator.setBracketPreviewEv(ev.toFloat())
        android.util.Log.i("RawrBracket", "BRACKET_PREVIEW ev=${"%.2f".format(java.util.Locale.ROOT, ev)} " +
            "meter=${hold.meterNs}ns iso${hold.meterIso} -> ${ns}ns iso$iso")
    }

    private fun startBracket(action: StartBracket) {
        val drive = com.rawr.camera.burst.BurstDrive
        if (bracketJob?.isActive == true) {
            drive.bracketStop()
            return
        }
        if (nightJob?.isActive == true || action.evs.isEmpty()) return
        previewBracket(null)
        val token = foregroundToken() ?: return
        val current = state.value
        // Not on the full-size (50 MP) routes: the exposure can't change during those sessions (as apos-fandango's).
        if (current.fullSizeCapture) {
            android.util.Log.i("RawrBracket", "BRACKET_REFUSED full-size route")
            drive.bracketFinished("not on 50 MP")
            return
        }
        val p = snapshotPresentation.exposureProjectionFor(current)
        val meterNs = current.exposureApplied.shutter?.sourceCandidateId?.let { p?.shutterValuesNs?.get(it) }
        val meterIso = current.exposureApplied.iso?.sourceCandidateId?.let { p?.isoValues?.get(it) }
        if (p == null || meterNs == null || meterIso == null || meterNs <= 0L || meterIso <= 0) {
            android.util.Log.w("RawrBracket", "BRACKET_NO_METER shutter=${current.exposureApplied.shutter} iso=${current.exposureApplied.iso}")
            drive.bracketFinished("no meter")
            return
        }
        val minNs = p.shutterValuesNs.values.minOrNull() ?: meterNs
        val maxNs = p.shutterValuesNs.values.maxOrNull() ?: meterNs
        val minIso = p.isoValues.values.minOrNull() ?: meterIso
        val maxIso = p.isoValues.values.maxOrNull() ?: meterIso
        val priorMode = current.exposureControl.mode
        val priorShutterNs = p.shutterValuesNs[current.exposureControl.requestedShutterId]
        val priorIso = p.isoValues[current.exposureControl.requestedIsoId]
        // White balance held for the set (as apos-fandango's): on auto it followed each exposure (vbracket1: the dark
        // photos came out cyan, the bright ones magenta, under the same lights). Locked at what auto shows now, then
        // given back.
        val priorWb = current.whiteBalanceMode
        val wbK = current.whiteBalanceTemperatureK
        val wbTint = current.whiteBalanceTint
        android.util.Log.i("RawrBracket", "BRACKET_START wb=$priorWb ${wbK}K tint=$wbTint frames=${action.evs.size} meter=${meterNs}ns iso$meterIso " +
            "shutter=$minNs..$maxNs iso=$minIso..$maxIso evs=" + action.evs.joinToString(",") { "%.2f".format(java.util.Locale.ROOT, it) })
        // The set's photos are named "…_BKT<tag>_01" … so its HDR merge can find them (BracketHdr).
        val tag = java.text.SimpleDateFormat("HHmmss", java.util.Locale.US).format(java.util.Date())
        val startedWall = System.currentTimeMillis()
        bracketJob = scope.launch {
            var taken = 0
            drive.bracketStarted(action.evs.size)
            try {
                if (priorWb == WhiteBalanceMode.Auto) lockWhiteBalance(wbK, wbTint)
                coordinator.setExposureMode(ExposureMode.Manual.ordinal)
                for (ev in action.evs) {
                    if (!isActive || drive.run.value?.stopping == true) break
                    val want = meterNs * Math.pow(2.0, ev)
                    val ns = want.toLong().coerceIn(minNs, maxNs)
                    val iso = Math.round(meterIso * want / ns).toInt().coerceIn(minIso, maxIso)
                    coordinator.setManualExposureTimeNs(ns)
                    coordinator.setManualSensitivity(iso)
                    // Let the camera take the new exposure before the press (a frame at the old one is in flight).
                    delay(NIGHT_SETTLE_MS)
                    val before = state.value.pendingCaptures.map { it.id }.toSet()
                    val began = android.os.SystemClock.uptimeMillis()
                    com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("_BKT${tag}_%02d".format(taken + 1))
                    enqueueStillCapture(token)
                    // This photo appears among the captures, then all of them are saved: only then the next exposure.
                    val done = withTimeoutOrNull(ns / 1_000_000L + 20_000L) {
                        while (state.value.pendingCaptures.none { it.id !in before }) delay(15L)
                        while (state.value.pendingCaptures.any { !it.terminal }) delay(15L)
                        true
                    }
                    if (done != null) taken++
                    android.util.Log.i("RawrBracket", "BRACKET_FRAME n=$taken ev=${"%.2f".format(java.util.Locale.ROOT, ev)} " +
                        "shutter=${ns}ns iso$iso done=${done != null} ms=${android.os.SystemClock.uptimeMillis() - began}")
                    drive.bracketProgress(taken)
                    if (done == null) break
                }
            } finally {
                withContext(NonCancellable) {
                    coordinator.setExposureMode(priorMode.ordinal)
                    if (priorMode != ExposureMode.Auto) {
                        priorShutterNs?.let(coordinator::setManualExposureTimeNs)
                        priorIso?.let(coordinator::setManualSensitivity)
                    }
                    if (priorWb == WhiteBalanceMode.Auto) setWhiteBalanceMode(WhiteBalanceMode.Auto)
                    android.util.Log.i("RawrBracket", "BRACKET_DONE asked=${action.evs.size} taken=$taken")
                    com.rawr.camera.storage.CaptureFileNames.setNextStillSuffix("")
                    drive.bracketFinished(com.rawr.camera.i18n.tr("%d photos").format(taken))
                    // HDR merge on the phone (apos-fandango's exposure fusion), from the JPEGs, after the set.
                    // HDR (the BRACKET row's key) off: the photos only, for merging elsewhere (Oleg Seknin, Dec 13).
                    // HDR JPG: the JPEGs fused; DNG: the DNGs into one linear DNG (apos-fandango's RAW merge); BOTH.
                    val hdrMode = drive.bracketHdrMode.value
                    val wantJpeg = (hdrMode == 1 || hdrMode == 3) && current.jpegEnabled
                    val wantDng = (hdrMode == 2 || hdrMode == 3) && current.dngEnabled
                    if (taken >= 2 && (wantJpeg || wantDng)) {
                        drive.bracketHdr("MERGING")
                        val setEvs = action.evs.take(taken)
                        scope.launch(Dispatchers.IO) {
                            val result = runCatching { drive.hdrMerge(tag, taken, startedWall, setEvs, wantJpeg, wantDng) }
                                .getOrElse { "HDR failed: ${it.message}" }
                            android.util.Log.i("RawrBracket", "BRACKET_HDR_RESULT $result")
                            drive.bracketHdr(result)
                        }
                    }
                }
            }
        }
    }

    private fun enqueueStillCapture(token: Any, formatOverride: CaptureOutputFormat? = null) {
        val format = formatOverride ?: CaptureOutputFormat.from(state.value.dngEnabled, state.value.jpegEnabled,
                                              state.value.capabilities.dngOnly)
        // Hold starts at the press; the capture serial hands ownership to native when submission begins.
        if (state.value.hdrPlusBracketedActive || state.value.fullSizeCapture) update { it.copy(bracketHoldPresses = it.bracketHoldPresses + 1, fullSizePressSerial = it.fullSizeCaptureSerial) }
        capturePresentation.pressed()
        captureQueue.enqueue(format) { foregroundToken() === token }
    }

    private fun captureStill(format: CaptureOutputFormat) {
        val nativeRequestId = try {
            requestStillCapture(format)
        } catch (error: RuntimeException) {
            android.util.Log.e("RawrCamCapture", "Capture preparation failed", error)
            0L
        } finally {
            settleBracketHoldPress()
        }
        // Rawr 17U fork: the LOFIC lens's photo is taken by LoficSaver, not the app's still path.
        if (nativeRequestId == 0L && com.rawr.camera.lofic.LoficSaver.handles()) return
        if (nativeRequestId == 0L) {
            capturePresentation.rejected(format.jpeg)
            return
        }
        capturePresentation.accepted(nativeRequestId, format)
    }

    // Native has armed (or skipped) this press's bracket: hand the hold over to
    // its counters in the same update, so the notice never blinks off between.
    private fun settleBracketHoldPress() {
        val snapshot = runCatching { NativeCameraUiSnapshot.parse(coordinator.cameraControlSnapshot()) }.getOrNull()
        update { current ->
            if (current.bracketHoldPresses == 0) current
            else current.copy(
                bracketHoldPresses = current.bracketHoldPresses - 1,
                bracketHoldOpened = snapshot?.bracketHoldOpened ?: current.bracketHoldOpened,
                bracketHoldDone = snapshot?.bracketHoldDone ?: current.bracketHoldDone,
                fullSizeCapturePending = snapshot?.fullSizeCapturePending ?: current.fullSizeCapturePending
            )
        }
    }

    private fun applyNativeSnapshot(snapshot: NativeCameraUiSnapshot) {
        // Capture progress, independent of lens/mode reconciliation below. The
        // counters only grow; a snapshot read before settleBracketHoldPress must
        // not roll them back.
        update { current ->
            val opened = maxOf(current.bracketHoldOpened, snapshot.bracketHoldOpened)
            val done = maxOf(current.bracketHoldDone, snapshot.bracketHoldDone)
            current.copy(
                bracketHoldOpened = opened,
                bracketHoldDone = done,
                fullSizeCaptureSerial = snapshot.fullSizeCaptureSerial,
                fullSizeExposurePending = snapshot.fullSizeExposurePending,
                restoringPreview = snapshot.restoringPreview,
                fullSizeCapture = snapshot.fullSizeCapture,
                fullSizeCapturePending = snapshot.fullSizeCapturePending,
                fullSizeBinnedStills = maxOf(current.fullSizeBinnedStills, snapshot.fullSizeBinnedStills),
                fullSizeBurstsToSingle = maxOf(current.fullSizeBurstsToSingle, snapshot.fullSizeBurstsToSingle)
            )
        }
        val prepared = snapshotPresentation.prepare(state.value, snapshot) ?: return
        update { current ->
            prepared.project(current, focusRequestIds.get(), whiteBalanceRequestIds.get())
        }
        // Native owns the tap's lifetime: follow it, so a tap native dropped (camera reopen, teardown)
        // stops the framing watcher too. Snapshots predating the latest gesture are ignored.
        if (snapshot.focusRequestId >= focusRequestIds.get()) {
            if (snapshot.tapKept) onTapFocusKept()
            else if (!snapshot.tapAfActive) onTapFocusEnded()
        }
        selfTimer.reconcile()
    }

    private inline fun update(transform: (CaptureUiState) -> CaptureUiState) {
        while (true) {
            val current = mutableState.value
            val next = transform(current)
            if (next === current || mutableState.compareAndSet(current, next)) return
        }
    }

    override fun close() {
        selfTimer.close()
        capturePresentation.close()
        scope.cancel()
    }
}
