// ============================================================================
// 音频位流头解析（D1）单元测试
//
// 覆盖 ADTS / LOAS / AC-3 / E-AC-3 / OpusHead / Opus TOC / AAC ASC。
// 测试数据全部由本文件内的逐位 BitWriter 按**规范字段顺序**自己拼出来，
// 不从 parser 里反推位序 —— 否则就成了"parser 与测试互相配合的错误"
// （VP9 那次漏读 show_frame 一位就是这么埋进去的）。
// ============================================================================

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "core/analysis/codec/AudioBitstreamParser.h"

namespace {

using videoeye::AacAudioSpecificConfig;
using videoeye::Ac3Header;
using videoeye::AdtsHeader;
using videoeye::AudioBitstreamParser;
using videoeye::LatmHeader;
using videoeye::OpusHead;
using videoeye::OpusToc;

// MSB-first 位拼装器（音频头字段都是 MSB-first）
class BitWriter {
public:
    void Put(uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            const int pos = static_cast<int>(bits_.size());
            if (pos % 8 == 0)
                bytes_.push_back(0);
            const uint32_t bit = (value >> i) & 1u;
            bytes_.back() |= static_cast<uint8_t>(bit << (7 - (pos % 8)));
            bits_.push_back(bit != 0);
        }
    }
    // 补齐到字节边界（规范里的 stuffing）
    void Align() {
        while (bits_.size() % 8 != 0)
            Put(0, 1);
    }
    const std::vector<uint8_t>& bytes() const {
        return bytes_;
    }

private:
    std::vector<uint8_t> bytes_;
    std::vector<bool> bits_;
};

// ---------------------------------------------------------------------------
// ADTS
// ---------------------------------------------------------------------------

// 造一个"头 + 补齐到声明帧长"的完整帧。
// ❗ ParseAdts 现在会校验"声明帧长 ≤ 本包剩余字节"：只给 7 字节头会被判成
// 截断（那正是旧实现漏掉的检查）。所以测头字段时必须把帧补齐。
std::vector<uint8_t> MakeAdtsFrame(const std::vector<uint8_t>& header, int frame_length) {
    std::vector<uint8_t> data = header;
    if (static_cast<int>(data.size()) < frame_length) {
        data.resize(static_cast<size_t>(frame_length), 0x00);
    }
    return data;
}

TEST(AudioBitstreamParserTest, AdtsBasicFields) {
    // MPEG-4 / AAC LC / 44100 / 双声道 / 帧长 100 / 每帧 1 个 raw_data_block
    const std::vector<uint8_t> data = MakeAdtsFrame({0xFF, 0xF1, 0x50, 0x80, 0x0C, 0x80, 0x00}, 100);
    AdtsHeader header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAdts(data.data(), data.size(), header));
    EXPECT_EQ(header.mpeg_version, 4);
    EXPECT_EQ(header.audio_object_type, 2); // profile 1 + 1
    EXPECT_EQ(header.sampling_frequency_index, 4);
    EXPECT_EQ(header.sample_rate, 44100);
    EXPECT_EQ(header.channel_configuration, 2);
    EXPECT_EQ(header.channels, 2);
    EXPECT_EQ(header.frame_length, 100);
    EXPECT_EQ(header.num_raw_data_blocks, 0);
    EXPECT_TRUE(header.protection_absent);
    EXPECT_EQ(header.header_bytes, 7);
    EXPECT_FALSE(header.truncated);
}

TEST(AudioBitstreamParserTest, AdtsMpeg2AndCrc) {
    // data[1] = 0xF8：1111 + ID=1(MPEG-2) + layer=00 + protection_absent=0（要 9 字节头）
    const std::vector<uint8_t> data = MakeAdtsFrame({0xFF, 0xF8, 0x50, 0x80, 0x0C, 0x80, 0x00, 0xAA, 0xBB}, 100);
    AdtsHeader header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAdts(data.data(), data.size(), header));
    EXPECT_EQ(header.mpeg_version, 2);
    EXPECT_FALSE(header.protection_absent);
    EXPECT_EQ(header.header_bytes, 9);
    EXPECT_EQ(header.frame_length, 100);
}

