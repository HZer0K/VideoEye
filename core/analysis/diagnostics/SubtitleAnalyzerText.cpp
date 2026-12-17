// 字幕的纯文本解析与 cue 校验（从 SubtitleAnalyzer.cpp 拆出）。
//
// 这一半完全不依赖 avformat：SRT / ASS-SSA / WebVTT / MicroDVD 的解析器、
// UTF-8 与乱码判定、阅读速度与重叠/时长等规则都在这里，单测直接调静态函数。
// 另一半（流登记、逐包分派、内嵌 CC、图形字幕段头）见 SubtitleAnalyzer.cpp /
// SubtitleAnalyzerCaption.cpp / SubtitleAnalyzerGraphic.cpp。

#include "core/analysis/diagnostics/SubtitleAnalyzer.h"

#include "core/analysis/diagnostics/SubtitleAnalyzerInternal.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace videoeye {

namespace {

using diagnostics::detail::FlattenText;
using diagnostics::detail::StripAngleTags;
using diagnostics::detail::Trim;

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            lines.push_back(current);
            current.clear();
        } else if (c != '\r') {
            current.push_back(c);
        }
    }
    if (!current.empty())
        lines.push_back(current);
    return lines;
}

bool IsAllDigits(const std::string& text) {
    if (text.empty())
        return false;
    for (char c : text) {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

bool StartsWithIgnoreCase(const std::string& text, const char* prefix) {
    if (prefix == nullptr)
        return false;
    const size_t n = std::strlen(prefix);
    if (text.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char a = static_cast<unsigned char>(text[i]);
        const unsigned char b = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(a) != std::tolower(b))
            return false;
    }
    return true;
}

// '<' 什么时候是标签开始？只看两种真实存在的写法：
//   HTML 标签 <i> / </i> / <font ...>，以及 WebVTT 时间戳标签 <00:01:02.500>。
// 字幕正文里的比较符号（如 "2<3,5>1,4<6"）不能当标签删掉 —— 否则可见文本与
// 字符数都会失真，阅读速度跟着误报。
bool IsAngleTagStart(const std::string& text, size_t pos) {
    const size_t next = pos + 1;
    if (next >= text.size())
        return false;
    const unsigned char c = static_cast<unsigned char>(text[next]);
    if (std::isalpha(c) || c == '/')
        return true;
    if (!std::isdigit(c))
        return false;
    // 数字开头只有 "mm:ss" / "hh:mm:ss" 这种时间戳才算标签
    for (size_t i = next; i < text.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch == ':')
            return true;
        if (!std::isdigit(ch))
            return false;
    }
    return false;
}

