package com.rawr.camera.video

import android.graphics.Matrix
import android.graphics.SurfaceTexture
import android.view.TextureView
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.lifecycle.compose.LifecycleResumeEffect

/**
 * Rawr 17U fork: the front camera's live view on the video viewfinder (FrontPip), where the recording draws it: the
 * box top right (PIP) or the second half of the picture (DUAL), as the video will play, turned onto the portrait
 * viewfinder. [pictureAspect]: the recorded picture's height over its width as the viewfinder shows it (16:9 -> 16/9,
 * Open Gate 4/3); the picture starts at the viewfinder's top and may run behind the controls below it.
 * [cropAspect]: the recording's aspect crop (VideoAspect, long side over short side; 0 = none), centred in that
 * picture as the viewfinder shows it, so the box sits inside the cropped picture as the video records it.
 * [deviceRotation]: the phone's rotation now; while recording the rotation it started with is kept.
 */
@Composable
fun FrontPipOverlay(locked: Boolean, accent: Color, pictureAspect: Float, cropAspect: Float, deviceRotation: Int,
                    modifier: Modifier = Modifier) {
    val context = LocalContext.current
    remember { FrontPip.load(context) }
    val mode = FrontPip.mode
    if (mode == FrontPip.Mode.Off) return
    // The rotation the video plays with (back sensor at 90, as NativeCameraController.videoRotationDegrees).
    val recording = FrontPip.recordingRotation.value
    val rotation = if (locked && recording >= 0) recording else (90 - deviceRotation).mod(360)
    // The picture as the viewfinder shows it, in units of its width: the full frame, or the aspect crop centred in it
    // (narrower when the crop is longer than the frame, shorter when it is wider).
    val cropW = if (cropAspect > pictureAspect) pictureAspect / cropAspect else 1f
    val cropH = if (cropAspect > 0f && cropAspect < pictureAspect) cropAspect else pictureAspect
    val shown = turnToViewfinder(playedRect(mode, rotation, cropH / cropW), rotation)
    // DUAL: the viewfinder centres the main picture in its half as the recording does (native, by this rotation).
    LaunchedEffect(rotation) { FrontPip.setViewRotation(rotation) }
    var texture by remember { mutableStateOf<SurfaceTexture?>(null) }
    LifecycleResumeEffect(texture) {
        val session = texture?.let { FrontPip.Session(context, it).also { s -> s.open() } }
        onPauseOrDispose { session?.close() }
    }
    BoxWithConstraints(modifier.fillMaxWidth()) {
        val pictureW = maxWidth * cropW
        val pictureH = maxWidth * cropH
        val pictureX = (maxWidth - pictureW) / 2
        val pictureY = maxWidth * (pictureAspect - cropH) / 2
        Box(Modifier.fillMaxWidth().wrapContentHeight(Alignment.Top, unbounded = true).height(maxWidth * pictureAspect)) {
            val boxW = pictureW * shown[2]
            val boxH = pictureH * shown[3]
            val shape = if (mode == FrontPip.Mode.Pip) RoundedCornerShape(10.dp) else RectangleShape
            val viewAspect = boxW.value / boxH.value
            Box(
                Modifier.offset(pictureX + pictureW * shown[0], pictureY + pictureH * shown[1]).size(boxW, boxH).clip(shape)
                    .background(Color.Black)
                    .then(if (mode == FrontPip.Mode.Pip) Modifier.border(1.5.dp, accent, shape) else Modifier)
                    .semantics { contentDescription = "Front camera, recorded here in the video" }
            ) {
                AndroidView(
                    factory = { ctx ->
                        TextureView(ctx).apply {
                            surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                                override fun onSurfaceTextureAvailable(st: SurfaceTexture, w: Int, h: Int) {
                                    texture = st
                                }
                                override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, w: Int, h: Int) = Unit
                                override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                                    texture = null
                                    return true
                                }
                                override fun onSurfaceTextureUpdated(st: SurfaceTexture) = Unit
                            }
                        }
                    },
                    update = { view -> view.setTransform(coverTransform(view.width, view.height, viewAspect)) },
                    modifier = Modifier.size(boxW, boxH)
                )
                FrontPip.problem.value?.let { message ->
                    Text(message, color = Color.White, fontSize = 9.sp,
                        modifier = Modifier.align(Alignment.Center).padding(6.dp))
                }
            }
        }
    }
}

/**
 * Where the front camera goes in the picture as it plays, as fractions (x, y, w, h): the same arithmetic as
 * VideoPip::record (box: longer side 40% of the shorter picture side, 3.5% margin, top right; dual: the second half),
 * for a picture of [pictureAspect] (long side over short side).
 * Front frames are 4:3 and stand 3:4 in a portrait video.
 */
private fun playedRect(mode: FrontPip.Mode, rotation: Int, pictureAspect: Float): FloatArray {
    val portrait = rotation == 90 || rotation == 270
    if (mode == FrontPip.Mode.Dual) {
        return if (portrait) floatArrayOf(0f, 0.5f, 1f, 0.5f) else floatArrayOf(0.5f, 0f, 0.5f, 1f)
    }
    // The played picture in units of its shorter side, with the real aspect ([pictureAspect]: 16:9 -> 16/9, Open
    // Gate 4/3), so the box keeps the front camera's 3:4 shape in every resolution.
    val w = if (portrait) 1f else pictureAspect
    val h = if (portrait) pictureAspect else 1f
    val short = minOf(w, h)
    val longest = 0.40f * short
    val frontAspect = if (portrait) 3f / 4f else 4f / 3f
    val bw = if (frontAspect >= 1f) longest else longest * frontAspect
    val bh = if (frontAspect >= 1f) longest / frontAspect else longest
    val margin = 0.035f * short
    // Top right; held sideways the way that puts that corner under the controls (rotation 0), top left (VideoPip).
    val x = if (rotation == 0) margin / w else 1f - (margin + bw) / w
    return floatArrayOf(x, margin / h, bw / w, bh / h)
}

/** The played rectangle as the portrait viewfinder shows it: the picture turned by 90 - rotation, clockwise. */
private fun turnToViewfinder(r: FloatArray, rotation: Int): FloatArray {
    var x = r[0]
    var y = r[1]
    var w = r[2]
    var h = r[3]
    repeat(((90 - rotation).mod(360)) / 90) {
        // A quarter turn clockwise: (x, y, w, h) -> (1 - y - h, x, h, w).
        val nx = 1f - y - h
        val ny = x
        x = nx
        y = ny
        val t = w
        w = h
        h = t
    }
    return floatArrayOf(x, y, w, h)
}

/** The front camera's 3:4 live picture filling a view of [viewAspect] (width/height), cropped about its centre. */
private fun coverTransform(width: Int, height: Int, viewAspect: Float): Matrix {
    val content = 3f / 4f
    val m = Matrix()
    if (width <= 0 || height <= 0) return m
    if (viewAspect > content) m.setScale(1f, viewAspect / content, width / 2f, height / 2f)
    else m.setScale(content / viewAspect, 1f, width / 2f, height / 2f)
    return m
}
