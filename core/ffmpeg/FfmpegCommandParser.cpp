#include "core/ffmpeg/FfmpegCommandParser.h"

#include <QFileInfo>

#include "core/ffmpeg/FfmpegCommandCatalog.h"
#include "core/ffmpeg/FfmpegRunOutputs.h"

namespace videoeye {
namespace ffmpeg {
namespace {

// shell 操作符。只在**引号外**检测 —— "-vf drawtext=text='a|b'" 里的竖线是参数内容。
bool IsShellOperatorChar(QChar c) {
    return c == QLatin1Char('|') || c == QLatin1Char(';') || c == QLatin1Char('>') || c == QLatin1Char('<') ||
           c == QLatin1Char('&') || c == QLatin1Char('`') || c == QLatin1Char('$');
}

QString ShellOperatorName(QChar c) {
    switch (c.toLatin1()) {
    case '|':
        return QStringLiteral("管道 |");
    case ';':
        return QStringLiteral("命令分隔 ;");
    case '>':
        return QStringLiteral("输出重定向 >");
    case '<':
        return QStringLiteral("输入重定向 <");
    case '&':
        return QStringLiteral("后台/串联 &");
    case '`':
        return QStringLiteral("命令替换 `");
    case '$':
        return QStringLiteral("变量/命令替换 $");
    default:
        return QString(c);
    }
}

// 单独的 "-" 是"标准输入/输出"的约定写法，它不是选项。
bool IsOptionToken(const QString& token) {
    return token.startsWith(QLatin1Char('-')) && token != QLatin1String("-");
}

// 往进程通道（而不是文件）写的输出目标。注意 pipe:2 写的是 stderr，
// 一样会把二进制灌进本页的日志区。
bool IsPipeOutputTarget(const QString& target) {
    return target == QLatin1String("-") || target.startsWith(QLatin1String("pipe:"), Qt::CaseInsensitive);
}

// 只产出文本的 muxer。它们即使写到管道上也只是几行文本，不会灌满日志框。
bool WritesTextOnly(const QString& format) {
    if (format.isEmpty()) {
        return false;
    }
    static const QStringList kTextOnly = {
        QStringLiteral("null"),     QStringLiteral("md5"),        QStringLiteral("framemd5"),
        QStringLiteral("framecrc"), QStringLiteral("ffmetadata"),
    };
    return kTextOnly.contains(format, Qt::CaseInsensitive);
}

// 从 from 往后遇到的第一个"有结构意义的东西"是什么。
//
// 判断 -f 归输入还是输出，不能看"之前出现过几个输出" —— 合法命令完全可以在
// 已有输出之后再加一个输入:
//     ffmpeg -i a.mp4 out1.mp4 -f lavfi -i testsrc out2.mp4
// 这里的 -f lavfi 依然是输入格式。要看的是: 它后面先遇到 -i，还是先遇到一个
// 输出目标（裸 token）。走到末尾都没有 → None。
enum class NextSignificant { None, Input, Output };

NextSignificant FindNextSignificant(const QStringList& arguments, int from) {
    int i = from;
    while (i < arguments.size()) {
        const QString token = arguments.at(i);
        if (token == QLatin1String("-i")) {
            return NextSignificant::Input;
        }
        if (!IsOptionToken(token)) {
            return NextSignificant::Output; // 裸 token = 输出目标
        }
        const FfmpegCatalogEntry* entry = FfmpegCommandCatalog::Find(token);
        const bool takes_value = (entry != nullptr && entry->takes_value) ||
                                 (entry == nullptr && i + 1 < arguments.size() && !IsOptionToken(arguments.at(i + 1)));
        i += takes_value ? 2 : 1;
    }
    return NextSignificant::None;
}

// 未收录选项后面那个裸 token 的归属判定。
//
// 字典里查不到的选项无从知道带不带值，它后面紧跟的裸 token 就有两种解释:
//     -bsf:v h264_mp4toannexb out.ts   → 前者是值，out.ts 才是输出
//     -i in.mp4 -foo out.mp4           → out.mp4 就是输出（-foo 是不带值的开关）
// 判据是"这个裸 token 后面还有没有别的裸 token": 一条命令里连续两个裸 token
// 全都属于选项值的情况不存在，而输出本来就可以有多个。有 → 前者只能是值。
// 没有（它是最后一个）→ 保持 Uncertain，不替用户下结论。
bool HasUnclaimedBareTokenAfter(const QStringList& arguments, int from) {
    int i = from;
    while (i < arguments.size()) {
        const QString token = arguments.at(i);
        if (token == QLatin1String("-i")) {
            i += 2; // 跳过 -i 与它的输入目标
            continue;
        }
        if (!IsOptionToken(token)) {
            return true;
        }
        const FfmpegCatalogEntry* entry = FfmpegCommandCatalog::Find(token);
        bool takes_value = false;
        if (entry != nullptr) {
            const bool starts_with_dash =
                (i + 1 < arguments.size()) && arguments.at(i + 1).startsWith(QLatin1Char('-'));
            takes_value = entry->takes_value && (i + 1 < arguments.size()) &&
                          (!starts_with_dash || entry->value_may_start_with_dash);
        }
        i += takes_value ? 2 : 1;
    }
    return false;
}

// `-t` 的值：纯秒数（10 / 1.5）或 HH:MM:SS(.ms)。转成毫秒。
bool ParseDurationTokenMs(const QString& text, qint64* out_ms) {
    bool ok = false;
    const double seconds = text.toDouble(&ok);
    if (ok) {
        if (seconds < 0.0) {
            return false;
        }
        *out_ms = static_cast<qint64>(seconds * 1000.0 + 0.5);
        return true;
    }

    const QStringList parts = text.split(QLatin1Char(':'));
    if (parts.size() < 2 || parts.size() > 3) {
        return false;
    }
    double total_seconds = 0.0;
    for (const QString& part : parts) {
        bool part_ok = false;
        const double value = part.toDouble(&part_ok);
        if (!part_ok || value < 0.0) {
            return false;
        }
        total_seconds = total_seconds * 60.0 + value;
    }
    *out_ms = static_cast<qint64>(total_seconds * 1000.0 + 0.5);
    return true;
}

// 只产出文本的信息查询命令。它们天生没有输入也没有输出。
struct InfoOption {
    const char* name;
    const char* description;
};

const InfoOption kInfoOptions[] = {
    {"-version", "打印 ffmpeg 的版本、编译配置与所链接的库版本"},
    {"-buildconf", "打印这份 ffmpeg 的编译配置（--enable-* 开关）"},
    {"-formats", "列出所有封装格式（D = 能读，E = 能写）"},
    {"-demuxers", "列出能读的封装格式（demuxer）"},
    {"-muxers", "列出能写的封装格式（muxer）"},
    {"-encoders", "列出可用的编码器"},
    {"-decoders", "列出可用的解码器"},
    {"-filters", "列出可用的滤镜"},
    {"-pix_fmts", "列出可用的像素格式"},
    {"-layouts", "列出可用的音频声道布局"},
    {"-sample_fmts", "列出可用的音频采样格式"},
    {"-protocols", "列出可用的协议（file / http / rtmp …）"},
    {"-devices", "列出可用的采集/输出设备"},
    {"-hwaccels", "列出可用的硬件加速方式"},
    {"-bsfs", "列出可用的比特流滤镜（bitstream filter）"},
    {"-codecs", "列出所有编解码器"},
    {"-h", "打印帮助；-h long / -h full 可以看到更完整的选项列表"},
    {"-help", "打印帮助；-h long / -h full 可以看到更完整的选项列表"},
};

} // namespace

bool HasSequencePattern(const QString& path) {
    // ffmpeg 的 image2 语法：%d / %3d / %03d。这里只看有没有，不解析宽度。
    for (int i = 0; i + 1 < path.size(); ++i) {
        if (path.at(i) != QLatin1Char('%')) {
            continue;
        }
        int j = i + 1;
        while (j < path.size() && path.at(j).isDigit()) {
            ++j;
        }
        if (j < path.size() && path.at(j) == QLatin1Char('d')) {
            return true;
        }
    }
    return false;
}

QString ExpandSequencePattern(const QString& path, int index) {
    if (index < 0 || !HasSequencePattern(path)) {
        return path;
    }

    QString out;
    out.reserve(path.size() + 4);
    for (int i = 0; i < path.size(); ++i) {
        const QChar ch = path.at(i);
        if (ch != QLatin1Char('%')) {
            out.append(ch);
            continue;
        }
        int j = i + 1;
        while (j < path.size() && path.at(j).isDigit()) {
            ++j;
        }
        if (j >= path.size() || path.at(j) != QLatin1Char('d')) {
            out.append(ch); // 不是序号模式（例如 %s），原样留着
            continue;
        }

        const QString digits = path.mid(i + 1, j - i - 1);
        QString number = QString::number(index);
        if (!digits.isEmpty()) {
            // %03d 的宽度 = 数字部分的数值（"03" → 3），不足左补 0
            const int width = digits.toInt();
            while (number.size() < width) {
                number.prepend(QLatin1Char('0'));
            }
        }
        out.append(number);
        i = j; // 跳过模式本身（循环末尾还会 ++i，正好落到 'd' 之后）
    }
    return out;
}

bool LooksLikeFfmpegProgram(const QString& token) {
    return ClassifyProgramToken(token) == FfmpegToolKind::Ffmpeg;
}

bool IsExplicitProgramPath(const QString& token) {
    if (token.isEmpty()) {
        return false;
    }
    if (token.contains(QLatin1Char('/')) || token.contains(QLatin1Char('\\'))) {
        return true;
    }
    return token.startsWith(QLatin1String("./")) || token.startsWith(QLatin1String("../")) ||
           token.startsWith(QLatin1String(".\\")) || token.startsWith(QLatin1String("..\\"));
}

bool IsInformationCommand(const QStringList& arguments) {
    for (const QString& token : arguments) {
        if (!IsOptionToken(token)) {
            continue;
        }
        for (const InfoOption& info : kInfoOptions) {
            if (token.compare(QLatin1String(info.name), Qt::CaseInsensitive) == 0) {
                return true;
            }
        }
    }
    return false;
}

QString InformationOptionDescription(const QString& option) {
    for (const InfoOption& info : kInfoOptions) {
        if (option.compare(QLatin1String(info.name), Qt::CaseInsensitive) == 0) {
            return QString::fromUtf8(info.description);
        }
    }
    return QString();
}

qint64 ExpectedOutputDurationMs(const QStringList& arguments) {
    qint64 result = -1;
    for (int i = 0; i + 1 < arguments.size(); ++i) {
        if (arguments.at(i) != QLatin1String("-t")) {
            continue;
        }
        const QString& value = arguments.at(i + 1);
        if (value.startsWith(QLatin1Char('-'))) {
            continue;
        }
        qint64 ms = -1;
        if (!ParseDurationTokenMs(value, &ms) || ms <= 0) {
            continue;
        }
        // 多个 -t（输入侧 + 输出侧）同时存在时，实际输出取更短的那个。
        if (result < 0 || ms < result) {
            result = ms;
        }
    }
    return result;
}

ParsedCommand ParseCommandLine(const QString& text) {
    ParsedCommand result;

    QStringList tokens;
    QString current;
    bool in_quote = false;
    QChar quote_char;
    bool has_content = false; // 是否出现过非空字符（用于区分 "" 这种空引号参数）

    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);

