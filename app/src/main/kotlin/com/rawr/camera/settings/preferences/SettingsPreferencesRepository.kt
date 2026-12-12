package com.rawr.camera.settings.preferences

import com.rawr.camera.settings.model.AgxCatalog
import com.rawr.camera.settings.model.AgxParameter
import com.rawr.camera.settings.model.AgxPreset
import com.rawr.camera.settings.model.AgxValues
import com.rawr.camera.settings.model.LocalToneTuning
import com.rawr.camera.settings.model.LOCAL_TONE_CONTROLS_VISIBLE
import com.rawr.camera.settings.model.PhotoToneMapping
import com.rawr.camera.settings.model.LocalToneLimits
import com.rawr.camera.settings.model.MAX_BURST_FRAMES
import com.rawr.camera.settings.model.ProfileTone
import com.rawr.camera.settings.model.RawrAeSettings
import com.rawr.camera.settings.model.RawrShutterLimit
import com.rawr.camera.settings.model.VideoLogProfile

import android.content.Context
import androidx.datastore.preferences.core.MutablePreferences
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.booleanPreferencesKey
import androidx.datastore.preferences.core.edit
import androidx.datastore.preferences.core.longPreferencesKey
import androidx.datastore.preferences.core.emptyPreferences
import androidx.datastore.preferences.core.floatPreferencesKey
import androidx.datastore.preferences.core.intPreferencesKey
import androidx.datastore.preferences.core.longPreferencesKey
import androidx.datastore.preferences.core.stringPreferencesKey
import androidx.datastore.preferences.preferencesDataStore
import com.rawr.camera.model.CaptureControlLayout
import org.json.JSONObject
import com.rawr.camera.model.ControlSurfaceStyle
import com.rawr.camera.model.ImageToneState
import com.rawr.camera.model.OverlayMode
import com.rawr.camera.model.ScopeType
import com.rawr.camera.model.TonemapControlContract
import com.rawr.camera.settings.model.DenoiseConfig
import com.rawr.camera.settings.model.MultiframeTuning
import com.rawr.camera.settings.model.SettingsValues
import com.rawr.camera.settings.model.LensLook
import com.rawr.camera.settings.model.KeyframeInterval
import com.rawr.camera.settings.model.VideoAudioCodec
import com.rawr.camera.settings.model.VideoAudioRoute
import com.rawr.camera.settings.model.VideoAudioSource
import com.rawr.camera.settings.model.VideoBitrateMode
import com.rawr.camera.settings.model.VideoEncoderConfig
import com.rawr.camera.settings.model.toLegacy
import com.rawr.camera.settings.model.withTeleLensIds
import java.io.IOException
import kotlin.math.abs
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.emitAll
import com.rawr.camera.integration.DeviceLensDefaults
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.catch
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.flow.filterNotNull
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private val Context.captureSettingsDataStore by preferencesDataStore(name = "capture_settings")

/** Durable storage for global user preferences only. */
class SettingsPreferencesRepository(context: Context, private val defaults: SettingsValues) {
    private val dataStore = context.applicationContext.captureSettingsDataStore

    val values: Flow<SettingsValues> =
        dataStore.data
            .catch { error ->
                android.util.Log.e("RawrSettings", "Unable to read saved settings", error)
                if (error is IOException) emit(emptyPreferences()) else throw error
            }.map(::decode)

    /** One-time addition to existing lens lists; removals made after this update stay removed. */
    internal suspend fun seedBundledDcps(deviceDefaults: List<com.rawr.camera.settings.model.LensProfile>) {
        if (deviceDefaults.none { it.image.availableDcps.isNotEmpty() }) return
        dataStore.edit { seedBundledDcps(it, deviceDefaults) }
    }

    internal fun seedBundledDcps(p: MutablePreferences, deviceDefaults: List<com.rawr.camera.settings.model.LensProfile>) {
        if ((p[Keys.schemaVersion] ?: LEGACY_SCHEMA_VERSION) > CURRENT_SCHEMA_VERSION ||
            (p[Keys.bundledDcpVersion] ?: 0) >= BundledDcpProfiles.VERSION ||
            deviceDefaults.none { it.image.availableDcps.isNotEmpty() }) return
        // Leave null as "use device defaults". Custom routes keep all their fields and selection.
        LensProfileCodec.decode(p[Keys.lensProfiles])?.let { lenses ->
            p[Keys.lensProfiles] = LensProfileCodec.encode(BundledDcpProfiles.merge(lenses, deviceDefaults))
        }
        p[Keys.bundledDcpVersion] = BundledDcpProfiles.VERSION
    }

    suspend fun save(values: SettingsValues) {
        try {
            dataStore.edit { prefs -> encode(prefs, values) }
        } catch (e: kotlinx.coroutines.CancellationException) {
            throw e
        } catch (e: Exception) {
            android.util.Log.e("RawrSettings", "Unable to persist settings", e)
            throw e
        }
    }

    /** The exact key set [save] would persist for [values], for backups. */
    fun encodeForBackup(values: SettingsValues): Preferences =
        androidx.datastore.preferences.core.mutablePreferencesOf().also { encode(it, values) }

    /** Decodes backed-up keys through the same migrations as stored settings; null if from a newer schema. */
    fun decodeBackup(p: Preferences): SettingsValues? {
        val version = p[Keys.schemaVersion] ?: LEGACY_SCHEMA_VERSION
        return if (version > CURRENT_SCHEMA_VERSION) null else decode(p)
    }

    private fun decode(p: Preferences): SettingsValues {
        val storedVersion = p[Keys.schemaVersion] ?: LEGACY_SCHEMA_VERSION
        if (storedVersion > CURRENT_SCHEMA_VERSION || storedVersion < LEGACY_SCHEMA_VERSION) return defaults
        val decoded = decodeKnownFields(p)
        return migrateDecodedValues(
            storedVersion,
            decoded,
            hasPersistedSaturation = p[Keys.saturation] != null,
            hasPersistedVibrance = p[Keys.vibrance] != null
        ).withTeleLensIds()
    }

    /**
     * Explicit migration boundary for stable IDs/enums persisted across app versions. Version 0 is
     * the pre-versioned v0.7 layout and is structurally identical to v1, so its migration is
     * intentionally identity. Future permanent ID renames/removals belong here, never in runtime
     * capability reconciliation.
     */
    private fun migrateDecodedValues(
        fromVersion: Int,
        decoded: SettingsValues,
        hasPersistedSaturation: Boolean,
        hasPersistedVibrance: Boolean
    ): SettingsValues {
        var version = fromVersion
        var values = decoded
        while (version < CURRENT_SCHEMA_VERSION) {
            values =
                when (version) {
                    0 -> {
                        values
                    }

                    // v0 -> v1: establish schema version; no semantic key changes.
                    1 -> {
                        values.copy(
                            imageTone =
                                values.imageTone.copy(
                                    blacks =
                                        if (values.imageTone.blacks ==
                                            0f
                                        ) {
                                            defaults.imageTone.blacks
                                        } else {
                                            values.imageTone.blacks
                                        },
                                    contrast =
                                        if (values.imageTone.contrast ==
                                            0f
                                        ) {
                                            defaults.imageTone.contrast
                                        } else {
                                            values.imageTone.contrast
                                        },
                                    whites =
                                        if (values.imageTone.whites ==
                                            0.75f
                                        ) {
                                            defaults.imageTone.whites
                                        } else {
                                            values.imageTone.whites
                                        },
                                    saturation =
                                        if (values.imageTone.saturation ==
                                            0f
                                        ) {
                                            defaults.imageTone.saturation
                                        } else {
                                            values.imageTone.saturation
                                        }
                                )
                        )
                    }

                    2 -> {
                        values
                    }

                    // v2 -> v3: add RAW AE boolean; absent key decodes to the existing default (off).
                    3 -> {
                        values.copy(
                            imageTone =
                                values.imageTone.copy(
                                    outputColorSpaceId = "output.srgb",
                                    transferFunctionId = "transfer.srgb",
                                    jpegQuality = values.imageTone.jpegQuality.takeIf { it in 95f..100f } ?: 98f,
                                    jpegChromaSubsamplingId = "jpeg.420"
                                )
                        )
                    }

                    4 -> {
                        values
                    }

                    // v4 -> v5: add durable capture-screen presentation + debug preferences.
                    5 -> {
                        values
                    }

                    // v5 -> v6: add still-capture demosaic selection; absent key defaults to RCD.
                    6 -> {
                        values.copy(
                            imageTone =
                                values.imageTone.copy(
                                    shadows = 0f,
                                    contrast = 0f,
                                    midtones = 0f,
                                    highlights = 0f
                                )
                        )
                    }

                    // v6 -> v7: Tonemap v2 creative controls use conventional -100..+100 semantics.
                    7 -> {
                        values
                    }

                    // v7 -> v8: add Dual auto-threshold + remembered manual threshold.
                    8 -> {
                        values.copy(
                            imageTone =
                                values.imageTone.copy(
                                    blacks =
                                        TonemapControlContract.blackUiFromLegacyNative(
                                            values.imageTone.blacks
                                        ),
                                    whites =
                                        TonemapControlContract.whiteUiFromLegacyNative(
                                            values.imageTone.whites
                                        )
                                )
                        )
                    }

                    // v8 -> v9: expose Blacks/Whites as normalized photographic controls.
                    9 -> {
                        values
                    }

                    // v9 -> v10: add Experimental Zero Copy debug preference; absent key defaults off.
                    10 -> {
                        values
                    }

                    // v10 -> v11: gate persistent diagnostic files; absent key defaults off.
                    11 -> {
                        values.copy(
                            imageTone =
                                migrateV11ColorControls(
                                    values.imageTone,
                                    defaults.imageTone,
                                    hasPersistedSaturation,
                                    hasPersistedVibrance
                                )
                        )
                    }

                    // v11 -> v12: color controls become conventional -100..+100 semantics.
                    12 -> {
                        values
                    }

                    // v12 -> v13: add persisted FCC steps; absent key preserves FCC1 behavior.
                    13 -> {
                        values
                    }

                    // v13 -> v14: add user LUT profiles + lens shading; absent keys preserve defaults.
                    14 -> {
                        values
                    }

                    // v14 -> v15: add app-local GPU driver selection; absent keys default disabled.
                    15 -> {
                        values
                    }

                    // v15 -> v16: add selectable RAW AE strategy; absent key preserves Rawr strategy.
                    16 -> {
                        values
                    }

                    // v16 -> v17: add persisted multiframe tuning; absent keys retain validated defaults.
                    17 -> {
                        values
                    }

                    // v17 -> v18: remove the obsolete Rawr/Hybrid strategy selector.
                    18 -> {
                        values
                    }

                    // v18 -> v19: add opt-in Camera2 noise model; absent key defaults off.
                    19 -> {
                        values
                    }

                    // v19 -> v20: replace the Camera2 toggle with a three-way noise-profile selector.
                    20 -> {
                        values.copy(
                            multiframeTuning = values.multiframeTuning.sanitized(defaults.multiframeTuning)
                        )
                    }

                    // v21 -> v22: bandwidth/coverage knobs plus the researched
                    // operating point. Absent keys take the new defaults.
                    21 -> {
                        values.copy(
                            multiframeTuning = values.multiframeTuning.sanitized(defaults.multiframeTuning)
                        )
                    }

                    // v22 -> v23: TONE is per-profile. Seed RAWR NTRL's tone
                    // from the legacy global tone; LUT profiles start neutral.
                    // Decoded payloads without the new keys already fall back
                    // the same way in decodeKnownFields.
                    22 -> {
                        values.copy(rawrBaseTone = values.profileToneFromLegacyImageTone())
                    }

                    // v23 -> v24: add global multiframe base-frame mode; absent key defaults to Middle.
                    23 -> {
                        values
                    }

                    // v24 -> v25: add persistent render-engine toggle; absent key defaults off.
                    24 -> {
                        values
                    }

                    // v25 -> v26: add capture control layout (Classic rails vs
                    // Compact V2 buttons); absent key defaults to Classic.
                    25 -> {
                        values
                    }

                    // v26 -> v27: Compact layout + Basic surface become the
                    // default; existing installs move to the new defaults one-time.
                    26 -> {
                        values.copy(
                            controlSurfaceStyle = ControlSurfaceStyle.Basic,
                            captureControlLayout = CaptureControlLayout.Compact
                        )
                    }

                    // v27 -> v28: add profiled wavelet denoise toggle + raw
                    // strength/detail; absent keys default off.
                    27 -> {
                        values
                    }

                    // v28 -> v29: add capture mode + video resolution/fps;
                    // absent keys default to Photo / 1080p / 30.
                    28 -> {
                        values
                    }

                    // v29 -> v30: decouple Photo/Video image stages. Photo
                    // inherits the legacy shared values (mapped in
                    // decodeKnownFields); every video enable is forced off
                    // so existing users keep their stills behavior and opt
                    // video stages in explicitly. Video strengths were
                    // seeded from the legacy values at decode time.
                    29 -> {
                        values.copy(
                            videoFccEnabled = false,
                            videoDefringeEnabled = false,
                            videoDenoiseEnabled = false,
                            videoLensShadingEnabled = false,
                            videoHighlightEnabled = false
                        )
                    }

                    // v30 -> v31: multiframe retune. Earlier tuning was found
                    // against noise models that overstated variance ~20-400x
                    // and a merge with partial LK coverage, so saved values no
                    // longer mean what they did. Reset the tuning (keeping the
                    // chosen output resolution); noise is now always burst-fitted.
                    30 -> values.copy(multiframeTuning = defaults.multiframeTuning)

                    // v31 -> v32: merge kernel defaults moved (those tunings no longer exist).
                    31 -> values

                    // v32 -> v33: keep tonemap / post-demosaic engines between
                    // shots by default. Rebuilding them cost ~390 ms per still
                    // (pipeline compile); pixel memory is still freed per shot.
                    32 -> {
                        values.copy(persistentEngineEnabled = true)
                    }

                    33 -> migrateV33RenderProfiles(values)
                    // v34 -> v35: user lens profiles; absent means the device's built-in lenses.
                    34 -> values
                    // v35 -> v36: last used lens; absent means the profile's first lens.
                    35 -> values
                    // v36 -> v37: AgX render profile; absent keys use AgX defaults.
                    36 -> values
                    // v37 -> v38: lens shading correction defaults on for photo and video;
                    // existing installs move to it one-time (it can be turned off again).
                    37 -> migrateV37LensShadingDefaults(values)
                    else -> {
                        return defaults
                    }
                }
            version++
        }
        return values
    }

