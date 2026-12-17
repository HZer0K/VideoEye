// 字幕分析主流程：流登记、逐包分派、收尾校验。
//
// 这个 TU 只留"调度"：纯文本解析在 SubtitleAnalyzerText.cpp，内嵌 CC 提取在
// SubtitleAnalyzerCaption.cpp，图形字幕段头解析在 SubtitleAnalyzerGraphic.cpp。
// 拆分的动机是原文件 2266 行 / 99KB —— 改一条 SRT 规则也要重编整份 Finish。

#include "core/analysis/diagnostics/SubtitleAnalyzer.h"

#include "core/analysis/diagnostics/SubtitleAnalyzerInternal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/rational.h>
}

namespace videoeye {

namespace {

using diagnostics::detail::FlattenText;
using diagnostics::detail::IsNativelyParsedFormat;
using diagnostics::detail::IsUnspecifiedLanguage;
using diagnostics::detail::NalLengthPrefixBytes;
using diagnostics::detail::StripAngleTags;

constexpr uint32_t kTagCea608 = MKTAG('c', '6', '0', '8');
constexpr uint32_t kTagCea708 = MKTAG('c', '7', '0', '8');

// AVSubtitle 里的 ASS 行形如 "0,0,Default,,0,0,0,,正文"（ReadOrder/Layer/Style/Name/
// MarginL/MarginR/MarginV/Effect/Text），没有起止时间 —— 时间在 AVSubtitle 的
// start_display_time / end_display_time（相对包 PTS 的毫秒）。
std::string AssRectText(const AVSubtitleRect& rect) {
    if (rect.type == SUBTITLE_TEXT && rect.text != nullptr)
        return rect.text;
    if (rect.type != SUBTITLE_ASS || rect.ass == nullptr)
        return std::string();
    const std::string line = rect.ass;
    size_t start = 0;
    for (int i = 0; i < 8; ++i) {
        const size_t comma = line.find(',', start);
        if (comma == std::string::npos)
            return std::string();
        start = comma + 1;
    }
    return line.substr(start);
}

} // namespace

void SubtitleAnalyzer::Reset(const SubtitleOptions& options) {
    options_ = options;
    result_ = model::SubtitleAnalysisResult{};
    caption_slots_.clear();
    ReleaseTextDecoders();
    whole_file_streams_.clear();
    unsupported_streams_.clear();
    video_slots_.clear();
    timeline_probes_.clear();
    non_utf8_streams_.clear();
    graphic_slots_.clear();
    video_width_ = 0;
    video_height_ = 0;
}

SubtitleAnalyzer::~SubtitleAnalyzer() {
    ReleaseTextDecoders();
}

void SubtitleAnalyzer::SetSourcePath(std::string path) {
    source_path_ = std::move(path);
}

SubtitleAnalyzer::CaptionSlot* SubtitleAnalyzer::FindOrCreateCaptionSlot(int stream_index) {
    for (CaptionSlot& slot : caption_slots_) {
        if (slot.stream_index == stream_index)
            return &slot;
    }
    CaptionSlot slot;
    slot.stream_index = stream_index;
    slot.decoder.Reset();
    caption_slots_.push_back(std::move(slot));
    return &caption_slots_.back();
}

void SubtitleAnalyzer::RegisterStreams(const AVFormatContext* fmt) {
    if (fmt == nullptr)
        return;
    result_.streams.clear();

    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if (st == nullptr || st->codecpar == nullptr)
            continue;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            // 附件图片（封面）不是真实视频轨，里面的用户数据没有意义
            if ((st->disposition & AV_DISPOSITION_ATTACHED_PIC) == 0) {
                EmbeddedVideoSlot slot;
                slot.stream_index = static_cast<int>(i);
                slot.codec_id = static_cast<int>(st->codecpar->codec_id);
                slot.nal_prefix_bytes = NalLengthPrefixBytes(st->codecpar);
                video_slots_.push_back(slot);
                // DVB 图形字幕段头里没有画幅，越界检查只能拿视频尺寸当参照
                if (st->codecpar->width > video_width_)
                    video_width_ = st->codecpar->width;
                if (st->codecpar->height > video_height_)
                    video_height_ = st->codecpar->height;
            }
            continue;
        }
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            continue;

