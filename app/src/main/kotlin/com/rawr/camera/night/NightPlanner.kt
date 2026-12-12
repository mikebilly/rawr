package com.rawr.camera.night

import kotlin.math.abs
import kotlin.math.ln
import kotlin.math.log2
import kotlin.math.roundToInt

// Rawr 17U fork: Night mode from apos-fandango's rawr-xiaomi14u (Dec 4-5, Night P1 and later: the planner, settings and
// run state as there). The lens constants are the 14 Ultra's 1x; on the 17 Ultra the 1x is close (about f/1.67, 8.7 mm),
// so the NPF shutter still lands on 15 s.

/** Night mode plans: Auto picks Low light or Astro from the scene. */
/** Dec 4 (user): tripod only; handheld night stays in Photo / Pro with merge (more frames, DCG). */
enum class NightPlan(val label: String) { Auto("AUTO"), LowLight("LOW LIGHT"), Astro("ASTRO") }

/** What a Night shot will take: [frames] equal frames of [frameShutterS] at [iso]. */
data class NightShot(
    /** Auto resolved to Low light or Astro. */
    val plan: NightPlan,
    val frameShutterS: Double,
    val iso: Int,
    val frames: Int,
) {
    val totalS: Double get() = frameShutterS * frames
}

/**
 * The Night planner (pure, so it can be tested). The scene comes in as the viewfinder's own exposure: the shutter and
 * ISO the camera's AE settled on ([meteredShutterS] x [meteredIso], with its EV bias already in). A Night frame keeps
 * that exposure (shutter x ISO), spread over a longer shutter at a lower ISO.
 *
 * - **Astro:** the frame shutter is capped by the NPF rule t = (35 N + 30 p) / f (stars stay points): 1x f/1.63,
 *   f = 8.7 mm, 12 MP pitch 3.2 µm → 17.6 s, taken as 15 s. ISO from the scene, 800-3200. Frames fill the time
 *   (Auto = 4 min).
 * - **Low light:** the shortest frame that reaches base-ish ISO (100-800), at most 8 s; 8 frames on Auto.
 * - **Auto:** Astro when the scene is darker than about EV100 -1 (moonless or moonlit landscapes), else Low light.
 */
object NightPlanner {
    /** Frame shutters offered (seconds). */
    val SHUTTERS = listOf(0.25, 0.5, 1.0, 2.0, 3.0, 4.0, 6.0, 8.0, 10.0, 13.0, 15.0, 20.0, 25.0, 30.0)
    /** ISO steps (1/3 stop). */
    val ISOS = listOf(50, 64, 80, 100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 2500, 3200, 4000, 5000, 6400)
    /** TIME choices (seconds); 0 = Auto. */
    val TIMES = listOf(0, 30, 60, 120, 240, 360)
    const val ASTRO_AUTO_TIME_S = 240
    const val LOW_LIGHT_AUTO_FRAMES = 8
    const val MIN_FRAMES = 4
    /** Native burst limit (capture journal). */
    const val MAX_FRAMES = 30
    const val LOW_LIGHT_MAX_FRAME_S = 8.0
    /** Darker than this (EV at ISO 100) is a sky for stars. */
    const val ASTRO_BELOW_EV100 = -1.0

    /** NPF rule (seconds) for a lens: aperture N, pixel pitch in µm, real focal length in mm. */
    fun npfSeconds(fNumber: Double, pitchUm: Double, focalMm: Double): Double = (35.0 * fNumber + 30.0 * pitchUm) / focalMm

    /** The 1x (LYT-900, 12 MP binned): 17.6 s. */
    val ASTRO_NPF_S = npfSeconds(1.63, 3.2, 8.7)

    /** Scene brightness as EV at ISO 100. */
    fun ev100(fNumber: Double, shutterS: Double, iso: Int): Double =
        log2(fNumber * fNumber / shutterS) - log2(iso / 100.0)

