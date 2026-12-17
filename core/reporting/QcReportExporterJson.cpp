#include "core/reporting/QcReportExporter.h"

#include "core/reporting/QcReportExporterInternal.h"
#include "core/reporting/QcReportExporterJsonInternal.h"
#include "core/reporting/ReportIntegrityFacts.h"

#include "infrastructure/serialization/Json.h"

#include <string>
#include <vector>

namespace videoeye {
namespace reporting {

using detail::BuildAudioQcStreamsArray;
using detail::BuildDimensionsArray;
using detail::BuildFrameOrdersArray;
using detail::BuildMetricsObject;
using detail::BuildParameterTimelinesArray;
using detail::BuildSubtitleAuxObject;
using detail::BuildVisualQcObject;
using detail::JNumber;
using detail::JText;
using detail::kReportSchemaVersion;
using detail::WriteUtf8File;

namespace {

JsonValue BuildIssueObject(const model::DiagnosticIssue& issue) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("rule_id", JText(issue.rule_id));
    object.Set("title", JText(issue.title));
    object.Set("severity", JText(SeverityCode(issue.severity)));
    object.Set("severity_text", JText(issue.SeverityText()));
    object.Set("category", JText(CategoryCode(issue.category)));
    object.Set("category_text", JText(issue.CategoryText()));
    object.Set("detail", JText(issue.detail));
    object.Set("suggestion", JText(issue.suggestion));
    object.Set("range", JText(issue.range.ToString()));
    object.Set("stream_index", JNumber(static_cast<double>(issue.stream_index)));
    object.Set("metric_value", JNumber(issue.metric_value));
    object.Set("threshold", JNumber(issue.threshold));
    object.Set("occurrence_count", JNumber(static_cast<double>(issue.occurrence_count)));
    // advisory=true 表示这条不计分（待复核线索）。导出必须带上：否则下游看到
    // 一条 Info 却算不出 score 为什么不掉，只能怀疑是分数算错了。
    if (issue.advisory)
        object.Set("advisory", JsonValue(true));
    return object;
}

JsonValue BuildStreamObject(const model::StreamDigest& stream) {
    JsonValue object = JsonValue::MakeObject();
    const char* type =
        stream.attached_picture ? "cover" : (stream.IsVideo() ? "video" : (stream.IsAudio() ? "audio" : "other"));
    object.Set("index", JNumber(static_cast<double>(stream.index)));
    object.Set("type", JText(type));
    object.Set("codec_name", JText(stream.codec_name));
    object.Set("profile_name", JText(stream.profile_name));
    object.Set("width", JNumber(static_cast<double>(stream.width)));
    object.Set("height", JNumber(static_cast<double>(stream.height)));
    object.Set("fps", JNumber(stream.avg_fps));
    object.Set("sample_rate", JNumber(static_cast<double>(stream.sample_rate)));
    object.Set("channels", JNumber(static_cast<double>(stream.channels)));
    object.Set("bitrate_bps", JNumber(static_cast<double>(stream.bitrate_bps)));
    object.Set("packet_count", JNumber(static_cast<double>(stream.packet_count)));
    object.Set("byte_count", JNumber(static_cast<double>(stream.byte_count)));
    object.Set("start_seconds", JNumber(stream.start_seconds));
    object.Set("duration_seconds", JNumber(stream.duration_seconds));
    return object;
}

JsonValue BuildRuleObject(const model::QcRule& rule) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("id", JText(rule.id));
    object.Set("name", JText(rule.name));
    object.Set("category", JText(CategoryCode(rule.category)));
    object.Set("severity", JText(SeverityCode(rule.severity)));
    object.Set("op", JText(std::string([&rule]() {
                   switch (rule.op) {
                   case model::QcRuleOp::MaxExceeded:
                       return "max_exceeded";
                   case model::QcRuleOp::MinBelow:
                       return "min_below";
                   case model::QcRuleOp::NonZero:
                       return "non_zero";
                   }
                   return "unknown";
               }())));
    object.Set("threshold", JNumber(rule.threshold));
    object.Set("unit", JText(rule.unit));
    object.Set("enabled", JsonValue(rule.enabled));
    object.Set("description", JText(rule.description));
    object.Set("suggestion", JText(rule.suggestion));
    return object;
}

// 必检项覆盖（summary 的一部分）。
//
// 与顶层 dimensions 表的区别：dimensions 是"所有维度各自跑到什么程度"的完整
// 证据表，这里是**交付验收口径**的收敛 —— 只回答"这个文件该查的项查了没有"，
// 并且已经翻成四态（pass/partial/untested/failed）。快速模板关掉音频/画质 QC 时，
// 没有这个字段，下游只能看到一个 100 分 + "通过"。
JsonValue BuildCoverageObject(const model::QcReport& report) {
    JsonValue node = JsonValue::MakeObject();
    node.Set("complete", JsonValue(report.coverage_complete));
    if (!report.coverage_note.empty())
        node.Set("note", JText(report.coverage_note));
    JsonValue items = JsonValue::MakeArray();
    for (const model::QcCoverageItem& item : report.coverage) {
        JsonValue entry = JsonValue::MakeObject();
        entry.Set("dimension", JText(model::DimensionCode(item.dimension)));
        entry.Set("name", JText(model::DimensionName(item.dimension)));
        entry.Set("state", JText(model::QcCoverageStateCode(item.state)));
        entry.Set("state_text", JText(model::ToString(item.state)));
        // 没有覆盖率信息时缺省：落 0 会被读成"覆盖 0%"，实际语义是"总量未知"。
        if (item.coverage_ratio >= 0.0)
            entry.Set("coverage_ratio", JNumber(item.coverage_ratio));
        if (!item.reason.empty())
            entry.Set("reason", JText(item.reason));
        items.PushBack(entry);
    }
    node.Set("items", items);
    return node;
}

} // namespace

