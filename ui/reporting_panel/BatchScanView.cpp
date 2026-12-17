#include "ui/reporting_panel/BatchScanView.h"

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QMessageBox>
#include <QSettings>
#include <QSortFilterProxyModel>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QUrl>
#include <QVBoxLayout>

#include "ui/reporting_panel/batch_filter.h"
#include "ui/reporting_panel/batch_result_model.h"

namespace videoeye {
namespace ui {
namespace {

std::vector<std::string> ParseExtensionList(const QString& text) {
    std::vector<std::string> extensions;
    std::string current;
    const std::string raw = text.toStdString();
    for (const char c : raw) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t') {
            if (!current.empty()) {
                extensions.push_back(current);
                current.clear();
            }
        } else {
            current += c;
        }
    }
    if (!current.empty())
        extensions.push_back(current);
    return extensions;
}

// 数值列（评分/四个计数/耗时）的内容右对齐。
//
// 文本在模型里已经是格式化好的字符串（见 SetupUi 的列定义），所以这里不碰显示
// 文本、只改对齐 —— 旧实现是靠 QTableWidgetItem::setTextAlignment 逐格设的。
class NumericAlignDelegate : public QStyledItemDelegate {
public:
    explicit NumericAlignDelegate(QObject* parent = nullptr) : QStyledItemDelegate(parent) {
    }

    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override {
        QStyledItemDelegate::initStyleOption(option, index);
        option->displayAlignment = Qt::AlignRight | Qt::AlignVCenter;
    }
};

// 结果表的排序口径：数值列按数值比，其余按基类的文本比较。
//
// 迁到 model/view 之后单元格文本是格式化后的字符串，直接交给基类会把 "10" 排在
// "9" 前面（这是以前真出过的 bug）。QTableWidget 时代数值列以 double/int 存进
// DisplayRole，QVariant 比较天然是数值序；现在得在这里按列补回来。
// 列号与 SetupUi 的列定义一一对应（表头带单位/小数位，认列号比认文本可靠）。
class BatchSortProxyModel : public QSortFilterProxyModel {
public:
    explicit BatchSortProxyModel(QObject* parent = nullptr) : QSortFilterProxyModel(parent) {
    }

protected:
    bool lessThan(const QModelIndex& left, const QModelIndex& right) const override {
        const int column = left.column();
        const QVariant left_value = left.data(Qt::DisplayRole);
        const QVariant right_value = right.data(Qt::DisplayRole);
        if (column == 2 || column == 8) { // 评分 / 耗时(ms)
            return left_value.toString().toDouble() < right_value.toString().toDouble();
        }
        if (column >= 4 && column <= 7) { // 致命 / 错误 / 警告 / 提示
            return left_value.toString().toInt() < right_value.toString().toInt();
        }
        return QSortFilterProxyModel::lessThan(left, right);
    }
};

} // namespace

BatchScanView::BatchScanView(QWidget* parent) : QWidget(parent) {
    SetupUi();
}

