package com.rawr.camera.settings.ui

import com.rawr.camera.i18n.tr
import android.Manifest
import android.content.pm.PackageManager
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.*
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.LifecycleResumeEffect
import com.rawr.camera.settings.architecture.*
import com.rawr.camera.settings.model.*
import kotlin.math.roundToInt

@Composable
internal fun CaptureSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    val context = LocalContext.current
    fun locationPermitted() = listOf(Manifest.permission.ACCESS_FINE_LOCATION, Manifest.permission.ACCESS_COARSE_LOCATION)
        .any { context.checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED }
    var locationGranted by remember(context) { mutableStateOf(locationPermitted()) }
    LifecycleResumeEffect(context) {
        locationGranted = locationPermitted()
        onPauseOrDispose { }
    }
    val locationPermission = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { granted ->
        locationGranted = granted.values.any { it }
        if (locationGranted) dispatch.invoke(SetLocationTagging(true))
    }
    // Rawr 17U fork: the LOFIC lens's "JPEG saved" notification.
    val notificationPermission = rememberLauncherForActivityResult(ActivityResultContracts.RequestPermission()) { }
    val lenses = state.values.effectiveLensProfiles(LocalLensHardware.current.deviceDefaults)
    val enabledLenses = lenses.filter { it.enabled }
    SettingsPageContainer {
        SettingsGroup {
            SettingsRow(
                title = "Lens",
                value = enabledLenses.joinToString(" · ") { it.name }.ifEmpty { null },
                testTag = SettingsTestTags.row("Capture", "lens"),
                onClick = { dispatch.invoke(OpenSection(SettingsSection.Lens)) }
            )
            SettingDivider()
            ToggleSubmenuRow(
                title = "Multiframe",
                checked = state.values.experimentalMultiframeEnabled,
                value =
                    if (state.values.experimentalMultiframeEnabled) {
                        "${tr(state.values.activeMultiframeTuning.mergeAlgorithm.label)} · ${state.values.activeMultiframeTuning.maxFrames} ${tr("frames")}"
                    } else {
                        "Off"
                    },
                testTag = SettingsTestTags.row("Capture", "multiframe"),
                onOpen = { dispatch.invoke(OpenSection(SettingsSection.Multiframe)) },
                onCheckedChange = { dispatch.invoke(SetExperimentalMultiframeEnabled(it)) }
            )
            SettingDivider()
            SettingsRow(
                title = "Auto Exposure",
                value = if (state.values.rawrAe.enabled) "Rawr" else "Device",
                testTag = SettingsTestTags.row("Capture", "exposure"),
                onClick = { dispatch.invoke(OpenSection(SettingsSection.Exposure)) }
            )
            SettingDivider()
            SettingsSwitchRow(
                title = "OIS",
                supportingText = "The lens's optical stabilisation, for steadier photos by hand.",
                checked = state.values.oisEnabledPreference,
                enabled = state.capabilities.oisSupported
            ) { dispatch.invoke(SetOisPreference(it)) }
            SettingDivider()
            // Rawr 17U fork: the system's camera sounds (asked for by @iG0Lka_ru in the Telegram group).
            // The system's word on the sound, shown so it is clear why the click can play with the switch off.
            val systemAsksForSound = androidx.compose.runtime.remember { com.rawr.camera.integration.CameraSounds.requiredBySystem() }
            SettingsSwitchRow(
                title = "Shutter Sound",
                checked = state.values.shutterSound,
                supportingText = when {
                    !systemAsksForSound -> "This phone's system does not ask for the shutter sound: this switch decides."
                    state.values.shutterSoundFollowSystem ->
                        "This phone's system asks for the shutter sound, so it plays even with this off. Turn off Follow System Shutter Rule to let this switch decide."
                    else -> "This phone's system asks for the shutter sound, but Follow System Shutter Rule is off: this switch decides."
                },
                testTag = SettingsTestTags.row("Capture", "shutter_sound")
            ) { dispatch.invoke(SetShutterSound(it)) }
            if (systemAsksForSound) {
                SettingDivider()
                SettingsSwitchRow(
                    title = "Follow System Shutter Rule",
                    checked = state.values.shutterSoundFollowSystem,
                    supportingText = "On: where the system asks for it (some regions require the sound), the click plays even when Shutter Sound is off. Off: Shutter Sound alone decides.",
                    testTag = SettingsTestTags.row("Capture", "shutter_sound_follow_system")
                ) { dispatch.invoke(SetShutterSoundFollowSystem(it)) }
            }
            SettingDivider()
            // Rawr 17U fork: the LOFIC camera (both LOFIC exposures of the main camera as RAW, merged into a float
            // DNG), from Anton Tretiakov's X17U LOFIC RAW specification; needs his root module. Xiaomi 17 Ultra only.
            if (android.os.Build.DEVICE == "nezha") {
                SettingsRow(
                    title = "LOFIC Camera",
                    supportingText = "A separate camera screen that merges the two LOFIC exposures of the 1x into one DNG, for scenes with very bright and very dark parts. Needs Anton Tretiakov's root module.",
                    value = "Needs the X17U LOFIC RAW module",
                    testTag = SettingsTestTags.row("Capture", "lofic_camera"),
                    onClick = {
                        context.startActivity(android.content.Intent(context, com.rawr.camera.lofic.LoficActivity::class.java))
                    }
                )
                SettingDivider()
                // Rawr 17U fork: the multi-lens camera (test): 0.6x, 1x and 3.2x at once, one DNG from each per press.
                SettingsRow(
                    title = "Multi-lens Camera (test)",
                    supportingText = "Each press takes one DNG from each of the three cameras. Made for fun: a normal photo has better quality.",
                    value = "0.6x, 1x and 3.2x at once, one DNG each",
                    testTag = SettingsTestTags.row("Capture", "multi_camera"),
                    onClick = {
                        context.startActivity(android.content.Intent(context, com.rawr.camera.multi.MultiLensActivity::class.java))
                    }
                )
                SettingDivider()
                // Rawr 17U fork: how a lens switch runs (LensSwitchSettings).
                androidx.compose.runtime.LaunchedEffect(Unit) { com.rawr.camera.settings.model.LensSwitchSettings.load(context) }
                val lensSwitch by com.rawr.camera.settings.model.LensSwitchSettings.mode.collectAsState()
                DropdownChoiceRow(
                    title = "Lens switch",
                    selected = lensSwitch,
                    values = com.rawr.camera.settings.model.LensSwitchSettings.Mode.entries,
                    label = { it.label },
                    supportingText = lensSwitch.detail,
                    testTag = SettingsTestTags.row("Capture", "lens_switch")
                ) { com.rawr.camera.settings.model.LensSwitchSettings.set(it) }
                SettingDivider()
                // Rawr 17U fork: dual-lens probe (test), for seamless lens changes while recording. Debug builds only
                // (audit 9: a several-minute multi-camera stress test).
                if (com.rawr.camera.BuildConfig.DEBUG) {
                    SettingsRow(
                        title = "Dual-lens probe (test)",
                        value = "Camera 0 power test (unplugged, ~7 min); saves a report to Download/RAWR",
                        testTag = SettingsTestTags.row("Capture", "dual_lens_probe"),
                        onClick = {
                            context.startActivity(android.content.Intent(context, com.rawr.camera.multi.DualLensProbeActivity::class.java))
                        }
                    )
                    SettingDivider()
                }
                // The "1x LOFIC" lens in the lens bar (viewfinder and photos from the LOFIC Long/Short pair).
                SettingsSwitchRow(
                    title = "LOFIC Lens (1x LOFIC)",
                    supportingText = "Adds the 1x LOFIC lens to the lens bar, whose photos hold very bright and very dark parts. The JPEG arrives a little later, with a notification. Needs Anton Tretiakov's root module.",
                    checked = com.rawr.camera.lofic.LoficLensSwitch.enabled,
                    testTag = SettingsTestTags.row("Capture", "lofic_lens")
                ) {
                    com.rawr.camera.lofic.LoficLensSwitch.set(context, it)
                    // Its JPEGs arrive later with a "JPEG saved" notification: ask for notifications now (Android 13+).
                    if (it && android.os.Build.VERSION.SDK_INT >= 33 &&
                        context.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
                    ) notificationPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
                }
                SettingDivider()
                // Rawr 17U fork: the lenses the Q lenses replaced, for comparison tests (off by default).
                SettingsSwitchRow(
                    title = "Comparison Lenses (test)",
                    supportingText = "Adds the lenses that the Q lenses replaced, for side-by-side tests.",
                    value = "1x 50>25, Tele 200>50 and 200>25",
                    checked = com.rawr.camera.model.ComparisonLensSwitch.enabled,
                    testTag = SettingsTestTags.row("Capture", "comparison_lenses")
                ) { com.rawr.camera.model.ComparisonLensSwitch.set(context, it) }
                SettingDivider()
                // Rawr 17U fork (Anton, Dec 6): float LOFIC DNGs (the default) or Ed's 16-bit integers.
                androidx.compose.runtime.LaunchedEffect(Unit) { com.rawr.camera.lofic.LoficDngFormat.load(context) }
                SettingsSwitchRow(
                    title = "LOFIC DNG as 16-bit float",
                    checked = com.rawr.camera.lofic.LoficDngFormat.float,
                    supportingText = "On: 16-bit float with a whole-number black level, the merge's full range (Anton's request: " +
                        "no banding in the darkest parts). Off: 16-bit integers, black 1024 (Ed's layout).",
                    testTag = SettingsTestTags.row("Capture", "lofic_dng_float")
                ) { com.rawr.camera.lofic.LoficDngFormat.set(context, it) }
                SettingDivider()
                // Anton's own LOFIC RAW app (comes with the module); the module's post when it is not installed.
                SettingsRow(
                    title = "LOFIC RAW app",
                    value = if (com.rawr.camera.lofic.LoficModule.appInstalled(context)) "Open Anton Tretiakov's app"
                    else "Not installed - get it with the X17U LOFIC RAW module",
                    testTag = SettingsTestTags.row("Capture", "lofic_raw_app"),
                    onClick = { com.rawr.camera.lofic.LoficModule.openApp(context) }
                )
                SettingDivider()
            }
            // Rawr 17U fork (asked for by iG0Lka): one tap between ISO priority and shutter priority, each with its value.
            val priorityStyle = com.rawr.camera.model.PriorityToggleStyle.fromId(state.values.priorityToggleStyle)
            val presets = com.rawr.camera.model.PriorityTogglePresets
            // Rawr 17U fork (Dec 19): picked from its list, not stepped.
            DropdownChoiceRow(
                title = "S/I Toggle",
                selected = priorityStyle,
                values = com.rawr.camera.model.PriorityToggleStyle.entries,
                label = { it.label },
                // The note and the text are translated apart (the row translates the whole only when it is one text).
                supportingText = (if (priorityStyle != com.rawr.camera.model.PriorityToggleStyle.OFF &&
                    !state.values.rawrAe.enabled) tr("Shows only where the camera has S/I priority itself (else: Auto Exposure Rawr).") + " " else "") +
                    tr("One tap switches between ISO priority (static scenes) and shutter priority (motion), each " +
                    "with the value below. Top bar: a button next to the timer (long press: back to Auto). Exposure cell: " +
                    "an S or I tab on the fixed cell. Photo mode only. On phones whose camera has no shutter or ISO " +
                    "priority of its own (the 14 Ultra) it needs Auto Exposure: Rawr."),
                testTag = SettingsTestTags.row("Capture", "priority_toggle_style"),
                onSelect = { dispatch.invoke(SetPriorityToggleStyle(it.id)) }
            )
            if (priorityStyle != com.rawr.camera.model.PriorityToggleStyle.OFF) {
                SettingDivider()
                // Rawr 17U fork: third-stop values from a menu (iG0Lka asked for 1/320).
                DropdownChoiceRow(
                    title = "ISO Priority Value",
                    selected = presets.isoValues.minBy { kotlin.math.abs(kotlin.math.ln(it.toDouble() / state.values.priorityToggleIso.coerceAtLeast(1))) },
                    values = presets.isoValues,
                    label = { presets.isoLabel(it) },
                    testTag = SettingsTestTags.row("Capture", "priority_toggle_iso")
                ) { dispatch.invoke(SetPriorityToggleIso(it)) }
                SettingDivider()
                DropdownChoiceRow(
                    title = "Shutter Priority Value",
                    selected = presets.shutterValuesNs.minBy {
                        kotlin.math.abs(kotlin.math.ln(it.toDouble() / state.values.priorityToggleShutterNs.coerceAtLeast(1L)))
                    },
                    values = presets.shutterValuesNs,
                    label = { presets.shutterLabel(it) },
                    testTag = SettingsTestTags.row("Capture", "priority_toggle_shutter")
                ) { dispatch.invoke(SetPriorityToggleShutter(it)) }
            }
            SettingDivider()
            SettingsSwitchRow(
                title = "Face Detection",
                checked = state.values.faceDetectionEnabled,
                supportingText = "Draws boxes on faces and steers the focus to the face or the eye. Off, the camera's own autofocus is all that is left. Applies to every lens.",  // help text from this fork; the setting is Ed's #239
                testTag = SettingsTestTags.row("Capture", "face_detection")
            ) { dispatch.invoke(SetFaceDetectionEnabled(it)) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Location Tagging",
                supportingText = "Writes where the photo was taken, and the direction the lens points to, into the photo.",
                checked = state.values.locationTagging && locationGranted,
                testTag = SettingsTestTags.row("Capture", "location_tagging")
            ) { enabled ->
                locationGranted = locationPermitted()
                if (!enabled || locationGranted) {
                    dispatch.invoke(SetLocationTagging(enabled))
                } else {
                    locationPermission.launch(arrayOf(Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION))
                }
            }
        }
    }
}

