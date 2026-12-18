#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>

// 3D quaternion (SO(3)) gyro video stabilisation with critically damped
// pan-intent smoothing, complementary gyro+gravity horizon levelling, 3D
// pinhole perspective homography, and per-scanline rolling-shutter readout
// compensation. Self-contained C++20 header so host tests exercise the exact
// production math without Android/Vulkan dependencies.
namespace rawrcam::geometry {

inline constexpr std::size_t kStabilizerSlices = 5;  // Vertical rolling-shutter slices (top..bottom).

struct Vec3 {
    float x = 0.0f, y = 0.0f, z = 0.0f;

    constexpr Vec3 operator+(const Vec3& o) const noexcept { return {x + o.x, y + o.y, z + o.z}; }
    constexpr Vec3 operator-(const Vec3& o) const noexcept { return {x - o.x, y - o.y, z - o.z}; }
    constexpr Vec3 operator*(float s) const noexcept { return {x * s, y * s, z * s}; }
    constexpr Vec3& operator+=(const Vec3& o) noexcept {
        x += o.x;
        y += o.y;
        z += o.z;
        return *this;
    }
    constexpr Vec3& operator*=(float s) noexcept {
        x *= s;
        y *= s;
        z *= s;
        return *this;
    }
    [[nodiscard]] constexpr float dot(const Vec3& o) const noexcept { return x * o.x + y * o.y + z * o.z; }
    [[nodiscard]] float norm() const noexcept { return std::sqrt(dot(*this)); }
    [[nodiscard]] bool finite() const noexcept { return std::isfinite(x) && std::isfinite(y) && std::isfinite(z); }
};

struct Quat {
    float w = 1.0f, x = 0.0f, y = 0.0f, z = 0.0f;

    [[nodiscard]] constexpr Quat conj() const noexcept { return {w, -x, -y, -z}; }

    [[nodiscard]] constexpr Quat operator*(const Quat& b) const noexcept {
        return {w * b.w - x * b.x - y * b.y - z * b.z,
                w * b.x + x * b.w + y * b.z - z * b.y,
                w * b.y - x * b.z + y * b.w + z * b.x,
                w * b.z + x * b.y - y * b.x + z * b.w};
    }

    [[nodiscard]] Quat normalized() const noexcept {
        const float n2 = w * w + x * x + y * y + z * z;
        if (!(n2 > 1.0e-20f) || !std::isfinite(n2)) return {};
        const float inv = 1.0f / std::sqrt(n2);
        Quat q{w * inv, x * inv, y * inv, z * inv};
        if (q.w < 0.0f) q = {-q.w, -q.x, -q.y, -q.z};
        return q;
    }

    // Exact exponential map from so(3) rotation vector (radians) to SO(3).
    [[nodiscard]] static Quat expMap(const Vec3& phi) noexcept {
        if (!phi.finite()) return {};
        const float theta2 = phi.dot(phi);
        if (theta2 < 1.0e-10f) {
            const float halfScale = 0.5f - theta2 * (1.0f / 48.0f);
            const float wApprox = 1.0f - theta2 * 0.125f;
            return Quat{wApprox, phi.x * halfScale, phi.y * halfScale, phi.z * halfScale}.normalized();
        }
        const float theta = std::sqrt(theta2);
        const float half = 0.5f * theta;
        const float k = std::sin(half) / theta;
        return Quat{std::cos(half), phi.x * k, phi.y * k, phi.z * k}.normalized();
    }

    // Exact logarithmic map from unit quaternion to shortest-arc rotation vector in [-pi, pi].
    [[nodiscard]] Vec3 logMap() const noexcept {
        const Quat q = normalized();
        const Vec3 v{q.x, q.y, q.z};
        const float s2 = v.dot(v);
        if (s2 < 1.0e-10f) {
            const float scale = 2.0f * (1.0f - s2 / (3.0f * std::max(q.w * q.w, 0.25f))) / std::max(q.w, 0.5f);
            return v * scale;
        }
        const float s = std::sqrt(s2);
        const float theta = 2.0f * std::atan2(s, q.w);
        return v * (theta / s);
    }

    [[nodiscard]] Vec3 rotate(const Vec3& v) const noexcept {
        const Vec3 qv{x, y, z};
        const Vec3 t{2.0f * (qv.y * v.z - qv.z * v.y),
                     2.0f * (qv.z * v.x - qv.x * v.z),
                     2.0f * (qv.x * v.y - qv.y * v.x)};
        const Vec3 cross{qv.y * t.z - qv.z * t.y,
                         qv.z * t.x - qv.x * t.z,
                         qv.x * t.y - qv.y * t.x};
        return v + t * w + cross;
    }

    [[nodiscard]] static Quat slerp(const Quat& aIn, const Quat& bIn, float t) noexcept {
        const Quat a = aIn.normalized();
        Quat b = bIn.normalized();
        float cosHalf = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
        if (cosHalf < 0.0f) {
            b = {-b.w, -b.x, -b.y, -b.z};
            cosHalf = -cosHalf;
        }
        t = std::clamp(t, 0.0f, 1.0f);
        if (cosHalf > 0.9995f) {
            return Quat{a.w + t * (b.w - a.w), a.x + t * (b.x - a.x),
                        a.y + t * (b.y - a.y), a.z + t * (b.z - a.z)}.normalized();
        }
        const float halfTheta = std::acos(std::clamp(cosHalf, -1.0f, 1.0f));
        const float sinHalf = std::sin(halfTheta);
        if (!(sinHalf > 1.0e-6f)) return a;
        const float wa = std::sin((1.0f - t) * halfTheta) / sinHalf;
        const float wb = std::sin(t * halfTheta) / sinHalf;
        return Quat{wa * a.w + wb * b.w, wa * a.x + wb * b.x,
                    wa * a.y + wb * b.y, wa * a.z + wb * b.z}.normalized();
    }

