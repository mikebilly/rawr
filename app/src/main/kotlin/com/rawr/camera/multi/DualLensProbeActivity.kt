package com.rawr.camera.multi

import android.annotation.SuppressLint
import android.app.Activity
import android.content.ContentValues
import android.graphics.Color
import android.graphics.ImageFormat
import android.graphics.Typeface
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.hardware.camera2.params.OutputConfiguration
import android.hardware.camera2.params.SessionConfiguration
import android.media.ImageReader
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.HandlerThread
import android.provider.MediaStore
import android.util.Log
import android.util.Range
import android.util.Size
import android.view.WindowManager
import android.widget.ScrollView
import android.widget.TextView
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.TimeUnit

/**
 * Rawr 17U fork, mikebilly (Dec 14): dual-lens probe (test). Can the 17 Ultra stream RAW from two rear lenses at
 * video rate at once, and switch between them without reopening the camera? That decides whether the zoom dial can
 * change lens mid-recording seamlessly, as the stock camera does. It tries, in turn:
 *  - each lens alone, opened directly (as Rawr records today) and through the logical camera 0;
 *  - main and tele RAW in one logical-camera session: streaming one, switching the request to the other (the gap),
 *    and both at once;
 *  - main and tele opened as two separate cameras at the same time.
 * Each at 30 and 60 fps. The report shows on screen and is saved to Download/RAWR/dual_probe_*.txt.
 */
