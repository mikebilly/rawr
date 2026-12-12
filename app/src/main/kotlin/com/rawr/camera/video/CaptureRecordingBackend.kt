package com.rawr.camera.video

import com.rawr.camera.model.effectiveVideoFps
import android.app.Application
import com.rawr.camera.architecture.CaptureScreenController
import com.rawr.camera.integration.RawPreviewCoordinator
import com.rawr.camera.location.CaptureGps
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.json.JSONObject

/** Values translated from diagnostic intent extras by the platform host. */
data class RecordingOptions(
    val shutterNs: Long? = null,
    val iso: Int? = null,
    val encoderOverrides: Map<String, Int> = emptyMap(),
    val inspectOutput: Boolean = false
)

internal class CaptureRecordingBackend(
    private val application: Application,
    private val controller: CaptureScreenController,
    private val preview: RawPreviewCoordinator,
    private val settingsSnapshot: () -> com.rawr.camera.settings.model.SettingsValues
) {
    suspend fun start(options: RecordingOptions, gps: CaptureGps?): VideoRecording {
        val captureSnapshot = controller.state.value
        val selectedMode = captureSnapshot.videoResolution
        // Rawr 17U fork: the rate this lens runs (60 chosen on the tele's DCG / ISZ records at 30).
        val selectedFps = captureSnapshot.effectiveVideoFps()
        val imageSettings = settingsSnapshot()
        val encoder = imageSettings.videoEncoder.sanitized()
        val log = imageSettings.videoLogEnabled
        // Queue the exact selection before the synchronous recording-start barrier.
        preview.setColorRenderProfile(imageSettings.effectiveRenderProfileId(), imageSettings.regularLutProfileId())
        preview.setTonemapParameters(imageSettings.activeImageTone())
        preview.setAgxParameters(imageSettings.activeAgxValues())
        // The Activity stays portrait-locked; freeze the physical posture at shutter press.
        val deviceRotationDegrees = preview.captureDeviceRotationDegrees
        // Rawr 17U fork: RAW video (Settings > Video > Codec: RAW) records the sensor's frames, no encoder.
        if (VideoCodecSettings.codec == VideoCodecSettings.Codec.Raw) {
            val raw = RawVideoRecorder(application, preview)
            return withContext(Dispatchers.IO) {
                try {
                    raw.start(selectedFps, deviceRotationDegrees, selectedMode.label,
                        captureSnapshot.videoAspect.toString(), imageSettings.shutterSound, encoder.gyroflowLog,
                        imageSettings.videoDistortionCorrectionEnabled)
                    raw
                } catch (e: Exception) {
                    runCatching { raw.close() }
                    throw e
                }
            }
        }
        val recorder = NativeVideoRecorder(application, preview)
        return withContext(Dispatchers.IO) {
            try {
                if (options.shutterNs != null) {
                    preview.setExposureMode(1)
                    preview.setManualExposureTimeNs(
                        requireNotNull(options.shutterNs))
                    if (options.iso != null)
                        preview.setManualSensitivity(
                            requireNotNull(options.iso))
                }
                val frameSize = selectedMode.resolve(
                    JSONObject(preview.cameraControlSnapshot()), captureSnapshot.videoAspect,
                    highFps = selectedFps > 30)
                // Settings → Video Encoder; debug builds let scripted runs override via extras.
                fun extra(name: String, value: Int) =
                    options.encoderOverrides[name] ?: value
                val bitDepth = if (log) 10 else extra("raw_video_bit_depth", encoder.bitDepth)
                val audioChannels = extra("raw_video_audio_channels", encoder.audioChannels)
                val audioBitrate = extra("raw_video_audio_bitrate", encoder.audioBitrateKbps * 1_000)
                // Encoder input, shared with the prewarm: one builder for both paths.
                val setup = encoder.encoderSetup(
                    selectedMode, frameSize, selectedFps, bitDepth, options.encoderOverrides)
                if (log) check(VideoEncoderCapabilities.supportsMain10(frameSize.width, frameSize.height, selectedFps)) {
                    "LOG requires hardware HEVC 10-bit at ${frameSize.width}×${frameSize.height} / $selectedFps fps"
                }
                recorder.start(NativeVideoRecorder.Settings(
                    gps = gps,
                    saveLocationId = imageSettings.saveLocationId,
                    fps = setup.fps, bitrate = setup.bitrate, intraFrames = setup.intraFrames,
                    width = setup.width, height = setup.height, mode = selectedMode.label,
                    deviceRotationDegrees = deviceRotationDegrees, bitrateMode = setup.bitrateMode,
                    maxBFrames = setup.maxBFrames, audioChannels = audioChannels, audioBitrate = audioBitrate,
                    audio = VideoAudioInput.of(encoder),
                    audioPcmBits = extra("raw_video_audio_pcm_bits", encoder.audioCodec.pcmBits),
                    bitDepth = setup.bitDepth,
                    renderProfile = imageSettings.activeProfileLabel(),
                    logProfile = imageSettings.videoLogProfile.takeIf { log },
                    renderProfileId = imageSettings.effectiveRenderProfileId(),
                    gyroflowLog = encoder.gyroflowLog,
                    startTone = imageSettings.shutterSound))  // Rawr 17U fork: Shutter Sound
                recorder
            } catch (e: Exception) {
                runCatching { recorder.close() }
                throw e
            }
        }
    }

    suspend fun recoverInterrupted() = withContext(Dispatchers.IO) {
        NativeVideoRecorder.recoverInterrupted(application)
    }

    suspend fun inspectSaved(recorder: VideoRecording) = withContext(Dispatchers.IO) {
        // Give the media provider time to expose the completed output to diagnostic inspection.
        kotlinx.coroutines.delay(500)
        runCatching {
            val report = VideoFileInspector.inspect(application, requireNotNull(recorder.outputUri))
            report.put("postStopCamera", JSONObject(preview.cameraControlSnapshot()))
            java.io.File(application.filesDir, "video_live_inspect.json").writeText(report.toString(2))
        }.onFailure { android.util.Log.e("RawrVideo", "On-device inspection failed", it) }
    }
}
