package com.rawr.camera.ui.controls

import androidx.compose.foundation.layout.Box
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.BlurredEdgeTreatment
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.blur
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.lerp
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.GlowStyle
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.LocalGlowStyle

/**
 * Shared look of the shutter cluster and the ruler rails. The cluster has no body fill, outline or corner
 * accents; an active control, wherever it sits, is shown by glowing its own label or icon ([GlowBox]), and an
 * active ruler by a thin glowing line along its bottom edge ([drawRulerGlowLine]). The colour is the
 * capture accent, which the user picks ([com.rawr.camera.ui.CaptureColors.Accent]).
 */

/**
 * Thin glowing line along the bottom edge of a ruler rail, faded out towards both ends. [glow] (0..1) scales it
 * so it can animate in and out; a couple of wider, fainter strokes under the core stand in for a blur. [Off] draws
 * nothing; [Neon] adds a brighter, wider halo and a pale core.
 */
internal fun DrawScope.drawRulerGlowLine(glow: Float, color: Color, style: GlowStyle = GlowStyle.Soft) {
    if (glow <= .01f || style == GlowStyle.Off) return
    val core = 1.dp.toPx()
    val y = size.height - core
    fun line(alpha: Float, width: Float, tint: Color = color) {
        val c = tint.copy(alpha = alpha * glow)
        drawLine(
            Brush.horizontalGradient(
                0f to Color.Transparent, .12f to c, .88f to c, 1f to Color.Transparent, startX = 0f, endX = size.width
            ),
            Offset(0f, y), Offset(size.width, y), width, cap = StrokeCap.Round
        )
    }
    if (style == GlowStyle.Neon) {
        line(.10f, core * 14f)
        line(.22f, core * 8f)
        line(.45f, core * 4f)
        line(1f, core * 1.6f)
        line(1f, core * .8f, lerp(color, Color.White, .65f))
        return
    }
    line(.10f, core * 7f)
    line(.20f, core * 3.5f)
    line(1f, core)
}

/**
 * Lights up an active cluster button's own label or icon: a blurred accent-coloured copy of [content] glows behind the
 * crisp one. [content] is called with the tint for the glow copy and null for the crisp copy. Per [LocalGlowStyle]:
 * Off has no bloom (the caller still colours an active control); Neon stacks tighter, stronger blurs and gives the
 * crisp copy a pale, tube-like core.
 */
@Composable
internal fun GlowBox(active: Boolean, content: @Composable (tint: Color?) -> Unit) {
    val color = CaptureColors.Accent
    val style = LocalGlowStyle.current
    Box(contentAlignment = Alignment.Center) {
        if (active && style == GlowStyle.Soft) {
            Box(Modifier.blur(12.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            Box(Modifier.blur(5.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            Box(Modifier.blur(2.dp, BlurredEdgeTreatment.Unbounded).alpha(.9f)) { content(color) }
        }
        if (active && style == GlowStyle.Neon) {
            Box(Modifier.blur(18.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            Box(Modifier.blur(10.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            Box(Modifier.blur(5.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            Box(Modifier.blur(2.dp, BlurredEdgeTreatment.Unbounded)) { content(color) }
            content(lerp(color, Color.White, .6f))
        } else {
            content(null)
        }
    }
}
