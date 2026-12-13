package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.layout.*
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.outlined.AspectRatio
import com.rawr.camera.ui.icons.outlined.Hd
import com.rawr.camera.ui.icons.outlined.MovieFilter
import com.rawr.camera.ui.icons.outlined.HighQuality
import com.rawr.camera.ui.icons.outlined.Settings
import com.rawr.camera.ui.icons.outlined.SlowMotionVideo
import com.rawr.camera.ui.icons.outlined.Thermostat
import com.rawr.camera.ui.icons.outlined.Timer
import com.rawr.camera.ui.icons.outlined.TimerOff
import com.rawr.camera.ui.icons.outlined.Visibility
import androidx.compose.material3.*
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.layout.boundsInRoot
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.toggleableState
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.state.ToggleableState
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.withStyle
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CancelSelfTimer
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CycleOutputFormat
import com.rawr.camera.architecture.CycleSelfTimer
import com.rawr.camera.architecture.CycleVideoFps
import com.rawr.camera.architecture.CycleVideoResolution
import com.rawr.camera.architecture.ToggleMonitorPanel
import com.rawr.camera.architecture.ToggleWhiteBalancePanel
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.WhiteBalanceMode
import com.rawr.camera.model.effectiveVideoFps
import com.rawr.camera.settings.model.SelfTimer
import com.rawr.camera.video.VideoResolutionMode

