package com.rawr.camera.settings.ui

import androidx.compose.runtime.Composable
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.mutableStateOf
import com.rawr.camera.storage.launchPicker
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import com.rawr.camera.settings.architecture.SetVideoEncoder
import com.rawr.camera.settings.architecture.SettingsDispatch
import com.rawr.camera.settings.model.KeyframeInterval
import com.rawr.camera.settings.model.SettingsUiState
import com.rawr.camera.settings.model.VideoAudioCodec
import com.rawr.camera.settings.model.VideoAudioRoute
import com.rawr.camera.settings.model.VideoAudioSource
import com.rawr.camera.settings.model.VideoBitrateMode
import com.rawr.camera.settings.model.VideoEncoderConfig
import com.rawr.camera.video.VideoCodecSettings
import com.rawr.camera.video.VideoEncoderCapabilities
import com.rawr.camera.video.VideoResolutionMode

@Composable
internal fun VideoEncoderSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    val encoder = state.values.videoEncoder
    val set: (VideoEncoderConfig) -> Unit = { dispatch.invoke(SetVideoEncoder(it)) }
    val supportedModes = remember { VideoEncoderCapabilities.supportedBitrateModes }
    val maxBitrateMbps = remember { VideoEncoderCapabilities.maxBitrateMbps }
    val context = androidx.compose.ui.platform.LocalContext.current
    val unprocessedSupported = remember { com.rawr.camera.video.VideoAudioInput.supportsUnprocessed(context) }
    val bFramesProduced = remember { com.rawr.camera.video.EncoderObservations.bFramesProduced(context) }
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("VideoEncoder")) {
        SettingsGroup(
            title = "Video",
            description = "Encoder settings apply to the next recording. Some HEVC encoders ignore B-frame limits; the recording monitor shows the actual GOP."
        ) {
            SettingsRow(
                "Aspect ratio",
                value = encoder.aspect.label,
                supportingText = "Pick it from the aspect button in the video top bar. A centred crop of 1080p, 4K or " +
                    "Open Gate; with the phone upright the video and the crop are upright too."
            )
            SettingDivider()
            SettingsRow(
                "Bit depth"
            )
            if (state.values.videoLogEnabled) SettingsRow("10-bit", value = "Required by LOG")
            else CompactChoiceRow(listOf(10, 8), encoder.bitDepth, { "$it-bit" }) { set(encoder.copy(bitDepth = it)) }
            // Rawr 17U fork: HEVC or APV (VideoCodecSettings), on phones with a hardware APV encoder.
            val apvSupported = remember { com.rawr.camera.video.VideoCodecSettings.hasHardwareApvEncoder() }
            val codecs = VideoCodecSettings
            val apvOn = apvSupported && codecs.codec == VideoCodecSettings.Codec.Apv
            val rawOn = codecs.codec == VideoCodecSettings.Codec.Raw
            run {
                SettingDivider()
                SettingsRow(
                    "Codec",
                    value = codecs.codec.label,
                    supportingText = (if (apvSupported) "APV (Advanced Professional Video): 4:2:2 10-bit, every frame " +
                        "a key frame, on this phone's hardware encoder - for grading and editing. Files are large " +
                        "(4K60 about 14 GB a minute) and open in DaVinci Resolve, FFmpeg and Klipp.\n" else "") +
                        (if (codecs.hasHardwareDolbyVisionEncoder()) "DV (testing): Dolby Vision 8.4 - HEVC with an HLG " +
                            "picture plus the phone encoder's Dolby Vision data; players without Dolby Vision show the " +
                            "HLG. Picking DV turns LOG on with HLG ODRT (or HDR HLG if in use); turning LOG off or " +
                            "picking another profile goes back to HEVC.\n" else "") +
                        "RAW (testing): the sensor's frames as the lens reads them (Open Gate on a 4:3 lens), " +
                        "losslessly compressed, with the sound, to one .rraw file in Documents/Rawr RAW - about " +
                        "11 GB a minute at 4096x3072 30 fps. At 60 fps it records 3408x2560 (the 4:3 Open Gate area of the " +
                        "60 fps sensor mode), about 17 GB a minute: the phone's storage keeps up for about 2 minutes in a row, " +
                        "then needs a few minutes' pause (BUFFER next to REC warns before frames are lost). 30 fps keeps up: " +
                        "a 20-minute take (205 GB) lost no frame. " +
                        "Convert a clip to CinemaDNG (a folder of DNGs and a WAV) below."
                )
                CompactChoiceRow(VideoCodecSettings.available(), codecs.codec, { it.label }) { codecs.setCodec(context, it) }
            }
            if (rawOn) {
                SettingDivider()
                SettingsRow("RAW video", value = "Lossless JPEG (LJ92), no bitrate to set",
                    supportingText = "The bit depth, bitrate, LOG and look settings below are for HEVC and APV; " +
                        "RAW keeps the sensor data as it is.")
                RawVideoConvertRows()
            } else if (apvOn) {
                SettingDivider()
                SettingsRow(
                    "APV bitrate",
                    value = "4K30 ${codecs.apvMbps(3840, 2160, 30)} · 4K60 ${codecs.apvMbps(3840, 2160, 60)} Mbps",
                    supportingText = "In bits per pixel per frame, so it follows the size and frame rate (1080p, 4K, " +
                        "Open Gate). 3.7 is about the rate APV records at through the camera app's encoder; at most " +
                        "2.1 Gb/s. The encoder uses less when the picture needs less."
                )
                StandaloneNumericSliderRow(
                    identity = "apv_bpp",
                    label = "Bits per pixel",
                    minimum = VideoCodecSettings.MIN_BPP,
                    maximum = VideoCodecSettings.MAX_BPP,
                    step = 0.1f,
                    decimals = 1,
                    value = codecs.apvBpp,
                    defaultValue = VideoCodecSettings.DEFAULT_BPP,
                    unit = " bpp"
                ) { codecs.setApvBpp(context, it) }
            } else {
                SettingDivider()
                SettingsRow("Bitrate mode")
                CompactChoiceRow(
                    VideoBitrateMode.entries.filter { it.wireValue in supportedModes || it == encoder.bitrateMode },
                    encoder.bitrateMode,
                    { it.label }
                ) { set(encoder.copy(bitrateMode = it)) }
                VideoResolutionMode.entries.forEach { mode ->
                    SettingDivider()
                    StandaloneNumericSliderRow(
                        identity = "video_bitrate_${mode.name}",
                        label = "${mode.label} bitrate",
                        minimum = VideoEncoderConfig.MIN_BITRATE_MBPS.toFloat(),
                        maximum = maxBitrateMbps.toFloat(),
                        step = 1f,
                        decimals = 0,
                        value = encoder.bitrateMbps(mode).toFloat(),
                        defaultValue = VideoEncoderConfig().bitrateMbps(mode).toFloat(),
                        unit = " Mbps",
                        enabled = encoder.bitrateMode != VideoBitrateMode.Cq
                    ) { set(encoder.withBitrateMbps(mode, it.toInt())) }
                }
                SettingDivider()
                val interval = encoder.keyframeInterval
                val frames = interval.frames(30)
                SettingsRow(
                    "I-frame interval",
                    value = if (frames <= 1) "Every frame"
                    else "${if (interval.wireValue == 1) "0.5" else "${interval.wireValue / 2}"} s · ${interval.frames(24)} / $frames frames"
                )
                CompactChoiceRow(KeyframeInterval.entries, interval, { it.label }) {
                    set(encoder.copy(keyframeInterval = it))
                }
                SettingDivider()
                if (frames <= 1) SettingsRow("Max B-frames", value = "Off with All-I")
                else {
                    SettingsRow(
                        "Max B-frames",
                        value = if (encoder.maxBFrames < 0) "Auto" else "${encoder.maxBFrames}",
                        supportingText = if (bFramesProduced == false && encoder.maxBFrames != 0)
                            "This phone's encoder made no B-frames in your last recording; it records I and P frames only." else null
                    )
                    CompactChoiceRow(
                        VideoEncoderConfig.MAX_B_FRAME_CHOICES,
                        encoder.maxBFrames,
                        { if (it < 0) "Auto" else "$it" }
                    ) { set(encoder.copy(maxBFrames = it)) }
                }
                SettingDivider()
                SettingsRow("GOP at 30 fps", value = VideoEncoderConfig.gopPattern(frames, encoder.maxBFrames))
            }
        }
        RecordingDndGroup()
        FrontCameraGroup()
        ShutterReadoutGroup()
        StabilisationGroup()
        if (com.rawr.camera.BuildConfig.DEBUG) StabilisationLabGroup()
        SettingsGroup(
            title = "Motion data",
            description = "For stabilising in Gyroflow afterwards. With OIS on, the lens moves on its own and the result " +
                "is less exact."
        ) {
            SettingsSwitchRow(
                title = "Gyroflow gyro log",
                checked = encoder.gyroflowLog,
                supportingText = "Records the gyroscope and accelerometer (about 200 Hz) into a .gcsv file named like the " +
                    "video. Videos in DCIM get it in Download/RAWR/Gyroflow; in a folder you picked it sits beside " +
                    "the video, where Gyroflow loads it by itself. RAW video: beside the .rraw, and in its CinemaDNG folder.",
                testTag = SettingsTestTags.row("VideoEncoder", "gyroflow_log")
            ) { set(encoder.copy(gyroflowLog = it)) }
        }
        SettingsGroup(
            title = "Audio",
            description = "48 kHz. PCM records uncompressed audio in a .mov; AAC records a smaller .mp4. " +
                "Stereo falls back to mono if the microphone can't do stereo. " +
                "Gain is digital: Android has no analog mic gain. Watch the MIC meter; the lamp turns red on clipping."
        ) {
            SettingsRow("Codec", value = encoder.audioCodec.label)
            CompactChoiceRow(VideoAudioCodec.entries, encoder.audioCodec, { it.label }) {
                set(encoder.copy(audioCodec = it))
            }
            SettingDivider()
            SettingsRow("Source", value = encoder.audioSource.label)
            CompactChoiceRow(
                VideoAudioSource.entries.filter {
                    it != VideoAudioSource.Unprocessed || unprocessedSupported || it == encoder.audioSource
                },
                encoder.audioSource,
                { it.label }
            ) { set(encoder.copy(audioSource = it)) }
            SettingDivider()
            SettingsRow("Input", value = encoder.audioRoute.label)
            CompactChoiceRow(VideoAudioRoute.entries, encoder.audioRoute, { it.label }) {
                set(encoder.copy(audioRoute = it))
            }
            SettingDivider()
            StandaloneNumericSliderRow(
                identity = "video_audio_gain",
                label = "Gain",
                minimum = VideoEncoderConfig.MIN_AUDIO_GAIN_DB.toFloat(),
                maximum = VideoEncoderConfig.MAX_AUDIO_GAIN_DB.toFloat(),
                step = 1f,
                decimals = 0,
                value = encoder.audioGainDb.toFloat(),
                defaultValue = 0f,
                valueFormatter = { if (it.toInt() == 0) "0 dB" else "%+d dB".format(it.toInt()) }
            ) { set(encoder.copy(audioGainDb = it.toInt())) }
            SettingDivider()
            SettingsRow("Low cut", value = if (encoder.audioLowCutHz == 0) "Off" else "${encoder.audioLowCutHz} Hz")
            CompactChoiceRow(VideoEncoderConfig.AUDIO_LOW_CUT_HZ, encoder.audioLowCutHz, { if (it == 0) "Off" else "$it Hz" }) {
                set(encoder.copy(audioLowCutHz = it))
            }
            SettingDivider()
            SettingsRow("Channels", value = if (encoder.audioChannels == 1) "Mono" else "Stereo")
            CompactChoiceRow(listOf(2, 1), encoder.audioChannels, { if (it == 1) "Mono" else "Stereo" }) {
                set(encoder.copy(audioChannels = it))
            }
            if (!encoder.audioCodec.isPcm) {
                SettingDivider()
                SettingsRow("Bitrate", value = "${encoder.audioBitrateKbps} kbps")
                CompactChoiceRow(VideoEncoderConfig.AUDIO_BITRATES_KBPS, encoder.audioBitrateKbps, { "$it" }) {
                    set(encoder.copy(audioBitrateKbps = it))
                }
            }
        }
    }
}

