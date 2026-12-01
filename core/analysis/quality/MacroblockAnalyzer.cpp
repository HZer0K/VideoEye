#include "core/analysis/quality/MacroblockAnalyzer.h"
#include "infrastructure/logging/Logger.h"

#ifdef _MSC_VER
#define _USE_MATH_DEFINES
#endif

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavutil/frame.h>
#include <libavutil/motion_vector.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace videoeye {

namespace {

// 运动矢量 -> 像素幅度 / 角度。码流路径 (ConvertMotionVector) 与软件估计路径
// (EstimateMotionVectors) 必须同一口径，否则两条路径的幅度分桶不可比。
void FillMotionPolarity(model::MotionVectorInfo& info) {
    const double scale = (info.motion_scale > 0) ? static_cast<double>(info.motion_scale) : 1.0;
    const double px_motion = info.motion_x / scale;
    const double py_motion = info.motion_y / scale;
    info.motion_magnitude = std::sqrt(px_motion * px_motion + py_motion * py_motion);
    if (info.motion_magnitude > 0.001) {
        info.motion_angle = std::atan2(py_motion, px_motion) * 180.0 / M_PI;
        if (info.motion_angle < 0) {
            info.motion_angle += 360.0;
        }
    }
}

// FFmpeg 8 移除了 AVFrame::key_frame，改由 flags 里的 AV_FRAME_FLAG_KEY 表达。
bool FrameIsKey(const AVFrame* frame) {
    return frame && (frame->flags & AV_FRAME_FLAG_KEY) != 0;
}

} // namespace

namespace {

// 块去重键: B 帧的同一块会同时给出前向 / 后向两条记录，dst 与 block_w/h 完全相同，
// 只有 source 不同。用 (中心 X, 中心 Y, 宽, 高) 作为块的身份。
// 坐标是像素位置，16 位足够覆盖到 65535 (8K 也只有 7680)。
uint64_t MakeBlockKey(const model::MotionVectorInfo& mv) {
    return static_cast<uint64_t>(static_cast<uint16_t>(mv.block_x)) |
           (static_cast<uint64_t>(static_cast<uint16_t>(mv.block_y)) << 16) |
           (static_cast<uint64_t>(mv.block_w) << 32) | (static_cast<uint64_t>(mv.block_h) << 40);
}

struct BlockAggregate {
    uint8_t w = 0;
    uint8_t h = 0;
    double magnitude = 0.0; // 同一块的前/后向记录取较大幅度
};

} // namespace

MacroblockAnalyzer::MacroblockAnalyzer() {
    LOG_INFO("宏块分析器已初始化");
}

MacroblockAnalyzer::~MacroblockAnalyzer() = default;

