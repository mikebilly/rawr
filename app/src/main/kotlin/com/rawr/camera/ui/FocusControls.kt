package com.rawr.camera.ui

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
import androidx.compose.ui.graphics.graphicsLayer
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
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.rawr.camera.architecture.CancelSpotAe
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.ClearAutofocus
import com.rawr.camera.architecture.FinishSpotAeMove
import com.rawr.camera.architecture.MoveSpotAe
import com.rawr.camera.architecture.OpenFocusSelector
import com.rawr.camera.architecture.Refocus
import com.rawr.camera.architecture.SetFocusMode
import com.rawr.camera.integration.tofDistanceForFocus
import com.rawr.camera.architecture.SetManualFocus
import androidx.compose.ui.draw.clipToBounds
import com.rawr.camera.model.*
import kotlin.math.roundToInt

/** Rawr 17U fork: the viewfinder's digital zoom (DigitalZoomSettings); the markers sit where their point shows. */
internal val LocalViewfinderZoom = androidx.compose.runtime.compositionLocalOf { 1f }

private fun NormalizedPoint.shownAt(zoom: Float): NormalizedPoint =
    if (zoom <= 1.001f) this else NormalizedPoint(x = .5f + (x - .5f) * zoom, y = .5f + (y - .5f) * zoom)

@Composable
internal fun AfTarget(state: CaptureUiState, dispatch: CaptureDispatch) {
    if (!state.capabilities.tapAfSupported) return
    // Full auto shows no box: the reticle only exists while a tap-AF request
    // is outstanding (Settling/Settled/Failed). Retapping it returns to
    // continuous AF; auto-dismiss does the same after a few seconds. MF has
    // no focus point (the lens sits at a distance), so the box goes too.
    if (state.focus.status == TargetStatus.Hidden || state.focus.mode == FocusMode.Mf) return
    val haptics = LocalCaptureHaptics.current
    val target = state.focus.target.shownAt(LocalViewfinderZoom.current)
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
                    "L",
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
    // Rawr 17U fork: with the digital zoom the boxes are scaled about the centre, like the picture.
    val zoom = LocalViewfinderZoom.current
    fun zx(v: Float) = if (zoom <= 1.001f) v else .5f + (v - .5f) * zoom
    BoxWithConstraints(
        Modifier
            .fillMaxSize()
            .clipToBounds()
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
                        topLeft = Offset(size.width * zx(face.eyeX!!) - side / 2, size.height * zx(face.eyeY!!) - side / 2),
                        size = androidx.compose.ui.geometry.Size(side, side),
                        style = androidx.compose.ui.graphics.drawscope.Stroke(2.dp.toPx())
                    )
                }
            }
            Box(
                Modifier
                    .offset(x = maxWidth * zx(face.x), y = maxHeight * zx(face.y))
                    .size(width = maxWidth * face.w * zoom.coerceAtLeast(1f), height = maxHeight * face.h * zoom.coerceAtLeast(1f))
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
    val zoom = LocalViewfinderZoom.current
    val shown = state.spotAe.target.shownAt(zoom)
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
                .offset(x = maxWidth * shown.x - 26.dp, y = maxHeight * shown.y - 26.dp)
                // 52dp gesture target around the 44dp visual target makes dragging reliable
                // without making the AE graphic visually larger than the prototype.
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
                }.pointerInput(surfaceSize, zoom) {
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
                                        x = dragTarget.x + drag.x / surfaceSize.width / zoom,
                                        y = dragTarget.y + drag.y / surfaceSize.height / zoom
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
                Text(
                    "AE",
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
    // The laser ToF distance, where the phone has one (rear cameras): a cell that focuses there.
    val aux = LocalAuxSensors.current?.collectAsStateWithLifecycle()?.value
    val tof = tofDistanceForFocus(aux, state.focus, state.capabilities.manualFocus)?.let { mm ->
        tofFocusNormalized(mm, state.capabilities.manualFocus)?.let { TofFocus(mm, it) }
    }
    Column(modifier, verticalArrangement = Arrangement.spacedBy(CaptureDimens.ControlGap)) {
        FocusModeSelector(
            selected = state.focus.mode,
            mfSupported = state.capabilities.manualFocus.supported,
            orientation = state.orientation,
            dispatch = dispatch,
            tof = tof,
            modifier = Modifier.fillMaxWidth().height(CaptureDimens.QuickRowHeight)
        )
        MfExposureScrub(state, dispatch, Modifier.fillMaxWidth())
    }
}

/** Where the laser ToF sees the subject, and the MF position that focuses there. */
internal data class TofFocus(val distanceMm: Float, val normalized: Float)

/**
 * The MF position (native scale: 0 = closest, 1 = ∞) for a laser ToF distance, or null when it cannot
 * be used: no distance, or a lens whose focus distance is not calibrated in diopters. Closer than the
 * lens can focus lands on its closest position.
 */
internal fun tofFocusNormalized(distanceMm: Float?, capability: ManualFocusCapability): Float? {
    if (distanceMm == null || !distanceMm.isFinite() || distanceMm <= 0f) return null
    if (!capability.supported || !capability.distanceReadoutTrustworthy) return null
    val normalized = mfNormalizedFromDiopters(1000f / distanceMm, capability.minimumFocusDistance) ?: return null
    return normalized.coerceIn(capability.minNormalized, capability.maxNormalized)
}

/** Short label for the ToF cell: centimetres under a metre, then one decimal. */
internal fun tofFocusLabel(distanceMm: Float): String =
    if (distanceMm < 1000f) "TOF ${(distanceMm / 10f).roundToInt()}cm"
    else "TOF %.1fm".format(java.util.Locale.ROOT, distanceMm / 1000f)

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
    tof: TofFocus? = null,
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
                    if (mode == FocusMode.AfLock) "AF LOCK" else mode.name.uppercase(),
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
            if (i != FocusMode.entries.lastIndex || tof != null) {
                Box(
                    Modifier
                        .width(.5.dp)
                        .fillMaxHeight(.48f)
                        .background(Color.White.copy(alpha = .055f))
                )
            }
        }
        // Not a mode: a one-shot MF move to the laser ToF distance (SetManualFocus enters MF).
        if (tof != null) {
            val label = tofFocusLabel(tof.distanceMm)
            // The distance updates ten times a second: the tap reads the latest without restarting the gesture.
            val latestTof by rememberUpdatedState(tof)
            Box(
                Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .testTag(CaptureTestTags.FOCUS_TOF)
                    .pointerInput(Unit) {
                        detectTapGestures {
                            haptics.selection()
                            dispatch(SetManualFocus(latestTof.normalized))
                        }
                    }
                    .semantics {
                        contentDescription = "Focus at the laser distance, $label"
                        role = Role.Button
                        onClick {
                            haptics.selection()
                            dispatch(SetManualFocus(latestTof.normalized))
                            true
                        }
                    },
                contentAlignment = Alignment.Center
            ) {
                // Turned upright in landscape the label runs along the bar's height: "TOF 1.1m" on one line
                // ran past the screen edge (17U), two lines of at most four characters fit.
                Text(
                    if (orientation == Orientation.Landscape) label.replaceFirst(' ', '\n') else label,
                    color = Color.White.copy(alpha = .72f),
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.SemiBold,
                    fontSize = 10.sp,
                    lineHeight = 11.sp,
                    textAlign = TextAlign.Center,
                    modifier = Modifier.uprightInLandscape(orientation)
                )
            }
        }
    }
}

