package com.rawr.camera.renderer

import com.rawr.camera.integration.CaptureRecipe
import com.rawr.camera.model.TonemapCatalog
import com.rawr.camera.model.valueFor
import com.rawr.camera.model.withValue
import com.rawr.camera.settings.model.*
import com.rawr.camera.settings.preferences.LutProfileCodec
import org.json.JSONObject

internal object RendererRecipe {
    /** Freeze defaults once. A captured job owns its recipe; a new DNG uses the user's current look. */
    /**
     * Whether the editor starts from the source's own recipe: resumed captures, and imported DNGs
     * that carry a Rawr processing recipe, replay the pipeline they were captured with. Other DNGs
     * start from the current settings.
     */
    fun replaysRecipe(capture: String, embeddedRecipe: String?): Boolean =
        capture.isNotBlank() || !embeddedRecipe.isNullOrBlank()

    /**
     * How the editor reads the DNG's CFA (RAW tab). Some apps write a sensor's block mosaic
     * (Quad Bayer) tagged as Bayer, which renders magenta; Auto detects it from the data.
     */
    enum class CfaLayout(val code: Int, val label: String) {
        Auto(0, "Auto"), Bayer(1, "Bayer"), Quad(2, "Quad Bayer 2×2"), Block4(4, "4×4 blocks")
    }
    val cfaOrders = listOf("As tagged", "RGGB", "GRBG", "GBRG", "BGGR")
    data class SourceCfa(val layout: CfaLayout = CfaLayout.Auto, val order: Int = -1)

    /** The draft's CFA choice (defaults: auto layout, order as tagged). */
    fun sourceCfa(draft: String): SourceCfa = runCatching {
        val json = JSONObject(draft)
        SourceCfa(CfaLayout.entries.firstOrNull { it.name == json.optString("sourceCfaLayout") } ?: CfaLayout.Auto,
            json.optInt("sourceCfaOrder", -1).takeIf { it in 0..3 } ?: -1)
    }.getOrDefault(SourceCfa())

    /** [draft] with the CFA choice; the defaults remove the keys. */
    fun withSourceCfa(draft: String, cfa: SourceCfa): String {
        val json = JSONObject(draft)
        if (cfa.layout == CfaLayout.Auto) json.remove("sourceCfaLayout") else json.put("sourceCfaLayout", cfa.layout.name)
        if (cfa.order !in 0..3) json.remove("sourceCfaOrder") else json.put("sourceCfaOrder", cfa.order)
        return json.toString()
    }

    /** Capture metadata every draft carries from its source, whatever the editor settings. */
    private val sourceKeys =
        listOf("aePostGain", "adaptiveTone", "localTone", "capturedAutoKeyExposure", "timestampNs", "resolvedFrame",
            "meterSceneKey", "meterSceneKeyNight", "meterSceneKeyEv")  // Rawr 17U fork: a multi-lens DNG's gain is metered by the Renderer

    /** Capture-time adaptive shadow lift in a draft or source recipe; null when it carries none. */
    fun adaptiveLift(recipe: String): Float? = runCatching {
        JSONObject(recipe).optJSONObject("adaptiveTone")?.takeIf { it.has("liftEv") }?.getDouble("liftEv")?.toFloat()
    }.getOrNull()

    /** Shadow-lift mode a source was captured with; null for older captures and other cameras. */
    fun capturedAutoKey(recipe: String): AutoKeyExposure? = runCatching {
        JSONObject(recipe).optString("capturedAutoKeyExposure").let { name -> AutoKeyExposure.entries.firstOrNull { it.name == name } }
    }.getOrNull()

    /** The editor's shadow-lift mode: its override, else the captured mode; null = "as captured" (mode unknown). */
    fun adaptiveToneMode(draft: String): AutoKeyExposure? = runCatching {
        JSONObject(draft).optString("adaptiveToneMode").let { name -> AutoKeyExposure.entries.firstOrNull { it.name == name } }
    }.getOrNull() ?: capturedAutoKey(draft) ?: AutoKeyExposure.Off.takeIf { (adaptiveLift(draft) ?: 0f) <= 0f }

    /** Local tone mapping shadows EV the capture rendered with; 0 = adaptive curve. */
    fun capturedLocalTone(recipe: String): Float = runCatching {
        val lt = JSONObject(recipe).optJSONObject("localTone") ?: return@runCatching 0f
        if (lt.optInt("version", 1) >= 2) lt.optDouble("shadowsEv", 0.0).toFloat()
        else if (lt.optDouble("strength", 0.0) > 0.0) LocalToneLimits.DEFAULT_SHADOWS_EV else 0f
    }.getOrDefault(0f)

