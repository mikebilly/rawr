package com.rawr.camera.ui

import kotlin.test.Test
import kotlin.test.assertEquals
import com.rawr.camera.ui.drawers.SliderHaptic
import com.rawr.camera.ui.drawers.SliderHapticGate

class SliderHapticGateTest {
    // The threshold slider: 0.5..2.0 in 0.05 steps, default 1.0.
    private fun threshold(start: Float = 1f) = SliderHapticGate(.5f..2f, steps = 29, default = 1f, last = start)

    @Test fun smallMovesStaySilentAndALongerRunTicksOnce() {
        val gate = threshold()
        assertEquals(SliderHaptic.None, gate.onChange(1.05f))
        assertEquals(SliderHaptic.None, gate.onChange(1.15f))
        assertEquals(SliderHaptic.Tick, gate.onChange(1.25f))
        assertEquals(SliderHaptic.None, gate.onChange(1.3f))
    }

    @Test fun endsAndTheDefaultGetAFirmerDetent() {
        val gate = threshold(start = 1.3f)
        assertEquals(SliderHaptic.Detent, gate.onChange(1f))
        assertEquals(SliderHaptic.None, gate.onChange(1f))
        assertEquals(SliderHaptic.Detent, gate.onChange(.5f))
        assertEquals(SliderHaptic.None, gate.onChange(.5f))
        assertEquals(SliderHaptic.Detent, gate.onChange(2f))
    }

    @Test fun wigglingAroundTheDefaultStaysSilentButComingBackFromFarDetentsAgain() {
        val gate = threshold(start = 1.5f)
        assertEquals(SliderHaptic.Detent, gate.onChange(1f))
        assertEquals(SliderHaptic.None, gate.onChange(.95f))
        assertEquals(SliderHaptic.None, gate.onChange(1f))
        assertEquals(SliderHaptic.Tick, gate.onChange(1.3f))
        assertEquals(SliderHaptic.Detent, gate.onChange(1f))
    }

    @Test fun compressionTicksEveryTwentyFiveUnits() {
        val gate = SliderHapticGate(0f..300f, steps = 59, default = 45f, last = 45f)
        assertEquals(SliderHaptic.None, gate.onChange(60f))
        assertEquals(SliderHaptic.None, gate.onChange(65f))
        assertEquals(SliderHaptic.Tick, gate.onChange(70f))
        assertEquals(SliderHaptic.Detent, gate.onChange(0f))
    }
}