    // Row-major 3x3 matrix M = R(q)^T * diag(scale, scale, 1), mapping virtual camera ray
    // (dx, dy, focalPx) into physical camera ray (px, py, pz).
    [[nodiscard]] std::array<float, 9> toHomographyRows(float scale) const noexcept {
        const Quat q = normalized();
        const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
        const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
        const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
        // R(q)^T rows = columns of R(q); columns 0 and 1 scaled by `scale` (zoom^-1).
        return {
            scale * (1.0f - 2.0f * (yy + zz)), scale * (2.0f * (xy + wz)),        2.0f * (xz - wy),
            scale * (2.0f * (xy - wz)),        scale * (1.0f - 2.0f * (xx + zz)), 2.0f * (yz + wx),
            scale * (2.0f * (xz + wy)),        scale * (2.0f * (yz - wx)),        1.0f - 2.0f * (xx + yy)
        };
    }
};

// Maps Android device sensor axes (X right, Y up, Z out of screen) into raw sensor image axes
// (+x right, +y down, +z forward along optical axis). All 8 cases are proper right-handed
// rotations (det = +1). Back camera at 90 degrees matches the hardware-verified (-y, -x, -z).
[[nodiscard]] inline Vec3 mapDeviceToCameraAxes(float dx, float dy, float dz, int32_t sensorOrientationDegrees,
                                                int32_t lensFacing) noexcept {
    const int32_t deg = ((sensorOrientationDegrees % 360) + 360) % 360;
    const bool front = (lensFacing == 0);  // ACAMERA_LENS_FACING_FRONT == 0
    if (!front) {
        switch (deg) {
            case 0:   return {dx, -dy, -dz};
            case 180: return {-dx, dy, -dz};
            case 270: return {dy, dx, -dz};
            default:  return {-dy, -dx, -dz};  // 90 deg (standard rear sensor)
        }
    } else {
        switch (deg) {
            case 0:   return {-dx, -dy, dz};
            case 90:  return {-dy, dx, dz};
            case 180: return {dx, dy, dz};
            default:  return {dy, -dx, dz};    // 270 deg (standard front sensor)
        }
    }
}

struct StabilizerSample {
    int64_t timeNs = 0;  // CLOCK_BOOTTIME (SensorEvent.timestamp)
    Quat qCam{};
    Quat qSmooth{};
    // The attitude the warp cancels (qCam).
    Quat qEis{};
    float horizonTilt = 0.0f;  // Tilt of world-up from image -y (radians), complementary-filtered.
    bool horizonValid = false;
    Vec3 rawIntegrated{};      // Integrated Euler trace for diagnostics only.
};

struct StabilizerFrameQuery {
    int64_t midTimeNs = 0;
    int64_t rowStartTimeNs = 0;
    int64_t rowEndTimeNs = 0;
    bool levelHorizon = false;
};

struct StabilizerFrameMotion {
    bool valid = false;
    std::array<Quat, kStabilizerSlices> sliceQuats{};  // q_row[k] from top (k=0) to bottom (k=4) of crop
    Vec3 midShake{};                                   // Mid-frame rotation vector (pitch, yaw, roll)
    Vec3 rawIntegrated{};
    float bufferedLeadMs = 0.0f;                       // Gyro lead (ms) already buffered ahead of midTimeNs
};

struct StabilizerWarpPlan {
    bool active = false;
    bool subpixel = false;             // True when fast-path homography (warp or turn pipeline) should run
    bool horizonLevelling = false;     // True when turnPipeline_ (wider RGB ring) is needed
    // Rawr 17U fork: every sample stays inside its tile's own cells (the crop zoom pulls them in), so the ring-less
    // warp pass can draw this frame. The same picture as the ringed pass, at about the plain pass's demosaic work.
    bool tightTile = false;
    float scale = 1.0f;                // 1.0 / zoom
    float centerX = 0.0f, centerY = 0.0f;
    float focalPx = 1.0f;
    float invOutHeight = 1.0f;
    // 5 vertical slices x 3 rows of 3x3 matrix M_k (row-major), packed as 15 x vec4 (xyz, 0).
    std::array<std::array<float, 4>, kStabilizerSlices * 3> warpRows{};
    // Even-aligned integer crop shift for 1080p / fallback VideoDemosaic path (and telemetry).
    int32_t evenShiftX = 0, evenShiftY = 0;
    float midShiftX = 0.0f, midShiftY = 0.0f;
    float appliedRollRad = 0.0f;
    float maxRollRad = 0.0f;
    float dampingLambda = 1.0f;
};

// Evaluates the shader's exact homography at output pixel (ox, oy) and normalized row rn in [0, 1].
inline void evalWarpHomography(const StabilizerWarpPlan& plan, float ox, float oy, float rn,
                               float& outX, float& outY) noexcept {
    const float s = std::clamp(rn, 0.0f, 1.0f) * float(kStabilizerSlices - 1);
    const int idx = std::min(int(std::floor(s)), int(kStabilizerSlices) - 2);
    const float f = s - float(idx);
    const std::size_t b0 = std::size_t(idx) * 3u;
    const std::size_t b1 = b0 + 3u;
    float r0[3], r1[3], r2[3];
    for (int c = 0; c < 3; ++c) {
        r0[c] = plan.warpRows[b0 + 0][c] + f * (plan.warpRows[b1 + 0][c] - plan.warpRows[b0 + 0][c]);
        r1[c] = plan.warpRows[b0 + 1][c] + f * (plan.warpRows[b1 + 1][c] - plan.warpRows[b0 + 1][c]);
        r2[c] = plan.warpRows[b0 + 2][c] + f * (plan.warpRows[b1 + 2][c] - plan.warpRows[b0 + 2][c]);
    }
    const float vx = ox - plan.centerX;
    const float vy = oy - plan.centerY;
    const float vz = plan.focalPx;
    const float pz = std::max(r2[0] * vx + r2[1] * vy + r2[2] * vz, plan.focalPx * 0.25f);
    const float invZ = plan.focalPx / pz;
    outX = plan.centerX + (r0[0] * vx + r0[1] * vy + r0[2] * vz) * invZ;
    outY = plan.centerY + (r1[0] * vx + r1[1] * vy + r1[2] * vz) * invZ;
}

class StabilizerEngine {
   public:
    void setEnabled(bool on) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (enabled_ != on) {
            enabled_ = on;
            resetLocked();
        }
    }

