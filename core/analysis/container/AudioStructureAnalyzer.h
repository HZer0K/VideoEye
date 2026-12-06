#pragma once

// 纯音频容器的文件级结构解析（WAV / FLAC / MPEG Audio / AIFF / CAF）。
//
// 为什么单独有这一组解析器
// ------------------------
// 这五种格式以前在解析层都只有一个去处：FFmpeg 通用分析。用户点开「文件结构」
// 只能看到一行综合信息，看不到 WAV 的 fmt/data 块、FLAC 的元数据块、MP3 的 ID3
// 标签与帧序列、AIFF 的 COMM/SSND、CAF 的 desc/info —— 而 MediaInfo 对它们全都有
// 逐块结构。这里把它们补成和 AVI/OGG 同一水平的「块/帧级」解析。
//
// 依赖红线：本文件与实现只吃 domain / detail（SeqFileReader、文本工具）/
// infrastructure（取消、日志），不 include Qt 与 FFmpeg，因此和 AVI/OGG 等
// 解析器一起编进 VideoEyeAnalysisPackage 叶子库。

#include <atomic>
#include <string>

#include "core/domain/model/ContainerStructureInfo.h"

namespace videoeye {

class AudioStructureAnalyzer {
public:
    // cancel：可选的取消标志（nullptr = 不关心取消）。被取消时返回 false 并写
    //         error_message="已取消"；调用方（ContainerStructureAnalyzer）必须
    //         把它当成"取消"而不是"失败后回退 FFmpeg"。

    /// RIFF/WAVE（含 RF64 / BW64 变体）：fmt / data / ds64 / fact / LIST INFO / bext。
    static bool AnalyzeWave(const std::string& file_path, model::ContainerStructureResult& result,
                            const std::atomic<bool>* cancel = nullptr);

    /// 原生 FLAC："fLaC" + STREAMINFO / VORBIS_COMMENT / PICTURE 等元数据块。
    static bool AnalyzeFlac(const std::string& file_path, model::ContainerStructureResult& result,
                            const std::atomic<bool>* cancel = nullptr);

    /// MP1/MP2/MP3 裸流：ID3v2 标签 + 连续 MPEG 音频帧（含 Xing/Info/VBRI）+ ID3v1。
    static bool AnalyzeMpegAudio(const std::string& file_path, model::ContainerStructureResult& result,
                                 const std::atomic<bool>* cancel = nullptr);

    /// IFF/AIFF 与 AIFC：FORM + COMM / SSND / NAME / AUTH 等块。
    static bool AnalyzeAiff(const std::string& file_path, model::ContainerStructureResult& result,
                            const std::atomic<bool>* cancel = nullptr);

    /// Apple Core Audio Format：caff + desc / data / info / pakt 等块。
    static bool AnalyzeCaf(const std::string& file_path, model::ContainerStructureResult& result,
                           const std::atomic<bool>* cancel = nullptr);
};

} // namespace videoeye
