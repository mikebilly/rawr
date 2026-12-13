package com.rawr.camera.renderer

import androidx.core.net.toUri
import android.content.Context
import android.net.Uri
import android.os.ParcelFileDescriptor
import com.rawr.camera.settings.model.SettingsValues
import com.rawr.camera.storage.StillOutputStore
import java.io.File
import java.io.FileOutputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.UUID
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import org.json.JSONObject

/** Progress of [RendererStore.renderAll]. */
internal data class BulkRenderState(
    val total: Int = 0,
    val done: Int = 0,
    val failed: List<String> = emptyList(),
    val current: String? = null
) {
    val running: Boolean get() = current != null
    val finished: Boolean get() = current == null && total > 0
}

/** Coordinates renderer use cases under one native-operation lane. */
/** Rawr 17U fork: the multi-lens camera's DNG names (RAWR_<stamp>_MULTI_<lens>.dng). */
internal val MULTI_NAME = Regex("_MULTI_[0-9]+x")
/** Its exposure compensation (_EVm15 = -1.5 EV) and manual exposure (_MAN: developed as taken, not metered). */
private val MULTI_EV = Regex("_EV([mp])([0-9]+)")
private const val MULTI_MANUAL = "_MAN"

internal class RendererStore private constructor(private val context: Context) {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val lane = Mutex()
    private val repository = RendererJobRepository(context, scope)
    private val native = RendererNativeSession(context, repository::source)
    private val assets = RendererAssets(context, repository::directory)
    private val output = RendererOutputPublisher(context)
    @Volatile var visible = false
    private val exports = RendererExportCoordinator(
        context, scope, lane, repository, native, assets, output, { visible }, ::removeUnlocked)
    private val previews = RendererPreviewBackend(native, assets, lane, scope, { exports.busy.value }, { visible })
    val jobs = repository.jobs
    val busy = exports.busy
    val completion = exports.completion
    val linearResult = exports.linearResult
    val progress = exports.progress
    suspend fun awaitReady() = repository.awaitReady()
    fun refresh() = repository.refresh()
    fun save(job: RenderJob) = repository.save(job)
    fun current(id: String) = repository.current(id)
    fun updateDraft(id: String, values: SettingsValues) = repository.updateDraft(id, values)
    fun updateAdaptiveToneMode(id: String, mode: com.rawr.camera.settings.model.AutoKeyExposure) =
        repository.updateAdaptiveToneMode(id, mode)
    fun updateLocalTone(id: String, shadowsEv: Float) = repository.updateLocalTone(id, shadowsEv)
    fun updateSourceCfa(id: String, cfa: RendererRecipe.SourceCfa) = repository.updateSourceCfa(id, cfa)
    suspend fun metadata(job: RenderJob): String = withContext(Dispatchers.IO) {
        lane.withLock { native.metadata(job) }
    }
    suspend fun previewPixels(job: RenderJob, size: RendererImageSize, refined: Boolean, waveform: Boolean,
        crop: IntArray? = null) = previews.render(job, size, refined, waveform, crop)
    fun previewStage() = native.stage()
    fun previewBudget(): RendererPreviewBudget {
        val info = android.app.ActivityManager.MemoryInfo()
        context.getSystemService(android.app.ActivityManager::class.java).getMemoryInfo(info)
        val runtime = Runtime.getRuntime()
        return RendererPreviewBudget.admit(runtime.maxMemory() - runtime.totalMemory() + runtime.freeMemory(),
            (info.availMem - info.threshold).coerceAtLeast(0), info.lowMemory)
    }
    @Suppress("DEPRECATION", "OVERRIDE_DEPRECATION")
    fun observePreviewMemory(trim: () -> Unit): AutoCloseable {
        val callback = object : android.content.ComponentCallbacks2 {
            override fun onConfigurationChanged(config: android.content.res.Configuration) = Unit
            override fun onLowMemory() = trim()
            override fun onTrimMemory(level: Int) { if (level >= android.content.ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW) trim() }
        }
        context.registerComponentCallbacks(callback)
        return AutoCloseable { context.unregisterComponentCallbacks(callback) }
    }
    suspend fun closePreview() = previews.closePreview()
    fun releasePreview() = previews.releasePreview()
    fun cancel() = exports.cancel()
    fun cancelPreview() { if (!busy.value) native.cancelRefinement() }
    fun hasInterruptedExport() = exports.hasInterruptedExport()
    fun resumeInterrupted() = exports.resumeInterrupted()
    fun export(id: String, original: Boolean = false, resume: Boolean = false) = exports.export(id, original, resume)
    fun exportLinearDng(id: String) = exports.exportLinearDng(id)