    [[nodiscard]] bool enabled() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return enabled_;
    }

    void setConfig(float smoothingSeconds, bool levelHorizon, float zoom = 1.0f) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::isfinite(smoothingSeconds)) baseTauSec_ = std::clamp(smoothingSeconds, 0.1f, 5.0f);
        if (std::isfinite(zoom)) stabZoom_ = std::clamp(zoom, 1.0f, 1.25f);
        if (levelHorizon_ != levelHorizon) {
            levelHorizon_ = levelHorizon;
            if (!levelHorizon) {
                gravityValid_ = false;
                lastGravityNs_ = 0;
            }
        }
    }

    [[nodiscard]] float stabZoom() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return stabZoom_;
    }

    // Look-ahead averaging window cap (Stabilisation lab / debug.rawr.stab_la_cap_ms), fixed per recording.
    void setLookaheadCap(int64_t capNs) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        lookaheadCapNs_ = std::clamp<int64_t>(capNs, 50'000'000, 400'000'000);
    }

    [[nodiscard]] bool levelHorizon() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return levelHorizon_;
    }

    // Whether the renderer can turn the frame (the levelling path). Without it the recorder applies the smoothed
    // roll instead of the gravity level, so the smoother must keep limiting roll as if levelling were off.
    void setHorizonRenderable(bool renderable) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        horizonRenderable_ = renderable;
    }

    void setCameraAxes(int32_t sensorOrientationDegrees, int32_t lensFacing) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sensorOrientation_ != sensorOrientationDegrees || lensFacing_ != lensFacing) {
            sensorOrientation_ = sensorOrientationDegrees;
            lensFacing_ = lensFacing;
            resetLocked();
        }
    }

    void setRoom(float roomXRad, float roomYRad, float roomRollRad) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        roomX_ = std::isfinite(roomXRad) && roomXRad > 0.0f ? roomXRad : 0.0f;
        roomY_ = std::isfinite(roomYRad) && roomYRad > 0.0f ? roomYRad : 0.0f;
        roomRoll_ = std::isfinite(roomRollRad) && roomRollRad > 0.0f ? roomRollRad : 0.0f;
    }

    [[nodiscard]] std::array<float, 3> room() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return {roomX_, roomY_, roomRoll_};
    }

    void clear() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        resetLocked();
    }

    // Feeds raw Android TYPE_GRAVITY sample in device coordinates.
    void pushGravity(int64_t timeNs, float gx, float gy, float gz) noexcept {
        if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(gz)) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) return;
        if (lastGravityNs_ != 0 && timeNs <= lastGravityNs_) return;
        // Reaction to gravity points world-up in device coordinates.
        const Vec3 up = mapDeviceToCameraAxes(gx, gy, gz, sensorOrientation_, lensFacing_);
        const float mag2 = up.x * up.x + up.y * up.y;
        if (mag2 < 4.0f) return;  // Phone nearly flat (pointing straight up/down): tilt ill-defined.
        const float tilt = std::atan2(up.x, -up.y);
        constexpr float kPi = 3.14159265358979323846f;
        // Rawr 17U fork (Paulo; Vladislav Fedorov's report, Dec 15: in portrait the frame was not levelled): the tilt
        // is taken from the nearest of the four ways the phone is held (landscape both ways, portrait both ways), not
        // only from landscape. The hold changes 10 degrees past halfway, so a tilt near 45 degrees does not flip
        // between two holds; the gravity filter below then carries the level over to the new hold (~0.5 s).
        constexpr float kHalfPi = 0.5f * kPi;
        constexpr float kHoldHysteresis = 0.175f;  // 10 deg
        const auto wrapPi = [&](float a) { return a - 2.0f * kPi * std::round(a / (2.0f * kPi)); };
        float fromHold = wrapPi(tilt - gravityHold_);
        if (!gravityValid_ || std::fabs(fromHold) > 0.5f * kHalfPi + kHoldHysteresis) {
            gravityHold_ = kHalfPi * std::round(tilt / kHalfPi);
            fromHold = wrapPi(tilt - gravityHold_);
        }
        gravityTargetTilt_ = fromHold;
        if (!gravityValid_ || lastGravityNs_ == 0 || timeNs - lastGravityNs_ > 500'000'000) {
            horizonTilt_ = gravityTargetTilt_;
        }
        gravityValid_ = true;
        lastGravityNs_ = timeNs;
    }

    // Feeds raw Android TYPE_GYROSCOPE sample (rad/s) in device coordinates.
    // Rawr 17U fork: the integrated raw gyro (camera axes, rad) at a time, from the sample history; for the image
    // stabiliser's fallback on frames the image tracker cannot read (fast motion: OIS out of travel).
    [[nodiscard]] bool rawIntegratedAt(int64_t timeNs, Vec3& out) const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        StabilizerSample sample;
        if (!atLocked(timeNs, sample)) return false;
        out = sample.rawIntegrated;
        return true;
    }

    void pushGyro(int64_t timeNs, float gx, float gy, float gz) noexcept {
        if (!std::isfinite(gx) || !std::isfinite(gy) || !std::isfinite(gz)) return;
        // Beyond any phone gyroscope's range (~35 rad/s): a corrupt sample, which would wreck the attitude.
        constexpr float kMaxRate = 40.0f;
        if (std::fabs(gx) > kMaxRate || std::fabs(gy) > kMaxRate || std::fabs(gz) > kMaxRate) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!enabled_) return;
        if (lastGyroNs_ != 0 && timeNs <= lastGyroNs_) return;
        if (lastGyroNs_ == 0 || timeNs - lastGyroNs_ > 500'000'000) {
            // Stream start or > 500 ms gap: reset integration state cleanly.
            if (lastGyroNs_ != 0) resetLocked();
            lastGyroNs_ = timeNs;
            pushSampleLocked({timeNs, qCam_, qSmooth_, qEis_, horizonTilt_, gravityValid_, rawIntegrated_});
            return;
        }
        const int64_t deltaNs = timeNs - lastGyroNs_;
        if (deltaNs <= 0) return;
        lastGyroNs_ = timeNs;
        const float dt = std::clamp(float(deltaNs) * 1.0e-9f, 1.0e-5f, 0.05f);

        const Vec3 w = mapDeviceToCameraAxes(gx, gy, gz, sensorOrientation_, lensFacing_);
        rawIntegrated_ += w * dt;

        // 1. Exact SO(3) body-frame camera integration: q_cam(t + dt) = q_cam(t) * exp(w * dt).
        qCam_ = (qCam_ * Quat::expMap(w * dt)).normalized();

        // 1b. What the warp has to cancel: the whole camera attitude (the lens OIS is off while frames are warped).
        qEis_ = qCam_;

        // 2. Complementary gyro + gravity horizon tilt update (zero lag on roll, zero footstep bounce).
        if (gravityValid_) {
            // Camera roll +w.z * dt rotates world-up by -w.z * dt in image coordinates (in every hold: the tilt is
            // measured from the hold in use, pushGravity).
            horizonTilt_ -= w.z * dt;
            float diff = gravityTargetTilt_ - horizonTilt_;
            // The hold's quarter turns are already folded into gravityTargetTilt_.
            const float gravAlpha = 1.0f - std::exp(-dt / 0.22f);
            horizonTilt_ += gravAlpha * diff;
        }

        smoothStepLocked({timeNs, dt, w, qCam_, qEis_, horizonTilt_, gravityValid_, rawIntegrated_});
    }

    // Evaluates 5 vertical rolling-shutter slice rotations for one video frame.
    // Uses a fixed 14 ms look-ahead on qSmooth (always buffered by Camera2 readout/ISP latency,
    // avoiding variable-lead pan jitter) while reporting actual bufferedLeadMs for diagnostics.
    // lookaheadNs > 0: the frame is rendered late (VideoLookahead) and gyro data that far past it is already in.
    [[nodiscard]] StabilizerFrameMotion sampleFrame(const StabilizerFrameQuery& query,
                                                    int64_t lookaheadNs = 0) const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        StabilizerFrameMotion out{};
        if (!enabled_ || count_ == 0) return out;

        StabilizerSample midSample{};
        if (!atLocked(query.midTimeNs, midSample)) return out;

        const int64_t availLeadNs = std::max<int64_t>(0, getLocked(count_ - 1).timeNs - query.midTimeNs);
        out.bufferedLeadMs = float(availLeadNs) * 1.0e-6f;
        Quat qVirtual = midSample.qSmooth;
        if (lookaheadNs > 0) {
            // Delayed recording: the smoothed path is known up to lookaheadNs past this frame. Average it over
            // [t, t + lookahead]: it starts turning before a pan reaches the frame and eases out before it stops
            // (cancels about half the window of the smoother's lag), and adds smoothing on top in steady shots.
            // On a whip pan the averaged path can lead the camera past the crop margin; solveStabilizerWarp then
            // scales the correction down (dampingLambda, recovering smoothly in the recorder). Simulated over 12
            // scenarios that beat bending the path back inside (a soft limiter) and blending to the causal path.
            //
            // The window is fixed (capped at kLookaheadWindowCapNs) rather than shrunk to the gyro data that has
            // arrived: a window that followed late or batched gyro delivery moved the virtual camera by pan speed
            // x the change (simulated 64 px after a 100 ms stall, 4 px with the fixed window). Past the newest
            // sample the smoothed path is extrapolated briefly (smoothAtLocked). The cap keeps the averaged path
            // inside the crop margin at low frame rates, where N frames span a long time.
            const int64_t windowNs = std::min(lookaheadNs, lookaheadCapNs_);
            qVirtual = averageSmoothLocked(query.midTimeNs, windowNs);
        } else {
            constexpr int64_t kFixedLookAheadNs = 14'000'000;
            // The look time follows a floor of the available lead (drops at once, rises ~1.5% per frame): a look
            // time that followed per-frame lead jitter turned it straight into pan jitter.
            const double lead = double(availLeadNs);
            leadFloorNs_ = (leadFloorNs_ < 0.0 || lead < leadFloorNs_) ? lead
                                                                        : leadFloorNs_ + (lead - leadFloorNs_) * 0.015;
            const int64_t lookNs = std::min(int64_t(leadFloorNs_), kFixedLookAheadNs);
            StabilizerSample lookSample{};
            if (lookNs > 0 && atLocked(query.midTimeNs + lookNs, lookSample))
                qVirtual = Quat::slerp(midSample.qSmooth, lookSample.qSmooth, 0.70f);
        }
        const Quat qVirtualInv = qVirtual.conj();

        const Vec3 midRot = (qVirtualInv * midSample.qEis).logMap();
        const bool applyHorizon = query.levelHorizon && midSample.horizonValid;
        const float baseRollOverride = applyHorizon ? -midSample.horizonTilt : midRot.z;

        const int64_t t0 = query.rowStartTimeNs > 0 ? query.rowStartTimeNs : query.midTimeNs;
        const int64_t t1 = query.rowEndTimeNs >= t0 ? query.rowEndTimeNs : t0;

        for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
            const double frac = double(k) / double(kStabilizerSlices - 1);
            const int64_t tk = t0 + int64_t(std::llround(frac * double(t1 - t0)));
            StabilizerSample rowSample{};
            if (!atLocked(tk, rowSample)) rowSample = midSample;
            Vec3 rowRot = (qVirtualInv * rowSample.qEis).logMap();
            if (applyHorizon) {
                // Keep intra-frame rolling-shutter roll differential around the gravity-levelled roll.
                rowRot.z = baseRollOverride + (rowRot.z - midRot.z);
            }
            out.sliceQuats[k] = Quat::expMap(rowRot);
        }
        out.midShake = {midRot.x, midRot.y, baseRollOverride};
        out.rawIntegrated = midSample.rawIntegrated;
        out.valid = true;
        return out;
    }

   private:
    struct GyroStep {
        int64_t timeNs = 0;
        float dt = 0.0f;
        Vec3 w{};
        Quat qCam{};
        Quat qEis{};
        float horizonTilt = 0.0f;
        bool horizonValid = false;
        Vec3 rawIntegrated{};
    };

    // Smoothing steps 3-5 for one gyro sample (its attitude already integrated).
    void smoothStepLocked(const GyroStep& p) noexcept {
        const float dt = p.dt;
        const Vec3 w = p.w;
        const Quat& qEisNow = p.qEis;
        // 3. Signed angular-velocity EMA (~220 ms): zero-mean 2 Hz footsteps and 8-25 Hz vibration average out,
        //    while even slow (~4 deg/s) intentional pans build cleanly without noticeable delay.
        const float shortAlpha = 1.0f - std::exp(-dt / 0.22f);
        wShort_ += (w - wShort_) * shortAlpha;

        // 4. Gyroflow-inspired velocity-modulated 2-stage cascaded geodesic SLERP on SO(3):
        //    - No velocity-extrapolator state (`smoothVel_`) => mathematically zero rubber-band overshoot or
        //      reverse bounce when stopping a pan or riding over bumps.
        //    - Smooth pan response starting at ~3.5 deg/s so slow cinematic pans don't lag or hit the edge.
        const float panRate = std::sqrt(wShort_.x * wShort_.x + wShort_.y * wShort_.y);
        constexpr float kPanStartRadS = 0.06f;  // ~3.4 deg/s
        constexpr float kPanFullRadS = 0.45f;   // ~26 deg/s
        const float panIntent = std::clamp((panRate - kPanStartRadS) / (kPanFullRadS - kPanStartRadS), 0.0f, 1.0f);
        const float panSmooth = panIntent * panIntent * (3.0f - 2.0f * panIntent);
        const float fastTau = 0.16f;
        const float tauXY = baseTauSec_ + (fastTau - baseTauSec_) * panSmooth;
        // Roll is rarely an intentional continuous pan: keep roll heavily damped.
        const float rollRate = std::fabs(wShort_.z);
        const float rollIntent = std::clamp((rollRate - 0.15f) / 0.70f, 0.0f, 1.0f);
        const float tauZ = baseTauSec_ + (0.25f - baseTauSec_) * (rollIntent * rollIntent);

        // Per-axis geodesic step in body frame of qStage1_ and qSmooth_:
        const float alpha1XY = 1.0f - std::exp(-dt / std::max(tauXY * 0.45f, 0.04f));
        const float alpha1Z = 1.0f - std::exp(-dt / std::max(tauZ * 0.45f, 0.04f));
        const Vec3 err1 = (qStage1_.conj() * qEisNow).logMap();
        qStage1_ = (qStage1_ * Quat::expMap({err1.x * alpha1XY, err1.y * alpha1XY, err1.z * alpha1Z})).normalized();

        const float alpha2XY = 1.0f - std::exp(-dt / std::max(tauXY * 0.55f, 0.05f));
        const float alpha2Z = 1.0f - std::exp(-dt / std::max(tauZ * 0.55f, 0.05f));
        const Vec3 err2 = (qSmooth_.conj() * qStage1_).logMap();
        qSmooth_ = (qSmooth_ * Quat::expMap({err2.x * alpha2XY, err2.y * alpha2XY, err2.z * alpha2Z})).normalized();

        // 5. Soft-edge pull & hard margin clamp on SO(3) (pitch <-> roomY, yaw <-> roomX, roll <-> roomRoll).
        //    When idle before the first recorded frame (`room == 0`), bound excursion to 0.035 rad so
        //    qSmooth_ never drifts far away and snaps on frame 1 of recording.
        Vec3 shake = (qSmooth_.conj() * qEisNow).logMap();
        Vec3 pullVec{};
        bool pulled = false;
        const float limPitch = (roomY_ > 0.0f ? roomY_ : 0.035f) * 0.94f;
        const float limYaw = (roomX_ > 0.0f ? roomX_ : 0.035f) * 0.94f;
        const float limRoll = (roomRoll_ > 0.0f ? roomRoll_ : 0.030f) * 0.94f;
        // [knee]: no pull below knee x limit, the cubic easing over the rest (still continuous, no wall).
        auto softAndClamp = [&](float& sComp, float& pOut, float limit, float knee = 0.0f) {
            if (!(limit > 0.0f)) return;
            // Continuous cubic margin easing across [knee x limit, limit] (no sudden threshold wall or snap!).
            const float ratio = std::clamp((std::fabs(sComp) / limit - knee) / (1.0f - knee), 0.0f, 1.0f);
            const float pull = 1.0f - std::exp(-dt * (ratio * ratio * ratio) / 0.12f);
            if (pull > 0.0f) {
                pOut += pull * sComp;
                sComp *= (1.0f - pull);
                pulled = true;
            }
            if (std::fabs(sComp) > limit) {
                const float clamped = sComp < 0.0f ? -limit : limit;
                pOut += (sComp - clamped);
                sComp = clamped;
                pulled = true;
            }
        };
        softAndClamp(shake.x, pullVec.x, limPitch);
        softAndClamp(shake.y, pullVec.y, limYaw);
        if (!(levelHorizon_ && horizonRenderable_)) {
            // Roll eases only past half its room: easing from zero pulled the smooth path along with every
            // stride's sway (a 2.5 deg sway sits at ~75% of the room), which showed as a side-to-side tilt.
            softAndClamp(shake.z, pullVec.z, limRoll, 0.5f);
        }
        if (pulled) {
            // Both stages move by the same pull, so the cascade keeps its own lag. (Pulling stage 1 35% onto the
            // smoothed path on every pulled sample froze the smoother: the cubic pull is non-zero for any shake, so
            // that ran on nearly every gyro sample and slowed pitch/yaw following ~100x. Seen on 17U device logs,
            // Dec 12: the hold-still clip's path never caught up with a 0.08 deg/s drift.)
            const Quat pullQ = Quat::expMap(pullVec);
            qSmooth_ = (qSmooth_ * pullQ).normalized();
            qStage1_ = (qStage1_ * pullQ).normalized();
        }

        pushSampleLocked({p.timeNs, p.qCam, qSmooth_, p.qEis, p.horizonTilt, p.horizonValid, p.rawIntegrated});
    }

    static constexpr std::size_t kSize = 2048;  // ~8.5 s at 240 Hz, ~4.2 s at 480 Hz

    void resetLocked() noexcept {
        count_ = 0;
        leadFloorNs_ = -1.0;
        head_ = 0;
        lastGyroNs_ = 0;
        lastGravityNs_ = 0;
        qCam_ = {};
        qEis_ = {};
        qStage1_ = {};
        qSmooth_ = {};
        wShort_ = {};
        rawIntegrated_ = {};
        horizonTilt_ = 0.0f;
        gravityTargetTilt_ = 0.0f;
        gravityHold_ = 0.0f;
        gravityValid_ = false;
    }

    // Mean of qSmooth over [t, t + windowNs] (9 evenly spaced taps, sign-aligned and renormalised: the taps lie
    // within a few degrees of each other, where the normalised sum is the geodesic mean to well under 0.01 deg).
    [[nodiscard]] Quat averageSmoothLocked(int64_t t, int64_t windowNs) const noexcept {
        StabilizerSample first{};
        if (!atLocked(t, first)) return {};
        if (windowNs <= 0) return first.qSmooth;
        constexpr int kTaps = 9;
        const Quat ref = first.qSmooth.normalized();
        float w = 0.0f, x = 0.0f, y = 0.0f, z = 0.0f;
        for (int i = 0; i < kTaps; ++i) {
            const int64_t ti = t + windowNs * i / (kTaps - 1);
            Quat q = ref;
            if (!smoothAtLocked(ti, q)) q = ref;
            q = q.normalized();
            if (q.w * ref.w + q.x * ref.x + q.y * ref.y + q.z * ref.z < 0.0f) q = {-q.w, -q.x, -q.y, -q.z};
            w += q.w;
            x += q.x;
            y += q.y;
            z += q.z;
        }
        return Quat{w, x, y, z}.normalized();
    }

    // qSmooth at time t; past the newest sample it continues at the last 20 ms's rate for up to
    // kLookaheadExtrapolateNs, then holds (late gyro data must not shrink the look-ahead window).
    [[nodiscard]] bool smoothAtLocked(int64_t t, Quat& out) const noexcept {
        StabilizerSample s{};
        if (!atLocked(t, s)) return false;
        out = s.qSmooth;
        if (count_ < 2) return true;
        const auto& last = getLocked(count_ - 1);
        if (t <= last.timeNs) return true;
        constexpr int64_t kRateSpanNs = 20'000'000;
        StabilizerSample prev{};
        if (!atLocked(last.timeNs - kRateSpanNs, prev) || prev.timeNs >= last.timeNs) return true;
        const float span = float(double(last.timeNs - prev.timeNs) * 1.0e-9);
        if (!(span > 0.0f)) return true;
        const Vec3 rate = (prev.qSmooth.conj() * last.qSmooth).logMap() * (1.0f / span);
        const float ahead = float(double(std::min<int64_t>(t - last.timeNs, kLookaheadExtrapolateNs)) * 1.0e-9);
        out = (last.qSmooth * Quat::expMap(rate * ahead)).normalized();
        return true;
    }

    void pushSampleLocked(const StabilizerSample& s) noexcept {
        if (count_ > 0 && s.timeNs <= ring_[(head_ + kSize - 1) % kSize].timeNs) return;
        ring_[head_] = s;
        head_ = (head_ + 1) % kSize;
        if (count_ < kSize) ++count_;
    }

    [[nodiscard]] const StabilizerSample& getLocked(std::size_t i) const noexcept {
        return ring_[(head_ + kSize - count_ + i) % kSize];
    }

    [[nodiscard]] bool atLocked(int64_t timeNs, StabilizerSample& out) const noexcept {
        if (count_ == 0) return false;
        const auto& first = getLocked(0);
        const auto& last = getLocked(count_ - 1);
        constexpr int64_t kMaxExtrapolateNs = 500'000'000;
        if (timeNs >= last.timeNs) {
            if (timeNs - last.timeNs > kMaxExtrapolateNs) return false;
            out = last;
            return true;
        }
        if (timeNs <= first.timeNs) {
            if (first.timeNs - timeNs > kMaxExtrapolateNs) return false;
            out = first;
            return true;
        }
        std::size_t lo = 0, hi = count_ - 1;
        while (hi - lo > 1) {
            const std::size_t mid = (lo + hi) / 2;
            if (getLocked(mid).timeNs <= timeNs) lo = mid;
            else hi = mid;
        }
        const auto& a = getLocked(lo);
        const auto& b = getLocked(hi);
        const float t = float(double(timeNs - a.timeNs) / double(b.timeNs - a.timeNs));
        out.timeNs = timeNs;
        out.qCam = Quat::slerp(a.qCam, b.qCam, t);
        out.qSmooth = Quat::slerp(a.qSmooth, b.qSmooth, t);
        out.qEis = Quat::slerp(a.qEis, b.qEis, t);
        out.horizonTilt = a.horizonTilt + t * (b.horizonTilt - a.horizonTilt);
        out.horizonValid = a.horizonValid || b.horizonValid;
        out.rawIntegrated = a.rawIntegrated + (b.rawIntegrated - a.rawIntegrated) * t;
        return true;
    }

    // Look-ahead averaging window cap (simulated best of 150/200/250 ms over 55 adversarial scenarios) and how far
    // the smoothed path is extrapolated past the newest gyro sample.
    static constexpr int64_t kLookaheadWindowCapNs = 150'000'000;  // default; StabilizerTuning.lookaheadCapMs
    int64_t lookaheadCapNs_ = kLookaheadWindowCapNs;
    static constexpr int64_t kLookaheadExtrapolateNs = 40'000'000;
    mutable std::mutex mutex_;
    mutable double leadFloorNs_ = -1.0;  // causal look time floor (sampleFrame, under mutex_)
    bool enabled_ = false;
    float baseTauSec_ = 1.0f;
    float stabZoom_ = 1.0f;
    bool levelHorizon_ = false;
    bool horizonRenderable_ = true;
    int32_t sensorOrientation_ = 90;
    int32_t lensFacing_ = 1;  // Back camera default
    float roomX_ = 0.0f, roomY_ = 0.0f, roomRoll_ = 0.0f;

    int64_t lastGyroNs_ = 0;
    int64_t lastGravityNs_ = 0;
    Quat qCam_{};
    Quat qEis_{};
    Quat qStage1_{};
    Quat qSmooth_{};
    Vec3 wShort_{};
    Vec3 rawIntegrated_{};
    float horizonTilt_ = 0.0f;
    float gravityTargetTilt_ = 0.0f;
    float gravityHold_ = 0.0f;  // Rawr 17U fork: the hold the tilt is measured from, a multiple of 90 degrees
    bool gravityValid_ = false;

    std::array<StabilizerSample, kSize> ring_{};
    std::size_t head_ = 0;
    std::size_t count_ = 0;
};