TEST(AudioBitstreamParserTest, AdtsRejectsBadSyncAndShortFrame) {
    AdtsHeader header;
    const uint8_t garbage[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    EXPECT_FALSE(AudioBitstreamParser::ParseAdts(garbage, sizeof(garbage), header));
    // 帧长小于头长（100 -> 0）必须判无效
    const uint8_t tiny[7] = {0xFF, 0xF1, 0x50, 0x80, 0x00, 0x00, 0x00};
    EXPECT_FALSE(AudioBitstreamParser::ParseAdts(tiny, sizeof(tiny), header));
    EXPECT_FALSE(AudioBitstreamParser::ParseAdts(nullptr, 0, header));
}

TEST(AudioBitstreamParserTest, AdtsTruncatedFrameIsNotValid) {
    // 声明帧长 100、实际只有 7 字节：头字段全都读对了，但这个包不是有效帧。
    // 旧实现 valid=true → 调用方 ++parsed_packets，损坏数据被算成解析成功。
    const uint8_t data[7] = {0xFF, 0xF1, 0x50, 0x80, 0x0C, 0x80, 0x00};
    AdtsHeader header;
    EXPECT_FALSE(AudioBitstreamParser::ParseAdts(data, sizeof(data), header));
    EXPECT_TRUE(header.truncated) << "必须能区分\"包被截断\"和\"根本不是 ADTS\"";
    EXPECT_FALSE(header.valid);
    // 头字段仍然读出来了，方便排查
    EXPECT_EQ(header.sample_rate, 44100);
    EXPECT_EQ(header.frame_length, 100);
}

TEST(AudioBitstreamParserTest, AdtsRejectsReservedSampleRateIndex) {
    // sampling_frequency_index = 13（保留值）/ 15（escape）：ADTS 头里没有真采样率，
    // 旧实现 sample_rate=0 却仍判 valid。
    for (int index : {13, 14, 15}) {
        BitWriter w;
        w.Put(0xFFF, 12); // syncword
        w.Put(0, 1);      // ID = MPEG-4
        w.Put(0, 2);      // layer
        w.Put(1, 1);      // protection_absent
        w.Put(1, 2);      // profile
        w.Put(static_cast<uint32_t>(index), 4);
        w.Put(0, 1);
        w.Put(2, 3);    // channel_configuration
        w.Put(0, 4);    // 帧长高位（后面补齐）
        w.Put(100, 13); // frame_length = 100
        w.Put(0, 11);   // buffer fullness
        w.Put(0, 2);    // num_raw_data_blocks
        w.Align();
        const std::vector<uint8_t> frame = MakeAdtsFrame(w.bytes(), 100);
        AdtsHeader header;
        EXPECT_FALSE(AudioBitstreamParser::ParseAdts(frame.data(), frame.size(), header))
            << "sampling_frequency_index=" << index << " 是保留值，不该判有效";
    }
}

TEST(AudioBitstreamParserTest, AdtsMultipleFramesPerPacket) {
    // num_raw_data_blocks = 2 -> 每帧 3 个 AAC 帧
    const std::vector<uint8_t> data = MakeAdtsFrame({0xFF, 0xF1, 0x50, 0x80, 0x0C, 0x80, 0x02}, 100);
    AdtsHeader header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAdts(data.data(), data.size(), header));
    EXPECT_EQ(header.num_raw_data_blocks, 2);
}

// ---------------------------------------------------------------------------
// LOAS / LATM
// ---------------------------------------------------------------------------

TEST(AudioBitstreamParserTest, LoasHeader) {
    // sync 11 bit = 0x2B7，随后 13 bit audioMuxLengthBytes = 100，1 bit useSameStreamMux
    const uint8_t data[4] = {0x56, 0xE0, 0x64, 0x00};
    int length = 0;
    bool same_mux = true;
    ASSERT_TRUE(AudioBitstreamParser::ParseLoasHeader(data, sizeof(data), length, same_mux));
    EXPECT_EQ(length, 100);
    EXPECT_FALSE(same_mux);

    const uint8_t reuse[4] = {0x56, 0xE0, 0x64, 0x80};
    ASSERT_TRUE(AudioBitstreamParser::ParseLoasHeader(reuse, sizeof(reuse), length, same_mux));
    EXPECT_TRUE(same_mux);
}

