package com.rawr.camera.lofic

import android.util.Rational
import java.io.ByteArrayOutputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Rawr 17U fork: a linear CFA DNG (DNG 1.4) of the merged LOFIC frame in 16-bit IEEE floating point (SampleFormat 3),
 * BGGR, BaselineExposure so the Long clip renders as white (Anton Tretiakov's (@designation_zero) X17U LOFIC RAW
 * specification), lens shading baked into the values.
 *
 * Uses whole-number BlackLevel ([PEDESTAL] = 8) and WhiteLevel ([WHITE] = 64000, below half-float max 65504), with
 * `value = merged * (WHITE - PEDESTAL) + PEDESTAL` clamped to `[0, WHITE]`:
 * - Whole-number BlackLevel/WhiteLevel are read reliably by Lightroom, darktable, RapidRAW and Rawr's Renderer
 *   (avoiding the fractional BlackLevel drop that caused magenta shadows).
 * - Preserves noise below black down to -8 units (~-25 Long DN at ISO 50, ~-400 Long DN at ISO 797) without clipping.
 * - IEEE half precision near BlackLevel = 8 gives step size 8/1024 = 0.0078125 (~0.39 Long DN at ISO 797, >10 steps
 *   per sigma of 4-frame read noise), eliminating the dark-shadow banding of 16-bit integer DNGs (where 1 DN = 50 Long DN).
 */
