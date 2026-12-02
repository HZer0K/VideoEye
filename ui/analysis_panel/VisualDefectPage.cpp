#include "ui/analysis_panel/VisualDefectPage.h"

#include <QAbstractItemView>
#include <QColor>
#include <QFile>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPixmap>
#include <QPushButton>
#include <QStringList>
#include <QTextStream>
#include <QVBoxLayout>

#include "infrastructure/logging/PerfMetrics.h"
#include "ui/analysis_panel/AnalysisPageSupport.h"

#include <algorithm>
#include <cmath>

namespace videoeye {
namespace ui {

namespace {
// 采样点上限。够画抽稀后的曲线（kMaxChartPoints = 4000）就行 —— 1 小时视频
// 每秒一个采样点也才 3600 个，2 万是"开着高采样档也够用"的量级。
constexpr std::size_t kMaxQualitySamples = 20000;

// 缺陷条数上限。表格行数 = 条数，超限丢最早的。五千条足够覆盖任何正常素材的
// 问题清单（再多就说明阈值设得太松，该调阈值而不是堆列表）。
constexpr std::size_t kMaxDefectRecords = 5000;

// 同时保留的证据缩略图张数。
//
// 一张缩略图按 options 的小图尺寸算，典型几十 KB。全片留着就是几十 MB 起步，
// 而列表里能翻到的也就最近那一段 —— 这是本轮"长视频内存"里最容易失控的一项。
constexpr std::size_t kMaxEvidenceFrames = 200;
} // namespace

VisualDefectPage::VisualDefectPage(bool feature_checked, const model::VisualDefectOptions& options, QWidget* parent)
    : QWidget(parent), feature_checked_(feature_checked), options_(options) {
    SetupUi();
}

void VisualDefectPage::SetupUi() {
    // 页面本体就是 QWidget（外部 QStackedWidget 的一页），不再多包一层
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 2, 4, 4);
    layout->setSpacing(4);

    // 标题 + 启用开关
    {
        QWidget* row = new QWidget(this);
        QHBoxLayout* rl = new QHBoxLayout(row);
        rl->setContentsMargins(0, 0, 0, 0);
        // 标题只留页名：缺陷清单塞进括号会让标题在窄窗下折成两行，和下面的
        // 参数行、提示文字糊成一片（清单改放 tooltip）。
        QLabel* title = new QLabel(tr("画面质量"), row);
        title->setObjectName(QStringLiteral("PageTitle"));
        title->setToolTip(tr("黑场 / 冻结 / 马赛克 / 模糊 / 闪烁 / 过曝欠曝 / 色偏 / 隔行梳齿 / 黑边"));
        rl->addWidget(title);
        rl->addStretch();
        QCheckBox* toggle = new QCheckBox(tr("启用分析"), row);
        toggle->setObjectName(QStringLiteral("VisualDefectEnable"));
        toggle->setChecked(feature_checked_);
        toggle->setToolTip(tr("播放时对视频帧做画面体检，需要额外的降采样与边缘统计，默认关闭，按需开启。"));
        connect(toggle, &QCheckBox::toggled, this, [this](bool checked) {
            feature_checked_ = checked;
            emit FeatureToggled(checked);
        });
        rl->addWidget(toggle);
        // 页头唯一的「导出」入口：缺陷清单 CSV 与证据缩略图都收进这个菜单
        rl->addWidget(MakeExportMenuButton(
            row, {{tr("缺陷清单 CSV…"), [this]() { OnExportCsv(); }, tr("导出检测到的画面缺陷与时间点")},
                  {tr("证据缩略图…"), [this]() { OnExportEvidence(); }, tr("导出所选缺陷的证据帧缩略图")}}));
        layout->addWidget(row);
    }