@SuppressLint("MissingPermission", "SetTextI18n")
class DualLensProbeActivity : Activity() {
    private lateinit var view: TextView
    private val report = StringBuilder()
    private var thread: HandlerThread? = null
    private var handler: Handler? = null
    @Volatile private var cancelled = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        view = TextView(this).apply {
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.BLACK)
            typeface = Typeface.MONOSPACE
            textSize = 11f
            setPadding(24, 96, 24, 96)
        }
        setContentView(ScrollView(this).apply { setBackgroundColor(Color.BLACK); addView(view) })
        line("Dual-lens probe: keep the phone still and wait (about a minute).")
        val t = HandlerThread("dual-probe").also { it.start() }
        thread = t
        handler = Handler(t.looper)
        Thread({ runAll() }, "dual-probe-main").start()
    }

    override fun onDestroy() {
        // The probe thread stops at its next step and quits the camera thread itself (runAll's finally): quitting it
        // here left a camera opened meanwhile with no callback, never closed.
        cancelled = true
        super.onDestroy()
    }

    private fun line(text: String) {
        Log.i(TAG, "DUAL_PROBE $text")
        synchronized(report) { report.append(text).append('\n') }
        runOnUiThread { view.append(text + "\n") }
    }

    private fun runAll() {
        try {
            // Give the main camera time to close (the probe is opened from Settings).
            Thread.sleep(1500)
            val manager = getSystemService(CameraManager::class.java)
            line("device=${android.os.Build.MODEL} (${android.os.Build.DEVICE}) android=${android.os.Build.VERSION.RELEASE}")
            line("cameras=${manager.cameraIdList.joinToString()}")
            val logical = manager.getCameraCharacteristics(LOGICAL)
            val physical = logical.physicalCameraIds
            line("logical $LOGICAL physical=${physical.joinToString()}")
            for (id in (manager.cameraIdList.toList() + physical).distinct()) describe(manager, id)
            if (MAIN !in physical || TELE !in physical) {
                line("!! camera $LOGICAL has no $MAIN/$TELE: stop")
                return
            }
            val mainSize = rawSize(manager, MAIN)
            val teleSize = rawSize(manager, TELE)
            line("test RAW sizes: main $MAIN=$mainSize tele $TELE=$teleSize")
            if (mainSize == null || teleSize == null) return
            // Dec 15: all three rear lenses at once (the clicks and gaps of a lens switch come from opening and
            // closing cameras). Listen for the lens click at each "switch" line.
            val wideSize = rawSize(manager, WIDE)
            if (wideSize != null && WIDE in physical) {
                for (fps in listOf(30, 60)) {
                    if (cancelled) return
                    line("")
                    line("===== three lenses, $fps fps =====")
                    logicalThree(manager, mainSize, wideSize, teleSize, fps)
                    threeDevices(manager, mainSize, wideSize, teleSize, fps)
                }
            } else line("!! no ultra-wide $WIDE in camera $LOGICAL")
            for (fps in listOf(30, 60)) {
                if (cancelled) return
                line("")
                line("===== $fps fps =====")
                direct(manager, TELE, teleSize, fps)
                direct(manager, MAIN, mainSize, fps)
                logicalTests(manager, mainSize, teleSize, fps)
                twoDevices(manager, mainSize, teleSize, fps)
            }
            line("")
            line("done")
        } catch (e: Throwable) {
            line("!! probe stopped: ${e.javaClass.simpleName}: ${e.message}")
        } finally {
            save()
            thread?.quitSafely()
        }
    }

    private fun describe(manager: CameraManager, id: String) {
        try {
            val c = manager.getCameraCharacteristics(id)
            val map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return
            val caps = c.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES)?.toList() ?: emptyList()
            val focal = c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)?.joinToString() ?: "?"
            val raws = map.getOutputSizes(ImageFormat.RAW_SENSOR)?.joinToString(" ") { s ->
                val d = map.getOutputMinFrameDuration(ImageFormat.RAW_SENSOR, s)
                "${s.width}x${s.height}@" + (if (d > 0) "%.0f".format(Locale.US, 1e9 / d) else "?")
            } ?: "none"
            val fpsRanges = c.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)?.joinToString(" ") ?: "?"
            line("cam $id facing=${c.get(CameraCharacteristics.LENS_FACING)} focal=$focal logical=${11 in caps} raw=$raws fps=$fpsRanges")
        } catch (e: Exception) {
            line("cam $id: ${e.message}")
        }
    }

    /** 4080x3072 if offered (what Rawr's video reads), else the smallest RAW at least 3840 wide, else the largest. */
    private fun rawSize(manager: CameraManager, id: String): Size? {
        val map = manager.getCameraCharacteristics(id).get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return null
        val sizes = map.getOutputSizes(ImageFormat.RAW_SENSOR)?.toList() ?: return null
        return sizes.firstOrNull { it.width == 4080 && it.height == 3072 }
            ?: sizes.filter { it.width >= 3840 }.minByOrNull { it.width.toLong() * it.height }
            ?: sizes.maxByOrNull { it.width.toLong() * it.height }
    }

    // ---- building blocks ----

    private class Sink(val name: String, size: Size, h: Handler) {
        val reader: ImageReader = ImageReader.newInstance(size.width, size.height, ImageFormat.RAW_SENSOR, 6)
        val stamps = java.util.Collections.synchronizedList(mutableListOf<Long>())
        init {
            reader.setOnImageAvailableListener({ r ->
                while (true) {
                    val image = try { r.acquireNextImage() } catch (_: IllegalStateException) { null } ?: break
                    stamps += image.timestamp
                    image.close()
                }
            }, h)
        }
        fun clear() = stamps.clear()
        fun count() = stamps.size
        fun fps(): Double {
            val s = synchronized(stamps) { stamps.toList() }
            if (s.size < 3) return 0.0
            return (s.size - 1) * 1e9 / (s.last() - s.first())
        }
        fun close() = reader.close()
    }

    private fun open(manager: CameraManager, id: String): CameraDevice? {
        repeat(6) { attempt ->
            // Closed screen: no more cameras (the main screen has its own open again).
            if (cancelled) return null
            val latch = CountDownLatch(1)
            var device: CameraDevice? = null
            var error = 0
            val abandoned = java.util.concurrent.atomic.AtomicBoolean(false)
            try {
                manager.openCamera(id, object : CameraDevice.StateCallback() {
                    override fun onOpened(d: CameraDevice) {
                        // Opened after the wait gave up, or after the screen closed: nobody would close it.
                        if (abandoned.get() || cancelled) d.close() else device = d
                        latch.countDown()
                    }
                    override fun onDisconnected(d: CameraDevice) { d.close(); error = -1; latch.countDown() }
                    override fun onError(d: CameraDevice, e: Int) { d.close(); error = e; latch.countDown() }
                }, handler)
            } catch (e: Exception) {
                line("   open $id: ${e.message}")
                Thread.sleep(500)
                return@repeat
            }
            if (!latch.await(5, TimeUnit.SECONDS)) abandoned.set(true)
            device?.let { return it }
            line("   open $id failed error=$error (attempt ${attempt + 1})")
            Thread.sleep(500)
        }
        return null
    }

    private fun configure(device: CameraDevice, outputs: List<OutputConfiguration>): CameraCaptureSession? {
        val h = handler ?: return null
        val config = SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, Executor { h.post(it) },
            object : CameraCaptureSession.StateCallback() {
                override fun onConfigured(s: CameraCaptureSession) { configured = s; configLatch.countDown() }
                override fun onConfigureFailed(s: CameraCaptureSession) { configured = null; configLatch.countDown() }
            })
        try {
            val supported = device.isSessionConfigurationSupported(config)
            line("   isSessionConfigurationSupported=$supported")
        } catch (e: Exception) {
            line("   isSessionConfigurationSupported: ${e.javaClass.simpleName} ${e.message}")
        }
        configured = null
        configLatch = CountDownLatch(1)
        return try {
            device.createCaptureSession(config)
            configLatch.await(6, TimeUnit.SECONDS)
            configured
        } catch (e: Exception) {
            line("   configure: ${e.message}")
            null
        }
    }
    @Volatile private var configured: CameraCaptureSession? = null
    @Volatile private var configLatch = CountDownLatch(1)

    private fun request(device: CameraDevice, fps: Int, targets: List<Sink>): CaptureRequest =
        device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
            targets.forEach { addTarget(it.reader.surface) }
            set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(fps, fps))
        }.build()

    private fun stream(session: CameraCaptureSession, req: CaptureRequest, ms: Long, sinks: List<Sink>) {
        sinks.forEach { it.clear() }
        session.setRepeatingRequest(req, null, handler)
        Thread.sleep(ms)
    }

    private fun result(label: String, sinks: List<Sink>) =
        line("   $label: " + sinks.joinToString("  ") { "${it.name} %.1f fps (%d)".format(Locale.US, it.fps(), it.count()) })

    // ---- tests ----

    private fun direct(manager: CameraManager, id: String, size: Size, fps: Int) {
        line("-- $id alone, opened directly, ${size.width}x${size.height}")
        val h = handler ?: return
        val device = open(manager, id) ?: return
        val sink = Sink(id, size, h)
        try {
            val session = configure(device, listOf(OutputConfiguration(sink.reader.surface)))
            if (session == null) { line("   REFUSED"); return }
            stream(session, request(device, fps, listOf(sink)), 2500, listOf(sink))
            result("streaming", listOf(sink))
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            sink.close()
        }
    }

    private fun logicalTests(manager: CameraManager, mainSize: Size, teleSize: Size, fps: Int) {
        val h = handler ?: return
        line("-- logical $LOGICAL with main $MAIN and tele $TELE RAW in one session")
        val device = open(manager, LOGICAL) ?: return
        val main = Sink("main", mainSize, h)
        val tele = Sink("tele", teleSize, h)
        try {
            val outputs = listOf(
                OutputConfiguration(main.reader.surface).apply { setPhysicalCameraId(MAIN) },
                OutputConfiguration(tele.reader.surface).apply { setPhysicalCameraId(TELE) }
            )
            val session = configure(device, outputs)
            if (session == null) {
                line("   REFUSED both; trying each alone in the logical camera")
                device.close()
                Thread.sleep(400)
                logicalAlone(manager, MAIN, mainSize, fps)
                logicalAlone(manager, TELE, teleSize, fps)
                return
            }
            val sinks = listOf(main, tele)
            val onlyMain = request(device, fps, listOf(main))
            val onlyTele = request(device, fps, listOf(tele))
            stream(session, onlyMain, 2500, sinks)
            result("main only", sinks)
            switchGap(session, onlyTele, main, tele, "main -> tele")
            result("tele only", sinks)
            switchGap(session, onlyMain, tele, main, "tele -> main")
            stream(session, request(device, fps, sinks), 2500, sinks)
            result("both at once", sinks)
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            main.close()
            tele.close()
        }
    }

    /** Streams [from] (already running), changes the request to [to], and reports the gap between the two lenses. */
    private fun switchGap(session: CameraCaptureSession, toReq: CaptureRequest, from: Sink, to: Sink, label: String) {
        from.clear(); to.clear()
        Thread.sleep(500)
        val before = synchronized(from.stamps) { from.stamps.toList() }
        val period = if (before.size > 2) (before.last() - before.first()) / (before.size - 1) else 0L
        session.setRepeatingRequest(toReq, null, handler)
        Thread.sleep(2500)
        val fromAll = synchronized(from.stamps) { from.stamps.toList() }
        val toAll = synchronized(to.stamps) { to.stamps.toList() }
        if (fromAll.isEmpty() || toAll.isEmpty()) {
            line("   $label: no frames (from ${fromAll.size}, to ${toAll.size})")
            return
        }
        val gapMs = (toAll.first() - fromAll.last()) / 1e6
        line("   $label: gap %.1f ms (%.1f frames), new lens %.1f fps".format(
            Locale.US, gapMs, if (period > 0) gapMs * 1e6 / period else 0.0, to.fps()))
    }

    private fun logicalAlone(manager: CameraManager, id: String, size: Size, fps: Int) {
        val h = handler ?: return
        line("-- logical $LOGICAL with $id RAW alone")
        val device = open(manager, LOGICAL) ?: return
        val sink = Sink(id, size, h)
        try {
            val session = configure(device, listOf(OutputConfiguration(sink.reader.surface).apply { setPhysicalCameraId(id) }))
            if (session == null) { line("   REFUSED"); return }
            stream(session, request(device, fps, listOf(sink)), 2500, listOf(sink))
            result("streaming", listOf(sink))
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            sink.close()
        }
    }

    private fun twoDevices(manager: CameraManager, mainSize: Size, teleSize: Size, fps: Int) {
        val h = handler ?: return
        line("-- main $MAIN and tele $TELE opened as two cameras at once")
        val a = open(manager, MAIN) ?: return
        val b = open(manager, TELE)
        if (b == null) {
            line("   second camera refused while the first is open")
            a.close(); Thread.sleep(400); return
        }
        val main = Sink("main", mainSize, h)
        val tele = Sink("tele", teleSize, h)
        try {
            val sa = configure(a, listOf(OutputConfiguration(main.reader.surface)))
            val sb = configure(b, listOf(OutputConfiguration(tele.reader.surface)))
            if (sa == null || sb == null) { line("   REFUSED (main ${sa != null}, tele ${sb != null})"); return }
            main.clear(); tele.clear()
            sa.setRepeatingRequest(request(a, fps, listOf(main)), null, handler)
            sb.setRepeatingRequest(request(b, fps, listOf(tele)), null, handler)
            Thread.sleep(2500)
            result("both streaming", listOf(main, tele))
            sa.close(); sb.close()
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            a.close(); b.close()
            Thread.sleep(400)
            main.close(); tele.close()
        }
    }

    /** Main, ultra-wide and tele RAW in one logical-camera session: switching between all three, then all at once. */
    private fun logicalThree(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size, fps: Int) {
        val h = handler ?: return
        line("-- logical $LOGICAL with main $MAIN, wide $WIDE and tele $TELE RAW in one session")
        val device = open(manager, LOGICAL) ?: return
        val main = Sink("main", mainSize, h)
        val wide = Sink("wide", wideSize, h)
        val tele = Sink("tele", teleSize, h)
        try {
            val outputs = listOf(
                OutputConfiguration(main.reader.surface).apply { setPhysicalCameraId(MAIN) },
                OutputConfiguration(wide.reader.surface).apply { setPhysicalCameraId(WIDE) },
                OutputConfiguration(tele.reader.surface).apply { setPhysicalCameraId(TELE) }
            )
            val session = configure(device, outputs)
            if (session == null) { line("   REFUSED"); return }
            val sinks = listOf(main, wide, tele)
            val only = mapOf(main to request(device, fps, listOf(main)), wide to request(device, fps, listOf(wide)),
                tele to request(device, fps, listOf(tele)))
            stream(session, only.getValue(main), 2000, sinks)
            result("main only", sinks)
            var from = main
            for (to in listOf(wide, main, tele, main, wide, tele, main)) {
                line("   switch ${from.name} -> ${to.name} now (listen)")
                Thread.sleep(1200)
                switchGap(session, only.getValue(to), from, to, "${from.name} -> ${to.name}")
                from = to
            }
            stream(session, request(device, fps, sinks), 2500, sinks)
            result("all three at once", sinks)
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            main.close(); wide.close(); tele.close()
        }
    }

    /** Main, ultra-wide and tele opened as three cameras at once, all streaming. */
    private fun threeDevices(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size, fps: Int) {
        val h = handler ?: return
        line("-- main $MAIN, wide $WIDE and tele $TELE opened as three cameras at once")
        val devices = mutableListOf<CameraDevice>()
        val sinks = listOf(Sink("main", mainSize, h), Sink("wide", wideSize, h), Sink("tele", teleSize, h))
        try {
            for (id in listOf(MAIN, WIDE, TELE)) {
                val d = open(manager, id)
                if (d == null) { line("   camera $id refused with ${devices.size} open"); return }
                devices += d
            }
            val sessions = devices.zip(sinks).map { (d, sink) -> configure(d, listOf(OutputConfiguration(sink.reader.surface))) }
            if (sessions.any { it == null }) { line("   REFUSED (" + sessions.map { it != null }.joinToString() + ")"); return }
            sinks.forEach { it.clear() }
            sessions.zip(devices.zip(sinks)).forEach { (s, ds) -> s!!.setRepeatingRequest(request(ds.first, fps, listOf(ds.second)), null, handler) }
            Thread.sleep(3000)
            result("all three streaming", sinks)
            sessions.forEach { it?.close() }
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            devices.forEach { it.close() }
            Thread.sleep(400)
            sinks.forEach { it.close() }
        }
    }

    private fun save() {
        val name = "dual_probe_" + SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date()) + ".txt"
        try {
            val values = ContentValues().apply {
                put(MediaStore.Downloads.DISPLAY_NAME, name)
                put(MediaStore.Downloads.MIME_TYPE, "text/plain")
                put(MediaStore.Downloads.RELATIVE_PATH, "${Environment.DIRECTORY_DOWNLOADS}/RAWR")
            }
            val uri = checkNotNull(contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values))
            contentResolver.openOutputStream(uri)?.use { it.write(synchronized(report) { report.toString() }.toByteArray()) }
            line("saved Download/RAWR/$name")
        } catch (e: Exception) {
            line("!! save failed: ${e.message}")
        }
    }

    private companion object {
        const val TAG = "RawrDualProbe"
        const val LOGICAL = "0"
        const val MAIN = "2"
        const val TELE = "4"
        const val WIDE = "3"
    }
}
