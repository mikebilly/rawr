package com.rawr.camera.ui.controls

import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.FocusMode
import com.rawr.camera.model.WhiteBalanceMode
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureDimens
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.TileColor
import com.rawr.camera.ui.viewfinder.FocusRowControls
import com.rawr.camera.ui.viewfinder.ViewfinderParamRow

/** The ruler panel that applies now: focus and white balance rulers only stand while those are manual. */
internal fun effectiveRulers(state: CaptureUiState, selected: RulerPanel): RulerPanel = when (selected) {
    RulerPanel.Focus -> if (state.focus.mode == FocusMode.Mf) selected else RulerPanel.Exposure
    RulerPanel.WhiteBalance ->
        if (state.whiteBalanceMode == WhiteBalanceMode.ManualTempTint) selected else RulerPanel.Exposure
    RulerPanel.Exposure -> selected
}

/**
 * The exposure sliders, or the focus or white balance rulers once those are picked, in a slider-row-high line. Sits in
 * the tray or over the bottom of the viewfinder.
 */
@Composable
internal fun ExposureSliders(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    rulers: RulerPanel,
    onSelectRulers: (RulerPanel) -> Unit,
    modifier: Modifier = Modifier
) {
    Row(
        modifier.fillMaxWidth().height(CaptureDimens.ExposureControlHeight)
            .padding(start = if (rulers == RulerPanel.Exposure) 12.dp else 0.dp, end = 12.dp),
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        if (rulers != RulerPanel.Exposure) {
            Box(Modifier.width(SideColumnWidth), contentAlignment = Alignment.Center) {
                CaptureButton(
                    tag = CaptureTestTags.panelItem("exposure_rulers"),
                    description = "Return to exposure sliders",
                    modifier = Modifier.size(UtilitySize).background(TileColor, UtilityShape),
                    onClick = { onSelectRulers(RulerPanel.Exposure) }
                ) { CaptureText("EXP", orientation = state.orientation, size = 10) }
            }
        }
        Box(Modifier.weight(1f)) {
            when (rulers) {
                RulerPanel.Exposure -> ExposureArea(state, dispatch)
                RulerPanel.Focus -> MfExposureScrub(state, dispatch, Modifier.fillMaxWidth())
                RulerPanel.WhiteBalance -> Row(
                    Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(6.dp)
                ) {
                    WhiteBalanceTemperatureRail(state, dispatch, Modifier.weight(1f))
                    WhiteBalanceTintRail(state, dispatch, Modifier.weight(1f))
                }
            }
        }
    }
}

/**
 * The compact scrubbers: ISO, shutter, EV, white balance and focus as buttons you drag. Long-pressing the AF target
 * swaps them for the focus controls. They set their own values, so there is no ruler to switch to.
 */
@Composable
internal fun ScrubberRow(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier,
    height: androidx.compose.ui.unit.Dp = CaptureDimens.ExposureControlHeight
) {
    if (state.focus.selectorOpen) FocusRowControls(state, dispatch, modifier.fillMaxWidth())
    else ViewfinderParamRow(
        state, dispatch,
        // Plain taps between the buttons must not fall through to tap-to-focus.
        modifier.fillMaxWidth().pointerInput(Unit) { detectTapGestures(onTap = {}) },
        height = height
    )
}
