// 视觉缺陷检测（黑场 / 冻结 / 马赛克 / 模糊 / 闪烁 / 曝光 / 色偏 / 梳齿 / 黑边）
//
// 说明: VisualDefectAnalyzer 刻意不依赖 FFmpeg —— 它只吃 model::FrameSample 里的
// 降采样像素（AVFrame -> FrameSample 的缩放在 QualityAnalyzer::BuildSample）。
// 所以这里的用例全部用合成图，不需要任何真实媒体文件，跑起来是毫秒级。

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <thread>
#include <utility>
#include <vector>

#include "core/analysis/quality/VisualDefectAnalyzer.h"

namespace {

using videoeye::VisualDefectAnalyzer;
using videoeye::VisualDefectOptions;
using videoeye::VisualSamplingPreset;
using videoeye::model::FrameQualityMetric;
using videoeye::model::FrameSample;
using videoeye::model::VisualDefectSeverity;
using videoeye::model::VisualDefectType;

constexpr int kW = 64;
constexpr int kH = 36;
constexpr int kRW = 32;
constexpr int kRH = 18;

FrameSample MakeSample(int index, double ts, const std::vector<uint8_t>& gray,
                       const std::vector<uint8_t>* rgb = nullptr, bool audio_silent = false) {
    FrameSample s;
    s.frame_index = index;
    s.timestamp_seconds = ts;
    s.width = kW;
    s.height = kH;
    s.gray = gray;
    if (rgb) {
        s.rgb_width = kRW;
        s.rgb_height = kRH;
        s.rgb = *rgb;
    }
    s.audio_silent = audio_silent;
    return s;
}

std::vector<uint8_t> Solid(uint8_t v) {
    return std::vector<uint8_t>(static_cast<size_t>(kW) * kH, v);
}

// 高频棋盘 + 条纹噪声，模拟有细节的画面
std::vector<uint8_t> Sharp(int phase = 0) {
    std::vector<uint8_t> g(static_cast<size_t>(kW) * kH);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            const int checker = ((x / 2 + y / 2 + phase) % 2) ? 210 : 40;
            const int noise = ((x * 7 + y * 13 + phase * 3) % 17) * 3;
            int v = checker + noise - 24;
            if (v < 0)
                v = 0;
            if (v > 255)
                v = 255;
            g[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(v);
        }
    }
    return g;
}

std::vector<uint8_t> Blur(const std::vector<uint8_t>& src, int radius, int iterations) {
    std::vector<uint8_t> cur = src;
    for (int it = 0; it < iterations; ++it) {
        std::vector<uint8_t> dst(cur.size());
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                long sum = 0;
                int count = 0;
                for (int dy = -radius; dy <= radius; ++dy) {
                    for (int dx = -radius; dx <= radius; ++dx) {
                        const int yy = y + dy;
                        const int xx = x + dx;
                        if (yy < 0 || yy >= kH || xx < 0 || xx >= kW)
                            continue;
                        sum += cur[static_cast<size_t>(yy) * kW + xx];
                        ++count;
                    }
                }
                dst[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(sum / count);
            }
        }
        cur = dst;
    }
    return cur;
}

// 偶数行 = 图案，奇数行 = 同一图案平移（模拟隔行两场的时间差 -> 梳齿）
std::vector<uint8_t> Combing(bool combed, int shift = 2) {
    std::vector<uint8_t> g(static_cast<size_t>(kW) * kH);
    for (int y = 0; y < kH; ++y) {
        const int s = (combed && (y % 2 == 1)) ? shift : 0;
        for (int x = 0; x < kW; ++x) {
            const int v = (((x + s) / 4) % 2) ? 200 : 60;
            g[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(v);
        }
    }
    return g;
}

std::vector<uint8_t> Blocks(bool blocky) {
    std::vector<uint8_t> g(static_cast<size_t>(kW) * kH);
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (blocky) {
                const int v = 30 + (((x / 8) * 37 + (y / 8) * 91) % 200);
                g[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(v);
            } else {
                const int v = 128 + ((x * 3 + y * 2) % 40) - 20;
                g[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(v);
            }
        }
    }
    return g;
}

// 上下各 bar_rows 行纯黑，中间是画面
std::vector<uint8_t> Letterbox(int bar_rows) {
    std::vector<uint8_t> g(static_cast<size_t>(kW) * kH, 0);
    for (int y = bar_rows; y < kH - bar_rows; ++y) {
        for (int x = 0; x < kW; ++x) {
            const int v = 90 + ((x * 5 + y * 3) % 80);
            g[static_cast<size_t>(y) * kW + x] = static_cast<uint8_t>(v);
        }
    }
    return g;
}

std::vector<uint8_t> Rgb(uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> out(static_cast<size_t>(kRW) * kRH * 3);
    for (size_t i = 0; i < static_cast<size_t>(kRW) * kRH; ++i) {
        out[i * 3 + 0] = r;
        out[i * 3 + 1] = g;
        out[i * 3 + 2] = b;
    }
    return out;
}

// 按固定帧率喂一串帧
void FeedSequence(VisualDefectAnalyzer& analyzer, double fps,
                  const std::vector<std::pair<double, std::vector<uint8_t>>>& frames, bool audio_silent = false) {
    int index = 0;
    for (const auto& f : frames) {
        analyzer.Feed(MakeSample(index++, f.first, f.second, nullptr, audio_silent));
    }
    (void)fps;
}

int CountType(const std::vector<videoeye::model::VisualDefect>& defects, VisualDefectType type) {
    int count = 0;
    for (const auto& d : defects) {
        if (d.type == type)
            ++count;
    }
    return count;
}

} // namespace

