package com.rawr.camera.architecture

import com.rawr.camera.model.HighlightQuickMode
import com.rawr.camera.settings.model.CaptureSharpeningLevel
import com.rawr.camera.settings.model.RawrMaxShutter
import com.rawr.camera.settings.model.AutoKeyExposure
import com.rawr.camera.settings.model.AntiFlicker
import com.rawr.camera.settings.model.HighlightProtection
import com.rawr.camera.settings.model.RawrAeSettings
import com.rawr.camera.settings.model.RawrMetering

/**
 * Typed commands for the compact viewfinder rail. Highlight events edit the
 * photo or video set, whichever the current capture mode renders with.
 */
sealed interface CaptureQuickEvent {
    data class SelectDcp(val lensId: String, val file: String?) : CaptureQuickEvent
    data class PreferLensVariant(val lensId: String) : CaptureQuickEvent
    /** The user rearranged the capture-screen slots or drawers. */
    data class SetArrangement(val arrangement: com.rawr.camera.model.ControlArrangement) : CaptureQuickEvent
    data class SetLevelMeter(val enabled: Boolean) : CaptureQuickEvent
    data object ToggleRawrAe : CaptureQuickEvent
    data class SetMetering(val metering: RawrMetering) : CaptureQuickEvent
    /** Any rawr AE setting; the drawer sends the whole value with one field changed. */
    data class SetRawrAe(val value: RawrAeSettings) : CaptureQuickEvent
    data class SetAntiFlicker(val value: AntiFlicker) : CaptureQuickEvent
    /** Device AE: lowest frame rate, as an autoMinFpsChoices id. */
    data class SetAutoMinFps(val id: String) : CaptureQuickEvent
    /** Device AE: brightness boost limit, as a maxPostGainChoices id. */
    data class SetMaxPostGain(val id: String) : CaptureQuickEvent
    data class SetHighlightProtection(val value: HighlightProtection) : CaptureQuickEvent
    data class SetAePriorityDisabled(val disabled: Boolean) : CaptureQuickEvent
    data class SetHighlightMode(val mode: HighlightQuickMode) : CaptureQuickEvent
    data class SetHighlightThreshold(val value: Float) : CaptureQuickEvent
    data class SetHighlightCompression(val value: Float) : CaptureQuickEvent
    /** Frames for the lens in use (its own multiframe tuning when it has one, else the shared one). */
    data class SetMultiframeFrames(val frames: Int) : CaptureQuickEvent
    data object ToggleOwnMultiframe : CaptureQuickEvent
    data object ToggleOwnLook : CaptureQuickEvent
    data class SetMaxShutter(val value: RawrMaxShutter) : CaptureQuickEvent
    /** Photo sharpening: off, or on at [level]. */
    data class SetSharpening(val enabled: Boolean, val level: CaptureSharpeningLevel) : CaptureQuickEvent
    /** Denoise master switch of the current capture mode. */
    data object ToggleDenoise : CaptureQuickEvent
    /** Exposure mode, ISO, shutter, EV, WB and focus back to automatic: the open camera, or every camera. */
    data class ResetCameraControls(val allCameras: Boolean) : CaptureQuickEvent
    data object UndoCameraControlsReset : CaptureQuickEvent
    data class SetVfControlVisible(val control: com.rawr.camera.settings.model.VfControl, val visible: Boolean) :
        CaptureQuickEvent
    data object ShowAllVfControls : CaptureQuickEvent
    /** Lens bar layout, edited from the eye panel so the bar itself is visible while choosing. */
    data class SetLensBarGrouping(val value: com.rawr.camera.settings.model.LensBarGrouping) :
        CaptureQuickEvent
    data class SetLensBarSize(val value: com.rawr.camera.settings.model.LensBarSize) : CaptureQuickEvent
    /** Rawr 17U fork: focus peaking sensitivity from the MONITOR tab ("peaking.low" / "peaking.normal" / "peaking.high"). */
    data class SetPeakingSensitivity(val id: String) : CaptureQuickEvent
    data class SetDynamicRange(val level: AutoKeyExposure) : CaptureQuickEvent
    /** Hold in the Look drawer: show the preview with the look at its defaults while true. */
    data class CompareLook(val active: Boolean) : CaptureQuickEvent
    /** Photo only; null turns capture sharpening off. */
    data class SetCaptureSharpening(val level: CaptureSharpeningLevel?) : CaptureQuickEvent
}
