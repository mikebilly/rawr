package com.rawr.camera.ui

import com.rawr.camera.i18n.tr

import android.content.Context
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.detectTapGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.architecture.CaptureDispatch
import com.rawr.camera.architecture.CycleOutputFormat
import com.rawr.camera.architecture.LockWhiteBalance
import com.rawr.camera.architecture.SetExposureCandidate
import com.rawr.camera.architecture.SetExposureMode
import com.rawr.camera.architecture.SetFocusMode
import com.rawr.camera.architecture.SetManualFocus
import com.rawr.camera.architecture.SetWhiteBalanceMode
import com.rawr.camera.model.CaptureOutputFormat
import com.rawr.camera.model.CaptureUiState
import com.rawr.camera.model.DiscreteExposureCapability
import com.rawr.camera.model.ExposureMode
import com.rawr.camera.model.ExposureParameter
import com.rawr.camera.model.FocusMode
import com.rawr.camera.model.RenderProfileQuickState
import com.rawr.camera.model.RenderProfileSelection
import com.rawr.camera.model.WhiteBalanceMode
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import org.json.JSONObject

/**
 * Rawr 17U fork: MEM, saved sets of photo settings (an idea of iG0Lka_ru (Telegram), Dec 8: like a camera's custom
 * modes). The MEM key (row above the picture, off until shown with EDIT's "+") opens a list of 5 places; each line
 * shows all it holds. A tap applies one to the lens in use, a long press on an empty one saves the settings in use, on a
 * used one opens Save here / Rename / Delete. BACK (also a long press on the MEM key; iG0Lka_ru, Dec 9) returns to
 * the settings in use before the first place was applied; RESET (Paulo, Dec 9) sets auto exposure at EV 0, auto white
 * balance and AF, leaving the look and the file as they are. A place holds the exposure mode with shutter, ISO and EV, the white
 * balance, the focus mode (with the MF position), the look and DNG/JPEG; never the lens. Photo only.
 */
internal object MemSlots {
    const val COUNT = 5
    const val NAME_MAX = 8
    private const val PREFS = "rawr_mem_slots"

    data class Slot(
        val name: String,
        val exposureMode: ExposureMode,
        val shutterId: String,
        val isoId: String,
        val evId: String,
        val shutterLabel: String,
        val isoLabel: String,
        val evLabel: String,
        val wbMode: WhiteBalanceMode,
        val wbTempK: Int,
        val wbTint: Int,
        val focusMode: FocusMode,
        val mfNormalized: Float,
        val lookKey: String,
        val lookLabel: String,
        val dng: Boolean,
        val jpeg: Boolean
    ) {
        fun toJson(): String = JSONObject().apply {
            put("name", name); put("exposureMode", exposureMode.name)
            put("shutterId", shutterId); put("isoId", isoId); put("evId", evId)
            put("shutterLabel", shutterLabel); put("isoLabel", isoLabel); put("evLabel", evLabel)
            put("wbMode", wbMode.name); put("wbTempK", wbTempK); put("wbTint", wbTint)
            put("focusMode", focusMode.name); put("mf", mfNormalized.toDouble())
            put("lookKey", lookKey); put("lookLabel", lookLabel); put("dng", dng); put("jpeg", jpeg)
        }.toString()

        /** The first line: exposure and white balance. */
        val exposureLine: String get() {
            val parts = mutableListOf<String>()
            when (exposureMode) {
                ExposureMode.Manual -> { parts += shutterLabel; parts += "ISO $isoLabel" }
                ExposureMode.ShutterPriority -> { parts += "S $shutterLabel"; parts += "EV $evLabel" }
                ExposureMode.IsoPriority -> { parts += "I ISO $isoLabel"; parts += "EV $evLabel" }
                ExposureMode.Auto -> { parts += "AUTO"; parts += "EV $evLabel" }
            }
            parts += if (wbMode == WhiteBalanceMode.ManualTempTint) "${wbTempK}K" + (if (wbTint != 0) " ${if (wbTint > 0) "+" else ""}$wbTint" else "")
                else if (wbMode == WhiteBalanceMode.Auto) "AWB" else wbMode.shortLabel
            return parts.joinToString(" · ")
        }

        /** The second line: focus, look and file. */
        val restLine: String get() = listOf(
            when (focusMode) { FocusMode.Mf -> "MF"; FocusMode.AfLock -> "AF-L"; FocusMode.Af -> "AF" },
            lookLabel.uppercase(),
            if (dng && jpeg) "DNG+J" else if (dng) "DNG" else "JPEG"
        ).joinToString(" · ")

        companion object {
            fun fromJson(text: String): Slot? = runCatching {
                val o = JSONObject(text)
                Slot(
                    o.optString("name"), ExposureMode.valueOf(o.getString("exposureMode")),
                    o.getString("shutterId"), o.getString("isoId"), o.getString("evId"),
                    o.optString("shutterLabel"), o.optString("isoLabel"), o.optString("evLabel"),
                    WhiteBalanceMode.valueOf(o.getString("wbMode")), o.getInt("wbTempK"), o.getInt("wbTint"),
                    FocusMode.valueOf(o.getString("focusMode")), o.getDouble("mf").toFloat(),
                    o.getString("lookKey"), o.optString("lookLabel"), o.getBoolean("dng"), o.getBoolean("jpeg")
                )
            }.getOrNull()
        }
    }