// ===========================================================================
// JSON
// ===========================================================================

std::string QcReportExporter::BuildJson(const QcExportBundle& bundle) {
    const qc::QcRunResult& run = bundle.run;
    const model::QcReport& report = run.report;

    JsonValue root = JsonValue::MakeObject();
    root.Set("schema", JText("videoeye.qc-report"));
    root.Set("schema_version", JNumber(static_cast<double>(kReportSchemaVersion)));
    root.Set("generated_at", JText(report.generated_at));

    JsonValue tool = JsonValue::MakeObject();
    tool.Set("name", JText("VideoEye"));
    tool.Set("version", JText("2.3.0"));
    root.Set("tool", tool);

    JsonValue profile = JsonValue::MakeObject();
    profile.Set("id", JText(bundle.profile_id));
    profile.Set("name", JText(bundle.profile_name));
    root.Set("profile", profile);

    JsonValue file = JsonValue::MakeObject();
    file.Set("path", JText(report.file_path));
    file.Set("name", JText(report.file_name));
    file.Set("container_format", JText(report.container_format));
    file.Set("size_bytes", JNumber(static_cast<double>(report.file_size_bytes)));
    file.Set("duration_seconds", JNumber(report.duration_seconds));
    file.Set("overall_bitrate_bps", JNumber(static_cast<double>(report.overall_bitrate_bps)));
    file.Set("video_stream_count", JNumber(static_cast<double>(report.video_stream_count)));
    file.Set("audio_stream_count", JNumber(static_cast<double>(report.audio_stream_count)));
    root.Set("file", file);

    JsonValue summary = JsonValue::MakeObject();
    summary.Set("score", JNumber(report.score));
    summary.Set("verdict", JText(report.verdict));
    summary.Set("completed", JsonValue(report.completed));
    // partial：抽样扫描 / 未覆盖全部帧的结论。下游若当"完整全检"消费会误判，
    // 落库前先看这个标志（此前导出会静默丢掉它，审计 P1）。
    summary.Set("partial", JsonValue(report.partial));
    summary.Set("analysis_elapsed_ms", JNumber(run.elapsed_ms));
    if (!run.error.empty())
        summary.Set("error", JText(run.error));

    // 五个完整性标志分开落。此前 JSON 只有 completed / partial / error 三个，
    // run.ok 与 run.timed_out 只在 CSV 里出现 —— 同一份结论换个格式就无法
    // 区分「打开失败」「用户取消」「后台超时」。这里的 error 恒落（空串也是事实），
    // 便于下游无条件读取；上面的 summary.error 保留历史的条件写法以免破坏消费方。
    const detail::IntegrityFacts integrity = detail::ReadIntegrityFacts(bundle);
    JsonValue integrity_obj = JsonValue::MakeObject();
    integrity_obj.Set("analysis_ok", JsonValue(integrity.analysis_ok));
    integrity_obj.Set("conclusion_complete", JsonValue(integrity.conclusion_complete));
    integrity_obj.Set("sampled", JsonValue(integrity.sampled));
    integrity_obj.Set("timed_out", JsonValue(integrity.timed_out));
    integrity_obj.Set("error", JText(integrity.error));
    summary.Set("integrity", integrity_obj);

    JsonValue counts = JsonValue::MakeObject();
    counts.Set("critical", JNumber(static_cast<double>(report.CountBySeverity(model::IssueSeverity::Critical))));
    counts.Set("error", JNumber(static_cast<double>(report.CountBySeverity(model::IssueSeverity::Error))));
    counts.Set("warning", JNumber(static_cast<double>(report.CountBySeverity(model::IssueSeverity::Warning))));
    counts.Set("info", JNumber(static_cast<double>(report.CountBySeverity(model::IssueSeverity::Info))));
    summary.Set("issue_counts", counts);
    // 画面待复核条数：无参考启发式判定（模糊/曝光/色偏/花屏/闪烁）只做人工复核线索，
    // 不扣分、不影响 verdict（见 QcRuleDefaults 的 visual.review）。单独落一项，
    // 是为了让下游能"只看待复核清单"而不必翻 issues 数组按 rule_id 过滤。
    summary.Set("visual_review_count", JNumber(static_cast<double>(detail::VisualReviewCount(report))));
    // 必检项覆盖：与 verdict 同级，因为"结论能不能当验收依据"正是它决定的。
    summary.Set("coverage", BuildCoverageObject(report));
    root.Set("summary", summary);

    JsonValue issues = JsonValue::MakeArray();
    for (const auto& issue : report.issues)
        issues.PushBack(BuildIssueObject(issue));
    root.Set("issues", issues);

    root.Set("metrics", BuildMetricsObject(run.analysis));

    // 证据与覆盖状态（阶段 5）：顶层而不是塞进 metrics —— 它描述的是
    // metrics 里那些数字**有多可信**，与具体测量值不是一个层级。
    root.Set("dimensions", BuildDimensionsArray(run.analysis));

    JsonValue streams = JsonValue::MakeArray();
    for (const auto& stream : run.analysis.streams)
        streams.PushBack(BuildStreamObject(stream));
    root.Set("streams", streams);

    JsonValue rules = JsonValue::MakeArray();
    for (const auto& rule : report.rules)
        rules.PushBack(BuildRuleObject(rule));
    root.Set("rules", rules);

    // 参数变化时间线（阶段 1）：与 streaming 同层级，属于"过程证据"而非测量值。
    // 无条件落（空数组也落）：报告读者要能区分"没有变化"与"没追踪"，
    // 后者由 dimensions 里 parameter_timeline 一行的 executed 说明。
    root.Set("parameter_timelines", BuildParameterTimelinesArray(run.analysis));
    // 帧级显示顺序（POC）。同样无条件落：空数组意味着"没有 H.264 轨"，
    // 与"有轨但没分析出来"由 dimensions 里 frame_order 一行说明。
    root.Set("frame_orders", BuildFrameOrdersArray(run.analysis));
    // 逐轨音频 QC（阶段 4）：主轨的 loudness 已在 metrics.loudness 里，
    // 这里给出全部轨的横向对照（多语言/评论轨）。
    root.Set("audio_qc_streams", BuildAudioQcStreamsArray(run.analysis));
    // 视觉画质 QC（无参考、需要完整解码视频）。无条件落：analyzed=false 表示
    // 没开这一维度，与"跑了但没检出缺陷"（analyzed=true + 空数组）必须可区分。
    root.Set("visual_qc", BuildVisualQcObject(run.analysis));
    root.Set("subtitle_aux", BuildSubtitleAuxObject(run.analysis));

    if (bundle.has_comparison) {
        const qc::QcComparison& comparison = bundle.comparison;
        JsonValue node = JsonValue::MakeObject();
        node.Set("left_path", JText(comparison.left_path));
        node.Set("right_path", JText(comparison.right_path));
        node.Set("different_count", JNumber(static_cast<double>(comparison.DifferentCount())));
        JsonValue rows = JsonValue::MakeArray();
        for (const auto& row : comparison.rows) {
            JsonValue item = JsonValue::MakeObject();
            item.Set("group", JText(row.group));
            item.Set("field", JText(row.field));
            item.Set("left", JText(row.left));
            item.Set("right", JText(row.right));
            item.Set("diff", JText(std::string([&row]() {
                         switch (row.diff) {
                         case qc::QcFieldDiff::Same:
                             return "same";
                         case qc::QcFieldDiff::Different:
                             return "different";
                         case qc::QcFieldDiff::OnlyLeft:
                             return "only_left";
                         case qc::QcFieldDiff::OnlyRight:
                             return "only_right";
                         case qc::QcFieldDiff::Unavailable:
                             return "unavailable";
                         }
                         return "unavailable";
                     }())));
            if (row.numeric) {
                item.Set("left_value", JNumber(row.left_value));
                item.Set("right_value", JNumber(row.right_value));
                item.Set("delta", JNumber(row.delta));
            }
            item.Set("unit", JText(row.unit));
            rows.PushBack(item);
        }
        node.Set("rows", rows);
        root.Set("comparison", node);
    }

    return root.ToPrettyString(2) + "\n";
}

