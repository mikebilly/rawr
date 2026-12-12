package com.rawr.camera.multi

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.ContentValues
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.ImageFormat
import android.graphics.SurfaceTexture
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.CaptureResult
import android.hardware.camera2.DngCreator
import android.hardware.camera2.TotalCaptureResult
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.Image
import android.media.ImageReader
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.HandlerThread
import android.provider.MediaStore
import android.util.Log
import android.util.Size
import android.util.TypedValue
import android.view.Gravity
import android.view.OrientationEventListener
import android.view.Surface
import android.view.TextureView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import androidx.compose.ui.graphics.toArgb
import com.rawr.camera.lofic.LoficJpegQueue
import com.rawr.camera.lofic.LoficSaver
import java.io.BufferedOutputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executor
import kotlin.math.roundToInt

/**
 * Rawr 17U fork: multi-lens camera (test). The Xiaomi 17 Ultra's logical camera 0 streams its three rear lenses at once
 * (ultra-wide, main, tele, physical cameras 3, 2 and 4): the screen shows the three side by side in a 2x2 grid (each
 * tile a whole 3:4 frame) and one press saves a DNG from every ticked lens, developed to JPEG by the Renderer like the
 * LOFIC photos. Idea from Tadi Channel (Telegram, t.me/TadiBlog/1130) and Google's android/camera-samples (multi-camera
 * sample); written here for Rawr on Camera2's Java API.
 */
@SuppressLint("MissingPermission", "SetTextI18n", "ClickableViewAccessibility")
class MultiLensActivity : Activity() {
    private class Lens(val id: String, val label: String) {
        lateinit var texture: TextureView
        lateinit var tick: TextView
        lateinit var name: TextView
        lateinit var marker: View
        lateinit var tile: FrameLayout
        lateinit var readout: TextView
        /** Tap-to-focus point, normalised to the tile (portrait), or null for continuous AF over the frame. */
        var focus: Pair<Float, Float>? = null
        /** Where the last touch on the tile went down. */
        var touch: Pair<Float, Float>? = null
        var characteristics: CameraCharacteristics? = null
        var previewSize: Size? = null
        var rawSize: Size? = null
        var preview: Surface? = null
        var rawReader: ImageReader? = null
        var ticked = true
        @Volatile var pending: Image? = null
        /** Rawr 17U fork: LOW ISO takes [wanted] frames of this lens per shot; they land here (the first is the reference). */
        val frames = java.util.Collections.synchronizedList(mutableListOf<Image>())
        @Volatile var wanted = 1
        @Volatile var iso = 0
        @Volatile var exposureNs = 0L
        @Volatile var autoIso = 0
        @Volatile var autoExposureNs = 0L
    }

    private val lenses = PHYSICAL.map { (id, label) -> Lens(id, label) }
    private lateinit var info: LinearLayout
    private lateinit var fpsView: TextView
    private lateinit var countView: TextView
    private lateinit var status: TextView
    private var accent = 0xFFE2001A.toInt()
    private val cells = mutableMapOf<String, LinearLayout>()
    private var thread: HandlerThread? = null
    private var handler: Handler? = null
    private var io: HandlerThread? = null
    private var ioHandler: Handler? = null
    private var camera: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var previewRequest: CaptureRequest? = null
    @Volatile private var deviceRotationDegrees = 0
    @Volatile private var shooting = false
    private var openAttempts = 0
    private var lastFocused: Lens? = null

    /** The controls' state: -1 = auto. Same values for the three lenses. */
    private class Exposure(var isoIndex: Int = -1, var shutterIndex: Int = -1, var ev: Double = 0.0, var wbIndex: Int = 0,
                           var lowIso: Boolean = true)
    private val exposure = Exposure()
    private val chips = mutableMapOf<String, TextView>()
    private var openControl: String? = null
    private lateinit var sliderRow: LinearLayout
    private lateinit var sliderLabel: TextView
    private lateinit var slider: android.widget.SeekBar
    private var frames = 0
    private var framesSinceNs = 0L
    private var fps = 0.0

