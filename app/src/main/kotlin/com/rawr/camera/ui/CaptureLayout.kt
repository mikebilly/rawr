package com.rawr.camera.ui

import android.net.Uri
import androidx.activity.compose.BackHandler
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.animateDpAsState
import androidx.compose.animation.core.animateIntAsState
import androidx.compose.animation.slideInVertically
import androidx.compose.animation.slideOutVertically
import androidx.compose.animation.core.snap
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.runtime.*
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.hideFromAccessibility
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.DpSize
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CaptureFilmEvent
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.architecture.CloseFocusSelector
import com.rawr.camera.architecture.CloseTopBarPanels
import com.rawr.camera.architecture.SelectLens
import com.rawr.camera.architecture.SetExposureMode
import com.rawr.camera.architecture.ToggleMonitorPanel
import com.rawr.camera.architecture.ToggleWhiteBalancePanel
import com.rawr.camera.architecture.ToggleAspectPanel
import com.rawr.camera.model.ViewfinderQuickState
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.FilmSimQuickState
import com.rawr.camera.model.RenderProfileQuickState
import com.rawr.camera.model.physicalLensGroups
import com.rawr.camera.model.separated
import com.rawr.camera.video.VideoResolutionMode
import kotlin.math.roundToInt
import com.rawr.camera.model.ControlSlot
import com.rawr.camera.model.DrawerEdge
import com.rawr.camera.model.DrawerPage
import com.rawr.camera.ui.controls.ControlTray
import com.rawr.camera.ui.controls.ExposureSliders
import com.rawr.camera.ui.controls.effectiveRulers
import com.rawr.camera.ui.controls.ElementContext
import com.rawr.camera.ui.controls.SlotEditing
import com.rawr.camera.ui.controls.TrayDrag
import com.rawr.camera.ui.controls.CameraRowHeight
import com.rawr.camera.ui.controls.CameraRowContent
import com.rawr.camera.ui.controls.DragGrip
import com.rawr.camera.ui.controls.floatingRow
import com.rawr.camera.model.TrayRow
import com.rawr.camera.model.ControlArrangement
import androidx.compose.ui.zIndex
import androidx.compose.foundation.border
import com.rawr.camera.ui.drawers.CaptureDrawer
import com.rawr.camera.ui.drawers.DrawerContext
import com.rawr.camera.ui.drawers.BottomDrawerHeight
import com.rawr.camera.ui.drawers.BottomDrawerMinHeight
import com.rawr.camera.ui.drawers.DrawerResize
import com.rawr.camera.ui.drawers.LookHistory
import com.rawr.camera.ui.drawers.LookPageHeight
import com.rawr.camera.ui.drawers.LookStrip
import com.rawr.camera.ui.drawers.LookStripHeight
import com.rawr.camera.ui.controls.controlTrayHeight
import com.rawr.camera.ui.controls.DrawerBaseHeight
import com.rawr.camera.ui.controls.RulerPanel
import com.rawr.camera.ui.controls.VideoControlState
import com.rawr.camera.ui.controls.VideoRecordTimer
import com.rawr.camera.ui.viewfinder.CaptureViewfinder
import com.rawr.camera.ui.viewfinder.VideoTimingMonitor

/** What the Customize drawer leaves clear at the bottom of the viewfinder: the drop zone (72dp) and its margins. */
private val DropZoneReserve = 96.dp

/**
 * Single physical capture hierarchy for every device posture. The Activity remains
 * portrait-locked; orientation changes only content rotation, gesture interpretation,
 * pointer mapping, and deterministic scope slots.
 */