struct StabilizerGeometryInput {
    uint32_t rawWidth = 0, rawHeight = 0;
    uint32_t keptX = 0, keptY = 0, keptWidth = 0, keptHeight = 0;
    uint32_t cropX = 0, cropY = 0;
    uint32_t sourceWidth = 0, sourceHeight = 0;  // RAW footprint of record window (outputWidth * sensorScale)
    uint32_t outputWidth = 0, outputHeight = 0;
    uint32_t sensorScale = 1;                    // 1 for 1:1 (4K), 2 for 2x reduction (1080p)
    bool resampled = false;
    bool warpShaderAvailable = false;
    bool turnShaderAvailable = false;
    bool levelHorizon = false;
    float focalPx = 0.0f;                        // Focal length in RAW pixels
    float stabZoom = 1.0f;                       // Extra crop zoom (e.g. 1.06 Standard, 1.12 Strong) for margin
    // Without horizon levelling: roll may use up to ~4.6 deg (80% of what fits) instead of the old ~2 deg cap.
    // Walking sways the phone +-2-4 deg of roll per stride; a smaller cap let a visible side-to-side tilt through.
    bool wideRoll = false;
};

// Roll room without horizon levelling, from the largest roll that fits the crop (maxRoll).
[[nodiscard]] inline float unlevelledRollRoom(float maxRoll, bool wideRoll) noexcept {
    // Wide: 80% / 0.08 rad (tmp/audit_sim roll sway, Nov 30): walking tilt 0.57 -> 0.03 deg rms (+-2.5 deg sway),
    // 1.58 -> 0.71 (+-4 deg); 100% gained little more and cost running +15% pitch/yaw shake (it takes their room).
    return wideRoll ? std::min(maxRoll * 0.80f, 0.080f) : std::min(maxRoll * 0.35f, 0.035f);
}

