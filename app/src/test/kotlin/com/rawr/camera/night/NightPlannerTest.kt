package com.rawr.camera.night

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class NightPlannerTest {
    @Test fun npfForTheOneX() {
        assertEquals(17.6, NightPlanner.ASTRO_NPF_S, 0.1)
    }

    @Test fun darkSkyIsAstroWithFifteenSecondFrames() {
        // Viewfinder at its 1/5 s cap and ISO 6400: EV100 about -3.
        val shot = NightPlanner.plan(NightPlan.Auto, 0, 1.63, 0.2, 6400)
        assertEquals(NightPlan.Astro, shot.plan)
        assertEquals(15.0, shot.frameShutterS, 0.0)
        assertEquals(16, shot.frames)  // 4 min
        assertTrue(shot.iso in 800..3200)
    }

    @Test fun cityNightIsLowLightAtLowIso() {
        // 1/10 s at ISO 800: EV100 about +2.
        val shot = NightPlanner.plan(NightPlan.Auto, 0, 1.63, 0.1, 800)
        assertEquals(NightPlan.LowLight, shot.plan)
        assertTrue(shot.iso <= 100)
        // Rawr 17U fork: NIGHT adds ~0.7 EV here (half the Natural night key): 132 / 2 s → ISO 64.
        assertEquals(2.0, shot.frameShutterS, 0.0)
        assertEquals(NightPlanner.LOW_LIGHT_AUTO_FRAMES, shot.frames)
    }

    @Test fun timeChoiceSetsTheFrameCountWithinLimits() {
        val six = NightPlanner.plan(NightPlan.Astro, 360, 1.63, 0.2, 6400)
        assertEquals(24, six.frames)
        val short = NightPlanner.plan(NightPlan.Astro, 30, 1.63, 0.2, 6400)
        assertEquals(NightPlanner.MIN_FRAMES, short.frames)
    }

    @Test fun labels() {
        assertEquals("15\"", NightPlanner.shutterLabel(15.0))
        assertEquals("1/4", NightPlanner.shutterLabel(0.25))
        assertEquals("4:00", NightPlanner.durationLabel(240.0))
    }

    @Test fun readoutLabelsParse() {
        assertEquals(1.0 / 30, NightPlanner.parseShutterLabel("1/30")!!, 1e-9)
        assertEquals(1.0 / 33000, NightPlanner.parseShutterLabel("1/33k")!!, 1e-12)
        assertEquals(0.8, NightPlanner.parseShutterLabel("0.8s")!!, 1e-9)
        assertEquals(15.0, NightPlanner.parseShutterLabel("15s")!!, 1e-9)
        assertEquals(null, NightPlanner.parseShutterLabel("180°"))
    }

    @Test fun shortTotalsReadInSeconds() {
        assertEquals("1.7 s", NightPlanner.durationLabel(1.7))
    }

    @Test fun aLensCappedAtOneSecondKeepsTheFramesWithinIt() {
        // Rawr 17U fork: the 17U's 1x advertises 1 s; 1/16 s at ISO 12750 (~800 at 1 s) plus NIGHT's 0.85 EV.
        val shot = NightPlanner.plan(NightPlan.LowLight, 30, 1.67, 0.0607, 12750, maxShutterS = 1.0)
        assertTrue(shot.frameShutterS <= 1.0)
        assertTrue(shot.iso in 1000..1600)
        val astro = NightPlanner.plan(NightPlan.Astro, 60, 1.67, 0.2, 6400, maxShutterS = 1.0)
        assertTrue(astro.frameShutterS <= 1.0)
        assertTrue(astro.iso <= 6400)
    }

    @Test fun brightenFollowsTheSceneAndTheMeterLimit() {
        assertEquals(0.0, NightPlanner.brightenEv(8.0, false), 1e-9)  // day: nothing added
        assertEquals(0.85, NightPlanner.brightenEv(-1.0, false), 1e-9)  // night: half of -1.7 back
        assertEquals(2.85, NightPlanner.brightenEv(-1.0, true), 1e-9)  // the meter at its limit: +2 EV
    }
}
