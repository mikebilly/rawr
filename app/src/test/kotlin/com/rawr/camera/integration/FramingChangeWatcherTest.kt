package com.rawr.camera.integration

import kotlin.math.cos
import kotlin.math.sin
import kotlin.test.*

class FramingChangeWatcherTest {
    /** Unit quaternion [w, x, y, z] for a turn of [deg] about the y axis (a pan). */
    private fun pan(deg: Double): FloatArray {
        val half = Math.toRadians(deg) / 2.0
        return floatArrayOf(cos(half).toFloat(), 0f, sin(half).toFloat(), 0f)
    }

    @Test fun sameAttitudeIsZero() {
        assertEquals(0f, attitudeChangeDeg(pan(30.0), pan(30.0)), 0.05f)
    }

    @Test fun measuresThePanBetweenTwoAttitudes() {
        assertEquals(10f, attitudeChangeDeg(pan(5.0), pan(15.0)), 0.05f)
        assertEquals(8f, attitudeChangeDeg(pan(0.0), pan(-8.0)), 0.05f)
    }

    @Test fun negatedQuaternionIsTheSameAttitude() {
        val q = pan(20.0)
        val negated = FloatArray(4) { -q[it] }
        assertEquals(0f, attitudeChangeDeg(q, negated), 0.05f)
    }

    @Test fun roundingAboveOneDoesNotProduceNaN() {
        val q = floatArrayOf(1.0000001f, 0f, 0f, 0f)
        assertEquals(0f, attitudeChangeDeg(q, q), 0.05f)
    }

    @Test
    fun readingsFromBeforeTheTapSettledAreNotTheReference() {
        val armed = 5_000_000_000L
        assertFalse(isSettledReading(armed - 1, armed))
        assertFalse(isSettledReading(armed + SETTLE_NS - 1, armed))
        assertTrue(isSettledReading(armed + SETTLE_NS, armed))
    }
}
