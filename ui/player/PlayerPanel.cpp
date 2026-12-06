#include "ui/player/PlayerPanel.h"

#include "core/domain/io/ImageFolderScan.h"
#include "core/domain/model/ImageOrientation.h"
#include "core/player/AnalysisBus.h"
#include "core/player/MediaPlayer.h"
#include "infrastructure/logging/Logger.h"
#include "ui/player/AudioVizRenderer.h"
#include "ui/player/ControlBarWidget.h"
#include "ui/player/ImageFileOrientation.h"
#include "ui/player/ImageOrientationTransform.h"
#include "ui/player/ImageSequencePlayer.h"
#include "ui/player/RawImageSequence.h"
#include "ui/theme/AppTheme.h"

#include <chrono>
#include <cstddef>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLinearGradient>
#include <QMessageBox>
#include <QMetaObject>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalBlocker>
#include <QStyle>
#include <QTransform>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace videoeye {
namespace ui {

namespace {
constexpr int kVideoMinHeight = 160;
// 并排（左右）模式下播放区占的宽度比例；余下给分析内容。
constexpr int kSideBySidePlayerShare = 42;
// 并排时分析区至少要有这么宽（表格 + 详情两栏的底线），否则"并排"只剩一条缝。
constexpr int kSideBySideContentMinWidth = 560;
// 上下模式下内容区再挤也要留一点：窗口被压得很矮时只按最小高度钳制会算出负数。
constexpr int kMinContentHeight = 80;

} // namespace

PlayerPanel::PlayerPanel(QWidget* parent) : QWidget(parent) {
    SetupUI();
    // Raw 图像序列：SetupConnections() 要把控制栏的「上一帧/下一帧」按钮连到它，
    // 所以必须在 SetupConnections() 之前建好并注入依赖（否则连到 nullptr 会静默失效）。
    raw_seq_ = new RawImageSequence(this);
    raw_seq_->SetVideoWidget(video_widget_);
    raw_seq_->SetControlBar(control_bar_);
    // 图片序列预览：同样要在 SetupConnections 之前就位（控制栏分派会用到它）。
    image_seq_ = new ImageSequencePlayer(this);
    image_seq_->SetVideoWidget(video_widget_);
    image_seq_->SetControlBar(control_bar_);
    SetupConnections();
    // 音频可视化渲染器：自管计时器/状态，渲染目标在 SetupUI 之后注入（video_widget_ 已建好）。
    audio_vis_ = new AudioVizRenderer(this);
    audio_vis_->SetVideoWidget(video_widget_);
    // 转发 Raw 组件信号（保持 MainWindow 对 PlayerPanel 的公开接口不变）。
    connect(raw_seq_, &RawImageSequence::StatusMessage, this, &PlayerPanel::StatusMessage);
    connect(raw_seq_, &RawImageSequence::RawImageInfoReady, this, &PlayerPanel::RawImageInfoReady);
    connect(raw_seq_, &RawImageSequence::RawFrameShown, this, [this](const QImage& frame, const QString& codec) {
        // overlay 的编码/分辨率缓存归面板所有，由这里写 last_overlay_codec_ 并刷新。
        last_overlay_codec_ = codec;
        RefreshOverlayMediaInfo(&frame);
    });
    // Raw 连续播放不属于 MediaPlayer 的状态机，按钮图标由组件回报的播放状态驱动。
    connect(raw_seq_, &RawImageSequence::RawPlaybackStateChanged, this, [this](bool playing) {
        if (control_bar_ && control_bar_->playPauseButton()) {
            control_bar_->playPauseButton()->setIcon(
                style()->standardIcon(playing ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay));
        }
    });
    // 图片序列：状态栏文本直接转发；帧显示后由面板写叠加层的编码并刷新（与 Raw 同约定）。
    connect(image_seq_, &ImageSequencePlayer::StatusMessage, this, &PlayerPanel::StatusMessage);
    connect(image_seq_, &ImageSequencePlayer::FrameShown, this, [this](const QImage& frame, const QString& codec) {
        last_overlay_codec_ = codec;
        RefreshOverlayMediaInfo(&frame);
    });
    connect(image_seq_, &ImageSequencePlayer::PlaybackStateChanged, this, [this](bool playing) {
        if (control_bar_ && control_bar_->playPauseButton()) {
            control_bar_->playPauseButton()->setIcon(
                style()->standardIcon(playing ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay));
        }
        last_status_text_ = playing ? tr("图片序列播放中") : tr("图片序列已暂停");
        UpdateOverlay();
    });
}

PlayerPanel::~PlayerPanel() = default;

// ============================================================================
// UI 构建
// ============================================================================

void PlayerPanel::SetupUI() {
    QVBoxLayout* root_layout = new QVBoxLayout(this);
    root_layout->setContentsMargins(0, 0, 0, 0);
    root_layout->setSpacing(0);

    // --- 视频显示区 ---
    video_widget_ = new VideoWidget(this);
    video_widget_->setMinimumSize(320, kVideoMinHeight);
    video_widget_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    root_layout->addWidget(video_widget_);

    // --- 控制栏（已抽为独立组件 ControlBarWidget，见 ui/player/ControlBarWidget.{h,cpp}）---
    control_bar_ = new ControlBarWidget(this);
    root_layout->addWidget(control_bar_);
}

void PlayerPanel::SetupConnections() {
    // 控制栏子控件的用户意图全部通过 ControlBarWidget 的访问器连回 PlayerPanel（协调层）；
    // 音量 / 静音两个纯本地 handler 留在 ControlBarWidget 内部，不在此处连接。
    connect(control_bar_->playPauseButton(), &QPushButton::clicked, this, &PlayerPanel::OnPlayPause);
    connect(control_bar_->stopButton(), &QPushButton::clicked, this, &PlayerPanel::OnStop);
    // 上一帧/下一帧是多模态按钮：Raw 序列翻帧、静图翻同目录的上一张/下一张。
    // 以前直接连 RawImageSequence 的槽，非 Raw 模式下点了什么也不会发生（按钮本来是
    // 隐藏的，但一旦哪条路径忘了隐藏就成了死按钮）。改为在协调层分派，模式归属只有一处。
    connect(control_bar_->prevFrameButton(), &QPushButton::clicked, this, [this]() {
        if (raw_seq_->IsShowingRawImage()) {
            raw_seq_->OnPrevRawFrame();
        } else if (image_seq_ && image_seq_->IsShowing()) {
            if (image_seq_->IsPlaying())
                image_seq_->Stop();
            image_seq_->ShowFrame(image_seq_->CurrentIndex() - 1);
        } else {
            StepImageFile(-1);
        }
    });
    connect(control_bar_->nextFrameButton(), &QPushButton::clicked, this, [this]() {
        if (raw_seq_->IsShowingRawImage()) {
            raw_seq_->OnNextRawFrame();
        } else if (image_seq_ && image_seq_->IsShowing()) {
            if (image_seq_->IsPlaying())
                image_seq_->Stop();
            image_seq_->ShowFrame(image_seq_->CurrentIndex() + 1);
        } else {
            StepImageFile(+1);
        }
    });
    connect(control_bar_->mvOverlayButton(), &QPushButton::toggled, this, &PlayerPanel::OnMvOverlayToggled);
    connect(control_bar_->exportFrameButton(), &QPushButton::clicked, this, &PlayerPanel::ExportCurrentFrame);
    // 动图循环：开关状态直接交给播放引擎，EOF 处由解码线程决定是否回起点。
    connect(control_bar_->loopButton(), &QPushButton::toggled, this, [this](bool on) {
        if (player_)
            player_->SetAnimatedImageLoop(on);
    });

    connect(control_bar_->collapseButton(), &QPushButton::clicked, this, [this]() { SetPlayerAreaVisible(false); });

    // 画面快捷键：空格播放/暂停、←/→ ±5s、Shift+←/→ 逐帧、↑/↓ 音量、M 静音。
    // 绑定在视频 widget 上（要求画面有焦点），不抢分析表格与输入框的方向键。
    connect(video_widget_, &VideoWidget::TogglePlayRequested, this, &PlayerPanel::OnPlayPause);
    connect(video_widget_, &VideoWidget::SeekRelativeRequested, this, &PlayerPanel::OnSeekRelative);
    connect(video_widget_, &VideoWidget::StepFrameRequested, this, &PlayerPanel::OnStepFrame);
    connect(video_widget_, &VideoWidget::VolumeDeltaRequested, this, &PlayerPanel::OnVolumeDelta);
    connect(video_widget_, &VideoWidget::MuteToggleRequested, this,
            [this]() { control_bar_->volumeButton()->click(); });

    // 进度条交互:
    //  - 拖动中由 sliderMoved 做"节流的关键帧预览" (画面跟手且不过度占用 UI 线程)
    //  - valueChanged 仅在非拖动时生效 (键盘方向键/程序化跳转), 按当前模式定位
    //  - 释放时由 sliderReleased 按当前选择的定位方式 (关键帧/精确值) 做最终定位
    connect(control_bar_->seekSlider(), &QSlider::sliderPressed, this, [this]() {
        slider_dragging_ = true;
        if (player_)
            player_->SetSeekDragging(true); // 拖动期间抑制音频, 避免杂音
    });
    connect(control_bar_->seekSlider(), &QSlider::sliderMoved, this, [this](int v) {
        // 拖动中: 实时预览 (画面跟手)。两条分支都要节流到 ~100ms 一次 ——
        // 非 Raw 分支每像素调一次 av_seek_frame 早就卡，Raw 序列这边更卡：
        // 每像素 ShowRawFrame 要整帧读盘 + 做 YUV->RGB 转换，1080p 一次几十毫秒，
        // 一拖就滑不动了。
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - last_drag_seek_ms_ < 100)
            return;
        last_drag_seek_ms_ = now;
        if (raw_seq_->IsShowingRawImage()) {
            raw_seq_->StopRawPlayback(); // 手动拖动即暂停，避免定时器与拖动抢帧
            raw_seq_->ShowRawFrame(v);
            return;
        }
        if (image_seq_ && image_seq_->IsShowing()) {
            // 每张都要真解一次（QPixmap 级别没有"预览帧"可跳），所以同样必须节流。
            if (image_seq_->IsPlaying())
                image_seq_->Stop();
            image_seq_->ShowFrame(v);
            return;
        }
        if (player_)
            player_->Seek(v, model::SeekMode::NearestKeyframe);
    });
    connect(control_bar_->seekSlider(), &QSlider::valueChanged, this, [this](int v) {
        if (slider_dragging_)
            return; // 拖动中由 sliderMoved 处理预览, 此处跳过
        OnSeek(v);  // 键盘/程序化跳转: 按当前模式定位
    });
    connect(control_bar_->seekSlider(), &QSlider::sliderReleased, this, [this]() {
        slider_dragging_ = false;
        if (player_)
            player_->SetSeekDragging(false);         // 恢复音频
        OnSeek(control_bar_->seekSlider()->value()); // 释放时按当前定位方式真正 seek
    });
}

