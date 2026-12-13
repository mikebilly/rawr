package com.rawr.camera.ui.drawers

import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.SetAgxControl
import com.rawr.camera.architecture.SetRenderExposureTenths
import com.rawr.camera.model.AGX_STRIP_EXPOSURE_KEY
import com.rawr.camera.settings.model.AgxCatalog
import com.rawr.camera.model.renderExposureTenthsOf
import androidx.compose.foundation.background
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material3.Icon
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.draw.clip
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.semantics.ProgressBarRangeInfo
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.disabled
import androidx.compose.ui.semantics.progressBarRangeInfo
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.setProgress
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.*
import com.rawr.camera.model.*
import com.rawr.camera.settings.model.FilmSimDiscreteField
import com.rawr.camera.settings.model.FilmSimFlag
import com.rawr.camera.settings.model.FilmSimNumericParameter
import kotlin.math.abs
import kotlin.math.roundToInt
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.LocalCaptureHaptics
import com.rawr.camera.ui.MutedLabelColor
import com.rawr.camera.ui.PanelColor
import com.rawr.camera.ui.SelectionColor
import com.rawr.camera.ui.TileColor
import com.rawr.camera.ui.TileShape
import com.rawr.camera.ui.captureClickable
import com.rawr.camera.ui.captureCombinedClickable
import com.rawr.camera.ui.verticalSwipe
import com.rawr.camera.ui.viewfinder.renderExposureLabel

/** Where the drawer's controls come from: the film look, an AgX profile, or the plain tone-mapping profile. */
internal class LookSource(
    val title: String,
    val choices: List<LookChoice>,
    val quick: FilmSimQuickState?,
    val message: String?,
    val enabled: Boolean,
    val scrub: (key: String, value: Float) -> Unit,
    val reset: (key: String) -> Unit,
    val scrubDiscrete: (key: String, index: Int) -> Unit,
    val setFlag: (key: String, enabled: Boolean) -> Unit,
    val finished: (key: String) -> Unit,
    /** Everything off its default back to it, as one undoable step. */
    val resetAll: () -> Unit = {},
    val canUndo: Boolean = false,
    val canRedo: Boolean = false,
    val undo: () -> Unit = {},
    val redo: () -> Unit = {}
)

internal class LookChoice(val id: String, val label: String, val selected: Boolean, val onSelect: () -> Unit)

/**
 * The Look page: the render look editor. By default it is the whole bottom drawer, opened by swiping up on the
 * viewfinder, and takes the place of the shutter controls (same height). One layout serves every look: the header names it, tabs pick a section, chips pick a
 * subsection, and cards edit the items. Film and AgX bring their own sections; the plain profile gets the tone
 * sliders. No scrim, so the preview stays unobstructed while a look is adjusted.
 */
@Composable
internal fun LookControls(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    renderProfiles: RenderProfileQuickState,
    onSelectRenderProfile: (RenderProfileSelection) -> Unit,
    filmQuick: FilmSimQuickState?,
    onFilmEvent: (CaptureFilmEvent) -> Unit,
    onCompare: (Boolean) -> Unit,
    onClose: () -> Unit,
    modifier: Modifier,
    /** Inside a drawer with other pages: the drawer owns the panel, the close button and the swipe. */
    embedded: Boolean = false,
    history: LookHistory
) {
    val source = rememberLookSource(state, dispatch, renderProfiles, onSelectRenderProfile, filmQuick, onFilmEvent, history)
    LookDrawer(source, onCompare, onClose, embedded, modifier)
}