bool QcReportExporter::ExportJson(const std::string& path, const QcExportBundle& bundle) {
    return WriteUtf8File(path, BuildJson(bundle));
}

bool QcReportExporter::ExportComparisonJson(const std::string& path, const qc::QcComparison& comparison) {
    JsonValue root = JsonValue::MakeObject();
    root.Set("schema", JText("videoeye.qc-comparison"));
    root.Set("schema_version", JNumber(static_cast<double>(kReportSchemaVersion)));
    root.Set("generated_at", JText(model::CurrentTimestampString()));
    root.Set("left_path", JText(comparison.left_path));
    root.Set("right_path", JText(comparison.right_path));
    root.Set("left_score", JNumber(comparison.left_score));
    root.Set("right_score", JNumber(comparison.right_score));
    root.Set("left_verdict", JText(comparison.left_verdict));
    root.Set("right_verdict", JText(comparison.right_verdict));
    root.Set("different_count", JNumber(static_cast<double>(comparison.DifferentCount())));
    root.Set("compared_row_count", JNumber(static_cast<double>(comparison.AvailableRowCount())));

    JsonValue rows = JsonValue::MakeArray();
    for (const auto& row : comparison.rows) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("group", JText(row.group));
        item.Set("field", JText(row.field));
        item.Set("left", JText(row.left));
        item.Set("right", JText(row.right));
        item.Set("unit", JText(row.unit));
        item.Set("diff", JText(std::string([&row]() {
                     switch (row.diff) {
                     case qc::QcFieldDiff::Same:
                         return "same";
                     case qc::QcFieldDiff::Different:
                         return "different";
                     case qc::QcFieldDiff::OnlyLeft:
                         return "only_left";
                     case qc::QcFieldDiff::OnlyRight:
                         return "only_right";
                     case qc::QcFieldDiff::Unavailable:
                         return "unavailable";
                     }
                     return "unavailable";
                 }())));
        if (row.numeric) {
            item.Set("left_value", JNumber(row.left_value));
            item.Set("right_value", JNumber(row.right_value));
            item.Set("delta", JNumber(row.delta));
        }
        rows.PushBack(item);
    }
    root.Set("rows", rows);

    return WriteUtf8File(path, root.ToPrettyString(2) + "\n");
}

