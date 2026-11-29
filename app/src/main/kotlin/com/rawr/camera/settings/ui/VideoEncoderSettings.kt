package com.rawr.camera.settings.ui

import androidx.compose.runtime.Composable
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
            if (apvSupported) {
                SettingDivider()
                SettingsRow(
                    "Codec",
                    value = codecs.codec.label,
                    supportingText = "APV (Advanced Professional Video): 4:2:2 10-bit, every frame a key frame, on this " +
                        "phone's hardware encoder - for grading and editing. " +
                        "Files are large (4K60 about 14 GB a minute) and open in DaVinci Resolve, FFmpeg and Klipp."
                )
                CompactChoiceRow(VideoCodecSettings.Codec.entries, codecs.codec, { it.label }) { codecs.setCodec(context, it) }
            }
            if (apvOn) {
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
                    "the video, where Gyroflow loads it by itself.",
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
        effective = com.rawr.camera.video.StabilizerSensor.effectiveLab()
        onPauseOrDispose { }
    }
    fun update(next: com.rawr.camera.video.StabilizerSensor.Companion.Lab) {
        lab = next
        com.rawr.camera.video.StabilizerSensor.setLab(context, next)
        effective = com.rawr.camera.video.StabilizerSensor.effectiveLab()
    }
    val used = effective
    SettingsGroup(
        title = "Stabilisation lab",
        description = "Test build only. Experimental parts of the gyro stabilisation, for comparing clips. " +
            "Each recording keeps the values it started with." +
            if (used != null && used != lab) " Some values are overridden by adb (debug.rawr.stab_* properties): " +
                "the stabiliser uses ${labSummary(used)}." else ""
    ) {
        SettingsSwitchRow(
            title = "Wide roll correction",
            checked = lab.wideRoll,
            supportingText = "Without Level horizon, lets the frame counter-rotate about 3.4 degrees instead of " +
                "about 1.1, so walking sway is removed. Off is the previous behaviour.",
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
        SettingsSwitchRow(
            title = "OIS hybrid",
            checked = lab.oisHybrid,
            supportingText = "Keeps lens OIS on: the lens takes fast shake, the gyro warp only slow motion and roll. " +
                "Experimental: without lens-position data the split is estimated and can leave wobble.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_ois_hybrid")
        ) { update(lab.copy(oisHybrid = it)) }
        SettingDivider()
        SettingsSwitchRow(
            title = "OIS diagnostic log",
            checked = lab.oisDiagnostics,
            supportingText = "Writes the camera's OIS vendor data to logcat (tag RawrOisDiag), once a second.",
            testTag = SettingsTestTags.row("VideoEncoder", "stab_lab_ois_diag")
        ) { update(lab.copy(oisDiagnostics = it)) }
    }
}

private fun labSummary(lab: com.rawr.camera.video.StabilizerSensor.Companion.Lab): String =
    "wide roll ${if (lab.wideRoll) "on" else "off"}, look-ahead " +
        "${if (lab.lookaheadFrames == 0) "off" else "${lab.lookaheadFrames}"}, OIS hybrid " +
        "${if (lab.oisHybrid) "on" else "off"}, OIS log ${if (lab.oisDiagnostics) "on" else "off"}"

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
    SettingsGroup(
        title = "Stabilisation",
        description = "3D gyro stabilisation with sub-pixel perspective warp and rolling-shutter compensation. " +
            "Stabilises pitch, yaw and roll inside the sensor's spare area (4K and 1080p; Open Gate keeps lens OIS " +
            "on instead). Lens OIS is turned off while gyro stabilisation runs. Don't stabilise again in Gyroflow."
    ) {
        SettingsRow("Stabilisation", value = listOf("Off", "Standard", "Strong")[mode])
        CompactChoiceRow(listOf(0, 1, 2), mode, { listOf("Off", "Standard", "Strong")[it] }) {
            mode = it
            com.rawr.camera.video.StabilizerSensor.setMode(context, it)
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