/** The look being edited (film, AgX or the plain profile) and how to change it; shared by the Look page and the viewfinder strip. */
@Composable
internal fun rememberLookSource(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    renderProfiles: RenderProfileQuickState,
    onSelectRenderProfile: (RenderProfileSelection) -> Unit,
    filmQuick: FilmSimQuickState?,
    onFilmEvent: (CaptureFilmEvent) -> Unit,
    history: LookHistory
): LookSource {
    val sent = remember { mutableMapOf<String, Float>() }
    // Gesture handlers outlive recompositions, so the callbacks below read the live state, never a captured copy.
    val live by rememberUpdatedState(state)
    // Rawr 17U fork: film in video too (the recording keeps what its size and frame rate afford, VideoFilmScale.h).
    val film = filmQuick.takeIf { state.filmSimEnabled }
    val profileChoices = renderProfiles.options.map { option ->
        LookChoice(option.label, option.label.replace('_', ' '), option.id == renderProfiles.selectedId) { onSelectRenderProfile(option.id) }
    }
    val profileLabel = renderProfiles.options.firstOrNull { it.id == renderProfiles.selectedId }?.label ?: "RAWR NTRL"
    val agx = renderProfiles.agx
    val noop: (String) -> Unit = {}
    val source = when {
        film != null -> LookSource(
            title = film.activePresetName,
            choices = film.presets.map { preset ->
                LookChoice(preset.id, preset.label, preset.id == film.selectedPresetId) { onFilmEvent(CaptureFilmEvent.SelectPreset(preset.id)) }
            },
            quick = film, message = null, enabled = true,
            scrub = { key, value -> onFilmEvent(CaptureFilmEvent.ScrubNumeric(FilmSimNumericParameter.valueOf(key), value)) },
            reset = { key -> onFilmEvent(CaptureFilmEvent.ResetNumeric(FilmSimNumericParameter.valueOf(key))) },
            scrubDiscrete = { key, index -> onFilmEvent(CaptureFilmEvent.ScrubDiscrete(FilmSimDiscreteField.valueOf(key), index)) },
            setFlag = { key, on -> onFilmEvent(CaptureFilmEvent.SetFlag(FilmSimFlag.valueOf(key), on)) },
            finished = noop
        )
        renderProfiles.log -> LookSource(
            profileLabel, profileChoices, null, "LOG recording bypasses tone adjustments.", false,
            { _, _ -> }, noop, { _, _ -> }, { _, _ -> }, noop
        )
        agx != null -> LookSource(
            title = profileLabel, choices = profileChoices,
            quick = agxStripState(agx, state.renderExposureTenths, profileLabel), message = null,
            enabled = !renderProfiles.locked,
            scrub = { key, value -> dispatchAgx(dispatch, key, value) },
            reset = { key -> dispatchAgx(dispatch, key, null) },
            scrubDiscrete = { _, _ -> }, setFlag = { _, _ -> }, finished = noop
        )
        else -> LookSource(
            title = profileLabel, choices = profileChoices, quick = toneQuick(state, profileLabel), message = null,
            enabled = !renderProfiles.locked,
            scrub = { key, value ->
                val descriptor = TonemapCatalog.all.first { it.jsonKey == key }
                if (descriptor.param == null) {
                    val base = sent[key]?.let(::renderExposureTenthsOf) ?: live.renderExposureTenths
                    val target = renderExposureTenthsOf(value)
                    if (target != base) dispatch(ScrubRenderExposure(target - base))
                    sent[key] = target / 10f
                } else {
                    val base = sent[key]?.roundToInt() ?: TonemapCatalog.valueOf(live, descriptor.param)
                    val target = value.roundToInt()
                    if (target != base) dispatch(ScrubTone(descriptor.param, target - base))
                    sent[key] = target.toFloat()
                }
            },
            reset = { key ->
                sent.remove(key)
                val descriptor = TonemapCatalog.all.first { it.jsonKey == key }
                if (descriptor.param == null) {
                    if (live.renderExposureTenths != 0) dispatch(ScrubRenderExposure(-live.renderExposureTenths))
                } else {
                    val delta = descriptor.defaultValue.roundToInt() - TonemapCatalog.valueOf(live, descriptor.param)
                    if (delta != 0) dispatch(ScrubTone(descriptor.param, delta))
                }
            },
            scrubDiscrete = { _, _ -> }, setFlag = { _, _ -> }, finished = { key -> sent.remove(key) }
        )
    }
    return withHistory(source, history)
}

