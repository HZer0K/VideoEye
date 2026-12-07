#include "core/player/D3D11VideoConverter.h"

#ifdef _WIN32

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <d3d11.h>
#include <dxgi.h>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
}

#include "infrastructure/logging/Logger.h"

namespace videoeye {
namespace player {

namespace {

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

using SteadyClock = std::chrono::steady_clock;

double MsBetween(const SteadyClock::time_point& from, const SteadyClock::time_point& to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

std::string Ms2(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2f", value);
    return buffer;
}

// 帧的颜色描述是否落在本转换器能正确表达的 SDR / BT.601 / BT.709 范围内。
// 返回 false 一律回退 CPU 路径: sws 对 HDR 与 BT.2020 的处理就是既有行为,
// 不能在这里悄悄换一种。
bool ResolveSdrMatrix(const AVFrame* frame, bool& bt709) {
    if (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67)
        return false;
    if (frame->color_primaries == AVCOL_PRI_BT2020)
        return false;
    switch (frame->colorspace) {
    case AVCOL_SPC_BT709:
        bt709 = true;
        return true;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        bt709 = false;
        return true;
    case AVCOL_SPC_UNSPECIFIED:
    case AVCOL_SPC_RESERVED:
        // 未标注: 与常见播放器一致, SD 用 BT.601、HD 用 BT.709。
        bt709 = frame->height > 576;
        return true;
    default:
        return false;
    }
}

// FFmpeg 的 D3D11 设备上下文字段受它自己的一把(递归)锁保护, 我们借用同一个锁,
// 避免与 av_hwframe_transfer_data / 解码器内部的设备调用撞车。
class ScopedDeviceLock {
public:
    ScopedDeviceLock(void (*lock)(void*), void (*unlock)(void*), void* ctx) : unlock_(unlock), ctx_(ctx) {
        if (lock)
            lock(ctx_);
    }
    ~ScopedDeviceLock() {
        if (unlock_)
            unlock_(ctx_);
    }
    ScopedDeviceLock(const ScopedDeviceLock&) = delete;
    ScopedDeviceLock& operator=(const ScopedDeviceLock&) = delete;

private:
    void (*unlock_)(void*) = nullptr;
    void* ctx_ = nullptr;
};

} // namespace

class D3D11VideoConverter::Impl {
public:
    // 设备与视频处理接口(来自 FFmpeg 的 AVD3D11VADeviceContext, 不持有引用)
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* device_context = nullptr;
    ID3D11VideoDevice* video_device = nullptr;
    ID3D11VideoContext* video_context = nullptr;
    void (*lock_fn)(void*) = nullptr;
    void (*unlock_fn)(void*) = nullptr;
    void* lock_ctx = nullptr;

    // 按 (输入尺寸, 输出尺寸) 缓存的处理链
    ID3D11VideoProcessorEnumerator* enumerator = nullptr;
    ID3D11VideoProcessor* processor = nullptr;
    ID3D11Texture2D* output_texture = nullptr;
    ID3D11Texture2D* staging_texture = nullptr;
    ID3D11VideoProcessorOutputView* output_view = nullptr;

    int input_w = 0;
    int input_h = 0;
    int output_w = 0;
    int output_h = 0;

    // 一次性失败(驱动不支持 / 格式不对)后停止重试: 每帧重试只会刷日志与拖慢解码。
    std::atomic<bool> disabled{false};

    // 分段耗时(毫秒累计) + 帧计数: 每 120 帧打一条平均日志。
    // 目的只有一个 —— 判断瓶颈在准备/Blt/拷贝/回读等待/内存拷贝中的哪一段,
    // 不要凭感觉优化。
    double stat_prepare_ms = 0.0;
    double stat_blt_ms = 0.0;
    double stat_copy_ms = 0.0;
    double stat_map_ms = 0.0;
    double stat_memcpy_ms = 0.0;
    int stat_frames = 0;

    std::mutex mutex;

    void ReleaseChain() {
        SafeRelease(output_view);
        SafeRelease(staging_texture);
        SafeRelease(output_texture);
        SafeRelease(processor);
        SafeRelease(enumerator);
        input_w = 0;
        input_h = 0;
        output_w = 0;
        output_h = 0;
    }

