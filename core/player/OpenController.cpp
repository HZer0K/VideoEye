#include "core/player/OpenController.h"

#include <QByteArray>
#include <QFileInfo>

#include <cstdint>
#include <string_view>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/version.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include "core/analysis/orchestration/MediaInfoAnalyzer.h" // FormatFromContext（复用本次探测）
#include "core/domain/model/ImageBudget.h"                 // 静图渲染预算（打开期拒绝）
#include "core/domain/model/ImageDemuxer.h"                // IsImageInput
#include "core/ffmpeg_io/AvOptions.h"                      // ChannelLayoutOption（裸 PCM 声道选项）
#include "core/media/probe/FileProbe.h"
#include "core/player/AudioOutput.h"
#include "core/player/Decoders.h"
#include "core/player/ProbeTrust.h"
#include "infrastructure/logging/Logger.h"
#include "infrastructure/logging/PerfMetrics.h"

namespace videoeye {
namespace player {

namespace {

// FFmpeg 错误码 -> 可读描述。不用 av_err2str 宏 (MSVC 不支持其 compound literal 写法)。
QString AvErrorString(int ret) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
    if (av_strerror(ret, errbuf, sizeof(errbuf)) != 0) {
        return QStringLiteral("错误码 %1").arg(ret);
    }
    return QString::fromUtf8(errbuf);
}

// 打开耗时只在**成功打开**时记：失败时测的是"多快发现打不开"，混进平均值里会把
// 正常样本拉低，看不出长视频打开的真实成本。
// 失败 return 在 Prepare 里散落 7 处，每处手写一次 Discard() 迟早漏一处 ——
// 交给析构时看一眼 result.ok 统一判。
class OpenTimingScope {
public:
    explicit OpenTimingScope(const OpenResult* result) : result_(result), scope_(kMetricOpenMs, kOpenBudgetMs) {
    }
    ~OpenTimingScope() {
        if (result_ == nullptr || !result_->ok)
            scope_.Discard();
    }