// 时间串 -> 秒：支持 "SS.mmm" / "MM:SS.mmm" / "HH:MM:SS,mmm" / "H:MM:SS.cc"
bool TimestampToSeconds(const std::string& raw, double& seconds) {
    std::string text = Trim(raw);
    const size_t space = text.find_first_of(" \t");
    if (space != std::string::npos)
        text = text.substr(0, space); // WebVTT 的 cue settings
    if (text.empty())
        return false;

    std::vector<std::string> parts;
    std::string current;
    for (char c : text) {
        if (c == ':') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    parts.push_back(current);
    if (parts.size() < 1 || parts.size() > 4)
        return false;

    std::string last = parts.back();
    double fraction = 0.0;
    const size_t sep = last.find_first_of(".,");
    if (sep != std::string::npos) {
        const std::string frac_text = last.substr(sep + 1);
        for (char c : frac_text) {
            if (!std::isdigit(static_cast<unsigned char>(c)))
                return false;
        }
        double divisor = 1.0;
        for (size_t i = 0; i < frac_text.size(); ++i)
            divisor *= 10.0;
        fraction = static_cast<double>(std::atoll(frac_text.c_str())) / divisor;
        last = last.substr(0, sep);
    }
    for (char c : last) {
        if (!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }

    const size_t n = parts.size();
    const double seconds_part = static_cast<double>(std::atoll(last.c_str())) + fraction;
    double minutes = 0.0;
    double hours = 0.0;
    if (n >= 2) {
        const std::string& m = parts[n - 2];
        for (char c : m) {
            if (!std::isdigit(static_cast<unsigned char>(c)))
                return false;
        }
        minutes = static_cast<double>(std::atoll(m.c_str()));
    }
    if (n >= 3) {
        const std::string& h = parts[n - 3];
        for (char c : h) {
            if (!std::isdigit(static_cast<unsigned char>(c)))
                return false;
        }
        hours = static_cast<double>(std::atoll(h.c_str()));
    }
    seconds = hours * 3600.0 + minutes * 60.0 + seconds_part;
    return true;
}

// SRT / WebVTT 共用的分块解析
bool ParseCueBlocks(const std::string& text, bool webvtt, std::vector<ParsedSubtitleCue>& out) {
    const std::vector<std::string> lines = SplitLines(text);
    std::vector<std::string> block;
    bool saw_any = false;

    auto parse_block = [&](const std::vector<std::string>& blk) {
        if (blk.empty())
            return;
        if (webvtt && (StartsWithIgnoreCase(blk.front(), "NOTE") || StartsWithIgnoreCase(blk.front(), "STYLE") ||
                       StartsWithIgnoreCase(blk.front(), "REGION"))) {
            return;
        }
        size_t time_line = std::string::npos;
        for (size_t i = 0; i < blk.size(); ++i) {
            if (blk[i].find("-->") != std::string::npos) {
                time_line = i;
                break;
            }
        }
        if (time_line == std::string::npos)
            return;

        const std::string& timing = blk[time_line];
        const size_t arrow = timing.find("-->");
        std::string start_text = Trim(timing.substr(0, arrow));
        std::string end_text = Trim(timing.substr(arrow + 3));

        ParsedSubtitleCue cue;
        if (!TimestampToSeconds(start_text, cue.start_seconds))
            return;
        if (!TimestampToSeconds(end_text, cue.end_seconds))
            return;

        // 序号列（SRT 必有，WebVTT 可选且可以是任意标识）
        if (time_line > 0 && IsAllDigits(Trim(blk[time_line - 1]))) {
            cue.cue_number = static_cast<int>(std::atoll(Trim(blk[time_line - 1]).c_str()));
        }

        std::string raw;
        for (size_t i = time_line + 1; i < blk.size(); ++i) {
            if (i > time_line + 1)
                raw.push_back('\n');
            raw += blk[i];
        }
        cue.raw_text = Trim(raw);
        // SRT 里也常出现 {\an8} 之类的 ASS 覆盖指令，必须一并剥掉，
        // 否则这些控制符会计进字符数并出现在导出文本里。
        cue.text = FlattenText(StripAngleTags(SubtitleAnalyzer::StripAssOverrides(cue.raw_text)));
        cue.valid = true;
        out.push_back(std::move(cue));
        saw_any = true;
    };

    for (const std::string& line : lines) {
        if (Trim(line).empty()) {
            parse_block(block);
            block.clear();
            continue;
        }
        block.push_back(line);
    }
    parse_block(block);
    return saw_any;
}

std::string Cea608Char(uint8_t byte) {
    const uint8_t value = static_cast<uint8_t>(byte & 0x7F);
    switch (value) {
    case 0x2A:
        return "\xC3\xA1"; // á
    case 0x5C:
        return "\xC3\xA9"; // é
    case 0x5E:
        return "\xC3\xAD"; // í
    case 0x5F:
        return "\xC3\xB3"; // ó
    case 0x60:
        return "\xC3\xBA"; // ú
    case 0x7B:
        return "\xC3\xA7"; // ç
    case 0x7C:
        return "\xC3\xB7"; // ÷
    case 0x7D:
        return "\xC3\x91"; // Ñ
    case 0x7E:
        return "\xC3\xB1"; // ñ
    case 0x7F:
        return "\xE2\x96\x88"; // █
    default:
        break;
    }
    if (value >= 0x20 && value <= 0x7F)
        return std::string(1, static_cast<char>(value));
    return std::string();
}

// UTF-8 码点迭代；非法序列按 U+FFFD 处理并继续前进，避免整段文本被判成乱码
bool NextUtf8CodePoint(const std::string& text, size_t& pos, uint32_t& code_point) {
    if (pos >= text.size())
        return false;
    const unsigned char lead = static_cast<unsigned char>(text[pos]);
    if (lead < 0x80) {
        code_point = lead;
        ++pos;
        return true;
    }
    int extra = 0;
    uint32_t value = 0;
    if ((lead & 0xE0) == 0xC0) {
        extra = 1;
        value = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
        extra = 2;
        value = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
        extra = 3;
        value = lead & 0x07;
    } else {
        code_point = 0xFFFD;
        ++pos;
        return true;
    }
    if (pos + static_cast<size_t>(extra) >= text.size()) {
        code_point = 0xFFFD;
        ++pos;
        return true;
    }
    for (int i = 1; i <= extra; ++i) {
        const unsigned char continuation = static_cast<unsigned char>(text[pos + i]);
        if ((continuation & 0xC0) != 0x80) {
            code_point = 0xFFFD;
            ++pos;
            return true;
        }
        value = (value << 6) | (continuation & 0x3F);
    }
    pos += static_cast<size_t>(extra) + 1;
    code_point = value;
    return true;
}

// 乱码判定只认三类有明确证据的码点：
//   U+FFFD —— 解码失败被替换；私用区 —— 字体映射错位；C0/C1 控制符 —— 二进制被当文本。
// 不去猜"全半角混排"这类风格问题，那种规则会在正常中英混排上大面积误报。
bool FindGarbledReason(const std::string& text, std::string& reason) {
    size_t pos = 0;
    uint32_t code_point = 0;
    while (NextUtf8CodePoint(text, pos, code_point)) {
        if (code_point == 0xFFFD) {
            reason = "包含 U+FFFD 替换字符";
            return true;
        }
        if ((code_point >= 0xE000 && code_point <= 0xF8FF) || (code_point >= 0xF0000 && code_point <= 0xFFFFD) ||
            (code_point >= 0x100000 && code_point <= 0x10FFFD)) {
            char buf[64] = {0};
            std::snprintf(buf, sizeof(buf), "包含私用区码点 U+%04X", code_point);
            reason = buf;
            return true;
        }
        const bool c0_control = code_point < 0x20 && code_point != '\n' && code_point != '\r' && code_point != '\t';
        const bool c1_control = code_point >= 0x80 && code_point <= 0x9F;
        if (c0_control || c1_control) {
            char buf[64] = {0};
            std::snprintf(buf, sizeof(buf), "包含控制字符 U+%04X", code_point);
            reason = buf;
            return true;
        }
    }
    return false;
}

// 中日韩文字（含扩展区、假名、谚文）：阅读速度要按"字"而不是按"字母"算。
bool IsCjkCodePoint(uint32_t code_point) {
    return (code_point >= 0x2E80 && code_point <= 0x9FFF) || // 部首 + CJK 统一表意文字
           (code_point >= 0xA960 && code_point <= 0xA97F) || // 谚文字母扩展
           (code_point >= 0xAC00 && code_point <= 0xD7AF) || // 谚文音节
           (code_point >= 0xF900 && code_point <= 0xFAFF) || // CJK 兼容表意文字
           (code_point >= 0xFF66 && code_point <= 0xFF9F) || // 半角片假名
           (code_point >= 0x20000 && code_point <= 0x3FFFF); // CJK 扩展 B 及以后
}

bool IsCjkLanguage(const std::string& language) {
    std::string lower;
    lower.reserve(language.size());
    for (char c : language)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return lower == "zh" || lower == "chi" || lower == "zho" || lower == "cmn" || lower == "ja" || lower == "jpn" ||
           lower == "ko" || lower == "kor" || lower.rfind("zh-", 0) == 0 || lower.rfind("zh_", 0) == 0 ||
           lower.rfind("ja-", 0) == 0 || lower.rfind("ko-", 0) == 0;
}

// 很多外挂字幕没有 language tag，退到文本本身判：可见字符里中日韩占 30% 就按 CJK 阈值。
bool TextLooksLikeCjk(const std::string& text) {
    size_t visible = 0;
    size_t cjk = 0;
    size_t pos = 0;
    uint32_t code_point = 0;
    while (NextUtf8CodePoint(text, pos, code_point)) {
        if (code_point == ' ' || code_point == '\t' || code_point == '\n' || code_point == '\r')
            continue;
        ++visible;
        if (IsCjkCodePoint(code_point))
            ++cjk;
    }
    return visible >= 2 && cjk * 10 >= visible * 3;
}

} // namespace

namespace diagnostics {
namespace detail {

std::string Trim(const std::string& in) {
    size_t begin = 0;
    size_t end = in.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(in[begin])))
        ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(in[end - 1])))
        --end;
    return in.substr(begin, end - begin);
}

