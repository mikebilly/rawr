package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.draw.clip
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.layout.positionInParent
import com.rawr.camera.settings.model.LensBarGrouping
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.IntRect
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.LayoutDirection
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Popup
import androidx.compose.ui.window.PopupPositionProvider
import androidx.compose.ui.window.PopupProperties
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.SelectLens
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.LensCapability
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch

/** "3.2x 50MP": the zoom on top, the rest below. */
internal fun splitLensName(displayName: String): Pair<String, String> {
    val name = displayName.trim()
    val split = name.indexOf(' ')
    return if (split > 0) name.substring(0, split) to name.substring(split + 1).trim() else name to ""
}

/** Lens button content: two lines, Leica red fill when selected; [outlined] = red outline instead of fill. */
@Composable
internal fun LensButtonFace(
    displayName: String,
    selected: Boolean,
    enabled: Boolean,
    state: CaptureUiState,
    modifier: Modifier = Modifier,
    outlined: Boolean = false,
    moreVariants: Boolean = false
) {
    val shape = CapturePalette.shape()
    val filled = selected && !outlined
    // Dock layout: the lenses are a line of text, the one in use white with a rule under it.
    val dock = DockLayout.on
    val boxed = !dock && (CapturePalette.valueBackgrounds || filled || selected)
    val (top, bottom) = splitLensName(displayName)
    val dim = if (enabled) 1f else .5f
    // Scales the capsule itself, so the tap target grows with the label rather than just around it.
    val scale = state.lensBarSize.scale
    // Rawr 17U fork: held sideways with the bottom layout kept, the label is turned inside a key 44 dp tall, as tight
    // as in the panel beside the picture: the same size and padding ("MULTI" ran past its key at 14 sp).
    val tight = DockLayout.on && (PanelPlace.sideways || PanelPlace.keptLandscape)
    Box(
        modifier
            // One width for every lens (labels fit in 60 dp), so Rounded/Pill buttons are all the same capsule.
            .widthIn(min = if (DockLayout.on && PanelPlace.sideways) 42.dp else (60.dp * scale))
            .height(44.dp * scale)
            .then(if (dock) Modifier.dockThumb(selected) else Modifier)
            .then(
                if (!boxed) Modifier else Modifier
                    .flatPanel(if (filled) CaptureColors.Accent.copy(alpha = dim) else CaptureFlat.fill(Color(0xFF141414)), shape)
                    .border(
                        1.dp,
                        when {
                            filled -> Color.Transparent
                            selected -> CaptureColors.Accent
                            else -> CaptureFlat.outline(Color(0xFF262626))
                        },
                        shape
                    )
            ),
        contentAlignment = Alignment.Center
    ) {
        Column(
            horizontalAlignment = Alignment.CenterHorizontally,
            modifier = Modifier.padding(horizontal = if (tight) 1.dp else 8.dp).uprightInLandscape(state.orientation)
        ) {
            Text(
                tr(top),
                modifier = if (dock) Modifier.dockUnderline(selected) else Modifier,
                color = when {
                    dock -> if (selected) DockLayout.AccentText else Color(0xFF9A9DA3)
                    filled -> CaptureColors.OnAccent
                    selected -> CaptureColors.Accent
                    else -> Color.White.copy(alpha = .9f)
                }.copy(alpha = dim),
                fontWeight = FontWeight.SemiBold,
                fontSize = if (tight) 11.5.sp else 14.sp,
                lineHeight = 16.sp,
                maxLines = 1,
                softWrap = false
            )
            if (bottom.isNotEmpty()) {
                Text(
                    tr(bottom),
                    color = when {
                        dock -> if (selected) Color(0xFFC9CCD1) else Color(0xFF6F7278)
                        filled -> CaptureColors.OnAccentSoft
                        // Rawr 17U fork: the theme's soft accent (was a fixed red, also in the Mono theme).
                        selected -> CaptureColors.AccentSoft
                        else -> Color(0xFF8C8C8C)
                    }.copy(alpha = dim),
                    fontFamily = CaptureMono,
                    fontSize = 9.sp,
                    lineHeight = 11.sp,
                    letterSpacing = .5.sp,
                    maxLines = 1
                )
            }
        }
        if (moreVariants) {
            Box(
                Modifier
                    .align(Alignment.TopEnd)
                    // Inside the corner curve of every button shape (Rounded/Pill corners are larger).
                    .padding(
                        top = when (CapturePalette.buttonShape) {
                            ButtonShapeStyle.Square -> 4.dp
                            ButtonShapeStyle.Rounded -> 5.dp
                            ButtonShapeStyle.Pill -> 6.dp
                        },
                        end = when (CapturePalette.buttonShape) {
                            ButtonShapeStyle.Square -> 4.dp
                            ButtonShapeStyle.Rounded -> 6.dp
                            ButtonShapeStyle.Pill -> 10.dp
                        }
                    )
                    .size(4.dp)
                    // Dock layout: the dot has its lens's text colour (the tone on the lens in use).
                    .background(
                        if (dock) (if (selected) DockLayout.AccentText else Color(0xFF9A9DA3)).copy(alpha = dim)
                        else if (filled) CaptureColors.OnAccent else Color(0xFF8C8C8C),
                        CircleShape
                    )
            )
        }
    }
}

