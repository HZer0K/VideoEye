#include "ui/analysis_panel/SubtitleAuxPage.h"

#include <QAbstractItemView>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QKeySequence>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QShortcut>
#include <QStringList>
#include <QTextStream>
#include <QVBoxLayout>

#include "infrastructure/logging/ScopedTimer.h"
#include "ui/analysis_panel/AnalysisPageSupport.h"

#include "core/domain/model/AuxiliaryDataInfo.h"
#include "core/domain/model/QcReport.h"
#include "core/domain/model/QcRule.h"
#include "core/domain/model/SubtitleCueInfo.h"
#include "core/domain/model/TimecodeInfo.h"

#include <QColor>
#include <QSignalBlocker>

#include <utility>

namespace videoeye {
namespace ui {

SubtitleAuxPage::SubtitleAuxPage(QWidget* parent) : QWidget(parent) {
    SetupUi();
}

// ============================================================
// 字幕 / 时码 / 辅助数据页（功能 9）
//
// 数据全部来自「诊断与报告」那一次全文件扫描（AnalysisResult 的 subtitle /
// timecode / aux_data），这一页不再单独发起 demux —— 字幕包本来就在同一次
// demux 里过了一遍，重复扫一遍纯属浪费 I/O。
// ============================================================

namespace {

// 统一建表: 列宽策略 / 选择行为 / 表头字号在本面板各页保持一致
QTableWidget* MakeAuxTable(const QStringList& headers, QWidget* parent) {
    QTableWidget* table = new QTableWidget(parent);
    table->setColumnCount(headers.size());
    table->setHorizontalHeaderLabels(headers);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->horizontalHeader()->setStretchLastSection(true);
    return table;
}

// model/view 版的同款外观：大表（字幕 cue）用，列定义由 RecordTableModel 提供。
QTableView* MakeAuxView(QWidget* parent) {
    QTableView* view = new QTableView(parent);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setAlternatingRowColors(true);
    view->verticalHeader()->setVisible(false);
    view->horizontalHeader()->setStretchLastSection(true);
    return view;
}

// CSV 字段转义（与导出报告其它页保持一致：含分隔符/引号/换行才加引号）
QString AuxCsvField(const QString& text) {
    if (text.contains(',') || text.contains('"') || text.contains('\n')) {
        QString out = text;
        out.replace('"', QStringLiteral("\"\""));
        return QLatin1Char('"') + out + QLatin1Char('"');
    }
    return text;
}

QString AuxSecondsText(double seconds) {
    if (seconds < 0.0)
        return QStringLiteral("-");
    return QString::number(seconds, 'f', 3);
}

// cue 级问题索引：key = (流号 << 32) | cue 序号。
//
// 原来重建 cue 表与导出 cue CSV 都是「每条 cue 再扫一遍全部问题」的 O(N×M)：
// 长片 cue 数千条、问题上千条时，切一次流过滤器就要跑几百万次比较，
// 而且每次比较还在拼 QString。这里先把问题按 cue 归拢一次。
// 流级问题（cue_index < 0）没有 cue 行可挂，不进索引 —— 它们由汇总、
// 流表「已解析」列与「问题清单 CSV」体现。
struct CueIssueText {
    QStringList names;
    QStringList codes;
};

qint64 CueIssueKey(int stream_index, int cue_index) {
    return (static_cast<qint64>(stream_index) << 32) | static_cast<qint64>(static_cast<quint32>(cue_index));
}

QHash<qint64, CueIssueText> BuildCueIssueIndex(const std::vector<model::SubtitleIssue>& issues) {
    QHash<qint64, CueIssueText> index;
    index.reserve(static_cast<int>(issues.size()));
    for (const model::SubtitleIssue& issue : issues) {
        if (issue.IsStreamLevel())
            continue;
        CueIssueText& entry = index[CueIssueKey(issue.stream_index, issue.cue_index)];
        entry.names << QString::fromStdString(model::ToString(issue.type));
        entry.codes << QString::fromUtf8(model::SubtitleIssueCode(issue.type));
    }
    return index;
}

} // namespace

void SubtitleAuxPage::SetupUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 2, 4, 4);
    layout->setSpacing(4);