// 展示用单行文本：换行/制表符压成空格，连续空格合并
std::string FlattenText(const std::string& in) {
    std::string out;
    bool pending_space = false;
    for (char c : in) {
        if (c == '\n' || c == '\r' || c == '\t') {
            pending_space = !out.empty();
            continue;
        }
        if (c == ' ') {
            if (!out.empty())
                pending_space = true;
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(c);
    }
    return Trim(out);
}

std::string StripAngleTags(const std::string& in) {
    std::string out;
    size_t i = 0;
    while (i < in.size()) {
        if (in[i] == '<' && IsAngleTagStart(in, i)) {
            const size_t close = in.find('>', i + 1);
            if (close == std::string::npos) {
                out.append(in, i, std::string::npos);
                break;
            }
            i = close + 1;
            continue;
        }
        out.push_back(in[i]);
        ++i;
    }
    return out;
}

bool IsNativelyParsedFormat(model::SubtitleFormat format) {
    switch (format) {
    case model::SubtitleFormat::Srt:
    case model::SubtitleFormat::Ssa:
    case model::SubtitleFormat::Ass:
    case model::SubtitleFormat::WebVtt:
    case model::SubtitleFormat::MovText:
        return true;
    default:
        return false;
    }
}

// ISO 639-2 里这几个码都表示"没有确定的单一语言"：
//   und 未指定（demuxer 在文件没写语言时填的就是它，MP4 mdhd 的 0x55C4）
//   mul 多语言 / zxx 无语言内容 / xxx 保留未定义
// 它们都不是空串，但语义上等于"没标语言"：播放器照样没法按界面语言自动选轨，
// 所以 missing_language 要把它们和空串一样算缺失。unk / unknown 是非标准写法，一并覆盖。
bool IsUnspecifiedLanguage(const std::string& language) {
    if (language.empty())
        return true;
    static const char* const kPlaceholders[] = {"und", "undetermined", "unk", "unknown", "mul", "zxx", "xxx"};
    std::string lower;
    lower.reserve(language.size());
    for (char c : language) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    for (const char* placeholder : kPlaceholders) {
        if (lower == placeholder)
            return true;
    }
    return false;
}

} // namespace detail
} // namespace diagnostics

