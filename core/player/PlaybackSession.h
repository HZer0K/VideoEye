#pragma once

#include <QImage>
#include <QObject>
#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
}

#include "core/domain/model/FrameData.h"
#include "core/domain/model/SeekMode.h"
#include "core/player/AudioOutput.h"
#include "core/player/Decoders.h"
#include "core/player/PlaybackClock.h"

namespace videoeye {
namespace player {

// 交给 RealtimeAnalysisController 的分析回调上下文。
//
// 切分原则: **播放机械归 PlaybackSession, 分析语义归 RealtimeAnalysisController**。
// 解码循环里每一处"要不要发信号 / 要不要计数"都属于分析语义, 因此不搬进 Session,
// 而是由 Session 在对应时机回调控制器装的 hook —— 控制器侧的代码与
// 各种 Analyzer / 计数器保持在一起, Session 只管 demux、解码、pacing 与画面输出。
struct PacketContext {
    const AVPacket* packet = nullptr;
    AVFormatContext* format_ctx = nullptr;
    double timestamp_seconds = 0.0;              // 已换算到秒; 非有限值表示缺失
    std::int64_t raw_timestamp = AV_NOPTS_VALUE; // pts; 无 pts 时退到 dts
};

struct VideoFrameContext {
    model::FrameData* frame = nullptr; // 可写: Session 已补好 timestamp
    const AVFrame* raw_frame = nullptr;
    const AVPacket* packet = nullptr;
    AVFormatContext* format_ctx = nullptr;
    VideoDecoder* decoder = nullptr;
    int video_stream_index = -1;
    double timestamp_seconds = 0.0;
    // 精确帧定位的追赶阶段: true 时应跳过分析开销(画面仍照常输出以便快速前进)
    bool catching_up = false;
};

struct AudioFrameContext {
    const AVPacket* packet = nullptr;
    AVFormatContext* format_ctx = nullptr;
    AudioDecoder* decoder = nullptr;
    const std::int16_t* samples = nullptr;
    int sample_count = 0;
    int sample_rate = 0;
    int channels = 0;
    int byte_count = 0; // 解码出来的 PCM 字节数
    std::int64_t frame_pts = AV_NOPTS_VALUE;
    double timestamp_seconds = 0.0;
    double level = 0.0; // RMS, 归一到 [0,1]
    int audio_stream_index = -1;
    bool enqueued = false; // 已推送到音频后端(字节数过小时为 false)
};

// 播放会话: 一次"打开媒体 -> 播放/暂停/定位 -> 停止"的完整生命周期。
//
// 持有: AVFormatContext / 解码器 / 音频输出 / 解码线程 / 播放时钟 / 播放状态机。
// 不持有: 任何分析器与分析开关(开关在 AnalysisSession, 分析器在 RealtimeAnalysisController)。
//
// 为什么是 QObject: 画面、位置、状态这些信号必须在工作线程发出、由 Qt 自动排队到
// UI 线程; 用裸回调会让每个信号都多一层转发。
class PlaybackSession : public QObject {
    Q_OBJECT

public:
    // 分析回调集合。全部在解码线程上被调用(与改造前一致), 由 RealtimeAnalysisController
    // 在构造时装好(InstallHooks)。
    struct Hooks {
        std::function<void(const PacketContext&)> on_packet;
        std::function<void(const VideoFrameContext&)> on_video_frame;
        std::function<void(const AudioFrameContext&)> on_audio_frame;
        // 定位成功(seek + flush 之后): 让分析侧重置"当前片段"的统计
        std::function<void(double target_ms, model::SeekMode mode)> on_seek_done;
        // 读到流末尾: 闭合还开着的缺陷段等收尾动作
        std::function<void()> on_end_of_stream;
        // 解码线程观察到"已暂停"、即将阻塞等待唤醒: 把节流合并的分析结果补发出去。
        // 暂停后不会再有帧回调，不在这里补发就只能等下次定位/停止。
        std::function<void()> on_paused;
        // 暂停中被 RequestFrameRefresh() 唤醒: 用解码器里缓存的最后一帧补一次分析。
        // 用于"暂停时才开启分析"的场景 —— 不补采就必须等恢复播放面板才会有数据。
        std::function<void()> on_refresh_frame;
        // 音视频时间戳对齐采样(audio_ts, video_ts, 以音频为锚)
        std::function<void(double, double, bool)> on_sync_sample;
        // 分析侧这一帧是否必须拿到 CPU 像素（场景切换 / 画面质量 / 宏块都要读像素）。
        // 返回 false 时硬解帧留在显存里由 GPU 转成图像，省掉整幅 NV12 的下载；
        // 任何需要像素的分析开着，就必须回答 true —— 否则那些分析器会拿到空指针。
        std::function<bool()> wants_cpu_pixels;
    };

