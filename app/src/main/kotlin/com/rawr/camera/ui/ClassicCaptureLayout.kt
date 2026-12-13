package com.rawr.camera.ui

import androidx.compose.foundation.verticalScroll
import android.net.Uri
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.layout
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInWindow
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import kotlinx.coroutines.delay
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.composed
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.DpSize
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CaptureFilmEvent
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.model.ViewfinderQuickState
import com.rawr.camera.model.CaptureControlLayout
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.FilmSimQuickState
import com.rawr.camera.model.RenderProfileQuickState
import com.rawr.camera.model.monitorProjection
import com.rawr.camera.video.VideoResolutionMode

/**
 * Single physical capture hierarchy for every device posture. The Activity remains
 * portrait-locked; orientation changes only content rotation, gesture interpretation,
 * pointer mapping, and deterministic scope slots.
 */
@Composable
internal fun ClassicCaptureLayout(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    preview: CapturePreview = CapturePreview(),
    monitor: @Composable () -> Unit = { ExposureMonitor(state.monitorProjection()) },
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
    val videoLocked = videoControls.busy || videoControls.recording
    val isVideo = state.captureMode == CaptureMode.Video
    // Rawr 17U fork: in Video the film sheet as in Photo (FILM on opens it) wherever a recording runs the film; the
    // tonemap strip where it leaves it out - LOG / HDR, above 30 fps, a lens DCP (Paulo, Dec 13).
    val videoTonemapStrip = isVideo && (state.videoLogEnabled || state.videoFps > 30 ||
        DockDcp.current?.selectedFile != null)
    androidx.compose.runtime.SideEffect { MemSlots.profiles = renderProfiles; MemSlots.selectProfile = onSelectRenderProfile }
    // Studio and Minimal: the lens's DCP profiles for the DCP key of the Fn row (DockDcp), in place of the shortcut.
    androidx.compose.runtime.SideEffect {
        DockDcp.current = quick.dcps.firstOrNull { it.lensId == state.selectedLensId }
        DockDcp.select = { file -> onQuickEvent(CaptureQuickEvent.SelectDcp(state.selectedLensId, file)) }
        // Classic: the DCP key in the top bar (Paulo, Dec 10: the shortcut beside the lenses cut the Front key there too).
        DockDcp.classicKey = quick.showDcpQuickSelect && !DockLayout.on
    }
    val compactControls = isVideo || DockLayout.effectiveLayout(state.captureLayout) == CaptureControlLayout.Compact
    // 16:9 viewfinders run past the photo frame and behind the shutter
    // cluster; Open Gate is exactly the photo box, so nothing bleeds.
    // Rawr 17U fork: RAW video always records Open Gate (the viewfinder frames that, whatever the resolution chosen).
    val rawCodec = com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
    val videoBleed = isVideo && !rawCodec && state.videoResolution != VideoResolutionMode.OPEN_GATE
    // Photo 3:2 and 16:9 frames are taller than the 3:4 box held upright: they take the full width and bleed
    // behind the shutter cluster like 16:9 video, instead of a narrow box inside the photo frame. 1:1 and 5:4
    // fit the photo box; 2.39 and XPan would run past the screen and stay inside it.
    val photoBleedRatio: Float? = if (isVideo) null else when (state.photoAspect) {
        com.rawr.camera.model.PhotoAspect.ThreeTwo -> 2f / 3f
        com.rawr.camera.model.PhotoAspect.SixteenNine -> 9f / 16f
        // A lens that streams a 16:9 RAW (Front DAG): its Full photo is 16:9, framed full width, not pillarboxed
        // inside the 3:4 box (Paulo, Dec 10).
        com.rawr.camera.model.PhotoAspect.Native -> if (state.capabilities.wideRaw) 9f / 16f else null
        else -> null
    }
    val bleedRatio: Float? = if (videoBleed) 9f / 16f else photoBleedRatio
    // 17U: while recording, controls that cannot change mid-record (and the
    // exposure/look overlays) step aside so the frame is clear. A tap anywhere
    // on the viewfinder brings them back for 3 s; it still reaches tap-to-focus.
    val recordingNow = isVideo && videoControls.recording
    var revealTick by remember { mutableStateOf(0) }
    var revealed by remember { mutableStateOf(false) }
    // Rawr 17U fork: a finger on the revealed controls keeps them up (a TELE drag while recording no longer has the
    // row vanish under it); they hide 3 s after the last touch ends.
    var touching by remember { mutableStateOf(false) }
    LaunchedEffect(revealTick, touching) {
        if (revealTick > 0) {
            revealed = true
            if (touching) return@LaunchedEffect
            delay(3_000L)
            revealed = false
        }
    }
    LaunchedEffect(recordingNow) { if (!recordingNow) revealed = false }
    // Gyro stabilisation (Settings > Video Encoder > Stabilisation): the gyro runs in video mode so its smoothed path
    // is settled when recording starts; the recorder only applies it while recording.
    StabilizerEffect(isVideo, state.videoResolution == com.rawr.camera.video.VideoResolutionMode.OPEN_GATE)
    // Rawr 17U fork: what the flash runs (from apos-fandango's rawr-xiaomi14u): Photo the flash mode (0 off, 1 auto, 2 on,
    // 3 torch), Video the torch. Sent again on a lens or mode change; a lens without a flash ignores it.
    val flashContext = androidx.compose.ui.platform.LocalContext.current
    androidx.compose.runtime.remember(flashContext) { com.rawr.camera.flash.FlashSettings.init(flashContext) }
    val flashMode by com.rawr.camera.flash.FlashSettings.mode.collectAsState()
    val torchOn by com.rawr.camera.flash.FlashSettings.torch.collectAsState()
    val nightOn by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
    // No flash in NIGHT (long tripod frames).
    val flashApplied = if (isVideo) (if (torchOn) 3 else 0) else if (nightOn) 0 else flashMode.ordinal
    androidx.compose.runtime.LaunchedEffect(flashApplied, state.selectedLensId, state.captureMode) {
        dispatch(com.rawr.camera.architecture.SetFlashMode(flashApplied))
    }
    // NIGHT is Photo with the Night plan: Video (however it was reached) leaves it.
    androidx.compose.runtime.LaunchedEffect(isVideo) {
        if (isVideo) { com.rawr.camera.night.NightSettings.setMode(false); com.rawr.camera.pano.PanoMode.setOn(false) }
    }
    // 17U: optional Do Not Disturb for the length of a recording (Settings > Video).
    val dndContext = androidx.compose.ui.platform.LocalContext.current
    androidx.compose.runtime.DisposableEffect(recordingNow) {
        if (recordingNow) com.rawr.camera.video.RecordingDnd.begin(dndContext)
        else com.rawr.camera.video.RecordingDnd.end(dndContext)
        onDispose { if (recordingNow) com.rawr.camera.video.RecordingDnd.end(dndContext) }
    }
    // Rawr 17U fork: only when the picture runs behind the controls (16:9 and narrower). Open Gate and the photo-box
    // aspects end where the controls start: hiding them only left the record button in an empty black area.
    val cleanRecording = recordingNow && !revealed && bleedRatio != null
    val cleanNow = androidx.compose.runtime.rememberUpdatedState(cleanRecording)
    androidx.compose.runtime.SideEffect { PanelPlace.cleanRecording = cleanRecording }
    val cleanAlpha by animateFloatAsState(if (cleanRecording) 0f else 1f, tween(150), label = "recordingClean")
    BoxWithConstraints(modifier) {
        // Reserve the shutter/record area and both monitors before sizing the
        // 3:4 viewfinder. A short display must not push the readout below nav.
        val controlsHeight = if (DockLayout.effectiveLayout(state.captureLayout) == CaptureControlLayout.Compact) {
            CaptureDimens.CompactVideoControlsMinimumHeight
        } else {
            CaptureDimens.VideoControlsClassicHeight
        }
        // Rawr 17U fork: with the values under the picture, the readout row above it goes (its figures repeat the
        // exposure row's) and that height, plus the slack under the mode strip, holds the exposure row instead.
        val valuesBelow = compactControls && ValuesBelowPicture.enabled
        // Rawr 17U fork: "Keep the bottom layout in landscape" (LandscapeLayoutSettings, asked for by KavasCr) keeps
        // the portrait arrangement held sideways, with only the labels turned: no panel beside the picture.
        val layoutContext = androidx.compose.ui.platform.LocalContext.current
        androidx.compose.runtime.remember { com.rawr.camera.settings.model.LandscapeLayoutSettings.load(layoutContext) }
        androidx.compose.runtime.remember { com.rawr.camera.settings.model.VideoShutterDisplaySettings.load(layoutContext) }
        val keepBottom = com.rawr.camera.settings.model.LandscapeLayoutSettings.keepBottomLayout
        // U5: an open FILM / LOOK sheet takes the tiles' and the lens row's room.
        val landscapePanel = valuesBelow && !keepBottom &&
            state.orientation == com.rawr.camera.model.Orientation.Landscape
        androidx.compose.runtime.SideEffect {
            PanelPlace.below = valuesBelow
            PanelPlace.sideways = landscapePanel
            PanelPlace.keptLandscape = valuesBelow && keepBottom &&
                state.orientation == com.rawr.camera.model.Orientation.Landscape
        }
        // Dock layout: the FILM / LOOK sheet opens over the picture's foot and takes no one's room.
        val panelOpen = valuesBelow && !landscapePanel && !cleanRecording && ((LookSheetState.open && !DockLayout.on) ||
            (state.whiteBalancePanelOpen && (keepBottom || state.orientation != com.rawr.camera.model.Orientation.Landscape)))
        val sheetOverPicture = landscapePanel && !cleanRecording &&
            (LookSheetState.open || state.whiteBalancePanelOpen)
        val panelExtra = if (panelOpen) with(androidx.compose.ui.platform.LocalDensity.current) { PanelPlace.lensRowPx.toDp() } else 0.dp
        // 38 dp of row, 4 dp between it and the picture. The lens, shutter and mode rows measure about 189 dp on
        // the 17U, not the 170 dp reserved for them: there they close their gaps by 20 dp (CaptureControls, tight).
        // Rawr 17U fork, dock layout (DockLayout, proposal D of Dec 6): the bar above the picture is a thin row of the
        // fixed option cells; under the picture only the values, the lenses and the shutter row; Fn (beside the
        // shutter) opens the rest of the options over the picture's foot, where the value tapes open too. Not in
        // the panel beside the picture yet.
        val dockTop = DockLayout.on && valuesBelow && !landscapePanel
        // The dock in the panel beside the picture (mock-up G2).
        val dockSide = DockLayout.on && landscapePanel
        androidx.compose.runtime.SideEffect { DockLayout.rowActive = dockTop; DockLayout.side = dockSide }
        val valuesReserve = if (valuesBelow) DockLayout.valuesRowHeight + 4.dp else 0.dp
        val monitorRows = if (valuesBelow) 1 else 2
        val viewfinderMaxHeight = (maxHeight - CaptureDimens.TopBarHeight -
            CaptureDimens.MonitorHeight * monitorRows - controlsHeight - valuesReserve -
            CaptureDimens.VideoMonitorBottomInset)
            .coerceAtLeast(1.dp)
        val viewfinderWidth = minOf(maxWidth, viewfinderMaxHeight * .75f)
        val screenWidth = maxWidth
        // The photo 3:4 frame anchors every mode: the bottom strip sits at its
        // bottom edge and the shutter cluster directly below it, so photo,
        // Open Gate, and 16:9 video share identical control geometry.
        val photoFrame = DpSize(viewfinderWidth, viewfinderWidth * 4f / 3f)
        // Rawr 17U fork: the row above the picture gone (Minimal's drawer, or all its options hidden): the picture
        // moves up and the controls under it spread over the room it leaves (Paulo, Dec 8, option 1), instead of a
        // gap above the footer.
        val nightNow by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
        val rowEmpty = dockTop && DockLayout.topRowEmpty(state.captureMode == com.rawr.camera.model.CaptureMode.Video, nightNow)
        val topGone = dockTop && (rowEmpty || (DockLayout.minimal && !DockLayout.editing))
        androidx.compose.runtime.SideEffect { DockLayout.spreadControls = topGone }
        Column(Modifier.fillMaxSize(), horizontalAlignment = Alignment.CenterHorizontally) {
            // Held sideways the time code and the recording's figures are in the panel beside the picture: the top bar
            // stays, its buttons turned one by one.
            if (recordingNow && valuesBelow && !landscapePanel) {
                // U4: the time code and the recording's figures in place of the top row.
                RecordingTopBar(videoControls)
            } else if (cleanRecording && landscapePanel && isVideo) {
                // Held sideways, recording with nothing else on screen: the recording's figures in this black margin,
                // the one across the picture from the shutter whichever way the phone is turned - the shutter's side
                // is where the hand holds the phone and covers them - and nothing over the picture (Paulo, Dec 13).
                Box(Modifier.fillMaxWidth().height(CaptureDimens.TopBarHeight).background(CaptureColors.Surface)) {
                    Box(Modifier.fillMaxSize().turnedPanel(), contentAlignment = Alignment.Center) {
                        RecordingMargin(videoControls)
                    }
                }
            } else if (cleanRecording) {
                Spacer(Modifier.fillMaxWidth().height(CaptureDimens.TopBarHeight).background(CaptureColors.Surface))
            } else {
                // Rawr 17U fork: every option of the row above the picture hidden, the row takes no room (all layouts);
                // in Minimal the row is a drawer, pulled down from a handle (MinimalTopHandle) over the picture's top.
                if (dockTop && DockLayout.minimal && !DockLayout.editing) {
                    if (!rowEmpty) Box(Modifier.graphicsLayer { alpha = cleanAlpha }) { MinimalTopHandle() }
                } else if (!rowEmpty) {
                Box(Modifier.graphicsLayer { alpha = cleanAlpha }) {
                    CaptureTopBar(state, dispatch, onOpenSettings, videoLocked = videoLocked,
                        vfControlsHidden = quick.anyVfControlHidden, dockPart = if (dockTop || dockSide) 1 else 0)
                }
                }
            }
            // The info bar can be hidden (VF CONTROLS); its row keeps its height so the frame never moves.
            if (!valuesBelow) {
                if (quick.showInfoBar) monitor() else Spacer(Modifier.fillMaxWidth().height(CaptureDimens.MonitorHeight))
            }
            Box(
                Modifier.fillMaxWidth().weight(1f).pointerInput(recordingNow) {
                    if (!recordingNow) return@pointerInput
                    // While the controls are hidden, any swipe only reveals them: the
                    // gesture is consumed past touch slop so the viewfinder's
                    // quick-panel swipe never starts. A tap stays a focus tap.
                    // With the controls shown, gestures pass through untouched.
                    awaitEachGesture {
                        val down = awaitFirstDown(requireUnconsumed = false, pass = PointerEventPass.Initial)
                        if (!cleanNow.value) {
                            // Rawr 17U fork: revealed - the touch keeps the controls up until it ends.
                            if (revealed) {
                                touching = true
                                revealTick++
                                while (true) {
                                    val event = awaitPointerEvent(PointerEventPass.Initial)
                                    val change = event.changes.firstOrNull { it.id == down.id } ?: break
                                    if (!change.pressed) break
                                }
                                touching = false
                            }
                            return@awaitEachGesture
                        }
                        val slop = viewConfiguration.touchSlop
                        var swiping = false
                        while (true) {
                            val event = awaitPointerEvent(PointerEventPass.Initial)
                            val change = event.changes.firstOrNull { it.id == down.id } ?: break
                            // Rawr 17U fork: two fingers are a pinch (Pinch while recording): left to the viewfinder.
                            if (event.changes.count { it.pressed } < 2) {
                                if (!swiping && (change.position - down.position).getDistance() > slop) {
                                    swiping = true
                                    revealTick++
                                }
                                if (swiping) event.changes.forEach { it.consume() }
                            }
                            if (!change.pressed) break
                        }
                    }
                }
            ) {
                val viewfinderQuick = quick.copy(
                    locked = isVideo && videoLocked,
                    // Rawr 17U fork: the look sheet hides only for clean recording (no VF CONTROLS switch).
                    showLook = !cleanRecording,
                    showExposure = quick.showExposure && !cleanRecording,
                    lightMeterEnabled = quick.lightMeterEnabled && !cleanRecording
                )
                CaptureViewfinder(
                    state = state,
                    dispatch = dispatch,
                    preview = preview,
                    renderProfiles = renderProfiles.copy(locked = isVideo && videoLocked),
                    onSelectRenderProfile = onSelectRenderProfile,
                    modifier = Modifier.viewfinderFrame(bleedRatio, viewfinderWidth)
                        .align(Alignment.TopCenter),
                    slotFrame = photoFrame,
                    forceCompact = isVideo,
                    forceTonemapStrip = videoTonemapStrip,
                    filmQuick = filmQuick,
                    onFilmEvent = onFilmEvent,
                    quick = viewfinderQuick,
                    onQuickEvent = onQuickEvent,
                    bottomSlotInside = !valuesBelow
                )
                // Minimal: the row above the picture, pulled down from its handle, over the picture's top.
                if (dockTop && DockLayout.minimal && DockLayout.topOpen && !DockLayout.editing && !recordingNow && !cleanRecording) {
                    Box(Modifier.align(Alignment.TopCenter).fillMaxWidth()) {
                        CaptureTopBar(state, dispatch, onOpenSettings, videoLocked = videoLocked,
                            vfControlsHidden = quick.anyVfControlHidden,
                            background = Color.Black.copy(alpha = .6f), dockPart = 1)
                    }
                }
                if (isVideo && videoControls.recording && !valuesBelow) {
                    VideoRecordTimer(
                        status = videoControls.status,
                        dropped = videoControls.timing?.dropped,
                        orientation = state.orientation,
                        modifier = Modifier.align(Alignment.TopCenter).padding(top = 8.dp)
                    )
                }
                // Shutter cluster starts at the photo frame bottom in every
                // mode. 16:9 video floats it over the preview bleed; photo
                // and Open Gate paint the surface color down to the monitor row.
                // Rawr 17U fork, capture screen U6: held sideways, the values, lenses, shutter and mode strip form one
                // panel beside the picture, turned to read upright (DeviceLandscapeSide); its parts are laid out as in
                // portrait inside it, so they do not turn on their own.
                // Rawr 17U fork, U6: held sideways an open FILM / LOOK / WB sheet opens over the picture, along its
                // bottom as the phone is held, at the picture's full length: the panel beside it is only ~216 dp across.
                // Dock: only the FILM / LOOK sheet goes over the picture; the values stay in the panel (lookOnly).
                val lookOnly = dockSide && LookSheetState.open && !state.whiteBalancePanelOpen
                // Dock: the tray, the Fn row and the tape of the value in hand, along the picture's foot as held.
                if (dockSide && !cleanRecording && (!sheetOverPicture || lookOnly)) {
                    Box(Modifier.fillMaxWidth().height(photoFrame.height).occupies("picture")) {
                        Box(Modifier.fillMaxSize().turnedPanel()) {
                            Column(Modifier.align(Alignment.BottomCenter).fillMaxWidth().padding(bottom = 4.dp).occupies("foot")) {
                                if (!lookOnly) DockTrayView()
                                if (!lookOnly) MemTrayView(state, dispatch, renderProfiles, onSelectRenderProfile)
                                if (DockLayout.fnOpen && !lookOnly) {
                                    CaptureTopBar(state.copy(orientation = com.rawr.camera.model.Orientation.Portrait), dispatch,
                                        onOpenSettings, videoLocked = videoLocked, vfControlsHidden = quick.anyVfControlHidden,
                                        background = Color.Black.copy(alpha = .6f), dockPart = 2)
                                }
                                if (!lookOnly) SliderBarView()
                            }
                        }
                    }
                }
                if (sheetOverPicture) {
                    Box(Modifier.fillMaxWidth().height(photoFrame.height)) {
                        Box(Modifier.fillMaxSize().turnedPanel()) {
                            ViewfinderBottomSlot(
                                state = state.copy(orientation = com.rawr.camera.model.Orientation.Portrait),
                                dispatch = dispatch,
                                renderProfiles = renderProfiles.copy(locked = isVideo && videoLocked),
                                onSelectRenderProfile = onSelectRenderProfile,
                                modifier = Modifier.align(Alignment.BottomCenter).fillMaxWidth().padding(
                                    start = CaptureDimens.ViewfinderHorizontalPadding,
                                    end = CaptureDimens.ViewfinderHorizontalPadding,
                                    bottom = 8.dp
                                ),
                                forceCompact = isVideo,
                                forceTonemapStrip = videoTonemapStrip,
                                filmQuick = filmQuick,
                                onFilmEvent = onFilmEvent,
                                quick = if (lookOnly) viewfinderQuick.copy(showExposure = false) else viewfinderQuick,
                                onQuickEvent = onQuickEvent
                            )
                        }
                    }
                }
                // U6, 16:9 video held sideways (the picture runs behind the panel): while recording, the time code at
                // the top centre of the picture (Paulo's pick); the read-out is in the panel's outer corner (below).
                if (landscapePanel && isVideo && bleedRatio != null && videoControls.recording && !cleanRecording) {
                    Box(Modifier.fillMaxWidth().height(photoFrame.height)) {
                        Box(Modifier.fillMaxSize().turnedPanel().padding(10.dp)) {
                            if (videoControls.recording) {
                                RecordingTimeChip(videoControls, Modifier.align(Alignment.TopCenter))
                            }
                        }
                    }
                }
                // U6: the VIEW panel at the top of the picture as the phone is held, laid out upright in a turned box.
                if (landscapePanel && state.monitorPanelOpen && !cleanRecording) {
                    Box(Modifier.fillMaxWidth().height(photoFrame.height)) {
                        Box(Modifier.fillMaxSize().turnedPanel()) {
                            Column(
                                Modifier.align(Alignment.TopCenter).widthIn(max = screenWidth)
                                    .padding(top = 12.dp, start = 12.dp, end = 12.dp, bottom = 8.dp)
                                    .verticalScroll(androidx.compose.foundation.rememberScrollState()),
                                verticalArrangement = Arrangement.spacedBy(6.dp)
                            ) {
                                MonitorPanel(state.copy(orientation = com.rawr.camera.model.Orientation.Portrait), dispatch, Modifier)
                                if (quick.eyeControls) {
                                    VfControlsPanel(quick, com.rawr.camera.model.Orientation.Portrait, onQuickEvent)
                                }
                            }
                        }
                    }
                }
                if (landscapePanel) {
                    val upright = state.copy(orientation = com.rawr.camera.model.Orientation.Portrait)
                    Column(Modifier.fillMaxSize()) {
                        Spacer(Modifier.height(photoFrame.height).onGloballyPositioned {
                            PanelPlace.sideTopPx = (it.positionInWindow().y + it.size.height).toInt()
                        })
                        Box(
                            Modifier.fillMaxWidth().weight(1f)
                                .background(if (bleedRatio != null) Color.Transparent else CaptureColors.Surface)
                        ) {
                            Column(
                                Modifier.turnedPanel().padding(vertical = 6.dp),
                                verticalArrangement = Arrangement.spacedBy(6.dp, Alignment.CenterVertically)
                            ) {
                                if (!sheetOverPicture || lookOnly) ViewfinderBottomSlot(
                                    state = upright,
                                    dispatch = dispatch,
                                    renderProfiles = renderProfiles.copy(locked = isVideo && videoLocked),
                                    onSelectRenderProfile = onSelectRenderProfile,
                                    modifier = Modifier.fillMaxWidth().padding(horizontal = 4.dp),
                                    forceCompact = isVideo,
                                    forceTonemapStrip = videoTonemapStrip,
                                    filmQuick = filmQuick,
                                    onFilmEvent = onFilmEvent,
                                    quick = if (lookOnly) viewfinderQuick.copy(showLook = false) else viewfinderQuick,
                                    onQuickEvent = onQuickEvent
                                )
                                CaptureControls(
                                    state = upright,
                                    dispatch = dispatch,
                                    latestImageUri = latestImageUri,
                                    onOpenLatestImage = onOpenLatestImage,
                                    onOpenRenderer = onOpenRenderer,
                                    onOpenFilmSimSettings = onOpenFilmSimSettings,
                                    onOpenMultiframeSettings = onOpenMultiframeSettings,
                                    onOpenLensSettings = onOpenLensSettings,
                                    dcp = null,
                                    onSelectDcp = { file -> onQuickEvent(CaptureQuickEvent.SelectDcp(state.selectedLensId, file)) },
                                    videoControls = videoControls,
                                    onToggleVideoRecording = onToggleVideoRecording,
                                    overlay = true,
                                    tight = true,
                                    // An open sheet opens over the picture (below), so the lens row stays.
                                    panelOpen = false,
                                    selectorsAlpha = cleanAlpha,
                                    openGatePanel = isVideo && bleedRatio == null,
                                    // Takes the panel's spare length: the shutter row and the PHOTO / VIDEO strip spread
                                    // out in it (CaptureControls, sideways).
                                    modifier = Modifier.fillMaxWidth().weight(1f)
                                )
                                // The read-out line in the panel, in two lines (it would read along the edge), at its far
                                // end with the time code over it in Open Gate (Paulo's picks). Over a 16:9 picture it is a
                                // small box in the panel's outer corner; its time code is at the top of the picture.
                                androidx.compose.runtime.CompositionLocalProvider(LocalMonitorTwoRows provides true) {
                                    if (isVideo) {
                                        // Open Gate: the time code and the sound meter are in the controls (option B).
                                        // While recording its figures are in the controls too (RecordingGrid).
                                        if (bleedRatio == null) {
                                            if (!videoControls.recording) VideoTimingMonitor(videoControls, compactLine = true)
                                        } else if (!cleanRecording) VideoTimingMonitor(
                                            videoControls,
                                            modifier = Modifier.align(
                                                if (DeviceLandscapeSide.turnDegrees > 0f) Alignment.End else Alignment.Start
                                            ).padding(horizontal = 8.dp).width(IntrinsicSize.Max),
                                            shape = androidx.compose.foundation.shape.RoundedCornerShape(10.dp)
                                        )
                                    } else if (quick.showInfoBar) monitor()
                                }
                            }
                        }
                    }
                } else {
                    Column(Modifier.fillMaxSize()) {
                        Spacer(Modifier.height(photoFrame.height + valuesReserve))
                        CaptureControls(
                            state = state,
                            dispatch = dispatch,
                            latestImageUri = latestImageUri,
                            onOpenLatestImage = onOpenLatestImage,
                            onOpenRenderer = onOpenRenderer,
                            onOpenFilmSimSettings = onOpenFilmSimSettings,
                            onOpenMultiframeSettings = onOpenMultiframeSettings,
                            onOpenLensSettings = onOpenLensSettings,
                            dcp = null,
                            onSelectDcp = { file -> onQuickEvent(CaptureQuickEvent.SelectDcp(state.selectedLensId, file)) },
                            videoControls = videoControls,
                            onToggleVideoRecording = onToggleVideoRecording,
                            overlay = bleedRatio != null,
                            tight = valuesBelow,
                            panelOpen = panelOpen,
                            selectorsAlpha = cleanAlpha,
                            modifier = if (compactControls) {
                                Modifier.fillMaxWidth().weight(1f)
                            } else {
                                Modifier.fillMaxWidth().height(CaptureDimens.VideoControlsClassicHeight)
                            }
                        )
                    }
                    // U5: drawn after the controls, so a sheet that takes the lens row's room is not painted over.
                    if (valuesBelow) {
                        // Rawr 17U fork: the exposure row (and what opens above it) in a frame that ends under the
                        // picture instead of at its bottom edge: a 4:3 picture is no longer covered by it. Empty parts
                        // of this frame take no touches, so focus taps still reach the viewfinder.
                        Box(
                            Modifier.align(Alignment.TopCenter).width(viewfinderWidth)
                                .height(photoFrame.height + valuesReserve + panelExtra)
                        ) {
                            // Dock layout: over a 16:9 picture the values row gets a translucent backing; the Fn row (the
                            // options that are not in the bar above) opens over the picture's foot, above the values.
                            Column(
                                Modifier.align(Alignment.BottomCenter).fillMaxWidth().occupies("foot").then(
                                    if (dockTop && bleedRatio != null && !cleanRecording) Modifier.background(Color.Black.copy(alpha = DockLayout.backingAlpha(.55f)))
                                    else Modifier
                                )
                            ) {
                            // Dock layout: the tray of an option with a list (FORMAT, CODEC), over the picture's foot.
                            if (dockTop && !cleanRecording && !panelOpen) DockTrayView()
                            if (dockTop && !cleanRecording && !panelOpen) MemTrayView(state, dispatch, renderProfiles, onSelectRenderProfile)
                            androidx.compose.runtime.LaunchedEffect(state.captureMode, dockTop, panelOpen, cleanRecording) { DockTray.close() }
                            if (dockTop && DockLayout.fnOpen && !cleanRecording && !panelOpen) {
                                CaptureTopBar(state, dispatch, onOpenSettings, videoLocked = videoLocked,
                                    vfControlsHidden = quick.anyVfControlHidden,
                                    background = Color.Black.copy(alpha = if (bleedRatio != null) DockLayout.backingAlpha(.6f) else .6f), dockPart = 2)
                            }
                            ViewfinderBottomSlot(
                                state = state,
                                dispatch = dispatch,
                                renderProfiles = renderProfiles.copy(locked = isVideo && videoLocked),
                                onSelectRenderProfile = onSelectRenderProfile,
                                modifier = Modifier.fillMaxWidth().padding(
                                    start = if (dockTop) 0.dp else CaptureDimens.ViewfinderHorizontalPadding,
                                    end = if (dockTop) 0.dp else CaptureDimens.ViewfinderHorizontalPadding,
                                    bottom = 0.dp
                                ),
                                forceCompact = isVideo,
                                forceTonemapStrip = videoTonemapStrip,
                                filmQuick = filmQuick,
                                onFilmEvent = onFilmEvent,
                                quick = viewfinderQuick,
                                onQuickEvent = onQuickEvent
                            )
                            }
                        }
                    }
                }
            }
            if (landscapePanel) {
                // U6: the read-out is in the panel beside the picture, and the panel takes this row's room too (and the
                // inset below): across it the panel is only ~200 dp, and its rows ran into the grey strip at the bottom.
            } else if (isVideo) {
                // The recording's top bar (above) has the sound meter: one meter only.
                VideoTimingMonitor(videoControls, showAudioMeter = !(recordingNow && valuesBelow))
            } else if (DockLayout.slimValues) {
                // Minimal: no footer in photo, as iG0Lka_ru drew it; the slim line under the picture has the values and
                // the controls take the room (Paulo, Dec 8).
            } else if (valuesBelow && quick.showInfoBar) {
                // Rawr 17U fork: the readout (VF CONTROLS > info bar) in the row that was blank in photo mode.
                monitor()  // the whole readout: its meter reading (manual exposure) and applied values are not on the tiles
            } else {
                // Same height and color as the video timing row, so nothing
                // above it shifts between modes.
                Spacer(
                    Modifier.fillMaxWidth().height(CaptureDimens.MonitorHeight)
                        .background(CaptureColors.Surface)
                )
            }
            if (!landscapePanel) Spacer(Modifier.height(CaptureDimens.VideoMonitorBottomInset))
        }
    }
}

