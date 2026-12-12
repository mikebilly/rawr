package com.rawr.camera.ui.controls

import android.net.Uri
import android.util.Size
import androidx.compose.foundation.Image
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.rounded.Image as GalleryIcon
import androidx.compose.material3.Icon
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.animateDpAsState
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.withFrameMillis
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Rect
import androidx.compose.ui.geometry.RoundRect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.ToggleFilmSim
import com.rawr.camera.architecture.ToggleMultiframe
import com.rawr.camera.architecture.TriggerCapture
import com.rawr.camera.model.CaptureSavePhase
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.LongExposureUiState
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import com.rawr.camera.ui.ToggleKey
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.LocalCaptureHaptics
import com.rawr.camera.ui.captureCombinedClickable

@Composable
internal fun MultiframeToggle(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    onOpenSettings: () -> Unit,
    modifier: Modifier
) {
    ToggleKey(
        icon = null,
        label = when (state.multiframeAlgorithm) {
            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusQuality -> "HDR+ Q"
            // Rawr 17U fork: Steve's HDR+ Bracketed (not in Ed's list).
            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.HdrPlusBracketed -> "HDR+ B"
            com.rawr.camera.settings.model.MultiframeMergeAlgorithm.Rexture -> "REXTURE"
        },
        active = state.experimentalMultiframeEnabled,
        testTag = CaptureTestTags.MULTIFRAME_BUTTON,
        contentDescription = if (state.experimentalMultiframeEnabled) {
            "Multiframe on. Tap to turn off. Long press for settings."
        } else {
            "Multiframe off. Tap to turn on. Long press for settings."
        },
        onClick = { dispatch(ToggleMultiframe) },
        onLongClick = onOpenSettings,
        onLongClickLabel = "Multiframe settings",
        modifier = modifier
    )
}

@Composable
internal fun FilmSimToggle(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    onOpenSettings: () -> Unit,
    modifier: Modifier
) {
    ToggleKey(
        icon = null,
        label = "FILM",
        active = state.filmSimEnabled,
        testTag = CaptureTestTags.FILM_SIM_BUTTON,
        contentDescription = if (state.filmSimEnabled) {
            "Film simulation on. Tap to turn off. Long press for settings."
        } else {
            "Film simulation off. Tap to turn on. Long press for settings."
        },
        onClick = { dispatch(ToggleFilmSim) },
        onLongClick = onOpenSettings,
        onLongClickLabel = "Film simulation settings",
        modifier = modifier
    )
}

@Composable
internal fun Shutter(
    dispatch: CaptureDispatch,
    modifier: Modifier,
    countingDown: Boolean = false,
    longExposure: LongExposureUiState = LongExposureUiState()
) {
    val haptics = LocalCaptureHaptics.current
    val visualDiameter = ShutterDiameter
    // The ring runs from the press over queue + exposure + readout: the HAL
    // can report capture start a full exposure late, so waiting for it would
    // show a spinner through the whole exposure and flash the ring.
    val exposing = longExposure.active
    var exposureProgress by remember(longExposure.startMs, longExposure.activeNs) {
        mutableStateOf(longExposure.progressAt(android.os.SystemClock.uptimeMillis()))
    }
    if (exposing && !longExposure.waiting) {
        LaunchedEffect(longExposure.startMs, longExposure.activeNs) {
            while (true) {
                exposureProgress = longExposure.progressAt(android.os.SystemClock.uptimeMillis())
                withFrameMillis { }
            }
        }
    }
    var pressed by remember { mutableStateOf(false) }
    val pressScale by animateFloatAsState(
        targetValue = if (pressed) .94f else 1f,
        animationSpec = tween(durationMillis = 90),
        label = "shutterPressScale"
    )
    val pressAlpha by animateFloatAsState(
        targetValue = if (pressed) .6f else 1f,
        animationSpec = tween(durationMillis = 90),
        label = "shutterPressAlpha"
    )
    Box(
        modifier
            .size(ShutterTouchSize)
            .testTag(CaptureTestTags.SHUTTER)
            .graphicsLayer {
                scaleX = pressScale
                scaleY = pressScale
                alpha = pressAlpha
            }
            .semantics {
                role = Role.Button
                contentDescription = if (countingDown) "Cancel self timer" else "Shutter"
                onClick {
                    haptics.capture()
                    dispatch(TriggerCapture)
                    true
                }
            }.pointerInput(Unit) {
                detectTapGestures(onPress = {
                    pressed = true
                    try {
                        haptics.capture()
                        dispatch(TriggerCapture)
                        tryAwaitRelease()
                    } finally {
                        pressed = false
                    }
                })
            },
        contentAlignment = Alignment.Center
    ) {
        Box(Modifier.graphicsLayer { alpha = if (exposing) .35f else 1f }, contentAlignment = Alignment.Center) {
            ShutterRingGlyph(visualDiameter)
            ShutterFaceGlyph(visualDiameter - 12.dp, ShutterFace)
        }
        if (exposing) {
            // Pending sensor start and very short waits (full-size switch at the
            // viewfinder exposure) use an indeterminate arc; real deferred
            // exposures fill the timed ring. See LongExposureUiState.waiting.
            val waiting = longExposure.waiting
            if (waiting) {
                val spin by rememberInfiniteTransition(label = "shutterWait").animateFloat(
                    initialValue = 0f,
                    targetValue = 360f,
                    animationSpec = infiniteRepeatable(tween(durationMillis = 900, easing = LinearEasing)),
                    label = "shutterWaitAngle"
                )
                androidx.compose.foundation.Canvas(Modifier.size(visualDiameter)) {
                    val stroke = 4.dp.toPx()
                    drawArc(
                        color = Color.White,
                        startAngle = spin - 90f,
                        sweepAngle = 90f,
                        useCenter = false,
                        topLeft = androidx.compose.ui.geometry.Offset(stroke / 2f, stroke / 2f),
                    size = androidx.compose.ui.geometry.Size(size.width - stroke, size.height - stroke),
                    style = androidx.compose.ui.graphics.drawscope.Stroke(width = stroke)
                )
                }
            } else {
                androidx.compose.foundation.Canvas(Modifier.size(visualDiameter)) {
                    val stroke = 4.dp.toPx()
                    drawArc(
                        color = Color.White,
                        startAngle = -90f,
                        sweepAngle = 360f * exposureProgress,
                        useCenter = false,
                        topLeft = androidx.compose.ui.geometry.Offset(stroke / 2f, stroke / 2f),
                        size = androidx.compose.ui.geometry.Size(size.width - stroke, size.height - stroke),
                        style = androidx.compose.ui.graphics.drawscope.Stroke(width = stroke)
                    )
                }
            }
        }
    }
}