TEST(AudioBitstreamParserTest, LatmUseSameStreamMuxIsReported) {
    // 首 bit = 1 表示沿用上一帧配置，此时必须报"没有新配置"而不是瞎猜
    const uint8_t data[2] = {0x80, 0x00};
    LatmHeader header;
    EXPECT_FALSE(AudioBitstreamParser::ParseLatmStreamMuxConfig(data, sizeof(data), header));
    EXPECT_TRUE(header.use_same_stream_mux);
    EXPECT_FALSE(header.note.empty());
}

// ---------------------------------------------------------------------------
// AC-3 / E-AC-3
// ---------------------------------------------------------------------------

TEST(AudioBitstreamParserTest, Ac3BsiFields) {
    BitWriter w;
    w.Put(0x0B77, 16); // syncword
    w.Put(0, 16);      // crc1
    w.Put(0, 2);       // fscod = 0 -> 48 kHz
    w.Put(10, 6);      // frmsizecod = 10 -> 80 kbps / 320 字节
    w.Put(8, 5);       // bsid
    w.Put(0, 3);       // bsmod（3 位，A/52 §5.4.2.2）
    w.Put(7, 3);       // acmod = 3/2
    w.Put(0, 2);       // cmixlev（acmod&1 != 0）
    w.Put(0, 2);       // surmixlev（acmod&4 != 0）
    w.Put(1, 1);       // lfeon
    w.Put(27, 5);      // dialnorm = 27 -> -27 dBFS
    w.Align();

    Ac3Header header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(w.bytes().data(), w.bytes().size(), false, header));
    EXPECT_FALSE(header.eac3);
    EXPECT_EQ(header.sample_rate, 48000);
    EXPECT_EQ(header.frame_size_bytes, 320);
    EXPECT_EQ(header.frame_samples, 1536);
    EXPECT_EQ(header.bit_rate_kbps, 80);
    EXPECT_EQ(header.bsid, 8);
    EXPECT_EQ(header.acmod, 7);
    EXPECT_TRUE(header.lfeon);
    EXPECT_EQ(header.channels, 6);
    EXPECT_TRUE(header.has_dialnorm);
    EXPECT_EQ(header.dialnorm_dbfs, -27);
}

TEST(AudioBitstreamParserTest, Ac3SkipsMixLevelsAccordingToAcmod) {
    // acmod = 2（2/0）：要读 surmixlev 和 dsurmod，但没有 cmixlev。
    // 位序错一位的话 dialnorm 会读到 0，正好用 dialnorm 断言钉住。
    BitWriter w;
    w.Put(0x0B77, 16);
    w.Put(0, 16);
    w.Put(0, 2);  // fscod 48 kHz
    w.Put(20, 6); // frmsizecod 20 -> 192 kbps
    w.Put(8, 5);  // bsid
    w.Put(0, 3);  // bsmod（3 位，A/52 §5.4.2.2）
    w.Put(2, 3);  // acmod = 2
    w.Put(0, 2);  // dsurmod（acmod==2 才有；surmixlev 不出现，位序错一位 dialnorm 就废了）
    w.Put(0, 1);  // lfeon
    w.Put(31, 5); // dialnorm = 31 -> -31
    w.Align();

    Ac3Header header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(w.bytes().data(), w.bytes().size(), false, header));
    EXPECT_EQ(header.acmod, 2);
    EXPECT_FALSE(header.lfeon);
    EXPECT_EQ(header.channels, 2);
    EXPECT_EQ(header.dialnorm_dbfs, -31);
    EXPECT_EQ(header.bit_rate_kbps, 192);
}

