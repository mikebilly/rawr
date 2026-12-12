package com.rawr.camera.ui.viewfinder

import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.DpSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.zIndex
import com.rawr.camera.architecture.ActivateSpotAe
import com.rawr.camera.architecture.CancelSelfTimer
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CloseFocusSelector
import com.rawr.camera.architecture.FocusAt
import com.rawr.camera.architecture.PickWhiteBalanceAt
import com.rawr.camera.architecture.ToggleMonitorPanel
import com.rawr.camera.architecture.ToggleWhiteBalancePanel
import com.rawr.camera.architecture.ToggleAspectPanel
import com.rawr.camera.model.*
import com.rawr.camera.ui.CaptureDimens
import com.rawr.camera.ui.CapturePreview
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.LocalCaptureHaptics
import com.rawr.camera.ui.controls.RulerPanel
import com.rawr.camera.ui.controls.DragGrip
import com.rawr.camera.ui.drawers.MonitoringPalette
import com.rawr.camera.ui.drawers.WhiteBalancePalette
import com.rawr.camera.ui.drawers.AspectPalette
import com.rawr.camera.ui.verticalSwipes

@Composable
internal fun CaptureViewfinder(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    preview: CapturePreview,
    modifier: Modifier,
    /**
     * Top-centered frame for controls and modal palettes (the photo 3:4 frame).
     * Keeps their geometry identical across modes and video resolutions when
     * the viewfinder box itself is taller. Null = this box.
     */
    slotFrame: DpSize? = null,
    quick: ViewfinderQuickState = ViewfinderQuickState(),
    showControls: Boolean = true,
    /** The parameter buttons are in the tray: the preview shows none, but taps on it still close the focus selector. */
    controlsInTray: Boolean = false,
    /** The exposure sliders, when they lie over the bottom of the viewfinder (under the scrubbers, if those show). */
    sliders: (@Composable () -> Unit)? = null,
    /** The look strip: the topmost row of what lies over the bottom of the viewfinder. */
    lookStrip: (@Composable () -> Unit)? = null,
    /** The lens row, when it lies over the bottom of the viewfinder; [lensesFirst] puts it above the controls. */
    lenses: (@Composable () -> Unit)? = null,
    lensesFirst: Boolean = true,
    /** Applied to the scrubbers, so a row dragged from here can be told apart from the image under it. */
    scrubbersModifier: Modifier = Modifier,
    /** Show the drag grip on the scrubbers (while customizing). */
    grips: Boolean = false,
    onParamScrub: ((RulerPanel) -> Unit)? = null,
    onPullProgress: ((Float?) -> Unit)? = null,
    onPullDown: (() -> Unit)? = null,
    onSwipeUp: (() -> Unit)? = null
) {
    val haptics = LocalCaptureHaptics.current
    Box(
        modifier
            .background(Color(0xFF263039))
            .testTag(CaptureTestTags.VIEWFINDER)
            .semantics { contentDescription = "Camera viewfinder" },
        contentAlignment = Alignment.Center
    ) {
        preview.content(Modifier.matchParentSize())
        if (!preview.nativeContent) {
            MonitoringOverlay(state.armedOverlays, state.falseColorManual, Modifier.matchParentSize())
        }
        GridOverlay(state.grid, Modifier.matchParentSize(), clearCenter = quick.levelMeterEnabled)
        if (quick.levelMeterEnabled) LevelMeterOverlay(Modifier.matchParentSize())

        var viewfinderSize by remember { mutableStateOf(androidx.compose.ui.unit.IntSize.Zero) }
        // Focus selector swaps the bottom slot to focus controls instead of
        // overlaying them. Monitor/render/white-balance palettes remain modal.
        val focusOnly =
            (showControls || controlsInTray) && state.focus.selectorOpen && !state.monitorPanelOpen &&
                !state.whiteBalancePanelOpen && !state.aspectPanelOpen
        val modalOpen = state.monitorPanelOpen || state.whiteBalancePanelOpen || state.aspectPanelOpen
        val popupOpen = focusOnly || modalOpen
        Box(
            Modifier
                .matchParentSize()
                .onSizeChanged { viewfinderSize = it }
                .then(
                    if (!popupOpen) {
                        Modifier.pointerInput(state.orientation, state.exposureControl.mode, state.whiteBalancePickArmed) {
                            detectTapGestures(
                                onTap = { offset ->
                                    if (viewfinderSize.width > 0 && viewfinderSize.height > 0) {
                                        haptics.selection()
                                        val point = offset.toNormalized(viewfinderSize)
                                        dispatch(if (state.whiteBalancePickArmed) PickWhiteBalanceAt(point) else FocusAt(point))
                                    }
                                },
                                onLongPress = { offset ->
                                    if (state.exposureControl.mode == ExposureMode.Auto &&
                                        viewfinderSize.width > 0 && viewfinderSize.height > 0
                                    ) {
                                        haptics.longPress()
                                        dispatch(ActivateSpotAe(offset.toNormalized(viewfinderSize)))
                                    }
                                }
                            )
                        }
                    } else {
                        Modifier
                    }
                )
                .then(
                    if (!popupOpen && (onPullDown != null || onSwipeUp != null)) {
                        Modifier.verticalSwipes(onPullProgress, onPullDown, onSwipeUp)
                    } else Modifier
                )
        )

        ScopeLayer(state, dispatch, preview)
        if (state.whiteBalancePickArmed) {
            Box(
                Modifier.align(Alignment.TopCenter).padding(top = 56.dp)
                    .background(Color(0x99000000), androidx.compose.foundation.shape.RoundedCornerShape(8.dp))
                    .padding(horizontal = 10.dp, vertical = 6.dp)
                    .testTag(CaptureTestTags.WB_PICK_HINT)
            ) {
                com.rawr.camera.ui.CaptureText("Tap something truly white or grey (not a cream wall)", size = 12, orientation = state.orientation)
            }
        }
        Box(Modifier.matchParentSize().then(if (popupOpen) Modifier else Modifier.zIndex(2f))) {
            if (preview.nativeContent) preview.faceOverlay() else FaceBoxes(state.faceDetections)
            AfTarget(state, dispatch)
            SpotAeTarget(state, dispatch)
        }

        // Wrapper stays a direct child so the focus-only zIndex still lifts the
        // slot above the z20 dismiss scrim, and modal palettes still cover it.
        val controlFrameModifier = Modifier
            .align(Alignment.TopCenter)
            .then(if (slotFrame != null) Modifier.size(slotFrame) else Modifier.matchParentSize())
        Box(
            controlFrameModifier
                .then(if (focusOnly) Modifier.zIndex(21f) else Modifier)
        ) {
            if (showControls || sliders != null || lenses != null || lookStrip != null) Column(
                Modifier.align(Alignment.BottomCenter).fillMaxWidth().padding(bottom = CaptureDimens.ViewfinderBottomPadding)
            ) {
                @Composable
                fun LensRow() {
                    if (lenses != null) Box(Modifier.fillMaxWidth().pointerInput(Unit) { detectTapGestures(onTap = {}) }) { lenses() }
                }
                if (lookStrip != null) Box(Modifier.fillMaxWidth()) { lookStrip() }
                if (lensesFirst) LensRow()
                if (showControls) Box(Modifier.fillMaxWidth().then(scrubbersModifier)) {
                    ViewfinderBottomSlot(
                        state = state,
                        dispatch = dispatch,
                        modifier = Modifier.fillMaxWidth().padding(horizontal = CaptureDimens.ViewfinderHorizontalPadding),
                        onParamScrub = onParamScrub
                    )
                    if (grips) DragGrip(Modifier.align(Alignment.TopCenter).offset(y = (-9).dp))
                }
                if (sliders != null) Box(
                    Modifier.fillMaxWidth().pointerInput(Unit) { detectTapGestures(onTap = {}) }
                ) { sliders() }
                if (!lensesFirst) LensRow()
            }
        }

        if (popupOpen) {
            // Focus bottom controls sit above the scrim (z21 vs z20) so they stay
            // interactive; taps on the image area still dismiss. Modal palettes
            // keep full coverage.
            Box(
                Modifier
                    .matchParentSize()
                    .zIndex(20f)
                    .pointerInput(
                        state.focus.selectorOpen,
                        state.monitorPanelOpen,
                        state.whiteBalancePanelOpen,
                        state.aspectPanelOpen
                    ) {
                        detectTapGestures(
                            onTap = {
                                if (state.focus.selectorOpen) dispatch(CloseFocusSelector)
                                if (state.monitorPanelOpen) dispatch(ToggleMonitorPanel)
                                if (state.whiteBalancePanelOpen) dispatch(ToggleWhiteBalancePanel)
                                if (state.aspectPanelOpen) dispatch(ToggleAspectPanel)
                            }
                        )
                    }
            )
        }
        if (modalOpen) {
            // Palettes share the photo control frame, even when the video preview
            // bleeds below it. Keep the wrapper above the full-preview dismiss scrim.
            Box(controlFrameModifier.zIndex(21f)) {
                val paletteModifier = Modifier.align(Alignment.BottomCenter)
                    .padding(horizontal = 10.dp, vertical = 10.dp).widthIn(max = 380.dp).fillMaxWidth()
                if (state.monitorPanelOpen) {
                    MonitoringPalette(state, dispatch, { dispatch(ToggleMonitorPanel) }, paletteModifier)
                } else if (state.aspectPanelOpen) {
                    AspectPalette(state, dispatch, { dispatch(ToggleAspectPanel) }, paletteModifier)
                } else {
                    WhiteBalancePalette(state, dispatch, { dispatch(ToggleWhiteBalancePanel) }, paletteModifier)
                }
            }
        }
        if (state.captureFlash) Box(Modifier.matchParentSize().background(Color.White.copy(alpha = .12f)))
        Box(controlFrameModifier.zIndex(3f)) {
            if (state.capabilities.lensUnavailable) {
                LensUnavailableNotice(state.orientation, Modifier.align(Alignment.Center))
            } else if (state.capabilities.profileError.isNotEmpty()) {
                ProfileErrorNotice(state.capabilities.profileError, state.orientation, Modifier.align(Alignment.Center))
            }
            // One status pill for every capture wait, in one place: moving it
            // while it fades out left an empty pill behind.
            CaptureStatusNotice(
                longExposure = state.longExposure,
                holdActive = state.bracketHoldActive,
                restoringPreview = state.restoringPreview,
                stacked = state.experimentalMultiframeEnabled && state.captureMode == CaptureMode.Photo,
                orientation = state.orientation,
                modifier = Modifier.align(Alignment.TopCenter).padding(top = 56.dp),
                fullSizeBinnedStills = state.fullSizeBinnedStills,
                fullSizeBurstsToSingle = state.fullSizeBurstsToSingle
            )
        }
        state.selfTimerRemainingMs?.let { remaining ->
            SelfTimerCountdownOverlay(
                remainingMs = remaining,
                orientation = state.orientation,
                onCancel = {
                    haptics.selection()
                    dispatch(CancelSelfTimer)
                },
                modifier = Modifier.matchParentSize().zIndex(3f)
            )
        }
    }
}

/**
 * Viewfinder bottom slot: the scrubbable ISO · SS · EV · WB · AF row, or the focus controls while the focus
 * selector is open. Anchored to the bottom of the photo 3:4 frame inside the viewfinder box, so its position is
 * identical across capture modes and video resolutions.
 */
@Composable
internal fun ViewfinderBottomSlot(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier,
    onParamScrub: ((RulerPanel) -> Unit)? = null
) {
    Column(modifier) {
        if (state.focus.selectorOpen) {
            // Same slot, same height: the focus mode buttons and MF rail replace the row.
            FocusBottomControls(state, dispatch, Modifier.fillMaxWidth())
        } else {
            ViewfinderParamRow(
                state = state,
                dispatch = dispatch,
                modifier = Modifier.fillMaxWidth().pointerInput(Unit) {
                    // Plain taps between the buttons must not fall through to tap-to-focus.
                    detectTapGestures(onTap = {})
                },
                onScrub = onParamScrub
            )
        }
    }
}

private fun Offset.toNormalized(size: androidx.compose.ui.unit.IntSize) = NormalizedPoint(
    x = x / size.width,
    y = y / size.height
)
