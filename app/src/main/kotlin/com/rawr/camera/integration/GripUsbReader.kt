package com.rawr.camera.integration

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbInterface
import android.hardware.usb.UsbManager
import android.os.Handler
import android.os.Looper
import android.util.Log
import androidx.core.content.ContextCompat

/**
 * Rawr 17U fork: the Xiaomi Photography Kit grip read over its raw USB HID reports.
 *
 * Ported from apos-fandango's Rawr X14U (github.com/apos-fandango/rawr-xiaomi14u, GPLv3): GripUsbReader.kt from
 * commits 713a2fa (reading the grip's raw HID reports), 79063f0 (dial both ways, record button, shutter, lever) and
 * 2fa2f3a (lever in report 02). Taken from there: the device match (Xiaomi 0x2717, X14U kit product 0x5083), the
 * permission flow, claiming the HID interfaces (which takes the grip from the system's driver, so its keys stop
 * reaching apps and the stock camera is no longer launched by the shutter), one reader thread per IN endpoint, the
 * report layouts below and releasing the interfaces on stop. What the grip's controls do in this fork is wired in
 * MainActivity.
 *
 * Why: as key events the dial arrives as the same key (scan 240) both ways and the red record button not at all
 * (keycode 313, not delivered to apps), and a held shutter opens the stock camera.
 *
 * Reports (apos-fandango's button test on the X14U kit, one HID interface):
 *  - 01 dd ...: the dial, dd = +1 (01) or -1 (ff) per click.
 *  - 02 aa aa bb bb cc cc xx: up to three held codes, 16-bit little endian: 418 lever T, 419 lever W, 232 record.
 *  - 04 aa aa bb bb: up to two held codes: 528 half press, 212 full press.
 * The 17U kit (P1G, 0x2717:0x50ed) sends the same reports (tested Nov 28: dial right 01 01, left 01 ff, then 01 00
 * on release). Every report and the HID report descriptor are logged under the tag RawrGrip.
 * Any other code held in report 02 is taken as the record button.
 */
object GripUsbReader {
    interface Listener {
        fun onDial(clicks: Int)
        fun onShutter()
        fun onRecord()
        fun onHalfPress()
        /** +1 tele, -1 wide, 0 released. */
        fun onLever(direction: Int)
    }

    private const val TAG = "RawrGrip"
    private const val XIAOMI_VENDOR = 0x2717
    private const val X14U_KIT_PRODUCT = 0x5083
    private const val ACTION = "x17u.rawr.camera.GRIP_USB_PERMISSION"
    private const val LEVER_T = 418
    private const val LEVER_W = 419
    private const val RECORD = 232
    private const val HALF_PRESS = 528
    private const val FULL_PRESS = 212

    private val main = Handler(Looper.getMainLooper())
    @Volatile private var running = false
    @Volatile private var listener: Listener? = null
    private var connection: UsbDeviceConnection? = null
    private var claimed: List<UsbInterface> = emptyList()
    private var threads: List<Thread> = emptyList()
    private var permissionReceiver: BroadcastReceiver? = null
    private var attachReceiver: BroadcastReceiver? = null
    private var held2: Set<Int> = emptySet()
    private var held4: Set<Int> = emptySet()
    /** When the shutter / record button was last pressed (ms): see [bounced]. */
    private var lastShutterMs = 0L
    private var lastRecordMs = 0L

    /**
     * The 17U kit sometimes reports one press of the shutter or record button twice, about 200 ms apart (log, Nov 28):
     * a second press within 300 ms is dropped, so a recording is not started and stopped at once.
     */
    private fun bounced(last: Long, now: Long) = now - last < 300
    /** Permission refused while this screen was open: it is not asked again until the next start. */
    private var refused = false

    val isRunning: Boolean get() = running