/** Places the popup centred above its anchor, kept inside the window. */
private class AbovePositionProvider(private val gapPx: Int, private val limitY: Int = Int.MAX_VALUE) : PopupPositionProvider {
    override fun calculatePosition(
        anchorBounds: IntRect,
        windowSize: IntSize,
        layoutDirection: LayoutDirection,
        popupContentSize: IntSize
    ): IntOffset {
        val x = (anchorBounds.center.x - popupContentSize.width / 2)
            .coerceIn(0, (windowSize.width - popupContentSize.width).coerceAtLeast(0))
        val y = (minOf(anchorBounds.top, limitY) - gapPx - popupContentSize.height).coerceAtLeast(0)
        return IntOffset(x, y)
    }
}

/**
 * One button per physical lens (optical group). A group shows its active variant (the selected
 * lens, or the one last used there). Tapping another group switches to that variant; tapping the
 * active group opens its variants above it. Long press opens the shown variant's settings.
 */
@Composable
internal fun LensGroupSelector(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier,
    enabled: Boolean = true,
    onOpenLensSettings: (String) -> Unit = {}
) {
    val haptics = LocalCaptureHaptics.current
    val context = LocalContext.current
    val prefs = remember { context.getSharedPreferences("rawr_lens_groups", android.content.Context.MODE_PRIVATE) }
    remember { com.rawr.camera.settings.model.LensDoubleTapSettings.load(context) }
    val doubleTapVariants = com.rawr.camera.settings.model.LensDoubleTapSettings.enabled
    val singleTapVariants = com.rawr.camera.settings.model.LensDoubleTapSettings.singleTap
    // Rawr 17U fork: one tele button - the 3.2x lenses are the 4.3x ones at 75 mm (TeleOpticalZoom).
    // Rawr 17U fork, U6: held sideways only the lenses of the side in use (back or front) are on the row; the camera
    // switch at its end (LensAndDcpSelector) changes side.
    val lenses = lensesOnRow(state)
    // Auto keeps every lens on one row while the row still fits, and groups by optics when it would not.
    // The width is the capsule (60 dp scaled) plus the 6 dp gap, against the usable width less the padding
    // the capture layout puts around this row.
    val maxWidthDp = LocalConfiguration.current.screenWidthDp - 24
    // Rawr 17U fork: the MULTI button takes a slot on the 17 Ultra's photo row.
    val extraSlots = if (android.os.Build.DEVICE == "nezha" && state.captureMode == CaptureMode.Photo) 1 else 0
    val flatFits = (lenses.size + extraSlots) * ((60 * state.lensBarSize.scale) + 6) <= maxWidthDp
    val flat = when (state.lensBarGrouping) {
        LensBarGrouping.Flat -> true
        LensBarGrouping.Grouped -> false
        LensBarGrouping.Auto -> flatFits
    }
    val groups: List<Pair<String, List<LensCapability>>> = remember(lenses, flat) {
        if (flat) lenses.map { ("lens:" + it.id) to listOf(it) }
        else lenses.groupBy { it.group.ifBlank { "lens:" + it.id } }.toList()
    }
    // Remember the variant each group was last left on.
    val selectedGroup = groups.firstOrNull { (_, members) -> members.any { it.id == state.selectedLensId } }?.first
    LaunchedEffect(state.selectedLensId, selectedGroup) {
        if (selectedGroup != null) prefs.edit().putString(selectedGroup, state.selectedLensId).apply()
    }
    var expandedGroup by remember { mutableStateOf<String?>(null) }
    val tapScope = androidx.compose.runtime.rememberCoroutineScope()
    // Auto-close 3 s after the last interaction (scrolling the variants counts).
    var popupTouch by remember { mutableStateOf(0) }
    LaunchedEffect(expandedGroup, popupTouch) {
        if (expandedGroup != null) {
            delay(3000)
            expandedGroup = null
        }
    }
    if (!enabled && expandedGroup != null) expandedGroup = null
    // Rawr 17U fork: the modes popup opens where the TELE bar sits, so it closes that bar.
    LaunchedEffect(expandedGroup) {
        TeleZoomSheetState.lensPopupOpen = expandedGroup != null
        if (expandedGroup != null) {
            SliderBar.close()
            TeleZoomSheetState.open = false
        }
    }

    // Customised viewfinder (dock layout): the lenses in the order set with EDIT, the hidden ones left out - the
    // lens in use stays on the row even when hidden.
    val nightOn by com.rawr.camera.night.NightSettings.modeOn.collectAsState()
    val lensMode = DockLayout.modeKey(state.captureMode == CaptureMode.Video, nightOn)
    val groupMap = groups.toMap()
    val multiOn = android.os.Build.DEVICE == "nezha" && state.captureMode == CaptureMode.Photo
    val entries = groups.map { it.first } + (if (multiOn) listOf("multi") else emptyList())
    val visibleIds = (if (DockLayout.on) DockLayout.ordered(lensMode, "lens", entries) { it } else entries)
        .filter { !DockLayout.on || DockLayout.editing || it == selectedGroup || !DockLayout.isHidden(lensMode, it) }
    // Rawr 17U fork: a sideways drag on the lenses opens the zoom dial (ZoomDial.kt); a tap still picks a lens. The
    // drag keeps going if the row gets disabled under the finger (the tele's bar opening as the dial reaches it).
    ZoomDialPopup()
    Row(
        // Scrolls sideways only when the groups don't fit (rare once variants are grouped).
        modifier.then(if (DockLayout.on) Modifier.dockTrack() else Modifier)
            .zoomDialDrag((enabled || ZoomDialState.dragging) && !DockLayout.editing) { haptics.detent() }
            .horizontalScroll(rememberScrollState()),
        horizontalArrangement = Arrangement.spacedBy(if (DockLayout.on && PanelPlace.sideways) 2.dp else 6.dp)
    ) {
        visibleIds.forEach { key ->
            androidx.compose.runtime.key(key) {
            DockEditable(lensMode, "lens", key, visibleIds) {
            if (key == "multi") {
        // Rawr 17U fork: MULTI opens the multi-lens camera (0.6x, 1x and 3.2x at once, a DNG from each). Photo only,
        // Xiaomi 17 Ultra only. Idea from Tadi Channel (Telegram) and Google's android/camera-samples.
        if (android.os.Build.DEVICE == "nezha" && state.captureMode == CaptureMode.Photo) {
            LensButtonFace(
                displayName = "Multi 3 lenses",  // written as the other lenses ("Front"), not in capitals
                selected = false,
                enabled = enabled,
                state = state,
                modifier = Modifier
                    .testTag("capture_multi_lens")
                    .then(
                        if (enabled) Modifier.captureCombinedClickable(shape = CapturePalette.shape()) {
                            haptics.selection()
                            context.startActivity(
                                android.content.Intent(context, com.rawr.camera.multi.MultiLensActivity::class.java)
                            )
                        } else Modifier
                    )
                    .semantics { contentDescription = "Multi-lens camera" }
            )
        }
            } else {
            val members = groupMap.getValue(key)
            val isActive = key == selectedGroup
            val tapClock = remember(key) { LensTapClock() }
            val shown = members.firstOrNull { it.id == state.selectedLensId }
                ?: members.firstOrNull { it.id == prefs.getString(key, null) }
                ?: members.first()
            Box {
                LensButtonFace(
                    displayName = com.rawr.camera.model.TeleOpticalZoom.displayName(shown, state.teleZoomMm),
                    selected = isActive,
                    enabled = enabled,
                    state = state,
                    moreVariants = members.size > 1,
                    modifier = Modifier
                        .testTag(CaptureTestTags.lens(shown.id))
                        .then(
                            if (enabled) {
                                Modifier.captureCombinedClickable(
                                    shape = CapturePalette.shape(),
                                    onLongClickLabel = "${shown.displayName} lens settings",
                                    onLongClick = {
                                        haptics.selection()
                                        onOpenLensSettings(shown.id)
                                    },
                                ) {
                                    haptics.selection()
                                    val now = android.os.SystemClock.uptimeMillis()
                                    val gap = now - tapClock.last
                                    if (isActive && singleTapVariants && members.size > 1) {
                                        // Rawr 17U fork (iG0Lka_ru's request, Oppo style; option off by default): a tap
                                        // on the lens in use steps to its next variant at once, no list. The second tap
                                        // of a quick double tap that switched to this lens does not step.
                                        expandedGroup = null
                                        if (now - tapClock.selectedAt < DOUBLE_TAP_MS) {
                                            tapClock.selectedAt = 0L
                                        } else {
                                            val i = members.indexOfFirst { it.id == state.selectedLensId }
                                            dispatch(SelectLens(members[(i + 1).mod(members.size)].id))
                                        }
                                    } else if (isActive && doubleTapVariants && members.size > 1) {
                                        // Rawr 17U fork (iG0Lka's request, like the Find X9 Ultra's stock camera): a double
                                        // tap on the lens in use steps to its next variant (10x -> H10x -> 20x -> 10x). Timed
                                        // here, not by the click modifier, so the second tap still counts when the button
                                        // is rebuilt between the taps (seen in 16:9). A single tap opens the variants once
                                        // no second tap came.
                                        // The second tap of a double tap that switched to this lens (from another one)
                                        // only finishes that switch: no list, no step (Paulo: from the 1x, a double tap
                                        // on the 0.6 opened its variants).
                                        tapClock.pending?.cancel()
                                        if (now - tapClock.selectedAt < DOUBLE_TAP_MS) {
                                            tapClock.selectedAt = 0L
                                        } else if (gap < DOUBLE_TAP_MS) {
                                            tapClock.last = 0L
                                            expandedGroup = null
                                            val i = members.indexOfFirst { it.id == state.selectedLensId }
                                            dispatch(SelectLens(members[(i + 1).mod(members.size)].id))
                                        } else {
                                            tapClock.last = now
                                            // A tap that closed the open variants (the list closes on any touch outside
                                            // it, this button included) does not open them again.
                                            val closedIt = now - tapClock.dismissedAt < DOUBLE_TAP_MS
                                            tapClock.pending = tapScope.launch {
                                                delay(DOUBLE_TAP_MS)
                                                if (!closedIt) expandedGroup = if (expandedGroup != key) key else null
                                            }
                                        }
                                    } else if (isActive) {
                                        expandedGroup = if (members.size > 1 && expandedGroup != key) key else null
                                    } else {
                                        tapClock.last = 0L
                                        tapClock.selectedAt = now
                                        expandedGroup = null
                                        dispatch(SelectLens(shown.id))
                                    }
                                }
                            } else {
                                Modifier
                            }
                        )
                        .semantics {
                            contentDescription = "Lens ${shown.displayName}" +
                                (if (members.size > 1) ", ${members.size} variants" else "") +
                                if (enabled) ". Long press for settings." else " (unavailable while recording)"
                            role = Role.RadioButton
                            selected = isActive
                            if (!enabled) disabled()
                        }
                )
                // Dock layout: a lens's variants open as a tray of keys over the picture's foot, where the tapes, FORMAT
                // and the rest open (the list hung from the lens button, over the values or mid-picture held sideways).
                if (DockLayout.active) {
                    val trayId = "lens_$key"
                    val open = expandedGroup == key
                    LaunchedEffect(open, state.selectedLensId) {
                        if (open) DockTray.show(DockTray.Spec(trayId, "VARIANTS", members.map { variant ->
                            val (vTop, vBottom) = splitLensName(com.rawr.camera.model.TeleOpticalZoom.displayName(variant, state.teleZoomMm))
                            DockTray.Item(vTop, vBottom.uppercase(), variant.id == state.selectedLensId,
                                CaptureTestTags.lens(variant.id) + "_variant") {
                                expandedGroup = null
                                if (variant.id != state.selectedLensId) dispatch(SelectLens(variant.id))
                            }
                        }))
                        else if (DockTray.spec?.id == trayId) DockTray.close()
                    }
                    // Closed from the tray's side (a pick elsewhere, a tape, the timeout): the button forgets it too.
                    val trayOpen = DockTray.spec?.id == trayId
                    LaunchedEffect(trayOpen) { if (!trayOpen && expandedGroup == key) expandedGroup = null }
                }
                if (expandedGroup == key && !DockLayout.active) {
                    // Dock layout: the values row is right above the lenses; the list opens above it, over the picture's
                    // foot (it was drawn over the values).
                    val gapPx = with(LocalDensity.current) {
                        (if (DockLayout.rowActive && !PanelPlace.keptLandscape) DockLayout.valuesRowHeight + 16.dp else 10.dp).roundToPx()
                    }
                    Popup(
                        // Panel beside the picture: the list sits over the picture (it covered the panel's values).
                        popupPositionProvider = remember(gapPx, PanelPlace.sideTopPx) {
                            AbovePositionProvider(gapPx, if (PanelPlace.sideways && PanelPlace.sideTopPx > 0) PanelPlace.sideTopPx else Int.MAX_VALUE)
                        },
                        onDismissRequest = {
                            expandedGroup = null
                            tapClock.dismissedAt = android.os.SystemClock.uptimeMillis()
                        },
                        // With the double tap on, the list lets a touch outside it through (it still closes), so
                        // a double tap on the lens button steps the variant with the list open too.
                        properties = PopupProperties(focusable = !doubleTapVariants)
                    ) {
                        val panel = RoundedCornerShape(14.dp)
                        // Many variants: the panel is capped at the screen width and scrolls sideways,
                        // starting on the current variant.
                        val scroll = rememberScrollState()
                        val maxPanel = LocalConfiguration.current.screenWidthDp.dp - 16.dp
                        var currentX by remember { mutableStateOf(-1) }
                        var viewport by remember { mutableStateOf(0) }
                        LaunchedEffect(currentX, viewport) {
                            if (currentX >= 0 && viewport > 0) scroll.scrollTo((currentX - viewport / 3).coerceAtLeast(0))
                        }
                        LaunchedEffect(scroll.isScrollInProgress) { if (scroll.isScrollInProgress) popupTouch++ }
                        Row(
                            Modifier
                                // In the panel beside the picture the list is turned with it, to read as the phone is held.
                                .then(if (PanelPlace.sideways) Modifier.uprightPanelInLandscape(com.rawr.camera.model.Orientation.Landscape) else Modifier)
                                .widthIn(max = maxPanel)
                                .background(if (DockLayout.on) Color(0xF00E0E10) else Color.Black.copy(alpha = .78f), panel)
                                .border(1.dp, CaptureColors.Outline, panel)
                                .clip(panel)
                                .onSizeChanged { viewport = it.width }
                                .horizontalScroll(scroll)
                                .padding(6.dp),
                            horizontalArrangement = Arrangement.spacedBy(6.dp)
                        ) {
                            members.forEach { variant ->
                                val current = variant.id == state.selectedLensId
                                LensButtonFace(
                                    displayName = com.rawr.camera.model.TeleOpticalZoom.displayName(variant, state.teleZoomMm),
                                    selected = current,
                                    enabled = true,
                                    state = state,
                                    outlined = true,
                                    modifier = Modifier
                                        .then(
                                            if (current) {
                                                Modifier.onGloballyPositioned { currentX = it.positionInParent().x.toInt() }
                                            } else {
                                                Modifier
                                            }
                                        )
                                        .testTag(CaptureTestTags.lens(variant.id) + "_variant")
                                        .captureCombinedClickable(
                                            shape = CapturePalette.shape(),
                                            onLongClickLabel = "${variant.displayName} lens settings",
                                            onLongClick = {
                                                haptics.selection()
                                                expandedGroup = null
                                                onOpenLensSettings(variant.id)
                                            }
                                        ) {
                                            haptics.selection()
                                            expandedGroup = null
                                            if (!current) dispatch(SelectLens(variant.id))
                                        }
                                        .semantics {
                                            contentDescription = "Lens ${variant.displayName}"
                                            role = Role.RadioButton
                                            selected = current
                                        }
                                )
                            }
                        }
                    }
                }
            }
            }
            }
            }
        }
    }
}