    private val postureListener by lazy {
        object : OrientationEventListener(this) {
            override fun onOrientationChanged(angle: Int) {
                if (angle == ORIENTATION_UNKNOWN) return
                val rotation = com.rawr.camera.ui.physicalAngleToDisplayRotation(angle)
                if (rotation != deviceRotationDegrees) {
                    deviceRotationDegrees = rotation
                    turnOverlays(rotation)
                }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        accent = runCatching {
            com.rawr.camera.ui.CapturePalette.color(com.rawr.camera.ui.ThemeColor.Accent).toArgb()
        }.getOrDefault(0xFFE2001A.toInt())
        val width = resources.displayMetrics.widthPixels
        val gap = dp(2)
        val tileWidth = (width - gap) / 2
        val tileHeight = tileWidth * 4 / 3
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.BLACK)
        }
        root.addView(header(), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(88)))
        val grid = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val rows = listOf(LinearLayout(this), LinearLayout(this))
        rows.forEachIndexed { i, row ->
            grid.addView(row, LinearLayout.LayoutParams(width, tileHeight).apply { if (i == 1) topMargin = gap })
        }
        // Grid order as the mockups: 0.6x and 1x on top, 3.2x and the readout below.
        lenses.forEachIndexed { index, lens ->
            lens.tile = FrameLayout(this)
            lens.texture = TextureView(this)
            lens.tile.addView(lens.texture, FrameLayout.LayoutParams(tileWidth, tileHeight))
            lens.marker = View(this).apply {
                background = GradientDrawable().apply {
                    cornerRadius = dp(6).toFloat()
                    setStroke(dp(2), 0xFFF2C14E.toInt())
                }
                visibility = View.GONE
            }
            lens.tile.addView(lens.marker, FrameLayout.LayoutParams(dp(56), dp(56)))
            lens.name = TextView(this).apply {
                text = lens.label
                setTextColor(Color.WHITE)
                typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                setPadding(dp(8), dp(3), dp(8), dp(3))
                background = GradientDrawable().apply {
                    cornerRadius = dp(10).toFloat()
                    setColor(0xA6000000.toInt())
                }
            }
            lens.tile.addView(lens.name, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                gravity = Gravity.TOP or Gravity.START
                setMargins(dp(8), dp(8), 0, 0)
            })
            lens.tick = TextView(this).apply {
                setTextColor(Color.WHITE)
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                gravity = Gravity.CENTER
                contentDescription = "Save ${lens.label}"
            }
            lens.tile.addView(lens.tick, FrameLayout.LayoutParams(dp(26), dp(26)).apply {
                gravity = Gravity.TOP or Gravity.END
                setMargins(0, dp(8), dp(8), 0)
            })
            // The tick ticks or unticks the lens (only ticked lenses are saved); a tap elsewhere on the tile focuses
            // there, a long press goes back to continuous AF over the whole frame.
            lens.tick.setOnClickListener {
                if (lenses.count { it.ticked } > 1 || !lens.ticked) lens.ticked = !lens.ticked
                showTicks()
            }
            lens.tile.setOnTouchListener { v, event ->
                if (event.action == android.view.MotionEvent.ACTION_DOWN) {
                    lens.touch = (event.x / v.width).coerceIn(0f, 1f) to (event.y / v.height).coerceIn(0f, 1f)
                }
                false
            }
            lens.tile.setOnClickListener { lens.touch?.let { focusAt(lens, it) } }
            lens.tile.setOnLongClickListener {
                clearFocus()
                true
            }
            rows[index / 2].addView(lens.tile, LinearLayout.LayoutParams(tileWidth, tileHeight).apply {
                if (index % 2 == 1) leftMargin = gap
            })
        }
        // The readout: one line per lens (its name in the accent colour), then the frame rate. Only its content turns
        // with the phone; the panel stays put.
        val infoBox = FrameLayout(this).apply { setBackgroundColor(0xFF0B0B0B.toInt()) }
        info = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
        }
        for (lens in lenses) {
            lens.readout = TextView(this).apply {
                typeface = Typeface.MONOSPACE
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                setTextColor(Color.WHITE)
                setPadding(0, dp(3), 0, dp(3))
            }
            info.addView(lens.readout)
        }
        fpsView = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setTextColor(0xFF8A8A8A.toInt())
            setPadding(0, dp(10), 0, 0)
            gravity = Gravity.CENTER
        }
        info.addView(fpsView)
        infoBox.addView(info, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER))
        rows[1].addView(infoBox, LinearLayout.LayoutParams(tileWidth, tileHeight).apply { leftMargin = gap })
        root.addView(grid)
        root.addView(controlsRow(), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        root.addView(sliderPanel(), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(44)))
        root.addView(shutterRow(), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f))
        status = TextView(this).apply {
            setTextColor(0xFF9A9A9A.toInt())
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            gravity = Gravity.CENTER
            setPadding(dp(12), 0, dp(12), dp(18))
            text = HINT
        }
        root.addView(status, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        setContentView(root)
        showTicks()
        showActive()
        lenses.forEach { lens ->
            lens.texture.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                override fun onSurfaceTextureAvailable(st: SurfaceTexture, w: Int, h: Int) = openWhenReady()
                override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, w: Int, h: Int) {}
                override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean = true
                override fun onSurfaceTextureUpdated(st: SurfaceTexture) {}
            }
        }
    }

    private fun panel(selected: Boolean = false, radius: Int = 12): GradientDrawable = GradientDrawable().apply {
        cornerRadius = dp(radius).toFloat()
        setColor(0xFF141414.toInt())
        setStroke(dp(1), if (selected) accent else 0xFF262626.toInt())
    }

    /** As the main camera's top bar: back on the left, the mode in the middle, the output on the right. */
    private fun header(): FrameLayout = FrameLayout(this).apply {
        setPadding(dp(10), dp(36), dp(10), dp(6))
        addView(TextView(this@MultiLensActivity).apply {
            text = "\u2039"
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 22f)
            gravity = Gravity.CENTER
            background = panel(radius = 20)
            setOnClickListener { finish() }
            contentDescription = "Back to the main camera"
        }, FrameLayout.LayoutParams(dp(40), dp(40), Gravity.START or Gravity.CENTER_VERTICAL))
        addView(LinearLayout(this@MultiLensActivity).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            addView(TextView(this@MultiLensActivity).apply {
                text = "MULTI"
                setTextColor(Color.WHITE)
                typeface = Typeface.DEFAULT_BOLD
                letterSpacing = 0.15f
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
                gravity = Gravity.CENTER
            })
            addView(TextView(this@MultiLensActivity).apply {
                text = "0.6x \u00b7 1x \u00b7 3.2x"
                setTextColor(0xFF8A8A8A.toInt())
                typeface = Typeface.MONOSPACE
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
                gravity = Gravity.CENTER
            })
        }, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER))
        addView(TextView(this@MultiLensActivity).apply {
            text = "DNG"
            setTextColor(accent)
            typeface = Typeface.DEFAULT_BOLD
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            gravity = Gravity.CENTER
            setPadding(dp(10), 0, dp(10), 0)
        }, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40), Gravity.END or Gravity.CENTER_VERTICAL))
    }

    /** The shutter as the main camera's: a white ring around a white disc; on its left, how many DNGs a press saves. */
    private fun shutterRow(): FrameLayout = FrameLayout(this).apply {
        val ring = FrameLayout(this@MultiLensActivity).apply {
            background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                setStroke(dp(4), Color.WHITE)
            }
            addView(View(this@MultiLensActivity).apply {
                background = GradientDrawable().apply {
                    shape = GradientDrawable.OVAL
                    setColor(0xFFF2F2F2.toInt())
                }
            }, FrameLayout.LayoutParams(dp(64), dp(64), Gravity.CENTER))
            setOnClickListener { shoot() }
            contentDescription = "Shutter"
        }
        addView(ring, FrameLayout.LayoutParams(dp(80), dp(80), Gravity.CENTER))
        countView = TextView(this@MultiLensActivity).apply {
            setTextColor(Color.WHITE)
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            gravity = Gravity.CENTER
            background = panel()
        }
        addView(countView, FrameLayout.LayoutParams(dp(76), dp(48), Gravity.CENTER_VERTICAL or Gravity.START).apply {
            leftMargin = dp(28)
        })
    }

    override fun onResume() {
        super.onResume()
        // The JPEGs wait while this screen is open: its preview and the Renderer slowed each other down 3-4x.
        LoficJpegQueue.hold()
        if (postureListener.canDetectOrientation()) postureListener.enable()
        if (thread == null) {
            thread = HandlerThread("multi-camera").also { it.start(); handler = Handler(it.looper) }
            io = HandlerThread("multi-io").also { it.start(); ioHandler = Handler(it.looper) }
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(arrayOf(Manifest.permission.CAMERA), 1)
        else openWhenReady()
    }

    override fun onPause() {
        postureListener.disable()
        closeCamera()
        thread?.quitSafely()
        io?.quitSafely()
        thread = null
        handler = null
        io = null
        ioHandler = null
        LoficJpegQueue.release()
        super.onPause()
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (grantResults.firstOrNull() == PackageManager.PERMISSION_GRANTED) openWhenReady()
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    /** ISO, shutter, EV and WB, as the main camera's row: a small label over the value; a tap opens the slider. */
    private fun controlsRow(): LinearLayout {
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(dp(8), dp(10), dp(8), dp(4))
        }
        for (key in listOf("ISO", "SHUTTER", "EV", "WB")) {
            val cell = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER
                background = panel()
                setOnClickListener { openControl(key) }
            }
            cell.addView(TextView(this).apply {
                text = key
                setTextColor(0xFF8A8A8A.toInt())
                letterSpacing = 0.08f
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
                gravity = Gravity.CENTER
            })
            val value = TextView(this).apply {
                setTextColor(Color.WHITE)
                typeface = Typeface.MONOSPACE
                setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
                gravity = Gravity.CENTER
            }
            cell.addView(value)
            chips[key] = value
            cells[key] = cell
            row.addView(cell, LinearLayout.LayoutParams(0, dp(52), 1f).apply { setMargins(dp(4), 0, dp(4), 0) })
        }
        // Auto exposure of the photo: LOW ISO (each lens's metering at the lowest ISO a handheld time allows, as the
        // main camera exposes; one frame per lens, one after the other) or PHONE (the phone's own program, which
        // shortens the time and raises the ISO; the three lenses on the same frame).
        // (The DSG/DCG sensor-mode key of the lens profiles fails the capture on the logical camera: tested, not offered.)
        val ae = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            background = panel()
            setOnClickListener {
                exposure.lowIso = !exposure.lowIso
                showControls()
                message(if (exposure.lowIso) "Auto exposure: low ISO, one frame per lens"
                        else "Auto exposure: the phone's own, one frame for all")
            }
        }
        ae.addView(TextView(this).apply {
            text = "AE"
            setTextColor(0xFF8A8A8A.toInt())
            letterSpacing = 0.08f
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 10f)
            gravity = Gravity.CENTER
        })
        val aeValue = TextView(this).apply {
            setTextColor(Color.WHITE)
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            gravity = Gravity.CENTER
        }
        ae.addView(aeValue)
        chips["AE"] = aeValue
        row.addView(ae, LinearLayout.LayoutParams(0, dp(52), 1f).apply { setMargins(dp(4), 0, dp(4), 0) })
        showControls()
        return row
    }

    /** The slider under the row: the value on the left, AUTO on the right. Hidden until a control is opened. */
    private fun sliderPanel(): LinearLayout {
        sliderRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(14), 0, dp(10), 0)
            visibility = View.INVISIBLE
        }
        sliderLabel = TextView(this).apply {
            setTextColor(Color.WHITE)
            typeface = Typeface.MONOSPACE
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            minWidth = dp(72)
        }
        slider = android.widget.SeekBar(this).apply {
            progressTintList = android.content.res.ColorStateList.valueOf(accent)
            thumbTintList = android.content.res.ColorStateList.valueOf(accent)
            progressBackgroundTintList = android.content.res.ColorStateList.valueOf(0xFF3A3A3A.toInt())
        }
        val auto = TextView(this).apply {
            text = "AUTO"
            setTextColor(Color.WHITE)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            gravity = Gravity.CENTER
            background = panel(radius = 10)
            setOnClickListener { setAuto() }
        }
        sliderRow.addView(sliderLabel, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, dp(40)))
        sliderRow.addView(slider, LinearLayout.LayoutParams(0, dp(40), 1f))
        sliderRow.addView(auto, LinearLayout.LayoutParams(dp(56), dp(30)))
        return sliderRow
    }

    private fun shutterLabel(ns: Long): String =
        if (ns >= 250_000_000L) "%.1fs".format(Locale.US, ns / 1e9) else "1/${(1e9 / ns).roundToInt()}"

    private fun showControls() {
        val e = exposure
        chips["ISO"]?.text = if (e.isoIndex < 0) "AUTO" else "${ISO_STEPS[e.isoIndex]}"
        chips["SHUTTER"]?.text = if (e.shutterIndex < 0) "AUTO" else shutterLabel(SHUTTER_STEPS[e.shutterIndex])
        val manual = e.isoIndex >= 0 || e.shutterIndex >= 0
        chips["EV"]?.text = if (manual) "\u2013" else "%+.1f".format(Locale.US, e.ev)
        chips["WB"]?.text = WB_MODES[e.wbIndex].first
        chips["AE"]?.text = if (manual) "\u2013" else if (e.lowIso) "LOW ISO" else "PHONE"
        cells.forEach { (key, cell) -> cell.background = panel(selected = key == openControl) }
    }

    private fun openControl(key: String) {
        if (openControl == key) {
            openControl = null
            sliderRow.visibility = View.INVISIBLE
            showControls()
            return
        }
        openControl = key
        sliderRow.visibility = View.VISIBLE
        val e = exposure
        slider.setOnSeekBarChangeListener(null)
        when (key) {
            "ISO" -> { slider.max = ISO_STEPS.size; slider.progress = e.isoIndex + 1 }
            "SHUTTER" -> { slider.max = SHUTTER_STEPS.size; slider.progress = e.shutterIndex + 1 }
            "EV" -> { slider.max = 24; slider.progress = (e.ev * 6).roundToInt() + 12 }
            else -> { slider.max = WB_MODES.size - 1; slider.progress = e.wbIndex }
        }
        updateSliderLabel(key)
        slider.setOnSeekBarChangeListener(object : android.widget.SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(bar: android.widget.SeekBar, progress: Int, fromUser: Boolean) {
                if (!fromUser) return
                when (key) {
                    "ISO" -> e.isoIndex = progress - 1
                    "SHUTTER" -> e.shutterIndex = progress - 1
                    "EV" -> e.ev = (progress - 12) / 6.0
                    else -> e.wbIndex = progress
                }
                changed(key)
            }
            override fun onStartTrackingTouch(bar: android.widget.SeekBar) {}
            override fun onStopTrackingTouch(bar: android.widget.SeekBar) {}
        })
        showControls()
    }

    /** The open control back to auto (EV to 0, WB to AUTO). */
    private fun setAuto() {
        val key = openControl ?: return
        val e = exposure
        when (key) {
            "ISO" -> e.isoIndex = -1
            "SHUTTER" -> e.shutterIndex = -1
            "EV" -> e.ev = 0.0
            else -> e.wbIndex = 0
        }
        slider.progress = when (key) {
            "ISO", "SHUTTER" -> 0
            "EV" -> 12
            else -> 0
        }
        changed(key)
    }

    private fun changed(key: String) {
        val e = exposure
        updateSliderLabel(key)
        showControls()
        submit()
        val manual = e.isoIndex >= 0 || e.shutterIndex >= 0
        // The note on manual exposure shows only while ISO or shutter is manual; back on AUTO the usual hint returns.
        if (manual && !perLens(CaptureRequest.SENSOR_SENSITIVITY)) {
            if (key == "ISO" || key == "SHUTTER") message(MANUAL_NOTE)
        } else if (status.text.toString() == MANUAL_NOTE) {
            message(HINT)
        }
    }

    private fun updateSliderLabel(key: String) {
        val e = exposure
        sliderLabel.text = when (key) {
            "ISO" -> if (e.isoIndex < 0) "ISO AUTO" else "ISO ${ISO_STEPS[e.isoIndex]}"
            "SHUTTER" -> if (e.shutterIndex < 0) "SS AUTO" else shutterLabel(SHUTTER_STEPS[e.shutterIndex])
            "EV" -> "%+.1f EV".format(Locale.US, e.ev)
            else -> "WB " + WB_MODES[e.wbIndex].first
        }
    }

    /** The labels, ticks and readout stay upright when the phone is held sideways (the screen itself stays portrait). */
    private fun turnOverlays(rotation: Int) {
        val degrees = when (rotation) {
            90 -> 90f
            180 -> 180f
            270 -> -90f
            else -> 0f
        }
        runOnUiThread {
            // The ticks stay as they are: a turned tick reads as an arrow.
            val views = lenses.map<Lens, View> { it.name } + info
            views.forEach { it.animate().rotation(degrees).setDuration(200).start() }
        }
    }

    /**
     * Tap on a tile: the marker there, then AF on that point (exposure stays on the whole frame). The 17 Ultra takes no per-lens keys, so a
     * point goes to the whole request, and the 1x is the lens that follows it; the 0.6x and 3.2x focus on their own.
     */
    private fun focusAt(lens: Lens, point: Pair<Float, Float>) {
        if (!perLens(CaptureRequest.CONTROL_AF_REGIONS) && lens.id != LEAD) {
            message("The ${lens.label} focuses on its own here; tap the 1x to choose a point")
            return
        }
        // A tap on the box (or near it) takes the point away again.
        lens.focus?.let { old ->
            if (kotlin.math.abs(old.first - point.first) < 0.12f && kotlin.math.abs(old.second - point.second) < 0.12f) {
                clearFocus()
                return
            }
        }
        lenses.forEach { l -> if (l !== lens) { l.focus = null; l.marker.visibility = View.GONE } }
        lens.focus = point
        val size = dp(56)
        lens.marker.translationX = point.first * lens.tile.width - size / 2f
        lens.marker.translationY = point.second * lens.tile.height - size / 2f
        lens.marker.visibility = View.VISIBLE
        applyFocus(lens, trigger = true)
        showActive()
    }

    /** No focus point: continuous AF again on every lens. */
    private fun clearFocus() {
        lenses.forEach { l -> l.focus = null; l.marker.visibility = View.GONE }
        lastFocused = null
        showActive()
        submit()
        message("Continuous AF")
    }

    /** The lens that holds the focus point gets the accent outline. */
    private fun showActive() {
        lenses.forEach { l ->
            l.tile.foreground = if (l === lastFocused) GradientDrawable().apply { setStroke(dp(2), accent) } else null
        }
    }

    /** Physical-camera request keys of the logical camera (what the HAL takes per lens), read once. */
    private val physicalKeys: Set<String> by lazy {
        runCatching {
            getSystemService(CameraManager::class.java).getCameraCharacteristics(LOGICAL)
                .availablePhysicalCameraRequestKeys.orEmpty().map { it.name }.toSet()
        }.getOrDefault(emptySet())
    }

    private fun perLens(key: CaptureRequest.Key<*>): Boolean = key.name in physicalKeys

    /** A request builder with per-lens settings when the HAL takes any. */
    private fun newBuilder(device: CameraDevice, template: Int): CaptureRequest.Builder =
        if (physicalKeys.isNotEmpty()) device.createCaptureRequest(template, lenses.map { it.id }.toSet())
        else device.createCaptureRequest(template)

    /** Sets a key on one lens where the HAL takes it per lens, else on the whole request (all lenses). */
    private fun <T> CaptureRequest.Builder.setFor(key: CaptureRequest.Key<T>, value: T, lens: Lens?) {
        if (lens != null && perLens(key)) setPhysicalCameraKey(key, value, lens.id) else set(key, value)
    }

    /**
     * Focus, exposure and white balance of every request (viewfinder and stills). The tile is the sensor's frame
     * turned upright (sensor orientation 90): a point at (x, y) on the tile is at (y, 1 - x) on the sensor.
     */
    private fun fill(builder: CaptureRequest.Builder) {
        builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE)
        for (l in lenses) {
            val point = l.focus ?: continue
            val array = l.characteristics?.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE) ?: continue
            val sx = (point.second * array.width()).toInt()
            val sy = ((1f - point.first) * array.height()).toInt()
            val half = array.width() / 16
            val rect = android.hardware.camera2.params.MeteringRectangle(
                (sx - half).coerceIn(0, array.width() - 2 * half), (sy - half).coerceIn(0, array.height() - 2 * half),
                2 * half, 2 * half, android.hardware.camera2.params.MeteringRectangle.METERING_WEIGHT_MAX - 1)
            // Without per-lens keys only the last tapped lens can hold the point.
            if (!perLens(CaptureRequest.CONTROL_AF_REGIONS) && l !== lastFocused) continue
            builder.setFor(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO, l)
            builder.setFor(CaptureRequest.CONTROL_AF_REGIONS, arrayOf(rect), l)
            // Focus only: metering on the point (a bright window or screen) left every lens stops too dark.
        }
        val e = exposure
        if (e.isoIndex < 0 && e.shutterIndex < 0) {
            builder.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
            for (l in lenses) {
                val range = l.characteristics?.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_RANGE) ?: continue
                val step = l.characteristics?.get(CameraCharacteristics.CONTROL_AE_COMPENSATION_STEP)?.toDouble() ?: continue
                val steps = (e.ev / step).roundToInt().coerceIn(range.lower, range.upper)
                builder.setFor(CaptureRequest.CONTROL_AE_EXPOSURE_COMPENSATION, steps, l)
            }
        } else {
            // Manual: the value set, the other one as each lens's auto exposure last had it.
            builder.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF)
            for (l in lenses) {
                val isoRange = l.characteristics?.get(CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE)
                val timeRange = l.characteristics?.get(CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE)
                var iso = if (e.isoIndex >= 0) ISO_STEPS[e.isoIndex] else l.autoIso.takeIf { it > 0 } ?: 100
                var time = if (e.shutterIndex >= 0) SHUTTER_STEPS[e.shutterIndex] else l.autoExposureNs.takeIf { it > 0 } ?: 10_000_000L
                if (isoRange != null) iso = iso.coerceIn(isoRange.lower, isoRange.upper)
                if (timeRange != null) time = time.coerceIn(timeRange.lower, timeRange.upper)
                // Without per-lens keys every lens gets the 1x's values.
                if (!perLens(CaptureRequest.SENSOR_SENSITIVITY) && l.id != "2") continue
                val target = if (perLens(CaptureRequest.SENSOR_SENSITIVITY)) l else null
                builder.setFor(CaptureRequest.SENSOR_SENSITIVITY, iso, target)
                builder.setFor(CaptureRequest.SENSOR_EXPOSURE_TIME, time, target)
                builder.setFor(CaptureRequest.SENSOR_FRAME_DURATION, maxOf(time, 33_333_333L), target)
            }
        }
        val awb = WB_MODES[exposure.wbIndex].second
        if (awb == WB_LOCK) {
            builder.set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
            builder.set(CaptureRequest.CONTROL_AWB_LOCK, true)
        } else {
            builder.set(CaptureRequest.CONTROL_AWB_MODE, awb)
            builder.set(CaptureRequest.CONTROL_AWB_LOCK, false)
        }
    }

    /** Sends the viewfinder request again with the current settings; [trigger] starts AF on that lens. */
    private fun submit(trigger: Lens? = null) {
        val s = session ?: return
        val device = camera ?: return
        val h = handler ?: return
        try {
            val builder = newBuilder(device, CameraDevice.TEMPLATE_PREVIEW)
            lenses.forEach { l -> l.preview?.let { builder.addTarget(it) } }
            fill(builder)
            val repeating = builder.build()
            previewRequest = repeating
            s.setRepeatingRequest(repeating, readout, h)
            if (trigger != null && trigger.focus != null) {
                builder.setFor(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START, trigger)
                s.capture(builder.build(), null, h)
            }
        } catch (e: Exception) {
            Log.w(TAG, "submit", e)
            message("Request failed: ${e.message}")
        }
    }

    private fun applyFocus(lens: Lens, trigger: Boolean) {
        if (lens.focus != null) lastFocused = lens
        submit(if (trigger) lens else null)
        Log.i(TAG, "MULTI_FOCUS lens=${lens.id} point=${lens.focus} trigger=$trigger physicalKeys=${physicalKeys.sorted()}")
    }

    private fun showTicks() {
        lenses.forEach { lens ->
            lens.tick.text = if (lens.ticked) "\u2713" else ""
            lens.tick.background = GradientDrawable().apply {
                shape = GradientDrawable.OVAL
                if (lens.ticked) setColor(accent) else setColor(0x66000000)
                setStroke(dp(1), if (lens.ticked) accent else 0xFFBBBBBB.toInt())
            }
        }
        val count = lenses.count { it.ticked }
        countView.text = "$count DNG"
    }

    private fun message(text: String) {
        Log.i(TAG, text)
        runOnUiThread { status.text = text }
    }

    private fun openWhenReady() {
        val h = handler ?: return
        if (camera != null || lenses.any { !it.texture.isAvailable }) return
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return
        val manager = getSystemService(CameraManager::class.java)
        try {
            val logical = manager.getCameraCharacteristics(LOGICAL)
            val physical = logical.physicalCameraIds
            if (!lenses.all { it.id in physical }) {
                message("This phone's camera $LOGICAL has no lenses ${lenses.joinToString { it.id }}")
                return
            }
            for (lens in lenses) {
                val c = manager.getCameraCharacteristics(lens.id)
                lens.characteristics = c
                val map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: error("no stream map for ${lens.id}")
                lens.rawSize = map.getOutputSizes(ImageFormat.RAW_SENSOR)?.maxByOrNull { it.width.toLong() * it.height }
                // Viewfinder: the largest 4:3 preview size up to 1440 wide (three of them stream at once).
                lens.previewSize = map.getOutputSizes(SurfaceTexture::class.java)
                    ?.filter { it.width <= 1440 && it.width * 3 == it.height * 4 }
                    ?.maxByOrNull { it.width.toLong() * it.height }
                    ?: Size(1280, 960)
            }
            manager.openCamera(LOGICAL, object : CameraDevice.StateCallback() {
                override fun onOpened(device: CameraDevice) {
                    camera = device
                    openAttempts = 0
                    createSession(device)
                }
                override fun onDisconnected(device: CameraDevice) {
                    device.close()
                    camera = null
                    message("Camera disconnected")
                }
                override fun onError(device: CameraDevice, error: Int) {
                    device.close()
                    camera = null
                    // Opened from the main camera's lens bar, its camera is still closing (in use / too many
                    // cameras): try again for a few seconds.
                    if ((error == CameraDevice.StateCallback.ERROR_CAMERA_IN_USE ||
                            error == CameraDevice.StateCallback.ERROR_MAX_CAMERAS_IN_USE) && retryOpen()) return
                    message("Camera error $error")
                }
            }, h)
        } catch (e: android.hardware.camera2.CameraAccessException) {
            if (retryOpen()) return
            Log.w(TAG, "open", e)
            message("Open failed: ${e.message}")
        } catch (e: Exception) {
            Log.w(TAG, "open", e)
            message("Open failed: ${e.message}")
        }
    }

    /** Another open in 300 ms, up to 10 times; false once they are used up. */
    private fun retryOpen(): Boolean {
        val h = handler ?: return false
        if (++openAttempts > 10) return false
        Log.i(TAG, "MULTI_OPEN_RETRY attempt=$openAttempts")
        message("Waiting for the camera...")
        h.postDelayed({ openWhenReady() }, 300)
        return true
    }

    private fun createSession(device: CameraDevice) {
        val h = handler ?: return
        try {
            val outputs = mutableListOf<OutputConfiguration>()
            for (lens in lenses) {
                val size = lens.previewSize ?: continue
                val st = lens.texture.surfaceTexture ?: continue
                st.setDefaultBufferSize(size.width, size.height)
                val preview = Surface(st)
                lens.preview = preview
                outputs += OutputConfiguration(preview).apply { setPhysicalCameraId(lens.id) }
                val raw = lens.rawSize ?: continue
                // Room for a LOW ISO stack (STACK_FRAMES) plus one.
                val reader = ImageReader.newInstance(raw.width, raw.height, ImageFormat.RAW_SENSOR, STACK_FRAMES + 1)
                reader.setOnImageAvailableListener({ r ->
                    r.acquireNextImage()?.let { image ->
                        if (lens.wanted > 1) {
                            if (lens.frames.size < lens.wanted) lens.frames += image else image.close()
                        } else { lens.pending?.close(); lens.pending = image }
                    }
                }, h)
                lens.rawReader = reader
                outputs += OutputConfiguration(reader.surface).apply { setPhysicalCameraId(lens.id) }
            }
            val executor = Executor { h.post(it) }
            device.createCaptureSession(SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(s: CameraCaptureSession) {
                        session = s
                        startPreview(device, s)
                    }
                    override fun onConfigureFailed(s: CameraCaptureSession) = message("The camera refused the three-lens session")
                }))
        } catch (e: Exception) {
            Log.w(TAG, "session", e)
            message("Session failed: ${e.message}")
        }
    }

    private fun startPreview(device: CameraDevice, s: CameraCaptureSession) {
        val builder = newBuilder(device, CameraDevice.TEMPLATE_PREVIEW)
        lenses.forEach { lens -> lens.preview?.let { builder.addTarget(it) } }
        fill(builder)
        val request = builder.build()
        previewRequest = request
        framesSinceNs = System.nanoTime()
        s.setRepeatingRequest(request, readout, handler)
        message("${lenses.size} lenses live")
        Log.i(TAG, "MULTI_LIVE " + lenses.joinToString(" ") { "${it.id}:preview=${it.previewSize}:raw=${it.rawSize}" })
    }

    /** Per-lens ISO and shutter from the physical results, and the frame rate, in the fourth tile. */
    private val readout = object : CameraCaptureSession.CaptureCallback() {
        override fun onCaptureCompleted(s: CameraCaptureSession, r: CaptureRequest, result: TotalCaptureResult) {
            val physical = result.physicalCameraTotalResults
            for (lens in lenses) {
                val p = physical[lens.id] ?: continue
                p.get(CaptureResult.SENSOR_SENSITIVITY)?.let { lens.iso = it }
                p.get(CaptureResult.SENSOR_EXPOSURE_TIME)?.let { lens.exposureNs = it }
                // What auto exposure chose, for the value left on auto when the other one is set by hand.
                if (exposure.isoIndex < 0 && exposure.shutterIndex < 0) {
                    lens.autoIso = lens.iso
                    lens.autoExposureNs = lens.exposureNs
                }
            }
            frames++
            val now = System.nanoTime()
            if (now - framesSinceNs >= 1_000_000_000L) {
                fps = frames * 1e9 / (now - framesSinceNs)
                frames = 0
                framesSinceNs = now
                val lines = lenses.map { lens ->
                    val shutter = if (lens.exposureNs > 0) shutterLabel(lens.exposureNs) else "-"
                    lens to "${lens.label.padEnd(5)} ISO ${lens.iso.toString().padEnd(5)} $shutter"
                }
                val rate = "%.1f fps".format(Locale.US, fps)
                runOnUiThread {
                    for ((lens, line) in lines) {
                        val styled = android.text.SpannableString(line)
                        styled.setSpan(android.text.style.ForegroundColorSpan(accent), 0, lens.label.length,
                            android.text.Spannable.SPAN_EXCLUSIVE_EXCLUSIVE)
                        lens.readout.text = styled
                    }
                    fpsView.text = rate
                }
            }
        }
    }

    private fun shoot() {
        val s = session ?: return
        val device = camera ?: return
        val h = handler ?: return
        if (shooting) return
        val chosen = lenses.filter { it.ticked && it.rawReader != null }
        if (chosen.isEmpty()) return
        shooting = true
        message("Taking ${chosen.size} DNG...")
        chosen.forEach { lens ->
            lens.pending?.close(); lens.pending = null
            synchronized(lens.frames) { lens.frames.forEach { it.close() }; lens.frames.clear() }
            lens.wanted = 1
        }
        try {
            val rotation = deviceRotationDegrees
            // Results to wait for: one per lens, or with a LOW ISO stack one per frame plus the reference's alias.
            var expected = chosen.size
            val results = java.util.concurrent.ConcurrentHashMap<String, TotalCaptureResult>()
            val callback = object : CameraCaptureSession.CaptureCallback() {
                override fun onCaptureCompleted(s2: CameraCaptureSession, r: CaptureRequest, result: TotalCaptureResult) {
                    // One request for all the lenses (tag null), or one per lens (its id as the tag).
                    // LOW ISO: "<id>#<n>", n = the frame of that lens; the reference (n = 0) also goes under the id.
                    val tag = r.tag as? String
                    if (tag == null) chosen.forEach { results[it.id] = result } else {
                        results[tag] = result
                        if (tag.endsWith("#0")) results[tag.substringBefore('#')] = result
                    }
                    if (results.size == expected) waitForImages(chosen, results, rotation, System.nanoTime())
                }
                override fun onCaptureFailed(s2: CameraCaptureSession, r: CaptureRequest,
                                             failure: android.hardware.camera2.CaptureFailure) {
                    shooting = false
                    message("Capture failed (${failure.reason})")
                }
            }
            val e = exposure
            val perLensShots = e.lowIso && e.isoIndex < 0 && e.shutterIndex < 0 &&
                !perLens(CaptureRequest.SENSOR_SENSITIVITY) && chosen.all { it.autoIso > 0 && it.autoExposureNs > 0L }
            if (perLensShots) {
                // LOW ISO: the 17 Ultra takes one exposure per request for the three lenses, and one exposure for all
                // left the 0.6x and the 3.2x 3 EV under (7-8x gain when developed, very noisy). So one request per
                // lens on consecutive frames, each with that lens's own exposure and only that lens's RAW.
                // Rawr 17U fork (Paulo, Dec 7): STACK_FRAMES frames of each lens, averaged into one DNG (MultiStack):
                // four times the light at the same handheld time, so less noise without a lower ISO's dark frame.
                // debug.rawr.multi_frames (1-4, adb only) sets the count, for A/B tests on one scene.
                val stackFrames = com.rawr.camera.integration.SystemPropertiesUtil.get("debug.rawr.multi_frames")
                    ?.toIntOrNull()?.coerceIn(1, STACK_FRAMES) ?: STACK_FRAMES
                chosen.forEach { it.wanted = stackFrames }
                expected = chosen.size * (stackFrames + 1)
                val requests = chosen.flatMap { lens ->
                    (0 until stackFrames).map { n ->
                        newBuilder(device, CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
                            lenses.forEach { l -> l.preview?.let { addTarget(it) } }
                            lens.rawReader?.let { addTarget(it.surface) }
                            fill(this)
                            lowIsoExposure(this, lens)
                            setTag("${lens.id}#$n")
                        }.build()
                    }
                }
                s.captureBurst(requests, callback, h)
            } else {
                val request = newBuilder(device, CameraDevice.TEMPLATE_STILL_CAPTURE).apply {
                    lenses.forEach { lens -> lens.preview?.let { addTarget(it) } }
                    chosen.forEach { lens -> lens.rawReader?.let { addTarget(it.surface) } }
                    fill(this)
                }.build()
                s.capture(request, callback, h)
            }
        } catch (e: Exception) {
            shooting = false
            Log.w(TAG, "shoot", e)
            message("Capture failed: ${e.message}")
        }
    }

    /**
     * Auto exposure, LOW ISO: the phone's program picks short times and a high ISO (1/100 s ISO 300 indoors, where the
     * main camera took 1/27 s ISO 67). The request takes [lens]'s own metered exposure instead, moved to the lowest
     * ISO a handheld time allows (1/30 s; 1/50 s on the tele).
     *
     * Rawr 17U fork (Paulo, Dec 6): the ISO stops at the lens's analog limit (SENSOR_MAX_ANALOG_SENSITIVITY). Past it
     * the gain is digital: it adds no detail and only clips highlights sooner (dark room, multi12: 0.6x ISO 3600, 1x
     * 983, 3.2x 2560). The frame comes out darker and the Renderer, which meters every multi-lens DNG to the camera's
     * key (up to 64x), brings it up with the same noise and the highlights kept.
     */
    private fun lowIsoExposure(builder: CaptureRequest.Builder, lens: Lens) {
        val isoRange = lens.characteristics?.get(CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE) ?: return
        val analogMax = lens.characteristics?.get(CameraCharacteristics.SENSOR_MAX_ANALOG_SENSITIVITY)
            ?.takeIf { it >= isoRange.lower } ?: isoRange.upper
        val product = lens.autoIso.toDouble() * lens.autoExposureNs
        val longest = if (lens.id == TELE) HANDHELD_TELE_NS else HANDHELD_NS
        val time = (product / isoRange.lower).toLong().coerceIn(100_000L, longest)
        val metered = (product / time).roundToInt().coerceIn(isoRange.lower, isoRange.upper)
        val iso = metered.coerceAtMost(analogMax)
        builder.set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_OFF)
        builder.set(CaptureRequest.SENSOR_SENSITIVITY, iso)
        builder.set(CaptureRequest.SENSOR_EXPOSURE_TIME, time)
        builder.set(CaptureRequest.SENSOR_FRAME_DURATION, maxOf(time, 33_333_333L))
        Log.i(TAG, "MULTI_LOW_ISO lens=${lens.id} auto=${lens.autoIso}/${lens.autoExposureNs} used=$iso/$time " +
            "metered=$metered analogMax=$analogMax range=${isoRange.lower}-${isoRange.upper}")
    }

    /** The RAW images arrive on their own readers, about when the result does: wait up to 2 s for all of them. */
    private fun waitForImages(chosen: List<Lens>, results: Map<String, TotalCaptureResult>, rotation: Int, sinceNs: Long) {
        val h = handler ?: return
        val waiting = chosen.any { lens -> if (lens.wanted > 1) lens.frames.size < lens.wanted else lens.pending == null }
        if (waiting && System.nanoTime() - sinceNs < 2_000_000_000L) {
            h.postDelayed({ waitForImages(chosen, results, rotation, sinceNs) }, 10)
            return
        }
        // A stack: the frames that came (the first is the reference); the reader takes no more for this shot.
        val stacks = chosen.associateWith { lens ->
            synchronized(lens.frames) { lens.frames.toList().also { lens.frames.clear(); lens.wanted = 1 } }
        }
        val taken = chosen.mapNotNull { lens ->
            val stack = stacks[lens].orEmpty()
            if (stack.isNotEmpty()) lens to stack.first()
            else lens.pending?.let { image -> lens.pending = null; lens to image }
        }
        val missing = chosen.size - taken.size
        val stamp = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date())
        (ioHandler ?: h).post {
            val saved = mutableListOf<Pair<android.net.Uri, String>>()
            for ((lens, image) in taken) {
                val stack = stacks[lens].orEmpty()
                try {
                    saved += save(lens, image, results[lens.id] ?: error("no result"), rotation, stamp, stack.drop(1))
                } catch (e: Exception) {
                    Log.w(TAG, "save ${lens.id}", e)
                } finally {
                    image.close()
                    stack.drop(1).forEach { it.close() }
                }
            }
            shooting = false
            // The three JPEGs go to the Renderer in one batch, so they all come even if Rawr is left meanwhile.
            if (saved.isNotEmpty()) LoficJpegQueue.addAll(this, saved)
            message("Saved ${saved.size} DNG" + (if (missing > 0) " ($missing lens(es) sent no RAW)" else "") +
                (if (saved.isNotEmpty()) ". JPEG when you leave this screen, about 15 s each" else ""))
            Log.i(TAG, "MULTI_SAVED " + saved.joinToString(" ") { it.second } + " missing=$missing")
        }
    }

    private fun save(lens: Lens, image: Image, result: TotalCaptureResult, rotation: Int,
                     stamp: String, others: List<Image> = emptyList()): Pair<android.net.Uri, String> {
        val c = lens.characteristics ?: error("no characteristics")
        val physical = result.physicalCameraTotalResults[lens.id] ?: error("no result for ${lens.id}")
        // The Renderer reads the exposure mode from the name: _MAN = manual (developed as taken), _EVm15 = -1.5 EV.
        val shotExposure = exposure
        val tag = when {
            shotExposure.isoIndex >= 0 || shotExposure.shutterIndex >= 0 -> "_MAN"
            shotExposure.ev != 0.0 ->
                "_EV" + (if (shotExposure.ev < 0) "m" else "p") + Math.round(Math.abs(shotExposure.ev) * 10)
            else -> ""
        }
        val name = "RAWR_${stamp}_MULTI_${lens.label.replace(".", "")}$tag.dng"
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, name)
            put(MediaStore.MediaColumns.MIME_TYPE, "image/x-adobe-dng")
            put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DCIM + "/Camera")
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val uri = contentResolver.insert(MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values)
            ?: error("MediaStore insert failed")
        try {
            DngCreator(c, physical).use { dng ->
                // The TIFF orientation values are the EXIF ones (1, 3, 6, 8).
                dng.setOrientation(LoficSaver.tiffOrientation(c.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90, rotation))
                val stacked = if (others.isEmpty()) null else MultiStack.merge(c, physical, image, others, lens.label)
                contentResolver.openOutputStream(uri)?.use { out ->
                    BufferedOutputStream(out, 1 shl 20).use {
                        if (stacked == null) dng.writeImage(it, image)
                        else {
                            // The stack's noise is about 1/frames of one frame's (variance): its NoiseProfile says so,
                            // so the Renderer's profiled denoise does not clean it as a single frame.
                            val bytes = java.io.ByteArrayOutputStream(image.width * image.height * 2 + (1 shl 20))
                            dng.writeByteBuffer(bytes, Size(image.width, image.height), stacked, 0L)
                            val dngBytes = bytes.toByteArray()
                            MultiStack.scaleNoiseProfile(dngBytes, 1.0 / (others.size + 1))
                            it.write(dngBytes)
                        }
                    }
                } ?: error("no output stream")
            }
            values.clear()
            values.put(MediaStore.MediaColumns.IS_PENDING, 0)
            contentResolver.update(uri, values, null, null)
        } catch (e: Exception) {
            contentResolver.delete(uri, null, null)
            throw e
        }
        return uri to name
    }

    private fun closeCamera() {
        try { session?.close() } catch (ignored: Exception) {}
        session = null
        try { camera?.close() } catch (ignored: Exception) {}
        camera = null
        for (lens in lenses) {
            lens.pending?.close()
            lens.pending = null
            lens.rawReader?.close()
            lens.rawReader = null
            lens.preview?.release()
            lens.preview = null
        }
        shooting = false
    }

    private companion object {
        const val TAG = "RawrMulti"
        const val LOGICAL = "0"
        const val HINT = "Tap the 1x to focus, tap the box again to clear \u00b7 tick = save that lens"
        const val MANUAL_NOTE = "Manual: the same ISO and shutter on the three lenses; each lets in a different amount of light"
        const val STACK_FRAMES = 4  // LOW ISO: frames of each lens averaged into its DNG
        const val HANDHELD_NS = 33_333_333L  // 1/30 s: the longest time LOW ISO auto exposure uses
        const val HANDHELD_TELE_NS = 20_000_000L  // 1/50 s on the tele
        const val TELE = "4"
        const val LEAD = "2"  // the 1x: the lens a whole-request focus point lands on
        // Xiaomi 17 Ultra: the logical camera 0's physical cameras, in grid order.
        val PHYSICAL = listOf("3" to "0.6x", "2" to "1x", "4" to "3.2x")
        val ISO_STEPS = intArrayOf(50, 64, 80, 100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000,
            2500, 3200, 4000, 5000, 6400)
        val SHUTTER_STEPS = longArrayOf(250_000L, 500_000L, 1_000_000L, 2_000_000L, 4_000_000L, 8_000_000L, 16_666_667L,
            33_333_333L, 66_666_667L, 125_000_000L, 250_000_000L, 500_000_000L)
        const val WB_LOCK = -1
        val WB_MODES = listOf(
            "AUTO" to CaptureRequest.CONTROL_AWB_MODE_AUTO,
            "LOCK" to WB_LOCK,
            "DAY" to CaptureRequest.CONTROL_AWB_MODE_DAYLIGHT,
            "CLOUD" to CaptureRequest.CONTROL_AWB_MODE_CLOUDY_DAYLIGHT,
            "SHADE" to CaptureRequest.CONTROL_AWB_MODE_SHADE,
            "TUNGST" to CaptureRequest.CONTROL_AWB_MODE_INCANDESCENT,
            "FLUOR" to CaptureRequest.CONTROL_AWB_MODE_FLUORESCENT
        )
    }
}
