#include "color/RawrAutoExposure.h"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>

namespace {
using namespace rawrcam::color;
using namespace rawrcam::color::rawr_ae;
using Bins = std::array<std::uint32_t, kSceneKeyBins>;
constexpr float kBinEv = (kSceneKeyMaxEv - kSceneKeyMinEv) / float(kSceneKeyBins);
constexpr float kClipEv = -0.152f;  // log2(0.9)

void add(Bins& bins, float ev, std::uint32_t weight, float clipEv = kClipEv) {
    // Clipped samples land in the top bin, as in image_scopes.
    const float clamped = ev >= clipEv ? kSceneKeyMaxEv - kBinEv * 0.5f : ev;
    const auto b = std::size_t(std::clamp((clamped - kSceneKeyMinEv) / kBinEv, 0.0f, float(kSceneKeyBins - 1)));
    bins[b] += weight;
}

// Scene: log2 luma of the body (key) and a highlight cluster, in
// scene-referred units (add log exposure to get frame luma).
struct Scene {
    double keyEv;
    double highlightEv;          // 1.5% of the frame
    double highlightSpreadEv{};  // > 0: a gradient up to highlightEv (sky)
    double chromaEv{};           // brightest channel over luma in the highlight
    double area = 0.015;         // highlight share of the frame
};

// Channel bins: log2(max channel / saturation); neutral luma at the clip
// is the channel clip.
constexpr float kChannelClipEv = -0.074f;  // log2(0.95)
constexpr float kLumaToChannelEv = kChannelClipEv - kClipEv;

struct FrameBins {
    Bins luma{}, channel{};
};

FrameBins frameBins(const Scene& s, double logE) {
    FrameBins f;
    const auto both = [&](double ev, std::uint32_t w, double chroma) {
        add(f.luma, float(ev), w);
        add(f.channel, float(ev + kLumaToChannelEv + chroma), w, kChannelClipEv);
    };
    std::uint32_t total = 0;
    for (int i = -8; i <= 8; ++i) {
        both(s.keyEv + logE + i * 0.25, 600 - std::abs(i) * 30, 0.0);
        total += 600 - std::abs(i) * 30;
    }
    const auto high = std::uint32_t(double(total) * s.area / (1.0 - s.area));
    if (s.highlightSpreadEv > 0.0) {
        // The gradient continues down to the body at the same density.
        constexpr int kSteps = 24;
        for (int i = 0; i < kSteps; ++i)
            both(s.highlightEv + logE - s.highlightSpreadEv * (double(i) + 0.5) / kSteps, high / kSteps * 2,
                 s.chromaEv);
    } else {
        both(s.highlightEv + logE, high, s.chromaEv);
    }
    return f;
}

struct Sim {
    Settings settings;
    Controller ae;
    double fps = 30.0;
    int latencyFrames = 4;    // request -> sensor
    int tickFrames = 3;       // camera lane pushes the repeating request at ~100 ms
    double noiseEv = 0.0;
    std::mt19937 rng{7};
    std::deque<Solution> inFlight;
    Solution sensor{};
    Solution pending{};
    std::uint64_t frame = 0;
    std::vector<double> preview;  // log2 viewfinder brightness of the key
    std::vector<Solution> applied;
    MeterPolicy policy{};
    FilterPolicy filter{};
    bool channel = false;  // feed the per-channel histogram too
    int clippedFrames = 0;  // frames whose highlight reached the sensor clip

    Sim() {
        settings.enabled = true;
        settings.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        settings.headroomEv = 0.0f;  // the headroom tests turn it on
        sensor = {10'000'000, 100, 0.0f};
        pending = sensor;
        for (int i = 0; i < latencyFrames; ++i) inFlight.push_back(sensor);
    }
    void run(const Scene& scene, double seconds, float userEv = 0.0f) {
        std::normal_distribution<double> noise(0.0, noiseEv);
        const int frames = int(seconds * fps);
        for (int n = 0; n < frames; ++n, ++frame) {
            // Sensor takes the request submitted latencyFrames ago.
            if (frame % std::uint64_t(tickFrames) == 0) inFlight.push_back(pending);
            else inFlight.push_back(inFlight.back());
            sensor = inFlight.front();
            inFlight.pop_front();
            const double logE = std::log2(double(sensor.shutterNs) * double(sensor.iso));
            const std::uint64_t ts = 1'000'000'000ull + frame * std::uint64_t(1e9 / fps);
            // Render first (residual from the current target), then meter.
            const float residual = ae.residualEvFor(ts, logE).value_or(0.0f);
            const double measuredKey = scene.keyEv + (noiseEv > 0 ? noise(rng) : 0.0);
            preview.push_back(scene.keyEv + logE + residual);
            Scene observed = scene;
            observed.keyEv = measuredKey;
            const auto bins = frameBins(observed, logE);
            FrameObservation f{bins.luma.data(), kClipEv, logE, double(sensor.shutterNs), double(sensor.iso), 1.8f, ts};
            if (channel) f.channelBins = bins.channel.data();
            if (const auto step = ae.update(f, settings, userEv, policy, filter)) pending = step->request;
            if (scene.highlightEv + logE >= kClipEv) ++clippedFrames;
            applied.push_back(sensor);
        }
    }
};

double maxAbsDelta(const std::vector<double>& v, std::size_t from, std::size_t to) {
    double m = 0.0;
    for (std::size_t i = from + 1; i < to; ++i) m = std::max(m, std::abs(v[i] - v[i - 1]));
    return m;
}

bool near(double a, double b, double eps) { return std::abs(a - b) <= eps; }

// Scene key in scene units (frame luma = key + log2(shutter ns x ISO)):
// ~0.1 at 5 ms ISO 100, EV100 ~10, so night look stays out of the way.
constexpr double kDayKey = -3.32 - 28.9;
}  // namespace

