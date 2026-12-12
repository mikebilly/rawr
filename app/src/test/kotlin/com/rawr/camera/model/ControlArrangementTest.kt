package com.rawr.camera.model

import org.junit.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull
import kotlin.test.assertSame

class ControlArrangementTest {
    private val photo = CaptureMode.Photo
    private val video = CaptureMode.Video

    @Test fun defaultsKeepTodaysButtons() {
        val a = ControlArrangement.Default
        assertEquals(CaptureElement.ExposureMode, a.element(photo, ControlSlot.ShutterLeftTop))
        assertEquals(CaptureElement.FilmSim, a.element(photo, ControlSlot.ShutterRightBottom))
        assertEquals(CaptureElement.VideoFps, a.element(video, ControlSlot.ShutterRightBottom))
        assertEquals(CaptureElement.WhiteBalance, a.element(video, ControlSlot.CameraRowStart))
        assertEquals(listOf(DrawerPage.Exposure, DrawerPage.Image, DrawerPage.Tools), a.topDrawer)
        assertEquals(listOf(DrawerPage.Look), a.bottomDrawer)
    }

    @Test fun placingAnElementThatSitsElsewhereSwapsTheTwoSlots() {
        val a = ControlArrangement.Default.assign(photo, ControlSlot.ShutterLeftTop, CaptureElement.FilmSim)
        assertEquals(CaptureElement.FilmSim, a.element(photo, ControlSlot.ShutterLeftTop))
        assertEquals(CaptureElement.ExposureMode, a.element(photo, ControlSlot.ShutterRightBottom))
        // Video is a separate arrangement.
        assertEquals(ControlArrangement.DefaultVideo, a.video)
    }

    @Test fun placingIntoAnEmptySlotMovesTheElement() {
        val emptied = ControlArrangement.Default.assign(photo, ControlSlot.ShutterRightTop, null)
        assertNull(emptied.element(photo, ControlSlot.ShutterRightTop))
        val moved = emptied.assign(photo, ControlSlot.ShutterRightTop, CaptureElement.Focus)
        assertEquals(CaptureElement.Focus, moved.element(photo, ControlSlot.ShutterRightTop))
        assertNull(moved.element(photo, ControlSlot.CameraRowEnd))
    }

    @Test fun elementsOutsideTheirModeAreRefused() {
        val a = ControlArrangement.Default
        assertSame(a, a.assign(photo, ControlSlot.ShutterLeftTop, CaptureElement.VideoFps))
        assertSame(a, a.assign(video, ControlSlot.ShutterLeftTop, CaptureElement.Multiframe))
    }

    @Test fun pagesMoveBetweenDrawersAndCanBeHidden() {
        val a = ControlArrangement.Default.movePage(DrawerPage.Tools, DrawerEdge.Bottom)
        assertEquals(listOf(DrawerPage.Exposure, DrawerPage.Image), a.topDrawer)
        assertEquals(listOf(DrawerPage.Look, DrawerPage.Tools), a.bottomDrawer)
        assertEquals(DrawerEdge.Bottom, a.drawerOf(DrawerPage.Tools))
        val hidden = a.movePage(DrawerPage.Look, null)
        assertEquals(listOf(DrawerPage.Tools), hidden.bottomDrawer)
        assertNull(hidden.drawerOf(DrawerPage.Look))
    }

    @Test fun encodeDecodeRoundTripsIncludingEmptySlotsAndDrawers() {
        val a = ControlArrangement.Default
            .assign(photo, ControlSlot.ShutterLeftBottom, null)
            .assign(video, ControlSlot.CameraRowEnd, CaptureElement.Grid)
            .movePage(DrawerPage.Look, null)
        assertEquals(a, ControlArrangement.decode(a.encode()))
        assertEquals(emptyList(), ControlArrangement.decode(a.encode()).bottomDrawer)
    }

    @Test fun theLookStripIsOffByDefaultAndSurvivesEncoding() {
        assertEquals(false, ControlArrangement.Default.lookStrip)
        val on = ControlArrangement.Default.copy(lookStrip = true)
        assertEquals(true, ControlArrangement.decode(on.encode()).lookStrip)
        // Saves from before the strip have no key.
        assertEquals(false, ControlArrangement.decode("""{"top":["tools"],"bottom":[]}""").lookStrip)
    }

    @Test fun theBottomDrawerHeightSurvivesEncodingAndDefaultsToNone() {
        assertEquals(0, ControlArrangement.Default.bottomDrawerHeight)
        assertEquals(380, ControlArrangement.decode(ControlArrangement.Default.copy(bottomDrawerHeight = 380).encode()).bottomDrawerHeight)
        assertEquals(0, ControlArrangement.decode("""{"top":["tools"],"bottom":[]}""").bottomDrawerHeight)
    }

