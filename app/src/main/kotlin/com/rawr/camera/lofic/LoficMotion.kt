package com.rawr.camera.lofic

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import kotlin.math.sqrt

/**
 * Rawr 17U fork, LOFIC exposure (phase 3): how much the phone is turning, from the gyroscope, while the "1x LOFIC"
 * lens is on screen. LoficSaver uses it for the longest shutter a photo may take: long when the phone is still (on a
 * table, a tripod, a steady hand), no longer than the camera's own when it is being moved.
 *
 * Keeps the last half second of the turn rate: pitch and yaw move the whole picture, roll moves its edges (about
 * 0.6 of the same turn at the picture's corners for this lens), so the rate is the vector (x, y, 0.6 z).
 * It is told apart in two: the steady part (the mean over the window: a pan, a walk) and the shake around it. The
 * lens stabiliser takes most of the shake out, but it cannot follow a steady turn (30 Nov: a slow 3 deg/s pan at
 * 1/18 s came out blurred, while 1/12 s in a steady hand and 1/8 s resting were sharp).
 */
internal object LoficMotion : SensorEventListener {
    private const val WINDOW_NS = 500_000_000L
    private const val STALE_NS = 200_000_000L
    private const val MIN_SAMPLES = 20
    private const val ROLL_SHARE = 0.6f
    private const val SIZE = 512

    private val stampNs = LongArray(SIZE)
    private val rate = Array(3) { FloatArray(SIZE) }
    private var head = 0
    private var count = 0
    private var lastArrivalNs = 0L
    private var manager: SensorManager? = null
    private var listening = false

    /** Called about once a second while the camera screen is resumed. */
    @Synchronized
    fun setActive(context: Context, on: Boolean) {
        if (on == listening) return
        if (on) {
            val m = context.applicationContext.getSystemService(SensorManager::class.java) ?: return
            val gyro = m.getDefaultSensor(Sensor.TYPE_GYROSCOPE) ?: return
            count = 0
            head = 0
            lastArrivalNs = 0L
            manager = m
            listening = m.registerListener(this, gyro, 5_000)
        } else {
            manager?.unregisterListener(this)
            manager = null
            listening = false
            count = 0
        }
    }

    /** Steady turn and shake around it over the last half second, as [Turn] (rad/s); null without gyroscope data. */
    @Synchronized
    fun turn(): Turn? {
        if (!listening || count < MIN_SAMPLES || System.nanoTime() - lastArrivalNs > STALE_NS) return null
        val newest = stampNs[(head + SIZE - 1) % SIZE]
        val sum = DoubleArray(3)
        var sumSquares = 0.0
        var n = 0
        for (i in 1..count) {
            val at = (head + SIZE - i) % SIZE
            if (newest - stampNs[at] > WINDOW_NS) break
            for (c in 0..2) {
                val v = rate[c][at].toDouble()
                sum[c] += v
                sumSquares += v * v
            }
            n++
        }
        if (n < MIN_SAMPLES) return null
        val steady2 = (sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]) / (n.toDouble() * n)
        return Turn(sqrt(steady2), sqrt(maxOf(0.0, sumSquares / n - steady2)))
    }

    /**
     * How far the phone turned between two moments (rad): the extent of the path the integrated turn rate drew, the
     * blur that turn leaves in a frame exposed over that time. The moments are on the sensor clock, the camera
     * frames' own (as the video stabiliser relies on). Null when the gyroscope does not cover the whole span.
     */
    @Synchronized
    fun swing(fromNs: Long, toNs: Long): Double? {
        if (!listening || count < 3 || toNs <= fromNs) return null
        val edge = 12_000_000L
        val oldest = stampNs[(head + SIZE - count) % SIZE]
        val newest = stampNs[(head + SIZE - 1) % SIZE]
        if (oldest > fromNs + edge || newest < toNs - edge) return null
        val angle = DoubleArray(3)
        val low = DoubleArray(3)
        val high = DoubleArray(3)
        var previous = 0L
        var used = 0
        for (i in count downTo 1) {  // oldest first
            val at = (head + SIZE - i) % SIZE
            val stamp = stampNs[at]
            if (stamp < fromNs) continue
            if (stamp > toNs) break
            if (previous != 0L) {
                val dt = (stamp - previous) * 1e-9
                for (c in 0..2) {
                    angle[c] += rate[c][at] * dt
                    if (angle[c] < low[c]) low[c] = angle[c]
                    if (angle[c] > high[c]) high[c] = angle[c]
                }
            }
            previous = stamp
            used++
        }
        if (used < 2) return null
        var extent2 = 0.0
        for (c in 0..2) extent2 += (high[c] - low[c]) * (high[c] - low[c])
        return sqrt(extent2)
    }

    /** [steady]: the mean turn rate; [shake]: the RMS of what is left around it. */
    data class Turn(val steady: Double, val shake: Double)

    @Synchronized
    override fun onSensorChanged(event: SensorEvent) {
        if (event.sensor.type != Sensor.TYPE_GYROSCOPE) return
        stampNs[head] = event.timestamp
        rate[0][head] = event.values[0]
        rate[1][head] = event.values[1]
        rate[2][head] = event.values[2] * ROLL_SHARE
        head = (head + 1) % SIZE
        if (count < SIZE) count++
        lastArrivalNs = System.nanoTime()
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
}
