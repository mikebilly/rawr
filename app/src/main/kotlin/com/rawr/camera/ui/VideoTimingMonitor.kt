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
import androidx.compose.foundation.layout.size as androidxSize
import androidx.compose.foundation.layout.width as androidxWidth

/** Recording metrics in the same fixed-height, labeled format as the EV monitor. */
@Composable
internal fun VideoTimingMonitor(
    state: VideoControlState,
    /** Rawr 17U fork, U6: on the picture (held sideways, 16:9) it is a small rounded box, not a full-width row. */
    modifier: Modifier = Modifier.fillMaxWidth(),
    shape: androidx.compose.ui.graphics.Shape = androidx.compose.ui.graphics.RectangleShape,
    compactLine: Boolean = false,
    /**
     * Rawr 17U fork: false while the recording's top bar (RecordingTopBar) shows its own meter. Two meters split the
     * microphone's peaks between them (reading the level clears it), so one of them barely moved.
     */
    showAudioMeter: Boolean = true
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
        if (showAudioMeter) AudioMeter(state.audio, recording = state.recording)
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
        if (ValuesBelowPicture.enabled && !showAudioMeter) {
            // Rawr 17U fork: while the recording's top bar shows MIC, FPS, DROP and FREE, this line holds what it
            // does not: the clip's size so far, the GPU's share of a frame's time, the app's CPU use (100% = one
            // core), the battery's power draw, stabilisation and heat.
            val figures = rememberRecordingFigures()
            RecordingBars(state, figures, timing)
            StabMetric()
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


/**
 * Rawr 17U fork, U4: storage left for recordings, the battery's temperature and power draw (current x voltage, as the
 * system reports them) and the app's CPU use (100% = one core busy), read every few seconds.
 */
internal class RecordingFigures(val freeGb: Float?, val batteryC: Float?, val cpuPercent: Float? = null,
    val watts: Float? = null,
    /** Storage used since these figures were first read (the clip so far, when read from the recording's start). */
    val writtenGb: Float? = null,
    /** How full the storage is, 0 to 1. */
    val usedFraction: Float? = null)

@Composable
internal fun rememberRecordingFigures(): RecordingFigures {
    val context = androidx.compose.ui.platform.LocalContext.current
    var figures by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(RecordingFigures(null, null)) }
    androidx.compose.runtime.LaunchedEffect(Unit) {
        var lastCpuMs = android.os.Process.getElapsedCpuTime()
        var lastWallMs = android.os.SystemClock.elapsedRealtime()
        var firstFree: Float? = null
        while (true) {
            figures = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
                val free = runCatching {
                    android.os.StatFs(android.os.Environment.getExternalStorageDirectory().path).availableBytes / 1e9f
                }.getOrNull()
                val battery = runCatching {
                    context.registerReceiver(null, android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED))
                }.getOrNull()
                val temp = battery?.getIntExtra(android.os.BatteryManager.EXTRA_TEMPERATURE, Int.MIN_VALUE)
                    ?.takeIf { it != Int.MIN_VALUE }?.let { it / 10f }
                val watts = runCatching {
                    val manager = context.getSystemService(android.os.BatteryManager::class.java)
                    val microAmps = manager.getIntProperty(android.os.BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
                    val milliVolts = battery?.getIntExtra(android.os.BatteryManager.EXTRA_VOLTAGE, 0) ?: 0
                    if (microAmps == Int.MIN_VALUE || milliVolts <= 0) null
                    else kotlin.math.abs(microAmps) / 1e6f * milliVolts / 1e3f
                }.getOrNull()
                val cpuMs = android.os.Process.getElapsedCpuTime()
                val wallMs = android.os.SystemClock.elapsedRealtime()
                val cpu = if (wallMs > lastWallMs) 100f * (cpuMs - lastCpuMs) / (wallMs - lastWallMs) else null
                lastCpuMs = cpuMs
                lastWallMs = wallMs
                if (firstFree == null) firstFree = free
                val start = firstFree
                val used = runCatching {
                    val stat = android.os.StatFs(android.os.Environment.getExternalStorageDirectory().path)
                    1f - stat.availableBytes.toFloat() / stat.totalBytes.coerceAtLeast(1L)
                }.getOrNull()
                RecordingFigures(free, temp, cpu, watts,
                    if (start != null && free != null) (start - free).coerceAtLeast(0f) else null, used)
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
        // A dot that says whether the recording keeps its frame rate (within 2%), then the rate itself.
        val onRate = timing == null || timing.actualFps >= 0.98 * state.fps
        androidx.compose.foundation.layout.Box(
            Modifier.androidxSize(6.dp).background(if (onRate) RecordingGreen else CaptureColors.Danger,
                androidx.compose.foundation.shape.CircleShape)
        )
        MonitorMetric("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}")
        val dropped = timing?.dropped ?: 0
        androidx.compose.foundation.layout.Box(
            Modifier.background(if (dropped > 0) CaptureColors.Danger.copy(alpha = .35f) else RecordingTrack,
                androidx.compose.foundation.shape.RoundedCornerShape(6.dp)).androidxPadding(horizontal = 5.dp, vertical = 2.dp)
        ) { MonitorMetric("DROP", "$dropped") }
        MonitorBar("FREE", figures.freeGb?.let { "%.0f GB".format(java.util.Locale.ROOT, it) } ?: "—",
            figures.usedFraction ?: 0f, RecordingBlue)
    }
}

/**
 * Rawr 17U fork: the phone held sideways, a 16:9 recording with nothing else on screen - the recording's figures in
 * the black margin across the picture from the shutter and nothing over the picture (the shutter's side is where
 * the hand holds the phone and covers them: Paulo, Dec 13). One column 48 dp wide: the time code, the sound meter, the frame
 * rate, the dropped frames, then GPU, CPU, power, heat and the clip's size as bars, the storage left, stabilisation.
 */
@Composable
internal fun RecordingMargin(state: VideoControlState, modifier: Modifier = Modifier) {
    val timing = state.timing
    val figures = rememberRecordingFigures()
    androidx.compose.foundation.layout.Column(
        modifier, verticalArrangement = Arrangement.spacedBy(8.dp, Alignment.CenterVertically),
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        androidx.compose.foundation.layout.Column(
            Modifier.background(CaptureColors.Danger, androidx.compose.foundation.shape.RoundedCornerShape(8.dp))
                .androidxPadding(horizontal = 5.dp, vertical = 3.dp),
            horizontalAlignment = Alignment.CenterHorizontally
        ) {
            for (part in state.status.split(' ').filter { it.isNotBlank() }.take(2)) {
                androidx.compose.material3.Text(part, color = Color.White, fontFamily = CaptureMono,
                    fontWeight = androidx.compose.ui.text.font.FontWeight.Bold, fontSize = 11.sp, lineHeight = 12.sp,
                    maxLines = 1)
            }
        }
        val column = Modifier.androidxWidth(44.dp)
        AudioMeter(state.audio, recording = true, modifier = column, stacked = true)
        val rate = timing?.let { (it.actualFps / state.fps).toFloat() } ?: 1f
        MonitorBar("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}", rate,
            if (rate >= .98f) RecordingGreen else CaptureColors.Danger, 44.dp)
        val dropped = timing?.dropped ?: 0
        MonitorMetric("DROP", "$dropped", valueColor = if (dropped > 0) CaptureColors.Danger else Color.White, modifier = column)
        RecordingBars(state, figures, timing, barWidth = 44.dp)
        MonitorBar("FREE", figures.freeGb?.let { "%.0f".format(java.util.Locale.ROOT, it) } ?: "—", figures.usedFraction ?: 0f,
            RecordingBlue, 44.dp)
        androidx.compose.foundation.layout.Box(column) { StabMetric() }
    }
}

internal val RecordingGreen = Color(0xFF7BD66A)
internal val RecordingTeal = Color(0xFF5DCAA5)
internal val RecordingAmber = Color(0xFFEF9F27)
internal val RecordingBlue = Color(0xFF85B7EB)
internal val RecordingTrack = Color(0xFF2E2E30)

/** Rawr 17U fork: a recording figure with a bar under it ([fraction] 0 to 1 of its scale). */
@Composable
internal fun MonitorBar(label: String, value: String, fraction: Float, color: Color, width: androidx.compose.ui.unit.Dp = 54.dp) {
    androidx.compose.foundation.layout.Column(
        Modifier.androidxWidth(width), verticalArrangement = Arrangement.spacedBy(2.dp)
    ) {
        MonitorMetric(label, value)
        androidx.compose.foundation.layout.Box(
            Modifier.fillMaxWidth().height(3.dp).background(RecordingTrack, androidx.compose.foundation.shape.RoundedCornerShape(2.dp))
        ) {
            androidx.compose.foundation.layout.Box(
                Modifier.fillMaxWidth(fraction.coerceIn(0.02f, 1f)).height(3.dp)
                    .background(color, androidx.compose.foundation.shape.RoundedCornerShape(2.dp))
            )
        }
    }
}

/**
 * Rawr 17U fork: the recording's load as bars - the GPU's share of a frame's time, the app's CPU use (the bar's scale
 * is two cores), the battery's power (scale 8 W), heat (30 to 45 °C) and the clip's size against the storage left.
 * Amber from 75% of a scale, red from 90%.
 */
@Composable
internal fun RecordingBars(state: VideoControlState, figures: RecordingFigures, timing: com.rawr.camera.model.VideoTimingState?,
    temp: Boolean = true, barWidth: androidx.compose.ui.unit.Dp = 54.dp, load: Boolean = true,
    clipWidth: androidx.compose.ui.unit.Dp? = null) {
    fun tint(fraction: Float) = if (fraction >= .9f) CaptureColors.Danger else if (fraction >= .75f) RecordingAmber else RecordingTeal
    if (load) {
    val gpu = timing?.let { (it.gpuMs * state.fps / 1000.0).toFloat() }
    MonitorBar("GPU", gpu?.let { "%.0f%%".format(java.util.Locale.ROOT, 100f * it) } ?: "—", gpu ?: 0f, tint(gpu ?: 0f), barWidth)
    val cpu = figures.cpuPercent?.let { it / 200f }
    MonitorBar("CPU", figures.cpuPercent?.let { "%.0f%%".format(java.util.Locale.ROOT, it) } ?: "—", cpu ?: 0f, tint(cpu ?: 0f), barWidth)
    val power = figures.watts?.let { it / 8f }
    MonitorBar("PWR", figures.watts?.let { "%.1f W".format(java.util.Locale.ROOT, it) } ?: "—", power ?: 0f, tint(power ?: 0f), barWidth)
    if (temp) {
        val heat = figures.batteryC?.let { (it - 30f) / 15f }
        MonitorBar("TEMP", figures.batteryC?.let { "%.0f °C".format(java.util.Locale.ROOT, it) } ?: "—", heat ?: 0f, tint(heat ?: 0f), barWidth)
    }
    }
    if (clipWidth == 0.dp) return
    val written = figures.writtenGb
    val room = if (written != null && figures.freeGb != null) written / (written + figures.freeGb).coerceAtLeast(0.01f) else 0f
    MonitorBar("CLIP", written?.let { (if (barWidth < 54.dp && clipWidth == null) "%.2f" else "%.2f GB").format(java.util.Locale.ROOT, it) } ?: "—",
        room, RecordingBlue, width = clipWidth ?: if (barWidth < 54.dp) barWidth else 62.dp)
}

/**
 * Rawr 17U fork, Open Gate held sideways: the recording's figures in the panel, where the PHOTO / VIDEO strip and the
 * read-out line are with no recording (the strip does nothing while one runs) - three lines in the margin column's
 * look: sound, frame rate, drops, stabilisation / GPU, CPU, power, heat / the clip's size and the storage left.
 */
@Composable
internal fun RecordingGrid(state: VideoControlState, modifier: Modifier = Modifier) {
    val timing = state.timing
    val figures = rememberRecordingFigures()
    val cell = 50.dp
    val gap = 8.dp
    androidx.compose.foundation.layout.Column(modifier, verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(horizontalArrangement = Arrangement.spacedBy(gap), verticalAlignment = Alignment.Top) {
            AudioMeter(state.audio, recording = true, modifier = Modifier.androidxWidth(cell), stacked = true)
            val rate = timing?.let { (it.actualFps / state.fps).toFloat() } ?: 1f
            MonitorBar("FPS", timing?.let { "%.2f".format(java.util.Locale.ROOT, it.actualFps) } ?: "${state.fps}", rate,
                if (rate >= .98f) RecordingGreen else CaptureColors.Danger, cell)
            val dropped = timing?.dropped ?: 0
            MonitorMetric("DROP", "$dropped", valueColor = if (dropped > 0) CaptureColors.Danger else Color.White,
                modifier = Modifier.androidxWidth(cell))
            androidx.compose.foundation.layout.Box(Modifier.androidxWidth(cell)) { StabMetric() }
        }
        Row(horizontalArrangement = Arrangement.spacedBy(gap), verticalAlignment = Alignment.Top) {
            RecordingBars(state, figures, timing, barWidth = cell, clipWidth = 0.dp)
        }
        Row(horizontalArrangement = Arrangement.spacedBy(gap), verticalAlignment = Alignment.Top) {
            RecordingBars(state, figures, timing, load = false, clipWidth = cell * 2 + gap)
            MonitorBar("FREE", figures.freeGb?.let { "%.0f GB".format(java.util.Locale.ROOT, it) } ?: "—",
                figures.usedFraction ?: 0f, RecordingBlue, cell * 2 + gap)
        }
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