// 真实码流的固定向量 —— 用来打破「测试和解析器共用同一个错误假设」。
//
// 背景：bsmod 是 3 位（A/52 §5.4.2.2），曾经被按 5 位读，acmod 起整体偏 2 位。
// 上面的用例都是 BitWriter 手工拼的，拼的时候也写了 5 位，所以两边一起错、测试一直绿。
// 直到拿真实素材比对 ffprobe 才暴露：两条 AC-3 都被少数了 2 个声道。
//
// 下面两段字节直接从文件里抠出来（首帧前 12 字节），期望值以 ATSC A/52 位布局为准，
// 并与 ffprobe 的 channels 一致。改这两条断言等于改「外部事实」，必须先确认规范。
TEST(AudioBitstreamParserTest, Ac3RealStreamVectorsMatchSpec) {
    // dvd.mpeg 主音轨（448 kbps 5.1，ffprobe: channels=6, 5.1(side)）
    // 位 45..47 = 000 → bsmod=0(CM)；位 48..50 = 111 → acmod=7(3/2)；
    // cmixlev/surmixlev 各 2 位 0，位 55 = 1 → lfeon；dialnorm 27。
    const uint8_t five_one[] = {0x0b, 0x77, 0xcc, 0xfe, 0x1e, 0x40, 0xe1, 0xdc, 0x3c, 0xc0, 0x3f, 0x1f};
    Ac3Header a;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(five_one, sizeof(five_one), false, a));
    EXPECT_EQ(a.bsid, 8);
    EXPECT_EQ(a.bsmod, 0);
    EXPECT_EQ(a.acmod, 7);
    EXPECT_TRUE(a.lfeon);
    EXPECT_EQ(a.channels, 6);
    EXPECT_EQ(a.sample_rate, 48000);
    EXPECT_EQ(a.frame_size_bytes, 1792);
    EXPECT_EQ(a.bit_rate_kbps, 448);

    // fate-suite monsters_inc_2.0_192_small.ac3（ffprobe: channels=2, stereo）
    // 位 48..50 = 010 → acmod=2(2/0)；dsurmod 位 51..52；位 53 = 0 → 无 LFE。
    // 按旧的 5 位读法这里会得到 acmod=1（单声道），即"容器 2 / 位流 1"的假不一致。
    const uint8_t stereo[] = {0x0b, 0x77, 0xaa, 0x05, 0x14, 0x40, 0x4b, 0x71, 0x07, 0x2e, 0x0e, 0x41};
    Ac3Header b;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(stereo, sizeof(stereo), false, b));
    EXPECT_EQ(b.bsid, 8);
    EXPECT_EQ(b.bsmod, 0);
    EXPECT_EQ(b.acmod, 2);
    EXPECT_FALSE(b.lfeon);
    EXPECT_EQ(b.channels, 2);
    EXPECT_EQ(b.frame_size_bytes, 768);
    EXPECT_EQ(b.bit_rate_kbps, 192);
}

TEST(AudioBitstreamParserTest, Eac3IndependentSubstream) {
    BitWriter w;
    w.Put(0x0B77, 16);
    w.Put(0, 2);    // strmtyp = 0（独立子流）
    w.Put(0, 3);    // substreamid
    w.Put(159, 11); // frmsiz -> (159+1)*2 = 320 字节
    w.Put(0, 2);    // fscod = 0 -> 48 kHz
    w.Put(3, 2);    // numblkscod = 3 -> 6 blocks -> 1536 样本
    w.Put(7, 3);    // acmod
    w.Put(1, 1);    // lfeon
    w.Put(16, 5);   // bsid = 16（E-AC-3）
    w.Put(27, 5);   // dialnorm
    w.Put(0, 1);    // compre
    w.Align();

    Ac3Header header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(w.bytes().data(), w.bytes().size(), true, header));
    EXPECT_TRUE(header.eac3);
    EXPECT_EQ(header.strmtyp, 0);
    EXPECT_EQ(header.frame_size_bytes, 320);
    EXPECT_EQ(header.num_blocks, 6);
    EXPECT_EQ(header.frame_samples, 1536);
    EXPECT_EQ(header.bit_rate_kbps, 80);
    EXPECT_EQ(header.channels, 6);
    EXPECT_EQ(header.dialnorm_dbfs, -27);
    EXPECT_FALSE(header.has_chanmap);
}

TEST(AudioBitstreamParserTest, Eac3DependentSubstreamChanmap) {
    BitWriter w;
    w.Put(0x0B77, 16);
    w.Put(1, 2);       // strmtyp = 1（从属子流）
    w.Put(1, 3);       // substreamid = 1
    w.Put(99, 11);     // frmsiz -> 200 字节
    w.Put(0, 2);       // fscod
    w.Put(3, 2);       // numblkscod = 3
    w.Put(7, 3);       // acmod（从属子流本体的 acmod，不参与节目布局）
    w.Put(0, 1);       // lfeon
    w.Put(16, 5);      // bsid
    w.Put(27, 5);      // dialnorm
    w.Put(0, 1);       // compre
    w.Put(1, 1);       // chanmape
    w.Put(0x000C, 16); // chanmap：bit2/bit3 -> 2 个声道
    w.Align();

    Ac3Header header;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(w.bytes().data(), w.bytes().size(), true, header));
    EXPECT_EQ(header.strmtyp, 1);
    EXPECT_EQ(header.substreamid, 1);
    EXPECT_TRUE(header.has_chanmap);
    EXPECT_EQ(header.chanmap_channels, 2);
    EXPECT_EQ(header.chanmap, 0x000C);
}