@Composable
internal fun Thumbnail(
    state: CaptureUiState,
    imageUri: Uri?,
    onClick: () -> Unit,
    modifier: Modifier,
    onLongClick: () -> Unit = {},
    enabled: Boolean = true
) {
    val context = LocalContext.current
    var thumbnail by remember(imageUri) { mutableStateOf<android.graphics.Bitmap?>(null) }
    LaunchedEffect(imageUri) {
        thumbnail =
            imageUri?.let { uri ->
                withContext(Dispatchers.IO) {
                    // DNG-only captures: the platform thumbnailer cannot decode most RAWs.
                    if (com.rawr.camera.storage.GalleryMediaStore(context).isDng(uri)) {
                        com.rawr.camera.renderer.library.DngLibrary.get(context).thumbnail(uri)
                    } else {
                        runCatching { context.contentResolver.loadThumbnail(uri, Size(256, 256), null) }.getOrNull()
                    }
                }
            }
    }
    val corner = UtilityCorner
    val shape = RoundedCornerShape(corner)
    // Layout-stable loader: the outer Box is always exactly Thumbnail size.
    // Processing/failed states only change border drawing + semantics, never
    // add/remove measured children, so the MERGED pill and shutter row can't shift.
    // A press native has not accepted yet is processing too once its hold
    // ends: a full-size burst copies its frames after the exposure, before the
    // capture is registered. Until then the status pill shows the hold.
    val isProcessing =
        (state.bracketHoldPresses > 0 && !state.bracketHoldActive && !state.longExposure.active) ||
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngProcessing || it.phase == CaptureSavePhase.JpegProcessing
            }
    val hasFailed =
        !isProcessing &&
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngFailed || it.phase == CaptureSavePhase.JpegFailed
            }
    val isSaved =
        !isProcessing &&
            !hasFailed &&
            state.pendingCaptures.any {
                it.phase == CaptureSavePhase.DngSaved || it.phase == CaptureSavePhase.JpegSaved
            }
    // Smooth state transitions: border color/width animate, glow overlays crossfade.
    val borderColor by animateColorAsState(
        targetValue =
            when {
                hasFailed -> CaptureColors.Danger
                isSaved -> CaptureColors.Success
                isProcessing -> CaptureColors.Line.copy(alpha = .35f)
                imageUri != null -> CaptureColors.Line
                else -> Color.Transparent
            },
        animationSpec = tween<Color>(durationMillis = 250),
        label = "thumbnailBorderColor"
    )
    val borderWidth by animateDpAsState(
        targetValue = if (hasFailed || isProcessing || isSaved) 2.dp else 1.dp,
        animationSpec = tween<Dp>(durationMillis = 250),
        label = "thumbnailBorderWidth"
    )

    Box(
        modifier.size(UtilitySize),
        contentAlignment = Alignment.Center
    ) {
        Box(
            Modifier
                .fillMaxSize()
                .testTag(CaptureTestTags.THUMBNAIL)
                .clip(shape)
                .background(CaptureColors.KeyFill, shape)
                .border(width = borderWidth, color = borderColor, shape = shape)
                .captureCombinedClickable(shape = shape, enabled = enabled, onClick = { if (imageUri != null) onClick() }, onLongClickLabel = "Open Renderer", onLongClick = onLongClick)
                .semantics {
                    role = Role.Button
                    contentDescription =
                        when {
                            isProcessing -> "Processing image"
                            hasFailed -> "Last save failed"
                            isSaved -> "Image saved"
                            imageUri != null -> "Open last image"
                            else -> "No captured image yet"
                        }
                },
            contentAlignment = Alignment.Center
        ) {
            val bitmap = thumbnail
            if (bitmap != null) {
                Image(
                    bitmap = bitmap.asImageBitmap(),
                    contentDescription = null,
                    contentScale = ContentScale.Crop,
                    modifier = Modifier.fillMaxSize()
                )
            } else {
                Icon(
                    Icons.Rounded.GalleryIcon,
                    contentDescription = null,
                    tint = Color.White.copy(alpha = .62f),
                    modifier = Modifier.size(21.dp)
                )
            }
        }
        AnimatedVisibility(
            visible = isProcessing,
            enter = fadeIn(tween(250)),
            exit = fadeOut(tween(300)),
            modifier = Modifier.fillMaxSize()
        ) {
            ThumbnailProcessingGlow(corner)
        }
        AnimatedVisibility(
            visible = isSaved,
            enter = fadeIn(tween(250)),
            exit = fadeOut(tween(300)),
            modifier = Modifier.fillMaxSize()
        ) {
            ThumbnailSuccessGlow(corner)
        }
    }
}