void PlayerPanel::SetCurrentSource(const QString& source) {
    current_source_ = source;
    image_input_ = false;
    is_animated_image_ = false;
    keep_finished_image_ = false;
    last_displayed_frame_ = QImage();
    exif_transform_ = QTransform();
    // 换源即回到"适应窗口"：上一份文件被放到 1:1 或放大看像素，下个文件不该继承。
    if (video_widget_)
        video_widget_->ResetZoom();
    ClearImageFolderNav();
    // 换源即退出"图片序列"：那是上一个目录的帧组，新源跟它没有任何关系。
    if (image_seq_)
        image_seq_->Reset();
    // 换源即复位循环开关：新文件多半不是动图，留着勾选会让下一次开图莫名循环。
    if (control_bar_) {
        if (QPushButton* loop = control_bar_->loopButton()) {
            QSignalBlocker blocker(loop); // 只改 UI，不要回调到播放引擎
            loop->setChecked(false);
            loop->setVisible(false);
        }
    }
    if (player_)
        player_->SetAnimatedImageLoop(false);
    // 换源: 清掉上一份文件的叠加层缓存与状态栏统计, 避免新文件沿用旧分辨率/编码。
    // 放在这里而不是 ResetVideoUI, 是因为后者经 queued 回调执行, 可能晚于新内容的显示。
    last_overlay_fps_.clear();
    last_overlay_resolution_.clear();
    last_overlay_codec_.clear();
    last_status_text_.clear();
    last_known_state_ = model::PlayerState::Stopped;
    UpdateOverlay();
    emit StreamStatsDisplayReady(QString());
}

void PlayerPanel::SetMediaPlayer(player::MediaPlayer* player) {
    if (player_ == player)
        return;
    player_ = player;
    // 把播放器指针透传给控制栏：音量 / 静音两个本地 handler 需要它来调 SetVolume。
    if (control_bar_)
        control_bar_->SetMediaPlayer(player);
    if (!player_)
        return;

    connect(player_, &player::MediaPlayer::StateChanged, this, &PlayerPanel::OnStateChanged);
    connect(player_, &player::MediaPlayer::FrameReady, this, &PlayerPanel::OnFrameReady);
    connect(player_, &player::MediaPlayer::PositionChanged, this, &PlayerPanel::OnPositionChanged);
    connect(player_, &player::MediaPlayer::Error, this, &PlayerPanel::OnError);
    connect(player_, &player::MediaPlayer::OpenFailed, this, &PlayerPanel::OnOpenFailed);
    // 点播放触发的异步打开完成后续播 (见 OnPlayPause / OnPlayerOpenFinished)。
    connect(player_, &player::MediaPlayer::OpenFinished, this, &PlayerPanel::OnPlayerOpenFinished);
    connect(player_, &player::MediaPlayer::PlaybackFinished, this, &PlayerPanel::OnPlaybackFinished);
    connect(player_, &player::MediaPlayer::MediaModeChanged, this, &PlayerPanel::OnMediaModeChanged);
    // 下面三条属于实时分析，走分析总线而不是门面（见 core/player/AnalysisBus.h）。
    player::AnalysisBus& bus = player_->analysis_bus();
    connect(&bus, &player::AnalysisBus::AudioLevelReady, this, &PlayerPanel::OnAudioLevelReady);
    connect(&bus, &player::AnalysisBus::AudioVisualizationReady, this, &PlayerPanel::OnAudioVisualizationForDisplay);
    // 实时码流统计: 与 AnalysisPanel 并列消费同一个信号, 此处用于叠加层 FPS 与状态栏常驻显示。
    // 注意 MediaPlayer 仅在 analysis_enabled_ 时每 10 帧发射一次, 未开启分析时无数据。
    connect(&bus, &player::AnalysisBus::StreamStatsReady, this, &PlayerPanel::OnStreamStatsUpdate);
}

