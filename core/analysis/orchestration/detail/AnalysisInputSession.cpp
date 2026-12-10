#include "core/analysis/orchestration/detail/AnalysisInputSession.h"

#include <cstdint>
#include <fstream>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/time.h>
}

// 具体分析器只出现在这里: 它们是本 cpp 的执行者，不进会话的公开头 ——
// 改一个分析器不该让所有 include 了 AnalysisInputSession.h 的地方重编。
#include "core/analysis/container/AsfStructureAnalyzer.h"
#include "core/analysis/container/AudioStructureAnalyzer.h"
#include "core/analysis/container/AviStructureAnalyzer.h"
#include "core/analysis/container/FlvStructureAnalyzer.h"
#include "core/analysis/container/MkvContainerScanner.h"
#include "core/analysis/container/Mp4SampleTableAnalyzer.h"
#include "core/analysis/container/MpegPsStructureAnalyzer.h"
#include "core/analysis/container/MxfStructureAnalyzer.h"
#include "core/analysis/container/OggStructureAnalyzer.h"
#include "core/analysis/detail/AnalysisStreamSelection.h"
#include "core/analysis/orchestration/AnalysisTerminalState.h"
#include "core/domain/io/Utf8Path.h"
#include "core/domain/model/CodecDisplayName.h"
#include "core/media/probe/FileProbe.h"
#include "infrastructure/logging/Logger.h"
#include "infrastructure/logging/ScopedTimer.h"