// ---------- 单帧指标 ----------

TEST(VisualDefectMetrics, InvalidSampleProducesInvalidMetric) {
    VisualDefectOptions opt;
    FrameSample empty; // 宽高为 0
    const auto m = VisualDefectAnalyzer::ComputeFrameMetrics(empty, nullptr, 0.0, opt);
    EXPECT_FALSE(m.valid);
    EXPECT_FALSE(m.error_message.empty());
}

TEST(VisualDefectMetrics, LumaAndBlackRatio) {
    VisualDefectOptions opt;
    const auto black = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, Solid(0)), nullptr, 0.0, opt);
    const auto white = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, Solid(250)), nullptr, 0.0, opt);
    EXPECT_TRUE(black.valid);
    EXPECT_NEAR(black.luma_mean, 0.0, 1e-9);
    EXPECT_NEAR(black.black_ratio, 1.0, 1e-9);
    EXPECT_NEAR(white.clip_high_ratio, 1.0, 1e-9);
    EXPECT_NEAR(white.highlight_ratio, 1.0, 1e-9);
}

TEST(VisualDefectMetrics, BlurredFrameHasLowerSharpnessThanSharpFrame) {
    VisualDefectOptions opt;
    const auto sharp = Sharp(3);
    const auto blurred = Blur(sharp, 2, 3);
    const auto m_sharp = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, sharp), nullptr, 0.0, opt);
    const auto m_blur = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, blurred), nullptr, 0.0, opt);
    EXPECT_LT(m_blur.blur_score, m_sharp.blur_score);
    // 验收口径: 模糊样本必须低于默认阈值，清晰样本必须高于它
    EXPECT_LT(m_blur.blur_score, opt.blur_threshold);
    EXPECT_GT(m_sharp.blur_score, opt.blur_threshold);
}

TEST(VisualDefectMetrics, FrameDiffDetectsIdenticalFrames) {
    VisualDefectOptions opt;
    const auto a = Sharp(1);
    const auto b = Sharp(2);
    const auto prev = MakeSample(0, 0.0, a);
    const auto first = VisualDefectAnalyzer::ComputeFrameMetrics(prev, nullptr, 0.0, opt);
    const auto same = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, a), &prev, first.luma_mean, opt);
    const auto diff = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(2, 1.0, b), &prev, first.luma_mean, opt);
    // 首帧没有上一帧可比，frame_diff 应为 NaN 而不是 0
    EXPECT_TRUE(std::isnan(first.frame_diff));
    EXPECT_NEAR(same.frame_diff, 0.0, 1e-12);
    EXPECT_GT(diff.frame_diff, opt.freeze_diff);
}

TEST(VisualDefectMetrics, CombingScoreSeparatesInterlacedAndProgressive) {
    VisualDefectOptions opt;
    const auto combed = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, Combing(true)), nullptr, 0.0, opt);
    const auto progressive =
        VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, Combing(false)), nullptr, 0.0, opt);
    EXPECT_GT(combed.combing_score, opt.combing_score);
    EXPECT_LT(progressive.combing_score, opt.combing_score);
}

TEST(VisualDefectMetrics, BlockinessScoreSeparatesMosaicAndNatural) {
    VisualDefectOptions opt;
    const auto mosaic = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, Blocks(true)), nullptr, 0.0, opt);
    const auto natural =
        VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, Blocks(false)), nullptr, 0.0, opt);
    EXPECT_GT(mosaic.blockiness_score, opt.blockiness_score);
    EXPECT_LT(natural.blockiness_score, opt.blockiness_score);
}

