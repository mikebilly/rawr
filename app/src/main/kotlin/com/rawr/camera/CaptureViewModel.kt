package com.rawr.camera

import com.rawr.camera.ui.isFrontLens
import com.rawr.camera.video.VideoCodecSettings.Format as VideoFormat
import kotlinx.coroutines.flow.drop
import com.rawr.camera.settings.model.forVideo
import com.rawr.camera.settings.model.withLensSelected
import com.rawr.camera.settings.model.MultiframeNumericParameter
import com.rawr.camera.settings.model.activeLensHasOwnLook
import com.rawr.camera.settings.model.editActiveMultiframeTuning
import com.rawr.camera.settings.model.multiframeTuningFor
import com.rawr.camera.settings.model.withOwnLookForActiveLens
import com.rawr.camera.settings.model.withMaster
import com.rawr.camera.settings.model.withVfControl
import android.app.Application
import android.net.Uri
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.rawr.camera.architecture.VIDEO_FPS_CHOICES
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.architecture.CaptureScreenController
import com.rawr.camera.architecture.SyncToneControls
import com.rawr.camera.integration.DeviceLensDefaults
import com.rawr.camera.settings.model.effectiveLensProfiles
import com.rawr.camera.settings.model.filmNumericBase
import com.rawr.camera.integration.NativeCaptureScreenController
import com.rawr.camera.integration.RawPreviewCoordinator
import com.rawr.camera.integration.StillCaptureCoordinator
import com.rawr.camera.model.FilmSimQuickState
import com.rawr.camera.model.HighlightQuickMode
import com.rawr.camera.model.RenderProfileQuickState
import com.rawr.camera.model.ToneParameter
import com.rawr.camera.model.ViewfinderQuickState
import com.rawr.camera.model.hdrProfileSelectable
import com.rawr.camera.model.toFilmSimQuickState
import com.rawr.camera.model.toRenderProfileQuickState
import com.rawr.camera.model.toViewfinderQuickState
import com.rawr.camera.model.withToneParameter
import com.rawr.camera.settings.architecture.SetFilmSimDiscreteValue
import com.rawr.camera.settings.architecture.SetFilmSimFlag
import com.rawr.camera.settings.architecture.SetFilmSimNumericValue
import com.rawr.camera.settings.architecture.withFilmLook
import com.rawr.camera.settings.architecture.capturePreferences
import com.rawr.camera.settings.architecture.editActiveProfileTone
import com.rawr.camera.settings.architecture.withAgxDefault
import com.rawr.camera.settings.architecture.withAgxValue
import com.rawr.camera.settings.architecture.withCapturePreferenceChanges
import com.rawr.camera.settings.architecture.withFilmDiscrete
import com.rawr.camera.settings.architecture.withFilmFlag
import com.rawr.camera.settings.architecture.withFilmNumeric
import com.rawr.camera.settings.architecture.withFilmPreset
import com.rawr.camera.settings.model.FilmSimSpecs
import com.rawr.camera.settings.model.SettingsCatalog
import com.rawr.camera.settings.model.withRenderProfile
import com.rawr.camera.settings.model.SettingsValues
import com.rawr.camera.settings.model.withMaster
import com.rawr.camera.settings.model.options
import com.rawr.camera.settings.model.persistedId
import com.rawr.camera.settings.model.storedValue
import com.rawr.camera.settings.preferences.SettingsPreferencesStore
import com.rawr.camera.storage.GalleryMediaStore
import com.rawr.camera.video.VideoResolutionMode
import com.rawr.camera.video.toVideoImageSettings
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.combine
import com.rawr.camera.settings.model.isLookModified
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * Application lifetime owner.
 *
 * Compose state is production-backed for camera/lens/exposure/focus controls.
 * Processing controls not yet integrated remain application/UI concerns.
 */
class CaptureViewModel(application: Application) : AndroidViewModel(application) {
    val previewCoordinator = RawPreviewCoordinator(application)
        .also { com.rawr.camera.burst.BurstDrive.attach(application, it) }  // Rawr 17U fork: Photo's BURST drive
        .also { com.rawr.camera.pano.PanoMode.attach(application) }  // Rawr 17U fork: PANO's merge
    private val settingsDefaults = SettingsCatalog.initialState().values
    private val settingsEditor = SettingsPreferencesStore.editor(application, settingsDefaults)

    private val latestSettings: SettingsValues get() = settingsEditor.state.value
    val cameraLocation = com.rawr.camera.location.CameraLocation.get(application)
    private val levelSensor = com.rawr.camera.integration.CaptureLevelSensor(application)
    /** Rear light, colour temperature and flicker sensors, on phones that have them. */
    val auxSensors = com.rawr.camera.integration.AuxSensors(application)
    /** Releases a continuous-AF tap once the phone turns to a new framing (stock-camera behaviour). */
    private val framingWatcher = com.rawr.camera.integration.FramingChangeWatcher(application) {
        controller.dispatch(com.rawr.camera.architecture.ClearAutofocus)
    }
    val foreground = com.rawr.camera.integration.CaptureForeground { active ->
        cameraLocation.setForeground(active)
        levelSensor.setActive(active)
        auxSensors.setActive(active)
        framingWatcher.setActive(active)
    }
    fun videoImageSettings(): com.rawr.camera.video.VideoImageSettings = latestSettings.toVideoImageSettings()
    fun videoEncoderConfig(): com.rawr.camera.settings.model.VideoEncoderConfig = latestSettings.videoEncoder.sanitized()
    /** Microphone setup for the video-mode meter; follows Settings edits. */
    val videoAudioInput: StateFlow<com.rawr.camera.video.VideoAudioInput> = settingsEditor.state
        .map { com.rawr.camera.video.VideoAudioInput.of(it.videoEncoder.sanitized()) }
        .distinctUntilChanged()
        .stateIn(viewModelScope, kotlinx.coroutines.flow.SharingStarted.Eagerly,
            com.rawr.camera.video.VideoAudioInput.of(latestSettings.videoEncoder.sanitized()))
    /** Settings > Photo > Capture > Voice Shutter: MainActivity starts and stops its listener from this. */
    val voiceShutterEnabled: kotlinx.coroutines.flow.Flow<Boolean> =
        settingsEditor.values.map { it.voiceShutter }.distinctUntilChanged()
    /** Rawr 17U fork: AUTO TRIGGER's setting id (model/AutoTriggerSetting.kt). */
    val autoTriggerSetting: kotlinx.coroutines.flow.Flow<Int> =
        settingsEditor.values.map { it.autoTrigger }.distinctUntilChanged()

