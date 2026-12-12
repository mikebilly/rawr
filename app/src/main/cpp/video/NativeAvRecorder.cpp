#include "video/ApvLogMetadata.h"
#include "video/HevcLogMetadata.h"
#include "video/NativeAvRecorder.h"

#include <android/log.h>
#include <media/NdkMediaFormat.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

#include "video/HevcEncoderSetup.h"
#include "video/Mp4MetadataPatcher.h"
#include "video/VideoEncoderPrewarm.h"
#include "video/VideoEncoderPrewarmPolicy.h"

namespace rawrcam::video {
namespace {
constexpr char kTag[] = "RawrNativeVideo";

// The recording's encoder input, shared with VideoEncoderPrewarm so a prepared
// codec is only reused for exactly the same 4K/1080p window and encoder settings.
HevcVideoEncoderSpec encoderSpec(const NativeAvRecorder::Settings& settings) noexcept {
    HevcVideoEncoderSpec spec;
    spec.width = settings.width;
    spec.height = settings.height;
    spec.fps = settings.fps;
    spec.bitrate = settings.bitrate;
    spec.intraFrames = settings.intraFrames;
    spec.bitrateMode = settings.bitrateMode;
    spec.maxBFrames = settings.maxBFrames;
    spec.bitDepth = settings.bitDepth;
    // Rawr 17U fork: an APV recording takes a prepared APV encoder of the same size, rate and bitrate.
    spec.apv = settings.apv;
    if (settings.apv) spec.bitrate = static_cast<int>(settings.apvBitrate);
    // Rawr 17U fork: Dolby Vision (HLG) or HDR10 static metadata (PQ) on HEVC.
    if (!settings.apv && settings.log) {
        if (settings.dolbyVision && isHlgTransfer(settings.transfer.c_str())) spec.hdr = 2;
        else if (isPqTransfer(settings.transfer.c_str())) spec.hdr = 1;
    }
    return spec;
}

constexpr int kAacLcProfile = 2;
constexpr int kSampleRate = AudioInput::kSampleRate;
constexpr int kMaxAudioChannels = 2;
constexpr int kMonoFallbackBitrate = 128'000;

void requireMedia(media_status_t status, const char* operation) {
    if (status != AMEDIA_OK) throw std::runtime_error(std::string(operation) + " status=" + std::to_string(status));
}
int64_t clockNs(clockid_t which) noexcept {
    timespec ts{};
    clock_gettime(which, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}
}  // namespace

bool NativeAvRecorder::supportsTimestampPolicy(TimestampPolicy policy) noexcept {
    // The Vulkan encoder Surface generates PTS at presentation. Repeating a
    // frame needs a separate GPU present for each missing slot; rewriting
    // muxer PTS alone would desynchronize video and audio.
    return policy == TimestampPolicy::PreserveRealtime;
}

NativeAvRecorder::NativeAvRecorder(int outputFd, Settings settings) : outputFd_(outputFd), settings_(settings) {
    if (outputFd_ < 0 || settings_.width <= 0 || settings_.height <= 0 || (settings_.width & 1) != 0 ||
        (settings_.height & 1) != 0 || settings_.fps < 1 || settings_.fps > 240 || settings_.bitrate < 1'000'000 ||
        settings_.bitrate > 400'000'000 || settings_.intraFrames < 1 || settings_.intraFrames > 480 ||
        settings_.rotationDegrees % 90 != 0 || settings_.bitrateMode < -1 || settings_.bitrateMode > 2 ||
        settings_.maxBFrames < -1 || settings_.maxBFrames > 4 ||
        (settings_.audioChannels != 1 && settings_.audioChannels != 2) || settings_.audioBitrate < 64'000 ||
        (settings_.audioPcmBits != 0 && settings_.audioPcmBits != 16 && settings_.audioPcmBits != 24) ||
        settings_.audioBitrate > 512'000 || (settings_.bitDepth != 8 && settings_.bitDepth != 10) ||
        (settings_.log && settings_.bitDepth != 10) || !supportsTimestampPolicy(settings_.timestampPolicy))
        throw std::invalid_argument("invalid native recording settings");
}

NativeAvRecorder::~NativeAvRecorder() { (void)stop(); }

int64_t NativeAvRecorder::bootNs() noexcept { return clockNs(CLOCK_BOOTTIME); }

void NativeAvRecorder::configureVideo() {
    // A prepared encoder turns the shutter press into start() only: the pool built it while
    // the user was still framing the shot (debug.rawr.video_encoder_prewarm=1).
    const HevcVideoEncoderSpec spec = encoderSpec(settings_);
    if (settings_.apv) {
        // Rawr 17U fork: APV on the hardware encoder, prepared while framing when it can be.
        if (AMediaCodec* prepared = VideoEncoderPrewarm::instance().take(spec, &inputWindow_, &videoCodecName_)) {
            videoCodec_ = prepared;
            encoderPrewarm_ = "reused";
            __android_log_print(ANDROID_LOG_INFO, kTag, "VIDEO_ENCODER_APV prepared encoder reused");
            return;
        }
        encoderPrewarm_ = "missed";
        const HevcEncoderOpening opening = prepareApvEncoder(spec, settings_.apvBitrate);
        videoCodec_ = opening.codec;
        videoCodecName_ = opening.codecName;
        if (!videoCodec_) throw std::runtime_error("APV encoder unavailable");
        if (opening.configureStatus != AMEDIA_OK)
            throw std::runtime_error("configure APV 422-10 " + std::to_string(settings_.width) + "x" +
                                     std::to_string(settings_.height) + " at " + std::to_string(settings_.fps) +
                                     " fps on " + videoCodecName_ + " status=" + std::to_string(opening.configureStatus));
        requireMedia(AMediaCodec_createInputSurface(videoCodec_, &inputWindow_), "create APV input surface");
        if (!inputWindow_) throw std::runtime_error("APV input surface is null");
        requireMedia(AMediaCodec_start(videoCodec_), "start APV");
        return;
    }
    if (spec.hdr == 2) {
        // Rawr 17U fork: Dolby Vision 8.4. Anything refused (no encoder, configure, surface, start) records the same
        // HLG picture as plain HEVC instead.
        // A Dolby Vision encoder prepared while framing (VideoEncoderPrewarm): the shutter press only starts it.
        if (AMediaCodec* prepared = VideoEncoderPrewarm::instance().take(spec, &inputWindow_, &videoCodecName_)) {
            videoCodec_ = prepared;
            dvActive_ = true;
            encoderPrewarm_ = "dv-reused";
            __android_log_print(ANDROID_LOG_INFO, kTag, "VIDEO_DV active codec=%s %dx%d@%d prepared", videoCodecName_.c_str(),
                                settings_.width, settings_.height, settings_.fps);
            return;
        }
        encoderPrewarm_ = "dv";
        HevcEncoderOpening dv = prepareDolbyVisionEncoder(spec);
        ANativeWindow* window = nullptr;
        if (dv.codec && dv.configureStatus == AMEDIA_OK &&
            AMediaCodec_createInputSurface(dv.codec, &window) == AMEDIA_OK && window &&
            AMediaCodec_start(dv.codec) == AMEDIA_OK) {
            videoCodec_ = dv.codec;
            videoCodecName_ = dv.codecName;
            inputWindow_ = window;
            dvActive_ = true;
            __android_log_print(ANDROID_LOG_INFO, kTag, "VIDEO_DV active codec=%s %dx%d@%d", dv.codecName.c_str(),
                                settings_.width, settings_.height, settings_.fps);
            return;
        }
        __android_log_print(ANDROID_LOG_WARN, kTag, "VIDEO_DV_FALLBACK codec=%s status=%d surface=%d: HEVC HLG",
                            dv.codecName.c_str(), int(dv.configureStatus), window ? 1 : 0);
        if (window) ANativeWindow_release(window);
        if (dv.codec) (void)AMediaCodec_delete(dv.codec);
    }
    HevcVideoEncoderSpec hevcSpec = spec;
    if (hevcSpec.hdr == 2) hevcSpec.hdr = 0;
    if (AMediaCodec* prepared = VideoEncoderPrewarm::instance().take(hevcSpec, &inputWindow_, &videoCodecName_)) {
        videoCodec_ = prepared;
        encoderPrewarm_ = "reused";
        return;
    }
    encoderPrewarm_ = VideoEncoderPrewarm::instance().enabled() ? "missed" : "off";
    const HevcEncoderOpening opening = prepareHevcEncoder(hevcSpec);
    videoCodec_ = opening.codec;
    videoCodecName_ = opening.codecName;
    hdr10Active_ = opening.hdr10;
    if (!videoCodec_) throw std::runtime_error("HEVC encoder unavailable");
    if (opening.configureStatus != AMEDIA_OK)
        throw std::runtime_error(std::string("configure HEVC ") + (settings_.bitDepth == 8 ? "Main " : "Main10 ") +
                                 std::to_string(settings_.width) + "x" + std::to_string(settings_.height) + " at " +
                                 std::to_string(settings_.fps) + " fps on " + videoCodecName_ +
                                 " status=" + std::to_string(opening.configureStatus));
    requireMedia(AMediaCodec_createInputSurface(videoCodec_, &inputWindow_), "create HEVC input surface");
    if (!inputWindow_) throw std::runtime_error("HEVC input surface is null");
    requireMedia(AMediaCodec_start(videoCodec_), "start HEVC");
}
void NativeAvRecorder::configureAudio() {
    const int requestedChannels = settings_.audioChannels;
    // Reuses the meter's running stream; a stereo stream is downmixed for a mono request.
    AudioInput::Config config;
    config.channels = requestedChannels;
    config.preset = settings_.audioPreset;
    config.deviceId = settings_.audioDeviceId;
    audioInput_ = AudioInput::acquire(config);
    audioInput_->setProcessing(settings_.audioGainDb, settings_.audioLowCutHz);
    // A stream already open for the meter keeps its preset; report what was recorded.
    actualAudioPreset_ = audioInput_->config().preset;
    actualAudioChannels_ = std::min(requestedChannels, audioInput_->channels());
    audioFallback_ = (actualAudioChannels_ != requestedChannels);
    // Agreed policy: mono fallback steps down to 128k even if stereo asked for 192k.
    actualAudioBitrate_ =
        audioFallback_ ? std::min(settings_.audioBitrate, kMonoFallbackBitrate) : settings_.audioBitrate;

    if (settings_.audioPcmBits > 0) {
        // Uncompressed: blocks go straight to the muxer; there is no encoder format to wait for.
        actualAudioBitrate_ = kSampleRate * actualAudioChannels_ * settings_.audioPcmBits;
        MovMuxer::Audio audio;
        audio.codec = MovMuxer::Audio::Codec::Pcm;
        audio.sampleRate = kSampleRate;
        audio.channels = actualAudioChannels_;
        audio.bitsPerSample = settings_.audioPcmBits;
        std::lock_guard<std::mutex> lock(muxerMutex_);
        muxer_->setAudio(audio);
        return;
    }
    audioCodec_ = AMediaCodec_createEncoderByType("audio/mp4a-latm");
    if (!audioCodec_) throw std::runtime_error("AAC encoder unavailable");
    AMediaFormat* format = AMediaFormat_new();
    if (!format) throw std::runtime_error("audio format allocation failed");
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, kSampleRate);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, actualAudioChannels_);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_AAC_PROFILE, kAacLcProfile);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, actualAudioBitrate_);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, AudioInput::kReadFrames * actualAudioChannels_ * 2);
    const media_status_t configured =
        AMediaCodec_configure(audioCodec_, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(format);
    requireMedia(configured, "configure AAC");
    requireMedia(AMediaCodec_start(audioCodec_), "start AAC");
}

