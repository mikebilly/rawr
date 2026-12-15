package com.rawr.camera.ui

import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.layout

import com.rawr.camera.i18n.tr
import android.net.Uri
import android.util.Size
import androidx.compose.foundation.Image
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.background
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.outlined.BurstMode
import com.rawr.camera.ui.icons.outlined.MovieFilter
import androidx.compose.material3.Text
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.animateDpAsState
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.withFrameMillis
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.RoundRect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.SelectLens
import com.rawr.camera.architecture.SetCaptureMode
import com.rawr.camera.architecture.ToggleFilmSim
import com.rawr.camera.architecture.ToggleMultiframe
import com.rawr.camera.architecture.TriggerCapture
import com.rawr.camera.model.CaptureControlLayout
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureSavePhase
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.LongExposureUiState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

@Composable
internal fun CaptureControls(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier,
    latestImageUri: Uri? = null,
    onOpenLatestImage: () -> Unit = {},
    onOpenRenderer: () -> Unit = {},
    onOpenFilmSimSettings: () -> Unit = {},
    onOpenMultiframeSettings: () -> Unit = {},
    onOpenLensSettings: (String) -> Unit = {},
    dcp: com.rawr.camera.model.DcpQuickState? = null,
    onSelectDcp: (String?) -> Unit = {},
    videoControls: VideoControlState = VideoControlState(),
    onToggleVideoRecording: () -> Unit = {},
    /** Transparent background for floating over a bleeding viewfinder (16:9 video, 3:2/16:9 photo). */
    overlay: Boolean = false,
    /**
     * Rawr 17U fork: smaller gaps around the lens, shutter and mode rows (compact layout), for the layout that keeps
     * the exposure row under the picture (CaptureLayout, ValuesBelowPicture): 20 dp less in all.
     */
    tight: Boolean = false,
    /** Rawr 17U fork, U5: a FILM / LOOK sheet is open in the lens row's room (PanelPlace): the row gives way. */
    panelOpen: Boolean = false,
    /** Lens and mode selectors fade out while recording (17U clean recording view). */
    selectorsAlpha: Float = 1f,
    /** Rawr 17U fork, U6: video whose picture ends at the panel (Open Gate): the panel holds the recording clock. */
    openGatePanel: Boolean = false
) {
    val isVideo = state.captureMode == CaptureMode.Video
    // Lens switching and mode switching are disabled while a video recording
    // is active; the native session must not bounce mid-record.
    val recordingLock = isVideo && (videoControls.recording || videoControls.busy)
    // Rawr 17U fork: the lens changes while recording (the file keeps going; ~0.6 s of still picture at the switch),
    // in HEVC/APV. Not in RAW video; in Open Gate only to lenses whose RAW fills the frame (checked on the tap).
    val lensSwitchWhileRecording = isVideo && videoControls.recording && !videoControls.busy &&
        com.rawr.camera.video.VideoCodecSettings.codec != com.rawr.camera.video.VideoCodecSettings.Codec.Raw
    val lensLock = recordingLock && !lensSwitchWhileRecording
    // Rawr 17U fork: the front lens in use as the main camera leaves no front camera for the box (FrontPip).
    val frontMainLens = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }?.isFrontLens() == true
    if (isVideo || DockLayout.effectiveLayout(state.captureLayout) == CaptureControlLayout.Compact) {
        // Shared bottom cluster: identical heights and element positions in
        // both modes. The center swaps photo shutter <-> 70dp record button;
        // video sides stay empty (same row height); the mode strip is always
        // below. No thumbnail, MERGED, or FILM in video mode.
        Column(
            modifier
                // Dock layout: over a 16:9 picture the lens line and the shutter row get the dock's translucent backing
                // (gone with the controls in a clean recording).
                .background(
                    if (!overlay) CaptureColors.Surface
                    else if (DockLayout.rowActive) Color.Black.copy(alpha = DockLayout.backingAlpha(.55f) * selectorsAlpha)
                    else Color.Transparent
                )
                // U6: the panel beside the picture is narrow; its rows keep 4 dp from its sides.
                .padding(horizontal = if (PanelPlace.sideways) 4.dp else 12.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            // The row above the picture gone: the lenses, the shutter row and the modes share the room it left.
            verticalArrangement = if (DockLayout.spreadControls && tight && !PanelPlace.sideways) Arrangement.SpaceEvenly
                else Arrangement.Top
        ) {
            // Rawr 17U fork, regrouped capture screen: the tape of the value in hand opens here, in place of the lens
            // row (which keeps its room, hidden), so the picture stays whole.
            // Dock layout: the tape opens over the picture's foot, above the values row (the lenses stay).
            androidx.compose.runtime.SideEffect { SliderBar.inControls = tight && !DockLayout.active }
            val teleTape = tight && SliderBar.spec == null && !TeleZoomSheetState.alwaysOnNow && TeleZoomSheetState.barShown &&
                TeleZoomSheetState.shownStyle.aboveRow && state.teleZoomAvailable() && !state.whiteBalancePanelOpen &&
                !LookSheetState.open
            // Dock layout: the tape opens in the options row instead (CaptureLayout), so the lenses stay on screen.
            val tape = ((tight && SliderBar.spec != null) || teleTape) && !panelOpen && !DockLayout.active
            Box(
                Modifier.fillMaxWidth()
                    .onGloballyPositioned { if (tight) PanelPlace.lensRowPx = it.size.height }
                    .padding(top = if (tight) 4.dp else 10.dp),
                contentAlignment = Alignment.Center
            ) {
                LensAndDcpSelector(
                    dcp = dcp,
                    onSelectDcp = onSelectDcp,
                    grouped = true,
                    state = state,
                    dispatch = dispatch,
                    onOpenLensSettings = onOpenLensSettings,
                    enabled = !lensLock && !tape && !panelOpen,
                    // Stays on screen while a recording that can change lens runs (the user's pick, Dec 15): the dial
                    // works straight away, with no tap first to bring the controls back.
                    modifier = Modifier.graphicsLayer {
                        alpha = if (tape || panelOpen) 0f else if (lensSwitchWhileRecording) 1f else selectorsAlpha
                    }
                )
                if (tape) {
                    Box(Modifier.matchParentSize().pointerInput(Unit) { detectTapGestures { } }) {
                        if (teleTape) TeleZoomSheet(state, dispatch, Modifier.fillMaxSize(), inPlace = true)
                        else SliderBarView(Modifier.fillMaxSize(), inPlace = true)
                    }
                }
            }
            if (PanelPlace.sideways) {
                // U6, the narrow panel beside the picture. Photo: multiframe, FILM and LOOK in one row, then the
                // gallery and the shutter. Open Gate video (Paulo's pick, option B): a large time code with the
                // recording time left, then the sound meter, the record button and LOOK. The PHOTO / VIDEO strip
                // sits lower, the spare length around the shutter row.
                val openGateVideo = isVideo && openGatePanel
                // Dock: multiframe, FILM and LOOK are cells (the options along the picture's top, and Fn).
                if (!isVideo && !DockLayout.on) {
                    Row(
                        Modifier.fillMaxWidth().padding(top = 6.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.CenterHorizontally),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        PhotoLookToggles(state, dispatch, onOpenFilmSimSettings, onOpenMultiframeSettings)
                        LookSheetButton(Modifier.graphicsLayer { alpha = selectorsAlpha })
                    }
                }
                Spacer(Modifier.weight(1f))
                if (openGateVideo) RecordingClock(videoControls)
                Row(
                    Modifier.fillMaxWidth().padding(top = 6.dp, bottom = 4.dp),
                    horizontalArrangement = Arrangement.SpaceEvenly,
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    if (isVideo && DockLayout.on && !openGateVideo && recordingLock) {
                        // Not while recording (as in portrait): its room kept so the shutter stays where it was.
                        Spacer(Modifier.size(52.dp))
                    } else if (!isVideo || (DockLayout.on && !openGateVideo)) {
                        Thumbnail(state = state, imageUri = latestImageUri, onClick = onOpenLatestImage,
                            onLongClick = onOpenRenderer, modifier = Modifier, size = 52.dp)
                    } else if (openGateVideo) {
                        // While recording the sound meter is in the figures under the shutter (RecordingGrid): its
                        // room kept, so the shutter stays where it was.
                        Box(Modifier.width(52.dp).height(100.dp), contentAlignment = Alignment.Center) {
                            if (!videoControls.recording) AudioMeter(videoControls.audio, recording = false,
                                modifier = Modifier.uprightMeter())
                        }
                    }
                    if (isVideo) {
                        VideoRecordButton(state = videoControls, orientation = state.orientation,
                            onClick = onToggleVideoRecording, countingDown = state.selfTimerRemainingMs != null)
                    } else {
                        Shutter(dispatch = dispatch, modifier = Modifier, countingDown = state.selfTimerRemainingMs != null,
                            longExposure = state.longExposure)
                    }
                    // Dock: Fn as a disc (small beside the shutter, so a press meant for the shutter does not land on it).
                    if (DockLayout.on) DockFnButton(Modifier.graphicsLayer { alpha = selectorsAlpha })
                    else if (isVideo) LookSheetButton(Modifier.graphicsLayer { alpha = selectorsAlpha })
                    else Spacer(Modifier.size(52.dp))
                    // Rawr 17U fork: the front camera in the video (Settings > Video > Front camera).
                    if (isVideo && !DockLayout.on) FrontPipButton(locked = recordingLock, frontMain = frontMainLens, modifier = Modifier.graphicsLayer { alpha = selectorsAlpha })
                }
                Spacer(Modifier.weight(1f))
                // Open Gate, recording: the recording's figures in the strip's place (it does nothing while one runs)
                // and the read-out line's under it (Paulo's pick, Dec 13).
                if (openGateVideo && videoControls.recording) RecordingGrid(
                    videoControls, Modifier.align(Alignment.CenterHorizontally).padding(bottom = 6.dp)
                ) else ModeSelectorStrip(
                    state = state,
                    dispatch = dispatch,
                    enabled = !recordingLock,
                    modifier = Modifier.padding(bottom = 2.dp).graphicsLayer { alpha = selectorsAlpha }
                )
            } else {
            Row(
                Modifier.fillMaxWidth().padding(top = if (tight) 6.dp else 12.dp, bottom = if (tight) 4.dp else 8.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                Box(Modifier.weight(1f), contentAlignment = Alignment.Center) {
                    // Rawr 17U fork: LOOK next to the shutter (LookSheet.kt), the gallery further out, mirroring
                    // multiframe and FILM on the other side; video has LOOK alone.
                    Row(
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        // Dock layout: the gallery in VIDEO too (the newest capture, photo or video); not while a
                        // recording runs (Paulo, Dec 7: it stayed on screen, a tap there only opens the last file).
                        if (!isVideo || (DockLayout.rowActive && !recordingLock)) {
                            Thumbnail(
                                state = state,
                                imageUri = latestImageUri,
                                onClick = onOpenLatestImage,
                                onLongClick = onOpenRenderer,
                                modifier = Modifier.graphicsLayer { alpha = if (isVideo) selectorsAlpha else 1f },
                                size = 52.dp
                            )
                        }
                        // Dock layout: the look is a cell of the row above the picture.
                        if (!DockLayout.rowActive) LookSheetButton(Modifier.graphicsLayer { alpha = selectorsAlpha })
                    }
                }
                if (isVideo) {
                    VideoRecordButton(
                        state = videoControls,
                        orientation = state.orientation,
                        onClick = onToggleVideoRecording,
                        countingDown = state.selfTimerRemainingMs != null
                    )
                } else {
                    Shutter(
                        dispatch = dispatch,
                        modifier = Modifier,
                        countingDown = state.selfTimerRemainingMs != null,
                        longExposure = state.longExposure
                    )
                }
                Box(Modifier.weight(1f), contentAlignment = Alignment.Center) {
                    if (DockLayout.rowActive) {
                        // Dock layout: multiframe, FILM and FRONT are cells; Fn opens the rest of the options.
                        DockFnButton(Modifier.graphicsLayer { alpha = selectorsAlpha })
                    } else if (!isVideo) {
                        PhotoLookToggles(state, dispatch, onOpenFilmSimSettings, onOpenMultiframeSettings)
                    } else {
                        // Rawr 17U fork: the front camera in the video (Settings > Video > Front camera).
                        FrontPipButton(locked = recordingLock, frontMain = frontMainLens, modifier = Modifier.graphicsLayer { alpha = selectorsAlpha })
                    }
                }
            }
            ModeSelectorStrip(
                state = state,
                dispatch = dispatch,
                enabled = !recordingLock,
                modifier = Modifier.padding(bottom = if (tight) 2.dp else 6.dp).graphicsLayer { alpha = selectorsAlpha }
            )
            }
        }
        return
    }
    Box(modifier.background(if (overlay) Color.Transparent else CaptureColors.Surface)) {
        LensAndDcpSelector(
            dcp = dcp,
            onSelectDcp = onSelectDcp,
            state = state,
            dispatch = dispatch,
            onOpenLensSettings = onOpenLensSettings,
            modifier = Modifier.align(Alignment.TopCenter).padding(top = 5.dp)
        )
        Shutter(
            dispatch = dispatch,
            modifier = Modifier.align(Alignment.TopCenter).padding(top = 39.dp),
            countingDown = state.selfTimerRemainingMs != null,
            longExposure = state.longExposure
        )
        ModeSelectorStrip(
            state = state,
            dispatch = dispatch,
            modifier = Modifier.align(Alignment.BottomCenter).padding(bottom = 8.dp)
        )
        Thumbnail(
            state = state,
            imageUri = latestImageUri,
            onClick = onOpenLatestImage,
            onLongClick = onOpenRenderer,
            modifier = Modifier.align(Alignment.TopStart).padding(start = 34.dp, top = 50.dp)
        )
        Row(
            Modifier.fillMaxWidth().padding(horizontal = 12.dp).padding(top = 50.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            Spacer(Modifier.weight(1f))
            Spacer(Modifier.width(CaptureDimens.ShutterOuter))
            Box(Modifier.weight(1f), contentAlignment = Alignment.Center) {
                PhotoLookToggles(state, dispatch, onOpenFilmSimSettings, onOpenMultiframeSettings)
            }
        }
    }
}

@Composable
private fun PhotoLookToggles(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    onOpenFilmSimSettings: () -> Unit,
    onOpenMultiframeSettings: () -> Unit
) {
    Row(
        horizontalArrangement = Arrangement.spacedBy(8.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        CompactSidePill(
            icon = Icons.Outlined.BurstMode,
            label = when (state.multiframeAlgorithm) {
                com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusQuality -> "HDR+ Q"
                com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusBracketed -> "HDR+ B"
                com.rawr.camera.settings.model.MultiframeMergeAlgorithm.Rexture -> "REXTURE"
            },
            active = state.experimentalMultiframeEnabled,
            testTag = CaptureTestTags.COMPACT_MULTIFRAME,
            contentDescription = if (state.experimentalMultiframeEnabled) {
                "Multiframe on. Tap to turn off. Long press for settings."
            } else {
                "Multiframe off. Tap to turn on. Long press for settings."
            },
            onClick = { dispatch(ToggleMultiframe) },
            onLongClick = onOpenMultiframeSettings,
            onLongClickLabel = "Multiframe settings",
            modifier = Modifier
        )
        CompactSidePill(
            icon = Icons.Outlined.MovieFilter,
            label = "FILM",
            active = state.filmSimEnabled,
            testTag = CaptureTestTags.COMPACT_FILMSIM,
            contentDescription = if (state.filmSimEnabled) {
                "Film simulation on. Tap to turn off. Long press for settings."
            } else {
                "Film simulation off. Tap to turn on. Long press for settings."
            },
            onClick = { dispatch(ToggleFilmSim) },
            onLongClick = onOpenFilmSimSettings,
            onLongClickLabel = "Film simulation settings",
            modifier = Modifier
        )
    }
}

@Composable
internal fun LensSelector(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier,
    enabled: Boolean = true,
    onOpenLensSettings: (String) -> Unit = {},
    /** Boxed two-line buttons (Tele Zoom style); false keeps the bare text row (classic layout). */
    buttons: Boolean = false
) {
    val haptics = LocalCaptureHaptics.current
    // Rawr 17U fork: a sideways drag on the lenses opens the zoom dial (ZoomDial.kt); a tap still picks a lens.
    ZoomDialPopup()
    // Scrolls sideways when a long lens list exceeds the screen width.
    Row(
        modifier.zoomDialDrag(true) { haptics.detent() }
            .horizontalScroll(androidx.compose.foundation.rememberScrollState()),
        horizontalArrangement = Arrangement.spacedBy(if (buttons) 6.dp else 3.dp)
    ) {
        // Rawr 17U fork: one tele button (TeleOpticalZoom.visibleLenses).
        com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses).forEach { lens ->
            val lensSelected = state.selectedLensId == lens.id
            val buttonShape = RoundedCornerShape(10.dp)
            Box(
                Modifier
                    .widthIn(min = if (buttons) 44.dp else 32.dp)
                    .height(if (buttons) 44.dp else 28.dp)
                    .then(
                        if (buttons) {
                            Modifier
                                .flatPanel(
                                    if (lensSelected) {
                                        CaptureColors.Accent.copy(alpha = if (enabled) 1f else .45f)
                                    } else {
                                        CaptureFlat.fill(Color(0xFF141414))
                                    },
                                    buttonShape
                                ).border(
                                    1.dp,
                                    if (lensSelected) Color.Transparent else CaptureFlat.outline(Color(0xFF262626)),
                                    buttonShape
                                )
                        } else {
                            Modifier
                        }
                    )
                    .testTag(CaptureTestTags.lens(lens.id))
                    .then(
                        if (enabled) {
                            // Long press opens this lens's profile in settings.
                            Modifier.captureCombinedClickable(
                                shape = CaptureTextRippleShape,
                                onLongClickLabel = "${lens.displayName} lens settings",
                                onLongClick = {
                                    haptics.selection()
                                    onOpenLensSettings(lens.id)
                                }
                            ) {
                                haptics.selection()
                                dispatch(SelectLens(lens.id))
                            }
                        } else {
                            Modifier
                        }
                    )
                    .semantics {
                        contentDescription = "Lens ${lens.displayName}" +
                            if (enabled) ". Long press for settings." else " (unavailable while recording)"
                        role = Role.RadioButton
                        selected = lensSelected
                        if (!enabled) disabled()
                    }.then(if (buttons) Modifier.padding(horizontal = 8.dp) else Modifier),
                contentAlignment = Alignment.Center
            ) {
                if (buttons) {
                    // "3.2x 50MP": the zoom on top, the rest below in small mono.
                    val name = com.rawr.camera.model.TeleOpticalZoom.displayName(lens, state.teleZoomMm).trim()
                    val split = name.indexOf(' ')
                    val top = if (split > 0) name.substring(0, split) else name
                    val bottom = if (split > 0) name.substring(split + 1).trim() else ""
                    val dim = if (enabled) 1f else .5f
                    Column(
                        horizontalAlignment = Alignment.CenterHorizontally,
                        modifier = Modifier.uprightInLandscape(state.orientation)
                    ) {
                        Text(
                            top,
                            color = (if (lensSelected) Color.White else Color.White.copy(alpha = .9f)).copy(alpha = dim),
                            fontWeight = FontWeight.SemiBold,
                            fontSize = 14.sp,
                            lineHeight = 16.sp,
                            maxLines = 1
                        )
                        if (bottom.isNotEmpty()) {
                            Text(
                                bottom,
                                color = (if (lensSelected) CaptureColors.OnAccentSoft else Color(0xFF8C8C8C)).copy(alpha = dim),
                                fontFamily = CaptureMono,
                                fontSize = 9.sp,
                                lineHeight = 11.sp,
                                letterSpacing = .5.sp,
                                maxLines = 1
                            )
                        }
                    }
                } else {
                Text(
                    com.rawr.camera.model.TeleOpticalZoom.displayName(lens, state.teleZoomMm),
                    color =
                        if (state.selectedLensId ==
                            lens.id
                        ) {
                            if (enabled) CaptureColors.Accent else CaptureColors.Accent.copy(alpha = .45f)
                        } else {
                            Color.White.copy(alpha = if (enabled) .38f else .18f)
                        },
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.Bold,
                    fontSize = 10.sp,
                    modifier = Modifier.uprightInLandscape(state.orientation)
                )
                }
            }
        }
    }
}

/**
 * PHOTO | VIDEO text strip below the shutter, in the render-profile strip
 * language (bare mono text, accent = active). Shared by both modes; locked
 * (with lens selection) while a video recording is active.
 */
@Composable
internal fun ModeSelectorStrip(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier,
    enabled: Boolean = true
) {
    val haptics = LocalCaptureHaptics.current
    // Rawr 17U fork: five tabs did not fit the landscape column (Paulo, Dec 13: PANO cut off); narrower padding and
    // letter spacing there, still no scrolling.
    BoxWithConstraints(modifier) {
    val compact = constraints.hasBoundedWidth && maxWidth < 300.dp
    // Landscape (compact): a step smaller type, and the room it frees goes between the words (Paulo, Dec 13: the
    // first try was very cramped).
    val tabPad = if (compact) 6.dp else 9.dp
    // Rawr 17U fork: PHOTO / VIDEO as a capsule with the active mode filled in the accent colour (was two text labels).
    Row(
        Modifier
            .testTag(CaptureTestTags.MODE_SELECTOR)
            // Dock layout: the modes are plain text, the one in use white with a dot under it.
            .then(if (DockLayout.on) Modifier.dockTrack() else Modifier.flatPanel(CaptureFlat.fill(Color(0xFF1A1A1A)), RoundedCornerShape(50)))
            .padding(3.dp),
        horizontalArrangement = Arrangement.spacedBy(0.dp, Alignment.CenterHorizontally),
        verticalAlignment = Alignment.CenterVertically
    ) {
        // Rawr 17U fork: PHOTO, VIDEO, NIGHT (NIGHT is Photo with the Night plan; from apos-fandango's rawr-xiaomi14u).
        // LONG (Paulo, Dec 13: long exposure is not a night thing, so its own tab; Smooth / Light trails from
        // apos-fandango's rawr-xiaomi14u): Photo with the Night machinery on its Motion plans. Fixed tabs, no scrolling.
        val nightOn by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
        val nightFamily by com.rawr.camera.night.NightSettings.family.collectAsState()
        // PANO (from apos-fandango's rawr-xiaomi14u): Photo with the pano set (pano/PanoMode); the fifth tab.
        val panoOn by com.rawr.camera.pano.PanoMode.on.collectAsState()
        val sky = com.rawr.camera.night.NightFamily.Sky
        val motion = com.rawr.camera.night.NightFamily.Motion
        data class Tab(val mode: CaptureMode, val nightTab: Boolean, val family: com.rawr.camera.night.NightFamily, val pano: Boolean = false)
        listOf(Tab(CaptureMode.Photo, false, sky), Tab(CaptureMode.Video, false, sky), Tab(CaptureMode.Photo, true, sky),
            Tab(CaptureMode.Photo, true, motion), Tab(CaptureMode.Photo, false, sky, pano = true)).forEach { (mode, nightTab, family, panoTab) ->
            val isSelected = state.captureMode == mode && (mode == CaptureMode.Video ||
                (panoTab == panoOn && nightTab == nightOn && (!nightTab || family == nightFamily)))
            val longTab = nightTab && family == motion
            val label = tr(if (panoTab) "PANO" else if (longTab) "LONG" else if (nightTab) "NIGHT" else if (mode == CaptureMode.Photo) "PHOTO" else "VIDEO")
            Box(
                Modifier
                    .height(28.dp)
                    .dockDotInside(isSelected && DockLayout.on)
                    .then(if (DockLayout.on) Modifier.dockThumb(isSelected, dot = true) else Modifier)
                    .then(
                        if (isSelected && !DockLayout.on) {
                            Modifier.background(
                                if (enabled) CaptureColors.Accent else CaptureColors.Accent.copy(alpha = .45f),
                                RoundedCornerShape(50)
                            )
                        } else {
                            Modifier
                        }
                    )
                    .testTag(CaptureTestTags.captureMode(if (panoTab) "Pano" else if (longTab) "Long" else if (nightTab) "Night" else mode.name))
                    .then(
                        if (enabled) {
                            Modifier.captureClickable(shape = RoundedCornerShape(50)) {
                                if (!isSelected && com.rawr.camera.night.NightRun.run.value == null &&
                                    !com.rawr.camera.pano.PanoMode.set.inSet && com.rawr.camera.burst.BurstDrive.run.value == null) {
                                    com.rawr.camera.pano.PanoMode.setOn(panoTab)
                                    haptics.selection()
                                    if (nightTab) com.rawr.camera.night.NightSettings.setFamily(family)
                                    com.rawr.camera.night.NightSettings.setMode(nightTab)
                                    if (state.captureMode != mode) dispatch(SetCaptureMode(mode))
                                }
                            }
                        } else {
                            Modifier
                        }
                    )
                    .semantics {
                        contentDescription = "$label mode" + if (isSelected) ", active" else "" +
                            if (enabled) "" else " (unavailable while recording)"
                        role = Role.Tab
                        selected = isSelected
                        if (!enabled) disabled()
                    }
                    // The tab in use draws its dot 9 dp in: room for it before every tab's text, so the dot sits clear
                    // of the first letter (Paulo, Dec 13) and the tabs keep their places when another is picked. In
                    // landscape only the tab in use takes it (the five barely fit). After the click, so its ripple
                    // fills the whole tab (Paulo, Dec 13: it lit only the text, the key looked half drawn).
                    .padding(start = tabPad + if (DockLayout.on && DockLayout.relief && (isSelected || !compact)) 6.dp else 0.dp, end = tabPad),
                contentAlignment = Alignment.Center
            ) {
                Text(
                    label,
                    // On the accent fill: black on a light accent (MONO), white on a dark one.
                    color = if (DockLayout.on) {
                        if (isSelected) (if (DockLayout.relief) Color.White else DockLayout.AccentText).copy(alpha = if (enabled) 1f else .6f)
                        else Color(0xFF6F7278).copy(alpha = if (enabled) 1f else .5f)
                    } else if (isSelected) {
                        CaptureColors.OnAccent.copy(alpha = if (enabled) 1f else .6f)
                    } else {
                        Color.White.copy(alpha = if (enabled) .45f else .18f)
                    },
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.Bold,
                    fontSize = if (compact) 9.sp else 10.sp,
                    letterSpacing = if (compact) 0.sp else .4.sp
                )
            }
        }
    }
    }
}

@Composable
internal fun Shutter(
    dispatch: CaptureDispatch,
    modifier: Modifier,
    countingDown: Boolean = false,
    longExposure: LongExposureUiState = LongExposureUiState()
) {
    val haptics = LocalCaptureHaptics.current
    // Rawr 17U fork, NIGHT (from apos-fandango's rawr-xiaomi14u): the shutter plans and takes the Night shot; during a
    // run it is a stop square (the frames in are merged).
    val night by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
    // Rawr 17U fork: DRIVE on BURST (Photo): the shutter starts / stops a burst (burst/BurstDrive).
    val burstDrive by com.rawr.camera.burst.BurstDrive.on.collectAsState()
    val nightRun by com.rawr.camera.night.NightRun.run.collectAsState()
    val burstRun by com.rawr.camera.burst.BurstDrive.run.collectAsState()
    val panoOnNow by com.rawr.camera.pano.PanoMode.on.collectAsState()
    val panoInSet = panoOnNow && com.rawr.camera.pano.PanoMode.set.inSet
    // The ring runs from the press over queue + exposure + readout: the HAL
    // can report capture start a full exposure late, so waiting for it would
    // show a spinner through the whole exposure and flash the ring.
    val exposing = longExposure.active
    var exposureProgress by remember(longExposure.startMs, longExposure.activeNs) {
        mutableStateOf(longExposure.progressAt(android.os.SystemClock.uptimeMillis()))
    }
    if (exposing && !longExposure.waiting) {
        LaunchedEffect(longExposure.startMs, longExposure.activeNs) {
            while (true) {
                exposureProgress = longExposure.progressAt(android.os.SystemClock.uptimeMillis())
                withFrameMillis { }
            }
        }
    }
    var pressed by remember { mutableStateOf(false) }
    val pressScale by animateFloatAsState(
        targetValue = if (pressed) .94f else 1f,
        animationSpec = tween(durationMillis = 90),
        label = "shutterPressScale"
    )
    val pressAlpha by animateFloatAsState(
        targetValue = if (pressed) .6f else 1f,
        animationSpec = tween(durationMillis = 90),
        label = "shutterPressAlpha"
    )
    Box(
        modifier
            .size(CaptureDimens.ShutterOuter)
            .testTag(CaptureTestTags.SHUTTER)
            .graphicsLayer {
                scaleX = pressScale
                scaleY = pressScale
                alpha = pressAlpha
            }
            // Dock layout, relief: the button sits in a dark recessed ring (was a white outline).
            .then(
                if (DockLayout.relief) Modifier.background(Color(0xFF050505), CircleShape).border(1.dp, Color.White.copy(alpha = .10f), CircleShape)
                else Modifier.border(2.dp, Color.White.copy(alpha = .86f), CircleShape)
            )
            .semantics {
                role = Role.Button
                contentDescription = if (countingDown) "Cancel self timer" else "Shutter"
                onClick {
                    haptics.capture()
                    if (com.rawr.camera.pano.PanoMode.press()) Unit
                    else if (burstDrive && !night) com.rawr.camera.burst.BurstDrive.shutterAction()?.let(dispatch) ?: com.rawr.camera.burst.BurstDrive.press()
                    else dispatch(if (night) com.rawr.camera.night.NightControl.pressAction() else TriggerCapture)
                    true
                }
            }.pointerInput(Unit) {
                detectTapGestures(onPress = {
                    pressed = true
                    try {
                        haptics.capture()
                        if (com.rawr.camera.pano.PanoMode.press()) Unit
                    else if (burstDrive && !night) com.rawr.camera.burst.BurstDrive.shutterAction()?.let(dispatch) ?: com.rawr.camera.burst.BurstDrive.press()
                    else dispatch(if (night) com.rawr.camera.night.NightControl.pressAction() else TriggerCapture)
                        tryAwaitRelease()
                    } finally {
                        pressed = false
                    }
                })
            },
        contentAlignment = Alignment.Center
    ) {
        if ((night && nightRun != null) || (!night && burstRun != null) || panoInSet) {  // a stop square while a burst runs too
            Box(Modifier.size(28.dp).background(CaptureColors.Danger, RoundedCornerShape(6.dp)))
        } else Box(
            Modifier.size(CaptureDimens.ShutterInner)
                .then(
                    if (DockLayout.relief) Modifier.background(
                        androidx.compose.ui.graphics.Brush.verticalGradient(listOf(Color(0xFFF6F6F6), Color(0xFFBDBDBD))),
                        CircleShape, alpha = if (exposing) .35f else 1f
                    ) else Modifier.background(Color(0xFFF5F5F5).copy(alpha = if (exposing) .35f else 1f), CircleShape)
                )
        )
        if (exposing) {
            // Pending sensor start and very short waits (full-size switch at the
            // viewfinder exposure) use an indeterminate arc; real deferred
            // exposures fill the timed ring. See LongExposureUiState.waiting.
            val waiting = longExposure.waiting
            if (waiting) {
                val spin by rememberInfiniteTransition(label = "shutterWait").animateFloat(
                    initialValue = 0f,
                    targetValue = 360f,
                    animationSpec = infiniteRepeatable(tween(durationMillis = 900, easing = LinearEasing)),
                    label = "shutterWaitAngle"
                )
                androidx.compose.foundation.Canvas(Modifier.matchParentSize()) {
                    val stroke = 4.dp.toPx()
                    drawArc(
                        color = Color.White,
                        startAngle = spin - 90f,
                        sweepAngle = 90f,
                        useCenter = false,
                        topLeft = androidx.compose.ui.geometry.Offset(stroke / 2f, stroke / 2f),
                    size = androidx.compose.ui.geometry.Size(size.width - stroke, size.height - stroke),
                    style = androidx.compose.ui.graphics.drawscope.Stroke(width = stroke)
                )
                }
            } else {
                androidx.compose.foundation.Canvas(Modifier.matchParentSize()) {
                    val stroke = 4.dp.toPx()
                    drawArc(
                        color = Color.White,
                        startAngle = -90f,
                        sweepAngle = 360f * exposureProgress,
                        useCenter = false,
                        topLeft = androidx.compose.ui.geometry.Offset(stroke / 2f, stroke / 2f),
                        size = androidx.compose.ui.geometry.Size(size.width - stroke, size.height - stroke),
                        style = androidx.compose.ui.graphics.drawscope.Stroke(width = stroke)
                    )
                }
            }
        }
    }
}

@Composable
internal fun Thumbnail(
    state: CaptureUiState,
    imageUri: Uri?,
    onClick: () -> Unit,
    modifier: Modifier,
    onLongClick: () -> Unit = {},
    /** Rawr 17U fork: 52 dp beside the LOOK, multiframe and FILM buttons in the compact row. */
    size: Dp = CaptureDimens.Thumbnail
) {
    val context = LocalContext.current
    var thumbnail by remember(imageUri) { mutableStateOf<android.graphics.Bitmap?>(null) }
    LaunchedEffect(imageUri) {
        thumbnail =
            imageUri?.let { uri ->
                withContext(Dispatchers.IO) {
                    // DNG-only captures: the platform thumbnailer cannot decode most RAWs.
                    if (com.rawr.camera.storage.GalleryMediaStore(context).isDng(uri)) {
                        com.rawr.camera.renderer.library.DngLibrary.get(context).thumbnail(uri)
                    } else {
                        runCatching { context.contentResolver.loadThumbnail(uri, Size(256, 256), null) }.getOrNull()
                    }
                }
            }
    }
    // Follows Settings > Control Style > Button shape (PILL: a circle, the thumbnail is square).
    val shape = CapturePalette.shape(12.dp)
    // Layout-stable loader: the outer Box is always exactly Thumbnail size.
    // Processing/failed states only change border drawing + semantics, never
    // add/remove measured children, so the MERGED pill and shutter row can't shift.
    // A press native has not accepted yet is processing too once its hold
    // ends: a full-size burst copies its frames after the exposure, before the
    // capture is registered. Until then the status pill shows the hold.
    val isProcessing =
        (state.bracketHoldPresses > 0 && !state.bracketHoldActive && !state.longExposure.active) ||
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngProcessing || it.phase == CaptureSavePhase.JpegProcessing
            }
    val hasFailed =
        !isProcessing &&
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngFailed || it.phase == CaptureSavePhase.JpegFailed
            }
    val isSaved =
        !isProcessing &&
            !hasFailed &&
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngSaved || it.phase == CaptureSavePhase.JpegSaved
            }
    // Smooth state transitions: border color/width animate, glow overlays crossfade.
    val borderColor by animateColorAsState(
        targetValue =
            when {
                hasFailed -> CaptureColors.Danger
                isSaved -> CaptureColors.Success
                isProcessing -> CaptureColors.Line.copy(alpha = .35f)
                else -> CaptureColors.Line
            },
        animationSpec = tween<Color>(durationMillis = 250),
        label = "thumbnailBorderColor"
    )
    val borderWidth by animateDpAsState(
        targetValue = if (hasFailed || isProcessing || isSaved) 2.dp else 1.dp,
        animationSpec = tween<Dp>(durationMillis = 250),
        label = "thumbnailBorderWidth"
    )

    Box(
        modifier.size(size).then(if (DockLayout.relief) Modifier.dockFrame(12.dp) else Modifier),
        contentAlignment = Alignment.Center
    ) {
        Box(
            Modifier
                .fillMaxSize()
                .testTag(CaptureTestTags.THUMBNAIL)
                .clip(shape)
                .background(Color(0xFF6E6E6E), shape)
                .border(width = borderWidth, color = borderColor, shape = shape)
                .captureCombinedClickable(shape = shape, onClick = { if (imageUri != null) onClick() }, onLongClickLabel = "Open Renderer", onLongClick = onLongClick)
                .semantics {
                    role = Role.Button
                    contentDescription =
                        when {
                            isProcessing -> "Processing image"
                            hasFailed -> "Last save failed"
                            isSaved -> "Image saved"
                            imageUri != null -> "Open last image"
                            else -> "No captured image yet"
                        }
                }
        ) {
            thumbnail?.let { bitmap ->
                Image(
                    bitmap = bitmap.asImageBitmap(),
                    contentDescription = null,
                    contentScale = ContentScale.Crop,
                    modifier = Modifier.fillMaxSize()
                )
            }
        }
        AnimatedVisibility(
            visible = isProcessing,
            enter = fadeIn(tween(250)),
            exit = fadeOut(tween(300)),
            modifier = Modifier.fillMaxSize()
        ) {
            ThumbnailProcessingGlow()
        }
        AnimatedVisibility(
            visible = isSaved,
            enter = fadeIn(tween(250)),
            exit = fadeOut(tween(300)),
            modifier = Modifier.fillMaxSize()
        ) {
            ThumbnailSuccessGlow()
        }
    }
}

