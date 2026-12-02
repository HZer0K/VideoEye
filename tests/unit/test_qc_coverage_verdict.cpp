// ============================================================================
// 总评的"必检项覆盖"口径
//
// 要钉住的问题（源码审查 P0）：规则引擎跳过没执行的维度是**正确**的（不能凭空
// 报缺陷），但快速模板是把音频 QC / 画质 QC 直接关掉 —— 维度从未执行，规则静默
// 跳过，扫描完成后报告照样显示 `100/100（通过）`。那份分数不能拿去验收。
//
// 这里用空规则集隔离被测逻辑：分数恒为 100，结论只可能由"覆盖"决定。这样测试
// 失败只会指向覆盖判定本身，不会被某条规则的阈值变化带偏。
//
// 五条判据：
//   1) 有视频/音频流但两个维度都没执行 -> 不得是「通过」，要点名未测的维度；
//   2) 两个维度都执行且覆盖达标 -> 仍是「通过」，不得凭空降级；
//   3) 执行了但只覆盖一部分 -> 标「部分覆盖」，结论降级；
//   4) 没有维度表（旧结果 / 手工构造）-> 保持旧行为，不编造覆盖不全；
//   5) 没有音频流的文件，音频 QC 不是必检项（不适用 != 漏检）。
// ============================================================================

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/DimensionStatus.h"
#include "core/domain/model/QcReport.h"
#include "core/qc/QcRuleEngine.h"

namespace {

using namespace videoeye;

model::AnalysisResult MakeResult(bool with_video = true, bool with_audio = true) {
    model::AnalysisResult result;
    result.file_path = "coverage.mp4";
    result.container_format = "mov,mp4,m4a,3gp,3g2,mj2";
    result.duration_seconds = 60.0;
    if (with_video) {
        model::StreamDigest video;
        video.index = 0;
        video.media_type = 0; // AVMEDIA_TYPE_VIDEO
        video.codec_name = "h264";
        video.width = 1920;
        video.height = 1080;
        result.streams.push_back(video);
        result.primary_video_stream_index = 0;
    }
    if (with_audio) {
        model::StreamDigest audio;
        audio.index = 1;
        audio.media_type = 1; // AVMEDIA_TYPE_AUDIO
        audio.codec_name = "aac";
        audio.sample_rate = 48000;
        audio.channels = 2;
        result.streams.push_back(audio);
    }
    return result;
}

model::DimensionStatus Executed(model::AnalysisDimension dimension, model::AnalysisCapability capability,
                                double coverage) {
    model::DimensionStatus status;
    status.dimension = dimension;
    status.executed = true;
    status.capability = capability;
    status.scope_unit = "帧";
    status.units_scanned = static_cast<int64_t>(coverage * 100.0);
    status.units_total = 100;
    status.has_coverage = true;
    status.coverage_ratio = coverage;
    return status;
}

// 空规则集：本条用例只测覆盖对结论的影响。
model::QcReport EvaluateCoverage(const model::AnalysisResult& result) {
    qc::QcRuleEngine engine{std::vector<model::QcRule>{}};
    return engine.Evaluate(result);
}

const model::QcCoverageItem* FindItem(const model::QcReport& report, model::AnalysisDimension dimension) {
    for (const model::QcCoverageItem& item : report.coverage) {
        if (item.dimension == dimension)
            return &item;
    }
    return nullptr;
}

} // namespace