void PlayerPanel::UpdateOverlay() {
    if (!video_widget_)
        return;

    // 图片序列不走播放器状态机：它的"在播"必须单独算进来，否则序列正在自动推进，
    // 叠加层却按 Stopped 画中央播放按钮，看起来像卡住了。
    const bool image_seq_playing = image_seq_ && image_seq_->IsShowing() && image_seq_->IsPlaying();
    const bool is_playing = image_seq_playing || (last_known_state_ == model::PlayerState::Playing);
    ui::VideoOverlayInfo overlay;
    overlay.is_playing = is_playing;
    overlay.has_video = !audio_only_mode_ && !raw_seq_->IsShowingRawImage();
    overlay.status = last_status_text_;
    // 暂停时清掉 FPS: 统计值停在最后一帧会误导
    if (image_seq_playing && image_seq_) {
        overlay.fps = tr("%1 fps").arg(image_seq_->Fps());
    } else {
        overlay.fps = is_playing ? last_overlay_fps_ : QString();
    }
    overlay.resolution = last_overlay_resolution_;
    overlay.codec = last_overlay_codec_;
    video_widget_->SetOverlayInfo(overlay);
    video_widget_->SetCenterPlayButtonVisible(!is_playing && overlay.has_video && !keep_finished_image_);
}

void PlayerPanel::RefreshOverlayMediaInfo(const QImage* frame) {
    bool changed = false;

    // 编码: StreamInfo 在 Open 阶段填充, 取到即缓存 (取到前每帧重试, 应对填充时序)
    if (last_overlay_codec_.isEmpty() && player_) {
        const auto& v = player_->GetStreamInfo().video;
        QString codec = QString::fromStdString(v.format);
        if (codec.isEmpty()) {
            codec = QString::fromStdString(v.codec_id);
        }
        if (!codec.isEmpty()) {
            last_overlay_codec_ = codec;
            changed = true;
        }
    }

    // 分辨率: 以实际帧尺寸为准 (StreamInfo 的 width/height 依赖 MediaInfo, 可能为空)
    if (frame && !frame->isNull()) {
        const QString res = QStringLiteral("%1x%2").arg(frame->width()).arg(frame->height());
        if (res != last_overlay_resolution_) {
            last_overlay_resolution_ = res;
            changed = true;
        }
    }

    if (changed) {
        UpdateOverlay();
    }
}

// ============================================================================
// 播放区显隐
// ============================================================================

bool PlayerPanel::IsPlayerAreaVisible() const {
    return player_area_visible_;
}

// ----------------------------------------------------------------------------
// 布局预设（默认 / 分析）
// ----------------------------------------------------------------------------

void PlayerPanel::ApplyLayoutPreset(LayoutPreset preset, bool persist) {
    const bool changed = (layout_preset_ != preset);
    layout_preset_ = preset;

    if (changed && persist) {
        // 与显隐一样持久化: 下次启动沿用（没有存过时由 RestoreLayoutPreset 的默认值决定）
        QSettings settings;
        settings.setValue(QStringLiteral("ui/playerLayoutPreset"), static_cast<int>(preset));
    }

    if (!splitter_ || splitter_->count() != 2) {
        // 分割器还没接上（构造期）: 只记住预设，展开/接线后自然按它分配
        emit LayoutPresetChanged(preset);
        return;
    }
    if (!IsPlayerAreaVisible()) {
        // 收起态下播放区隐藏、比例无意义: 记下待应用，展开时按新预设分配
        pending_preset_apply_ = true;
        emit LayoutPresetChanged(preset);
        return;
    }
    ApplyPresetSizes();
    emit LayoutPresetChanged(preset);
}

QWidget* PlayerPanel::ContentWidget() const {
    if (!splitter_ || splitter_->count() != 2)
        return nullptr;
    QWidget* first = splitter_->widget(0);
    return (first == this) ? splitter_->widget(1) : first;
}

void PlayerPanel::MovePlayerToEdge(bool right_side) {
    if (!splitter_ || splitter_->count() != 2)
        return;
    const int want = right_side ? 1 : 0;
    if (splitter_->indexOf(this) == want)
        return;
    if (want == 1) {
        splitter_->addWidget(this); // 移到末尾 = 右侧
    } else {
        splitter_->insertWidget(0, this); // 移回开头 = 顶部
    }
}

void PlayerPanel::ApplyPresetSizes() {
    if (!splitter_ || splitter_->count() != 2)
        return;

    const bool side_by_side = (layout_preset_ == LayoutPreset::SideBySide);
    // 朝向与"预览在哪一侧"必须一起定：只改 orientation 的话预览会留在左边，
    // 与"分析区 + 右侧预览"的口径不符。
    splitter_->setOrientation(side_by_side ? Qt::Horizontal : Qt::Vertical);
    MovePlayerToEdge(side_by_side);

    QWidget* content = ContentWidget();
    if (!content)
        return;
    const int player_index = splitter_->indexOf(this);
    const int content_index = splitter_->indexOf(content);
    if (player_index < 0 || content_index < 0)
        return;

    // 拖动后的拉伸权重也跟着朝向走：分析内容永远是"该多拿空间"的那一半
    // （上下模式播放区拿 3 是因为竖屏下画面本身更吃高度，这是既定产品口径）。
    splitter_->setStretchFactor(content_index, 3);
    splitter_->setStretchFactor(player_index, side_by_side ? 1 : 3);

    const QRect available = splitter_->contentsRect();
    const int total = (side_by_side ? available.width() : available.height()) - splitter_->handleWidth();
    if (total <= 0)
        return;

    // 默认 58% / 分析 30% / 并排 42%（宽度）
    int player_share = 0;
    if (side_by_side) {
        player_share = total * kSideBySidePlayerShare / 100;
    } else {
        player_share = (layout_preset_ == LayoutPreset::Monitor) ? total * 58 / 100 : total * 30 / 100;
    }

    if (side_by_side) {
        const int player_min = minimumSizeHint().expandedTo(minimumSize()).width();
        const int content_min =
            std::max(content->minimumSizeHint().expandedTo(content->minimumSize()).width(), kSideBySideContentMinWidth);
        if (total < player_min + content_min)
            return;
        player_share = std::max(player_share, player_min);
        player_share = std::min(player_share, total - content_min);
    } else {
        const int player_min = MinimumHeightHint();
        const int content_min = std::max(content->minimumSizeHint().height(), content->minimumHeight());
        player_share = std::max(player_share, player_min);
        player_share = std::min(player_share, total - content_min);
        // 内容区再挤也要留一点：窗口被压得很矮时（total 接近 player_min），
        // 只按上面的钳制会算出负的第二个尺寸，下面那栏直接消失。
        if (total - player_share < kMinContentHeight)
            player_share = total - kMinContentHeight;
        if (player_share < player_min)
            return; // 实在放不下就别动（用户手动拖的结果保留）
    }

    if (player_share <= 0 || total - player_share <= 0)
        return;

    QList<int> target;
    target.resize(2);
    target[player_index] = player_share;
    target[content_index] = total - player_share;
    splitter_->setSizes(target);
}

