package com.rawr.camera.integration

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import androidx.compose.runtime.mutableStateOf

/**
 * Rawr 17U fork: the Xiaomi 17 Ultra Leitzphone's physical ring around the camera. It is an optical tracking sensor
 * (xiaomi.sensor.optical_tracking, type 33171136) that the system reads all the time and passes only to the stock
 * camera; its own sensor events can be read by any app, with no permission. Each event carries counters; the third
 * (values[2]) follows the ring's position, up one way and down the other, about 3000 counts a turn. Found and measured
 * for Tele Zoom (utalpt/x17u-telezoom, Ring.java, the fork author's own app); the same reading here.
 *
 * What the ring does in Rawr is chosen in Settings > Viewfinder & controls > Focus ring (only on phones that have the
 * sensor); Rawr reads it while its viewfinder is in front.
 */
object LeitzRing {
    const val SENSOR_TYPE = 33171136

    enum class Use(val label: String) {
        Zoom("Zoom like the stock camera"), Focus("Manual focus"), Ev("EV"), Shutter("Shutter"), Iso("ISO"),
        TeleZoom("Tele zoom"), Off("Nothing")
    }

    enum class Speed(val label: String, val scale: Float) { Fine("Fine", 2f), Normal("Normal", 1f), Fast("Fast", .5f) }

    private const val PREFS = "rawr_leitz_ring"
    private val useState = mutableStateOf(Use.Zoom)
    private val speedState = mutableStateOf(Speed.Normal)
    private val reverseState = mutableStateOf(true)

    val use: Use get() = useState.value
    val speed: Speed get() = speedState.value
    val reverse: Boolean get() = reverseState.value

    fun load(context: Context) {
        val p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        useState.value = Use.entries.firstOrNull { it.name == p.getString("use", null) } ?: Use.Zoom
        speedState.value = Speed.entries.firstOrNull { it.name == p.getString("speed", null) } ?: Speed.Normal
        reverseState.value = p.getBoolean("reverse", true)  // Rawr 17U fork: on by default (Paulo)
    }

    private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
    fun setUse(context: Context, v: Use) { useState.value = v; prefs(context).edit().putString("use", v.name).apply() }
    fun setSpeed(context: Context, v: Speed) { speedState.value = v; prefs(context).edit().putString("speed", v.name).apply() }
    fun setReverse(context: Context, on: Boolean) { reverseState.value = on; prefs(context).edit().putBoolean("reverse", on).apply() }

    /** The ring's sensor (the non-wake-up one when both are listed), or null: not a Leitzphone. */
    fun sensor(context: Context): Sensor? {
        val manager = context.getSystemService(Context.SENSOR_SERVICE) as? SensorManager ?: return null
        var wake: Sensor? = null
        for (s in manager.getSensorList(Sensor.TYPE_ALL)) {
            if (s.type != SENSOR_TYPE && !s.name.uppercase().contains("OPTICALTRACKING")) continue
            if (!s.isWakeUpSensor) return s
            wake = s
        }
        return wake
    }

    fun available(context: Context): Boolean = sensor(context) != null

    /** Turns of the ring, as counts (reverse applied); one turn is about [COUNTS_PER_TURN]. */
    fun interface Turn { fun counts(delta: Float) }

    const val COUNTS_PER_TURN = 3000f

    fun listen(context: Context, out: Turn): SensorEventListener? {
        val s = sensor(context) ?: return null
        val sign = if (reverse) -1f else 1f
        val listener = object : SensorEventListener {
            var last = Float.NaN
            override fun onSensorChanged(e: SensorEvent) {
                if (e.values.size <= 2) return
                val v = e.values[2]
                if (last.isNaN()) { last = v; return }
                val d = v - last
                last = v
                if (kotlin.math.abs(d) > 4000f || d == 0f) return  // a counter reset or wrap: skipped
                out.counts(d * sign)
            }
            override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
        }
        val manager = context.getSystemService(Context.SENSOR_SERVICE) as SensorManager
        return if (manager.registerListener(listener, s, SensorManager.SENSOR_DELAY_GAME)) listener else null
    }

    fun stop(context: Context, listener: SensorEventListener?) {
        if (listener == null) return
        runCatching { (context.getSystemService(Context.SENSOR_SERVICE) as SensorManager).unregisterListener(listener) }
    }
}
