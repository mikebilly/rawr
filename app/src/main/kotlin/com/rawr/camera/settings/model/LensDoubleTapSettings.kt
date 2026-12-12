package com.rawr.camera.settings.model

import android.content.Context
import android.content.SharedPreferences
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue

/**
 * Rawr 17U fork: a double tap on the lens in use steps to its next variant (Settings > Viewfinder & controls), as
 * the Find X9 Ultra's stock camera does (asked for by iG0Lka). Off by default: with it on, a single tap on the lens in
 * use opens its variants about 0.3 s later, while a second tap is awaited.
 * singleTap (Paulo, Dec 8, also off by default): a single tap on the lens in use steps to its next variant at once and
 * the variants list no longer opens. The two are exclusive: turning one on turns the other off.
 */
object LensDoubleTapSettings {
    private var prefs: SharedPreferences? = null
    var enabled by mutableStateOf(false)
        private set
    var singleTap by mutableStateOf(false)
        private set

    fun load(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_lens_double_tap", Context.MODE_PRIVATE)
        prefs = p
        enabled = p.getBoolean("enabled", false)
        singleTap = p.getBoolean("single_tap", false)
    }

    fun update(value: Boolean) {
        enabled = value
        if (value) singleTap = false
        prefs?.edit()?.putBoolean("enabled", value)?.putBoolean("single_tap", singleTap)?.apply()
    }

    fun updateSingleTap(value: Boolean) {
        singleTap = value
        if (value) enabled = false
        prefs?.edit()?.putBoolean("single_tap", value)?.putBoolean("enabled", enabled)?.apply()
    }
}