    // 选项: 采样档位 / 模糊阈值 / 冻结阈值 / 是否采集缩略图
    {
        QHBoxLayout* ol = new QHBoxLayout();
        ol->setContentsMargins(0, 0, 0, 0);
        // 字段名统一弱色（QLabel#FieldLabel），控件之间留够间距，避免一长排
        // "标签:值" 挤在一起读不出分组
        ol->setSpacing(10);
        auto field = [this](const QString& text) {
            QLabel* label = new QLabel(text, this);
            label->setObjectName(QStringLiteral("FieldLabel"));
            return label;
        };

        ol->addWidget(field(tr("采样档位:")));
        preset_combo_ = new QComboBox(this);
        // objectName: UI 单测靠 findChild() 精确定位（页面里 QComboBox / QDoubleSpinBox
        // 都不止一个），不给名字就只能靠创建顺序猜，猜中了也是假绿。
        preset_combo_->setObjectName(QStringLiteral("VisualDefectPreset"));
        // 档位名较长（"离线全帧 (逐帧，不丢帧)"），给个下限宽度免得被压成省略号
        preset_combo_->setMinimumWidth(150);
        preset_combo_->addItem(tr("快速 (1 帧/秒)"), static_cast<int>(model::VisualSamplingPreset::Fast));
        preset_combo_->addItem(tr("标准 (2 帧/秒)"), static_cast<int>(model::VisualSamplingPreset::Standard));
        preset_combo_->addItem(tr("精细 (5 帧/秒)"), static_cast<int>(model::VisualSamplingPreset::Fine));
        preset_combo_->addItem(tr("离线全帧 (逐帧，不丢帧)"),
                               static_cast<int>(model::VisualSamplingPreset::OfflineFull));
        // 跟随传入的 options.preset。旧代码写死 setCurrentIndex(1)，把调用方显式
        // 传进来的档位悄悄留在「标准」——界面显示与实际送进分析器的档位分家
        // （本地架构文档 §5.4）。用 findData 按 userData 定位而不是硬编码
        // 索引，将来枚举与下拉项顺序调整也不会错位；未知档位退回默认项「标准」。
        const int preset_index = preset_combo_->findData(static_cast<int>(options_.preset));
        preset_combo_->setCurrentIndex(preset_index >= 0 ? preset_index : 1);
        preset_combo_->setToolTip(tr("播放时默认抽样分析；分析队列有上限，压力大会丢分析帧但绝不拖慢播放。\n"
                                     "「离线全帧」逐帧同步分析，适合不追求播放流畅度的全检场景。"));
        connect(preset_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                &VisualDefectPage::OnOptionChanged);
        ol->addWidget(preset_combo_);

        ol->addWidget(field(tr("模糊阈值:")));
        blur_spin_ = new QDoubleSpinBox(this);
        blur_spin_->setObjectName(QStringLiteral("VisualDefectBlurThreshold"));
        blur_spin_->setMinimumWidth(90);
        blur_spin_->setRange(0.05, 50.0);
        blur_spin_->setDecimals(2);
        blur_spin_->setSingleStep(0.25);
        blur_spin_->setValue(options_.blur_threshold);
        blur_spin_->setToolTip(tr("锐度指数（拉普拉斯方差/1000）低于该值判模糊。调大更灵敏。"));
        connect(blur_spin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                &VisualDefectPage::OnOptionChanged);
        ol->addWidget(blur_spin_);

        ol->addWidget(field(tr("冻结阈值:")));
        freeze_spin_ = new QDoubleSpinBox(this);
        freeze_spin_->setObjectName(QStringLiteral("VisualDefectFreezeThreshold"));
        freeze_spin_->setMinimumWidth(90);
        freeze_spin_->setRange(0.001, 0.2);
        freeze_spin_->setDecimals(3);
        freeze_spin_->setSingleStep(0.001);
        freeze_spin_->setValue(options_.freeze_diff);
        freeze_spin_->setToolTip(tr("相邻采样帧的平均像素差低于该值判冻结（0.01 约等于 2.5 个灰阶）。"));
        connect(freeze_spin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
                &VisualDefectPage::OnOptionChanged);
        ol->addWidget(freeze_spin_);

        rgb_check_ = new QCheckBox(tr("采集缩略图（色偏 / 证据）"), this);
        rgb_check_->setObjectName(QStringLiteral("VisualDefectCaptureRgb"));
        rgb_check_->setChecked(options_.capture_rgb);
        rgb_check_->setToolTip(tr("多一次 RGB 降采样，用于色偏判定与缺陷证据图导出。"));
        connect(rgb_check_, &QCheckBox::toggled, this, &VisualDefectPage::OnOptionChanged);
        ol->addWidget(rgb_check_);

        ol->addStretch();
        layout->addLayout(ol);
    }

