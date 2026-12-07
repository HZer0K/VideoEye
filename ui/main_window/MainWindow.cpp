#include "ui/main_window/MainWindow.h"
#include "infrastructure/logging/Logger.h"
#include "infrastructure/logging/ScopedTimer.h"
#include "ui/analysis_panel/AnalysisPanel.h"
#include "ui/conversion_panel/ConversionPanel.h"
#include "ui/dialogs/FormatSupportDialog.h"
#include "ui/ffmpeg_panel/FfmpegPanel.h"
#include "ui/main_window/ElidedLabel.h"
#include "ui/main_window/ExportCoordinator.h"
#include "ui/main_window/MediaInfoCoordinator.h"
#include "ui/main_window/OpenSessionController.h"
#include "ui/main_window/OverviewPage.h"
#include "ui/main_window/ScanTaskBar.h"
#include "ui/main_window/drop_open.h"
#include "ui/main_window/media_file_filter.h"
#include "ui/main_window/menu_bar.h"
#include "ui/main_window/navigation_model.h"
#include "ui/main_window/overview_analysis.h"
#include "ui/main_window/sidebar_navigation.h"
#include "ui/main_window/window_layout.h"
#include "ui/player/PlayerPanel.h"
#include "ui/repair_panel/RepairPanel.h"
#include "ui/theme/AppTheme.h"

#include "core/analysis/orchestration/FormatDetector.h"
#include "core/domain/model/ContainerStructureInfo.h"
#include "core/domain/model/EbmlInfo.h"
#include "core/player/AnalysisBus.h"
#include "core/player/ContainerBus.h"
#include "core/player/MediaPlayer.h"
#include "core/player/RawPcmFormats.h"
#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDebug>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QStatusBar>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTabBar>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QWindow>
#include <algorithm>

#include <QByteArray>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QtGlobal>
#include <cmath>
#ifdef Q_OS_WIN
// WM_ENTERSIZEMOVE/WM_EXITSIZEMOVE: 窗口拖动模态检测。
// 必须定义 NOMINMAX: windows.h 的 min/max 宏会破坏 std::max/std::min/std::clamp
// (此文件是 MainWindow.cpp 中首次引入 windows.h, 前无 NOMINMAX 定义)。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace videoeye {
namespace ui {

namespace {

// 「打开媒体文件」对话框的过滤器已抽到 ui/main_window/media_file_filter.h：
// 那段逻辑留在匿名命名空间里就没法被测到，而它出错的形态（漏一批能打开的扩展名）
// 只能靠用户投诉发现。

// 两套同义枚举之间的映射（window_layout.h 的 WindowLayoutPreset 与
// PlayerPanel::LayoutPreset）。集中在两个函数里，增删预设值时只会漏改这里一处，
// 而不是散落在每个调用点。
PlayerPanel::LayoutPreset ToPlayerPreset(ui::WindowLayoutPreset preset) {
    switch (preset) {
    case ui::WindowLayoutPreset::Analysis:
        return PlayerPanel::LayoutPreset::Analysis;
    case ui::WindowLayoutPreset::SideBySide:
        return PlayerPanel::LayoutPreset::SideBySide;
    case ui::WindowLayoutPreset::Monitor:
        break;
    }
    return PlayerPanel::LayoutPreset::Monitor;
}

ui::WindowLayoutPreset ToWindowPreset(PlayerPanel::LayoutPreset preset) {
    switch (preset) {
    case PlayerPanel::LayoutPreset::Analysis:
        return ui::WindowLayoutPreset::Analysis;
    case PlayerPanel::LayoutPreset::SideBySide:
        return ui::WindowLayoutPreset::SideBySide;
    case PlayerPanel::LayoutPreset::Monitor:
        break;
    }
    return ui::WindowLayoutPreset::Monitor;
}

} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent), player_(nullptr), app_bar_(nullptr), sidebar_(nullptr), content_stack_(nullptr),
      main_splitter_(nullptr), content_splitter_(nullptr), current_media_label_(nullptr), stats_label_(nullptr),
      open_session_(nullptr), analysis_panel_(nullptr),
      media_info_coordinator_(std::make_unique<MediaInfoCoordinator>()) {

    // 创建播放器实例 (MainWindow 拥有; 分析侧与播放模块共用)
    player_ = new player::MediaPlayer(this);

    // 导出协调器: 自连播放器导出信号。两个查询 lambda 保证协调器不持有本窗口的
    // 具体成员 (raw 查询里的 player_panel_ 在 SetupUI 中才创建, lambda 调用时已就绪)。
    export_coordinator_ = new ExportCoordinator(player_, this, this);
    export_coordinator_->SetSourceQueries(
        [this]() { return open_session_ ? open_session_->current_media_url() : QString(); },
        [this]() { return player_panel_ && player_panel_->IsShowingRawImage(); });

    // 应用深色主题
    theme::applyDarkTheme();

    // 拖放打开媒体文件。只在本窗口接：子控件都没登记 acceptDrops，
    // Qt 会沿父链把拖放事件递到最近一个声明接受的窗口（见 QWidgetWindow 的
    // findDnDTarget），所以拖到视频区/侧栏/内容区都落到本窗口。
    setAcceptDrops(true);

    SetupUI();
    SetupMenuBar();
    SetupStatusBar();
    SetupConnections();
    // 恢复上次播放区显隐状态 (须在 SetupUI 之后)
    player_panel_->RestoreVisibility();
    UpdateMinimumWindowSize();

    // 版本号只留一处来源：QCoreApplication::applicationVersion()（main.cpp 设置）。
    // 以前标题与「关于」写死 2.0，版本升到 2.2.0 后两处就漂了。
    setWindowTitle(tr("VideoEye %1 - 视频流分析软件").arg(QCoreApplication::applicationVersion()));
    // 初始尺寸同样考虑小屏: 1366x768 的笔记本放不下 1200x800
    const QScreen* primary = QGuiApplication::primaryScreen();
    const QRect available = primary ? primary->availableGeometry() : QRect(0, 0, 1200, 800);
    // 也不能小于当前算出的最小尺寸，否则首屏右侧的应用栏按钮会被挤出窗口。
    resize(QSize(qMin(1200, available.width()), qMin(800, available.height())).expandedTo(minimumSize()));
}

MainWindow::~MainWindow() {
    if (player_) {
        player_->Stop();
    }
}

void MainWindow::SetupUI() {
    // 中央部件
    QWidget* central_widget = new QWidget(this);
    setCentralWidget(central_widget);

    QVBoxLayout* root_layout = new QVBoxLayout(central_widget);
    root_layout->setContentsMargins(0, 0, 0, 0);
    root_layout->setSpacing(0);

    // === 1. 顶部应用栏 ===
    SetupAppBar();
    root_layout->addWidget(app_bar_);

    // === 1b. 扫描任务条（全文件扫描期间常驻，任何页面都能看到进度并就地取消）===
    // 放在应用栏下方而不是某个页面里：扫描由「质量诊断」页编排，但用户可能正在
    // 其它页面看数据 —— 任务状态跟着"任务"走，不跟着"页面"走。
    scan_task_bar_ = new ScanTaskBar(central_widget);
    root_layout->addWidget(scan_task_bar_);

    // === 2. 水平分割器: 侧栏 | 主内容 ===
    main_splitter_ = new QSplitter(Qt::Horizontal, central_widget);
    main_splitter_->setChildrenCollapsible(false);
    root_layout->addWidget(main_splitter_);

    // === 3. 左侧导航栏 ===
    SetupSidebar();
    main_splitter_->addWidget(sidebar_);

    // === 4. 右侧主内容区 ===
    SetupContentArea();
    main_splitter_->addWidget(content_splitter_);

    // 设置分割比例: 侧栏 200px, 主内容区弹性
    main_splitter_->setStretchFactor(0, 0);
    main_splitter_->setStretchFactor(1, 1);
    main_splitter_->setSizes({200, 1000});

    // UI 健康度探针: 主线程被长任务阻塞时, 定时器回调会被推迟。
    // 通过回调间隔即可测出"界面卡住多久"(用于定位打开/播放期卡顿, 仅写日志)。
    ui_health_timer_ = new QTimer(this);
    ui_health_timer_->setTimerType(Qt::PreciseTimer);
    connect(ui_health_timer_, &QTimer::timeout, this, [this]() {
        const auto now = std::chrono::steady_clock::now();
        if (ui_health_last_.time_since_epoch().count() != 0) {
            const double gap_ms = std::chrono::duration<double, std::milli>(now - ui_health_last_).count();
            if (gap_ms >= 300.0) {
                LOG_WARN("[perf] 主线程阻塞 " + std::to_string(static_cast<long long>(gap_ms)) +
                         " ms (定时器周期 100ms)");
            }
        }
        ui_health_last_ = now;
    });
    ui_health_timer_->start(100);
}

