package com.rawr.camera.ui

// Rawr 17U fork: Ed's top bar from his capture elements UI (#188, #193), used only by Original (CaptureLayout.kt).
// Classic, Studio and Minimal keep this fork's CaptureTopBar.

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.i18n.tr
import com.rawr.camera.ui.icons.outlined.AspectRatio
import com.rawr.camera.ui.icons.outlined.Settings
import com.rawr.camera.ui.icons.outlined.Timer
import com.rawr.camera.ui.icons.outlined.TimerOff
import com.rawr.camera.ui.icons.outlined.Visibility
import androidx.compose.material3.*
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.toggleableState
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.state.ToggleableState
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CancelSelfTimer
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CycleOutputFormat
import com.rawr.camera.architecture.CycleSelfTimer
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.settings.model.SelfTimer

@Composable
internal fun EdCaptureTopBar(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    onOpenSettings: () -> Unit,
    videoLocked: Boolean = false,
    onOpenMonitoring: () -> Unit,
    onOpenAspect: () -> Unit,
    controlsEnabled: Boolean = true
) {
    val haptics = LocalCaptureHaptics.current
    val font = CaptureLabelStyle.fontFamily
    Row(
        Modifier
            .fillMaxWidth()
            .background(Color.Black)
            .height(CaptureDimens.EdTopBarHeight),
        verticalAlignment = Alignment.CenterVertically
    ) {
        if (state.captureMode == CaptureMode.Video) {
            TopBarSlot {
                TextButton(
                    onClick = { haptics.selection(); dispatch(com.rawr.camera.architecture.ToggleVideoLog) },
                    enabled = controlsEnabled && !videoLocked,
                    modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_VIDEO_LOG)
                        .semantics {
                            contentDescription = "LOG recording"
                            role = Role.Switch
                            toggleableState = ToggleableState(state.videoLogEnabled)
                        },
                    contentPadding = PaddingValues(0.dp)
                ) {
                    Text("LOG", fontFamily = font, fontSize = 12.sp, fontWeight = FontWeight.Bold,
                        color = if (state.videoLogEnabled) CaptureColors.Accent else CaptureColors.Muted,
                        modifier = Modifier.uprightInLandscape(state.orientation))
                }
            }
        } else {
            TopBarSlot {
                // A DNG-only (200 MP) lens pins the button to DNG; the saved choice returns on other lenses.
                val dngOnly = state.capabilities.dngOnly
                val format = com.rawr.camera.model.CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled, dngOnly)
                TextButton(
                    onClick = {
                        haptics.selection()
                        dispatch(CycleOutputFormat)
                    },
                    enabled = controlsEnabled && !dngOnly,
                    modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_JPEG)
                        .semantics {
                            contentDescription = if (dngOnly) "Output format: DNG only on this lens"
                            else "Output format: ${format.label}. Tap to cycle formats"
                        },
                    contentPadding = PaddingValues(0.dp)
                ) {
                    Text(
                        when (format) {
                            com.rawr.camera.model.CaptureOutputFormat.Dng -> "DNG"
                            com.rawr.camera.model.CaptureOutputFormat.DngAndJpeg -> "DNG +\nJPEG"
                            com.rawr.camera.model.CaptureOutputFormat.Jpeg -> "JPEG"
                        },
                        textAlign = androidx.compose.ui.text.style.TextAlign.Center,
                        lineHeight = 13.sp,
                        color = CaptureColors.Accent,
                        fontFamily = font,
                        fontSize = 12.sp,
                        fontWeight = FontWeight.Bold,
                        modifier = Modifier.uprightInLandscape(state.orientation)
                    )
                }
            }
        }
        TopBarSlot {
            SelfTimerTopBarChoice(state, dispatch, enabled = controlsEnabled, font = font)
        }
        TopBarSlot { AspectTopBarButton(state, onOpenAspect, controlsEnabled && !videoLocked, font) }
        TopBarSlot {
            IconToggleButton(
                checked = state.monitorPanelOpen || state.armedOverlays.isNotEmpty() ||
                    state.falseColorManual || state.activeScopes.isNotEmpty(),
                onCheckedChange = {
                    haptics.selection()
                    onOpenMonitoring()
                },
                enabled = controlsEnabled,
                modifier = Modifier.testTag(CaptureTestTags.TOPBAR_MONITOR)
                    .semantics { contentDescription = "Monitoring and overlays" },
                colors =
                    IconButtonDefaults.iconToggleButtonColors(
                        contentColor = CaptureColors.Muted,
                        checkedContentColor = CaptureColors.Accent
                    )
            ) {
                Icon(
                    Icons.Outlined.Visibility,
                    contentDescription = null,
                    modifier = Modifier.size(24.dp).uprightInLandscape(state.orientation)
                )
            }
        }
        TopBarSlot {
            IconButton(
                enabled = controlsEnabled && !videoLocked,
                onClick = {
                    haptics.selection()
                    onOpenSettings()
                },
                modifier = Modifier.testTag(CaptureTestTags.TOPBAR_SETTINGS)
                    .semantics { contentDescription = "Open Settings" },
                colors = IconButtonDefaults.iconButtonColors(contentColor = CaptureColors.Muted.copy(alpha = .82f))
            ) {
                Icon(
                    Icons.Outlined.Settings,
                    contentDescription = null,
                    modifier = Modifier.size(23.dp).uprightInLandscape(state.orientation)
                )
            }
        }
    }
}

