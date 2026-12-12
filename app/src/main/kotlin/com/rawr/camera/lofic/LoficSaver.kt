package com.rawr.camera.lofic

import android.content.ContentValues
import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.hardware.camera2.params.ColorSpaceTransform
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import android.util.Log
import android.util.Rational
import com.rawr.camera.BuildConfig
import java.io.BufferedOutputStream
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.Executors
import kotlin.math.log2

/**
 * Photos of the "1x LOFIC" lens (L2): takes the next Long/Short pair from the running viewfinder session, merges it
 * with the measured k into a float16 DNG (DCIM/Camera, RAWR_..._LOFIC.dng) and hands it to the Renderer for the JPEG.
 * The merge, noise model and DNG writer are the LOFIC screen's. From Anton Tretiakov's (@designation_zero) X17U
 * LOFIC RAW v1.0 spec; needs his root module.
 */
internal object LoficSaver {
    private const val TAG = "RawrLofic"
    private const val CAMERA_ID = "2"
    private val worker = Executors.newSingleThreadExecutor { Thread(it, "lofic-photo") }
    @Volatile private var busy = false

    /** True when the shutter belongs to a LOFIC session; the photo is then taken here. */
    fun handles(): Boolean = try { LoficNative.active() } catch (e: Throwable) { false }

    /**
     * Rawr 17U fork: TIFF orientation of a LOFIC DNG from the sensor's mount and the phone's posture (clockwise
     * display-rotation degrees, as the app's DNGs use: geometry/OrientationTransform.h presentationQuarterTurns).
     * The orientation used to come from the sensor alone, so a landscape photo was saved as portrait.
     */
    fun tiffOrientation(sensorDegrees: Int, deviceRotationDegrees: Int): Int =
        when (((sensorDegrees - deviceRotationDegrees) % 360 + 360) % 360 / 90) {
            1 -> 6
            2 -> 3
            3 -> 8
            else -> 1
        }

    /** The phone's posture when the shutter was pressed (clockwise display-rotation degrees). */
    @Volatile private var deviceRotationDegrees = 0

    fun capture(context: Context, autoExposure: Boolean = false, deviceRotationDegrees: Int = 0,
                onDone: (String) -> Unit = {}) {
        if (busy) {
            onDone("LOFIC: still saving the previous photo")
            return
        }
        busy = true
        this.deviceRotationDegrees = deviceRotationDegrees
        val app = context.applicationContext
        // Multi-frame: the frames after the first one taken are kept, so the burst is consecutive frames.
        runCatching { LoficNative.follow(if (frameCount() > 1) frameCount() else 0) }
        LoficNative.request()
        worker.execute {
            try {
                val frames = frameCount()
                val shot = if (autoExposure) autoExposure(app, frames) else fixedExposure(app, frames)
                onDone(save(app, shot.pair, shot.extraEv, shot.stackReference))
            } catch (e: Throwable) {
                Log.w(TAG, "LOFIC photo", e)
                onDone("LOFIC photo failed: ${e.message}")
            } finally {
                runCatching { LoficNative.follow(0) }
                runCatching { LoficNative.stackEnd() }
                busy = false
            }
        }
    }

    private fun matrix(t: ColorSpaceTransform?): Array<Rational>? =
        t?.let { m -> Array(9) { i -> m.getElement(i % 3, i / 3) } }

    // Rawr 17U fork, LOFIC exposure at the shutter (phase 1). The LOFIC Short holds ~7 EV over the Long's clip, so the
    // camera's AE (made for one exposure) leaves it far from full: measured 30 Nov, Auto at ISO 175 1/1748 kept the
    // scene's bright end 3.4 EV under the Short's clip. In Auto the shutter therefore measures the frame it has and
    // takes its own: shutter first, as long as the Short's bright end stays SHORT_MARGIN_EV under its clip, up to
    // t_max; only if t_max stopped it, ISO above 50 until the Long's bright end reaches LONG_TARGET (not past).
    //
    // Phase 3, t_max from the gyroscope (LoficMotion): the shutter may stay open while the picture moves no more than
    // BLUR_PX pixels, t = BLUR_PX / ((steady turn + shake / OIS_GAIN) x focal length in pixels), between the exposure
    // the camera's AE already had (never shorter than that) and T_CEILING_NS (the scene moves too, and the gyroscope
    // cannot see it). OIS_GAIN is how much of the hand's shake the lens stabiliser is taken to remove: 4x (2 stops), a
    // cautious figure, not a measured one (debug.rawr.lofic_ois_gain); a steady turn (a pan) gets none of it. Without gyroscope data t_max is the fixed T_FIXED_NS (phases 1-2);
    // debug.rawr.lofic_tmax_ms sets a fixed t_max for tests.
    private const val SHORT_MARGIN_EV = 0.75
    private const val LONG_TARGET = 14000.0
    private const val ISO_BASE = 50
    private const val ISO_MAX = 800

