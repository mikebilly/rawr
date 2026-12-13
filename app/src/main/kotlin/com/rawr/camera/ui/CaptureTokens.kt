package com.rawr.camera.ui

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.runtime.Composable
import androidx.compose.runtime.ReadOnlyComposable
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.graphics.lerp
import com.rawr.camera.model.GlowColor
import com.rawr.camera.model.GlowStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp

// Leica palette (matches Tele Zoom) by default: pure black, neutral greys, Leica red as the only accent.
// Accent and the main neutrals come from the user theme (CapturePalette, Settings › Control Style).
/**
 * The accent colour of the capture screen: what is on, selected, changed or glowing. The user picks it in
 * Customize ([GlowColor]); the capture screen provides it, and screens that don't get the default.
 */
internal val LocalGlowStyle = staticCompositionLocalOf { GlowStyle.Soft }
internal val LocalCaptureAccent = staticCompositionLocalOf { Color(GlowColor.Ember.argb) }

internal object CaptureColors {
    // Rawr 17U fork, matte look (CaptureFlat): charcoal instead of black behind the controls, unless the user
    // picked a background colour of their own.
    val Background: Color
        get() = CapturePalette.color(ThemeColor.Background).let { if (CaptureFlat.on && it == Color.Black) CaptureFlat.Ground else it }
    val Surface: Color get() = if (CaptureFlat.on) CaptureFlat.Ground else Color(0xFF080808)
    val Panel: Color get() = CapturePalette.color(ThemeColor.Panel)
    // Rawr 17U fork, dock layout: its tone (DockLayout) is the accent of everything on the capture screen - the
    // sheets, the chips, the tapes - so nothing keeps the theme's colour beside it. Recording stays Danger.
    // Original (Ed's capture elements UI, #188): his glow colour, picked in Customize (CaptureScreen sets it).
    val Accent: Color get() = if (DockLayout.on) DockLayout.AccentText
        else edAccent.value ?: CapturePalette.color(ThemeColor.Accent)
    // Values changed from default / selected: a lighter Leica red that stays readable as small text on black.
    val AccentSoft: Color get() = if (DockLayout.on) DockLayout.AccentText
        else edAccent.value?.let { lerp(it, Color.White, .62f) } ?: CapturePalette.color(ThemeColor.AccentSoft)
    /** Ed's glow colour while his capture screen (Original) is shown; null on Classic, Studio and Minimal. */
    val edAccent = androidx.compose.runtime.mutableStateOf<Color?>(null)
    val Chip: Color get() = CapturePalette.color(ThemeColor.Chip)
    val Outline = Color(0xFF2A2A2A)
    val TextSecondary: Color get() = CapturePalette.color(ThemeColor.TextSecondary)
    val Danger = Color(0xFFFF6961)
    val Success = Color(0xFF65D17A)
    val KeyFill = Color(0xFF0B0C0D)

    val GlassTop = Color(0xFF181818).copy(alpha = .42f)
    val GlassMiddle = Color(0xFF0A0A0A).copy(alpha = .76f)
    val GlassBottom = Color(0xFF030303).copy(alpha = .88f)
    val GlassBorderActive: Color get() = Accent.copy(alpha = .30f)
    /** Text/icons on a filled accent: black on light accents (MONO, SAGE), white on dark ones (LEICA red). */
    val OnAccent: Color get() = if (Accent.luminance() > .5f) Color.Black else Color.White
    // Rawr 17U fork: neutral on a dark accent (was a fixed pink, also on the Steel and Sage accents).
    val OnAccentSoft: Color get() = if (Accent.luminance() > .5f) Color.Black.copy(alpha = .65f) else Color.White.copy(alpha = .78f)
    val ViewfinderPanel = Color(0xFF080808).copy(alpha = .66f)

    val Line = Color.White.copy(alpha = .085f)
    val StrongLine = Color.White.copy(alpha = .14f)
    val Muted = Color.White.copy(alpha = .46f)
}

