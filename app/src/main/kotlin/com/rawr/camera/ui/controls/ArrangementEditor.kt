package com.rawr.camera.ui.controls

import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.clearAndSetSemantics
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.selected
import androidx.compose.ui.unit.dp
import com.rawr.camera.model.CaptureElement
import com.rawr.camera.model.ControlSlot
import com.rawr.camera.ui.CaptureColors
import com.rawr.camera.ui.CaptureTestTags
import com.rawr.camera.ui.CaptureText
import com.rawr.camera.ui.LocalCaptureHaptics
import com.rawr.camera.ui.MutedLabelColor
import com.rawr.camera.ui.TileShape

/**
 * A slot while rearranging: its element drawn as usual but inert, framed so empty slots show too. A tap picks
 * the slot for the editor panel.
 */
@Composable
internal fun EditableSlot(
    slot: ControlSlot,
    element: CaptureElement?,
    context: ElementContext,
    selected: Boolean,
    modifier: Modifier,
    onClick: () -> Unit
) {
    val haptics = LocalCaptureHaptics.current
    val frame = if (selected) CaptureColors.Accent else Color.White.copy(alpha = .28f)
    Box(
        modifier.padding(2.dp).clip(TileShape)
            .background(if (selected) CaptureColors.Accent.copy(alpha = .14f) else Color.White.copy(alpha = .05f), TileShape)
            .border(1.dp, frame, TileShape),
        contentAlignment = Alignment.Center
    ) {
        if (element != null) ElementButton(element, context, Modifier.matchParentSize())
        else CaptureText("+", MutedLabelColor, size = 16)
        // On top of the element, so its own tap and hold never fire while rearranging.
        Box(
            Modifier.matchParentSize().testTag(CaptureTestTags.editSlot(slot))
                .pointerInput(slot) { detectTapGestures { haptics.selection(); onClick() } }
                .clearAndSetSemantics {
                    contentDescription = "${slot.label}: ${element?.label ?: "empty"}"
                    role = Role.Button
                    this.selected = selected
                    onClick { onClick(); true }
                }
        )
    }
}
