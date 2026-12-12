package com.rawr.camera.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.foundation.layout.padding as androidxPadding

/** Recording metrics in the same fixed-height, labeled format as the EV monitor. */
@Composable
internal fun VideoTimingMonitor(
    state: VideoControlState,
    /** Rawr 17U fork, U6: on the picture (held sideways, 16:9) it is a small rounded box, not a full-width row. */
    modifier: Modifier = Modifier.fillMaxWidth(),
    shape: androidx.compose.ui.graphics.Shape = androidx.compose.ui.graphics.RectangleShape,
    compactLine: Boolean = false
) {
    val timing = state.timing
    Row(
        modifier
            .testTag(CaptureTestTags.VIDEO_TIMING_MONITOR)
            .background(CaptureColors.Surface, shape)
            .androidxPadding(horizontal = if (shape == androidx.compose.ui.graphics.RectangleShape) 0.dp else 10.dp)
            .height(if (LocalMonitorTwoRows.current && !compactLine) CaptureDimens.MonitorHeight * 2 - 6.dp else CaptureDimens.MonitorHeight),
        horizontalArrangement = Arrangement.spacedBy(4.dp, Alignment.CenterHorizontally),
        verticalAlignment = Alignment.CenterVertically
    ) {
        // Rawr 17U fork, U6 Open Gate panel (option B): the sound meter and the time left are by the record button,
        // so this line keeps only FPS, DROP and TEMP.
        if (compactLine) {
            val figures = rememberRecordingFigures()
            MonitorMetric("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}")
            MonitorMetric("DROP", timing?.dropped?.toString() ?: "0",
                valueColor = if (timing != null && timing.dropped > 0) CaptureColors.Danger else Color.White)
            StabMetric()
            MonitorMetric("TEMP", figures.batteryC?.let { "%.0f °C".format(java.util.Locale.ROOT, it) } ?: "—")
            return@Row
        }
        AudioMeter(state.audio, recording = state.recording)
        // Rawr 17U fork, capture screen U4: with the values under the picture the line holds what a recording needs
        // (sound, real fps, drops, storage left, heat), not the encoder's figures.
        if (ValuesBelowPicture.enabled && LocalMonitorTwoRows.current) {
            // U6, the narrow panel beside the picture: two lines.
            val figures = rememberRecordingFigures()
            androidx.compose.foundation.layout.Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) {
                    MonitorMetric("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}")
                    MonitorMetric("DROP", timing?.dropped?.toString() ?: "0",
                        valueColor = if (timing != null && timing.dropped > 0) CaptureColors.Danger else Color.White)
                    StabMetric()
                }
                Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) {
                    MonitorMetric("FREE", figures.freeGb?.let { "%.0f GB".format(java.util.Locale.ROOT, it) } ?: "—")
                    MonitorMetric("TEMP", figures.batteryC?.let { "%.0f °C".format(java.util.Locale.ROOT, it) } ?: "—")
                }
            }
            return@Row
        }
        if (ValuesBelowPicture.enabled) {
            val figures = rememberRecordingFigures()
            MonitorMetric("FPS", (timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}").padEnd(5))
            MonitorMetric("DROP", (timing?.dropped?.toString() ?: "0").padEnd(3),
                valueColor = if (timing != null && timing.dropped > 0) CaptureColors.Danger else Color.White)
            StabMetric()
            MonitorMetric("FREE", figures.freeGb?.let { "%.0f GB".format(java.util.Locale.ROOT, it) } ?: "—")
            MonitorMetric("TEMP", figures.batteryC?.let { "%.0f °C".format(java.util.Locale.ROOT, it) } ?: "—",
                valueColor = if ((figures.batteryC ?: 0f) >= 42f) CaptureColors.Danger else Color.White)
            return@Row
        }
        // Mono values padded to a fixed width: the row is centred, so a value growing or
        // shrinking by a digit every second would otherwise shift the whole bar sideways.
        MonitorMetric("FPS", (timing?.let { "${state.fps}/${"%.1f".format(it.actualFps)}" } ?: "${state.fps}/—").padEnd(7))
        MonitorMetric("DROP", (timing?.let { t -> t.dropReason?.let { "${t.dropped}·$it" } ?: "${t.dropped}" } ?: "—").padEnd(7),
            valueColor = if (timing != null && timing.dropped > 0) CaptureColors.Danger else Color.White)
        // While recording only the essentials update (17U): fewer redraws of the bar.
        if (state.recording) return@Row
        MonitorMetric("SHORT", (timing?.shortfall?.toString() ?: "—").padEnd(3))
        // Average/recent peak: a drop comes from one slow frame, which the average hides.
        MonitorMetric("GPU", (timing?.let { "%.0f/%.0fms".format(it.gpuMs, it.gpuPeakMs) } ?: "—").padEnd(9))
        MonitorMetric("LAT", (timing?.let { "%.0f/%.0fms".format(it.encoderMs, it.encoderPeakMs) } ?: "—").padEnd(9))
        // What the encoder produced, which can differ from the requested interval and B-frames.
        MonitorMetric("GOP", (timing?.gopSummary ?: "—").padEnd(7))
    }
}


