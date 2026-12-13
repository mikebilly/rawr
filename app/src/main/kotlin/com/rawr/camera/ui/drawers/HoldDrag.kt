package com.rawr.camera.ui.drawers

import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.ui.input.pointer.PointerInputChange
import androidx.compose.ui.input.pointer.PointerInputScope
import androidx.compose.ui.input.pointer.positionChange

/** How long a finger rests on a scrub cell before it arms; short enough to feel immediate, longer than a tap. */
internal const val HoldToScrubMillis = 160L

/**
 * Hold still for [holdMillis], then drag sideways. Moving, lifting or having the touch taken by a scrolling row
 * before that means it was not a hold, and nothing happens: the row scrolls as usual. Once armed the drag is ours
 * (every move is handed to [onDrag], which consumes it) until the finger lifts.
 */
internal suspend fun PointerInputScope.detectHoldDrag(
    holdMillis: Long,
    onArm: () -> Unit,
    onDrag: (change: PointerInputChange, dx: Float) -> Unit,
    onEnd: () -> Unit
) = awaitEachGesture {
    val down = awaitFirstDown(requireUnconsumed = false)
    val slop = viewConfiguration.touchSlop
    val notAHold = withTimeoutOrNull(holdMillis) {
        while (true) {
            val change = awaitPointerEvent().changes.firstOrNull { it.id == down.id } ?: return@withTimeoutOrNull true
            if (change.isConsumed || !change.pressed || (change.position - down.position).getDistance() > slop) {
                return@withTimeoutOrNull true
            }
        }
        @Suppress("UNREACHABLE_CODE") false
    }
    if (notAHold != null) return@awaitEachGesture
    onArm()
    try {
        while (true) {
            val change = awaitPointerEvent().changes.firstOrNull { it.id == down.id } ?: break
            if (!change.pressed) break
            val dx = change.positionChange().x
            if (dx != 0f) onDrag(change, dx)
        }
    } finally {
        onEnd()
    }
}