        model::SubtitleStreamInfo info;
        info.stream_index = static_cast<int>(i);
        info.format = FormatFromCodecId(static_cast<int>(st->codecpar->codec_id));
        // CEA-708 没有独立 codec id，靠 MP4 的 'c708' tag 认
        if (st->codecpar->codec_tag == kTagCea708) {
            info.format = model::SubtitleFormat::Cea708;
        } else if (st->codecpar->codec_tag == kTagCea608) {
            info.format = model::SubtitleFormat::Cea608;
        }
        info.kind = KindFromFormat(info.format);

        const char* codec_name = avcodec_get_name(st->codecpar->codec_id);
        info.codec_name = codec_name ? codec_name : "";
        char tag_buf[8] = {0};
        const uint32_t tag = st->codecpar->codec_tag;
        if (tag != 0) {
            tag_buf[0] = static_cast<char>((tag >> 24) & 0xFF);
            tag_buf[1] = static_cast<char>((tag >> 16) & 0xFF);
            tag_buf[2] = static_cast<char>((tag >> 8) & 0xFF);
            tag_buf[3] = static_cast<char>(tag & 0xFF);
            bool printable = true;
            for (int k = 0; k < 4; ++k) {
                const unsigned char c = static_cast<unsigned char>(tag_buf[k]);
                if (c < 0x20 || c > 0x7E)
                    printable = false;
            }
            if (printable)
                info.codec_tag = std::string(tag_buf, 4);
        }

        const AVDictionaryEntry* language = av_dict_get(st->metadata, "language", nullptr, 0);
        if (language != nullptr && language->value != nullptr)
            info.language = language->value;
        const AVDictionaryEntry* title = av_dict_get(st->metadata, "title", nullptr, 0);
        if (title != nullptr && title->value != nullptr)
            info.title = title->value;
        const AVDictionaryEntry* handler = av_dict_get(st->metadata, "handler_name", nullptr, 0);
        if (handler != nullptr && handler->value != nullptr)
            info.handler_name = handler->value;

        info.default_disposition = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
        info.forced = (st->disposition & AV_DISPOSITION_FORCED) != 0;
        info.hearing_impaired = (st->disposition & AV_DISPOSITION_HEARING_IMPAIRED) != 0;

        const double tb = (st->time_base.den > 0) ? av_q2d(st->time_base) : 0.0;
        if (st->start_time != AV_NOPTS_VALUE && tb > 0.0) {
            info.start_seconds = static_cast<double>(st->start_time) * tb;
        }
        if (st->duration != AV_NOPTS_VALUE && tb > 0.0) {
            info.duration_seconds = static_cast<double>(st->duration) * tb;
        }

        const int codec_id = static_cast<int>(st->codecpar->codec_id);
        const bool has_decoder = avcodec_find_decoder(static_cast<AVCodecID>(codec_id)) != nullptr;

        if (info.kind == model::SubtitleKind::Bitmap) {
            info.note = "图形字幕：解析段头统计窗口/对象/画幅（不做 OCR / 像素级合成分析，见 D3 边界）";
            ++result_.bitmap_stream_count;
        } else if (info.kind == model::SubtitleKind::ClosedCaption) {
            info.note = (info.format == model::SubtitleFormat::Cea708)
                            ? "CEA-708：DTVCC 按服务解码（文本与起止时间来自上屏/擦除事件）"
                            : "CEA-608：按 CC1-CC4 通道解码（pop-on/paint-on/roll-up 状态机）";
            ++result_.text_stream_count;
        } else if (info.kind == model::SubtitleKind::Text) {
            if (!IsNativelyParsedFormat(info.format) && !has_decoder) {
                // 既没有原生解析器、FFmpeg 也不认识这个 codec：不能装作解析成功，
                // 必须留下明确的"未解析"结论，否则这类流会被当成"没有问题"。
                info.note = "该字幕格式没有可用的解析器，未做文本级检查";
                unsupported_streams_.push_back(info.stream_index);
                model::SubtitleIssue issue;
                issue.type = model::SubtitleIssueType::UnsupportedFormat;
                issue.severity = model::IssueSeverity::Warning;
                issue.stream_index = info.stream_index;
                issue.cue_index = -1;
                issue.detail = "字幕流 " + std::to_string(info.stream_index) + "（" + info.codec_name +
                               "）格式不支持解析，未做文本级检查";
                result_.issues.push_back(std::move(issue));
            } else {
                ++result_.text_stream_count;
            }
        } else {
            // 认不出承载方式（ARIB 图文、未知 codec 等）：同样要显式说明，而不是静默跳过
            info.note = "无法识别的字幕流类型，未做文本级检查";
            unsupported_streams_.push_back(info.stream_index);
            model::SubtitleIssue issue;
            issue.type = model::SubtitleIssueType::UnsupportedFormat;
            issue.severity = model::IssueSeverity::Info;
            issue.stream_index = info.stream_index;
            issue.cue_index = -1;
            issue.detail = "字幕流 " + std::to_string(info.stream_index) + "（" + info.codec_name +
                           "）类型无法识别，未做文本级检查";
            result_.issues.push_back(std::move(issue));
        }

