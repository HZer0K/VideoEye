#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QLabel>
#include <QPushButton>
#include <QSlider>
#include <QSplitter>
#include <QString>
#include <QStringList>
#include <QTransform>
#include <QVector>
#include <QWidget>
#include <deque>
#include <memory>

#include "core/player/MediaPlayerFwd.h"
// StreamAnalyzer.h 会把 FFmpeg 的 avcodec/avformat 头文件一起拖进来,
// 而这个头只需要 StreamStats 这一个值类型 —— 直接用 domain 头就够了。
#include "core/domain/model/StreamStats.h"
// 槽位签名里用到的 domain 值类型：以前靠 MediaPlayer.h 传递，现在显式列出。
#include "core/domain/model/AudioVisualizationFrame.h"
#include "core/domain/model/FrameData.h"
#include "core/domain/model/MacroblockInfo.h"
#include "core/domain/model/TimecodeInfo.h"
#include "ui/main_window/VideoWidget.h"

namespace videoeye {
namespace ui {

class ControlBarWidget;    // 前向声明：控制栏独立组件 (见 ui/player/ControlBarWidget.{h,cpp})
class AudioVizRenderer;    // 前向声明：音频可视化渲染器 (见 ui/player/AudioVizRenderer.{h,cpp})
class RawImageSequence;    // 前向声明：Raw 图像序列 (见 ui/player/RawImageSequence.{h,cpp})
class ImageSequencePlayer; // 前向声明：图片序列预览 (见 ui/player/ImageSequencePlayer.{h,cpp})

// 播放区模块 (视频显示 + 控制栏 + 音频可视化 + Raw 序列)。
//
// VideoEye 的核心定位是视频文件分析, 播放只是辅助定位手段, 因此播放相关的一切
// 从 MainWindow 中剥离到此处, MainWindow 只保留菜单/侧边栏/分析栈/导出。
//
// 职责边界:
//   - 拥有: 视频 widget、控制栏
//   - 不拥有: MediaPlayer (分析侧共用, 生命周期归 MainWindow), 只持裸指针
//   - 与 MainWindow 通信一律走信号 (状态栏/错误提示), 不反向持有主窗口指针
//
// 布局预设（默认 / 分析 / 并排）：一次性的分割比例命令，与"收起播放区"（显隐开关）
// 正交。默认 = 上下分割、播放区 58%；分析 = 上下分割、播放区 30%（且不低于播放区
// 最小高度），让 1366x768 这类小屏默认给分析区让路；并排 = 左右分割、预览在右，
// 宽屏下把纵向空间全让给分析内容。预设持久化在 QSettings。
class PlayerPanel : public QWidget {
    Q_OBJECT

public:
    // 播放区布局预设（⚠️ 与 ui/main_window/window_layout.h 的 WindowLayoutPreset
    // 一一对应，MainWindow 在两处之间手工映射，增删值要一起改）
    enum class LayoutPreset {
        Monitor,    // 默认：上下分割，播放区占大头
        Analysis,   // 分析：上下分割，分析区占大头
        SideBySide, // 并排：左右分割，预览在右、分析在左
    };
    Q_ENUM(LayoutPreset)

    explicit PlayerPanel(QWidget* parent = nullptr);
    ~PlayerPanel() override;

    // 依赖注入: MediaPlayer 由 MainWindow 拥有, 此处仅取裸指针
    void SetMediaPlayer(player::MediaPlayer* player);

    // 播放区所在的分割器: 收起/展开时保存与还原上下比例
    void SetSplitter(QSplitter* splitter) {
        splitter_ = splitter;
    }

