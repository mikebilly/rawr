#pragma once

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

// Rawr 17U fork: stabilisation diagnostic log, one per recording (Settings > Video encoder > Stabilisation lab).
// Everything the offline replay needs to re-run geometry/Stabilizer.h on the real data and to measure what it
// cannot know on the phone (gyro <-> frame time offset, readout time, focal length, OIS really off):
//   G  every gyro sample the stabiliser got (CLOCK_BOOTTIME ns, device rad/s)
//   A  gravity samples (horizon levelling)
//   F  every live camera frame (sensor timestamp, exposure, readout skew, focal, OIS reported, frame ordinal)
//   W  every recorded frame the stabiliser was asked for (query times, motion, the plan actually applied)
// Written as CSV text: the app saves it beside the video as <name>.stab.csv.
namespace rawrcam::geometry {

struct StabDiagFrame {
    int64_t sensorNs = 0;          // SENSOR_TIMESTAMP as reported
    int64_t row0MidBootNs = 0;     // what the stabiliser uses: CLOCK_BOOTTIME, row 0 mid exposure
    int64_t encoderNs = 0;         // the PTS it gets in the file (CLOCK_MONOTONIC)
    int64_t exposureNs = 0;
    int64_t skewNs = 0;            // SENSOR_ROLLING_SHUTTER_SKEW, 0 = unreported (8 ms assumed)
    uint64_t ordinal = 0;
    float focalMm = 0.0f;
    float focalPx = 0.0f;
    uint32_t rawWidth = 0, rawHeight = 0;
    int ois = -1;                  // LENS_OPTICAL_STABILIZATION_MODE of the latest result, -1 unknown
    float zoom = 1.0f;
    int iso = 0;                   // SENSOR_SENSITIVITY (auto exposure while recording moves it)
};

struct StabDiagWarp {
    int64_t midNs = 0, rowStartNs = 0, rowEndNs = 0;  // query (offset applied), CLOCK_BOOTTIME
    int64_t row0MidBootNs = 0;                        // the frame's key (matches F)
    int64_t lookaheadNs = 0, offsetNs = 0;
    float bufferedLeadMs = 0.0f;
    bool valid = false, held = false, active = false, subpixel = false, turn = false;
    float shakeX = 0, shakeY = 0, shakeZ = 0;          // motion.midShake (rad): what it wants to cancel
    float rawX = 0, rawY = 0, rawZ = 0;                // integrated gyro (rad)
    float lambda = 1.0f, targetLambda = 1.0f;           // share of the correction applied
    float shiftX = 0, shiftY = 0, rollRad = 0;          // applied mid-frame shift (px) and roll
    float marginX = 0, marginY = 0;                     // sensor pixels left around the crop
    float roomX = 0, roomY = 0, roomRoll = 0;           // published room (rad)
    float scale = 1.0f, focalPx = 0.0f;
    uint32_t cropX = 0, cropY = 0, srcW = 0, srcH = 0, outW = 0, outH = 0, sensorScale = 0;
};

class StabilizerDiag {
   public:
    // Starts a log (drops any previous one). header: "key=value" lines from the app.
    void begin(const std::string& header) {
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = true;
        overflow_ = false;
        header_ = header;
        context_.clear();
        gyro_.clear();
        gravity_.clear();
        frames_.clear();
        warps_.clear();
        gyro_.reserve(1 << 16);
        frames_.reserve(1 << 13);
        warps_.reserve(1 << 13);
        vendor_.clear();
    }

    [[nodiscard]] bool active() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return active_;
    }