    explicit PlaybackSession(QObject* parent = nullptr);
    ~PlaybackSession() override;

    PlaybackSession(const PlaybackSession&) = delete;
    PlaybackSession& operator=(const PlaybackSession&) = delete;

    void SetHooks(Hooks hooks);

    // --- 媒体资源 ---
    AVFormatContext* format_ctx() const {
        return format_ctx_;
    }
    void AdoptFormatContext(AVFormatContext* ctx); // 接管所有权(由 Release() 关闭)
    void SetStreamIndices(int video_index, int audio_index);
    int video_stream_index() const {
        return video_stream_index_;
    }
    int audio_stream_index() const {
        return audio_stream_index_;
    }
    void SetVideoDecoder(std::unique_ptr<VideoDecoder> decoder);
    void SetAudioDecoder(std::unique_ptr<AudioDecoder> decoder);
    void SetAudioOutput(std::unique_ptr<AudioOutput> output);
    VideoDecoder* video_decoder() const {
        return video_decoder_.get();
    }
    AudioDecoder* audio_decoder() const {
        return audio_decoder_.get();
    }
    AudioOutput* audio_output() const {
        return audio_output_.get();
    }
    // 释放 demux / 解码 / 音频资源(原 MediaPlayer::Cleanup)
    void Release();

    // --- 播放控制 ---
    bool Play(); // 返回 false 表示没有已打开的媒体
    void Pause();
    // 停解码线程并 join。
    // notify_state_change=false 用于"对象正在析构"的收尾：此时仍要清资源，但不能发
    // StateChanged —— 宿主与接收者都已进入半析构，信号落到 UI 槽就是野指针访问。
    void Stop(bool notify_state_change = true);
    void Seek(int position_ms, model::SeekMode mode);
    // 逐帧步进（精确到帧）：direction < 0 → 上一帧；> 0 → 下一帧。
    // 播放中调用会先暂停；没有视频轨 / 没有媒体时不做任何事。
    // 锚点用"已显示帧的时间戳"而不是进度条上的毫秒请求值 —— 后者可能落在两帧之间，
    // 按它加减一帧会重复或跳过画面。
    void StepFrame(int direction);

    // 从起点重新播放（复用已打开的 demux 上下文，不重新探测、不重新打开文件）。
    // 与 Seek(0) 的差别：不做"有没有时长/能不能定位"的检查 —— 动图的容器时长
    // 常常是 NOPTS（实测 APNG），但"回到起点"对任何可解复用的流都成立。
    // 返回 false 表示当前没有已打开的媒体。
    bool RestartFromStart();

    // 动图循环：EOF 排空后回到起点继续，不宣布"播放完成"。
    // 只对**动图**（gif / apng）生效，静图请求也无效 —— 单帧图片循环等于反复解码
    // 同一帧，纯烧 CPU 且画面完全没变化。判定放在解码线程里按真实解复用器做，
    // 不信任调用方传进来的"这是动图"。
    void SetAnimatedImageLoop(bool enable) {
        image_loop_.store(enable, std::memory_order_relaxed);
    }
    bool animated_image_loop() const {
        return image_loop_.load(std::memory_order_relaxed);
    }