        if (in_quote) {
            if (c == quote_char) {
                in_quote = false;
            } else {
                current.append(c);
            }
            continue;
        }

        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            in_quote = true;
            quote_char = c;
            has_content = true;
            continue;
        }

        if (IsShellOperatorChar(c)) {
            result.status = CommandParseStatus::ShellOperator;
            result.message = QStringLiteral("检测到 shell 操作符「%1」。\n"
                                            "命令工作台只执行单独一条 ffmpeg 命令，"
                                            "不支持管道、串联与重定向 —— 请把结果先输出到文件。")
                                 .arg(ShellOperatorName(c));
            return result;
        }

        if (c.isSpace()) {
            if (has_content) {
                tokens.append(current);
                current.clear();
                has_content = false;
            }
            continue;
        }

        current.append(c);
        has_content = true;
    }

    if (in_quote) {
        result.status = CommandParseStatus::UnterminatedQuote;
        result.message = QStringLiteral("引号没有闭合（缺少一个 %1）。\n"
                                        "含空格或中文的路径请用成对引号包起来。")
                             .arg(quote_char);
        return result;
    }
    if (has_content) {
        tokens.append(current);
    }

    if (tokens.isEmpty()) {
        result.status = CommandParseStatus::Empty;
        result.message = QStringLiteral("命令为空。");
        return result;
    }

    // 程序名: 是三个 FFmpeg 工具之一 → 丢掉并记下是哪个（实际执行的是设置里对应的那个程序）;
    // 以 '-' 开头 → 用户省略了程序名，由调用方决定落到哪个工具上。
    int arg_start = 0;
    const QString& first = tokens.front();
    const FfmpegToolKind kind = ClassifyProgramToken(first);
    if (kind != FfmpegToolKind::Unknown) {
        result.program_token = first;
        result.program_is_path = IsExplicitProgramPath(first);
        result.tool_kind = kind;
        arg_start = 1;
    } else if (first.startsWith(QLatin1Char('-'))) {
        arg_start = 0;
    } else {
        result.status = CommandParseStatus::UnsupportedProgram;
        result.message = QStringLiteral("第一个参数是「%1」，不是 ffmpeg / ffprobe / ffplay。\n"
                                        "命令工作台只执行这三个程序（可写程序名、带 .exe 的文件名，"
                                        "或它们的完整路径；也可以直接省略程序名，从选项开始写）。")
                             .arg(first);
        return result;
    }

    result.arguments = tokens.mid(arg_start);
    result.status = CommandParseStatus::Ok;
    return result;
}