/** Rawr 17U fork: the video shutter read as a speed (default) or as an angle (itzdfplayer's request). */
@Composable
private fun ShutterReadoutGroup() {
    val context = androidx.compose.ui.platform.LocalContext.current
    androidx.compose.runtime.remember { com.rawr.camera.settings.model.VideoShutterDisplaySettings.load(context) }
    SettingsGroup(title = "Shutter") {
        SettingsSwitchRow(
            title = "Shutter as an angle",
            checked = com.rawr.camera.settings.model.VideoShutterDisplaySettings.showAngle,
            supportingText = "In video the shutter reads as an angle (180° is half the frame time) instead of a " +
                "speed (1/48 at 24 fps). The choices are the same.",
            testTag = SettingsTestTags.row("VideoEncoder", "shutter_angle")
        ) { com.rawr.camera.settings.model.VideoShutterDisplaySettings.update(it) }
    }
}

/** Rawr 17U fork: the FRONT button beside the record button (FrontPip): the front camera in the video. */
@Composable
private fun FrontCameraGroup() {
    val context = androidx.compose.ui.platform.LocalContext.current
    androidx.compose.runtime.remember { com.rawr.camera.video.FrontPip.load(context) }
    SettingsGroup(
        title = "Front camera",
        description = "The front camera recorded inside the video at the same time, as the stock camera's dual video: " +
            "PIP, a box in the top right corner, or DUAL, half the picture. HEVC and APV, not RAW video. The scopes " +
            "are hidden while it is on."
    ) {
        SettingsSwitchRow(
            title = "FRONT button",
            checked = com.rawr.camera.video.FrontPip.buttonEnabled,
            supportingText = "Shows a FRONT button beside the record button: a tap changes OFF, PIP and DUAL.",
            testTag = SettingsTestTags.row("VideoEncoder", "front_camera_button")
        ) {
            com.rawr.camera.video.FrontPip.setButtonEnabled(context, it)
        }
    }
}

