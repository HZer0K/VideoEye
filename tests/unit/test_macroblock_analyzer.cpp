#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "core/analysis/quality/MacroblockAnalyzer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_id.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/motion_vector.h>
#include <libavutil/pixfmt.h>
}

namespace {

void FreeFrame(AVFrame* frame) {
    av_frame_free(&frame);
}

class MacroblockAnalyzerTest : public testing::Test {
protected:
    void SetUp() override {
        frame_.reset(av_frame_alloc());
        ASSERT_NE(frame_, nullptr);
        frame_->width = 1920;
        frame_->height = 1080;
    }

    videoeye::model::MacroblockFrameAnalysis Analyze(int frame_type, int codec_id = AV_CODEC_ID_H264) {
        return analyzer_.AnalyzeFrame(frame_.get(), 0, 0, 0.0, frame_type, codec_id);
    }

    // 往当前 frame 挂一组运动矢量记录 (每条对应一个 AVMotionVector)
    void AttachMotionVectors(const std::vector<AVMotionVector>& records) {
        AVFrameSideData* side_data = av_frame_new_side_data(frame_.get(), AV_FRAME_DATA_MOTION_VECTORS,
                                                            static_cast<int>(records.size() * sizeof(AVMotionVector)));
        ASSERT_NE(side_data, nullptr);
        auto* dst = reinterpret_cast<AVMotionVector*>(side_data->data);
        for (std::size_t i = 0; i < records.size(); ++i) {
            dst[i] = records[i];
        }
    }