    // 顶部: 标题行（标题 + 开始分析），摘要与明细各占一整行
    // 原先把长摘要和按钮放在同一行，窄窗时摘要被挤窄提前折行，和按钮一起读成一片。
    {
        QWidget* title_row = new QWidget(this);
        QHBoxLayout* tl = new QHBoxLayout(title_row);
        tl->setContentsMargins(0, 0, 0, 0);
        QLabel* title = new QLabel(tr("字幕与辅助"), title_row);
        title->setObjectName(QStringLiteral("PageTitle"));
        tl->addWidget(title);
        tl->addStretch();

        start_button_ = new QPushButton(tr("开始分析"), title_row);
        start_button_->setToolTip(
            tr("字幕 cue、时码轨、章节、SCTE-35 与 metadata 都来自同一次全文件 demux，不额外读一遍文件。"));
        connect(start_button_, &QPushButton::clicked, this, &SubtitleAuxPage::OnStartAnalysis);
        tl->addWidget(start_button_);

        // 「开始 / 取消」成对出现：全文件扫描可能跑很久，入口页必须能中止，
        // 否则用户只能等完或去切「诊断与报告」页。
        cancel_button_ = new QPushButton(tr("取消"), title_row);
        cancel_button_->setToolTip(tr("中止正在进行的全文件扫描（所有共用这次扫描的页一起停）"));
        cancel_button_->setEnabled(false);
        connect(cancel_button_, &QPushButton::clicked, this, &SubtitleAuxPage::OnCancelAnalysis);
        tl->addWidget(cancel_button_);

        // 页头唯一的「导出」入口：四个子页的 CSV 都收进这里
        tl->addWidget(MakeExportMenuButton(
            title_row, {{tr("字幕 cue CSV…"), [this]() { OnExportSubtitleCsv(); }, tr("导出字幕流与 cue 明细")},
                        {tr("时码与章节 CSV…"), [this]() { OnExportTimecodeCsv(); }, tr("导出时码轨参数与章节列表")},
                        {tr("SCTE-35 CSV…"), [this]() { OnExportScte35Csv(); }, tr("导出 SCTE-35 splice 标记")},
                        {tr("metadata CSV…"), [this]() { OnExportMetadataCsv(); }, tr("导出容器 / 流级 metadata")},
                        {tr("问题清单 CSV…"), [this]() { OnExportIssueCsv(); },
                         tr("导出全部字幕问题（含 cue 级与流级，流级无时间码）")}}));
        layout->addWidget(title_row);

        summary_label_ = new QLabel(
            tr("未分析：点「开始分析」对当前文件做一次全文件扫描（与「诊断与报告」共用同一次扫描结果）。"), this);
        summary_label_->setObjectName(QStringLiteral("HintLabel"));
        summary_label_->setWordWrap(true);
        layout->addWidget(summary_label_);
    }

    sub_tabs_ = new QTabWidget(this);
    layout->addWidget(sub_tabs_, 1);

    // ---------- 子页 1: 字幕 ----------
    {
        QWidget* page = new QWidget();
        QVBoxLayout* pl = new QVBoxLayout(page);
        pl->setContentsMargins(2, 2, 2, 2);
        pl->setSpacing(4);

        QWidget* filter_row = new QWidget(page);
        QHBoxLayout* fl = new QHBoxLayout(filter_row);
        fl->setContentsMargins(0, 0, 0, 0);
        fl->setSpacing(8);
        QLabel* stream_field = new QLabel(tr("字幕流:"), filter_row);
        stream_field->setObjectName(QStringLiteral("FieldLabel"));
        fl->addWidget(stream_field);
        stream_combo_ = new QComboBox(filter_row);
        stream_combo_->setMinimumWidth(220);
        connect(stream_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                &SubtitleAuxPage::OnSubtitleStreamChanged);
        fl->addWidget(stream_combo_);

        issues_only_check_ = new QCheckBox(tr("只看有问题的"), filter_row);
        connect(issues_only_check_, &QCheckBox::toggled, this, [this](bool) { RebuildSubtitleCueTable(); });
        fl->addWidget(issues_only_check_);

        fl->addStretch();
        pl->addWidget(filter_row);

        stream_table_ =
            MakeAuxTable({tr("流"), tr("编码"), tr("格式"), tr("承载"), tr("语言"), tr("handler"), tr("默认"),
                          tr("强制"), tr("听障"), tr("已解析"), tr("Cue 数"), tr("包数"), tr("说明")},
                         page);
        stream_table_->setMaximumHeight(150);
        pl->addWidget(stream_table_);

        using CueSpec = RecordTableModel<CueRow>::ColumnSpec;
        // 问题行整行标红，与"诊断与报告"里的问题色一致；没有问题的行不设底色。
        auto cue_background = [this](const CueRow& row) {
            return CueProblemText(*row.cue).isEmpty() ? QColor() : QColor("#5a1f1f");
        };
        std::vector<CueSpec> cue_columns = {
            {tr("#"), [](const CueRow& row) { return QString::number(row.cue->index + 1); }, {}, cue_background, {}},
            {tr("开始"),
             [](const CueRow& row) { return AuxSecondsText(row.cue->start_seconds); },
             {},
             cue_background,
             {}},
            {tr("结束"),
             [](const CueRow& row) { return AuxSecondsText(row.cue->end_seconds); },
             {},
             cue_background,
             {}},
            {tr("时长"),
             [](const CueRow& row) {
                 return row.cue->duration_seconds > 0.0 ? QString::number(row.cue->duration_seconds, 'f', 3)
                                                        : QStringLiteral("-");
             },
             {},
             cue_background,
             {}},
            {tr("字符"),
             [](const CueRow& row) { return QString::number(row.cue->char_count); },
             {},
             cue_background,
             {}},
            {tr("语言"),
             [](const CueRow& row) { return QString::fromStdString(row.cue->language); },
             {},
             cue_background,
             {}},
            {tr("问题"), [this](const CueRow& row) { return CueProblemText(*row.cue); }, {}, cue_background, {}},
            {tr("文本"),
             [](const CueRow& row) { return QString::fromStdString(row.cue->text); },
             {},
             cue_background,
             {}},
        };
        cue_model_ = new RecordTableModel<CueRow>(std::move(cue_columns), this);
        cue_table_ = MakeAuxView(page);
        cue_table_->setModel(cue_model_);
        cue_table_->setMinimumHeight(240);
        cue_table_->setToolTip(tr("双击一行（或选中后按回车）让播放器跳到该字幕的开始时间"));
        // 用双击而不是单击跳转：单击会同时改变选中行，想看/复制文本时播放头
        // 一跟着跳就没法读了；双击是"确认要看这里"的明确意图。
        connect(cue_table_, &QTableView::doubleClicked, this, &SubtitleAuxPage::OnCueRowActivated);
        for (const int key : {Qt::Key_Return, Qt::Key_Enter}) {
            QShortcut* activate = new QShortcut(QKeySequence(key), cue_table_);
            activate->setContext(Qt::WidgetShortcut);
            connect(activate, &QShortcut::activated, this, [this]() {
                if (cue_table_ != nullptr)
                    OnCueRowActivated(cue_table_->currentIndex());
            });
        }
        pl->addWidget(cue_table_, 1);

        sub_tabs_->addTab(page, tr("字幕"));
    }

