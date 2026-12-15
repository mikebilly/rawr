package com.rawr.camera.ui.controls

import com.rawr.camera.ui.CaptureColors
import android.net.Uri
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.layout.layout
import androidx.compose.ui.zIndex
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.layout.onGloballyPositioned
import androidx.compose.ui.layout.positionInRoot
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.input.pointer.pointerInput
import com.rawr.camera.architecture.*
import com.rawr.camera.model.*
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureDimens
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.TileColor

internal val CameraRowHeight = 40.dp
internal val ClusterSlotHeight = 40.dp
private val ClusterRowGap = 6.dp
private val ClusterHeight = ClusterSlotHeight * 2 + ClusterRowGap
/** Room above and below the buttons so the cluster's corners frame the labels instead of running along them. */
private val ClusterBleed = 3.dp
private val ClusterBoxHeight = ClusterHeight + ClusterBleed * 2
private val FooterHeight = 48.dp
internal val SideColumnWidth = 54.dp
internal val ShutterDiameter = 72.dp
internal val ShutterTouchSize = 80.dp
private val ModeButtonWidth = 48.dp
private val ModeButtonGap = 10.dp
/** The shutter cluster hugs the shutter: a fixed slot per side and a centre just wider than the shutter's touch area. */
private val ClusterSlotWidth = 60.dp
/** The empty margin between a slot column's edge and its label, which is narrower than the column. */
private val ClusterLabelInset = 10.dp
/** Horizontal clearance between a slot's label and the cluster's edge. */
private val ClusterMargin = 16.dp
private fun clusterWidth(center: Dp) = ClusterSlotWidth * 2 + center + ClusterMargin * 2
internal val PreviewLabelMuted = Color(0xFFD1D3D4)
internal val UtilitySize = 34.dp
internal val UtilityCorner = 9.dp
internal val UtilityShape = RoundedCornerShape(UtilityCorner)

/**
 * The tray's blocks and the empty space inside each box (see [trayBlock]). [EvenTray] spreads the blocks so the visible
 * gaps are equal, at least [TrayMinGap] each; nothing else in the tray is tuned by hand. The lens row's label has air
 * above and below it, the exposure row (sliders or scrubbers, the same either way so switching moves nothing) a little,
 * the cluster's top slots start a little inside its box, and the footer's labels sit in the middle of theirs.
 */
private val TrayMinGap = 16.dp
private val LensInsets = TrayInsets(13.dp, 13.dp)
private val ExposureInsets = TrayInsets(4.dp, 4.dp)
private val ClusterInsets = TrayInsets(ClusterBleed, ClusterBleed)
// The footer's tallest thing is the gallery thumbnail, so while it sits there the room inside its box is what is left
// around that; without it the footer is just the Photo/Video labels.
private val FooterInsetsWithGallery = TrayInsets((FooterHeight - UtilitySize) / 2, (FooterHeight - UtilitySize) / 2)
private val FooterInsetsLabels = TrayInsets(17.dp, 17.dp)
private fun footerInsets(arrangement: ControlArrangement) =
    if (arrangement.galleryPlace == GalleryPlace.Footer) FooterInsetsWithGallery else FooterInsetsLabels
/** The gallery thumbnail when it sits beside the shutter. */
private val BigGallerySize = 56.dp

/** The least tray height that keeps every gap at [TrayMinGap], for the blocks this [arrangement] shows. */
internal fun controlTrayHeight(arrangement: ControlArrangement): Dp {
    val exposureRow = arrangement.slidersInTray || arrangement.scrubbersInTray
    val lensRow = !arrangement.lensesOnViewfinder
    val heights = listOfNotNull(
        if (lensRow) CameraRowHeight else null, if (exposureRow) CaptureDimens.ExposureControlHeight else null, ClusterBoxHeight, FooterHeight
    )
    val insets = listOfNotNull(if (lensRow) LensInsets else null, if (exposureRow) ExposureInsets else null, ClusterInsets, footerInsets(arrangement))
    return trayMinHeight(heights, insets, TrayMinGap)
}