        result_.streams.push_back(std::move(info));
    }

    // 纯字幕文件（没有音视频流）必须整文件重解析：demuxer 会把空事件、畸形事件
    // 直接丢掉，只靠逐包路径永远看不到它们。
    TryParseWholeFile(fmt);
}

void SubtitleAnalyzer::OnPacket(const AVPacket* pkt, const AVStream* stream) {
    if (pkt == nullptr || stream == nullptr || stream->codecpar == nullptr)
        return;
    if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        if (options_.parse_text_cues)
            HandleVideoPacket(pkt, stream);
        return;
    }

    model::SubtitleStreamInfo* info = nullptr;
    for (model::SubtitleStreamInfo& s : result_.streams) {
        if (s.stream_index == pkt->stream_index) {
            info = &s;
            break;
        }
    }
    if (info == nullptr)
        return;

    ++info->packet_count;
    info->byte_count += static_cast<int64_t>(pkt->size);

    const double tb = (stream->time_base.den > 0) ? av_q2d(stream->time_base) : 0.0;
    const double ts = (pkt->pts != AV_NOPTS_VALUE && tb > 0.0) ? static_cast<double>(pkt->pts) * tb : -1.0;
    const double duration = (pkt->duration > 0 && tb > 0.0) ? static_cast<double>(pkt->duration) * tb : 0.0;
    if (ts >= 0.0) {
        if (info->packet_count == 1)
            info->start_seconds = ts;
        const double end = ts + ((duration > 0.0) ? duration : 0.0);
        if (end > info->duration_seconds)
            info->duration_seconds = end;
    }

    const bool is_cc = (info->kind == model::SubtitleKind::ClosedCaption);
    if (!options_.parse_text_cues)
        return;

    // 隐藏字幕不能按包解析：608 是"显存状态机"（预装载/上屏/滚动），708 是
    // "DTVCC 包 + service block"。这里只把 cc_data 喂给解码器，cue 在 Finish 时定稿 ——
    // 因为只有扫完整段才知道最后一句什么时候结束。
    if (is_cc) {
        CaptionSlot* slot = FindOrCreateCaptionSlot(info->stream_index);
        const size_t size = static_cast<size_t>(pkt->size);
        if (pkt->data == nullptr || size == 0)
            return;
        // 三元组（MPEG-2 cc_data / MP4 c708）与 2 字节对（MOV c608 样本）靠长度区分：
        // 3 的倍数按三元组解，其余按场 1 的字节对解。FFmpeg 的 eia_608 解码器同口径。
        if (size >= 3 && size % 3 == 0) {
            slot->decoder.PushTriplets(pkt->data, size, ts >= 0.0 ? ts : 0.0);
        } else {
            slot->decoder.PushPairSample(pkt->data, size, ts >= 0.0 ? ts : 0.0);
        }
        info->parsed = true;
        return;
    }
    // 图形字幕：只解段头（PGS / DVB），不碰像素；产物是流级统计与三条规则。
    if (info->kind == model::SubtitleKind::Bitmap) {
        ParseGraphicPacket(*info, pkt->data, static_cast<size_t>(pkt->size), ts);
        return;
    }
    if (info->kind != model::SubtitleKind::Text)
        return;

    // 整文件已重解析 / 明确不支持：跳过逐包解析，避免同一批 cue 入两遍，
    // 也避免把二进制载荷当成正文。
    if (std::find(whole_file_streams_.begin(), whole_file_streams_.end(), info->stream_index) !=
        whole_file_streams_.end()) {
        return;
    }
    if (std::find(unsupported_streams_.begin(), unsupported_streams_.end(), info->stream_index) !=
        unsupported_streams_.end()) {
        return;
    }

    if (IsNativelyParsedFormat(info->format)) {
        ParsedSubtitleCue parsed;
        if (!ParsePacketPayload(static_cast<int>(stream->codecpar->codec_id), pkt->data, static_cast<size_t>(pkt->size),
                                ts, duration, parsed)) {
            return;
        }
        AppendParsedCue(parsed, *info, ts);
        return;
    }

    // 非原生格式（MicroDVD / SAMI / RealText / STL / JACOsub ...）：交给 FFmpeg 字幕解码器。
    // 各 demuxer 已经把时间轴写进 PTS，解码器负责还原干净文本 —— 自己按字节猜格式
    // 既覆盖不了 STL 这类二进制容器，也容易把时间前缀算进阅读速度。
    AVCodecContext* context = EnsureTextDecoder(stream);
    if (context == nullptr)
        return;
    if (info->note.empty())
        info->note = "由 FFmpeg 字幕解码器解析（时间轴来自容器 PTS）";
    AVSubtitle subtitle{};
    int got = 0;
    const int ret = avcodec_decode_subtitle2(context, &subtitle, &got, pkt);
    if (ret >= 0 && got != 0)
        AppendDecodedSubtitle(subtitle, ts, duration, *info);
    if (got != 0)
        avsubtitle_free(&subtitle);
}

