package com.rawr.camera.ui.controls

import com.rawr.camera.i18n.tr
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.size
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.architecture.CloseFocusSelector
import com.rawr.camera.architecture.CloseTopBarPanels
import com.rawr.camera.architecture.CycleVideoFps
import com.rawr.camera.architecture.CycleVideoResolution
import com.rawr.camera.architecture.SetCaptureGrid
import com.rawr.camera.architecture.SetExposureMode
import com.rawr.camera.architecture.SetFocusMode
import com.rawr.camera.architecture.SetWhiteBalanceMode
import com.rawr.camera.model.CaptureElement
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.DrawerEdge
import com.rawr.camera.model.DrawerPage
import com.rawr.camera.model.ExposureMode
import com.rawr.camera.model.FocusMode
import com.rawr.camera.model.GridMode
import com.rawr.camera.model.HighlightQuickMode
import com.rawr.camera.model.ViewfinderQuickState
import com.rawr.camera.model.WhiteBalanceMode
import com.rawr.camera.settings.model.AutoKeyExposure
import com.rawr.camera.settings.model.CaptureSharpeningLevel
import com.rawr.camera.settings.model.RawrMetering
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureLabelStyle
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.ContrastIcon
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.MutedLabelColor
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.outlined.Tune
import com.rawr.camera.ui.icons.outlined.Visibility
import com.rawr.camera.ui.uprightInLandscape
import androidx.compose.ui.unit.sp

/**
 * Everything an element needs to draw itself and act, gathered once by the screen so an element behaves the same
 * in every slot.
 */
internal class ElementContext(
    val state: CaptureUiState,
    val dispatch: CaptureDispatch,
    val quick: ViewfinderQuickState,
    val onQuickEvent: (CaptureQuickEvent) -> Unit,
    /** Recording (or starting/stopping it) locks what would bounce the session. */
    val videoLocked: Boolean,
    /** The tray floats over a 16:9 preview: labels get a shadow and a lighter muted tint. */
    val overPreview: Boolean,
    val showViewfinderControls: Boolean,
    val onToggleViewfinderControls: () -> Unit,
    val onSelectRulers: (RulerPanel) -> Unit,
    val onOpenWhiteBalance: () -> Unit,
    val onOpenMonitoring: () -> Unit,
    val onOpenMultiframeSettings: () -> Unit,
    val onOpenFilmSimSettings: () -> Unit,
    /** Opens [edge]'s drawer; with a page, at that page. */
    val onOpenDrawer: (DrawerEdge, DrawerPage?) -> Unit
) {
    val mutedLabel: Color get() = if (overPreview) PreviewLabelMuted else MutedLabelColor

    /** The same context for something laid over the image: labels get their shadow and lighter tint. */
    fun overImage(): ElementContext = if (overPreview) this else ElementContext(
        state, dispatch, quick, onQuickEvent, videoLocked, true, showViewfinderControls, onToggleViewfinderControls,
        onSelectRulers, onOpenWhiteBalance, onOpenMonitoring, onOpenMultiframeSettings, onOpenFilmSimSettings, onOpenDrawer
    )

    /** Hold on an element whose details live on a drawer page opens that page, wherever the user put it. */
    fun openPage(page: DrawerPage): (() -> Unit)? =
        quick.arrangement.drawerOf(page)?.let { edge -> { onOpenDrawer(edge, page) } }
}

private val ExposureCycle = listOf(
    ExposureMode.Auto,
    ExposureMode.ShutterPriority,
    ExposureMode.IsoPriority,
    ExposureMode.Manual
)