void BatchScanView::SetupUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);

    QGroupBox* batch_box = new QGroupBox(tr("批量扫描"), this);
    QVBoxLayout* batch_layout = new QVBoxLayout(batch_box);

    QHBoxLayout* dir_row = new QHBoxLayout();
    dir_row->addWidget(new QLabel(tr("目录:"), batch_box));
    batch_dir_edit_ = new QLineEdit(batch_box);
    batch_dir_edit_->setPlaceholderText(tr("选择要扫描的目录"));
    dir_row->addWidget(batch_dir_edit_, 1);
    QPushButton* pick_dir = new QPushButton(tr("浏览…"), batch_box);
    connect(pick_dir, &QPushButton::clicked, this, &BatchScanView::OnPickDirectory);
    dir_row->addWidget(pick_dir);
    batch_layout->addLayout(dir_row);

    QHBoxLayout* ext_row = new QHBoxLayout();
    ext_row->addWidget(new QLabel(tr("扩展名:"), batch_box));
    batch_ext_edit_ = new QLineEdit(batch_box);
    batch_ext_edit_->setPlaceholderText(tr("留空表示全部文件，如 mp4,mov,mxf"));
    ext_row->addWidget(batch_ext_edit_, 1);

    ext_row->addWidget(new QLabel(tr("并发:"), batch_box));
    jobs_spin_ = new QSpinBox(batch_box);
    jobs_spin_->setRange(1, 16);
    jobs_spin_->setValue(4);
    jobs_spin_->setToolTip(tr("并发上限，机械盘建议 2~4，SSD 可以更高"));
    ext_row->addWidget(jobs_spin_);

    ext_row->addWidget(new QLabel(tr("单文件超时:"), batch_box));
    timeout_spin_ = new QSpinBox(batch_box);
    timeout_spin_->setRange(0, 86400);
    timeout_spin_->setValue(0);
    timeout_spin_->setSpecialValueText(tr("不限"));
    timeout_spin_->setSuffix(tr(" 秒"));
    timeout_spin_->setToolTip(tr("单个文件的分析超时；0 表示不限。"
                                 "标准/深度模板会做全解码画质 QC，长视频建议不限或设得足够大"));
    ext_row->addWidget(timeout_spin_);

    ext_row->addWidget(new QLabel(tr("无进度超时:"), batch_box));
    idle_timeout_spin_ = new QSpinBox(batch_box);
    idle_timeout_spin_->setRange(0, 86400);
    idle_timeout_spin_->setValue(120);
    idle_timeout_spin_->setSpecialValueText(tr("不限"));
    idle_timeout_spin_->setSuffix(tr(" 秒"));
    idle_timeout_spin_->setToolTip(tr("连续该时长没有读到任何数据就跳过当前文件，防止卡死；0 表示不限"));
    ext_row->addWidget(idle_timeout_spin_);

    visual_qc_check_ = new QCheckBox(tr("画质 QC"), batch_box);
    visual_qc_check_->setChecked(false);
    visual_qc_check_->setToolTip(tr("逐帧解码检测黑边/冻结/块效应等，结果最全但最慢；批量默认关闭"));
    ext_row->addWidget(visual_qc_check_);

    recursive_check_ = new QCheckBox(tr("递归子目录"), batch_box);
    recursive_check_->setChecked(true);
    ext_row->addWidget(recursive_check_);
    batch_layout->addLayout(ext_row);

    QHBoxLayout* out_row = new QHBoxLayout();
    out_row->addWidget(new QLabel(tr("报告输出目录:"), batch_box));
    batch_out_edit_ = new QLineEdit(batch_box);
    batch_out_edit_->setPlaceholderText(tr("留空则不落盘，只在表里看结果"));
    out_row->addWidget(batch_out_edit_, 1);
    QPushButton* pick_out = new QPushButton(tr("浏览…"), batch_box);
    connect(pick_out, &QPushButton::clicked, this, &BatchScanView::OnPickOutputDirectory);
    out_row->addWidget(pick_out);

    open_out_button_ = new QPushButton(tr("打开"), batch_box);
    open_out_button_->setToolTip(tr("在资源管理器中打开报告输出目录"));
    open_out_button_->setEnabled(false);
    connect(open_out_button_, &QPushButton::clicked, this, &BatchScanView::OnOpenOutputDirectory);
    out_row->addWidget(open_out_button_);
    connect(batch_out_edit_, &QLineEdit::textChanged, this, [this](const QString& text) {
        if (open_out_button_)
            open_out_button_->setEnabled(!text.trimmed().isEmpty());
    });
    batch_layout->addLayout(out_row);

    QHBoxLayout* action_row = new QHBoxLayout();
    start_button_ = new QPushButton(tr("开始扫描"), batch_box);
    connect(start_button_, &QPushButton::clicked, this, &BatchScanView::StartRequested);
    action_row->addWidget(start_button_);

    cancel_button_ = new QPushButton(tr("停止"), batch_box);
    cancel_button_->setEnabled(false);
    connect(cancel_button_, &QPushButton::clicked, this, &BatchScanView::CancelRequested);
    action_row->addWidget(cancel_button_);

    rerun_failed_button_ = new QPushButton(tr("重跑失败项"), batch_box);
    rerun_failed_button_->setEnabled(false);
    rerun_failed_button_->setToolTip(tr("只重跑上一批里失败、超时、导出失败或被取消的条目"));
    connect(rerun_failed_button_, &QPushButton::clicked, this, &BatchScanView::RerunFailedRequested);
    action_row->addWidget(rerun_failed_button_);

    batch_progress_ = new QProgressBar(batch_box);
    batch_progress_->setRange(0, 100);
    action_row->addWidget(batch_progress_, 1);
    batch_layout->addLayout(action_row);

    batch_summary_label_ = new QLabel(tr("尚未扫描"), batch_box);
    batch_layout->addWidget(batch_summary_label_);

    // 批量表格筛选：结果一多（几百上千行）"看完再挑"不现实，先把状态/严重度收窄。
    // 筛选交给模型的可见行集合（RecordTableModel::SetFilter），不动数据 —— 行与
    // batch_results_ 的绑定（BatchRow::result_index）因此不受排序/筛选影响。
    QHBoxLayout* filter_row = new QHBoxLayout();
    filter_row->addWidget(new QLabel(tr("筛选:"), batch_box));
    batch_status_filter_ = new QComboBox(batch_box);
    batch_status_filter_->addItem(tr("全部状态"), kBatchStatusFilterAll);
    batch_status_filter_->addItem(tr("已完成"), static_cast<int>(qc::BatchItemStatus::Succeeded));
    batch_status_filter_->addItem(tr("导出失败"), static_cast<int>(qc::BatchItemStatus::ExportFailed));
    batch_status_filter_->addItem(tr("失败"), static_cast<int>(qc::BatchItemStatus::Failed));
    batch_status_filter_->addItem(tr("超时"), static_cast<int>(qc::BatchItemStatus::TimedOut));
    batch_status_filter_->addItem(tr("已取消"), static_cast<int>(qc::BatchItemStatus::Cancelled));
    batch_status_filter_->addItem(tr("已跳过"), static_cast<int>(qc::BatchItemStatus::Skipped));
    batch_status_filter_->setToolTip(tr("按条目的终态筛选"));
    filter_row->addWidget(batch_status_filter_);
    batch_severity_filter_ = new QComboBox(batch_box);
    batch_severity_filter_->addItem(tr("全部严重度"), kBatchSeverityFilterAll);
    batch_severity_filter_->addItem(tr("致命及以上"), kBatchSeverityFilterCritical);
    batch_severity_filter_->addItem(tr("错误及以上"), kBatchSeverityFilterError);
    batch_severity_filter_->addItem(tr("警告及以上"), kBatchSeverityFilterWarning);
    batch_severity_filter_->addItem(tr("有任何问题"), kBatchSeverityFilterInfo);
    batch_severity_filter_->addItem(tr("无异常"), kBatchSeverityFilterClean);
    batch_severity_filter_->setToolTip(tr("按最严重的级别筛选：选中的级别及其之上都会留下"));
    filter_row->addWidget(batch_severity_filter_);
    filter_row->addStretch();
    batch_layout->addLayout(filter_row);

    // 十列的取值口径留在列定义里：数值列在这里就格式化成显示文本（评分 1 位小数、
    // 耗时取整，与旧委托一致），排序时的数值比较由 BatchSortProxyModel 按列补回来。
    using BatchSpec = RecordTableModel<BatchRow>::ColumnSpec;
    std::vector<BatchSpec> columns;
    auto add_column = [&columns](const QString& header, std::function<QString(const BatchRow&)> text) {
        columns.push_back({header, std::move(text), nullptr, nullptr, nullptr});
    };
    add_column(tr("文件"), [](const BatchRow& row) { return row.cells.path; });
    add_column(tr("状态"), [](const BatchRow& row) { return row.cells.status; });
    add_column(tr("评分"), [](const BatchRow& row) { return QString::number(row.cells.score, 'f', 1); });
    add_column(tr("结论"), [](const BatchRow& row) { return row.cells.verdict; });
    add_column(tr("致命"), [](const BatchRow& row) { return QString::number(row.cells.critical); });
    add_column(tr("错误"), [](const BatchRow& row) { return QString::number(row.cells.error_count); });
    add_column(tr("警告"), [](const BatchRow& row) { return QString::number(row.cells.warning); });
    add_column(tr("提示"), [](const BatchRow& row) { return QString::number(row.cells.info); });
    add_column(tr("耗时(ms)"), [](const BatchRow& row) { return QString::number(row.cells.elapsed_ms, 'f', 0); });
    add_column(tr("输出"), [](const BatchRow& row) { return row.cells.output_path; });

    batch_model_ = new RecordTableModel<BatchRow>(std::move(columns), this);
    batch_proxy_ = new BatchSortProxyModel(this);
    batch_proxy_->setSourceModel(batch_model_);
    // 筛选谓词一开始就装上（"全部状态 / 全部严重度"下它恒为真），这样之后只有下拉变化
    // 时才需要重装，扫描中被筛掉的行也不会先进再被隐藏。
    ReapplyFilter();

    batch_table_ = new QTableView(batch_box);
    batch_table_->setModel(batch_proxy_);
    batch_table_->verticalHeader()->setVisible(false);
    batch_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    batch_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    batch_table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    batch_table_->setColumnWidth(0, 260);
    batch_table_->setMinimumHeight(220);
    // 排序默认关：扫描中每插入一行都会触发整表重排（几百个文件就是 O(n^2 log n)，
    // 界面直接卡死）。跑完由 SetBusy(false) 打开，届时用户点表头即可按列排序。
    batch_table_->setSortingEnabled(false);
    // setSortingEnabled(true) 会按表头当前的排序指示立即排一次，而 QHeaderView 的
    // 默认指示是降序（实测）—— 不钉的话扫描一结束行序会莫名倒过来。钉在文件名升序，
    // 用户点过别的表头后指示随之更新，之后的扫描按用户上次的选择排。
    batch_table_->horizontalHeader()->setSortIndicator(0, Qt::AscendingOrder);
    // 数值列（评分/计数/耗时）右对齐：与旧实现逐格 setTextAlignment 的观感一致。
    auto* numeric_delegate = new NumericAlignDelegate(batch_table_);
    for (const int column : {2, 4, 5, 6, 7, 8})
        batch_table_->setItemDelegateForColumn(column, numeric_delegate);
    batch_layout->addWidget(batch_table_);

    // 选中行详情：十列表格装不下"为什么失败 / 问题清单"，选中一行在这里展开。
    // keep_reports=false（见 RunBatch）时问题清单为空，详情退化为状态+计数+路径。
    batch_detail_ = new QLabel(tr("选中表格中的一行查看详情"), batch_box);
    batch_detail_->setWordWrap(true);
    batch_detail_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    batch_detail_->setMinimumHeight(80);
    batch_layout->addWidget(batch_detail_);

    // 报告本体默认不驻留内存（keep_reports=false，见 RunBatch），详情标签只能给摘要；
    // 要看完整的问题清单，就打开这一行落盘的报告文件。
    QHBoxLayout* detail_actions = new QHBoxLayout();
    detail_actions->addStretch();
    compare_current_button_ = new QPushButton(tr("与当前文件对比"), batch_box);
    compare_current_button_->setEnabled(false);
    compare_current_button_->setToolTip(tr("以主界面当前打开的文件为左侧，与该行文件逐字段对比"));
    connect(compare_current_button_, &QPushButton::clicked, this, &BatchScanView::OnCompareSelectedWithCurrent);
    detail_actions->addWidget(compare_current_button_);
    open_report_button_ = new QPushButton(tr("打开报告文件"), batch_box);
    open_report_button_->setEnabled(false);
    open_report_button_->setToolTip(tr("打开该条目落盘的报告文件 —— 完整问题清单在里面"));
    connect(open_report_button_, &QPushButton::clicked, this, &BatchScanView::OnOpenSelectedReport);
    detail_actions->addWidget(open_report_button_);
    batch_layout->addLayout(detail_actions);

    layout->addWidget(batch_box);

    connect(batch_status_filter_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &BatchScanView::OnFilterChanged);
    connect(batch_severity_filter_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &BatchScanView::OnFilterChanged);
    // 选中状态由选择模型发信号（QTableView 没有 QTableWidget::itemSelectionChanged）。
    connect(batch_table_->selectionModel(), &QItemSelectionModel::selectionChanged, this,
            &BatchScanView::OnSelectionChanged);
}