// Solves the per-frame 3D rolling-shutter homography + exact 15-point boundary margin guarantee,
// and computes the room {roomX, roomY, roomRoll} to publish back to StabilizerEngine.
[[nodiscard]] inline StabilizerWarpPlan solveStabilizerWarp(const StabilizerGeometryInput& g,
                                                            const StabilizerFrameMotion& motion,
                                                            float lockedHorizonScale,
                                                            float& outRoomXRad,
                                                            float& outRoomYRad,
                                                            float& outRoomRollRad,
                                                            float maxLambda = 1.0f) noexcept {
    StabilizerWarpPlan plan{};
    outRoomXRad = outRoomYRad = outRoomRollRad = 0.0f;
    if (!(g.focalPx > 0.0f) || g.resampled || (g.sensorScale != 1u && g.sensorScale != 2u) ||
        g.sourceWidth == 0 || g.sourceHeight == 0 || g.outputWidth == 0 || g.outputHeight == 0) {
        return plan;
    }

    const uint32_t keptW = g.keptWidth > 0 ? g.keptWidth : g.rawWidth;
    const uint32_t keptH = g.keptHeight > 0 ? g.keptHeight : g.rawHeight;
    constexpr int32_t kApron = 8;
    const int32_t cx = int32_t(g.cropX), cy = int32_t(g.cropY);
    const int32_t sw = int32_t(g.sourceWidth), sh = int32_t(g.sourceHeight);
    const int32_t left = cx - int32_t(g.keptX) - kApron;
    const int32_t right = int32_t(g.keptX + keptW) - (cx + sw) - kApron;
    const int32_t top = cy - int32_t(g.keptY) - kApron;
    const int32_t bottom = int32_t(g.keptY + keptH) - (cy + sh) - kApron;
    const float marginX = float(std::max(0, std::min(left, right)));
    const float marginY = float(std::max(0, std::min(top, bottom)));
    if (!(marginX >= 2.0f || marginY >= 2.0f)) {
        return plan;
    }

    const float halfW = 0.5f * float(sw);
    const float halfH = 0.5f * float(sh);
    const bool subpixelCapable = (g.sensorScale == 1u) && (g.warpShaderAvailable || g.turnShaderAvailable);
    const bool levelling = subpixelCapable && g.levelHorizon && g.turnShaderAvailable;
    const float baseZoomScale = subpixelCapable ? (1.0f / std::clamp(g.stabZoom, 1.0f, 1.25f)) : 1.0f;
    const float scale = levelling ? std::min(baseZoomScale, std::clamp(lockedHorizonScale, 1.0f / 1.25f, 1.0f / 1.10f))
                                  : baseZoomScale;

    const auto fits2d = [&](float angle) {
        const float c = std::cos(angle), sn = std::fabs(std::sin(angle));
        return scale * (halfW * c + halfH * sn) <= halfW + marginX &&
               scale * (halfW * sn + halfH * c) <= halfH + marginY;
    };
    float maxRoll = 0.0f;
    if (subpixelCapable && fits2d(0.0f)) {
        // Turn shader ring covers ~10 deg (0.17 rad); standard warp ring covers ~4 deg (0.07 rad).
        // Wide roll searches further: slicesFit below still caps each frame by the shader's tile ring and routes
        // large excursions to the turn pipeline, so the bound here only sizes the margin budget.
        const float unlevelledHi = g.wideRoll ? (g.turnShaderAvailable ? 0.10f : 0.07f)
                                              : (g.turnShaderAvailable && !g.warpShaderAvailable ? 0.07f : 0.055f);
        float lo = 0.0f, hi = levelling ? 0.17f : unlevelledHi;
        for (int i = 0; i < 16; ++i) {
            const float mid = 0.5f * (lo + hi);
            (fits2d(mid) ? lo : hi) = mid;
        }
        maxRoll = lo;
    }

    const float roomX = std::max(0.0f, halfW + marginX - scale * halfW);
    const float roomY = std::max(0.0f, halfH + marginY - scale * halfH);
    const float rollRoom = levelling ? maxRoll : unlevelledRollRoom(maxRoll, g.wideRoll);
    const float activeRoll = motion.valid ? std::min(std::fabs(motion.midShake.z), rollRoom) : 0.0f;
    const float cr = std::cos(activeRoll), sr = std::sin(activeRoll);
    const float effRoomX = std::max(0.0f, halfW + marginX - scale * (halfW * cr + halfH * sr));
    const float effRoomY = std::max(0.0f, halfH + marginY - scale * (halfW * sr + halfH * cr));
    outRoomXRad = effRoomX / g.focalPx;
    outRoomYRad = effRoomY / g.focalPx;
    // Without horizon levelling the roll budget is a share of what fits (unlevelledRollRoom); the pitch/yaw room
    // above already shrinks by the roll actually in use.
    outRoomRollRad = rollRoom;

    plan.active = true;
    plan.subpixel = subpixelCapable;
    plan.horizonLevelling = levelling;
    plan.scale = scale;
    plan.centerX = float(g.cropX) + halfW;
    plan.centerY = float(g.cropY) + halfH;
    plan.focalPx = g.focalPx;
    // Over the source window's rows, as the shader walks them (the 2x pass reads twice the output's rows: at
    // 1/outputHeight the bottom half of a warped 1080p frame took the last slice's rolling-shutter correction).
    plan.invOutHeight = 1.0f / std::max(float(sh), 1.0f);
    plan.maxRollRad = levelling ? maxRoll : outRoomRollRad;

    // Initialize identity scaled homography rows.
    auto writeSlices = [&](const std::array<Quat, kStabilizerSlices>& quats) {
        for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
            const auto m = quats[k].toHomographyRows(scale);
            plan.warpRows[k * 3u + 0] = {m[0], m[1], m[2], 0.0f};
            plan.warpRows[k * 3u + 1] = {m[3], m[4], m[5], 0.0f};
            plan.warpRows[k * 3u + 2] = {m[6], m[7], m[8], 0.0f};
        }
    };

    std::array<Quat, kStabilizerSlices> identityQuats{};
    writeSlices(identityQuats);
    // A tile's corner pixel is 15.5 px from its centre; the ring-less pass holds samples up to 14.5 px away (1 px
    // goes to the tile's even position, 0.5 to the bilinear neighbour). 14.25 leaves a quarter pixel in hand.
    constexpr float kTightReach = 14.25f;
    plan.tightTile = subpixelCapable && !levelling && scale * 15.5f <= kTightReach;
    if (!motion.valid) return plan;

    plan.midShiftX = -motion.midShake.y * g.focalPx;
    plan.midShiftY = motion.midShake.x * g.focalPx;

    if (!subpixelCapable) {
        // Fallback path (1080p 2x reduction or non-fast-path 4K): even RAW pixel crop shifts.
        const float maxEvenX = float(int32_t(roomX) & ~1);
        const float maxEvenY = float(int32_t(roomY) & ~1);
        const float clampedX = std::clamp(plan.midShiftX, -maxEvenX, maxEvenX);
        const float clampedY = std::clamp(plan.midShiftY, -maxEvenY, maxEvenY);
        plan.evenShiftX = int32_t(std::lround(clampedX * 0.5f)) * 2;
        plan.evenShiftY = int32_t(std::lround(clampedY * 0.5f)) * 2;
        return plan;
    }

    // Clamp each slice's roll to maxRoll first so horizon tilt beyond 9.7 deg clamps roll cleanly without killing X/Y.
    std::array<Quat, kStabilizerSlices> targetQuats{};
    const float rollCap = plan.maxRollRad;
    for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
        Vec3 rv = motion.sliceQuats[k].logMap();
        rv.z = std::clamp(rv.z, -rollCap, rollCap);
        targetQuats[k] = Quat::expMap(rv);
    }

    // Check 15 boundary points (left, center, right across 5 horizontal slices) against exact sensor margins,
    // plus intra-tile deviation cap so warpRgbAt never exceeds its shared-memory tile ring.
    const float minSrcX = float(g.cropX) - marginX;
    const float maxSrcX = float(g.cropX + g.sourceWidth) + marginX;
    const float minSrcY = float(g.cropY) - marginY;
    const float maxSrcY = float(g.cropY + g.sourceHeight) + marginY;
    const float xSamples[3] = {float(g.cropX) + 0.5f, plan.centerX, float(g.cropX + g.sourceWidth) - 0.5f};

    auto evalRefined = [&](float ox, float oy, float rn, float& sx, float& sy) {
        float sx0 = 0.0f, sy0 = 0.0f;
        evalWarpHomography(plan, ox, oy, rn, sx0, sy0);
        const float rnRefined = (sy0 - float(g.cropY)) / std::max(float(g.sourceHeight), 1.0f);
        evalWarpHomography(plan, ox, oy, rnRefined, sx, sy);
    };

    const float maxRingExcursion = g.turnShaderAvailable ? 5.0f : 3.0f;
    float maxTileReach = 0.0f;  // the farthest a sample lands from its tile centre's own sample (sensor px)
    auto slicesFit = [&](float lambda, float& outMaxTileExc) {
        std::array<Quat, kStabilizerSlices> trial{};
        for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
            trial[k] = Quat::slerp(Quat{}, targetQuats[k], lambda);
        }
        writeSlices(trial);
        outMaxTileExc = 0.0f;
        maxTileReach = 0.0f;
        for (int sIdx = 0; sIdx <= 8; ++sIdx) {
            const float rn = float(sIdx) / 8.0f;
            const float oy = float(g.cropY) + 0.5f + rn * float(g.sourceHeight - 1u);
            for (float ox : xSamples) {
                float sx1 = 0.0f, sy1 = 0.0f;
                evalRefined(ox, oy, rn, sx1, sy1);
                if (sx1 < minSrcX + 1.0f || sx1 > maxSrcX - 1.0f || sy1 < minSrcY + 1.0f || sy1 > maxSrcY - 1.0f) return false;
                // Check worst-case intra-tile excursion relative to a 16-px half-tile center
                // so warpRgbAt never clips its shared-memory RGB ring (even on ultrawide f=1500).
                const float tileCenterX = std::clamp(ox, float(g.cropX) + 16.0f, float(g.cropX + g.sourceWidth) - 16.0f);
                const float tileCenterY = std::clamp(oy, float(g.cropY) + 16.0f, float(g.cropY + g.sourceHeight) - 16.0f);
                float cx1 = 0.0f, cy1 = 0.0f;
                evalRefined(tileCenterX, tileCenterY, (tileCenterY - float(g.cropY)) / std::max(float(g.sourceHeight), 1.0f), cx1, cy1);
                const float excX = std::fabs((sx1 - cx1) - (ox - tileCenterX));
                const float excY = std::fabs((sy1 - cy1) - (oy - tileCenterY));
                outMaxTileExc = std::max(outMaxTileExc, std::max(excX, excY));
                maxTileReach = std::max(maxTileReach, std::max(std::fabs(sx1 - cx1), std::fabs(sy1 - cy1)));
                if (excX > maxRingExcursion || excY > maxRingExcursion) return false;
            }
        }
        return true;
    };

    const float startLambda = std::isfinite(maxLambda) ? std::clamp(maxLambda, 0.0f, 1.0f) : 1.0f;
    float lambda = startLambda;
    float maxTileExc = 0.0f;
    if (!slicesFit(startLambda, maxTileExc)) {
        float lo = 0.0f, hi = startLambda;
        for (int iter = 0; iter < 12; ++iter) {
            const float mid = 0.5f * (lo + hi);
            float exc = 0.0f;
            (slicesFit(mid, exc) ? lo : hi) = mid;
        }
        lambda = lo;
        (void)slicesFit(lambda, maxTileExc);
    }
    // The excursion above also counts the zoom pulling samples towards the tile centre (2.6 px at 1.20x, 3.1 px at
    // Strong's 1.25x), which needs no ring: a frame the ring-less pass can draw is not sent to the turn pass.
    // The same reach decides the turn pass: the warp pass's 2-cell ring holds samples up to 18.5 px from the centre.
    plan.tightTile = !levelling && maxTileReach <= kTightReach;
    if (maxTileReach > kTightReach + 4.0f && g.turnShaderAvailable) {
        plan.horizonLevelling = true;  // Route large-excursion ultrawide perspective to turnPipeline_ (kRgbRing = 6).
    }
    plan.dampingLambda = lambda;
    const Vec3 midApplied = Quat::slerp(Quat{}, targetQuats[kStabilizerSlices / 2], lambda).logMap();
    plan.appliedRollRad = -midApplied.z;
    plan.midShiftX = -midApplied.y * g.focalPx;
    plan.midShiftY = midApplied.x * g.focalPx;
    const float maxEvenX = float(int32_t(roomX) & ~1);
    const float maxEvenY = float(int32_t(roomY) & ~1);
    plan.evenShiftX = int32_t(std::lround(std::clamp(plan.midShiftX, -maxEvenX, maxEvenX) * 0.5f)) * 2;
    plan.evenShiftY = int32_t(std::lround(std::clamp(plan.midShiftY, -maxEvenY, maxEvenY) * 0.5f)) * 2;
    return plan;
}