/**
 * Traveling-highlight outline drawn around the thumbnail while a capture is
 * processing. The rounded-rect geometry stays fixed; only a bright segment
 * loops around it (marching-ant dash phase). Draw-only overlay inside the
 * fixed-size thumbnail Box, so it never affects measurement or shifts
 * surrounding controls.
 */
@Composable
private fun ThumbnailProcessingGlow(cornerRadius: Dp) {
    val accent = CaptureColors.Accent
    val accentSoft = CaptureColors.AccentSoft
    val transition = rememberInfiniteTransition(label = "thumbnailProcessing")
    // Phase target is set per-frame from the measured perimeter (see below),
    // so seed the animation with a 0..1 progress and scale it in draw.
    val progress by transition.animateFloat(
        initialValue = 0f,
        targetValue = 1f,
        animationSpec = infiniteRepeatable(animation = tween<Float>(durationMillis = 1400, easing = LinearEasing)),
        label = "thumbnailProgress"
    )
    Box(
        Modifier
            .fillMaxSize()
            .testTag(CaptureTestTags.THUMBNAIL_PROCESSING)
            .drawBehind {
                // Must match the Thumbnail clip shape above.
                val corner = cornerRadius.toPx()
                val rect = Rect(Offset.Zero, size)
                val path = Path().apply { addRoundRect(RoundRect(rect, CornerRadius(corner, corner))) }
                // Exact outline length so the traveling segment loops seamlessly.
                val w = size.width
                val h = size.height
                val perimeter = 2f * (w + h) - 8f * corner + 2f * kotlin.math.PI.toFloat() * corner
                val segment = perimeter * .28f
                val phase = progress * perimeter
                val march = PathEffect.dashPathEffect(floatArrayOf(segment, perimeter - segment), phase)
                val glowMarch =
                    PathEffect.dashPathEffect(floatArrayOf(segment, perimeter - segment), phase)
                // Static dim base + soft halo keep the full outline visible.
                drawPath(
                    path = path,
                    color = CaptureColors.Line.copy(alpha = .35f),
                    style = Stroke(width = 2.dp.toPx())
                )
                drawPath(
                    path = path,
                    color = accent.copy(alpha = .22f),
                    style = Stroke(width = 5.dp.toPx())
                )
                // Traveling glow tail, then the bright core on top.
                drawPath(
                    path = path,
                    color = accent.copy(alpha = .45f),
                    style = Stroke(width = 5.dp.toPx(), pathEffect = glowMarch, cap = StrokeCap.Round)
                )
                drawPath(
                    path = path,
                    color = accentSoft,
                    style = Stroke(width = 2.dp.toPx(), pathEffect = march, cap = StrokeCap.Round)
                )
            }
    )
}

/**
 * Static success glow with the same geometry as the processing glow: 2dp
 * bright core over a 5dp soft halo on the same fixed rounded-rect outline.
 * Appearance/disappearance is handled by the AnimatedVisibility crossfade at
 * the call site, so processing -> saved -> idle reads as one smooth transition.
 */
@Composable
private fun ThumbnailSuccessGlow(cornerRadius: Dp) {
    Box(
        Modifier
            .fillMaxSize()
            .testTag(CaptureTestTags.THUMBNAIL_SUCCESS)
            .drawBehind {
                // Must match the Thumbnail clip shape above.
                val radius = CornerRadius(cornerRadius.toPx())
                drawRoundRect(
                    color = CaptureColors.Success.copy(alpha = .22f),
                    cornerRadius = radius,
                    style = Stroke(width = 5.dp.toPx())
                )
                drawRoundRect(
                    color = CaptureColors.Success,
                    cornerRadius = radius,
                    style = Stroke(width = 2.dp.toPx())
                )
            }
    )
}