/** Draws [element] as one button that fills [modifier]. */
@Composable
internal fun ElementButton(element: CaptureElement, context: ElementContext, modifier: Modifier) {
    val state = context.state
    val dispatch = context.dispatch
    val quick = context.quick
    val tag = CaptureTestTags.element(element)
    when (element) {
        CaptureElement.ExposureMode -> {
            val modes = ExposureCycle.filter(state.capabilities.supportedExposureModes::contains)
            val current = state.exposureControl.mode
            fun choose(mode: ExposureMode) {
                dispatch(SetExposureMode(mode))
                context.onSelectRulers(RulerPanel.Exposure)
            }
            CaptureButton(
                tag = tag,
                description = "Exposure mode: " + when (current) {
                    ExposureMode.Auto -> "Auto"
                    ExposureMode.Manual -> "Manual"
                    ExposureMode.ShutterPriority -> "Shutter priority"
                    ExposureMode.IsoPriority -> "ISO priority"
                },
                modifier = modifier,
                enabled = modes.isNotEmpty(),
                onClick = { if (modes.isNotEmpty()) choose(modes[(modes.indexOf(current) + 1) % modes.size]) },
                onHold = if (ExposureMode.Manual in modes) ({ choose(ExposureMode.Manual) }) else null,
                holdLabel = "Manual exposure"
            ) {
                CaptureText(
                    current.shortLabel, Color.White, state.orientation, overPreview = context.overPreview,
                    glow = if (current != ExposureMode.Auto) CaptureColors.Accent else null
                )
            }
        }
        CaptureElement.ViewfinderStrip -> {
            val on = context.showViewfinderControls
            CaptureButton(
                tag = tag,
                description = "Viewfinder controls",
                active = on,
                role = Role.Switch,
                modifier = modifier,
                onClick = context.onToggleViewfinderControls
            ) {
                GlowIcon(context, Icons.Outlined.Tune, on)
            }
        }
        CaptureElement.WhiteBalance -> {
            val manual = state.whiteBalanceMode == WhiteBalanceMode.ManualTempTint
            CaptureButton(
                tag = tag,
                description = "White balance: ${state.whiteBalanceMode.label}",
                modifier = modifier,
                onClick = context.onOpenWhiteBalance,
                onHold = if (state.capabilities.manualWhiteBalanceSupported) ({
                    dispatch(CloseTopBarPanels)
                    dispatch(SetWhiteBalanceMode(WhiteBalanceMode.ManualTempTint))
                    context.onSelectRulers(RulerPanel.WhiteBalance)
                }) else null,
                holdLabel = "Manual white balance",
                doubleTapLabel = "Auto white balance",
                onDoubleTap = {
                    dispatch(CloseTopBarPanels)
                    dispatch(SetWhiteBalanceMode(WhiteBalanceMode.Auto))
                    context.onSelectRulers(RulerPanel.Exposure)
                }
            ) {
                val label = when (state.whiteBalanceMode) {
                    WhiteBalanceMode.Auto -> "AWB"
                    WhiteBalanceMode.ManualTempTint -> "MWB"
                    else -> "WB"
                }
                CaptureText(
                    label, context.mutedLabel, state.orientation, overPreview = context.overPreview,
                    glow = if (manual) CaptureColors.Accent else null
                )
            }
        }
        CaptureElement.Focus -> {
            val focus = state.focus.mode
            val mfSupported = state.capabilities.manualFocus.supported
            val canLockAf = state.capabilities.tapAfSupported
            CaptureButton(
                tag = tag,
                description = when (focus) {
                    FocusMode.Af -> "Focus mode: Autofocus"
                    FocusMode.AfLock -> "Focus mode: Autofocus locked"
                    FocusMode.Mf -> "Focus mode: Manual focus"
                },
                modifier = modifier,
                enabled = mfSupported || canLockAf || focus != FocusMode.Af,
                onClick = {
                    dispatch(CloseFocusSelector)
                    val next = if (focus == FocusMode.Mf || !mfSupported) FocusMode.Af else FocusMode.Mf
                    dispatch(SetFocusMode(next))
                    context.onSelectRulers(if (next == FocusMode.Mf) RulerPanel.Focus else RulerPanel.Exposure)
                },
                onHold = {
                    if (focus == FocusMode.Af && canLockAf) {
                        dispatch(CloseFocusSelector)
                        dispatch(SetFocusMode(FocusMode.AfLock))
                        context.onSelectRulers(RulerPanel.Exposure)
                    }
                },
                holdLabel = if (focus == FocusMode.Af && canLockAf) "Lock autofocus" else null,
                doubleTapLabel = "Autofocus",
                onDoubleTap = {
                    dispatch(CloseFocusSelector)
                    dispatch(SetFocusMode(FocusMode.Af))
                    context.onSelectRulers(RulerPanel.Exposure)
                }
            ) {
                val label = when (focus) {
                    FocusMode.Af -> "AF"
                    FocusMode.AfLock -> "AF-L"
                    FocusMode.Mf -> "MF"
                }
                CaptureText(
                    label, context.mutedLabel, state.orientation, overPreview = context.overPreview,
                    glow = if (focus == FocusMode.Af) null else CaptureColors.Accent
                )
            }
        }
        CaptureElement.Multiframe -> MultiframeToggle(state, dispatch, context.onOpenMultiframeSettings, modifier)
        CaptureElement.FilmSim -> FilmSimToggle(state, dispatch, context.onOpenFilmSimSettings, modifier)
        CaptureElement.VideoResolution -> {
            val resolution = state.videoResolution.label
            CaptureButton(
                tag = tag,
                description = "Video resolution $resolution",
                enabled = !context.videoLocked,
                modifier = modifier,
                onClick = { dispatch(CycleVideoResolution) }
            ) {
                CaptureText(
                    resolution, if (context.videoLocked) context.mutedLabel else LabelColor, state.orientation,
                    size = 11, maxLines = 2, overPreview = context.overPreview
                )
            }
        }
        CaptureElement.VideoFps -> CaptureButton(
            tag = tag,
            description = "Video frame rate ${state.videoFps} fps",
            enabled = !context.videoLocked,
            modifier = modifier,
            onClick = { dispatch(CycleVideoFps) }
        ) {
            CaptureText(
                "${state.videoFps} FPS", if (context.videoLocked) context.mutedLabel else LabelColor,
                state.orientation, size = 11, overPreview = context.overPreview
            )
        }
        CaptureElement.AeMode -> SettingElement(
            context, element, modifier,
            caption = "AE", value = if (quick.rawrAeEnabled) "RAWR" else "DEVICE",
            active = quick.rawrAeEnabled, enabled = !quick.locked,
            description = "Auto exposure ${if (quick.rawrAeEnabled) "Rawr" else "Device"}. Tap to switch.",
            onHold = context.openPage(DrawerPage.Exposure), holdLabel = "Exposure controls"
        ) { context.onQuickEvent(CaptureQuickEvent.ToggleRawrAe) }
        CaptureElement.Metering -> {
            val spot = state.spotAe.active
            val next = RawrMetering.entries[(quick.metering.ordinal + 1) % RawrMetering.entries.size]
            SettingElement(
                context, element, modifier,
                caption = "MTR", value = if (spot) "SPOT" else quick.metering.shortLabel(),
                active = spot, enabled = quick.rawrAeEnabled && !quick.locked,
                description = if (!quick.rawrAeEnabled) "Metering, used by Rawr auto exposure only"
                else "Metering ${quick.metering.label}" + (if (spot) ", overridden by spot" else "") + ". Tap for ${next.label}.",
                onHold = context.openPage(DrawerPage.Exposure), holdLabel = "Exposure controls"
            ) { context.onQuickEvent(CaptureQuickEvent.SetMetering(next)) }
        }
        CaptureElement.Highlights -> {
            val mode = quick.highlight.mode
            val next = HighlightQuickMode.entries[(mode.ordinal + 1) % HighlightQuickMode.entries.size]
            SettingElement(
                context, element, modifier,
                caption = "HL", value = when (mode) {
                    HighlightQuickMode.Off -> "OFF"
                    HighlightQuickMode.Propagation -> "PROP"
                    HighlightQuickMode.Opposed -> "OPP"
                },
                active = mode != HighlightQuickMode.Off, enabled = !quick.locked,
                description = "Highlight reconstruction ${mode.name}. Tap for ${next.name}.",
                onHold = context.openPage(DrawerPage.Image), holdLabel = "Image controls"
            ) { context.onQuickEvent(CaptureQuickEvent.SetHighlightMode(next)) }
        }
        CaptureElement.DynamicRange -> {
            val level = quick.dynamicRange
            val next = AutoKeyExposure.entries[(level.ordinal + 1) % AutoKeyExposure.entries.size]
            SettingElement(
                context, element, modifier,
                caption = "DR", value = when (level) {
                    AutoKeyExposure.Off -> "OFF"
                    AutoKeyExposure.Natural -> "LOW"
                    AutoKeyExposure.Medium -> "MED"
                    AutoKeyExposure.Strong -> "HIGH"
                },
                active = level != AutoKeyExposure.Off, enabled = !quick.locked,
                description = "Dynamic range ${level.label}. Tap for ${next.label}.",
                onHold = context.openPage(DrawerPage.Image), holdLabel = "Image controls"
            ) { context.onQuickEvent(CaptureQuickEvent.SetDynamicRange(next)) }
        }
        CaptureElement.Sharpening -> {
            val levels = listOf<CaptureSharpeningLevel?>(null) + CaptureSharpeningLevel.entries
            val current = quick.captureSharpening
            val next = levels[(levels.indexOf(current) + 1) % levels.size]
            SettingElement(
                context, element, modifier,
                caption = "SHARP", value = when (current) {
                    null -> "OFF"
                    CaptureSharpeningLevel.Low -> "LOW"
                    CaptureSharpeningLevel.Medium -> "MED"
                    CaptureSharpeningLevel.Sharp -> "HIGH"
                    CaptureSharpeningLevel.Sharpest -> "MAX"
                },
                active = current != null, enabled = !quick.locked,
                description = "Capture sharpening ${current?.label ?: "Off"}. Tap for ${next?.label ?: "Off"}.",
                onHold = context.openPage(DrawerPage.Image), holdLabel = "Image controls"
            ) { context.onQuickEvent(CaptureQuickEvent.SetCaptureSharpening(next)) }
        }
        CaptureElement.DcpProfile -> DcpElement(context, modifier)
        CaptureElement.Grid -> {
            val next = GridMode.entries[(state.grid.ordinal + 1) % GridMode.entries.size]
            SettingElement(
                context, element, modifier,
                caption = "GRID", value = when (state.grid) {
                    GridMode.Off -> "OFF"
                    GridMode.Thirds -> "3×3"
                    GridMode.FourByFour -> "4×4"
                    GridMode.Cross -> "+"
                },
                active = state.grid != GridMode.Off, enabled = true,
                description = "Grid ${state.grid.name}. Tap for ${next.name}."
            ) { dispatch(SetCaptureGrid(next)) }
        }
        CaptureElement.LevelMeter -> SettingElement(
            context, element, modifier,
            caption = "LEVEL", value = if (quick.levelMeterEnabled) "ON" else "OFF",
            active = quick.levelMeterEnabled, enabled = true,
            description = "Level meter ${if (quick.levelMeterEnabled) "on" else "off"}. Tap to switch.",
            role = Role.Switch
        ) { context.onQuickEvent(CaptureQuickEvent.SetLevelMeter(!quick.levelMeterEnabled)) }
        CaptureElement.Monitoring -> {
            val on = state.armedOverlays.isNotEmpty() || state.falseColorManual || state.activeScopes.isNotEmpty()
            IconElement(context, tag, "Monitoring and overlays", Icons.Outlined.Visibility, on, true, modifier, context.onOpenMonitoring)
        }
        CaptureElement.Minimal -> CaptureButton(
            tag = tag,
            description = "Minimal controls: keep only the lenses and the shutter. Turn off from the Tools page.",
            modifier = modifier,
            onClick = { context.onQuickEvent(CaptureQuickEvent.SetArrangement(quick.arrangement.copy(minimal = true))) }
        ) {
            CaptureText("MIN", context.mutedLabel, state.orientation, overPreview = context.overPreview)
        }
        CaptureElement.QuickControls -> ChevronElement(context, tag, "Top drawer", up = false, DrawerEdge.Top, modifier)
        CaptureElement.Look -> ChevronElement(context, tag, "Bottom drawer", up = true, DrawerEdge.Bottom, modifier)
    }
}

