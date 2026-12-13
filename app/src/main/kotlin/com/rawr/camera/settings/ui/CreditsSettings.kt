package com.rawr.camera.settings.ui

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.tween
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.animateScrollBy
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.rawr.camera.i18n.tr
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive

/**
 * Rawr 17U fork: the people behind what the fork adds, as the README and CHANGELOG credit them (others only; names as
 * shown on Telegram or GitHub, without @). The list rolls up slowly like a film's credits; a tap pauses or resumes it,
 * and it can be scrolled by hand at any time.
 */
private class CreditGroup(val title: String, val entries: List<Pair<String, String>>)

private val creditGroups = listOf(
    CreditGroup("RAWR", listOf("Ed (adityawarmanfw)" to "Rawr, the camera app this fork is built on")),
    CreditGroup(
        "CODE AND PROFILES",
        listOf(
            "Steve" to "HDR+ Bracketed (reworked), Dynamic Range Local, shutter sound rule, Voice Shutter, Watch Remote",
            "apos-fandango (Rawr X14U)" to "Grip USB reading, gyro stabilisation and other parts from Rawr X14U",
            "the-marox" to "Xiaomi 15 support, Gyroflow gyro log",
            "Anton Tretiakov" to "LOFIC (specification and root module), the tele's optical zoom keys",
            "Alessio" to "23mm DCG4 lens profile for the 15 Ultra",
            "Unspektrawesome" to "Lens profile values for the 50 MP modes",
            "Jed Smith" to "OpenDRT, the HDR rendering of the HLG ODRT and PQ ODRT video profiles",
            "Flabbjaxaren (Klipp)" to "Klipp's Kotlin port of OpenDRT, the base of the HDR shader"
        )
    ),
    CreditGroup(
        "IDEAS",
        listOf(
            "Tadi Channel (Telegram)" to "The Multi-lens camera (t.me/TadiBlog/1130)",
            "Google android/camera-samples" to "The multi-camera sample behind the Multi-lens camera"
        )
    ),
    CreditGroup(
        "TRANSLATIONS",
        listOf("agabey_42" to "Turkish", "arcticstellar" to "Bengali", "Vete71ROK" to "Russian (polished)")
    ),
    CreditGroup(
        "REQUESTS, REPORTS AND TESTS",
        listOf(
            "柴芜" to "", "KavasCr" to "", "Psychofedex" to "", "iG0Lka" to "", "rayfon" to "", "dvrn.drmz" to "",
            "rifandaadam" to "", "NaveenRayala" to ""
        )
    ),
    CreditGroup("OPEN SOURCE", listOf("" to "The libraries Rawr uses are listed under Open-source licenses"))
)

@Composable
internal fun CreditsSettings() {
    val scroll = rememberScrollState()
    var paused by remember { mutableStateOf(false) }
    // Rolls at about 30 px a second from the top; at the end it waits and starts again. A hand scroll moves it on
    // from where the hand left it.
    LaunchedEffect(paused) {
        if (paused) return@LaunchedEffect
        while (currentCoroutineContext().isActive) {
            try {
                if (scroll.value >= scroll.maxValue && scroll.maxValue > 0) {
                    kotlinx.coroutines.delay(2500)
                    scroll.scrollTo(0)
                    kotlinx.coroutines.delay(1000)
                }
                scroll.animateScrollBy(30f, tween(1000, easing = LinearEasing))
            } catch (e: kotlinx.coroutines.CancellationException) {
                // A hand scroll takes over the scroll (the roll's step is cancelled): roll on after a moment. A pause
                // cancels the whole effect: then this rethrows.
                currentCoroutineContext().ensureActive()
                kotlinx.coroutines.delay(1500)
            }
        }
    }
    Box(
        Modifier
            .fillMaxSize()
            .testTag(SettingsTestTags.sectionRoot("Credits"))
            .clickable(interactionSource = remember { MutableInteractionSource() }, indication = null) { paused = !paused },
        contentAlignment = Alignment.TopCenter
    ) {
        Column(
            Modifier
                .fillMaxWidth()
                .widthIn(max = 560.dp)
                .verticalScroll(scroll)
                .padding(horizontal = 24.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            Spacer(Modifier.height(240.dp))
            Text(
                "Rawr 17U",
                style = MaterialTheme.typography.headlineSmall,
                fontWeight = FontWeight.SemiBold,
                textAlign = TextAlign.Center
            )
            Text(
                tr("Tap to pause or resume"),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center
            )
            creditGroups.forEach { group ->
                Spacer(Modifier.height(36.dp))
                Text(
                    tr(group.title),
                    style = MaterialTheme.typography.labelMedium,
                    letterSpacing = 2.sp,
                    color = MaterialTheme.colorScheme.primary,
                    textAlign = TextAlign.Center
                )
                Spacer(Modifier.height(8.dp))
                group.entries.forEach { (name, what) ->
                    if (name.isNotEmpty()) {
                        Text(
                            name,
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.Medium,
                            textAlign = TextAlign.Center
                        )
                    }
                    if (what.isNotEmpty()) {
                        Text(
                            tr(what),
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                            textAlign = TextAlign.Center,
                            modifier = Modifier.padding(bottom = 10.dp)
                        )
                    }
                }
            }
            Spacer(Modifier.height(360.dp))
        }
    }
}
