package com.rawr.camera.integration

import com.rawr.camera.model.*
import kotlin.math.abs
import kotlin.math.log2
import kotlin.math.pow
import kotlin.math.roundToInt

internal data class NativeExposureProjection(
    val capabilities: CameraCapabilities,
    val isoValues: Map<String, Int>,
    val shutterValuesNs: Map<String, Long>,
    val evSteps: Map<String, Int>,
    val shutterAnglesDeg: Map<String, Double>
)

internal object NativeCapabilityProjection {
    // Native owns the lens table (its camera profile); until the first snapshot
    // arrives only the default lens is known.
    private val pendingLenses = listOf(LensCapability("main", "—"))

    /** Placeholder until the next snapshot; a lens switch keeps the known [lenses]. */
    fun pending(lenses: List<LensCapability> = pendingLenses, cameraProfileId: String = ""): CameraCapabilities {
        val p = DiscreteExposureCapability(listOf(ExposureCandidate("pending", "—")), setOf("pending"), "pending")
        return CameraCapabilities(
            lenses = lenses.ifEmpty { pendingLenses },
            cameraProfileId = cameraProfileId,
            supportedExposureModes = ExposureMode.entries.toSet(),
            shutter = p,
            iso = p,
            ev = p,
            manualFocus = ManualFocusCapability(false),
            tapAfSupported = false,
            fpsChoices = emptyList(),
            stabilizationOptions = emptyList(),
            supportedWhiteBalanceModes = setOf(WhiteBalanceMode.Auto),
            manualWhiteBalanceSupported = false
        )
    }