TEST(AudioBitstreamParserTest, JocMarkerIsOnlyAHeuristic) {
    // 判定方式是在载荷前 96 字节里搜 ASCII "joc"，不是按扩展语法定位 addbsi 字段。
    // 所以：普通载荷里插进这三个字节，结果就会从"非 Atmos"变成"Atmos"。
    // 这条测试钉住的正是这个局限 —— 命中必须带 atmos_heuristic，不能当确定结论。
    BitWriter plain_writer;
    plain_writer.Put(0x0B77, 16);
    plain_writer.Put(0, 2); // strmtyp = 0
    plain_writer.Put(0, 3);
    plain_writer.Put(159, 11); // frmsiz -> 320 字节
    plain_writer.Put(0, 2);    // fscod = 0 -> 48 kHz
    plain_writer.Put(3, 2);    // numblkscod
    plain_writer.Put(7, 3);    // acmod
    plain_writer.Put(1, 1);    // lfeon
    plain_writer.Put(16, 5);   // bsid = 16
    plain_writer.Put(27, 5);   // dialnorm
    plain_writer.Put(0, 1);    // compre
    plain_writer.Align();

    Ac3Header plain;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(plain_writer.bytes().data(), plain_writer.bytes().size(), true, plain));
    EXPECT_FALSE(plain.atmos_joc);
    EXPECT_FALSE(plain.atmos_heuristic);

    // 在普通载荷位置塞进 "joc"：命中，但只能算线索
    std::vector<uint8_t> marked = plain_writer.bytes();
    marked.push_back(static_cast<uint8_t>('j'));
    marked.push_back(static_cast<uint8_t>('o'));
    marked.push_back(static_cast<uint8_t>('c'));
    marked.push_back(4);
    Ac3Header heuristic;
    ASSERT_TRUE(AudioBitstreamParser::ParseAc3(marked.data(), marked.size(), true, heuristic));
    EXPECT_TRUE(heuristic.atmos_joc);
    EXPECT_TRUE(heuristic.atmos_heuristic) << "子串命中的判定必须标成启发式";
}

TEST(AudioBitstreamParserTest, Ac3RejectsBadSync) {
    const uint8_t data[8] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    Ac3Header header;
    EXPECT_FALSE(AudioBitstreamParser::ParseAc3(data, sizeof(data), false, header));
    EXPECT_FALSE(AudioBitstreamParser::ParseAc3(nullptr, 0, false, header));
}

// ---------------------------------------------------------------------------
// Opus
// ---------------------------------------------------------------------------

TEST(AudioBitstreamParserTest, OpusHeadWithMagic) {
    std::vector<uint8_t> data;
    const char magic[8] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'};
    data.insert(data.end(), magic, magic + 8);
    data.push_back(1);    // version
    data.push_back(2);    // channels
    data.push_back(0x38); // pre-skip = 312 (0x0138, little endian)
    data.push_back(0x01);
    const uint8_t rate[4] = {0x80, 0xBB, 0x00, 0x00}; // 48000 LE
    data.insert(data.end(), rate, rate + 4);
    data.push_back(0x00); // output gain = -256 Q7.8 = -1.0 dB
    data.push_back(0xFF);
    data.push_back(0); // mapping family 0

    OpusHead head;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusHead(data.data(), data.size(), head));
    EXPECT_EQ(head.version, 1);
    EXPECT_EQ(head.channels, 2);
    EXPECT_EQ(head.pre_skip, 312);
    EXPECT_EQ(head.input_sample_rate, 48000);
    EXPECT_EQ(head.output_gain_q8, -256);
    EXPECT_EQ(head.mapping_family, 0);
}

