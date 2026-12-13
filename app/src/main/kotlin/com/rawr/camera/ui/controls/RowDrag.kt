package com.rawr.camera.ui.controls

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerInputScope
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.unit.dp
import kotlin.math.abs
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import com.rawr.camera.model.ControlArrangement
import com.rawr.camera.model.TrayRow

/**
 * Watches for a vertical drag before the row's own children see it, so a row full of buttons and rulers can still be
 * picked up anywhere. Once a drag starts its moves are taken, so the children do not also react. [onEnd] runs when the
 * finger lifts or the gesture is cancelled.
 */
internal suspend fun PointerInputScope.detectRowDrag(onStart: () -> Unit, onEnd: () -> Unit, onDrag: (dy: Float) -> Unit) {
    awaitEachGesture {
        val down = awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
        var total = Offset.Zero
        var started = false
        try {
            while (true) {
                val event = awaitPointerEvent(PointerEventPass.Initial)
                val change = event.changes.firstOrNull { it.id == down.id } ?: break
                if (!change.pressed) break
                val delta = change.positionChange()
                total += delta
                if (!started) {
                    if (abs(total.y) > viewConfiguration.touchSlop && abs(total.y) > abs(total.x)) {
                        started = true
                        onStart()
                        onDrag(total.y)
                    }
                } else onDrag(delta.y)
                if (started) change.consume()
            }
        } finally {
            if (started) onEnd()
        }
    }
}

/** The mark that says a row can be picked up: two rows of dots on a dark chip, readable on the tray and on the image. */
@Composable
internal fun DragGrip(modifier: Modifier = Modifier) {
    Canvas(modifier.size(width = 38.dp, height = 18.dp).background(Color.Black.copy(alpha = .55f), RoundedCornerShape(9.dp))) {
        val radius = 1.3.dp.toPx()
        val step = 5.dp.toPx()
        val columns = 5
        val left = (size.width - step * (columns - 1)) / 2f
        val top = (size.height - step) / 2f
        repeat(2) { r -> repeat(columns) { c ->
            drawCircle(Color.White.copy(alpha = .8f), radius, Offset(left + c * step, top + r * step))
        } }
    }
}

/**
 * Makes a row that floats over the viewfinder draggable while customizing: it follows the finger, and let go over the
 * tray it goes back there, at the place [TrayDrag.insertAt] shows. Anywhere else it stays where it was.
 */
@Composable
internal fun Modifier.floatingRow(
    row: TrayRow,
    drag: TrayDrag,
    enabled: Boolean,
    arrangement: ControlArrangement,
    onChange: (ControlArrangement) -> Unit
): Modifier {
    if (!enabled) return this
    var baseTop by remember { mutableFloatStateOf(0f) }
    var height by remember { mutableFloatStateOf(0f) }
    var offsetY by remember { mutableFloatStateOf(0f) }
    val current by rememberUpdatedState(arrangement)
    val change by rememberUpdatedState(onChange)
    fun reset() {
        offsetY = 0f
        drag.row = null; drag.fromViewfinder = false; drag.overViewfinder = false; drag.insertAt = -1
    }
    return this
        .onGloballyPositioned { if (drag.row != row) { baseTop = it.positionInRoot().y; height = it.size.height.toFloat() } }
        .graphicsLayer { translationY = offsetY }
        .pointerInput(row) {
            detectRowDrag(
                onStart = { offsetY = 0f; drag.row = row; drag.fromViewfinder = true; drag.overViewfinder = true; drag.insertAt = -1 },
                onEnd = {
                    val at = drag.insertAt
                    reset()
                    if (at >= 0) change(current.placedRow(row, false, at))
                }
            ) { dy ->
                offsetY += dy
                val middle = baseTop + offsetY + height / 2f
                val rows = drag.ys.size - 1
                if (middle > drag.trayTopInRoot && rows >= 0) {
                    drag.overViewfinder = false
                    drag.insertAt = (0 until rows).count { drag.trayTopInRoot + drag.ys[it] + drag.heights[it] / 2f < middle }
                } else {
                    drag.overViewfinder = true
                    drag.insertAt = -1
                }
            }
        }
}