/** Records the edits [raw] makes in [history] and offers undo and redo over them. */
private fun withHistory(raw: LookSource, history: LookHistory): LookSource {
    val scope = raw.title
    val quick = raw.quick
    fun apply(change: LookHistory.Change, forward: Boolean) {
        when (change) {
            is LookHistory.Numeric -> { raw.scrub(change.key, if (forward) change.after else change.before); raw.finished(change.key) }
            is LookHistory.Discrete -> raw.scrubDiscrete(change.key, if (forward) change.after else change.before)
            is LookHistory.Flag -> raw.setFlag(change.key, if (forward) change.after else change.before)
        }
    }
    return LookSource(
        title = raw.title, choices = raw.choices, quick = quick, message = raw.message, enabled = raw.enabled,
        scrub = { key, value ->
            history.scrub(scope, key, { quick?.params?.get(key)?.value ?: value }, value)
            raw.scrub(key, value)
        },
        reset = { key ->
            quick?.params?.get(key)?.takeUnless { it.isDefault }?.let {
                history.record(scope, LookHistory.Numeric(key, it.value, it.defaultValue))
            }
            raw.reset(key)
        },
        scrubDiscrete = { key, index ->
            quick?.discretes?.get(key)?.takeIf { it.selectedIndex != index }?.let {
                history.record(scope, LookHistory.Discrete(key, it.selectedIndex, index))
            }
            raw.scrubDiscrete(key, index)
        },
        setFlag = { key, on ->
            quick?.flags?.get(key)?.takeIf { it.enabled != on }?.let { history.record(scope, LookHistory.Flag(key, it.enabled, on)) }
            raw.setFlag(key, on)
        },
        finished = { key -> history.finishScrub(key); raw.finished(key) },
        resetAll = {
            val changed = quick?.params?.values?.filter { !it.isDefault }.orEmpty()
            history.record(scope, changed.map { LookHistory.Numeric(it.key, it.value, it.defaultValue) })
            changed.forEach { raw.reset(it.key) }
        },
        canUndo = history.canUndo(scope), canRedo = history.canRedo(scope),
        undo = { history.undo(::apply) }, redo = { history.redo(::apply) }
    )
}

@Composable
private fun LookDrawer(source: LookSource, onCompare: (Boolean) -> Unit, onClose: () -> Unit, embedded: Boolean, modifier: Modifier) {
    // Never leave the preview on the compare view if the drawer goes away while it is held.
    DisposableEffect(Unit) { onDispose { onCompare(false) } }
    val quick = source.quick
    val changedParams = quick?.params?.values?.filter { !it.isDefault }.orEmpty()

    Column(
        modifier.testTag(CaptureTestTags.LOOK_DRAWER).keepSidewaysScroll()
            .then(
                if (embedded) Modifier else Modifier.background(PanelColor, RoundedCornerShape(topStart = 14.dp, topEnd = 14.dp))
                    .pointerInput(Unit) { detectTapGestures(onTap = {}) }
                    .padding(horizontal = 12.dp)
            )
    ) {
        // Header: every look side by side, the active one lifted; the drawer on its own also has a close button.
        Row(
            Modifier.fillMaxWidth().height(if (embedded) LookHeaderHeight else 48.dp).then(if (embedded) Modifier else Modifier.verticalSwipe(down = true, onSwipe = onClose)),
            verticalAlignment = Alignment.CenterVertically
        ) {
            LookChoicesRow(source, overPreview = false, tagPrefix = "look_", height = 34.dp, modifier = Modifier.weight(1f))
            if (!embedded) CaptureButton(
                tag = CaptureTestTags.panelItem("close_look"),
                description = "Close look controls",
                modifier = Modifier.size(48.dp),
                onClick = onClose
            ) { Icon(Icons.Outlined.Close, null, Modifier.size(19.dp), tint = LabelColor) }
        }
        BoxWithConstraints(Modifier.fillMaxWidth().weight(1f)) {
            if (quick == null || quick.sections.isEmpty()) CaptureText(
                source.message ?: "This look has no adjustable controls.", MutedLabelColor,
                modifier = Modifier.padding(start = 2.dp, top = 6.dp), maxLines = 2
            ) else {
                // The actions need a row of their own below the controls; a short drawer leaves them out.
                val hasSubsections = quick.sections.any { it.subsections.size > 1 }
                // The rows of LookParamsBlock with the 6 dp gaps between them.
                val controlsHeight = SectionTabHeight + (if (hasSubsections) SubsectionTabHeight + LookRowGap else 0.dp) + LookRowGap + CellHeight
                val showActions = source.enabled && maxHeight >= controlsHeight + LookRowGap + LookActionsHeight
                Column(Modifier.fillMaxSize(), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    LookParamsBlock(
                        source, overPreview = false, tagPrefix = "look_", bottomUp = false,
                        cellWidth = 112.dp, tabHeight = SectionTabHeight
                    )
                    if (showActions) LookActions(source, onCompare, changedParams.isNotEmpty())
                }
            }
        }
    }
}


