// 视频内嵌 CC（A53）提取（从 SubtitleAnalyzer.cpp 拆出）。
//
// 三种载体最终都收敛成 ATSC A/53 的 3 字节三元组（marker/valid/type + 两个 608/708
// 字节），再交给既有的 CeaCaptionDecoder —— 它已经有 608 通道/708 服务的完整状态机，
// 这里只负责"把隐藏字幕从视频码流里挖出来"：
//   * MPEG-2：user_data（'GA94' / SCTE-20 / DVD 私有 CC）
//   * H.264 / HEVC：SEI 里的 T.35（'GA94'）
//   * AV1：T.35 metadata OBU
// 收尾时 AppendCaptionCues 把解码结果挂回流表（含通道/服务归属）。

#include "core/analysis/diagnostics/SubtitleAnalyzer.h"

#include "core/analysis/diagnostics/SubtitleAnalyzerInternal.h"
#include "core/media/codec/BitReader.h"
#include "core/media/codec/ExtradataParser.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/rational.h>
}

namespace videoeye {

namespace {

uint8_t ReverseBits8(uint8_t value) {
    value = static_cast<uint8_t>(((value & 0xF0) >> 4) | ((value & 0x0F) << 4));
    value = static_cast<uint8_t>(((value & 0xCC) >> 2) | ((value & 0x33) << 2));
    return static_cast<uint8_t>(((value & 0xAA) >> 1) | ((value & 0x55) << 1));
}

// MSB-first 位读取，只服务 SCTE-20 的定长字段
class MsbBitReader {
public:
    MsbBitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {
    }

    int BitsLeft() const {
        return static_cast<int>(size_ * 8 - bit_pos_);
    }

