package com.rawr.camera.diagnostics

import android.content.Context
import java.io.File

/**
 * Rawr 17U fork, mikebilly (Dec 15): debug builds keep their own log on file, all the time, so a problem on a phone
 * with no cable (a frozen lens switch) can still be read afterwards: Settings > Debug > Export Diagnostic Bundle
 * carries it. Android's log buffer only holds the last few seconds of the camera's chatter, so the export alone
 * usually missed the moment. A logcat process of this app (it reads its own lines without any permission) writes
 * files/rawr_log.txt, rotating at 8 MB into .1 to .3 (about 32 MB, the last few minutes).
 */
object LogRecorder {
    const val FILE = "rawr_log.txt"
    private var process: Process? = null

    fun files(context: Context): List<File> =
        (listOf(FILE) + (1..3).map { "$FILE.$it" }).map { File(context.filesDir, it) }
            .filter { it.isFile && it.length() > 0L }

    @Synchronized
    fun start(context: Context) {
        if (!com.rawr.camera.BuildConfig.DEBUG) return
        if (process?.isAlive == true) return
        process = runCatching {
            ProcessBuilder(
                "logcat", "-v", "threadtime", "-b", "main,system,crash",
                "-f", File(context.filesDir, FILE).path, "-r", "8192", "-n", "3"
            ).redirectErrorStream(true).start()
        }.getOrNull()
        if (!hangWatchStarted) {
            hangWatchStarted = true  // one watch per process, however often the screen is recreated
            startHangWatch()
        }
    }
    private var hangWatchStarted = false

    /** A main thread stuck for 3 s logs every thread's stack once (a hang shows where it waits, not only that it does). */
    private fun startHangWatch() {
        val main = android.os.Handler(android.os.Looper.getMainLooper())
        Thread({
            var reported = false
            while (true) {
                val ran = java.util.concurrent.atomic.AtomicBoolean(false)
                main.post { ran.set(true) }
                Thread.sleep(3000)
                if (ran.get()) { reported = false; continue }
                if (reported) continue
                reported = true
                android.util.Log.e("RawrHang", "MAIN_THREAD_BLOCKED >3s, all threads:")
                for ((t, stack) in Thread.getAllStackTraces()) {
                    android.util.Log.e("RawrHang", "thread ${t.name} state=${t.state}")
                    for (frame in stack.take(40)) android.util.Log.e("RawrHang", "    at $frame")
                }
            }
        }, "rawr-hang-watch").apply { isDaemon = true }.start()
    }
}
