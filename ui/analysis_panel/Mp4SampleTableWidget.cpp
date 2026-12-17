#include "ui/analysis_panel/Mp4SampleTableWidget.h"

#include <QAbstractItemView>
#include <QFile>
#include <QFileDialog>
#include <QFont>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTextStream>
#include <QVBoxLayout>

#include "ui/analysis_panel/AnalysisPageSupport.h"

#include "core/domain/model/ContainerStructureInfo.h"
#include "core/domain/model/Mp4ConsistencyIssue.h"

#include <QColor>
#include <QDateTime>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTabWidget>

#include <algorithm>
#include <functional>
#include <utility>
#include <vector>

namespace videoeye {
namespace ui {

Mp4SampleTableWidget::Mp4SampleTableWidget(QWidget* parent) : QWidget(parent) {
    SetupUi();
}

void Mp4SampleTableWidget::SetupUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(2);

    // 顶部: 轨道选择 + 联动提示
    QHBoxLayout* top = new QHBoxLayout();
    top->setContentsMargins(0, 0, 0, 0);
    top->setSpacing(8);
    QLabel* track_label = new QLabel(tr("轨道:"), this);
    track_label->setObjectName(QStringLiteral("FieldLabel"));
    top->addWidget(track_label);
    track_combo_ = new QComboBox(this);
    track_combo_->setMinimumWidth(240);
    track_combo_->setToolTip(tr("选择要展开样本的轨道（视频/音频/字幕等）"));
    top->addWidget(track_combo_);
    top->addStretch();
    focus_label_ = new QLabel(tr("点击左侧结构树的 stts/ctts/stss/stco/stsz 可联动本表"), this);
    focus_label_->setObjectName(QStringLiteral("HintLabel"));
    top->addWidget(focus_label_);
    layout->addLayout(top);

    summary_label_ = new QLabel(tr("样本表：未分析"), this);
    summary_label_->setObjectName(QStringLiteral("HintLabel"));
    summary_label_->setWordWrap(true);
    layout->addWidget(summary_label_);

    using SampleSpec = RecordTableModel<SampleRow>::ColumnSpec;
    // 异常行底色：红=会导致读不到数据/解码错乱，黄=可能影响兼容与体验。
    auto sample_background = [](const SampleRow& row) {
        if (row.error)
            return QColor("#5C1F1F");
        if (row.warn)
            return QColor("#5C4A1F");
        return QColor();
    };
    auto sample_tooltip = [](const SampleRow& row) { return row.problems; };

    std::vector<SampleSpec> sample_columns;
    auto add_column = [this, &sample_columns, &sample_background,
                       &sample_tooltip](const QString& header, std::function<QString(const SampleRow&)> text) {
        const int column = static_cast<int>(sample_columns.size());
        // 结构树联动的高亮列（stts/ctts/...）用蓝色前景，其余列不染色。
        sample_columns.push_back({header, std::move(text),
                                  [this, column](const SampleRow&) {
                                      return FocusColumns().contains(column) ? QColor("#58A6FF") : QColor();
                                  },
                                  sample_background, sample_tooltip});
    };
    add_column(tr("#"), [](const SampleRow& row) { return QString::number(row.sample->index); });
    add_column(tr("偏移"), [](const SampleRow& row) {
        return QString("0x%1").arg(static_cast<quint64>(row.sample->offset), 0, 16);
    });
    add_column(tr("DTS(s)"),
               [](const SampleRow& row) { return QString::number(row.sample->DtsSeconds(row.timescale), 'f', 4); });
    add_column(tr("PTS(s)"),
               [](const SampleRow& row) { return QString::number(row.sample->CtsSeconds(row.timescale), 'f', 4); });
    add_column(tr("ΔCTS(ms)"), [](const SampleRow& row) {
        return row.timescale > 0
                   ? QString::number(static_cast<double>(row.sample->cts_delta) * 1000.0 / row.timescale, 'f', 2)
                   : QString::number(row.sample->cts_delta);
    });
    add_column(tr("时长(ms)"), [](const SampleRow& row) {
        return row.timescale > 0
                   ? QString::number(static_cast<double>(row.sample->duration) * 1000.0 / row.timescale, 'f', 2)
                   : QString::number(row.sample->duration);
    });
    add_column(tr("大小(B)"),
               [](const SampleRow& row) { return QString::number(static_cast<quint64>(row.sample->size)); });
    add_column(tr("Chunk"), [](const SampleRow& row) {
        return QString("%1.%2").arg(row.sample->chunk_index).arg(row.sample->index_in_chunk);
    });
    add_column(tr("关键帧"),
               [](const SampleRow& row) { return row.sample->keyframe ? QString::fromUtf8("\u2713") : QString(); });

