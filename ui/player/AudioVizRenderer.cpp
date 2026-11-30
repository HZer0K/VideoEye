#include "ui/player/AudioVizRenderer.h"

#include <algorithm>
#include <cmath>
#include <deque>

#include <QFont>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>

#include "core/domain/model/AudioVisualizationFrame.h"
#include "ui/main_window/VideoWidget.h"

// MSVC 在 <cmath> 前未定义 _USE_MATH_DEFINES 时不导出 M_PI，这里兜底。
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace videoeye {
namespace ui {

AudioVizRenderer::AudioVizRenderer(QObject* parent) : QObject(parent) {
    // 与抽取前一致：计时器在构造时启动，RenderAudioVisualization 据此计算帧间隔。
    audio_vis_timer_.start();
}

void AudioVizRenderer::SetVideoWidget(VideoWidget* widget) {
    video_widget_ = widget;
}

void AudioVizRenderer::SetAlbumCover(const QImage& cover) {
    album_cover_ = cover;
    // 封面换了：缩放结果与倒影一起作废
    scaled_cover_cache_ = QImage();
    reflection_cache_ = QImage();
    cover_cache_size_ = -1;
}

void AudioVizRenderer::Reset() {
    audio_level_history_.clear();
    spectrum_history_.clear();
    audio_vis_last_render_ms_ = -1;
    audio_vis_smoothed_ = 0.0;
    audio_vis_target_ = 0.0;
    spectrum_peak_ = 0.0;
    latest_spectrum_bins_.clear();
    latest_waveform_points_.clear();
    smoothed_spectrum_bins_.clear();
    // 注意：不清除 album_cover_，封面由 OnFrameReady / OnMediaModeChanged 显式管理。
}

void AudioVizRenderer::OnAudioLevelReady(double level, double timestamp_seconds) {
    audio_vis_target_ = std::clamp(level, 0.0, 1.0);
    if (!audio_vis_timer_.isValid()) {
        audio_vis_timer_.start();
        audio_vis_last_render_ms_ = -1;
    }

    static constexpr qint64 kFrameIntervalMs = 33;
    const qint64 now_ms = audio_vis_timer_.elapsed();
    if (audio_vis_last_render_ms_ >= 0 && (now_ms - audio_vis_last_render_ms_) < kFrameIntervalMs) {
        return;
    }

    RenderAudioVisualization(timestamp_seconds);
}

void AudioVizRenderer::OnAudioVisualizationForDisplay(const model::AudioVisualizationFrame& frame) {
    latest_spectrum_bins_ = QVector<double>(frame.spectrum_bins.begin(), frame.spectrum_bins.end());
    latest_waveform_points_ = QVector<double>(frame.waveform_points.begin(), frame.waveform_points.end());

    // 快攻慢放：突然出现的频段立刻抬起来，消失时留一点余晖（否则 60fps 下柱子闪烁）。
    const int n = static_cast<int>(latest_spectrum_bins_.size());
    if (smoothed_spectrum_bins_.size() != n) {
        smoothed_spectrum_bins_.resize(n);
        smoothed_spectrum_bins_.fill(0.0);
    }
    for (int i = 0; i < n; ++i) {
        const double target = latest_spectrum_bins_[i];
        const double alpha = (target > smoothed_spectrum_bins_[i]) ? 0.7 : 0.15;
        smoothed_spectrum_bins_[i] += (target - smoothed_spectrum_bins_[i]) * alpha;
    }
}

AudioVizRenderer::VizLayout AudioVizRenderer::ComputeLayout(int width, int height) const {
    VizLayout layout;
    const double w = std::max(1, width);
    const double h = std::max(1, height);
    const double info_h = 20.0; // 顶部 t=/level= 一行
    const double margin = 6.0;  // 底边留白
    const double avail = std::max(1.0, h - info_h);

    // 波形带：宽矮预览区也保留一条（下限 14px，否则高度阈值一卡就整块不画），
    // 高预览区最多 140px，免得波形喧宾夺主。
    const double wave_h = std::clamp(avail * 0.20, 14.0, 140.0);
    // 太矮就不硬塞波形带：环本身还需要 2*24 的空间，挤在一起两块都看不清。
    layout.has_wave_band = (avail - wave_h - margin) >= 48.0;
    const double block_top = info_h;
    const double block_bottom = layout.has_wave_band ? (h - wave_h - margin) : (h - margin);
    const double block_h = std::max(1.0, block_bottom - block_top);

    double cover = std::clamp(std::min(w, h) * 0.38, 56.0, 380.0);
    // 环的外半径必须整圈落在方块区域内：取 block_h/2 为上限，并限制不超过封面 0.95 倍
    // （否则高预览区会出现细封面配超长柱子的怪异比例）。
    const double ring_outer = std::max(12.0, std::min(block_h / 2.0 - 1.0, cover * 0.95));
    // 封面按"占外半径约 62%"反推：矮预览区里封面自动收缩，环不再被画面顶边切掉。
    cover = std::clamp(std::min(cover, ring_outer * 1.24), 20.0, 380.0);

    const double cx = w / 2.0;
    const double cy = block_top + block_h / 2.0;
    layout.cover_rect = QRectF(cx - cover / 2.0, cy - cover / 2.0, cover, cover);
    layout.ring_center = QPointF(cx, cy);
    layout.ring_outer_radius = ring_outer;
    // 柱根与外半径之间预留间距；极端小尺寸下夹住，避免柱长为负。
    layout.ring_inner_radius = std::min(cover / 2.0 + std::clamp(cover * 0.12, 5.0, 18.0), ring_outer - 4.0);
    layout.ring_inner_radius = std::max(2.0, layout.ring_inner_radius);
    layout.bar_min = std::max(2.0, cover * 0.05);
    layout.bar_max = std::max(3.0, ring_outer - layout.ring_inner_radius);
    layout.bar_width = std::clamp(cover * 0.055, 2.0, 4.0);

    if (layout.has_wave_band) {
        layout.wave_rect = QRectF(0.0, h - wave_h - margin, w, wave_h);
    }
    return layout;
}

void AudioVizRenderer::RenderAudioVisualization(double timestamp_seconds) {
    if (!video_widget_)
        return;

    const double dt = (audio_vis_last_render_ms_ >= 0)
                          ? (static_cast<double>(audio_vis_timer_.elapsed() - audio_vis_last_render_ms_) / 1000.0)
                          : (0.033);
    audio_vis_last_render_ms_ = audio_vis_timer_.elapsed();

    // 整体电平平滑：快攻慢放，attack 40ms / release 180ms。
    const double tau_attack = 0.04;
    const double tau_release = 0.18;
    const double tau = (audio_vis_target_ > audio_vis_smoothed_) ? tau_attack : tau_release;
    const double alpha = 1.0 - std::exp(-dt / std::max(1e-6, tau));
    audio_vis_smoothed_ += (audio_vis_target_ - audio_vis_smoothed_) * std::clamp(alpha, 0.0, 1.0);

    const int w = std::max(1, video_widget_->width());
    const int h = std::max(1, video_widget_->height());

    // 复用它渲染缓冲：双缓冲轮换，避开与 VideoWidget 上一帧的隐式共享（详见头文件）。
    QImage& img = render_buffers_[render_buffer_index_];
    render_buffer_index_ = 1 - render_buffer_index_;
    if (img.size() != QSize(w, h) || img.format() != QImage::Format_ARGB32)
        img = QImage(w, h, QImage::Format_ARGB32);

    const VizLayout layout = ComputeLayout(w, h);

    RenderBackground(img);

    QPainter painter(&img);
    painter.setRenderHint(QPainter::Antialiasing, true);

    if (layout.has_wave_band)
        RenderWaveformBand(painter, layout);
    RenderAlbumCover(painter, layout);
    RenderSpectrumRing(painter, layout, dt);
    RenderInfoText(painter, w, timestamp_seconds);
    painter.end();

    video_widget_->SetFrame(img);
}

void AudioVizRenderer::RenderBackground(QImage& target) {
    // 径向渐变随音量脉动：中心亮度与范围都由 smoothed level 驱动。
    const int pulse = static_cast<int>(audio_vis_smoothed_ * 34);
    const double cx = target.width() / 2.0;
    const double cy = target.height() * 0.42;
    const double radius = std::max(target.width(), target.height()) * 0.8;

    QPainter bg(&target);
    bg.setRenderHint(QPainter::Antialiasing, true);
    QRadialGradient rg(cx, cy, radius);
    rg.setColorAt(0.0, QColor(20 + pulse, 15 + pulse / 2, 50 + pulse));
    rg.setColorAt(0.5, QColor(10, 8, 28));
    rg.setColorAt(1.0, QColor(4, 3, 12));
    bg.fillRect(target.rect(), rg);
}

void AudioVizRenderer::RenderAlbumCover(QPainter& painter, const VizLayout& layout) {
    const QRectF box = layout.cover_rect;
    const int cover_px = std::max(1, static_cast<int>(std::lround(box.width())));

    if (album_cover_.isNull()) {
        // 占位封面：渐变圆角块 + 音符，亮度跟着音量走（以前是纯色块，静音时看起来像卡死）。
        const int lift = static_cast<int>(audio_vis_smoothed_ * 26);
        QLinearGradient fill(box.topLeft(), box.bottomRight());
        fill.setColorAt(0.0, QColor(44, 58, 96, 210 + lift / 2));
        fill.setColorAt(1.0, QColor(24, 30, 58, 220));
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawRoundedRect(box, box.width() * 0.16, box.width() * 0.16);

        painter.setPen(QPen(QColor(130, 155, 205, 60 + lift), 1.0));
        painter.setBrush(Qt::NoBrush);
        painter.drawRoundedRect(box.adjusted(0.5, 0.5, -0.5, -0.5), box.width() * 0.16, box.width() * 0.16);

        painter.setPen(QColor(150, 172, 215, 150 + lift));
        QFont f;
        f.setPixelSize(std::max(12, static_cast<int>(box.height() / 3)));
        painter.setFont(f);
        painter.drawText(box, Qt::AlignCenter, QStringLiteral("\u266B"));
        return;
    }

    // 缩放与倒影只在封面或目标尺寸变化时重算：旧实现每帧都做
    // SmoothTransformation + mirrored()，是纯音频模式下稳定的一笔开销。
    if (cover_cache_size_ != cover_px || scaled_cover_cache_.isNull()) {
        scaled_cover_cache_ = album_cover_.scaled(cover_px, cover_px, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        const int refl_h = std::min(scaled_cover_cache_.height() / 4, 50);
        reflection_cache_ =
            (refl_h > 0) ? scaled_cover_cache_.mirrored(false, true).copy(0, 0, scaled_cover_cache_.width(), refl_h)
                         : QImage();
        cover_cache_size_ = cover_px;
    }
    const QImage& scaled = scaled_cover_cache_;
    const int sx = static_cast<int>(box.center().x() - scaled.width() / 2.0);
    const int sy = static_cast<int>(box.center().y() - scaled.height() / 2.0);
    const int radius = std::max(6, static_cast<int>(box.width() * 0.15));

    // 封面背后的光晕随音量扩散
    const int glow_r = 15 + static_cast<int>(audio_vis_smoothed_ * 25);
    const int glow_a = 50 + static_cast<int>(audio_vis_smoothed_ * 100);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(100, 160, 255, glow_a));
    painter.drawRoundedRect(
        QRectF(sx - glow_r / 2.0, sy - glow_r / 2.0, scaled.width() + glow_r, scaled.height() + glow_r), radius + 6,
        radius + 6);

    QPainterPath clip;
    clip.addRoundedRect(QRect(sx, sy, scaled.width(), scaled.height()), radius, radius);
    painter.save();
    painter.setClipPath(clip);
    painter.drawImage(sx, sy, scaled);
    painter.restore();

    painter.setPen(QPen(QColor(255, 255, 255, 35), 1.5));
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRect(sx, sy, scaled.width(), scaled.height()), radius, radius);

    // 倒影（使用缓存的倒影切片）
    const int refl_h = reflection_cache_.isNull() ? 0 : reflection_cache_.height();
    if (refl_h > 0) {
        painter.setOpacity(0.12);
        painter.drawImage(sx, sy + scaled.height() + 3, reflection_cache_);
        QLinearGradient fg(0, sy + scaled.height() + 3, 0, sy + scaled.height() + 3 + refl_h);
        fg.setColorAt(0.0, QColor(0, 0, 0, 0));
        fg.setColorAt(1.0, QColor(0, 0, 0, 255));
        painter.setOpacity(1.0);
        painter.fillRect(QRect(sx, sy + scaled.height() + 3, reflection_cache_.width(), refl_h), fg);
    }
}

void AudioVizRenderer::RenderSpectrumRing(QPainter& painter, const VizLayout& layout, double dt) {
    const int n_bins = static_cast<int>(smoothed_spectrum_bins_.size());
    // 还没有任何频谱数据时环整套都不画：否则纯音频模式起播前会先出现一个静态空环。
    if (n_bins <= 0)
        return;

    const double cx = layout.ring_center.x();
    const double cy = layout.ring_center.y();

    // 环随整体电平轻微"呼吸"：柱子整体往外撑 5%，音量脉动不只是背景变色。
    const double breathe = 1.0 + audio_vis_smoothed_ * 0.05;
    const double inner_r = layout.ring_inner_radius * breathe;

    // 环底：静音段/高频段幅度趋零时，柱子会短到看不见，整圈就断成几段。
    // 先铺一圈极淡的底环，任何音量下"环"都是闭合的，柱子只是在上面起伏。
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(QColor(120, 150, 255, 26), 1.0));
    const double base_r = inner_r + layout.bar_min * 0.5;
    painter.drawEllipse(layout.ring_center, base_r, base_r);

    // 自适应增益：按帧内峰值归一化，峰值 1.5s 缓慢回落。
    double peak_now = 0.0;
    for (int i = 0; i < n_bins; ++i)
        peak_now = std::max(peak_now, smoothed_spectrum_bins_[i]);
    spectrum_peak_ = std::max(peak_now, spectrum_peak_ * std::exp(-dt / 1.5));
    if (spectrum_peak_ < 1e-6)
        spectrum_peak_ = 0.0;
    const double norm = (spectrum_peak_ > 0.0) ? (1.0 / spectrum_peak_) : 0.0;

    const int bar_count = std::min(n_bins, 96);
    const double bar_span = std::max(0.0, layout.bar_max - layout.bar_min);

    for (int i = 0; i < bar_count; ++i) {
        // 高频柱天然比低频弱，给一条平缓抬升的斜率补偿，否则总是半圈探头。
        const double tilt = 1.0 + 0.55 * (static_cast<double>(i) / bar_count);
        const double v = std::clamp(smoothed_spectrum_bins_[i] * norm * tilt, 0.0, 1.0);
        const double shaped = std::pow(v, 0.62);
        const double bar_len = layout.bar_min + shaped * bar_span;

        const double angle = -M_PI / 2.0 + 2.0 * M_PI * i / bar_count;
        const double cos_a = std::cos(angle);
        const double sin_a = std::sin(angle);

        const double x1 = cx + inner_r * cos_a;
        const double y1 = cy + inner_r * sin_a;
        const double x2 = cx + (inner_r + bar_len) * cos_a;
        const double y2 = cy + (inner_r + bar_len) * sin_a;

        // 沿柱长做渐变：根部偏青、柱尖偏紫。色相在青(195)→紫红(330)之间来回扫，
        // 首尾同色所以 12 点方向没有接缝，也不会绕进黄绿橙这些和深紫主题打架的颜色。
        const double hue_wave = std::sin(static_cast<double>(i) / bar_count * M_PI);
        const double hue = 195.0 + 135.0 * hue_wave;
        QColor c_base = QColor::fromHsvF(std::fmod(hue / 360.0, 1.0), 0.55, 0.85, 0.45 + 0.35 * shaped);
        QColor c_tip = QColor::fromHsvF(std::fmod(hue / 360.0, 1.0), 0.75, 1.0, 0.65 + 0.35 * shaped);

        QLinearGradient bar_grad(x1, y1, x2, y2);
        bar_grad.setColorAt(0.0, c_base);
        bar_grad.setColorAt(1.0, c_tip);

        painter.setPen(QPen(QBrush(bar_grad), layout.bar_width, Qt::SolidLine, Qt::RoundCap));
        painter.drawLine(QPointF(x1, y1), QPointF(x2, y2));
    }
}

