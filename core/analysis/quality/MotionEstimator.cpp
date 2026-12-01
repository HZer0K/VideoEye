#include "core/analysis/quality/MotionEstimator.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <limits>

namespace videoeye {
namespace {

// 参考块越界时用的哨兵值：任何真实 SAD 都不可能接近它。
constexpr long long kInvalidSad = std::numeric_limits<long long>::max() / 4;

// 块内采样步长：保证每块取到约 4x4 个采样点，而不是逐像素算满 —— 16x16 块是
// 256 次减法，4x4 只要 16 次，精度对块匹配足够（SAD 只用于比较候选位移）。
int SampleStep(int w, int h) {
    const int m = std::min(w, h);
    if (m >= 16)
        return 4;
    if (m >= 8)
        return 2;
    return 1;
}

int ReadSample(const MotionEstimator::Plane& plane, int x, int y) {
    const auto* row = plane.data + static_cast<std::ptrdiff_t>(y) * plane.stride;
    if (plane.bit_depth > 8) {
        // 10/12bit 在 FFmpeg 里就是小端 uint16，stride 仍按字节给。
        return reinterpret_cast<const uint16_t*>(row)[x];
    }
    return row[x];
}

struct SadResult {
    long long cost = kInvalidSad;
    int samples = 0;
};

// 以 (x0,y0) 为块左上角、位移 (dx,dy) 时的采样 SAD。参考块越界直接判无效，
// 不用边缘复制 —— 复制会让边界块凭空出现"完美匹配"的假矢量。
SadResult BlockSad(const MotionEstimator::Plane& cur, const MotionEstimator::Plane& ref, int x0, int y0, int w, int h,
                   int dx, int dy, int step) {
    const int rx0 = x0 + dx;
    const int ry0 = y0 + dy;
    if (rx0 < 0 || ry0 < 0 || rx0 + w > ref.width || ry0 + h > ref.height)
        return {};

    SadResult result;
    result.cost = 0;
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            const int diff = ReadSample(cur, x0 + x, y0 + y) - ReadSample(ref, rx0 + x, ry0 + y);
            result.cost += std::abs(diff);
            ++result.samples;
        }
    }
    if (result.samples == 0)
        return {};
    return result;
}

} // namespace

MotionEstimator::MotionEstimator() = default;

void MotionEstimator::SetConfig(const Config& config) {
    config_ = config;
    config_.block_size = std::max(4, config_.block_size);
    config_.search_radius = std::max(1, config_.search_radius);
    if (config_.max_mean_abs_diff <= 0.0)
        config_.max_mean_abs_diff = 20.0;
}

std::vector<EstimatedMotionBlock> MotionEstimator::Estimate(const Plane& cur, const Plane& ref) const {
    std::vector<EstimatedMotionBlock> blocks;

    if (!cur.data || !ref.data)
        return blocks;
    // 分辨率不一致（换镜头/换分辨率）时不能估计：坐标语义都对不上。
    if (cur.width != ref.width || cur.height != ref.height)
        return blocks;
    if (cur.width <= 0 || cur.height <= 0)
        return blocks;

    const int bs = std::max(4, config_.block_size);
    const int radius = std::max(1, config_.search_radius);
    // 阈值按位深放大：10bit 的一个码值间隔是 8bit 的 4 倍，同一个"视觉上可接受"的
    // 平均绝对差在 10bit 下自然是 4 倍。
    const double depth_scale = static_cast<double>(1 << std::max(0, cur.bit_depth - 8));
    const double max_cost_per_sample = config_.max_mean_abs_diff * depth_scale;

    const int grid_w = (cur.width + bs - 1) / bs;
    const int grid_h = (cur.height + bs - 1) / bs;
    blocks.reserve(static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h));

    for (int y0 = 0; y0 < cur.height; y0 += bs) {
        for (int x0 = 0; x0 < cur.width; x0 += bs) {
            // 右/下边缘的块不足一个网格边长，按实际剩余像素算尺寸，并照样输出 ——
            // 丢掉它们会让总块数与网格对不上。
            const int w = std::min(bs, cur.width - x0);
            const int h = std::min(bs, cur.height - y0);
            const int step = SampleStep(w, h);

            int best_dx = 0;
            int best_dy = 0;
            SadResult best = BlockSad(cur, ref, x0, y0, w, h, 0, 0, step);
            if (best.cost >= kInvalidSad)
                continue;

            // 三步搜索：16 → 8 → 4 → 2 → 1。每轮在 8 邻域里找更优点并移动到那里，
            // 直到本步长内不再改善（guard 防止退化情况下死循环）。
            for (int s = radius; s >= 1; s >>= 1) {
                bool improved = true;
                int guard = 0;
                while (improved && guard++ <= 8) {
                    improved = false;
                    for (int oy = -1; oy <= 1; ++oy) {
                        for (int ox = -1; ox <= 1; ++ox) {
                            if (ox == 0 && oy == 0)
                                continue;
                            const int ndx = best_dx + ox * s;
                            const int ndy = best_dy + oy * s;
                            if (std::abs(ndx) > radius || std::abs(ndy) > radius)
                                continue;
                            const SadResult candidate = BlockSad(cur, ref, x0, y0, w, h, ndx, ndy, step);
                            if (candidate.cost < best.cost) {
                                best = candidate;
                                best_dx = ndx;
                                best_dy = ndy;
                                improved = true;
                            }
                        }
                    }
                }
            }

            // 匹配不上就不输出：真帧内块/遮挡块本来就没有对应位移，
            // 强行给 (0,0) 会把"不可匹配"伪装成"静止"。
            const double mean = static_cast<double>(best.cost) / static_cast<double>(best.samples);
            if (mean > max_cost_per_sample)
                continue;

            EstimatedMotionBlock block;
            block.block_x = x0 + w / 2;
            block.block_y = y0 + h / 2;
            block.block_w = static_cast<int>(w);
            block.block_h = static_cast<int>(h);
            block.motion_scale = 4;
            block.motion_x = best_dx * block.motion_scale;
            block.motion_y = best_dy * block.motion_scale;
            blocks.push_back(block);
        }
    }

    return blocks;
}

} // namespace videoeye