    var slots by mutableStateOf<List<Slot?>>(List(COUNT) { null })
        private set
    var open by mutableStateOf(false)
    /** The looks as the capture screen last had them (CaptureLayout), for the MEM key's value. */
    var profiles by mutableStateOf(RenderProfileQuickState())
    /** How the capture screen picks a look (CaptureLayout), for BACK from the MEM key. */
    var selectProfile: (RenderProfileSelection) -> Unit = {}
    /** The settings in use before the first place was applied, for BACK. */
    var before by mutableStateOf<Slot?>(null)
        private set
    private var loaded = false

    fun load(context: Context) {
        if (loaded) return
        loaded = true
        val p = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        slots = List(COUNT) { i -> p.getString("slot_$i", null)?.let(Slot::fromJson) }
        before = p.getString("before", null)?.let(Slot::fromJson)
    }

    private fun storeBefore(context: Context, slot: Slot?) {
        before = slot
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().apply {
            if (slot == null) remove("before") else putString("before", slot.toJson())
        }.apply()
    }

    /** Called before a place is applied: keeps what is in use, once, until BACK or RESET. */
    fun rememberBefore(context: Context, state: CaptureUiState, profiles: RenderProfileQuickState) {
        if (before == null) storeBefore(context, capture(state, profiles, ""))
    }

    fun back(context: Context, state: CaptureUiState, dispatch: CaptureDispatch, profiles: RenderProfileQuickState,
             onSelectProfile: (RenderProfileSelection) -> Unit): Slot? {
        val slot = before ?: return null
        apply(slot, state, dispatch, profiles, onSelectProfile)
        storeBefore(context, null)
        return slot
    }

    fun reset(context: Context, state: CaptureUiState, dispatch: CaptureDispatch) {
        if (state.exposureControl.mode != ExposureMode.Auto) dispatch(SetExposureMode(ExposureMode.Auto))
        nearest(state.capabilities.ev, "ev:0", false)?.let { dispatch(SetExposureCandidate(ExposureParameter.Ev, it)) }
        if (state.whiteBalanceMode != WhiteBalanceMode.Auto) dispatch(SetWhiteBalanceMode(WhiteBalanceMode.Auto))
        if (state.focus.mode != FocusMode.Af) dispatch(SetFocusMode(FocusMode.Af))
        storeBefore(context, null)
    }

    private fun store(context: Context, i: Int, slot: Slot?) {
        slots = slots.toMutableList().also { it[i] = slot }
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().apply {
            if (slot == null) remove("slot_$i") else putString("slot_$i", slot.toJson())
        }.apply()
    }

    fun toggle() {
        open = !open
        if (open) { DockTray.close(); SliderBar.close(); DockLayout.claim("mem") }
    }