void NativeAvRecorder::start() {
    if (started_) throw std::runtime_error("recording already started");
    originBootUs_ = bootNs() / 1'000;
    monotonicToBootUs_ = (bootNs() - clockNs(CLOCK_MONOTONIC)) / 1'000;
    try {
        // Best effort: without an index the recording still works, it just cannot be recovered.
        const int indexFd = settings_.indexPath.empty()
                                ? -1
                                : open(settings_.indexPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0600);
        muxer_ = std::make_unique<MovMuxer>(
            outputFd_, settings_.audioPcmBits > 0 ? MovMuxer::Brand::QuickTime : MovMuxer::Brand::Mp4,
            indexFd, settings_.location, settings_.captureTime);
        configureVideo();
        configureAudio();
        started_ = true;
        audioRunning_.store(true);
        videoThread_ = std::thread([this] { drainVideo(); });
        audioInput_->setSink({[this](const AudioInput::Block& block) { onAudioBlock(block); },
                              [this](const std::string& error) { setFailure(error); }});
    } catch (...) {
        audioRunning_.store(false);
        stopRequested_.store(true);
        if (audioInput_) audioInput_->setSink({});
        if (videoThread_.joinable() && videoCodec_) (void)AMediaCodec_signalEndOfInputStream(videoCodec_);
        cleanup();
        throw;
    }
}

