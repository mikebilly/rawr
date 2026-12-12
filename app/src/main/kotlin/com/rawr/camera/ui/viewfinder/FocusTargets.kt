package com.rawr.camera.ui.viewfinder

import com.rawr.camera.i18n.tr
import androidx.compose.animation.core.*
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CancelSpotAe
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.ClearAutofocus
import com.rawr.camera.architecture.FinishSpotAeMove
import com.rawr.camera.architecture.MoveSpotAe
import com.rawr.camera.architecture.OpenFocusSelector
import com.rawr.camera.architecture.Refocus
import com.rawr.camera.architecture.SetFocusMode
import com.rawr.camera.model.*
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureDimens
import com.rawr.camera.ui.CaptureMono
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.LocalCaptureHaptics
import com.rawr.camera.ui.captureControlSurface
import com.rawr.camera.ui.controls.MfExposureScrub
import com.rawr.camera.ui.uprightInLandscape

@Composable
internal fun AfTarget(state: CaptureUiState, dispatch: CaptureDispatch) {
    if (!state.capabilities.tapAfSupported) return
    // Full auto shows no box: the reticle only exists while a tap-AF request
    // is outstanding (Settling/Settled/Failed). Retapping it returns to
    // continuous AF; auto-dismiss does the same after a few seconds. MF has
    // no focus point (the lens sits at a distance), so the box goes too.
    if (state.focus.status == TargetStatus.Hidden || state.focus.mode == FocusMode.Mf) return
    val haptics = LocalCaptureHaptics.current
    val target = state.focus.target
    val color = targetColor(state.focus.status)
    val alpha = pulsingAlpha(state.focus.status)

    BoxWithConstraints(Modifier.fillMaxSize()) {
        Box(
            Modifier
                .offset(x = maxWidth * target.x - 22.dp, y = maxHeight * target.y - 22.dp)
                .size(44.dp)
                .testTag(CaptureTestTags.AF_TARGET)
                .semantics { contentDescription = "Autofocus target, ${state.focus.status.name.lowercase()}" }
                .pointerInput(state.focus.mode, state.focus.status) {
                    detectTapGestures(
                        onTap = {
                            haptics.selection()
                            if (state.focus.mode == FocusMode.Af) {
                                dispatch(ClearAutofocus)
                            } else {
                                dispatch(Refocus)
                            }
                        },
                        onLongPress = {
                            haptics.longPress()
                            dispatch(OpenFocusSelector)
                        }
                    )
                }.border(1.5.dp, color.copy(alpha = alpha), RoundedCornerShape(6.dp))
        ) {
            Canvas(Modifier.matchParentSize()) {
                drawLine(
                    color.copy(alpha = alpha),
                    Offset(size.width / 2, size.height * .24f),
                    Offset(
                        size.width / 2,
                        size.height * .76f
                    ),
                    1f
                )
                drawLine(
                    color.copy(alpha = alpha),
                    Offset(size.width * .24f, size.height / 2),
                    Offset(
                        size.width * .76f,
                        size.height / 2
                    ),
                    1f
                )
            }
            if (state.focus.mode == FocusMode.AfLock) {
                Text(
                    tr("L"),
                    color = color,
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.ExtraBold,
                    fontSize = 8.sp,
                    modifier = Modifier.align(Alignment.TopEnd).padding(2.dp).uprightInLandscape(state.orientation)
                )
            }
        }
    }
}

/**
 * Face outlines and the native AF target: highlight the selected eye when
 * available, otherwise its face. Taps pass through to tap-to-focus below.
 */
