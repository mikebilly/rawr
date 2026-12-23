package com.rawr.camera

import android.Manifest
import android.content.ActivityNotFoundException
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Bundle
import android.view.KeyEvent
import android.view.WindowManager
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.runtime.getValue
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.rawr.camera.architecture.VIDEO_FPS_CHOICES
import com.rawr.camera.architecture.TriggerCapture
import com.rawr.camera.integration.NativeCameraUiSnapshot
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.capabilityFor
import com.rawr.camera.model.effectiveVideoFps
import com.rawr.camera.settings.SettingsActivity
import com.rawr.camera.ui.CaptureRoute
import com.rawr.camera.ui.CaptureTheme
import com.rawr.camera.ui.controls.VideoControlState
import com.rawr.camera.video.AvSyncProbe
import com.rawr.camera.video.P010WriterProbe
import com.rawr.camera.video.VideoCapabilityProbe
import com.rawr.camera.video.VideoEncoderProbe
import com.rawr.camera.video.VideoResolutionMode
import com.rawr.camera.video.VideoVulkanProbe
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.distinctUntilChanged
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext

class MainActivity : ComponentActivity() {
    private val captureViewModel: CaptureViewModel by viewModels()
    private var started = false
    private var startGeneration = 0L
    private var diagnosticCapturePending = false
    private var highlightReplayPending = false
    private var highlightReplayInputPath: String? = null
    private var diagnosticTargetCameraId: String? = null
    private var autoVideoSeconds = 0