void NativeAvRecorder::setFailure(const std::string& message) noexcept {
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        if (failure_.empty()) failure_ = message;
    }
    __android_log_print(ANDROID_LOG_ERROR, kTag, "%s", message.c_str());
}

void NativeAvRecorder::setFormat(Track track, AMediaFormat* format) {
    if (!format) throw std::runtime_error("encoder output format missing");
    if (track == Track::Video && hevcLogRewrite()) {
        int32_t profile = 0;
        // 4096: Main10 HDR10 (PQ with static metadata, Rawr 17U fork).
        if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_PROFILE, &profile) && profile != kHevcMain10Profile &&
            profile != 4096)
            throw std::runtime_error("LOG encoder did not produce HEVC Main10");
        void* csd = nullptr;
        size_t size = 0;
        if (!AMediaFormat_getBuffer(format, "csd-0", &csd, &size))
            throw std::runtime_error("LOG encoder output missing HEVC codec configuration");
        const auto patched = logHevcAccessUnit(static_cast<const uint8_t*>(csd), size, true, logColour());
        AMediaFormat_setBuffer(format, "csd-0", patched.data(), patched.size());
    }
    if (track == Track::Video && !settings_.apv) {
        void* csd = nullptr;
        size_t size = 0;
        if (AMediaFormat_getBuffer(format, "csd-0", &csd, &size))
            frameTypes_.setCodecConfig(static_cast<const uint8_t*>(csd), size);
    }
    const auto int32 = [format](const char* key, int32_t fallback) {
        int32_t value = 0;
        return AMediaFormat_getInt32(format, key, &value) ? value : fallback;
    };
    void* csd = nullptr;
    size_t csdSize = 0;
    if (!AMediaFormat_getBuffer(format, "csd-0", &csd, &csdSize) || !csd || csdSize == 0)
        throw std::runtime_error("encoder output format missing csd-0");
    const auto* config = static_cast<const uint8_t*>(csd);
    std::lock_guard<std::mutex> lock(muxerMutex_);
    if (track == Track::Video) {
        if (muxer_->hasVideo()) throw std::runtime_error("duplicate encoder output format");
        MovMuxer::Video video;
        video.annexBConfig.assign(config, config + csdSize);
        video.width = settings_.width;
        video.height = settings_.height;
        video.fps = settings_.fps;
        video.rotationDegrees = (settings_.rotationDegrees + 360) % 360;
        // As configured in configureVideo(); LOG signalling is rewritten by the metadata patcher.
        video.colorStandard = int32(AMEDIAFORMAT_KEY_COLOR_STANDARD, 1);
        video.colorTransfer = int32(AMEDIAFORMAT_KEY_COLOR_TRANSFER, 3);
        video.colorRange = int32(AMEDIAFORMAT_KEY_COLOR_RANGE, 2);
        // Rawr 17U fork: APV keeps its csd-0 (the APVDecoderConfigurationRecord) as is. LOG: the HEVC path rewrites
        // the SPS to unspecified primaries and transfer with the BT.709 matrix; APV says the same in its colr box.
        video.apv = settings_.apv;
        if (settings_.apv && settings_.log) {
            const LogColour colour = logColour();
            if (apvLogConfigInPlace(video.annexBConfig.data(), video.annexBConfig.size(), colour.primaries,
                                    colour.transfer, colour.matrix) == 0)
                __android_log_print(ANDROID_LOG_WARN, kTag, "VIDEO_APV_LOG_COLOR config record not rewritten");
            const bool hlg = colour.transfer == kHlgColour.transfer;
            const bool pq = colour.transfer == kPqColour.transfer;
            video.colorStandard = hlg || pq ? 6 : MovMuxer::kColorUnspecifiedBt709Matrix;  // 6: BT.2020 (matrix too)
            video.colorTransfer = hlg ? 7 : pq ? 6 : 0;  // 7: HLG, 6: ST 2084
        }
        // Rawr 17U fork: Dolby Vision 8.4 ('dvvC' next to 'hvcC'; colr from the encoder's BT.2020/HLG keys) and the
        // HDR10 static metadata boxes for PQ.
        video.dolbyVision = dvActive_;
        if (dvActive_ || hdr10Active_) {
            // As configured: BT.2020 (primaries and matrix), HLG (Dolby Vision) or ST 2084 (HDR10), limited range.
            video.colorStandard = 6;
            video.colorTransfer = dvActive_ ? 7 : 6;
            video.colorRange = 2;
        }
        video.hdr10Static = !settings_.apv && settings_.log && isPqTransfer(settings_.transfer.c_str());
        muxer_->setVideo(video);
    } else {
        if (muxer_->hasAudio()) throw std::runtime_error("duplicate encoder output format");
        MovMuxer::Audio audio;
        audio.aacConfig.assign(config, config + csdSize);
        audio.sampleRate = int32(AMEDIAFORMAT_KEY_SAMPLE_RATE, kSampleRate);
        audio.channels = int32(AMEDIAFORMAT_KEY_CHANNEL_COUNT, actualAudioChannels_);
        audio.bitrate = actualAudioBitrate_;
        muxer_->setAudio(audio);
    }
}

