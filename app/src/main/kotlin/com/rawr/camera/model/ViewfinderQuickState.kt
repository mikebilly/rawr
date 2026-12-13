package com.rawr.camera.model

import com.rawr.camera.settings.model.AntiFlicker
import com.rawr.camera.settings.model.CaptureSharpeningLevel
import com.rawr.camera.settings.model.DenoiseConfig
import com.rawr.camera.settings.model.HighlightProtection
import com.rawr.camera.settings.model.RawrAeSettings
import com.rawr.camera.settings.model.RawrMaxShutter
import com.rawr.camera.settings.model.RawrMetering
import com.rawr.camera.settings.model.SettingsValues
import com.rawr.camera.settings.model.activeLensHasOwnLook
import com.rawr.camera.settings.model.activeLensHasOwnMultiframeTuning
import com.rawr.camera.settings.model.activeLensMergeFrameLimit
import com.rawr.camera.settings.model.activeMultiframeTuning

/** Highlight reconstruction as the viewfinder rail presents it: off, or one of the two methods. */
enum class HighlightQuickMode { Off, Propagation, Opposed }

/** Photo or video highlight reconstruction, whichever the current capture mode renders with. */
data class HighlightQuickState(
    val mode: HighlightQuickMode = HighlightQuickMode.Off,
    val threshold: Float = HIGHLIGHT_THRESHOLD_DEFAULT,
    val compression: Float = PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT,
    val compressionDefault: Float = PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT
)

data class DcpQuickState(
    val lensId: String,
    val profiles: List<com.rawr.camera.settings.model.LensDcp>,
    val selectedFile: String?
)

/** The camera's own auto exposure settings, as Settings > Auto Exposure edits them. */
data class DeviceAeQuickState(
    /** Lowest frame rate the camera's AE may drop to; a [com.rawr.camera.settings.model.SettingsCapabilities.autoMinFpsChoices] id. */
    val autoMinFpsId: String = "fps.12",
    /** Brightness boost limit; a [com.rawr.camera.settings.model.SettingsCapabilities.maxPostGainChoices] id. */
    val maxPostGainId: String = "gain.200",
    val highlightProtection: HighlightProtection = HighlightProtection.High,
    /** True: locking shutter or ISO enters full Manual instead of shutter/ISO priority. */
    val aePriorityDisabled: Boolean = false
) {
    /** The roll-off above the limit only exists when the boost is limited below 1x. */
    val boostLimited: Boolean get() = maxPostGainId != "gain.100"
}

/** Capture-screen projection of the settings the elements and drawers edit, and of the user's arrangement. */
data class ViewfinderQuickState(
    /** Every rawr AE setting; [RawrAeSettings.enabled] false means the camera's own AE runs. */
    val rawrAe: RawrAeSettings = RawrAeSettings(enabled = false),
    val deviceAe: DeviceAeQuickState = DeviceAeQuickState(),
    /** Applies to both auto exposures. */
    val antiFlicker: AntiFlicker = AntiFlicker.Auto,
    val highlight: HighlightQuickState = HighlightQuickState(),
    /** Photo or video lift, whichever the current capture mode renders with. */
    val dynamicRange: com.rawr.camera.settings.model.AutoKeyExposure = com.rawr.camera.settings.model.AutoKeyExposure.Off,
    /** Photo only; null is off. */
    val captureSharpening: com.rawr.camera.settings.model.CaptureSharpeningLevel? = null,
    val dcps: List<DcpQuickState> = emptyList(),
    val levelMeterEnabled: Boolean = false,
    /** Recording locks the rail like it locks the render profile. */
    val locked: Boolean = false,
    val lensVariants: Map<String, String> = emptyMap(),
    val arrangement: ControlArrangement = ControlArrangement.Default,
    // Rawr 17U fork (Classic, Studio and Minimal):
    /** Rear light sensor readout (shown only on phones that have the sensors). */
    val lightMeterEnabled: Boolean = false,
    /** The DCP shortcut by the lenses (Settings › Display); Ed's screen places a DCP element instead (#188). */
    val showDcpQuickSelect: Boolean = true,
    // Quick panel, second row (photo only): frames of the lens in use and its per-lens switches.
    val isVideo: Boolean = false,
    val lensId: String? = null,
    val multiframeEnabled: Boolean = false,
    val frames: Int = 17,
    /** Profile cap for the lens in use (0 = none). */
    val frameLimit: Int = 0,
    val ownMultiframe: Boolean = false,
    val ownLook: Boolean = false,
    /** Photo capture sharpening (photo only). */
    val sharpeningEnabled: Boolean = true,
    val sharpeningLevel: CaptureSharpeningLevel = CaptureSharpeningLevel.Low,
    /** Denoise master switch of the current capture mode. */
    val denoiseEnabled: Boolean = false,
    /** Viewfinder control groups shown, and whether the eye panel offers VF CONTROLS. */
    val showLook: Boolean = true,
    val showExposure: Boolean = true,
    val showInfoBar: Boolean = true,
    val eyeControls: Boolean = true,
    /** Lens bar layout, so the eye panel can show which option is live. */
    val lensBarGrouping: com.rawr.camera.settings.model.LensBarGrouping =
        com.rawr.camera.settings.model.LensBarGrouping.Auto,
    val lensBarSize: com.rawr.camera.settings.model.LensBarSize =
        com.rawr.camera.settings.model.LensBarSize.Normal
) {
    val rawrAeEnabled: Boolean get() = rawrAe.enabled
    val metering: RawrMetering get() = rawrAe.metering
    /** Rawr AE's slowest auto shutter, as the fork's quick rail steps it. */
    val maxShutter: RawrMaxShutter get() = RawrMaxShutter.nearest(rawrAe.maxShutterNs)
    // Rawr 17U fork: LOOK is no longer a viewfinder control (LookSheet.kt), so a saved hidden LOOK does not count.
    val anyVfControlHidden: Boolean get() = !showExposure || !showInfoBar
}

