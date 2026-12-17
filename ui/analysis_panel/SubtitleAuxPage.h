#pragma once

// 字幕 / 时码 / 辅助数据页：字幕 cue、SMPTE 时码、章节、SCTE-35、metadata。
//
// 从 AnalysisPanel 拆出来的独立页面组件。数据全部来自「诊断与报告」那一次全文件
// 扫描（AnalysisResult 的 subtitle / timecode / aux_data），本页不再单独发起
// demux —— 字幕包本来就在同一次 demux 里过了一遍，重复扫一遍纯属浪费 I/O。

#include <QString>
#include <QWidget>

#include <QCheckBox>
#include <QComboBox>
#include <QHash>
#include <QLabel>
#include <QPushButton>
#include <QTabWidget>
#include <QTableView>
#include <QTableWidget>

#include <memory>

#include "core/domain/model/AnalysisOptions.h"
#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/QcRule.h"
#include "ui/analysis_panel/RecordTableModel.h"
#include "ui/analysis_panel/ScanClient.h"
#include "ui/charts/MetricChartWidget.h"

namespace videoeye {
namespace ui {

class SubtitleAuxPage : public QWidget, public ScanClient {
    Q_OBJECT

public:
    explicit SubtitleAuxPage(QWidget* parent = nullptr);

    // 扫描结束后由面板喂结果并整体刷新（顺带把起始时码冒泡给播放器）。
    // 传共享只读快照：与 facade / 其它页共用同一份，页面不再整份拷贝 AnalysisResult。
    void SetResult(std::shared_ptr<const model::AnalysisResult> result);

    // ScanClient：本页与码率/音频/HDR 共用诊断页发起的那次全文件扫描，
    // 扫描中「开始分析」按钮跟着禁用，终态一起复位。
    void SetScanActive(bool active) override;
    // 换文件时作废上一文件的字幕 / 时码 / 章节 / SCTE-35 / metadata
    void ClearResult() override;
    bool IsScanActive() const {
        return scan_active_;
    }

    // 字幕阈值以「规则与阈值」页那张可编辑规则表为准，扫描前同步一次，
    // 避免选项与规则两处阈值各说各话。
    void ApplyRuleThresholds(const std::vector<model::QcRule>& rules, videoeye::SubtitleOptions& options) const;

signals:
    void ScanRequested();
    // 与码率 / 音频 / HDR 页一致：扫描中可以中止共用那一次全文件扫描。
    void CancelRequested();
    // 全文件扫描拿到素材自带起始时码（tmcd 轨 / metadata timecode tag）时发出，
    // 由 AnalysisPanel 转给 MainWindow，让播放器时间轴旁显示真实 SMPTE 时码。
    void StartTimecodeReady(const QString& timecode, double fps);
    // 双击 cue 行（或选中后按回车）跳转到该 cue 的开始时间
    void SeekRequested(double seconds);

private:
    // cue 表的行：只存指向结果里 cue 的指针。单元格文本在 data() 里现算，
    // 内存只跟 cue 条数走 —— 几万条 cue 时不再每格一个 QTableWidgetItem。
    struct CueRow {
        const model::SubtitleCue* cue = nullptr;
    };

    void SetupUi();
    void OnStartAnalysis();
    void OnCancelAnalysis();
    void OnSubtitleStreamChanged(int index);
    // 汇总 + 6 张表 + SCTE-35 标记图 一次刷新（SetResult 进来时调）
    void RefreshUi();
    void UpdateSummary();
    void RebuildSubtitleStreamTable();
    void RebuildSubtitleCueTable();
    void RebuildTimecodeTable();
    void RebuildChapterTable();
    void RebuildAuxStreamTable();
    void RebuildScte35Table();
    void RebuildMetadataTable();
    void UpdateScte35MarkerChart();
    void OnCueRowActivated(const QModelIndex& index);
    // 该 cue 挂了哪些问题（"、" 连接）；没有问题时返回空串。
    QString CueProblemText(const model::SubtitleCue& cue) const;
    void OnExportSubtitleCsv();
    void OnExportTimecodeCsv();
    void OnExportScte35Csv();
    void OnExportMetadataCsv();
    void OnExportIssueCsv();
    // 当前 cue 表要展示的流（-1 = 全部字幕流）
    int CurrentSubtitleStreamIndex() const;

    // 非空默认值（一份空结果）：刷新路径在 SetResult 之前也会解引用它。
    std::shared_ptr<const model::AnalysisResult> result_ = std::make_shared<const model::AnalysisResult>();
    bool scan_active_ = false;
    // cue 表的列宽只按本次结果量一次：每丢一行都 resizeColumnsToContents 是
    // O(行数) 的全文宽度计算，几万条 cue 时切换流过滤器会明显卡顿。
    bool cue_columns_sized_ = false;

    QLabel* summary_label_ = nullptr;
    QPushButton* start_button_ = nullptr;
    QPushButton* cancel_button_ = nullptr;
    QTabWidget* sub_tabs_ = nullptr;
    QComboBox* stream_combo_ = nullptr;
    QCheckBox* issues_only_check_ = nullptr;
    QTableWidget* stream_table_ = nullptr;
    // cue 表是唯一随素材增长的大表（一条 cue 一行，长片可达数万条）：
    // 走 model/view，过滤切换只改可见行，不再逐格建 QTableWidgetItem。
    QTableView* cue_table_ = nullptr;
    RecordTableModel<CueRow>* cue_model_ = nullptr;
    // 问题按 cue 归拢：key = (流号 << 32) | cue 序号。
    QHash<qint64, QString> cue_issue_names_;
    QTableWidget* timecode_table_ = nullptr;
    QTableWidget* chapter_table_ = nullptr;
    QTableWidget* aux_stream_table_ = nullptr;
    QTableWidget* scte35_table_ = nullptr;
    QTableWidget* metadata_table_ = nullptr;
    MetricChartWidget* scte35_marker_chart_ = nullptr;
    ChartSeries* scte35_marker_series_ = nullptr;
    ChartAxis* scte35_marker_axis_x_ = nullptr;
    ChartAxis* scte35_marker_axis_y_ = nullptr;
};

} // namespace ui
} // namespace videoeye