// 指标统计要排除黑边: letterbox 素材的亮度均值按有效画面算，不能被上下
// 纯黑条稀释 —— 否则闪烁/曝光判定在带黑边素材上会系统性地偏一个量级。
TEST(VisualDefectMetrics, MetricsExcludeLetterboxBars) {
    VisualDefectOptions opt;
    std::vector<uint8_t> gray(static_cast<size_t>(kW) * kH, 200);
    const int bar = 8;
    for (int y = 0; y < bar; ++y) {
        std::fill(gray.begin() + static_cast<std::ptrdiff_t>(y) * kW,
                  gray.begin() + static_cast<std::ptrdiff_t>(y + 1) * kW, 0);
        std::fill(gray.begin() + static_cast<std::ptrdiff_t>(kH - 1 - y) * kW,
                  gray.begin() + static_cast<std::ptrdiff_t>(kH - y) * kW, 0);
    }
    const auto m = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, gray), nullptr, 0.0, opt);
    ASSERT_TRUE(m.valid);
    ASSERT_TRUE(m.active_area.valid);
    EXPECT_TRUE(m.active_area.letterbox);
    // 整帧均值是 200*20/36 ≈ 111，排除黑边后应接近 200
    EXPECT_NEAR(m.luma_mean, 200.0, 1.0);
    EXPECT_NEAR(m.black_ratio, 0.0, 0.01);
}

TEST(VisualDefectMetrics, ColorCastNeedsRgbSample) {
    VisualDefectOptions opt;
    const auto gray = Solid(128);
    const auto neutral = Rgb(128, 128, 128);
    const auto reddish = Rgb(210, 100, 100);
    const auto no_rgb = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(0, 0.0, gray), nullptr, 0.0, opt);
    const auto ok = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(1, 0.5, gray, &neutral), nullptr, 0.0, opt);
    const auto cast = VisualDefectAnalyzer::ComputeFrameMetrics(MakeSample(2, 1.0, gray, &reddish), nullptr, 0.0, opt);
    EXPECT_TRUE(std::isnan(no_rgb.color_cast_score)); // 没采集 RGB 就不该瞎猜
    EXPECT_LT(ok.color_cast_score, opt.color_cast_score);
    EXPECT_GT(cast.color_cast_score, opt.color_cast_score);
    EXPECT_GT(cast.color_cast_rb, 0.0); // 偏红
}

// ---------- 缺陷段落（验收用例）----------

TEST(VisualDefectAnalyzer, AllBlackClipMustBeDetected) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    const auto black = Solid(0);
    const auto content = Sharp(0);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 1.0; t += 0.25)
        frames.emplace_back(t, content);
    for (double t = 1.0; t < 4.0; t += 0.25)
        frames.emplace_back(t, black);
    for (double t = 4.0; t < 5.0; t += 0.25)
        frames.emplace_back(t, content);
    FeedSequence(a, 4.0, frames);
    a.Flush(5.0);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::BlackFrame), 1);
    const auto& d = a.defects().front();
    EXPECT_GE(d.start_seconds, 0.75);
    EXPECT_LE(d.start_seconds, 1.25);
    EXPECT_GE(d.DurationSeconds(), 2.5);
    EXPECT_NEAR(d.score, 1.0, 1e-6); // 黑像素占比
}

TEST(VisualDefectAnalyzer, FiveSecondFreezeMustBeDetected) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    const auto frozen = Sharp(99);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 1.0; t += 0.25)
        frames.emplace_back(t, Sharp(static_cast<int>(t * 4)));
    for (double t = 1.0; t < 6.0; t += 0.25)
        frames.emplace_back(t, frozen);
    for (double t = 6.0; t < 7.0; t += 0.25)
        frames.emplace_back(t, Sharp(static_cast<int>(t * 4)));
    FeedSequence(a, 4.0, frames); // 音频非静音
    a.Flush(7.0);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::FreezeFrame), 1);
    const auto& d = a.defects().front();
    EXPECT_GE(d.DurationSeconds(), 4.0);
    EXPECT_EQ(d.severity, VisualDefectSeverity::Error); // 冻结 3s 以上升级为错误
}

TEST(VisualDefectAnalyzer, StillFrameWithSilentAudioIsNotFreeze) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    const auto frozen = Sharp(99);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 1.0; t += 0.25)
        frames.emplace_back(t, Sharp(0));
    for (double t = 1.0; t < 6.0; t += 0.25)
        frames.emplace_back(t, frozen);
    FeedSequence(a, 4.0, frames, /*audio_silent=*/true);
    a.Flush(6.0);

    EXPECT_EQ(CountType(a.defects(), VisualDefectType::FreezeFrame), 0);
}

TEST(VisualDefectAnalyzer, BlurSegmentIsReportedForBlurredClip) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    // 3 次 3x3 均值模糊: 视觉上已经糊得没法看，但仍保留一点大尺度结构
    // （完全抹平的极端模糊会被"画面有没有内容"这道闸拦掉，那是黑场/纯色该报的）
    const auto blurred = Blur(Sharp(5), 1, 3);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 3.0; t += 0.25)
        frames.emplace_back(t, blurred);
    FeedSequence(a, 4.0, frames);
    a.Flush(3.0);

    EXPECT_GE(CountType(a.defects(), VisualDefectType::Blur), 1);
}

