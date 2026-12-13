package com.rawr.camera.ui

import android.content.Context
import android.content.SharedPreferences
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.unit.dp

/** Theme presets: LEICA is today's palette; the others only swap the two accents. */
internal enum class ThemePreset(val label: String, val accent: Long, val accentSoft: Long) {
    Leica("LEICA", 0xFFE2001A, 0xFFFF4D5E),
    // Rawr 17U fork: the new layout's first red, warmer and softer than LEICA (Paulo, Dec 8).
    Ember("EMBER", 0xFFE5483F, 0xFFFF7A70),
    Mono("MONO", 0xFFEDEDED, 0xFFBDBDBD),
    Steel("STEEL", 0xFF7F9BB3, 0xFFA9BED0),
    Sage("SAGE", 0xFF8FA88A, 0xFFB3C7AE),
    // Rawr 17U fork: the new layout's tones, now themes for both layouts (Layout > Colours).
    Amber("AMBER", 0xFFF2A33A, 0xFFF7C27A),
    Green("GREEN", 0xFF7FD38B, 0xFFA8E2B0),
    Blue("BLUE", 0xFF6FB1FF, 0xFF9CCBFF),
    Custom("CUSTOM", 0xFFE2001A, 0xFFFF4D5E)
}

/** Button corner style: SQUARE is today's Leica look. */
internal enum class ButtonShapeStyle(val label: String) { Square("Square"), Rounded("Rounded"), Pill("Pill") }

/** Rawr 17U fork: the surfaces of the capture screen's controls (CaptureFlat). */
internal enum class SurfaceStyle(val label: String, val description: String) {
    Matte("Matte", "Flat neutral grey, no edge"),
    MatteDark("Matte dark", "The same, darker"),
    Glass("Glass", "Lighter at the top, with a lit edge")
}

/** Editable theme colours; neutrals default to the Leica greys. */
internal enum class ThemeColor(val label: String, val description: String, val leica: Long) {
    Accent("Accent", "Selected buttons, outlines, sliders", 0xFFE2001A),
    AccentSoft("Accent soft", "Changed values, the • dot", 0xFFFF4D5E),
    Background("Background", "Behind the controls", 0xFF000000),
    Panel("Panel", "Strip cards, quick panel", 0xFF111111),
    Chip("Chip", "Buttons and tiles", 0xFF1E1E1E),
    TextSecondary("Text secondary", "Section titles, hints", 0xFFA6A6A6)
}

/**
 * Process-wide theme state read by [CaptureColors]. Snapshot state, so every screen recomposes when it changes
 * (Settings and the viewfinder share one process). Kept in its own SharedPreferences so it is ready synchronously
 * before the first frame of any activity.
 */
internal object CapturePalette {
    private var prefs: SharedPreferences? = null
    // EMBER by default (Paulo, Dec 8).
    var preset by mutableStateOf(ThemePreset.Ember)
        private set
    private val overrides = mutableStateMapOf<ThemeColor, Color>()
    var buttonShape by mutableStateOf(ButtonShapeStyle.Square)
        private set
    /** Boxes behind viewfinder values and buttons ("ornaments"); off = text with shadow only. */
    var valueBackgrounds by mutableStateOf(true)
        private set
    /** Scale under the big readout while a value is dragged. */
    var dragScale by mutableStateOf(true)
        private set
    /** A single tap on ISO/SS/EV/WB/focus opens a horizontal slider bar above the row. */
    var tapSliderBar by mutableStateOf(true)
        private set
    /** Surfaces of the capture screen's controls (Settings › Control Style › Surfaces). */
    var surface by mutableStateOf(SurfaceStyle.MatteDark)
        private set

    /** Corner shape for viewfinder buttons; [squareRadius] is the control's own radius in SQUARE. */
    fun shape(squareRadius: androidx.compose.ui.unit.Dp = 10.dp): androidx.compose.ui.graphics.Shape = when (buttonShape) {
        ButtonShapeStyle.Square -> RoundedCornerShape(squareRadius)
        ButtonShapeStyle.Rounded -> RoundedCornerShape(maxOf(squareRadius, 16.dp))
        ButtonShapeStyle.Pill -> RoundedCornerShape(percent = 50)
    }

    /** Corner radius (px) matching [shape] for code that draws its own outline. */
    fun cornerPx(squarePx: Float, roundedPx: Float, minDimensionPx: Float): Float = when (buttonShape) {
        ButtonShapeStyle.Square -> squarePx
        ButtonShapeStyle.Rounded -> maxOf(squarePx, roundedPx).coerceAtMost(minDimensionPx / 2f)
        ButtonShapeStyle.Pill -> minDimensionPx / 2f
    }

