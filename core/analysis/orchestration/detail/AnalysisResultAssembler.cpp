#include "core/analysis/orchestration/detail/AnalysisResultAssembler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

#include "core/analysis/streaming/StreamingDimension.h"
#include "infrastructure/logging/Logger.h"

namespace videoeye {

namespace {

// ---------------------------------------------------------------------------
// 逐维度的"证据与覆盖"构造器
//
// 为什么拆（2026-10-31）：这些判据原本挤在 FinalizeDimensionStatus 一个 300 行的
// 函数里，改一个维度得在十几段几乎同构的 if/else 里找位置 —— 找错一次就是把 A 维度的
// 条件写到 B 维度上，编译器不会报错，报告只会安静地少一行"未执行"或多一行"没问题"。
//
// 约定（三条，拆的时候就是为了让它们能各自成立）：
//   1) 一个维度一个函数，只读上下文（result / options / 实测时长），**不写** result；
//   2) 每个函数返回**恰好一条** DimensionStatus —— "未执行"也必须返回带理由的那条，
//      不能返回空壳或干脆不返回（报告里整段消失就是"没这一节"的假象）；
//   3) MarkConclusive / SetDimension 统一在驱动函数里做，维度顺序也由它决定
//      （有测试 DimensionAggregation.DimensionsAppearInTheDocumentedOrder 钉死）。
//
// 用自由函数而不是给它加一堆成员：构造器不该被单独调用，挂到类上反而暗示它是
// 公共步骤；成员函数还要为了 ctx 里的三样东西多传一遍参数。
// ---------------------------------------------------------------------------
struct DimensionContext {
    const model::AnalysisResult& result;
    const AnalysisOptions& options;
    // 桶算出来的实测时长（没有容器时长时的唯一可信参照），只有码率/GOP 维度用
    double measured_duration = 0.0;
};

// 秒数保留两位小数（"12.30 s"）：受影响片段只需要定位到 10ms，位数再多没有意义。
std::string FormatSeconds(double seconds) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f s", seconds);
    return std::string(buf);
}

// 主音轨静音段与 [start, end] 的重叠时长（秒）。
//
// 冻结的判据是"画面静止 + 音频在走"。实时路径靠 FrameSample::audio_silent 当场
// 排除静音时段；离线路径抽帧时音频还没收尾拿不到这个状态，只能在收尾后回查
// 主音轨的静音段 —— 两条路径必须得出同一个结论，否则片尾静帧在批量 QC 里会被
// 误报成"冻结"。
double SilentOverlapSeconds(const model::AudioQcResult& audio, double start, double end) {
    double overlap = 0.0;
    for (const model::AudioSilenceRange& range : audio.silence_ranges) {
        const double from = std::max(start, range.start_seconds);
        const double to = std::min(end, range.end_seconds);
        if (to > from)
            overlap += to - from;
    }
    return overlap;
}

using model::AnalysisCapability;
using model::AnalysisDimension;
using model::DimensionStatus;

// 文件与流表：只要有结果就算跑过（失败已在更上层拦截）。
DimensionStatus BuildFileProbeStatus(const DimensionContext& ctx) {
    DimensionStatus status;
    status.dimension = AnalysisDimension::FileProbe;
    status.executed = true;
    status.capability = ctx.result.streams.empty() ? AnalysisCapability::Failed : AnalysisCapability::Supported;
    status.scope_unit = "流";
    status.units_scanned = static_cast<int64_t>(ctx.result.streams.size());
    status.units_total = static_cast<int64_t>(ctx.result.streams.size());
    status.has_coverage = true;
    status.coverage_ratio = status.units_total > 0 ? 1.0 : 0.0;
    if (ctx.result.streams.empty())
        status.failure_reason = "没有解析出任何流";
    return status;
}

// 容器结构：全文件扫描不产出这一项（结构页单独触发）。
// 这里必须明说"未在本流程执行"，否则报告读者会把"没这一节"当成"结构没问题"。
DimensionStatus BuildContainerStructureStatus() {
    return model::MakeSkippedDimension(AnalysisDimension::ContainerStructure,
                                       "容器结构在「容器结构」页单独分析，全文件扫描不产出该维度");
}

// 视频码流参数（extradata / 带内）。
DimensionStatus BuildVideoBitstreamStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_bitstream)
        return model::MakeSkippedDimension(AnalysisDimension::VideoBitstream, "码流解析选项已关闭");
    if (!ctx.result.bitstream_analyzed) {
        return model::MakeSkippedDimension(AnalysisDimension::VideoBitstream,
                                           "没有视频轨，或所有视频轨都没拿到参数集（extradata 为空且带内也没找到）");
    }
    const model::BitstreamAnalysisResult& bs = ctx.result.bitstream_analysis;
    DimensionStatus status;
    status.dimension = AnalysisDimension::VideoBitstream;
    status.executed = true;
    status.capability = bs.capability;
    status.failure_reason = bs.partial ? bs.capability_note : std::string();
    status.notes.push_back(bs.parameter_set_source.empty() ? "参数集来源未知"
                                                           : ("参数集来源：" + bs.parameter_set_source));
    status.stream_indices.push_back(bs.stream_index);
    // 多条视频轨时把"解析了几条"也报出来
    status.scope_unit = "轨";
    status.units_scanned = static_cast<int64_t>(ctx.result.bitstream_streams.size());
    const int video_tracks = ctx.result.VideoStreamCount();
    status.units_total = video_tracks > 0 ? video_tracks : status.units_scanned;
    status.has_coverage = status.units_total > 0;
    status.coverage_ratio =
        status.has_coverage ? static_cast<double>(status.units_scanned) / static_cast<double>(status.units_total) : 0.0;
    if (bs.parse_outcome == model::BitstreamParseOutcome::ParseFailed)
        status.failures = 1;
    return status;
}

// 帧级结构（slice / SEI 巡检）。
DimensionStatus BuildFrameStructureStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_bitstream)
        return model::MakeSkippedDimension(AnalysisDimension::FrameStructure, "码流解析选项已关闭");
    const model::SliceSeiSummary& slice = ctx.result.bitstream_analysis.slice_sei;
    if (!slice.analyzed) {
        return model::MakeSkippedDimension(AnalysisDimension::FrameStructure,
                                           "没有视频轨，或巡检器未启用（编码不在支持范围内）");
    }
    DimensionStatus status;
    status.dimension = AnalysisDimension::FrameStructure;
    status.executed = true;
    status.capability = slice.truncated ? AnalysisCapability::Partial : AnalysisCapability::Supported;
    status.scope_unit = "包";
    status.units_scanned = slice.packets_scanned;
    if (slice.truncated) {
        status.failure_reason = "已到扫描窗口上限，只覆盖前 " + std::to_string(slice.packets_scanned) +
                                " 个视频包（这一点不影响「参数集」结论，但帧级统计只代表该窗口）";
    }
    status.notes.push_back(slice.Summary());
    return status;
}

