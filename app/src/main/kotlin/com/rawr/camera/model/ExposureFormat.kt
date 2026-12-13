package com.rawr.camera.model

import kotlin.math.roundToInt

/**
 * Single owner of exposure/focus display formatting.
 *
 * Previously duplicated between NativeCapabilityProjection (candidate labels)
 * and NativeCaptureScreenController (applied readouts); the branches are
 * identical, so both call sites share these verbatim.
 */
internal object ExposureFormat {
    fun formatShutterDegree(angleDeg: Double): String {
        if (angleDeg > 0.0 && angleDeg < 0.001) return "<0.001°"
        val label = java.math.BigDecimal.valueOf(angleDeg)
            .setScale(5, java.math.RoundingMode.HALF_UP)
            .stripTrailingZeros()
            .toPlainString()
        return "${label}°"
    }

    /**
     * Rawr 17U fork: a video shutter angle label ("180°") as shown: the speed it gives at [fps] ("1/48" at 24 fps), or
     * with Settings > Video > Shutter as an angle on (VideoShutterDisplaySettings) the angle in three significant
     * figures. Other labels pass through.
     */
    fun videoShutterLabel(angleLabel: String, fps: Int): String {
        val degrees = angleLabel.removeSuffix("°").toDoubleOrNull()?.takeIf { it > 0.0 } ?: return angleLabel
        if (com.rawr.camera.settings.model.VideoShutterDisplaySettings.showAngle || fps <= 0) {
            // Three significant figures (11.25° reads 11.3°, 1.40625° reads 1.41°), so every value fits on the tape.
            return java.math.BigDecimal.valueOf(degrees).round(java.math.MathContext(3))
                .stripTrailingZeros().toPlainString() + "°"
        }
        val seconds = degrees / 360.0 / fps
        if (seconds >= 0.5) return formatShutterNs((seconds * 1_000_000_000.0).toLong())
        // Read as a camera would: 1/48, 1/96, 1/190, 1/1500 (two significant figures past 1/100).
        val d = (1.0 / seconds).roundToInt().coerceAtLeast(1)
        val shown = if (d < 100) d else {
            val step = Math.pow(10.0, kotlin.math.floor(kotlin.math.log10(d.toDouble())) - 1).toInt()
            (d + step / 2) / step * step
        }
        return "1/$shown"
    }

    fun formatShutterNs(ns: Long): String {
        val seconds = ns / 1_000_000_000.0
        return if (seconds < 0.5) {
            "1/${(1.0 / seconds).roundToInt().coerceAtLeast(1)}"
        } else if (seconds < 10.0) {
            "%.1fs".format(seconds).replace(".0s", "s")
        } else {
            "${seconds.roundToInt()}s"
        }
    }

    fun formatEv(ev: Double): String = "%+.1f".format(ev)

    /** Lens readouts at or below this (≥ 100 m) read as ∞; HALs rarely report exactly 0 D. */
    const val INFINITY_DIOPTERS = .01f

    fun formatFocusDistance(diopters: Float): String = when {
        diopters <= INFINITY_DIOPTERS -> {
            "∞"
        }

        else -> {
            val meters = 1f / diopters
            if (meters < 1f) "%.2f m".format(meters) else "%.1f m".format(meters)
        }
    }
}
