#include "core/player/PlaybackSession.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include <QImage>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include "core/domain/model/ImageBudget.h"
#include "core/domain/model/ImageDemuxer.h"
#include "core/player/BareStreamUtils.h"
#include "infrastructure/logging/Logger.h"

#ifdef _WIN32
#include "core/player/D3D11VideoConverter.h"
#endif

namespace videoeye {
namespace player {

namespace {
using SteadyClock = std::chrono::steady_clock;

// 裸视频 ES 的定位兜底：按总时长把目标时间换算成字节偏移，直接移动 AVIO。
// 偏移是估算的（变码率有误差），所以再向后续找一小段，尽量落在关键帧上 ——
// 落在 GOP 中间时解码器要等下一个 IDR 才出画面。
bool TryByteSeek(AVFormatContext* format_ctx, int video_stream_index, int64_t target_ms, int64_t duration_ms) {
    if (!format_ctx || !format_ctx->pb || duration_ms <= 0 || video_stream_index < 0)
        return false;
    if (!bare_stream::IsBareVideoEs(format_ctx))
        return false;
    const int64_t file_size = avio_size(format_ctx->pb);
    if (file_size <= 0)
        return false;

    const int64_t offset = bare_stream::ComputeByteSeekOffset(file_size, target_ms, duration_ms);
    if (avio_seek(format_ctx->pb, offset, SEEK_SET) < 0)
        return false;
    avformat_flush(format_ctx);

    // 有界向后续找同步包：2 MiB / 300 包 / 100ms 封顶，找不到就按原偏移解码。
    constexpr int64_t kMaxScanBytes = 2 * 1024 * 1024;
    constexpr int kMaxScanPackets = 300;
    constexpr int64_t kMaxScanUs = 100 * 1000;
    AVPacket* probe = av_packet_alloc();
    if (probe) {
        int64_t sync_pos = offset;
        int64_t scanned = 0;
        int packets = 0;
        const int64_t begin_us = av_gettime_relative();
        while (scanned < kMaxScanBytes && packets < kMaxScanPackets && av_gettime_relative() - begin_us < kMaxScanUs) {
            const int64_t packet_pos = avio_tell(format_ctx->pb);
            if (av_read_frame(format_ctx, probe) < 0)
                break;
            const bool is_video_key =
                probe->stream_index == video_stream_index && (probe->flags & AV_PKT_FLAG_KEY) != 0;
            scanned += probe->size;
            ++packets;
            av_packet_unref(probe);
            if (is_video_key && packet_pos >= 0) {
                sync_pos = packet_pos;
                break;
            }
        }
        av_packet_free(&probe);
        if (avio_seek(format_ctx->pb, sync_pos, SEEK_SET) < 0)
            return false;
    }
    avformat_flush(format_ctx);
    return true;
}

} // namespace

PlaybackSession::PlaybackSession(QObject* parent) : QObject(parent) {
}

PlaybackSession::~PlaybackSession() {
    // 必须先停线程: 它持有 this 与 FFmpeg 上下文, 晚一步就是野指针。
    // 但析构期**不能**发 StateChanged：走到这里时宿主 MediaPlayer 与它的接收者
    // 都在析构，信号打进 UI 槽就是野指针 —— 实测关窗 exit 0xC0000005。
    // 用户主动关窗时 ~MainWindow 已经 Stop 过一次（那次发信号才是对的）。
    Stop(/*notify_state_change=*/false);
    Release();
}

void PlaybackSession::SetHooks(Hooks hooks) {
    hooks_ = std::move(hooks);
}

// --- 媒体资源 ---

void PlaybackSession::AdoptFormatContext(AVFormatContext* ctx) {
    if (format_ctx_ && format_ctx_ != ctx) {
        avformat_close_input(&format_ctx_);
    }
    format_ctx_ = ctx;
}

void PlaybackSession::SetStreamIndices(int video_index, int audio_index) {
    video_stream_index_ = video_index;
    audio_stream_index_ = audio_index;
}

void PlaybackSession::SetVideoDecoder(std::unique_ptr<VideoDecoder> decoder) {
    video_decoder_ = std::move(decoder);
}

void PlaybackSession::SetAudioDecoder(std::unique_ptr<AudioDecoder> decoder) {
    audio_decoder_ = std::move(decoder);
}

void PlaybackSession::SetAudioOutput(std::unique_ptr<AudioOutput> output) {
    audio_output_ = std::move(output);
}

void PlaybackSession::Release() {
    if (format_ctx_) {
        avformat_close_input(&format_ctx_);
        format_ctx_ = nullptr;
    }
    video_decoder_.reset();
    audio_decoder_.reset();
    // 同 Stop(): 设备可能还在异步初始化，不能在这个线程上 join 打开线程。
    if (audio_output_)
        audio_output_->StopOrRetire(audio_output_);
    video_stream_index_ = -1;
    audio_stream_index_ = -1;
    // 换媒体后旧的逐帧锚点与请求都已失效。
    pending_step_.store(0);
    last_video_ts_sec_.store(std::numeric_limits<double>::quiet_NaN());
}

// --- 播放控制 ---

bool PlaybackSession::Play() {
    if (!format_ctx_)
        return false;
    if (state_.load() == model::PlayerState::Playing)
        return true;
    // 恢复播放会覆盖逐帧意图：残留的步进请求会让播放中突然"跳一帧"。
    pending_step_.store(0);

    // 状态迁移与 cv_ 唤醒必须在同一把锁里完成。
    // 否则解码线程可能已经求值完谓词、正准备进阻塞，唤醒却在它之前落到空处 ——
    // 这一次通知就丢了，等待线程永久挂住（表现为 Pause 后 Play 失效、Stop 卡在 join）。
    if (state_.load() == model::PlayerState::Paused) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            should_stop_.store(false);
            state_.store(model::PlayerState::Playing);
            cv_.notify_one();
        }
        emit StateChanged(state_.load());
        if (audio_output_)
            audio_output_->Play();
        return true;
    }