// 帧级显示顺序（H.264 / HEVC / VVC 走 POC，VP9 走显示事件序，AV1 走 order_hint）。
//
// 与"参数变化时间线"是同一个包扫描循环里产出的两类结论，但覆盖判据不同：
// 那里按包计覆盖，这里按**帧**计 —— 帧数能从顺序时间线直接数出来，
// 总量拿不到（容器不给"总帧数"这个事实）时就不给覆盖率，不用 0 冒充全覆盖。
DimensionStatus BuildFrameOrderStatus(const DimensionContext& ctx) {
    const std::vector<model::FrameOrderTimeline>& timelines = ctx.result.frame_order_timelines;
    if (!ctx.options.analyze_frame_order)
        return model::MakeSkippedDimension(AnalysisDimension::FrameOrder, "帧级顺序追踪选项已关闭");
    if (timelines.empty()) {
        return model::MakeSkippedDimension(AnalysisDimension::FrameOrder,
                                           "没有可追踪的视频轨（当前覆盖 H.264 / HEVC / VVC（POC）、"
                                           "VP9（显示事件序）与 AV1（order_hint））");
    }
    DimensionStatus status;
    status.dimension = AnalysisDimension::FrameOrder;
    status.executed = true;
    status.scope_unit = "帧";
    int64_t frames = 0;
    int64_t unavailable = 0;
    int64_t duplicates = 0;
    int64_t gaps = 0;
    int64_t reorders = 0;
    bool truncated = false;
    // 顺序值来源决定文案用词：POC、"显示序号"（VP9）与 order_hint（AV1）
    // 不是同一个东西，把 VP9 的显示序号说成"POC 重复"会让读者去码流里
    // 找一个不存在的字段。
    bool any_poc = false;
    bool any_rank = false;
    bool any_hint = false;
    for (const model::FrameOrderTimeline& timeline : timelines) {
        status.stream_indices.push_back(timeline.stream_index);
        if (!timeline.available) {
            ++unavailable;
            if (!timeline.unavailable_reason.empty() && status.failure_reason.empty())
                status.failure_reason = timeline.unavailable_reason;
            continue;
        }
        if (timeline.UsesPoc())
            any_poc = true;
        else if (timeline.order_source == "display_rank")
            any_rank = true;
        else
            any_hint = true;
        frames += timeline.frames_observed;
        duplicates += timeline.duplicate_poc_count;
        gaps += timeline.poc_gap_slots;
        reorders += timeline.reorder_events;
        truncated = truncated || timeline.truncated;
        status.notes.push_back("流 #" + std::to_string(timeline.stream_index) + "：" + timeline.Summary());
    }
    // 混合封装（一条轨 H.264、另一条 VP9）里两种来源都有 → 用中性说法。
    const int sources = (any_poc ? 1 : 0) + (any_rank ? 1 : 0) + (any_hint ? 1 : 0);
    const char* order_word = (sources > 1) ? "顺序值" : (any_poc ? "POC" : (any_rank ? "显示序号" : "order_hint"));
    status.units_scanned = frames;
    status.capability = (unavailable > 0 || truncated) ? AnalysisCapability::Partial : AnalysisCapability::Supported;
    // 顺序值重复与缺帧都是"内容层面的事实异常"，计进 failures 让结论不能当通过。
    // 重排不算：那是正常编码结构（H.264/HEVC 的 B 帧、VP9 的 alt-ref）。
    status.failures = duplicates + gaps;
    if (duplicates > 0) {
        status.notes.push_back("有 " + std::to_string(duplicates) + " 处 " + order_word + "重复：同一幅图像被写入多次");
    }
    if (gaps > 0)
        status.notes.push_back(std::string("按 ") + order_word + " 步长推断共缺 " + std::to_string(gaps) + " 帧");
    if (reorders > 0) {
        status.notes.push_back("存在显示顺序重排 " + std::to_string(reorders) + " 处 —— 这是正常编码结构，不是缺陷");
    }
    if (truncated && status.failure_reason.empty())
        status.failure_reason = "已达逐帧明细上限，统计量仍覆盖全程，但明细只留了前面一段";
    return status;
}

// 参数变化时间线。
DimensionStatus BuildParameterTimelineStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_parameter_timeline)
        return model::MakeSkippedDimension(AnalysisDimension::ParameterTimeline, "参数变化追踪选项已关闭");
    if (ctx.result.parameter_timelines.empty()) {
        return model::MakeSkippedDimension(AnalysisDimension::ParameterTimeline,
                                           "没有可追踪的视频轨（需要 H.264 / HEVC / VVC / AV1）");
    }
    DimensionStatus status;
    status.dimension = AnalysisDimension::ParameterTimeline;
    status.executed = true;
    status.capability = AnalysisCapability::Supported;
    status.scope_unit = "包";
    int64_t scanned = 0;
    int64_t changes = 0;
    int64_t missing = 0;
    bool truncated = false;
    for (const model::ParameterTimeline& timeline : ctx.result.parameter_timelines) {
        scanned += timeline.packets_scanned;
        changes += static_cast<int64_t>(timeline.changes.size());
        missing += timeline.missing_reference_count;
        truncated = truncated || timeline.truncated;
        status.stream_indices.push_back(timeline.stream_index);
        for (const std::string& note : timeline.notes)
            status.notes.push_back(note);
    }
    status.units_scanned = scanned;
    status.failures = missing;
    if (changes > 0)
        status.notes.push_back("检测到 " + std::to_string(changes) + " 次参数集配置变化");
    if (missing > 0)
        status.failure_reason = "有帧引用了从未传输的参数集（解码必然失败）";
    if (truncated) {
        status.capability = AnalysisCapability::Partial;
        status.failure_reason =
            status.failure_reason.empty() ? "已到追踪上限，只覆盖前面一段" : status.failure_reason + "；且已到追踪上限";
    }
    return status;
}

// 码率与 GOP。
DimensionStatus BuildBitrateGopStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_bitrate_gop || ctx.result.VideoStreamCount() <= 0)
        return model::MakeSkippedDimension(AnalysisDimension::BitrateGop, "没有视频轨或选项已关闭");
    const model::BitrateGopAnalysis& gop = ctx.result.bitrate_gop;
    DimensionStatus status;
    status.dimension = AnalysisDimension::BitrateGop;
    status.executed = true;
    status.capability =
        (gop.frame_types_known && !gop.downsampled) ? AnalysisCapability::Supported : AnalysisCapability::Partial;
    status.scope_unit = "帧";
    status.units_scanned = gop.total_frames;
    // 预期帧数：实测时长 × 实测帧率。拿不到帧率就不给覆盖率（不要用 0 冒充全覆盖）。
    const model::StreamDigest* video = ctx.result.FirstVideoStream();
    if (video != nullptr && video->avg_fps > 0.0 && ctx.measured_duration > 0.0) {
        status.units_total = static_cast<int64_t>(video->avg_fps * ctx.measured_duration + 0.5);
    }
    status.has_coverage = status.units_total > 0;
    if (status.has_coverage && status.units_total > 0) {
        status.coverage_ratio =
            std::min(1.0, static_cast<double>(status.units_scanned) / static_cast<double>(status.units_total));
    }
    if (!gop.frame_types_known)
        status.failure_reason = "帧类型未知（只有 I 帧可信），开启「解码帧类型」可提高准确度";
    else if (gop.downsampled)
        status.failure_reason = "样本数超过上限，做过有界降采样";
    else if (gop.unassociated_bytes > 0)
        status.notes.push_back("有 " + std::to_string(gop.unassociated_bytes) + " 字节未能关联到帧");
    return status;
}

// 色彩与 HDR。
DimensionStatus BuildColorHdrStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_color_hdr)
        return model::MakeSkippedDimension(AnalysisDimension::ColorHdr, "色彩与 HDR 选项已关闭");
    const model::ColorHdrAnalysis& color_hdr = ctx.result.color_hdr;
    if (!color_hdr.analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::ColorHdr, "没有视频轨，或容器未提供色彩字段");
    DimensionStatus status;
    status.dimension = AnalysisDimension::ColorHdr;
    status.executed = true;
    status.capability = color_hdr.hdr.analyzed || color_hdr.color.analyzed ? AnalysisCapability::Supported
                                                                           : AnalysisCapability::Partial;
    status.stream_indices.push_back(color_hdr.stream_index);
    for (const std::string& note : color_hdr.notes)
        status.notes.push_back(note);
    // ❗只有 PQ 才把静态元数据缺失记成"结论不完整"：HLG 与 SDR 本来就不带
    // SMPTE ST 2086 / MaxCLL-MaxFALL，DV 由 RPU 提供动态元数据。以前给所有流
    // 都写 failure_reason，正常 HLG/SDR 文件在报告里被误标成不可信结论。
    if (color_hdr.color.IsPqTransfer() && !color_hdr.hdr.dolby_vision.present && !color_hdr.StaticMetadataComplete()) {
        status.failure_reason = "PQ 静态元数据不完整（缺少 MasteringDisplay 或 MaxCLL/MaxFALL）";
    }
    return status;
}

