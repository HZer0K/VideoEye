#include "core/reporting/QcReportSections.h"

namespace videoeye {
namespace reporting {

namespace {

constexpr QcReportSectionTitles kSummaryTitles{"汇总", "总体结论"};
constexpr QcReportSectionTitles kIssueTitles{"问题清单", "问题清单"};
constexpr QcReportSectionTitles kCoverageTitles{"证据与覆盖", "证据与覆盖"};
constexpr QcReportSectionTitles kParameterTimelineTitles{"参数变化时间线", "参数变化时间线"};
constexpr QcReportSectionTitles kFrameOrderTitles{"帧级显示顺序", "帧级显示顺序"};
constexpr QcReportSectionTitles kBitrateGopTitles{"码率与 GOP", "码率与 GOP"};
constexpr QcReportSectionTitles kVisualQcTitles{"画质 QC", "画质 QC"};
constexpr QcReportSectionTitles kStreamTitles{"流列表", "流列表"};
constexpr QcReportSectionTitles kPerTrackAudioTitles{"音频 QC（逐轨）", "音频 QC（逐轨）"};
constexpr QcReportSectionTitles kMainTrackAudioTitles{"响度（主音轨）", "响度与音频 QC（主音轨）"};
constexpr QcReportSectionTitles kTransportStreamTitles{"MPEG-TS 传输层", "MPEG-TS 传输层"};
constexpr QcReportSectionTitles kSubtitleAuxTitles{"字幕与辅助数据", "字幕与辅助数据"};
constexpr QcReportSectionTitles kComparisonTitles{"对比", "文件对比"};
constexpr QcReportSectionTitles kRuleSnapshotTitles{"规则快照", "规则快照"};
constexpr QcReportSectionTitles kUnknownTitles{"未知章节", "未知章节"};

} // namespace

const QcReportSectionTitles& QcReportSectionTitle(QcReportSection section) {
    // 不写 default：新增枚举值却忘了在这里登记时，GCC/Clang 的 -Wswitch 会告警，
    // 告警门禁拦在 diff 上，避免"只在一端有名字"的静默漂移。
    switch (section) {
    case QcReportSection::Summary:
        return kSummaryTitles;
    case QcReportSection::Issues:
        return kIssueTitles;
    case QcReportSection::Coverage:
        return kCoverageTitles;
    case QcReportSection::ParameterTimelines:
        return kParameterTimelineTitles;
    case QcReportSection::FrameOrder:
        return kFrameOrderTitles;
    case QcReportSection::BitrateGop:
        return kBitrateGopTitles;
    case QcReportSection::VisualQc:
        return kVisualQcTitles;
    case QcReportSection::Streams:
        return kStreamTitles;
    case QcReportSection::PerTrackAudio:
        return kPerTrackAudioTitles;
    case QcReportSection::MainTrackAudio:
        return kMainTrackAudioTitles;
    case QcReportSection::TransportStream:
        return kTransportStreamTitles;
    case QcReportSection::SubtitleAux:
        return kSubtitleAuxTitles;
    case QcReportSection::Comparison:
        return kComparisonTitles;
    case QcReportSection::RuleSnapshot:
        return kRuleSnapshotTitles;
    }
    return kUnknownTitles;
}

std::vector<QcReportSection> PlanQcReportSections(const QcExportBundle& bundle) {
    const qc::QcRunResult& run = bundle.run;
    const model::QcReport& report = run.report;
    const model::AnalysisResult& analysis = run.analysis;

    // 顺序有语义，与 test_qc_report_exporter 的 kSectionPairs 一一对应：
    //   * 「证据与覆盖」必须排在「流列表」之前 —— 读者要先知道哪些维度真跑了、
    //     覆盖多少，才知道后面那些数字能推到什么结论；
    //   * 「规则快照」殿后 —— 先给结论，依据放最后。
    std::vector<QcReportSection> plan;
    plan.push_back(QcReportSection::Summary);
    plan.push_back(QcReportSection::Issues);
    // 各节的"什么时候省略"判定只有这一份。空数组/未执行不落节，理由见各节实现
    // 顶部注释：落空节会被读成"查过且没问题"。
    if (!analysis.dimensions.empty())
        plan.push_back(QcReportSection::Coverage);
    if (!analysis.parameter_timelines.empty())
        plan.push_back(QcReportSection::ParameterTimelines);
    if (!analysis.frame_order_timelines.empty())
        plan.push_back(QcReportSection::FrameOrder);
    if (analysis.bitrate_gop.total_frames > 0 || analysis.bitrate_gop.gop_count > 0)
        plan.push_back(QcReportSection::BitrateGop);
    if (analysis.visual_qc.analyzed)
        plan.push_back(QcReportSection::VisualQc);
    if (!analysis.streams.empty())
        plan.push_back(QcReportSection::Streams);
    if (!analysis.audio_qc_streams.empty())
        plan.push_back(QcReportSection::PerTrackAudio);
    if (analysis.audio_qc.analyzed)
        plan.push_back(QcReportSection::MainTrackAudio);
    if (analysis.ts_transport.applicable)
        plan.push_back(QcReportSection::TransportStream);
    if (analysis.subtitle.analyzed || analysis.timecode.analyzed || analysis.aux_data.analyzed)
        plan.push_back(QcReportSection::SubtitleAux);
    if (bundle.has_comparison)
        plan.push_back(QcReportSection::Comparison);
    if (!report.rules.empty())
        plan.push_back(QcReportSection::RuleSnapshot);
    return plan;
}

// 枚举增长后必须同步 kQcReportSectionCount：遍历标题的用例靠它判断"标题齐全"，
// 少了这一条，新加的枚举值会让那段遍历悄悄少走一格。
static_assert(static_cast<std::size_t>(QcReportSection::RuleSnapshot) + 1 == kQcReportSectionCount,
              "新增 QcReportSection 时请同步 kQcReportSectionCount");

} // namespace reporting
} // namespace videoeye
