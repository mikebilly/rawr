#pragma once

#include "video/HevcLogMetadata.h"
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "diagnostics/timing/RecentPeak.h"
#include "video/AudioInput.h"
#include "video/HevcFrameType.h"
#include "video/MovMuxer.h"

namespace rawrcam::video {

// Shares the video-mode microphone (AudioInput), owns both hardware encoders, their drain threads, and the
// muxer. The UI hands over one MediaStore fd and the resulting encoder Surface.
class NativeAvRecorder final {
public:
    enum class TimestampPolicy : int {
        PreserveRealtime = 0,
        FixedCadenceRepeat = 1,
    };

    [[nodiscard]] static bool supportsTimestampPolicy(TimestampPolicy policy) noexcept;

    struct Settings {
        int width = 1920;
        int height = 1080;
        int fps = 30;
        int bitrate = 12'000'000;
        // Frames between I-frames; 1 = all-intra.
        int intraFrames = 30;
        int rotationDegrees = 0;
        int bitrateMode = 2;
        int maxBFrames = -1;
        int audioChannels = 2;
        int audioBitrate = 192'000;
        // AAUDIO_INPUT_PRESET_*, AudioDeviceInfo id (0 = system routing), digital gain, high-pass corner (0 = off).
        int audioPreset = AAUDIO_INPUT_PRESET_CAMCORDER;
        int audioDeviceId = 0;
        float audioGainDb = 0.0f;
        int audioLowCutHz = 0;
        // 0 = AAC in MP4; 16 or 24 = little-endian PCM in QuickTime MOV.
        int audioPcmBits = 0;
        // 8 = HEVC Main, 10 = HEVC Main10.
        int bitDepth = 10;
        // Written into the finished MP4 (moov/udta and mdta keys).
        std::string deviceMake;
        std::string deviceModel;
        std::string software;
        std::string renderProfile;
        std::string gamut;
        std::string transfer;
        // Sample index for recovering an interrupted recording; empty = none.
        std::string indexPath;
        std::optional<MovMuxer::Location> location;
        std::optional<MovMuxer::CaptureTime> captureTime;
        bool log = false;
        // Rawr 17U fork: APV instead of HEVC (debug.rawr.video_codec=apv), at apvBitrate bits/s.
        bool apv = false;
        int64_t apvBitrate = 0;
        // Rawr 17U fork: Dolby Vision 8.4 on the hardware Dolby Vision encoder (HLG profile only; HEVC if refused).
        bool dolbyVision = false;
        TimestampPolicy timestampPolicy = TimestampPolicy::PreserveRealtime;
    };

    NativeAvRecorder(int outputFd, Settings settings);
    ~NativeAvRecorder();
    NativeAvRecorder(const NativeAvRecorder&) = delete;
    NativeAvRecorder& operator=(const NativeAvRecorder&) = delete;

    void start();
    bool stop() noexcept;
    // The user stopped at bootNs (CLOCK_BOOTTIME): audio after it is not recorded, even though stop() comes later.
    void markStop(int64_t bootNs) noexcept { audioCutoffBootNs_.store(bootNs, std::memory_order_relaxed); }
    [[nodiscard]] ANativeWindow* inputWindow() const noexcept { return inputWindow_; }
    [[nodiscard]] std::string statsJson() const;

private:
    enum class Track { Video, Audio };
    void configureVideo();
    void configureAudio();
    void drainVideo() noexcept;
    void onAudioBlock(const AudioInput::Block& block);
    void finishAudio() noexcept;
    void drainAudio(bool untilEos);
    void setFormat(Track track, AMediaFormat* format);
    void writeSample(Track track, const uint8_t* data, size_t capacity,
                     const AMediaCodecBufferInfo& info, int64_t presentationTimeUs);
    void setFailure(const std::string& message) noexcept;
    void cleanup() noexcept;
    [[nodiscard]] static int64_t bootNs() noexcept;
    [[nodiscard]] static std::string escaped(const std::string& value);