// 视觉画质 QC（无参考全文件画面体检）。
//
// 与其它维度不同，这一项的"覆盖"是**解码覆盖率**：analyzed_frames 是真正参与
// 分析的采样帧数，total_frames 是本次实际解码出来的帧数。按 sample_fps 抽帧时
// 覆盖率天然小于 1，此时评级必须是 Partial —— 否则"抽样看了一半画面"会被当成
// "逐帧看完全片都没问题"（MarkConclusive 也会因此判成可信）。
DimensionStatus BuildVisualQualityStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_visual_qc) {
        return model::MakeSkippedDimension(AnalysisDimension::VisualQuality,
                                           "画质 QC 选项已关闭（需要完整解码视频，默认关闭）");
    }
    if (ctx.result.VideoStreamCount() <= 0 || ctx.result.primary_video_stream_index < 0)
        return model::MakeSkippedDimension(AnalysisDimension::VisualQuality, "没有视频流");
    const model::VisualDefectReport& report = ctx.result.visual_qc;
    if (!report.analyzed || report.analyzed_frames <= 0) {
        return model::MakeFailedDimension(AnalysisDimension::VisualQuality,
                                          "视频解码没有产出可用帧（可能缺少解码器或像素格式不支持）", 1);
    }

    DimensionStatus status;
    status.dimension = AnalysisDimension::VisualQuality;
    status.executed = true;
    status.stream_indices.push_back(ctx.result.primary_video_stream_index);
    status.scope_unit = "帧";
    status.units_scanned = report.analyzed_frames;
    // 分母不能只用"这次实际解码出多少帧"：解码中途解不开的包会让解码帧数一起变小，
    // 于是"丢了 8% 的帧"照样算出 100% 覆盖。优先用「实测时长 × 实测帧率」推出
    // 本该解出多少帧；推不出来（无帧率 / 时长未知 / 裸流）才退回解码帧数。
    int64_t expected_frames = 0;
    {
        const model::StreamDigest* video = ctx.result.FirstVideoStream();
        // 时长优先取**视频流自己的**时长：容器时长取的是最长轨，视频 60s + 音频 62s
        // 的文件用 62s 乘帧率会把应解帧数算大 3%，正常文件也会被判成"覆盖不全"。
        // 其次用桶算出的实测时长，最后才退回容器声明时长。
        double duration = (video != nullptr && video->duration_seconds > 0.0) ? video->duration_seconds : 0.0;
        if (duration <= 0.0)
            duration = ctx.measured_duration;
        if (duration <= 0.0)
            duration = ctx.result.duration_seconds;
        if (video != nullptr && video->avg_fps > 0.0 && duration > 0.0)
            expected_frames = static_cast<int64_t>(video->avg_fps * duration + 0.5);
    }
    const int64_t decoded_frames = report.total_frames > 0 ? report.total_frames : 0;
    status.units_total = std::max(expected_frames, decoded_frames);
    status.has_coverage = status.units_total > 0;
    if (status.has_coverage && status.units_total > 0) {
        status.coverage_ratio =
            std::min(1.0, static_cast<double>(status.units_scanned) / static_cast<double>(status.units_total));
    }

    const int severe = report.CountBySeverity(model::VisualDefectSeverity::Error) +
                       report.CountBySeverity(model::VisualDefectSeverity::Critical);
    // 缺陷不算 failures。failures 记的是"这个维度有没有扫失败"（解码报错、帧降采样失败），
    // 而"检出 3 条 Error 冻结"恰恰是扫描**成功**给出的结论 —— 把缺陷数塞进 failures 会让
    // MarkConclusive 把维度判成"结论不可用"，报告出现"已逐帧扫完全片、检出严重缺陷、
    // 结论却不可作通过用"这种自相矛盾的表述。缺陷数量留在 notes，能否通过由规则层回答。
    const int64_t decode_failures = report.decode.packets_failed + report.decode.frames_failed;
    status.failures = decode_failures;

    std::string decode_gap_text;
    if (decode_failures > 0) {
        decode_gap_text = "有 " + std::to_string(report.decode.packets_failed) + " 个包解码失败、" +
                          std::to_string(report.decode.frames_failed) + " 帧取样失败";
        if (report.decode.first_failure_seconds >= 0.0) {
            decode_gap_text += "（首个在 " + FormatSeconds(report.decode.first_failure_seconds) + "，最后在 " +
                               FormatSeconds(report.decode.last_failure_seconds) + "）";
        }
    }

    // 覆盖率的分母来自「时长 × 帧率」，本身是估算值：容器时长常比视频轨长（音轨尾部），
    // 帧率也常是标称值（写 24 实际 23.976）。实测 150 个合法样本里有 6 个落在 96.6%~98.7%，
    // 全部零解码失败 —— 那是估算误差，不是"有帧没看过"。所以三件事分开判：
    //   1) 抽样：analyzed < decoded —— 本来就没打算逐帧看，必须 Partial；
    //   2) 解码失败：有证据的缺口，必须 Partial 并写明受影响时间段；
    //   3) 仅帧数缺口：只有缺口大到估算误差解释不了（>10%）才降级。
    const double sampled_ratio =
        decoded_frames > 0 ? static_cast<double>(report.analyzed_frames) / static_cast<double>(decoded_frames) : 1.0;
    const double decoded_ratio =
        status.units_total > 0 ? static_cast<double>(decoded_frames) / static_cast<double>(status.units_total) : 1.0;
    constexpr double kUnexplainedDeficit = 0.10;

    if (status.has_coverage && sampled_ratio < 0.99) {
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = "按 " + std::to_string(report.analyzed_frames) + "/" + std::to_string(decoded_frames) +
                                " 帧抽样分析（覆盖 " + std::to_string(static_cast<int>(status.coverage_ratio * 100.0)) +
                                "%），未逐帧检查全片画面";
    } else if (decode_failures > 0) {
        // 覆盖率看着是满的，但有包根本没解出来：受影响片段是"没看过"而不是"没问题"，
        // 这一维度的结论必须降成部分覆盖，并写明落在哪一段。
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = decode_gap_text + "，受影响片段未参与画面分析";
    } else if (decoded_ratio < 1.0 - kUnexplainedDeficit) {
        // 没有任何解码错误，却少了一成以上的帧：那就不是帧率/时长取整能解释的了。
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = "按视频时长与帧率应解 " + std::to_string(status.units_total) + " 帧，实际解出 " +
                                std::to_string(decoded_frames) + " 帧（缺口 " +
                                std::to_string(static_cast<int>((1.0 - decoded_ratio) * 100.0)) +
                                "%），且没有解码错误记账，缺口原因未知";
    } else {
        status.capability = AnalysisCapability::Supported;
    }
    if (report.dropped_frames > 0)
        status.notes.push_back("有 " + std::to_string(report.dropped_frames) + " 帧因队列满被丢弃");

    status.notes.push_back("分析 " + std::to_string(report.analyzed_frames) + " 个采样帧（共解码 " +
                           std::to_string(report.total_frames) + " 帧），检出 " +
                           std::to_string(report.defects.size()) + " 条画面缺陷");
    if (severe > 0)
        status.notes.push_back("其中严重缺陷 " + std::to_string(severe) + " 条");
    return status;
}

