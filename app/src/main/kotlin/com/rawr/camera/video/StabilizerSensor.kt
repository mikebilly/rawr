package com.rawr.camera.video

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.os.Handler
import android.os.HandlerThread

/**
 * Feeds raw high-rate gyroscope (~400 Hz with HIGH_SAMPLING_RATE_SENSORS, 200 Hz fallback) and gravity samples on a
 * dedicated sensor thread into the native 3D quaternion (SO(3)) stabiliser (geometry/Stabilizer.h).
 *
 * All integration, critically damped pan-intent/pan-stop smoothing, complementary horizon levelling, and rolling-shutter
 * slice solving happen in C++ with zero JNI polling round-trips.
 */
internal class StabilizerSensor(context: Context) : SensorEventListener {
    private val manager = context.getSystemService(SensorManager::class.java)
    private val gyro = manager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
    private val gravity = manager?.getDefaultSensor(Sensor.TYPE_GRAVITY)

    @Volatile private var enabled = false
    private var listeningGyro = false
    private var listeningGravity = false
    private var sensorThread: HandlerThread? = null
    private var sensorHandler: Handler? = null

    private fun ensureHandler(): Handler {
        sensorHandler?.let { return it }
        val thread = HandlerThread("RawrStabilizerImu").apply { start() }
        sensorThread = thread
        return Handler(thread.looper).also { sensorHandler = it }
    }

    private fun registerHighRate(sensor: Sensor, preferredUs: Int, fallbackUs: Int, handler: Handler): Boolean {
        val m = manager ?: return false
        return try {
            m.registerListener(this, sensor, preferredUs, handler)
        } catch (_: SecurityException) {
            runCatching { m.registerListener(this, sensor, fallbackUs, handler) }.getOrDefault(false)
        }
    }

    @Synchronized
    fun configure(on: Boolean, smoothingSeconds: Float, levelHorizon: Boolean = false, zoom: Float = 1.0f) {
        val tau = smoothingSeconds.coerceAtLeast(0.1f)
        val want = on && gyro != null
        val wantHorizon = want && levelHorizon && gravity != null

        runCatching { NativeStabilizer.configure(tau, wantHorizon, zoom) }

        if (want && !listeningGyro) {
            val handler = ensureHandler()
            listeningGyro = registerHighRate(gyro!!, preferredUs = 2_500, fallbackUs = 5_000, handler = handler)
        } else if (!want && listeningGyro) {
            manager?.unregisterListener(this, gyro)
            listeningGyro = false
        }

        val active = want && listeningGyro
        if (wantHorizon && active && !listeningGravity) {
            val handler = ensureHandler()
            listeningGravity = registerHighRate(gravity!!, preferredUs = 10_000, fallbackUs = 10_000, handler = handler)
        } else if ((!wantHorizon || !active) && listeningGravity) {
            manager?.unregisterListener(this, gravity)
            listeningGravity = false
        }

        enabled = active
        runCatching { NativeStabilizer.setEnabled(active) }
        StabilizerState.setActive(active)

        if (!active && !listeningGravity) {
            sensorThread?.quitSafely()
            sensorThread = null
            sensorHandler = null
        }
    }

    @Synchronized
    fun close() {
        configure(false, 1.0f, false)
    }

    override fun onSensorChanged(event: SensorEvent) {
        if (!enabled || event.values.size < 3) return
        when (event.sensor.type) {
            Sensor.TYPE_GYROSCOPE -> {
                runCatching {
                    NativeStabilizer.pushGyro(event.timestamp, event.values[0], event.values[1], event.values[2])
                }
            }
            Sensor.TYPE_GRAVITY -> {
                runCatching {
                    NativeStabilizer.pushGravity(event.timestamp, event.values[0], event.values[1], event.values[2])
                }
            }
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit

    companion object {
        private const val PREFS = "rawr_17u"
        private const val KEY = "video_stabilisation"
        private const val KEY_HORIZON = "video_level_horizon"

        /** 0 Off, 1 Standard, 2 Strong. */
        fun mode(context: Context): Int =
            context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getInt(KEY, 0).coerceIn(0, 2)

        fun setMode(context: Context, mode: Int) {
            context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putInt(KEY, mode.coerceIn(0, 2)).apply()
        }

        fun levelHorizon(context: Context): Boolean =
            context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_HORIZON, false)

        fun setLevelHorizon(context: Context, on: Boolean) {
            context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
                .putBoolean(KEY_HORIZON, on).apply()
        }

        /** Adaptive SO(3) smoothing time constant: Standard (1.8 s) handles steady, walking, running & pans; Strong (2.4 s) is extra locked-in. */
        fun smoothingSeconds(mode: Int): Float = if (mode >= 2) 2.4f else 1.8f

        /** Extra crop zoom for margin room: Standard 1.10x (~293 px X / ~297 px Y at 4K60), Strong 1.14x (~355 px). */
        fun zoomFactor(mode: Int): Float = if (mode >= 2) 1.14f else 1.10f
    }
}