void MainWindow::SetupAppBar() {
    app_bar_ = new QWidget(this);
    app_bar_->setObjectName("AppBar");
    app_bar_->setFixedHeight(48);

    QHBoxLayout* layout = new QHBoxLayout(app_bar_);
    layout->setContentsMargins(16, 0, 16, 0);
    layout->setSpacing(12);

    // 这里不再重复画 Logo / 应用名 / 版本号：标题栏已经有图标和窗标题，
    // 应用栏再放一遍是纯重复，还白占一行左侧最显眼的位置。
    // 应用图标仍然只有一份来源（theme::appIcon()），窗口图标由 main.cpp 设置。

    // 布局段按钮：默认 / 分析 / 并排。
    // 换页时它会自己变（见 ApplyLayoutForPage），放在显眼处才解释得清"界面为什么变了"。
    QLabel* layout_hint = new QLabel(tr("布局"), app_bar_);
    layout_hint->setObjectName("HintLabel");
    layout->addWidget(layout_hint);

    QButtonGroup* layout_group = new QButtonGroup(app_bar_);
    layout_group->setExclusive(true);
    // 段按钮的 id = 预设的序数值：点哪一个就应用哪一个，不必按指针反查。
    struct LayoutButtonSpec {
        QString text;
        QString tip;
        ui::WindowLayoutPreset preset;
        QPushButton** slot;
    };
    const LayoutButtonSpec layout_buttons[] = {
        {tr("默认"), tr("播放区占大头，适合盯画面 / 逐帧定位"), ui::WindowLayoutPreset::Monitor,
         &layout_monitor_button_},
        {tr("分析"), tr("分析区占大头，适合看表格与扫描结果"), ui::WindowLayoutPreset::Analysis,
         &layout_analysis_button_},
        {tr("并排"), tr("左右分割、预览在右：宽屏下纵向空间全给分析内容"), ui::WindowLayoutPreset::SideBySide,
         &layout_sidebyside_button_},
    };
    for (const LayoutButtonSpec& spec : layout_buttons) {
        QPushButton* button = new QPushButton(spec.text, app_bar_);
        button->setObjectName("LayoutSegment");
        button->setCheckable(true);
        button->setToolTip(spec.tip);
        button->setCursor(Qt::PointingHandCursor);
        layout_group->addButton(button, static_cast<int>(spec.preset));
        layout->addWidget(button);
        *spec.slot = button;
    }
    if (layout_monitor_button_)
        layout_monitor_button_->setChecked(true);
    connect(layout_group, &QButtonGroup::idClicked, this,
            [this](int id) { ApplyLayoutPresetFromUi(static_cast<ui::WindowLayoutPreset>(id)); });

    layout->addSpacing(24);

    // 媒体路径显示。用 ElidedLabel 而不是 QLabel：路径长度不受控，QLabel 的
    // minimumSizeHint 是整段文本宽度，布局把它当硬下限 —— 打开一个深层目录里的
    // 文件就能把应用栏撑宽，右侧「打开文件 / 打开 URL」被挤出屏幕。完整路径在
    // tooltip 里；要复制路径可以去首页的「文件路径」（那里是可选中文本）。
    current_media_label_ = new ElidedLabel(app_bar_);
    current_media_label_->setObjectName("MediaPath");
    current_media_label_->SetFullText(tr("未选择媒体"));
    layout->addWidget(current_media_label_, 1);

    // 操作按钮
    QPushButton* open_file_btn = new QPushButton(tr("打开文件"), app_bar_);
    open_file_btn->setObjectName("PrimaryButton");
    connect(open_file_btn, &QPushButton::clicked, this, &MainWindow::OnOpenFile);
    layout->addWidget(open_file_btn);

    QPushButton* open_url_btn = new QPushButton(tr("打开URL"), app_bar_);
    connect(open_url_btn, &QPushButton::clicked, this, &MainWindow::OnOpenURL);
    layout->addWidget(open_url_btn);
}

void MainWindow::SetupSidebar() {
    sidebar_ = new QListWidget(this);
    sidebar_->setObjectName("Sidebar");
    sidebar_->setFixedWidth(200);
    sidebar_->setIconSize(QSize(16, 16));
    sidebar_->setSpacing(0);
    sidebar_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // 分组标题与页面项在同一个列表里，靠委托按行区分绘制（见 sidebar_navigation.cpp）。
    ui::InstallSidebarDelegate(sidebar_);

    // 注意：导航项不再硬编码，而是在 SetupContentArea() 末尾由
    // PopulateSidebarItems() 依据 content_stack_ 的真实页面生成，避免增减分析页
    // 后 sidebar 行号与 stack 下标静默错位（曾导致「码率与 GOP」显示成「诊断与报告」）。
    connect(sidebar_, &QListWidget::currentRowChanged, this, &MainWindow::OnSidebarChanged);
    // 只改选择、不改 currentRow 的路径也要能换页：读屏软件与 UI Automation 的
    // SelectionItemPattern.Select 只改选择集，不点鼠标。以前只接 currentRowChanged，
    // 结果是侧栏高亮动了、内容区不动（实机用辅助功能选中「文件结构」复现）。
    // 这里把选择同步回 currentRow，换页仍由 OnSidebarChanged 这一个入口完成。
    connect(sidebar_, &QListWidget::itemSelectionChanged, this, [this]() {
        if (!sidebar_)
            return;
        const QList<QListWidgetItem*> selected = sidebar_->selectedItems();
        if (selected.isEmpty())
            return;
        const int row = sidebar_->row(selected.first());
        if (row >= 0 && row != sidebar_->currentRow())
            sidebar_->setCurrentRow(row);
    });
}

void MainWindow::PopulateSidebarItems() {
    if (!sidebar_ || !content_stack_)
        return;

    // 三步都在 ui/main_window/sidebar_navigation.{h,cpp} 里：
    //   1) 从页面控件的动态属性收集元数据（pageId / 标题 / 分组 / 组内排序 / 口径）；
    //   2) BuildNavigationRows 把元数据排成侧栏行（纯口径，见 navigation_model.h）；
    //   3) ApplyNavigationRows 铺进列表并默认选中第一个页面项。
    // 于是增减或重排页面都只改页面自己的登记，侧栏自动跟随。
    const QVector<ui::NavRow> rows =
        ui::BuildNavigationRows(ui::CollectPageNavigation(content_stack_), ui::DefaultNavGroups());
    ui::ApplyNavigationRows(sidebar_, rows);
    // 侧栏与内容区必须显式同步一次：铺条目时信号是静音的。
    content_stack_->setCurrentIndex(0);
}

