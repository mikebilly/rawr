package com.rawr.camera.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectVerticalDragGestures
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp

/**
 * Rawr 17U fork, Minimal capture screen (Paulo, Dec 8; idea from iG0Lka_ru on Rawr Discussion (Telegram)): the row above the picture
 * is a drawer. This handle takes its place: a tap or a pull down shows the row over the picture's top, a tap or a push
 * up hides it again. The handle sits above the picture, so a swipe down on the picture's top third still opens the
 * viewfinder top sheet. Opening Fn closes the drawer.
 */
@Composable
internal fun MinimalTopHandle() {
    val haptics = LocalCaptureHaptics.current
    LaunchedEffect(DockLayout.fnOpen) { if (DockLayout.fnOpen) DockLayout.topOpen = false }
    var drag by remember { mutableFloatStateOf(0f) }
    Box(
        Modifier
            .fillMaxWidth()
            .height(22.dp)
            .background(CaptureColors.Surface)
            .pointerInput(Unit) {
                detectVerticalDragGestures(
                    onDragEnd = {
                        val open = drag > 16.dp.toPx()
                        val close = drag < -16.dp.toPx()
                        if (open != close && DockLayout.topOpen != open) {
                            haptics.selection()
                            DockLayout.topOpen = open
                        }
                        drag = 0f
                    },
                    onDragCancel = { drag = 0f },
                    onVerticalDrag = { change, amount ->
                        change.consume()
                        drag += amount
                    }
                )
            }
            .captureClickable(shape = androidx.compose.ui.graphics.RectangleShape) {
                haptics.selection()
                DockLayout.topOpen = !DockLayout.topOpen
            }
            .semantics { contentDescription = if (DockLayout.topOpen) "Hide the options" else "Show the options" },
        contentAlignment = Alignment.Center
    ) {
        Box(
            Modifier.size(width = 36.dp, height = 4.dp).background(
                if (DockLayout.topOpen) DockLayout.Accent else Color(0xFF5A5A5E), RoundedCornerShape(2.dp)
            )
        )
    }
}
