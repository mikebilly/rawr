package com.rawr.camera.settings.ui

import androidx.compose.foundation.layout.*
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.platform.LocalUriHandler
import androidx.core.net.toUri
import com.rawr.camera.BuildConfig
import com.rawr.camera.settings.architecture.*
import com.rawr.camera.settings.model.*

@Composable
internal fun AboutSettings(dispatch: SettingsDispatch) {
    var showLicenses by remember { mutableStateOf(false) }
    val uriHandler = LocalUriHandler.current
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("About")) {
        SettingsGroup {
            SettingsRow(
                "Rawr",
                "Version ${BuildConfig.VERSION_NAME}",
                testTag = SettingsTestTags.row("About", "app_version")
            )
            SettingDivider()
            // Rawr 17U fork: the people behind the fork's additions, the fork's page and its changelog.
            SettingsRow(
                "Credits",
                "Who made this fork possible",
                testTag = SettingsTestTags.row("About", "credits"),
                onClick = { dispatch.invoke(OpenSection(SettingsSection.Credits)) }
            )
            SettingDivider()
            SettingsRow(
                "Rawr 17U on GitHub",
                "github.com/utalpt/rawr",
                testTag = SettingsTestTags.row("About", "github"),
                onClick = { uriHandler.openUri("https://github.com/utalpt/rawr") }
            )
            SettingDivider()
            SettingsRow(
                "Changelog",
                "What changed in each version",
                testTag = SettingsTestTags.row("About", "changelog"),
                onClick = { uriHandler.openUri("https://github.com/utalpt/rawr/blob/xiaomi-17u/CHANGELOG.md") }
            )
            SettingDivider()
            SettingsRow(
                "Telegram community",
                "t.me/comrawr",
                testTag = SettingsTestTags.row("About", "telegram"),
                onClick = { uriHandler.openUri("https://t.me/comrawr") }
            )
            SettingDivider()
            SettingsRow(
                "License",
                "GNU GPL v3.0 only",
                testTag = SettingsTestTags.row("About", "license")
            )
            SettingDivider()
            SettingsRow(
                "Open-source licenses",
                "Third-party notices and full license texts",
                testTag = SettingsTestTags.row("About", "licenses"),
                onClick = { showLicenses = true }
            )
        }
    }
    if (showLicenses) {
        LicensesDialog(onDismiss = { showLicenses = false })
    }
}

/** Rawr 17U fork: Ed's backup rows, moved from About to their own page under System. */
@Composable
internal fun BackupSettings(onExportBackup: () -> Unit = {}, onImportBackup: () -> Unit = {}) {
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("Backup")) {
        SettingsGroup(
            description = "Settings, lens profiles and, if chosen, LUT profiles as a zip. Save location and GPU driver stay on this phone."
        ) {
            SettingsRow(
                "Export Backup",
                "Zip",
                testTag = SettingsTestTags.row("About", "export_backup"),
                onClick = onExportBackup
            )
            SettingDivider()
            SettingsRow(
                "Import Backup",
                testTag = SettingsTestTags.row("About", "import_backup"),
                onClick = onImportBackup
            )
        }
    }
}

@Composable
internal fun StorageSettings(state: SettingsUiState, onPickSaveDirectory: () -> Unit) {
    val id = state.values.saveLocationId
    val saveLocation =
        if (id.startsWith("storage.tree:")) {
            val uri = id.removePrefix("storage.tree:").toUri()
            android.net.Uri
                .decode(uri.lastPathSegment ?: "Selected folder")
                .substringAfterLast(':')
                .ifBlank { "Selected folder" }
        } else {
            state.capabilities.saveLocationChoices
                .firstOrNull { it.id == id }
                ?.label ?: "Unavailable"
        }
    SettingsPageContainer(testTag = SettingsTestTags.sectionRoot("Storage")) {
        SettingsGroup(
            description = "Photos and videos use this location. Choose any folder exposed by Android's system directory picker. Rawr keeps access after reboot."
        ) {
            SettingsRow(
                "Save Location",
                saveLocation,
                testTag = SettingsTestTags.row("Storage", "save_location"),
                onClick = onPickSaveDirectory
            )
        }
    }
}