    @Test fun decodeDropsUnknownAndMisplacedEntries() {
        val json = """{"photo":{"shutter_left_top":"video_fps","shutter_left_bottom":"nope","camera_row_end":"grid",
            "camera_row_start":"grid","bogus_slot":"focus"},"top":["tools","tools","x"],"bottom":["tools","look"]}"""
        val a = ControlArrangement.decode(json)
        assertEquals(1, a.photo.values.count { it == CaptureElement.Grid })
        assertNull(a.element(photo, ControlSlot.ShutterLeftTop))
        assertEquals(ControlArrangement.DefaultVideo, a.video)
        assertEquals(listOf(DrawerPage.Tools), a.topDrawer)
        assertEquals(listOf(DrawerPage.Look), a.bottomDrawer)
        assertEquals(ControlArrangement.Default, ControlArrangement.decode("not json"))
        assertEquals(ControlArrangement.Default, ControlArrangement.decode(null))
    }

    @Test fun theTopDrawerAlwaysEndsWithTheCustomizePageWhichCannotBeMoved() {
        val a = ControlArrangement.Default
        assertEquals(listOf(DrawerPage.Exposure, DrawerPage.Image, DrawerPage.Tools, DrawerPage.Customize), a.pages(DrawerEdge.Top))
        assertEquals(listOf(DrawerPage.Look), a.pages(DrawerEdge.Bottom))
        assertEquals(DrawerEdge.Top, a.drawerOf(DrawerPage.Customize))
        assertEquals(a, a.movePage(DrawerPage.Customize, DrawerEdge.Bottom))
        assertEquals(a, a.movePage(DrawerPage.Customize, null))
        // Even with every other page moved away it is still there, and a save naming it is read without it.
        val bare = a.movePage(DrawerPage.Exposure, null).movePage(DrawerPage.Image, null).movePage(DrawerPage.Tools, null)
        assertEquals(listOf(DrawerPage.Customize), bare.pages(DrawerEdge.Top))
        assertEquals(listOf(DrawerPage.Tools), ControlArrangement.decode("""{"top":["tools","customize"],"bottom":[]}""").topDrawer)
        assertEquals(false, DrawerPage.Customize in DrawerPage.movable)
    }

    @Test fun screenOptionsRoundTripAndOldSavesGetTheDefaults() {
        val a = ControlArrangement.Default.copy(glow = GlowColor.Sky, glowStyle = GlowStyle.Neon, groupLenses = false, viewfinderControls = true, sliders = false, controlsOnViewfinder = true, trayOrder = listOf(TrayRow.Shutter, TrayRow.Lenses, TrayRow.Controls), shutterSpacing = ShutterSpacing.Wide, galleryPlace = GalleryPlace.ShutterRight, drawerArrows = false, monitorStrip = false, minimal = true)
        assertEquals(a, ControlArrangement.decode(a.encode()))
        val old = ControlArrangement.decode("""{"version":1,"top":["tools"],"bottom":["look"]}""")
        assertEquals(GlowColor.Ember, old.glow)
        assertEquals(GlowStyle.Soft, old.glowStyle)
        assertEquals(true, old.groupLenses)
        assertEquals(false, old.viewfinderControls)
        assertEquals(true, old.sliders)
        assertEquals(TrayRow.Default, old.trayOrder)
        assertEquals(false, old.controlsOnViewfinder)
        assertEquals(ShutterSpacing.Normal, old.shutterSpacing)
        assertEquals(GalleryPlace.Footer, old.galleryPlace)
        assertEquals(true, old.drawerArrows)
        assertEquals(true, old.monitorStrip)
        assertEquals(false, old.minimal)
        assertEquals(GlowColor.Ember, ControlArrangement.decode("""{"glow":"plaid"}""").glow)
    }

    @Test fun earlierSavesKeepTheirExposureControlsWhereTheyWere() {
        val above = ControlArrangement.decode("""{"slidersAboveLenses":true}""")
        assertEquals(listOf(TrayRow.Controls, TrayRow.Lenses, TrayRow.Shutter), above.trayOrder)
        assertEquals(false, above.controlsOnViewfinder)
        // Scrubbers without sliders only existed over the viewfinder; with sliders they were over it too.
        assertEquals(true, ControlArrangement.decode("""{"sliders":false,"viewfinderControls":true}""").controlsOnViewfinder)
        val both = ControlArrangement.decode("""{"sliders":true,"viewfinderControls":true}""")
        assertEquals(false, both.controlsOnViewfinder)
        assertEquals(true, both.slidersInTray)
        assertEquals(true, both.scrubbersOnViewfinder)
        val named = ControlArrangement.decode("""{"controlsPosition":"above"}""")
        assertEquals(TrayRow.Controls, named.trayOrder.first())
    }

