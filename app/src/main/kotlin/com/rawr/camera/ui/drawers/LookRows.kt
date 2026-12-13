package com.rawr.camera.ui.drawers

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Icon
import com.rawr.camera.ui.icons.Icons
import com.rawr.camera.ui.icons.outlined.ChevronLeft
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.nestedscroll.NestedScrollConnection
import androidx.compose.ui.input.nestedscroll.NestedScrollSource
import androidx.compose.ui.input.nestedscroll.nestedScroll
import androidx.compose.ui.unit.Velocity
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.FilmStripItem
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.SelectionColor
import com.rawr.camera.ui.controls.PreviewLabelMuted

/*
 * The rows the Look drawer and the look strip share. A look can be deep (film: sections, subsections, controls, and
 * a list of options behind some controls), so every level is its own row and the levels stack:
 *
 *   looks            every look side by side; the active one lifted
 *   sections         Light / Colour / ...
 *   subsections      only when a section has more than one
 *   controls         scrub cells of the open subsection (an option list takes this row while one is open)
 *
 * Nothing nests inside a row and nothing scrolls vertically, so each row keeps its full height however little room
 * the drawer has. Every row scrolls sideways on its own.
 */

/** Space between the scrub cells; also a place to start a scroll. */
private val CellGap = 18.dp

/**
 * Sideways scroll a row of the Look page has left over (a row that fits, or one at its end) stays with the page
 * instead of passing up to the drawer's pager, which would flip to the next page under the finger. The page tabs
 * change pages there.
 */
internal fun Modifier.keepSidewaysScroll(): Modifier = nestedScroll(SidewaysKeeper)

private object SidewaysKeeper : NestedScrollConnection {
    override fun onPostScroll(consumed: Offset, available: Offset, source: NestedScrollSource) = Offset(available.x, 0f)
    override suspend fun onPostFling(consumed: Velocity, available: Velocity) = Velocity(available.x, 0f)
}

private val LookTabText = androidx.compose.ui.graphics.Color(0xFFB9BCBE)

/** A text-only tap target of the look rows; the active one is lifted (a pill in the drawer, accent over the picture). */
@Composable
internal fun LookTab(
    tag: String,
    description: String,
    label: String,
    active: Boolean,
    overPreview: Boolean,
    height: Dp,
    modifier: Modifier = Modifier,
    size: Int = 12,
    changed: Boolean = false,
    role: Role = Role.Tab,
    /** The active tab is marked by a short accent bar under it, not a filled pill; over the picture it is the accent colour. */
    underline: Boolean = !overPreview,
    onClick: () -> Unit
) {
    CaptureButton(
        tag = tag,
        description = if (changed) "$description, changed" else description,
        active = active,
        role = role,
        modifier = modifier.height(height).then(
            if (active && !overPreview && !underline) Modifier.background(SelectionColor, RoundedCornerShape(8.dp)) else Modifier
        ),
        onClick = onClick
    ) {
        Column(Modifier.align(Alignment.Center), horizontalAlignment = Alignment.CenterHorizontally) {
            Row(Modifier.padding(horizontal = 10.dp), verticalAlignment = Alignment.CenterVertically) {
                CaptureText(
                    label,
                    when {
                        active && overPreview -> CaptureColors.Accent
                        active -> LabelColor
                        overPreview -> PreviewLabelMuted
                        else -> LookTabText
                    },
                    size = size, emphasized = active, overPreview = overPreview
                )
                if (changed) Box(Modifier.padding(start = 6.dp).size(5.dp).background(CaptureColors.Accent, CircleShape))
            }
            if (underline) Box(
                Modifier.padding(top = 3.dp).size(width = 18.dp, height = 2.dp)
                    .background(if (active) CaptureColors.Accent else androidx.compose.ui.graphics.Color.Transparent, RoundedCornerShape(1.dp))
            )
        }
    }
}

/** Every look in one row, the active one lifted and scrolled into view. Picking one keeps the row, for A/B. */
@Composable
internal fun LookChoicesRow(
    source: LookSource,
    overPreview: Boolean,
    tagPrefix: String,
    height: Dp,
    modifier: Modifier = Modifier,
    /** Right-aligned, so the looks sit by the thumb (the strip). */
    toTheRight: Boolean = false,
    size: Int = 12
) {
    val state = rememberLazyListState()
    val selected = source.choices.indexOfFirst { it.selected }
    // The active look is the first one in view: there at once, and brought back to the front when it changes.
    var placed by remember { mutableStateOf(false) }
    LaunchedEffect(selected, source.choices.size) {
        if (selected < 0) return@LaunchedEffect
        if (placed) state.animateScrollToItem(selected) else state.scrollToItem(selected)
        placed = true
    }
    val changed = source.quick?.params?.values?.any { !it.isDefault } == true
    LazyRow(
        modifier, state = state, verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = if (toTheRight) Arrangement.spacedBy(0.dp, Alignment.End) else Arrangement.Start
    ) {
        items(source.choices.withIndex().toList(), key = { it.index }) { (index, choice) ->
            LookTab(
                size = size,
                tag = CaptureTestTags.panelItem("${tagPrefix}pick_$index"),
                description = "Look ${choice.label}",
                label = choice.label.replace('_', ' '),
                active = choice.selected,
                overPreview = overPreview,
                height = height,
                changed = choice.selected && changed,
                role = Role.RadioButton,
                onClick = choice.onSelect
            )
        }
    }
}

