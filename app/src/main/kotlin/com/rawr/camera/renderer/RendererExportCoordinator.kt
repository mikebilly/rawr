package com.rawr.camera.renderer

import android.content.Context
import androidx.core.net.toUri
import android.os.Build
import android.provider.MediaStore
import com.rawr.camera.settings.model.SettingsCatalog
import com.rawr.camera.settings.model.describeFilm
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import org.json.JSONObject

/** Export admission, durable transitions, progress, and interrupted-publication recovery. */
internal class RendererExportCoordinator(
    private val context: Context,
    private val scope: CoroutineScope,
    private val lane: Mutex,
    private val repository: RendererJobRepository,
    private val native: RendererNativeSession,
    private val assets: RendererAssets,
    private val output: RendererOutputPublisher,
    private val visible: () -> Boolean,
    private val removeCompleted: (RenderJob) -> Unit
) {
    private val mutableBusy = MutableStateFlow(false)
    val busy = mutableBusy.asStateFlow()
    private val mutableCompletion = MutableStateFlow<String?>(null)
    val completion = mutableCompletion.asStateFlow()
    private val mutableProgress = MutableStateFlow(0)
    val progress = mutableProgress.asStateFlow()
    /** Rawr 17U fork: the message of the last Linear DNG export (saved, or why not). */
    private val mutableLinearResult = kotlinx.coroutines.flow.MutableSharedFlow<String>(extraBufferCapacity = 1)
    val linearResult = mutableLinearResult
    @Volatile private var cancelled = false
    private val lastExportTimestamp = AtomicLong(0)
    fun cancel() { cancelled = true; native.cancel() }
    fun hasInterruptedExport() = repository.jobs.value.any { it.status in setOf("Rendering", "Publishing", "Complete") }
    fun resumeInterrupted() {
        if (!mutableBusy.value) repository.jobs.value.firstOrNull { it.status in setOf("Rendering", "Publishing", "Complete") }?.let { export(it.id, resume = true) }
    }
    private fun sourceTaken(runRecipe: String): Long? = runCatching {
        JSONObject(runRecipe).optJSONObject("export")?.takeIf { it.has("sourceTakenMillis") }?.getLong("sourceTakenMillis")
    }.getOrNull()
    /**
     * Rawr 17U fork: the edited DNG as a Linear DNG (RAWR_..._LINEAR.dng in DCIM/Camera): the Rawr demosaic before
     * white balance and tone mapping, with the source's colour metadata, for raw developers such as Lightroom. Uses
     * the recipe's demosaic, lens shading and distortion settings; nothing else of the edit applies.
     */
    fun exportLinearDng(id: String) {
        check(!mutableBusy.value)
        val admitted = repository.current(id)
        repository.cancelDraftWrite(id)
        mutableProgress.value = 0
        mutableBusy.value = true; cancelled = false
        try { RendererService.start(context) } catch (e: Exception) { mutableBusy.value = false; throw e }
        scope.launch {
            var ticker: Job? = null
            var pending: android.net.Uri? = null
            try { lane.withLock {
                val job = admitted; check(job.width > 0) { "Open this capture before exporting" }
                val recipe = assets.prepareRecipe(job, job.draft)
                assets.validate(recipe)
                val exportMillis = lastExportTimestamp.updateAndGet { prev -> maxOf(System.currentTimeMillis(), prev + 1) }
                val displayName = "RAWR_${SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date(exportMillis))}_LINEAR.dng"
                val sourceTaken = runCatching { JSONObject(native.metadata(job)).let { info ->
                    SourceCaptureTime.takenMillis(info.optString("dateTimeOriginal"),
                        info.optString("offsetTimeOriginal"), info.optString("subsecTimeOriginal"))
                } }.getOrNull()
                val resolver = context.contentResolver
                val uri = checkNotNull(resolver.insert(MediaStore.Images.Media.EXTERNAL_CONTENT_URI,
                    android.content.ContentValues().apply {
                        put(MediaStore.Images.Media.DISPLAY_NAME, displayName)
                        put(MediaStore.Images.Media.MIME_TYPE, "image/x-adobe-dng")
                        put(MediaStore.Images.Media.RELATIVE_PATH, "DCIM/Camera")
                        if (sourceTaken != null) put(MediaStore.Images.Media.DATE_TAKEN, sourceTaken)
                        put(MediaStore.Images.Media.IS_PENDING, 1)
                    })) { "Cannot create $displayName" }
                pending = uri
                native.resetProgress()
                ticker = launch { while (isActive) {
                    val value = native.progress().coerceIn(0, 99)
                    mutableProgress.update { previous -> maxOf(previous, value) }
                    delay(250)
                } }
                val error = checkNotNull(resolver.openFileDescriptor(uri, "rw")) { "Cannot write $displayName" }.use { fd ->
                    native.linearDng(job, recipe, fd.fd, exportMillis, TimeZone.getDefault().getOffset(exportMillis) / 60_000)
                }
                ticker?.cancel()
                check(!cancelled && error != "cancelled") { "Cancelled" }
                check(error.isEmpty()) { error }
                check(resolver.update(uri, android.content.ContentValues().apply {
                    put(MediaStore.Images.Media.IS_PENDING, 0)
                }, null, null) > 0) { "Publishing $displayName failed" }
                pending = null
                mutableProgress.value = 100
                mutableLinearResult.tryEmit("Linear DNG saved: $displayName")
            } } catch (error: Exception) {
                pending?.let { uri -> runCatching { context.contentResolver.delete(uri, null, null) } }
                mutableLinearResult.tryEmit("Linear DNG failed: ${error.message ?: "unknown error"}")
            } finally { ticker?.cancel(); mutableBusy.value = false; RendererService.stop(context) }
        }
    }
    fun export(id: String, original: Boolean = false, resume: Boolean = false) {
        check(!mutableBusy.value)
        val admitted = repository.current(id)
        repository.cancelDraftWrite(id)
        mutableProgress.value = 0
        mutableBusy.value = true; cancelled = false
        try { RendererService.start(context) } catch (e: Exception) { mutableBusy.value = false; throw e }
        scope.launch {
            var ticker: Job? = null
            try { lane.withLock {
                var job = admitted; check(job.width > 0) { "Open this capture before rendering" }
                if (job.output.isNotEmpty() && (job.status == "Complete" || output.isPublished(job.output.toUri()))) {
                    removeCompleted(job.copy(status = "Complete")); return@withLock
                }
                if (resume && job.status == "Publishing" && job.output.isNotEmpty()) {
                    val uri = job.output.toUri()
                    output.publish(uri, sourceTaken(job.runRecipe))
                    job = job.copy(status = "Complete"); repository.save(job)
                    runCatching { RendererService.completed(context, visible(), uri) }
                    removeCompleted(job); return@withLock
                }
                check(!cancelled) { "Cancelled" }
                val requestedRecipe = if (resume) job.runRecipe.ifBlank { job.draft } else if (original) job.original else job.draft
                val recipe = assets.prepareRecipe(job, requestedRecipe)
                assets.validate(recipe)
                job = job.copy(status = "Rendering", error = "", runRecipe = recipe); repository.save(job)
                // Still-style export identity: RAWR_{timestamp}_R{resolution}.jpg
                // (R50/R25/R12 for downscaled exports, bare R at native
                // resolution). Stamped into MediaStore and the JPEG EXIF alike.
                val exportMillis = lastExportTimestamp.updateAndGet { prev -> maxOf(System.currentTimeMillis(), prev + 1) }
                val resSuffix = if (job.megapixels == 0.0) "R" else "R" + job.megapixels.toInt()
                val exportBase = SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US).format(Date(exportMillis))
                // Rawr 17U fork: a multi-lens DNG keeps its lens in the JPEG's name (RAWR_<stamp>_MULTI_1x_R.jpg).
                // Rawr 17U fork (Paulo, Dec 8): a LOFIC DNG keeps _LOFIC too (RAWR_<stamp>_LOFIC_R.jpg).
                val lens = MULTI_NAME.find(job.name)?.value.orEmpty() +
                    (if (job.name.contains("_LOFIC", ignoreCase = true)) "_LOFIC" else "")
                val displayName = "RAWR_${exportBase}${lens}_$resSuffix.jpg"
                val decoded = RendererRecipe.decode(recipe, SettingsCatalog.initialState().values)
                // DATE_TAKEN follows the source capture, as the JPEG EXIF does
                // natively; persisted with the export so a resumed publish keeps it.
                val sourceTaken = runCatching { JSONObject(native.metadata(job)).let { info ->
                    SourceCaptureTime.takenMillis(info.optString("dateTimeOriginal"),
                        info.optString("offsetTimeOriginal"), info.optString("subsecTimeOriginal"))
                } }.getOrNull()
                val exportRecipe = JSONObject(recipe).apply {
                    put("export", JSONObject()
                        .put("displayName", displayName)
                        .put("wallClockMillis", exportMillis)
                        .put("utcOffsetMinutes", TimeZone.getDefault().getOffset(exportMillis) / 60_000)
                        .put("deviceMake", Build.MANUFACTURER)
                        .put("deviceModel", com.rawr.camera.integration.DeviceNames.marketingModel())
                        .put("filmDescription", if (decoded.filmSimEnabled) decoded.filmSimLook.describeFilm() else "")
                        .put("rendererDisplayName", decoded.captureRendererDisplayName())
                        .apply { if (sourceTaken != null) put("sourceTakenMillis", sourceTaken) })
                }.toString()
                job = job.copy(runRecipe = exportRecipe); repository.save(job)
                val (w, h) = RenderResolution.dimensions(job.width, job.height, job.megapixels)
                val uri = if (job.output.isNotEmpty()) job.output.toUri() else output.createPending(displayName)
                job = job.copy(output = uri.toString()); repository.save(job)
                // Start polling only after the preview lane is drained and its progress reset.
                native.resetProgress()
                ticker = launch { while (isActive) {
                    val value = native.progress().coerceIn(0, 98)
                    mutableProgress.update { previous -> maxOf(previous, value) }
                    delay(250)
                } }
                output.write(uri) { fd -> native.render(job, job.runRecipe, w, h, fd) }
                ticker?.cancel()
                mutableProgress.value = 99
                check(!cancelled) { "Cancelled" }
                repository.save(job.copy(status = "Publishing"))
                output.publish(uri, sourceTaken)
                mutableProgress.value = 100
                job = job.copy(status = "Complete"); repository.save(job)
                mutableCompletion.value = uri.toString()
                runCatching { RendererService.completed(context, visible(), uri) }
                removeCompleted(job)
            } } catch (error: Exception) {
                repository.jobs.value.firstOrNull { it.id == id }?.let { runCatching { repository.save(it.copy(status = if (it.status == "Complete") "Complete" else "Failed", error = error.message ?: "Render failed")) } }
            } finally { ticker?.cancel(); mutableBusy.value = false; RendererService.stop(context) }
        }
    }
}