    int outputFd_ = -1;
    Settings settings_{};
    int actualAudioChannels_ = 0;
    int actualAudioBitrate_ = 0;
    int actualAudioPreset_ = -1;
    bool audioFallback_ = false;
    int64_t originBootUs_ = 0;
    int64_t monotonicToBootUs_ = 0;
    AMediaCodec* videoCodec_ = nullptr;
    std::string videoCodecName_;
    // "reused" when VideoEncoderPrewarm supplied the codec, else "missed"/"off".
    std::string encoderPrewarm_ = "off";
    AMediaCodec* audioCodec_ = nullptr;
    ANativeWindow* inputWindow_ = nullptr;
    std::shared_ptr<AudioInput> audioInput_;
    // Next audio PTS after the last queued block; the AAC EOS timestamp.
    int64_t audioEndUs_ = 0;
    std::unique_ptr<MovMuxer> muxer_;
    std::thread videoThread_;
    std::atomic<bool> audioRunning_{false};
    std::atomic<int64_t> audioCutoffBootNs_{0};
    std::atomic<bool> encodedAudioPacketsAtomic_{false};  // some audio reached the encoder or file
    std::atomic<bool> stopRequested_{false};
    bool started_ = false;
    mutable std::mutex muxerMutex_;
    mutable std::mutex statsMutex_;
    std::string failure_;
    bool eosTimedOut_ = false;  // Rawr 17U fork: stop ended without the encoder's EOS; clip kept
    std::string metadataStatus_ = "pending";
    uint64_t encodedFrames_ = 0;
    uint64_t encodedAudioPackets_ = 0;
    int64_t firstVideoPtsUs_ = -1;
    int64_t lastVideoPtsUs_ = -1;
    int64_t lastSnappedVideoPtsUs_ = -1;
    int64_t firstAudioPtsUs_ = -1;
    int64_t lastAudioPtsUs_ = -1;
    // Sensor capture to encoded output when frames carry sensor timestamps.
    double encoderLatencyMs_ = 0.0;
    rawrcam::diagnostics::RecentPeak encoderLatencyPeak_;
    std::deque<int64_t> recentVideoPtsUs_;
    mutable uint64_t cumulativeTargetDeficit_ = 0;
    uint64_t encodedFrameGaps_ = 0;
    // Encoded frame structure, from slice headers: index 0 = I, 1 = P, 2 = B.
    HevcFrameTypeParser frameTypes_;
    uint64_t frameTypeCount_[3] = {};
    uint64_t frameTypeBytes_[3] = {};
    uint64_t framesSinceI_ = 0;
    uint64_t lastGopFrames_ = 0;
    uint64_t audioSamples_ = 0;
    long double audioSumSquares_ = 0;
    int16_t audioPeak_ = 0;
    int32_t audioXruns_ = 0;
    bool apvLogWarned_ = false;
    // Rawr 17U fork: the Dolby Vision encoder is recording (its SPS already says BT.2020/HLG: no LOG rewrite).
    bool dvActive_ = false;
    // Rawr 17U fork: the HEVC encoder took Main10 HDR10 (PQ): its SPS already says BT.2020/PQ, and the LOG SPS
    // rewrite refuses it (hdrdv1: "invalid or unsupported HEVC LOG metadata" on its first frame).
    bool hdr10Active_ = false;
    // HEVC with the LOG colour rewrite (LOG, HLG and PQ on HEVC; not APV, Dolby Vision or HDR10).
    [[nodiscard]] bool hevcLogRewrite() const noexcept {
        return settings_.log && !settings_.apv && !dvActive_ && !hdr10Active_;
    }
    // Rawr 17U fork: the colour the LOG rewrite writes (HLG / PQ: BT.2020 + the HDR curve; the LOG profiles: unspecified).
    [[nodiscard]] LogColour logColour() const noexcept {
        return logColourFor(settings_.transfer.c_str());
    }
    std::vector<uint8_t> apvScratch_;  // APV LOG: the access unit copied, then rewritten
};

}  // namespace rawrcam::video
