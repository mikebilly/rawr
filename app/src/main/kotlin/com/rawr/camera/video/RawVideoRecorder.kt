package com.rawr.camera.video

import android.Manifest
import android.annotation.SuppressLint
import android.content.ContentValues
import android.content.Context
import android.content.pm.PackageManager
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.hardware.camera2.params.ColorSpaceTransform
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.net.Uri
import android.os.Build
import android.os.SystemClock
import android.provider.MediaStore
import com.rawr.camera.BuildConfig
import com.rawr.camera.integration.RawPreviewCoordinator
import com.rawr.camera.storage.CaptureFileNames
import com.rawr.camera.storage.CaptureTime
import org.json.JSONArray
import org.json.JSONObject

/**
 * Rawr 17U fork: RAW video (Settings > Video > Codec: RAW). The camera's RAW frames - the same the viewfinder
 * develops, so the whole sensor readout the lens runs (Open Gate on a 4:3 lens) - are compressed losslessly (LJ92,
 * as in CinemaDNG) and written with the microphone's PCM to one .rraw file (native video/RawVideoWriter), in
 * Documents/Rawr RAW. The header carries what a DNG needs: CFA, black and white levels, colour matrices, the white
 * balance at the start. No HEVC is recorded alongside.
 */
class RawVideoRecorder(private val context: Context, private val preview: RawPreviewCoordinator) : VideoRecording {
    private var uri: Uri? = null
    private var running = false
    private var audio: AudioRecord? = null
    private var audioThread: Thread? = null
    @Volatile private var audioOn = false
    // Rawr 17U fork: the Gyroflow log (Settings > Video, as HEVC and APV): <clip>.gcsv beside the .rraw, copied into
    // the CinemaDNG folder by the conversion, so a RAW clip can be stabilised in Gyroflow.
    private var gyroLog: GyroflowLogger? = null
    private var clipName = ""
    override val isRecording: Boolean get() = running
    override val outputUri: Uri? get() = uri

    @SuppressLint("MissingPermission")
    @Synchronized fun start(fps: Int, deviceRotationDegrees: Int, mode: String, aspect: String, startTone: Boolean,
                            gyroflowLog: Boolean = false, distortionCorrection: Boolean = false) {
        check(!running) { "Video recording already active" }
        val rotation = preview.videoRotationDegrees(deviceRotationDegrees)
        check(rotation >= 0) { "Camera orientation is not ready for recording" }
        com.rawr.camera.integration.CameraSounds.videoStartBeforeRecording(startTone)
        val chosen = com.rawr.camera.architecture.VIDEO_FPS_CHOICES.filter { it <= fps }.sortedDescending()
            .firstOrNull { preview.beginVideoFps(it) }
        check(chosen != null) { "RAW camera could not lock $fps fps" }
        try {
            val snapshot = JSONObject(preview.cameraControlSnapshot())
            val rawWidth = snapshot.optInt("rawWidth")
            val rawHeight = snapshot.optInt("rawHeight")
            check(rawWidth > 0 && rawHeight > 0) { "RAW stream size unknown" }
            val captureTime = CaptureTime.snapshot()
            val name = CaptureFileNames.baseName(captureTime) + ".rraw"
            val values = ContentValues().apply {
                put(MediaStore.Files.FileColumns.DISPLAY_NAME, name)
                put(MediaStore.Files.FileColumns.MIME_TYPE, "application/octet-stream")
                put(MediaStore.Files.FileColumns.RELATIVE_PATH, "Documents/Rawr RAW")
                put(MediaStore.Files.FileColumns.IS_PENDING, 1)
            }
            uri = checkNotNull(context.contentResolver.insert(MediaStore.Files.getContentUri("external"), values)) {
                "Could not create $name in Documents/Rawr RAW"
            }
            val fd = requireNotNull(context.contentResolver.openFileDescriptor(requireNotNull(uri), "rw"))
                .use { it.detachFd() }
            val header = header(snapshot, chosen, rotation, mode, aspect, captureTime.wallClockUnixMillis)
            // Rawr 17U fork: Settings > Video's distortion correction: the CinemaDNGs then carry the lens profile's
            // distortion (snapshot.profileDistortion) as WarpRectilinear, as the photos' DNGs do.
            header.put("distortionCorrection", distortionCorrection)
            // The largest frame: 16 bits per pixel (a RAW10 stream needs less). The recorded area: RawVideoArea.
            val area = RawVideoArea.of(snapshot, chosen)
            header.put("area", JSONObject().put("x", area.x).put("width", area.width).put("rows", area.rows))
            // Rawr 17U fork: the raw-frame area the lens shading maps in the META records span (the image: the whole
            // width, the rows above the mode's padding).
            header.put("shadingMapArea", JSONObject().put("x", 0).put("y", 0).put("width", rawWidth).put("height", area.rows))
            check(RawVideoNative.nativeStart(fd, header.toString(), rawWidth.toLong() * rawHeight * 2, chosen,
                    area.rows, area.width, area.x)) {
                "RAW writer did not start"
            }
            running = true
            // The viewfinder shows the camera's own picture while recording (RawVideoMonitorSurface).
            if (preview.setRawVideoMonitorActive(true)) {
                com.rawr.camera.ui.RawVideoMonitor.active = true
                RawVideoNative.nativeViewfinderHidden()
            }
            startAudio()
            clipName = name
            if (gyroflowLog) {
                gyroLog = GyroflowLogger(context).takeIf { it.start(name, "RAWR ${BuildConfig.VERSION_NAME}") }
            }
            android.util.Log.i("RawrRawVideo",
                "RAW video $rawWidth x $rawHeight at $chosen fps, area ${area.width}x${area.rows} from column ${area.x} -> $name ${thermal()}")
        } catch (error: Throwable) {
            runCatching { preview.endVideoFps() }
            uri?.let { runCatching { context.contentResolver.delete(it, null, null) } }
            uri = null
            throw error
        }
    }