// 音频 QC（多音轨：覆盖 M/N 条）。
//
// audio_tracks_analyzed / audio_tracks_total 是**调用参数**而不是 result 字段：
// 它们是"这次真的解了哪几条轨"的运行时事实，由管线数出来，不落在结果对象里。
//
// 2026-10-31：以前这里的能力评级只检查主轨（audio_qc）的 coverage / 解码错误，
// 于是主轨完整、次轨只解出部分 PCM 时维度仍会判成 Supported —— 与规则层"逐轨
// 判定"的口径分裂。现在与规则层共用 audio_qc_streams 这一份事实：取所有已分析
// 轨道里最低的覆盖率与全部失败计数。没有逐轨数据（旧结果/单测）时回退主轨。
DimensionStatus BuildAudioQcStatus(const DimensionContext& ctx, int audio_tracks_analyzed, int audio_tracks_total) {
    if (!ctx.options.analyze_audio_qc)
        return model::MakeSkippedDimension(AnalysisDimension::AudioQc, "音频 QC 选项已关闭");
    if (audio_tracks_total <= 0)
        return model::MakeSkippedDimension(AnalysisDimension::AudioQc, "没有音频流");
    const model::AudioQcResult& main_track = ctx.result.audio_qc;
    DimensionStatus status;
    status.dimension = AnalysisDimension::AudioQc;
    status.executed = true;
    status.scope_unit = "轨";
    status.units_scanned = audio_tracks_analyzed;
    status.units_total = audio_tracks_total;
    status.has_coverage = true;
    status.coverage_ratio = static_cast<double>(audio_tracks_analyzed) / static_cast<double>(audio_tracks_total);
    const bool all_tracks = (audio_tracks_analyzed == audio_tracks_total);

    bool any_pcm = false;
    bool any_partial = false;
    bool any_failed = false;
    double min_coverage = 1.0;
    int64_t failures = 0;

    if (!ctx.result.audio_qc_streams.empty()) {
        for (const model::AudioQcResult& qc : ctx.result.audio_qc_streams) {
            if (!qc.analyzed) {
                if (qc.completeness == model::AudioQcResult::Completeness::Failed ||
                    qc.completeness == model::AudioQcResult::Completeness::Unsupported) {
                    any_failed = true;
                } else {
                    any_partial = true; // 这条轨没产出可统计的 PCM
                }
                continue;
            }
            any_pcm = true;
            min_coverage = std::min(min_coverage, qc.coverage_ratio);
            failures += qc.decode_error_packets + qc.decode_error_frames + qc.dropped_frames;
            // Completeness::NotRun 视为"分析器未填该字段"（旧结果/合成样本），不据此降级；
            // 只有显式的 Partial / Failed / Unsupported 才算不完整。
            if (qc.completeness != model::AudioQcResult::Completeness::Complete &&
                qc.completeness != model::AudioQcResult::Completeness::NotRun) {
                any_partial = true;
            }
            if (qc.coverage_ratio < 0.99)
                any_partial = true;
        }
    } else {
        // 兼容旧结果/单测：只有主轨兼容字段时按主轨算（与拆函数前的判据一致）。
        any_pcm = main_track.analyzed;
        min_coverage = main_track.analyzed ? main_track.coverage_ratio : 0.0;
        failures = main_track.decode_error_packets + main_track.decode_error_frames + main_track.dropped_frames;
        if (main_track.analyzed && min_coverage < 0.99)
            any_partial = true;
        if (!main_track.analyzed && main_track.completeness == model::AudioQcResult::Completeness::Failed)
            any_failed = true;
    }

    if (audio_tracks_analyzed == 0) {
        status.capability = AnalysisCapability::Failed;
        status.failures = 1;
        status.failure_reason = "所有音轨都未能解出 PCM";
    } else if (all_tracks && any_pcm && !any_partial && !any_failed && min_coverage >= 0.99) {
        status.capability = AnalysisCapability::Supported;
    } else {
        status.capability = AnalysisCapability::Partial;
        if (!all_tracks) {
            status.failure_reason = "只分析了 " + std::to_string(audio_tracks_analyzed) + "/" +
                                    std::to_string(audio_tracks_total) + " 条音轨";
        } else if (!any_pcm) {
            status.failure_reason = "已分析音轨都没有产出可统计的 PCM";
        } else if (min_coverage < 0.99) {
            status.failure_reason =
                "部分音轨的 PCM 覆盖率不足（最低 " + std::to_string(static_cast<int>(min_coverage * 100.0)) + "%）";
        } else {
            status.failure_reason = "部分音轨的 PCM QC 未完整完成";
        }
    }
    status.failures += failures;
    if (status.failures > 0)
        status.notes.push_back("解码失败/丢帧合计 " + std::to_string(status.failures));
    for (size_t i = 0; i < ctx.result.audio_qc_stream_indices.size(); ++i)
        status.stream_indices.push_back(ctx.result.audio_qc_stream_indices[i]);
    return status;
}

// 音频位流参数。
DimensionStatus BuildAudioBitstreamStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_audio_bitstream)
        return model::MakeSkippedDimension(AnalysisDimension::AudioBitstream, "音频位流分析选项已关闭");
    if (!ctx.result.audio_bitstream_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::AudioBitstream, "没有音频流");
    const model::AudioBitstreamResult& bitstream = ctx.result.audio_bitstream;
    DimensionStatus status;
    status.dimension = AnalysisDimension::AudioBitstream;
    status.executed = true;
    status.scope_unit = "轨";
    status.units_scanned = static_cast<int64_t>(bitstream.streams.size());
    status.units_total = status.units_scanned;
    status.has_coverage = true;
    status.coverage_ratio = 1.0;
    int64_t invalid = 0;
    int64_t unsupported = 0;
    int64_t mismatched = 0;
    for (const model::AudioBitstreamStream& stream : bitstream.streams) {
        invalid += stream.invalid_packets;
        unsupported += stream.unsupported_packets;
        if (stream.container_mismatch)
            ++mismatched;
        status.stream_indices.push_back(stream.stream_index);
    }
    status.failures = invalid;
    // 全部轨道都是"未实现逐帧解析"的编码时只能算 Partial：容器参数有了，
    // 但"码流自己声明什么"这个核心问题没答。
    if (bitstream.parsed_stream_count == 0 && unsupported > 0) {
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = "该编码尚未实现逐帧位流头解析，只做了容器参数登记";
    } else if (invalid > 0) {
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = std::to_string(invalid) + " 个包帧头校验失败";
    } else {
        status.capability = AnalysisCapability::Supported;
    }
    if (mismatched > 0)
        status.notes.push_back(std::to_string(mismatched) + " 条音轨的位流声明与容器声明不一致");
    for (const std::string& note : bitstream.notes)
        status.notes.push_back(note);
    return status;
}

// 字幕。
DimensionStatus BuildSubtitleStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_subtitle)
        return model::MakeSkippedDimension(AnalysisDimension::Subtitle, "字幕分析选项已关闭");
    if (!ctx.result.subtitle_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::Subtitle, "没有字幕流");
    const model::SubtitleAnalysisResult& subtitle = ctx.result.subtitle;
    DimensionStatus status;
    status.dimension = AnalysisDimension::Subtitle;
    status.executed = true;
    status.capability = subtitle.error_message.empty() ? AnalysisCapability::Supported : AnalysisCapability::Partial;
    status.scope_unit = "轨";
    status.units_scanned = static_cast<int64_t>(subtitle.streams.size());
    status.units_total = status.units_scanned;
    status.has_coverage = true;
    status.coverage_ratio = 1.0;
    status.failure_reason = subtitle.error_message;
    return status;
}

// 时码与章节。
DimensionStatus BuildTimecodeStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_timecode)
        return model::MakeSkippedDimension(AnalysisDimension::Timecode, "时码分析选项已关闭");
    if (!ctx.result.timecode_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::Timecode, "没有时码轨或章节");
    DimensionStatus status;
    status.dimension = AnalysisDimension::Timecode;
    status.executed = true;
    status.capability =
        ctx.result.timecode.error_message.empty() ? AnalysisCapability::Supported : AnalysisCapability::Partial;
    status.failure_reason = ctx.result.timecode.error_message;
    return status;
}

