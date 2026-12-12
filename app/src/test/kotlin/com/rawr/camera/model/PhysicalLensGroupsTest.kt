package com.rawr.camera.model

import org.junit.Test
import kotlin.test.assertEquals

class PhysicalLensGroupsTest {
    @Test fun usesThePhysicalCameraRouteAcrossProfileNameFormats() {
        val lenses = listOf(
            LensCapability("wide", "Same name", cameraId = "0", physicalCameraId = "4"),
            LensCapability("front", "Same name", cameraId = "1"),
            LensCapability("D85", "D85", cameraId = "5"),
            LensCapability("Z170", "Z170", cameraId = "0", physicalCameraId = "5"),
            LensCapability("tight", "Extra tight in-sensor crop", cameraId = "5"),
            LensCapability("unknown1", "Custom lens"),
            LensCapability("unknown2", "Custom lens")
        )
        val groups = physicalLensGroups(lenses)
        assertEquals(
            listOf(listOf("wide"), listOf("front"), listOf("D85", "Z170", "tight"), listOf("unknown1"), listOf("unknown2")),
            groups.map { group -> group.lenses.map { it.id } }
        )
        val telephoto = groups.first { it.label == "85 mm" }
        val oldPreference = mapOf("profile/mm:170" to "Z170")
        assertEquals("Z170", telephoto.representative("", "profile", oldPreference).id)
        val newPreference = oldPreference + (telephoto.preferenceKey("profile") to "tight")
        assertEquals("tight", telephoto.representative("", "profile", newPreference).id)
        assertEquals("D85", telephoto.representative("D85", "profile", newPreference).id)
        assertEquals("D85", telephoto.representative("", "profile", mapOf(telephoto.preferenceKey("profile") to "removed")).id)
    }
}