    private const val BLUR_PX = 2.0
    private const val OIS_GAIN = 4.0
    private const val T_FIXED_NS = 33_000_000L
    private const val T_CEILING_NS = 125_000_000L
    private const val STEADY_TRIES = 3
    private const val FOCAL_PX_DEFAULT = 2700.0  // 23 mm equivalent on the 4096 pixel wide frame

    private fun property(name: String): Double? = runCatching {
        val c = Class.forName("android.os.SystemProperties")
        (c.getMethod("get", String::class.java).invoke(null, name) as String).toDoubleOrNull()
    }.getOrNull()

    /** The lens's focal length in pixels of the LOFIC frame (focal length / sensor width x frame width). */
    private fun focalPixels(context: Context): Double = runCatching {
        val c = context.getSystemService(CameraManager::class.java).getCameraCharacteristics(CAMERA_ID)
        val focal = c.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS)!![0].toDouble()
        val width = c.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE)!!.width.toDouble()
        (focal / width * LoficSetup.RAW_WIDTH).takeIf { it in 1500.0..6000.0 }
    }.getOrNull() ?: FOCAL_PX_DEFAULT

    /** t_max and what it came from, for the log: "prop", "gyro" (with the turn rate) or "fixed". */
    private fun longestShutter(context: Context, cameraNs: Long): Pair<Long, String> {
        property("debug.rawr.lofic_tmax_ms")?.let {
            return (it.coerceIn(1.0, 250.0) * 1_000_000.0).toLong() to "prop"
        }
        val turn = LoficMotion.turn() ?: return T_FIXED_NS to "fixed"
        val focal = focalPixels(context)
        val gain = (property("debug.rawr.lofic_ois_gain") ?: OIS_GAIN).coerceIn(1.0, 16.0)
        val sharp = BLUR_PX / (maxOf(turn.steady + turn.shake / gain, 1e-5) * focal) * 1e9
        val t = sharp.coerceIn(minOf(cameraNs, T_CEILING_NS).toDouble(), T_CEILING_NS.toDouble()).toLong()
        return t to "gyro(steady %.2f shake %.2f deg/s, f=%.0f px, sharp=%.0f ms)".format(
            Locale.ROOT, Math.toDegrees(turn.steady), Math.toDegrees(turn.shake), focal, sharp / 1e6)
    }

    /**
     * 99.9th percentile of a sparse sample (every 7th row, every 3rd pixel: odd steps, so all four CFA colours are in it)
     * of the Short and the Long, black-subtracted. (Even steps read one colour only: on 30 Nov the blue under-read the
     * Short's bright end by ~0.4 EV.)
     */
    private fun brightEnds(longBytes: ByteArray, shortBytes: ByteArray, rows: Int): Pair<Double, Double> {
        val l = IntArray(LoficSetup.RAW_WIDTH)
        val s = IntArray(LoficSetup.RAW_WIDTH)
        val shortHist = IntArray(1024)
        val longHist = IntArray(16384)
        var n = 0
        var y = 0
        val lb = LoficBlack.long()
        val sb = LoficBlack.short()
        while (y < rows) {
            LoficMerge.unpackShort(shortBytes, y, s, sb)
            LoficMerge.unpackLong(longBytes, y, l, lb)
            var x = 0
            while (x < LoficSetup.RAW_WIDTH) {
                shortHist[s[x].coerceIn(0, 1023)]++
                longHist[l[x].coerceIn(0, 16383)]++
                n++
                x += 3
            }
            y += 7
        }
        fun p999(hist: IntArray): Double {
            var left = (n * 0.001).toLong()
            for (v in hist.indices.reversed()) {
                left -= hist[v]
                if (left < 0) return v.toDouble()
            }
            return 0.0
        }
        return p999(shortHist) to p999(longHist)
    }

    // Rawr 17U fork, LOFIC multi-frame (native imaging/LoficStack.h): a photo is FRAMES pairs at one exposure, stacked
    // onto the steadiest of them (the gyroscope over each frame's own exposure). debug.rawr.lofic_frames sets the
    // number for tests (1 = one frame, as before; 8 at most: each frame waits in memory, 50 MB).
    private const val FRAMES = 4

    private fun frameCount(): Int = (property("debug.rawr.lofic_frames")?.toInt() ?: FRAMES).coerceIn(1, 8)

    /** What the shutter took: the pair that carries the photo's data and, with a stack, its index in it (else -1). */
    private class Shot(val pair: Array<Any>?, val extraEv: Double, val stackReference: Int = -1)

    /** The frames of one photo: each goes to the native stack; the steadiest is kept here as the reference. */
    private class Burst(context: Context, private val wanted: Int) {
        private val focal = focalPixels(context)
        // debug.rawr.lofic_dump 1: every pair of the photo to <external files>/lofic_dump (L<n>.bin, S<n>.bin), to
        // tune the stack against real frames.
        private val dump = if ((property("debug.rawr.lofic_dump") ?: 0.0) >= 1.0) {
            runCatching {
                java.io.File(context.getExternalFilesDir(null), "lofic_dump").apply { deleteRecursively(); mkdirs() }
            }.getOrNull()
        } else null
        private var dumped = 0
        private val gain = (property("debug.rawr.lofic_ois_gain") ?: OIS_GAIN).coerceIn(1.0, 16.0)
        private val swings = StringBuilder()
        private val gaps = StringBuilder()
        private var lastStamp = 0L
        private var held = 0
        var best: Array<Any>? = null
            private set
        var bestIndex = -1
            private set
        var bestPx = Double.MAX_VALUE
            private set
        var count = 0
            private set

        /** False when the gyroscope does not cover the frame (nothing to choose by). */
        fun add(pair: Array<Any>): Boolean {
            val stamp = (pair[3] as LongArray)[0]
            val exposure = (pair[3] as LongArray)[1]
            val swing = LoficMotion.swing(stamp, stamp + exposure)
            val px = swing?.let { it * focal / gain }
            dump?.let { dir ->
                runCatching {
                    java.io.File(dir, "L$dumped.bin").writeBytes(pair[0] as ByteArray)
                    java.io.File(dir, "S$dumped.bin").writeBytes(pair[1] as ByteArray)
                    Log.i(TAG, "LOFIC_DUMP $dumped long=${(pair[0] as ByteArray).size} short=${(pair[1] as ByteArray).size} " +
                        "size=${(pair[2] as IntArray).joinToString(",")} times=${(pair[3] as LongArray).joinToString(",")}")
                }
                dumped++
            }
            swings.append(if (px == null) " ?" else " %.1f".format(Locale.ROOT, px))
            if (lastStamp != 0L) gaps.append(" ${(stamp - lastStamp) / 1_000_000}")
            lastStamp = stamp
            if (wanted > 1) {
                if (count == 0) LoficNative.stackBegin((pair[2] as IntArray)[0], (pair[2] as IntArray)[1])
                val now = LoficNative.stackAdd(pair[0] as ByteArray, pair[1] as ByteArray)
                if (now <= held) return swing != null  // not taken (size, memory): it is not part of the stack
                held = now
            }
            if (best == null || (px != null && px < bestPx)) {
                best = pair
                bestIndex = if (wanted > 1) held - 1 else 0
                if (px != null) bestPx = px
            }
            count++
            return swing != null
        }

        /** The frames after the last one taken are being kept ([LoficNative.follow]). */
        val follows: Boolean get() = wanted > 1

        /** Enough frames: the number asked for, or with one frame the first within BLUR_PX (three at most). */
        fun complete(): Boolean = if (wanted > 1) count >= wanted else bestPx <= BLUR_PX || count >= STEADY_TRIES

        val stacked: Boolean get() = wanted > 1 && held > 1
        fun describe(): String =
            "frames=$count gapMs=[${gaps.toString().trim()}] swingPx=[${swings.toString().trim()}] kept=${if (bestPx < Double.MAX_VALUE) "%.1f".format(Locale.ROOT, bestPx) else "-"}"
        fun shot(extraEv: Double) = Shot(best, extraEv, if (stacked) bestIndex else -1)
    }

    /** More frames like [first], at the exposure the camera already has (Manual, S, I, or Auto that needs no change). */
    private fun moreFrames(burst: Burst, first: Array<Any>, budgetNs: Long) {
        val t = (first[3] as LongArray)[1]
        val iso = (first[2] as IntArray)[2]
        val start = System.nanoTime()
        while (!burst.complete() && System.nanoTime() - start < budgetNs) {
            if (!burst.follows) LoficNative.request()  // else the next frame is already waiting, or on its way
            val pair = LoficNative.waitPair(1500) ?: continue
            val e = (pair[3] as LongArray)[1]
            val i = (pair[2] as IntArray)[2]
            // The camera's AE may move between frames: only frames at the first one's exposure stack with it.
            if (kotlin.math.abs(e - t) > t / 25 || kotlin.math.abs(i - iso) > maxOf(2, iso / 20)) continue
            if (!burst.add(pair)) break
        }
    }

    /** Manual, S and I: the exposure is the user's; the frames are taken as they come. */
    private fun fixedExposure(context: Context, frames: Int): Shot {
        val first = LoficNative.waitPair(1500) ?: return Shot(null, 0.0)
        if (frames <= 1 || (first[2] as IntArray)[1] < LoficSetup.RAW_HEIGHT) return Shot(first, 0.0)
        val burst = Burst(context, frames)
        val start = System.nanoTime()
        if (burst.add(first)) moreFrames(burst, first, 3_000_000_000L)
        Log.i(TAG, "LOFIC_BURST ${burst.describe()} took=${(System.nanoTime() - start) / 1_000_000}ms")
        return burst.shot(0.0)
    }

    /**
     * The pair to save and the EV it took above the camera's AE (time x gain): the DNG's BaselineExposure takes that
     * much off, so the photo renders as bright as the AE meant (what the viewfinder shows), with the cleaner data.
     */
    private fun autoExposure(context: Context, frames: Int): Shot {
        val first = LoficNative.waitPair(1500) ?: return Shot(null, 0.0)
        val ints = first[2] as IntArray
        val longs = first[3] as LongArray
        val rows = ints[1]
        val iso0 = ints[2]
        val t0 = longs[1]
        if (rows < LoficSetup.RAW_HEIGHT || iso0 <= 0 || t0 <= 0) return Shot(first, 0.0)
        val (shortTop, longTop) = brightEnds(first[0] as ByteArray, first[1] as ByteArray, rows)
        val headroom = log2(LoficMerge.SHORT_RANGE / maxOf(shortTop, 1.0))
        val (tMax, tMaxFrom) = longestShutter(context, t0)
        val wanted = t0 * Math.pow(2.0, headroom - SHORT_MARGIN_EV)
        val t1 = wanted.coerceIn(20_000.0, tMax.toDouble()).toLong()
        val capped = wanted > tMax
        // The Long scales with time and gain; a clipped Long tells nothing, so the ISO stays at its base then.
        val longAtBase = longTop * (t1.toDouble() / t0) * (ISO_BASE.toDouble() / iso0)
        val iso1 = if (capped && longTop < 15000.0 && longAtBase > 0.0)
            (ISO_BASE * (LONG_TARGET / longAtBase)).coerceIn(ISO_BASE.toDouble(), ISO_MAX.toDouble()).toInt()
        else ISO_BASE
        val line = ("LOFIC_AE t0=$t0 iso0=$iso0 shortP999=%.0f headroomEv=%.2f longP999=%.0f -> t1=$t1 iso1=$iso1 " +
            "capped=$capped tMax=$tMax from=$tMaxFrom").format(Locale.ROOT, shortTop, headroom, longTop)
        val start = System.nanoTime()
        val burst = Burst(context, frames)
        fun done(asked: Boolean, e: Long, iso: Int): Shot {
            val extra = log2(e.toDouble() * iso / (t0.toDouble() * iso0))
            Log.i(TAG, ("$line took=${(System.nanoTime() - start) / 1_000_000}ms got=$e iso=$iso asked=$asked " +
                "${burst.describe()} extraEv=%.2f").format(Locale.ROOT, extra))
            return burst.shot(extra)
        }
        if (kotlin.math.abs(log2(t1.toDouble() / t0)) < 0.15 && iso1 == iso0) {
            // The camera's exposure is already the one wanted: more frames of it, when frames are stacked.
            if (burst.add(first) && frames > 1) moreFrames(burst, first, 3_000_000_000L)
            Log.i(TAG, "$line kept ${burst.describe()} took=${(System.nanoTime() - start) / 1_000_000}ms")
            return burst.shot(0.0)
        }
        LoficNative.setCaptureExposure(t1, iso1)
        try {
            var last: Array<Any>? = null
            var settled = 0
            var gotE = t1
            var gotIso = iso1
            while (System.nanoTime() - start < 4_000_000_000L) {
                // Until the exposure asked for is in, the newest frame each time; then the frames that follow it.
                if (burst.count == 0 || !burst.follows) LoficNative.request()
                val pair = LoficNative.waitPair(1500) ?: continue
                val e = (pair[3] as LongArray)[1]
                val iso = (pair[2] as IntArray)[2]
                val asked = kotlin.math.abs(e - t1) <= t1 / 25 && kotlin.math.abs(iso - iso1) <= maxOf(2, iso1 / 20)
                if (asked) {
                    gotE = e
                    gotIso = iso
                    // No gyroscope over this frame: nothing to choose by, the frames so far are the photo.
                    if (!burst.add(pair) || burst.complete()) return done(true, gotE, gotIso)
                    continue
                }
                if (burst.count > 0) return done(true, gotE, gotIso)  // the exposure moved on: keep what was good
                // The camera may not give the shutter asked for (a mode's longest exposure): an exposure that left
                // the AE's (not its own small steps) and then stays the same for four pairs, at least 0.6 s after
                // the request, is what it gives, and is taken as it is.
                val previous = last
                val moved = kotlin.math.abs(e - t0) > t0 / 25 || kotlin.math.abs(iso - iso0) > maxOf(2, iso0 / 20)
                settled = if (moved && previous != null && (previous[3] as LongArray)[1] == e &&
                    (previous[2] as IntArray)[2] == iso) settled + 1 else 0
                last = pair
                if (settled >= 3 && System.nanoTime() - start > 600_000_000L) {
                    burst.add(pair)
                    return done(false, e, iso)
                }
            }
            if (burst.count > 0) return done(true, gotE, gotIso)
            Log.w(TAG, "$line timeout: last exposure ${(last?.get(3) as? LongArray)?.get(1)} iso ${(last?.get(2) as? IntArray)?.get(2)}")
            val l = last ?: first
            return Shot(l, log2((l[3] as LongArray)[1].toDouble() * (l[2] as IntArray)[2] / (t0.toDouble() * iso0)))
        } finally {
            LoficNative.setCaptureExposure(0, 0)
        }
    }

    private fun save(context: Context, pair: Array<Any>?, extraEv: Double = 0.0, stackReference: Int = -1): String {
        if (pair == null) return "LOFIC: no Long/Short pair from the camera".also {
            Log.w(TAG, "LOFIC_PHOTO_FAILED reason=no_pair")
        }
        val longBytes = pair[0] as ByteArray
        val shortBytes = pair[1] as ByteArray
        val ints = pair[2] as IntArray
        val longs = pair[3] as LongArray
        val neutralValues = pair[4] as FloatArray
        val shadingValues = pair.getOrNull(5) as? FloatArray
        val shadingDims = pair.getOrNull(6) as? IntArray
        val width = ints[0]
        val rows = ints[1]
        val iso = ints[2].takeIf { it > 0 } ?: 100
        val matched = ints[3] == 1
        val exposureNs = longs[1]
        if (rows in 16 until LoficSetup.RAW_HEIGHT) {
            // Without the root module the HAL reads a 16:9 LOFIC mode (2304 rows) with no real Short gain.
            Log.w(TAG, "LOFIC_PHOTO_FAILED reason=module_missing rows=$rows")
            return "LOFIC: the X17U LOFIC RAW module is not active (16:9 readout, $rows rows) - no LOFIC photo"
        }
        if (width != LoficSetup.RAW_WIDTH || rows < 16 ||
            longBytes.size < rows * LoficSetup.LONG_ROW_BYTES || shortBytes.size < rows * LoficSetup.SHORT_ROW_BYTES) {
            Log.w(TAG, "LOFIC_PHOTO_FAILED reason=size width=$width rows=$rows long=${longBytes.size} short=${shortBytes.size}")
            return "LOFIC: unexpected frame size ${width}x$rows"
        }
        val ramp = LoficMerge.ramp(iso)
        try {
            logStats(longBytes, shortBytes, rows, iso, exposureNs)
            logBands(longBytes, shortBytes, rows, iso, exposureNs, ramp)
        } catch (e: Throwable) {
            Log.w(TAG, "LOFIC_STATS failed", e)
        }
        val ratio = LoficMerge.estimateK(longBytes, shortBytes, rows, iso)
        val model = LoficSetup.modelK(iso)
        // Rawr 17U fork: unified native path for both multi-frame stacking and single-frame guided merge.
        val stackStart = System.nanoTime()
        val effectiveRef = if (stackReference >= 0) stackReference else {
            runCatching {
                LoficNative.stackBegin(width, rows)
                LoficNative.stackAdd(longBytes, shortBytes)
            }
            0
        }
        val stackReport = runCatching { LoficNative.stackMerge(effectiveRef, iso, ratio.k.toFloat()) }.getOrNull()
        val stackFrames = if (stackReport != null) LoficNative.stackMeanFrames().coerceAtLeast(1f) else 1f
        if (stackReference >= 0) {
            Log.i(TAG, "LOFIC_STACK ${stackReport ?: "failed: the reference frame alone"} " +
                "ms=${(System.nanoTime() - stackStart) / 1_000_000}")
        }
        val guided = LoficMerge.guidedEnabled()
        val mergeStart = System.nanoTime()
        val mergeReport = if (stackReport != null) {
            runCatching {
                LoficNative.stackPrepare(
                    ratio.k.toFloat(), iso, neutralValues, ramp.lo.toFloat(), ramp.hi.toFloat(), guided
                )
            }.getOrNull()
        } else null
        Log.i(TAG, "LOFIC_MERGE ${mergeReport ?: "fallback_kotlin"} ms=${(System.nanoTime() - mergeStart) / 1_000_000}")
        // Rawr 17U fork, LOFIC AE: less the EV the shutter's own exposure took above the camera's AE (autoExposure).
        val baseline = log2(ratio.k * LoficMerge.SHORT_RANGE / LoficMerge.LONG_CLIP) - extraEv
        val c = (context.getSystemService(Context.CAMERA_SERVICE) as CameraManager).getCameraCharacteristics(CAMERA_ID)
        val neutral = neutralValues.takeIf { n -> n.all { it > 0f } }
            ?.map { Rational((it * 1_000_000f).toInt(), 1_000_000) }?.toTypedArray()
        val orientation = tiffOrientation(c.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 90, deviceRotationDegrees)
        val writer = LoficDngWriter(
            width = width,
            height = rows,
            make = Build.MANUFACTURER,
            model = Build.MODEL,
            uniqueModel = "${Build.MANUFACTURER} ${Build.MODEL} / LOFIC 1x / camera $CAMERA_ID",
            software = "Rawr v${BuildConfig.VERSION_NAME} LOFIC",
            orientation = orientation,
            exposureNs = exposureNs,
            iso = iso,
            baselineExposure = baseline,
            colorMatrix1 = matrix(c.get(CameraCharacteristics.SENSOR_COLOR_TRANSFORM1)),
            colorMatrix2 = matrix(c.get(CameraCharacteristics.SENSOR_COLOR_TRANSFORM2)),
            forwardMatrix1 = matrix(c.get(CameraCharacteristics.SENSOR_FORWARD_MATRIX1)),
            forwardMatrix2 = matrix(c.get(CameraCharacteristics.SENSOR_FORWARD_MATRIX2)),
            calibration1 = matrix(c.get(CameraCharacteristics.SENSOR_CALIBRATION_TRANSFORM1)),
            calibration2 = matrix(c.get(CameraCharacteristics.SENSOR_CALIBRATION_TRANSFORM2)),
            illuminant1 = c.get(CameraCharacteristics.SENSOR_REFERENCE_ILLUMINANT1),
            illuminant2 = c.get(CameraCharacteristics.SENSOR_REFERENCE_ILLUMINANT2)?.toInt(),
            asShotNeutral = neutral,
            // The stack averages stackFrames frames per pixel: that much less noise variance.
            noiseProfile = LoficMerge.noiseProfile(ratio.k, iso).map { it / stackFrames }.toDoubleArray(),
            floatSamples = LoficDngFormat.isFloat(context),
            shading = shadingValues?.takeIf { it.isNotEmpty() },
            shadingCols = shadingDims?.getOrNull(0) ?: 0,
            shadingRows = shadingDims?.getOrNull(1) ?: 0
        )
        val name = "RAWR_" + SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.ROOT).format(Date()) + "_LOFIC.dng"
        val resolver = context.contentResolver
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, name)
            put(MediaStore.MediaColumns.MIME_TYPE, "image/x-adobe-dng")
            put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DCIM + "/Camera")
            put(MediaStore.MediaColumns.IS_PENDING, 1)
        }
        val uri = resolver.insert(MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values)
            ?: error("MediaStore insert failed")
        val l = IntArray(width)
        val sh = IntArray(width)
        val lb = LoficBlack.long()
        val sb = LoficBlack.short()
        (resolver.openOutputStream(uri) ?: error("no output stream")).use { raw ->
            BufferedOutputStream(raw, 1 shl 20).use { out ->
                val nativeReady = mergeReport != null || stackReport != null
                writer.write(out) { y, row ->
                    val merged = nativeReady &&
                        LoficNative.stackRow(y, ratio.k.toFloat(), ramp.lo.toFloat(), ramp.hi.toFloat(), row)
                    if (!merged) {
                        LoficMerge.unpackLong(longBytes, y, l, lb)
                        LoficMerge.unpackShort(shortBytes, y, sh, sb)
                        LoficMerge.mergeRow(l, sh, ratio.k, row, ramp.lo, ramp.hi)
                    }
                }
            }
        }
        values.clear()
        values.put(MediaStore.MediaColumns.IS_PENDING, 0)
        resolver.update(uri, values, null, null)
        val jpeg = queueJpeg(context, uri, name)
        val headroom = log2(LoficMerge.SHORT_RANGE * ratio.k / LoficMerge.LONG_CLIP)
        val module = ratio.measured && ratio.k > 0.75 * model && ratio.k < 1.25 * model
        Log.i(TAG, ("LOFIC_PHOTO_SAVED name=$name rows=$rows k=%.1f measured=${ratio.measured} samples=${ratio.samples} " +
            "model=%.1f iso=$iso exposureNs=$exposureNs headroom=%.2f aeExtraEv=${"%.2f".format(Locale.ROOT, extraEv)} module=$module result=${if (matched) "matched" else "nearest"} " +
            "frames=${"%.2f".format(Locale.ROOT, stackFrames)} jpeg=$jpeg neutral=${neutralValues.joinToString(",") { "%.3f".format(Locale.ROOT, it) }}")
            .format(Locale.ROOT, ratio.k, model, headroom))
        // Rawr 17U fork: per-channel black measurement (lens covered: the Long's real black per channel) and the
        // blacks in use, for the black calibration.
        Log.i(TAG, "LOFIC_BLACK name=$name iso=$iso darkLong=${LoficBlack.darkMeans(longBytes, rows)} " +
            "useLong=${LoficBlack.long().joinToString(",")} useShort=${LoficBlack.short().joinToString(",")}")
        return "LOFIC: saved $name (%.1f stops above the Long clip). ".format(Locale.ROOT, headroom) +
            if (jpeg.startsWith("queued")) LoficJpegQueue.userHint(context) else "JPEG $jpeg"
    }

    /**
     * Measurement line for the noise model (LOFIC_STATS): over the middle 1024x768 pixels, for the Long and the Short
     * and each of the four CFA positions, the mean of the raw values (black level not subtracted, nothing clipped), their
     * spread, and the spread from differences of same-colour neighbours two columns apart (sdDiff: free of gradients
     * and shading; on a dark or flat frame it is the temporal + pixel noise). Dark frames give the read noise and the
     * black level; flat frames at several exposures give the shot-noise slope.
     */
    private fun logStats(longBytes: ByteArray, shortBytes: ByteArray, rows: Int, iso: Int, exposureNs: Long) {
        val w = 1024
        val h = minOf(768, rows - 2)
        val x0 = (LoficSetup.RAW_WIDTH - w) / 2
        val y0 = ((rows - h) / 2) and 1.inv()
        val line = IntArray(LoficSetup.RAW_WIDTH)
        val text = StringBuilder("LOFIC_STATS iso=$iso exposureNs=$exposureNs rows=$rows window=${w}x$h")
        for (stream in 0..1) {
            val sum = DoubleArray(4)
            val sum2 = DoubleArray(4)
            val sumD2 = DoubleArray(4)
            val n = LongArray(4)
            val top = IntArray(4)
            for (y in y0 until y0 + h) {
                if (stream == 0) rawLong(longBytes, y, line) else rawShort(shortBytes, y, line)
                for (x in x0 until x0 + w) {
                    val c = (y and 1) * 2 + (x and 1)
                    val v = line[x]
                    val d = (v - line[x + 2]).toDouble()
                    sum[c] += v.toDouble()
                    sum2[c] += v.toDouble() * v.toDouble()
                    sumD2[c] += d * d
                    n[c]++
                    if (v > top[c]) top[c] = v
                }
            }
            val mean = DoubleArray(4) { sum[it] / n[it] }
            val sd = DoubleArray(4) { kotlin.math.sqrt(maxOf(0.0, sum2[it] / n[it] - mean[it] * mean[it])) }
            val sdDiff = DoubleArray(4) { kotlin.math.sqrt(sumD2[it] / (2.0 * n[it])) }
            fun list(values: DoubleArray) = values.joinToString(",") { "%.2f".format(Locale.ROOT, it) }
            text.append(if (stream == 0) " long" else " short")
                .append(" mean=").append(list(mean))
                .append(" sd=").append(list(sd))
                .append(" sdDiff=").append(list(sdDiff))
                .append(" max=").append(top.joinToString(","))
        }
        Log.i(TAG, text.toString())
    }

    /**
     * Measurement line for the exposure rule and the merge band (LOFIC_BANDS), over every fourth row of the frame:
     * the Long / Short ratio in each 1000 DN band of the black-subtracted Long (a constant ratio up to the clip means
     * the Long is linear there, so the merge band can sit higher), the share of pixels where the Long or the Short
     * clip, and how far the bright end (99.9th percentile) of each sits below its clip, in EV.
     */
    private fun logBands(longBytes: ByteArray, shortBytes: ByteArray, rows: Int, iso: Int, exposureNs: Long,
                         ramp: LoficMerge.Ramp) {
        val l = IntArray(LoficSetup.RAW_WIDTH)
        val s = IntArray(LoficSetup.RAW_WIDTH)
        val longClip = LoficSetup.LONG_WHITE - LoficSetup.LONG_BLACK
        val shortClip = LoficSetup.SHORT_WHITE - LoficSetup.SHORT_BLACK
        val bands = 16
        val sumL = DoubleArray(bands)
        val sumS = DoubleArray(bands)
        val count = LongArray(bands)
        val longHistogram = LongArray(256)
        val shortHistogram = LongArray(1024)
        var total = 0L
        var longClipped = 0L
        var shortClipped = 0L
        var y = 0
        while (y < rows) {
            rawLong(longBytes, y, l)
            rawShort(shortBytes, y, s)
            for (x in 0 until LoficSetup.RAW_WIDTH) {
                val lv = l[x] - LoficSetup.LONG_BLACK
                val sv = s[x] - LoficSetup.SHORT_BLACK
                total++
                longHistogram[(l[x] shr 6).coerceIn(0, 255)]++
                shortHistogram[s[x].coerceIn(0, 1023)]++
                if (sv >= shortClip) shortClipped++
                if (lv >= longClip) {
                    longClipped++
                } else if (lv >= 0) {
                    val band = minOf(bands - 1, lv / 1000)
                    sumL[band] += lv.toDouble()
                    sumS[band] += sv.toDouble()
                    count[band]++
                }
            }
            y += 4
        }
        fun percentile(histogram: LongArray): Int {
            val above = maxOf(1L, total / 1000L)
            var seen = 0L
            var i = histogram.size - 1
            while (i > 0) {
                seen += histogram[i]
                if (seen >= above) break
                i--
            }
            return i
        }
        val longTop = percentile(longHistogram) * 64 + 32 - LoficSetup.LONG_BLACK
        val shortTop = percentile(shortHistogram) - LoficSetup.SHORT_BLACK
        val longHeadroom = log2(longClip.toDouble() / maxOf(1, longTop))
        val shortHeadroom = log2(shortClip.toDouble() / maxOf(1, shortTop))
        val ratios = (0 until bands).joinToString(" ") { b ->
            val ratio = if (count[b] >= 2000 && sumS[b] > 0.0) "%.1f".format(Locale.ROOT, sumL[b] / sumS[b]) else "-"
            "${b}k=$ratio:${count[b]}"
        }
        Log.i(TAG, ("LOFIC_BANDS iso=$iso exposureNs=$exposureNs ramp=${ramp.lo.toInt()}-${ramp.hi.toInt()} " +
            "longClipped=%.4f shortClipped=%.5f longTop=$longTop longHeadroomEv=%.2f shortTop=$shortTop " +
            "shortHeadroomEv=%.2f ratio ").format(Locale.ROOT, longClipped.toDouble() / maxOf(1L, total),
            shortClipped.toDouble() / maxOf(1L, total), longHeadroom, shortHeadroom) + ratios)
    }

    /** One RAW14 row (7 bytes per 4 pixels) as the sensor wrote it: no black level, no clip. */
    private fun rawLong(src: ByteArray, row: Int, out: IntArray) {
        var o = row * LoficSetup.LONG_ROW_BYTES
        var x = 0
        while (x < LoficSetup.RAW_WIDTH) {
            val lsb = (src[o + 4].toInt() and 0xff) or ((src[o + 5].toInt() and 0xff) shl 8) or
                ((src[o + 6].toInt() and 0xff) shl 16)
            for (i in 0 until 4) out[x + i] = ((src[o + i].toInt() and 0xff) shl 6) or ((lsb shr (6 * i)) and 63)
            o += 7
            x += 4
        }
    }

    /** One RAW10 row (5 bytes per 4 pixels) as the sensor wrote it: no black level. */
    private fun rawShort(src: ByteArray, row: Int, out: IntArray) {
        var o = row * LoficSetup.SHORT_ROW_BYTES
        var x = 0
        while (x < LoficSetup.RAW_WIDTH) {
            val lsb = src[o + 4].toInt() and 0xff
            for (i in 0 until 4) out[x + i] = ((src[o + i].toInt() and 0xff) shl 2) or ((lsb shr (2 * i)) and 3)
            o += 5
            x += 4
        }
    }

    /** Queues the DNG's JPEG (Renderer: import, current look, JPEG export), as the LOFIC screen does. */
    private fun queueJpeg(context: Context, uri: android.net.Uri, name: String): String = try {
        LoficJpegQueue.add(context, uri, name)
    } catch (e: Exception) {
        Log.w(TAG, "jpeg", e)
        "failed (${e.message?.replace("%", " pct")})"
    }
}
