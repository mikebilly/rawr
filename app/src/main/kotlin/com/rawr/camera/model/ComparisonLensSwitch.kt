package com.rawr.camera.model

import android.content.Context
import androidx.compose.runtime.mutableStateOf

/**
 * Rawr 17U fork: Settings > Photo > Capture > Comparison Lenses (test). The 17 Ultra lenses the Q lenses replaced
 * (Dec 12 tests: 1x 50>25 against 1x 50>25 Q; Tele 200>50 against Tele 50MP Q, which gets the same quad from the
 * sensor's own 2x2 sum with Ed's Detail+ remosaic and less false colour) stay in the profile for whoever wants to
 * compare them, out of the lens bar unless this is on. Off by default.
 */
object ComparisonLensSwitch {
    private const val PREFS = "rawr_lenses"
    private const val KEY = "comparison_lenses"

    /** The lenses this switch shows, by profile lens id. */
    val lensIds: Set<String> = setOf("1x 50>25", "Tele 200>50", "Tele 200>25")

    // Snapshot state: the lens bar and the settings row redraw when it changes.
    private val state = mutableStateOf(false)
    val enabled: Boolean get() = state.value

    fun load(context: Context) {
        state.value = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, false)
    }

    fun set(context: Context, value: Boolean) {
        state.value = value
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY, value).apply()
    }

    fun isComparisonLens(id: String): Boolean = id in lensIds
}