// 模糊/曝光/色偏/块效应这类无参考判定必须标成"待复核"。
// 依据：2026-12-02 用 150 个合法样本实测，模糊命中 53/90、色偏 23/90、欠曝 19/90；
// 直接计入扣分会让 94% 的合法素材变成"警告/不通过"。
TEST(VisualDefectAnalyzer, HeuristicDefectsAreReviewOnlyByDefault) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    const auto blurred = Blur(Sharp(5), 1, 3);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 3.0; t += 0.25)
        frames.emplace_back(t, blurred);
    FeedSequence(a, 4.0, frames);
    a.Flush(3.0);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::Blur), 1);
    // 按类型取，不假设顺序：同一串帧还可能顺带产出别的缺陷（曝光/闪烁）。
    const auto blur_of =
        [](const std::vector<videoeye::model::VisualDefect>& defects) -> const videoeye::model::VisualDefect& {
        for (const auto& d : defects) {
            if (d.type == VisualDefectType::Blur)
                return d;
        }
        return defects.front();
    };
    EXPECT_TRUE(blur_of(a.defects()).review_only) << "模糊属启发式判定，默认只能待复核";

    // 标定过阈值之后可以显式确认：此时同一段模糊按原严重度进入扣分。
    VisualDefectOptions confirmed = opt;
    confirmed.confirm_heuristic_defects = true;
    VisualDefectAnalyzer b;
    b.Reset(confirmed);
    FeedSequence(b, 4.0, frames);
    b.Flush(3.0);
    ASSERT_EQ(CountType(b.defects(), VisualDefectType::Blur), 1);
    EXPECT_FALSE(blur_of(b.defects()).review_only) << "confirm_heuristic_defects=true 时应按硬判定处理";
}

TEST(VisualDefectAnalyzer, FlatFrameIsNotReportedAsBlur) {
    // 纯色帧的拉普拉斯方差天然是 0，那是"没细节"不是"糊了"，应该只报过曝
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 2.0; t += 0.25)
        frames.emplace_back(t, Solid(253));
    FeedSequence(a, 4.0, frames);
    a.Flush(2.0);

    EXPECT_EQ(CountType(a.defects(), VisualDefectType::Blur), 0);
    EXPECT_EQ(CountType(a.defects(), VisualDefectType::OverExposure), 1);
}

TEST(VisualDefectAnalyzer, NearBlackFrameIsBlackNotUnderExposure) {
    // 15/255 已经是黑场了，不该同时报一条"欠曝"（同一件事不重复计数）
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 2.0; t += 0.25)
        frames.emplace_back(t, Solid(15));
    FeedSequence(a, 4.0, frames);
    a.Flush(2.0);

    EXPECT_EQ(CountType(a.defects(), VisualDefectType::BlackFrame), 1);
    EXPECT_EQ(CountType(a.defects(), VisualDefectType::UnderExposure), 0);
}

TEST(VisualDefectAnalyzer, FlickerIsDetectedOnAlternatingLuma) {
    VisualDefectOptions opt;
    opt.sample_fps = 10.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    const auto bright = Solid(230);
    const auto dark = Solid(30);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (int i = 0; i < 20; ++i)
        frames.emplace_back(i * 0.1, (i % 2 == 0) ? bright : dark);
    FeedSequence(a, 10.0, frames);
    a.Flush(2.0);

    EXPECT_GE(CountType(a.defects(), VisualDefectType::Flicker), 1);
}

TEST(VisualDefectAnalyzer, LetterboxReportsActivePictureArea) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    // 36 行里上下各 8 行黑边（合计 44%），中间 20 行是画面
    const auto lb = Letterbox(8);
    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 3.0; t += 0.25)
        frames.emplace_back(t, lb);
    FeedSequence(a, 4.0, frames);
    a.Flush(3.0);

    const auto area = a.EffectiveArea();
    ASSERT_TRUE(area.valid);
    EXPECT_EQ(area.x, 0);
    EXPECT_EQ(area.y, 8);
    EXPECT_EQ(area.width, kW);
    EXPECT_EQ(area.height, kH - 16);
    EXPECT_LT(area.active_ratio, 1.0);
    EXPECT_TRUE(area.letterbox);
    EXPECT_FALSE(area.pillarbox);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::Letterbox), 1);
    for (const auto& d : a.defects()) {
        if (d.type != VisualDefectType::Letterbox)
            continue;
        EXPECT_EQ(d.severity, VisualDefectSeverity::Info); // 有黑边不是错，只是要告诉用户有效区在哪
        EXPECT_GT(d.score, opt.border_bar_ratio);
        EXPECT_FALSE(d.evidence.valid()); // 没采集 RGB 就没有证据图
    }
}

