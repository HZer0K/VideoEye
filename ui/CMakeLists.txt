# ============================================================
# ui 层：曲线 / 主题 / 报告页 / 分析页控件 / 界面主库
#
# 源清单按 CMake target 划分（目录归属 = 依赖边界）：
#   VideoEyeUiCharts          ui/charts          曲线控件（分析页与测试共用）
#   VideoEyeUiTheme           ui/theme           主题工具（调色板 / 字体 / QSS）
#   VideoEyeReportingPanel    ui/reporting_panel 「报告与批量 QC」页
#   VideoEyeUiAnalysisWidgets 4 个记录表 / 宏块控件
#   VideoEyeUiAnalysisPages   分析面板各页 / 码流页 / 流媒体页 / AnalysisFacade
#   VideoEyeUi                 其余 ui/*.cpp（入口 main.cpp 除外）
# ============================================================

file(GLOB_RECURSE UI_SOURCES CONFIGURE_DEPENDS "*.cpp")
file(GLOB UI_HEADERS CONFIGURE_DEPENDS "*.h")
# ui/charts 单独成一个 target（见下面 VideoEyeUiCharts）：
# MetricChartWidget 是十几个分析页共用的曲线底座，也是这些页的测试唯一需要
# 额外编进来的 Q_OBJECT 类。独立成库后，测试链库即可，不必每个目标各编一份。
file(GLOB_RECURSE CHART_SOURCES CONFIGURE_DEPENDS "charts/*.cpp" "charts/*.h")
# ui/theme 单独成一个 target（见下面 VideoEyeUiTheme）：
# AppTheme.cpp 有 600 行 QSS，三个组件测试各自把它编进 exe（连同 VideoEyeUi 一共 4 份）。
# 独立成库后只编一份，需要主题工具的测试链库即可。
file(GLOB_RECURSE THEME_SOURCES CONFIGURE_DEPENDS "theme/*.cpp" "theme/*.h")
# ui/reporting_panel 单独成一个 target（见下面 VideoEyeReportingPanel）。
#
# 它是 ui/ 里带后台线程的页面，单独成库后，只需要这一页的测试可以只链它，
# 不必把整个 UI 库拉进来。
file(GLOB_RECURSE REPORTING_PANEL_SOURCES CONFIGURE_DEPENDS
    "reporting_panel/*.cpp" "reporting_panel/*.h")
list(FILTER UI_SOURCES EXCLUDE REGEX "reporting_panel/")
# 曲线控件走 VideoEyeUiCharts，避免同一个 Q_OBJECT 类在两个 target 里各跑一次 AUTOMOC。
list(FILTER UI_SOURCES EXCLUDE REGEX "charts/")
# 主题工具走 VideoEyeUiTheme（Reason: 同一份 AppTheme.cpp 不该在 4 个 target 里各编一次）
list(FILTER UI_SOURCES EXCLUDE REGEX "theme/")
# 分析页的四张记录表 / 宏块控件走 VideoEyeUiAnalysisWidgets（见下面同名 target）：
# 它们只吃 Qt + domain + infrastructure，却被 VideoEyeUi 与 5 个组件测试各自编译，
# 同一份 .cpp（连同 moc）编了 6 遍。独立成库后只编一份，测试链库即可。
#
# 刻意只收这 4 个：FramePacketView / StreamOverviewView 分别依赖 FFmpeg 常量与
# VideoEyeReporting，收进来会让"只想测表格"的目标一并拖上分析/报告层。
file(GLOB_RECURSE ANALYSIS_WIDGET_SOURCES CONFIGURE_DEPENDS
    "analysis_panel/AudioFrameTableWidget.cpp" "analysis_panel/AudioFrameTableWidget.h"
    "analysis_panel/MacroblockView.cpp" "analysis_panel/MacroblockView.h"
    "analysis_panel/PacketTableWidget.cpp" "analysis_panel/PacketTableWidget.h"
    "analysis_panel/VideoFrameTableWidget.cpp" "analysis_panel/VideoFrameTableWidget.h")
list(FILTER UI_SOURCES EXCLUDE
    REGEX "analysis_panel/(AudioFrameTableWidget|MacroblockView|PacketTableWidget|VideoFrameTableWidget)\\.")
# 入口不属于 UI 库：主程序只编译 ui/app/main.cpp，其余 ui/*.cpp 进 VideoEyeUi。
list(FILTER UI_SOURCES EXCLUDE REGEX "app/main\\.cpp$")
# 分析页组件（ui/analysis_panel）、码流页、流媒体页与 AnalysisFacade 单独成一个
# target（见下面 VideoEyeUiAnalysisPages）：它们此前全在 VideoEyeUi 里，导致每个
# 页面组件测试只能手列 .cpp 重编（新增子视图忘了同步就是 LNK2019）。
# 独立成库后测试链库即可，页面源清单只在这一个 glob 里维护。
file(GLOB_RECURSE ANALYSIS_PANEL_SOURCES CONFIGURE_DEPENDS
    "analysis_panel/*.cpp" "analysis_panel/*.h"
    "bitstream_panel/*.cpp" "bitstream_panel/*.h"
    "streaming_panel/*.cpp" "streaming_panel/*.h"
    "AnalysisFacade.cpp" "AnalysisFacade.h")
