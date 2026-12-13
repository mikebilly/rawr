package com.rawr.camera.ui

import androidx.compose.runtime.Composable
import androidx.compose.runtime.State
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.staticCompositionLocalOf
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.ExposureAppliedState
import com.rawr.camera.model.WhiteBalanceMode

/** The applied exposure and lens position the camera last reported. */
internal data class LiveReadouts(
    val exposureApplied: ExposureAppliedState,
    val focusDiopters: Float?,
    val whiteBalanceTemperatureK: Int,
    val whiteBalanceTint: Int
)

internal fun CaptureUiState.liveReadouts() = LiveReadouts(exposureApplied, focus.appliedFocusDiopters, whiteBalanceTemperatureK, whiteBalanceTint)

/**
 * The camera's applied exposure and lens position change with every capture result under auto exposure and focus.
 * They are handed to the few controls that show them through this holder instead of through [CaptureUiState], so a
 * tick recomposes those controls and not the whole screen. Null (previews, tests) means the state carries them.
 */
internal val LocalLiveReadouts = staticCompositionLocalOf<State<LiveReadouts>?> { null }

/** [this] with the live applied exposure and lens position merged in; reads the holder, so call it in the leaf. */
@Composable
internal fun CaptureUiState.withLiveReadouts(): CaptureUiState = mergedWith(LocalLiveReadouts.current?.value)

/** [this] with [live] merged in; [this] itself when there are none. */
internal fun CaptureUiState.mergedWith(live: LiveReadouts?): CaptureUiState {
    if (live == null) return this
    // Manual white balance is the user's own value, which the state keeps; only the auto estimate is live.
    val auto = whiteBalanceMode == WhiteBalanceMode.Auto
    return copy(
        exposureApplied = live.exposureApplied,
        focus = focus.copy(appliedFocusDiopters = live.focusDiopters),
        whiteBalanceTemperatureK = if (auto) live.whiteBalanceTemperatureK else whiteBalanceTemperatureK,
        whiteBalanceTint = if (auto) live.whiteBalanceTint else whiteBalanceTint
    )
}

/**
 * The live version of [state], read on demand: a function that merges the current readouts when called, without the
 * caller reading them in composition. A control that shows them calls it from a leaf (the value text), from the
 * semantics block, or from a gesture, so a tick re-runs only those and not the whole control.
 */
@Composable
internal fun rememberLiveState(state: CaptureUiState): () -> CaptureUiState {
    val holder = LocalLiveReadouts.current
    val latest = rememberUpdatedState(state)
    return remember(holder) { { latest.value.mergedWith(holder?.value) } }
}

/** What the screen state holds in place of the live readouts: constant, so a tick leaves it equal. */
internal fun CaptureUiState.withoutLiveReadouts(): CaptureUiState {
    val auto = whiteBalanceMode == WhiteBalanceMode.Auto
    return copy(
        exposureApplied = ExposureAppliedState.pending(),
        focus = focus.copy(appliedFocusDiopters = null),
        whiteBalanceTemperatureK = if (auto) WhiteBalanceMode.TEMP_DEFAULT_K else whiteBalanceTemperatureK,
        whiteBalanceTint = if (auto) 0 else whiteBalanceTint,
        autoWhiteBalanceTemperatureK = null,
        autoWhiteBalanceTint = null
    )
}

/**
 * A stable function that calls the latest [f]: handed down as a lambda it never changes, and reading it inside a leaf
 * reads the state behind it, so the leaf recomposes when [f] is replaced and also when what [f] reads changes.
 */
@Composable
internal fun <T> rememberLatest(f: () -> T): () -> T {
    val latest = rememberUpdatedState(f)
    return remember { { latest.value() } }
}