TEST(VisualDefectAnalyzer, NoBarsOnFullFrameContent) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 2.0; t += 0.25)
        frames.emplace_back(t, Sharp(static_cast<int>(t * 4)));
    FeedSequence(a, 4.0, frames);
    a.Flush(2.0);

    const auto area = a.EffectiveArea();
    ASSERT_TRUE(area.valid);
    EXPECT_EQ(area.y, 0);
    EXPECT_EQ(area.height, kH);
    EXPECT_FALSE(area.letterbox);
    EXPECT_EQ(CountType(a.defects(), VisualDefectType::Letterbox), 0);
}

TEST(VisualDefectAnalyzer, UnderAndOverExposure) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;

    VisualDefectAnalyzer dark_a;
    dark_a.Reset(opt);
    std::vector<std::pair<double, std::vector<uint8_t>>> dark_frames;
    // 30/255: 够暗（暗部占比 100%）但还没到黑场（黑像素阈值 24）
    for (double t = 0.0; t < 2.0; t += 0.25)
        dark_frames.emplace_back(t, Solid(30));
    FeedSequence(dark_a, 4.0, dark_frames);
    dark_a.Flush(2.0);
    EXPECT_GE(CountType(dark_a.defects(), VisualDefectType::UnderExposure), 1);

    VisualDefectAnalyzer bright_a;
    bright_a.Reset(opt);
    std::vector<std::pair<double, std::vector<uint8_t>>> bright_frames;
    for (double t = 0.0; t < 2.0; t += 0.25)
        bright_frames.emplace_back(t, Solid(253));
    FeedSequence(bright_a, 4.0, bright_frames);
    bright_a.Flush(2.0);
    EXPECT_GE(CountType(bright_a.defects(), VisualDefectType::OverExposure), 1);
}

TEST(VisualDefectAnalyzer, ShortSegmentsBelowMinDurationAreDropped) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    opt.black_min_seconds = 2.0; // 故意抬高门槛
    VisualDefectAnalyzer a;
    a.Reset(opt);

    std::vector<std::pair<double, std::vector<uint8_t>>> frames;
    for (double t = 0.0; t < 0.5; t += 0.25)
        frames.emplace_back(t, Solid(0));
    for (double t = 0.5; t < 2.0; t += 0.25)
        frames.emplace_back(t, Sharp(1));
    FeedSequence(a, 4.0, frames);
    a.Flush(2.0);

    EXPECT_EQ(CountType(a.defects(), VisualDefectType::BlackFrame), 0);
}

// ---------- 采样档位与异步队列 ----------

TEST(VisualDefectOptions, PresetMapsToSampleRateAndWidth) {
    VisualDefectOptions fast;
    fast.preset = VisualSamplingPreset::Fast;
    VisualDefectOptions standard;
    standard.preset = VisualSamplingPreset::Standard;
    VisualDefectOptions fine;
    fine.preset = VisualSamplingPreset::Fine;
    VisualDefectOptions offline;
    offline.preset = VisualSamplingPreset::OfflineFull;

    EXPECT_NEAR(fast.EffectiveSampleFps(), 1.0, 1e-9);
    EXPECT_NEAR(standard.EffectiveSampleFps(), 2.0, 1e-9);
    EXPECT_NEAR(fine.EffectiveSampleFps(), 5.0, 1e-9);
    EXPECT_NEAR(offline.EffectiveSampleFps(), 0.0, 1e-9); // 0 = 每帧

    EXPECT_LT(fast.EffectiveAnalysisWidth(), fine.EffectiveAnalysisWidth());
    EXPECT_GT(fast.EffectiveEvidenceWidth(), 0);
}

TEST(VisualDefectAnalyzer, AsyncQueueDropsInsteadOfBlocking) {
    VisualDefectOptions opt;
    opt.sample_fps = 0.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);
    a.StartWorker(2); // 队列只有 2 格

    // 先把 200 帧造好，再一口气投出去：投递循环里只剩"加锁 + push + notify"，
    // 一帧约 1us；而工作线程光从条件变量上醒来就要几 us，跑完一帧分析更久。
    // 两边差一个量级，丢帧在投递过程中是**必然**发生的。
    //
    // 早先这里是边造边投（Sharp() 逐像素算一遍），投递和分析的耗时落在同一量级，
    // 于是"到底丢没丢"变成看机器脸色：Windows 上丢，Linux CI 上一次都不丢
    // （dropped_samples() 恒为 0）。丢帧只可能发生在 Submit() 内部，所以循环
    // 结束之后再 sleep 等待也等不来，那段等待一并去掉。
    std::vector<FrameSample> burst;
    burst.reserve(200);
    for (int i = 0; i < 200; ++i) {
        burst.push_back(MakeSample(i, i * 0.04, Sharp(i % 8)));
    }
    int accepted = 0;
    for (const FrameSample& s : burst) {
        if (a.Submit(s))
            ++accepted;
    }
    EXPECT_GT(a.dropped_samples(), 0);
    // 丢的是"多出来的"，收下的那些仍然会被分析（StopWorker 会清掉剩余的队列，
    // 所以这里只能给上界）。
    EXPECT_LE(a.analyzed_samples(), accepted);

    a.Flush(8.0);
    a.StopWorker();
    const auto metrics = a.TakePendingMetrics();
    EXPECT_FALSE(metrics.empty());
}