internal fun lookItemKey(item: FilmStripItem): String = when (item) {
    is FilmStripItem.Numeric -> "n:${item.key}"
    is FilmStripItem.Discrete -> "d:${item.key}"
    is FilmStripItem.Flag -> "f:${item.key}"
}

/**
 * The open look's sections, subsections and controls as stacked rows. The drawer reads top down: sections, then
 * subsections, then controls. With [bottomUp] (the strip) the levels grow upward from the bottom instead, as the old
 * strip did: sections nearest the thumb, subsections above them, the controls on top.
 */
@Composable
internal fun LookParamsBlock(
    source: LookSource,
    overPreview: Boolean,
    tagPrefix: String,
    bottomUp: Boolean,
    cellWidth: Dp,
    tabHeight: Dp,
    modifier: Modifier = Modifier,
    /** The strip's look: two-line cells without a card, tabs in small type, every row parked by the right thumb. */
    compact: Boolean = false
) {
    val quick = source.quick ?: return
    val sections = quick.sections
    var sectionKey by remember(sections.map { it.key }) { mutableStateOf(sections.firstOrNull()?.key) }
    val section = sections.firstOrNull { it.key == sectionKey } ?: sections.firstOrNull() ?: return
    var subsectionKey by remember(section.key) { mutableStateOf(section.subsections.firstOrNull()?.key) }
    val subsection = section.subsections.firstOrNull { it.key == subsectionKey } ?: section.subsections.firstOrNull()
    // The control whose options are showing in place of the cells, if any.
    var drillKey by remember(section.key, subsection?.key) { mutableStateOf<String?>(null) }
    val drill = drillKey?.let { quick.discretes[it] }

    BoxWithConstraints(modifier.fillMaxWidth()) {
    // Parked: a row starts with its first items by the thumb (right) and a peek of the next; swipe left for more.
    val parked = if (compact) (maxWidth - (cellWidth * 2.5f + CellGap)).coerceAtLeast(0.dp) else 0.dp
    val rowPadding = PaddingValues(start = parked)
    val cellHeight = if (compact) CompactCellHeight else CellHeight

    @Composable
    fun SectionTabs() {
        LazyRow(Modifier.fillMaxWidth(), contentPadding = rowPadding, verticalAlignment = Alignment.CenterVertically) {
            items(sections, key = { it.key }) { candidate ->
                LookTab(
                    tag = CaptureTestTags.panelItem("${tagPrefix}section_${candidate.key}"),
                    description = candidate.label,
                    label = candidate.label,
                    active = candidate.key == section.key,
                    overPreview = overPreview,
                    height = tabHeight,
                    size = if (compact) 10 else 13,
                    underline = !compact,
                    changed = candidate.items.any { item ->
                        item is FilmStripItem.Numeric && quick.params[item.key]?.isDefault == false
                    },
                    onClick = { sectionKey = candidate.key }
                )
            }
        }
    }

    @Composable
    fun SubsectionTabs() {
        if (section.subsections.size > 1) LazyRow(Modifier.fillMaxWidth(), contentPadding = rowPadding, verticalAlignment = Alignment.CenterVertically) {
            items(section.subsections, key = { it.key }) { candidate ->
                LookTab(
                    tag = CaptureTestTags.panelItem("${tagPrefix}subsection_${candidate.key}"),
                    description = candidate.label,
                    label = candidate.label,
                    active = candidate.key == subsection?.key,
                    overPreview = overPreview,
                    height = tabHeight - 6.dp,
                    size = if (compact) 9 else 11,
                    underline = !compact,
                    onClick = { subsectionKey = candidate.key }
                )
            }
        }
    }

    @Composable
    fun Controls() {
        if (drill != null) {
            // An option list (a stock, a curve) is too long to step through one tap at a time: it takes the row, opening
            // with the current option first. Back stays put (left in the drawer, by the right thumb over the picture)
            // while the options scroll, so leaving is always one tap.
            val options = rememberLazyListState()
            LaunchedEffect(drill.key) { options.scrollToItem(drill.selectedIndex + 1) }
            Row(Modifier.fillMaxWidth().height(cellHeight), verticalAlignment = Alignment.CenterVertically) {
                if (!compact) LookBackButton(tagPrefix, overPreview, cellHeight) { drillKey = null }
                LazyRow(
                    Modifier.weight(1f).height(cellHeight), state = options,
                    horizontalArrangement = if (compact) Arrangement.spacedBy(2.dp, Alignment.End) else Arrangement.spacedBy(2.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    item(key = "name") {
                        CaptureText(
                            drill.shortLabel, if (overPreview) PreviewLabelMuted else LookTabText, size = if (compact) 9 else 11,
                            overPreview = overPreview, modifier = Modifier.padding(horizontal = 10.dp)
                        )
                    }
                    items(drill.options.size, key = { "o$it" }) { index ->
                        LookTab(
                            tag = CaptureTestTags.panelItem("${tagPrefix}option_${drill.key}_$index"),
                            description = drill.options[index],
                            label = drill.options[index],
                            active = index == drill.selectedIndex,
                            overPreview = overPreview,
                            height = cellHeight,
                            role = Role.RadioButton,
                            onClick = { source.scrubDiscrete(drill.key, index) }
                        )
                    }
                }
                if (compact) LookBackButton(tagPrefix, overPreview, cellHeight) { drillKey = null }
            }
        } else {
            // A sideways swipe anywhere on this row scrolls it: the scrub cells take up/down drags only. The wide gaps
            // are more to grab, so nobody has to aim a swipe.
            LazyRow(Modifier.fillMaxWidth(), contentPadding = rowPadding, horizontalArrangement = Arrangement.spacedBy(CellGap)) {
                items(subsection?.items.orEmpty(), key = ::lookItemKey) { item ->
                    // Names (a film stock) are longer than numbers: the drawer's cell for one is wider.
                    val cell = Modifier.width(if (item is FilmStripItem.Discrete && !compact) cellWidth * 1.6f else cellWidth)
                    when (item) {
                        is FilmStripItem.Numeric -> quick.params[item.key]?.let { LookScrubCell(it, source, cell, overPreview, compact) }
                        is FilmStripItem.Discrete -> quick.discretes[item.key]?.let {
                            LookChoiceCell(it, source, cell, overPreview, onOpen = { drillKey = item.key }, compact = compact)
                        }
                        is FilmStripItem.Flag -> quick.flags[item.key]?.let { LookToggleCell(it, source, cell, overPreview, compact) }
                    }
                }
            }
        }
    }

    Column(Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(if (compact) 2.dp else 6.dp)) {
        if (bottomUp) {
            Controls()
            SubsectionTabs()
            SectionTabs()
        } else {
            SectionTabs()
            SubsectionTabs()
            Controls()
        }
    }
    }
}

/** Undo and redo for the strip: just the icons, each shown only while it has something to do. */
@Composable
internal fun UndoRedoButtons(source: LookSource, tagPrefix: String, height: Dp) {
    if (source.canUndo) CaptureButton(
        tag = CaptureTestTags.panelItem("${tagPrefix}undo"), description = "Undo the last look change",
        modifier = Modifier.height(height).width(36.dp), onClick = source.undo
    ) { StripIcon(UndoIcon) }
    if (source.canRedo) CaptureButton(
        tag = CaptureTestTags.panelItem("${tagPrefix}redo"), description = "Redo the look change",
        modifier = Modifier.height(height).width(36.dp), onClick = source.redo
    ) { StripIcon(RedoIcon) }
}

@Composable
private fun BoxScope.StripIcon(icon: androidx.compose.ui.graphics.vector.ImageVector) {
    // A shadow under the icon keeps it readable over the picture, like the strip's text.
    Icon(icon, null, Modifier.align(Alignment.Center).offset(1.dp, 1.dp).size(18.dp), tint = androidx.compose.ui.graphics.Color.Black.copy(alpha = .6f))
    Icon(icon, null, Modifier.align(Alignment.Center).size(18.dp), tint = LabelColor)
}

/**
 * Back from an option list: a chevron and the word, no fill. Over the picture it is shadowed text like the rest of
 * the strip.
 */
@Composable
private fun LookBackButton(tagPrefix: String, overPreview: Boolean, height: Dp, onClick: () -> Unit) {
    CaptureButton(
        tag = CaptureTestTags.panelItem("${tagPrefix}option_back"),
        description = "Back to the controls",
        role = Role.Button,
        modifier = Modifier.height(height),
        onClick = onClick
    ) {
        if (overPreview) CaptureText("‹ Back", LabelColor, size = 11, emphasized = true, overPreview = true, modifier = Modifier.padding(horizontal = 10.dp).align(Alignment.Center))
        else Row(Modifier.padding(start = 2.dp, end = 12.dp).align(Alignment.Center), verticalAlignment = Alignment.CenterVertically) {
            Icon(Icons.Outlined.ChevronLeft, null, Modifier.size(20.dp), tint = LabelColor)
            CaptureText("Back", LabelColor, size = 13, emphasized = true)
        }
    }
}