internal const val HIGHLIGHT_THRESHOLD_DEFAULT = 1f
internal const val PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT = 45f
internal const val VIDEO_HIGHLIGHT_COMPRESSION_DEFAULT = 100f

internal fun SettingsValues.toViewfinderQuickState(
    deviceDefaults: List<com.rawr.camera.settings.model.LensProfile> = emptyList()
): ViewfinderQuickState {
    val enabled = if (isVideo) videoHighlightEnabled else photoHighlightEnabled
    val method = if (isVideo) videoHighlightMethod else photoHighlightMethod
    val compressionDefault =
        if (isVideo) VIDEO_HIGHLIGHT_COMPRESSION_DEFAULT else PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT
    return ViewfinderQuickState(
        lensVariants = lensVariants,
        arrangement = controlArrangement,
        dcps = (lensProfiles ?: deviceDefaults).map { DcpQuickState(it.name, it.image.availableDcps, it.image.dcp?.file) },
        showDcpQuickSelect = showDcpQuickSelect,
        levelMeterEnabled = levelMeterEnabled,
        lightMeterEnabled = lightMeterEnabled,
        rawrAe = rawrAe,
        deviceAe = DeviceAeQuickState(autoMinFpsId, maxPostGainId, highlightProtection, aePriorityDisabled),
        antiFlicker = antiFlicker,
        dynamicRange = if (isVideo) videoAutoKeyExposure else autoKeyExposure,
        captureSharpening = photoCaptureSharpeningLevel.takeIf { photoCaptureSharpeningEnabled },
        highlight = HighlightQuickState(
            mode = when {
                !enabled -> HighlightQuickMode.Off
                method == 1 -> HighlightQuickMode.Opposed
                else -> HighlightQuickMode.Propagation
            },
            threshold = if (isVideo) videoHighlightThreshold else photoHighlightThreshold,
            compression = if (isVideo) videoHighlightCompression else photoHighlightCompression,
            compressionDefault = compressionDefault
        ),
        isVideo = isVideo,
        lensId = lastLensId,
        multiframeEnabled = experimentalMultiframeEnabled,
        frames = activeMultiframeTuning.maxFrames,
        frameLimit = activeLensMergeFrameLimit(deviceDefaults),
        ownMultiframe = activeLensHasOwnMultiframeTuning,
        ownLook = activeLensHasOwnLook,
        sharpeningEnabled = photoCaptureSharpeningEnabled,
        sharpeningLevel = photoCaptureSharpeningLevel,
        denoiseEnabled = if (isVideo) videoDenoiseEnabled else photoDenoise is DenoiseConfig.Wavelet,
        showLook = vfShowLook,
        showExposure = vfShowExposure,
        showInfoBar = vfShowInfoBar,
        eyeControls = vfEyeControls,
        lensBarGrouping = lensBarGrouping,
        lensBarSize = lensBarSize
    )
}
