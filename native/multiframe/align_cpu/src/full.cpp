#include "full.h"
#include "tables.h"
#include <arm_neon.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
namespace {
// Persistent worker pool (the caller also works): creating threads per stage would cost more than some stages take on a phone.
class Pool {
public:
    explicit Pool(int n) : n_(n) { for (int i = 1; i < n; ++i) th_.emplace_back([this] { loop(); }); }
    ~Pool() { { std::lock_guard<std::mutex> l(m_); stop_ = true; ++gen_; } cv_.notify_all(); for (auto& t : th_) t.join(); }
    void run(int tasks, const std::function<void(int)>& fn) {
        { std::lock_guard<std::mutex> l(m_); fn_ = &fn; tasks_ = tasks; next_ = 0; active_ = int(th_.size()); ++gen_; }
        cv_.notify_all(); work();
        std::unique_lock<std::mutex> l(m_); done_.wait(l, [&] { return active_ == 0; });
    }
private:
    void work() { for (int i; (i = next_.fetch_add(1)) < tasks_;) (*fn_)(i); }
    void loop() { unsigned seen = 0; for (;;) { { std::unique_lock<std::mutex> l(m_); cv_.wait(l, [&] { return gen_ != seen; }); seen = gen_; if (stop_) return; } work(); { std::lock_guard<std::mutex> l(m_); if (--active_ == 0) done_.notify_all(); } } }
    int n_; std::vector<std::thread> th_; std::mutex m_; std::condition_variable cv_, done_; const std::function<void(int)>* fn_ = nullptr; int tasks_ = 0, active_ = 0; unsigned gen_ = 0; bool stop_ = false; std::atomic<int> next_{0};
};
Pool& poolFor(int threads) { static std::unique_ptr<Pool> p; static int n = 0; if (!p || n != threads) { p.reset(new Pool(threads)); n = threads; } return *p; }
template <class F> void parFor(int n, int threads, F&& fn) {
    if (threads <= 1 || n <= 1) { for (int i = 0; i < n; ++i) fn(i); return; }
    poolFor(threads).run(n, std::function<void(int)>(std::ref(fn)));
}
double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// ---------- NEON helpers (as in l3n.cpp)
struct Win { const float* p; int stride; };
inline Win getWin(const Plane& m, int ox, int oy, int n, float* buf, bool clamp) {
    if (ox >= 0 && oy >= 0 && ox + n <= m.w && oy + n <= m.h) return {&m.p[size_t(oy) * m.pitch() + ox], m.pitch()};
    fetchWin(m, ox, oy, n, buf, clamp); return {buf, n};
}
template <class F> inline void bilinearRows(Win w, float fx, float fy, F&& rowFn) {
    const float32x4_t vfx = vdupq_n_f32(fx), vfy = vdupq_n_f32(fy); float32x4_t prev[4];
    for (int j = 0; j < 17; ++j) {
        const float* r = w.p + size_t(j) * w.stride; float32x4_t cur[4];
        for (int v = 0; v < 4; ++v) { const float32x4_t a = vld1q_f32(r + 4 * v), b = vld1q_f32(r + 4 * v + 1); cur[v] = vmlaq_f32(a, vsubq_f32(b, a), vfx); }
        if (j > 0) { float32x4_t s[4]; for (int v = 0; v < 4; ++v) s[v] = vmlaq_f32(prev[v], vsubq_f32(cur[v], prev[v]), vfy); rowFn(j - 1, s); }
        for (int v = 0; v < 4; ++v) prev[v] = cur[v];
    }
}
inline float costBil(const Plane& ref, const Plane& mov, int tx, int ty, V2 c, bool clamp) {
    const float fxF = std::floor(c.x), fyF = std::floor(c.y); float buf[17 * 17];
    const Win w = getWin(mov, tx * 16 + int(fxF), ty * 16 + int(fyF), 17, buf, clamp);
    float32x4_t acc[4] = {vdupq_n_f32(0.f), vdupq_n_f32(0.f), vdupq_n_f32(0.f), vdupq_n_f32(0.f)}; const float* rr = &ref.p[size_t(ty * 16) * ref.pitch() + tx * 16]; const int rs = ref.pitch();
    bilinearRows(w, c.x - fxF, c.y - fyF, [&](int j, float32x4_t* s) { const float* r = rr + size_t(j) * rs; for (int v = 0; v < 4; ++v) acc[v] = vaddq_f32(acc[v], vabdq_f32(vld1q_f32(r + 4 * v), s[v])); });
    return vaddvq_f32(vaddq_f32(vaddq_f32(acc[0], acc[1]), vaddq_f32(acc[2], acc[3])));
}
inline float sad16(const float* a, int as, const float* b, int bs) {
    float32x4_t s0 = vdupq_n_f32(0.f), s1 = s0, s2 = s0, s3 = s0;
    for (int y = 0; y < 16; ++y) { const float* ar = a + size_t(y) * as; const float* br = b + size_t(y) * bs;
        s0 = vaddq_f32(s0, vabdq_f32(vld1q_f32(ar), vld1q_f32(br))); s1 = vaddq_f32(s1, vabdq_f32(vld1q_f32(ar + 4), vld1q_f32(br + 4)));
        s2 = vaddq_f32(s2, vabdq_f32(vld1q_f32(ar + 8), vld1q_f32(br + 8))); s3 = vaddq_f32(s3, vabdq_f32(vld1q_f32(ar + 12), vld1q_f32(br + 12))); }
    return vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3)));
}
// NC candidates at horizontally adjacent offsets (sx0 .. sx0 + NC - 1) of one window row set, sharing the reference loads; one accumulator chain per candidate
template <int NC, bool SQ> inline void multi16(const float* ref, int rs, const float* mov, int ms, float* out) {
    float32x4_t acc[NC]; for (int c = 0; c < NC; ++c) acc[c] = vdupq_n_f32(0.f);
    for (int y = 0; y < 16; ++y) {
        const float* r = ref + size_t(y) * rs; const float* m = mov + size_t(y) * ms;
        const float32x4_t r0 = vld1q_f32(r), r1 = vld1q_f32(r + 4), r2 = vld1q_f32(r + 8), r3 = vld1q_f32(r + 12);
        for (int c = 0; c < NC; ++c) {
            const float* mc = m + c; float32x4_t d0 = vsubq_f32(r0, vld1q_f32(mc)), d1 = vsubq_f32(r1, vld1q_f32(mc + 4)), d2 = vsubq_f32(r2, vld1q_f32(mc + 8)), d3 = vsubq_f32(r3, vld1q_f32(mc + 12));
            if (SQ) acc[c] = vaddq_f32(acc[c], vaddq_f32(vaddq_f32(vmulq_f32(d0, d0), vmulq_f32(d1, d1)), vaddq_f32(vmulq_f32(d2, d2), vmulq_f32(d3, d3))));
            else acc[c] = vaddq_f32(acc[c], vaddq_f32(vaddq_f32(vabsq_f32(d0), vabsq_f32(d1)), vaddq_f32(vabsq_f32(d2), vabsq_f32(d3))));
        }
    }
    for (int c = 0; c < NC; ++c) out[c] = vaddvq_f32(acc[c]);
}
inline float ssd16(const float* a, int as, const float* b, int bs) { float o; multi16<1, true>(a, as, b, bs, &o); return o; }
inline int axisIdx(int idx, int nc, int repeat, int& other) { const float g = (float(idx) + 0.5f) / float(repeat); const float fl = std::floor(g); const int nb = std::min(std::max(int(fl), 0), nc - 1); const float fr = g - fl; other = std::min(std::max(fr < 0.5f ? nb - 1 : nb + 1, 0), nc - 1); return nb; }
inline V2 roundAway(V2 f) {
    V2 rr{std::nearbyint(f.x), std::nearbyint(f.y)};
    if (std::fabs(f.x - rr.x) == 0.5f) rr.x = (f.x < 0 ? -1.f : 1.f) * std::floor(std::fabs(f.x) + 0.5f);
    if (std::fabs(f.y - rr.y) == 0.5f) rr.y = (f.y < 0 ? -1.f : 1.f) * std::floor(std::fabs(f.y) + 0.5f);
    return rr;
}
}  // namespace