void PlayerPanel::RestoreLayoutPreset(LayoutPreset default_preset) {
    QSettings settings;
    const QVariant stored = settings.value(QStringLiteral("ui/playerLayoutPreset"));
    LayoutPreset preset = default_preset;
    if (stored.isValid()) {
        const int value = stored.toInt();
        switch (value) {
        case static_cast<int>(LayoutPreset::Analysis):
            preset = LayoutPreset::Analysis;
            break;
        case static_cast<int>(LayoutPreset::SideBySide):
            preset = LayoutPreset::SideBySide;
            break;
        default:
            preset = LayoutPreset::Monitor;
            break;
        }
    }
    layout_preset_ = preset;
    if (IsPlayerAreaVisible()) {
        ApplyPresetSizes();
    } else {
        pending_preset_apply_ = true;
    }
    emit LayoutPresetChanged(preset);
}

void PlayerPanel::SetPlayerAreaVisible(bool visible, bool persist) {
    if (player_area_visible_ == visible)
        return;
    player_area_visible_ = visible;

    // 收起前记住分割比例: QSplitter 在子部件隐藏时会把空间全部让给另一个,
    // 不保存的话展开后播放区会缩成一条。
    if (!visible && splitter_) {
        saved_splitter_sizes_ = splitter_->sizes();
    }

    setVisible(visible);

    if (visible && splitter_ && saved_splitter_sizes_.size() == splitter_->count()) {
        splitter_->setSizes(saved_splitter_sizes_);
        // 收起期间用户可能切过预设: 展开时按新预设分配，而不是复活收起前的旧比例
        if (pending_preset_apply_) {
            pending_preset_apply_ = false;
            ApplyPresetSizes();
        }
    }

    // 画面输出抑制: 收起后解码线程不再 present / sws_scale, 但解码、实时分析与
    // 音频继续跑 (分析页的码流/宏块等数据仍会更新)。
    if (player_) {
        player_->SetRenderingSuppressed(!visible);
    }

    if (persist) {
        QSettings settings;
        settings.setValue(QStringLiteral("ui/playerAreaVisible"), visible);
        emit StatusMessage(visible ? tr("已展开播放区") : tr("已收起播放区, 分析区占满 (F9 展开)"), 3000);
    }

    emit VisibilityChanged(visible);
}

void PlayerPanel::RestoreVisibility() {
    QSettings settings;
    const QVariant stored = settings.value(QStringLiteral("ui/playerAreaVisible"));
    const bool visible = stored.isValid() ? stored.toBool() : true;
    LOG_INFO("恢复播放区显隐: 配置值=" + (stored.isValid() ? stored.toString().toStdString() : std::string("<none>")) +
             " 解析为=" + (visible ? "显示" : "收起") + " (配置文件: " + settings.fileName().toStdString() + ")");
    SetPlayerAreaVisible(visible, false);
}

int PlayerPanel::MinimumHeightHint() const {
    if (!IsPlayerAreaVisible())
        return 0;
    // 控制栏高度由 ControlBarWidget 固定为 56 (见其 kControlBarHeight)，这里取真实高度，
    // 避免与组件内常量重复定义产生不一致。
    const int bar_height = control_bar_ ? control_bar_->height() : 56;
    return (video_widget_ ? video_widget_->minimumHeight() : kVideoMinHeight) + bar_height;
}

// ============================================================================
// 播放控制
// ============================================================================

void PlayerPanel::OnPlayPause() {
    if (!player_) {
        return;
    }

    if (raw_seq_->IsShowingRawImage()) {
        if (raw_seq_->IsRawPlaying()) {
            raw_seq_->StopRawPlayback();
            emit StatusMessage(tr("已暂停"), 0);
        } else if (!raw_seq_->StartRawPlayback()) {
            emit StatusMessage(tr("当前为图像文件，无法播放"), 0);
        }
        return;
    }

    if (image_seq_ && image_seq_->IsShowing()) {
        if (image_seq_->IsPlaying()) {
            image_seq_->Stop();
            emit StatusMessage(tr("已暂停"), 0);
        } else if (!image_seq_->Start()) {
            emit StatusMessage(tr("图片序列无法播放"), 0);
        }
        return;
    }

    const auto state = player_->GetState();

    // ---- 图片重播：不重新打开文件 ----
    // 打开时已经走过一轮探测 + 解码，播完再点播放没有理由再来一遍。
    if (image_input_ && (state == model::PlayerState::Stopped || state == model::PlayerState::Error)) {
        if (!is_animated_image_) {
            // 静图：实测 image2 的 seek 回 0 读不出包，重新 OpenAsync 只是白等探测，
            // 直接复用缓存帧 —— 内容完全相同，而且是瞬时的。
            if (!last_displayed_frame_.isNull()) {
                keep_finished_image_ = true;
                video_widget_->SetFrame(last_displayed_frame_);
                last_status_text_ = tr("图像已显示");
                UpdateOverlay();
                emit StatusMessage(last_status_text_, 0);
                return;
            }
        } else if (player_->RestartFromStart()) {
            // 动图：回到起点重新解码（gif/apng 的 seek 实测都能重读全部帧），
            // 保留动画本身，也不重新打开文件。StateChanged(Playing) 会接手 UI。
            return;
        }
        // 缓存缺失 / 重启失败时落回下面的"重新打开"，行为与改动前一致。
    }

    // 如果处于Idle/Stopped/Error状态，先打开媒体
    if ((state == model::PlayerState::Idle || state == model::PlayerState::Stopped ||
         state == model::PlayerState::Error) &&
        !current_source_.isEmpty()) {
        // 事务式异步打开: 打开/探测放后台线程, 完成后经 OpenFinished 回 UI 再续播,
        // 不在 UI 线程阻塞。open_then_play_ 记住"这次是点播放触发的"。
        open_then_play_ = true;
        player_->OpenAsync(current_source_);
        return;
    }

    // 根据当前状态切换播放/暂停
    if (state == model::PlayerState::Playing) {
        player_->Pause();
    } else {
        player_->Play();
    }
}