    private fun decodeKnownFields(p: Preferences): SettingsValues {
        val d = defaults
        val tone = d.imageTone
        // v23 keys; absent (pre-v23 installs) → seed RAWR NTRL from the
        // legacy global tone so existing looks are preserved.
        val hasRawrTone = p[Keys.rawrToneRenderExposure] != null
        val legacyTone =
            ImageToneState(
                renderExposure = p[Keys.renderExposure] ?: tone.renderExposure,
                blacks = p[Keys.blacks] ?: tone.blacks,
                shadows = p[Keys.shadows] ?: tone.shadows,
                contrast = p[Keys.contrast] ?: tone.contrast,
                midtones = p[Keys.midtones] ?: tone.midtones,
                highlights = p[Keys.highlights] ?: tone.highlights,
                whites = p[Keys.whites] ?: tone.whites,
                saturation = p[Keys.saturation] ?: tone.saturation,
                vibrance = p[Keys.vibrance] ?: tone.vibrance,
                colorRenderingStrength = p[Keys.colorRenderingStrength] ?: tone.colorRenderingStrength,
                wbTemperature = p[Keys.wbTemperature] ?: tone.wbTemperature,
                wbTint = p[Keys.wbTint] ?: tone.wbTint,
                outputColorSpaceId = p[Keys.outputColorSpaceId] ?: tone.outputColorSpaceId,
                transferFunctionId = p[Keys.transferFunctionId] ?: tone.transferFunctionId,
                jpegQuality = p[Keys.jpegQuality] ?: tone.jpegQuality,
                jpegChromaSubsamplingId = p[Keys.jpegChromaSubsamplingId] ?: tone.jpegChromaSubsamplingId
            )
        val rawrBaseTone =
            if (hasRawrTone) {
                com.rawr.camera.settings.model.ProfileTone(
                    renderExposure = p[Keys.rawrToneRenderExposure] ?: d.rawrBaseTone.renderExposure,
                    blacks = p[Keys.rawrToneBlacks] ?: d.rawrBaseTone.blacks,
                    shadows = p[Keys.rawrToneShadows] ?: d.rawrBaseTone.shadows,
                    contrast = p[Keys.rawrToneContrast] ?: d.rawrBaseTone.contrast,
                    midtones = p[Keys.rawrToneMidtones] ?: d.rawrBaseTone.midtones,
                    highlights = p[Keys.rawrToneHighlights] ?: d.rawrBaseTone.highlights,
                    whites = p[Keys.rawrToneWhites] ?: d.rawrBaseTone.whites,
                    saturation = p[Keys.rawrToneSaturation] ?: d.rawrBaseTone.saturation,
                    vibrance = p[Keys.rawrToneVibrance] ?: d.rawrBaseTone.vibrance
                )
            } else {
                com.rawr.camera.settings.model.ProfileTone(
                    renderExposure = legacyTone.renderExposure,
                    blacks = legacyTone.blacks,
                    shadows = legacyTone.shadows,
                    contrast = legacyTone.contrast,
                    midtones = legacyTone.midtones,
                    highlights = legacyTone.highlights,
                    whites = legacyTone.whites,
                    saturation = legacyTone.saturation,
                    vibrance = legacyTone.vibrance
                )
            }
        val agxPreset = enumOrDefault(p[Keys.agxPreset], d.agxPreset)
        val videoAgxPreset = enumOrDefault(p[Keys.videoAgxPreset], d.videoAgxPreset)
        val agxValues = decodeAgxValues(p[Keys.agxValues])
        val agxLooks = LookFileCodec.decodeAgxLooks(p[Keys.agxLooks])
        // Older installs inferred selection from equal controls. Infer it only
        // when the identity key is absent; an empty key explicitly selects a built-in.
        fun savedAgxId(key: Preferences.Key<String>, preset: AgxPreset): String? =
            if (p[key] != null) p[key]?.takeIf { it.isNotEmpty() }
            else agxLooks.firstOrNull { it.base == preset && it.values == (agxValues[preset] ?: preset.defaults) }?.id
        return SettingsValues(
            saveLocationId = p[Keys.saveLocationId] ?: d.saveLocationId,
            falseColorPresetId = p[Keys.falseColorPresetId] ?: d.falseColorPresetId,
            peakingSensitivityId = p[Keys.peakingSensitivityId] ?: d.peakingSensitivityId,
            imageTone = legacyTone,
            selfTimer = enumOrDefault(p[Keys.selfTimer], d.selfTimer),
            locationTagging = p[Keys.locationTagging] ?: d.locationTagging,
            oisEnabledPreference = p[Keys.ois] ?: d.oisEnabledPreference,
            antiFlicker = enumOrDefault(p[Keys.antiFlicker], d.antiFlicker),
            exposureStep = enumOrDefault(p[Keys.exposureStep], d.exposureStep),
            highlightProtection = enumOrDefault(p[Keys.highlightProtection], d.highlightProtection),
            autoKeyExposure = enumOrDefault(p[Keys.autoKeyExposure], d.autoKeyExposure),
            // Until set, video keeps the strength it shared with photos.
            videoAutoKeyExposure = enumOrDefault(p[Keys.videoAutoKeyExposure] ?: p[Keys.autoKeyExposure], d.videoAutoKeyExposure),
            // Do not leave hidden local processing enabled in camera preferences.
            // Saved renderer recipes are independent and remain replayable.
            photoToneMapping = if (LOCAL_TONE_CONTROLS_VISIBLE)
                enumOrDefault(p[Keys.photoToneMapping], d.photoToneMapping) else PhotoToneMapping.Adaptive,
            localToneShadowsEv = LocalToneLimits.shadowsEv(p[Keys.localToneShadowsEv] ?: d.localToneShadowsEv),
            localToneTuning = LocalToneTuning(
                p[Keys.localToneHighlightsEv] ?: 2f, p[Keys.localToneSigma] ?: 5f,
                p[Keys.localToneMip] ?: 6, p[Keys.localToneBoost] ?: false,
                p[Keys.localToneDetail] ?: LocalToneLimits.DEFAULT_SHADOW_DETAIL
            ).sanitized(),
            maxPostGainId = p[Keys.maxPostGainId] ?: d.maxPostGainId,
            autoMinFpsId = p[Keys.autoMinFpsId] ?: d.autoMinFpsId,
            controlSurfaceStyle = enumOrDefault(p[Keys.controlSurfaceStyle], d.controlSurfaceStyle),
            jpegEnabled = p[Keys.jpegEnabled] ?: d.jpegEnabled,
            dngEnabled = (p[Keys.dngEnabled] ?: true) || p[Keys.jpegEnabled] == false,
            dngCompressionId =
                p[Keys.dngCompressionId]?.takeIf { it == "dng.uncompressed" || it == "dng.lossless" }
                    ?: d.dngCompressionId,
            saveBaseDng = p[Keys.saveBaseDng] ?: true,
            shutterSound = p[Keys.shutterSound] ?: d.shutterSound,
            shutterSoundFollowSystem = p[Keys.shutterSoundFollowSystem] ?: d.shutterSoundFollowSystem,
            voiceShutter = p[Keys.voiceShutter] ?: d.voiceShutter,
            watchRemote = p[Keys.watchRemote] ?: d.watchRemote,
            teleZoomStyle = p[Keys.teleZoomStyle] ?: d.teleZoomStyle,
            teleZoomAlwaysOn = p[Keys.teleZoomAlwaysOn] ?: d.teleZoomAlwaysOn,
            priorityToggleStyle = p[Keys.priorityToggleStyle] ?: d.priorityToggleStyle,
            priorityToggleIso = p[Keys.priorityToggleIso] ?: d.priorityToggleIso,
            priorityToggleShutterNs = p[Keys.priorityToggleShutterNs] ?: d.priorityToggleShutterNs,
            gridMode = enumOrDefault(p[Keys.gridMode], d.gridMode),
            lensBarGrouping = enumOrDefault(p[Keys.lensBarGrouping], d.lensBarGrouping),
            lensBarSize = enumOrDefault(p[Keys.lensBarSize], d.lensBarSize),
            showDcpQuickSelect = p[Keys.showDcpQuickSelect] ?: d.showDcpQuickSelect,
            vfShowLook = p[Keys.vfShowLook] ?: d.vfShowLook,
            vfShowExposure = p[Keys.vfShowExposure] ?: d.vfShowExposure,
            vfShowInfoBar = p[Keys.vfShowInfoBar] ?: d.vfShowInfoBar,
            vfEyeControls = p[Keys.vfEyeControls] ?: d.vfEyeControls,
            levelMeterEnabled = p[Keys.levelMeterEnabled] ?: d.levelMeterEnabled,
            lightMeterEnabled = p[Keys.lightMeterEnabled] ?: d.lightMeterEnabled,
            armedOverlays = decodeArmedOverlays(p, d.armedOverlays),
            falseColorManual = p[Keys.falseColorManual] ?: d.falseColorManual,
            activeScopes = decodeScopes(p[Keys.activeScopes], d.activeScopes),
            waveformMode = enumOrDefault(p[Keys.waveformMode], d.waveformMode),
            colorRenderProfile = enumOrDefault(p[Keys.colorRenderProfile], d.colorRenderProfile),
            rec709Tone = ProfileTone(
                renderExposure = p[Keys.rec709ToneRenderExposure] ?: 0f,
                blacks = p[Keys.rec709ToneBlacks] ?: 0f,
                shadows = p[Keys.rec709ToneShadows] ?: 0f,
                contrast = p[Keys.rec709ToneContrast] ?: 0f,
                midtones = p[Keys.rec709ToneMidtones] ?: 0f,
                highlights = p[Keys.rec709ToneHighlights] ?: 0f,
                whites = p[Keys.rec709ToneWhites] ?: 0f,
                saturation = p[Keys.rec709ToneSaturation] ?: 0f,
                vibrance = p[Keys.rec709ToneVibrance] ?: 0f
            ),
            agxTone = ProfileTone(
                renderExposure = p[Keys.agxToneRenderExposure] ?: 0f,
                blacks = p[Keys.agxToneBlacks] ?: 0f,
                shadows = p[Keys.agxToneShadows] ?: 0f,
                contrast = p[Keys.agxToneContrast] ?: 0f,
                midtones = p[Keys.agxToneMidtones] ?: 0f,
                highlights = p[Keys.agxToneHighlights] ?: 0f,
                whites = p[Keys.agxToneWhites] ?: 0f,
                saturation = p[Keys.agxToneSaturation] ?: 0f,
                vibrance = p[Keys.agxToneVibrance] ?: 0f
            ),
            agxPreset = agxPreset,
            videoAgxPreset = videoAgxPreset,
            selectedAgxLookId = savedAgxId(Keys.selectedAgxLookId, agxPreset),
            videoAgxLookId = savedAgxId(Keys.videoAgxLookId, videoAgxPreset),
            agxValues = agxValues,
            agxLooks = agxLooks,
            srgbTone = ProfileTone(
                renderExposure = p[Keys.srgbToneRenderExposure] ?: 0f,
                blacks = p[Keys.srgbToneBlacks] ?: 0f,
                shadows = p[Keys.srgbToneShadows] ?: 0f,
                contrast = p[Keys.srgbToneContrast] ?: 0f,
                midtones = p[Keys.srgbToneMidtones] ?: 0f,
                highlights = p[Keys.srgbToneHighlights] ?: 0f,
                whites = p[Keys.srgbToneWhites] ?: 0f,
                saturation = p[Keys.srgbToneSaturation] ?: 0f,
                vibrance = p[Keys.srgbToneVibrance] ?: 0f
            ),
            videoColorRenderProfile = enumOrDefault(p[Keys.videoColorRenderProfile], d.videoColorRenderProfile),
            videoUserLutProfileId = p[Keys.videoUserLutProfileId]?.takeIf { it.isNotEmpty() },
            videoLogEnabled = p[Keys.videoLogEnabled] ?: false,
            photoAspectId = p[Keys.photoAspectId] ?: d.photoAspectId,
            teleZoomMm = (p[Keys.teleZoomMm] ?: d.teleZoomMm)
                .coerceIn(com.rawr.camera.model.TeleOpticalZoom.MIN_MM, com.rawr.camera.model.TeleOpticalZoom.MAX_MM),
            videoLogProfile = enumOrDefault(p[Keys.videoLogProfile], VideoLogProfile.LogC3),
            selectedUserLutProfileId = p[Keys.selectedUserLutProfileId],
            userLutProfiles = LutProfileCodec.decode(p[Keys.userLutProfiles]),
            lensProfiles = LensProfileCodec.decode(p[Keys.lensProfiles])?.takeIf { it.isNotEmpty() },
            lastLensId = p[Keys.lastLensId]?.takeIf { it.isNotBlank() },
            captureControlLayout = enumOrDefault(p[Keys.captureControlLayout], d.captureControlLayout),
            lensVariants = decodeLensVariants(p[Keys.lensVariants]),
            controlArrangement = com.rawr.camera.model.ControlArrangement.decode(p[Keys.controlArrangement]),
            rawrBaseTone = rawrBaseTone,
            pipelineDiagnosticsEnabled = p[Keys.pipelineDiagnosticsEnabled] ?: d.pipelineDiagnosticsEnabled,
            experimentalZeroCopyEnabled = p[Keys.experimentalZeroCopyEnabled] ?: d.experimentalZeroCopyEnabled,
            experimentalMultiframeEnabled = p[Keys.experimentalMultiframeEnabled] ?: d.experimentalMultiframeEnabled,
            persistentEngineEnabled = p[Keys.persistentEngineEnabled] ?: d.persistentEngineEnabled,
            filmSimEnabled = p[Keys.filmSimEnabled] ?: d.filmSimEnabled,
            viewfinderDivisor = (p[Keys.viewfinderDivisor] ?: d.viewfinderDivisor).coerceIn(1, 4),
            videoViewfinderDivisor = (p[Keys.videoViewfinderDivisor] ?: d.videoViewfinderDivisor).coerceIn(1, 4),
            filmSimLook = FilmSimCodec.decodeLook(p[Keys.filmSimLook]) ?: d.filmSimLook,
            selectedFilmPresetId = p[Keys.selectedFilmPresetId],
            filmPresets = FilmSimCodec.decodePresets(p[Keys.filmPresets]),
            multiframeBaseFrameMode = enumOrDefault(p[Keys.multiframeBaseFrameMode], d.multiframeBaseFrameMode),
            multiframeCpuAlign = enumOrDefault(p[Keys.multiframeCpuAlign], d.multiframeCpuAlign),
            multiframeChromaDenoise = p[Keys.multiframeChromaDenoise] ?: d.multiframeChromaDenoise,
            multiframeRextureNativeRgb = p[Keys.multiframeRextureNativeRgb] ?: d.multiframeRextureNativeRgb,
            multiframeRextureDetailRestore = p[Keys.multiframeRextureDetailRestore] ?: d.multiframeRextureDetailRestore,
            multiframeRextureGrain = enumOrDefault(p[Keys.multiframeRextureGrain], d.multiframeRextureGrain),
            multiframeRextureLongFrame = p[Keys.multiframeRextureLongFrame] ?: d.multiframeRextureLongFrame,
            multiframeTuning =
                MultiframeTuning(
                    mergeAlgorithm = enumOrDefault(p[Keys.multiframeMergeAlgorithm], d.multiframeTuning.mergeAlgorithm)
                        .takeIf { it.available } ?: d.multiframeTuning.mergeAlgorithm,
                    bracketEv = p[Keys.multiframeBracketEv] ?: d.multiframeTuning.bracketEv,
                    bracketFrames = p[Keys.multiframeBracketFrames] ?: d.multiframeTuning.bracketFrames,
                    longFrameEv = p[Keys.multiframeLongFrameEv] ?: d.multiframeTuning.longFrameEv,
                    underFrames = p[Keys.multiframeUnderFrames] ?: d.multiframeTuning.underFrames,
                    underEv = p[Keys.multiframeUnderEv] ?: d.multiframeTuning.underEv,
                    maxFrames = p[Keys.multiframeMaxFrames] ?: d.multiframeTuning.maxFrames
                ).sanitized(d.multiframeTuning),
            multiframeTuningByLens = decodeMultiframeByLens(p[Keys.multiframeTuningByLens], d.multiframeTuning),
            lookByLens = decodeLookByLens(p[Keys.lookByLens]),
            sharedLook = p[Keys.sharedLook]?.let { raw -> runCatching { decodeLensLook(org.json.JSONObject(raw)) }.getOrNull() },
            customGpuDriverEnabled = p[Keys.customGpuDriverEnabled] ?: d.customGpuDriverEnabled,
            customGpuDriverName = p[Keys.customGpuDriverName] ?: d.customGpuDriverName,
            persistZslRingEnabled = p[Keys.persistZslRingEnabled] ?: d.persistZslRingEnabled,
            persistZslRingOnShutterEnabled = p[Keys.persistZslRingOnShutterEnabled] ?: d.persistZslRingOnShutterEnabled,
            demosaicAlgorithm = enumOrDefault(p[Keys.demosaicAlgorithm], d.demosaicAlgorithm),
            dualAutoContrast = p[Keys.dualAutoContrast] ?: d.dualAutoContrast,
            dualContrastPercent = (p[Keys.dualContrastPercent] ?: d.dualContrastPercent).coerceIn(0f, 100f),
            // v30 split: photo reads the new key, falling back to the
            // legacy shared key for pre-v30 installs. Video strengths
            // seed from the legacy value so enabling video later starts
            // from the user's stills operating point; enables default
            // off (forced off once more in the v29 -> v30 migration).
            photoFccSteps = (p[Keys.photoFccSteps] ?: p[Keys.fccSteps] ?: d.photoFccSteps).coerceIn(1, 8),
            videoFccEnabled = p[Keys.videoFccEnabled] ?: d.videoFccEnabled,
            photoDefringeEnabled = p[Keys.photoDefringeEnabled] ?: p[Keys.defringeEnabled] ?: d.photoDefringeEnabled,
            photoCaptureSharpeningEnabled = p[Keys.photoCaptureSharpeningEnabled] ?: d.photoCaptureSharpeningEnabled,
            photoCaptureSharpeningLevel = enumOrDefault(p[Keys.photoCaptureSharpeningLevel], d.photoCaptureSharpeningLevel),
            photoDefringeStrength = (p[Keys.photoDefringeStrength] ?: p[Keys.defringeStrength] ?: d.photoDefringeStrength).coerceIn(0f, 1f),
            photoDefringeEdgeThreshold =
                (p[Keys.photoDefringeEdgeThreshold] ?: p[Keys.defringeEdgeThreshold] ?: d.photoDefringeEdgeThreshold).coerceIn(0.005f, 0.2f),
            photoDefringeLumaFloor = (p[Keys.photoDefringeLumaFloor] ?: p[Keys.defringeLumaFloor] ?: d.photoDefringeLumaFloor).coerceIn(0f, 0.5f),
            videoDefringeEnabled = p[Keys.videoDefringeEnabled] ?: d.videoDefringeEnabled,
            videoDefringeStrength = (p[Keys.videoDefringeStrength] ?: p[Keys.defringeStrength] ?: d.videoDefringeStrength).coerceIn(0f, 1f),
            // Photo and video denoise keep separate wavelet keys.
            photoDenoise = run {
                val fallback = d.photoDenoise.toLegacy()
                DenoiseConfig.fromLegacy(
                    enabled = p[Keys.denoiseEnabled] ?: fallback.enabled,
                    waveletStrength = (p[Keys.denoiseStrength] ?: fallback.waveletStrength).coerceIn(0f, 8f),
                    waveletDetail = (p[Keys.denoiseDetail] ?: fallback.waveletDetail).coerceIn(0f, 1.8f),
                    waveletLuma = (p[Keys.denoiseLuma] ?: fallback.waveletLuma).coerceIn(0f, 1f),
                    waveletScales = (p[Keys.denoiseScales] ?: fallback.waveletScales).coerceIn(1, 7)
                )
            },
            videoDenoiseEnabled = p[Keys.videoDenoiseEnabled] ?: d.videoDenoiseEnabled,
            videoDenoiseStrength = (p[Keys.videoDenoiseStrength] ?: p[Keys.denoiseStrength] ?: d.videoDenoiseStrength).coerceIn(0f, 8f),
            videoDenoiseDetail = (p[Keys.videoDenoiseDetail] ?: p[Keys.denoiseDetail] ?: d.videoDenoiseDetail).coerceIn(0f, 1.8f),
            videoDenoiseLuma = (p[Keys.videoDenoiseLuma] ?: p[Keys.denoiseLuma] ?: d.videoDenoiseLuma).coerceIn(0f, 1f),
            videoDenoiseScales = (p[Keys.videoDenoiseScales] ?: p[Keys.denoiseScales] ?: d.videoDenoiseScales).coerceIn(1, 7),
            captureModeId = p[Keys.captureModeId] ?: d.captureModeId,
            videoResolutionId = p[Keys.videoResolutionId] ?: d.videoResolutionId,
            videoFps = p[Keys.videoFps] ?: d.videoFps,
            videoEncoder = VideoEncoderConfig(
                bitDepth = p[Keys.videoBitDepth] ?: d.videoEncoder.bitDepth,
                bitrate1080pMbps = p[Keys.videoBitrate1080pMbps] ?: d.videoEncoder.bitrate1080pMbps,
                bitrate4kMbps = p[Keys.videoBitrate4kMbps] ?: d.videoEncoder.bitrate4kMbps,
                bitrateOpenGateMbps = p[Keys.videoBitrateOpenGateMbps] ?: d.videoEncoder.bitrateOpenGateMbps,
                bitrateMode = p[Keys.videoBitrateMode]?.let(VideoBitrateMode::of) ?: d.videoEncoder.bitrateMode,
                keyframeInterval = (p[Keys.videoKeyframeInterval] ?: p[Keys.videoKeyframeSeconds]?.let { it * 2 })
                    ?.let(KeyframeInterval::of) ?: d.videoEncoder.keyframeInterval,
                maxBFrames = p[Keys.videoMaxBFrames] ?: d.videoEncoder.maxBFrames,
                audioChannels = p[Keys.videoAudioChannels] ?: d.videoEncoder.audioChannels,
                audioBitrateKbps = p[Keys.videoAudioBitrateKbps] ?: d.videoEncoder.audioBitrateKbps,
                audioCodec = p[Keys.videoAudioCodec]?.let(VideoAudioCodec::of) ?: d.videoEncoder.audioCodec,
                audioSource = p[Keys.videoAudioSource]?.let(VideoAudioSource::of) ?: d.videoEncoder.audioSource,
                audioRoute = p[Keys.videoAudioRoute]?.let(VideoAudioRoute::of) ?: d.videoEncoder.audioRoute,
                audioGainDb = p[Keys.videoAudioGainDb] ?: d.videoEncoder.audioGainDb,
                audioLowCutHz = p[Keys.videoAudioLowCutHz] ?: d.videoEncoder.audioLowCutHz,
                aspect = p[Keys.videoAspect]?.let(com.rawr.camera.video.VideoAspect::fromId) ?: d.videoEncoder.aspect,
                gyroflowLog = p[Keys.videoGyroflowLog] ?: d.videoEncoder.gyroflowLog
            ).sanitized(),
            photoLensShadingEnabled = p[Keys.photoLensShading] ?: p[Keys.lensShadingCorrection] ?: d.photoLensShadingEnabled,
            videoLensShadingEnabled = p[Keys.videoLensShading] ?: d.videoLensShadingEnabled,
            distortionCorrectionEnabled = p[Keys.distortionCorrection] ?: d.distortionCorrectionEnabled,
            videoDistortionCorrectionEnabled = p[Keys.videoDistortionCorrection] ?: d.videoDistortionCorrectionEnabled,
            photoHighlightEnabled = p[Keys.photoHighlightEnabled] ?: p[Keys.highlightReconstruction] ?: d.photoHighlightEnabled,
            photoHighlightMethod = (p[Keys.photoHighlightMethod] ?: p[Keys.highlightMethod] ?: d.photoHighlightMethod).coerceIn(0, 1),
            photoHighlightThreshold = (p[Keys.photoHighlightThreshold] ?: p[Keys.highlightThreshold] ?: d.photoHighlightThreshold).coerceIn(0.5f, 2f),
            photoHighlightCompression = (p[Keys.photoHighlightCompression] ?: p[Keys.highlightCompression] ?: d.photoHighlightCompression).coerceIn(0f, 300f),
            videoHighlightEnabled = p[Keys.videoHighlightEnabled] ?: d.videoHighlightEnabled,
            videoHighlightMethod = (p[Keys.videoHighlightMethod] ?: p[Keys.highlightMethod] ?: d.videoHighlightMethod).coerceIn(0, 1),
            videoHighlightThreshold = (p[Keys.videoHighlightThreshold] ?: p[Keys.highlightThreshold] ?: d.videoHighlightThreshold).coerceIn(0.5f, 2f),
            videoHighlightCompression = (p[Keys.videoHighlightCompression] ?: p[Keys.highlightCompression] ?: d.videoHighlightCompression).coerceIn(0f, 300f),
            ultraHdrEnabled = p[Keys.ultraHdr] ?: d.ultraHdrEnabled,
            aePriorityDisabled = p[Keys.aePriorityDisabled] ?: d.aePriorityDisabled,
            rawrAe = RawrAeSettings(
                enabled = p[Keys.rawrAeEnabled] ?: d.rawrAe.enabled,
                nightLook = enumOrDefault(p[Keys.rawrAeNightLook], d.rawrAe.nightLook),
                // Older builds stored the slowest shutter as a named choice.
                maxShutterNs = p[Keys.rawrAeMaxShutterNs] ?: RawrShutterLimit.fromLegacyName(p[Keys.rawrAeMaxShutter]) ?: d.rawrAe.maxShutterNs,
                balance = enumOrDefault(p[Keys.rawrAeBalance], d.rawrAe.balance),
                digitalGain = enumOrDefault(p[Keys.rawrAeDigitalGain], d.rawrAe.digitalGain),
                speed = enumOrDefault(p[Keys.rawrAeSpeed], d.rawrAe.speed),
                metering = enumOrDefault(p[Keys.rawrAeMetering], d.rawrAe.metering)
            )
        )
    }

