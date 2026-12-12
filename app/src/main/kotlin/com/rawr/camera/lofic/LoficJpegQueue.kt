package com.rawr.camera.lofic

import android.content.Context
import android.net.Uri
import android.util.Log
import com.rawr.camera.renderer.RendererStore
import com.rawr.camera.settings.model.SettingsCatalog
import com.rawr.camera.settings.preferences.SettingsPreferencesStore
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import java.util.concurrent.atomic.AtomicInteger

/**
 * Rawr 17U fork: the LOFIC photos' JPEGs, one after the other. The Renderer's bulk render takes one batch at a time
 * (about 10 s for a LOFIC DNG), so a photo taken while it was busy got no JPEG ("skipped (Renderer busy)"). Each DNG
 * now waits here for the Renderer to be free, from the 1x LOFIC lens and from the LOFIC Camera screen alike.
 */
internal object LoficJpegQueue {
    private const val TAG = "RawrLofic"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val queue = Channel<List<Pair<Uri, String>>>(Channel.UNLIMITED)
    @Volatile private var started = false
    private val pending = AtomicInteger(0)

    /** Rawr 17U fork: JPEGs of this queue are waiting or rendering (the camera stays open meanwhile). */
    val working: Boolean get() = pending.get() > 0

    /**
     * Rawr 17U fork: screens that hold the queue while they are open (the multi-lens camera). Its three-lens preview
     * and the Renderer slowed each other down (a JPEG took 60-90 s, against about 20 s with the screen closed), so its
     * JPEGs start once it is left; a batch already rendering carries on.
     */
    private val holds = MutableStateFlow(0)

    fun hold() { holds.value += 1 }

    fun release() { holds.value = (holds.value - 1).coerceAtLeast(0) }

    /**
     * What to tell the user after a LOFIC shot: the JPEG comes later, from the Renderer (about 10-15 s each), and its
     * "JPEG saved" notification only shows with the app's notifications allowed (off by default on Android 13+).
     */
    fun userHint(context: Context): String {
        val ahead = pending.get()
        val wait = if (ahead > 1) "JPEG after $ahead in the queue, about 10-15 s each" else "JPEG in about 10-15 s"
        val notifications = context.getSystemService(android.app.NotificationManager::class.java)
            ?.areNotificationsEnabled() == true
        return if (notifications) "$wait (notification when saved)"
        else "$wait. Allow Rawr's notifications (app info > Notifications) to see when it is saved"
    }

    /** Queues the DNG's JPEG; returns what the log shows ("queued", or "queued (N ahead)"). */
    fun add(context: Context, uri: Uri, name: String): String = addAll(context, listOf(uri to name))

    /** Rawr 17U fork: several DNGs of one shot (the multi-lens camera), rendered in one batch. */
    fun addAll(context: Context, items: List<Pair<Uri, String>>): String {
        if (items.isEmpty()) return "nothing to queue"
        start(context.applicationContext)
        val ahead = pending.getAndAdd(items.size) + if (RendererStore.get(context).bulk.value.running) 1 else 0
        queue.trySend(items)
        return if (ahead > 0) "queued ($ahead ahead)" else "queued"
    }

    @Synchronized
    private fun start(app: Context) {
        if (started) return
        started = true
        scope.launch {
            val store = RendererStore.get(app)
            val settings = SettingsPreferencesStore.editor(app, SettingsCatalog.initialState().values)
            for (first in queue) {
                // Rawr 17U fork: everything queued by now goes in one Renderer batch (the multi-lens camera's three
                // DNGs), which holds the Renderer's service from the first to the last (RendererService.hold).
                val batch = first.toMutableList()
                while (true) batch += queue.tryReceive().getOrNull() ?: break
                val names = batch.map { it.second }
                try {
                    // The user's own Renderer batch can start between the wait and the call: renderAll then does
                    // nothing, so wait again until this batch is the one being rendered.
                    while (true) {
                        holds.first { it == 0 }
                        store.bulk.first { !it.running }
                        store.renderAll(batch) { settings.values.first() }
                        if (store.bulk.value.current in names) break
                    }
                    Log.i(TAG, "LOFIC_JPEG started names=${names.joinToString(",")}")
                    // The next batch starts once this one is done (the queue counts each DNG until then).
                    store.bulk.first { !it.running }
                } catch (e: Exception) {
                    Log.w(TAG, "LOFIC_JPEG failed names=${names.joinToString(",")}", e)
                } finally {
                    pending.addAndGet(-batch.size)
                }
            }
        }
    }
}