/**
 * Rawr 17U fork, regrouped capture screen (ValuesBelowPicture): flat controls - one dark fill and no outline on the
 * value tiles, lens buttons, the buttons beside the shutter and the mode strip; the theme colour fills what is on.
 */
internal object CaptureFlat {
    val on: Boolean get() = ValuesBelowPicture.enabled

    // Rawr 17U fork, matte look: three surfaces to choose from (Settings › Control Style › Surfaces). MATTE: one flat
    // neutral grey per level, no edge, the panels a clear step lighter than the ground. MATTE DARK: the same, darker.
    // GLASS (the first pass): a slight fall from top to bottom, a hairline lit at the top, a cool cast.
    private val style: SurfaceStyle get() = CapturePalette.surface
    private val glass: Boolean get() = style == SurfaceStyle.Glass

    val Ground: Color get() = when (style) {
        SurfaceStyle.Matte -> Color(0xFF1C1C1C)
        SurfaceStyle.MatteDark -> Color(0xFF141414)
        SurfaceStyle.Glass -> Color(0xFF0E0F11)
    }
    val Fill: Color get() = when (style) {
        SurfaceStyle.Matte -> Color(0xFF2A2A2A)
        SurfaceStyle.MatteDark -> Color(0xFF222222)
        SurfaceStyle.Glass -> Color(0xFF1A1B1F)
    }
    private val FillTop = Color(0xFF1F2024)
    private val FillBottom = Color(0xFF16171A)
    val text: Color get() = if (!on) Color.White else if (glass) Color(0xFFECE9E2) else Color(0xFFEDEDED)
    fun fill(before: Color): Color = if (on) Fill else before
    fun outline(before: Color): Color = if (on) Color.Transparent else before
    fun brush(overPicture: Boolean = false): Brush = when {
        glass && overPicture -> Brush.verticalGradient(listOf(FillTop.copy(alpha = .86f), FillBottom.copy(alpha = .86f)))
        glass -> Brush.verticalGradient(listOf(FillTop, FillBottom))
        overPicture -> SolidColor(Fill.copy(alpha = .88f))
        else -> SolidColor(Fill)
    }
    /** GLASS only: a hairline lighter at the top, the edge of frosted glass. */
    val edge: Brush? get() =
        if (glass) Brush.verticalGradient(listOf(Color.White.copy(alpha = .11f), Color.White.copy(alpha = .03f))) else null
    /** Backing of what opens over the picture (film and look sheets, value tape): the ground, not black. */
    val sheet: Color get() = if (on) Ground.copy(alpha = if (glass) .70f else .82f) else Color.Black.copy(alpha = .62f)
}

/** Background of a control: the matte panel when [color] is the flat fill, the plain colour otherwise (accent, old look). */
internal fun Modifier.flatPanel(color: Color, shape: Shape = RectangleShape, overPicture: Boolean = false): Modifier =
    if (CaptureFlat.on && color == CaptureFlat.Fill) {
        background(CaptureFlat.brush(overPicture), shape).let { m -> CaptureFlat.edge?.let { m.border(.75.dp, it, shape) } ?: m }
    } else {
        background(color, shape)
    }

/** Backing of a sheet over the picture, with the same hairline as the panels in the matte look. */
internal fun Modifier.flatSheet(shape: Shape, before: Color = Color.Black.copy(alpha = .62f)): Modifier =
    if (CaptureFlat.on) {
        background(CaptureFlat.sheet, shape).let { m -> CaptureFlat.edge?.let { m.border(.75.dp, it, shape) } ?: m }
    } else {
        background(before, shape)
    }