/** Rawr 17U fork: front lenses by the same rule the grip zoom uses (id starting "Front" or group "front"). */
internal fun LensCapability.isFrontLens(): Boolean =
    id.startsWith("Front", ignoreCase = true) || group.equals("front", ignoreCase = true)

/** Rawr 17U fork, U6: held sideways the lens row splits by side when the phone has lenses on both. */
internal fun lensSideSplit(state: CaptureUiState): Boolean {
    val all = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses)
    // Dock layout: the lens row is the same as upright (Front and MULTI in it), narrower keys instead of a switch.
    return PanelPlace.sideways && !DockLayout.on && all.any { it.isFrontLens() } && all.any { !it.isFrontLens() }
}

internal fun lensesOnRow(state: CaptureUiState): List<LensCapability> {
    val all = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses)
    if (!lensSideSplit(state)) return all
    val onFront = all.firstOrNull { it.id == state.selectedLensId }?.isFrontLens() ?: false
    return all.filter { it.isFrontLens() == onFront }
}

/**
 * Rawr 17U fork, U6: the camera switch at the end of the lens row held sideways. Each side remembers the lens it was
 * left on; with two or more front entries the row then shows them all.
 */
@Composable
internal fun CameraSideSwitch(state: CaptureUiState, dispatch: CaptureDispatch, enabled: Boolean) {
    val haptics = LocalCaptureHaptics.current
    val context = LocalContext.current
    val prefs = remember { context.getSharedPreferences("rawr_lens_groups", android.content.Context.MODE_PRIVATE) }
    val all = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses)
    val current = all.firstOrNull { it.id == state.selectedLensId }
    val onFront = current?.isFrontLens() ?: false
    LaunchedEffect(state.selectedLensId) {
        if (current != null) prefs.edit().putString(if (onFront) "side:front" else "side:back", current.id).apply()
    }
    val shape = CapturePalette.shape()
    Box(
        Modifier.size(40.dp)
            .background(if (onFront) CaptureColors.Accent else CaptureFlat.fill(Color(0xFF1E1E1E)), shape)
            .then(
                if (enabled) Modifier.captureCombinedClickable(shape = shape) {
                    haptics.selection()
                    val other = all.filter { it.isFrontLens() != onFront }
                    val target = other.firstOrNull { it.id == prefs.getString(if (onFront) "side:back" else "side:front", null) }
                        ?: other.firstOrNull { it.id.startsWith("1x") } ?: other.firstOrNull()
                    if (target != null) dispatch(SelectLens(target.id))
                } else Modifier
            )
            .semantics { contentDescription = if (onFront) "Switch to the back camera" else "Switch to the front camera" },
        contentAlignment = Alignment.Center
    ) {
        androidx.compose.material3.Icon(
            CameraSwitchIcon,
            contentDescription = null,
            tint = if (enabled) Color.White else CaptureColors.Muted,
            modifier = Modifier.size(22.dp)
        )
    }
}