    @Test fun trayRowsMoveOneAmongTheOnesThatShowAndKeepTheirOrderWhenSaved() {
        val a = ControlArrangement.Default
        assertEquals(listOf(TrayRow.Lenses, TrayRow.Controls, TrayRow.Shutter), a.visibleRows)
        assertEquals(listOf(TrayRow.Lenses, TrayRow.Shutter, TrayRow.Controls), a.movedRow(TrayRow.Controls, up = false).visibleRows)
        assertEquals(listOf(TrayRow.Shutter, TrayRow.Lenses, TrayRow.Controls), a.movedRow(TrayRow.Shutter, up = true).movedRow(TrayRow.Shutter, up = true).visibleRows)
        // The ends do not move past themselves.
        assertEquals(a, a.movedRow(TrayRow.Lenses, up = true))
        assertEquals(a, a.movedRow(TrayRow.Shutter, up = false))
        val moved = a.movedRow(TrayRow.Shutter, up = true)
        assertEquals(moved, ControlArrangement.decode(moved.encode()))
        // Over the viewfinder the controls leave the tray, but keep their place for when they return.
        val away = a.movedRow(TrayRow.Controls, up = true).copy(controlsOnViewfinder = true)
        assertEquals(listOf(TrayRow.Lenses, TrayRow.Shutter), away.visibleRows)
        assertEquals(TrayRow.Controls, away.trayOrder.first())
        assertEquals(listOf(TrayRow.Controls, TrayRow.Lenses, TrayRow.Shutter), away.copy(controlsOnViewfinder = false).visibleRows)
        // A saved order missing a row, or repeating one, falls back to the default.
        assertEquals(TrayRow.Default, ControlArrangement.decode("""{"trayOrder":["shutter","shutter"]}""").trayOrder)
    }

    @Test fun rowsFloatOverTheViewfinderAndComeBackWhereTheyAreDropped() {
        val a = ControlArrangement.Default
        assertEquals(emptyList(), a.viewfinderRows)
        val floated = a.placedRow(TrayRow.Lenses, onViewfinder = true)
        assertEquals(listOf(TrayRow.Lenses), floated.viewfinderRows)
        assertEquals(listOf(TrayRow.Controls, TrayRow.Shutter), floated.visibleRows)
        assertEquals(floated, ControlArrangement.decode(floated.encode()))
        // Back in the tray it keeps its old place, or lands where it was dropped.
        assertEquals(a, floated.placedRow(TrayRow.Lenses, onViewfinder = false))
        assertEquals(listOf(TrayRow.Controls, TrayRow.Lenses, TrayRow.Shutter), floated.placedRow(TrayRow.Lenses, false, index = 1).visibleRows)
        assertEquals(listOf(TrayRow.Controls, TrayRow.Shutter, TrayRow.Lenses), floated.placedRow(TrayRow.Lenses, false, index = 5).visibleRows)
        assertEquals(listOf(TrayRow.Lenses, TrayRow.Controls, TrayRow.Shutter), floated.placedRow(TrayRow.Lenses, false, index = 0).visibleRows)
        // The controls follow the same rule, and only while they show; the shutter never leaves.
        assertEquals(listOf(TrayRow.Controls), a.placedRow(TrayRow.Controls, true).viewfinderRows)
        assertEquals(a, a.placedRow(TrayRow.Shutter, true))
        assertEquals(emptyList(), a.placedRow(TrayRow.Controls, true).withExposureStyle(ExposureStyle.Off).viewfinderRows)
    }

    @Test fun exposureStyleSwitchesTheTwoControlsAndPlacesThem() {
        val a = ControlArrangement.Default
        assertEquals(ExposureStyle.Sliders, a.exposureStyle)
        for (style in ExposureStyle.entries) assertEquals(style, a.withExposureStyle(style).exposureStyle)
        val scrubbers = a.withExposureStyle(ExposureStyle.Scrubbers)
        assertEquals(true, scrubbers.scrubbersInTray)
        assertEquals(false, scrubbers.scrubbersOnViewfinder)
        assertEquals(true, scrubbers.copy(controlsOnViewfinder = true).scrubbersOnViewfinder)
        assertEquals(true, a.copy(controlsOnViewfinder = true).slidersOnViewfinder)
        // Minimal strips every one of them.
        val minimal = a.withExposureStyle(ExposureStyle.Both).copy(minimal = true)
        assertEquals(false, minimal.slidersInTray || minimal.slidersOnViewfinder || minimal.scrubbersInTray || minimal.scrubbersOnViewfinder)
    }

    @Test fun separatedLensesGiveEveryVariantItsOwnGroupInOrder() {
        val lenses = listOf("L35", "D35", "F85").map { LensCapability(it, it, cameraId = if (it.endsWith("35")) "3" else "5") }
        val separated = physicalLensGroups(lenses).separated()
        assertEquals(listOf(listOf("L35"), listOf("D35"), listOf("F85")), separated.map { g -> g.lenses.map { it.id } })
    }
}
