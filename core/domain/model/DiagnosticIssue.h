#pragma once

#include <string>
#include <vector>

#include "core/domain/model/TimeRange.h"

namespace videoeye {
namespace model {

// 问题严重度
enum class IssueSeverity {
    Info,    // 提示: 不影响播放，供优化参考
    Warning, // 警告: 可能影响体验/兼容性
    Error,   // 错误: 明确不符合规范或会导致播放异常
    Critical // 致命: 文件基本不可用
};

// 问题类别（与侧边栏分析维度对齐）
enum class IssueCategory {
    Container, // 容器/封装
    Video,     // 视频编码与画面
    Audio,     // 音频编码与声道
    Timing,    // 时间戳/同步
    Bitrate,   // 码率
    Gop,       // GOP / 关键帧
    Metadata,  // 元数据/标签
    ColorHdr,  // 色彩与 HDR（primaries / transfer / matrix / range / bit depth / HDR 元数据）
    Other
};

const char* ToString(IssueSeverity severity);
const char* ToString(IssueCategory category);

// 单条诊断问题。规则引擎的唯一输出单元，UI 表格与报告导出都基于此结构。
struct DiagnosticIssue {
    std::string rule_id;    // 触发的规则 id，如 "video.gop.max_seconds"
    std::string title;      // 简短标题
    std::string detail;     // 详细说明（含实测值/阈值）
    std::string suggestion; // 修复建议
    IssueSeverity severity = IssueSeverity::Info;
    IssueCategory category = IssueCategory::Other;
    TimeRange range;           // 发生位置（全局问题用 TimeRange::Global()）
    int stream_index = -1;     // 关联流（-1 表示文件级）
    double metric_value = 0.0; // 实测值
    double threshold = 0.0;    // 触发阈值
    int occurrence_count = 1;  // 同类问题合并后的出现次数

    // 不计分（待复核 / 仅供参考的线索）。
    //
    // 与 severity 正交：severity 是"问题有多严重"，advisory 是"这个问题能不能
    // 直接计入结论"。无参考的启发式判定（模糊/曝光/色偏/花屏）在正常素材上误报率
    // 17%~59%（150 个样本实测），即使标成 Info，每条 1 分也会把 20 段待复核的
    // 合法素材压到 80 分。所以这类条目落成 advisory：照样列进问题清单与导出，
    // 但 ComputeQcScore 跳过它，结论不受影响。
    bool advisory = false;

    bool IsGlobal() const {
        return range.IsGlobal();
    }
    std::string SeverityText() const {
        return ToString(severity);
    }
    std::string CategoryText() const {
        return ToString(category);
    }
};

} // namespace model
} // namespace videoeye
