package com.rawr.camera.lofic

/**
 * Rawr 17U fork: the LOFIC pair's black levels, per Bayer channel (B, G1, G2, R: the BGGR position (y & 1) * 2 + (x & 1)).
 * The Long's real black differs per channel from the 1024 the specification gives (2-4 DN in the deep shadows of a
 * reported LOFIC DNG, a blue/magenta cast once the exposure is raised). Defaults: 1024 (Long) and 64 (Short) on every
 * channel; debug.rawr.lofic_black_long / debug.rawr.lofic_black_short ("b,g1,g2,r", adb only) override them, to try
 * measured values without a new build. The native stack (imaging/LoficStack.h) reads the same properties.
 */
internal object LoficBlack {
    private fun prop(key: String, default: Int): IntArray {
        val v = try {
            com.rawr.camera.integration.SystemPropertiesUtil.get(key)
        } catch (e: Throwable) {
            null
        }
        val parts = v?.split(',')?.mapNotNull { it.trim().toIntOrNull() }
        return if (parts != null && parts.size == 4 && parts.all { it in (default - 200)..(default + 200) })
            parts.toIntArray() else IntArray(4) { default }
    }

    fun long(): IntArray = prop("debug.rawr.lofic_black_long", LoficSetup.LONG_BLACK)
    fun short(): IntArray = prop("debug.rawr.lofic_black_short", LoficSetup.SHORT_BLACK)

    /**
     * Per-channel mean of the raw Long codes at or under [limit] (dark pixels), for the log: on a frame with the lens
     * covered it is the Long's black per channel. Returns "b,g1,g2,r n=..." or "-" when too few dark pixels.
     */
    fun darkMeans(long: ByteArray, rows: Int, limit: Int = LoficSetup.LONG_BLACK + 40): String {
        val sum = DoubleArray(4)
        val n = LongArray(4)
        for (row in 0 until rows) {
            var o = row * LoficSetup.LONG_ROW_BYTES
            if (o + LoficSetup.LONG_ROW_BYTES > long.size) break
            var x = 0
            while (x < LoficSetup.RAW_WIDTH) {
                val lsb = (long[o + 4].toInt() and 0xff) or ((long[o + 5].toInt() and 0xff) shl 8) or
                    ((long[o + 6].toInt() and 0xff) shl 16)
                for (i in 0 until 4) {
                    val v = ((long[o + i].toInt() and 0xff) shl 6) or ((lsb shr (6 * i)) and 63)
                    if (v <= limit) {
                        val c = ((row and 1) shl 1) or (i and 1)
                        sum[c] += v
                        n[c]++
                    }
                }
                o += 7
                x += 4
            }
        }
        if (n.any { it < 1000 }) return "-"
        return (0 until 4).joinToString(",") { "%.2f".format(java.util.Locale.ROOT, sum[it] / n[it]) } +
            " n=" + n.joinToString(",")
    }
}
