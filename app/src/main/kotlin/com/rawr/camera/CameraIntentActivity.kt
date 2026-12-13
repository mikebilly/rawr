package com.rawr.camera

import android.app.Activity
import android.content.Intent
import android.os.Bundle
import android.provider.MediaStore
import com.rawr.camera.model.CaptureMode

/**
 * Rawr 17U fork (itzdfplayer's request on Telegram, Dec 12): Rawr as one of Android's camera apps. The system opens
 * the camera app for STILL_IMAGE_CAMERA (the double press on the power button, the lock screen's camera shortcut
 * once unlocked, "Open camera" in other apps) and VIDEO_CAMERA. This brings Rawr's viewfinder to the front in Photo
 * or Video, as GripAttachActivity does: a running Rawr's task comes to the front, never a second viewfinder that
 * would fight it for the camera. Opened on a locked phone (HyperOS's lock screen camera shortcut pointed at Rawr, a
 * ROM's double press while locked), it asks to unlock first and opens the viewfinder once unlocked; cancelled, nothing
 * opens. Rawr does not run over the lock screen (no secure mode: its gallery, settings and Renderer would be open).
 */
class CameraIntentActivity : Activity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        CameraIntentRequest.mode = when (intent?.action) {
            MediaStore.INTENT_ACTION_VIDEO_CAMERA -> CaptureMode.Video
            else -> CaptureMode.Photo
        }
        val keyguard = getSystemService(android.app.KeyguardManager::class.java)
        val locked = keyguard?.isKeyguardLocked == true
        android.util.Log.i("RawrCamCapture", "CAMERA_INTENT action=${intent?.action} mode=${CameraIntentRequest.mode} locked=$locked")
        if (!locked) {
            openViewfinder()
            return
        }
        // Over the lock screen only to ask for the unlock; the viewfinder opens once it is done (Dec 12: launched by the
        // lock screen shortcut, the viewfinder opened behind the lock screen and the shortcut showed an empty screen).
        // HyperOS's shortcut animation, when it ends (~0.3 s after the launch), resets the bouncer and cancels an unlock
        // asked for before it (Dec 12 log: "reset, from=onBouncerShow", then the cancel), so the ask waits for it, and a
        // cancel that comes within half a second of the ask is taken as that reset and asked once more.
        setShowWhenLocked(true)
        window.decorView.postDelayed({ askUnlock(retry = true) }, UNLOCK_ASK_DELAY_MS)
    }

    private fun askUnlock(retry: Boolean) {
        if (isFinishing) return
        val keyguard = getSystemService(android.app.KeyguardManager::class.java)
        if (keyguard?.isKeyguardLocked != true) {
            openViewfinder()
            return
        }
        val askedAt = android.os.SystemClock.uptimeMillis()
        keyguard.requestDismissKeyguard(this, object : android.app.KeyguardManager.KeyguardDismissCallback() {
            override fun onDismissSucceeded() {
                android.util.Log.i("RawrCamCapture", "CAMERA_INTENT unlocked")
                openViewfinder()
            }

            override fun onDismissCancelled() {
                val quick = android.os.SystemClock.uptimeMillis() - askedAt < 500
                android.util.Log.i("RawrCamCapture", "CAMERA_INTENT unlock cancelled quick=$quick retry=$retry")
                if (quick && retry) {
                    window.decorView.postDelayed({ askUnlock(retry = false) }, 200)
                    return
                }
                CameraIntentRequest.mode = null
                finish()
            }

            override fun onDismissError() {
                android.util.Log.i("RawrCamCapture", "CAMERA_INTENT unlock error")
                CameraIntentRequest.mode = null
                finish()
            }
        })
    }

    private fun openViewfinder() {
        startActivity(Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        finish()
    }
}

private const val UNLOCK_ASK_DELAY_MS = 450L

/** Rawr 17U fork: the mode a camera intent asked for, taken by MainActivity when it comes to the front. */
object CameraIntentRequest {
    @Volatile var mode: CaptureMode? = null

    fun take(): CaptureMode? = mode.also { mode = null }
}
