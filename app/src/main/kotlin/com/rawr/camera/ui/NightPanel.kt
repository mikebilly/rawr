package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.FocusMode
import com.rawr.camera.night.NightMotion
import com.rawr.camera.night.NightPlan
import com.rawr.camera.night.NightPlanner
import com.rawr.camera.night.NightRun
import com.rawr.camera.night.NightSettings
import kotlinx.coroutines.delay

/** The 1x: Astro runs on it (its large sensor at f/1.67, infinity focus). */
private const val ASTRO_LENS = "1x"

/** Gyro rate under which the phone counts as on a tripod (about 0.9 deg/s), and for how long. */
private const val STEADY_RAD_S = 0.016
private const val STEADY_HOLD_MS = 1500L

/**
 * Rawr 17U fork: the NIGHT panel at the top of the picture. Night mode, its planner and run are from apos-fandango's
 * rawr-xiaomi14u (Dec 4-5); this panel is this fork's own layout of it:
 * - A row of chips at the foot of the picture: PLAN (AUTO / LOW LIGHT / ASTRO), TIME (AUTO, 30 s - 6 min), what the
 *   press will take (frames x frame shutter, ISO, total) and STEADY / TRIPOD from the gyro.
 * - During a run: the frame being taken, the time left and the shot; the screen at its lowest brightness. The shutter is a stop
 *   square (the frames in are merged).
 * - ASTRO moves to the 1x and sets focus to infinity; AF comes back when Astro (or NIGHT) goes.
 */
@Composable
internal fun NightPanel(state: CaptureUiState, dispatch: CaptureDispatch, modifier: Modifier = Modifier) {
    val nightOn by NightSettings.modeOn.collectAsState()
    val night = nightOn && state.captureMode == CaptureMode.Photo
    val context = LocalContext.current
    remember(context) { NightSettings.init(context) }
    val plan by NightSettings.plan.collectAsState()
    val timeS by NightSettings.timeS.collectAsState()
    val run by NightRun.run.collectAsState()
    val motion by NightMotion.reading.collectAsState()
    val maxShutterS by NightSettings.maxShutterS.collectAsState()
    val maxIso by NightSettings.maxIso.collectAsState()

    NightSteadyEffect(night)
    NightAstroEffect(night && plan == NightPlan.Astro, state, dispatch)
    NightDimEffect(night && run != null)
    if (!night) return

    val meterS = NightPlanner.parseShutterLabel(state.exposureApplied.shutter?.displayLabel)
    val meterIso = state.exposureApplied.iso?.displayLabel?.filter { it.isDigit() }?.toIntOrNull()
    val shot = run?.shot ?: if (meterS != null && meterIso != null && meterIso > 0)
        NightPlanner.plan(plan, timeS, 1.67, meterS, meterIso, maxShutterS,
            NightSettings.meterAtLimit(meterS, meterIso, maxIso)) else null

    var nowMs by remember { mutableLongStateOf(android.os.SystemClock.uptimeMillis()) }
    if (run != null) LaunchedEffect(run?.startedAtMs) {
        while (true) {
            nowMs = android.os.SystemClock.uptimeMillis()
            delay(500)
        }
    }

    // Paulo (Dec 6): a row of chips at the foot of the picture, just above the values, in the VIEW sheet's style (value
    // over name); held sideways each chip's text turns, as the values row's do.
    val o = state.orientation
    Row(
        modifier
            .flatSheet(androidx.compose.foundation.shape.RoundedCornerShape(14.dp), Color.Black.copy(alpha = .66f))
            .testTag("night_panel")
            .padding(6.dp),
        horizontalArrangement = Arrangement.spacedBy(if (DockLayout.on) 0.dp else 6.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        val r = run
        if (r == null) {
            NightChip(plan.label.replace("LOW LIGHT", "LOW LT"), "PLAN", plan != NightPlan.Auto, o, "night_plan") {
                NightSettings.cyclePlan()
            }
            NightChip(NightSettings.timeLabel(timeS), "TIME", timeS > 0, o, "night_time") { NightSettings.cycleTime() }
            NightChip(
                shot?.let { NightPlanner.shotLabel(it) } ?: "—",
                shot?.let { "ISO ${it.iso} · ${NightPlanner.durationLabel(it.totalS)}" } ?: "METERING",
                false, o, "night_shot", width = 92.dp
            )
            NightChip(
                if (motion.steady) "STEADY" else "TRIPOD",
                if (motion.steady) "OK" else "NEEDED",
                false, o, "night_steady",
                valueColor = if (motion.steady) Color(0xFF7BD88F) else Color(0xFFFFB347)
            )
        } else {
            val s = r.shot
            val elapsedS = ((nowMs - r.startedAtMs) / 1000.0).coerceAtLeast(0.0)
            val frame = (elapsedS / s.frameShutterS).toInt().coerceIn(0, s.frames - 1) + 1
            val leftS = (s.totalS - elapsedS).coerceAtLeast(0.0)
            NightChip(
                when {
                    r.stopping -> "STOP"
                    r.acquired -> "MERGE"
                    else -> "$frame/${s.frames}"
                },
                "FRAME", true, o, "night_frame"
            )
            NightChip(NightPlanner.durationLabel(leftS), "LEFT", false, o, "night_left")
            NightChip(NightPlanner.shotLabel(s), "ISO ${s.iso}", false, o, "night_shot", width = 92.dp)
        }
    }
}

/** A NIGHT chip: value over name, as the VIEW sheet's chips; null [onClick] for a readout. */
@Composable
private fun NightChip(
    value: String,
    label: String,
    active: Boolean,
    o: com.rawr.camera.model.Orientation,
    tag: String,
    width: androidx.compose.ui.unit.Dp = 64.dp,
    valueColor: Color? = null,
    onClick: (() -> Unit)? = null
) {
    val haptics = LocalCaptureHaptics.current
    androidx.compose.foundation.layout.Box(
        Modifier
            .width(width)
            .height(48.dp)
            // Dock layout: a cell like the rest (name over value, a hairline, white when set), no chip.
            .then(if (DockLayout.on) Modifier.dockCell(false) else Modifier.viewfinderChip(active = active))
            .testTag(tag)
            .then(
                if (onClick != null) Modifier.captureClickable(shape = CaptureTextRippleShape) {
                    haptics.selection()
                    onClick()
                } else Modifier
            ),
        contentAlignment = Alignment.Center
    ) {
        if (DockLayout.on) Column(Modifier.uprightInLandscape(o).dockDot(active), horizontalAlignment = Alignment.CenterHorizontally) {
            Text(tr(label), color = DockLayout.Label, fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                fontSize = 7.5.sp, maxLines = 1, softWrap = false)
            Text(tr(value), color = valueColor ?: if (active) DockLayout.AccentText else DockLayout.Idle, fontFamily = CaptureMono,
                fontWeight = FontWeight.SemiBold, fontSize = 12.sp, maxLines = 1, softWrap = false)
        } else Column(Modifier.uprightInLandscape(o), horizontalAlignment = Alignment.CenterHorizontally) {
            Text(
                tr(value),
                color = valueColor ?: if (active) CaptureColors.AccentSoft else Color.White.copy(alpha = .95f),
                fontFamily = CaptureMono,
                fontWeight = FontWeight.Bold,
                fontSize = 12.sp,
                maxLines = 1,
                style = ViewfinderTextStyle
            )
            Text(
                tr(label),
                color = Color.White.copy(alpha = .6f),
                fontFamily = CaptureMono,
                fontWeight = FontWeight.SemiBold,
                fontSize = 8.sp,
                maxLines = 1,
                style = ViewfinderTextStyle
            )
        }
    }
}

/** The gyro as NIGHT reads it: STEADY after [STEADY_HOLD_MS] under [STEADY_RAD_S] (NightMotion). */
@Composable
private fun NightSteadyEffect(active: Boolean) {
    val context = LocalContext.current
    DisposableEffect(active) {
        val manager = context.getSystemService(android.content.Context.SENSOR_SERVICE) as? SensorManager
        val gyro = manager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
        if (!active || manager == null || gyro == null) {
            NightMotion.update(NightMotion.Reading())
            return@DisposableEffect onDispose { }
        }
        var smoothed = 0.0
        var stillSinceMs = -1L
        val listener = object : SensorEventListener {
            override fun onSensorChanged(event: SensorEvent) {
                val (x, y, z) = Triple(event.values[0].toDouble(), event.values[1].toDouble(), event.values[2].toDouble())
                val rate = kotlin.math.sqrt(x * x + y * y + z * z)
                smoothed = smoothed * .9 + rate * .1
                val now = android.os.SystemClock.uptimeMillis()
                if (smoothed < STEADY_RAD_S) { if (stillSinceMs < 0) stillSinceMs = now } else stillSinceMs = -1L
                val steady = stillSinceMs >= 0 && now - stillSinceMs >= STEADY_HOLD_MS
                val last = NightMotion.reading.value
                if (last.steady != steady || kotlin.math.abs((last.shakeRadS ?: 0.0) - smoothed) > .002)
                    NightMotion.update(NightMotion.Reading(steady, smoothed))
            }
            override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) = Unit
        }
        manager.registerListener(listener, gyro, SensorManager.SENSOR_DELAY_GAME)
        onDispose {
            manager.unregisterListener(listener)
            NightMotion.update(NightMotion.Reading())
        }
    }
}