/**
 * The height the capture drawers (and the Look page) were laid out for. The tray has since been trimmed so the
 * viewfinder can use the full width; the drawers keep their size and cover the viewfinder's bottom edge as they slide up.
 */
internal val DrawerBaseHeight = 234.dp
internal enum class RulerPanel { Exposure, Focus, WhiteBalance }

/** Present while the user is rearranging the slots: which slot is picked, and how to pick one. */
internal class SlotEditing(val selected: ControlSlot?, val onSelect: (ControlSlot) -> Unit)

/** What fills [slot]: its element, or while customizing an empty frame to pick it by. */
@Composable
internal fun TraySlot(context: ElementContext, slot: ControlSlot, editing: SlotEditing?, size: Modifier) {
    val arrangement = context.quick.arrangement
    // Minimal leaves the lenses, the shutter, the gallery and Photo/Video, also while customizing (it has no slots to edit).
    val element = if (arrangement.minimal) null else arrangement.slots(context.state.captureMode)[slot]
    if (editing != null) {
        EditableSlot(slot, element, context, editing.selected == slot, size) { editing.onSelect(slot) }
    } else if (element != null) {
        ElementButton(element, context, size)
    }
}

/**
 * The lens row: the two slots beside the lens rail. It sits in the tray, or over the bottom of the viewfinder, so it
 * takes everything it needs rather than reading the tray's own state.
 */