/** Rawr 17U fork, U4: storage left for recordings and the battery's temperature, read every few seconds. */
internal class RecordingFigures(val freeGb: Float?, val batteryC: Float?)

@Composable
internal fun rememberRecordingFigures(): RecordingFigures {
    val context = androidx.compose.ui.platform.LocalContext.current
    var figures by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(RecordingFigures(null, null)) }
    androidx.compose.runtime.LaunchedEffect(Unit) {
        while (true) {
            figures = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
                val free = runCatching {
                    android.os.StatFs(android.os.Environment.getExternalStorageDirectory().path).availableBytes / 1e9f
                }.getOrNull()
                val temp = runCatching {
                    context.registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED))
                        ?.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE)
                        ?.takeIf { it != Int.MIN_VALUE }?.let { it / 10f }
                }.getOrNull()
                RecordingFigures(free, temp)
            }
            kotlinx.coroutines.delay(3000)
        }
    }
    return figures
}

/**
 * Rawr 17U fork, capture screen U4: while recording (values under the picture) the top row gives way to the time code
 * and the recording's figures; its buttons cannot change mid-take anyway.
 */
@Composable
internal fun RecordingTopBar(
    state: VideoControlState,
    modifier: Modifier = Modifier,
    background: Color = CaptureColors.Surface,
    shape: androidx.compose.ui.graphics.Shape = androidx.compose.ui.graphics.RectangleShape
) {
    val timing = state.timing
    val figures = rememberRecordingFigures()
    Row(
        modifier.fillMaxWidth().height(CaptureDimens.TopBarHeight).background(background, shape)
            .androidxPadding(horizontal = 12.dp),
        horizontalArrangement = Arrangement.spacedBy(10.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        androidx.compose.foundation.layout.Box(
            Modifier.background(CaptureColors.Danger, androidx.compose.foundation.shape.RoundedCornerShape(8.dp))
                .androidxPadding(horizontal = 10.dp, vertical = 4.dp)
        ) {
            androidx.compose.material3.Text(
                state.status,
                color = Color.White,
                fontFamily = CaptureMono,
                fontWeight = androidx.compose.ui.text.font.FontWeight.Bold,
                fontSize = 15.sp,
                maxLines = 1
            )
        }
        AudioMeter(state.audio, recording = true)
        MonitorMetric("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}")
        MonitorMetric("DROP", timing?.dropped?.toString() ?: "0",
            valueColor = if (timing != null && timing.dropped > 0) CaptureColors.Danger else Color.White)
        MonitorMetric("FREE", figures.freeGb?.let { "%.0f GB".format(java.util.Locale.ROOT, it) } ?: "—")
    }
}

/** Rawr 17U fork, U6: the recording's time code on its own (held sideways, in the panel beside the picture). */
@androidx.compose.runtime.Composable
internal fun RecordingTimeChip(state: VideoControlState, modifier: Modifier = Modifier) {
    androidx.compose.foundation.layout.Box(
        modifier.background(CaptureColors.Danger, androidx.compose.foundation.shape.RoundedCornerShape(8.dp))
            .androidxPadding(horizontal = 10.dp, vertical = 4.dp)
    ) {
        androidx.compose.material3.Text(
            state.status,
            color = Color.White,
            fontFamily = CaptureMono,
            fontWeight = androidx.compose.ui.text.font.FontWeight.Bold,
            fontSize = 15.sp,
            maxLines = 1
        )
    }
}

/**
 * Rawr 17U fork: what steadies the picture right now - GYRO (the gyro stabilisation is applied to the recording),
 * OIS (the lens OIS) or OFF (neither). Asked for by Internet Explorer on Telegram.
 */
@Composable
private fun StabMetric() {
    val applied by com.rawr.camera.video.StabilizerState.applied.collectAsState()
    val ois by com.rawr.camera.video.StabilizerState.ois.collectAsState()
    MonitorMetric("STAB", if (applied) "GYRO" else if (ois) "OIS" else "OFF")
}