// ================= preparation: normalised raw -> local5 (L3), then the valid Gaussian pyramid
// Row bands: each band normalises, blurs horizontally, blurs vertically (L3) and builds its L2 rows from cache-resident buffers, so the
// full-resolution planes are written once (no horizontal-pass plane, no re-read for L2).
void buildPyr(const uint16_t* raw, int w, int h, const float black[4], float white, int threads, Pyr& out) {
    const bool prof = getenv("PREPPROF") != nullptr; double tp0 = nowMs(); auto lap = [&](const char* n) { if (prof) { double t = nowMs(); fprintf(stderr, "  prep %-10s %.2f ms\n", n, t - tp0); tp0 = t; } };
    Plane& l3 = out.l[3]; l3.w = w; l3.h = h; l3.stride = paddedPitch(w); l3.p.assign(size_t(l3.stride) * h, 0.f);
    const int h2 = h / 2 - 4, w2 = w / 2 - 4; Plane& l2 = out.l[2]; l2.w = w2; l2.h = h2; l2.stride = paddedPitch(w2); l2.p.assign(size_t(l2.stride) * h2, 0.f);
    const int BAND = 32, HALO_ROWS = BAND + 8;                   // L3 rows computed per band (the last 8 feed the band's last L2 rows)
    const int bands = (h + BAND - 1) / BAND;
    parFor(bands, threads, [&](int bi) {
        const int y0 = bi * BAND; const int rows = std::min(HALO_ROWS, h - y0);       // L3 rows available in this band's buffer
        std::vector<float> hb(size_t(HALO_ROWS + 4) * w), l3b(size_t(HALO_ROWS) * w), tmp(w + 8), n(w + 12);
        // horizontal pass for rows y0-2 .. y0+rows+1 (clamped)
        for (int r = 0; r < rows + 4; ++r) {
            const int y = std::min(std::max(y0 - 2 + r, 0), h - 1); const float b0 = black[(y & 1) * 2], b1 = black[(y & 1) * 2 + 1]; const float d0 = std::max(1.f, white - b0), d1 = std::max(1.f, white - b1);
            const uint16_t* rw = raw + size_t(y) * w; float* nn = n.data() + 2;
            const float32x4_t vbb = vzip1q_f32(vdupq_n_f32(b0), vdupq_n_f32(b1)), vd = vzip1q_f32(vdupq_n_f32(d0), vdupq_n_f32(d1));
            for (int x = 0; x < w; x += 4) { const float32x4_t f = vcvtq_f32_u32(vmovl_u16(vld1_u16(rw + x))); vst1q_f32(nn + x, vdivq_f32(vsubq_f32(f, vbb), vd)); }
            n[0] = n[1] = n[2]; n[w + 2] = n[w + 3] = n[w + 1];
            float* o = &hb[size_t(r) * w]; const float32x4_t f4 = vdupq_n_f32(4.f), f6 = vdupq_n_f32(6.f), sc = vdupq_n_f32(0.0625f);
            for (int x = 0; x < w; x += 4) { const float* p = n.data() + x; float32x4_t v = vaddq_f32(vaddq_f32(vaddq_f32(vaddq_f32(vld1q_f32(p), vmulq_f32(f4, vld1q_f32(p + 1))), vmulq_f32(f6, vld1q_f32(p + 2))), vmulq_f32(f4, vld1q_f32(p + 3))), vld1q_f32(p + 4)); vst1q_f32(o + x, vmulq_f32(v, sc)); }
        }
        // vertical pass: L3 rows y0 .. y0+rows-1 (neighbours clamped to the image through the clamped hb rows)
        const float32x4_t f4 = vdupq_n_f32(4.f), f6 = vdupq_n_f32(6.f), sc = vdupq_n_f32(0.0625f);
        for (int r = 0; r < rows; ++r) {
            const int y = y0 + r;
            const int yc[5] = {std::min(std::max(y - 2, 0), h - 1), std::min(std::max(y - 1, 0), h - 1), y, std::min(y + 1, h - 1), std::min(y + 2, h - 1)};
            const float* p[5];
            // stored rows: stored[r'] corresponds to clamped image row clamp(y0-2+r'); find r' with that value (unique except at the top edge where rows repeat: any match is identical)
            for (int k = 0; k < 5; ++k) { int rs = yc[k] - (y0 - 2); if (rs < 0) rs = 0; if (rs > rows + 3) rs = rows + 3; p[k] = &hb[size_t(rs) * w]; }
            float* o = &l3b[size_t(r) * w];
            for (int x = 0; x < w; x += 4) { float32x4_t v = vaddq_f32(vaddq_f32(vaddq_f32(vaddq_f32(vld1q_f32(p[0] + x), vmulq_f32(f4, vld1q_f32(p[1] + x))), vmulq_f32(f6, vld1q_f32(p[2] + x))), vmulq_f32(f4, vld1q_f32(p[3] + x))), vld1q_f32(p[4] + x)); vst1q_f32(o + x, vmulq_f32(v, sc)); }
        }
        const int own = std::min(BAND, h - y0);
        static const bool q16 = getenv("QUANT16") != nullptr;   // EXPERIMENT: store the L3 guide as 16-bit fixed point (v = q * 1.5/65535 - 0.25)
        for (int r = 0; r < own; ++r) {
            float* dst = &l3.p[size_t(y0 + r) * l3.stride]; const float* src = &l3b[size_t(r) * w];
            if (!q16) { std::memcpy(dst, src, size_t(w) * 4); continue; }
            const float S = 1.5f / 65535.f, O = -0.25f;
            for (int x = 0; x < w; ++x) { float q = std::nearbyint((src[x] - O) / S); q = std::min(std::max(q, 0.f), 65535.f); dst[x] = q * S + O; }
        }
        // L2 rows i in [y0/2, y0/2 + BAND/2): needs L3 rows 2i .. 2i+8
        for (int i = y0 / 2; i < y0 / 2 + BAND / 2 && i < h2; ++i) {
            const int r0 = 2 * i - y0; if (r0 + 8 >= rows) break;
            for (int x = 0; x < w; x += 4) { float32x4_t a = vdupq_n_f32(0.f); for (int k = 0; k < 9; ++k) a = vaddq_f32(a, vmulq_n_f32(vld1q_f32(&l3b[size_t(r0 + k) * w + x]), RX_K2[k])); vst1q_f32(&tmp[x], a); }
            float* o = &l2.p[size_t(i) * l2.stride];
            int j = 0; for (; j + 4 <= w2; j += 4) { float32x4_t a = vdupq_n_f32(0.f); for (int b = 0; b < 9; ++b) a = vaddq_f32(a, vmulq_n_f32(vld2q_f32(&tmp[2 * j + b]).val[0], RX_K2[b])); vst1q_f32(o + j, a); }
            for (; j < w2; ++j) { float a = 0.f; for (int b = 0; b < 9; ++b) a += RX_K2[b] * tmp[2 * j + b]; o[j] = a; }
        }
    });
    lap("L3+L2");
    auto down4 = [&](const Plane& s, Plane& d) {
        d.h = s.h / 4 - 4; d.w = s.w / 4 - 4; d.stride = paddedPitch(d.w); d.p.assign(size_t(d.stride) * d.h, 0.f);
        parFor(d.h, threads, [&](int i) { std::vector<float> tmp(s.w + 8);
            for (int x = 0; x < s.w; x += 4) { float32x4_t a = vdupq_n_f32(0.f); for (int k = 0; k < 17; ++k) a = vaddq_f32(a, vmulq_n_f32(vld1q_f32(&s.p[size_t(4 * i + k) * s.pitch() + std::min(x, s.w - 4)]), RX_K4[k])); vst1q_f32(&tmp[std::min(x, s.w - 4)], a); }
            int j = 0; for (; j + 4 <= d.w; j += 4) { float32x4_t a = vdupq_n_f32(0.f); for (int b = 0; b < 17; ++b) a = vaddq_f32(a, vmulq_n_f32(vld4q_f32(&tmp[4 * j + b]).val[0], RX_K4[b])); vst1q_f32(&d.p[size_t(i) * d.stride + j], a); }
            for (; j < d.w; ++j) { float a = 0.f; for (int b = 0; b < 17; ++b) a += RX_K4[b] * tmp[4 * j + b]; d.p[size_t(i) * d.stride + j] = a; } });
    };
    down4(out.l[2], out.l[1]); lap("L1"); down4(out.l[1], out.l[0]); lap("L0");
}

