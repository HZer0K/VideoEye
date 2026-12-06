// AudioVizRenderer（纯音频模式下的音频可视化渲染器）的接缝测试。
//
// 为什么值得单独测：它把「瞬时音量 / 频谱 / 波形」画到注入的 VideoWidget 上，是从
// PlayerPanel 抽出的独立组件。它有一个明确的防护分支（渲染目标未注入时直接返回），
// 以及一条把「收到数据 -> 画一帧 -> SetFrame 到目标控件」串起来的渲染链。这条链断了
// 不会崩，只会让纯音频模式停在一片占位黑屏 —— 界面上最难发现的一类回归。
//
// 具体盯三件事：
//   1. 未注入渲染目标时收发数据、Reset 都不能崩（player_ 为空指针的历史坑）。
//   2. 首个音量回调必须真的把一帧画进 VideoWidget（渲染前后控件自绘输出不同）。
//   3. 频谱/波形数据必须改变渲染结果 —— 用两个同尺寸、同电平、同时间戳的渲染器对比，
//      排除背景脉动与信息文字造成的干扰，只留"数据确实被画出来"这一条。Reset 之后
//      再收到数据仍然要能正常出帧。
//
// 用 offscreen 平台跑，不需要显示器；靠 QWidget::render() 取控件自绘结果比较像素。

#include <gtest/gtest.h>

#include <QApplication>
#include <QImage>
#include <QKeyEvent>

#include <algorithm>
#include <climits>
#include <vector>

#include "SanitizerSkip.h"
#include "core/domain/model/AudioVisualizationFrame.h"
#include "ui/main_window/VideoWidget.h"
#include "ui/player/AudioVizRenderer.h"

using videoeye::model::AudioVisualizationFrame;
using videoeye::ui::AudioVizRenderer;
using videoeye::ui::VideoWidget;