void MainWindow::SetupContentArea() {
    // 右侧主内容区: 垂直分割器 (播放模块 | 分析内容区)
    content_splitter_ = new QSplitter(Qt::Vertical, this);
    content_splitter_->setChildrenCollapsible(false);

    // === 上半区: 播放模块 (视频区 + 控制栏, 可整体收起) ===
    // 播放相关的一切都在 PlayerPanel 内: 视频 widget、控制栏、音频可视化、
    // Raw 序列。MainWindow 只负责把它放进分割器并注入 MediaPlayer。
    player_panel_ = new PlayerPanel(content_splitter_);
    player_panel_->SetMediaPlayer(player_);
    player_panel_->SetSplitter(content_splitter_);

    // === 下半区: 内容堆栈 ===
    content_stack_ = new QStackedWidget(content_splitter_);
    content_stack_->setMinimumHeight(250);

    // Page 0: 首页（总览）—— 文件摘要 + 分析状态 + 最重要异常 + 完整媒体信息。
    // 原来的"媒体信息"页是一段不可换行的纯文本，用户打开文件后仍不知道该看哪个
    // 分析页；现在首页把"该看什么"收在一屏里，完整媒体信息整段保留在下方。
    // 页面不持有 AnalysisPanel / MediaPlayer，数据由本窗口喂入、跳转意图信号外抛。
    //
    // 套一层 QScrollArea（与下面的分析页同款）：本页各区的自然高度加起来可能超过
    // 矮窗口的可视区，页面保持自然高度、视口不够高就出滚动条，比让 QVBoxLayout
    // 把各分组压到最小尺寸以下更稳。
    // 注意：曾把「分析状态」标题与内容叠字误判成这种压缩，真因是那个分组框压根
    // 没被 addWidget 进布局（见 OverviewPage::BuildUi）——滚动层不能替代那条。
    // 导航元数据（pageId 等）要写在 scroll 包装层上：侧栏收集/徽标都按
    // stack->widget(i) 的动态属性读（CollectPageNavigation / ApplySidebarBadges）。
    overview_page_ = new OverviewPage();
    QScrollArea* overview_scroll = new QScrollArea(content_stack_);
    overview_scroll->setObjectName("OverviewScroll");
    overview_scroll->setWidgetResizable(true);
    overview_scroll->setFrameShape(QFrame::NoFrame);
    overview_scroll->setWidget(overview_page_);
    overview_scroll->setProperty("pageTitle", tr("总览"));
    overview_scroll->setProperty("pageId", QStringLiteral("overview"));
    overview_scroll->setProperty("pageGroup", QStringLiteral("overview"));
    overview_scroll->setProperty("pageOrder", 0);
    overview_scroll->setProperty("pageScope", QString());
    content_stack_->addWidget(overview_scroll);

    // Page 1-N: 分析面板各页
    // AnalysisPanel 会创建自己的页面并添加到 content_stack_
    analysis_panel_ = new ui::AnalysisPanel(content_stack_);
    analysis_panel_->PopulateStackedWidget(content_stack_);
    analysis_panel_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    // Page N: FFmpeg 命令工作台
    // 同样套 QScrollArea：本页自然最小高度约 482，而 QStackedWidget 的最小高度取
    // 所有页的最大值 —— 不包一层的话，默认预设想给播放区的 58% 会被这个下限顶掉，
    // 两种预设算出的播放区几乎一样高。widgetResizable 下页面仍会撑满视口，「输出区
    // 拿剩余高度」不受影响，只有真正放不下时才出现滚动条。
    ffmpeg_panel_ = new ui::FfmpegPanel();
    QScrollArea* ffmpeg_scroll = new QScrollArea(content_stack_);
    ffmpeg_scroll->setObjectName("FfmpegScroll");
    ffmpeg_scroll->setWidgetResizable(true);
    ffmpeg_scroll->setFrameShape(QFrame::NoFrame);
    ffmpeg_scroll->setWidget(ffmpeg_panel_);
    ffmpeg_scroll->setProperty("pageTitle", tr("FFmpeg 命令"));
    ffmpeg_scroll->setProperty("pageId", QStringLiteral("ffmpeg_command"));
    ffmpeg_scroll->setProperty("pageGroup", QStringLiteral("report_tools"));
    ffmpeg_scroll->setProperty("pageOrder", 1);
    ffmpeg_scroll->setProperty("pageScope", QString());
    content_stack_->addWidget(ffmpeg_scroll);

    // Page N+1: 视频修复
    // 与 FFmpeg 工作台同属"报告 / 工具"分组；页面自己管理文件选择与结果展示，
    // 修复本体不依赖当前是否已打开媒体。
    // 本页由「配置 + 操作 + 进度 + 结果表」几段组成，自然高度明显大于内容区
    // 常见高度；不套滚动层时 QVBoxLayout 会把分组框压到最小尺寸以下，出现
    // 标签与输入框叠字。与总览页、分析页一致，用 QScrollArea 保住自然高度。
    repair_panel_ = new ui::RepairPanel();
    QScrollArea* repair_scroll = new QScrollArea(content_stack_);
    repair_scroll->setObjectName("RepairScroll");
    repair_scroll->setWidgetResizable(true);
    repair_scroll->setFrameShape(QFrame::NoFrame);
    repair_scroll->setWidget(repair_panel_);
    repair_scroll->setProperty("pageTitle", tr("视频修复"));
    repair_scroll->setProperty("pageId", QStringLiteral("video_repair"));
    repair_scroll->setProperty("pageGroup", QStringLiteral("report_tools"));
    repair_scroll->setProperty("pageOrder", 2);
    repair_scroll->setProperty("pageScope", QString());
    content_stack_->addWidget(repair_scroll);

    // Page N+2: 格式转换
    // 与工作台/修复页同属"报告与工具"分组。这一页是**任务级**入口（选容器与编码，
    // 命令由 core/ffmpeg 拼），工作台是命令级入口，两者刻意不重复。
    // 页面自然高度同样大于内容区常见高度，套 QScrollArea 保住分组框的自然尺寸。
    conversion_panel_ = new ui::ConversionPanel();
    QScrollArea* conversion_scroll = new QScrollArea(content_stack_);
    conversion_scroll->setObjectName("ConversionScroll");
    conversion_scroll->setWidgetResizable(true);
    conversion_scroll->setFrameShape(QFrame::NoFrame);
    conversion_scroll->setWidget(conversion_panel_);
    conversion_scroll->setProperty("pageTitle", tr("格式转换"));
    conversion_scroll->setProperty("pageId", QStringLiteral("format_conversion"));
    conversion_scroll->setProperty("pageGroup", QStringLiteral("report_tools"));
    conversion_scroll->setProperty("pageOrder", 3);
    conversion_scroll->setProperty("pageScope", QString());
    content_stack_->addWidget(conversion_scroll);

    // 页面全部注册完毕后才生成侧边栏条目，保证行号 == stack 下标
    PopulateSidebarItems();

    content_splitter_->addWidget(player_panel_);
    content_splitter_->addWidget(content_stack_);

    content_splitter_->setStretchFactor(0, 3);
    content_splitter_->setStretchFactor(1, 2);
    content_splitter_->setSizes({480, 320});

    // 防止下区缩太小
    content_splitter_->setCollapsible(0, false);
    content_splitter_->setCollapsible(1, false);
}

void MainWindow::OnSidebarChanged(int row) {
    VE_PERF("MainWindow::OnSidebarChanged 切换页面");
    if (!content_stack_ || !sidebar_ || row < 0 || row >= sidebar_->count())
        return;
    // 页面项带 UserRole=stack 下标（行号因分组标题会错位，不能当下标用）；
    // 分组标题没有 UserRole，选中它时直接返回。
    const QVariant page_index = sidebar_->item(row)->data(Qt::UserRole);
    if (!page_index.isValid())
        return;
    const int index = page_index.toInt();
    if (index < 0 || index >= content_stack_->count()) {
        qWarning() << "侧边栏页面项下标" << index << "超出页面数" << content_stack_->count()
                   << "，页面栈与导航列表不一致";
        return;
    }
    content_stack_->setCurrentIndex(index);
    // 换页时按页面内容重新分配空间：诊断/结构这类表格页给分析区让位（见
    // ui::PreferredLayoutForPage）。用户刚拖过分隔条也不要紧 —— 同一页内不重置。
    ApplyLayoutForPage(content_stack_->widget(index)->property("pageId").toString());
}

void MainWindow::OnTogglePlayerArea(bool checked) {
    player_panel_->SetPlayerAreaVisible(checked);
}

