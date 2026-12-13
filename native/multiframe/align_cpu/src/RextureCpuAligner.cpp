#include <rawr/raw_align_cpu/RextureCpuAligner.h>

#include "full.h"

namespace rawr::raw_align_cpu {

struct RextureCpuAligner::Impl {
    int width = 0, height = 0, threads = 1;
    float black[4]{};
    float white = 1.0f;
    Cfg cfg{0.0f, 0.0f};
    Pyr reference, companion;
    Tiles tiles[4];
};

RextureCpuAligner::RextureCpuAligner(int width, int height, const float black[4], float white, int threads)
    : impl_(std::make_unique<Impl>()) {
    impl_->width = width;
    impl_->height = height;
    impl_->threads = threads < 1 ? 1 : threads;
    for (int i = 0; i < 4; ++i) impl_->black[i] = black[i];
    impl_->white = white;
}
RextureCpuAligner::~RextureCpuAligner() = default;

void RextureCpuAligner::setReference(const std::uint16_t* raw) {
    buildPyr(raw, impl_->width, impl_->height, impl_->black, impl_->white, impl_->threads, impl_->reference);
}
void RextureCpuAligner::setNoise(float alpha, float beta) {
    impl_->cfg = Cfg{alpha, beta};
    refTilesAll(impl_->reference, alpha, beta, impl_->tiles);
}
void RextureCpuAligner::prepare(const std::uint16_t* raw) {
    buildPyr(raw, impl_->width, impl_->height, impl_->black, impl_->white, impl_->threads, impl_->companion);
}
void RextureCpuAligner::align(std::vector<float>& flow, int& gridW, int& gridH) {
    LevelOut levels[4];
    alignFull(impl_->reference, impl_->companion, impl_->tiles, impl_->cfg, impl_->threads, levels, nullptr);
    gridW = levels[3].tw;
    gridH = levels[3].th;
    flow.resize(std::size_t(gridW) * std::size_t(gridH) * 2u);
    for (std::size_t i = 0; i < levels[3].lk.size(); ++i) {
        flow[2 * i] = levels[3].lk[i].x;
        flow[2 * i + 1] = levels[3].lk[i].y;
    }
}

}  // namespace rawr::raw_align_cpu