/**
 * Traveling-highlight outline drawn around the thumbnail while a capture is
 * processing. The rounded-rect geometry stays fixed; only a bright segment
 * loops around it (marching-ant dash phase). Draw-only overlay inside the
 * fixed-size thumbnail Box, so it never affects measurement or shifts
 * surrounding controls.
 */
@Composable
private fun ThumbnailProcessingGlow() {
    val transition = rememberInfiniteTransition(label = "thumbnailProcessing")
    // Phase target is set per-frame from the measured perimeter (see below),
    // so seed the animation with a 0..1 progress and scale it in draw.
    val progress by transition.animateFloat(
        initialValue = 0f,
        targetValue = 1f,
        animationSpec = infiniteRepeatable(animation = tween<Float>(durationMillis = 1400, easing = LinearEasing)),
        label = "thumbnailProgress"
    )
    Box(
        Modifier
            .fillMaxSize()
            .testTag(CaptureTestTags.THUMBNAIL_PROCESSING)
            .drawBehind {
                // Must match the Thumbnail clip shape above.
                val corner = CapturePalette.cornerPx(12.dp.toPx(), 16.dp.toPx(), size.minDimension)
                val rect = Rect(Offset.Zero, size)
                val path = Path().apply { addRoundRect(RoundRect(rect, CornerRadius(corner, corner))) }
                // Exact outline length so the traveling segment loops seamlessly.
                val w = size.width
                val h = size.height
                val perimeter = 2f * (w + h) - 8f * corner + 2f * kotlin.math.PI.toFloat() * corner
                val segment = perimeter * .28f
                val phase = progress * perimeter
                val march = PathEffect.dashPathEffect(floatArrayOf(segment, perimeter - segment), phase)
                val glowMarch =
                    PathEffect.dashPathEffect(floatArrayOf(segment, perimeter - segment), phase)
                // Static dim base + soft halo keep the full outline visible.
                drawPath(
                    path = path,
                    color = CaptureColors.Line.copy(alpha = .35f),
                    style = Stroke(width = 2.dp.toPx())
                )
                drawPath(
                    path = path,
                    color = CaptureColors.Accent.copy(alpha = .22f),
                    style = Stroke(width = 5.dp.toPx())
                )
                // Traveling glow tail, then the bright core on top.
                drawPath(
                    path = path,
                    color = CaptureColors.Accent.copy(alpha = .45f),
                    style = Stroke(width = 5.dp.toPx(), pathEffect = glowMarch, cap = StrokeCap.Round)
                )
                drawPath(
                    path = path,
                    color = CaptureColors.AccentSoft,
                    style = Stroke(width = 2.dp.toPx(), pathEffect = march, cap = StrokeCap.Round)
                )
            }
    )
}

