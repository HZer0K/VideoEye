#pragma once

// DefaultQcRules() 的分段实现（原 96KB / 1219 行的单函数字面量按主题拆开）。
//
// 拆分原因：229 条规则全写在一个函数里，改一条字幕规则也要重编整份规则表。
// 现在按"规则管什么"拆成五个编译单元：
//   * QcRuleDefaults.cpp           DefaultQcRules() 的调用顺序 + 规则装配器
//   * QcRuleDefaultsContainer.cpp  容器 / MPEG-TS / 老式容器 / MP4 / HLS / DASH
//   * QcRuleDefaultsVideo.cpp      码率 / GOP / 画质 / 色彩 / 视频 / 时间戳
//   * QcRuleDefaultsSubtitle.cpp   字幕 / 时码 / 章节 / 辅助数据 / 隐藏字幕
//   * QcRuleDefaultsAudio.cpp      音频基础项 / 响度 / 音频位流参数
//
// 分段函数必须按 DefaultQcRules() 里的调用顺序拼接：规则顺序就是 UI 展示顺序，
// 也是报告里同类条目的稳定次序。拆分只搬代码，规则 id / 阈值 / 文案逐字未动。
//
// 为什么音频有两段（AudioBasic / AudioQc）：原表里「音频」那两条基础规则写在
// 字幕小节之前，而响度与位流参数在最后。硬合并会改变规则顺序，只能按原位置分段。

#include <vector>

#include "core/qc/QcRuleDefaults.h"

namespace videoeye {
namespace qc {
namespace detail {

// 原 DefaultQcRules() 里 add 匿名函数的等价物：按同样的字段装配一条规则。
// 各分段 TU 用 `RuleSink add(rules);` 之后即可保持 add(...) 调用逐字不变。
class RuleSink {
public:
    explicit RuleSink(std::vector<model::QcRule>& rules) : rules_(rules) {
    }

    void operator()(const char* id, const char* name, model::IssueCategory category, model::IssueSeverity severity,
                    model::QcRuleOp op, double threshold, const char* unit, const char* desc, const char* suggestion);

private:
    std::vector<model::QcRule>& rules_;
};

void AppendContainerRules(std::vector<model::QcRule>& rules);
void AppendVideoRules(std::vector<model::QcRule>& rules);
void AppendTimingRules(std::vector<model::QcRule>& rules);
void AppendAudioBasicRules(std::vector<model::QcRule>& rules);
void AppendSubtitleRules(std::vector<model::QcRule>& rules);
void AppendAudioQcRules(std::vector<model::QcRule>& rules);

} // namespace detail
} // namespace qc
} // namespace videoeye
