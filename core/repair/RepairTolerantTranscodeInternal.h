#pragma once

// S08 容忍式转码的跨编译单元共享声明。
//
// 拆分原因：RepairTolerantTranscode.cpp 原本 3007 行 / 158KB，音频重编码链、
// 抽帧 PSNR 评估与主执行器全挤在一个 TU 里，改一条音频链逻辑就要重编整份
// Execute。现在按职责拆成：
//   * RepairTolerantTranscode.cpp      主执行器（Execute）与测试故障注入入口
//   * RepairTolerantTranscodeAudio.cpp 切片 V 音频「解码 → 重采样 → 重编码」链
//   * RepairTolerantTranscodePsnr.cpp  抽帧 PSNR 画质评估（FrameReader / LumaPsnr）
//
// 行为保持不变 —— 拆分只搬代码，不碰判定、时序与文案。
// 声明放在 detail 命名空间，仅修复层内部可见，不进入对外 API。

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/domain/model/RepairTypes.h"
#include "core/repair/RepairBudget.h"
#include "core/repair/RepairSilenceFill.h"
#include "infrastructure/concurrency/Cancellation.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/frame.h>
#include <libavutil/rational.h>
#include <libswresample/swresample.h>
}

namespace videoeye {
namespace repair {
namespace detail {

std::string AvErrorText(int code);

// 预算 / 取消统一出口：所有 CPU 循环（转码逐包、首帧探测、PSNR 抽帧、
// FrameReader 内部读包循环）共用同一份状态，避免"只在外层查一次"的漏网。
struct StopState {
    const std::atomic<bool>* cancel = nullptr;
    const RepairRunBudget* budget = nullptr;
    bool canceled = false;
    bool timed_out = false;

    StopState(const std::atomic<bool>* c, const RepairRunBudget* b) : cancel(c), budget(b) {
    }

    bool Check() {
        if (budget != nullptr) {
            if (!budget->Checkpoint())
                return false;
            canceled = budget->Canceled();
            timed_out = !canceled;
            return true;
        }
        if (infrastructure::Checkpoint(cancel)) {
            canceled = true;
            return true;
        }
        return false;
    }

    const char* Reason() const {
        return canceled ? "被取消" : "超出本次修复预算";
    }
};

// ---- 切片 V：音频轨「解码 → 重采样 → 重编码」链 ----
//
// 只在目标容器拒绝原编码时启用，目的很单一：把这条音轨**留下来**，而不是丢掉。
//
// 四条硬约束（都对应一个报告字段）：
//   * 时间轴：每帧位置由源 PTS 换算到编码器采样时基后**各自定位**，不按序号累加。
//     源侧真有空洞时位置照旧 —— 要么按用户显式启用补静音（切片 W，逐处记账、
//     单独计数），要么把位置直接跳过去并记进 timeline_gaps。两条路都不会悄悄
//     拉长音频：跳过是保留空洞，补静音是**合成内容**，两者都进报告。
//   * 末帧：编码器要求整块（aac 1024 采样），不足的部分用静音补齐，补齐的采样数
//     单独计数上报 —— 「补齐以便编码」和「填补内容」是两件事，不能混。
//   * 任何失败都返回 false 并写明原因；是否降级由调用方决定。
class AudioTranscodeChain {
public:
    using Sink = std::function<bool(AVPacket*)>;

    AudioTranscodeChain() = default;
    ~AudioTranscodeChain();
    AudioTranscodeChain(const AudioTranscodeChain&) = delete;
    AudioTranscodeChain& operator=(const AudioTranscodeChain&) = delete;

    // encoder 的所有权转移给本对象。source 是源侧编码参数（解码器初值）。
    bool Init(AVCodecContext* encoder, const AVCodecParameters* source, double origin_seconds, int input_index,
              std::string* error);

    void SetSourceTimeBase(AVRational time_base);

    // 切片 W：是否在源时间轴空洞里补静音。只开关策略；容差在规划期按编码块
    // 长度计算（Init 无条件记录 sample_rate / block_samples），设置顺序不限。
    void ConfigureSilenceFill(bool enabled, bool merge_contiguous);

    AVRational EncoderTimeBase() const;

    bool FeedPacket(const AVPacket* packet, const Sink& sink, std::string* error);

    bool Flush(const Sink& sink, std::string* error);

