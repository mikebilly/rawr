package com.rawr.camera.settings.ui

import com.rawr.camera.i18n.tr
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.foundation.text.BasicTextField
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.border
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.rawr.camera.integration.CameraInventory
import com.rawr.camera.integration.CameraKeyCatalog
import com.rawr.camera.integration.CameraKeyInfo
import com.rawr.camera.integration.ProbedCamera
import com.rawr.camera.settings.architecture.NavigateBack
import com.rawr.camera.settings.architecture.SetLensProfiles
import com.rawr.camera.settings.architecture.SettingsDispatch
import com.rawr.camera.settings.model.LENS_NAME_MAX_LENGTH
import com.rawr.camera.settings.model.SENSOR_LAYOUT_BLOCKS
import com.rawr.camera.settings.model.LIVE_REMOSAIC_QUALITIES
import com.rawr.camera.settings.model.COLOUR_ORDERS
import com.rawr.camera.settings.model.PHOTO_OUTPUTS
import com.rawr.camera.settings.model.PHOTO_REMOSAIC_QUALITIES
import com.rawr.camera.settings.model.CAMERA_API_CHOICES
import com.rawr.camera.settings.model.CAMERA_WORKAROUNDS
import com.rawr.camera.settings.model.COMPANION_FALLBACKS
import com.rawr.camera.settings.model.AuxJpegSettings
import com.rawr.camera.settings.model.PhotoStreamSettings
import com.rawr.camera.settings.model.CompanionMode
import com.rawr.camera.settings.model.LensCamera
import com.rawr.camera.settings.model.LensCropEdges
import com.rawr.camera.settings.model.LensSensorLayout
import com.rawr.camera.settings.model.LensOutputSize
import com.rawr.camera.settings.model.LensSession
import com.rawr.camera.settings.model.StillSequence
import com.rawr.camera.settings.model.stillSequence
import com.rawr.camera.settings.model.isBufferUsage
import com.rawr.camera.settings.model.EXTENDED_ISO_MAX
import com.rawr.camera.settings.model.EXTENDED_SHUTTER_MAX_NS
import com.rawr.camera.settings.model.GATE_HOLDS
import com.rawr.camera.settings.model.LensExposure
import com.rawr.camera.settings.model.LensLevels
import com.rawr.camera.settings.model.LensMirror
import com.rawr.camera.settings.model.LensProfile
import com.rawr.camera.settings.model.RawStreamChoice
import com.rawr.camera.settings.model.RawStreamFormat
import com.rawr.camera.settings.model.REQUEST_DEFAULTS
import com.rawr.camera.settings.model.SESSION_PARAMS_POLICIES
import com.rawr.camera.settings.model.SettingsUiState
import com.rawr.camera.settings.model.VendorKey
import com.rawr.camera.settings.model.VendorKeyScope
import com.rawr.camera.settings.model.VendorKeyType
import com.rawr.camera.settings.model.effectiveLensProfiles
import com.rawr.camera.settings.model.formatVendorKeyValues
import com.rawr.camera.settings.model.newLensName
import com.rawr.camera.settings.model.parseVendorKeyValues
import com.rawr.camera.settings.model.removeLens
import com.rawr.camera.settings.model.upsertLens
import com.rawr.camera.settings.model.validateLensProfile
import com.rawr.camera.settings.model.validateVendorKey
import com.rawr.camera.settings.preferences.DcpFileStore
import com.rawr.camera.storage.PickFile
import com.rawr.camera.storage.launchPicker
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.rounded.Add
import com.rawr.camera.ui.icons.rounded.Check
import com.rawr.camera.ui.icons.rounded.Close
import java.util.Locale

// Lens editor: levels, sensor layout and exposure range.

@Composable
internal fun LevelsGroup(
    title: String,
    description: String?,
    levels: LensLevels,
    camera: ProbedCamera?,
    onChange: (LensLevels) -> Unit
) {
    SettingsGroup(title = title, description = description) { LevelsRows(levels, camera, "levels", onChange) }
}

