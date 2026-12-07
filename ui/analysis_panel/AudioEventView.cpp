#include "ui/analysis_panel/AudioEventView.h"

#include <QAbstractItemView>
#include <QColor>
#include <QHeaderView>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

#include "ui/analysis_panel/AnalysisPageSupport.h"
#include "ui/charts/ChartDecimation.h"

namespace videoeye {
namespace ui {

AudioEventView::AudioEventView(QWidget* parent) : QWidget(parent) {
    SetupUi();
}

void AudioEventView::SetupUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(2, 2, 2, 2);

    event_chart_ = new MetricChartWidget(this);
    event_chart_->SetTitle(tr("静音段（方波）/ 掉音（方块）/ 脉冲（圆点）/ 削波（三角）"));
    silence_series_ = event_chart_->AddLineSeries(tr("静音段"), QColor("#1e88e5"));
    dropout_series_ = event_chart_->AddScatterSeries(tr("短促掉音"), QColor("#00acc1"));
    dropout_series_->SetMarkerSize(8.0);
    dropout_series_->SetMarkerShape(ChartMarkerShape::Rectangle);
    click_series_ = event_chart_->AddScatterSeries(tr("采样级脉冲"), QColor("#fb8c00"));
    click_series_->SetMarkerSize(7.0);
    click_series_->SetMarkerShape(ChartMarkerShape::Circle);
    clip_series_ = event_chart_->AddScatterSeries(tr("削波"), QColor("#e53935"));
    clip_series_->SetMarkerSize(9.0);
    clip_series_->SetMarkerShape(ChartMarkerShape::Triangle);
    clip_series_->SetBorderColor(QColor("#e53935"));
    event_axis_x_ = event_chart_->AxisX();
    event_axis_y_ = event_chart_->AxisY();
    event_axis_x_->SetTitleText(tr("时间 (s)"));
    event_axis_y_->SetTitleText(tr("静音 0/1 ｜ 掉音 0.4 ｜ 脉冲 1.2 ｜ 削波 1.5"));
    event_axis_y_->SetRange(-0.2, 1.8);
    event_chart_->setMinimumHeight(180);
    layout->addWidget(event_chart_);

    QLabel* clip_hint = new QLabel(tr("点击任意一行跳转到该位置。"), this);
    layout->addWidget(clip_hint);
    clip_table_ = new QTableWidget(0, 5, this);
    clip_table_->setHorizontalHeaderLabels({tr("起始"), tr("结束"), tr("声道"), tr("削波样本"), tr("峰值 dBFS")});
    clip_table_->verticalHeader()->setVisible(false);
    clip_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    clip_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    clip_table_->horizontalHeader()->setStretchLastSection(true);
    clip_table_->setMinimumHeight(120);
    connect(clip_table_, &QTableWidget::cellClicked, this, &AudioEventView::OnClipCellClicked);
    layout->addWidget(clip_table_);

    silence_table_ = new QTableWidget(0, 4, this);
    silence_table_->setHorizontalHeaderLabels({tr("起始"), tr("结束"), tr("时长(s)"), tr("平均 RMS dBFS")});
    silence_table_->verticalHeader()->setVisible(false);
    silence_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    silence_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    silence_table_->horizontalHeader()->setStretchLastSection(true);
    silence_table_->setMinimumHeight(120);
    connect(silence_table_, &QTableWidget::cellClicked, this, &AudioEventView::OnSilenceCellClicked);
    layout->addWidget(silence_table_);