// Rawr 17U fork: CLOCK_MONOTONIC time of the last recorded frame the stabilisation was applied to (a warp in the fast
// path); 0 = never. The lens OIS is turned off only while this is recent (video/NativeStabilizer.kt).
inline std::atomic<int64_t>& stabilizerAppliedNs() noexcept {
    static std::atomic<int64_t> value{0};
    return value;
}

// Rawr 17U fork: what the stabiliser will be able to do in the take being prepared (VideoRecorder::stabilizerReach),
// so the viewfinder before the press shows what the recording will: 2 the sub-pixel warp with its crop zoom, 1 the
// 2-pixel crop steps with no zoom (the full processing path, Lighter stabilisation), 0 nothing, -1 not known.
// Dec 17 on the 17U: at 1080p the viewfinder showed no zoom and the recording 1.20x (the picture jumped in at REC);
// with highlight reconstruction on, the viewfinder showed 1.20x and the recording none (it jumped out).
inline std::atomic<int>& stabilizerReachHint() noexcept {
    static std::atomic<int> value{-1};
    return value;
}

// Compute optimal fixed horizon-levelling scale (1/zoom) for a take's sensor margins.
[[nodiscard]] inline float computeHorizonLevelScale(uint32_t sourceWidth, uint32_t sourceHeight,
                                                    float marginX, float marginY) noexcept {
    constexpr float kLevelTurn = 0.157f;  // ~9 degrees
    constexpr float kMinLevelZoom = 1.10f, kMaxLevelZoom = 1.25f;
    const float halfW = 0.5f * float(sourceWidth);
    const float halfH = 0.5f * float(sourceHeight);
    if (!(halfW > 0.0f && halfH > 0.0f)) return 1.0f / kMinLevelZoom;
    const float c = std::cos(kLevelTurn), sn = std::sin(kLevelTurn);
    const float fit = std::min((halfW + marginX) / (halfW * c + halfH * sn),
                               (halfH + marginY) / (halfW * sn + halfH * c));
    return std::clamp(fit, 1.0f / kMaxLevelZoom, 1.0f / kMinLevelZoom);
}