@Composable
internal fun CameraRowContent(
    context: ElementContext,
    editing: SlotEditing?,
    lensGroups: List<PhysicalLensGroup>,
    preferredLensVariants: Map<String, String>,
    lensPickerOpen: Boolean,
    onOpenLensPicker: () -> Unit,
    onCloseLensPicker: () -> Unit,
    onPickLensVariant: (String) -> Unit,
    onOpenLensSettings: (String) -> Unit,
    modifier: Modifier = Modifier
) {
    // A side with nothing in it draws nothing, so with one side filled the lens rail would sit off centre: the empty
    // side keeps its room. With both empty the rail takes the whole row.
    val arrangement = context.quick.arrangement
    fun filled(slot: ControlSlot) =
        editing != null || (!arrangement.minimal && arrangement.slots(context.state.captureMode)[slot] != null)
    val startFilled = filled(ControlSlot.CameraRowStart)
    val endFilled = filled(ControlSlot.CameraRowEnd)
    Row(
        modifier.fillMaxWidth().height(CameraRowHeight).padding(horizontal = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(2.dp)
    ) {
        TraySlot(context, ControlSlot.CameraRowStart, editing, Modifier.size(CameraRowHeight))
        if (!startFilled && endFilled) Spacer(Modifier.size(CameraRowHeight))
        Box(Modifier.weight(1f)) {
            com.rawr.camera.ui.ZoomDialPopup()
            LensRail(
                state = context.state,
                groups = lensGroups,
                preferredVariants = preferredLensVariants,
                enabled = !context.videoLocked && editing == null,
                overPreview = context.overPreview,
                pickerOpen = lensPickerOpen,
                onOpenPicker = onOpenLensPicker,
                onClosePicker = onCloseLensPicker,
                onPickVariant = onPickLensVariant,
                onSelectLens = { context.dispatch(SelectLens(it)) },
                onOpenLensSettings = onOpenLensSettings,
                modifier = Modifier.fillMaxWidth()
            )
        }
        if (startFilled && !endFilled) Spacer(Modifier.size(CameraRowHeight))
        TraySlot(context, ControlSlot.CameraRowEnd, editing, Modifier.size(CameraRowHeight))
    }
}

/**
 * The controls below the viewfinder: the camera row (two slots around the lens rail), the ruler row, the shutter
 * cluster (two slots on each side of the shutter) and the footer (gallery, Photo/Video, drawer chevrons). What sits in
 * each slot comes from the user's [com.rawr.camera.model.ControlArrangement].
 */
@Composable
internal fun ControlTray(
    context: ElementContext,
    latestImageUri: Uri?,
    onOpenLatestImage: () -> Unit,
    onOpenRenderer: () -> Unit,
    onOpenLensSettings: (String) -> Unit,
    videoControls: VideoControlState,
    onToggleVideoRecording: () -> Unit,
    selectedRulers: RulerPanel,
    lensPickerOpen: Boolean,
    lensGroups: List<PhysicalLensGroup>,
    preferredLensVariants: Map<String, String>,
    onOpenLensPicker: () -> Unit,
    onCloseLensPicker: () -> Unit,
    onPickLensVariant: (String) -> Unit,
    editing: SlotEditing?,
    onStartEditing: () -> Unit,
    drag: TrayDrag,
    modifier: Modifier
) {
    val state = context.state
    val dispatch = context.dispatch
    val overlay = context.overPreview
    val photo = state.captureMode == CaptureMode.Photo
    val videoLocked = context.videoLocked
    val arrangement = context.quick.arrangement
    // Minimal leaves the lenses, the shutter, the gallery and Photo/Video, also while customizing (it has no slots to edit).
    val minimal = arrangement.minimal
    val slots = if (minimal) emptyMap() else arrangement.slots(state.captureMode)
    val onSelectRulers = context.onSelectRulers
    val rulers = effectiveRulers(state, selectedRulers)
    // A preset picked in the palette uses the same ruler row as a long press on WB.
    LaunchedEffect(state.whiteBalanceMode) {
        if (state.whiteBalanceMode == WhiteBalanceMode.ManualTempTint) onSelectRulers(RulerPanel.WhiteBalance)
    }
    LaunchedEffect(state.focus.mode) {
        if (state.focus.mode == FocusMode.Mf) onSelectRulers(RulerPanel.Focus)
    }

    @Composable
    fun Slot(slot: ControlSlot, size: Modifier) = TraySlot(context, slot, editing, size)

    @Composable
    fun CameraRow() = CameraRowContent(
        context, editing, lensGroups, preferredLensVariants, lensPickerOpen,
        onOpenLensPicker, onCloseLensPicker, onPickLensVariant, onOpenLensSettings
    )

    @Composable
    fun SliderRow() {
        if (arrangement.scrubbersInTray) ScrubberRow(state, dispatch, Modifier.padding(horizontal = 4.dp))
        else ExposureSliders(state, dispatch, rulers, onSelectRulers)
    }

    // Dragging a row while customizing: the rows are the tray's first children, the footer comes last.
    val rows = arrangement.visibleRows
    val currentRows by rememberUpdatedState(rows)
    val currentArrangement by rememberUpdatedState(arrangement)
    fun Modifier.draggable(row: TrayRow): Modifier = if (editing == null) this else this.pointerInput(row) {
        detectRowDrag(
            onStart = {
                val at = currentRows.indexOf(row)
                if (at >= 0 && at < drag.ys.size) { drag.index = at; drag.top = drag.ys[at].toFloat(); drag.row = row }
            },
            onEnd = {
                // Let go over the viewfinder: the row floats there.
                if (drag.overViewfinder && drag.row == row) {
                    context.onQuickEvent(CaptureQuickEvent.SetArrangement(currentArrangement.placedRow(row, true)))
                }
                drag.index = -1; drag.row = null; drag.overViewfinder = false
            }
        ) { amount ->
            val at = currentRows.indexOf(row)
            if (drag.index < 0 || at < 0 || drag.ys.size <= currentRows.size) return@detectRowDrag
            val last = currentRows.lastIndex
            val half = drag.heights[at] / 2f
            // Held between the first and the last row's middles, whatever their heights, so a short row can still be
            // passed; a row that can float may also go up over the viewfinder.
            val floats = row != TrayRow.Shutter
            val lowest = if (floats) -drag.heights[at].toFloat() else drag.ys[0] + drag.heights[0] / 2f - half
            drag.top = (drag.top + amount).coerceIn(lowest, drag.ys[last] + drag.heights[last] / 2f - half)
            val middle = drag.top + half
            drag.overViewfinder = floats && middle < 0f
            // Until the layout has caught up with the last swap, the neighbours' places are not known.
            if (drag.overViewfinder || drag.stale) return@detectRowDrag
            // Past the middle of a neighbour: the row swaps places with it.
            val up = at > 0 && middle <= drag.ys[at - 1] + drag.heights[at - 1] / 2f
            val down = at < last && middle >= drag.ys[at + 1] + drag.heights[at + 1] / 2f
            if (up || down) {
                drag.index = if (up) at - 1 else at + 1
                drag.stale = true
                context.onQuickEvent(CaptureQuickEvent.SetArrangement(currentArrangement.movedRow(row, up)))
            }
        }
    }
    /** The mark drawn at the top of a row while customizing, so it reads as something to drag. */
    @Composable
    fun BoxScope.Grip(inset: Dp) {
        if (editing != null) DragGrip(Modifier.align(Alignment.TopCenter).offset(y = inset / 2 - 9.dp))
    }

    val accent = CaptureColors.Accent
    EvenTray(
        modifier.then(if (overlay) Modifier else Modifier.background(Color.Black))
            .onGloballyPositioned { drag.trayTopInRoot = it.positionInRoot().y }
            .drawBehind { drawInsertionLine(drag, accent) },
        drag
    ) {
        // The lens row (with the buttons beside it), the shooting controls and the shutter cluster stack in the order
        // the user chose; the footer stays last. Controls that are off, or over the viewfinder, leave no row at all, so
        // their height goes to the gaps.
        @Composable
        fun Lenses() = Box(
            // On top of what it overlaps on a short screen, so its buttons keep their whole touch area.
            Modifier.zIndex(1f).trayBlock(LensInsets.top, LensInsets.bottom, TrayRow.Lenses).testTag(CaptureTestTags.trayRow(TrayRow.Lenses))
                .draggable(TrayRow.Lenses)
        ) { CameraRow(); Grip(LensInsets.top) }
        @Composable
        fun Exposure() = Box(
            Modifier.trayBlock(ExposureInsets.top, ExposureInsets.bottom, TrayRow.Controls).testTag(CaptureTestTags.trayRow(TrayRow.Controls))
                .draggable(TrayRow.Controls)
        ) {
            SliderRow()
            // While customizing the row only moves: its rulers and scrubbers are covered, so a drag on them drags the row.
            if (editing != null) Box(Modifier.matchParentSize().pointerInput(Unit) { detectTapGestures { } })
            Grip(ExposureInsets.top)
        }

        @Composable
        fun Cluster() {
            val center = arrangement.shutterSpacing.centerDp.dp
            val left = listOf(ControlSlot.ShutterLeftTop, ControlSlot.ShutterLeftBottom)
            val right = listOf(ControlSlot.ShutterRightTop, ControlSlot.ShutterRightBottom)
            // Editing shows every slot, filled or not; otherwise a side with one element centres it.
            val shownLeft = if (editing != null) left else left.filter { it in slots }
            val shownRight = if (editing != null) right else right.filter { it in slots }
            Box(
                Modifier.fillMaxWidth().trayBlock(ClusterInsets.top, ClusterInsets.bottom, TrayRow.Shutter).height(ClusterBoxHeight)
                    .testTag(CaptureTestTags.trayRow(TrayRow.Shutter)).draggable(TrayRow.Shutter)
                    // A long press on the cluster itself, between and around its buttons, starts rearranging.
                    .then(if (editing == null) Modifier.pointerInput(Unit) {
                        detectTapGestures(onLongPress = { onStartEditing() })
                    } else Modifier)
            ) {
                Grip(ClusterInsets.top)
                if (arrangement.galleryPlace != GalleryPlace.Footer) {
                    // Bigger than in the footer, and centred in what is left between the screen's edge and the nearest
                    // button label: the room beside the slot columns, plus the empty margin inside each column.
                    BoxWithConstraints(Modifier.fillMaxSize()) {
                        val onLeft = arrangement.galleryPlace == GalleryPlace.ShutterLeft
                        // With no buttons on its side (Minimal, or emptied slots) the nearest thing is the shutter itself.
                        val buttons = if (onLeft) shownLeft else shownRight
                        val room = if (buttons.isEmpty()) (maxWidth - ShutterDiameter) / 2
                        else (maxWidth - (ClusterSlotWidth * 2 + center)) / 2 + ClusterLabelInset
                        val size = minOf(BigGallerySize, room - 16.dp).coerceAtLeast(UtilitySize)
                        val side = if (onLeft) Alignment.CenterStart else Alignment.CenterEnd
                        Box(Modifier.align(side).width(room), contentAlignment = Alignment.Center) {
                            Thumbnail(
                                state, latestImageUri, onOpenLatestImage, Modifier.size(size),
                                onLongClick = onOpenRenderer,
                                enabled = !videoLocked && editing == null
                            )
                        }
                    }
                }
                ClusterDividers(shownLeft.size, shownRight.size, center)
                Row(
                    Modifier.align(Alignment.Center).fillMaxHeight().width(ClusterSlotWidth * 2 + center),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    val actionModifier = Modifier.fillMaxWidth().height(ClusterSlotHeight)
                    Column(Modifier.width(ClusterSlotWidth), verticalArrangement = Arrangement.spacedBy(ClusterRowGap)) {
                        shownLeft.forEach { Slot(it, actionModifier) }
                    }
                    Box(Modifier.width(center), contentAlignment = Alignment.Center) {
                        Box(if (editing != null) Modifier.alpha(.3f) else Modifier) {
                            if (photo) {
                                Shutter(dispatch, Modifier, state.selfTimerRemainingMs != null, state.longExposure)
                            } else {
                                VideoRecordButton(
                                    videoControls, state.orientation, onToggleVideoRecording,
                                    countingDown = state.selfTimerRemainingMs != null
                                )
                            }
                        }
                        // No captures while rearranging.
                        if (editing != null) Box(Modifier.size(ShutterTouchSize).pointerInput(Unit) { detectTapGestures { } })
                    }
                    Column(Modifier.width(ClusterSlotWidth), verticalArrangement = Arrangement.spacedBy(ClusterRowGap)) {
                        shownRight.forEach { Slot(it, actionModifier) }
                    }
                }
            }
        }

        rows.forEach { row ->
            key(row) {
                when (row) {
                    TrayRow.Lenses -> Lenses()
                    TrayRow.Controls -> Exposure()
                    TrayRow.Shutter -> Cluster()
                }
            }
        }
        Box(Modifier.fillMaxWidth().trayBlock(footerInsets(arrangement).top, footerInsets(arrangement).bottom).height(FooterHeight)) {
            if (arrangement.galleryPlace == GalleryPlace.Footer) {
                Box(Modifier.align(Alignment.CenterStart).width(SideColumnWidth), contentAlignment = Alignment.Center) {
                    Thumbnail(
                        state, latestImageUri, onOpenLatestImage, Modifier,
                        onLongClick = onOpenRenderer,
                        enabled = !videoLocked && editing == null
                    )
                }
            }
            Row(
                Modifier.align(Alignment.Center).testTag(CaptureTestTags.MODE_SELECTOR),
                horizontalArrangement = Arrangement.spacedBy(ModeButtonGap)
            ) {
                CaptureMode.entries.forEach { mode ->
                    val active = state.captureMode == mode
                    CaptureButton(
                        tag = CaptureTestTags.captureMode(mode.name),
                        description = "${mode.name} mode",
                        active = active,
                        role = Role.Tab,
                        enabled = !videoLocked,
                        modifier = Modifier.widthIn(min = ModeButtonWidth).fillMaxHeight(),
                        onClick = { if (!active) dispatch(SetCaptureMode(mode)) }
                    ) {
                        CaptureText(
                            mode.name, if (active) LabelColor else context.mutedLabel, Orientation.Portrait,
                            overPreview = overlay
                        )
                        if (active) {
                            Box(
                                Modifier.align(Alignment.Center).offset(y = 10.dp)
                                    .size(width = 6.dp, height = 1.dp).background(CaptureColors.Accent)
                            )
                        }
                    }
                }
            }
            // ^ opens the bottom drawer (the swipe-up), v the top drawer (the pull-down); a drawer with no
            // pages has no chevron.
            // They stay while customizing, so showing or hiding them is seen at once, but do nothing then.
            if (arrangement.drawerArrows) Row(Modifier.align(Alignment.CenterEnd).padding(end = 6.dp)) {
                if (arrangement.bottomDrawer.isNotEmpty()) {
                    DrawerChevron(CaptureTestTags.BOTTOM_DRAWER_OPEN, "Bottom drawer", up = true, enabled = !videoLocked && editing == null) {
                        context.onOpenDrawer(DrawerEdge.Bottom, null)
                    }
                }
                run {
                    DrawerChevron(CaptureTestTags.TOP_DRAWER_OPEN, "Top drawer", up = false, enabled = editing == null) {
                        context.onOpenDrawer(DrawerEdge.Top, null)
                    }
                }
            }
        }
    }
}

/** The line that shows where a row dragged down from the viewfinder would land in the tray. */
private fun DrawScope.drawInsertionLine(drag: TrayDrag, color: Color) {
    val at = drag.insertAt
    val rows = drag.ys.size - 1
    if (at < 0 || rows < 0) return
    val y = when {
        rows == 0 -> 0f
        at <= 0 -> drag.ys[0].toFloat()
        at >= rows -> (drag.ys[rows - 1] + drag.heights[rows - 1]).toFloat()
        else -> (drag.ys[at - 1] + drag.heights[at - 1] + drag.ys[at]) / 2f
    }
    drawLine(color, Offset(16.dp.toPx(), y), Offset(size.width - 16.dp.toPx(), y), 2.dp.toPx(), StrokeCap.Round)
}

/** A bare chevron with a generous touch target: no box, so it stays quiet next to the Photo/Video selector. */
@Composable
private fun DrawerChevron(tag: String, description: String, up: Boolean, enabled: Boolean, onClick: () -> Unit) {
    CaptureButton(
        tag = tag,
        description = description,
        enabled = enabled,
        modifier = Modifier.size(width = 44.dp, height = 48.dp),
        onClick = onClick
    ) { DrawerChevronGlyph(up) }
}

/** The faded divider between the rows of a two-button side; an active action glows its own label instead. */
@Composable
private fun ClusterDividers(left: Int, right: Int, center: Dp) {
    Canvas(Modifier.fillMaxSize()) { drawClusterDividers(left, right, center) }
}

internal fun DrawScope.drawClusterDividers(left: Int, right: Int, center: Dp) {
    val start = size.width / 2f - clusterWidth(center).toPx() / 2f
    val end = size.width / 2f + clusterWidth(center).toPx() / 2f
    val centerLeft = size.width / 2f - center.toPx() / 2f
    val centerRight = size.width / 2f + center.toPx() / 2f
    val midY = size.height / 2f
    val dividerInset = 8.dp.toPx()
    fun divider(from: Float, to: Float) {
        if (to <= from) return
        val line = Brush.horizontalGradient(
            0f to Color.Transparent, .3f to Color.White.copy(alpha = .15f),
            .7f to Color.White.copy(alpha = .15f), 1f to Color.Transparent, startX = from, endX = to
        )
        drawLine(line, Offset(from, midY), Offset(to, midY), .8.dp.toPx())
    }
    if (left == 2) divider(start + ClusterMargin.toPx() + dividerInset, centerLeft - dividerInset / 2f)
    if (right == 2) divider(centerRight + dividerInset / 2f, end - ClusterMargin.toPx() - dividerInset)
}