TEST(VisualDefectAnalyzer, FeedIsSynchronousAndAnalyzesEveryFrame) {
    VisualDefectOptions opt;
    VisualDefectAnalyzer a;
    a.Reset(opt);
    for (int i = 0; i < 50; ++i) {
        a.Feed(MakeSample(i, i * 0.04, Sharp(i % 8)));
    }
    EXPECT_EQ(a.analyzed_samples(), 50);
    EXPECT_EQ(a.dropped_samples(), 0); // 离线路径一帧不丢
    const auto report = a.Snapshot();
    EXPECT_TRUE(report.analyzed);
    EXPECT_EQ(report.analyzed_frames, 50);
    EXPECT_EQ(report.samples.size(), 50u);
}

TEST(VisualDefectAnalyzer, ResetClearsEverything) {
    VisualDefectOptions opt;
    VisualDefectAnalyzer a;
    a.Reset(opt);
    for (int i = 0; i < 20; ++i)
        a.Feed(MakeSample(i, i * 0.5, Solid(0)));
    a.Flush(10.0);
    ASSERT_FALSE(a.defects().empty());

    a.Reset(opt);
    EXPECT_TRUE(a.defects().empty());
    EXPECT_TRUE(a.metrics().empty());
    EXPECT_EQ(a.analyzed_samples(), 0);
    EXPECT_FALSE(a.EffectiveArea().valid);
}

TEST(VisualDefectAnalyzer, TimelineResetPreservesResultsAndClearsFrameHistory) {
    VisualDefectAnalyzer analyzer;
    analyzer.Reset(VisualDefectOptions{});
    analyzer.Feed(MakeSample(0, 60.0, Solid(128)));
    analyzer.Feed(MakeSample(1, 60.5, Solid(128)));
    analyzer.ResetTimeline(60.5);
    analyzer.Feed(MakeSample(2, 10.0, Solid(128)));
    const auto report = analyzer.Snapshot();
    ASSERT_EQ(report.samples.size(), 3u);
    EXPECT_EQ(report.analyzed_frames, 3);
    EXPECT_TRUE(std::isnan(report.samples.back().frame_diff));
    EXPECT_TRUE(std::isnan(report.samples.back().luma_delta));
}

TEST(VisualDefectAnalyzer, TimelineResetDrainsWorkerAndPreventsCrossSeekMerging) {
    VisualDefectOptions options;
    options.detect_exposure = false;
    options.detect_borders = false;
    VisualDefectAnalyzer analyzer;
    analyzer.Reset(options);
    analyzer.StartWorker(8);
    ASSERT_TRUE(analyzer.Submit(MakeSample(0, 60.0, Solid(0))));
    ASSERT_TRUE(analyzer.Submit(MakeSample(1, 60.5, Solid(0))));
    analyzer.ResetTimeline(60.5);
    ASSERT_EQ(analyzer.analyzed_samples(), 2);
    EXPECT_TRUE(analyzer.worker_running());
    ASSERT_TRUE(analyzer.Submit(MakeSample(2, 10.0, Solid(0))));
    ASSERT_TRUE(analyzer.Submit(MakeSample(3, 10.5, Solid(0))));
    analyzer.StopWorker();
    analyzer.Flush(10.5);
    const auto report = analyzer.Snapshot();
    ASSERT_EQ(report.defects.size(), 2u);
    EXPECT_DOUBLE_EQ(report.defects[0].start_seconds, 60.0);
    EXPECT_DOUBLE_EQ(report.defects[0].end_seconds, 60.5);
    EXPECT_DOUBLE_EQ(report.defects[1].start_seconds, 10.0);
    EXPECT_DOUBLE_EQ(report.defects[1].end_seconds, 10.5);
}

// ---------- 分辨率 / 亮度范围 / HDR 回归 ----------