    sample_model_ = new RecordTableModel<SampleRow>(std::move(sample_columns), this);
    sample_table_ = new QTableView(this);
    sample_table_->setModel(sample_model_);
    sample_table_->horizontalHeader()->setStretchLastSection(true);
    sample_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    sample_table_->setAlternatingRowColors(true);
    sample_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    // 样式交给全局 QSS（QTableView 规则）：就地再写一套会把交替行色/表头字号
    // 改回更暗的本地值，与同页其它表不一致。

    // 底部: 一致性问题 + 分片列表
    QTabWidget* bottom = new QTabWidget(this);
    issue_table_ = new QTableWidget(0, 5, bottom);
    issue_table_->setHorizontalHeaderLabels({tr("级别"), tr("位置"), tr("问题"), tr("说明"), tr("建议")});
    issue_table_->horizontalHeader()->setStretchLastSection(true);
    issue_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    issue_table_->setAlternatingRowColors(true);
    issue_table_->verticalHeader()->setVisible(false);
    bottom->addTab(issue_table_, tr("一致性问题"));

    // 分片表同样走 model/view：分片数是"时长 ÷ 分片长度"，长节目可达数千条，
    // 逐格建 QTableWidgetItem 是最容易忽略的那笔内存（8 列 = 8×N 个堆对象）。
    using FragmentSpec = RecordTableModel<FragmentRow>::ColumnSpec;
    auto fragment_background = [](const FragmentRow& row) { return row.incomplete ? QColor("#5C4A1F") : QColor(); };
    auto fragment_tooltip = [](const FragmentRow& row) {
        return row.incomplete ? tr("分片缺少 tfdt 或数据偏移信息，样本定位不可信") : QString();
    };
    std::vector<FragmentSpec> fragment_columns;
    auto add_fragment_column = [&fragment_columns, &fragment_background, &fragment_tooltip](
                                   const QString& header, std::function<QString(const FragmentRow&)> text) {
        fragment_columns.push_back({header, std::move(text), nullptr, fragment_background, fragment_tooltip});
    };
    add_fragment_column(tr("#"), [](const FragmentRow& row) { return QString::number(row.fragment->index); });
    add_fragment_column(tr("序号"),
                        [](const FragmentRow& row) { return QString::number(row.fragment->sequence_number); });
    add_fragment_column(tr("Track"), [](const FragmentRow& row) { return QString::number(row.fragment->track_id); });
    add_fragment_column(tr("偏移"), [](const FragmentRow& row) {
        return QString("0x%1").arg(static_cast<quint64>(row.fragment->offset), 0, 16);
    });
    add_fragment_column(tr("tfdt"), [](const FragmentRow& row) {
        return row.fragment->has_tfdt ? QString::number(static_cast<quint64>(row.fragment->base_media_decode_time))
                                      : tr("缺失");
    });
    add_fragment_column(tr("时长"), [](const FragmentRow& row) {
        const quint64 duration = static_cast<quint64>(row.fragment->duration);
        return row.timescale > 0 ? QString("%1 (%2 s)")
                                       .arg(QString::number(duration))
                                       .arg(QString::number(static_cast<double>(duration) / row.timescale, 'f', 3))
                                 : QString::number(duration);
    });
    add_fragment_column(tr("样本数"),
                        [](const FragmentRow& row) { return QString::number(row.fragment->sample_count); });
    add_fragment_column(tr("字节数"), [](const FragmentRow& row) {
        return QString::number(static_cast<quint64>(row.fragment->total_size));
    });

