package com.rawr.camera.video

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.util.Log
import android.util.Range
import android.view.Surface
import androidx.compose.runtime.mutableStateOf
import java.util.concurrent.Executor

/**
 * Rawr 17U fork: the front camera in a box inside the video (picture-in-picture, as the stock camera's dual video).
 * The FRONT button beside the record button (shown when Settings > Video > Front camera is on) cycles
 * Off -> PIP (a box top right; the scopes step aside) -> DUAL (the front camera fills the
 * second half of the picture, as the stock dual video). The front camera opens beside the main one (the 17 Ultra runs
 * the 1x and the front together at 30 fps each, probe video1), shows live where it is recorded, and during a
 * recording its frames (640x480) are drawn into the recorded picture by the GPU (VideoPip, native), upright and
 * mirrored. Not in RAW video (its frames are the sensor's, nothing is drawn on them).
 * Kept in its own preferences, as the codec choice.
 */
object FrontPip {
    private const val TAG = "RawrFrontPip"
    private const val PREFS = "rawr_front_pip"
    const val WIDTH = 640
    const val HEIGHT = 480

    init { System.loadLibrary("rawrcam_native") }

    enum class Mode(val label: String, val nativeLayout: Int) { Off("OFF", -1), Pip("PIP", 0), Dual("DUAL", 1) }

    private val modeState = mutableStateOf(Mode.Off)
    val mode: Mode get() = modeState.value
    val enabled: Boolean get() = modeState.value != Mode.Off
    private var loaded = false

    /** Settings > Video > Front camera: the FRONT button (on by default since Dec 7, Paulo). */
    private val buttonState = mutableStateOf(true)
    val buttonEnabled: Boolean get() = buttonState.value

    /** The rotation the running recording plays with (clockwise), so the live view stays where it is recorded. */
    val recordingRotation = mutableStateOf(-1)

    /** A short message for the viewfinder when the front camera cannot open (null: fine). */
    val problem = mutableStateOf<String?>(null)

    fun load(context: Context) {
        if (loaded) return
        loaded = true
        val p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        buttonState.value = p.getBoolean("button", true)
        val saved = p.getString("mode", null)
        modeState.value = if (buttonState.value) Mode.entries.firstOrNull { it.name == saved } ?: Mode.Off else Mode.Off
    }

    fun setMode(context: Context, value: Mode) {
        modeState.value = value
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString("mode", value.name).apply()
        if (value == Mode.Off) problem.value = null else nativeSetLayout(value.nativeLayout)
    }

    fun setButtonEnabled(context: Context, value: Boolean) {
        load(context)
        buttonState.value = value
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("button", value).apply()
        if (!value) setMode(context, Mode.Off)
    }

    /** The FRONT button: Off -> PIP -> DUAL -> Off. */
    fun cycle(context: Context) {
        load(context)
        setMode(context, Mode.entries[(mode.ordinal + 1) % Mode.entries.size])
    }

    /** The recording ended: the live view follows the phone again. */
    fun onRecordingEnd() {
        recordingRotation.value = -1
    }