QString BatchScanView::DirectoryText() const {
    return batch_dir_edit_ ? batch_dir_edit_->text() : QString();
}

BatchScanView::Settings BatchScanView::CurrentSettings() const {
    Settings settings;
    settings.out_dir = batch_out_edit_ ? batch_out_edit_->text().trimmed().toStdString() : std::string();
    settings.extensions = ParseExtensionList(batch_ext_edit_ ? batch_ext_edit_->text().trimmed() : QString());
    settings.jobs = jobs_spin_ ? jobs_spin_->value() : 4;
    settings.recursive = recursive_check_ ? recursive_check_->isChecked() : true;
    settings.timeout_seconds = timeout_spin_ ? timeout_spin_->value() : 0;
    settings.idle_timeout_seconds = idle_timeout_spin_ ? idle_timeout_spin_->value() : 120;
    settings.visual_qc = visual_qc_check_ ? visual_qc_check_->isChecked() : false;
    return settings;
}

void BatchScanView::BeginScan() {
    batch_results_.clear();
    if (batch_model_)
        batch_model_->Clear();
    if (batch_progress_)
        batch_progress_->setValue(0);
    SetSummaryText(tr("正在扫描目录…"));
    ResetDetail();
}

void BatchScanView::AppendResult(const qc::BatchQcItemResult& item) {
    if (!batch_model_)
        return;
    const int result_index = static_cast<int>(batch_results_.size());
    batch_results_.push_back(item);
    // 一次一条：上层的完成回调本来就是逐条进 UI 线程（见 RunBatch 的 PostUiUpdate），
    // 攒批没有收益；增量插入只通知视图新增的这一行。
    batch_model_->AppendRecords({BatchRow{MakeBatchRowCells(item), result_index}});
}