/** 17U: Do Not Disturb for the length of a recording. */
@Composable
private fun RecordingDndGroup() {
    val context = androidx.compose.ui.platform.LocalContext.current
    var enabled by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.RecordingDnd.enabled(context))
    }
    var granted by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.RecordingDnd.accessGranted(context))
    }
    androidx.lifecycle.compose.LifecycleResumeEffect(Unit) {
        granted = com.rawr.camera.video.RecordingDnd.accessGranted(context)
        onPauseOrDispose { }
    }
    SettingsGroup(
        title = "While recording",
        description = "Notification banners drawn over the viewfinder can cost a frame or two."
    ) {
        SettingsSwitchRow(
            title = "Do not disturb",
            checked = enabled,
            supportingText = if (enabled && !granted)
                "Needs Do Not Disturb access: allow Rawr in the list that opened (switch off and on to open it again)."
            else
                "Turns on Do Not Disturb (your priority rules) when recording starts and restores it when it " +
                    "stops. Left alone if Do Not Disturb is already on.",
            testTag = SettingsTestTags.row("VideoEncoder", "dnd_while_recording")
        ) {
            enabled = it
            com.rawr.camera.video.RecordingDnd.setEnabled(context, it)
            if (it && !com.rawr.camera.video.RecordingDnd.accessGranted(context))
                com.rawr.camera.video.RecordingDnd.requestAccess(context)
        }
    }
}

