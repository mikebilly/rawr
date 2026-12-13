package com.rawr.camera.integration

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import kotlin.math.abs
import kotlin.math.acos
import kotlin.math.min

/**
 * Pure part of [FramingChangeWatcher]: the rotation (degrees) between two unit quaternions [w, x, y, z].
 * q and -q are the same attitude, so the absolute dot product is used.
 */
internal fun attitudeChangeDeg(a: FloatArray, b: FloatArray): Float {
    val dot = abs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3])
    return Math.toDegrees(2.0 * acos(min(1f, dot).toDouble())).toFloat()
}

/**
 * Releases a tap-to-focus point once the camera has turned to a new framing, as stock cameras do:
 * [arm] at a tap records the phone's attitude (game rotation vector: gyro + accelerometer, no compass),
 * and [onFramingChanged] runs once (on the main thread, or the snapshot thread from [kept]) when the phone has turned more than
 * [thresholdDeg] from it in any direction (pan, tilt or roll). Small hand sway stays under it.
 * Off when the capture screen is in the background or the phone has no such sensor.
 */
class FramingChangeWatcher(
    private val context: Context,
    private val thresholdDeg: Float = 8f,
    private val onFramingChanged: () -> Unit
) {
    private var active = false
    private var armed = false
    private var armedAtNs = 0L
    private var reference: FloatArray? = null
    private var listener: SensorEventListener? = null
    private var sensorMissing = false

    @Synchronized
    fun setActive(on: Boolean) {
        active = on
        // Native drops the tap when the camera stops; a stale reference must not fire after resume.
        if (!on) {
            armed = false
            reference = null
        }
        updateListener()
    }

    /** A tap was accepted: the first settled attitude reading becomes the framing to hold. */
    @Synchronized
    fun arm() {
        armed = true
        armedAtNs = android.os.SystemClock.elapsedRealtimeNanos()
        reference = null
        updateListener()
    }

    /**
     * Native kept the tap past its dwell (called with every snapshot while it does). If the watcher is not
     * armed (it was paused, or a stale snapshot disarmed it), it re-arms from the current framing. Without a
     * rotation sensor nothing could ever release the tap (faces would stay blocked), so it is released here
     * instead: the tap then ends with its dwell. Any thread.
     */
    fun kept() {
        val release = synchronized(this) {
            if (!active) return
            if (!armed) {
                armed = true
                armedAtNs = android.os.SystemClock.elapsedRealtimeNanos()
                reference = null
                updateListener()
            }
            if (!sensorMissing) return
            armed = false
            reference = null
            true
        }
        if (release) onFramingChanged()
    }

    /** The tap is gone (cleared, mode change, lens switch): stop watching. */
    @Synchronized
    fun disarm() {
        if (!armed && listener == null) return
        armed = false
        reference = null
        updateListener()
    }

    private fun updateListener() {
        val manager = context.getSystemService(SensorManager::class.java)
        val want = active && armed
        if (!want || manager == null) {
            listener?.let { manager?.unregisterListener(it) }
            listener = null
            sensorMissing = want && manager == null
            return
        }
        if (listener != null) return
        val sensor = manager.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR)
        sensorMissing = sensor == null
        if (sensor == null) return
        val next = object : SensorEventListener {
            override fun onSensorChanged(event: SensorEvent) = onAttitude(event.timestamp, event.values)
            override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
        }
        // No handler: events arrive on the main thread, where the release is dispatched.
        if (manager.registerListener(next, sensor, SensorManager.SENSOR_DELAY_UI)) listener = next
        else sensorMissing = true
    }

    private fun onAttitude(timestampNs: Long, values: FloatArray) {
        val q = FloatArray(4)
        SensorManager.getQuaternionFromVector(q, values)
        val fire = synchronized(this) {
            if (!armed) return
            // A freshly started sensor can hand over a stale batched sample or an unsettled fusion
            // estimate first: take the reference only from readings made after the tap.
            if (!isSettledReading(timestampNs, armedAtNs)) return
            val ref = reference
            if (ref == null) {
                reference = q
                false
            } else if (attitudeChangeDeg(ref, q) > thresholdDeg) {
                armed = false
                reference = null
                updateListener()
                true
            } else {
                false
            }
        }
        if (fire) onFramingChanged()
    }
}

/** Sensor readings timestamped earlier than [SETTLE_NS] after the tap are not used as the reference. */
internal const val SETTLE_NS = 100_000_000L

internal fun isSettledReading(timestampNs: Long, armedAtNs: Long): Boolean = timestampNs >= armedAtNs + SETTLE_NS