    fragment_model_ = new RecordTableModel<FragmentRow>(std::move(fragment_columns), this);
    fragment_table_ = new QTableView(bottom);
    fragment_table_->setModel(fragment_model_);
    fragment_table_->horizontalHeader()->setStretchLastSection(true);
    fragment_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    fragment_table_->setAlternatingRowColors(true);
    fragment_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    bottom->addTab(fragment_table_, tr("分片 (moof)"));

    QSplitter* splitter = new QSplitter(Qt::Vertical, this);
    splitter->addWidget(sample_table_);
    splitter->addWidget(bottom);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    splitter->setChildrenCollapsible(false);
    layout->addWidget(splitter, 1);

    connect(track_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &Mp4SampleTableWidget::OnTrackChanged);
}

void Mp4SampleTableWidget::SetSamples(const model::Mp4SampleTableResult& samples) {
    samples_ = samples;
    focus_box_.clear();
    {
        const QSignalBlocker blocker(track_combo_);
        track_combo_->clear();
        for (const auto& t : samples_.tracks) {
            QString label = QString("Track %1 (%2").arg(t.track_id).arg(QString::fromStdString(t.type));
            if (!t.codec.empty()) {
                label += " / " + QString::fromStdString(t.codec);
            }
            label += QString(") · %1 样本").arg(t.stsz_sample_count);
            track_combo_->addItem(label, static_cast<quint32>(t.track_id));
        }
    }
    UpdateSummary();
    RebuildSampleTable();
    RebuildIssueTable();
    RebuildFragmentTable();
}

void Mp4SampleTableWidget::SetFocusBox(const QString& box) {
    focus_box_ = box;
    const bool is_fragment_box =
        (box == "moof" || box == "traf" || box == "tfhd" || box == "tfdt" || box == "trun" || box == "mfhd");
    if (is_fragment_box) {
        focus_label_->setText(tr("已联动：%1（分片信息见下方「分片 (moof)」）").arg(box));
    } else {
        focus_label_->setText(tr("已联动：%1（高亮关联列）").arg(box));
    }
    RebuildSampleTable();
}

void Mp4SampleTableWidget::ShowFragmentTab() {
    if (auto* bottom = qobject_cast<QTabWidget*>(fragment_table_->parentWidget())) {
        bottom->setCurrentWidget(fragment_table_);
    }
}

void Mp4SampleTableWidget::UpdateSummary() {
    const auto& r = samples_;
    if (!r.valid) {
        summary_label_->setText(tr("样本表：未分析（文件不是 MP4/MOV，或容器解析失败）"));
        summary_label_->setStyleSheet(QString());
        return;
    }

    QString order;
    for (const auto& box : r.top_level_order) {
        if (!order.isEmpty())
            order += " → ";
        order += QString::fromStdString(box);
    }
    const int errors = r.CountIssues(model::IssueSeverity::Error) + r.CountIssues(model::IssueSeverity::Critical);
    const int warnings = r.CountIssues(model::IssueSeverity::Warning);
    const int infos = r.CountIssues(model::IssueSeverity::Info);

    summary_label_->setText(
        QString("文件 %1 字节 | 顶层: %2 | moov: %3 | faststart: %4 | 分片: %5 (sidx %6 / styp %7) | "
                "问题: 错误 %8 / 警告 %9 / 提示 %10")
            .arg(QString::number(static_cast<quint64>(r.file_size)))
            .arg(order.isEmpty() ? "-" : order)
            .arg(r.moov_size > 0 ? QString("0x%1 (%2 B)")
                                       .arg(static_cast<quint64>(r.moov_offset), 0, 16)
                                       .arg(QString::number(static_cast<quint64>(r.moov_size)))
                                 : tr("无"))
            .arg(r.IsFastStart() ? tr("是") : tr("否"))
            .arg(r.fragments.size())
            .arg(r.sidx_count)
            .arg(r.styp_count)
            .arg(errors)
            .arg(warnings)
            .arg(infos));
    summary_label_->setStyleSheet(errors > 0 ? "color: #F85149;"
                                             : (warnings > 0 ? "color: #D29922;" : "color: #3FB950;"));
}

void Mp4SampleTableWidget::RebuildSampleTable() {
    if (sample_table_ == nullptr || sample_model_ == nullptr)
        return;
    sample_model_->Clear();
    if (!samples_.valid)
        return;

    const int track_index = track_combo_->currentIndex();
    if (track_index < 0 || track_index >= static_cast<int>(samples_.tracks.size()))
        return;
    const model::Mp4TrackSampleTable& track = samples_.tracks[track_index];
    if (track.samples.empty())
        return;

    // 结构树点了 stss 时只看关键帧；过滤交给模型，切换联动只重算可见行。
    const bool keyframe_only = (focus_box_ == "stss");
    sample_model_->SetFilter([keyframe_only](const SampleRow& row) {
        return !keyframe_only || (row.sample != nullptr && row.sample->keyframe);
    });

    constexpr size_t kMaxSampleRows = 5000; // UI 安全上限（样本本身可按 options 截断）

    std::vector<SampleRow> rows;
    rows.reserve(std::min(track.samples.size(), kMaxSampleRows));
    for (const auto& s : track.samples) {
        if (rows.size() >= kMaxSampleRows)
            break;

        SampleRow row;
        row.sample = &s;
        row.timescale = track.media_timescale;

        // 异常标记: 红=会导致读不到数据/解码错乱，黄=可能影响兼容与体验
        QStringList reasons;
        auto note = [&reasons](const char* text) { reasons << QString::fromUtf8(text); };
        if (s.HasFlag(model::Mp4SampleFlags::kOffsetOutOfRange)) {
            row.error = true;
            note("偏移越过文件末尾");
        }
        if (s.HasFlag(model::Mp4SampleFlags::kDtsNotMonotonic)) {
            row.error = true;
            note("DTS 回退");
        }
        if (s.HasFlag(model::Mp4SampleFlags::kNegativeCts)) {
            row.warn = true;
            note("合成时间为负");
        }
        if (s.HasFlag(model::Mp4SampleFlags::kZeroSize)) {
            row.warn = true;
            note("大小为 0");
        }
        if (s.HasFlag(model::Mp4SampleFlags::kZeroDuration)) {
            row.warn = true;
            note("时长为 0");
        }
        if (s.HasFlag(model::Mp4SampleFlags::kChunkDiscontinuity)) {
            row.warn = true;
            note("chunk 内偏移不连续");
        }
        row.problems = reasons.join(" / ");
        rows.push_back(std::move(row));
    }
    sample_model_->AppendRecords(std::move(rows));

    // resizeColumnsToContents 要逐行算文本宽度 (5000 行 × 9 列 ≈ 300ms),
    // 行数多时改用固定列宽, 把主线程还给用户。
    if (sample_model_->rowCount() <= 1000) {
        sample_table_->resizeColumnsToContents();
    } else {
        static const int kColumnWidths[] = {70, 110, 90, 90, 80, 80, 80, 90, 60};
        for (int c = 0; c < sample_model_->columnCount() && c < 9; ++c) {
            sample_table_->setColumnWidth(c, kColumnWidths[c]);
        }
    }
}

QVector<int> Mp4SampleTableWidget::FocusColumns() const {
    if (focus_box_ == "stts")
        return {2, 5};
    if (focus_box_ == "ctts")
        return {3, 4};
    if (focus_box_ == "stsz")
        return {6};
    if (focus_box_ == "stsc")
        return {7};
    if (focus_box_ == "stco" || focus_box_ == "co64")
        return {1, 7};
    if (focus_box_ == "stss")
        return {8};
    return {};
}

void Mp4SampleTableWidget::RebuildIssueTable() {
    issue_table_->setRowCount(0);
    if (!samples_.valid)
        return;

    int row = 0;
    for (const auto& issue : samples_.issues) {
        issue_table_->insertRow(row);
        auto set = [&](int col, const QString& text) { issue_table_->setItem(row, col, new QTableWidgetItem(text)); };
        set(0, QString::fromUtf8(model::ToString(issue.severity)));

        QString where = tr("文件级");
        if (issue.track_id >= 0) {
            where = QString("Track %1").arg(issue.track_id);
        } else if (issue.fragment_index >= 0) {
            where = QString("分片 #%1").arg(issue.fragment_index);
        }
        if (issue.has_sample_index)
            where += QString(" @样本#%1").arg(issue.sample_index);
        if (issue.occurrence_count > 1)
            where += QString(" ×%1").arg(issue.occurrence_count);
        set(1, where);

        set(2, QString::fromStdString(issue.title));
        set(3, QString::fromStdString(issue.detail));
        set(4, QString::fromStdString(issue.suggestion));

        const QColor fg =
            (issue.severity == model::IssueSeverity::Error || issue.severity == model::IssueSeverity::Critical)
                ? QColor("#F85149")
                : (issue.severity == model::IssueSeverity::Warning ? QColor("#D29922") : QColor("#8B949E"));
        for (int c = 0; c < issue_table_->columnCount(); ++c) {
            if (auto* item = issue_table_->item(row, c))
                item->setForeground(fg);
        }
        ++row;
    }
    issue_table_->resizeColumnsToContents();
}

void Mp4SampleTableWidget::RebuildFragmentTable() {
    if (fragment_table_ == nullptr || fragment_model_ == nullptr)
        return;
    fragment_model_->Clear();
    if (!samples_.valid || samples_.fragments.empty())
        return;

    std::vector<FragmentRow> rows;
    rows.reserve(samples_.fragments.size());
    for (const auto& f : samples_.fragments) {
        FragmentRow row;
        row.fragment = &f;
        const model::Mp4TrackSampleTable* track = samples_.FindTrack(f.track_id);
        row.timescale = track ? track->media_timescale : samples_.movie_timescale;
        row.incomplete =
            !f.has_tfdt || (!f.base_data_offset_present && !f.default_base_is_moof && !f.trun_data_offset_present);
        rows.push_back(row);
    }
    fragment_model_->AppendRecords(std::move(rows));

    // 与样本表同口径：行数多时 resizeColumnsToContents 会逐行算文本宽度，改固定列宽。
    if (fragment_model_->rowCount() <= 1000) {
        fragment_table_->resizeColumnsToContents();
    } else {
        static const int kColumnWidths[] = {60, 70, 70, 110, 110, 110, 80, 100};
        for (int c = 0; c < fragment_model_->columnCount() && c < 8; ++c) {
            fragment_table_->setColumnWidth(c, kColumnWidths[c]);
        }
    }
}

void Mp4SampleTableWidget::OnTrackChanged(int) {
    RebuildSampleTable();
}

void Mp4SampleTableWidget::OnExportCsv() {
    if (!samples_.valid || samples_.tracks.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有可导出的 MP4 样本数据。"));
        return;
    }
    const int track_index = track_combo_->currentIndex();
    if (track_index < 0 || track_index >= static_cast<int>(samples_.tracks.size()))
        return;
    const model::Mp4TrackSampleTable& track = samples_.tracks[track_index];

    ExportCsvStream(
        this, tr("导出 MP4 样本表 CSV"),
        QString("videoeye_mp4_samples_track%1_%2.csv")
            .arg(track.track_id)
            .arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss")),
        [this, &track](QTextStream& out) {
            out << "index,offset,dts,pts,cts_delta,duration,size,chunk,index_in_chunk,keyframe,flags\n";
            const double ts = static_cast<double>(track.media_timescale);
            for (const auto& s : track.samples) {
                out << s.index << ',' << s.offset << ',' << QString::number(ts > 0 ? s.dts / ts : 0.0, 'f', 6) << ','
                    << QString::number(ts > 0 ? s.cts / ts : 0.0, 'f', 6) << ',' << s.cts_delta << ',' << s.duration
                    << ',' << s.size << ',' << s.chunk_index << ',' << s.index_in_chunk << ',' << (s.keyframe ? 1 : 0)
                    << ',' << s.flags << '\n';
            }
        },
        static_cast<int>(track.samples.size()));
}

} // namespace ui
} // namespace videoeye