/** Debug builds: the experimental stabiliser parts, switchable without adb (geometry/StabilizerTuning.h). */
@Composable
private fun StabilisationLabGroup() {
    val context = androidx.compose.ui.platform.LocalContext.current
    var lab by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.StabilizerSensor.lab(context))
    }
    var effective by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf<com.rawr.camera.video.StabilizerSensor.Companion.Lab?>(null)
    }
    androidx.lifecycle.compose.LifecycleResumeEffect(Unit) {
        com.rawr.camera.video.StabilizerSensor.pushLab(context)
        effective = com.rawr.camera.video.StabilizerSensor.effectiveLab(context)
        onPauseOrDispose { }
    }
    fun update(next: com.rawr.camera.video.StabilizerSensor.Companion.Lab) {
        lab = next
        com.rawr.camera.video.StabilizerSensor.setLab(context, next)
        effective = com.rawr.camera.video.StabilizerSensor.effectiveLab(context)
    }
    val used = effective
    SettingsGroup(
        title = "Stabilisation lab",
        description = "Test build only. Experimental parts of the gyro stabilisation and video exposure, for " +
            "comparing clips. " +
            "Stabiliser values are fixed for each recording when it starts." +
            if (used != null && used != lab) " Some values are overridden by adb (debug.rawr.stab_* or " +
                "video_ae_fast properties): " +
                "the stabiliser uses ${labSummary(used)}." else ""
    ) {
        SettingsSwitchRow(
            title = "Wide roll correction",
            checked = lab.wideRoll,
            supportingText = "Without Level horizon, lets the frame counter-rotate up to about 4.6 degrees " +
                "instead of about 1.1, so walking sway is removed. Off is the previous behaviour.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_wide_roll")
        ) { update(lab.copy(wideRoll = it)) }
        SettingDivider()
        SettingsRow(
            "Look-ahead",
            value = if (lab.lookaheadFrames == 0) "Off" else "${lab.lookaheadFrames} frames",
            supportingText = "Smooths each frame with the motion of the next 0.15 s, like stock cameras do: pans " +
                "start and stop more gently. While recording, the picture (viewfinder too) runs that many frames " +
                "behind; when you stop, the frames still held are finished, so the clip keeps its end. Each held " +
                "frame takes about 25 MB at 4K. 10 covers the window at 60 fps; 20 is for 120 fps."
        )
        CompactChoiceRow(
            com.rawr.camera.video.StabilizerSensor.LOOKAHEAD_CHOICES,
            lab.lookaheadFrames,
            { if (it == 0) "Off" else "$it" }
        ) { update(lab.copy(lookaheadFrames = it)) }
        SettingDivider()
        SettingsRow(
            "Look-ahead window",
            value = "${lab.lookaheadCapMs} ms",
            supportingText = "How far ahead each frame is smoothed (at most the frames held: 10 frames at 60 fps " +
                "is 167 ms, 20 is 333 ms). Longer starts pans earlier and evens out more shake."
        )
        CompactChoiceRow(
            com.rawr.camera.video.StabilizerSensor.LOOKAHEAD_CAP_CHOICES,
            lab.lookaheadCapMs,
            { "$it" }
        ) { update(lab.copy(lookaheadCapMs = it)) }
        SettingDivider()
        SettingsRow(
            "Stabilisation crop",
            value = if (lab.cropZoom == 0f) "Mode default" else "%.2fx".format(lab.cropZoom),
            supportingText = "Extra zoom that leaves room to move the frame in. More room means less sliding at " +
                "the edges and fewer moments where the shake gets through; stock cameras crop about 1.2x. " +
                "Default is Standard 1.20x, Strong 1.25x."
        )
        CompactChoiceRow(
            com.rawr.camera.video.StabilizerSensor.CROP_CHOICES,
            lab.cropZoom,
            { if (it == 0f) "Mode" else "%.2f".format(it) }
        ) { update(lab.copy(cropZoom = it)) }
        SettingDivider()
        SettingsRow(
            "Gyro timing offset",
            value = "${lab.gyroOffsetUs / 1000} ms",
            supportingText = "Shifts which gyro reading goes with each frame (+ uses later readings). Leave at 0 " +
                "until it is measured from a diagnostic log; adb: debug.rawr.stab_gyro_offset_us."
        )
        CompactChoiceRow(
            com.rawr.camera.video.StabilizerSensor.GYRO_OFFSET_CHOICES,
            lab.gyroOffsetUs,
            { "${it / 1000}" }
        ) { update(lab.copy(gyroOffsetUs = it)) }
        SettingDivider()
        SettingsSwitchRow(
            title = "Stabilisation diagnostic log",
            checked = lab.diagLog,
            supportingText = "Saves <video>.stab.csv in Download/RAWR/Gyroflow with every gyro reading, every " +
                "frame's timing and the correction applied to it, for measuring the stabiliser offline. About " +
                "5 MB per minute.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_diag_log")
        ) { update(lab.copy(diagLog = it)) }
        SettingDivider()
        SettingsSwitchRow(
            title = "OIS diagnostic log",
            checked = lab.oisDiagnostics,
            supportingText = "Writes the camera's OIS vendor data to logcat (tag RawrOisDiag), once a second.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_ois_diag")
        ) { update(lab.copy(oisDiagnostics = it)) }
        SettingDivider()
        SettingsSwitchRow(
            title = "Responsive video exposure",
            checked = lab.videoAeResponsive,
            supportingText = "Rawr AE in video: follows your AE speed instead of always Slow, darkens the sensor at " +
                "once when the scene brightens (the picture still fades smoothly, but highlights no longer blow " +
                "out during the fade) and settles the tone curve with the exposure. Off is the previous behaviour.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_video_ae")
        ) { update(lab.copy(videoAeResponsive = it)) }
    }
}