/**
 * Static success glow with the same geometry as the processing glow: 2dp
 * bright core over a 5dp soft halo on the same fixed rounded-rect outline.
 * Appearance/disappearance is handled by the AnimatedVisibility crossfade at
 * the call site, so processing -> saved -> idle reads as one smooth transition.
 */
@Composable
private fun ThumbnailSuccessGlow() {
    Box(
        Modifier
            .fillMaxSize()
            .testTag(CaptureTestTags.THUMBNAIL_SUCCESS)
            .drawBehind {
                // Must match the Thumbnail clip shape above.
                val corner = CapturePalette.cornerPx(12.dp.toPx(), 16.dp.toPx(), size.minDimension)
                val cornerRadius = CornerRadius(corner, corner)
                drawRoundRect(
                    color = CaptureColors.Success.copy(alpha = .22f),
                    cornerRadius = cornerRadius,
                    style = Stroke(width = 5.dp.toPx())
                )
                drawRoundRect(
                    color = CaptureColors.Success,
                    cornerRadius = cornerRadius,
                    style = Stroke(width = 2.dp.toPx())
                )
            }
    )
}


/**
 * Rawr 17U fork, U6 (Paulo's option B for Open Gate video): the time code, large, and how long the free storage
 * lasts at this video's data rate (VideoControlState.dataMbps; RAW has none and shows the free space instead).
 */