    private fun header(snapshot: JSONObject, fps: Int, rotation: Int, mode: String, aspect: String, wallMs: Long) =
        JSONObject().apply {
            put("format", "Rawr RAW video 1 (LJ92 tiles)")
            put("app", "RAWR ${BuildConfig.VERSION_NAME}")
            put("device", "${Build.MANUFACTURER} ${Build.MODEL}")
            put("startedUnixMs", wallMs)
            put("fps", fps)
            put("rotationDegrees", rotation)
            put("videoMode", mode)
            put("videoAspect", aspect)
            put("audio", JSONObject().put("rate", AUDIO_RATE).put("channels", 2).put("bits", 16))
            val cameraId = snapshot.optString("cameraId")
            put("cameraId", cameraId)
            runCatching { put("camera", characteristics(cameraId)) }
            // White balance at the start (the viewfinder's auto WB gains): AsShotNeutral = 1 / gain, G = 1.
            val r = snapshot.optDouble("autoWbGainR", 0.0)
            val g = snapshot.optDouble("autoWbGainG", 0.0)
            val b = snapshot.optDouble("autoWbGainB", 0.0)
            if (r > 0 && g > 0 && b > 0) put("asShotNeutral", JSONArray().put(g / r).put(1.0).put(g / b))
            put("snapshot", snapshot)
        }