model::MacroblockFrameAnalysis MacroblockAnalyzer::AnalyzeFrame(const AVFrame* frame, int frame_index, int64_t pts,
                                                                double timestamp, int frame_type, int codec_id) {

    model::MacroblockFrameAnalysis result;
    result.frame_index = frame_index;
    result.pts = pts;
    result.timestamp = timestamp;
    result.frame_type = frame_type;
    result.codec_id = codec_id;

    if (!frame) {
        LOG_WARN("宏块分析: AVFrame 为空");
        return result;
    }

    result.frame_width = frame->width;
    result.frame_height = frame->height;

    // 提取运动矢量。码流侧优先：side data 是解码器给出的真实块级数据，
    // 软件估计只是它的降级替代，两者都在时绝不能混用。
    std::vector<model::MotionVectorInfo> mvs = ExtractMotionVectors(frame);
    bool estimated = false;
    if (mvs.empty() && CanEstimateFrame(frame, frame_type, codec_id)) {
        estimated = EstimateMotionVectors(frame, &mvs);
    }

    result.has_motion_vectors = !mvs.empty();
    if (estimated) {
        result.motion_source = model::MotionVectorSource::Estimated;
    } else if (!mvs.empty()) {
        result.motion_source = model::MotionVectorSource::Bitstream;
    }
    result.motion_vectors = std::move(mvs);

    // 估计路径的块是固定网格，统计必须按这个边长铺，不能沿用 HEVC 的 64x64 CTU。
    const int grid_override = estimated ? motion_estimator_.GetConfig().block_size : 0;
    result.stats = ComputeStats(result.motion_vectors, frame->width, frame->height, codec_id, grid_override);
    if (estimated) {
        result.stats.estimated_block_size = grid_override;
        // 真实 CU/PU 划分与帧内块数无法从像素还原，估计路径明确不给这两项，
        // 由界面显示"不可用"，而不是拿网格数冒充。
        result.stats.intra_count_available = false;
        result.stats.intra_count = 0;
    }

    if (frame_type == AV_PICTURE_TYPE_I && frame->width > 0 && frame->height > 0 &&
        (codec_id == AV_CODEC_ID_H264 || codec_id == AV_CODEC_ID_HEVC)) {
        bool is_hevc = (codec_id == AV_CODEC_ID_HEVC);
        int block = is_hevc ? 64 : 16; // HEVC CTU 64x64, H.264 宏块 16x16
        int mb_w = (frame->width + block - 1) / block;
        int mb_h = (frame->height + block - 1) / block;
        result.stats.intra_count = mb_w * mb_h;
        result.stats.total_blocks = result.stats.intra_count;
        result.stats.block_counts_estimated = true;
        result.stats.intra_count_available = true;
    }

    // 参考帧缓存只由 I / P 帧更新，且必须放在估计之后 —— 当前帧不能当自己的参考。
    UpdateReferenceFrame(frame, frame_type);

    return result;
}

std::vector<model::MotionVectorInfo> MacroblockAnalyzer::ExtractMotionVectors(const AVFrame* frame) {
    std::vector<model::MotionVectorInfo> result;

    if (!frame)
        return result;

    // 从 side data 中获取运动矢量
    AVFrameSideData* sd = av_frame_get_side_data(frame, AV_FRAME_DATA_MOTION_VECTORS);
    if (!sd || sd->size <= 0) {
        return result;
    }

    const int mv_count = sd->size / static_cast<int>(sizeof(AVMotionVector));
    if (mv_count <= 0)
        return result;

    result.reserve(mv_count);
    const AVMotionVector* mvs = reinterpret_cast<const AVMotionVector*>(sd->data);

    for (int i = 0; i < mv_count; ++i) {
        result.push_back(ConvertMotionVector(mvs[i]));
    }

    return result;
}