int BatchScanView::RowCount() const {
    // 已追加的条数，与旧 QTableWidget::rowCount 同义（**不是**筛选后的可见行数）——
    // 面板用它算进度。
    return batch_model_ ? static_cast<int>(batch_model_->record_count()) : 0;
}

void BatchScanView::SetProgress(int finished, int total) {
    if (!batch_progress_)
        return;
    batch_progress_->setRange(0, std::max(1, total));
    batch_progress_->setValue(finished);
}

void BatchScanView::SetSummaryText(const QString& text) {
    if (batch_summary_label_)
        batch_summary_label_->setText(text);
}

void BatchScanView::AppendSummaryNote(const QString& text) {
    if (!batch_summary_label_ || text.isEmpty())
        return;
    const QString current = batch_summary_label_->text();
    // 同一条提示只加一次：模板在多个入口（下拉/加载文件）切换时可能重复触发。
    if (current.contains(text))
        return;
    batch_summary_label_->setText(current.isEmpty() ? text : current + "\n" + text);
}

QString BatchScanView::SummaryText() const {
    return batch_summary_label_ ? batch_summary_label_->text() : QString();
}

void BatchScanView::ResetDetail() {
    if (batch_detail_)
        batch_detail_->setText(tr("选中表格中的一行查看详情"));
}