internal val CellHeight = 52.dp
internal val SectionTabHeight = 34.dp
internal val SubsectionTabHeight = 28.dp
internal val LookActionsHeight = 40.dp
internal val LookHeaderHeight = 40.dp
internal val LookRowGap = 6.dp

/**
 * What the Look page needs in a drawer for everything to show at once, for the deepest look (sections, subsections,
 * controls): the looks row, the three rows of the hierarchy, and the actions under them.
 */
internal val LookPageFullContentHeight =
    LookHeaderHeight + SectionTabHeight + LookRowGap + SubsectionTabHeight + LookRowGap + CellHeight + LookRowGap + LookActionsHeight

/** The strip's cells: two centred lines of text, no card. */
internal val CompactCellHeight = 36.dp


@Composable
internal fun Modifier.lookCell(modified: Boolean, enabled: Boolean, container: Color = TileColor, height: Dp = CellHeight): Modifier =
    height(height).clip(TileShape).background(container)
        .then(if (modified) Modifier.border(1.dp, CaptureColors.Accent.copy(alpha = .55f), TileShape) else Modifier)
        .alpha(if (enabled) 1f else .4f)

@Composable
internal fun LookScrubCell(param: FilmSimQuickParam, source: LookSource, modifier: Modifier, overPreview: Boolean = false, compact: Boolean = false) {
    ScrubCell(
        tag = CaptureTestTags.panelItem("look_param_${param.key}"),
        label = param.shortLabel, displayValue = param.displayValue, value = param.value,
        defaultValue = param.defaultValue, minimum = param.minimum, maximum = param.maximum, step = param.step,
        enabled = source.enabled,
        onScrub = { source.scrub(param.key, it) }, onReset = { source.reset(param.key) },
        onFinished = { source.finished(param.key) }, modifier = modifier,
        container = if (overPreview) Color.Transparent else TileColor, overPreview = overPreview, compact = compact,
        // These cells sit in rows that scroll sideways: a quick swipe scrolls the row, a hold arms the cell.
        holdToScrub = true
    )
}

/**
 * A compact scrub cell: label above, value below, a thin bar at the bottom showing where the value sits. Drag
 * anywhere on it to change the value (relative, nothing to aim at); double-tap puts it back to the default.
 */
