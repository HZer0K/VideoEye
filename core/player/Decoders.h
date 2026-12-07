#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/domain/model/FrameData.h"

namespace videoeye {
namespace player {

// 视频解码器类
class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    // 初始化解码器 (软件解码)
    bool Initialize(AVCodecParameters* codec_params);

    // 从已有的AVCodecContext初始化（接管所有权）
    bool InitializeFromContext(AVCodecContext* codec_ctx);

    // 硬件解码初始化: 尝试使用指定 HW 设备类型, 失败则回退软件解码
    bool InitializeWithHw(AVCodecParameters* codec_params, AVHWDeviceType hw_type);

    // 获取当前使用的硬件设备类型 (AV_HWDEVICE_TYPE_NONE 表示软件解码)
    AVHWDeviceType GetHwDeviceType() const {
        return hw_device_type_;
    }
    bool IsHardwareDecoding() const {
        return hw_device_type_ != AV_HWDEVICE_TYPE_NONE;
    }

    // 查询当前平台可用的硬件加速设备类型列表
    static std::vector<AVHWDeviceType> GetAvailableHwDeviceTypes();

    // === 原始 AVFrame 访问 ===

    // 获取当前"可 CPU 读"的解码帧的 AVFrame 指针 (时间轴诊断 / 宏块分析需要读 side data)。
    //
    // 返回的永远是**转换/下载之后**的那一帧: 硬件解码时 frame_ 里的 data[0] 是设备指针,
    // 直接交给下游的 sws / 像素分析必然跑不出结果(逐帧刷错), 所以这里给出的是
    // 硬件帧下载到系统内存之后、存在 sw_frame_ 里的版本; 软件解码时它就是解码帧本身。
    // 返回的 AVFrame 仅在下次 ReceiveFrame 调用前有效。
    const AVFrame* GetLastRawFrame() const {
        return sw_frame_;
    }

    // 解码流程拆分：先送包，再持续取出所有可用帧。
    bool SendPacket(AVPacket* packet);
    bool ReceiveFrame(model::FrameData& output_frame);

    // 取出一帧**未经 CPU 下载**的解码帧（硬件解码时 data[0] 是设备指针）。
    // 成功时 out 由调用方负责 av_frame_free；帧的元数据（宽高/pts/时间戳）与
    // ReceiveFrame 完全一致，只是像素还留在显存里。
    //
    // 用途只有一个：给 GPU 侧转换（见 D3D11VideoConverter）留一条不落地内存的路。
    // 一旦拿它取过帧，就只能用 ExportFrame 把它转成 FrameData，否则像素就丢了。
    bool ReceiveRawFrame(AVFrame*& out);

    // 把一帧解码结果转成 CPU 可读的 FrameData（硬件帧先下载到系统内存）。
    // 正常解码请用 ReceiveFrame；这个入口给"已经用 ReceiveRawFrame 取出、
    // 但 GPU 转换失败需要回退"的场景。
    bool ExportFrame(AVFrame* decoded, model::FrameData& output_frame);

    // 只填元数据（宽高/像素格式/pts/时间戳），不碰像素。GPU 路径用。
    void FillFrameInfo(const AVFrame* frame, model::FrameData& output_frame) const;

    // 硬件设备上下文（AV_HWDEVICE_TYPE_*）；软件解码时为 nullptr。
    AVBufferRef* hw_device_ctx() const {
        return hw_device_ctx_;
    }

    // 解码一帧
    bool DecodePacket(AVPacket* packet, model::FrameData& output_frame);

    // 获取解码器信息
    std::string GetCodecName() const;
    AVCodecID GetCodecId() const;
    int GetWidth() const {
        return width_;
    }
    int GetHeight() const {
        return height_;
    }
    AVPictureType GetLastPictureType() const {
        return last_pict_type_;
    }

    // 清空解码器内部缓冲 (定位后丢弃旧参考帧/B帧, 避免花屏与过期帧)
    void Flush();

    // 关闭解码器
    void Close();

private:
    // 从解码器（或 EAGAIN 暂存队列）借出一帧，所有权仍在解码器/队列里。
    // 取不到（EAGAIN / EOF）返回 nullptr。用完必须调 ReleaseDecodedFrame。
    AVFrame* AcquireDecodedFrame();
    void ReleaseDecodedFrame(AVFrame* decoded);
    // 将硬件帧 hw_frame 下载到系统内存 (输出到 sw_frame)
    bool DownloadHwFrame(AVFrame* sw_frame, AVFrame* hw_frame);
    // 把解码帧（可能是硬件帧）转成可 CPU 读的 sw_frame_，返回可访问的数据（取不到时返回 nullptr）
    AVFrame* PrepareSwFrame(AVFrame* decoded);
    // 把解码器内部已解码、但调用方还没取走的帧收进 pending_frames_（腾出送包空间）
    void StashBufferedFrames();