    fun project(s: NativeCameraUiSnapshot, videoFps: Int? = null): NativeExposureProjection {
        val effectiveIsoMin = s.sensitivityMin
        val effectiveIsoMax = s.sensitivityMax
        val isoValues = fineIsoValues(effectiveIsoMin, effectiveIsoMax)
        // Some HALs report a very fine EV step (OPPO: 1/330), which would make the
        // picker 1981 detents of 0.003 EV each. Offer ~1/3 EV detents, anchored at 0.
        val evStride = if (s.evStep > 0.0) Math.round((1.0 / 3.0) / s.evStep).toInt().coerceAtLeast(1) else 1
        val evValues = (s.evMinSteps..s.evMaxSteps).filter { it % evStride == 0 }.ifEmpty { listOf(0) }

        val isoCandidates = isoValues.map { ExposureCandidate("iso:$it", it.toString()) }
        val evCandidates = evValues.map { ExposureCandidate("ev:$it", ExposureFormat.formatEv(it * s.evStep)) }

        val isoInitial = nearestInt(isoValues, s.requestedSensitivity.takeIf { it > 0 } ?: s.appliedSensitivity ?: 100)

        // Native supplies legal angles and their resolved request values.
        // Kotlin formats choices and maps displayed IDs to semantic commands.
        val videoChoices = if (videoFps != null) s.shutterAngleChoices.takeIf { it.isNotEmpty() } else null
        val videoAngles = videoChoices?.map { it.degrees }
        val shutterValues: List<Long>
        val ssCandidates: List<ExposureCandidate>
        val ssInitial: Long
        val fullStopIds: Set<String>
        val magneticIds: Set<String>
        val initialId: String
        if (videoFps != null && videoAngles == null) {
            // No legal native angle choices: do not expose photo speeds as
            // recording commands while capabilities are pending/unavailable.
            shutterValues = emptyList()
            ssCandidates = listOf(ExposureCandidate("pending", "—"))
            ssInitial = 0L
            fullStopIds = emptySet()
            magneticIds = emptySet()
            initialId = "pending"
        } else if (videoAngles != null) {
            val nsForAngle = videoChoices!!.associate { it.degrees to it.exposureTimeNs }
            fun angleId(angle: Double): String = "ssa:${angleLabel(angle)}"
            // Rawr 17U fork (Paulo): past 30 fps the dial goes on to 1/50 and 1/30, as the 17U's camera app does; such a
            // shutter can't fit in a frame, so picking one records at 30 fps (NativeCaptureScreenController).
            val fpsNow = videoFps ?: 0
            val slow = if (fpsNow > 30) SLOW_VIDEO_SHUTTERS.filter { 1_000_000_000L / it > (nsForAngle.values.maxOrNull() ?: 0L) }
                else emptyList()
            ssCandidates = videoAngles.map { ExposureCandidate(angleId(it), ExposureFormat.formatShutterDegree(it)) } +
                slow.map { ExposureCandidate("$SLOW_SHUTTER_PREFIX$it", ExposureFormat.formatShutterDegree(360.0 * fpsNow / it)) }
            shutterValues = videoAngles.map { nsForAngle.getValue(it) } + slow.map { 1_000_000_000L / it }
            val targetNs =
                s.requestedExposureTimeNs.takeIf { it > 0 } ?: s.appliedExposureTimeNs
                    ?: nsForAngle[180.0] ?: shutterValues.first()
            ssInitial = nearestLong(shutterValues, targetNs)
            // Default to 180° when there is no live request yet (initial launch):
            // requestedExposureTimeNs is 0 until the first native request echo.
            val defaultInitial =
                if (s.requestedExposureTimeNs > 0 || s.appliedExposureTimeNs != null) ssInitial
                else nsForAngle[180.0] ?: ssInitial
            val ids = ssCandidates.map { it.id }
            fullStopIds = ids.toSet()
            magneticIds = ids.toSet()
            initialId = s.requestedShutterAngleDegrees?.takeIf { it in videoAngles }?.let(::angleId)
                ?: angleId(videoAngles.minBy { kotlin.math.abs(nsForAngle.getValue(it) - defaultInitial) })
        } else {
            val photoValues = fineShutterValues(s.exposureTimeMinNs, s.exposureTimeMaxNs)
            shutterValues = photoValues
            ssCandidates =
                photoValues.map { ExposureCandidate("ss:$it", ExposureFormat.formatShutterNs(it)) }
            ssInitial =
                nearestLong(
                    photoValues,
                    s.requestedExposureTimeNs.takeIf { it > 0 } ?: s.appliedExposureTimeNs ?: 10_000_000L
                )
            fun <T> candidateId(prefix: String, value: T) = "$prefix:$value"
            fullStopIds =
                photoValues.filter { isFullStopShutter(it) }.mapTo(mutableSetOf()) { candidateId("ss", it) }
            magneticIds =
                photoValues.filter { isThirdStopShutter(it) || isNominalShutter(it) }.mapTo(mutableSetOf()) { candidateId("ss", it) }
            initialId = candidateId("ss", ssInitial)
        }
        val evInitial = nearestInt(evValues, s.requestedEvSteps)

        fun <T> candidateId(prefix: String, value: T) = "$prefix:$value"
        // The selector itself always renders Auto/Manual/ShutterPriority/IsoPriority. Only modes actually
        // advertised by this camera are interactive; otherwise a tap must not
        // create optimistic UI state that disagrees with the native owner.
        val supportedModes =
            buildSet {
                add(ExposureMode.Auto)
                if (s.manualExposureSupported) add(ExposureMode.Manual)
                if (s.shutterPrioritySupported) add(ExposureMode.ShutterPriority)
                if (s.isoPrioritySupported) add(ExposureMode.IsoPriority)
            }
        // Native publishes raw NDK AWB values; unknown values are dropped and
        // Auto is always present so the UI never strands the user modeless.
        val supportedWbModes =
            s.supportedAwbModes
                .mapNotNull { raw -> WhiteBalanceMode.entries.firstOrNull { it.awbValue == raw } }
                .filter { it != WhiteBalanceMode.ManualTempTint }
                .toMutableSet()
                .also { it.add(WhiteBalanceMode.Auto) }
        val caps =
            CameraCapabilities(
                lenses = s.profileLenses.ifEmpty { pendingLenses },
                cameraProfileId = s.cameraProfileId,
                supportedExposureModes = supportedModes,
                shutter =
                    DiscreteExposureCapability(
                        ssCandidates,
                        fullStopIds,
                        initialId,
                        magneticIds
                    ),
                iso =
                    DiscreteExposureCapability(
                        isoCandidates,
                        isoValues.filter { isFullStopIso(it) }.mapTo(mutableSetOf()) { candidateId("iso", it) },
                        candidateId("iso", isoInitial),
                        isoValues.filter { isThirdStopIso(it) }.mapTo(mutableSetOf()) { candidateId("iso", it) }
                    ),
                ev =
                    DiscreteExposureCapability(
                        evCandidates,
                        evValues.filter { isWholeEv(it * s.evStep) }.mapTo(mutableSetOf()) { candidateId("ev", it) },
                        candidateId("ev", evInitial)
                    ),
                manualFocus =
                    ManualFocusCapability(
                        supported = s.manualFocusSupported,
                        distanceReadoutTrustworthy = s.manualFocusSupported && s.focusDistanceReadoutTrustworthy,
                        minimumFocusDistance = s.minimumFocusDistance,
                        hyperfocalDistance = s.hyperfocalDistance
                    ),
                tapAfSupported = s.tapAfSupported,
                fpsChoices = emptyList(),
                stabilizationOptions = emptyList(),
                supportedWhiteBalanceModes = supportedWbModes,
                manualWhiteBalanceSupported = s.manualWhiteBalanceSupported,
                dngOnly = s.dngOnly,
                wideRaw = s.wideRaw,
                videoFpsMax = s.videoFpsMax,
                lensUnavailable = s.lensUnavailable,
                profileError = s.profileError
            )
        return NativeExposureProjection(
            caps,
            isoValues.associate { candidateId("iso", it) to it },
            ssCandidates.map { it.id }.zip(shutterValues).toMap(),
            evValues.associate { candidateId("ev", it) to it },
            videoChoices.orEmpty().associate { "ssa:${angleLabel(it.degrees)}" to it.degrees }
        )
    }