    private fun encode(p: MutablePreferences, v: SettingsValues) {
        p[Keys.schemaVersion] = CURRENT_SCHEMA_VERSION
        p[Keys.saveLocationId] = v.saveLocationId
        p[Keys.falseColorPresetId] = v.falseColorPresetId
        p[Keys.peakingSensitivityId] = v.peakingSensitivityId
        // Legacy tone keys mirror RAWR NTRL so pre-v23 readers/downgrades
        // keep a sensible global tone. v23 readers prefer profile_tone_rawr_*.
        p[Keys.renderExposure] = v.rawrBaseTone.renderExposure
        p[Keys.blacks] = v.rawrBaseTone.blacks
        p[Keys.shadows] = v.rawrBaseTone.shadows
        p[Keys.contrast] = v.rawrBaseTone.contrast
        p[Keys.midtones] = v.rawrBaseTone.midtones
        p[Keys.highlights] = v.rawrBaseTone.highlights
        p[Keys.whites] = v.rawrBaseTone.whites
        p[Keys.saturation] = v.rawrBaseTone.saturation
        p[Keys.vibrance] = v.rawrBaseTone.vibrance
        p[Keys.colorRenderingStrength] = v.imageTone.colorRenderingStrength
        p[Keys.wbTemperature] = v.imageTone.wbTemperature
        p[Keys.wbTint] = v.imageTone.wbTint
        p[Keys.outputColorSpaceId] = v.imageTone.outputColorSpaceId
        p[Keys.transferFunctionId] = v.imageTone.transferFunctionId
        p[Keys.jpegQuality] = v.imageTone.jpegQuality
        p[Keys.jpegChromaSubsamplingId] = v.imageTone.jpegChromaSubsamplingId
        p[Keys.selfTimer] = v.selfTimer.name
        p[Keys.locationTagging] = v.locationTagging
        p[Keys.ois] = v.oisEnabledPreference
        p[Keys.antiFlicker] = v.antiFlicker.name
        p[Keys.exposureStep] = v.exposureStep.name
        p[Keys.highlightProtection] = v.highlightProtection.name
        p[Keys.autoKeyExposure] = v.autoKeyExposure.name
        p[Keys.videoAutoKeyExposure] = v.videoAutoKeyExposure.name
        p[Keys.photoToneMapping] = v.photoToneMapping.name
        p[Keys.localToneShadowsEv] = v.localToneShadowsEv
        p[Keys.localToneHighlightsEv] = v.localToneTuning.highlightsEv
        p[Keys.localToneSigma] = v.localToneTuning.sigma
        p[Keys.localToneMip] = v.localToneTuning.coarsestMip
        p[Keys.localToneBoost] = v.localToneTuning.boostLocalContrast
        p[Keys.localToneDetail] = v.localToneTuning.shadowDetail
        p[Keys.maxPostGainId] = v.maxPostGainId
        p[Keys.autoMinFpsId] = v.autoMinFpsId
        p[Keys.controlSurfaceStyle] = v.controlSurfaceStyle.name
        // Classic keeps Ed's Classic/Compact choice (his own app dropped it in #188).
        p[Keys.captureControlLayout] = v.captureControlLayout.name
        p[Keys.jpegEnabled] = v.jpegEnabled
        p[Keys.dngEnabled] = v.dngEnabled || !v.jpegEnabled
        p[Keys.dngCompressionId] = v.dngCompressionId
        p[Keys.saveBaseDng] = v.saveBaseDng
        p[Keys.shutterSound] = v.shutterSound
        p[Keys.shutterSoundFollowSystem] = v.shutterSoundFollowSystem
        p[Keys.voiceShutter] = v.voiceShutter
        p[Keys.watchRemote] = v.watchRemote
        p[Keys.teleZoomStyle] = v.teleZoomStyle
        p[Keys.teleZoomAlwaysOn] = v.teleZoomAlwaysOn
        p[Keys.priorityToggleStyle] = v.priorityToggleStyle
        p[Keys.priorityToggleIso] = v.priorityToggleIso
        p[Keys.priorityToggleShutterNs] = v.priorityToggleShutterNs
        p[Keys.gridMode] = v.gridMode.name
        p[Keys.lensBarGrouping] = v.lensBarGrouping.name
        p[Keys.lensBarSize] = v.lensBarSize.name
        p[Keys.showDcpQuickSelect] = v.showDcpQuickSelect
        p[Keys.vfShowLook] = v.vfShowLook
        p[Keys.vfShowExposure] = v.vfShowExposure
        p[Keys.vfShowInfoBar] = v.vfShowInfoBar
        p[Keys.vfEyeControls] = v.vfEyeControls
        p[Keys.levelMeterEnabled] = v.levelMeterEnabled
        p[Keys.lightMeterEnabled] = v.lightMeterEnabled
        // Blank (not absent) = all off, so a non-empty default can't come back.
        p[Keys.armedOverlays] = v.armedOverlays.map { it.name }.distinct().sorted().joinToString(",")
        p[Keys.falseColorManual] = v.falseColorManual
        p[Keys.activeScopes] = v.activeScopes.distinct().joinToString(",") { it.name }
        p[Keys.waveformMode] = v.waveformMode.name
        p[Keys.videoColorRenderProfile] = v.videoColorRenderProfile.name
        p[Keys.videoUserLutProfileId] = v.videoUserLutProfileId.orEmpty()
        p[Keys.videoLogEnabled] = v.videoLogEnabled
        p[Keys.photoAspectId] = v.photoAspectId
        p[Keys.teleZoomMm] = v.teleZoomMm
        p[Keys.videoLogProfile] = v.videoLogProfile.name
        p[Keys.colorRenderProfile] = v.colorRenderProfile.name
        p[Keys.rec709ToneRenderExposure] = v.rec709Tone.renderExposure
        p[Keys.rec709ToneBlacks] = v.rec709Tone.blacks
        p[Keys.rec709ToneShadows] = v.rec709Tone.shadows
        p[Keys.rec709ToneContrast] = v.rec709Tone.contrast
        p[Keys.rec709ToneMidtones] = v.rec709Tone.midtones
        p[Keys.rec709ToneHighlights] = v.rec709Tone.highlights
        p[Keys.rec709ToneWhites] = v.rec709Tone.whites
        p[Keys.rec709ToneSaturation] = v.rec709Tone.saturation
        p[Keys.rec709ToneVibrance] = v.rec709Tone.vibrance
        p[Keys.agxToneRenderExposure] = v.agxTone.renderExposure
        p[Keys.agxToneBlacks] = v.agxTone.blacks
        p[Keys.agxToneShadows] = v.agxTone.shadows
        p[Keys.agxToneContrast] = v.agxTone.contrast
        p[Keys.agxToneMidtones] = v.agxTone.midtones
        p[Keys.agxToneHighlights] = v.agxTone.highlights
        p[Keys.agxToneWhites] = v.agxTone.whites
        p[Keys.agxToneSaturation] = v.agxTone.saturation
        p[Keys.agxToneVibrance] = v.agxTone.vibrance
        p[Keys.agxPreset] = v.agxPreset.name
        p[Keys.videoAgxPreset] = v.videoAgxPreset.name
        p[Keys.selectedAgxLookId] = v.selectedAgxLookId.orEmpty()
        p[Keys.videoAgxLookId] = v.videoAgxLookId.orEmpty()
        p[Keys.agxValues] = encodeAgxValues(v.agxValues)
        p[Keys.agxLooks] = LookFileCodec.encodeAgxLooks(v.agxLooks)
        p[Keys.srgbToneRenderExposure] = v.srgbTone.renderExposure
        p[Keys.srgbToneBlacks] = v.srgbTone.blacks
        p[Keys.srgbToneShadows] = v.srgbTone.shadows
        p[Keys.srgbToneContrast] = v.srgbTone.contrast
        p[Keys.srgbToneMidtones] = v.srgbTone.midtones
        p[Keys.srgbToneHighlights] = v.srgbTone.highlights
        p[Keys.srgbToneWhites] = v.srgbTone.whites
        p[Keys.srgbToneSaturation] = v.srgbTone.saturation
        p[Keys.srgbToneVibrance] = v.srgbTone.vibrance
        if (v.selectedUserLutProfileId ==
            null
        ) {
            p.remove(Keys.selectedUserLutProfileId)
        } else {
            p[Keys.selectedUserLutProfileId] =
                v.selectedUserLutProfileId
        }
        p[Keys.userLutProfiles] = LutProfileCodec.encode(v.userLutProfiles)
        val lensProfiles = v.lensProfiles
        if (lensProfiles == null) p.remove(Keys.lensProfiles) else p[Keys.lensProfiles] = LensProfileCodec.encode(lensProfiles)
        val lastLensId = v.lastLensId
        if (lastLensId == null) p.remove(Keys.lastLensId) else p[Keys.lastLensId] = lastLensId
        if (v.lensVariants.isEmpty()) p.remove(Keys.lensVariants)
        else p[Keys.lensVariants] = JSONObject(v.lensVariants).toString()
        if (v.controlArrangement == com.rawr.camera.model.ControlArrangement.Default) p.remove(Keys.controlArrangement)
        else p[Keys.controlArrangement] = v.controlArrangement.encode()
        p[Keys.rawrToneRenderExposure] = v.rawrBaseTone.renderExposure
        p[Keys.rawrToneBlacks] = v.rawrBaseTone.blacks
        p[Keys.rawrToneShadows] = v.rawrBaseTone.shadows
        p[Keys.rawrToneContrast] = v.rawrBaseTone.contrast
        p[Keys.rawrToneMidtones] = v.rawrBaseTone.midtones
        p[Keys.rawrToneHighlights] = v.rawrBaseTone.highlights
        p[Keys.rawrToneWhites] = v.rawrBaseTone.whites
        p[Keys.rawrToneSaturation] = v.rawrBaseTone.saturation
        p[Keys.rawrToneVibrance] = v.rawrBaseTone.vibrance
        p[Keys.pipelineDiagnosticsEnabled] = v.pipelineDiagnosticsEnabled
        p[Keys.experimentalZeroCopyEnabled] = v.experimentalZeroCopyEnabled
        p[Keys.experimentalMultiframeEnabled] = v.experimentalMultiframeEnabled
        p[Keys.persistentEngineEnabled] = v.persistentEngineEnabled
        p[Keys.filmSimEnabled] = v.filmSimEnabled
        p[Keys.viewfinderDivisor] = v.viewfinderDivisor.coerceIn(1, 4)
        p[Keys.videoViewfinderDivisor] = v.videoViewfinderDivisor.coerceIn(1, 4)
        p[Keys.filmSimLook] = FilmSimCodec.encodeLook(v.filmSimLook)
        if (v.selectedFilmPresetId == null) {
            p.remove(Keys.selectedFilmPresetId)
        } else {
            p[Keys.selectedFilmPresetId] = v.selectedFilmPresetId
        }
        p[Keys.filmPresets] = FilmSimCodec.encodePresets(v.filmPresets)
        p[Keys.multiframeBaseFrameMode] = v.multiframeBaseFrameMode.name
        p[Keys.multiframeCpuAlign] = v.multiframeCpuAlign.name
        p[Keys.multiframeChromaDenoise] = v.multiframeChromaDenoise
        p[Keys.multiframeRextureNativeRgb] = v.multiframeRextureNativeRgb
        p[Keys.multiframeRextureDetailRestore] = v.multiframeRextureDetailRestore
        p[Keys.multiframeRextureGrain] = v.multiframeRextureGrain.name
        p[Keys.multiframeRextureLongFrame] = v.multiframeRextureLongFrame
        // Noise-profile selection was removed (always burst-fitted).
        p.remove(Keys.multiframeNoiseProfile)
        p.remove(Keys.camera2NoiseModelEnabled)
        p[Keys.multiframeMergeAlgorithm] = v.multiframeTuning.mergeAlgorithm.name
        p[Keys.multiframeBracketEv] = v.multiframeTuning.bracketEv
        p[Keys.multiframeBracketFrames] = v.multiframeTuning.bracketFrames
        p[Keys.multiframeLongFrameEv] = v.multiframeTuning.longFrameEv
        p[Keys.multiframeUnderFrames] = v.multiframeTuning.underFrames
        p[Keys.multiframeUnderEv] = v.multiframeTuning.underEv
        p[Keys.multiframeMaxFrames] = v.multiframeTuning.maxFrames
        if (v.multiframeTuningByLens.isEmpty()) p.remove(Keys.multiframeTuningByLens)
        else p[Keys.multiframeTuningByLens] = encodeMultiframeByLens(v.multiframeTuningByLens)
        if (v.lookByLens.isEmpty()) p.remove(Keys.lookByLens)
        else p[Keys.lookByLens] = org.json.JSONObject().apply {
            v.lookByLens.toSortedMap().forEach { (lens, look) -> put(lens, encodeLensLook(look)) }
        }.toString()
        val shared = v.sharedLook
        if (shared == null) p.remove(Keys.sharedLook) else p[Keys.sharedLook] = encodeLensLook(shared).toString()
        p[Keys.customGpuDriverEnabled] = v.customGpuDriverEnabled
        if (v.customGpuDriverName ==
            null
        ) {
            p.remove(Keys.customGpuDriverName)
        } else {
            p[Keys.customGpuDriverName] = v.customGpuDriverName
        }
        // Diagnostics always record now; drop the retired switches.
        p.remove(Keys.retiredPersistentDiagnosticsEnabled)
        p.remove(Keys.retiredInternalTraceCaptureEnabled)
        p.remove(Keys.retiredInternalTraceRetainedRows)
        p[Keys.persistZslRingEnabled] = v.persistZslRingEnabled
        p[Keys.persistZslRingOnShutterEnabled] = v.persistZslRingOnShutterEnabled
        p[Keys.demosaicAlgorithm] = v.demosaicAlgorithm.name
        p[Keys.dualAutoContrast] = v.dualAutoContrast
        p[Keys.dualContrastPercent] = v.dualContrastPercent.coerceIn(0f, 100f)
        p[Keys.photoFccSteps] = v.photoFccSteps.coerceIn(1, 8)
        p[Keys.videoFccEnabled] = v.videoFccEnabled
        p[Keys.photoDefringeEnabled] = v.photoDefringeEnabled
        p[Keys.photoCaptureSharpeningEnabled] = v.photoCaptureSharpeningEnabled
        p[Keys.photoCaptureSharpeningLevel] = v.photoCaptureSharpeningLevel.name
        p[Keys.photoDefringeStrength] = v.photoDefringeStrength.coerceIn(0f, 1f)
        p[Keys.photoDefringeEdgeThreshold] = v.photoDefringeEdgeThreshold.coerceIn(0.005f, 0.2f)
        p[Keys.photoDefringeLumaFloor] = v.photoDefringeLumaFloor.coerceIn(0f, 0.5f)
        p[Keys.videoDefringeEnabled] = v.videoDefringeEnabled
        p[Keys.videoDefringeStrength] = v.videoDefringeStrength.coerceIn(0f, 1f)
        // Photo denoise persists as the same eleven keys (stable DataStore
        // schema); the sealed value decomposes at the boundary.
        val legacyDenoise = v.photoDenoise.toLegacy()
        p[Keys.denoiseEnabled] = legacyDenoise.enabled
        p[Keys.denoiseStrength] = legacyDenoise.waveletStrength.coerceIn(0f, 8f)
        p[Keys.denoiseDetail] = legacyDenoise.waveletDetail.coerceIn(0f, 1.8f)
        p[Keys.denoiseLuma] = legacyDenoise.waveletLuma.coerceIn(0f, 1f)
        p[Keys.denoiseScales] = legacyDenoise.waveletScales.coerceIn(1, 7)
        p[Keys.videoDenoiseEnabled] = v.videoDenoiseEnabled
        p[Keys.videoDenoiseStrength] = v.videoDenoiseStrength.coerceIn(0f, 8f)
        p[Keys.videoDenoiseDetail] = v.videoDenoiseDetail.coerceIn(0f, 1.8f)
        p[Keys.videoDenoiseLuma] = v.videoDenoiseLuma.coerceIn(0f, 1f)
        p[Keys.videoDenoiseScales] = v.videoDenoiseScales.coerceIn(1, 7)
        p[Keys.captureModeId] = v.captureModeId
        p[Keys.videoResolutionId] = v.videoResolutionId
        p[Keys.videoFps] = v.videoFps
        val encoder = v.videoEncoder.sanitized()
        p[Keys.videoBitDepth] = encoder.bitDepth
        p[Keys.videoBitrate1080pMbps] = encoder.bitrate1080pMbps
        p[Keys.videoBitrate4kMbps] = encoder.bitrate4kMbps
        p[Keys.videoBitrateOpenGateMbps] = encoder.bitrateOpenGateMbps
        p[Keys.videoBitrateMode] = encoder.bitrateMode.wireValue
        p[Keys.videoKeyframeInterval] = encoder.keyframeInterval.wireValue
        p[Keys.videoMaxBFrames] = encoder.maxBFrames
        p[Keys.videoAudioChannels] = encoder.audioChannels
        p[Keys.videoAudioBitrateKbps] = encoder.audioBitrateKbps
        p[Keys.videoAudioCodec] = encoder.audioCodec.pcmBits
        p[Keys.videoAudioSource] = encoder.audioSource.wireValue
        p[Keys.videoAudioRoute] = encoder.audioRoute.wireValue
        p[Keys.videoAudioGainDb] = encoder.audioGainDb
        p[Keys.videoAudioLowCutHz] = encoder.audioLowCutHz
        p[Keys.videoAspect] = encoder.aspect.id
        p[Keys.videoGyroflowLog] = encoder.gyroflowLog
        p[Keys.photoLensShading] = v.photoLensShadingEnabled
        p[Keys.videoLensShading] = v.videoLensShadingEnabled
        p[Keys.distortionCorrection] = v.distortionCorrectionEnabled
        p[Keys.videoDistortionCorrection] = v.videoDistortionCorrectionEnabled
        p[Keys.photoHighlightEnabled] = v.photoHighlightEnabled
        p[Keys.photoHighlightMethod] = v.photoHighlightMethod
        p[Keys.photoHighlightThreshold] = v.photoHighlightThreshold
        p[Keys.photoHighlightCompression] = v.photoHighlightCompression
        p[Keys.videoHighlightEnabled] = v.videoHighlightEnabled
        p[Keys.videoHighlightMethod] = v.videoHighlightMethod
        p[Keys.videoHighlightThreshold] = v.videoHighlightThreshold
        p[Keys.videoHighlightCompression] = v.videoHighlightCompression
        p[Keys.ultraHdr] = v.ultraHdrEnabled
        p[Keys.aePriorityDisabled] = v.aePriorityDisabled
        p[Keys.rawrAeEnabled] = v.rawrAe.enabled
        p[Keys.rawrAeNightLook] = v.rawrAe.nightLook.name
        p[Keys.rawrAeMaxShutterNs] = v.rawrAe.maxShutterNs
        p[Keys.rawrAeBalance] = v.rawrAe.balance.name
        p[Keys.rawrAeDigitalGain] = v.rawrAe.digitalGain.name
        p[Keys.rawrAeSpeed] = v.rawrAe.speed.name
        p[Keys.rawrAeMetering] = v.rawrAe.metering.name
        // Drop pre-v30 shared keys once the split values are written.
        p.remove(Keys.fccSteps)
        p.remove(Keys.defringeEnabled)
        p.remove(Keys.defringeStrength)
        p.remove(Keys.defringeEdgeThreshold)
        p.remove(Keys.defringeLumaFloor)
        p.remove(Keys.lensShadingCorrection)
        p.remove(Keys.highlightReconstruction)
        p.remove(Keys.highlightMethod)
        p.remove(Keys.highlightThreshold)
        // Retired video controls: FCC is fixed at one step, defringe is strength-only.
        p.remove(Keys.videoFccSteps)
        p.remove(Keys.videoDefringeEdgeThreshold)
        p.remove(Keys.videoDefringeLumaFloor)
        p.remove(Keys.highlightCompression)
    }

