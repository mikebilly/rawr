package com.rawr.camera.settings.model

import android.content.Context
import android.content.SharedPreferences
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue

/**
 * Rawr 17U fork: how the video shutter reads (Settings > Video > Shutter as an angle). The choices are always the
 * native shutter angles; off (the default) they read as the speed each one gives at the current frame rate (1/48 at
 * 24 fps for 180°), on as the angle (asked for by itzdfplayer on Telegram).
 */
object VideoShutterDisplaySettings {
    private var prefs: SharedPreferences? = null
    var showAngle by mutableStateOf(false)
        private set

    fun load(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_video_shutter", Context.MODE_PRIVATE)
        prefs = p
        showAngle = p.getBoolean("show_angle", false)
    }

    fun update(value: Boolean) {
        showAngle = value
        prefs?.edit()?.putBoolean("show_angle", value)?.apply()
    }
}
