package com.rawr.camera.settings.model

import android.content.Context
import android.content.SharedPreferences
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue

/**
 * Rawr 17U fork: held sideways, the regrouped capture screen moves its controls to a panel beside the picture
 * (CaptureLayout landscapePanel, PanelPlace.sideways). With "Keep the bottom layout in landscape" on (Settings >
 * Viewfinder & controls), the controls stay under the picture as in portrait and only their labels turn (asked for by
 * KavasCr on Telegram). On by default.
 */
object LandscapeLayoutSettings {
    private var prefs: SharedPreferences? = null
    var keepBottomLayout by mutableStateOf(true)
        private set

    fun load(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_landscape_layout", Context.MODE_PRIVATE)
        prefs = p
        keepBottomLayout = p.getBoolean("keep_bottom", true)
    }

    fun update(value: Boolean) {
        keepBottomLayout = value
        prefs?.edit()?.putBoolean("keep_bottom", value)?.apply()
    }
}