    // 应用布局预设（切分割比例与朝向；收起态下只记住预设，展开时按新预设分配）。
    // persist=false 用于「换页时自动分配空间」这类自动行为：它不该覆盖用户存在
    // QSettings 里的显式选择（用户下次启动仍应回到自己选的布局）。
    void ApplyLayoutPreset(LayoutPreset preset, bool persist = true);
    LayoutPreset layoutPreset() const {
        return layout_preset_;
    }
    // 从 QSettings 恢复预设；没有存过时用 default_preset（小屏由调用方传 Analysis）
    void RestoreLayoutPreset(LayoutPreset default_preset);

    // 播放区显隐 (VideoEye 以分析为主, 可收起给分析区让出空间)
    bool IsPlayerAreaVisible() const;
    void SetPlayerAreaVisible(bool visible, bool persist = true);
    void RestoreVisibility();

    // 供 MainWindow::UpdateMinimumWindowSize 计算窗口最小高度
    int MinimumHeightHint() const;

    // === 供 MainWindow 调用的业务接口 ===
    void StopPlayback(); // 清理 UI 状态 + player_->Stop()
    void ResetVideoUI();
    // 按总时长设置进度条范围与可拖动状态：duration<=0（未知）时禁用并给出提示。
    void UpdateSeekAvailability(int duration_ms);
    bool LoadRawImageFile(const QString& filename);
    void SetRawImageMode(bool on);  // 打开 raw/pcm/媒体时同步模式
    bool IsShowingRawImage() const; // 委托 RawImageSequence
    // === 图片序列预览 ===
    // 把 folder 下的图片按自然序当成一组帧（fps 默认 25）。返回 false 表示没加载
    // （目录空 / 只有 1 张 / Qt 解不了这个格式），原因已经用 StatusMessage 报出。
    //
    // ⚠️ 这条路径**没有**可分析的媒体：调用方必须先清空分析面板/首页的"当前文件"
    //    （与裸图像预览同约定，见 OpenSessionController::OpenImageSequence）。
    bool LoadImageSequence(const QString& folder, int fps = 25);
    bool IsShowingImageSequence() const;
    void SetMvOverlayEnabled(bool enabled); // 宏块分析关闭时联动取消勾选
    // 当前媒体源: 停止后再次点播放需要重新 Open, 由 MainWindow 在 OpenMedia 时同步。
    // 同时负责换源时清掉上一份文件的叠加层缓存与状态栏统计。
    void SetCurrentSource(const QString& source);

    // 注入素材自带的起始时码（tmcd 轨首帧时码或 metadata timecode tag）。
    // 传空串表示回到"从 00:00:00:00 起算"的相对时码。
    void SetStartTimecode(const QString& timecode, double fps = 0.0);

signals:
    void StatusMessage(const QString& text, int timeout);
    void ErrorMessage(const QString& text);
    void VisibilityChanged(bool visible);
    // 布局预设变化（菜单勾选同步用）
    void LayoutPresetChanged(LayoutPreset preset);
    void RawImageInfoReady(const QString& info); // 写入媒体信息文本框
    // 运动矢量叠加开关变化。叠加层本身不直接开启/关闭宏块分析 —— 由协调层
    // (MainWindow) 把"用户主动启用的分析"与"叠加需要分析"两者取或后统一下发，
    // 于是关闭叠加能恢复到用户原先的分析状态（见 MainWindow::ApplyMacroblockAnalysisState）。
    void MvOverlayToggled(bool enabled);
    // 实时码流统计文本 (FPS/码率/关键帧), 供 MainWindow 显示在状态栏常驻区。
    // 不用 StatusMessage 是因为后者走 showMessage 会被临时提示冲掉, 而统计需要常驻。
    // 传空串表示清空 (停止/换源)。
    void StreamStatsDisplayReady(const QString& text);
    // 图片翻页：请求打开同目录的上一张/下一张（空路径不会发出）。
    //
    // 播放模块**不自己换源**：换一张图要连带把分析面板、首页摘要、FFmpeg 页的
    // 「当前文件」一起换掉，那条链只有 OpenSessionController 有。这里只把"用户想看
    // 哪一张"翻译成路径，真打开走主窗口的统一入口。
    void ImageNavigateRequested(const QString& path);

public slots:
    void OnMacroblockInfoForOverlay(const model::MacroblockFrameAnalysis& analysis);
    void OnStreamStatsUpdate(const model::StreamStats& stats);
    // 把当前画面存成图片。控制栏按钮与 文件 → 导出 → 导出当前帧 共用这一个入口。
    void ExportCurrentFrame();

private slots:
    // 播放控制
    void OnPlayPause();
    void OnStop();
    void OnSeek(int value);
    // 画面获得焦点时的快捷键（见 VideoWidget::keyPressEvent）
    void OnSeekRelative(int delta_ms);
    void OnStepFrame(int direction);
    void OnVolumeDelta(int delta_percent);

