#include "core/qc/QcRuleEngine.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "core/qc/QcRuleDefaults.h"
#include "core/qc/QcRuleEngineInternal.h"

namespace videoeye {
namespace qc {
namespace {

using model::AnalysisCapability;
using model::AnalysisDimension;
using model::DimensionStatus;
using model::QcCoverageItem;
using model::QcCoverageState;

const DimensionStatus* FindDimension(const std::vector<DimensionStatus>& dimensions, AnalysisDimension target) {
    for (const DimensionStatus& status : dimensions) {
        if (status.dimension == target)
            return &status;
    }
    return nullptr;
}

// 必检维度由"文件里实际有什么"决定：没有音频流的文件，音频 QC 没执行是
// 「不适用」而不是漏检 —— 把它算成覆盖不全，等于给每个纯视频文件扣一顶帽子。
// 反过来，有音频流却没执行（选项关闭 / 解码失败）才是必须写进总评的事实。
std::vector<AnalysisDimension> RequiredDimensions(const model::AnalysisResult& result) {
    std::vector<AnalysisDimension> required;
    if (result.VideoStreamCount() > 0)
        required.push_back(AnalysisDimension::VisualQuality);
    if (result.AudioStreamCount() > 0)
        required.push_back(AnalysisDimension::AudioQc);
    return required;
}

std::string CoveragePercentText(const DimensionStatus& status) {
    if (!status.has_coverage || status.units_total <= 0)
        return "覆盖未知";
    const int percent = static_cast<int>(status.coverage_ratio * 100.0 + 0.5);
    return "覆盖 " + std::to_string(percent) + "%";
}

std::string ReasonOr(const DimensionStatus& status, const std::string& fallback) {
    return status.failure_reason.empty() ? fallback : status.failure_reason;
}

// 把必检维度的实际执行情况落进报告。
//
// 维度表为空（旧结果 / 单测手工构造的 AnalysisResult）时不做判定：没有证据就说
// "覆盖不全"同样是编造事实。真实管线一定会填这张表（FinalizeDimensionStatus）。
void FillCoverage(model::QcReport& report, const model::AnalysisResult& result) {
    if (result.dimensions.empty())
        return;
    const std::vector<AnalysisDimension> required = RequiredDimensions(result);
    if (required.empty())
        return;

    std::string note;
    for (const AnalysisDimension dimension : required) {
        QcCoverageItem item;
        item.dimension = dimension;
        const DimensionStatus* status = FindDimension(result.dimensions, dimension);
        if (status == nullptr) {
            item.state = QcCoverageState::Untested;
            item.reason = "本次分析没有记录该维度的执行情况";
        } else {
            item.coverage_ratio = status->has_coverage ? status->coverage_ratio : -1.0;
            if (!status->executed) {
                item.state = QcCoverageState::Untested;
                item.reason = ReasonOr(*status, "未执行");
            } else if (status->capability == AnalysisCapability::Failed) {
                item.state = QcCoverageState::Failed;
                item.reason = ReasonOr(*status, "执行失败");
            } else if (status->capability == AnalysisCapability::Partial ||
                       (status->has_coverage && status->coverage_ratio < 0.90)) {
                // 主判据是维度自己给的 capability：覆盖率的**分母**多数是估算值
                // （帧数 = 时长 × 标称帧率、轨道数、包数），差额在一成以内属于
                // 估算误差，不能据此把结论降成"覆盖不全"——实测 150 个合法样本里
                // 有 6 个只是因为容器时长比视频轨长就落在 96%~99%。
                // 低于 0.90 才兜底（防止某些维度只填了覆盖率、没填 capability）。
                item.state = QcCoverageState::Partial;
                item.reason = ReasonOr(*status, CoveragePercentText(*status));
            } else {
                item.state = QcCoverageState::Pass;
            }
        }
        if (item.state != QcCoverageState::Pass) {
            if (!note.empty())
                note += "；";
            note += model::DimensionName(dimension);
            note += " ";
            note += model::ToString(item.state);
            if (!item.reason.empty()) {
                note += "：";
                note += item.reason;
            }
        }
        report.coverage.push_back(std::move(item));
    }

    report.coverage_complete = !report.HasCoverageGap();
    report.coverage_note = report.coverage_complete ? std::string() : ("必检项 " + note);
}

} // namespace

QcRuleEngine::QcRuleEngine() : rules_(DefaultQcRules()) {
}

QcRuleEngine::QcRuleEngine(std::vector<model::QcRule> rules) : rules_(std::move(rules)) {
}

void QcRuleEngine::SetRules(std::vector<model::QcRule> rules) {
    rules_ = std::move(rules);
}

model::QcReport QcRuleEngine::Evaluate(const model::AnalysisResult& result) const {
    model::QcReport report;
    report.file_path = result.file_path;
    const size_t slash = result.file_path.find_last_of("/\\");
    report.file_name = (slash == std::string::npos) ? result.file_path : result.file_path.substr(slash + 1);
    report.container_format = result.container_format;
    report.duration_seconds = result.duration_seconds;
    report.file_size_bytes = result.file_size_bytes;
    report.overall_bitrate_bps = result.overall_bitrate_bps;
    report.video_stream_count = result.VideoStreamCount();
    report.audio_stream_count = result.AudioStreamCount();
    // 终态且非取消/失败 → 报告视为"完整/可结算"；命中包数上限的抽样属于部分结果
    report.completed =
        (result.scan_status == model::AnalysisStatus::Complete || result.scan_status == model::AnalysisStatus::Sampled);
    report.partial = (result.scan_status == model::AnalysisStatus::Sampled);
    report.rules = rules_;
    report.color_hdr = result.color_hdr;
    report.generated_at = model::CurrentTimestampString();

    for (const auto& rule : rules_) {
        if (!rule.enabled)
            continue;
        auto issues = CheckRule(rule, result);
        for (auto& issue : issues) {
            // 模板可以把整条规则声明为"只提示不扣分"。判据取决于分发用途时（响度目标、
            // 真峰值上限、是否需要音轨）这是唯一诚实的处理：照实报出来供人判断，
            // 但不让它把总评打成"不通过"。逐条规则自己设的 advisory 优先（如 visual.review）。
            if (rule.advisory)
                issue.advisory = true;
            report.issues.push_back(std::move(issue));
        }
    }

    // 并入时间轴与同步诊断问题（category=Timing，统一计分与展示，避免与上面规则重复）
    for (const auto& tl_issue : result.timeline.issues) {
        report.issues.push_back(tl_issue);
    }

    // 严重度排序: Critical > Error > Warning > Info
    std::stable_sort(report.issues.begin(), report.issues.end(),
                     [](const model::DiagnosticIssue& a, const model::DiagnosticIssue& b) {
                         return static_cast<int>(a.severity) > static_cast<int>(b.severity);
                     });

    report.score = model::ComputeQcScore(report.issues);
    // 结论不能只靠分数：Critical 只扣 30 分，有 Critical 的素材分数照样能落"警告"档，
    // 结论与严重度脱钩（形同虚设）。这里把严重度也带进去再判。
    report.verdict = model::ComputeQcVerdict(report.score, report.CountBySeverity(model::IssueSeverity::Critical) > 0,
                                             report.CountBySeverity(model::IssueSeverity::Error) > 0);

    // 维度层面的失败/部分完成必须反映到总结论：规则没命中不等于"完整通过"。
    //
    // 只降级 executed && Failed/Partial 的维度。executed && Unavailable 是"选项开着、
    // 但这次素材里没有该类事实"的正常情况（没有音频流、不是 MP4…），不能据此降级，
    // 否则每个只有视频的文件都会被判成非通过。
    for (const auto& dimension : result.dimensions) {
        if (!dimension.executed)
            continue;
        if (dimension.capability == model::AnalysisCapability::Failed) {
            report.verdict = "不通过";
            break;
        }
        if (dimension.capability == model::AnalysisCapability::Partial && report.verdict == "通过") {
            report.verdict = "警告";
        }
    }

    // 必检项有没有真的查过，必须进总评。
    //
    // 上面的循环只看"执行过的维度"，而快速模板是把音频 QC / 画质 QC 直接**关掉**：
    // 维度根本没执行，规则随之静默跳过，扫描完成后照样显示 100/100（通过）。
    // 那份分数不能拿去验收，所以覆盖不全时把结论从"通过"改成"初筛通过·覆盖不全"，
    // 并把未测/部分覆盖的维度与原因落到 report.coverage / coverage_note，由导出
    // 与 UI 明确展示。不直接判"不通过"：这次确实没检出问题，只是查得不够。
    FillCoverage(report, result);
    if (!report.coverage_complete && report.verdict == "通过") {
        report.verdict = "初筛通过·覆盖不全";
    }

    if (report.partial) {
        // 抽样扫描（命中 max_packets 上限）不完整，禁止给出"通过"结论：仅供参考
        report.verdict = "抽样完成·仅供参考";
    }
    return report;
}

// CheckRule 只做一件事：按 rule.id 前缀把判定派发到对应的分类翻译单元。
//
// 原单文件里那条约 740 行的 if 链，已按其中的注释分区逐字搬进各个 Check*Rules
// （见 QcRuleEngineCheck*.cpp）——判定顺序、阈值逻辑、文案、字段映射一字未改。
// 这里的前缀路由是规则「成员资格」的唯一判定点：分类函数假定 rule.id 属于本类。
// 注意分支顺序不可调换（video.color. 必须排在 video. 之前）。
std::vector<model::DiagnosticIssue> QcRuleEngine::CheckRule(const model::QcRule& rule,
                                                            const model::AnalysisResult& result) const {
    const detail::IssueFactory make_issue{rule};
    const std::string& id = rule.id;
    if (id.rfind("container.mp4.", 0) == 0)
        return detail::CheckMp4ContainerRules(rule, result, make_issue);
    // 容器体检（AVI/FLV/ASF/OGG/MKV/MXF/MPEG-PS）走各自的事实摘要，同样必须排在 container. 兜底之前。
    if (id.rfind("container.avi.", 0) == 0)
        return detail::CheckAviContainerRules(rule, result, make_issue);
    if (id.rfind("container.flv.", 0) == 0)
        return detail::CheckFlvContainerRules(rule, result, make_issue);
    if (id.rfind("container.asf.", 0) == 0)
        return detail::CheckAsfContainerRules(rule, result, make_issue);
    if (id.rfind("container.ogg.", 0) == 0)
        return detail::CheckOggContainerRules(rule, result, make_issue);
    if (id.rfind("container.mkv.", 0) == 0)
        return detail::CheckMkvContainerRules(rule, result, make_issue);
    if (id.rfind("container.mxf.", 0) == 0)
        return detail::CheckMxfContainerRules(rule, result, make_issue);
    if (id.rfind("container.ps.", 0) == 0)
        return detail::CheckPsContainerRules(rule, result, make_issue);
    // 纯音频容器：同样走各自的事实摘要，必须排在 container. 兜底之前。
    if (id.rfind("container.wav.", 0) == 0)
        return detail::CheckWavContainerRules(rule, result, make_issue);
    if (id.rfind("container.flac.", 0) == 0)
        return detail::CheckFlacContainerRules(rule, result, make_issue);
    if (id.rfind("container.mpeg_audio.", 0) == 0)
        return detail::CheckMpegAudioContainerRules(rule, result, make_issue);
    if (id.rfind("container.aiff.", 0) == 0)
        return detail::CheckAiffContainerRules(rule, result, make_issue);
    if (id.rfind("container.caf.", 0) == 0)
        return detail::CheckCafContainerRules(rule, result, make_issue);
    // 注意顺序：container.ts. 必须排在下面那条 container. 兜底之前，
    // 否则会被 CheckContainerRules 抢走（它对不认识的 id 直接返回空，规则静默失效）。
    if (id.rfind("container.ts.", 0) == 0)
        return detail::CheckTsTransportRules(rule, result, make_issue);
    if (id.rfind("container.hls.", 0) == 0 || id.rfind("container.dash.", 0) == 0 ||
        id.rfind("container.streaming.", 0) == 0)
        return detail::CheckStreamingContainerRules(rule, result, make_issue);
    if (id.rfind("container.", 0) == 0)
        return detail::CheckContainerRules(rule, result, make_issue);
    if (id.rfind("video.color.", 0) == 0)
        return detail::CheckColorHdrRules(rule, result, make_issue);
    // 视觉画质 QC 的规则与视频规则同 TU（都是"画面"层结论），前缀独开 visual.：
    // 这一维度需要完整解码视频，与 video.* 的元数据口径不是一回事。
    if (id.rfind("visual.", 0) == 0)
        return detail::CheckVideoRules(rule, result, make_issue);
    if (id.rfind("video.", 0) == 0)
        return detail::CheckVideoRules(rule, result, make_issue);
    if (id.rfind("timing.", 0) == 0)
        return detail::CheckVideoRules(rule, result, make_issue); // timing.dts_missing 与视频同 TU
    if (id.rfind("audio.", 0) == 0)
        return detail::CheckAudioRules(rule, result, make_issue);
    if (id.rfind("subtitle.", 0) == 0)
        return detail::CheckSubtitleRules(rule, result, make_issue);
    if (id.rfind("timecode.", 0) == 0 || id.rfind("chapter.", 0) == 0)
        return detail::CheckTimecodeChapterRules(rule, result, make_issue);
    if (id.rfind("scte35.", 0) == 0)
        return detail::CheckScte35Rules(rule, result, make_issue);
    return {};
}

} // namespace qc
} // namespace videoeye