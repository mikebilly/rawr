package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGesturesAfterLongPress
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLayoutDirection
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * Rawr 17U fork, customised viewfinder (Paulo, Dec 7, mock-up A): what a cell of a customisable row shows while EDIT
 * is on - faded when hidden, a "-" (hide) or "+" (show) at its corner, and a long press that drags it along its row,
 * one place each time the finger passes half a cell. Its own action is off meanwhile; [onTap] takes the tap (the
 * option rows: move it between the row above the picture and the Fn row). Outside EDIT it is the bare content.
 */
@Composable
internal fun DockEditable(
    mode: String,
    row: String,
    id: String,
    shown: List<String>,
    modifier: Modifier = Modifier,
    hideable: Boolean = true,
    onTap: (() -> Unit)? = null,
    content: @Composable BoxScope.() -> Unit
) {
    val editing = DockLayout.editing
    val hidden = DockLayout.isHidden(mode, id)
    if (!editing) {
        Box(modifier, contentAlignment = Alignment.Center, content = content)
        return
    }
    val context = LocalContext.current
    val haptics = LocalCaptureHaptics.current
    val rtl = LocalLayoutDirection.current == LayoutDirection.Rtl
    val order by rememberUpdatedState(shown)
    val tap by rememberUpdatedState(onTap)
    Box(modifier, contentAlignment = Alignment.Center) {
        Box(Modifier.alpha(if (hidden) .3f else 1f), contentAlignment = Alignment.Center, content = content)
        Box(
            Modifier.matchParentSize()
                .background(Color.White.copy(alpha = .07f))
                .pointerInput(mode, row, id) {
                    var acc = 0f
                    detectDragGesturesAfterLongPress(
                        onDragStart = { acc = 0f; haptics.selection() },
                        onDrag = { change, drag ->
                            change.consume()
                            acc += drag.x
                            // Past half a cell it swaps with its neighbour; the cell then sits a whole width further
                            // on, under the finger, so that width comes off what the finger has travelled.
                            val w = size.width.toFloat().coerceAtLeast(1f)
                            if (kotlin.math.abs(acc) >= w * .5f) {
                                val dir = (if (acc > 0) 1 else -1) * (if (rtl) -1 else 1)
                                val before = order.indexOf(id)
                                DockLayout.move(context, mode, row, order, id, dir)
                                if (before + dir in order.indices) {
                                    haptics.selection()
                                    acc -= if (acc > 0) w else -w
                                } else acc = 0f
                            }
                        }
                    )
                }
                .pointerInput(mode, row, id) {
                    detectTapGestures(onTap = { tap?.invoke() })
                }
        )
        if (hideable) {
            Box(
                Modifier.align(Alignment.TopEnd).offset(x = 0.dp, y = (-2).dp).size(16.dp)
                    .background(if (hidden) Color(0xFF2E8B57) else Color(0xFFC0392B), CircleShape)
                    .border(.5.dp, Color.Black.copy(alpha = .5f), CircleShape)
                    .clickable {
                        haptics.selection()
                        DockLayout.toggleHidden(context, mode, id)
                    }
                    .semantics { contentDescription = if (hidden) "Show $id" else "Hide $id" },
                contentAlignment = Alignment.Center
            ) {
                Text(tr(if (hidden) "+" else "−"), color = Color.White, fontSize = 12.sp, fontWeight = FontWeight.Bold,
                    lineHeight = 12.sp)
            }
        }
    }
}
