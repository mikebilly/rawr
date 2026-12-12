package com.rawr.camera.ui

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.ToggleScopeExpanded
import com.rawr.camera.model.*

@Composable
internal fun ScopeLayer(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    preview: CapturePreview,
    // Rawr 17U fork: the compact scopes move down below the viewfinder top sheet while it is open.
    topInset: androidx.compose.ui.unit.Dp = 0.dp,
    bottomInset: androidx.compose.ui.unit.Dp = 0.dp
) {
    val haptics = LocalCaptureHaptics.current
    // Rawr 17U fork: hidden while a film-sheet card is held - the scopes would mix the two halves of the split
    // (or show the grain loupe) and their card covers the right half's name.
    // Also hidden during a RAW recording: the monitor (camera picture) covers the viewfinder they are drawn in.
    // Rawr 17U fork: no scopes with the front camera in the video (PIP / DUAL is not a technical recording).
    val frontCamera = state.captureMode == com.rawr.camera.model.CaptureMode.Video && com.rawr.camera.video.FrontPip.enabled
    val activeScopes = if (FilmCompareOverlayState.hold != null || RawVideoMonitor.active || frontCamera) emptyList()
        else state.activeScopes
    BoxWithConstraints(Modifier.fillMaxSize()) {
        fun geometry(index: Int, expanded: Boolean): ScopeGeometry = calculateScopeGeometry(
            maxWidth, maxHeight, state.orientation == Orientation.Landscape,
            activeScopes.size, index, expanded, preview.deviceRotationDegrees, topInset, bottomInset,
            // U6: with the controls beside the picture nothing covers its end: the scope goes into the corner.
            bottomReserve = if (PanelPlace.below || PanelPlace.cleanRecording) 0.dp else 80.dp,
            topCorner = PanelPlace.sideways
        )
        val geometries = activeScopes.mapIndexed { index, scope -> geometry(index, state.expandedScope == scope) }
        val presentation = activeScopes.take(3).mapIndexed { index, scope ->
            val g = geometries[index]
            ScopePresentation(
                type = scope,
                mode = state.waveformMode,
                quarterTurns = g.presentationQuarterTurns,
                x = g.x.value / maxWidth.value,
                y = g.y.value / maxHeight.value,
                width = g.physicalWidth.value / maxWidth.value,
                height = g.physicalHeight.value / maxHeight.value,
                cornerFraction = (9.dp.value / g.physicalHeight.value).coerceIn(0f, .5f)
            )
        }
        val onPresentation = androidx.compose.runtime.rememberUpdatedState(preview.onScopePresentation)
        androidx.compose.runtime.LaunchedEffect(presentation) {
            onPresentation.value(presentation)
        }
        activeScopes.forEachIndexed { index, scope ->
            val expanded = state.expandedScope == scope
            val g = geometries[index]
            ScopeCard(
                type = scope,
                expanded = expanded,
                nativeContent = preview.nativeContent,
                variantLabel =
                    when (scope) {
                        ScopeType.Waveform -> when (state.waveformMode) {
                            WaveformMode.Luma -> "LUMA"
                            WaveformMode.RgbOverlay -> "RGB"
                            WaveformMode.RgbParade -> "PARADE"
                        }
                        ScopeType.Vectorscope -> null
                    },
                orientation = state.orientation,
                logicalWidth = g.logicalWidth,
                logicalHeight = g.logicalHeight,
                modifier =
                    Modifier
                        .offset(x = g.x, y = g.y)
                        .size(g.physicalWidth, g.physicalHeight)
            ) {
                haptics.selection()
                dispatch(ToggleScopeExpanded(scope))
            }
        }
    }
}

@Composable
private fun ScopeCard(
    type: ScopeType,
    expanded: Boolean,
    nativeContent: Boolean,
    variantLabel: String?,
    orientation: Orientation,
    logicalWidth: androidx.compose.ui.unit.Dp,
    logicalHeight: androidx.compose.ui.unit.Dp,
    modifier: Modifier,
    onClick: () -> Unit
) {
    val scopeShape = RoundedCornerShape(9.dp)
    Surface(
        onClick = onClick,
        modifier =
            modifier
                .testTag(CaptureTestTags.scopeCard(type.name))
                .then(
                    if (nativeContent) {
                        Modifier
                    } else {
                        Modifier.captureControlSurface(
                            shape = scopeShape,
                            textureStrength = .45f
                        )
                    }
                ).semantics {
                    contentDescription =
                        "${type.name} scope, ${if (expanded) "expanded" else "compact"}. Tap to ${if (expanded) "collapse" else "expand"}."
                },
        shape = scopeShape,
        color = Color.Transparent,
        // Rawr 17U fork: the native card is translucent and borderless, like the viewfinder's other overlays
        border = null
    ) {
        Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) {
            Column(
                Modifier
                    .requiredSize(logicalWidth, logicalHeight)
                    .uprightInLandscape(orientation)
                    .padding(if (expanded) 10.dp else 7.dp)
            ) {
                // Rawr 17U fork: just the mode, small, in the top-right corner (LUMA / RGB / PARADE / VECTOR)
                Text(
                    variantLabel ?: if (type == ScopeType.Vectorscope) "VECTOR" else type.name.uppercase(),
                    color = Color.White.copy(alpha = .5f),
                    fontFamily = CaptureMono,
                    fontWeight = FontWeight.Bold,
                    fontSize = if (expanded) 8.sp else 7.sp,
                    letterSpacing = 1.sp,
                    modifier = Modifier.align(Alignment.End)
                )
                if (!nativeContent) {
                    when (type) {
                        ScopeType.Waveform -> Waveform(expanded, Modifier.fillMaxWidth().weight(1f))
                        ScopeType.Vectorscope -> Vectorscope(expanded, Modifier.fillMaxWidth().weight(1f))
                    }
                } else {
                    Spacer(Modifier.weight(1f))
                }
            }
        }
    }
}

@Composable
private fun Waveform(expanded: Boolean, modifier: Modifier) {
    Canvas(modifier.padding(top = if (expanded) 12.dp else 5.dp)) {
        drawLine(Color.White.copy(alpha = .15f), Offset(0f, size.height), Offset(size.width, size.height))
        val path =
            Path().apply {
                moveTo(0f, size.height * .70f)
                lineTo(size.width * .2f, size.height * .58f)
                lineTo(size.width * .38f, size.height * .42f)
                lineTo(size.width * .56f, size.height * .55f)
                lineTo(size.width * .76f, size.height * .25f)
                lineTo(size.width, size.height * .38f)
            }
        drawPath(
            path,
            Color.White.copy(alpha = .72f),
            style = Stroke(if (expanded) 2.5f else 1.5f, cap = StrokeCap.Round)
        )
    }
}

@Composable
private fun Vectorscope(expanded: Boolean, modifier: Modifier) {
    Canvas(modifier) {
        val radius = size.minDimension * if (expanded) .42f else .36f
        val center = Offset(size.width / 2, size.height / 2)
        drawCircle(Color.White.copy(alpha = .25f), radius, center, style = Stroke(1f))
        drawLine(
            Color.White.copy(alpha = .12f),
            Offset(center.x - radius, center.y),
            Offset(center.x + radius, center.y)
        )
        drawLine(
            Color.White.copy(alpha = .12f),
            Offset(center.x, center.y - radius),
            Offset(center.x, center.y + radius)
        )
        drawCircle(
            Color.White.copy(alpha = .68f),
            if (expanded) 6.dp.toPx() else 3.5.dp.toPx(),
            Offset(center.x + radius * .32f, center.y - radius * .28f)
        )
    }
}
