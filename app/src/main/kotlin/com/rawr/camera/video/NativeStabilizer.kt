package com.rawr.camera.video

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/** JNI side of the 3D quaternion gyro video stabilisation (app/src/main/cpp/geometry/Stabilizer.h). */
internal object NativeStabilizer {
    init {
        System.loadLibrary("rawrcam_native")
    }

    external fun setEnabled(enabled: Boolean)
    /** Rawr 17U fork: Optical + image stabilisation (cpp geometry/ImagePath.h); debug.rawr.img_stab overrides. */
    external fun setImageStab(on: Boolean)
    external fun configure(smoothingSeconds: Float, levelHorizon: Boolean, zoom: Float)
    external fun pushGyro(timeNs: Long, gx: Float, gy: Float, gz: Float)
    external fun pushGravity(timeNs: Long, gx: Float, gy: Float, gz: Float)
    external fun room(): FloatArray
    external fun setTuning(
        wideRoll: Boolean,
        lookaheadFrames: Int,
        oisDiagnostics: Boolean,
        videoAeResponsive: Boolean,
        gyroOffsetUs: Int,
        lookaheadCapMs: Int
    )
    /**
     * What is used: {wideRoll, lookaheadFrames, oisDiagnostics, videoAeResponsive, gyroOffsetUs, lookaheadCapMs};
     * adb properties win.
     */
    external fun effectiveTuning(): IntArray
    /** Rawr 17U fork: starts the stabilisation diagnostic log of a recording (geometry/StabilizerDiag.h). */
    external fun diagBegin(header: String)
    /** Ends it: the CSV as UTF-8 bytes, or null when none ran. */
    external fun diagFinish(): ByteArray?
    /** Rawr 17U fork: the stabilisation was applied to a recorded frame in the last half second. */
    external fun applied(): Boolean
}

/**
 * True while the gyro stabilisation actively owns sensor motion (video mode with spare sensor margin, Stabilisation on).
 * Hardware lens OIS is turned off meanwhile (integration/CaptureSettingsSync) so OIS and gyro never double-correct;
 * modes without spare sensor margin (e.g. Open Gate) keep hardware OIS active.
 */
object StabilizerState {
    private val activeFlow = MutableStateFlow(false)
    val active: StateFlow<Boolean> = activeFlow
    internal fun setActive(on: Boolean) { activeFlow.value = on }

    /**
     * Rawr 17U fork: the stabilisation is really being applied (not just set on): no-margin and
     * zoomed-in recordings leave it no room, and turning OIS off there left neither (reported by Internet
     * Explorer on Telegram). OIS goes off only while this is true. The stabilised idle viewfinder counts too, so OIS
     * is already off before REC (no jump as a take starts).
     */
    private val appliedFlow = MutableStateFlow(false)
    val applied: StateFlow<Boolean> = appliedFlow
    internal fun setApplied(on: Boolean) { appliedFlow.value = on }

    /** Rawr 17U fork: the lens OIS as last requested (CaptureSettingsSync), for the recording line's STAB value. */
    /** Rawr 17U fork: Optical + image stabilisation is chosen: OIS stays on while the stabilisation is applied. */
    private val imageStabFlow = MutableStateFlow(true)
    val imageStab: StateFlow<Boolean> = imageStabFlow
    internal fun setImageStab(on: Boolean) { imageStabFlow.value = on }

    private val oisFlow = MutableStateFlow(true)
    val ois: StateFlow<Boolean> = oisFlow
    fun setOis(on: Boolean) { oisFlow.value = on }
}