/** A setting shown as a small caption over its current value; the value lights up while it is not the default. */
@Composable
private fun SettingElement(
    context: ElementContext,
    element: CaptureElement,
    modifier: Modifier,
    caption: String,
    value: String,
    active: Boolean,
    enabled: Boolean,
    description: String,
    role: Role = Role.Button,
    onHold: (() -> Unit)? = null,
    holdLabel: String? = null,
    onClick: () -> Unit
) {
    CaptureButton(
        tag = CaptureTestTags.element(element),
        description = description,
        modifier = modifier,
        enabled = enabled,
        active = if (role == Role.Switch) active else null,
        role = role,
        onClick = onClick,
        onHold = onHold,
        holdLabel = holdLabel
    ) {
        ElementLabel(context, caption, value, active, enabled)
    }
}

@Composable
internal fun ElementLabel(context: ElementContext, caption: String, value: String, active: Boolean, enabled: Boolean) {
    Column(
        Modifier.uprightInLandscape(context.state.orientation),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.spacedBy(1.dp)
    ) {
        CaptureText(caption, context.mutedLabel.copy(alpha = if (enabled) 1f else .5f), size = 9, overPreview = context.overPreview)
        CaptureText(
            value,
            if (enabled) LabelColor else context.mutedLabel.copy(alpha = .5f),
            size = 12, overPreview = context.overPreview, emphasized = active,
            glow = if (active && enabled) CaptureColors.Accent else null
        )
    }
}

