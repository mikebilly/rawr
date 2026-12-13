package com.rawr.camera.ui

import android.content.Context
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.util.Size
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.rawr.camera.integration.RawPreviewCoordinator
import org.json.JSONObject

/**
 * Rawr 17U fork: RAW video's monitor. While a RAW recording runs, the viewfinder shows the camera's own processed
 * picture (an ISP output into this SurfaceView, over the RAW viewfinder) instead of developing every RAW frame on the
 * GPU, which competed with the recording for power, memory and the camera's own frame rate. Present in video mode with
 * the RAW codec (a change restarts the camera session); 1 dp and not fed outside a recording.
 */
object RawVideoMonitor {
    /** A RAW recording runs and the camera fills the monitor. */
    var active by mutableStateOf(false)
}

@Composable
internal fun RawVideoMonitorSurface(coordinator: RawPreviewCoordinator, fps: Int, modifier: Modifier = Modifier) {
    val context = LocalContext.current
    // The recorded area's shape: above 30 fps the sensor mode fills fewer rows (lens profile cropEdgesHighFps).
    // Known once the camera runs: asked again until then.
    val known by androidx.compose.runtime.produceState<MonitorShape?>(null, coordinator, fps) {
        while (value == null) {
            value = monitorSize(context, coordinator, fps)
            if (value == null) kotlinx.coroutines.delay(500)
        }
    }
    val shape = known ?: return
    val output = shape.output
    val view = remember(output) {
        SurfaceView(context).apply {
            setZOrderMediaOverlay(true)
            holder.setFixedSize(output.width, output.height)
        }
    }
    DisposableEffect(view, coordinator) {
        val callback = object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) = coordinator.setRawVideoMonitor(holder.surface, wait = false)
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) = Unit
            // The session must drop the surface before it goes.
            override fun surfaceDestroyed(holder: SurfaceHolder) = coordinator.setRawVideoMonitor(null, wait = true)
        }
        view.holder.addCallback(callback)
        onDispose {
            view.holder.removeCallback(callback)
            coordinator.setRawVideoMonitor(null, wait = true)
        }
    }
    Box(modifier, contentAlignment = Alignment.Center) {
        // The camera rotates its output to the display (portrait): the long side runs down the screen. The recorded
        // area sits where the viewfinder shows it (fitted, centred, as the native viewfinder fits the RAW frame);
        // the monitor fits inside it at the same scale (16:9 in a 16:10 area: thin bars at the sides).
        // One view tree either way (the SurfaceView is not moved between parents); 1 dp outside a recording.
        // aspectRatio alone (the largest box of that shape that fits): after fillMaxSize the size is fixed and the
        // monitor filled the whole viewfinder box, stretched and over the info row.
        // Rawr 17U fork (Dec 7): the monitor keeps the last picture of the previous recording (nothing feeds it between
        // recordings); shown at once, that old picture flashed for ~0.3 s at the start (Paulo's screen recordings).
        // It takes the viewfinder's place once the camera has had time to send fresh frames.
        var fresh by remember { mutableStateOf(false) }
        androidx.compose.runtime.LaunchedEffect(RawVideoMonitor.active) {
            fresh = false
            if (RawVideoMonitor.active) {
                kotlinx.coroutines.delay(FRESH_DELAY_MS)
                fresh = true
            }
        }
        val active = RawVideoMonitor.active && fresh
        Box(if (active) Modifier.aspectRatio(shape.recordedRows.toFloat() / shape.recordedWidth.toFloat())
            else Modifier.size(1.dp), contentAlignment = Alignment.Center) {
            AndroidView(factory = { view }, modifier = if (active)
                Modifier.aspectRatio(output.height.toFloat() / output.width.toFloat()) else Modifier.fillMaxSize())
        }
    }
}

/** Time for the camera's first fresh frames in the monitor after a recording starts (stale frame seen for ~0.3 s). */
private const val FRESH_DELAY_MS = 450L

/** The monitor's camera output and the recorded area (sensor orientation) it shows. */
private class MonitorShape(val output: Size, val recordedWidth: Int, val recordedRows: Int)

/** The camera's output size for a display surface nearest 1600 wide with the recorded area's shape. */
private fun monitorSize(context: Context, coordinator: RawPreviewCoordinator, fps: Int): MonitorShape? = runCatching {
    val snapshot = JSONObject(coordinator.cameraControlSnapshot())
    val cameraId = snapshot.optString("cameraId").ifEmpty { return null }
    // Above 30 fps wait for the high-rate rows (the snapshot can come before them): a 4:3 monitor over a 16:10 recording
    // showed more than is recorded and grew past the viewfinder when the recording started.
    if (fps > 30 && snapshot.optInt("keptRowsEndHighFps") <= 0) return null
    // The recorded area (RawVideoArea: at 60 fps the 4:3 centred crop, as the viewfinder frames it).
    val area = com.rawr.camera.video.RawVideoArea.of(snapshot, fps)
    val width = area.width
    val rows = area.rows
    if (width <= 0 || rows <= 0) return null
    val aspect = width.toDouble() / rows
    val map = context.getSystemService(CameraManager::class.java).getCameraCharacteristics(cameraId)
        .get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP) ?: return null
    val sizes = map.getOutputSizes(SurfaceHolder::class.java)?.filter { it.width <= 1920 } ?: return null
    // The recorded shape exactly when the camera lists it (4:3 at 60 fps on the 17U), else the nearest, about 1600 wide.
    (sizes.filter { kotlin.math.abs(it.width.toDouble() / it.height - aspect) < 0.02 }
        .minByOrNull { kotlin.math.abs(it.width - 1600) }
        ?: sizes.minByOrNull { kotlin.math.abs(it.width.toDouble() / it.height - aspect) * 10000 + kotlin.math.abs(it.width - 1600) })
        ?.also { android.util.Log.i("RawrRawVideo", "RAW video monitor ${it.width}x${it.height} for ${width}x$rows at $fps fps") }
        ?.let { MonitorShape(it, width, rows) }
}.getOrNull()