@Composable
internal fun CaptureTopBar(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    onOpenSettings: () -> Unit,
    videoLocked: Boolean = false,
    /** Some viewfinder control group is hidden: the eye stays lit so it is easy to bring them back. */
    vfControlsHidden: Boolean = false,
    /**
     * Rawr 17U fork: the bar is turned as a whole (held sideways, along the top of the picture as the phone is held):
     * its buttons are laid out upright and do not turn on their own.
     */
    turned: Boolean = false,
    background: androidx.compose.ui.graphics.Color = CaptureColors.Surface,
    /**
     * Rawr 17U fork, dock layout: 0 the whole bar; 1 the fixed options (the row above the picture); 2 the rest (the
     * row Fn opens over the picture's foot).
     */
    dockPart: Int = 0
) {
    val haptics = LocalCaptureHaptics.current
    val o = if (turned) com.rawr.camera.model.Orientation.Portrait else state.orientation
    // Which cells this part shows: [fixed] ones in part 1, the others in part 2, all of them in the whole bar.
    val dockSplit = DockLayout.on && dockPart != 0
    val dockVideo = state.captureMode == CaptureMode.Video
    // A cell is in the row above the picture when it is one of the mode's fixed options (DockLayout pins), else in
    // the Fn row. EDIT (in the Fn row) makes a tap on any cell move it between the two.
    fun part(id: String): Boolean = !dockSplit || (dockPart == 1) == DockLayout.isPinned(dockVideo, id)
    val dockContext = androidx.compose.ui.platform.LocalContext.current
    val memHelp = LocalControlHelp.current
    // The row's cells, gathered first and laid out after in the order set with EDIT (DockEditable).
    val nightOn by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
    val dockMode = DockLayout.modeKey(dockVideo, nightOn)
    val dockRow = if (dockPart == 1) "opt1" else "opt2"
    val cells = mutableListOf<Pair<String, @Composable () -> Unit>>()
    fun cell(id: String, content: @Composable () -> Unit) {
        if (!part(id)) return
        if (dockSplit && !DockLayout.editing && DockLayout.isHidden(dockMode, id)) return
        cells += id to content
    }
    // Peaking and the waveform scope as cells (the VIEW sheet's chips): a tap cycles, a long press opens VIEW.
    val dockPeaking: @Composable () -> Unit = {
        val peaking = com.rawr.camera.model.OverlayMode.Peaking in state.armedOverlays
        val always = peaking && com.rawr.camera.model.OverlayMode.PeakingAlways in state.armedOverlays
        DockToggleCell("PEAKING", if (always) "ALWAYS" else if (peaking) "FOCUS" else "OFF", peaking, o,
            onLongClick = { dispatch(ToggleMonitorPanel) }
        ) {
            dispatch(com.rawr.camera.architecture.ToggleOverlayArmed(
                if (peaking && !always) com.rawr.camera.model.OverlayMode.PeakingAlways
                else com.rawr.camera.model.OverlayMode.Peaking))
        }
    }
    val dockWave: @Composable () -> Unit = {
        val on = com.rawr.camera.model.ScopeType.Waveform in state.activeScopes
        DockToggleCell("SCOPE", if (on) "ON" else "OFF", on, o, onLongClick = { dispatch(ToggleMonitorPanel) }) {
            dispatch(com.rawr.camera.architecture.ToggleScope(com.rawr.camera.model.ScopeType.Waveform))
        }
    }
    // Dock layout, held sideways: the row runs along the picture's edge; with the phone's top to the left it read from
    // the bottom up (FORMAT last). Laid out the other way round there, so the first option is at the top as held.
    val dockReversed = DockLayout.on && dockPart != 0 && state.orientation == com.rawr.camera.model.Orientation.Landscape &&
        DeviceLandscapeSide.turnDegrees == 90f
    androidx.compose.runtime.CompositionLocalProvider(
        androidx.compose.ui.platform.LocalLayoutDirection provides
            if (dockReversed) androidx.compose.ui.unit.LayoutDirection.Rtl else androidx.compose.ui.platform.LocalLayoutDirection.current
    ) {
    // This content can be recomposed on its own (a value read by one of the cells changes, e.g. on a lens switch):
    // the cells gathered last time are dropped first, or the row lays every cell out twice, each at half width.
    cells.clear()
    Row(
        Modifier
            .fillMaxWidth()
            .background(background, if (turned) androidx.compose.foundation.shape.RoundedCornerShape(12.dp) else androidx.compose.ui.graphics.RectangleShape)
            .height(CaptureDimens.TopBarHeight)
            // Dock layout: this bar is the options row under the values, cells with hairlines (DockFace).
            .then(if (DockLayout.on) Modifier.dockRow() else Modifier)
            // Where the row above the picture and the Fn row are, for the EDIT card (EditHint).
            .then(if (dockPart != 0) Modifier.occupies(if (dockPart == 1) "top" else "fn") else Modifier),
        verticalAlignment = Alignment.CenterVertically
    ) {
        if (state.captureMode == CaptureMode.Video) {
            cell("res") {
                // Rawr 17U fork: RAW video is always Open Gate: the button shows OPEN and does not cycle.
                val rawCodec =
                    com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
                val shownResolution = if (rawCodec) VideoResolutionMode.OPEN_GATE else state.videoResolution
                VideoTopBarChoice(
                    icon = shownResolution.topBarIcon(),
                    label = shownResolution.topBarLabel(),
                    testTag = CaptureTestTags.TOPBAR_VIDEO_RESOLUTION,
                    dockLabel = "RES",
                    description = if (rawCodec) "RAW video records Open Gate."
                    else "Video resolution ${state.videoResolution.label}. Tap to change.",
                    enabled = !videoLocked && !rawCodec,
                    orientation = o,
                    rotateLabel = false,
                    onClick = {
                        haptics.selection()
                        dispatch(CycleVideoResolution)
                    }
                )
            }
            cell("aspect") {
                VideoAspectTopBarChoice(state = state, dispatch = dispatch, enabled = !videoLocked, turned = turned)
            }
            cell("fps") {
                VideoTopBarChoice(
                    icon = Icons.Outlined.SlowMotionVideo,
                    label = "${state.effectiveVideoFps()}",
                    testTag = CaptureTestTags.TOPBAR_VIDEO_FPS,
                    dockLabel = "FPS",
                    description = "Video frame rate ${state.effectiveVideoFps()} fps. Tap to change.",
                    enabled = !videoLocked,
                    orientation = o,
                    onClick = {
                        haptics.selection()
                        dispatch(CycleVideoFps)
                    }
                )
            }
            cell("log") {
                TextButton(
                    onClick = { haptics.selection(); dispatch(com.rawr.camera.architecture.ToggleVideoLog) },
                    enabled = !videoLocked,
                    modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_VIDEO_LOG)
                        .semantics {
                            contentDescription = "LOG recording"
                            role = Role.Switch
                            toggleableState = ToggleableState(state.videoLogEnabled)
                        },
                    contentPadding = PaddingValues(0.dp)
                ) {
                    if (DockLayout.on) DockFace("LOG", if (state.videoLogEnabled) "ON" else "OFF", state.videoLogEnabled, !videoLocked, o)
                    else Text(tr("LOG"), fontFamily = CaptureMono, fontSize = 11.sp, fontWeight = FontWeight.Bold,
                        color = if (state.videoLogEnabled) CaptureColors.Accent else CaptureColors.Muted,
                        modifier = Modifier.uprightInLandscape(o))
                }
            }
            cell("codec") {
                // Rawr 17U fork (Paulo): the video format from a list at a tap - HEVC, HDR10 (HEVC + PQ), DV (Dolby
                // Vision, HLG), APV (with a hardware encoder), RAW; a long press opens Settings > Video Encoder.
                VideoFormatChoice(videoLocked, o)
            }
            cell("timer") {
                SelfTimerTopBarChoice(
                    state = state,
                    dispatch = dispatch,
                    orientation = o
                )
            }
            cell("torch") { FlashTopBarButton(state, o) }
            // LOOK is the key beside Fn (Galițchi Cezar: two LOOK buttons; Paulo, Dec 8); a key of its own only where
            // the Fn capsule shows no look and no name sits under the disc (flat keys).
            if (dockSplit && !DockLayout.fnShowsLook && !DockLayout.lookUnderFn) cell("look") { DockLookCell(o, dockContext) }
            // The front camera in the video (PIP / DUAL), with the options Fn opens.
            // Only with Settings > Video > Front camera > FRONT button on (an empty key otherwise).
            androidx.compose.runtime.remember { com.rawr.camera.video.FrontPip.load(dockContext) }
            if (dockSplit && com.rawr.camera.video.FrontPip.buttonEnabled) cell("front") {
                FrontPipButton(
                    locked = videoLocked,
                    frontMain = state.capabilities.lenses.firstOrNull { it.id == state.selectedLensId }?.isFrontLens() == true
                )
            }
            // Gyro stabilisation (Settings > Video > Stabilisation): Off, Standard, Strong; not while recording.
            if (dockSplit) cell("stab") {
                var saved by androidx.compose.runtime.remember { androidx.compose.runtime.mutableIntStateOf(com.rawr.camera.video.StabilizerSensor.mode(dockContext)) }
                androidx.lifecycle.compose.LifecycleResumeEffect(Unit) {
                    saved = com.rawr.camera.video.StabilizerSensor.mode(dockContext)
                    DockLayout.stabMode = -1
                    onPauseOrDispose { }
                }
                val stab = if (DockLayout.stabMode >= 0) DockLayout.stabMode else saved
                DockToggleCell(
                    "STAB", listOf("OFF", "STD", "STRONG")[stab], stab > 0, o,
                    onLongClick = {
                        dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                            dockContext, com.rawr.camera.settings.model.SettingsSection.VideoEncoder))
                    }
                ) {
                    if (!videoLocked) {
                        val next = (stab + 1) % 3
                        com.rawr.camera.video.StabilizerSensor.setMode(dockContext, next)
                        DockLayout.stabMode = next
                    }
                }
            }
            // Rawr 17U fork: FILM in Video too (a recording runs the film, VideoFilmScale.h). In the Fn row until
            // moved up with EDIT; Paulo, Dec 13: Video had no way to turn it on, only Photo's key.
            if (dockSplit) cell("film") {
                // On, but this video leaves it out: the reason in its place, unlit (LOG / HDR, more than 30 fps, a lens
                // DCP profile - VideoRecorder's filmWanted).
                val filmOut = if (state.videoLogEnabled) "LOG" else if (state.videoFps > 30) "30+"
                    else if (DockDcp.current?.selectedFile != null) "DCP" else null
                DockToggleCell("FILM", if (!state.filmSimEnabled) "OFF" else filmOut ?: "ON",
                    state.filmSimEnabled && filmOut == null, o,
                    onLongClick = {
                        dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                            dockContext, com.rawr.camera.settings.model.SettingsSection.FilmSim))
                    }
                ) { if (!videoLocked) dispatch(com.rawr.camera.architecture.ToggleFilmSim) }
            }
        } else {
            cell("file") {
                // A DNG-only (200 MP) lens pins the button to DNG; the saved choice returns on other lenses.
                val dngOnly = state.capabilities.dngOnly
                val format = com.rawr.camera.model.CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled, dngOnly)
                TextButton(
                    onClick = {
                        haptics.selection()
                        dispatch(CycleOutputFormat)
                    },
                    enabled = !dngOnly,
                    modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_JPEG)
                        .semantics {
                            contentDescription = if (dngOnly) "Output format: DNG only on this lens"
                            else "Output format: ${format.label}. Tap to cycle formats"
                        },
                    contentPadding = PaddingValues(0.dp)
                ) {
                    if (DockLayout.on) DockFace(
                        "FILE",
                        when (format) {
                            com.rawr.camera.model.CaptureOutputFormat.Dng -> "DNG"
                            com.rawr.camera.model.CaptureOutputFormat.DngAndJpeg -> "DNG+JPG"
                            com.rawr.camera.model.CaptureOutputFormat.Jpeg -> "JPEG"
                        },
                        false, !dngOnly, o
                    ) else Text(
                        tr(when (format) {
                            com.rawr.camera.model.CaptureOutputFormat.Dng -> "DNG"
                            com.rawr.camera.model.CaptureOutputFormat.DngAndJpeg -> "DNG +\nJPEG"
                            com.rawr.camera.model.CaptureOutputFormat.Jpeg -> "JPEG"
                        }),
                        textAlign = androidx.compose.ui.text.style.TextAlign.Center,
                        lineHeight = 13.sp,
                        color = CaptureColors.Accent,
                        fontFamily = CaptureMono,
                        fontSize = 11.sp,
                        fontWeight = FontWeight.Bold,
                        modifier = Modifier.uprightInLandscape(o)
                    )
                }
            }
            cell("format") {
                PhotoAspectTopBarChoice(state = state, dispatch = dispatch, turned = turned)
            }
            cell("timer") {
                SelfTimerTopBarChoice(
                    state = state,
                    dispatch = dispatch,
                    orientation = o
                )
            }
            // NIGHT has no flash: no empty slot for it.
            val nightTab by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
            if (!nightTab) cell("flash") { FlashTopBarButton(state, o) }
            if (dockSplit) {
                if (!DockLayout.fnShowsLook && !DockLayout.lookUnderFn) cell("look") { DockLookCell(o, dockContext) }
                cell("film") {
                    DockToggleCell("FILM", if (state.filmSimEnabled) "ON" else "OFF", state.filmSimEnabled, o,
                        onLongClick = {
                            dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                                dockContext, com.rawr.camera.settings.model.SettingsSection.FilmSim))
                        }
                    ) { dispatch(com.rawr.camera.architecture.ToggleFilmSim) }
                }
                cell("multif") {
                    DockToggleCell(
                        "MULTI-F",
                        if (!state.experimentalMultiframeEnabled) "OFF" else when (state.multiframeAlgorithm) {
                            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusQuality -> "HDR+ Q"
                            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusBracketed -> "HDR+ B"
                            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.Rexture -> "REXTURE"
                        },
                        state.experimentalMultiframeEnabled, o,
                        onLongClick = {
                            dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                                dockContext, com.rawr.camera.settings.model.SettingsSection.Multiframe))
                        }
                    ) { dispatch(com.rawr.camera.architecture.ToggleMultiframe) }
                }
            }
            // Rawr 17U fork: MEM, saved sets of photo settings (MemSlots; off until shown with EDIT's "+").
            if (dockSplit && !nightTab) cell("mem") {
                androidx.compose.runtime.remember { MemSlots.load(dockContext) }
                val memValue = MemSlots.keyValue(state)
                // Lit like the other keys that are on (MULTI-F REXTURE): a saved place is in use (Paulo, Dec 8).
                DockToggleCell("MEM", memValue, memValue != "—" || MemSlots.open, o, onLongClick = {
                    // A long press goes BACK to the settings before the first place (iG0Lka_ru asked, Dec 9).
                    val back = MemSlots.back(dockContext, state, dispatch, MemSlots.profiles, MemSlots.selectProfile)
                    memHelp?.show(if (back != null) "MEM: back to the settings before" else "MEM: nothing to go back to")
                }) {
                    MemSlots.toggle()
                }
            }
            // Rawr 17U fork: the DCP key (DockDcp): the lens's profile; a tap lists the profiles in the tray, a long press
            // opens Settings > Lens, where they are added.
            if (dockSplit) cell("dcp") {
                val dcp = DockDcp.current
                val profiles = dcp?.profiles.orEmpty()
                val selected = profiles.firstOrNull { it.file == dcp?.selectedFile }
                DockToggleCell("DCP", if (profiles.isEmpty()) "—" else DockDcp.shortName(selected?.name), selected != null, o,
                    onLongClick = {
                        dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                            dockContext, com.rawr.camera.settings.model.SettingsSection.Lens))
                    }
                ) {
                    if (dcp == null || profiles.isEmpty()) {
                        memHelp?.show("DCP: no profiles for this lens (Settings > Lens)")
                    } else {
                        DockTray.toggle(DockTray.Spec("dcp_${dcp.lensId}", "DCP PROFILE",
                            listOf(DockTray.Item("DEFAULT", "CAMERA", dcp.selectedFile == null, "dock_dcp_default") {
                                DockDcp.select(null)
                            }) + profiles.map { profile ->
                                DockTray.Item(DockDcp.shortName(profile.name), DockDcp.restOfName(profile.name),
                                    profile.file == dcp.selectedFile, "dock_dcp_${profile.file}") { DockDcp.select(profile.file) }
                            }))
                    }
                }
            }
            // Rawr 17U fork: the S/I priority switch, when Settings > Photo > Capture > S/I Toggle puts it here.
            if (PriorityToggleState.style == com.rawr.camera.model.PriorityToggleStyle.TOP_BAR && state.priorityToggleAvailable()) {
                cell("si") { PriorityToggleTopBarButton(if (turned) state.copy(orientation = o) else state, dispatch) }
            }
        }
        // Dock layout: white balance is a cell of the values row.
        if (!DockLayout.on) cell("wb") {
            IconToggleButton(
                checked =
                    state.whiteBalancePanelOpen ||
                        state.whiteBalanceMode != WhiteBalanceMode.Auto,
                onCheckedChange = {
                    haptics.selection()
                    dispatch(ToggleWhiteBalancePanel)
                },
                modifier = Modifier.testTag(CaptureTestTags.TOPBAR_WHITE_BALANCE)
                    .semantics { contentDescription = "White balance" },
                colors =
                    IconButtonDefaults.iconToggleButtonColors(
                        contentColor = CaptureColors.Muted,
                        checkedContentColor = CaptureColors.Accent
                    )
            ) {
                TopBarGlyph(Icons.Outlined.Thermostat, "WB", 22.dp, o)
            }
        }
        // Rawr 17U fork, Classic: the DCP key, in place of the shortcut beside the lenses that cut the Front key (Paulo,
        // Dec 10). It shows the lens's profile; a tap lists the profiles, a long press opens Settings > Lens.
        if (!DockLayout.on && DockDcp.classicKey) DockDcp.current?.takeIf { it.profiles.isNotEmpty() }?.let { dcp ->
            cell("dcp") {
                var expanded by androidx.compose.runtime.remember(dcp.lensId) { androidx.compose.runtime.mutableStateOf(false) }
                val selected = dcp.profiles.firstOrNull { it.file == dcp.selectedFile }
                val tint = if (selected != null) CaptureColors.Accent else CaptureColors.Muted
                Box {
                    Column(
                        Modifier.uprightInLandscape(o)
                            .testTag(CaptureTestTags.DCP_PROFILE)
                            .semantics { contentDescription = "DCP profile: ${selected?.name ?: "Default"}. Tap to choose." }
                            .captureCombinedClickable(
                                shape = CapturePalette.shape(),
                                onLongClickLabel = "DCP settings",
                                onLongClick = {
                                    haptics.longPress()
                                    dockContext.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                                        dockContext, com.rawr.camera.settings.model.SettingsSection.Lens))
                                }
                            ) { haptics.selection(); expanded = true }
                            .padding(horizontal = 4.dp, vertical = 2.dp),
                        horizontalAlignment = Alignment.CenterHorizontally
                    ) {
                        Text("DCP", color = tint, fontFamily = CaptureMono, fontSize = 12.sp, lineHeight = 14.sp,
                            fontWeight = FontWeight.Bold, maxLines = 1)
                        // Video's top bar has more keys, so a longer name gets a smaller size ("ADOBE" showed "ADOB").
                        val profileName = DockDcp.shortName(selected?.name)
                        Text(profileName, color = tint, fontFamily = CaptureMono,
                            fontSize = if (profileName.length > 4) 7.sp else 8.sp,
                            lineHeight = 9.sp, fontWeight = FontWeight.Bold, maxLines = 1, softWrap = false)
                    }
                    DropdownMenu(expanded = expanded, onDismissRequest = { expanded = false }) {
                        (listOf(null to "Camera default") + dcp.profiles.map { it.file to it.name }).forEach { (file, name) ->
                            DropdownMenuItem(
                                text = {
                                    Text(tr(name), color = if (file == dcp.selectedFile) CaptureColors.Accent
                                        else MaterialTheme.colorScheme.onSurface,
                                        fontFamily = CaptureMono, fontWeight = FontWeight.Bold, fontSize = 10.sp)
                                },
                                modifier = Modifier.testTag(CaptureTestTags.dcpOption(file)),
                                onClick = { expanded = false; haptics.selection(); DockDcp.select(file) }
                            )
                        }
                    }
                }
            }
        }
        if (dockSplit) {
            cell("peaking") { dockPeaking() }
            cell("scope") { dockWave() }
        }
        cell("view") {
            IconToggleButton(
                checked = state.monitorPanelOpen || state.armedOverlays.isNotEmpty() ||
                    state.falseColorManual || state.activeScopes.isNotEmpty() || vfControlsHidden,
                onCheckedChange = {
                    haptics.selection()
                    dispatch(ToggleMonitorPanel)
                },
                modifier = Modifier.testTag(CaptureTestTags.TOPBAR_MONITOR)
                    .semantics { contentDescription = "Monitoring and overlays" },
                colors =
                    IconButtonDefaults.iconToggleButtonColors(
                        contentColor = CaptureColors.Muted,
                        checkedContentColor = CaptureColors.Accent
                    )
            ) {
                TopBarGlyph(Icons.Outlined.Visibility, "VIEW", 22.dp, o)
            }
        }
        cell("setup") {
            IconButton(
                enabled = !videoLocked,
                onClick = {
                    haptics.selection()
                    onOpenSettings()
                },
                // Rawr 17U fork: wider than the round button, so the name under the gear (CONFIG, SETUP) is not
                // cut by its circle (Paulo, Dec 10).
                modifier = Modifier.then(if (DockLayout.on) Modifier else Modifier.width(52.dp))
                    .testTag(CaptureTestTags.TOPBAR_SETTINGS)
                    .semantics { contentDescription = "Open Settings" },
                colors = IconButtonDefaults.iconButtonColors(contentColor = CaptureColors.Muted.copy(alpha = .82f))
            ) {
                TopBarGlyph(Icons.Outlined.Settings, "SETUP", 21.dp, o)
            }
        }
        // The cells in the order set with EDIT (a long press drags one along its row); the hidden ones are left out,
        // or shown faded with a "+" while EDIT is on.
        val shownCells = if (dockSplit) DockLayout.ordered(dockMode, dockRow, cells) { it.first } else cells
        val shownIds = shownCells.map { it.first }
        shownCells.forEach { (id, content) ->
            androidx.compose.runtime.key(id) {
                if (dockSplit) {
                    DockEditable(dockMode, dockRow, id, shownIds,
                        Modifier.weight(1f).fillMaxHeight().dockCell(false),
                        hideable = id != "setup",
                        onTap = { haptics.selection(); DockLayout.togglePin(dockContext, dockVideo, id) }
                    ) { content() }
                } else TopBarSlot(content = content)
            }
        }
        // EDIT: a tap on any cell (in either row) then moves it between the row above the picture and this one, the
        // "-" / "+" hides or shows it, a long press drags it along its row; RESET puts the mode back as it came.
        if (dockSplit && dockPart == 2) {
            if (DockLayout.editing) TopBarSlot {
                DockToggleCell("RESET", "ALL", false, o, onLongClick = {}) {
                    DockLayout.reset(dockContext, dockMode, dockVideo)
                }
            }
            TopBarSlot {
                DockToggleCell("EDIT", if (DockLayout.editing) "DONE" else "\u00B7\u00B7\u00B7", DockLayout.editing, o, onLongClick = {}) {
                    DockLayout.editing = !DockLayout.editing
                }
            }
        }
    }
    }
}

