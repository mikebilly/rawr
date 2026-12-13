package com.rawr.camera.ui

import androidx.compose.material3.MaterialTheme
import android.net.Uri
import androidx.compose.foundation.layout.*
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CaptureFilmEvent
import com.rawr.camera.architecture.CaptureQuickEvent
import com.rawr.camera.model.ViewfinderQuickState
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.FilmSimQuickState
import com.rawr.camera.model.RenderProfileQuickState
import com.rawr.camera.model.monitorProjection
import com.rawr.camera.ui.controls.VideoControlState

@Composable
fun CaptureScreen(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    modifier: Modifier = Modifier,
    preview: CapturePreview = CapturePreview(),
    monitor: @Composable () -> Unit = {
        if (DockLayout.edUi) com.rawr.camera.ui.viewfinder.ExposureMonitor(state.monitorProjection())
        else ExposureMonitor(state.monitorProjection())
    },
    renderProfiles: RenderProfileQuickState = RenderProfileQuickState(),
    onSelectRenderProfile: (com.rawr.camera.model.RenderProfileSelection) -> Unit = {},
    onOpenSettings: () -> Unit = {},
    latestImageUri: Uri? = null,
    onOpenLatestImage: () -> Unit = {},
    onOpenRenderer: () -> Unit = {},
    onOpenFilmSimSettings: () -> Unit = {},
    onOpenMultiframeSettings: () -> Unit = {},
    onOpenLensSettings: (String) -> Unit = {},
    filmQuick: FilmSimQuickState? = null,
    onFilmEvent: (CaptureFilmEvent) -> Unit = {},
    quick: ViewfinderQuickState = ViewfinderQuickState(),
    onQuickEvent: (CaptureQuickEvent) -> Unit = {},
    videoControls: VideoControlState = VideoControlState(),
    onToggleVideoRecording: () -> Unit = {}
) {
    val haptics = rememberCaptureHaptics()
    // Rawr 17U fork: the density as the system gives it, for Ed's screen (CaptureScaleProvider, #193) under the fixed
    // font scale the fork's screens use.
    val systemDensity = androidx.compose.ui.platform.LocalDensity.current
    val controlHelp = remember { ControlHelpState() }
    // Rawr 17U fork: Original is Ed's own capture screen (#188) with his glow colour as the accent; Classic, Studio
    // and Minimal keep this fork's screens and colours (DockLayout).
    val edUi = DockLayout.edUi
    val accent = Color(quick.arrangement.glow.argb)
    androidx.compose.runtime.SideEffect { CaptureColors.edAccent.value = if (edUi) accent else null }
    CompositionLocalProvider(
        LocalControlSurfaceStyle provides state.controlSurfaceStyle,
        LocalCaptureHaptics provides haptics,
        LocalControlHelp provides controlHelp,
        LocalCaptureAccent provides (if (edUi) accent else CaptureColors.Accent),
        LocalGlowStyle provides quick.arrangement.glowStyle,
        // The capture screen is a fixed instrument layout: system font size would push labels out of their
        // buttons ("RAWR …", "PARA"). Settings and dialogs keep following it.
        androidx.compose.ui.platform.LocalDensity provides androidx.compose.ui.unit.Density(
            androidx.compose.ui.platform.LocalDensity.current.density,
            fontScale = 1f
        )
    ) {
        CaptureStateHaptics(state)
        val layoutModifier = Modifier
            .fillMaxSize()
            // Full screen (DockLayout.fullscreen): the status bar is hidden; its strip stays, as the room
            // around the front camera's hole.
            .then(
                if (DockLayout.fullscreen) Modifier.windowInsetsPadding(
                    androidx.compose.foundation.layout.WindowInsets.displayCutout
                        .only(androidx.compose.foundation.layout.WindowInsetsSides.Top)
                ) else Modifier.statusBarsPadding()
            )
            .navigationBarsPadding()
        if (edUi) {
            // Ed's screen as he ships it (CaptureLayout.kt); Material parts (menus, switches) take his accent too.
            ForkCaptureEffects(state, videoControls, dispatch)
            CompositionLocalProvider(androidx.compose.ui.platform.LocalDensity provides systemDensity) {
            CaptureScaleProvider {
            MaterialTheme(colorScheme = MaterialTheme.colorScheme.copy(primary = accent, secondary = CaptureColors.AccentSoft)) {
                Surface(modifier.fillMaxSize(), color = Color.Black) {
                    PhysicalCaptureLayout(
                        // The lens rail as the fork's: the LOFIC lens only when switched on, no fixed tele twins.
                        state = state.copy(capabilities = state.capabilities.copy(
                            lenses = com.rawr.camera.model.TeleOpticalZoom.visibleLenses(state.capabilities.lenses))),
                        dispatch = dispatch, preview = preview, monitor = monitor,
                        renderProfiles = renderProfiles, onSelectRenderProfile = onSelectRenderProfile,
                        onOpenSettings = onOpenSettings, latestImageUri = latestImageUri,
                        onOpenLatestImage = onOpenLatestImage, onOpenRenderer = onOpenRenderer,
                        onOpenFilmSimSettings = onOpenFilmSimSettings,
                        onOpenMultiframeSettings = onOpenMultiframeSettings, onOpenLensSettings = onOpenLensSettings,
                        filmQuick = filmQuick, onFilmEvent = onFilmEvent, quick = quick, onQuickEvent = onQuickEvent,
                        videoControls = videoControls, onToggleVideoRecording = onToggleVideoRecording,
                        modifier = layoutModifier
                    )
                    FirstRunChooser()
                }
            }
            }
            }
        } else {
        Surface(modifier.fillMaxSize(), color = CaptureColors.Background) {
            ClassicCaptureLayout(
                state = state,
                dispatch = dispatch,
                preview = preview,
                monitor = monitor,
                renderProfiles = renderProfiles,
                onSelectRenderProfile = onSelectRenderProfile,
                onOpenSettings = onOpenSettings,
                latestImageUri = latestImageUri,
                onOpenLatestImage = onOpenLatestImage,
                onOpenRenderer = onOpenRenderer,
                onOpenFilmSimSettings = onOpenFilmSimSettings,
                onOpenMultiframeSettings = onOpenMultiframeSettings,
                onOpenLensSettings = onOpenLensSettings,
                filmQuick = filmQuick,
                onFilmEvent = onFilmEvent,
                quick = quick,
                onQuickEvent = onQuickEvent,
                videoControls = videoControls,
                onToggleVideoRecording = onToggleVideoRecording,
                modifier = layoutModifier
            )
            // Rawr 17U fork: the first start's choice of capture screen and colour, over the live screen.
            FirstRunChooser()
            EditHint()
        }
        }
    }
}
