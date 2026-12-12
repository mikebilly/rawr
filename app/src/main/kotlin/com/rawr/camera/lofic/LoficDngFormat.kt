package com.rawr.camera.lofic

import android.content.Context
import androidx.compose.runtime.mutableStateOf

/**
 * Rawr 17U fork: how LOFIC DNGs are written (Settings > Photo > Capture > LOFIC DNG as 16-bit float). Float, the
 * default from Dec 6 (asked by Anton Tretiakov, whose X17U LOFIC RAW specification the merge follows: the integer files
 * showed banding in the darkest parts): 16-bit float samples with a whole-number black and white level, the full range
 * of the merge. Off: Ed's layout of Dec 2 (16-bit integers, black 1024, white 65535).
 */
object LoficDngFormat {
    private const val PREFS = "rawr_lofic"
    private const val KEY = "dng_float"

    // Snapshot state: the settings row redraws when it changes.
    private val state = mutableStateOf(true)
    val float: Boolean get() = state.value

    fun load(context: Context) {
        state.value = isFloat(context)
    }

    /** Read from the preferences, for the writers (the LOFIC screen runs without the camera's start-up). */
    fun isFloat(context: Context): Boolean =
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, true)

    fun set(context: Context, value: Boolean) {
        state.value = value
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY, value).apply()
    }
}
