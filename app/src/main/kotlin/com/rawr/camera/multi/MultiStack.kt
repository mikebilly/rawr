package com.rawr.camera.multi

import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CaptureResult
import android.media.Image
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.ShortBuffer
import java.util.concurrent.Callable
import java.util.concurrent.Executors
import kotlin.math.abs
import kotlin.math.sqrt

/**
 * Rawr 17U fork, multi-lens camera (Paulo, Dec 7): one lens's LOW ISO frames averaged into one RAW16 picture for its
 * DNG. Each frame is aligned to the reference (the first) by one shift for the whole frame, in whole Bayer cells so
 * every pixel keeps its colour (coarse on 16-pixel blocks, then per cell around it), and each pixel is averaged with
 * the reference only where the two agree within the sensor's noise (SENSOR_NOISE_PROFILE): what moved between the
 * frames stays the reference's. Four frames: up to half the noise at the same handheld time and ISO.
 */
internal object MultiStack {
    private const val TAG = "RawrMulti"
    private const val BLOCK = 16          // coarse block side, pixels
    private const val COARSE_SEARCH = 8   // blocks searched each way (128 px)
    private const val FINE_SEARCH = 8     // Bayer cells searched each way around the coarse shift (16 px)
    private const val FINE_STEP = 4       // every 4th cell (each way) is compared at the fine level
    private const val AGREE = 3.0         // sigmas of the difference within which a pixel is averaged

    fun merge(c: CameraCharacteristics, result: CaptureResult, reference: Image, others: List<Image>,
              label: String): ByteBuffer {
        val started = System.nanoTime()
        val w = reference.width
        val h = reference.height
        val ref = plane(reference)
        val frames = others.map { plane(it) }
        val blackPattern = result.get(CaptureResult.SENSOR_DYNAMIC_BLACK_LEVEL)?.map { it.toDouble() }
            ?: c.get(CameraCharacteristics.SENSOR_BLACK_LEVEL_PATTERN)?.let { p ->
                listOf(p.getOffsetForIndex(0, 0), p.getOffsetForIndex(1, 0), p.getOffsetForIndex(0, 1), p.getOffsetForIndex(1, 1))
                    .map { it.toDouble() }
            } ?: listOf(64.0, 64.0, 64.0, 64.0)
        val black = blackPattern.average()
        val white = (result.get(CaptureResult.SENSOR_DYNAMIC_WHITE_LEVEL)
            ?: c.get(CameraCharacteristics.SENSOR_INFO_WHITE_LEVEL) ?: 1023).toDouble()
        // Noise variance in DN for a value v above black: S*(white-black)*v + O*(white-black)^2 (the profile is normalised).
        val profile = result.get(CaptureResult.SENSOR_NOISE_PROFILE)
        val range = white - black
        val s = profile?.map { it.first }?.average()?.times(range) ?: 1.0
        val o = profile?.map { it.second }?.average()?.times(range * range) ?: 4.0

        val refCoarse = blocks(ref.buf, ref.stride, w, h, black)
        val refCells = cells(ref.buf, ref.stride, w, h)
        val shifts = frames.map { f ->
            val (bx, by) = coarseShift(refCoarse, blocks(f.buf, f.stride, w, h, black), w / BLOCK, h / BLOCK)
            fineShift(refCells, cells(f.buf, f.stride, w, h), w / 2, h / 2, bx * BLOCK / 2, by * BLOCK / 2)
        }

        val out = ByteBuffer.allocateDirect(w * h * 2).order(ByteOrder.nativeOrder())
        val outShorts = out.asShortBuffer()
        val threads = Runtime.getRuntime().availableProcessors().coerceIn(1, 8)
        val pool = Executors.newFixedThreadPool(threads)
        val kept = try {
            val band = (h + threads - 1) / threads
            pool.invokeAll((0 until threads).map { t ->
                Callable {
                    var used = 0L
                    val y0 = t * band
                    val y1 = minOf(h, y0 + band)
                    for (y in y0 until y1) {
                        for (x in 0 until w) {
                            val r = ref.at(x, y)
                            val above = (r - black).coerceAtLeast(0.0)
                            val limit = AGREE * sqrt(2.0 * (s * above + o))
                            var sum = r
                            var n = 1
                            for (k in frames.indices) {
                                val (dx, dy) = shifts[k]
                                val fx = x + 2 * dx
                                val fy = y + 2 * dy
                                if (fx < 0 || fy < 0 || fx >= w || fy >= h) continue
                                val v = frames[k].at(fx, fy)
                                if (abs(v - r) <= limit) { sum += v; n++ }
                            }
                            used += n - 1
                            outShorts.put(y * w + x, (sum / n + 0.5).toInt().coerceIn(0, 65535).toShort())
                        }
                    }
                    used
                }
            }).sumOf { it.get() }
        } finally {
            pool.shutdown()
        }
        val possible = w.toLong() * h * frames.size
        Log.i(TAG, "MULTI_STACK lens=$label frames=${frames.size + 1} shifts=" +
            shifts.joinToString(" ") { "${2 * it.first},${2 * it.second}" } +
            " averaged=%.1f%% ms=%d".format(java.util.Locale.ROOT, 100.0 * kept / possible.coerceAtLeast(1),
                (System.nanoTime() - started) / 1_000_000))
        out.rewind()
        return out
    }