// 辅助数据（data / metadata 轨）。
DimensionStatus BuildAuxiliaryDataStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_aux_data)
        return model::MakeSkippedDimension(AnalysisDimension::AuxiliaryData, "辅助数据分析选项已关闭");
    if (!ctx.result.aux_data_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::AuxiliaryData, "没有 data/metadata 轨");
    const model::AuxiliaryDataResult& aux = ctx.result.aux_data;
    DimensionStatus status;
    status.dimension = AnalysisDimension::AuxiliaryData;
    status.executed = true;
    status.capability = aux.parse_error_count > 0 ? AnalysisCapability::Partial : AnalysisCapability::Supported;
    status.failures = aux.parse_error_count;
    status.failure_reason = aux.error_message;
    return status;
}

// MP4 样本表。
DimensionStatus BuildMp4SampleTableStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_mp4_sample_table)
        return model::MakeSkippedDimension(AnalysisDimension::Mp4SampleTable, "MP4 样本表校验选项已关闭");
    if (!ctx.result.mp4_samples_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::Mp4SampleTable, "不是 MP4 家族容器");
    const model::Mp4SampleTableResult& samples = ctx.result.mp4_samples;
    DimensionStatus status;
    status.dimension = AnalysisDimension::Mp4SampleTable;
    status.executed = true;
    status.capability = samples.valid ? AnalysisCapability::Supported : AnalysisCapability::Failed;
    status.scope_unit = "轨";
    status.units_scanned = static_cast<int64_t>(samples.tracks.size());
    status.units_total = status.units_scanned;
    status.has_coverage = true;
    status.coverage_ratio = 1.0;
    if (!samples.valid) {
        status.failure_reason = samples.error_message;
        status.failures = 1;
    }
    for (const model::Mp4TrackSampleTable& track : samples.tracks) {
        if (track.samples_truncated)
            status.notes.push_back("轨 " + std::to_string(track.track_id) + " 的样本表被上限截断");
    }
    return status;
}

// MPEG-TS 传输层。
DimensionStatus BuildTsTransportStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_ts_transport)
        return model::MakeSkippedDimension(AnalysisDimension::TsTransport, "TS 传输层体检选项已关闭");
    const model::TransportStreamInfo& ts = ctx.result.ts_transport;
    if (!ts.applicable)
        return model::MakeSkippedDimension(AnalysisDimension::TsTransport, "不是 MPEG-TS 容器");
    DimensionStatus status;
    status.dimension = AnalysisDimension::TsTransport;
    status.executed = ts.analyzed;
    status.capability = !ts.analyzed ? AnalysisCapability::Failed
                                     : (ts.scan_complete ? AnalysisCapability::Supported : AnalysisCapability::Partial);
    status.scope_unit = "包";
    status.units_scanned = static_cast<int64_t>(ts.scanned_packets);
    status.units_total = static_cast<int64_t>(ts.estimated_packets);
    status.has_coverage = status.units_total > 0;
    if (status.has_coverage && status.units_total > 0) {
        status.coverage_ratio =
            std::min(1.0, static_cast<double>(status.units_scanned) / static_cast<double>(status.units_total));
    }
    status.failures = static_cast<int64_t>(ts.sync_loss + ts.continuity_errors);
    status.failure_reason = ts.error_message;
    return status;
}

// 流媒体包（HLS / DASH）。
DimensionStatus BuildStreamingStatus(const DimensionContext& ctx) {
    if (!ctx.options.analyze_streaming_package)
        return model::MakeSkippedDimension(AnalysisDimension::Streaming, "流媒体包分析选项已关闭");
    if (!ctx.result.streaming_analyzed)
        return model::MakeSkippedDimension(AnalysisDimension::Streaming, "输入不是 HLS/DASH 清单");
    // "已执行"这一支的构造口径与流媒体清单路径（StreamingManifestScan，不经过本装配器）
    // 共用同一个函数，免得两条路径各写一遍、改一处漏一处。
    return BuildStreamingDimensionStatus(ctx.result.streaming_package);
}

// 容器体检（AVI / FLV / ASF / OGG / MKV / MXF / MPEG-PS）。
//
// 七种容器的体检结构体字段名是同一套（analyzed / scan_complete），列成一张表。
//
// ❗ 别再手抄两串 `||`（一轮 any、一轮 complete）：2026-10-30 的 bug 就是这么来的 ——
// ContainerDiagnosticsInfo 加了 mxf / mpeg_ps 两个成员，两串都忘了跟着改，于是
// MXF 文件的 container.mxf.* 规则照常跑、照常报缺陷，这里却判成"不是
// AVI/FLV/ASF/OGG/MKV 容器，未执行"，报告自相矛盾。表只有一处，未执行文案也由它
// 生成，不会再出现"文案里列的格式"与"真正参与判定的格式"不一致。
DimensionStatus BuildLegacyContainerStatus(const DimensionContext& ctx) {
    const model::ContainerDiagnosticsInfo& diag = ctx.result.container_diagnostics;
    struct FormatFacts {
        const char* label;
        bool analyzed;
        bool scan_complete;
    };
    const FormatFacts formats[] = {
        {"AVI", diag.avi.analyzed, diag.avi.scan_complete},
        {"FLV", diag.flv.analyzed, diag.flv.scan_complete},
        {"ASF", diag.asf.analyzed, diag.asf.scan_complete},
        {"OGG", diag.ogg.analyzed, diag.ogg.scan_complete},
        {"MKV", diag.mkv.analyzed, diag.mkv.scan_complete},
        {"MXF", diag.mxf.analyzed, diag.mxf.scan_complete},
        {"MPEG-PS", diag.mpeg_ps.analyzed, diag.mpeg_ps.scan_complete},
    };
    bool any = false;
    std::string supported;
    for (const FormatFacts& format : formats) {
        any = any || format.analyzed;
        if (!supported.empty())
            supported += "/";
        supported += format.label;
    }
    if (!any) {
        return model::MakeSkippedDimension(AnalysisDimension::LegacyContainer,
                                           "不是 " + supported + " 容器，或该格式无需额外体检");
    }
    DimensionStatus status;
    status.dimension = AnalysisDimension::LegacyContainer;
    status.executed = true;
    status.capability = AnalysisCapability::Supported;
    status.scope_unit = "文件";
    status.units_scanned = 1;
    status.units_total = 1;
    status.has_coverage = true;
    status.coverage_ratio = 1.0;
    bool complete = true;
    for (const FormatFacts& format : formats)
        complete = complete && (!format.analyzed || format.scan_complete);
    if (!complete) {
        status.capability = AnalysisCapability::Partial;
        status.failure_reason = "结构扫描未跑完（文件过大或中途遇到畸形数据）";
    }
    return status;
}

// 一次把所有维度造出来 —— **这里的顺序就是报告里章节的顺序**。
//
// 两条不显然的约定（有 DimensionAggregation.DimensionsAppearInTheDocumentedOrder 钉死）：
//   * FrameOrder 紧跟在 FrameStructure 之后：两者是同一次包扫描产出的两类结论，读者按
//     "帧结构 -> 帧顺序"连着看才对得上（枚举值 FrameOrder 排在末尾只是因为已发布的
//     取值不能重排）；
//   * LegacyContainer 放最后：它只对七种老容器适用，放最后不打断逐轨的叙事。
std::vector<DimensionStatus> BuildAllDimensions(const DimensionContext& ctx, int audio_tracks_analyzed,
                                                int audio_tracks_total) {
    std::vector<DimensionStatus> out;
    out.reserve(static_cast<size_t>(AnalysisDimension::Count));
    out.push_back(BuildFileProbeStatus(ctx));
    out.push_back(BuildContainerStructureStatus());
    out.push_back(BuildVideoBitstreamStatus(ctx));
    out.push_back(BuildFrameStructureStatus(ctx));
    out.push_back(BuildFrameOrderStatus(ctx));
    out.push_back(BuildParameterTimelineStatus(ctx));
    out.push_back(BuildBitrateGopStatus(ctx));
    out.push_back(BuildColorHdrStatus(ctx));
    // 画质 QC 紧跟色彩与 HDR：两者都是"画面"层的结论（前者只读元数据，后者看画面内容）。
    out.push_back(BuildVisualQualityStatus(ctx));
    out.push_back(BuildAudioQcStatus(ctx, audio_tracks_analyzed, audio_tracks_total));
    out.push_back(BuildAudioBitstreamStatus(ctx));
    out.push_back(BuildSubtitleStatus(ctx));
    out.push_back(BuildTimecodeStatus(ctx));
    out.push_back(BuildAuxiliaryDataStatus(ctx));
    out.push_back(BuildMp4SampleTableStatus(ctx));
    out.push_back(BuildTsTransportStatus(ctx));
    out.push_back(BuildStreamingStatus(ctx));
    out.push_back(BuildLegacyContainerStatus(ctx));
    return out;
}

} // namespace

