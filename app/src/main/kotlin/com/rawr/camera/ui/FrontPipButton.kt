package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.video.FrontPip

/**
 * Rawr 17U fork: the FRONT button beside the record button (Settings > Video > Front camera): OFF -> PIP -> DUAL, the
 * front camera in the video (FrontPip). Same box as the LOOK button; lit while the front camera is on. Not in RAW
 * video, and fixed while recording.
 */
@Composable
internal fun FrontPipButton(locked: Boolean, frontMain: Boolean = false, modifier: Modifier = Modifier) {
    val context = LocalContext.current
    remember { FrontPip.load(context) }
    if (!FrontPip.buttonEnabled) return
    val haptics = LocalCaptureHaptics.current
    val rawVideo = com.rawr.camera.video.VideoCodecSettings.codec == com.rawr.camera.video.VideoCodecSettings.Codec.Raw
    val mode = FrontPip.mode
    val on = mode != FrontPip.Mode.Off && !rawVideo
    // Not with the front camera as the main one: it cannot also be the box.
    val enabled = !locked && !rawVideo && !frontMain
    val dock = DockLayout.on
    val contentColor = when {
        dock && on -> Color.White
        dock && enabled -> DockLayout.Idle
        on -> CaptureColors.OnAccent
        enabled -> Color.White.copy(alpha = .7f)
        else -> Color.White.copy(alpha = .3f)
    }
    val shape = CapturePalette.shape()
    val boxed = on || CapturePalette.valueBackgrounds
    Box(
        modifier
            .size(52.dp)
            .then(
                if (dock) Modifier  // a cell of the Fn row: no outline
                else if (!boxed) Modifier else Modifier
                    .flatPanel(if (on) CaptureColors.Accent else CaptureFlat.fill(Color(0xFF141414)), shape)
                    .border(1.dp, if (on) CaptureColors.Accent else CaptureFlat.outline(Color(0xFF262626)), shape)
            )
            .testTag("capture_front_pip_button")
            .then(
                if (enabled) Modifier.captureCombinedClickable(shape = CapturePillRippleShape, role = Role.Button) {
                    haptics.selection()
                    FrontPip.cycle(context)
                } else Modifier
            )
            .semantics {
                contentDescription = "Front camera in the video: ${when {
                    rawVideo -> "not in RAW video"
                    frontMain -> "not with the front lens"
                    else -> mode.label
                }}." +
                    if (enabled) " Tap to change." else ""
            },
        contentAlignment = Alignment.Center
    ) {
        Column(
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.Center,
            modifier = Modifier.padding(horizontal = 4.dp, vertical = 3.dp).uprightWhenKept()
        ) {
            Text(tr("FRONT"), color = contentColor, fontFamily = CaptureMono, fontWeight = FontWeight.Bold,
                fontSize = 8.sp, lineHeight = 9.sp, letterSpacing = .3.sp, maxLines = 1)
            Text(tr(if (rawVideo) "-" else mode.label), color = contentColor, fontFamily = CaptureMono,
                fontWeight = FontWeight.Bold, fontSize = 12.sp, lineHeight = 14.sp, maxLines = 1)
        }
    }
}