    videoeye::MacroblockAnalyzer analyzer_;
    std::unique_ptr<AVFrame, decltype(&FreeFrame)> frame_{nullptr, FreeFrame};
};

AVMotionVector MakeRecord(int dst_x, int dst_y, int w, int h, int motion_x, int motion_y, int motion_scale,
                          int source) {
    AVMotionVector mv{};
    mv.dst_x = dst_x;
    mv.dst_y = dst_y;
    mv.w = w;
    mv.h = h;
    mv.motion_x = motion_x;
    mv.motion_y = motion_y;
    mv.motion_scale = motion_scale;
    mv.source = source;
    return mv;
}

TEST_F(MacroblockAnalyzerTest, PredictedFrameWithoutMotionVectorsHasUnknownIntraCount) {
    const auto result = Analyze(AV_PICTURE_TYPE_P);
    EXPECT_EQ(result.frame_type, AV_PICTURE_TYPE_P);
    EXPECT_FALSE(result.has_motion_vectors);
    EXPECT_FALSE(result.stats.intra_count_available);
    EXPECT_EQ(result.stats.intra_count, 0);
}

TEST_F(MacroblockAnalyzerTest, BidirectionalFrameWithoutMotionVectorsHasUnknownIntraCount) {
    const auto result = Analyze(AV_PICTURE_TYPE_B);
    EXPECT_EQ(result.frame_type, AV_PICTURE_TYPE_B);
    EXPECT_FALSE(result.stats.intra_count_available);
    EXPECT_EQ(result.stats.intra_count, 0);
}

TEST_F(MacroblockAnalyzerTest, HevcIntraFrameCountsAreExplicitlyEstimated) {
    const auto result = Analyze(AV_PICTURE_TYPE_I, AV_CODEC_ID_HEVC);
    EXPECT_TRUE(result.stats.intra_count_available);
    EXPECT_TRUE(result.stats.block_counts_estimated);
    EXPECT_EQ(result.stats.intra_count, 510);
    EXPECT_EQ(result.stats.total_blocks, 510);
}

// AV1 / VP9 等编码的运动矢量语义与 H.264 / HEVC 不同，照 16x16 网格硬套会给出错误数字，
// 所以这类 I 帧不估帧内块数。注意此时 total_blocks 也停在 0：ComputeStats 对空 MV 列表
// 是 early-return，网格根本没铺过 —— 所以"总块数"同样不可用，这个 0 不是"0 个块"。
TEST_F(MacroblockAnalyzerTest, NonH264HevcIntraFrameDoesNotInventIntraCount) {
    const auto result = Analyze(AV_PICTURE_TYPE_I, AV_CODEC_ID_AV1);
    EXPECT_FALSE(result.stats.intra_count_available);
    EXPECT_EQ(result.stats.intra_count, 0);
    EXPECT_FALSE(result.stats.block_counts_estimated);
    EXPECT_EQ(result.stats.total_blocks, 0);
}

// P 帧的帧内块数不再"不可用"：H.264 按 16x16 网格，减掉被 inter 块覆盖的单元。
// 这里只有 1 个 16x16 块落在左上角，所以帧内 = 120*68 - 1。
TEST_F(MacroblockAnalyzerTest, H264PredictedFrameEstimatesIntraBlocksFromGridCoverage) {
    AttachMotionVectors({MakeRecord(0, 0, 16, 16, 8, 0, 4, -1)});
    const auto result = Analyze(AV_PICTURE_TYPE_P);
    ASSERT_EQ(result.motion_vectors.size(), 1u);
    EXPECT_TRUE(result.stats.block_counts_estimated);
    EXPECT_TRUE(result.stats.intra_count_available);
    EXPECT_EQ(result.stats.total_blocks, 120 * 68);
    EXPECT_EQ(result.stats.intra_count, 120 * 68 - 1);
    EXPECT_EQ(result.stats.distinct_block_count, 1);
}

// B 帧的同一块会同时给出前向与后向两条记录（dst / 块尺寸相同，只差 source）。
// 块大小分布、幅度分布、平均/最大幅度必须按去重块统计，否则整帧统计翻倍；
// 前向/后向仍按记录数计数，那是两次真实的参考。
TEST_F(MacroblockAnalyzerTest, BidirectionalFrameDeduplicatesForwardAndBackwardRecords) {
    AttachMotionVectors({
        MakeRecord(8, 8, 16, 16, 8, 0, 4, -1),  // 前向: 幅度 2px
        MakeRecord(8, 8, 16, 16, 24, 0, 4, 1),  // 后向: 幅度 6px, 同一块
        MakeRecord(40, 8, 16, 16, 0, 0, 4, -1), // 另一块: 幅度 0
    });
    const auto result = Analyze(AV_PICTURE_TYPE_B);
    const auto& s = result.stats;
    ASSERT_EQ(result.motion_vectors.size(), 3u);
    EXPECT_EQ(s.forward_count, 2);
    EXPECT_EQ(s.backward_count, 1);
    EXPECT_EQ(s.distinct_block_count, 2);

    // 两条记录合并成一块，块大小分布不重复计数
    EXPECT_EQ(s.count_16x16, 2);
    EXPECT_EQ(s.count_16x8 + s.count_8x16 + s.count_8x8 + s.count_8x4 + s.count_4x8 + s.count_4x4 + s.count_other, 0);

    // 同一块的前/后向记录取较大幅度：max(2, 6) = 6
    EXPECT_DOUBLE_EQ(s.max_motion_magnitude, 6.0);
    EXPECT_DOUBLE_EQ(s.avg_motion_magnitude, 3.0); // (6 + 0) / 2
    EXPECT_EQ(s.mag_0_2, 1);
    EXPECT_EQ(s.mag_4_8, 1);
    EXPECT_EQ(s.mag_2_4, 0);
    EXPECT_EQ(s.mag_8_16, 0);
    EXPECT_EQ(s.mag_16_plus, 0);

    // 两个块覆盖两个网格单元
    EXPECT_TRUE(s.intra_count_available);
    EXPECT_EQ(s.intra_count, 120 * 68 - 2);
}

// 一个 16x16 宏块内的多个 8x8 分区不能把网格覆盖扣两次：
// 两个 8x8 块的像素范围都落在 (0,0) 单元，覆盖数仍是 1。
TEST_F(MacroblockAnalyzerTest, SubPartitionsInsideOneGridCellCoverItOnce) {
    AttachMotionVectors({
        MakeRecord(4, 4, 8, 8, 4, 0, 4, -1),
        MakeRecord(12, 4, 8, 8, 4, 0, 4, -1),
    });
    const auto result = Analyze(AV_PICTURE_TYPE_P);
    const auto& s = result.stats;
    EXPECT_EQ(s.distinct_block_count, 2);
    EXPECT_EQ(s.count_8x8, 2);
    EXPECT_EQ(s.total_blocks, 120 * 68);
    EXPECT_TRUE(s.intra_count_available);
    EXPECT_EQ(s.intra_count, 120 * 68 - 1);
}

// FFmpeg 的 export_mvs 只在部分解码器实现。UI 需要据此区分「解码器不支持」
// 与「这一帧恰好没有运动矢量」，否则 HEVC/AV1/VP9 会看起来像分析失效。
TEST(MacroblockCodecTypeTests, ReportsWhichCodecsExportMotionVectors) {
    using namespace videoeye::CodecType;
    EXPECT_TRUE(SupportsMotionVectorExport(AV_CODEC_ID_H264));
    EXPECT_TRUE(SupportsMotionVectorExport(AV_CODEC_ID_MPEG2VIDEO));
    EXPECT_TRUE(SupportsMotionVectorExport(AV_CODEC_ID_MPEG4));
    EXPECT_TRUE(SupportsMotionVectorExport(AV_CODEC_ID_H263));
    // 实测内置 FFmpeg 8.x: 以下编码 P/B 帧的 MV side data 均为 0 条
    EXPECT_FALSE(SupportsMotionVectorExport(AV_CODEC_ID_HEVC));
    EXPECT_FALSE(SupportsMotionVectorExport(AV_CODEC_ID_VP9));
    EXPECT_FALSE(SupportsMotionVectorExport(AV_CODEC_ID_AV1));

    EXPECT_STREQ(DisplayName(AV_CODEC_ID_HEVC), "HEVC");
    EXPECT_STREQ(DisplayName(AV_CODEC_ID_AV1), "AV1");
    EXPECT_STREQ(DisplayName(videoeye::CodecType::kAv1), "AV1");
    EXPECT_STREQ(DisplayName(videoeye::CodecType::kAv1Ffmpeg6), "AV1");
    EXPECT_STREQ(DisplayName(9999), "");
}

// ---- 软件运动估计：解码器不导出运动矢量时的兜底 ----
//
// HEVC / VP9 / AV1 拿不到 AV_FRAME_DATA_MOTION_VECTORS，宏块页改由前后两帧的块匹配
// 给出估计矢量。下面既测估计器本身（合成平移能否还原），也测分析器的接线
// （该走估计的走、不该走的别乱走）。

// 低频（8x8 块双线性放大）纹理：块匹配的 SAD 曲面必须随位移连续变化，
// 纯白噪声的 SAD 除真实极小点外是一片高原，三步搜索无法从远处收敛过去 ——
// 那是测试纹理病态，不是估计器的缺陷。真实视频也基本是连续的。
void FillSmoothLuma(AVFrame* frame, unsigned seed) {
    const int w = frame->width;
    const int h = frame->height;
    const int gw = (w + 7) / 8 + 2;
    const int gh = (h + 7) / 8 + 2;
    std::vector<float> coarse(static_cast<std::size_t>(gw) * gh);
    for (auto& value : coarse) {
        seed = seed * 1103515245u + 12345u;
        value = static_cast<float>((seed >> 16) & 0xFF);
    }
    for (int y = 0; y < h; ++y) {
        auto* row = frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0];
        const float gy = static_cast<float>(y) / 8.0f;
        const int y0 = static_cast<int>(gy);
        const float fy = gy - static_cast<float>(y0);
        for (int x = 0; x < w; ++x) {
            const float gx = static_cast<float>(x) / 8.0f;
            const int x0 = static_cast<int>(gx);
            const float fx = gx - static_cast<float>(x0);
            const float a = coarse[static_cast<std::size_t>(y0) * gw + x0];
            const float b = coarse[static_cast<std::size_t>(y0) * gw + x0 + 1];
            const float c = coarse[static_cast<std::size_t>(y0 + 1) * gw + x0];
            const float d = coarse[static_cast<std::size_t>(y0 + 1) * gw + x0 + 1];
            const float top = a * (1.0f - fx) + b * fx;
            const float bottom = c * (1.0f - fx) + d * fx;
            const float value = top * (1.0f - fy) + bottom * fy;
            row[x] = static_cast<uint8_t>(std::clamp(value, 0.0f, 255.0f));
        }
    }
}