AnalysisResultAssembler::AnalysisResultAssembler(model::AnalysisResult& result, const AnalysisOptions& options)
    : result_(result), options_(options) {
}

double AnalysisResultAssembler::FinalizeBuckets(const ScanBuckets& buckets, double interval_seconds) {
    if (result_.total_packets > 0) {
        result_.avg_packet_bytes =
            static_cast<double>(result_.total_bytes) / static_cast<double>(result_.total_packets);
    }
    const double measured_duration =
        (result_.duration_seconds > 0.0)
            ? result_.duration_seconds
            : ((buckets.last_bucket_index >= 0)
                   ? (static_cast<double>(buckets.last_bucket_index) + 1.0) * interval_seconds
                   : 0.0);
    // 裸流、无 STREAMINFO 的 FLAC 等容器不声明时长。这里把逐桶实测时长写回结果，
    // 否则报告与 QC 规则会看到 duration=0，把合法素材误判成「时长异常」。
    if (result_.duration_seconds <= 0.0 && measured_duration > 0.0)
        result_.duration_seconds = measured_duration;
    if (result_.overall_bitrate_bps <= 0 && measured_duration > 0.0) {
        result_.overall_bitrate_bps = static_cast<int64_t>(result_.total_bytes * 8 / measured_duration);
    }
    for (auto& digest : result_.streams) {
        // 先补时长再算码率: 容器不声明逐流时长时，码率必须以实测时长兜底，
        // 否则 bitrate_bps 会停在 0 并触发 video.bitrate.low_bpp 误报。
        if (digest.duration_seconds <= 0.0)
            digest.duration_seconds = measured_duration;
        if (digest.bitrate_bps <= 0 && digest.duration_seconds > 0.0 && digest.byte_count > 0) {
            digest.bitrate_bps = static_cast<int64_t>(digest.byte_count * 8 / digest.duration_seconds);
        }
    }

    const double kbps_per_byte_per_sec = 8.0 / 1000.0 / interval_seconds;
    result_.total_bitrate_kbps.name = "total_bitrate";
    result_.total_bitrate_kbps.unit = "kbps";
    result_.video_bitrate_kbps.name = "video_bitrate";
    result_.video_bitrate_kbps.unit = "kbps";
    result_.video_fps.name = "video_fps";
    // 单位仍是 fps，但数值来自**主视频轨的包率**：demux 层拿不到可靠的逐秒帧数，
    // 一个包可能含多帧。消费方（UI/规则）要把这条曲线当作估算值，不能当精确帧率。
    result_.video_fps.unit = "fps(估算)";
    result_.total_bitrate_kbps.Reserve(buckets.by_second.size());
    result_.video_bitrate_kbps.Reserve(buckets.by_second.size());
    result_.video_fps.Reserve(buckets.by_second.size());
    for (const auto& [index, bucket] : buckets.by_second) {
        const double t = static_cast<double>(index) * interval_seconds;
        result_.total_bitrate_kbps.Add(t, static_cast<double>(bucket.total_bytes) * kbps_per_byte_per_sec);
        result_.video_bitrate_kbps.Add(t, static_cast<double>(bucket.video_bytes) * kbps_per_byte_per_sec);
        result_.video_fps.Add(t, static_cast<double>(bucket.video_packets) / interval_seconds);
    }
    // 覆盖率分母用 last_bucket_index，不受截断影响；曲线本身只有前
    // kMaxBuckets 个桶，截断时 result_.series_truncated=true 明确告诉报告读者。
    result_.series_truncated = buckets.truncated;
    // 覆盖率的公共分母：容器没给时长时这就是唯一可信的实测时长
    measured_duration_ = measured_duration;
    return measured_duration;
}

void AnalysisResultAssembler::FinalizeTimeline(TimelineAnalyzer& timeline_analyzer) {
    timeline_analyzer.Finish();
    result_.timeline = timeline_analyzer.result();
}

void AnalysisResultAssembler::FinalizeGopFrames() {
    if (result_.max_gop_frames == 0 && !result_.gop_frame_sizes.empty()) {
        result_.max_gop_frames = *std::max_element(result_.gop_frame_sizes.begin(), result_.gop_frame_sizes.end());
    }
}

void AnalysisResultAssembler::FinalizeBitrateGop(BitrateGopAnalyzer& bitrate_gop, int video_stream_index) {
    if (!options_.analyze_bitrate_gop || video_stream_index < 0)
        return;
    result_.bitrate_gop = bitrate_gop.Finish();
    LOG_INFO("码率与 GOP 分析: frames=" + std::to_string(result_.bitrate_gop.total_frames) +
             " gops=" + std::to_string(result_.bitrate_gop.gop_count) +
             " retained=" + std::to_string(result_.bitrate_gop.gops.size()) +
             (result_.bitrate_gop.gops_truncated ? "(明细已截断)" : "") +
             " anomalies=" + std::to_string(result_.bitrate_gop.anomalies.size()));
}

void AnalysisResultAssembler::FinalizeAudioQc(const std::vector<AudioQcTrackInput>& tracks,
                                              int primary_audio_stream_index, int audio_tracks_total) {
    if (!options_.analyze_audio_qc) {
        result_.audio_qc = model::AudioQcResult{};
        result_.audio_qc.notes.push_back("音频 QC 未启用（分析选项关闭）");
        return;
    }
    if (tracks.empty()) {
        result_.audio_qc = model::AudioQcResult{};
        if (primary_audio_stream_index < 0)
            result_.audio_qc.notes.push_back("没有音频流，跳过音频 QC");
        else
            result_.audio_qc.notes.push_back("音频解码器打开失败，未执行音频 QC");
        return;
    }

    const model::StreamDigest* video = result_.FirstVideoStream();
    result_.audio_qc_streams.clear();
    result_.audio_qc_stream_indices.clear();
    result_.audio_qc_tracks_total = audio_tracks_total;
    result_.audio_qc_tracks_analyzed = 0;

    for (const AudioQcTrackInput& track : tracks) {
        if (track.analyzer == nullptr)
            continue;
        const model::StreamDigest* audio =
            (track.stream_index >= 0 && track.stream_index < static_cast<int>(result_.streams.size()))
                ? &result_.streams[static_cast<size_t>(track.stream_index)]
                : nullptr;
        // 每条轨用自己的时长做"音频 vs 视频"偏差判定：多音轨时各轨时长本来就可以不同
        // （评论轨常常比正片短），拿主轨时长去比会造出一堆假不一致。
        track.analyzer->SetDurations(audio ? audio->duration_seconds : 0.0, result_.duration_seconds,
                                     video ? video->duration_seconds : 0.0, video != nullptr);
        model::AudioQcResult one = track.analyzer->Finish();
        if (!one.analyzed) {
            one.notes.push_back(track.decoder_ready ? "音频解码未产出 PCM，未执行音频 QC"
                                                    : "音频解码器打开失败，未执行音频 QC");
        }
        if (track.rate_changed)
            one.notes.push_back("音频采样率/声道数中途改变，部分样本未参与统计");
        if (one.analyzed)
            ++result_.audio_qc_tracks_analyzed;
        result_.audio_qc_streams.push_back(std::move(one));
        result_.audio_qc_stream_indices.push_back(track.stream_index);
    }

    // 主轨那一份单独拎出来（顺序上它就是第一个 analyzed 的；若主轨解码失败，
    // 退而从后面几条里挑第一条 —— 但 stream_index 必须与 primary 一致才认，
    // 否则宁可用第一条已分析的并标注，免得把别人的数据当主轨结论）。
    bool assigned = false;
    for (size_t i = 0; i < result_.audio_qc_streams.size(); ++i) {
        if (result_.audio_qc_stream_indices[i] == primary_audio_stream_index) {
            result_.audio_qc = result_.audio_qc_streams[i];
            assigned = true;
            break;
        }
    }
    if (!assigned && !result_.audio_qc_streams.empty()) {
        result_.audio_qc = result_.audio_qc_streams.front();
    }
    if (result_.audio_qc_tracks_total > result_.audio_qc_tracks_analyzed && result_.audio_qc_tracks_analyzed > 0) {
        result_.audio_qc.notes.push_back("只分析了 " + std::to_string(result_.audio_qc_tracks_analyzed) + "/" +
                                         std::to_string(result_.audio_qc_tracks_total) + " 条音轨");
    }
    LOG_INFO("音频 QC: " + result_.audio_qc.ToString());
    for (size_t i = 0; i < result_.audio_qc_streams.size(); ++i) {
        if (result_.audio_qc_stream_indices[i] == primary_audio_stream_index)
            continue;
        LOG_INFO("音频 QC(流#" + std::to_string(result_.audio_qc_stream_indices[i]) +
                 "): " + result_.audio_qc_streams[i].ToString());
    }
}