void SubtitleAnalyzer::AppendParsedCue(const ParsedSubtitleCue& parsed, model::SubtitleStreamInfo& info,
                                       double packet_ts) {
    if (info.cue_count >= static_cast<int>(options_.max_cues_per_stream)) {
        // 不能静默停止：报告与 UI 必须知道"后面还有，只是没入库"
        if (!info.truncated) {
            info.truncated = true;
            result_.cues_truncated = true;
        }
        return;
    }

    // 时间轴偏移探针：记录 cue 时间与承载包的 PTS 的偏差。取最小绝对值 ——
    // 正常文件里总有一条 cue 与包 PTS 对齐（偏差 ~0），整体平移才会让全部偏差都很大。
    if (packet_ts >= 0.0) {
        const double delta = parsed.start_seconds - packet_ts;
        TimelineProbe* probe = nullptr;
        for (TimelineProbe& candidate : timeline_probes_) {
            if (candidate.stream_index == info.stream_index) {
                probe = &candidate;
                break;
            }
        }
        if (probe == nullptr) {
            TimelineProbe created;
            created.stream_index = info.stream_index;
            timeline_probes_.push_back(created);
            probe = &timeline_probes_.back();
        }
        if (!probe->has_sample || std::fabs(delta) < probe->min_abs_delta) {
            probe->has_sample = true;
            probe->min_abs_delta = std::fabs(delta);
            probe->sample_delta = delta;
        }
    }

    model::SubtitleCue cue;
    cue.index = info.cue_count;
    cue.stream_index = info.stream_index;
    cue.cue_number = parsed.cue_number;
    cue.start_seconds = parsed.start_seconds;
    cue.end_seconds = parsed.end_seconds;
    cue.duration_seconds =
        (parsed.end_seconds > parsed.start_seconds) ? (parsed.end_seconds - parsed.start_seconds) : 0.0;
    cue.text = parsed.text;
    cue.raw_text = parsed.raw_text;
    cue.language = info.language;
    cue.format = info.format;
    cue.char_count = CountVisibleChars(cue.text);
    cue.empty = (cue.char_count == 0);

    ++info.cue_count;
    info.parsed = true;
    result_.cues.push_back(std::move(cue));
}

