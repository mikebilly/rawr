package com.rawr.camera.settings.ui

import com.rawr.camera.i18n.tr
import androidx.compose.foundation.layout.*
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.CaptureControlLayout
import com.rawr.camera.model.ControlSurfaceStyle
import com.rawr.camera.model.GridMode
import com.rawr.camera.settings.architecture.*
import com.rawr.camera.settings.model.*

@Composable
internal fun DisplayControlsSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    // Rawr 17U fork: on the Original layout (Ed's own capture screen) the fork's capture-screen options do nothing:
    // they stay greyed out with a note, so a switch of layout explains itself (Dec 12, a user's pinch zoom).
    val original = com.rawr.camera.ui.DockLayout.edUi
    fun forkOnly(text: String?): String = if (original) NOT_IN_ORIGINAL + (text?.let { " $it" } ?: "") else text ?: ""
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("DisplayControls")) {
        SettingsGroup(title = "Display") {
            GridModeSettingsRow(state.values.gridMode) { dispatch.invoke(SetGridMode(it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Level meter",
                checked = state.values.levelMeterEnabled,
                supportingText = "Horizon line for tilt, a pitch gauge for up/down, and a bubble level when the camera points at the sky or ground.",
                testTag = SettingsTestTags.row("DisplayControls", "level_meter")
            ) { dispatch.invoke(SetLevelMeter(it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Light meter",
                checked = state.values.lightMeterEnabled,
                supportingText = forkOnly("Reads the sensors beside the rear cameras: lux, incident EV, colour temperature, " +
                    "mains flicker and the laser AF distance, with a warning when the shutter speed will band. " +
                    "Phones without these sensors show nothing."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "light_meter")
            ) { dispatch.invoke(SetLightMeter(it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "DCP Quick Select",
                checked = state.values.showDcpQuickSelect,
                supportingText = forkOnly("Classic: a DCP key in the top bar with the lens's profile (a tap lists the profiles, a long press " +
                    "opens Settings > Lens). Studio and Minimal have a DCP " +
                    "key in the Fn row instead (Fn > EDIT moves or hides it); Original places a DCP element."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "dcp_quick_select")
            ) { dispatch.invoke(SetShowDcpQuickSelect(it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Exposure row on viewfinder",
                checked = state.values.vfShowExposure,
                supportingText = forkOnly("ISO, shutter, EV, WB and AF buttons over the preview."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "vf_show_exposure")
            ) { dispatch.invoke(SetViewfinderControlVisible(VfControl.Exposure, it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Info bar",
                checked = state.values.vfShowInfoBar,
                supportingText = forkOnly("The exposure readout under the top bar."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "vf_show_info_bar")
            ) { dispatch.invoke(SetViewfinderControlVisible(VfControl.InfoBar, it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Eye button shows/hides these",
                checked = state.values.vfEyeControls,
                supportingText = forkOnly("Adds a VF tab to the viewfinder top sheet (eye button or swipe down from the top) to toggle them while shooting."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "vf_eye_controls")
            ) { dispatch.invoke(SetEyeControlsViewfinder(it)) }
            SettingDivider()
            ViewfinderResolutionRow(state.values.viewfinderDivisor) { dispatch.invoke(SetViewfinderDivisor(it)) }
            SettingDivider()
            ViewfinderResolutionRow(state.values.videoViewfinderDivisor, video = true) {
                dispatch.invoke(SetVideoViewfinderDivisor(it))
            }
            SettingDivider()
            // Rawr 17U fork: held sideways, keep the portrait arrangement and turn only the labels (KavasCr's request).
            val landscapeContext = androidx.compose.ui.platform.LocalContext.current
            androidx.compose.runtime.remember { com.rawr.camera.settings.model.LandscapeLayoutSettings.load(landscapeContext) }
            SettingsSwitchRow(
                title = "Keep the bottom layout in landscape",
                checked = com.rawr.camera.settings.model.LandscapeLayoutSettings.keepBottomLayout,
                supportingText = forkOnly("Held sideways, the controls stay under the picture as in portrait and only their " +
                    "labels turn. Off: they move to a panel beside the picture."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "landscape_keep_bottom")
            ) { com.rawr.camera.settings.model.LandscapeLayoutSettings.update(it) }
        }
        SettingsGroup(title = "Controls") {
            // Rawr 17U fork: what a long press does on the capture screen's keys (Paulo, Dec 23).
            if (!original) {
                SettingsRow(
                    title = "Long press on the keys",
                    supportingText = "On most keys of the capture screen a long press explains the key. On these it does something: FILM, MULTI-F, STAB, CODEC, LOOK, DCP and the lenses open their settings. DRIVE opens the burst viewer. FLASH turns the torch on and off. MEM goes back to the settings before. P.FRAME turns the frame on or off. PEAKING and SCOPE open VIEW. ISO, SHUTTER, WB and AF lock the value in use. The last photo opens the Renderer.",
                    testTag = SettingsTestTags.row("DisplayControls", "long_press")
                )
                SettingDivider()
            }
            LensBarGroupingRow(state.values.lensBarGrouping, original) { dispatch.invoke(SetLensBarGrouping(it)) }
            SettingDivider()
            LensBarSizeRow(state.values.lensBarSize, original) { dispatch.invoke(SetLensBarSize(it)) }
            SettingDivider()
            // Rawr 17U fork: a double tap on the lens in use steps to its next variant (iG0Lka's request).
            val doubleTapContext = androidx.compose.ui.platform.LocalContext.current
            androidx.compose.runtime.remember { com.rawr.camera.settings.model.LensDoubleTapSettings.load(doubleTapContext) }
            SettingsSwitchRow(
                title = "Double tap for the next variant",
                checked = com.rawr.camera.settings.model.LensDoubleTapSettings.enabled,
                supportingText = forkOnly("A double tap on the lens in use steps through its variants (10x, H10x, 20x...). " +
                    "A single tap then opens the variants a moment later."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "lens_double_tap")
            ) { com.rawr.camera.settings.model.LensDoubleTapSettings.update(it) }
            SettingDivider()
            // Rawr 17U fork: a single tap on the lens in use steps to its next variant (Oppo style, iG0Lka_ru's request).
            SettingsSwitchRow(
                title = "Tap again for the next variant",
                checked = com.rawr.camera.settings.model.LensDoubleTapSettings.singleTap,
                supportingText = forkOnly("A tap on the lens in use steps through its variants (1x DCG, 50MP, ISZ...) " +
                    "instead of opening the list."),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "lens_single_tap")
            ) { com.rawr.camera.settings.model.LensDoubleTapSettings.updateSingleTap(it) }
            SettingDivider()
            val controlsContext = androidx.compose.ui.platform.LocalContext.current
            // Rawr 17U fork: from apos-fandango's Rawr X14U (dd8556fa).
            androidx.compose.runtime.LaunchedEffect(Unit) { com.rawr.camera.settings.model.TapFocusSettings.load(controlsContext) }
            val tapHold by com.rawr.camera.settings.model.TapFocusSettings.holdMs.collectAsState()
            DropdownChoiceRow(
                title = "Tap focus holds for",
                selected = tapHold,
                values = com.rawr.camera.settings.model.TapFocusSettings.HOLDS,
                label = { if (it == 0) "Until next tap" else "${it / 1000} s" },
                supportingText = if (tapHold == 0) "Until another tap, or a focus mode or lens change"
                    else "In continuous AF; then AF goes back to the whole frame",
                testTag = SettingsTestTags.row("DisplayControls", "tap_focus_hold")
            ) { com.rawr.camera.settings.model.TapFocusSettings.update(it) }
            SettingDivider()
            // Rawr 17U fork: digital zoom, GCam style (DigitalZoomSettings).
            androidx.compose.runtime.LaunchedEffect(Unit) { com.rawr.camera.settings.model.DigitalZoomSettings.load(controlsContext) }
            val pinchZoom by com.rawr.camera.settings.model.DigitalZoomSettings.enabled.collectAsState()
            SettingsSwitchRow(
                title = "Pinch to zoom",
                checked = pinchZoom,
                supportingText = forkOnly("Digital zoom up to 28x on the lens in use (120x on the tele): viewfinder, JPEG and HEVC / APV video. The DNG and RAW video stay the whole frame"),
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "pinch_zoom")
            ) { com.rawr.camera.settings.model.DigitalZoomSettings.setEnabled(it) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Full screen",
                checked = com.rawr.camera.ui.DockLayout.fullscreen,
                supportingText = "Hides the status bar (clock, battery, icons) on the capture screen. A swipe down from the top shows it for a moment",
                testTag = SettingsTestTags.row("DisplayControls", "fullscreen")
            ) { com.rawr.camera.ui.DockLayout.setFullscreen(controlsContext, it) }
            SettingDivider()
            // Rawr 17U fork: the gallery button's app, as GCam offers (Konstantin G., Dec 18).
            // Galleries first; then, after a marker, every other app that opens a photo (Paulo, Dec 18).
            val galleries = remember { com.rawr.camera.integration.GalleryApp.installed(controlsContext) }
            val otherApps = remember { com.rawr.camera.integration.GalleryApp.others(controlsContext) }
            val allApps = galleries + otherApps
            var gallery by remember { mutableStateOf(com.rawr.camera.integration.GalleryApp.chosen(controlsContext)) }
            DropdownChoiceRow(
                title = "Gallery app",
                selected = gallery,
                values = listOf("") + galleries.map { it.first } +
                    (if (otherApps.isEmpty()) emptyList() else listOf(com.rawr.camera.integration.GalleryApp.OTHERS)) +
                    otherApps.map { it.first },
                label = { pkg ->
                    when (pkg) {
                        "" -> "Automatic"
                        com.rawr.camera.integration.GalleryApp.OTHERS -> "Other apps that open photos:"
                        else -> allApps.firstOrNull { it.first == pkg }?.second ?: pkg
                    }
                },
                supportingText = "The app the gallery button opens photos in. Automatic: the one Android uses for photos",
                testTag = SettingsTestTags.row("DisplayControls", "gallery_app")
            ) {
                if (it != com.rawr.camera.integration.GalleryApp.OTHERS) {
                    gallery = it
                    com.rawr.camera.integration.GalleryApp.choose(controlsContext, it)
                }
            }
            SettingDivider()
            val pinchRecording by com.rawr.camera.settings.model.DigitalZoomSettings.whileRecording.collectAsState()
            SettingsSwitchRow(
                title = "Pinch while recording",
                checked = pinchRecording,
                enabled = pinchZoom && !original,
                supportingText = forkOnly("HEVC / APV recordings follow the pinch zoom. No gyro stabilisation with this on, and at 4K60 a few frames can drop when the zoom leaves 1x"),
                testTag = SettingsTestTags.row("DisplayControls", "pinch_zoom_recording")
            ) { com.rawr.camera.settings.model.DigitalZoomSettings.setWhileRecording(it) }
            SettingDivider()
            // Rawr 17U fork: the tele optical zoom control's look (bar above the exposure row, or a vertical
            // wheel / dial / rocker on the viewfinder's edge, ported from the Telezoom module).
            val teleStyle = com.rawr.camera.model.TeleZoomStyle.fromId(state.values.teleZoomStyle)
            // Rawr 17U fork (Dec 19): picked from its list, not stepped.
            DropdownChoiceRow(
                title = "Tele Zoom Control",
                selected = teleStyle,
                values = com.rawr.camera.model.TeleZoomStyle.entries,
                label = { it.label },
                supportingText = if (original) NOT_IN_ORIGINAL else null,
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "tele_zoom_style"),
                onSelect = { dispatch.invoke(SetTeleZoomStyle(it.id)) }
            )
            SettingDivider()
            SettingsSwitchRow(
                title = "Tele Zoom Always On",
                checked = state.values.teleZoomAlwaysOn,
                supportingText = if (original) NOT_IN_ORIGINAL else null,
                enabled = !original,
                testTag = SettingsTestTags.row("DisplayControls", "tele_zoom_always_on")
            ) { dispatch.invoke(SetTeleZoomAlwaysOn(it)) }
            SettingDivider()
            // Rawr 17U fork: take a photo by voice (offline recognizer; the viewfinder does the listening).
            SettingsSwitchRow(
                title = "Voice Shutter",
                checked = state.values.voiceShutter,
                supportingText = "Say \"Cheese\" or \"Capture\" to take a photo. It listens through the microphone only while the " +
                    "viewfinder is open in Photo mode (Android shows its microphone indicator), and the speech model runs on this " +
                    "phone: nothing is recorded or sent. English only. The first start unpacks a 68 MB speech model.",
                testTag = SettingsTestTags.row("DisplayControls", "voice_shutter")
            ) { dispatch.invoke(SetVoiceShutter(it)) }
            SettingDivider()
            // Rawr 17U fork: AUTO TRIGGER, the shutter fires when the scene moves or flashes (Photo mode).
            val autoTrigger = com.rawr.camera.model.AutoTriggerSetting.fromId(state.values.autoTrigger)
            DropdownChoiceRow(
                title = "Auto Trigger",
                selected = autoTrigger,
                values = com.rawr.camera.model.AutoTriggerSetting.entries,
                label = { it.label },
                supportingText = "Takes the photo by itself in Photo mode: MOTION when something moves in the frame " +
                    "(wildlife, a passing car, a jump), LIGHTNING when the whole frame flashes brighter (lightning, " +
                    "fireworks). Hold the phone still on a tripod or a support. Low, Medium or High is how small a " +
                    "change fires it. While it is on, a badge shows on the viewfinder. It starts watching 3 s after it is " +
                    "turned on or the viewfinder comes back. Not in Night.",
                testTag = SettingsTestTags.row("DisplayControls", "auto_trigger"),
                onSelect = { dispatch.invoke(com.rawr.camera.settings.architecture.SetAutoTrigger(it.id)) }
            )
            SettingDivider()
            // Rawr 17U fork: the Wear OS companion (the watch app is installed separately).
            SettingsSwitchRow(
                title = "Watch Remote",
                checked = state.values.watchRemote,
                supportingText = "Lets the Rawr Remote app on your paired Wear OS watch show this viewfinder and take photos. " +
                    "Open Rawr here first, in Photo mode, then open Rawr Remote on the watch. It streams over Bluetooth only " +
                    "while both are open.",
                testTag = SettingsTestTags.row("DisplayControls", "watch_remote")
            ) { dispatch.invoke(SetWatchRemote(it)) }
            SettingDivider()
            // Rawr 17U fork: the Xiaomi Photography Kit grip's controls (read over USB), while a grip is attached (as
            // the shortcut on the settings home).
            val gripContext = androidx.compose.ui.platform.LocalContext.current
            val gripAttached = androidx.compose.runtime.remember {
                com.rawr.camera.integration.GripUsbReader.attached(gripContext)
            }
            if (gripAttached) {
                SettingsRow(
                    "Photography Kit",
                    "Grip controls",
                    testTag = SettingsTestTags.row("DisplayControls", "photography_kit"),
                    onClick = {
                        dispatch.invoke(OpenSection(SettingsSection.PhotographyKit))
                    }
                )
                SettingDivider()
            }
            // Rawr 17U fork: the Leitzphone's ring (integration/LeitzRing.kt), only on phones that have its sensor.
            val ringAvailable = androidx.compose.runtime.remember {
                com.rawr.camera.integration.LeitzRing.available(gripContext)
            }
            if (ringAvailable) {
                val ring = com.rawr.camera.integration.LeitzRing
                DropdownChoiceRow(
                    title = "Focus ring",
                    selected = ring.use,
                    values = com.rawr.camera.integration.LeitzRing.Use.entries,
                    label = { it.label },
                    supportingText = "The Leitzphone's ring around the camera. Zoom like the stock camera: about a turn " +
                        "from 0.6x to 4.3x, changing lens on the way. Manual focus: a turn across the whole range.",
                    testTag = SettingsTestTags.row("DisplayControls", "leitz_ring")
                ) { ring.setUse(gripContext, it) }
                SettingDivider()
                DropdownChoiceRow(
                    title = "Focus ring speed",
                    selected = ring.speed,
                    values = com.rawr.camera.integration.LeitzRing.Speed.entries,
                    label = { it.label },
                    enabled = ring.use != com.rawr.camera.integration.LeitzRing.Use.Off,
                    supportingText = "Fine: twice the turn for the same change. Fast: half."
                ) { ring.setSpeed(gripContext, it) }
                SettingDivider()
                SettingsSwitchRow(
                    title = "Reverse the ring",
                    supportingText = "Turning the ring zooms or focuses the other way round.",
                    checked = ring.reverse,
                    enabled = ring.use != com.rawr.camera.integration.LeitzRing.Use.Off
                ) { ring.setReverse(gripContext, it) }
                SettingDivider()
            }
        }
        SettingsGroup {
            SettingsRow(
                "Monitoring",
                "Focus peaking behavior",
                testTag = SettingsTestTags.row("DisplayControls", "monitoring"),
                onClick = {
                    dispatch.invoke(OpenSection(SettingsSection.Monitoring))
                }
            )
            SettingDivider()
            // Rawr 17U fork: one page for the capture screen's look (Paulo, Dec 8): the layout (new or previous),
            // the previous one's buttons, and the colours both use.
            SettingsRow(
                "Layout",
                "Studio, Minimal, Classic or Original capture screen, its buttons and the colours",
                testTag = SettingsTestTags.row("DisplayControls", "control_style"),
                onClick = {
                    dispatch.invoke(OpenSection(SettingsSection.ControlStyle))
                }
            )
        }
    }
}

@Composable
internal fun MonitoringSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("Monitoring")) {
        SettingsGroup(description = "Monitoring overlays are activated from the Capture Screen.") {
            SelectorDropdownRow(
                state,
                ChoiceSelectorKind.PeakingSensitivity,
                dispatch,
                testTag = SettingsTestTags.row("Monitoring", "peaking_sensitivity")
            )
        }
    }
}

@Composable
internal fun ControlStyleSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    val haptics = LocalSettingsHaptics.current
    val layoutContext = androidx.compose.ui.platform.LocalContext.current
    val dock = com.rawr.camera.ui.DockLayout
    SettingsPageContainer {
        SettingsGroup(
            title = "Layout",
            description = "Studio: options in a row above the picture, values and lenses below, Fn for the rest. " +
                "Minimal: the same with the values in one slim line and the options row in a drawer above the picture. " +
                "Classic: Rawr's capture screen before these. " +
                "Original: Ed's own capture screen (#188); hold the buttons around the shutter to arrange it."
        ) {
            listOf(
                Triple(0, "Studio", "layout_studio"),
                Triple(1, "Minimal", "layout_minimal"),
                Triple(2, "Classic", "layout_classic"),
                Triple(3, "Original", "layout_original")
            ).forEachIndexed { i, (value, name, tag) ->
                if (i > 0) SettingDivider()
                SettingsSelectionRow(
                    title = name,
                    selected = dock.style == value,
                    testTag = SettingsTestTags.row("ControlStyle", tag),
                    onClick = {
                        haptics.detent()
                        dock.setStyle(layoutContext, value)
                    }
                )
            }
        }
        if (dock.on) {
            SettingsGroup(title = "Buttons") {
                SettingsSelectionRow(
                    title = "Flat",
                    selected = !dock.reliefChosen,
                    supportingText = "A hairline on the left of each key, a dot under what is in use",
                    testTag = SettingsTestTags.row("ControlStyle", "dock_flat"),
                    onClick = {
                        haptics.detent()
                        dock.setRelief(layoutContext, false)
                    }
                )
                SettingDivider()
                SettingsSelectionRow(
                    title = "Relief",
                    selected = dock.reliefChosen,
                    supportingText = "Raised keys; what is in use sinks, with a bar",
                    testTag = SettingsTestTags.row("ControlStyle", "dock_relief"),
                    onClick = {
                        haptics.detent()
                        dock.setRelief(layoutContext, true)
                    }
                )
            }
            // Rawr 17U fork (iG0Lka_ru on Telegram, Dec 10): how dark the controls' backing is over the picture.
            SettingsGroup(title = "Controls over the picture") {
                StandaloneNumericSliderRow(
                    identity = "dock_backing",
                    label = "Backing",
                    supportingText = "How dark the backing behind the controls is where the picture runs under them " +
                        "(16:9 video, 3:2 and 16:9 photos). 0% is fully transparent.",
                    minimum = 0f,
                    maximum = 100f,
                    step = 5f,
                    decimals = 0,
                    value = dock.backing * 100f,
                    defaultValue = com.rawr.camera.ui.DockLayout.BACKING_DEFAULT * 100f,
                    unit = "%",
                    onValueChange = { dock.setBacking(layoutContext, it / 100f) }
                )
            }
        }
        if (dock.style == 2) ClassicLayoutGroups(state, dispatch)
        ExposureMemoryGroup()
        ThemeGroups()
    }
}

/** The previous capture screen's own choices (Settings > Layout > Classic). */
@Composable
private fun ClassicLayoutGroups(state: SettingsUiState, dispatch: SettingsDispatch) {
    val haptics = LocalSettingsHaptics.current
        SettingsGroup(
            title = "Controls",
            description = "Classic keeps SS/ISO/EV sliders in the viewfinder. Compact moves WB/SS/ISO/EV to scrubbable buttons by the shutter, with multiframe and film sim pills."
        ) {
            SettingsSelectionRow(
                title = "Classic",
                selected = state.values.captureControlLayout == CaptureControlLayout.Classic,
                onClick = {
                    haptics.detent()
                    dispatch.invoke(SetCaptureControlLayout(CaptureControlLayout.Classic))
                }
            )
            SettingDivider()
            SettingsSelectionRow(
                title = "Compact",
                selected = state.values.captureControlLayout == CaptureControlLayout.Compact,
                onClick = {
                    haptics.detent()
                    dispatch.invoke(SetCaptureControlLayout(CaptureControlLayout.Compact))
                }
            )
        }
        SettingsGroup(
            title = "Material",
            description = "Changes only the visual material used by Capture Screen controls. Layout and interaction stay identical."
        ) {
            SettingsSelectionRow(
                title = "Frosted",
                selected = state.values.controlSurfaceStyle == ControlSurfaceStyle.Frosted,
                onClick = {
                    haptics.detent()
                    dispatch.invoke(SetControlSurfaceStyle(ControlSurfaceStyle.Frosted))
                }
            )
            SettingDivider()
            SettingsSelectionRow(
                title = "Basic",
                selected = state.values.controlSurfaceStyle == ControlSurfaceStyle.Basic,
                onClick = {
                    haptics.detent()
                    dispatch.invoke(SetControlSurfaceStyle(ControlSurfaceStyle.Basic))
                }
            )
        }
        val palette = com.rawr.camera.ui.CapturePalette
        SettingsGroup(title = "Button shape", description = "SQUARE is the Leica look. PILL turns square buttons into circles.") {
            com.rawr.camera.ui.ButtonShapeStyle.entries.forEachIndexed { index, style ->
                if (index > 0) SettingDivider()
                SettingsSelectionRow(
                    title = style.label,
                    selected = palette.buttonShape == style,
                    testTag = SettingsTestTags.row("ControlStyle", "shape_${style.name.lowercase()}"),
                    onClick = {
                        haptics.detent()
                        palette.updateButtonShape(style)
                    }
                )
            }
        }
        SettingsGroup(title = "Surfaces", description = "The panels of the capture screen, under and over the picture.") {
            com.rawr.camera.ui.SurfaceStyle.entries.forEachIndexed { index, style ->
                if (index > 0) SettingDivider()
                SettingsSelectionRow(
                    title = style.label,
                    selected = palette.surface == style,
                    supportingText = style.description,
                    testTag = SettingsTestTags.row("ControlStyle", "surface_${style.name.lowercase()}"),
                    onClick = {
                        haptics.detent()
                        palette.updateSurface(style)
                    }
                )
            }
        }
        SettingsGroup(title = "Viewfinder values") {
            SettingsSwitchRow(
                title = "Value backgrounds",
                checked = palette.valueBackgrounds,
                supportingText = "Boxes behind ISO, SS, EV, WB, LOOK and the lens buttons. Off: text with shadow only; the active one stays marked.",
                testTag = SettingsTestTags.row("ControlStyle", "value_backgrounds")
            ) { palette.updateValueBackgrounds(it) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Drag scale",
                checked = palette.dragScale,
                supportingText = "Scale of neighbouring values under the big readout while dragging.",
                testTag = SettingsTestTags.row("ControlStyle", "drag_scale")
            ) { palette.updateDragScale(it) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Tap opens slider bar",
                checked = palette.tapSliderBar,
                supportingText = "A single tap on ISO, SS, EV, WB or focus opens a horizontal bar above the row; drag left/right to set.",
                testTag = SettingsTestTags.row("ControlStyle", "tap_slider_bar")
            ) { palette.updateTapSliderBar(it) }
        }
}

/** The colours, for both layouts (the new one takes the accent). */
@Composable
private fun ThemeGroups() {
    val haptics = LocalSettingsHaptics.current
        SettingsGroup(
            title = "Colours",
            description = "Studio, Minimal and Classic. EMBER is the default; the others change the accent (the marks, dots and Fn). Editing any colour below makes it CUSTOM."
        ) {
            com.rawr.camera.ui.ThemePreset.entries.forEachIndexed { index, preset ->
                if (index > 0) SettingDivider()
                SettingsSelectionRow(
                    title = preset.label,
                    selected = com.rawr.camera.ui.CapturePalette.preset == preset,
                    testTag = SettingsTestTags.row("ControlStyle", "theme_${preset.name.lowercase()}"),
                    onClick = {
                        haptics.detent()
                        com.rawr.camera.ui.CapturePalette.selectPreset(preset)
                    }
                )
            }
        }
        SettingsGroup(title = "Custom colours", description = "Tap a colour to enter its hex value (RRGGBB). Studio and Minimal use the accent; the others are Classic's.") {
            com.rawr.camera.ui.ThemeColor.entries.forEachIndexed { index, color ->
                if (index > 0) SettingDivider()
                ThemeColorRow(color)
            }
            SettingDivider()
            SettingsRow(
                "Reset to EMBER",
                testTag = SettingsTestTags.row("ControlStyle", "theme_reset"),
                onClick = {
                    haptics.detent()
                    com.rawr.camera.ui.CapturePalette.reset()
                }
            )
        }
}

@Composable
private fun ThemeColorRow(color: com.rawr.camera.ui.ThemeColor) {
    val palette = com.rawr.camera.ui.CapturePalette
    val current = palette.color(color)
    var editing by remember { mutableStateOf(false) }
    SettingsRow(
        title = color.label,
        value = "#" + palette.hex(current),
        supportingText = color.description,
        testTag = SettingsTestTags.row("ControlStyle", "theme_color_${color.name.lowercase()}"),
        onClick = { editing = true },
        trailing = {
            val shape = RoundedCornerShape(6.dp)
            Box(
                Modifier
                    .size(28.dp)
                    .background(current, shape)
                    .border(1.dp, Color(0xFF5A5A5A), shape)
            )
        }
    )
    if (editing) {
        var text by remember { mutableStateOf(palette.hex(current)) }
        val parsed = palette.parseHex(text)
        androidx.compose.material3.AlertDialog(
            onDismissRequest = { editing = false },
            title = { Text(color.label) },
            text = {
                androidx.compose.material3.OutlinedTextField(
                    value = text,
                    onValueChange = { text = it.take(7) },
                    singleLine = true,
                    isError = parsed == null,
                    prefix = { Text("#") },
                    supportingText = { Text(if (parsed == null) "6 hex digits, e.g. E2001A" else color.description) }
                )
            },
            confirmButton = {
                androidx.compose.material3.TextButton(
                    enabled = parsed != null,
                    onClick = {
                        parsed?.let { palette.setColor(color, it) }
                        editing = false
                    }
                ) { Text(tr("OK")) }
            },
            dismissButton = {
                androidx.compose.material3.TextButton(onClick = { editing = false }) { Text(tr("Cancel")) }
            }
        )
    }
}

@Composable
private fun GridModeSettingsRow(selected: GridMode, onSelect: (GridMode) -> Unit) {
    val expanded = androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(false) }
    val labels =
        mapOf(
            GridMode.Off to "Off",
            GridMode.Thirds to "Rule of thirds",
            GridMode.FourByFour to "4 × 4",
            GridMode.Cross to "Crosshair"
        )
    Box {
        SettingsRow("Grid", labels.getValue(selected), onClick = { expanded.value = true })
        DropdownMenu(expanded = expanded.value, onDismissRequest = { expanded.value = false }) {
            GridMode.entries.forEach { mode ->
                DropdownMenuItem(
                    text = { Text(tr(labels.getValue(mode))) },
                    onClick = {
                        onSelect(mode)
                        expanded.value = false
                    }
                )
            }
        }
    }
}

@Composable
private fun LensBarGroupingRow(value: LensBarGrouping, original: Boolean = false, onSelect: (LensBarGrouping) -> Unit) {
    val expanded = remember { mutableStateOf(false) }
    Box {
        SettingsRow(
            "Lens Bar",
            value.label,
            supportingText = (if (original) "$NOT_IN_ORIGINAL " else "") +
                "Auto keeps every lens on one row while they fit, and falls back to one button per " +
                "lens with its modes above it when they don't. Grouped always does that; All lenses never does, " +
                "and scrolls sideways instead.",
            enabled = !original,
            testTag = SettingsTestTags.row("DisplayControls", "lens_bar_grouping"),
            onClick = { expanded.value = true }
        )
        DropdownMenu(expanded = expanded.value, onDismissRequest = { expanded.value = false }) {
            LensBarGrouping.entries.forEach { entry ->
                DropdownMenuItem(
                    text = { Text(entry.label) },
                    onClick = {
                        onSelect(entry)
                        expanded.value = false
                    }
                )
            }
        }
    }
}

@Composable
private fun LensBarSizeRow(value: LensBarSize, original: Boolean = false, onSelect: (LensBarSize) -> Unit) {
    val expanded = remember { mutableStateOf(false) }
    Box {
        SettingsRow(
            "Lens Button Size",
            value.label,
            supportingText = (if (original) "$NOT_IN_ORIGINAL " else "") + "Scales the lens buttons and the area that answers a tap.",
            enabled = !original,
            testTag = SettingsTestTags.row("DisplayControls", "lens_bar_size"),
            onClick = { expanded.value = true }
        )
        DropdownMenu(expanded = expanded.value, onDismissRequest = { expanded.value = false }) {
            LensBarSize.entries.forEach { entry ->
                DropdownMenuItem(
                    text = { Text(entry.label) },
                    onClick = {
                        onSelect(entry)
                        expanded.value = false
                    }
                )
            }
        }
    }
}

@Composable
private fun ViewfinderResolutionRow(divisor: Int, video: Boolean = false, onSelect: (Int) -> Unit) {
    val expanded = remember { mutableStateOf(false) }
    // Divisor of the preview size the viewfinder look renders at. Film sim
    // never renders above High, so Full and High look the same there.
    val labels = mapOf(1 to "Full", 2 to "High", 3 to "Balanced", 4 to "Fast")
    Box {
        SettingsRow(
            if (video) "Viewfinder Resolution (Video)" else "Viewfinder Resolution (Photo)",
            labels.getValue(divisor.coerceIn(1, 4)),
            supportingText = if (video)
                "In Video mode. Fast leaves the GPU to the recording (RAW at 60 fps). Video files are not affected."
            else "Lower resolution reduces GPU load and heat. Photos are not affected.",
            testTag = SettingsTestTags.row("DisplayControls", if (video) "video_viewfinder_resolution" else "viewfinder_resolution"),
            onClick = { expanded.value = true }
        )
        DropdownMenu(expanded = expanded.value, onDismissRequest = { expanded.value = false }) {
            labels.forEach { (value, label) ->
                DropdownMenuItem(
                    text = { Text(tr(label)) },
                    onClick = {
                        onSelect(value)
                        expanded.value = false
                    }
                )
            }
        }
    }
}

/** Exposure memory lives with the camera controls (read by the viewfinder's camera coordinator). */
@Composable
private fun ExposureMemoryGroup() {
    val haptics = LocalSettingsHaptics.current
    val context = androidx.compose.ui.platform.LocalContext.current
    val prefs = remember { context.getSharedPreferences("rawr_camera_controls", android.content.Context.MODE_PRIVATE) }
    var shared by remember { mutableStateOf(prefs.getBoolean("shared", false)) }
    SettingsGroup(
        title = "Exposure memory",
        description = "How exposure mode, ISO, shutter, EV and WB follow lens changes. Both are kept after closing the app."
    ) {
        SettingsSelectionRow(
            title = "Per camera",
            supportingText = "Each lens keeps its own values.",
            selected = !shared,
            testTag = SettingsTestTags.row("ControlStyle", "memory_per_camera"),
            onClick = {
                haptics.detent()
                shared = false
                prefs.edit().putBoolean("shared", false).apply()
            }
        )
        SettingDivider()
        SettingsSelectionRow(
            title = "Shared",
            supportingText = "One set for every lens, like one camera body (focus stays per lens).",
            selected = shared,
            testTag = SettingsTestTags.row("ControlStyle", "memory_shared"),
            onClick = {
                haptics.detent()
                shared = true
                prefs.edit().putBoolean("shared", true).apply()
            }
        )
    }
}

/** Rawr 17U fork: the note on options the Original layout (Ed's capture screen) does not use; a sentence of its own for tr(). */
private const val NOT_IN_ORIGINAL = "Not in Original (Ed's screen)."
