package com.rawr.camera.ui.controls

import com.rawr.camera.ui.CaptureColors
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.animateScrollBy
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawWithCache
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import com.rawr.camera.architecture.*
import com.rawr.camera.model.*
import kotlinx.coroutines.flow.first
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.MutedLabelColor
import com.rawr.camera.ui.ZoomDialState
import com.rawr.camera.ui.zoomDialDrag

private val TrailingNormal = Regex("""^(\d+(?:\.\d+)?[x×])\s+Normal$""", RegexOption.IGNORE_CASE)

private val MagnificationX = Regex("""(?<=\d)x(?=\s|$)""", RegexOption.IGNORE_CASE)

private fun lensRailLabels(lenses: List<LensCapability>): Map<String, String> {
    val labels = lenses.associate { lens ->
        val compact = TrailingNormal.matchEntire(lens.displayName)?.groupValues?.get(1) ?: lens.displayName
        lens.id to compact.replace(MagnificationX, "×")
    }
    val duplicateLabels = labels.values.groupingBy(String::uppercase).eachCount()
    return lenses.associate { lens ->
        val label = labels.getValue(lens.id)
        lens.id to if (duplicateLabels[label.uppercase()] == 1) label else lens.displayName
    }
}

@Composable
internal fun LensRail(
    state: CaptureUiState,
    groups: List<PhysicalLensGroup>,
    preferredVariants: Map<String, String>,
    enabled: Boolean,
    overPreview: Boolean,
    pickerOpen: Boolean,
    onOpenPicker: () -> Unit,
    onClosePicker: () -> Unit,
    onPickVariant: (String) -> Unit,
    onSelectLens: (String) -> Unit,
    onOpenLensSettings: (String) -> Unit,
    modifier: Modifier
) {
    val profileId = state.capabilities.cameraProfileId
    val lenses = remember(groups, state.selectedLensId, profileId, preferredVariants) {
        groups.map { group -> group.representative(state.selectedLensId, profileId, preferredVariants) }
    }
    val labels = remember(lenses) { lensRailLabels(lenses) }
    val position = lenses.indexOfFirst { it.id == state.selectedLensId }.coerceAtLeast(0)
    val rail = rememberLazyListState(initialFirstVisibleItemIndex = position)
    val openGroup = if (pickerOpen) groups.firstOrNull { group -> group.lenses.any { it.id == state.selectedLensId } } else null
    if (openGroup != null) {
        LensVariantRow(
            group = openGroup,
            selectedLensId = state.selectedLensId,
            orientation = Orientation.Portrait,
            overPreview = overPreview,
            onPick = onPickVariant,
            onClose = onClosePicker,
            modifier = modifier
        )
        return
    }
    LaunchedEffect(rail, lenses, position) {
        if (rail.layoutInfo.visibleItemsInfo.none { it.index == position }) rail.scrollToItem(position)
        val item = snapshotFlow { rail.layoutInfo.visibleItemsInfo.firstOrNull { it.index == position } }
            .first { it != null } ?: return@LaunchedEffect
        val viewport = rail.layoutInfo
        val center = (viewport.viewportStartOffset + viewport.viewportEndOffset) / 2f
        rail.animateScrollBy(item.offset + item.size / 2f - center)
    }
    val haptics = com.rawr.camera.ui.LocalCaptureHaptics.current
    LazyRow(
        state = rail,
        // Rawr 17U fork: a sideways drag opens the zoom dial (ui/ZoomDial.kt); a tap still picks a lens.
        modifier = modifier.height(CameraRowHeight).testTag(CaptureTestTags.LENS_RAIL)
            .zoomDialDrag(enabled || ZoomDialState.dragging) { haptics.detent() }
            .graphicsLayer { compositingStrategy = CompositingStrategy.Offscreen }
            .drawWithCache {
                val fadeWidth = minOf(14.dp.toPx(), size.width / 2f)
                val right = size.width - fadeWidth
                val leftFade = Brush.horizontalGradient(listOf(Color.Transparent, Color.Black), endX = fadeWidth)
                val rightFade = Brush.horizontalGradient(listOf(Color.Black, Color.Transparent), startX = right, endX = size.width)
                val fadeArea = Size(fadeWidth, size.height)
                onDrawWithContent {
                    drawContent()
                    if (rail.canScrollBackward) drawRect(leftFade, size = fadeArea, blendMode = BlendMode.DstIn)
                    if (rail.canScrollForward) drawRect(rightFade, topLeft = Offset(right, 0f), size = fadeArea, blendMode = BlendMode.DstIn)
                }
            },
        contentPadding = PaddingValues(horizontal = 4.dp),
        horizontalArrangement = Arrangement.spacedBy(4.dp, Alignment.CenterHorizontally)
    ) {
        itemsIndexed(lenses, key = { index, _ -> groups[index].id }) { index, lens ->
            val active = lens.id == state.selectedLensId
            val tint = if (overPreview) PreviewLabelMuted else MutedLabelColor
            CaptureButton(
                tag = CaptureTestTags.lens(lens.id),
                description = "Lens ${lens.displayName}",
                active = active,
                stateLabel = if (active && pickerOpen) "Picker open" else null,
                role = Role.RadioButton,
                enabled = enabled,
                modifier = Modifier.widthIn(min = 48.dp, max = 170.dp).height(CameraRowHeight),
                // Tapping the selected lens again opens its variants, when it has any.
                onClick = { if (!active) onSelectLens(lens.id) else if (groups[index].lenses.size > 1) onOpenPicker() },
                onHold = { onOpenLensSettings(lens.id) },
                holdLabel = "Lens settings"
            ) {
                CaptureText(
                    labels.getValue(lens.id),
                    tint,
                    Orientation.Portrait,
                    Modifier.padding(horizontal = 8.dp),
                    size = 15,
                    overPreview = overPreview,
                    emphasized = active,
                    glow = if (active) CaptureColors.Accent else null
                )
            }
        }
    }
}

