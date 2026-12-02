#include "core/reporting/QcReportExporter.h"

#include "core/reporting/QcReportExporterInternal.h"
#include "core/reporting/ReportIntegrityFacts.h"

#include <sstream>

namespace videoeye {
namespace reporting {

using detail::Fixed;
using detail::Int64Text;
using detail::WriteUtf8File;

// ===========================================================================
// 纯文本
// ===========================================================================

std::string QcReportExporter::BuildText(const QcExportBundle& bundle) {
    const qc::QcRunResult& run = bundle.run;
    const model::QcReport& report = run.report;

    std::ostringstream out;
    out << "========================================\n  VideoEye QC 报告\n"
        << "========================================\n";
    out << "模板: " << bundle.profile_name << " (" << bundle.profile_id << ")\n";
    out << "文件: " << report.file_path << "\n";
    out << "生成时间: " << report.generated_at << "\n";
    out << "分析耗时: " << Fixed(run.elapsed_ms, 0) << " ms\n";
    out << "评分: " << Fixed(report.score, 1) << " / 100 (" << report.verdict << ")\n";
    // 必检项没查全时必须写在评分旁边：只留一个 100/100 和"通过"，读者没有任何线索
    // 知道音频/画质根本没跑过。
    if (!report.coverage_complete)
        out << "覆盖: " << report.coverage_note << "\n";
    // 画面待复核条数：与评分分开写，避免读者把"待复核"当成已确认的缺陷。
    const int visual_review_count = detail::VisualReviewCount(report);
    if (visual_review_count > 0)
        out << "画面待复核: " << visual_review_count << " 段（启发式判定，未计入评分）\n";
    // 五个完整性标志分开落（PDF 正文直接复用 BuildText，所以自动同源）。
    // 下面的「注意 / 错误」是给人的解释性文案，不能替代这行可解析的事实。
    out << detail::IntegrityLineText(detail::ReadIntegrityFacts(bundle)) << "\n";
    if (report.partial)
        out << "注意: 本次为抽样扫描（命中包数上限），结果仅覆盖部分数据，结论仅供参考\n";
    else if (!report.completed)
        out << "注意: 分析未跑完，结果不完整\n";
    if (!run.error.empty())
        out << "错误: " << run.error << "\n";

    out << "\n--- 汇总 ---\n";
    out << "致命 " << report.CountBySeverity(model::IssueSeverity::Critical) << " / 错误 "
        << report.CountBySeverity(model::IssueSeverity::Error) << " / 警告 "
        << report.CountBySeverity(model::IssueSeverity::Warning) << " / 提示 "
        << report.CountBySeverity(model::IssueSeverity::Info) << "\n";
    out << "时长 " << Fixed(report.duration_seconds, 3) << " s ｜ 大小 " << report.file_size_bytes << " 字节 ｜ 码率 "
        << Fixed(report.overall_bitrate_bps / 1000.0, 1) << " kbps\n";

    out << "\n--- 问题清单 ---\n";
    if (report.issues.empty()) {
        out << "未发现问题。\n";
    } else {
        for (std::size_t i = 0; i < report.issues.size(); ++i) {
            const auto& issue = report.issues[i];
            out << "[" << (i + 1) << "] " << issue.SeverityText() << " / " << issue.CategoryText() << " / "
                << issue.title << " (" << issue.rule_id << ")\n";
            out << "    位置: " << issue.range.ToString() << "\n";
            out << "    " << issue.detail << "\n";
            if (!issue.suggestion.empty())
                out << "    建议: " << issue.suggestion << "\n";
        }
    }

    // ---- 证据与覆盖状态（阶段 5）----
    //
    // 放在"问题清单"后面而不是前面：读者先关心有什么问题，再看每个维度的
    // 结论可信到什么程度。这一节的存在意义是让"未命中"变得可解释 ——
    // 没有它，"问题清单里没有 XX"与"XX 根本没跑"在文本报告里长得一样。
    if (!run.analysis.dimensions.empty()) {
        out << "\n--- 证据与覆盖 ---\n";
        for (const model::DimensionStatus& status : run.analysis.dimensions) {
            out << "  [" << model::DimensionName(status.dimension) << "] ";
            if (!status.executed) {
                out << "未执行";
                if (!status.failure_reason.empty())
                    out << "：" << status.failure_reason;
                out << "\n";
                continue;
            }
            out << model::CapabilityToString(status.capability);
            if (status.conclusive)
                out << "（结论可用）";
            if (status.has_coverage) {
                out << " ｜ 覆盖 " << Int64Text(status.units_scanned);
                if (!status.scope_unit.empty())
                    out << " " << status.scope_unit;
                out << " / " << Int64Text(status.units_total) << "（" << Fixed(status.CoveragePercent(), 1) << "%）";
            } else if (status.units_scanned > 0) {
                out << " ｜ 已扫 " << Int64Text(status.units_scanned);
                if (!status.scope_unit.empty())
                    out << " " << status.scope_unit;
                out << "（总量未知）";
            }
            if (status.failures > 0)
                out << " ｜ 失败 " << Int64Text(status.failures);
            out << "\n";
            if (!status.failure_reason.empty())
                out << "      限制: " << status.failure_reason << "\n";
            for (const std::string& note : status.notes)
                out << "      说明: " << note << "\n";
        }
    }

    // ---- 参数变化时间线（阶段 1）----
    //
    // 逐条给出"什么时候、哪份参数集、从什么变成什么、在文件哪个位置"，
    // 让拼接/编码器重启这类问题可以直接定位到现场。
    if (!run.analysis.parameter_timelines.empty()) {
        out << "\n--- 参数变化时间线 ---\n";
        for (const model::ParameterTimeline& timeline : run.analysis.parameter_timelines) {
            out << "  视频流 #" << timeline.stream_index;
            if (!timeline.codec_name.empty())
                out << "（" << timeline.codec_name << "）";
            out << "：" << timeline.Summary() << "\n";
            if (!timeline.truncated)
                out << "      扫描范围: " << Int64Text(timeline.packets_scanned) << " 个包，见到 "
                    << Int64Text(timeline.parameter_set_units) << " 份参数集\n";
            else
                out << "      扫描范围: " << Int64Text(timeline.packets_scanned)
                    << " 个包（已达追踪上限，后面的变化未记录）\n";
            if (timeline.missing_reference_count > 0) {
                out << "      ❗ 有 " << Int64Text(timeline.missing_reference_count)
                    << " 处引用了从未传输的参数集（解码必然失败）\n";
            }
            for (const model::ParameterChangeEvent& event : timeline.changes) {
                out << "      - " << event.ToString() << "\n";
                if (event.replaced_same_id)
                    out << "        ❗ 同一参数集 id 的内容被替换：此前的帧与之后的帧不是同一套配置\n";
            }
            // 有界输出：参数集条目太多时只列前面几条，避免文本报告上千行
            constexpr std::size_t kMaxListedSets = 12;
            std::size_t listed = 0;
            for (const model::ParameterSetEntry& entry : timeline.parameter_sets) {
                if (listed++ >= kMaxListedSets) {
                    out << "      ...（另有 " << (timeline.parameter_sets.size() - kMaxListedSets)
                        << " 份参数集未列出）\n";
                    break;
                }
                out << "      · " << model::ParameterSetKindCode(entry.kind) << "(id=" << entry.id << ") "
                    << entry.summary << " ｜ 出现 " << Int64Text(entry.occurrences) << " 次";
                if (entry.replacements > 0)
                    out << "，内容被替换 " << Int64Text(entry.replacements) << " 次";
                if (entry.first_file_offset >= 0)
                    out << " ｜ 首次偏移 0x" << std::hex << entry.first_file_offset << std::dec;
                out << "\n";
            }
            for (const std::string& note : timeline.notes)
                out << "      说明: " << note << "\n";
        }
    }

    // ---- 帧级显示顺序（POC / VP9 的显示序 / AV1 的 order_hint）----
    //
    // 文本报告里逐帧明细意义不大（几千行没人看），所以这里只落统计量 + 支持范围，
    // 逐帧明细留给 JSON 与 UI。空数组时不落这一节：那代表"没有可追踪的视频轨
    // （H.264 / HEVC / VP9 / AV1）"，落了反而让人以为"跑了但没结果"。
    if (!run.analysis.frame_order_timelines.empty()) {
        out << "\n--- 帧级显示顺序 ---\n";
        for (const model::FrameOrderTimeline& timeline : run.analysis.frame_order_timelines) {
            out << "  视频流 #" << timeline.stream_index << "：";
            if (!timeline.available) {
                out << "不可用 —— "
                    << (timeline.unavailable_reason.empty() ? std::string("原因未记录") : timeline.unavailable_reason)
                    << "\n";
                continue;
            }
            out << timeline.Summary() << "\n";
            out << "      GOP 分段 ";
            if (timeline.gop_count > 0) {
                out << Int64Text(timeline.gop_count) << " 段：最短 " << Int64Text(timeline.min_gop_frames)
                    << " 帧 / 最长 " << Int64Text(timeline.max_gop_frames) << " 帧 / 平均 "
                    << Fixed(timeline.avg_gop_frames, 1) << " 帧\n";
            } else {
                out << "无法判定（没有识别到 GOP 边界）\n";
            }
            // 顺序值不是 POC 时说"个 POC 槽位"会让人以为它有 POC：
            // VP9 是"第几次显示"，AV1 是解环后的 order_hint，都按帧说话。
            const bool by_poc = timeline.UsesPoc();
            const bool by_display_rank = (timeline.order_source == "display_rank");
            const char* unit = by_poc ? " 个 POC 槽位" : " 帧";
            if (timeline.HasReordering()) {
                out << "      显示顺序重排 " << Int64Text(timeline.reorder_events) << " 处，最大回退 "
                    << Int64Text(timeline.reorder_depth) << unit << "（正常编码结构，非缺陷）\n";
            }
            if (timeline.duplicate_poc_count > 0) {
                out << "      ❗ " << Int64Text(timeline.duplicate_poc_count)
                    << (by_poc ? " 处 POC 重复\n" : " 处重复显示\n");
            }
            if (timeline.poc_gap_slots > 0)
                out << "      ❗ " << (by_poc ? "按 POC 步长推断缺 " : "按顺序值步长推断缺 ")
                    << Int64Text(timeline.poc_gap_slots) << " 帧\n";
            if (timeline.truncated)
                out << "      逐帧明细已达上限，只保留前 " << Int64Text(static_cast<int64_t>(timeline.frames.size()))
                    << " 帧（统计量仍覆盖全程）\n";
            out << "      顺序值来源: ";
            if (by_display_rank)
                out << "显示事件序（VP9 没有 POC，帧间帧也不区分 P/B）";
            else if (by_poc)
                out << "码流 POC";
            else
                out << "码流 order_hint（AV1，模 2^bits 的环形量已解环；帧间帧不区分 P/B）";
            out << "；不支持 H.264 的 pic_order_cnt_type=1 与 VVC；不重建参考帧列表\n";
        }
    }

    // ---- 码率与 GOP 深度分析 ----
    //
    // 与 JSON 的 metrics.bitrate / metrics.gop 同一口径：滑动窗口码率分位数、峰均比、
    // GOP 时长/帧数统计与帧类型构成。只在真的采到帧/GOP 时才落这一节 —— 分析没跑
    // 或打开失败时 bitrate_gop 全 0，落一节全 0 会被误读成"码率为 0"；"未执行"
    // 由上面的「证据与覆盖」bitrate_gop 行说明。逐条 GOP 明细与码率曲线留给 UI 与
    // 「码率与 GOP」页的 CSV，文本报告只落摘要（几千行曲线没人读）。
    const model::BitrateGopAnalysis& bg = run.analysis.bitrate_gop;
    if (bg.total_frames > 0 || bg.gop_count > 0) {
        out << "\n--- 码率与 GOP ---\n";
        out << "  统计窗口 " << Fixed(bg.window_seconds, 1) << " s ｜ 时长 " << Fixed(bg.duration_seconds, 3)
            << " s ｜ 视频帧 " << Int64Text(bg.total_frames) << " ｜ 视频字节 " << Int64Text(bg.total_bytes) << "\n";
        out << "  码率: 平均 " << Fixed(bg.avg_bitrate_kbps, 1) << " / 峰值 " << Fixed(bg.peak_bitrate_kbps, 1)
            << " / P95 " << Fixed(bg.p95_bitrate_kbps, 1) << " / 中位数 " << Fixed(bg.median_bitrate_kbps, 1)
            << " / 最小 " << Fixed(bg.min_bitrate_kbps, 1) << " kbps ｜ 峰均比 " << Fixed(bg.peak_to_mean_ratio, 2)
            << "\n";
        if (bg.target_peak_kbps > 0.0)
            out << "  目标峰值 " << Fixed(bg.target_peak_kbps, 1) << " kbps\n";
        if (bg.downsampled)
            out << "  ❗ 样本超过上限做过降采样，码率分位数为近似值\n";
        // count 是实际观察总数，不能拿明细条数代替（明细受 max_gops 截断）。
        out << "  GOP: 共 " << Int64Text(bg.gop_count) << " 段";
        if (bg.gops_truncated)
            out << "（明细仅保留 " << bg.gops.size() << " 段，以下统计覆盖全部）";
        out << " ｜ 平均 " << Fixed(bg.gop_duration_mean, 2) << " s / 最长 " << Fixed(bg.gop_duration_max, 2)
            << " s / 标准差 " << Fixed(bg.gop_duration_stddev, 2) << " s\n";
        out << "  关键帧间隔: 均值 " << Fixed(bg.key_interval_mean, 2) << " s ｜ 不规则度 "
            << Fixed(bg.key_interval_irregularity, 2) << " ｜ 超长 GOP " << bg.long_gop_count << " 段 ｜ GOP 帧数 "
            << bg.gop_frames_min << "~" << bg.gop_frames_max << " 帧\n";
        out << "  帧类型: ";
        if (bg.frame_types_known) {
            out << "I " << Int64Text(bg.i_frame_count) << " / P " << Int64Text(bg.p_frame_count) << " / B "
                << Int64Text(bg.b_frame_count);
            if (bg.unknown_frame_count > 0)
                out << " / 未知 " << Int64Text(bg.unknown_frame_count);
        } else {
            // 只有 I 帧来自关键帧标记时，P/B 未区分，别写成 I/P/B 全是实测值。
            out << "仅 I 帧可信（" << Int64Text(bg.i_frame_count)
                << " 帧；P/B 未区分，勾选精确帧类型重扫可得完整 I/P/B）";
        }
        out << "\n";
        constexpr std::size_t kMaxSuggestions = 6;
        if (!bg.suggestions.empty()) {
            out << "  优化建议:\n";
            for (std::size_t i = 0; i < bg.suggestions.size() && i < kMaxSuggestions; ++i)
                out << "    - " << bg.suggestions[i] << "\n";
            if (bg.suggestions.size() > kMaxSuggestions)
                out << "    ...（另有 " << (bg.suggestions.size() - kMaxSuggestions)
                    << " 条，完整列表见「码率与 GOP」页）\n";
        }
    }

    // ---- 画质 QC（无参考、需要完整解码视频）----
    //
    // 只在真的跑过这一维度时落节：默认为关闭，没跑时落一节空表会让人以为
    // "逐帧看完整片都没问题"。没跑的原因在「证据与覆盖」的 visual_quality 一行。
    // 缺陷逐条列出（最多 30 条）：文本报告的价值就是"能直接复制给剪辑看"。
    if (run.analysis.visual_qc.analyzed) {
        const model::VisualDefectReport& visual = run.analysis.visual_qc;
        out << "\n--- 画质 QC ---\n";
        out << "  分析 " << visual.analyzed_frames << " / " << visual.total_frames << " 帧（共解码 "
            << visual.total_frames << " 帧）";
        if (visual.dropped_frames > 0)
            out << " ｜ 丢弃 " << visual.dropped_frames << " 帧";
        out << " ｜ 检出 " << visual.defects.size() << " 条画面缺陷";
        if (visual.samples_truncated || visual.defects_truncated)
            out << "（超出上限已截断: " << (visual.samples_truncated ? "采样指标" : "")
                << ((visual.samples_truncated && visual.defects_truncated) ? "、" : "")
                << (visual.defects_truncated ? "缺陷列表" : "") << "）";
        out << "\n";
        const model::ActivePictureArea& area = visual.effective_area;
        if (area.valid) {
            // 展示源分辨率坐标: 采样坐标（如 256x108）对用户没有意义
            out << "  有效画面区域 " << area.SourceWidth() << "x" << area.SourceHeight() << "（位置 " << area.SourceX()
                << "," << area.SourceY() << "，占比 " << Fixed(area.active_ratio * 100.0, 1) << "%）";
            if (area.letterbox || area.pillarbox)
                out << " ｜ 黑边: " << (area.letterbox ? "上下" : "") << (area.pillarbox ? "左右" : "");
            out << "\n";
        }
        if (visual.defects.empty()) {
            out << "  未检出画面缺陷。\n";
        } else {
            constexpr std::size_t kMaxListedDefects = 30;
            std::size_t listed = 0;
            for (const model::VisualDefect& defect : visual.defects) {
                if (listed++ >= kMaxListedDefects)
                    break;
                // 用 ASCII 的 "-" 而不是 "·"：PDF 正文直接复用本函数，而 MiniPdfWriter
                // 把 U+00B7 当 Latin-1 单字节写出，PDF 文本还原后就与 UTF-8 文本对不上。
                out << "  - " << model::ToString(defect.type) << " [" << model::DefectTypeCode(defect.type) << "] "
                    << Fixed(defect.start_seconds, 2) << "–" << Fixed(defect.end_seconds, 2) << " s（"
                    << Fixed(defect.DurationSeconds(), 2) << " s）｜ " << model::ToString(defect.severity);
                if (!defect.description.empty())
                    out << " ｜ " << defect.description;
                out << "\n";
            }
            if (visual.defects.size() > kMaxListedDefects) {
                out << "  ...（另有 " << (visual.defects.size() - kMaxListedDefects)
                    << " 条缺陷未列出，完整列表见 JSON 报告的 visual_qc.defects）\n";
            }
        }
    }

    // ---- 流列表 ----
    //
    // HTML / JSON 一直有这一节，纯文本（以及复用纯文本的 PDF）没有 —— 拿 PDF 交付时
    // 读者看不到被检查的对象里到底有哪些轨。顺带把封面图标出来：它在码流里是一轨
    // MJPEG 视频，但在用户眼里不是画面，写成"视频"会让人以为多了一路画面。
    if (!run.analysis.streams.empty()) {
        out << "\n--- 流列表 ---\n";
        for (const auto& stream : run.analysis.streams) {
            const char* type =
                stream.attached_picture ? "封面" : (stream.IsVideo() ? "视频" : (stream.IsAudio() ? "音频" : "其他"));
            out << "  #" << stream.index << " " << type << " " << stream.codec_name;
            if (!stream.profile_name.empty())
                out << "（" << stream.profile_name << "）";
            out << " ｜ ";
            if (stream.IsVideo())
                out << stream.width << "x" << stream.height;
            else
                out << stream.sample_rate << " Hz / " << stream.channels << " 声道";
            out << " ｜ " << Fixed(stream.bitrate_bps / 1000.0, 1) << " kbps ｜ " << stream.frame_count << " 帧 / "
                << stream.packet_count << " 包\n";
        }
    }

    // ---- 逐轨音频 QC（阶段 4）----
    //
    // 主轨的数字在 metrics 里也有一份（兼容旧读者），但多语言/评论轨只有这里能看到。
    // 每条轨必须独立给出覆盖率：轨数对上了不代表每条轨都跑满了。
    if (!run.analysis.audio_qc_streams.empty()) {
        out << "\n--- 音频 QC（逐轨） ---\n";
        out << "  共 " << run.analysis.audio_qc_tracks_analyzed << " / " << run.analysis.audio_qc_tracks_total
            << " 条音轨参与分析\n";
        for (std::size_t i = 0; i < run.analysis.audio_qc_streams.size(); ++i) {
            const model::AudioQcResult& qc = run.analysis.audio_qc_streams[i];
            const int stream_index =
                (i < run.analysis.audio_qc_stream_indices.size()) ? run.analysis.audio_qc_stream_indices[i] : -1;
            out << "  [流 #" << stream_index << "] ";
            if (!qc.analyzed) {
                out << "未能分析";
                if (!qc.notes.empty())
                    out << "：" << qc.notes.front();
                out << "\n";
                continue;
            }
            out << qc.metadata.channel_layout << " " << qc.metadata.sample_rate << " Hz ｜ 积分 "
                << Fixed(qc.integrated_lufs, 2) << " LUFS ｜ 真峰 " << Fixed(qc.true_peak_dbtp, 2) << " dBTP ｜ LRA "
                << Fixed(qc.loudness_range_lu, 2) << " LU\n";
            out << "      覆盖率 " << Fixed(qc.coverage_ratio * 100.0, 1) << "%（" << Fixed(qc.covered_seconds, 2)
                << " s）｜ 静音占比 " << Fixed(qc.silence_ratio * 100.0, 1) << "% ｜ 最长静音 "
                << Fixed(qc.longest_silence_seconds, 2) << " s\n";
            if (qc.correlation_available) {
                out << "      声道相关性 均值 " << Fixed(qc.correlation_mean, 3) << " / 最差 "
                    << Fixed(qc.correlation_min, 3) << " ｜ 反相块占比 " << Fixed(qc.out_of_phase_ratio * 100.0, 1)
                    << "%\n";
            }
            const int64_t errors = qc.decode_error_packets + qc.decode_error_frames + qc.dropped_frames;
            if (errors > 0)
                out << "      解码失败/丢帧合计 " << Int64Text(errors) << "\n";
            for (const std::string& note : qc.notes)
                out << "      说明: " << note << "\n";
        }
    }

    if (run.analysis.audio_qc.analyzed) {
        out << "\n--- 响度（主音轨） ---\n";
        out << "  积分响度: " << Fixed(run.analysis.audio_qc.integrated_lufs, 2) << " LUFS\n";
        out << "  真峰值: " << Fixed(run.analysis.audio_qc.true_peak_dbtp, 2) << " dBTP\n";
        out << "  LRA: " << Fixed(run.analysis.audio_qc.loudness_range_lu, 2) << " LU\n";
    }

    // MPEG-TS 传输层体检。落这些数字的用意见 QcReportExporterJson.cpp 里同一节的注释：
    // 规则只在命中时才有 detail，未命中什么都不留，所以"扫了多少包、是否扫完"
    // 必须由报告自己说清楚，否则 container.ts.* 的未命中无法区分"没问题"与"没证据"。
    if (run.analysis.ts_transport.applicable) {
        const model::TransportStreamInfo& ts = run.analysis.ts_transport;
        out << "\n--- MPEG-TS 传输层 ---\n";
        if (!ts.analyzed) {
            out << "  未拿到传输层结论，以下 container.ts.* 规则的未命中只代表没有证据，"
                   "不代表没有问题。\n";
            if (!ts.error_message.empty())
                out << "  原因: " << ts.error_message << "\n";
        } else {
            out << "  包长: " << ts.packet_size << " 字节\n";
            out << "  扫描范围: " << Int64Text(ts.scanned_packets) << " / " << Int64Text(ts.estimated_packets) << " 包"
                << (ts.scan_complete ? "（已扫全文件）" : "（只扫了前若干包，结论不代表整个文件）") << "\n";
            out << "  节目 / 流 / 服务: " << ts.programs << " / " << ts.streams << " / " << ts.services << "\n";
            out << "  PAT / PMT / SDT: " << (ts.has_pat ? "有" : "无") << " / " << (ts.has_pmt ? "有" : "无") << " / "
                << (ts.has_sdt ? "有" : "无") << "\n";
            out << "  失步次数: " << Int64Text(ts.sync_loss) << "\n";
            out << "  连续计数错误: " << Int64Text(ts.continuity_errors) << "（占已扫包 "
                << Fixed(ts.ContinuityErrorPercent(), 3) << "%）\n";
            out << "  加扰包: " << Int64Text(ts.scrambled_packets) << "\n";
            out << "  最大 PCR 间隔: " << Fixed(ts.pcr_max_gap_ms, 1) << " ms"
                << (ts.pcr_max_gap_ms > 0.0 ? "" : "（未采到 PCR）") << "\n";
            // 载荷级的两个数字：没扫过就说"没扫过"，别让 0 被读成"很健康"。
            if (!ts.pes_payload_scanned) {
                out << "  PES 载荷级检查: 未执行（非 H.264/HEVC，或 scan_pes_payload 已关闭）\n";
            } else if (ts.pes_streams_checked <= 0) {
                out << "  PES 载荷级检查: 没有可跟踪的 ES（缺 PMT / 全加扰）\n";
            } else {
                out << "  PES 载荷级检查: 跟踪 " << ts.pes_streams_checked << " 条 ES，识别到 "
                    << Int64Text(ts.idr_count) << " 个随机接入点\n";
                out << "  最长无 IDR: " << Fixed(ts.max_no_idr_interval_ms, 1) << " ms"
                    << (ts.max_no_idr_pid.empty() ? "" : ("（PID " + ts.max_no_idr_pid + "）"))
                    << (ts.video_pids_without_idr > 0
                            ? "，有 " + std::to_string(ts.video_pids_without_idr) + " 条视频 PID 整段没有 IDR"
                            : "")
                    << "\n";
                out << "  最大 PES 断档: " << Fixed(ts.max_pid_gap_ms, 1) << " ms"
                    << (ts.max_pid_gap_pid.empty() ? "" : ("（PID " + ts.max_pid_gap_pid + "）"))
                    << (ts.stalled_pids > 1 ? "，共 " + std::to_string(ts.stalled_pids) + " 个 PID 超阈值" : "")
                    << "\n";
            }
        }
    }

    // ---- 字幕与辅助数据（功能 9）----
    //
    // 字幕问题已经按规则 id 进了「问题清单」，这一节落的是被检查的对象本身：
    // 每条字幕流的格式 / 语言 / 解析状态 + cue 级问题的具体时间点。
    // 三个维度都没跑时不落节 —— 空节会被读成"查过且没问题"。
    const bool subtitle_analyzed = run.analysis.subtitle.analyzed;
    const bool timecode_analyzed = run.analysis.timecode.analyzed;
    const bool aux_analyzed = run.analysis.aux_data.analyzed;
    if (subtitle_analyzed || timecode_analyzed || aux_analyzed) {
        out << "\n--- 字幕与辅助数据 ---\n";
        if (subtitle_analyzed) {
            const model::SubtitleAnalysisResult& sub = run.analysis.subtitle;
            int stream_level = 0;
            for (const model::SubtitleIssue& issue : sub.issues) {
                if (issue.IsStreamLevel())
                    ++stream_level;
            }
            out << "  字幕流 " << sub.streams.size() << " 条（文本 " << sub.text_stream_count << " / 图形 "
                << sub.bitmap_stream_count << "），cue " << sub.cues.size() << " 条，问题 " << sub.issues.size()
                << " 处（流级 " << stream_level << " / cue 级 " << (sub.issues.size() - stream_level) << "）\n";
            if (sub.cues_truncated)
                out << "  注意: cue 明细已达每流上限并截断，下面是前若干条，不是全量\n";
            for (const model::SubtitleStreamInfo& stream : sub.streams) {
                out << "  [流 #" << stream.stream_index << "] "
                    << (stream.embedded ? "视频内嵌 CC" : model::ToString(stream.kind)) << " "
                    << model::ToString(stream.format) << "（" << stream.codec_name << "）｜ 语言 "
                    << (stream.language.empty() ? std::string("-") : stream.language) << " ｜ cue " << stream.cue_count;
                if (stream.truncated)
                    out << "（已截断）";
                if (stream.IsText()) {
                    out << " ｜ ";
                    out << (stream.parsed ? "已解析" : "未解析");
                }
                if (stream.default_disposition)
                    out << " ｜ 默认";
                if (stream.forced)
                    out << " ｜ 强制";
                if (stream.hearing_impaired)
                    out << " ｜ 听障";
                if (!stream.note.empty())
                    out << " ｜ " << stream.note;
                out << "\n";
            }
            constexpr std::size_t kMaxListedIssues = 100;
            std::size_t listed = 0;
            for (const model::SubtitleIssue& issue : sub.issues) {
                if (listed++ >= kMaxListedIssues)
                    break;
                out << "  - [流 #" << issue.stream_index << "] ";
                if (issue.IsStreamLevel()) {
                    out << "流级 ";
                } else {
                    out << "cue " << (issue.cue_index + 1) << " ";
                    if (issue.start_seconds >= 0.0)
                        out << Fixed(issue.start_seconds, 3) << "-" << Fixed(issue.end_seconds, 3) << " s ";
                }
                out << model::ToString(issue.severity) << " " << model::ToString(issue.type);
                if (!issue.detail.empty())
                    out << ": " << issue.detail;
                out << "\n";
            }
            if (sub.issues.size() > kMaxListedIssues) {
                out << "  ...（另有 " << (sub.issues.size() - kMaxListedIssues)
                    << " 条字幕问题未列出，完整列表见 JSON 报告的 subtitle_aux.issues）\n";
            }
        } else {
            out << "  字幕分析未产出结果\n";
        }
        if (timecode_analyzed) {
            const model::TimecodeAnalysisResult& tc = run.analysis.timecode;
            out << "  首帧时码 " << (tc.has_primary ? tc.primary.ToString() : std::string("无")) << " ｜ 帧率 "
                << (tc.primary_frame_rate > 0.0 ? Fixed(tc.primary_frame_rate, 3) : std::string("未知")) << " fps"
                << (tc.primary_drop_frame ? "（drop-frame）" : "") << " ｜ 章节 " << tc.chapters.size() << " 个，问题 "
                << tc.chapter_issues.size() << " 处\n";
        }
        if (aux_analyzed) {
            const model::AuxiliaryDataResult& aux = run.analysis.aux_data;
            out << "  SCTE-35 cue " << aux.scte35_cue_count << " 条（OUT " << aux.scte35_out_count << " / IN "
                << aux.scte35_in_count << "）｜ metadata " << aux.metadata.size() << " 条\n";
        }
    }

    if (bundle.has_comparison) {
        out << "\n--- 对比 ---\n" << BuildComparisonText(bundle.comparison);
    }

    // ---- 规则快照 ----
    //
    // 结论可复现的凭据：同一个文件换一套规则或阈值会得到完全不同的判定。报告里不带
    // 这份快照，"没报问题" 与 "阈值放得很宽" 在纸面上长得一模一样 —— 而这正是
    // 「证据与覆盖」那一套要消灭的虚假结论，只不过发生在规则层面。
    // HTML / JSON 都有这一节，纯文本与 PDF 曾长期缺失。
    if (!report.rules.empty()) {
        out << "\n--- 规则快照 ---\n";
        std::size_t enabled = 0;
        for (const auto& rule : report.rules) {
            if (rule.enabled)
                ++enabled;
        }
        out << "  启用 " << enabled << " / " << report.rules.size() << " 条\n";
        for (const auto& rule : report.rules) {
            out << "  " << rule.name << "（" << rule.id << "）｜ " << model::ToString(rule.category) << " ｜ 阈值 "
                << Fixed(rule.threshold, 2);
            if (!rule.unit.empty())
                out << " " << rule.unit;
            out << " ｜ " << (rule.enabled ? "已启用" : "已停用") << "\n";
        }
    }

    return out.str();
}

bool QcReportExporter::ExportText(const std::string& path, const QcExportBundle& bundle) {
    return WriteUtf8File(path, BuildText(bundle));
}

// ===========================================================================
// 对比导出
// ===========================================================================

std::string QcReportExporter::BuildComparisonText(const qc::QcComparison& comparison) {
    std::ostringstream out;
    out << "原文件  : " << comparison.left_path << "\n";
    out << "对比文件: " << comparison.right_path << "\n";
    out << "评分    : " << Fixed(comparison.left_score, 1) << " -> " << Fixed(comparison.right_score, 1) << "\n";
    out << "差异项  : " << comparison.DifferentCount() << " / " << comparison.AvailableRowCount() << "\n";

    for (const auto& group : comparison.GroupNames()) {
        out << "\n[" << group << "]\n";
        for (const auto& row : comparison.rows) {
            if (row.group != group)
                continue;
            out << "  " << row.field << ": " << row.left;
            if (!row.unit.empty())
                out << " " << row.unit;
            out << "  ->  " << row.right;
            if (!row.unit.empty())
                out << " " << row.unit;
            if (row.diff == qc::QcFieldDiff::Different) {
                out << "   (差 " << Fixed(row.delta, 3) << (row.unit.empty() ? "" : " " + row.unit) << ")";
            } else if (row.diff != qc::QcFieldDiff::Same) {
                out << "   (" << qc::ToString(row.diff) << ")";
            }
            out << "\n";
        }
    }
    return out.str();
}

bool QcReportExporter::ExportComparisonText(const std::string& path, const qc::QcComparison& comparison) {
    return WriteUtf8File(path, BuildComparisonText(comparison));
}

// ===========================================================================
// 批量汇总（纯文本）
//
// 与 BuildComparisonText 同理：批量汇总的 PDF 直接复用这里的正文，
// 所以 TXT 与 PDF 不可能出现「同一个汇总两个版本」。
// ===========================================================================

std::string QcReportExporter::BuildBatchSummaryText(const QcBatchSummaryInput& input) {
    std::ostringstream out;
    out << "========================================\n  VideoEye 批量 QC 汇总\n"
        << "========================================\n";
    out << "目录: " << input.root << "\n";
    out << "模板: " << input.profile_name << " (" << input.profile_id << ")\n";
    out << "完成: " << input.succeeded << " / 失败: " << input.failed << " / 超时: " << input.timed_out
        << " / 取消: " << input.cancelled << " / 跳过: " << input.skipped << "\n";
    out << "耗时: " << Fixed(input.elapsed_ms, 0) << " ms\n";
    out << "结论完整: " << (input.completed ? "是" : "否") << "\n";
    out << "问题计数: 致命 " << input.critical_count << " / 错误 " << input.error_count << " / 警告 "
        << input.warning_count << " / 提示 " << input.info_count << "\n";

    out << "\n[文件清单] 共 " << input.rows.size() << " 个\n";
    for (const auto& row : input.rows) {
        out << "文件: " << row.path << "\n";
        out << "  状态: " << row.status << " | 评分: " << Fixed(row.score, 1) << " | 结论: " << row.verdict << "\n";
        out << "  致命: " << row.critical_count << " 错误: " << row.error_count << " 警告: " << row.warning_count
            << " 提示: " << row.info_count << " | 耗时: " << Fixed(row.elapsed_ms, 0) << " ms\n";
        if (!row.output_path.empty())
            out << "  输出: " << row.output_path << "\n";
        if (!row.error.empty())
            out << "  错误: " << detail::SingleLine(row.error) << "\n";
    }
    return out.str();
}

bool QcReportExporter::ExportBatchSummaryText(const std::string& path, const QcBatchSummaryInput& input) {
    return WriteUtf8File(path, BuildBatchSummaryText(input));
}

} // namespace reporting
} // namespace videoeye