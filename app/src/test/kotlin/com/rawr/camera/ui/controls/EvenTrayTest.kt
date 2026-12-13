package com.rawr.camera.ui.controls

import androidx.compose.ui.unit.dp
import com.rawr.camera.model.ControlArrangement
import com.rawr.camera.model.ExposureStyle
import org.junit.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

class EvenTrayTest {
    private val heights = listOf(40, 38, 92, 48)
    private val tops = listOf(13, 4, 3, 17)
    private val bottoms = listOf(13, 4, 3, 17)

    /** The air between what neighbouring blocks draw, from the top of the tray to the first block and on down. */
    private fun visibleGaps(ys: List<Int>): List<Int> {
        var previousBottom = 0
        return ys.indices.map { i ->
            val gap = ys[i] + tops[i] - previousBottom
            previousBottom = ys[i] + heights[i] - bottoms[i]
            gap
        }
    }

    @Test fun everyVisibleGapIsTheSameWhateverTheInsets() {
        for (available in listOf(225, 230, 260, 330)) {
            val placement = placeTrayBlocks(heights, tops, bottoms, available)
            val gaps = visibleGaps(placement.ys)
            assertTrue(gaps.max() - gaps.min() <= 1, "gaps $gaps at $available")
            // The last block's box sits on the bottom edge.
            assertEquals(available, placement.ys.last() + heights.last())
        }
    }

    @Test fun theSpareHeightIsSharedEquallyAmongAllTheGaps() {
        val small = placeTrayBlocks(heights, tops, bottoms, 230).gap
        val large = placeTrayBlocks(heights, tops, bottoms, 270).gap
        assertEquals(10f, large - small, .01f)
    }

    @Test fun theLeastHeightLeavesExactlyTheMinimumGap() {
        val dp = { v: Int -> v.dp }
        val insets = tops.indices.map { TrayInsets(tops[it].dp, bottoms[it].dp) }
        val least = trayMinHeight(heights.map(dp), insets, 16.dp)
        val placement = placeTrayBlocks(heights, tops, bottoms, least.value.toInt())
        assertEquals(16f, placement.gap, .5f)
    }

    @Test fun anEmptyTrayPlacesNothing() {
        assertTrue(placeTrayBlocks(emptyList(), emptyList(), emptyList(), 100).ys.isEmpty())
    }

    @Test fun theTrayNeedsLessHeightWithoutTheExposureRow() {
        val sliders = ControlArrangement.Default
        val onViewfinder = sliders.copy(controlsOnViewfinder = true)
        val off = sliders.withExposureStyle(ExposureStyle.Off)
        assertTrue(controlTrayHeight(onViewfinder) < controlTrayHeight(sliders))
        assertEquals(controlTrayHeight(onViewfinder), controlTrayHeight(off))
        // Sliders and scrubbers take the same room, so switching between them moves nothing.
        assertEquals(controlTrayHeight(sliders), controlTrayHeight(sliders.withExposureStyle(ExposureStyle.Scrubbers)))
    }
}