/** Dynamic/static choice and the static values; shared by the lens, photo-stream and viewfinder levels. */
@Composable
internal fun LevelsRows(levels: LensLevels, camera: ProbedCamera?, tagPrefix: String, onChange: (LensLevels) -> Unit) {
    val cameraLevels = camera?.let { c ->
        c.blackLevels.takeIf { it.size == 4 && c.whiteLevel > 0 }?.let { black ->
            LensLevels(true, black.map { it.toFloat() }, c.whiteLevel.toFloat())
        }
    }
    Column(Modifier.fillMaxWidth().testTag(lensEditorTag(tagPrefix))) {
        CompactChoiceRow(listOf(false, true), levels.isStatic, { if (it) "Static" else "Dynamic" }) { static ->
            onChange(
                when {
                    !static -> levels.copy(isStatic = false)
                    levels.white > 0f -> levels.copy(isStatic = true)
                    else -> cameraLevels ?: levels.copy(isStatic = true)
                }
            )
        }
        if (levels.isStatic) {
            var perChannel by remember { mutableStateOf(levels.blackRggb.distinct().size > 1) }
            SettingDivider()
            SettingsSwitchRow(title = "Per-channel black levels", checked = perChannel) { on ->
                perChannel = on
                if (!on) onChange(levels.copy(blackRggb = List(4) { levels.blackRggb.first() }))
            }
            if (perChannel) {
                SettingsRow(
                    title = "Black",
                    supportingText = "Per channel: R, Gr, Gb, B",
                    trailing = {
                        Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                            listOf("R", "Gr", "Gb", "B").forEachIndexed { channel, label ->
                                LevelInput(levels.blackRggb[channel], width = 60.dp, placeholder = label) { v ->
                                    onChange(levels.copy(blackRggb = levels.blackRggb.mapIndexed { i, b -> if (i == channel) v else b }))
                                }
                            }
                        }
                    }
                )
            } else {
                LevelField("Black", levels.blackRggb.first()) { v -> onChange(levels.copy(blackRggb = List(4) { v })) }
            }
            LevelField("White", levels.white) { v -> onChange(levels.copy(white = v)) }
            if (cameraLevels != null && cameraLevels != levels) {
                TextButton(
                    onClick = {
                        perChannel = cameraLevels.blackRggb.distinct().size > 1
                        onChange(cameraLevels)
                    },
                    modifier = Modifier.padding(horizontal = 8.dp)
                ) {
                    Text(tr("Use camera values (black ${cameraLevels.blackRggb.joinToString("/") { formatLevel(it) }}, white ${formatLevel(cameraLevels.white)})"))
                }
            }
        }
    }
}

@Composable
internal fun LevelInput(value: Float, modifier: Modifier = Modifier, width: Dp = 104.dp, placeholder: String = "0", onValue: (Float) -> Unit) {
    var text by remember { mutableStateOf(formatLevel(value)) }
    LaunchedEffect(value) { if (text.toFloatOrNull() != value) text = formatLevel(value) }
    CompactInput(text, { t ->
        text = t
        t.toFloatOrNull()?.takeIf { it.isFinite() }?.let(onValue)
    }, modifier, width = width, placeholder = placeholder, isError = text.toFloatOrNull() == null, keyboard = KeyboardType.Decimal)
}

@Composable
internal fun LevelField(label: String, value: Float, hint: String? = null, onValue: (Float) -> Unit) {
    SettingsRow(title = label, supportingText = hint, trailing = { LevelInput(value, onValue = onValue) })
}

internal fun formatLevel(value: Float): String =
    if (value == Math.round(value).toFloat()) Math.round(value).toString() else value.toString()

@Composable
internal fun RawEdgeCropGroup(
    crop: LensCropEdges,
    rawWidth: Int,
    rawHeight: Int,
    cfaBlock: Int,
    onChange: (LensCropEdges) -> Unit
) {
    val period = 2 * cfaBlock.coerceAtLeast(1)
    SettingsGroup(
        title = "Raw edge crop",
        description = "Some sensor modes leave rows or columns with no image in them. Dropping them cleans up " +
            "the photo and the DNG, and keeps them off the viewfinder. The metering and the scopes still see " +
            "the whole frame."
    ) {
        SettingsSwitchRow(
            title = "Drop padded raw edges",
            checked = crop.enabled,
            testTag = lensEditorTag("crop_edges_enabled")
        ) { onChange(if (it) LensCropEdges(bottom = period) else LensCropEdges()) }
        if (crop.enabled) {
            SettingDivider()
            if (rawWidth > 0 && rawHeight > 0) {
                val keptWidth = (rawWidth - crop.left - crop.right).coerceAtLeast(0)
                val keptHeight = (rawHeight - crop.top - crop.bottom).coerceAtLeast(0)
                SettingsRow(
                    title = "Kept raw area",
                    value = "$keptWidth × $keptHeight",
                    supportingText = "Of $rawWidth × $rawHeight"
                )
                SettingDivider()
            }
            CaptureNumberField(
                "Left", crop.left, Modifier.testTag(lensEditorTag("crop_edges_left")),
                "Columns dropped from the left edge · steps of $period, so the colour order stays put"
            ) { onChange(crop.copy(left = it)) }
            CaptureNumberField(
                "Right", crop.right, Modifier.testTag(lensEditorTag("crop_edges_right")),
                "Columns dropped from the right edge · steps of $period"
            ) { onChange(crop.copy(right = it)) }
            CaptureNumberField(
                "Top", crop.top, Modifier.testTag(lensEditorTag("crop_edges_top")),
                "Rows dropped from the top edge · steps of $period"
            ) { onChange(crop.copy(top = it)) }
            CaptureNumberField(
                "Bottom", crop.bottom, Modifier.testTag(lensEditorTag("crop_edges_bottom")),
                "Rows dropped from the bottom edge · steps of $period"
            ) { onChange(crop.copy(bottom = it)) }
        }
    }
}

