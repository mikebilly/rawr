package com.rawr.camera.ui.drawers

import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyRow
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.background
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.CaptureMode
import com.rawr.camera.model.FilmStripItem
import com.rawr.camera.ui.CaptureButton
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LabelColor
import com.rawr.camera.ui.MutedLabelColor
import com.rawr.camera.ui.controls.PreviewLabelMuted

/** The strip for the look the capture screen is showing, with the same locks as the Look drawer. */
@Composable
internal fun LookStrip(context: DrawerContext, modifier: Modifier = Modifier) {
    val source = rememberLookSource(
        context.state, context.dispatch,
        context.renderProfiles.copy(locked = context.renderProfiles.locked || context.videoLocked),
        context.onSelectRenderProfile, context.filmQuick, context.onFilmEvent,
        videoMode = context.state.captureMode == CaptureMode.Video,
        history = context.lookHistory
    )
    LookStrip(source, modifier)
}

/** The strip's first row; the open one adds the look's rows under it. */
internal val LookStripHeight = 30.dp
private val StripRowHeight = LookStripHeight

/**
 * The look, compact, over the bottom of the viewfinder: bare text with a shadow, no cards. The first row is every look
 * side by side, the active one lifted, with PARAMS at its end. PARAMS opens the look's own rows under it: controls,
 * and the sections (and subsections) of a deep look such as film. It edits the same look as the Look drawer.
 */
@Composable
internal fun LookStrip(source: LookSource, modifier: Modifier = Modifier) {
    var open by remember { mutableStateOf(false) }
    val quick = source.quick
    // A look without controls (LOG) has nothing to open.
    LaunchedEffect(quick == null) { if (quick == null) open = false }
    Column(
        // Plain taps on the strip must not fall through to tap-to-focus.
        modifier.fillMaxWidth().testTag(CaptureTestTags.LOOK_STRIP).pointerInput(Unit) { detectTapGestures(onTap = {}) }
    ) {
        // The levels grow upward from the looks row, which stays where it is: sections above it, then subsections,
        // then the controls on top.
        if (open && quick != null) LookParamsBlock(
            source, overPreview = true, tagPrefix = "look_strip_", bottomUp = true,
            cellWidth = 68.dp, tabHeight = 28.dp, compact = true, modifier = Modifier.padding(horizontal = 6.dp)
        )
        Row(Modifier.fillMaxWidth().height(StripRowHeight), verticalAlignment = Alignment.CenterVertically) {
            LookChoicesRow(
                source, overPreview = true, tagPrefix = "look_strip_", height = StripRowHeight, modifier = Modifier.weight(1f),
                toTheRight = true, size = 11
            )
            if (quick != null) UndoRedoButtons(source, "look_strip_", StripRowHeight)
            StripButton(
                "look_strip_params", if (open) "Close look parameters" else "Look parameters", enabled = quick != null,
                onClick = { open = !open }
            ) { CaptureText(if (open) "PARAMS ⌄" else "PARAMS ›", if (quick != null) LabelColor else PreviewLabelMuted, size = 10, overPreview = true) }
        }
    }
}

/** A tap target of the strip: only its text shows. */
@Composable
private fun StripButton(
    id: String,
    description: String,
    enabled: Boolean = true,
    active: Boolean? = null,
    role: Role = Role.Button,
    onClick: () -> Unit,
    content: @Composable () -> Unit
) {
    CaptureButton(
        tag = CaptureTestTags.panelItem(id),
        description = description,
        enabled = enabled,
        active = active,
        role = role,
        modifier = Modifier.height(StripRowHeight),
        onClick = onClick
    ) {
        Row(Modifier.padding(horizontal = 10.dp), verticalAlignment = Alignment.CenterVertically) { content() }
    }
}