bool QcReportExporter::ExportBatchSummaryJson(const std::string& path, const QcBatchSummaryInput& input) {
    JsonValue root = JsonValue::MakeObject();
    root.Set("schema", JText("videoeye.qc-batch-summary"));
    root.Set("schema_version", JNumber(static_cast<double>(kReportSchemaVersion)));
    root.Set("generated_at", JText(model::CurrentTimestampString()));
    root.Set("root", JText(input.root));

    JsonValue profile = JsonValue::MakeObject();
    profile.Set("id", JText(input.profile_id));
    profile.Set("name", JText(input.profile_name));
    root.Set("profile", profile);

    JsonValue counts = JsonValue::MakeObject();
    counts.Set("total", JNumber(static_cast<double>(input.rows.size())));
    counts.Set("succeeded", JNumber(static_cast<double>(input.succeeded)));
    counts.Set("failed", JNumber(static_cast<double>(input.failed)));
    counts.Set("timed_out", JNumber(static_cast<double>(input.timed_out)));
    counts.Set("cancelled", JNumber(static_cast<double>(input.cancelled)));
    counts.Set("skipped", JNumber(static_cast<double>(input.skipped)));
    counts.Set("critical", JNumber(static_cast<double>(input.critical_count)));
    counts.Set("error", JNumber(static_cast<double>(input.error_count)));
    counts.Set("warning", JNumber(static_cast<double>(input.warning_count)));
    counts.Set("info", JNumber(static_cast<double>(input.info_count)));
    root.Set("counts", counts);
    root.Set("elapsed_ms", JNumber(input.elapsed_ms));
    root.Set("completed", JsonValue(input.completed));

    JsonValue rows = JsonValue::MakeArray();
    for (const auto& row : input.rows) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("path", JText(row.path));
        item.Set("status", JText(row.status));
        item.Set("score", JNumber(row.score));
        item.Set("verdict", JText(row.verdict));
        item.Set("critical_count", JNumber(static_cast<double>(row.critical_count)));
        item.Set("error_count", JNumber(static_cast<double>(row.error_count)));
        item.Set("warning_count", JNumber(static_cast<double>(row.warning_count)));
        item.Set("info_count", JNumber(static_cast<double>(row.info_count)));
        item.Set("elapsed_ms", JNumber(row.elapsed_ms));
        if (!row.output_path.empty())
            item.Set("output_path", JText(row.output_path));
        if (!row.error.empty())
            item.Set("error", JText(row.error));
        rows.PushBack(item);
    }
    root.Set("files", rows);

    return WriteUtf8File(path, root.ToPrettyString(2) + "\n");
}

} // namespace reporting
} // namespace videoeye