/**
 * Self-timer slot, immediately left of white balance in both modes. Cycles
 * Off → 3s → 5s → 10s; while a countdown runs it shows the remaining whole
 * seconds and a tap cancels instead of cycling.
 */
@Composable
private fun SelfTimerTopBarChoice(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    enabled: Boolean,
    font: androidx.compose.ui.text.font.FontFamily?
) {
    val haptics = LocalCaptureHaptics.current
    val remaining = state.selfTimerRemainingMs
    val counting = remaining != null
    val label = if (counting) {
        "${((remaining + 999) / 1000).toInt().coerceAtLeast(1)}s"
    } else {
        state.selfTimer.shortLabel
    }
    val armed = counting || state.selfTimer != SelfTimer.Off
    val description = if (counting) {
        "Self timer counting down $label. Tap to cancel."
    } else {
        "Self timer ${state.selfTimer.label}. Tap to change."
    }
    TextButton(
        onClick = {
            haptics.selection()
            dispatch(if (counting) CancelSelfTimer else CycleSelfTimer)
        },
        enabled = enabled,
        modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_SELF_TIMER)
            .semantics { contentDescription = description },
        contentPadding = PaddingValues(0.dp)
    ) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Icon(
                if (armed) Icons.Outlined.Timer else Icons.Outlined.TimerOff,
                contentDescription = null,
                tint = if (armed) CaptureColors.Accent else CaptureColors.Muted,
                modifier = Modifier.size(22.dp).uprightInLandscape(state.orientation)
            )
            Text(
                label,
                color = if (armed) CaptureColors.Accent else CaptureColors.Muted,
                fontFamily = font,
                fontSize = 9.sp,
                lineHeight = 10.sp,
                fontWeight = FontWeight.Bold,
                maxLines = 1,
                modifier = Modifier.uprightInLandscape(state.orientation)
            )
        }
    }
}

/** Photo aspect ratio (JPEG crop) or the video aspect ratio; opens the aspect palette. */
@Composable
private fun AspectTopBarButton(
    state: CaptureUiState,
    onOpen: () -> Unit,
    enabled: Boolean,
    font: androidx.compose.ui.text.font.FontFamily?
) {
    val haptics = LocalCaptureHaptics.current
    val video = state.captureMode == CaptureMode.Video
    val label = if (video) state.videoAspect.shortLabel else state.photoAspect.shortLabel
    val cropped = if (video) state.videoAspect != com.rawr.camera.video.VideoAspect.Native
    else state.photoAspect != com.rawr.camera.model.PhotoAspect.Native
    TextButton(
        onClick = { haptics.selection(); onOpen() },
        enabled = enabled,
        modifier = Modifier.size(48.dp).testTag(CaptureTestTags.TOPBAR_ASPECT)
            .semantics {
                contentDescription = if (video) "Video aspect ratio $label. Tap to choose."
                else "Photo aspect ratio $label, applied to the JPEG only. Tap to choose."
            },
        contentPadding = PaddingValues(0.dp)
    ) {
        Column(horizontalAlignment = Alignment.CenterHorizontally) {
            Icon(
                Icons.Outlined.AspectRatio,
                contentDescription = null,
                tint = if (cropped) CaptureColors.Accent else CaptureColors.Muted,
                modifier = Modifier.size(22.dp).uprightInLandscape(state.orientation)
            )
            Text(
                tr(label.uppercase()),
                color = if (cropped) CaptureColors.Accent else CaptureColors.Muted,
                fontFamily = font,
                fontSize = 9.sp,
                lineHeight = 10.sp,
                fontWeight = FontWeight.Bold,
                maxLines = 1,
                modifier = Modifier.uprightInLandscape(state.orientation)
            )
        }
    }
}

@Composable
private fun RowScope.TopBarSlot(content: @Composable () -> Unit) {    Box(
        Modifier.weight(1f).fillMaxHeight(),
        contentAlignment = Alignment.Center
    ) {
        content()
    }
}