internal class LoficDngWriter(
    private val width: Int,
    private val height: Int,
    private val make: String,
    private val model: String,
    private val uniqueModel: String,
    private val software: String,
    private val orientation: Int,
    private val exposureNs: Long,
    private val iso: Int,
    private val baselineExposure: Double,
    private val colorMatrix1: Array<Rational>?,
    private val colorMatrix2: Array<Rational>?,
    private val forwardMatrix1: Array<Rational>?,
    private val forwardMatrix2: Array<Rational>?,
    private val calibration1: Array<Rational>?,
    private val calibration2: Array<Rational>?,
    private val illuminant1: Int?,
    private val illuminant2: Int?,
    private val asShotNeutral: Array<Rational>?,
    /** DNG NoiseProfile (S, O) in the normalized domain, the same for R, G, B; null = none. */
    private val noiseProfile: DoubleArray? = null,
    /**
     * Rawr 17U fork: the frame's lens-shading map (Camera2 interleaved R, G_even, G_odd, B, [shadingCols] x
     * [shadingRows]), applied to the values (baked in, see gains); null = none.
     */
    private val shading: FloatArray? = null,
    private val shadingCols: Int = 0,
    private val shadingRows: Int = 0,
    /**
     * Rawr 17U fork (Anton, Dec 6: banding in the darkest parts of the integer files): 16-bit float samples (Anton
     * Tretiakov's layout, PR #17) instead of Ed's 16-bit integers (Settings > LOFIC DNG samples).
     */
    private val floatSamples: Boolean = true
) {
    private class Entry(val tag: Int, val type: Int, val count: Int, val data: ByteArray)

    private val entries = ArrayList<Entry>()

    // Float samples (Anton's PR #17): black 8, white 64000, 1.0 of the merge (k x 959) on the white level. Integers
    // (Ed's layout, Settings > LOFIC DNG samples): black 1024, white 65535, 1.0 placed 800 under the white level.
    private val black = if (floatSamples) PEDESTAL else INT_PEDESTAL
    private val white = if (floatSamples) WHITE else INT_WHITE
    /** Units per merged unit. */
    private val scale = if (floatSamples) SCALE else INT_WHITE - INT_PEDESTAL - INT_MARGIN

    /**
     * One merged unit as a fraction of the white level above black: BaselineExposure and NoiseProfile follow it (1 for
     * the float samples, 63711 / 64511 for Ed's integers).
     */
    private val k = scale / (white - black)

    private fun le(size: Int): ByteBuffer = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN)

    /**
     * The lens-shading map, validated and normalized (minimum gain 1), or null. Baked into the values (see write):
     * written as GainMap opcodes on top of the pedestal, a raw developer that applies them before subtracting
     * BlackLevel lifted the pedestal up to 4x in the corners - a pink veil (reported by Internet Explorer).
     */
    private val gains: FloatArray? = run {
        val ls = shading?.copyOf() ?: return@run null
        if (shadingCols < 2 || shadingRows < 2 || ls.size != shadingCols * shadingRows * 4) return@run null
        val sum = DoubleArray(4)
        val n = IntArray(4)
        var bad = 0
        for (i in ls.indices) {
            if (ls[i].isFinite() && ls[i] > 0f) {
                sum[i % 4] += ls[i].toDouble()
                n[i % 4]++
            } else bad++
        }
        if (bad * 4 > ls.size || n.any { it == 0 }) return@run null
        var minGain = 1f
        for (i in ls.indices) {
            if (!(ls[i].isFinite() && ls[i] > 0f)) ls[i] = (sum[i % 4] / n[i % 4]).toFloat()
            minGain = minOf(minGain, ls[i])
        }
        if (minGain < 1f) for (i in ls.indices) ls[i] /= minGain
        ls
    }

    private val rowGainX0: IntArray? = if (gains != null) IntArray(width) { x ->
        (x.toFloat() / (width - 1) * (shadingCols - 1)).toInt().coerceIn(0, shadingCols - 2)
    } else null

    private val rowGainTx: FloatArray? = if (gains != null && rowGainX0 != null) FloatArray(width) { x ->
        x.toFloat() / (width - 1) * (shadingCols - 1) - rowGainX0[x]
    } else null

    /**
     * Gains of row [y] for its two Bayer channels, bilinear over the map (map point i at i / (points - 1) of the
     * image), into [out] per pixel. BGGR: Camera2 channel R = 0 at (1, 1), G_even = 1 at (0, 1), G_odd = 2 at (1, 0),
     * B = 3 at (0, 0), as encoding/dng/DngGainMapOpcode.cpp places them.
     */
    private fun rowGains(y: Int, out: FloatArray) {
        val g = gains ?: return
        val x0Arr = rowGainX0 ?: return
        val txArr = rowGainTx ?: return
        val cols = shadingCols
        val fy = y.toFloat() / (height - 1) * (shadingRows - 1)
        val y0 = fy.toInt().coerceIn(0, shadingRows - 2)
        val ty = fy - y0
        val oneMinusTy = 1f - ty
        val row0 = y0 * cols * 4
        val row1 = (y0 + 1) * cols * 4
        val chEven = if (y and 1 == 0) 3 else 2  // x even: B on even rows, G_odd on odd rows
        val chOdd = if (y and 1 == 0) 1 else 0   // x odd: G_even on even rows, R on odd rows
        for (x in 0 until width) {
            val ch = if (x and 1 == 0) chEven else chOdd
            val x0 = x0Arr[x] * 4 + ch
            val tx = txArr[x]
            val a = g[row0 + x0]
            val b = g[row0 + x0 + 4]
            val c = g[row1 + x0]
            val d = g[row1 + x0 + 4]
            out[x] = (a + (b - a) * tx) * oneMinusTy + (c + (d - c) * tx) * ty
        }
    }

    private fun short(tag: Int, vararg v: Int) {
        val b = le(2 * v.size)
        v.forEach { b.putShort(it.toShort()) }
        entries += Entry(tag, 3, v.size, b.array())
    }

    private fun long(tag: Int, vararg v: Long) {
        val b = le(4 * v.size)
        v.forEach { b.putInt(it.toInt()) }
        entries += Entry(tag, 4, v.size, b.array())
    }

    private fun bytes(tag: Int, vararg v: Int) {
        entries += Entry(tag, 1, v.size, ByteArray(v.size) { v[it].toByte() })
    }

    private fun doubles(tag: Int, v: DoubleArray) {
        val b = le(8 * v.size)
        v.forEach { b.putDouble(it) }
        entries += Entry(tag, 12, v.size, b.array())
    }

    private fun ascii(tag: Int, s: String) {
        val a = (s + "\u0000").toByteArray(Charsets.US_ASCII)
        entries += Entry(tag, 2, a.size, a)
    }

    private fun rational(tag: Int, signed: Boolean, v: Array<Rational>) {
        val b = le(8 * v.size)
        v.forEach {
            b.putInt(it.numerator)
            b.putInt(it.denominator)
        }
        entries += Entry(tag, if (signed) 10 else 5, v.size, b.array())
    }

    private fun srational(tag: Int, v: Double) {
        val den = 1_000_000
        rational(tag, true, arrayOf(Rational(Math.round(v * den).toInt(), den)))
    }

    /** Exposure time in microseconds, exact for the HAL's nanosecond values to the microsecond. */
    private fun exposureRational(): Rational = Rational(maxOf(1L, exposureNs / 1000L).toInt(), 1_000_000)

    private fun buildEntries(dataOffset: Long) {
        entries.clear()
        long(254, 0)
        long(256, width.toLong())
        long(257, height.toLong())
        short(258, 16)
        short(259, 1)
        short(262, 32803)
        ascii(271, make)
        ascii(272, model)
        long(273, dataOffset)
        short(274, orientation)
        short(277, 1)
        long(278, height.toLong())
        long(279, width.toLong() * height * 2)
        short(284, 1)
        ascii(305, software)
        short(339, if (floatSamples) 3 else 1)
        short(33421, 2, 2)
        bytes(33422, 2, 1, 1, 0)
        rational(33434, false, arrayOf(exposureRational()))
        short(34855, iso.coerceIn(0, 65535))
        bytes(50706, 1, 4, 0, 0)
        bytes(50707, 1, 4, 0, 0)
        ascii(50708, uniqueModel)
        short(50714, black.toInt())
        long(50717, white.toLong())
        colorMatrix1?.let { rational(50721, true, it) }
        colorMatrix2?.let { rational(50722, true, it) }
        calibration1?.let { rational(50723, true, it) }
        calibration2?.let { rational(50724, true, it) }
        asShotNeutral?.let { rational(50728, false, it) }
        noiseProfile?.takeIf { it.size == 2 }?.let { (sv, ov) ->
            val s = sv * k
            val o = ov * k * k
            doubles(51041, doubleArrayOf(s, o, s, o, s, o))
        }
        srational(50730, baselineExposure - Math.log(k) / Math.log(2.0))
        illuminant1?.let { short(50778, it) }
        illuminant2?.let { short(50779, it) }
        forwardMatrix1?.let { rational(50964, true, it) }
        forwardMatrix2?.let { rational(50965, true, it) }
        entries.sortBy { it.tag }
    }

    /** The header (TIFF header, IFD0 and its out-of-line values); the pixel data follows it directly. */
    private fun header(): ByteArray {
        // Two passes: the data offset depends on the header size, which does not depend on the offset's value.
        buildEntries(0)
        val ifdSize = 2 + entries.size * 12 + 4
        val extra = entries.sumOf { if (it.data.size > 4) (it.data.size + 1) and 1.inv() else 0 }
        val dataOffset = 8L + ifdSize + extra
        buildEntries(dataOffset)
        val out = ByteArrayOutputStream(dataOffset.toInt())
        val head = le(8)
        head.put('I'.code.toByte()).put('I'.code.toByte()).putShort(42).putInt(8)
        out.write(head.array())
        val ifd = le(ifdSize)
        ifd.putShort(entries.size.toShort())
        var valueOffset = 8 + ifdSize
        val values = ByteArrayOutputStream()
        for (e in entries) {
            ifd.putShort(e.tag.toShort()).putShort(e.type.toShort()).putInt(e.count)
            if (e.data.size <= 4) {
                val inline = ByteArray(4)
                e.data.copyInto(inline)
                ifd.put(inline)
            } else {
                ifd.putInt(valueOffset)
                values.write(e.data)
                if (e.data.size and 1 == 1) values.write(0)
                valueOffset += (e.data.size + 1) and 1.inv()
            }
        }
        ifd.putInt(0)
        out.write(ifd.array())
        out.write(values.toByteArray())
        check(out.size().toLong() == dataOffset) { "DNG header size ${out.size()} != $dataOffset" }
        return out.toByteArray()
    }

    /** Writes the DNG; [row] fills one merged row (width values, 1.0 = k x 959) for each row index in turn. */
    fun write(out: OutputStream, row: (Int, FloatArray) -> Unit) {
        out.write(header())
        val values = FloatArray(width)
        val gainRow = FloatArray(width)
        val bytes = ByteArray(width * 2)
        val sc = scale.toFloat()
        val ped = black.toFloat()
        val maxV = white.toFloat()
        for (y in 0 until height) {
            row(y, values)
            if (gains != null) {
                rowGains(y, gainRow)
                for (x in 0 until width) values[x] *= gainRow[x]
            }
            var o = 0
            for (x in 0 until width) {
                val v = values[x] * sc + ped
                val h = if (floatSamples) floatToHalf(if (v.isNaN()) ped else v.coerceIn(0f, maxV))
                    else if (v.isNaN()) ped.toInt() else Math.round(v).coerceIn(0, maxV.toInt())
                bytes[o] = h.toByte()
                bytes[o + 1] = (h ushr 8).toByte()
                o += 2
            }
            out.write(bytes)
        }
        out.flush()
    }

    internal companion object {
        /** BlackLevel: whole-number pedestal keeping negative noise strictly positive in float16. */
        const val PEDESTAL = 8.0
        /** WhiteLevel: exact in IEEE float16 (0x7bd0) and strictly below half-float max 65504. */
        const val WHITE = 64000.0
        /** Float units per normalized merged unit (BlackLevel..WhiteLevel maps 0.0..1.0 exactly). */
        const val SCALE = WHITE - PEDESTAL

        /** Ed's (adityawarmanfw) 16-bit integer layout: black 1024, white 65535, 800 of headroom under the white. */
        const val INT_PEDESTAL = 1024.0
        const val INT_WHITE = 65535.0
        const val INT_MARGIN = 800.0

        /** Converts a finite non-negative float in [0, 64000] to IEEE 754 binary16 (round-to-nearest-even). */
        fun floatToHalf(value: Float): Int {
            val bits = java.lang.Float.floatToRawIntBits(value)
            if (bits <= 0) return 0
            val exp = (bits ushr 23) and 0xff
            val mant = bits and 0x7fffff
            val exp16 = exp - 112
            if (exp16 >= 1) {
                if (exp16 >= 31) return 0x7bff  // largest finite half (65504)
                val halfMant = mant ushr 13
                val rem = mant and 0x1fff
                var h = (exp16 shl 10) or halfMant
                if (rem > 0x1000 || (rem == 0x1000 && (halfMant and 1) != 0)) h++
                return if (h >= 0x7c00) 0x7bff else h
            }
            if (exp16 < -10) return 0
            val fullMant = mant or 0x800000
            val shift = 14 - exp16
            var h = fullMant ushr shift
            val rem = fullMant and ((1 shl shift) - 1)
            val mid = 1 shl (shift - 1)
            if (rem > mid || (rem == mid && (h and 1) != 0)) h++
            return h
        }
    }
}