@Composable
internal fun ScrubCell(
    tag: String,
    label: String,
    displayValue: String,
    value: Float,
    defaultValue: Float,
    minimum: Float,
    maximum: Float,
    step: Float,
    enabled: Boolean,
    onScrub: (Float) -> Unit,
    onReset: () -> Unit,
    onFinished: () -> Unit,
    modifier: Modifier,
    container: Color = TileColor,
    /** Drawn over the image: the text gets its shadow. */
    overPreview: Boolean = false,
    /**
     * Press and hold to arm the cell (a tick and a highlight), then drag sideways to change it. A quick swipe never
     * scrubs, so it scrolls the row the cell sits in, and a sideways drag has the whole screen width to move in.
     */
    holdToScrub: Boolean = false,
    /** Value over label, centred, no card or bar: the strip's cell. */
    compact: Boolean = false
) {
    val haptics = LocalCaptureHaptics.current
    val steps = (((maximum - minimum) / step).roundToInt() - 1).coerceAtLeast(0)
    val gate = remember(tag, defaultValue) { SliderHapticGate(minimum..maximum, steps, defaultValue, value) }
    // Gesture handlers outlive recompositions, so they read the latest values through these.
    val latestValue by rememberUpdatedState(value)
    val latestScrub by rememberUpdatedState(onScrub)
    val latestReset by rememberUpdatedState(onReset)
    val latestFinished by rememberUpdatedState(onFinished)
    val modified = abs(value - defaultValue) > step / 2f
    val stepPx = with(LocalDensity.current) { maxOf(3.dp.toPx(), 240.dp.toPx() / (steps + 1)) }
    val range = maximum - minimum
    var armed by remember { mutableStateOf(false) }
    Box(
        modifier.lookCell(modified && !compact, enabled, container, if (compact) CompactCellHeight else CellHeight).testTag(tag)
            .then(if (armed) Modifier.background(Color.White.copy(alpha = .16f)) else Modifier)
            .pointerInput(tag, enabled) {
                if (!enabled) return@pointerInput
                detectTapGestures(onDoubleTap = { gate.sync(defaultValue); latestReset() })
            }
            .pointerInput(tag, enabled, stepPx, holdToScrub) {
                if (!enabled) return@pointerInput
                var base = 0f
                var travelled = 0f
                fun scrub(change: androidx.compose.ui.input.pointer.PointerInputChange, delta: Float) {
                    change.consume()
                    travelled += delta
                    val taken = (travelled / stepPx).toInt()
                    val next = (base + taken * step).coerceIn(minimum, maximum)
                    if (next != latestValue) {
                        when (gate.onChange(next)) {
                            SliderHaptic.Detent -> haptics.detent()
                            SliderHaptic.Tick -> haptics.sliderTick()
                            SliderHaptic.None -> Unit
                        }
                        latestScrub(next)
                    }
                }
                if (holdToScrub) detectHoldDrag(
                    HoldToScrubMillis,
                    onArm = { base = latestValue; travelled = 0f; armed = true; haptics.longPress() },
                    onDrag = { change, dx -> scrub(change, dx) },
                    onEnd = { armed = false; latestFinished() }
                ) else detectHorizontalDragGestures(
                    onDragStart = { base = latestValue; travelled = 0f },
                    onHorizontalDrag = { change, delta -> scrub(change, delta) },
                    onDragEnd = { latestFinished() },
                    onDragCancel = { latestFinished() }
                )
            }
            .semantics {
                contentDescription = "$label $displayValue. ${if (holdToScrub) "Hold, then drag sideways" else "Drag sideways"} to adjust, double tap to reset."
                if (!enabled) disabled()
                progressBarRangeInfo = ProgressBarRangeInfo(value.coerceIn(minimum, maximum), minimum..maximum, steps)
                setProgress { target -> onScrub(target.coerceIn(minimum, maximum)); true }
            }
    ) {
        if (compact) CompactCellText(label, displayValue, if (modified) CaptureColors.Accent else LabelColor, Modifier.align(Alignment.Center))
        else {
            Column(Modifier.align(Alignment.CenterStart).padding(start = 10.dp, end = 10.dp, bottom = 5.dp)) {
                CaptureText(label, MutedLabelColor, size = 10, maxLines = 1, overPreview = overPreview)
                CaptureText(displayValue, if (modified) CaptureColors.Accent else LabelColor, size = 15, emphasized = true, overPreview = overPreview)
            }
            val accent = CaptureColors.Accent
            Canvas(Modifier.align(Alignment.BottomCenter).fillMaxWidth().height(6.dp).padding(horizontal = 10.dp)) {
                val y = size.height - 2.dp.toPx()
                val position = ((value - minimum) / range).coerceIn(0f, 1f) * size.width
                val origin = ((defaultValue - minimum) / range).coerceIn(0f, 1f) * size.width
                // Starts at the default when it sits inside the range (± controls), else at the minimum.
                val from = if (minimum < defaultValue && defaultValue < maximum) origin else 0f
                drawLine(Color.White.copy(alpha = .14f), Offset(0f, y), Offset(size.width, y), 1.5.dp.toPx())
                drawLine(accent, Offset(minOf(from, position), y), Offset(maxOf(from, position), y), 1.5.dp.toPx())
                drawLine(Color.White.copy(alpha = .5f), Offset(origin, y - 2.dp.toPx()), Offset(origin, y + 2.dp.toPx()), 1.dp.toPx())
            }
        }
    }
}

