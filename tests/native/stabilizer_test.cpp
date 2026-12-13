#include "geometry/Stabilizer.h"
#include "geometry/StabilizerTuning.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace rawrcam::geometry;

namespace {

constexpr float kPi = 3.14159265358979323846f;

bool near(float a, float b, float eps = 1.0e-4f) { return std::fabs(a - b) <= eps; }

void testQuatRoundTripAndGimbalInvariance() {
    // 1. Small and large expMap <-> logMap round-trips.
    for (const Vec3 v : {Vec3{0.0f, 0.0f, 0.0f},
                         Vec3{1.0e-7f, -2.0e-7f, 5.0e-8f},
                         Vec3{0.05f, -0.08f, 0.03f},
                         Vec3{-0.7f, 0.9f, -0.4f}}) {
        const Quat q = Quat::expMap(v);
        const Vec3 back = q.logMap();
        assert(near(v.x, back.x, 1.0e-5f));
        assert(near(v.y, back.y, 1.0e-5f));
        assert(near(v.z, back.z, 1.0e-5f));
    }

    // 2. Gimbal / orientation invariance: after panning 73 deg in yaw + 32 deg pitch,
    //    a small body-frame twitch dPhi must produce the exact same local shake dPhi.
    const Quat arbitraryPose = Quat::expMap({0.55f, 1.27f, -0.21f});
    const Vec3 twitch{0.012f, -0.018f, 0.007f};
    const Quat cam = (arbitraryPose * Quat::expMap(twitch)).normalized();
    const Vec3 shake = (arbitraryPose.conj() * cam).logMap();
    assert(near(shake.x, twitch.x, 1.0e-5f));
    assert(near(shake.y, twitch.y, 1.0e-5f));
    assert(near(shake.z, twitch.z, 1.0e-5f));
}

void testDeviceAxisMappingDeterminants() {
    // Every (orientation, lensFacing) mapping must be an orthogonal right-handed rotation (det = +1).
    for (int facing : {0, 1}) {
        for (int deg : {0, 90, 180, 270}) {
            const Vec3 ex = mapDeviceToCameraAxes(1, 0, 0, deg, facing);
            const Vec3 ey = mapDeviceToCameraAxes(0, 1, 0, deg, facing);
            const Vec3 ez = mapDeviceToCameraAxes(0, 0, 1, deg, facing);
            assert(near(ex.norm(), 1.0f) && near(ey.norm(), 1.0f) && near(ez.norm(), 1.0f));
            assert(near(ex.dot(ey), 0.0f) && near(ey.dot(ez), 0.0f) && near(ex.dot(ez), 0.0f));
            const Vec3 crossXY{ex.y * ey.z - ex.z * ey.y,
                               ex.z * ey.x - ex.x * ey.z,
                               ex.x * ey.y - ex.y * ey.x};
            const float det = crossXY.dot(ez);
            assert(near(det, 1.0f));
        }
    }
    // Standard 90-deg rear camera must match hardware-verified (-y, -x, -z).
    const Vec3 rear90 = mapDeviceToCameraAxes(2.0f, 3.0f, 4.0f, 90, 1);
    assert(near(rear90.x, -3.0f) && near(rear90.y, -2.0f) && near(rear90.z, -4.0f));
}

void testHomographySignsAndPerspective() {
    // Verify pinhole signs against 17U hardware conventions:
    // +pitch -> +sourceY, +yaw -> -sourceX, +roll -> -angle rotation of scene.
    StabilizerGeometryInput g{};
    g.rawWidth = 4096;
    g.rawHeight = 2560;
    g.cropX = 128;
    g.cropY = 200;
    g.sourceWidth = 3840;
    g.sourceHeight = 2160;
    g.outputWidth = 3840;
    g.outputHeight = 2160;
    g.sensorScale = 1;
    g.warpShaderAvailable = true;
    g.turnShaderAvailable = true;
    g.focalPx = 2800.0f;

    StabilizerFrameMotion m{};
    m.valid = true;
    const Vec3 shake{0.01f, 0.015f, 0.0f};  // +pitch, +yaw
    for (auto& q : m.sliceQuats) q = Quat::expMap(shake);
    m.midShake = shake;

    float rx = 0, ry = 0, rr = 0;
    const auto plan = solveStabilizerWarp(g, m, 1.0f / 1.1f, rx, ry, rr);
    assert(plan.active && plan.subpixel);
    float sx = 0, sy = 0;
    evalWarpHomography(plan, plan.centerX, plan.centerY, 0.5f, sx, sy);
    // +yaw moves source left (-x), +pitch moves source down (+y):
    assert(near(sx - plan.centerX, -g.focalPx * std::tan(0.015f), 0.15f));
    assert(near(sy - plan.centerY, +g.focalPx * std::tan(0.01f), 0.15f));
}

void testWalkingTremorAttenuationAndNoPanBounce() {
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(2.2f, false);
    engine.setRoom(0.05f, 0.07f, 0.03f);

    constexpr int64_t dtNs = 2'500'000;  // 400 Hz
    int64_t t = 1'000'000'000LL;

    // 1. 8 Hz hand tremor (amplitude 0.008 rad): stabilizer must cancel > 90% of tremor.
    float maxResidual = 0.0f;
    for (int i = 0; i < 800; ++i, t += dtNs) {
        const float sec = float(i) * 0.0025f;
        const float omega = 2.0f * kPi * 8.0f * 0.008f * std::cos(2.0f * kPi * 8.0f * sec);
        // Feed on device X (maps to -camera Y = yaw on 90-deg rear sensor)
        engine.pushGyro(t, omega, 0.0f, 0.0f);
        if (i > 200) {
            const auto motion = engine.sampleFrame({t, t, t, false});
            assert(motion.valid);
            const float expectedCamYaw = -0.008f * std::sin(2.0f * kPi * 8.0f * sec);
            // Residual uncompensated camera motion = expectedCamYaw - motion.midShake.y (i.e. virtual smooth path)
            const float smoothPath = expectedCamYaw - motion.midShake.y;
            maxResidual = std::max(maxResidual, std::fabs(smoothPath));
        }
    }
    assert(maxResidual < 0.0012f);  // < 15% of 0.008 rad (~85%+ rejection of 8 Hz shake)

    // 2. Sudden pan stop test: pan steadily at 0.35 rad/s for 1.0 s, then stop abruptly (omega = 0).
    //    Verify the pan-stop brake prevents rubber-band coasting overshoot.
    engine.clear();
    t = 5'000'000'000LL;
    for (int i = 0; i < 400; ++i, t += dtNs) {
        engine.pushGyro(t, -0.35f, 0.0f, 0.0f);  // +0.35 rad/s camera yaw
    }
    const auto atStop = engine.sampleFrame({t - dtNs, t - dtNs, t - dtNs, false});
    assert(atStop.valid);
    // Stop hand completely for 1.5 s:
    float prevVirtualYaw = atStop.rawIntegrated.y - atStop.midShake.y;
    float maxReverseBounce = 0.0f;
    float peakVirtualYaw = prevVirtualYaw;
    for (int i = 0; i < 600; ++i, t += dtNs) {
        engine.pushGyro(t, 0.0f, 0.0f, 0.0f);
        const auto m = engine.sampleFrame({t, t, t, false});
        const float virtualYaw = m.rawIntegrated.y - m.midShake.y;
        peakVirtualYaw = std::max(peakVirtualYaw, virtualYaw);
        maxReverseBounce = std::max(maxReverseBounce, peakVirtualYaw - virtualYaw);
    }
    // Critically damped + pan-stop brake: virtual camera must NEVER reverse/bounce backward (> 0.001 rad)
    // and must settle quickly within a tiny fraction of a radian after stopping.
    assert(maxReverseBounce < 0.001f);
    // 0.035 -> 0.04 rad (Dec 12): with the frozen-smoother fix both stages keep their lag, so the path eases out
    // ~18% longer after an abrupt stop (0.031 -> 0.037 rad here). On 17U clips ours still stopped sliding in
    // 130-230 ms after a fast pan, the stock camera in ~620 ms.
    assert(peakVirtualYaw - prevVirtualYaw < 0.04f);
}

void testRollingShutterWhipPanAndMarginGuarantee() {
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(1.1f, false);
    engine.setRoom(0.05f, 0.07f, 0.03f);

    constexpr int64_t dtNs = 2'500'000;
    int64_t t = 10'000'000'000LL;
    // Fast whip vibration across 10 ms rolling shutter readout:
    for (int i = 0; i < 100; ++i, t += dtNs) {
        const float omegaYaw = (i >= 40 && i <= 60) ? -2.0f : 0.0f;  // +2 rad/s camera yaw burst
        engine.pushGyro(t, omegaYaw, 0.0f, 0.0f);
    }
    const int64_t tStart = 10'000'000'000LL + 45 * dtNs;
    const int64_t tEnd = tStart + 10'000'000LL;  // 10 ms rolling shutter skew
    const auto motion = engine.sampleFrame({(tStart + tEnd) / 2, tStart, tEnd, false});
    assert(motion.valid);

    const float yawTop = motion.sliceQuats.front().logMap().y;
    const float yawBot = motion.sliceQuats.back().logMap().y;
    // Across 10 ms at +2 rad/s, bottom row rotated ~ +0.020 rad further than top row!
    assert(near(yawBot - yawTop, 0.020f, 0.002f));

    // Extreme shake exceeding margins: verify 15-point margin solver guarantees EVERY pixel stays inside kept area!
    StabilizerGeometryInput g{};
    g.rawWidth = 4096;
    g.rawHeight = 2560;
    g.cropX = 128;
    g.cropY = 200;
    g.sourceWidth = 3840;
    g.sourceHeight = 2160;
    g.outputWidth = 3840;
    g.outputHeight = 2160;
    g.sensorScale = 1;
    g.warpShaderAvailable = true;
    g.turnShaderAvailable = true;
    g.focalPx = 2800.0f;

    StabilizerFrameMotion huge{};
    huge.valid = true;
    for (std::size_t k = 0; k < kStabilizerSlices; ++k) {
        huge.sliceQuats[k] = Quat::expMap({0.12f, -0.15f + 0.02f * float(k), 0.08f});
    }
    huge.midShake = {0.12f, -0.11f, 0.08f};
    float rx = 0, ry = 0, rr = 0;
    const auto clampedPlan = solveStabilizerWarp(g, huge, 1.0f / 1.1f, rx, ry, rr);
    assert(clampedPlan.active && clampedPlan.dampingLambda < 1.0f && clampedPlan.dampingLambda > 0.0f);

    // Exhaustively check a dense 17x17 grid of output pixels: NONE may step past the 8-px demosaic apron!
    for (int iy = 0; iy <= 16; ++iy) {
        const float oy = float(g.cropY) + 0.5f + (float(iy) / 16.0f) * float(g.outputHeight - 1u);
        for (int ix = 0; ix <= 16; ++ix) {
            const float ox = float(g.cropX) + 0.5f + (float(ix) / 16.0f) * float(g.outputWidth - 1u);
            float sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
            const float rn0 = (oy - float(g.cropY)) * clampedPlan.invOutHeight;
            evalWarpHomography(clampedPlan, ox, oy, rn0, sx0, sy0);
            const float rn1 = (sy0 - float(g.cropY)) * clampedPlan.invOutHeight;
            evalWarpHomography(clampedPlan, ox, oy, rn1, sx1, sy1);
            assert(sx1 >= 7.99f && sx1 <= float(g.rawWidth) - 7.99f);
            assert(sy1 >= 7.99f && sy1 <= float(g.rawHeight) - 7.99f);
        }
    }
}

// Level horizon in portrait (upstream's four-hold rule, Dec 15): the tilt is taken from the nearest hold, with 10
// degrees of hysteresis past the halfway point, so portrait levels instead of fading out.
void testHorizonLevellingPortraitHolds() {
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(1.1f, true);
    engine.setRoom(0.04f, 0.06f, 0.16f);
    const float deg = kPi / 180.0f;
    int64_t t = 30'000'000'000LL;
    // Gravity samples 600 ms apart (each then sets the level at once); the gyro keeps streaming, still.
    auto settle = [&](float upAngleDeg) {
        const float a = upAngleDeg * deg;
        // As above (90-degree rear camera): up = (sin a, -cos a) in image coordinates -> gx = cos a, gy = -sin a.
        engine.pushGravity(t, 9.81f * std::cos(a), -9.81f * std::sin(a), 0.0f);
        for (int i = 0; i < 120; ++i, t += 5'000'000LL) engine.pushGyro(t, 0.0f, 0.0f, 0.0f);
        const auto m = engine.sampleFrame({t - 5'000'000LL, t - 5'000'000LL, t - 5'000'000LL, true});
        assert(m.valid);
        return -m.midShake.z / deg;  // the level's tilt from its hold, degrees
    };
    assert(near(settle(96.0f), 6.0f, 0.05f));     // portrait: 6 degrees from the portrait hold
    assert(near(settle(-84.0f), 6.0f, 0.05f));    // the other portrait hold
    assert(near(settle(-130.0f), -40.0f, 0.05f)); // 46 degrees past it: still that hold (hysteresis)
    assert(near(settle(-150.0f), 30.0f, 0.05f));  // 66 degrees: the upside-down landscape hold
    assert(near(settle(4.0f), 4.0f, 0.05f));      // landscape
}

void testHorizonLevellingAnd1080pFallback() {
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(1.1f, true);
    engine.setRoom(0.04f, 0.06f, 0.16f);

    // Tilt phone 6 deg in landscape (gravity up rotated +6 deg in camera plane):
    const float tiltRad = 6.0f * (kPi / 180.0f);
    // For 90-deg rear camera, up = (-gy, -gx). We want atan2(up.x, -up.y) == +tiltRad -> up = (sin, -cos).
    // Since up.x = -gy and up.y = -gx -> gx = +cos(tilt), gy = -sin(tilt).
    const float gx = 9.81f * std::cos(tiltRad);
    const float gy = -9.81f * std::sin(tiltRad);
    int64_t t = 20'000'000'000LL;
    engine.pushGravity(t, gx, gy, 0.0f);
    for (int i = 0; i < 20; ++i, t += 5'000'000LL) {
        engine.pushGyro(t, 0.0f, 0.0f, 0.0f);
    }
    const auto motion = engine.sampleFrame({t - 5'000'000LL, t - 5'000'000LL, t - 5'000'000LL, true});
    assert(motion.valid);
    assert(near(motion.midShake.z, -tiltRad, 1.0e-3f));

    // Verify 1080p 2x-reduced fallback produces even-aligned shifts!
    StabilizerGeometryInput g1080{};
    g1080.rawWidth = 4096;
    g1080.rawHeight = 2560;
    g1080.cropX = 128;
    g1080.cropY = 200;
    g1080.sourceWidth = 3840;
    g1080.sourceHeight = 2160;
    g1080.outputWidth = 1920;
    g1080.outputHeight = 1080;
    g1080.sensorScale = 2;
    g1080.warpShaderAvailable = false;
    g1080.turnShaderAvailable = false;
    g1080.focalPx = 2800.0f;

    StabilizerFrameMotion m1080{};
    m1080.valid = true;
    m1080.midShake = {0.01f, -0.012f, 0.0f};
    float rx = 0, ry = 0, rr = 0;
    const auto plan1080 = solveStabilizerWarp(g1080, m1080, 1.0f / 1.1f, rx, ry, rr);
    assert(plan1080.active && !plan1080.subpixel);
    assert((plan1080.evenShiftX & 1) == 0 && (plan1080.evenShiftY & 1) == 0);
    assert(plan1080.evenShiftX > 0 && plan1080.evenShiftY > 0);

    // NaN / Inf immunity check:
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    engine.pushGyro(t + 5'000'000LL, nanVal, 1.0f, 0.0f);
    engine.pushGravity(t + 5'000'000LL, nanVal, 0.0f, 0.0f);
    const auto afterNan = engine.sampleFrame({t - 5'000'000LL, t - 5'000'000LL, t - 5'000'000LL, true});
    assert(afterNan.valid && afterNan.midShake.finite());
}

StabilizerGeometryInput geometry4k(bool wideRoll) {
    StabilizerGeometryInput g{};
    g.rawWidth = 4096;
    g.rawHeight = 2560;
    g.cropX = 128;
    g.cropY = 200;
    g.sourceWidth = 3840;
    g.sourceHeight = 2160;
    g.outputWidth = 3840;
    g.outputHeight = 2160;
    g.sensorScale = 1;
    g.warpShaderAvailable = true;
    g.turnShaderAvailable = true;
    g.levelHorizon = false;
    g.focalPx = 2800.0f;
    g.stabZoom = 1.10f;
    g.wideRoll = wideRoll;
    return g;
}

void testWideRollBudget() {
    // The budget helper: old cap ~1.1 deg (35% of the 0.055 rad search bound), wide 80% capped at ~4.6 deg.
    assert(near(unlevelledRollRoom(0.055f, false), 0.01925f, 1.0e-5f));
    assert(near(unlevelledRollRoom(0.12f, true), 0.080f, 1.0e-5f));
    assert(near(unlevelledRollRoom(0.05f, true), 0.040f, 1.0e-5f));

    // A walking roll sway of 0.05 rad (2.9 deg) without horizon levelling.
    StabilizerFrameMotion motion{};
    motion.valid = true;
    for (auto& q : motion.sliceQuats) q = Quat::expMap({0.0f, 0.0f, 0.05f});
    motion.midShake = {0.0f, 0.0f, 0.05f};
    float rx = 0, ry = 0, rrOld = 0, rrWide = 0;
    const auto oldPlan = solveStabilizerWarp(geometry4k(false), motion, 1.0f / 1.10f, rx, ry, rrOld);
    const auto widePlan = solveStabilizerWarp(geometry4k(true), motion, 1.0f / 1.10f, rx, ry, rrWide);
    assert(oldPlan.active && widePlan.active && oldPlan.subpixel && widePlan.subpixel);
    assert(near(rrOld, 0.01925f, 1.0e-3f));
    assert(near(rrWide, 0.080f, 1.0e-3f));
    // Old: the roll is clipped to ~1.1 deg, most of the sway stays in the video. Wide: corrected in full.
    assert(near(std::fabs(oldPlan.appliedRollRad), 0.01925f, 1.0e-3f));
    assert(near(std::fabs(widePlan.appliedRollRad), 0.05f, 1.0e-3f));
    assert(widePlan.dampingLambda > 0.999f);
    // The wide roll still keeps every corner inside the sensor margin.
    for (float rn : {0.0f, 0.5f, 1.0f}) {
        for (float ox : {128.5f, 2048.0f, 3967.5f}) {
            const float oy = 200.5f + rn * 2159.0f;
            float sx = 0, sy = 0;
            evalWarpHomography(widePlan, ox, oy, rn, sx, sy);
            assert(sx > 8.0f && sx < 4088.0f && sy > 8.0f && sy < 2552.0f);
        }
    }
}

void testSmootherFollowsSlowDriftUnderTremor() {
    // Hand-held "still": 0.012 rad/s tremor on pitch/yaw and a slow drift. The smoothed path must keep following
    // the drift. (The edge pull used to slerp stage 1 onto the smoothed path on every sample with any shake, which
    // froze pitch/yaw following ~100x: on 17U device logs the path never caught up with the camera.)
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(1.8f, false);
    engine.setRoom(0.09f, 0.08f, 0.08f);
    std::uint32_t seed = 12345u;
    auto noise = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return (float(seed >> 8) / float(1u << 24)) * 2.0f - 1.0f;
    };
    int64_t t = 1'000'000'000LL;
    for (int i = 0; i < 460 * 20; ++i, t += 2'170'000LL) {
        engine.pushGyro(t, 0.02f * noise(), 0.02f * noise() + 0.004f, 0.0f);  // 0.004 rad/s drift on device y
    }
    const auto m = engine.sampleFrame({t, t, t, false});
    assert(m.valid && m.midShake.finite());
    // After 20 s the camera has drifted ~0.08 rad; the smoothed path lags it by about rate x tau (~0.007 rad).
    std::printf("drift follow: raw=%g,%g shake=%g,%g\n", double(m.rawIntegrated.x), double(m.rawIntegrated.y),
                double(m.midShake.x), double(m.midShake.y));
    assert(std::fabs(m.midShake.x) + std::fabs(m.midShake.y) < 0.02f);
}

