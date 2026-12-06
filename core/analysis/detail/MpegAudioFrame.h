#pragma once

// MPEG 音频帧头（MP1/MP2/MP3）的容器层解析。
//
// 为什么是 header-only
// --------------------
// 两处需要它，而且分属不同链接目标：
//   * AudioStructureAnalyzer（VideoEyeAnalysisPackage）：结构页的帧定界与摘要；
//   * FormatDetector（VideoEyeAnalysis，另有 4 个单测直接编译它）：
//     魔数探测必须和解析器用同一套帧头判据，否则会出现"探测器认、解析器不认"。
// 放进头文件后，FormatDetector.cpp 不必为了一个探测函数去链整个 Package 库。
//
// 与 core/analysis/codec/AudioBitstreamParser 的分工：那边是 QC 级逐帧字段解析
// （属于 codec 叶子库，链 FFmpeg avcodec），这边只做容器结构层的帧定界；
// 两边的帧长公式保持一致（ISO 11172-3 / 13818-3）。

#include <cstddef>
#include <cstdint>
#include <string>

namespace videoeye {

struct MpegAudioFrame {
    int mpeg_version = 1; // 1 / 2 / 25
    int layer = 3;
    int bitrate_kbps = 0;
    int sample_rate = 0;
    int channels = 2;
    int channel_mode = 0;
    int samples_per_frame = 0;
    int frame_bytes = 0;
    bool crc_present = false;
    bool padding = false;
};

inline int MpegAudioBitrateKbps(int version, int layer, int index) {
    static const int kV1L1[15] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448};
    static const int kV1L2[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384};
    static const int kV1L3[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int kV2L1[15] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256};
    static const int kV2L23[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    if (index < 0 || index > 14)
        return 0;
    if (version == 1) {
        if (layer == 1)
            return kV1L1[index];
        if (layer == 2)
            return kV1L2[index];
        return kV1L3[index];
    }
    if (layer == 1)
        return kV2L1[index];
    return kV2L23[index];
}

inline int MpegAudioSampleRate(int version, int index) {
    static const int kV1[3] = {44100, 48000, 32000};
    static const int kV2[3] = {22050, 24000, 16000};
    static const int kV25[3] = {11025, 12000, 8000};
    if (index < 0 || index > 2)
        return 0;
    if (version == 1)
        return kV1[index];
    if (version == 2)
        return kV2[index];
    return kV25[index];
}

inline int MpegAudioSamplesPerFrame(int version, int layer) {
    if (layer == 1)
        return 384;
    if (layer == 2)
        return 1152;
    return version == 1 ? 1152 : 576;
}

// 只读 4 字节帧头；frame_bytes 可能超过 data 长度（调用方负责与文件长度对账）。
inline bool ParseMpegAudioFrameHeader(const char* data, size_t size, MpegAudioFrame& out) {
    if (data == nullptr || size < 4)
        return false;
    const auto* p = reinterpret_cast<const unsigned char*>(data);
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
        return false;
    const int version_bits = (p[1] >> 3) & 0x03;
    const int layer_bits = (p[1] >> 1) & 0x03;
    // version_bits == 1 是保留值；layer_bits == 0 是保留值（ADTS 的 layer 位恰好是 0，
    // 所以这条同时把裸 AAC 挡在外面）。
    if (version_bits == 1 || layer_bits == 0)
        return false;
    const int bitrate_index = (p[2] >> 4) & 0x0F;
    const int sr_index = (p[2] >> 2) & 0x03;
    if (sr_index == 3)
        return false;
    const int version = version_bits == 3 ? 1 : (version_bits == 2 ? 2 : 25);
    const int layer = 4 - layer_bits;
    const int bitrate = MpegAudioBitrateKbps(version, layer, bitrate_index);
    // free format（index 0）无法定界，不属于"可解析的结构"。
    if (bitrate_index == 0 || bitrate_index == 15 || bitrate <= 0)
        return false;
    const int sample_rate = MpegAudioSampleRate(version, sr_index);
    if (sample_rate <= 0)
        return false;

    out = MpegAudioFrame();
    out.mpeg_version = version;
    out.layer = layer;
    out.bitrate_kbps = bitrate;
    out.sample_rate = sample_rate;
    out.channel_mode = (p[3] >> 6) & 0x03;
    out.channels = (out.channel_mode == 3) ? 1 : 2;
    out.crc_present = (p[1] & 0x01) == 0;
    out.padding = ((p[2] >> 1) & 0x01) != 0;
    out.samples_per_frame = MpegAudioSamplesPerFrame(out.mpeg_version, out.layer);

    const double bps = static_cast<double>(bitrate) * 1000.0;
    const double sr = static_cast<double>(sample_rate);
    int frame_bytes = 0;
    if (out.layer == 1)
        frame_bytes = static_cast<int>((12.0 * bps / sr + (out.padding ? 1.0 : 0.0)) * 4.0);
    else if (out.layer == 3 && out.mpeg_version != 1)
        frame_bytes = static_cast<int>(72.0 * bps / sr) + (out.padding ? 1 : 0);
    else
        frame_bytes = static_cast<int>(144.0 * bps / sr) + (out.padding ? 1 : 0);
    if (frame_bytes <= 4)
        return false;
    out.frame_bytes = frame_bytes;
    return true;
}

inline int MpegSideInfoBytes(int version, int channels) {
    if (version == 1)
        return channels == 1 ? 17 : 32;
    return channels == 1 ? 9 : 17;
}

// ID3v2 的 syncsafe 32 位（每字节只用低 7 位）
inline uint32_t SyncSafe32(const std::string& d, size_t o) {
    if (o + 4 > d.size())
        return 0;
    return (static_cast<uint32_t>(static_cast<unsigned char>(d[o]) & 0x7F) << 21) |
           (static_cast<uint32_t>(static_cast<unsigned char>(d[o + 1]) & 0x7F) << 14) |
           (static_cast<uint32_t>(static_cast<unsigned char>(d[o + 2]) & 0x7F) << 7) |
           static_cast<uint32_t>(static_cast<unsigned char>(d[o + 3]) & 0x7F);
}

// MPEG 音频魔数探测：跳过 ID3v2 标签后的第一个 4 字节是否为合法帧头。
// ADTS（layer 位为 0）会被排除，不会把裸 AAC 误判成 MP3。
// 标签长度超出嗅探窗口时返回 false —— 交给扩展名兜底，绝不猜。
inline bool ProbeMpegAudioStream(const std::string& head) {
    if (head.size() < 4)
        return false;
    size_t off = 0;
    int tags = 0;
    while (tags < 4 && off + 10 <= head.size() && head.compare(off, 3, "ID3") == 0) {
        const uint32_t tag_size = SyncSafe32(head, off + 6);
        if (tag_size == 0)
            return false;
        off += 10 + static_cast<size_t>(tag_size);
        if (off + 4 > head.size())
            return false;
        ++tags;
    }
    if (off + 4 > head.size())
        return false;
    MpegAudioFrame frame;
    return ParseMpegAudioFrameHeader(head.data() + off, head.size() - off, frame);
}

} // namespace videoeye