@Composable
internal fun PhysicalCaptureLayout(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    preview: CapturePreview = CapturePreview(),
    monitor: @Composable () -> Unit,
    renderProfiles: RenderProfileQuickState,
    onSelectRenderProfile: (com.rawr.camera.model.RenderProfileSelection) -> Unit,
    onOpenSettings: () -> Unit,
    latestImageUri: Uri?,
    onOpenLatestImage: () -> Unit,
    onOpenRenderer: () -> Unit,
    onOpenFilmSimSettings: () -> Unit,
    onOpenMultiframeSettings: () -> Unit = {},
    onOpenLensSettings: (String) -> Unit = {},
    modifier: Modifier,
    filmQuick: FilmSimQuickState? = null,
    onFilmEvent: (CaptureFilmEvent) -> Unit = {},
    quick: ViewfinderQuickState = ViewfinderQuickState(),
    onQuickEvent: (CaptureQuickEvent) -> Unit = {},
    videoControls: VideoControlState = VideoControlState(),
    onToggleVideoRecording: () -> Unit = {}
) {
    val isVideo = state.captureMode == CaptureMode.Video
    // Recording, or starting/stopping it, locks whatever would bounce the session.
    val videoLocked = isVideo && (videoControls.busy || videoControls.recording)
    // A wide crop (16:9 and beyond) leaves the 3:4 box mostly empty, so it takes the full-bleed box like 1080p/4K.
    val wideCrop = if (isVideo) wideAspect(state.videoAspect.num, state.videoAspect.den)
    else wideAspect(state.photoAspect.num, state.photoAspect.den)
    val videoBleed = if (isVideo) state.videoResolution != VideoResolutionMode.OPEN_GATE || wideCrop else wideCrop
    val arrangement = quick.arrangement
    val lensGroups = remember(state.capabilities.lenses, arrangement.groupLenses) {
        physicalLensGroups(state.capabilities.lenses).let { if (arrangement.groupLenses) it else it.separated() }
    }
    val minimal = arrangement.minimal
    var rulers by rememberSaveable { mutableStateOf(RulerPanel.Exposure) }
    var openEdge by remember { mutableStateOf<DrawerEdge?>(null) }
    // Variants swap in for the lens rail; they are not a panel, so no scrim and the top bar stays live.
    var lensPickerOpen by remember { mutableStateOf(false) }
    var topPageId by rememberSaveable { mutableStateOf<String?>(null) }
    var bottomPageId by rememberSaveable { mutableStateOf<String?>(null) }
    var comparingLook by remember { mutableStateOf(false) }
    var drawerHeightPx by remember { mutableIntStateOf(0) }
    var pullDistance by remember { mutableStateOf<Float?>(null) }
    var editSlotId by rememberSaveable { mutableStateOf<String?>(null) }
    val topOpen = openEdge == DrawerEdge.Top
    // Customizing is being on the top drawer's Customize page: the controls below stay in view, tappable, and show
    // each change as it is made.
    val editing = topOpen && topPageId == DrawerPage.Customize.id && !videoLocked
    val bottomOpen = openEdge == DrawerEdge.Bottom
    val panelVisible = openEdge != null

    fun closeDrawers() {
        openEdge = null
        editSlotId = null
        lensPickerOpen = false
        pullDistance = null
    }

    fun openDrawer(edge: DrawerEdge, page: DrawerPage? = null) {
        lensPickerOpen = false
        dispatch(CloseTopBarPanels)
        dispatch(CloseFocusSelector)
        if (page != null) {
            if (edge == DrawerEdge.Top) topPageId = page.id else bottomPageId = page.id
        }
        openEdge = edge
    }

    fun openViewfinderPanel(whiteBalance: Boolean) {
        closeDrawers()
        dispatch(if (whiteBalance) ToggleWhiteBalancePanel else ToggleMonitorPanel)
    }

    fun openAspectPanel() {
        closeDrawers()
        dispatch(ToggleAspectPanel)
    }

    fun startEditing() {
        if (videoLocked) return
        editSlotId = null
        openDrawer(DrawerEdge.Top, DrawerPage.Customize)
    }

    LaunchedEffect(videoLocked) {
        if (videoLocked) lensPickerOpen = false
    }
    // A drawer whose last page was moved away closes.
    LaunchedEffect(arrangement, videoLocked) {
        val edge = openEdge ?: return@LaunchedEffect
        // What the drawer can show: the top one has no Customize page while recording.
        val pages = arrangement.pages(edge).filter { edge != DrawerEdge.Top || !videoLocked || it != DrawerPage.Customize }
        if (pages.isEmpty()) closeDrawers()
    }
    BackHandler(panelVisible || lensPickerOpen || state.monitorPanelOpen || state.whiteBalancePanelOpen || state.aspectPanelOpen) {
        closeDrawers()
        dispatch(CloseTopBarPanels)
    }

    val lookHistory = remember { LookHistory() }
    val drawers = DrawerContext(
        state = state,
        dispatch = dispatch,
        quick = quick.copy(locked = quick.locked || videoLocked),
        onQuickEvent = onQuickEvent,
        videoLocked = videoLocked,
        renderProfiles = renderProfiles,
        onSelectRenderProfile = onSelectRenderProfile,
        filmQuick = filmQuick,
        onFilmEvent = onFilmEvent,
        onCompareLook = { comparingLook = it; onQuickEvent(CaptureQuickEvent.CompareLook(it)) },
        onSelectExposureMode = { mode ->
            dispatch(SetExposureMode(mode))
            rulers = RulerPanel.Exposure
        },
        onOpenMonitoring = { openViewfinderPanel(whiteBalance = false) },
        onOpenSettings = { closeDrawers(); onOpenSettings() },
        onOpenRenderer = { closeDrawers(); onOpenRenderer() },
        editSlot = editSlotId?.let(ControlSlot::fromId),
        onEditSlot = { editSlotId = it?.id },
        onClose = { closeDrawers() },
        lookHistory = lookHistory
    )
    val canOpenTop = drawers.usable(arrangement.pages(DrawerEdge.Top))
    val canOpenBottom = drawers.usable(arrangement.bottomDrawer)
    val elements = ElementContext(
        state = state,
        dispatch = dispatch,
        quick = quick.copy(locked = quick.locked || videoLocked),
        onQuickEvent = onQuickEvent,
        videoLocked = videoLocked,
        overPreview = videoBleed,
        showViewfinderControls = arrangement.viewfinderControls,
        onToggleViewfinderControls = {
            val show = !arrangement.viewfinderControls
            onQuickEvent(CaptureQuickEvent.SetArrangement(arrangement.copy(viewfinderControls = show)))
            if (!show) dispatch(CloseFocusSelector)
        },
        onSelectRulers = { rulers = it },
        onOpenWhiteBalance = { openViewfinderPanel(whiteBalance = true) },
        onOpenMonitoring = { openViewfinderPanel(whiteBalance = false) },
        onOpenMultiframeSettings = onOpenMultiframeSettings,
        onOpenFilmSimSettings = onOpenFilmSimSettings,
        onOpenDrawer = { edge, page ->
            if (if (edge == DrawerEdge.Top) canOpenTop else canOpenBottom) openDrawer(edge, page)
        }
    )

    val rowDrag = remember { TrayDrag() }
    val drawerHeights = remember { mutableMapOf<String, Int>() }
    val slotEditing = if (editing && !minimal) SlotEditing(editSlotId?.let(ControlSlot::fromId)) { editSlotId = it.id } else null
    val onArrangement: (ControlArrangement) -> Unit = { onQuickEvent(CaptureQuickEvent.SetArrangement(it)) }
    val drag = pullDistance
    // How far open the drawer is, 0..1: it slides in and out over 220 ms, follows the finger while pulled, and its
    // edge is always that fraction of its own height. So when the drawer's height changes while open (the Customize page
    // is taller than the others and grows or shrinks with the swipe) the edge follows it at once instead of trailing
    // behind and bouncing.
    val openFraction = remember { Animatable(0f) }
    LaunchedEffect(drag, topOpen) {
        if (drag != null) {
            if (drawerHeightPx > 0) openFraction.snapTo((drag / drawerHeightPx).coerceIn(0f, 1f))
        } else openFraction.animateTo(if (topOpen) 1f else 0f, tween(220))
    }
    // The shifts are read in layout (offset lambdas) and through derived flags, never in composition: they change
    // every frame while a drawer slides, and recomposing the whole screen and every drawer page per frame hitches.
    val currentDrag by rememberUpdatedState(drag)
    val drawerShift: () -> Int = {
        val pulled = currentDrag
        if (pulled != null) pulled.roundToInt().coerceIn(0, drawerHeightPx) else (openFraction.value * drawerHeightPx).roundToInt()
    }
    // The Customize page overlays the screen instead of pushing it down, so the controls it edits stay where they are:
    // the screen's push eases off as the drawer swipes over to that page, and back as it swipes away.
    val customizeProgress = remember { mutableFloatStateOf(0f) }
    val bodyShift: () -> Int = { (drawerShift() * (1f - customizeProgress.floatValue)).roundToInt() }
    val drawerShifted by remember { derivedStateOf { drawerShift() > 0 } }
    val bodyShifted by remember { derivedStateOf { bodyShift() > 0 } }

    BoxWithConstraints(modifier) {
        val monitorHeight = if (arrangement.monitorStrip) CaptureDimens.EdMonitorHeight else 0.dp
        val viewfinderMaxHeight = (maxHeight - CaptureDimens.EdTopBarHeight - monitorHeight -
            controlTrayHeight(arrangement)).coerceAtLeast(1.dp)
        val viewfinderWidth = minOf(maxWidth, viewfinderMaxHeight * .75f)
        val photoFrame = DpSize(viewfinderWidth, viewfinderWidth * 4f / 3f)
        // A little taller than the bottom drawer; longer pages scroll inside it.
        // The bottom drawer: its default height gives way on a short screen, never below the controls it covers, and
        // the user can drag it between that and most of the screen. A drag shows live; letting go keeps it.
        val bottomDrawerMax = maxOf(BottomDrawerMinHeight, (maxHeight - CaptureDimens.EdTopBarHeight - 100.dp).coerceAtMost(560.dp))
        val bottomDrawerDefault = BottomDrawerHeight.coerceAtMost(bottomDrawerMax)
        var bottomDrawerDp by remember(arrangement.bottomDrawerHeight) {
            mutableFloatStateOf(arrangement.bottomDrawerHeight.takeIf { it > 0 }?.toFloat() ?: BottomDrawerHeight.value)
        }
        val bottomDrawerHeight = bottomDrawerDp.dp.coerceIn(BottomDrawerMinHeight, bottomDrawerMax)
        val keepBottomDrawerHeight = { dp: Int ->
            if (dp != arrangement.bottomDrawerHeight) onQuickEvent(CaptureQuickEvent.SetArrangement(arrangement.copy(bottomDrawerHeight = dp)))
        }
        val bottomDrawerResize = DrawerResize(
            // Reads the state itself, not a height captured when this was composed: drag events outrun recomposition.
            onDrag = { dy -> bottomDrawerDp = (bottomDrawerDp - dy.value).coerceIn(BottomDrawerMinHeight.value, bottomDrawerMax.value) },
            onEnd = {
                val kept = bottomDrawerDp.coerceIn(BottomDrawerMinHeight.value, bottomDrawerMax.value).roundToInt()
                keepBottomDrawerHeight(if (kept == bottomDrawerDefault.value.roundToInt()) 0 else kept)
            },
            onReset = {
                bottomDrawerDp = BottomDrawerHeight.value
                keepBottomDrawerHeight(0)
            }
        )
        val maxDrawerHeight = (maxHeight - CaptureDimens.EdTopBarHeight - 100.dp).coerceIn(140.dp, DrawerBaseHeight + 100.dp)
        // The Customize page may reach down the viewfinder, but never over the rows floating along its bottom (the
        // scrubbers, the sliders, the lens row): it stops a little above the tallest stack of them, so each change shows.
        val floating = CaptureDimens.ViewfinderBottomPadding + 12.dp +
            (if (arrangement.scrubbersOnViewfinder) CaptureDimens.ParamRowHeight else 0.dp) +
            (if (arrangement.slidersOnViewfinder) CaptureDimens.ExposureControlHeight else 0.dp) +
            (if (arrangement.lensesOnViewfinder) CameraRowHeight else 0.dp) +
            (if (arrangement.lookStrip && !minimal) LookStripHeight else 0.dp)
        // The drop zone shows there while customizing, so the viewfinder visibly takes rows.
        val keepClear = maxOf(floating, DropZoneReserve)
        val customizeExtra by animateDpAsState(
            (photoFrame.height - keepClear - maxDrawerHeight).coerceIn(0.dp, 200.dp), tween(220), label = "customize height"
        )

        Column(Modifier.fillMaxSize(), horizontalAlignment = Alignment.CenterHorizontally) {
            // Minimal keeps the bar's height so the viewfinder never moves.
            if (minimal) Spacer(Modifier.fillMaxWidth().height(CaptureDimens.EdTopBarHeight))
            else EdCaptureTopBar(
                state, dispatch, onOpenSettings, videoLocked = videoLocked,
                onOpenMonitoring = { openViewfinderPanel(whiteBalance = false) },
                onOpenAspect = { openAspectPanel() },
                controlsEnabled = !panelVisible && !editing
            )
            Box(Modifier.fillMaxWidth().weight(1f).clipToBounds().background(Color.Black)) {
                val contentPosition = Modifier.offset { IntOffset(0, bodyShift()) }
                val bodySemantics = if (panelVisible && !editing) Modifier.semantics { hideFromAccessibility() } else Modifier
                Box(Modifier.fillMaxSize().then(contentPosition).then(bodySemantics)) {
                    CaptureViewfinder(
                        state = state,
                        dispatch = dispatch,
                        preview = preview,
                        // A row brought down from the viewfinder passes over the tray on its way.
                        modifier = Modifier.viewfinderFrame(videoBleed, viewfinderWidth)
                            .align(Alignment.TopCenter)
                            .then(if (rowDrag.fromViewfinder) Modifier.zIndex(5f) else Modifier),
                        slotFrame = photoFrame,
                        quick = quick,
                        showControls = arrangement.scrubbersOnViewfinder,
                        controlsInTray = arrangement.scrubbersInTray,
                        sliders = if (arrangement.slidersOnViewfinder) {
                            {
                                Box(Modifier.floatingRow(TrayRow.Controls, rowDrag, slotEditing != null, arrangement, onArrangement)) {
                                    ExposureSliders(
                                        state, dispatch, effectiveRulers(state, rulers), onSelectRulers = { rulers = it }
                                    )
                                    if (slotEditing != null) DragGrip(Modifier.align(Alignment.TopCenter).offset(y = (-9).dp))
                                }
                            }
                        } else null,
                        lookStrip = if (arrangement.lookStrip && !minimal) {
                            { LookStrip(drawers) }
                        } else null,
                        lenses = if (arrangement.lensesOnViewfinder) {
                            {
                                Box(Modifier.floatingRow(TrayRow.Lenses, rowDrag, slotEditing != null, arrangement, onArrangement)) {
                                    CameraRowContent(
                                        elements.overImage(), slotEditing, lensGroups, quick.lensVariants, lensPickerOpen,
                                        onOpenLensPicker = {
                                            dispatch(CloseTopBarPanels)
                                            dispatch(CloseFocusSelector)
                                            lensPickerOpen = true
                                        },
                                        onCloseLensPicker = { lensPickerOpen = false },
                                        onPickLensVariant = { lens ->
                                            onQuickEvent(CaptureQuickEvent.PreferLensVariant(lens))
                                            if (lens != state.selectedLensId) dispatch(SelectLens(lens))
                                            lensPickerOpen = false
                                        },
                                        onOpenLensSettings = onOpenLensSettings
                                    )
                                    if (slotEditing != null) DragGrip(Modifier.align(Alignment.TopCenter).offset(y = (-9).dp))
                                }
                            }
                        } else null,
                        lensesFirst = arrangement.trayOrder.indexOf(TrayRow.Lenses) < arrangement.trayOrder.indexOf(TrayRow.Controls),
                        grips = slotEditing != null && arrangement.controlsOnViewfinder,
                        // With the sliders in the tray the scrubbers stay over the viewfinder, so there is nowhere to drag them.
                        scrubbersModifier = Modifier.floatingRow(TrayRow.Controls, rowDrag, slotEditing != null && arrangement.controlsOnViewfinder, arrangement, onArrangement),
                        onParamScrub = { rulers = it },
                        onPullProgress = if (canOpenTop && !editing) ({ pullDistance = it }) else null,
                        onPullDown = if (!panelVisible && !editing && canOpenTop) {
                            { openDrawer(DrawerEdge.Top) }
                        } else null,
                        onSwipeUp = if (!panelVisible && !editing && canOpenBottom) {
                            { openDrawer(DrawerEdge.Bottom) }
                        } else null
                    )
                    if (isVideo && videoControls.recording) {
                        VideoRecordTimer(
                            status = videoControls.status,
                            dropped = videoControls.timing?.dropped,
                            orientation = state.orientation,
                            modifier = Modifier.align(Alignment.TopCenter).padding(top = 8.dp),
                            showDropCount = false
                        )
                    }
                    // While a row from the tray is carried up, the bottom of the viewfinder shows where it can be dropped.
                    val carrying = rowDrag.row != null && !rowDrag.fromViewfinder
                    if (carrying || (slotEditing != null && arrangement.viewfinderRows.isEmpty())) {
                        Box(Modifier.align(Alignment.TopCenter).size(photoFrame)) {
                            ViewfinderDropZone(carrying, rowDrag.overViewfinder, Modifier.align(Alignment.BottomCenter))
                        }
                    }
                    // Anchor to the same photo frame in all modes. Standard Video extends behind the tray.
                    Column(Modifier.fillMaxSize()) {
                        Spacer(Modifier.height(photoFrame.height))
                        ControlTray(
                            context = elements,
                            latestImageUri = latestImageUri,
                            onOpenLatestImage = onOpenLatestImage,
                            onOpenRenderer = onOpenRenderer,
                            onOpenLensSettings = onOpenLensSettings,
                            videoControls = videoControls,
                            onToggleVideoRecording = onToggleVideoRecording,
                            selectedRulers = rulers,
                            lensPickerOpen = lensPickerOpen,
                            lensGroups = lensGroups,
                            preferredLensVariants = quick.lensVariants,
                            onOpenLensPicker = {
                                dispatch(CloseTopBarPanels)
                                dispatch(CloseFocusSelector)
                                lensPickerOpen = true
                            },
                            onCloseLensPicker = { lensPickerOpen = false },
                            onPickLensVariant = { lens ->
                                onQuickEvent(CaptureQuickEvent.PreferLensVariant(lens))
                                if (lens != state.selectedLensId) dispatch(SelectLens(lens))
                                lensPickerOpen = false
                            },
                            editing = slotEditing,
                            drag = rowDrag,
                            onStartEditing = { startEditing() },
                            modifier = Modifier.fillMaxWidth().weight(1f)
                        )
                    }
                }
                if ((topOpen && !editing) || bodyShifted) {
                    Box(
                        Modifier.matchParentSize().background(Color.Black.copy(alpha = .28f))
                            .then(if (topOpen) Modifier.verticalSwipe(false) { closeDrawers() } else Modifier)
                            .captureClickable(
                                shape = RectangleShape,
                                onClick = { closeDrawers() }
                            )
                            .testTag(CaptureTestTags.panelItem("panel_scrim"))
                            .semantics { contentDescription = "Close capture panel" }
                    )
                }
                if (comparingLook) {
                    // So it is obvious the preview is showing the look without your changes.
                    Box(Modifier.align(Alignment.TopCenter).padding(top = 12.dp).testTag(CaptureTestTags.panelItem("look_compare_badge"))
                        .background(Color.Black.copy(alpha = .62f), RoundedCornerShape(14.dp))
                        .padding(horizontal = 14.dp, vertical = 6.dp)
                    ) { CaptureText("Before", LabelColor, size = 12, emphasized = true, overPreview = true) }
                }
                if (bottomOpen) {
                    // Like the top drawer's scrim, but clear, so the look being edited stays visible: a tap or a
                    // swipe down anywhere above the drawer closes it.
                    Box(
                        Modifier.matchParentSize()
                            .verticalSwipe(true) { closeDrawers() }
                            .captureClickable(shape = RectangleShape, onClick = { closeDrawers() })
                            .testTag(CaptureTestTags.panelItem("bottom_scrim"))
                            .semantics { contentDescription = "Close bottom drawer" }
                    )
                }
                Box(Modifier.matchParentSize()) {
                    androidx.compose.animation.AnimatedVisibility(
                        visible = bottomOpen && arrangement.bottomDrawer.isNotEmpty(),
                        modifier = Modifier.align(Alignment.BottomCenter),
                        enter = slideInVertically(tween(220)) { it },
                        exit = slideOutVertically(tween(220)) { it }
                    ) {
                        UserFontScale {
                            CaptureDrawer(
                                edge = DrawerEdge.Bottom,
                                pages = arrangement.bottomDrawer,
                                context = drawers,
                                initialPage = bottomPageId?.let(DrawerPage::fromId),
                                onPageChange = { bottomPageId = it.id },
                                modifier = Modifier.fillMaxWidth().height(bottomDrawerHeight),
                                resize = bottomDrawerResize
                            )
                        }
                    }
                }
                if (topOpen || drag != null || drawerShifted) {
                    UserFontScale {
                        CaptureDrawer(
                            edge = DrawerEdge.Top,
                            pages = arrangement.pages(DrawerEdge.Top).filter { !videoLocked || it != DrawerPage.Customize },
                            context = drawers,
                            initialPage = topPageId?.let(DrawerPage::fromId),
                            onPageChange = { topPageId = it.id },
                            customizeExtra = customizeExtra,
                            maxHeight = maxDrawerHeight,
                            customizeProgress = customizeProgress,
                            heights = drawerHeights,
                            modifier = Modifier.align(Alignment.TopCenter).fillMaxWidth()
                                .onSizeChanged { drawerHeightPx = it.height }
                                .offset { IntOffset(0, drawerShift() - drawerHeightPx) }
                        )
                    }
                }
            }
            if (arrangement.monitorStrip) Box(
                Modifier.fillMaxWidth().height(CaptureDimens.EdMonitorHeight)
                    .background(Color.Black)
            ) {
                if (isVideo && videoControls.recording) VideoTimingMonitor(videoControls, showAudioMeter = false)
                else if (!minimal) monitor()
            }
        }
    }
}