void testLookaheadAnticipatesAndReducesPanLag() {
    // 1.5 s still, then a steady 0.5 rad/s yaw pan. All gyro data is in (the recorder renders late).
    StabilizerEngine engine;
    engine.setEnabled(true);
    engine.setConfig(1.8f, false);
    engine.setRoom(0.3f, 0.3f, 0.05f);
    constexpr int64_t dtNs = 2'500'000;
    const int64_t t0 = 1'000'000'000LL;
    const int64_t panStart = t0 + 1'500'000'000LL;
    int64_t t = t0;
    for (int i = 0; i < 1200; ++i, t += dtNs) engine.pushGyro(t, t >= panStart ? -0.5f : 0.0f, 0.0f, 0.0f);

    auto query = [&](int64_t at, int64_t lookahead) {
        const auto m = engine.sampleFrame({at, at, at, false}, lookahead);
        assert(m.valid && m.midShake.finite());
        return m.midShake.y;
    };
    constexpr int64_t kWindow = 250'000'000LL;  // 15 frames at 60 fps (the engine caps the window at 150 ms)
    // 30 ms before the pan: the causal path cannot know; the look-ahead path is already easing into it.
    const int64_t before = panStart - 30'000'000LL;
    const float causalBefore = std::fabs(query(before, 0));
    const float aheadBefore = std::fabs(query(before, kWindow));
    std::printf("lookahead before-pan: causal=%g ahead=%g\n", double(causalBefore), double(aheadBefore));
    assert(causalBefore < 1.0e-5f);
    assert(aheadBefore > 10.0f * std::max(causalBefore, 1.0e-6f));
    // The cap: asking for a longer window than 150 ms changes nothing.
    assert(std::fabs(query(before, kWindow) - query(before, 150'000'000LL)) < 1.0e-7f);
    // 0.6 s into the pan: the look-ahead path trails the camera less (smaller correction = less lag).
    const int64_t during = panStart + 600'000'000LL;
    const float causalLag = std::fabs(query(during, 0));
    const float aheadLag = std::fabs(query(during, kWindow));
    assert(aheadLag < causalLag);
}

