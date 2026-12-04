#pragma once

#include <string>
#include <vector>

#include "core/domain/model/DiagnosticIssue.h"

namespace videoeye {
namespace model {

// 规则判定方式
enum class QcRuleOp {
    MaxExceeded, // 实测值 > threshold 时触发（上限类）
    MinBelow,    // 实测值 < threshold 时触发（下限类）
    NonZero      // 实测值 != 0 时触发（存在性/计数类）
};

const char* ToString(QcRuleOp op);

// 一条质量检查规则。阈值可在 UI 中调整，规则集可整体持久化（当前仅内存态）。
struct QcRule {
    std::string id;   // 稳定标识, 引擎按 id 匹配实现
    std::string name; // 展示名
    IssueCategory category = IssueCategory::Other;
    IssueSeverity severity = IssueSeverity::Warning;
    QcRuleOp op = QcRuleOp::MaxExceeded;
    double threshold = 0.0; // 阈值（单位见 unit）
    std::string unit;       // 阈值单位, 如 "s" / "kbps" / "%" / ""
    bool enabled = true;
    // 只提示、不计分。给"判据取决于用途而没有通用正确答案"的规则用：典型是响度目标
    // （广播 -23 LUFS / 短视频 -14 LUFS / 手机拍摄 -16 LUFS 都算合格）与是否需要音轨。
    // 与 severity 正交：严重度仍然描述"偏了多少"，但问题不进 ComputeQcScore。
    // 语义不同于 enabled=false：enabled 是"这项没查"，advisory 是"查到了，请人工判断"。
    bool advisory = false;
    std::string description; // 规则说明
    std::string suggestion;  // 命中后的修复建议
};

// 在规则集中按 id 查找（未找到返回 nullptr）
QcRule* FindQcRule(std::vector<QcRule>& rules, const std::string& id);
const QcRule* FindQcRule(const std::vector<QcRule>& rules, const std::string& id);

} // namespace model
} // namespace videoeye