/** ASTRO: onto the 1x, then focus at infinity (manual); AF back when Astro goes, if Astro set it. */
@Composable
private fun NightAstroEffect(astro: Boolean, state: CaptureUiState, dispatch: CaptureDispatch) {
    val astroSetFocus = remember { booleanArrayOf(false) }
    val hasAstroLens = state.capabilities.lenses.any { it.id == ASTRO_LENS }
    LaunchedEffect(astro, state.selectedLensId, state.capabilities.manualFocus.supported) {
        if (astro) {
            if (state.selectedLensId != ASTRO_LENS && hasAstroLens) {
                dispatch(com.rawr.camera.architecture.SelectLens(ASTRO_LENS))
            } else if (state.capabilities.manualFocus.supported && !astroSetFocus[0]) {
                dispatch(com.rawr.camera.architecture.SetFocusMode(FocusMode.Mf))
                dispatch(com.rawr.camera.architecture.SetManualFocus(1f))
                astroSetFocus[0] = true
            }
        } else if (astroSetFocus[0]) {
            astroSetFocus[0] = false
            dispatch(com.rawr.camera.architecture.SetFocusMode(FocusMode.Af))
        }
    }
}

/** A Night run: the screen at its lowest brightness until the frames are in. */
@Composable
private fun NightDimEffect(dim: Boolean) {
    val view = LocalView.current
    DisposableEffect(dim) {
        var c = view.context
        while (c is android.content.ContextWrapper && c !is android.app.Activity) c = c.baseContext
        val window = (c as? android.app.Activity)?.window
        val before = window?.attributes?.screenBrightness
        if (dim && window != null) window.attributes = window.attributes.apply { screenBrightness = 0.01f }
        onDispose {
            if (dim && window != null && before != null) window.attributes = window.attributes.apply { screenBrightness = before }
        }
    }
}