// ================= reference tile structure (per burst)
void refTilesAll(const Pyr& P, float alpha, float beta, Tiles out[4]) {
    const int ts[4] = {8, 16, 16, 16};
    for (int l = 0; l < 4; ++l) {
        const Plane& R = P.l[l]; Tiles& T = out[l]; T.w = R.w / ts[l]; T.h = R.h / ts[l]; const size_t n = size_t(T.w) * T.h; T.a00.assign(n, 0); T.a01 = T.a00; T.a11 = T.a00; T.mode.assign(n, 0);
        auto at = [&](int x, int y) { return (x < 0 || y < 0 || x >= R.w || y >= R.h) ? 0.f : R.at(x, y); };
        for (int ty = 0; ty < T.h; ++ty) for (int tx = 0; tx < T.w; ++tx) {
            float sx = 0, sxy = 0, sy = 0, sr = 0;
            for (int j = 0; j < ts[l]; ++j) for (int i = 0; i < ts[l]; ++i) { const int x = tx * ts[l] + i, y = ty * ts[l] + j; const float gx = at(x + 1, y) - at(x - 1, y), gy = at(x, y + 1) - at(x, y - 1); sx += gx * gx; sxy += gx * gy; sy += gy * gy; sr += R.at(x, y); }
            const float nn = float(ts[l] * ts[l]); const float mean = sr / nn; const float e = nn * RX_LEVEL_NOISE[l] * std::max(alpha * mean + beta, 1e-12f);
            const float tr = sx + sy, disc = std::sqrt((sx - sy) * (sx - sy) + 4.f * sxy * sxy); const float l1 = 0.5f * (tr + disc), l2 = 0.5f * (tr - disc);
            const float K = 2.f, k1 = l <= 2 ? 0.5f : K; const float mode = l2 >= K * e ? 2.f : (l1 >= k1 * e ? 1.f : 0.f);
            const size_t i = size_t(ty) * T.w + tx; T.a00[i] = sx; T.a01[i] = sxy; T.a11[i] = sy; T.mode[i] = mode;
        }
    }
}

