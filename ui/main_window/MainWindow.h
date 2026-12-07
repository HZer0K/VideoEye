#pragma once

#include <QMainWindow>
#include <QString>
#include <chrono>
#include <memory>

#include "core/player/MediaPlayerFwd.h"
#include "ui/main_window/macroblock_coordination.h"
#include "ui/main_window/menu_bar.h"
// RawOpenChoice（`.raw` 内容二义的选择结果）在 PromptForRawKind 的签名里。
#include "ui/main_window/open_session.h"
// 布局预设用 window_layout.h 的那一份（与 PlayerPanel::LayoutPreset 同义），
// 这样本头不必把整个播放面板拖进来 —— 两处枚举的映射只在 .cpp 里做一次。
#include "ui/main_window/window_layout.h"

class QCloseEvent;
class QDragEnterEvent;
class QDragMoveEvent;
class QDropEvent;
class QLabel;
class QListWidget;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QTimer;

namespace videoeye {
namespace ui {

// 这些组件在本头里只是裸指针成员，定义在 MainWindow.cpp 里补 ——
// 以前每个碰主窗口的 TU 都会顺带编进分析面板整棵页面头树、播放面板与
// FFmpeg 工作台，编译图白白变大。
class AnalysisPanel;
class ConversionPanel;
class ExportCoordinator;
class FfmpegPanel;
class MediaInfoCoordinator;
class OpenSessionController;
class ElidedLabel;
class OverviewPage;
class PlayerPanel;
class RepairPanel;
class ScanTaskBar;

// 主窗口: 菜单 / 侧边栏 / 分析内容栈。
//
// 播放相关的一切 (视频区、控制栏、音频可视化、Raw 序列)
// 已剥离到 ui::PlayerPanel —— VideoEye 的核心定位是视频文件分析, 播放只是辅助
// 定位手段。MainWindow 仍拥有 MediaPlayer (分析侧共用), 以裸指针注入 PlayerPanel。
// 导出体系 (三个导出入口 + 十条播放器导出信号接线 + 进度框) 剥离到 ui::ExportCoordinator,
// 本窗口只注入两个状态查询并把它的 StatusMessage 转发给状态栏。
class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow();

    bool OpenMedia(const QString& source, bool autoplay = true);

private slots:
    // 文件菜单
    void OnOpenFile();
    void OnOpenURL();
    // 打开图片序列（选目录 + 帧率）。序列只有预览，没有可分析的媒体 ——
    // 所以走 OpenSessionController::OpenImageSequence 而不是 OpenMedia。
    void OnOpenImageSequence();
    void OnExit();

    // 帮助菜单: 支持的格式与编解码器（现场枚举本进程链接的 FFmpeg 能力）
    void OnShowFormatSupport();

    // 播放区显隐 (实际逻辑在 PlayerPanel)
    void OnTogglePlayerArea(bool checked);

private:
    // 初始化UI
    void SetupUI();
    void SetupAppBar();          // 顶部应用栏
    void SetupSidebar();         // 左侧导航栏
    void PopulateSidebarItems(); // 依据 content_stack_ 实际页面生成导航项（须在页面注册完后调用）
    void SetupContentArea();     // 右侧主内容区 (播放模块 + 分析)
    void SetupMenuBar();
    void SetupStatusBar();
    void SetupConnections();
    void OnSidebarChanged(int index); // 侧边栏切换
    // 构造打开会话控制器（分派 / 换媒体复位 / 异步收尾）。须在 SetupUI 之后:
    // 它要接 player_panel_ / overview_page_ / analysis_panel_ 三个此刻才存在的对象。
    void SetupOpenSession();
    // 按 pageId 跳转到内容栈页（首页异常表点击跳「质量诊断」用）：切 stack 并同步侧栏选中
    void ShowPageById(const QString& page_id);
    // 拉取 AnalysisPanel 的诊断状态快照，刷新首页「分析状态」区
    void RefreshOverviewAnalysis();
    // 把扫描状态同步到顶部任务条（任意页面可见的进度 + 取消入口）
    void RefreshScanTaskBar();
    // 换页时按页面内容分配播放区/分析区空间（口径见 ui::PreferredLayoutForPage）。
    // 只在"自动布局就绪"之后生效：启动时用户存的预设优先。
    void ApplyLayoutForPage(const QString& page_id);
    // 应用栏里的布局段按钮（默认 / 分析 / 并排）与菜单勾选双向同步
    void SyncLayoutSegments(WindowLayoutPreset preset);
    void ApplyLayoutPresetFromUi(WindowLayoutPreset preset);
    // 把各分析页的异常数 / 级别 / 扫描态写进侧栏 item 的徽标角色，
    // 由 SidebarItemDelegate 画成右侧数字徽标与扫描圆点（见 DiagnosticsStateChanged）
    void UpdateNavigationBadges();
    // 宏块分析的实际采集状态 = "用户主动启用" 或 "MV 叠加需要"，两者由本窗口分别记录。
    // 打开叠加时强制开启（并同步宏块页勾选框），关闭叠加后恢复到用户原先的选择。
    void ApplyMacroblockAnalysisState();
    bool PromptForPcmSettings(QString& demuxer_name, int& sample_rate, int& channels);
    // `.raw` 内容二义：让用户选择原始像素序列还是裸 PCM 音频。
    bool PromptForRawKind(const QString& source, RawOpenChoice& choice);
    void UpdateMinimumWindowSize();

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    // 拖放打开：把本地媒体文件拖进窗口就播（等价于「文件 > 打开媒体文件」）。
    // 判定口径在 ui/main_window/drop_open.h（纯函数，可单测），本窗口只接事件。
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    // 关窗前先让 FFmpeg 工作台确认：有任务在跑时停干净再走。
    // 不接这一道，关窗就只剩执行器析构里的 kill() —— 得到一个缺索引的 mp4。
    void closeEvent(QCloseEvent* event) override; // 成员变量
    player::MediaPlayer* player_;                 // MainWindow 拥有, 以裸指针注入 player_panel_