internal object CaptureDimens {
    val TopBarHeight = 48.dp
    val MonitorHeight = 22.dp
    val VideoControlsClassicHeight = 174.dp
    // Lens 30 + compact shutter row 78 + video record row 62.
    val CompactVideoControlsMinimumHeight = 170.dp
    val VideoRecordRowHeight = 62.dp
    val VideoMonitorBottomInset = 6.dp
    // Rawr 17U fork: Ed's capture screen (Original, #193) has its own bar and monitor strip heights; Classic,
    // Studio and Minimal keep theirs above.
    val EdTopBarHeight = 44.dp
    val EdMonitorHeight = 12.dp
    val QuickRowHeight = 38.dp
    val ExposureControlHeight = QuickRowHeight
    val ViewfinderHorizontalPadding = 12.dp
    val ViewfinderBottomPadding = 10.dp
    val ControlGap = 6.dp
    /** White STOP square inside the record ring while recording. */
    val VideoStopInner = 30.dp
    val Thumbnail = 48.dp
    val ScopeCompactWidth = 112.dp
    val ScopeCompactHeight = 84.dp

    // Shared compact top-bar palette geometry. COLOR RENDER and MONITORING use
    // the same shell so tuning one does not silently diverge from the other.
    val TopBarPalettePortraitWidth = 300.dp
    val TopBarPaletteLandscapeWidth = 250.dp
    val TopBarPaletteBodyHeight = 128.dp
    val TopBarPaletteProfileViewportHeight = 108.dp
    val TopBarPaletteTabHeight = 20.dp
    val TopBarPaletteMajorChoiceHeight = 32.dp
    val TopBarPaletteMinorChoiceHeight = 27.dp
    val TopBarPaletteSplitGap = 8.dp
    val TopBarPaletteInnerGap = 4.dp

    // Placement belongs to the viewfinder composition because it is relative to
    // scopes and exposure controls, not to the palette content itself.
    val TopBarPalettePortraitBottomPadding = 88.dp
    // A plain margin from the start edge: the panel's landscape box is now the box it draws in,
    // so this no longer has to pull back the unturned box's overhang.
    val TopBarPaletteLandscapeStartOffset = 12.dp
    val TopBarPaletteLandscapeCrossOffset = 12.dp

    val ExposureMinorTickHeight = 6.dp
    val ExposureMajorTickHeight = 10.dp
    val ExposureHorizontalInset = 12.dp
    val ExposureCenterGap = 62.dp
    val ExposureRailCenterY = 19.dp
    val ExposureIndexTop = 2.dp
    val ExposureIndexTopEnd = 6.dp
    val ExposureIndexBottomStart = 32.dp
    val ExposureIndexBottom = 36.dp
    val ExposureDetentSpacing = 24.dp
    val GlassControlRadius = 11.dp

    // Classic, Studio and Minimal (this fork's screens) still use these; Ed's #188 renamed them for his.
    val ShutterOuter = 70.dp
    val ShutterInner = 60.dp
    val ExposureCornerRadius = 11.dp
    // V2 compact button strip between ExposureMonitor and the shutter row.
    // Two-line stacked height: value above, icon + label below.
    val CompactParamRowHeight = 30.dp
    val CompactParamTwoLineHeight = 46.dp
    val CompactParamRowEdgeInset = 8.dp
    val CompactParamColumnWeights = listOf(1f, 1f, 1f, 1.15f, 1f)
    val CompactParamRadius = 12.dp
    val CompactPillHeight = 48.dp
    // Viewfinder param row (ISO · SS · EV · WB · AF): value above, label below.
    val ParamRowHeight = 46.dp
    val ParamRowEdgeInset = 8.dp
    val ParamColumnWeights = listOf(1f, 1f, 1f, 1.15f, 1f)
    val ParamRadius = 12.dp
    val PillHeight = 48.dp
    val CompactPillMinWidth = 56.dp
}

// Rawr 17U fork: with the regrouped capture screen (ValuesBelowPicture) the capture texts are set in the system
// sans-serif, whose figures are of one width too; the monospace face otherwise, as before.
internal val CaptureMono: FontFamily
    get() = if (ValuesBelowPicture.enabled) FontFamily.SansSerif else FontFamily.Monospace