@Composable
internal fun RecordingClock(state: com.rawr.camera.model.VideoControlState) {
    val figures = rememberRecordingFigures()
    val time = if (state.recording) state.status.removePrefix("REC ").substringBefore(" ·") else "00:00"
    val left = figures.freeGb?.let { gb ->
        if (state.dataMbps > 0) {
            val minutes = (gb * 8000f / state.dataMbps / 60f).toInt()
            if (minutes >= 60) "~${minutes / 60}h ${minutes % 60}m left" else "~${minutes}m left"
        } else "%.0f GB free".format(java.util.Locale.ROOT, gb)
    } ?: ""
    Column(Modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            time,
            color = if (state.recording) CaptureColors.Danger else Color.White,
            fontFamily = CaptureMono,
            fontWeight = FontWeight.Bold,
            fontSize = 30.sp,
            maxLines = 1
        )
        if (left.isNotEmpty()) {
            Text(left, color = CaptureColors.Muted, fontSize = 11.sp, maxLines = 1)
        }
    }
}

/** Rawr 17U fork, U6: the horizontal sound meter stood upright (its box turned with it). */
private fun Modifier.uprightMeter(): Modifier = this.then(
    Modifier.layout { measurable, _ ->
        val p = measurable.measure(androidx.compose.ui.unit.Constraints())
        layout(p.height, p.width) { p.place((p.height - p.width) / 2, (p.width - p.height) / 2) }
    }.graphicsLayer { rotationZ = -90f }
)

