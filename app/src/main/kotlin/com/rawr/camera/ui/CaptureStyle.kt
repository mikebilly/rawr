package com.rawr.camera.ui

import com.rawr.camera.i18n.tr
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.foundation.gestures.detectVerticalDragGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.platform.LocalViewConfiguration
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.CustomAccessibilityAction
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.customActions
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.*
import com.rawr.camera.model.*
import com.rawr.camera.ui.controls.GlowBox

internal val PanelColor = Color(0xFF0D0F10)

internal val TileColor = Color(0xFF1D2022)

internal val SelectionColor = Color(0xFF343638)

internal val LabelColor = Color(0xFFECEDED)

internal val MutedLabelColor = Color(0xFF9A9DA0)

internal val TileShape = RoundedCornerShape(9.dp)

@Composable
internal fun Modifier.verticalSwipe(
    down: Boolean,
    onProgress: ((Float?) -> Unit)? = null,
    onSwipe: () -> Unit
): Modifier {
    val onSwipeUpdated by rememberUpdatedState(onSwipe)
    val onProgressUpdated by rememberUpdatedState(onProgress)
    return pointerInput(down) {
        var distance = 0f
        detectVerticalDragGestures(
            onDragStart = { distance = 0f },
            onVerticalDrag = { change, delta ->
                change.consume()
                distance += delta
                if (down) onProgressUpdated?.invoke(distance.coerceAtLeast(0f))
            },
            onDragEnd = {
                val movement = if (down) distance else -distance
                if (movement >= 32.dp.toPx()) onSwipeUpdated()
                onProgressUpdated?.invoke(null)
            },
            onDragCancel = { onProgressUpdated?.invoke(null) }
        )
    }
}

/** Pull down / swipe up on one node. Two vertical detectors on the same node would consume each other's drags. */
@Composable
internal fun Modifier.verticalSwipes(
    onProgress: ((Float?) -> Unit)?,
    onDown: (() -> Unit)?,
    onUp: (() -> Unit)?
): Modifier {
    val down by rememberUpdatedState(onDown)
    val up by rememberUpdatedState(onUp)
    val progress by rememberUpdatedState(onProgress)
    return pointerInput(Unit) {
        var distance = 0f
        detectVerticalDragGestures(
            onDragStart = { distance = 0f },
            onVerticalDrag = { change, delta ->
                change.consume()
                distance += delta
                if (down != null) progress?.invoke(distance.coerceAtLeast(0f))
            },
            onDragEnd = {
                val threshold = 32.dp.toPx()
                if (distance >= threshold) down?.invoke() else if (-distance >= threshold) up?.invoke()
                progress?.invoke(null)
            },
            onDragCancel = { progress?.invoke(null) }
        )
    }
}

@Composable
internal fun CaptureText(
    label: String,
    color: Color = LabelColor,
    orientation: Orientation = Orientation.Portrait,
    modifier: Modifier = Modifier,
    size: Int = 12,
    maxLines: Int = 1,
    overPreview: Boolean = false,
    emphasized: Boolean = false,
    glow: Color? = null,
    /** Shrinks the text a step at a time until it fits its width, instead of ending in an ellipsis. */
    fit: Boolean = false
) {
    var fitScale by remember(label, size) { mutableFloatStateOf(1f) }
    // The glow draws the label several times in one pass; each copy steps from the same scale, so it is one step.
    val scale = fitScale
    GlowBox(glow != null) { tint ->
        Text(
            tr(label).uppercase(), modifier.uprightInLandscape(orientation),
            onTextLayout = { if (fit && it.hasVisualOverflow && scale > .55f) fitScale = minOf(fitScale, scale * .9f) },
            style = CaptureLabelStyle.copy(
                fontSize = (size * fitScale).sp,
                fontWeight = if (emphasized) FontWeight.SemiBold else CaptureLabelStyle.fontWeight,
                textAlign = TextAlign.Center,
                shadow = if (overPreview) ViewfinderTextStyle.shadow else null
            ),
            color = tint ?: if (glow != null) glow else color, maxLines = maxLines, overflow = TextOverflow.Ellipsis
        )
    }
}

@Composable
internal fun CaptureButton(
    tag: String,
    description: String,
    modifier: Modifier = Modifier,
    enabled: Boolean = true,
    active: Boolean? = null,
    role: Role = Role.Button,
    stateLabel: String? = null,
    onClick: () -> Unit,
    onHold: (() -> Unit)? = null,
    holdLabel: String? = null,
    onDoubleTap: (() -> Unit)? = null,
    doubleTapLabel: String? = null,
    content: @Composable BoxScope.() -> Unit
) {
    val haptics = LocalCaptureHaptics.current
    // A double tap is a second tap inside the system window, not a gesture the first tap waits for: waiting would delay
    // every single tap by that window. The double-tap actions set a state, so running them after the first tap's
    // effect lands in the same place.
    val doubleTapWindowNs = LocalViewConfiguration.current.doubleTapTimeoutMillis * 1_000_000L
    val lastTap = remember { longArrayOf(0L) }
    val click = if (onDoubleTap == null) {
        { haptics.selection(); onClick() }
    } else {
        {
            val now = System.nanoTime()
            if (lastTap[0] != 0L && now - lastTap[0] <= doubleTapWindowNs) {
                lastTap[0] = 0L
                haptics.selection()
                onDoubleTap()
            } else {
                lastTap[0] = now
                haptics.selection()
                onClick()
            }
        }
    }
    val interaction = if (role == Role.Switch && active != null && onHold == null) {
        Modifier.clip(TileShape).toggleable(active, enabled = enabled, role = role) { click() }
    } else {
        Modifier.captureCombinedClickable(
            shape = TileShape,
            enabled = enabled,
            role = role,
            onClick = click,
            onLongClick = onHold?.let { { haptics.longPress(); it() } },
            onLongClickLabel = holdLabel
        )
    }
    Box(
        modifier.testTag(tag).then(interaction).semantics {
            contentDescription = description
            if (active != null && role != Role.Switch) selected = active
            stateLabel?.let { stateDescription = it }
            if (enabled && onDoubleTap != null && doubleTapLabel != null) {
                customActions = listOf(CustomAccessibilityAction(doubleTapLabel) {
                    haptics.selection()
                    onDoubleTap()
                    true
                })
            }
        },
        contentAlignment = Alignment.Center,
        content = content
    )
}

internal val CaptureLabelStyle = TextStyle(
    fontFamily = FontFamily.SansSerif,
    fontWeight = FontWeight.Medium,
    fontSize = 12.sp,
    letterSpacing = .45.sp,
    fontFeatureSettings = "tnum"
)