    /** Rawr 17U fork: AUTO TRIGGER picked from the TIMER button's menu (ShutterTimerMenu.kt). */
    fun setAutoTrigger(id: Int) {
        settingsEditor.update { it.copy(autoTrigger = id.coerceIn(0, 6)) }
    }

    /** Settings > Photo > Capture > Watch Remote: MainActivity starts and stops the watch remote from this. */
    val watchRemoteEnabled: kotlinx.coroutines.flow.Flow<Boolean> =
        settingsEditor.values.map { it.watchRemote }.distinctUntilChanged()

    /** The microphone permission was refused: the switch goes back off. */
    fun turnVoiceShutterOff() {
        settingsEditor.update { it.copy(voiceShutter = false) }
    }

    /** Startup diagnostics use the same optimistic owner, including when preferences are still loading. */
    fun applyStartupVideoOverrides(resolution: VideoResolutionMode?, fps: Int?) {
        if (resolution == null && fps == null) return
        val next = settingsEditor.update { current -> current.copy(
            videoResolutionId = resolution?.persistedId() ?: current.videoResolutionId,
            videoFps = fps?.takeIf { it in VIDEO_FPS_CHOICES } ?: current.videoFps
        ) }
        controller.dispatch(next.capturePreferences(DeviceLensDefaults.lenses))
        settingsSync.updatePreviewCrop(controller.state.value.captureMode, controller.state.value.videoResolution)
    }

    /** The tweak a look switch or Revert just dropped, kept briefly so it can be brought back. */
    private val discardedLookTweak = MutableStateFlow<Pair<com.rawr.camera.settings.model.LookSettings, String?>?>(null)
    private var discardTimer: kotlinx.coroutines.Job? = null
    private val mutableRenderProfiles = MutableStateFlow(settingsDefaults.toRenderProfileQuickState())
    val renderProfiles: StateFlow<RenderProfileQuickState> = mutableRenderProfiles.asStateFlow()
    private val mutableFilmSimQuick = MutableStateFlow(settingsDefaults.toFilmSimQuickState())
    val filmSimQuick: StateFlow<FilmSimQuickState> = mutableFilmSimQuick.asStateFlow()
    val viewfinderQuick: StateFlow<ViewfinderQuickState> = settingsEditor.state
        .map { it.toViewfinderQuickState(DeviceLensDefaults.lenses) }
        .distinctUntilChanged()
        .stateIn(viewModelScope, kotlinx.coroutines.flow.SharingStarted.Eagerly,
            latestSettings.toViewfinderQuickState(DeviceLensDefaults.lenses))
    private val galleryMediaStore = GalleryMediaStore(application)
    private val mutableLatestGalleryImage = MutableStateFlow<Uri?>(null)
    val latestGalleryImage: StateFlow<Uri?> = mutableLatestGalleryImage.asStateFlow()
    private val galleryRefreshGeneration = AtomicLong(0L)
    private val stillCaptureCoordinator =
        StillCaptureCoordinator(
            application = application,
            preview = previewCoordinator,
            settings = { latestSettings },
            onJpegPublished = ::onJpegPublished,
            onDngPublished = ::refreshLatestGalleryImage,
            gpsSnapshot = cameraLocation::snapshot,
            levelSnapshot = levelSensor::snapshot,
            ambientSnapshot = auxSensors::snapshot,
            autoExposure = { controller.state.value.exposureControl.mode == com.rawr.camera.model.ExposureMode.Auto }
        )
    // Rawr 17U fork: the last lens of Photo and of Video (NativeCaptureScreenController).
    private val modeLensPrefs = application.getSharedPreferences("rawr_mode_lens", android.content.Context.MODE_PRIVATE)
    val controller: CaptureScreenController =
        NativeCaptureScreenController(
            previewCoordinator,
            onCaptureQueued = stillCaptureCoordinator::enqueueCapture,
            requestStillCapture = stillCaptureCoordinator::capture,
            foregroundToken = foreground::token,
            pollStillCompletion = stillCaptureCoordinator::pollCompletion,
            onToneScrubbed = { parameter, value -> persistQuickTone(parameter, value) },
            onRenderExposureScrubbed = ::persistRenderExposure,
            onAgxControl = ::persistAgxControl,
            videoLocked = { videoSelectionLocked() },
            onRawCpuIngress = {
                android.os.Handler(android.os.Looper.getMainLooper()).post {
                    // Rawr 17U fork: the "1x LOFIC" lens always reads its packed RAW14 Long on the CPU (by design).
                    if (com.rawr.camera.lofic.LoficNative.active()) return@post
                    // Rawr 17U fork: once per install, not at every start (Paulo: annoying on the 15U, where every
                    // RAW10 lens takes this path).
                    val prefs = application.getSharedPreferences("rawr_notices", android.content.Context.MODE_PRIVATE)
                    if (prefs.getBoolean("cpu_copy_path_shown", false)) return@post
                    prefs.edit().putBoolean("cpu_copy_path_shown", true).apply()
                    android.widget.Toast.makeText(
                        application,
                        "Camera frames use the CPU copy path on this device (slower, more battery)",
                        android.widget.Toast.LENGTH_LONG
                    ).show()
                }
            },
            onLensSelected = { lensId -> settingsEditor.update { it.withLensSelected(lensId) } },
            onTapFocusStarted = { framingWatcher.arm() },
            onTapFocusEnded = { framingWatcher.disarm() },
            onTapFocusKept = { framingWatcher.kept() },
            modeLens = { mode -> modeLensPrefs.getString(mode.name, null) },
            rememberModeLens = { mode, lensId -> modeLensPrefs.edit().putString(mode.name, lensId).apply() },
            onCapturePreferencesChanged = { before, after ->
                settingsEditor.update { it.withCapturePreferenceChanges(before, after) }
                settingsSync.updatePreviewCrop(after.captureMode, after.videoResolution)
            }
        )