TEST(VisualDefectMetrics, BlockinessUsesOneToOneProbeAtHighResolution) {
    VisualDefectOptions opt;

    // 1:1 源分辨率裁剪图: 128x128、8px 块。降采样图故意给"没有块结构"的自然纹理，
    // 证明分数来自探针而不是采样图。
    const int bw = 128;
    const int bh = 128;
    std::vector<uint8_t> probe(static_cast<size_t>(bw) * bh);
    for (int y = 0; y < bh; ++y) {
        for (int x = 0; x < bw; ++x) {
            probe[static_cast<size_t>(y) * bw + x] = static_cast<uint8_t>(30 + (((x / 8) * 37 + (y / 8) * 91) % 200));
        }
    }
    FrameSample with_probe = MakeSample(0, 0.0, Blocks(false));
    with_probe.source_width = 1920;
    with_probe.source_height = 1080;
    FrameSample::BlockProbeRegion region;
    region.width = bw;
    region.height = bh;
    region.gray = std::move(probe);
    with_probe.block_probes.push_back(std::move(region));

    const auto m = VisualDefectAnalyzer::ComputeFrameMetrics(with_probe, nullptr, 0.0, opt);
    ASSERT_TRUE(m.valid);
    ASSERT_FALSE(std::isnan(m.blockiness_score));
    EXPECT_GT(m.blockiness_score, opt.blockiness_score);

    // 没有探针时按 源宽/样本宽 折算: 3840 源缩到 64 宽，一个 8px 块只剩 0 px。
    // 旧实现会先拿 bs=0 去做 x % bs —— 直接除零崩溃。现在必须是"不可用"。
    FrameSample no_probe = MakeSample(1, 0.5, Blocks(true));
    no_probe.source_width = 3840;
    no_probe.source_height = 2160;
    const auto m2 = VisualDefectAnalyzer::ComputeFrameMetrics(no_probe, nullptr, 0.0, opt);
    ASSERT_TRUE(m2.valid);
    EXPECT_TRUE(std::isnan(m2.blockiness_score));
}

TEST(VisualDefectMetrics, LimitedRangePeakWhiteIsNotClipped) {
    VisualDefectOptions opt;

    // limited range 的合法峰值白是 235，保留范围后不能再按 full range 的 240/250 判削波
    FrameSample peak = MakeSample(0, 0.0, Solid(235));
    peak.limited_range = true;
    const auto m_peak = VisualDefectAnalyzer::ComputeFrameMetrics(peak, nullptr, 0.0, opt);
    EXPECT_NEAR(m_peak.highlight_ratio, 0.0, 1e-12);
    EXPECT_NEAR(m_peak.clip_high_ratio, 0.0, 1e-12);

    // 236 以上是 super-white（编码过冲/压到死白），仍要算作高光
    FrameSample super_white = MakeSample(1, 0.5, Solid(238));
    super_white.limited_range = true;
    const auto m_super = VisualDefectAnalyzer::ComputeFrameMetrics(super_white, nullptr, 0.0, opt);
    EXPECT_NEAR(m_super.highlight_ratio, 1.0, 1e-12);
}

TEST(VisualDefectMetrics, HdrDisablesExposureAndColorCast) {
    VisualDefectOptions opt;
    const auto white = Solid(253);
    const auto rgb = Rgb(210, 100, 100);

    FrameSample sdr = MakeSample(0, 0.0, white, &rgb);
    const auto m_sdr = VisualDefectAnalyzer::ComputeFrameMetrics(sdr, nullptr, 0.0, opt);
    EXPECT_FALSE(std::isnan(m_sdr.highlight_ratio));
    EXPECT_FALSE(std::isnan(m_sdr.color_cast_score));

    FrameSample hdr = MakeSample(1, 0.5, white, &rgb);
    hdr.hdr = true;
    const auto m_hdr = VisualDefectAnalyzer::ComputeFrameMetrics(hdr, nullptr, 0.0, opt);
    // 未做色调映射时 PQ/HLG 码值不能当线性亮度用，相关指标必须置不可用
    EXPECT_TRUE(std::isnan(m_hdr.highlight_ratio));
    EXPECT_TRUE(std::isnan(m_hdr.dark_ratio));
    EXPECT_TRUE(std::isnan(m_hdr.clip_high_ratio));
    EXPECT_TRUE(std::isnan(m_hdr.color_cast_score));
    // 结构类指标不受影响
    EXPECT_FALSE(std::isnan(m_hdr.blur_score));
}

// 做过近似色调映射的 HDR 帧，码值已是 SDR 显示口径，曝光/色偏判定要恢复 ——
// 否则色调映射白做了，HDR 素材永远漏检过曝与色偏。
TEST(VisualDefectMetrics, ToneMappedHdrRestoresExposureAndColorCast) {
    VisualDefectOptions opt;
    const auto white = Solid(253);
    const auto rgb = Rgb(210, 100, 100);

    FrameSample mapped = MakeSample(0, 0.0, white, &rgb);
    mapped.hdr = true;
    mapped.tone_mapped = true;
    const auto m = VisualDefectAnalyzer::ComputeFrameMetrics(mapped, nullptr, 0.0, opt);
    EXPECT_FALSE(std::isnan(m.highlight_ratio));
    EXPECT_FALSE(std::isnan(m.dark_ratio));
    EXPECT_FALSE(std::isnan(m.color_cast_score));
}

