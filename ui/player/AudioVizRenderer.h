#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QPointF>
#include <QRectF>
#include <QVector>
#include <deque>

#include "core/domain/model/AudioVisualizationFrame.h"

class QPainter;

namespace videoeye {
namespace ui {

class VideoWidget;

// 纯音频模式下的音频可视化渲染器：把瞬时音量/频谱/波形画到 VideoWidget 上。
// 状态与渲染逻辑从 PlayerPanel 抽出，PlayerPanel 仅做委托与模式门控（audio_only_mode_）。
class AudioVizRenderer : public QObject {
public:
    explicit AudioVizRenderer(QObject* parent = nullptr);

    // 渲染目标（VideoWidget 由 PlayerPanel 在构造后注入）。
    void SetVideoWidget(VideoWidget* widget);

    // 专辑封面（仅纯音频模式使用，由 OnFrameReady 注入）。
    void SetAlbumCover(const QImage& cover);

    // 收到瞬时音量等级（MediaPlayer 信号），驱动一帧渲染。
    void OnAudioLevelReady(double level, double timestamp_seconds);
    // 收到完整频谱/波形帧（MediaPlayer 信号），做平滑后供渲染使用。
    void OnAudioVisualizationForDisplay(const model::AudioVisualizationFrame& frame);

    // 清空所有运行状态（停止/切换媒体时调用）。不清除专辑封面。
    void Reset();

private:
    // 一帧里"封面 / 环 / 波形带"三块的几何，一次算清。
    // 绘制阶段不再各自推导坐标 —— 以前就是各处按 h*38% 各自算，宽矮预览区（例如
    // 865x160）里环的外半径 91.6px 而环心只距顶边 60px，环顶被画面切掉、底部波形带
    // 只剩 10px 连阈值都过不去，整块律动区看起来是"画了一半"。
    struct VizLayout {
        QRectF cover_rect;              // 封面（或占位方块）外接矩形
        QPointF ring_center;            // 环心（与封面中心重合）
        double ring_inner_radius = 0.0; // 柱根半径
        double ring_outer_radius = 0.0; // 柱尖最大半径（整圈必须落在画面内）
        double bar_min = 0.0;           // 最小柱长：保证静音段环也闭合
        double bar_max = 0.0;           // 满幅柱长
        double bar_width = 3.0;
        QRectF wave_rect; // 底部波形带
        bool has_wave_band = false;
    };

    VizLayout ComputeLayout(int width, int height) const;

    void RenderAudioVisualization(double timestamp_seconds);
    void RenderBackground(QImage& target);
    void RenderAlbumCover(QPainter& painter, const VizLayout& layout);
    void RenderSpectrumRing(QPainter& painter, const VizLayout& layout, double dt);
    void RenderWaveformBand(QPainter& painter, const VizLayout& layout);
    void RenderInfoText(QPainter& painter, int width, double timestamp_seconds) const;

    VideoWidget* video_widget_ = nullptr;
    QImage album_cover_;
    // 封面缩放与倒影只在封面或目标尺寸变化时重算：旧实现每帧都做一次
    // SmoothTransformation 缩放 + mirrored()，纯音频模式下就是稳定的一笔额外开销。
    QImage scaled_cover_cache_;
    QImage reflection_cache_;
    int cover_cache_size_ = -1;
    // 渲染缓冲区：尺寸不变时复用。用双缓冲轮换 —— VideoWidget 持有的上一帧与
    // 本次要绘制的那张共用同一份数据，QPainter 会触发 detach（整图复制）；
    // 交替使用两张后，绘制目标永远没有额外引用。
    QImage render_buffers_[2];
    int render_buffer_index_ = 0;
    std::deque<double> audio_level_history_;
    std::deque<double> spectrum_history_;
    QElapsedTimer audio_vis_timer_;
    qint64 audio_vis_last_render_ms_ = -1;
    double audio_vis_smoothed_ = 0.0;
    double audio_vis_target_ = 0.0;
    // 频谱自适应增益的峰值包络：只跟音量电平走没有形状，直接把原始幅度画出来又几乎
    // 贴着基线（实测 -35dBFS 的段落幅度只有 0.017，柱子只有 2~3px）。按帧内峰值归一化
    // 再缓慢回落，安静段落也能看出起伏，同时不会在过门后炸开。
    double spectrum_peak_ = 0.0;
    QVector<double> latest_spectrum_bins_;
    QVector<double> latest_waveform_points_;
    QVector<double> smoothed_spectrum_bins_;
};

} // namespace ui
} // namespace videoeye