@Composable
internal fun SensorLayoutGroup(
    layout: LensSensorLayout,
    hasPhotoStream: Boolean = false,
    onChange: (LensSensorLayout) -> Unit
) {
    var editPhotoCfa by remember(hasPhotoStream) { mutableStateOf(false) }
    SettingsGroup(
        title = "Sensor layout",
        description = "Choose the mosaic the RAW actually contains. Quad and 4×4 are remosaiced to Bayer " +
            "at full resolution. Colour order sets the order of the pixels or same-colour blocks."
    ) {
        if (hasPhotoStream) {
            CompactChoiceRow(listOf(false, true), editPhotoCfa, { if (it) "Photo CFA" else "Viewfinder CFA" }) {
                editPhotoCfa = it
            }
            SettingDivider()
        }
        CompactChoiceRow(SENSOR_LAYOUT_BLOCKS, if (editPhotoCfa) layout.photoBlock else layout.block, ::sensorLayoutBlockLabel) {
            onChange(if (editPhotoCfa) layout.withPhotoBlock(it) else layout.copy(block = it))
        }
        SettingDivider()
        DropdownChoiceRow(
            title = if (hasPhotoStream) "Shared colour order" else "Colour order",
            selected = layout.colourOrder,
            values = listOf<String?>(null) + COLOUR_ORDERS,
            label = { it ?: "Camera's" },
            supportingText = if (hasPhotoStream) "Applies to both viewfinder and photo CFA, regardless of the selected tab." else null,
            testTag = lensEditorTag("sensor_colour_order"),
            onSelect = { onChange(layout.copy(colourOrder = it)) }
        )
        if ((!hasPhotoStream || !editPhotoCfa) && layout.block > 1) {
            SettingDivider()
            DropdownChoiceRow(
                title = "Live remosaic",
                selected = layout.liveRemosaic,
                values = LIVE_REMOSAIC_QUALITIES,
                label = ::remosaicQualityLabel,
                supportingText = (if (hasPhotoStream) "Viewfinder and video. " else "Viewfinder, video and merged photos. ") +
                    "Fast skips green interpolation: about 20% cheaper, softer colour detail. " +
                    "Detail (quad 2×2 only) follows edges and thin lines with the fewest colour fringes.",
                testTag = lensEditorTag("live_remosaic"),
                onSelect = { onChange(layout.copy(liveRemosaic = it)) }
            )
        }
        if (hasPhotoStream && editPhotoCfa && (layout.photoBlock == 4 || layout.photoBlock == 1)) {
            SettingDivider()
            DropdownChoiceRow(
                title = "Photo output",
                selected = layout.photoOutput,
                values = PHOTO_OUTPUTS.filter { it != "half" || layout.photoBlock == 1 },
                label = { photoOutputLabel(it, layout.photoBlock) },
                supportingText = "Bin or resample turns each photo frame into a smaller Bayer frame before it is stored " +
                    "and merged (a 200 MP frame becomes 50 MP, or " +
                    (if (layout.photoBlock == 4) "25 MP" else "22 MP") +
                    "): much faster merges, smaller files, JPEG available. " +
                    (if (layout.photoBlock == 4) "4×4 frames are summed in 2×2 blocks."
                    else "Bayer frames are binned with grid-free, anti-aliased weights that keep colour detail; no sharpening. " +
                        "Half resamples the full Bayer frame to half its pixels (50 MP to 25 MP)."),
                testTag = lensEditorTag("photo_output"),
                onSelect = { onChange(layout.copy(photoOutput = it, photoPhaseFit = layout.photoPhaseFit && it != "full")) }
            )
            if (layout.photoBlock == 4 && layout.photoOutput != "full") {
                SettingDivider()
                SettingsSwitchRow(
                    title = "Correct per-position response",
                    checked = layout.photoPhaseFit,
                    supportingText = "Fits the sensor's repeating grid pattern from each frame and removes it. " +
                        "Helps on some sensors, adds about 0.1 s per frame.",
                    testTag = lensEditorTag("photo_phase_fit")
                ) { onChange(layout.copy(photoPhaseFit = it)) }
            }
        }
        if (if (hasPhotoStream) editPhotoCfa && layout.photoBlock > 1 && layout.photoOutput == "full" else layout.block > 1) {
            SettingDivider()
            DropdownChoiceRow(
                title = "Photo remosaic",
                selected = layout.photoRemosaic,
                values = PHOTO_REMOSAIC_QUALITIES,
                label = ::remosaicQualityLabel,
                supportingText = "Single photos and merged frames. Detail fits a colour line per pixel: the fewest " +
                    "fringes on thin lines and edges. Detail+ also keeps each pixel's own sample where the colour is " +
                    "smooth: less colour noise and no false colour on thin lines, slightly slower (quad 2×2 only).",
                testTag = lensEditorTag("photo_remosaic"),
                onSelect = { onChange(layout.copy(photoRemosaic = it)) }
            )
            if (hasPhotoStream && layout.photoBlock == 2) {
                SettingDivider()
                SettingsSwitchRow(
                    title = "Correct per-position response",
                    checked = layout.photoPhaseFit,
                    supportingText = "Removes faint grid or diagonal stripes on sensors whose 2×2 pixels don't match, " +
                        "and blocky soft out-of-focus edges on sensors with one lens per 2×2 block, fitted from each photo.",
                    testTag = lensEditorTag("photo_phase_fit")
                ) { onChange(layout.copy(photoPhaseFit = it)) }
            }
        }
    }
}