// 多区域探针: 取各块分数的最大值。中心块是平坦区（分数接近 0），
// 只有角落块带 8px 块结构 —— 只看中心会漏掉这种局部花屏。
TEST(VisualDefectMetrics, MultiRegionProbeTakesWorstBlock) {
    VisualDefectOptions opt;
    const int bw = 128;
    const int bh = 128;

    FrameSample sample = MakeSample(0, 0.0, Solid(128));
    sample.source_width = 1920;
    sample.source_height = 1080;

    FrameSample::BlockProbeRegion flat;
    flat.width = bw;
    flat.height = bh;
    flat.gray.assign(static_cast<size_t>(bw) * bh, 128);
    sample.block_probes.push_back(std::move(flat));

    FrameSample::BlockProbeRegion blocks;
    blocks.width = bw;
    blocks.height = bh;
    blocks.gray.resize(static_cast<size_t>(bw) * bh);
    for (int y = 0; y < bh; ++y) {
        for (int x = 0; x < bw; ++x) {
            blocks.gray[static_cast<size_t>(y) * bw + x] =
                static_cast<uint8_t>(30 + (((x / 8) * 37 + (y / 8) * 91) % 200));
        }
    }
    sample.block_probes.push_back(std::move(blocks));

    const auto m = VisualDefectAnalyzer::ComputeFrameMetrics(sample, nullptr, 0.0, opt);
    ASSERT_TRUE(m.valid);
    ASSERT_FALSE(std::isnan(m.blockiness_score));
    EXPECT_GT(m.blockiness_score, opt.blockiness_score);
}

TEST(VisualDefectAnalyzer, SamplesAreTrimmedInBatchesAndFlagged) {
    VisualDefectOptions opt;
    opt.max_samples = 100;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    for (int i = 0; i < 500; ++i)
        a.Feed(MakeSample(i, i * 0.04, Sharp(i % 8)));

    const auto report = a.Snapshot();
    EXPECT_LE(report.samples.size(), 100u);
    EXPECT_TRUE(report.samples_truncated);
    EXPECT_FALSE(report.defects_truncated);
    // 留下的是最新的那一段
    EXPECT_EQ(report.samples.back().frame_index, 499);
}

TEST(VisualDefectAnalyzer, FreezeSurvivesShortAudioGap) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    int index = 0;
    for (double t = 0.0; t < 1.0; t += 0.25)
        a.Feed(MakeSample(index++, t, Sharp(static_cast<int>(t * 4))));
    for (double t = 1.0; t < 6.0; t += 0.25) {
        // 只在 2.0s 这一帧静音: 说话间隙不该把连续冻结切断
        a.Feed(MakeSample(index++, t, Sharp(99), nullptr, std::abs(t - 2.0) < 1e-9));
    }
    a.Flush(6.0);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::FreezeFrame), 1);
    EXPECT_GE(a.defects().front().DurationSeconds(), 4.5);
}

TEST(VisualDefectAnalyzer, FlushUsesProvidedEndTime) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    int index = 0;
    for (double t = 0.0; t < 1.0; t += 0.25)
        a.Feed(MakeSample(index++, t, Solid(0)));
    // 采样只到 0.75，但素材实际到 2.0s 才结束；缺陷时长必须按 2.0s 收尾
    a.Flush(2.0);

    ASSERT_EQ(CountType(a.defects(), VisualDefectType::BlackFrame), 1);
    EXPECT_DOUBLE_EQ(a.defects().front().end_seconds, 2.0);
    EXPECT_DOUBLE_EQ(a.defects().front().DurationSeconds(), 2.0);
}

TEST(VisualDefectAnalyzer, EffectiveAreaIsReportedInSourceCoordinates) {
    VisualDefectOptions opt;
    opt.sample_fps = 4.0;
    VisualDefectAnalyzer a;
    a.Reset(opt);

    int index = 0;
    for (double t = 0.0; t < 2.0; t += 0.25) {
        FrameSample s = MakeSample(index++, t, Letterbox(8));
        s.source_width = 1920;
        s.source_height = 1080;
        a.Feed(s);
    }

    const auto area = a.EffectiveArea();
    ASSERT_TRUE(area.valid);
    ASSERT_TRUE(area.HasSourceSize());
    EXPECT_EQ(area.SourceX(), 0);
    EXPECT_EQ(area.SourceY(), 240); // 8/36 * 1080
    EXPECT_EQ(area.SourceWidth(), 1920);
    EXPECT_EQ(area.SourceHeight(), 600); // 20/36 * 1080（上下各 8 行黑边）
    EXPECT_TRUE(area.letterbox);
    EXPECT_FALSE(area.pillarbox);
    // 黑边判定按中位数占比，不再只看 y > 0
    EXPECT_GT(area.top_bar_ratio, 0.0);
    EXPECT_GT(area.bottom_bar_ratio, 0.0);
}