/** Rawr 17U fork, dock layout: Fn, beside the shutter - opens the options that are not in the row above the picture. */
@Composable
internal fun DockFnButton(modifier: Modifier = Modifier) {
    val haptics = LocalCaptureHaptics.current
    val lookContext = androidx.compose.ui.platform.LocalContext.current
    val open = DockLayout.fnOpen
    val tap: () -> Unit = {
        haptics.selection()
        DockLayout.fnOpen = !open
        if (open) DockLayout.editing = false
    }
    if (DockLayout.relief && DockLayout.lookUnderFn) {
        TurnedFnWithLook(modifier, open, tap)
        return
    }
    if (DockLayout.relief) {
        // Relief: a capsule - a disc in the tone and the look in use beside it (the disc alone when the phone is
        // turned with the bottom layout kept: the capsule would not fit across the row).
        val wide = !PanelPlace.keptLandscape && !PanelPlace.sideways
        Row(
            modifier
                .height(46.dp)
                .drawBehind {
                    val r = androidx.compose.ui.geometry.CornerRadius(size.height / 2f, size.height / 2f)
                    drawRoundRect(Color(0xFF050505), androidx.compose.ui.geometry.Offset(-3.dp.toPx(), -3.dp.toPx()),
                        androidx.compose.ui.geometry.Size(size.width + 6.dp.toPx(), size.height + 6.dp.toPx()),
                        androidx.compose.ui.geometry.CornerRadius(size.height / 2f + 3.dp.toPx(), size.height / 2f + 3.dp.toPx()))
                    drawRoundRect(
                        androidx.compose.ui.graphics.Brush.verticalGradient(
                            if (open) listOf(Color(0xFF111113), Color(0xFF1B1B1E)) else listOf(Color(0xFF28292D), Color(0xFF1A1A1D))
                        ), cornerRadius = r
                    )
                    drawRoundRect(Color.White.copy(alpha = .09f), cornerRadius = r,
                        style = androidx.compose.ui.graphics.drawscope.Stroke(1.dp.toPx()))
                }
                .padding(horizontal = 3.5.dp),
            verticalAlignment = Alignment.CenterVertically
        ) {
            // Rawr 17U fork: the disc opens Fn; the look beside it is a key of its own (the LOOK / FILM sheet; held:
            // its settings) - the capsule's only LOOK button (Paulo, Dec 8).
            FnKey(39.dp, open, 11.5.sp, tap)
            if (wide) FnGroove(upright = true, Modifier.padding(start = 4.dp))
            if (wide) Column(
                Modifier
                    .captureCombinedClickable(
                        shape = RoundedCornerShape(10.dp),
                        onLongClick = {
                            val section = if (LookSheetState.film) com.rawr.camera.settings.model.SettingsSection.FilmSim
                                else com.rawr.camera.settings.model.SettingsSection.LookHub
                            lookContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(lookContext, section))
                        }
                    ) {
                        haptics.selection()
                        LookSheetState.open = !LookSheetState.open
                    }
                    .semantics { contentDescription = "Look" }
                    .padding(start = 5.dp, end = 8.dp, top = 4.dp, bottom = 4.dp)
                    .widthIn(max = 62.dp)
            ) {
                Text("LOOK", color = if (LookSheetState.open) DockLayout.AccentText else DockLayout.Label, fontFamily = CaptureMono,
                    fontWeight = FontWeight.SemiBold, fontSize = 7.5.sp, lineHeight = 9.sp, letterSpacing = .8.sp, maxLines = 1)
                val look = LookSheetState.label.uppercase()
                Text(look, color = Color(0xFFD5D7DB), fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                    fontSize = if (look.length > 8) 8.5.sp else 10.5.sp, lineHeight = 13.sp, maxLines = 1, softWrap = false,
                    modifier = Modifier.marqueeIfLong())  // a long look name scrolls (it was cut at 62 dp)
            }
        }
        return
    }
    Box(
        modifier
            .size(52.dp)
            .border(1.dp, Color.White.copy(alpha = if (open) .6f else .22f), RoundedCornerShape(12.dp))
            .testTag("dock_fn")
            .captureClickable(shape = CapturePillRippleShape, onClick = tap)
            .semantics { contentDescription = if (open) "Fn: close the options" else "Fn: more options" },
        contentAlignment = Alignment.Center
    ) {
        Text("Fn", color = if (open) DockLayout.AccentText else DockLayout.Idle, fontFamily = CaptureMono,
            fontWeight = FontWeight.SemiBold, fontSize = 13.sp, modifier = Modifier.uprightWhenKept())
    }
}