namespace videoeye {
namespace {

constexpr int64_t kMaxLayoutScanBytes = 8 * 1024 * 1024; // moov/mdat 顺序扫描上限

// 大端读取（MP4 box header）
uint32_t ReadBe32(const unsigned char* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool IsMp4Family(const std::string& format_name) {
    static const char* kNames[] = {"mov", "mp4", "m4v", "3gp", "3g2", "isom", "quicktime", "f4v"};
    for (const char* name : kNames) {
        if (format_name == name)
            return true;
    }
    return false;
}

// 扫描顶层 box 顺序，判断 moov 是否在 mdat 之后（未 faststart）
bool ScanMoovAfterMdat(const std::string& path) {
    std::ifstream file(ToNativePath(path), std::ios::binary);
    if (!file)
        return false;

    int64_t offset = 0;
    while (offset < kMaxLayoutScanBytes) {
        unsigned char header[16] = {0};
        file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        file.read(reinterpret_cast<char*>(header), sizeof(header));
        const std::streamsize got = file.gcount();
        if (got < 8)
            return false;

        const uint32_t size32 = ReadBe32(header);
        const std::string box_type(reinterpret_cast<char*>(header + 4), 4);

        int64_t box_size = static_cast<int64_t>(size32);
        int64_t header_size = 8;
        if (size32 == 1) { // 64 位 largesize
            if (got < 16)
                return false;
            const uint64_t large =
                (static_cast<uint64_t>(ReadBe32(header + 8)) << 32) | static_cast<uint64_t>(ReadBe32(header + 12));
            if (large < 16)
                return false;
            box_size = static_cast<int64_t>(large);
            header_size = 16;
        } else if (size32 == 0) {
            return false; // 延伸到文件尾，无法继续遍历
        }

        if (box_size < header_size)
            return false;

        if (box_type == "moov")
            return false;
        if (box_type == "mdat")
            return true;

        offset += box_size;
    }
    return false;
}

} // namespace

AnalysisInputSession::AnalysisInputSession(const std::string& file_path, const AnalysisOptions& options,
                                           std::atomic<bool>* cancel_source)
    : file_path_(file_path), options_(options), cancel_source_(cancel_source) {
}

AnalysisInputSession::~AnalysisInputSession() {
    // 兜底: 走到这里的路径（例如扫描中途异常返回）都必须已经关过。
    // 重复 close 是安全的 —— avformat_close_input 会先把 *ps 置空。
    Close();
}

bool AnalysisInputSession::IsCancelledExit(int ret) const {
    return cancel_source_ != nullptr && cancel_source_->load(std::memory_order_acquire) && ret == AVERROR_EXIT;
}

void AnalysisInputSession::Close() {
    if (fmt_ != nullptr) {
        avformat_close_input(&fmt_);
        fmt_ = nullptr;
    }
}

AnalysisInputSession::Outcome AnalysisInputSession::Open(model::AnalysisResult& result) {
    fmt_ = avformat_alloc_context();
    if (fmt_ == nullptr) {
        // 同样是失败终态: 只发回调不改状态, 结果对象会停在默认的 Complete。
        // 这里连 FFmpeg 错误码都没有（分配在 avformat 之外就失败了），记 -1。
        MarkFailed(result, "无法分配解封装上下文: " + file_path_);
        return Outcome::Failed;
    }

    // 中断回调：打开/探测阶段带绝对超时；扫描阶段只响应取消（见下方重置）。
    // 用引擎给的 cancel_source_ 而不是任何自备标志: 接了外部取消源（后台任务令牌）时，
    // FFmpeg 的中断回调也必须看同一颗，否则"用户点取消"对 avformat_open_input 是隐形的 ——
    // 取消了半天还卡在打开上。
    interrupt_.cancel = cancel_source_;
    ffmpeg_io::AttachInterrupt(fmt_, interrupt_, ffmpeg_io::kOpenTimeoutUs);

    int open_ret = 0;
    {
        VE_PERF("avformat_open_input");
        open_ret = avformat_open_input(&fmt_, file_path_.c_str(), nullptr, nullptr);
    }
    if (open_ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(open_ret, errbuf, sizeof(errbuf));
        Close();
        std::string msg = "无法打开文件: " + file_path_ + " (" + errbuf + ")";
        // 定向诊断: FFmpeg 通用报错往往不含可操作的修复建议 (如 fMP4 分片缺 init 段)
        const std::string extra = videoeye::DiagnoseUnopenableFile(file_path_);
        if (!extra.empty())
            msg += "。" + extra;
        // 打开阶段被中断回调打断 = 用户取消（含"文件根本不存在也超时"的网络源场景），
        // 不能反过来告诉用户"无法打开文件"
        if (IsCancelledExit(open_ret))
            return Outcome::Cancelled;
        result.scan_error_code = open_ret; // 真 AVERROR 优先，MarkFailed 不会覆盖它
        MarkFailed(result, msg);
        return Outcome::Failed;
    }

    int find_ret = 0;
    {
        VE_PERF("avformat_find_stream_info");
        // 探测阶段允许更长时间，但仍受取消/超时约束
        interrupt_.deadline_us = av_gettime() + ffmpeg_io::kProbeTimeoutUs;
        find_ret = avformat_find_stream_info(fmt_, nullptr);
    }
    if (find_ret < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(find_ret, errbuf, sizeof(errbuf));
        Close();
        if (IsCancelledExit(find_ret))
            return Outcome::Cancelled;
        result.scan_error_code = find_ret; // 同上：真 AVERROR 优先
        MarkFailed(result, "无法解析流信息: " + file_path_ + " (" + std::string(errbuf) + ", 文件可能损坏或截断)");
        return Outcome::Failed;
    }

    // 进入逐包扫描：关掉打开/探测阶段的**绝对**截止时间，
    // 避免长本地文件的正常读取被早期打开超时误杀。
    // 网络源不是"完全不设超时"：PacketScanLoop 每次读包前会用
    // ffmpeg_io::ScanIdleTimeoutUs() 重新武装空闲截止时间 ——
    // 服务端断流时 av_read_frame 可以永远不返回，光靠取消标志唤不醒它。
    interrupt_.deadline_us = 0;

    FillContainerFacts(result);
    BuildStreamDigests(result);
    return Outcome::Ok;
}

void AnalysisInputSession::FillContainerFacts(model::AnalysisResult& result) {
    result.container_format = fmt_->iformat && fmt_->iformat->name ? fmt_->iformat->name : "";
    result.duration_seconds =
        (fmt_->duration > 0) ? static_cast<double>(fmt_->duration) / static_cast<double>(AV_TIME_BASE) : 0.0;
    result.file_size_bytes = fmt_->pb ? avio_size(fmt_->pb) : 0;
    result.overall_bitrate_bps = (fmt_->bit_rate > 0) ? fmt_->bit_rate : 0;
    result.seekable = (fmt_->pb == nullptr) ? false : ((fmt_->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0);

    if (options_.detect_container_layout && IsMp4Family(result.container_format)) {
        result.moov_after_mdat = ScanMoovAfterMdat(file_path_);
    }

    // MP4/fMP4 容器一致性校验（自研 IsobmffParser 解析 stbl / moof，与 FFmpeg demux 独立）
    // 只对 MP4 家族执行：其它格式 ISOBMFF 解析必然失败，白跑一遍还要多开一次文件句柄。
    if (options_.analyze_mp4_sample_table && IsMp4Family(result.container_format)) {
        Mp4SampleTableAnalyzer mp4_analyzer;
        bool mp4_ok = false;
        {
            VE_PERF("Mp4SampleTableAnalyzer::AnalyzeFile(诊断扫描)");
            // 第 4 个参数是取消令牌。以前只传 3 个 → 走默认 nullptr，
            // 样本表展开（长片动辄上亿个样本）这一大段完全不响应取消，
            // 用户点了取消还要等到它跑完。容器页那条路径一直是传的。
            mp4_ok = mp4_analyzer.AnalyzeFile(file_path_, result.mp4_samples, options_.mp4_sample_table_options,
                                              cancel_source_);
        }
        if (mp4_ok) {
            result.mp4_samples_analyzed = true;
        } else if (!result.mp4_samples.error_message.empty()) {
            // 解析失败不致命，记一条日志即可（诊断仍走 FFmpeg 那条通路）
            LOG_WARN("MP4 样本表分析失败: " + result.mp4_samples.error_message);
        }
    }

    FillLegacyContainerFacts(result);
}

void AnalysisInputSession::FillLegacyContainerFacts(model::AnalysisResult& result) {
    if (!options_.analyze_legacy_container)
        return;
    // 网络源不重扫：URL 读两遍既不必要也不可靠（与 TS 传输层体检同一口径）。
    if (file_path_.find("://") != std::string::npos)
        return;

    // iformat->name 是 FFmpeg 的 demuxer token，不是扩展名：
    // .wmv/.wma → "asf"，.oga/.opus → "ogg"，.mkv/.webm → "matroska,webm"，
    // 这样命名不一致的文件也能进入体检。
    const std::string& fmt = result.container_format;
    model::ContainerStructureResult structure;
    bool ok = false;

    if (fmt == "avi") {
        AviStructureAnalyzer::Options opt;
        // QC 只要事实：不建树，也不逐块遍历 movi（那会把大文件扫描拖成分钟级）。
        opt.build_tree = false;
        opt.scan_media_data = false;
        AviStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else if (fmt == "flv") {
        FlvStructureAnalyzer::Options opt;
        opt.build_tree = false;
        opt.max_tags = 0; // 扫完整个文件，否则时间戳回退/截断只能看到开头
        FlvStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else if (fmt == "asf") {
        AsfStructureAnalyzer::Options opt;
        opt.build_tree = false;
        AsfStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else if (fmt == "ogg") {
        OggStructureAnalyzer::Options opt;
        opt.build_tree = false;
        opt.max_pages = 0; // 缺 EOS 只有扫到文件尾才能下结论
        OggStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else if (fmt == "wav") {
        // 纯音频容器：结构页与 QC 共用同一份解析器，所以这里也建树 ——
        // 树的节点上限是 256，音频块数不会像 movi 那样失控。
        ok = AudioStructureAnalyzer::AnalyzeWave(file_path_, structure, cancel_source_);
    } else if (fmt == "flac") {
        ok = AudioStructureAnalyzer::AnalyzeFlac(file_path_, structure, cancel_source_);
    } else if (fmt == "mp3") {
        ok = AudioStructureAnalyzer::AnalyzeMpegAudio(file_path_, structure, cancel_source_);
    } else if (fmt == "aiff") {
        ok = AudioStructureAnalyzer::AnalyzeAiff(file_path_, structure, cancel_source_);
    } else if (fmt == "caf") {
        ok = AudioStructureAnalyzer::AnalyzeCaf(file_path_, structure, cancel_source_);
    } else if (fmt.rfind("matroska", 0) == 0 || fmt == "webm") {
        // MKV/WebM：用只读元素头的顺序扫描器（内存 O(1)），**不是** EbmlAnalyzer。
        // EbmlAnalyzer 要为结构页建整棵树，长片必然撞节点上限并整份判失败；
        // 而 container.mkv.* 这几条规则恰恰在长片上最有用（点播不可 seek、
        // Cluster 时间戳回退、缺 CodecPrivate）。两者口径完全不同，不能互换。
        MkvContainerScanner scanner;
        ok = scanner.Analyze(file_path_, structure.diagnostics.mkv, cancel_source_);
    } else if (fmt == "mxf") {
        // QC 要"整份文件都扫过"：Footer Partition 与 Index Table 可能在片尾，
        // 结构页那 64 MiB 窗口会直接漏掉。KLV 载荷一律 Seek 跳过，
        // 所以扫全文件也只读每个对象 16 字节键 + 长度。
        MxfStructureOptions opt;
        opt.build_tree = false;
        opt.max_scan_bytes = 0;
        opt.max_objects = 2000000; // 两小时 OP1a 的 Essence KLV 就有几十万个
        MxfStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else if (fmt == "mpeg") {
        // 同上：Program End Code 只出现在文件尾，不扫到片尾就没有结论。
        MpegPsStructureOptions opt;
        opt.build_tree = false;
        opt.max_scan_bytes = 0;
        MpegPsStructureAnalyzer analyzer;
        ok = analyzer.Analyze(file_path_, structure, cancel_source_, opt);
    } else {
        return;
    }

    if (ok) {
        result.container_diagnostics = structure.diagnostics;
    } else if (!structure.error_message.empty()) {
        // 体检失败不致命：FFmpeg 那条通路照常，规则层看到 analyzed=false 会静默跳过。
        LOG_WARN("老式容器结构体检失败: " + structure.error_message);
    }
}

namespace {

// 单条流摘要。抽出来是为了让"扫描期间动态增流"能补齐同口径的条目，
// 而不是在别处再抄一份字段列表（抄一份就必然会漏掉后加的字段）。
model::StreamDigest MakeStreamDigest(const AVStream* st, unsigned index, double file_duration) {
    model::StreamDigest digest;
    digest.index = static_cast<int>(index);
    digest.media_type = static_cast<int>(st->codecpar->codec_type);
    digest.attached_picture = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
    const AVCodecID codec_id = st->codecpar->codec_id;
    // 报告/界面里的编码名要能读懂：FLV1 的 FFmpeg 短名 "flv1" 看起来像容器名，
    // 统一成 Sorenson Spark（其余编码沿用 FFmpeg 短名）。
    const std::string preferred_codec = model::PreferredCodecName(static_cast<int>(codec_id));
    if (!preferred_codec.empty()) {
        digest.codec_name = preferred_codec;
    } else {
        const char* codec_name = avcodec_get_name(codec_id);
        digest.codec_name = codec_name ? codec_name : "";
    }
    const char* profile = avcodec_profile_name(codec_id, st->codecpar->profile);
    digest.profile_name = profile ? profile : "";
    digest.width = st->codecpar->width;
    digest.height = st->codecpar->height;
    // 像素宽高比：优先 AVStream 级（mov demuxer 会把 pasp 盒写到流上），
    // 其次 codecpar。0/1 与 0/0 都表示"未标注"，统一存 0/0。
    AVRational sar = st->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0)
        sar = st->codecpar->sample_aspect_ratio;
    if (sar.num > 0 && sar.den > 0) {
        digest.sample_aspect_ratio_num = sar.num;
        digest.sample_aspect_ratio_den = sar.den;
    }
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        digest.avg_fps = av_q2d(st->avg_frame_rate);
    }
    digest.sample_rate = st->codecpar->sample_rate;
    digest.channels = st->codecpar->ch_layout.nb_channels;
    digest.bitrate_bps = (st->codecpar->bit_rate > 0) ? st->codecpar->bit_rate : 0;
    const double tb = av_q2d(st->time_base);
    if (st->start_time != AV_NOPTS_VALUE && tb > 0.0) {
        digest.start_seconds = static_cast<double>(st->start_time) * tb;
    }
    if (st->duration != AV_NOPTS_VALUE && tb > 0.0) {
        digest.duration_seconds = static_cast<double>(st->duration) * tb;
    } else {
        digest.duration_seconds = file_duration;
    }
    return digest;
}

} // namespace

void SyncStreamDigests(AVFormatContext* fmt, model::AnalysisResult& result) {
    // MPEG-PS / TS 这类容器允许**扫描期间新增流**：demuxer 读到新的 program 或
    // stream id 就 avformat_new_stream 建一条 AVStream，而流摘要只在打开阶段建过一次。
    // 不同步的后果是拿越界的 stream_index 去索引 result.streams —— 实测
    // dothack2.mpg（多 program 的 MPEG-PS）直接 heap-buffer-overflow：
    // 索引 3~7 打到只有 3 条记录的 vector 之外。
    // 只补建、不动主轨：主轨是打开阶段的结论，扫描中途改会让人对不上报告。
    if (fmt == nullptr)
        return;
    const unsigned total = fmt->nb_streams;
    while (result.streams.size() < total) {
        const unsigned index = static_cast<unsigned>(result.streams.size());
        result.streams.push_back(MakeStreamDigest(fmt->streams[index], index, result.duration_seconds));
    }
}

void AnalysisInputSession::BuildStreamDigests(model::AnalysisResult& result) {
    // ---- 流摘要 ----
    // 主轨在这里就定下来：Probe 结束、还没逐包扫描时，报告/UI 就已经要按主轨取摘要。
    result.primary_video_stream_index = SelectAnalysisStream(fmt_, AVMEDIA_TYPE_VIDEO);
    result.primary_audio_stream_index = SelectAnalysisStream(fmt_, AVMEDIA_TYPE_AUDIO);
    const double file_duration = result.duration_seconds;
    result.streams.clear();
    result.streams.reserve(fmt_->nb_streams);
    for (unsigned i = 0; i < fmt_->nb_streams; ++i) {
        result.streams.push_back(MakeStreamDigest(fmt_->streams[i], i, file_duration));
    }
}

} // namespace videoeye