FfmpegCommandStructure AnalyzeCommandStructure(const QStringList& arguments) {
    FfmpegCommandStructure out;
    const int n = arguments.size();
    out.args.resize(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        out.args[static_cast<size_t>(i)].index = i;
    }

    int inputs_seen = 0;
    int outputs_seen = 0;
    QString pending_output_format; // 尚未落地的那个输出组当前的 -f 值
    int pending_input_start = 0;   // 尚未落地的输入组 -start_number（demuxer 默认 0）
    bool has_pending_input_start = false;
    int pending_output_start = 1; // 尚未落地的输出组 -start_number（muxer 默认 1）
    bool has_pending_output_start = false;

    for (int i = 0; i < n; ++i) {
        const QString token = arguments.at(i);
        FfmpegArgPlacement& place = out.args[static_cast<size_t>(i)];
        place.output_side = (inputs_seen > 0);

        if (token == QLatin1String("-i")) {
            place.role = FfmpegArgRole::Option;
            if (i + 1 >= n) {
                out.complete = false; // -i 少了文件名
                continue;
            }
            place.value_index = i + 1;
            out.args[static_cast<size_t>(i + 1)].role = FfmpegArgRole::InputUrl;
            // 输入侧的 -start_number 只作用于它后面的这一个输入（ffmpeg 输入选项不跨组残留）。
            // image2 demuxer 的默认起始序号是 0（与输出 muxer 的 1 不同）。
            out.args[static_cast<size_t>(i + 1)].sequence_start = has_pending_input_start ? pending_input_start : 0;
            has_pending_input_start = false;
            ++inputs_seen;
            ++i;
            continue;
        }

        if (IsOptionToken(token)) {
            place.role = FfmpegArgRole::Option;
            const FfmpegCatalogEntry* entry = FfmpegCommandCatalog::Find(token);

            if (entry != nullptr && entry->takes_value) {
                // 值 '-' 开头的不吞（-ss -10 这种负数值极罕见，吞了输出文件更亏）。
                // 例外: -map / -map_metadata 的负号值是正式语法（-map -0:d），见词条上的
                // value_may_start_with_dash。
                const bool starts_with_dash = (i + 1 < n) && arguments.at(i + 1).startsWith(QLatin1Char('-'));
                const bool has_value = (i + 1 < n) && (!starts_with_dash || entry->value_may_start_with_dash);
                if (!has_value) {
                    continue;
                }
                place.value_index = i + 1;
                FfmpegArgPlacement& value = out.args[static_cast<size_t>(i + 1)];
                value.role = FfmpegArgRole::OptionValue;
                value.output_side = place.output_side;
                if (token == QLatin1String("-f")) {
                    // 方向由"它后面先遇到什么"决定，而不是"之前出过几个输出":
                    // 后面紧接着一个 -i → 它是输入格式（哪怕前面已经有输出了）；
                    // 后面先撞上输出目标 → 它是那个输出的格式。
                    place.applies_to_input = (FindNextSignificant(arguments, i + 2) == NextSignificant::Input);
                    if (!place.applies_to_input) {
                        pending_output_format = arguments.at(i + 1);
                    }
                } else if (token == QLatin1String("-start_number")) {
                    // 与 -f 同一套归属判据：后面先遇到 -i 就是输入序列的起始序号，
                    // 否则归给下一个输出序列。输入侧/输出侧各自独立，互不覆盖。
                    bool ok = false;
                    const int parsed = arguments.at(i + 1).toInt(&ok);
                    if (ok && parsed >= 0) {
                        if (FindNextSignificant(arguments, i + 2) == NextSignificant::Input) {
                            pending_input_start = parsed;
                            has_pending_input_start = true;
                        } else {
                            pending_output_start = parsed;
                            has_pending_output_start = true;
                        }
                    }
                }
                ++i;
                continue;
            }

            if (entry == nullptr && i + 1 < n && !IsOptionToken(arguments.at(i + 1))) {
                // 字典里没有这个选项 → 不知道它带不带值。见 HasUnclaimedBareTokenAfter
                // 的注释: 后面还有裸 token 时，紧跟的这个只能是它的值。
                FfmpegArgPlacement& next = out.args[static_cast<size_t>(i + 1)];
                next.output_side = place.output_side;
                if (HasUnclaimedBareTokenAfter(arguments, i + 2)) {
                    next.role = FfmpegArgRole::OptionValue;
                    place.value_index = i + 1;
                } else {
                    next.role = FfmpegArgRole::Uncertain;
                    out.complete = false;
                }
                ++i;
            }
            continue;
        }

        // 裸 token（含单独的 "-"）
        if (inputs_seen == 0) {
            // 任何 -i 之前就出现的裸参数不合 ffmpeg 语法，多半是漏写了 -i
            place.role = FfmpegArgRole::Uncertain;
            out.complete = false;
            continue;
        }
        place.role = FfmpegArgRole::OutputUrl;
        place.output_index = outputs_seen++;
        place.output_format = pending_output_format;
        place.sequence_start = has_pending_output_start ? pending_output_start : 1;
        pending_output_format.clear();
        has_pending_output_start = false;
    }

    out.input_count = inputs_seen;
    out.output_count = outputs_seen;
    out.has_input = (inputs_seen > 0);
    return out;
}