    uint32_t Read(int bits) {
        uint32_t value = 0;
        for (int i = 0; i < bits; ++i) {
            const size_t byte_index = bit_pos_ / 8;
            if (byte_index >= size_) {
                return value << (bits - i - 1);
            }
            const int bit_index = 7 - static_cast<int>(bit_pos_ % 8);
            value = (value << 1) | ((data_[byte_index] >> bit_index) & 1u);
            ++bit_pos_;
        }
        return value;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t bit_pos_ = 0;
};

// A/53 cc_data 里三元组前面的两个字节：
//   [0] user_data_type_code (0x03)
//   [1] reserved(1) process_cc_data_flag(1) zero(1) cc_count(5)
//   [2] reserved(8)
// 三元组从 [3] 开始；末尾还有一个 0xFF marker，按 cc_count 截取即可。
bool TripletsFromCcData(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (data == nullptr || size < 3 || data[0] != 0x03)
        return false;
    const uint8_t header = data[1];
    if ((header & 0x40) == 0)
        return false;
    const size_t cc_count = header & 0x1F;
    if (cc_count == 0 || size < 3 + cc_count * 3)
        return false;
    out.assign(data + 3, data + 3 + cc_count * 3);
    return true;
}

// SCTE-20（MPEG-2 早期 CC）：user_data 以 0x03 0x01 开头，字段是位打包的，
// 且 608 字节对按位反转存放。top_field_first 决定 1/2 场映射到 cc_type。
bool TripletsFromScte20(const uint8_t* data, size_t size, bool top_field_first, std::vector<uint8_t>& out) {
    if (data == nullptr || size < 3 || data[0] != 0x03 || (data[1] & 0x7F) != 0x01)
        return false;
    MsbBitReader reader(data + 2, size - 2);
    const int cc_count = static_cast<int>(reader.Read(5));
    if (cc_count <= 0)
        return false;
    out.reserve(static_cast<size_t>(cc_count) * 3);
    for (int i = 0; i < cc_count; ++i) {
        if (reader.BitsLeft() < 26)
            break;
        reader.Read(2); // cc_priority
        const int field = static_cast<int>(reader.Read(2));
        reader.Read(5); // line_offset
        const uint8_t cc1 = static_cast<uint8_t>(reader.Read(8));
        const uint8_t cc2 = static_cast<uint8_t>(reader.Read(8));
        reader.Read(1); // marker
        if (field == 0) {
            // 禁止的场：写入 valid=0 的三元组，保持场序不被打乱
            out.push_back(0x00);
            out.push_back(0x00);
            out.push_back(0x00);
            continue;
        }
        int cc_type = (field == 2) ? 1 : 0;
        if (!top_field_first)
            cc_type = 1 - cc_type;
        out.push_back(static_cast<uint8_t>(0x04 | cc_type));
        out.push_back(ReverseBits8(cc1));
        out.push_back(ReverseBits8(cc2));
    }
    return !out.empty();
}

// SEI 里的 T.35（ATSC A/53）：country 0xB5 + provider 0x0031 + 'GA94' + type 0x03
void CollectSeiTriplets(const uint8_t* payload, size_t size, std::vector<uint8_t>& out) {
    if (payload == nullptr || size < 8)
        return;
    size_t i = 0;
    if (payload[i++] != 0xB5)
        return;
    if (i + 2 > size)
        return;
    const uint16_t provider = static_cast<uint16_t>((payload[i] << 8) | payload[i + 1]);
    i += 2;
    if (provider != 0x0031)
        return;
    if (i + 4 > size || std::memcmp(payload + i, "GA94", 4) != 0)
        return;
    i += 4;
    TripletsFromCcData(payload + i, size - i, out);
}

// 遍历一个 H.264/HEVC 包的 SEI NAL，把其中所有 A53 三元组追加到 out
void CollectSeiFromPacket(const uint8_t* data, size_t size, int codec_id, int nal_prefix_bytes,
                          std::vector<uint8_t>& out) {
    NalSyntax syntax;
    int sei_type = -1;
    int sei_type2 = -1;
    if (codec_id == AV_CODEC_ID_H264) {
        syntax = NalSyntax::H264;
        sei_type = 6;
    } else if (codec_id == AV_CODEC_ID_HEVC) {
        syntax = NalSyntax::Hevc;
        sei_type = 39;  // prefix SEI
        sei_type2 = 40; // suffix SEI
    } else {
        return;
    }

    auto handle_nal = [&](const NalView& nal) {
        if (nal.type != sei_type && nal.type != sei_type2)
            return;
        const std::vector<uint8_t> rbsp = UnescapeRbsp(nal.payload, nal.size);
        size_t pos = 0;
        while (pos + 1 < rbsp.size()) {
            int payload_type = 0;
            while (pos < rbsp.size() && rbsp[pos] == 0xFF) {
                payload_type += 255;
                ++pos;
            }
            if (pos >= rbsp.size())
                break;
            payload_type += rbsp[pos++];
            int payload_size = 0;
            while (pos < rbsp.size() && rbsp[pos] == 0xFF) {
                payload_size += 255;
                ++pos;
            }
            if (pos >= rbsp.size())
                break;
            payload_size += rbsp[pos++];
            if (payload_size < 0 || pos + static_cast<size_t>(payload_size) > rbsp.size())
                break;
            if (payload_type == 4)
                CollectSeiTriplets(rbsp.data() + pos, static_cast<size_t>(payload_size), out);
            pos += static_cast<size_t>(payload_size);
        }
    };

    const bool annex_b = size >= 4 && data[0] == 0 && data[1] == 0 && (data[2] == 1 || (data[2] == 0 && data[3] == 1));
    if (annex_b || nal_prefix_bytes == 0) {
        ExtradataParser::ForEachAnnexBNalUnit(data, size, syntax, handle_nal);
        return;
    }
    bool truncated = false;
    ExtradataParser::ForEachLengthPrefixedNalUnit(data, size, syntax, nal_prefix_bytes, &truncated, handle_nal);
}

bool TripletsFromDvd(const uint8_t* data, size_t size, std::vector<uint8_t>& out);

// MPEG-2：user_data（0x000001B2）里可能是 A/53 'GA94'，也可能是 SCTE-20；
// 顺带跟踪 picture coding extension（0x000001B5）的 top_field_first。
void CollectMpeg2UserData(const uint8_t* data, size_t size, bool& top_field_first, std::vector<uint8_t>& out) {
    size_t i = 0;
    while (i + 4 <= size) {
        if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
            ++i;
            continue;
        }
        const uint8_t code = data[i + 3];
        const uint8_t* payload = data + i + 4;
        size_t end = i + 4;
        while (end + 3 <= size) {
            if (data[end] == 0 && data[end + 1] == 0 && data[end + 2] == 1)
                break;
            ++end;
        }
        if (end + 3 > size)
            end = size;
        const size_t payload_size = end - (i + 4);

        if (code == 0xB2 && payload_size >= 5 && std::memcmp(payload, "GA94", 4) == 0 && payload[4] == 0x03) {
            TripletsFromCcData(payload + 4, payload_size - 4, out);
        } else if (code == 0xB2 && TripletsFromDvd(payload, payload_size, out)) {
            // DVD 私有 CC：已在 TripletsFromDvd 内追加
        } else if (code == 0xB2) {
            TripletsFromScte20(payload, payload_size, top_field_first, out);
        } else if (code == 0xB5 && payload_size >= 6) {
            // picture_coding_extension: 4 bit id + 4×4 bit f_code + 2 bit precision
            // + 2 bit structure，第 40 位就是 top_field_first（payload[5] 的最高位）
            top_field_first = (payload[5] & 0x80) != 0;
        }
        i = (end > i) ? end : (i + 4);
    }
}

// DVD 的私有 CC 格式（MPEG-2 user_data 里 "CC" 0x01 0xF8）：
// p[4] 最高位表示"奇数场（CC1/CC2）先出"，之后每 6 字节一个 caption block，
// 每块给两个场各一对字节。转成 A53 三元组的口径与 FFmpeg mpeg12dec.c 一致。
bool TripletsFromDvd(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (data == nullptr || size < 11)
        return false;
    if (data[0] != 'C' || data[1] != 'C' || data[2] != 0x01 || data[3] != 0xF8)
        return false;
    size_t blocks = 0;
    for (size_t i = 5; i + 6 <= size && (data[i] & 0xFE) == 0xFE; i += 6)
        ++blocks;
    if (blocks == 0)
        return false;

    const bool field1_first = (data[4] & 0x80) != 0;
    const uint8_t* p = data + 5;
    for (size_t i = 0; i < blocks; ++i, p += 6) {
        out.push_back((p[0] == 0xFF && field1_first) ? 0xFC : 0xFD);
        out.push_back(p[1]);
        out.push_back(p[2]);
        out.push_back((p[3] == 0xFF && !field1_first) ? 0xFC : 0xFD);
        out.push_back(p[4]);
        out.push_back(p[5]);
    }
    return true;
}

bool ReadAv1Leb128(const uint8_t* data, size_t end, size_t& pos, size_t& value) {
    value = 0;
    int shift = 0;
    while (pos < end && shift <= 56) {
        const uint8_t byte = data[pos++];
        value |= static_cast<size_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0)
            return true;
        shift += 7;
    }
    return false;
}

// AV1 的 T.35 metadata OBU：obu_type = 5（OBU_METADATA），metadata_type = 4（ITU-T T.35）。
// 其载荷与 H.264/HEVC SEI 里的 T.35 同一口径（0xB5 + ATSC provider + 'GA94' + 0x03）。
void CollectAv1MetadataTriplets(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    if (data == nullptr)
        return;
    size_t pos = 0;
    while (pos < size) {
        const uint8_t header = data[pos];
        if ((header & 0x80) != 0) // forbidden bit：不是合法 OBU 流，放弃
            return;
        const int obu_type = (header >> 3) & 0x0F;
        const bool has_extension = (header & 0x04) != 0;
        const bool has_size = (header & 0x02) != 0;
        ++pos;
        if (has_extension) {
            if (pos >= size)
                return;
            ++pos;
        }
        size_t payload_size = 0;
        if (has_size) {
            if (!ReadAv1Leb128(data, size, pos, payload_size))
                return;
        } else {
            payload_size = size - pos;
        }
        if (payload_size > size - pos)
            return;
        const size_t payload_end = pos + payload_size;
        if (obu_type == 5) {
            size_t cursor = pos;
            size_t metadata_type = 0;
            if (ReadAv1Leb128(data, payload_end, cursor, metadata_type) && metadata_type == 4) {
                CollectSeiTriplets(data + cursor, payload_end - cursor, out);
            }
        }
        pos = payload_end;
    }
}

} // namespace

