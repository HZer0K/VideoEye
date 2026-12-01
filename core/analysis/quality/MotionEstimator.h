#pragma once

// 软件运动估计器 —— 给「解码器不导出运动矢量」的编码兜底
//
// 背景（实测 FFmpeg 6.1 / 8.x）:
//   AV_FRAME_DATA_MOTION_VECTORS 只有 mpegvideo 系（MPEG-1/2/4、H.263、FLV1、
//   MSMPEG4）与 H.264 的解码器会写；HEVC / VP9 / AV1 的 P/B 帧同样是 0 条。
//   这不是分析失败，是解码器没有实现 export_mvs。宏块页此前只能对这些编码显示
//   「解码器不导出运动矢量」，等于整页不可用。
//
// 这里用纯像素域的块匹配补上「运动矢量场」这一半能力:
//   * 固定网格（默认 16x16）铺满整帧，对每块在参考帧里做三步搜索（TSS），
//     取 SAD 最小的位移作为该块的运动矢量；
//   * 匹配失败（块内平均绝对差超阈值）的块不输出 —— 那多半是真帧内块或遮挡，
//     硬给一个矢量等于编数据；
//   * 输出坐标系与 AVMotionVector 对齐（block_x/y = 块中心，motion 为 1/4 像素），
//     上层统计、可视化、导出可以原样复用，不必分叉。
//
// 口径边界（必须由调用方在界面上说清，别让用户以为是码流里的真实块划分）:
//   * 块划分是**固定网格**，不是码流里的 CU/PU 划分 —— 块大小分布因此只有一个桶有意义；
//   * 只能做前向估计（手里只有上一参考帧），B 帧的后向参考拿不到；
//   * 无法判定真实帧内块数，所以估计路径不填 intra_count。
//
// 纯 C++（<cstdint> + <vector>），不依赖 FFmpeg，方便单测直接构造合成帧。

#include <cstdint>
#include <vector>

namespace videoeye {

// 一个估计出来的运动块，字段语义与 model::MotionVectorInfo / AVMotionVector 一致。
struct EstimatedMotionBlock {
    int block_x = 0;      // 块中心 X（像素）
    int block_y = 0;      // 块中心 Y（像素）
    int block_w = 0;      // 块宽（像素）
    int block_h = 0;      // 块高（像素）
    int motion_x = 0;     // 运动矢量 X（1/motion_scale 像素）
    int motion_y = 0;     // 运动矢量 Y（1/motion_scale 像素）
    int motion_scale = 4; // 精度分母：固定 4（1/4 像素），与 H.264 惯例一致
};

class MotionEstimator {
public:
    // 一个亮度平面。data 指向 (0,0) 样本，stride 是一行占的**字节数**（含对齐填充）。
    struct Plane {
        const uint8_t* data = nullptr;
        int stride = 0;
        int width = 0;
        int height = 0;
        int bit_depth = 8; // 8 / 10 / 12；>8 时按小端 uint16 读，stride 仍是字节数
    };

    struct Config {
        int block_size = 16;    // 固定网格边长
        int search_radius = 16; // 搜索半径（像素），三步搜索的实际可达范围
        // 匹配失败阈值：块内每采样点平均绝对差（8bit 口径）超过它就不输出该块。
        // 10/12bit 会按 (1 << (bit_depth - 8)) 自动放大。
        double max_mean_abs_diff = 20.0;
    };

    MotionEstimator();

    void SetConfig(const Config& config);
    const Config& GetConfig() const {
        return config_;
    }

    // cur 与 ref 必须同尺寸、同位深。ref 为参考帧（时间上的前一锚帧）。
    // 返回按网格铺开的估计块；匹配失败的块不出现。
    std::vector<EstimatedMotionBlock> Estimate(const Plane& cur, const Plane& ref) const;

private:
    Config config_;
};

} // namespace videoeye
