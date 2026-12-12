package com.rawr.camera.night

import android.content.Context
import android.content.SharedPreferences
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

// Rawr 17U fork: from apos-fandango's rawr-xiaomi14u (Night, Dec 4-5).

/**
 * Night mode settings (kept across launches): the plan (Auto / Low light / Astro) and the TIME (Auto or
 * 30 s - 6 min). The two buttons right of and left of the shutter cycle them, like Burst's FPS / PRE.
 */
object NightSettings {
    private var prefs: SharedPreferences? = null
    private val modeFlow = MutableStateFlow(false)
    /** Rawr 17U fork: NIGHT is the mode on screen (Photo underneath); not kept across launches. */
    val modeOn: StateFlow<Boolean> = modeFlow.asStateFlow()
    fun setMode(on: Boolean) { modeFlow.value = on }
    private val maxShutterFlow = MutableStateFlow(Double.MAX_VALUE)
    /** Rawr 17U fork: the longest shutter the lens in use takes (seconds), for the plan (NightPlanner.plan). */
    val maxShutterS: StateFlow<Double> = maxShutterFlow.asStateFlow()
    fun setMaxShutter(s: Double) { if (s > 0.0 && maxShutterFlow.value != s) maxShutterFlow.value = s }
    private val maxIsoFlow = MutableStateFlow(0)
    /** Rawr 17U fork: the lens's highest ISO now (for [meterAtLimit] in the panel's plan). */
    val maxIso: StateFlow<Int> = maxIsoFlow.asStateFlow()
    fun setMaxIso(iso: Int) { if (iso > 0 && maxIsoFlow.value != iso) maxIsoFlow.value = iso }

    /** The viewfinder's AE at its limit: within 1/3 stop of the highest ISO, at 1/20 s or longer. */
    fun meterAtLimit(shutterS: Double, iso: Int, maxIso: Int?): Boolean =
        maxIso != null && maxIso > 0 && iso >= maxIso * 0.79 && shutterS >= 0.05
    private val planFlow = MutableStateFlow(NightPlan.Auto)
    private val timeFlow = MutableStateFlow(0)
    val plan: StateFlow<NightPlan> = planFlow.asStateFlow()
    /** Seconds; 0 = Auto (Astro 4 min, Low light 8 frames). */
    val timeS: StateFlow<Int> = timeFlow.asStateFlow()

    fun init(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_night", Context.MODE_PRIVATE)
        prefs = p
        planFlow.value = p.getString("plan", null)?.let { n -> NightPlan.entries.firstOrNull { it.name == n } } ?: NightPlan.Auto
        timeFlow.value = p.getInt("time", 0).takeIf { it in NightPlanner.TIMES } ?: 0
    }

    fun cyclePlan() {
        val next = NightPlan.entries[(planFlow.value.ordinal + 1) % NightPlan.entries.size]
        planFlow.value = next
        prefs?.edit()?.putString("plan", next.name)?.apply()
    }

    fun cycleTime() {
        val t = NightPlanner.TIMES
        val next = t[(t.indexOf(timeFlow.value).coerceAtLeast(0) + 1) % t.size]
        timeFlow.value = next
        prefs?.edit()?.putInt("time", next)?.apply()
    }

    /** "AUTO", "30 S", "4 MIN" as on the TIME button. */
    fun timeLabel(s: Int): String = when {
        s <= 0 -> "AUTO"
        s < 60 -> "$s S"
        s % 60 == 0 -> "${s / 60} MIN"
        else -> "${s / 60}:${(s % 60).toString().padStart(2, '0')}"
    }
}

/**
 * Night: the run in progress. The controller arms it at the press with the planned shot; the still
 * capture takes [takeFrames] once (a merge of that many frames, merge on whatever the setting) and calls [acquired]
 * when the frames are in, and the controller then puts the exposure back.
 */
object NightRun {
    data class Run(val shot: NightShot, val startedAtMs: Long, val acquired: Boolean = false,
                   /** Stop pressed: the frames in are merged. */
                   val stopping: Boolean = false,
                   /** Keep the Night exposure this long after [acquired] (a single-frame fallback still to take). */
                   val holdMs: Long = 0L)

    private val runFlow = MutableStateFlow<Run?>(null)
    val run: StateFlow<Run?> = runFlow.asStateFlow()
    @Volatile private var pendingFrames: Int? = null

    fun arm(shot: NightShot, nowMs: Long) {
        pendingFrames = shot.frames
        runFlow.value = Run(shot, nowMs)
    }

    /** The frame count for the next still, once; null when no Night run is armed. */
    fun takeFrames(): Int? = pendingFrames.also { pendingFrames = null }

    /** The frames are in; [single]: none came, so the press falls back to one frame at the Night exposure. */
    fun acquired(single: Boolean = false) {
        runFlow.value = runFlow.value?.let { r ->
            r.copy(acquired = true, holdMs = if (single) (r.shot.frameShutterS * 1000).toLong() + 2_000L else 0L)
        }
    }

    fun stopping() {
        runFlow.value = runFlow.value?.copy(stopping = true)
    }

    fun clear() {
        pendingFrames = null
        runFlow.value = null
    }
}

/**
 * Night: the gyro as the Night screen last read it: [steady] (the STEADY tag, or "TRIPOD NEEDED") and
 * [shakeRadS] (smoothed rotation rate, logged with the plan).
 */
object NightMotion {
    data class Reading(val steady: Boolean = false, val shakeRadS: Double? = null)

    private val flow = MutableStateFlow(Reading())
    val reading: StateFlow<Reading> = flow.asStateFlow()
    fun update(r: Reading) { flow.value = r }
}

/**
 * Rawr 17U fork: what the shutter (screen or key) does in NIGHT: take the planned shot, or stop a run going (the frames
 * in are merged).
 */
object NightControl {
    fun pressAction(): com.rawr.camera.architecture.CaptureAction =
        if (NightRun.run.value != null) com.rawr.camera.architecture.StopNight
        else com.rawr.camera.architecture.StartNight(NightSettings.plan.value, NightSettings.timeS.value)
}