    summary_label_ =
        new QLabel(tr("开启分析后播放视频，检测到的画面问题会列在下表；点击任意一行可跳转到对应播放位置。"), this);
    summary_label_->setObjectName(QStringLiteral("HintLabel"));
    summary_label_->setWordWrap(true);
    layout->addWidget(summary_label_);

    // 曲线 1: 亮度 + 黑场比例（双 Y 轴）
    luma_chart_ = new MetricChartWidget(this);
    luma_chart_->SetTitle(tr("亮度与黑场比例"));
    luma_series_ = luma_chart_->AddLineSeries(tr("亮度均值"), QColor("#fdd835"));
    black_series_ = luma_chart_->AddLineSeries(tr("黑像素比例"), QColor("#e53935"));
    black_series_->SetValueAxisIndex(1);
    luma_chart_->SetAxisY2Visible(true);
    luma_chart_->AttachAxis(black_series_, luma_chart_->AxisY2());
    luma_chart_->AxisX()->SetTitleText(tr("时间 (秒)"));
    luma_chart_->AxisY()->SetTitleText(tr("亮度"));
    luma_chart_->AxisY()->SetRange(0, 255);
    luma_chart_->AxisY2()->SetTitleText(tr("黑像素比例"));
    luma_chart_->AxisY2()->SetRange(0, 1);
    luma_chart_->setMinimumHeight(170);
    layout->addWidget(luma_chart_);

    // 曲线 2: 锐度 + 帧差
    sharp_chart_ = new MetricChartWidget(this);
    sharp_chart_->SetTitle(tr("锐度与帧间差异"));
    blur_series_ = sharp_chart_->AddLineSeries(tr("锐度指数"), QColor("#42a5f5"));
    diff_series_ = sharp_chart_->AddLineSeries(tr("帧间差异"), QColor("#8e24aa"));
    sharp_chart_->AxisX()->SetTitleText(tr("时间 (秒)"));
    sharp_chart_->AxisY()->SetTitleText(tr("指标值"));
    sharp_chart_->setMinimumHeight(170);
    layout->addWidget(sharp_chart_);

    // 缺陷列表 + 证据预览
    {
        QHBoxLayout* dl = new QHBoxLayout();
        table_ = new QTableWidget(0, 7, this);
        table_->setHorizontalHeaderLabels(
            {tr("类型"), tr("严重度"), tr("开始"), tr("结束"), tr("时长"), tr("触发值"), tr("说明")});
        table_->verticalHeader()->setVisible(false);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->horizontalHeader()->setStretchLastSection(true);
        table_->setMinimumHeight(220);
        connect(table_, &QTableWidget::cellClicked, this, &VisualDefectPage::OnCellClicked);
        connect(table_, &QTableWidget::itemSelectionChanged, this, &VisualDefectPage::OnSelectionChanged);
        dl->addWidget(table_, 1);

        QVBoxLayout* el = new QVBoxLayout();
        el->addWidget(new QLabel(tr("证据缩略图"), this));
        evidence_label_ = new QLabel(this);
        evidence_label_->setFixedSize(192, 120);
        evidence_label_->setAlignment(Qt::AlignCenter);
        evidence_label_->setStyleSheet(QStringLiteral("background:#1e1e1e; color:#9e9e9e;"));
        evidence_label_->setText(tr("选中缺陷后显示"));
        el->addWidget(evidence_label_);
        el->addStretch();
        dl->addLayout(el);
        layout->addLayout(dl, 1);
    }