// cur(x, y) = ref(x + dx, y + dy)：整帧平移 (dx, dy)，越界部分复制边缘。
void FillShiftedLuma(AVFrame* cur, const AVFrame* ref, int dx, int dy) {
    for (int y = 0; y < cur->height; ++y) {
        auto* row = cur->data[0] + static_cast<std::ptrdiff_t>(y) * cur->linesize[0];
        for (int x = 0; x < cur->width; ++x) {
            const int sx = std::clamp(x + dx, 0, ref->width - 1);
            const int sy = std::clamp(y + dy, 0, ref->height - 1);
            row[x] = ref->data[0][static_cast<std::ptrdiff_t>(sy) * ref->linesize[0] + sx];
        }
    }
}

// av_frame_free 收的是 AVFrame**，unique_ptr 默认按值传指针，需要包一层。
struct FrameDeleter {
    void operator()(AVFrame* frame) const {
        av_frame_free(&frame);
    }
};

std::unique_ptr<AVFrame, FrameDeleter> MakeLumaFrame(int width, int height) {
    AVFrame* frame = av_frame_alloc();
    if (!frame)
        return {nullptr, FrameDeleter{}};
    frame->format = AV_PIX_FMT_YUV420P;
    frame->width = width;
    frame->height = height;
    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        return {nullptr, FrameDeleter{}};
    }
    return {frame, FrameDeleter{}};
}