    /**
     * A recording starts with [recordingRotation] (clockwise, as the MP4 plays it): the front frame turns by
     * front + back sensor orientation - that rotation to stand upright in the same video (Camera2's JPEG orientation
     * rules for each facing, with the device orientation the two share), and is mirrored, as a selfie.
     */
    fun onRecordingStart(context: Context, recordingRotation: Int) {
        val manager = context.getSystemService(CameraManager::class.java) ?: return
        val front = frontId(manager) ?: return
        val back = manager.cameraIdList.firstOrNull {
            runCatching { manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) }.getOrNull() ==
                CameraCharacteristics.LENS_FACING_BACK
        } ?: return
        val frontOrientation = manager.getCameraCharacteristics(front).get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 270
        val backOrientation = manager.getCameraCharacteristics(back).get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90
        val frontRotation = (frontOrientation + backOrientation - recordingRotation).mod(360)
        nativeSetLayout(mode.nativeLayout.coerceAtLeast(0))
        nativeSetGeometry(recordingRotation, frontRotation, true)
        this.recordingRotation.value = recordingRotation
        Log.i(TAG, "FRONT_PIP_GEOMETRY recording=$recordingRotation front=$frontRotation " +
            "sensors=$frontOrientation/$backOrientation")
    }

    fun frontId(manager: CameraManager): String? = manager.cameraIdList.firstOrNull {
        runCatching { manager.getCameraCharacteristics(it).get(CameraCharacteristics.LENS_FACING) }.getOrNull() ==
            CameraCharacteristics.LENS_FACING_FRONT
    }

    /**
     * The open front camera: a live view into [preview] and 640x480 frames to the native box. [close] releases it.
     * Opening retries for a few seconds (the main camera may be opening at the same moment).
     */
    class Session(private val context: Context, private val preview: SurfaceTexture) {
        private val thread = HandlerThread("RawrFrontPip").apply { start() }
        private val handler = Handler(thread.looper)
        private val executor = Executor { handler.post(it) }
        private var device: CameraDevice? = null
        private var session: CameraCaptureSession? = null
        private var reader: ImageReader? = null
        private var previewSurface: Surface? = null
        @Volatile private var closed = false
        private var attempts = 0

        fun open() {
            nativeSetEnabled(true)
            nativeSetLayout(mode.nativeLayout.coerceAtLeast(0))
            // The main camera opens on resume too: the front one a moment later.
            handler.postDelayed({ tryOpen() }, 1200L)
        }

        @SuppressLint("MissingPermission")
        private fun tryOpen() {
            if (closed) return
            val manager = context.getSystemService(CameraManager::class.java) ?: return
            val id = frontId(manager) ?: run { problem.value = "No front camera"; return }
            attempts++
            runCatching {
                manager.openCamera(id, executor, object : CameraDevice.StateCallback() {
                    override fun onOpened(camera: CameraDevice) {
                        if (closed) { camera.close(); return }
                        device = camera
                        configure(camera)
                    }
                    override fun onDisconnected(camera: CameraDevice) {
                        camera.close()
                        if (device === camera) device = null
                        retry("disconnected")
                    }
                    override fun onError(camera: CameraDevice, error: Int) {
                        camera.close()
                        if (device === camera) device = null
                        retry("error $error")
                    }
                })
            }.onFailure { retry(it.message ?: it.javaClass.simpleName) }
        }

        private fun retry(why: String) {
            Log.w(TAG, "FRONT_PIP_OPEN_FAILED attempt=$attempts $why")
            if (closed) return
            if (attempts < 6) handler.postDelayed({ tryOpen() }, 700L)
            else problem.value = "Front camera unavailable ($why)"
        }

        private fun configure(camera: CameraDevice) {
            val imageReader = ImageReader.newInstance(WIDTH, HEIGHT, ImageFormat.YUV_420_888, 3)
            imageReader.setOnImageAvailableListener({ r ->
                val image = r.acquireLatestImage() ?: return@setOnImageAvailableListener
                try {
                    val planes = image.planes
                    if (planes.size == 3) nativeSetFrame(
                        planes[0].buffer, planes[1].buffer, planes[2].buffer, image.width, image.height,
                        planes[0].rowStride, planes[1].rowStride, planes[1].pixelStride)
                } finally {
                    image.close()
                }
            }, handler)
            reader = imageReader
            preview.setDefaultBufferSize(WIDTH, HEIGHT)
            val surface = Surface(preview)
            previewSurface = surface
            val outputs = listOf(OutputConfiguration(surface), OutputConfiguration(imageReader.surface))
            camera.createCaptureSession(SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(s: CameraCaptureSession) {
                        if (closed) { s.close(); return }
                        session = s
                        runCatching {
                            s.setRepeatingRequest(camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                                addTarget(surface)
                                addTarget(imageReader.surface)
                                set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(30, 30))
                            }.build(), null, handler)
                            problem.value = null
                            Log.i(TAG, "FRONT_PIP_OPEN id=${camera.id} ${WIDTH}x$HEIGHT")
                        }.onFailure { retry("request ${it.message}") }
                    }
                    override fun onConfigureFailed(s: CameraCaptureSession) { retry("configure failed") }
                }))
        }

        fun close() {
            closed = true
            nativeSetEnabled(false)
            handler.post {
                runCatching { session?.close() }
                runCatching { device?.close() }
                runCatching { reader?.close() }
                runCatching { previewSurface?.release() }
                session = null
                device = null
                reader = null
                previewSurface = null
                thread.quitSafely()
            }
        }
    }

    @JvmStatic private external fun nativeSetEnabled(enabled: Boolean)
    @JvmStatic private external fun nativeSetFrame(y: java.nio.ByteBuffer, u: java.nio.ByteBuffer, v: java.nio.ByteBuffer,
                                                   width: Int, height: Int, yRowStride: Int, uvRowStride: Int,
                                                   uvPixelStride: Int)
    @JvmStatic private external fun nativeSetGeometry(recordingRotation: Int, frontRotation: Int, mirror: Boolean)
    @JvmStatic private external fun nativeSetLayout(layout: Int)
    @JvmStatic private external fun nativeSetViewRotation(rotation: Int)

    /** The rotation the viewfinder shows the video with (DUAL centres the main picture in its half by it). */
    fun setViewRotation(rotation: Int) = nativeSetViewRotation(rotation)
}