    fun updateButtonShape(v: ButtonShapeStyle) { buttonShape = v; save() }
    fun updateValueBackgrounds(v: Boolean) { valueBackgrounds = v; save() }
    fun updateDragScale(v: Boolean) { dragScale = v; save() }
    fun updateTapSliderBar(v: Boolean) { tapSliderBar = v; save() }
    fun updateSurface(v: SurfaceStyle) { surface = v; save() }

    fun color(c: ThemeColor): Color = overrides[c] ?: Color(defaultFor(preset, c))

    fun defaultFor(p: ThemePreset, c: ThemeColor): Long = when (c) {
        ThemeColor.Accent -> p.accent
        ThemeColor.AccentSoft -> p.accentSoft
        else -> c.leica
    }

    fun init(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_theme", Context.MODE_PRIVATE)
        prefs = p
        preset = p.getString(KEY_PRESET, null)?.let { name -> ThemePreset.entries.firstOrNull { it.name == name } }
            ?: ThemePreset.Ember
        buttonShape = p.getString(KEY_SHAPE, null)?.let { n -> ButtonShapeStyle.entries.firstOrNull { it.name == n } }
            ?: ButtonShapeStyle.Square
        valueBackgrounds = p.getBoolean(KEY_BACKGROUNDS, true)
        dragScale = p.getBoolean(KEY_DRAG_SCALE, true)
        tapSliderBar = p.getBoolean(KEY_TAP_BAR, true)
        surface = p.getString(KEY_SURFACE, null)?.let { n -> SurfaceStyle.entries.firstOrNull { it.name == n } }
            ?: SurfaceStyle.MatteDark
        overrides.clear()
        p.getString(KEY_COLORS, null).orEmpty().split(',').forEach { entry ->
            val (name, hex) = entry.split('=').takeIf { it.size == 2 } ?: return@forEach
            val key = ThemeColor.entries.firstOrNull { it.name == name } ?: return@forEach
            hex.toLongOrNull(16)?.let { overrides[key] = Color(it or 0xFF000000) }
        }
    }

    /** A preset replaces every colour; CUSTOM keeps the current colours as its starting point. */
    fun selectPreset(p: ThemePreset) {
        if (p == ThemePreset.Custom) {
            ThemeColor.entries.forEach { c -> overrides[c] = color(c) }
        } else {
            overrides.clear()
        }
        preset = p
        save()
    }

    /** Editing a colour makes the theme CUSTOM. */
    fun setColor(c: ThemeColor, value: Color) {
        if (preset != ThemePreset.Custom) ThemeColor.entries.forEach { overrides.putIfAbsent(it, color(it)) }
        overrides[c] = value
        preset = ThemePreset.Custom
        save()
    }

    fun reset() = selectPreset(ThemePreset.Ember)

    private fun save() {
        val p = prefs ?: return
        p.edit()
            .putString(KEY_PRESET, preset.name)
            .putString(KEY_SHAPE, buttonShape.name)
            .putBoolean(KEY_BACKGROUNDS, valueBackgrounds)
            .putBoolean(KEY_DRAG_SCALE, dragScale)
            .putBoolean(KEY_TAP_BAR, tapSliderBar)
            .putString(KEY_SURFACE, surface.name)
            .putString(KEY_COLORS, overrides.entries.joinToString(",") { (k, v) ->
                k.name + "=" + "%08X".format(v.toArgb())
            })
            .apply()
    }

    fun hex(color: Color): String = "%06X".format(color.toArgb() and 0xFFFFFF)

    /** "#RRGGBB" or "RRGGBB" → opaque colour, null if invalid. */
    fun parseHex(text: String): Color? {
        val t = text.trim().removePrefix("#")
        if (t.length != 6) return null
        return t.toLongOrNull(16)?.let { Color(it or 0xFF000000) }
    }

    private const val KEY_PRESET = "preset"
    private const val KEY_COLORS = "colors"
    private const val KEY_SHAPE = "button_shape"
    private const val KEY_BACKGROUNDS = "value_backgrounds"
    private const val KEY_DRAG_SCALE = "drag_scale"
    private const val KEY_TAP_BAR = "tap_slider_bar"
    private const val KEY_SURFACE = "surface"
}
