package com.rawr.camera.lofic

/**
 * The "1x LOFIC" lens's photo hand-off (native imaging/LoficGrab): the shutter asks for the next Long/Short pair of
 * one frame and waits for it. Xiaomi 17 Ultra, from Anton Tretiakov's (@designation_zero) X17U LOFIC RAW v1.0 spec.
 */
internal object LoficNative {
    init { System.loadLibrary("rawrcam_native") }

    /** A LOFIC session is running. */
    external fun active(): Boolean

    external fun request()

    /** Rawr 17U fork: the shutter's own exposure (AE off) until cleared with (0, 0); see LoficSaver.autoExposure. */
    external fun setCaptureExposure(exposureNs: Long, iso: Int)

    /** Rows the Long fills in the viewfinder, 0 until known: 3072 with the root module, 2304 without it (16:9). */
    external fun viewfinderRows(): Int

    /** [ByteArray long, ByteArray short, IntArray{width, rows, iso, matched}, LongArray{timestampNs, exposureNs},
     *  FloatArray neutral], or null when no pair came in time. */
    external fun waitPair(timeoutMs: Int): Array<Any>?

    // Rawr 17U fork, LOFIC multi-frame (native imaging/LoficStack.h): the pairs of one photo stacked into one.
    /**
     * With [depth] > 0, after a pair is taken the frames that follow it are kept (4 pairs at most) and [waitPair]
     * gives them in order with no [request] in between; [request] starts over. follow(0) ends it.
     */
    external fun follow(depth: Int)

    external fun stackBegin(width: Int, rows: Int)

    /** Adds a pair as [waitPair] gives it; the number of frames held. */
    external fun stackAdd(longBytes: ByteArray, shortBytes: ByteArray): Int

    /** Stacks the frames onto frame [reference]; the report for the log, or null when it could not be done. */
    external fun stackMerge(reference: Int, iso: Int, k: Float): String?

    /** Runs the parallel 2D guided Long+Short merge on the stacked (or single) pair; returns a log summary or null. */
    external fun stackPrepare(
        k: Float,
        iso: Int,
        neutral: FloatArray?,
        rampLo: Float,
        rampHi: Float,
        guided: Boolean
    ): String?

    /** Frames averaged per pixel over the picture. */
    external fun stackMeanFrames(): Float

    /** One merged row of the stacked pair (1.0 = k x 959); false when there is no stack. */
    external fun stackRow(y: Int, k: Float, rampLo: Float, rampHi: Float, out: FloatArray): Boolean

    external fun stackEnd()
}