private fun VideoResolutionMode.topBarIcon(): ImageVector = when (this) {
    VideoResolutionMode.HD1080 -> Icons.Outlined.Hd
    VideoResolutionMode.UHD4K -> Icons.Outlined.HighQuality
    VideoResolutionMode.OPEN_GATE -> Icons.Outlined.AspectRatio
}

private fun VideoResolutionMode.topBarLabel(): String = when (this) {
    VideoResolutionMode.HD1080 -> "1080p"
    VideoResolutionMode.UHD4K -> "4K"
    VideoResolutionMode.OPEN_GATE -> "OPEN"
}

// Rawr 17U fork (Paulo, Dec 8): one short name under every ratio in the FORMAT tray (the 1.85 alone showed ":1 FLAT",
// cut from its full label, the others nothing).
private val AspectTrayNames = mapOf(
    "1.43" to "IMAX", "1.66" to "EUROPEAN", "1.85" to "FLAT", "1.90" to "DCI", "2.00" to "UNIVISIUM",
    "2.20" to "TODD-AO", "2.39" to "SCOPE", "2.76" to "PANAVISION", "3:2" to "35MM", "1:1" to "SQUARE"
)

internal data class AspectChoice(val id: String, val label: String, val shortLabel: String, val group: String)

@Composable
private fun VideoAspectTopBarChoice(state: CaptureUiState, dispatch: CaptureDispatch, enabled: Boolean, turned: Boolean = false) {
    val options = com.rawr.camera.video.VideoAspect.entries
    // Rawr 17U fork: RAW video records the whole Open Gate frame; crop it to an aspect when editing. Shown as Full and
    // greyed out (the choice kept for the other codecs).
    val rawCodec =
        com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
    val shown = if (rawCodec) com.rawr.camera.video.VideoAspect.Native else state.videoAspect
    AspectTopBarChoice(
        state = state,
        enabled = enabled && !rawCodec,
        icon = Icons.Outlined.MovieFilter,
        kind = "Video",
        testPrefix = "topbar_video_aspect",
        current = shown.let { AspectChoice(it.id, it.label, it.shortLabel, it.group) },
        options = options.map { AspectChoice(it.id, it.label, it.shortLabel, it.group) },
        groups = com.rawr.camera.video.VideoAspect.groups,
        turned = turned
    ) { id -> options.firstOrNull { it.id == id }?.let { dispatch(com.rawr.camera.architecture.SetVideoAspect(it)) } }
}

