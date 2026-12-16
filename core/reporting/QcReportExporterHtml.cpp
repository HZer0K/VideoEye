#include "core/reporting/QcReportExporter.h"

#include "core/reporting/QcReportExporterInternal.h"
#include "core/reporting/QcReportSections.h"
#include "core/reporting/ReportIntegrityFacts.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace videoeye {
namespace reporting {

using detail::Fixed;
using detail::Int64Text;
using detail::kReportSchemaVersion;
using detail::WriteUtf8File;

namespace {

// ---- 证据缩略图 -> 内嵌 PNG -------------------------------------------------
//
// 报告要单文件交付，图片只能内嵌；而 reporting 层不依赖 Qt / FFmpeg，所以这里自带
// 一个"只存储、不压缩"的最小 PNG 编码器（zlib 的 stored 块 + CRC32/Adler32）。
// 缩略图只有 128x72x3 ≈ 27KB，不压缩也能接受；换来的是零依赖、可单测。
uint32_t Crc32(const uint8_t* data, size_t size) {
    static const std::vector<uint32_t> table = [] {
        std::vector<uint32_t> t(256, 0);
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i)
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

uint32_t Adler32(const uint8_t* data, size_t size) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < size; ++i) {
        a = (a + data[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void AppendBigEndian(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
}

void AppendPngChunk(std::vector<uint8_t>& png, const char type[4], const std::vector<uint8_t>& data) {
    AppendBigEndian(png, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    png.insert(png.end(), body.begin(), body.end());
    AppendBigEndian(png, Crc32(body.data(), body.size()));
}

std::string Base64(const std::vector<uint8_t>& bytes) {
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i];
        const uint32_t b1 = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
        const uint32_t b2 = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out += kAlphabet[(triple >> 18) & 0x3F];
        out += kAlphabet[(triple >> 12) & 0x3F];
        out += (i + 1 < bytes.size()) ? kAlphabet[(triple >> 6) & 0x3F] : '=';
        out += (i + 2 < bytes.size()) ? kAlphabet[triple & 0x3F] : '=';
    }
    return out;
}

// 返回可直接塞进 <img src="..."> 的 data URI；证据无效时返回空串。
std::string EvidenceDataUri(const model::EvidenceFrame& frame) {
    if (!frame.valid())
        return {};
    const size_t stride = static_cast<size_t>(frame.width) * 3u;
    std::vector<uint8_t> raw;
    raw.reserve((stride + 1u) * static_cast<size_t>(frame.height));
    for (int y = 0; y < frame.height; ++y) {
        raw.push_back(0); // filter type None
        const uint8_t* row = frame.rgb.data() + static_cast<size_t>(y) * stride;
        raw.insert(raw.end(), row, row + stride);
    }

    // zlib 流：stored deflate 块（BTYPE=00），每块最多 65535 字节。
    std::vector<uint8_t> zlib = {0x78, 0x01};
    size_t offset = 0;
    do {
        const size_t chunk = std::min<size_t>(raw.size() - offset, 65535u);
        const bool final_block = (offset + chunk == raw.size());
        zlib.push_back(final_block ? 0x01 : 0x00);
        const uint16_t len = static_cast<uint16_t>(chunk);
        zlib.push_back(static_cast<uint8_t>(len & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
        const uint16_t nlen = static_cast<uint16_t>(~len);
        zlib.push_back(static_cast<uint8_t>(nlen & 0xFFu));
        zlib.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFFu));
        zlib.insert(zlib.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                    raw.begin() + static_cast<std::ptrdiff_t>(offset + chunk));
        offset += chunk;
    } while (offset < raw.size());
    AppendBigEndian(zlib, Adler32(raw.data(), raw.size()));

    std::vector<uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
    std::vector<uint8_t> ihdr;
    AppendBigEndian(ihdr, static_cast<uint32_t>(frame.width));
    AppendBigEndian(ihdr, static_cast<uint32_t>(frame.height));
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0}); // 8bit / RGB / deflate / 无滤波 / 非隔行
    AppendPngChunk(png, "IHDR", ihdr);
    AppendPngChunk(png, "IDAT", zlib);
    AppendPngChunk(png, "IEND", {});

    return "data:image/png;base64," + Base64(png);
}

std::string Html(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '&':
            out += "&amp;";
            break;
        case '\"':
            out += "&quot;";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}

// 文件偏移用十六进制显示（与十六进制编辑器/日志对齐）；无偏移时给 "-"。
std::string OffsetText(long long offset) {
    if (offset < 0)
        return std::string("-");
    std::ostringstream out;
    out << "0x" << std::hex << offset;
    return out.str();
}

// 严重度 -> 表格行的 CSS class。
const char* SeverityClass(model::IssueSeverity severity) {
    switch (severity) {
    case model::IssueSeverity::Critical:
        return "critical";
    case model::IssueSeverity::Error:
        return "error";
    case model::IssueSeverity::Warning:
        return "warning";
    case model::IssueSeverity::Info:
        return "info";
    }
    return "info";
}

// ===========================================================================
// BuildHtml 的章节（一节一个函数，由 AppendSectionHtml 按章节计划调用）
//
// 拆开的理由不是 382 行这个数字本身：那一坨里混着 11 个章节，改任何一处都得先确认自己
// 没顺手碰坏隔壁章节的 </table>，而"新增一节"只能往中间插。拆开之后每节自带表头与收尾，
// 加一节 = 加一个枚举值 + 加一个函数 + 在分派里加一行。
//
// ❗ 约定一：每个 Append* 只往 out 后面追加，不返回字符串；标题（<h2>）由分派统一写，
//   函数内部不再重复。
// ❗ 约定二：章节**出不出、顺序是什么**由 QcReportSections 的 PlanQcReportSections()
//   决定，纯文本后端迭代的是同一份计划。顺序有语义（"证据与覆盖"必须排在"流列表"之前：
//   读者要先知道哪些维度真跑了，才知道后面的数字能推到什么结论），所以改顺序请改计划，
//   并同步 test_qc_report_exporter 的 kSectionPairs。
// ===========================================================================

// 文档头 + 内联样式。报告要单文件交付，样式不能外链。
void AppendDocumentHead(std::ostringstream& out, const model::QcReport& report) {
    out << "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n"
        << "  <meta charset=\"UTF-8\">\n  <title>VideoEye QC 报告 - " << Html(report.file_name) << "</title>\n"
        << "  <style>\n"
        << "    body { font-family: 'Microsoft YaHei', Arial, sans-serif; margin: 24px; color: #23272e; }\n"
        << "    h1 { font-size: 22px; margin-bottom: 4px; }\n"
        << "    h2 { font-size: 17px; margin-top: 26px; border-left: 4px solid #2f6fed; padding-left: 8px; }\n"
        << "    table { border-collapse: collapse; width: 100%; margin-top: 10px; font-size: 13px; }\n"
        << "    th, td { border: 1px solid #d8dee6; padding: 6px 8px; text-align: left; vertical-align: top; }\n"
        << "    th { background: #f2f4f7; }\n"
        << "    .score { font-size: 30px; font-weight: bold; }\n"
        << "    .pass { color: #1b7f3b; } .warn { color: #b26a00; } .fail { color: #b3261e; }\n"
        << "    .critical td:first-child { color: #b3261e; font-weight: bold; }\n"
        << "    .error td:first-child { color: #b3261e; }\n"
        << "    .warning td:first-child { color: #b26a00; }\n"
        << "    .info td:first-child { color: #1565c0; }\n"
        << "    .meta { color: #6b7280; font-size: 12px; }\n"
        << "  </style>\n</head>\n<body>\n";
}

void AppendTitleAndMeta(std::ostringstream& out, const QcExportBundle& bundle, const qc::QcRunResult& run,
                        const model::QcReport& report) {
    out << "  <h1>VideoEye QC 报告</h1>\n";
    out << "  <p class=\"meta\">模板: " << Html(bundle.profile_name) << " (" << Html(bundle.profile_id)
        << ") ｜ 生成时间: " << Html(report.generated_at) << " ｜ 分析耗时: " << Fixed(run.elapsed_ms, 0)
        << " ms</p>\n";
    // 完整性标志分开落，不再用 if(partial) else if(!completed) 的派生标签：
    // 那个写法既丢掉 run.ok / run.timed_out，又会在 partial && !completed 时
    // 只显示「抽样」而吞掉「没跑完」。与 TXT / PDF 共用同一行文本，天然同源。
    out << "  <p class=\"integrity\">" << Html(detail::IntegrityLineText(detail::ReadIntegrityFacts(bundle)))
        << "</p>\n";
}

void AppendVerdict(std::ostringstream& out, const qc::QcRunResult& run) {
    const model::QcReport& report = run.report;
    const std::string verdict_class = (report.score >= 90.0) ? "pass" : ((report.score >= 70.0) ? "warn" : "fail");

    out << "  <p class=\"score " << verdict_class << "\">" << Fixed(report.score, 1) << " / 100 — "
        << Html(report.verdict) << "</p>\n";
    // 覆盖不全必须紧贴评分：100/100 + "通过"下面若没有这一行，读者会把一次
    // 只跑了元数据检查的初筛当成交付验收结论。
    if (!report.coverage_complete)
        out << "  <p class=\"meta coverage-gap\">" << Html(report.coverage_note)
            << "。本结论不能作为交付验收依据。</p>\n";
    out << "  <table>\n    <tr><th>指标</th><th>值</th></tr>\n";
    out << "    <tr><td>文件</td><td>" << Html(report.file_path) << "</td></tr>\n";
    out << "    <tr><td>容器格式</td><td>" << Html(report.container_format) << "</td></tr>\n";
    out << "    <tr><td>时长</td><td>" << Fixed(report.duration_seconds, 3) << " s</td></tr>\n";
    out << "    <tr><td>文件大小</td><td>" << Int64Text(report.file_size_bytes) << " 字节</td></tr>\n";
    out << "    <tr><td>整体码率</td><td>" << Fixed(report.overall_bitrate_bps / 1000.0, 1) << " kbps</td></tr>\n";
    out << "    <tr><td>视频流 / 音频流</td><td>" << report.video_stream_count << " / " << report.audio_stream_count
        << "</td></tr>\n";
    // 待复核条数：紧跟在总评后面，和"已确认的问题数"区分开，避免读者把
    // 启发式线索当成验收结论（这批判定在正常素材上的误报率见 QcRuleDefaults）。
    if (const int review_count = detail::VisualReviewCount(report); review_count > 0) {
        out << "    <tr><td>画面待复核</td><td>" << review_count
            << " 段（启发式判定，未计入评分，需人工复核）</td></tr>\n";
    }
    // 必检项逐项列四态：未测 / 部分覆盖 / 失败 / 通过。只给一个 "通过" 而没有这一行，
    // 就无法解释"为什么这个文件没查到音频问题"。
    if (!report.coverage.empty()) {
        out << "    <tr><td>必检项</td><td>";
        for (std::size_t i = 0; i < report.coverage.size(); ++i) {
            if (i > 0)
                out << " ｜ ";
            const model::QcCoverageItem& item = report.coverage[i];
            out << Html(model::DimensionName(item.dimension)) << " " << Html(model::ToString(item.state));
        }
        out << "</td></tr>\n";
    }
    out << "    <tr><td>致命 / 错误 / 警告 / 提示</td><td>" << report.CountBySeverity(model::IssueSeverity::Critical)
        << " / " << report.CountBySeverity(model::IssueSeverity::Error) << " / "
        << report.CountBySeverity(model::IssueSeverity::Warning) << " / "
        << report.CountBySeverity(model::IssueSeverity::Info) << "</td></tr>\n";
    if (!run.error.empty())
        out << "    <tr><td>错误信息</td><td>" << Html(run.error) << "</td></tr>\n";
    out << "  </table>\n";
}

void AppendIssueList(std::ostringstream& out, const model::QcReport& report) {
    if (report.issues.empty()) {
        out << "  <p>未发现问题。</p>\n";
        return;
    }
    out << "  <table>\n    <tr><th>严重度</th><th>类别</th><th>规则</th><th>问题</th>"
           "<th>位置</th><th>说明</th><th>建议</th></tr>\n";
    for (const auto& issue : report.issues) {
        out << "    <tr class=\"" << SeverityClass(issue.severity) << "\">"
            << "<td>" << Html(issue.SeverityText()) << "</td>"
            << "<td>" << Html(issue.CategoryText()) << "</td>"
            << "<td>" << Html(issue.rule_id) << "</td>"
            << "<td>" << Html(issue.title) << "</td>"
            << "<td>" << Html(issue.range.ToString()) << "</td>"
            << "<td>" << Html(issue.detail) << "</td>"
            << "<td>" << Html(issue.suggestion) << "</td></tr>\n";
    }
    out << "  </table>\n";
}

// 证据与覆盖（阶段 5）。
//
// 放在流列表**之前**：读者要先知道"哪些维度真跑了、覆盖多少"，才知道后面那些数字能推到
// 什么结论。
void AppendCoverageTable(std::ostringstream& out, const model::AnalysisResult& analysis) {
    out << "  <p class=\"meta\">“结论可用”是唯一权威口径：只有该维度确实执行、"
           "能力完整、无扫描失败且覆盖达标时才成立。未执行的行会写明原因。</p>\n";
    out << "  <table>\n    <tr><th>维度</th><th>状态</th><th>能力</th><th>结论可用</th>"
           "<th>处理对象</th><th>扫描 / 总量</th><th>覆盖率</th><th>失败</th><th>说明</th></tr>\n";
    for (const model::DimensionStatus& status : analysis.dimensions) {
        const std::string scope = status.scope_unit.empty() ? std::string("-") : status.scope_unit;
        const std::string units = status.has_coverage
                                      ? (Int64Text(status.units_scanned) + " / " + Int64Text(status.units_total))
                                      : (Int64Text(status.units_scanned) + " / 未知");
        const std::string coverage =
            status.has_coverage ? (Fixed(status.CoveragePercent(), 1) + " %") : std::string("-");
        std::string remark = status.failure_reason;
        for (const std::string& note : status.notes) {
            if (!remark.empty())
                remark += "；";
            remark += note;
        }
        out << "    <tr" << (status.executed ? "" : " class=\"warn\"") << "><td>"
            << Html(model::DimensionName(status.dimension)) << "</td>"
            << "<td>" << (status.executed ? "已执行" : "未执行") << "</td>"
            << "<td>" << Html(model::CapabilityToString(status.capability)) << "</td>"
            << "<td>" << (status.conclusive ? "是" : "否") << "</td>"
            << "<td>" << Html(scope) << "</td>"
            << "<td>" << Html(units) << "</td>"
            << "<td>" << Html(coverage) << "</td>"
            << "<td>" << Int64Text(status.failures) << "</td>"
            << "<td>" << Html(remark) << "</td></tr>\n";
    }
    out << "  </table>\n";
}

// 参数变化时间线（阶段 1）。
void AppendParameterTimelines(std::ostringstream& out, const model::AnalysisResult& analysis) {
    for (const model::ParameterTimeline& timeline : analysis.parameter_timelines) {
        out << "  <h3>视频流 #" << timeline.stream_index;
        if (!timeline.codec_name.empty())
            out << "（" << Html(timeline.codec_name) << "）";
        out << "</h3>\n";
        out << "  <p class=\"meta\">" << Html(timeline.Summary()) << " ｜ 扫描 " << Int64Text(timeline.packets_scanned)
            << " 个包，见到 " << Int64Text(timeline.parameter_set_units) << " 份参数集";
        if (timeline.truncated)
            out << "（已达追踪上限，后面的变化未记录）";
        out << "</p>\n";
        if (timeline.missing_reference_count > 0) {
            out << "  <p class=\"meta\"><strong>有 " << Int64Text(timeline.missing_reference_count)
                << " 处引用了从未传输的参数集</strong>（解码必然失败）。</p>\n";
        }
        if (!timeline.changes.empty()) {
            out << "  <table>\n    <tr><th>时间</th><th>来源</th><th>变化前</th><th>变化后</th>"
                   "<th>差异</th><th>包号</th><th>文件偏移</th><th>同 id 替换</th></tr>\n";
            for (const model::ParameterChangeEvent& event : timeline.changes) {
                out << "    <tr" << (event.replaced_same_id ? " class=\"warn\"" : "") << ">"
                    << "<td>" << (event.has_time ? (Fixed(event.time_seconds, 3) + " s") : std::string("无 PTS"))
                    << "</td>"
                    << "<td>" << Html(event.source) << "</td>"
                    << "<td>" << Html(event.old_config.empty() ? std::string("-") : event.old_config) << "</td>"
                    << "<td>" << Html(event.new_config.empty() ? std::string("-") : event.new_config) << "</td>"
                    << "<td>" << Html(event.changes) << "</td>"
                    << "<td>" << Int64Text(event.packet_index) << "</td>"
                    << "<td>" << OffsetText(static_cast<long long>(event.file_offset)) << "</td>"
                    << "<td>" << (event.replaced_same_id ? "是（危险）" : "否") << "</td></tr>\n";
            }
            out << "  </table>\n";
        } else {
            out << "  <p>未检测到配置变化。</p>\n";
        }
        for (const std::string& note : timeline.notes)
            out << "  <p class=\"meta\">" << Html(note) << "</p>\n";
    }
}

// 帧级显示顺序（POC / VP9 的显示序 / AV1 的 order_hint）。
//
// HTML 报告是给人快速扫的，所以这里给统计表 + 前若干帧的解码/显示对照，
// 全量逐帧明细仍以 JSON 为准（几千行塞进 HTML 没人看，还会拖慢打开）。
void AppendFrameOrder(std::ostringstream& out, const model::AnalysisResult& analysis) {
    out << "  <p class=\"meta\">H.264 / HEVC / VVC 来自逐 slice / PH 解析出的 POC；VP9 没有 POC，"
           "由 show_frame / show_existing_frame 的显示事件序还原成「显示序号」；"
           "AV1 用帧头里的 order_hint（模 2^bits 的环形量，已按 get_relative_dist 解环）。"
           "支持范围：H.264 / HEVC / VVC / VP9 / AV1；H.264 的 picture_order_cnt_type=1 "
           "不支持；不重建参考帧列表。</p>\n";
    for (const model::FrameOrderTimeline& timeline : analysis.frame_order_timelines) {
        out << "  <h3>视频流 #" << timeline.stream_index << "</h3>\n";
        if (!timeline.available) {
            out << "  <p class=\"meta\">不可用 —— "
                << Html(timeline.unavailable_reason.empty() ? std::string("原因未记录") : timeline.unavailable_reason)
                << "</p>\n";
            continue;
        }
        out << "  <p class=\"meta\">" << Html(timeline.Summary()) << "</p>\n";
        // 顺序值不是 POC 时，列名跟着换 —— 让人一眼知道该去码流里找什么字段。
        const bool by_poc = timeline.UsesPoc();
        const char* order_label = by_poc ? "POC" : (timeline.order_source == "display_rank" ? "显示序" : "order_hint");
        out << "  <table>\n    <tr><th>帧数</th><th>I</th><th>P</th><th>B</th><th>IDR</th>"
               "<th>GOP 段数</th><th>最短/最长/平均</th><th>重排处数</th><th>最大回退("
            << order_label << ")</th><th>" << (by_poc ? "POC 重复" : "重复显示") << "</th><th>推断缺帧</th></tr>\n";
        out << "    <tr" << ((timeline.duplicate_poc_count > 0 || timeline.poc_gap_slots > 0) ? " class=\"warn\"" : "")
            << "><td>" << Int64Text(timeline.frames_observed) << "</td><td>" << timeline.i_count << "</td><td>"
            << timeline.p_count << "</td><td>" << timeline.b_count << "</td><td>" << timeline.idr_count << "</td><td>"
            << timeline.gop_count << "</td><td>" << Int64Text(timeline.min_gop_frames) << " / "
            << Int64Text(timeline.max_gop_frames) << " / " << Fixed(timeline.avg_gop_frames, 1) << "</td><td>"
            << Int64Text(timeline.reorder_events) << "</td><td>" << Int64Text(timeline.reorder_depth) << "</td><td>"
            << Int64Text(timeline.duplicate_poc_count) << "</td><td>" << Int64Text(timeline.poc_gap_slots)
            << "</td></tr>\n";
        out << "  </table>\n";

        // 前若干帧的解码顺序 vs 显示顺序对照：这是"POC 到底对不对"最直观的呈现
        // —— 解码顺序里 POC 回退的那一帧，就是显示时要往回插的 B 帧。
        constexpr std::size_t kMaxListedFrames = 40;
        if (!timeline.frames.empty()) {
            out << "  <table>\n    <tr><th>解码序</th><th>类型</th><th>frame_num</th><th>" << order_label
                << "</th><th>包号</th><th>时间</th></tr>\n";
            for (std::size_t i = 0; i < timeline.frames.size() && i < kMaxListedFrames; ++i) {
                const model::FrameOrderEntry& entry = timeline.frames[i];
                const bool reorder = i > 0 && entry.poc < timeline.frames[i - 1].poc;
                out << "    <tr" << (reorder ? " class=\"warn\"" : "") << "><td>" << i << "</td><td>"
                    << entry.TypeChar() << (entry.idr ? "(IDR)" : "") << "</td><td>" << entry.frame_num << "</td><td>"
                    << Int64Text(entry.poc) << "</td><td>" << Int64Text(entry.packet_index) << "</td><td>"
                    << (entry.has_time ? (Fixed(entry.time_seconds, 3) + " s") : std::string("-")) << "</td></tr>\n";
            }
            out << "  </table>\n";
            if (timeline.frames.size() > kMaxListedFrames) {
                out << "  <p class=\"meta\">另有 "
                    << Int64Text(static_cast<int64_t>(timeline.frames.size() - kMaxListedFrames))
                    << " 帧未列出，完整明细见 JSON 报告的 frame_orders.frames。</p>\n";
            }
        }
    }
}

// 码率与 GOP 深度分析：与 JSON 的 metrics.bitrate / metrics.gop 同一口径，也和纯文本
// 的「码率与 GOP」节逐项对应（PDF 复用纯文本，所以这里改了三端要一起对齐）。
// 只在真的采到帧/GOP 时落节，理由同纯文本：全 0 会被误读成"码率为 0"，"未执行"
// 由「证据与覆盖」说明。逐条 GOP 明细与曲线留给 UI / CSV，这里只落摘要。
void AppendBitrateGop(std::ostringstream& out, const model::AnalysisResult& analysis) {
    const model::BitrateGopAnalysis& bg = analysis.bitrate_gop;
    out << "  <table>\n    <tr><th>指标</th><th>值</th></tr>\n";
    out << "    <tr><td>统计窗口</td><td>" << Fixed(bg.window_seconds, 1) << " s（时长 "
        << Fixed(bg.duration_seconds, 3) << " s）</td></tr>\n";
    out << "    <tr><td>视频帧 / 字节</td><td>" << Int64Text(bg.total_frames) << " 帧 / " << Int64Text(bg.total_bytes)
        << " 字节</td></tr>\n";
    out << "    <tr><td>码率 平均 / 峰值 / P95</td><td>" << Fixed(bg.avg_bitrate_kbps, 1) << " / "
        << Fixed(bg.peak_bitrate_kbps, 1) << " / " << Fixed(bg.p95_bitrate_kbps, 1) << " kbps</td></tr>\n";
    out << "    <tr><td>码率 中位数 / 最小 / 峰均比</td><td>" << Fixed(bg.median_bitrate_kbps, 1) << " / "
        << Fixed(bg.min_bitrate_kbps, 1) << " kbps ｜ " << Fixed(bg.peak_to_mean_ratio, 2) << "</td></tr>\n";
    if (bg.target_peak_kbps > 0.0)
        out << "    <tr><td>目标峰值</td><td>" << Fixed(bg.target_peak_kbps, 1) << " kbps</td></tr>\n";
    if (bg.downsampled)
        out << "    <tr><td>采样精度</td><td>样本超过上限做过降采样，码率分位数为近似值</td></tr>\n";
    // count 是实际观察总数，不能用受 max_gops 截断的明细条数代替。
    out << "    <tr><td>GOP 数量</td><td>" << Int64Text(bg.gop_count) << " 段";
    if (bg.gops_truncated)
        out << "（明细仅保留 " << bg.gops.size() << " 段，以下统计覆盖全部）";
    out << "</td></tr>\n";
    out << "    <tr><td>GOP 时长 平均 / 最长 / 标准差</td><td>" << Fixed(bg.gop_duration_mean, 2) << " / "
        << Fixed(bg.gop_duration_max, 2) << " / " << Fixed(bg.gop_duration_stddev, 2) << " s</td></tr>\n";
    out << "    <tr><td>关键帧间隔 均值 / 不规则度</td><td>" << Fixed(bg.key_interval_mean, 2) << " s ｜ "
        << Fixed(bg.key_interval_irregularity, 2) << "</td></tr>\n";
    out << "    <tr><td>超长 GOP / GOP 帧数范围</td><td>" << bg.long_gop_count << " 段 ｜ " << bg.gop_frames_min << "~"
        << bg.gop_frames_max << " 帧</td></tr>\n";
    out << "    <tr><td>帧类型</td><td>";
    if (bg.frame_types_known) {
        out << "I " << Int64Text(bg.i_frame_count) << " / P " << Int64Text(bg.p_frame_count) << " / B "
            << Int64Text(bg.b_frame_count);
        if (bg.unknown_frame_count > 0)
            out << " / 未知 " << Int64Text(bg.unknown_frame_count);
    } else {
        out << "仅 I 帧可信（" << Int64Text(bg.i_frame_count) << " 帧；P/B 未区分，勾选精确帧类型重扫可得完整 I/P/B）";
    }
    out << "</td></tr>\n";
    out << "  </table>\n";
    constexpr std::size_t kMaxSuggestions = 6;
    if (!bg.suggestions.empty()) {
        out << "  <p>优化建议：</p><ul>\n";
        std::size_t shown = 0;
        for (const std::string& s : bg.suggestions) {
            if (shown++ >= kMaxSuggestions)
                break;
            out << "    <li>" << Html(s) << "</li>\n";
        }
        if (bg.suggestions.size() > kMaxSuggestions)
            out << "    <li>另有 " << (bg.suggestions.size() - kMaxSuggestions)
                << " 条，完整列表见「码率与 GOP」页。</li>\n";
        out << "  </ul>\n";
    }
}

// 画质 QC（无参考、需要完整解码主视频流）。
//
// 只有真的跑过这一维度才落节：默认关闭，没跑时落空表会让人读成"逐帧看完整片
// 都没问题"。没跑的原因在「证据与覆盖」里 visual_quality 一行。
void AppendVisualQc(std::ostringstream& out, const model::AnalysisResult& analysis) {
    const model::VisualDefectReport& visual = analysis.visual_qc;
    out << "  <p class=\"meta\">无参考画面体检：黑场 / 冻结 / 花屏 / 模糊 / 闪烁 / 过曝欠曝 / "
           "色偏 / 隔行梳齿 / 黑边。这一维度需要完整解码主视频流（默认关闭），"
           "按采样帧率抽帧分析。</p>\n";
    out << "  <p class=\"meta\">分析 " << visual.analyzed_frames << " / " << visual.total_frames << " 帧";
    if (visual.dropped_frames > 0)
        out << "（丢弃 " << visual.dropped_frames << " 帧）";
    out << " ｜ 检出 " << visual.defects.size() << " 条画面缺陷";
    if (visual.samples_truncated || visual.defects_truncated)
        out << "（超出上限已截断: " << (visual.samples_truncated ? "采样指标" : "")
            << ((visual.samples_truncated && visual.defects_truncated) ? "、" : "")
            << (visual.defects_truncated ? "缺陷列表" : "") << "）";
    const model::ActivePictureArea& area = visual.effective_area;
    if (area.valid) {
        out << " ｜ 有效画面区域 " << area.SourceWidth() << "x" << area.SourceHeight() << "（位置 " << area.SourceX()
            << "," << area.SourceY() << "，" << Fixed(area.active_ratio * 100.0, 1) << "%）";
        if (area.letterbox || area.pillarbox)
            out << " ｜ 黑边: " << (area.letterbox ? "上下" : "") << (area.pillarbox ? "左右" : "");
    }
    out << "</p>\n";

    if (visual.defects.empty()) {
        out << "  <p>未检出画面缺陷。</p>\n";
        return;
    }
    out << "  <table>\n    <tr><th>类型</th><th>严重度</th><th>开始</th><th>结束</th><th>持续</th>"
           "<th>证据</th><th>说明</th></tr>\n";
    // 单张内嵌图 base64 后约 37KB；缺陷极多时报告会失控，只内嵌前 40 张。
    constexpr size_t kMaxInlineEvidence = 40;
    size_t inlined = 0;
    size_t skipped_evidence = 0;
    for (const model::VisualDefect& defect : visual.defects) {
        const bool severe = static_cast<int>(defect.severity) >= static_cast<int>(model::VisualDefectSeverity::Error);
        std::string evidence_cell = "-";
        if (defect.evidence.valid()) {
            if (inlined < kMaxInlineEvidence) {
                evidence_cell = "<img width=\"160\" alt=\"缺陷证据\" src=\"" + EvidenceDataUri(defect.evidence) + "\">";
                ++inlined;
            } else {
                ++skipped_evidence;
            }
        }
        out << "    <tr" << (severe ? " class=\"warn\"" : "") << "><td>" << Html(model::ToString(defect.type)) << " ("
            << Html(model::DefectTypeCode(defect.type)) << ")</td><td>" << Html(model::ToString(defect.severity))
            << "</td><td>" << Fixed(defect.start_seconds, 2) << " s</td><td>" << Fixed(defect.end_seconds, 2)
            << " s</td><td>" << Fixed(defect.DurationSeconds(), 2) << " s</td><td>" << evidence_cell << "</td><td>"
            << Html(defect.description.empty() ? std::string("-") : defect.description) << "</td></tr>\n";
    }
    out << "  </table>\n";
    if (skipped_evidence > 0)
        out << "  <p class=\"meta\">另有 " << skipped_evidence << " 条缺陷带证据图，为控制报告体积未内嵌。</p>\n";
}

void AppendStreamList(std::ostringstream& out, const model::AnalysisResult& analysis) {
    out << "  <table>\n    <tr><th>#</th><th>类型</th><th>编码</th><th>Profile</th>"
           "<th>分辨率 / 采样率</th><th>码率</th><th>帧数 / 包数</th></tr>\n";
    for (const auto& stream : analysis.streams) {
        // 封面图在流列表里是"视频"类型的一帧 MJPEG，但用户看到的不是画面
        const char* type =
            stream.attached_picture ? "封面" : (stream.IsVideo() ? "视频" : (stream.IsAudio() ? "音频" : "其他"));
        const std::string resolution =
            stream.IsVideo()
                ? (std::to_string(stream.width) + "x" + std::to_string(stream.height))
                : (std::to_string(stream.sample_rate) + " Hz / " + std::to_string(stream.channels) + " 声道");
        out << "    <tr><td>" << stream.index << "</td><td>" << type << "</td><td>" << Html(stream.codec_name)
            << "</td><td>" << Html(stream.profile_name) << "</td><td>" << Html(resolution) << "</td><td>"
            << Fixed(stream.bitrate_bps / 1000.0, 1) << " kbps</td><td>" << stream.frame_count << " / "
            << stream.packet_count << "</td></tr>\n";
    }
    out << "  </table>\n";
}

// 逐轨音频 QC（阶段 4）。
//
// 先出横向对照表（多语言/评论轨一眼可比），主轨的详细指标由 AppendMainTrackAudioQc 给。
void AppendPerTrackAudioQc(std::ostringstream& out, const model::AnalysisResult& analysis) {
    out << "  <p class=\"meta\">共 " << analysis.audio_qc_tracks_analyzed << " / " << analysis.audio_qc_tracks_total
        << " 条音轨参与分析。每条轨的覆盖率独立计算 —— 轨数对上不代表每条都跑满。</p>\n";
    out << "  <table>\n    <tr><th>流</th><th>声道布局</th><th>采样率</th><th>积分响度</th>"
           "<th>真峰值</th><th>LRA</th><th>静音占比</th><th>最长静音</th><th>覆盖率</th><th>失败/丢帧</th></tr>\n";
    for (std::size_t i = 0; i < analysis.audio_qc_streams.size(); ++i) {
        const model::AudioQcResult& qc = analysis.audio_qc_streams[i];
        const int stream_index =
            (i < analysis.audio_qc_stream_indices.size()) ? analysis.audio_qc_stream_indices[i] : -1;
        if (!qc.analyzed) {
            out << "    <tr class=\"warn\"><td>" << stream_index << "</td><td colspan=\"9\">未能分析"
                << (qc.notes.empty() ? "" : "：" + Html(qc.notes.front())) << "</td></tr>\n";
            continue;
        }
        const int64_t errors = qc.decode_error_packets + qc.decode_error_frames + qc.dropped_frames;
        out << "    <tr><td>" << stream_index << "</td>"
            << "<td>" << Html(qc.metadata.channel_layout) << "</td>"
            << "<td>" << qc.metadata.sample_rate << " Hz</td>"
            << "<td>" << Fixed(qc.integrated_lufs, 2) << " LUFS</td>"
            << "<td>" << Fixed(qc.true_peak_dbtp, 2) << " dBTP</td>"
            << "<td>" << Fixed(qc.loudness_range_lu, 2) << " LU</td>"
            << "<td>" << Fixed(qc.silence_ratio * 100.0, 2) << " %</td>"
            << "<td>" << Fixed(qc.longest_silence_seconds, 2) << " s</td>"
            << "<td>" << Fixed(qc.coverage_ratio * 100.0, 1) << " %</td>"
            << "<td>" << Int64Text(errors) << "</td></tr>\n";
    }
    out << "  </table>\n";
}

void AppendMainTrackAudioQc(std::ostringstream& out, const model::AudioQcResult& qc) {
    out << "  <table>\n    <tr><th>指标</th><th>值</th></tr>\n";
    out << "    <tr><td>积分响度</td><td>" << Fixed(qc.integrated_lufs, 2) << " LUFS</td></tr>\n";
    out << "    <tr><td>真峰值</td><td>" << Fixed(qc.true_peak_dbtp, 2) << " dBTP</td></tr>\n";
    out << "    <tr><td>响度范围 LRA</td><td>" << Fixed(qc.loudness_range_lu, 2) << " LU</td></tr>\n";
    out << "    <tr><td>采样峰值</td><td>" << Fixed(qc.sample_peak_dbfs, 2) << " dBFS</td></tr>\n";
    out << "    <tr><td>静音占比</td><td>" << Fixed(qc.silence_ratio * 100.0, 2) << " %</td></tr>\n";
    out << "    <tr><td>削波样本</td><td>" << qc.clipping_sample_count << "</td></tr>\n";
    out << "  </table>\n";
}

// MPEG-TS 传输层体检。为什么必须整体落进报告见 QcReportExporterJson.cpp 同节注释：
// 规则只在命中时才有 detail，未命中什么都不留，所以"扫了多少包、是否扫完"要由
// 报告自己说，否则 container.ts.* 的未命中无法区分"没问题"与"没证据"。
void AppendTransportStream(std::ostringstream& out, const model::TransportStreamInfo& ts) {
    if (!ts.analyzed) {
        out << "  <p class=\"meta\">未拿到传输层结论，以下 container.ts.* 规则的未命中"
               "只代表没有证据，不代表没有问题。";
        if (!ts.error_message.empty()) {
            out << " 原因: " << Html(ts.error_message);
        }
        out << "</p>\n";
        return;
    }
    out << "  <table>\n    <tr><th>指标</th><th>值</th></tr>\n";
    out << "    <tr><td>包长</td><td>" << ts.packet_size << " 字节</td></tr>\n";
    out << "    <tr><td>扫描范围</td><td>" << Int64Text(ts.scanned_packets) << " / " << Int64Text(ts.estimated_packets)
        << " 包 " << (ts.scan_complete ? "（已扫全文件）" : "（只扫了前若干包，结论不代表整个文件）") << "</td></tr>\n";
    out << "    <tr><td>节目 / 流 / 服务</td><td>" << ts.programs << " / " << ts.streams << " / " << ts.services
        << "</td></tr>\n";
    out << "    <tr><td>PAT / PMT / SDT</td><td>" << (ts.has_pat ? "有" : "无") << " / " << (ts.has_pmt ? "有" : "无")
        << " / " << (ts.has_sdt ? "有" : "无") << "</td></tr>\n";
    out << "    <tr><td>失步次数</td><td>" << Int64Text(ts.sync_loss) << "</td></tr>\n";
    out << "    <tr><td>连续计数错误</td><td>" << Int64Text(ts.continuity_errors) << "（占已扫包 "
        << Fixed(ts.ContinuityErrorPercent(), 3) << "%）</td></tr>\n";
    out << "    <tr><td>加扰包</td><td>" << Int64Text(ts.scrambled_packets) << "</td></tr>\n";
    out << "    <tr><td>最大 PCR 间隔</td><td>" << Fixed(ts.pcr_max_gap_ms, 1) << " ms"
        << (ts.pcr_max_gap_ms > 0.0 ? "" : "（未采到 PCR）") << "</td></tr>\n";
    // 载荷级：没扫过要明说，否则 0 会被读成"没有断流 / 每个 GOP 都有 IDR"。
    if (!ts.pes_payload_scanned) {
        out << "    <tr><td>PES 载荷级检查</td><td>未执行（非 H.264/HEVC，"
               "或 scan_pes_payload 已关闭）</td></tr>\n";
    } else if (ts.pes_streams_checked <= 0) {
        out << "    <tr><td>PES 载荷级检查</td><td>没有可跟踪的 ES"
               "（缺 PMT / 全加扰）</td></tr>\n";
    } else {
        out << "    <tr><td>PES 载荷级检查</td><td>跟踪 " << ts.pes_streams_checked << " 条 ES，识别到 "
            << Int64Text(ts.idr_count) << " 个随机接入点</td></tr>\n";
        out << "    <tr><td>最长无 IDR</td><td>" << Fixed(ts.max_no_idr_interval_ms, 1) << " ms"
            << (ts.max_no_idr_pid.empty() ? "" : ("（PID " + Html(ts.max_no_idr_pid) + "）"))
            << (ts.video_pids_without_idr > 0
                    ? "，有 " + std::to_string(ts.video_pids_without_idr) + " 条视频 PID 整段没有 IDR"
                    : "")
            << "</td></tr>\n";
        out << "    <tr><td>最大 PES 断档</td><td>" << Fixed(ts.max_pid_gap_ms, 1) << " ms"
            << (ts.max_pid_gap_pid.empty() ? "" : ("（PID " + Html(ts.max_pid_gap_pid) + "）"))
            << (ts.stalled_pids > 1 ? "，共 " + std::to_string(ts.stalled_pids) + " 个 PID 超阈值" : "")
            << "</td></tr>\n";
    }
    out << "  </table>\n";
}

// 字幕与辅助数据（功能 9）。
//
// 字幕问题本身已经按规则 id 进了「问题清单」，这一节补的是**数据**：
// 每条字幕流的格式 / 语言 / 解析状态，以及 cue 级问题的具体时间点 ——
// 交付审核里"少了一句字幕""字幕从第几秒开始丢"只能靠这些数字定位。
// 只有字幕 / 时码 / 辅助数据任一分析真的跑出结果才落节：全都没跑时落空节会让人
// 误以为"查过且没问题"（与「画质 QC」同一口径）。
void AppendSubtitleAux(std::ostringstream& out, const model::AnalysisResult& analysis) {
    const bool subtitle_analyzed = analysis.subtitle.analyzed;
    const bool timecode_analyzed = analysis.timecode.analyzed;
    const bool aux_analyzed = analysis.aux_data.analyzed;

    const model::SubtitleAnalysisResult& sub = analysis.subtitle;
    const model::TimecodeAnalysisResult& tc = analysis.timecode;
    const model::AuxiliaryDataResult& aux = analysis.aux_data;

    if (subtitle_analyzed) {
        int stream_level = 0;
        for (const model::SubtitleIssue& issue : sub.issues) {
            if (issue.IsStreamLevel())
                ++stream_level;
        }
        out << "  <p class=\"meta\">字幕流 " << sub.streams.size() << " 条（文本 " << sub.text_stream_count
            << " / 图形 " << sub.bitmap_stream_count << "），cue " << sub.cues.size() << " 条，问题 "
            << sub.issues.size() << " 处（流级 " << stream_level << " / cue 级 "
            << (static_cast<int>(sub.issues.size()) - stream_level) << "）";
        if (sub.cues_truncated)
            out << " ｜ <strong>cue 明细已达每流上限并截断，下表只含前若干条</strong>";
        out << "</p>\n";

        if (!sub.streams.empty()) {
            out << "  <table>\n    <tr><th>流</th><th>编码</th><th>格式</th><th>承载</th><th>语言</th>"
                   "<th>默认</th><th>强制</th><th>听障</th><th>已解析</th><th>Cue 数</th><th>说明</th></tr>\n";
            for (const model::SubtitleStreamInfo& stream : sub.streams) {
                out << "    <tr><td>" << stream.stream_index << "</td><td>" << Html(stream.codec_name) << "</td><td>"
                    << Html(model::ToString(stream.format)) << "</td><td>"
                    << Html(stream.embedded ? std::string("视频内嵌 CC") : std::string(model::ToString(stream.kind)))
                    << "</td><td>" << Html(stream.language.empty() ? std::string("-") : stream.language) << "</td><td>"
                    << (stream.default_disposition ? "是" : "否") << "</td><td>" << (stream.forced ? "是" : "否")
                    << "</td><td>" << (stream.hearing_impaired ? "是" : "否") << "</td><td>"
                    << (stream.IsText() ? (stream.parsed ? "是" : "否") : "-") << "</td><td>";
                if (stream.truncated)
                    out << stream.cue_count << "（已截断）";
                else
                    out << stream.cue_count;
                out << "</td><td>" << Html(stream.note.empty() ? std::string("-") : stream.note) << "</td></tr>\n";
            }
            out << "  </table>\n";
        }

        if (!sub.issues.empty()) {
            out << "  <table>\n    <tr><th>流</th><th>cue</th><th>级别</th><th>问题</th>"
                   "<th>开始</th><th>结束</th><th>说明</th></tr>\n";
            // 逐条 cue 问题的量级可能上千（长片 + 密集字幕），HTML 只列前 100 条，
            // 全量明细留给 JSON；否则报告体积和打开速度都会被拖垮。
            constexpr std::size_t kMaxListedIssues = 100;
            std::size_t listed = 0;
            for (const model::SubtitleIssue& issue : sub.issues) {
                if (listed >= kMaxListedIssues)
                    break;
                ++listed;
                const bool cue_level = !issue.IsStreamLevel();
                out << "    <tr class=\"" << SeverityClass(issue.severity) << "\"><td>" << issue.stream_index
                    << "</td><td>" << (cue_level ? std::to_string(issue.cue_index + 1) : std::string("-"))
                    << "</td><td>" << Html(model::ToString(issue.severity)) << "</td><td>"
                    << Html(model::ToString(issue.type)) << "</td><td>"
                    << (cue_level && issue.start_seconds >= 0.0 ? Fixed(issue.start_seconds, 3) + " s"
                                                                : std::string("-"))
                    << "</td><td>"
                    << (cue_level && issue.end_seconds >= 0.0 ? Fixed(issue.end_seconds, 3) + " s" : std::string("-"))
                    << "</td><td>" << Html(issue.detail) << "</td></tr>\n";
            }
            out << "  </table>\n";
            if (sub.issues.size() > kMaxListedIssues) {
                out << "  <p class=\"meta\">另有 " << (sub.issues.size() - kMaxListedIssues)
                    << " 条字幕问题未列出，完整列表见 JSON 报告的 subtitle_aux.issues。</p>\n";
            }
        }
    } else {
        out << "  <p class=\"meta\">字幕分析未产出结果。</p>\n";
    }

    if (timecode_analyzed) {
        out << "  <p class=\"meta\">首帧时码 " << Html(tc.has_primary ? tc.primary.ToString() : std::string("无"))
            << " ｜ 帧率 " << (tc.primary_frame_rate > 0.0 ? Fixed(tc.primary_frame_rate, 3) : std::string("未知"))
            << " fps" << (tc.primary_drop_frame ? "（drop-frame）" : "") << " ｜ 章节 " << tc.chapters.size()
            << " 个，问题 " << tc.chapter_issues.size() << " 处</p>\n";
    }
    if (aux_analyzed) {
        out << "  <p class=\"meta\">SCTE-35 cue " << aux.scte35_cue_count << " 条（OUT " << aux.scte35_out_count
            << " / IN " << aux.scte35_in_count << "）｜ metadata " << aux.metadata.size() << " 条</p>\n";
    }
}

void AppendComparisonTable(std::ostringstream& out, const qc::QcComparison& comparison) {
    out << "  <p class=\"meta\">原文件: " << Html(comparison.left_path)
        << " ｜ 对比文件: " << Html(comparison.right_path) << " ｜ 差异项: " << comparison.DifferentCount() << "</p>\n";
    out << "  <table>\n    <tr><th>分组</th><th>字段</th><th>原文件</th><th>对比文件</th>"
           "<th>差异</th></tr>\n";
    for (const auto& row : comparison.rows) {
        if (row.diff == qc::QcFieldDiff::Unavailable)
            continue;
        out << "    <tr><td>" << Html(row.group) << "</td><td>" << Html(row.field) << "</td><td>" << Html(row.left)
            << " " << Html(row.unit) << "</td><td>" << Html(row.right) << " " << Html(row.unit) << "</td><td>"
            << Html(qc::ToString(row.diff)) << "</td></tr>\n";
    }
    out << "  </table>\n";
}

// 规则快照：让结论可复现。同一份文件换一套阈值会得到完全不同的判定，报告里不带快照时，
// "没报问题"和"阈值放得很宽"在纸面上长得一模一样。
void AppendRuleSnapshot(std::ostringstream& out, const model::QcReport& report) {
    out << "  <table>\n    <tr><th>规则</th><th>类别</th><th>阈值</th><th>启用</th></tr>\n";
    for (const auto& rule : report.rules) {
        out << "    <tr><td>" << Html(rule.name) << " (" << Html(rule.id) << ")</td><td>"
            << Html(model::ToString(rule.category)) << "</td><td>" << Fixed(rule.threshold, 2) << " " << Html(rule.unit)
            << "</td><td>" << (rule.enabled ? "是" : "否") << "</td></tr>\n";
    }
    out << "  </table>\n";
}

void AppendFooter(std::ostringstream& out) {
    out << "  <p class=\"meta\">Generated by VideoEye 2.0 ｜ schema version " << kReportSchemaVersion
        << "</p>\n</body>\n</html>\n";
}

// 章节分派。
//
// ❗ 章节的"出不出现"由 QcReportSections 的章节计划统一决定，这里不再重复判断 ——
// 两端各写一份 if 正是漂移的来源（历史上 HTML 的「流列表」「规则快照」无条件输出，
// 而纯文本没数据时整节省略，同一份结论换格式就少两节）。switch 不写 default，
// 新增枚举值遗漏时 -Wswitch 会告警，告警门禁拦在 diff 上。
void AppendSectionHtml(std::ostringstream& out, QcReportSection section, const QcExportBundle& bundle) {
    out << "  <h2>" << Html(QcReportSectionTitle(section).html) << "</h2>\n";
    const qc::QcRunResult& run = bundle.run;
    switch (section) {
    case QcReportSection::Summary:
        AppendVerdict(out, run);
        break;
    case QcReportSection::Issues:
        AppendIssueList(out, run.report);
        break;
    case QcReportSection::Coverage:
        AppendCoverageTable(out, run.analysis);
        break;
    case QcReportSection::ParameterTimelines:
        AppendParameterTimelines(out, run.analysis);
        break;
    case QcReportSection::FrameOrder:
        AppendFrameOrder(out, run.analysis);
        break;
    case QcReportSection::BitrateGop:
        AppendBitrateGop(out, run.analysis);
        break;
    case QcReportSection::VisualQc:
        AppendVisualQc(out, run.analysis);
        break;
    case QcReportSection::Streams:
        AppendStreamList(out, run.analysis);
        break;
    case QcReportSection::PerTrackAudio:
        AppendPerTrackAudioQc(out, run.analysis);
        break;
    case QcReportSection::MainTrackAudio:
        AppendMainTrackAudioQc(out, run.analysis.audio_qc);
        break;
    case QcReportSection::TransportStream:
        AppendTransportStream(out, run.analysis.ts_transport);
        break;
    case QcReportSection::SubtitleAux:
        AppendSubtitleAux(out, run.analysis);
        break;
    case QcReportSection::Comparison:
        AppendComparisonTable(out, bundle.comparison);
        break;
    case QcReportSection::RuleSnapshot:
        AppendRuleSnapshot(out, run.report);
        break;
    }
}

} // namespace

// ===========================================================================
// HTML
// ===========================================================================

std::string QcReportExporter::BuildHtml(const QcExportBundle& bundle) {
    const model::QcReport& report = bundle.run.report;

    // 章节顺序与"出不出这一节"都来自 PlanQcReportSections()（纯文本用的是同一份计划），
    // 这里只负责按序渲染 —— 谁也不能再在某一端悄悄多出/少掉一节。
    std::ostringstream out;
    AppendDocumentHead(out, report);
    AppendTitleAndMeta(out, bundle, bundle.run, report);
    for (const QcReportSection section : PlanQcReportSections(bundle))
        AppendSectionHtml(out, section, bundle);
    AppendFooter(out);
    return out.str();
}

bool QcReportExporter::ExportHtml(const std::string& path, const QcExportBundle& bundle) {
    return WriteUtf8File(path, BuildHtml(bundle));
}

std::string QcReportExporter::BuildComparisonHtml(const qc::QcComparison& comparison) {
    std::ostringstream out;
    out << "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n  <meta charset=\"UTF-8\">\n"
        << "  <title>VideoEye 文件对比</title>\n  <style>\n"
        << "    body { font-family: 'Microsoft YaHei', Arial, sans-serif; margin: 24px; }\n"
        << "    table { border-collapse: collapse; width: 100%; margin-top: 10px; font-size: 13px; }\n"
        << "    th, td { border: 1px solid #d8dee6; padding: 6px 8px; text-align: left; }\n"
        << "    th { background: #f2f4f7; }\n"
        << "    .different td { background: #fff5f5; }\n"
        << "    .meta { color: #6b7280; font-size: 12px; }\n"
        << "  </style>\n</head>\n<body>\n";
    out << "  <h1>VideoEye 文件对比</h1>\n";
    out << "  <p class=\"meta\">原文件: " << Html(comparison.left_path)
        << "<br>对比文件: " << Html(comparison.right_path) << "<br>评分 " << Fixed(comparison.left_score, 1) << " → "
        << Fixed(comparison.right_score, 1) << " ｜ 差异项 " << comparison.DifferentCount() << " / "
        << comparison.AvailableRowCount() << "</p>\n";
    out << "  <table>\n    <tr><th>分组</th><th>字段</th><th>原文件</th><th>对比文件</th>"
           "<th>单位</th><th>判定</th><th>差值</th></tr>\n";
    for (const auto& row : comparison.rows) {
        const bool different = row.diff == qc::QcFieldDiff::Different;
        out << "    <tr" << (different ? " class=\"different\"" : "") << "><td>" << Html(row.group) << "</td><td>"
            << Html(row.field) << "</td><td>" << Html(row.left) << "</td><td>" << Html(row.right) << "</td><td>"
            << Html(row.unit) << "</td><td>" << Html(qc::ToString(row.diff)) << "</td><td>"
            << (row.numeric ? Fixed(row.delta, 3) : std::string()) << "</td></tr>\n";
    }
    out << "  </table>\n</body>\n</html>\n";
    return out.str();
}

bool QcReportExporter::ExportComparisonHtml(const std::string& path, const qc::QcComparison& comparison) {
    return WriteUtf8File(path, BuildComparisonHtml(comparison));
}

bool QcReportExporter::ExportBatchSummaryHtml(const std::string& path, const QcBatchSummaryInput& input) {
    std::ostringstream out;
    out << "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n  <meta charset=\"UTF-8\">\n"
        << "  <title>VideoEye 批量 QC 汇总</title>\n  <style>\n"
        << "    body { font-family: 'Microsoft YaHei', Arial, sans-serif; margin: 24px; }\n"
        << "    table { border-collapse: collapse; width: 100%; margin-top: 10px; font-size: 13px; }\n"
        << "    th, td { border: 1px solid #d8dee6; padding: 6px 8px; text-align: left; }\n"
        << "    th { background: #f2f4f7; }\n"
        << "    .bad td:nth-child(5) { color: #b3261e; font-weight: bold; }\n"
        << "    .meta { color: #6b7280; font-size: 12px; }\n"
        << "  </style>\n</head>\n<body>\n";
    out << "  <h1>VideoEye 批量 QC 汇总</h1>\n";
    out << "  <p class=\"meta\">目录: " << Html(input.root) << " ｜ 模板: " << Html(input.profile_name) << " ("
        << Html(input.profile_id) << ") ｜ 完成 " << input.succeeded << " / 失败 " << input.failed << " / 超时 "
        << input.timed_out << " / 取消 " << input.cancelled << " / 跳过 " << input.skipped << " ｜ 耗时 "
        << Fixed(input.elapsed_ms, 0) << " ms" << (input.completed ? "" : " ｜ <b>未完成（被取消）</b>") << "</p>\n";
    out << "  <table>\n    <tr><th>文件</th><th>状态</th><th>评分</th><th>结论</th>"
           "<th>致命</th><th>错误</th><th>警告</th><th>提示</th><th>耗时(ms)</th><th>输出</th></tr>\n";
    for (const auto& row : input.rows) {
        const bool bad = row.critical_count > 0 || row.error_count > 0;
        out << "    <tr" << (bad ? " class=\"bad\"" : "") << "><td>" << Html(row.path) << "</td><td>"
            << Html(row.status) << "</td><td>" << Fixed(row.score, 1) << "</td><td>" << Html(row.verdict) << "</td><td>"
            << row.critical_count << "</td><td>" << row.error_count << "</td><td>" << row.warning_count << "</td><td>"
            << row.info_count << "</td><td>" << Fixed(row.elapsed_ms, 0) << "</td><td>" << Html(row.output_path)
            << "</td></tr>\n";
    }
    out << "  </table>\n</body>\n</html>\n";
    return WriteUtf8File(path, out.str());
}

} // namespace reporting
} // namespace videoeye