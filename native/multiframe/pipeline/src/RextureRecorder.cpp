#include <cstddef>
#include <cstdlib>
#include <rawr/raw_gpu_pipeline/RextureFit.h>
#include <rawr/raw_gpu_pipeline/RextureRecorder.h>

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <string>

#ifndef RX_PREP_PG
#define RX_PREP_PG 16
#endif
namespace rawr::raw_gpu_pipeline {
namespace {
constexpr std::uint32_t divUp(std::uint32_t x, std::uint32_t y) { return (x + y - 1u) / y; }
ImageBinding ib(std::uint32_t b, const ArenaImage& i) { return {b, i.view, VK_IMAGE_LAYOUT_GENERAL}; }

struct PreparePc {
    float black[4];
    float white;
    std::int32_t w, h, l2w, l2h, cfa, isBase;
    float alpha, beta;
    std::int32_t skip;
    float gain;  // reference exposure / frame exposure
};
struct PyramidPc {
    std::int32_t dstW, dstH;
};
struct TilesPc {
    std::int32_t ts, level;
    float alpha, beta;
};
struct CandPc {
    std::int32_t repeat;
    float scale;
    std::int32_t level;
    float alpha, beta;
    std::int32_t exactTies;
    std::int32_t fracCost;  // 1: candidates scored at their exact (bilinear) shift; production only, see rx_cand_select
};
struct BlockPc {
    std::int32_t ts, radius, metric, exactTies;
    float priorRatio;  // rx_block_match_r4 only (levels 1-2): prefer the minimum next to the prior, see the shader
};
// Repeating texture near the sampling limit (shutter slats, railings, perforated metal): a far block-match minimum replaces the one
// next to the coarser level's estimate only when its sub-pixel-corrected cost is below this fraction of the near one's. Removes the
// outline artifacts (blobs of tiles aligned one period off) on the Paris shutter; neutral on the synthetic truth bursts.
constexpr float kBmPriorRatio = 0.25f;
struct LkPc {
    std::int32_t ts, which, iterations;
    float clipRadius, eps;
    float stepGain;  // update scale: 1 = the reference's half step, kLkFullStep in production
};
struct RobustPc {
    float alpha, beta;
    std::int32_t debug;
    float gain;
};
bool isShadowCompanion(float gain) { return gain > 0.0f && gain < 1.0f / 1.05f; }

ShaderId accumulationShader(bool debug, bool fit, const RawNormalization& normalization, std::int32_t shadowMask) {
    if (shadowMask != 0) return ShaderId::RxAccumulateShadow;
    if (debug) return ShaderId::RxAccumulate;
    if (!fit) return ShaderId::RxAccumulateLean;
    const auto& b = normalization.blackByPhase;
    const bool uniformBlack = b[0] == b[1] && b[0] == b[2] && b[0] == b[3];
    return uniformBlack ? ShaderId::RxAccumulateFitUniformBlack : ShaderId::RxAccumulateLeanFit;
}

struct AccPc {
    float black[4];
    float white;
    std::int32_t w, h, cfa, debug;
    float frameWeight;
    std::int32_t frames;
    float gain0, gain1;  // reference exposure / frame exposure of the pass's frames
    std::int32_t fit;    // 1: add the companions' green samples to the detail fit sums
    std::int32_t shadowMask;
    float alpha, beta;
};
static_assert(offsetof(AccPc, shadowMask) == 56 && sizeof(AccPc) == 68, "AccPc must match rx_accumulate's push block");
struct FinalPc {
    float black[4];
    float white;
    std::int32_t w, h, cfa, debug;
    std::int32_t row0, rcdY0, rcdRows;  // first row of the dispatch; rows held by the RCD work planes
    std::int32_t rcdPlanes;              // 1: the planes before export / bound, which rx_finalize applies per pixel
    std::int32_t pad[3];                 // the shader's vec4 members start at 16-byte offsets
    float rcdBalance[4];
    std::int32_t mcfaY0, mcfaRows;       // rows held by the merged own-site CFA (rx_mcfa)
    std::int32_t pad2[2];
};
static_assert(offsetof(FinalPc, rcdBalance) == 64 && sizeof(FinalPc) <= 128, "FinalPc must match rx_finalize's push block");
struct FlagsPc {
    std::int32_t w, h;
};
// rx_even: op, pyramid level, image size, single-frame noise model, white balance gains of R and B over G
struct EvenPc {
    std::int32_t op, level, w, h;
    float alpha, beta;
    std::int32_t rrow;
    std::int32_t ox[7];   // atlas column of pyramid level 1 .. 6
    float wbR, wbB;
};
static_assert(offsetof(EvenPc, wbR) == 56 && sizeof(EvenPc) == 64, "EvenPc must match rx_even's push block");
// Rows of one strip of the grain pass (only tests change it: every height must give the same output).
constexpr std::int32_t kStripRows = 256;
// The fallback RCD of a strip also needs the rows around it: its five passes depend on each other over 7 rows.
constexpr std::int32_t kRcdHalo = 8, kRcdRows = kStripRows + 2 * kRcdHalo;
// The merged own-site CFA the RCD reads covers its planes' rows plus the 4 rows its passes read around them.
constexpr std::int32_t kMcfaHalo = 4, kMcfaRows = kRcdRows + 2 * kMcfaHalo;
// Encoding of rx_mcfa (rx_common.glsl RX_MCFA_*): uint16 = black + normalised value x scale.
constexpr float kMcfaBlack = 4096.0f, kMcfaScale = 57344.0f;
std::atomic<std::int32_t> gStripRows{kStripRows};
struct BoundPc {
    float black[4];
    float white;
    std::int32_t w, h, cfa;
    std::int32_t y0, rows, gate;
};
// Push constants of the five RCD passes (rx_rcd_common.glsl): planes hold the image rows [y0, y0 + rows).
struct RcdPc {
    std::uint32_t width, height, pattern;
    std::int32_t y0;
    float black[4], invRange[4], balance[4];
    std::int32_t rows, gate;
    std::int32_t inY0, inRows;  // rows held by the input image
};
struct AxisPc {
    std::int32_t axis;
};
static_assert(sizeof(PreparePc) <= 128);
}  // namespace

ScratchLayout makeRextureScratchLayout(const MultiframeGeometry& g, bool debug, bool detail) {
    ScratchLayout r{};
    r.geometry = g;
    auto img = [&](std::string n, Extent2D e, PixelStorage s, Lifetime l, std::string pool = {}, std::string placeAt = {}) {
        if (!e.width || !e.height) throw std::invalid_argument("rexture layout: empty image " + n);
        if (!pool.empty()) r.placements.push_back({n, std::move(pool), std::move(placeAt)});
        r.images.push_back({std::move(n), e, s, l});
    };
    // Storage precision: the alignment pyramid stays fp32 (fp16 there changes the alignment decisions in repeating and
    // moving texture); everything else (guide mean / variance / tensor / covariance, robustness maps, accumulators) is
    // fp16, which measured within 0.05 DN rms of fp32 and ~1 GiB smaller at 50 MP.
    for (const char* who : {"rx_base_", "rx_alt_"}) {
        const bool base = std::string(who) == "rx_base_";
        const Lifetime life = base ? Lifetime::Burst : Lifetime::Companion;
        for (std::size_t l = 0; l < 4u; ++l)
            img(std::string(who) + "l" + std::to_string(l), g.coarseToFine[l].image, PixelStorage::R32Float, life,
                (!base && l == 3u) ? "companion" : "");
        if (base) {
            img("rx_base_mean", g.guide, PixelStorage::RGBA16Float, life);
            img("rx_base_var", g.guide, PixelStorage::RGBA16Float, life);
        }
    }
    // The per-companion guide images share one pool with the base tensor (live only until the first companion is prepared,
    // and the base kernel's scratch is rx_alt_mean / rx_alt_var, placed after it) and with linear_output (written after the
    // last companion): alias, no extra memory.
    img("rx_base_tensor", g.guide, PixelStorage::RGBA16Float, Lifetime::Burst, "companion", "start:rx_alt_l3");
    img("rx_alt_mean", g.guide, PixelStorage::RGBA16Float, Lifetime::Companion, "companion", "end:rx_alt_l3,rx_base_tensor");
    img("rx_alt_var", g.guide, PixelStorage::RGBA16Float, Lifetime::Companion, "companion", "end:rx_alt_mean");
    img("rx_base_cov", g.guide, PixelStorage::RGBA16Float, Lifetime::Burst);
    if (debug) img("rx_dbg_qinv", g.output, PixelStorage::RGBA32Float, Lifetime::Burst);
    // Accumulators (packed, fp16 storage: each frame's sum is read, added in fp32 and stored back, so it rounds once per
    // frame): A = (sum w x [rgb], sum_frames W^2 [r]), B = (sum w [rgb], ... [g]), C = (... [b]).
    img("rx_acc_a", g.output, PixelStorage::RGBA16Float, Lifetime::Output);
    img("rx_acc_b", g.output, PixelStorage::RG16Float, Lifetime::Output);
    img("rx_acc_c", g.output, PixelStorage::RGBA16Float, Lifetime::Output);
    if (debug) {
        img("rx_dbg_ss2", g.output, PixelStorage::RGBA32Float, Lifetime::Output);
        img("rx_dbg_fin_out", g.output, PixelStorage::RGBA32Float, Lifetime::Output);  // (final rgb, neff)
        img("rx_dbg_fin_pre", g.output, PixelStorage::RGBA32Float, Lifetime::Output);  // (pre-lowcov rgb, conf)
    }
    // Robustness: the frame's weight map, and the burst-long support / cover maps (half resolution, fp16 storage).
    img("rx_er", g.guide, PixelStorage::R16Float, Lifetime::Companion);
    img("rx_er_b", g.guide, PixelStorage::R16Float, Lifetime::Companion);
    img("rx_support", g.guide, PixelStorage::R16Float, Lifetime::Burst);
    img("rx_mot", g.guide, PixelStorage::RG16Float, Lifetime::Burst);   // moving-texture restore: (rejected share, covering) sums
    img("rx_mov_ga", Extent2D{(g.output.width + 7u) / 8u, (g.output.height + 7u) / 8u}, PixelStorage::R16Float, Lifetime::Output);
    img("rx_mov_gb", Extent2D{(g.output.width + 7u) / 8u, (g.output.height + 7u) / 8u}, PixelStorage::R16Float, Lifetime::Output);
    if (debug) {
        img("rx_dbg_pre", g.guide, PixelStorage::R32Float, Lifetime::Companion);
        img("rx_dbg_scale", Extent2D{g.coarseToFine[3].tilesX, g.coarseToFine[3].tilesY}, PixelStorage::R32Float,
            Lifetime::Companion);
    }
    // Alignment: per-level tile structure of the base (persistent) and the companion's flow / block-match cost.
    for (std::size_t l = 0; l < 4u; ++l) {
        const Extent2D tiles{g.coarseToFine[l].tilesX, g.coarseToFine[l].tilesY};
        img("rx_tiles_l" + std::to_string(l), tiles, PixelStorage::RGBA32Float, Lifetime::Burst);
        img("rx_flow_l" + std::to_string(l), tiles, PixelStorage::RG32Float, Lifetime::Companion);
        if (l == 3) img("rx_flow_l3_b", tiles, PixelStorage::RG32Float, Lifetime::Companion);  // second slot of a pair
        img("rx_bmcost_l" + std::to_string(l), tiles, PixelStorage::R32Float, Lifetime::Companion);
        if (debug) {
            img("rx_dbg_prior_l" + std::to_string(l), tiles, PixelStorage::RG32Float, Lifetime::Companion);
            img("rx_dbg_bm_l" + std::to_string(l), tiles, PixelStorage::RG32Float, Lifetime::Companion);
        }
    }
    img("linear_output", g.output, PixelStorage::RGBA16Float, Lifetime::Output, "companion", "start:rx_alt_l3");
    // Grain evening (rx_even): the noise-level grid behind linear_output in the companion pool (everything else in it is dead
    // once the last companion is accumulated); its pyramid scratch reuses the accumulators (rx_acc_a / rx_acc_c), free after the
    // final pass.
    img("rx_lc_m", Extent2D{(g.output.width + 3u) / 4u, (g.output.height + 3u) / 4u}, PixelStorage::R32Float, Lifetime::Output,
        "companion", "end:linear_output");
    // Fallback demosaic (RCD of the merged own-site CFA): computed per strip while finalizing, only near the 16 x 16 tiles flagged
    // by rx_fb_flags, so nothing of image size is kept for it: the strip's merged own-site CFA (uint16) and fp32 work planes
    // (RGB + direction field), behind the noise grid. The verification build runs it once on the whole frame.
    img("rx_fb_tiles", Extent2D{(g.output.width + 15u) / 16u, (g.output.height + 15u) / 16u}, PixelStorage::R32Float,
        Lifetime::Output);
    if (debug) {
        img("rx_rcd_work", g.output, PixelStorage::RGBA32Float, Lifetime::Burst);
        img("rx_rcd_dir", g.output, PixelStorage::RG32Float, Lifetime::Burst);
        img("rx_mcfa", g.output, PixelStorage::R16Uint, Lifetime::Burst);
    } else {
        img("rx_rcd_work", Extent2D{g.output.width, std::uint32_t(std::min<std::uint32_t>(kRcdRows, g.output.height))},
            PixelStorage::RGBA32Float, Lifetime::Output, "companion", "end:rx_lc_m");
        img("rx_rcd_dir", Extent2D{g.output.width, std::uint32_t(std::min<std::uint32_t>(kRcdRows, g.output.height))},
            PixelStorage::RG32Float, Lifetime::Output, "companion", "end:rx_rcd_work");
        img("rx_mcfa", Extent2D{g.output.width, std::uint32_t(std::min<std::uint32_t>(kMcfaRows, g.output.height))},
            PixelStorage::R16Uint, Lifetime::Output, "companion", "end:rx_rcd_dir");
    }
    // Detail fit (rx_fit.comp): the base green plane (read by each companion's motion test; the fitted green after the final
    // pass) and the fit sums (rx_fit_acc + rx_fit_acc2: the centred sample sum and 5 coefficients of the fit's 3 x 3 stencil),
    // full resolution,
    // and the companion's motion weight (half resolution, one per pair slot); 1 x 1 placeholders when the fit is off
    // (rx_accumulate binds them either way).
    const Extent2D fitExtent = detail ? g.output : Extent2D{1u, 1u}, fitCells = detail ? g.guide : Extent2D{1u, 1u};
    img("rx_fit_bg", fitExtent, PixelStorage::RG16Float, Lifetime::Burst);
    img("rx_fit_acc", fitExtent, PixelStorage::RGBA16Float, Lifetime::Burst);
    img("rx_fit_acc2", fitExtent, PixelStorage::RG16Float, Lifetime::Burst);
    img("rx_fit_w", fitCells, PixelStorage::R16Float, Lifetime::Companion);
    img("rx_fit_w_b", fitCells, PixelStorage::R16Float, Lifetime::Companion);
    auto bytes = [](const ImageSpec& s) {
        return static_cast<std::uint64_t>(s.extent.width) * s.extent.height * bytesPerPixel(s.storage);
    };
    for (const auto& q : r.images) r.logicalImageBytes += bytes(q);
    return r;
}

RextureRecorder::RextureRecorder(ResourceArena& arena, VulkanExecutor& executor,
                                 rawr::raw_merge_rexture_gpu::Config config)
    : arena_(arena), executor_(executor), config_(config) {
    if (!rawr::raw_merge_rexture_gpu::valid(config_)) throw std::invalid_argument("rexture recorder: invalid config");
}

void RextureRecorder::recordPrepare(VkCommandBuffer c, bool base, VkImageView rawU16,
                                    const MultiframeFrameParameters& f, float gain) const {
    if (!rawU16) throw std::invalid_argument("rexture recorder: null RAW16 view");
    const std::string who = base ? "rx_base_" : "rx_alt_";
    const auto& l3 = arena_.image(who + "l3");
    const auto& l2 = arena_.image(who + "l2");
    const auto& guide = arena_.image(who + "mean");
    const auto& norm = f.normalization;
    if (!(norm.whiteLevel > *std::max_element(norm.blackByPhase.begin(), norm.blackByPhase.end())))
        throw std::invalid_argument("rexture recorder: invalid black/white");
    PreparePc p{};
    std::copy(norm.blackByPhase.begin(), norm.blackByPhase.end(), p.black);
    p.white = norm.whiteLevel;
    p.w = std::int32_t(l3.extent.width);
    p.h = std::int32_t(l3.extent.height);
    p.l2w = std::int32_t(l2.extent.width);
    p.l2h = std::int32_t(l2.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    p.isBase = base ? 1 : 0;
    p.alpha = config_.noiseAlpha;
    p.beta = config_.noiseBeta;
    p.skip = std::getenv("RX_PREP_SKIP") ? std::atoi(std::getenv("RX_PREP_SKIP")) : 0;
    p.gain = base ? 1.0f : gain;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    // One workgroup per 16 x 16 guide positions (32 x 32 raw pixels).
    executor_.record(c, ShaderId::RxFramePrep,
                     {{raw, ib(1, l3), ib(2, l2), ib(3, arena_.image(who + "mean")), ib(4, arena_.image(who + "var")),
                       ib(5, arena_.image("rx_base_tensor"))},
                      {}},
                     &p, sizeof(p), divUp(guide.extent.width, RX_PREP_PG), divUp(guide.extent.height, RX_PREP_PG));
    computeWriteBarrier(c);
    if (mark_) mark_("prep");
    recordPyramid(c, base);
    if (base && config_.detailRestore) {
        recordFit(c, 0, rawU16, f);
        if (mark_) mark_("fit_base");
    }
}

void RextureRecorder::recordPyramid(VkCommandBuffer c, bool base) const {
    const std::string who = base ? "rx_base_" : "rx_alt_";
    for (int l = 1; l >= 0; --l) {  // l2 -> l1, then l1 -> l0
        const auto& src = arena_.image(who + "l" + std::to_string(l + 1));
        const auto& dst = arena_.image(who + "l" + std::to_string(l));
        PyramidPc p{std::int32_t(dst.extent.width), std::int32_t(dst.extent.height)};
        executor_.record(c, ShaderId::RxPyramid, {{ib(0, src), ib(1, dst)}, {}}, &p, sizeof(p),
                         divUp(dst.extent.width, 8), divUp(dst.extent.height, 8));
        computeWriteBarrier(c);
        if (mark_) mark_(l == 1 ? "pyr_l1" : "pyr_l0");
    }
}

}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
void RextureRecorder::recordBaseKernel(VkCommandBuffer c, bool debug) const {
    const auto& tensor = arena_.image("rx_base_tensor");
    const auto& tmpA = arena_.image("rx_alt_mean");  // scratch: free until the first companion is prepared
    const auto& tmpB = arena_.image("rx_alt_var");
    const auto& cov = arena_.image("rx_base_cov");
    const std::uint32_t gx = divUp(tensor.extent.width, 16), gy = divUp(tensor.extent.height, 16);
    AxisPc vertical{0}, horizontal{1};
    executor_.record(c, ShaderId::RxKernelBlur, {{ib(0, tensor), ib(1, tmpA)}, {}}, &vertical, sizeof(vertical), gx, gy);
    computeWriteBarrier(c);
    if (mark_) mark_("blur_v");
    executor_.record(c, ShaderId::RxKernelBlur, {{ib(0, tmpA), ib(1, tmpB)}, {}}, &horizontal, sizeof(horizontal), gx, gy);
    computeWriteBarrier(c);
    if (mark_) mark_("blur_h");
    struct KernelPc {
        float alpha, beta;
    } kpc{config_.noiseAlpha, config_.noiseBeta};
    executor_.record(c, ShaderId::RxKernelCov, {{ib(0, tmpB), ib(1, tensor), ib(2, cov), ib(3, arena_.image("rx_base_mean"))}, {}}, &kpc,
                     sizeof(kpc), gx, gy);
    computeWriteBarrier(c);
    if (mark_) mark_("cov");
    if (debug) {
        const auto& q = arena_.image("rx_dbg_qinv");
        executor_.record(c, ShaderId::RxQinvDebug, {{ib(0, cov), ib(1, q)}, {}}, nullptr, 0, divUp(q.extent.width, 16),
                         divUp(q.extent.height, 16));
        computeWriteBarrier(c);
    }
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
namespace {
// Reference alignment configuration (coarse l = 0 .. fine l = 3): tile size, search radius, metric (1 = L2 clamped,
// 0 = L1 zero outside) and the flow scale from the next coarser level.
constexpr std::uint32_t kTileSize[4] = {8, 16, 16, 16};
constexpr std::uint32_t kRadius[4] = {4, 4, 4, 1};
constexpr std::int32_t kMetric[4] = {1, 1, 1, 0};
// Matches TPW in rx_block_match_r1: 27 of 32 lanes score three sets of nine candidates.
constexpr std::uint32_t kBmR1TilesPerGroup = 3;
constexpr std::uint32_t kUpsampleScale[4] = {0, 4, 4, 2};
constexpr std::int32_t kLkIterations = 6;
// Production LK: the gradient is the central difference r(x + 1) - r(x - 1), twice the slope, which makes the reference's
// Gauss-Newton step move half way (the error halves per iteration, so it needs 6). The full step reaches the same flow in 2
// (synthetic truth bursts within +-0.02 dB of the 6 half steps; real bursts: noise and edge detail within 0.3%), 2.5x less LK.
constexpr std::int32_t kLkIterationsFullStep = 2;
constexpr float kLkFullStep = 2.0f;
constexpr float kHessianEps = 1.0e-10f;

// Profile mark names per alignment level (cand, bm, lk, fill, lk1): the per-level split of the stage totals.
constexpr const char* kLevelMark[5][4] = {{"cand_l0", "cand_l1", "cand_l2", "cand_l3"},
                                          {"bm_l0", "bm_l1", "bm_l2", "bm_l3"},
                                          {"lk_l0", "lk_l1", "lk_l2", "lk_l3"},
                                          {"fill_l0", "fill_l1", "fill_l2", "fill_l3"},
                                          {"lk1_l0", "lk1_l1", "lk1_l2", "lk1_l3"}};

void copyFlow(VkCommandBuffer c, const ArenaImage& src, const ArenaImage& dst) {
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, nullptr,
                         0, nullptr);
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {src.extent.width, src.extent.height, 1};
    vkCmdCopyImage(c, src.image, VK_IMAGE_LAYOUT_GENERAL, dst.image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    VkMemoryBarrier a{};
    a.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    a.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    a.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &a, 0, nullptr,
                         0, nullptr);
}
}  // namespace

void RextureRecorder::recordBaseTiles(VkCommandBuffer c) const {
    for (std::uint32_t l = 0; l < 4u; ++l) {
        const auto& ref = arena_.image("rx_base_l" + std::to_string(l));
        const auto& tiles = arena_.image("rx_tiles_l" + std::to_string(l));
        TilesPc p{std::int32_t(kTileSize[l]), std::int32_t(l), config_.noiseAlpha, config_.noiseBeta};
        executor_.record(c, ShaderId::RxRefTiles, {{ib(0, ref), ib(1, tiles)}, {}}, &p, sizeof(p), tiles.extent.width,
                         tiles.extent.height);
        computeWriteBarrier(c);
    }
    if (mark_) mark_("ref_tiles");
}

void RextureRecorder::recordAlignmentLevel(VkCommandBuffer c, std::uint32_t l, bool debug, std::uint32_t slot) const {
    if (l >= 4u) throw std::invalid_argument("rexture recorder: invalid alignment level");
    const std::string ls = std::to_string(l);
    const auto& ref = arena_.image("rx_base_l" + ls);
    const auto& mov = arena_.image("rx_alt_l" + ls);
    const auto& flow = arena_.image(l == 3 && slot == 1 ? std::string("rx_flow_l3_b") : "rx_flow_l" + ls);
    const auto& tiles = arena_.image("rx_tiles_l" + ls);
    const std::uint32_t tx = flow.extent.width, ty = flow.extent.height;
    if (l == 0) {
        if (tx * ty > 1024u) throw std::runtime_error("rexture recorder: coarsest alignment grid too large");
        const VkClearColorValue zero{};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(c, flow.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        VkMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0,
                             nullptr, 0, nullptr);
    } else {
        const auto& coarse = arena_.image("rx_flow_l" + std::to_string(l - 1));
        const std::uint32_t coarseTs = kTileSize[l - 1];
        CandPc p{std::int32_t((kUpsampleScale[l] * coarseTs) / 16u), float(kUpsampleScale[l]), std::int32_t(l),
                 config_.noiseAlpha, config_.noiseBeta, debug ? 1 : 0, debug ? 0 : 1};  // the verification build keeps the reference's integer shifts
        DispatchBindings inputs{{ib(0, ref), ib(1, mov), ib(2, coarse), ib(3, flow)}, {}};
        if (!debug) inputs.images.push_back(ib(4, tiles));
        executor_.record(c, debug ? ShaderId::RxCandSelect : ShaderId::RxCandSelectLean, inputs, &p, sizeof(p), tx, ty);
        computeWriteBarrier(c);
    }
    if (mark_ && l > 0) mark_(kLevelMark[0][l]);
    if (debug) copyFlow(c, flow, arena_.image("rx_dbg_prior_l" + ls));
    BlockPc bp{std::int32_t(kTileSize[l]), std::int32_t(kRadius[l]), kMetric[l], debug ? 1 : 0, debug ? 0.0f : kBmPriorRatio};
    const DispatchBindings bmSets{{ib(0, ref), ib(1, mov), ib(2, flow), ib(3, tiles), ib(4, arena_.image("rx_bmcost_l" + ls))}, {}};
    if (l == 3u && !debug) {
        // Finest level (tile 16, radius 1, L1): one thread per (tile, candidate), kBmR1TilesPerGroup tiles per workgroup.
        executor_.record(c, ShaderId::RxBlockMatchR1, bmSets, &bp, sizeof(bp), divUp(tx * ty, kBmR1TilesPerGroup), 1u);
    } else if ((l == 1u || l == 2u) && !debug) {
        executor_.record(c, ShaderId::RxBlockMatchR4, bmSets, &bp, sizeof(bp), tx, ty);
    } else {
        executor_.record(c, ShaderId::RxBlockMatch, bmSets, &bp, sizeof(bp), tx, ty);
    }
    computeWriteBarrier(c);
    if (mark_) mark_(kLevelMark[1][l]);
    if (debug) copyFlow(c, flow, arena_.image("rx_dbg_bm_l" + ls));
    // Levels above the coarsest: mode 2 and mode 1 tiles are independent, one dispatch. The coarsest level fills the
    // unconstrained tiles from the constrained ones between the two.
    // Level 1 is filled like the coarsest: a tile too faint to measure (a dark wall, wood grain) otherwise keeps the coarser level's estimate, which
    // for such a tile is far short of the real motion and is refined at no finer level.
    const bool fillLevel = l == 0u || (l == 1u && tx * ty <= 1024u);
    // The verification build keeps the reference's half steps.
    LkPc lk{std::int32_t(kTileSize[l]), fillLevel ? 2 : 3, debug ? kLkIterations : kLkIterationsFullStep, float(kRadius[l]),
            kHessianEps, debug ? 1.0f : kLkFullStep};
    // The four-pixels-per-lane LK kernel covers a 16x16 tile at any pyramid level.
    const ShaderId lkId = kTileSize[l] == 16u && !debug ? ShaderId::RxLkFine : ShaderId::RxLk;
    executor_.record(c, lkId, {{ib(0, ref), ib(1, mov), ib(2, flow), ib(3, tiles)}, {}}, &lk, sizeof(lk), tx, ty);
    computeWriteBarrier(c);
    if (mark_) mark_(kLevelMark[2][l]);
    if (fillLevel) {
        executor_.record(c, ShaderId::RxFill, {{ib(0, flow), ib(1, tiles)}, {}}, nullptr, 0, 1, 1);
        computeWriteBarrier(c);
        if (mark_) mark_(kLevelMark[3][l]);
        lk.which = 1;
        executor_.record(c, lkId, {{ib(0, ref), ib(1, mov), ib(2, flow), ib(3, tiles)}, {}}, &lk, sizeof(lk), tx,
                         ty);
        computeWriteBarrier(c);
        if (mark_) mark_(kLevelMark[4][l]);
    }
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
void RextureRecorder::recordBurstClear(VkCommandBuffer c) const {
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkClearColorValue zero{};
    vkCmdClearColorImage(c, arena_.image("rx_mot").image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    vkCmdClearColorImage(c, arena_.image("rx_support").image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    for (const char* n : {"rx_acc_a", "rx_acc_b", "rx_acc_c", "rx_dbg_ss2", "rx_fit_acc", "rx_fit_acc2"}) {
        try {
            vkCmdClearColorImage(c, arena_.image(n).image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
        } catch (const std::out_of_range&) {  // debug-only image
        }
    }
    VkMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0,
                         nullptr);
}

// guide positions per robustness workgroup side; OT in rx_robust.comp
constexpr std::uint32_t kRobustTile = 32;

void RextureRecorder::recordRobustness(VkCommandBuffer c, bool debug, std::uint32_t slot, float gain, bool allowShadow) const {
    const auto& er = arena_.image(slot == 1 ? "rx_er_b" : "rx_er");
    const RobustPc p{config_.noiseAlpha, config_.noiseBeta, debug ? 1 : 0, gain};
    const auto shader = config_.shadowWeighting && allowShadow && isShadowCompanion(gain) ? ShaderId::RxRobustShadow : ShaderId::RxRobust;
    const ArenaImage& dbgPre = debug ? arena_.image("rx_dbg_pre") : er;       // never written without debug
    const ArenaImage& dbgScale = debug ? arena_.image("rx_dbg_scale") : er;
    executor_.record(c, shader,
                     {{ib(0, arena_.image(slot == 1 ? "rx_flow_l3_b" : "rx_flow_l3")), ib(1, arena_.image("rx_base_mean")),
                       ib(2, arena_.image("rx_base_var")), ib(3, arena_.image("rx_alt_mean")),
                       ib(4, arena_.image("rx_alt_var")), ib(5, er), ib(6, arena_.image("rx_support")),
                       ib(7, dbgPre), ib(8, dbgScale), ib(9, arena_.image("rx_mot"))},
                      {}},
                     &p, sizeof(p), divUp(er.extent.width, kRobustTile), divUp(er.extent.height, kRobustTile));
    computeWriteBarrier(c);
    if (mark_) mark_("robust");
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
namespace {
ImageBinding raw8(VkImageView v) { return {8, v, VK_IMAGE_LAYOUT_GENERAL}; }
}  // namespace
void RextureRecorder::recordAccumulate(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f,
                                       bool debug, float gain, bool allowShadow) const {
    if (!rawU16) throw std::invalid_argument("rexture recorder: null RAW16 view");
    const auto& a = arena_.image("rx_acc_a");
    AccPc p{};
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = std::int32_t(a.extent.width);
    p.h = std::int32_t(a.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    p.debug = debug ? 1 : 0;
    p.frameWeight = 1.0f;
    p.frames = 1;
    p.gain0 = p.gain1 = gain;
    p.fit = config_.detailRestore ? 1 : 0;
    p.shadowMask = config_.shadowWeighting && allowShadow && isShadowCompanion(gain) ? 1 : 0;
    p.alpha = config_.noiseAlpha;
    p.beta = config_.noiseBeta;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    const ArenaImage& ss2 = debug ? arena_.image("rx_dbg_ss2") : a;   // never touched without debug
    executor_.record(c, accumulationShader(debug, config_.detailRestore, f.normalization, p.shadowMask),
                     {{raw, ib(1, arena_.image("rx_flow_l3")), ib(2, arena_.image("rx_er")), ib(3, arena_.image("rx_base_cov")),
                       ib(4, a), ib(5, arena_.image("rx_acc_b")), ib(6, arena_.image("rx_acc_c")), ib(7, ss2),
                       raw8(rawU16), ib(9, arena_.image("rx_flow_l3")), ib(10, arena_.image("rx_er")),
                       ib(11, arena_.image("rx_fit_w")), ib(12, arena_.image("rx_fit_acc")), ib(13, arena_.image("rx_fit_w")),
                       ib(14, arena_.image("rx_fit_acc2")), ib(15, arena_.image("rx_fit_bg"))},
                      {}},
                     &p, sizeof(p), divUp(a.extent.width, 16), divUp(a.extent.height, 16));
    computeWriteBarrier(c);
    if (mark_) mark_("accumulate");
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
void RextureRecorder::recordFinalize(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f,
                                     bool debug) const {
    recordFinalImage(c, rawU16, f, debug);
    recordGrainPass(c);
    recordRestoration(c, rawU16, f);
}

void RextureRecorder::recordFinalImage(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f,
                                       bool debug) const {
    if (!rawU16) throw std::invalid_argument("rexture recorder: null RAW16 view");
    const auto& out = arena_.image("linear_output");
    const std::int32_t w = std::int32_t(out.extent.width), h = std::int32_t(out.extent.height);
    const auto& tiles = arena_.image("rx_fb_tiles");
    if (debug) {  // the verification build: every tile on, the whole-frame RCD of the merged own-site CFA
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkClearColorValue one{{1.0f, 1.0f, 1.0f, 1.0f}};
        vkCmdClearColorImage(c, tiles.image, VK_IMAGE_LAYOUT_GENERAL, &one, 1, &range);
        VkMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &b, 0, nullptr, 0,
                             nullptr);
        recordMergedCfa(c, rawU16, f, 0, h);
        recordRcd(c, arena_.image("rx_mcfa").view, f, 0, h, false, true, 0, h, true);
    } else {
        const FlagsPc fp{w, h};
        executor_.record(c, ShaderId::RxFbFlags,
                         {{ib(0, arena_.image("rx_acc_a")), ib(1, arena_.image("rx_acc_b")), ib(2, arena_.image("rx_acc_c")),
                           ib(3, arena_.image("rx_support")), ib(4, tiles)},
                          {}},
                         &fp, sizeof(fp), divUp(std::uint32_t(w), 16), divUp(std::uint32_t(h), 16));
        computeWriteBarrier(c);
        if (mark_) mark_("fb_flags");
    }
    FinalPc p{};
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = w;
    p.h = h;
    p.cfa = std::int32_t(config_.cfa);
    p.debug = debug ? 1 : 0;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    const auto& accA = arena_.image("rx_acc_a");
    const auto& accC = arena_.image("rx_acc_c");
    const ArenaImage& dbgOut = debug ? arena_.image("rx_dbg_fin_out") : accA;  // never written without debug
    const ArenaImage& dbgPre = debug ? arena_.image("rx_dbg_fin_pre") : accA;
    const auto& noiseGrid = arena_.image("rx_lc_m");
    const auto& work = arena_.image("rx_rcd_work");
    // strips of whole 16 x 16 groups: RCD (fallback tiles only) on the strip's rows plus a margin, then the final pass
    const std::int32_t strip = debug ? h : std::max(16, gStripRows / 16 * 16);
    // one descriptor set per dispatch and program, from the executor's pool of 1024 sets per chunk
    if ((h + strip - 1) / strip > 1000) throw std::invalid_argument("rexture recorder: image too tall for the final pass");
    for (std::int32_t r0 = 0; r0 < h; r0 += strip) {
        const std::int32_t r1 = std::min(r0 + strip, h);
        if (debug) {
            p.rcdY0 = 0;
            p.rcdRows = h;
            p.mcfaY0 = 0;
            p.mcfaRows = h;
        } else {
            const std::int32_t y0 = std::max(r0 - kRcdHalo, 0), y1 = std::min(r1 + kRcdHalo, h);
            if (y1 - y0 > std::int32_t(work.extent.height)) throw std::logic_error("rexture recorder: RCD strip too tall");
            const std::int32_t m0 = std::max(y0 - kMcfaHalo, 0), m1 = std::min(y1 + kMcfaHalo, h);
            recordMergedCfa(c, rawU16, f, m0, m1 - m0);
            recordRcd(c, arena_.image("rx_mcfa").view, f, y0, y1 - y0, true, /*exportAndBound=*/false, m0, m1 - m0, true);
            if (mark_) mark_("rcd");
            p.rcdY0 = y0;
            p.rcdRows = y1 - y0;
            p.mcfaY0 = m0;
            p.mcfaRows = m1 - m0;
        }
        p.row0 = r0;
        p.rcdPlanes = debug ? 0 : 1;
        for (int i = 0; i < 3; ++i) p.rcdBalance[i] = config_.whiteBalance[i];
        p.rcdBalance[3] = 1.0f;
        executor_.record(c, ShaderId::RxFinalize,
                         {{raw, ib(1, arena_.image("rx_base_cov")), ib(2, accA), ib(3, arena_.image("rx_acc_b")), ib(4, accC),
                           ib(5, arena_.image("rx_support")), ib(6, work), ib(7, out), ib(8, dbgOut), ib(9, dbgPre),
                           ib(10, noiseGrid), ib(11, tiles), ib(12, arena_.image("rx_mcfa"))},
                          {}},
                         &p, sizeof(p), divUp(std::uint32_t(w), 16), divUp(std::uint32_t(r1 - r0), 16));
        computeWriteBarrier(c);
        if (mark_) mark_("final");
    }
}

void RextureRecorder::recordRestoration(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f) const {
    // The detail fit starts from the grain pass's output.
    if (config_.detailRestore) {
        recordFit(c, 1, rawU16, f);
        if (mark_) mark_("fit");
        recordFit(c, 2, rawU16, f);
        if (mark_) mark_("fit_add");
    }
    if (config_.movingRestore) {
        recordMovingRestore(c, rawU16, f);
        if (mark_) mark_("moving");
    }
}

// Moving-texture restore (rx_moving.comp): the base frame's fine detail back where most covering companions were rejected for
// motion over a broad area (config.movingRestore).
void RextureRecorder::recordMovingRestore(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f) const {
    if (!config_.movingRestore) return;
    struct { float black[4]; float white; std::int32_t w, h, cfa, op; float iwb[3]; float alpha, beta; } p{};
    const auto& out = arena_.image("linear_output");
    const auto& ga = arena_.image("rx_mov_ga");
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = std::int32_t(out.extent.width);
    p.h = std::int32_t(out.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    for (int i = 0; i < 3; ++i) p.iwb[i] = 1.0f / f.whiteBalance[i];
    p.alpha = config_.noiseAlpha;
    p.beta = config_.noiseBeta;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    const DispatchBindings b{{raw, ib(1, out), ib(2, arena_.image("rx_mot")), ib(3, arena_.image("rx_lc_m")), ib(4, ga),
                              ib(5, arena_.image("rx_mov_gb")), ib(6, arena_.image("rx_acc_a"))},
                             {}};
    for (std::int32_t op = 0; op < 5; ++op) {
        p.op = op;
        const Extent2D grid = op < 3 ? ga.extent : out.extent;
        executor_.record(c, ShaderId::RxMoving, b, &p, sizeof(p), divUp(grid.width, 16), divUp(grid.height, 16));
        computeWriteBarrier(c);
    }
}

void RextureRecorder::recordFitMotion(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f, float gain,
                                      std::uint32_t slot) const {
    if (!config_.detailRestore) return;
    recordFit(c, 3, rawU16, f, gain, slot);
    if (mark_) mark_("fit_motion");
}

void RextureRecorder::recordFit(VkCommandBuffer c, std::int32_t op, VkImageView rawU16, const MultiframeFrameParameters& f,
                                float gain, std::uint32_t slot) const {
    const auto& out = arena_.image("linear_output");
    rexture_fit::PushConstants p{};
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = std::int32_t(out.extent.width);
    p.h = std::int32_t(out.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    p.op = op;
    p.omega = rexture_fit::kOmega;
    p.delta = rexture_fit::kDelta;
    for (int i = 0; i < 3; ++i) p.iwb[i] = 1.0f / f.whiteBalance[i];
    p.alpha = config_.noiseAlpha;
    p.beta = config_.noiseBeta;
    p.gain = gain;
    p.grainFloor = config_.fullDetailStep ? 1.0f : rexture_fit::kStepGrainFloor;
    p.grainLo = rexture_fit::kStepGrainLo;
    p.grainHi = rexture_fit::kStepGrainHi;
    const auto& weight = arena_.image(slot == 1 ? "rx_fit_w_b" : "rx_fit_w");
    const Extent2D grid = op == 3 ? weight.extent : out.extent;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    executor_.record(c, op == 3 ? ShaderId::RxFitMotion : ShaderId::RxFit,
                     {{raw, ib(1, arena_.image("rx_fit_bg")), ib(2, arena_.image("rx_fit_acc")), ib(3, out),
                       ib(4, arena_.image(slot == 1 ? "rx_flow_l3_b" : "rx_flow_l3")), ib(5, weight), ib(6, arena_.image("rx_fit_acc2"))},
                      {}},
                     &p, sizeof(p), divUp(grid.width, 16), divUp(grid.height, 16));
    computeWriteBarrier(c);
}

std::uint32_t RextureRecorder::finalImageMarks(std::uint32_t height, bool debug) noexcept {
    if (debug) return 7u;  // six whole-image RCD marks and the final image
    const std::uint32_t strip = std::uint32_t(std::max(16, gStripRows / 16 * 16));
    const std::uint32_t strips = (height + strip - 1u) / strip;
    return 1u + strips * 2u;  // flags, then RCD and final image for each strip
}

std::uint32_t RextureRecorder::finalizeMarks(std::uint32_t height, bool debug, bool detail, bool moving) noexcept {
    return finalImageMarks(height, debug) + 1u + (detail ? 2u : 0u) + (moving ? 1u : 0u);
}

void RextureRecorder::setStripRowsForTesting(std::uint32_t rows) noexcept {
    gStripRows = rows == 0 ? kStripRows : std::clamp(std::int32_t(rows), 16, kStripRows);
}

// Evens out the grain where the merge kept fewer frames than its surroundings, in place on linear_output (see rx_even.comp):
// the clean neighbours' level (1/8 resolution), the pyramid G_1 .. G_6, the rebuilt levels R_5 .. R_1, the level 0 gains,
// then the output.
void RextureRecorder::recordGrainPass(VkCommandBuffer c) const {
    const auto& out = arena_.image("linear_output");
    const auto& atlas = arena_.image("rx_acc_a");
    const auto& gain = arena_.image("rx_acc_c");
    const auto& refA = arena_.image("rx_mov_ga");
    const std::int32_t w = std::int32_t(out.extent.width), h = std::int32_t(out.extent.height);
    const auto size = [&](std::int32_t l) {
        return Extent2D{std::uint32_t((w + (1 << l) - 1) >> l), std::uint32_t((h + (1 << l) - 1) >> l)};
    };
    std::uint32_t atlasW = 0;
    for (std::int32_t l = 1; l <= 6; ++l) atlasW += size(l).width;
    if (atlasW > atlas.extent.width || 2u * size(1).height > atlas.extent.height)
        throw std::invalid_argument("rexture recorder: image too small for the grain evening pyramid");
    const DispatchBindings b{{ib(0, out), ib(1, atlas), ib(2, gain), ib(3, arena_.image("rx_lc_m")), ib(4, refA),
                              ib(5, arena_.image("rx_mov_gb"))},
                             {}};
    const auto& wb = config_.whiteBalance;
    EvenPc q{0, 0, w, h, config_.noiseAlpha, config_.noiseBeta, std::int32_t(size(1).height), {}, wb[0] / wb[1], wb[2] / wb[1]};
    for (std::int32_t l = 1, x = 0; l <= 6; ++l) { q.ox[l] = x; x += std::int32_t(size(l).width); }
    const auto run = [&](std::int32_t op, std::int32_t level, std::uint32_t gx, std::uint32_t gy) {
        q.op = op;
        q.level = level;
        executor_.record(c, ShaderId::RxEven, b, &q, sizeof(q), gx, gy);
        computeWriteBarrier(c);
    };
    for (std::int32_t op = 0; op <= 4; ++op) run(op, 0, divUp(refA.extent.width, 16), divUp(refA.extent.height, 16));
    for (std::int32_t l = 1; l <= 6; ++l) run(5, l, divUp(size(l).width, 16), divUp(size(l).height, 8));    // G_l, A_{l-1}
    for (std::int32_t l = 0; l <= 5; ++l) run(6, l, divUp(size(l + 1).width, 16), divUp(size(l + 1).height, 16));   // a_l
    for (std::int32_t l = 5; l >= 0; --l) run(7, l, divUp(size(l).width, 16), divUp(size(l).height, 16));   // R_l
    if (mark_) mark_("grain");
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
void RextureRecorder::recordBaseDemosaic(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f) const {
    // Verification build only: RCD + bound of the whole frame, ungated, into the full-size work planes.
    const std::int32_t h = std::int32_t(arena_.image("rx_rcd_work").extent.height);
    recordRcd(c, rawU16, f, 0, h, false, true, 0, h, false);
}

void RextureRecorder::recordMergedCfa(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f, std::int32_t y0,
                                      std::int32_t rows) const {
    const auto& mcfa = arena_.image("rx_mcfa");
    const auto& out = arena_.image("linear_output");
    if (rows <= 0 || rows > std::int32_t(mcfa.extent.height)) throw std::logic_error("rexture recorder: merged CFA strip too tall");
    FinalPc p{};
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = std::int32_t(out.extent.width);
    p.h = std::int32_t(out.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    p.mcfaY0 = y0;
    p.mcfaRows = rows;
    const auto& accA = arena_.image("rx_acc_a");
    // bindings of rx_finalize; the variant reads the sums and writes binding 12
    executor_.record(c, ShaderId::RxMergedCfa,
                     {{ImageBinding{0, rawU16, VK_IMAGE_LAYOUT_GENERAL}, ib(1, arena_.image("rx_base_cov")), ib(2, accA),
                       ib(3, arena_.image("rx_acc_b")), ib(4, arena_.image("rx_acc_c")), ib(5, arena_.image("rx_support")),
                       ib(6, arena_.image("rx_rcd_work")), ib(7, out), ib(8, accA), ib(9, accA), ib(10, arena_.image("rx_lc_m")),
                       ib(11, arena_.image("rx_fb_tiles")), ib(12, mcfa)},
                      {}},
                     &p, sizeof(p), divUp(std::uint32_t(p.w), 16), divUp(std::uint32_t(rows), 16));
    computeWriteBarrier(c);
}

// fp32 RCD of the image rows [y0, y0 + rows) into rx_rcd_work (direction field in rx_rcd_dir), then the native-range bound
// in place. gate: only near the tiles flagged in rx_fb_tiles.
void RextureRecorder::recordRcd(VkCommandBuffer c, VkImageView rawU16, const MultiframeFrameParameters& f, std::int32_t y0,
                                std::int32_t rows, bool gate, bool exportAndBound, std::int32_t inY0, std::int32_t inRows,
                                bool merged) const {
    if (!rawU16) throw std::invalid_argument("rexture recorder: null RAW16 view");
    const auto& out = arena_.image("rx_rcd_work");
    const auto& dir = arena_.image("rx_rcd_dir");
    const auto& tiles = arena_.image("rx_fb_tiles");
    if (rows <= 0 || rows > std::int32_t(out.extent.height)) throw std::invalid_argument("rexture recorder: invalid RCD rows");
    RcdPc p{};
    p.width = out.extent.width;
    p.height = arena_.image("linear_output").extent.height;
    p.pattern = static_cast<std::uint32_t>(config_.cfa);
    p.y0 = y0;
    p.rows = rows;
    p.gate = gate ? 1 : 0;
    p.inY0 = inY0;
    p.inRows = inRows;
    for (int i = 0; i < 4; ++i) {
        p.black[i] = merged ? kMcfaBlack : f.normalization.blackByPhase[i];
        p.invRange[i] = merged ? 1.0f / kMcfaScale : 1.0f / (f.normalization.whiteLevel - f.normalization.blackByPhase[i]);
    }
    for (int i = 0; i < 3; ++i) p.balance[i] = config_.whiteBalance[i];
    p.balance[3] = 1.0f;
    ImageBinding raw{0, rawU16, VK_IMAGE_LAYOUT_GENERAL};
    const DispatchBindings b{{raw, ib(1, dir), ib(2, out), ib(3, tiles)}, {}};
    const std::uint32_t half = (p.width + 1u) / 2u, n = std::uint32_t(rows);
    // production workgroup sizes of the library: direction 4x32, green 4x32, diagonal 32x8 (half width), green sites 8x32
    // (half width), export 4x32
    executor_.record(c, ShaderId::RxRcdDirection, b, &p, sizeof(p), divUp(p.width, 4), divUp(n, 32));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_dir");
    executor_.record(c, ShaderId::RxRcdGreen, b, &p, sizeof(p), divUp(p.width, 4), divUp(n, 32));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_green");
    executor_.record(c, ShaderId::RxRcdDiagonal, b, &p, sizeof(p), divUp(half, 32), divUp(n, 8));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_diag");
    executor_.record(c, ShaderId::RxRcdGreenSites, b, &p, sizeof(p), divUp(half, 8), divUp(n, 32));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_sites");
    if (!exportAndBound) return;   // production: rx_finalize exports and bounds the pixels it reads
    executor_.record(c, ShaderId::RxRcdExport, b, &p, sizeof(p), divUp(p.width, 4), divUp(n, 32));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_export");
    // The bound pass reads its input at image coordinates: the whole-frame runs (verification build) only.
    if (inY0 != 0 || inRows < std::int32_t(p.height)) throw std::logic_error("rexture recorder: RCD bound needs a whole-frame input");
    BoundPc bp{};
    if (merged) {
        std::fill(std::begin(bp.black), std::end(bp.black), kMcfaBlack);
        bp.white = kMcfaBlack + kMcfaScale;
    } else {
        std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), bp.black);
        bp.white = f.normalization.whiteLevel;
    }
    bp.w = std::int32_t(p.width);
    bp.h = std::int32_t(p.height);
    bp.cfa = std::int32_t(config_.cfa);
    bp.y0 = y0;
    bp.rows = rows;
    bp.gate = gate ? 1 : 0;
    executor_.record(c, ShaderId::RxRcdBound, {{raw, ib(1, out), ib(2, tiles)}, {}}, &bp, sizeof(bp), divUp(p.width, 16),
                     divUp(n, 16));
    computeWriteBarrier(c);
    if (mark_ && !gate) mark_("rcd_bound");
}
}  // namespace rawr::raw_gpu_pipeline

namespace rawr::raw_gpu_pipeline {
void RextureRecorder::recordAccumulatePair(VkCommandBuffer c, VkImageView rawSlot0, VkImageView rawSlot1,
                                           const MultiframeFrameParameters& f, float gain0, float gain1, int allowedShadowMask) const {
    if (!rawSlot0 || !rawSlot1) throw std::invalid_argument("rexture recorder: null RAW16 view");
    const auto& a = arena_.image("rx_acc_a");
    AccPc p{};
    std::copy(f.normalization.blackByPhase.begin(), f.normalization.blackByPhase.end(), p.black);
    p.white = f.normalization.whiteLevel;
    p.w = std::int32_t(a.extent.width);
    p.h = std::int32_t(a.extent.height);
    p.cfa = std::int32_t(config_.cfa);
    p.debug = 0;
    p.frameWeight = 1.0f;
    p.frames = 2;
    p.gain0 = gain0;
    p.gain1 = gain1;
    p.fit = config_.detailRestore ? 1 : 0;
    if (config_.shadowWeighting)
        p.shadowMask = allowedShadowMask & ((isShadowCompanion(gain0) ? 1 : 0) | (isShadowCompanion(gain1) ? 2 : 0));
    p.alpha = config_.noiseAlpha;
    p.beta = config_.noiseBeta;
    ImageBinding raw{0, rawSlot0, VK_IMAGE_LAYOUT_GENERAL};
    executor_.record(c, accumulationShader(false, config_.detailRestore, f.normalization, p.shadowMask),
                     {{raw, ib(1, arena_.image("rx_flow_l3")), ib(2, arena_.image("rx_er")), ib(3, arena_.image("rx_base_cov")),
                       ib(4, a), ib(5, arena_.image("rx_acc_b")), ib(6, arena_.image("rx_acc_c")), ib(7, a), raw8(rawSlot1),
                       ib(9, arena_.image("rx_flow_l3_b")), ib(10, arena_.image("rx_er_b")),
                       ib(11, arena_.image("rx_fit_w")), ib(12, arena_.image("rx_fit_acc")), ib(13, arena_.image("rx_fit_w_b")),
                       ib(14, arena_.image("rx_fit_acc2")), ib(15, arena_.image("rx_fit_bg"))},
                      {}},
                     &p, sizeof(p), divUp(a.extent.width, 16), divUp(a.extent.height, 16));
    computeWriteBarrier(c);
    if (mark_) mark_("accumulate");
}
}  // namespace rawr::raw_gpu_pipeline
