package com.rawr.camera.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.calculateZoom
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.gestures.detectVerticalDragGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.DpSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.zIndex
import com.rawr.camera.architecture.ActivateSpotAe
import com.rawr.camera.architecture.CancelSelfTimer
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CaptureFilmEvent
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.architecture.CloseFocusSelector
import com.rawr.camera.architecture.FocusAt
import com.rawr.camera.architecture.PickWhiteBalanceAt
import com.rawr.camera.architecture.ToggleMonitorPanel
import com.rawr.camera.architecture.ToggleWhiteBalancePanel
import com.rawr.camera.model.*

@Composable
internal fun CaptureViewfinder(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    preview: CapturePreview,
    renderProfiles: RenderProfileQuickState,
    onSelectRenderProfile: (com.rawr.camera.model.RenderProfileSelection) -> Unit,
    modifier: Modifier,
    /**
     * Top-centered frame for controls and modal palettes (the photo 3:4 frame).
     * Keeps their geometry identical across modes and video resolutions when
     * the viewfinder box itself is taller. Null = this box.
     */
    slotFrame: DpSize? = null,
    /**
     * Rawr 17U fork: false when the layout draws the bottom slot itself, under the picture (CaptureLayout,
     * ValuesBelowPicture); this box then holds no exposure row.
     */
    bottomSlotInside: Boolean = true,
    /** Video mode hides the film strip (tonemap strip stays); film engine itself is untouched. */
    forceTonemapStrip: Boolean = false,
    /** Forces the compact strip content (used by the video overlay regardless of layout). */
    forceCompact: Boolean = false,
    filmQuick: FilmSimQuickState? = null,
    onFilmEvent: (CaptureFilmEvent) -> Unit = {},
    quick: ViewfinderQuickState = ViewfinderQuickState(),
    onQuickEvent: (CaptureQuickEvent) -> Unit = {}
) {
    val haptics = LocalCaptureHaptics.current
    val spotMeter = SpotMeterFollowsFocus(state, quick, dispatch)
    val latestSpotMeter by androidx.compose.runtime.rememberUpdatedState(spotMeter)
    Box(
        modifier
            .background(Color(0xFF1E1E1E))
            .testTag(CaptureTestTags.VIEWFINDER)
            .semantics { contentDescription = "Camera viewfinder" },
        contentAlignment = Alignment.Center
    ) {
        preview.content(Modifier.matchParentSize())
        if (!preview.nativeContent) {
            MonitoringOverlay(state.armedOverlays, state.falseColorManual, Modifier.matchParentSize())
        }
        GridOverlay(state.grid, Modifier.matchParentSize(), clearCenter = quick.levelMeterEnabled)
        FilmCompareOverlay(Modifier.matchParentSize())
        // Rawr 17U fork: the front camera (picture-in-picture or dual) in video, not in RAW video.
        if (state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec != com.rawr.camera.video.VideoCodecSettings.Codec.Raw) {
            // Above the picture, under the viewfinder's own overlays; the FRONT button is in the top bar.
            com.rawr.camera.video.FrontPipOverlay(
                locked = quick.locked, accent = CaptureColors.Accent,
                pictureAspect = if (state.videoResolution == com.rawr.camera.video.VideoResolutionMode.OPEN_GATE) 4f / 3f else 16f / 9f,
                cropAspect = state.videoAspect.let { if (it.num > 0 && it.den > 0) it.num.toFloat() / it.den else 0f },
                deviceRotation = preview.deviceRotationDegrees,
                modifier = Modifier.align(Alignment.TopStart).zIndex(1f))
        }
        if (quick.levelMeterEnabled) LevelMeterOverlay(Modifier.matchParentSize())

        var viewfinderSize by remember { mutableStateOf(androidx.compose.ui.unit.IntSize.Zero) }
        // Focus selector swaps the bottom slot to focus controls instead of
        // overlaying them. Monitor/render/white-balance palettes remain modal.
        val focusOnly =
            state.focus.selectorOpen && !state.monitorPanelOpen &&
                !state.whiteBalancePanelOpen
        // Rawr 17U fork: the eye opens the top sheet on MONITOR (below), not a modal palette.
        val modalOpen = state.whiteBalancePanelOpen
        // Rawr 17U fork: the WB strip and the FILM/LOOK sheet share the space above the exposure row, so the one
        // opened last closes the other (the LOOK button sits below the dismiss scrim and never closed WB).
        val lookSheetOpen = LookSheetState.open
        androidx.compose.runtime.LaunchedEffect(lookSheetOpen) {
            if (lookSheetOpen) DockLayout.claim("look")
            if (lookSheetOpen && state.whiteBalancePanelOpen) dispatch(ToggleWhiteBalancePanel)
            if (lookSheetOpen) TeleZoomSheetState.open = false
        }
        androidx.compose.runtime.LaunchedEffect(state.whiteBalancePanelOpen) {
            if (state.whiteBalancePanelOpen) LookSheetState.open = false
            if (state.whiteBalancePanelOpen) TeleZoomSheetState.open = false
        }
        // The rail shares the right edge with the compact scopes; keep it below them.
        val density = LocalDensity.current
        val railTopLimit = with(density) {
            val bottom = rightScopeBottom(
                viewfinderSize.width.toDp(), viewfinderSize.height.toDp(),
                state.orientation == Orientation.Landscape, state.activeScopes.size,
                preview.deviceRotationDegrees, topCorner = PanelPlace.sideways
            )
            if (bottom > 0.dp) bottom + 6.dp else 0.dp
        }
        val popupOpen = focusOnly || modalOpen
        // Rawr 17U fork: digital zoom, GCam style (settings/model/DigitalZoomSettings.kt): a pinch crops the lens in
        // use, 1x to 28x. Taps for focus, spot AE and the WB pick map back through the crop.
        val pinchOn by com.rawr.camera.settings.model.DigitalZoomSettings.enabled.collectAsState()
        val zooms by com.rawr.camera.settings.model.DigitalZoomSettings.zooms.collectAsState()
        // Video too (HEVC / APV), not RAW video; set before recording and fixed while it records (the recording reads
        // it at its start).
        val rawVideo = state.captureMode == CaptureMode.Video &&
            com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
        val zoomApplies = pinchOn && !rawVideo
        val recordingNow = state.captureMode == CaptureMode.Video && quick.locked
        // Rawr 17U fork: with "Pinch while recording" the recording follows the zoom, so the pinch stays.
        val pinchRecording by com.rawr.camera.settings.model.DigitalZoomSettings.whileRecording.collectAsState()
        val pinchActive = zoomApplies && (!recordingNow || pinchRecording)
        val digitalZoom = if (zoomApplies) zooms[state.selectedLensId] ?: 1f else 1f
        val latestZoom by rememberUpdatedState(digitalZoom)
        val latestLens by rememberUpdatedState(state.selectedLensId)
        var quickPanelOpen by remember { mutableStateOf(false) }
        // Dock layout: one thing at a time over the picture's foot (DockLayout.claim).
        androidx.compose.runtime.LaunchedEffect(quickPanelOpen) { if (quickPanelOpen) DockLayout.claim("view") }
        val dockFocus = DockLayout.focus
        androidx.compose.runtime.LaunchedEffect(dockFocus) {
            if (DockLayout.on && dockFocus.isNotEmpty()) {
                if (dockFocus != "view") quickPanelOpen = false
                if (dockFocus != "look" && DockLayout.active) LookSheetState.open = false
            }
        }
        var sheetTab by remember { mutableStateOf(QuickSheetTab.Exposure) }
        var sheetHeightPx by remember { mutableStateOf(0) }
        var bottomStackPx by remember { mutableStateOf(0) }
        val swipePx = with(LocalDensity.current) { 48.dp.toPx() }
        // Rawr 17U fork: opening needs a longer swipe that starts in the top third, so a drag to frame or focus
        // no longer opens the sheet by accident.
        val openSwipePx = with(LocalDensity.current) { 96.dp.toPx() }
        // The eye button: open the sheet on MONITOR (or close it if MONITOR is showing), then clear the flag.
        LaunchedEffect(state.monitorPanelOpen) {
            if (state.monitorPanelOpen) {
                if (quickPanelOpen && sheetTab == QuickSheetTab.Monitor) {
                    quickPanelOpen = false
                } else {
                    sheetTab = QuickSheetTab.Monitor
                    quickPanelOpen = true
                }
                dispatch(ToggleMonitorPanel)
            }
        }
        Box(
            Modifier
                .matchParentSize()
                .onSizeChanged { viewfinderSize = it }
                .then(
                    if (!popupOpen) {
                        Modifier.pointerInput(pinchActive) {
                            if (!pinchActive) return@pointerInput
                            // Two fingers: zoom. Seen before the drag and tap detectors (Initial pass) and consumed,
                            // so a pinch neither opens the top sheet nor focuses.
                            awaitEachGesture {
                                awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
                                do {
                                    val event = awaitPointerEvent(PointerEventPass.Initial)
                                    if (event.changes.count { it.pressed } >= 2) {
                                        val factor = event.calculateZoom()
                                        if (factor != 1f && factor.isFinite()) {
                                            val max = com.rawr.camera.settings.model.DigitalZoomSettings.MAX
                                            val before = com.rawr.camera.settings.model.DigitalZoomSettings.zoomOf(latestLens)
                                            val after = (before * factor).coerceIn(1f, max)
                                            com.rawr.camera.settings.model.DigitalZoomSettings.set(latestLens, after)
                                            // A click at each whole step and at both ends.
                                            if (kotlin.math.floor(before) != kotlin.math.floor(after) ||
                                                (after == 1f && before > 1f) || (after == max && before < max)
                                            ) haptics.detent()
                                        }
                                        event.changes.forEach { it.consume() }
                                    }
                                } while (event.changes.any { it.pressed })
                                // A pinch that ends under 1.05x goes back to 1x (no "1.0x" chip over a 3% crop).
                                if (com.rawr.camera.settings.model.DigitalZoomSettings.zoomOf(latestLens) < 1.05f)
                                    com.rawr.camera.settings.model.DigitalZoomSettings.set(latestLens, 1f)
                            }
                        }.pointerInput(swipePx, openSwipePx, state.orientation) {
                            // Swipe down from the top third opens the top sheet, swipe up closes it. In landscape
                            // "down" as the phone is held runs from the screen's right edge to the left.
                            val landscape = state.orientation == Orientation.Landscape
                            var travel = 0f
                            var fromTop = false
                            val onStart = { start: Offset ->
                                travel = 0f
                                fromTop = if (landscape) start.x > size.width * 2f / 3f else start.y < size.height / 3f
                            }
                            val onDrag = { change: androidx.compose.ui.input.pointer.PointerInputChange, d: Float ->
                                    travel += d
                                    if (fromTop && travel > openSwipePx && !quickPanelOpen) {
                                        quickPanelOpen = true
                                        haptics.selection()
                                    } else if (travel < -swipePx && quickPanelOpen) {
                                        quickPanelOpen = false
                                        haptics.selection()
                                    }
                                    change.consume()
                            }
                            if (landscape) {
                                detectHorizontalDragGestures(
                                    onDragStart = onStart,
                                    onHorizontalDrag = { change, dx -> onDrag(change, -dx) }
                                )
                            } else {
                                detectVerticalDragGestures(
                                    onDragStart = onStart,
                                    onVerticalDrag = { change, dy -> onDrag(change, dy) }
                                )
                            }
                        }.pointerInput(state.orientation, state.exposureControl.mode, state.whiteBalancePickArmed) {
                            detectTapGestures(
                                onTap = { offset ->
                                    // Rawr 17U fork (Dec 19, vlook2: a Spot tap that did not move the AE circle): each
                                    // tap logged, so a test round shows what it did.
                                    android.util.Log.i("RawrTap", "VIEWFINDER_TAP x=${offset.x.toInt()} y=${offset.y.toInt()} " +
                                        "panelOpen=$quickPanelOpen spot=$latestSpotMeter wbPick=${state.whiteBalancePickArmed}")
                                    if (quickPanelOpen) {
                                        quickPanelOpen = false  // a tap outside the panel only closes it
                                        return@detectTapGestures
                                    }
                                    if (viewfinderSize.width > 0 && viewfinderSize.height > 0) {
                                        haptics.selection()
                                        val point = offset.toNormalized(viewfinderSize).unzoomed(latestZoom)
                                        dispatch(if (state.whiteBalancePickArmed) PickWhiteBalanceAt(point) else FocusAt(point))
                                        if (!state.whiteBalancePickArmed && latestSpotMeter) dispatch(ActivateSpotAe(point))
                                    }
                                },
                                onLongPress = { offset ->
                                    if (state.exposureControl.mode == ExposureMode.Auto &&
                                        viewfinderSize.width > 0 && viewfinderSize.height > 0
                                    ) {
                                        haptics.longPress()
                                        dispatch(ActivateSpotAe(offset.toNormalized(viewfinderSize).unzoomed(latestZoom)))
                                    }
                                }
                            )
                        }
                    } else {
                        Modifier
                    }
                )
        )

        val scopeTopInset =
            if (quickPanelOpen && !popupOpen && state.orientation != Orientation.Landscape && sheetHeightPx > 0 && !DockLayout.rowActive)
                with(density) { sheetHeightPx.toDp() } + 6.dp
            else 0.dp
        // Landscape: the compact scope slides up its edge to stay above the bottom controls and an open sheet.
        val scopeBottomInset = with(density) {
            val frameHeight = slotFrame?.height ?: viewfinderSize.height.toDp()
            // bottomStackPx already includes the slot's bottom padding.
            // U6: the controls are beside the picture (PanelPlace): only the corner's margin.
            // Recording with the controls hidden: nothing covers the picture's end, the scopes go into its corner.
            if (PanelPlace.cleanRecording) 10.dp
            // Dock layout: the Fn row and a value's tape open over the picture's foot; what sits there (the NIGHT row, a
            // scope) moves up by their height.
            else if (PanelPlace.below) (viewfinderSize.height.toDp() - frameHeight).coerceAtLeast(0.dp) + 10.dp +
                (if (DockLayout.rowActive && DockLayout.fnOpen) CaptureDimens.TopBarHeight else 0.dp) +
                (if (DockLayout.rowActive && SliderBar.spec != null) 48.dp else 0.dp) +
                (if (DockLayout.rowActive && DockTray.spec != null) DockTray.Height else 0.dp)
            else (viewfinderSize.height.toDp() - frameHeight).coerceAtLeast(0.dp) + bottomStackPx.toDp() + 6.dp
        }
        // NIGHT STAR TRAILS (from apos-fandango's Rawr X14U): the trails so far over the picture during a run.
        NightTrailsLayer(Modifier.align(Alignment.TopCenter)
            .then(if (slotFrame != null) Modifier.size(slotFrame) else Modifier.matchParentSize()))
        // Rawr 17U fork: DRIVE on DOUBLE / DIPTYCH - the first photo's ghost, or the half frame's bounds.
        CombineLayer(state, Modifier.align(Alignment.TopCenter)
            .then(if (slotFrame != null) Modifier.size(slotFrame) else Modifier.matchParentSize()))
        ScopeLayer(state, dispatch, preview, scopeTopInset, scopeBottomInset)
        // Rawr 17U fork: NIGHT's plan, TIME and run (from apos-fandango's rawr-xiaomi14u).
        // Dock layout: the VIEW sheet opens over the picture's foot too (above the Fn row); NIGHT's row sits above it.
        val dockSheetLift = if (DockLayout.rowActive && quickPanelOpen && !popupOpen && state.orientation != Orientation.Landscape)
            with(density) { sheetHeightPx.toDp() } + 6.dp else 0.dp
        if (DockLayout.side && state.orientation == Orientation.Landscape) {
            // Dock, panel beside the picture: the NIGHT row along the picture's foot as held, laid out upright (its cells
            // stood one above the other on the picture's side); above what opens there (Fn row, tape, tray).
            val sideLift = (if (DockLayout.fnOpen) CaptureDimens.TopBarHeight else 0.dp) +
                (if (SliderBar.spec != null) 60.dp else 0.dp) + (if (DockTray.spec != null) DockTray.Height else 0.dp)
            Box(Modifier.align(Alignment.TopCenter).then(if (slotFrame != null) Modifier.size(slotFrame) else Modifier.matchParentSize())) {
                Box(Modifier.fillMaxSize().turnedPanel()) {
                    NightPanel(state.copy(orientation = Orientation.Portrait), dispatch,
                        Modifier.align(Alignment.BottomCenter).padding(bottom = 8.dp + sideLift))
                    BurstPanel(state.copy(orientation = Orientation.Portrait),
                        Modifier.align(Alignment.BottomCenter).padding(bottom = 8.dp + sideLift), dispatch = dispatch)
                }
            }
        } else {
            // Under the picture the row sits where the FILM sheet sits (6 dp off the picture's foot, not the scope's
            // 10 dp) and spans its width (Paulo, Dec 13).
            val rowLift = if (PanelPlace.below && !PanelPlace.cleanRecording) 4.dp else 0.dp
            val rowFill = state.orientation != Orientation.Landscape
            NightPanel(state, dispatch, Modifier.align(Alignment.BottomCenter)
                .padding(bottom = (scopeBottomInset + dockSheetLift - rowLift).coerceAtLeast(0.dp)), fill = rowFill)
            BurstPanel(state, Modifier.align(Alignment.BottomCenter)
                .padding(bottom = (scopeBottomInset + dockSheetLift - rowLift).coerceAtLeast(0.dp)), fill = rowFill, dispatch = dispatch)
        }
        // Rawr 17U fork: PANO's aiming overlay over the picture, its strip and the merge's progress at the foot.
        PanoLayer(state, dispatch, Modifier.matchParentSize(), bottomInset = scopeBottomInset + dockSheetLift)
        if (state.whiteBalancePickArmed) {
            androidx.compose.material3.Text(
                text = "Tap something truly white or grey (not a cream wall)",
                color = Color.White,
                modifier = Modifier
                    .align(Alignment.TopCenter)
                    .padding(top = 56.dp)
                    .background(Color(0x99000000))
                    .padding(horizontal = 10.dp, vertical = 6.dp)
            )
        }
        Box(Modifier.matchParentSize().then(if (popupOpen) Modifier else Modifier.zIndex(2f))) {
            CompositionLocalProvider(LocalViewfinderZoom provides digitalZoom) {
                if (preview.nativeContent) preview.faceOverlay() else FaceBoxes(state.faceDetections)
                AfTarget(state, dispatch)
                SpotAeTarget(state, dispatch)
            }
            // Rawr 17U fork: above the tap layer, so their keys take taps (the rest passes through).
            AutoTriggerBadge(Modifier.matchParentSize())  // AUTO TRIGGER armed (a tap turns it off)
            RackFocusBar(state, dispatch, Modifier.matchParentSize())  // RACK FOCUS (video, MF)
        }

        // Wrapper stays a direct child so the focus-only zIndex still lifts the
        // slot above the z20 dismiss scrim, and modal palettes still cover it.
        val controlFrameModifier = Modifier
            .align(Alignment.TopCenter)
            .then(if (slotFrame != null) Modifier.size(slotFrame) else Modifier.matchParentSize())
        // Rawr 17U fork: the digital zoom in use, at the bottom of the picture; a tap goes back to 1x.
        // Also on the tele that moves its optics (75-100 mm and on): its zoom changes without a crop, and the chip
        // went away there in the middle of a grip zoom (rayfon).
        val selectedLensForChip = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }
        val movableTele = com.rawr.camera.model.TeleOpticalZoom.supports(selectedLensForChip)
        if ((digitalZoom > 1.001f || movableTele) && !state.whiteBalancePanelOpen && !LookSheetState.open) {
            Box(controlFrameModifier.zIndex(2f), contentAlignment = Alignment.BottomCenter) {
                val zoomShape = CapturePalette.shape(14.dp)
                // Counted from the 1x, as the stock camera does (iG0Lka): on the 0.6 a 1.4x crop reads 0.8x, on the
                // tele at 100 mm it starts from 4.3x. A lens whose name holds no zoom (front) shows the crop alone.
                val lensBase = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }
                    ?.let { com.rawr.camera.model.TeleOpticalZoom.zoomBase(it, state.teleZoomMm) }
                val shownZoom = digitalZoom * (lensBase?.toFloat() ?: 1f)
                androidx.compose.material3.Text(
                    if (shownZoom < 10f) "%.1fx".format(java.util.Locale.ROOT, shownZoom)
                    else "%.0fx".format(java.util.Locale.ROOT, shownZoom),
                    color = CaptureFlat.text,
                    fontFamily = CaptureMono,
                    fontWeight = androidx.compose.ui.text.font.FontWeight.SemiBold,
                    fontSize = 13.sp,
                    modifier = Modifier
                        .padding(
                            bottom = if (bottomSlotInside) {
                                CaptureDimens.ViewfinderBottomPadding + StripDimens.ParamRowHeight + 14.dp
                            } else {
                                12.dp
                            }
                        )
                        .flatSheet(zoomShape)
                        .clickable(enabled = !recordingNow) {
                            haptics.selection()
                            com.rawr.camera.settings.model.DigitalZoomSettings.set(state.selectedLensId, 1f)
                        }
                        .testTag("digital_zoom_chip")
                        .padding(horizontal = 12.dp, vertical = 5.dp)
                        .uprightInLandscape(state.orientation)
                )
            }
        }
        if (bottomSlotInside) {
            Box(
                controlFrameModifier
                    .then(if (focusOnly) Modifier.zIndex(21f) else Modifier)
            ) {
                ViewfinderBottomSlot(
                    state = state,
                    dispatch = dispatch,
                    renderProfiles = renderProfiles,
                    onSelectRenderProfile = onSelectRenderProfile,
                    modifier = Modifier
                        .align(Alignment.BottomCenter)
                        .fillMaxWidth()
                        .onSizeChanged { bottomStackPx = it.height }
                        .padding(
                            start = CaptureDimens.ViewfinderHorizontalPadding,
                            end = CaptureDimens.ViewfinderHorizontalPadding,
                            bottom = CaptureDimens.ViewfinderBottomPadding
                        ),
                    forceCompact = forceCompact,
                    forceTonemapStrip = forceTonemapStrip,
                    filmQuick = filmQuick,
                    onFilmEvent = onFilmEvent,
                    quick = quick,
                    onQuickEvent = onQuickEvent,
                    railTopLimit = railTopLimit
                )
            }
        }

        if (popupOpen) {
            // Focus bottom controls sit above the scrim (z21 vs z20) so they stay
            // interactive; taps on the image area still dismiss. Modal palettes
            // keep full coverage.
            var scrimCoords by remember { mutableStateOf<androidx.compose.ui.layout.LayoutCoordinates?>(null) }
            Box(
                Modifier
                    .matchParentSize()
                    .zIndex(20f)
                    .onGloballyPositioned { scrimCoords = it }
                    .pointerInput(
                        state.focus.selectorOpen,
                        state.monitorPanelOpen,
                        state.whiteBalancePanelOpen
                    ) {
                        detectTapGestures(
                            onTap = { at ->
                                // Rawr 17U fork: a tap on the TELE cell under the WB scrim switches to the TELE sheet.
                                val root = scrimCoords?.takeIf { it.isAttached }?.localToRoot(at)
                                if (state.whiteBalancePanelOpen && root != null &&
                                    TeleZoomSheetState.cellBounds?.contains(root) == true
                                ) TeleZoomSheetState.open = true
                                if (state.focus.selectorOpen) dispatch(CloseFocusSelector)
                                if (state.monitorPanelOpen) dispatch(ToggleMonitorPanel)
                                if (state.whiteBalancePanelOpen) dispatch(ToggleWhiteBalancePanel)
                            }
                        )
                    }
            )
        }
        if (modalOpen) {
            // Palettes share the photo control frame, even when the video preview
            // bleeds below it. Keep the wrapper above the full-preview dismiss scrim.
            Box(controlFrameModifier.zIndex(21f)) {
                val paletteModifier = Modifier.topBarPaletteModifier(state, this)
                // U6: held sideways with the panel beside the picture, CaptureLayout opens it under the turned top bar.
                if (state.monitorPanelOpen && !PanelPlace.sideways) {
                    // Scrolls rather than clipping its last row: the stack is taller than a short
                    // control frame once VF CONTROLS carries the lens bar options.
                    Column(
                        paletteModifier.verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(6.dp)
                    ) {
                        MonitorPanel(state, dispatch, Modifier)
                        if (quick.eyeControls) {
                            VfControlsPanel(quick, state.orientation, onQuickEvent)
                        }
                    }
                }
                // U5: with the values under the picture the portrait WB strip opens in the controls' room (CompactStripStack).
                // U6: held sideways the panel beside the picture holds it too (CaptureLayout landscapePanel).
                if (state.whiteBalancePanelOpen && !PanelPlace.below) {
                    if (state.orientation == Orientation.Landscape) {
                        WhiteBalancePanel(state, dispatch, paletteModifier)
                    } else {
                        // Rawr 17U fork: portrait WB as a strip just above the exposure row (WhiteBalanceSheet.kt).
                        WhiteBalanceSheet(
                            state,
                            dispatch,
                            Modifier
                                .align(Alignment.BottomCenter)
                                .fillMaxWidth()
                                .padding(
                                    start = CaptureDimens.ViewfinderHorizontalPadding,
                                    end = CaptureDimens.ViewfinderHorizontalPadding,
                                    // The exposure row under the picture (regrouped screen): the strip sits at
                                    // the picture's bottom edge, not above a row that is no longer there.
                                    bottom = if (bottomSlotInside) {
                                        CaptureDimens.ViewfinderBottomPadding + StripDimens.ParamRowHeight +
                                            CaptureDimens.ControlGap
                                    } else {
                                        CaptureDimens.ControlGap
                                    }
                                )
                        )
                    }
                }
            }
        }
        if (state.captureFlash) Box(Modifier.matchParentSize().background(Color.White.copy(alpha = .12f)))
        // Rawr 17U fork: the TELE control on the right edge (Wheel / Dial / Rocker, Settings > Tele Zoom Control).
        if (TeleZoomSheetState.edgeShown && !TeleZoomSheetState.shownStyle.aboveRow &&
            state.teleZoomAvailable() && !state.whiteBalancePanelOpen
        ) {
            // Whatever opens over the picture's foot there (the Fn row, a tape, a tray, LOOK, VIEW) takes the place:
            // the control gives way until it closes (tele1: the Fn row covered it).
            val footBusy = DockLayout.fnOpen || SliderBar.spec != null || DockTray.spec != null ||
                LookSheetState.open || quickPanelOpen
            if (PanelPlace.keptLandscape) {
                if (!footBusy) {
                // Held sideways with the bottom layout kept (Paulo, Dec 7): turned upright, at the picture's foot on
                // the right as the phone is held, by the thumb, above the exposure values (it used to give way to the
                // TELE cell's tape).
                Box(controlFrameModifier.zIndex(4f)) {
                    TeleEdgeControl(state, dispatch, Modifier
                        .align(if (DeviceLandscapeSide.turnDegrees > 0f) Alignment.BottomStart else Alignment.TopEnd)
                        .padding(6.dp)
                        .uprightPanelInLandscape(Orientation.Landscape))
                }
                }
            } else Box(controlFrameModifier.zIndex(4f), contentAlignment = Alignment.CenterEnd) {
                TeleEdgeControl(state, dispatch, Modifier.padding(end = 6.dp))
            }
        }
        Box(controlFrameModifier.zIndex(3f)) {
            // Dock layout, portrait: the sheet opens over the picture's foot, by the Fn row its cell is in.
            val dockFoot = DockLayout.rowActive && state.orientation != Orientation.Landscape
            androidx.compose.animation.AnimatedVisibility(
                visible = quickPanelOpen && !popupOpen,
                enter = androidx.compose.animation.fadeIn() + androidx.compose.animation.slideInVertically { if (dockFoot) it / 3 else -it / 3 },
                exit = androidx.compose.animation.fadeOut() + androidx.compose.animation.slideOutVertically { if (dockFoot) it / 3 else -it / 3 },
                // Landscape: turned a quarter, along the right edge (the top as the phone is held), from the top.
                modifier = if (state.orientation == Orientation.Landscape && DockLayout.side)
                    // Dock, panel beside the picture: at the picture's foot as held, as in portrait (by the Fn row).
                    // Above the Fn row when it is open (it sat over it).
                    (if (DeviceLandscapeSide.turnDegrees > 0f) Modifier.align(Alignment.TopStart).padding(top = 6.dp,
                        start = 6.dp + (if (DockLayout.fnOpen) CaptureDimens.TopBarHeight + 4.dp else 0.dp))
                    else Modifier.align(Alignment.BottomEnd).padding(bottom = 6.dp,
                        end = 6.dp + (if (DockLayout.fnOpen) CaptureDimens.TopBarHeight + 4.dp else 0.dp)))
                else if (state.orientation == Orientation.Landscape)
                    Modifier.align(Alignment.TopEnd).padding(end = 6.dp, top = 6.dp)
                else if (dockFoot) Modifier.align(Alignment.BottomStart).padding(start = 6.dp, end = 6.dp,
                    // scopeBottomInset counts from the viewfinder's end; this box is the picture's frame.
                    bottom = (scopeBottomInset - with(density) {
                        (viewfinderSize.height.toDp() - (slotFrame?.height ?: viewfinderSize.height.toDp())).coerceAtLeast(0.dp)
                    }).coerceAtLeast(6.dp))
                else Modifier.align(Alignment.TopStart).padding(start = 6.dp, top = 6.dp, end = 6.dp)
            ) {
                // Portrait: full width; the compact scopes move down below it (scopeTopInset).
                val frameWidth = slotFrame?.width ?: with(density) { viewfinderSize.width.toDp() }
                // Dock, panel beside the picture: the picture's whole width as held (it was 320 dp, half of it).
                val sheetWidth = if (state.orientation == Orientation.Landscape && DockLayout.side)
                    ((slotFrame?.height ?: with(density) { viewfinderSize.height.toDp() }) - 12.dp).coerceAtLeast(320.dp)
                else if (state.orientation == Orientation.Landscape) 320.dp
                else (frameWidth - 12.dp).coerceAtLeast(200.dp)
                ViewfinderQuickPanel(
                    quick = quick,
                    spotActive = state.spotAe.active,
                    onEvent = onQuickEvent,
                    state = state,
                    dispatch = dispatch,
                    tab = sheetTab,
                    onTab = { sheetTab = it },
                    onClose = { quickPanelOpen = false },
                    // Measured after the turn: in landscape its height on screen is the sheet's width.
                    modifier = Modifier.onSizeChanged { sheetHeightPx = it.height }
                        .uprightPanelInLandscape(state.orientation)
                        // Dock, held sideways: the picture's width as held is more than the frame's width on screen,
                        // which capped the sheet there (it took about half the picture); it starts at the picture's edge
                        // as held and runs past that width (centred, it spilled over the options column).
                        .then(if (DockLayout.side && state.orientation == Orientation.Landscape) Modifier.wrapContentWidth(Alignment.Start, unbounded = true).width(sheetWidth)
                            else Modifier.width(sheetWidth))
                )
            }
            if (quick.lightMeterEnabled && !(quickPanelOpen && !popupOpen)) {
                // While a video records, the REC/DROP readout takes the top line: sit below it.
                val recording = state.captureMode == CaptureMode.Video && quick.locked
                // Top centre as the user holds the phone: in landscape (turned 90° clockwise)
                // that is the middle of the screen's right edge.
                LightMeterOverlay(
                    exposureTimeNs = state.appliedExposureTimeNs,
                    orientation = state.orientation,
                    focusAtDistance = { mm ->
                        tofFocusNormalized(mm, state.capabilities.manualFocus)?.let {
                            dispatch(com.rawr.camera.architecture.SetManualFocus(it))
                        } != null
                    },
                    modifier = if (state.orientation == Orientation.Landscape) {
                        Modifier.align(Alignment.CenterEnd).padding(end = 8.dp)
                    } else {
                        Modifier.align(Alignment.TopCenter).padding(top = if (recording) 36.dp else 8.dp)
                    }
                )
            }
            if (state.capabilities.lensUnavailable) {
                LensUnavailableNotice(state.orientation, Modifier.align(Alignment.Center))
            } else if (state.capabilities.profileError.isNotEmpty()) {
                ProfileErrorNotice(state.capabilities.profileError, state.orientation, Modifier.align(Alignment.Center))
            }
            // Rawr 17U fork: FILM on, but this video's settings leave it out of the recording.
            FilmNotRecordedNotice(
                text = if (state.captureMode != com.rawr.camera.model.CaptureMode.Video || !state.filmSimEnabled) null
                else if (state.videoLogEnabled) FilmVideoLimits.LOG_NOTICE
                else if (state.videoFps > 30) FilmVideoLimits.FPS_NOTICE
                else if (quick.dcps.firstOrNull { it.lensId == state.selectedLensId }?.selectedFile != null)
                    FilmVideoLimits.DCP_NOTICE
                else null,
                orientation = state.orientation,
                modifier = Modifier.align(Alignment.TopCenter).padding(top = 16.dp)
            )
            HdrBracketedNotice(
                active = state.hdrPlusBracketedActive,
                orientation = state.orientation,
                modifier = Modifier.align(Alignment.TopCenter).padding(top = 16.dp)
            )
            // One status pill for every capture wait, in one place: moving it
            // while it fades out left an empty pill behind.
            ScrubReadoutOverlay(Modifier.align(Alignment.TopCenter).padding(top = 12.dp))
            CaptureStatusNotice(
                longExposure = state.longExposure,
                holdActive = state.bracketHoldActive,
                restoringPreview = state.restoringPreview,
                stacked = state.experimentalMultiframeEnabled && state.captureMode == CaptureMode.Photo,
                orientation = state.orientation,
                modifier = Modifier.align(Alignment.TopCenter).padding(top = 56.dp),
                fullSizeBinnedStills = state.fullSizeBinnedStills,
                fullSizeBurstsToSingle = state.fullSizeBurstsToSingle,
                multiframeHint =
                    if (state.experimentalMultiframeEnabled && state.captureMode == CaptureMode.Photo)
                        multiframeHintText(state.multiframeAlgorithm, state.multiframeFrames)
                    else null,
                multiframeHintKey = listOf(state.selectedLensId, state.experimentalMultiframeEnabled,
                    state.multiframeAlgorithm, state.multiframeFrames)
            )
            LocalControlHelp.current?.let { help ->
                ControlHelpOverlay(help, state.orientation, Modifier.align(Alignment.Center))
            }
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
 * Viewfinder bottom slot: focus controls, or the compact exposure/tonemap
 * strip, or the classic quick controls. Anchored to the bottom of the photo
 * 3:4 frame inside the viewfinder box, so its position is identical across
 * capture modes and video resolutions and switching never shifts
 * exposure/tonemap geometry.
 */
@Composable
internal fun ViewfinderBottomSlot(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    renderProfiles: RenderProfileQuickState,
    onSelectRenderProfile: (com.rawr.camera.model.RenderProfileSelection) -> Unit,
    modifier: Modifier = Modifier,
    forceCompact: Boolean = false,
    forceTonemapStrip: Boolean = false,
    filmQuick: FilmSimQuickState? = null,
    onFilmEvent: (CaptureFilmEvent) -> Unit = {},
    quick: ViewfinderQuickState = ViewfinderQuickState(),
    onQuickEvent: (CaptureQuickEvent) -> Unit = {},
    railTopLimit: Dp = 0.dp
) {
    Column(
        modifier,
        verticalArrangement = Arrangement.spacedBy(CaptureDimens.ControlGap)
    ) {
        if (state.focus.selectorOpen) {
            // Long-press on the focus area swaps the bottom slot: exposure
            // rails + AMSI/SHD-HL are hidden and replaced by focus mode
            // buttons + MF rail. Same slot, same heights, no overlay.
            FocusBottomControls(state, dispatch, Modifier.fillMaxWidth())
        } else if (forceCompact || DockLayout.effectiveLayout(state.captureLayout) == CaptureControlLayout.Compact) {
            // V2: bare WB/SS/ISO/EV strip floats over the preview bottom
            // (scrimmed for legibility). Focus selector still swaps in
            // FocusBottomControls; scopes/overlays/targets are untouched.
            CompactViewfinderStrip(
                state,
                dispatch,
                Modifier.fillMaxWidth(),
                forceTonemapStrip = forceTonemapStrip,
                renderProfiles = renderProfiles,
                onSelectRenderProfile = onSelectRenderProfile,
                filmQuick = filmQuick,
                onFilmEvent = onFilmEvent,
                quick = quick,
                onQuickEvent = onQuickEvent,
                railTopLimit = railTopLimit
            )
        } else {
            QuickControlsRow(state, dispatch)
            ExposureArea(state, dispatch)
        }
    }
}

private fun Modifier.topBarPaletteModifier(state: CaptureUiState, scope: BoxScope): Modifier = with(scope) { when {
    // Rawr 17U fork, U6: held sideways with the panel beside the picture, what the top bar opens hangs from the top of
    // the picture as the phone is held, centred.
    PanelPlace.sideways && state.orientation == Orientation.Landscape -> {
        if (DeviceLandscapeSide.turnDegrees > 0f) {
            this@topBarPaletteModifier.align(Alignment.CenterEnd).padding(end = 12.dp)
        } else {
            this@topBarPaletteModifier.align(Alignment.CenterStart).padding(start = 12.dp)
        }
    }

    // Without scopes the palette hangs from the top of the frame (it used to float mid-frame).
    state.activeScopes.isEmpty() -> {
        this@topBarPaletteModifier.align(Alignment.TopCenter).padding(top = 12.dp)
    }

    state.orientation == Orientation.Portrait -> {
        this@topBarPaletteModifier
            .align(Alignment.BottomStart)
            .padding(bottom = CaptureDimens.TopBarPalettePortraitBottomPadding)
    }

    else -> {
        this@topBarPaletteModifier
            .align(Alignment.CenterStart)
            .offset(
                x = CaptureDimens.TopBarPaletteLandscapeStartOffset,
                y = CaptureDimens.TopBarPaletteLandscapeCrossOffset
            )
    }
}

}

private fun Offset.toNormalized(size: androidx.compose.ui.unit.IntSize) = NormalizedPoint(
    x = x / size.width,
    y = y / size.height
)

/** Rawr 17U fork: a point on the zoomed viewfinder in whole-frame coordinates (the crop is centred). */
private fun NormalizedPoint.unzoomed(zoom: Float): NormalizedPoint =
    if (zoom <= 1.001f) this else NormalizedPoint(x = .5f + (x - .5f) / zoom, y = .5f + (y - .5f) / zoom)