    private val mutableBulk = MutableStateFlow(BulkRenderState())
    val bulk = mutableBulk.asStateFlow()
    @Volatile private var bulkCancelled = false

    /**
     * Renders each DNG with its original recipe to a JPEG, one after another:
     * import, open, export, wait. Runs at app scope so leaving the screen does
     * not stop it; finished jobs leave the queue as single exports do.
     */
    fun renderAll(items: List<Pair<Uri, String>>, library: suspend () -> SettingsValues) {
        if (bulk.value.running || items.isEmpty()) return
        bulkCancelled = false
        mutableBulk.value = BulkRenderState(total = items.size, current = items.first().second)
        // Rawr 17U fork: the service stays up for the whole batch (RendererService.hold), started now, while the app is
        // still in front; a later start from the background is refused and that DNG got no JPEG.
        val held = runCatching { RendererService.hold(context) }.isSuccess
        scope.launch {
          try {
            for ((uri, name) in items) {
                if (bulkCancelled) break
                mutableBulk.update { it.copy(current = name) }
                try {
                    busy.first { !it }
                    val job = edit(import(uri, library()), library())
                    export(job.id, original = true)
                    busy.first { !it }
                    val left = repository.jobs.value.firstOrNull { it.id == job.id }
                    if (left?.status == "Failed") mutableBulk.update { it.copy(failed = it.failed + "$name: ${left.error}") }
                    else mutableBulk.update { it.copy(done = it.done + 1) }
                } catch (e: kotlinx.coroutines.CancellationException) {
                    throw e
                } catch (e: Exception) {
                    mutableBulk.update { it.copy(failed = it.failed + "$name: ${e.message ?: "Render failed"}") }
                }
            }
            mutableBulk.update { it.copy(current = null) }
          } finally {
            if (held) runCatching { RendererService.release(context) }
          }
        }
    }

    /** Stops the current render and skips the rest. */
    fun cancelBulk() {
        bulkCancelled = true
        if (busy.value) cancel()
    }