/**
 * Rawr 17U fork: the exposure row under the picture instead of on it (compact layout). On by default;
 * `adb shell setprop debug.rawr.ui_values_below 0` (then restart the app) brings back the row on the picture, to
 * compare. Where the property cannot be read (host tests) the layout is the one before.
 */
internal object ValuesBelowPicture {
    val enabled: Boolean by lazy {
        try {
            com.rawr.camera.integration.SystemPropertiesUtil.get("debug.rawr.ui_values_below") != "0"
        } catch (e: Throwable) {
            false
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
private fun Modifier.viewfinderFrame(bleedRatio: Float?, photoWidth: Dp): Modifier = if (bleedRatio != null) {
    this.fillMaxWidth()
        .wrapContentHeight(Alignment.Top, unbounded = true)
        .aspectRatio(bleedRatio)
} else {
    this.width(photoWidth).aspectRatio(3f / 4f)
}

@Composable
internal fun StabilizerEffect(isVideo: Boolean, openGate: Boolean = false) {
    val context = androidx.compose.ui.platform.LocalContext.current
    var mode by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableIntStateOf(com.rawr.camera.video.StabilizerSensor.mode(context))
    }
    var levelHorizon by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(com.rawr.camera.video.StabilizerSensor.levelHorizon(context))
    }
    var resumed by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(false)
    }
    androidx.lifecycle.compose.LifecycleResumeEffect(Unit) {
        mode = com.rawr.camera.video.StabilizerSensor.mode(context)
        levelHorizon = com.rawr.camera.video.StabilizerSensor.levelHorizon(context)
        resumed = true
        onPauseOrDispose { resumed = false }
    }
    // Dock layout: the STAB cell changes the mode on the capture screen.
    val cellMode = DockLayout.stabMode
    androidx.compose.runtime.LaunchedEffect(cellMode) { if (cellMode >= 0) mode = cellMode }
    val sensor = androidx.compose.runtime.remember { com.rawr.camera.video.StabilizerSensor(context) }
    // RAW video records sensor frames with no warp: the stabiliser stays off so OIS keeps the user's setting.
    val rawCodec = com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
    androidx.compose.runtime.LaunchedEffect(resumed, isVideo, mode, levelHorizon, rawCodec, openGate) {
        sensor.configure(
            resumed && isVideo && mode > 0 && !rawCodec,
            com.rawr.camera.video.StabilizerSensor.smoothingSeconds(mode),
            levelHorizon,
            // Open Gate gets its room from a crop (video/VideoStabCrop, 1:1 pixels), so the stabilisation does not
            // zoom there.
            if (openGate) 1f else com.rawr.camera.video.StabilizerSensor.zoomFactor(mode)
        )
    }
    androidx.compose.runtime.LaunchedEffect(isVideo, mode, rawCodec) {
        com.rawr.camera.video.VideoStabCrop.setMode(if (isVideo && sensor.available && !rawCodec) mode else 0)
    }
    androidx.compose.runtime.DisposableEffect(Unit) {
        onDispose { sensor.close() }
    }
}


