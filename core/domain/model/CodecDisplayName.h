#pragma once

#include <cstdio>
#include <string>

namespace videoeye {
namespace model {

// FFmpeg 的编码短名（avcodec_descriptor_get()->name）大多数够用，但少数会误导：
//   * AV_CODEC_ID_FLV1 的短名是 "flv1"，读起来像 FLV 容器名，实际编码是
//     Sorenson Spark（FLV 承载体里的 H.263 变体）。MediaInfo 的口径就是
//     "Sorenson Spark"，这里对齐，避免首页摘要 / 媒体信息 / QC 报告里
//     把视频编码显示成 FLV。
//
// 返回空串表示"没有更合适的名字"，调用方继续沿用 FFmpeg 的短名。
// 入参是裸 codec id：domain 层不 include FFmpeg 头（见 scripts/check_layering.py），
// 与 MacroblockInfo.h 里 CodecType::kFlv1 的硬编码同口径。
inline std::string PreferredCodecName(int codec_id) {
    // AV_CODEC_ID_FLV1 = 21
    if (codec_id == 21)
        return "Sorenson Spark";
    return std::string();
}

// AVCodecParameters::codec_tag 在 RIFF/WAVE、MPEG-TS 这类容器里放的是 16 位数值 tag
// （MP3 = 0x0055、AC-3 = 0x2000、TS stream_type = 0x1B），并不是 FourCC。
// 直接按 FourCC 逐字节渲染会得到 "U[0][0][0]" 这种乱码；数值 tag 按十六进制输出，
// 与 MediaInfo 的 "Codec ID" 口径一致（55 / 2000 / 1B）。
// 入参是裸 tag：domain 层不 include FFmpeg 头（见 scripts/check_layering.py）。
inline std::string CodecTagText(unsigned int tag) {
    if (tag == 0)
        return std::string();
    std::string fourcc;
    fourcc.reserve(4);
    for (int i = 0; i < 4; ++i) {
        const unsigned int c = (tag >> (8 * i)) & 0xFF;
        if (c < 0x20 || c > 0x7E) {
            char buf[16] = {0};
            std::snprintf(buf, sizeof(buf), "%X", tag);
            return buf;
        }
        fourcc.push_back(static_cast<char>(c));
    }
    return fourcc;
}

} // namespace model
} // namespace videoeye
