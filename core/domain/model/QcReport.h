#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/domain/model/ColorHdrResult.h"
#include "core/domain/model/DiagnosticIssue.h"
#include "core/domain/model/DimensionStatus.h"
#include "core/domain/model/QcRule.h"

namespace videoeye {
namespace model {

// 必检项的覆盖状态。
//
// 为什么单独建模：规则引擎"跳过没跑的维度"是正确行为（不能凭空报缺陷），
// 但总评不能因此把"没查"读成"没问题" —— 快速模板关掉音频/画质 QC 后照样能
// 拿 100/100（通过），这份分数是不能拿去交付验收的。交付验收至少要能区分
// 这四种状态。
enum class QcCoverageState {
    Pass = 0, // 执行过且覆盖达标
    Partial,  // 执行过，但只覆盖了一部分（抽帧、解码失败、命中上限）
    Untested, // 没执行（选项关闭 / 没有可判定的输入）
    Failed,   // 执行了但失败
};

const char* ToString(QcCoverageState state);
// 稳定的机器可读码（JSON / CSV 用）：pass / partial / untested / failed。
// 中文文案只给人看，落盘字段不能跟着 UI 文案改。
const char* QcCoverageStateCode(QcCoverageState state);

// 一个必检维度的一行。
struct QcCoverageItem {
    AnalysisDimension dimension = AnalysisDimension::FileProbe;
    QcCoverageState state = QcCoverageState::Untested;
    double coverage_ratio = -1.0; // <0 = 没有覆盖率信息（总量未知）
    std::string reason;           // 未测/部分覆盖/失败的原因，可直接展示
};

// 质量检查报告：规则引擎的最终产物，也是报告导出的唯一输入。
struct QcReport {
    // 文件概要
    std::string file_path;
    std::string file_name;
    std::string container_format;
    double duration_seconds = 0.0;
    int64_t file_size_bytes = 0;
    int64_t overall_bitrate_bps = 0;
    int video_stream_count = 0;
    int audio_stream_count = 0;

    // 诊断结果
    std::vector<DiagnosticIssue> issues;
    std::vector<QcRule> rules; // 生成报告时使用的规则快照（含阈值）

    // 色彩与 HDR 元数据快照（报告的 "Color/HDR" 章节，见 core/analysis/quality/ColorHdrAnalyzer.h）
    model::ColorHdrAnalysis color_hdr;

    // 汇总
    double score = 100.0;     // 0..100，按问题严重度扣分
    std::string verdict;      // 通过 / 警告 / 不通过
    std::string generated_at; // 本地时间字符串
    double analysis_elapsed_ms = 0.0;
    bool completed = true; // false 表示分析被取消/失败，结果不完整
    bool partial = false;  // true 表示命中包数上限的抽样扫描，仅部分结果

    // ---- 必检项覆盖（交付验收口径）----
    // 只列出"这个文件本该检查"的维度：有视频流 -> 视觉画质 QC；有音频流 -> 音频 QC。
    // 其余维度（容器/码率/色彩…）由各自的 DimensionStatus 说明，不重复进这张表。
    // 维度表缺失（旧结果 / 手工构造）时本表为空、coverage_complete=true，保持旧结论。
    std::vector<QcCoverageItem> coverage;
    bool coverage_complete = true;
    // 一行摘要（"必检项：画质 QC 未测（…）；音频 QC 部分覆盖 62%"），导出与 UI 直接用
    std::string coverage_note;

    int CountBySeverity(IssueSeverity severity) const;
    int CountByCategory(IssueCategory category) const;
    bool HasBlockingIssue() const; // 存在 Error/Critical
    bool HasCoverageGap() const;   // 存在未测/部分覆盖/失败的必检项
};

// 按严重度扣分计算 0..100 的评分（Critical -30 / Error -12 / Warning -5 / Info -1）
double ComputeQcScore(const std::vector<DiagnosticIssue>& issues);

// 评分 -> 结论文案（>=90 通过, >=70 警告, 否则不通过）
std::string ComputeQcVerdict(double score);

// 带严重度优先级的结论。分数扣不掉"问题有多严重"这件事：Critical 只扣 30 分，
// 一条 Critical 的素材分数照样落在"警告"档，结论与严重度脱钩。所以：
//   * 有 Critical  -> 直接"不通过"
//   * 有 Error     -> 结论封顶到"警告"（宁可虚高，也不让 Error 显得"通过"）
//   * 都没有       -> 按分数结论
std::string ComputeQcVerdict(double score, bool has_critical, bool has_error);

// 当前本地时间字符串 "YYYY-MM-DD HH:MM:SS"
std::string CurrentTimestampString();

} // namespace model
} // namespace videoeye