void PlayerPanel::OnPlayerOpenFinished(bool ok) {
    const bool continue_play = open_then_play_;
    open_then_play_ = false;
    if (!player_) {
        return;
    }
    image_input_ = ok && player_->GetStreamInfo().is_image_input;
    is_animated_image_ = image_input_ && player_->GetStreamInfo().is_animated_image;
    // 每次打开都复位：循环是"这一份文件这一次看"的会话内选择，不跨文件继承。
    last_displayed_frame_ = QImage();
    if (player_)
        player_->SetAnimatedImageLoop(false);
    if (control_bar_) {
        if (QPushButton* loop = control_bar_->loopButton()) {
            QSignalBlocker blocker(loop);
            loop->setChecked(false);
            loop->setVisible(is_animated_image_);
        }
    }
    // 手机竖拍的 JPEG 靠 EXIF 声明方向，解码像素是横的：只影响显示，不影响分析与导出。
    // 落一条日志：方向错了（照片躺着）时，先要能看出"到底读到了几"，而不是猜解析器有没有生效。
    if (image_input_) {
        const model::ImageOrientation orientation = ReadImageOrientationFromFile(current_source_);
        exif_transform_ = OrientationToTransform(orientation);
        if (orientation != model::ImageOrientation::None) {
            LOG_INFO("图片方向: EXIF " + std::to_string(static_cast<int>(orientation)) + " -> " +
                     current_source_.toStdString());
        }
    } else {
        exif_transform_ = QTransform();
    }
    // 翻页列表只对图片有意义（视频的"上一帧/下一帧"是时间轴上的事，另有入口）。
    RefreshImageFolderNav();
    // 打开收尾时把进度条的总量与可用性定下来：时长未知（直播流 / 估算失败的裸流）
    // 时禁用拖动并给出说明，而不是留一根拖了没反应的滑杆。
    UpdateSeekAvailability(ok ? player_->GetDuration() : 0);
    if (continue_play) {
        if (!ok) {
            emit StatusMessage(tr("打开失败: %1").arg(player_->GetLastError()), 0);
            return;
        }
        player_->Play();
    }
}

void PlayerPanel::ResetVideoUI() {
    // 图片序列模式下画面归 ImageSequencePlayer 管：加载序列前那次 StopPlayback 会
    // 把 ResetVideoUI 排进事件队列，延迟执行时首帧已经画上了 —— 这里清屏会把刚显示的
    // 画面直接抹掉（表现为"打开图片序列后画面一片黑"）。
    if (image_seq_ && image_seq_->IsShowing()) {
        return;
    }
    video_widget_->Clear();
    // 清除旧的运动矢量数据, 避免新文件打开前显示残留箭头
    video_widget_->SetMotionVectors(videoeye::model::MacroblockFrameAnalysis{});
    control_bar_->seekSlider()->setValue(0);
    control_bar_->seekSlider()->setRange(0, 0);
    control_bar_->timeLabel()->setText(tr("00:00:00 / 00:00:00"));
    // 换源/停止: 时码回到未知态（帧率与起始时码都要等新文件打开后重新解析）
    timecode_fps_ = 0.0;
    timecode_fps_resolved_ = false;
    timecode_start_valid_ = false;
    timecode_start_ = model::Timecode{};
    if (control_bar_)
        control_bar_->timecodeLabel()->setText(tr("时码 --:--:--:--"));
}

void PlayerPanel::OnStop() {
    // 清理状态（不立即清理视频UI，让 OnStateChanged 统一处理）
    open_then_play_ = false; // 停止即作废"打开后续播"意图
    keep_finished_image_ = false;
    audio_vis_->Reset();
    audio_vis_->SetAlbumCover(QImage()); // 停止即清空封面
    audio_only_mode_ = false;
    raw_seq_->Reset();
    raw_seq_->UpdateRawNavigationState();
    // 停止 = 屏幕回到占位画面：翻页目标已经不在画面上了，按钮跟着收起来。
    ClearImageFolderNav();
    // 图片序列也一并退出：它的"播放"不属于播放器状态机，不主动停就会一直往下翻。
    if (image_seq_)
        image_seq_->Reset();

    // 停止播放器，会触发 OnStateChanged(Stopped) 来清理视频UI
    if (player_) {
        player_->Stop();
    }
}

void PlayerPanel::StopPlayback() {
    OnStop();
}

void PlayerPanel::ExportCurrentFrame() {
    if (video_widget_ == nullptr) {
        return;
    }
    // 直接存"画面上这一帧"的原始 QImage（不是按控件缩放后的结果），
    // 视频 / 动图 / 静图 / Raw 像素序列都走同一条显示链路，所以都能导出。
    const QImage frame = video_widget_->currentFrame();
    if (frame.isNull()) {
        emit StatusMessage(tr("当前没有可导出的画面"), 3000);
        return;
    }

    const QFileInfo source_info(current_source_);
    const QString base_name =
        source_info.completeBaseName().isEmpty() ? QStringLiteral("frame") : source_info.completeBaseName();
    const int position_ms = player_ ? std::max(0, player_->GetCurrentPosition()) : 0;
    const QString default_name = QStringLiteral("%1_%2ms_%3.png")
                                     .arg(base_name)
                                     .arg(position_ms)
                                     .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")));
    const QString default_path =
        source_info.absolutePath().isEmpty() ? default_name : QDir(source_info.absolutePath()).filePath(default_name);

    const QString selected_filter = tr("PNG 图片 (*.png);;JPEG 图片 (*.jpg *.jpeg);;BMP 图片 (*.bmp)");
    QString path = QFileDialog::getSaveFileName(this, tr("导出当前帧"), default_path, selected_filter);
    if (path.isEmpty()) {
        return;
    }

    const QString suffix = QFileInfo(path).suffix().toLower();
    QString format = QStringLiteral("PNG");
    if (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg")) {
        format = QStringLiteral("JPEG");
    } else if (suffix == QStringLiteral("bmp")) {
        format = QStringLiteral("BMP");
    } else if (suffix != QStringLiteral("png")) {
        // 用户自己删掉了扩展名：按默认 PNG 补齐，避免存出一个没有后缀的文件。
        path += QStringLiteral(".png");
    }
    const bool ok = frame.save(path, format.toUtf8().constData(), format == QStringLiteral("JPEG") ? 95 : -1);
    if (ok) {
        emit StatusMessage(tr("已导出当前帧: %1").arg(path), 5000);
    } else {
        emit StatusMessage(tr("导出当前帧失败: %1").arg(path), 5000);
    }
}

void PlayerPanel::OnSeek(int value) {
    if (raw_seq_->IsShowingRawImage()) {
        raw_seq_->StopRawPlayback(); // 键盘/程序化定位同样打断连续播放
        raw_seq_->ShowRawFrame(value);
        return;
    }
    if (image_seq_ && image_seq_->IsShowing()) {
        // 序列模式下进度条就是帧号：定位即暂停并显示那一帧（与 Raw 序列同语义）。
        if (image_seq_->IsPlaying())
            image_seq_->Stop();
        image_seq_->ShowFrame(value);
        return;
    }
    if (!player_)
        return;
    // 去重: 释放进度条时 sliderReleased 与尾随的 valueChanged 会用相同目标值
    // 在短时间内各调一次 OnSeek, 这里跳过重复的那次, 避免双 seek。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (value == last_seek_value_ && now - last_seek_time_ < 100)
        return;
    last_seek_value_ = value;
    last_seek_time_ = now;
    // 跳转后画面会换帧，但运动矢量只在播放期由解码线程回吐；不清掉旧数据的话，
    // 暂停状态下会把上一位置的箭头继续画在新画面上。
    if (video_widget_)
        video_widget_->SetMotionVectors(videoeye::model::MacroblockFrameAnalysis{});
    // 按当前选择的定位方式 (关键帧 / 精确帧) 执行 seek
    player_->Seek(value, player_->GetSeekMode());
}