    // ---------- 子页 2: 时码与章节 ----------
    {
        QWidget* page = new QWidget();
        QVBoxLayout* pl = new QVBoxLayout(page);
        pl->setContentsMargins(2, 2, 2, 2);
        pl->setSpacing(4);

        timecode_table_ = MakeAuxTable({tr("项目"), tr("值"), tr("说明")}, page);
        timecode_table_->setMaximumHeight(200);
        pl->addWidget(timecode_table_);

        QLabel* chapter_title = new QLabel(tr("章节时间线"), page);
        chapter_title->setObjectName(QStringLiteral("SectionLabel"));
        pl->addWidget(chapter_title);
        chapter_table_ =
            MakeAuxTable({tr("#"), tr("起点"), tr("终点"), tr("时长"), tr("标题"), tr("语言"), tr("问题")}, page);
        pl->addWidget(chapter_table_, 1);

        sub_tabs_->addTab(page, tr("时码与章节"));
    }

    // ---------- 子页 3: 辅助数据与 SCTE-35 ----------
    {
        QWidget* page = new QWidget();
        QVBoxLayout* pl = new QVBoxLayout(page);
        pl->setContentsMargins(2, 2, 2, 2);
        pl->setSpacing(4);

        aux_stream_table_ = MakeAuxTable({tr("流"), tr("类型"), tr("编码"), tr("tag"), tr("handler"), tr("语言"),
                                          tr("包数"), tr("字节"), tr("说明")},
                                         page);
        aux_stream_table_->setMaximumHeight(150);
        pl->addWidget(aux_stream_table_);

        // SCTE-35 标记图: 横轴时间, 每个点是一条 cue（OUT 在上方, IN 在下方）
        scte35_marker_chart_ = new MetricChartWidget(page);
        scte35_marker_chart_->setMinimumHeight(150);
        scte35_marker_chart_->SetTitle(tr("SCTE-35 插入点时间轴"));
        scte35_marker_series_ = scte35_marker_chart_->AddScatterSeries(tr("cue"), QColor("#e53935"));
        scte35_marker_series_->SetPointsVisible(true);
        scte35_marker_axis_x_ = scte35_marker_chart_->AxisX();
        scte35_marker_axis_y_ = scte35_marker_chart_->AxisY();
        if (scte35_marker_axis_x_)
            scte35_marker_axis_x_->SetTitleText(tr("时间 (秒)"));
        if (scte35_marker_axis_y_)
            scte35_marker_axis_y_->SetTitleText(tr("OUT / IN"));
        pl->addWidget(scte35_marker_chart_);

        scte35_table_ = MakeAuxTable({tr("#"), tr("时间"), tr("命令"), tr("Event ID"), tr("OUT/IN"), tr("splice 时间"),
                                      tr("时长"), tr("分段类型"), tr("分段时长"), tr("UPID"), tr("CRC")},
                                     page);
        scte35_table_->setMinimumHeight(200);
        pl->addWidget(scte35_table_, 1);

        sub_tabs_->addTab(page, tr("辅助数据与 SCTE-35"));
    }

    // ---------- 子页 4: metadata ----------
    {
        QWidget* page = new QWidget();
        QVBoxLayout* pl = new QVBoxLayout(page);
        pl->setContentsMargins(2, 2, 2, 2);
        pl->setSpacing(4);

        metadata_table_ = MakeAuxTable({tr("作用域"), tr("键"), tr("值")}, page);
        pl->addWidget(metadata_table_, 1);

        sub_tabs_->addTab(page, tr("metadata"));
    }
}

void SubtitleAuxPage::ApplyRuleThresholds(const std::vector<model::QcRule>& rules,
                                          videoeye::SubtitleOptions& options) const {
    if (const model::QcRule* rule = model::FindQcRule(rules, "subtitle.cue_too_short")) {
        if (rule->threshold > 0.0)
            options.min_cue_duration_seconds = rule->threshold;
    }
    if (const model::QcRule* rule = model::FindQcRule(rules, "subtitle.cue_too_long")) {
        if (rule->threshold > 0.0)
            options.max_cue_duration_seconds = rule->threshold;
    }
    if (const model::QcRule* rule = model::FindQcRule(rules, "subtitle.cue_too_fast")) {
        if (rule->threshold > 0.0)
            options.max_chars_per_second = rule->threshold;
    }
}

void SubtitleAuxPage::OnStartAnalysis() {
    emit ScanRequested();
}