    private val settingsSync by lazy {
        com.rawr.camera.integration.CaptureSettingsSync(
            viewModelScope,
            // Rawr 17U fork, NIGHT (from apos-fandango's rawr-xiaomi14u): Night always merges, so its frame ring runs
            // whatever the merge setting; and every lens takes shutters up to 30 s there (Paulo: without touching the
            // lens profiles; the 17U's 1x advertises 1 s), so Low light's 8 s and Astro's 15 s frames are honoured.
            kotlinx.coroutines.flow.combine(settingsEditor.values, com.rawr.camera.night.NightSettings.modeOn) { values, night ->
                if (night && !values.isVideo) values.copy(
                    experimentalMultiframeEnabled = true,
                    lensProfiles = values.effectiveLensProfiles(com.rawr.camera.integration.DeviceLensDefaults.lenses).map { lens ->
                        lens.image {
                            copy(exposure = exposure.copy(extended = true,
                                shutterMaxNs = maxOf(exposure.shutterMaxNs, NIGHT_SHUTTER_MAX_NS)))
                        }
                    }
                ) else values
            },
            { latestSettings }, previewCoordinator, controller,
            sensedFlicker = auxSensors.flickerFrequency,
            sensedFlickerPeriodNs = auxSensors.flickerPeriodNs,
            // From Ed's #237: with rawr AE, Auto falls back to the mains frequency of where the phone is.
            mainsRegion = { com.rawr.camera.integration.MainsRegion.current(application) }
        )
    }

    var recordingOptions = com.rawr.camera.video.RecordingOptions()
    private val recordingBackend = com.rawr.camera.video.CaptureRecordingBackend(
        application, controller, previewCoordinator, { latestSettings }
    )
    val recording = com.rawr.camera.video.RecordingCoordinator(
        controller = controller,
        startRecorder = { gps -> recordingBackend.start(recordingOptions, gps) },
        clockNs = android.os.SystemClock::elapsedRealtimeNanos,
        foregroundToken = foreground::token,
        validateAccess = cameraLocation::validateAccess,
        admitGps = { if (latestSettings.locationTagging) cameraLocation.snapshot() else null },
        onSaved = { recorder ->
            if (recordingOptions.inspectOutput) {
                recordingOptions = recordingOptions.copy(inspectOutput = false)
                recordingBackend.inspectSaved(recorder)
            }
        }
    )
    private var captureVisible = false
    private var previewStopJob: kotlinx.coroutines.Job? = null

    fun startPreview() {
        captureVisible = true
        viewModelScope.launch {
            previewStopJob?.join()
            if (captureVisible) previewCoordinator.start()
        }
    }

    fun setUiPresentationActive(active: Boolean) = previewCoordinator.setUiPresentationActive(active)

    fun stopPreviewAfterRecording() {
        captureVisible = false
        val stopping = recording.stop()
        previewStopJob = viewModelScope.launch {
            stopping.join()
            if (!captureVisible) previewCoordinator.stop()
        }
    }

    // Rawr 17U fork: the gallery button follows every new picture or video in the media store - the LOFIC lens, the
    // multi-lens camera and the Renderer's JPEGs save outside the capture path and never showed there (Paulo, Dec 6).
    private var galleryRefreshJob: kotlinx.coroutines.Job? = null
    private val galleryObserver = object : android.database.ContentObserver(android.os.Handler(android.os.Looper.getMainLooper())) {
        override fun onChange(selfChange: Boolean) {
            galleryRefreshJob?.cancel()
            galleryRefreshJob = viewModelScope.launch {
                kotlinx.coroutines.delay(400)
                refreshLatestGalleryImage()
            }
        }
    }

