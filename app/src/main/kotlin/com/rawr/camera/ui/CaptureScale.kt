package com.rawr.camera.ui

import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.Density

/** The width, in dp, the capture layout is drawn for: the viewfinder, tray and footer are tuned to it. */
internal const val DesignWidthDp = 384f

/** Text in the tray sits in fixed-height boxes, so the system font scale is not followed beyond this. */
internal const val TrayFontScaleCap = 1.15f

/** The font scale the user set; the drawers, which scroll, keep following it. */
internal val LocalUserFontScale = staticCompositionLocalOf { 1f }

/**
 * Draws the capture screen for [DesignWidthDp]. A larger Display size leaves fewer dp across, which would shrink the
 * viewfinder and overflow the rows, so a narrower screen scales its density down to the design width instead (a wider
 * one is left alone and its spare room goes to the gaps). Font scale is capped for the same reason; [UserFontScale]
 * restores it inside the drawers.
 */
@Composable
internal fun CaptureScaleProvider(content: @Composable () -> Unit) {
    val system = LocalDensity.current
    val widthDp = LocalConfiguration.current.screenWidthDp.toFloat()
    val fit = (widthDp / DesignWidthDp).coerceIn(.5f, 1f)
    CompositionLocalProvider(
        LocalDensity provides Density(system.density * fit, minOf(system.fontScale, TrayFontScaleCap)),
        LocalUserFontScale provides system.fontScale,
        content = content
    )
}

/** Gives text inside a drawer the user's own font scale back. */
@Composable
internal fun UserFontScale(content: @Composable () -> Unit) {
    val density = LocalDensity.current
    CompositionLocalProvider(
        LocalDensity provides Density(density.density, LocalUserFontScale.current),
        content = content
    )
}