/** Replaces the lens rail while open: the group label (tap to go back) and that group's variants. */
@Composable
private fun LensVariantRow(
    group: PhysicalLensGroup,
    selectedLensId: String,
    orientation: Orientation,
    overPreview: Boolean,
    onPick: (String) -> Unit,
    onClose: () -> Unit,
    modifier: Modifier
) {
    Row(
        modifier.height(CameraRowHeight).testTag(CaptureTestTags.LENS_VARIANTS),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(4.dp)
    ) {
        CaptureButton(
            tag = CaptureTestTags.panelItem("lens_group_close"),
            description = "Close ${group.label} lens variants",
            modifier = Modifier.height(CameraRowHeight).widthIn(min = 48.dp),
            onClick = onClose
        ) {
            CaptureText(
                "‹ ${group.label}",
                if (overPreview) PreviewLabelMuted else MutedLabelColor,
                orientation, Modifier.padding(horizontal = 6.dp), size = 12, overPreview = overPreview
            )
        }
        Box(
            Modifier.size(width = 1.dp, height = 18.dp)
                .background(if (overPreview) PreviewLabelMuted.copy(alpha = .5f) else MutedLabelColor.copy(alpha = .4f))
        )
        val variants = rememberLazyListState()
        // Only scroll when the variants overflow; short groups stay centred and fully visible.
        LaunchedEffect(variants, group) {
            snapshotFlow { variants.canScrollForward || variants.canScrollBackward }.first { it }
            variants.scrollToItem(group.lenses.indexOfFirst { it.id == selectedLensId }.coerceAtLeast(0))
        }
        LazyRow(
            Modifier.weight(1f).height(CameraRowHeight),
            state = variants,
            horizontalArrangement = Arrangement.spacedBy(4.dp, Alignment.CenterHorizontally)
        ) {
            items(group.lenses, key = { it.id }) { lens ->
                val active = lens.id == selectedLensId
                CaptureButton(
                    tag = CaptureTestTags.panelItem("lens_option_${lens.id}"),
                    description = "Lens ${lens.displayName}",
                    active = active,
                    role = Role.RadioButton,
                    modifier = Modifier.widthIn(min = 48.dp).height(CameraRowHeight),
                    onClick = { onPick(lens.id) }
                ) {
                    CaptureText(
                        lens.displayName,
                        if (overPreview) PreviewLabelMuted else MutedLabelColor,
                        orientation, Modifier.padding(horizontal = 5.dp), size = 15,
                        overPreview = overPreview, emphasized = active, glow = if (active) CaptureColors.Accent else null
                    )
                }
            }
        }
    }
}
