package com.rawr.camera.settings.model

import com.rawr.camera.model.ControlSurfaceStyle
import com.rawr.camera.model.GridMode
import com.rawr.camera.model.OverlayMode
import com.rawr.camera.model.ScopeType
import com.rawr.camera.model.WaveformMode
import com.rawr.camera.model.toViewfinderQuickState
import com.rawr.camera.settings.architecture.*
import com.rawr.camera.settings.architecture.PersistentSettingsController
import com.rawr.camera.settings.fixtures.SettingsFixtures
import com.rawr.camera.settings.preferences.FilmSimCodec
import com.rawr.camera.settings.model.DemosaicAlgorithm
import com.rawr.camera.settings.model.FilmFactoryPresets
import com.rawr.camera.settings.model.FilmSimDetail
import com.rawr.camera.settings.model.HighlightProtection
import com.rawr.camera.settings.model.MultiframeMergeAlgorithm
import com.rawr.camera.settings.model.FilmSimDiscreteField
import com.rawr.camera.settings.model.FilmSimSection
import com.rawr.camera.settings.model.SettingsDestination
import com.rawr.camera.settings.ui.numericStepIndex
import com.rawr.camera.video.toVideoImageSettings
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNull
import kotlin.test.assertTrue

class SettingsModelTest {
    @Test fun settingsHierarchyContainsRedesignedSections() {
        assertTrue(
            SettingsSection.entries.map { it.title }.containsAll(
                listOf(
                    "Capture",
                    "Exposure",
                    "Lens",
                    "OIS",
                    "Image",
                    "Tone & Color",
                    "Demosaic",
                    "JPEG",
                    "Display & Control",
                    "Monitoring",
                    "Layout",
                    "Storage",
                    "Debug",
                    "About"
                )
            )
        )
    }

    @Test fun unsupportedOisPreservesGlobalPreference() {
        val controller = PersistentSettingsController(SettingsFixtures.initialState(fullySupported = false))
        val before = controller.state.value.values
        controller.dispatch(SetOisPreference(false))
        assertEquals(before.oisEnabledPreference, controller.state.value.values.oisEnabledPreference)
    }

