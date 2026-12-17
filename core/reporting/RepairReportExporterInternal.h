#pragma once

// 修复报告导出（JSON / TXT / HTML）的跨编译单元共享声明。
//
// 拆分原因：RepairReportExporter.cpp 原本 1606 行 / 92KB，JSON builder、TXT 章节
// 拼装、HTML 渲染与落盘入口全在一个 TU 里，改一条报告文案就要重编整份实现。
// 现在按输出格式拆成：
//   * RepairReportExporter.cpp      WriteAll 落盘入口（父目录 / 三种格式各写一份）
//   * RepairReportExporterJson.cpp  JSON builder 与 BuildResultJson
//   * RepairReportExporterText.cpp  TXT 章节视图（BuildSections）与 BuildTextReport
//   * RepairReportExporterHtml.cpp  HTML 渲染（BuildSections 复用同一份视图）
//
// 输出字节保持不变 —— 拆分只搬代码，不碰字段、顺序与文案。
// 声明放在 detail 命名空间，仅报告层内部可见，不进入对外 API。

#include <string>
#include <utility>
#include <vector>

#include "core/domain/model/RepairTypes.h"
#include "infrastructure/serialization/Json.h"

namespace videoeye {
namespace reporting {
namespace detail {

// ---- R13：统一的报告视图模型 ----
//
// 以前 JSON / TXT / HTML 各写各的：TXT 和 HTML 只遍历诊断阶段 findings，
// 结果级的 residual_findings（修复/验证后才发现的内容缺失、损坏帧、参考段风险）
// 只有 JSON 有；HTML 还少了保真度限制与执行明细。现在三种格式都从同一个
// sections 视图渲染，任何一条残留问题都不会在人类可读报告里凭空消失。
struct ReportSection {
    std::string title;
    std::vector<std::pair<std::string, std::string>> rows;
    std::vector<std::string> items;
};

// ---- RepairReportExporterJson.cpp ----
JsonValue BuildResultJson(const model::RepairResult& result);

// ---- RepairReportExporterText.cpp ----
std::vector<ReportSection> BuildSections(const model::RepairResult& result);
std::string BuildTextReport(const model::RepairResult& result);

// ---- RepairReportExporterHtml.cpp ----
std::string BuildHtmlReport(const model::RepairResult& result);

} // namespace detail
} // namespace reporting
} // namespace videoeye