void AudioVizRenderer::RenderWaveformBand(QPainter& painter, const VizLayout& layout) {
    const QRectF band = layout.wave_rect;
    const double mid_y = band.center().y();
    const double amp = band.height() * 0.45;
    const double hue_shift = audio_vis_smoothed_ * 30.0;
    const double w = band.width();

    // 电平历史每帧都记：波形数据断流（定位/停一下）时回退到电平柱，柱子里有东西可画。
    if (audio_level_history_.size() >= 120)
        audio_level_history_.pop_front();
    audio_level_history_.push_back(audio_vis_smoothed_);

    const int wf_n = static_cast<int>(latest_waveform_points_.size());
    if (wf_n > 2) {
        QPainterPath upper;
        upper.moveTo(band.left(), mid_y);
        for (int i = 0; i < wf_n; ++i) {
            const double x = band.left() + static_cast<double>(i) / (wf_n - 1) * w;
            const double y = mid_y - latest_waveform_points_[i] * amp;
            upper.lineTo(x, y);
        }
        upper.lineTo(band.right(), mid_y);
        upper.lineTo(band.left(), mid_y);

        QLinearGradient fill(0, band.top(), 0, band.bottom());
        fill.setColorAt(0.0, QColor::fromHsvF((220.0 + hue_shift) / 360.0, 0.6, 0.95, 0.35));
        fill.setColorAt(0.5, QColor::fromHsvF((260.0 + hue_shift) / 360.0, 0.5, 0.7, 0.20));
        fill.setColorAt(1.0, QColor::fromHsvF((220.0 + hue_shift) / 360.0, 0.6, 0.95, 0.35));
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawPath(upper);

        // 下半个镜像，做成"中心线对称"的波形带，比单边更耐看
        QPainterPath lower;
        lower.moveTo(band.left(), mid_y);
        for (int i = 0; i < wf_n; ++i) {
            const double x = band.left() + static_cast<double>(i) / (wf_n - 1) * w;
            const double y = mid_y + latest_waveform_points_[i] * amp;
            lower.lineTo(x, y);
        }
        lower.lineTo(band.right(), mid_y);
        lower.lineTo(band.left(), mid_y);

        QLinearGradient mirror(0, band.top(), 0, band.bottom());
        mirror.setColorAt(0.0, QColor::fromHsvF((280.0 + hue_shift) / 360.0, 0.5, 0.85, 0.18));
        mirror.setColorAt(1.0, QColor::fromHsvF((300.0 + hue_shift) / 360.0, 0.4, 0.6, 0.08));
        painter.setPen(Qt::NoPen);
        painter.setBrush(mirror);
        painter.drawPath(lower);

        QPainterPath line;
        for (int i = 0; i < wf_n; ++i) {
            const double x = band.left() + static_cast<double>(i) / (wf_n - 1) * w;
            const double y = mid_y - latest_waveform_points_[i] * amp;
            if (i == 0)
                line.moveTo(x, y);
            else
                line.lineTo(x, y);
        }
        QPen line_pen(QColor::fromHsvF((200.0 + hue_shift) / 360.0, 0.5, 1.0, 0.8));
        line_pen.setWidthF(1.6);
        painter.setPen(line_pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(line);
    } else {
        // 还没有波形数据（刚起播）：在同一条带子里画滚动的电平柱，保证底部不是空的。
        const int n = static_cast<int>(audio_level_history_.size());
        if (n > 1) {
            const double bar_w = w / n;
            for (int i = 0; i < n; ++i) {
                const double v = std::clamp(audio_level_history_[static_cast<size_t>(i)], 0.0, 1.0);
                // 最小高度 2px：静音时也留一排"地平线"，与环形底环同一套观感。
                const double half_h = std::max(1.0, v * amp);
                const double x0 = band.left() + i * bar_w;
                const double bw = std::max(1.0, bar_w - 1.0);
                const double hue = 180.0 + (static_cast<double>(i) / n) * 120.0;
                QLinearGradient g(x0, mid_y - half_h, x0, mid_y + half_h);
                g.setColorAt(0.0, QColor::fromHsvF(hue / 360.0, 0.6, 0.95, 0.9));
                g.setColorAt(1.0, QColor::fromHsvF(hue / 360.0, 0.4, 0.7, 0.4));
                painter.setPen(Qt::NoPen);
                painter.setBrush(g);
                painter.drawRoundedRect(QRectF(x0, mid_y - half_h, bw, half_h * 2.0), 1.5, 1.5);
            }
        }
    }

    // 中线
    painter.setPen(QPen(QColor(255, 255, 255, 25), 1.0));
    painter.drawLine(QPointF(band.left(), mid_y), QPointF(band.right(), mid_y));
}

void AudioVizRenderer::RenderInfoText(QPainter& painter, int width, double timestamp_seconds) const {
    painter.setPen(QColor(200, 200, 220, 140));
    QFont info_font;
    info_font.setPixelSize(12);
    painter.setFont(info_font);
    painter.drawText(QRect(10, 6, width - 20, 18), Qt::AlignLeft | Qt::AlignVCenter,
                     QString("t=%1s  level=%2").arg(timestamp_seconds, 0, 'f', 3).arg(audio_vis_smoothed_, 0, 'f', 3));
}

} // namespace ui
} // namespace videoeye