/** Tap flips it: the label and a small switch on one line, so it fits the same cell as the scrubs. */
@Composable
internal fun LookToggleCell(flag: FilmSimQuickFlag, source: LookSource, modifier: Modifier, overPreview: Boolean = false, compact: Boolean = false) {
    val haptics = LocalCaptureHaptics.current
    Box(
        modifier.lookCell(false, source.enabled, if (overPreview) Color.Transparent else TileColor, if (compact) CompactCellHeight else CellHeight).testTag(CaptureTestTags.panelItem("look_flag_${flag.key}"))
            .captureClickable(shape = TileShape, enabled = source.enabled, role = Role.Switch) {
                haptics.selection()
                source.setFlag(flag.key, !flag.enabled)
            }
            .semantics { contentDescription = "${flag.shortLabel}, ${if (flag.enabled) "on" else "off"}"; stateDescription = if (flag.enabled) "On" else "Off" }
    ) {
        if (compact) CompactCellText(flag.shortLabel, if (flag.enabled) "On" else "Off", if (flag.enabled) CaptureColors.Accent else LabelColor, Modifier.align(Alignment.Center))
        else {
            Row(Modifier.align(Alignment.CenterStart).padding(horizontal = 10.dp), verticalAlignment = Alignment.CenterVertically) {
                Column(Modifier.weight(1f)) {
                    CaptureText(flag.shortLabel, MutedLabelColor, size = 10, maxLines = 1, overPreview = overPreview)
                    CaptureText(if (flag.enabled) "On" else "Off", if (flag.enabled) CaptureColors.Accent else LabelColor, size = 15, emphasized = true, overPreview = overPreview)
                }
                Box(Modifier.size(width = 30.dp, height = 18.dp).background(if (flag.enabled) CaptureColors.Accent else SelectionColor, RoundedCornerShape(9.dp))) {
                    Box(
                        Modifier.align(if (flag.enabled) Alignment.CenterEnd else Alignment.CenterStart).padding(2.dp)
                            .size(14.dp).background(if (flag.enabled) Color.Black else MutedLabelColor, CircleShape)
                    )
                }
            }
        }
    }
}

/** Tap moves to the next option, long-press to the previous one; the current option is the value. */
@Composable
internal fun LookChoiceCell(
    discrete: FilmSimQuickDiscrete, source: LookSource, modifier: Modifier, overPreview: Boolean = false,
    /** Opens the option list in the cell's place; without it a tap steps to the next option. */
    onOpen: (() -> Unit)? = null,
    compact: Boolean = false
) {
    val haptics = LocalCaptureHaptics.current
    val count = discrete.options.size.coerceAtLeast(1)
    fun move(by: Int) = source.scrubDiscrete(discrete.key, (discrete.selectedIndex + by + count) % count)
    Box(
        modifier.lookCell(false, source.enabled, if (overPreview) Color.Transparent else TileColor, if (compact) CompactCellHeight else CellHeight).testTag(CaptureTestTags.panelItem("look_choice_${discrete.key}"))
            .captureCombinedClickable(
                shape = TileShape, enabled = source.enabled, role = Role.Button,
                onClick = { haptics.selection(); if (onOpen != null) onOpen() else move(1) },
                onLongClick = { haptics.longPress(); move(-1) },
                onLongClickLabel = "Previous ${discrete.shortLabel}"
            )
            .semantics { contentDescription = "${discrete.shortLabel}, ${discrete.displayValue}. ${if (onOpen != null) "Tap to choose" else "Tap for next"}, long press for previous." }
    ) {
        if (compact) CompactCellText(discrete.shortLabel, discrete.displayValue, LabelColor, Modifier.align(Alignment.Center))
        else {
            Column(Modifier.align(Alignment.CenterStart).padding(horizontal = 10.dp)) {
                CaptureText(discrete.shortLabel, MutedLabelColor, size = 10, maxLines = 1, overPreview = overPreview)
                CaptureText(discrete.displayValue, LabelColor, size = 14, emphasized = true, maxLines = 1, overPreview = overPreview)
            }
        }
    }
}

/** The plain tone-mapping profile as the same sections/params model Film and AgX use. */
private fun toneQuick(state: CaptureUiState, label: String): FilmSimQuickState {
    val sections = listOf(
        "light" to ("Light" to listOf("renderExposure", "highlights", "shadows", "midtones")),
        "colour" to ("Colour" to listOf("contrast", "saturation", "vibrance")),
        "output" to ("Output" to listOf("whites", "blacks"))
    )
    val params = TonemapCatalog.all.associate { d ->
        val value = if (d.param == null) state.renderExposureTenths / 10f else TonemapCatalog.valueOf(state, d.param).toFloat()
        val modified = if (d.param == null) state.renderExposureTenths != 0 else value.roundToInt() != d.defaultValue.roundToInt()
        d.jsonKey to FilmSimQuickParam(
            key = d.jsonKey, shortLabel = d.longLabel, value = value, defaultValue = d.defaultValue,
            minimum = d.minimum, maximum = d.maximum, step = d.step, decimals = d.decimals,
            displayValue = if (d.param == null) renderExposureLabel(state.renderExposureTenths)
            else (if (value >= 0) "+" else "") + value.roundToInt(),
            isDefault = !modified
        )
    }
    return FilmSimQuickState(
        activePresetName = label, selectedPresetId = null, modified = params.values.any { !it.isDefault },
        sections = sections.map { (key, named) ->
            FilmSimQuickSection(key, named.first, listOf(FilmSimQuickSubsection(key, named.first, named.second.map { FilmStripItem.Numeric(it) })))
        },
        params = params
    )
}