namespace {

QApplication* EnsureApp() {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    static QApplication* app = [] {
        static int argc = 1;
        static char name[] = "test_audio_viz_renderer";
        static char* argv[] = {name, nullptr};
        return new QApplication(argc, argv);
    }();
    return app;
}

// 让控件自绘一次到一个内存图（不需要 show），用于比较"画了什么"。
QImage RenderToImage(QWidget& widget) {
    QImage image(widget.size(), QImage::Format_ARGB32);
    image.fill(Qt::black);
    widget.render(&image);
    return image;
}

// 两张同尺寸渲染结果的逐像素差异，附带差异像素的外接框。
// 宽矮预览区那两个用例靠它判断"某块区域到底画没画"。
struct ImageDiff {
    int pixels = 0;
    int min_x = INT_MAX;
    int max_x = -1;
    int min_y = INT_MAX;
    int max_y = -1;
};

ImageDiff DiffImage(const QImage& a, const QImage& b) {
    ImageDiff diff;
    if (a.isNull() || b.isNull() || a.size() != b.size() || a.format() != QImage::Format_ARGB32 ||
        b.format() != QImage::Format_ARGB32) {
        return diff;
    }
    for (int y = 0; y < a.height(); ++y) {
        const QRgb* row_a = reinterpret_cast<const QRgb*>(a.constScanLine(y));
        const QRgb* row_b = reinterpret_cast<const QRgb*>(b.constScanLine(y));
        for (int x = 0; x < a.width(); ++x) {
            if (row_a[x] == row_b[x])
                continue;
            ++diff.pixels;
            diff.min_x = std::min(diff.min_x, x);
            diff.max_x = std::max(diff.max_x, x);
            diff.min_y = std::min(diff.min_y, y);
            diff.max_y = std::max(diff.max_y, y);
        }
    }
    return diff;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. 未注入渲染目标：收发数据与 Reset 都不能崩（防护分支）
// ---------------------------------------------------------------------------

TEST(AudioVizRendererTests, WithoutRenderTargetIsSafe) {
    SKIP_UNDER_TSAN("Qt6 的渐变光栅化在 QThreadPool 里并发跑, Qt 自身的容器/分配器不是 TSan-clean");
    EnsureApp();

    AudioVizRenderer renderer; // 不调用 SetVideoWidget
    renderer.OnAudioLevelReady(0.8, 0.0);

    AudioVisualizationFrame frame;
    frame.timestamp_seconds = 0.1;
    frame.spectrum_bins.assign(48, 0.9);
    frame.waveform_points.assign(48, 0.5);
    renderer.OnAudioVisualizationForDisplay(frame);

    renderer.Reset();
    renderer.OnAudioLevelReady(0.5, 1.0);

    SUCCEED(); // 走到这里即代表空指针路径没有解引用
}

// ---------------------------------------------------------------------------
// 2. 首个音量回调必须把一帧画进 VideoWidget
// ---------------------------------------------------------------------------

TEST(AudioVizRendererTests, FirstLevelReadyRendersFrameIntoVideoWidget) {
    SKIP_UNDER_TSAN("Qt6 的渐变光栅化在 QThreadPool 里并发跑, Qt 自身的容器/分配器不是 TSan-clean");
    EnsureApp();

    VideoWidget widget;
    widget.resize(320, 480);

    const QImage before = RenderToImage(widget); // 未注入时的占位画面

    AudioVizRenderer renderer;
    renderer.SetVideoWidget(&widget);
    renderer.OnAudioLevelReady(0.9, 0.5);

    const QImage after = RenderToImage(widget);
    ASSERT_FALSE(before.isNull());
    ASSERT_FALSE(after.isNull());
    // 渲染链真的落地：控件从"视频显示区域"占位变成了渲染出来的可视化帧
    EXPECT_NE(before, after);
}

// ---------------------------------------------------------------------------
// 3. 频谱 / 波形数据必须改变渲染结果，且 Reset 后仍能继续出帧
// ---------------------------------------------------------------------------

TEST(AudioVizRendererTests, SpectrumAndWaveformDataReachRenderTarget) {
    SKIP_UNDER_TSAN("Qt6 的渐变光栅化在 QThreadPool 里并发跑, Qt 自身的容器/分配器不是 TSan-clean");
    EnsureApp();

    // 基线：同尺寸、同电平、同时间戳，但不喂频谱/波形
    VideoWidget plain_widget;
    plain_widget.resize(320, 480);
    AudioVizRenderer plain_renderer;
    plain_renderer.SetVideoWidget(&plain_widget);
    plain_renderer.OnAudioLevelReady(0.0, 0.5);
    const QImage plain = RenderToImage(plain_widget);

    // 对照：先喂频谱/波形，再以完全相同的电平与时间戳触发渲染
    VideoWidget rich_widget;
    rich_widget.resize(320, 480);
    AudioVizRenderer rich_renderer;
    rich_renderer.SetVideoWidget(&rich_widget);

    AudioVisualizationFrame frame;
    frame.timestamp_seconds = 0.5;
    frame.spectrum_bins.assign(64, 0.9);
    frame.waveform_points.assign(64, 0.5);
    rich_renderer.OnAudioVisualizationForDisplay(frame);
    rich_renderer.OnAudioLevelReady(0.0, 0.5);

    const QImage rich = RenderToImage(rich_widget);

    // 背景脉动、占位符、信息文字在两路里完全一致，差异只能来自频谱条/波形
    ASSERT_FALSE(plain.isNull());
    ASSERT_FALSE(rich.isNull());
    EXPECT_NE(plain, rich);

    // Reset 清空运行状态后，再来一帧仍应正常渲染（不能只剩占位画面）
    VideoWidget placeholder;
    placeholder.resize(320, 480);
    const QImage placeholder_image = RenderToImage(placeholder);

    rich_renderer.Reset();
    rich_renderer.OnAudioLevelReady(0.7, 1.0);
    const QImage after_reset = RenderToImage(rich_widget);
    EXPECT_NE(placeholder_image, after_reset);
}

// ---------------------------------------------------------------------------
// 4. 宽矮预览区（纯音频模式的实际尺寸）的律动区必须画完整
//
// 崩溃不掉、只是"少画一块"的回归最难发现：视频区在纯音频模式下本来就扁，
// 旧布局按 h*38% 定环心、按 h-10 定波形带底边，865x160 时环外半径 91.6px 而环心
// 只距顶边 60px（环顶被切掉 31px），底部波形带只剩 10px 又过不了 20px 的高度阈值
// —— 屏幕上就是"半圈频谱 + 一条空白带"。这两个用例把这个尺寸钉住。
// ---------------------------------------------------------------------------

TEST(AudioVizRendererTests, SilentSpectrumStillClosesTheRing) {
    SKIP_UNDER_TSAN("Qt6 的渐变光栅化在 QThreadPool 里并发跑, Qt 自身的容器/分配器不是 TSan-clean");
    EnsureApp();

    const QSize size(865, 160);

    // 基线：完全没有频谱数据，环整套不画
    VideoWidget plain_widget;
    plain_widget.resize(size);
    AudioVizRenderer plain_renderer;
    plain_renderer.SetVideoWidget(&plain_widget);
    plain_renderer.OnAudioLevelReady(0.0, 0.0);
    const QImage plain = RenderToImage(plain_widget);

    // 对照：64 个全零频段（静音段落）。柱子长度为零，但环必须仍然闭合
    VideoWidget silent_widget;
    silent_widget.resize(size);
    AudioVizRenderer silent_renderer;
    silent_renderer.SetVideoWidget(&silent_widget);
    AudioVisualizationFrame silence;
    silence.spectrum_bins.assign(64, 0.0);
    silent_renderer.OnAudioVisualizationForDisplay(silence);
    silent_renderer.OnAudioLevelReady(0.0, 0.0);
    const QImage silent = RenderToImage(silent_widget);

    const ImageDiff diff = DiffImage(plain, silent);
    ASSERT_FALSE(plain.isNull());
    ASSERT_FALSE(silent.isNull());
    // 底环 + 最小柱长：静音时环依然是一整圈，而不是"只画有能量的那几根"
    EXPECT_GT(diff.pixels, 200);

    const int cx = size.width() / 2;
    EXPECT_LT(diff.min_x, cx - 20) << "环没有覆盖到封面左侧";
    EXPECT_GT(diff.max_x, cx + 20) << "环没有覆盖到封面右侧";
    // 整圈落在画面内：环顶/环底的像素不能贴到控件上下边缘（贴边即是被裁掉）
    EXPECT_GT(diff.min_y, 0);
    EXPECT_LT(diff.max_y, size.height() - 1);
}

TEST(AudioVizRendererTests, ShortWidePreviewDrawsWaveformBand) {
    SKIP_UNDER_TSAN("Qt6 的渐变光栅化在 QThreadPool 里并发跑, Qt 自身的容器/分配器不是 TSan-clean");
    EnsureApp();

    const QSize size(865, 160);
    AudioVisualizationFrame base;
    base.spectrum_bins.assign(64, 0.2);

    // 有波形数据：底部波形带必须画出来（旧布局在这个尺寸下 wf_h=10 直接跳过）
    VideoWidget with_band_widget;
    with_band_widget.resize(size);
    AudioVizRenderer with_band_renderer;
    with_band_renderer.SetVideoWidget(&with_band_widget);
    AudioVisualizationFrame with_wave = base;
    with_wave.waveform_points.resize(64);
    for (size_t i = 0; i < with_wave.waveform_points.size(); ++i) {
        with_wave.waveform_points[i] = (i % 2 == 0) ? 0.85 : -0.85;
    }
    with_band_renderer.OnAudioVisualizationForDisplay(with_wave);
    with_band_renderer.OnAudioLevelReady(0.4, 0.0);
    const QImage with_band = RenderToImage(with_band_widget);

    // 无波形数据：同一环、同一电平，只是底带没有内容
    VideoWidget bare_widget;
    bare_widget.resize(size);
    AudioVizRenderer bare_renderer;
    bare_renderer.SetVideoWidget(&bare_widget);
    bare_renderer.OnAudioVisualizationForDisplay(base);
    bare_renderer.OnAudioLevelReady(0.4, 0.0);
    const QImage bare = RenderToImage(bare_widget);

    const ImageDiff diff = DiffImage(with_band, bare);
    ASSERT_FALSE(with_band.isNull());
    ASSERT_FALSE(bare.isNull());
    EXPECT_GT(diff.pixels, 500) << "宽矮预览区里底部波形带没有画出来";
    // 差异必须落在底带内（控件下方四分之一），环与封面在两路里完全一致
    EXPECT_GT(diff.min_y, size.height() * 3 / 4);
    EXPECT_LT(diff.max_y, size.height());
}

// ---------------------------------------------------------------------------
// VideoWidget 的播放器快捷键：控件只把按键翻译成信号，具体动作由 PlayerPanel 决定。
// 用 sendEvent 直接投递，不依赖真实窗口焦点（offscreen 下也没有焦点）。
// ---------------------------------------------------------------------------
TEST(VideoWidgetShortcutTests, KeysEmitPlayerIntents) {
    EnsureApp();
    VideoWidget widget;
    int toggles = 0;
    int seeks = 0;
    int steps = 0;
    int volumes = 0;
    int mutes = 0;
    int last_seek = 0;
    int last_step = 0;
    int last_volume = 0;
    QObject::connect(&widget, &VideoWidget::TogglePlayRequested, [&] { ++toggles; });
    QObject::connect(&widget, &VideoWidget::SeekRelativeRequested, [&](int delta) {
        ++seeks;
        last_seek = delta;
    });
    QObject::connect(&widget, &VideoWidget::StepFrameRequested, [&](int direction) {
        ++steps;
        last_step = direction;
    });
    QObject::connect(&widget, &VideoWidget::VolumeDeltaRequested, [&](int delta) {
        ++volumes;
        last_volume = delta;
    });
    QObject::connect(&widget, &VideoWidget::MuteToggleRequested, [&] { ++mutes; });

    const auto press = [&widget](int key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
        QKeyEvent event(QEvent::KeyPress, key, modifiers);
        QApplication::sendEvent(&widget, &event);
    };

    press(Qt::Key_Space);
    EXPECT_EQ(toggles, 1);

    press(Qt::Key_Right);
    EXPECT_EQ(last_seek, 5000);
    press(Qt::Key_Left);
    EXPECT_EQ(last_seek, -5000);
    EXPECT_EQ(seeks, 2);

    // Shift+方向键是逐帧，不能再同时触发 5 秒快进/快退
    press(Qt::Key_Right, Qt::ShiftModifier);
    EXPECT_EQ(last_step, 1);
    press(Qt::Key_Left, Qt::ShiftModifier);
    EXPECT_EQ(last_step, -1);
    EXPECT_EQ(steps, 2);
    EXPECT_EQ(seeks, 2);

    press(Qt::Key_Up);
    EXPECT_EQ(last_volume, 5);
    press(Qt::Key_Down);
    EXPECT_EQ(last_volume, -5);
    EXPECT_EQ(volumes, 2);

    press(Qt::Key_M);
    EXPECT_EQ(mutes, 1);
    // 带修饰键的 M 留给菜单/编辑快捷键，不当作静音
    press(Qt::Key_M, Qt::ControlModifier);
    EXPECT_EQ(mutes, 1);
}

// 导出当前帧取的是控件里那张原图（不是按控件尺寸缩放后的结果），
// 否则 4K 素材会被导出成窗口大小。
TEST(VideoWidgetShortcutTests, CurrentFrameKeepsSourceResolution) {
    EnsureApp();
    VideoWidget widget;
    widget.resize(320, 180);
    EXPECT_TRUE(widget.currentFrame().isNull());

    QImage source(1920, 1080, QImage::Format_ARGB32);
    source.fill(Qt::darkCyan);
    widget.SetFrame(source);
    EXPECT_EQ(1920, widget.currentFrame().width());
    EXPECT_EQ(1080, widget.currentFrame().height());

    widget.Clear();
    EXPECT_TRUE(widget.currentFrame().isNull());
}