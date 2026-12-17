#pragma once

// QcReportExporterJson 家族跨编译单元共享的 helper 与 builder 声明。
//
// 拆分原因：QcReportExporterJson.cpp 原本 1285 行 / 69KB，JSON 的各章节 builder
// 全挤在一个 TU 里，改一处指标字段就要重编整份报告实现。现在按职责拆成：
//   * QcReportExporterJson.cpp        入口（单文件 / 对比 / 批量汇总）+ 小对象 builder
//   * QcReportExporterJsonAnalysis.cpp 维度覆盖 / 参数时间线 / 帧序 / 音频 / 画质 / 字幕
//   * QcReportExporterJsonMetrics.cpp  metrics 大对象（码率 / GOP / 响度 / 位流 / 色彩 / TS）
//
// 输出的 JSON 字节保持不变 —— 拆分只搬代码，不碰字段与顺序。
// 全部声明落在 detail 命名空间（与 QcReportExporterInternal.h 一致），
// 仅报告层内部可见，不进入对外 API。

#include <string>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/DiagnosticIssue.h"
#include "core/domain/model/QcReport.h"
#include "infrastructure/serialization/Json.h"

namespace videoeye {
namespace reporting {
namespace detail {

// 逐格式共用的小包装：把 C++ 值写成 JSON 值。inline 定义进头，多个 TU 不会 ODR 冲突。
inline JsonValue JNumber(double value) {
    return JsonValue(value);
}

inline JsonValue JText(const std::string& text) {
    return JsonValue(text);
}

// ---- QcReportExporterJsonAnalysis.cpp ----
JsonValue BuildDimensionsArray(const model::AnalysisResult& result);
JsonValue BuildParameterTimelinesArray(const model::AnalysisResult& result);
JsonValue BuildFrameOrdersArray(const model::AnalysisResult& result);
JsonValue BuildAudioQcStreamsArray(const model::AnalysisResult& result);
JsonValue BuildVisualQcObject(const model::AnalysisResult& result);
JsonValue BuildSubtitleAuxObject(const model::AnalysisResult& result);

// ---- QcReportExporterJsonMetrics.cpp ----
JsonValue BuildMetricsObject(const model::AnalysisResult& result);

} // namespace detail
} // namespace reporting
} // namespace videoeye