/**
 * Viewfinder box for the current mode. The Activity is portrait-locked, so a
 * landscape 16:9 recording presents as a 9:16 box; Open Gate matches the ~4:3
 * sensor and uses exactly the photo box.
 *
 * 16:9 boxes are full-bleed width and may run taller than the remaining space
 * (unbounded height, never scaled down); the overflow draws behind the shutter
 * cluster. Native presentation is aspect-fit and the idle preview is cropped
 * to the exact record rect, so the box fills with no bars and framing never
 * jumps at record start. No image work happens here — only box sizing.
 */
/** True for a crop at least as wide as 16:9; 0:0 is the uncropped frame. */
private fun wideAspect(num: Int, den: Int): Boolean = den > 0 && num * 9 >= den * 16

private fun Modifier.viewfinderFrame(videoBleed: Boolean, photoWidth: Dp): Modifier = if (videoBleed) {
    this.fillMaxWidth()
        .wrapContentHeight(Alignment.Top, unbounded = true)
        .aspectRatio(9f / 16f)
} else {
    this.width(photoWidth).aspectRatio(3f / 4f)
}

/** Where a tray row dropped to float over the viewfinder lands: an outline along the bottom, filled when the row is over it. */
@Composable
private fun ViewfinderDropZone(carrying: Boolean, active: Boolean, modifier: Modifier) {
    val accent = CaptureColors.Accent
    Box(
        modifier.fillMaxWidth().padding(horizontal = 10.dp, vertical = 8.dp).height(72.dp)
            .background(accent.copy(alpha = if (active) .28f else if (carrying) .10f else .05f), RoundedCornerShape(12.dp))
            .border(1.5.dp, accent.copy(alpha = if (active) .9f else if (carrying) .45f else .22f), RoundedCornerShape(12.dp)),
        contentAlignment = Alignment.Center
    ) {
        CaptureText(if (carrying) "Drop to float over the viewfinder" else "Drag a row up here to float it", if (active) LabelColor else MutedLabelColor, overPreview = true)
    }
}