@Composable
private fun IconElement(
    context: ElementContext,
    tag: String,
    description: String,
    icon: ImageVector,
    active: Boolean,
    enabled: Boolean,
    modifier: Modifier,
    onClick: () -> Unit
) {
    CaptureButton(tag = tag, description = description, modifier = modifier, enabled = enabled, onClick = onClick) {
        GlowIcon(context, icon, active)
    }
}

/** An element's icon; while [active] it takes the glow colour and glows, like an active label. */
@Composable
private fun GlowIcon(context: ElementContext, icon: ImageVector, active: Boolean) {
    val modifier = Modifier.uprightInLandscape(context.state.orientation)
    val color = if (active) CaptureColors.Accent else context.mutedLabel
    GlowBox(active) { glowTint ->
        if (context.overPreview && glowTint == null) ContrastIcon(icon, color, 21.dp, modifier)
        else Icon(icon, null, modifier.size(21.dp), tint = glowTint ?: color)
    }
}

/** Opens a drawer: the same chevron as the footer, pointing the way the drawer comes in from. */
@Composable
private fun ChevronElement(
    context: ElementContext,
    tag: String,
    description: String,
    up: Boolean,
    edge: DrawerEdge,
    modifier: Modifier
) {
    val enabled = context.quick.arrangement.pages(edge).isNotEmpty() && !(edge == DrawerEdge.Bottom && context.videoLocked)
    CaptureButton(tag = tag, description = description, modifier = modifier, enabled = enabled, onClick = { context.onOpenDrawer(edge, null) }) {
        DrawerChevronGlyph(up, if (enabled) DrawerChevronColor else DrawerChevronColor.copy(alpha = .4f))
    }
}