    OpenTimingScope(const OpenTimingScope&) = delete;
    OpenTimingScope& operator=(const OpenTimingScope&) = delete;

private:
    const OpenResult* result_;
    PerfScope scope_;
};

// 探测可信度复核：只在本地文件上做。
//
// 网络源没有"用户按约定命名"这回事（http://host/stream 直接回 PCM 是常见形态），
// 拿扩展名去判断必然误报，所以带 scheme 的 URL 一律跳过。复核只产出提示 ——
// 把"打开成功但听起来是噪声"变成面板与日志里一句可操作的话，不阻断播放。
void EvaluateProbeTrust(const QString& url, AVFormatContext* fmt, int video_index, int audio_index,
                        OpenResult& result) {
    if (!fmt || audio_index < 0 || audio_index >= static_cast<int>(fmt->nb_streams)) {
        return;
    }
    if (url.contains(QStringLiteral("://"))) {
        return;
    }
    const AVStream* audio_stream = fmt->streams[audio_index];
    if (!audio_stream || !audio_stream->codecpar) {
        return;
    }

    ProbeFacts facts;
    facts.demuxer_name = (fmt->iformat && fmt->iformat->name) ? fmt->iformat->name : "";
    facts.codec_name = avcodec_get_name(audio_stream->codecpar->codec_id);
    facts.file_extension = QFileInfo(url).suffix().toLower().toStdString();
    facts.has_video = video_index >= 0;
    facts.has_audio = true;

    if (ClassifyProbeTrust(facts) != ProbeVerdict::SuspectRawAudioMismatch) {
        return;
    }
    result.probe_warning = ProbeTrustMessage(facts);
    LOG_WARN("Open: " + result.probe_warning);
}

} // namespace

// --- OpenResult 的所有权 ---
//
// 析构与移动必须成对手写: format_ctx 是裸指针, 默认移动只会按值拷贝它 —— 移动之后源
// 对象仍指向同一个 AVFormatContext。源一析构就 avformat_close_input, 而被搬到的新对象
// (UI 线程正在提交、解码线程随后要 av_read_frame 的那一手)手里立刻是悬垂指针: 先是段
// 错误, 源对象再析构一次又变成 double free。
// 规则: 移动后源必须显式置空; 析构只关自己手里那一份。

void OpenResult::Release() noexcept {
    if (format_ctx) {
        avformat_close_input(&format_ctx);
    }
    format_ctx = nullptr;
    video_decoder.reset();
    audio_decoder.reset();
    // 被丢弃的结果里，音频设备可能还在后台初始化（Windows 首次打开可达 1 s）。
    // 这里常常跑在 UI 线程上，直接 reset 会 join 打开线程把界面冻住 ——
    // 交给 StopOrRetire 把等待与销毁挪到后台收尾池。
    if (audio_output)
        audio_output->StopOrRetire(audio_output);
}

void OpenResult::MoveFrom(OpenResult& other) noexcept {
    ok = other.ok;
    error = std::move(other.error);
    // 关键一行: 源交出所有权, 它的析构不能再碰这个上下文
    format_ctx = other.format_ctx;
    other.format_ctx = nullptr;
    video_decoder = std::move(other.video_decoder);
    audio_decoder = std::move(other.audio_decoder);
    audio_output = std::move(other.audio_output);
    video_stream_index = other.video_stream_index;
    audio_stream_index = other.audio_stream_index;
    has_video = other.has_video;
    stream_info = std::move(other.stream_info);
    media_info_text = std::move(other.media_info_text);
    probe_warning = std::move(other.probe_warning);
    duration_ms = other.duration_ms;
    cover_art = std::move(other.cover_art);

    other.ok = false;
    other.error.clear();
    other.video_stream_index = -1;
    other.audio_stream_index = -1;
    other.has_video = false;
    other.probe_warning.clear();
    other.duration_ms = 0;
}

OpenResult::~OpenResult() {
    Release();
}

OpenController::OpenController(PlaybackSession& playback, QObject* parent) : QObject(parent), playback_(playback) {
}

// --- 事务的提交侧 (UI 线程) ---

bool OpenController::Commit(OpenResult&& result, model::StreamInfo& out_info, QString& out_error) {
    if (!result.ok) {
        // 失败是整体失败: 发信号 + 释放会话。上下文(若有)由 result 析构关闭。
        out_error = result.error;
        emit OpenFailed(result.error);
        playback_.Release();
        return false;
    }

    AVFormatContext* fmt = result.format_ctx;
    result.format_ctx = nullptr; // 所有权转移给播放会话
    playback_.AdoptFormatContext(fmt);
    playback_.SetStreamIndices(result.video_stream_index, result.audio_stream_index);
    playback_.SetVideoDecoder(std::move(result.video_decoder));
    playback_.SetAudioDecoder(std::move(result.audio_decoder));
    playback_.SetAudioOutput(std::move(result.audio_output));
    playback_.SetDuration(result.duration_ms);
    playback_.SetPosition(0);
    playback_.SetIdle();

    // 探测复核提示拼进媒体信息文本：用户是在"媒体信息"面板里看这堆参数，提示放在
    // 参数旁边才有用（日志里那条后台线程已经记过，用户看不到）。
    if (!result.probe_warning.empty()) {
        if (!result.media_info_text.empty()) {
            result.media_info_text += "\n\n";
        }
        result.media_info_text += "【提示】" + result.probe_warning;
    }

    out_info = result.stream_info;
    // 信号顺序: 媒体模式必须**先**发。界面收到 has_video=false 才把自己切进
    // 纯音频模式，之后到达的封面图才会被当作"专辑封面"存进音频可视化层；
    // 反过来发（曾经的顺序）封面会先画进视频区，随即被切模式的 Clear() 抹掉 ——
    // 带封面的纯音频文件既没有可视化、也看不到封面。
    emit MediaModeChanged(result.has_video);
    if (!result.cover_art.isNull())
        emit FrameReady(result.cover_art);
    // 媒体信息文本: Prepare 阶段已从同一个上下文格式化好, 这里回 UI 线程。
    // 空文本不发（避免把界面上的"正在解析…"占位覆盖成空）。
    if (!result.media_info_text.empty()) {
        emit MediaInfoTextReady(QString::fromStdString(result.media_info_text));
    }
    out_error.clear();
    return true;
}

// --- 事务的准备侧 (可在后台线程执行) ---

OpenResult OpenController::Prepare(const OpenPrepareParams& params) {
    OpenResult result;
    OpenTimingScope open_timing(&result);
    const std::string url_str = params.url.toStdString();

    if (!CheckRuntimeVersion(result.error))
        return result;

    if (!params.attempt) {
        result.error = QStringLiteral("内部错误: 缺少打开尝试状态");
        return result;
    }
    // 取消标志在本尝试开头复位（换文件时不串到上一次打开的取消），
    // 之后挂到中断回调上：打开/探测期间它被置位就能让阻塞的 IO 及时返回 AVERROR_EXIT。
    params.attempt->cancel.store(false, std::memory_order_release);
    params.attempt->interrupt.cancel = &params.attempt->cancel;
    params.attempt->interrupt.deadline_us = 0;

    if (!OpenAndProbe(params, result))
        return result;

    AVFormatContext* fmt = result.format_ctx;
    if (!fmt) {
        result.error = QStringLiteral("Format context is null");
        return result;
    }

    // 媒体信息: 刚探测好的上下文直接格式化成文本（拿文件大小也只是 stat 一次）——
    // 这条数据以前由 UI 侧再跑一次 avformat_open_input + find_stream_info 才拿到，
    // 同一个文件被打开第四遍。文本随提交经 MediaInfoTextReady 回到 UI。
    result.media_info_text = MediaInfoAnalyzer::FormatFromContext(fmt, url_str);

    int video_index = -1;
    int audio_index = -1;
    const AVCodec* best_video_codec = nullptr;
    if (!FindStreams(fmt, video_index, audio_index, best_video_codec, result.error))
        return result;

    // 封面图: 解出后作为一帧画面(提交时随 FrameReady 发出)，并把视频流降级为 -1
    // （封面不是可播放的视频轨）。**只要**带 ATTACHED_PIC 就降级 —— 解不解得出来都不该
    // 把它当可播放的视频流去初始化解码器。
    //
    // has_video 与 video_index 必须由同一个结论函数给出: 以前 has_video 是降级**之前**
    // 取的，带专辑封面的纯音频因此仍报"有视频"，界面不进音频可视化模式。
    const VideoStreamDecision video = ClassifyVideoStream(fmt, video_index);
    if (video.is_cover_art) {
        result.cover_art = DecodeCoverArt(fmt->streams[video_index]);
    }
    result.video_stream_index = video.video_stream_index;
    result.has_video = video.has_video;
    result.audio_stream_index = audio_index;

    // 动图 WebP 在当前 FFmpeg 构建里解不出任何画面（解复用器只给一条 0x0 的空壳）：
    // 直接以明确原因失败，别让用户对着黑屏找问题。
    if (IsUndecodableAnimatedWebp(fmt, result.video_stream_index)) {
        result.error = QStringLiteral("无法播放该 WebP：未能解析出有效画面尺寸。动图 WebP 在当前 FFmpeg 构建中不受支持"
                                      "（仅支持静态 WebP），也可能是文件已损坏；可先转成 GIF/APNG 再打开。");
        return result;
    }

    // 静图必须在打开阶段就判尺寸：渲染侧一次要按 4 B/px 分配 QImage(ARGB32)，
    // 30000x30000 的图就是 3.6 GiB —— 分配失败后 isNull() 只会安静地跳过绘制，
    // 用户看到纯黑画面，和"文件损坏"无法区分。渲染线程还有一道兜底
    // （PlaybackSession 的像素预算），这里负责给出可行动的原因。
    // 视频不走这条：正常视频的尺寸远低于上限，畸形流交给渲染侧兜底即可。
    if (result.video_stream_index >= 0 && fmt->streams) {
        const AVCodecParameters* vpar = fmt->streams[result.video_stream_index]->codecpar;
        const std::string extension = QFileInfo(params.url).suffix().toLower().toStdString();
        const bool image_input =
            fmt->iformat && fmt->iformat->name && model::IsImageInput(fmt->iformat->name, extension);
        if (image_input && vpar && model::ExceedsImagePixelBudget(vpar->width, vpar->height)) {
            result.error = QStringLiteral("图片分辨率过大：%1，超出显示上限（%2 Mi 像素）。"
                                          "请先用外部工具缩小后再打开。")
                               .arg(QString::fromStdString(model::FormatPixelBudget(vpar->width, vpar->height)))
                               .arg(static_cast<qint64>(model::kMaxRenderImagePixels / (1024 * 1024)));
            // 打开失败的原因只有这一处能落盘：UI 侧只把它写进状态栏，用户报障时看不到。
            LOG_ERROR("Open rejected: oversized image " + std::to_string(vpar->width) + "x" +
                      std::to_string(vpar->height) + " exceeds render budget (" +
                      std::to_string(model::kMaxRenderImagePixels) + " px)");
            return result;
        }
    }

    if (result.video_stream_index >= 0 && !PrepareVideoDecoder(params, fmt, result.video_stream_index, best_video_codec,
                                                               result.video_decoder, result.error)) {
        return result;
    }
    if (audio_index >= 0 &&
        !PrepareAudioDecoder(params, fmt, audio_index, result.audio_decoder, result.audio_output, result.error)) {
        return result;
    }

    // 提取流信息：传**降级后**的视频流索引（封面流不是可播放视频轨，不能进流信息）。
    StreamInfoExtractor extractor;
    const auto extract_result = extractor.Extract(fmt, result.video_stream_index, audio_index, params.url);
    result.stream_info = extract_result.info;
    result.duration_ms = extract_result.duration_ms;

    // 探测可信度复核（只提示、不阻断）：无容器头的裸音频很容易被 FFmpeg 猜成
    // 某个 pcm_*/adpcm_* 编码，打开与播放都"成功"但出来是噪声。
    // 用户显式选了裸 PCM 参数时跳过：扩展名可能仍是 .raw（由打开对话框确认），
    // 拿扩展名去对照 demuxer 白名单只会报一条用户已经确认过的误报。
    if (params.raw_pcm.demuxer.isEmpty()) {
        EvaluateProbeTrust(params.url, fmt, result.video_stream_index, audio_index, result);
    }

    LOG_INFO("Open success (Prepare): " + url_str);
    result.ok = true;
    return result;
}

bool OpenController::CheckRuntimeVersion(QString& out_error) {
    const unsigned header_avcodec_major = LIBAVCODEC_VERSION_MAJOR;
    const unsigned runtime_avcodec_major = static_cast<unsigned>(avcodec_version() >> 16);
    if (header_avcodec_major == runtime_avcodec_major)
        return true;
    out_error = QString("FFmpeg libavcodec 版本不匹配：编译期头文件=%1，运行期库=%2。")
                    .arg(header_avcodec_major)
                    .arg(runtime_avcodec_major);
    return false;
}

bool OpenController::OpenAndProbe(const OpenPrepareParams& params, OpenResult& result) {
    const QString& url = params.url;
    const std::string url_str = url.toStdString();

    // 上下文必须自己分配: 中断回调要在 avformat_open_input **之前**装好。
    // 不可达的 URL、损坏文件、异常设备都会让打开/探测长时间阻塞在 IO 上 ——
    // 现在这一步在后台线程上跑（OpenAsync），装上回调后靠绝对超时 + 取消兜住。
    AVFormatContext* fmt = avformat_alloc_context();
    if (!fmt) {
        result.error = QStringLiteral("无法分配格式上下文");
        return false;
    }
    ffmpeg_io::AttachInterrupt(fmt, params.attempt->interrupt, ffmpeg_io::kOpenTimeoutUs);

    AVDictionary* open_options = params.input_options;
    const AVInputFormat* input_format = params.input_format;
    if (!params.raw_pcm.demuxer.isEmpty()) {
        // 裸 PCM 没有可探测的头：采样格式/采样率/声道全部由用户在打开时指定。
        // 选项必须在正确的位置构造并交给 avformat_open_input，否则 FFmpeg 会按
        // 自己的默认值（单声道 / 44.1kHz）解码，时长也跟着算错。
        input_format = av_find_input_format(params.raw_pcm.demuxer.toUtf8().constData());
        if (!input_format) {
            result.error = QStringLiteral("不支持的 PCM 采样格式: %1").arg(params.raw_pcm.demuxer);
            if (open_options)
                av_dict_free(&open_options);
            return false;
        }
        av_dict_set(&open_options, "sample_rate", QByteArray::number(params.raw_pcm.sample_rate).constData(), 0);
        const std::string ch_layout = ffmpeg_io::ChannelLayoutOption(params.raw_pcm.channels);
        if (!ch_layout.empty()) {
            av_dict_set(&open_options, "ch_layout", ch_layout.c_str(), 0);
        }
    }
    int ret = avformat_open_input(&fmt, url_str.c_str(), input_format, open_options ? &open_options : nullptr);
    // 探测到的上下文立刻交给 result 拥有: 之后的每一步失败都由 result 负责释放。
    result.format_ctx = fmt;
    if (open_options)
        av_dict_free(&open_options);

    if (ret < 0) {
        if (ret == AVERROR_EXIT) {
            result.error = QString("打开输入超时 (超过 %1 秒): %2").arg(ffmpeg_io::kOpenTimeoutUs / 1000000).arg(url);
        } else {
            result.error = QString("打开输入失败: %1 | FFmpeg: %2").arg(url, AvErrorString(ret));
            // 定向诊断: fMP4 分片缺 init 段等特征, 给出可操作的修复建议
            const std::string extra = videoeye::DiagnoseUnopenableFile(url_str);
            if (!extra.empty())
                result.error += QString::fromStdString("；" + extra);
        }
        return false;
    }
    LOG_INFO("Open: avformat_open_input OK");

    // 探测阶段允许更长时间，但同样受绝对超时约束
    params.attempt->interrupt.deadline_us = av_gettime() + ffmpeg_io::kProbeTimeoutUs;
    ret = avformat_find_stream_info(fmt, nullptr);
    // 探测一结束就关掉截止时间: 之后进入解复用/播放阶段，不能让打开期的超时
    // 误杀正常的长素材读取。（回调本身留着，但已是一个只响应取消的空钩子。）
    params.attempt->interrupt.deadline_us = 0;
    if (ret < 0) {
        result.error =
            (ret == AVERROR_EXIT)
                ? QString("解析流信息超时 (超过 %1 秒): %2").arg(ffmpeg_io::kProbeTimeoutUs / 1000000).arg(url)
                : QString("无法解析流信息 (文件可能损坏、截断或格式不受支持) | FFmpeg: %1").arg(AvErrorString(ret));
        return false;
    }
    LOG_INFO("Open: avformat_find_stream_info OK, streams=" + std::to_string(fmt->nb_streams));
    return true;
}

bool OpenController::FindStreams(AVFormatContext* fmt, int& video_index, int& audio_index,
                                 const AVCodec*& best_video_codec, QString& out_error) {
    const AVCodec* best_audio_codec = nullptr;
    video_index = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &best_video_codec, 0);
    audio_index = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &best_audio_codec, 0);

    if (video_index >= 0 || audio_index >= 0)
        return true;
    out_error = QStringLiteral("文件中未找到可播放的视频/音频流 (可能已损坏或为不支持的编码)");
    return false;
}