namespace diagnostics {
namespace detail {

int NalLengthPrefixBytes(const AVCodecParameters* par) {
    if (par == nullptr || par->extradata == nullptr || par->extradata_size < 23)
        return 0;
    const uint8_t* extra = par->extradata;
    if (par->codec_id == AV_CODEC_ID_H264 && extra[0] == 1)
        return (extra[4] & 0x03) + 1;
    if (par->codec_id == AV_CODEC_ID_HEVC && extra[0] == 1)
        return (extra[21] & 0x03) + 1;
    return 0;
}

} // namespace detail
} // namespace diagnostics

void SubtitleAnalyzer::HandleVideoPacket(const AVPacket* pkt, const AVStream* stream) {
    EmbeddedVideoSlot* slot = nullptr;
    for (EmbeddedVideoSlot& candidate : video_slots_) {
        if (candidate.stream_index == pkt->stream_index) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr || pkt->data == nullptr || pkt->size <= 0)
        return;

    const double tb = (stream->time_base.den > 0) ? av_q2d(stream->time_base) : 0.0;
    const double ts = (pkt->pts != AV_NOPTS_VALUE && tb > 0.0) ? static_cast<double>(pkt->pts) * tb : -1.0;

    std::vector<uint8_t> triplets;
    // demuxer 已经提取过的 A53 side data 优先（MP4 的 c608/c708 轨与部分 TS 封装会带），
    // 避免再从码流里挖一遍造成重复计数。
    const AVPacketSideData* side = av_packet_side_data_get(pkt->side_data, pkt->side_data_elems, AV_PKT_DATA_A53_CC);
    if (side != nullptr && side->data != nullptr && side->size >= 3) {
        if (side->size % 3 == 0)
            triplets.assign(side->data, side->data + side->size);
        else
            TripletsFromCcData(side->data, side->size, triplets);
    }
    if (triplets.empty()) {
        if (slot->codec_id == AV_CODEC_ID_MPEG2VIDEO || slot->codec_id == AV_CODEC_ID_MPEG1VIDEO) {
            CollectMpeg2UserData(pkt->data, pkt->size, slot->top_field_first, triplets);
        } else if (slot->codec_id == AV_CODEC_ID_H264 || slot->codec_id == AV_CODEC_ID_HEVC) {
            CollectSeiFromPacket(pkt->data, pkt->size, slot->codec_id, slot->nal_prefix_bytes, triplets);
        } else if (slot->codec_id == AV_CODEC_ID_AV1) {
            CollectAv1MetadataTriplets(pkt->data, static_cast<size_t>(pkt->size), triplets);
        }
    }
    if (triplets.empty())
        return;

    // 只有 cc_data 头、没有有效三元组（cc_valid=0）的包很常见，不能因此造出一条空 CC 流
    bool has_valid = false;
    for (size_t i = 0; i + 2 < triplets.size(); i += 3) {
        if ((triplets[i] & 0x04) != 0) {
            has_valid = true;
            break;
        }
    }
    if (!has_valid)
        return;

    PushEmbeddedTriplets(slot->stream_index, stream, triplets.data(), triplets.size(), ts);
}