/** Photo aspect ratio: crops the JPEG only (the DNG stays full); the viewfinder shows it. */
@Composable
private fun PhotoAspectTopBarChoice(state: CaptureUiState, dispatch: CaptureDispatch, turned: Boolean = false) {
    val options = com.rawr.camera.model.PhotoAspect.entries
    AspectTopBarChoice(
        state = state,
        enabled = true,
        icon = Icons.Outlined.AspectRatio,
        kind = "Photo",
        testPrefix = "topbar_photo_aspect",
        current = state.photoAspect.let { AspectChoice(it.id, it.label, it.shortLabel, it.group) },
        options = options.map { AspectChoice(it.id, it.label, it.shortLabel, it.group) },
        groups = com.rawr.camera.model.PhotoAspect.groups,
        turned = turned
    ) { id -> options.firstOrNull { it.id == id }?.let { dispatch(com.rawr.camera.architecture.SetPhotoAspect(it)) } }
}

/**
 * Aspect ratio picker: tap for the formats, grouped. Portrait opens a dropdown;
 * landscape a panel turned like the other landscape controls.
 */
@Composable
private fun AspectTopBarChoice(
    state: CaptureUiState,
    enabled: Boolean,
    icon: ImageVector,
    kind: String,
    testPrefix: String,
    current: AspectChoice,
    options: List<AspectChoice>,
    groups: List<String>,
    turned: Boolean = false,
    onSelect: (String) -> Unit
) {
    val haptics = LocalCaptureHaptics.current
    var open by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(false) }
    val aspect = current
    Box {
        VideoTopBarChoice(
            icon = icon,
            label = aspect.shortLabel,
            testTag = testPrefix,
            dockLabel = "FORMAT",
            description = "$kind aspect ratio ${aspect.label}. Tap to choose.",
            enabled = enabled,
            orientation = if (turned) com.rawr.camera.model.Orientation.Portrait else state.orientation,
            // "2.39"/"XPan" are wider than the slot: turn the label's layout box, not just its pixels.
            labelTurnsLayout = true,
            onClick = {
                haptics.selection()
                // Dock layout: the choices as a row of keys over the picture's foot (DockTray), not a drop-down.
                if (DockLayout.active) DockTray.toggle(DockTray.Spec("format_$testPrefix", "FORMAT", options.map { option ->
                    DockTray.Item(option.shortLabel, AspectTrayNames[option.id].orEmpty(),
                        option.id == aspect.id, "${testPrefix}_${option.id}") { onSelect(option.id) }
                }))
                else open = true
            }
        )
        if (state.orientation == com.rawr.camera.model.Orientation.Landscape) {
            // The Activity stays portrait: a dropdown would read sideways. The app's own panel, turned
            // like the rest of the landscape controls, opens beside the bar instead.
            if (open && enabled) {
                val gap = with(androidx.compose.ui.platform.LocalDensity.current) { 52.dp.roundToPx() }
                androidx.compose.ui.window.Popup(
                    alignment = Alignment.TopStart,
                    offset = androidx.compose.ui.unit.IntOffset(0, gap),
                    onDismissRequest = { open = false },
                    properties = androidx.compose.ui.window.PopupProperties(focusable = true)
                ) {
                    val shape = androidx.compose.foundation.shape.RoundedCornerShape(12.dp)
                    // Turned, the panel's height runs along the screen's width: cap it there and scroll,
                    // with the groups in two columns so it rarely needs to.
                    val maxAlong = androidx.compose.ui.platform.LocalConfiguration.current.screenWidthDp.dp - 24.dp
                                        Row(
                        Modifier
                            .uprightPanelInLandscape(state.orientation)
                            .background(androidx.compose.ui.graphics.Color.Black.copy(alpha = .85f), shape)
                            .border(1.dp, CaptureColors.Outline, shape)
                            .heightIn(max = maxAlong)
                            .verticalScroll(androidx.compose.foundation.rememberScrollState())
                            .padding(vertical = 4.dp)
                    ) {
                        listOf(groups.take(3), groups.drop(3)).forEach { columnGroups ->
                            Column(Modifier.width(IntrinsicSize.Max)) {
                                columnGroups.forEach { group ->
                                    val items = options.filter { it.group == group }
                                    if (items.isEmpty()) return@forEach
                                    Text(tr(group), color = CaptureColors.Muted, fontSize = 10.sp,
                                        modifier = Modifier.padding(start = 10.dp, end = 10.dp, top = 4.dp))
                                    items.forEach { option ->
                                        val selected = option.id == aspect.id
                                        Text(
                                            tr(option.label),
                                            color = if (selected) CaptureColors.Accent else androidx.compose.ui.graphics.Color.White,
                                            fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal,
                                            fontSize = 12.sp,
                                            maxLines = 1,
                                            modifier = Modifier
                                                .fillMaxWidth()
                                                .clickable {
                                                    haptics.selection()
                                                    open = false
                                                    onSelect(option.id)
                                                }
                                                .padding(horizontal = 10.dp, vertical = 5.dp)
                                                .testTag("${testPrefix}_${option.id}")
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } else DropdownMenu(expanded = open && enabled, onDismissRequest = { open = false }) {
            groups.forEach { group ->
                val items = options.filter { it.group == group }
                if (items.isEmpty()) return@forEach
                Text(
                    tr(group),
                    color = CaptureColors.Muted,
                    fontSize = 11.sp,
                    modifier = Modifier.padding(horizontal = 12.dp, vertical = 4.dp)
                )
                items.forEach { option ->
                    val selected = option.id == aspect.id
                    DropdownMenuItem(
                        text = {
                            Text(
                                tr(option.label),
                                color = if (selected) CaptureColors.Accent else androidx.compose.ui.graphics.Color.Unspecified,
                                fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal
                            )
                        },
                        onClick = {
                            haptics.selection()
                            open = false
                            onSelect(option.id)
                        },
                        modifier = Modifier.testTag("${testPrefix}_${option.id}")
                    )
                }
            }
        }
    }
}

@Composable
private fun VideoTopBarChoice(
    icon: ImageVector,
    label: String,
    testTag: String,
    description: String,
    enabled: Boolean,
    orientation: com.rawr.camera.model.Orientation,
    rotateLabel: Boolean = true,
    /** Turn the label's measured box too (uprightPanelInLandscape), so a longer label is not clipped. */
    labelTurnsLayout: Boolean = false,
    /** Dock layout: the cell's name over [label]. */
    dockLabel: String = "",
    onClick: () -> Unit
) {
    TextButton(
        onClick = onClick,
        enabled = enabled,
        modifier = Modifier.size(48.dp).testTag(testTag)
            .semantics { contentDescription = description },
        contentPadding = PaddingValues(0.dp)
    ) {
        // Held sideways the icon and its name turn together, so the name stays under the icon.
        if (DockLayout.on) DockFace(dockLabel, label, false, enabled, orientation)
        else Column(Modifier.uprightInLandscape(orientation), horizontalAlignment = Alignment.CenterHorizontally) {
            Icon(
                icon,
                contentDescription = null,
                tint = if (enabled) CaptureColors.Accent else CaptureColors.Muted,
                modifier = Modifier.size(20.dp)
            )
            Text(
                tr(label),
                color = if (enabled) CaptureColors.Accent else CaptureColors.Muted,
                fontFamily = CaptureMono,
                fontSize = 8.sp,
                lineHeight = 8.sp,
                fontWeight = FontWeight.Bold,
                maxLines = 1,
                modifier = if (labelTurnsLayout) Modifier.wrapContentWidth(unbounded = true) else Modifier
            )
        }
    }
}

/**
 * Self-timer slot, immediately left of white balance in both modes. Cycles
 * Off → 3s → 5s → 10s; while a countdown runs it shows the remaining whole
 * seconds and a tap cancels instead of cycling.
 */
@Composable
private fun SelfTimerTopBarChoice(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    orientation: com.rawr.camera.model.Orientation
) {
    val haptics = LocalCaptureHaptics.current
    val remaining = state.selfTimerRemainingMs
    val counting = remaining != null
    val label = if (counting) {
        "${((remaining + 999) / 1000).toInt().coerceAtLeast(1)}s"
    } else {
        state.selfTimer.shortLabel
    }
    val armed = counting || state.selfTimer != SelfTimer.Off
    val description = if (counting) {
        "Self timer counting down $label. Tap to cancel."
    } else {
        "Self timer ${state.selfTimer.label}. Tap to change."
    }
    TextButton(
        onClick = {
            haptics.selection()
            dispatch(if (counting) CancelSelfTimer else CycleSelfTimer)
        },
        modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_SELF_TIMER)
            .semantics { contentDescription = description },
        contentPadding = PaddingValues(0.dp)
    ) {
        // Held sideways the icon and its name turn together, so the name stays under the icon.
        if (DockLayout.on) DockFace("TIMER", label, armed, true, orientation)
        else Column(Modifier.uprightInLandscape(orientation), horizontalAlignment = Alignment.CenterHorizontally) {
            Icon(
                if (armed) Icons.Outlined.Timer else Icons.Outlined.TimerOff,
                contentDescription = null,
                tint = if (armed) CaptureColors.Accent else CaptureColors.Muted,
                modifier = Modifier.size(20.dp)
            )
            Text(
                tr(label),
                color = if (armed) CaptureColors.Accent else CaptureColors.Muted,
                fontFamily = CaptureMono,
                fontSize = 8.sp,
                lineHeight = 8.sp,
                fontWeight = FontWeight.Bold,
                maxLines = 1
            )
        }
    }
}

@Composable
private fun RowScope.TopBarSlot(edit: (() -> Unit)? = null, content: @Composable () -> Unit) {    Box(
        Modifier.weight(1f).fillMaxHeight().then(if (DockLayout.on) Modifier.dockCell(false) else Modifier),
        contentAlignment = Alignment.Center
    ) {
        content()
        // Dock layout, EDIT: the cell takes the tap itself (its own action is off) and is lightly lit.
        if (edit != null) {
            Box(
                Modifier.matchParentSize()
                    .background(androidx.compose.ui.graphics.Color.White.copy(alpha = .07f))
                    .clickable(onClick = edit)
            )
        }
    }
}

/**
 * Rawr 17U fork, regrouped capture screen: the icon-only buttons (white balance, view, settings) get a name under
 * the icon, like the format, aspect and timer buttons beside them. The old look keeps the bare icon.
 */
@Composable
private fun TopBarGlyph(
    icon: ImageVector,
    label: String,
    size: androidx.compose.ui.unit.Dp,
    orientation: com.rawr.camera.model.Orientation
) {
    if (DockLayout.on) {
        // Dock layout: a cell like the others; lit when its toggle is (the toggle's checked colour is the accent).
        DockFace(label, "\u00B7\u00B7\u00B7", androidx.compose.material3.LocalContentColor.current == CaptureColors.Accent, true, orientation)
        return
    }
    if (!CaptureFlat.on) {
        Icon(icon, contentDescription = null, modifier = Modifier.size(size).uprightInLandscape(orientation))
        return
    }


    // Held sideways the icon and its name turn together, so the name stays under the icon.
        Column(Modifier.uprightInLandscape(orientation), horizontalAlignment = Alignment.CenterHorizontally) {
        Icon(icon, contentDescription = null, modifier = Modifier.size(20.dp))
        Text(
            tr(label),
            color = androidx.compose.material3.LocalContentColor.current,
            fontFamily = CaptureMono,
            fontSize = 8.sp,
            lineHeight = 8.sp,
            fontWeight = FontWeight.Bold,
            maxLines = 1
        )
    }
}


/**
 * Rawr 17U fork: the codec button. A tap opens the list of formats (VideoCodecSettings.Format); picking HDR10 or DV
 * also sets the picture (LOG with a PQ or HLG profile, CaptureViewModel), and HEVC or APV from those turns LOG off.
 * Held sideways the list opens in the app's own turned panel, as the aspect list does.
 */
@Composable
private fun VideoFormatChoice(
    videoLocked: Boolean,
    o: com.rawr.camera.model.Orientation
) {
    val haptics = LocalCaptureHaptics.current
    val context = androidx.compose.ui.platform.LocalContext.current
    val format = com.rawr.camera.video.VideoCodecSettings.format
    val shape = CapturePalette.shape()
    var open by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(false) }
    val pick: (com.rawr.camera.video.VideoCodecSettings.Format) -> Unit = {
        haptics.selection()
        open = false
        if (it != format) com.rawr.camera.video.VideoCodecSettings.requestFormat(context, it)
    }
    Box(
        Modifier.size(48.dp).testTag("topbar_video_codec")
            .then(
                if (!videoLocked) Modifier.captureCombinedClickable(
                    shape = shape,
                    onLongClickLabel = "Video encoder settings",
                    onLongClick = {
                        haptics.selection()
                        context.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(
                            context, com.rawr.camera.settings.model.SettingsSection.VideoEncoder))
                    }
                ) {
                    haptics.selection()
                    // Dock layout: a row of keys over the picture's foot (DockTray), not a drop-down.
                    if (DockLayout.active) DockTray.toggle(DockTray.Spec("codec", "CODEC",
                        com.rawr.camera.video.VideoCodecSettings.availableFormats().map { option ->
                            DockTray.Item(option.label, "", option == format, "topbar_video_format_${option.name}") { pick(option) }
                        }))
                    else open = true
                } else Modifier
            )
            .semantics { contentDescription = "Video format ${format.label}. Tap to choose, long press for settings." },
        contentAlignment = Alignment.Center
    ) {
        if (DockLayout.on) DockFace("CODEC", format.label,
            format != com.rawr.camera.video.VideoCodecSettings.Format.Hevc, !videoLocked, o)
        else Text(tr(format.label), fontFamily = CaptureMono, fontSize = 11.sp, fontWeight = FontWeight.Bold,
            color = when {
                videoLocked -> CaptureColors.Muted
                format == com.rawr.camera.video.VideoCodecSettings.Format.Hevc -> CaptureColors.Muted
                else -> CaptureColors.Accent
            },
            maxLines = 1, softWrap = false,
            modifier = Modifier.uprightInLandscape(o))
        val formats = com.rawr.camera.video.VideoCodecSettings.availableFormats()
        if (o == com.rawr.camera.model.Orientation.Landscape) {
            if (open && !videoLocked) {
                val gap = with(androidx.compose.ui.platform.LocalDensity.current) { 52.dp.roundToPx() }
                androidx.compose.ui.window.Popup(
                    alignment = Alignment.TopStart,
                    offset = androidx.compose.ui.unit.IntOffset(0, gap),
                    onDismissRequest = { open = false },
                    properties = androidx.compose.ui.window.PopupProperties(focusable = true)
                ) {
                    val panel = androidx.compose.foundation.shape.RoundedCornerShape(12.dp)
                    Column(
                        Modifier
                            .uprightPanelInLandscape(o)
                            .background(androidx.compose.ui.graphics.Color.Black.copy(alpha = .85f), panel)
                            .border(1.dp, CaptureColors.Outline, panel)
                            .width(IntrinsicSize.Max)
                            .padding(vertical = 4.dp)
                    ) {
                        formats.forEach { option ->
                            val selected = option == format
                            Text(
                                tr(option.label),
                                color = if (selected) CaptureColors.Accent else androidx.compose.ui.graphics.Color.White,
                                fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal,
                                fontSize = 12.sp,
                                maxLines = 1,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .clickable { pick(option) }
                                    .padding(horizontal = 12.dp, vertical = 6.dp)
                                    .testTag("topbar_video_format_${option.name}")
                            )
                        }
                    }
                }
            }
        } else DropdownMenu(expanded = open && !videoLocked, onDismissRequest = { open = false }) {
            formats.forEach { option ->
                val selected = option == format
                DropdownMenuItem(
                    text = {
                        Text(
                            tr(option.label),
                            color = if (selected) CaptureColors.Accent else androidx.compose.ui.graphics.Color.Unspecified,
                            fontWeight = if (selected) FontWeight.Bold else FontWeight.Normal
                        )
                    },
                    onClick = { pick(option) },
                    modifier = Modifier.testTag("topbar_video_format_${option.name}")
                )
            }
        }
    }
}

/**
 * Rawr 17U fork: the flash button beside the timer - Photo: OFF / AUTO / ON / TORCH (kept across launches), Video: the
 * torch (off at each launch). What the camera runs is sent from CaptureLayout (FlashEffect). From apos-fandango's
 * rawr-xiaomi14u (Dec 5 flash).
 */
@Composable
private fun FlashTopBarButton(state: CaptureUiState, o: com.rawr.camera.model.Orientation) {
    val haptics = LocalCaptureHaptics.current
    val video = state.captureMode == com.rawr.camera.model.CaptureMode.Video
    val mode by com.rawr.camera.flash.FlashSettings.mode.collectAsState()
    val torch by com.rawr.camera.flash.FlashSettings.torch.collectAsState()
    val night by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
    if (night && !video) return  // NIGHT: no flash
    val active = if (video) torch else mode != com.rawr.camera.flash.FlashMode.Off
    val icon = when {
        video -> FlashIcons.Torch
        mode == com.rawr.camera.flash.FlashMode.Off -> FlashIcons.BoltOff
        mode == com.rawr.camera.flash.FlashMode.Torch -> FlashIcons.Torch
        else -> FlashIcons.Bolt
    }
    val label = if (video) (if (torch) "TORCH" else "OFF") else mode.label
    // Rawr 17U fork, Studio and Minimal: a long press on FLASH (photo) goes straight to TORCH and back (Utpal, Dec 9).
    if (DockLayout.on && !video) {
        DockToggleCell("FLASH", label, active, o, onLongClick = { com.rawr.camera.flash.FlashSettings.toggleStillTorch() }) {
            com.rawr.camera.flash.FlashSettings.cycle()
        }
        return
    }
    IconToggleButton(
        checked = active,
        onCheckedChange = {
            haptics.selection()
            if (video) com.rawr.camera.flash.FlashSettings.toggleTorch() else com.rawr.camera.flash.FlashSettings.cycle()
        },
        modifier = Modifier.testTag("capture_topbar_flash")
            .semantics {
                contentDescription = if (video) "Torch ${if (torch) "on" else "off"}. Tap to switch."
                else "Flash ${mode.label.lowercase()}. Tap to change."
            },
        colors = IconButtonDefaults.iconToggleButtonColors(
            contentColor = CaptureColors.Muted,
            checkedContentColor = CaptureColors.Accent
        )
    ) {
        if (DockLayout.on) DockFace(if (video) "TORCH" else "FLASH", label, active, true, o)
        else TopBarGlyph(icon, label, 22.dp, o)
    }
}

/**
 * Rawr 17U fork, dock layout: an option's face - its name over its value, white with a dot when it is on, grey
 * otherwise (no icons, no theme colour).
 */
@Composable
private fun DockFace(
    label: String,
    value: String,
    active: Boolean,
    enabled: Boolean,
    orientation: com.rawr.camera.model.Orientation
) {
    val turned = orientation == com.rawr.camera.model.Orientation.Landscape
    Column(
        Modifier.uprightInLandscape(orientation).dockDot(active),
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        Text(
            tr(label),
            color = if (active) androidx.compose.ui.graphics.Color(0xFFC9CCD1) else DockLayout.Label,
            fontFamily = CaptureMono,
            fontSize = 7.5.sp,
            lineHeight = 9.sp,
            letterSpacing = .8.sp,
            fontWeight = FontWeight.SemiBold,
            maxLines = 1,
            softWrap = false
        )
        // Rawr 17U fork: a value made of two names joined by "+" (FILE's DNG+JPG) keeps the names at the
        // neighbours' size, with a smaller, dimmer "+" between them, so both read in full (DNG+J was cut short).
        val joined = !turned && value.count { it == '+' } == 1 && value.length > 5
        Text(
            // Turned (landscape) the text runs along the cell's height: two words go on two lines, long ones get smaller.
            if (joined) androidx.compose.ui.text.buildAnnotatedString {
                val (left, right) = value.split('+')
                append(left)
                withStyle(androidx.compose.ui.text.SpanStyle(fontSize = 7.sp, color = DockLayout.Label)) { append("+") }
                append(right)
            } else androidx.compose.ui.text.AnnotatedString(if (turned) tr(value).replace(' ', '\n') else tr(value)),
            color = when {
                !enabled -> androidx.compose.ui.graphics.Color(0xFF5A5C61)
                active -> DockLayout.AccentText
                else -> DockLayout.Idle
            },
            fontFamily = CaptureMono,
            fontSize = if (turned) (if (value.split(' ').maxOf { it.length } > 5) 8.5.sp else 10.5.sp)
                else if (joined) 9.5.sp
                else if (value.length > 8) 9.sp else if (value.length > 5) 10.sp else 11.5.sp,
            lineHeight = if (turned) 11.sp else 14.sp,
            fontWeight = FontWeight.SemiBold,
            textAlign = androidx.compose.ui.text.style.TextAlign.Center,
            maxLines = if (turned) 2 else 1,
            softWrap = false
        )
    }
}

/** Dock layout: a cell that switches something on and off at a tap; a long press opens its settings. */
@Composable
private fun DockToggleCell(
    label: String,
    value: String,
    active: Boolean,
    o: com.rawr.camera.model.Orientation,
    onLongClick: () -> Unit,
    onClick: () -> Unit
) {
    val haptics = LocalCaptureHaptics.current
    Box(
        Modifier.fillMaxSize().testTag("dock_cell_$label")
            .captureCombinedClickable(
                shape = CapturePalette.shape(),
                onLongClickLabel = "$label settings",
                onLongClick = {
                    haptics.longPress()
                    onLongClick()
                }
            ) {
                haptics.selection()
                onClick()
            }
            .semantics { contentDescription = "$label $value. Tap to switch, long press for settings." },
        contentAlignment = Alignment.Center
    ) {
        DockFace(label, value, active, true, o)
    }
}

/** Dock layout: the look in use; a tap opens the look sheet (the film sheet with Film on), a long press its settings. */
@Composable
private fun DockLookCell(o: com.rawr.camera.model.Orientation, context: android.content.Context) {
    DockToggleCell(
        "LOOK", LookSheetState.label.uppercase(), LookSheetState.open, o,
        onLongClick = {
            val section = if (LookSheetState.film) com.rawr.camera.settings.model.SettingsSection.FilmSim
                else com.rawr.camera.settings.model.SettingsSection.LookHub
            context.startActivity(com.rawr.camera.settings.SettingsActivity.openIntent(context, section))
        }
    ) { LookSheetState.open = !LookSheetState.open }
}
