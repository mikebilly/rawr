package com.rawr.camera.renderer

import android.content.Context
import com.rawr.camera.storage.StillOutputStore
import java.io.File

/** Thin JNI adapter. Call handle-mutating operations under the store's shared operation lane. */
internal class RendererNativeSession(private val context: Context, private val source: (RenderJob) -> File) {
    @Volatile private var handle = 0L
    private var opened = ""
    private val cancellationLock = Any()
    private var refinementRunning = false
    private fun open(job: RenderJob): Long {
        check(!StillOutputStore.hasActiveCaptures(context.filesDir)) { "Wait for capture processing to finish" }
        // The CFA choice is part of the source: a change reopens it (its caches are separate).
        val cfa = RendererRecipe.sourceCfa(job.draft)
        val key = "${job.id}|${cfa.layout.code}|${cfa.order}"
        if (opened == key && handle != 0L) return handle
        if (handle != 0L) RendererNative.close(handle)
        handle = 0; opened = ""
        handle = RendererNative.open(source(job).absolutePath, context.filesDir.absolutePath,
            context.applicationInfo.nativeLibraryDir, context.assets, cfa.layout.code, cfa.order)
        opened = key
        return handle
    }
    fun waveform(job: RenderJob) = RendererNative.waveform(open(job))
    fun metadata(job: RenderJob) = RendererNative.metadata(open(job))
    fun inspect(job: RenderJob) = RendererNative.inspect(open(job))
    fun render(job: RenderJob, recipe: String, width: Int, height: Int, fd: Int,
               crop: IntArray? = null, fullWidth: Int = width, fullHeight: Int = height): IntArray? {
        val current = open(job)
        synchronized(cancellationLock) { refinementRunning = fd < 0 && crop != null }
        return try { RendererNative.render(current, recipe, width, height, fd, crop, fullWidth, fullHeight) }
        finally { synchronized(cancellationLock) { refinementRunning = false } }
    }
    fun linearDng(job: RenderJob, recipe: String, fd: Int, wallClockMillis: Long, utcOffsetMinutes: Int): String =
        RendererNative.linearDng(open(job), recipe, fd, wallClockMillis, utcOffsetMinutes)
    fun cancelRefinement() = synchronized(cancellationLock) {
        if (refinementRunning && handle != 0L) RendererNative.cancel(handle)
    }
    fun materialize(capture: String, fd: Int) = RendererNative.materialize(
        File(context.filesDir, "still_jobs/$capture.job").absolutePath, fd,
        context.filesDir.absolutePath, context.applicationInfo.nativeLibraryDir, context.assets)
    fun closeFor(id: String) { if (opened.substringBefore('|') == id) close() }
    fun close() {
        if (handle != 0L) RendererNative.close(handle)
        handle = 0; opened = ""
    }
    fun cancel() { if (handle != 0L) RendererNative.cancel(handle) }
    fun resetProgress() { if (handle != 0L) RendererNative.resetProgress(handle) }
    fun stage() = if (handle != 0L) RendererNative.stage(handle) else 0
    fun progress() = if (handle != 0L) RendererNative.progress(handle) else 0
}