    private fun characteristics(cameraId: String): JSONObject {
        val c = context.getSystemService(CameraManager::class.java).getCameraCharacteristics(cameraId)
        fun m(t: ColorSpaceTransform?) = t?.let { x ->
            JSONArray().apply { for (row in 0..2) for (col in 0..2) put(x.getElement(col, row).toDouble()) }
        }
        return JSONObject().apply {
            c.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT)?.let { put("cfa", it) }
            c.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN)?.let { p ->
                put("blackLevelPattern", JSONArray().apply { for (y in 0..1) for (x in 0..1) put(p.getOffsetForIndex(x, y)) })
            }
            c.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL)?.let { put("whiteLevel", it) }
            c.get(CameraCharacteristics.SENSOR_REFERENCE_ILLUMINANT1)?.let { put("illuminant1", it) }
            c.get(CameraCharacteristics.SENSOR_REFERENCE_ILLUMINANT2)?.let { put("illuminant2", it.toInt()) }
            m(c.get(CameraCharacteristics.SENSOR_COLOR_TRANSFORM1))?.let { put("colorMatrix1", it) }
            m(c.get(CameraCharacteristics.SENSOR_COLOR_TRANSFORM2))?.let { put("colorMatrix2", it) }
            m(c.get(CameraCharacteristics.SENSOR_FORWARD_MATRIX1))?.let { put("forwardMatrix1", it) }
            m(c.get(CameraCharacteristics.SENSOR_FORWARD_MATRIX2))?.let { put("forwardMatrix2", it) }
            m(c.get(CameraCharacteristics.SENSOR_CALIBRATION_TRANSFORM1))?.let { put("calibration1", it) }
            m(c.get(CameraCharacteristics.SENSOR_CALIBRATION_TRANSFORM2))?.let { put("calibration2", it) }
            c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)?.firstOrNull()?.let { put("focalLengthMm", it.toDouble()) }
            c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_APERTURES)?.firstOrNull()?.let { put("aperture", it.toDouble()) }
        }
    }

    @SuppressLint("MissingPermission")
    private fun startAudio() {
        if (context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) return
        val min = AudioRecord.getMinBufferSize(AUDIO_RATE, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT)
        if (min <= 0) return
        val record = runCatching {
            AudioRecord(MediaRecorder.AudioSource.CAMCORDER, AUDIO_RATE, AudioFormat.CHANNEL_IN_STEREO,
                AudioFormat.ENCODING_PCM_16BIT, maxOf(min, CHUNK_BYTES * 4))
        }.getOrNull()?.takeIf { it.state == AudioRecord.STATE_INITIALIZED } ?: return
        audio = record
        audioOn = true
        record.startRecording()
        audioThread = Thread({
            val buffer = ByteArray(CHUNK_BYTES)
            val chunkNs = CHUNK_BYTES / 4 * 1_000_000_000L / AUDIO_RATE
            while (audioOn) {
                val n = record.read(buffer, 0, buffer.size)
                if (n <= 0) continue
                // The chunk ended about now: its first sample is one chunk earlier (boot time, as the sensor's).
                RawVideoNative.nativeAudio(buffer, n, SystemClock.elapsedRealtimeNanos() - chunkNs * n / CHUNK_BYTES)
            }
        }, "RawVideoAudio").apply { start() }
    }

    private fun stopAudio() {
        audioOn = false
        runCatching { audio?.stop() }
        runCatching { audioThread?.join(1000) }
        runCatching { audio?.release() }
        audio = null
        audioThread = null
    }

    @Synchronized override fun stats(): JSONObject = runCatching { JSONObject(RawVideoNative.nativeStats()) }
        .getOrDefault(JSONObject())

    override fun journalSnapshot() = Unit

    @Synchronized override fun close() {
        if (!running) return
        running = false
        stopAudio()
        com.rawr.camera.ui.RawVideoMonitor.active = false
        runCatching { preview.setRawVideoMonitorActive(false) }
        val result = runCatching { JSONObject(RawVideoNative.nativeStop()) }.getOrDefault(JSONObject())
        android.util.Log.i("RawrRawVideo", "RAW video stopped: $result ${thermal()}")
        saveGyroLog(result)
        runCatching { preview.endVideoFps() }
        val target = uri
        if (target != null) {
            runCatching {
                context.contentResolver.update(target,
                    ContentValues().apply { put(MediaStore.Files.FileColumns.IS_PENDING, 0) }, null, null)
            }
        }
        check(result.optBoolean("ok")) {
            "RAW recording failed: ${result.optJSONObject("stats")?.optString("failure")}"
        }
    }

    /**
     * The Gyroflow log as Documents/Rawr RAW/<clip>.gcsv, its t = 0 at the first recorded frame (the CinemaDNG's
     * frame 0; the DNGs keep real time, missed frames filled). A failed log never fails the recording.
     */
    private fun saveGyroLog(result: JSONObject) {
        val logger = gyroLog ?: return
        gyroLog = null
        val raw = logger.stop() ?: return
        runCatching {
            val stats = result.optJSONObject("stats")
            val firstNs = stats?.optLong("firstFrameNs", 0L) ?: 0L
            check(result.optBoolean("ok") && firstNs > 0) { "no recording to sync to" }
            val log = logger.retime(raw, Gcsv.VideoTimeline(firstNs / 1000, 1.0))
            try {
                val values = ContentValues().apply {
                    put(MediaStore.Files.FileColumns.DISPLAY_NAME, Gcsv.sidecarName(clipName))
                    // Not text/csv: MediaStore would add ".csv" (<clip>.gcsv.csv, which Gyroflow and the conversion miss).
                    put(MediaStore.Files.FileColumns.MIME_TYPE, "application/octet-stream")
                    put(MediaStore.Files.FileColumns.RELATIVE_PATH, "Documents/Rawr RAW")
                }
                val uri = checkNotNull(context.contentResolver.insert(MediaStore.Files.getContentUri("external"), values))
                checkNotNull(context.contentResolver.openOutputStream(uri)).use { out -> log.inputStream().use { it.copyTo(out) } }
                android.util.Log.i("RawrRawVideo", "RAW video Gyroflow log saved: ${Gcsv.sidecarName(clipName)}")
            } finally {
                log.delete()
            }
        }.onFailure {
            raw.delete()
            android.util.Log.w("RawrRawVideo", "RAW video Gyroflow log not saved: ${it.message}")
        }
    }

    /** Heat at the start and end of a recording (status 0 none .. 6 shutdown; headroom 1.0 = throttling). */
    private fun thermal(): String = runCatching {
        val pm = context.getSystemService(android.os.PowerManager::class.java)
        "thermalStatus=${pm.currentThermalStatus} headroom=%.2f".format(pm.getThermalHeadroom(0))
    }.getOrDefault("")

    private companion object {
        const val AUDIO_RATE = 48_000
        const val CHUNK_BYTES = 48_000 / 50 * 4  // 20 ms of stereo 16-bit
    }
}

