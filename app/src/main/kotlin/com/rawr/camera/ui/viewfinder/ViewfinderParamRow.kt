package com.rawr.camera.ui.viewfinder

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import com.rawr.camera.ui.icons.outlined.Iso
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.platform.testTag
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.ExposureParameter
import com.rawr.camera.ui.CaptureDimens
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.controls.RulerPanel
import com.rawr.camera.ui.controls.Shutter

/** The scrubbable ISO · SS · EV · WB · AF row over the viewfinder bottom. */
@Composable
internal fun ViewfinderParamRow(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier,
    onScrub: ((RulerPanel) -> Unit)? = null,
    height: Dp = CaptureDimens.ParamRowHeight
) {
    val weights = CaptureDimens.ParamColumnWeights
    val selectExposure: () -> Unit = { onScrub?.invoke(RulerPanel.Exposure) }
    Row(
        modifier
            .fillMaxWidth()
            .height(height)
            .padding(horizontal = CaptureDimens.ParamRowEdgeInset)
            .testTag(CaptureTestTags.PARAM_ROW),
        horizontalArrangement = Arrangement.spacedBy(CaptureDimens.ControlGap)
    ) {
        ParamExposureButton(ExposureParameter.Iso, state, dispatch, Modifier.weight(weights[0]).fillMaxHeight(), selectExposure)
        ParamExposureButton(ExposureParameter.Shutter, state, dispatch, Modifier.weight(weights[1]).fillMaxHeight(), selectExposure)
        ParamExposureButton(ExposureParameter.Ev, state, dispatch, Modifier.weight(weights[2]).fillMaxHeight(), selectExposure)
        ParamWbButton(state, dispatch, Modifier.weight(weights[3]).fillMaxHeight()) { onScrub?.invoke(RulerPanel.WhiteBalance) }
        ParamFocusButton(state, dispatch, Modifier.weight(weights[4]).fillMaxHeight())
    }
}