void SubtitleAuxPage::OnCancelAnalysis() {
    emit CancelRequested();
}

void SubtitleAuxPage::SetScanActive(bool active) {
    scan_active_ = active;
    if (start_button_)
        start_button_->setEnabled(!active);
    if (cancel_button_)
        cancel_button_->setEnabled(active);
}

int SubtitleAuxPage::CurrentSubtitleStreamIndex() const {
    if (stream_combo_ == nullptr)
        return -1;
    return stream_combo_->currentData().toInt();
}

void SubtitleAuxPage::OnSubtitleStreamChanged(int /*index*/) {
    RebuildSubtitleCueTable();
}

void SubtitleAuxPage::RefreshUi() {
    UpdateSummary();
    RebuildSubtitleStreamTable();
    RebuildSubtitleCueTable();
    RebuildTimecodeTable();
    RebuildChapterTable();
    RebuildAuxStreamTable();
    RebuildScte35Table();
    RebuildMetadataTable();
    UpdateScte35MarkerChart();

    // 拿到素材自带起始时码就同步给播放器（时间轴旁的 SMPTE 时码以它为基准）
    if (result_->DimensionExecuted(model::AnalysisDimension::Timecode) && result_->timecode.has_primary) {
        emit StartTimecodeReady(QString::fromStdString(result_->timecode.primary.ToString()),
                                result_->timecode.primary_frame_rate);
    }
}

void SubtitleAuxPage::UpdateSummary() {
    if (summary_label_ == nullptr)
        return;
    const model::AnalysisResult& r = *result_;

    if (!r.DimensionExecuted(model::AnalysisDimension::Subtitle) &&
        !r.DimensionExecuted(model::AnalysisDimension::Timecode) &&
        !r.DimensionExecuted(model::AnalysisDimension::AuxiliaryData)) {
        summary_label_->setText(tr("未分析：点「开始分析」对当前文件做一次全文件扫描。"));
        return;
    }

    // 主行只留"字幕本身"的结论，其余维度另起一行：原来 5 段用「｜」拼成一条长句，
    // 窄窗下会折成 2~3 行参差短行。流级问题（缺语言 / 无 cue / 格式不支持 / 非 UTF-8）
    // 没有 cue 行可挂，必须在汇总里单独给出数量，否则表格里只看得到 cue 级问题。
    int stream_level_issues = 0;
    for (const model::SubtitleIssue& issue : r.subtitle.issues) {
        if (issue.IsStreamLevel())
            ++stream_level_issues;
    }
    const int cue_level_issues = static_cast<int>(r.subtitle.issues.size()) - stream_level_issues;

    QString text = tr("字幕流 %1 条（文本 %2 / 图形 %3），cue %4 条，问题 %5 处（流级 %6 / cue 级 %7）")
                       .arg(r.subtitle.streams.size())
                       .arg(r.subtitle.text_stream_count)
                       .arg(r.subtitle.bitmap_stream_count)
                       .arg(r.subtitle.cues.size())
                       .arg(r.subtitle.issues.size())
                       .arg(stream_level_issues)
                       .arg(cue_level_issues);
    if (r.subtitle.cues_truncated)
        text += tr("\n注意：cue 明细已达每流上限并截断，下表与导出 CSV 只包含前若干条。");
    QStringList detail;
    if (r.DimensionExecuted(model::AnalysisDimension::Timecode)) {
        detail << (r.timecode.has_primary ? tr("首帧时码 %1 @ %2 fps%3")
                                                .arg(QString::fromStdString(r.timecode.primary.ToString()))
                                                .arg(r.timecode.primary_frame_rate, 0, 'f', 3)
                                                .arg(r.timecode.primary_drop_frame ? tr("（drop-frame）") : tr(""))
                                          : tr("未找到时码"));
    }
    detail << tr("章节 %1 个，问题 %2 处").arg(r.timecode.chapters.size()).arg(r.timecode.chapter_issues.size());
    detail << tr("SCTE-35 cue %1 条（OUT %2 / IN %3）")
                  .arg(r.aux_data.scte35_cue_count)
                  .arg(r.aux_data.scte35_out_count)
                  .arg(r.aux_data.scte35_in_count);
    detail << tr("metadata %1 条").arg(r.aux_data.metadata.size());

    summary_label_->setText(text + QLatin1Char('\n') + detail.join(tr(" ｜ ")));
}