@Composable
internal fun FaceBoxes(faces: List<com.rawr.camera.model.FaceDetection>) {
    if (faces.isEmpty()) return
    BoxWithConstraints(
        Modifier
            .fillMaxSize()
            .testTag(CaptureTestTags.FACE_BOXES)
            .semantics { contentDescription = "Detected faces, ${faces.size}" }
    ) {
        faces.forEachIndexed { index, face ->
            val eyeTarget = face.afTarget && face.eyeX != null && face.eyeY != null
            val color = if (face.afTarget && !eyeTarget) CaptureColors.Success else Color.White.copy(alpha = .6f)
            if (eyeTarget) {
                Canvas(Modifier.fillMaxSize()) {
                    val side = 16.dp.toPx()
                    drawRect(
                        color = CaptureColors.Success,
                        topLeft = Offset(size.width * face.eyeX!! - side / 2, size.height * face.eyeY!! - side / 2),
                        size = androidx.compose.ui.geometry.Size(side, side),
                        style = androidx.compose.ui.graphics.drawscope.Stroke(2.dp.toPx())
                    )
                }
            }
            Box(
                Modifier
                    .offset(x = maxWidth * face.x, y = maxHeight * face.y)
                    .size(width = maxWidth * face.w, height = maxHeight * face.h)
                    .testTag(CaptureTestTags.faceBox(index))
            ) {
                Canvas(Modifier.matchParentSize()) {
                    val corner = (size.minDimension * .28f).coerceAtLeast(8f)
                    val stroke = 3f
                    // Top-left
                    drawLine(color, Offset(0f, corner), Offset(0f, 0f), stroke)
                    drawLine(color, Offset(0f, 0f), Offset(corner, 0f), stroke)
                    // Top-right
                    drawLine(color, Offset(size.width - corner, 0f), Offset(size.width, 0f), stroke)
                    drawLine(color, Offset(size.width, 0f), Offset(size.width, corner), stroke)
                    // Bottom-left
                    drawLine(color, Offset(0f, size.height - corner), Offset(0f, size.height), stroke)
                    drawLine(color, Offset(0f, size.height), Offset(corner, size.height), stroke)
                    // Bottom-right
                    drawLine(
                        color,
                        Offset(size.width - corner, size.height),
                        Offset(size.width, size.height),
                        stroke
                    )
                    drawLine(
                        color,
                        Offset(size.width, size.height - corner),
                        Offset(size.width, size.height),
                        stroke
                    )
                }
            }
        }
    }
}

@Composable
internal fun SpotAeTarget(state: CaptureUiState, dispatch: CaptureDispatch) {
    if (!state.spotAe.active || state.exposureControl.mode != ExposureMode.Auto) return
    val haptics = LocalCaptureHaptics.current
    val target = state.spotAe.target
    val color = targetColor(state.spotAe.status)
    val alpha = pulsingAlpha(state.spotAe.status)
    val latestTarget by rememberUpdatedState(target)

    BoxWithConstraints(Modifier.fillMaxSize()) {
        var surfaceSize by remember { mutableStateOf(androidx.compose.ui.unit.IntSize.Zero) }
        var dragTarget by remember { mutableStateOf(target) }

        // Keep the local gesture accumulator synchronized when not actively dragging.
        LaunchedEffect(target) { dragTarget = target }

        Box(
            Modifier
                .matchParentSize()
                .onSizeChanged { surfaceSize = it }
        )

        Box(
            Modifier
                .offset(x = maxWidth * target.x - 26.dp, y = maxHeight * target.y - 26.dp)
                // 52dp gesture target around the 44dp visual target makes dragging reliable
                // without making the AE graphic visually larger than the reference.
                .size(52.dp)
                .testTag(CaptureTestTags.SPOT_AE_TARGET)
                .semantics {
                    contentDescription =
                        "Spot AE target, ${state.spotAe.status.name.lowercase()}. Tap to cancel; draggable."
                }.pointerInput(state.spotAe.active) {
                    detectTapGestures(
                        onTap = {
                            haptics.selection()
                            dispatch(CancelSpotAe)
                        }
                    )
                }.pointerInput(surfaceSize) {
                    detectDragGestures(
                        onDragStart = {
                            haptics.selection()
                            dragTarget = latestTarget
                        },
                        onDrag = { change, drag ->
                            change.consume()
                            if (surfaceSize.width > 0 && surfaceSize.height > 0) {
                                dragTarget =
                                    NormalizedPoint(
                                        x = dragTarget.x + drag.x / surfaceSize.width,
                                        y = dragTarget.y + drag.y / surfaceSize.height
                                    ).clamped()
                                dispatch(MoveSpotAe(dragTarget))
                            }
                        },
                        onDragEnd = { dispatch(FinishSpotAeMove) },
                        onDragCancel = { dispatch(FinishSpotAeMove) }
                    )
                },
            contentAlignment = Alignment.Center
        ) {
            Box(
                Modifier
                    .size(44.dp)
                    .border(2.dp, color.copy(alpha = alpha), CircleShape),
                contentAlignment = Alignment.Center
            ) {
                Text(tr("AE"),
                    color = color.copy(alpha = alpha),
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.ExtraBold,
                    fontSize = 9.sp,
                    modifier = Modifier.uprightInLandscape(state.orientation)
                )
            }
        }
    }
}

