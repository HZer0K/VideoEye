#include "core/qc/QcRuleEngineInternal.h"

#include <algorithm>
#include <string>

namespace videoeye {
namespace qc {
namespace detail {

namespace {

uint64_t AbsDiff(uint64_t a, uint64_t b) {
    return a > b ? a - b : b - a;
}

std::string Num(uint64_t value) {
    return std::to_string(value);
}

} // namespace

// WAV / RIFF-WAVE（container.wav.*）。
//
// 事实来自 WavStructureAnalyzer 的块级扫描：fmt / data / ds64 / fact 的结构关系，
// 与 FFmpeg 能否打开无关。RIFF 的块链很宽松，FFmpeg 会尽量容忍缺块与错位，
// 但"能播"不等于"结构完整"：缺 fmt 的解码器只能靠猜参数，data 不对齐说明文件
// 被裁剪过。共同前提：wav.analyzed 为假时不报。
std::vector<model::DiagnosticIssue>
CheckWavContainerRules(const model::QcRule& rule, const model::AnalysisResult& result, const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;
    const model::WavDiagnostics& wav = result.container_diagnostics.wav;
    if (!wav.analyzed)
        return issues;

    if (rule.id == "container.wav.riff_size_exceeds_file") {
        if (wav.riff_size_exceeds_file) {
            issues.push_back(make_issue(1.0, "顶级 RIFF 声明的长度超过文件实际大小，文件被截断"
                                             "（录制中断 / 下载不全），末尾的音频数据不完整。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.missing_fmt") {
        if (!wav.has_fmt) {
            issues.push_back(make_issue(1.0, "没有 fmt 块（或 fmt 块长度不足 16 字节），"
                                             "无法从容器得到编码、声道、采样率与位深。"
                                             "解码器只能按经验猜参数，听起来可能正常，但采样率/位深判断不可信。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.missing_data") {
        if (!wav.has_data || wav.data_bytes == 0) {
            issues.push_back(make_issue(1.0, "没有 data 块或 data 块长度为 0：文件里只有头/元数据，"
                                             "没有任何可播放的音频采样。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.invalid_fmt") {
        if (wav.has_fmt && !wav.fmt_valid) {
            issues.push_back(make_issue(1.0, "fmt 块存在但字段不可用（格式标签 " + Num(wav.audio_format) + " / 声道 " +
                                                 Num(wav.channels) + " / 采样率 " + Num(wav.sample_rate) +
                                                 "）。解码器无法建立正确的音频参数。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.data_not_block_aligned") {
        // 只要求 blockAlign 有值：fmt 其它字段坏掉时，数据对齐仍然是可判定的事实。
        if (wav.block_align > 0 && wav.data_bytes > 0 && (wav.data_bytes % wav.block_align) != 0) {
            const uint64_t remainder = wav.data_bytes % wav.block_align;
            issues.push_back(make_issue(static_cast<double>(remainder),
                                        "data 块长度 " + Num(wav.data_bytes) + " 字节不是 blockAlign（" +
                                            Num(wav.block_align) + "）的整数倍，末尾多出 " + Num(remainder) +
                                            " 字节。通常是文件被裁剪、或复用器按错误的对齐写出。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.rf64_missing_ds64") {
        if (wav.is_rf64 && !wav.has_ds64) {
            issues.push_back(make_issue(1.0, "文件是 RF64/BW64（超过 4 GB 的 WAV 变体），"
                                             "但没有 ds64 块。超过 4 GB 的真实长度与采样数无法解析，"
                                             "按 32 位长度读取会截断音频。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.truncated_chunks") {
        const double count = static_cast<double>(wav.truncated_chunks);
        if (Triggered(rule, count)) {
            issues.push_back(make_issue(count, "有 " + FormatValue(count, 0) +
                                                   " 个 RIFF 块声明的长度越过文件末尾，块数据不完整。"
                                                   "通常只影响末尾，但被截断处之后的块都不可信。"));
        }
        return issues;
    }

    if (rule.id == "container.wav.scan_incomplete") {
        if (!wav.scan_complete) {
            issues.push_back(make_issue(1.0, "块数达到防御性上限，体检提前结束；"
                                             "截断/对齐等结论只代表已扫描的块。"));
        }
        return issues;
    }

    return issues;
}

// 原生 FLAC（container.flac.*）。
//
// FLAC 的元数据块链很短，问题集中在两处：块长度越过文件末尾（截断），
// 以及 STREAMINFO 没写全（流式编码/工具改写）。共同前提：flac.analyzed。
std::vector<model::DiagnosticIssue> CheckFlacContainerRules(const model::QcRule& rule,
                                                            const model::AnalysisResult& result,
                                                            const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;
    const model::FlacDiagnostics& flac = result.container_diagnostics.flac;
    if (!flac.analyzed)
        return issues;

    if (rule.id == "container.flac.metadata_truncated") {
        if (flac.truncated) {
            issues.push_back(make_issue(1.0, "有元数据块声明的长度越过文件末尾，文件被截断"
                                             "（或元数据块长度写坏），该块及其后的解析不可信。"));
        }
        return issues;
    }

    if (rule.id == "container.flac.md5_missing") {
        if (flac.streaminfo_md5_zero) {
            issues.push_back(make_issue(1.0, "STREAMINFO 的 16 字节 MD5 全为 0：编码器没有写入"
                                             "音频数据校验和。播放不受影响，但无法用 MD5 校验解码后的采样"
                                             "是否与编码时一致，交付链路少了一道完整性依据。"));
        }
        return issues;
    }

    if (rule.id == "container.flac.block_size_invalid") {
        if (flac.has_streaminfo && (flac.min_block == 0 || flac.max_block == 0 || flac.min_block > flac.max_block)) {
            issues.push_back(make_issue(1.0, "STREAMINFO 的块大小字段无效（min=" + Num(flac.min_block) +
                                                 "，max=" + Num(flac.max_block) +
                                                 "）。块大小是逐帧解码的单位，无效值会让解码器行为不可预期。"));
        }
        return issues;
    }

    if (rule.id == "container.flac.total_samples_zero") {
        if (flac.has_streaminfo && flac.total_samples == 0) {
            issues.push_back(make_issue(1.0, "STREAMINFO 的总样本数为 0，时长未知。"
                                             "播放器只能靠扫描或按码率估算，进度条与 seek 会不准；"
                                             "常见于流式写入后没有回填长度的文件。"));
        }
        return issues;
    }

    if (rule.id == "container.flac.scan_incomplete") {
        if (!flac.scan_complete) {
            issues.push_back(make_issue(1.0, "元数据块达到上限或中途被截断，体检提前结束；"
                                             "结论只代表已扫描的部分。"));
        }
        return issues;
    }

    return issues;
}

// MP1/MP2/MP3 裸流（container.mpeg_audio.*）。
//
// 事实来自帧级顺序扫描。MP3 没有索引，帧只能首尾相接地定界，因此
// "重同步次数 / 截断帧 / VBR 头帧数与实际不符"是判断文件完整性的主要依据。
// 共同前提：mpeg_audio.analyzed。首帧前的填充记在 leading_bytes，不算重同步。
std::vector<model::DiagnosticIssue> CheckMpegAudioContainerRules(const model::QcRule& rule,
                                                                 const model::AnalysisResult& result,
                                                                 const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;
    const model::MpegAudioDiagnostics& audio = result.container_diagnostics.mpeg_audio;
    if (!audio.analyzed)
        return issues;

    if (rule.id == "container.mpeg_audio.resyncs") {
        const double count = static_cast<double>(audio.resyncs);
        if (Triggered(rule, count)) {
            issues.push_back(make_issue(count, "找到音频帧之后又有 " + FormatValue(count, 0) +
                                                   " 次失去帧同步并重新对齐，说明中间有丢帧、拼接错位或"
                                                   "垃圾字节混入。已扫描到的帧数（" +
                                                   Num(audio.frames) + "）因此可能少于实际。"));
        }
        return issues;
    }

    if (rule.id == "container.mpeg_audio.truncated_frame") {
        if (audio.truncated) {
            issues.push_back(make_issue(1.0, "最后一帧声明/计算出的长度越过文件末尾，文件被截断"
                                             "（下载不全或录制中断），末尾的音频采样缺失。"));
        }
        return issues;
    }

    if (rule.id == "container.mpeg_audio.leading_junk") {
        const double bytes = static_cast<double>(audio.leading_bytes);
        if (Triggered(rule, bytes)) {
            issues.push_back(make_issue(bytes, "ID3v2 标签结束到第一个音频帧之间有 " + FormatValue(bytes, 0) +
                                                   " 字节非帧数据。播放器通常能跳过，但严格校验的工具"
                                                   "会把它当成损坏；也可能是拼接时残留的旧标签/填充。"));
        }
        return issues;
    }

    if (rule.id == "container.mpeg_audio.vbr_frame_count_mismatch") {
        if (audio.vbr_header && audio.scan_complete && audio.vbr_declared_frames > 0) {
            const uint64_t diff = AbsDiff(static_cast<uint64_t>(audio.vbr_declared_frames), audio.frames);
            // 差 1 帧属于编码器的边界写法，不算缺陷。
            if (diff > 1) {
                issues.push_back(make_issue(static_cast<double>(diff),
                                            "VBR 头声明的帧数（" + Num(audio.vbr_declared_frames) +
                                                "）与实际扫描到的帧数（" + Num(audio.frames) + "）相差 " + Num(diff) +
                                                " 帧。头部是按完整文件写的，说明文件在写入后被裁剪或拼接。"));
            }
        }
        return issues;
    }

    if (rule.id == "container.mpeg_audio.scan_incomplete") {
        if (!audio.scan_complete) {
            issues.push_back(make_issue(1.0, "只扫描了文件的一部分（帧数/字节预算或中途失去同步）；"
                                             "帧数、VBR 对账等结论只代表已扫描窗口。"));
        }
        return issues;
    }

    return issues;
}

// AIFF / AIFC（container.aiff.*）。
//
// IFF/AIFF 的必需块只有两个：COMM（音频参数）与 SSND（采样数据）。缺任何一个
// 都不构成可交付文件；chunk 越界说明文件被裁剪。共同前提：aiff.analyzed。
std::vector<model::DiagnosticIssue> CheckAiffContainerRules(const model::QcRule& rule,
                                                            const model::AnalysisResult& result,
                                                            const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;
    const model::AiffDiagnostics& aiff = result.container_diagnostics.aiff;
    if (!aiff.analyzed)
        return issues;

    if (rule.id == "container.aiff.missing_comm") {
        if (!aiff.has_comm) {
            issues.push_back(make_issue(1.0, "没有 COMM 块：无法得到声道数、采样率、位深与采样帧数，"
                                             "解码器只能按经验猜参数。"));
        }
        return issues;
    }

    if (rule.id == "container.aiff.missing_ssnd") {
        if (!aiff.has_ssnd) {
            issues.push_back(make_issue(1.0, "没有 SSND 块：文件里只有头/元数据，没有可播放的音频采样。"));
        }
        return issues;
    }

    if (rule.id == "container.aiff.invalid_comm") {
        if (aiff.has_comm && !aiff.comm_valid) {
            issues.push_back(make_issue(1.0, "COMM 块存在但字段不可用（声道 " + Num(aiff.channels) + " / 采样率 " +
                                                 FormatValue(aiff.sample_rate, 2) +
                                                 " Hz）。采样率是 80 位扩展精度浮点，"
                                                 "无效值通常意味着块被改写或解析越界。"));
        }
        return issues;
    }

    if (rule.id == "container.aiff.truncated_chunks") {
        const double count = static_cast<double>(aiff.truncated_chunks);
        if (Triggered(rule, count)) {
            issues.push_back(make_issue(count, "有 " + FormatValue(count, 0) +
                                                   " 个 IFF 块声明的长度越过文件末尾，块数据不完整"
                                                   "（通常影响末尾的 SSND 采样数据）。"));
        }
        return issues;
    }

    if (rule.id == "container.aiff.scan_incomplete") {
        if (!aiff.scan_complete) {
            issues.push_back(make_issue(1.0, "块数达到防御性上限，体检提前结束；结论只代表已扫描的块。"));
        }
        return issues;
    }

    return issues;
}

// CAF（container.caf.*）。
//
// desc 是参数、data 是采样；两者缺一不可。CAF 的 data 按 bytesPerPacket 分包，
// 长度不是包长整数倍说明文件被裁剪或包表写坏。共同前提：caf.analyzed。
std::vector<model::DiagnosticIssue>
CheckCafContainerRules(const model::QcRule& rule, const model::AnalysisResult& result, const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;
    const model::CafDiagnostics& caf = result.container_diagnostics.caf;
    if (!caf.analyzed)
        return issues;

    if (rule.id == "container.caf.missing_desc") {
        if (!caf.has_desc) {
            issues.push_back(make_issue(1.0, "没有 desc 块：无法得到格式、声道、采样率与位深，"
                                             "解码器无法建立音频参数。"));
        }
        return issues;
    }

    if (rule.id == "container.caf.missing_data") {
        if (!caf.has_data || caf.data_bytes == 0) {
            issues.push_back(make_issue(1.0, "没有 data 块或 data 块长度为 0：文件里没有可播放的音频采样。"));
        }
        return issues;
    }

    if (rule.id == "container.caf.invalid_desc") {
        if (caf.has_desc && !caf.desc_valid) {
            issues.push_back(make_issue(1.0, "desc 块存在但字段不可用（声道 " + Num(caf.channels) + " / 采样率 " +
                                                 FormatValue(caf.sample_rate, 2) +
                                                 " Hz）。采样率是 64 位浮点，无效值通常意味着块被改写。"));
        }
        return issues;
    }

    if (rule.id == "container.caf.data_not_packet_aligned") {
        if (caf.bytes_per_packet > 0 && caf.data_bytes > 0 && (caf.data_bytes % caf.bytes_per_packet) != 0) {
            const uint64_t remainder = caf.data_bytes % caf.bytes_per_packet;
            issues.push_back(make_issue(static_cast<double>(remainder),
                                        "data 块长度 " + Num(caf.data_bytes) + " 字节不是每包字节数（" +
                                            Num(caf.bytes_per_packet) + "）的整数倍，末尾多出 " + Num(remainder) +
                                            " 字节。通常是文件被裁剪，或包表与实际数据不一致。"));
        }
        return issues;
    }

    if (rule.id == "container.caf.truncated_chunks") {
        const double count = static_cast<double>(caf.truncated_chunks);
        if (Triggered(rule, count)) {
            issues.push_back(make_issue(count, "有 " + FormatValue(count, 0) +
                                                   " 个 CAF chunk 声明的长度越过文件末尾，chunk 数据不完整。"));
        }
        return issues;
    }

    if (rule.id == "container.caf.scan_incomplete") {
        if (!caf.scan_complete) {
            issues.push_back(make_issue(1.0, "chunk 数达到防御性上限，体检提前结束；结论只代表已扫描的块。"));
        }
        return issues;
    }

    return issues;
}

} // namespace detail
} // namespace qc
} // namespace videoeye
