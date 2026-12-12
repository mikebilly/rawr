package com.rawr.camera.video

import android.content.Context
import android.media.MediaCodecList
import androidx.compose.runtime.mutableStateOf

/**
 * Rawr 17U fork: Settings > Video > Codec - HEVC (Rawr's encoder settings) or APV (Advanced Professional Video,
 * RFC 9924) on the phone's hardware APV encoder, 4:2:2 10-bit, intra-only. APV's bitrate is set in bits per pixel per
 * frame (1.0 to 6.0, 3.7 by default, about the rate APV records at through the camera app's encoder), so it follows the
 * frame size and rate, up to the most MediaFormat can ask for (2.1 Gb/s). Kept in its own
 * preferences (not in the settings backup), as the Photography Kit settings.
 */
object VideoCodecSettings {
    /** RAW: the sensor's frames, losslessly compressed, to a .rraw file (RawVideoRecorder); in testing. */
    /** Rawr 17U fork: DV - Dolby Vision 8.4 with the HDR HLG profile (HEVC with the encoder's Dolby Vision data). */
    enum class Codec(val label: String) { Hevc("HEVC"), Apv("APV"), DolbyVision("DV"), Raw("RAW") }

    private const val PREFS = "rawr_video_codec"
    const val APV_MAX_MBPS = 2100
    const val DEFAULT_BPP = 3.7f
    /** Below about 1 bit per pixel APV loses what it is for (Samsung's lower APV profile is about half the higher). */
    const val MIN_BPP = 1.0f
    const val MAX_BPP = 6.0f

    private val codecState = mutableStateOf(Codec.Hevc)
    private val apvBppState = mutableStateOf(DEFAULT_BPP)
    @Volatile private var hardwareApv: Boolean? = null
    @Volatile private var hardwareDolbyVision: Boolean? = null

    val codec: Codec get() = codecState.value
    /** APV bits per pixel per frame: the bitrate follows the frame size and rate (DEFAULT_BPP ~ 4K60 1.84 Gb/s). */
    val apvBpp: Float get() = apvBppState.value
    /** APV is used only where the phone has a hardware APV encoder. */
    fun apv(): Boolean = codec == Codec.Apv && hasHardwareApvEncoder()
    /** Rawr 17U fork: Dolby Vision is asked for; the recorder uses it with the HDR HLG profile only (else HEVC). */
    fun dolbyVision(): Boolean = codec == Codec.DolbyVision && hasHardwareDolbyVisionEncoder()

    fun load(context: Context) {
        val p = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        codecState.value = Codec.entries.firstOrNull { it.name == p.getString("codec", null) } ?: Codec.Hevc
        apvBppState.value = p.getFloat("apv_bpp", DEFAULT_BPP).coerceIn(MIN_BPP, MAX_BPP)
    }

    /**
     * Rawr 17U fork: the formats the codec button's list offers. HDR10 and DV are HEVC with a picture: HDR10 is HEVC
     * with LOG on and a PQ profile, DV the DV codec with an HLG profile (CaptureViewModel sets the profile).
     */
    enum class Format(val label: String) { Hevc("HEVC"), Hdr10("HDR10"), DolbyVision("DV"), Apv("APV"), Raw("RAW") }

    /** A format picked in the list, with the one it replaced; CaptureViewModel applies the picture side. */
    data class FormatRequest(val format: Format, val from: Format, val nonce: Long)

    private val formatRequestState = mutableStateOf<FormatRequest?>(null)
    private val hdr10ActiveState = mutableStateOf(false)
    val formatRequest: FormatRequest? get() = formatRequestState.value
    /** HEVC with LOG on and a PQ profile (kept up to date by CaptureViewModel): shown as HDR10. */
    var hdr10Active: Boolean
        get() = hdr10ActiveState.value
        set(value) { hdr10ActiveState.value = value }

    /** The format in use, as the codec button shows it. */
    val format: Format get() = when (codec) {
        Codec.Hevc -> if (hdr10Active) Format.Hdr10 else Format.Hevc
        Codec.Apv -> Format.Apv
        Codec.DolbyVision -> Format.DolbyVision
        Codec.Raw -> Format.Raw
    }

    fun availableFormats(): List<Format> = Format.entries.filter {
        (it != Format.Apv || hasHardwareApvEncoder()) && (it != Format.DolbyVision || hasHardwareDolbyVisionEncoder())
    }

    /** Marks a request applied, so a later reader (a new CaptureViewModel) does not apply it again. */
    fun consumeFormatRequest(request: FormatRequest) {
        if (formatRequestState.value?.nonce == request.nonce) formatRequestState.value = null
    }

    fun requestFormat(context: Context, value: Format) {
        val from = format
        setCodec(context, when (value) {
            Format.Hevc, Format.Hdr10 -> Codec.Hevc
            Format.Apv -> Codec.Apv
            Format.DolbyVision -> Codec.DolbyVision
            Format.Raw -> Codec.Raw
        })
        formatRequestState.value = FormatRequest(value, from, System.nanoTime())
    }

    fun setCodec(context: Context, value: Codec) {
        codecState.value = value
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putString("codec", value.name).apply()
    }

    fun setApvBpp(context: Context, value: Float) {
        val v = (Math.round(value * 10) / 10f).coerceIn(MIN_BPP, MAX_BPP)
        apvBppState.value = v
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putFloat("apv_bpp", v).apply()
    }

    /** For the native recorder: bits per pixel per frame in hundredths. */
    fun apvBppHundredths(): Int = Math.round(apvBpp * 100)

    /** The APV bitrate a recording at [width]x[height] and [fps] asks for, in Mb/s (as HevcEncoderSetup). */
    fun apvMbps(width: Int, height: Int, fps: Int): Int =
        minOf(APV_MAX_MBPS.toLong(), (apvBpp.toDouble() * width * height * fps / 1e6).toLong()).toInt()

    /** The codecs this phone offers: APV only with a hardware APV encoder. */
    fun available(): List<Codec> = Codec.entries.filter {
        (it != Codec.Apv || hasHardwareApvEncoder()) && (it != Codec.DolbyVision || hasHardwareDolbyVisionEncoder())
    }

    fun hasHardwareDolbyVisionEncoder(): Boolean = hardwareDolbyVision ?: runCatching {
        MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.any {
            it.isEncoder && !it.isSoftwareOnly &&
                it.supportedTypes.any { type -> type.equals("video/dolby-vision", ignoreCase = true) }
        }
    }.getOrDefault(false).also { hardwareDolbyVision = it }

    fun hasHardwareApvEncoder(): Boolean = hardwareApv ?: runCatching {
        MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.any {
            it.isEncoder && !it.isSoftwareOnly && it.supportedTypes.any { type -> type.equals("video/apv", ignoreCase = true) }
        }
    }.getOrDefault(false).also { hardwareApv = it }
}
