package com.rawr.camera.video

import kotlin.test.Test
import kotlin.test.assertEquals

/** The same table as tests/native/aspect_crop_test.cpp: native and Kotlin must frame the same recording. */
class VideoAspectTest {
    private fun fit(w: Int, h: Int, n: Int, d: Int) =
        VideoCropRequest.aspectFit(VideoFrameSize(w, h), n, d).let { it.width to it.height }

    @Test
    fun aspectFitMatchesNative() {
        assertEquals(3840 to 1600, fit(3840, 2160, 239, 100))
        assertEquals(1920 to 960, fit(1920, 1080, 2, 1))
        assertEquals(1536 to 1080, fit(1920, 1080, 143, 100))
        assertEquals(4000 to 2240, fit(4000, 3000, 16, 9))
        assertEquals(1920 to 1080, fit(1920, 1080, 16, 9))
        assertEquals(1920 to 1080, fit(1920, 1080, 0, 0))
    }
}
