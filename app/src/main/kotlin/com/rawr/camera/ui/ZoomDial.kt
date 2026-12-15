package com.rawr.camera.ui

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableDoubleStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.input.pointer.positionChange
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntRect
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Popup
import androidx.compose.ui.window.PopupPositionProvider
import androidx.compose.ui.window.PopupProperties
import kotlin.math.abs
import kotlin.math.cos
import kotlin.math.log2
import kotlin.math.pow
import kotlin.math.sin

/** Where the stock-style zoom stands: the zoom against the 23 mm main camera, its range, and each optic's own zoom. */
data class ZoomSpan(val zoom: Double, val low: Double, val high: Double, val marks: List<Double>)

/**
 * Rawr 17U fork, mikebilly (Dec 14): the zoom dial, as on the stock camera and the iPhone. A sideways drag on the lens
 * buttons opens an arc above them, 0.6x to 120x on a log scale under a fixed mark; the scale follows the finger (drag
 * left to zoom in, like a lens ring) across every optic: the lens changes at each optic's own zoom, the tele's optics
 * move from 75 to 100 mm, digital zoom does the rest (MainActivity's stock zoom, shared with the grip's lever and the
 * Leitzphone ring). The frames ease toward each new zoom (camera/DigitalZoom.h). It fades a moment after the finger
 * lifts. MainActivity registers the zoom while it is started.
 */
object ZoomDialBridge {
    @Volatile var zoomBy: ((Double) -> Unit)? = null
    @Volatile var span: (() -> ZoomSpan?)? = null
}

object ZoomDialState {
    var open by mutableStateOf(false)
    var dragging by mutableStateOf(false)
    var zoom by mutableDoubleStateOf(1.0)
    var low by mutableDoubleStateOf(0.6)
    var high by mutableDoubleStateOf(120.0)
    var marks by mutableStateOf(listOf<Double>())
    var touchedAt by mutableLongStateOf(0L)

    fun refresh() {
        val s = ZoomDialBridge.span?.invoke() ?: return
        zoom = s.zoom
        low = s.low
        high = s.high
        marks = s.marks
    }
}

/** Dial travel: one doubling of the zoom per this much drag. */
private val OctaveDp = 56.dp
private const val HideAfterMs = 1200L

/**
 * The gesture on the lens buttons: a tap still picks a lens (nothing is consumed until the finger moves sideways past
 * the touch slop); a sideways drag opens the dial and zooms, and the row does not scroll or click.
 */
fun Modifier.zoomDialDrag(enabled: Boolean, onDetent: () -> Unit): Modifier = if (!enabled) this else
    this.pointerInput(Unit) {
        val octavePx = OctaveDp.toPx()
        awaitPointerEventScope {
            while (true) {
                val down = awaitPointerEvent(PointerEventPass.Initial)
                val first = down.changes.firstOrNull { it.pressed } ?: continue
                if (ZoomDialBridge.zoomBy == null) continue
                var travel = 0f
                var active = false
                var pointer = first.id
                try { while (true) {
                    val event = awaitPointerEvent(PointerEventPass.Initial)
                    val change = event.changes.firstOrNull { it.id == pointer } ?: event.changes.firstOrNull()
                    if (change == null || !change.pressed) break
                    pointer = change.id
                    val dx = change.positionChange().x
                    if (!active) {
                        travel += dx
                        if (abs(travel) > viewConfiguration.touchSlop) {
                            active = true
                            ZoomDialState.refresh()
                            ZoomDialState.open = true
                            ZoomDialState.dragging = true
                        }
                    }
                    if (active) {
                        val before = ZoomDialState.zoom
                        ZoomDialBridge.zoomBy?.invoke(2.0.pow(-dx / octavePx.toDouble()))
                        ZoomDialState.refresh()
                        ZoomDialState.touchedAt = android.os.SystemClock.uptimeMillis()
                        val after = ZoomDialState.zoom
                        // A click at each optic and at both ends.
                        val crossed = ZoomDialState.marks.any { m -> (before - m) * (after - m) < 0.0 || after == m && before != m } ||
                            (after <= ZoomDialState.low && before > ZoomDialState.low) ||
                            (after >= ZoomDialState.high && before < ZoomDialState.high)
                        if (crossed) onDetent()
                        event.changes.forEach { it.consume() }
                    }
                } } finally {
                    // Also when the gesture is cancelled (the row left the screen): the dial must still fade.
                    if (active) {
                        ZoomDialState.dragging = false
                        ZoomDialState.touchedAt = android.os.SystemClock.uptimeMillis()
                    }
                }
            }
        }
    }