void BatchScanView::SetBusy(bool busy) {
    if (start_button_)
        start_button_->setEnabled(!busy);
    if (cancel_button_)
        cancel_button_->setEnabled(busy);
    if (rerun_failed_button_)
        rerun_failed_button_->setEnabled(!busy && HasFailedResults());
    // 排序随扫描状态切换：扫描中关掉（每插一行整表重排一次，几百个文件能卡死界面），
    // 结束后打开（打开时会按当前排序指示立即排一次，用户也可再点表头改排法）。
    if (batch_table_ && batch_proxy_) {
        if (busy) {
            batch_table_->setSortingEnabled(false);
            // 只关表的排序开关不够：代理还在按上一次的列动态排序，所以显式 sort(-1)
            // 恢复源顺序（= 追加顺序），并关掉动态排序避免插入时又排一次。
            batch_proxy_->setDynamicSortFilter(false);
            batch_proxy_->sort(-1);
        } else {
            batch_table_->setSortingEnabled(true);
            batch_proxy_->setDynamicSortFilter(true);
        }
    }
}

bool BatchScanView::HasFailedResults() const {
    for (const auto& item : batch_results_) {
        switch (item.status) {
        case qc::BatchItemStatus::Failed:
        case qc::BatchItemStatus::TimedOut:
        case qc::BatchItemStatus::ExportFailed:
        case qc::BatchItemStatus::Cancelled:
            return true;
        default:
            break;
        }
    }
    return false;
}