@Composable
internal fun OisSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    SettingsPageContainer {
        SettingsGroup {
            SettingsSwitchRow(
                title = "OIS",
                supportingText = "The lens's optical stabilisation, for steadier photos by hand.",
                checked = state.values.oisEnabledPreference
            ) { dispatch.invoke(SetOisPreference(it)) }
        }
    }
}

@Composable
internal fun ExposureSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    // Optimistic until probed so a supporting camera never flashes disabled.
    val hardware = LocalLensHardware.current
    val prioritySupported by produceState(true, hardware) { value = hardware.aePrioritySupported() }
    val boostLimited = state.values.maxPostGainId != "gain.100"
    val mainsRegion = com.rawr.camera.integration.MainsRegion.current(LocalContext.current)
    SettingsPageContainer {
        val ae = state.values.rawrAe
        val setAe: (RawrAeSettings) -> Unit = { dispatch.invoke(SetRawrAeSettings(it)) }
        SettingsGroup(
            title = "Auto Exposure",
            description =
                if (ae.enabled) {
                    "Rawr picks shutter and ISO in Auto, shutter priority and ISO priority, for photo and video."
                } else {
                    "Auto uses the camera's own exposure."
                }
        ) {
            SegmentedOptionRow(
                options = listOf("Device AE", "Rawr AE"),
                selected = if (ae.enabled) 1 else 0,
                onSelect = { setAe(ae.copy(enabled = it == 1)) }
            )
            if (ae.enabled) {
                RawrAeChoice(
                    "Metering", RawrMetering.entries, ae.metering, { it.label },
                    "Long-press the viewfinder to meter a spot. Matrix also leans toward the focus area",
                    {
                        when (it) {
                            RawrMetering.Matrix ->
                                "Whole frame, centre counts more. Darkens a little to save highlights; lets windows and very bright skies clip"
                            RawrMetering.CenterWeighted ->
                                "Average weighted to the centre. Bright areas pull it darker; no highlight protection"
                            RawrMetering.Average ->
                                "Whole-frame average. Bright areas pull it darker; no highlight protection"
                            RawrMetering.Spot -> "Meters a small spot where you tap to focus (in A). Drag the AE circle to meter elsewhere"
                            RawrMetering.Highlight -> "Keeps the brightest areas just below white; the rest may go dark"
                        }
                    }
                ) { setAe(ae.copy(metering = it)) }
                RawrAeChoice(
                    "Night Look", RawrNightLook.entries, ae.nightLook, { it.label }, null,
                    {
                        when (it) {
                            RawrNightLook.Natural -> "Dim scenes stay dark, like they look"
                            RawrNightLook.Bright -> "Dim scenes only slightly darker than day"
                            RawrNightLook.Off -> "Every scene at day brightness"
                        }
                    }
                ) { setAe(ae.copy(nightLook = it)) }
                SettingDivider()
                StandaloneNumericSliderRow(
                    identity = "rawr_ae_slowest_shutter",
                    label = "Slowest Shutter",
                    supportingText = "In dim light the shutter never goes slower than this; ISO makes up the rest. " +
                        "Auto is 1/15 s for photo and the frame time for video",
                    minimum = 0f,
                    maximum = RawrShutterLimit.MAX_POSITION.toFloat(),
                    step = 1f,
                    decimals = 0,
                    value = RawrShutterLimit.positionOf(ae.maxShutterNs).toFloat(),
                    defaultValue = 0f,
                    valueFormatter = { RawrShutterLimit.label(it.roundToInt()) },
                    textEntry = SliderTextEntry(
                        prefix = "1/", hint = "Whole number, 5 to 125. Empty or 0 is Auto",
                        toText = { position -> RawrShutterLimit.denominatorAt(position.roundToInt()).takeIf { position >= 1f }?.toString().orEmpty() },
                        parse = { text ->
                            val t = text.trim()
                            if (t.isEmpty() || t == "0") 0f
                            else t.toIntOrNull()?.let(RawrShutterLimit::positionOfDenominator)?.toFloat()
                        }
                    )
                ) { setAe(ae.copy(maxShutterNs = RawrShutterLimit.nsAt(it.roundToInt()))) }
                RawrAeChoice(
                    "Shutter / ISO Balance", RawrBalance.entries, ae.balance, { it.label },
                    "Shifts the shutter by whole stops and ISO makes up the difference, so brightness stays the same. " +
                        "No effect in bright light",
                    {
                        when (it) {
                            RawrBalance.LowIso -> "Shutter 1 stop slower, half the ISO: cleaner, more blur"
                            RawrBalance.Balanced -> "Shutter and ISO as the light needs"
                            RawrBalance.Faster -> "Shutter 1 stop faster, double the ISO"
                            RawrBalance.Fastest -> "Shutter 2 stops faster, four times the ISO"
                        }
                    }
                ) { setAe(ae.copy(balance = it)) }
                RawrAeChoice(
                    "Digital Gain",
                    RawrDigitalGain.entries,
                    ae.digitalGain,
                    { it.label },
                    "Brightening past the sensor's highest real ISO, applied after RAW; DNGs carry it as BaselineExposure. " +
                        "Maximum has no limit and gets noisy in the dark"
                ) { setAe(ae.copy(digitalGain = it)) }
                RawrAeChoice("Adaptation Speed", RawrAeSpeed.entries, ae.speed, { it.label }, null) {
                    setAe(ae.copy(speed = it))
                }
            }
            if (!ae.enabled) {
                // The camera's own AE ceiling; rawr AE uses Longest Shutter instead.
                SettingDivider()
                SelectorDropdownRow(state, ChoiceSelectorKind.AutoMinFps, dispatch)
            }
            SettingDivider()
            DropdownChoiceRow(
                title = "Anti-flicker",
                selected = state.values.antiFlicker,
                values = AntiFlicker.entries,
                // With rawr AE, Auto uses the mains frequency of where the phone is (its own detection is off).
                label = { value ->
                    val hz = if (value == AntiFlicker.Auto && ae.enabled) mainsHzForRegion(mainsRegion) else null
                    if (hz != null) "${value.label} ($hz Hz)" else value.label
                },
                supportingText = "Keeps shutter speeds in step with mains lighting so it doesn't band. " +
                    "Applies to both auto exposures; no effect in Manual. Auto follows the phone's flicker " +
                    "sensor when it has one; otherwise, with rawr AE, it assumes the mains frequency of the " +
                    "country the phone is in. Pick 50 or 60 Hz if that is wrong."
            ) { dispatch.invoke(SetAntiFlicker(it)) }
        }
        // Device AE only: rawr AE has its own Digital Gain and runs S/I itself.
        if (!ae.enabled) {
            SettingsGroup(
                title = "Brightness Boost",
                description = "Digital gain the camera adds in low light, applied evenly to the whole image."
            ) {
                SelectorDropdownRow(state, ChoiceSelectorKind.MaxPostGain, dispatch)
                if (boostLimited) {
                    SettingDivider()
                    DropdownChoiceRow(
                        title = "Above the Limit",
                        selected = state.values.highlightProtection,
                        values = HighlightProtection.entries,
                        label = { it.label },
                        optionText = { it.kneeSummary }
                    ) { dispatch.invoke(SetHighlightProtection(it)) }
                }
            }
            SettingsGroup(
                description =
                    if (prioritySupported) {
                        "Locking shutter or ISO enters full Manual instead of shutter/ISO priority, " +
                            "even when the camera supports priority modes."
                    } else {
                        "This camera has no shutter/ISO priority; locking shutter or ISO always enters full Manual."
                    }
            ) {
                SettingsSwitchRow(
                    title = "Full Manual Instead of Priority",
                    checked = state.values.aePriorityDisabled || !prioritySupported,
                    enabled = prioritySupported
                ) { dispatch.invoke(SetAePriorityDisabled(it)) }
            }
        }
    }
}

