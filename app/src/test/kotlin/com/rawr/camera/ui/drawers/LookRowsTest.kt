package com.rawr.camera.ui.drawers

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.test.SemanticsNodeInteraction
import androidx.compose.ui.test.assertIsDisplayed
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.test.onNodeWithTag
import androidx.compose.ui.test.performClick
import androidx.compose.ui.test.performTouchInput
import androidx.compose.ui.test.swipeLeft
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.FilmSimQuickDiscrete
import com.rawr.camera.model.FilmSimQuickParam
import com.rawr.camera.model.FilmSimQuickSection
import com.rawr.camera.model.FilmSimQuickState
import com.rawr.camera.model.FilmSimQuickSubsection
import com.rawr.camera.model.FilmStripItem
import com.rawr.camera.registerComposeTestActivity
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureTheme
import org.junit.Rule
import org.junit.Test
import org.junit.runner.RunWith
import org.robolectric.RobolectricTestRunner
import org.robolectric.annotation.Config
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/** A deep look (film: sections, subsections, controls, option lists) as stacked rows, like the old strip. */
@RunWith(RobolectricTestRunner::class)
@Config(sdk = [34], qualifiers = "w384dp-h800dp")
class LookRowsTest {
    init { registerComposeTestActivity() }

    @get:Rule val compose = createComposeRule()

    private fun param(key: String) = FilmSimQuickParam(
        key = key, shortLabel = key.uppercase(), value = 0f, defaultValue = 0f, minimum = -1f, maximum = 1f,
        step = .1f, decimals = 1, displayValue = "0.0", isDefault = true
    )

    private var stock = 0

    private fun source() = LookSource(
        title = "Film",
        choices = listOf("Portra", "Velvia", "Tri-X").mapIndexed { i, name -> LookChoice("p$i", name, i == 0) {} },
        quick = FilmSimQuickState(
            activePresetName = "Portra", selectedPresetId = "p0", modified = false,
            sections = listOf(
                FilmSimQuickSection(
                    "film", "Film", listOf(
                        FilmSimQuickSubsection("stock", "Stock", listOf(FilmStripItem.Discrete("stock"), FilmStripItem.Numeric("push"))),
                        FilmSimQuickSubsection("tone", "Tone", listOf(FilmStripItem.Numeric("toe")))
                    )
                ),
                FilmSimQuickSection("grain", "Grain", listOf(FilmSimQuickSubsection("grain", "Grain", listOf(FilmStripItem.Numeric("amount")))))
            ),
            params = listOf("push", "toe", "amount").associateWith(::param),
            discretes = mapOf("stock" to FilmSimQuickDiscrete("stock", "STOCK", ('A'..'N').map { "Kodak Portra 400 Natural Grade Scan Variant Number $it" }, stock))
        ),
        message = null, enabled = true,
        scrub = { _, _ -> }, reset = {}, scrubDiscrete = { _, index -> stock = index }, setFlag = { _, _ -> }, finished = {}
    )

    private fun tag(id: String): SemanticsNodeInteraction = compose.onNodeWithTag(CaptureTestTags.panelItem(id))

    @Test fun everyLevelIsItsOwnRowAndAnOptionListTakesTheControlRow() {
        compose.setContent {
            CaptureTheme {
                // About the room the bottom drawer's page has: tabs and cells must all fit without scrolling.
                Box(Modifier.fillMaxWidth().height(160.dp)) {
                    LookParamsBlock(source(), overPreview = false, tagPrefix = "look_", bottomUp = false, cellWidth = 112.dp, tabHeight = 30.dp)
                }
            }
        }
        // Section, subsection and controls are all there at once, nothing nested or scrolled away.
        tag("look_section_film").assertIsDisplayed()
        tag("look_section_grain").assertIsDisplayed()
        tag("look_subsection_stock").assertIsDisplayed()
        tag("look_subsection_tone").assertIsDisplayed()
        tag("look_choice_stock").assertIsDisplayed()
        assertEquals(52f, tag("look_param_push").fetchSemanticsNode().boundsInRoot.height / compose.density.density, 1f)
        // A subsection swaps the controls, a section swaps the subsections.
        tag("look_subsection_tone").performClick()
        tag("look_param_toe").assertIsDisplayed()
        tag("look_subsection_stock").performClick()
        // The stock's options take the controls' row until back.
        tag("look_choice_stock").performClick()
        tag("look_option_stock_3").assertIsDisplayed()
        tag("look_param_push").assertDoesNotExist()
        tag("look_option_stock_2").performClick()
        assertEquals(2, stock)
        tag("look_option_back").performClick()
        tag("look_param_push").assertIsDisplayed()
        tag("look_section_grain").performClick()
        tag("look_param_amount").assertIsDisplayed()
        tag("look_subsection_stock").assertDoesNotExist()
    }