struct StabilizerFrameTiming {
    int64_t row0MidExposureNs = 0;  // CLOCK_BOOTTIME at sensor row 0's exposure midpoint (sensorNs + exposureNs / 2)
    int64_t fullSensorSkewNs = 0;   // Rolling-shutter readout duration across full rawHeight
    float focalPx = 0.0f;
    int64_t lookaheadNs = 0;        // > 0 when this frame is rendered late (VideoLookahead): future gyro known

    [[nodiscard]] StabilizerFrameQuery cropQuery(uint32_t cropY, uint32_t sourceHeight, uint32_t rawHeight,
                                                 bool levelHorizon) const noexcept {
        if (row0MidExposureNs <= 0 || rawHeight == 0)
            return {row0MidExposureNs, row0MidExposureNs, row0MidExposureNs, levelHorizon};
        const double invH = 1.0 / double(rawHeight);
        const int64_t startNs = row0MidExposureNs + int64_t(std::llround(double(fullSensorSkewNs) * double(cropY) * invH));
        const int64_t endNs = row0MidExposureNs +
                              int64_t(std::llround(double(fullSensorSkewNs) * double(cropY + sourceHeight) * invH));
        return {(startNs + endNs) / 2, startNs, std::max(startNs, endNs), levelHorizon};
    }
};