model::SubtitleFormat SubtitleAnalyzer::FormatFromCodecId(int codec_id) {
    switch (codec_id) {
    case AV_CODEC_ID_SUBRIP:
    case AV_CODEC_ID_SRT:
        return model::SubtitleFormat::Srt;
    case AV_CODEC_ID_ASS:
        return model::SubtitleFormat::Ass;
    case AV_CODEC_ID_SSA:
        return model::SubtitleFormat::Ssa;
    case AV_CODEC_ID_WEBVTT:
        return model::SubtitleFormat::WebVtt;
    case AV_CODEC_ID_MOV_TEXT:
        return model::SubtitleFormat::MovText;
    case AV_CODEC_ID_EIA_608:
        return model::SubtitleFormat::Cea608;
    case AV_CODEC_ID_DVB_SUBTITLE:
        return model::SubtitleFormat::DvbSubtitle;
    case AV_CODEC_ID_DVD_SUBTITLE:
        return model::SubtitleFormat::DvdSubtitle;
    case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        return model::SubtitleFormat::HdmvPgs;
    case AV_CODEC_ID_XSUB:
        return model::SubtitleFormat::Xsub;
    case AV_CODEC_ID_DVB_TELETEXT:
        return model::SubtitleFormat::Teletext;
    case AV_CODEC_ID_MICRODVD:
        return model::SubtitleFormat::MicroDvd;
    case AV_CODEC_ID_SUBVIEWER:
    case AV_CODEC_ID_SUBVIEWER1:
        return model::SubtitleFormat::SubViewer;
    case AV_CODEC_ID_SAMI:
        return model::SubtitleFormat::Sami;
    case AV_CODEC_ID_REALTEXT:
        return model::SubtitleFormat::RealText;
    case AV_CODEC_ID_STL:
        return model::SubtitleFormat::Stl;
    case AV_CODEC_ID_JACOSUB:
        return model::SubtitleFormat::JacoSub;
    case AV_CODEC_ID_MPL2:
        return model::SubtitleFormat::Mpl2;
    case AV_CODEC_ID_PJS:
        return model::SubtitleFormat::Pjs;
    case AV_CODEC_ID_VPLAYER:
        return model::SubtitleFormat::VPlayer;
    case AV_CODEC_ID_TEXT:
    case AV_CODEC_ID_TTML:
    case AV_CODEC_ID_HDMV_TEXT_SUBTITLE:
        return model::SubtitleFormat::OtherText;
    default:
        return model::SubtitleFormat::Unknown;
    }
}

model::SubtitleKind SubtitleAnalyzer::KindFromFormat(model::SubtitleFormat format) {
    switch (format) {
    case model::SubtitleFormat::Srt:
    case model::SubtitleFormat::Ssa:
    case model::SubtitleFormat::Ass:
    case model::SubtitleFormat::WebVtt:
    case model::SubtitleFormat::MovText:
    case model::SubtitleFormat::Teletext:
    case model::SubtitleFormat::OtherText:
    case model::SubtitleFormat::MicroDvd:
    case model::SubtitleFormat::SubViewer:
    case model::SubtitleFormat::Sami:
    case model::SubtitleFormat::RealText:
    case model::SubtitleFormat::Stl:
    case model::SubtitleFormat::JacoSub:
    case model::SubtitleFormat::Mpl2:
    case model::SubtitleFormat::Pjs:
    case model::SubtitleFormat::VPlayer:
    case model::SubtitleFormat::AqTitle:
        return model::SubtitleKind::Text;
    case model::SubtitleFormat::Cea608:
    case model::SubtitleFormat::Cea708:
        return model::SubtitleKind::ClosedCaption;
    case model::SubtitleFormat::DvbSubtitle:
    case model::SubtitleFormat::DvdSubtitle:
    case model::SubtitleFormat::HdmvPgs:
    case model::SubtitleFormat::Xsub:
    case model::SubtitleFormat::OtherBitmap:
        return model::SubtitleKind::Bitmap;
    case model::SubtitleFormat::Unknown:
    default:
        return model::SubtitleKind::Unknown;
    }
}