void SubtitleAuxPage::RebuildSubtitleStreamTable() {
    if (stream_table_ == nullptr)
        return;
    const model::AnalysisResult& r = *result_;

    // 流下拉: 重建时保留"全部"选项
    const int previous = CurrentSubtitleStreamIndex();
    {
        QSignalBlocker blocker(stream_combo_);
        stream_combo_->clear();
        stream_combo_->addItem(tr("全部字幕流"), -1);
        for (const model::SubtitleStreamInfo& s : r.subtitle.streams) {
            stream_combo_->addItem(tr("流 %1 · %2 · %3")
                                       .arg(s.stream_index)
                                       .arg(QString::fromStdString(model::ToString(s.format)))
                                       .arg(s.language.empty() ? tr("无语言") : QString::fromStdString(s.language)),
                                   s.stream_index);
        }
        const int restore = stream_combo_->findData(previous);
        stream_combo_->setCurrentIndex(restore >= 0 ? restore : 0);
    }

    stream_table_->setRowCount(static_cast<int>(r.subtitle.streams.size()));
    int row = 0;
    for (const model::SubtitleStreamInfo& s : r.subtitle.streams) {
        int col = 0;
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::number(s.stream_index)));
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.codec_name)));
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(model::ToString(s.format))));
        stream_table_->setItem(
            row, col++,
            new QTableWidgetItem(s.embedded ? tr("视频内嵌 CC") : QString::fromStdString(model::ToString(s.kind))));
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.language)));
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.handler_name)));
        stream_table_->setItem(row, col++, new QTableWidgetItem(s.default_disposition ? tr("是") : tr("否")));
        stream_table_->setItem(row, col++, new QTableWidgetItem(s.forced ? tr("是") : tr("否")));
        stream_table_->setItem(row, col++, new QTableWidgetItem(s.hearing_impaired ? tr("是") : tr("否")));
        // 已解析只对文本字幕有意义：图形字幕本来就只给流级 metadata，
        // 这里显示 "-" 而不是"否"，避免读成"解析失败"。
        QTableWidgetItem* parsed_item =
            new QTableWidgetItem(s.IsText() ? (s.parsed ? tr("是") : tr("否")) : QStringLiteral("-"));
        if (s.IsText() && !s.parsed)
            parsed_item->setToolTip(tr("该文本字幕流没有解析出任何 cue，见「问题」列与问题清单 CSV"));
        stream_table_->setItem(row, col++, parsed_item);
        QTableWidgetItem* cue_count_item =
            new QTableWidgetItem(s.truncated ? tr("%1（已截断）").arg(s.cue_count) : QString::number(s.cue_count));
        if (s.truncated)
            cue_count_item->setToolTip(tr("已达每流 cue 上限，这只是前 %1 条").arg(s.cue_count));
        stream_table_->setItem(row, col++, cue_count_item);
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::number(s.packet_count)));
        stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.note)));
        ++row;
    }
    stream_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::RebuildSubtitleCueTable() {
    if (cue_table_ == nullptr || cue_model_ == nullptr)
        return;
    const model::AnalysisResult& r = *result_;
    const int stream_filter = CurrentSubtitleStreamIndex();
    const bool issues_only = (issues_only_check_ != nullptr) && issues_only_check_->isChecked();

    // 问题按 cue 归拢一次：显示列、行底色与 CSV 导出都查这份索引，
    // 不再"每条 cue 扫一遍全部问题"（长片上是 O(N×M)）。
    cue_issue_names_.clear();
    cue_issue_names_.reserve(static_cast<int>(r.subtitle.issues.size()));
    for (const model::SubtitleIssue& issue : r.subtitle.issues) {
        if (issue.IsStreamLevel())
            continue;
        QString& text = cue_issue_names_[CueIssueKey(issue.stream_index, issue.cue_index)];
        if (!text.isEmpty())
            text += tr("、");
        text += QString::fromStdString(model::ToString(issue.type));
    }

    // 过滤条件交给模型：切换流 / 「只看有问题的」只重算可见行，
    // 不需要把整张表重新造一遍单元格。
    cue_model_->Clear();
    cue_model_->SetFilter([stream_filter, issues_only](const CueRow& row) {
        if (row.cue == nullptr)
            return false;
        if (stream_filter >= 0 && row.cue->stream_index != stream_filter)
            return false;
        if (issues_only && !row.cue->has_issue)
            return false;
        return true;
    });

    std::vector<CueRow> rows;
    rows.reserve(r.subtitle.cues.size());
    for (const model::SubtitleCue& cue : r.subtitle.cues)
        rows.push_back(CueRow{&cue});
    cue_model_->AppendRecords(std::move(rows));

    // 只在本次结果第一次填充时量一次列宽：每次切换流过滤器都量是 O(行数) 的
    // 全文宽度计算，几万条 cue 时会明显卡顿。
    if (!cue_columns_sized_) {
        cue_table_->resizeColumnsToContents();
        cue_columns_sized_ = true;
    }
}

QString SubtitleAuxPage::CueProblemText(const model::SubtitleCue& cue) const {
    return cue_issue_names_.value(CueIssueKey(cue.stream_index, cue.index));
}