TEST(AudioBitstreamParserTest, OpusDopsIsBigEndian) {
    // MP4 的 dOps（ISO/IEC 14496-3）是**大端**，且没有 "OpusHead" magic。
    // 旧实现只切了 offset、字节序仍按小端读 → pre_skip=14337（应 312）、
    // input_sample_rate 读成负数。偏移和字节序必须在同一个分支里一起决定。
    const std::vector<uint8_t> data = {
        0,                            // Version
        6,                            // OutputChannelCount
        0x01, 0x38,                   // PreSkip = 312（大端）
        0x00, 0x00, 0xBB, 0x80,       // InputSampleRate = 48000（大端）
        0xFF, 0x00,                   // OutputGain = -256 (Q7.8)
        1,                            // ChannelMappingFamily = 1
        2,    1,                      // StreamCount / CoupledCount
        0,    1,    2,    3,    4, 5, // ChannelMapping
    };
    OpusHead head;
    ASSERT_TRUE(AudioBitstreamParser::ParseDOps(data.data(), data.size(), head));
    EXPECT_TRUE(head.big_endian);
    EXPECT_EQ(head.channels, 6);
    EXPECT_EQ(head.pre_skip, 312);
    EXPECT_EQ(head.input_sample_rate, 48000);
    EXPECT_EQ(head.output_gain_q8, -256);
    EXPECT_EQ(head.mapping_family, 1);
    EXPECT_EQ(head.stream_count, 2);
    EXPECT_EQ(head.coupled_count, 1);

    // 自动判定入口（按有没有 magic 决定 offset 与字节序）也要给出同样的值
    OpusHead auto_head;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusHead(data.data(), data.size(), auto_head));
    EXPECT_EQ(auto_head.pre_skip, 312);
    EXPECT_EQ(auto_head.input_sample_rate, 48000);
}

TEST(AudioBitstreamParserTest, MinimalDops11BytesIsAccepted) {
    // 合法最小 dOps 正好 11 字节（mapping_family = 0 时没有映射表）。
    // 旧实现按 size < 19 直接拒绝，把合法的 MP4 Opus 配置整个丢掉。
    const std::vector<uint8_t> data = {0, 2, 0x01, 0x38, 0x00, 0x00, 0xBB, 0x80, 0x00, 0x00, 0x00};
    OpusHead head;
    ASSERT_TRUE(AudioBitstreamParser::ParseDOps(data.data(), data.size(), head));
    EXPECT_EQ(head.channels, 2);
    EXPECT_EQ(head.pre_skip, 312);
    EXPECT_EQ(head.input_sample_rate, 48000);

    // 10 字节就不够了
    EXPECT_FALSE(AudioBitstreamParser::ParseDOps(data.data(), data.size() - 1, head));
}

TEST(AudioBitstreamParserTest, OpusTocHybridFullband20ms) {
    // config 15 = Hybrid / FB / 20 ms；stereo=0；code 0 -> 1 帧
    const uint8_t data[3] = {0x78, 0x00, 0x00};
    OpusToc toc;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(data, sizeof(data), toc));
    EXPECT_EQ(toc.config, 15);
    EXPECT_EQ(toc.mode, 1);
    EXPECT_EQ(toc.bandwidth, 4);
    EXPECT_DOUBLE_EQ(toc.frame_duration_ms, 20.0);
    EXPECT_FALSE(toc.stereo);
    EXPECT_EQ(toc.frame_count, 1);
    EXPECT_EQ(toc.channels, 1);
}

TEST(AudioBitstreamParserTest, OpusTocCeltFramesAndStereo) {
    // config 31 = CELT / FB / 20 ms；stereo=1；code 3 -> 第二字节低 6 位给帧数
    const uint8_t data[4] = {0xFF, 0x03, 0x5A, 0x00};
    OpusToc toc;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(data, sizeof(data), toc));
    EXPECT_EQ(toc.mode, 2);
    EXPECT_EQ(toc.bandwidth, 4);
    EXPECT_TRUE(toc.stereo);
    EXPECT_EQ(toc.channels, 2);
    EXPECT_EQ(toc.frame_count, 3);
}

