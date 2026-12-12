package com.rawr.camera.ui.controls

import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.mutableLongStateOf
import com.rawr.camera.model.TrayRow
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch
import androidx.compose.runtime.withFrameNanos
import androidx.compose.animation.core.FastOutSlowInEasing
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.layout.Layout
import androidx.compose.ui.layout.ParentDataModifier
import androidx.compose.ui.unit.Constraints
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import kotlin.math.roundToInt

/**
 * The empty space inside a block's box: what it draws is [top] and [bottom] smaller than the box, so touch areas can
 * be taller than the look. Declared next to each block, and the only numbers the spacing needs.
 */
internal class TrayInsets(val top: Dp, val bottom: Dp)

/** What [EvenTray] reads off a child: the room inside its box, and a [key] that follows it when the rows change places. */
private class TrayBlockInfo(val insets: TrayInsets, val key: Any?)

private class TrayBlockData(val info: TrayBlockInfo) : ParentDataModifier {
    override fun Density.modifyParentData(parentData: Any?): Any = info
}

/**
 * Marks a child of [EvenTray] with the empty space inside its box. A [key] lets the tray slide the block to its new place
 * when the order changes, instead of jumping.
 */
internal fun Modifier.trayBlock(top: Dp, bottom: Dp = top, key: Any? = null): Modifier =
    this.then(TrayBlockData(TrayBlockInfo(TrayInsets(top, bottom), key)))

/** Where [placeTrayBlocks] puts each block: the y of its box, and the visible gap it left between neighbours. */
internal class TrayPlacement(val ys: List<Int>, val gap: Float)

/**
 * Stacks blocks top to bottom with the same visible gap above each: from [available]'s top to the first block's drawing,
 * between every two blocks, and so on to the last, whose box sits on the bottom edge. Boxes may overlap where their
 * empty space does, never what they draw. Pure, so the arithmetic is tested on its own.
 */
internal fun placeTrayBlocks(heights: List<Int>, tops: List<Int>, bottoms: List<Int>, available: Int): TrayPlacement {
    val n = heights.size
    if (n == 0) return TrayPlacement(emptyList(), 0f)
    val visible = heights.indices.sumOf { heights[it] - tops[it] - bottoms[it] }
    val gap = (available - bottoms.last() - visible).toFloat() / n
    var cursor = 0f
    val ys = heights.indices.map { i ->
        cursor += gap
        val y = (cursor - tops[i]).roundToInt()
        cursor += heights[i] - tops[i] - bottoms[i]
        y
    }
    return TrayPlacement(ys, gap)
}

/** The least height that leaves [minGap] of visible air in every gap. */
internal fun trayMinHeight(heights: List<Dp>, insets: List<TrayInsets>, minGap: Dp): Dp {
    val visible = heights.indices.fold(0.dp) { sum, i -> sum + heights[i] - insets[i].top - insets[i].bottom }
    return visible + insets.last().bottom + minGap * heights.size
}

/**
 * A block being dragged: which child ([index], -1 for none) and where its box's top is held ([top], in px). The layout
 * writes back where every box sits when nothing is dragged ([ys], [heights]) so a drag can tell which neighbour it passed;
 * [stale] is true from a reorder until the layout has caught up, so one move is not counted twice.
 */
internal class TrayDrag {
    var index by mutableIntStateOf(-1)
    var top by mutableFloatStateOf(0f)
    var ys = IntArray(0)
    var heights = IntArray(0)
    var stale = false
    /** Where the tray starts on the screen, for a row dragged in from the viewfinder. */
    var trayTopInRoot = 0f

    /** The row being dragged, wherever it is (in the tray, or over the viewfinder), and whether it is over the viewfinder. */
    var row by mutableStateOf<TrayRow?>(null)
    var overViewfinder by mutableStateOf(false)
    /** The dragged row came from the viewfinder rather than the tray. */
    var fromViewfinder by mutableStateOf(false)
    /** For a row dragged in from the viewfinder: the place in the tray it would take, or -1 while it is still over it. */
    var insertAt by mutableIntStateOf(-1)
}

