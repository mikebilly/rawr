package com.rawr.camera.ui.drawers

import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.setValue

/**
 * Undo and redo for the look's controls, shared by the Look drawer and the viewfinder strip.
 *
 * One scrub (a drag, or a hold and a drag) is one step however many values it passed through, a double-tap reset or a
 * stock pick is a step, and Reset all is a single step. Steps belong to the look they were made on: editing a
 * different look starts the history over, so an undo never reaches into another look's controls.
 */
internal class LookHistory {
    sealed interface Change
    class Numeric(val key: String, val before: Float, var after: Float) : Change
    class Discrete(val key: String, val before: Int, val after: Int) : Change
    class Flag(val key: String, val before: Boolean, val after: Boolean) : Change

    private class Step(val scope: String, val changes: List<Change>)

    private val undoSteps = ArrayDeque<Step>()
    private val redoSteps = ArrayDeque<Step>()
    // The step a drag is still adding to; it grows in place until the drag ends.
    private var scrubbing: Step? = null
    private var scrubbingKey: String? = null

    // Read by the buttons, so they recompose when a step comes or goes.
    private var undoDepth by mutableIntStateOf(0)
    private var redoDepth by mutableIntStateOf(0)

    fun canUndo(scope: String): Boolean = undoDepth > 0 && undoSteps.lastOrNull()?.scope == scope
    fun canRedo(scope: String): Boolean = redoDepth > 0 && redoSteps.lastOrNull()?.scope == scope

    /** A scrub reached [value]; [before] is read once, at the start of the drag. */
    fun scrub(scope: String, key: String, before: () -> Float, value: Float) {
        val step = scrubbing
        if (step != null && scrubbingKey == key && step.scope == scope && undoSteps.lastOrNull() === step) {
            (step.changes[0] as Numeric).after = value
            return
        }
        val fresh = Step(scope, listOf(Numeric(key, before(), value)))
        push(fresh)
        scrubbing = fresh
        scrubbingKey = key
    }

    /** The drag on [key] ended; a drag that came back to where it began leaves no step. */
    fun finishScrub(key: String) {
        val step = scrubbing ?: return
        if (scrubbingKey != key) return
        scrubbing = null
        scrubbingKey = null
        val change = step.changes[0] as Numeric
        if (change.before == change.after && undoSteps.lastOrNull() === step) {
            undoSteps.removeLast()
            sync()
        }
    }

    fun record(scope: String, vararg changes: Change) = record(scope, changes.toList())

    fun record(scope: String, changes: List<Change>) {
        scrubbing = null
        scrubbingKey = null
        if (changes.isNotEmpty()) push(Step(scope, changes))
    }

    /** Undoes the last step; [apply] puts one change back (or forward, for redo). */
    fun undo(apply: (Change, forward: Boolean) -> Unit) {
        scrubbing = null
        scrubbingKey = null
        val step = undoSteps.removeLastOrNull() ?: return
        step.changes.asReversed().forEach { apply(it, false) }
        redoSteps.addLast(step)
        sync()
    }

    fun redo(apply: (Change, forward: Boolean) -> Unit) {
        scrubbing = null
        scrubbingKey = null
        val step = redoSteps.removeLastOrNull() ?: return
        step.changes.forEach { apply(it, true) }
        undoSteps.addLast(step)
        sync()
    }

    private fun push(step: Step) {
        // Another look's steps do not belong here.
        if (undoSteps.lastOrNull()?.scope != step.scope) undoSteps.clear()
        redoSteps.clear()
        undoSteps.addLast(step)
        while (undoSteps.size > MaxSteps) undoSteps.removeFirst()
        sync()
    }

    private fun sync() {
        undoDepth = undoSteps.size
        redoDepth = redoSteps.size
    }

    private companion object { const val MaxSteps = 60 }
}