void MainWindow::ApplyMacroblockAnalysisState() {
    // 实际采集状态 = 用户主动启用 || MV 叠加需求。两个来源分别记录，关闭叠加时
    // 只回退到用户原先的选择，不会顺手把用户开启的分析也关掉。
    const bool enabled = macroblock_.ActualEnabled();
    if (player_)
        player_->SetAnalysisFeature(model::AnalysisFeature::Macroblock, enabled);
    // 同步宏块页勾选框，避免"分析其实开着，页面却显示未启用"（反之亦然）。
    if (analysis_panel_)
        analysis_panel_->SetMacroblockAnalysisEnabled(enabled);
}

void MainWindow::UpdateMinimumWindowSize() {
    // 「几条栏 + 两个内容区」怎么凑成最小尺寸是 ui::MinimumWindowSize 的口径
    // （见 ui/main_window/window_layout.h，有单测守着）；这里只负责把各控件的实测
    // 尺寸抄进去。播放区收起时 MinimumHeightHint 返回 0，窗口可以缩得更小。
    ui::WindowLayoutMetrics metrics;
    metrics.app_bar_height = app_bar_ ? app_bar_->height() : 0;
    metrics.menu_bar_height = menuBar() ? menuBar()->sizeHint().height() : 0;
    metrics.status_bar_height = statusBar() ? statusBar()->sizeHint().height() : 0;
    // 任务条只在扫描期间占位：不计它的实际可见高度，扫完窗口能立刻变矮回去
    metrics.scan_bar_height = (scan_task_bar_ && scan_task_bar_->isVisible()) ? scan_task_bar_->height() : 0;
    metrics.content_min_height = content_stack_ ? content_stack_->minimumHeight() : 250;
    metrics.player_min_height = player_panel_ ? player_panel_->MinimumHeightHint() : 0;
    metrics.sidebar_width = sidebar_ ? sidebar_->width() : 0;
    if (content_stack_) {
        const QSize content_min = content_stack_->minimumSizeHint().expandedTo(content_stack_->minimumSize());
        metrics.content_min_height = std::max(metrics.content_min_height, content_min.height());
        metrics.content_min_width = content_min.width();
    }
    if (player_panel_ && player_panel_->IsPlayerAreaVisible()) {
        metrics.player_min_width = player_panel_->minimumSizeHint().expandedTo(player_panel_->minimumSize()).width();
        metrics.content_handle_extent = content_splitter_ ? content_splitter_->handleWidth() : 0;
    }
    metrics.sidebar_handle_width = main_splitter_ ? main_splitter_->handleWidth() : 0;
    metrics.side_by_side = content_splitter_ && content_splitter_->orientation() == Qt::Horizontal;

    const QSize min_sz = ui::MinimumWindowSize(metrics);
    if (minimumSize() != min_sz)
        setMinimumSize(min_sz);
    if (windowHandle() && windowHandle()->minimumSize() != min_sz) {
        windowHandle()->setMinimumSize(min_sz);
    }
}

void MainWindow::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);
    UpdateMinimumWindowSize();
    // 首次显示时 splitter 才拿到真实尺寸，这时才应用布局预设。
    // 小屏（< 860 可用高度，典型 1366x768 笔记本）默认走「分析」—— 原来的固定
    // 480px 播放区 + 250px 内容区连菜单栏一起超过 768，窗口根本放不下。
    if (!layout_preset_applied_) {
        layout_preset_applied_ = true;
        const QScreen* screen = windowHandle() ? windowHandle()->screen() : QGuiApplication::primaryScreen();
        const int available_height = screen ? screen->availableGeometry().height() : 0;
        // 小屏（典型 1366x768 笔记本）默认走「分析」：口径在 ui::InitialLayoutPreset。
        const auto preset = ui::InitialLayoutPreset(available_height) == ui::WindowLayoutPreset::Analysis
                                ? PlayerPanel::LayoutPreset::Analysis
                                : PlayerPanel::LayoutPreset::Monitor;
        player_panel_->RestoreLayoutPreset(preset);
        // 恢复完之后才允许"换页自动分配空间"接手：否则启动时第一页（总览）会把
        // 用户存在 QSettings 里的布局顶成默认。
        layout_auto_ready_ = true;
        SyncLayoutSegments(ToWindowPreset(player_panel_->layoutPreset()));
    }
}