    if (decode_thread_.joinable())
        decode_thread_.join();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        should_stop_.store(false);
        state_.store(model::PlayerState::Playing);
        cv_.notify_one();
    }
    emit StateChanged(state_.load());
    if (audio_output_)
        audio_output_->Play();
    decode_thread_ = std::thread(&PlaybackSession::DecodeThread, this);
    LOG_INFO("PlaybackSession: decode thread started");
    return true;
}

void PlaybackSession::Pause() {
    if (state_.load() == model::PlayerState::Playing) {
        {
            // 同上: 状态迁移 + 唤醒在锁内, 消除丢失唤醒的窗口
            std::lock_guard<std::mutex> lock(mutex_);
            state_.store(model::PlayerState::Paused);
            cv_.notify_one();
        }
        emit StateChanged(state_.load());
        if (audio_output_)
            audio_output_->Pause();
    }
}

void PlaybackSession::RequestFrameRefresh() {
    // 只是把请求标记 + 唤醒解码线程；消费与"要不要分析"由暂停分支和 hook 决定。
    std::lock_guard<std::mutex> lock(mutex_);
    refresh_requested_.store(true);
    cv_.notify_one();
}

void PlaybackSession::Stop(bool notify_state_change) {
    {
        // 状态迁移 + 唤醒进同一把锁: 解码线程要么在进阻塞前看到 new 状态,
        // 要么在阻塞中被这次唤醒叫醒 —— 不会再出现"通知打在没人的地方"。
        std::lock_guard<std::mutex> lock(mutex_);
        should_stop_.store(true);
        state_.store(model::PlayerState::Stopped);
        cv_.notify_one();
    }
    // 先停设备, 唤醒可能在 Enqueue 中阻塞的解码线程。
    // 设备还在异步初始化时 Stop() 里要 join 打开线程（Windows 首次打开可达 1 s），
    // 而本函数是从 UI 线程（停播 / 换文件）调用的 —— 走 StopOrRetire，把等待与
    // 销毁挪到后台收尾池，避免界面卡住。
    if (audio_output_)
        audio_output_->StopOrRetire(audio_output_);
    if (decode_thread_.joinable() && decode_thread_.get_id() != std::this_thread::get_id()) {
        decode_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_seek_.store(false);
        pending_step_.store(0);
        seek_request_ms_ = 0.0;
    }
    drop_until_sec_.store(-1.0);
    last_video_ts_sec_.store(std::numeric_limits<double>::quiet_NaN());
    audio_output_.reset();
    current_position_ms_.store(0);
    if (notify_state_change) {
        emit StateChanged(state_.load());
    }
}

bool PlaybackSession::RestartFromStart() {
    if (!format_ctx_)
        return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 只投递"回到 0"的请求，真正执行 av_seek_frame 的仍是解码线程。
        pending_seek_mode_.store(model::SeekMode::NearestKeyframe);
        seek_request_ms_ = 0.0;
        pending_seek_.store(true);
    }
    return Play();
}

void PlaybackSession::Seek(int position_ms, model::SeekMode mode) {
    const int target_ms = duration_ms_ > 0 ? std::clamp(position_ms, 0, duration_ms_) : std::max(0, position_ms);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!format_ctx_)
            return;
        // 裸流没有容器时长/索引，av_seek_frame 必然失败。直接给出明确原因，
        // 不投递请求、也不改动当前位置（否则进度条先跳到目标、下一帧又弹回来）。
        if (duration_ms_ <= 0) {
            emit Error(QStringLiteral("当前媒体没有时长或索引信息，不支持拖动定位（常见于裸流/直播流）"));
            return;
        }
        // 只投递 seek 请求: AVFormatContext 由解码线程独占调用 av_seek_frame / av_read_frame,
        // 避免 UI 线程与解码线程并发访问同一个 FFmpeg 上下文。
        pending_seek_mode_.store(mode);
        seek_request_ms_ = target_ms;
        pending_seek_.store(true);
        // 唤醒与置位在同一把锁内: 解码线程正卡在 Pause 分支的 cv_.wait 上,
        // 只置标志不唤醒, 这个定位请求就会一直排着不执行。
        cv_.notify_one();
    }
    // 丢弃已缓冲的旧音频, 避免 seek 后播放过期声音
    if (audio_output_)
        audio_output_->Clear();
    current_position_ms_.store(target_ms);
    emit PositionChanged(current_position_ms_.load(), duration_ms_);
}

void PlaybackSession::StepFrame(int direction) {
    if (direction == 0 || !format_ctx_ || video_stream_index_ < 0) {
        return;
    }
    // 播放中先暂停：逐帧是"定位"操作，继续播放会让画面立刻被下一帧盖住。
    if (state_.load() == model::PlayerState::Playing) {
        Pause();
    }
    const int step = direction > 0 ? 1 : -1;
    // 显式 Stop 已经释放了音频输出（线程也已 join）：再直接起解码线程会变成
    // "画面能走、声音没了"。这种情况让用户重新点播放（重开媒体）。
    // 播到结尾也停在 Stopped，但线程仍 joinable —— 那条路径下面会回收后重起。
    if (state_.load() == model::PlayerState::Stopped && !decode_thread_.joinable()) {
        return;
    }
    // 解码线程只在"暂停且仍在运行"时能消费步进请求。播到结尾后线程会自行退出
    // （state=Stopped，但 joinable 仍为 true），必须回收后重起，否则请求投出去没人处理。
    if (!decode_thread_.joinable() || state_.load() != model::PlayerState::Paused) {
        if (decode_thread_.joinable()) {
            decode_thread_.join();
        }
        // 还没开始播放过（Idle / Stopped / EOF）: 直接以"暂停"状态起解码线程。
        // 用 Paused 而不是先 Play 再 Pause，免得中间漏出去几帧把位置冲掉。
        {
            std::lock_guard<std::mutex> lock(mutex_);
            should_stop_.store(false);
            state_.store(model::PlayerState::Paused);
            pending_step_.store(step);
            cv_.notify_one();
        }
        emit StateChanged(model::PlayerState::Paused);
        decode_thread_ = std::thread(&PlaybackSession::DecodeThread, this);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_step_.store(step);
        cv_.notify_one();
    }
}

