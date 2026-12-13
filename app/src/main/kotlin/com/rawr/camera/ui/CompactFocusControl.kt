package com.rawr.camera.ui

import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.SetFocusMode
import com.rawr.camera.architecture.SetManualFocus
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.ExposureFormat
import com.rawr.camera.model.FocusLadder
import com.rawr.camera.model.FocusMode
import com.rawr.camera.model.FocusScrubPosition
import com.rawr.camera.model.focusDistanceLabel
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.outlined.CenterFocusStrong

/**
 * Compact focus scrub, same gesture grammar as SS/ISO: drag enters MF from
 * the exact live lens position and scrubs the [FocusLadder] continuously
 * (right/up = farther),
 * long-press locks AF (AF-L), double-tap returns to continuous AF.
 */
@Composable
internal fun CompactFocusButton(state: CaptureUiState, dispatch: CaptureDispatch, modifier: Modifier = Modifier) {
    val haptics = LocalCaptureHaptics.current
    val capability = state.capabilities.manualFocus
    val ladder = FocusLadder.forCapability(capability)
    val mode = state.focus.mode
    val latestMode by rememberUpdatedState(mode)
    // Seed: the requested value once in MF, otherwise the live lens position so
    // grabbing the control never jumps focus.
    val seedDiopters =
        if (mode == FocusMode.Mf || ladder == null) {
            ladder?.dioptersOf(state.focus.mfNormalized) ?: 0f
        } else {
            state.focus.appliedFocusDiopters?.takeIf { it.isFinite() } ?: ladder.dioptersOf(state.focus.mfNormalized)
        }
    val latestSeedDiopters by rememberUpdatedState(seedDiopters)
    val title = when (mode) {
        FocusMode.Af -> "AF"
        FocusMode.AfLock -> "AF-L"
        FocusMode.Mf -> "MF"
    }
    val valueText = state.focusDistanceLabel()
    val locked = mode != FocusMode.Af

    var dragging by remember { mutableStateOf(false) }
    var position by remember { mutableStateOf(FocusScrubPosition(0f)) }

    // Single tap: horizontal slider bar across the focus range (near → far); AUTO returns to continuous AF.
    val barSteps = 60
    val barLabels = remember(ladder) {
        if (ladder == null) emptyList()
        else (0 until barSteps).map { ExposureFormat.formatFocusDistance(ladder.dioptersOf(it / (barSteps - 1f))) }
    }
    val barIndex = (state.focus.mfNormalized * (barSteps - 1)).let { kotlin.math.round(it).toInt() }.coerceIn(0, barSteps - 1)
    // Rawr 17U fork: in AF the tape's mark follows the distance the autofocus is at (it stayed on the manual position,
    // at infinity, while the value beside it moved; Paulo's video, Dec 6).
    val shownIndex = if (mode == FocusMode.Mf || ladder == null) barIndex
        else (ladder.normalizedOf(seedDiopters) * (barSteps - 1)).let { kotlin.math.round(it).toInt() }.coerceIn(0, barSteps - 1)
    androidx.compose.runtime.SideEffect { SliderBar.sync(CaptureTestTags.COMPACT_FOCUS, shownIndex) }
    fun openBar() {
        val l = ladder ?: return
        SliderBar.toggle(
            SliderBarSpec(
                tag = CaptureTestTags.COMPACT_FOCUS,
                title = "FOCUS",
                labels = barLabels,
                autoLabel = "AF",
                onAuto = {
                    dispatch(SetFocusMode(FocusMode.Af))
                    SliderBar.close()
                },
                onSelect = { i -> dispatch(SetManualFocus(l.normalizedOf(l.dioptersOf(i / (barSteps - 1f))))) }
            ),
            if (latestMode == FocusMode.Mf) barIndex
            else (l.normalizedOf(latestSeedDiopters) * (barSteps - 1)).let { kotlin.math.round(it).toInt() }.coerceIn(0, barSteps - 1)
        )
    }

    CompactParamShell(
        icon = Icons.Outlined.CenterFocusStrong,
        title = title,
        valueText = valueText,
        locked = locked,
        testTag = CaptureTestTags.COMPACT_FOCUS,
        semanticsDescription = "Focus $title $valueText. " +
            if (ladder != null) {
                "Scrub horizontally or vertically for manual focus, right or up is farther. " +
                    "Long press to lock autofocus, double tap for continuous autofocus."
            } else {
                "Manual focus unavailable. Double tap for continuous autofocus."
            },
        modifier = modifier
            .then(if (ladder == null) Modifier.graphicsLayer(alpha = .45f) else Modifier)
            .pointerInput(state.capabilities.tapAfSupported) {
                detectTapsNoDoubleTapWait(
                    onTap = {
                        if (!dragging && ladder != null && CapturePalette.tapSliderBar) {
                            haptics.selection()
                            openBar()
                        }
                    },
                    onDoubleTap = {
                        if (!dragging && latestMode != FocusMode.Af) {
                            haptics.selection()
                            dispatch(SetFocusMode(FocusMode.Af))
                        }
                    },
                    onLongPress = {
                        if (dragging) return@detectTapsNoDoubleTapWait
                        haptics.longPress()
                        if (latestMode == FocusMode.Af && state.capabilities.tapAfSupported) {
                            dispatch(SetFocusMode(FocusMode.AfLock))
                        }
                    }
                )
            }
            .then(
                if (ladder != null) {
                    Modifier.pointerInput(state.orientation, ladder) {
                        detectDragGestures(
                            onDragStart = {
                                dragging = true
                                // Exact current lens position: entering MF never moves focus.
                                position = ladder.start(latestSeedDiopters)
                                if (latestMode != FocusMode.Mf) {
                                    haptics.selection()
                                    dispatch(SetManualFocus(ladder.normalizedOf(position.diopters)))
                                }
                            },
                            onDrag = { change, drag ->
                                change.consume()
                                // Slow drags move 1:1 on the even scale; fast ones cross it quicker.
                                val dragDp = (drag.x - drag.y).toDp().value
                                val dtMs = (change.uptimeMillis - change.previousUptimeMillis).coerceAtLeast(1L)
                                val speedup = FocusLadder.speedup(kotlin.math.abs(dragDp) / dtMs)
                                val (next, landed) = ladder.scrub(position, dragDp * speedup)
                                if (next.diopters != position.diopters) {
                                    dispatch(SetManualFocus(ladder.normalizedOf(next.diopters)))
                                }
                                // A tick every TICK_DP of the even scale; anchors get the firmer detent.
                                val tickFrom = kotlin.math.floor(ladder.travelDpOf(position.diopters) / FocusLadder.TICK_DP)
                                val tickTo = kotlin.math.floor(ladder.travelDpOf(next.diopters) / FocusLadder.TICK_DP)
                                if (landed) haptics.detent() else if (tickFrom != tickTo) haptics.sliderTick()
                                position = next
                            },
                            onDragEnd = { dragging = false },
                            onDragCancel = { dragging = false }
                        )
                    }
                } else {
                    Modifier
                }
            )
    )
}
