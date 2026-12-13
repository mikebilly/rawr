package com.rawr.camera.integration

import com.rawr.camera.model.effectiveVideoFps
import com.rawr.camera.architecture.CaptureScreenController
import com.rawr.camera.architecture.SetControlSurfaceStyle
import com.rawr.camera.architecture.SyncToneControls
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.settings.model.*
import com.rawr.camera.video.VideoEncoderSetup
import com.rawr.camera.video.VideoFrameSize
import com.rawr.camera.video.VideoResolutionMode
import com.rawr.camera.video.encoderSetup
import com.rawr.camera.video.toVideoImageSettings
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.take
import kotlinx.coroutines.launch

/** Projects settings onto native preview and reports initial submission to its start gate. */
internal class CaptureSettingsSync(
    private val scope: CoroutineScope,
    private val values: Flow<SettingsValues>,
    private val latestSettings: () -> SettingsValues,
    private val previewCoordinator: RawPreviewCoordinator,
    private val controller: CaptureScreenController,
    /** Mains flicker confirmed by the phone's flicker sensor; must emit at once (null = none). */
    private val sensedFlicker: Flow<FlickerFrequency?> = flowOf(null),
    /** Period of any flicker the sensor confirmed, mains or PWM, ns; must emit at once (0 = none). */
    private val sensedFlickerPeriodNs: Flow<Long> = flowOf(0L)
) {
    private val bindings = mutableListOf<suspend () -> Unit>()
    private var firstApplies = 0
    private var started = false
    private var encoderPrewarmRetry: Job? = null

    /** While true the preview shows the look at its defaults; saved settings are never touched. */
    @Volatile private var comparing = false

    /**
     * Hold-to-compare: shows the preview with this look's own defaults (neutral tone, the AgX preset's values, the
     * film preset's look) while held, then puts the edited values back. Only the live preview changes.
     */
    fun setLookCompare(active: Boolean) {
        if (comparing == active) return
        comparing = active
        val settings = latestSettings()
        runCatching {
            if (active) {
                LiveTonemapState.values.value?.let { live ->
                    val contract = com.rawr.camera.model.TonemapControlContract
                    previewCoordinator.setTonemapParameters(live.copy(
                        renderExposure = 0f, blacks = contract.TONE_UI_NEUTRAL, shadows = contract.TONE_UI_NEUTRAL,
                        contrast = contract.TONE_UI_NEUTRAL, midtones = contract.TONE_UI_NEUTRAL,
                        highlights = contract.TONE_UI_NEUTRAL, whites = contract.TONE_UI_NEUTRAL,
                        saturation = contract.SATURATION_NEUTRAL, vibrance = contract.VIBRANCE_NEUTRAL
                    ))
                }
                if (settings.isAgxActive()) previewCoordinator.setAgxParameters(settings.activeAgxDefaults())
                if (settings.filmSimEnabled && !settings.isVideo) {
                    val base = settings.selectedFilmPreset()?.look
                    if (base != null) previewCoordinator.setFilmSimLook(base.toFloatArray(), base.toIntArray())
                }
            } else {
                LiveTonemapState.values.value?.let { previewCoordinator.setTonemapParameters(it) }
                LiveTonemapState.agx.value?.let { previewCoordinator.setAgxParameters(it) }
                val shown = settings.filmSimLook.forVideo(settings.isVideo)
                previewCoordinator.setFilmSimLook(shown.toFloatArray(), shown.toIntArray())
            }
        }
    }

    fun start() {
        check(!started)
        started = true
        // Diagnostics always record (bounded in native), so a bundle exported
        // after a problem already holds the evidence: no switch to remember.
        previewCoordinator.setPersistentDiagnosticsEnabled(true)
        previewCoordinator.setInternalTraceCaptureEnabled(true)
        syncSetting({ it.controlSurfaceStyle }) { controller.dispatch(SetControlSurfaceStyle(it)) }
        syncSetting({ it.lensBarGrouping }) { controller.dispatch(com.rawr.camera.architecture.SetLensBarGrouping(it)) }
        syncSetting({ it.lensBarSize }) { controller.dispatch(com.rawr.camera.architecture.SetLensBarSize(it)) }
        // OIS follows its setting, except while the gyro-only stabilisation is applied to the recording
        // (video/NativeStabilizer.kt: StabilizerState.applied; Rawr 17U fork: it was off whenever Stabilisation was set).
        // Optical + image stabilisation keeps it on: the correction is measured on the picture OIS already steadied.
        syncStream(
            combine(
                values.map { it.oisEnabledPreference },
                com.rawr.camera.video.StabilizerState.applied,
                com.rawr.camera.video.StabilizerState.imageStab
            ) { ois, stab, image ->
                ois && (!stab || image)
            }.distinctUntilChanged()
        ) {
            com.rawr.camera.video.StabilizerState.setOis(it)
            previewCoordinator.setOisEnabled(it)
        }
        syncSetting({ it.lensProfiles }) { previewCoordinator.setLensProfiles(it) }
        // Start on the last used lens. Startup only: later values come from
        // the user's own switches, and replaying one could undo a newer switch.
        // Native falls back to the first lens if this one left the profile.
        // Rawr 17U fork: with no lens used yet, the main camera (1x / 23mm), not the profile's first lens.
        syncStream(values.map { it.lastLensId to it.lensProfiles }.take(1)) { (id, profiles) ->
            (id ?: previewCoordinator.mainLensId(profiles))?.let(previewCoordinator::selectLens)
        }
        // Auto follows the flicker sensor when the phone has one (see antibandingModeFor).
        syncStream(
            combine(values.map { it.antiFlicker }.distinctUntilChanged(), sensedFlicker) { setting, flicker ->
                com.rawr.camera.settings.model.antibandingModeFor(setting, flicker?.hz)
            }.distinctUntilChanged()
        ) { previewCoordinator.setAntibandingMode(it) }
        // rawr AE keeps its shutter in step with it under Auto, PWM LEDs included (native FlickerPeriod.h).
        syncStream(sensedFlickerPeriodNs) { previewCoordinator.setSensedFlickerPeriodNs(it) }
        // Rawr 17U fork: Open Gate's stabilisation crop (video/VideoStabCrop): the viewfinder frames it at once, and
        // the next take's pipeline and encoder are prepared at the cropped size.
        var stabCropFirst = true
        syncStream(com.rawr.camera.video.VideoStabCrop.sixtyFourths) { _ ->
            val state = controller.state.value
            applyStabCrop(state.captureMode, state.videoResolution)
            if (stabCropFirst) stabCropFirst = false
            else if (state.videoResolution == VideoResolutionMode.OPEN_GATE) prewarmVideo()
        }
        syncSetting({ it.highlightProtection }) {
            previewCoordinator.setPostGainKneeWidthEv(com.rawr.camera.settings.model.postGainKneeWidthEvFor(it))
        }
        syncSetting({ if (it.isVideo) it.videoAutoKeyExposure else it.autoKeyExposure }) {
            previewCoordinator.setAutoKeyMode(it.nativeId)
        }
        // Photo local tone mapping; video always takes the adaptive curve.
        syncSetting({
            (if (!it.isVideo && it.photoToneMapping == PhotoToneMapping.Local) it.localToneShadowsEv else 0f) to it.localToneTuning
        }) { (shadows, tuning) -> previewCoordinator.setLocalTone(shadows, tuning) }
        // The next photo's merged frame count: the viewfinder's noise limit
        // on the local tone lift matches the still's.
        syncSetting({
            if (!it.isVideo && it.experimentalMultiframeEnabled)
                (it.activeMultiframeTuning.zslFrames() + it.activeMultiframeTuning.allPostShutterFrames()).coerceIn(1, 30)
            else 1
        }) { previewCoordinator.setExpectedMergeFrames(it) }
        syncSetting({ it.maxPostGainId }) {
            previewCoordinator.setMaxAePostGain(com.rawr.camera.settings.model.maxPostGainForId(it))
        }
        syncSetting({ it.aePriorityDisabled }) { previewCoordinator.setAePriorityDisabled(it) }
        syncSetting({ it.rawrAe }) { previewCoordinator.setRawrAutoExposure(it) }
        syncSetting({ it.autoMinFpsId }) {
            previewCoordinator.setAutoMinFps(com.rawr.camera.settings.model.autoMinFpsForId(it))
        }
        syncSetting({ it.persistZslRingEnabled }) { previewCoordinator.setPersistZslRingEnabled(it) }
        syncSetting({ it.photoLensShadingEnabled }) { previewCoordinator.setLensShadingCorrectionEnabled(it) }
        // The viewfinder frames what the current mode saves.
        syncSetting({ if (it.isVideo) it.videoDistortionCorrectionEnabled else it.distortionCorrectionEnabled }) {
            previewCoordinator.setDistortionCorrectionEnabled(it)
        }
        // Idle video uses RawPreview until recording supplies the monitor
        // image. Match its recovery switch to the recorder, including when
        // entering/leaving Video; photo recovery can alter LOG highlights.
        syncSetting({ if (it.isVideo) it.videoHighlightEnabled else it.photoHighlightEnabled }) {
            previewCoordinator.setHighlightReconstructionEnabled(it)
        }
        syncSetting({ it.toVideoImageSettings() }) {
            previewCoordinator.setVideoImageSettings(it)
            // FCC and defringe are part of the prewarmed pipeline.
            prewarmVideo()
        }
        syncSetting({ it.effectiveVideoBitDepth() }) { prewarmVideo() }
        syncSetting({ it.experimentalZeroCopyEnabled }) { previewCoordinator.setExperimentalZeroCopy(it) }
        syncSetting({ it.experimentalMultiframeEnabled }) { previewCoordinator.setExperimentalMultiframeEnabled(it) }
        syncSetting({
            if (!it.isVideo && it.experimentalMultiframeEnabled &&
                it.activeMultiframeTuning.mergeAlgorithm == MultiframeMergeAlgorithm.HdrPlusBracketed
            ) it.activeMultiframeTuning.bracketEv else 0f
        }) { previewCoordinator.setHdrPlusHeadroomMaxEv(it) }
        syncSetting({ it.persistentEngineEnabled }) { previewCoordinator.setPersistentEngineEnabled(it) }
        // Keyed on profile identity + LUT structure (tone normalized out):
        // native profile switches rebuild the tonemap engine, so tone-only
        // edits must not retrigger them (tone flows via setTonemapParameters).
        syncSetting({ it.renderProfileSyncKey() }) { (profile, id, _) ->
            previewCoordinator.setColorRenderProfile(profile, id)
        }
        // Rawr 17U fork: in Video the viewfinder shows the film only where a recording runs it - not with LOG / HDR
        // on and not above 30 fps (VideoRecorder's filmWanted, videoFilmAllowed): it kept showing the film with LOG
        // on while the recording had the LOG picture (Paulo, Dec 13).
        syncSetting({ it.filmSimEnabled && !(it.isVideo && (it.videoLogEnabled || it.videoFps > 30)) }) {
            previewCoordinator.setFilmSim(it)
        }
        // Rawr 17U fork: Photo and Video each keep their own viewfinder resolution.
        syncSetting({ if (it.isVideo) it.videoViewfinderDivisor else it.viewfinderDivisor }) {
            previewCoordinator.setViewfinderDivisor(it)
        }
        // Rawr 17U fork: in Video the viewfinder shows the film as a recording runs it (FilmSimLook.forVideo).
        syncSetting({ it.isVideo }) { com.rawr.camera.ui.FilmVideoLimits.video = it }
        syncSetting({ it.filmSimLook.forVideo(it.isVideo) }) { look ->
            if (!comparing) previewCoordinator.setFilmSimLook(look.toFloatArray(), look.toIntArray())
        }
        syncSetting({ it.peakingSensitivityId }) { id ->
            com.rawr.camera.ui.PeakingLevelState.id = id
            val sensitivity =
                when (id) {
                    "peaking.low" -> 0.25f
                    "peaking.high" -> 0.75f
                    else -> 0.50f
                }
            previewCoordinator.setFocusPeakingSensitivity(sensitivity)
        }
        syncStream(LiveTonemapState.values.filterNotNull()) { applyTonemapState(it) }
        syncStream(LiveTonemapState.agx.filterNotNull()) { if (!comparing) previewCoordinator.setAgxParameters(it) }
        firstApplies = bindings.size
        bindings.forEach { collect -> scope.launch { collect() } }
    }

    private fun <T> syncSetting(select: (SettingsValues) -> T, apply: suspend (T) -> Unit) {
        syncStream(values.map(select).distinctUntilChanged(), apply)
    }

    private fun <T> syncStream(source: Flow<T>, apply: suspend (T) -> Unit) {
        bindings += {
            var first = true
            source.collect { value ->
                apply(value)
                if (first) {
                    first = false
                    firstApplies--
                    if (firstApplies == 0) previewCoordinator.setInitialConfigReady()
                }
            }
        }
    }

    /**
     * Arms/clears the native idle-preview crop to the exact record window.
     * 16:9 outputs crop the open-gate preview to the centered record rect;
     * Open Gate and Photo show the full frame (clear). Output sizes are
     * sensor-landscape, matching the recorder's frame sizes.
     */
    /**
     * Rawr 17U fork: Open Gate's stabilisation crop goes native only in Video at Open Gate. Native frames the idle
     * viewfinder's "no crop" case (Photo, and Open Gate) the same way, so a crop left set showed in Photo too
     * (itzdfplayer, Dec 14: the 23mm's Strong crop on the 59mm's viewfinder, presentation crop 1664x1248 of 2048x1536).
     */
    private fun applyStabCrop(mode: CaptureMode, resolution: VideoResolutionMode) {
        val n = if (mode == CaptureMode.Video && resolution == VideoResolutionMode.OPEN_GATE)
            com.rawr.camera.video.VideoStabCrop.sixtyFourths.value else 0
        previewCoordinator.setVideoStabCrop(n)
    }

    fun updatePreviewCrop(mode: CaptureMode, resolution: VideoResolutionMode) {
        applyStabCrop(mode, resolution)
        // The recorder's frame (VideoCropRequest); native resolves Open Gate and applies the
        // aspect and halving with the same rule, for the viewfinder and the prewarm.
        val state = controller.state.value
        val photo = state.photoAspect
        val photoCrop = mode == CaptureMode.Photo && photo != com.rawr.camera.model.PhotoAspect.Native
        // Photo: the JPEG crop goes native at once; the viewfinder shows the same frame
        // (the image area at that aspect, as the video Open Gate crop does).
        previewCoordinator.setPhotoAspect(if (photoCrop) photo.num else 0, if (photoCrop) photo.den else 0)
        val request = when {
            photoCrop -> com.rawr.camera.video.VideoCropRequest(0, 0, photo.num, photo.den, false)
            mode != CaptureMode.Video -> null
            else -> com.rawr.camera.video.videoCropRequest(resolution, state.videoAspect)
        }
        if (request == null) previewCoordinator.clearVideoPreviewCrop()
        else previewCoordinator.setVideoPreviewCropOut(request.width, request.height, request.num, request.den,
            request.halve)
        prewarmVideo(mode, resolution)
    }

    /** Builds (Video) or frees (Photo) the recording pipeline so recording starts at once. */
    fun prewarmVideo(
        mode: CaptureMode = controller.state.value.captureMode,
        resolution: VideoResolutionMode = controller.state.value.videoResolution
    ) {
        if (mode != CaptureMode.Video) {
            // Leaving Video releases the pool: a pending wait for the snapshot must not refill it afterwards.
            encoderPrewarmRetry?.cancel()
            encoderPrewarmRetry = null
            previewCoordinator.releaseVideoProcessing()
            return
        }
        val (width, height) = when (resolution) {
            VideoResolutionMode.HD1080 -> 1920 to 1080
            VideoResolutionMode.UHD4K -> 3840 to 2160
            VideoResolutionMode.OPEN_GATE -> 0 to 0
        }
        previewCoordinator.prewarmVideo(width, height, latestSettings().effectiveVideoBitDepth())
        prewarmVideoEncoder(resolution)
    }

    /**
     * Prepares the next recording's HEVC encoder with the same spec the recording will
     * build. The record window comes from the camera geometry and changes with lens and
     * aspect, so it is resolved exactly as the recording does; when the snapshot is not
     * available yet the prewarm falls back to the nominal size and lets the recorder
     * report the real error.
     *
     * Open Gate records the image area, so without the RAW geometry there is nothing exact
     * to prepare. A session that boots straight into Video has not published it yet, and
     * the first take would pay the full setup: the prewarm waits for the snapshot instead,
     * polling it for a few seconds, and gives up once Video is left.
     */
    private fun prewarmVideoEncoder(resolution: VideoResolutionMode) {
        // Rawr 17U fork: RAW video uses no encoder (Settings > Video > Codec: RAW).
        if (com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw) return
        // Rawr 17U fork: the native side prepares an APV encoder instead when APV is chosen (Settings > Video > Codec).
        com.rawr.camera.video.NativeAvEngine().nativeSetCodec(
            com.rawr.camera.video.VideoCodecSettings.apv(), com.rawr.camera.video.VideoCodecSettings.apvBppHundredths()
        )
        com.rawr.camera.video.NativeAvEngine().nativeSetDolbyVision(com.rawr.camera.video.VideoCodecSettings.dolbyVision())
        encoderPrewarmRetry?.cancel()
        encoderPrewarmRetry = null
        val setup = encoderSetup(resolution)
        if (setup != null) {
            previewCoordinator.prewarmVideoEncoder(setup)
            // Rawr 17U fork: asked again once the camera has settled on the new size (Dec 15: after 1080p -> 4K the
            // first take found no encoder prepared). Native builds nothing when the same one is already held.
            encoderPrewarmRetry = scope.launch {
                for (wait in ENCODER_PREWARM_SETTLE_MS) {
                    delay(wait)
                    val state = controller.state.value
                    if (state.captureMode != CaptureMode.Video) return@launch
                    encoderSetup(state.videoResolution)?.let(previewCoordinator::prewarmVideoEncoder)
                }
            }
            return
        }
        encoderPrewarmRetry = scope.launch {
            repeat(ENCODER_PREWARM_RETRY_ATTEMPTS) {
                delay(ENCODER_PREWARM_RETRY_DELAY_MS)
                val state = controller.state.value
                if (state.captureMode != CaptureMode.Video) return@launch
                val setup = encoderSetup(state.videoResolution) ?: return@repeat
                previewCoordinator.prewarmVideoEncoder(setup)
                return@launch
            }
        }
    }

    /** The encoder spec the next take will build, or null when the snapshot lacks the window. */
    private fun encoderSetup(resolution: VideoResolutionMode): VideoEncoderSetup? {
        val state = controller.state.value
        val settings = latestSettings()
        val frameSize = runCatching {
            // Same size as the recording (CaptureRecordingBackend): above 30 fps Open Gate keeps the 30 fps aspect.
            resolution.resolve(org.json.JSONObject(previewCoordinator.cameraControlSnapshot()), state.videoAspect,
                highFps = state.effectiveVideoFps() > 30,
                stabCrop = com.rawr.camera.video.VideoStabCrop.sixtyFourths.value)
        }.getOrNull() ?: when (resolution) {
            VideoResolutionMode.HD1080 -> VideoFrameSize(1920, 1080)
            VideoResolutionMode.UHD4K -> VideoFrameSize(3840, 2160)
            // Open Gate records the image area: without the RAW geometry there is nothing to prepare.
            VideoResolutionMode.OPEN_GATE -> return null
        }
        return settings.videoEncoder.sanitized().encoderSetup(
            resolution, frameSize, state.effectiveVideoFps(), settings.effectiveVideoBitDepth())
    }

    private fun applyTonemapState(tone: com.rawr.camera.model.ImageToneState) {
        runCatching {
            if (!comparing) previewCoordinator.setTonemapParameters(tone)
        }.onFailure {
            // A native hiccup must never cancel the LiveTonemapState collector,
            // or settings -> capture tone sync would die for the rest of the session.
        }
        controller.dispatch(SyncToneControls.fromImageTone(tone))
    }

    private companion object {
        /** Poll cadence while the RAW geometry is still missing from the snapshot. */
        const val ENCODER_PREWARM_RETRY_DELAY_MS = 250L
        /** About 6 s: a cold session publishes the snapshot well within it. */
        const val ENCODER_PREWARM_RETRY_ATTEMPTS = 24
        /** Rawr 17U fork: the asks after a prepared one, as the camera settles (ms between them). */
        val ENCODER_PREWARM_SETTLE_MS = longArrayOf(1_000L, 2_000L)
    }
}
