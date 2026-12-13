package com.rawr.camera.ui.controls

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp

/**
 * Shared look of the photo shutter and video record button: a machined ring around a flat face, so the
 * two read as one family. The photo face is light grey; the video core is a vivid red.
 */
internal val ShutterRed = Color(0xFFFF3B30)
internal val ShutterFace = Color(0xFFE2E5DE)
private val RingMetal = Brush.sweepGradient(
    0f to Color(0xFFE9ECE8), .18f to Color(0xFF8C9291), .36f to Color(0xFFF4F6F2), .55f to Color(0xFF7D8483),
    .74f to Color(0xFFEDEFEA), .9f to Color(0xFF9AA09E), 1f to Color(0xFFE9ECE8)
)

/** Thin machined ring that fills [diameter]; [tint] replaces the brushed-metal sweep with a flat colour. */
@Composable
internal fun ShutterRingGlyph(diameter: Dp, tint: Color? = null) {
    Canvas(Modifier.size(diameter)) {
        val stroke = 2.dp.toPx()
        val radius = (size.minDimension - stroke) / 2f
        drawCircle(if (tint != null) SolidColor(tint) else RingMetal, radius, style = Stroke(stroke))
        // Dark hairline just inside the ring separates it from the face.
        drawCircle(Color.Black.copy(alpha = .55f), radius - stroke * .9f, style = Stroke(.75.dp.toPx()))
    }
}

/** A flat disc inside the ring. */
@Composable
internal fun ShutterFaceGlyph(diameter: Dp, color: Color) {
    Canvas(Modifier.size(diameter)) { drawCircle(color, size.minDimension / 2f) }
}

@Composable
internal fun RecordCoreGlyph(diameter: Dp) = ShutterFaceGlyph(diameter, ShutterRed)