/** AgX look edits: the RANGE exposure cell is render exposure, every other key an AgX control. */
internal fun dispatchAgx(dispatch: CaptureDispatch, key: String, value: Float?) {
    if (key == AGX_STRIP_EXPOSURE_KEY) {
        dispatch(SetRenderExposureTenths(value?.let { renderExposureTenthsOf(it) } ?: 0))
        return
    }
    val spec = AgxCatalog.byJsonKey(key) ?: return
    dispatch(SetAgxControl(spec.parameter, value?.let(spec::clamp)))
}

/** The strip's cell text: the value over its label, both centred and shadowed over the picture. */
@Composable
internal fun CompactCellText(label: String, value: String, valueColor: Color, modifier: Modifier = Modifier) {
    Column(modifier.padding(horizontal = 4.dp), horizontalAlignment = Alignment.CenterHorizontally) {
        CaptureText(value, valueColor, size = 11, emphasized = true, maxLines = 1, overPreview = true)
        CaptureText(label, com.rawr.camera.ui.controls.PreviewLabelMuted, size = 9, maxLines = 1, overPreview = true)
    }
}

/**
 * Undo, redo, the before/after hold and Reset, in a row of their own under the controls: plain icon-and-name buttons
 * with no fill, the same text-and-accent style as the tabs above. What cannot be used right now is faint.
 */
@Composable
private fun LookActions(source: LookSource, onCompare: (Boolean) -> Unit, anyChanged: Boolean) {
    val haptics = LocalCaptureHaptics.current
    Row(Modifier.fillMaxWidth().height(LookActionsHeight), horizontalArrangement = Arrangement.spacedBy(2.dp), verticalAlignment = Alignment.CenterVertically) {
        LookAction("look_undo", "Undo", "Undo the last look change", UndoIcon, source.canUndo, source.undo)
        LookAction("look_redo", "Redo", "Redo the look change", RedoIcon, source.canRedo, source.redo)
        Spacer(Modifier.weight(1f))
        // Hold to see the preview with this look's defaults; release to get your edits back.
        var held by remember { mutableStateOf(false) }
        if (anyChanged) Row(
            Modifier.height(36.dp)
                .testTag(CaptureTestTags.panelItem("look_compare"))
                .pointerInput(Unit) {
                    detectTapGestures(onPress = {
                        held = true
                        haptics.selection()
                        onCompare(true)
                        try { tryAwaitRelease() } finally {
                            held = false
                            haptics.selection()
                            onCompare(false)
                        }
                    })
                }
                .semantics { contentDescription = "Hold to see the look without your changes" }
                .padding(horizontal = 12.dp),
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            val ink = if (held) CaptureColors.Accent else LabelColor
            Canvas(Modifier.size(15.dp)) {
                val stroke = 1.5.dp.toPx()
                drawCircle(ink, radius = size.minDimension / 2f - stroke / 2f, style = Stroke(stroke))
                drawArc(ink, startAngle = 90f, sweepAngle = 180f, useCenter = true)
            }
            CaptureText("Before", ink)
        }
        if (anyChanged) CaptureButton(
            tag = CaptureTestTags.panelItem("look_reset_all"),
            description = "Reset all to the look's defaults",
            modifier = Modifier.height(36.dp),
            onClick = source.resetAll
        ) { CaptureText("Reset", CaptureColors.Accent, modifier = Modifier.padding(horizontal = 12.dp)) }
    }
}

@Composable
private fun LookAction(id: String, label: String, description: String, icon: ImageVector, enabled: Boolean, onClick: () -> Unit) {
    CaptureButton(
        tag = CaptureTestTags.panelItem(id), description = description, enabled = enabled,
        modifier = Modifier.height(36.dp).alpha(if (enabled) 1f else .35f),
        onClick = onClick
    ) {
        Row(Modifier.padding(horizontal = 12.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(5.dp)) {
            Icon(icon, null, Modifier.size(16.dp), tint = LabelColor)
            CaptureText(label, LabelColor)
        }
    }
}
