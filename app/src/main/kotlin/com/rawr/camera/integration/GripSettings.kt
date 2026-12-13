package com.rawr.camera.integration

import android.content.ComponentName
import android.content.Context
import android.content.pm.PackageManager
import androidx.compose.runtime.mutableStateOf

/**
 * Rawr 17U fork: Settings > Viewfinder & controls > Photography Kit (also on the settings home once a grip has been
 * attached) - what the Xiaomi Photography Kit grip's controls do
 * when Rawr reads it over USB (GripUsbReader), and whether attaching the grip offers to open Rawr. Kept in their own
 * preferences (not in the settings backup).
 */
object GripSettings {
    enum class Dial(val label: String) { Ev("EV"), Shutter("Shutter"), Iso("ISO"), Zoom("Zoom (all lenses)"), TeleZoom("Tele zoom"), Off("Nothing") }
    enum class Lever(val label: String) {
        Zoom("Zoom like the stock camera"), LensesAndZoom("Lenses + tele zoom"), ZoomOnly("Tele zoom only"), Off("Nothing")
    }
    enum class Record(val label: String) { Record("Record"), SwitchMode("Switch Photo / Video"), Off("Nothing") }
    enum class HalfPress(val label: String) { Off("Nothing"), Focus("Focus") }

    private const val PREFS = "rawr_grip"

    // Snapshot state: the settings page redraws when it changes.
    private val usbState = mutableStateOf(true)
    private val openOnAttachState = mutableStateOf(true)
    private val dialState = mutableStateOf(Dial.Ev)
    private val leverState = mutableStateOf(Lever.Zoom)
    private val recordState = mutableStateOf(Record.Record)
    private val halfPressState = mutableStateOf(HalfPress.Off)
    private val zoomWhileRecordingState = mutableStateOf(true)
    private val seenState = mutableStateOf(false)
    private val attachedState = mutableStateOf(false)

    val usb: Boolean get() = usbState.value
    val openOnAttach: Boolean get() = openOnAttachState.value
    val dial: Dial get() = dialState.value
    val lever: Lever get() = leverState.value
    val record: Record get() = recordState.value
    val halfPress: HalfPress get() = halfPressState.value
    /** The stock-camera zoom keeps zooming (digitally) while a HEVC / APV video records. */
    val zoomWhileRecording: Boolean get() = zoomWhileRecordingState.value
    /**
     * Recordings are built to follow the zoom: the grip is attached now and its lever or dial zooms like the stock
     * camera (with this on), or the Leitz ring does. Rawr 17U fork: it used to stay on once a grip had been seen, with
     * no grip attached and the setting out of reach; the recording keeps the 4K60 fast path while the zoom is at 1x.
     */
    val liveVideoZoom: Boolean
        get() = (attached && zoomWhileRecording && (lever == Lever.Zoom || dial == Dial.Zoom)) ||
            LeitzRing.use == LeitzRing.Use.Zoom
    /** The grip is attached and read over USB right now (GripUsbReader). */
    val attached: Boolean get() = attachedState.value

    fun setAttached(on: Boolean) {
        attachedState.value = on
    }
    /** A grip has been attached to this phone at least once: the settings home shows the grip's page. */
    val seen: Boolean get() = seenState.value

    fun markSeen(context: Context) {
        if (seenState.value) return
        seenState.value = true
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("seen", true).apply()
    }

    fun load(context: Context) {
        val p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        usbState.value = p.getBoolean("usb", true)
        seenState.value = p.getBoolean("seen", false)
        dialState.value = Dial.entries.firstOrNull { it.name == p.getString("dial", null) } ?: Dial.Ev
        leverState.value = Lever.entries.firstOrNull { it.name == p.getString("lever", null) } ?: Lever.Zoom
        recordState.value = Record.entries.firstOrNull { it.name == p.getString("record", null) } ?: Record.Record
        halfPressState.value = HalfPress.entries.firstOrNull { it.name == p.getString("half", null) } ?: HalfPress.Off
        zoomWhileRecordingState.value = p.getBoolean("zoom_recording", true)
        openOnAttachState.value = context.packageManager.getComponentEnabledSetting(attachComponent(context)) !=
            PackageManager.COMPONENT_ENABLED_STATE_DISABLED
    }

    private fun save(context: Context, key: String, value: String) =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString(key, value).apply()

    fun setUsb(context: Context, on: Boolean) {
        usbState.value = on
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("usb", on).apply()
    }

    fun setDial(context: Context, v: Dial) { dialState.value = v; save(context, "dial", v.name) }
    fun setLever(context: Context, v: Lever) { leverState.value = v; save(context, "lever", v.name) }
    fun setRecord(context: Context, v: Record) { recordState.value = v; save(context, "record", v.name) }
    fun setHalfPress(context: Context, v: HalfPress) { halfPressState.value = v; save(context, "half", v.name) }
    fun setZoomWhileRecording(context: Context, on: Boolean) {
        zoomWhileRecordingState.value = on
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean("zoom_recording", on).apply()
    }

    /**
     * Off disables GripAttachActivity, so attaching the grip no longer offers Rawr (nor opens it, if "always" was
     * chosen); Rawr then asks for the USB permission each time the grip is attached while Rawr is open.
     */
    fun setOpenOnAttach(context: Context, on: Boolean) {
        openOnAttachState.value = on
        context.packageManager.setComponentEnabledSetting(
            attachComponent(context),
            if (on) PackageManager.COMPONENT_ENABLED_STATE_DEFAULT else PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
            PackageManager.DONT_KILL_APP
        )
    }

    private fun attachComponent(context: Context) = ComponentName(context, com.rawr.camera.GripAttachActivity::class.java)
}