AVCodecContext* SubtitleAnalyzer::EnsureTextDecoder(const AVStream* stream) {
    if (stream == nullptr || stream->codecpar == nullptr)
        return nullptr;
    for (TextDecoderSlot& slot : text_decoders_) {
        if (slot.stream_index == stream->index)
            return slot.context;
    }

    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (codec == nullptr)
        return nullptr;
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr)
        return nullptr;
    context->pkt_timebase = stream->time_base;
    // STL 这类格式的帧率/字符集放在 GSI 里，由 demuxer 写进 extradata；不传下去解码会失败
    const int extra_size = stream->codecpar->extradata_size;
    if (stream->codecpar->extradata != nullptr && extra_size > 0) {
        context->extradata =
            static_cast<uint8_t*>(av_mallocz(static_cast<size_t>(extra_size) + AV_INPUT_BUFFER_PADDING_SIZE));
        if (context->extradata != nullptr) {
            std::memcpy(context->extradata, stream->codecpar->extradata, static_cast<size_t>(extra_size));
            context->extradata_size = extra_size;
        }
    }
    if (avcodec_open2(context, codec, nullptr) < 0) {
        avcodec_free_context(&context);
        return nullptr;
    }
    TextDecoderSlot slot;
    slot.stream_index = stream->index;
    slot.context = context;
    text_decoders_.push_back(slot);
    return context;
}

void SubtitleAnalyzer::ReleaseTextDecoders() {
    for (TextDecoderSlot& slot : text_decoders_) {
        if (slot.context != nullptr)
            avcodec_free_context(&slot.context);
    }
    text_decoders_.clear();
}

void SubtitleAnalyzer::AppendDecodedSubtitle(const AVSubtitle& subtitle, double pts_seconds, double duration_seconds,
                                             model::SubtitleStreamInfo& info) {
    std::string raw;
    for (unsigned i = 0; i < subtitle.num_rects; ++i) {
        const AVSubtitleRect* rect = subtitle.rects[i];
        if (rect == nullptr)
            continue;
        const std::string part = AssRectText(*rect);
        if (part.empty())
            continue;
        if (!raw.empty())
            raw.push_back('\n');
        raw += part;
    }
    // 图形字幕的 rect 没有文本：这条包只是位图，按"无文本"处理会让覆盖率虚高，直接跳过
    if (subtitle.num_rects > 0 && raw.empty())
        return;

    ParsedSubtitleCue cue;
    cue.raw_text = raw;
    cue.text = FlattenText(StripAngleTags(StripAssOverrides(raw)));
    cue.start_seconds = (pts_seconds >= 0.0) ? pts_seconds : 0.0;
    if (subtitle.start_display_time > 0)
        cue.start_seconds += static_cast<double>(subtitle.start_display_time) / 1000.0;
    if (subtitle.end_display_time > 0) {
        cue.end_seconds =
            ((pts_seconds >= 0.0) ? pts_seconds : 0.0) + static_cast<double>(subtitle.end_display_time) / 1000.0;
    } else if (duration_seconds > 0.0) {
        cue.end_seconds = cue.start_seconds + duration_seconds;
    } else {
        cue.end_seconds = cue.start_seconds;
    }
    cue.valid = true;
    AppendParsedCue(cue, info, pts_seconds);
}

