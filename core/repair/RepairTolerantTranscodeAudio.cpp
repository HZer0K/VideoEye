// 切片 V：音频轨「解码 → 重采样 → 重编码」链（RepairTolerantTranscodeAudioChain 的实现）。
//
// 从 RepairTolerantTranscode.cpp 拆出（原文件 3007 行 / 158KB）：这条链的
// 判据与记账逻辑自成一体，改它不该连带重编主执行器。类的声明在
// RepairTolerantTranscodeInternal.h，判定语义与文案**逐字未改**。

#include "core/repair/RepairTolerantTranscodeInternal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace videoeye {
namespace repair {
namespace detail {

std::string AvErrorText(int code) {
    char buffer[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, buffer, sizeof(buffer));
    return std::string(buffer);
}

AudioTranscodeChain::~AudioTranscodeChain() {
    av_frame_free(&encoded_frame_);
    av_frame_free(&filtered_);
    av_frame_free(&decoded_);
    av_packet_free(&packet_);
    if (fifo_ != nullptr)
        av_audio_fifo_free(fifo_);
    if (swr_ != nullptr)
        swr_free(&swr_);
    avcodec_free_context(&decoder_);
    avcodec_free_context(&encoder_); // 由 AudioReencodeTarget 移交的所有权
}

bool AudioTranscodeChain::Init(AVCodecContext* encoder, const AVCodecParameters* source, double origin_seconds,
                               int input_index, std::string* error) {
    encoder_ = encoder;
    input_stream_index = input_index;
    origin_seconds_ = origin_seconds;
    if (encoder_ == nullptr || source == nullptr) {
        *error = "缺少音频编码器或源参数";
        return false;
    }
    // 切片 W：判据的容差与换算都用**编码器**参数（重采样之后才是产物时基）。
    silence_policy_.sample_rate = encoder_->sample_rate;
    silence_policy_.block_samples = encoder_->frame_size > 0 ? encoder_->frame_size : 0;
    // 编码块长度不可得（flac 等不定长编码器）时，报告里的判据依据必须写明
    // 用的是 20 ms 兜底容差，不能让读者以为是按真实块长算的。
    silence_basis = "判据：相邻音频帧 PTS 间隔 vs " +
                    (encoder_->frame_size > 0 ? "编码块 " + std::to_string(encoder_->frame_size) + " 采样"
                                              : std::string("20 ms 兜底容差（该编码器未声明帧长）")) +
                    "（采样率 " + std::to_string(encoder_->sample_rate) + " Hz）；容差半个编码块";
    source_time_base_ = encoder_->time_base; // 调用方随后用 SetSourceTimeBase 换成源流时基
    const AVCodec* decoder_codec = avcodec_find_decoder(source->codec_id);
    if (decoder_codec == nullptr) {
        *error = "没有可用的音频解码器（" + std::string(avcodec_get_name(source->codec_id)) + "）";
        return false;
    }
    decoder_ = avcodec_alloc_context3(decoder_codec);
    if (decoder_ == nullptr || avcodec_parameters_to_context(decoder_, source) < 0) {
        *error = "无法初始化音频解码器";
        return false;
    }
    decoder_->thread_count = 0;
    if (avcodec_open2(decoder_, decoder_codec, nullptr) < 0) {
        *error = "无法打开音频解码器（编码参数可能已损坏）";
        return false;
    }
    packet_ = av_packet_alloc();
    decoded_ = av_frame_alloc();
    filtered_ = av_frame_alloc();
    encoded_frame_ = av_frame_alloc();
    if (packet_ == nullptr || decoded_ == nullptr || filtered_ == nullptr || encoded_frame_ == nullptr) {
        *error = "无法分配音频转码缓冲";
        return false;
    }
    encoder_name = encoder_->codec->name != nullptr ? encoder_->codec->name : std::string();
    source_codec = avcodec_get_name(source->codec_id);
    return true;
}

void AudioTranscodeChain::SetSourceTimeBase(AVRational time_base) {
    source_time_base_ = time_base;
}

void AudioTranscodeChain::ConfigureSilenceFill(bool enabled, bool merge_contiguous) {
    silence_policy_.fill_enabled = enabled;
    silence_policy_.merge_contiguous = merge_contiguous;
}

AVRational AudioTranscodeChain::EncoderTimeBase() const {
    return encoder_->time_base;
}

bool AudioTranscodeChain::FeedPacket(const AVPacket* packet, const Sink& sink, std::string* error) {
    for (;;) {
        const int ret = avcodec_send_packet(decoder_, packet);
        if (ret == AVERROR(EAGAIN)) {
            if (!DrainDecoded(sink, error))
                return false;
            continue;
        }
        if (ret < 0) {
            // 单个包解不动不该整链失败：记一笔，继续吃后面的包。
            ++dropped_packets;
            return true;
        }
        return DrainDecoded(sink, error);
    }
}

bool AudioTranscodeChain::Flush(const Sink& sink, std::string* error) {
    // 1) 解码器排空（送 nullptr），把剩下的帧全部喂进重采样。
    avcodec_send_packet(decoder_, nullptr);
    if (!DrainDecoded(sink, error))
        return false;
    // 2) 重采样器里可能还压着几个采样，必须冲出来，否则末段会被截掉。
    if (swr_ != nullptr) {
        for (;;) {
            av_frame_unref(filtered_);
            if (!PrepareFiltered(encoder_->frame_size > 0 ? encoder_->frame_size : 4096, error))
                return false;
            const int converted = swr_convert(swr_, filtered_->data, filtered_->nb_samples, nullptr, 0);
            if (converted <= 0)
                break;
            filtered_->nb_samples = converted;
            if (!WriteToFifo(filtered_, error))
                return false;
        }
    }
    // 3) 编码器要求整块时补齐末帧 —— 补的是静音，单独计数，不混进「恢复内容」。
    if (!FlushFifo(sink, error))
        return false;
    if (avcodec_send_frame(encoder_, nullptr) < 0) {
        *error = "音频编码器排空失败";
        return false;
    }
    return ReceivePackets(sink, error);
}

bool AudioTranscodeChain::EnsureResampler(const AVFrame* frame, std::string* error) {
    if (swr_ != nullptr)
        return true;
    AVChannelLayout in_layout{};
    if (frame->ch_layout.nb_channels > 0) {
        av_channel_layout_copy(&in_layout, &frame->ch_layout);
    } else {
        av_channel_layout_default(&in_layout,
                                  decoder_->ch_layout.nb_channels > 0 ? decoder_->ch_layout.nb_channels : 2);
    }
    const int in_rate = frame->sample_rate > 0 ? frame->sample_rate : encoder_->sample_rate;
    const int ret = swr_alloc_set_opts2(&swr_, &encoder_->ch_layout, static_cast<AVSampleFormat>(encoder_->sample_fmt),
                                        encoder_->sample_rate, &in_layout, static_cast<AVSampleFormat>(frame->format),
                                        in_rate, 0, nullptr);
    av_channel_layout_uninit(&in_layout);
    if (ret < 0 || swr_ == nullptr || swr_init(swr_) < 0) {
        *error = "无法初始化音频重采样器";
        return false;
    }
    return true;
}

bool AudioTranscodeChain::PrepareFiltered(int nb_samples, std::string* error) {
    filtered_->format = encoder_->sample_fmt;
    filtered_->sample_rate = encoder_->sample_rate;
    if (av_channel_layout_copy(&filtered_->ch_layout, &encoder_->ch_layout) < 0) {
        *error = "无法设置重采样输出声道布局";
        return false;
    }
    filtered_->nb_samples = nb_samples;
    if (av_frame_get_buffer(filtered_, 0) < 0) {
        *error = "无法分配重采样输出帧缓冲";
        return false;
    }
    return true;
}

bool AudioTranscodeChain::DrainDecoded(const Sink& sink, std::string* error) {
    for (;;) {
        const int ret = avcodec_receive_frame(decoder_, decoded_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return true;
        if (ret < 0) {
            *error = "音频解码失败: " + AvErrorText(ret);
            av_frame_unref(decoded_);
            return false;
        }
        ++decoded_frames;
        const bool ok = ConsumeFrame(sink, error);
        av_frame_unref(decoded_);
        if (!ok)
            return false;
    }
}

bool AudioTranscodeChain::ConsumeFrame(const Sink& sink, std::string* error) {
    if (!EnsureResampler(decoded_, error))
        return false;
    if (decoded_->pts != AV_NOPTS_VALUE) {
        const double seconds = std::max(0.0, static_cast<double>(decoded_->pts) * av_q2d(source_time_base_));
        const double relative = std::max(0.0, seconds - origin_seconds_);
        const int64_t want = std::llround(relative * encoder_->sample_rate);
        if (!positioned_) {
            next_pts_ = want;
            positioned_ = true;
        } else if (want > next_pts_) {
            // 源侧时间戳跳了一段。两种处理都必须留痕（切片 W）：
            //   补静音 = 用合成内容占住这段位置，产物时间轴与源一致；
            //   跳过   = 位置直接放过去，产物里留一段没有采样覆盖的空洞。
            // 旧实现只有后者，且一句都不报。
            const SilenceFillPlan plan = PlanSilenceFill(next_pts_, want, silence_policy_, silence_samples_inserted);
            if (plan.verdict == SilenceFillVerdict::NoGap) {
                // 容差内的取整抖动：不改位置、不记账（补它等于往产物里灌噪声）。
            } else {
                model::RepairSyntheticAudioGap gap = plan.gap;
                gap.after_audio_frames = decoded_frames;
                gap.text = SilenceFillGapText(gap);
                silence_gaps.push_back(gap);
                if (plan.verdict == SilenceFillVerdict::Fill) {
                    if (!PushSilence(plan.gap.missing_samples, sink, error))
                        return false;
                    silence_samples_inserted += plan.gap.missing_samples;
                    // next_pts_ 不跳：静音已经占住原位，后续采样的位置自然与源一致。
                } else {
                    ++timeline_gaps;
                    next_pts_ = want;
                }
            }
        }
    }
    const int capacity = swr_get_out_samples(swr_, decoded_->nb_samples);
    if (capacity <= 0)
        return true;
    av_frame_unref(filtered_);
    if (!PrepareFiltered(capacity, error))
        return false;
    const int converted = swr_convert(swr_, filtered_->data, capacity,
                                      const_cast<const uint8_t**>(decoded_->extended_data), decoded_->nb_samples);
    if (converted < 0) {
        *error = "音频重采样失败: " + AvErrorText(converted);
        return false;
    }
    if (converted == 0)
        return true;
    filtered_->nb_samples = converted;
    if (!WriteToFifo(filtered_, error))
        return false;
    return DrainFifo(sink, false, error);
}

bool AudioTranscodeChain::WriteToFifo(AVFrame* frame, std::string* error) {
    if (fifo_ == nullptr) {
        fifo_ =
            av_audio_fifo_alloc(static_cast<AVSampleFormat>(encoder_->sample_fmt), encoder_->ch_layout.nb_channels, 1);
        if (fifo_ == nullptr) {
            *error = "无法分配音频帧缓冲队列";
            return false;
        }
    }
    if (av_audio_fifo_write(fifo_, reinterpret_cast<void**>(frame->extended_data), frame->nb_samples) <
        frame->nb_samples) {
        *error = "音频帧写入缓冲队列失败";
        return false;
    }
    return true;
}

bool AudioTranscodeChain::PushSilence(int64_t samples, const Sink& sink, std::string* error) {
    const int chunk = encoder_->frame_size > 0 ? encoder_->frame_size : 4096;
    while (samples > 0) {
        const int take = static_cast<int>(std::min<int64_t>(samples, chunk));
        av_frame_unref(filtered_);
        if (!PrepareFiltered(take, error))
            return false;
        if (av_samples_set_silence(filtered_->data, 0, take, encoder_->ch_layout.nb_channels,
                                   static_cast<AVSampleFormat>(encoder_->sample_fmt)) < 0) {
            *error = "无法生成静音填充帧";
            return false;
        }
        if (!WriteToFifo(filtered_, error))
            return false;
        silence_in_fifo_ += take;
        samples -= take;
    }
    // 队列里够整块的就编出去：空洞可能有 5 s，全压在 FIFO 里等下一个源帧
    // 才排空，内存和对齐都没必要这么拖。
    return DrainFifo(sink, false, error);
}

bool AudioTranscodeChain::DrainFifo(const Sink& sink, bool pad_last, std::string* error) {
    if (fifo_ == nullptr)
        return true;
    const int frame_size = encoder_->frame_size;
    for (;;) {
        const int available = av_audio_fifo_size(fifo_);
        if (frame_size <= 0) {
            // 不定长编码器（flac 等）：有多少喂多少。
            if (available <= 0)
                return true;
            if (!EncodeOneBlock(available, sink, error))
                return false;
            return true;
        }
        if (available < frame_size)
            break;
        if (!EncodeOneBlock(frame_size, sink, error))
            return false;
    }
    if (!pad_last)
        return true;
    const int left = av_audio_fifo_size(fifo_);
    if (left <= 0)
        return true;
    if (frame_size <= 0)
        return true;
    // 补静音到整块：这不是「填补内容」，只是编码器的块对齐要求。
    av_frame_unref(encoded_frame_);
    encoded_frame_->format = encoder_->sample_fmt;
    encoded_frame_->sample_rate = encoder_->sample_rate;
    if (av_channel_layout_copy(&encoded_frame_->ch_layout, &encoder_->ch_layout) < 0) {
        *error = "无法设置音频编码帧声道布局";
        return false;
    }
    encoded_frame_->nb_samples = frame_size;
    encoded_frame_->pts = next_pts_;
    if (av_frame_get_buffer(encoded_frame_, 0) < 0) {
        *error = "无法分配音频编码帧缓冲";
        return false;
    }
    if (av_samples_set_silence(encoded_frame_->data, 0, frame_size, encoder_->ch_layout.nb_channels,
                               static_cast<AVSampleFormat>(encoder_->sample_fmt)) < 0) {
        *error = "无法填充末帧静音";
        return false;
    }
    if (av_audio_fifo_read(fifo_, reinterpret_cast<void**>(encoded_frame_->data), left) < left) {
        *error = "读取音频缓冲队列末段失败";
        return false;
    }
    // 这一块里有多少是合成静音：末块从前缀读 real/silence 混合，也可能整块都是
    // 之前补进来的静音（空洞刚好在结尾）。两种都按「含合成内容」记。
    const int64_t synthetic = std::min<int64_t>(silence_in_fifo_, left);
    silence_in_fifo_ -= synthetic;
    block_synthetic_samples_.push_back(static_cast<int>(synthetic));
    tail_padding_samples += frame_size - left;
    next_pts_ += frame_size;
    return SendFrame(encoded_frame_, sink, error);
}

bool AudioTranscodeChain::FlushFifo(const Sink& sink, std::string* error) {
    return DrainFifo(sink, true, error);
}

bool AudioTranscodeChain::EncodeOneBlock(int nb_samples, const Sink& sink, std::string* error) {
    av_frame_unref(encoded_frame_);
    encoded_frame_->format = encoder_->sample_fmt;
    encoded_frame_->sample_rate = encoder_->sample_rate;
    if (av_channel_layout_copy(&encoded_frame_->ch_layout, &encoder_->ch_layout) < 0) {
        *error = "无法设置音频编码帧声道布局";
        return false;
    }
    encoded_frame_->nb_samples = nb_samples;
    encoded_frame_->pts = next_pts_;
    if (av_frame_get_buffer(encoded_frame_, 0) < 0) {
        *error = "无法分配音频编码帧缓冲";
        return false;
    }
    if (av_audio_fifo_read(fifo_, reinterpret_cast<void**>(encoded_frame_->data), nb_samples) < nb_samples) {
        *error = "读取音频缓冲队列失败";
        return false;
    }
    const int64_t synthetic = std::min<int64_t>(silence_in_fifo_, nb_samples);
    silence_in_fifo_ -= synthetic;
    block_synthetic_samples_.push_back(static_cast<int>(synthetic));
    next_pts_ += nb_samples;
    return SendFrame(encoded_frame_, sink, error);
}

bool AudioTranscodeChain::SendFrame(AVFrame* frame, const Sink& sink, std::string* error) {
    for (;;) {
        const int ret = avcodec_send_frame(encoder_, frame);
        if (ret == AVERROR(EAGAIN)) {
            if (!ReceivePackets(sink, error))
                return false;
            continue;
        }
        if (ret < 0) {
            *error = "音频编码失败: " + AvErrorText(ret);
            return false;
        }
        return ReceivePackets(sink, error);
    }
}

bool AudioTranscodeChain::ReceivePackets(const Sink& sink, std::string* error) {
    for (;;) {
        const int ret = avcodec_receive_packet(encoder_, packet_);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return true;
        if (ret < 0) {
            *error = "读取音频编码器输出失败: " + AvErrorText(ret);
            return false;
        }
        ++encoded_packets;
        // 切片 W：包与块的对应关系按发送顺序取；编码器多吐 / 少吐包时会与队列
        // 错位，此后的归因都不可信 —— 保守起见后面的包一律按「含合成内容」算，
        // 宁可少记恢复样本，也不把合成静音算成恢复出来的内容。
        current_packet_synthetic_ = 0;
        if (!block_synthetic_samples_.empty()) {
            current_packet_synthetic_ = block_synthetic_samples_.front();
            block_synthetic_samples_.pop_front();
        } else if (silence_samples_inserted > 0) {
            current_packet_synthetic_ = -1;
        }
        if (current_packet_synthetic_ != 0)
            ++synthetic_packets_excluded;
        if (!sink(packet_)) {
            av_packet_unref(packet_);
            return false;
        }
        av_packet_unref(packet_);
    }
}

} // namespace detail
} // namespace repair
} // namespace videoeye