    AVCodecContext* codec_ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    // 可 CPU 读的那一帧（硬件帧下载后的结果 / 软件解码帧本身）。
    // 复用同一个 AVFrame：解码循环里不再逐帧分配，Close() 统一释放。
    AVFrame* sw_frame_ = nullptr;
    // SendPacket 撞上 AVERROR(EAGAIN) 时暂存下来的、还没取走的解码帧，
    // 由 ReceiveFrame 按先入先出取走，保证解码顺序不乱。
    std::deque<AVFrame*> pending_frames_;
    AVBufferRef* hw_device_ctx_ = nullptr; // 硬件设备上下文
    AVHWDeviceType hw_device_type_ = AV_HWDEVICE_TYPE_NONE;
    AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE; // 硬件像素格式
    int width_ = 0;
    int height_ = 0;
    AVPictureType last_pict_type_ = AV_PICTURE_TYPE_NONE;
};

// 音频解码器类
class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();

    // 初始化解码器
    bool Initialize(AVCodecParameters* codec_params);

    // 解码流程拆分：先送包，再持续取出所有可用帧。
    bool SendPacket(AVPacket* packet);
    bool ReceiveFrame(uint8_t* output_buffer, int buffer_size, int& output_size);

    // 解码一帧
    bool DecodePacket(AVPacket* packet, uint8_t* output_buffer, int buffer_size, int& output_size);

    // 获取解码器信息
    std::string GetCodecName() const;
    int GetSampleRate() const {
        return sample_rate_;
    }
    int GetChannels() const {
        return channels_;
    }

    // 清空解码器内部缓冲 (定位后丢弃旧参考帧, 避免过期音频输出)
    void Flush();

    // 冲刷重采样器里残留的样本（EOF 收尾用）。
    //
    // swr 内部有滤波器延迟：输入的最后一帧转换完，还有几十个样本压在 swr 里，
    // 不冲刷就会在结尾凭空缺一小段。传空输入调 swr_convert 是官方做法，
    // 返回写出的字节数（0 = 已空）。
    int DrainResampler(uint8_t* output_buffer, int buffer_size);
    int64_t GetLastFramePts() const {
        return last_frame_pts_;
    }
    int GetLastFrameSampleCount() const {
        return last_frame_sample_count_;
    }
    int GetLastFrameSampleRate() const {
        return last_frame_sample_rate_;
    }
    int GetLastFrameChannels() const {
        return last_frame_channels_;
    }
    int GetLastOutputSize() const {
        return last_output_size_;
    }

    // 关闭解码器
    void Close();

private:
    // 按当前输入布局（重）建 swr。流中途改声道数/采样率时必须重建 ——
    // swr 的输入布局是 Init 时按 codec_ctx_ 建的，之后不会自己跟着变，
    // 拿旧布局去解释新帧会静默重采样错（5.1 → 7.1 那种完全不报错）。
    bool RebuildSwr(const AVChannelLayout& in_layout, AVSampleFormat in_fmt, int in_rate);
    bool SwrMatches(const AVChannelLayout& in_layout, AVSampleFormat in_fmt, int in_rate) const;
    // 把一帧解出来的 PCM 转成输出（重采样 + 交错 S16）。src 的生命周期由调用方管理。
    bool ConvertFrameToPcm(AVFrame* src, uint8_t* output_buffer, int buffer_size, int& output_size);
    // 把解码器内部已解码、但调用方还没取走的帧收进 pending_frames_（腾出送包空间）
    void StashBufferedFrames();

    AVCodecContext* codec_ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    // SendPacket 撞上 AVERROR(EAGAIN) 时暂存下来的帧，由 ReceiveFrame 先入先出取走。
    std::deque<AVFrame*> pending_frames_;
    SwrContext* swr_ctx_ = nullptr;
    int sample_rate_ = 0;
    int channels_ = 0;
    // 已建 swr 时用的输入参数快照（用于逐帧比对）
    AVChannelLayout swr_in_layout_{};
    bool swr_in_layout_valid_ = false;
    int swr_in_channels_ = 0;
    int swr_in_sample_rate_ = 0;
    int swr_in_fmt_ = -1;
    int64_t last_frame_pts_ = AV_NOPTS_VALUE;
    int last_frame_sample_count_ = 0;
    int last_frame_sample_rate_ = 0;
    int last_frame_channels_ = 0;
    int last_output_size_ = 0;
};

} // namespace player
} // namespace videoeye