    init {
        refreshLatestGalleryImage()
        runCatching {
            val resolver = getApplication<Application>().contentResolver
            resolver.registerContentObserver(android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI, true, galleryObserver)
            resolver.registerContentObserver(android.provider.MediaStore.Video.Media.EXTERNAL_CONTENT_URI, true, galleryObserver)
        }
        // Rawr 17U fork: the camera sounds (CameraSounds.kt): loaded once the setting is on, and the stop tone when a
        // recording ends. The start tone plays in NativeVideoRecorder.start, before the microphone opens.
        viewModelScope.launch {
            // Rawr 17U fork: the TELE control's look, for the capture UI.
            launch {
                settingsEditor.values.map { it.teleZoomStyle }.distinctUntilChanged().collect {
                    com.rawr.camera.ui.TeleZoomSheetState.style = com.rawr.camera.model.TeleZoomStyle.fromId(it)
                }
            }
            // Rawr 17U fork: the S/I priority switch's settings, for the capture UI and the controller.
            launch {
                settingsEditor.values.map { Triple(it.priorityToggleStyle, it.priorityToggleIso, it.priorityToggleShutterNs) }
                    .distinctUntilChanged().collect { (style, iso, ns) ->
                        com.rawr.camera.ui.PriorityToggleState.style = com.rawr.camera.model.PriorityToggleStyle.fromId(style)
                        com.rawr.camera.ui.PriorityToggleState.isoValue = iso
                        com.rawr.camera.ui.PriorityToggleState.shutterNs = ns
                    }
            }
            launch {
                settingsEditor.values.map { it.teleZoomAlwaysOn }.distinctUntilChanged().collect {
                    com.rawr.camera.ui.TeleZoomSheetState.alwaysOn = it
                }
            }
            launch {
                settingsEditor.values.map { it.shutterSoundFollowSystem }.distinctUntilChanged().collect {
                    com.rawr.camera.integration.CameraSounds.followSystem = it
                }
            }
            settingsEditor.values.map { it.shutterSound }.distinctUntilChanged().collect {
                com.rawr.camera.integration.CameraSounds.prepare(it)
            }
        }
        viewModelScope.launch {
            var last = recording.state.value.phase
            recording.state.map { it.phase }.distinctUntilChanged().collect { phase ->
                val on = latestSettings.shutterSound
                if (last == com.rawr.camera.video.RecordingPhase.Recording && phase != com.rawr.camera.video.RecordingPhase.Recording)
                    com.rawr.camera.integration.CameraSounds.videoStop(on)
                // Rawr 17U fork: the gallery button shows the recording once it is saved.
                if (phase == com.rawr.camera.video.RecordingPhase.Idle && last != com.rawr.camera.video.RecordingPhase.Idle)
                    refreshLatestGalleryImage()
                last = phase
            }
        }
        viewModelScope.launch { recordingBackend.recoverInterrupted() }
        // The light meter and capture metadata read the front light sensor while a front camera is in use.
        viewModelScope.launch {
            kotlinx.coroutines.flow.combine(
                controller.state.map { it.selectedLensId }.distinctUntilChanged(),
                settingsEditor.state.map { it.effectiveLensProfiles(DeviceLensDefaults.lenses) }.distinctUntilChanged()
            ) { lensId, profiles -> profiles.firstOrNull { it.name == lensId }?.camera?.id }
                .distinctUntilChanged()
                .collect { cameraId ->
                    val front = withContext(kotlinx.coroutines.Dispatchers.IO) {
                        cameraId != null && com.rawr.camera.integration.isFrontCamera(getApplication(), cameraId)
                    }
                    auxSensors.setFrontCamera(front)
                }
        }
        viewModelScope.launch {
            // Rawr 17U fork: the DV codec means Dolby Vision, which the encoder makes only on an HLG picture. Picking
            // DV (codec button or Settings) turns LOG on with an HLG profile (the HLG one in use, else HLG ODRT);
            // turning LOG off or picking a non-HLG profile while on DV goes back to HEVC, so the codec shown is
            // always what is recorded.
            var lastCodec: com.rawr.camera.video.VideoCodecSettings.Codec? = null
            kotlinx.coroutines.flow.combine(settingsEditor.values,
                androidx.compose.runtime.snapshotFlow { com.rawr.camera.video.VideoCodecSettings.codec }) { s, c -> s to c }
                .collect { (settings, codec) ->
                    com.rawr.camera.video.VideoCodecSettings.hdr10Active =
                        codec == com.rawr.camera.video.VideoCodecSettings.Codec.Hevc && settings.hdr10Ready()
                    val dv = com.rawr.camera.video.VideoCodecSettings.Codec.DolbyVision
                    if (codec == dv && !settings.dolbyVisionReady() && !videoSelectionLocked()) {
                        if (lastCodec != dv) useDolbyVisionProfile()
                        else {
                            com.rawr.camera.video.VideoCodecSettings.setCodec(getApplication(),
                                com.rawr.camera.video.VideoCodecSettings.Codec.Hevc)
                            // Rawr 17U fork: LOG turned off on DV keeps no HLG profile behind (LOG back on would be
                            // HLG on HEVC); a log profile picked on DV stays as picked.
                            if (settings.videoLogProfile.isHdr) {
                                val next = settingsEditor.update { it.logAsBeforeHdr().copy(videoLogEnabled = false) }
                                mutableRenderProfiles.value = next.toRenderProfileQuickState()
                            } else com.rawr.camera.video.VideoCodecSettings.takeLogBeforeHdr(getApplication())
                        }
                    }
                    lastCodec = codec
                }
        }
        viewModelScope.launch {
            // Rawr 17U fork: a format picked in the codec button's list (VideoCodecSettings.requestFormat).
            androidx.compose.runtime.snapshotFlow { com.rawr.camera.video.VideoCodecSettings.formatRequest }
                .collect { request ->
                    if (request != null) {
                        applyVideoFormat(request)
                        com.rawr.camera.video.VideoCodecSettings.consumeFormatRequest(request)
                    }
                }
        }
        viewModelScope.launch {
            settingsEditor.values.map { it.capturePreferences(DeviceLensDefaults.lenses) }.distinctUntilChanged().collect { preferences ->
                controller.dispatch(preferences)
                settingsSync.updatePreviewCrop(controller.state.value.captureMode, controller.state.value.videoResolution)
            }
        }
        viewModelScope.launch {
            // The aspect picked in the top bar: viewfinder crop and prewarm follow it
            // (never mid-recording; the picker is locked then anyway).
            controller.state.map { it.videoAspect to it.photoAspect }.distinctUntilChanged().collect {
                if (!videoSelectionLocked())
                    settingsSync.updatePreviewCrop(controller.state.value.captureMode, controller.state.value.videoResolution)
            }
        }
        viewModelScope.launch {
            // Rawr 17U fork: Settings > Capture > Tap focus holds for (from apos-fandango's X14U, dd8556fa).
            com.rawr.camera.settings.model.TapFocusSettings.load(getApplication())
            com.rawr.camera.settings.model.TapFocusSettings.holdMs.collect { previewCoordinator.setTapFocusHold(it) }
        }
        viewModelScope.launch {
            // Rawr 17U fork: Settings > Capture > Lens switch.
            com.rawr.camera.settings.model.LensSwitchSettings.load(getApplication())
            com.rawr.camera.settings.model.LensSwitchSettings.mode.collect { previewCoordinator.setLensSwitchMode(it.id) }
        }
        viewModelScope.launch {
            // Rawr 17U fork: digital zoom (DigitalZoomSettings) - the lens in use's zoom in photo mode, 1 otherwise.
            com.rawr.camera.settings.model.DigitalZoomSettings.load(getApplication())
            // Video too, except RAW video (its frames are stored whole).
            kotlinx.coroutines.flow.combine(
                controller.state.map { it.captureMode to it.selectedLensId }.distinctUntilChanged(),
                com.rawr.camera.settings.model.DigitalZoomSettings.zooms,
                com.rawr.camera.settings.model.DigitalZoomSettings.enabled,
                androidx.compose.runtime.snapshotFlow { com.rawr.camera.video.VideoCodecSettings.codec }
            ) { (mode, lens), zooms, on, codec ->
                val rawVideo = mode == com.rawr.camera.model.CaptureMode.Video &&
                    codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
                // The frames ease toward a new zoom (camera/DigitalZoom.h), except on another lens, mode or codec,
                // or with the gesture off: those jump.
                listOf(mode, lens, on, rawVideo) to (if (on && !rawVideo) zooms[lens] ?: 1f else 1f)
            }.distinctUntilChanged().let { zoomFlow ->
                var lastKey: List<Any?>? = null
                zoomFlow.collect { (key, zoom) ->
                    previewCoordinator.setDigitalZoom(zoom)
                    if (key != lastKey) previewCoordinator.snapDigitalZoom()
                    lastKey = key
                }
            }
        }
        viewModelScope.launch {
            // Rawr 17U fork (Dec 23, audit 10, debug.rawr.zoom_per_lens): every lens's zoom, so each frame takes its
            // own lens's whatever lens is selected (camera/DigitalZoom.h). A lens change does not snap: each lens
            // eases on its own. The one zoom above still feeds frames that name no lens.
            if (!previewCoordinator.zoomPerLens) return@launch
            val sent = HashMap<String, Float>()
            var lastKey: List<Any?>? = null
            kotlinx.coroutines.flow.combine(
                controller.state.map { it.captureMode }.distinctUntilChanged(),
                com.rawr.camera.settings.model.DigitalZoomSettings.zooms,
                com.rawr.camera.settings.model.DigitalZoomSettings.enabled,
                androidx.compose.runtime.snapshotFlow { com.rawr.camera.video.VideoCodecSettings.codec }
            ) { mode, zooms, on, codec ->
                val rawVideo = mode == com.rawr.camera.model.CaptureMode.Video &&
                    codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
                Triple(listOf(mode, on, rawVideo), zooms, on && !rawVideo)
            }.collect { (key, zooms, applied) ->
                for (id in zooms.keys + sent.keys) {
                    val z = if (applied) zooms[id] ?: 1f else 1f
                    if (sent[id] != z) {
                        previewCoordinator.setDigitalZoomForLens(id, z)
                        sent[id] = z
                    }
                }
                if (key != lastKey) previewCoordinator.snapDigitalZoomAllLenses()
                lastKey = key
            }
        }
        viewModelScope.launch {
            // Rawr 17U fork: the codec can change from the capture screen's top bar (not only Settings): the video
            // prewarm follows it (an APV or HEVC encoder, none for RAW).
            androidx.compose.runtime.snapshotFlow { com.rawr.camera.video.VideoCodecSettings.codec }
                .distinctUntilChanged().drop(1).collect {
                    if (!videoSelectionLocked())
                        settingsSync.updatePreviewCrop(controller.state.value.captureMode, controller.state.value.videoResolution)
                }
        }
        viewModelScope.launch {
            // Rawr 17U fork: the grip's stock-camera zoom while recording - recordings built to follow the zoom.
            kotlinx.coroutines.flow.combine(
                androidx.compose.runtime.snapshotFlow { com.rawr.camera.integration.GripSettings.liveVideoZoom },
                com.rawr.camera.settings.model.DigitalZoomSettings.enabled,
                com.rawr.camera.settings.model.DigitalZoomSettings.whileRecording
            ) { grip, pinch, pinchRecording -> (grip || pinchRecording) && pinch }
                .distinctUntilChanged().collect { previewCoordinator.setVideoLiveZoom(it) }
        }
        viewModelScope.launch {
            // Rawr 17U fork: the tele's optical zoom (75 to 100 mm) to the camera. The native side keeps it across lens
            // changes and applies it only on lenses that carry the zoom key (the 4.3x lenses).
            controller.state.map { it.teleZoomMm }.distinctUntilChanged().collect { mm ->
                previewCoordinator.setOpticalZoomCode(com.rawr.camera.model.TeleOpticalZoom.code(mm))
            }
        }
        viewModelScope.launch {
            // Rawr 17U fork: one tele button. A fixed 75 mm lens (3.2x) that has a twin which moves the optics (4.3x)
            // is not in the lens bar; a saved or restored selection of it goes to the twin at 75 mm.
            controller.state.map { it.selectedLensId to it.capabilities.lenses }.distinctUntilChanged().collect { (id, lenses) ->
                val lens = lenses.firstOrNull { it.id == id } ?: return@collect
                val twin = com.rawr.camera.model.TeleOpticalZoom.twinOf(lens, lenses) ?: return@collect
                controller.dispatch(com.rawr.camera.architecture.SetTeleZoomMm(com.rawr.camera.model.TeleOpticalZoom.MIN_MM))
                controller.dispatch(com.rawr.camera.architecture.SelectLens(twin.id))
            }
        }
        viewModelScope.launch {
            // Rawr 17U fork: the front lens as the main camera turns the front camera box (PIP/DUAL) off: one camera
            // cannot be both. The FRONT button stays off while that lens is in use.
            controller.state.map { state ->
                state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }
                    ?.isFrontLens() == true
            }.distinctUntilChanged().collect { front ->
                if (front && com.rawr.camera.video.FrontPip.enabled)
                    com.rawr.camera.video.FrontPip.setMode(getApplication(), com.rawr.camera.video.FrontPip.Mode.Off)
            }
        }
        viewModelScope.launch {
            combine(settingsEditor.values.map { it.toRenderProfileQuickState() }.distinctUntilChanged(), discardedLookTweak) { quick, discarded ->
                quick.copy(lookDiscarded = discarded != null)
            }.distinctUntilChanged().collect { mutableRenderProfiles.value = it }
        }
        viewModelScope.launch {
            settingsEditor.values.distinctUntilChanged { before, after ->
                before.filmPresetId() == after.filmPresetId() &&
                    before.filmValues() == after.filmValues() && before.filmPresets == after.filmPresets
            }.collect { mutableFilmSimQuick.value = it.toFilmSimQuickState() }
        }
        settingsSync.start()
    }

    fun refreshLatestGalleryImage() {
        val generation = galleryRefreshGeneration.incrementAndGet()
        viewModelScope.launch {
            val latest = withContext(Dispatchers.IO) { galleryMediaStore.findLatestRawrMedia() }
            if (galleryRefreshGeneration.get() == generation) mutableLatestGalleryImage.value = latest
        }
    }

    private fun onJpegPublished(uri: Uri) {
        galleryMediaStore.rememberPublishedJpeg(uri)
        galleryRefreshGeneration.incrementAndGet()
        mutableLatestGalleryImage.value = uri
        // Rawr 17U fork: the photo frame (frame/PhotoFrame.kt), drawn in the background on the JPEG just published.
        com.rawr.camera.frame.PhotoFrames.onPublished(
            getApplication<Application>(), uri, latestSettings.imageTone.jpegQuality.toInt(),
            com.rawr.camera.ui.LookSheetState.label.uppercase(),
            onFramed = { framed ->
            galleryMediaStore.rememberPublishedJpeg(framed)
            galleryRefreshGeneration.incrementAndGet()
            mutableLatestGalleryImage.value = framed
        })
    }

    private fun videoSelectionLocked(): Boolean = recording.state.value.let { it.busy || it.recording }

    private fun SettingsValues.dolbyVisionReady(): Boolean = videoLogEnabled &&
        (videoLogProfile == com.rawr.camera.settings.model.VideoLogProfile.Hlg ||
            videoLogProfile == com.rawr.camera.settings.model.VideoLogProfile.HlgOpenDrt)

    private fun SettingsValues.hdr10Ready(): Boolean = videoLogEnabled &&
        (videoLogProfile == com.rawr.camera.settings.model.VideoLogProfile.Pq ||
            videoLogProfile == com.rawr.camera.settings.model.VideoLogProfile.PqOpenDrt)

    /**
     * Rawr 17U fork: the picture side of a format from the codec button's list. HDR10: LOG on with a PQ profile (the
     * one in use, else PQ ODRT). DV: LOG on with an HLG profile. HEVC or APV picked while on HDR10 or DV: LOG off,
     * back to the normal picture. RAW: the picture settings stay.
     */
    private fun applyVideoFormat(request: com.rawr.camera.video.VideoCodecSettings.FormatRequest) {
        if (videoSelectionLocked()) return
        val hdrBefore = request.from == VideoFormat.Hdr10 || request.from == VideoFormat.DolbyVision
        val next = when (request.format) {
            VideoFormat.Hdr10 -> settingsEditor.update {
                rememberLogBeforeHdr(it)
                it.copy(videoLogEnabled = true,
                    videoLogProfile = when (it.videoLogProfile) {
                        com.rawr.camera.settings.model.VideoLogProfile.Pq,
                        com.rawr.camera.settings.model.VideoLogProfile.PqOpenDrt -> it.videoLogProfile
                        else -> com.rawr.camera.settings.model.VideoLogProfile.PqOpenDrt
                    })
            }
            VideoFormat.DolbyVision -> { useDolbyVisionProfile(); return }
            VideoFormat.Hevc, VideoFormat.Apv -> if (hdrBefore) settingsEditor.update { it.logAsBeforeHdr() } else return
            VideoFormat.Raw -> return
        }
        mutableRenderProfiles.value = next.toRenderProfileQuickState()
        previewCoordinator.setColorRenderProfile(next.effectiveRenderProfileId(), next.regularLutProfileId())
        controller.dispatch(SyncToneControls.fromImageTone(next.activeImageTone()))
    }

    /** Rawr 17U fork: keeps LOG as it is (on or off, which log profile) when an HDR format is about to take it. */
    private fun rememberLogBeforeHdr(settings: SettingsValues) {
        if (settings.videoLogProfile.isHdr) return  // already on an HDR profile: what was kept stands
        com.rawr.camera.video.VideoCodecSettings.rememberLogBeforeHdr(getApplication(), settings.videoLogEnabled,
            settings.videoLogProfile.name)
    }

    /**
     * Rawr 17U fork: leaving DV or HDR10 - LOG back as it was before (on or off, its log profile). With nothing kept:
     * LOG off, and a log profile in place of the HDR one, so LOG does not come back on as HLG ODRT.
     */
    private fun SettingsValues.logAsBeforeHdr(): SettingsValues {
        val kept = com.rawr.camera.video.VideoCodecSettings.takeLogBeforeHdr(getApplication())
        val profile = kept?.second?.let { name ->
            com.rawr.camera.settings.model.VideoLogProfile.entries.firstOrNull { it.name == name && !it.isHdr }
        } ?: videoLogProfile.takeIf { !it.isHdr } ?: com.rawr.camera.settings.model.VideoLogProfile.LogC3
        return copy(videoLogEnabled = kept?.first ?: false, videoLogProfile = profile)
    }

    /** Rawr 17U fork: LOG on with an HLG profile, for the DV codec (the HLG profile in use, else HLG ODRT). */
    private fun useDolbyVisionProfile() {
        val next = settingsEditor.update {
            rememberLogBeforeHdr(it)
            it.copy(videoLogEnabled = true,
                videoLogProfile = when (it.videoLogProfile) {
                    com.rawr.camera.settings.model.VideoLogProfile.Hlg,
                    com.rawr.camera.settings.model.VideoLogProfile.HlgOpenDrt -> it.videoLogProfile
                    else -> com.rawr.camera.settings.model.VideoLogProfile.HlgOpenDrt
                })
        }
        mutableRenderProfiles.value = next.toRenderProfileQuickState()
        previewCoordinator.setColorRenderProfile(next.effectiveRenderProfileId(), next.regularLutProfileId())
        controller.dispatch(SyncToneControls.fromImageTone(next.activeImageTone()))
    }

    fun selectRenderProfileFromCapture(selection: com.rawr.camera.model.RenderProfileSelection) {
        if (latestSettings.isVideo && videoSelectionLocked()) return
        // Rawr 17U fork: a greyed HDR profile in the LOG row says where it is picked instead.
        if (selection is com.rawr.camera.model.RenderProfileSelection.Log &&
            !latestSettings.hdrProfileSelectable(selection.profile)) {
            val hlg = selection.profile.transfer == com.rawr.camera.settings.model.LutTransfer.Hlg
            android.widget.Toast.makeText(getApplication(), com.rawr.camera.i18n.tr(
                if (hlg) "HDR profile, not log: pick DV in CODEC to use it"
                else "HDR profile, not log: pick HDR10 in CODEC to use it"), android.widget.Toast.LENGTH_SHORT).show()
            return
        }
        if (selection == com.rawr.camera.model.RenderProfileSelection.UndoLookDiscard) {
            val (tweak, id) = discardedLookTweak.value ?: return
            discardedLookTweak.value = null
            settingsEditor.update { it.copy(look = tweak, activeLookId = id) }
            return
        }
        val before = latestSettings
        val dropsTweak = before.lookEngineEnabled && before.isLookModified() &&
            (selection == com.rawr.camera.model.RenderProfileSelection.RevertLook ||
                (selection is com.rawr.camera.model.RenderProfileSelection.SavedLook && selection.id != before.activeLookId))
        if (dropsTweak) {
            discardedLookTweak.value = before.effectiveLook() to before.activeLookId
            discardTimer?.cancel()
            discardTimer = viewModelScope.launch { kotlinx.coroutines.delay(6_000); discardedLookTweak.value = null }
        } else if (selection is com.rawr.camera.model.RenderProfileSelection.SaveLook ||
            selection is com.rawr.camera.model.RenderProfileSelection.SaveLookAsNew) discardedLookTweak.value = null
        val next = settingsEditor.update { it.withRenderProfile(selection) }
        mutableRenderProfiles.value = next.toRenderProfileQuickState()
        // Only a changed profile or LUT reaches native: it rebakes the look table under the session lock, which a
        // slider scrub (Local tone, Dehaze, ...) must not repeat on every tick. Look edits sync through setLook.
        if (next.effectiveRenderProfileId() != before.effectiveRenderProfileId() ||
            next.regularLutProfileId() != before.regularLutProfileId())
            previewCoordinator.setColorRenderProfile(next.effectiveRenderProfileId(), next.regularLutProfileId())
        controller.dispatch(SyncToneControls.fromImageTone(next.activeImageTone()))
    }

    fun onFilmEvent(event: com.rawr.camera.architecture.CaptureFilmEvent) {
        if (event is com.rawr.camera.architecture.CaptureFilmEvent.HoldLook) {
            // Rawr 17U fork: preview only - the held card renders the second half of the viewfinder (split
            // compare), the settings and the first half stay as they are; null ends the compare. Halation cards
            // cover the whole viewfinder (mode 1) and grain cards show the grain loupe (mode 2, the middle of the
            // frame enlarged so the grain is rendered at about the photo's pixel size).
            val current = latestSettings.filmValues()  // the look's film with the look engine on
            val look = event.edit?.invoke(current)
            android.util.Log.i("RawrFilmSheet", if (look == null) "HOLD_LOOK end" else
                "HOLD_LOOK film=${look.film} paper=${look.paper} process=${look.process} mode=${event.mode} current=${current.film}")
            previewCoordinator.setFilmCompareLook(look?.toFloatArray(), look?.toIntArray(), event.mode)
            return
        }
        val next = settingsEditor.update { current ->
            when (event) {
                is com.rawr.camera.architecture.CaptureFilmEvent.HoldLook -> current
                is com.rawr.camera.architecture.CaptureFilmEvent.ApplyLook -> current.withFilmLook(event.edit)
                is com.rawr.camera.architecture.CaptureFilmEvent.SelectPreset -> current.withFilmPreset(event.id)
                is com.rawr.camera.architecture.CaptureFilmEvent.ImportPreset -> {
                    // Rawr 17U fork: the photo's look as a new saved preset, put in use straight away. A look that a
                    // preset already has (the same photo imported again) is not saved twice: that preset is used.
                    val same = (com.rawr.camera.settings.model.FilmFactoryPresets.all + current.filmPresets)
                        .firstOrNull { it.look == event.look }
                    if (same != null) current.withFilmPreset(same.id) else {
                        val id = com.rawr.camera.settings.architecture.newPresetId(current.filmPresets.map { it.id })
                        val name = event.name.trim().take(48).ifEmpty { "Photo look" }
                        current.copy(filmPresets = current.filmPresets +
                            com.rawr.camera.settings.model.FilmPreset(id, name, event.look)).withFilmPreset(id)
                    }
                }
                is com.rawr.camera.architecture.CaptureFilmEvent.ScrubNumeric -> current.withFilmNumeric(
                    SetFilmSimNumericValue(event.parameter, event.value), quantize = true, enableGrain = true
                )
                is com.rawr.camera.architecture.CaptureFilmEvent.ResetNumeric -> current.withFilmNumeric(
                    SetFilmSimNumericValue(event.parameter, current.filmNumericBase(event.parameter))
                )
                is com.rawr.camera.architecture.CaptureFilmEvent.ScrubDiscrete -> {
                    if (event.index !in event.field.options().indices) current else current.withFilmDiscrete(
                        SetFilmSimDiscreteValue(event.field, event.field.storedValue(event.index))
                    )
                }
                is com.rawr.camera.architecture.CaptureFilmEvent.SetFlag -> current.withFilmFlag(
                    SetFilmSimFlag(event.flag, event.enabled)
                )
            }
        }
        mutableFilmSimQuick.value = next.toFilmSimQuickState()
        val shown = next.filmValues().forVideo(next.isVideo)
        previewCoordinator.setFilmSimLook(shown.toFloatArray(), shown.toIntArray())
    }

    @Volatile private var lastControlsBeforeReset: String? = null
    /** Rawr 17U fork: the EXPO row's metering and slowest shutter before RESET, for its UNDO. */
    @Volatile private var aeBeforeReset: com.rawr.camera.settings.model.RawrAeSettings? = null

    /** Rail edits go through settings; CaptureSettingsSync projects them onto the preview and stills. */
    fun onQuickEvent(event: CaptureQuickEvent) {
        if (event is CaptureQuickEvent.CompareLook) {
            settingsSync.setLookCompare(event.active)
            return
        }
        if (latestSettings.isVideo && videoSelectionLocked()) return
        // Camera control memory lives in native, not in settings.
        when (event) {
            is CaptureQuickEvent.ResetCameraControls -> {
                previewCoordinator.resetCameraControls(event.allCameras) { lastControlsBeforeReset = it }
                // Rawr 17U fork (Paulo, Dec 19: RESET left SHUT at 1/8): the EXPO row's own values go back too -
                // metering to Matrix, the slowest auto shutter to Auto (Rawr AE stays as chosen). UNDO restores them.
                val ae = latestSettings.rawrAe
                aeBeforeReset = ae
                settingsEditor.update { it.copy(rawrAe = it.rawrAe.copy(metering = com.rawr.camera.settings.model.RawrMetering.Matrix,
                    maxShutterNs = com.rawr.camera.settings.model.RawrShutterLimit.AUTO_NS)) }
                return
            }
            CaptureQuickEvent.UndoCameraControlsReset -> {
                lastControlsBeforeReset?.let(previewCoordinator::undoCameraControlsReset)
                lastControlsBeforeReset = null
                aeBeforeReset?.let { before ->
                    settingsEditor.update { it.copy(rawrAe = it.rawrAe.copy(metering = before.metering, maxShutterNs = before.maxShutterNs)) }
                }
                aeBeforeReset = null
                return
            }
            else -> Unit
        }
        settingsEditor.update { c ->
            val video = c.isVideo
            when (event) {
                is CaptureQuickEvent.PreferLensVariant -> {
                    val capabilities = controller.state.value.capabilities
                    val group = com.rawr.camera.model.physicalLensGroups(capabilities.lenses)
                        .firstOrNull { group -> group.lenses.any { it.id == event.lensId } }
                    if (group == null || capabilities.cameraProfileId.isBlank()) c
                    else c.copy(lensVariants = c.lensVariants +
                        (group.preferenceKey(capabilities.cameraProfileId) to event.lensId))
                }
                is CaptureQuickEvent.SelectDcp -> if (controller.state.value.selectedLensId != event.lensId) c else
                    c.copy(lensProfiles = c.effectiveLensProfiles(DeviceLensDefaults.lenses).map { lens ->
                        if (lens.name == event.lensId) lens.image { selectDcp(event.file) } else lens
                    })
                is CaptureQuickEvent.SetArrangement -> c.copy(controlArrangement = event.arrangement)
                is CaptureQuickEvent.SetLevelMeter -> c.copy(levelMeterEnabled = event.enabled)
                is CaptureQuickEvent.SetMemSlots -> c.copy(memSlots = event.slots)
                CaptureQuickEvent.ToggleRawrAe -> c.copy(rawrAe = c.rawrAe.copy(enabled = !c.rawrAe.enabled))
                is CaptureQuickEvent.SetMetering -> c.copy(rawrAe = c.rawrAe.copy(metering = event.metering))
                is CaptureQuickEvent.SetRawrAe -> c.copy(rawrAe = event.value)
                is CaptureQuickEvent.SetAntiFlicker -> c.copy(antiFlicker = event.value)
                is CaptureQuickEvent.SetAutoMinFps -> c.copy(autoMinFpsId = event.id)
                is CaptureQuickEvent.SetMaxPostGain -> c.copy(maxPostGainId = event.id)
                is CaptureQuickEvent.SetHighlightProtection -> c.copy(highlightProtection = event.value)
                is CaptureQuickEvent.SetAePriorityDisabled -> c.copy(aePriorityDisabled = event.disabled)
                is CaptureQuickEvent.SetHighlightMode -> {
                    val enabled = event.mode != HighlightQuickMode.Off
                    val method = when (event.mode) {
                        HighlightQuickMode.Off -> if (video) c.videoHighlightMethod else c.photoHighlightMethod
                        HighlightQuickMode.Propagation -> 0
                        HighlightQuickMode.Opposed -> 1
                    }
                    if (video) c.copy(videoHighlightEnabled = enabled, videoHighlightMethod = method)
                    else c.copy(photoHighlightEnabled = enabled, photoHighlightMethod = method)
                }
                is CaptureQuickEvent.SetHighlightThreshold -> event.value.coerceIn(0.5f, 2f).let {
                    if (video) c.copy(videoHighlightThreshold = it) else c.copy(photoHighlightThreshold = it)
                }
                is CaptureQuickEvent.SetHighlightCompression -> event.value.coerceIn(0f, 300f).let {
                    if (video) c.copy(videoHighlightCompression = it) else c.copy(photoHighlightCompression = it)
                }
                is CaptureQuickEvent.SetMultiframeFrames -> c.editActiveMultiframeTuning {
                    it.withValue(MultiframeNumericParameter.MaxFrames, event.frames.coerceIn(1, 30).toFloat())
                }
                CaptureQuickEvent.ToggleOwnMultiframe -> c.lastLensId?.let { lens ->
                    if (lens in c.multiframeTuningByLens) c.copy(multiframeTuningByLens = c.multiframeTuningByLens - lens)
                    else c.copy(multiframeTuningByLens = c.multiframeTuningByLens + (lens to c.multiframeTuningFor(lens)))
                } ?: c
                CaptureQuickEvent.ToggleOwnLook -> c.withOwnLookForActiveLens(!c.activeLensHasOwnLook)
                is CaptureQuickEvent.SetMaxShutter -> c.copy(rawrAe = c.rawrAe.copy(maxShutterNs = event.value.ns))
                is CaptureQuickEvent.SetSharpening ->
                    c.copy(photoCaptureSharpeningEnabled = event.enabled, photoCaptureSharpeningLevel = event.level)
                is CaptureQuickEvent.ResetCameraControls, CaptureQuickEvent.UndoCameraControlsReset -> c
                is CaptureQuickEvent.SetVfControlVisible -> c.withVfControl(event.control, event.visible)
                CaptureQuickEvent.ShowAllVfControls -> c.copy(vfShowLook = true, vfShowExposure = true, vfShowInfoBar = true)
                is CaptureQuickEvent.SetLensBarGrouping -> c.copy(lensBarGrouping = event.value)
                is CaptureQuickEvent.SetLensBarSize -> c.copy(lensBarSize = event.value)
                is CaptureQuickEvent.SetPeakingSensitivity -> c.copy(peakingSensitivityId = event.id)
                CaptureQuickEvent.ToggleDenoise ->
                    if (video) c.copy(videoDenoiseEnabled = !c.videoDenoiseEnabled)
                    else c.copy(photoDenoise = c.photoDenoise.withMaster(
                        c.photoDenoise !is com.rawr.camera.settings.model.DenoiseConfig.Wavelet))
                // Same fields the Settings reducers write; photo also leaves the hidden Local tone mode.
                is CaptureQuickEvent.SetDynamicRange ->
                    if (video) c.copy(videoAutoKeyExposure = event.level)
                    else c.copy(autoKeyExposure = event.level, photoToneMapping = com.rawr.camera.settings.model.PhotoToneMapping.Adaptive)
                is CaptureQuickEvent.SetLocalTone -> c.copy(look = c.effectiveLook().copy(localToneOn = event.on))
                is CaptureQuickEvent.CompareLook -> c
                is CaptureQuickEvent.SetCaptureSharpening ->
                    if (video) c else c.copy(
                        photoCaptureSharpeningEnabled = event.level != null,
                        photoCaptureSharpeningLevel = event.level ?: c.photoCaptureSharpeningLevel
                    )
                // Same fields the Denoise settings page writes (Off keeps the parked values).
                is CaptureQuickEvent.SetDenoise ->
                    if (video) c.copy(videoDenoiseEnabled = event.enabled)
                    else c.copy(photoDenoise = c.photoDenoise.withMaster(event.enabled))
            }
        }
    }

    private fun persistQuickTone(parameter: ToneParameter, value: Int) {
        settingsEditor.update { current ->
            current.editActiveProfileTone { it.withToneParameter(parameter, value.coerceIn(-100, 100).toFloat()) }
        }
    }

    private fun persistAgxControl(parameter: com.rawr.camera.settings.model.AgxParameter, value: Float?) {
        settingsEditor.update { current ->
            if (value == null) current.withAgxDefault(parameter) else current.withAgxValue(parameter, value)
        }
    }

    private fun persistRenderExposure(tenths: Int) {
        val ev = com.rawr.camera.model.TonemapControlContract.exposureEvFromTenths(tenths)
        settingsEditor.update { current -> current.editActiveProfileTone { it.copy(renderExposure = ev) } }
    }

    /** Diagnostic camera-ID override; native routing remains authoritative. */

    fun selectCameraIdFromIntent(cameraId: String) {
        previewCoordinator.setPreferredCameraId(cameraId)
    }

    override fun onCleared() {
        runCatching { getApplication<Application>().contentResolver.unregisterContentObserver(galleryObserver) }
        levelSensor.setActive(false)
        auxSensors.setActive(false)
        framingWatcher.setActive(false)
        recording.closeWhenIdle {
            stillCaptureCoordinator.closeWhenIdle {
                controller.close()
                previewCoordinator.close()
            }
        }
    }
}

/** Rawr 17U fork: the longest frame NIGHT asks every lens for (Low light uses up to 8 s, Astro 15 s). */
private const val NIGHT_SHUTTER_MAX_NS = 30_000_000_000L
