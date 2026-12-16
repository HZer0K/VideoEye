#pragma once

// 报告章节的单一清单 —— 纯文本（PDF 正文复用同一份文本）与 HTML 共用。
//
// 背景：Text 与 Html 两个后端此前各自维护一份「该出哪些章节、按什么顺序、什么时候
// 省略」的判定。谁多一节谁少一节都不会编译报错，只能靠 test_qc_report_exporter 里
// 手写的 kSectionPairs 兜底；而那张表本身也会漏（历史上「流列表」「规则快照」在
// HTML / JSON 里存在了两三个版本，纯文本与 PDF 里一个字都没有）。
//
// 现在「有哪些章节 + 什么条件下出现 + 什么顺序」只有 PlanQcReportSections() 一处实现，
// 两个后端都按它迭代；章节名也从这里取。加一节 = 加枚举值 + 在 QcReportSectionTitle
// 里加一个 case，漏了会由告警门禁（-Wswitch）与本文件末尾的 static_assert 拦住。

#include <cstddef>
#include <vector>

#include "core/reporting/QcReportExporter.h"

namespace videoeye {
namespace reporting {

enum class QcReportSection {
    Summary = 0,
    Issues = 1,
    Coverage = 2,
    ParameterTimelines = 3,
    FrameOrder = 4,
    BitrateGop = 5,
    VisualQc = 6,
    Streams = 7,
    PerTrackAudio = 8,
    MainTrackAudio = 9,
    TransportStream = 10,
    SubtitleAux = 11,
    Comparison = 12,
    RuleSnapshot = 13,
};

// 枚举值个数（含第 0 项）。用于 static_assert 与「标题是否齐全」的遍历。
inline constexpr std::size_t kQcReportSectionCount = 14;

// 两种可读格式的章节名。同一个结论在两种格式里名字可以不同
// （HTML 用「总体结论」，纯文本用「汇总」），但必须来自这一张表。
struct QcReportSectionTitles {
    const char* text;
    const char* html;
};

const QcReportSectionTitles& QcReportSectionTitle(QcReportSection section);

// 这份 bundle 该出哪些章节、按什么顺序。纯文本（含 PDF 正文）与 HTML 共用，
// 因此「某节只在一端出现」在结构上不再可能。
std::vector<QcReportSection> PlanQcReportSections(const QcExportBundle& bundle);

} // namespace reporting
} // namespace videoeye
