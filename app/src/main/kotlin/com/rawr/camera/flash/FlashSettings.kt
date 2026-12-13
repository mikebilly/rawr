package com.rawr.camera.flash

import android.content.Context
import android.content.SharedPreferences
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Flash (from apos-fandango's rawr-xiaomi14u) for stills (Dec 5): Photo and Pro. Torch (user, Dec 5): the LED stays on, so every frame is lit alike and
 * merge (and 50 MP) keep working; weaker than the flash. Ordinal = the camera's mode (0 off, 1 auto, 2 on, 3 torch).
 */
enum class FlashMode(val label: String) { Off("OFF"), Auto("AUTO"), On("ON"), Torch("TORCH") }

/**
 * Flash (from apos-fandango's rawr-xiaomi14u) (Dec 5, user): the still flash mode (kept across launches) and the video torch (off at each launch), and
 * the mode last sent to the camera ([applied]: 0 off, 1 auto, 2 on, 3 torch). Night, Burst and Pano send off.
 */
object FlashSettings {
    private var prefs: SharedPreferences? = null
    private val modeFlow = MutableStateFlow(FlashMode.Off)
    private val torchFlow = MutableStateFlow(false)
    val mode: StateFlow<FlashMode> = modeFlow.asStateFlow()
    val torch: StateFlow<Boolean> = torchFlow.asStateFlow()

    /** What the camera runs now (0 off, 1 auto, 2 on, 3 torch). */
    @Volatile var applied: Int = 0

    fun init(context: Context) {
        if (prefs != null) return
        val p = context.applicationContext.getSharedPreferences("rawr_flash", Context.MODE_PRIVATE)
        prefs = p
        modeFlow.value = p.getString("mode", null)?.let { n -> FlashMode.entries.firstOrNull { it.name == n } } ?: FlashMode.Off
    }

    fun cycle() {
        val next = FlashMode.entries[(modeFlow.value.ordinal + 1) % FlashMode.entries.size]
        modeFlow.value = next
        prefs?.edit()?.putString("mode", next.name)?.apply()
    }

    private var beforeTorch = FlashMode.Off

    /**
     * Rawr 17U fork (Utpal asked on Telegram, Dec 9): a long press on FLASH goes straight to TORCH, and back to the mode
     * it was in.
     */
    fun toggleStillTorch() {
        val next = if (modeFlow.value == FlashMode.Torch) beforeTorch else { beforeTorch = modeFlow.value; FlashMode.Torch }
        modeFlow.value = next
        prefs?.edit()?.putString("mode", next.name)?.apply()
    }

    fun toggleTorch() {
        torchFlow.value = !torchFlow.value
    }

    /** The still fires the flash (merge and 50 MP sit that shot out). */
    val stillFlash: Boolean get() = applied == 1 || applied == 2
}
