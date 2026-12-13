package com.rawr.camera.integration

import com.rawr.camera.model.FaceDetection
import com.rawr.camera.model.LensCapability
import com.rawr.camera.model.WhiteBalanceMode
import org.json.JSONObject

internal data class NativeShutterAngleChoice(val degrees: Double, val exposureTimeNs: Long)

internal data class NativeCameraUiSnapshot(
    val generation: Long,
    val cameraId: String,
    val lensId: String,
    val sensitivityMin: Int,
    val sensitivityMax: Int,
    val exposureTimeMinNs: Long,
    val exposureTimeMaxNs: Long,
    val evMinSteps: Int,
    val evMaxSteps: Int,
    val evStep: Double,
    val manualExposureSupported: Boolean,
    val shutterPrioritySupported: Boolean,
    val isoPrioritySupported: Boolean,
    val tapAfSupported: Boolean,
    val manualFocusSupported: Boolean,
    val focusDistanceReadoutTrustworthy: Boolean,
    val minimumFocusDistance: Float,
    val hyperfocalDistance: Float,
    val exposureMode: Int,
    val semanticExposureMode: Int,
    val focusMode: Int,
    val whiteBalanceMode: Int,
    val whiteBalanceTemperatureK: Int,
    val whiteBalanceTint: Int,
    val manualWhiteBalanceSupported: Boolean,
    val supportedAwbModes: List<Int>,
    val hasAutoWbGains: Boolean,
    val autoWbGainR: Float,
    val autoWbGainG: Float,
    val autoWbGainB: Float,
    // Both calibrated and fallback estimates are resolved by the native camera owner.
    val hasAutoWbEstimate: Boolean = false,
    val autoWbTemperatureK: Int = WhiteBalanceMode.TEMP_DEFAULT_K,
    val autoWbTint: Int = 0,
    val requestedExposureTimeNs: Long,
    val requestedSensitivity: Int,
    val requestedEvSteps: Int,
    val requestedManualFocusNormalized: Float,
    val appliedExposureTimeNs: Long?,
    val appliedSensitivity: Int?,
    val appliedEvSteps: Int?,
    val afState: Int?,
    val appliedFocusDistance: Float?,
    /** Camera2 POST_RAW_SENSITIVITY_BOOST result (100 == 1x); null before first result. */
    val appliedPostRawSensitivityBoost: Int? = null,
    /** Sensor-reported rate (frame-duration echo, else AE range max); null when unknown. */
    val appliedRawFps: Double? = null,
    /** Measured viewfinder rate (timestamp-delta EMA); null until settled. */
    val measuredViewfinderFps: Double? = null,
    val tapAfActive: Boolean = false,
    /** A continuous-AF tap past its dwell that AF still follows (released by a new framing or a tap). */
    val tapKept: Boolean = false,
    val focusRequestId: Long = 0L,
    val videoMode: Boolean = false,
    val videoPreviewFps: Int = 30,
    /** Capture shutter when longer than the viewfinder runs (one-shot on press); 0 = none. */
    val deferredCaptureExposureNs: Long = 0L,
    /** Its ISO on the reported scale (as appliedSensitivity). */
    val deferredCaptureReportedSensitivity: Int = 0,
    /** Long exposure in flight: length, CLOCK_MONOTONIC (uptime) ms of the press, and the
     * predicted hold the ring fills over (queue + exposure + readout); -1 none. */
    val longExposureNs: Long = 0L,
    val longExposureStartMs: Long = -1L,
    val longExposureTotalMs: Long = 0L,
    /** Last long exposure: -1 none yet, 0 the camera shortened it, 1 honored. */
    val lastLongExposureHonored: Int = -1,
    val requestedShutterAngleDegrees: Double? = null,
    val shutterAngleChoices: List<NativeShutterAngleChoice> = emptyList(),
    val autoWbEstimateCalibrated: Boolean = false,
    val whiteBalanceRequestId: Long = 0L,
    /** Lenses and their camera routes from the active native profile (Rawr 17U fork: with their optical group). */
    val profileLenses: List<LensCapability> = emptyList(),
    val cameraProfileId: String = "",
    /** RAW frames reach the GPU through the slower CPU-copy path on this device/stream. */
    val rawCpuIngress: Boolean = false,
    /** HDR+ Bracketed post-shutter brackets armed / finished (monotonic counters). */
    val bracketHoldOpened: Long = 0L,
    val bracketHoldDone: Long = 0L,
    val fullSizeCapture: Boolean = false,
    val fullSizeCapturePending: Boolean = false,
    val fullSizeCaptureSerial: Long = 0,
    val fullSizeExposurePending: Boolean = false,
    val fullSizeLastExposureTimestamp: Long = 0,
    val livePreviewGeneration: Long = 0,
    val livePreviewTimestamp: Long = 0,
    /** Full-size captures the camera returned binned (monotonic counters, see FullSizeFallbacks.h). */
    val fullSizeBinnedStills: Long = 0L,
    val fullSizeBurstsToSingle: Long = 0L,
    /** Full-size (200 MP) lens: stills save DNG only, whatever the output format. */
    val dngOnly: Boolean = false,
    val wideRaw: Boolean = false,
    /** Rawr 17U fork: the highest video frame rate the lens's sensor mode runs; 0 = no limit. */
    val videoFpsMax: Int = 0,
    /** The lens never delivered a frame and recovery gave up; switch lens to retry. */
    val lensUnavailable: Boolean = false,
    /** Why the last lens profile was refused (the previous one stays in force); empty when none. */
    val profileError: String = ""
) {
    val restoringPreview: Boolean
        get() = fullSizeCapture && fullSizeLastExposureTimestamp > 0 &&
            (livePreviewGeneration != generation || livePreviewTimestamp <= fullSizeLastExposureTimestamp)

    companion object {
        fun parse(text: String): NativeCameraUiSnapshot? = runCatching {
            val j = JSONObject(text)
            val generation = j.optLong("generation", 0L)
            val cameraId = j.optString("cameraId", "")
            val lensId = j.optString("lensId", "")
            val isoMin = j.optInt("sensitivityMin", 0)
            val isoMax = j.optInt("sensitivityMax", 0)
            val ssMin = j.optLong("exposureTimeMinNs", 0L)
            val ssMax = j.optLong("exposureTimeMaxNs", 0L)
            if (generation <= 0L || cameraId.isBlank() || lensId.isBlank() || isoMin <= 0 || isoMax < isoMin ||
                ssMin <= 0 ||
                ssMax < ssMin
            ) {
                return null
            }
            val den = j.optInt("evStepDenominator", 1).coerceAtLeast(1)
            NativeCameraUiSnapshot(
                generation = generation,
                cameraId = cameraId,
                lensId = lensId,
                sensitivityMin = isoMin,
                sensitivityMax = isoMax,
                exposureTimeMinNs = ssMin,
                exposureTimeMaxNs = ssMax,
                evMinSteps = j.optInt("evMinSteps", 0),
                evMaxSteps = j.optInt("evMaxSteps", 0),
                evStep = j.optInt("evStepNumerator", 0).toDouble() / den.toDouble(),
                manualExposureSupported = j.optBoolean("manualExposureSupported", false),
                shutterPrioritySupported = j.optBoolean("shutterPrioritySupported", false),
                isoPrioritySupported = j.optBoolean("isoPrioritySupported", false),
                tapAfSupported = j.optBoolean("tapAfSupported", false),
                manualFocusSupported = j.optBoolean("manualFocusSupported", false),
                focusDistanceReadoutTrustworthy = j.optBoolean("focusDistanceReadoutTrustworthy", false),
                minimumFocusDistance = j.optDouble("minimumFocusDistance", 0.0).toFloat(),
                hyperfocalDistance = j.optDouble("hyperfocalDistance", 0.0).toFloat(),
                exposureMode = j.optInt("exposureMode", 0),
                semanticExposureMode = j.optInt("semanticExposureMode", 0),
                focusMode = j.optInt("focusMode", 0),
                whiteBalanceMode = j.optInt("whiteBalanceMode", 1),
                whiteBalanceTemperatureK = j.optInt("whiteBalanceTemperatureK", 5200),
                whiteBalanceTint = j.optInt("whiteBalanceTint", 0),
                manualWhiteBalanceSupported = j.optBoolean("manualGainsSupported", false),
                supportedAwbModes = buildList {
                    val arr = j.optJSONArray("supportedAwbModes") ?: return@buildList
                    for (i in 0 until arr.length()) add(arr.optInt(i, -1))
                },
                hasAutoWbGains = j.optBoolean("hasAutoWbGains", false),
                autoWbGainR = j.optDouble("autoWbGainR", 1.0).toFloat(),
                autoWbGainG = j.optDouble("autoWbGainG", 1.0).toFloat(),
                autoWbGainB = j.optDouble("autoWbGainB", 1.0).toFloat(),
                hasAutoWbEstimate = j.optBoolean("hasAutoWbEstimate", false),
                autoWbTemperatureK = j.optInt("autoWbTemperatureK", WhiteBalanceMode.TEMP_DEFAULT_K),
                autoWbTint = j.optInt("autoWbTint", 0),
                requestedExposureTimeNs = j.optLong("requestedExposureTimeNs", 0L),
                requestedSensitivity = j.optInt("requestedSensitivity", 0),
                requestedEvSteps = j.optInt("requestedEvSteps", 0),
                requestedManualFocusNormalized = j.optDouble("requestedManualFocusNormalized", 1.0).toFloat(),
                appliedExposureTimeNs = j.nullableLong("appliedExposureTimeNs"),
                appliedSensitivity = j.nullableInt("appliedSensitivity"),
                appliedEvSteps = j.nullableInt("appliedEvSteps"),
                afState = j.nullableInt("afState"),
                appliedFocusDistance = j.nullableDouble("appliedFocusDistance")?.toFloat(),
                appliedPostRawSensitivityBoost = j.nullableInt("appliedPostRawSensitivityBoost"),
                appliedRawFps = j.nullableDouble("appliedRawFps"),
                measuredViewfinderFps = j.nullableDouble("measuredViewfinderFps"),
                tapAfActive = j.optBoolean("tapAfActive", false),
                tapKept = j.optBoolean("tapKept", false),
                focusRequestId = j.optLong("focusRequestId", 0L),
                videoMode = j.optBoolean("videoMode", false),
                videoPreviewFps = j.optInt("videoPreviewFps", 30),
                deferredCaptureExposureNs = j.optLong("deferredCaptureExposureNs", 0L),
                deferredCaptureReportedSensitivity = j.optInt("deferredCaptureReportedSensitivity", 0),
                longExposureNs = j.optLong("longExposureNs", 0L),
                longExposureStartMs = j.optLong("longExposureStartMs", -1L),
                longExposureTotalMs = j.optLong("longExposureTotalMs", 0L),
                lastLongExposureHonored = j.optInt("lastLongExposureHonored", -1),
                requestedShutterAngleDegrees = j.nullableDouble("requestedShutterAngleDegrees"),
                shutterAngleChoices = buildList {
                    val choices = j.optJSONArray("shutterAngleChoices") ?: return@buildList
                    for (index in 0 until choices.length()) {
                        val choice = choices.optJSONObject(index) ?: continue
                        val angle = choice.optDouble("degrees", Double.NaN)
                        val ns = choice.optLong("exposureTimeNs", 0L)
                        if (angle.isFinite() && angle > 0 && angle <= 360 && ns > 0)
                            add(NativeShutterAngleChoice(angle, ns))
                    }
                },
                autoWbEstimateCalibrated = j.optBoolean("autoWbEstimateCalibrated", false),
                whiteBalanceRequestId = j.optLong("whiteBalanceRequestId", 0L),
                rawCpuIngress = j.optBoolean("rawCpuIngress", false),
                bracketHoldOpened = j.optLong("bracketHoldOpened", 0L),
                bracketHoldDone = j.optLong("bracketHoldDone", 0L),
                fullSizeCapture = j.optBoolean("fullSizeCapture", false),
                fullSizeCapturePending = j.optBoolean("fullSizeCapturePending", false),
                fullSizeCaptureSerial = j.optLong("fullSizeCaptureSerial"),
                fullSizeExposurePending = j.optBoolean("fullSizeExposurePending"),
                fullSizeLastExposureTimestamp = j.optLong("fullSizeLastExposureTimestamp"),
                livePreviewGeneration = j.optLong("livePreviewGeneration"),
                livePreviewTimestamp = j.optLong("livePreviewTimestamp"),
                fullSizeBinnedStills = j.optLong("fullSizeBinnedStills", 0L),
                fullSizeBurstsToSingle = j.optLong("fullSizeBurstsToSingle", 0L),
                dngOnly = j.optBoolean("dngOnly", false),
                wideRaw = j.optBoolean("wideRaw", false),
                videoFpsMax = j.optInt("videoFpsMax", 0).coerceAtLeast(0),
                lensUnavailable = j.optBoolean("lensUnavailable", false),
                profileError = j.optString("profileError", ""),
                cameraProfileId = j.optString("cameraProfile"),
                profileLenses = buildList {
                    val lenses = j.optJSONArray("profileLenses") ?: return@buildList
                    for (index in 0 until lenses.length()) {
                        val lens = lenses.optJSONObject(index) ?: continue
                        val id = lens.optString("id", "")
                        if (id.isNotBlank()) {
                            add(
                                LensCapability(
                                    id = id,
                                    displayName = lens.optString("label").ifBlank { id },
                                    cameraId = lens.optString("cameraId"),
                                    physicalCameraId = lens.optString("physicalCameraId"),
                                    group = lens.optString("group")
                                )
                            )
                        }
                    }
                }
            )
        }.getOrNull()

        /**
         * Parses the face-detections snapshot ([[x,y,w,h,score],...],
         * display-normalized). Hand-rolled instead of org.json so it stays
         * unit-testable: local JVM tests run against android.jar stubs where
         * every JSONObject/JSONArray method throws. Malformed entries are
         * skipped, never thrown.
         */
        fun parseFaces(text: String): List<FaceDetection> {
            val trimmed = text.trim()
            if (trimmed.length < 2 || !trimmed.startsWith('[') || !trimmed.endsWith(']')) return emptyList()
            val out = mutableListOf<FaceDetection>()
            var depth = 0
            val current = StringBuilder()
            for (c in trimmed) {
                when {
                    c == '[' -> {
                        depth++
                        if (depth == 2) current.clear()
                    }
                    c == ']' -> {
                        if (depth == 2) parseFaceEntry(current.toString())?.let(out::add)
                        depth--
                    }
                    depth == 2 -> current.append(c)
                }
            }
            return out
        }

        private fun parseFaceEntry(entry: String): FaceDetection? {
            val parts = entry.split(',')
            if (parts.size != 5 && parts.size != 8) return null
            val x = parts[0].toFloatOrNull() ?: return null
            val y = parts[1].toFloatOrNull() ?: return null
            val w = parts[2].toFloatOrNull() ?: return null
            val h = parts[3].toFloatOrNull() ?: return null
            val score = parts[4].trim().toIntOrNull() ?: return null
            if (x < 0f || x > 1f || y < 0f || y > 1f || w <= 0f || h <= 0f || score <= 0) return null
            val targeted = parts.getOrNull(5)?.toIntOrNull() == 1
            val ex = parts.getOrNull(6)?.toFloatOrNull()
            val ey = parts.getOrNull(7)?.toFloatOrNull()
            val eyeValid = targeted && ex != null && ey != null && ex in 0f..1f && ey in 0f..1f
            return FaceDetection(x, y, w, h, score.coerceIn(1, 100), targeted,
                ex.takeIf { eyeValid }, ey.takeIf { eyeValid })
        }
    }
}

private fun JSONObject.nullableLong(name: String): Long? = if (!has(name) || isNull(name)) null else getLong(name)

private fun JSONObject.nullableInt(name: String): Int? = if (!has(name) || isNull(name)) null else getInt(name)

private fun JSONObject.nullableDouble(name: String): Double? = if (!has(name) || isNull(name)) null else getDouble(name)