    private val microphonePermissionLauncher: androidx.activity.result.ActivityResultLauncher<String> =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            microphoneRecordingPermission.onResult(granted)
        }
    private val microphoneRecordingPermission: com.rawr.camera.video.MicrophoneRecordingPermission =
        com.rawr.camera.video.MicrophoneRecordingPermission(
        lifecycle,
        { checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED },
        { microphonePermissionLauncher.launch(Manifest.permission.RECORD_AUDIO) },
        { ticket -> captureViewModel.recording.startAfterMicrophonePermission(ticket) }
    )

    private val permissionLauncher =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            if (granted && started) startPreviewAndMaybeDiagnosticCapture()
        }

    // Rawr 17U fork: Voice Shutter. The listener runs only while this viewfinder is in front, in Photo mode, with the
    // microphone permission and no recording in progress (video needs the microphone for itself; Settings is another Activity,
    // so opening it stops this one).
    private var voiceShutter: com.rawr.camera.integration.VoiceShutter? = null
    private var voiceShutterOn = false
    private var voicePermissionRefused = false
    private val voicePermissionLauncher =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            if (!granted) {
                voicePermissionRefused = true
                captureViewModel.turnVoiceShutterOff()
                android.widget.Toast.makeText(
                    this, "Voice Shutter needs the microphone permission, so it was turned off.", android.widget.Toast.LENGTH_LONG
                ).show()
            }
            refreshVoiceShutter()
        }

    // Rawr 17U fork: Watch Remote. Listens for the watch while this viewfinder is in front with the setting on; while it is
    // not ready to shoot, it tells the watch why (readiness), so a press on the watch never silently does nothing.
    private var watchRemote: com.rawr.camera.integration.WatchRemote? = null
    private var watchRemoteOn = false

    private fun watchRemoteReadiness(): String? = when {
        !started -> "Open Rawr's viewfinder on the phone"
        com.rawr.camera.ui.PreviewSurfaceRegistry.current()?.holder?.surface?.isValid != true -> "Waiting for the viewfinder"
        else -> null
    }

    private fun refreshWatchRemote() {
        if (!(started && watchRemoteOn)) {
            watchRemote?.stop()
            return
        }
        val remote = watchRemote ?: com.rawr.camera.integration.WatchRemote(
            applicationContext,
            lifecycleScope,
            captureViewModel.controller.state,
            captureViewModel.recording.state,
            readiness = ::watchRemoteReadiness,
            rotationDegrees = { captureViewModel.previewCoordinator.captureDeviceRotationDegrees },
            primaryAction = ::triggerShutter,
            setMode = { captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetCaptureMode(it)) },
            selectLens = { captureViewModel.controller.dispatch(com.rawr.camera.architecture.SelectLens(it)) }
        ).also { watchRemote = it }
        remote.start()
    }

    // Rawr 17U fork: AUTO TRIGGER (capture/single/AutoTrigger.cpp): armed in Photo, idle, on screen; the native side
    // counts the frames that fire, this polls the count and fires the shutter on each rise.
    private var autoTriggerId = 0
    private var autoTriggerArmedId = 0
    private var autoTriggerJob: kotlinx.coroutines.Job? = null

    private fun refreshAutoTrigger() {
        val photo = captureViewModel.controller.state.value.captureMode == CaptureMode.Photo
        val idle = captureViewModel.recording.state.value.phase == com.rawr.camera.video.RecordingPhase.Idle
        val setting = com.rawr.camera.model.AutoTriggerSetting.fromId(autoTriggerId)
        val coordinator = captureViewModel.previewCoordinator
        // Night's long exposures and stacks are no shot for something moving: not armed there, and the badge says so.
        val night = com.rawr.camera.night.NightSettings.modeOn.value
        if (!(started && photo && idle && !night) || setting == com.rawr.camera.model.AutoTriggerSetting.Off) {
            autoTriggerJob?.cancel()
            autoTriggerJob = null
            if (autoTriggerArmedId != 0) coordinator.autoTriggerDisarm()
            autoTriggerArmedId = 0
            com.rawr.camera.ui.AutoTriggerBadgeState.label =
                if (night && photo && setting != com.rawr.camera.model.AutoTriggerSetting.Off) "AUTO · OFF IN NIGHT" else null
            com.rawr.camera.ui.AutoTriggerBadgeState.shots = 0
            return
        }
        if (autoTriggerArmedId == setting.id && autoTriggerJob?.isActive == true) return
        coordinator.autoTriggerArm(setting.nativeMode, setting.sensitivity)
        autoTriggerArmedId = setting.id
        com.rawr.camera.ui.AutoTriggerBadgeState.label = setting.badge
        com.rawr.camera.ui.AutoTriggerBadgeState.shots = 0
        autoTriggerJob?.cancel()
        autoTriggerJob = lifecycleScope.launch {
            var seen = coordinator.autoTriggerCount()
            while (true) {
                delay(30)
                val count = coordinator.autoTriggerCount()
                if (count != seen) {
                    seen = count
                    // LIGHTNING: a moment for the flash frame to reach the frame ring, so the still can build on it
                    // (native AutoTrigger::takeLightningAnchor; at the dispatch it may not be ready yet).
                    if (setting.nativeMode == 2) delay(120)
                    if (started) {
                        captureViewModel.controller.dispatch(TriggerCapture)
                        com.rawr.camera.ui.AutoTriggerBadgeState.shots++
                    }
                }
            }
        }
    }

    private fun refreshVoiceShutter() {
        val photo = captureViewModel.controller.state.value.captureMode == CaptureMode.Photo
        val idle = captureViewModel.recording.state.value.phase == com.rawr.camera.video.RecordingPhase.Idle
        if (!(started && voiceShutterOn && photo && idle)) {
            voiceShutter?.stop()
            return
        }
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            if (!voicePermissionRefused) voicePermissionLauncher.launch(Manifest.permission.RECORD_AUDIO)
            return
        }
        val listener = voiceShutter ?: com.rawr.camera.integration.VoiceShutter(applicationContext) {
            runOnUiThread { if (started) captureViewModel.controller.dispatch(TriggerCapture) }
        }.also { voiceShutter = it }
        listener.start()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        com.rawr.camera.diagnostics.LogRecorder.start(applicationContext)  // Rawr 17U fork: debug builds log to file
        com.rawr.camera.i18n.I18n.init(this) // Rawr 17U fork: UI language
        com.rawr.camera.integration.GripSettings.load(this)  // Rawr 17U fork: Photography Kit settings
        com.rawr.camera.integration.LeitzRing.load(this)  // Rawr 17U fork: the Leitzphone's ring
        com.rawr.camera.video.VideoCodecSettings.load(this)  // Rawr 17U fork: HEVC or APV
        com.rawr.camera.lofic.LoficLensSwitch.load(this)  // Rawr 17U fork: the "1x LOFIC" lens is opt-in
        com.rawr.camera.model.ComparisonLensSwitch.load(this)  // Rawr 17U fork: 1x 50>25, Tele 200>50 / 200>25 opt-in
        com.rawr.camera.lofic.LoficDngFormat.load(this)
        com.rawr.camera.ui.DockLayout.load(this)
        // Rawr 17U fork: the "1x LOFIC" lens says when the X17U LOFIC RAW module is not active.
        lifecycleScope.launch {
            repeatOnLifecycle(androidx.lifecycle.Lifecycle.State.RESUMED) {
                com.rawr.camera.lofic.LoficModule.watch(this@MainActivity)
            }
        }
        lifecycleScope.launch {
            captureViewModel.voiceShutterEnabled.collect {
                voiceShutterOn = it
                if (it) voicePermissionRefused = false
                refreshVoiceShutter()
            }
        }
        lifecycleScope.launch {
            captureViewModel.controller.state.map { it.captureMode }.distinctUntilChanged().collect {
                refreshVoiceShutter()
                refreshAutoTrigger()
            }
        }
        // Rawr 17U fork (Dec 22): a grip-lever switch deferred (a burst running) resets the optic it left once it
        // actually changes lens.
        lifecycleScope.launch {
            captureViewModel.controller.state.map { it.selectedLensId }.distinctUntilChanged().collect { lens ->
                val left = stockZoomResetLens ?: return@collect
                if (lens != left) {
                    stockZoomResetLens = null
                    // Only the switch it waited for (a burst lasts seconds): a lens change much later is another one
                    // (Dec 23 audit: a refused switch left it set, and any later change reset that optic to 1x).
                    if (android.os.SystemClock.uptimeMillis() - stockZoomResetAt < STOCK_ZOOM_RESET_WINDOW_MS) {
                        // Dec 23 (audit 10, zoom per lens): once none of its frames is drawn (leaveLens).
                        if (captureViewModel.previewCoordinator.zoomPerLens) leaveLens(left)
                        else com.rawr.camera.settings.model.DigitalZoomSettings.set(left, 1f)
                    }
                }
            }
        }
        lifecycleScope.launch {
            com.rawr.camera.night.NightSettings.modeOn.collect { refreshAutoTrigger() }
        }
        lifecycleScope.launch {
            com.rawr.camera.ui.AutoTriggerControl.onSet = { id -> captureViewModel.setAutoTrigger(id) }
            captureViewModel.autoTriggerSetting.collect {
                autoTriggerId = it
                com.rawr.camera.ui.AutoTriggerControl.setting = it
                refreshAutoTrigger()
            }
        }
        // Rawr 17U fork (Dec 15): Lens switch "Seamless, all lenses": a moment after the camera settles on a lens (and
        // after a mode change, which restarts it alone), every other rear lens starts beside it and keeps running, so
        // no zoom ever opens or closes a camera (that clicked and froze).
        lifecycleScope.launch {
            repeatOnLifecycle(androidx.lifecycle.Lifecycle.State.RESUMED) {
                kotlinx.coroutines.flow.combine(
                    captureViewModel.controller.state.map { Triple(it.selectedLensId, it.captureMode, it.capabilities.lenses.size) }
                        .distinctUntilChanged(),
                    com.rawr.camera.settings.model.LensSwitchSettings.mode,
                    captureViewModel.recording.state.map { it.recording }.distinctUntilChanged()
                ) { lens, mode, recording -> Triple(lens, mode, recording) }.collectLatest { (_, mode, recording) ->
                    val keepAll = mode == com.rawr.camera.settings.model.LensSwitchSettings.Mode.KeepAll
                    if (!keepAll) {
                        // A lower setting stops the lenses over its limit (native prewarmLens trims first).
                        captureViewModel.controller.dispatch(
                            com.rawr.camera.architecture.PrewarmLens(captureViewModel.controller.state.value.selectedLensId)
                        )
                        // Classic parks nothing; "Seamless, two lenses" keeps the lens a switch left: the idle stop
                        // below covers it too (Dec 23 audit: it streamed until the next restart).
                        if (mode == com.rawr.camera.settings.model.LensSwitchSettings.Mode.Classic) return@collectLatest
                    }
                    // Again every 2 s: a restart the app does not see (a frame-rate change restarts the lens in use
                    // alone) closes the others. While recording too, or every first switch of it opens a lens (a
                    // click in the file). A lens already running costs nothing.
                    // Rawr 17U fork (Dec 22, power): a parked lens streams full RAW (~0.75-1.5 GB/s, its own ISP, 3A,
                    // segmentation) and nothing stopped it. Idle for a minute (no touch, no zoom, not recording), the
                    // lens in use restarts alone (CAMERA_PARKED_IDLE) and the loop waits; the next zoom brings
                    // them back (~0.45 s; the zoom's approach prewarm too). In Video one lens parks (native
                    // maxParked): the neighbour the zoom last moved toward.
                    kotlinx.coroutines.delay(1500)
                    val loopStart = android.os.SystemClock.uptimeMillis()
                    while (true) {
                        val state = captureViewModel.controller.state.value
                        val now = android.os.SystemClock.uptimeMillis()
                        // Rawr 17U fork (Dec 23, power audit): only the zoom keeps the other lenses running (a lens
                        // change restarts this loop: loopStart); any touch kept three cameras streaming all session.
                        val lastActive = maxOf(stockZoomAt, loopStart)
                        // Nobody touching is not idle while the camera shoots by itself (INTERVAL, AUTO TRIGGER, a
                        // timer, a capture still being taken).
                        val shooting = com.rawr.camera.burst.BurstDrive.run.value != null ||
                            autoTriggerJob?.isActive == true || state.selfTimerRemainingMs != null ||
                            state.pendingCaptures.isNotEmpty()
                        // Review 3: not while a hand is on the screen (the stop restarts the lens in use: a freeze,
                        // the focus point and rawr AE reset, a shutter press refused); a pause of a few seconds does.
                        // Review 4: idle while touching does nothing at all (the prewarm below brought every lens
                        // back on a tap, and the stop restarted the lens 3 s later, at every tap).
                        val touching = (pointerDown && now - lastInteractionAt < 30_000L) || now - lastInteractionAt < PARKED_IDLE_TOUCH_GRACE_MS  // a lost UP never blocks it for good
                        if (!recording && !shooting && now - lastActive > PARKED_IDLE_MS) {
                            // Every second: native refuses it while busy (nothing parked: a no-op).
                            if (!touching)
                                captureViewModel.controller.dispatch(com.rawr.camera.architecture.PrewarmLens(PARKED_IDLE_LENS))
                            kotlinx.coroutines.delay(1000)
                            continue
                        }
                        val optics = stockZoomOptics(state)
                        // Dec 23 audit: no rear lens runs beside the front camera (selected, or the PIP/DUAL one the
                        // native side cannot see: its closes would break the close-ordering rules). They stop once.
                        // Asked again every second: native refuses it while recording or shooting (nothing parked:
                        // a no-op), and maxParked is 0 while PIP / DUAL runs, so a switch parks nothing there.
                        if (frontPipRunning(state) || optics.none { it.lens.id == state.selectedLensId }) {
                            captureViewModel.controller.dispatch(com.rawr.camera.architecture.PrewarmLens(PARKED_IDLE_LENS))
                            kotlinx.coroutines.delay(1000)
                            continue
                        }
                        // lens8 log: a restart (mode, frame rate) dropped the lenses, the loop opened the tele again
                        // and the idle stop closed it 3.5 s later. None in the last seconds before the stop (audit 9:
                        // only when a stop can come; while recording or shooting none does, and they stay ready).
                        // Audit 9: and only once the zoom has been used lately. A user who never zooms ran three cameras
                        // for 20 s after every launch, mode change and recording, then had the lens in use restart to
                        // drop them (a freeze, the focus point and rawr AE reset). The zoom's approach prewarm and the
                        // swap itself (the lens left parks) still make a zooming user's switches seamless.
                        // Recording or shooting, no stop comes: a zoom any time before keeps the lenses ready.
                        val zoomedLately = stockZoomAt != 0L &&
                            (recording || shooting || now - stockZoomAt < PARKED_IDLE_MS - PARKED_IDLE_NO_PREWARM_MS)
                        if (!keepAll || !zoomedLately ||
                            (!recording && !shooting && now - lastActive > PARKED_IDLE_MS - PARKED_IDLE_NO_PREWARM_MS)) {
                            kotlinx.coroutines.delay(1000)
                            continue
                        }
                        val fits = !recording || optics.size <= 1
                        val others = optics.filter { it.lens.id != state.selectedLensId && (fits || stockZoomFits(it.lens.id)) }
                        // RAW-less parking (on unless debug.rawr.rawless_park 0): parked lenses write no RAW, so Video keeps
                        // both other lenses too (native maxParked allows it only when each can go RAW-less).
                        val rawlessPark = com.rawr.camera.integration.SystemPropertiesUtil.get("debug.rawr.rawless_park") != "0"  // on by default (lens8)
                        val wanted = if (state.captureMode != CaptureMode.Video || others.size <= 1 || rawlessPark) others else {
                            val at = optics.indexOfFirst { it.lens.id == state.selectedLensId }
                            val toward = optics.getOrNull(at + stockZoomDirection)?.takeIf { it in others }
                                ?: optics.getOrNull(at - stockZoomDirection)?.takeIf { it in others }
                            listOfNotNull(toward ?: others.firstOrNull())
                        }
                        wanted.forEach {
                            captureViewModel.controller.dispatch(com.rawr.camera.architecture.PrewarmLens(it.lens.id))
                        }
                        // 1 s (was 2): the front PIP opens 1.2 s after it is turned on; the lenses must stop first.
                        kotlinx.coroutines.delay(1000)
                    }
                }
            }
        }
        lifecycleScope.launch {
            captureViewModel.recording.state.map { it.recording }.distinctUntilChanged().collect {
                stockZoomFitCache.clear()
            }
        }
        lifecycleScope.launch {
            captureViewModel.watchRemoteEnabled.collect {
                watchRemoteOn = it
                refreshWatchRemote()
            }
        }
        lifecycleScope.launch {
            captureViewModel.recording.state.map { it.phase }.distinctUntilChanged().collect {
                refreshVoiceShutter()
                refreshAutoTrigger()
            }
        }
        // Dev/test hooks: win over persisted settings via the startup override
        // (applied when the settings stream emits, so there is no race).
        captureViewModel.applyStartupVideoOverrides(
            resolution = if (intent.hasExtra("raw_video_mode")) {
                VideoResolutionMode.fromName(intent.getStringExtra("raw_video_mode"))
            } else {
                null
            },
            fps = if (intent.hasExtra("raw_video_fps")) {
                intent.getIntExtra("raw_video_fps", 30).takeIf { it in VIDEO_FPS_CHOICES }
            } else {
                null
            }
        )
        enableEdgeToEdge()
        if (intent.getBooleanExtra("video_capability_probe", false)) {
            lifecycleScope.launch {
                val report = withContext(Dispatchers.IO) { VideoCapabilityProbe.report().toString(2) }
                withContext(Dispatchers.IO) {
                    java.io.File(filesDir, "video_capabilities.json").writeText(report)
                }
                android.util.Log.i("RawrVideoProbe", "Wrote video_capabilities.json")
            }
        }
        if (intent.getBooleanExtra("video_encoder_probe", false)) {
            val report = runBlocking(Dispatchers.IO) { VideoEncoderProbe.run(filesDir).toString(2) }
            java.io.File(filesDir, "video_encoder_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote video_encoder_probe.json")
        }
        if (intent.getBooleanExtra("p010_writer_probe", false)) {
            // The probe creates its own VulkanContext; finish it before the
            // preview starts, because Rawr's Vulkan loader dispatch is shared.
            val report = runBlocking(Dispatchers.IO) { P010WriterProbe.run().toString(2) }
            java.io.File(filesDir, "p010_writer_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote p010_writer_probe.json")
        }
        if (intent.getBooleanExtra("encoder_throughput_probe", false)) {
            val report = runBlocking(Dispatchers.IO) { com.rawr.camera.video.EncoderThroughputProbe.run().toString(2) }
            java.io.File(filesDir, "encoder_throughput_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote encoder_throughput_probe.json")
        }
        if (intent.getBooleanExtra("encoder_throughput_probe_live", false)) {
            // Same probe while the camera and the 4K60 viewfinder load the GPU.
            Thread {
                Thread.sleep(8_000)
                val report = com.rawr.camera.video.EncoderThroughputProbe.run(listOf("static")).toString(2)
                java.io.File(filesDir, "encoder_throughput_probe_live.json").writeText(report)
                android.util.Log.i("RawrVideoProbe", "Wrote encoder_throughput_probe_live.json")
            }.apply { name = "EncoderProbeLive" }.start()
        }
        if (intent.getBooleanExtra("yuv_buffer_probe", false)) {
            val report = runBlocking(Dispatchers.IO) { com.rawr.camera.video.YuvBufferProbe.run().toString(2) }
            java.io.File(filesDir, "yuv_buffer_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote yuv_buffer_probe.json")
        }
        if (intent.getBooleanExtra("video_vulkan_probe", false)) {
            val report = runBlocking(Dispatchers.IO) { VideoVulkanProbe.run(filesDir).toString(2) }
            java.io.File(filesDir, "video_vulkan_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote video_vulkan_probe.json")
        }
        if (intent.getBooleanExtra("av_sync_probe", false)) {
            val report = runBlocking(Dispatchers.IO) { AvSyncProbe.run(filesDir).toString(2) }
            java.io.File(filesDir, "av_sync_probe.json").writeText(report)
            android.util.Log.i("RawrVideoProbe", "Wrote av_sync_probe.json")
        }
        intent.getStringExtra(EXTRA_CAMERA_ID)?.takeIf { id -> id.toIntOrNull()?.let { it in 0..63 } == true }?.let {
            diagnosticTargetCameraId = it
            captureViewModel.selectCameraIdFromIntent(it)
        }
        autoVideoSeconds = intent.getIntExtra("raw_video_seconds", 0).coerceIn(0, 600)
        val encoderOverrideNames = listOf(
            "raw_video_bitrate", "raw_video_intra_frames", "raw_video_bitrate_mode",
            "raw_video_max_b_frames", "raw_video_audio_channels", "raw_video_audio_bitrate", "raw_video_bit_depth",
            "raw_video_audio_pcm_bits"
        )
        captureViewModel.recordingOptions = com.rawr.camera.video.RecordingOptions(
            shutterNs = if (BuildConfig.DEBUG && intent.hasExtra("raw_video_test_shutter_ns"))
                intent.getLongExtra("raw_video_test_shutter_ns", 33_333_333L) else null,
            iso = if (BuildConfig.DEBUG && intent.hasExtra("raw_video_test_iso"))
                intent.getIntExtra("raw_video_test_iso", 1600) else null,
            encoderOverrides = if (BuildConfig.DEBUG) encoderOverrideNames.filter(intent::hasExtra)
                .associateWith { intent.getIntExtra(it, 0) } else emptyMap(),
            inspectOutput = autoVideoSeconds > 0
        )
        captureViewModel.previewCoordinator.setPreferredAccessRoute(intent.getStringExtra(EXTRA_CAMERA_ROUTE))
        captureViewModel.previewCoordinator.setPreferredColorMode(intent.getStringExtra(EXTRA_COLOR_MODE))
        val diagnosticMode =
            when (intent.getStringExtra(EXTRA_DIAGNOSTIC_MODE)?.lowercase()) {
                null, "", "camera" -> 0
                "checker", "screen_checker" -> 1
                "tone_pattern" -> 2
                "linear_pattern" -> 3
                "linear_actual" -> 4
                "uv", "uv_transform" -> 5
                "raw_copy", "copy_raw" -> 6
                "raw_storage_viz", "raw_viz_storage" -> 7
                "raw_sampled_viz", "raw_viz_sampled" -> 8
                "raw_transfer_copy", "transfer_raw" -> 9
                "camera_direct", "direct_storage" -> 10
                "zero_copy_ab", "raw_zero_copy_ab", "zero_copy_mixed_cpu" -> 11
                "zero_copy_mixed_gpu" -> 12
                "zero_copy_compute_cpu", "zero_copy_storage_cpu" -> 13
                "zero_copy_compute_gpu", "zero_copy_storage_gpu" -> 14
                "zero_copy_final", "zero_copy_advanced" -> 15
                "zero_copy_buffer", "raw_zero_copy_buffer" -> 16
                else -> 0
            }
        captureViewModel.previewCoordinator.setPipelineDiagnostic(diagnosticMode)
        intent.getIntExtra(EXTRA_CPU_RAW_COPY_PROBE_FRAMES, 0).takeIf { it > 0 }?.let {
            captureViewModel.previewCoordinator.setCpuRawCopyProbeFrames(it.coerceAtMost(200))
        }
        diagnosticCapturePending = intent.getBooleanExtra(EXTRA_RAW_STILL_CAPTURE_ONCE, false)
        val replayRequestFile = java.io.File(filesDir, "highlight_replay_request.txt")
        val replayRequestPath =
            runCatching {
                replayRequestFile
                    .takeIf { it.isFile }
                    ?.readText()
                    ?.trim()
                    ?.takeIf { it.isNotEmpty() }
            }.getOrNull()
        highlightReplayPending = intent.getBooleanExtra(EXTRA_HIGHLIGHT_REPLAY_ONCE, false) || replayRequestPath != null
        highlightReplayInputPath = intent.getStringExtra(EXTRA_HIGHLIGHT_REPLAY_INPUT)
            ?: replayRequestPath
            ?: java.io.File(filesDir, "highlight_replay_input.rgba16f").absolutePath
        if (highlightReplayPending) {
            val source = if (intent.getBooleanExtra(EXTRA_HIGHLIGHT_REPLAY_ONCE, false)) "intent" else "request_file"
            android.util.Log.i("RawrCamReplay", "HIGHLIGHT_REPLAY_STAGE intent_received source=$source")
        }
        setContent {
            val renderProfiles by captureViewModel.renderProfiles.collectAsStateWithLifecycle()
            val filmSimQuick by captureViewModel.filmSimQuick.collectAsStateWithLifecycle()
            val viewfinderQuick by captureViewModel.viewfinderQuick.collectAsStateWithLifecycle()
            val latestGalleryImage by captureViewModel.latestGalleryImage.collectAsStateWithLifecycle()
            val videoSelection = androidx.compose.runtime.remember(captureViewModel) {
                captureViewModel.controller.state.map { it.videoResolution to it.effectiveVideoFps() }.distinctUntilChanged()
            }
            val initialVideoSelection = androidx.compose.runtime.remember(captureViewModel) {
                captureViewModel.controller.state.value.let { it.videoResolution to it.effectiveVideoFps() }
            }
            val selectedVideo by videoSelection.collectAsStateWithLifecycle(initialVideoSelection)
            val recording by captureViewModel.recording.state.collectAsStateWithLifecycle()
            val videoAudioInput by captureViewModel.videoAudioInput.collectAsStateWithLifecycle()
            androidx.compose.runtime.LaunchedEffect(Unit) {
                captureViewModel.recording.errors.collect { message ->
                    Toast.makeText(this@MainActivity, message, Toast.LENGTH_LONG).show()
                }
            }
            CaptureTheme {
                CaptureRoute(
                    controller = captureViewModel.controller,
                    previewCoordinator = captureViewModel.previewCoordinator,
                    renderProfiles = renderProfiles,
                    onSelectRenderProfile = captureViewModel::selectRenderProfileFromCapture,
                    onOpenSettings = { startActivity(Intent(this@MainActivity, SettingsActivity::class.java)) },
                    onOpenFilmSimSettings = {
                        startActivity(
                            SettingsActivity.openIntent(
                                this@MainActivity,
                                com.rawr.camera.settings.model.SettingsSection.FilmSim
                            )
                        )
                    },
                    onOpenRextone = {
                        startActivity(
                            SettingsActivity.openIntent(
                                this@MainActivity,
                                com.rawr.camera.settings.model.SettingsSection.Rextone
                            )
                        )
                    },
                    onOpenLensSettings = { lensId ->
                        startActivity(SettingsActivity.openLensIntent(this@MainActivity, lensId))
                    },
                    onOpenMultiframeSettings = {
                        startActivity(
                            SettingsActivity.openIntent(
                                this@MainActivity,
                                com.rawr.camera.settings.model.SettingsSection.Multiframe
                            )
                        )
                    },
                    latestImageUri = latestGalleryImage,
                    // Rawr 17U fork (Paulo, Dec 14): with no Rawr photo to show (none yet, or all in the trash) the
                    // button opened nothing; it opens the phone's gallery app then.
                    onOpenLatestImage = { latestGalleryImage?.let(::openGalleryImage) ?: openGalleryApp() },
                    onOpenRenderer = { startActivity(Intent(this@MainActivity, com.rawr.camera.renderer.RendererActivity::class.java)) },
                    filmQuick = filmSimQuick,
                    onFilmEvent = captureViewModel::onFilmEvent,
                    quick = viewfinderQuick,
                    onQuickEvent = captureViewModel::onQuickEvent,
                    videoControls = VideoControlState(
                        resolution = selectedVideo.first.label,
                        fps = selectedVideo.second,
                        recording = recording.recording,
                        busy = recording.busy,
                        status = recording.status,
                        timing = recording.timing,
                        audio = videoAudioInput,
                        dataMbps = recordingDataMbps(selectedVideo.first, selectedVideo.second)
                    ),
                    onToggleVideoRecording = ::toggleVideoRecording,
                    auxSensors = captureViewModel.auxSensors.reading
                )
            }
        }
    }

    /**
     * Rawr 17U fork: the data rate a recording will write (video + sound), for the panel's "time left" (Open Gate).
     * HEVC: the bitrate set for the resolution; APV: its bits per pixel at a nominal frame size (approximate);
     * RAW: 0 (not shown).
     */
    private fun recordingDataMbps(mode: com.rawr.camera.video.VideoResolutionMode, fps: Int): Float {
        val cfg = captureViewModel.videoEncoderConfig()
        val audio = cfg.audioBitrateKbps / 1000f
        return when {
            com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw -> 0f
            com.rawr.camera.video.VideoCodecSettings.apv() -> {
                val (w, h) = when (mode) {
                    com.rawr.camera.video.VideoResolutionMode.HD1080 -> 1920 to 1080
                    com.rawr.camera.video.VideoResolutionMode.UHD4K -> 3840 to 2160
                    com.rawr.camera.video.VideoResolutionMode.OPEN_GATE -> 4096 to 3072
                }
                com.rawr.camera.video.VideoCodecSettings.apvMbps(w, h, fps) + audio
            }
            else -> cfg.bitrateMbps(mode) + audio
        }
    }

    override fun onStart() {
        super.onStart()
        started = true
        com.rawr.camera.ui.ZoomDialBridge.span = { stockZoomSpan() }
        com.rawr.camera.ui.ZoomDialBridge.zoomBy = { gripStockZoom(it) }
        voicePermissionRefused = false
        refreshVoiceShutter()
        refreshAutoTrigger()
        refreshWatchRemote()
        if (com.rawr.camera.integration.GripSettings.usb) com.rawr.camera.integration.GripUsbReader.start(this, gripListener)
        else com.rawr.camera.integration.GripUsbReader.stop(this)
        // A viewfinder you are only looking at must not time out; onStop clears this.
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val generation = ++startGeneration
        lifecycleScope.launch {
            val renderer = com.rawr.camera.renderer.RendererStore.get(this@MainActivity)
            renderer.awaitReady()
            if (!started || generation != startGeneration) return@launch
            // Rawr 17U fork (Paulo): JPEGs from the background queue (multi-lens camera, LOFIC) keep rendering behind
            // the camera instead of taking the screen to the Renderer. While the queue works, its job is in "Rendering",
            // which hasInterruptedExport() also counts (Dec 20: back from Settings mid-render opened the Renderer).
            if ((renderer.busy.value || renderer.hasInterruptedExport()) && !com.rawr.camera.lofic.LoficJpegQueue.working) {
                startActivity(Intent(this@MainActivity, com.rawr.camera.renderer.RendererActivity::class.java))
                return@launch
            }
            captureViewModel.refreshLatestGalleryImage()
            if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
                startPreviewAndMaybeDiagnosticCapture()
            } else {
                permissionLauncher.launch(Manifest.permission.CAMERA)
            }
        }
    }

    private fun startPreviewAndMaybeDiagnosticCapture() {
        captureViewModel.startPreview()
        if (autoVideoSeconds > 0) {
            val seconds = autoVideoSeconds
            autoVideoSeconds = 0
            lifecycleScope.launch {
                var readyGeneration = 0L
                var readySamples = 0
                repeat(150) {
                    val snapshot = NativeCameraUiSnapshot.parse(
                        captureViewModel.previewCoordinator.cameraControlSnapshot())
                    if (snapshot != null && snapshot.appliedRawFps != null &&
                        snapshot.measuredViewfinderFps != null) {
                        readySamples = if (snapshot.generation == readyGeneration) readySamples + 1 else 1
                        readyGeneration = snapshot.generation
                    } else {
                        readySamples = 0
                    }
                    if (readySamples >= 3) {
                        captureViewModel.recording.start()?.join()
                        if (captureViewModel.recording.state.value.recording) {
                            delay(seconds * 1_000L)
                            captureViewModel.recording.stop()
                        }
                        return@launch
                    }
                    delay(100L)
                }
                android.util.Log.e("RawrVideo", "RAW stream not ready for auto recording")
            }
        }
        if (diagnosticCapturePending) {
            diagnosticCapturePending = false
            window.decorView.postDelayed({ captureViewModel.controller.dispatch(TriggerCapture) }, 750L)
        }
        if (highlightReplayPending) {
            highlightReplayPending = false
            lifecycleScope.launch {
                val input = highlightReplayInputPath
                if (input.isNullOrBlank()) return@launch
                // Consume the durable replay request only after the app has actually
                // entered replay handling. This makes cold-start delivery independent
                // of vendor intent-extra quirks while avoiding accidental replay on
                // ordinary subsequent launches.
                runCatching { java.io.File(filesDir, "highlight_replay_request.txt").delete() }
                repeat(200) {
                    val snapshot =
                        NativeCameraUiSnapshot.parse(
                            captureViewModel.previewCoordinator.cameraControlSnapshot()
                        )
                    if (snapshot != null &&
                        (diagnosticTargetCameraId == null || snapshot.cameraId == diagnosticTargetCameraId)
                    ) {
                        val result =
                            kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
                                captureViewModel.previewCoordinator.runHighlightReplay(input)
                            }
                        android.util.Log.i("RawrCamReplay", result)
                        return@launch
                    }
                    delay(100L)
                }
                android.util.Log.e("RawrCamReplay", "HIGHLIGHT_REPLAY_FAIL camera_not_ready")
            }
        }
    }

    private fun openGalleryApp() {
        runCatching {
            startActivity(Intent.makeMainSelectorActivity(Intent.ACTION_MAIN, Intent.CATEGORY_APP_GALLERY)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_DOCUMENT))
        }
    }

    private fun openGalleryImage(uri: Uri) {
        // Rawr 17U fork: REVIEW first - Android's "view this capture and the rest of the camera roll" (MediaStore
        // ACTION_REVIEW), so the gallery lets the user swipe to the other photos; ACTION_VIEW opens that one file
        // alone (Ami on Ed's Telegram, Dec 15: "only 1 shown"). VIEW stays the fallback for galleries without it.
        fun viewer(action: String) =
            Intent(action).apply {
                // Rawr 17U fork: the newest capture can be a video (GalleryMediaStore.findLatestRawrMedia).
                val type = runCatching { contentResolver.getType(uri) }.getOrNull()
                setDataAndType(uri, if (type?.startsWith("video/") == true) type else "image/jpeg")
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                // Rawr 17U fork: the viewer in a task of its own. A gallery that opens inside the caller's task (Oppo's,
                // iG0Lka_ru on Telegram, Dec 8) stayed on top of Rawr's: reopening Rawr from the launcher showed the
                // gallery instead of the viewfinder. A document task, not NEW_TASK: NEW_TASK would put the viewer on
                // top of the gallery app's own task when that is open (Google Photos), and Back would land in the
                // gallery's library instead of Rawr. Xiaomi's gallery already takes a task of its own.
                addFlags(Intent.FLAG_ACTIVITY_NEW_DOCUMENT)
            }
        // Rawr 17U fork: the gallery the user picked for photos opens it. REVIEW sent to anyone went to Google Photos
        // whenever it was installed, since Xiaomi's gallery does not take REVIEW (Konstantin G., Telegram, Dec 18).
        // So: the app Android opens photos with (its default, or the only one) gets REVIEW, then VIEW; with several and
        // none chosen, VIEW goes to Android's chooser, where "Always" makes one the default.
        // Settings > Display & Control > Gallery app picks one; Automatic asks Android (GalleryApp.target).
        val chosen = com.rawr.camera.integration.GalleryApp.target(this, viewer(Intent.ACTION_VIEW))
        val tries = if (chosen != null) {
            listOf(android.provider.MediaStore.ACTION_REVIEW, Intent.ACTION_VIEW).map { viewer(it).setPackage(chosen) } + viewer(Intent.ACTION_VIEW)
        } else listOf(viewer(Intent.ACTION_VIEW))
        for (intent in tries) {
            try {
                startActivity(intent)
                return
            } catch (_: ActivityNotFoundException) {
                // This gallery does not take it: try the next; with none, keep the camera usable.
            } catch (_: SecurityException) {
            }
        }
    }

    override fun onResume() {
        super.onResume()
        // Rawr 17U fork: opened as Android's camera (CameraIntentActivity): Photo, or Video for the video camera action.
        CameraIntentRequest.take()?.let { captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetCaptureMode(it)) }
        captureViewModel.foreground.resume(this)
        captureViewModel.setUiPresentationActive(true)
        // Rawr 17U fork: full screen (Settings > Display & Control): no status bar on the capture screen; a swipe
        // from the top shows it for a moment.
        androidx.core.view.WindowCompat.getInsetsController(window, window.decorView).let { bars ->
            bars.systemBarsBehavior = androidx.core.view.WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            val status = androidx.core.view.WindowInsetsCompat.Type.statusBars()
            if (com.rawr.camera.ui.DockLayout.fullscreen) bars.hide(status) else bars.show(status)
        }
        ringStart()
    }

    // Rawr 17U fork: the Leitzphone's ring (integration/LeitzRing.kt), read while the viewfinder is in front. Its
    // counts become what Settings > Display & Control > Focus ring chooses: the stock-camera zoom (Normal: about a
    // turn from 0.6x to 4.3x), manual focus (Normal: a turn across the whole range), EV / shutter / ISO (Normal: 12
    // steps a turn) or the tele's optics (Normal: half a turn from 75 to 100 mm).
    private var ringListener: android.hardware.SensorEventListener? = null
    private var ringCounts = 0f
    private var ringFocus = Float.NaN
    private var ringFocusAt = 0L

    private fun ringStart() {
        ringStop()
        val use = com.rawr.camera.integration.LeitzRing.use
        if (use == com.rawr.camera.integration.LeitzRing.Use.Off) return
        ringCounts = 0f
        ringListener = com.rawr.camera.integration.LeitzRing.listen(this) { d -> if (started) ringTurn(d) }
    }

    private fun ringStop() {
        com.rawr.camera.integration.LeitzRing.stop(this, ringListener)
        ringListener = null
    }

    private var ringLogAt = 0L
    private var scrollLogAt = 0L

    // Diagnostics: what else the ring sends (REL_WHEEL from its focus_ring_bridge input arrives as a scroll).
    override fun dispatchGenericMotionEvent(event: android.view.MotionEvent): Boolean {
        if (event.actionMasked == android.view.MotionEvent.ACTION_SCROLL) {
            val now = android.os.SystemClock.uptimeMillis()
            if (now - scrollLogAt > 250) {
                scrollLogAt = now
                android.util.Log.i("RawrGrip", "SCROLL device=\"${event.device?.name.orEmpty()}\" v=${event.getAxisValue(android.view.MotionEvent.AXIS_VSCROLL)} h=${event.getAxisValue(android.view.MotionEvent.AXIS_HSCROLL)}")
            }
        }
        return super.dispatchGenericMotionEvent(event)
    }

    private fun ringTurn(delta: Float) {
        val scale = com.rawr.camera.integration.LeitzRing.speed.scale
        val now = android.os.SystemClock.uptimeMillis()
        if (now - ringLogAt > 250) {
            ringLogAt = now
            android.util.Log.i("RawrGrip", "RING use=${com.rawr.camera.integration.LeitzRing.use} delta=$delta " +
                "reverse=${com.rawr.camera.integration.LeitzRing.reverse}")
        }
        // Counts per step at Normal; Fine doubles them, Fast halves them.
        fun steps(perStep: Float): Int {
            ringCounts += delta
            val n = (ringCounts / (perStep * scale)).toInt()
            ringCounts -= n * perStep * scale
            return n
        }
        when (com.rawr.camera.integration.LeitzRing.use) {
            com.rawr.camera.integration.LeitzRing.Use.Zoom ->
                if (stockZoomDigital()) {
                    gripStockZoom(Math.pow(STOCK_ZOOM_STEP, delta / (30.0 * scale)))
                } else {
                    // No digital zoom (RAW video, recording without Zoom while recording): the tele's optics move a
                    // millimetre at a time, elsewhere a quarter turn changes lens.
                    val state = captureViewModel.controller.state.value
                    val lens = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }
                    val tele = lens != null && com.rawr.camera.model.TeleOpticalZoom.supports(lens)
                    val n = steps(if (tele) 60f else 750f)
                    if (n != 0) repeat(kotlin.math.abs(n)) { gripLensesAndZoom(if (n > 0) 1 else -1, repeat = false) }
                }
            com.rawr.camera.integration.LeitzRing.Use.TeleZoom -> steps(60f).let { if (it != 0) gripZoom(it) }
            com.rawr.camera.integration.LeitzRing.Use.Ev -> steps(250f).let { if (it != 0) gripEvSteps(it) }
            com.rawr.camera.integration.LeitzRing.Use.Shutter ->
                steps(250f).let { if (it != 0) gripExposureSteps(com.rawr.camera.model.ExposureParameter.Shutter, it) }
            com.rawr.camera.integration.LeitzRing.Use.Iso ->
                steps(250f).let { if (it != 0) gripExposureSteps(com.rawr.camera.model.ExposureParameter.Iso, it) }
            com.rawr.camera.integration.LeitzRing.Use.Focus -> {
                val state = captureViewModel.controller.state.value
                val capability = state.capabilities.manualFocus
                if (!capability.supported) return
                val now = android.os.SystemClock.uptimeMillis()
                // From the last value the ring asked for while it turns (the state lags), else the focus shown.
                val from = if (now - ringFocusAt < 1000 && !ringFocus.isNaN()) ringFocus else state.focus.mfNormalized
                val to = (from + delta / (com.rawr.camera.integration.LeitzRing.COUNTS_PER_TURN * scale))
                    .coerceIn(capability.minNormalized, capability.maxNormalized)
                ringFocus = to
                ringFocusAt = now
                if (to != from) captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetManualFocus(to))
            }
            com.rawr.camera.integration.LeitzRing.Use.Off -> Unit
        }
    }

    override fun onUserLeaveHint() {
        captureViewModel.setUiPresentationActive(false)
        super.onUserLeaveHint()
    }

    override fun onPause() {
        ringStop()
        captureViewModel.setUiPresentationActive(false)
        captureViewModel.foreground.pause(this)
        super.onPause()
    }

    override fun onStop() {
        captureViewModel.foreground.pause(this)
        started = false
        com.rawr.camera.ui.ZoomDialBridge.zoomBy = null
        com.rawr.camera.ui.ZoomDialBridge.span = null
        voiceShutter?.stop()
        refreshAutoTrigger()
        watchRemote?.stop()
        com.rawr.camera.integration.GripUsbReader.stop(this)
        gripLeverStop()
        startGeneration++
        captureViewModel.stopPreviewAfterRecording()
        window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        super.onStop()
    }

    // Volume down is a hardware shutter: photo capture, or start/stop in video.
    // Held-key repeats are dropped so one press is one shot, and the key is
    // consumed so the system volume panel never appears over the viewfinder.
    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        when (keyCode) {
            // Rawr 17U fork: the Xiaomi Photography Kit grip (P1G) sends the camera key for its shutter (and focus for
            // the half press) and the zoom keys for its lever, as standard key events (the grip's keys in
            // utalpt/x17u-telezoom, Keys.java). The camera key shoots like volume down; the half press is taken so it
            // never opens the stock camera.
            KeyEvent.KEYCODE_CAMERA -> {
                if (started && event.repeatCount == 0) triggerShutter()
                return true
            }
            KeyEvent.KEYCODE_FOCUS -> {
                if (started && event.repeatCount == 0) gripListener.onHalfPress()
                return true
            }
            KeyEvent.KEYCODE_ZOOM_IN, KeyEvent.KEYCODE_ZOOM_OUT -> {
                val direction = if (keyCode == KeyEvent.KEYCODE_ZOOM_IN) 1 else -1
                val device = event.device?.name.orEmpty()
                if (event.repeatCount == 0) {
                    android.util.Log.i("RawrGrip", "ZOOM_KEY ${KeyEvent.keyCodeToString(keyCode)} device=\"$device\" source=0x${Integer.toHexString(event.source)}")
                }
                // Rawr 17U fork: the Leitzphone's ring also reaches the foreground camera as zoom keys (its
                // focus_ring_bridge input); Rawr reads the ring itself (LeitzRing), so those keys are dropped and the
                // ring does what Settings chooses, in the direction chosen there.
                if (device.contains("ring", ignoreCase = true) || device.contains("optical", ignoreCase = true)) return true
                if (started) {
                    if (com.rawr.camera.integration.GripSettings.lever == com.rawr.camera.integration.GripSettings.Lever.Zoom &&
                        stockZoomDigital()) {
                        gripStockZoom(if (direction > 0) STOCK_ZOOM_STEP else 1.0 / STOCK_ZOOM_STEP)
                    } else if (com.rawr.camera.integration.GripSettings.lever == com.rawr.camera.integration.GripSettings.Lever.Zoom ||
                        com.rawr.camera.integration.GripSettings.lever == com.rawr.camera.integration.GripSettings.Lever.LensesAndZoom) {
                        // Key events repeat on their own while the lever is held: a lens step only on the first.
                        if (event.repeatCount == 0) gripLensesAndZoom(direction, repeat = false) else gripZoom(direction)
                    } else {
                        gripZoom(direction)
                    }
                }
                return true
            }
        }
        if (keyCode != KeyEvent.KEYCODE_VOLUME_DOWN) return super.onKeyDown(keyCode, event)
        if (started && event.repeatCount == 0) triggerShutter()
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean = when (keyCode) {
        KeyEvent.KEYCODE_VOLUME_DOWN, KeyEvent.KEYCODE_CAMERA, KeyEvent.KEYCODE_FOCUS, KeyEvent.KEYCODE_ZOOM_IN,
        KeyEvent.KEYCODE_ZOOM_OUT -> true
        else -> super.onKeyUp(keyCode, event)
    }

    // Rawr 17U fork: the grip's zoom lever moves the tele's optics 1 mm per key event (the lever repeats while held),
    // 75 to 100 mm, on the lenses that carry the optical zoom; elsewhere it does nothing.
    private fun gripZoom(direction: Int) {
        val state = captureViewModel.controller.state.value
        val lens = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId } ?: return
        if (!com.rawr.camera.model.TeleOpticalZoom.supports(lens)) return
        val mm = (state.teleZoomMm + direction).coerceIn(
            com.rawr.camera.model.TeleOpticalZoom.MIN_MM, com.rawr.camera.model.TeleOpticalZoom.MAX_MM
        )
        if (mm != state.teleZoomMm) captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetTeleZoomMm(mm))
    }

    // Rawr 17U fork: the grip read over USB (GripUsbReader, ported from apos-fandango's Rawr X14U). The red button
    // records (in Photo it switches to Video first, a second press records) and the shutter shoots like volume down.
    // What each control does is chosen in Settings > Display & Control > Photography Kit (GripSettings). By default the dial
    // moves EV one step (1/3 EV) per click, right is +, and the lever zooms the tele's optics (a step, then repeats
    // while held, as the key events do); off the tele, or pushed wide at 75 mm, each press steps the lens bar one lens
    // (0.6 / 1x / tele, the variant each was last left on). Without USB permission the grip stays on the key events
    // above.
    private val gripHandler = android.os.Handler(android.os.Looper.getMainLooper())
    private var gripLeverDirection = 0
    private val gripLeverRepeat = object : Runnable {
        override fun run() {
            if (gripLeverDirection == 0 || !started) return
            if (com.rawr.camera.integration.GripSettings.lever == com.rawr.camera.integration.GripSettings.Lever.Zoom &&
                stockZoomDigital()) {
                gripStockZoom(if (gripLeverDirection > 0) STOCK_ZOOM_STEP else 1.0 / STOCK_ZOOM_STEP)
            } else {
                gripZoom(gripLeverDirection)
            }
            gripHandler.postDelayed(this, 60)
        }
    }

    // Rawr 17U fork: zoom like the stock camera (GripSettings.Lever.Zoom, Dial.Zoom). One zoom against the 23 mm main
    // camera runs across every optic: the ultra-wide from 0.6x with digital zoom up to 1x, the main camera from 1x up
    // to the tele, the tele's optics from 75 to 100 mm (3.2x to 4.3x), then digital zoom on the tele up to 28x of it (120x).
    // At each optic's own zoom the lens changes (the variant each optic was last left on, as on the lens bar), so the
    // picture jumps a little there, as the session changes. Without digital zoom (Settings > Capture > Pinch to zoom
    // off, or RAW video) only the lens changes and the tele's optics move. While recording the lens stays.
    private var stockZoom = 0.0
    private var stockZoomAt = 0L
    private var stockZoomDirection = 1  // +1 toward the tele, -1 toward the wide: the way the zoom last moved
    @Volatile private var lastInteractionAt = 0L

    // The front PIP / DUAL camera actually runs: the setting on, in Video with a non-RAW codec (CaptureViewfinder,
    // FrontPipOverlay). The setting alone left on in Photo restarted the camera after every switch (Dec 23 review).
    private fun frontPipRunning(state: com.rawr.camera.model.CaptureUiState): Boolean =
        com.rawr.camera.video.FrontPip.enabled && state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec != com.rawr.camera.video.VideoCodecSettings.Codec.Raw

    override fun onUserInteraction() {
        super.onUserInteraction()
        lastInteractionAt = android.os.SystemClock.uptimeMillis()
    }
    // Review 4: every move of a drag or a hold on a dial too, not only the finger going down.
    // A finger held still sends no moves (review 5): down until it lifts.
    @Volatile private var pointerDown = false
    override fun dispatchTouchEvent(ev: android.view.MotionEvent): Boolean {
        lastInteractionAt = android.os.SystemClock.uptimeMillis()
        when (ev.actionMasked) {
            android.view.MotionEvent.ACTION_DOWN -> pointerDown = true
            android.view.MotionEvent.ACTION_UP, android.view.MotionEvent.ACTION_CANCEL -> pointerDown = false
        }
        return super.dispatchTouchEvent(ev)
    }
    private var stockZoomSwitchTo: String? = null
    private var stockZoomResetLens: String? = null  // the optic to set back to 1x once a deferred switch is taken
    private var stockZoomResetAt = 0L
    private var stockZoomSwitchAt = 0L
    private var stockZoomPrewarm: String? = null
    private var stockZoomPrewarmAt = 0L
    // Rawr 17U fork (Dec 23, audit 10, zoom per lens): optics a switch left, and when; each goes back to 1x once none
    // of its frames is drawn (the viewfinder, the recording, its look-ahead), not at the tap.
    private val stockZoomLeftLenses = LinkedHashMap<String, Long>()
    // Audit 11: zooming out held at a boundary loses no movement: the factor the hold kept back is applied once the
    // lens on screen is gone (a flick lifted during the hold used to end on the wide lens cropped to the old base).
    private var stockZoomOwed = 1.0
    private var stockZoomOwedAt = 0L
    private var stockZoomLeftJob: kotlinx.coroutines.Job? = null
    private fun leaveLens(id: String) {
        stockZoomLeftLenses[id] = android.os.SystemClock.uptimeMillis()
        if (stockZoomLeftJob?.isActive == true) return
        stockZoomLeftJob = lifecycleScope.launch {
            try {
                leaveLensLoop()
            } finally {
                // Audit 11: the screen closed mid hand-over (the zoom per lens outlives it): the lenses left still
                // go back to 1x, as they would have once off screen.
                stockZoomLeftLenses.keys.toList().forEach { left ->
                    if (left != captureViewModel.controller.state.value.selectedLensId)
                        com.rawr.camera.settings.model.DigitalZoomSettings.set(left, 1f)
                }
                stockZoomLeftLenses.clear()
            }
        }
    }
    private suspend fun leaveLensLoop() {
        run {
            while (stockZoomLeftLenses.isNotEmpty()) {
                kotlinx.coroutines.delay(50)
                val selected = captureViewModel.controller.state.value.selectedLensId
                val now = android.os.SystemClock.uptimeMillis()
                stockZoomLeftLenses.entries.toList().forEach { (left, at) ->
                    if (left == selected) {
                        // Back in use by a tap (a return by the dial takes it off this list first): as before the
                        // zoom per lens, it starts at 1x, not at the zoom the dial gave it on the way out (audit 11).
                        stockZoomLeftLenses.remove(left)
                        com.rawr.camera.settings.model.DigitalZoomSettings.set(left, 1f)
                    } else if (now - at > 10_000L || !captureViewModel.previewCoordinator.digitalZoomLensDrawn(left)) {
                        stockZoomLeftLenses.remove(left)
                        com.rawr.camera.settings.model.DigitalZoomSettings.set(left, 1f)
                    }
                }
                if (stockZoomLeftLenses.isEmpty() && stockZoomOwed < 0.999) {
                    val owed = stockZoomOwed
                    stockZoomOwed = 1.0
                    if (now - stockZoomOwedAt < 1500L) gripStockZoom(owed)
                }
            }
        }
    }

    private class ZoomOptic(val base: Double, val lens: com.rawr.camera.model.LensCapability, val movable: Boolean) {
        val top: Double get() = if (movable) {
            base * com.rawr.camera.model.TeleOpticalZoom.MAX_MM / com.rawr.camera.model.TeleOpticalZoom.MIN_MM
        } else base
    }

    /** The optics in zoom order, each as the lens it is on now (the one in use, or the variant it was left on). */
    private fun stockZoomOptics(state: com.rawr.camera.model.CaptureUiState): List<ZoomOptic> {
        val lenses = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses)
            .filterNot { it.id.startsWith("Front", ignoreCase = true) || it.group.equals("front", ignoreCase = true) }
        val prefs = getSharedPreferences("rawr_lens_groups", MODE_PRIVATE)
        return lenses.groupBy { it.group.ifBlank { "lens:" + it.id } }.mapNotNull { (key, members) ->
            val lens = members.firstOrNull { it.id == state.selectedLensId }
                ?: members.firstOrNull { it.id == prefs.getString(key, null) } ?: members.first()
            val movable = com.rawr.camera.model.TeleOpticalZoom.supports(lens)
            // "0.6 Normal", "1x LOFIC", "3.2x 50MP": the zoom is the name's first word. A lens that moves the tele's
            // optics starts at 75 mm.
            val base = if (movable) com.rawr.camera.model.TeleOpticalZoom.MIN_MM / 23.4
            else (lens.id.substringBefore(' ').removeSuffix("x").toDoubleOrNull()
                ?: lens.displayName.trim().substringBefore(' ').removeSuffix("x").toDoubleOrNull())
            base?.takeIf { it > 0.0 }?.let { ZoomOptic(it, lens, movable) }
        }.sortedBy { it.base }
    }

    /**
     * Digital zoom can follow the lever: photo, or video before recording on HEVC / APV, with Pinch to zoom on. Without
     * it (RAW video, Pinch to zoom off) the lever works as "Lenses + tele zoom": a press changes lens at once instead of
     * zooming unseen up to the next lens.
     */
    private fun stockZoomDigital(): Boolean {
        val state = captureViewModel.controller.state.value
        val rawVideo = state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
        val recording = captureViewModel.recording.state.value.recording
        // While recording only a recording built to follow the zoom (Zoom while recording) takes it.
        return com.rawr.camera.settings.model.DigitalZoomSettings.enabled.value && !rawVideo &&
            (!recording || com.rawr.camera.integration.GripSettings.liveVideoZoom ||
                com.rawr.camera.settings.model.DigitalZoomSettings.whileRecording.value)
    }

    /** Where the stock zoom stands, for the on-screen zoom dial: the same span gripStockZoom moves in. */
    private fun stockZoomSpan(): com.rawr.camera.ui.ZoomSpan? {
        val state = captureViewModel.controller.state.value
        val optics = stockZoomOptics(state).let { all ->
            if (captureViewModel.recording.state.value.recording) all.filter {
                it.lens.id == state.selectedLensId || stockZoomFits(it.lens.id)
            } else all
        }
        if (optics.isEmpty()) return null
        val now = android.os.SystemClock.uptimeMillis()
        val recording = captureViewModel.recording.state.value.recording
        // Rawr 17U fork: with a seamless Lens switch the zoom may change lens while recording too, to the lenses
        // whose RAW fills the recording (as a tap); Classic keeps the lens in use.
        val pinned = recording && !stockZoomLensFree()
        val rawVideo = state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
        val digital = !rawVideo && stockZoomDigital()
        val switching = stockZoomSwitchTo != null && now - stockZoomSwitchAt < 1500
        val current = optics.firstOrNull { it.lens.id == (if (switching) stockZoomSwitchTo else state.selectedLensId) }
            ?: return null
        val zoom = if (now - stockZoomAt < 1500 && stockZoom > 0.0) stockZoom else {
            val optical = if (current.movable) current.base * state.teleZoomMm / com.rawr.camera.model.TeleOpticalZoom.MIN_MM
            else current.base
            optical * (if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.zoomOf(current.lens.id) else 1f)
        }
        val low = if (pinned) current.base else optics.first().base
        val high = (if (pinned) current.top else optics.last().top) *
            (if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.MAX.toDouble() else 1.0)
        val marks = if (pinned) listOf(current.base) else optics.map { it.base }
        return com.rawr.camera.ui.ZoomSpan(zoom.coerceIn(low, high), low, high, marks)
    }

    // Whether a lens's RAW fills the recording, asked once per lens and recording: the native check takes the camera's
    // lock, which a lens switch can hold, and the dial asks on every move.
    // Cleared as each recording starts and stops (recordingFitWatch in onCreate): stockZoomFits is only asked while
    // recording, so a lazy check kept one recording's answers for the next (4K, then Open Gate).
    private val stockZoomFitCache = HashMap<String, Boolean>()
    private var stockZoomFitRecording = false
    private fun stockZoomFits(lensId: String): Boolean {
        val recording = captureViewModel.recording.state.value.recording
        if (recording != stockZoomFitRecording) {
            stockZoomFitCache.clear()
            stockZoomFitRecording = recording
        }
        return stockZoomFitCache.getOrPut(lensId) { captureViewModel.previewCoordinator.videoLensFits(lensId) }
    }

    private fun stockZoomLensFree(): Boolean =
        com.rawr.camera.settings.model.LensSwitchSettings.mode.value != com.rawr.camera.settings.model.LensSwitchSettings.Mode.Classic &&
            com.rawr.camera.video.VideoCodecSettings.codec != com.rawr.camera.video.VideoCodecSettings.Codec.Raw

    private fun gripStockZoom(factor: Double) {
        val state = captureViewModel.controller.state.value
        val optics = stockZoomOptics(state).let { all ->
            if (captureViewModel.recording.state.value.recording) all.filter {
                it.lens.id == state.selectedLensId || stockZoomFits(it.lens.id)
            } else all
        }
        if (optics.isEmpty()) return
        val now = android.os.SystemClock.uptimeMillis()
        val recording = captureViewModel.recording.state.value.recording
        // Rawr 17U fork: with a seamless Lens switch the zoom may change lens while recording too, to the lenses
        // whose RAW fills the recording (as a tap); Classic keeps the lens in use.
        val pinned = recording && !stockZoomLensFree()
        val rawVideo = state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
        val digital = !rawVideo && stockZoomDigital()
        val switching = stockZoomSwitchTo != null && now - stockZoomSwitchAt < 1500
        val current = optics.firstOrNull { it.lens.id == (if (switching) stockZoomSwitchTo else state.selectedLensId) }
            ?: return  // the lens in use is not on the bar (front camera): nothing to zoom from
        // Where the zoom is: the last value asked for while the lever is in use (the state lags a lens change), else
        // what the lens in use shows.
        val from = if (now - stockZoomAt < 1500 && stockZoom > 0.0) stockZoom else {
            val optical = if (current.movable) current.base * state.teleZoomMm / com.rawr.camera.model.TeleOpticalZoom.MIN_MM
            else current.base
            optical * (if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.zoomOf(current.lens.id) else 1f)
        }
        val low = if (pinned) current.base else optics.first().base
        val high = (if (pinned) current.top else optics.last().top) *
            (if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.MAX.toDouble() else 1.0)
        var zoom = (from * factor).coerceIn(low, high)
        var target = if (pinned) current else optics.lastOrNull { it.base <= zoom * 1.0001 } ?: optics.first()
        if (factor > 1.0) stockZoomOwed = 1.0  // zooming in again: what the hold kept back is not wanted any more
        // Audit 11: the movable tele left from above 75 mm would cut from its optical zoom straight to the next lens:
        // its optics go back to 75 mm first (the dial holds at its base meanwhile), then the switch.
        if (!pinned && current.movable && zoom < current.base &&
            state.teleZoomMm > com.rawr.camera.model.TeleOpticalZoom.MIN_MM && from > current.base * 1.0001
        ) {
            zoom = current.base
            target = current
        }
        // Rawr 17U fork (Dec 23, audit 10, zoom per lens): the lens whose frames are on screen - one a switch left,
        // still drawn, else the lens in use - cannot show wider than its base. Until it is gone the dial waits just
        // past that boundary (video-freeze.md 5.2-A): the cut then lands on the field of view the old lens last
        // showed. Zooming in needs no wait: the old lens zooms digitally past its range until the next one is drawn.
        val perLens = digital && captureViewModel.previewCoordinator.zoomPerLens
        val leaving = if (!perLens || pinned) null else optics.firstOrNull {
            it.lens.id != current.lens.id && it.lens.id in stockZoomLeftLenses &&
                captureViewModel.previewCoordinator.digitalZoomLensDrawn(it.lens.id)
        }
        val onScreen = leaving ?: current
        val sticky = perLens && !pinned && target.base < onScreen.base && zoom < onScreen.base
        if (sticky) {
            val asked = zoom
            zoom = onScreen.base * 0.9998  // just past it: the target stays the wider lens (base <= zoom * 1.0001)
            if (asked < zoom) {
                stockZoomOwed = (stockZoomOwed * asked / zoom).coerceAtLeast(1e-3)
                stockZoomOwedAt = now
            }
            target = optics.lastOrNull { it.base <= zoom * 1.0001 } ?: optics.first()
        }
        stockZoom = zoom
        stockZoomAt = now
        if (factor != 1.0) stockZoomDirection = if (factor > 1.0) 1 else -1
        var rest = zoom / target.base
        if (target.movable) {
            val mm = Math.round(com.rawr.camera.model.TeleOpticalZoom.MIN_MM * rest).toInt()
                .coerceIn(com.rawr.camera.model.TeleOpticalZoom.MIN_MM, com.rawr.camera.model.TeleOpticalZoom.MAX_MM)
            if (mm != state.teleZoomMm) captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetTeleZoomMm(mm))
            rest /= mm.toDouble() / com.rawr.camera.model.TeleOpticalZoom.MIN_MM
            if (mm < com.rawr.camera.model.TeleOpticalZoom.MAX_MM) rest = 1.0  // the optics cover it, to the millimetre
        }
        // Rawr 17U fork: the zoom nears the next optic in the way it moves: that lens may start early, so the switch
        // to it is instant (Settings > Capture > Lens switch: keep last lens). Within 30% of its switch point.
        if (!recording && factor != 1.0 && !frontPipRunning(state)) {
            val at = optics.indexOf(target)
            val next = if (factor > 1.0) optics.getOrNull(at + 1)?.takeIf { zoom >= it.base * 0.7 }
                else optics.getOrNull(at - 1)?.takeIf { zoom <= target.base * 1.4 }
            if (next != null && (next.lens.id != stockZoomPrewarm || now - stockZoomPrewarmAt > 1000)) {
                stockZoomPrewarm = next.lens.id
                stockZoomPrewarmAt = now
                // '+': the zoom is heading there; in Video (one lens parks) it may replace the parked one (native).
                captureViewModel.controller.dispatch(com.rawr.camera.architecture.PrewarmLens("+" + next.lens.id))
            }
        }
        if (target.lens.id != current.lens.id) {
            // The next lens's zoom is in place before the lens changes: selected first, its first frames took the zoom
            // it was left with (1x: the 0.6x lens's whole width), then glided in to this one, a zoom out-in on every
            // switch (Dec 22 video, 4K60: x0.60 at the switch, then +20% over ~100 ms).
            // (The zoom collector runs inline on Main.immediate: each of these steps reaches the native side at once.)
            if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.set(target.lens.id, rest.toFloat())
            stockZoomSwitchTo = target.lens.id
            stockZoomSwitchAt = now
            captureViewModel.controller.dispatch(com.rawr.camera.architecture.SelectLens(target.lens.id))
            // The optic left behind goes back to 1x, as the stock camera does: after the switch, so the old lens's
            // frames don't glide back to 1x before the switch holds them; and only once the switch is taken (a
            // deferred one, during a burst, or a refused one would show that glide on the lens still in use).
            if (captureViewModel.controller.state.value.selectedLensId == target.lens.id) {
                if (digital) {
                    // Dec 23 (audit 10, zoom per lens): back to 1x only once its frames are gone (leaveLens).
                    if (perLens) leaveLens(current.lens.id)
                    else com.rawr.camera.settings.model.DigitalZoomSettings.set(current.lens.id, 1f)
                }
            } else {
                // Not taken yet (deferred while a burst runs, or refused): the lever keeps driving the lens in use,
                // and the one left goes back to 1x when the switch does happen (collector above).
                stockZoomSwitchTo = null
                if (digital) {
                    stockZoomResetLens = current.lens.id
                    stockZoomResetAt = now
                }
            }
        } else if (!switching) {
            stockZoomSwitchTo = null
        }
        if (digital) com.rawr.camera.settings.model.DigitalZoomSettings.set(target.lens.id, rest.toFloat())
        // Rawr 17U fork (Dec 23, audit 10): the lens still on screen (left by this switch or an earlier one) follows
        // the dial too, so its last frames match it (1x at its base: the sticky boundary above). The movable tele
        // sits at 75 mm there, so it is left alone.
        if (perLens) {
            val old = leaving ?: current.takeIf { it.lens.id != target.lens.id }
            if (old != null && old.lens.id != target.lens.id && !old.movable)
                com.rawr.camera.settings.model.DigitalZoomSettings.set(old.lens.id, (zoom / old.base).toFloat())
            stockZoomLeftLenses.remove(target.lens.id)  // picked again: not reset
        }
        android.util.Log.i(
            "RawrGrip",
            "STOCK_ZOOM zoom=%.2f lens=%s digital=%.2f switch=%b rec=%b mode=%s codec=%s sticky=%b onScreen=%s".format(
                java.util.Locale.ROOT, zoom, target.lens.id, if (digital) rest else 1.0, target.lens.id != current.lens.id, recording,
                state.captureMode, com.rawr.camera.video.VideoCodecSettings.codec, sticky, onScreen.lens.id
            )
        )
    }

    private fun gripLeverStop() {
        gripLeverDirection = 0
        gripHandler.removeCallbacks(gripLeverRepeat)
    }

    private val gripListener = object : com.rawr.camera.integration.GripUsbReader.Listener {
        override fun onDial(clicks: Int) {
            if (!started) return
            when (com.rawr.camera.integration.GripSettings.dial) {
                com.rawr.camera.integration.GripSettings.Dial.Ev -> gripEvSteps(clicks)
                com.rawr.camera.integration.GripSettings.Dial.Shutter ->
                    gripExposureSteps(com.rawr.camera.model.ExposureParameter.Shutter, clicks)
                com.rawr.camera.integration.GripSettings.Dial.Iso ->
                    gripExposureSteps(com.rawr.camera.model.ExposureParameter.Iso, clicks)
                com.rawr.camera.integration.GripSettings.Dial.Zoom ->
                    if (stockZoomDigital()) gripStockZoom(Math.pow(STOCK_ZOOM_CLICK, clicks.toDouble()))
                    else gripLensesAndZoom(if (clicks > 0) 1 else -1, repeat = false)
                com.rawr.camera.integration.GripSettings.Dial.TeleZoom -> gripZoom(clicks)
                com.rawr.camera.integration.GripSettings.Dial.Off -> Unit
            }
        }

        override fun onHalfPress() {
            if (started && com.rawr.camera.integration.GripSettings.halfPress == com.rawr.camera.integration.GripSettings.HalfPress.Focus) {
                captureViewModel.controller.dispatch(com.rawr.camera.architecture.Refocus)
            }
        }

        override fun onShutter() {
            if (started) triggerShutter()
        }

        override fun onRecord() {
            if (!started) return
            val mode = captureViewModel.controller.state.value.captureMode
            when (com.rawr.camera.integration.GripSettings.record) {
                com.rawr.camera.integration.GripSettings.Record.Record ->
                    if (mode == CaptureMode.Video) toggleVideoRecording()
                    else captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetCaptureMode(CaptureMode.Video))
                com.rawr.camera.integration.GripSettings.Record.SwitchMode ->
                    // Not while recording: the button never cuts a recording short.
                    if (!captureViewModel.recording.state.value.recording) captureViewModel.controller.dispatch(
                        com.rawr.camera.architecture.SetCaptureMode(
                            if (mode == CaptureMode.Video) CaptureMode.Photo else CaptureMode.Video
                        )
                    )
                com.rawr.camera.integration.GripSettings.Record.Off -> Unit
            }
        }

        override fun onLever(direction: Int) {
            gripLeverStop()
            if (direction == 0 || !started) return
            val setting = com.rawr.camera.integration.GripSettings.lever
            if (setting == com.rawr.camera.integration.GripSettings.Lever.Off) return
            if (setting == com.rawr.camera.integration.GripSettings.Lever.Zoom && stockZoomDigital()) {
                gripLeverDirection = direction
                gripStockZoom(if (direction > 0) STOCK_ZOOM_STEP else 1.0 / STOCK_ZOOM_STEP)
                gripHandler.postDelayed(gripLeverRepeat, 60)
                return
            }
            gripLensesAndZoom(direction, repeat = true, lenses = setting != com.rawr.camera.integration.GripSettings.Lever.ZoomOnly)
        }
    }

    /**
     * "Lenses + tele zoom": on the tele the optics move (held: a step, then repeats), elsewhere or pushed wide at 75 mm
     * the lens bar steps one lens. While recording the lens stays.
     */
    private fun gripLensesAndZoom(direction: Int, repeat: Boolean, lenses: Boolean = true) {
        val state = captureViewModel.controller.state.value
        val lens = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }
        val tele = lens != null && com.rawr.camera.model.TeleOpticalZoom.supports(lens)
        if (!tele || (direction < 0 && state.teleZoomMm <= com.rawr.camera.model.TeleOpticalZoom.MIN_MM)) {
            if (lenses && !captureViewModel.recording.state.value.recording) gripLensStep(direction)
            return
        }
        gripZoom(direction)
        if (repeat) {
            gripLeverDirection = direction
            gripHandler.postDelayed(gripLeverRepeat, 300)
        }
    }

    /** The lens bar one optic up (+1) or down (-1), front camera left out; the variant that optic was last left on. */
    private fun gripLensStep(direction: Int) {
        val state = captureViewModel.controller.state.value
        val lenses = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses)
            .filterNot { it.id.startsWith("Front", ignoreCase = true) || it.group.equals("front", ignoreCase = true) }
        val groups = lenses.groupBy { it.group.ifBlank { "lens:" + it.id } }.toList()
        val current = groups.indexOfFirst { (_, members) -> members.any { it.id == state.selectedLensId } }
        if (current < 0) return
        val (key, members) = groups.getOrNull(current + direction) ?: return
        // LensGroupSelector keeps the variant each group was last left on here.
        val remembered = getSharedPreferences("rawr_lens_groups", MODE_PRIVATE).getString(key, null)
        val target = members.firstOrNull { it.id == remembered } ?: members.first()
        captureViewModel.controller.dispatch(com.rawr.camera.architecture.SelectLens(target.id))
    }

    /**
     * Shutter or ISO about 1/3 EV per click (their lists are much finer), right is longer / higher. Locks that axis
     * first when it is on auto, as editing it on screen does (CompactExposureControl.ensureLocked).
     */
    private fun gripExposureSteps(parameter: com.rawr.camera.model.ExposureParameter, clicks: Int) {
        val state = captureViewModel.controller.state.value
        val capability = state.capabilities.capabilityFor(parameter)
        val locked = com.rawr.camera.architecture.CaptureTransitions.isParameterLocked(state, parameter)
        if (!locked) {
            com.rawr.camera.architecture.CaptureTransitions.lockModeFor(
                parameter, state.exposureControl.mode, state.capabilities.supportedExposureModes
            )?.let { captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetExposureMode(it)) } ?: return
        }
        val requested = if (parameter == com.rawr.camera.model.ExposureParameter.Shutter) {
            state.exposureControl.requestedShutterId
        } else {
            state.exposureControl.requestedIsoId
        }
        val applied = if (parameter == com.rawr.camera.model.ExposureParameter.Shutter) {
            state.exposureApplied.shutter
        } else {
            state.exposureApplied.iso
        }
        // On auto the requested value is stale: start from what the camera is using. Clicks closer together than the
        // state updates start from the last value the dial asked for, so none is lost.
        val pending = gripPendingExposure?.takeIf {
            it.first == parameter && android.os.SystemClock.uptimeMillis() - it.third < 1500 &&
                capability.indexOf(it.second) >= 0
        }?.second
        val currentId = pending ?: (if (locked) requested else applied?.sourceCandidateId ?: requested)
        val index = capability.indexOf(currentId)
        if (index < 0) return
        fun value(id: String): Double? = id.substringAfter(':', "").toDoubleOrNull()?.takeIf { it > 0.0 }
        val current = value(currentId)
        val next = if (current == null) {
            (index + clicks).coerceIn(0, capability.candidates.lastIndex)
        } else {
            val target = Math.log(current) / Math.log(2.0) + clicks / 3.0
            val best = capability.candidates.indices.minByOrNull { i ->
                value(capability.candidates[i].id)?.let { Math.abs(Math.log(it) / Math.log(2.0) - target) } ?: Double.MAX_VALUE
            } ?: index
            // At least one candidate along, so a coarse list still moves.
            if (best == index) (index + clicks).coerceIn(0, capability.candidates.lastIndex) else best
        }
        if (next == index && locked) return
        val nextId = capability.candidates[next].id
        gripPendingExposure = Triple(parameter, nextId, android.os.SystemClock.uptimeMillis())
        captureViewModel.controller.dispatch(com.rawr.camera.architecture.SetExposureCandidate(parameter, nextId))
    }

    /** The last value the dial asked for (axis, candidate id, uptime ms): see gripExposureSteps. */
    private var gripPendingExposure: Triple<com.rawr.camera.model.ExposureParameter, String, Long>? = null

    private fun gripEvSteps(clicks: Int) {
        val state = captureViewModel.controller.state.value
        val ev = state.capabilities.ev
        val pending = gripPendingExposure?.takeIf {
            it.first == com.rawr.camera.model.ExposureParameter.Ev && android.os.SystemClock.uptimeMillis() - it.third < 1500 &&
                ev.indexOf(it.second) >= 0
        }?.second
        val index = ev.indexOf(pending ?: state.exposureControl.requestedEvId)
        if (index < 0) return
        val next = (index + clicks).coerceIn(0, ev.candidates.lastIndex)
        if (next == index) return
        gripPendingExposure = Triple(com.rawr.camera.model.ExposureParameter.Ev, ev.candidates[next].id, android.os.SystemClock.uptimeMillis())
        captureViewModel.controller.dispatch(
            com.rawr.camera.architecture.SetExposureCandidate(
                com.rawr.camera.model.ExposureParameter.Ev, ev.candidates[next].id
            )
        )
    }

    private fun triggerShutter() {
        if (captureViewModel.controller.state.value.captureMode == CaptureMode.Video) {
            toggleVideoRecording()
        } else if (com.rawr.camera.night.NightSettings.modeOn.value) {
            // NIGHT (from apos-fandango's rawr-xiaomi14u): a shutter key takes the planned shot, or stops a run going
            // (the frames in are merged).
            captureViewModel.controller.dispatch(com.rawr.camera.night.NightControl.pressAction())
        } else if (com.rawr.camera.pano.PanoMode.press()) {
            // Rawr 17U fork: PANO - a shutter key starts or ends the set.
        } else if (com.rawr.camera.burst.BurstDrive.on.value) {
            // Rawr 17U fork: DRIVE on BURST: a shutter key starts the burst, or stops the one running.
            com.rawr.camera.burst.BurstDrive.shutterAction()?.let { captureViewModel.controller.dispatch(it) }
                ?: com.rawr.camera.burst.BurstDrive.press()
        } else {
            captureViewModel.controller.dispatch(TriggerCapture)
        }
    }

    private fun toggleVideoRecording() {
        val state = captureViewModel.recording.state.value
        if (state.recording || captureViewModel.controller.state.value.selfTimerRemainingMs != null ||
            checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
        ) {
            captureViewModel.recording.toggle()
        } else {
            captureViewModel.recording.permissionTicket()?.let(microphoneRecordingPermission::request)
        }
    }

    private companion object {
        const val EXTRA_CAMERA_ID = "camera_id"
        // Zoom like the stock camera: 2% per lever repeat (60 ms: 0.6x to 4.3x in about 6 s held), 6% per dial click.
        const val STOCK_ZOOM_STEP = 1.02
        const val STOCK_ZOOM_CLICK = 1.06
        // Parked lenses stop after this long without a touch or a zoom (not while recording).
        const val PARKED_IDLE_MS = 20_000L
        const val PARKED_IDLE_TOUCH_GRACE_MS = 3_000L
        const val PARKED_IDLE_NO_PREWARM_MS = 5_000L
        const val STOCK_ZOOM_RESET_WINDOW_MS = 10_000L
        const val PARKED_IDLE_LENS = "-idle"  // native NativeCameraController.prewarmLens: stop the parked lenses
        const val EXTRA_CAMERA_ROUTE = "camera_route"
        const val EXTRA_DIAGNOSTIC_MODE = "diagnostic_mode"
        const val EXTRA_CPU_RAW_COPY_PROBE_FRAMES = "cpu_raw_copy_probe_frames"
        const val EXTRA_RAW_STILL_CAPTURE_ONCE = "raw_still_capture_once"
        const val EXTRA_COLOR_MODE = "color_mode"
        const val EXTRA_HIGHLIGHT_REPLAY_ONCE = "highlight_replay_once"
        const val EXTRA_HIGHLIGHT_REPLAY_INPUT = "highlight_replay_input"
    }
}
