#include "core/reporting/RepairReportExporter.h"

#include "core/reporting/QcReportExporterInternal.h"
#include "core/reporting/RepairReportExporterInternal.h"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace videoeye {
namespace reporting {
namespace detail {

namespace {

// TXT / HTML 里的秒数统一三位小数，避免不同格式把同一个实测值显示成不同精度。
std::string FixedSeconds(double value) {
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return std::string(buffer);
}

std::string LocationText(const model::DamageLocation& location) {
    std::ostringstream out;
    if (location.bytes.has_value()) {
        out << "bytes [" << location.bytes->begin << ", ";
        if (location.bytes->known_end)
            out << location.bytes->end;
        else
            out << "?";
        out << ")";
    }
    if (location.track_id.has_value())
        out << " track=" << *location.track_id;
    if (location.stream_index.has_value())
        out << " stream=" << *location.stream_index;
    if (location.sample_ordinal.has_value())
        out << " sample#" << *location.sample_ordinal;
    if (location.item_count.has_value())
        out << " count=" << *location.item_count;
    if (location.estimated_seconds.has_value())
        out << " est=" << detail::Fixed(*location.estimated_seconds, 3) << "s";
    if (!location.structure_path.empty())
        out << " path=" << location.structure_path;
    return out.str();
}

std::string FindingLine(const model::DamageFinding& finding) {
    std::ostringstream line;
    line << finding.code << " [" << model::ToString(finding.layer) << "/" << model::ToString(finding.severity) << "] "
         << finding.evidence;
    const std::string location = LocationText(finding.location);
    if (!location.empty())
        line << " @ " << location;
    for (const auto& limitation : finding.limitations)
        line << " | 限制: " << limitation;
    return line.str();
}

} // namespace

std::vector<ReportSection> BuildSections(const model::RepairResult& result) {
    std::vector<ReportSection> sections;

    ReportSection conclusion;
    conclusion.title = "结论";
    conclusion.rows.emplace_back("状态", std::string(model::DisplayName(result.status)) + " (" +
                                             model::ToString(result.status) + ")");
    conclusion.rows.emplace_back("摘要", result.summary);
    if (!result.error.empty())
        conclusion.rows.emplace_back("错误", result.error);
    conclusion.rows.emplace_back("产物", result.output_path.empty() ? "（未发布）" : result.output_path);
    conclusion.rows.emplace_back("产物容器", result.output_container.empty() ? "（未知）" : result.output_container);
    conclusion.rows.emplace_back("已发布", result.output_published ? "yes" : "no");
    conclusion.rows.emplace_back("验证等级", model::DisplayName(result.verification.level));
    conclusion.rows.emplace_back("逐轨验证条数", std::to_string(result.verification.per_track.size()));
    conclusion.rows.emplace_back("残留问题条数", std::to_string(result.residual_findings.size()));

    // 四项结论：避免用单一"修复成功"掩盖内容、时间轴与画质三方面的差异。
    conclusion.rows.emplace_back("播放验证", std::string(model::ToString(result.verification.status)) +
                                                 (result.verification.structure_only ? "（仅结构验证，尚未验证播放）"
                                                                                     : "（已做播放 / 解码验证）"));
    conclusion.rows.emplace_back(
        "内容保留", result.fidelity.content_completeness +
                        (result.fidelity.original_content_recovery_ratio.has_value()
                             ? "（恢复比例 " + FixedSeconds(*result.fidelity.original_content_recovery_ratio) + "）"
                             : "（恢复比例未量化）"));
    conclusion.rows.emplace_back(
        "时间轴变化", result.fidelity.timeline_status + " — " +
                          (result.fidelity.timeline_note.empty() ? "无记录" : result.fidelity.timeline_note));
    conclusion.rows.emplace_back("画质风险", (result.fidelity.video_reencoded || result.fidelity.audio_reencoded
                                                  ? "存在重编码；画质风险需人工复核"
                                                  : "保码流重建；未观察到编码层损坏证据不等于无失真") +
                                                 std::string("（感知保真度: ") + result.fidelity.perceptual_fidelity +
                                                 "）");
    sections.push_back(std::move(conclusion));

    ReportSection input;
    input.title = "输入与快照";
    input.rows.emplace_back("源路径", result.input.path);
    input.rows.emplace_back("源大小", std::to_string(result.input.size_bytes) + " bytes");
    input.rows.emplace_back("源签名", result.input.signature.empty() ? "unknown" : result.input.signature);
    input.rows.emplace_back("源内容摘要", result.input.content_hash.empty()
                                              ? "unavailable"
                                              : result.input.content_hash + " (" + result.input.hash_method + ")");
    if (result.reference_snapshot_valid) {
        input.rows.emplace_back("参考路径", result.reference_input.path);
        input.rows.emplace_back("参考内容摘要", result.reference_input.content_hash.empty()
                                                    ? "unavailable"
                                                    : result.reference_input.content_hash + " (" +
                                                          result.reference_input.hash_method + ")");
    }
    input.rows.emplace_back("发布前核对方法", result.input_check_method);
    sections.push_back(std::move(input));

    ReportSection diagnosis;
    diagnosis.title = "诊断";
    for (const auto& check : result.diagnosis.checks)
        diagnosis.items.push_back("[" + std::string(model::ToString(check.status)) + "] " + check.name + " — " +
                                  check.detail);
    for (const auto& finding : result.diagnosis.findings)
        diagnosis.items.push_back(FindingLine(finding));
    diagnosis.items.push_back("覆盖: bytes=" + std::to_string(result.diagnosis.coverage.bytes_scanned) +
                              " packets=" + std::to_string(result.diagnosis.coverage.packets_scanned) +
                              " reached_eof=" + (result.diagnosis.coverage.reached_eof ? "yes" : "no"));
    for (const auto& expected : result.diagnosis.expected_tracks)
        diagnosis.items.push_back("源侧样本数基线: 轨道 " + std::to_string(expected.track_id) + "=" +
                                  std::to_string(expected.sample_count) + " (" + expected.provenance + ")");
    for (const auto& track : result.diagnosis.track_salvage)
        diagnosis.items.push_back("逐轨可抢救证据: 轨道 " + std::to_string(track.track_id) + " (" + track.kind + ") " +
                                  (track.salvageable ? "可用" : "不可用") + " — " + track.evidence);
    for (const auto& reason : result.diagnosis.blocking_reasons)
        diagnosis.items.push_back("能力阻断: " + reason);
    for (const auto& limitation : result.diagnosis.coverage.limitations)
        diagnosis.items.push_back("覆盖限制: " + limitation);
    sections.push_back(std::move(diagnosis));

    // 命中才输出的边界契约：支持程度 / 已覆盖 / 未覆盖 / 前提 / 不可恢复范围 /
    // 时间轴变化 / 质量风险逐条可见，三种格式都从这一份 sections 视图渲染。
    if (!result.diagnosis.capability_boundaries.empty()) {
        ReportSection boundaries;
        // 标题不再写「未实现」：三条能力现在都有受限实现，标题这么写会先把读者带偏。
        boundaries.title = "恢复能力边界（本次命中）";
        boundaries.rows.emplace_back("命中条数", std::to_string(result.diagnosis.capability_boundaries.size()));
        boundaries.rows.emplace_back("状态口径", "状态词描述本版本对这项能力的实现程度，不代表本次运行是否生效；"
                                                 "本次生效情况看规划层的策略状态与命中证据");
        for (const auto& boundary : result.diagnosis.capability_boundaries) {
            std::string triggers;
            for (const auto& code : boundary.trigger_findings) {
                if (!triggers.empty())
                    triggers += ", ";
                triggers += code;
            }
            boundaries.items.push_back(boundary.code + " [" +
                                       (boundary.status_label.empty() ? boundary.status : boundary.status_label) +
                                       "] 触发证据: " + (triggers.empty() ? "（无）" : triggers));
            boundaries.items.push_back("  支持程度: " + (boundary.status_headline.empty()
                                                             ? std::string("（未提供支持程度说明，不能据此判断做到哪）")
                                                             : boundary.status_headline));
            for (const auto& item : boundary.covered_scope)
                boundaries.items.push_back("  已覆盖范围: " + item);
            for (const auto& item : boundary.not_covered_scope)
                boundaries.items.push_back("  未覆盖范围: " + item);
            for (const auto& item : boundary.preconditions)
                boundaries.items.push_back("  前提: " + item);
            for (const auto& item : boundary.unrecoverable_scope)
                boundaries.items.push_back("  不可恢复范围: " + item);
            boundaries.items.push_back("  时间轴变化: " + boundary.timeline_impact);
            for (const auto& item : boundary.quality_risks)
                boundaries.items.push_back("  质量风险: " + item);
            boundaries.items.push_back("  判定依据: " + boundary.evidence);
        }
        sections.push_back(std::move(boundaries));
    }

    // 切片 L：「本次明确未恢复项」章节恒定输出。三种未测量/零命中态都要显式
    // 出行 —— 空章节被默认读成「没有问题」正是错误结论率红线禁止的。
    ReportSection declared;
    declared.title = "本次明确未恢复项";
    const auto& exclusions = result.declared_exclusions;
    if (!exclusions.available) {
        declared.rows.emplace_back("评估状态", "未评估");
        declared.rows.emplace_back("未评估原因", exclusions.unavailable_reason.empty() ? "（未记录）"
                                                                                       : exclusions.unavailable_reason);
        declared.items.push_back("未评估不等于没有明确未恢复项；本次结论层不完整");
    } else {
        declared.rows.emplace_back("评估状态", "已评估");
        declared.rows.emplace_back("命中条数", std::to_string(exclusions.items.size()));
        if (exclusions.items.empty())
            declared.rows.emplace_back("本次结论", "本次未触发任何明确未恢复项");
        for (const auto& item : exclusions.items) {
            declared.items.push_back(item.code + " [" + item.status + "] " + item.title +
                                     " — 适用: " + item.applies_to);
            for (const auto& fact : item.trigger_facts)
                declared.items.push_back("  触发事实: " + fact);
            declared.items.push_back("  对产物的影响: " + item.consequence);
            declared.items.push_back("  依据: " + item.evidence);
        }
    }
    for (const auto& limitation : exclusions.limitations)
        declared.items.push_back("清单限制: " + limitation);
    sections.push_back(std::move(declared));

    ReportSection execution;
    execution.title = "方案与执行";
    for (const auto& action : result.plan.actions) {
        std::string line = std::string(model::ToString(action.action)) + " (" + model::DisplayName(action.action) +
                           ") " + (action.available ? "可用" : "不可用: " + action.unavailable_reason);
        if (!action.capability_boundary.empty())
            line += " [边界契约: " + action.capability_boundary + "]";
        execution.items.push_back(line);
    }
    for (const auto& action : result.executions) {
        execution.items.push_back(
            std::string("执行 ") + model::ToString(action.action) + ": attempted=" + (action.attempted ? "yes" : "no") +
            " succeeded=" + (action.succeeded ? "yes" : "no") + " packets=" + std::to_string(action.packets_written) +
            " bytes=" + std::to_string(action.bytes_written));
        if (!action.detail.empty())
            execution.items.push_back("  " + action.detail);
    }
    sections.push_back(std::move(execution));

    // 恢复区间与时间轴：必须让读者看到"保留了哪些区间、改动了哪些时间"，而不是只看一个总时长。
    ReportSection recovery;
    recovery.title = "恢复区间与时间轴";
    recovery.rows.emplace_back("恢复区间数量", std::to_string(result.recovered_segments.size()));
    recovery.rows.emplace_back("样本层实测样本数", result.sample_ledger.available
                                                       ? std::to_string(result.sample_ledger.total_samples)
                                                       : "未接入");
    if (result.sample_ledger.available) {
        std::ostringstream ledger_line;
        ledger_line << "样本账本: 全量 " << result.sample_ledger.total_samples << " 个样本 / "
                    << result.sample_ledger.total_bytes << " 字节；明细保留 " << result.sample_ledger.retained_detail
                    << " 条";
        if (result.sample_ledger.detail_truncated)
            ledger_line << "（缓存达上限，聚合计数仍为全量实测值）";
        recovery.items.push_back(ledger_line.str());
        for (const auto& problem : result.sample_conservation_problems)
            recovery.items.push_back("样本守恒不一致: " + problem);
    }
    // 参考样片辅助重建：借了哪些解码配置、布局线索如何在损坏文件里自证、
    // 时基有没有独立证据。三格式同一结论，不能只在 JSON 里说明。
    if (result.reference_assist.used) {
        const model::RepairReferenceAssist& assist = result.reference_assist;
        recovery.rows.emplace_back("参考样片辅助重建",
                                   assist.reference_name + "（兼容性 " + assist.compatibility + "）");
        recovery.rows.emplace_back("借用的参数 / 布局线索", std::to_string(assist.borrowed_parameters.size()) + " 项");
        recovery.items.push_back("参考样片核验: " + assist.compatibility_reason);
        for (const auto& text : assist.borrowed_parameters)
            recovery.items.push_back("借用: " + text);
        if (!assist.layout_evidence.empty())
            recovery.items.push_back("源侧布局核验: " + assist.layout_evidence);
        if (!assist.timescale_check.empty())
            recovery.items.push_back("时基核对: " + assist.timescale_check);
        for (const auto& text : assist.limitations)
            recovery.items.push_back("限制: " + text);
    }
    // 显示顺序（切片 E）：只有真做过测量才出行；没做过不能默认"顺序没问题"。
    if (result.display_order.analyzed) {
        const model::RepairDisplayOrderSummary& order = result.display_order;
        if (order.available) {
            const std::string source = order.order_source.empty() ? std::string("poc") : order.order_source;
            recovery.rows.emplace_back("显示顺序", order.confidence + "（顺序值来源 " + source + "）");
            recovery.rows.emplace_back("随机接入点分段 / 重排帧数", std::to_string(order.rap_segments) + " 段 / " +
                                                                        std::to_string(order.reordered_frames) +
                                                                        " 帧（最大 " +
                                                                        std::to_string(order.max_reorder) + " 帧）");
            recovery.rows.emplace_back("合成时间偏移 (ctts)",
                                       order.ctts_written ? "已写入" : (order.ctts_required ? "应写但未写" : "不需要"));
            recovery.items.push_back("显示顺序依据: " + order.basis);
            recovery.items.push_back("帧时长证据: " + order.duration_source + "（timescale " +
                                     std::to_string(order.timescale) + "，每帧 " + std::to_string(order.sample_delta) +
                                     " tick）");
            if (order.truncated)
                recovery.items.push_back("显示顺序明细达到上限: 实测 " + std::to_string(order.frames_observed) +
                                         " 帧，参与排序 " + std::to_string(order.frames) + " 帧");
        } else {
            recovery.items.push_back("显示顺序未推导: " + order.unavailable_reason);
        }
        for (const auto& text : order.limitations)
            recovery.items.push_back("显示顺序限制: " + text);
    } else {
        // 切片 K：「没做过测量」也必须出行。整节静默省略时，读者无从区分
        // 「测过且顺序没问题」与「本策略根本没测」，等于默认给了一个乐观结论。
        recovery.rows.emplace_back("显示顺序", "未测量（本次未做 POC 推导）");
        recovery.items.push_back("显示顺序结论: 未独立核验，不能据此断言显示序与源片一致");
        if (!result.display_order.unavailable_reason.empty())
            recovery.items.push_back("显示顺序未测量原因: " + result.display_order.unavailable_reason);
        for (const auto& text : result.display_order.limitations)
            recovery.items.push_back("显示顺序限制: " + text);
    }
    // 时基依据（切片 F）：报告里每一个"秒"都来自这里。mode=unknown 表示没拿到
    // 证据，必须显式写「未取得」，不能反过来说"时间轴没问题"，也不能整节省略。
    if (result.timeline_basis.mode != "unknown") {
        const model::RepairTimelineBasis& basis = result.timeline_basis;
        std::string mode_text = basis.mode;
        if (basis.mode == "vui_timing")
            mode_text = "SPS VUI timing_info";
        else if (basis.mode == "user_input")
            mode_text = "用户显式帧率";
        else if (basis.mode == "container_pts")
            mode_text = "容器时间戳";
        else if (basis.mode == "adts_sample_rate")
            mode_text = "ADTS 采样率";
        else if (basis.mode == "reference_borrowed")
            mode_text = "参考样片时基（借用，源侧无独立证据）";
        else if (basis.mode == "reference_init_borrowed")
            mode_text = "参考初始化段时基（借用，源侧无独立时基证据）";
        else if (basis.mode == "synthesized_init_timescale")
            mode_text = "自建初始化段时基（源侧 sidx 声明，无原始 mdhd 可核对）";
        const bool has_rate = basis.frame_rate != "unknown";
        recovery.rows.emplace_back("时基依据", has_rate ? mode_text + "（" + basis.frame_rate + "）" : mode_text);
        if (basis.mode == "reference_borrowed") {
            // 切片 M：借用时基不是「拿到了证据」，而是「证据来自另一份文件」。
            // 只写一行 mode 会让读者把「有依据」误读成「源片时间轴已核验」。
            recovery.rows.emplace_back("时基证据边界", "源侧 moov 已丢失，无独立时基证据");
            recovery.items.push_back("时基结论: 借用的时基不能作为源片时间轴的证据，逐帧时长与源片可能不同");
        } else if (basis.mode == "reference_init_borrowed") {
            // 切片 N：fMP4 缺初始化段这条路借的是 mdhd timescale 与解码配置，
            // 逐样本时长仍来自源侧 moof/trun —— 与 C/H/I 借 stts 不同，边界必须分开写，
            // 否则读者会把「样本表也是借的」当成事实（或反过来以为时基已核验）。
            recovery.rows.emplace_back(
                "时基证据边界", "源侧 moov 已丢失；mdhd timescale 借自参考初始化段，逐样本时长来自源侧 moof/trun");
            recovery.items.push_back("时基结论: tick → 秒的换算依赖借来的 timescale，未做源侧独立核验，"
                                     "秒数不能作为源片时间轴的证据");
        } else if (basis.mode == "synthesized_init_timescale") {
            // 切片 S：自建初始化段既不是「源容器时间戳」（源片没有 moov），也不是「借来的」
            // （那份 moov 是我们自己写的）。timescale 只能取源侧 sidx 声明，证据边界必须单列。
            recovery.rows.emplace_back(
                "时基证据边界",
                "源侧 moov 已丢失；mdhd timescale 由自建初始化段按源侧 sidx 声明选定，不是源容器直接给出");
            recovery.items.push_back("时基结论: 逐样本 tick 原样来自源侧 moof/trun，但 tick → 秒的换算依赖"
                                     "自建时基，未与源片原始 mdhd 核对（已丢失），秒数不能作为源片时间轴的独立证据");
        }
        recovery.rows.emplace_back("帧时长是否恒定", basis.constant ? "是" : "否（逐帧时长无证据）");
        if (basis.vfr_declared)
            recovery.rows.emplace_back("码流声明非恒定帧率", "是（fixed_frame_rate_flag=0，按名义帧率重建）");
        if (!basis.detail.empty())
            recovery.items.push_back("时基细节: " + basis.detail);
        for (const auto& text : basis.limitations)
            recovery.items.push_back("时基限制: " + text);
    } else {
        // 切片 K：S08 等按推定帧率重建的路径就是这一态。以前整节消失，
        // 读者只能从别处猜「时间轴大概没问题」——现在如实写明没有证据。
        const model::RepairTimelineBasis& basis = result.timeline_basis;
        recovery.rows.emplace_back("时基依据", "未取得源侧时基证据（unknown）");
        recovery.items.push_back("时基结论: 报告里的秒数不能作为源片时间轴的证据；本次未取得帧时长 / 帧率依据");
        if (!basis.detail.empty())
            recovery.items.push_back("时基细节: " + basis.detail);
        for (const auto& text : basis.limitations)
            recovery.items.push_back("时基限制: " + text);
    }
    // 只写「确实损失」的区间：没有跳段时一行都不出，避免空表被读成「检查过且无损」。
    recovery.rows.emplace_back("损失区间数量", std::to_string(result.lost_ranges.size()));
    for (const auto& lost : result.lost_ranges) {
        std::ostringstream line;
        line << "损失: 输入 " << FixedSeconds(lost.input_start_seconds) << "–" << FixedSeconds(lost.input_end_seconds)
             << "s（" << FixedSeconds(lost.DurationSeconds()) << "s，" << lost.reason << "，"
             << (lost.recoverable ? "有其它副本可恢复" : "无其它副本") << "） — " << lost.evidence;
        recovery.items.push_back(line.str());
    }
    // 逐轨覆盖（切片 G）：全局损失区间说不清「是哪条轨缺的」，这里按轨逐个交代。
    // available=false 必须出一行 —— 静默省略会被读成「逐轨都没有缺口」。
    if (!result.track_coverage.available) {
        // 有账本却没上抛覆盖，是「没统计」而不是「没有数据」。旧兜底无条件写
        // 「本次执行没有样本账本」，在 S08 这类路径上是实打实的错误结论。
        std::string reason = result.track_coverage.unavailable_reason;
        if (reason.empty())
            reason = result.sample_ledger.available ? "有样本账本但未产出逐轨覆盖统计" : "本次执行没有样本账本";
        recovery.rows.emplace_back("逐轨覆盖", "未接入（" + reason + "）");
    } else {
        if (!result.track_coverage.complete)
            recovery.items.push_back("逐轨覆盖只统计到已扫描前缀（本次执行未走到源末尾），不能读成整段没内容");
        if (result.track_coverage.common_span_known) {
            recovery.rows.emplace_back("音画共同覆盖", FixedSeconds(result.track_coverage.common_start_seconds) + "–" +
                                                           FixedSeconds(result.track_coverage.common_end_seconds) +
                                                           "s（" +
                                                           FixedSeconds(result.track_coverage.common_end_seconds -
                                                                        result.track_coverage.common_start_seconds) +
                                                           "s）");
        } else {
            recovery.rows.emplace_back("音画共同覆盖", "未知（" + result.track_coverage.common_span_note + "）");
        }
        for (const auto& track : result.track_coverage.tracks) {
            std::ostringstream line;
            line << "轨 " << track.output_stream_index << "（" << (track.kind.empty() ? "other" : track.kind);
            if (!track.codec.empty())
                line << " / " << track.codec;
            line << "）：" << track.samples << " 个样本";
            if (track.span_known) {
                line << "，覆盖 " << FixedSeconds(track.first_seconds) << "–" << FixedSeconds(track.last_seconds)
                     << "s";
            } else {
                // 下一行会单独报「多少个样本无时间戳未计入」，这里不重复写同一事实。
                line << "，覆盖区间未知";
            }
            if (track.samples_without_timestamp > 0)
                line << "；" << track.samples_without_timestamp << " 个样本无时间戳未计入";
            line << "；缺口 " << track.gap_count << " 段 / " << FixedSeconds(track.gap_seconds) << "s";
            if (track.typical_interval_seconds > 0.0)
                line << "（判据 ≥" << FixedSeconds(std::max(0.5, 3.0 * track.typical_interval_seconds))
                     << "s，典型间隔约 " << FixedSeconds(track.typical_interval_seconds) << "s）";
            if (track.gaps_truncated)
                line << "，明细超过上限只列前 " << track.gaps.size() << " 段";
            recovery.items.push_back(line.str());
            for (const auto& gap : track.gaps) {
                std::ostringstream detail;
                detail << "  缺口: " << FixedSeconds(gap.start_seconds) << "–" << FixedSeconds(gap.end_seconds) << "s（"
                       << FixedSeconds(gap.DurationSeconds()) << "s）";
                recovery.items.push_back(detail.str());
            }
        }
        for (const auto& text : result.track_coverage.limitations)
            recovery.items.push_back("逐轨覆盖限制: " + text);
    }
    if (result.recovered_segments.empty()) {
        recovery.items.push_back("未发生跳段恢复：产物由单一连续区段组成");
    } else {
        for (const auto& segment : result.recovered_segments) {
            std::ostringstream line;
            line << "段 " << segment.index << ": 输入 " << FixedSeconds(segment.input_start_seconds) << "–"
                 << FixedSeconds(segment.input_end_seconds) << "s → 产物 " << FixedSeconds(segment.output_start_seconds)
                 << "–" << FixedSeconds(segment.output_end_seconds) << "s，写入 " << segment.packets_written << " 包";
            if (segment.resumed_after_damage) {
                line << "（跳段恢复";
                if (segment.skipped_before_seconds > 0.0)
                    line << "，跳过 " << FixedSeconds(segment.skipped_before_seconds) << "s";
                line << "，恢复点来源: " << model::DisplayName(segment.recovery_evidence);
                if (!segment.recovery_point.empty())
                    line << "，" << segment.recovery_point;
                line << "）";
            }
            recovery.items.push_back(line.str());
        }
    }
    recovery.rows.emplace_back("时间轴修复状态", result.timeline_repair.status);
    recovery.rows.emplace_back("重写时间戳", std::to_string(result.timeline_repair.rewritten_timestamps) + "（重复 " +
                                                 std::to_string(result.timeline_repair.timestamp_duplicates) +
                                                 " / 回退 " +
                                                 std::to_string(result.timeline_repair.timestamp_regressions) + "）");
    recovery.rows.emplace_back("缺失时间戳", std::to_string(result.timeline_repair.missing_timestamps) + "（已合成 " +
                                                 std::to_string(result.timeline_repair.synthesized_timestamps) +
                                                 "，其余未伪造）");
    recovery.rows.emplace_back("缺口消除", (result.timeline_repair.gap_removed ? "yes" : "no") + std::string("（") +
                                               FixedSeconds(result.timeline_repair.removed_gap_seconds) + "s）");
    if (!result.timeline_repair.note.empty())
        recovery.rows.emplace_back("说明", result.timeline_repair.note);
    sections.push_back(std::move(recovery));

    ReportSection conservation;
    conservation.title = "逐轨样本守恒";
    if (result.track_conservation.empty()) {
        conservation.items.push_back("本次没有源侧逐轨声明基线（普通 MP4 路径），未做逐轨守恒判定");
    } else {
        for (const auto& record : result.track_conservation) {
            conservation.items.push_back(
                "轨道 " + std::to_string(record.track_id) + " (" + record.kind + ") 输出流#" +
                std::to_string(record.output_stream_index) + ": 声明 " + std::to_string(record.expected_samples) +
                " / 写入 " + std::to_string(record.packets_written) + "，关系=" + record.relation +
                "，判定=" + record.status + (record.note.empty() ? "" : "（" + record.note + "）"));
        }
    }
    sections.push_back(std::move(conservation));

    ReportSection verification;
    verification.title = "验证（" + std::string(model::DisplayName(result.verification.level)) + "）";
    verification.rows.emplace_back("状态", model::ToString(result.verification.status));
    verification.rows.emplace_back("证据", result.verification.evidence);
    verification.rows.emplace_back(
        "解码范围", result.verification.decode_scope.empty() ? "（未记录）" : result.verification.decode_scope);
    verification.rows.emplace_back("结构验证专用", result.verification.structure_only ? "yes（尚未验证播放）" : "no");
    verification.rows.emplace_back("帧统计", "解码 " + std::to_string(result.verification.decoded_frames) + " / 有效 " +
                                                 std::to_string(result.verification.valid_frames) + " / 损坏 " +
                                                 std::to_string(result.verification.corrupt_frames) + " / 错误恢复 " +
                                                 std::to_string(result.verification.error_recovery_frames) +
                                                 " / API 错误 " + std::to_string(result.verification.decode_errors));
    // R05：把「帧标记恒 0」显式写成能力证据，避免把 0 读成「画面干净」。
    const std::string marker_note =
        result.verification.frame_marker_evidence == "observed"
            ? "解码器确实给出帧级损坏标记"
            : (result.verification.frame_marker_evidence == "not_run" ? "未解码，不存在帧级证据"
                                                                      : "未观察到帧级标记，不能据此断言画面干净");
    verification.rows.emplace_back("帧标记证据", result.verification.frame_marker_evidence + "（带标记帧 " +
                                                     std::to_string(result.verification.marked_frames) + "；" +
                                                     marker_note + "）");
    for (const auto& limitation : result.verification.frame_marker_limitations)
        verification.items.push_back("帧标记限制: " + limitation);
    verification.rows.emplace_back("跳转", std::to_string(result.verification.seek_passes) + "/" +
                                               std::to_string(result.verification.seek_checks));
    verification.rows.emplace_back("时间轴实测",
                                   "源侧估算=" + FixedSeconds(result.verification.expected_duration_seconds) +
                                       "s / 产物实测=" + FixedSeconds(result.verification.observed_duration_seconds) +
                                       "s / 差值=" + FixedSeconds(result.verification.duration_delta_seconds) +
                                       "s / 可比对=" + (result.verification.timeline_comparable ? "yes" : "no") +
                                       " / 偏差超阈值=" + (result.verification.timeline_mismatch ? "yes" : "no"));
    verification.rows.emplace_back("音画同步",
                                   "状态=" + result.verification.av_sync_status +
                                       " / 首端偏移=" + FixedSeconds(result.verification.av_sync_start_delta_seconds) +
                                       "s / 尾端偏移=" + FixedSeconds(result.verification.av_sync_end_delta_seconds) +
                                       "s / 漂移=" + FixedSeconds(result.verification.av_sync_drift_seconds) + "s");
    for (const auto& track : result.verification.per_track)
        verification.items.push_back("逐轨 " + track.kind + "#" + std::to_string(track.output_stream_index) + " [" +
                                     model::ToString(track.status) + "] verified=" + (track.verified ? "yes" : "no") +
                                     " frames=" + std::to_string(track.frames) +
                                     " corrupt_packets=" + std::to_string(track.corrupt_packets) +
                                     " corrupt=" + std::to_string(track.corrupt_frames) + " — " + track.detail);
    for (const auto& check : result.verification.checks)
        verification.items.push_back("[" + std::string(model::ToString(check.status)) + "] " + check.name + " — " +
                                     check.detail);
    for (const auto& line : result.verification.timeline_checks)
        verification.items.push_back("时间轴实测: " + line);
    sections.push_back(std::move(verification));

    ReportSection residual;
    residual.title = "修复 / 验证后的残留问题";
    if (result.residual_findings.empty()) {
        residual.items.push_back("本次未记录到残留问题（注意：这不等于已证明无失真）");
    } else {
        for (const auto& finding : result.residual_findings)
            residual.items.push_back(FindingLine(finding));
    }
    sections.push_back(std::move(residual));

    ReportSection fidelity;
    fidelity.title = "保真度与已知限制";
    fidelity.rows.emplace_back("视频", model::ToString(result.fidelity.video));
    fidelity.rows.emplace_back("音频", model::ToString(result.fidelity.audio));
    fidelity.rows.emplace_back("内容完整性", result.fidelity.content_completeness);
    fidelity.rows.emplace_back("感知保真度", result.fidelity.perceptual_fidelity);
    // R03：三态展示。旧实现只看引擎是否主动重写时间戳，借用未经核验的参考时基时
    // 会写「时间轴改写: no」，把「无法判定」冒充成「已证明没变」。
    const std::string timeline_display = result.fidelity.timeline_status == "unchanged"
                                             ? "no（时基已核验且时长一致）"
                                             : (result.fidelity.timeline_status == "modified"
                                                    ? "yes（实测时长不符，播放速度可能已变）"
                                                    : (result.fidelity.timeline_status == "adjusted"
                                                           ? "yes（主动重写时间戳 / 合并缺口，片段内部速度未变）"
                                                           : "unknown（不能断言未改写）"));
    fidelity.rows.emplace_back("时间轴改写", timeline_display);
    fidelity.rows.emplace_back("时间轴结论", result.fidelity.timeline_status);
    fidelity.rows.emplace_back("时间轴说明", result.fidelity.timeline_note);
    fidelity.rows.emplace_back("参考段兼容性", result.fidelity.reference_compatibility);
    for (const auto& borrowed : result.fidelity.borrowed_parameters)
        fidelity.items.push_back("借用参数: " + borrowed);
    for (const auto& omitted : result.fidelity.omitted_items)
        fidelity.items.push_back("未保留: " + omitted);
    for (const auto& limitation : result.fidelity.limitations)
        fidelity.items.push_back("限制 / 未知项: " + limitation);
    // 切片 J：S08 的源侧属性结论与 JSON 的 fidelity.transcode 同源。非转码路径
    // 也必须明确写「未探测」，不能靠空表让读者以为没有损失。
    const model::RepairTranscodeFidelity& transcode = result.fidelity.transcode;
    fidelity.rows.emplace_back("转码保真探测", transcode.inspected ? "已实测（首帧 + 输入流）" : "未探测");
    // 切片 O：编码器行必须独立于「是否探测到首帧」—— 编码器打开过就是事实，
    // 而且这一行正是用来纠正旧版把 libx264 当既成事实的地方。
    if (!transcode.encoder_note.empty())
        fidelity.rows.emplace_back("重编码编码器", transcode.encoder_note);
    if (!transcode.profile_note.empty())
        fidelity.rows.emplace_back("重编码 profile", transcode.profile_note);
    if (transcode.av_start_offset_seconds.has_value()) {
        const double av_offset = *transcode.av_start_offset_seconds;
        fidelity.rows.emplace_back("音画起点差",
                                   FixedSeconds(av_offset) + " s（视频" + (av_offset >= 0.0 ? "较晚" : "较早") + "）");
    }
    if (!transcode.av_sync_note.empty())
        fidelity.rows.emplace_back("音画同步处理", transcode.av_sync_note);
    // 切片 T：轨级决策。汇总一行、逐轨一行一条 item，另加覆盖自证 ——
    // 「决策表 3 条 / 源侧流 4 条」必须显式写出来，不能让少掉的那条看起来像没事。
    if (!transcode.track_decision_summary.empty()) {
        fidelity.rows.emplace_back("轨道决策", transcode.track_decision_summary);
        if (transcode.track_decision_input_streams > 0 &&
            static_cast<int>(transcode.track_decisions.size()) != transcode.track_decision_input_streams) {
            fidelity.rows.emplace_back("轨道决策覆盖", "决策 " + std::to_string(transcode.track_decisions.size()) +
                                                           " 条 / 源侧 " +
                                                           std::to_string(transcode.track_decision_input_streams) +
                                                           " 条流 —— 不一致，未列出的轨不能当成已保留");
        }
        // drop 的轨已经在上面「未保留: …」里逐条列过（含同一条理由），这里不再重复；
        // 汇总数仍算在「轨道决策」行里，读者不会以为漏了什么。
        for (const auto& decision : transcode.track_decisions) {
            if (decision.action == "drop")
                continue;
            fidelity.items.push_back("轨道决策: " + decision.text);
        }
        if (!transcode.track_decision_note.empty())
            fidelity.items.push_back("轨道决策依据: " + transcode.track_decision_note);
    }
    // 切片 U：合成填补。只报「插了 N 帧」不够 —— 读者要能看出插在哪、以及
    // 那几处为什么没插。汇总一行、逐处一行，依据单独一条。
    {
        const model::RepairSyntheticFill& synthetic = result.fidelity.synthetic;
        if (!synthetic.summary.empty())
            fidelity.rows.emplace_back("合成填补", synthetic.summary);
        for (const auto& gap : synthetic.gaps)
            fidelity.items.push_back("合成填补: " + gap.text);
        if (!synthetic.note.empty())
            fidelity.items.push_back("合成填补依据: " + synthetic.note);
    }
    // 切片 W：音频合成填补逐轨一行（量纲与视频不同，不能合成一行报）。
    // 只在「这条轨真的被保留下来」时才有条目；没条目不等于源里没有音频空洞。
    for (const auto& fill : result.fidelity.synthetic_audio) {
        if (!fill.summary.empty())
            fidelity.rows.emplace_back("音频合成填补", fill.summary);
        for (const auto& gap : fill.gaps)
            fidelity.items.push_back("音频合成填补: " + gap.text);
        if (!fill.note.empty())
            fidelity.items.push_back("音频合成填补依据: " + fill.note);
    }
    if (!transcode.inspected) {
        fidelity.rows.emplace_back("源侧属性结论", "未探测，不能声称位深 / 色彩 / 旋转 / HDR 均已保留");
    } else {
        fidelity.rows.emplace_back("源像素格式 / 位深", transcode.source_pixel_format + " / " +
                                                            std::to_string(transcode.source_bit_depth) + " bit");
        fidelity.rows.emplace_back("输出像素格式 / 位深", transcode.output_pixel_format + " / " +
                                                              std::to_string(transcode.output_bit_depth) + " bit");
        fidelity.rows.emplace_back("源首帧分辨率", std::to_string(transcode.source_width) + "x" +
                                                       std::to_string(transcode.source_height));
        std::string tags;
        const auto append_tag = [&tags](const char* label, const std::string& value) {
            if (value.empty())
                return;
            if (!tags.empty())
                tags += "/";
            tags += label;
            tags += "=";
            tags += value;
        };
        append_tag("primaries", transcode.color_primaries);
        append_tag("transfer", transcode.color_transfer);
        append_tag("space", transcode.color_space);
        append_tag("range", transcode.color_range);
        append_tag("chroma_loc", transcode.chroma_location);
        fidelity.rows.emplace_back("色彩标记", tags.empty() ? "源未声明" : tags);
        fidelity.rows.emplace_back("像素宽高比",
                                   transcode.sample_aspect_ratio.empty() ? "未声明" : transcode.sample_aspect_ratio);
        // 方向 / HDR 两行的文案由修复层渲染（源侧事实 + 产物实测同源），
        // 报告层只决定「这行印不印」，不自己拼「已继承 / 未继承」。
        fidelity.rows.emplace_back("旋转 / 镜像矩阵",
                                   transcode.display_matrix_note.empty() ? "源未声明" : transcode.display_matrix_note);
        fidelity.rows.emplace_back("HDR 静态元数据",
                                   transcode.hdr_metadata_note.empty() ? "源未声明" : transcode.hdr_metadata_note);
        fidelity.rows.emplace_back("动态分辨率帧", std::to_string(transcode.resolution_changed_frames));
        std::string verdict;
        if (transcode.all_properties_preserved) {
            verdict = "实测可继承属性全部保留（重编码代际损失另计）";
        } else {
            verdict = "实测 " + std::to_string(transcode.lost_properties.size()) + " 项未保留";
            if (!transcode.unverified_properties.empty())
                verdict += "，" + std::to_string(transcode.unverified_properties.size()) + " 项未实测";
        }
        fidelity.rows.emplace_back("源侧属性结论", verdict);
        for (const auto& kept : transcode.preserved_properties)
            fidelity.items.push_back("转码属性已继承: " + kept);
        for (const auto& lost : transcode.lost_properties)
            fidelity.items.push_back("转码属性未保留: " + lost);
        for (const auto& unverified : transcode.unverified_properties)
            fidelity.items.push_back("转码属性未实测: " + unverified);
    }
    sections.push_back(std::move(fidelity));

    return sections;
}

std::string BuildTextReport(const model::RepairResult& result) {
    std::ostringstream out;
    out << "VideoEye 视频修复报告\n";
    out << "=====================\n";
    out << "结果 ID: " << result.result_id << "\n";
    out << "请求 ID: " << result.request_id << "\n";
    out << "生成时间: " << result.created_at_iso8601 << "\n";
    out << "FFmpeg: " << result.ffmpeg_version << "\n";
    for (const auto& section : BuildSections(result)) {
        out << "\n" << section.title << "\n";
        out << std::string(section.title.size(), '-') << "\n";
        for (const auto& row : section.rows)
            out << row.first << ": " << row.second << "\n";
        for (const auto& item : section.items)
            out << "- " << item << "\n";
    }
    return out.str();
}

} // namespace detail
} // namespace reporting
} // namespace videoeye
