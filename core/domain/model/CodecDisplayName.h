#pragma once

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

} // namespace model
} // namespace videoeye