@Composable
internal fun targetColor(status: TargetStatus): Color = when (status) {
    TargetStatus.Settling -> CaptureColors.Accent
    TargetStatus.Settled -> CaptureColors.Success
    TargetStatus.Failed -> CaptureColors.Danger
    TargetStatus.Hidden -> Color.Transparent
}

@Composable
private fun pulsingAlpha(status: TargetStatus): Float {
    if (status != TargetStatus.Settling) return 1f
    val transition = rememberInfiniteTransition(label = "targetPulse")
    return transition
        .animateFloat(
            initialValue = 1f,
            targetValue = .45f,
            animationSpec = infiniteRepeatable(tween(400), RepeatMode.Reverse),
            label = "targetAlpha"
        ).value
}

@Composable
internal fun FocusBottomControls(state: CaptureUiState, dispatch: CaptureDispatch, modifier: Modifier = Modifier) {
    Column(modifier, verticalArrangement = Arrangement.spacedBy(CaptureDimens.ControlGap)) {
        FocusModeSelector(
            selected = state.focus.mode,
            mfSupported = state.capabilities.manualFocus.supported,
            orientation = state.orientation,
            dispatch = dispatch,
            modifier = Modifier.fillMaxWidth().height(CaptureDimens.QuickRowHeight)
        )
        MfExposureScrub(state, dispatch, Modifier.fillMaxWidth())
    }
}

/** The focus mode bar, with the MF rail beside it once MF is on, in one slider-row-high line. */
@Composable
internal fun FocusRowControls(state: CaptureUiState, dispatch: CaptureDispatch, modifier: Modifier = Modifier) {
    val mf = state.focus.mode == FocusMode.Mf
    Row(modifier, horizontalArrangement = Arrangement.spacedBy(CaptureDimens.ControlGap)) {
        FocusModeSelector(
            selected = state.focus.mode,
            mfSupported = state.capabilities.manualFocus.supported,
            orientation = state.orientation,
            dispatch = dispatch,
            modifier = Modifier.weight(if (mf) .45f else 1f).height(CaptureDimens.QuickRowHeight)
        )
        if (mf) MfExposureScrub(state, dispatch, Modifier.weight(.55f))
    }
}

/**
 * Segmented focus-mode bar using the exact same material treatment as the
 * AMSI exposure-mode selector: single clipped bar, shared control surface,
 * hairline dividers, accent-tinted active cell.
 */
@Composable
private fun FocusModeSelector(
    selected: FocusMode,
    mfSupported: Boolean,
    orientation: Orientation,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier
) {
    val haptics = LocalCaptureHaptics.current
    val shape = RoundedCornerShape(CaptureDimens.GlassControlRadius)
    Row(
        modifier
            .testTag(CaptureTestTags.FOCUS_MODE_BAR)
            .clip(shape)
            .captureControlSurface(shape = shape, textureStrength = .75f),
        verticalAlignment = Alignment.CenterVertically
    ) {
        FocusMode.entries.forEachIndexed { i, mode ->
            val enabled = mode != FocusMode.Mf || mfSupported
            val active = mode == selected
            Box(
                Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .testTag(CaptureTestTags.focusMode(mode.name))
                    .then(
                        if (active) {
                            Modifier.background(CaptureColors.Accent.copy(alpha = .075f))
                        } else {
                            Modifier
                        }
                    )
                    .then(
                        if (enabled) {
                            Modifier.pointerInput(mode) {
                                detectTapGestures {
                                    haptics.selection()
                                    dispatch(SetFocusMode(mode))
                                }
                            }
                        } else {
                            Modifier
                        }
                    ).semantics {
                        contentDescription = "Focus mode ${mode.name}"
                        role = Role.RadioButton
                        this.selected = active
                        if (!enabled) disabled()
                        onClick {
                            if (!enabled) return@onClick false
                            haptics.selection()
                            dispatch(SetFocusMode(mode))
                            true
                        }
                    },
                contentAlignment = Alignment.Center
            ) {
                Text(
                    tr(if (mode == FocusMode.AfLock) "AF LOCK" else mode.name.uppercase()),
                    color =
                        when {
                            active -> CaptureColors.Accent
                            enabled -> Color.White.copy(alpha = .48f)
                            else -> Color.White.copy(alpha = .16f)
                        },
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.SemiBold,
                    fontSize = 10.sp,
                    modifier = Modifier.uprightInLandscape(orientation)
                )
            }
            if (i != FocusMode.entries.lastIndex) {
                Box(
                    Modifier
                        .width(.5.dp)
                        .fillMaxHeight(.48f)
                        .background(Color.White.copy(alpha = .055f))
                )
            }
        }
    }
}
