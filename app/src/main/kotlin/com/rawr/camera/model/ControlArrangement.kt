package com.rawr.camera.model

import org.json.JSONArray
import org.json.JSONObject

/**
 * A control the user can place in a [ControlSlot]. Each element is one button: what it shows and what tap,
 * hold and double tap do is defined once, wherever it sits. [photo] and [video] say in which capture modes
 * the element is offered.
 */
enum class CaptureElement(val id: String, val label: String, val photo: Boolean = true, val video: Boolean = true) {
    ExposureMode("exposure_mode", "Exposure mode"),
    ViewfinderStrip("viewfinder_strip", "Viewfinder controls"),
    WhiteBalance("white_balance", "White balance"),
    Focus("focus", "Focus"),
    Multiframe("multiframe", "Multiframe", video = false),
    FilmSim("film_sim", "Film simulation", video = false),
    VideoResolution("video_resolution", "Video resolution", photo = false),
    VideoFps("video_fps", "Frame rate", photo = false),
    AeMode("ae_mode", "Auto exposure"),
    Metering("metering", "Metering"),
    Highlights("highlights", "Highlights"),
    DynamicRange("dynamic_range", "Dynamic range"),
    Sharpening("sharpening", "Capture sharpening", video = false),
    DcpProfile("dcp_profile", "DCP profile", video = false),
    Grid("grid", "Grid"),
    LevelMeter("level_meter", "Level"),
    Monitoring("monitoring", "Monitoring"),
    Minimal("minimal", "Minimal controls"),
    QuickControls("quick_controls", "Top drawer"),
    Look("look", "Bottom drawer");

    fun availableIn(mode: CaptureMode): Boolean = if (mode == CaptureMode.Photo) photo else video

    companion object {
        fun fromId(id: String): CaptureElement? = entries.firstOrNull { it.id == id }
        fun availableIn(mode: CaptureMode): List<CaptureElement> = entries.filter { it.availableIn(mode) }
    }
}

/**
 * The assignable places on the capture screen. The camera row flanks the lens rail; the shutter cluster holds up
 * to two buttons on each side of the shutter, top to bottom.
 */
enum class ControlSlot(val id: String, val label: String) {
    CameraRowStart("camera_row_start", "Left of the lenses"),
    CameraRowEnd("camera_row_end", "Right of the lenses"),
    ShutterLeftTop("shutter_left_top", "Shutter, upper left"),
    ShutterLeftBottom("shutter_left_bottom", "Shutter, lower left"),
    ShutterRightTop("shutter_right_top", "Shutter, upper right"),
    ShutterRightBottom("shutter_right_bottom", "Shutter, lower right");

    companion object {
        val ShutterCluster = listOf(ShutterLeftTop, ShutterLeftBottom, ShutterRightTop, ShutterRightBottom)
        fun fromId(id: String): ControlSlot? = entries.firstOrNull { it.id == id }
    }
}

/**
 * A page of the capture drawers. [Customize] is the editor for this arrangement: it is always the last page of the
 * top drawer and is not placed by the user, so it is left out of [movable].
 */
enum class DrawerPage(val id: String, val label: String) {
    Exposure("exposure", "Exposure"),
    Image("image", "Image"),
    Tools("tools", "Tools"),
    Look("look", "Look"),
    Customize("customize", "Customize");

    companion object {
        fun fromId(id: String): DrawerPage? = entries.firstOrNull { it.id == id }

        /** The pages the user can move between the drawers or turn off. */
        val movable: List<DrawerPage> = entries.filter { it != Customize }
    }
}

/**
 * The capture screen's accent: what active controls glow in, and everything else marked on, selected or changed.
 * [argb] is a packed 0xAARRGGBB colour.
 */
enum class GlowColor(val id: String, val label: String, val argb: Long) {
    Ember("ember", "Ember", 0xFFEA5A43),
    /** The deep pure red of a classic camera badge. */
    SignalRed("signal_red", "Signal red", 0xFFE3000F),
    Coral("coral", "Coral", 0xFFFF7F66),
    Orange("orange", "Orange", 0xFFFF8A1F),
    Amber("amber", "Amber", 0xFFF2A93B),
    Yellow("yellow", "Yellow", 0xFFF5D547),
    Lime("lime", "Lime", 0xFFB5D94A),
    Green("green", "Green", 0xFF3FBF6A),
    Mint("mint", "Mint", 0xFF4FD1A5),
    Teal("teal", "Teal", 0xFF2EC4C4),
    Sky("sky", "Sky", 0xFF55B4F0),
    Blue("blue", "Blue", 0xFF4A7BF7),
    Violet("violet", "Violet", 0xFFA98BF5),
    Magenta("magenta", "Magenta", 0xFFE255C9),
    Rose("rose", "Rose", 0xFFF07AA8),
    White("white", "White", 0xFFF2F2F2);