void SubtitleAuxPage::RebuildTimecodeTable() {
    if (timecode_table_ == nullptr)
        return;
    const model::TimecodeAnalysisResult& tc = result_->timecode;

    struct Row {
        QString key;
        QString value;
        QString note;
    };
    std::vector<Row> rows;
    rows.push_back({tr("首帧时码"), tc.has_primary ? QString::fromStdString(tc.primary.ToString()) : tr("无"),
                    tc.has_primary ? tr("优先取 MOV/MP4 tmcd 轨的首个样本，其次取 metadata timecode tag")
                                   : tr("既没有 tmcd 时码轨，也没有 metadata timecode tag")});
    rows.push_back({tr("帧率"),
                    tc.primary_frame_rate > 0.0 ? QString::number(tc.primary_frame_rate, 'f', 3) : tr("未知"),
                    tr("换算时码用的帧率（取第一条视频流）")});
    rows.push_back({tr("drop-frame"), tc.primary_drop_frame ? tr("是") : tr("否"),
                    tr("29.97/59.94 素材应为 drop-frame，否则一小时会累积约 3.6 秒偏差")});

    for (const model::TimecodeTrack& track : tc.tracks) {
        rows.push_back(
            {tr("时码源 %1").arg(track.stream_index >= 0 ? track.stream_index : 0),
             track.first_timecode.valid ? QString::fromStdString(track.first_timecode.ToString()) : tr("无"),
             tr("%1%2%3")
                 .arg(QString::fromStdString(model::ToString(track.source)))
                 .arg(track.metadata_key.empty() ? QString()
                                                 : tr(" · tag=%1").arg(QString::fromStdString(track.metadata_key)))
                 .arg(track.note.empty() ? QString() : tr(" · %1").arg(QString::fromStdString(track.note)))});
    }
    if (tc.tracks.empty()) {
        rows.push_back({tr("时码源"), tr("无"), tr("未发现 tmcd 轨或 timecode tag")});
    }

    timecode_table_->setRowCount(static_cast<int>(rows.size()));
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        timecode_table_->setItem(i, 0, new QTableWidgetItem(rows[static_cast<size_t>(i)].key));
        timecode_table_->setItem(i, 1, new QTableWidgetItem(rows[static_cast<size_t>(i)].value));
        timecode_table_->setItem(i, 2, new QTableWidgetItem(rows[static_cast<size_t>(i)].note));
    }
    timecode_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::RebuildChapterTable() {
    if (chapter_table_ == nullptr)
        return;
    const model::TimecodeAnalysisResult& tc = result_->timecode;

    chapter_table_->setRowCount(static_cast<int>(tc.chapters.size()));
    for (int row = 0; row < static_cast<int>(tc.chapters.size()); ++row) {
        const model::ChapterInfo& ch = tc.chapters[static_cast<size_t>(row)];
        QStringList problems;
        for (const model::ChapterIssue& issue : tc.chapter_issues) {
            if (issue.chapter_index == ch.index) {
                problems << QString::fromStdString(model::ToString(issue.type));
            }
        }

        int col = 0;
        chapter_table_->setItem(row, col++, new QTableWidgetItem(QString::number(ch.index + 1)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(AuxSecondsText(ch.start_seconds)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(AuxSecondsText(ch.end_seconds)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(QString::number(ch.Duration(), 'f', 3)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(ch.title)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(ch.language)));
        chapter_table_->setItem(row, col++, new QTableWidgetItem(problems.join(tr("、"))));

        if (problems.isEmpty())
            continue;
        QColor tint("#5a1f1f");
        for (int c = 0; c < chapter_table_->columnCount(); ++c) {
            QTableWidgetItem* item = chapter_table_->item(row, c);
            if (item != nullptr)
                item->setBackground(tint);
        }
    }
    chapter_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::RebuildAuxStreamTable() {
    if (aux_stream_table_ == nullptr)
        return;
    const model::AuxiliaryDataResult& aux = result_->aux_data;

    aux_stream_table_->setRowCount(static_cast<int>(aux.streams.size()));
    for (int row = 0; row < static_cast<int>(aux.streams.size()); ++row) {
        const model::AuxDataStream& s = aux.streams[static_cast<size_t>(row)];
        int col = 0;
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::number(s.stream_index)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(model::ToString(s.kind))));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.codec_name)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.codec_tag)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.handler_name)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.language)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::number(s.packet_count)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::number(s.byte_count)));
        aux_stream_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(s.note)));
    }
    aux_stream_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::RebuildScte35Table() {
    if (scte35_table_ == nullptr)
        return;
    const model::AuxiliaryDataResult& aux = result_->aux_data;

    scte35_table_->setRowCount(static_cast<int>(aux.cues.size()));
    for (int row = 0; row < static_cast<int>(aux.cues.size()); ++row) {
        const model::Scte35Cue& cue = aux.cues[static_cast<size_t>(row)];
        QString seg_type;
        QString seg_duration;
        QString upid;
        if (!cue.segmentation.empty()) {
            seg_type = QString::fromStdString(cue.segmentation.front().type_name);
            seg_duration = cue.segmentation.front().has_duration
                               ? QString::number(cue.segmentation.front().duration_seconds, 'f', 3)
                               : QStringLiteral("-");
            upid = QString::fromStdString(cue.segmentation.front().upid_summary);
        }

        int col = 0;
        scte35_table_->setItem(row, col++, new QTableWidgetItem(QString::number(cue.index + 1)));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(AuxSecondsText(cue.packet_pts_seconds)));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(QString::fromStdString(model::ToString(cue.command))));
        scte35_table_->setItem(
            row, col++,
            new QTableWidgetItem(cue.has_event_id ? QStringLiteral("0x%1").arg(cue.event_id, 8, 16, QLatin1Char('0'))
                                                  : QStringLiteral("-")));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(QString::fromUtf8(cue.NetworkIndicatorText())));
        scte35_table_->setItem(row, col++,
                               new QTableWidgetItem(cue.has_splice_time
                                                        ? QString::number(cue.splice_time_seconds, 'f', 3)
                                                        : QStringLiteral("-")));
        scte35_table_->setItem(row, col++,
                               new QTableWidgetItem(cue.has_duration
                                                        ? QString::number(cue.break_duration_seconds, 'f', 3)
                                                        : QStringLiteral("-")));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(seg_type));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(seg_duration));
        scte35_table_->setItem(row, col++, new QTableWidgetItem(upid));
        scte35_table_->setItem(
            row, col++,
            new QTableWidgetItem(cue.crc_checked ? (cue.crc_valid ? tr("通过") : tr("失败")) : tr("未校验")));
    }
    scte35_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::RebuildMetadataTable() {
    if (metadata_table_ == nullptr)
        return;
    const model::AuxiliaryDataResult& aux = result_->aux_data;

    metadata_table_->setRowCount(static_cast<int>(aux.metadata.size()));
    for (int row = 0; row < static_cast<int>(aux.metadata.size()); ++row) {
        const model::MetadataTagEntry& tag = aux.metadata[static_cast<size_t>(row)];
        metadata_table_->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(tag.scope)));
        metadata_table_->setItem(row, 1, new QTableWidgetItem(QString::fromStdString(tag.key)));
        metadata_table_->setItem(row, 2, new QTableWidgetItem(QString::fromStdString(tag.value)));
    }
    metadata_table_->resizeColumnsToContents();
}