void BatchScanView::LoadPersistedSettings() {
    QSettings settings;
    // 全部按"没有就保留当前默认值"读取，避免升级后旧配置把新字段置空。
    const QString directory = settings.value(QStringLiteral("qc/batch/directory")).toString();
    if (!directory.isEmpty())
        batch_dir_edit_->setText(directory);
    const QString extensions = settings.value(QStringLiteral("qc/batch/extensions")).toString();
    if (!extensions.isEmpty())
        batch_ext_edit_->setText(extensions);
    const QString out_dir = settings.value(QStringLiteral("qc/batch/out_dir")).toString();
    if (!out_dir.isEmpty())
        batch_out_edit_->setText(out_dir);

    if (jobs_spin_)
        jobs_spin_->setValue(settings.value(QStringLiteral("qc/batch/jobs"), jobs_spin_->value()).toInt());
    if (timeout_spin_)
        timeout_spin_->setValue(
            settings.value(QStringLiteral("qc/batch/timeout_seconds"), timeout_spin_->value()).toInt());
    if (idle_timeout_spin_)
        idle_timeout_spin_->setValue(
            settings.value(QStringLiteral("qc/batch/idle_timeout_seconds"), idle_timeout_spin_->value()).toInt());
    if (visual_qc_check_)
        visual_qc_check_->setChecked(
            settings.value(QStringLiteral("qc/batch/visual_qc"), visual_qc_check_->isChecked()).toBool());
    if (recursive_check_)
        recursive_check_->setChecked(
            settings.value(QStringLiteral("qc/batch/recursive"), recursive_check_->isChecked()).toBool());
}

void BatchScanView::SavePersistedSettings() const {
    QSettings settings;
    settings.setValue(QStringLiteral("qc/batch/directory"), batch_dir_edit_ ? batch_dir_edit_->text() : QString());
    settings.setValue(QStringLiteral("qc/batch/extensions"), batch_ext_edit_ ? batch_ext_edit_->text() : QString());
    settings.setValue(QStringLiteral("qc/batch/out_dir"), batch_out_edit_ ? batch_out_edit_->text() : QString());
    settings.setValue(QStringLiteral("qc/batch/jobs"), jobs_spin_ ? jobs_spin_->value() : 4);
    settings.setValue(QStringLiteral("qc/batch/timeout_seconds"), timeout_spin_ ? timeout_spin_->value() : 0);
    settings.setValue(QStringLiteral("qc/batch/idle_timeout_seconds"),
                      idle_timeout_spin_ ? idle_timeout_spin_->value() : 120);
    settings.setValue(QStringLiteral("qc/batch/visual_qc"), visual_qc_check_ && visual_qc_check_->isChecked());
    settings.setValue(QStringLiteral("qc/batch/recursive"), !recursive_check_ || recursive_check_->isChecked());
}

void BatchScanView::OnPickDirectory() {
    const QString path = QFileDialog::getExistingDirectory(this, tr("选择批量扫描目录"));
    if (!path.isEmpty())
        batch_dir_edit_->setText(path);
}

void BatchScanView::OnPickOutputDirectory() {
    const QString path = QFileDialog::getExistingDirectory(this, tr("选择报告输出目录"));
    if (!path.isEmpty())
        batch_out_edit_->setText(path);
}

void BatchScanView::OnOpenOutputDirectory() {
    const QString path = batch_out_edit_ ? batch_out_edit_->text().trimmed() : QString();
    if (path.isEmpty())
        return;
    const QFileInfo info(path);
    if (!info.exists() || !info.isDir()) {
        QMessageBox::information(this, tr("目录不存在"), tr("报告输出目录还不存在：%1").arg(path));
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(info.absoluteFilePath()));
}