internal val DrawerChevronColor = Color(0xFFB9BCBE)

@Composable
internal fun DrawerChevronGlyph(up: Boolean, color: Color = DrawerChevronColor) {
    Canvas(Modifier.size(width = 16.dp, height = 9.dp)) {
        val stroke = 1.8.dp.toPx()
        val tip = if (up) 0f else size.height
        val base = if (up) size.height else 0f
        drawLine(color, Offset(0f, base), Offset(size.width / 2f, tip), stroke, StrokeCap.Round)
        drawLine(color, Offset(size.width / 2f, tip), Offset(size.width, base), stroke, StrokeCap.Round)
    }
}

/** The selected lens's DCP profile: tap for a menu of its profiles and the camera's default. */
@Composable
private fun DcpElement(context: ElementContext, modifier: Modifier) {
    val state = context.state
    val dcp = context.quick.dcps.firstOrNull { it.lensId == state.selectedLensId }
    val profiles = dcp?.profiles.orEmpty()
    val enabled = profiles.isNotEmpty() && !context.quick.locked
    val selectedName = profiles.firstOrNull { it.file == dcp?.selectedFile }?.name
    var expanded by remember(dcp?.lensId) { mutableStateOf(false) }
    Box(modifier) {
        SettingElement(
            context, CaptureElement.DcpProfile, Modifier.matchParentSize(),
            caption = "DCP", value = selectedName?.let(::shortDcpName) ?: if (profiles.isEmpty()) "NONE" else "DEF",
            active = selectedName != null, enabled = enabled,
            description = when {
                profiles.isEmpty() -> "No DCP profiles for this lens"
                else -> "DCP profile: ${selectedName ?: "Camera default"}. Tap to choose."
            }
        ) { expanded = true }
        DropdownMenu(expanded = expanded && enabled, onDismissRequest = { expanded = false }) {
            val options = listOf(null to "Camera default") + profiles.map { it.file to it.name }
            options.forEach { (file, name) ->
                DropdownMenuItem(
                    text = {
                        Text(
                            tr(name),
                            color = if (file == dcp?.selectedFile) CaptureColors.Accent else LabelColor,
                            style = CaptureLabelStyle.copy(fontSize = 13.sp)
                        )
                    },
                    modifier = Modifier.testTag(CaptureTestTags.dcpOption(file)).semantics { selected = file == dcp?.selectedFile },
                    onClick = {
                        expanded = false
                        context.onQuickEvent(CaptureQuickEvent.SelectDcp(state.selectedLensId, file))
                    }
                )
            }
        }
    }
}

/** First word, at most five letters, so a profile name fits the slot. */
private fun shortDcpName(name: String): String = name.trim().split(' ', '_', '-').first().take(5)

private fun RawrMetering.shortLabel(): String = when (this) {
    RawrMetering.Matrix -> "MTX"
    RawrMetering.CenterWeighted -> "CTR"
    RawrMetering.Average -> "AVG"
    RawrMetering.Highlight -> "HI"
}