model::SubtitleStreamInfo* SubtitleAnalyzer::EnsureEmbeddedCaptionStream(const AVStream* stream) {
    for (model::SubtitleStreamInfo& info : result_.streams) {
        if (info.stream_index == stream->index)
            return &info;
    }
    model::SubtitleStreamInfo info;
    info.stream_index = stream->index;
    info.format = model::SubtitleFormat::Cea608;
    info.kind = model::SubtitleKind::ClosedCaption;
    const char* video_codec = avcodec_get_name(stream->codecpar->codec_id);
    info.codec_name = video_codec ? video_codec : "";
    info.embedded = true;
    info.note = "视频内嵌隐藏字幕（MPEG-2 user_data / H.264·HEVC SEI / AV1 T.35 的 A53 数据），不是独立字幕轨";
    ++result_.text_stream_count;
    result_.streams.push_back(std::move(info));
    return &result_.streams.back();
}

void SubtitleAnalyzer::PushEmbeddedTriplets(int stream_index, const AVStream* stream, const uint8_t* data, size_t size,
                                            double ts) {
    if (data == nullptr || size < 3)
        return;
    model::SubtitleStreamInfo* info = EnsureEmbeddedCaptionStream(stream);
    ++info->packet_count;
    info->byte_count += static_cast<int64_t>(size);
    info->parsed = true;
    CaptionSlot* slot = FindOrCreateCaptionSlot(stream_index);
    slot->decoder.PushTriplets(data, size, ts >= 0.0 ? ts : 0.0);
}