TEST(AudioBitstreamParserTest, OpusTocRejectsOverlongAndMissingLengthBytes) {
    // 1) 60 ms × 3 帧 = 180 ms > 上限 120 ms（RFC 6716 §3.2.5）→ 必须拒绝。
    //    config 3 = SILK/WB/60ms，code 3 + 第二字节 M=3。
    const uint8_t overlong[3] = {static_cast<uint8_t>((3 << 3) | 0x03), 0x03, 0x00};
    OpusToc toc;
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(overlong, sizeof(overlong), toc));

    // 2) code 1（两帧等长 CBR）但只有 1 字节：连载荷都没有 → 拒绝。
    const uint8_t short_cbr[1] = {static_cast<uint8_t>((3 << 3) | 0x01)};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(short_cbr, sizeof(short_cbr), toc));

    // 3) code 1 的载荷是 1 字节（奇数）：切不出两帧等长 → 拒绝。
    const uint8_t odd_cbr[2] = {static_cast<uint8_t>((3 << 3) | 0x01), 0x00};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(odd_cbr, sizeof(odd_cbr), toc));

    // 4) 载荷 2 字节（各 1 字节）就合法：60ms × 2 = 120ms 正好在上限
    const uint8_t cbr[3] = {static_cast<uint8_t>((3 << 3) | 0x01), 0x5A, 0x5B};
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(cbr, sizeof(cbr), toc));
    EXPECT_EQ(toc.frame_count, 2);
    EXPECT_FALSE(toc.vbr);
    EXPECT_EQ(toc.first_frame_bytes, 1);
}

// code 1 是"两帧等长、没有额外字节"—— 第一个载荷字节**不是** vbr 标志。
// 旧实现按 code 3 的布局去读 data[1] 的最高位，于是 0x80 这种普通载荷被标成 vbr。
TEST(AudioBitstreamParserTest, OpusTocCode1IsNotVbr) {
    const uint8_t data[3] = {0x81, 0x80, 0x00};
    OpusToc toc;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(data, sizeof(data), toc));
    EXPECT_EQ(toc.frame_count_code, 1);
    EXPECT_EQ(toc.frame_count, 2);
    EXPECT_FALSE(toc.vbr);
    EXPECT_EQ(toc.first_frame_bytes, 1);
    EXPECT_EQ(toc.payload_offset, 1); // 没有长度字段，载荷从第 2 字节开始
}

// code 2 是"两帧不等长"，紧跟一个 1~2 字节的长度字段；缺了它就不是合法包。
TEST(AudioBitstreamParserTest, OpusTocCode2ReadsFirstFrameLength) {
    // TOC=0x82（config 16, stereo=0, code 2）+ 长度字段 0x02 + 载荷 2+3 字节
    const uint8_t data[6] = {0x82, 0x02, 0xAA, 0xBB, 0xCC, 0xDD};
    OpusToc toc;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(data, sizeof(data), toc));
    EXPECT_EQ(toc.frame_count_code, 2);
    EXPECT_EQ(toc.frame_count, 2);
    EXPECT_FALSE(toc.vbr);
    EXPECT_EQ(toc.first_frame_bytes, 2);
    EXPECT_EQ(toc.payload_offset, 2); // 跳过 1 字节长度字段

    // 两字节长度编码：b0 >= 252 → len = 4*b1 + b0
    std::vector<uint8_t> wide = {0x82, 252, 1};
    wide.resize(3 + 4u * 1u + 252u + 4, 0x5A); // 第一帧 256 字节 + 第二帧 4 字节
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(wide.data(), wide.size(), toc));
    EXPECT_EQ(toc.first_frame_bytes, 256);
    EXPECT_EQ(toc.payload_offset, 3);
}

TEST(AudioBitstreamParserTest, OpusTocCode2RejectsBrokenLengthField) {
    OpusToc toc;

    // 只有 TOC，长度字段整个缺失
    const uint8_t only_toc[1] = {0x82};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(only_toc, sizeof(only_toc), toc));

    // 有长度字段但没有载荷
    const uint8_t no_payload[2] = {0x82, 0x00};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(no_payload, sizeof(no_payload), toc));

    // 两字节长度编码但第二个字节缺失
    const uint8_t truncated_len[2] = {0x82, 252};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(truncated_len, sizeof(truncated_len), toc));

    // 声明的第一帧长度 >= 剩余载荷（第二帧为空）
    const uint8_t overrun[3] = {0x82, 0x05, 0xAA};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(overrun, sizeof(overrun), toc));

    // 第一帧长度 0：不是合法的双帧包
    const uint8_t zero_len[3] = {0x82, 0x00, 0xAA};
    EXPECT_FALSE(AudioBitstreamParser::ParseOpusToc(zero_len, sizeof(zero_len), toc));
}