void PlaybackSession::SetIdle() {
    state_.store(model::PlayerState::Idle, std::memory_order_release);
    emit StateChanged(state_.load());
}

void PlaybackSession::SetVolume(double volume_0_1) {
    if (audio_output_)
        audio_output_->SetVolume(volume_0_1);
}

void PlaybackSession::ResetSyncTimestamps() {
    last_video_sync_ts_ = std::numeric_limits<double>::quiet_NaN();
    last_audio_sync_ts_ = std::numeric_limits<double>::quiet_NaN();
}

// --- 解码线程 ---

void PlaybackSession::EmitPositionIfNeeded(double timestamp_seconds, int& last_emitted_ms) {
    if (!std::isfinite(timestamp_seconds))
        return;
    current_position_ms_.store(static_cast<int>(timestamp_seconds * 1000.0));
    const int pos = current_position_ms_.load();
    int diff = pos - last_emitted_ms;
    if (diff < 0)
        diff = -diff;
    if (last_emitted_ms < 0 || diff >= 100) {
        last_emitted_ms = pos;
        emit PositionChanged(pos, duration_ms_);
    }
}

void PlaybackSession::DecodeThread() {
    LOG_INFO("DecodeThread START");
    AVPacket* packet = av_packet_alloc();
    model::FrameData frame_data;
    SwsContext* sws_ctx = nullptr;
    int sws_src_w = 0, sws_src_h = 0, sws_src_fmt = AV_PIX_FMT_NONE;
    std::vector<std::uint8_t> audio_buffer(192000);
    int last_emitted_position_ms = -1;
    std::int64_t decoded_frames = 0;
    // 裸流（Annex-B ES）没有容器时间轴，包 pts/dts 恒为 NOPTS。按 packet->duration
    // 累加补出单调时间戳，否则 PaceTo 全程不 sleep（全速快放）、位置恒 0。
    RawStreamTimestampFiller raw_ts_filler;
    bool logged_raw_timestamp_synthesis = false;
    // 当前包的时间戳（秒）：解码器没能从裸流推出帧时间戳时，作为帧交付的兜底基准。
    double current_packet_ts_sec = std::numeric_limits<double>::quiet_NaN();

    try {
        const int clock_stream_index = SelectPlaybackClockStreamIndex(audio_stream_index_, video_stream_index_);
        const bool enable_pacing = (clock_stream_index >= 0);
        const bool frame_paced_video = (clock_stream_index >= 0 && clock_stream_index == video_stream_index_);
        PlaybackClock playback_clock;
        playback_clock.Reset();
        // 本轮（含每次循环重启）已读到的包数。动图循环重启后若仍是 0，说明这个
        // demuxer 的 seek 只返回成功但读不出数据，继续循环就是空转。
        std::int64_t packets_since_restart = 0;

        // 逐帧步进状态（只在解码线程内读写；UI 线程只投递 pending_step_）。
        // step_active 期间只交付目标帧：下一帧跳过中间帧，上一帧把中间帧只画不分析。
        int step_direction = 0;
        double step_anchor_sec = 0.0;
        double step_last_rendered_ts = std::numeric_limits<double>::quiet_NaN();
        bool step_target_delivered = false;
        bool step_active = false;
        bool step_catching_up = false;
        // 还没有任何一帧交付过（刚打开、未播放）：步进先把第一帧解出来，
        // 否则"下一帧"会从 0 往后跳、第一帧永远看不到。
        bool step_first_frame_mode = false;

        auto process_pending_seek = [&]() {
            double target_ms = 0.0;
            model::SeekMode mode = model::SeekMode::NearestKeyframe;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!pending_seek_.load()) {
                    return false;
                }
                target_ms = seek_request_ms_;
                mode = pending_seek_mode_.load();
                pending_seek_.store(false);
            }

            if (!format_ctx_) {
                return true;
            }

            av_packet_unref(packet);
            const std::int64_t timestamp = static_cast<std::int64_t>(target_ms) * 1000LL;
            const int flags = AVSEEK_FLAG_BACKWARD;
            const int ret = av_seek_frame(format_ctx_, -1, timestamp, flags);
            bool byte_seek_used = false;
            if (ret < 0) {
                // 裸视频 ES 没有索引，av_seek_frame 必然失败；按估算总时长把目标时间
                // 换算成字节偏移兜底（总时长不可用时才真的不支持拖动）。
                byte_seek_used =
                    TryByteSeek(format_ctx_, video_stream_index_, static_cast<int64_t>(target_ms), duration_ms_);
                if (!byte_seek_used) {
                    drop_until_sec_.store(-1.0);
                    emit Error(QStringLiteral("定位失败：该流不支持随机访问（可能缺少索引或为直播流）"));
                    return true;
                }
            }

            if (video_decoder_)
                video_decoder_->Flush();
            if (audio_decoder_)
                audio_decoder_->Flush();

            // 按字节定位后新读到的包仍然没有 pts/dts，合成时间轴必须从目标位置继续，
            // 否则画面/进度条会从片头重新累加（"拖到 90 秒又跳回 0"）。
            if (byte_seek_used && video_stream_index_ >= 0 &&
                video_stream_index_ < static_cast<int>(format_ctx_->nb_streams)) {
                const AVRational time_base = format_ctx_->streams[video_stream_index_]->time_base;
                raw_ts_filler.Rebase(video_stream_index_,
                                     bare_stream::MsToStreamTicks(static_cast<std::int64_t>(target_ms), time_base));
                current_packet_ts_sec = target_ms / 1000.0;
            }

            // 定位后重置流统计: 统计语义是"自上次打开/定位起的当前片段", 而非全片累计。
            // 放在 seek 成功 + 解码器 flush 之后, 保证旧位置的残留包不会被计入新片段。
            if (hooks_.on_seek_done)
                hooks_.on_seek_done(target_ms, mode);

            // 定位之后必须重置播放时钟, 把新位置作为新的时间基准。
            // 否则 PaceTo 仍按"视频起点"计算需要 sleep 的时长, 产生长达 (目标时间戳 - 起点)
            // 秒的 sleep —— 解码线程被睡死, 画面/进度条冻结。
            playback_clock.Reset();
            drop_until_sec_.store((mode == model::SeekMode::ExactFrame) ? (target_ms / 1000.0) : -1.0);
            // 定位后旧锚点失效：等第一帧真正交付时再写回，逐帧步进才不会按旧位置算。
            last_video_ts_sec_.store(std::numeric_limits<double>::quiet_NaN());
            current_position_ms_.store(static_cast<int>(target_ms));
            last_emitted_position_ms = static_cast<int>(target_ms);
            emit PositionChanged(current_position_ms_.load(), duration_ms_);
            return true;
        };

        // ---- GPU 侧画面转换（仅 Windows + D3D11VA）----
        //
        // 硬解帧本来就躺在显存里: 老路径要先把整幅 NV12 下到内存、memcpy 进
        // FrameData、最后用 sws_scale 在 CPU 上转 BGRA —— 一个 4K 帧要多搬
        // 约 45MB。这里改成让显卡的 VideoProcessor 直接转出 BGRA, CPU 只回读
        // 最终图像, 下载与 sws 全省掉。
        // 需要读像素的分析(场景切换 / 画面质量 / 宏块)开着时整帧回落 CPU 路径,
        // 判定见 receive_video_frame 的 wants_cpu_pixels。