void SubtitleAuxPage::UpdateScte35MarkerChart() {
    if (scte35_marker_chart_ == nullptr || scte35_marker_series_ == nullptr)
        return;
    scte35_marker_series_->Clear();

    const model::AuxiliaryDataResult& aux = result_->aux_data;
    {
        // 攒完一次性提交：标记点逐点 Append 会每个 cue 投一次重绘，
        // 长视频里 SCTE-35  cue 可以到几千条（每小时广告插入点）。
        SeriesBatch batch(scte35_marker_series_);
        batch.Reserve(static_cast<int>(std::min<std::size_t>(aux.cues.size(), kMaxChartMarkers)));
        int drawn = 0;
        for (const model::Scte35Cue& cue : aux.cues) {
            if (drawn >= kMaxChartMarkers)
                break;
            const double t = cue.has_splice_time ? cue.splice_time_seconds : cue.packet_pts_seconds;
            if (t < 0.0)
                continue;
            // OUT（进广告）画在 1，IN（回节目）画在 0，一眼能看出插入点成对出现
            const double y = cue.out_of_network ? 1.0 : 0.0;
            batch.Add(t, y);
            ++drawn;
        }
    }

    double max_time = result_->duration_seconds;
    for (const model::Scte35Cue& cue : aux.cues) {
        const double t = cue.has_splice_time ? cue.splice_time_seconds : cue.packet_pts_seconds;
        if (t > max_time)
            max_time = t;
    }
    if (scte35_marker_axis_x_) {
        scte35_marker_axis_x_->SetRange(0.0, max_time > 0.0 ? max_time * 1.05 : 1.0);
    }
    if (scte35_marker_axis_y_) {
        scte35_marker_axis_y_->SetRange(-0.5, 1.5);
    }
    scte35_marker_chart_->update();
}

void SubtitleAuxPage::OnCueRowActivated(const QModelIndex& index) {
    if (cue_model_ == nullptr || !index.isValid())
        return;
    const CueRow* row = cue_model_->RecordAt(index.row());
    if (row == nullptr || row->cue == nullptr)
        return;
    // 负的开始时间（解析失败的占位）不跳转，与原来按"-"文本解析失败的语义一致。
    if (row->cue->start_seconds >= 0.0)
        emit SeekRequested(row->cue->start_seconds);
}

void SubtitleAuxPage::OnExportSubtitleCsv() {
    const model::AnalysisResult& r = *result_;
    if (r.subtitle.cues.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有字幕 cue 数据可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出字幕 cue CSV"), QStringLiteral("subtitle_cues.csv"),
        [&r](QTextStream& out) {
            const QHash<qint64, CueIssueText> issue_index = BuildCueIssueIndex(r.subtitle.issues);
            out << "流,序号,开始(秒),结束(秒),时长(秒),字符数,语言,问题代码,文本\n";
            for (const model::SubtitleCue& cue : r.subtitle.cues) {
                const CueIssueText problems = issue_index.value(CueIssueKey(cue.stream_index, cue.index));
                out << cue.stream_index << ',' << cue.index + 1 << ',' << QString::number(cue.start_seconds, 'f', 3)
                    << ',' << QString::number(cue.end_seconds, 'f', 3) << ','
                    << QString::number(cue.duration_seconds, 'f', 3) << ',' << cue.char_count << ','
                    << AuxCsvField(QString::fromStdString(cue.language)) << ','
                    << AuxCsvField(problems.codes.join(QStringLiteral(" "))) << ','
                    << AuxCsvField(QString::fromStdString(cue.text)) << '\n';
            }
        },
        static_cast<int>(r.subtitle.cues.size()));
}