void AnalysisResultAssembler::FinalizeParameterTimelines(const std::vector<model::ParameterTimeline>& timelines) {
    result_.parameter_timelines = timelines;
    for (const model::ParameterTimeline& timeline : result_.parameter_timelines) {
        LOG_INFO(timeline.Summary());
    }
}

void AnalysisResultAssembler::FinalizeFrameOrder(const std::vector<model::FrameOrderTimeline>& timelines) {
    result_.frame_order_timelines = timelines;
    for (const model::FrameOrderTimeline& timeline : result_.frame_order_timelines) {
        LOG_INFO(timeline.Summary());
    }
}

void AnalysisResultAssembler::FinalizeAudioBitstream(AudioBitstreamAnalyzer& audio_bitstream, int audio_stream_index) {
    if (!options_.analyze_audio_bitstream)
        return;
    result_.audio_bitstream = audio_bitstream.Finish();
    // 没有音频流时 analyzed 已经是 false，这里只在"有流且真的跑过"时才置位 ——
    // QC 规则靠这个标志区分"没跑"和"跑了但没解析出东西"。
    result_.audio_bitstream_analyzed = result_.audio_bitstream.analyzed && !result_.audio_bitstream.streams.empty();
    if (!result_.audio_bitstream_analyzed)
        return;

    // dialnorm 与实测响度的差值必须在这里算：只有收尾时两者都在手上。
    //
    // 多音轨：每条流各自找**自己那条轨**的实测积分响度。以前固定拿主轨的响度去减
    // 任意一条 AC-3 轨的 dialnorm，第二条轨要么算不出来（被 continue 掉），
    // 要么算出来也是错的（拿 A 轨实测减 B 轨声明）。这里按 stream_index 配对，
    // 配不上就不给结论。
    for (model::AudioBitstreamStream& stream : result_.audio_bitstream.streams) {
        const model::AudioQcResult* measured = nullptr;
        for (size_t i = 0; i < result_.audio_qc_stream_indices.size() && i < result_.audio_qc_streams.size(); ++i) {
            if (result_.audio_qc_stream_indices[i] == stream.stream_index) {
                measured = &result_.audio_qc_streams[i];
                break;
            }
        }
        if (!stream.has_dialnorm || measured == nullptr || !measured->analyzed) {
            stream.dialnorm_delta_lu = 0.0;
            stream.dialnorm_delta_available = false;
            continue;
        }
        if (measured->integrated_lufs <= model::kSilenceLufs + 1.0) {
            stream.dialnorm_delta_available = false;
            continue;
        }
        // dialnorm 是"节目平均对白电平相对满刻度的偏移"，与积分响度直接相减即为
        // 交付里真正要看的偏差（dialnorm 声明 -27 而实测 -20 → +7，说明声明过期）。
        stream.dialnorm_delta_lu = measured->integrated_lufs - static_cast<double>(stream.dialnorm_dbfs);
        stream.dialnorm_delta_available = true;
        if (std::abs(stream.dialnorm_delta_lu) >= 3.0) {
            const std::string text = "dialnorm 声明 " + std::to_string(stream.dialnorm_dbfs) + " dBFS，实测积分响度 " +
                                     std::to_string(static_cast<int>(std::lround(measured->integrated_lufs))) +
                                     " LUFS，差 " +
                                     std::to_string(static_cast<int>(std::lround(stream.dialnorm_delta_lu))) + " LU";
            bool exists = false;
            for (const std::string& existing : stream.inconsistencies) {
                if (existing == text)
                    exists = true;
            }
            if (!exists)
                stream.inconsistencies.push_back(text);
        }
    }
    LOG_INFO(result_.audio_bitstream.ToString());
}

void AnalysisResultAssembler::FinalizeColorHdr(ColorHdrAnalyzer& color_hdr, int color_video_stream_index) {
    if (!options_.analyze_color_hdr || color_video_stream_index < 0)
        return;
    result_.color_hdr = color_hdr.Finish();
    LOG_INFO("色彩与 HDR: " + result_.color_hdr.ToString());
}