namespace {
struct FlowGrid { int w, h; std::vector<V2>* v; };
// candidate selection (level 1..3): scale s, repeat r
void candSelect(int level, int scale, int repeat, const Plane& ref, const Plane& mov, const std::vector<V2>& coarse, int cw, int ch, const Tiles& T, const Cfg& cfg, int threads, std::vector<V2>& out) {
    out.assign(size_t(T.w) * T.h, {0, 0});
    parFor(T.h, threads, [&](int ty) { for (int tx = 0; tx < T.w; ++tx) {
        int ox, oy; const int nx = axisIdx(tx, cw, repeat, ox), ny = axisIdx(ty, ch, repeat, oy);
        auto C = [&](int x, int y) { return coarse[size_t(y) * cw + x]; };
        V2 c[4]; c[0] = C(nx, ny); c[1] = C(nx, oy); c[2] = C(ox, ny);
        { const float gx = (float(tx) + 0.5f) / float(repeat) - 0.5f, gy = (float(ty) + 0.5f) / float(repeat) - 0.5f; const float bx = std::floor(gx), by = std::floor(gy); const float fx = gx - bx, fy = gy - by;
          const int lox = std::min(std::max(int(bx), 0), cw - 1), loy = std::min(std::max(int(by), 0), ch - 1), hix = std::min(std::max(int(bx) + 1, 0), cw - 1), hiy = std::min(std::max(int(by) + 1, 0), ch - 1);
          const V2 v00 = C(lox, loy), v10 = C(hix, loy), v01 = C(lox, hiy), v11 = C(hix, hiy);
          V2 top{v00.x * (1 - fx) + v10.x * fx, v00.y * (1 - fx) + v10.y * fx}, bot{v01.x * (1 - fx) + v11.x * fx, v01.y * (1 - fx) + v11.y * fx};
          c[3] = V2{(top.x * (1 - fy) + bot.x * fy), (top.y * (1 - fy) + bot.y * fy)}; }
        const float S = float(scale); const V2 bil{c[3].x * S, c[3].y * S};
        float cost[4]; V2 cs[4]; for (int k = 0; k < 4; ++k) cs[k] = V2{c[k].x * S, c[k].y * S};
        static const int EXP = getenv("CANDEXP") ? atoi(getenv("CANDEXP")) : 0;
        if (EXP == 2) { out[size_t(ty) * T.w + tx] = bil; continue; }
        for (int k = 0; k < 4; ++k) { if (EXP == 1 && k > 0) { cost[k] = cost[0] + 1.f * k; continue; } int same = -1; for (int q = 0; q < k; ++q) if (cs[q].x == cs[k].x && cs[q].y == cs[k].y) { same = q; break; } cost[k] = same >= 0 ? cost[same] : costBil(ref, mov, tx, ty, cs[k], true); }
        int sel = 0; float best = cost[0]; for (int k = 1; k < 4; ++k) if (cost[k] < best) { best = cost[k]; sel = k; }
        const float cBil = cost[3] - best; const V2 outv = sel < 3 ? cs[sel] : bil;
        const float* rb = &ref.p[size_t(ty * 16) * ref.pitch() + tx * 16]; float32x4_t sr = vdupq_n_f32(0.f);
        for (int j = 0; j < 16; ++j) for (int v = 0; v < 4; ++v) sr = vaddq_f32(sr, vld1q_f32(rb + size_t(j) * ref.pitch() + 4 * v));
        const float mean = vaddvq_f32(sr) / 256.f; const float sd = RX_L1_SD[level] * std::sqrt(std::max(cfg.alpha * std::max(mean, 0.f) + cfg.beta, 1e-12f));
        out[size_t(ty) * T.w + tx] = (cBil > 3.f * sd) ? outv : bil; } });
}
// L0: generic block match, tile 8, radius 4, squared error, clamped window, first minimum
void bmGeneric8(const Plane& ref, const Plane& mov, const Tiles& T, std::vector<V2>& flow, int threads) {
    parFor(T.h, threads, [&](int ty) { for (int tx = 0; tx < T.w; ++tx) { const size_t ti = size_t(ty) * T.w + tx; if (T.mode[ti] != 2.f) continue;
        const V2 fl = flow[ti]; const int bx = int(std::nearbyint(fl.x)), by = int(std::nearbyint(fl.y)); float win[16 * 16]; fetchWin(mov, tx * 8 + bx - 4, ty * 8 + by - 4, 16, win, true);
        float best = 0; int w0 = 0;
        for (int c = 0; c < 81; ++c) { const int sy = c / 9, sx = c % 9; float acc = 0; for (int py = 0; py < 8; ++py) for (int px = 0; px < 8; ++px) { const float e = ref.at(tx * 8 + px, ty * 8 + py) - win[(py + sy) * 16 + px + sx]; acc += e * e; } if (c == 0 || acc < best) { best = acc; w0 = c; } }
        flow[ti] = V2{float(bx + w0 % 9 - 4), float(by + w0 / 9 - 4)}; } });
}
// L1/L2: radius 4 with the prior preference
void bmR4(const Plane& ref, const Plane& mov, const Tiles& T, std::vector<V2>& flow, int threads) {
    const float ratio = 0.25f;
    parFor(T.h, threads, [&](int ty) { for (int tx = 0; tx < T.w; ++tx) { const size_t ti = size_t(ty) * T.w + tx; if (T.mode[ti] != 2.f) continue;
        const V2 fl = flow[ti]; const int bx = int(std::nearbyint(fl.x)), by = int(std::nearbyint(fl.y)); float buf[24 * 24]; fetchWin(mov, tx * 16 + bx - 4, ty * 16 + by - 4, 24, buf, true);
        const float* rb = &ref.p[size_t(ty * 16) * ref.pitch() + tx * 16]; float cost[81];
        for (int sy = 0; sy < 9; ++sy) multi16<9, true>(rb, ref.pitch(), buf + sy * 24, 24, cost + sy * 9);
        float best = cost[0]; int win = 0; for (int c = 1; c < 81; ++c) if (cost[c] < best) { best = cost[c]; win = c; }
        auto refined = [&](int c) { const int sy = c / 9, sx = c % 9; const float c0 = cost[c]; float red = 0.f;
            if (sx > 0 && sx < 8) { const float m = cost[c - 1], q = cost[c + 1], k = q - 2.f * c0 + m; if (k > 0.f) red += std::min((q - m) * (q - m) / (8.f * k), c0); }
            if (sy > 0 && sy < 8) { const float m = cost[c - 9], q = cost[c + 9], k = q - 2.f * c0 + m; if (k > 0.f) red += std::min((q - m) * (q - m) / (8.f * k), c0); }
            return std::max(c0 - red, 0.f); };
        float bestP = 3.4e38f; int winP = 4 * 9 + 4; for (int sy = 3; sy <= 5; ++sy) for (int sx = 3; sx <= 5; ++sx) if (cost[sy * 9 + sx] < bestP) { bestP = cost[sy * 9 + sx]; winP = sy * 9 + sx; }
        if (winP != win && !(refined(win) < ratio * refined(winP))) win = winP;
        flow[ti] = V2{float(bx + win % 9 - 4), float(by + win / 9 - 4)}; } });
}
// L3: radius 1, L1 metric, round away at half
void bmR1(const Plane& ref, const Plane& mov, const Tiles& T, std::vector<V2>& flow, int threads) {
    parFor(T.h, threads, [&](int ty) { for (int tx = 0; tx < T.w; ++tx) { const size_t ti = size_t(ty) * T.w + tx; if (T.mode[ti] != 2.f) continue;
        const V2 rr = roundAway(flow[ti]); const int bx = int(rr.x), by = int(rr.y); float buf[18 * 18]; const Win w = getWin(mov, tx * 16 + bx - 1, ty * 16 + by - 1, 18, buf, false);
        const float* rb = &ref.p[size_t(ty * 16) * ref.pitch() + tx * 16]; float bestc = 0; int w0 = 0;
        float cs[9]; for (int sy = 0; sy < 3; ++sy) multi16<3, false>(rb, ref.pitch(), w.p + size_t(sy) * w.stride, w.stride, cs + sy * 3);
        for (int cc = 0; cc < 9; ++cc) { if (cc == 0 || cs[cc] < bestc) { bestc = cs[cc]; w0 = cc; } }
        flow[ti] = V2{float(bx + w0 % 3 - 1), float(by + w0 / 3 - 1)}; } });
}
// Lucas-Kanade, 2 full steps; which: 1 = mode-1 tiles, 2 = mode-2 tiles, 3 = both; clip = per-iteration limit
void lk(int ts, int which, float clip, const Plane& ref, const Plane& mov, const Tiles& T, std::vector<V2>& flow, int threads) {
    parFor(T.h, threads, [&](int ty) { for (int tx = 0; tx < T.w; ++tx) { const size_t ti = size_t(ty) * T.w + tx; const int mode = int(T.mode[ti]);
        const bool handled = which == 3 ? (mode == 1 || mode == 2) : mode == which; if (!handled) continue;
        const float A00 = T.a00[ti], A01 = T.a01[ti], A11 = T.a11[ti]; const float det = A00 * A11 - A01 * A01; const bool ok = std::fabs(det) >= 1e-10f; const float sid = ok ? 1.f / det : 0.f;
        const float tr = A00 + A11, disc = std::sqrt(std::max((A00 - A11) * (A00 - A11) + 4.f * A01 * A01, 0.f)); const float l1 = 0.5f * (tr + disc);
        float vx = std::fabs(A01) > 1e-30f ? A01 : (A00 >= A11 ? 1.f : 0.f), vy = std::fabs(A01) > 1e-30f ? l1 - A00 : (A00 >= A11 ? 0.f : 1.f); const float nrm = std::max(std::sqrt(vx * vx + vy * vy), 1e-30f); const float e1x = vx / nrm, e1y = vy / nrm;
        V2 sF = flow[ti];
        if (ts == 16) {
            alignas(16) float gx[256], gy[256]; const float* rb = &ref.p[size_t(ty * 16) * ref.pitch() + tx * 16]; const bool interior = tx > 0 && ty > 0 && tx < T.w - 1 && ty < T.h - 1;
            if (interior) { for (int j = 0; j < 16; ++j) { const float* r = rb + size_t(j) * ref.pitch(); const float* ru = r - ref.pitch(); const float* rd = r + ref.pitch();
                for (int v = 0; v < 4; ++v) { vst1q_f32(gx + j * 16 + 4 * v, vsubq_f32(vld1q_f32(r + 4 * v + 1), vld1q_f32(r + 4 * v - 1))); vst1q_f32(gy + j * 16 + 4 * v, vsubq_f32(vld1q_f32(rd + 4 * v), vld1q_f32(ru + 4 * v))); } } }
            else { auto R = [&](int xx, int yy) { return (xx < 0 || yy < 0 || xx >= ref.w || yy >= ref.h) ? 0.f : ref.at(xx, yy); }; for (int j = 0; j < 16; ++j) for (int i = 0; i < 16; ++i) { const int x = tx * 16 + i, y = ty * 16 + j; gx[j * 16 + i] = R(x + 1, y) - R(x - 1, y); gy[j * 16 + i] = R(x, y + 1) - R(x, y - 1); } }
            for (int it = 0; it < 2; ++it) {
                const float ipx = std::floor(sF.x), ipy = std::floor(sF.y); float buf[17 * 17]; const Win w = getWin(mov, tx * 16 + int(ipx), ty * 16 + int(ipy), 17, buf, false);
                float32x4_t ax[4] = {vdupq_n_f32(0.f), vdupq_n_f32(0.f), vdupq_n_f32(0.f), vdupq_n_f32(0.f)}, ay[4] = {ax[0], ax[1], ax[2], ax[3]};
                bilinearRows(w, sF.x - ipx, sF.y - ipy, [&](int j, float32x4_t* sv) { const float* r = rb + size_t(j) * ref.pitch(); for (int v = 0; v < 4; ++v) { const float32x4_t dt = vsubq_f32(sv[v], vld1q_f32(r + 4 * v)); ax[v] = vmlaq_f32(ax[v], vld1q_f32(gx + j * 16 + 4 * v), dt); ay[v] = vmlaq_f32(ay[v], vld1q_f32(gy + j * 16 + 4 * v), dt); } });
                const float B0 = -vaddvq_f32(vaddq_f32(vaddq_f32(ax[0], ax[1]), vaddq_f32(ax[2], ax[3]))), B1 = -vaddvq_f32(vaddq_f32(vaddq_f32(ay[0], ay[1]), vaddq_f32(ay[2], ay[3]))); V2 delta; bool upd;
                if (mode == 1) { const float proj = (e1x * B0 + e1y * B1) / std::max(l1, 1e-30f); delta = V2{e1x * proj, e1y * proj}; upd = l1 > 0.f; }
                else { delta = V2{sid * (A11 * B0 - A01 * B1), sid * (-A01 * B0 + A00 * B1)}; upd = ok; }
                delta.x = std::min(std::max(delta.x * 2.f, -clip), clip); delta.y = std::min(std::max(delta.y * 2.f, -clip), clip); if (upd) sF = V2{sF.x + delta.x, sF.y + delta.y};
            }
        } else {
        float gx[256], gy[256], rv[256]; auto R = [&](int xx, int yy) { return (xx < 0 || yy < 0 || xx >= ref.w || yy >= ref.h) ? 0.f : ref.at(xx, yy); };
        for (int j = 0; j < ts; ++j) for (int i = 0; i < ts; ++i) { const int x = tx * ts + i, y = ty * ts + j; gx[j * ts + i] = R(x + 1, y) - R(x - 1, y); gy[j * ts + i] = R(x, y + 1) - R(x, y - 1); rv[j * ts + i] = ref.at(x, y); }
        for (int it = 0; it < 2; ++it) {
            const float ipx = std::floor(sF.x), ipy = std::floor(sF.y), fx = sF.x - ipx, fy = sF.y - ipy; float win[17 * 17]; fetchWin(mov, tx * ts + int(ipx), ty * ts + int(ipy), ts + 1, win, false);
            float sx_ = 0.f, sy_ = 0.f; const int ws = ts + 1;
            for (int j = 0; j < ts; ++j) for (int i = 0; i < ts; ++i) { const float a = win[j * ws + i], b = win[j * ws + i + 1], c2 = win[(j + 1) * ws + i], d = win[(j + 1) * ws + i + 1]; const float x0 = a + (b - a) * fx, x1 = c2 + (d - c2) * fx; const float dt = (x0 + (x1 - x0) * fy) - rv[j * ts + i]; sx_ += gx[j * ts + i] * dt; sy_ += gy[j * ts + i] * dt; }
            const float B0 = -sx_, B1 = -sy_; V2 delta; bool upd;
            if (mode == 1) { const float proj = (e1x * B0 + e1y * B1) / std::max(l1, 1e-30f); delta = V2{e1x * proj, e1y * proj}; upd = l1 > 0.f; }
            else { delta = V2{sid * (A11 * B0 - A01 * B1), sid * (-A01 * B0 + A00 * B1)}; upd = ok; }
            delta.x = std::min(std::max(delta.x * 2.f, -clip), clip); delta.y = std::min(std::max(delta.y * 2.f, -clip), clip); if (upd) sF = V2{sF.x + delta.x, sF.y + delta.y};
        }
        }
        flow[ti] = sF; } });
}
void fillFlow(const Tiles& T, std::vector<V2>& flow) {
    const int nx = T.w, ny = T.h, count = nx * ny; std::vector<V2> sFlow = flow, sOut = flow; std::vector<float> good(count); std::vector<char> todo(count); bool any = false;
    for (int i = 0; i < count; ++i) { const bool g = T.mode[i] == 2.f; good[i] = g ? 1.f : 0.f; todo[i] = g ? 0 : 1; any |= g; }
    if (!any) return; float sig = 1.f; const float limit = 4.f * float(std::max(nx, ny));
    for (int iter = 0; iter < 16; ++iter) {
        if (sig >= limit) break; bool anyTodo = false; for (int i = 0; i < count; ++i) anyTodo |= todo[i] != 0; if (!anyTodo) break;
        const int r = int(4.f * sig + 0.5f); float S = 0.f; for (int k = -r; k <= r; ++k) S += std::exp(-0.5f * float(k * k) / (sig * sig));
        for (int i = 0; i < count; ++i) { if (!todo[i]) continue; const int qx = i % nx, qy = i / nx; float w = 0.f; V2 v{0, 0};
            for (int dy = -r; dy <= r; ++dy) { const float wy = std::exp(-0.5f * float(dy * dy) / (sig * sig)) / S; const int yy = std::min(std::max(qy + dy, 0), ny - 1);
                for (int dx = -r; dx <= r; ++dx) { const float wx = std::exp(-0.5f * float(dx * dx) / (sig * sig)) / S; const int j = yy * nx + std::min(std::max(qx + dx, 0), nx - 1); const float wt = wy * wx; w += wt * good[j]; v.x += wt * good[j] * sFlow[j].x; v.y += wt * good[j] * sFlow[j].y; } }
            if (w > 1e-6f) { const float d = std::max(w, 1e-12f); sOut[i] = V2{v.x / d, v.y / d}; todo[i] = 0; } }
        sig *= 2.f;
    }
    flow = sOut;
}
}  // namespace