    fun capture(state: CaptureUiState, profiles: RenderProfileQuickState, name: String): Slot {
        val c = state.exposureControl
        val caps = state.capabilities
        val format = CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled)
        return Slot(
            name = name,
            exposureMode = c.mode,
            shutterId = c.requestedShutterId, isoId = c.requestedIsoId, evId = c.requestedEvId,
            shutterLabel = caps.shutter.candidate(c.requestedShutterId)?.displayLabel ?: "—",
            isoLabel = caps.iso.candidate(c.requestedIsoId)?.displayLabel ?: "—",
            evLabel = caps.ev.candidate(c.requestedEvId)?.displayLabel ?: "0",
            wbMode = state.whiteBalanceMode, wbTempK = state.whiteBalanceTemperatureK, wbTint = state.whiteBalanceTint,
            focusMode = state.focus.mode, mfNormalized = state.focus.mfNormalized,
            lookKey = profiles.selectedId.key,
            lookLabel = profiles.options.firstOrNull { it.id == profiles.selectedId }?.label ?: LookSheetState.label,
            dng = format.dng, jpeg = format.jpeg
        )
    }

    fun save(context: Context, i: Int, state: CaptureUiState, profiles: RenderProfileQuickState) =
        store(context, i, capture(state, profiles, slots[i]?.name.orEmpty()))

    fun rename(context: Context, i: Int, name: String) {
        val slot = slots[i] ?: return
        store(context, i, slot.copy(name = name.trim().take(NAME_MAX)))
    }

    fun delete(context: Context, i: Int) = store(context, i, null)

    /** The place whose settings are the ones in use now (shown on the MEM key), if any. */
    fun matching(state: CaptureUiState, profiles: RenderProfileQuickState): Int? {
        val now = capture(state, profiles, "")
        return slots.indexOfFirst { s ->
            s != null && s.exposureMode == now.exposureMode &&
                (s.exposureMode == ExposureMode.Auto || s.exposureMode == ExposureMode.IsoPriority || s.shutterLabel == now.shutterLabel) &&
                (s.exposureMode == ExposureMode.Auto || s.exposureMode == ExposureMode.ShutterPriority || s.isoLabel == now.isoLabel) &&
                (s.exposureMode == ExposureMode.Manual || s.evLabel == now.evLabel) &&
                s.wbMode == now.wbMode && (s.wbMode != WhiteBalanceMode.ManualTempTint || (s.wbTempK == now.wbTempK && s.wbTint == now.wbTint)) &&
                s.focusMode == now.focusMode && s.lookKey == now.lookKey && s.dng == now.dng && s.jpeg == now.jpeg
        }.takeIf { it >= 0 }
    }

    fun keyValue(state: CaptureUiState): String = keyValue(state, profiles)

    fun keyValue(state: CaptureUiState, profiles: RenderProfileQuickState): String =
        matching(state, profiles)?.let { i -> slots[i]?.name?.takeIf { it.isNotBlank() }?.uppercase() ?: "${i + 1}" } ?: "—"

    /** The id of the candidate nearest to [id] on this lens ("iso:200", "ss:8000000", "ev:-3"). */
    private fun nearest(cap: DiscreteExposureCapability, id: String, log: Boolean): String? {
        if (cap.candidate(id) != null) return id
        val prefix = id.substringBefore(':', "")
        val want = id.substringAfter(':', "").toDoubleOrNull() ?: return null
        return cap.candidates.filter { it.id.substringBefore(':', "") == prefix }
            .mapNotNull { c -> c.id.substringAfter(':', "").toDoubleOrNull()?.let { c.id to it } }
            .minByOrNull { (_, v) -> if (log && v > 0 && want > 0) kotlin.math.abs(kotlin.math.ln(v / want)) else kotlin.math.abs(v - want) }
            ?.first
    }

    private fun applyExposure(slot: Slot, state: CaptureUiState, dispatch: CaptureDispatch) {
        val caps = state.capabilities
        val m = slot.exposureMode
        if (m == ExposureMode.Manual || m == ExposureMode.ShutterPriority)
            nearest(caps.shutter, slot.shutterId, true)?.let { dispatch(SetExposureCandidate(ExposureParameter.Shutter, it)) }
        if (m == ExposureMode.Manual || m == ExposureMode.IsoPriority)
            nearest(caps.iso, slot.isoId, true)?.let { dispatch(SetExposureCandidate(ExposureParameter.Iso, it)) }
        if (m != ExposureMode.Manual)
            nearest(caps.ev, slot.evId, false)?.let { dispatch(SetExposureCandidate(ExposureParameter.Ev, it)) }
    }

    fun apply(
        slot: Slot,
        state: CaptureUiState,
        dispatch: CaptureDispatch,
        profiles: RenderProfileQuickState,
        onSelectProfile: (RenderProfileSelection) -> Unit
    ) {
        if (state.exposureControl.mode != slot.exposureMode) dispatch(SetExposureMode(slot.exposureMode))
        applyExposure(slot, state, dispatch)
        if (slot.wbMode == WhiteBalanceMode.ManualTempTint) dispatch(LockWhiteBalance(slot.wbTempK, slot.wbTint))
        else if (state.whiteBalanceMode != slot.wbMode) dispatch(SetWhiteBalanceMode(slot.wbMode))
        if (state.focus.mode != slot.focusMode) dispatch(SetFocusMode(slot.focusMode))
        if (slot.focusMode == FocusMode.Mf) dispatch(SetManualFocus(slot.mfNormalized))
        if (slot.lookKey != profiles.selectedId.key)
            profiles.options.firstOrNull { it.id.key == slot.lookKey }?.let { onSelectProfile(it.id) }
        if (!state.capabilities.dngOnly) {
            val formats = CaptureOutputFormat.entries
            val from = formats.indexOf(CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled))
            val to = formats.indexOfFirst { it.dng == slot.dng && it.jpeg == slot.jpeg }
            if (from >= 0 && to >= 0) repeat((to - from).mod(formats.size)) { dispatch(CycleOutputFormat) }
        }
    }

    /** Applied again a moment later: a new exposure mode is taken by the camera on its next frame, and may seed values. */
    fun reapplyExposure(slot: Slot, state: CaptureUiState, dispatch: CaptureDispatch) = applyExposure(slot, state, dispatch)
}