TEST(MotionEstimatorTests, RecoversUniformTranslation) {
    constexpr int kSize = 96;
    constexpr int kShiftX = 3;
    constexpr int kShiftY = -2;

    auto ref_frame = MakeLumaFrame(kSize, kSize);
    auto cur_frame = MakeLumaFrame(kSize, kSize);
    ASSERT_TRUE(ref_frame != nullptr);
    ASSERT_TRUE(cur_frame != nullptr);
    FillSmoothLuma(ref_frame.get(), 7u);
    FillShiftedLuma(cur_frame.get(), ref_frame.get(), kShiftX, kShiftY);

    videoeye::MotionEstimator estimator;
    videoeye::MotionEstimator::Plane cur_plane{cur_frame->data[0], cur_frame->linesize[0], kSize, kSize, 8};
    videoeye::MotionEstimator::Plane ref_plane{ref_frame->data[0], ref_frame->linesize[0], kSize, kSize, 8};
    const auto blocks = estimator.Estimate(cur_plane, ref_plane);
    ASSERT_FALSE(blocks.empty());

    // 只统计"安全区"里的块：边界块的参考窗口被 clamp 截断，本来就不该期望还原位移。
    int checked = 0;
    int matched = 0;
    for (const auto& block : blocks) {
        if (block.block_x < 24 || block.block_x > kSize - 24 || block.block_y < 24 || block.block_y > kSize - 24)
            continue;
        ++checked;
        if (block.motion_x == kShiftX * 4 && block.motion_y == kShiftY * 4)
            ++matched;
    }
    EXPECT_GT(checked, 0);
    EXPECT_GE(matched, checked * 9 / 10) << "matched=" << matched << " checked=" << checked;
}