/** How a block slides from where it was to its new place. */
private class TrayMotion {
    var placedY = 0f
    var from = 0f
    var to = 0
    var startedAt = 0L
    var held = false
}

/** What the layout remembers between passes without anything to recompose: the last keys, and the frame ticker. */
private class TrayBook {
    var keys: List<Any?> = emptyList()
    var ticker: Job? = null
    var until = 0L
}

private const val TrayMoveNanos = 200_000_000L

/**
 * The tray's column: its children (marked with [trayBlock]) spread so every visible gap is the same. When the keyed
 * children change order or number they slide to their new places; a child held by [drag] follows it, and slides home
 * when let go.
 */
@Composable
internal fun EvenTray(modifier: Modifier = Modifier, drag: TrayDrag? = null, content: @Composable () -> Unit) {
    val scope = rememberCoroutineScope()
    val motions = remember { HashMap<Any, TrayMotion>() }
    val book = remember { TrayBook() }
    var tick by remember { mutableLongStateOf(0L) }
    Layout(content, modifier) { measurables, constraints ->
        @Suppress("UNUSED_EXPRESSION") tick
        val width = constraints.maxWidth
        val placeables = measurables.map { it.measure(Constraints(minWidth = width, maxWidth = width)) }
        val infos = measurables.map { it.parentData as? TrayBlockInfo }
        val insets = infos.map { it?.insets ?: TrayInsets(0.dp, 0.dp) }
        val tops = insets.map { it.top.roundToPx() }
        val bottoms = insets.map { it.bottom.roundToPx() }
        val needed = placeables.indices.sumOf { placeables[it].height - tops[it] - bottoms[it] } + (bottoms.lastOrNull() ?: 0)
        val height = if (constraints.hasBoundedHeight) constraints.maxHeight else needed
        val placement = placeTrayBlocks(placeables.map { it.height }, tops, bottoms, height)
        drag?.let { it.ys = placement.ys.toIntArray(); it.heights = IntArray(placeables.size) { i -> placeables[i].height }; it.stale = false }
        val held = drag?.index?.takeIf { it in placeables.indices } ?: -1
        val keys = infos.map { it?.key }
        val reordered = book.keys.isNotEmpty() && keys != book.keys
        val now = System.nanoTime()
        var moving = false
        val shown = IntArray(placeables.size)
        placeables.indices.forEach { i ->
            val key = keys[i]
            val target = placement.ys[i]
            val motion = key?.let { motions.getOrPut(it) { TrayMotion().also { m -> m.placedY = target.toFloat(); m.to = target } } }
            shown[i] = when {
                motion == null -> target
                i == held -> {
                    motion.held = true
                    drag!!.top.roundToInt().also { motion.placedY = it.toFloat() }
                }
                else -> {
                    if (motion.held || (reordered && motion.to != target)) {
                        // Slide from wherever it is drawn now.
                        motion.from = motion.placedY
                        motion.startedAt = now
                    }
                    motion.held = false
                    motion.to = target
                    val p = ((now - motion.startedAt).toFloat() / TrayMoveNanos).coerceIn(0f, 1f)
                    val y = if (p >= 1f) target.toFloat() else motion.from + (target - motion.from) * FastOutSlowInEasing.transform(p)
                    if (p < 1f) moving = true
                    motion.placedY = y
                    y.roundToInt()
                }
            }
        }
        book.keys = keys
        if (moving) {
            // Frames keep coming until the slide is over; each one lays the tray out again.
            book.until = maxOf(book.until, now + TrayMoveNanos + 50_000_000L)
            if (book.ticker?.isActive != true) {
                book.ticker = scope.launch { while (System.nanoTime() < book.until) withFrameNanos { tick = it } }
            }
        }
        layout(width, height) {
            placeables.forEachIndexed { i, placeable -> placeable.place(0, shown[i], zIndex = if (i == held) 2f else 0f) }
        }
    }
}