model::MacroblockStats MacroblockAnalyzer::ComputeStats(const std::vector<model::MotionVectorInfo>& mvs,
                                                        int frame_width, int frame_height, int codec_id,
                                                        int grid_block_override) {

    model::MacroblockStats stats;

    if (mvs.empty())
        return stats;

    const bool is_hevc = (codec_id == AV_CODEC_ID_HEVC);
    // 软件估计的块是固定网格，语义与 H.264 的 16x16 宏块 / HEVC 的 64x64 CTU 都不是一回事，
    // 所以估计路径不做帧内块估算（覆盖率能算，但"未覆盖"= 帧内 这个前提不成立）。
    const bool supports_intra_estimate = grid_block_override <= 0 && (codec_id == AV_CODEC_ID_H264 || is_hevc);
    const int grid_block = grid_block_override > 0 ? grid_block_override : (is_hevc ? 64 : 16);

    // 块尺寸按 codec 自适应铺一次网格: 这是"总块数"的唯一来源。
    int grid_w = 0;
    int grid_h = 0;
    std::vector<uint8_t> covered; // 每个网格单元是否被至少一个 inter 块覆盖
    if (frame_width > 0 && frame_height > 0) {
        grid_w = (frame_width + grid_block - 1) / grid_block;
        grid_h = (frame_height + grid_block - 1) / grid_block;
        stats.total_blocks = grid_w * grid_h;
        stats.block_counts_estimated = true;
        if (supports_intra_estimate)
            covered.assign(static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h), 0);
    }

    // 去重: B 帧同一块的前向 / 后向两条记录只算一块。否则块大小分布与平均幅度都会翻倍。
    std::unordered_map<uint64_t, BlockAggregate> blocks;
    blocks.reserve(mvs.size());

    int covered_cells = 0;
    for (const auto& mv : mvs) {
        // 参考方向仍按记录数统计: 一块双向前后各一条，是两条真实的参考记录。
        if (mv.source < 0) {
            stats.forward_count++;
        } else if (mv.source > 0) {
            stats.backward_count++;
        }

        const auto [it, inserted] =
            blocks.try_emplace(MakeBlockKey(mv), BlockAggregate{mv.block_w, mv.block_h, mv.motion_magnitude});
        if (!inserted && mv.motion_magnitude > it->second.magnitude) {
            it->second.magnitude = mv.motion_magnitude;
        }

        // 网格覆盖: 把该块的像素范围映射到宏块/CTU 单元，用于 P/B 帧的帧内块估算。
        if (!covered.empty()) {
            const int left = std::max(0, mv.block_x - mv.block_w / 2);
            const int right = std::min(frame_width - 1, mv.block_x + mv.block_w / 2 - 1);
            const int top = std::max(0, mv.block_y - mv.block_h / 2);
            const int bottom = std::min(frame_height - 1, mv.block_y + mv.block_h / 2 - 1);
            if (right >= left && bottom >= top) {
                const int x0 = left / grid_block;
                const int x1 = right / grid_block;
                const int y0 = top / grid_block;
                const int y1 = bottom / grid_block;
                for (int gy = y0; gy <= y1; ++gy) {
                    for (int gx = x0; gx <= x1; ++gx) {
                        const auto index = static_cast<std::size_t>(gy) * static_cast<std::size_t>(grid_w) + gx;
                        if (covered[index] == 0) {
                            covered[index] = 1;
                            covered_cells++;
                        }
                    }
                }
            }
        }
    }

    stats.distinct_block_count = static_cast<int>(blocks.size());

    double sum_magnitude = 0.0;
    for (const auto& entry : blocks) {
        const BlockAggregate& block = entry.second;
        // 块大小分布 (统一覆盖 H.264 与 HEVC 全部 PU 尺寸)
        AccumulateBlockSize(stats, block.w, block.h);

        // 运动幅度统计 (按去重块)
        AccumulateMagnitude(stats, block.magnitude);
        sum_magnitude += block.magnitude;
        if (block.magnitude > stats.max_motion_magnitude) {
            stats.max_motion_magnitude = block.magnitude;
        }
    }

    if (!blocks.empty())
        stats.avg_motion_magnitude = sum_magnitude / static_cast<double>(blocks.size());

    // P/B 帧帧内估算: 网格单元减去被 inter 块覆盖的单元。H.264 的 8x8/16x8 分区会落在
    // 同一个 16x16 单元里，按单元去重后不会重复扣减，比"记录数对不上网格"可靠。
    if (supports_intra_estimate && !covered.empty()) {
        stats.intra_count = stats.total_blocks - covered_cells;
        stats.intra_count_available = true;
    }

    return stats;
}

model::MotionVectorInfo MacroblockAnalyzer::ConvertMotionVector(const AVMotionVector& mv) {
    model::MotionVectorInfo info;
    info.block_x = mv.dst_x;
    info.block_y = mv.dst_y;
    info.block_w = mv.w;
    info.block_h = mv.h;
    info.motion_x = mv.motion_x;
    info.motion_y = mv.motion_y;
    info.motion_scale = mv.motion_scale;
    info.source = mv.source;

    FillMotionPolarity(info);

    return info;
}

void MacroblockAnalyzer::SetSoftwareMotionEstimationEnabled(bool enabled) {
    if (software_estimation_enabled_ == enabled)
        return;
    software_estimation_enabled_ = enabled;
    // 关掉时把参考帧一起丢掉：重新打开后拿一帧旧的当参考会算出一堆错位的矢量。
    if (!enabled)
        ResetReferenceFrame();
}

void MacroblockAnalyzer::ResetReferenceFrame() {
    ref_luma8_.clear();
    ref_luma16_.clear();
    ref_width_ = 0;
    ref_height_ = 0;
    ref_bit_depth_ = 0;
    ref_pts_ = INT64_MIN;
}