// 快速模板的样子：选项关闭 -> 维度未执行 -> 规则跳过 -> 100 分。结论不能是「通过」。
TEST(QcCoverageVerdict, UntestedRequiredDimensionsBlockPass) {
    model::AnalysisResult result = MakeResult();
    result.dimensions.push_back(
        model::MakeSkippedDimension(model::AnalysisDimension::VisualQuality, "画质 QC 选项已关闭（需要完整解码视频）"));
    result.dimensions.push_back(model::MakeSkippedDimension(model::AnalysisDimension::AudioQc, "音频 QC 选项已关闭"));

    const model::QcReport report = EvaluateCoverage(result);

    EXPECT_DOUBLE_EQ(report.score, 100.0);
    ASSERT_EQ(report.coverage.size(), 2u);
    EXPECT_FALSE(report.coverage_complete);
    EXPECT_NE(report.verdict, "通过") << "关掉音频/画质 QC 的初筛不能被读成验收通过";
    EXPECT_EQ(report.verdict, "初筛通过·覆盖不全");
    EXPECT_NE(report.coverage_note.find("画质 QC"), std::string::npos);
    EXPECT_NE(report.coverage_note.find("音频 QC"), std::string::npos);

    const model::QcCoverageItem* visual = FindItem(report, model::AnalysisDimension::VisualQuality);
    ASSERT_NE(visual, nullptr);
    EXPECT_EQ(visual->state, model::QcCoverageState::Untested);
    EXPECT_NE(visual->reason.find("选项已关闭"), std::string::npos);
}

// 标准/深度模板跑满：两个维度都执行且覆盖达标，不得凭空降级。
TEST(QcCoverageVerdict, FullCoverageKeepsPass) {
    model::AnalysisResult result = MakeResult();
    result.dimensions.push_back(
        Executed(model::AnalysisDimension::VisualQuality, model::AnalysisCapability::Supported, 1.0));
    result.dimensions.push_back(Executed(model::AnalysisDimension::AudioQc, model::AnalysisCapability::Supported, 1.0));

    const model::QcReport report = EvaluateCoverage(result);

    EXPECT_TRUE(report.coverage_complete);
    EXPECT_TRUE(report.coverage_note.empty());
    EXPECT_EQ(report.verdict, "通过");
    for (const model::QcCoverageItem& item : report.coverage) {
        EXPECT_EQ(item.state, model::QcCoverageState::Pass) << model::DimensionName(item.dimension);
    }
}

// 逐帧扫描但只覆盖一部分：状态必须是 Partial，结论不能停留在「通过」。
TEST(QcCoverageVerdict, PartialCoverageDowngradesVerdict) {
    model::AnalysisResult result = MakeResult();
    model::DimensionStatus visual =
        Executed(model::AnalysisDimension::VisualQuality, model::AnalysisCapability::Partial, 0.62);
    visual.failure_reason = "按 62/100 帧抽样分析（覆盖 62%），未逐帧检查全片画面";
    result.dimensions.push_back(visual);
    result.dimensions.push_back(Executed(model::AnalysisDimension::AudioQc, model::AnalysisCapability::Supported, 1.0));

    const model::QcReport report = EvaluateCoverage(result);

    const model::QcCoverageItem* item = FindItem(report, model::AnalysisDimension::VisualQuality);
    ASSERT_NE(item, nullptr);
    EXPECT_EQ(item->state, model::QcCoverageState::Partial);
    EXPECT_NEAR(item->coverage_ratio, 0.62, 1e-9);
    EXPECT_NE(report.verdict, "通过");
}

// 没有维度表时无从判定：不能反过来编造一个「覆盖不全」。
TEST(QcCoverageVerdict, MissingDimensionTableKeepsLegacyVerdict) {
    const model::AnalysisResult result = MakeResult();

    const model::QcReport report = EvaluateCoverage(result);

    EXPECT_TRUE(report.coverage.empty());
    EXPECT_TRUE(report.coverage_complete);
    EXPECT_EQ(report.verdict, "通过");
}

// 纯视频文件：音频 QC 没执行是「不适用」，不是漏检。
TEST(QcCoverageVerdict, AudioIsNotRequiredWithoutAudioStream) {
    model::AnalysisResult result = MakeResult(true, false);
    result.dimensions.push_back(
        Executed(model::AnalysisDimension::VisualQuality, model::AnalysisCapability::Supported, 1.0));

    const model::QcReport report = EvaluateCoverage(result);

    ASSERT_EQ(report.coverage.size(), 1u);
    EXPECT_EQ(report.coverage.front().dimension, model::AnalysisDimension::VisualQuality);
    EXPECT_TRUE(report.coverage_complete);
    EXPECT_EQ(report.verdict, "通过");
}