void alignFull(const Pyr& ref, const Pyr& mov, const Tiles tiles[4], const Cfg& cfg, int threads, LevelOut out[4], Timing* tm) {
    const int ts[4] = {8, 16, 16, 16}; const int scale[4] = {0, 4, 4, 2}; const int repeat[4] = {0, 2, 4, 2};
    for (int l = 0; l < 4; ++l) { const Tiles& T = tiles[l]; LevelOut& O = out[l]; O.tw = T.w; O.th = T.h; double t0 = nowMs();
        double ta = nowMs(), tb = 0, tc = 0, td = 0; size_t m2 = 0, m1 = 0; for (float m : T.mode) { m2 += m == 2.f; m1 += m == 1.f; }
        if (l == 0) O.prior.assign(size_t(T.w) * T.h, {0, 0});
        else { const LevelOut& C = out[l - 1]; candSelect(l, scale[l], repeat[l], ref.l[l], mov.l[l], C.lk, C.tw, C.th, T, cfg, threads, O.prior); }
        tb = nowMs(); std::vector<V2> f = O.prior;
        if (l == 0) bmGeneric8(ref.l[l], mov.l[l], T, f, threads); else if (l == 3) bmR1(ref.l[l], mov.l[l], T, f, threads); else bmR4(ref.l[l], mov.l[l], T, f, threads);
        O.bm = f; tc = nowMs();
        const float clip = l == 3 ? 1.f : 4.f;
        if (l <= 1) { lk(ts[l], 2, clip, ref.l[l], mov.l[l], T, f, threads); double tf = nowMs(); fillFlow(T, f); if (tm) tm->fillms += nowMs() - tf; lk(ts[l], 1, clip, ref.l[l], mov.l[l], T, f, threads); }
        else lk(ts[l], 3, clip, ref.l[l], mov.l[l], T, f, threads);
        O.lk = f; td = nowMs(); if (tm) tm->lvl[l] += nowMs() - t0;
        if (getenv("LVLPROF") && l >= 2) fprintf(stderr, "   L%d cand %.1f bm %.1f lk(+fill) %.1f ms; tiles mode2 %zu mode1 %zu of %zu\n", l, tb - ta, tc - tb, td - tc, m2, m1, T.mode.size());
    }
}

// ---- simple object API for the device tool