/** Material "cameraswitch" (outlined, 24 dp): a camera body between two turning arrows. */
private val CameraSwitchIcon: androidx.compose.ui.graphics.vector.ImageVector by lazy {
    androidx.compose.ui.graphics.vector.ImageVector.Builder(
        name = "CameraSwitch", defaultWidth = 24.dp, defaultHeight = 24.dp, viewportWidth = 24f, viewportHeight = 24f
    ).addPath(
        pathData = androidx.compose.ui.graphics.vector.addPathNodes(
            "M16,7h-1l-1,-1h-4L9,7H8C6.9,7 6,7.9 6,9v6c0,1.1 0.9,2 2,2h8c1.1,0 2,-0.9 2,-2V9C18,7.9 17.1,7 16,7z" +
                "M16,15H8V9h1.83l1,-1h2.34l1,1H16V15z" +
                "M12,14c1.1,0 2,-0.9 2,-2c0,-1.1 -0.9,-2 -2,-2s-2,0.9 -2,2C10,13.1 10.9,14 12,14z" +
                "M8.57,0.52L13.05,5l1.41,-1.41l-1.54,-1.54C17.7,2.46 21.53,6.24 21.94,11h1.5C22.93,4.33 16.06,-0.48 8.57,0.52z" +
                "M9.54,20.41l1.54,1.54C6.3,21.54 2.47,17.76 2.06,13H0.56c0.51,6.67 7.38,11.48 14.87,10.48L10.95,19L9.54,20.41z"
        ),
        fill = androidx.compose.ui.graphics.SolidColor(Color.Black)
    ).build()
}

/** Rawr 17U fork: the lens button's double-tap timing, kept outside the click modifier (see LensGroupSelector). */
private class LensTapClock {
    var last = 0L
    var selectedAt = 0L
    var dismissedAt = 0L
    var pending: kotlinx.coroutines.Job? = null
}

private const val DOUBLE_TAP_MS = 300L