    // 短促异常表：掉音（5~500 ms）与采样级脉冲在同一张表里，用「类型」区分。
    // 5 列且首列不是「起始」，不会与上面两张表在测试/布局查找时混淆。
    short_event_table_ = new QTableWidget(0, 5, this);
    short_event_table_->setHorizontalHeaderLabels({tr("类型"), tr("起始"), tr("时长(s)"), tr("声道"), tr("幅度 dBFS")});
    short_event_table_->verticalHeader()->setVisible(false);
    short_event_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    short_event_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    short_event_table_->horizontalHeader()->setStretchLastSection(true);
    short_event_table_->setMinimumHeight(110);
    connect(short_event_table_, &QTableWidget::cellClicked, this, &AudioEventView::OnShortEventCellClicked);
    layout->addWidget(short_event_table_);
}

void AudioEventView::SetResult(const model::AnalysisResult* result) {
    result_ = result;

    silence_series_->Clear();
    clip_series_->Clear();
    dropout_series_->Clear();
    click_series_->Clear();
    if (result != nullptr && result->audio_qc.analyzed) {
        const auto& qc = result->audio_qc;
        // 静音段画成方波；掉音/脉冲/削波分别画在不同高度
        {
            SeriesBatch silence(silence_series_);
            silence.Reserve(static_cast<int>(qc.silence_ranges.size() * 4));
            for (const auto& range : qc.silence_ranges) {
                silence.Add(range.start_seconds, 0.0);
                silence.Add(range.start_seconds, 1.0);
                silence.Add(range.end_seconds, 1.0);
                silence.Add(range.end_seconds, 0.0);
            }
        }
        {
            SeriesBatch dropouts(dropout_series_);
            dropouts.Reserve(static_cast<int>(qc.dropout_events.size()));
            for (const auto& event : qc.dropout_events) {
                dropouts.Add(event.start_seconds, 0.4);
            }
        }
        {
            SeriesBatch clicks(click_series_);
            clicks.Reserve(static_cast<int>(qc.click_events.size()));
            for (const auto& event : qc.click_events) {
                clicks.Add(event.timestamp_seconds, 1.2);
            }
        }
        {
            SeriesBatch clip(clip_series_);
            clip.Reserve(static_cast<int>(qc.clipping_events.size()));
            for (const auto& event : qc.clipping_events) {
                clip.Add(event.start_seconds, 1.5);
            }
        }
        const double span = std::max(1.0, qc.duration_seconds);
        event_axis_x_->SetRange(0.0, span);
    }

    RebuildClipTable();
    RebuildSilenceTable();
    RebuildShortEventTable();
}

int AudioEventView::ClipRows() const {
    return clip_table_ ? clip_table_->rowCount() : 0;
}

int AudioEventView::SilenceRows() const {
    return silence_table_ ? silence_table_->rowCount() : 0;
}

int AudioEventView::ShortEventRows() const {
    return short_event_table_ ? short_event_table_->rowCount() : 0;
}

void AudioEventView::RebuildClipTable() {
    if (!clip_table_)
        return;
    clip_table_->setRowCount(0);
    if (result_ == nullptr)
        return;
    const auto& qc = result_->audio_qc;
    const int rows = std::min<int>(static_cast<int>(qc.clipping_events.size()), 2000);
    clip_table_->setRowCount(rows);
    for (int i = 0; i < rows; ++i) {
        const auto& e = qc.clipping_events[static_cast<size_t>(i)];
        SetTableItemText(clip_table_, i, 0, QString::number(e.start_seconds, 'f', 3));
        SetTableItemText(clip_table_, i, 1, QString::number(e.end_seconds, 'f', 3));
        QString channel = (e.channel < 0)
                              ? tr("全部")
                              : QString::fromStdString(e.channel < static_cast<int>(qc.channels.size())
                                                           ? qc.channels[static_cast<size_t>(e.channel)].name
                                                           : std::string());
        SetTableItemText(clip_table_, i, 2, channel);
        SetTableItemText(clip_table_, i, 3, QString::number(e.sample_count));
        SetTableItemText(clip_table_, i, 4,
                         QString::number(e.peak > 0.0 ? 20.0 * std::log10(e.peak) : model::kSilenceLevelDb, 'f', 2));
    }
}

void AudioEventView::RebuildSilenceTable() {
    if (!silence_table_)
        return;
    silence_table_->setRowCount(0);
    if (result_ == nullptr)
        return;
    const auto& qc = result_->audio_qc;
    const int rows = std::min<int>(static_cast<int>(qc.silence_ranges.size()), 2000);
    silence_table_->setRowCount(rows);
    for (int i = 0; i < rows; ++i) {
        const auto& r = qc.silence_ranges[static_cast<size_t>(i)];
        SetTableItemText(silence_table_, i, 0, QString::number(r.start_seconds, 'f', 3));
        SetTableItemText(silence_table_, i, 1, QString::number(r.end_seconds, 'f', 3));
        SetTableItemText(silence_table_, i, 2, QString::number(r.duration_seconds, 'f', 3));
        SetTableItemText(silence_table_, i, 3, QString::number(r.rms_dbfs, 'f', 1));
    }
}

void AudioEventView::OnClipCellClicked(int row, int) {
    if (result_ == nullptr || row < 0)
        return;
    const auto& events = result_->audio_qc.clipping_events;
    if (row >= static_cast<int>(events.size()))
        return;
    emit SeekRequested(events[static_cast<size_t>(row)].start_seconds);
}

void AudioEventView::OnSilenceCellClicked(int row, int) {
    if (result_ == nullptr || row < 0)
        return;
    const auto& ranges = result_->audio_qc.silence_ranges;
    if (row >= static_cast<int>(ranges.size()))
        return;
    emit SeekRequested(ranges[static_cast<size_t>(row)].start_seconds);
}

void AudioEventView::RebuildShortEventTable() {
    if (!short_event_table_)
        return;
    short_event_table_->setRowCount(0);
    if (result_ == nullptr)
        return;
    const auto& qc = result_->audio_qc;
    const int dropout_count = std::min<int>(static_cast<int>(qc.dropout_events.size()), 2000);
    const int remaining = std::max(0, 2000 - dropout_count);
    const int click_count = std::min<int>(static_cast<int>(qc.click_events.size()), remaining);
    short_event_table_->setRowCount(dropout_count + click_count);

    auto channel_name = [&qc](int index) -> QString {
        if (index < 0)
            return tr("全部");
        if (index < static_cast<int>(qc.channels.size()) && !qc.channels[static_cast<size_t>(index)].name.empty())
            return QString::fromStdString(qc.channels[static_cast<size_t>(index)].name);
        return tr("Ch%1").arg(index + 1);
    };

    for (int i = 0; i < dropout_count; ++i) {
        const auto& e = qc.dropout_events[static_cast<size_t>(i)];
        SetTableItemText(short_event_table_, i, 0, tr("掉音"));
        SetTableItemText(short_event_table_, i, 1, QString::number(e.start_seconds, 'f', 3));
        SetTableItemText(short_event_table_, i, 2, QString::number(e.duration_seconds, 'f', 3));
        SetTableItemText(short_event_table_, i, 3, channel_name(e.channel));
        SetTableItemText(short_event_table_, i, 4, QStringLiteral("-"));
    }
    for (int i = 0; i < click_count; ++i) {
        const auto& e = qc.click_events[static_cast<size_t>(i)];
        const int row = dropout_count + i;
        const double dbfs = e.amplitude > 0.0 ? 20.0 * std::log10(e.amplitude) : model::kSilenceLevelDb;
        SetTableItemText(short_event_table_, row, 0, tr("脉冲"));
        SetTableItemText(short_event_table_, row, 1, QString::number(e.timestamp_seconds, 'f', 3));
        SetTableItemText(short_event_table_, row, 2, QStringLiteral("-"));
        SetTableItemText(short_event_table_, row, 3, channel_name(e.channel));
        SetTableItemText(short_event_table_, row, 4, QString::number(dbfs, 'f', 1));
    }
}

void AudioEventView::OnShortEventCellClicked(int row, int) {
    if (result_ == nullptr || row < 0)
        return;
    const auto& qc = result_->audio_qc;
    const int dropout_count = static_cast<int>(qc.dropout_events.size());
    if (row < dropout_count) {
        emit SeekRequested(qc.dropout_events[static_cast<size_t>(row)].start_seconds);
        return;
    }
    const int click_index = row - dropout_count;
    if (click_index >= 0 && click_index < static_cast<int>(qc.click_events.size()))
        emit SeekRequested(qc.click_events[static_cast<size_t>(click_index)].timestamp_seconds);
}

} // namespace ui
} // namespace videoeye