bool SubtitleAnalyzer::TryParseWholeFile(const AVFormatContext* fmt) {
    if (!options_.parse_text_cues || fmt == nullptr)
        return false;
    if (source_path_.empty() || source_path_.find("://") != std::string::npos)
        return false;

    // 只处理"纯字幕文件"：有任何音视频流就仍走正常的逐包路径
    int subtitle_streams = 0;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        if (st == nullptr || st->codecpar == nullptr)
            continue;
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO || st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            return false;
        }
        if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            ++subtitle_streams;
    }
    if (subtitle_streams != 1)
        return false;

    model::SubtitleStreamInfo* info = nullptr;
    for (model::SubtitleStreamInfo& stream : result_.streams) {
        if (stream.kind == model::SubtitleKind::Text) {
            info = &stream;
            break;
        }
    }
    if (info == nullptr)
        return false;
    if (std::find(unsupported_streams_.begin(), unsupported_streams_.end(), info->stream_index) !=
        unsupported_streams_.end()) {
        return false;
    }

    // 只有这几类有整文件解析器。MovText/tx3g、图形字幕等封装在二进制容器里，
    // 读原始字节当文本判 UTF-8 只会制造假告警，必须挡在读取之前。
    switch (info->format) {
    case model::SubtitleFormat::Srt:
    case model::SubtitleFormat::WebVtt:
    case model::SubtitleFormat::Ass:
    case model::SubtitleFormat::Ssa:
    case model::SubtitleFormat::MicroDvd:
        break;
    default:
        return false;
    }

    std::ifstream file(source_path_, std::ios::binary);
    if (!file)
        return false;
    constexpr size_t kMaxRead = 64u * 1024u * 1024u;
    std::string bytes;
    bytes.resize(kMaxRead);
    file.read(&bytes[0], static_cast<std::streamsize>(kMaxRead));
    bytes.resize(static_cast<size_t>(file.gcount()));
    if (bytes.empty())
        return false;

    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
    }
    if (!IsValidUtf8(bytes)) {
        model::SubtitleIssue issue;
        issue.type = model::SubtitleIssueType::NonUtf8Encoding;
        issue.severity = model::IssueSeverity::Warning;
        issue.stream_index = info->stream_index;
        issue.cue_index = -1;
        issue.detail = "字幕流 " + std::to_string(info->stream_index) +
                       " 的文本不是合法 UTF-8（多为 GBK/CP1251 等旧编码），阅读速度与文本判定可能失真";
        result_.issues.push_back(std::move(issue));
        non_utf8_streams_.push_back(info->stream_index);
        info->note = "文本不是合法 UTF-8，字符统计按字节近似";
    }

    std::vector<ParsedSubtitleCue> parsed;
    bool ok = false;
    switch (info->format) {
    case model::SubtitleFormat::Srt:
        ok = ParseSrtText(bytes, parsed);
        break;
    case model::SubtitleFormat::WebVtt:
        ok = ParseWebVttText(bytes, parsed);
        break;
    case model::SubtitleFormat::Ass:
    case model::SubtitleFormat::Ssa:
        ok = ParseAssText(bytes, parsed);
        break;
    case model::SubtitleFormat::MicroDvd:
        ok = ParseMicroDvdText(bytes, options_.microdvd_frame_rate, parsed);
        break;
    default:
        // 其它格式由 FFmpeg 解码器处理，不在这里抢路
        return false;
    }
    if (!ok || parsed.empty())
        return false;

    for (const ParsedSubtitleCue& cue : parsed)
        AppendParsedCue(cue, *info);
    whole_file_streams_.push_back(info->stream_index);
    if (info->note.empty())
        info->note = "纯字幕文件：整文件解析（含空事件与畸形事件）";
    return true;
}