    private inline fun <reified T : Enum<T>> enumOrDefault(raw: String?, default: T): T =
        raw?.let { value -> enumValues<T>().firstOrNull { it.name == value } } ?: default

    private fun decodeLensVariants(raw: String?): Map<String, String> {
        val variants = raw?.let { runCatching { JSONObject(it) }.getOrNull() } ?: return emptyMap()
        return buildMap {
            for (key in variants.keys()) {
                val id = variants.opt(key) as? String ?: continue
                if (key.isNotBlank() && id.isNotBlank()) put(key, id)
            }
        }
    }

    private fun decodeArmedOverlays(p: Preferences, default: Set<OverlayMode>): Set<OverlayMode> {
        val raw = p[Keys.armedOverlays]
        if (raw != null) {
            if (raw.isBlank()) return emptySet()
            return raw.split(',').mapNotNull { token ->
                OverlayMode.entries.firstOrNull { it.name == token && it != OverlayMode.FalseColor }
            }.toSet()
        }
        // Legacy single-overlay migration (pre auto-gate builds).
        val legacy = p[Keys.overlayMode] ?: return default
        val mapped = if (legacy == "RawShadows") OverlayMode.TonemapShadows.name else legacy
        return OverlayMode.entries.firstOrNull { it.name == mapped && it != OverlayMode.FalseColor }
            ?.let { setOf(it) } ?: default
    }