/**
 * Rawr 17U fork, U6: the content laid out in the region's turned size (its width is the region's height) and turned a
 * quarter towards the device's side, so it fills the region and reads upright with the phone held sideways.
 */
internal fun Modifier.turnedPanel(): Modifier = this.then(
    Modifier.layout { measurable, constraints ->
        val w = constraints.maxWidth
        val h = constraints.maxHeight
        val placeable = measurable.measure(androidx.compose.ui.unit.Constraints.fixed(h, w))
        layout(w, h) { placeable.place((w - h) / 2, (h - w) / 2) }
    }.graphicsLayer { rotationZ = DeviceLandscapeSide.turnDegrees }
)

/**
 * Rawr 17U fork: records where this sits on the screen (root pixels) in [DockLayout.occupied] while it is shown, so the
 * EDIT card can keep clear of it (Paulo, Dec 9).
 */
internal fun Modifier.occupies(key: String): Modifier = composed {
    androidx.compose.runtime.DisposableEffect(key) { onDispose { DockLayout.occupied.remove(key) } }
    onGloballyPositioned { val r = it.boundsInRoot(); if (DockLayout.occupied[key] != r) DockLayout.occupied[key] = r }
}


/**
 * Rawr 17U fork: Original is Ed's own capture screen (#188, CaptureLayout.kt). What this fork runs behind every
 * capture screen runs there too: gyro stabilisation (Settings > Video Encoder) and Do Not Disturb while recording.
 * NIGHT and the flash have no keys there, so they are off while it is shown.
 */
@Composable
internal fun ForkCaptureEffects(state: CaptureUiState, videoControls: VideoControlState, dispatch: CaptureDispatch) {
    val isVideo = state.captureMode == CaptureMode.Video
    StabilizerEffect(isVideo, state.videoResolution == com.rawr.camera.video.VideoResolutionMode.OPEN_GATE)
    androidx.compose.runtime.LaunchedEffect(Unit) { com.rawr.camera.night.NightSettings.setMode(false); com.rawr.camera.pano.PanoMode.setOn(false) }
    androidx.compose.runtime.LaunchedEffect(state.selectedLensId, state.captureMode) {
        dispatch(com.rawr.camera.architecture.SetFlashMode(0))
    }
    val recordingNow = isVideo && videoControls.recording
    val dndContext = androidx.compose.ui.platform.LocalContext.current
    androidx.compose.runtime.DisposableEffect(recordingNow) {
        if (recordingNow) com.rawr.camera.video.RecordingDnd.begin(dndContext)
        else com.rawr.camera.video.RecordingDnd.end(dndContext)
        onDispose { if (recordingNow) com.rawr.camera.video.RecordingDnd.end(dndContext) }
    }
}