    void Disable(const std::string& reason) {
        if (!disabled) {
            disabled = true;
            LOG_WARN("GPU 视频转换已停用(回退 CPU 路径): " + reason);
        }
        ReleaseChain();
    }

    bool EnsureProcessor(int src_w, int src_h, int dst_w, int dst_h) {
        if (processor && enumerator && input_w == src_w && input_h == src_h && output_w == dst_w && output_h == dst_h) {
            return true;
        }
        // 尺寸变了: 整条链(含输出纹理)一起重建, 避免新旧尺寸的视图错配。
        ReleaseChain();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate.Numerator = 60;
        desc.InputFrameRate.Denominator = 1;
        desc.InputWidth = static_cast<UINT>(src_w);
        desc.InputHeight = static_cast<UINT>(src_h);
        desc.OutputFrameRate.Numerator = 60;
        desc.OutputFrameRate.Denominator = 1;
        desc.OutputWidth = static_cast<UINT>(dst_w);
        desc.OutputHeight = static_cast<UINT>(dst_h);
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = video_device->CreateVideoProcessorEnumerator(&desc, &enumerator);
        if (FAILED(hr) || !enumerator) {
            Disable("CreateVideoProcessorEnumerator 失败");
            return false;
        }

        UINT flags = 0;
        hr = enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &flags);
        if (FAILED(hr) || !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) {
            Disable("驱动不支持 NV12 作为 VideoProcessor 输入");
            return false;
        }
        flags = 0;
        hr = enumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &flags);
        if (FAILED(hr) || !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
            Disable("驱动不支持 BGRA 作为 VideoProcessor 输出");
            return false;
        }

        hr = video_device->CreateVideoProcessor(enumerator, 0, &processor);
        if (FAILED(hr) || !processor) {
            Disable("CreateVideoProcessor 失败");
            return false;
        }

        input_w = src_w;
        input_h = src_h;
        output_w = dst_w;
        output_h = dst_h;
        return true;
    }

