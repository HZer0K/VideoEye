// ============================================================================
// 视觉画质 QC 规则单元测试（只依赖 domain + 规则层，不 include 分析器/Qt/FFmpeg）
//
// 立这条门的原因：`visual.defects` 一开始是 NonZero（任何缺陷都命中），而
// `Letterbox` / `Pillarbox` 的严重度是 Info、静音时段的冻结也会降级为 Info。
// 结果就是每部宽银幕影片都会凭空多一条 Warning，而且与非缺陷的
// "没有黑边" 无法区分。这里钉住五件事：
//   1) Info 级缺陷不参与任何 visual.* 规则；
//   2) 两条规则按严重度互斥：Warning 只命中 `visual.defects`，
//      Error/Critical 只命中 `visual.defects_severe`（同一段只扣一次分）；
//   3) 问题的严重度保留缺陷原始级别，Critical 必须是 Critical（否则结论
//      永远进不了"不通过"）；
//   4) 维度没执行（默认关闭）时，即使结果里残留缺陷也不得凭空报；
//   5) 一段 Critical 冻结的总扣分是 30 分，不是 17 分。
// ============================================================================

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/DimensionStatus.h"
#include "core/domain/model/QcReport.h"
#include "core/domain/model/VisualDefect.h"
#include "core/qc/QcRuleEngine.h"

namespace {

using namespace videoeye;

model::AnalysisResult MakeResult(bool visual_executed) {
    model::AnalysisResult result;
    result.file_path = "test.mp4";
    result.container_format = "mov,mp4,m4a,3gp,3g2,mj2";
    result.duration_seconds = 60.0;

    model::StreamDigest video;
    video.index = 0;
    video.media_type = 0; // AVMEDIA_TYPE_VIDEO
    video.codec_name = "h264";
    video.width = 1920;
    video.height = 1080;
    result.streams.push_back(video);
    result.primary_video_stream_index = 0;

    result.visual_qc.analyzed = true;
    result.visual_qc.analyzed_frames = 1500;
    result.visual_qc.total_frames = 1500;

    if (visual_executed) {
        model::DimensionStatus status;
        status.dimension = model::AnalysisDimension::VisualQuality;
        status.executed = true;
        status.capability = model::AnalysisCapability::Supported;
        status.scope_unit = "帧";
        status.units_scanned = 1500;
        status.units_total = 1500;
        status.has_coverage = true;
        status.coverage_ratio = 1.0;
        result.dimensions.push_back(status);
    }
    return result;
}

model::VisualDefect MakeDefect(model::VisualDefectType type, model::VisualDefectSeverity severity, double start,
                               double end, const std::string& description = "test") {
    model::VisualDefect defect;
    defect.type = type;
    defect.severity = severity;
    defect.start_seconds = start;
    defect.end_seconds = end;
    defect.description = description;
    return defect;
}

bool HasIssue(const model::QcReport& report, const std::string& rule_id, model::DiagnosticIssue* out = nullptr) {
    for (const auto& issue : report.issues) {
        if (issue.rule_id != rule_id)
            continue;
        if (out != nullptr)
            *out = issue;
        return true;
    }
    return false;
}

} // namespace

// 待复核（review_only）的启发式缺陷只进「画面待复核」清单，不扣分、不改结论。
//
// 立这条门的依据是语料实测：150 个合法样本里模糊命中 53/90、色偏 23/90、欠曝 19/90，
// 结论分布 7 通过 / 71 警告 / 70 不通过 —— 把这类判定算进评分，等于把所有素材
// 都判成有问题。这里钉住：不扣分、不改结论、Info 级不进清单。
TEST(VisualQcRules, ReviewOnlyDefectsAreListedButNotScored) {
    model::AnalysisResult result = MakeResult(true);
    auto blur = MakeDefect(model::VisualDefectType::Blur, model::VisualDefectSeverity::Warning, 3.0, 9.0);
    blur.review_only = true;
    result.visual_qc.defects.push_back(blur);
    auto cast = MakeDefect(model::VisualDefectType::ColorCast, model::VisualDefectSeverity::Error, 12.0, 15.0);
    cast.review_only = true;
    result.visual_qc.defects.push_back(cast);
    // Info 一级（黑边这类正常呈现）即使标了待复核也不该进清单，否则每部宽银幕影片
    // 都会多一条"待复核"。
    auto letterbox = MakeDefect(model::VisualDefectType::Letterbox, model::VisualDefectSeverity::Info, 0.0, 60.0);
    letterbox.review_only = true;
    result.visual_qc.defects.push_back(letterbox);

    const model::QcReport baseline = qc::QcRuleEngine().Evaluate(MakeResult(true));
    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);

    EXPECT_FALSE(HasIssue(report, "visual.defects"));
    EXPECT_FALSE(HasIssue(report, "visual.defects_severe"));
    model::DiagnosticIssue review;
    ASSERT_TRUE(HasIssue(report, "visual.review", &review));
    EXPECT_EQ(review.severity, model::IssueSeverity::Info) << "待复核只能是提示，不能升级成警告去扣分";
    int review_issues = 0;
    for (const auto& issue : report.issues) {
        if (issue.rule_id == "visual.review")
            ++review_issues;
    }
    EXPECT_EQ(review_issues, 2) << "只有 Warning 及以上的待复核项才展开，Info 黑边不算";
    EXPECT_DOUBLE_EQ(report.score, baseline.score) << "待复核不参与扣分";
    EXPECT_EQ(report.verdict, baseline.verdict) << "待复核不能改变结论";
}