/**
 * Rawr 17U fork (Paulo, Dec 17, mockup option B): Fn as a key of its own. People took the flat disc for a part of the
 * LOOK key beside it and did not know it opened the functions. The disc now sits in a dark well and stands out of it:
 * light from above, a shadow under it, a hairline rim. With Fn open the key is pressed in (no shadow, the light
 * turned over). [diameter] is the well's; the key is about four fifths of it. The colour is the theme's accent.
 */
@Composable
private fun FnKey(diameter: androidx.compose.ui.unit.Dp, open: Boolean, fontSize: androidx.compose.ui.unit.TextUnit,
                  tap: () -> Unit) {
    val accent = DockLayout.Accent
    Box(
        Modifier.size(diameter)
            .drawBehind {
                val c = center
                val well = size.minDimension / 2f
                val key = well * (15.5f / 19.5f)
                drawCircle(androidx.compose.ui.graphics.Brush.verticalGradient(listOf(Color(0xFF050506), Color(0xFF141416))),
                    well, c)
                drawCircle(
                    androidx.compose.ui.graphics.Brush.verticalGradient(
                        listOf(Color.Black.copy(alpha = .9f), Color.White.copy(alpha = .16f))),
                    well - .5.dp.toPx(), c, style = Stroke(1.dp.toPx()))
                if (!open) {
                    val spread = key + 2.5.dp.toPx()
                    val under = c + Offset(0f, 1.6.dp.toPx())
                    drawCircle(
                        androidx.compose.ui.graphics.Brush.radialGradient(
                            0f to Color.Black.copy(alpha = .8f), key / spread to Color.Black.copy(alpha = .8f),
                            1f to Color.Transparent, center = under, radius = spread),
                        spread, under)
                }
                val light = androidx.compose.ui.graphics.lerp(accent, Color.White, .22f)
                val dark = androidx.compose.ui.graphics.lerp(accent, Color.Black, .28f)
                drawCircle(
                    if (open) androidx.compose.ui.graphics.Brush.verticalGradient(
                        0f to dark, .6f to accent, 1f to accent, startY = c.y - key, endY = c.y + key)
                    else androidx.compose.ui.graphics.Brush.verticalGradient(
                        0f to light, .45f to accent, 1f to dark, startY = c.y - key, endY = c.y + key),
                    key, c)
                val rimTop = if (open) Color.Black.copy(alpha = .35f) else Color.White.copy(alpha = .55f)
                val rimBottom = if (open) Color.White.copy(alpha = .3f) else Color.Black.copy(alpha = .35f)
                drawCircle(
                    androidx.compose.ui.graphics.Brush.verticalGradient(
                        0f to rimTop, .5f to Color.White.copy(alpha = .08f), 1f to rimBottom,
                        startY = c.y - key, endY = c.y + key),
                    key - .6.dp.toPx(), c, style = Stroke(1.2.dp.toPx()))
            }
            .testTag("dock_fn")
            .captureClickable(shape = CircleShape, onClick = tap)
            .semantics { contentDescription = if (open) "Fn: close the options" else "Fn: more options" },
        contentAlignment = Alignment.Center
    ) {
        Text("Fn", color = DockLayout.OnAccent, fontFamily = CaptureMono, fontWeight = FontWeight.Bold,
            fontSize = fontSize, modifier = Modifier.uprightWhenKept())
    }
}