    /** The editor's local tone shadows EV: its override, else the capture's; 0 = adaptive curve. */
    fun localToneShadows(draft: String): Float = runCatching {
        JSONObject(draft).takeIf { it.has("localToneShadowsEv") }?.getDouble("localToneShadowsEv")?.toFloat()
    }.getOrNull() ?: capturedLocalTone(draft)

    /**
     * [draft] with local tone [shadowsEv] (0 = adaptive curve). The capture's value clears the
     * override. Leaving local tone mapping re-meters the adaptive curve (a local capture
     * stored none), keeping the chosen strength.
     */
    fun withLocalTone(draft: String, shadowsEv: Float): String {
        val json = JSONObject(draft)
        val value = if (shadowsEv > 0f) LocalToneLimits.shadowsEv(shadowsEv) else 0f
        if (value == capturedLocalTone(draft)) json.remove("localToneShadowsEv") else json.put("localToneShadowsEv", value.toDouble())
        if (value == 0f && capturedLocalTone(draft) > 0f && !json.has("adaptiveToneMode"))
            json.put("adaptiveToneMode", (capturedAutoKey(draft) ?: AutoKeyExposure.Natural).name)
        return json.toString()
    }

    /**
     * [draft] with shadow-lift [mode]. Choosing what the source was captured with clears the
     * override, so the captured adaptive tone replays exactly.
     */
    fun withAdaptiveToneMode(draft: String, mode: AutoKeyExposure): String {
        val json = JSONObject(draft)
        val captured = capturedAutoKey(draft)
            ?: AutoKeyExposure.Off.takeIf { (adaptiveLift(draft) ?: 0f) <= 0f }
        if (mode == captured) json.remove("adaptiveToneMode") else json.put("adaptiveToneMode", mode.name)
        return json.toString()
    }

    /**
     * Settings-driven draft rebuilt from [values]: capture metadata comes from [original]; the
     * editor's shadow-lift override carries over from [previousDraft].
     */
    fun rebuiltDraft(values: SettingsValues, previousDraft: String, original: String): String {
        val draft = JSONObject(encode(values))
        val source = JSONObject(original)
        sourceKeys.forEach { key -> if (source.has(key)) draft.put(key, source.get(key)) }
        runCatching { JSONObject(previousDraft).optString("adaptiveToneMode") }.getOrNull()
            ?.takeIf { it.isNotBlank() }?.let { draft.put("adaptiveToneMode", it) }
        runCatching { JSONObject(previousDraft).takeIf { it.has("localToneShadowsEv") }?.getDouble("localToneShadowsEv") }
            .getOrNull()?.let { draft.put("localToneShadowsEv", it) }
        return withSourceCfa(draft.toString(), sourceCfa(previousDraft))
    }

    fun startingDraft(source: String, library: SettingsValues, captured: Boolean): String {
        val snapshot = if (captured) decode(source, library) else library.copy(captureModeId = "photo")
        return JSONObject(encode(snapshot)).apply {
            val metadata = JSONObject(source)
            sourceKeys.forEach { key -> if (metadata.has(key)) put(key, metadata.get(key)) }
        }.toString()
    }

    fun encode(v: SettingsValues): String = JSONObject(CaptureRecipe.encode(v)).apply {
        put("editorFilmPresetId", v.selectedFilmPresetId)
        put("editorProfiles", LutProfileCodec.encode(v.userLutProfiles))
        put("editorTones", JSONObject().apply {
            put("rawr", LutProfileCodec.encodeTone(v.rawrBaseTone))
            put("srgb", LutProfileCodec.encodeTone(v.srgbTone))
            put("rec709", LutProfileCodec.encodeTone(v.rec709Tone))
            put("agx", LutProfileCodec.encodeTone(v.agxTone))
        })
        put("editorAgx", JSONObject().apply { v.agxValues.forEach { (preset, values) ->
            put(preset.name, org.json.JSONArray(values.values))
        } })
    }.toString()