bool IsCoverArtStream(const AVFormatContext* format, int video_index) {
    // 顺序不能动: 先判索引合法性, 再取 streams[video_index]。音频-only 时
    // video_index == -1, 旧写法 `AVStream* vs = fmt->streams[video_index];` 会先
    // 越界读 streams[-1] —— 未定义行为, 可能直接崩溃。
    if (!format || video_index < 0 || video_index >= static_cast<int>(format->nb_streams)) {
        return false;
    }
    const AVStream* vs = format->streams[video_index];
    return vs != nullptr && (vs->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
}

bool IsUndecodableAnimatedWebp(const AVFormatContext* format, int video_index) {
    if (!format || !format->iformat || !format->iformat->name) {
        return false;
    }
    // webp_pipe 是当前 FFmpeg 8.x 的 WebP 解复用器；webp_anim 是更新版本为动图
    // 拆出来的。两者都看尺寸：能解出画面的构建会在 codecpar 里给出真实宽高。
    const std::string_view demuxer(format->iformat->name);
    if (demuxer != "webp_pipe" && demuxer != "webp_anim") {
        return false;
    }
    if (video_index < 0 || video_index >= static_cast<int>(format->nb_streams)) {
        return false;
    }
    const AVStream* stream = format->streams[video_index];
    if (stream == nullptr || stream->codecpar == nullptr) {
        return false;
    }
    return stream->codecpar->width <= 0 || stream->codecpar->height <= 0;
}

VideoStreamDecision ClassifyVideoStream(const AVFormatContext* format, int video_index) {
    VideoStreamDecision decision; // 默认值就是"没有视频": index=-1, has_video=false

    // 先自证索引合法，再谈"是不是封面"。以前这里信任入参，只要 >=0 就原样透传，
    // 于是一个越界/指向音频流的索引会被当成可播放视频轨去初始化解码器：
    // 前者越界读 streams[]，后者拿音频参数去找视频解码器。
    if (format == nullptr || video_index < 0 || video_index >= static_cast<int>(format->nb_streams)) {
        return decision;
    }
    const AVStream* stream = format->streams[video_index];
    if (stream == nullptr || stream->codecpar == nullptr || stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
        return decision;
    }

    decision.is_cover_art = IsCoverArtStream(format, video_index);
    // 封面不是可播放的视频轨: 降级成 -1, 与"这个文件没有视频"完全同义。
    decision.video_stream_index = decision.is_cover_art ? -1 : video_index;
    decision.has_video = decision.video_stream_index >= 0;
    return decision;
}

QImage OpenController::DecodeCoverArt(AVStream* vs) {
    if (!vs->codecpar || !vs->attached_pic.data || vs->attached_pic.size <= 0)
        return QImage();
    const AVCodec* cover_codec = avcodec_find_decoder(vs->codecpar->codec_id);
    if (!cover_codec)
        return QImage();

    AVCodecContext* cover_ctx = avcodec_alloc_context3(cover_codec);
    if (!cover_ctx)
        return QImage();
    if (avcodec_parameters_to_context(cover_ctx, vs->codecpar) < 0) {
        avcodec_free_context(&cover_ctx);
        return QImage();
    }
    if (vs->time_base.den != 0) {
        cover_ctx->pkt_timebase = vs->time_base;
        cover_ctx->time_base = vs->time_base;
    }
    if (avcodec_open2(cover_ctx, cover_codec, nullptr) < 0) {
        avcodec_free_context(&cover_ctx);
        return QImage();
    }

    VideoDecoder cover_decoder;
    if (!cover_decoder.InitializeFromContext(cover_ctx)) {
        avcodec_free_context(&cover_ctx);
        return QImage();
    }
    model::FrameData cover_frame;
    if (!cover_decoder.DecodePacket(&vs->attached_pic, cover_frame))
        return QImage();
    if (cover_frame.width <= 0 || cover_frame.height <= 0 || !cover_frame.data[0])
        return QImage();

    SwsContext* cover_sws = sws_getCachedContext(
        nullptr, cover_frame.width, cover_frame.height, static_cast<AVPixelFormat>(cover_frame.format),
        cover_frame.width, cover_frame.height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!cover_sws)
        return QImage();
    QImage cover_img(cover_frame.width, cover_frame.height, QImage::Format_ARGB32);
    if (!cover_img.isNull()) {
        uint8_t* dst_slices[4] = {cover_img.bits(), nullptr, nullptr, nullptr};
        int dst_linesize[4] = {static_cast<int>(cover_img.bytesPerLine()), 0, 0, 0};
        sws_scale(cover_sws, cover_frame.data, cover_frame.linesize, 0, cover_frame.height, dst_slices, dst_linesize);
    }
    sws_freeContext(cover_sws);
    return cover_img;
}

bool OpenController::PrepareVideoDecoder(const OpenPrepareParams& params, AVFormatContext* fmt, int video_index,
                                         const AVCodec* best_video_codec, std::unique_ptr<VideoDecoder>& out_decoder,
                                         QString& out_error) {
    out_decoder = std::make_unique<VideoDecoder>();
    AVStream* video_stream = fmt->streams[video_index];
    if (!video_stream || !video_stream->codecpar) {
        out_error = QStringLiteral("视频流编解码参数不可用");
        return false;
    }

    // 尝试硬件解码
    // 宏块分析依赖软件解码导出的运动矢量 side data, 硬件解码器不产出该数据,
    // 因此启用宏块分析时直接走软件解码路径。
    if (params.prefer_hw_decoding && !params.macroblock_analysis) {
        // VAAPI / D3D11VA / CUDA / QSV ...
        for (auto hw_type : VideoDecoder::GetAvailableHwDeviceTypes()) {
            if (out_decoder->InitializeWithHw(video_stream->codecpar, hw_type)) {
                LOG_INFO("HW decoding initialized: " + std::string(av_hwdevice_get_type_name(hw_type)));
                LOG_INFO("Video decoder initialized: " + std::to_string(out_decoder->GetWidth()) + "x" +
                         std::to_string(out_decoder->GetHeight()) + " (HW)");
                return true;
            }
        }
        LOG_WARN("HW decoding not available, falling back to software");
    }

    // 软件解码回退
    const AVCodec* video_codec = best_video_codec;
    if (!video_codec)
        video_codec = avcodec_find_decoder(video_stream->codecpar->codec_id);
    if (!video_codec) {
        out_error = QString("找不到视频解码器 (codec_id=%1)").arg(avcodec_get_name(video_stream->codecpar->codec_id));
        return false;
    }
    AVCodecContext* video_codec_ctx = avcodec_alloc_context3(video_codec);
    if (!video_codec_ctx) {
        out_error = QStringLiteral("无法创建视频解码器上下文");
        return false;
    }
    int ret = avcodec_parameters_to_context(video_codec_ctx, video_stream->codecpar);
    if (ret < 0) {
        avcodec_free_context(&video_codec_ctx);
        out_error = QString("复制视频编解码参数失败: %1").arg(AvErrorString(ret));
        return false;
    }
    if (video_stream->time_base.den != 0) {
        video_codec_ctx->pkt_timebase = video_stream->time_base;
        video_codec_ctx->time_base = video_stream->time_base;
    }
    // 导出运动矢量 side data (供宏块分析使用)。
    // 注意: 软件解码才会产出 AV_FRAME_DATA_MOTION_VECTORS; 硬件解码不导出该 side data。
    video_codec_ctx->export_side_data |= AV_CODEC_EXPORT_DATA_MVS;
    ret = avcodec_open2(video_codec_ctx, video_codec, nullptr);
    if (ret < 0) {
        avcodec_free_context(&video_codec_ctx);
        out_error = QString("打开视频解码器失败 (%1): %2").arg(avcodec_get_name(video_codec->id), AvErrorString(ret));
        return false;
    }
    if (!out_decoder->InitializeFromContext(video_codec_ctx)) {
        avcodec_free_context(&video_codec_ctx);
        out_error = QStringLiteral("初始化视频解码器失败");
        return false;
    }
    LOG_INFO("Video decoder initialized: " + std::to_string(out_decoder->GetWidth()) + "x" +
             std::to_string(out_decoder->GetHeight()) + " (SW)");
    return true;
}

bool OpenController::PrepareAudioDecoder(const OpenPrepareParams& params, AVFormatContext* fmt, int audio_index,
                                         std::unique_ptr<AudioDecoder>& out_decoder,
                                         std::unique_ptr<AudioOutput>& out_output, QString& out_error) {
    out_decoder = std::make_unique<AudioDecoder>();
    AVStream* audio_stream = fmt->streams[audio_index];
    if (!audio_stream->codecpar) {
        out_error = QStringLiteral("音频流编解码参数不可用");
        return false;
    }
    if (!out_decoder->Initialize(audio_stream->codecpar)) {
        out_error = QStringLiteral("初始化音频解码器失败");
        return false;
    }
    LOG_INFO("Audio decoder initialized");

    // 初始化音频输出设备（平台原生后端: WASAPI / ALSA / AudioQueue）:
    // 解码后的 PCM 由音频线程主动 pull。
    // 走异步打开: Windows(WASAPI) 首次打开音频设备实测 ~1s，
    // 同步调用会把"打开文件"整段卡住。设备就绪前送进来的 PCM 由 Enqueue()
    // 短暂等待设备（有上限），不再直接丢弃 —— 否则短音频会整段无声。
    // 传进去的是**源**采样率/声道数: 设备要是只接受自己的格式（混音器常见
    // 48 kHz / float32），由 AudioOutput 出口处转换，解码链路不用跟着改。
    auto audio_output = std::make_unique<AudioOutput>();
    audio_output->SetVolume(params.volume_percent / 100.0);
    audio_output->OpenAsync(out_decoder->GetSampleRate(), out_decoder->GetChannels());
    out_output = std::move(audio_output);
    return true;
}

} // namespace player
} // namespace videoeye