/**
 * Rawr 17U fork (Paulo, Dec 17): a hairline groove between the Fn key and the LOOK key beside it, a dark line with a
 * faint light one after it, so the two read as two keys. [upright]: the groove stands (keys side by side); else it lies.
 */
@Composable
private fun FnGroove(upright: Boolean, modifier: Modifier = Modifier) {
    Box(
        modifier
            .then(if (upright) Modifier.size(width = 2.dp, height = 26.dp) else Modifier.size(width = 26.dp, height = 2.dp))
            .drawBehind {
                val dark = Color.Black.copy(alpha = .55f)
                val lit = Color.White.copy(alpha = .07f)
                if (upright) {
                    drawRect(dark, Offset.Zero, androidx.compose.ui.geometry.Size(size.width / 2f, size.height))
                    drawRect(lit, Offset(size.width / 2f, 0f), androidx.compose.ui.geometry.Size(size.width / 2f, size.height))
                } else {
                    drawRect(dark, Offset.Zero, androidx.compose.ui.geometry.Size(size.width, size.height / 2f))
                    drawRect(lit, Offset(0f, size.height / 2f), androidx.compose.ui.geometry.Size(size.width, size.height / 2f))
                }
            }
    )
}

/** The look's name as the turned key shows it: the "RAWR " prefix dropped (NTRL, AGX PUNCHY...). */
private fun shortLookName(): String = LookSheetState.label.uppercase().removePrefix("RAWR ").trim()

