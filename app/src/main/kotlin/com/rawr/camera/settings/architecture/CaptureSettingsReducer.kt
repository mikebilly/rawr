package com.rawr.camera.settings.architecture

import com.rawr.camera.settings.model.*

/** Edits owned by the capture settings feature. */
internal fun reduceCaptureSettings(
    state: SettingsUiState, action: SettingsApplicationAction
): SettingsUiState = when (action) {
    is SetSelfTimer -> {
        state.withValues(state.values.copy(selfTimer = action.value))
    }

    is SetLocationTagging -> {
        state.withValues(state.values.copy(locationTagging = action.enabled))
    }

    is SetOisPreference -> {
        if (state.capabilities.oisSupported) {
            state.withValues(state.values.copy(oisEnabledPreference = action.enabled)).withApplication(
                ois = SettingApplicationState(action.enabled, SettingApplicationStatus.Applied)
            )
        } else {
            state
        }
    }

    is SetAntiFlicker -> {
        state.withValues(state.values.copy(antiFlicker = action.value)).withApplication(
            antiFlicker = SettingApplicationState(action.value, SettingApplicationStatus.Applied)
        )
    }

    is SetExposureStep -> {
        state.withValues(state.values.copy(exposureStep = action.value))
    }

    is SetHighlightProtection -> {
        state.withValues(state.values.copy(highlightProtection = action.value))
    }

    is SetAutoKeyExposure -> {
        state.withValues(
            if (action.video) state.values.copy(videoAutoKeyExposure = action.value)
            else state.values.copy(autoKeyExposure = action.value)
        )
    }

    is SetLocalTone -> {
        state.withValues(
            state.values.copy(
                photoToneMapping = action.mode ?: state.values.photoToneMapping,
                localToneShadowsEv = action.shadowsEv?.let(LocalToneLimits::shadowsEv) ?: state.values.localToneShadowsEv,
                localToneTuning = action.tuning?.sanitized() ?: state.values.localToneTuning
            )
        )
    }

    is SetControlSurfaceStyle -> {
        state.withValues(state.values.copy(controlSurfaceStyle = action.style))
    }

    is SetLensProfiles -> {
        state.withValues(state.values.copy(lensProfiles = action.lenses))
    }

    is SetCaptureControlLayout -> {
        state.withValues(state.values.copy(captureControlLayout = action.layout))
    }

    is SetLensBarGrouping -> {
        state.withValues(state.values.copy(lensBarGrouping = action.value))
    }

    is SetLensBarSize -> {
        state.withValues(state.values.copy(lensBarSize = action.value))
    }

    is SetGridMode -> {
        state.withValues(state.values.copy(gridMode = action.value))
    }

    is SetViewfinderDivisor -> {
        state.withValues(state.values.copy(viewfinderDivisor = action.divisor.coerceIn(1, 4)))
    }
    is SetVideoViewfinderDivisor -> {
        state.withValues(state.values.copy(videoViewfinderDivisor = action.divisor.coerceIn(1, 4)))
    }
    is SetShowDcpQuickSelect -> {
        state.withValues(state.values.copy(showDcpQuickSelect = action.enabled))
    }
    is SetViewfinderControlVisible -> {
        state.withValues(state.values.withVfControl(action.control, action.visible))
    }
    is SetEyeControlsViewfinder -> {
        state.withValues(state.values.copy(vfEyeControls = action.enabled))
    }
    is SetLevelMeter -> {
        state.withValues(state.values.copy(levelMeterEnabled = action.enabled))
    }
    is SetLightMeter -> {
        state.withValues(state.values.copy(lightMeterEnabled = action.enabled))
    }
    else -> error("Unsupported capture settings action: $action")
}