    int input_stream_index = -1;
    int output_stream_index = -1;
    std::string encoder_name;
    // 源编码名（初始化时固化）：结论层要用它写「原编码 → 目标编码」，
    // 而那时输入上下文可能已经关闭。
    std::string source_codec;
    uint64_t decoded_frames = 0;
    uint64_t encoded_packets = 0;
    uint64_t dropped_packets = 0;
    // 位置被跳过（没补静音）的空洞次数。补过静音的空洞不计在这里 —— 那是
    // 另一个动作，混成一个计数器会让报告说不清「到底补了几处」。
    uint64_t timeline_gaps = 0;
    int64_t tail_padding_samples = 0;
    // 切片 W：补进源时间轴空洞的静音采样数（**不含**上面的末帧块对齐补齐）。
    int64_t silence_samples_inserted = 0;
    // 切片 W：逐处音频空洞的判定账。填充率与「为什么没填」都在这里，报告只打印。
    std::vector<model::RepairSyntheticAudioGap> silence_gaps;
    std::string silence_basis;
    // 含合成采样、因此整块不计入样本账本的编码包数。
    int64_t synthetic_packets_excluded = 0;
    // 切片 W：当前这个编码包里含合成静音采样吗？FIFO 里静音在前、真实采样在后
    // （PushSilence 在写真实帧之前调用），所以整块静音一定是纯合成的，混合只可能
    // 出现在边界那一块 —— 两者都按「含合成内容」处理，账本整块排除。
    // -1 表示「本次补过静音，但块与包的对应关系已错位」，同样按含合成内容算。
    bool CurrentPacketHasSyntheticSamples() const {
        return current_packet_synthetic_ != 0;
    }
    /// 首个输出包的源侧起点（秒，已按统一原点平移），报告用它核对音画偏差。
    std::optional<double> first_output_seconds;

private:
    bool EnsureResampler(const AVFrame* frame, std::string* error);

    bool PrepareFiltered(int nb_samples, std::string* error);

    bool DrainDecoded(const Sink& sink, std::string* error);

    bool ConsumeFrame(const Sink& sink, std::string* error);

    bool WriteToFifo(AVFrame* frame, std::string* error);

    // 切片 W：把 samples 个静音采样写进编码队列。分块写（每块一个编码块长度），
    // 免得为 5 s 的空洞一次性分配几 MB 缓冲；块内内容由 av_samples_set_silence
    // 一次性填 0，不参与任何「与源对应」的记账。
    bool PushSilence(int64_t samples, const Sink& sink, std::string* error);

    // 把队列里够整块的采样编码出去。pad_last=true 时把不足一块的尾巴用静音补满。
    bool DrainFifo(const Sink& sink, bool pad_last, std::string* error);

    bool FlushFifo(const Sink& sink, std::string* error);

    bool EncodeOneBlock(int nb_samples, const Sink& sink, std::string* error);

    bool SendFrame(AVFrame* frame, const Sink& sink, std::string* error);

    bool ReceivePackets(const Sink& sink, std::string* error);

    AVCodecContext* decoder_ = nullptr;
    AVCodecContext* encoder_ = nullptr;
    SwrContext* swr_ = nullptr;
    AVAudioFifo* fifo_ = nullptr;
    AVFrame* decoded_ = nullptr;
    AVFrame* filtered_ = nullptr;
    AVFrame* encoded_frame_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVRational source_time_base_{0, 1};
    double origin_seconds_ = 0.0;
    int64_t next_pts_ = 0;
    bool positioned_ = false;
    // 切片 W：FIFO 里还压着多少合成静音采样；每个编码块各含多少合成采样
    // （按发送顺序排队，与编码器输出的包一一对应）。
    int64_t silence_in_fifo_ = 0;
    std::deque<int> block_synthetic_samples_;
    int64_t current_packet_synthetic_ = 0;
    // 切片 W：空洞判据的参数。sample_rate / block_samples 由 Init 按编码器填，
    // fill_enabled / merge_contiguous 由 ConfigureSilenceFill 填。
    SilenceFillPolicy silence_policy_;
};

// 抽帧 PSNR：按"第 N 个可解码帧"逐一配对（转码时帧序号就是输出 PTS），
// 前 16 帧逐帧比对，之后每 100 帧取一帧，最多 32 个样本。
struct PsnrResult {
    uint64_t samples = 0;
    double average_db = 0.0;
    std::string note;
    bool stopped = false;
    std::string stop_reason;
};

PsnrResult MeasurePsnr(const std::string& input_path, const std::string& output_path, const std::atomic<bool>* cancel,
                       const RepairRunBudget* budget, StopState* stop);

} // namespace detail
} // namespace repair
} // namespace videoeye