/** Rail share at each end that snaps a tap to NEAR / ∞. */
private const val MF_RAIL_END_ZONE = .06f
/** Drag positions this close to a ladder anchor snap onto it. */
private const val MF_RAIL_ANCHOR_SNAP = .015f

/**
 * Manual-focus rail using the exact same reference-rail visuals as the
 * EV/ISO/Shutter scrubs ([ReferenceExposureRail], [ExposureRailMarks]).
 * Drag is continuous and relative: the gesture starts at the current lens
 * distance and applies deltas, so there is no jump to the finger position.
 */
@Composable
private fun MfExposureScrub(state: CaptureUiState, dispatch: CaptureDispatch, modifier: Modifier = Modifier) {
    val haptics = LocalCaptureHaptics.current
    val capability = state.capabilities.manualFocus
    // The rail stays interactive outside MF: touching it auto-enters MF
    // (controller flips the mode on SetManualFocus). Only truly disabled when
    // the camera has no manual focus.
    val interactive = capability.supported
    val mf = state.focus.mfNormalized
    val latestMf by rememberUpdatedState(mf)
    val latestInMf by rememberUpdatedState(state.focus.mode == FocusMode.Mf)
    // Drag base when auto-entering from AF: the live lens position, so the first
    // movement continues from current focus instead of jumping to a stale value.
    val latestEntryBase by rememberUpdatedState(
        state.focus.appliedFocusDiopters?.let {
            mfNormalizedFromDiopters(it, capability.minimumFocusDistance)
        } ?: mf
    )
    val readout = state.focusDistanceLabel()
    val ladder = FocusLadder.forCapability(capability)

    var railWidthPx by remember { mutableIntStateOf(1) }
    var rawTrackOffsetPx by remember { mutableFloatStateOf(0f) }
    var dragging by remember { mutableStateOf(false) }
    var dragStartValue by remember { mutableFloatStateOf(mf) }
    var accumulatedPx by remember { mutableFloatStateOf(0f) }
    var lastAnchor by remember { mutableStateOf<FocusAnchor?>(null) }
    val animatedTrackOffsetPx by animateFloatAsState(
        targetValue = if (dragging) rawTrackOffsetPx else 0f,
        animationSpec = if (dragging) snap() else spring(dampingRatio = .78f, stiffness = 720f),
        label = "mf-track-snap"
    )
    // Same inverted presentation as the exposure rails: dragging right moves toward
    // far/∞ while the numbered scale travels left underneath the fixed center index.
    val renderedTrackOffsetPx = -(if (dragging) rawTrackOffsetPx else animatedTrackOffsetPx)

    // Detents fire when landing on a ladder anchor (NEAR / hyperfocal / ∞),
    // the same stops the compact focus button snaps to.
    fun setFocus(value: Float) {
        if (!interactive) return
        val clamped = value.coerceIn(capability.minNormalized, capability.maxNormalized)
        val anchor = ladder?.anchorNear(clamped, MF_RAIL_ANCHOR_SNAP)
        if (anchor?.anchor != lastAnchor) {
            lastAnchor = anchor?.anchor
            if (anchor != null) haptics.detent()
        }
        dispatch(SetManualFocus(anchor?.normalized ?: clamped))
    }

    fun elasticVisual(accumulated: Float, start: Float, widthPx: Float): Float {
        if (widthPx <= 0f) return 0f
        val unclamped = start + accumulated / widthPx
        val clamped =
            unclamped.coerceIn(capability.minNormalized, capability.maxNormalized)
        val inRangePx = (clamped - start) * widthPx
        val overshoot = accumulated - inRangePx
        return inRangePx + overshoot * .18f
    }

    Box(
        modifier
            .height(CaptureDimens.ExposureControlHeight)
            .testTag(CaptureTestTags.FOCUS_SCRUB)
            .clip(RoundedCornerShape(CaptureDimens.ExposureCornerRadius))
            .captureControlSurface(
                shape = RoundedCornerShape(CaptureDimens.ExposureCornerRadius),
                textureStrength = .9f
            )
            .then(if (interactive) Modifier else Modifier.graphicsLayer(alpha = .45f))
            .then(
                if (interactive) {
                    Modifier.pointerInput(railWidthPx) {
                        detectTapGestures(
                            onTap = { offset ->
                                if (railWidthPx > 0) {
                                    val fraction = offset.x / railWidthPx
                                    setFocus(
                                        when {
                                            fraction >= 1f - MF_RAIL_END_ZONE -> 1f
                                            fraction <= MF_RAIL_END_ZONE -> 0f
                                            else -> fraction
                                        }
                                    )
                                }
                            }
                        )
                    }
                } else {
                    Modifier
                }
            )
            .then(
                if (interactive) {
                    Modifier.pointerInput(railWidthPx) {
                        detectDragGestures(
                            onDragStart = {
                                dragging = true
                                // Auto-enter base: live lens position when coming
                                // from AF, current value when already in MF.
                                // Mode is read via updated-state because this
                                // pointerInput block does not restart on mode taps.
                                dragStartValue =
                                    if (latestInMf) latestMf else latestEntryBase
                                accumulatedPx = 0f
                                rawTrackOffsetPx = 0f
                                lastAnchor = ladder?.anchorNear(dragStartValue, MF_RAIL_ANCHOR_SNAP)?.anchor
                            },
                            onDrag = { change, drag ->
                                change.consume()
                                if (railWidthPx > 0) {
                                    accumulatedPx += drag.x
                                    setFocus(dragStartValue + accumulatedPx / railWidthPx)
                                    rawTrackOffsetPx =
                                        elasticVisual(accumulatedPx, dragStartValue, railWidthPx.toFloat())
                                }
                            },
                            onDragEnd = {
                                dragging = false
                                rawTrackOffsetPx = 0f
                            },
                            onDragCancel = {
                                dragging = false
                                rawTrackOffsetPx = 0f
                            }
                        )
                    }
                } else {
                    Modifier
                }
            )
            .onSizeChanged { railWidthPx = it.width.coerceAtLeast(1) }
            .semantics {
                contentDescription =
                    "Manual focus scrub. $readout. ${if (state.orientation == Orientation.Portrait) "Right" else "Up"} is far. Drag or tap to focus manually."
            }
    ) {
        ReferenceExposureRail(
            title = "FOCUS",
            current = readout,
            previous = "NEAR",
            next = "∞",
            atMinimum = mf <= capability.minNormalized + 1e-6f,
            atMaximum = mf >= capability.maxNormalized - 1e-6f,
            trackOffsetPx = renderedTrackOffsetPx,
            modifier = Modifier.matchParentSize()
        )
    }
}