QString DetectStdoutMediaOutput(const QStringList& arguments) {
    const FfmpegCommandStructure structure = AnalyzeCommandStructure(arguments);
    for (const FfmpegArgPlacement& place : structure.args) {
        // 输出组里的明晰目标 + 归属不明但落在输出侧的候选，都要看一眼 ——
        // 后者宁可多问一次，也不能让二进制灌进日志框。
        const bool candidate =
            place.role == FfmpegArgRole::OutputUrl || (place.role == FfmpegArgRole::Uncertain && place.output_side);
        if (!candidate) {
            continue;
        }
        const QString& target = arguments.at(place.index);
        if (!IsPipeOutputTarget(target)) {
            continue;
        }
        // -f null / md5 ... 这类"只解码/只算摘要"的写法写到管道上也是文本
        if (WritesTextOnly(place.output_format)) {
            continue;
        }
        return target;
    }
    return QString();
}

std::vector<OutputTargetConflict> ExistingOutputTargets(const QStringList& arguments) {
    std::vector<OutputTargetConflict> existing;
    const FfmpegCommandStructure structure = AnalyzeCommandStructure(arguments);
    if (!structure.complete) {
        return existing; // 结构不明 → 不拿猜出来的路径去问"要覆盖吗"
    }
    for (const FfmpegArgPlacement& place : structure.args) {
        if (place.role != FfmpegArgRole::OutputUrl) {
            continue;
        }
        const QString& target = arguments.at(place.index);
        if (IsPipeOutputTarget(target)) {
            continue; // 管道/stdout 没有磁盘文件可撞名
        }
        if (HasSequencePattern(target)) {
            // 序列模板本身不是文件，必须按序号展开后去看磁盘上有没有帧。
            if (HasSequenceFrameOnDisk(target, place.sequence_start)) {
                existing.push_back({place.index, target, true, place.sequence_start});
            }
            continue;
        }
        const QFileInfo info(target);
        if (info.exists() && info.isFile()) {
            existing.push_back({place.index, target, false, place.sequence_start});
        }
    }
    return existing;
}

} // namespace ffmpeg
} // namespace videoeye