# 四个记录表 / 宏块控件已在 VideoEyeUiAnalysisWidgets（见上面 ANALYSIS_WIDGET_SOURCES），
# 不要在新库里重复 AUTOMOC。
list(FILTER ANALYSIS_PANEL_SOURCES EXCLUDE
    REGEX "analysis_panel/(AudioFrameTableWidget|MacroblockView|PacketTableWidget|VideoFrameTableWidget)\\.")
list(FILTER UI_SOURCES EXCLUDE REGEX "analysis_panel/")
list(FILTER UI_SOURCES EXCLUDE REGEX "bitstream_panel/")
list(FILTER UI_SOURCES EXCLUDE REGEX "streaming_panel/")
list(FILTER UI_SOURCES EXCLUDE REGEX "AnalysisFacade\\.")
# AnalysisFacade.h 带 Q_OBJECT，moc 只能在新库里生成一份。
list(FILTER UI_HEADERS EXCLUDE REGEX "AnalysisFacade\\.h")

# ui/*.h 里有 Q_OBJECT：头文件和源文件都只挂给 VideoEyeUi，同一个类只会生成
# 一份 moc_*.cpp；主程序不再单独编译 UI 源/头，避免 LNK2005 与 ODR 违规。

# --- ui/charts: 曲线控件（分析页与测试共用）---
# 十几个测试目标此前各自把 MetricChartWidget.cpp 编进 exe —— 同一个 Q_OBJECT 类
# 在 16 个 target 里各跑一次 AUTOMOC（实现与 moc 都被重复编译）。独立成静态库后
# 只编一份，测试链库即可，链接期也只取用得到的那一份 moc。
# Qt6::Widgets 挂 PUBLIC: 公共头就是 QWidget 系。
videoeye_add_module(VideoEyeUiCharts ${CHART_SOURCES})
target_link_libraries(VideoEyeUiCharts PUBLIC Qt6::Widgets)

# --- ui/theme: 主题工具（调色板 / 字体 / QSS / formatTime）---
# AppTheme.cpp 是 600 行 QSS，三个组件测试此前各自把它编进 exe。独立成库后只编一份，
# 测试链库即可；它本身不依赖任何 core 层。
# Qt6::Gui 挂 PUBLIC: AppTheme.h 的公共接口就是 QColor / QFont / QString；
# Qt6::Widgets 只需 PRIVATE（applyDarkTheme() 里用 QApplication）。
videoeye_add_module(VideoEyeUiTheme ${THEME_SOURCES})
target_link_libraries(VideoEyeUiTheme
    PUBLIC Qt6::Gui
    PRIVATE Qt6::Widgets
)

# --- reporting panel: 「报告与批量 QC」页 ---
# ui/ 其余部分现在统一进 VideoEyeUi；这一页仍保持独立 target，让只测它的目标
# 可以少链一整层 UI。它本身带后台线程，独立成库也便于单独验证线程语义。
videoeye_add_module(VideoEyeReportingPanel ${REPORTING_PANEL_SOURCES})
# Qt6::Widgets 挂 PUBLIC: 这个库就是为了"被主程序与测试各自 include
# ReportingPanel.h"而拆出来的，而 ReportingPanel.h 本身就是 QWidget 系
# （QCheckBox / QTableWidget 等 14 个 Qt 头）。挂 PRIVATE 的话，链它的目标
# 编译这一页时直接找不到 Qt 的 include 目录。
# VideoEyeQc 挂 PUBLIC: ReportingPanel.h 的公共接口直接暴露 qc::QcProfile /
# qc::QcRunResult（成员与私有方法签名），include 这个头的目标必须能看见 core/qc
# 的类型。挂在 PRIVATE 只是靠静态库的 link 传播"看起来能编"，与"公共头依赖必须
# 从 PUBLIC 边透出"的规则不一致（audit_link_visibility.py 只校验 Qt / FFmpeg
# 这类系统依赖，模块间的这条边不归它管）。
target_link_libraries(VideoEyeReportingPanel
    PUBLIC Qt6::Widgets
           VideoEyeQc
    PRIVATE VideoEyeReporting
            VideoEyeInfrastructure
)

