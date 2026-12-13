package com.rawr.camera.settings.model

import org.junit.Assert.assertEquals
import org.junit.Test

class RawrShutterLimitTest {
    @Test fun positionZeroIsAutoAndTheRestRunFastToSlow() {
        assertEquals(0L, RawrShutterLimit.nsAt(0))
        assertEquals("Auto", RawrShutterLimit.label(0))
        assertEquals("1/125", RawrShutterLimit.label(1))
        assertEquals("1/5", RawrShutterLimit.label(RawrShutterLimit.MAX_POSITION))
        val ns = (1..RawrShutterLimit.MAX_POSITION).map(RawrShutterLimit::nsAt)
        assertEquals(ns.sorted(), ns)
        assertEquals(121, RawrShutterLimit.MAX_POSITION)
        // Every whole denominator is reachable, so 1/17 and 1/6 can be asked for exactly.
        for (d in 5..125) assertEquals("1/$d", RawrShutterLimit.label(RawrShutterLimit.positionOfDenominator(d)!!))
        assertEquals(58_823_529L, RawrShutterLimit.nsAt(RawrShutterLimit.positionOfDenominator(17)!!))
        assertEquals(166_666_667L, RawrShutterLimit.nsAt(RawrShutterLimit.positionOfDenominator(6)!!))
        assertEquals(null, RawrShutterLimit.positionOfDenominator(4))
        assertEquals(null, RawrShutterLimit.positionOfDenominator(126))
        for (p in 0..RawrShutterLimit.MAX_POSITION) assertEquals(p, RawrShutterLimit.positionOf(RawrShutterLimit.nsAt(p)))
    }

    @Test fun savedChoicesFromOlderBuildsKeepTheirShutter() {
        for ((name, label) in mapOf("S125" to "1/125", "S60" to "1/60", "S30" to "1/30", "S15" to "1/15", "S8" to "1/8", "S5" to "1/5", "S4" to "1/5")) {
            val ns = RawrShutterLimit.fromLegacyName(name)!!
            assertEquals(label, RawrShutterLimit.label(RawrShutterLimit.positionOf(ns)))
        }
        assertEquals(0L, RawrShutterLimit.fromLegacyName("Auto"))
        assertEquals(null, RawrShutterLimit.fromLegacyName(null))
        // The old enum sent exactly these nanoseconds to native.
        assertEquals(66_666_667L, RawrShutterLimit.fromLegacyName("S15"))
        assertEquals(33_333_333L, RawrShutterLimit.fromLegacyName("S30"))
    }
}