#ifdef _WIN32
        bool gpu_render = false;
        D3D11VideoConverter gpu_converter;
        if (video_decoder_ && video_decoder_->GetHwDeviceType() == AV_HWDEVICE_TYPE_D3D11VA &&
            video_decoder_->hw_device_ctx()) {
            gpu_render = gpu_converter.Initialize(video_decoder_->hw_device_ctx());
        }
#endif
        // 本轮交付的硬件帧(GPU 路径)。交付完必须立刻放手: 长时间占着解码器
        // 帧池里的纹理会让硬解停止出帧。unique_ptr 保证中途 return / 异常也不漏。
        struct AvFrameReleaser {
            void operator()(AVFrame* frame) const {
                if (frame)
                    av_frame_free(&frame);
            }
        };
        std::unique_ptr<AVFrame, AvFrameReleaser> current_hw_frame;
        // 取一帧交给交付路径。GPU 路径下帧不下载到内存, 由交付逻辑决定是否回读。
        auto receive_video_frame = [&](model::FrameData& out) -> bool {
            current_hw_frame.reset();
#ifdef _WIN32
            const bool want_pixels = hooks_.wants_cpu_pixels && hooks_.wants_cpu_pixels();
            if (gpu_render && !want_pixels) {
                AVFrame* raw = nullptr;
                if (!video_decoder_->ReceiveRawFrame(raw))
                    return false;
                // 元数据(宽高/pts/时间戳)与 CPU 路径完全一致: 帧表、时间轴只读这些。
                video_decoder_->FillFrameInfo(raw, out);
                current_hw_frame.reset(raw);
                return true;
            }
#endif
            return video_decoder_->ReceiveFrame(out);
        };

        // ---- 单帧交付（主循环与 EOF 排空共用）----
        //
        // 尾帧排空必须走**同一条**渲染/上报路径: 另写一份排空逻辑等于给
        // "最后一帧"维护第二套 sws / 分析 / 音频入队行为，两边迟早不一致。
        // pkt 只作为分析侧回调的上下文（排空阶段没有"当前包"，可传 nullptr）。
        //
        // out_size 提到 lambda 外面: 解码器输出与 swr 冲刷都写它，交付逻辑只认它。
        int out_size = 0;
        // 渲染预算只在首次越界时记一条日志: 畸形流每帧都超限，逐帧刷日志会淹没有用信息。
        bool render_budget_reported = false;
        auto deliver_video_frame = [&](const AVPacket* pkt) {
            double frame_ts = frame_data.timestamp;
            if (format_ctx_ && video_stream_index_ >= 0) {
                AVStream* vs = format_ctx_->streams[video_stream_index_];
                if (vs && vs->time_base.den != 0 && frame_data.pts != AV_NOPTS_VALUE) {
                    frame_ts = frame_data.pts * av_q2d(vs->time_base);
                }
            }
            if (frame_data.pts == AV_NOPTS_VALUE && std::isfinite(current_packet_ts_sec)) {
                // 裸流：解码器也没有 best_effort_timestamp（实测 Annex-B 恒 NOPTS），
                // 用 RawStreamTimestampFiller 合成的包时间戳兜底。否则 frame_ts 恒 0，
                // PaceTo 不会 sleep、进度条停在 0、A/V 同步采样也拿不到有效样本。
                frame_ts = current_packet_ts_sec;
            }
            frame_data.timestamp = frame_ts;
            // 精确帧定位: 从关键帧向前逐帧解码到目标时间戳。
            // 追赶阶段放行显示(画面快速前进到目标, 不再冻结), 但跳过分析开销
            // (由 catching_up 告知分析侧); 越过目标帧后清除标志。
            if (drop_until_sec_.load() >= 0.0 && frame_ts + 0.001 >= drop_until_sec_.load()) {
                drop_until_sec_.store(-1.0);
            }

            // 逐帧步进：锚点前后 epsilon 内的都算"当前帧"。
            //   下一帧：跳过当前帧及更早的帧，交付第一帧更晚的；
            //   上一帧：目标前的帧照常画出（最后一帧就是上一帧），但跳过分析；
            //           回到当前帧时停止，且不再画它。
            if (step_active) {
                constexpr double kStepEpsilonSec = 0.0005;
                if (step_first_frame_mode) {
                    // 第一帧模式：解码出的第一帧就是目标，不做时间戳比较。
                    step_target_delivered = true;
                } else if (step_direction > 0) {
                    if (frame_ts <= step_anchor_sec + kStepEpsilonSec) {
                        return;
                    }
                    step_target_delivered = true;
                } else {
                    if (frame_ts >= step_anchor_sec - kStepEpsilonSec) {
                        step_target_delivered = true;
                        return;
                    }
                    step_catching_up = true;
                }
            }
            // 记录"当前画面上那一帧"的时间戳：这是逐帧步进的唯一定位锚点。
            last_video_ts_sec_.store(frame_ts, std::memory_order_relaxed);
            if (step_active) {
                step_last_rendered_ts = frame_ts;
            }

            if (frame_paced_video && !step_active) {
                playback_clock.PaceTo(frame_ts);
                EmitPositionIfNeeded(frame_ts, last_emitted_position_ms);
            }
            if (!step_active) {
                last_video_sync_ts_ = frame_ts;
                if (std::isfinite(last_audio_sync_ts_) && hooks_.on_sync_sample) {
                    hooks_.on_sync_sample(last_audio_sync_ts_, last_video_sync_ts_, false);
                }
            }

            // 画面输出只有一条路径: 转成 QImage -> FrameReady。
            // 播放区隐藏时整段跳过: 解码、实时分析、音频均不受影响。
            if (!rendering_suppressed_.load(std::memory_order_relaxed)) {
                QImage rendered;
#ifdef _WIN32
                // GPU 路径: 硬解帧不落地内存, 直接在显存里转成 BGRA 再回读。
                if (gpu_render && current_hw_frame) {
                    rendered = gpu_converter.Convert(current_hw_frame.get(), frame_data.width, frame_data.height);
                }
#endif
                if (!rendered.isNull()) {
                    emit FrameReady(rendered);
                    if (++decoded_frames % 120 == 0) {
                        LOG_INFO("DecodeThread heartbeat: frames=" + std::to_string(decoded_frames) +
                                 " pos_ms=" + std::to_string(current_position_ms_.load()));
                    }
                } else {
                    // GPU 转换不可用 / 这一帧不支持(如 HDR): 先把帧下载到内存,
                    // 再走原来的 sws 路径 —— 只在 GPU 路径下需要下载。
                    if (!frame_data.data[0] && current_hw_frame) {
                        const double delivered_ts = frame_data.timestamp;
                        if (video_decoder_->ExportFrame(current_hw_frame.get(), frame_data)) {
                            // 交付用的时间戳已经过裸流/包时间戳兜底, 不能被下载结果覆盖。
                            frame_data.timestamp = delivered_ts;
                        }
                    }
                    // 与 OnVideoFrame 的判空保持一致: 格式合法但像素平面为空 /
                    // 宽高为 0 的帧(畸形帧或异常像素格式)不能交给 sws_scale,
                    // 否则会拿空 src_data[0] 段错误, 且不在 try/catch 内 -> 整进程崩。
                    //
                    // 还要先过像素预算：这里是要按 4 B/px 分配 QImage 的地方，畸形流或
                    // 超大静图能一次要几 GiB。正常图片在打开阶段就被拒了（见
                    // OpenController::Prepare），这条只是渲染线程的最后一道内存防线。
                    bool render_budget_ok = true;
                    if (frame_data.format >= 0 && frame_data.data[0] && frame_data.width > 0 && frame_data.height > 0) {
                        if (model::ExceedsImagePixelBudget(frame_data.width, frame_data.height)) {
                            render_budget_ok = false;
                            // 不 emit Error: 那条路径会弹模态框，逐帧弹会把界面直接锁死。
                            if (!render_budget_reported) {
                                render_budget_reported = true;
                                LOG_ERROR("Render skipped: frame " + std::to_string(frame_data.width) + "x" +
                                          std::to_string(frame_data.height) + " exceeds render budget (" +
                                          std::to_string(model::kMaxRenderImagePixels) + " px)");
                            }
                        } else if (sws_src_w != frame_data.width || sws_src_h != frame_data.height ||
                                   sws_src_fmt != frame_data.format) {
                            sws_src_w = frame_data.width;
                            sws_src_h = frame_data.height;
                            sws_src_fmt = frame_data.format;
                        }
                        if (render_budget_ok) {
                            sws_ctx = sws_getCachedContext(sws_ctx, frame_data.width, frame_data.height,
                                                           static_cast<AVPixelFormat>(frame_data.format),
                                                           frame_data.width, frame_data.height, AV_PIX_FMT_BGRA,
                                                           SWS_BILINEAR, nullptr, nullptr, nullptr);
                        }
                    }
                    if (render_budget_ok && sws_ctx) {
                        QImage qimage(frame_data.width, frame_data.height, QImage::Format_ARGB32);
                        if (!qimage.isNull()) {
                            std::uint8_t* dst_slices[4] = {qimage.bits(), nullptr, nullptr, nullptr};
                            int dst_linesize[4] = {static_cast<int>(qimage.bytesPerLine()), 0, 0, 0};
                            sws_scale(sws_ctx, frame_data.data, frame_data.linesize, 0, frame_data.height, dst_slices,
                                      dst_linesize);
                            emit FrameReady(qimage);
                            if (++decoded_frames % 120 == 0) {
                                LOG_INFO("DecodeThread heartbeat: frames=" + std::to_string(decoded_frames) +
                                         " pos_ms=" + std::to_string(current_position_ms_.load()));
                            }
                        }
                    }
                }
            }

            if (hooks_.on_video_frame) {
                VideoFrameContext ctx;
                ctx.frame = &frame_data;
                // GPU 路径下像素没落到内存: 把硬件帧当"原始帧"递下去(它带着 pts /
                // best_effort / 帧类型), 只读元数据的分析照常工作; 需要像素的分析
                // 由 wants_cpu_pixels 保证走 CPU 帧, 此时给的是可读的那一帧。
                ctx.raw_frame = frame_data.data[0] ? video_decoder_->GetLastRawFrame() : current_hw_frame.get();

                // 排空阶段没有"当前包": 传 nullptr 而不是把上一包的残壳递下去
                ctx.packet = pkt;
                ctx.format_ctx = format_ctx_;
                ctx.decoder = video_decoder_.get();
                ctx.video_stream_index = video_stream_index_;
                ctx.timestamp_seconds = frame_ts;
                ctx.catching_up = (drop_until_sec_.load() >= 0.0) || step_catching_up;
                hooks_.on_video_frame(ctx);
            }
        };

        // 音频单帧交付：out_size / audio_buffer 由调用方填好（解码器输出或 swr 冲刷）。
        auto deliver_audio_frame = [&](const AVPacket* pkt, double packet_ts_sec) {
            // 精确帧定位追赶阶段 / 拖动进度条期间: 丢弃音频输出与分析事件, 避免过期声音。
            // 越过目标时间戳后必须像视频路径一样把标志清掉: 原来只有视频分支清,
            // 纯音频流(永远等不到视频帧来清)会一直停在丢弃状态 —— 音频永久静音,
            // 剩下的视频帧也因 catching_up 恒真而关掉全部视频分析。
            if (drop_until_sec_.load() >= 0.0 && packet_ts_sec + 0.001 >= drop_until_sec_.load()) {
                drop_until_sec_.store(-1.0);
            }

            if (drop_until_sec_.load() >= 0.0 || drag_seeking_.load())
                return;

            const std::int64_t frame_pts = static_cast<std::int64_t>(audio_decoder_->GetLastFramePts());
            double ts = current_position_ms_.load() / 1000.0;
            if (format_ctx_ && audio_stream_index_ >= 0) {
                AVStream* as = format_ctx_->streams[audio_stream_index_];
                if (as && as->time_base.den != 0 && frame_pts != AV_NOPTS_VALUE) {
                    ts = frame_pts * av_q2d(as->time_base);
                } else if (std::isfinite(packet_ts_sec)) {
                    ts = packet_ts_sec;
                }
            } else if (std::isfinite(packet_ts_sec)) {
                ts = packet_ts_sec;
            }

            last_audio_sync_ts_ = ts;
            if (std::isfinite(last_video_sync_ts_) && hooks_.on_sync_sample) {
                hooks_.on_sync_sample(last_audio_sync_ts_, last_video_sync_ts_, true);
            }

            // 推送 PCM 到环形缓冲，由音频后端线程 pull 播放
            bool enqueued = false;
            double level = 0.0;
            if (out_size >= static_cast<int>(sizeof(std::int16_t))) {
                if (audio_output_) {
                    audio_output_->Enqueue(audio_buffer.data(), out_size);
                }
                enqueued = true;

                const std::int16_t* samples = reinterpret_cast<const std::int16_t*>(audio_buffer.data());
                const int sample_count = out_size / static_cast<int>(sizeof(std::int16_t));
                long double sumsq = 0.0;
                for (int i = 0; i < sample_count; ++i) {
                    const long double s = static_cast<long double>(samples[i]);
                    sumsq += s * s;
                }
                if (sample_count > 0) {
                    level = std::sqrt(static_cast<double>(sumsq / sample_count)) / 32768.0;
                    level = std::clamp(level, 0.0, 1.0);
                }
            }

            if (hooks_.on_audio_frame) {
                AudioFrameContext ctx;
                ctx.packet = pkt;
                ctx.format_ctx = format_ctx_;
                ctx.decoder = audio_decoder_.get();
                ctx.samples = reinterpret_cast<const std::int16_t*>(audio_buffer.data());
                ctx.sample_count = out_size / static_cast<int>(sizeof(std::int16_t));
                ctx.sample_rate = audio_decoder_->GetLastFrameSampleRate();
                ctx.channels = std::max(1, audio_decoder_->GetLastFrameChannels());
                ctx.byte_count = out_size;
                ctx.frame_pts = frame_pts;
                ctx.timestamp_seconds = ts;
                ctx.level = level;
                ctx.audio_stream_index = audio_stream_index_;
                ctx.enqueued = enqueued;
                hooks_.on_audio_frame(ctx);
            }
        };

        // 暂停中的逐帧步进：从关键帧解到"当前帧 ± 一帧"，只把目标帧留在画面上。
        // 与精确帧 seek 的差别是锚点取**已交付画面的帧时间戳**，而不是进度条请求值 ——
        // 请求值可能落在两帧之间，按它加减一帧会重复或跳过画面。
        auto perform_step = [&](int direction) {
            if (!format_ctx_ || video_stream_index_ < 0 || !video_decoder_) {
                return;
            }
            const double displayed_ts = last_video_ts_sec_.load(std::memory_order_relaxed);
            const bool anchor_known = std::isfinite(displayed_ts);
            double anchor_sec = anchor_known ? displayed_ts : current_position_ms_.load() / 1000.0;
            // 刚打开还没播过：两个方向都先把第一帧解出来，避免"下一帧"跳过第一帧。
            const bool first_frame_mode = !anchor_known && current_position_ms_.load() <= 0;
            constexpr double kStepEpsilonSec = 0.0005;
            if (!first_frame_mode && direction < 0 && anchor_sec <= kStepEpsilonSec) {
                // 已在第一帧：没有上一帧可步进，保持当前画面。
                emit PositionChanged(current_position_ms_.load(), duration_ms_);
                return;
            }
            const double target_sec =
                first_frame_mode ? 0.0 : (direction > 0 ? anchor_sec + kStepEpsilonSec : anchor_sec - kStepEpsilonSec);
            const std::int64_t timestamp = static_cast<std::int64_t>(target_sec * AV_TIME_BASE);
            av_packet_unref(packet);
            const int seek_ret = av_seek_frame(format_ctx_, -1, timestamp, AVSEEK_FLAG_BACKWARD);
            bool byte_seek_used = false;
            if (seek_ret < 0) {
                byte_seek_used = TryByteSeek(format_ctx_, video_stream_index_,
                                             static_cast<std::int64_t>(target_sec * 1000.0), duration_ms_);
                if (!byte_seek_used) {
                    emit Error(QStringLiteral("当前媒体不支持逐帧步进（缺少可定位的索引）"));
                    return;
                }
            }
            video_decoder_->Flush();
            if (audio_decoder_) {
                audio_decoder_->Flush();
            }
            playback_clock.Reset();
            drop_until_sec_.store(-1.0);
            last_video_ts_sec_.store(std::numeric_limits<double>::quiet_NaN());
            // 裸流按字节定位后仍无 pts/dts：合成时间轴必须从目标位置续上，
            // 否则 frame_ts 会从片头重新累加，步进结果与画面对不上。
            if (byte_seek_used && video_stream_index_ >= 0 &&
                video_stream_index_ < static_cast<int>(format_ctx_->nb_streams)) {
                const AVRational time_base = format_ctx_->streams[video_stream_index_]->time_base;
                raw_ts_filler.Rebase(
                    video_stream_index_,
                    bare_stream::MsToStreamTicks(static_cast<std::int64_t>(target_sec * 1000.0), time_base));
                current_packet_ts_sec = target_sec;
            }
            // 步进本质是一次定位：让分析侧清掉与位置相关的旧状态（片段统计、场景基准），
            // 与进度条 seek 保持同一口径。
            if (hooks_.on_seek_done) {
                hooks_.on_seek_done(target_sec * 1000.0, model::SeekMode::ExactFrame);
            }

            step_direction = direction > 0 ? 1 : -1;
            step_anchor_sec = anchor_sec;
            step_last_rendered_ts = std::numeric_limits<double>::quiet_NaN();
            step_target_delivered = false;
            step_catching_up = false;
            step_first_frame_mode = first_frame_mode;
            step_active = true;

            while (!should_stop_.load() && !step_target_delivered) {
                const int ret = av_read_frame(format_ctx_, packet);
                if (ret < 0) {
                    break;
                }
                // 裸流没有容器时间轴：步进路径也要先合成，否则 frame_ts 会停在上一次的值。
                if (raw_ts_filler.Fill(packet, format_ctx_)) {
                    logged_raw_timestamp_synthesis = true;
                }
                current_packet_ts_sec = PacketTimestampSeconds(format_ctx_, packet);
                if (packet->stream_index == video_stream_index_) {
                    if (video_decoder_->SendPacket(packet)) {
                        while (!should_stop_.load() && receive_video_frame(frame_data)) {
                            deliver_video_frame(packet);
                            if (step_target_delivered) {
                                break;
                            }
                        }
                    }
                }
                // 步进只关心画面：音频包不解码、不入队，避免步进时冒出一小段声音。
                av_packet_unref(packet);
            }
            av_packet_unref(packet);
            step_active = false;
            step_catching_up = false;
            step_first_frame_mode = false;
            step_direction = 0;

            if (std::isfinite(step_last_rendered_ts)) {
                const int pos_ms = static_cast<int>(step_last_rendered_ts * 1000.0);
                current_position_ms_.store(pos_ms);
                emit PositionChanged(pos_ms, duration_ms_);
            } else {
                // 没找到目标画面（已是最后一帧 / 解码不出帧）：位置保持不变。
                emit PositionChanged(current_position_ms_.load(), duration_ms_);
            }
        };

        while (!should_stop_.load()) {
            if (process_pending_seek()) {
                continue;
            }

            if (state_.load() == model::PlayerState::Paused) {
                // 暂停中消费一次逐帧请求：移动一帧后继续等待，状态保持暂停。
                const int pending_step = pending_step_.exchange(0);
                if (pending_step != 0 && state_.load() == model::PlayerState::Paused && !should_stop_.load()) {
                    perform_step(pending_step);
                    continue;
                }
                // 暂停后不会再有帧回调，先让分析侧补发合并窗口里的最后一帧，
                // 否则暂停画面上的运动矢量会停在最多 100ms 之前的位置。
                if (hooks_.on_paused)
                    hooks_.on_paused();
                const auto pause_begin = SteadyClock::now();
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [this] {
                        return state_.load() != model::PlayerState::Paused || should_stop_.load() ||
                               pending_seek_.load() || refresh_requested_.load() || pending_step_.load() != 0;
                    });
                }
                // 暂停中开启分析时 UI 会请求"补采最后一帧"（见 RequestFrameRefresh）。
                // 只在仍然暂停且没在停止/定位时执行: 那两种情况下这帧已经过期了。
                const bool refresh = refresh_requested_.exchange(false);
                if (refresh && state_.load() == model::PlayerState::Paused && !should_stop_.load() &&
                    !pending_seek_.load() && hooks_.on_refresh_frame) {
                    hooks_.on_refresh_frame();
                }
                const auto pause_end = SteadyClock::now();
                if (enable_pacing)
                    playback_clock.OnPaused(pause_end - pause_begin);
                continue;
            }

            int ret = av_read_frame(format_ctx_, packet);
            if (ret >= 0)
                ++packets_since_restart;
            if (ret < 0) {
                // ❗ 三种"读不出包"必须分开，旧实现一律当"播到结尾"：
                //   * 用户停止 / avio 中断（AVERROR_EXIT）→ 静默退出，不算播完
                //   * 真 EOF → 先把解码器里压着的帧收干净，再宣布结束
                //   * 其它读取错误（磁盘掉了 / 解码器断了 / 文件被截断）→ 必须报错
                if (should_stop_.load() || ret == AVERROR_EXIT) {
                    LOG_INFO("DecodeThread: read aborted (cancel) -> exit");
                    break;
                }
                if (ret != AVERROR_EOF) {
                    LOG_ERROR("DecodeThread: av_read_frame failed, err=" + std::to_string(ret));
                    emit Error(QString("读取媒体数据失败（错误码 %1），播放已停止").arg(ret));
                    break;
                }

                LOG_INFO("DecodeThread: av_read_frame EOF -> draining decoders");
                // ---- EOF 收尾：送空包把解码器排空 ----
                // 不排空就发 PlaybackFinished 会丢尾部：带重排序的视频（B 帧）和
                // 有解码延迟的音频，最后几帧还压在解码器内部缓冲里，永远出不来。
                // avcodec_send_packet(ctx, nullptr) 是 FFmpeg 规定的"进入排空模式"，
                // 之后 receive 会一直给到 AVERROR_EOF。
                if (video_decoder_) {
                    video_decoder_->SendPacket(nullptr);
                    while (!should_stop_.load() && receive_video_frame(frame_data)) {
                        deliver_video_frame(nullptr);
                    }
                }
                if (audio_decoder_) {
                    audio_decoder_->SendPacket(nullptr);
                    while (!should_stop_.load() &&
                           audio_decoder_->ReceiveFrame(audio_buffer.data(), static_cast<int>(audio_buffer.size()),
                                                        out_size)) {
                        deliver_audio_frame(nullptr, current_position_ms_.load() / 1000.0);
                    }
                    // 重采样器里还压着一小段（重采样滤波器的群延迟）。不收的话
                    // 结尾会凭空缺几毫秒 —— 表现为"最后一点突然截断"。
                    for (int guard = 0; guard < 64 && !should_stop_.load(); ++guard) {
                        const int drained =
                            audio_decoder_->DrainResampler(audio_buffer.data(), static_cast<int>(audio_buffer.size()));
                        if (drained <= 0)
                            break;
                        out_size = drained;
                        deliver_audio_frame(nullptr, current_position_ms_.load() / 1000.0);
                    }
                }
                // 通知分析侧闭合还开着的缺陷段, 否则最后一条要等下次播放才出现
                if (hooks_.on_end_of_stream)
                    hooks_.on_end_of_stream();

                // ---- 动图循环（GIF / APNG）----
                // 位置在排空之后：本轮最后一帧必须先交付出去，接缝才不会缺帧。
                // 判定用真实解复用器而不是调用方标记：静图（image2 / png_pipe）也走
                // 这条 EOF 路径，但它们只有一帧，循环等于反复解码同一帧（纯烧 CPU）。
                const bool animated_image = format_ctx_ && format_ctx_->iformat && format_ctx_->iformat->name &&
                                            model::IsAnimatedImageDemuxer(format_ctx_->iformat->name);
                if (image_loop_.load(std::memory_order_relaxed) && animated_image) {
                    if (packets_since_restart == 0) {
                        // 上一轮重启后一个包都没读到：seek 与 demuxer 不兼容。
                        // 此时继续循环就是无限空转，关掉开关按"播完"收尾。
                        LOG_WARN("DecodeThread: 动图循环重启后仍无数据，停止循环");
                        image_loop_.store(false, std::memory_order_relaxed);
                    } else {
                        av_packet_unref(packet);
                        const int rewind_ret = av_seek_frame(format_ctx_, -1, 0, AVSEEK_FLAG_BACKWARD);
                        if (rewind_ret >= 0) {
                            if (video_decoder_)
                                video_decoder_->Flush();
                            if (audio_decoder_)
                                audio_decoder_->Flush();
                            // 时钟必须一起回零：不清的话 PaceTo 认为整段时长已过，
                            // 第二轮所有帧会全速冲出去（画面一闪到底）。
                            playback_clock.Reset();
                            drop_until_sec_.store(-1.0);
                            current_position_ms_.store(0);
                            last_emitted_position_ms = 0;
                            packets_since_restart = 0;
                            emit PositionChanged(0, duration_ms_);
                            LOG_INFO("DecodeThread: 动图循环 -> 回到起点");
                            continue;
                        }
                        LOG_WARN("DecodeThread: 动图循环回到起点失败，按播放结束处理 err=" +
                                 std::to_string(rewind_ret));
                    }
                }
                emit PlaybackFinished();
                break;
            }

            // 裸流（Annex-B ES）没有容器时间轴：先按帧间隔（packet duration，缺失时用
            // 流帧率换算）累加出单调 pts/dts。给过真实时间戳的流会被整条跳过，
            // 容器时间轴不受影响。
            if (!logged_raw_timestamp_synthesis && raw_ts_filler.Fill(packet, format_ctx_)) {
                logged_raw_timestamp_synthesis = true;
                LOG_INFO("DecodeThread: 裸流缺少时间戳，已按帧间隔合成播放时间轴");
            }

            const std::int64_t pkt_ts = (packet->pts != AV_NOPTS_VALUE) ? packet->pts : packet->dts;
            const double packet_ts_sec = PacketTimestampSeconds(format_ctx_, packet);
            current_packet_ts_sec = packet_ts_sec;

            if (hooks_.on_packet) {
                PacketContext ctx;
                ctx.packet = packet;
                ctx.format_ctx = format_ctx_;
                ctx.timestamp_seconds = packet_ts_sec;
                ctx.raw_timestamp = pkt_ts;
                hooks_.on_packet(ctx);
            }

            if (packet->stream_index == clock_stream_index && !frame_paced_video) {
                playback_clock.PaceTo(packet_ts_sec);
                EmitPositionIfNeeded(packet_ts_sec, last_emitted_position_ms);
            }

            // --- 视频解码 ---
            if (packet->stream_index == video_stream_index_ && video_decoder_) {
                if (video_decoder_->SendPacket(packet)) {
                    while (!should_stop_.load() && receive_video_frame(frame_data)) {
                        deliver_video_frame(packet);
                    }
                }
            }

            // --- 音频解码 ---
            if (packet->stream_index == audio_stream_index_ && audio_decoder_) {
                if (audio_decoder_->SendPacket(packet)) {
                    while (audio_decoder_->ReceiveFrame(audio_buffer.data(), static_cast<int>(audio_buffer.size()),
                                                        out_size)) {
                        deliver_audio_frame(packet, packet_ts_sec);
                    }
                }
            }
            av_packet_unref(packet);
        }

    } catch (const std::exception& e) {
        LOG_ERROR("DecodeThread exception: " + std::string(e.what()));
        emit Error(QString("解码线程发生异常，已停止播放: %1").arg(e.what()));
        should_stop_.store(true);
    } catch (...) {
        LOG_ERROR("DecodeThread unknown exception");
        emit Error(QString("解码线程发生未知异常，已停止播放"));
        should_stop_.store(true);
    }

    LOG_INFO("DecodeThread EXIT");
    if (sws_ctx) {
        sws_freeContext(sws_ctx);
        sws_ctx = nullptr;
    }
    av_packet_free(&packet);
    if (state_.load() != model::PlayerState::Stopped) {
        state_.store(model::PlayerState::Stopped);
        emit StateChanged(state_.load());
    }
}

} // namespace player
} // namespace videoeye