TEST(AudioBitstreamParserTest, OpusTocReadsVbrAndPaddingFlags) {
    // code 3 + vbr=1 + padding=1 + M=1 → 1 帧、两个标志都置位
    const uint8_t data[3] = {static_cast<uint8_t>((31 << 3) | 0x03), 0xC1, 0x00};
    OpusToc toc;
    ASSERT_TRUE(AudioBitstreamParser::ParseOpusToc(data, sizeof(data), toc));
    EXPECT_TRUE(toc.vbr);
    EXPECT_TRUE(toc.padding);
    EXPECT_EQ(toc.frame_count, 1);
}

// ---------------------------------------------------------------------------
// AAC AudioSpecificConfig
// ---------------------------------------------------------------------------

TEST(AudioBitstreamParserTest, AacAscLcStereo48k) {
    // AOT=2 / sf_index=3 (48k) / channel_config=2
    const uint8_t asc[2] = {0x11, 0x90};
    AacAudioSpecificConfig config;
    ASSERT_TRUE(AudioBitstreamParser::ParseAacAudioSpecificConfig(asc, sizeof(asc), config));
    EXPECT_EQ(config.audio_object_type, 2);
    EXPECT_EQ(config.sample_rate, 48000);
    EXPECT_EQ(config.channels, 2);
    EXPECT_FALSE(config.sbr);
    EXPECT_FALSE(config.ps);
}

TEST(AudioBitstreamParserTest, AacAscHeAacReportsSbrRate) {
    // AOT=5 (SBR) / 基础 22050 / stereo / 扩展采样率 44100
    const uint8_t asc[3] = {0x2B, 0x92, 0x40};
    AacAudioSpecificConfig config;
    ASSERT_TRUE(AudioBitstreamParser::ParseAacAudioSpecificConfig(asc, sizeof(asc), config));
    EXPECT_EQ(config.audio_object_type, 5);
    EXPECT_TRUE(config.sbr);
    EXPECT_FALSE(config.ps);
    EXPECT_EQ(config.extension_sample_rate, 44100);
    // 有 SBR 时对外声明的采样率必须取扩展采样率，否则会比容器小一半
    EXPECT_EQ(config.sample_rate, 44100);
}

TEST(AudioBitstreamParserTest, AacAscRejectsEmpty) {
    AacAudioSpecificConfig config;
    EXPECT_FALSE(AudioBitstreamParser::ParseAacAudioSpecificConfig(nullptr, 0, config));
    EXPECT_FALSE(config.valid);
}

// ---------------------------------------------------------------------------
// 查表函数（UI 与规则共用，错一格整页展示就错）
// ---------------------------------------------------------------------------

TEST(AudioBitstreamParserTest, LookupTables) {
    EXPECT_EQ(AudioBitstreamParser::AacSampleRateFromIndex(0), 96000);
    EXPECT_EQ(AudioBitstreamParser::AacSampleRateFromIndex(4), 44100);
    EXPECT_EQ(AudioBitstreamParser::AacSampleRateFromIndex(13), 0); // 保留值
    EXPECT_EQ(AudioBitstreamParser::AacSampleRateFromIndex(99), 0);

    EXPECT_EQ(AudioBitstreamParser::AacChannelsFromConfig(0), 0); // PCE 定义
    EXPECT_EQ(AudioBitstreamParser::AacChannelsFromConfig(1), 1);
    EXPECT_EQ(AudioBitstreamParser::AacChannelsFromConfig(7), 8);

    EXPECT_EQ(AudioBitstreamParser::Ac3FrameSizeBytes(0, 0), 128); // 64 words
    EXPECT_EQ(AudioBitstreamParser::Ac3FrameSizeBytes(0, 10), 320);
    EXPECT_EQ(AudioBitstreamParser::Ac3FrameSizeBytes(1, 37), 2788); // 1394 words @44.1k
    EXPECT_EQ(AudioBitstreamParser::Ac3FrameSizeBytes(3, 0), 0);     // fscod 保留值
}

} // namespace