    private fun decodeScopes(raw: String?, default: List<ScopeType>): List<ScopeType> {
        if (raw == null) return default
        if (raw.isBlank()) return emptyList()
        return raw
            .split(',')
            .mapNotNull { token ->
                ScopeType.entries.firstOrNull { it.name == token }
            }.distinct()
            .take(3)
    }

    /** `Preset=c0,c1,...;...` (AgxParameter order) for presets with edited AgX controls. */
    private fun encodeAgxValues(values: Map<AgxPreset, AgxValues>): String =
        values.entries.sortedBy { it.key.ordinal }.joinToString(";") { (preset, v) ->
            preset.name + "=" + v.toNativeArray().joinToString(",")
        }

    private fun decodeAgxValues(raw: String?): Map<AgxPreset, AgxValues> =
        raw.orEmpty().split(';').mapNotNull { entry ->
            val preset = AgxPreset.entries.firstOrNull { it.name == entry.substringBefore('=') } ?: return@mapNotNull null
            val n = entry.substringAfter('=').split(',').mapNotNull { it.toFloatOrNull() }
            when (n.size) {
                AgxParameter.entries.size -> preset to AgxValues(n)
                5 -> preset to AgxCatalog.fromLegacy(n, preset)
                else -> null
            }
        }.toMap()