bool BatchScanView::RowVisible(const qc::BatchQcItemResult& item) const {
    if (!batch_status_filter_ || !batch_severity_filter_)
        return true;
    return BatchMatchesStatusFilter(batch_status_filter_->currentData().toInt(), item.status) &&
           BatchMatchesSeverityFilter(batch_severity_filter_->currentData().toInt(), item);
}

bool BatchScanView::RowVisibleAt(int result_index) const {
    if (result_index < 0 || result_index >= static_cast<int>(batch_results_.size()))
        return false;
    return RowVisible(batch_results_[static_cast<std::size_t>(result_index)]);
}

void BatchScanView::OnFilterChanged() {
    ReapplyFilter();
}

void BatchScanView::ReapplyFilter() {
    if (!batch_model_)
        return;
    // 筛选整表 reset 一次算完可见行，不再逐行 setRowHidden（旧实现每行一次视口重算，
    // 几百上千行时切换下拉会看见逐行闪）。reset 会清掉选择 —— 旧实现里"当前选中行
    // 被筛掉就清空选择"由此天然成立，不需要额外代码。
    batch_model_->SetFilter([this](const BatchRow& row) { return RowVisibleAt(row.result_index); });
}

void BatchScanView::OnSelectionChanged() {
    if (!batch_table_ || !batch_model_ || !batch_proxy_ || !batch_detail_)
        return;
    // 先回到"未选中"态：下面只有真的定位到一条结果时才会把详情和按钮填回来。
    if (open_report_button_) {
        open_report_button_->setEnabled(false);
        open_report_button_->setProperty("reportPath", QString());
    }
    if (compare_current_button_) {
        compare_current_button_->setEnabled(false);
        compare_current_button_->setProperty("comparePath", QString());
    }
    const QItemSelectionModel* selection = batch_table_->selectionModel();
    const QModelIndexList selected = selection ? selection->selectedRows() : QModelIndexList();
    if (selected.isEmpty()) {
        ResetDetail();
        return;
    }
    // 视图行号是代理行，必须先映射回源行再取记录 —— 排序/筛选之后两者的行号不一致。
    const BatchRow* row = batch_model_->RecordAt(batch_proxy_->mapToSource(selected.first()).row());
    if (!row || row->result_index < 0 || row->result_index >= static_cast<int>(batch_results_.size())) {
        ResetDetail();
        return;
    }
    ShowDetail(row->result_index);
}

void BatchScanView::ShowDetail(int result_index) {
    if (!batch_detail_ || result_index < 0 || result_index >= static_cast<int>(batch_results_.size())) {
        return;
    }
    const qc::BatchQcItemResult& item = batch_results_[result_index];
    // 详情文本的口径（含 ExportFailed 的专门说明、问题清单）在 batch_result_model.h。
    batch_detail_->setText(BatchDetailText(item));

    // 报告文件按选中行走：路径存在按钮的 property 上，省一个只为了传参的成员。
    if (open_report_button_) {
        const QString output = QString::fromStdString(item.output_path);
        open_report_button_->setProperty("reportPath", output);
        open_report_button_->setEnabled(!output.isEmpty());
    }
    // 对比只对分析成功的条目开放：失败项没有可比较的结果，重新分析也大概率同样失败。
    if (compare_current_button_) {
        const QString path = QString::fromStdString(item.path);
        compare_current_button_->setProperty("comparePath", path);
        compare_current_button_->setEnabled(item.HasReport() && !path.isEmpty());
    }
}

void BatchScanView::OnCompareSelectedWithCurrent() {
    const QString path =
        compare_current_button_ ? compare_current_button_->property("comparePath").toString() : QString();
    if (!path.isEmpty())
        emit CompareWithCurrentRequested(path);
}

void BatchScanView::OnOpenSelectedReport() {
    const QString path = open_report_button_ ? open_report_button_->property("reportPath").toString() : QString();
    if (path.isEmpty())
        return;
    if (!QFileInfo::exists(path)) {
        QMessageBox::warning(this, tr("报告文件不存在"), tr("该条目的报告文件已不在原处:\n%1").arg(path));
        return;
    }
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
        QMessageBox::warning(this, tr("打不开报告文件"), tr("系统没有为这类文件关联打开方式:\n%1").arg(path));
    }
}

} // namespace ui
} // namespace videoeye
