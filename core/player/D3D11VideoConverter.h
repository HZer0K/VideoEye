#pragma once

// 在 GPU 上把硬解帧转成 BGRA 并回读成 QImage（仅 Windows / D3D11VA）。
//
// 为什么需要它: D3D11VA 解出来的帧本来就是显存里的 NV12 纹理, 老路径用
// av_hwframe_transfer_data 把整幅 NV12 下到内存, 再 memcpy 进 FrameData,
// 最后用 sws_scale 在 CPU 上转 BGRA —— 一个 4K 帧要来回搬约 45MB。
// 这里改成让显卡的 VideoProcessor 做 YUV->RGB, CPU 只负责把最终 BGRA 读回来,
// sws_scale 与 NV12 下载都省掉。
//
// 只处理 SDR 的 BT.601 / BT.709 NV12: HDR(PQ/HLG)、BT.2020 与非 NV12 一律
// 返回空图, 由调用方回退到原来的 CPU 路径 —— 宁可慢, 也不能悄悄画错颜色。

#include <QImage>

#include <memory>

extern "C" {
struct AVFrame;
struct AVBufferRef;
}

namespace videoeye {
namespace player {

#ifdef _WIN32

class D3D11VideoConverter {
public:
    D3D11VideoConverter();
    ~D3D11VideoConverter();
    D3D11VideoConverter(const D3D11VideoConverter&) = delete;
    D3D11VideoConverter& operator=(const D3D11VideoConverter&) = delete;

    // hw_device_ctx = VideoDecoder::hw_device_ctx()。设备不是 D3D11VA、或驱动不支持
    // VideoProcessor 时返回 false, 调用方保持 CPU 路径。
    bool Initialize(AVBufferRef* hw_device_ctx);

    bool IsReady() const {
        return ready_;
    }

    // 把一帧 AV_PIX_FMT_D3D11 的 NV12 帧转成 output_width x output_height 的
    // Format_ARGB32 图像。不支持时返回空图(不抛异常), 调用方必须能处理。
    // 可跨线程调用(内部串行化), 但正常只在解码线程上使用。
    QImage Convert(const AVFrame* hw_frame, int output_width, int output_height);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
    bool ready_ = false;
};

#endif // _WIN32

} // namespace player
} // namespace videoeye