    /** `{"<lens id>": {"mergeAlgorithm", "maxFrames"}}` (older hdrPlusStrength / hdrPlusTileSize keys are ignored). */
    private fun encodeTone(t: ProfileTone) = org.json.JSONArray().apply {
        listOf(t.renderExposure, t.blacks, t.shadows, t.contrast, t.midtones, t.highlights, t.whites, t.saturation,
            t.vibrance).forEach { put(it.toDouble()) }
    }

    private fun decodeTone(a: org.json.JSONArray?, d: ProfileTone): ProfileTone {
        if (a == null || a.length() != 9) return d
        val f = { i: Int -> a.optDouble(i).toFloat().takeIf { it.isFinite() } }
        return ProfileTone(
            renderExposure = f(0) ?: d.renderExposure, blacks = f(1) ?: d.blacks, shadows = f(2) ?: d.shadows,
            contrast = f(3) ?: d.contrast, midtones = f(4) ?: d.midtones, highlights = f(5) ?: d.highlights,
            whites = f(6) ?: d.whites, saturation = f(7) ?: d.saturation, vibrance = f(8) ?: d.vibrance
        )
    }

    /** One lens look as JSON (render profile, LUT, the three tone sets, AgX choice, film). */
    private fun encodeLensLook(l: LensLook) = org.json.JSONObject().apply {
        put("profile", l.colorRenderProfile.name)
        l.selectedUserLutProfileId?.let { put("lut", it) }
        put("rawrTone", encodeTone(l.rawrBaseTone))
        put("srgbTone", encodeTone(l.srgbTone))
        put("agxTone", encodeTone(l.agxTone))
        put("agxPreset", l.agxPreset.name)
        l.selectedAgxLookId?.let { put("agxLook", it) }
        put("film", l.filmSimEnabled)
        put("filmLook", FilmSimCodec.encodeLook(l.filmSimLook))
        l.selectedFilmPresetId?.let { put("filmPreset", it) }
    }

    private fun decodeLensLook(o: org.json.JSONObject): LensLook {
        val d = defaults
        return LensLook(
            colorRenderProfile = enumOrDefault(o.optString("profile"), d.colorRenderProfile),
            selectedUserLutProfileId = o.optString("lut").takeIf { it.isNotBlank() },
            rawrBaseTone = decodeTone(o.optJSONArray("rawrTone"), d.rawrBaseTone),
            srgbTone = decodeTone(o.optJSONArray("srgbTone"), d.srgbTone),
            agxTone = decodeTone(o.optJSONArray("agxTone"), d.agxTone),
            agxPreset = enumOrDefault(o.optString("agxPreset"), d.agxPreset),
            selectedAgxLookId = o.optString("agxLook").takeIf { it.isNotBlank() },
            filmSimEnabled = o.optBoolean("film", d.filmSimEnabled),
            filmSimLook = FilmSimCodec.decodeLook(o.optString("filmLook").takeIf { it.isNotBlank() }) ?: d.filmSimLook,
            selectedFilmPresetId = o.optString("filmPreset").takeIf { it.isNotBlank() }
        )
    }

    private fun decodeLookByLens(raw: String?): Map<String, LensLook> {
        if (raw.isNullOrBlank()) return emptyMap()
        val json = runCatching { org.json.JSONObject(raw) }.getOrNull() ?: return emptyMap()
        return json.keys().asSequence().filter { it.isNotBlank() }.mapNotNull { lens ->
            val o = json.optJSONObject(lens) ?: return@mapNotNull null
            runCatching { lens to decodeLensLook(o) }.getOrNull()
        }.toMap()
    }

    private fun encodeMultiframeByLens(values: Map<String, MultiframeTuning>): String =
        org.json.JSONObject().apply {
            values.toSortedMap().forEach { (lens, t) ->
                put(lens, org.json.JSONObject()
                    .put("mergeAlgorithm", t.mergeAlgorithm.name)
                    .put("maxFrames", t.maxFrames)
                    .put("bracketEv", t.bracketEv.toDouble())
                    .put("bracketFrames", t.bracketFrames)
                    .put("longFrameEv", t.longFrameEv.toDouble())
                    .put("underFrames", t.underFrames)
                    .put("underEv", t.underEv.toDouble()))
            }
        }.toString()

    private fun decodeMultiframeByLens(raw: String?, defaults: MultiframeTuning): Map<String, MultiframeTuning> {
        if (raw.isNullOrBlank()) return emptyMap()
        val json = runCatching { org.json.JSONObject(raw) }.getOrNull() ?: return emptyMap()
        return json.keys().asSequence().filter { it.isNotBlank() }.mapNotNull { lens ->
            val o = json.optJSONObject(lens) ?: return@mapNotNull null
            lens to MultiframeTuning(
                mergeAlgorithm = enumOrDefault(o.optString("mergeAlgorithm"), defaults.mergeAlgorithm)
                    .takeIf { it.available } ?: defaults.mergeAlgorithm,
                maxFrames = o.optInt("maxFrames", defaults.maxFrames),
                bracketEv = o.optDouble("bracketEv", defaults.bracketEv.toDouble()).toFloat(),
                bracketFrames = o.optInt("bracketFrames", defaults.bracketFrames),
                longFrameEv = o.optDouble("longFrameEv", defaults.longFrameEv.toDouble()).toFloat(),
                underFrames = o.optInt("underFrames", defaults.underFrames),
                underEv = o.optDouble("underEv", defaults.underEv.toDouble()).toFloat()
            ).sanitized(defaults)
        }.toMap()
    }

