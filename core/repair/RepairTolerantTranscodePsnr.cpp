// S08 抽帧 PSNR 画质评估（FrameReader / LumaPsnr / MeasurePsnr）。
//
// 从 RepairTolerantTranscode.cpp 拆出（原文件 3007 行 / 158KB）：这套「独立
// 解码输入与产物、按帧序号配对」的评估与主执行器的转码流程只共享
// StopState / AvErrorText，拆开后互不牵连。判定与文案**逐字未改**。

#include "core/repair/RepairTolerantTranscodeInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

#include "core/ffmpeg_io/FfmpegInterrupt.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/time.h>
}

namespace videoeye {
namespace repair {
namespace detail {
namespace {

// 打开一个只读的解码器读取器；用于转码前的输入解码与转码后的 PSNR 抽帧。
class FrameReader {
public:
    ~FrameReader() {
        if (frame_ != nullptr)
            av_frame_free(&frame_);
        if (packet_ != nullptr)
            av_packet_free(&packet_);
        if (decoder_ != nullptr)
            avcodec_free_context(&decoder_);
        if (fmt_ != nullptr)
            avformat_close_input(&fmt_);
    }

    bool Open(const std::string& path, std::string* error, const std::atomic<bool>* cancel,
              const RepairRunBudget* budget) {
        // 打开 / 探测必须在起 IO 之前装好中断回调：网络源或半开的本地管道会让
        // avformat_open_input / find_stream_info 永远不返回，外层的循环检查点够不着。
        fmt_ = avformat_alloc_context();
        if (fmt_ == nullptr) {
            *error = "无法分配输入封装上下文";
            return false;
        }
        interrupt_.cancel = cancel ? const_cast<std::atomic<bool>*>(cancel) : nullptr;
        int64_t open_timeout = ffmpeg_io::kOpenTimeoutUs;
        if (budget != nullptr && budget->HasDeadline()) {
            const int64_t left = budget->RemainingUs();
            open_timeout = left > 0 ? std::min<int64_t>(open_timeout, left) : 1;
        }
        ffmpeg_io::AttachInterrupt(fmt_, interrupt_, open_timeout);
        if (avformat_open_input(&fmt_, path.c_str(), nullptr, nullptr) < 0 || fmt_ == nullptr) {
            *error = "无法打开源文件: " + path;
            return false;
        }
        int64_t probe_timeout = ffmpeg_io::kProbeTimeoutUs;
        if (budget != nullptr && budget->HasDeadline()) {
            const int64_t left = budget->RemainingUs();
            probe_timeout = left > 0 ? std::min<int64_t>(probe_timeout, left) : 1;
        }
        interrupt_.deadline_us.store(av_gettime() + probe_timeout, std::memory_order_relaxed);
        const int info_ret = avformat_find_stream_info(fmt_, nullptr);
        interrupt_.deadline_us.store(0, std::memory_order_relaxed);
        if (info_ret < 0) {
            *error = "无法读取源文件媒体信息";
            return false;
        }
        stream_index_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream_index_ < 0) {
            *error = "源文件没有可解码的视频轨";
            return false;
        }
        const AVCodec* codec = avcodec_find_decoder(fmt_->streams[stream_index_]->codecpar->codec_id);
        if (codec == nullptr) {
            *error = "没有可用的视频解码器";
            return false;
        }
        decoder_ = avcodec_alloc_context3(codec);
        if (decoder_ == nullptr ||
            avcodec_parameters_to_context(decoder_, fmt_->streams[stream_index_]->codecpar) < 0) {
            *error = "无法初始化视频解码器";
            return false;
        }
        decoder_->thread_count = 0;
        if (avcodec_open2(decoder_, codec, nullptr) < 0) {
            *error = "无法打开视频解码器";
            return false;
        }
        frame_ = av_frame_alloc();
        packet_ = av_packet_alloc();
        if (frame_ == nullptr || packet_ == nullptr) {
            *error = "无法分配解码缓冲";
            return false;
        }
        return true;
    }

    // 返回下一帧（引用内部的 frame_，下一次调用前有效）；EOF / 持续解码失败时返回 nullptr。
    // stop 贯穿内部读包循环：预算/取消不能在"每帧一次"的外层粒度上检查。
    AVFrame* Next(uint64_t* skipped_packets, StopState* stop) {
        if (eof_)
            return nullptr;
        av_frame_unref(frame_);
        for (;;) {
            if (stop != nullptr && stop->Check()) {
                eof_ = true;
                return nullptr;
            }
            const int ret = avcodec_receive_frame(decoder_, frame_);
            if (ret == 0) {
                ++decoded_frames_;
                return frame_;
            }
            if (ret == AVERROR_EOF) {
                eof_ = true;
                return nullptr;
            }
            // 旧实现在冲刷解码器时只 return 第一帧就置 eof_，其余延迟帧全丢，
            // PSNR 配对会静默少算。改成下次调用继续从解码器取，直到真的 EOF。
            if (flushing_) {
                eof_ = true;
                return nullptr;
            }
            if (ret != AVERROR(EAGAIN)) {
                // 帧级解码错误：跳过并继续尝试下一包，不能把整个输入当成 EOF。
                if (!SendNext(skipped_packets, stop))
                    StartFlush();
                continue;
            }
            if (!SendNext(skipped_packets, stop))
                StartFlush();
        }
    }