/** The arc, shown above its anchor (the lens buttons) across the screen while the dial is in use. */
@Composable
fun ZoomDialPopup() {
    if (!ZoomDialState.open) return
    LaunchedEffect(ZoomDialState.dragging, ZoomDialState.touchedAt) {
        if (!ZoomDialState.dragging) {
            kotlinx.coroutines.delay(HideAfterMs)
            if (!ZoomDialState.dragging) ZoomDialState.open = false
        }
    }
    val heightPx = with(LocalDensity.current) { DialHeight.roundToPx() }
    val gapPx = with(LocalDensity.current) { 6.dp.roundToPx() }
    val provider = androidx.compose.runtime.remember(heightPx, gapPx) {
        object : PopupPositionProvider {
            override fun calculatePosition(
                anchorBounds: IntRect, windowSize: IntSize, layoutDirection: LayoutDirection, popupContentSize: IntSize
            ) = IntOffset((windowSize.width - popupContentSize.width) / 2, anchorBounds.top - heightPx - gapPx)
        }
    }
    Popup(popupPositionProvider = provider, properties = PopupProperties(focusable = false, clippingEnabled = false)) {
        ZoomDial(
            ZoomDialState.zoom, ZoomDialState.low, ZoomDialState.high, ZoomDialState.marks,
            Modifier.width(LocalConfiguration.current.screenWidthDp.dp).height(DialHeight)
        )
    }
}

private val DialHeight = 96.dp

/** The scale: log zoom along an arc, the current zoom under the mark at the top, labels at round values and optics. */
@Composable
fun ZoomDial(zoom: Double, low: Double, high: Double, marks: List<Double>, modifier: Modifier = Modifier) {
    val label = formatZoom(zoom)
    Box(modifier.testTag(CaptureTestTags.ZOOM_DIAL).semantics { contentDescription = "Zoom $label" }) {
        Canvas(Modifier.fillMaxWidth().height(DialHeight)) {
            val octavePx = OctaveDp.toPx()
            // A circle much wider than the screen: the visible part is a gentle arc.
            val radius = size.width * 1.1f
            val centre = Offset(size.width / 2f, size.height * 0.62f + radius)
            val radPerOctave = octavePx / radius
            val angleOf = { z: Double -> (log2(z / zoom) * radPerOctave).toFloat() }  // 0 = the mark, + = right
            val point = { a: Float, r: Float -> Offset(centre.x + r * sin(a), centre.y - r * cos(a)) }
            val maxAngle = (size.width / 2f + 12.dp.toPx()) / radius
            // The band.
            drawArc(
                Color.Black.copy(alpha = .45f), startAngle = (-90f - Math.toDegrees(maxAngle.toDouble()).toFloat()),
                sweepAngle = 2f * Math.toDegrees(maxAngle.toDouble()).toFloat(), useCenter = false,
                topLeft = Offset(centre.x - radius + 18.dp.toPx(), centre.y - radius + 18.dp.toPx()),
                size = androidx.compose.ui.geometry.Size(2f * (radius - 18.dp.toPx()), 2f * (radius - 18.dp.toPx())),
                style = Stroke(width = 36.dp.toPx())
            )
            // Ticks: 10 per octave, labels at round zooms and at the optics.
            val labels = (listOf(0.6, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 100.0, 120.0) + marks).distinct()
            val paint = android.graphics.Paint().apply {
                isAntiAlias = true
                textAlign = android.graphics.Paint.Align.CENTER
                textSize = 11.dp.toPx()
                typeface = android.graphics.Typeface.MONOSPACE
            }
            var step = 0
            var z = low
            while (z <= high * 1.0001) {
                val a = angleOf(z)
                if (abs(a) <= maxAngle) {
                    val major = step % 10 == 0
                    drawLine(
                        Color.White.copy(alpha = if (major) .9f else .45f),
                        point(a, radius), point(a, radius - (if (major) 12.dp else 7.dp).toPx()),
                        strokeWidth = (if (major) 1.5.dp else 1.dp).toPx()
                    )
                }
                step++
                z = low * 2.0.pow(step / 10.0)
            }
            for (v in labels) {
                if (v < low * 0.999 || v > high * 1.001) continue
                val a = angleOf(v)
                if (abs(a) > maxAngle) continue
                val optic = marks.any { abs(it - v) < 1e-6 }
                val p = point(a, radius - 24.dp.toPx())
                paint.color = if (optic) android.graphics.Color.rgb(255, 204, 0) else android.graphics.Color.WHITE
                drawContext.canvas.nativeCanvas.drawText(formatZoom(v), p.x, p.y + 4.dp.toPx(), paint)
                if (optic) drawCircle(Color(0xFFFFCC00), 2.dp.toPx(), point(a, radius + 5.dp.toPx()))
            }
            // The mark and the value above it.
            drawLine(Color(0xFFFFCC00), point(0f, radius + 2.dp.toPx()), point(0f, radius - 16.dp.toPx()),
                strokeWidth = 2.dp.toPx())
            paint.color = android.graphics.Color.rgb(255, 204, 0)
            paint.textSize = 15.dp.toPx()
            paint.isFakeBoldText = true
            drawContext.canvas.nativeCanvas.drawText(label, centre.x, centre.y - radius - 8.dp.toPx(), paint)
        }
    }
}

fun formatZoom(z: Double): String =
    if (z < 9.95) "%.1fx".format(java.util.Locale.ROOT, z).replace(".0x", "x")
    else "%.0fx".format(java.util.Locale.ROOT, z)