void PlayerPanel::OnSeekRelative(int delta_ms) {
    QSlider* slider = control_bar_ ? control_bar_->seekSlider() : nullptr;
    if (slider == nullptr || slider->maximum() <= slider->minimum())
        return;
    // 走 slider::setValue 而不是直接 player_->Seek：Raw 序列模式下进度条
    // 是唯一的"帧位置"来源，setValue 会按当前模式分派（ShowRawFrame / OnSeek）。
    slider->setValue(std::clamp(slider->value() + delta_ms, slider->minimum(), slider->maximum()));
}

void PlayerPanel::OnStepFrame(int direction) {
    if (direction == 0)
        return;
    if (raw_seq_->IsShowingRawImage()) {
        if (direction < 0)
            raw_seq_->OnPrevRawFrame();
        else
            raw_seq_->OnNextRawFrame();
        return;
    }
    if (image_seq_ && image_seq_->IsShowing()) {
        if (image_seq_->IsPlaying())
            image_seq_->Stop();
        image_seq_->ShowFrame(image_seq_->CurrentIndex() + direction);
        return;
    }
    // 静图没有"下一帧"：Shift+←/→ 在这里翻到同目录的上一张/下一张。
    // 动图例外 —— GIF/APNG 有真实时间轴，逐帧交给播放器按帧时间戳定位。
    if (image_input_ && !is_animated_image_) {
        StepImageFile(direction);
        return;
    }
    if (player_ == nullptr)
        return;
    if (audio_only_mode_) {
        // 纯音频没有"画面帧"可步进：保持按一帧时长快退/快进（与原行为一致）。
        // 帧率未知时用 25fps（与字幕 MicroDVD 缺省帧率一致），至少 1ms。
        double fps = timecode_fps_;
        if (fps <= 0.0)
            fps = 25.0;
        const int step_ms = std::max(1, static_cast<int>(std::lround(1000.0 / fps)));
        const int duration = player_->GetDuration();
        const int target = std::clamp(player_->GetCurrentPosition() + direction * step_ms, 0, std::max(0, duration));
        player_->Seek(target, model::SeekMode::ExactFrame);
        return;
    }
    // 视频/动图：交给播放会话做精确到帧的步进（按已显示帧的时间戳定位，
    // 不再用"当前位置 + 一帧时长"估算 —— 那会在两帧之间累积误差、重复或跳帧）。
    player_->StepFrame(direction);
}

void PlayerPanel::OnVolumeDelta(int delta_percent) {
    QSlider* slider = control_bar_ ? control_bar_->volumeSlider() : nullptr;
    if (slider == nullptr)
        return;
    // 直接改滑块：ControlBarWidget::OnVolumeChanged 会同步 player_->SetVolume
    // 与静音图标，和用户拖音量条走同一条路径，不会出现两套音量状态。
    slider->setValue(std::clamp(slider->value() + delta_percent, slider->minimum(), slider->maximum()));
}

// ============================================================================
// 图片翻页（同目录同族图片）
// ============================================================================
void PlayerPanel::RefreshImageFolderNav() {
    image_folder_index_ = -1;
    if (!image_input_ || current_source_.isEmpty()) {
        ClearImageFolderNav();
        return;
    }

    const QString dir = QFileInfo(current_source_).absolutePath();
    // 同目录翻页：目录没变就复用上次的扫描结果，只在缓存里定位当前文件。
    // 抽帧目录动辄几千上万张，每次翻页都重扫 + 排序会把"下一张"按出几百毫秒的迟滞。
    if (!image_folder_dir_.isEmpty() && dir == image_folder_dir_ && !image_folder_files_.isEmpty()) {
        const QString name = QFileInfo(current_source_).fileName();
        for (int i = 0; i < image_folder_files_.size(); ++i) {
            if (QFileInfo(image_folder_files_.at(i)).fileName().compare(name, Qt::CaseInsensitive) == 0) {
                image_folder_index_ = i;
                RefreshNavButtons();
                return;
            }
        }
        // 缓存里没有（文件被改名/删除）：落到下面重新扫一次。
    }

    const io::ImageFolderListing listing = io::ScanImageFolder(current_source_.toStdString());
    if (!listing.contains_current || listing.files.empty()) {
        // 当前文件不是可识别的图片（或目录读不了）：翻页按钮必须隐藏。
        ClearImageFolderNav();
        return;
    }
    image_folder_files_.clear();
    image_folder_files_.reserve(static_cast<int>(listing.files.size()));
    for (const std::string& path : listing.files) {
        image_folder_files_.append(QString::fromStdString(path));
    }
    image_folder_dir_ = dir;
    image_folder_index_ = static_cast<int>(listing.index);
    // 落一条日志：翻页按钮没出现时，先要能看出"扫到了几张、当前算第几张"，
    // 而不是猜到底是扫描失败还是按钮被判成不可用。
    LOG_INFO("图片翻页: " + std::to_string(image_folder_index_ + 1) + "/" + std::to_string(image_folder_files_.size()) +
             " -> " + current_source_.toStdString());
    RefreshNavButtons();
}

void PlayerPanel::ClearImageFolderNav() {
    image_folder_files_.clear();
    image_folder_index_ = -1;
    image_folder_dir_.clear();
    RefreshNavButtons();
}

void PlayerPanel::StepImageFile(int direction) {
    if (direction == 0 || image_folder_index_ < 0) {
        return;
    }
    const int target = image_folder_index_ + direction;
    if (target < 0 || target >= image_folder_files_.size()) {
        return;
    }
    emit ImageNavigateRequested(image_folder_files_.at(target));
}

void PlayerPanel::RefreshNavButtons() {
    QPushButton* prev = control_bar_ ? control_bar_->prevFrameButton() : nullptr;
    QPushButton* next = control_bar_ ? control_bar_->nextFrameButton() : nullptr;
    if (prev == nullptr || next == nullptr) {
        return;
    }
    // 导出当前帧：只要不是纯音频、且有媒体源就显示（真正能不能存由调用时判空）。
    if (QPushButton* export_frame = control_bar_->exportFrameButton()) {
        export_frame->setVisible(!audio_only_mode_ && !current_source_.isEmpty());
    }
    // Raw 序列自己维护这两个按钮（它的帧号边界与 total 一致，是另一套语义）：
    // 两种模式互斥（SetRawImageMode(true) 会清掉图片翻页），所以这里直接让位。
    if (raw_seq_->IsShowingRawImage()) {
        return;
    }
    // 图片序列同样自管（帧号边界是目录里的图片数）。
    if (image_seq_ && image_seq_->IsShowing()) {
        return;
    }
    const bool nav = image_folder_index_ >= 0 && !image_folder_files_.isEmpty();
    // 视频逐帧：真正的视频文件才有"时间轴上的一帧"，静图/图片翻页是另一套语义（见上）。
    const bool video_step = !nav && !audio_only_mode_ && !image_input_ && !current_source_.isEmpty();
    const bool show = nav || video_step;
    prev->setVisible(show);
    next->setVisible(show);
    if (nav) {
        prev->setEnabled(image_folder_index_ > 0);
        next->setEnabled(image_folder_index_ + 1 < image_folder_files_.size());
        // 位置写进 tooltip：控制栏宽度紧张，塞不下"3/12"这种常驻文本，
        // 但用户需要知道"还有几张、我在第几张"。
        const QString where = tr("（%1/%2）").arg(image_folder_index_ + 1).arg(image_folder_files_.size());
        prev->setToolTip(tr("上一张") + where);
        next->setToolTip(tr("下一张") + where);
    } else if (video_step) {
        prev->setEnabled(true);
        next->setEnabled(true);
        prev->setToolTip(tr("上一帧 (Shift+←)"));
        next->setToolTip(tr("下一帧 (Shift+→)"));
    }
}