    int stream_index() const {
        return stream_index_;
    }
    AVCodecContext* decoder() const {
        return decoder_;
    }
    uint64_t decoded_frames() const {
        return decoded_frames_;
    }

private:
    void StartFlush() {
        avcodec_send_packet(decoder_, nullptr);
        flushing_ = true;
    }

    bool SendNext(uint64_t* skipped_packets, StopState* stop) {
        for (;;) {
            if (stop != nullptr && stop->Check())
                return false;
            const int ret = av_read_frame(fmt_, packet_);
            if (ret < 0) {
                if (ret == AVERROR_EOF)
                    return false;
                if (read_failed_)
                    return false;
                read_failed_ = true;
                continue; // 读错误后再试一次，仍失败则按输入结束处理
            }
            if (packet_->stream_index != stream_index_) {
                av_packet_unref(packet_);
                continue;
            }
            if (avcodec_send_packet(decoder_, packet_) < 0) {
                if (skipped_packets != nullptr)
                    ++*skipped_packets;
                av_packet_unref(packet_);
                return true; // 让上层继续 receive_frame
            }
            av_packet_unref(packet_);
            return true;
        }
    }

    AVFormatContext* fmt_ = nullptr;
    AVCodecContext* decoder_ = nullptr;
    ffmpeg_io::AvInterruptState interrupt_;
    int stream_index_ = -1;
    AVFrame* frame_ = nullptr;
    AVPacket* packet_ = nullptr;
    uint64_t decoded_frames_ = 0;
    bool eof_ = false;
    bool flushing_ = false;
    bool read_failed_ = false;
};

// 亮度平面 PSNR（只支持 8-bit 4:2:0 / 4:2:2 / 4:4:4 平面布局的 Y 通道）。
double LumaPsnr(const AVFrame* a, const AVFrame* b) {
    if (a->width != b->width || a->height != b->height)
        return -1.0;
    if (a->format != b->format)
        return -1.0;
    const int width = a->width;
    const int height = a->height;
    const uint8_t* pa = a->data[0];
    const uint8_t* pb = b->data[0];
    if (pa == nullptr || pb == nullptr)
        return -1.0;
    double mse = 0.0;
    for (int y = 0; y < height; ++y) {
        const uint8_t* ra = pa + static_cast<std::ptrdiff_t>(y) * a->linesize[0];
        const uint8_t* rb = pb + static_cast<std::ptrdiff_t>(y) * b->linesize[0];
        for (int x = 0; x < width; ++x) {
            const double d = static_cast<double>(ra[x]) - static_cast<double>(rb[x]);
            mse += d * d;
        }
    }
    mse /= static_cast<double>(width) * static_cast<double>(height);
    if (mse <= 1e-9)
        return 99.0;
    return 10.0 * std::log10(65025.0 / mse);
}

} // namespace

PsnrResult MeasurePsnr(const std::string& input_path, const std::string& output_path, const std::atomic<bool>* cancel,
                       const RepairRunBudget* budget, StopState* stop) {
    PsnrResult result;
    FrameReader input;
    FrameReader output;
    std::string error;
    if (!input.Open(input_path, &error, cancel, budget) || !output.Open(output_path, &error, cancel, budget)) {
        result.note = error;
        return result;
    }

    uint64_t pair_index = 0;
    uint64_t skipped_input = 0;
    uint64_t skipped_output = 0;
    double sum = 0.0;
    uint64_t measured = 0;
    constexpr uint64_t kMaxPsnrSamples = 32;

    for (;;) {
        // 采样目标达成后立刻收手：旧实现把整段输入 / 产物继续解码到 EOF，
        // 32 个样本之外的时间全部白烧在预算之外。
        if (measured >= kMaxPsnrSamples)
            break;
        if (stop != nullptr && stop->Check()) {
            result.stopped = true;
            result.stop_reason = stop->Reason();
            break;
        }
        AVFrame* in_frame = input.Next(&skipped_input, stop);
        AVFrame* out_frame = output.Next(&skipped_output, stop);
        if (in_frame == nullptr || out_frame == nullptr)
            break;
        const bool sample = (pair_index < 16) || (pair_index % 100 == 0);
        if (sample) {
            const double psnr = LumaPsnr(in_frame, out_frame);
            if (psnr >= 0.0) {
                sum += psnr;
                ++measured;
            }
        }
        ++pair_index;
    }

    result.samples = measured;
    result.average_db = measured > 0 ? sum / static_cast<double>(measured) : 0.0;
    std::ostringstream note;
    note << "抽帧 PSNR 比对 " << pair_index << " 对帧，有效样本 " << measured;
    if (skipped_input > 0)
        note << "；输入侧跳过 " << skipped_input << " 个解码失败包";
    if (result.stopped)
        note << "；画质评估阶段" << result.stop_reason << "，未跑满采样计划";
    note << "（亮度平面，非全量逐帧比对）";
    result.note = note.str();
    return result;
}

} // namespace detail
} // namespace repair
} // namespace videoeye