// 宽银幕影片必然带上下黑边（Info），不能因此命中"存在画面缺陷"。
TEST(VisualQcRules, InfoOnlyDefectsDoNotTriggerAnyRule) {
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::Letterbox, model::VisualDefectSeverity::Info, 0.0, 60.0, "上下黑边 12%"));
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::Pillarbox, model::VisualDefectSeverity::Info, 0.0, 60.0, "左右黑边 5%"));

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    EXPECT_FALSE(HasIssue(report, "visual.defects"));
    EXPECT_FALSE(HasIssue(report, "visual.defects_severe"));
}

TEST(VisualQcRules, WarningDefectTriggersOnlyTheNormalRule) {
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::BlackFrame, model::VisualDefectSeverity::Warning, 10.0, 10.4));

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);

    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "visual.defects", &issue));
    EXPECT_EQ(issue.severity, model::IssueSeverity::Warning);
    EXPECT_EQ(issue.stream_index, 0);
    // 展开的条目要带上缺陷的时间范围，UI 才能直接跳转
    EXPECT_NEAR(issue.range.start_seconds, 10.0, 1e-6);
    EXPECT_NEAR(issue.range.end_seconds, 10.4, 1e-6);

    EXPECT_FALSE(HasIssue(report, "visual.defects_severe"));
}

TEST(VisualQcRules, SevereDefectTriggersOnlyTheSevereRule) {
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::FreezeFrame, model::VisualDefectSeverity::Error, 30.0, 35.0));

    // 基线用同一份结果（没有缺陷）算：其它规则命中多少与本条无关，
    // 要钉的是"这一段缺陷到底扣了几分"。
    const model::QcReport baseline = qc::QcRuleEngine().Evaluate(MakeResult(true));
    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);

    EXPECT_FALSE(HasIssue(report, "visual.defects")) << "Error 缺陷只该由 severe 规则承担，否则同一段会被扣两次分";
    ASSERT_TRUE(HasIssue(report, "visual.defects_severe"));
    int visual_issues = 0;
    for (const auto& issue : report.issues) {
        if (issue.rule_id.rfind("visual.", 0) == 0)
            ++visual_issues;
    }
    EXPECT_EQ(visual_issues, 1) << "一段缺陷只能展开成一条问题";
    // 一段 Error 冻结 = 12 分，不是 17 分（Warning -5 + Error -12）
    EXPECT_DOUBLE_EQ(report.score, baseline.score - 12.0);
}

// Critical 必须原样映射成 Critical：只有这一级能让结论直接"不通过"。
// 以前两条规则把 Critical 压成 Error/Error，致命缺陷最多扣 17 分，结论仍是"警告"。
TEST(VisualQcRules, CriticalDefectKeepsCriticalSeverityAndFailsTheFile) {
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::Blockiness, model::VisualDefectSeverity::Critical, 40.0, 55.0));

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    const double baseline_score = qc::QcRuleEngine().Evaluate(MakeResult(true)).score;

    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "visual.defects_severe", &issue));
    EXPECT_EQ(issue.severity, model::IssueSeverity::Critical);
    EXPECT_FALSE(HasIssue(report, "visual.defects"));
    EXPECT_EQ(report.CountBySeverity(model::IssueSeverity::Critical), 1);
    EXPECT_DOUBLE_EQ(report.score, baseline_score - 30.0) << "Critical 按 30 分计，且只计一次";
    EXPECT_EQ(report.verdict, "不通过") << "致命画面缺陷不能只落成警告";
}

// 默认关闭时维度没执行：残留的缺陷（比如调用方手工塞进去的）不能被读成"检出问题"。
TEST(VisualQcRules, NotExecutedDimensionProducesNoIssues) {
    model::AnalysisResult result = MakeResult(false);
    result.visual_qc.defects.push_back(
        MakeDefect(model::VisualDefectType::BlackFrame, model::VisualDefectSeverity::Critical, 0.0, 1.0));

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    EXPECT_FALSE(HasIssue(report, "visual.defects"));
    EXPECT_FALSE(HasIssue(report, "visual.defects_severe"));
}

// ============================================================================
// 视频解码覆盖（video.qc.incomplete）
//
// 与 audio.qc.incomplete 同构：解码失败 / 应解帧数远多于实解帧数时，画面结论
// 只代表已解码的那一段。维度没执行（快速档关闭画质 QC）时必须静默跳过。
// ============================================================================