    // MediaPlayer 信号
    void OnStateChanged(model::PlayerState state);
    void OnFrameReady(const QImage& frame);
    void OnPositionChanged(int position_ms, int duration_ms);
    void OnMediaModeChanged(bool has_video);
    void OnError(const QString& message);
    // 打开阶段失败: 不弹模态框, 只在状态栏提示 (文件仍会进入分析模块展示错误原因)
    void OnOpenFailed(const QString& message);
    // 事务式异步打开完成: 若本次打开由"点播放"触发, 成功则自动续播。
    void OnPlayerOpenFinished(bool ok);
    void OnPlaybackFinished();
    void OnAudioLevelReady(double level, double timestamp_seconds);
    void OnAudioVisualizationForDisplay(const model::AudioVisualizationFrame& frame);

    // 运动矢量叠加
    void OnMvOverlayToggled(bool enabled);

private:
    void SetupUI();
    void SetupConnections();
    // 按当前 layout_preset_ 分配 content_splitter_ 的比例与朝向（含最小尺寸钳制）
    void ApplyPresetSizes();
    // 并排模式下把预览摆到右侧、上下模式下摆回顶部。
    // QSplitter::insertWidget / addWidget 对已在分割器里的控件是"移动"，不会重复加入。
    void MovePlayerToEdge(bool right_side);
    // 分割器里"不是播放区"的那一半（分析内容区）。并排模式下它在索引 0，
    // 所以不能再像以前那样写死 widget(1)。
    QWidget* ContentWidget() const;

    // 集中构造并下发叠加层信息 (状态/分辨率/编码/FPS), 避免多处各拼一份导致字段漏传。
    void UpdateOverlay();
    // 刷新分辨率与编码: 编码从 StreamInfo 取一次即缓存, 分辨率随实际帧尺寸变化更新。
    void RefreshOverlayMediaInfo(const QImage* frame = nullptr);

    // === 时码显示（功能 9）===
    // 把当前播放位置换算成 SMPTE 时码显示在时间标签旁。起始时码默认 00:00:00:00，
    // 素材自带（tmcd 轨 / timecode tag）时由 SetStartTimecode 注入基准。
    void UpdateTimecodeLabel(int position_ms);
    // 帧率在 Open 之后才拿得到，这里惰性解析一次 StreamInfo 的 frame_rate 文本
    void RefreshTimecodeFps();
    static bool ParseFrameRateText(const std::string& text, double& fps_out);

    // === 图片翻页（同目录同族图片的上一张/下一张）===
    // 打开收尾时刷新：非图片输入 / 当前文件不在列表里时清空（翻页按钮随即隐藏）。
    void RefreshImageFolderNav();
    void ClearImageFolderNav();
    // 按偏移发布翻页请求（越界不动）。direction = -1 上一张, +1 下一张。
    void StepImageFile(int direction);
    // 上一帧/下一帧按钮的可见与可用状态：Raw 序列自己维护，其余模式由这里统一决定。
    void RefreshNavButtons();

    // === 非拥有依赖 ===
    player::MediaPlayer* player_ = nullptr;
    QSplitter* splitter_ = nullptr; // 非拥有: 由 MainWindow 创建的 content_splitter_