@Composable
internal fun JpegSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    val tone = state.values.imageTone
    SettingsPageContainer {
        SettingsGroup {
            NumericSliderRow(ImageToneSpecs.jpegQuality, tone.jpegQuality) {
                dispatch.invoke(SetNumericValue(ImageToneNumericParameter.JpegQuality, it))
            }
            SettingDivider()
            SelectorDropdownRow(state, ChoiceSelectorKind.JpegChromaSubsampling, dispatch)
            SettingDivider()
            SelectorDropdownRow(state, ChoiceSelectorKind.OutputColorSpace, dispatch, title = "Color Space")
            SettingDivider()
            SettingsSwitchRow(
                title = "Ultra HDR",
                supportingText = "Adds a brightness map to the JPEG: HDR screens show its highlights brighter, other screens show the normal picture.",
                checked = state.values.ultraHdrEnabled,
                onCheckedChange = { dispatch.invoke(SetUltraHdrEnabled(it)) }
            )
        }
        // Rawr 17U fork: photo frames (frame/PhotoFrame.kt); the row opens the Frames screen.
        SettingsGroup {
            val frameContext = androidx.compose.ui.platform.LocalContext.current
            val frameRevision = com.rawr.camera.frame.FrameStore.revision.intValue
            val frame = androidx.compose.runtime.remember(frameRevision) { com.rawr.camera.frame.FrameStore.load(frameContext) }
            SettingsRow(
                title = "Photo frame",
                supportingText = "A frame drawn around the finished photo: designs, logo and your own text.",
                value = if (frame.enabled) frame.style.label else "Off",
                onClick = { frameContext.startActivity(com.rawr.camera.frame.FrameActivity.openIntent(frameContext)) }
            )
        }
    }
}

@Composable
internal fun DngSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    SettingsPageContainer {
        SettingsGroup(
            description = "Lossless writes compressed DNGs at roughly half the size. Uncompressed keeps the legacy byte layout."
        ) {
            SelectorDropdownRow(state, ChoiceSelectorKind.DngCompression, dispatch, title = "Compression")
        }
    }
}

@Composable
private fun <T> RawrAeChoice(
    title: String,
    values: List<T>,
    selected: T,
    label: (T) -> String,
    summary: String?,
    optionText: ((T) -> String?)? = null,
    onSelected: (T) -> Unit
) {
    SettingDivider()
    DropdownChoiceRow(
        title = title,
        selected = selected,
        values = values,
        label = label,
        supportingText = summary,
        optionText = optionText,
        onSelect = onSelected
    )
}