void SubtitleAnalyzer::Finish(double media_duration_seconds) {
    // 隐藏字幕先定稿：708 的 cue 起止只能靠"上屏/擦除"事件推，收尾时才知道最后一句
    // 何时结束（用媒体时长兜底；没有时长就沿用最后一条 cue 的 end）。
    double caption_end = media_duration_seconds;
    if (caption_end <= 0.0 && !result_.cues.empty()) {
        caption_end = result_.cues.back().end_seconds;
    }
    for (CaptionSlot& slot : caption_slots_) {
        AppendCaptionCues(slot, caption_end);
    }

    // 按流分组校验（包是交错来的，同一流的 cue 在数组里并不连续）
    //
    // 隐藏字幕还要再按通道/服务细分：CC1 与 CC2、708 的 S1 与 S2 是**各自独立的时间线**
    // （双语节目本来就同时上屏），混在一起校验会把合法的双语重叠判成 Overlap、
    // 把两条轨的停留时长算成一条的超长。caption_channel 为 0 的普通文本轨不受影响。
    for (const model::SubtitleStreamInfo& stream : result_.streams) {
        std::vector<int> channels;
        for (const model::SubtitleCue& cue : result_.cues) {
            if (cue.stream_index != stream.stream_index)
                continue;
            if (std::find(channels.begin(), channels.end(), cue.caption_channel) == channels.end()) {
                channels.push_back(cue.caption_channel);
            }
        }
        for (int channel : channels) {
            std::vector<model::SubtitleCue> group;
            std::vector<size_t> positions;
            for (size_t i = 0; i < result_.cues.size(); ++i) {
                if (result_.cues[i].stream_index != stream.stream_index)
                    continue;
                if (result_.cues[i].caption_channel != channel)
                    continue;
                group.push_back(result_.cues[i]);
                positions.push_back(i);
            }
            if (group.empty())
                continue;

            const bool skip_garbled = std::find(non_utf8_streams_.begin(), non_utf8_streams_.end(),
                                                stream.stream_index) != non_utf8_streams_.end();
            ValidateCues(group, result_.issues, options_, media_duration_seconds, skip_garbled);
            for (size_t i = 0; i < group.size(); ++i) {
                result_.cues[positions[i]] = group[i];
            }
        }
    }

    // 时间轴整体偏移：cue 文本里的时间与承载包 PTS 差一个常量，说明容器声明的
    // 偏移（MP4 elst / HLS WebVTT 的 X-TIMESTAMP-MAP）与实际时间轴不一致，
    // 播放器上表现为字幕整体提前或延后。只有"最小偏差"都超过容差才算，
    // 避免把"前 10 秒没字幕"这种正常留白误判成偏移。
    if (options_.check_timeline_offset) {
        const double tolerance = options_.timeline_offset_tolerance_seconds;
        for (const model::SubtitleStreamInfo& stream : result_.streams) {
            if (stream.kind != model::SubtitleKind::Text)
                continue;
            double first_cue = -1.0;
            for (const model::SubtitleCue& cue : result_.cues) {
                if (cue.stream_index != stream.stream_index)
                    continue;
                if (first_cue < 0.0 || cue.start_seconds < first_cue)
                    first_cue = cue.start_seconds;
            }
            if (first_cue < 0.0)
                continue;

            const TimelineProbe* probe = nullptr;
            for (const TimelineProbe& candidate : timeline_probes_) {
                if (candidate.stream_index == stream.stream_index) {
                    probe = &candidate;
                    break;
                }
            }
            char buf[256] = {0};
            bool offset = false;
            if (first_cue < -tolerance) {
                std::snprintf(buf, sizeof(buf), "字幕流 %d 出现负时间（首条 %.3fs），时间轴可能整体偏移",
                              stream.stream_index, first_cue);
                offset = true;
            } else if (probe != nullptr && probe->has_sample && probe->min_abs_delta > tolerance) {
                std::snprintf(buf, sizeof(buf),
                              "字幕流 %d 的时间轴与容器时间戳整体相差 %.3fs（疑似 elst / X-TIMESTAMP-MAP 未生效）",
                              stream.stream_index, probe->sample_delta);
                offset = true;
            }
            if (offset) {
                model::SubtitleIssue issue;
                issue.type = model::SubtitleIssueType::TimelineOffset;
                issue.severity = model::IssueSeverity::Warning;
                issue.stream_index = stream.stream_index;
                issue.cue_index = -1;
                issue.start_seconds = first_cue;
                issue.detail = buf;
                result_.issues.push_back(std::move(issue));
            }
        }
    }

    if (options_.check_language) {
        for (const model::SubtitleStreamInfo& stream : result_.streams) {
            // 内嵌 CC 没有独立字幕轨，自然没有 language tag；把它按"缺语言"报出来
            // 只会制造无法修复的告警。
            if (stream.embedded)
                continue;
            // 空串和 und 要分开说：前者是压根没写 tag，后者是写了但等于没写，
            // 两种情况的修法不同（补一个 vs 改成具体语言码）。
            if (IsUnspecifiedLanguage(stream.language)) {
                model::SubtitleIssue issue;
                issue.type = model::SubtitleIssueType::MissingLanguage;
                issue.severity = model::IssueSeverity::Info;
                issue.stream_index = stream.stream_index;
                issue.cue_index = -1;
                issue.detail = "字幕流 " + std::to_string(stream.stream_index) +
                               (stream.language.empty() ? " 没有 language tag"
                                                        : " 的 language tag 是 " + stream.language + "（未指定语言）");
                result_.issues.push_back(std::move(issue));
            }
            if (!stream.codec_tag.empty() && stream.handler_name.empty()) {
                model::SubtitleIssue issue;
                issue.type = model::SubtitleIssueType::MissingHandler;
                issue.severity = model::IssueSeverity::Info;
                issue.stream_index = stream.stream_index;
                issue.cue_index = -1;
                issue.detail = "字幕流 " + std::to_string(stream.stream_index) + " 没有 handler name";
                result_.issues.push_back(std::move(issue));
            }
        }
    }

    // 文本字幕一条 cue 都没解析出来时必须显式报出：格式不支持、编码不匹配、
    // 解析器失败，最终都会表现成"这条流没有问题"——这是 QC 最危险的假阴性。
    if (options_.parse_text_cues) {
        for (const model::SubtitleStreamInfo& stream : result_.streams) {
            if (stream.kind != model::SubtitleKind::Text)
                continue;
            if (stream.cue_count > 0 || stream.truncated)
                continue;
            if (std::find(unsupported_streams_.begin(), unsupported_streams_.end(), stream.stream_index) !=
                unsupported_streams_.end()) {
                continue; // 已经有"格式不支持"的结论，不重复报
            }
            model::SubtitleIssue issue;
            issue.type = model::SubtitleIssueType::NoCues;
            issue.severity = model::IssueSeverity::Warning;
            issue.stream_index = stream.stream_index;
            issue.cue_index = -1;
            issue.detail = "字幕流 " + std::to_string(stream.stream_index) + "（" + stream.codec_name +
                           "）没有解析出任何字幕，无法做文本级检查";
            result_.issues.push_back(std::move(issue));
        }
    }

    // 图形字幕：段头统计 + 三条客观规则。只读段头（PCS / WDS / page / region composition），
    // 不解像素、不做 OCR —— 这是 D3 边界内唯一能判准的那部分。
    if (options_.parse_text_cues) {
        for (model::SubtitleStreamInfo& stream : result_.streams) {
            if (!stream.graphic.present)
                continue;
            const model::GraphicSubtitleStats& graphic = stream.graphic;
            char buf[256];
            if (graphic.screen_width > 0 && graphic.screen_height > 0) {
                std::snprintf(buf, sizeof(buf),
                              "图形字幕段头统计：上屏 %d 次（空显示 %d），窗口最多 %d，对象最多 %d，画面 %d×%d，"
                              "越界 %d，零时长 %d；不做 OCR",
                              graphic.presentation_count, graphic.empty_presentation_count, graphic.window_count_max,
                              graphic.object_count_max, graphic.screen_width, graphic.screen_height,
                              graphic.out_of_bounds_count, graphic.zero_duration_count);
            } else {
                std::snprintf(buf, sizeof(buf),
                              "图形字幕段头统计：上屏 %d 次（空显示 %d），窗口最多 %d，对象最多 %d，越界 %d，"
                              "零时长 %d；不做 OCR",
                              graphic.presentation_count, graphic.empty_presentation_count, graphic.window_count_max,
                              graphic.object_count_max, graphic.out_of_bounds_count, graphic.zero_duration_count);
            }
            stream.note = buf;

            const std::string prefix =
                "字幕流 " + std::to_string(stream.stream_index) + "（" + stream.codec_name + "）";
            auto add_graphic_issue = [&](model::SubtitleIssueType type, const std::string& detail) {
                model::SubtitleIssue issue;
                issue.type = type;
                issue.severity = model::IssueSeverity::Warning;
                issue.stream_index = stream.stream_index;
                issue.cue_index = -1;
                issue.detail = detail;
                result_.issues.push_back(std::move(issue));
            };
            if (graphic.presentation_count > 0 && graphic.empty_presentation_count >= graphic.presentation_count) {
                add_graphic_issue(model::SubtitleIssueType::GraphicEmpty,
                                  prefix + " 有 " + std::to_string(graphic.presentation_count) +
                                      " 次上屏但全部是清屏，从未显示过内容");
            }
            if (graphic.out_of_bounds_count > 0) {
                add_graphic_issue(model::SubtitleIssueType::GraphicOutOfBounds,
                                  prefix + " 有 " + std::to_string(graphic.out_of_bounds_count) +
                                      " 个窗口/区域超出画面");
            }
            if (graphic.zero_duration_count > 0) {
                add_graphic_issue(model::SubtitleIssueType::GraphicZeroDuration,
                                  prefix + " 有 " + std::to_string(graphic.zero_duration_count) +
                                      " 次上屏在 1 帧内被替换/清掉，观众实际看不到");
            }
        }
    }

    result_.total_cue_count = static_cast<int>(result_.cues.size());
    result_.analyzed = true;
}

} // namespace videoeye