    // 建好之后由 AnalysisPanel::AddPageWithScroll 收进外部 stack
}

void VisualDefectPage::ApplyOptionsFromUi() {
    options_.blur_threshold = blur_spin_ ? blur_spin_->value() : options_.blur_threshold;
    options_.freeze_diff = freeze_spin_ ? freeze_spin_->value() : options_.freeze_diff;
    options_.capture_rgb = rgb_check_ ? rgb_check_->isChecked() : options_.capture_rgb;
    if (preset_combo_) {
        const int preset = preset_combo_->currentData().toInt();
        options_.preset = static_cast<model::VisualSamplingPreset>(preset);
        // 档位自带采样率与分析宽度，改档位时清掉可能的显式覆盖值
        options_.sample_fps = 0.0;
        options_.analysis_width = 0;
    }
}

void VisualDefectPage::ApplyStats(int analyzed_frames, int dropped_frames,
                                  const model::ActivePictureArea& effective_area) {
    analyzed_frames_ = analyzed_frames;
    dropped_frames_ = dropped_frames;
    effective_area_ = effective_area;
    dirty_ = true;
}

void VisualDefectPage::OnOptionChanged() {
    if (updating_options_)
        return;
    ApplyOptionsFromUi();
    emit OptionsChanged(options_);
}

void VisualDefectPage::AppendFrame(const model::FrameQualityMetric& metric) {
    samples_.push_back(metric);
    // 长播放时限制内存：整批滑掉最早的一段（一次 erase 掉一整块，比逐条 pop_front
    // 便宜得多；扣掉的量取上限的 1/5，避免每次到底就擦一次）
    if (samples_.size() > kMaxQualitySamples) {
        const std::size_t drop = kMaxQualitySamples / 5;
        samples_.erase(samples_.begin(), samples_.begin() + static_cast<long>(drop));
        samples_trimmed_ = true;
        PerfMetrics::GetInstance().RecordCount("quality_samples_trimmed", static_cast<long long>(drop));
    }
    dirty_ = true;
}

void VisualDefectPage::AppendDefect(model::VisualDefect defect) {
    // 按值进来就地 move：证据图是几十 KB 的 RGB，走 const& 再 push_back 会多拷一份。
    records_.push_back(std::move(defect));

    if (records_.size() > kMaxDefectRecords) {
        const std::size_t drop = records_.size() - kMaxDefectRecords;
        records_.erase(records_.begin(), records_.begin() + static_cast<long>(drop));
        defects_trimmed_ = true;
    }
    TrimEvidenceFrames();
    dirty_ = true;
}

// 证据图是这条缺陷里唯一"大"的成员（一张缩略图几十 KB），而列表里同时能看到的
// 也就最近那一段 —— 全片几千条缺陷各留一张图，内存是几百 MB 量级，用户却永远
// 翻不到第 3000 条。所以只保留最近若干张，更早的释放 RGB：
// 记录本身（时间/类型/严重度/结论）一条不少，只是不再有图。
void VisualDefectPage::TrimEvidenceFrames() {
    std::size_t kept = 0;
    std::size_t released = 0;
    for (std::size_t i = records_.size(); i-- > 0;) {
        auto& record = records_[i];
        if (record.evidence.rgb.empty())
            continue;
        if (++kept > kMaxEvidenceFrames) {
            record.evidence.rgb.clear();
            record.evidence.rgb.shrink_to_fit(); // 光 clear 不还内存，必须 shrink
            ++released;
        }
    }
    if (released > 0) {
        evidence_trimmed_ = true;
        PerfMetrics::GetInstance().RecordCount("evidence_frames_released", static_cast<long long>(released));
    }
}

void VisualDefectPage::ResetAll() {
    samples_.clear();
    records_.clear();
    effective_area_ = model::ActivePictureArea();
    dropped_frames_ = 0;
    analyzed_frames_ = 0;
    dirty_ = false;
    // 以前漏了这一步: 重新开始一次分析后，"证据图已释放"的旧提示还留着，
    // 新采集的证据图若是空的会被误报成"被限额释放"。
    evidence_trimmed_ = false;
    samples_trimmed_ = false;
    defects_trimmed_ = false;
    table_rows_ = 0;
    table_first_id_ = -1;
    if (luma_chart_)
        luma_chart_->ClearSeriesData();
    if (sharp_chart_)
        sharp_chart_->ClearSeriesData();
    if (table_)
        table_->setRowCount(0);
    UpdateSummary();
}

void VisualDefectPage::FlushPending() {
    if (!dirty_)
        return;
    dirty_ = false;
    UpdateSummary();
    UpdateCharts();
    RebuildTable();
}

void VisualDefectPage::UpdateSummary() {
    if (!summary_label_)
        return;

    if (samples_.empty() && records_.empty()) {
        summary_label_->setText(tr("暂无画面质量数据。开启分析后播放视频即可开始采集。"));
        return;
    }

    int warning_or_above = 0;
    int review_only = 0;
    for (const auto& d : records_) {
        if (d.severity != model::VisualDefectSeverity::Info)
            ++warning_or_above;
        // 待复核单独计数：这类判定在正常素材上误报率高（见 VisualDefect::review_only），
        // 和"已确认缺陷"混在同一个数字里会让人误判素材质量。
        if (d.review_only)
            ++review_only;
    }

    QString area_text = tr("未检出");
    if (effective_area_.valid) {
        // 展示源分辨率坐标。有效区是在 256 宽的采样图上算的，直接显示采样坐标
        // 会变成 "256x108"，和用户手里的 1920x1080 对不上。
        area_text = QStringLiteral("%1x%2 (偏移 %3,%4)")
                        .arg(effective_area_.SourceWidth())
                        .arg(effective_area_.SourceHeight())
                        .arg(effective_area_.SourceX())
                        .arg(effective_area_.SourceY());
    }

    // VMAF 是可选依赖（libvmaf），默认构建未接入。有采样数据但 vmaf 全空时
    // 明示"未启用"，而不是让用户以为指标算丢了（NaN 假完成已按 optional 消除）。
    const bool vmaf_absent = std::all_of(samples_.begin(), samples_.end(),
                                         [](const model::FrameQualityMetric& s) { return !s.vmaf.has_value(); });
    const QString vmaf_note = vmaf_absent ? tr("；VMAF 未启用") : QString();
    if (vmaf_absent) {
        summary_label_->setToolTip(tr("VMAF 需要可选依赖 libvmaf（库 + 模型文件），当前构建未接入。\n"
                                      "PSNR / SSIM 当前仅提供参考帧算法接口，本页面不执行双视频质量对比。"));
    } else {
        summary_label_->setToolTip(QString());
    }

    // 本地列表被上限裁剪时必须明示: 否则用户会把"只保留最近 N 个采样/缺陷"
    // 误读成"分析漏了数据"。采样上限见 kMaxQualitySamples，缺陷上限见
    // kMaxDefectRecords（报告侧另有独立的截断标记）。
    QString trim_note;
    if (samples_trimmed_ || defects_trimmed_) {
        QStringList parts;
        if (samples_trimmed_)
            parts << tr("采样指标仅留最近 %1 个").arg(kMaxQualitySamples);
        if (defects_trimmed_)
            parts << tr("缺陷记录仅留最近 %1 条").arg(kMaxDefectRecords);
        trim_note = tr("；本地列表已达上限（%1）").arg(parts.join(tr("，")));
    }

    summary_label_->setText(
        tr("已分析 %1 帧，缺陷 %2 条（其中警告及以上 %3 条，待复核 %4 条）；有效画面区域: %5%6%7%8")
            .arg(analyzed_frames_)
            .arg(records_.size())
            .arg(warning_or_above)
            .arg(review_only)
            .arg(area_text)
            .arg(dropped_frames_ > 0 ? tr("；播放压力大，已丢弃 %1 个分析帧").arg(dropped_frames_) : QString())
            .arg(vmaf_note)
            .arg(trim_note));
}

void VisualDefectPage::UpdateCharts() {
    if (!luma_chart_ || !sharp_chart_)
        return;

    // 抽稀统一走 ChartDecimation。以前这里是手写 stride（上限 600），与其余各页
    // 4000 / 300 的口径并存；更要命的是等间隔取点会把"单帧黑场一闪"这类尖峰
    // 整个跳过去 —— 而那恰恰是要抓的缺陷。现在每桶保留 min/max 两点，峰谷都留。
    const auto ts = [](const model::FrameQualityMetric& s) { return s.timestamp_seconds; };

    SubmitDecimated(
        luma_series_,
        DecimateFrom(samples_, ts, [](const model::FrameQualityMetric& s) { return s.luma_mean; }, kMaxChartPoints));
    SubmitDecimated(
        black_series_,
        DecimateFrom(samples_, ts, [](const model::FrameQualityMetric& s) { return s.black_ratio; }, kMaxChartPoints));
    SubmitDecimated(blur_series_, DecimateFrom(
                                      samples_, ts,
                                      [](const model::FrameQualityMetric& s) {
                                          // 锐度可能远大于 1（清晰画面），放进同一张图会
                                          // 压平帧差曲线，这里做对数压缩
                                          return std::log10(1.0 + std::max(0.0, s.blur_score));
                                      },
                                      kMaxChartPoints));
    SubmitDecimated(
        diff_series_,
        DecimateFrom(samples_, ts, [](const model::FrameQualityMetric& s) { return s.frame_diff; }, kMaxChartPoints));
}

void VisualDefectPage::RebuildTable() {
    if (!table_)
        return;

    const int rows = static_cast<int>(records_.size());
    const int first_id = records_.empty() ? -1 : records_.front().id;
    auto fill_row = [this](TableBatch& b, int r) {
        const auto& d = records_[static_cast<size_t>(r)];
        b.SetText(r, 0, QString::fromUtf8(model::ToString(d.type)));
        // 待复核的判定不改严重度（阈值没标定过，降成 Info 会丢信息），只在展示上
        // 明确标出来 —— 否则用户会把"模糊 3 段"当成已确认缺陷去追编码器。
        QString severity = QString::fromUtf8(model::ToString(d.severity));
        if (d.review_only)
            severity += tr("·待复核");
        b.SetText(r, 1, severity);
        b.SetText(r, 2, QString::number(d.start_seconds, 'f', 2));
        b.SetText(r, 3, QString::number(d.end_seconds, 'f', 2));
        b.SetText(r, 4, QString::number(d.DurationSeconds(), 'f', 2));
        b.SetText(r, 5, QString::number(d.score, 'f', 4));
        b.SetText(r, 6, QString::fromUtf8(d.description.c_str()));
    };

    // 追加模式: 首行 id 不变、行数只增不减，说明只是尾部多了新缺陷，
    // 补写新增行即可。旧实现每次 flush（默认几百毫秒一次）都重写所有行，
    // 几千条缺陷时每次刷新都在搬整张表，界面会明显卡。
    const bool append = table_rows_ > 0 && table_first_id_ == first_id && rows >= table_rows_;
    if (append) {
        if (rows == table_rows_)
            return;
        TableBatch batch(table_);
        batch.SetRowCount(rows);
        for (int r = table_rows_; r < rows; ++r)
            fill_row(batch, r);
        table_rows_ = rows;
        return;
    }

    // 全量重建前先记住选中项的 id: records_ 从头部裁剪过时行号会整体前移，
    // 按行号恢复会选到别的缺陷（证据预览也跟着错位）。
    std::vector<int> selected_ids;
    if (auto* selection = table_->selectionModel()) {
        for (const QModelIndex& index : selection->selectedRows()) {
            const int row = index.row();
            if (row >= 0 && row < static_cast<int>(records_.size()))
                selected_ids.push_back(records_[static_cast<size_t>(row)].id);
        }
    }

    TableBatch batch(table_);
    batch.SetRowCount(rows);
    for (int r = 0; r < rows; ++r)
        fill_row(batch, r);
    table_rows_ = rows;
    table_first_id_ = first_id;

    if (!selected_ids.empty()) {
        for (int r = 0; r < rows; ++r) {
            const int id = records_[static_cast<size_t>(r)].id;
            if (std::find(selected_ids.begin(), selected_ids.end(), id) != selected_ids.end()) {
                table_->selectRow(r);
                break;
            }
        }
    }
}

QImage VisualDefectPage::EvidenceImage(const model::VisualDefect& defect) {
    if (!defect.evidence.valid())
        return QImage();
    QImage img(defect.evidence.rgb.data(), defect.evidence.width, defect.evidence.height, defect.evidence.width * 3,
               QImage::Format_RGB888);
    return img.copy(); // 深拷贝: 源数据属于缺陷记录，随时可能被清掉
}

void VisualDefectPage::UpdateEvidencePreview(int defect_index) {
    if (!evidence_label_)
        return;
    if (defect_index < 0 || defect_index >= static_cast<int>(records_.size())) {
        evidence_label_->setPixmap(QPixmap());
        evidence_label_->setText(tr("选中缺陷后显示"));
        return;
    }
    const auto& d = records_[static_cast<size_t>(defect_index)];
    const QImage img = EvidenceImage(d);
    if (img.isNull()) {
        evidence_label_->setPixmap(QPixmap());
        // 两种"没有图"必须分开说：一种是压根没采集（勾选项关着），
        // 另一种是采集过但被限额释放了。给同一句提示会让人以为功能坏了。
        evidence_label_->setText(
            evidence_trimmed_
                ? tr("该缺陷的证据图已释放\n（只保留最近 %1 张，见「证据缩略图」限额）").arg(kMaxEvidenceFrames)
                : tr("该缺陷无证据图\n（未采集缩略图）"));
        return;
    }
    evidence_label_->setText(QString());
    evidence_label_->setPixmap(
        QPixmap::fromImage(img.scaled(evidence_label_->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void VisualDefectPage::OnCellClicked(int row, int) {
    if (row < 0 || row >= static_cast<int>(records_.size()))
        return;
    emit SeekRequested(records_[static_cast<size_t>(row)].start_seconds);
}

void VisualDefectPage::OnSelectionChanged() {
    if (!table_)
        return;
    const auto selected = table_->selectionModel()->selectedRows();
    UpdateEvidencePreview(selected.isEmpty() ? -1 : selected.first().row());
}

void VisualDefectPage::OnExportCsv() {
    if (records_.empty()) {
        QMessageBox::information(this, tr("提示"), tr("当前没有画面质量缺陷数据可导出"));
        return;
    }
    ExportCsvStream(
        this, tr("导出画面质量缺陷 CSV"), QStringLiteral("visual_defects.csv"),
        [this](QTextStream& stream) {
            stream << "序号,类型,类型代码,严重度,待复核,开始(秒),结束(秒),时长(秒),触发值,阈值,说明\n";
            for (const auto& d : records_) {
                stream << d.id << "," << QString::fromUtf8(model::ToString(d.type)) << ","
                       << QString::fromUtf8(model::DefectTypeCode(d.type)) << ","
                       << QString::fromUtf8(model::ToString(d.severity)) << "," << (d.review_only ? 1 : 0) << ","
                       << QString::number(d.start_seconds, 'f', 3) << "," << QString::number(d.end_seconds, 'f', 3)
                       << "," << QString::number(d.DurationSeconds(), 'f', 3) << "," << QString::number(d.score, 'f', 6)
                       << "," << QString::number(d.threshold, 'f', 6) << "," << QString::fromUtf8(d.description.c_str())
                       << "\n";
            }
        },
        static_cast<int>(records_.size()));
}

void VisualDefectPage::OnExportEvidence() {
    int available = 0;
    for (const auto& d : records_) {
        if (d.evidence.valid())
            ++available;
    }
    if (available == 0) {
        QMessageBox::information(this, tr("提示"),
                                 tr("没有可导出的证据图。请勾选「采集缩略图（色偏 / 证据）」后重新分析。"));
        return;
    }
    const QString dir = QFileDialog::getExistingDirectory(this, tr("选择证据图导出目录"), QString(),
                                                          QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    if (dir.isEmpty())
        return;

    int written = 0;
    for (const auto& d : records_) {
        const QImage img = EvidenceImage(d);
        if (img.isNull())
            continue;
        const QString name = QStringLiteral("%1_%2_%3s.png")
                                 .arg(d.id, 3, 10, QLatin1Char('0'))
                                 .arg(QString::fromUtf8(model::DefectTypeCode(d.type)))
                                 .arg(QString::number(d.start_seconds, 'f', 2));
        if (img.save(dir + QStringLiteral("/") + name, "PNG"))
            ++written;
    }
    QMessageBox::information(this, tr("成功"),
                             tr("已导出 %1 / %2 张证据图到:\n%3").arg(written).arg(available).arg(dir));
}

} // namespace ui
} // namespace videoeye