    /** Starts reading if the grip is attached (asking for USB permission once), and follows attach/detach. */
    fun start(context: Context, target: Listener) {
        val app = context.applicationContext
        listener = target
        refused = false
        if (attachReceiver == null) {
            val r = object : BroadcastReceiver() {
                override fun onReceive(c: Context, intent: Intent) {
                    when (intent.action) {
                        // Later, so a permission just given in the system's "open with" dialog (GripAttachActivity)
                        // is there before this asks for it again.
                        UsbManager.ACTION_USB_DEVICE_ATTACHED -> main.postDelayed({ if (listener != null) connect(app) }, 1500)
                        UsbManager.ACTION_USB_DEVICE_DETACHED -> closeReader("detached")
                    }
                }
            }
            attachReceiver = r
            val filter = IntentFilter().apply {
                addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
                addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
            }
            ContextCompat.registerReceiver(app, r, filter, ContextCompat.RECEIVER_EXPORTED)
        }
        connect(app)
    }

    /** Gives the grip back to the system (its keys reach apps again). */
    fun stop(context: Context) {
        val app = context.applicationContext
        listener = null
        attachReceiver?.let { runCatching { app.unregisterReceiver(it) } }
        attachReceiver = null
        permissionReceiver?.let { runCatching { app.unregisterReceiver(it) } }
        permissionReceiver = null
        closeReader("stopped")
    }

    /** Rawr 17U fork: a Photography Kit grip is plugged in now (listing USB devices needs no permission). */
    fun attached(context: Context): Boolean {
        val manager = context.applicationContext.getSystemService(Context.USB_SERVICE) as? UsbManager ?: return false
        return runCatching { findGrip(manager) != null }.getOrDefault(false)
    }

    private fun findGrip(manager: UsbManager): UsbDevice? {
        val devices = manager.deviceList.values
        return devices.firstOrNull { it.vendorId == XIAOMI_VENDOR && it.productId == X14U_KIT_PRODUCT }
            ?: devices.firstOrNull { it.vendorId == XIAOMI_VENDOR && hasHid(it) }
    }

    private fun hasHid(device: UsbDevice): Boolean =
        (0 until device.interfaceCount).any { device.getInterface(it).interfaceClass == UsbConstants.USB_CLASS_HID }