/**
 * Rawr 17U fork: the area RAW video records, as the other codecs' Open Gate: the image's rows (above 30 fps the sensor
 * mode fills fewer: lens profile cropEdgesHighFps) and, above 30 fps, the 30 fps aspect as a centred crop (17U:
 * 4096x2560 -> 3408x2560, 4:3 - VideoResolutionMode.openGateSize), so the viewfinder frames it the same way.
 * Columns [x, x + width) of the RAW frame; x and width multiples of 4 (whole RAW10 groups, same CFA phase).
 */
internal data class RawVideoArea(val x: Int, val width: Int, val rows: Int) {
    companion object {
        fun of(snapshot: JSONObject, fps: Int): RawVideoArea {
            val rawWidth = snapshot.optInt("rawWidth")
            val rawHeight = snapshot.optInt("rawHeight")
            val rows = snapshot.optInt(if (fps > 30) "keptRowsEndHighFps" else "keptRowsEnd")
                .takeIf { it in 1..rawHeight } ?: rawHeight
            val width = runCatching {
                VideoResolutionMode.OPEN_GATE.resolve(snapshot, VideoAspect.Native, highFps = fps > 30).width
            }.getOrDefault(rawWidth).coerceIn(4, rawWidth) and -4
            val x = ((rawWidth - width) / 2) and -4
            return if (x <= 0) RawVideoArea(0, rawWidth, rows) else RawVideoArea(x, width, rows)
        }
    }
}

/** Rawr 17U fork: jni/RawVideoJni.cpp. */
internal object RawVideoNative {
    init { System.loadLibrary("rawrcam_native") }

    /** [imageWidth] columns from [imageX] (a centred crop, e.g. 4:3 at 60 fps as the other codecs) of [imageRows]. */
    @JvmStatic external fun nativeStart(fd: Int, header: String, maxFrameBytes: Long, fps: Int, imageRows: Int,
                                        imageWidth: Int, imageX: Int): Boolean
    @JvmStatic external fun nativeAudio(pcm: ByteArray, bytes: Int, timestampNs: Long)
    /** The RAW viewfinder is under the monitor: fewer frames for it (metering only). */
    @JvmStatic external fun nativeViewfinderHidden()
    @JvmStatic external fun nativeStop(): String
    @JvmStatic external fun nativeStats(): String
}
