package com.rawr.camera.video

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/** JNI side of the 3D quaternion gyro video stabilisation (app/src/main/cpp/geometry/Stabilizer.h). */
internal object NativeStabilizer {
    init {
        System.loadLibrary("rawrcam_native")
    }

    external fun setEnabled(enabled: Boolean)
    external fun configure(smoothingSeconds: Float, levelHorizon: Boolean, zoom: Float)
    external fun pushGyro(timeNs: Long, gx: Float, gy: Float, gz: Float)
    external fun pushGravity(timeNs: Long, gx: Float, gy: Float, gz: Float)
    external fun room(): FloatArray
    external fun setTuning(
        wideRoll: Boolean,
        oisHybrid: Boolean,
        lookaheadFrames: Int,
        oisDiagnostics: Boolean,
        videoAeResponsive: Boolean
    )
    /** What is used: {wideRoll, oisHybrid, lookaheadFrames, oisDiagnostics, videoAeResponsive}; adb properties win. */
    external fun effectiveTuning(): IntArray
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

    /** Stabilisation lab OIS hybrid (as the stabiliser uses it): lens OIS stays on while stabilising. */
    private val oisHybridFlow = MutableStateFlow(false)
    val oisHybrid: StateFlow<Boolean> = oisHybridFlow
    internal fun setOisHybrid(on: Boolean) { oisHybridFlow.value = on }
}