void SubtitleAuxPage::OnExportIssueCsv() {
    const model::AnalysisResult& r = *result_;
    if (r.subtitle.issues.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有字幕问题可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出字幕问题清单 CSV"), QStringLiteral("subtitle_issues.csv"),
        [&r](QTextStream& out) {
            out << "流,cue序号,级别,问题代码,问题,开始(秒),结束(秒),说明\n";
            for (const model::SubtitleIssue& issue : r.subtitle.issues) {
                // 流级问题（缺语言 / 无 cue / 格式不支持 / 非 UTF-8）没有 cue 与时间码，
                // 这里留 "-"；用 cue_index<0 判定，不要靠 start_seconds 猜。
                const bool stream_level = issue.IsStreamLevel();
                out << issue.stream_index << ','
                    << (stream_level ? QStringLiteral("-") : QString::number(issue.cue_index + 1)) << ','
                    << QString::fromUtf8(model::ToString(issue.severity)) << ','
                    << QString::fromUtf8(model::SubtitleIssueCode(issue.type)) << ','
                    << QString::fromUtf8(model::ToString(issue.type)) << ','
                    << (issue.start_seconds >= 0.0 ? QString::number(issue.start_seconds, 'f', 3) : QStringLiteral("-"))
                    << ','
                    << (issue.end_seconds >= 0.0 ? QString::number(issue.end_seconds, 'f', 3) : QStringLiteral("-"))
                    << ',' << AuxCsvField(QString::fromStdString(issue.detail)) << '\n';
            }
        },
        static_cast<int>(r.subtitle.issues.size()));
}

void SubtitleAuxPage::OnExportTimecodeCsv() {
    const model::TimecodeAnalysisResult& tc = result_->timecode;
    if (!tc.has_primary && tc.chapters.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有时码 / 章节数据可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出时码与章节 CSV"), QStringLiteral("timecode_chapters.csv"),
        [this, &tc](QTextStream& out) {
            out << "章节序号,起点(秒),终点(秒),时长(秒),标题,语言,问题\n";
            for (const model::ChapterInfo& ch : tc.chapters) {
                QStringList problems;
                for (const model::ChapterIssue& issue : tc.chapter_issues) {
                    if (issue.chapter_index == ch.index) {
                        problems << QString::fromUtf8(model::ChapterIssueCode(issue.type));
                    }
                }
                out << ch.index + 1 << ',' << QString::number(ch.start_seconds, 'f', 3) << ','
                    << QString::number(ch.end_seconds, 'f', 3) << ',' << QString::number(ch.Duration(), 'f', 3) << ','
                    << AuxCsvField(QString::fromStdString(ch.title)) << ','
                    << AuxCsvField(QString::fromStdString(ch.language)) << ','
                    << AuxCsvField(problems.join(QStringLiteral(" "))) << '\n';
            }
        },
        static_cast<int>(tc.chapters.size()));
}

void SubtitleAuxPage::OnExportScte35Csv() {
    const model::AuxiliaryDataResult& aux = result_->aux_data;
    if (aux.cues.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有 SCTE-35 cue 数据可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出 SCTE-35 CSV"), QStringLiteral("scte35_cues.csv"),
        [this, &aux](QTextStream& out) {
            out << "序号,流,包时间(秒),命令,Event ID,OUT/IN,splice时间(秒),时长(秒),"
                   "分段类型ID,分段时长(秒),CRC\n";
            for (const model::Scte35Cue& cue : aux.cues) {
                const model::Scte35Segmentation* seg = cue.segmentation.empty() ? nullptr : &cue.segmentation.front();
                out << cue.index + 1 << ',' << cue.stream_index << ','
                    << QString::number(cue.packet_pts_seconds, 'f', 3) << ','
                    << QString::fromUtf8(model::Scte35CommandCode(cue.command)) << ','
                    << (cue.has_event_id ? QStringLiteral("0x%1").arg(cue.event_id, 8, 16, QLatin1Char('0'))
                                         : QStringLiteral("-"))
                    << ',' << QString::fromUtf8(cue.NetworkIndicatorText()) << ','
                    << (cue.has_splice_time ? QString::number(cue.splice_time_seconds, 'f', 3) : QStringLiteral("-"))
                    << ','
                    << (cue.has_duration ? QString::number(cue.break_duration_seconds, 'f', 3) : QStringLiteral("-"))
                    << ','
                    << (seg != nullptr ? QStringLiteral("0x%1").arg(seg->type_id, 2, 16, QLatin1Char('0'))
                                       : QStringLiteral("-"))
                    << ','
                    << (seg != nullptr && seg->has_duration ? QString::number(seg->duration_seconds, 'f', 3)
                                                            : QStringLiteral("-"))
                    << ','
                    << (cue.crc_checked ? (cue.crc_valid ? QStringLiteral("ok") : QStringLiteral("bad"))
                                        : QStringLiteral("n/a"))
                    << '\n';
            }
        },
        static_cast<int>(aux.cues.size()));
}

void SubtitleAuxPage::OnExportMetadataCsv() {
    const model::AuxiliaryDataResult& aux = result_->aux_data;
    if (aux.metadata.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有 metadata 数据可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出 metadata CSV"), QStringLiteral("metadata_tags.csv"),
        [this, &aux](QTextStream& out) {
            out << "作用域,键,值\n";
            for (const model::MetadataTagEntry& tag : aux.metadata) {
                out << AuxCsvField(QString::fromStdString(tag.scope)) << ','
                    << AuxCsvField(QString::fromStdString(tag.key)) << ','
                    << AuxCsvField(QString::fromStdString(tag.value)) << '\n';
            }
        },
        static_cast<int>(aux.metadata.size()));
}

void SubtitleAuxPage::SetResult(std::shared_ptr<const model::AnalysisResult> result) {
    result_ = std::move(result);
    cue_columns_sized_ = false;
    RefreshUi();
}

void SubtitleAuxPage::ClearResult() {
    result_ = std::make_shared<const model::AnalysisResult>();
    cue_columns_sized_ = false;
    RefreshUi();
}

} // namespace ui
} // namespace videoeye