void SubtitleAnalyzer::AppendCaptionCues(CaptionSlot& slot, double end_seconds) {
    slot.decoder.Finish(end_seconds);
    const model::CeaCaptionResult& captions = slot.decoder.result();

    model::SubtitleStreamInfo* info = nullptr;
    for (model::SubtitleStreamInfo& stream : result_.streams) {
        if (stream.stream_index == slot.stream_index) {
            info = &stream;
            break;
        }
    }
    if (info == nullptr)
        return;

    info->cc608 = captions.cc608;
    info->cc708 = captions.cc708;

    // 服务层摘要放在 note 最前面：流表只有"说明"一列能承载它，而"这条流里到底有
    // 哪几个通道/服务、708 有没有丢包"恰恰是审核最先要看的结论。
    std::string summary;
    if (captions.cc608.Any()) {
        summary = "CEA-608 " + captions.cc608.ChannelText() + "（POP-ON " +
                  std::to_string(captions.cc608.pop_on_count) + " / PAINT-ON " +
                  std::to_string(captions.cc608.paint_on_count) + " / ROLL-UP " +
                  std::to_string(captions.cc608.roll_up_count) + "，XDS " + std::to_string(captions.cc608.xds_count) +
                  " 条）";
    }
    if (captions.cc708.Any()) {
        if (!summary.empty())
            summary += "；";
        summary += "CEA-708 " + captions.cc708.ServiceText() + "（DTVCC 包 " +
                   std::to_string(captions.cc708.packet_count) + "，服务块 " +
                   std::to_string(captions.cc708.service_block_count) + "，丢包 " +
                   std::to_string(captions.cc708.sequence_gap_count) + "，窗口 " +
                   std::to_string(captions.cc708.window_count) + "）";
    }
    if (!summary.empty()) {
        info->note = info->note.empty() ? summary : (summary + "｜" + info->note);
    }
    // 解码器的说明追加到流 note 上：既有"图形字幕仅 metadata"那类降级说明，
    // 也有"DTVCC 包序号跳变"这种会影响审核结论的告警，两者都要能看到。
    auto append_note = [info](const std::string& note) {
        if (note.empty())
            return;
        info->note = info->note.empty() ? note : (info->note + "；" + note);
    };
    append_note(captions.cc608.note);
    append_note(captions.cc708.note);

    const int limit = static_cast<int>(options_.max_cues_per_stream);
    for (const model::CaptionCue& caption : captions.cues) {
        if (info->cue_count >= limit) {
            info->truncated = true;
            result_.cues_truncated = true;
            break;
        }
        model::SubtitleCue cue;
        cue.index = info->cue_count;
        cue.stream_index = info->stream_index;
        cue.cue_number = -1;
        cue.start_seconds = caption.start_seconds;
        cue.end_seconds = caption.end_seconds;
        cue.duration_seconds =
            (caption.end_seconds > caption.start_seconds) ? (caption.end_seconds - caption.start_seconds) : 0.0;
        cue.text = caption.text;
        cue.raw_text = caption.text;
        cue.language = info->language;
        cue.format = caption.kind_708 ? model::SubtitleFormat::Cea708 : model::SubtitleFormat::Cea608;
        cue.caption_channel = caption.channel;
        cue.caption_708 = caption.kind_708;
        cue.char_count = CountVisibleChars(cue.text);
        cue.empty = (cue.char_count == 0);
        ++info->cue_count;
        result_.cues.push_back(std::move(cue));
    }
    info->parsed = (info->cue_count > 0);
}

} // namespace videoeye