bool MacroblockAnalyzer::CanEstimateFrame(const AVFrame* frame, int frame_type, int codec_id) const {
    if (!software_estimation_enabled_)
        return false;
    if (!frame || !frame->data[0] || frame->width <= 0 || frame->height <= 0)
        return false;

    // 解码器本来就会导出运动矢量的编码不参与估计：那些编码这里只是"这一帧没有记录"，
    // 再叠一套像素估计会和码流语义打架，也没必要。
    if (CodecType::SupportsMotionVectorExport(codec_id))
        return false;

    // 只有帧间帧才有参考。I / SI / BI 帧整帧帧内，估计出来的只会是噪声。
    // AV_PICTURE_TYPE_NONE (0) 在 VP9 / AV1 上很常见（解码器不填 pict_type），
    // 这时退到 key_frame 判断：标了关键帧的就是帧内帧。
    if (frame_type == AV_PICTURE_TYPE_I || frame_type == AV_PICTURE_TYPE_SI || frame_type == AV_PICTURE_TYPE_BI) {
        return false;
    }
    if (frame_type == AV_PICTURE_TYPE_NONE && FrameIsKey(frame))
        return false;

    if (ref_width_ <= 0 || ref_height_ <= 0 || ref_bit_depth_ <= 0)
        return false;
    if (ref_width_ != frame->width || ref_height_ != frame->height)
        return false;

    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    if (!desc || desc->nb_components == 0)
        return false;
    const int depth = desc->comp[0].depth;
    if (depth < 8 || depth > 12)
        return false;
    return depth == ref_bit_depth_;
}

bool MacroblockAnalyzer::EstimateMotionVectors(const AVFrame* frame, std::vector<model::MotionVectorInfo>* out) {
    if (!out || ref_bit_depth_ <= 0)
        return false;

    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    if (!desc)
        return false;

    MotionEstimator::Plane cur;
    cur.data = frame->data[0];
    // linesize 可能为负（垂直翻转存储），行距取绝对值。
    cur.stride = std::abs(frame->linesize[0]);
    cur.width = frame->width;
    cur.height = frame->height;
    cur.bit_depth = desc->comp[0].depth;
    if (cur.stride <= 0)
        return false;

    MotionEstimator::Plane ref;
    ref.width = ref_width_;
    ref.height = ref_height_;
    ref.bit_depth = ref_bit_depth_;
    if (ref_bit_depth_ > 8) {
        ref.data = reinterpret_cast<const uint8_t*>(ref_luma16_.data());
        ref.stride = ref_width_ * static_cast<int>(sizeof(uint16_t));
    } else {
        ref.data = ref_luma8_.data();
        ref.stride = ref_width_;
    }
    if (!ref.data)
        return false;

    const auto blocks = motion_estimator_.Estimate(cur, ref);
    if (blocks.empty())
        return false;

    out->clear();
    out->reserve(blocks.size());
    for (const auto& block : blocks) {
        model::MotionVectorInfo mv;
        mv.block_x = block.block_x;
        mv.block_y = block.block_y;
        mv.block_w = static_cast<uint8_t>(std::min(block.block_w, 255));
        mv.block_h = static_cast<uint8_t>(std::min(block.block_h, 255));
        mv.motion_x = block.motion_x;
        mv.motion_y = block.motion_y;
        mv.motion_scale = static_cast<uint16_t>(block.motion_scale);
        // 手里只有上一锚帧，所以软件估计永远是前向参考（source < 0）。
        mv.source = -1;
        FillMotionPolarity(mv);
        out->push_back(mv);
    }
    return true;
}