bool SubtitleAnalyzer::ParseTimestamp(const std::string& text, double& seconds) {
    return TimestampToSeconds(text, seconds);
}

std::string SubtitleAnalyzer::StripAssOverrides(const std::string& in) {
    std::string out;
    bool in_brace = false;
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c == '{') {
            in_brace = true;
            continue;
        }
        if (c == '}') {
            in_brace = false;
            continue;
        }
        if (in_brace)
            continue;
        // \N / \n 换行指令 -> 空格
        if (c == '\\' && i + 1 < in.size() && (in[i + 1] == 'N' || in[i + 1] == 'n')) {
            ++i;
            out.push_back(' ');
            continue;
        }
        out.push_back(c);
    }
    return out;
}

std::string SubtitleAnalyzer::StripVttTags(const std::string& in) {
    return StripAngleTags(in);
}

bool SubtitleAnalyzer::ParseSrtText(const std::string& text, std::vector<ParsedSubtitleCue>& out) {
    return ParseCueBlocks(text, false, out);
}

bool SubtitleAnalyzer::ParseWebVttText(const std::string& text, std::vector<ParsedSubtitleCue>& out) {
    const std::vector<std::string> lines = SplitLines(text);
    // 跳过 WEBVTT 头部（到第一个空行为止）
    size_t begin = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (StartsWithIgnoreCase(Trim(lines[i]), "WEBVTT")) {
            begin = i + 1;
            break;
        }
    }
    std::string body;
    for (size_t i = begin; i < lines.size(); ++i) {
        body += lines[i];
        body.push_back('\n');
    }
    return ParseCueBlocks(body, true, out);
}

bool SubtitleAnalyzer::ParseAssDialogueLine(const std::string& line, ParsedSubtitleCue& out) {
    const size_t colon = line.find(':');
    if (colon == std::string::npos)
        return false;
    std::string rest = line.substr(colon + 1);

    // 前 9 个逗号是分隔符，第 10 段是文本（文本里可以带逗号）
    std::vector<std::string> fields;
    size_t start = 0;
    for (int i = 0; i < 9; ++i) {
        const size_t comma = rest.find(',', start);
        if (comma == std::string::npos)
            break;
        fields.push_back(rest.substr(start, comma - start));
        start = comma + 1;
    }
    fields.push_back(rest.substr(start));
    if (fields.size() < 10)
        return false;

    out = ParsedSubtitleCue{};
    if (!TimestampToSeconds(fields[1], out.start_seconds))
        return false;
    if (!TimestampToSeconds(fields[2], out.end_seconds))
        return false;
    out.raw_text = fields[9];
    out.text = FlattenText(StripAssOverrides(out.raw_text));
    out.valid = true;
    return true;
}

bool SubtitleAnalyzer::ParseAssText(const std::string& text, std::vector<ParsedSubtitleCue>& out) {
    const std::vector<std::string> lines = SplitLines(text);
    bool saw_any = false;
    for (const std::string& line : lines) {
        if (!StartsWithIgnoreCase(Trim(line), "dialogue"))
            continue;
        ParsedSubtitleCue cue;
        if (ParseAssDialogueLine(Trim(line), cue)) {
            out.push_back(std::move(cue));
            saw_any = true;
        }
    }
    return saw_any;
}

bool SubtitleAnalyzer::ParseMicroDvdText(const std::string& text, double frame_rate,
                                         std::vector<ParsedSubtitleCue>& out) {
    if (frame_rate <= 1.0)
        frame_rate = 25.0;
    const std::vector<std::string> lines = SplitLines(text);
    bool saw_any = false;
    for (const std::string& line : lines) {
        const std::string trimmed = Trim(line);
        if (trimmed.size() < 5 || trimmed[0] != '{')
            continue;
        const size_t first_close = trimmed.find('}');
        if (first_close == std::string::npos)
            continue;
        const size_t second_open = trimmed.find('{', first_close + 1);
        if (second_open == std::string::npos)
            continue;
        const size_t second_close = trimmed.find('}', second_open + 1);
        if (second_close == std::string::npos)
            continue;

        const long start_frame = std::atol(trimmed.substr(1, first_close - 1).c_str());
        const long end_frame = std::atol(trimmed.substr(second_open + 1, second_close - second_open - 1).c_str());
        std::string body = trimmed.substr(second_close + 1);
        // | 是 MicroDVD 的换行符
        std::replace(body.begin(), body.end(), '|', '\n');

        ParsedSubtitleCue cue;
        cue.start_seconds = static_cast<double>(start_frame) / frame_rate;
        cue.end_seconds = static_cast<double>(end_frame) / frame_rate;
        cue.raw_text = body;
        cue.text = FlattenText(StripAngleTags(StripAssOverrides(body)));
        cue.valid = true;
        // {n}{n} 且文本为空 = 清屏指令，不是"空字幕"，不能计入 cue
        if (cue.text.empty() && std::llabs(end_frame - start_frame) <= 1)
            continue;
        out.push_back(std::move(cue));
        saw_any = true;
    }
    return saw_any;
}