int main() {
    // Solver: Auto spends shutter first up to the start cap, then ISO.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.exposure = 10'000'000.0 * 100.0;
        auto s = solve(r);
        assert(s.iso == 100 && near(double(s.shutterNs), 10e6, 1e3) && s.digitalGainEv == 0.0f);
        r.exposure = 33'333'333.0 * 400.0;  // 2 EV past the start cap: cap ramps half way
        s = solve(r);
        assert(s.shutterNs > 33'333'333 && s.shutterNs < 66'666'667);
        assert(near(s.logExposure(), std::log2(r.exposure), 0.01));
    }
    // Solver: analog cap. Gain past isoAnalogMax is digital, capped.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.exposure = 66'666'667.0 * 1600.0 * 2.0;  // 1 EV past analog at max shutter
        auto s = solve(r);
        assert(s.iso == 1600 && s.shutterNs == 66'666'667);
        assert(near(s.digitalGainEv, 1.0, 0.01) && !s.underexposed);
        r.exposure *= 8.0;  // 4 EV past: 2 EV digital, then underexposed
        s = solve(r);
        assert(near(s.digitalGainEv, 2.0, 1e-4) && s.underexposed);
    }
    // Solver: flicker. Auto/I shutters >= one period are whole periods.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.flickerPeriodNs = 10'000'000;
        for (double e : {15e6 * 100, 27e6 * 300, 33e6 * 800, 50e6 * 1500}) {
            r.exposure = e;
            const auto s = solve(r);
            assert(s.shutterNs % 10'000'000 == 0);
            assert(near(s.logExposure(), std::log2(e), 0.02));
        }
        r.exposure = 2e6 * 100;  // bright: below one period, unsnapped
        assert(solve(r).shutterNs == 2'000'000);
    }
    // Solver: S holds the shutter, I holds the ISO.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.mode = Mode::ShutterPriority;
        r.lockedShutterNs = 4'000'000;
        r.exposure = 33e6 * 200;
        auto s = solve(r);
        assert(s.shutterNs == 4'000'000 && s.iso == 1600 && s.digitalGainEv > 0.0f);
        r.mode = Mode::IsoPriority;
        r.lockedIso = 400;
        s = solve(r);
        assert(s.iso == 400 && near(double(s.shutterNs), 33e6 * 200 / 400, 1e3));
    }
    // Balance: faster shortens the shutter, lower ISO lets it run longer first.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 16'666'667, 2.0f};
        r.exposure = 33e6 * 100;
        const auto balanced = solve(r);
        r.balanceEv = 1.0f;
        const auto faster = solve(r);
        r.balanceEv = -1.0f;
        const auto lowIso = solve(r);
        assert(faster.shutterNs < balanced.shutterNs && faster.iso > balanced.iso);
        assert(lowIso.iso < balanced.iso && lowIso.shutterNs > balanced.shutterNs);
        assert(near(lowIso.logExposure(), faster.logExposure(), 0.02));
    }
    // Solver: I above analog keeps analog ISO, the rest is digital, and the
    // shutter is the one the user's ISO implies.
    {
        SolveRequest r;
        r.limits = Limits{100, 6400, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.mode = Mode::IsoPriority;
        r.lockedIso = 6400;
        r.exposure = 10e6 * 6400;
        const auto s = solve(r);
        assert(s.iso == 1600 && near(double(s.shutterNs), 10e6, 1e3) && near(s.digitalGainEv, 2.0, 1e-3));
        assert(!s.underexposed);
    }
    // Solver: I in a dark scene at the longest shutter adds no digital gain
    // within analog, so the user's ISO choice changes the exposure.
    {
        SolveRequest r;
        r.limits = Limits{50, 1600, 1600, 20'000, 66'666'667, 33'333'333, 2.0f};
        r.mode = Mode::IsoPriority;
        r.exposure = 66'666'667.0 * 800;  // needs ISO 800 at the longest shutter
        r.lockedIso = 50;
        const auto low = solve(r);
        r.lockedIso = 126;
        const auto high = solve(r);
        assert(low.digitalGainEv == 0.0f && high.digitalGainEv == 0.0f && low.underexposed);
        assert(near(high.logExposure() - low.logExposure(), std::log2(126.0 / 50.0), 0.02));
    }
    // Metering: the classic average has no highlight guard; matrix darkens
    // for a clipping highlight, highlight-weighted the most.
    {
        std::array<std::uint32_t, rawrcam::color::kSceneKeyBins> bins{};
        const auto binOf = [](float ev) {
            return std::size_t((ev - rawrcam::color::kSceneKeyMinEv) /
                               (rawrcam::color::kSceneKeyMaxEv - rawrcam::color::kSceneKeyMinEv) *
                               float(rawrcam::color::kSceneKeyBins));
        };
        bins[binOf(-3.3f)] = 900;  // mid tones
        bins[rawrcam::color::kSceneKeyBins - 1] = 100;  // 10% clipped highlights
        FrameObservation f{bins.data(), -0.15f, std::log2(33e6 * 100.0), 33e6, 100.0, 1.8f, 1};
        const auto matrix = meter(f, NightLook::Off, 0.0f, meterPolicyFor(0));
        const auto average = meter(f, NightLook::Off, 0.0f, meterPolicyFor(2));
        const auto highlight = meter(f, NightLook::Off, 0.0f, meterPolicyFor(3));
        assert(matrix && average && highlight);
        assert(average->guardEv == 0.0f && matrix->guardEv < -0.5f);
        assert(highlight->desiredLogExposure <= matrix->desiredLogExposure + 1e-6);
    }
    // Speed presets scale the time constants only.
    {
        const auto slow = filterPolicyForSpeed(0), normal = filterPolicyForSpeed(1), fast = filterPolicyForSpeed(2);
        assert(slow.tauSec > normal.tauSec && normal.tauSec > fast.tauSec);
        assert(slow.startEv == normal.startEv && fast.sceneChangeEv == normal.sceneChangeEv);
    }
    // Night look: darker scenes are placed lower, smoothly; day untouched.
    {
        assert(nightKeyOffsetEv(10.0f, NightLook::Natural) == 0.0f);
        assert(near(nightKeyOffsetEv(-2.0f, NightLook::Natural), -1.7, 1e-4));
        assert(near(nightKeyOffsetEv(-2.0f, NightLook::Bright), -0.85, 1e-4));
        assert(nightKeyOffsetEv(-2.0f, NightLook::Off) == 0.0f);
        float prev = 0.0f;
        for (float ev = 8.0f; ev >= -1.0f; ev -= 0.05f) {
            const float o = nightKeyOffsetEv(ev, NightLook::Natural);
            assert(o <= prev + 1e-6f && prev - o < 0.03f);
            prev = o;
        }
    }
    // Steady scene with metering noise: no hunting once settled, and the
    // viewfinder does not shimmer.
    {
        Sim sim;
        sim.noiseEv = 0.04;
        sim.run({kDayKey, kDayKey + 3.0}, 3.0);
        const std::size_t settled = sim.applied.size();
        sim.run({kDayKey, kDayKey + 3.0}, 5.0);
        int changes = 0;
        for (std::size_t i = settled + 1; i < sim.applied.size(); ++i)
            changes += sim.applied[i].shutterNs != sim.applied[i - 1].shutterNs ||
                       sim.applied[i].iso != sim.applied[i - 1].iso;
        assert(changes <= 2);
        assert(maxAbsDelta(sim.preview, settled, sim.preview.size()) < 0.02);
    }
    // Scene change (light switched up 3 EV): the viewfinder jumps with the
    // scene once, then eases back without overshoot or pumping.
    {
        Sim sim;
        sim.run({kDayKey, kDayKey + 3.0}, 2.0);
        const double before = sim.preview.back();
        const std::size_t at = sim.preview.size();
        sim.run({kDayKey + 3.0, kDayKey + 6.0}, 3.0);
        assert(sim.preview[at] > before + 2.5);  // the change itself shows
        // Converged near the original placement, within a second.
        assert(near(sim.preview[at + 30], before, 0.15));
        assert(near(sim.preview.back(), before, 0.05));
        // Monotonic recovery (no pump): never rises again once falling,
        // never dips below the final level by more than noise.
        for (std::size_t i = at + 2; i < sim.preview.size(); ++i) {
            assert(sim.preview[i] <= sim.preview[i - 1] + 0.01);
            assert(sim.preview[i] >= sim.preview.back() - 0.05);
        }
    }
    // Same down: darker scene recovers upward, monotonic.
    {
        Sim sim;
        sim.run({kDayKey, kDayKey + 3.0}, 2.0);
        const double before = sim.preview.back();
        const std::size_t at = sim.preview.size();
        sim.run({kDayKey - 2.0, kDayKey + 1.0}, 3.0);
        assert(near(sim.preview.back(), before, 0.05));
        for (std::size_t i = at + 2; i < sim.preview.size(); ++i) assert(sim.preview[i] >= sim.preview[i - 1] - 0.01);
    }
    // Slow light change (clouds, sunset): continuous, no stepping.
    {
        Sim sim;
        sim.run({kDayKey, kDayKey + 3.0}, 2.0);
        const std::size_t at = sim.preview.size();
        for (int i = 0; i < 120; ++i) sim.run({kDayKey - i * 0.02, kDayKey + 3.0 - i * 0.02}, 1.0 / 30.0);
        assert(maxAbsDelta(sim.preview, at, sim.preview.size()) < 0.03);
    }
    // Night: a dim scene lands darker than a day scene, ISO stays analog,
    // the remainder is digital, and the viewfinder shows the target.
    {
        Sim day;
        day.run({kDayKey, kDayKey + 3.0}, 3.0);
        Sim night;
        night.run({kDayKey - 8.0, kDayKey - 3.0}, 4.0);
        assert(night.preview.back() < day.preview.back() - 1.0);
        assert(night.applied.back().iso <= 1600);
        const auto& last = night.ae.last();
        assert(last && last->metered.nightOffsetEv < -1.0f);
    }
    // Highlight guard: a highlight that can be saved pulls the exposure down
    // as far as it needs (within maxGuardEv), and it settles (no clip/unclip
    // cycle).
    for (const bool channel : {false, true}) {
        Sim sim;
        sim.channel = channel;
        // Frame highlight 0.5 EV over the clip at the unguarded exposure.
        sim.run({kDayKey, kDayKey + 3.32 + kClipEv + 0.5}, 4.0);
        const auto& last = sim.ae.last();
        assert(last && last->metered.guardEv < -0.6f && last->metered.guardEv >= -1.5f);
        const std::size_t at = sim.preview.size();
        sim.run({kDayKey, kDayKey + 3.32 + kClipEv + 0.5}, 2.0);
        assert(maxAbsDelta(sim.preview, at, sim.preview.size()) < 0.02);
    }
    // A window from a dark room (7 EV over): it stays clipped, so the guard
    // stops at clippedGuardMaxEv and the room keeps nearly its exposure,
    // without first darkening further and backing off. Once the window
    // leaves, a saveable highlight is protected in full again.
    for (const bool channel : {false, true}) {
        Sim sim;
        sim.channel = channel;
        constexpr double kRoom = kDayKey - 5.0;  // EV100 ~5
        sim.settings.night = NightLook::Off;  // the guard alone
        sim.run({kRoom, kRoom + 1.5}, 2.0);
        const double room = sim.preview.back();
        const Scene window{kRoom, kRoom + 3.32 + 7.0, 0.0, 0.0, 0.15};
        const std::size_t enter = sim.preview.size();
        sim.run(window, 4.0);
        assert(near(sim.ae.last()->metered.guardEv, -1.25, 0.01));
        // The cap plus the window lifting the median; the full guard would
        // leave the room ~1.8 EV down.
        assert(sim.preview.back() > room - 1.65);
        for (std::size_t i = enter; i < sim.preview.size(); ++i) assert(sim.preview[i] > sim.preview.back() - 0.1);
        const std::size_t at = sim.preview.size();
        sim.run(window, 2.0);
        assert(maxAbsDelta(sim.preview, at, sim.preview.size()) < 0.02);
        sim.run({kRoom, kRoom + 3.32 + kClipEv + 0.5}, 4.0);
        assert(sim.ae.last()->metered.guardEv < -0.6f);
    }
    // Outdoors (EV100 ~13) a clipped sky needing more than the indoor cap
    // is saved in full, smoothly.
    for (const bool channel : {false, true}) {
        Sim sim;
        sim.channel = channel;
        constexpr double kSun = kDayKey + 3.0;
        sim.run({kSun, kSun + 1.5}, 2.0);
        const std::size_t at = sim.preview.size();
        sim.run({kSun, kSun + 3.32 + kClipEv + 0.8, 1.0}, 5.0);
        const auto& last = sim.ae.last();
        assert(last->metered.sceneEv100 > 11.0f);
        // Saved in full (the outdoor cap is the whole guard).
        assert(last->metered.guardEv < (channel ? -0.6f : -1.0f) && last->metered.guardEv >= -1.5f);
        double low = sim.preview.back();
        for (std::size_t i = at; i < sim.preview.size(); ++i) low = std::min(low, sim.preview[i]);
        assert(sim.preview.back() - low < 0.12);
    }
    // The guard's darkening: all of it up to the cap, easing to the release
    // level by the give-up point, never jumping.
    {
        const MeterPolicy p;
        assert(near(guardDarkeningEv(1.0, p), 1.0, 1e-9) && near(guardDarkeningEv(1.5, p), 1.5, 1e-9));
        assert(near(guardDarkeningEv(4.0, p), 0.5, 1e-9) && near(guardDarkeningEv(9.0, p), 0.5, 1e-9));
        double prev = 0.0;
        for (double need = 0.0; need < 6.0; need += 0.01) {
            const double d = guardDarkeningEv(need, p);
            assert(std::abs(d - prev) < 0.02);
            prev = d;
        }
    }
    // Flicker snapping in the loop still gives a smooth viewfinder.
    {
        Sim sim;
        sim.settings.flickerPeriodNs = 10'000'000;
        sim.run({kDayKey - 4.0, kDayKey - 1.0}, 2.0);
        const std::size_t at = sim.preview.size();
        for (int i = 0; i < 90; ++i) sim.run({kDayKey - 4.0 - i * 0.02, kDayKey - 1.0 - i * 0.02}, 1.0 / 30.0);
        for (std::size_t i = at; i < sim.applied.size(); ++i)
            if (sim.applied[i].shutterNs >= 10'000'000) assert(sim.applied[i].shutterNs % 10'000'000 == 0);
        assert(maxAbsDelta(sim.preview, at, sim.preview.size()) < 0.03);
    }
    // S in the loop: the shutter never moves, ISO follows the scene smoothly.
    {
        Sim sim;
        sim.settings.mode = Mode::ShutterPriority;
        sim.settings.lockedShutterNs = 8'000'000;
        sim.run({kDayKey - 2.0, kDayKey + 1.0}, 2.0);
        const double before = sim.preview.back();
        const std::size_t at = sim.preview.size();
        sim.run({kDayKey - 3.0, kDayKey}, 3.0);
        for (std::size_t i = at + 4; i < sim.applied.size(); ++i) assert(sim.applied[i].shutterNs == 8'000'000);
        assert(near(sim.preview.back(), before, 0.06));
    }
    // I in the loop: the ISO never moves.
    {
        Sim sim;
        sim.settings.mode = Mode::IsoPriority;
        sim.settings.lockedIso = 400;
        sim.run({kDayKey - 3.0, kDayKey}, 3.0);
        for (std::size_t i = 10; i < sim.applied.size(); ++i) assert(sim.applied[i].iso == 400);
    }
    // A highlight appearing just over the clip (lamp or sky gradient): the
    // viewfinder darkens to protect it without dipping below where it
    // settles by more than a fraction of a stop, even at 6 frames latency.
    {
        for (const bool channel : {false, true})
            for (const int metering : {0, 3})
                for (const double spread : {0.0, 2.0})
                    for (double over = 0.05; over < 1.6; over += 0.15) {
                        Sim sim;
                        sim.channel = channel;
                        sim.policy = meterPolicyFor(metering);
                        sim.latencyFrames = 6;
                        for (int i = 0; i < 2; ++i) sim.inFlight.push_back(sim.sensor);
                        sim.run({kDayKey, kDayKey + 1.5}, 3.0);
                        const std::size_t at = sim.preview.size();
                        sim.run({kDayKey, kDayKey + 3.32 + kClipEv + over, spread}, 5.0);
                        double low = sim.preview.back();
                        for (std::size_t i = at; i < sim.preview.size(); ++i) low = std::min(low, sim.preview[i]);
                        assert(sim.preview.back() - low < 0.12);
                    }
    }
    // Centre-weighted / average: clipped samples count near the clip, not at
    // the top of the histogram (+4 EV), so a lamp does not darken the frame.
    {
        Bins clean{}, lamp{};
        const auto binOf = [](float ev) { return std::size_t((ev - kSceneKeyMinEv) / kBinEv); };
        clean[binOf(-3.3f)] = 1000;
        lamp[binOf(-3.3f)] = 900;
        lamp[kSceneKeyBins - 1] = 100;  // 10% clipped
        const auto at = [](const Bins& b, int metering) {
            FrameObservation f{b.data(), kClipEv, std::log2(33e6 * 100.0), 33e6, 100.0, 1.8f, 1};
            return meter(f, NightLook::Off, 0.0f, meterPolicyFor(metering))->desiredLogExposure;
        };
        for (const int metering : {1, 2}) {
            const double darker = at(clean, metering) - at(lamp, metering);
            assert(darker > 0.5 && darker < 1.4);
        }
    }
    // EV compensation applies on top of the highlight handling: +1 EV is
    // +1 EV in highlight-weighted, and in matrix with the guard active.
    {
        Bins bins{};
        const auto binOf = [](float ev) { return std::size_t((ev - kSceneKeyMinEv) / kBinEv); };
        bins[binOf(-3.3f)] = 900;
        bins[kSceneKeyBins - 1] = 100;
        FrameObservation f{bins.data(), kClipEv, std::log2(33e6 * 100.0), 33e6, 100.0, 1.8f, 1};
        for (const int metering : {0, 3}) {
            const auto base = meter(f, NightLook::Off, 0.0f, meterPolicyFor(metering));
            const auto up = meter(f, NightLook::Off, 1.0f, meterPolicyFor(metering));
            const auto down = meter(f, NightLook::Off, -1.0f, meterPolicyFor(metering));
            assert(base->guardEv < -0.3f);
            assert(near(up->desiredLogExposure - base->desiredLogExposure, 1.0, 1e-6));
            assert(near(base->desiredLogExposure - down->desiredLogExposure, 1.0, 1e-6));
        }
    }
    // Per-channel highlights: a saturated colour clipping one channel is
    // protected though its luma is well under the clip; a neutral highlight
    // just under saturation is left alone (luma needed a wide margin).
    {
        const double logE = std::log2(33e6 * 100.0);
        const auto metered = [&](double highlightFrameEv, double chroma, bool channel) {
            const Scene scene{-3.32 - logE, highlightFrameEv - logE, 0.0, chroma};
            const auto bins = frameBins(scene, logE);
            FrameObservation f{bins.luma.data(), kClipEv, logE, 33e6, 100.0, 1.8f, 1};
            if (channel) f.channelBins = bins.channel.data();
            return *meter(f, NightLook::Off, 0.0f);
        };
        // Red light: luma 0.5 EV under the clip, red channel 0.8 EV over.
        assert(metered(kClipEv - 0.5, 1.3, true).guardEv < -0.4f);
        assert(metered(kClipEv - 0.5, 1.3, false).guardEv > -0.15f);
        // Neutral highlight 0.4 EV under saturation.
        assert(metered(kClipEv - 0.4, 0.0, true).guardEv == 0.0f);
        assert(metered(kClipEv - 0.4, 0.0, false).guardEv < -0.1f);
    }
    // Focus area: its key pulls the frame's by focusShare, in EV (a subject
    // 3 EV under the frame moves the exposure 1.2 EV at 0.4), smoothly in
    // the share; no focus bins or share 0 leave the frame's key.
    {
        Bins frame{}, subject{};
        const auto binOf = [](float ev) { return std::size_t((ev - kSceneKeyMinEv) / kBinEv); };
        for (int i = -4; i <= 4; ++i) frame[binOf(-3.3f + 0.25f * float(i))] = 100;
        subject[binOf(-6.3f)] = 50;
        const auto desired = [&](const std::uint32_t* focus, float share) {
            FrameObservation f{frame.data(), kClipEv, std::log2(33e6 * 100.0), 33e6, 100.0, 1.8f, 1};
            f.focusBins = focus;
            f.focusShare = share;
            return meter(f, NightLook::Off, 0.0f)->desiredLogExposure;
        };
        const double base = desired(nullptr, 0.4f);
        assert(near(desired(subject.data(), 0.0f), base, 1e-9));
        assert(near(desired(subject.data(), 0.4f) - base, 1.2, 0.05));
        assert(near(desired(subject.data(), 0.25f) - base, 0.75, 0.05));
        assert(near(desired(subject.data(), 0.5f) - base, 1.5, 0.05));
        Bins none{};
        assert(near(desired(none.data(), 0.4f), base, 1e-9));
    }
    // Headroom: the sensor runs under the shown exposure by what the
    // highlights need, up to 1 EV, and the viewfinder shows the same as
    // without it; the guard only darkens past that. No highlights (or a dim
    // scene without them): no headroom. A dim room with a bright doorway
    // still gets it.
    {
        const auto settle = [](float headroomEv, double keyEv, double highlightEv) {
            Sim sim;
            sim.settings.headroomEv = headroomEv;
            sim.run({keyEv, highlightEv}, 4.0);
            return sim;
        };
        // 0.5 EV over the shown clip: guarded without headroom; with it the
        // RAW holds it, the shown exposure barely moves.
        const double over = kDayKey + 3.32 + kClipEv + 0.5;
        const auto plain = settle(0.0f, kDayKey, over);
        const auto spare = settle(1.0f, kDayKey, over);
        assert(plain.ae.last()->metered.guardEv < -0.6f);
        assert(spare.ae.last()->metered.guardEv > -0.15f);
        assert(near(spare.ae.last()->headroomEv, 1.0, 0.01));
        assert(spare.preview.back() > plain.preview.back() + 0.5);
        assert(spare.applied.back().logExposure() < spare.ae.last()->targetLogExposure - 0.95);
        // Nothing bright: no headroom, same exposure as before.
        const auto calm = settle(1.0f, kDayKey, kDayKey + 1.5);
        assert(calm.ae.last()->headroomEv < 0.01f);
        assert(near(calm.preview.back(), settle(0.0f, kDayKey, kDayKey + 1.5).preview.back(), 0.02));
        // Dim garage, sunlit doorway far over: full headroom.
        const auto garage = settle(1.0f, kDayKey - 7.0, kDayKey - 7.0 + 3.32 + 5.0);
        assert(near(garage.ae.last()->headroomEv, 1.0, 0.01));
        // The highlight leaving: headroom falls back smoothly, the view holds.
        auto leave = settle(1.0f, kDayKey, over);
        const std::size_t at = leave.preview.size();
        leave.run({kDayKey, kDayKey + 1.5}, 3.0);
        assert(leave.ae.last()->headroomEv < 0.05f);
        assert(maxAbsDelta(leave.preview, at, leave.preview.size()) < 0.05);
    }
    // Spot: the night look follows the whole frame, not the tapped area.
    // A dark subject in a bright room is exposed as tapped.
    {
        Bins spot{};
        const auto binOf = [](float ev) { return std::size_t((ev - kSceneKeyMinEv) / kBinEv); };
        spot[binOf(-7.0f)] = 1000;
        FrameObservation f{spot.data(), kClipEv, std::log2(10e6 * 100.0), 10e6, 100.0, 1.8f, 1};
        assert(meter(f, NightLook::Natural, 0.0f)->nightOffsetEv < -0.3f);
        f.frameLogMeanEv = -3.3f;
        assert(meter(f, NightLook::Natural, 0.0f)->nightOffsetEv == 0.0f);
    }
    // A burst frame asked for its gain after the viewfinder moved on (a 200 MP burst is handed over seconds
    // later, and the restored viewfinder can meter differently): the gain follows the target at the
    // frame's own timestamp, not the current one.
    {
        Sim sim;
        sim.run({kDayKey - 3.0, kDayKey - 1.0}, 3.0);
        const std::uint64_t burstTs = 1'000'000'000ull + sim.frame * std::uint64_t(1e9 / sim.fps) - 1;  // after the last metered frame
        const double targetThen = *sim.ae.targetAt(burstTs);
        sim.run({kDayKey, kDayKey + 2.0}, 3.0);  // the viewfinder is now 3 EV brighter
        const std::uint64_t laterTs = 1'000'000'000ull + sim.frame * std::uint64_t(1e9 / sim.fps) - 1;
        const double targetNow = *sim.ae.targetAt(laterTs);
        assert(targetThen - targetNow > 2.0);
        const double burstLogE = std::log2(66'666'667.0 * 800.0);
        const float burstGain = *sim.ae.residualEvFor(burstTs, burstLogE);
        assert(near(burstGain, std::clamp(float(targetThen - burstLogE), Controller::kMinResidualEv, Controller::kMaxResidualEv), 1e-4));
        // A frame after the change gets the new target.
        assert(near(*sim.ae.residualEvFor(laterTs, burstLogE),
                    std::clamp(float(targetNow - burstLogE), Controller::kMinResidualEv, Controller::kMaxResidualEv), 1e-4));
        // The request in effect at the burst frame is the one before the change.
        const double requestThen = *sim.ae.requestLogExposureAt(burstTs), requestNow = *sim.ae.requestLogExposureAt(laterTs);
        assert(requestThen - requestNow > 1.0);
        // Before the first metered frame there is no history: the current target.
        assert(!sim.ae.targetAt(1) && !sim.ae.requestLogExposureAt(1));
    }
    // Video, responsive (Rawr 17U fork): the scene brightens 3 EV (walking out of a doorway). Upstream video runs the
    // Slow filter and the sensor follows the eased target, so the highlights clip on the sensor for the whole fade;
    // with the sensor leading the darkening they clip only for the latency, while the shown exposure still eases.
    {
        auto run = [](bool responsive) {
            Sim sim;
            sim.fps = 60.0;
            sim.tickFrames = 6;
            sim.filter = filterPolicyForSpeed(responsive ? 1 : 0);
            sim.filter.sensorLeadsDarkening = responsive;
            const Scene dim{kDayKey, kDayKey + 2.5};
            Scene bright = dim;
            bright.keyEv += 3.0;
            bright.highlightEv += 3.0;
            sim.run(dim, 3.0);
            const int before = sim.clippedFrames;
            const std::size_t from = sim.preview.size();
            sim.run(bright, 4.0);
            struct R {
                int clipped;
                double maxStep, finalPreview;
                std::vector<double> preview;
                std::size_t from;
            };
            return R{sim.clippedFrames - before, maxAbsDelta(sim.preview, from + 2, sim.preview.size()),
                     sim.preview.back(), sim.preview, from};
        };
        const auto slow = run(false);
        const auto fast = run(true);
        std::printf("video brighten 3 EV: clipped frames upstream=%d responsive=%d, max preview step %.3f / %.3f EV\n",
                    slow.clipped, fast.clipped, slow.maxStep, fast.maxStep);
        assert(fast.clipped * 3 < slow.clipped);
        // Same place in the end; the shown exposure moves no more abruptly than upstream's (beyond the first frames,
        // which carry the scene's own 3 EV jump).
        assert(near(fast.finalPreview, slow.finalPreview, 0.05));
        assert(fast.maxStep <= slow.maxStep * 1.6 + 0.02);
        // The shown exposure reaches the new key faster (Normal speed instead of Slow).
        auto settle = [](const std::vector<double>& v, std::size_t from, double end) {
            for (std::size_t i = v.size(); i-- > from;)
                if (std::abs(v[i] - end) > 0.1) return i + 1 - from;
            return std::size_t(0);
        };
        assert(settle(fast.preview, fast.from, fast.finalPreview) < settle(slow.preview, slow.from, slow.finalPreview));
        // Darkening scenes are unchanged in kind: the sensor does not lead a brightening (noise).
        Sim sim;
        sim.fps = 60.0;
        sim.tickFrames = 6;
        sim.filter = filterPolicyForSpeed(1);
        sim.filter.sensorLeadsDarkening = true;
        const Scene bright{kDayKey + 2.0, kDayKey + 4.0};
        sim.run(bright, 3.0);
        Scene dim = bright;
        dim.keyEv -= 3.0;
        dim.highlightEv -= 3.0;
        const double before = std::log2(double(sim.applied.back().shutterNs) * double(sim.applied.back().iso));
        sim.run(dim, 0.1);
        const double after = std::log2(double(sim.applied.back().shutterNs) * double(sim.applied.back().iso));
        assert(after - before < 1.5);  // eases up, no 3 EV jump in sensor exposure within 0.1 s
    }
    // Rawr 17U fork, bright scenes: daylight with room in the highlights is raised, up to the highlight margin.
    {
        const auto lift = [](double keyBelowHighlightEv, double sceneEv100, float policyEv, bool priority = false) {
            // One frame at f/1.67, ISO 50, exposed so that the key sits at the target (0.10).
            const double keyFrame = std::log2(0.10);
            const double shutterNs = 1e9 * (1.67 * 1.67) / std::exp2(sceneEv100 - 1.0 - (keyFrame - std::log2(0.18)));
            const double logE = std::log2(shutterNs * 50.0);
            const Scene s{keyFrame - logE, keyFrame - logE + keyBelowHighlightEv};
            const auto b = frameBins(s, logE);
            FrameObservation f{b.luma.data(), kClipEv, logE, shutterNs, 50.0, 1.67f, 1};
            f.channelBins = b.channel.data();
            MeterPolicy p = priority ? meterPolicyFor(int(Metering::Highlight)) : MeterPolicy{};
            const auto plain = meter(f, NightLook::Natural, 0.0f, p);
            p.brightLiftEv = policyEv;
            const auto m = meter(f, NightLook::Natural, 0.0f, p);
            assert(plain && m);
            assert(near(m->desiredLogExposure - plain->desiredLogExposure, m->brightLiftEv, 1e-4));
            assert(near(m->sceneEv100, sceneEv100, 0.2));
            // Never pushes the highlights over their margin.
            if (m->brightLiftEv > 0.0f) assert(m->highlightNeedEv + m->brightLiftEv <= 1e-4);
            return double(m->brightLiftEv);
        };
        std::printf("bright lift: beach %.2f, less room %.2f, full highlights %.2f, overcast %.2f, indoors %.2f\n",
                    lift(1.8, 15.5, 0.8f), lift(2.5, 15.5, 0.8f), lift(4.0, 15.5, 0.8f), lift(1.8, 12.0, 0.8f),
                    lift(1.8, 8.0, 0.8f));
        assert(near(lift(1.8, 15.5, 0.8f), 0.8, 0.01));   // sunny beach, all of it
        const double partial = lift(2.5, 15.5, 0.8f);     // brighter whites: as far as they fit
        assert(partial > 0.2 && partial < 0.75);
        assert(lift(4.0, 15.5, 0.8f) == 0.0);             // backlight: unchanged
        assert(lift(1.8, 8.0, 0.8f) == 0.0);              // indoors: unchanged
        assert(lift(1.8, 15.5, 0.0f) == 0.0);             // other phones: unchanged
        assert(lift(1.8, 15.5, 0.8f, true) == 0.0);       // Highlight metering: unchanged
        // In the loop: settles raised by the same amount, with no hunting and no clipped frame.
        const auto settled = [](float policyEv) {
            Sim sim;
            sim.settings.headroomEv = 1.0f;
            sim.channel = true;
            sim.policy.brightLiftEv = policyEv;
            sim.policy.brightEv100Low = -100.0f;  // the simulated scenes carry no real light level
            sim.policy.brightEv100High = -99.0f;
            sim.run(Scene{kDayKey, kDayKey + 1.8}, 4.0);
            const std::size_t n = sim.preview.size();
            assert(maxAbsDelta(sim.preview, n - 30, n) < 0.01);
            assert(sim.clippedFrames == 0);
            return sim.preview.back();
        };
        const double raised = settled(0.8f) - settled(0.0f);
        std::printf("bright lift in the loop: %.2f EV\n", raised);
        assert(near(raised, 0.8, 0.08));
    }
    // Rawr 17U fork, extra headroom: a room open to a bright sky (past Ed's 1 EV and the guard) stops clipping on the
    // sensor, shown about as bright as before, and settles without hunting.
    {
        assert(daylightExtraHeadroomEv(6.0f, 1.5f) == 0.0f && daylightExtraHeadroomEv(10.0f, 1.5f) == 1.5f);
        assert(near(daylightExtraHeadroomEv(8.0f, 1.5f), 0.75, 1e-6) && daylightExtraHeadroomEv(10.0f, 0.0f) == 0.0f);
        // One 1.8 EV brighter key than the sim's day scene moves the same picture into real daylight (EV100 over 9).
        const auto settle = [](float extraEv, double overClipEv, double lightEv) {
            Sim sim;
            sim.channel = true;
            sim.settings.headroomEv = 1.0f;
            sim.settings.extraHeadroomEv = extraEv;
            sim.settings.night = NightLook::Off;
            const Scene s{kDayKey + lightEv, kDayKey + lightEv + 3.32 + kClipEv + overClipEv, 0.0, 0.0, 0.12};
            sim.run(s, 5.0);
            const std::size_t n = sim.preview.size();
            const int before = sim.clippedFrames;
            sim.run(s, 1.0);
            struct R {
                double shown, wobble, headroom, ev100;
                bool clipped;
            };
            return R{sim.preview.back(), maxAbsDelta(sim.preview, n, sim.preview.size()), sim.ae.last()->headroomEv,
                     sim.ae.last()->metered.sceneEv100, sim.clippedFrames > before};
        };
        for (const double over : {0.3, 1.5, 2.4, 2.7, 3.0, 3.3}) {
            const auto ed = settle(0.0f, over, 4.0), wide = settle(1.5f, over, 4.0);
            std::printf("EV100 %.1f, sky %.1f EV over: before clipped=%d shown %.2f; now clipped=%d shown %.2f headroom %.2f (wobble %.3f)\n",
                        wide.ev100, over, ed.clipped, ed.shown, wide.clipped, wide.shown, wide.headroom, wide.wobble);
            assert(!wide.clipped);
            assert(wide.wobble < 0.02);
            if (over < 1.0) assert(near(wide.headroom, ed.headroom, 0.02));  // nothing past 1 EV: no extra
        }
        const auto dimEd = settle(0.0f, 2.7, -4.0), dim = settle(1.5f, 2.7, -4.0);  // a dim room: as before
        assert(near(dim.shown, dimEd.shown, 1e-6) && near(dim.headroom, dimEd.headroom, 1e-6));
    }
    // Rawr 17U fork, against the sun (MeterPolicy::guardRecoverShare): half of the guard's darkening comes back in what is
    // shown and none of it in what the sensor captures; nothing without a guard, in a dim room or by default.
    {
        const auto settle = [](float share, double overClipEv, double lightEv) {
            Sim sim;
            sim.settings.extraHeadroomEv = 1.5f;
            sim.settings.night = NightLook::Off;
            sim.policy.guardRecoverShare = share;
            const Scene s{kDayKey + lightEv, kDayKey + lightEv + 3.32 + kClipEv + overClipEv, 0.0, 0.0, 0.12};
            sim.run(s, 5.0);
            const std::size_t n = sim.preview.size();
            const int before = sim.clippedFrames;
            sim.run(s, 1.0);
            struct R {
                double shown, sensor, guard, recover, wobble;
                bool clipped;
            };
            const auto& last = *sim.ae.last();
            return R{sim.preview.back(), last.request.logExposure(), last.metered.guardEv, last.metered.guardRecoverEv,
                     maxAbsDelta(sim.preview, n, sim.preview.size()), sim.clippedFrames > before};
        };
        assert(MeterPolicy{}.guardRecoverShare == 0.0f);
        for (const double over : {-1.5, 0.3, 1.5, 2.0, 2.4, 3.0}) {
            const auto was = settle(0.0f, over, 5.0), now = settle(0.5f, over, 5.0);
            std::printf("against the sun, %.1f EV over: guard %.2f recovered %.2f shown %+.2f sensor %+.2f (wobble %.3f)\n", over,
                        now.guard, now.recover, now.shown - was.shown, now.sensor - was.sensor, now.wobble);
            assert(near(now.recover, -0.5 * now.guard, 1e-3));
            assert(near(now.shown - was.shown, now.recover, 0.08));
            assert(near(now.sensor, was.sensor, 0.06) && (was.clipped || !now.clipped) && now.wobble < 0.02);
        }
        assert(settle(0.5f, -1.5, 5.0).recover == 0.0);  // room in the highlights: no guard
        assert(settle(0.5f, 2.0, -4.0).recover < 1e-6);
        const MeterPolicy p{};
        assert(backlitSceneWeight(8.9f, 0.0, p) == 0.0f && backlitSceneWeight(11.0f, -1.0, p) == 1.0f && brightSceneWeight(11.0f, p) == 0.0f);
        assert(backlitSceneWeight(8.4f, 2.9, p) > 0.9f);                                               // the tele at sunset
        assert(backlitSceneWeight(7.4f, 1.4, p) == 0.0f && backlitSceneWeight(2.3f, 4.0, p) == 0.0f);  // rooms
    }
    // Rawr 17U fork, dim scenes (MeterPolicy::dimLiftEv): part of the night look's darkening comes back; what the
    // highlights have no room for is shown but not captured. Never more than the night look took, nothing by day.
    {
        const auto settle = [](bool on, double lightEv, double highOverKeyEv, NightLook night = NightLook::Natural) {
            Sim sim;
            sim.settings.night = night;
            if (on) {
                sim.policy.dimLiftEv = 0.8f;
                sim.policy.dimLiftFullEv = 0.6f;
            }
            const Scene s{kDayKey + lightEv, kDayKey + lightEv + highOverKeyEv, 0.0, 0.0, 0.12};
            sim.run(s, 8.0);
            const std::size_t n = sim.preview.size();
            sim.run(s, 1.0);
            struct R {
                double shown, sensor, night, lift, over, wobble;
            };
            const auto& last = *sim.ae.last();
            return R{sim.preview.back(), last.request.logExposure(), last.metered.nightOffsetEv, last.metered.dimLiftEv,
                     last.metered.dimOverEv, maxAbsDelta(sim.preview, n, sim.preview.size())};
        };
        assert(MeterPolicy{}.dimLiftEv == 0.0f);
        for (const double light : {-3.0, -4.0, -6.0, -8.0})
            for (const double high : {1.0, 3.0, 4.5}) {
                const auto was = settle(false, light, high), now = settle(true, light, high);
                std::printf("dim %.0f EV, highlights +%.1f: night %.2f lift %.2f over %.2f shown %+.2f sensor %+.2f (wobble %.3f)\n",
                            light, high, now.night, now.lift, now.over, now.shown - was.shown, now.sensor - was.sensor, now.wobble);
                assert(now.lift <= -now.night + 1e-4 && now.lift <= 0.8 + 1e-6 && now.wobble < 0.03);
                assert(near(now.shown - was.shown, now.lift, 0.1));
                assert(near(now.sensor - was.sensor, now.lift - now.over, 0.12));
            }
        assert(settle(true, 3.0, 1.0).lift == 0.0);
        assert(settle(true, -8.0, 1.0, NightLook::Off).lift == 0.0);
        MeterPolicy p;
        p.dimLiftEv = 0.8f;
        p.dimLiftFullEv = 0.6f;
        assert(near(dimSceneLiftEv(2.5, -1.7f, 1.0f, p), 0.8, 1e-6) && near(dimSceneLiftEv(0.0, -1.7f, 1.0f, p), 0.6, 1e-6));
        assert(near(dimSceneLiftEv(0.0, -0.2f, 1.0f, p), 0.2, 1e-6) && dimSceneLiftEv(2.5, 0.0f, 1.0f, p) == 0.0);
    }
    // Rawr 17U fork: in the dark the lift shrinks (dimDarkScale); and in a dim room the lamps' percentile lowers the sensor
    // only (dimHeadroomEv), without pumping, also when they stay clipped.
    {
        MeterPolicy p;
        p.dimLiftEv = 0.8f;
        p.dimLiftFullEv = 0.6f;
        p.dimDarkScale = 0.6f;
        assert(near(dimSceneScale(-3.2f, p), 0.6, 1e-6) && near(dimSceneScale(4.0f, p), 1.0, 1e-6));
        assert(near(dimSceneLiftEv(2.5, -1.7f, dimSceneScale(-3.2f, p), p), 0.48, 1e-5));
        assert(dimHeadroomWeight(0.0f) == 0.0f && dimHeadroomWeight(4.5f) == 1.0f && dimHeadroomWeight(12.0f) == 0.0f);
        const auto settle = [](float dimHeadroom, double lightEv, double highOverKeyEv) {
            Sim sim;
            sim.settings.dimHeadroomEv = dimHeadroom;
            sim.settings.headroomEv = 1.0f;  // as the app
            sim.policy.dimLiftEv = 0.8f;
            sim.policy.dimLiftFullEv = 0.6f;
            sim.policy.dimDarkScale = 0.6f;
            sim.policy.peakPercentile = 0.998f;
            const Scene s{kDayKey + lightEv, kDayKey + lightEv + highOverKeyEv, 0.0, 0.0, 0.12};
            sim.run(s, 8.0);
            const std::size_t n = sim.preview.size();
            const double before = sim.ae.last()->request.logExposure();
            sim.run(s, 1.0);
            struct R {
                double shown, sensor, ev100, need, wobble;
            };
            const auto& last = *sim.ae.last();
            assert(near(last.request.logExposure(), before, 0.1));
            return R{sim.preview.back(), last.request.logExposure(), last.metered.sceneEv100, last.metered.peakNeedEv,
                     maxAbsDelta(sim.preview, n, sim.preview.size())};
        };
        for (const double light : {-3.0, -4.0, -5.0, -9.0})
            for (const double high : {1.0, 3.6, 4.5, 6.0}) {
                const auto was = settle(0.0f, light, high), now = settle(0.75f, light, high);
                std::printf("lamps, EV100 %.1f, %.1f over the key: need %.2f shown %+.2f sensor %+.2f (wobble %.3f)\n", now.ev100,
                            high, now.need, now.shown - was.shown, now.sensor - was.sensor, now.wobble);
                assert(near(now.shown, was.shown, 0.05) && now.wobble < 0.03);
                assert(now.sensor <= was.sensor + 0.1 && now.sensor >= was.sensor - 1.2);
            }
    }
    // Rawr 17U fork, 4K60 recording: frames are shown before their meter readings come back, and under GPU load the
    // readings return in pairs (none after one frame, two after the next). The shown exposure must still move on every
    // frame of a fade, one way - not hold on one frame and take two steps on the next.
    {
        Settings settings;
        settings.enabled = true;
        settings.limits = Limits{50, 12800, 3200, 10'000'000, 10'000'000, 10'000'000, 2.0f};
        Controller ae;
        const auto filter = filterPolicyForSpeed(1);
        const double fps = 60.0;
        std::deque<Solution> inFlight(4, Solution{10'000'000, 400, 0.0f});
        Solution pending = inFlight.back();
        struct Reading { double logE; Solution sensor; std::uint64_t ts; };
        std::deque<Reading> unread;
        std::vector<double> shown;
        for (int n = 0; n < int(4.0 * fps); ++n) {
            const Scene scene = n < int(1.5 * fps) ? Scene{kDayKey, kDayKey + 1.5} : Scene{kDayKey - 3.0, kDayKey - 1.5};
            inFlight.push_back(pending);
            const Solution sensor = inFlight.front();
            inFlight.pop_front();
            const double logE = std::log2(double(sensor.shutterNs) * double(sensor.iso));
            const std::uint64_t ts = 1'000'000'000ull + std::uint64_t(n) * std::uint64_t(1e9 / fps);
            shown.push_back(scene.keyEv + logE + ae.residualEvFor(ts, logE).value_or(0.0f));
            unread.push_back({logE, sensor, ts});
            for (int k = n % 2 == 0 ? 0 : 2; k > 0 && !unread.empty(); --k) {
                const Reading r = unread.front();
                unread.pop_front();
                const auto bins = frameBins(scene, r.logE);
                FrameObservation f{bins.luma.data(), kClipEv, r.logE, double(r.sensor.shutterNs), double(r.sensor.iso),
                                   1.8f, r.ts};
                if (const auto step = ae.update(f, settings, 0.0f, MeterPolicy{}, filter)) pending = step->request;
            }
        }
        // The fade back up after the scene darkens 3 EV: from the first visible step until it is nearly done.
        const std::size_t from = std::size_t(1.5 * fps);
        const double settled = shown.back();
        int moving = 0, holds = 0;
        for (std::size_t i = from + 1; i + 1 < shown.size(); ++i) {
            if (std::abs(shown[i] - settled) < 0.1 || shown[i - 1] - shown[from] < 0.05) continue;
            const double a = shown[i] - shown[i - 1], b = shown[i + 1] - shown[i];
            ++moving;
            assert(a > -1e-3);                  // one way: brightening back
            if (a < 0.2 * b) ++holds;            // a frame that barely moves while the next one jumps
        }
        assert(moving > 10);
        assert(holds <= moving / 10);
    }
    std::puts("rawr_auto_exposure_test ok");
    return 0;
}
