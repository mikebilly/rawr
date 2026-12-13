package com.rawr.camera.settings.ui

import androidx.compose.runtime.Composable
import androidx.compose.ui.platform.LocalContext
import com.rawr.camera.integration.GripSettings

/** Rawr 17U fork: the Xiaomi Photography Kit grip's controls (GripSettings). */
@Composable
internal fun PhotographyKitSettings() {
    val context = LocalContext.current
    SettingsPageContainer {
        SettingsGroup(
            description = "Rawr reads the grip over USB while its viewfinder is open, so the dial turns both ways, the red " +
                "button works and the shutter no longer opens the system camera. The grip goes back to the system when " +
                "you leave Rawr."
        ) {
            SettingsSwitchRow(
                title = "Read the grip over USB",
                checked = GripSettings.usb,
                supportingText = "Off: only the shutter and the lever work, as keys, and a long shutter press opens the system camera."
            ) { GripSettings.setUsb(context, it) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Offer Rawr when the grip is attached",
                checked = GripSettings.openOnAttach,
                supportingText = "Android offers to open Rawr when you attach the grip. Tick \"always\" there to keep the USB " +
                    "permission (no prompt each time). Off: attaching the grip never opens Rawr, and Rawr asks for the " +
                    "permission each time."
            ) { GripSettings.setOpenOnAttach(context, it) }
        }
        // The dial, lever, red button and half press are read over USB only: no controls to set without it.
        if (GripSettings.usb) SettingsGroup(title = "Controls") {
            DropdownChoiceRow(
                title = "Dial",
                selected = GripSettings.dial,
                values = GripSettings.Dial.entries,
                label = { it.label },
                supportingText = "One step per click, right goes up. Shutter and ISO lock that axis, as editing it on screen does."
            ) { GripSettings.setDial(context, it) }
            SettingDivider()
            DropdownChoiceRow(
                title = "Zoom lever",
                selected = GripSettings.lever,
                values = GripSettings.Lever.entries,
                label = { it.label },
                supportingText = "Zoom like the stock camera: held, it zooms smoothly from 0.6x up, changing lens on the " +
                    "way (the picture jumps a little there) and moving the tele's optics from 75 to 100 mm, then " +
                    "digital zoom. Lenses + tele zoom: on the tele it moves the optics; elsewhere, or pushed wide at " +
                    "75 mm, each press changes lens."
            ) { GripSettings.setLever(context, it) }
            SettingDivider()
            SettingsSwitchRow(
                title = "Zoom while recording",
                checked = GripSettings.zoomWhileRecording,
                enabled = GripSettings.lever == GripSettings.Lever.Zoom || GripSettings.dial == GripSettings.Dial.Zoom,
                supportingText = "With the stock-camera zoom: HEVC and APV keep zooming (digitally, on the lens in use) " +
                    "while recording. Those recordings have no gyro stabilisation. Off: the zoom is fixed at the start."
            ) { GripSettings.setZoomWhileRecording(context, it) }
            SettingDivider()
            DropdownChoiceRow(
                title = "Red button",
                selected = GripSettings.record,
                values = GripSettings.Record.entries,
                label = { it.label },
                supportingText = "Record: in Photo it switches to Video, a second press records."
            ) { GripSettings.setRecord(context, it) }
            SettingDivider()
            DropdownChoiceRow(
                title = "Half press",
                selected = GripSettings.halfPress,
                values = GripSettings.HalfPress.entries,
                label = { it.label },
                supportingText = "Focus: autofocus again on the focus point."
            ) { GripSettings.setHalfPress(context, it) }
        }
    }
}
