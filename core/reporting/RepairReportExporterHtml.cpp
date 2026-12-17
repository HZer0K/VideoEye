#include "core/reporting/RepairReportExporter.h"

#include "core/reporting/RepairReportExporterInternal.h"

#include <sstream>
#include <string>

namespace videoeye {
namespace reporting {
namespace detail {

namespace {

std::string EscapeHtml(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

} // namespace

std::string BuildHtmlReport(const model::RepairResult& result) {
    std::ostringstream html;
    html << "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
         << "<title>VideoEye 修复报告</title><style>"
         << "body{font-family:-apple-system,'Segoe UI',sans-serif;background:#f6f7f9;color:#1f2328;margin:24px}"
         << ".card{background:#fff;border-radius:10px;padding:20px 24px;margin-bottom:16px;box-shadow:0 1px 4px "
            "rgba(0,0,0,.08)}"
         << "h1{font-size:22px;margin:0 0 8px}h2{font-size:16px;margin:0 0 12px;color:#57606a}"
         << "table{border-collapse:collapse;width:100%;font-size:13px}td,th{border-bottom:1px solid "
            "#eaeef2;padding:6px 8px;text-align:left;vertical-align:top}"
         << "th{width:180px;color:#57606a;font-weight:500}"
         << ".ok{color:#1a7f37}.fail{color:#cf222e}.warn{color:#9a6700}.muted{color:#57606a}"
         << "li{font-size:13px;margin:4px 0}"
         << "code{background:#f0f2f4;border-radius:4px;padding:1px 4px}"
         << "</style></head><body>";
    html << "<div class=\"card\"><h1>VideoEye 视频修复报告</h1>"
         << "<p class=\"muted\">" << EscapeHtml(result.result_id) << " · " << EscapeHtml(result.created_at_iso8601)
         << " · " << EscapeHtml(result.ffmpeg_version) << "</p></div>";
    for (const auto& section : BuildSections(result)) {
        html << "<div class=\"card\"><h2>" << EscapeHtml(section.title) << "</h2>";
        if (!section.rows.empty()) {
            html << "<table>";
            for (const auto& row : section.rows)
                html << "<tr><th>" << EscapeHtml(row.first) << "</th><td>" << EscapeHtml(row.second) << "</td></tr>";
            html << "</table>";
        }
        if (!section.items.empty()) {
            html << "<ul>";
            for (const auto& item : section.items)
                html << "<li>" << EscapeHtml(item) << "</li>";
            html << "</ul>";
        }
        html << "</div>";
    }
    html << "</body></html>";
    return html.str();
}

} // namespace detail
} // namespace reporting
} // namespace videoeye
