#include "core/domain/model/QcReport.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>

namespace videoeye {
namespace model {

int QcReport::CountBySeverity(IssueSeverity severity) const {
    int count = 0;
    for (const auto& issue : issues) {
        if (issue.severity == severity)
            ++count;
    }
    return count;
}

int QcReport::CountByCategory(IssueCategory category) const {
    int count = 0;
    for (const auto& issue : issues) {
        if (issue.category == category)
            ++count;
    }
    return count;
}

bool QcReport::HasBlockingIssue() const {
    return std::any_of(issues.begin(), issues.end(), [](const DiagnosticIssue& issue) {
        return issue.severity == IssueSeverity::Error || issue.severity == IssueSeverity::Critical;
    });
}

bool QcReport::HasCoverageGap() const {
    return std::any_of(coverage.begin(), coverage.end(),
                       [](const QcCoverageItem& item) { return item.state != QcCoverageState::Pass; });
}

const char* ToString(QcCoverageState state) {
    switch (state) {
    case QcCoverageState::Pass:
        return "通过";
    case QcCoverageState::Partial:
        return "部分覆盖";
    case QcCoverageState::Untested:
        return "未测";
    case QcCoverageState::Failed:
        return "失败";
    }
    return "未测";
}

const char* QcCoverageStateCode(QcCoverageState state) {
    switch (state) {
    case QcCoverageState::Pass:
        return "pass";
    case QcCoverageState::Partial:
        return "partial";
    case QcCoverageState::Untested:
        return "untested";
    case QcCoverageState::Failed:
        return "failed";
    }
    return "untested";
}

double ComputeQcScore(const std::vector<DiagnosticIssue>& issues) {
    double penalty = 0.0;
    for (const auto& issue : issues) {
        // 参考性条目（待复核线索）不参与扣分：它们的作用是让人去复核，
        // 而不是替代复核。详见 DiagnosticIssue::advisory。
        if (issue.advisory)
            continue;
        switch (issue.severity) {
        case IssueSeverity::Critical:
            penalty += 30.0;
            break;
        case IssueSeverity::Error:
            penalty += 12.0;
            break;
        case IssueSeverity::Warning:
            penalty += 5.0;
            break;
        case IssueSeverity::Info:
            penalty += 1.0;
            break;
        }
    }
    const double score = 100.0 - penalty;
    return (score < 0.0) ? 0.0 : score;
}

std::string ComputeQcVerdict(double score) {
    if (score >= 90.0)
        return "通过";
    if (score >= 70.0)
        return "警告";
    return "不通过";
}

std::string ComputeQcVerdict(double score, bool has_critical, bool has_error) {
    if (has_critical)
        return "不通过";
    const std::string verdict = ComputeQcVerdict(score);
    // Error 不允许被判成"通过"，往下降一档即可（分数本来也不会到 Critical 那种程度）
    if (has_error && verdict == "通过")
        return "警告";
    return verdict;
}

std::string CurrentTimestampString() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm_now{};
#if defined(_WIN32)
    localtime_s(&tm_now, &now);
#else
    localtime_r(&now, &tm_now);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1,
                  tm_now.tm_mday, tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    return std::string(buf);
}

} // namespace model
} // namespace videoeye
