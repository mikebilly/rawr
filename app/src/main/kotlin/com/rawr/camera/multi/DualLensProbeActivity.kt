package com.rawr.camera.multi

import android.annotation.SuppressLint
import android.app.Activity
import android.content.ContentValues
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ActivityInfo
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
 * Dec 23 (lens10): a steady camera 0 step for power (C, E) apart from the switching step (S), D with RAW configured as
 * the app parks, early and late repeats against heat, and the report rewritten after every step.
 */
@SuppressLint("MissingPermission", "SetTextI18n")
class DualLensProbeActivity : Activity() {
    private lateinit var view: TextView
    private val report = StringBuilder()
    private var thread: HandlerThread? = null
    private var handler: Handler? = null
    @Volatile private var cancelled = false
    private var probe: Thread? = null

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
             else "Camera 0 power test: UNPLUG the phone, keep it still, screen on, and wait (about 7 minutes).")
        // A turn would rebuild the screen and start a second run beside this one's cameras.
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_LOCKED
        if (!busy.compareAndSet(false, true)) {
            line("!! the last run is still closing its cameras: go back and open this screen again in a few seconds.")
            return
        }
        val t = HandlerThread("dual-probe").also { it.start() }
        thread = t
        handler = Handler(t.looper)
        val full = intent.getBooleanExtra(EXTRA_FULL, false)
        probe = Thread({
            try { if (full) runAll() else runPower() } finally { busy.set(false) }
        }, "dual-probe-main").also { it.start() }
    }

    override fun onStop() {
        // Leaving mid-run (Back, Home, power button): stop now and close every probe camera, before the viewfinder
        // opens its own beside them (a camera closing beside another that streams crashes the camera provider).
        cancelled = true
        // Review: wait (up to 3 s) for its cameras to close, so a camera app opened right after finds them closed.
        try { probe?.join(3000) } catch (_: InterruptedException) {}
        if (!isChangingConfigurations) finish()
        super.onStop()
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
        /** The rate while this lens was asked for: the median gap between its own back-to-back frames. */
        fun steadyFps(): Double {
            val s = synchronized(stamps) { stamps.toList() }
            val d = s.zipWithNext { a, b -> b - a }.filter { it in 1..100_000_000L }.sorted()
            return if (d.isEmpty()) 0.0 else 1e9 / d[d.size / 2]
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

    /** Sleeps in short steps; false once the screen is left (the windows stop early, the camera teardown still runs). */
    private fun nap(ms: Long): Boolean {
        val end = System.nanoTime() + ms * 1_000_000L
        while (!cancelled) {
            val left = (end - System.nanoTime()) / 1_000_000L
            if (left <= 0) return true
            Thread.sleep(minOf(left, 100L))
        }
        return false
    }

    /** Every camera idle before any closes, the last opened (the tele) first: the provider's crash rules, as in the app. */
    private fun teardown(sessions: List<CameraCaptureSession>, devices: List<CameraDevice>) {
        sessions.forEach { try { it.stopRepeating() } catch (_: Exception) {} }
        if (sessions.isNotEmpty()) Thread.sleep(600)
        for (k in devices.indices.reversed()) {
            sessions.getOrNull(k)?.let { try { it.close() } catch (_: Exception) {} }
            try { devices[k].close() } catch (_: Exception) {}
            Thread.sleep(400)
        }
    }

    private class Reading(val watts: Double, val spread: Double, val milliamps: Double, val samples: Int, val suspect: String)
    private class Sample(val watts: Double, val milliamps: Double, val plugged: Boolean, val negative: Boolean)

    /** Battery power, sampled every 500 ms while it runs (CURRENT_NOW x voltage; unplugged, it is the phone's draw). */
    private inner class Power {
        private val samples = java.util.Collections.synchronizedList(mutableListOf<Sample>())
        @Volatile private var running = true
        @Volatile private var result: Reading? = null
        private val sampler = Thread({
            while (running) {
                try { sample()?.let { samples += it } } catch (_: Exception) {}
                try { Thread.sleep(500) } catch (_: InterruptedException) { break }
            }
        }, "probe-power").also { it.start() }

        /** Stops sampling (once; later calls give the same reading). */
        fun stop(): Reading {
            result?.let { return it }
            running = false
            sampler.interrupt()
            sampler.join(1000)
            val all = synchronized(samples) { samples.toList() }
            // The first two seconds still carry the step before (the camera opening): left out.
            val s = if (all.size > 8) all.drop(4) else all
            val suspect = buildList {
                if (s.any { it.plugged }) add("PLUGGED IN")
                if (s.any { it.negative } && s.any { !it.negative }) add("current changed sign")
                if (s.size < 10) add("only ${s.size} samples")
            }.joinToString(", ")
            val r = if (s.isEmpty()) Reading(Double.NaN, Double.NaN, Double.NaN, 0, suspect.ifEmpty { "no samples" }) else {
                val mean = s.map { it.watts }.average()
                val spread = kotlin.math.sqrt(s.map { (it.watts - mean) * (it.watts - mean) }.average())
                Reading(mean, spread, s.map { it.milliamps }.average(), s.size, suspect)
            }
            result = r
            return r
        }
    }
    private fun sample(): Sample? {
        val bm = getSystemService(BatteryManager::class.java) ?: return null
        val raw = bm.getLongProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        if (raw == Long.MIN_VALUE || raw == 0L) return null
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED)) ?: return null
        val mv = battery.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0)
        if (mv <= 0) return null
        val plugged = battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0
        // Microamps by the API; some kernels report milliamps (|value| under 20 A as mA would be > 20000).
        val ma = kotlin.math.abs(raw).let { if (it < 20_000) it.toDouble() else it / 1e3 }
        return Sample(ma * mv / 1e6, ma, plugged, raw < 0)
    }
    private fun pluggedIn(): Boolean {
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        return (battery?.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) ?: 0) != 0
    }
    private fun thermal(): String {
        val pm = getSystemService(PowerManager::class.java)
        val battery = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val temp = (battery?.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0) ?: 0) / 10.0
        val headroom = try { pm?.getThermalHeadroom(10) ?: Float.NaN } catch (_: Exception) { Float.NaN }
        return "battery %.1f C, thermal status %d, headroom %.2f%s".format(Locale.US, temp, pm?.currentThermalStatus ?: -1,
            headroom, if (pluggedIn()) ", PLUGGED IN (power numbers are not valid)" else "")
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

    private class Row(val name: String, val reading: Reading, val fps: String, val note: String)
    private val rows = mutableListOf<Row>()

    private fun addRow(reading: Reading, fps: String, note: String) {
        rows += Row(current, reading, fps, note)
        line("   %.2f W (spread %.2f, %.0f mA, %d samples)%s; %s fps; %s".format(Locale.US, reading.watts, reading.spread,
            reading.milliamps, reading.samples, if (reading.suspect.isEmpty()) "" else " !! ${reading.suspect}", fps, note))
    }

    private fun runPower() {
        try {
            // Give the main camera time to close (the probe is opened from Settings).
            Thread.sleep(1500)
            val manager = getSystemService(CameraManager::class.java)
            line("device=${android.os.Build.MODEL} android=${android.os.Build.VERSION.RELEASE}")
            line("start: ${thermal()}")
            if (pluggedIn()) {
                line("!! the phone is plugged in: charging hides what the cameras draw. Unplug it and open this screen again.")
                return
            }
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
            // Heat builds up over the run: the camera 0 and 1x steps run twice, early and late, so they can be compared
            // with D (in the middle) fairly.
            val tests = listOf<Pair<String, () -> Unit>>(
                "A  no camera (screen on)" to { idleWindow() },
                "B  1x alone, RAW (one camera: the floor)" to { singleLens(manager, mainSize) },
                "C1 camera 0: 1x RAW only configured" to { logicalSteady(manager, mainSize, wideSize, teleSize, alone = true) },
                "C  camera 0: 3 lenses ready, RAW from 1x only" to { logicalSteady(manager, mainSize, wideSize, teleSize) },
                "S  camera 0: switching lens every 1.6 s" to { logicalSwitching(manager, mainSize, wideSize, teleSize) },
                "D  3 cameras, 2 RAW-less (the app today)" to { threeDevicesRawless(manager, mainSize, wideSize, teleSize) },
                "E  camera 0 steady again (heat check)" to { logicalSteady(manager, mainSize, wideSize, teleSize) },
                "B2 1x alone again (heat check)" to { singleLens(manager, mainSize) },
                "A2 no camera again" to { idleWindow() },
            )
            for ((k, test) in tests.withIndex()) {
                if (cancelled) break
                line("")
                line("===== ${test.first} (${k + 1}/${tests.size}) =====")
                current = test.first
                try { test.second() } catch (e: Exception) { line("   error: ${e.javaClass.simpleName} ${e.message}") }
                line("   ${thermal()}")
                save()
                if (cancelled || k == tests.lastIndex) break
                line("   cooling 15 s (camera closed)")
                if (!nap(15_000)) break
            }
        } catch (e: Throwable) {
            line("!! probe stopped: ${e.javaClass.simpleName}: ${e.message}")
        } finally {
            if (rows.isNotEmpty()) {
                line("")
                line("===== RESULT (60 fps, ${WINDOW_MS / 1000} s each, unplugged) =====")
                for (r in rows) line("%-46s %5.2f W ±%.2f %5.0f mA %6s fps %s%s".format(Locale.US, r.name, r.reading.watts,
                    r.reading.spread, r.reading.milliamps, r.fps, if (r.reading.suspect.isEmpty()) "" else "!! ${r.reading.suspect} ", r.note))
                line("read: C/E against B/B2 = the cost of keeping 0.6 and tele ready in camera 0; against D = the app today;")
                line("      C against C1 = whether a lens configured but not asked for still runs (wake = its first frame after 25 s).")
            }
            if (cancelled) line("stopped early: the screen was left")
            line("end: ${thermal()}")
            line("done")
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
        try {
            if (!nap(WINDOW_MS)) return
            addRow(power.stop(), "-", "")
        } finally {
            power.stop()
        }
    }

    private fun singleLens(manager: CameraManager, size: Size) {
        val h = handler ?: return
        val sink = Sink("1x", size, h)
        val devices = mutableListOf<CameraDevice>()
        val sessions = mutableListOf<CameraCaptureSession>()
        var power: Power? = null
        try {
            val device = open(manager, MAIN)?.also { devices += it } ?: return
            val session = configure(device, listOf(OutputConfiguration(sink.reader.surface)))?.also { sessions += it }
                ?: run { line("   REFUSED"); return }
            session.setRepeatingRequest(request(device, 60, listOf(sink)), null, handler)
            if (!nap(1500)) return
            sink.clear()
            val p = Power().also { power = it }
            if (!nap(WINDOW_MS)) return
            addRow(p.stop(), "%.1f".format(Locale.US, sink.fps()), "%d frames".format(Locale.US, sink.count()))
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            power?.stop()
            teardown(sessions, devices)
            sink.close()
        }
    }

    /** Camera 0 with each lens's RAW as a physical output; if three are refused, 1x + tele. */
    private fun logicalSession(device: CameraDevice, sinks: List<Pair<String, Sink>>): Pair<CameraCaptureSession, List<Sink>>? {
        for (tried in listOf(sinks, sinks.filter { it.first != WIDE })) {
            val outputs = tried.map { (id, sink) -> OutputConfiguration(sink.reader.surface).apply { setPhysicalCameraId(id) } }
            val session = configure(device, outputs)
            if (session != null) {
                if (tried.size < sinks.size) line("   !! three lenses refused: 1x + tele only")
                return session to tried.map { it.second }
            }
            line("   ${tried.size} physical RAW outputs refused")
        }
        return null
    }

    /**
     * Camera 0 with each lens's RAW configured, the request asking for the 1x only: the cost of having 0.6 and tele ready
     * (alone: only the 1x configured, the floor through camera 0). After the window the tele is asked for once: how long
     * a lens left alone for 25 s takes to give its first frame.
     */
    private fun logicalSteady(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size, alone: Boolean = false) {
        val h = handler ?: return
        val main = Sink("1x", mainSize, h)
        val wide = Sink("0.6", wideSize, h)
        val tele = Sink("tele", teleSize, h)
        val devices = mutableListOf<CameraDevice>()
        val sessions = mutableListOf<CameraCaptureSession>()
        var power: Power? = null
        try {
            val device = open(manager, LOGICAL)?.also { devices += it } ?: return
            val (session, ready) = logicalSession(device,
                if (alone) listOf(MAIN to main) else listOf(MAIN to main, WIDE to wide, TELE to tele))
                ?: run { line("   REFUSED"); return }
            sessions += session
            session.setRepeatingRequest(request(device, 60, listOf(main)), null, handler)
            if (!nap(1500)) return
            listOf(main, wide, tele).forEach { it.clear() }
            val p = Power().also { power = it }
            if (!nap(WINDOW_MS)) return
            val reading = p.stop()
            val stray = wide.count() + tele.count()
            var wake = ""
            if (tele in ready) {
                tele.clear()  // a stray frame would read as an instant wake
                val asked = System.nanoTime()
                session.setRepeatingRequest(request(device, 60, listOf(tele)), null, handler)
                while (tele.count() == 0 && System.nanoTime() - asked < 1_500_000_000L && !cancelled) Thread.sleep(5)
                val wokeMs = (System.nanoTime() - asked) / 1e6
                Thread.sleep(150)  // the 1x's last frames still in flight
                val lastMain = synchronized(main.stamps) { main.stamps.lastOrNull() }
                val first = synchronized(tele.stamps) { tele.stamps.firstOrNull() }
                wake = if (first == null) ", wake: no tele frame in 1.5 s" else
                    ", wake: tele first frame %.0f ms after asking (gap %.0f ms)".format(Locale.US,
                        wokeMs, if (lastMain != null) (first - lastMain) / 1e6 else Double.NaN)
            }
            addRow(reading, "%.1f".format(Locale.US, main.fps()),
                "${ready.size} configured" + (if (stray > 0) ", the others sent $stray RAW frames" else "") + wake)
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            power?.stop()
            teardown(sessions, devices)
            main.close(); wide.close(); tele.close()
        }
    }

    /** Camera 0 switching the request between lenses: the gap at each switch and each lens's own frame rate. */
    private fun logicalSwitching(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size) {
        val h = handler ?: return
        val main = Sink("1x", mainSize, h)
        val wide = Sink("0.6", wideSize, h)
        val tele = Sink("tele", teleSize, h)
        val devices = mutableListOf<CameraDevice>()
        val sessions = mutableListOf<CameraCaptureSession>()
        var power: Power? = null
        try {
            val device = open(manager, LOGICAL)?.also { devices += it } ?: return
            val (session, ready) = logicalSession(device, listOf(MAIN to main, WIDE to wide, TELE to tele))
                ?: run { line("   REFUSED"); return }
            sessions += session
            val only = ready.associateWith { request(device, 60, listOf(it)) }
            session.setRepeatingRequest(only.getValue(main), null, handler)
            if (!nap(1500)) return
            listOf(main, wide, tele).forEach { it.clear() }
            val p = Power().also { power = it }
            val start = System.nanoTime()
            val order = if (wide in ready) listOf(wide, main, tele, main) else listOf(tele, main)
            var from = main
            var fromStart = 0  // where the current lens's frames begin in its list (earlier turns are not this switch)
            var i = 0
            var timeouts = 0
            val gaps = mutableListOf<Double>()
            while (System.nanoTime() - start < WINDOW_MS * 1_000_000L) {
                if (!nap(SWITCH_EVERY_MS)) break
                val to = order[i++ % order.size]
                val toIndex = to.count()
                session.setRepeatingRequest(only.getValue(to), null, handler)
                // Up to 1.5 s for the new lens's first frame (a slow wake-up is what this measures), then a little for
                // the old lens's last frames still in flight.
                val asked = System.nanoTime()
                while (to.count() <= toIndex && System.nanoTime() - asked < 1_500_000_000L && !cancelled) Thread.sleep(5)
                Thread.sleep(150)
                val fromLast = synchronized(from.stamps) { if (from.stamps.size > fromStart) from.stamps.last() else null }
                val toFirst = synchronized(to.stamps) { to.stamps.getOrNull(toIndex) }
                if (fromLast != null && toFirst != null) {
                    val gapMs = (toFirst - fromLast) / 1e6
                    gaps += gapMs
                    line("   ${from.name} -> ${to.name}: gap %.1f ms".format(Locale.US, gapMs))
                } else {
                    if (toFirst == null) timeouts++
                    line("   ${from.name} -> ${to.name}: no frames (old ${fromLast != null}, new ${toFirst != null} in 1.5 s)")
                }
                from = to
                fromStart = toIndex
            }
            val reading = p.stop()
            val sorted = gaps.sorted()
            val perLens = ready.joinToString(" ") { "%s %.0f".format(Locale.US, it.name, it.steadyFps()) }
            val note = if (sorted.isEmpty()) "no switches, $timeouts timeouts" else
                "%d switches, gap median %.0f ms, worst %.0f ms, %d timeouts (16.7 ms = no gap)".format(Locale.US,
                    sorted.size, sorted[sorted.size / 2], sorted.last(), timeouts)
            addRow(reading, perLens, note)
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            power?.stop()
            teardown(sessions, devices)
            main.close(); wide.close(); tele.close()
        }
    }

    /**
     * What the app runs today with RAW-less parking: 1x RAW, and 0.6 and tele as their own cameras with RAW configured
     * (as a parked lens's session has it) but the request asking only for a small YUV.
     */
    private fun threeDevicesRawless(manager: CameraManager, mainSize: Size, wideSize: Size, teleSize: Size) {
        val h = handler ?: return
        val main = Sink("1x", mainSize, h)
        val wideRaw = Sink("0.6 RAW", wideSize, h)
        val teleRaw = Sink("tele RAW", teleSize, h)
        val wide = SmallSink("0.6", h)
        val tele = SmallSink("tele", h)
        val devices = mutableListOf<CameraDevice>()
        val sessions = mutableListOf<CameraCaptureSession>()
        var power: Power? = null
        try {
            for (id in listOf(MAIN, WIDE, TELE)) {
                devices += open(manager, id) ?: run { line("   camera $id refused with ${devices.size} open"); return }
            }
            val outputs = listOf(listOf(main.reader.surface), listOf(wideRaw.reader.surface, wide.reader.surface),
                listOf(teleRaw.reader.surface, tele.reader.surface))
            val targets = listOf(main.reader.surface, wide.reader.surface, tele.reader.surface)
            for ((k, d) in devices.withIndex()) {
                sessions += configure(d, outputs[k].map { OutputConfiguration(it) }) ?: run { line("   REFUSED (camera ${d.id})"); return }
            }
            for ((k, s) in sessions.withIndex()) {
                val req = devices[k].createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                    addTarget(targets[k])
                    set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, Range(60, 60))
                }.build()
                s.setRepeatingRequest(req, null, handler)
            }
            if (!nap(1500)) return
            main.clear(); wideRaw.clear(); teleRaw.clear(); wide.frames = 0; tele.frames = 0
            val p = Power().also { power = it }
            if (!nap(WINDOW_MS)) return
            addRow(p.stop(), "%.1f".format(Locale.US, main.fps()), "0.6 %d, tele %d small frames; parked RAW frames %d".format(
                Locale.US, wide.frames, tele.frames, wideRaw.count() + teleRaw.count()))
        } catch (e: Exception) {
            line("   error: ${e.javaClass.simpleName} ${e.message}")
        } finally {
            power?.stop()
            teardown(sessions, devices)
            main.close(); wideRaw.close(); teleRaw.close(); wide.close(); tele.close()
        }
    }

    @Volatile private var saved: android.net.Uri? = null

    /** Writes the report so far (the same file each time: a run cut short still leaves everything up to then). */
    private fun save() {
        try {
            val uri = saved ?: run {
                val name = "dual_probe_" + SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date()) + ".txt"
                val values = ContentValues().apply {
                    put(MediaStore.Downloads.DISPLAY_NAME, name)
                    put(MediaStore.Downloads.MIME_TYPE, "text/plain")
                    put(MediaStore.Downloads.RELATIVE_PATH, "${Environment.DIRECTORY_DOWNLOADS}/RAWR")
                }
                checkNotNull(contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)).also {
                    saved = it
                    line("report: Download/RAWR/$name (rewritten after every step)")
                }
            }
            contentResolver.openOutputStream(uri, "wt")?.use { it.write(synchronized(report) { report.toString() }.toByteArray()) }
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
        /** One run at a time: a screen opened again while the last run still closes its cameras waits for it. */
        val busy = java.util.concurrent.atomic.AtomicBoolean(false)
    }
}
