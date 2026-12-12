package com.rawr.camera.ui.drawers

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.ScrollState
import androidx.compose.runtime.remember
import androidx.compose.foundation.verticalScroll
import androidx.compose.runtime.Composable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.CaptureElement
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.ControlArrangement
import com.rawr.camera.model.ControlSlot
import com.rawr.camera.model.DrawerEdge
import com.rawr.camera.model.DrawerPage
import com.rawr.camera.model.ExposureStyle
import com.rawr.camera.model.ShutterSpacing
import com.rawr.camera.model.GalleryPlace
import com.rawr.camera.model.GlowColor
import com.rawr.camera.model.GlowStyle
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.semantics.Role
import com.rawr.camera.ui.TileColor
import com.rawr.camera.ui.TileShape
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.MutedLabelColor

/**
 * The content of the Customize page: with a slot picked it lists what can go there; otherwise it holds the screen
 * options and lets each drawer page move between the drawers. Every change applies at once.
 */
@Composable
internal fun CustomizeContent(
    mode: CaptureMode,
    arrangement: ControlArrangement,
    selectedSlot: ControlSlot?,
    onChange: (ControlArrangement) -> Unit,
    onDeselect: () -> Unit
) {
    if (selectedSlot == null) DrawerChoices(mode, arrangement, onChange)
    else SlotChoices(mode, arrangement, selectedSlot, onChange, onDeselect)
}

@Composable
private fun DrawerChoices(mode: CaptureMode, arrangement: ControlArrangement, onChange: (ControlArrangement) -> Unit) {
    val changed = arrangement != ControlArrangement.Default
    // What the layout was before Reset, so it can be brought back; any later change makes it stale.
    var undo by remember { mutableStateOf<ControlArrangement?>(null) }
    LaunchedEffect(arrangement) { if (arrangement != ControlArrangement.Default) undo = null }
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.weight(1f)) { SectionLabel("Layout") }
        val restore = undo
        if (restore != null) {
            CaptureButton(
                tag = CaptureTestTags.EDIT_UNDO,
                description = "Undo the reset and bring back the layout you had",
                modifier = Modifier.height(40.dp),
                onClick = { undo = null; onChange(restore) }
            ) { CaptureText("Undo reset", LabelColor, modifier = Modifier.padding(horizontal = 10.dp)) }
        } else {
            CaptureButton(
                tag = CaptureTestTags.EDIT_RESET,
                description = "Reset every slot and drawer to the default",
                enabled = changed,
                modifier = Modifier.height(40.dp),
                onClick = { undo = arrangement; onChange(ControlArrangement.Default) }
            ) {
                CaptureText("Reset", if (changed) LabelColor else MutedLabelColor.copy(alpha = .6f),
                    modifier = Modifier.padding(horizontal = 10.dp))
            }
        }
    }
    Card {
        SegmentedRow("minimal", "Minimal controls", listOf("Off", "On"), if (arrangement.minimal) 1 else 0, enabled = true, contained = true) {
            onChange(arrangement.copy(minimal = it == 1))
        }
        Hairline()
        // Minimal strips the shooting controls, so the choices rest while it is on.
        val exposureStyles = ExposureStyle.entries
        SegmentedRow("exposure_style", "Shooting controls", exposureStyles.map { it.label }, arrangement.exposureStyle.ordinal,
            enabled = !arrangement.minimal, contained = true) { onChange(arrangement.withExposureStyle(exposureStyles[it])) }
        Hairline()
        SegmentedRow("look_strip", "Look strip", listOf("Off", "On"), if (arrangement.lookStrip) 1 else 0, enabled = !arrangement.minimal, contained = true,
            optionDescriptions = listOf("No look strip over the viewfinder", "Show the look name and its parameters over the viewfinder")) {
            onChange(arrangement.copy(lookStrip = it == 1))
        }
        Hairline()
        SegmentedRow("lenses", "Lenses", listOf("Grouped", "Separate"), if (arrangement.groupLenses) 0 else 1, enabled = true, contained = true) {
            onChange(arrangement.copy(groupLenses = it == 0))
        }
        Hairline()
        SegmentedRow("shutter_spacing", "Shutter spacing", ShutterSpacing.entries.map { it.label }, arrangement.shutterSpacing.ordinal,
            enabled = true, contained = true) { onChange(arrangement.copy(shutterSpacing = ShutterSpacing.entries[it])) }
        Hairline()
        val places = GalleryPlace.entries
        SegmentedRow("gallery_place", "Gallery", places.map { it.label }, arrangement.galleryPlace.ordinal, enabled = true, contained = true,
            optionDescriptions = listOf("Gallery in the footer", "Gallery left of the shutter", "Gallery right of the shutter")) {
            onChange(arrangement.copy(galleryPlace = places[it]))
        }
        Hairline()
        SegmentedRow("drawer_arrows", "Drawer arrows", listOf("Show", "Hide"), if (arrangement.drawerArrows) 0 else 1, enabled = true, contained = true,
            optionDescriptions = listOf("Show the drawer arrows", "Hide the drawer arrows; swipe to open the drawers")) {
            onChange(arrangement.copy(drawerArrows = it == 0))
        }
        Hairline()
        SegmentedRow("monitor_strip", "Monitor strip", listOf("Show", "Hide"), if (arrangement.monitorStrip) 0 else 1, enabled = true, contained = true,
            optionDescriptions = listOf("Show the readout strip", "Hide the readout strip")) {
            onChange(arrangement.copy(monitorStrip = it == 0))
        }
    }
    SectionLabel("Appearance")
    Card {
        SegmentedRow("glow_style", "Glow", GlowStyle.entries.map { it.label }, arrangement.glowStyle.ordinal, enabled = true, contained = true) {
            onChange(arrangement.copy(glowStyle = GlowStyle.entries[it]))
        }
        Hairline()
        GlowColorRow(arrangement.glow) { onChange(arrangement.copy(glow = it)) }
    }
    SectionLabel("Drawers")
    val edges = listOf(DrawerEdge.Top, DrawerEdge.Bottom, null)
    Card {
        DrawerPage.movable.forEachIndexed { index, page ->
            if (index > 0) Hairline()
            SegmentedRow("drawer_${page.id}", page.label, listOf("Top", "Bottom", "Off"), edges.indexOf(arrangement.drawerOf(page)),
                enabled = true, contained = true) { picked -> onChange(arrangement.movePage(page, edges[picked])) }
        }
    }
}