TEST(MotionEstimatorTests, GivesUpOnUnrelatedFrames) {
    constexpr int kSize = 64;
    std::vector<uint8_t> a(static_cast<std::size_t>(kSize) * kSize);
    std::vector<uint8_t> b(a.size());
    unsigned seed = 11;
    for (auto& sample : a) {
        seed = seed * 1103515245u + 12345u;
        sample = static_cast<uint8_t>((seed >> 16) & 0xFF);
    }
    for (auto& sample : b) {
        seed = seed * 1103515245u + 12345u;
        sample = static_cast<uint8_t>((seed >> 16) & 0xFF);
    }

    videoeye::MotionEstimator estimator;
    videoeye::MotionEstimator::Plane a_plane{a.data(), kSize, kSize, kSize, 8};
    videoeye::MotionEstimator::Plane b_plane{b.data(), kSize, kSize, kSize, 8};
    const auto blocks = estimator.Estimate(a_plane, b_plane);
    const int grid_total = (kSize / 16) * (kSize / 16);
    // 两帧毫无关系时不该输出"完美匹配"的假矢量；允许个别块误判，但不能铺满全帧。
    EXPECT_LT(static_cast<int>(blocks.size()), grid_total / 2);
}

TEST(MacroblockSoftwareEstimationTests, HevcPredictedFrameFallsBackToBlockMatching) {
    auto ref_frame = MakeLumaFrame(64, 64);
    auto cur_frame = MakeLumaFrame(64, 64);
    ASSERT_TRUE(ref_frame != nullptr);
    ASSERT_TRUE(cur_frame != nullptr);
    FillSmoothLuma(ref_frame.get(), 3u);
    FillShiftedLuma(cur_frame.get(), ref_frame.get(), 3, -2);

    videoeye::MacroblockAnalyzer analyzer;

    // I 帧没有参考，估计不该介入：它是参考帧的提供者。
    const auto intra = analyzer.AnalyzeFrame(ref_frame.get(), 0, 0, 0.0, AV_PICTURE_TYPE_I, AV_CODEC_ID_HEVC);
    EXPECT_EQ(intra.motion_source, videoeye::model::MotionVectorSource::None);

    const auto inter = analyzer.AnalyzeFrame(cur_frame.get(), 1, 0, 0.04, AV_PICTURE_TYPE_P, AV_CODEC_ID_HEVC);
    EXPECT_EQ(inter.motion_source, videoeye::model::MotionVectorSource::Estimated);
    EXPECT_TRUE(inter.has_motion_vectors);
    EXPECT_EQ(inter.stats.estimated_block_size, 16);
    // 真实 CU 划分与帧内块数无法从像素还原，估计路径必须保持"不可用"。
    EXPECT_FALSE(inter.stats.intra_count_available);
    EXPECT_EQ(inter.stats.intra_count, 0);
    EXPECT_EQ(inter.stats.total_blocks, (64 / 16) * (64 / 16));
    EXPECT_GT(inter.stats.distinct_block_count, 0);
    EXPECT_EQ(inter.stats.backward_count, 0); // 只有前向参考

    bool found_shift = false;
    for (const auto& mv : inter.motion_vectors) {
        if (mv.motion_x == 3 * 4 && mv.motion_y == -2 * 4) {
            found_shift = true;
            break;
        }
    }
    EXPECT_TRUE(found_shift);
}

// ---- 真实文件端到端（可选）----
//
// 合成帧证明不了「解码器实际吐出的 AVFrame 能不能按 Y 平面读」：位深、linesize 对齐、
// 帧重排顺序都只有真实解码器能覆盖。设置 VIDEOEYE_MV_PROBE_DIR 指向含测试视频的
// 目录才跑（生成命令见视频路径旁的说明），CI 不设直接跳过。

namespace {

std::string ProbeSamplePath(const char* file_name) {
    const char* dir = std::getenv("VIDEOEYE_MV_PROBE_DIR");
    if (!dir || !*dir)
        return std::string();
    std::string path(dir);
    if (!path.empty() && path.back() != '/' && path.back() != '\\')
        path.push_back('/');
    path += file_name;
    return path;
}

struct ProbeResult {
    bool opened = false;
    int matched_frames = 0; // 来源符合预期的帧数
    int total_frames = 0;
};

// 解码前 40 帧交给宏块分析器，统计 motion_source == expected 的帧数。
ProbeResult ProbeMotionSource(const std::string& path, videoeye::model::MotionVectorSource expected) {
    ProbeResult result;
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0)
        return result;

    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    do {
        if (avformat_find_stream_info(format, nullptr) < 0)
            break;
        const int index = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (index < 0)
            break;
        AVStream* stream = format->streams[index];
        const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder)
            break;
        codec = avcodec_alloc_context3(decoder);
        if (!codec || avcodec_parameters_to_context(codec, stream->codecpar) < 0)
            break;
        // 与 VideoDecoder 同样打开 MVS 导出，否则 H.264 对照路径拿不到码流矢量。
        codec->export_side_data |= AV_CODEC_EXPORT_DATA_MVS;
        if (avcodec_open2(codec, decoder, nullptr) < 0)
            break;