    fun decode(text: String, library: SettingsValues): SettingsValues {
        if (text.isBlank()) return neutral(library)
        val j = JSONObject(text)
        require(j.optInt("version") == 1) { "Unsupported processing recipe version" }
        val t = j.optJSONObject("tone") ?: JSONObject()
        val f = j.optJSONObject("film") ?: JSONObject()
        val savedTones = j.optJSONObject("editorTones")
        val d = library.copy(captureModeId = "photo",
            rawrBaseTone = savedTones?.optString("rawr")?.let(LutProfileCodec::decodeTone) ?: library.rawrBaseTone,
            srgbTone = savedTones?.optString("srgb")?.let(LutProfileCodec::decodeTone) ?: library.srgbTone,
            rec709Tone = savedTones?.optString("rec709")?.takeIf { it.isNotBlank() }?.let(LutProfileCodec::decodeTone)
                ?: library.rec709Tone,
            agxTone = savedTones?.optString("agx")?.let(LutProfileCodec::decodeTone) ?: library.agxTone,
            agxValues = library.agxValues + AgxPreset.entries.mapNotNull { preset ->
                j.optJSONObject("editorAgx")?.optJSONArray(preset.name)?.takeIf { it.length() == AgxParameter.entries.size }?.let { a ->
                    preset to AgxCatalog.sanitized(AgxValues(List(a.length()) { a.getDouble(it).toFloat() }),preset.defaults)
                }
            }.toMap()
        )
        val tone = TonemapCatalog.all.fold(d.imageTone) { acc, descriptor ->
            acc.withValue(
                descriptor,
                t.optDouble(descriptor.jsonKey, d.imageTone.valueFor(descriptor).toDouble()).toFloat()
            )
        }.copy(
            colorRenderingStrength = t.optDouble("colorRenderingStrength", d.imageTone.colorRenderingStrength.toDouble()).toFloat(),
            wbTemperature = t.optDouble("wbTemperature", d.imageTone.wbTemperature.toDouble()).toFloat(),
            wbTint = t.optDouble("wbTint", d.imageTone.wbTint.toDouble()).toFloat(),
            outputColorSpaceId = t.optString("outputColorSpaceId", d.imageTone.outputColorSpaceId),
            transferFunctionId = t.optString("transferFunctionId", d.imageTone.transferFunctionId),
            jpegQuality = t.optDouble("jpegQuality", d.imageTone.jpegQuality.toDouble()).toFloat(),
            jpegChromaSubsamplingId = t.optString("jpegChromaSubsamplingId", d.imageTone.jpegChromaSubsamplingId)
        )
        val film = d.filmSimLook.copy(
            film = f.optInt("film", d.filmSimLook.film),
            paper = f.optInt("paper", d.filmSimLook.paper),
            inputColorSpace = f.optInt("inputColorSpace", d.filmSimLook.inputColorSpace),
            outputColorSpace = f.optInt("outputColorSpace", d.filmSimLook.outputColorSpace),
            rgbToRawMethod = f.optInt("rgbToRawMethod", d.filmSimLook.rgbToRawMethod),
            process = f.optInt("process", d.filmSimLook.process),
            scanNegativeInvert = f.optBoolean("scanNegativeInvert", d.filmSimLook.scanNegativeInvert),
            filmPushPullMode = f.optInt("filmPushPullMode", d.filmSimLook.filmPushPullMode),
            printerLightsGang = f.optBoolean("printerLightsGang", d.filmSimLook.printerLightsGang),
            printerLightCalibration = f.optBoolean("printerLightCalibration", d.filmSimLook.printerLightCalibration),
            grainEnabled = f.optBoolean("grainEnabled", d.filmSimLook.grainEnabled),
            grainModel = f.optInt("grainModel", d.filmSimLook.grainModel),
            filmFormat = f.optInt("filmFormat", d.filmSimLook.filmFormat),
            grainSublayersEnabled = f.optBoolean("grainSublayersEnabled", d.filmSimLook.grainSublayersEnabled),
            grainSubLayerCount = f.optInt("grainSubLayerCount", d.filmSimLook.grainSubLayerCount),
            grainSeed = f.optInt("grainSeed", d.filmSimLook.grainSeed),
            grainAnimate = f.optBoolean("grainAnimate", d.filmSimLook.grainAnimate),
            cameraUvFilterEnabled = f.optBoolean("cameraUvFilterEnabled", d.filmSimLook.cameraUvFilterEnabled),
            cameraIrFilterEnabled = f.optBoolean("cameraIrFilterEnabled", d.filmSimLook.cameraIrFilterEnabled),
            filmExposureEv = f.optDouble("filmExposureEv", d.filmSimLook.filmExposureEv.toDouble()).toFloat(),
            printExposureEv = f.optDouble("printExposureEv", d.filmSimLook.printExposureEv.toDouble()).toFloat(),
            filmPushPullStops = f.optDouble("filmPushPullStops", d.filmSimLook.filmPushPullStops.toDouble()).toFloat(),
            filmGamma = f.optDouble("filmGamma", d.filmSimLook.filmGamma.toDouble()).toFloat(),
            printPushPullStops = f.optDouble("printPushPullStops", d.filmSimLook.printPushPullStops.toDouble()).toFloat(),
            printGamma = f.optDouble("printGamma", d.filmSimLook.printGamma.toDouble()).toFloat(),
            printShadowShape = f.optDouble("printShadowShape", d.filmSimLook.printShadowShape.toDouble()).toFloat(),
            printHighlightShape = f.optDouble("printHighlightShape", d.filmSimLook.printHighlightShape.toDouble()).toFloat(),
            negativeBleachBypassAmount = f.optDouble("negativeBleachBypassAmount", d.filmSimLook.negativeBleachBypassAmount.toDouble()).toFloat(),
            negativeLeucoCyanCoupling = f.optDouble("negativeLeucoCyanCoupling", d.filmSimLook.negativeLeucoCyanCoupling.toDouble()).toFloat(),
            printBleachBypassAmount = f.optDouble("printBleachBypassAmount", d.filmSimLook.printBleachBypassAmount.toDouble()).toFloat(),
            preflashExposure = f.optDouble("preflashExposure", d.filmSimLook.preflashExposure.toDouble()).toFloat(),
            preflashMFilterShift = f.optDouble("preflashMFilterShift", d.filmSimLook.preflashMFilterShift.toDouble()).toFloat(),
            preflashYFilterShift = f.optDouble("preflashYFilterShift", d.filmSimLook.preflashYFilterShift.toDouble()).toFloat(),
            filterC = f.optDouble("filterC", d.filmSimLook.filterC.toDouble()).toFloat(),
            filterMShift = f.optDouble("filterMShift", d.filmSimLook.filterMShift.toDouble()).toFloat(),
            filterYShift = f.optDouble("filterYShift", d.filmSimLook.filterYShift.toDouble()).toFloat(),
            printerLightsR = f.optDouble("printerLightsR", d.filmSimLook.printerLightsR.toDouble()).toFloat(),
            printerLightsG = f.optDouble("printerLightsG", d.filmSimLook.printerLightsG.toDouble()).toFloat(),
            printerLightsB = f.optDouble("printerLightsB", d.filmSimLook.printerLightsB.toDouble()).toFloat(),
            enlargerScale = f.optDouble("enlargerScale", d.filmSimLook.enlargerScale.toDouble()).toFloat(),
            enlargerOffsetXPercent = f.optDouble("enlargerOffsetXPercent", d.filmSimLook.enlargerOffsetXPercent.toDouble()).toFloat(),
            enlargerOffsetYPercent = f.optDouble("enlargerOffsetYPercent", d.filmSimLook.enlargerOffsetYPercent.toDouble()).toFloat(),
            grainAmount = f.optDouble("grainAmount", d.filmSimLook.grainAmount.toDouble()).toFloat(),
            grainSaturation = f.optDouble("grainSaturation", d.filmSimLook.grainSaturation.toDouble()).toFloat(),
            grainParticleAreaUm2 = f.optDouble("grainParticleAreaUm2", d.filmSimLook.grainParticleAreaUm2.toDouble()).toFloat(),
            grainParticleScaleR = f.optDouble("grainParticleScaleR", d.filmSimLook.grainParticleScaleR.toDouble()).toFloat(),
            grainParticleScaleG = f.optDouble("grainParticleScaleG", d.filmSimLook.grainParticleScaleG.toDouble()).toFloat(),
            grainParticleScaleB = f.optDouble("grainParticleScaleB", d.filmSimLook.grainParticleScaleB.toDouble()).toFloat(),
            grainParticleScaleLayer0 = f.optDouble("grainParticleScaleLayer0", d.filmSimLook.grainParticleScaleLayer0.toDouble()).toFloat(),
            grainParticleScaleLayer1 = f.optDouble("grainParticleScaleLayer1", d.filmSimLook.grainParticleScaleLayer1.toDouble()).toFloat(),
            grainParticleScaleLayer2 = f.optDouble("grainParticleScaleLayer2", d.filmSimLook.grainParticleScaleLayer2.toDouble()).toFloat(),
            grainDensityMinR = f.optDouble("grainDensityMinR", d.filmSimLook.grainDensityMinR.toDouble()).toFloat(),
            grainDensityMinG = f.optDouble("grainDensityMinG", d.filmSimLook.grainDensityMinG.toDouble()).toFloat(),
            grainDensityMinB = f.optDouble("grainDensityMinB", d.filmSimLook.grainDensityMinB.toDouble()).toFloat(),
            grainUniformityR = f.optDouble("grainUniformityR", d.filmSimLook.grainUniformityR.toDouble()).toFloat(),
            grainUniformityG = f.optDouble("grainUniformityG", d.filmSimLook.grainUniformityG.toDouble()).toFloat(),
            grainUniformityB = f.optDouble("grainUniformityB", d.filmSimLook.grainUniformityB.toDouble()).toFloat(),
            grainFinalBlurUm = f.optDouble("grainFinalBlurUm", d.filmSimLook.grainFinalBlurUm.toDouble()).toFloat(),
            grainBlurDyeCloudsUm = f.optDouble("grainBlurDyeCloudsUm", d.filmSimLook.grainBlurDyeCloudsUm.toDouble()).toFloat(),
            grainMicroStructureScale = f.optDouble("grainMicroStructureScale", d.filmSimLook.grainMicroStructureScale.toDouble()).toFloat(),
            grainMicroStructureSigmaNm = f.optDouble("grainMicroStructureSigmaNm", d.filmSimLook.grainMicroStructureSigmaNm.toDouble()).toFloat(),
            cameraUvCutNm = f.optDouble("cameraUvCutNm", d.filmSimLook.cameraUvCutNm.toDouble()).toFloat(),
            cameraIrCutNm = f.optDouble("cameraIrCutNm", d.filmSimLook.cameraIrCutNm.toDouble()).toFloat(),
            dirCouplersAmount = f.optDouble("dirCouplersAmount", d.filmSimLook.dirCouplersAmount.toDouble()).toFloat().coerceIn(0f, 1f),
            dirCouplersDiffusionUm = f.optDouble("dirCouplersDiffusionUm", d.filmSimLook.dirCouplersDiffusionUm.toDouble()).toFloat(),
            dirCouplersDiffusionTailUm = f.optDouble("dirCouplersDiffusionTailUm", d.filmSimLook.dirCouplersDiffusionTailUm.toDouble()).toFloat(),
            dirCouplersDiffusionTailWeight = f.optDouble("dirCouplersDiffusionTailWeight", d.filmSimLook.dirCouplersDiffusionTailWeight.toDouble()).toFloat(),
            dirCouplersInhibitionSameLayer = f.optDouble("dirCouplersInhibitionSameLayer", d.filmSimLook.dirCouplersInhibitionSameLayer.toDouble()).toFloat(),
            dirCouplersInhibitionInterlayer = f.optDouble("dirCouplersInhibitionInterlayer", d.filmSimLook.dirCouplersInhibitionInterlayer.toDouble()).toFloat(),
            dirCouplersGammaSameLayerR = f.optDouble("dirCouplersGammaSameLayerR", d.filmSimLook.dirCouplersGammaSameLayerR.toDouble()).toFloat(),
            dirCouplersGammaSameLayerG = f.optDouble("dirCouplersGammaSameLayerG", d.filmSimLook.dirCouplersGammaSameLayerG.toDouble()).toFloat(),
            dirCouplersGammaSameLayerB = f.optDouble("dirCouplersGammaSameLayerB", d.filmSimLook.dirCouplersGammaSameLayerB.toDouble()).toFloat(),
            dirCouplersGammaRToG = f.optDouble("dirCouplersGammaRToG", d.filmSimLook.dirCouplersGammaRToG.toDouble()).toFloat(),
            dirCouplersGammaRToB = f.optDouble("dirCouplersGammaRToB", d.filmSimLook.dirCouplersGammaRToB.toDouble()).toFloat(),
            dirCouplersGammaGToR = f.optDouble("dirCouplersGammaGToR", d.filmSimLook.dirCouplersGammaGToR.toDouble()).toFloat(),
            dirCouplersGammaGToB = f.optDouble("dirCouplersGammaGToB", d.filmSimLook.dirCouplersGammaGToB.toDouble()).toFloat(),
            dirCouplersGammaBToR = f.optDouble("dirCouplersGammaBToR", d.filmSimLook.dirCouplersGammaBToR.toDouble()).toFloat(),
            dirCouplersGammaBToG = f.optDouble("dirCouplersGammaBToG", d.filmSimLook.dirCouplersGammaBToG.toDouble()).toFloat(),
            scannerEnabled = f.optBoolean("scannerEnabled", d.filmSimLook.scannerEnabled),
            scannerWhiteCorrection = f.optBoolean("scannerWhiteCorrection", d.filmSimLook.scannerWhiteCorrection),
            scannerBlackCorrection = f.optBoolean("scannerBlackCorrection", d.filmSimLook.scannerBlackCorrection),
            scannerWhiteLevel = f.optDouble("scannerWhiteLevel", d.filmSimLook.scannerWhiteLevel.toDouble()).toFloat(),
            scannerBlackLevel = f.optDouble("scannerBlackLevel", d.filmSimLook.scannerBlackLevel.toDouble()).toFloat(),
            glarePercent = f.optDouble("glarePercent", d.filmSimLook.glarePercent.toDouble()).toFloat(),
            glareRoughness = f.optDouble("glareRoughness", d.filmSimLook.glareRoughness.toDouble()).toFloat(),
            glareBlur = f.optDouble("glareBlur", d.filmSimLook.glareBlur.toDouble()).toFloat(),
            scannerMtf50LpMm = f.optDouble("scannerMtf50LpMm", d.filmSimLook.scannerMtf50LpMm.toDouble()).toFloat(),
            scannerUnsharpRadiusUm = f.optDouble("scannerUnsharpRadiusUm", d.filmSimLook.scannerUnsharpRadiusUm.toDouble()).toFloat(),
            scannerUnsharpAmount = f.optDouble("scannerUnsharpAmount", d.filmSimLook.scannerUnsharpAmount.toDouble()).toFloat(),
            halationEnabled = f.optBoolean("halationEnabled", d.filmSimLook.halationEnabled),
            scatterAmount = f.optDouble("scatterAmount", d.filmSimLook.scatterAmount.toDouble()).toFloat(),
            scatterScale = f.optDouble("scatterScale", d.filmSimLook.scatterScale.toDouble()).toFloat(),
            halationAmount = f.optDouble("halationAmount", d.filmSimLook.halationAmount.toDouble()).toFloat(),
            halationScale = f.optDouble("halationScale", d.filmSimLook.halationScale.toDouble()).toFloat(),
            halationStrengthR = f.optDouble("halationStrengthR", d.filmSimLook.halationStrengthR.toDouble()).toFloat(),
            halationStrengthG = f.optDouble("halationStrengthG", d.filmSimLook.halationStrengthG.toDouble()).toFloat(),
            halationStrengthB = f.optDouble("halationStrengthB", d.filmSimLook.halationStrengthB.toDouble()).toFloat(),
            halationFirstSigmaUmR = f.optDouble("halationFirstSigmaUmR", d.filmSimLook.halationFirstSigmaUmR.toDouble()).toFloat(),
            halationFirstSigmaUmG = f.optDouble("halationFirstSigmaUmG", d.filmSimLook.halationFirstSigmaUmG.toDouble()).toFloat(),
            halationFirstSigmaUmB = f.optDouble("halationFirstSigmaUmB", d.filmSimLook.halationFirstSigmaUmB.toDouble()).toFloat(),
            halationBoostEv = f.optDouble("halationBoostEv", d.filmSimLook.halationBoostEv.toDouble()).toFloat(),
            halationBoostRange = f.optDouble("halationBoostRange", d.filmSimLook.halationBoostRange.toDouble()).toFloat(),
            halationProtectEv = f.optDouble("halationProtectEv", d.filmSimLook.halationProtectEv.toDouble()).toFloat(),
            cameraDiffusionEnabled = f.optBoolean("cameraDiffusionEnabled", d.filmSimLook.cameraDiffusionEnabled),
            cameraDiffusionFamily = f.optInt("cameraDiffusionFamily", d.filmSimLook.cameraDiffusionFamily),
            cameraDiffusionStrength = f.optDouble("cameraDiffusionStrength", d.filmSimLook.cameraDiffusionStrength.toDouble()).toFloat(),
            cameraDiffusionSpatialScale = f.optDouble("cameraDiffusionSpatialScale", d.filmSimLook.cameraDiffusionSpatialScale.toDouble()).toFloat(),
            cameraDiffusionHaloWarmth = f.optDouble("cameraDiffusionHaloWarmth", d.filmSimLook.cameraDiffusionHaloWarmth.toDouble()).toFloat(),
            cameraDiffusionCoreIntensity = f.optDouble("cameraDiffusionCoreIntensity", d.filmSimLook.cameraDiffusionCoreIntensity.toDouble()).toFloat(),
            cameraDiffusionCoreSize = f.optDouble("cameraDiffusionCoreSize", d.filmSimLook.cameraDiffusionCoreSize.toDouble()).toFloat(),
            cameraDiffusionHaloIntensity = f.optDouble("cameraDiffusionHaloIntensity", d.filmSimLook.cameraDiffusionHaloIntensity.toDouble()).toFloat(),
            cameraDiffusionHaloSize = f.optDouble("cameraDiffusionHaloSize", d.filmSimLook.cameraDiffusionHaloSize.toDouble()).toFloat(),
            cameraDiffusionBloomIntensity = f.optDouble("cameraDiffusionBloomIntensity", d.filmSimLook.cameraDiffusionBloomIntensity.toDouble()).toFloat(),
            cameraDiffusionBloomSize = f.optDouble("cameraDiffusionBloomSize", d.filmSimLook.cameraDiffusionBloomSize.toDouble()).toFloat(),
            printDiffusionEnabled = f.optBoolean("printDiffusionEnabled", d.filmSimLook.printDiffusionEnabled),
            printDiffusionFamily = f.optInt("printDiffusionFamily", d.filmSimLook.printDiffusionFamily),
            printDiffusionStrength = f.optDouble("printDiffusionStrength", d.filmSimLook.printDiffusionStrength.toDouble()).toFloat(),
            printDiffusionSpatialScale = f.optDouble("printDiffusionSpatialScale", d.filmSimLook.printDiffusionSpatialScale.toDouble()).toFloat(),
            printDiffusionHaloWarmth = f.optDouble("printDiffusionHaloWarmth", d.filmSimLook.printDiffusionHaloWarmth.toDouble()).toFloat(),
            printDiffusionCoreIntensity = f.optDouble("printDiffusionCoreIntensity", d.filmSimLook.printDiffusionCoreIntensity.toDouble()).toFloat(),
            printDiffusionCoreSize = f.optDouble("printDiffusionCoreSize", d.filmSimLook.printDiffusionCoreSize.toDouble()).toFloat(),
            printDiffusionHaloIntensity = f.optDouble("printDiffusionHaloIntensity", d.filmSimLook.printDiffusionHaloIntensity.toDouble()).toFloat(),
            printDiffusionHaloSize = f.optDouble("printDiffusionHaloSize", d.filmSimLook.printDiffusionHaloSize.toDouble()).toFloat(),
            printDiffusionBloomIntensity = f.optDouble("printDiffusionBloomIntensity", d.filmSimLook.printDiffusionBloomIntensity.toDouble()).toFloat(),
            printDiffusionBloomSize = f.optDouble("printDiffusionBloomSize", d.filmSimLook.printDiffusionBloomSize.toDouble()).toFloat()
        )
        require(film.toFloatArray().all { it.isFinite() }) { "Invalid Film Sim recipe" }
        require(listOf(tone.renderExposure, tone.blacks, tone.shadows, tone.contrast, tone.midtones,
            tone.highlights, tone.whites, tone.saturation, tone.vibrance, tone.colorRenderingStrength,
            tone.wbTemperature, tone.wbTint, tone.jpegQuality).all { it.isFinite() }) { "Invalid tone recipe" }
        require(TonemapCatalog.all.all { tone.valueFor(it) in it.minimum..it.maximum } &&
            tone.jpegQuality in 95f..100f &&
            listOf(tone.colorRenderingStrength, tone.wbTemperature, tone.wbTint).all { it in -100f..100f }) {
            "Tone recipe is outside supported ranges"
        }
        val profileTone = ProfileTone(tone.renderExposure, tone.blacks, tone.shadows, tone.contrast,
            tone.midtones, tone.highlights, tone.whites, tone.saturation, tone.vibrance)
        val profiles = if (j.has("editorProfiles")) LutProfileCodec.decode(j.getString("editorProfiles")) else library.userLutProfiles
        val selected = j.optString("importedProfileId").takeUnless { it.isBlank() || it == "null" }
        val embedded = j.optJSONObject("importedProfile")?.let { p ->
            val stages = p.getJSONArray("stages")
            ImportedLutProfile(p.getString("id"), p.getString("name"), List(stages.length()) { i ->
                val stage = stages.getJSONObject(i)
                ImportedLutStage("stage-$i", stage.getString("name"), stage.getString("relativePath"))
            }, LutGamut.valueOf(p.getString("inputGamut")), LutTransfer.valueOf(p.getString("inputTransfer")),
                LutGamut.valueOf(p.getString("outputGamut")), LutTransfer.valueOf(p.getString("outputTransfer")),
                AfterLutAction.valueOf(p.getString("afterLut")), profileTone)
        }
        // AgX recipes carry their preset and every control (preset defaults fill gaps).
        val agx = j.optJSONObject("agx")?.let { a ->
            val preset = AgxPreset.entries.firstOrNull { it.name == a.optString("preset") } ?: AgxPreset.Default
            preset to AgxCatalog.sanitized(AgxCatalog.all.fold(preset.defaults) { acc, spec ->
                acc.with(spec.parameter, a.optDouble(spec.jsonKey, acc.valueOf(spec.parameter).toDouble()).toFloat())
            }, preset.defaults)
        }
        val agxLook = agx?.let { (preset, values) ->
            val a = j.getJSONObject("agx")
            if (a.has("lookId")) library.agxLooks.firstOrNull { it.id == a.optString("lookId") && it.base == preset }
            else library.agxLooks.firstOrNull { it.base == preset && it.values == values }
        }
        val profile = when {
            j.optString("colorRenderProfile") == ColorRenderProfile.SRgb.name -> ColorRenderProfile.SRgb
            j.optString("colorRenderProfile") == ColorRenderProfile.Rec709.name -> ColorRenderProfile.Rec709
            j.optString("colorRenderProfile") == ColorRenderProfile.AgX.name -> ColorRenderProfile.AgX
            selected != null -> ColorRenderProfile.UserLut
            else -> ColorRenderProfile.RawrBase
        }
        val local = j.optJSONObject("localToneTuning") ?: j.optJSONObject("localTone") ?: JSONObject()
        val tuning = LocalToneTuning(local.optDouble("highlightsEv", 2.0).toFloat(),
            local.optDouble("sigma", 5.0).toFloat(), local.optInt("coarsestMip", 6),
            local.optBoolean("boostLocalContrast", false),
            local.optDouble("shadowDetail", LocalToneLimits.DEFAULT_SHADOW_DETAIL.toDouble()).toFloat()).sanitized()
        return d.copy(imageTone = tone, localToneTuning = tuning,
            colorRenderProfile = profile,
            srgbTone = if (profile == ColorRenderProfile.SRgb) profileTone else d.srgbTone,
            rec709Tone = if (profile == ColorRenderProfile.Rec709) profileTone else d.rec709Tone,
            agxTone = if (profile == ColorRenderProfile.AgX) profileTone else d.agxTone,
            agxPreset = agx?.first ?: d.agxPreset,
            selectedAgxLookId = agxLook?.id,
            agxValues = agx?.let { d.agxValues + it } ?: d.agxValues,
            rawrBaseTone = if (profile == ColorRenderProfile.RawrBase) profileTone else d.rawrBaseTone,
            filmSimEnabled = j.optBoolean("filmSimEnabled"), filmSimLook = film,
            // The preset library is shared with Settings: a draft's frozen copy
            // would resurrect presets deleted since, and the editor syncs back.
            filmPresets = library.filmPresets,
            selectedFilmPresetId = j.optString("editorFilmPresetId").takeIf { it.isNotBlank() && it != "null" },
            selectedUserLutProfileId = selected.takeIf { profile == ColorRenderProfile.UserLut },
            userLutProfiles = (profiles.filterNot { it.id == embedded?.id } + listOfNotNull(embedded)).map {
                if (it.id == selected) it.copy(tone = profileTone) else it
            },
            photoLensShadingEnabled = j.optBoolean("lensShadingCorrectionEnabled", true),
            distortionCorrectionEnabled = j.optBoolean("distortionCorrectionEnabled", true),
            photoHighlightEnabled = j.optBoolean("highlightReconstructionEnabled", true),
            photoHighlightMethod = j.optInt("highlightReconstructionMethod", 0).coerceIn(0, 1),
            photoHighlightThreshold = j.optDouble("highlightThreshold", 1.0).toFloat().coerceIn(0.5f, 2f),
            photoHighlightCompression = j.optDouble("highlightCompression", 45.0).toFloat().coerceIn(0f, 300f),
            ultraHdrEnabled = j.optBoolean("ultraHdrEnabled", d.ultraHdrEnabled),
            demosaicAlgorithm = DemosaicAlgorithm.valueOf(j.optString("demosaicAlgorithm", "Rcd")),
            dualAutoContrast = j.optBoolean("dualAutoContrast", true),
            dualContrastPercent = j.optDouble("dualContrastPercent", 20.0).toFloat().coerceIn(0f, 100f),
            photoDefringeEdgeThreshold = j.optDouble("defringeEdgeThreshold", .02).toFloat(),
            photoDefringeLumaFloor = j.optDouble("defringeLumaFloor", .08).toFloat(),
            photoFccSteps = j.optInt("fccSteps", 1), photoDefringeEnabled = j.optBoolean("defringeEnabled", true),
            photoDefringeStrength = j.optDouble("defringeStrength", 1.0).toFloat(),
            // DNGs captured before capture sharpening carry no key: off.
            photoCaptureSharpeningEnabled = j.optBoolean("captureSharpeningEnabled", false),
            photoCaptureSharpeningLevel = CaptureSharpeningLevel.entries
                .firstOrNull { it.name == j.optString("captureSharpeningLevel") } ?: CaptureSharpeningLevel.Low,
            photoDenoise = DenoiseConfig.fromLegacy(
                enabled = j.optBoolean("denoiseEnabled", false),
                waveletStrength = j.optDouble("denoiseStrength", 1.0).toFloat(),
                waveletDetail = j.optDouble("denoiseDetail", 1.0).toFloat(),
                waveletLuma = j.optDouble("denoiseLuma", 0.25).toFloat(),
                waveletScales = j.optInt("denoiseScales", 7)
            ))
    }
    fun neutral(library: SettingsValues): SettingsValues = SettingsCatalog.initialState().values.copy(
        userLutProfiles = library.userLutProfiles, filmPresets = library.filmPresets, agxLooks = library.agxLooks,
        selectedUserLutProfileId = null, filmSimEnabled = false, rawrBaseTone = ProfileTone.Neutral,
        photoLensShadingEnabled = true, distortionCorrectionEnabled = true,
        saveLocationId = library.saveLocationId)
}