TEST(VideoQcRules, IncompleteRuleSkipsWhenVisualDimensionNotExecuted) {
    model::AnalysisResult result = MakeResult(false);
    result.visual_qc.decode.packets_failed = 5;
    result.visual_qc.decode.frames_failed = 1;

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    EXPECT_FALSE(HasIssue(report, "video.qc.incomplete")) << "没执行过画质 QC 不能报解码不完整";
}

TEST(VideoQcRules, IncompleteRuleReportsDecodeFailures) {
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.decode.packets_failed = 3;
    result.visual_qc.decode.frames_failed = 1;
    result.visual_qc.decode.first_failure_seconds = 0.4;
    result.visual_qc.decode.last_failure_seconds = 0.8;

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "video.qc.incomplete", &issue));
    EXPECT_EQ(issue.severity, model::IssueSeverity::Warning);
    EXPECT_DOUBLE_EQ(issue.metric_value, 4.0);
    EXPECT_NE(issue.detail.find("3"), std::string::npos);
}

TEST(VideoQcRules, IncompleteRuleReportsCoverageGap) {
    // 声明时长 × 帧率应解 1500 帧，实际只解出 150 帧（8 秒的文件只解出 0.5 秒的
    // 那种场景），即便没有任何解码错误记账也必须报。
    model::AnalysisResult result = MakeResult(true);
    result.visual_qc.total_frames = 150;
    result.visual_qc.analyzed_frames = 150;

    const model::QcReport report = qc::QcRuleEngine().Evaluate(result);
    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "video.qc.incomplete", &issue));
    EXPECT_NE(issue.detail.find("1500"), std::string::npos) << "要说清应解多少帧";
    EXPECT_NE(issue.detail.find("150"), std::string::npos) << "要说清实际解出多少帧";
}

TEST(VideoQcRules, CompleteDecodeProducesNoIncompleteIssue) {
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeResult(true));
    EXPECT_FALSE(HasIssue(report, "video.qc.incomplete"));
}

// ============================================================================
// 像素宽高比 / 显示宽高比（video.aspect.*）
// ============================================================================

namespace {

model::AnalysisResult MakeAspectResult(int width, int height, int sar_num, int sar_den) {
    model::AnalysisResult result;
    result.file_path = "test.mp4";
    result.container_format = "mov,mp4,m4a,3gp,3g2,mj2";
    result.duration_seconds = 60.0;

    model::StreamDigest video;
    video.index = 0;
    video.media_type = 0;
    video.codec_name = "h264";
    video.width = width;
    video.height = height;
    video.sample_aspect_ratio_num = sar_num;
    video.sample_aspect_ratio_den = sar_den;
    result.streams.push_back(video);
    result.primary_video_stream_index = 0;
    return result;
}

} // namespace

TEST(VideoAspectRules, SquarePixelsProduceNoIssue) {
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(1920, 1080, 1, 1));
    EXPECT_FALSE(HasIssue(report, "video.aspect.sar_unusual"));
    EXPECT_FALSE(HasIssue(report, "video.aspect.dar_unusual"));
}

TEST(VideoAspectRules, AnamorphicSdDarIsCommon) {
    // 720x576 + SAR 16:15 → DAR 4:3，是合法的变形 SD，不该报。
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(720, 576, 16, 15));
    EXPECT_FALSE(HasIssue(report, "video.aspect.sar_unusual"));
    EXPECT_FALSE(HasIssue(report, "video.aspect.dar_unusual"));
}

TEST(VideoAspectRules, ExtremeSarIsFlagged) {
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(1920, 1080, 4, 1));
    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "video.aspect.sar_unusual", &issue));
    EXPECT_EQ(issue.severity, model::IssueSeverity::Warning);
    EXPECT_GT(issue.metric_value, 2.0);
}

TEST(VideoAspectRules, TamperedSarMakesDarUnusual) {
    // 1920x1080 被改成 SAR 2:1 → DAR 3.56，远离任何常见比例。
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(1920, 1080, 2, 1));
    model::DiagnosticIssue issue;
    ASSERT_TRUE(HasIssue(report, "video.aspect.dar_unusual", &issue));
    EXPECT_EQ(issue.severity, model::IssueSeverity::Warning);
    EXPECT_GT(issue.metric_value, 0.05);
}

TEST(VideoAspectRules, UnknownSarProducesNoIssue) {
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(1920, 1080, 0, 0));
    EXPECT_FALSE(HasIssue(report, "video.aspect.sar_unusual"));
    EXPECT_FALSE(HasIssue(report, "video.aspect.dar_unusual")) << "没有标注 SAR 时不能猜";
}

TEST(VideoAspectRules, SquarePixelUltraWideIsNotFlagged) {
    // 1920x800 的 2.4:1 是创作选择，不是元数据错误（SAR 没有非方形标注）。
    const model::QcReport report = qc::QcRuleEngine().Evaluate(MakeAspectResult(1920, 800, 1, 1));
    EXPECT_FALSE(HasIssue(report, "video.aspect.dar_unusual"));
}
