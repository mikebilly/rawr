package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

/**
 * Rawr 17U fork, dock layout: the tray - what an option cell with a list opens (FORMAT, CODEC), in the place the value
 * tapes open: a row of keys over the picture's foot, above the values (mock-ups F1/F2, Dec 6). It replaces the
 * drop-down lists. A pick closes it, so does a second tap on its cell, an open tape, or a few seconds untouched.
 */
internal object DockTray {
    class Item(val value: String, val label: String, val selected: Boolean, val tag: String, val onPick: () -> Unit)
    class Spec(val id: String, val title: String, val items: List<Item>)

    var spec by mutableStateOf<Spec?>(null)
        private set

    fun toggle(next: Spec) {
        spec = if (spec?.id == next.id) null else next
        if (spec != null) { SliderBar.close(); DockLayout.claim("tray") }
    }

    fun close() { spec = null }

    /** Opens [next], or refreshes it in place when it is already open. */
    fun show(next: Spec) {
        val fresh = spec?.id != next.id
        spec = next
        if (fresh) { SliderBar.close(); DockLayout.claim("tray") }
    }

    /** Its height on screen, for what sits over the picture's foot (the NIGHT row, a scope). */
    val Height = 78.dp
}

@Composable
internal fun DockTrayView(modifier: Modifier = Modifier) {
    val spec = DockTray.spec ?: return
    val haptics = LocalCaptureHaptics.current
    LaunchedEffect(spec) {
        kotlinx.coroutines.delay(8_000)
        if (DockTray.spec === spec) DockTray.close()
    }
    val focus = DockLayout.focus
    LaunchedEffect(focus) { if (focus != "tray" && focus.isNotEmpty()) DockTray.close() }
    Column(
        modifier
            .fillMaxWidth()
            .padding(horizontal = 6.dp, vertical = 4.dp)
            .background(Color(0xEB0E0E10), RoundedCornerShape(14.dp))
            .pointerInput(Unit) { detectTapGestures(onTap = {}) }
            .testTag("dock_tray")
            .padding(6.dp)
    ) {
        Text(tr(spec.title), color = DockLayout.Label, fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
            fontSize = 8.5.sp, lineHeight = 10.sp, letterSpacing = .8.sp, maxLines = 1,
            modifier = Modifier.padding(start = 5.dp, bottom = 5.dp))
        val scrolls = spec.items.size > 7
        Row(if (scrolls) Modifier.horizontalScroll(rememberScrollState()) else Modifier.fillMaxWidth()) {
            spec.items.forEach { item ->
                Box(
                    (if (scrolls) Modifier.width(if (spec.items.any { it.label.length > 7 }) 64.dp else 54.dp) else Modifier.weight(1f))
                        .height(44.dp)
                        .dockCell(item.selected)
                        .testTag(item.tag)
                        .captureClickable(shape = CaptureTextRippleShape) {
                            haptics.selection()
                            DockTray.close()
                            item.onPick()
                        },
                    contentAlignment = Alignment.Center
                ) {
                    Column(Modifier.uprightWhenKept(), horizontalAlignment = Alignment.CenterHorizontally) {
                        Text(tr(item.value), color = if (item.selected) DockLayout.AccentText else DockLayout.Idle,
                            fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                            fontSize = if (item.value.length > 5) 11.sp else 13.sp, lineHeight = 15.sp,
                            maxLines = 1, softWrap = false)
                        if (item.label.isNotEmpty()) Text(tr(item.label), color = DockLayout.Label, fontFamily = CaptureMono,
                            fontWeight = FontWeight.SemiBold, fontSize = 8.5.sp, lineHeight = 10.sp, letterSpacing = .5.sp,
                            maxLines = 1, softWrap = false)
                    }
                }
            }
        }
    }
}

/**
 * Rawr 17U fork, Studio and Minimal: the DCP key in the Fn row (Paulo, Dec 9). The "DCP · profile" shortcut beside the
 * lenses cut the front camera's key there; the key shows the lens's profile and a tap lists its profiles in the tray.
 * The capture layout keeps [current] on the lens in use and [select] on the quick event (ClassicCaptureLayout).
 */
internal object DockDcp {
    var current by mutableStateOf<com.rawr.camera.model.DcpQuickState?>(null)
    var select: (String?) -> Unit = {}
    /** Classic: Settings > Display & Control > DCP Quick Select is on (the DCP key in the top bar). */
    var classicKey by mutableStateOf(false)

    /** The key's value: the profile's first word, at most 8 letters ("DEFAULT" for the camera's own). */
    fun shortName(name: String?): String =
        name?.trim()?.substringBefore(' ')?.uppercase()?.take(8)?.ifEmpty { null } ?: "DEFAULT"

    /** Under it in the tray: the rest of the name, at most 9 letters. */
    fun restOfName(name: String): String = name.trim().substringAfter(' ', "").uppercase().take(9)
}