# --- ui/analysis_panel 记录表 / 宏块控件（VideoEyeUi 与组件测试共用）---
# 这 4 个控件此前由 VideoEyeUi 与 5 个测试目标各自编一份 .cpp + moc。独立成库后
# 只编一份：VideoEyeUi 与测试都链它，AUTOMOC 也只在它这里跑。
# Qt6::Widgets 挂 PUBLIC: 公共头就是 QWidget 系；domain / infrastructure 也是
# 公共头依赖（PacketTableWidget.h -> PacketInfo.h，RecordTableModel.h -> PerfMetrics.h）。
videoeye_add_module(VideoEyeUiAnalysisWidgets ${ANALYSIS_WIDGET_SOURCES})
target_link_libraries(VideoEyeUiAnalysisWidgets
    PUBLIC VideoEyeDomain
           VideoEyeInfrastructure
           Qt6::Widgets
    # 两个表格的 .cpp 只取 AV_PICTURE_TYPE_* / AV_PKT_FLAG_* / AVMEDIA_TYPE_* 这类
    # 编译期常量、不调用 avcodec 函数，所以挂 PRIVATE 就够了；链它的测试不必
    # 自己再声明 FFmpeg 依赖（以前正是为此在测试里手写 include 目录注释）。
    # AnalysisPageSupport.h（图表批量提交）只在 .cpp 里用 —— 同样 PRIVATE。
    PRIVATE VideoEyeUiCharts
            FFmpeg::avcodec
)

# --- ui/analysis pages: 分析面板各页 / 码流页 / 流媒体页（与 VideoEye 主库分开）---
# 这一层是"页面组件 + 建页工厂 + AnalysisFacade"，不含主窗口与播放器。单独成库
# 之后，页面组件测试链库即可，不必再手列 .cpp；新增一个子视图也不会因为测试
# CMake 没同步而在链接期报 LNK2019（ARCHITECTURE §5.3 记录的历史坑）。
#
# PUBLIC 边只放**公共头直接需要**的模块：页面头 include Qt Widgets、domain 结果
# 类型与图表控件（MetricChartWidget）。工厂头已经改成前向声明各页类型，页面头也
# 不再 include ReportingPanel.h / 记录表控件头 —— 这两块只在 .cpp 里用，挂 PRIVATE
# 即可（PRIVATE 依赖仍以 LINK_ONLY 形式传播链接，测试链本库不会缺符号）。
videoeye_add_module(VideoEyeUiAnalysisPages ${ANALYSIS_PANEL_SOURCES})
# ui 内部子目录 include（"analysis_panel/..."）与 VideoEyeUi 保持同一套。
target_include_directories(VideoEyeUiAnalysisPages PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(VideoEyeUiAnalysisPages
    PUBLIC Qt6::Widgets
           VideoEyeDomain
           VideoEyeUiCharts
    PRIVATE VideoEyeReportingPanel
            VideoEyeUiAnalysisWidgets
            VideoEyeAnalysis
            VideoEyeQc
            VideoEyeQcRules
            VideoEyeReporting
            VideoEyeMedia
            VideoEyeInfrastructure
            VideoEyeUiTheme
            # FramePacketView.cpp 只取 AV_PICTURE_TYPE_* 等编译期常量
            FFmpeg::avcodec
)
# AnalysisFacade.cpp 用 QtAnalysisController（core/qt）。
if(TARGET VideoEyeQtAdapters)
    target_link_libraries(VideoEyeUiAnalysisPages PRIVATE VideoEyeQtAdapters)
endif()

# --- ui: 主程序界面层 ---
# 所有 ui/*.cpp（入口除外）编成一个静态库，主程序只保留 ui/app/main.cpp。
# 好处: UI 组件测试链同一份实现，不必再把整层源码编进测试 exe；同一个 Q_OBJECT
# 类只在一个 target 里跑 AUTOMOC，ODR / LNK2005 从结构上消失。
videoeye_add_module(VideoEyeUi ${UI_SOURCES} ${UI_HEADERS})
# ui 内部有按子目录写的 include（"main_window/MainWindow.h" 等），测试也要
# include 这些头，所以 ui/ 挂 PUBLIC。
target_include_directories(VideoEyeUi PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)
# Qt6::Widgets 挂 PUBLIC: 公共头就是 QWidget 系。
# FFmpeg 挂 PRIVATE: UI 公共头只出现 player::MediaPlayer*（MediaPlayerFwd.h），
# 不再 include MediaPlayer.h；需要 FFmpeg 的只是 .cpp 的编译，PRIVATE 已足够。
# core 模块挂 PRIVATE: UI 库不对外提供它们的 API；主程序与测试各自显式链
# 需要的模块，避免把 VideoEyeUi 变成第二个"全部 PUBLIC"的聚合层。
target_link_libraries(VideoEyeUi
    PUBLIC Qt6::Widgets
    PRIVATE FFmpeg::avcodec
            FFmpeg::avformat
            FFmpeg::avutil
            FFmpeg::swscale
            FFmpeg::swresample
            VideoEyePlayback
            VideoEyeExporter
            VideoEyeReporting
            VideoEyeRepair
            VideoEyeQc
            VideoEyeUiCharts
            VideoEyeUiTheme
            VideoEyeUiAnalysisWidgets
            VideoEyeUiAnalysisPages
            VideoEyeReportingPanel
            VideoEyeFfmpegTools
            VideoEyeAnalysis
            VideoEyeMedia
            VideoEyeDomain
            VideoEyeInfrastructure
)
if(TARGET VideoEyeQtAdapters)
    target_link_libraries(VideoEyeUi PRIVATE VideoEyeQtAdapters)
endif()