    @Test fun theStripGrowsUpwardFromItsLooksRowAndTheDrawerReadsTopDown() {
        var bottomUp by androidx.compose.runtime.mutableStateOf(true)
        compose.setContent {
            CaptureTheme {
                Box(Modifier.fillMaxWidth().height(300.dp)) {
                    LookParamsBlock(source(), overPreview = false, tagPrefix = "look_", bottomUp = bottomUp, cellWidth = 112.dp, tabHeight = 30.dp)
                }
            }
        }
        fun y(id: String) = tag(id).fetchSemanticsNode().boundsInRoot.top
        // Sections nearest the thumb, then subsections, the controls on top.
        assertTrue(y("look_param_push") < y("look_subsection_stock"))
        assertTrue(y("look_subsection_stock") < y("look_section_film"))
        bottomUp = false
        compose.waitForIdle()
        assertTrue(y("look_section_film") < y("look_subsection_stock"))
        assertTrue(y("look_subsection_stock") < y("look_param_push"))
    }

    @Test fun theStripIsCompactAndParkedByTheRightThumb() {
        compose.setContent {
            CaptureTheme {
                Box(Modifier.fillMaxWidth().height(300.dp)) {
                    LookParamsBlock(
                        source(), overPreview = true, tagPrefix = "look_strip_", bottomUp = true,
                        cellWidth = 68.dp, tabHeight = 28.dp, compact = true
                    )
                }
            }
        }
        val cell = tag("look_param_push").fetchSemanticsNode()
        assertEquals(36f, cell.boundsInRoot.height / compose.density.density, 1f)
        // The first cell starts in the right half, with the next one peeking in at the edge.
        assertTrue(cell.positionInRoot.x > 384f / 2, "first cell at ${cell.positionInRoot.x}")
        assertTrue(tag("look_strip_section_film").fetchSemanticsNode().positionInRoot.x > 384f / 2)
        // Rows read as text: 28 + 24 + 36 dp, well under the card version.
        val top = cell.boundsInRoot.top
        val bottom = tag("look_strip_section_film").fetchSemanticsNode().boundsInRoot.bottom
        assertTrue((bottom - top) / compose.density.density <= 100f, "block is ${(bottom - top) / compose.density.density} dp tall")
    }

    @Test fun backStaysAtTheLeftWhileTheOptionsScroll() {
        compose.setContent {
            CaptureTheme {
                Box(Modifier.fillMaxWidth().height(200.dp)) {
                    LookParamsBlock(source(), overPreview = false, tagPrefix = "look_", bottomUp = false, cellWidth = 112.dp, tabHeight = 34.dp)
                }
            }
        }
        tag("look_choice_stock").performClick()
        compose.waitForIdle()
        val back = tag("look_option_back").fetchSemanticsNode().positionInRoot.x
        // Fourteen long options are far wider than the phone, so the row scrolls.
        val optionBefore = tag("look_option_stock_0").fetchSemanticsNode().positionInRoot.x
        tag("look_option_stock_0").performTouchInput { swipeLeft(startX = centerX, endX = centerX - 40f, durationMillis = 150) }
        compose.waitForIdle()
        tag("look_option_back").assertIsDisplayed()
        val optionAfter = tag("look_option_stock_0").fetchSemanticsNode().positionInRoot.x
        assertTrue(optionAfter < optionBefore - 15f, "the options did not scroll: $optionBefore -> $optionAfter")
        assertEquals(back, tag("look_option_back").fetchSemanticsNode().positionInRoot.x, 0.5f)
        tag("look_option_back").performClick()
        tag("look_param_push").assertIsDisplayed()
    }

    @Test fun anOptionListOpensWithTheCurrentOptionFirst() {
        stock = 5
        compose.setContent {
            CaptureTheme {
                Box(Modifier.fillMaxWidth().height(200.dp)) {
                    LookParamsBlock(source(), overPreview = false, tagPrefix = "look_", bottomUp = false, cellWidth = 112.dp, tabHeight = 34.dp)
                }
            }
        }
        tag("look_choice_stock").performClick()
        compose.waitForIdle()
        // Stock F (index 5) is the first option in view, right after Back.
        val back = tag("look_option_back").fetchSemanticsNode().boundsInRoot
        val current = tag("look_option_stock_5").fetchSemanticsNode().positionInRoot.x
        assertTrue(current < back.right + 24f, "current option at $current, Back ends at ${back.right}")
    }

    @Test fun overThePictureBackIsBareTextAtTheRightThumb() {
        compose.setContent {
            CaptureTheme {
                Box(Modifier.fillMaxWidth().height(200.dp)) {
                    LookParamsBlock(
                        source(), overPreview = true, tagPrefix = "look_strip_", bottomUp = true,
                        cellWidth = 68.dp, tabHeight = 28.dp, compact = true
                    )
                }
            }
        }
        tag("look_choice_stock").performClick()
        compose.waitForIdle()
        val back = tag("look_strip_option_back").fetchSemanticsNode().boundsInRoot
        assertTrue(back.left > 384f / 2, "Back at ${back.left}")
        assertTrue(back.right <= 384f + 1f)
    }

    @Test fun theDefaultBottomDrawerHoldsTheLookPageWithItsActions() {
        // Whatever the look's depth: looks, sections, subsections, controls and undo/redo/before/reset at once.
        assertTrue(BottomDrawerHeight >= BottomDrawerChrome + LookPageFullContentHeight, "default $BottomDrawerHeight")
    }
}
