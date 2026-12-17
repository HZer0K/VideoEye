#pragma once

#include <QCheckBox>
#include <QLabel>
#include <QPushButton>
#include <QString>
#include <QTabWidget>
#include <QTableView>
#include <QWidget>
#include <deque>
#include <functional>
#include <vector>

#include "core/domain/model/AnalysisEvent.h"
#include "core/domain/model/SyncSample.h"
#include "core/domain/model/TimelineEvent.h"
#include "ui/analysis_panel/AggregateFeatureToggle.h"
#include "ui/analysis_panel/RecordTableModel.h"
#include "ui/charts/MetricChartWidget.h"

namespace videoeye {
namespace ui {

/// 事件 / 同步 / 时间轴三张分析页的聚合视图（"事件与时间轴"页）。
///
/// 从 AnalysisPanel 拆出：这三张表连同它们的流概览/曲线/CSV 导出/批量刷新
/// 自成一体、只依赖本视图内的控件与数据，不涉及码流分析页。
/// 拆出后 AnalysisPanel 通过同名的公开方法（薄转发）继续对外提供原信号槽，
/// MainWindow 的连接无需改动。
class EventTimelineView : public QWidget {
    Q_OBJECT

public:
    explicit EventTimelineView(QWidget* parent = nullptr);
    ~EventTimelineView();

    // 功能开关的读写钩子由 AnalysisPanel 注入（视图不持有 feature_enabled_ 映射）。
    // feature 用本视图内部的 0/1/2 编号（Event/Sync/Timeline），由调用方映射到
    // AnalysisPanel::AnalysisFeature。
    //
    // 页头只有一个「启用分析」聚合开关（三项全开 / 全关 / 半选），三个子页不再各挂
    // 一个同名勾选框 —— 以前同页出现 3 个「启用分析」，而其它页的开关都在页头。
    // 注入后会立即按钩子的真实状态回写该勾选框（控件建得比钩子早）。
    void SetFeatureHooks(std::function<bool(int)> is_enabled, std::function<void(int, bool)> set_enabled);

    // 同步样本的消费方由 AnalysisPanel 统一分发：本视图负责同步表/曲线，
    // 诊断页负责音视频偏移曲线。本视图不持诊断页指针，也不做信号中继
    // —— 页面间直接互相引用或经视图转发都会让两者难以单独构造/单独测试。

    // 以下方法由 AnalysisPanel 的同名槽薄转发（保持对外接口不变）。
    void ResetAnalysisEventList();
    void AppendAnalysisEvent(const model::AnalysisEvent& event_info);
    void ResetSyncSampleList();
    void AppendSyncSample(const model::SyncSample& sample);
    void ResetTimelineEventList();
    void AppendTimelineEvent(const model::TimelineEvent& event);

    // 批量刷新（由 AnalysisPanel 的 FlushPendingUiUpdates 统一触发，已在外层
    // 做过 isVisible 门控，这里不再重复判断）。
    void FlushPendingUiUpdates();

signals:
    // 双击行跳转播放位置（事件用其时间戳；同步样本用音频时间戳）。
    void SeekRequested(double seconds);

private:
    // 内部数据记录（原 AnalysisPanel 的同名结构体，移入本视图）。
    // 必须先于下面用到它们的方法声明。
    struct AnalysisEventRecord {
        int index = 0;
        model::AnalysisEventSeverity severity = model::AnalysisEventSeverity::Info;
        QString type;
        int stream_index = -1;
        qint64 pts = 0;
        double timestamp_seconds = 0.0;
        QString summary;
        QString detail;
    };

    struct SyncSampleRecord {
        int index = 0;
        double audio_timestamp_seconds = 0.0;
        double video_timestamp_seconds = 0.0;
        double diff_ms = 0.0;
        bool audio_anchor = false;
    };

    struct TimelineEventRecord {
        int index = 0;
        model::TimelineEventCategory category = model::TimelineEventCategory::Event;
        double timestamp_seconds = 0.0;
        QString label;
        QString detail;
    };

    enum class ViewFeature { Event = 0, Sync = 1, Timeline = 2 };

    // 分类枚举 -> 显示文本（"事件"/"视频关键帧"/"音频采样"）。
    // 表格、CSV 与摘要统一走这里；分类判断只比较枚举，不再比较翻译文本。
    static QString CategoryDisplayName(model::TimelineEventCategory category);

    // 级别枚举 -> 显示文本（"错误"/"警告"/"信息"）。
    // 统计只比较枚举，显示文本仅用于表格/CSV，避免语言切换后统计错档。
    static QString SeverityDisplayName(model::AnalysisEventSeverity severity);

