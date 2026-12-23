package com.rawr.camera.multi

import android.annotation.SuppressLint
import android.app.Activity
import android.content.ContentValues
import android.content.Intent
import android.content.IntentFilter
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
import android.os.BatteryManager
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.HandlerThread
import android.os.PowerManager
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
 *
 * Dec 23 (lens8): by default it now runs the camera 0 power test instead (runPower): which way of keeping three lenses
 * ready costs the least power and switches the smoothest, at 60 fps. Run it unplugged. Extra "full" = the old tests.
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
        line(if (intent.getBooleanExtra(EXTRA_FULL, false)) "Dual-lens probe: keep the phone still and wait (about a minute)."
             else "Camera 0 power test: UNPLUG the phone, keep it still, screen on, and wait (about 4 minutes).")
        val t = HandlerThread("dual-probe").also { it.start() }
        thread = t
        handler = Handler(t.looper)
        val full = intent.getBooleanExtra(EXTRA_FULL, false)
        Thread({ if (full) runAll() else runPower() }, "dual-probe-main").start()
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

    // ---- Dec 23: camera 0 power test ----

    /** Battery power, sampled every 500 ms while it runs (CURRENT_NOW x voltage; unplugged, it is the phone's draw). */
    private inner class Power {
        private val watts = java.util.Collections.synchronizedList(mutableListOf<Double>())
        @Volatile private var running = true
        private val sampler = Thread({
            while (running) {
                sample()?.let { watts += it }
                try { Thread.sleep(500) } catch (_: InterruptedException) { break }
            }
        }, "probe-power").also { it.start() }
        fun stop(): Double {
            running = false
            sampler.interrupt()
            sampler.join(1000)
            val w = synchronized(watts) { watts.toList() }
            // The first second still carries the step before (the camera opening): left out.
            val steady = if (w.size > 4) w.drop(2) else w
            return if (steady.isEmpty()) Double.NaN else steady.average()
        }
    }
    private fun sample(): Double? {
        val bm = getSystemService(BatteryManager::class.java) ?: return null
        val raw = bm.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        if (raw == Long.MIN_VALUE || raw == 0L) return null
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED)) ?: return null
        val mv = battery.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0)
        if (mv <= 0) return null
        // Microamps by the API; some kernels report milliamps (|value| under 20 A as mA would be > 20000).
        val amps = kotlin.math.abs(raw).let { if (it < 20_000) it / 1e3 else it / 1e6 }
        return amps * mv / 1000.0
    }
    private fun thermal(): String {
        val pm = getSystemService(PowerManager::class.java)
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val temp = (battery?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) ?: 0) / 10.0
        val plugged = (battery?.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) ?: 0) != 0
        val headroom = try { pm?.getThermalHeadroom(10) ?: Float.NaN } catch (_: Exception) { Float.NaN }
        return "battery %.1f C, thermal status %d, headroom %.2f%s".format(Locale.US, temp, pm?.currentThermalStatus ?: -1,
            headroom, if (plugged) ", PLUGGED IN (power numbers are not valid)" else "")
    }

    /** A small YUV stream (what a RAW-less parked lens sends in the app). */
    private class SmallSink(val name: String, h: Handler) {
        val reader: ImageReader = ImageReader.newInstance(320, 240, ImageFormat.YUV_420_888, 4)
        @Volatile var frames = 0
        init {
            reader.setOnImageAvailableListener({ r ->
                while (true) {
                    val image = try { r.acquireNextImage() } catch (_: IllegalStateException) { null } ?: break
                    frames++
                    image.close()
                }
            }, h)
        }
        fun close() = reader.close()
    }

    private data class Row(val name: String, val watts: Double, val fps: Double, val note: String)
    private val rows = mutableListOf<Row>()

    private fun runPower() {
        try {
            Thread.sleep(1500)
            val manager = getSystemService(CameraManager::class.java)
            line("device=${android.os.Build.MODEL} android=${android.os.Build.VERSION.RELEASE}")
            line("start: ${thermal()}")
            val logical = manager.getCameraCharacteristics(LOGICAL)
            val physical = logical.physicalCameraIds
            line("logical $LOGICAL physical=${physical.joinToString()}")
            logicalInfo(logical)
            val mainSize = rawSize(manager, MAIN)
            val wideSize = rawSize(manager, WIDE)
            val teleSize = rawSize(manager, TELE)
            line("RAW sizes: main=$mainSize wide=$wideSize tele=$teleSize")
            if (mainSize == null || wideSize == null || teleSize == null || !physical.containsAll(listOf(MAIN, WIDE, TELE))) {
                line("!! the three rear lenses are not all in camera $LOGICAL: stop")
                return
            }
            val tests = listOf<Pair<String, () -> Unit>>(
                "A no camera (screen on)" to { idleWindow() },
                "B 1x alone, RAW (one camera, the floor)" to { singleLens(manager, mainSize) },
                "C camera 0: three lenses ready, RAW from one, switching" to { logicalSwitching(manager, mainSize, wideSize, teleSize) },
                "D three cameras, two RAW-less (the app today)" to { threeDevicesRawless(manager, mainSize) },
                "E camera 0 again (heat order check)" to { logicalSwitching(manager, mainSize, wideSize, teleSize) },
            )
            for ((name, run) in tests) {
                if (cancelled) return
                line("")
                line("===== $name =====")
                current = name
                run()
                line("   ${thermal()}")
                if (cancelled) return
                line("   cooling 15 s (camera closed)")
                Thread.sleep(15_000)
            }
            line("")
            line("===== RESULT (60 fps, ${WINDOW_MS / 1000} s each) =====")
            for (r in rows) line("%-58s %5.2f W  %5.1f fps  %s".format(Locale.US, r.name, r.watts, r.fps, r.note))
            line("end: ${thermal()}")
            line("done")
        } catch (e: Throwable) {
            line("!! probe stopped: ${e.javaClass.simpleName}: ${e.message}")
        } finally {
            save()
            thread?.quitSafely()
        }
    }
    @Volatile private var current = ""

    private fun logicalInfo(c: CameraCharacteristics) {
        try {
            line("zoomRatioRange=${c.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE)}")
            line("syncType=${c.get(CameraCharacteristics.LOGICAL_MULTI_CAMERA_SENSOR_SYNC_TYPE)}")
            line("physicalRequestKeys=${c.availablePhysicalCameraRequestKeys?.size ?: 0} keys")
            val mr = c.get(CameraCharacteristics.SCALER_MULTI_RESOLUTION_STREAM_CONFIGURATION_MAP)
            line("multiResolution formats=${mr?.outputFormats?.toList()} (32 = RAW_SENSOR)")
            mr?.outputFormats?.forEach { f ->
                line("   format $f: " + mr.getOutputInfo(f).joinToString { "${it.physicalCameraId}:${it.width}x${it.height}" })
            }
        } catch (e: Exception) {
            line("logical info: ${e.javaClass.simpleName} ${e.message}")
        }
    }

    private fun idleWindow() {
        val power = Power()
        Thread.sleep(WINDOW_MS)
        val w = power.stop()
        line("   %.2f W".format(Locale.US, w))
        rows += Row(current, w, 0.0, "")
    }

    private fun singleLens(manager: CameraManager, size: Size) {
        val h = handler ?: return
        val device = open(manager, MAIN) ?: return
        val sink = Sink("1x", size, h)
        try {
            val session = configure(device, listOf(OutputConfiguration(sink.reader.surface))) ?: run { line("   REFUSED"); return }
            session.setRepeatingRequest(request(device, 60, listOf(sink)), null, handler)
            Thread.sleep(1500)
            sink.clear()
            val power = Power()
            Thread.sleep(WINDOW_MS)
            val w = power.stop()
            line("   1x %.1f fps (%d frames), %.2f W".format(Locale.US, sink.fps(), sink.count(), w))
            rows += Row(current, w, sink.fps(), "")
            session.stopRepeating()
            Thread.sleep(300)
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            sink.close()
        }
    }

    /** Camera 0 with each lens's RAW configured; the request asks for one lens at a time, switching every 2 s. */
    private fun logicalSwitching(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size) {
        val h = handler ?: return
        val device = open(manager, LOGICAL) ?: return
        val main = Sink("1x", mainSize, h)
        val wide = Sink("0.6", wideSize, h)
        val tele = Sink("tele", teleSize, h)
        try {
            val outputs = listOf(
                OutputConfiguration(main.reader.surface).apply { setPhysicalCameraId(MAIN) },
                OutputConfiguration(wide.reader.surface).apply { setPhysicalCameraId(WIDE) },
                OutputConfiguration(tele.reader.surface).apply { setPhysicalCameraId(TELE) }
            )
            val session = configure(device, outputs) ?: run { line("   REFUSED"); return }
            val only = mapOf(main to request(device, 60, listOf(main)), wide to request(device, 60, listOf(wide)),
                tele to request(device, 60, listOf(tele)))
            session.setRepeatingRequest(only.getValue(main), null, handler)
            Thread.sleep(1500)
            listOf(main, wide, tele).forEach { it.clear() }
            val power = Power()
            val start = System.nanoTime()
            val order = listOf(wide, main, tele, main)
            var from = main
            var i = 0
            val gaps = mutableListOf<Double>()
            while (System.nanoTime() - start < WINDOW_MS * 1_000_000L && !cancelled) {
                Thread.sleep(SWITCH_EVERY_MS)
                val to = order[i++ % order.size]
                val toIndex = to.count()
                session.setRepeatingRequest(only.getValue(to), null, handler)
                Thread.sleep(400)  // the new lens's first frames
                val fromLast = synchronized(from.stamps) { from.stamps.lastOrNull() }
                val toFirst = synchronized(to.stamps) { to.stamps.getOrNull(toIndex) }
                if (fromLast != null && toFirst != null) {
                    val gapMs = (toFirst - fromLast) / 1e6
                    gaps += gapMs
                    line("   ${from.name} -> ${to.name}: gap %.1f ms".format(Locale.US, gapMs))
                } else line("   ${from.name} -> ${to.name}: no frames (from ${fromLast != null}, to ${toFirst != null})")
                from = to
            }
            val seconds = (System.nanoTime() - start) / 1e9
            val w = power.stop()
            val frames = main.count() + wide.count() + tele.count()
            val fps = frames / seconds
            val sorted = gaps.sorted()
            val note = if (sorted.isEmpty()) "no switches" else
                "%d switches, gap median %.0f ms, worst %.0f ms (16.7 ms = none)".format(Locale.US, sorted.size,
                    sorted[sorted.size / 2], sorted.last())
            line("   frames %d in %.1f s = %.1f fps, %.2f W; %s".format(Locale.US, frames, seconds, fps, w, note))
            rows += Row(current, w, fps, note)
            session.stopRepeating()
            Thread.sleep(300)
            session.close()
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            device.close()
            Thread.sleep(400)
            main.close(); wide.close(); tele.close()
        }
    }

    /** What the app runs today with RAW-less parking: 1x RAW, 0.6 and tele as their own cameras sending a small YUV. */
    private fun threeDevicesRawless(manager: CameraManager, mainSize: Size) {
        val h = handler ?: return
        val ids = listOf(MAIN, WIDE, TELE)
        val devices = mutableListOf<CameraDevice>()
        val sessions = mutableListOf<CameraCaptureSession>()
        val main = Sink("1x", mainSize, h)
        val wide = SmallSink("0.6", h)
        val tele = SmallSink("tele", h)
        try {
            for (id in ids) {
                val d = open(manager, id) ?: run { line("   camera $id refused with ${devices.size} open"); return }
                devices += d
            }
            val surfaces = listOf(main.reader.surface, wide.reader.surface, tele.reader.surface)
            for ((d, surface) in devices.zip(surfaces)) {
                val s = configure(d, listOf(OutputConfiguration(surface))) ?: run { line("   REFUSED"); return }
                sessions += s
            }
            for ((k, s) in sessions.withIndex()) {
                val req = devices[k].createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                    addTarget(surfaces[k])
                    set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(60, 60))
                }.build()
                s.setRepeatingRequest(req, null, handler)
            }
            Thread.sleep(1500)
            main.clear(); wide.frames = 0; tele.frames = 0
            val power = Power()
            Thread.sleep(WINDOW_MS)
            val w = power.stop()
            val note = "0.6 %d, tele %d small frames".format(Locale.US, wide.frames, tele.frames)
            line("   1x %.1f fps, %.2f W; %s".format(Locale.US, main.fps(), w, note))
            rows += Row(current, w, main.fps(), note)
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            // Every camera idle before any closes, the tele first (the provider's crash rules, as in the app).
            sessions.forEach { try { it.stopRepeating() } catch (_: Exception) {} }
            Thread.sleep(600)
            for (k in listOf(2, 1, 0)) {
                sessions.getOrNull(k)?.let { try { it.close() } catch (_: Exception) {} }
                devices.getOrNull(k)?.close()
                Thread.sleep(400)
            }
            main.close(); wide.close(); tele.close()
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
        const val EXTRA_FULL = "full"
        const val WINDOW_MS = 25_000L
        const val SWITCH_EVERY_MS = 1_600L
    }
}