    fun dismissBulk() {
        if (!bulk.value.running) mutableBulk.value = BulkRenderState()
    }
    suspend fun import(uri: Uri, library: SettingsValues): RenderJob = withContext(Dispatchers.IO) {
        lane.withLock {
            val id = UUID.randomUUID().toString(); val d = repository.directory(id).apply { mkdirs() }
            try {
                val columns = arrayOf(android.provider.OpenableColumns.DISPLAY_NAME, android.provider.OpenableColumns.SIZE)
                val (name, size) = context.contentResolver.query(uri, columns, null, null, null)?.use {
                    if (it.moveToFirst()) (it.getString(0) ?: "Imported DNG") to (if (it.isNull(1)) -1L else it.getLong(1))
                    else "Imported DNG" to -1L
                } ?: ("Imported DNG" to -1L)
                val started = android.os.SystemClock.elapsedRealtime()
                // One storage reservation for the whole file: StorageManager
                // calls per 1 MB chunk cost seconds on a 200 MP DNG. Unknown or
                // overrunning sizes fall back to a check per 64 MB copied.
                if (size > 0) repository.checkImportSpace(size)
                val temp = File(d, "input.tmp")
                var copied = 0L
                var syncMs = 0L
                context.contentResolver.openInputStream(uri)!!.use { input -> FileOutputStream(temp).use { out ->
                    val buffer = ByteArray(1024 * 1024)
                    var unchecked = 0L
                    while (true) { val n = input.read(buffer); if (n < 0) break
                        copied += n
                        if (size <= 0 || copied > size) {
                            unchecked += n
                            if (unchecked >= IMPORT_CHECK_BYTES) { repository.checkImportSpace(unchecked); unchecked = 0L }
                        }
                        out.write(buffer, 0, n)
                    }
                    if (unchecked > 0) repository.checkImportSpace(unchecked)
                    val syncStarted = android.os.SystemClock.elapsedRealtime()
                    out.fd.sync()
                    syncMs = android.os.SystemClock.elapsedRealtime() - syncStarted
                } }
                Files.move(temp.toPath(), File(d, "input.dng").toPath(), StandardCopyOption.ATOMIC_MOVE)
                val copiedAt = android.os.SystemClock.elapsedRealtime()
                inspect(RenderJob(id, name), library).also(::save).also {
                    android.util.Log.i("RawrRenderer", "RENDERER_IMPORT bytes=$copied copyMs=${copiedAt - started} " +
                        "syncMs=$syncMs inspectMs=${android.os.SystemClock.elapsedRealtime() - copiedAt}")
                }
            } catch (error: Exception) {
                native.closeFor(id)
                d.deleteRecursively(); throw error
            }
        }
    }
    private fun inspect(job: RenderJob, library: SettingsValues): RenderJob {
        val data = native.inspect(job).split('\n', limit = 5)
        val w = data[0].toInt(); val h = data[1].toInt(); val rawr = data[3] == "1"
        val provenance = data.getOrNull(4)?.takeIf { it.isNotBlank() }?.let(::JSONObject)
        val ext = provenance?.optJSONObject("extensions")
        val embedded = ext?.optString("com.rawrcam.processing.recipe.v1")
        val original = job.original.ifBlank { embedded.orEmpty() }
            .ifBlank {
                // Rawr 17U fork: a multi-lens DNG starts from the camera's settings, as its photos do.
                if (MULTI_NAME.containsMatchIn(job.name)) RendererRecipe.encode(library.copy(captureModeId = "photo"))
                else RendererRecipe.encode(RendererRecipe.neutral(library))
            }
        val resolved = ext?.optString("com.rawrcam.processing.resolved.v1")?.takeIf { it.isNotBlank() }?.let(::JSONObject)
        val frame = ext?.optString("com.rawrcam.processing.frame.v1")?.takeIf { it.isNotBlank() }?.let(::JSONObject)
        // Rawr 17U fork: a float DNG from another app (LOFIC) has no capture gain
        // or tone mapping; it starts at its BaselineExposure (LOFIC keeps 1.0 at
        // the Short's clip, stops above the scene; 6 EV at most, the tonemapper's
        // 64x gain limit), the renderer meters the gain from the scene key
        // (RendererJni), and local tone mapping holds its range: a global lift
        // alone pushed the window several stops past white.
        // The multi-lens camera's DNGs (DngCreator, one frame per lens) are developed like the main camera's photos:
        // the user's own settings (not the neutral import recipe), and the gain and the shadow lift metered from
        // the DNG (LOW ISO auto exposure gives the three lenses one exposure). The LOFIC treatment (3 EV local tone) gave them an HDR look.
        val multi = !rawr && resolved == null && MULTI_NAME.containsMatchIn(job.name)
        val floatDng = if (!rawr && resolved == null && !multi) FloatDngInfo.read(repository.source(job))?.takeIf { it.loficLike } else null
        val frozen = JSONObject(original).apply {
            put("aePostGain", resolved?.optDouble("aePostGain", 1.0)
                ?: floatDng?.baselineExposure?.let { Math.pow(2.0, it.coerceIn(-8.0, 6.0)) } ?: 1.0)
            // Rawr 17U fork (Paulo, Dec 8, lofickey3): against the camera's own photo of the same scene the LOFIC JPEG
            // came out washed (a backlit tree's shadows at P5 64 against 12) and smooth (a wall's texture gone). Its
            // shadow lift is lower (1.5 EV, was 3), its profiled denoise lighter (strength 0.5) and it takes the
            // camera's capture sharpening. adb shell setprop debug.rawr.lofic_shadows_ev / lofic_nr / lofic_sharpen (0
            // or 1) tune them.
            fun prop(key: String): Double? = runCatching {
                com.rawr.camera.integration.SystemPropertiesUtil.get(key)?.toDouble() }.getOrNull()
            if (floatDng != null && resolved?.optJSONObject("tonemap")?.optJSONObject("localTone") == null)
                put("localTone", JSONObject().put("version", 2)
                    .put("shadowsEv", (prop("debug.rawr.lofic_shadows_ev") ?: FLOAT_DNG_SHADOWS_EV).coerceIn(0.0, 4.0))
                    .put("highlightsEv", FLOAT_DNG_HIGHLIGHTS_EV))
            // Its NoiseProfile (LOFIC writes one) drives the profiled denoise: on by default.
            if (floatDng != null) {
                put("denoiseEnabled", true)
                put("denoiseStrength", (prop("debug.rawr.lofic_nr") ?: FLOAT_DNG_DENOISE_STRENGTH).coerceIn(0.0, 2.0))
                if ((prop("debug.rawr.lofic_sharpen") ?: 1.0) >= 0.5 && library.photoCaptureSharpeningEnabled) {
                    put("captureSharpeningEnabled", true)
                    put("captureSharpeningLevel", library.photoCaptureSharpeningLevel.name)
                }
                android.util.Log.i("RawrRenderer", "LOFIC_DNG_RECIPE shadowsEv=${optJSONObject("localTone")?.optDouble("shadowsEv")} " +
                    "denoise=${optDouble("denoiseStrength")} sharpen=${optBoolean("captureSharpeningEnabled")} " +
                    "level=${optString("captureSharpeningLevel")}")
            }
            if (multi) {
                // Manual exposure stays as taken; auto is brought to the camera's key, with its EV and night look.
                put("meterSceneKey", !job.name.contains(MULTI_MANUAL))
                // RCD, not the camera's AMaZE: the demosaic was most of the time (4-12 s of 11-18 s per lens, multi16).
                put("demosaicAlgorithm", com.rawr.camera.settings.model.DemosaicAlgorithm.Rcd.name)
                put("meterSceneKeyNight", library.rawrAe.nightLook.nativeId)
                MULTI_EV.find(job.name)?.let { m ->
                    put("meterSceneKeyEv", (if (m.groupValues[1] == "m") -1.0 else 1.0) * m.groupValues[2].toInt() / 10.0)
                }
                // One frame per lens needs the profiled denoise even when the camera's own is off (its photos are
                // multiframe): on, at the import's default strength unless the camera's is on.
                if (!optBoolean("denoiseEnabled", false)) {
                    val defaults = JSONObject(RendererRecipe.encode(RendererRecipe.neutral(library)))
                    for (key in listOf("denoiseStrength", "denoiseDetail", "denoiseLuma", "denoiseScales"))
                        if (defaults.has(key)) put(key, defaults.get(key))
                    put("denoiseEnabled", true)
                }
                if (library.photoToneMapping == com.rawr.camera.settings.model.PhotoToneMapping.Local)
                    put("localToneShadowsEv", library.localToneShadowsEv.toDouble())
                else put("adaptiveToneMode", library.autoKeyExposure.name)
            }
            resolved?.optJSONObject("tonemap")?.optJSONObject("adaptiveTone")?.let { put("adaptiveTone", it) }
            resolved?.optJSONObject("tonemap")?.optJSONObject("localTone")?.let { put("localTone", it) }
            put("timestampNs", frame?.optLong("timestampNs", 1_000_000_000) ?: 1_000_000_000)
            if (frame != null) put("resolvedFrame", frame)
            // The recipe's mode is the capture's; drafts re-encode autoKeyExposure from the editor settings.
            // (Not for a multi-lens DNG: the camera did not meter it, the Renderer does.)
            if (!multi) optString("autoKeyExposure").takeIf { it.isNotBlank() }?.let { put("capturedAutoKeyExposure", it) }
        }.toString().let(assets::resolve)
        RendererRecipe.decode(frozen, library) // Validate before the editor is composed.
        val draft = assets.resolve(RendererRecipe.startingDraft(frozen, library,
            captured = RendererRecipe.replaysRecipe(job.capture, embedded)).let { d ->
                if (floatDng == null) d else JSONObject(d).put("denoiseEnabled", true).toString()
            })
        return job.copy(original = frozen, draft = draft, width = w, height = h, rawr = rawr,
            orientation = data[2].toInt(), megapixels = RenderResolution.defaultMegapixels(w, h, rawr))
    }
    suspend fun edit(job: RenderJob, library: SettingsValues): RenderJob = withContext(Dispatchers.IO) {
        lane.withLock {
            if (job.width > 0) return@withLock job
            check(File(context.filesDir, "still_jobs/${job.capture}.renderer-owner").exists() || StillOutputStore.claimForRenderer(context.filesDir, job.capture)) { "This capture is still processing" }
            try {
                save(job.copy(status = "Preparing RAW"))
                val file = repository.source(job)
                ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_CREATE or ParcelFileDescriptor.MODE_READ_WRITE or ParcelFileDescriptor.MODE_TRUNCATE).use { fd ->
                    native.materialize(job.capture, fd.fd)
                }
                inspect(job, library).also(::save).also {
                    // The editor now edits its own copy. Hand the capture back so camera
                    // recovery publishes its capture-time outputs under their own names.
                    StillOutputStore.markRendererEdited(context.filesDir, job.capture)
                    StillOutputStore.rendererRelease(context.filesDir, job.capture)
                }
            } catch (error: Exception) {
                runCatching { save(job.copy(status = "Failed", error = error.message.orEmpty())) }
                // The editor holds the capture only while preparing its copy.
                StillOutputStore.rendererRelease(context.filesDir, job.capture)
                throw error
            }
        }
    }
    suspend fun remove(job: RenderJob) = withContext(Dispatchers.IO) { lane.withLock { check(!busy.value); removeUnlocked(job) } }
    private fun removeUnlocked(job: RenderJob) {
        native.closeFor(job.id)
        // Editor jobs never own their capture: camera recovery publishes its capture-time
        // outputs. Only removing the unopened capture card itself discards the capture.
        val unopenedCapture = job.capture.isNotEmpty() &&
            runCatching { !File(repository.directory(job.id), "job.json").exists() }.getOrDefault(false)
        if (unopenedCapture) {
            check(File(context.filesDir, "still_jobs/${job.capture}.renderer-owner").exists() || StillOutputStore.claimForRenderer(context.filesDir, job.capture)) { "Capture is still processing" }
            repository.captureEntry(job.capture)?.let { entry ->
                entry.targets.filterNot { it.published }.forEach { target -> runCatching {
                    val uri = target.uri.toUri()
                    if (uri.authority != "media" || !output.isPublished(uri)) output.delete(uri)
                } }
                repository.removeCaptureEntry(entry)
            }
            StillOutputStore.rendererRelease(context.filesDir, job.capture)
        }
        if (job.status != "Complete" && job.output.isNotEmpty()) runCatching {
            val uri = job.output.toUri()
            if (!output.isPublished(uri)) output.delete(uri)
        }
        repository.cancelDraftWrite(job.id)
        assets.release(job)
        repository.deleteJobFiles(job.id)
    }
    companion object {
        private const val IMPORT_CHECK_BYTES = 64L * 1024 * 1024
        // Local tone mapping for float DNGs from other apps (LOFIC): the most
        // shadow lift (3 EV), highlights at the default (2 EV).
        private const val FLOAT_DNG_SHADOWS_EV = 1.5
        private const val FLOAT_DNG_DENOISE_STRENGTH = 0.5
        private const val FLOAT_DNG_HIGHLIGHTS_EV = 2.0
        // get() constructs this process-lifetime store exclusively with applicationContext.
        @android.annotation.SuppressLint("StaticFieldLeak")
        @Volatile private var instance: RendererStore? = null
        fun get(context: Context): RendererStore = instance ?: synchronized(this) {
            instance ?: RendererStore(context.applicationContext).also { instance = it }
        }
    }
}