    private companion object {
        const val LEGACY_SCHEMA_VERSION = 0
        const val CURRENT_SCHEMA_VERSION = 38
    }

    private object Keys {
        val schemaVersion = intPreferencesKey("settings_schema_version")
        val saveLocationId = stringPreferencesKey("save_location_id")
        val falseColorPresetId = stringPreferencesKey("false_color_preset_id")
        val peakingSensitivityId = stringPreferencesKey("peaking_sensitivity_id")
        val renderExposure = floatPreferencesKey("tone_render_exposure")
        val blacks = floatPreferencesKey("tone_black_toe")
        val shadows = floatPreferencesKey("tone_shadows")
        val contrast = floatPreferencesKey("tone_contrast")
        val midtones = floatPreferencesKey("tone_midtone_pivot")
        val highlights = floatPreferencesKey("tone_highlights")
        val whites = floatPreferencesKey("tone_shoulder_white_point")
        val saturation = floatPreferencesKey("tone_saturation")
        val vibrance = floatPreferencesKey("tone_vibrance")
        val colorRenderingStrength = floatPreferencesKey("tone_color_rendering_strength")
        val wbTemperature = floatPreferencesKey("tone_wb_temperature")
        val wbTint = floatPreferencesKey("tone_wb_tint")
        val outputColorSpaceId = stringPreferencesKey("output_color_space_id")
        val transferFunctionId = stringPreferencesKey("transfer_function_id")
        val jpegQuality = floatPreferencesKey("jpeg_quality")
        val jpegChromaSubsamplingId = stringPreferencesKey("jpeg_chroma_subsampling_id")
        val selfTimer = stringPreferencesKey("self_timer")
        val locationTagging = booleanPreferencesKey("location_tagging")
        val ois = booleanPreferencesKey("ois_enabled")
        val antiFlicker = stringPreferencesKey("anti_flicker")
        val exposureStep = stringPreferencesKey("exposure_step")
        val highlightProtection = stringPreferencesKey("highlight_protection")
        val autoKeyExposure = stringPreferencesKey("auto_key_exposure")
        val videoAutoKeyExposure = stringPreferencesKey("video_auto_key_exposure")
        val photoToneMapping = stringPreferencesKey("photo_tone_mapping")
        val localToneShadowsEv = floatPreferencesKey("local_tone_shadows_ev")
        val localToneHighlightsEv = floatPreferencesKey("local_tone_highlights_ev")
        val localToneSigma = floatPreferencesKey("local_tone_sigma")
        val localToneMip = intPreferencesKey("local_tone_mip")
        val localToneBoost = booleanPreferencesKey("local_tone_boost")
        val localToneDetail = floatPreferencesKey("local_tone_detail")  // Rawr 17U fork
        val maxPostGainId = stringPreferencesKey("max_post_gain_id")
        val autoMinFpsId = stringPreferencesKey("auto_min_fps_id")
        val controlSurfaceStyle = stringPreferencesKey("control_surface_style")
        val captureControlLayout = stringPreferencesKey("capture_control_layout")
        val jpegEnabled = booleanPreferencesKey("capture_jpeg_enabled")
        val dngEnabled = booleanPreferencesKey("capture_dng_enabled")
        val dngCompressionId = stringPreferencesKey("capture_dng_compression_id")
        val saveBaseDng = booleanPreferencesKey("capture_save_base_dng")
        val shutterSound = booleanPreferencesKey("capture_shutter_sound")
        val shutterSoundFollowSystem = booleanPreferencesKey("capture_shutter_sound_follow_system")
        val voiceShutter = booleanPreferencesKey("capture_voice_shutter")
        val watchRemote = booleanPreferencesKey("capture_watch_remote")
        val teleZoomStyle = stringPreferencesKey("capture_tele_zoom_style")  // Rawr 17U fork
        val teleZoomAlwaysOn = booleanPreferencesKey("capture_tele_zoom_always_on")  // Rawr 17U fork
        val priorityToggleStyle = stringPreferencesKey("capture_priority_toggle_style")  // Rawr 17U fork
        val priorityToggleIso = intPreferencesKey("capture_priority_toggle_iso")  // Rawr 17U fork
        val priorityToggleShutterNs = longPreferencesKey("capture_priority_toggle_shutter_ns")  // Rawr 17U fork
        val gridMode = stringPreferencesKey("capture_grid_mode")
        val lensBarGrouping = stringPreferencesKey("lens_bar_grouping")
        val lensBarSize = stringPreferencesKey("lens_bar_size")
        val showDcpQuickSelect = booleanPreferencesKey("capture_show_dcp_quick_select")
        val vfShowLook = booleanPreferencesKey("capture_vf_show_look")
        val vfShowExposure = booleanPreferencesKey("capture_vf_show_exposure")
        val vfShowInfoBar = booleanPreferencesKey("capture_vf_show_info_bar")
        val vfEyeControls = booleanPreferencesKey("capture_vf_eye_controls")
        val levelMeterEnabled = booleanPreferencesKey("capture_level_meter")
        val lightMeterEnabled = booleanPreferencesKey("capture_light_meter")
        val overlayMode = stringPreferencesKey("capture_overlay_mode")
        val armedOverlays = stringPreferencesKey("capture_armed_overlays")
        val falseColorManual = booleanPreferencesKey("capture_false_color_manual")
        val activeScopes = stringPreferencesKey("capture_active_scopes")
        val waveformMode = stringPreferencesKey("capture_waveform_mode")
        val srgbToneRenderExposure = floatPreferencesKey("srgbTone_renderExposure")
        val srgbToneBlacks = floatPreferencesKey("srgbTone_blacks")
        val srgbToneShadows = floatPreferencesKey("srgbTone_shadows")
        val srgbToneContrast = floatPreferencesKey("srgbTone_contrast")
        val srgbToneMidtones = floatPreferencesKey("srgbTone_midtones")
        val srgbToneHighlights = floatPreferencesKey("srgbTone_highlights")
        val srgbToneWhites = floatPreferencesKey("srgbTone_whites")
        val srgbToneSaturation = floatPreferencesKey("srgbTone_saturation")
        val srgbToneVibrance = floatPreferencesKey("srgbTone_vibrance")
        val rec709ToneRenderExposure = floatPreferencesKey("rec709Tone_renderExposure")
        val rec709ToneBlacks = floatPreferencesKey("rec709Tone_blacks")
        val rec709ToneShadows = floatPreferencesKey("rec709Tone_shadows")
        val rec709ToneContrast = floatPreferencesKey("rec709Tone_contrast")
        val rec709ToneMidtones = floatPreferencesKey("rec709Tone_midtones")
        val rec709ToneHighlights = floatPreferencesKey("rec709Tone_highlights")
        val rec709ToneWhites = floatPreferencesKey("rec709Tone_whites")
        val rec709ToneSaturation = floatPreferencesKey("rec709Tone_saturation")
        val rec709ToneVibrance = floatPreferencesKey("rec709Tone_vibrance")
        val agxToneRenderExposure = floatPreferencesKey("agxTone_renderExposure")
        val agxToneBlacks = floatPreferencesKey("agxTone_blacks")
        val agxToneShadows = floatPreferencesKey("agxTone_shadows")
        val agxToneContrast = floatPreferencesKey("agxTone_contrast")
        val agxToneMidtones = floatPreferencesKey("agxTone_midtones")
        val agxToneHighlights = floatPreferencesKey("agxTone_highlights")
        val agxToneWhites = floatPreferencesKey("agxTone_whites")
        val agxToneSaturation = floatPreferencesKey("agxTone_saturation")
        val agxToneVibrance = floatPreferencesKey("agxTone_vibrance")
        val agxPreset = stringPreferencesKey("agx_preset")
        val videoAgxPreset = stringPreferencesKey("video_agx_preset")
        val selectedAgxLookId = stringPreferencesKey("selected_agx_look_id")
        val videoAgxLookId = stringPreferencesKey("video_agx_look_id")
        val agxValues = stringPreferencesKey("agx_values")
        val videoColorRenderProfile = stringPreferencesKey("video_color_render_profile")
        val videoUserLutProfileId = stringPreferencesKey("video_user_lut_profile_id")
        val videoLogEnabled = booleanPreferencesKey("video_log_enabled")
        val photoAspectId = stringPreferencesKey("photo_aspect_id")
        val teleZoomMm = intPreferencesKey("tele_zoom_mm")  // Rawr 17U fork
        val videoLogProfile = stringPreferencesKey("video_log_profile")
        val colorRenderProfile = stringPreferencesKey("color_render_profile")
        val selectedUserLutProfileId = stringPreferencesKey("selected_user_lut_profile_id")
        val userLutProfiles = stringPreferencesKey("user_lut_profiles")
        val bundledDcpVersion = intPreferencesKey("bundled_dcp_version")
        val lensProfiles = stringPreferencesKey("lens_profiles")
        val lastLensId = stringPreferencesKey("last_lens_id")
        // Named for the layout it came from; kept so saved choices survive.
        val lensVariants = stringPreferencesKey("prototype_lens_variants")
        val controlArrangement = stringPreferencesKey("capture_control_arrangement")
        val rawrToneRenderExposure = floatPreferencesKey("profile_tone_rawr_render_exposure")
        val rawrToneBlacks = floatPreferencesKey("profile_tone_rawr_blacks")
        val rawrToneShadows = floatPreferencesKey("profile_tone_rawr_shadows")
        val rawrToneContrast = floatPreferencesKey("profile_tone_rawr_contrast")
        val rawrToneMidtones = floatPreferencesKey("profile_tone_rawr_midtones")
        val rawrToneHighlights = floatPreferencesKey("profile_tone_rawr_highlights")
        val rawrToneWhites = floatPreferencesKey("profile_tone_rawr_whites")
        val rawrToneSaturation = floatPreferencesKey("profile_tone_rawr_saturation")
        val rawrToneVibrance = floatPreferencesKey("profile_tone_rawr_vibrance")
        val pipelineDiagnosticsEnabled = booleanPreferencesKey("debug_pipeline_diagnostics_enabled")
        val experimentalZeroCopyEnabled = booleanPreferencesKey("debug_experimental_zero_copy_enabled")
        val experimentalMultiframeEnabled = booleanPreferencesKey("experimental_multiframe_enabled")
        val persistentEngineEnabled = booleanPreferencesKey("persistent_engine_enabled")
        val filmSimEnabled = booleanPreferencesKey("film_sim_enabled")
        val viewfinderDivisor = intPreferencesKey("viewfinder_divisor")
        val videoViewfinderDivisor = intPreferencesKey("video_viewfinder_divisor")
        val filmSimLook = stringPreferencesKey("film_sim_look")
        val selectedFilmPresetId = stringPreferencesKey("selected_film_preset_id")
        val filmPresets = stringPreferencesKey("film_presets")
        val agxLooks = stringPreferencesKey("agx_looks")
        val multiframeBaseFrameMode = stringPreferencesKey("multiframe_base_frame_mode")
        val multiframeCpuAlign = stringPreferencesKey("multiframe_cpu_align")
        val multiframeChromaDenoise = booleanPreferencesKey("multiframe_chroma_denoise")
        val multiframeRextureNativeRgb = booleanPreferencesKey("multiframe_rexture_native_rgb")
        val multiframeRextureDetailRestore = booleanPreferencesKey("multiframe_rexture_detail_restore")
        val multiframeRextureGrain = stringPreferencesKey("multiframe_rexture_grain")
        val multiframeRextureLongFrame = booleanPreferencesKey("multiframe_rexture_long_frame")
        val camera2NoiseModelEnabled = booleanPreferencesKey("camera2_noise_model_enabled")
        val multiframeNoiseProfile = stringPreferencesKey("multiframe_noise_profile")
        val multiframeMergeAlgorithm = stringPreferencesKey("multiframe_merge_algorithm")
        val multiframeBracketEv = floatPreferencesKey("multiframe_bracket_ev")
        val multiframeBracketFrames = intPreferencesKey("multiframe_bracket_frames")
        val multiframeLongFrameEv = floatPreferencesKey("multiframe_long_frame_ev")
        val multiframeUnderFrames = intPreferencesKey("multiframe_under_frames")
        val multiframeUnderEv = floatPreferencesKey("multiframe_under_ev")
        val multiframeMaxFrames = intPreferencesKey("multiframe_max_frames")
        val multiframeTuningByLens = stringPreferencesKey("multiframe_tuning_by_lens")
        val lookByLens = stringPreferencesKey("look_by_lens")
        val sharedLook = stringPreferencesKey("shared_look")
        val customGpuDriverEnabled = booleanPreferencesKey("debug_custom_gpu_driver_enabled")
        val customGpuDriverName = stringPreferencesKey("debug_custom_gpu_driver_name")
        val retiredPersistentDiagnosticsEnabled = booleanPreferencesKey("debug_persistent_diagnostics_enabled")
        val persistZslRingEnabled = booleanPreferencesKey("debug_persist_zsl_ring_enabled")
        val persistZslRingOnShutterEnabled = booleanPreferencesKey("debug_persist_zsl_ring_on_shutter_enabled")
        val retiredInternalTraceCaptureEnabled = booleanPreferencesKey("debug_internal_trace_capture_enabled")
        val retiredInternalTraceRetainedRows = intPreferencesKey("debug_internal_trace_retained_rows")
        val demosaicAlgorithm = stringPreferencesKey("capture_demosaic_algorithm")
        val dualAutoContrast = booleanPreferencesKey("dual_auto_contrast")
        val dualContrastPercent = floatPreferencesKey("dual_contrast_percent")
        val photoFccSteps = intPreferencesKey("photo_fcc_steps")
        val videoFccEnabled = booleanPreferencesKey("video_fcc_enabled")
        val videoFccSteps = intPreferencesKey("video_fcc_steps")
        val photoDefringeEnabled = booleanPreferencesKey("photo_defringe_enabled")
        val photoCaptureSharpeningEnabled = booleanPreferencesKey("photo_capture_sharpening_enabled")
        val photoCaptureSharpeningLevel = stringPreferencesKey("photo_capture_sharpening_level")
        val photoDefringeStrength = floatPreferencesKey("photo_defringe_strength")
        val photoDefringeEdgeThreshold = floatPreferencesKey("photo_defringe_edge_threshold")
        val photoDefringeLumaFloor = floatPreferencesKey("photo_defringe_luma_floor")
        val videoDefringeEnabled = booleanPreferencesKey("video_defringe_enabled")
        val videoDefringeStrength = floatPreferencesKey("video_defringe_strength")
        val videoDefringeEdgeThreshold = floatPreferencesKey("video_defringe_edge_threshold")
        val videoDefringeLumaFloor = floatPreferencesKey("video_defringe_luma_floor")
        // Pre-v30 shared keys. Read once as migration fallback, removed on save.
        val fccSteps = intPreferencesKey("fcc_steps")
        val defringeEnabled = booleanPreferencesKey("defringe_enabled")
        val defringeStrength = floatPreferencesKey("defringe_strength")
        val defringeEdgeThreshold = floatPreferencesKey("defringe_edge_threshold")
        val defringeLumaFloor = floatPreferencesKey("defringe_luma_floor")
        val denoiseEnabled = booleanPreferencesKey("denoise_enabled")
        val denoiseStrength = floatPreferencesKey("denoise_strength")
        val denoiseDetail = floatPreferencesKey("denoise_detail")
        val denoiseLuma = floatPreferencesKey("denoise_luma")
        val denoiseScales = intPreferencesKey("denoise_scales")
        val videoDenoiseEnabled = booleanPreferencesKey("video_denoise_enabled")
        val videoDenoiseStrength = floatPreferencesKey("video_denoise_strength")
        val videoDenoiseDetail = floatPreferencesKey("video_denoise_detail")
        val videoDenoiseLuma = floatPreferencesKey("video_denoise_luma")
        val videoDenoiseScales = intPreferencesKey("video_denoise_scales")
        val captureModeId = stringPreferencesKey("capture_mode_id")
        val videoResolutionId = stringPreferencesKey("video_resolution_id")
        val videoFps = intPreferencesKey("video_fps")
        val videoBitDepth = intPreferencesKey("video_bit_depth")
        val videoBitrate1080pMbps = intPreferencesKey("video_bitrate_1080p_mbps")
        val videoBitrate4kMbps = intPreferencesKey("video_bitrate_4k_mbps")
        val videoBitrateOpenGateMbps = intPreferencesKey("video_bitrate_open_gate_mbps")
        val videoBitrateMode = intPreferencesKey("video_bitrate_mode")
        /** Legacy whole seconds; read once to migrate into [videoKeyframeInterval]. */
        val videoKeyframeSeconds = intPreferencesKey("video_keyframe_seconds")
        /** [KeyframeInterval.wireValue]: half-seconds, 0 = all-intra. */
        val videoKeyframeInterval = intPreferencesKey("video_keyframe_interval")
        val videoMaxBFrames = intPreferencesKey("video_max_b_frames")
        val videoAudioChannels = intPreferencesKey("video_audio_channels")
        val videoAudioBitrateKbps = intPreferencesKey("video_audio_bitrate_kbps")
        /** [VideoAudioCodec.pcmBits]: 0 = AAC. */
        val videoAudioCodec = intPreferencesKey("video_audio_codec")
        val videoAudioSource = intPreferencesKey("video_audio_source")
        val videoAudioRoute = intPreferencesKey("video_audio_route")
        val videoAudioGainDb = intPreferencesKey("video_audio_gain_db")
        val videoAudioLowCutHz = intPreferencesKey("video_audio_low_cut_hz")
        val videoAspect = stringPreferencesKey("video_aspect")
        val videoGyroflowLog = booleanPreferencesKey("video_gyroflow_log")
        val photoLensShading = booleanPreferencesKey("photo_lens_shading")
        val videoLensShading = booleanPreferencesKey("video_lens_shading")
        val distortionCorrection = booleanPreferencesKey("distortion_correction")
        val videoDistortionCorrection = booleanPreferencesKey("video_distortion_correction")
        val photoHighlightEnabled = booleanPreferencesKey("photo_highlight_enabled")
        val photoHighlightMethod = intPreferencesKey("photo_highlight_method")
        val photoHighlightThreshold = floatPreferencesKey("photo_highlight_threshold")
        val photoHighlightCompression = floatPreferencesKey("photo_highlight_compression")
        val videoHighlightEnabled = booleanPreferencesKey("video_highlight_enabled")
        val videoHighlightMethod = intPreferencesKey("video_highlight_method")
        val videoHighlightThreshold = floatPreferencesKey("video_highlight_threshold")
        val videoHighlightCompression = floatPreferencesKey("video_highlight_compression")
        // Pre-v30 shared keys. Read once as migration fallback, removed on save.
        val lensShadingCorrection = booleanPreferencesKey("lens_shading_correction")
        val highlightReconstruction = booleanPreferencesKey("capture_highlight_reconstruction_enabled")
        val highlightMethod = intPreferencesKey("capture_highlight_method")
        val highlightThreshold = floatPreferencesKey("capture_highlight_threshold")
        val highlightCompression = floatPreferencesKey("capture_highlight_compression")
        val ultraHdr = booleanPreferencesKey("capture_ultra_hdr_enabled")
        val aePriorityDisabled = booleanPreferencesKey("capture_ae_priority_disabled")
        val rawrAeEnabled = booleanPreferencesKey("capture_rawr_ae_enabled")
        val rawrAeNightLook = stringPreferencesKey("capture_rawr_ae_night_look")
        val rawrAeMaxShutter = stringPreferencesKey("capture_rawr_ae_max_shutter")
        val rawrAeMaxShutterNs = longPreferencesKey("capture_rawr_ae_max_shutter_ns")
        val rawrAeBalance = stringPreferencesKey("capture_rawr_ae_balance")
        val rawrAeDigitalGain = stringPreferencesKey("capture_rawr_ae_digital_gain")
        val rawrAeSpeed = stringPreferencesKey("capture_rawr_ae_speed")
        val rawrAeMetering = stringPreferencesKey("capture_rawr_ae_metering")
    }
}