private fun labSummary(lab: com.rawr.camera.video.StabilizerSensor.Companion.Lab): String =
    "wide roll ${if (lab.wideRoll) "on" else "off"}, look-ahead " +
        "${if (lab.lookaheadFrames == 0) "off" else "${lab.lookaheadFrames}"}, window ${lab.lookaheadCapMs} ms, " +
        "gyro offset ${lab.gyroOffsetUs / 1000} ms, OIS log ${if (lab.oisDiagnostics) "on" else "off"}, " +
        "responsive exposure ${if (lab.videoAeResponsive) "on" else "off"}"

/** Gyro stabilisation: gyro integrator and shake track from apos-fandango's Rawr X14U; the rest is this fork's. */
@Composable
private fun StabilisationGroup() {
    val context = androidx.compose.ui.platform.LocalContext.current
    var mode by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableIntStateOf(com.rawr.camera.video.StabilizerSensor.mode(context))
    }
    var levelHorizon by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.StabilizerSensor.levelHorizon(context))
    }
    var imageStab by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.StabilizerSensor.imageStab(context))
    }
    SettingsGroup(
        title = "Stabilisation",
        description = "3D gyro stabilisation with sub-pixel perspective warp and rolling-shutter compensation " +
            "(gyro tracking from apos-fandango's Rawr X14U). Stabilises pitch, yaw and roll inside the sensor's spare " +
            "area. Open Gate records a crop while it is on (Standard 3712x2784, Strong 3328x2496 on the main lens, " +
            "pixels kept 1:1); off, Open Gate records the whole sensor. Don't stabilise the video again in Gyroflow."
    ) {
        SettingsRow(
            "Stabilisation", value = listOf("Off", "Standard", "Strong")[mode],
            supportingText = "Strong also zooms in 1.1x at 30 fps and below in 4K and 1080p, for more room to steady the frame. In Open Gate it crops more instead (no zoom)."
        )
        CompactChoiceRow(listOf(0, 1, 2), mode, { listOf("Off", "Standard", "Strong")[it] }) {
            mode = it
            com.rawr.camera.video.StabilizerSensor.setMode(context, it)
        }
        SettingDivider()
        SettingsSwitchRow(
            title = "Optical + image stabilisation",
            checked = imageStab,
            enabled = mode > 0,
            supportingText = "Keeps lens OIS on, so frames stay sharp (2-3x sharper at 3.2x than with OIS off), and " +
                "measures the picture's own motion to steady it, looking 20 frames ahead. Off: gyro only, with OIS " +
                "off while it runs. Fast whip pans fall back on the gyro.",
            testTag = SettingsTestTags.row("VideoEncoder", "image_stab")
        ) {
            imageStab = it
            com.rawr.camera.video.StabilizerSensor.setImageStab(context, it)
        }
        SettingDivider()
        SettingsSwitchRow(
            title = "Level horizon",
            checked = levelHorizon,
            enabled = mode > 0,
            supportingText = "Keeps the horizon level from the gravity sensor, in landscape. Zooms in 1.1x to 1.25x " +
                "(depending on the sensor mode) so the frame can turn about 9 degrees; past that it only turns " +
                "part of the way. Levelling comes before " +
                "shake: a big tilt leaves less room for the shake. Turning the frame costs about twice the GPU " +
                "work (more heat and battery).",
            testTag = SettingsTestTags.row("VideoEncoder", "level_horizon")
        ) {
            levelHorizon = it
            com.rawr.camera.video.StabilizerSensor.setLevelHorizon(context, it)
        }
    }
}