    bool EnsureOutput(int dst_w, int dst_h) {
        if (output_texture && staging_texture && output_view && output_w == dst_w && output_h == dst_h) {
            return true;
        }
        SafeRelease(output_view);
        SafeRelease(staging_texture);
        SafeRelease(output_texture);

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = static_cast<UINT>(dst_w);
        desc.Height = static_cast<UINT>(dst_h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &output_texture);
        if (FAILED(hr) || !output_texture) {
            Disable("CreateTexture2D(输出纹理)失败");
            return false;
        }

        D3D11_TEXTURE2D_DESC staging_desc = desc;
        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.BindFlags = 0;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = device->CreateTexture2D(&staging_desc, nullptr, &staging_texture);
        if (FAILED(hr) || !staging_texture) {
            Disable("CreateTexture2D(回读纹理)失败");
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view_desc = {};
        view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        view_desc.Texture2D.MipSlice = 0;
        hr = video_device->CreateVideoProcessorOutputView(output_texture, enumerator, &view_desc, &output_view);
        if (FAILED(hr) || !output_view) {
            Disable("CreateVideoProcessorOutputView 失败");
            return false;
        }

        output_w = dst_w;
        output_h = dst_h;
        return true;
    }
};

D3D11VideoConverter::D3D11VideoConverter() : impl_(std::make_unique<Impl>()) {
}

D3D11VideoConverter::~D3D11VideoConverter() {
    if (impl_)
        impl_->ReleaseChain();
}

bool D3D11VideoConverter::Initialize(AVBufferRef* hw_device_ctx) {
    ready_ = false;
    if (!impl_)
        return false;
    impl_->ReleaseChain();
    impl_->disabled = false;

    if (!hw_device_ctx || !hw_device_ctx->data)
        return false;
    auto* device_ctx = reinterpret_cast<AVHWDeviceContext*>(hw_device_ctx->data);
    if (device_ctx->type != AV_HWDEVICE_TYPE_D3D11VA) {
        LOG_INFO("GPU 视频转换不可用: 硬件设备不是 D3D11VA");
        return false;
    }
    auto* d3d = static_cast<AVD3D11VADeviceContext*>(device_ctx->hwctx);
    if (!d3d || !d3d->device || !d3d->device_context || !d3d->video_device || !d3d->video_context) {
        LOG_INFO("GPU 视频转换不可用: D3D11 设备缺少 VideoProcessor 接口");
        return false;
    }

    impl_->device = d3d->device;
    impl_->device_context = d3d->device_context;
    impl_->video_device = d3d->video_device;
    impl_->video_context = d3d->video_context;
    impl_->lock_fn = d3d->lock;
    impl_->unlock_fn = d3d->unlock;
    impl_->lock_ctx = d3d->lock_ctx;
    ready_ = true;
    LOG_INFO("GPU 视频转换已启用: D3D11 VideoProcessor (NV12 -> BGRA)");
    return true;
}

QImage D3D11VideoConverter::Convert(const AVFrame* hw_frame, int output_width, int output_height) {
    if (!ready_ || !impl_ || impl_->disabled)
        return {};
    if (!hw_frame || hw_frame->format != AV_PIX_FMT_D3D11)
        return {};
    if (output_width <= 0 || output_height <= 0)
        return {};
    // 带裁剪的帧(帧宽高与纹理宽高不一致)不在这里猜偏移: av_hwframe_* 与 sws 会处理它,
    // 让这类帧直接走 CPU 路径更安全。
    if (hw_frame->crop_top || hw_frame->crop_bottom || hw_frame->crop_left || hw_frame->crop_right)
        return {};

    bool bt709 = true;
    if (!ResolveSdrMatrix(hw_frame, bt709))
        return {};

    auto* texture = reinterpret_cast<ID3D11Texture2D*>(hw_frame->data[0]);
    if (!texture)
        return {};
    const UINT array_slice = static_cast<UINT>(reinterpret_cast<std::uintptr_t>(hw_frame->data[1]));

    D3D11_TEXTURE2D_DESC texture_desc = {};
    texture->GetDesc(&texture_desc);
    if (texture_desc.Format != DXGI_FORMAT_NV12) {
        // 10bit(P010)等格式: VideoProcessor 也能转, 但颜色/位深要另做映射,
        // 现阶段直接交给 CPU 路径, 结果与改造前完全一致。
        impl_->Disable("输入帧不是 8bit NV12");
        return {};
    }

    const int src_w = hw_frame->width > 0 ? hw_frame->width : static_cast<int>(texture_desc.Width);
    const int src_h = hw_frame->height > 0 ? hw_frame->height : static_cast<int>(texture_desc.Height);
    if (src_w <= 0 || src_h <= 0 || src_w > static_cast<int>(texture_desc.Width) ||
        src_h > static_cast<int>(texture_desc.Height)) {
        return {};
    }
    if (array_slice >= texture_desc.ArraySize) {
        return {};
    }

    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (impl_->disabled)
        return {};

    ScopedDeviceLock device_lock(impl_->lock_fn, impl_->unlock_fn, impl_->lock_ctx);

    if (!impl_->EnsureProcessor(src_w, src_h, output_width, output_height))
        return {};
    if (!impl_->EnsureOutput(output_width, output_height))
        return {};

    const auto prepare_begin = SteadyClock::now();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_view_desc = {};
    input_view_desc.FourCC = 0;
    input_view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    input_view_desc.Texture2D.MipSlice = 0;
    input_view_desc.Texture2D.ArraySlice = array_slice;
    ID3D11VideoProcessorInputView* input_view = nullptr;
    HRESULT hr =
        impl_->video_device->CreateVideoProcessorInputView(texture, impl_->enumerator, &input_view_desc, &input_view);
    if (FAILED(hr) || !input_view) {
        // 解码器纹理没带 D3D11_BIND_DECODER / 驱动拒绝该视图: 这一路彻底走不通。
        impl_->Disable("CreateVideoProcessorInputView 失败");
        return {};
    }

    ID3D11VideoContext* video_context = impl_->video_context;
    video_context->VideoProcessorSetStreamFrameFormat(impl_->processor, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    // 关掉驱动的自动处理(降噪/去隔行), 画面只做色彩转换与缩放: 分析工具不能
    // 因为显卡不同就看到不同的像素。
    video_context->VideoProcessorSetStreamAutoProcessingMode(impl_->processor, 0, FALSE);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE input_space = {};
    input_space.Usage = 0; // 视频播放
    input_space.RGB_Range = 0;
    input_space.YCbCr_Matrix = bt709 ? 1 : 0; // 0=BT.601, 1=BT.709
    input_space.YCbCr_xvYCC = 0;
    input_space.Nominal_Range = (hw_frame->color_range == AVCOL_RANGE_JPEG)
                                    ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                    : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    video_context->VideoProcessorSetStreamColorSpace(impl_->processor, 0, &input_space);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE output_space = {};
    output_space.Usage = 0;
    output_space.RGB_Range = 0; // 全范围输出(RGB 必须)
    output_space.YCbCr_Matrix = 0;
    output_space.YCbCr_xvYCC = 0;
    output_space.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    video_context->VideoProcessorSetOutputColorSpace(impl_->processor, &output_space);

    RECT source_rect = {0, 0, src_w, src_h};
    video_context->VideoProcessorSetStreamSourceRect(impl_->processor, 0, TRUE, &source_rect);
    RECT dest_rect = {0, 0, output_width, output_height};
    video_context->VideoProcessorSetStreamDestRect(impl_->processor, 0, TRUE, &dest_rect);
    video_context->VideoProcessorSetOutputTargetRect(impl_->processor, FALSE, nullptr);

    const auto blt_begin = SteadyClock::now();
    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.PastFrames = 0;
    stream.FutureFrames = 0;
    stream.pInputSurface = input_view;
    hr = video_context->VideoProcessorBlt(impl_->processor, impl_->output_view, 0, 1, &stream);
    SafeRelease(input_view);
    if (FAILED(hr)) {
        impl_->Disable("VideoProcessorBlt 失败");
        return {};
    }

    const auto copy_begin = SteadyClock::now();
    impl_->device_context->CopyResource(impl_->staging_texture, impl_->output_texture);

    const auto map_begin = SteadyClock::now();
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = impl_->device_context->Map(impl_->staging_texture, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        impl_->Disable("回读纹理 Map 失败");
        return {};
    }

    const auto memcpy_begin = SteadyClock::now();
    QImage image(output_width, output_height, QImage::Format_ARGB32);
    if (!image.isNull()) {
        const int row_bytes = output_width * 4;
        const auto* src = static_cast<const std::uint8_t*>(mapped.pData);
        for (int y = 0; y < output_height; ++y) {
            std::memcpy(image.scanLine(y), src + static_cast<std::size_t>(y) * mapped.RowPitch, row_bytes);
        }
    }
    impl_->device_context->Unmap(impl_->staging_texture, 0);
    const auto memcpy_end = SteadyClock::now();

    impl_->stat_prepare_ms += MsBetween(prepare_begin, blt_begin);
    impl_->stat_blt_ms += MsBetween(blt_begin, copy_begin);
    impl_->stat_copy_ms += MsBetween(copy_begin, map_begin);
    impl_->stat_map_ms += MsBetween(map_begin, memcpy_begin);
    impl_->stat_memcpy_ms += MsBetween(memcpy_begin, memcpy_end);
    if (++impl_->stat_frames >= 120) {
        const double frames = static_cast<double>(impl_->stat_frames);
        LOG_INFO("GPU 转换耗时(平均 ms, " + std::to_string(impl_->stat_frames) +
                 " 帧): 准备=" + Ms2(impl_->stat_prepare_ms / frames) + " Blt=" + Ms2(impl_->stat_blt_ms / frames) +
                 " 拷贝=" + Ms2(impl_->stat_copy_ms / frames) + " 回读等待=" + Ms2(impl_->stat_map_ms / frames) +
                 " 内存拷贝=" + Ms2(impl_->stat_memcpy_ms / frames));
        impl_->stat_prepare_ms = 0.0;
        impl_->stat_blt_ms = 0.0;
        impl_->stat_copy_ms = 0.0;
        impl_->stat_map_ms = 0.0;
        impl_->stat_memcpy_ms = 0.0;
        impl_->stat_frames = 0;
    }
    return image;
}

} // namespace player
} // namespace videoeye

#endif // _WIN32