inline StabilizerEngine& stabilizerEngine() noexcept {
    static StabilizerEngine engine;
    return engine;
}

class StabilizerLiveFrameState {
   public:
    void store(const StabilizerFrameTiming& t) noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        timing_ = t;
    }
    [[nodiscard]] StabilizerFrameTiming load() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return timing_;
    }

   private:
    mutable std::mutex mutex_;
    StabilizerFrameTiming timing_{};
};

inline StabilizerLiveFrameState& stabilizerLiveFrame() noexcept {
    static StabilizerLiveFrameState state;
    return state;
}

// Rawr 17U fork: the idle video viewfinder is stabilised like the recording (RawDevelopRecorder computes it per frame,
// PresentRecorder applies it), so OIS is off before a take and pressing record changes nothing on screen: OIS turning
// off ~0.3 s into the clip moved the picture ~4 px/frame for 0.1 s (round 2, Dec 13), and the viewfinder zoomed in
// by the stabilisation crop at the press. Source position for output o, in source UV:
// n = (o - c) / f, p = rows * (n, 1), source = c + f * p.xy / p.z (the recorder's mid-slice homography).
struct PresentStabilizerWarp {
    bool active = false;
    float cu = 0.5f, cv = 0.5f;  // record window centre (source UV)
    float fu = 1.0f, fv = 1.0f;  // focal length / source width, / source height
    float scale = 1.0f;          // the zoom in rows, as a sampling scale (1/zoom)
    std::array<float, 9> rows{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
};
// The sampling scale (1/zoom) the idle or live video viewfinder was last shown with, Level horizon's zoom included;
// -1 = no stabilised viewfinder frame shown yet. Tap-to-focus and face boxes map through it
// (SessionEngine::previewVideoCropRectLocked).
inline std::atomic<float>& stabilizerViewfinderScale() noexcept {
    static std::atomic<float> value{-1.0f};
    return value;
}
// Set and cleared around one present on the render thread.
inline PresentStabilizerWarp& presentStabilizerWarp() noexcept {
    thread_local PresentStabilizerWarp warp;
    return warp;
}

}  // namespace rawrcam::geometry