void MacroblockAnalyzer::UpdateReferenceFrame(const AVFrame* frame, int frame_type) {
    if (!frame || !frame->data[0] || frame->width <= 0 || frame->height <= 0)
        return;
    // 只有锚帧更新参考：B 帧跟着更新会让参考逐帧漂移成"上一显示帧"，
    // 与编码器真正的前向参考（最近的 I/P）不符。pict_type 缺失 (NONE) 时
    // 关键帧仍要收进参考，否则 VP9 / AV1 整段都拿不到参考帧。
    const bool is_anchor = frame_type == AV_PICTURE_TYPE_I || frame_type == AV_PICTURE_TYPE_P ||
                           frame_type == AV_PICTURE_TYPE_SP ||
                           (frame_type == AV_PICTURE_TYPE_NONE && FrameIsKey(frame));
    if (!is_anchor)
        return;

    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    if (!desc || desc->nb_components == 0)
        return;
    const int depth = desc->comp[0].depth;
    if (depth < 8 || depth > 12)
        return;

    const int stride = std::abs(frame->linesize[0]);
    if (stride <= 0)
        return;

    const int64_t pts = (frame->best_effort_timestamp != AV_NOPTS_VALUE) ? frame->best_effort_timestamp : frame->pts;
    // 暂停补采会把同一帧再投一次；参考已经是这一帧本身，重复拷贝只是浪费带宽。
    if (pts != AV_NOPTS_VALUE && pts == ref_pts_ && ref_width_ == frame->width && ref_height_ == frame->height &&
        ref_bit_depth_ == depth) {
        return;
    }

    const std::size_t row_samples = static_cast<std::size_t>(frame->width);
    if (depth > 8) {
        ref_luma16_.resize(row_samples * static_cast<std::size_t>(frame->height));
        const int src_stride = stride / static_cast<int>(sizeof(uint16_t));
        const auto* src = reinterpret_cast<const uint16_t*>(frame->data[0]);
        for (int y = 0; y < frame->height; ++y) {
            std::memcpy(ref_luma16_.data() + static_cast<std::size_t>(y) * row_samples,
                        src + static_cast<std::ptrdiff_t>(y) * src_stride, row_samples * sizeof(uint16_t));
        }
        ref_luma8_.clear();
    } else {
        ref_luma8_.resize(row_samples * static_cast<std::size_t>(frame->height));
        for (int y = 0; y < frame->height; ++y) {
            std::memcpy(ref_luma8_.data() + static_cast<std::size_t>(y) * row_samples,
                        frame->data[0] + static_cast<std::ptrdiff_t>(y) * stride, row_samples);
        }
        ref_luma16_.clear();
    }

    ref_width_ = frame->width;
    ref_height_ = frame->height;
    ref_bit_depth_ = depth;
    ref_pts_ = pts;
}

void MacroblockAnalyzer::AccumulateBlockSize(model::MacroblockStats& stats, uint8_t w, uint8_t h) {
    // HEVC CTU/CU 大尺寸分区 (H.264 不产生)
    if (w == 64 && h == 64) {
        stats.count_64x64++;
    } else if (w == 32 && h == 32) {
        stats.count_32x32++;
    } else if (w == 32 && h == 16) {
        stats.count_32x16++;
    } else if (w == 16 && h == 32) {
        stats.count_16x32++;
    } else if (w == 32 && h == 8) {
        stats.count_32x8++;
    } else if (w == 8 && h == 32) {
        stats.count_8x32++;
    }
    // H.264 宏块尺寸 (HEVC 小尺寸 PU 同样命中)
    else if (w == 16 && h == 16) {
        stats.count_16x16++;
    } else if (w == 16 && h == 8) {
        stats.count_16x8++;
    } else if (w == 8 && h == 16) {
        stats.count_8x16++;
    } else if (w == 8 && h == 8) {
        stats.count_8x8++;
    } else if (w == 8 && h == 4) {
        stats.count_8x4++;
    } else if (w == 4 && h == 8) {
        stats.count_4x8++;
    } else if (w == 4 && h == 4) {
        stats.count_4x4++;
    } else {
        stats.count_other++;
    }
}

void MacroblockAnalyzer::AccumulateMagnitude(model::MacroblockStats& stats, double magnitude) {
    if (magnitude < 2.0) {
        stats.mag_0_2++;
    } else if (magnitude < 4.0) {
        stats.mag_2_4++;
    } else if (magnitude < 8.0) {
        stats.mag_4_8++;
    } else if (magnitude < 16.0) {
        stats.mag_8_16++;
    } else {
        stats.mag_16_plus++;
    }
}

} // namespace videoeye