    fun plan(
        asked: NightPlan,
        timeS: Int,
        fNumber: Double,
        meteredShutterS: Double,
        meteredIso: Int,
        /**
         * Rawr 17U fork: the longest shutter the lens takes now (the 17U's 1x advertises 1 s unless its profile allows
         * longer). Frames stay within it; the ISO makes up the rest (Dec 6 test: 8 s planned, 1 s taken, 3 stops dark).
         */
        maxShutterS: Double = Double.MAX_VALUE,
        /** Rawr 17U fork: the viewfinder's AE sat at its limit (highest ISO at its longest shutter): darker than metered. */
        meterAtLimit: Boolean = false,
    ): NightShot {
        // Rawr 17U fork (Paulo, Dec 6): brighter than the viewfinder's own exposure. Rawr AE keeps dim scenes dark
        // (Night Look Natural); NIGHT takes them as Bright would (half that darkening back), and a meter at its limit
        // gets 2 EV more.
        val lift = brightenEv(ev100(fNumber, meteredShutterS, meteredIso), meterAtLimit)
        val exposure = meteredShutterS * meteredIso * Math.pow(2.0, lift)  // shutter x ISO the shot is given
        val longest = maxShutterS.coerceAtLeast(SHUTTERS.first())
        val plan = when (asked) {
            NightPlan.Auto -> if (ev100(fNumber, meteredShutterS, meteredIso) < ASTRO_BELOW_EV100) NightPlan.Astro
                else NightPlan.LowLight
            else -> asked
        }
        return when (plan) {
            NightPlan.Astro -> {
                val shutter = SHUTTERS.last { it <= minOf(ASTRO_NPF_S, longest) }
                val iso = nearestIso(exposure / shutter, 800, if (shutter < ASTRO_NPF_S - 3.0) 6400 else 3200)
                val time = if (timeS > 0) timeS else ASTRO_AUTO_TIME_S
                NightShot(plan, shutter, iso, (time / shutter).roundToInt().coerceIn(MIN_FRAMES, MAX_FRAMES))
            }
            else -> {
                // The shortest frame that gets to ISO 100 or below, else the longest allowed with the ISO it needs.
                val cap = minOf(LOW_LIGHT_MAX_FRAME_S, longest)
                val shutter = SHUTTERS.firstOrNull { it <= cap && exposure / it <= 100.0 }
                    ?: SHUTTERS.last { it <= cap }
                // A lens capped short of the frame Low light wants may need more than ISO 800.
                val iso = nearestIso(exposure / shutter, 50, if (shutter < LOW_LIGHT_MAX_FRAME_S) 3200 else 800)
                val frames = if (timeS > 0) (timeS / shutter).roundToInt() else LOW_LIGHT_AUTO_FRAMES
                NightShot(NightPlan.LowLight, shutter, iso, frames.coerceIn(MIN_FRAMES, MAX_FRAMES))
            }
        }
    }

    /** Rawr AE's Natural night key (RawrAutoExposure.h nightKeyOffsetEv: day EV100 7, night 0, -1.7 EV), <= 0. */
    fun naturalNightKeyEv(ev100: Double): Double {
        val x = ((7.0 - ev100) / 7.0).coerceIn(0.0, 1.0)
        return x * x * (3.0 - 2.0 * x) * -1.7
    }

    /** EV NIGHT adds over the metered exposure: half the Natural darkening back, +2 EV when the meter was at its limit. */
    fun brightenEv(ev100: Double, meterAtLimit: Boolean): Double =
        -0.5 * naturalNightKeyEv(ev100) + if (meterAtLimit) METER_LIMIT_LIFT_EV else 0.0

    const val METER_LIMIT_LIFT_EV = 2.0

    private fun nearestIso(want: Double, min: Int, max: Int): Int =
        ISOS.filter { it in min..max }.minBy { abs(ln(it / want.coerceAtLeast(1.0))) }

    /** "15\"", "1/4", "2\"" as on the readout row. */
    fun shutterLabel(s: Double): String = when {
        s >= 1.0 -> "${if (s % 1.0 == 0.0) s.toInt().toString() else s.toString()}\""
        else -> "1/${(1.0 / s).roundToInt()}"
    }

    /**
     * The viewfinder readout back to seconds ("1/30", "1/33k", "0.8s", "15s"; ExposureFormat), for the plan shown
     * before the press. Null when it isn't a shutter speed (an angle, a blank).
     */
    fun parseShutterLabel(label: String?): Double? {
        val t = label?.trim()?.lowercase() ?: return null
        return when {
            t.startsWith("1/") -> t.removePrefix("1/").let { d ->
                if (d.endsWith("k")) d.dropLast(1).toDoubleOrNull()?.let { 1.0 / (it * 1000.0) }
                else d.toDoubleOrNull()?.let { 1.0 / it }
            }
            t.endsWith("s") -> t.dropLast(1).toDoubleOrNull()
            else -> null
        }?.takeIf { it > 0.0 && it.isFinite() }
    }

    /** "16 × 15\"" as on the plan plate. */
    fun shotLabel(shot: NightShot): String = "${shot.frames} × ${shutterLabel(shot.frameShutterS)}"

    /** "4:00" */
    fun durationLabel(s: Double): String {
        if (s < 10.0) return "%.1f s".format(java.util.Locale.ROOT, s)
        val t = s.roundToInt()
        return "${t / 60}:${(t % 60).toString().padStart(2, '0')}"
    }
}