    companion object {
        fun fromId(id: String?): GlowColor? = entries.firstOrNull { it.id == id }
    }
}

/**
 * How an active control is lit: [Off] only colours it, [Soft] adds a diffuse bloom, [Neon] a bright, tight tube
 * with a near-white core and a wide halo.
 */
enum class GlowStyle(val id: String, val label: String) {
    Off("off", "Off"),
    Soft("soft", "Soft"),
    Neon("neon", "Neon");

    companion object {
        fun fromId(id: String?): GlowStyle? = entries.firstOrNull { it.id == id }
    }
}

/** The three rows of the tray, which can be ordered as the user likes. The footer (gallery, Photo/Video, chevrons) stays last. */
enum class TrayRow(val id: String, val label: String) {
    Lenses("lenses", "Lenses"),
    Controls("controls", "Shooting controls"),
    Shutter("shutter", "Shutter");

    companion object {
        fun fromId(id: String?): TrayRow? = entries.firstOrNull { it.id == id }
        val Default: List<TrayRow> = listOf(Lenses, Controls, Shutter)

        /** [ids] as an order, when it names every row exactly once. */
        fun order(ids: List<String>): List<TrayRow>? =
            ids.map(::fromId).takeIf { rows -> null !in rows && rows.toSet().size == entries.size }?.filterNotNull()
    }
}

/** How much air the shutter has beside it: the width between the ring and the buttons around it. */
enum class ShutterSpacing(val id: String, val label: String, val centerDp: Int) {
    Tight("tight", "Tight", 90),
    Normal("normal", "Normal", 104),
    Wide("wide", "Wide", 120);

    companion object {
        fun fromId(id: String?): ShutterSpacing? = entries.firstOrNull { it.id == id }
    }
}

/** Where the gallery thumbnail sits: in the footer, or bigger beside the shutter, at the left or right edge of its row. */
enum class GalleryPlace(val id: String, val label: String) {
    Footer("footer", "Footer"), ShutterLeft("left", "Left"), ShutterRight("right", "Right");

    companion object {
        fun fromId(id: String?): GalleryPlace? = entries.firstOrNull { it.id == id }
    }
}

/** What the exposure controls are, as the Customize page names the two switches [ControlArrangement.sliders] and [ControlArrangement.viewfinderControls]. */
enum class ExposureStyle(val id: String, val label: String) { Sliders("sliders", "Sliders"), Scrubbers("scrubbers", "Scrubbers"), Both("both", "Both"), Off("off", "Off") }

/** The two drawers: one pulled down from the top of the viewfinder, one swiped up over the shutter controls. */
enum class DrawerEdge { Top, Bottom }

/**
 * Which element sits in which slot, per capture mode, and which pages each drawer holds. An element sits in at
 * most one slot per mode, and a page in at most one drawer; empty slots and drawers are allowed.
 *
 * Also how the controls look: the [glow] colour (the capture screen's accent) and its [glowStyle], whether each lens's variants share
 * one rail button ([groupLenses]), whether the parameter row over the bottom of the viewfinder shows
 * ([viewfinderControls], the scrubbers), whether the ruler row shows ([sliders]), where the controls sit
 * ([controlsOnViewfinder]), whether the lens row lies there too ([lensesOnViewfinder]), the order of the tray's rows ([trayOrder]), and [minimal], which strips the
 * screen down to the viewfinder, lenses, shutter and thumbnail.
 */
