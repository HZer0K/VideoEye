#include "core/qc/QcRuleDefaults.h"

#include "core/qc/QcRuleDefaultsInternal.h"

namespace videoeye {
namespace qc {

// 规则表的字段全是值类型；"查什么/阈值多少/建议怎么写"属于 QC 策略，
// 因此规则集实现留在 QC 层，domain 只保留 QcRule 这个值类型。
//
// 229 条规则按主题拆到 QcRuleDefaults{Container,Video,Subtitle,Audio}.cpp，
// 下面的调用顺序 = 原单函数里的书写顺序，也就是规则的展示顺序，不能调整：
// 「音频」小节那两条基础规则在原表里排在字幕小节之前，所以音频分成两段调用。

using namespace model;

namespace detail {

void RuleSink::operator()(const char* id, const char* name, IssueCategory category, IssueSeverity severity, QcRuleOp op,
                          double threshold, const char* unit, const char* desc, const char* suggestion) {
    QcRule rule;
    rule.id = id;
    rule.name = name;
    rule.category = category;
    rule.severity = severity;
    rule.op = op;
    rule.threshold = threshold;
    rule.unit = unit ? unit : "";
    rule.enabled = true;
    rule.description = desc ? desc : "";
    rule.suggestion = suggestion ? suggestion : "";
    rules_.push_back(std::move(rule));
}

} // namespace detail

std::vector<QcRule> DefaultQcRules() {
    std::vector<QcRule> rules;
    detail::AppendContainerRules(rules);
    detail::AppendVideoRules(rules);
    detail::AppendTimingRules(rules);
    detail::AppendAudioBasicRules(rules);
    detail::AppendSubtitleRules(rules);
    detail::AppendAudioQcRules(rules);
    return rules;
}

} // namespace qc
} // namespace videoeye