    // 暂停中请求用"解码器缓存的最后一帧"补一次分析（见 Hooks::on_refresh_frame）。
    // 只负责唤醒解码线程，分析语义仍由 hook 决定；播放中调用无意义（帧本来就在流动）。
    void RequestFrameRefresh();

    // --- 状态 ---
    model::PlayerState state() const {
        return state_.load(std::memory_order_acquire);
    }
    // 打开成功后回到 Idle(可播放但未开始)。会发 StateChanged。
    void SetIdle();
    bool IsRenderingSuppressed() const {
        return rendering_suppressed_.load(std::memory_order_relaxed);
    }
    void SetRenderingSuppressed(bool suppressed) {
        rendering_suppressed_.store(suppressed, std::memory_order_relaxed);
    }
    void SetSeekDragging(bool dragging) {
        drag_seeking_.store(dragging);
    }
    void SetDuration(int duration_ms) {
        duration_ms_ = duration_ms;
    }
    int duration_ms() const {
        return duration_ms_;
    }
    int current_position_ms() const {
        return current_position_ms_.load();
    }
    void SetPosition(int position_ms) {
        current_position_ms_.store(position_ms);
    }
    void SetVolume(double volume_0_1);
    // 换文件 / 重新打开时清掉上一次的音视频对齐基准
    void ResetSyncTimestamps();

signals:
    void StateChanged(model::PlayerState state);
    void FrameReady(const QImage& frame);
    void PositionChanged(int position_ms, int duration_ms);
    void Error(const QString& message);
    void PlaybackFinished();

private:
    void DecodeThread();
    void EmitPositionIfNeeded(double timestamp_seconds, int& last_emitted_ms);

    Hooks hooks_;

    // FFmpeg 上下文
    AVFormatContext* format_ctx_ = nullptr;
    std::unique_ptr<VideoDecoder> video_decoder_;
    std::unique_ptr<AudioDecoder> audio_decoder_;
    std::unique_ptr<AudioOutput> audio_output_;
    int video_stream_index_ = -1;
    int audio_stream_index_ = -1;

    // 播放状态机
    std::atomic<model::PlayerState> state_{model::PlayerState::Idle};
    std::atomic<bool> should_stop_{false};
    std::atomic<int> current_position_ms_{0};
    int duration_ms_ = 0;
    std::atomic<bool> pending_seek_{false};
    std::atomic<model::SeekMode> pending_seek_mode_{model::SeekMode::NearestKeyframe};
    double seek_request_ms_ = 0.0;             // 受 mutex_ 保护
    std::atomic<double> drop_until_sec_{-1.0}; // 精确帧: 丢弃此秒数之前的帧; <0 表示不丢弃
    std::atomic<bool> drag_seeking_{false};
    std::atomic<bool> rendering_suppressed_{false};
    // 暂停中的逐帧请求：-1 上一帧 / +1 下一帧 / 0 无请求。只在解码线程的暂停分支消费。
    std::atomic<int> pending_step_{0};
    // 最近一次交付到画面的视频帧时间戳（秒）：逐帧步进的锚点。
    // 不能用进度条位置代替 —— 它是"请求值"，精确帧定位后与真实帧时间戳通常有偏差。
    std::atomic<double> last_video_ts_sec_{std::numeric_limits<double>::quiet_NaN()};
    // 动图循环开关（见 SetAnimatedImageLoop）；解码线程在 EOF 处读取
    std::atomic<bool> image_loop_{false};
    double last_video_sync_ts_ = std::numeric_limits<double>::quiet_NaN();
    double last_audio_sync_ts_ = std::numeric_limits<double>::quiet_NaN();

    // 线程
    std::thread decode_thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    // 暂停中"补采最后一帧"的请求；只在暂停等待循环里消费（见 RequestFrameRefresh）
    std::atomic<bool> refresh_requested_{false};
};

} // namespace player
} // namespace videoeye