    // 列表被上限裁剪后的提示后缀；未裁剪时返回空串（摘要文本保持原样）。
    static QString TrimNote(bool trimmed, int max_count);

    // 建页（取代 AnalysisPanel::SetupEventAnalysisTab 内部的三段 Setup）
    void SetupEventTab();
    void SetupSyncTab();
    void SetupTimelineTab();

    void UpdateEventSummary();
    void UpdateSyncSummary();
    void UpdateTimelineSummary();

    void OnExportEventCsv();
    void OnExportSyncCsv();
    void OnExportTimelineCsv();

    void UpdateSyncChart();
    void UpdateTimelineChart();

    void FlushPendingEventTableUpdates();
    void FlushPendingSyncTableUpdates();
    void FlushPendingTimelineTableUpdates();

    // 视图持有 AnalysisPanel 注入的钩子
    std::function<bool(int)> is_enabled_;
    std::function<void(int, bool)> set_enabled_;

    // 页面容器
    QTabWidget* event_analysis_sub_tabs_ = nullptr;
    QWidget* event_tab_ = nullptr;
    QWidget* sync_tab_ = nullptr;
    QWidget* timeline_tab_ = nullptr;

    // 事件页控件：表是 QTableView + RecordTableModel（记录住在模型里，单元格文本
    // 由 data() 现算），不再为每条记录乘上 8 个 QTableWidgetItem。
    QLabel* event_summary_label_ = nullptr;
    QTableView* event_table_ = nullptr;
    RecordTableModel<AnalysisEventRecord>* event_model_ = nullptr;

    // 同步页控件
    QLabel* sync_summary_label_ = nullptr;
    MetricChartWidget* sync_chart_ = nullptr;
    QTableView* sync_table_ = nullptr;
    RecordTableModel<SyncSampleRecord>* sync_model_ = nullptr;

    // 时间轴页控件
    QLabel* timeline_summary_label_ = nullptr;
    MetricChartWidget* timeline_chart_ = nullptr;
    QTableView* timeline_table_ = nullptr;
    RecordTableModel<TimelineEventRecord>* timeline_model_ = nullptr;

    // 三个"启用分析"勾选框已收敛成页头一个聚合开关。必须留成员：
    // SetFeatureHooks 注入钩子后要拿它把真实开关状态回写到界面，否则界面与实际
    // 行为不一致（评审 P1）。逐项采集开关不再暴露。
    AggregateFeatureToggle toggle_;

    // 曲线系列与坐标轴
    ChartSeries* sync_series_ = nullptr;
    ChartAxis* sync_axis_x_ = nullptr;
    ChartAxis* sync_axis_y_ = nullptr;
    ChartSeries* timeline_video_series_ = nullptr;
    ChartSeries* timeline_audio_series_ = nullptr;
    ChartSeries* timeline_event_series_ = nullptr;
    ChartAxis* timeline_axis_x_ = nullptr;
    ChartAxis* timeline_axis_y_ = nullptr;

    // 待提交记录：Append* 只入队并置脏，FlushPendingUiUpdates 时一次性交给模型
    // （一次 rowsInserted 通知一批，不再逐条 insertRow）。
    std::vector<AnalysisEventRecord> pending_event_records_;
    std::vector<SyncSampleRecord> pending_sync_records_;
    std::vector<TimelineEventRecord> pending_timeline_records_;

    // 脏标记（事件）
    bool event_table_dirty_ = false;
    bool event_summary_dirty_ = false;
    // 同步
    bool sync_table_dirty_ = false;
    bool sync_summary_dirty_ = false;
    std::deque<qreal> sync_chart_values_;
    // 时间轴
    bool timeline_table_dirty_ = false;
    bool timeline_summary_dirty_ = false;

    // 列表被上限裁剪的标记：摘要里明示"仅保留最近 N 条"，否则会被误读成分析漏了数据。
    bool event_records_trimmed_ = false;
    bool sync_records_trimmed_ = false;
    bool timeline_records_trimmed_ = false;

    // 同步样本的全时段累计：表格只保留最近 kMaxSyncRecords 条，摘要必须按全时段统计，
    // 否则长视频里"平均/最大偏移"会悄悄退化成"最近一分钟"。
    size_t sync_total_sample_count_ = 0;
    double sync_abs_sum_ms_ = 0.0;
    double sync_max_abs_ms_ = 0.0;
};

} // namespace ui
} // namespace videoeye
