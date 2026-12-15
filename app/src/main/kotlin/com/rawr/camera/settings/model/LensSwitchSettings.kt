package com.rawr.camera.settings.model

import android.content.Context
import android.content.SharedPreferences
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Rawr 17U fork (Dec 15): how a lens switch runs, Settings > Capture > Lens switch. Kept across launches; the camera
 * reads it at each switch (NativeCameraController lensSwitchMode).
 */
object LensSwitchSettings {
    enum class Mode(val id: Int, val label: String, val detail: String) {
        Classic(0, "Classic", "Closes the lens, then opens the next: the viewfinder stops for about 0.6 s"),
        // A "seamless, close the old lens" mode (1) is gone: on the 17U the lens in use must restart after any close.
        Keep(2, "Seamless", "The lens you left keeps running, and the next one starts as the zoom nears it: switching between two lenses is instant, a third one blinks. Two lenses run at once, so it uses more battery"),
    }

    private var prefs: SharedPreferences? = null
    private val modeFlow = MutableStateFlow(Mode.Keep)
    val mode: StateFlow<Mode> = modeFlow.asStateFlow()

    fun load(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_lens_switch", Context.MODE_PRIVATE)
        prefs = p
        modeFlow.value = Mode.entries.firstOrNull { it.id == p.getInt("mode", Mode.Keep.id) } ?: Mode.Keep  // 1 -> Keep
    }

    fun set(mode: Mode) {
        modeFlow.value = mode
        prefs?.edit()?.putInt("mode", mode.id)?.apply()
    }
}