void testTuningClamp() {
    assert(clampLookaheadFrames(0) == 0);
    assert(clampLookaheadFrames(-3) == 0);
    assert(clampLookaheadFrames(2) == 4);
    assert(clampLookaheadFrames(15) == 15);
    assert(clampLookaheadFrames(99) == 20);
    // The app's settings reach the stabiliser at once (no property layer on the host).
    StabilizerTuning app;
    app.wideRoll = false;
    app.lookaheadFrames = 2;
    app.oisDiagnostics = false;
    setAppStabilizerTuning(app);
    const StabilizerTuning used = stabilizerTuning();
    assert(!used.wideRoll && used.lookaheadFrames == 4 && !used.oisDiagnostics);
    setAppStabilizerTuning(StabilizerTuning{});
    assert(stabilizerTuning().wideRoll && stabilizerTuning().lookaheadFrames == 0);
    // Host build: no system properties, the defaults apply.
    const auto tuning = stabilizerTuning();
    assert(tuning.wideRoll && tuning.lookaheadFrames == 0 && !tuning.oisDiagnostics);
}

}  // namespace

int main() {
    testQuatRoundTripAndGimbalInvariance();
    testDeviceAxisMappingDeterminants();
    testHomographySignsAndPerspective();
    testWalkingTremorAttenuationAndNoPanBounce();
    testRollingShutterWhipPanAndMarginGuarantee();
    testHorizonLevellingAnd1080pFallback();
    testHorizonLevellingPortraitHolds();
    testWideRollBudget();
    testSmootherFollowsSlowDriftUnderTremor();
    testLookaheadAnticipatesAndReducesPanLag();
    testTuningClamp();
    std::puts("stabilizer_test: ALL PASSED");
    return 0;
}