// 音量 / 静音 handler 已迁移至 ControlBarWidget::OnVolumeChanged / OnMuteClicked，
// 此处不再保留（PlayerPanel 只通过控制栏访问器回写状态，不直接操作音量控件）。

// ============================================================================
// MediaPlayer 信号
// ============================================================================

void PlayerPanel::OnStateChanged(model::PlayerState state) {
    QString state_text;
    switch (state) {
    case model::PlayerState::Idle:
        state_text = tr("空闲");
        break;
    case model::PlayerState::Loading:
        state_text = tr("加载中");
        break;
    case model::PlayerState::Playing:
        keep_finished_image_ = false;
        state_text = tr("播放中");
        break;
    case model::PlayerState::Paused:
        state_text = tr("已暂停");
        break;
    case model::PlayerState::Stopped:
        if (keep_finished_image_) {
            // 图片收尾不叫"预览完成"：静图没有"播放"这回事（就是"已显示"），
            // 动图是"播完了"。两者都保留最后画面、不清屏。
            state_text = is_animated_image_ ? tr("动图已播放") : tr("图像已显示");
        } else {
            state_text = tr("已停止");
            QMetaObject::invokeMethod(this, [this]() { ResetVideoUI(); }, Qt::QueuedConnection);
        }
        break;
    case model::PlayerState::Error:
        state_text = tr("错误");
        break;
    }

    emit StatusMessage(state_text, 0);

    // 更新播放/暂停按钮的图标
    if (state == model::PlayerState::Playing) {
        control_bar_->playPauseButton()->setIcon(style()->standardIcon(QStyle::SP_MediaPause));
    } else {
        control_bar_->playPauseButton()->setIcon(style()->standardIcon(QStyle::SP_MediaPlay));
    }

    // 更新视频区叠加层 (状态/分辨率/编码/FPS 统一在 UpdateOverlay 下发)
    last_known_state_ = state;
    last_status_text_ = state_text;
    UpdateOverlay();

    // 停止/空闲时状态栏不再有实时统计意义
    if (state != model::PlayerState::Playing) {
        emit StreamStatsDisplayReady(QString());
    }
}

void PlayerPanel::OnFrameReady(const QImage& frame) {
    // 播放区已收起: 不做 CPU 回退绘制。解码线程侧已通过
    // MediaPlayer::SetRenderingSuppressed 停止发帧, 此处为显式兜底。
    if (!IsPlayerAreaVisible()) {
        return;
    }

    const bool stopped = image_input_ ? last_known_state_ == model::PlayerState::Stopped
                                      : player_ && player_->GetState() == model::PlayerState::Stopped;
    if (stopped) {
        return;
    }

    // 在纯音频模式下，将封面存储为专辑封面而不是直接显示
    if (audio_only_mode_) {
        audio_vis_->SetAlbumCover(frame);
        return;
    }

    QImage displayed = frame;
    if (!exif_transform_.isIdentity()) {
        displayed = frame.transformed(exif_transform_, Qt::SmoothTransformation);
    }
    video_widget_->SetFrame(displayed);
    // 图片输入缓存最后一帧：静图重播直接复用（image2 的 seek 回 0 后读不出包，
    // 重新 OpenAsync 又要整轮探测），动图则在 EOF 后作为"停在最后一帧"的兜底。
    // 只对图片存 —— 视频每帧留一张 4K QImage 会白吃几十 MB，且没有任何用处。
    if (image_input_)
        last_displayed_frame_ = displayed;

    // 顺带刷新叠加层的分辨率/编码 (首帧或分辨率变化时才真正下发)
    RefreshOverlayMediaInfo(&displayed);
}

void PlayerPanel::OnPositionChanged(int position_ms, int duration_ms) {
    // 如果播放器已停止，忽略位置更新
    if (player_ && player_->GetState() == model::PlayerState::Stopped) {
        return;
    }

    UpdateSeekAvailability(duration_ms);
    {
        QSignalBlocker blocker(control_bar_->seekSlider());
        control_bar_->seekSlider()->setValue(position_ms);
    }

    // 总时长未知时明确显示"未知"，不用 00:00:00 冒充（会让人以为文件是空的）。
    const QString total = duration_ms > 0 ? theme::font::formatTime(duration_ms) : tr("--:--:--");
    control_bar_->timeLabel()->setText(QString("%1 / %2").arg(theme::font::formatTime(position_ms), total));

    UpdateTimecodeLabel(position_ms);
}

void PlayerPanel::UpdateSeekAvailability(int duration_ms) {
    if (!control_bar_)
        return;
    const int duration = std::max(0, duration_ms);
    const bool seekable = duration > 0;
    {
        QSignalBlocker blocker(control_bar_->seekSlider());
        control_bar_->seekSlider()->setRange(0, duration);
    }
    control_bar_->seekSlider()->setEnabled(seekable);
    control_bar_->seekSlider()->setToolTip(seekable ? QString() : tr("当前媒体没有可用的时长信息，无法拖动定位"));
}

void PlayerPanel::SetStartTimecode(const QString& timecode, double fps) {
    timecode_start_ = model::TimecodeFromString(timecode.toStdString(), fps);
    timecode_start_valid_ = timecode_start_.valid;
    if (fps > 0.0)
        timecode_fps_ = fps;
    timecode_fps_resolved_ = false; // 帧率可能被覆盖, 下次刷新时重新解析
}

void PlayerPanel::RefreshTimecodeFps() {
    if (timecode_fps_ > 0.0 || player_ == nullptr)
        return;
    // StreamInfo 在 Open 阶段填充, 取到之前每次回调都重试一次
    const std::string& fps_text = player_->GetStreamInfo().video.frame_rate;
    double parsed = 0.0;
    if (PlayerPanel::ParseFrameRateText(fps_text, parsed) && parsed > 0.0) {
        timecode_fps_ = parsed;
        timecode_fps_resolved_ = true;
    }
}

bool PlayerPanel::ParseFrameRateText(const std::string& text, double& fps_out) {
    // StreamInfo 里是 "25.000 fps" / "29.970 (30000/1001) fps" 之类的人类可读串,
    // 这里只取第一个可解析的浮点数。
    std::string digits;
    bool seen_digit = false;
    for (char c : text) {
        if ((c >= '0' && c <= '9') || c == '.') {
            digits.push_back(c);
            if (c >= '0' && c <= '9')
                seen_digit = true;
        } else if (seen_digit) {
            break;
        }
    }
    if (!seen_digit)
        return false;
    try {
        fps_out = std::stod(digits);
    } catch (const std::exception&) {
        return false;
    }
    return fps_out > 0.0;
}