bool SubtitleAnalyzer::IsValidUtf8(const std::string& text) {
    size_t i = 0;
    const size_t n = text.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t extra = 0;
        if ((c & 0xE0) == 0xC0)
            extra = 1;
        else if ((c & 0xF0) == 0xE0)
            extra = 2;
        else if ((c & 0xF8) == 0xF0)
            extra = 3;
        else
            return false;
        if (i + extra >= n)
            return false;
        for (size_t k = 1; k <= extra; ++k) {
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80)
                return false;
        }
        i += extra + 1;
    }
    return true;
}

std::string SubtitleAnalyzer::DecodeCea608Field(const uint8_t* data, size_t size) {
    std::string out;
    if (data == nullptr)
        return out;
    for (size_t i = 0; i + 1 < size; i += 2) {
        const uint8_t first = static_cast<uint8_t>(data[i] & 0x7F);
        const uint8_t second = static_cast<uint8_t>(data[i + 1] & 0x7F);
        // 0x10-0x1F 开头的是控制码对（PAC / mid-row / tab offset 等），不是可见字符
        if (first >= 0x10 && first <= 0x1F)
            continue;
        out += Cea608Char(first);
        if (second >= 0x10 && second <= 0x1F)
            continue;
        out += Cea608Char(second);
    }
    return Trim(out);
}

size_t SubtitleAnalyzer::CountVisibleChars(const std::string& text) {
    size_t count = 0;
    for (unsigned char c : text) {
        if (c >= 0x80 && c < 0xC0)
            continue; // UTF-8 续字节
        if (std::isspace(c))
            continue;
        ++count;
    }
    return count;
}

bool SubtitleAnalyzer::ParsePacketPayload(int codec_id, const uint8_t* data, size_t size, double pts_seconds,
                                          double duration_seconds, ParsedSubtitleCue& out) {
    out = ParsedSubtitleCue{};
    if (data == nullptr || size == 0)
        return false;

    const model::SubtitleFormat format = FormatFromCodecId(codec_id);

    std::string payload;
    if (format == model::SubtitleFormat::MovText && size >= 2) {
        // tx3g 样本: uint16 文本长度 + UTF-8 文本（后面可能跟样式 box）
        const size_t declared = (static_cast<size_t>(data[0]) << 8) | static_cast<size_t>(data[1]);
        const size_t available = size - 2;
        const size_t length = std::min(declared, available);
        payload.assign(reinterpret_cast<const char*>(data) + 2, length);
    } else {
        payload.assign(reinterpret_cast<const char*>(data), size);
    }
    // UTF-8 BOM
    if (payload.size() >= 3 && static_cast<unsigned char>(payload[0]) == 0xEF &&
        static_cast<unsigned char>(payload[1]) == 0xBB && static_cast<unsigned char>(payload[2]) == 0xBF) {
        payload.erase(0, 3);
    }

    bool parsed = false;
    if (format == model::SubtitleFormat::Ass || format == model::SubtitleFormat::Ssa) {
        if (StartsWithIgnoreCase(payload, "dialogue")) {
            parsed = ParseAssDialogueLine(payload, out);
        }
    } else if (format == model::SubtitleFormat::Cea608) {
        const std::string text = DecodeCea608Field(data, size);
        if (!text.empty()) {
            out.text = text;
            out.raw_text = text;
            out.valid = true;
            parsed = true;
        }
    } else if (format == model::SubtitleFormat::Srt || format == model::SubtitleFormat::WebVtt ||
               format == model::SubtitleFormat::MovText || format == model::SubtitleFormat::OtherText) {
        std::vector<ParsedSubtitleCue> cues;
        const bool ok =
            (format == model::SubtitleFormat::WebVtt) ? ParseWebVttText(payload, cues) : ParseSrtText(payload, cues);
        if (ok && !cues.empty()) {
            out = cues.front();
            parsed = true;
        }
    }

    if (!parsed) {
        // 退化路径：整包就是文本（Matroska 里常见），时间靠 PTS
        out.raw_text = Trim(payload);
        out.text = FlattenText(StripAngleTags(StripAssOverrides(out.raw_text)));
        out.valid = true;
    }

    if (out.start_seconds < 0.0)
        out.start_seconds = (pts_seconds >= 0.0) ? pts_seconds : 0.0;
    if (out.end_seconds < out.start_seconds && duration_seconds > 0.0) {
        out.end_seconds = out.start_seconds + duration_seconds;
    }
    if (out.text.empty() && !out.raw_text.empty()) {
        out.text = FlattenText(StripAngleTags(StripAssOverrides(out.raw_text)));
    }
    return true;
}