    // === UI ===
    VideoWidget* video_widget_ = nullptr;
    // 控制栏已抽为独立组件 ControlBarWidget (见 ui/player/ControlBarWidget.{h,cpp})。
    // PlayerPanel 仅通过它的访问器取子控件并连信号 / 回写状态, 自身仍是协调层。
    ControlBarWidget* control_bar_ = nullptr;
    double timecode_fps_ = 0.0;
    bool timecode_fps_resolved_ = false;
    bool timecode_start_valid_ = false;
    model::Timecode timecode_start_;

    // 进度条交互状态
    bool slider_dragging_ = false;
    qint64 last_drag_seek_ms_ = 0;
    int last_seek_value_ = -1;
    qint64 last_seek_time_ = 0;

    // 当前媒体源 (停止后再次点播放需重新 Open)
    QString current_source_;
    // 点播放触发的异步打开: 记住"打开成功后要续播", 由 OnPlayerOpenFinished 消费。
    bool open_then_play_ = false;

    // 模式标志
    bool audio_only_mode_ = false;
    bool image_input_ = false;
    // 动图（GIF/APNG）：有真实时间轴，可循环、重播需重新解码。
    // 静图只有一帧 —— 重播直接复用下面缓存的帧，不重新打开文件。
    bool is_animated_image_ = false;
    bool keep_finished_image_ = false;
    bool mv_overlay_enabled_ = false;
    // 最后显示出去的那一帧（仅图片输入时保存）。
    // 静图重播走它：实测 image2 的 seek 回 0 后读不出包，重新 OpenAsync 又要整轮探测，
    // 缓存这一帧是唯一既准确又便宜的"再显示一次"。
    QImage last_displayed_frame_;
    // 静图的 EXIF 显示方向（解码像素不旋转，只在交给 VideoWidget 前应用）。
    QTransform exif_transform_;

    // 当前图片所在目录里的同族图片（自然序，含当前文件）。
    // 只在"打开了单张图片"时非空；video/raw 模式下恒为空 —— 翻页按钮的可用性由它决定。
    QStringList image_folder_files_;
    int image_folder_index_ = -1;
    // 上次扫描的目录。翻页时目录没变就只在缓存里定位，不必重扫整个目录
    // （一个几万帧的抽帧目录，每次翻页都重扫并排序会明显迟滞）。
    QString image_folder_dir_;

    // 叠加层缓存
    QString last_overlay_fps_;
    QString last_overlay_resolution_;
    QString last_overlay_codec_;
    QString last_status_text_; // OnStateChanged 生成, UpdateOverlay 复用
    model::PlayerState last_known_state_ = model::PlayerState::Stopped;

    // 音频可视化：状态与渲染逻辑已抽到 AudioVizRenderer（委托 + 模式门控在此）。
    AudioVizRenderer* audio_vis_ = nullptr;
    // Raw 图像序列：加载与逐帧浏览逻辑已抽到 RawImageSequence（Panel 仅做委托 + overlay 收口）。
    RawImageSequence* raw_seq_ = nullptr;
    // 图片序列预览：一目录的成品图片按帧率播放（见 ui/player/ImageSequencePlayer）。
    ImageSequencePlayer* image_seq_ = nullptr;

    // 显隐状态
    QList<int> saved_splitter_sizes_;
    // 显式状态标志: 构造期 widget 的 isVisible() 恒为 false (父窗口尚未 show),
    // 直接用 isVisible() 会导致启动时恢复"收起"被误判为无变化而跳过渲染抑制。
    bool player_area_visible_ = true;

    // 布局预设
    LayoutPreset layout_preset_ = LayoutPreset::Monitor;
    // 收起期间换了预设: 展开时按新预设分配一次（saved sizes 是收起前的旧比例）
    bool pending_preset_apply_ = false;
};

} // namespace ui
} // namespace videoeye