void PlayerPanel::UpdateTimecodeLabel(int position_ms) {
    if (control_bar_ == nullptr || control_bar_->timecodeLabel() == nullptr)
        return;
    RefreshTimecodeFps();

    if (timecode_fps_ <= 0.0) {
        control_bar_->timecodeLabel()->setText(tr("时码 --:--:--:--"));
        return;
    }

    const bool drop_frame = model::IsDropFrameRate(timecode_fps_);
    int64_t start_frames = 0;
    if (timecode_start_valid_) {
        start_frames = timecode_start_.ToFrameCount(timecode_fps_);
        if (start_frames < 0)
            start_frames = 0;
    } else {
        // 素材没写起始时码: 按 00:00:00:00 起算, drop frame 标记跟着帧率走
    }
    const double position_seconds = static_cast<double>(position_ms) / 1000.0;
    const int64_t elapsed_frames = static_cast<int64_t>(std::llround(position_seconds * timecode_fps_));

    const model::Timecode tc = model::TimecodeFromFrameCount(start_frames + elapsed_frames, timecode_fps_, drop_frame);
    control_bar_->timecodeLabel()->setText(tr("时码 %1").arg(QString::fromStdString(tc.ToString())));
}

void PlayerPanel::OnError(const QString& message) {
    QMessageBox::critical(this, tr("错误"), message);
    emit ErrorMessage(tr("错误: %1").arg(message));
}

void PlayerPanel::OnOpenFailed(const QString& message) {
    // 打开失败不弹模态框: 文件仍会被加载到分析模块 (媒体信息/文件结构/诊断扫描),
    // 错误原因经状态栏展示, 用户可在对应分析页查看详情。
    emit StatusMessage(tr("无法播放: %1").arg(message), 0);
    emit ErrorMessage(tr("无法播放: %1").arg(message));
}

void PlayerPanel::OnPlaybackFinished() {
    if (image_input_) {
        keep_finished_image_ =
            last_known_state_ == model::PlayerState::Playing || last_known_state_ == model::PlayerState::Paused;
        return;
    }
    OnStop();
    emit StatusMessage(tr("播放完成"), 0);
}

void PlayerPanel::OnStreamStatsUpdate(const model::StreamStats& stats) {
    // StreamAnalyzer 起步阶段统计窗口未满, current_fps 会先报若干个 0。
    // 此时不下发, 避免状态栏与叠加层闪现 "FPS 0.0 / 码率 0"。
    if (stats.current_fps <= 0.0)
        return;

    // 叠加层 FPS
    last_overlay_fps_ = QStringLiteral("%1 fps").arg(stats.current_fps, 0, 'f', 1);
    UpdateOverlay();

    // 状态栏常驻显示: 实时 FPS / 当前与峰值码率 / 关键帧计数。
    // 走 StreamStatsDisplayReady 而非 StatusMessage, 避免每 10 帧冲掉临时提示。
    emit StreamStatsDisplayReady(tr("FPS %1 | 码率 %2 kbps (峰值 %3) | 关键帧 %4")
                                     .arg(stats.current_fps, 0, 'f', 1)
                                     .arg(stats.current_bitrate_bps / 1000)
                                     .arg(stats.peak_bitrate_bps / 1000)
                                     .arg(stats.key_frame_count));
}

void PlayerPanel::OnMediaModeChanged(bool has_video) {
    audio_only_mode_ = !has_video;
    // 清空音频可视化运行态（含电平/频谱历史），但不动专辑封面。
    audio_vis_->Reset();
    if (audio_only_mode_) {
        // 保留已有的专辑封面，不清除（后续 OnFrameReady 会刷新）
        video_widget_->Clear();
    } else {
        audio_vis_->SetAlbumCover(QImage());
    }

    // 有/无视频轨决定"上一帧/下一帧"与"导出当前帧"是否成立，跟音视频模式一起刷新。
    RefreshNavButtons();
    UpdateOverlay();
}

// ============================================================================
// 音频可视化 (纯音频模式下在视频区绘制)
// ============================================================================

void PlayerPanel::OnAudioLevelReady(double level, double timestamp_seconds) {
    if (!audio_only_mode_) {
        return;
    }
    audio_vis_->OnAudioLevelReady(level, timestamp_seconds);
}

void PlayerPanel::OnAudioVisualizationForDisplay(const model::AudioVisualizationFrame& frame) {
    if (!audio_only_mode_)
        return;
    audio_vis_->OnAudioVisualizationForDisplay(frame);
}

// ============================================================================
// Raw 图像序列
// ============================================================================

bool PlayerPanel::LoadRawImageFile(const QString& filename) {
    return raw_seq_->LoadRawImageFile(filename);
}

bool PlayerPanel::LoadImageSequence(const QString& folder, int fps) {
    if (!image_seq_) {
        return false;
    }
    // 序列预览与 Raw 序列互斥：Raw 的"上一帧/下一帧"是同一文件的像素帧号。
    raw_seq_->SetRawImageMode(false);
    ClearImageFolderNav();
    // 状态文本先写：Load 内部显示首帧时会用到叠加层的状态。
    last_status_text_ = tr("图片序列");
    if (!image_seq_->Load(folder, fps)) {
        UpdateOverlay();
        return false;
    }
    last_known_state_ = model::PlayerState::Stopped;
    UpdateOverlay();
    return true;
}

bool PlayerPanel::IsShowingImageSequence() const {
    return image_seq_ != nullptr && image_seq_->IsShowing();
}

void PlayerPanel::SetRawImageMode(bool on) {
    raw_seq_->SetRawImageMode(on);
    if (on) {
        // Raw 序列与图片翻页互斥：Raw 的"上一帧/下一帧"是帧号，不是文件。
        ClearImageFolderNav();
    }
}

bool PlayerPanel::IsShowingRawImage() const {
    return raw_seq_->IsShowingRawImage();
}

// ============================================================================
// 运动矢量叠加
// ============================================================================

void PlayerPanel::OnMvOverlayToggled(bool enabled) {
    mv_overlay_enabled_ = enabled;

    if (enabled) {
        video_widget_->SetMvOverlayMode(ui::MvOverlayMode::Arrows);
        emit StatusMessage(tr("运动矢量叠加已开启"), 3000);
    } else {
        video_widget_->SetMvOverlayMode(ui::MvOverlayMode::Off);
        emit StatusMessage(tr("运动矢量叠加已关闭"), 3000);
    }
    // 叠加层不自己开关宏块分析：把意图冒泡给协调层，由它把"用户主动启用的分析"与
    // "叠加需要分析"取或后统一下发（并同步宏块页的开关）。
    emit MvOverlayToggled(enabled);
}

void PlayerPanel::OnMacroblockInfoForOverlay(const videoeye::model::MacroblockFrameAnalysis& analysis) {
    if (!mv_overlay_enabled_)
        return;
    video_widget_->SetMotionVectors(analysis);
}

void PlayerPanel::SetMvOverlayEnabled(bool enabled) {
    if (control_bar_ && control_bar_->mvOverlayButton()) {
        control_bar_->mvOverlayButton()->setChecked(enabled);
    }
}

} // namespace ui
} // namespace videoeye