    private fun connect(app: Context) {
        if (running) return
        val manager = app.getSystemService(UsbManager::class.java) ?: return
        val device = findGrip(manager)
        if (device == null) {
            Log.i(TAG, "no grip among ${manager.deviceList.size} USB device(s): " +
                manager.deviceList.values.joinToString { "${it.productName} ${it.vendorId}:${it.productId}" })
            return
        }
        GripSettings.markSeen(app)
        if (manager.hasPermission(device)) {
            open(manager, device)
            return
        }
        if (refused || permissionReceiver != null) return
        val r = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) {
                runCatching { app.unregisterReceiver(this) }
                permissionReceiver = null
                if (manager.hasPermission(device)) {
                    if (listener != null) open(manager, device)
                } else {
                    refused = true
                    Log.i(TAG, "USB permission refused: the grip stays on key events")
                }
            }
        }
        permissionReceiver = r
        ContextCompat.registerReceiver(app, r, IntentFilter(ACTION), ContextCompat.RECEIVER_NOT_EXPORTED)
        val pending = PendingIntent.getBroadcast(
            app, 0, Intent(ACTION).setPackage(app.packageName),
            PendingIntent.FLAG_MUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        Log.i(TAG, "asking USB permission for ${device.productName} ${device.vendorId}:${device.productId}")
        manager.requestPermission(device, pending)
    }

    private fun open(manager: UsbManager, device: UsbDevice) {
        if (running) return
        val conn = manager.openDevice(device)
        if (conn == null) {
            Log.w(TAG, "couldn't open ${device.productName}")
            return
        }
        val interfaces = (0 until device.interfaceCount).map { device.getInterface(it) }
        Log.i(TAG, "${device.productName} ${device.vendorId}:${device.productId}, " + interfaces.joinToString {
            "#${it.id} class ${it.interfaceClass}/${it.interfaceSubclass}/${it.interfaceProtocol} ${it.endpointCount} ep"
        })
        val taken = mutableListOf<UsbInterface>()
        val readers = mutableListOf<Thread>()
        for (intf in interfaces.filter { it.interfaceClass == UsbConstants.USB_CLASS_HID }) {
            if (!conn.claimInterface(intf, true)) {
                Log.w(TAG, "interface #${intf.id} couldn't be claimed")
                continue
            }
            taken += intf
            // The HID report descriptor (how every report is laid out, which reports the grip takes), as apos-fandango's
            // button test logs it.
            val desc = ByteArray(1024)
            val len = conn.controlTransfer(0x81, 0x06, 0x2200, intf.id, desc, desc.size, 1000)
            if (len > 0) (0 until len).chunked(48).forEachIndexed { i, part ->
                Log.i(TAG, "descriptor #${intf.id} ${i + 1}: " + part.joinToString(" ") { "%02x".format(desc[it]) })
            } else Log.i(TAG, "no report descriptor ($len)")
            for (e in 0 until intf.endpointCount) {
                val ep = intf.getEndpoint(e)
                if (ep.direction != UsbConstants.USB_DIR_IN) continue
                readers += Thread({
                    val buffer = ByteArray(ep.maxPacketSize.coerceAtLeast(8))
                    while (running) {
                        val n = conn.bulkTransfer(ep, buffer, buffer.size, 250)
                        if (n > 0) {
                            val bytes = buffer.copyOf(n)
                            Log.i(TAG, "#${intf.id} ep0x${Integer.toHexString(ep.address)}: " +
                                bytes.joinToString(" ") { "%02x".format(it) })
                            main.post { handle(bytes) }
                        }
                    }
                }, "GripUsb-${intf.id}-${ep.address}")
            }
        }
        if (taken.isEmpty()) {
            conn.close()
            Log.w(TAG, "no HID interface to read")
            return
        }
        connection = conn
        claimed = taken
        threads = readers
        running = true
        readers.forEach { it.isDaemon = true; it.start() }
        Log.i(TAG, "reading ${readers.size} endpoint(s)")
        main.post { GripSettings.setAttached(true) }
    }

    private fun codes(report: ByteArray, offsets: IntProgression): Set<Int> = buildSet {
        for (i in offsets) if (i + 1 < report.size) {
            val code = (report[i].toInt() and 0xFF) or ((report[i + 1].toInt() and 0xFF) shl 8)
            if (code != 0) add(code)
        }
    }

    /** Main thread: one report, acting on new presses and dial clicks. */
    private fun handle(report: ByteArray) {
        val l = listener ?: return
        if (report.isEmpty()) return
        when (report[0].toInt()) {
            1 -> if (report.size >= 2) {
                val clicks = report[1].toInt() // signed: +1 / -1
                if (clicks != 0) l.onDial(clicks)
            }
            2 -> {
                // Byte 7 is the lever's last way (ignored).
                val keys = codes(report, 1..5 step 2)
                val record = keys - LEVER_T - LEVER_W
                if (record.isNotEmpty() && (held2 - LEVER_T - LEVER_W).isEmpty()) {
                    val now = android.os.SystemClock.uptimeMillis()
                    if (!bounced(lastRecordMs, now)) l.onRecord()
                    lastRecordMs = now
                }
                val lever = if (LEVER_T in keys) 1 else if (LEVER_W in keys) -1 else 0
                val was = if (LEVER_T in held2) 1 else if (LEVER_W in held2) -1 else 0
                if (lever != was) l.onLever(lever)
                held2 = keys
            }
            4 -> {
                val keys = codes(report, 1 until report.size step 2)
                if (HALF_PRESS in keys && HALF_PRESS !in held4) l.onHalfPress()
                if (FULL_PRESS in keys && FULL_PRESS !in held4) {
                    val now = android.os.SystemClock.uptimeMillis()
                    if (!bounced(lastShutterMs, now)) l.onShutter()
                    lastShutterMs = now
                }
                held4 = keys
            }
        }
    }

    private fun closeReader(why: String) {
        if (!running) return
        running = false
        main.post { GripSettings.setAttached(false) }
        threads.forEach { runCatching { it.join(400) } }
        threads = emptyList()
        val conn = connection
        connection = null
        claimed.forEach { runCatching { conn?.releaseInterface(it) } }
        claimed = emptyList()
        if (LEVER_T in held2 || LEVER_W in held2) main.post { listener?.onLever(0) }
        held2 = emptySet()
        held4 = emptySet()
        runCatching { conn?.close() }
        Log.i(TAG, "$why: the grip is back to the system")
    }
}