    // Shutter/ISO are exposed on a dense 1/24-EV grid. This is fine enough to feel
    // continuous while still giving the backend stable integer request values. The UI
    // magnetically snaps to the conventional 1/3-stop subset. Exact Camera2 endpoints
    // are retained even when they do not lie on that grid.
    // 1/24 EV steps; the third stops take the standard ISO numbers (80, 160, 320, 640, 1250...)
    // rather than the rounded exact values (79, 159, 317, 635, 1270...). Rawr 17U fork change.
    private fun fineIsoValues(min: Int, max: Int): List<Int> {
        val values = mutableSetOf(min, max)
        for (k in -192..288) {
            val value = if (k % 8 == 0) nominalIso(k / 8) else (100.0 * 2.0.pow(k / 24.0)).roundToInt()
            if (value in min..max) values += value
        }
        return values.sorted()
    }

    private val isoThirdsPerDecade = intArrayOf(100, 125, 160, 200, 250, 320, 400, 500, 640, 800)

    // Standard ISO number of the third stop `third` thirds above ISO 100 (10 thirds ~ one decade).
    private fun nominalIso(third: Int): Int =
        (isoThirdsPerDecade[Math.floorMod(third, 10)] * 10.0.pow(Math.floorDiv(third, 10))).roundToInt()

    private fun isoThird(iso: Int): Int = (log2(iso / 100.0) * 3.0).roundToInt()

    private fun fineShutterValues(min: Long, max: Long): List<Long> {
        val values = mutableSetOf(min, max)
        for (k in -432..192) {
            val ns = (1_000_000_000.0 * 2.0.pow(k / 24.0)).toLong()
            if (ns in min..max) values += ns
        }
        // Rawr 17U fork: the 1/24-stop grid has no 1/50, 1/100 or 1/125 (it jumps 1/49 -> 1/51, 1/99 -> 1/102):
        // the marked speeds replace the grid steps right next to them, so the flicker-safe 1/50 and 1/100 can be dialled.
        for (ns in NOMINAL_SHUTTER_NS) {
            if (ns !in min..max) continue
            values.removeAll { it != min && it != max && abs(log2(it.toDouble() / ns)) < NOMINAL_SNAP_EV }
            values += ns
        }
        return values.sorted()
    }

    // Rawr 17U fork: the marked third-stop speeds (1/8000 .. 1/3) plus 1/120 (60 Hz lighting).
    private val NOMINAL_SHUTTER_NS: List<Long> =
        listOf(8000, 6400, 5000, 4000, 3200, 2500, 2000, 1600, 1250, 1000, 800, 640, 500, 400, 320, 250, 200, 160, 125,
            120, 100, 80, 60, 50, 40, 30, 25, 20, 15, 13, 10, 8, 6, 5, 4, 3)
            .map { 1_000_000_000L / it }
    private const val NOMINAL_SNAP_EV = 0.03

    private fun isNominalShutter(ns: Long): Boolean = ns in NOMINAL_SHUTTER_NS

    private fun isWholeEv(ev: Double): Boolean = abs(ev - ev.roundToInt()) < 0.02

    private fun isFullStopIso(iso: Int): Boolean = isThirdStopIso(iso) && Math.floorMod(isoThird(iso), 3) == 0

    private fun isThirdStopIso(iso: Int): Boolean = iso == nominalIso(isoThird(iso))

    private fun isFullStopShutter(ns: Long): Boolean = isNearEvGrid(log2(ns / 1_000_000_000.0), 1.0)

    private fun isThirdStopShutter(ns: Long): Boolean = isNearEvGrid(log2(ns / 1_000_000_000.0), 1.0 / 3.0)

    private fun isNearEvGrid(ev: Double, step: Double): Boolean {
        val grid = (ev / step).roundToInt() * step
        return abs(ev - grid) < 0.012
    }

    private fun nearestInt(values: List<Int>, target: Int): Int = values.minBy { abs(it.toLong() - target.toLong()) }

    private fun nearestLong(values: List<Long>, target: Long): Long = values.minBy { abs(it - target) }

    private fun angleLabel(angle: Double): String =
        if (angle == kotlin.math.floor(angle)) angle.toInt().toString() else angle.toString()
}

/** Rawr 17U fork: shutters past a 60 fps frame offered on the video dial (1/50, 1/30); they record at 30 fps. */
internal val SLOW_VIDEO_SHUTTERS = listOf(50, 30)
internal const val SLOW_SHUTTER_PREFIX = "ssslow:"
