package com.rawr.camera.ui.drawers

import org.junit.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertTrue

class LookHistoryTest {
    private val applied = mutableListOf<String>()
    private fun apply(change: LookHistory.Change, forward: Boolean) {
        applied += when (change) {
            is LookHistory.Numeric -> "${change.key}=${if (forward) change.after else change.before}"
            is LookHistory.Discrete -> "${change.key}#${if (forward) change.after else change.before}"
            is LookHistory.Flag -> "${change.key}?${if (forward) change.after else change.before}"
        }
    }

    @Test fun aWholeDragIsOneStepBackToWhereItBegan() {
        val history = LookHistory()
        history.scrub("A", "contrast", { 0f }, 5f)
        history.scrub("A", "contrast", { 99f }, 12f)
        history.scrub("A", "contrast", { 99f }, 20f)
        history.finishScrub("contrast")
        assertTrue(history.canUndo("A"))
        history.undo(::apply)
        assertEquals(listOf("contrast=0.0"), applied)
        assertFalse(history.canUndo("A"))
        assertTrue(history.canRedo("A"))
        history.redo(::apply)
        assertEquals("contrast=20.0", applied.last())
    }

    @Test fun aDragThatComesBackLeavesNothingToUndo() {
        val history = LookHistory()
        history.scrub("A", "contrast", { 4f }, 9f)
        history.scrub("A", "contrast", { 4f }, 4f)
        history.finishScrub("contrast")
        assertFalse(history.canUndo("A"))
    }

    @Test fun twoDragsAreTwoStepsAndNewEditsDropTheRedoTrail() {
        val history = LookHistory()
        history.scrub("A", "contrast", { 0f }, 5f); history.finishScrub("contrast")
        history.scrub("A", "saturation", { 0f }, 7f); history.finishScrub("saturation")
        history.undo(::apply)
        assertEquals(listOf("saturation=0.0"), applied)
        assertTrue(history.canRedo("A"))
        history.record("A", LookHistory.Flag("grain", false, true))
        assertFalse(history.canRedo("A"))
        history.undo(::apply)
        history.undo(::apply)
        assertEquals(listOf("saturation=0.0", "grain?false", "contrast=0.0"), applied)
        assertFalse(history.canUndo("A"))
    }

    @Test fun resetAllUndoesAsOneStepInReverseOrder() {
        val history = LookHistory()
        history.record("A", listOf(LookHistory.Numeric("a", 3f, 0f), LookHistory.Numeric("b", 4f, 0f)))
        history.undo(::apply)
        assertEquals(listOf("b=4.0", "a=3.0"), applied)
    }

    @Test fun anotherLooksStepsAreNotOffered() {
        val history = LookHistory()
        history.scrub("A", "contrast", { 0f }, 5f); history.finishScrub("contrast")
        assertFalse(history.canUndo("B"))
        history.scrub("B", "contrast", { 1f }, 2f); history.finishScrub("contrast")
        // Editing B started its history over; A's step is gone.
        history.undo(::apply)
        assertFalse(history.canUndo("B"))
        assertFalse(history.canUndo("A"))
    }
}