/** The relief capsule's look (as the upright Fn + LOOK key): a dark rim, a soft gradient, a hairline edge. */
private fun Modifier.reliefCapsule(open: Boolean): Modifier = drawBehind {
    val rad = minOf(size.width, size.height) / 2f
    val r = androidx.compose.ui.geometry.CornerRadius(rad, rad)
    val rim = 3.dp.toPx()
    drawRoundRect(Color(0xFF050505), androidx.compose.ui.geometry.Offset(-rim, -rim),
        androidx.compose.ui.geometry.Size(size.width + 2 * rim, size.height + 2 * rim),
        androidx.compose.ui.geometry.CornerRadius(rad + rim, rad + rim))
    drawRoundRect(
        androidx.compose.ui.graphics.Brush.verticalGradient(
            if (open) listOf(Color(0xFF111113), Color(0xFF1B1B1E)) else listOf(Color(0xFF28292D), Color(0xFF1A1A1D))
        ), cornerRadius = r
    )
    drawRoundRect(Color.White.copy(alpha = .09f), cornerRadius = r,
        style = androidx.compose.ui.graphics.drawscope.Stroke(1.dp.toPx()))
}

/**
 * Rawr 17U fork (Paulo, Dec 8, option A): relief keys with the phone turned. The wide capsule would not fit, so the
 * disc and the look's name share a capsule laid out as the phone is held: the name under the disc in the panel beside
 * the picture (sideways, which turns as a whole); with the bottom layout kept (only the labels turn) the name sits
 * beside the disc on screen, on the side that is "under" as held. A tap on the name opens the LOOK / FILM sheet, a
 * long press its settings; the disc opens Fn.
 */
@Composable
private fun TurnedFnWithLook(modifier: Modifier, open: Boolean, tap: () -> Unit) {
    val haptics = LocalCaptureHaptics.current
    val lookContext = androidx.compose.ui.platform.LocalContext.current
    val disc: @Composable () -> Unit = {
        FnKey(42.dp, open, 12.5.sp, tap)
    }
    val name: @Composable () -> Unit = {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Text("LOOK", color = if (LookSheetState.open) DockLayout.AccentText else DockLayout.Label,
                fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold, fontSize = 7.5.sp, lineHeight = 9.sp,
                letterSpacing = .8.sp, maxLines = 1)
            val look = shortLookName()
            Text(look, color = Color(0xFFD5D7DB), fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                fontSize = if (look.length > 5) 8.5.sp else 11.sp, lineHeight = 13.sp, maxLines = 1, softWrap = false,
                modifier = Modifier.widthIn(max = 40.dp).marqueeIfLong())
        }
    }
    val keyModifier = Modifier
        .captureCombinedClickable(
            shape = RoundedCornerShape(10.dp),
            onLongClick = {
                val section = if (LookSheetState.film) com.rawr.camera.settings.model.SettingsSection.FilmSim
                    else com.rawr.camera.settings.model.SettingsSection.LookHub
                lookContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(lookContext, section))
            }
        ) {
            haptics.selection()
            LookSheetState.open = !LookSheetState.open
        }
        .semantics { contentDescription = "Look" }
    if (PanelPlace.keptLandscape) {
        val label: @Composable () -> Unit = {
            Box(keyModifier.size(width = 48.dp, height = 40.dp), contentAlignment = Alignment.Center) {
                Box(Modifier.wrapContentSize(unbounded = true).uprightWhenKept()) { name() }
            }
        }
        // A slim oval as held (Paulo, Dec 8): as thick as the disc and its rim, the name's room running on from it.
        val nameFirst = DeviceLandscapeSide.turnDegrees > 0f
        Row(modifier.reliefCapsule(open).padding(5.dp), verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(2.dp)) {
            if (nameFirst) { label(); FnGroove(upright = true) }
            disc()
            if (!nameFirst) { FnGroove(upright = true); label() }
        }
    } else {
        // Beside the picture there is room: a longer capsule, so the name is a fair target; only as wide as the disc and
        // its rim, like the upright capsule (Paulo, Dec 8).
        Column(modifier.reliefCapsule(open).width(52.dp).padding(5.dp), horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(2.dp)) {
            disc()
            FnGroove(upright = false)
            Box(keyModifier.fillMaxWidth().height(50.dp), contentAlignment = Alignment.Center) { name() }
        }
    }
}
