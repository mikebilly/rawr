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
        Classic(0, "Classic", "Closes the lens, then opens the next: the viewfinder stops for about 0.6 s. Turns camera 0 off on the 17 Ultra"),
        // A "seamless, close the old lens" mode (1) is gone: on the 17U the lens in use must restart after any close.
        Keep(2, "Seamless, two lenses", "On the 17 Ultra the rear lenses share one camera (camera 0): every switch is seamless and only the lens in use streams. Elsewhere the lens you left keeps running and the next one starts as the zoom nears it; two lenses run at once, so it uses more battery"),
        // Dec 15: the 17U runs its three rear lenses at once (dual-lens probe); opening one clicked and froze.
        KeepAll(3, "Seamless, all lenses", "On the 17 Ultra the rear lenses share one camera (camera 0): every switch is seamless and only the lens in use streams. Elsewhere every rear lens keeps running, as the stock camera's zoom does; three lenses run at once, so it uses the most battery"),
    }

    private var prefs: SharedPreferences? = null
    private val modeFlow = MutableStateFlow(Mode.KeepAll)
    val mode: StateFlow<Mode> = modeFlow.asStateFlow()

    fun load(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_lens_switch", Context.MODE_PRIVATE)
        prefs = p
        modeFlow.value = Mode.entries.firstOrNull { it.id == p.getInt("mode", Mode.KeepAll.id) } ?: Mode.Keep  // 1 -> Keep
    }

    fun set(mode: Mode) {
        modeFlow.value = mode
        prefs?.edit()?.putInt("mode", mode.id)?.apply()
    }
}