        result.opened = true;
        videoeye::MacroblockAnalyzer analyzer;
        while (av_read_frame(format, packet) >= 0 && result.total_frames < 40) {
            if (packet->stream_index != index) {
                av_packet_unref(packet);
                continue;
            }
            if (avcodec_send_packet(codec, packet) == 0) {
                while (avcodec_receive_frame(codec, frame) == 0) {
                    const auto analysis = analyzer.AnalyzeFrame(frame, result.total_frames, frame->pts, 0.0,
                                                                frame->pict_type, stream->codecpar->codec_id);
                    ++result.total_frames;
                    if (analysis.motion_source == expected)
                        ++result.matched_frames;
                    av_frame_unref(frame);
                    if (result.total_frames >= 40)
                        break;
                }
            }
            av_packet_unref(packet);
        }
    } while (false);

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    return result;
}

} // namespace

TEST(MacroblockSoftwareEstimationRealFileTests, HevcFileYieldsEstimatedVectors) {
    const std::string path = ProbeSamplePath("hevc.mp4");
    if (path.empty())
        GTEST_SKIP() << "set VIDEOEYE_MV_PROBE_DIR to a folder containing hevc.mp4";
    const auto result = ProbeMotionSource(path, videoeye::model::MotionVectorSource::Estimated);
    ASSERT_TRUE(result.opened) << path;
    EXPECT_GT(result.total_frames, 0);
    EXPECT_GT(result.matched_frames, 0) << "HEVC 的 P/B 帧没有拿到软件估计矢量";
}

TEST(MacroblockSoftwareEstimationRealFileTests, H264FileStillUsesBitstreamVectors) {
    const std::string path = ProbeSamplePath("h264.mp4");
    if (path.empty())
        GTEST_SKIP() << "set VIDEOEYE_MV_PROBE_DIR to a folder containing h264.mp4";
    const auto result = ProbeMotionSource(path, videoeye::model::MotionVectorSource::Bitstream);
    ASSERT_TRUE(result.opened) << path;
    EXPECT_GT(result.total_frames, 0);
    // H.264 必须继续走码流矢量：一旦被软件估计顶替，两条路径的统计口径就混了。
    EXPECT_GT(result.matched_frames, 0);
}

TEST(MacroblockSoftwareEstimationTests, CodecsThatExportMotionVectorsAreNotEstimated) {
    auto ref_frame = MakeLumaFrame(64, 64);
    auto cur_frame = MakeLumaFrame(64, 64);
    ASSERT_TRUE(ref_frame != nullptr);
    ASSERT_TRUE(cur_frame != nullptr);
    FillSmoothLuma(ref_frame.get(), 5u);
    FillShiftedLuma(cur_frame.get(), ref_frame.get(), 2, 2);

    videoeye::MacroblockAnalyzer analyzer;
    analyzer.AnalyzeFrame(ref_frame.get(), 0, 0, 0.0, AV_PICTURE_TYPE_I, AV_CODEC_ID_H264);
    // H.264 的解码器本就导出运动矢量；本帧没有记录时是"没有"，不能拿像素估计顶替，
    // 否则同一编码会出现两套互不可比的统计口径。
    const auto inter = analyzer.AnalyzeFrame(cur_frame.get(), 1, 0, 0.04, AV_PICTURE_TYPE_P, AV_CODEC_ID_H264);
    EXPECT_EQ(inter.motion_source, videoeye::model::MotionVectorSource::None);
    EXPECT_FALSE(inter.has_motion_vectors);
}

} // namespace