/** One tile holding a section's rows, split by hairlines. */
@Composable
private fun Card(content: @Composable ColumnScope.() -> Unit) {
    Column(Modifier.fillMaxWidth().background(TileColor, TileShape), content = content)
}

@Composable
private fun Hairline() {
    Box(Modifier.fillMaxWidth().padding(horizontal = 10.dp).height(1.dp).background(Color.White.copy(alpha = .06f)))
}

@Composable
private fun SectionLabel(text: String) {
    CaptureText(text, MutedLabelColor, size = 11, emphasized = true, modifier = Modifier.padding(start = 2.dp, top = 6.dp))
}

/** The accent colour, as a row of swatches; the chosen one is ringed. */
@Composable
private fun GlowColorRow(selected: GlowColor, onSelect: (GlowColor) -> Unit) {
    Row(
        Modifier.fillMaxWidth().padding(start = 10.dp, end = 4.dp, top = 4.dp, bottom = 4.dp),
        verticalAlignment = Alignment.CenterVertically
    ) {
        CaptureText("Accent", LabelColor, modifier = Modifier.width(96.dp), maxLines = 2, emphasized = true)
        Column(Modifier.weight(1f)) { GlowColor.entries.chunked(8).forEach { row ->
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            row.forEach { color ->
                val active = color == selected
                CaptureButton(
                    tag = CaptureTestTags.panelItem("glow_${color.id}"),
                    description = "${color.label} accent",
                    active = active,
                    role = Role.RadioButton,
                    modifier = Modifier.size(width = 26.dp, height = 40.dp),
                    onClick = { onSelect(color) }
                ) {
                    Box(
                        Modifier.size(20.dp)
                            .then(if (active) Modifier.border(1.5.dp, LabelColor, CircleShape) else Modifier)
                            .padding(if (active) 3.dp else 2.dp)
                            .background(Color(color.argb), CircleShape)
                    )
                }
            }
        }
        } }
    }
}

@Composable
private fun SlotChoices(
    mode: CaptureMode,
    arrangement: ControlArrangement,
    slot: ControlSlot,
    onChange: (ControlArrangement) -> Unit,
    onDeselect: () -> Unit
) {
    val current = arrangement.element(mode, slot)
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.weight(1f).padding(start = 2.dp)) { CaptureText(slot.label, LabelColor, emphasized = true) }
        CaptureButton(
            tag = CaptureTestTags.panelItem("edit_back"),
            description = "Back to the drawers",
            modifier = Modifier.height(36.dp),
            onClick = onDeselect
        ) { CaptureText("Drawers", MutedLabelColor, modifier = Modifier.padding(horizontal = 8.dp)) }
    }
    val choices: List<CaptureElement?> = listOf(null) + CaptureElement.availableIn(mode)
    choices.chunked(2).forEach { row ->
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            row.forEach { element ->
                val elsewhere = element != null && arrangement.slotOf(mode, element)?.let { it != slot } == true
                QuickTile(
                    id = CaptureTestTags.choiceId(element),
                    label = element?.label ?: "Empty",
                    modifier = Modifier.weight(1f),
                    active = element == current,
                    detail = if (elsewhere) "In use · swaps" else null
                ) { onChange(arrangement.assign(mode, slot, element)) }
            }
            repeat(2 - row.size) { Spacer(Modifier.weight(1f)) }
        }
    }
}
