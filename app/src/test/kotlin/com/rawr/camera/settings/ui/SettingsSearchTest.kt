package com.rawr.camera.settings.ui

import com.rawr.camera.settings.model.SettingsSection
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertTrue

/** Rawr 17U fork: the settings search index is generated from the sources and finds pages and options. */
class SettingsSearchTest {
    @Test fun generatedIndexHoldsPagesAndOptions() {
        assertTrue(settingsSearchEntries.size > 50, "index too small: ${settingsSearchEntries.size}")
        assertTrue(settingsSearchEntries.any { it.isPage && it.section == SettingsSection.Denoise })
        assertTrue(settingsSearchEntries.any { !it.isPage && it.section == SettingsSection.VideoEncoder })
    }

    @Test fun pageNamedLikeTheQueryComesFirst() {
        val first = searchSettings("denoise").first()
        assertEquals(SettingsSection.Denoise, first.section)
        assertTrue(first.isPage)
    }

    @Test fun wordsCanMatchThePagePath() {
        assertTrue(searchSettings("denoise strength").any { it.section == SettingsSection.Denoise && !it.isPage })
        assertTrue(searchSettings("   ").isEmpty())
    }

    @Test fun aLanguagesOwnWordsFindTheSetting() {
        val german = mapOf("Denoise" to "Rauschminderung", "Strength" to "Stärke")
        // Like the app, a path joined with " › " translates piece by piece.
        val translate = { text: String -> text.split(" › ").joinToString(" › ") { german[it] ?: it } }
        // The translated page and its option are found, and English still works.
        val byGerman = searchSettings("rausch", translate = translate)
        assertTrue(byGerman.any { it.isPage && it.section == SettingsSection.Denoise })
        assertEquals(SettingsSection.Denoise, byGerman.first().section)
        assertTrue(searchSettings("rauschminderung stärke", translate = translate).any { !it.isPage && it.section == SettingsSection.Denoise })
        assertTrue(searchSettings("denoise", translate = translate).any { it.isPage && it.section == SettingsSection.Denoise })
        // Without a translation the German word finds nothing.
        assertTrue(searchSettings("rausch").isEmpty())
    }
}