/** Rawr 17U fork: RAW video clips to CinemaDNG (RawVideoConversion). */
@Composable
private fun RawVideoConvertRows() {
    val context = androidx.compose.ui.platform.LocalContext.current
    val conversion = com.rawr.camera.video.RawVideoConversion
    val state by conversion.state.collectAsState()
    var lj92 by remember { mutableStateOf(conversion.compressed(context)) }
    // The list is read off the main thread: the MediaStore query can take seconds when the media provider is busy
    // (after large recordings or deletions), and on the main thread it froze the page until Android offered to
    // close the app.
    val clips by androidx.compose.runtime.produceState(
        initialValue = emptyList<com.rawr.camera.video.RawVideoConversion.Clip>(), state.running
    ) {
        value = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) { conversion.clips(context).take(12) }
    }
    val picker = rememberLauncherForActivityResult(com.rawr.camera.storage.PickFile()) { uri ->
        if (uri != null) conversion.start(context, conversion.clipFromUri(context, uri))
    }
    SettingDivider()
    SettingsRow("CinemaDNG", value = if (lj92) "Lossless JPEG (as recorded)" else "Uncompressed",
        supportingText = "Each frame becomes a DNG with its own levels, white balance, ISO and shutter, in " +
            "Documents/Rawr RAW/<clip>_CinemaDNG, with the sound as a WAV of the same length. Lossless JPEG keeps the " +
            "recording's size and opens in DaVinci Resolve and Adobe apps; uncompressed (about 2.5x larger) is for " +
            "apps that do not read compressed DNG.")
    CompactChoiceRow(listOf(true, false), lj92, { if (it) "Lossless JPEG" else "Uncompressed" }) {
        lj92 = it
        conversion.setCompressed(context, it)
    }
    if (state.running) {
        SettingDivider()
        SettingsRow("Converting ${state.clip}",
            value = if (state.total > 0) "${state.done} of ${state.total} frames - tap to cancel" else state.message,
            onClick = { conversion.cancel() })
    } else if (state.message.isNotEmpty()) {
        SettingDivider()
        SettingsRow(state.clip, value = state.message)
    }
    clips.forEach { clip ->
        SettingDivider()
        SettingsRow(clip.name, value = "%.1f GB - tap to convert".format(clip.bytes / 1e9), enabled = !state.running,
            onClick = { conversion.start(context, clip) })
    }
    SettingDivider()
    SettingsRow("Convert another .rraw", value = if (clips.isEmpty()) "No clips of this install found" else "Pick a file",
        enabled = !state.running,
        onClick = { picker.launchPicker(context, arrayOf("application/octet-stream", "*/*")) })
}