    // UI组件 - 整体布局
    QWidget* app_bar_;              // 顶部应用栏
    QListWidget* sidebar_;          // 左侧导航栏
    QStackedWidget* content_stack_; // 内容区堆栈 (媒体信息 + 分析面板各页)
    QSplitter* main_splitter_;      // 水平分割器 (侧栏 | 主内容)
    QSplitter* content_splitter_;   // 垂直分割器 (播放模块 | 分析)

    // 播放模块 (视频区 + 控制栏 + 音频可视化; 可整体收起)
    PlayerPanel* player_panel_ = nullptr;

    // 首页（总览）: 文件摘要 + 分析状态 + 最重要异常 + 完整媒体信息
    OverviewPage* overview_page_ = nullptr;

    // 顶部显示当前媒体路径（ElidedLabel：长路径按实际宽度省略，不撑宽应用栏）
    ElidedLabel* current_media_label_ = nullptr;
    QLabel* stats_label_; // 状态栏右端常驻: 实时 FPS/码率/关键帧

    // 打开会话: 分派(裸图像/PCM/通用媒体) + 换媒体复位 + 异步收尾 + 下游登记。
    // 待收尾登记与"当前媒体源"都由它持有 —— 这两个状态只有打开链路在用,
    // 挂在主窗口上会让"谁在改 current_media_url_"变成一笔糊涂账。
    OpenSessionController* open_session_ = nullptr;

    // 分析面板
    ui::AnalysisPanel* analysis_panel_; // 分析面板

    // 宏块分析状态由本窗口协调（见 ApplyMacroblockAnalysisState）：
    // 用户主动开启的分析与 MV 叠加需求分开记录，实际采集状态取两者的或。
    // 协调规则封装在不依赖 Qt 的 MacroblockCoordination 里（可单测）。
    MacroblockCoordination macroblock_;

    // FFmpeg 命令工作台 (原生 ffmpeg 的图形入口; 不依赖当前是否打开了媒体)
    ui::FfmpegPanel* ffmpeg_panel_ = nullptr;

    // 视频修复页 (诊断 -> 计划 -> 执行 -> 验证 -> 报告; 同样不依赖已打开媒体)
    ui::RepairPanel* repair_panel_ = nullptr;

    // 格式转换页 (容器/编码/质量 → ffmpeg 命令; 不依赖已打开媒体)
    ui::ConversionPanel* conversion_panel_ = nullptr;

    // 导出协调器: 三个导出入口 + 十条播放器导出信号接线 (构造时自连), 菜单动作
    // 接收者就是它。对话框 parent 与状态查询在构造时注入; 查询 lambda 读本窗口
    // 状态, 协调器不反向持有 MainWindow 的具体成员。
    ExportCoordinator* export_coordinator_ = nullptr;

    // 菜单和工具栏。菜单由 ui::BuildMenuBar 建（结构/快捷键在 menu_bar.h 里），
    // 本窗口只留需要反向同步勾选状态的那几个动作。
    ui::MenuBarActions menu_actions_;
    // 首次 showEvent 时才应用布局预设（此前 splitter 还没有真实尺寸）
    bool layout_preset_applied_ = false;
    // 自动布局（换页按页面内容分配空间）是否已就绪。
    // 启动那一次切页要跳过它：用户在 QSettings 里存的布局必须能被恢复，
    // 不能被"第一页是总览 -> 切成默认"顶掉。
    bool layout_auto_ready_ = false;

    // 跨页面可见的扫描任务条（阶段 / 进度 / 取消）。扫描结束即隐藏。
    ScanTaskBar* scan_task_bar_ = nullptr;
    // 任务条用的最近一次进度快照：DiagnosticsStateChanged 只告诉"状态变了"，
    // 不含百分比，重开任务条时要拿这份补上，否则进度会从 0 重新爬。
    double scan_progress_percent_ = 0.0;
    QString scan_progress_stage_;

    // 应用栏的布局段按钮（默认 / 分析 / 并排）
    QPushButton* layout_monitor_button_ = nullptr;
    QPushButton* layout_analysis_button_ = nullptr;
    QPushButton* layout_sidebyside_button_ = nullptr;

    // UI 健康度探针 (主线程阻塞检测, 仅用于定位卡顿)
    QTimer* ui_health_timer_ = nullptr;
    std::chrono::steady_clock::time_point ui_health_last_{};

    // 媒体信息后台解析 (避免大文件解析卡住主线程) —— 委托给独立协调器,
    // MainWindow 只贴占位文本并在 InfoReady 信号里刷新文本框本身。
    // unique_ptr 让本头文件不必 include 协调器头；析构点紧随 ~MainWindow 体。
    std::unique_ptr<MediaInfoCoordinator> media_info_coordinator_;
};

} // namespace ui
} // namespace videoeye