data class ControlArrangement(
    val photo: Map<ControlSlot, CaptureElement> = DefaultPhoto,
    val video: Map<ControlSlot, CaptureElement> = DefaultVideo,
    val topDrawer: List<DrawerPage> = DefaultTopDrawer,
    val bottomDrawer: List<DrawerPage> = DefaultBottomDrawer,
    val glow: GlowColor = GlowColor.Ember,
    val glowStyle: GlowStyle = GlowStyle.Soft,
    val groupLenses: Boolean = true,
    val viewfinderControls: Boolean = false,
    /** The compact look strip (look name and PARAMS) as the topmost row over the viewfinder. */
    val lookStrip: Boolean = false,
    /** The height in dp the user dragged the bottom drawer to; 0 keeps its default. */
    val bottomDrawerHeight: Int = 0,
    val sliders: Boolean = true,
    val trayOrder: List<TrayRow> = TrayRow.Default,
    val controlsOnViewfinder: Boolean = false,
    val lensesOnViewfinder: Boolean = false,
    val shutterSpacing: ShutterSpacing = ShutterSpacing.Normal,
    val galleryPlace: GalleryPlace = GalleryPlace.Footer,
    /** The two arrows beside Photo/Video that open the drawers; the swipes work without them. */
    val drawerArrows: Boolean = true,
    /** The thin readout strip under the tray. */
    val monitorStrip: Boolean = true,
    val minimal: Boolean = false
) {
    val exposureStyle: ExposureStyle
        get() = when {
            sliders && viewfinderControls -> ExposureStyle.Both
            sliders -> ExposureStyle.Sliders
            viewfinderControls -> ExposureStyle.Scrubbers
            else -> ExposureStyle.Off
        }

    fun withExposureStyle(style: ExposureStyle) = copy(
        sliders = style == ExposureStyle.Sliders || style == ExposureStyle.Both,
        viewfinderControls = style == ExposureStyle.Scrubbers || style == ExposureStyle.Both
    )

    private val inTray get() = !controlsOnViewfinder

    /** The rows the tray shows, top to bottom: the shooting controls only when they sit in it, the lenses unless they float. */
    val visibleRows: List<TrayRow>
        get() = trayOrder.filter {
            when (it) {
                TrayRow.Controls -> slidersInTray || scrubbersInTray
                TrayRow.Lenses -> !lensesOnViewfinder
                TrayRow.Shutter -> true
            }
        }

    /** The rows that lie over the bottom of the viewfinder, in the order they keep in the tray. */
    val viewfinderRows: List<TrayRow>
        get() = trayOrder.filter {
            when (it) {
                TrayRow.Controls -> slidersOnViewfinder || scrubbersOnViewfinder
                TrayRow.Lenses -> lensesOnViewfinder
                TrayRow.Shutter -> false
            }
        }

    /** [row] one place up or down among the rows that show; a hidden row keeps its place in the order. */
    fun movedRow(row: TrayRow, up: Boolean): ControlArrangement {
        val shown = visibleRows
        val from = shown.indexOf(row)
        val to = if (up) from - 1 else from + 1
        if (from < 0 || to !in shown.indices) return this
        val order = trayOrder.toMutableList()
        java.util.Collections.swap(order, order.indexOf(shown[from]), order.indexOf(shown[to]))
        return copy(trayOrder = order)
    }

    /**
     * [row] floated over the viewfinder, or put back in the tray; the shutter always stays in the tray. Back in the tray
     * with an [index] it lands before the row now at that place among the rows that show (last when past them); without
     * one it keeps the place it had.
     */
    fun placedRow(row: TrayRow, onViewfinder: Boolean, index: Int? = null): ControlArrangement {
        val moved = when (row) {
            TrayRow.Lenses -> copy(lensesOnViewfinder = onViewfinder)
            TrayRow.Controls -> copy(controlsOnViewfinder = onViewfinder)
            TrayRow.Shutter -> return this
        }
        if (onViewfinder || index == null) return moved
        val others = moved.visibleRows.filter { it != row }
        val order = moved.trayOrder.filter { it != row }.toMutableList()
        val at = if (index >= others.size) order.indexOf(others.lastOrNull()) + 1 else order.indexOf(others[index])
        order.add(at.coerceIn(0, order.size), row)
        return moved.copy(trayOrder = order)
    }

    /** The ruler row sits in the tray. */
    val slidersInTray: Boolean get() = sliders && !minimal && inTray

    /** The rulers lie over the bottom of the viewfinder. */
    val slidersOnViewfinder: Boolean get() = sliders && !minimal && !inTray

    /** The scrubbers alone take the tray row. With the sliders also on they stay over the viewfinder. */
    val scrubbersInTray: Boolean get() = viewfinderControls && !sliders && !minimal && inTray

    /** The scrubbers lie over the bottom of the viewfinder. */
    val scrubbersOnViewfinder: Boolean get() = viewfinderControls && !minimal && !scrubbersInTray

    fun slots(mode: CaptureMode): Map<ControlSlot, CaptureElement> = if (mode == CaptureMode.Photo) photo else video

    fun element(mode: CaptureMode, slot: ControlSlot): CaptureElement? = slots(mode)[slot]

    /** The slot [element] sits in for [mode], if any. */
    fun slotOf(mode: CaptureMode, element: CaptureElement): ControlSlot? =
        slots(mode).entries.firstOrNull { it.value == element }?.key

    /**
     * Puts [element] in [slot] for [mode]; null empties the slot. An element already placed elsewhere swaps
     * places with whatever was in [slot], so nothing is lost by a move.
     */
    fun assign(mode: CaptureMode, slot: ControlSlot, element: CaptureElement?): ControlArrangement {
        if (element != null && !element.availableIn(mode)) return this
        val current = slots(mode).toMutableMap()
        val displaced = current[slot]
        val from = element?.let { slotOf(mode, it) }
        if (element == null) current.remove(slot) else current[slot] = element
        if (from != null && from != slot) {
            if (displaced != null) current[from] = displaced else current.remove(from)
        }
        return if (mode == CaptureMode.Photo) copy(photo = current) else copy(video = current)
    }

    /** The pages a drawer shows; the top drawer always ends with [DrawerPage.Customize]. */
    fun pages(edge: DrawerEdge): List<DrawerPage> =
        if (edge == DrawerEdge.Top) topDrawer + DrawerPage.Customize else bottomDrawer

    fun drawerOf(page: DrawerPage): DrawerEdge? = when (page) {
        DrawerPage.Customize -> DrawerEdge.Top
        in topDrawer -> DrawerEdge.Top
        in bottomDrawer -> DrawerEdge.Bottom
        else -> null
    }

    /** Moves [page] to the end of [edge]'s drawer; null takes it out of both drawers. */
    fun movePage(page: DrawerPage, edge: DrawerEdge?): ControlArrangement {
        if (page == DrawerPage.Customize) return this
        val top = topDrawer - page
        val bottom = bottomDrawer - page
        return when (edge) {
            DrawerEdge.Top -> copy(topDrawer = top + page, bottomDrawer = bottom)
            DrawerEdge.Bottom -> copy(topDrawer = top, bottomDrawer = bottom + page)
            null -> copy(topDrawer = top, bottomDrawer = bottom)
        }
    }

    fun encode(): String = JSONObject()
        .put("version", 1)
        .put("photo", encodeSlots(photo))
        .put("video", encodeSlots(video))
        .put("top", JSONArray(topDrawer.map { it.id }))
        .put("bottom", JSONArray(bottomDrawer.map { it.id }))
        .put("glow", glow.id)
        .put("glowStyle", glowStyle.id)
        .put("groupLenses", groupLenses)
        .put("viewfinderControls", viewfinderControls)
        .put("lookStrip", lookStrip)
        .put("bottomDrawerHeight", bottomDrawerHeight)
        .put("sliders", sliders)
        .put("trayOrder", JSONArray(trayOrder.map { it.id }))
        .put("controlsOnViewfinder", controlsOnViewfinder)
        .put("lensesOnViewfinder", lensesOnViewfinder)
        .put("shutterSpacing", shutterSpacing.id)
        .put("galleryPlace", galleryPlace.id)
        .put("drawerArrows", drawerArrows)
        .put("monitorStrip", monitorStrip)
        .put("minimal", minimal)
        .toString()

    companion object {
        val DefaultPhoto = mapOf(
            ControlSlot.CameraRowStart to CaptureElement.WhiteBalance,
            ControlSlot.CameraRowEnd to CaptureElement.Focus,
            ControlSlot.ShutterLeftTop to CaptureElement.ExposureMode,
            ControlSlot.ShutterLeftBottom to CaptureElement.ViewfinderStrip,
            ControlSlot.ShutterRightTop to CaptureElement.Multiframe,
            ControlSlot.ShutterRightBottom to CaptureElement.FilmSim
        )
        val DefaultVideo = mapOf(
            ControlSlot.CameraRowStart to CaptureElement.WhiteBalance,
            ControlSlot.CameraRowEnd to CaptureElement.Focus,
            ControlSlot.ShutterLeftTop to CaptureElement.ExposureMode,
            ControlSlot.ShutterLeftBottom to CaptureElement.ViewfinderStrip,
            ControlSlot.ShutterRightTop to CaptureElement.VideoResolution,
            ControlSlot.ShutterRightBottom to CaptureElement.VideoFps
        )
        val DefaultTopDrawer = listOf(DrawerPage.Exposure, DrawerPage.Image, DrawerPage.Tools)
        val DefaultBottomDrawer = listOf(DrawerPage.Look)
        val Default = ControlArrangement()

        /** Unknown ids and elements not offered in a mode are dropped; anything unreadable gives the default. */
        fun decode(json: String?): ControlArrangement {
            if (json.isNullOrBlank()) return Default
            return runCatching {
                val root = JSONObject(json)
                val photo = decodeSlots(root.optJSONObject("photo"), CaptureMode.Photo)
                val video = decodeSlots(root.optJSONObject("video"), CaptureMode.Video)
                val top = decodePages(root.optJSONArray("top")) ?: DefaultTopDrawer
                val bottom = (decodePages(root.optJSONArray("bottom")) ?: DefaultBottomDrawer).filterNot { it in top }
                // Earlier saves named one place for the controls; scrubbers alone once only existed over the viewfinder.
                val legacyPosition = root.optString("controlsPosition").ifEmpty {
                    when {
                        root.optBoolean("slidersAboveLenses", false) -> "above"
                        !root.optBoolean("sliders", true) && root.optBoolean("viewfinderControls", false) -> "viewfinder"
                        else -> "below"
                    }
                }
                ControlArrangement(
                    photo, video, top, bottom,
                    glow = GlowColor.fromId(root.optString("glow")) ?: GlowColor.Ember,
                    glowStyle = GlowStyle.fromId(root.optString("glowStyle")) ?: GlowStyle.Soft,
                    groupLenses = root.optBoolean("groupLenses", true),
                    viewfinderControls = root.optBoolean("viewfinderControls", false),
                    lookStrip = root.optBoolean("lookStrip", false),
                    bottomDrawerHeight = root.optInt("bottomDrawerHeight", 0).coerceIn(0, 900),
                    sliders = root.optBoolean("sliders", true),
                    trayOrder = decodeTrayOrder(root.optJSONArray("trayOrder"))
                        // Earlier saves: the controls row sat above the lenses, or below them.
                        ?: if (legacyPosition == "above") listOf(TrayRow.Controls, TrayRow.Lenses, TrayRow.Shutter) else TrayRow.Default,
                    controlsOnViewfinder = if (root.has("controlsOnViewfinder")) root.optBoolean("controlsOnViewfinder") else legacyPosition == "viewfinder",
                    lensesOnViewfinder = root.optBoolean("lensesOnViewfinder", false),
                    shutterSpacing = ShutterSpacing.fromId(root.optString("shutterSpacing")) ?: ShutterSpacing.Normal,
                    galleryPlace = GalleryPlace.fromId(root.optString("galleryPlace")) ?: GalleryPlace.Footer,
                    drawerArrows = root.optBoolean("drawerArrows", true),
                    monitorStrip = root.optBoolean("monitorStrip", true),
                    minimal = root.optBoolean("minimal", false)
                )
            }.getOrDefault(Default)
        }

        private fun decodeTrayOrder(array: JSONArray?): List<TrayRow>? =
            array?.let { TrayRow.order((0 until it.length()).map { i -> it.optString(i) }) }

        private fun encodeSlots(slots: Map<ControlSlot, CaptureElement>) = JSONObject().apply {
            slots.forEach { (slot, element) -> put(slot.id, element.id) }
        }

        private fun decodeSlots(json: JSONObject?, mode: CaptureMode): Map<ControlSlot, CaptureElement> {
            if (json == null) return if (mode == CaptureMode.Photo) DefaultPhoto else DefaultVideo
            val result = linkedMapOf<ControlSlot, CaptureElement>()
            json.keys().forEach { key ->
                val slot = ControlSlot.fromId(key) ?: return@forEach
                val element = CaptureElement.fromId(json.optString(key)) ?: return@forEach
                if (element.availableIn(mode) && element !in result.values) result[slot] = element
            }
            return result
        }

        private fun decodePages(json: JSONArray?): List<DrawerPage>? {
            if (json == null) return null
            return (0 until json.length()).mapNotNull { DrawerPage.fromId(json.optString(it)) }.filter { it != DrawerPage.Customize }.distinct()
        }
    }
}