void SubtitleAnalyzer::ValidateCues(std::vector<model::SubtitleCue>& cues, std::vector<model::SubtitleIssue>& issues,
                                    const SubtitleOptions& options, double media_duration_seconds,
                                    bool skip_garbled_check) {
    auto add_issue = [&issues](model::SubtitleIssueType type, model::IssueSeverity severity, int stream_index,
                               int cue_index, double start, double end, const std::string& detail) {
        model::SubtitleIssue issue;
        issue.type = type;
        issue.severity = severity;
        issue.stream_index = stream_index;
        issue.cue_index = cue_index;
        issue.start_seconds = start;
        issue.end_seconds = end;
        issue.detail = detail;
        issues.push_back(std::move(issue));
    };

    double prev_start = -1.0;
    double prev_end = -1.0;
    std::string prev_text;
    bool prev_empty = true;
    int stream_index = -1;

    for (model::SubtitleCue& cue : cues) {
        stream_index = cue.stream_index;
        char buf[256] = {0};
        const double duration = cue.end_seconds - cue.start_seconds;
        bool flagged = false;

        if (options.check_empty && cue.empty) {
            std::snprintf(buf, sizeof(buf), "第 %d 条字幕没有可见文本", cue.index + 1);
            add_issue(model::SubtitleIssueType::EmptyText, model::IssueSeverity::Warning, stream_index, cue.index,
                      cue.start_seconds, cue.end_seconds, buf);
            flagged = true;
        }

        if (options.check_duration && cue.end_seconds > 0.0) {
            if (duration <= 0.0) {
                std::snprintf(buf, sizeof(buf), "第 %d 条结束时间 %.3fs 不晚于开始时间 %.3fs", cue.index + 1,
                              cue.end_seconds, cue.start_seconds);
                add_issue(model::SubtitleIssueType::InvalidDuration, model::IssueSeverity::Error, stream_index,
                          cue.index, cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            } else if (duration < options.min_cue_duration_seconds) {
                std::snprintf(buf, sizeof(buf), "第 %d 条停留 %.3fs，短于下限 %.3fs", cue.index + 1, duration,
                              options.min_cue_duration_seconds);
                add_issue(model::SubtitleIssueType::TooShort, model::IssueSeverity::Warning, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            } else if (duration > options.max_cue_duration_seconds) {
                std::snprintf(buf, sizeof(buf), "第 %d 条停留 %.3fs，长于上限 %.3fs", cue.index + 1, duration,
                              options.max_cue_duration_seconds);
                add_issue(model::SubtitleIssueType::TooLong, model::IssueSeverity::Warning, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            }
        }

        if (prev_start >= 0.0) {
            if (options.check_order && cue.start_seconds < prev_start - 1e-6) {
                std::snprintf(buf, sizeof(buf), "第 %d 条起点 %.3fs 早于第 %d 条起点 %.3fs", cue.index + 1,
                              cue.start_seconds, cue.index, prev_start);
                add_issue(model::SubtitleIssueType::NonMonotonic, model::IssueSeverity::Error, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            } else if (options.check_overlap && cue.start_seconds < prev_end - options.overlap_tolerance_seconds) {
                // ASS/SSA 的 Dialogue 本来就允许分层：正片字幕 + 屏幕字/特效字可以
                // 同时上屏，两条**不同文本**的事件时间重叠是合法排版，不是时间轴错误。
                // 只有文本完全相同才说明是重复事件（同一句话被下了两次）。
                // 真正的时序错误仍由 NonMonotonic / InvalidDuration / OutOfRange 兜底。
                const bool layered_ass =
                    (cue.format == model::SubtitleFormat::Ass || cue.format == model::SubtitleFormat::Ssa) &&
                    !prev_text.empty() && cue.text != prev_text;
                if (!layered_ass) {
                    std::snprintf(buf, sizeof(buf), "第 %d 条起点 %.3fs 早于上一条终点 %.3fs（重叠 %.3fs）",
                                  cue.index + 1, cue.start_seconds, prev_end, prev_end - cue.start_seconds);
                    add_issue(model::SubtitleIssueType::Overlap, model::IssueSeverity::Warning, stream_index, cue.index,
                              cue.start_seconds, cue.end_seconds, buf);
                    flagged = true;
                }
            } else if (options.check_cue_gap && cue.start_seconds > prev_end + 1e-6 && !prev_empty && !cue.empty) {
                // 首尾相接（间隔 0，roll-up 的标准形态）不算：只有"确实空了但空得很短"
                // 才是闪烁。上一条如果是空 cue，间隔没有观感意义。
                const double gap = cue.start_seconds - prev_end;
                if (gap > 0.0 && gap < options.min_cue_gap_seconds) {
                    std::snprintf(buf, sizeof(buf), "第 %d 条与上一条间隔 %.3fs，短于建议下限 %.3fs，连续播放会闪烁",
                                  cue.index + 1, gap, options.min_cue_gap_seconds);
                    add_issue(model::SubtitleIssueType::CueGap, model::IssueSeverity::Info, stream_index, cue.index,
                              cue.start_seconds, cue.end_seconds, buf);
                    flagged = true;
                }
            }
        }

        if (options.check_reading_speed && duration > 0.2 && !cue.empty) {
            // 同样的"字符/秒"，一个汉字的信息量远大于一个拉丁字母。语言 tag 或
            // 文本脚本判定为中日韩时用单独的阈值，否则用通用阈值。
            const bool cjk_text =
                options.language_aware_reading_speed && (IsCjkLanguage(cue.language) || TextLooksLikeCjk(cue.text));
            const double cps_limit = (cjk_text && options.max_chars_per_second_cjk > 0.0)
                                         ? options.max_chars_per_second_cjk
                                         : options.max_chars_per_second;
            const double cps = static_cast<double>(cue.char_count) / duration;
            if (cps > cps_limit) {
                std::snprintf(buf, sizeof(buf), "第 %d 条阅读速度 %.1f 字符/秒，超过%s上限 %.1f", cue.index + 1, cps,
                              cjk_text ? "中文" : "", cps_limit);
                add_issue(model::SubtitleIssueType::TooFast, model::IssueSeverity::Info, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            }
        }

        if (media_duration_seconds > 0.0 && cue.start_seconds > media_duration_seconds + 0.5) {
            std::snprintf(buf, sizeof(buf), "第 %d 条起点 %.3fs 超出媒体时长 %.3fs", cue.index + 1, cue.start_seconds,
                          media_duration_seconds);
            add_issue(model::SubtitleIssueType::OutOfRange, model::IssueSeverity::Warning, stream_index, cue.index,
                      cue.start_seconds, cue.end_seconds, buf);
            flagged = true;
        }

        // 文本质量只做有客观证据的检查：乱码码点、相邻重复、单行超长。
        // 风格类问题（全半角混排、标点缺失）一律不报 —— 正常中英混排会被大面积误伤。
        if (options.check_text_quality && !cue.empty) {
            std::string garbled_reason;
            if (!skip_garbled_check && FindGarbledReason(cue.text, garbled_reason)) {
                std::snprintf(buf, sizeof(buf), "第 %d 条文本疑似乱码：%s", cue.index + 1, garbled_reason.c_str());
                add_issue(model::SubtitleIssueType::GarbledText, model::IssueSeverity::Warning, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            }
            if (!prev_text.empty() && cue.text == prev_text) {
                std::snprintf(buf, sizeof(buf), "第 %d 条与上一条文本完全相同，疑似重复上屏", cue.index + 1);
                add_issue(model::SubtitleIssueType::DuplicateCue, model::IssueSeverity::Info, stream_index, cue.index,
                          cue.start_seconds, cue.end_seconds, buf);
                flagged = true;
            }
            if (options.max_line_chars > 0) {
                for (const std::string& line : SplitLines(cue.raw_text)) {
                    const std::string visible = FlattenText(StripAngleTags(StripAssOverrides(line)));
                    const size_t chars = CountVisibleChars(visible);
                    if (chars > options.max_line_chars) {
                        std::snprintf(buf, sizeof(buf), "第 %d 条有 %zu 字符的单行，超过建议上限 %u", cue.index + 1,
                                      chars, options.max_line_chars);
                        add_issue(model::SubtitleIssueType::LineTooLong, model::IssueSeverity::Info, stream_index,
                                  cue.index, cue.start_seconds, cue.end_seconds, buf);
                        flagged = true;
                        break;
                    }
                }
            }
        }

        if (flagged)
            cue.has_issue = true;
        prev_start = cue.start_seconds;
        prev_text = cue.text;
        prev_empty = cue.empty;
        // prev_end 必须单调不减：字幕时间轴只会往前走。畸形样本（end 早于 start）会把
        // 它拉回起点，之后的重叠率、停留时长、丢帧判定全都跟着倒退 —— 一条坏数据会
        // 放大成一片误报，所以这里只取"不比历史更靠前"的那个值。
        const double cue_end = std::max(cue.end_seconds, cue.start_seconds);
        prev_end = std::max(prev_end, cue_end);
    }
}

} // namespace videoeye