/** Process-wide global settings owner. Renderer recipes never submit edits here. */
object SettingsPreferencesStore {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    @Volatile private var instance: com.rawr.camera.settings.architecture.SettingsEditor? = null

    @Synchronized
    fun editor(context: Context, defaults: SettingsValues): com.rawr.camera.settings.architecture.SettingsEditor {
        instance?.let { return it }
        val repository = SettingsPreferencesRepository(context, defaults)
        val lutFiles = SettingsLutFiles(LutProfileFileStore(context.applicationContext))
        val gpuFiles = GpuDriverFileStore(context.applicationContext)
        val dcpFiles = DcpFileStore(context.applicationContext)
        var gpuEnabled: Boolean? = null
        return com.rawr.camera.settings.architecture.SettingsEditor(
            defaults, flow {
                val deviceDefaults = DeviceLensDefaults.lenses
                BundledDcpProfiles.install(context.applicationContext, deviceDefaults)
                repository.seedBundledDcps(deviceDefaults)
                emitAll(repository.values)
            }, repository::save, scope,
            onChanged = { values ->
                // Tagging OFF must gate new admissions before persistence or flow delivery.
                com.rawr.camera.location.CameraLocation.get(context).setEnabled(values.locationTagging)
                // Metadata must exist before backend consumers see a newly imported profile.
                lutFiles.changed(values)
                if (gpuEnabled != values.customGpuDriverEnabled) {
                    gpuFiles.setEnabled(values.customGpuDriverEnabled)
                    gpuEnabled = values.customGpuDriverEnabled
                }
                com.rawr.camera.integration.LiveTonemapState.publish(values.activeImageTone())
                com.rawr.camera.integration.LiveTonemapState.publishAgx(values.activeAgxValues())
            },
            onPersisted = { saved, live ->
                // A newer edit may already be visible while this older write finishes.
                lutFiles.persisted(saved, live)
                dcpFiles.sync(saved.lensProfiles.orEmpty() + live.lensProfiles.orEmpty() + DeviceLensDefaults.lenses)
            }
        ).also { editor ->
            instance = editor
            scope.launch {
                editor.saveFailure.filterNotNull().collect {
                    withContext(Dispatchers.Main) {
                        android.widget.Toast.makeText(
                            context.applicationContext,
                            "Settings could not be saved. Changes may be lost when the app closes.",
                            android.widget.Toast.LENGTH_LONG
                        ).show()
                    }
                }
            }
        }
    }
}