// Named by the reduction, not by a megapixel count: the output size depends on the stream (a 200 MP stream bins to
// 50 or 22 MP, a 12 MP stream to 3 or 1.3 MP). Bayer frames bin 2x or 3x per side; 4x4 frames sum 2x2 blocks, or
// resample to half those pixels.
internal fun photoOutputLabel(output: String, photoBlock: Int): String = when (output) {
    "reduced" -> "Bin 2× (¼ of the pixels)"
    "reduced25" -> if (photoBlock == 4) "Resample (⅛ of the pixels)" else "Bin 3× (⅑ of the pixels)"
    "half" -> "Half (25 MP)"
    else -> "Full"
}

// The label without its pixel fraction, for the one-line lens summary.
internal fun photoOutputShortLabel(output: String, photoBlock: Int): String =
    photoOutputLabel(output, photoBlock).substringBefore(" (")

internal fun remosaicQualityLabel(quality: String): String = when (quality) {
    "fast" -> "Fast"
    "high" -> "High"
    "detail" -> "Detail"
    "detail+" -> "Detail+"
    else -> "Standard"
}

internal fun sensorLayoutBlockLabel(block: Int): String = when (block) {
    2 -> "Quad 2×2"
    4 -> "4×4"
    else -> "Bayer"
}

@Composable
internal fun ExtendedExposureGroup(exposure: LensExposure, onChange: (LensExposure) -> Unit) {
    SettingsGroup(
        title = "Exposure range",
        description = "Allow ISO and shutter requests beyond what the camera advertises. Some lenses honor them; " +
            "others clamp silently (a long exposure the camera shortened is flagged after capture). " +
            "Shutters longer than 1/5 s run only when you press the shutter. 0 keeps the camera's limit."
    ) {
        SettingsSwitchRow(title = "Allow requests outside range", checked = exposure.extended) {
            onChange(exposure.copy(extended = it))
        }
        // Off: "Highest ISO" caps the range (dual-gain modes stop below the sensor's advertised ISO).
        LevelField(
            "Highest ISO",
            exposure.isoMax.toFloat(),
            if (exposure.extended) "0 keeps the camera's limit"
            else "Caps ISO (e.g. DCG 797). 0 keeps the camera's limit"
        ) { v ->
            onChange(exposure.copy(isoMax = v.toInt().coerceIn(0, EXTENDED_ISO_MAX)))
        }
        if (exposure.extended) {
            LevelField("Longest shutter (s)", (exposure.shutterMaxNs / 1e9).toFloat(), "Up to 120 s. 0 keeps the camera's limit") { v ->
                onChange(exposure.copy(shutterMaxNs = (v.toDouble() * 1e9).toLong().coerceIn(0L, EXTENDED_SHUTTER_MAX_NS)))
            }
        }
    }
}