void MainWindow::resizeEvent(QResizeEvent* event) {
    QMainWindow::resizeEvent(event);
    UpdateMinimumWindowSize();
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event) {
    // 拖放是「打开媒体文件」的另一种输入方式：只判断"有没有可打开的本地文件"，
    // 具体打开哪个交给 PlanDropOpen（与对话框过滤器同一份扩展名事实源）。
    // 不接受的话光标就是禁止符号，用户不用松手就知道这里放不进去。
    if (event->mimeData() && !LocalFilePathsFromDrop(*event->mimeData()).isEmpty()) {
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

void MainWindow::dragMoveEvent(QDragMoveEvent* event) {
    // QWidget 的默认实现不表态；不显式 accept 的话 dropEvent 根本不会到来。
    if (event->mimeData() && !LocalFilePathsFromDrop(*event->mimeData()).isEmpty()) {
        event->acceptProposedAction();
        return;
    }
    event->ignore();
}

void MainWindow::dropEvent(QDropEvent* event) {
    if (!event->mimeData()) {
        event->ignore();
        return;
    }
    const DropOpenPlan plan = PlanDropOpen(*event->mimeData());
    if (plan.source.isEmpty()) {
        // 多个文件且没有一个认得的扩展名：不猜，也不静默 —— 状态栏说明原因。
        event->ignore();
        if (statusBar()) {
            statusBar()->showMessage(tr("拖放的内容里没有可打开的媒体文件"), 5000);
        }
        return;
    }
    event->acceptProposedAction();

    // 一次只打开一个：拖进来多个文件时打开第一个受支持的，并把规则说清楚，
    // 否则用户会以为"只播了一个"是漏了。
    if (plan.dropped_file_count > 1 && statusBar()) {
        statusBar()->showMessage(tr("一次只能打开一个文件，已打开：%1").arg(QFileInfo(plan.source).fileName()), 5000);
    }
    // 与菜单/工作台同一个入口：换媒体复位、异步收尾、分析面板登记都在
    // OpenSessionController 里，这里不另写一套。
    if (!OpenMedia(plan.source, /*autoplay=*/true) && statusBar()) {
        statusBar()->showMessage(tr("打不开这个文件: %1").arg(plan.source), 8000);
    }
}

void MainWindow::SetupMenuBar() {
    // 菜单结构与快捷键全在 ui::BuildMenuBar 里，本窗口只提供每个动作背后该干什么。
    // 需要反向同步勾选状态的那几个动作（播放区显隐 / 两个布局预设）由它返回。
    ui::MenuBarDeps deps;
    deps.open_file = [this]() { OnOpenFile(); };
    deps.open_image_sequence = [this]() { OnOpenImageSequence(); };
    deps.open_url = [this]() { OnOpenURL(); };
    deps.exit_app = [this]() { OnExit(); };
    deps.show_format_support = [this]() { OnShowFormatSupport(); };
    deps.export_current_frame = [this]() {
        if (player_panel_)
            player_panel_->ExportCurrentFrame();
    };
    deps.export_video_frames = [this]() { export_coordinator_->OnExportVideoFrames(); };
    deps.export_video = [this]() { export_coordinator_->OnExportVideo(); };
    deps.export_audio = [this]() { export_coordinator_->OnExportAudio(); };
    deps.toggle_player_area = [this](bool checked) { OnTogglePlayerArea(checked); };
    deps.apply_layout_preset = [this](PlayerPanel::LayoutPreset preset) {
        if (player_panel_)
            player_panel_->ApplyLayoutPreset(preset);
    };
    deps.set_seek_mode = [this](model::SeekMode mode) {
        if (player_)
            player_->SetSeekMode(mode);
    };
    deps.set_hardware_decoding = [this](bool enabled) {
        if (player_)
            player_->SetHardwareDecodingEnabled(enabled);
        // 解码器是打开媒体时创建的：切换只影响下一次打开，这里明确说清楚，
        // 免得用户以为勾了没反应。
        if (statusBar()) {
            statusBar()->showMessage(enabled ? tr("硬件解码已开启（重新打开媒体后生效）")
                                             : tr("硬件解码已关闭（重新打开媒体后生效）"),
                                     5000);
        }
    };
    menu_actions_ = ui::BuildMenuBar(menuBar(), deps);
}

void MainWindow::SetupStatusBar() {
    QStatusBar* bar = statusBar();
    bar->showMessage(tr("就绪"));

    // 实时码流统计常驻区 (右端): 用 permanent widget 而非 showMessage,
    // 否则每 10 帧一次的统计会把“已打开 xx”这类临时提示冲掉。
    stats_label_ = new QLabel(bar);
    // 字号由 QSS（QLabel#StatusStats）给到 12px，等宽族仍由 monoFont 提供
    stats_label_->setObjectName("StatusStats");
    stats_label_->setFont(theme::font::monoFont(9));
    stats_label_->setStyleSheet(QStringLiteral("color: #8b949e; padding-right: 8px;"));
    stats_label_->setTextInteractionFlags(Qt::NoTextInteraction);
    stats_label_->setVisible(false); // 有统计数据时才显示
    bar->addPermanentWidget(stats_label_);
}

void MainWindow::SetupOpenSession() {
    // 打开会话控制器: 分派 / 换媒体复位 / 异步收尾 / 下游登记。
    // 依赖在此刻才齐 (player_panel_ / overview_page_ / analysis_panel_ 都是 SetupUI
    // 建的), 所以放在 SetupConnections 开头而不是构造函数里。
    OpenSessionController::Deps deps;
    deps.player = player_;
    deps.player_panel = player_panel_;
    deps.analysis_panel = analysis_panel_;
    deps.ffmpeg_panel = ffmpeg_panel_;
    deps.conversion_panel = conversion_panel_;
    deps.overview_page = overview_page_;
    deps.media_info = media_info_coordinator_.get();
    // PCM 参数弹窗是 UI 交互 (QInputDialog), 留在本窗口 —— 控制器不认识对话框。
    deps.prompt_pcm = [this](QString& demuxer, int& sample_rate, int& channels) {
        return PromptForPcmSettings(demuxer, sample_rate, channels);
    };
    // `.raw` 内容二义（原始像素 / 裸 PCM）：同样把对话框留在本窗口。
    deps.prompt_raw_kind = [this](const QString& source, RawOpenChoice& choice) {
        return PromptForRawKind(source, choice);
    };
    deps.hide_export_progress = [this]() { export_coordinator_->HideProgress(); };
    deps.apply_macroblock_state = [this]() { ApplyMacroblockAnalysisState(); };
    open_session_ = new OpenSessionController(deps, this);

    connect(open_session_, &OpenSessionController::StatusMessage, this,
            [this](const QString& text, int timeout) { statusBar()->showMessage(text, timeout); });
    connect(open_session_, &OpenSessionController::CurrentMediaLabelChanged, this, [this](const QString& text) {
        if (current_media_label_)
            current_media_label_->SetFullText(text);
    });
    // 事务式异步打开完成: 收尾在控制器里做 (状态栏/标签/自动播放/诊断扫描)。
    // 过期结果 (期间又开了新文件) 由"没有待收尾登记"判掉, 见 open_session.h。
    connect(player_, &player::MediaPlayer::OpenFinished, open_session_, &OpenSessionController::OnPlayerOpenFinished);
    // 打开成功后把本地路径同步给修复页；远程 URL 不自动填入（修复引擎只处理本地文件）。
    connect(player_, &player::MediaPlayer::OpenFinished, this, [this](bool ok) {
        if (!ok || !repair_panel_ || !open_session_)
            return;
        const QUrl url(open_session_->current_media_url());
        if (url.isLocalFile())
            repair_panel_->SetCurrentFile(url.toLocalFile());
    });
}

void MainWindow::SetupConnections() {
    // 播放器信号 - 播放/画面/音频相关已由 PlayerPanel 自行连接 (SetMediaPlayer);
    // 导出进度已由 ExportCoordinator 自连 (其构造函数)。
    // 此处只连接 MainWindow 负责的部分: 打开收尾、分析面板、跨模块转发。
    SetupOpenSession();

    // 导出提示 (协调器只发文本, 状态栏由本窗口转发)
    connect(export_coordinator_, &ExportCoordinator::StatusMessage, this,
            [this](const QString& text, int timeout) { statusBar()->showMessage(text, timeout); });

    // 媒体信息文本: 打开链路在后台探测时顺带格式化 (不再二次探测), 提交成功后贴进
    // 首页的「完整媒体信息」区; 顺序上先于 OpenFinished 到达。
    connect(player_, &player::MediaPlayer::MediaInfoTextReady, this, [this](const QString& text) {
        if (overview_page_ && !text.isEmpty()) {
            overview_page_->SetMediaInfoText(text);
        }
    });

    // 播放器信号连接 - 分析功能 (实时分析)。
    // 连分析总线而不是门面本身: 这 24 条信号属于播放期分析，门面不再替它们背书，
    // 见 core/player/AnalysisBus.h。信号名与参数不变，接线语义也不变。
    player::AnalysisBus& bus = player_->analysis_bus();
    connect(&bus, &player::AnalysisBus::StreamStatsReady, analysis_panel_, &ui::AnalysisPanel::UpdateStreamStats);
    connect(&bus, &player::AnalysisBus::VideoFrameListReset, analysis_panel_, &ui::AnalysisPanel::ResetVideoFrameList);
    connect(&bus, &player::AnalysisBus::VideoFrameInfoReady, analysis_panel_, &ui::AnalysisPanel::AppendVideoFrameInfo);
    connect(&bus, &player::AnalysisBus::AudioFrameListReset, analysis_panel_, &ui::AnalysisPanel::ResetAudioFrameList);
    connect(&bus, &player::AnalysisBus::AudioFrameInfoReady, analysis_panel_, &ui::AnalysisPanel::AppendAudioFrameInfo);
    connect(&bus, &player::AnalysisBus::PacketListReset, analysis_panel_, &ui::AnalysisPanel::ResetPacketList);
    // 包记录改走批量信号（控制器按 256 条 / 50ms 攒批）：逐包一次跨线程排队在长视频
    // 上要重复几十万次，UI 侧本来就是先把记录攒起来再按 120ms 刷表。
    // PacketInfoReady 仍保留在总线上（契约不变），只是这里不再连它，避免重复入库。
    connect(&bus, &player::AnalysisBus::PacketInfoBatchReady, analysis_panel_,
            &ui::AnalysisPanel::AppendPacketInfoBatch);
    connect(&bus, &player::AnalysisBus::AnalysisEventListReset, analysis_panel_,
            &ui::AnalysisPanel::ResetAnalysisEventList);
    connect(&bus, &player::AnalysisBus::AnalysisEventReady, analysis_panel_, &ui::AnalysisPanel::AppendAnalysisEvent);
    connect(&bus, &player::AnalysisBus::SyncSampleListReset, analysis_panel_, &ui::AnalysisPanel::ResetSyncSampleList);
    connect(&bus, &player::AnalysisBus::SyncSampleReady, analysis_panel_, &ui::AnalysisPanel::AppendSyncSample);
    connect(&bus, &player::AnalysisBus::TimelineEventListReset, analysis_panel_,
            &ui::AnalysisPanel::ResetTimelineEventList);
    connect(&bus, &player::AnalysisBus::TimelineEventReady, analysis_panel_, &ui::AnalysisPanel::AppendTimelineEvent);
    // 诊断页"跳转到问题帧" -> 播放器 seek
    connect(analysis_panel_, &ui::AnalysisPanel::SeekRequested, this, [this](double seconds) {
        if (player_)
            player_->Seek(seconds, player_->GetSeekMode());
    });

    // 统一容器结构分析信号（连总线而不是门面：见 core/player/ContainerBus.h）
    player::ContainerBus& container_bus = player_->container_bus();
    connect(&container_bus, &player::ContainerBus::ContainerStructureReady, analysis_panel_,
            &ui::AnalysisPanel::OnContainerStructureReady);
    // 结构分析失败（解析不出来 / 分析器抛异常）：页面显示原因，别让结构页一直空着
    connect(&container_bus, &player::ContainerBus::ContainerStructureFailed, analysis_panel_,
            &ui::AnalysisPanel::OnContainerStructureFailed);
    connect(&bus, &player::AnalysisBus::MacroblockInfoReady, analysis_panel_, &ui::AnalysisPanel::UpdateMacroblockInfo);
    // MV 叠加: 同时转发到播放模块的视频叠加层
    connect(&bus, &player::AnalysisBus::MacroblockInfoReady, player_panel_, &PlayerPanel::OnMacroblockInfoForOverlay);
    connect(&bus, &player::AnalysisBus::SceneChangeReady, analysis_panel_, &ui::AnalysisPanel::OnSceneChangeDetected);
    // 画面质量 / 视觉缺陷（播放时逐采样帧产出）
    connect(&bus, &player::AnalysisBus::VisualDefectReset, analysis_panel_, &ui::AnalysisPanel::OnVisualDefectReset);
    connect(&bus, &player::AnalysisBus::VisualDefectFrameReady, analysis_panel_,
            &ui::AnalysisPanel::OnVisualDefectFrame);
    connect(&bus, &player::AnalysisBus::VisualDefectReady, analysis_panel_, &ui::AnalysisPanel::OnVisualDefectDetected);
    connect(&bus, &player::AnalysisBus::VisualDefectStatsReady, analysis_panel_,
            &ui::AnalysisPanel::OnVisualDefectStats);
    // 面板改采样档位 / 阈值 -> 播放器
    connect(analysis_panel_, &ui::AnalysisPanel::VisualDefectOptionsChanged, player_,
            &player::MediaPlayer::SetVisualDefectOptions);
    // 全文件扫描拿到素材自带起始时码 -> 播放器时间轴旁的 SMPTE 时码显示
    connect(analysis_panel_, &ui::AnalysisPanel::StartTimecodeReady, player_panel_, &PlayerPanel::SetStartTimecode);

    // 面板开关信号 -> MediaPlayer 控制
    connect(analysis_panel_, &ui::AnalysisPanel::AnalysisFeatureToggled, this, [this](int feature, bool enabled) {
        using AF = ui::AnalysisPanel::AnalysisFeature;
        AF feat = static_cast<AF>(feature);
        if (!player_)
            return;

        // 宏块分析要为 MV 叠加让路：它是"用户主动启用"与"叠加需求"的或。
        // 页面开关只代表用户意图 —— 用户关掉它时，叠加也依赖不成立，一起关。
        if (feat == AF::Macroblock) {
            macroblock_.OnUserToggle(enabled);
            if (!enabled && player_panel_) {
                // 同步叠加按钮（内部会回调 MvOverlayToggled(false)，幂等）。
                player_panel_->SetMvOverlayEnabled(false);
            }
            ApplyMacroblockAnalysisState();
            return;
        }

        // MediaPlayer 直接认 model::AnalysisFeature（面板的 AF 就是它的别名），
        // 所以这里不再需要一个逐个翻译的 switch —— 只剩转发。
        player_->SetAnalysisFeature(feat, enabled);

        // 容器结构是「打开时解析一次」的：所有分析项默认关之后，用户几乎总在文件
        // 打开之后才勾上它，而那时 open 早已跑完 —— 只翻一个 session 标志位不会
        // 触发任何解析，页面会永远停在空表，看着像"这文件没结构信息"。
        // 因此在这里补一次请求（必须在 SetAnalysisFeature 之后，请求内部要读该标志）。
        if (feat == AF::ContainerStructure && enabled) {
            const QString path = analysis_panel_->CurrentVideoPath();
            if (!path.isEmpty())
                player_->RequestContainerStructureAnalysis(path);
        }
    });

    // MV 叠加开关 -> 宏块分析（叠加需要分析，但"需要"与"用户启用"分开记，
    // 关闭叠加只回退到用户原先的选择，而不是无条件关掉分析）。
    connect(player_panel_, &PlayerPanel::MvOverlayToggled, this, [this](bool enabled) {
        macroblock_.OnOverlayToggle(enabled);
        ApplyMacroblockAnalysisState();
    });

    // 播放模块的信号桥接 (播放区内部的控件连接见 PlayerPanel::SetupConnections)
    connect(player_panel_, &PlayerPanel::StatusMessage, this,
            [this](const QString& text, int timeout) { statusBar()->showMessage(text, timeout); });
    connect(player_panel_, &PlayerPanel::ErrorMessage, this,
            [this](const QString& text) { statusBar()->showMessage(text); });
    connect(player_panel_, &PlayerPanel::RawImageInfoReady, this, [this](const QString& info) {
        if (overview_page_)
            overview_page_->SetMediaInfoText(info);
    });
    // 图片翻页（上一张/下一张）：走和菜单一样的入口，不在这里另写换源逻辑 ——
    // 换一张图要连带换掉分析面板/首页摘要/FFmpeg 页的"当前文件"，那条链只有
    // OpenSessionController 有。autoplay=true 让这一张立刻显示出来。
    connect(player_panel_, &PlayerPanel::ImageNavigateRequested, this, [this](const QString& path) {
        if (path.isEmpty())
            return;
        if (!OpenMedia(path, true) && statusBar())
            statusBar()->showMessage(tr("打不开这张图: %1").arg(path), 8000);
    });
    connect(analysis_panel_, &ui::AnalysisPanel::StatusMessage, this, [this](const QString& text) {
        if (statusBar())
            statusBar()->showMessage(text);
    });
    connect(ffmpeg_panel_, &ui::FfmpegPanel::StatusMessage, this, [this](const QString& text) {
        if (statusBar())
            statusBar()->showMessage(text);
    });
    // FFmpeg 页跑完想直接看结果：走和菜单同一个入口（OpenMedia），
    // 不在这里另写一套换源逻辑 —— 换源复位、异步收尾都在 OpenSessionController 里。
    connect(ffmpeg_panel_, &ui::FfmpegPanel::OpenMediaRequested, this, [this](const QString& path) {
        if (!OpenMedia(path, true) && statusBar()) {
            statusBar()->showMessage(tr("打不开这个文件: %1").arg(path), 8000);
        }
    });
    connect(conversion_panel_, &ui::ConversionPanel::StatusMessage, this, [this](const QString& text) {
        if (statusBar())
            statusBar()->showMessage(text);
    });
    // 转换完成后直接看结果：与工作台走同一个入口（OpenMedia），不另写换源逻辑。
    connect(conversion_panel_, &ui::ConversionPanel::OpenMediaRequested, this, [this](const QString& path) {
        if (!OpenMedia(path, true) && statusBar()) {
            statusBar()->showMessage(tr("打不开这个文件: %1").arg(path), 8000);
        }
    });
    // 实时码流统计: 空串表示停止/换源, 隐藏常驻区
    connect(player_panel_, &PlayerPanel::StreamStatsDisplayReady, this, [this](const QString& text) {
        if (!stats_label_)
            return;
        stats_label_->setText(text);
        stats_label_->setVisible(!text.isEmpty());
    });
    // 播放区显隐变化时同步菜单勾选并重算窗口最小尺寸
    connect(player_panel_, &PlayerPanel::VisibilityChanged, this, [this](bool visible) {
        if (menu_actions_.toggle_player && menu_actions_.toggle_player->isChecked() != visible) {
            menu_actions_.toggle_player->blockSignals(true);
            menu_actions_.toggle_player->setChecked(visible);
            menu_actions_.toggle_player->blockSignals(false);
        }
        UpdateMinimumWindowSize();
    });
    // 布局预设变化时同步视图菜单勾选与应用栏段按钮（预设也可能来自恢复 / 首次自适应 / 换页自动分配）
    connect(player_panel_, &PlayerPanel::LayoutPresetChanged, this, [this](PlayerPanel::LayoutPreset preset) {
        const ui::WindowLayoutPreset target = ToWindowPreset(preset);
        if (menu_actions_.layout_analysis &&
            menu_actions_.layout_analysis->isChecked() != (target == ui::WindowLayoutPreset::Analysis)) {
            menu_actions_.layout_analysis->blockSignals(true);
            menu_actions_.layout_analysis->setChecked(target == ui::WindowLayoutPreset::Analysis);
            menu_actions_.layout_analysis->blockSignals(false);
        }
        if (menu_actions_.layout_monitor &&
            menu_actions_.layout_monitor->isChecked() != (target == ui::WindowLayoutPreset::Monitor)) {
            menu_actions_.layout_monitor->blockSignals(true);
            menu_actions_.layout_monitor->setChecked(target == ui::WindowLayoutPreset::Monitor);
            menu_actions_.layout_monitor->blockSignals(false);
        }
        if (menu_actions_.layout_sidebyside &&
            menu_actions_.layout_sidebyside->isChecked() != (target == ui::WindowLayoutPreset::SideBySide)) {
            menu_actions_.layout_sidebyside->blockSignals(true);
            menu_actions_.layout_sidebyside->setChecked(target == ui::WindowLayoutPreset::SideBySide);
            menu_actions_.layout_sidebyside->blockSignals(false);
        }
        SyncLayoutSegments(target);
        UpdateMinimumWindowSize();
    });

    // ---- 首页（总览）接线 ----
    // 1) 文件摘要: 在 OnPlayerOpenFinished 里做，**不再单开一个 OpenFinished 连接**。
    //    两个槽都要读 pending_open_source_，而 Qt 按连接顺序调用：先跑的那个把
    //    pending_open_source_ 清空之后，后跑的只能读到空串 —— 打开失败时首页就
    //    拿不到文件名了。摘要与状态栏收尾同属"这一次打开"，放一个槽里顺序才确定。
    // 2) 分析状态: 面板在扫描起止/报告重算/换文件时发信号，这里拉快照刷新首页
    connect(analysis_panel_, &ui::AnalysisPanel::DiagnosticsStateChanged, this, &MainWindow::RefreshOverviewAnalysis);
    // 2b) 同一信号也驱动侧栏导航标记（异常数徽标 / 扫描圆点）
    connect(analysis_panel_, &ui::AnalysisPanel::DiagnosticsStateChanged, this, &MainWindow::UpdateNavigationBadges);
    // 2c) 以及顶部扫描任务条（任意页面可见的进度 + 取消入口）
    connect(analysis_panel_, &ui::AnalysisPanel::DiagnosticsStateChanged, this, &MainWindow::RefreshScanTaskBar);
    connect(analysis_panel_, &ui::AnalysisPanel::DiagnosticsScanProgress, this,
            [this](double percent, const QString& stage) {
                // 进度只做缓存 + 转发：条有没有显示由扫描状态决定，不由进度决定
                // （第一帧进度到之前，条已经该出现了）。
                scan_progress_percent_ = percent;
                scan_progress_stage_ = stage;
                if (scan_task_bar_ && analysis_panel_ && analysis_panel_->IsScanRunning())
                    scan_task_bar_->SetScanState(true, percent, stage);
            });
    connect(scan_task_bar_, &ui::ScanTaskBar::CancelRequested, this, [this]() {
        // 与诊断页的取消按钮同一入口；终态仍由扫描自己收尾（条会随之隐藏）
        if (analysis_panel_)
            analysis_panel_->CancelDiagnosticsScan();
    });
    // 3) 首页异常直达：切到「质量诊断」并选中那条问题（身份定位，不是行号）
    connect(overview_page_, &OverviewPage::NavigateToIssue, this,
            [this](const QString& rule_id, double start_seconds, int stream_index) {
                ShowPageById(QStringLiteral("quality_diagnostics"));
                if (analysis_panel_)
                    analysis_panel_->FocusDiagnosticIssue(rule_id, start_seconds, stream_index);
            });
    // 3.5) 文件结构图谱双击节点：切到「文件结构」树页并按身份选中。
    // 与首页异常直达同一套切页入口（ShowPageById 会同步侧栏高亮），不另造一份切栈逻辑。
    connect(analysis_panel_, &ui::AnalysisPanel::StructureNodeJumpRequested, this,
            [this](const QString& path, quint64 offset, quint64 size) {
                ShowPageById(QStringLiteral("file_structure"));
                if (analysis_panel_)
                    analysis_panel_->FocusStructureNode(path, offset, size);
            });
    connect(overview_page_, &OverviewPage::RescanRequested, this, [this]() {
        if (analysis_panel_)
            analysis_panel_->StartDiagnosticsScanForCurrentFile();
    });
    // 4) 媒体信息解析结果回到 UI 线程后贴到首页 (协调器只发文本, 不碰 UI 控件)
    connect(media_info_coordinator_.get(), &MediaInfoCoordinator::InfoReady, this, [this](const QString& text) {
        if (overview_page_)
            overview_page_->SetMediaInfoText(text);
    });
}

void MainWindow::ShowPageById(const QString& page_id) {
    if (!content_stack_)
        return;
    for (int i = 0; i < content_stack_->count(); ++i) {
        if (content_stack_->widget(i)->property("pageId").toString() != page_id)
            continue;
        content_stack_->setCurrentIndex(i);
        // 同步侧栏选中：行号因分组标题与 stack 下标错位，按 UserRole 反查
        ui::SelectSidebarRowForStackIndex(sidebar_, i);
        // 跳转也是一次换页：同样按目标页重新分配空间（诊断页要的是分析区高度）
        ApplyLayoutForPage(page_id);
        return;
    }
    qWarning() << "跳转目标页面不存在:" << page_id;
}

void MainWindow::ApplyLayoutForPage(const QString& page_id) {
    if (!layout_auto_ready_ || !player_panel_ || page_id.isEmpty())
        return;
    const ui::WindowLayoutPreset preferred = ui::PreferredLayoutForPage(page_id);
    const ui::WindowLayoutPreset current = ToWindowPreset(player_panel_->layoutPreset());
    if (!ui::ShouldAutoApplyLayout(current, preferred))
        return;
    // persist=false：自动分配不写 QSettings，用户显式选过的布局仍是下次启动的默认值
    player_panel_->ApplyLayoutPreset(ToPlayerPreset(preferred), /*persist=*/false);
}

void MainWindow::ApplyLayoutPresetFromUi(ui::WindowLayoutPreset preset) {
    if (!player_panel_)
        return;
    // 用户显式选择：落盘（与自动分配区分开）
    player_panel_->ApplyLayoutPreset(ToPlayerPreset(preset), /*persist=*/true);
    SyncLayoutSegments(preset);
}

void MainWindow::SyncLayoutSegments(ui::WindowLayoutPreset preset) {
    const struct {
        QPushButton* button;
        ui::WindowLayoutPreset preset;
    } segments[] = {
        {layout_monitor_button_, ui::WindowLayoutPreset::Monitor},
        {layout_analysis_button_, ui::WindowLayoutPreset::Analysis},
        {layout_sidebyside_button_, ui::WindowLayoutPreset::SideBySide},
    };
    for (const auto& segment : segments) {
        if (!segment.button)
            continue;
        // 不要 blockSignals：互斥组的内部记账靠按钮的 toggled 信号维护，
        // 屏蔽掉会让"当前选中项"变陈旧，之后再点别的按钮会留下两个同时按下的段。
        // 这里也不怕回环：组上连的是 idClicked（只由用户点击发出），setChecked 不会触发它。
        segment.button->setChecked(segment.preset == preset);
    }
}

void MainWindow::RefreshScanTaskBar() {
    if (!scan_task_bar_ || !analysis_panel_)
        return;
    const bool running = analysis_panel_->IsScanRunning();
    if (!running) {
        scan_progress_percent_ = 0.0;
        scan_progress_stage_.clear();
        scan_task_bar_->SetScanState(false, 0.0, QString());
    } else {
        scan_task_bar_->SetScanState(true, scan_progress_percent_, scan_progress_stage_);
    }
    // 条的出现/消失改变可用高度：立刻重算最小尺寸，避免窗口比内容矮一截
    UpdateMinimumWindowSize();
}

void MainWindow::RefreshOverviewAnalysis() {
    if (!overview_page_ || !analysis_panel_)
        return;

    // 本函数只做两件事：把 AnalysisPanel 的只读快照抄进 Input，把算好的摘要交给首页。
    // 「什么算失败」「异常按什么顺序取前几条」都在 ui::BuildOverviewAnalysisSummary 里
    // （ui/main_window/overview_analysis.h），那里有单测守着。
    ui::OverviewAnalysisInput input;
    input.has_file = overview_page_->HasFile();
    input.scan_running = analysis_panel_->IsScanRunning();
    input.error = analysis_panel_->DiagnosticsError();
    input.has_result = analysis_panel_->HasDiagnosticsResult();
    // 报告的引用只在本次调用里借用：DiagnosticsReport() 返回的是面板手上那份，
    // 下一次扫描落地会被覆盖，所以组装函数内部一律拷值、不留指针。
    const model::QcReport* report = input.has_result ? &analysis_panel_->DiagnosticsReport() : nullptr;
    input.report = report;

    overview_page_->SetAnalysisSummary(ui::BuildOverviewAnalysisSummary(input));
}

void MainWindow::UpdateNavigationBadges() {
    if (!sidebar_ || !content_stack_ || !analysis_panel_)
        return;

    // 徽标按 pageId 归集（AnalysisPanel::PageBadges），侧栏 item 手上只有 stack 下标，
    // 反查一次 content_stack_ 把下标映回 pageId —— 那段 Qt 侧的读写在
    // ui::ApplySidebarBadges 里，这里只把 AnalysisPanel 的徽标结构翻译成它的入参。
    const QMap<QString, AnalysisPanel::PageBadgeInfo> badges = analysis_panel_->PageBadges();
    ui::ApplySidebarBadges(sidebar_, content_stack_, [&badges](const QString& page_id) {
        const AnalysisPanel::PageBadgeInfo info = badges.value(page_id);
        ui::SidebarBadge badge;
        badge.count = info.issue_count;
        badge.level = info.level;
        badge.scanning = info.scanning;
        return badge;
    });
}

void MainWindow::OnOpenFile() {
    QString filename = QFileDialog::getOpenFileName(this, tr("打开媒体文件"), "", BuildMediaFileFilter());
    if (filename.isEmpty()) {
        return;
    }
    OpenMedia(filename, true);
}

void MainWindow::OnOpenImageSequence() {
    if (!open_session_) {
        return;
    }
    // 起始目录沿用当前文件所在目录：抽帧输出通常就在它旁边（out/ 之类）。
    QString start_dir;
    const QString current = open_session_->current_media_url();
    if (!current.isEmpty()) {
        start_dir = QFileInfo(current).absolutePath();
    }
    const QString folder = QFileDialog::getExistingDirectory(this, tr("选择图片序列所在目录"), start_dir);
    if (folder.isEmpty()) {
        statusBar()->showMessage(tr("已取消打开图片序列"), 3000);
        return;
    }
    bool ok = false;
    // 默认 25fps 与抽帧导出的默认帧率一致；上限 120 只是防止手滑输入天文数字把
    // 定时器压成 0ms（1fps 下限保证看得清每张）。
    const int fps = QInputDialog::getInt(this, tr("图片序列帧率"), tr("每秒播放多少张（1-120）："), 25, 1, 120, 1, &ok);
    if (!ok) {
        statusBar()->showMessage(tr("已取消打开图片序列"), 3000);
        return;
    }
    if (!open_session_->OpenImageSequence(folder, fps)) {
        statusBar()->showMessage(tr("无法打开图片序列: %1").arg(folder), 8000);
    }
}

void MainWindow::OnOpenURL() {
    bool ok;
    QString url = QInputDialog::getText(this, tr("打开URL"), tr("输入流媒体URL:"), QLineEdit::Normal, "rtmp://", &ok);

    if (ok && !url.isEmpty()) {
        OpenMedia(url, true);
    }
}

void MainWindow::OnShowFormatSupport() {
    // 清单是现场从本进程链接的 FFmpeg 库枚举出来的，每次打开都重问一遍 ——
    // 换过 FFmpeg 构建（或用户换了一台机器）时不会显示过时的答案。
    FormatSupportDialog dialog(this);
    dialog.exec();
}

bool MainWindow::OpenMedia(const QString& source, bool autoplay) {
    // 分派 / 换媒体复位 / 异步收尾全在 OpenSessionController 里:
    // 本窗口只保留"入口"这一个职责 (命令行参数与菜单都走这里)。
    if (!open_session_) {
        return false;
    }
    return open_session_->Open(source, autoplay);
}

bool MainWindow::PromptForRawKind(const QString& source, RawOpenChoice& choice) {
    QMessageBox box(this);
    box.setWindowTitle(tr("打开 .raw 文件"));
    box.setText(tr("无法从扩展名判断该文件的内容类型。"));
    box.setInformativeText(tr("%1\n\n按原始像素序列打开需要文件确有像素数据；裸 PCM 音频则需再指定采样格式。")
                               .arg(QFileInfo(source).fileName()));
    QPushButton* image_button = box.addButton(tr("原始像素序列"), QMessageBox::AcceptRole);
    QPushButton* pcm_button = box.addButton(tr("裸 PCM 音频"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(image_button);
    box.exec();

    if (box.clickedButton() == pcm_button) {
        choice = RawOpenChoice::Pcm;
        return true;
    }
    if (box.clickedButton() == image_button) {
        choice = RawOpenChoice::RawImage;
        return true;
    }
    return false;
}

bool MainWindow::PromptForPcmSettings(QString& demuxer_name, int& sample_rate, int& channels) {
    // 格式表在 core/player/RawPcmFormats（唯一事实源）: 这里再抄一份就会漂移 ——
    // 以前抄的是 FFmpeg 的*编码器*名 "pcm_s16le"，av_find_input_format 找不到，
    // 于是裸 PCM 一次都没能打开过。
    const auto& formats = player::RawPcmFormatOptions();

    QStringList labels;
    for (const auto& format : formats) {
        labels << QString::fromLatin1(format.label);
    }

    bool ok = false;
    const QString selected = QInputDialog::getItem(this, tr("PCM 参数"), tr("采样格式:"), labels, 0, false, &ok);
    if (!ok || selected.isEmpty()) {
        return false;
    }

    for (const auto& format : formats) {
        if (selected == QString::fromLatin1(format.label)) {
            demuxer_name = QString::fromLatin1(format.demuxer);
            break;
        }
    }
    if (demuxer_name.isEmpty()) {
        return false;
    }

    sample_rate = QInputDialog::getInt(this, tr("PCM 参数"), tr("采样率 (Hz):"), sample_rate, 8000, 384000, 1000, &ok);
    if (!ok) {
        return false;
    }

    channels = QInputDialog::getInt(this, tr("PCM 参数"), tr("声道数:"), channels, 1, 8, 1, &ok);
    if (!ok) {
        return false;
    }

    return true;
}

void MainWindow::closeEvent(QCloseEvent* event) {
    // FFmpeg 工作台在跑转码时，直接关窗只会走到执行器的析构（kill），产出缺 moov box。
    // 这里拦一道，让页面自己问清楚并同步停干净；用户取消就整个不关。
    if (ffmpeg_panel_ != nullptr && !ffmpeg_panel_->ConfirmShutdown()) {
        event->ignore();
        return;
    }
    // 格式转换页同理：正在写 moov 的时候关窗，产物会变成打不开的文件。
    if (conversion_panel_ != nullptr && !conversion_panel_->ConfirmShutdown()) {
        event->ignore();
        return;
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::OnExit() {
    close();
}

} // namespace ui
} // namespace videoeye