void NativeAvRecorder::writeSample(Track track, const uint8_t* data, size_t capacity, const AMediaCodecBufferInfo& info,
                                   int64_t presentationTimeUs) {
    if (info.size <= 0 || (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0) return;
    if (!data || info.offset < 0 || static_cast<size_t>(info.offset) + static_cast<size_t>(info.size) > capacity)
        throw std::runtime_error("encoded buffer bounds invalid");
    AMediaCodecBufferInfo sample = info;
    sample.presentationTimeUs = std::max<int64_t>(0, presentationTimeUs - originBootUs_);
    std::vector<uint8_t> patched;
    if (track == Track::Video && hevcLogRewrite()) {
        patched = logHevcAccessUnit(data + info.offset, static_cast<size_t>(info.size), false, logColour());
        if (patched.size() > INT32_MAX) throw std::runtime_error("LOG sample too large");
        data = patched.data();
        sample.offset = 0;
        sample.size = static_cast<int32_t>(patched.size());
    }
    if (track == Track::Video && settings_.log && settings_.apv) {
        // Rawr 17U fork: APV LOG frames say unspecified primaries/transfer, as the HEVC SPS rewrite does. On a copy:
        // the encoder's output buffer can be mapped read-only (vivo X300 Ultra: writing it in place was a SIGSEGV,
        // SEGV_ACCERR, on the first LOG frame). One reused buffer; a ~4 MB memcpy per frame.
        apvScratch_.assign(data + info.offset, data + info.offset + info.size);
        if (apvLogAccessUnitInPlace(apvScratch_.data(), apvScratch_.size(), logColour().primaries,
                                    logColour().transfer, logColour().matrix) == 0 && !apvLogWarned_) {
            apvLogWarned_ = true;
            __android_log_print(ANDROID_LOG_WARN, kTag, "VIDEO_APV_LOG_COLOR not rewritten (no frame header found)");
        }
        data = apvScratch_.data();
        sample.offset = 0;
    }
    std::lock_guard<std::mutex> lock(muxerMutex_);
    // Each encoder reports its output format before its first sample.
    const uint8_t* bytes = data + sample.offset;
    if (track == Track::Video) {
        if (!muxer_->hasVideo()) throw std::runtime_error("HEVC sample before output format");
        muxer_->writeVideo(bytes, static_cast<size_t>(sample.size), sample.presentationTimeUs,
                           (sample.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0);
    } else {
        if (!muxer_->hasAudio()) throw std::runtime_error("AAC sample before output format");
        muxer_->writeAudio(bytes, static_cast<size_t>(sample.size), sample.presentationTimeUs);
    }
}

void NativeAvRecorder::drainVideo() noexcept {
    try {
        AMediaCodecBufferInfo info{};
        bool eos = false;
        int idleAfterStop = 0;
        while (!eos) {
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(videoCodec_, &info, 20'000);
            if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* format = AMediaCodec_getOutputFormat(videoCodec_);
                try {
                    setFormat(Track::Video, format);
                } catch (...) {
                    if (format) AMediaFormat_delete(format);
                    throw;
                }
                AMediaFormat_delete(format);
                continue;
            }
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER || index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
                if (stopRequested_.load() && ++idleAfterStop > 500) {
                    // Rawr 17U fork: the encoder went quiet after stop without its end-of-stream buffer (seen once
                    // on the 17U, 4K60 10-bit). Every frame it returned is in the file, so finish the MP4 and keep
                    // the clip instead of failing it (the clip used to stay hidden as .pending in DCIM).
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    eosTimedOut_ = true;
                    __android_log_print(ANDROID_LOG_WARN, kTag,
                                        "HEVC_EOS_TIMEOUT kept encoded=%llu bitDepth=%d fps=%d lastPtsUs=%lld waitedMs=%d",
                                        static_cast<unsigned long long>(encodedFrames_), settings_.bitDepth,
                                        settings_.fps, static_cast<long long>(lastVideoPtsUs_), idleAfterStop * 20);
                    break;
                }
                continue;
            }
            if (index < 0) throw std::runtime_error("HEVC dequeue failed: " + std::to_string(index));
            idleAfterStop = 0;
            eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            try {
                if (info.size > 0 && (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) == 0) {
                    size_t capacity = 0;
                    const uint8_t* data =
                        AMediaCodec_getOutputBuffer(videoCodec_, static_cast<size_t>(index), &capacity);
                    const int64_t bootPtsUs = info.presentationTimeUs + monotonicToBootUs_;
                    // Quantize to the selected fps grid so one short delta (startup
                    // burst, catch-up, jitter, B-frame reorder) cannot produce a
                    // bogus MediaInfo max (e.g. 200fps on a 24fps recording).
                    // Gaps survive as multiples of the frame duration.
                    int64_t snappedPtsUs = bootPtsUs;
                    if (firstVideoPtsUs_ >= 0 && settings_.fps > 0) {
                        const int64_t frameDurUs = 1'000'000LL / settings_.fps;
                        const int64_t slots = static_cast<int64_t>(std::llround(
                            static_cast<double>(bootPtsUs - firstVideoPtsUs_) / static_cast<double>(frameDurUs)));
                        snappedPtsUs = firstVideoPtsUs_ + std::max<int64_t>(0, slots) * frameDurUs;
                        if (lastSnappedVideoPtsUs_ >= 0 && snappedPtsUs <= lastSnappedVideoPtsUs_)
                            snappedPtsUs = lastSnappedVideoPtsUs_ + frameDurUs;
                    }
                    writeSample(Track::Video, data, capacity, info, snappedPtsUs);
                    const auto frameType = settings_.apv ? HevcFrameTypeParser::Type::I
                                                         : frameTypes_.classify(data + info.offset, static_cast<size_t>(info.size));
                    std::lock_guard<std::mutex> lock(statsMutex_);
                    if (frameType != HevcFrameTypeParser::Type::Unknown) {
                        const int slot = frameType == HevcFrameTypeParser::Type::I   ? 0
                                         : frameType == HevcFrameTypeParser::Type::P ? 1
                                                                                     : 2;
                        ++frameTypeCount_[slot];
                        frameTypeBytes_[slot] += static_cast<uint64_t>(info.size);
                        if (slot == 0) {
                            if (frameTypeCount_[0] > 1) lastGopFrames_ = framesSinceI_;
                            framesSinceI_ = 0;
                        }
                    }
                    ++framesSinceI_;
                    if (lastVideoPtsUs_ >= 0 && bootPtsUs > lastVideoPtsUs_) {
                        const int64_t deltaUs = bootPtsUs - lastVideoPtsUs_;
                        const int64_t missed = static_cast<int64_t>(std::llround(static_cast<double>(deltaUs) *
                                                                                 settings_.fps / 1'000'000.0)) -
                                               1;
                        if (missed > 0) encodedFrameGaps_ += static_cast<uint64_t>(missed);
                    }
                    if (firstVideoPtsUs_ < 0) {
                        firstVideoPtsUs_ = bootPtsUs;
                        snappedPtsUs = bootPtsUs;
                    }
                    lastVideoPtsUs_ = bootPtsUs;
                    lastSnappedVideoPtsUs_ = snappedPtsUs;
                    recentVideoPtsUs_.push_back(snappedPtsUs);
                    while (recentVideoPtsUs_.size() > 2 && recentVideoPtsUs_.front() < snappedPtsUs - 5'000'000)
                        recentVideoPtsUs_.pop_front();
                    const double latency = std::max(0.0, (bootNs() / 1'000.0 - bootPtsUs) / 1'000.0);
                    encoderLatencyMs_ = encodedFrames_ == 0 ? latency : encoderLatencyMs_ * 0.9 + latency * 0.1;
                    encoderLatencyPeak_.add(bootNs(), latency);
                    ++encodedFrames_;
                }
            } catch (...) {
                AMediaCodec_releaseOutputBuffer(videoCodec_, static_cast<size_t>(index), false);
                throw;
            }
            requireMedia(AMediaCodec_releaseOutputBuffer(videoCodec_, static_cast<size_t>(index), false),
                         "release HEVC output");
        }
    } catch (const std::exception& error) {
        setFailure(error.what());
    }
}

void NativeAvRecorder::drainAudio(bool untilEos) {
    AMediaCodecBufferInfo info{};
    const int64_t deadline = bootNs() + 3'000'000'000LL;
    do {
        const ssize_t index = AMediaCodec_dequeueOutputBuffer(audioCodec_, &info, untilEos ? 10'000 : 0);
        if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat* format = AMediaCodec_getOutputFormat(audioCodec_);
            try {
                setFormat(Track::Audio, format);
            } catch (...) {
                if (format) AMediaFormat_delete(format);
                throw;
            }
            AMediaFormat_delete(format);
            continue;
        }
        if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER || index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            if (!untilEos) return;
            continue;
        }
        if (index < 0) throw std::runtime_error("AAC dequeue failed: " + std::to_string(index));
        const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
        try {
            if (info.size > 0 && (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) == 0) {
                size_t capacity = 0;
                const uint8_t* data = AMediaCodec_getOutputBuffer(audioCodec_, static_cast<size_t>(index), &capacity);
                writeSample(Track::Audio, data, capacity, info, info.presentationTimeUs);
                std::lock_guard<std::mutex> lock(statsMutex_);
                if (firstAudioPtsUs_ < 0) firstAudioPtsUs_ = info.presentationTimeUs;
                lastAudioPtsUs_ = info.presentationTimeUs;
                ++encodedAudioPackets_;
            }
        } catch (...) {
            AMediaCodec_releaseOutputBuffer(audioCodec_, static_cast<size_t>(index), false);
            throw;
        }
        requireMedia(AMediaCodec_releaseOutputBuffer(audioCodec_, static_cast<size_t>(index), false),
                     "release AAC output");
        if (eos) return;
    } while (!untilEos || bootNs() < deadline);
    throw std::runtime_error("AAC EOS timeout");
}

void NativeAvRecorder::onAudioBlock(const AudioInput::Block& block) {
    if (!audioRunning_.load()) return;
    // Audio stops where the user stopped (markStop): the stabiliser look-ahead drain keeps the recorder running a
    // little longer to finish the video's last frames, and that tail must not outlast the video.
    int frames = block.frames;
    // (Not before any audio was written: a clip stopped that early would then have no audio track and fail.)
    const int64_t cutoffNs = audioCutoffBootNs_.load(std::memory_order_relaxed);
    if (cutoffNs > 0 && encodedAudioPacketsAtomic_.load(std::memory_order_relaxed)) {
        const int64_t allowed = (cutoffNs - block.firstFrameBootNs) * kSampleRate / 1'000'000'000LL;
        frames = static_cast<int>(std::clamp<int64_t>(allowed, 0, block.frames));
        if (frames <= 0) return;
    }
    try {
        const int inputChannels = audioInput_->channels();
        const int channels = actualAudioChannels_;
        // Recorded channel layout, downmixing a stereo stream for a mono request.
        const auto sampleAt = [&](int frame, int channel) {
            if (inputChannels == channels) return block.pcm[frame * channels + channel];
            return (block.pcm[frame * 2] + block.pcm[frame * 2 + 1]) * 0.5f;
        };
        std::array<int16_t, AudioInput::kReadFrames * kMaxAudioChannels> pcm16{};
        std::array<uint8_t, AudioInput::kReadFrames * kMaxAudioChannels * 3> packed{};
        long double squares = 0;
        int32_t peak = 0;
        const int64_t totalSamples = static_cast<int64_t>(frames) * channels;
        for (int frame = 0; frame < frames; ++frame) {
            for (int c = 0; c < channels; ++c) {
                const float x = sampleAt(frame, c);
                const size_t i = static_cast<size_t>(frame * channels + c);
                pcm16[i] = static_cast<int16_t>(std::clamp<long>(std::lrint(x * 32'768.0f), -32'768, 32'767));
                if (settings_.audioPcmBits == 24) {
                    const auto v = static_cast<int32_t>(std::clamp<long>(std::lrint(x * 8'388'608.0f), -8'388'608, 8'388'607));
                    packed[i * 3] = static_cast<uint8_t>(v);
                    packed[i * 3 + 1] = static_cast<uint8_t>(v >> 8);
                    packed[i * 3 + 2] = static_cast<uint8_t>(v >> 16);
                }
                const int32_t value = pcm16[i];
                squares += static_cast<long double>(value) * value;
                peak = std::max(peak, std::abs(value));
            }
        }
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            audioSamples_ += static_cast<uint64_t>(totalSamples);
            audioSumSquares_ += squares;
            audioPeak_ = static_cast<int16_t>(std::min<int32_t>(32'767, std::max<int32_t>(audioPeak_, peak)));
            audioXruns_ = audioInput_->xruns();
        }
        if (settings_.audioPcmBits > 0) {
            // Samples are already little-endian on Android; 24-bit is packed above.
            const uint8_t* bytes = settings_.audioPcmBits == 24 ? packed.data()
                                                                : reinterpret_cast<const uint8_t*>(pcm16.data());
            const size_t size = static_cast<size_t>(totalSamples) * static_cast<size_t>(settings_.audioPcmBits / 8);
            const int64_t ptsUs = std::max<int64_t>(0, block.firstFrameBootNs / 1'000 - originBootUs_);
            {
                std::lock_guard<std::mutex> lock(muxerMutex_);
                muxer_->writeAudio(bytes, size, ptsUs);
            }
            std::lock_guard<std::mutex> lock(statsMutex_);
            if (firstAudioPtsUs_ < 0) firstAudioPtsUs_ = block.firstFrameBootNs / 1'000;
            lastAudioPtsUs_ = block.firstFrameBootNs / 1'000;
            ++encodedAudioPackets_;
            encodedAudioPacketsAtomic_.store(true, std::memory_order_relaxed);
            return;
        }
        int consumed = 0;
        while (consumed < frames && audioRunning_.load()) {
            const ssize_t index = AMediaCodec_dequeueInputBuffer(audioCodec_, 10'000);
            if (index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                drainAudio(false);
                continue;
            }
            if (index < 0) throw std::runtime_error("AAC input dequeue failed: " + std::to_string(index));
            size_t capacity = 0;
            uint8_t* input = AMediaCodec_getInputBuffer(audioCodec_, static_cast<size_t>(index), &capacity);
            const int part = std::min<int>(
                frames - consumed, static_cast<int>(capacity / (sizeof(int16_t) * static_cast<size_t>(channels))));
            if (!input || part <= 0) throw std::runtime_error("AAC input buffer unavailable");
            std::memcpy(input, pcm16.data() + static_cast<size_t>(consumed) * static_cast<size_t>(channels),
                        static_cast<size_t>(part) * static_cast<size_t>(channels) * sizeof(int16_t));
            const int64_t ptsUs = (block.firstFrameBootNs + consumed * 1'000'000'000LL / kSampleRate) / 1'000;
            requireMedia(AMediaCodec_queueInputBuffer(
                             audioCodec_, static_cast<size_t>(index), 0,
                             static_cast<size_t>(part) * static_cast<size_t>(channels) * sizeof(int16_t),
                             static_cast<uint64_t>(std::max<int64_t>(0, ptsUs)), 0),
                         "queue AAC PCM");
            consumed += part;
            encodedAudioPacketsAtomic_.store(true, std::memory_order_relaxed);
            audioEndUs_ = (block.firstFrameBootNs + consumed * 1'000'000'000LL / kSampleRate) / 1'000;
            drainAudio(false);
        }
    } catch (const std::exception& error) {
        audioRunning_.store(false);
        setFailure(error.what());
    }
}

// Runs on the stopping thread after the sink is detached, so no block is in flight.
void NativeAvRecorder::finishAudio() noexcept {
    if (!audioCodec_) return;
    try {
        for (;;) {
            const ssize_t index = AMediaCodec_dequeueInputBuffer(audioCodec_, 10'000);
            if (index >= 0) {
                requireMedia(AMediaCodec_queueInputBuffer(audioCodec_, static_cast<size_t>(index), 0, 0,
                                                          static_cast<uint64_t>(std::max<int64_t>(0, audioEndUs_)),
                                                          AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM),
                             "queue AAC EOS");
                break;
            }
            if (index != AMEDIACODEC_INFO_TRY_AGAIN_LATER)
                throw std::runtime_error("AAC EOS input dequeue failed: " + std::to_string(index));
            drainAudio(false);
        }
        drainAudio(true);
    } catch (const std::exception& error) {
        setFailure(error.what());
    }
}

bool NativeAvRecorder::stop() noexcept {
    if (!started_) {
        cleanup();
        return false;
    }
    started_ = false;
    if (audioInput_) audioInput_->setSink({});
    audioRunning_.store(false);
    finishAudio();
    stopRequested_.store(true);
    if (videoCodec_) {
        const media_status_t status = AMediaCodec_signalEndOfInputStream(videoCodec_);
        if (status != AMEDIA_OK) setFailure("signal HEVC EOS failed: " + std::to_string(status));
    }
    if (videoThread_.joinable()) videoThread_.join();
    bool finalized = false;
    {
        std::lock_guard<std::mutex> lock(muxerMutex_);
        try {
            if (!muxer_) throw std::runtime_error("MP4 tracks were not initialized");
            muxer_->finish();
            finalized = true;
        } catch (const std::exception& error) {
            setFailure(std::string("finalize MP4 failed: ") + error.what());
        }
    }
    // Device tags are best effort. LOG colour signalling must succeed before publication.
    if (finalized && outputFd_ >= 0 && (settings_.log || !settings_.deviceMake.empty() || !settings_.deviceModel.empty())) {
        std::string error;
        const bool patched = patchMp4DeviceMetadata(
            outputFd_, {settings_.deviceMake, settings_.deviceModel, settings_.software, settings_.renderProfile,
                        settings_.gamut, settings_.transfer, std::to_string(settings_.bitDepth),
                        hevcLogRewrite() || (settings_.log && settings_.apv)}, &error);
        if (!patched && (hevcLogRewrite() || (settings_.log && settings_.apv))) setFailure("LOG metadata finalization failed: " + error);
        std::lock_guard<std::mutex> lock(statsMutex_);
        metadataStatus_ = patched ? "written" : "failed: " + error;
        if (!patched) __android_log_print(ANDROID_LOG_WARN, kTag, "MP4_METADATA_SKIPPED %s", error.c_str());
    }
    if (outputFd_ >= 0) (void)fsync(outputFd_);
    bool valid = false;
    {
        std::lock_guard<std::mutex> lock(statsMutex_);
        valid = failure_.empty() && encodedFrames_ > 0 && encodedAudioPackets_ > 0;
    }
    cleanup();
    return valid;
}

void NativeAvRecorder::cleanup() noexcept {
    // This recorder no longer holds an encoder: the pool may warm one again.
    VideoEncoderPrewarm::instance().setRecordingActive(false);
    audioRunning_.store(false);
    if (audioInput_) {
        audioInput_->setSink({});
        audioInput_.reset();
    }
    if (videoThread_.joinable()) videoThread_.join();
    if (audioCodec_) {
        (void)AMediaCodec_stop(audioCodec_);
        (void)AMediaCodec_delete(audioCodec_);
        audioCodec_ = nullptr;
    }
    if (videoCodec_) {
        (void)AMediaCodec_stop(videoCodec_);
        (void)AMediaCodec_delete(videoCodec_);
        videoCodec_ = nullptr;
    }
    if (inputWindow_) {
        ANativeWindow_release(inputWindow_);
        inputWindow_ = nullptr;
    }
    muxer_.reset();
    if (outputFd_ >= 0) {
        close(outputFd_);
        outputFd_ = -1;
    }
}

std::string NativeAvRecorder::escaped(const std::string& value) {
    std::string out;
    for (char ch : value) {
        if (ch == '"' || ch == '\\') out.push_back('\\');
        if (static_cast<unsigned char>(ch) >= 0x20) out.push_back(ch);
    }
    return out;
}

std::string NativeAvRecorder::statsJson() const {
    std::lock_guard<std::mutex> lock(statsMutex_);
    const char* policyName =
        settings_.timestampPolicy == TimestampPolicy::FixedCadenceRepeat ? "FIXED_CADENCE_REPEAT" : "REALTIME";
    const double currentFps = recentVideoPtsUs_.size() > 1 && recentVideoPtsUs_.back() > recentVideoPtsUs_.front()
                                  ? (recentVideoPtsUs_.size() - 1) * 1'000'000.0 /
                                        static_cast<double>(recentVideoPtsUs_.back() - recentVideoPtsUs_.front())
                                  : 0.0;
    const int64_t slots = firstVideoPtsUs_ >= 0 && lastVideoPtsUs_ >= firstVideoPtsUs_
                              ? 1 + (lastVideoPtsUs_ - firstVideoPtsUs_) * settings_.fps / 1'000'000
                              : 0;
    const uint64_t targetDeficit = slots > static_cast<int64_t>(encodedFrames_)
                                       ? static_cast<uint64_t>(slots - static_cast<int64_t>(encodedFrames_))
                                       : 0;
    cumulativeTargetDeficit_ = std::max(cumulativeTargetDeficit_, targetDeficit);
    const double rms = audioSamples_ == 0 ? 0.0 : std::sqrt(static_cast<double>(audioSumSquares_ / audioSamples_));
    const auto avgKb = [this](int slot) {
        return frameTypeCount_[slot] == 0 ? 0.0 : frameTypeBytes_[slot] / 1024.0 / frameTypeCount_[slot];
    };
    const double audioRmsDbfs = rms <= 0.0 ? -120.0 : 20.0 * std::log10(rms / 32768.0);
    return std::string("{\"videoCodec\":\"") + escaped(videoCodecName_) + "\",\"encoderPrewarm\":\"" + encoderPrewarm_ +
           "\",\"width\":" + std::to_string(settings_.width) + ",\"height\":" + std::to_string(settings_.height) +
           ",\"requestedFps\":" + std::to_string(settings_.fps) + ",\"bitrate\":" + std::to_string(settings_.bitrate) +
           ",\"intraFrames\":" + std::to_string(settings_.intraFrames) +
           ",\"bitrateMode\":" + std::to_string(settings_.bitrateMode) +
           ",\"maxBFrames\":" + std::to_string(settings_.maxBFrames) +
           ",\"bitDepth\":" + std::to_string(settings_.bitDepth) +
           ",\"audioChannelsRequested\":" + std::to_string(settings_.audioChannels) + ",\"audioChannelsActual\":" +
           std::to_string(actualAudioChannels_ > 0 ? actualAudioChannels_ : settings_.audioChannels) +
           ",\"audioBitrateRequested\":" + std::to_string(settings_.audioBitrate) + ",\"audioBitrateActual\":" +
           std::to_string(actualAudioBitrate_ > 0 ? actualAudioBitrate_ : settings_.audioBitrate) +
           ",\"audioPreset\":" + std::to_string(settings_.audioPreset) +
           ",\"audioPresetActual\":" + std::to_string(actualAudioPreset_) +
           ",\"audioDeviceId\":" + std::to_string(settings_.audioDeviceId) +
           ",\"audioGainDb\":" + std::to_string(settings_.audioGainDb) +
           ",\"audioLowCutHz\":" + std::to_string(settings_.audioLowCutHz) +
           ",\"audioPcmBits\":" + std::to_string(settings_.audioPcmBits) +
           ",\"audioFallback\":" + (audioFallback_ ? "true" : "false") + ",\"timestampPolicy\":\"" + policyName +
           "\",\"videoTimestampSource\":\"encoder_surface_grid_snapped\"" +
           ",\"encodedFrames\":" + std::to_string(encodedFrames_) +
           ",\"encodedAudioPackets\":" + std::to_string(encodedAudioPackets_) +
           ",\"currentFps\":" + std::to_string(currentFps) +
           ",\"targetFrameShortfall\":" + std::to_string(cumulativeTargetDeficit_) +
           ",\"encodedFrameGaps\":" + std::to_string(encodedFrameGaps_) +
           ",\"iFrames\":" + std::to_string(frameTypeCount_[0]) + ",\"pFrames\":" + std::to_string(frameTypeCount_[1]) +
           ",\"bFrames\":" + std::to_string(frameTypeCount_[2]) + ",\"avgIKb\":" + std::to_string(avgKb(0)) +
           ",\"avgPKb\":" + std::to_string(avgKb(1)) + ",\"avgBKb\":" + std::to_string(avgKb(2)) +
           ",\"actualGop\":" + std::to_string(lastGopFrames_) +
           ",\"encoderLatencyMs\":" + std::to_string(encoderLatencyMs_) +
           ",\"encoderLatencyPeakMs\":" + std::to_string(encoderLatencyPeak_.peak(bootNs())) +
           ",\"encoderLatencyMaxMs\":" + std::to_string(encoderLatencyPeak_.max()) +
           ",\"firstVideoPtsUs\":" + std::to_string(firstVideoPtsUs_) +
           ",\"lastVideoPtsUs\":" + std::to_string(lastVideoPtsUs_) +
           // The last frame's time as written to the file (on the fps grid); with lastVideoPtsUs it gives the
           // ratio between the file's clock and real time (Gyroflow log retiming).
           ",\"lastFileVideoPtsUs\":" + std::to_string(lastSnappedVideoPtsUs_) +
           ",\"firstAudioPtsUs\":" + std::to_string(firstAudioPtsUs_) +
           ",\"lastAudioPtsUs\":" + std::to_string(lastAudioPtsUs_) +
           ",\"audioRmsDbfs\":" + std::to_string(audioRmsDbfs) + ",\"audioPeak\":" + std::to_string(audioPeak_) +
           ",\"audioXruns\":" + std::to_string(audioXruns_) + ",\"metadata\":\"" + escaped(metadataStatus_) +
           "\",\"eosTimeout\":" + std::string(eosTimedOut_ ? "true" : "false") +
           ",\"failure\":\"" + escaped(failure_) + "\"}";
}

}  // namespace rawrcam::video