void AnalysisResultAssembler::FinalizeVisualQc(VisualDefectAnalyzer& visual_qc, int video_stream_index,
                                               int64_t decoded_frames, const model::VisualDecodeStats& decode) {
    if (!options_.analyze_visual_qc || video_stream_index < 0)
        return;
    result_.visual_qc = visual_qc.Snapshot();
    // Snapshot() 不知道"送进来多少帧"与"有效画面区域"（那是管线侧的事实），这里补齐。
    // total_frames 是维度覆盖率的分母之一：缺了它 BuildVisualQualityStatus 只能不给覆盖率。
    result_.visual_qc.total_frames = static_cast<int>(decoded_frames);
    result_.visual_qc.effective_area = visual_qc.EffectiveArea();
    // 解码失败记账同样来自管线：包解不开的片段是"没看过"，不是"没问题"。
    result_.visual_qc.decode = decode;
    if (result_.visual_qc.duration_seconds <= 0.0 && result_.duration_seconds > 0.0)
        result_.visual_qc.duration_seconds = result_.duration_seconds;

    // 离线路径的冻结复核：整段（≥90%）落在主音轨静音里的冻结候选，按"片尾静帧/
    // 停格"降级为 Info —— 与实时路径 audio_silent 的语义一致，并且 Info 不参与
    // visual.* 规则（见 QcRuleEngineCheckVideo）。没有音频流/音频没跑过时无从判断，
    // 保持原判（宁可报出来）。
    //
    // 但静音只能当**辅助证据**：片中的冻结配合同步静音，恰恰是"音画同时中断"
    // 最典型的样子（编码器/封装一起丢了这一段），一律降成 Info 会把真实故障洗白。
    // 所以只有落在片头/片尾窗口里的静音冻结才按停格降级，片中保留原判并注明原因。
    const double media_duration =
        result_.duration_seconds > 0.0 ? result_.duration_seconds : result_.visual_qc.duration_seconds;
    constexpr double kHeadWindowSeconds = 2.0;
    constexpr double kTailWindowSeconds = 3.0;

    // 片头/片尾的黑场是正常呈现（淡入淡出、黑场起幅、纯黑台标定版），不是缺陷。
    // 实测：dvd.mpeg 开头 11.92s 全黑、logos1p.fmv 2.6s 纯黑台标，都属于素材本身的
    // 起幅/收尾，和"片中丢了一段内容"完全不是一回事。窗口内的黑场降为 Info
    // （与 letterbox/pillarbox 同级：只是要让人知道，不参与扣分）。
    int head_tail_black_downgraded = 0;
    for (model::VisualDefect& defect : result_.visual_qc.defects) {
        if (defect.type != model::VisualDefectType::BlackFrame || media_duration <= 0.0)
            continue;
        const bool at_head = defect.start_seconds <= kHeadWindowSeconds;
        const bool at_tail = defect.end_seconds >= media_duration - kTailWindowSeconds;
        if ((!at_head && !at_tail) || defect.severity == model::VisualDefectSeverity::Info)
            continue;
        defect.severity = model::VisualDefectSeverity::Info;
        if (!defect.description.empty())
            defect.description += "；";
        defect.description += "位于片头/片尾，按正常起幅/收尾处理，不计入缺陷规则";
        ++head_tail_black_downgraded;
    }

    int silent_freeze_downgraded = 0;
    int silent_freeze_kept = 0;
    if (result_.audio_qc.analyzed && result_.audio_qc.has_audio) {
        for (model::VisualDefect& defect : result_.visual_qc.defects) {
            if (defect.type != model::VisualDefectType::FreezeFrame)
                continue;
            const double duration = defect.DurationSeconds();
            if (duration <= 0.0)
                continue;
            const double silent = SilentOverlapSeconds(result_.audio_qc, defect.start_seconds, defect.end_seconds);
            if (silent < duration * 0.9)
                continue;
            const bool at_head = defect.start_seconds <= kHeadWindowSeconds;
            const bool at_tail = media_duration > 0.0 && defect.end_seconds >= media_duration - kTailWindowSeconds;
            if (!at_head && !at_tail) {
                if (!defect.description.empty())
                    defect.description += "；";
                defect.description += "主音轨在该时段同样静音，可能是音画同时中断，保留原判";
                ++silent_freeze_kept;
                continue;
            }
            if (defect.severity != model::VisualDefectSeverity::Info) {
                defect.severity = model::VisualDefectSeverity::Info;
                if (!defect.description.empty())
                    defect.description += "；";
                defect.description += "主音轨在该时段静音，按片头/片尾停格处理，不计入缺陷规则";
                ++silent_freeze_downgraded;
            }
        }
    }

    result_.visual_qc_analyzed = result_.visual_qc.analyzed;
    LOG_INFO("画质 QC: 解码 " + std::to_string(decoded_frames) + " 帧，分析 " +
             std::to_string(result_.visual_qc.analyzed_frames) + " 帧，缺陷 " +
             std::to_string(result_.visual_qc.defects.size()) + " 条" +
             (silent_freeze_downgraded > 0
                  ? "（其中 " + std::to_string(silent_freeze_downgraded) + " 条冻结因主音轨静音降级为提示）"
                  : "") +
             (silent_freeze_kept > 0 ? "（" + std::to_string(silent_freeze_kept) + " 条片中静音冻结保留原判）" : "") +
             (decode.packets_failed > 0 || decode.frames_failed > 0
                  ? "（解码失败 " + std::to_string(decode.packets_failed) + " 包 / " +
                        std::to_string(decode.frames_failed) + " 帧）"
                  : ""));
}

void AnalysisResultAssembler::FinalizeSubtitle(SubtitleAnalyzer& subtitle_analyzer, double measured_duration) {
    if (!options_.analyze_subtitle)
        return;
    // 用实测时长兜底：容器没给时长时用桶估算值，否则"超出媒体时长"会全漏
    const double cue_limit = (result_.duration_seconds > 0.0) ? result_.duration_seconds : measured_duration;
    subtitle_analyzer.Finish(cue_limit);
    result_.subtitle = subtitle_analyzer.result();
    result_.subtitle_analyzed = result_.subtitle.analyzed && !result_.subtitle.streams.empty();
    LOG_INFO("字幕分析: streams=" + std::to_string(result_.subtitle.streams.size()) +
             " cues=" + std::to_string(result_.subtitle.cues.size()) +
             " issues=" + std::to_string(result_.subtitle.issues.size()));
}

void AnalysisResultAssembler::FinalizeTimecode(TimecodeAnalyzer& timecode_analyzer) {
    if (!options_.analyze_timecode)
        return;
    timecode_analyzer.Finish();
    result_.timecode = timecode_analyzer.result();
    result_.timecode_analyzed = result_.timecode.analyzed;
    LOG_INFO("时码与章节: tracks=" + std::to_string(result_.timecode.tracks.size()) +
             " 首帧时码=" + (result_.timecode.has_primary ? result_.timecode.primary.ToString() : std::string("无")) +
             " chapters=" + std::to_string(result_.timecode.chapters.size()));
}

void AnalysisResultAssembler::FinalizeAuxData(AuxDataAnalyzer& aux_analyzer) {
    if (!options_.analyze_aux_data)
        return;
    aux_analyzer.Finish();
    result_.aux_data = aux_analyzer.result();
    result_.aux_data_analyzed = result_.aux_data.analyzed;
    LOG_INFO("辅助数据轨: streams=" + std::to_string(result_.aux_data.streams.size()) +
             " scte35=" + std::to_string(result_.aux_data.scte35_cue_count) +
             " metadata=" + std::to_string(result_.aux_data.metadata.size()));
}

void AnalysisResultAssembler::FinalizeDimensionStatus(int audio_tracks_analyzed, int audio_tracks_total) {
    const DimensionContext ctx{result_, options_, measured_duration_};
    result_.dimensions.clear();

    // 先全部造出来，再统一落表：这样"某维度被漏填"在结构上不可能发生
    // （每个 Build*Status 都必返回一条），也不会因为中途 return 少写几行。
    std::vector<DimensionStatus> statuses = BuildAllDimensions(ctx, audio_tracks_analyzed, audio_tracks_total);
    for (DimensionStatus& status : statuses) {
        // conclusive 只由 MarkConclusive 判定，调用方不要手工置位（见 DimensionStatus.h）
        status.MarkConclusive();
        result_.SetDimension(status);
    }

    // 所有维度都写完之后再回填：executed 是权威口径，历史布尔跟着它走。
    SyncLegacyDimensionFlags();
}

void AnalysisResultAssembler::SyncLegacyDimensionFlags() {
    using model::AnalysisDimension;
    result_.bitstream_analyzed = result_.DimensionExecuted(AnalysisDimension::VideoBitstream);
    result_.audio_bitstream_analyzed = result_.DimensionExecuted(AnalysisDimension::AudioBitstream);
    result_.subtitle_analyzed = result_.DimensionExecuted(AnalysisDimension::Subtitle);
    result_.timecode_analyzed = result_.DimensionExecuted(AnalysisDimension::Timecode);
    result_.aux_data_analyzed = result_.DimensionExecuted(AnalysisDimension::AuxiliaryData);
    result_.mp4_samples_analyzed = result_.DimensionExecuted(AnalysisDimension::Mp4SampleTable);
    result_.streaming_analyzed = result_.DimensionExecuted(AnalysisDimension::Streaming);
    result_.visual_qc_analyzed = result_.DimensionExecuted(AnalysisDimension::VisualQuality);
}

void AnalysisResultAssembler::Finish(const AnalysisCallbacks& callbacks) {
    result_.scanned_packets = result_.total_packets;
    const bool completed = result_.scan_status != model::AnalysisStatus::Cancelled;
    LOG_INFO("全文件分析完成: packets=" + std::to_string(result_.total_packets) + " duration=" +
             std::to_string(result_.duration_seconds) + " status=" + std::string(ToString(result_.scan_status)));
    // 取消路径也会走到这里（break 之后各分析器照常收尾），进度文案得跟着状态走。
    NotifyProgress(callbacks, 100.0, completed ? "分析完成" : "已取消");
    // 第二个参数沿用旧语义（true = 到达终态而非被取消），Failed 不会走到这里。
    NotifyFinished(callbacks, completed, result_);
}

} // namespace videoeye
