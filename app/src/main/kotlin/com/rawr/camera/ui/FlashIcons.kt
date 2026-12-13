package com.rawr.camera.ui

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.StrokeJoin
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.PathBuilder
import androidx.compose.ui.graphics.vector.path
import androidx.compose.ui.unit.dp

/**
 * Rawr 17U fork: the flash and torch icons of the top bar, drawn as strokes (the Icon tint colours them).
 * From apos-fandango's rawr-xiaomi14u (X14uIcons: Bolt, BoltOff, Torch).
 */
internal object FlashIcons {
    private fun icon(name: String, block: ImageVector.Builder.() -> Unit): ImageVector =
        ImageVector.Builder(name, 24.dp, 24.dp, 24f, 24f).apply(block).build()

    private fun ImageVector.Builder.stroke(width: Float = 1.7f, body: PathBuilder.() -> Unit) {
        path(
            fill = null,
            stroke = SolidColor(Color.Black),
            strokeLineWidth = width,
            strokeLineCap = StrokeCap.Round,
            strokeLineJoin = StrokeJoin.Round,
            pathBuilder = body
        )
    }

    private fun PathBuilder.bolt() {
        moveTo(13f, 2.5f); lineTo(4.5f, 13.5f); lineTo(11f, 13.5f); lineTo(10f, 21.5f)
        lineTo(19.5f, 10.5f); lineTo(13f, 10.5f); close()
    }

    /** Flash: a bolt. */
    val Bolt: ImageVector by lazy { icon("Rawr.Bolt") { stroke { bolt() } } }

    /** Flash off: the bolt struck through. */
    val BoltOff: ImageVector by lazy {
        icon("Rawr.BoltOff") {
            stroke { bolt() }
            stroke { moveTo(3.5f, 3.5f); lineTo(20.5f, 20.5f) }
        }
    }

    /** Torch: a flashlight. */
    val Torch: ImageVector by lazy {
        icon("Rawr.Torch") {
            stroke {
                moveTo(8f, 2.5f); lineTo(16f, 2.5f); lineTo(16f, 6.5f); lineTo(14f, 10f); lineTo(14f, 21.5f)
                lineTo(10f, 21.5f); lineTo(10f, 10f); lineTo(8f, 6.5f); close()
                moveTo(12f, 13f); lineTo(12f, 16f)
            }
        }
    }
}