    @Test fun imageToneResetsAreScoped() {
        val controller =
            PersistentSettingsController(
                initialState = SettingsFixtures.initialState(),
                defaults = SettingsFixtures.initialState().values
            )
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, 2f))
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Saturation, 1.5f))
        controller.dispatch(ConfirmReset(ResetTarget.ExposureTonality))
        // TONE is per-profile: RAWR NTRL is active by default.
        assertEquals(0f, controller.state.value.values.rawrBaseTone.shadows)
        assertEquals(0f, controller.state.value.values.activeImageTone().shadows)
        assertEquals(1.5f, controller.state.value.values.rawrBaseTone.saturation)
    }

    @Test fun factoryDefaultsMatchShippedSetup() {
        val v = PersistentSettingsController().state.value.values
        // Multiframe stays off, but is set up for HDR+ over 16 frames.
        assertFalse(v.experimentalMultiframeEnabled)
        assertEquals(MultiframeMergeAlgorithm.Rexture, v.multiframeTuning.mergeAlgorithm)
        assertEquals(17, v.multiframeTuning.maxFrames)
        // Monitoring.
        assertEquals(setOf(OverlayMode.Peaking, OverlayMode.TonemapShadows, OverlayMode.RawHighlights), v.armedOverlays)
        assertEquals("peaking.high", v.peakingSensitivityId)
        assertEquals(listOf(ScopeType.Waveform), v.activeScopes)
        assertEquals(WaveformMode.RgbOverlay, v.waveformMode)
        // Exposure.
        assertEquals(HighlightProtection.High, v.highlightProtection)
        assertEquals("gain.200", v.maxPostGainId)
        assertEquals("fps.12", v.autoMinFpsId)
        assertFalse(v.aePriorityDisabled)
        // Display.
        assertEquals(ControlSurfaceStyle.Basic, v.controlSurfaceStyle)
        assertEquals(GridMode.Thirds, v.gridMode)
        assertEquals(2, v.viewfinderDivisor)
        assertEquals(4, v.videoViewfinderDivisor)
        assertTrue(v.showDcpQuickSelect)
        // Output.
        assertEquals("dng.lossless", v.dngCompressionId)
        assertEquals(98f, v.imageTone.jpegQuality)
        assertEquals("jpeg.422", v.imageTone.jpegChromaSubsamplingId)
        assertTrue(v.ultraHdrEnabled)
        // Engine and develop.
        assertTrue(v.experimentalZeroCopyEnabled)
        assertTrue(v.persistentEngineEnabled)
        assertEquals(DemosaicAlgorithm.Amaze, v.demosaicAlgorithm)
        assertEquals(2, v.photoFccSteps)
        assertEquals(1, v.photoHighlightMethod)
        // Film: off; every factory look has DIR couplers (no spread) and no grain/halation/diffusion/filters.
        assertFalse(v.filmSimEnabled)
        assertEquals(FilmFactoryPresets.baseLook, v.filmSimLook)
        for (preset in FilmFactoryPresets.all) {
            val look = preset.look
            assertEquals(1f, look.dirCouplersAmount, preset.id)
            assertEquals(0f, look.dirCouplersDiffusionUm, preset.id)
            assertFalse(look.grainEnabled || look.halationEnabled, preset.id)
            assertFalse(look.cameraDiffusionEnabled || look.printDiffusionEnabled, preset.id)
            assertFalse(look.cameraUvFilterEnabled || look.cameraIrFilterEnabled, preset.id)
        }
    }

    @Test fun dngCompressionDefaultsToLossless() {
        val controller = PersistentSettingsController()
        assertEquals("dng.lossless", controller.state.value.values.dngCompressionId)
    }

    @Test fun dngCompressionChoiceUpdatesPreferenceAndPublishes() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        controller.dispatch(SetChoice(ChoiceSelectorKind.DngCompression, "dng.uncompressed"))
        assertEquals("dng.uncompressed", controller.state.value.values.dngCompressionId)
        assertEquals("dng.uncompressed", persisted?.dngCompressionId)
        controller.dispatch(SetChoice(ChoiceSelectorKind.DngCompression, "dng.lossless"))
        assertEquals("dng.lossless", controller.state.value.values.dngCompressionId)
    }

    @Test fun invalidDngCompressionChoiceIsRejectedWithoutMutatingPreference() {
        var writes = 0
        val controller = PersistentSettingsController(onValuesChanged = { writes++ })
        controller.dispatch(SetChoice(ChoiceSelectorKind.DngCompression, "dng.invalid"))
        assertEquals("dng.lossless", controller.state.value.values.dngCompressionId)
        assertEquals(0, writes)
    }

    @Test fun dngCompressionSelectorReturnsToDngSection() {
        val controller = PersistentSettingsController()
        controller.dispatch(OpenSection(SettingsSection.Dng))
        controller.dispatch(OpenSelector(ChoiceSelectorKind.DngCompression))
        controller.dispatch(SetChoice(ChoiceSelectorKind.DngCompression, "dng.uncompressed"))
        assertEquals(
            SettingsDestination.Section(SettingsSection.Dng),
            controller.state.value.presentation.destination
        )
    }

    @Test fun selectorUsesStableCandidateIdentity() {        val controller = PersistentSettingsController()
        controller.dispatch(SetChoice(ChoiceSelectorKind.MaxPostGain, "gain.200"))
        assertEquals("gain.200", controller.state.value.values.maxPostGainId)
        assertEquals("gain.200", controller.state.value.runtime.effective.maxPostGainId)
        controller.dispatch(SetChoice(ChoiceSelectorKind.AutoMinFps, "fps.12"))
        assertEquals("fps.12", controller.state.value.values.autoMinFpsId)
        assertEquals("fps.12", controller.state.value.runtime.effective.autoMinFpsId)
    }

    @Test fun capabilityReplacementPreservesUnsupportedPreferencesAndInvalidatesEffectiveValues() {
        val controller =
            PersistentSettingsController(
                initialState = SettingsFixtures.initialState(),
                defaults = SettingsFixtures.initialState().values
            )
        controller.dispatch(SetChoice(ChoiceSelectorKind.SaveLocation, "storage.pictures_raw"))
        controller.dispatch(SetChoice(ChoiceSelectorKind.FalseColorPreset, "monitor.falsecolor.skin"))
        controller.dispatch(SetChoice(ChoiceSelectorKind.PeakingSensitivity, "peaking.high"))
        controller.dispatch(SetChoice(ChoiceSelectorKind.MaxPostGain, "gain.200"))
        controller.dispatch(SetChoice(ChoiceSelectorKind.AutoMinFps, "fps.12"))
        val preferred = controller.state.value.values

        val reduced =
            SettingsFixtures.capabilities(fullySupported = false).copy(
                saveLocationChoices = listOf(ChoiceCandidate("storage.dcim_camera", "Internal storage / DCIM/Camera")),
                falseColorPresets =
                    listOf(
                        FalseColorPresetCandidate("monitor.falsecolor.standard", "Standard", "Fixture")
                    ),
                peakingSensitivityChoices = listOf(ChoiceCandidate("peaking.normal", "Normal")),
                outputColorSpaces = listOf(ChoiceCandidate("output.srgb", "sRGB")),
                transferFunctions = listOf(ChoiceCandidate("transfer.srgb", "sRGB")),
                maxPostGainChoices = listOf(ChoiceCandidate("gain.100", "1x")),
                autoMinFpsChoices = listOf(ChoiceCandidate("fps.30", "30 fps"))
            )
        controller.dispatch(ApplySettingsCapabilities(reduced))

        assertEquals(preferred, controller.state.value.values)
        with(controller.state.value.runtime.effective) {
            assertNull(saveLocationId)
            assertNull(falseColorPresetId)
            assertNull(peakingSensitivityId)
            assertEquals("output.srgb", outputColorSpaceId)
            assertEquals("transfer.srgb", transferFunctionId)
            assertNull(maxPostGainId)
            assertNull(autoMinFpsId)
        }
    }

    @Test fun outputResetRestoresOutputOnly() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, 2f))
        controller.dispatch(SetChoice(ChoiceSelectorKind.JpegChromaSubsampling, "jpeg.444"))
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.JpegQuality, 95f))
        controller.dispatch(ConfirmReset(ResetTarget.Output))
        // Per-profile tone survives an output-only reset.
        assertEquals(2f, controller.state.value.values.rawrBaseTone.shadows)
        assertEquals(2f, controller.state.value.values.activeImageTone().shadows)
        assertEquals(
            SettingsFixtures.DEFAULT_OUTPUT_COLOR_SPACE_ID,
            controller.state.value.values.imageTone.outputColorSpaceId
        )
        assertEquals("transfer.srgb", controller.state.value.values.imageTone.transferFunctionId)
        assertEquals("jpeg.422", controller.state.value.values.imageTone.jpegChromaSubsamplingId)
        assertEquals(98f, controller.state.value.values.imageTone.jpegQuality)
    }

    @Test fun duplicateCapabilityIdsAreRejected() {
        val c = SettingsFixtures.capabilities()
        assertFailsWith<IllegalArgumentException> {
            c.copy(maxPostGainChoices = listOf(ChoiceCandidate("dup", "A"), ChoiceCandidate("dup", "B")))
        }
    }

    @Test fun invalidNumericApplicationValuesAreRejectedWithoutMutatingPreference() {
        val controller = PersistentSettingsController()
        val beforeTone = controller.state.value.values.imageTone
        val beforeRawr = controller.state.value.values.rawrBaseTone
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, Float.NaN))
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, 1000f))
        assertEquals(beforeTone, controller.state.value.values.imageTone)
        assertEquals(beforeRawr, controller.state.value.values.rawrBaseTone)
    }

    @Test fun backendApplicationStatusDoesNotRewritePreference() {
        val controller = PersistentSettingsController()
        val preferred = controller.state.value.values.oisEnabledPreference
        controller.dispatch(
            ReportOisApplication(
                controller.state.value.runtime.capabilityContextGeneration,
                SettingApplicationState(false, SettingApplicationStatus.Failed)
            )
        )
        assertEquals(preferred, controller.state.value.values.oisEnabledPreference)
        assertEquals(SettingApplicationStatus.Failed, controller.state.value.runtime.application.ois.status)
        assertEquals(false, controller.state.value.runtime.application.ois.effectiveValue)
    }

    @Test fun controlStyleIsGlobalPreferenceAndPublishesValuesChange() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertEquals(ControlSurfaceStyle.Basic, controller.state.value.values.controlSurfaceStyle)
        controller.dispatch(SetControlSurfaceStyle(ControlSurfaceStyle.Frosted))
        assertEquals(ControlSurfaceStyle.Frosted, controller.state.value.values.controlSurfaceStyle)
        assertEquals(ControlSurfaceStyle.Frosted, persisted?.controlSurfaceStyle)
    }

    @Test fun restoringPersistedValuesDoesNotWriteBackAndRejectsInvalidNumericData() {
        var writes = 0
        val controller = PersistentSettingsController(onValuesChanged = { writes++ })
        val persisted =
            controller.state.value.values.copy(
                locationTagging = true,
                imageTone =
                    controller.state.value.values.imageTone
                        .copy(shadows = Float.NaN)
            )
        controller.dispatch(RestorePersistentSettings(persisted))
        assertEquals(true, controller.state.value.values.locationTagging)
        assertEquals(ImageToneSpecs.shadows.defaultValue, controller.state.value.values.imageTone.shadows)
        assertEquals(0, writes)
    }
    @Test fun newFilmSectionsOpenAsSubpages() {
        val initial = SettingsFixtures.initialState()
        val dir = SettingsReducer.reduce(initial, OpenFilmSimSubPage(FilmSimSection.DirCouplers))
        assertEquals(SettingsDestination.FilmSimSubPage(FilmSimSection.DirCouplers), dir.presentation.destination)
        val diffusion = SettingsReducer.reduce(initial, OpenFilmSimSubPage(FilmSimSection.Diffusion))
        assertEquals(SettingsDestination.FilmSimSubPage(FilmSimSection.Diffusion), diffusion.presentation.destination)
        val output = SettingsReducer.reduce(initial, OpenFilmSimSubPage(FilmSimSection.Output))
        assertEquals(SettingsDestination.FilmSimSubPage(FilmSimSection.Output), output.presentation.destination)
    }

    @Test fun grainEmulsionDetailBackWalksTheTemporalStack() {
        val initial = SettingsFixtures.initialState()
        val grain = SettingsReducer.reduce(initial, OpenFilmSimSubPage(FilmSimSection.Grain))
        assertEquals(SettingsDestination.FilmSimSubPage(FilmSimSection.Grain), grain.presentation.destination)
        val emulsion = SettingsReducer.reduce(grain, OpenFilmSimDetail(FilmSimDetail.GrainEmulsion))
        assertEquals(
            SettingsDestination.FilmSimDetailPage(FilmSimDetail.GrainEmulsion),
            emulsion.presentation.destination
        )
        val texture = SettingsReducer.reduce(emulsion, OpenFilmSimDetail(FilmSimDetail.GrainTexture))
        assertEquals(
            SettingsDestination.FilmSimDetailPage(FilmSimDetail.GrainTexture),
            texture.presentation.destination
        )
        // Back returns to where you came from (emulsion), not the logical parent (Grain).
        val backToEmulsion = SettingsReducer.reduce(texture, NavigateBack)
        assertEquals(
            SettingsDestination.FilmSimDetailPage(FilmSimDetail.GrainEmulsion),
            backToEmulsion.presentation.destination
        )
        val backToGrain = SettingsReducer.reduce(backToEmulsion, NavigateBack)
        assertEquals(SettingsDestination.FilmSimSubPage(FilmSimSection.Grain), backToGrain.presentation.destination)
    }

    @Test fun backNavigationPopsExactlyOneSettingsLevel() {
        val initial = SettingsFixtures.initialState()
        val capture = SettingsReducer.reduce(initial, OpenSection(SettingsSection.Capture))
        val section = SettingsReducer.reduce(capture, OpenSection(SettingsSection.Exposure))
        val selector = SettingsReducer.reduce(section, OpenSelector(ChoiceSelectorKind.MaxPostGain))
        val backToSection = SettingsReducer.reduce(selector, NavigateBack)
        assertEquals(SettingsDestination.Section(SettingsSection.Exposure), backToSection.presentation.destination)
        val backToCapture = SettingsReducer.reduce(backToSection, NavigateBack)
        assertEquals(
            SettingsDestination.Section(SettingsSection.Capture),
            backToCapture.presentation.destination
        )
        val backToHome = SettingsReducer.reduce(backToCapture, NavigateBack)
        assertEquals(SettingsDestination.Home, backToHome.presentation.destination)
    }

    @Test fun graduatedSectionsFallBackToNewParents() {
        val initial = SettingsFixtures.initialState()
        val multiframe =
            initial.copy(
                presentation =
                    initial.presentation.copy(
                        destination = SettingsDestination.Section(SettingsSection.Multiframe),
                        backStack = emptyList()
                    )
            )
        assertEquals(
            SettingsDestination.Section(SettingsSection.Capture),
            SettingsReducer.reduce(multiframe, NavigateBack).presentation.destination
        )
        val filmSim =
            initial.copy(
                presentation =
                    initial.presentation.copy(
                        destination = SettingsDestination.Section(SettingsSection.FilmSim),
                        backStack = emptyList()
                    )
            )
        assertEquals(
            SettingsDestination.Section(SettingsSection.LookHub),
            SettingsReducer.reduce(filmSim, NavigateBack).presentation.destination
        )
        val exposure =
            initial.copy(
                presentation =
                    initial.presentation.copy(
                        destination = SettingsDestination.Section(SettingsSection.Exposure),
                        backStack = emptyList()
                    )
            )
        assertEquals(
            SettingsDestination.Section(SettingsSection.Capture),
            SettingsReducer.reduce(exposure, NavigateBack).presentation.destination
        )
    }

    @Test fun numericSliderDetentIndexTracksSemanticStep() {
        val spec = ImageToneSpecs.shadows
        assertEquals(0, numericStepIndex(spec, spec.minimum))
        assertEquals(100, numericStepIndex(spec, 0f))
        assertEquals(101, numericStepIndex(spec, 1f))
        assertEquals(200, numericStepIndex(spec, spec.maximum))
    }

    @Test fun capabilityReplacementResetsSupportedOisToPending() {
        val controller = PersistentSettingsController(SettingsFixtures.initialState(fullySupported = true))
        val generationA = controller.state.value.runtime.capabilityContextGeneration
        controller.dispatch(
            ReportOisApplication(generationA, SettingApplicationState(true, SettingApplicationStatus.Applied))
        )
        val preferred = controller.state.value.values

        controller.dispatch(ApplySettingsCapabilities(SettingsFixtures.capabilities(fullySupported = true)))

        assertEquals(preferred, controller.state.value.values)
        assertEquals(SettingApplicationStatus.Pending, controller.state.value.runtime.application.ois.status)
        assertNull(controller.state.value.runtime.application.ois.effectiveValue)
        assertTrue(controller.state.value.runtime.capabilityContextGeneration > generationA)
    }

    @Test fun capabilityReplacementTransitionsUnsupportedToSupportedPending() {
        val controller = PersistentSettingsController(SettingsFixtures.initialState(fullySupported = false))
        assertEquals(SettingApplicationStatus.Unsupported, controller.state.value.runtime.application.ois.status)

        controller.dispatch(ApplySettingsCapabilities(SettingsFixtures.capabilities(fullySupported = true)))

        assertEquals(SettingApplicationStatus.Pending, controller.state.value.runtime.application.ois.status)
    }

    @Test fun capabilityReplacementTransitionsSupportedToUnsupported() {
        val controller = PersistentSettingsController(SettingsFixtures.initialState(fullySupported = true))
        val preferred = controller.state.value.values

        controller.dispatch(ApplySettingsCapabilities(SettingsFixtures.capabilities(fullySupported = false)))

        assertEquals(preferred, controller.state.value.values)
        assertEquals(SettingApplicationStatus.Unsupported, controller.state.value.runtime.application.ois.status)
        assertNull(controller.state.value.runtime.application.ois.effectiveValue)
    }

    @Test fun staleBackendAcknowledgementFromPreviousCapabilityContextIsIgnored() {
        val controller = PersistentSettingsController(SettingsFixtures.initialState(fullySupported = true))
        val generationA = controller.state.value.runtime.capabilityContextGeneration
        controller.dispatch(ApplySettingsCapabilities(SettingsFixtures.capabilities(fullySupported = true)))
        val generationB = controller.state.value.runtime.capabilityContextGeneration
        assertTrue(generationB > generationA)
        assertEquals(SettingApplicationStatus.Pending, controller.state.value.runtime.application.ois.status)

        controller.dispatch(
            ReportOisApplication(generationA, SettingApplicationState(true, SettingApplicationStatus.Applied))
        )
        assertEquals(SettingApplicationStatus.Pending, controller.state.value.runtime.application.ois.status)

        controller.dispatch(
            ReportOisApplication(generationB, SettingApplicationState(true, SettingApplicationStatus.Applied))
        )
        assertEquals(SettingApplicationStatus.Applied, controller.state.value.runtime.application.ois.status)
        assertEquals(true, controller.state.value.runtime.application.ois.effectiveValue)
    }

    @Test fun gridModeIsOwnedByPersistentSettings() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetGridMode(GridMode.Cross))
        assertEquals(GridMode.Cross, controller.state.value.values.gridMode)
    }

    @Test fun levelMeterIsOffByDefaultAndReachesTheViewfinder() {
        val controller = PersistentSettingsController()
        assertFalse(controller.state.value.values.levelMeterEnabled)
        assertFalse(controller.state.value.values.toViewfinderQuickState().levelMeterEnabled)
        controller.dispatch(SetLevelMeter(true))
        assertTrue(controller.state.value.values.levelMeterEnabled)
        assertTrue(controller.state.value.values.toViewfinderQuickState().levelMeterEnabled)
    }

    @Test fun lightMeterIsOffByDefaultAndReachesTheViewfinder() {
        val controller = PersistentSettingsController()
        assertFalse(controller.state.value.values.lightMeterEnabled)
        assertFalse(controller.state.value.values.toViewfinderQuickState().lightMeterEnabled)
        controller.dispatch(SetLightMeter(true))
        assertTrue(controller.state.value.values.lightMeterEnabled)
        assertTrue(controller.state.value.values.toViewfinderQuickState().lightMeterEnabled)
    }

    @Test fun autoAntiFlickerFollowsTheFlickerSensor() {
        assertEquals(1, antibandingModeFor(AntiFlicker.Auto, 100))
        assertEquals(2, antibandingModeFor(AntiFlicker.Auto, 120))
        assertEquals(3, antibandingModeFor(AntiFlicker.Auto, null))
        // An explicit choice always wins over the sensor.
        assertEquals(2, antibandingModeFor(AntiFlicker.Hz60, 100))
        assertEquals(1, antibandingModeFor(AntiFlicker.Hz50, 120))
        assertEquals(0, antibandingModeFor(AntiFlicker.Off, 100))
    }

    @Test fun viewfinderDivisorIsDisplaySettingClampedToOneThroughFour() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetViewfinderDivisor(3))
        assertEquals(3, controller.state.value.values.viewfinderDivisor)
        controller.dispatch(SetViewfinderDivisor(9))
        assertEquals(4, controller.state.value.values.viewfinderDivisor)
        controller.dispatch(SetViewfinderDivisor(0))
        assertEquals(1, controller.state.value.values.viewfinderDivisor)
    }

    @Test fun multiframeTunablesAreBoundedAndResettableToCatalogDefaults() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetMultiframeNumericValue(MultiframeNumericParameter.MaxFrames, 12f))
        assertEquals(12, controller.state.value.values.multiframeTuning.maxFrames)

        controller.dispatch(SetMultiframeNumericValue(MultiframeNumericParameter.MaxFrames, 99f))
        assertEquals(12, controller.state.value.values.multiframeTuning.maxFrames)

        controller.dispatch(
            SetMultiframeNumericValue(
                MultiframeNumericParameter.MaxFrames,
                MultiframeSpecs.maxFrames.defaultValue
            )
        )
        assertEquals(MultiframeTuning().maxFrames, controller.state.value.values.multiframeTuning.maxFrames)
    }

    @Test fun photoDefringeDefaultsToEnabledWhileVideoStaysOff() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertTrue(controller.state.value.values.photoDefringeEnabled)
        assertEquals(1f, controller.state.value.values.photoDefringeStrength)
        assertEquals(0.02f, controller.state.value.values.photoDefringeEdgeThreshold)
        assertEquals(0.08f, controller.state.value.values.photoDefringeLumaFloor)
        assertFalse(controller.state.value.values.videoDefringeEnabled)

        controller.dispatch(SetPhotoDefringeEnabled(false))
        assertFalse(controller.state.value.values.photoDefringeEnabled)
        assertEquals(false, persisted?.photoDefringeEnabled)
        // Photo toggle must not touch the video side.
        assertFalse(controller.state.value.values.videoDefringeEnabled)
    }

    @Test fun videoFccIsSingleStepAndIndependentOfPhoto() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetPhotoFccSteps(4))

        val values = controller.state.value.values
        assertEquals(4, values.photoFccSteps)
        // Video FCC defaults off: recordings skip FCC regardless of steps.
        assertEquals(0, values.toVideoImageSettings().fccSteps)

        // Enabled video FCC is fixed at one step.
        controller.dispatch(SetVideoFccEnabled(true))
        assertEquals(1, controller.state.value.values.toVideoImageSettings().fccSteps)
        assertEquals(4, controller.state.value.values.photoFccSteps)
    }

    @Test fun photoAndVideoDefringeTunablesAreBoundedAndIndependent() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetPhotoDefringeStrength(2f))
        assertEquals(1f, controller.state.value.values.photoDefringeStrength)
        controller.dispatch(SetPhotoDefringeStrength(-1f))
        assertEquals(0f, controller.state.value.values.photoDefringeStrength)

        controller.dispatch(SetPhotoDefringeEdgeThreshold(1f))
        assertEquals(0.2f, controller.state.value.values.photoDefringeEdgeThreshold)
        controller.dispatch(SetPhotoDefringeEdgeThreshold(0f))
        assertEquals(0.005f, controller.state.value.values.photoDefringeEdgeThreshold)

        controller.dispatch(SetPhotoDefringeLumaFloor(1f))
        assertEquals(0.5f, controller.state.value.values.photoDefringeLumaFloor)
        controller.dispatch(SetPhotoDefringeLumaFloor(-1f))
        assertEquals(0f, controller.state.value.values.photoDefringeLumaFloor)

        controller.dispatch(SetVideoDefringeStrength(2f))
        assertEquals(1f, controller.state.value.values.videoDefringeStrength)
        // Photo strength untouched by the video edit.
        assertEquals(0f, controller.state.value.values.photoDefringeStrength)
    }

    @Test fun videoImageSettingsFollowVideoFieldsOnly() {
        val controller = PersistentSettingsController()
        // Photo edits must not leak into the video pipeline.
        controller.dispatch(SetPhotoHighlightThreshold(2f))
        controller.dispatch(SetPhotoDenoiseEnabled(true))
        controller.dispatch(SetPhotoDenoiseStrength(7f))
        controller.dispatch(SetPhotoDenoiseLuma(0.9f))
        controller.dispatch(SetPhotoDenoiseScales(3))
        var video = controller.state.value.values.toVideoImageSettings()
        assertEquals(1f, video.highlightThreshold)
        assertEquals(0f, video.waveletDenoiseStrength)
        assertEquals(0.25f, video.waveletDenoiseLuma)
        assertEquals(7, video.waveletDenoiseScales)

        controller.dispatch(SetVideoHighlightEnabled(true))
        controller.dispatch(SetVideoHighlightThreshold(1.5f))
        controller.dispatch(SetVideoDenoiseEnabled(true))
        controller.dispatch(SetVideoDenoiseStrength(3f))
        controller.dispatch(SetVideoDenoiseLuma(0.6f))
        controller.dispatch(SetVideoDenoiseScales(5))
        video = controller.state.value.values.toVideoImageSettings()
        assertTrue(video.highlightEnabled)
        assertEquals(1.5f, video.highlightThreshold)
        assertEquals(3f, video.waveletDenoiseStrength)
        assertEquals(0.6f, video.waveletDenoiseLuma)
        assertEquals(5, video.waveletDenoiseScales)
    }

    @Test fun waveletLumaAndScalesClampAndReachNativeSpec() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetPhotoDenoiseEnabled(true))
        controller.dispatch(SetPhotoDenoiseLuma(2f))
        controller.dispatch(SetPhotoDenoiseScales(42))
        var resolved = (controller.state.value.values.photoDenoise as DenoiseConfig.Wavelet)
            .resolve(StillPath.SINGLE)
        assertEquals(1f, resolved.waveletLuma)
        assertEquals(7, resolved.waveletScales)
        assertEquals(2, resolved.toModesArray().size)
        assertEquals(3, resolved.toStrengthsArray().size)
        assertEquals(1f, resolved.toStrengthsArray()[2])
        assertEquals(7, resolved.toModesArray()[1])
        controller.dispatch(SetPhotoDenoiseLuma(0.5f))
        controller.dispatch(SetPhotoDenoiseScales(5))
        resolved = (controller.state.value.values.photoDenoise as DenoiseConfig.Wavelet)
            .resolve(StillPath.SINGLE)
        assertEquals(0.5f, resolved.toStrengthsArray()[2])
        assertEquals(5, resolved.toModesArray()[1])
    }

    @Test fun photoDenoiseOffParksValuesAndReEnableRestoresThem() {
        val controller = PersistentSettingsController()
        controller.dispatch(SetPhotoDenoiseEnabled(true))
        controller.dispatch(SetPhotoDenoiseStrength(3.5f))
        controller.dispatch(SetPhotoDenoiseScales(4))
        controller.dispatch(SetPhotoDenoiseEnabled(false))
        val off = controller.state.value.values.photoDenoise
        assertTrue(off is DenoiseConfig.Off)
        assertEquals(0f, off.resolve(StillPath.SINGLE).waveletStrength)
        assertEquals(3.5f, off.config.strength)
        val legacy = off.toLegacy()
        assertFalse(legacy.enabled)
        assertEquals(3.5f, legacy.waveletStrength)
        assertEquals(off, DenoiseConfig.fromLegacy(false, 3.5f, 1f, 0.25f, 4))
        controller.dispatch(SetPhotoDenoiseEnabled(true))
        val on = controller.state.value.values.photoDenoise as DenoiseConfig.Wavelet
        assertEquals(3.5f, on.config.strength)
        assertEquals(4, on.config.scales)
    }

    @Test fun multiframeBaseFrameModeDefaultsToSharpestAndIsPersistable() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertEquals(MultiframeBaseFrameMode.Sharpest, controller.state.value.values.multiframeBaseFrameMode)

        controller.dispatch(SetMultiframeBaseFrameMode(MultiframeBaseFrameMode.Middle))

        assertEquals(MultiframeBaseFrameMode.Middle, controller.state.value.values.multiframeBaseFrameMode)
        assertEquals(MultiframeBaseFrameMode.Middle, persisted?.multiframeBaseFrameMode)
        assertEquals(0, MultiframeBaseFrameMode.Middle.nativeId)
        assertEquals(1, MultiframeBaseFrameMode.Sharpest.nativeId)
    }

    @Test fun multiframeCpuAlignDefaultsToAutoAndIsPersistable() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertEquals(MultiframeCpuAlign.Auto, controller.state.value.values.multiframeCpuAlign)

        controller.dispatch(SetMultiframeCpuAlign(MultiframeCpuAlign.Off))

        assertEquals(MultiframeCpuAlign.Off, controller.state.value.values.multiframeCpuAlign)
        assertEquals(MultiframeCpuAlign.Off, persisted?.multiframeCpuAlign)
        // The native side reads these ids (MultiframeTuning::cpuAlignMode): 0 = Auto, 1 = always on, 2 = off.
        assertEquals(listOf(0, 1, 2), MultiframeCpuAlign.entries.map { it.nativeId })
        assertEquals(listOf("Auto", "Always on", "Off"), MultiframeCpuAlign.entries.map { it.label })
    }

    @Test fun multiframeRextureGrainDefaultsToFullAndIsPersistable() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertEquals(MultiframeRextureGrain.Full, controller.state.value.values.multiframeRextureGrain)
        assertEquals(false, controller.state.value.values.multiframeRextureNativeRgb)

        controller.dispatch(SetMultiframeRextureGrain(MultiframeRextureGrain.Even))

        assertEquals(MultiframeRextureGrain.Even, controller.state.value.values.multiframeRextureGrain)
        assertEquals(MultiframeRextureGrain.Even, persisted?.multiframeRextureGrain)
        assertEquals(listOf("Even", "Full texture"), MultiframeRextureGrain.entries.map { it.label })
    }

    @Test fun multiframeNativeContractKeepsItsLayout() {
        val native = MultiframeTuning().nativeValues()
        assertEquals(22, native.size)
        assertEquals(1f, native[0])  // output scale: native resolution only
        assertEquals(5f, native[1])
        assertEquals(1e-10f, native[2])
    }

    @Test fun multiframeMergeAlgorithmIsPersistableAndAppendedToNativeContract() {
        var persisted: SettingsValues? = null
        val controller = PersistentSettingsController(onValuesChanged = { persisted = it })
        assertEquals(MultiframeMergeAlgorithm.Rexture, controller.state.value.values.multiframeTuning.mergeAlgorithm)
        // Rawr 17U fork: HDR+ Bracketed (Steve's v26 patch) sits between Ed's two merges.
        assertEquals(listOf(MultiframeMergeAlgorithm.HdrPlusQuality, MultiframeMergeAlgorithm.HdrPlusBracketed, MultiframeMergeAlgorithm.Rexture), MultiframeMergeAlgorithm.entries)

        controller.dispatch(SetMultiframeMergeAlgorithm(MultiframeMergeAlgorithm.HdrPlusQuality))

        val tuning = controller.state.value.values.multiframeTuning
        assertEquals(MultiframeMergeAlgorithm.HdrPlusQuality, persisted?.multiframeTuning?.mergeAlgorithm)
        // Native layout: 22 tuning values, chroma flag, then algorithm id + fixed strength and tile size (bracket slots unused).
        assertEquals(22, tuning.nativeValues().size)
        assertEquals(listOf(2f, 13f, 32f, -3f, 0f, 0f), tuning.nativeMergeValues().toList())
        assertEquals(2, MultiframeMergeAlgorithm.HdrPlusQuality.nativeId)
        assertEquals(4, MultiframeMergeAlgorithm.Rexture.nativeId)
        controller.dispatch(SetMultiframeMergeAlgorithm(MultiframeMergeAlgorithm.Rexture))
        assertEquals(4f, controller.state.value.values.multiframeTuning.nativeMergeValues()[0])
    }

    @Test fun lookCanBeSetPerLens() {
        val base = PersistentSettingsController(onValuesChanged = {}).state.value.values
        val shared = base.rawrBaseTone.copy(contrast = 10f)
        var v = base.copy(lastLensId = "1x 50MP", rawrBaseTone = shared)
        // Own look for the 200 MP lens, then edit it there.
        v = v.withLensSelected("3.2x 200MP").withOwnLookForActiveLens(true)
        assertTrue(v.activeLensHasOwnLook)
        v = v.copy(rawrBaseTone = shared.copy(contrast = 40f), filmSimEnabled = !base.filmSimEnabled)
        // Back on a shared lens: shared look again.
        v = v.withLensSelected("1x 50MP")
        assertEquals(10f, v.rawrBaseTone.contrast)
        assertEquals(base.filmSimEnabled, v.filmSimEnabled)
        // Returning to the 200 MP lens restores its own look.
        v = v.withLensSelected("3.2x 200MP")
        assertEquals(40f, v.rawrBaseTone.contrast)
        assertEquals(!base.filmSimEnabled, v.filmSimEnabled)
        // Dropping it returns the lens to the shared look.
        v = v.withOwnLookForActiveLens(false)
        assertFalse(v.activeLensHasOwnLook)
        assertEquals(10f, v.rawrBaseTone.contrast)
        assertTrue(v.lookByLens.isEmpty())
    }

    @Test fun teleLensIdsFollowTheProfile() {
        val base = PersistentSettingsController(onValuesChanged = {}).state.value.values
        val own = base.copy(lastLensId = "1x 50MP").withLensSelected("4.3x DCG").withOwnLookForActiveLens(true)
        val v = own.copy(lastLensId = "3.2x 200>50").withTeleLensIds()
        assertEquals("Tele 200>50", v.lastLensId)
        assertEquals(setOf("Tele DCG"), v.lookByLens.keys)
        assertEquals(v, v.withTeleLensIds())
        val edited = own.copy(lensProfiles = listOf(LensProfile("4.3x DCG", "4")))
        assertEquals(edited, edited.withTeleLensIds())
    }

    @Test fun multiframeTuningCanBeSetPerLens() {
        val base = PersistentSettingsController(onValuesChanged = {}).state.value
        var state = base.withValues(base.values.copy(lastLensId = "3.2x 200MP"))
        // No entry: edits go to the shared tuning.
        state = reduceMultiframeSettings(state, SetMultiframeNumericValue(MultiframeNumericParameter.MaxFrames, 8f))
        assertEquals(8, state.values.multiframeTuning.maxFrames)
        assertFalse(state.values.activeLensHasOwnMultiframeTuning)
        // Own entry starts from the shared values, then edits stay on that lens.
        state = reduceMultiframeSettings(state, SetMultiframeLensOverride(true))
        state = reduceMultiframeSettings(state, SetMultiframeNumericValue(MultiframeNumericParameter.MaxFrames, 4f))
        state = reduceMultiframeSettings(state, SetMultiframeMergeAlgorithm(MultiframeMergeAlgorithm.HdrPlusQuality))
        assertEquals(4, state.values.activeMultiframeTuning.maxFrames)
        assertEquals(MultiframeMergeAlgorithm.HdrPlusQuality, state.values.activeMultiframeTuning.mergeAlgorithm)
        assertEquals(8, state.values.multiframeTuning.maxFrames)
        assertEquals(MultiframeMergeAlgorithm.Rexture, state.values.multiframeTuning.mergeAlgorithm)
        // Another lens reads the shared tuning.
        assertEquals(8, state.values.copy(lastLensId = "1x 50MP").activeMultiframeTuning.maxFrames)
        // Dropping the entry falls back to the shared tuning.
        state = reduceMultiframeSettings(state, SetMultiframeLensOverride(false))
        assertEquals(8, state.values.activeMultiframeTuning.maxFrames)
        assertTrue(state.values.multiframeTuningByLens.isEmpty())
    }

    @Test fun multiframeDefaultsFollowResearchedOperatingPoint() {
        val defaults = MultiframeTuning()
        assertEquals(MultiframeMergeAlgorithm.Rexture, defaults.mergeAlgorithm)
        assertEquals(17, defaults.maxFrames)
        // Rawr 17U fork: + HDR+ Bracketed's settings (Steve's v26 patch), shown only for that merge.
        assertEquals(
            listOf(MultiframeNumericParameter.MaxFrames, MultiframeNumericParameter.BracketEv, MultiframeNumericParameter.BracketFrames,
                MultiframeNumericParameter.LongFrameEv, MultiframeNumericParameter.UnderFrames, MultiframeNumericParameter.UnderEv),
            MultiframeSpecs.all.map { it.parameter })
        assertEquals(17f, MultiframeSpecs.forParameter(MultiframeNumericParameter.MaxFrames).defaultValue)
    }

    @Test fun everyMultiframeTunableExplainsLowerAndHigherImageEffects() {
        MultiframeSpecs.all.forEach { spec ->
            assertTrue(spec.supportingText.contains("Lower:"))
            assertTrue(spec.supportingText.contains("Higher:"))
        }
    }

    @Test fun invalidPersistedMultiframeTuningFallsBackFieldByField() {
        val restored = MultiframeTuning(maxFrames = 99).sanitized()
        assertEquals(MultiframeTuning().maxFrames, restored.maxFrames)
    }

    @Test fun removingLastStageFromSelectedProfileFallsBackToRawrBase() {
        val controller = PersistentSettingsController()
        val stage =
            ImportedLutStage(
                id = "stage-1",
                fileName = "look.cube",
                relativePath = "lut_profiles/files/stage-1.cube"
            )
        controller.dispatch(ImportLutStage(targetProfileId = null, stage = stage))
        val profileId = controller.state.value.values.selectedUserLutProfileId
        assertEquals(stage.id, profileId)
        assertEquals(ColorRenderProfile.UserLut, controller.state.value.values.colorRenderProfile)

        controller.dispatch(RemoveUserLutStage(profileId!!, stage.id))
        assertEquals(ColorRenderProfile.RawrBase, controller.state.value.values.colorRenderProfile)
        assertNull(controller.state.value.values.selectedUserLutProfileId)
    }

    @Test fun toneEditsApplyToActiveProfileOnly() {
        val controller = PersistentSettingsController()
        // RAWR NTRL active: edits land on rawrBaseTone.
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, 10f))
        assertEquals(10f, controller.state.value.values.rawrBaseTone.shadows)
        assertEquals(10f, controller.state.value.values.activeImageTone().shadows)

        // Import a LUT profile (selected + neutral tone), edit while active.
        val stage =
            ImportedLutStage(
                id = "stage-1",
                fileName = "look.cube",
                relativePath = "lut_profiles/files/stage-1.cube"
            )
        controller.dispatch(ImportLutStage(targetProfileId = null, stage = stage))
        val profileId = controller.state.value.values.selectedUserLutProfileId!!
        assertEquals(0f, controller.state.value.values.activeImageTone().shadows)
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, -20f))
        val lutTone = controller.state.value.values.userLutProfiles.single { it.id == profileId }.tone
        assertEquals(-20f, lutTone.shadows)
        assertEquals(-20f, controller.state.value.values.activeImageTone().shadows)
        // RAWR NTRL tone is untouched.
        assertEquals(10f, controller.state.value.values.rawrBaseTone.shadows)

        // Switching back to RAWR NTRL restores its tone.
        controller.dispatch(SetColorRenderProfile(ColorRenderProfile.RawrBase))
        assertEquals(10f, controller.state.value.values.activeImageTone().shadows)
    }

    @Test fun globalToneParamsStayGlobalAcrossProfiles() {        val controller = PersistentSettingsController()
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.JpegQuality, 95f))
        assertEquals(95f, controller.state.value.values.imageTone.jpegQuality)
        val stage =
            ImportedLutStage(
                id = "stage-1",
                fileName = "look.cube",
                relativePath = "lut_profiles/files/stage-1.cube"
            )
        controller.dispatch(ImportLutStage(targetProfileId = null, stage = stage))
        assertEquals(95f, controller.state.value.values.imageTone.jpegQuality)
        assertEquals(95f, controller.state.value.values.activeImageTone().jpegQuality)
    }

    @Test fun renderProfileSyncKeyIgnoresToneButTracksStructure() {
        val controller = PersistentSettingsController()
        val before = controller.state.value.values.renderProfileSyncKey()
        // Tone-only edits must not retrigger the expensive native profile switch.
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, 15f))
        assertEquals(before, controller.state.value.values.renderProfileSyncKey())

        val stage =
            ImportedLutStage(
                id = "stage-1",
                fileName = "look.cube",
                relativePath = "lut_profiles/files/stage-1.cube"
            )
        controller.dispatch(ImportLutStage(targetProfileId = null, stage = stage))
        val lutKey = controller.state.value.values.renderProfileSyncKey()
        controller.dispatch(SetNumericValue(ImageToneNumericParameter.Shadows, -15f))
        assertEquals(lutKey, controller.state.value.values.renderProfileSyncKey())

        // Structure edits still retrigger the native rebuild.
        controller.dispatch(SetUserLutAfterAction(stage.id, AfterLutAction.ConvertToJpegSrgb))
        assertTrue(controller.state.value.values.renderProfileSyncKey() != lutKey)
    }

    @Test fun filmDescriptionUsesDashPerLineExifStyle() {
        val look = FilmSimLook(film = 14, paper = 5, dirCouplersAmount = 0.88f)
        val lines = look.describeFilm().lines()
        assertEquals("Film simulation:", lines.first())
        assertTrue(lines.any { it == "- Stock: C200" })
        assertTrue(lines.any { it == "- Paper: Crystal Archive II" })
        assertTrue(lines.any { it == "- DIR couplers: 0.88" })
        assertTrue(lines.none { it.contains("·") })
        val minimal = FilmSimLook().describeFilm()
        assertTrue(minimal.lines().any { it.startsWith("- Grain: ") })
    }

    @Test fun dirAmountUsesZeroToOneAcrossStocksAndOlderLooks() {
        val spec = FilmSimSpecs.forParameter(FilmSimNumericParameter.DirCouplersAmount)
        assertEquals(0f, spec.minimum)
        assertEquals(1f, spec.maximum)
        for (film in listOf(2, 16, 18)) {
            val old = FilmSimLook(film = film, dirCouplersAmount = 1.7f)
            assertEquals(1f, old.toFloatArray()[44])
            assertEquals(1f, old.withNumeric(
                SetFilmSimNumericValue(FilmSimNumericParameter.DirCouplersAmount, 2f)
            ).dirCouplersAmount)
            val historicalFloats = FilmSimLook(film = film).toFloatArray()
            historicalFloats[44] = 1.7f
            val historical = historicalFloats.joinToString(",") + "|" +
                FilmSimLook(film = film).toIntArray().joinToString(",")
            assertEquals(1f, FilmSimCodec.decodeLook(historical)?.dirCouplersAmount)
        }
    }

    @Test fun positiveStocksSelectDirectScanAndLeaveManualProcessOverride() {
        val controller = PersistentSettingsController()
        for (film in FilmStocks.positiveFilmIndices) {
            controller.dispatch(SetFilmSimDiscreteValue(FilmSimDiscreteField.Film, film))
            val look = controller.state.value.values.filmSimLook
            assertEquals(1, look.process)
            assertFalse(look.scanNegativeInvert)
        }
        controller.dispatch(SetFilmSimDiscreteValue(FilmSimDiscreteField.Process, 0))
        assertEquals(0, controller.state.value.values.filmSimLook.process)
    }
}