    // Camera facts, written once per change (lens switch).
    void context(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || line == lastContext_) return;
        lastContext_ = line;
        context_ += line;
        context_ += '\n';
    }

    void gyro(int64_t t, float x, float y, float z) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        if (gyro_.size() >= kMaxGyro) { overflow_ = true; return; }
        gyro_.push_back({t, x, y, z});
    }

    void gravityAt(int64_t t, float x, float y, float z) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        if (gravity_.size() >= kMaxGravity) { overflow_ = true; return; }
        gravity_.push_back({t, x, y, z});
    }

    void frame(const StabDiagFrame& f) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        if (frames_.size() >= kMaxFrames) { overflow_ = true; return; }
        frames_.push_back(f);
    }

    void warp(const StabDiagWarp& w) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        if (warps_.size() >= kMaxFrames) { overflow_ = true; return; }
        warps_.push_back(w);
    }

    // Rawr 17U fork: extra rows (the image tracker's "M,..." and the image stabilisation's "I,...", geometry/ImagePath.h).
    // Capped at 40 MB.
    void vendor(const std::string& row) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) return;
        if (vendor_.size() + row.size() > (40u << 20)) { overflow_ = true; return; }
        vendor_ += row;
        vendor_ += '\n';
    }

    // Ends the log and returns it as CSV ("" when none was running).
    std::string finish() {
        std::vector<Sample> gyro, gravity;
        std::vector<StabDiagFrame> frames;
        std::vector<StabDiagWarp> warps;
        std::string header, context, vendor;
        bool overflow = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!active_) return {};
            active_ = false;
            gyro.swap(gyro_);
            gravity.swap(gravity_);
            frames.swap(frames_);
            warps.swap(warps_);
            header.swap(header_);
            context.swap(context_);
            vendor.swap(vendor_);
            lastContext_.clear();
            overflow = overflow_;
        }
        std::string out;
        out.reserve(gyro.size() * 48 + (frames.size() + warps.size()) * 260 + 4096);
        out += "# rawr stabilisation diagnostic v1\n";
        out += header;
        if (!header.empty() && header.back() != '\n') out += '\n';
        out += context;
        if (overflow) out += "# overflow=1 (log capped)\n";
        out += "# G,t_boot_ns,gx,gy,gz (device rad/s)\n";
        out += "# A,t_boot_ns,ax,ay,az (gravity m/s2)\n";
        out += "# F,sensor_ns,row0mid_boot_ns,encoder_ns,exposure_ns,skew_ns,ordinal,focal_mm,focal_px,raw_w,raw_h,"
               "ois,zoom,iso\n";
        out += "# W,row0mid_boot_ns,mid_ns,row_start_ns,row_end_ns,lookahead_ns,offset_ns,lead_ms,valid,held,active,"
               "subpx,turn,shake_x,shake_y,shake_z,raw_x,raw_y,raw_z,lambda,target_lambda,shift_x,shift_y,roll,"
               "margin_x,margin_y,room_x,room_y,room_roll,scale,focal_px,crop_x,crop_y,src_w,src_h,out_w,out_h,"
               "sensor_scale\n";
        char line[512];
        for (const auto& s : gyro) {
            std::snprintf(line, sizeof line, "G,%lld,%.7g,%.7g,%.7g\n", (long long)s.t, s.x, s.y, s.z);
            out += line;
        }
        for (const auto& s : gravity) {
            std::snprintf(line, sizeof line, "A,%lld,%.6g,%.6g,%.6g\n", (long long)s.t, s.x, s.y, s.z);
            out += line;
        }
        for (const auto& f : frames) {
            std::snprintf(line, sizeof line, "F,%lld,%lld,%lld,%lld,%lld,%llu,%.4f,%.2f,%u,%u,%d,%.4f,%d\n",
                          (long long)f.sensorNs, (long long)f.row0MidBootNs, (long long)f.encoderNs,
                          (long long)f.exposureNs, (long long)f.skewNs, (unsigned long long)f.ordinal, f.focalMm,
                          f.focalPx, f.rawWidth, f.rawHeight, f.ois, f.zoom, f.iso);
            out += line;
        }
        for (const auto& w : warps) {
            std::snprintf(line, sizeof line,
                          "W,%lld,%lld,%lld,%lld,%lld,%lld,%.2f,%d,%d,%d,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.4f,%.4f,"
                          "%.3f,%.3f,%.6g,%.1f,%.1f,%.6g,%.6g,%.6g,%.5f,%.2f,%u,%u,%u,%u,%u,%u,%u\n",
                          (long long)w.row0MidBootNs, (long long)w.midNs, (long long)w.rowStartNs,
                          (long long)w.rowEndNs, (long long)w.lookaheadNs, (long long)w.offsetNs, w.bufferedLeadMs,
                          w.valid, w.held, w.active, w.subpixel, w.turn, w.shakeX, w.shakeY, w.shakeZ, w.rawX, w.rawY,
                          w.rawZ, w.lambda, w.targetLambda, w.shiftX, w.shiftY, w.rollRad, w.marginX, w.marginY,
                          w.roomX, w.roomY, w.roomRoll, w.scale, w.focalPx, w.cropX, w.cropY, w.srcW, w.srcH, w.outW,
                          w.outH, w.sensorScale);
            out += line;
        }
        if (!vendor.empty()) {
            out += "# M,row0mid_ns,prev_row0mid_ns,dx,dy,rot,confidence,tracked,ms (image motion, RAW px)\n";
            out += "# I,row0mid_ns,corr_x,corr_y,state,corr_roll,use_x,use_y (image stabilisation)\n";
            out += vendor;
        }
        return out;
    }

   private:
    struct Sample {
        int64_t t;
        float x, y, z;
    };
    // ~10 minutes at 500 Hz gyro and 60 fps.
    static constexpr std::size_t kMaxGyro = 300'000;
    static constexpr std::size_t kMaxGravity = 80'000;
    static constexpr std::size_t kMaxFrames = 40'000;
    mutable std::mutex mutex_;
    bool active_ = false;
    bool overflow_ = false;
    std::string header_, context_, lastContext_, vendor_;
    std::vector<Sample> gyro_, gravity_;
    std::vector<StabDiagFrame> frames_;
    std::vector<StabDiagWarp> warps_;
};

inline StabilizerDiag& stabilizerDiag() {
    static StabilizerDiag diag;
    return diag;
}

}  // namespace rawrcam::geometry