@Composable
internal fun MemTrayView(
    state: CaptureUiState,
    dispatch: CaptureDispatch,
    profiles: RenderProfileQuickState,
    onSelectProfile: (RenderProfileSelection) -> Unit,
    modifier: Modifier = Modifier
) {
    if (!MemSlots.open) return
    val context = LocalContext.current
    val haptics = LocalCaptureHaptics.current
    val help = LocalControlHelp.current
    val scope = rememberCoroutineScope()
    remember { MemSlots.load(context) }
    var touched by remember { mutableIntStateOf(0) }
    var menuFor by remember { mutableStateOf<Int?>(null) }
    var renameFor by remember { mutableStateOf<Int?>(null) }
    val latest = androidx.compose.runtime.rememberUpdatedState(state)
    LaunchedEffect(touched, menuFor, renameFor) {
        if (menuFor != null || renameFor != null) return@LaunchedEffect
        delay(8_000)
        MemSlots.open = false
    }
    val focus = DockLayout.focus
    LaunchedEffect(focus) { if (focus != "mem" && focus.isNotEmpty()) MemSlots.open = false }
    LaunchedEffect(state.captureMode) { if (state.captureMode != com.rawr.camera.model.CaptureMode.Photo) MemSlots.open = false }
    val inUse = MemSlots.matching(state, profiles)

    fun summary(slot: MemSlots.Slot) = (if (slot.name.isNotBlank()) slot.name + ": " else "") +
        slot.exposureLine + " · " + slot.restLine

    Column(
        modifier
            .fillMaxWidth()
            .padding(horizontal = 6.dp, vertical = 4.dp)
            .background(Color(0xF00E0E10), RoundedCornerShape(14.dp))
            .pointerInput(Unit) { detectTapGestures(onTap = {}) }
            .testTag("mem_tray")
            .padding(6.dp)
    ) {
        Row(Modifier.fillMaxWidth().padding(start = 6.dp, end = 6.dp, bottom = 4.dp), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(tr("MEM"), color = DockLayout.Label, fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                fontSize = 8.5.sp, letterSpacing = .8.sp, maxLines = 1)
            Text(tr("TAP APPLIES · HOLD SAVES"), color = DockLayout.Label, fontFamily = CaptureMono, fontSize = 8.sp,
                letterSpacing = .5.sp, maxLines = 1)
        }
        Row(Modifier.fillMaxWidth().padding(bottom = 4.dp), horizontalArrangement = Arrangement.spacedBy(6.dp)) {
            MemSlots.before?.let { b ->
                MemAction("↩ BACK", b.exposureLine, "mem_back", Modifier.weight(1f)) {
                    haptics.selection()
                    MemSlots.back(context, latest.value, dispatch, profiles, onSelectProfile)?.let { s ->
                        scope.launch { delay(500); MemSlots.reapplyExposure(s, latest.value, dispatch) }
                    }
                    help?.show("MEM: back to the settings before")
                    MemSlots.open = false
                }
            }
            MemAction("⟲ RESET", "AUTO · EV 0 · AWB · AF", "mem_reset", Modifier.weight(1f)) {
                haptics.selection()
                MemSlots.reset(context, latest.value, dispatch)
                help?.show("MEM: auto exposure, EV 0, auto white balance, AF")
                MemSlots.open = false
            }
        }
        MemSlots.slots.forEachIndexed { i, slot ->
            val current = inUse == i
            Box(Modifier.fillMaxWidth().height(1.dp).background(Color.White.copy(alpha = .06f)))
            Row(
                Modifier.fillMaxWidth().height(44.dp)
                    .testTag("mem_slot_$i")
                    .captureCombinedClickable(
                        shape = RoundedCornerShape(8.dp),
                        onLongClickLabel = "Save or edit MEM ${i + 1}",
                        onLongClick = {
                            haptics.longPress()
                            touched++
                            if (slot == null) {
                                MemSlots.save(context, i, latest.value, profiles)
                                MemSlots.slots[i]?.let { help?.show("MEM ${i + 1} saved: " + summary(it)) }
                            } else menuFor = i
                        }
                    ) {
                        touched++
                        if (slot == null) {
                            help?.show("MEM ${i + 1} is empty: hold to save the settings in use.")
                            return@captureCombinedClickable
                        }
                        haptics.selection()
                        if (inUse == null) MemSlots.rememberBefore(context, latest.value, profiles)
                        MemSlots.apply(slot, latest.value, dispatch, profiles, onSelectProfile)
                        scope.launch { delay(500); MemSlots.reapplyExposure(slot, latest.value, dispatch) }
                        help?.show("MEM ${i + 1}: " + summary(slot))
                        MemSlots.open = false
                    }
                    .padding(horizontal = 8.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                val numberColor = if (current) DockLayout.AccentText else DockLayout.Idle
                Text(tr((i + 1).toString() + (slot?.name?.takeIf { it.isNotBlank() }?.let { " $it" } ?: "")),
                    color = numberColor, fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold, fontSize = 13.sp,
                    maxLines = 1, softWrap = false, modifier = Modifier.width(if (slot?.name.isNullOrBlank()) 22.dp else 92.dp))
                Spacer(Modifier.width(8.dp))
                Column(Modifier.weight(1f)) {
                    if (slot == null) {
                        Text(tr("EMPTY"), color = Color(0xFF666666), fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold,
                            fontSize = 11.sp, maxLines = 1)
                        Text(tr("HOLD TO SAVE"), color = DockLayout.Label, fontFamily = CaptureMono, fontSize = 9.sp, maxLines = 1)
                    } else {
                        Text(tr(slot.exposureLine), color = if (current) DockLayout.AccentText else DockLayout.Idle,
                            fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold, fontSize = 11.sp, maxLines = 1,
                            overflow = TextOverflow.Ellipsis)
                        Text(tr(slot.restLine), color = DockLayout.Label, fontFamily = CaptureMono, fontSize = 9.sp, maxLines = 1,
                            overflow = TextOverflow.Ellipsis)
                    }
                }
            }
        }
    }

    menuFor?.let { i ->
        AlertDialog(
            onDismissRequest = { menuFor = null },
            title = { Text(tr("MEM ${i + 1}" + (MemSlots.slots[i]?.name?.takeIf { it.isNotBlank() }?.let { " $it" } ?: ""))) },
            text = {
                Column {
                    TextButton(onClick = {
                        MemSlots.save(context, i, latest.value, profiles)
                        MemSlots.slots[i]?.let { help?.show("MEM ${i + 1} saved: " + summary(it)) }
                        menuFor = null
                    }) { Text(tr("Save here")) }
                    TextButton(onClick = { renameFor = i; menuFor = null }) { Text(tr("Rename")) }
                    TextButton(onClick = { MemSlots.delete(context, i); menuFor = null }) {
                        Text(tr("Delete"), color = Color(0xFFFF7A5C))
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { menuFor = null }) { Text(tr("Cancel")) } }
        )
    }

    renameFor?.let { i ->
        var text by remember(i) { mutableStateOf(MemSlots.slots[i]?.name.orEmpty()) }
        AlertDialog(
            onDismissRequest = { renameFor = null },
            title = { Text(tr("Name MEM ${i + 1}")) },
            text = {
                OutlinedTextField(
                    value = text,
                    onValueChange = { text = it.take(MemSlots.NAME_MAX) },
                    singleLine = true,
                    placeholder = { Text(tr("Up to ${MemSlots.NAME_MAX} letters")) },
                    keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.Characters),
                    modifier = Modifier.testTag("mem_rename_field")
                )
            },
            confirmButton = { TextButton(onClick = { MemSlots.rename(context, i, text); renameFor = null }) { Text(tr("Save")) } },
            dismissButton = { TextButton(onClick = { renameFor = null }) { Text(tr("Cancel")) } }
        )
    }
}

@Composable
private fun MemAction(title: String, detail: String, tag: String, modifier: Modifier, onClick: () -> Unit) {
    Column(
        modifier
            .background(Color(0xFF1D1D20), RoundedCornerShape(8.dp))
            .testTag(tag)
            .captureCombinedClickable(shape = RoundedCornerShape(8.dp), onClick = onClick)
            .padding(horizontal = 8.dp, vertical = 6.dp)
    ) {
        Text(tr(title), color = DockLayout.Idle, fontFamily = CaptureMono, fontWeight = FontWeight.SemiBold, fontSize = 11.sp,
            maxLines = 1)
        Text(tr(detail), color = DockLayout.Label, fontFamily = CaptureMono, fontSize = 9.sp, maxLines = 1,
            overflow = TextOverflow.Ellipsis)
    }
}