    /**
     * Multiplies the NoiseProfile (tag 51041, DOUBLE pairs S, O) of a little-endian DNG written by DngCreator by
     * [factor], in place. Logs and leaves the file as it is when the tag is not in the first IFD.
     */
    fun scaleNoiseProfile(dng: ByteArray, factor: Double) {
        val b = ByteBuffer.wrap(dng).order(ByteOrder.LITTLE_ENDIAN)
        if (dng.size < 8 || b.getShort(0).toInt() != 0x4949) { Log.w(TAG, "MULTI_NOISE not a little-endian TIFF"); return }
        val ifd = b.getInt(4)
        val count = b.getShort(ifd).toInt() and 0xFFFF
        for (i in 0 until count) {
            val e = ifd + 2 + 12 * i
            if ((b.getShort(e).toInt() and 0xFFFF) != 51041) continue
            val type = b.getShort(e + 2).toInt()
            val n = b.getInt(e + 4)
            if (type != 12) { Log.w(TAG, "MULTI_NOISE type $type"); return }
            val at = b.getInt(e + 8)
            for (k in 0 until n) b.putDouble(at + 8 * k, b.getDouble(at + 8 * k) * factor)
            Log.i(TAG, "MULTI_NOISE profile x%.3f (%d values)".format(java.util.Locale.ROOT, factor, n))
            return
        }
        Log.w(TAG, "MULTI_NOISE no NoiseProfile in IFD0")
    }

    private class Plane(val buf: ShortBuffer, val stride: Int) {
        fun at(x: Int, y: Int): Double = (buf.get(y * stride + x).toInt() and 0xFFFF).toDouble()
    }

    private fun plane(image: Image): Plane {
        val p = image.planes[0]
        return Plane(p.buffer.duplicate().order(ByteOrder.nativeOrder()).asShortBuffer(), p.rowStride / 2)
    }

    /** Mean over BLOCK x BLOCK pixels, above black. */
    private fun blocks(buf: ShortBuffer, stride: Int, w: Int, h: Int, black: Double): FloatArray {
        val bw = w / BLOCK
        val bh = h / BLOCK
        val out = FloatArray(bw * bh)
        for (by in 0 until bh) for (bx in 0 until bw) {
            var sum = 0L
            for (y in by * BLOCK until (by + 1) * BLOCK step 2) for (x in bx * BLOCK until (bx + 1) * BLOCK step 2)
                sum += buf.get(y * stride + x).toInt() and 0xFFFF
            out[by * bw + bx] = (sum.toDouble() / (BLOCK * BLOCK / 4) - black).toFloat()
        }
        return out
    }

    /** One value per Bayer cell: the sum of its four pixels. */
    private fun cells(buf: ShortBuffer, stride: Int, w: Int, h: Int): FloatArray {
        val cw = w / 2
        val ch = h / 2
        val out = FloatArray(cw * ch)
        for (cy in 0 until ch) {
            val r0 = 2 * cy * stride
            val r1 = r0 + stride
            for (cx in 0 until cw) {
                val x = 2 * cx
                out[cy * cw + cx] = ((buf.get(r0 + x).toInt() and 0xFFFF) + (buf.get(r0 + x + 1).toInt() and 0xFFFF) +
                    (buf.get(r1 + x).toInt() and 0xFFFF) + (buf.get(r1 + x + 1).toInt() and 0xFFFF)).toFloat()
            }
        }
        return out
    }

    /** The shift (in blocks) of [frame] against [ref] with the least mean absolute difference. */
    private fun coarseShift(ref: FloatArray, frame: FloatArray, bw: Int, bh: Int): Pair<Int, Int> {
        var best = Double.MAX_VALUE
        var bestX = 0
        var bestY = 0
        for (dy in -COARSE_SEARCH..COARSE_SEARCH) for (dx in -COARSE_SEARCH..COARSE_SEARCH) {
            var sum = 0.0
            var n = 0
            for (y in COARSE_SEARCH until bh - COARSE_SEARCH) for (x in COARSE_SEARCH until bw - COARSE_SEARCH) {
                sum += abs(ref[y * bw + x] - frame[(y + dy) * bw + x + dx]); n++
            }
            val mean = sum / n.coerceAtLeast(1)
            if (mean < best) { best = mean; bestX = dx; bestY = dy }
        }
        return bestX to bestY
    }

    /** The shift (in Bayer cells) around ([cx0], [cy0]) with the least mean absolute difference. */
    private fun fineShift(ref: FloatArray, frame: FloatArray, cw: Int, ch: Int, cx0: Int, cy0: Int): Pair<Int, Int> {
        val margin = FINE_SEARCH + COARSE_SEARCH * BLOCK / 2 + 1
        var best = Double.MAX_VALUE
        var bestX = cx0
        var bestY = cy0
        for (dy in cy0 - FINE_SEARCH..cy0 + FINE_SEARCH) for (dx in cx0 - FINE_SEARCH..cx0 + FINE_SEARCH) {
            var sum = 0.0
            var n = 0
            var y = margin
            while (y < ch - margin) {
                var x = margin
                while (x < cw - margin) {
                    sum += abs(ref[y * cw + x] - frame[(y + dy) * cw + x + dx]); n++
                    x += FINE_STEP
                }
                y += FINE_STEP
            }
            val mean = sum / n.coerceAtLeast(1)
            if (mean < best) { best = mean; bestX = dx; bestY = dy }
        }
        return bestX to bestY
    }
}
