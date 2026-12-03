#include "ui/analysis_panel/FileStructureMapPage.h"

#include <QBrush>
#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QFile>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPen>
#include <QPushButton>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStringList>
#include <QTextStream>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <utility>

#include "ui/analysis_panel/AnalysisPageSupport.h"
#include "ui/analysis_panel/StructureMapFormat.h"
#include "ui/theme/AppTheme.h"

namespace videoeye {
namespace ui {

namespace smd = structure_map_detail;

namespace {

constexpr int kMinRowHeight = 22;
constexpr int kTreemapMaxDepth = 6;

QString HtmlEscape(const QString& text) {
    return text.toHtmlEscaped();
}

} // namespace

// ---------------------------------------------------------------------------
// 画布：纯自绘。三个视图都消费 smd::MapVisual，绘制 / 命中 / SVG 导出共用几何。
// ---------------------------------------------------------------------------
class StructureMapCanvas : public QWidget {
public:
    explicit StructureMapCanvas(QWidget* parent) : QWidget(parent) {
        setObjectName(QStringLiteral("StructureMapCanvas"));
        setAutoFillBackground(false);
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setMinimumHeight(340);
        setAccessibleName(tr("文件结构图谱画布"));
        setToolTip(tr("Ctrl+方向键：父/子节点与同层节点；Esc 取消选中；+/− 缩放；方向键平移"));
    }

    void SetData(const std::vector<smd::MapNode>& nodes, const std::vector<model::ContainerStreamInfo>& streams,
                 const QString& format_name, const QString& summary, const std::map<std::string, std::string>& metadata,
                 bool truncated, quint64 file_span, bool enabled, smd::MapLayoutMode mode, smd::MapViewKind kind,
                 const smd::PacketBandData& bands, int rows, int total_layers, const smd::FormatProfile& profile,
                 const smd::StreamByteRows& stream_rows) {
        nodes_ = nodes;
        profile_ = profile;
        streams_ = streams;
        format_name_ = format_name;
        summary_ = summary;
        metadata_ = metadata;
        truncated_ = truncated;
        file_span_ = file_span;
        enabled_ = enabled;
        mode_ = mode;
        view_kind_ = kind;
        bands_ = bands;
        stream_rows_ = stream_rows;
        SetRows(rows, total_layers);
        if (selected_ >= static_cast<int>(nodes_.size()))
            selected_ = -1;
        UpdateAccessibleDescription();
        InvalidateVisuals();
        update();
    }

    QString ViewLabel() const {
        switch (view_kind_) {
        case smd::MapViewKind::Treemap:
            return tr("树图");
        case smd::MapViewKind::PacketBands:
            return tr("包带");
        case smd::MapViewKind::FormatOverview:
            return tr("格式总览");
        case smd::MapViewKind::Icicle:
            break;
        }
        return tr("层级带");
    }

    void UpdateAccessibleDescription() {
        QString text = tr("%1，共 %2 个节点").arg(ViewLabel()).arg(nodes_.size());
        if (truncated_)
            text += tr("，已按绘制预算裁剪");
        if (selected_ >= 0 && selected_ < static_cast<int>(nodes_.size()))
            text += tr("，已选中 %1").arg(nodes_[static_cast<size_t>(selected_)].name);
        setAccessibleDescription(text);
    }

    void SetRows(int rows, int total_layers) {
        rows_ = std::max(1, rows);
        total_layers_ = std::max(rows_, total_layers);
        first_row_ = std::max(0, std::min(first_row_, total_layers_ - rows_));
        InvalidateVisuals();
        update();
    }

    void Reset() {
        nodes_.clear();
        streams_.clear();
        metadata_.clear();
        bands_ = smd::PacketBandData{};
        stream_rows_ = smd::StreamByteRows{};
        profile_ = smd::FormatProfile{};
        truncated_ = false;
        file_span_ = 0;
        selected_ = -1;
        hovered_ = -1;
        selected_bin_track_ = -1;
        selected_bin_index_ = -1;
        selected_fact_ = -1;
        selected_stream_row_ = -1;
        selected_stream_bin_ = -1;
        hits_.clear();
        view_ = smd::MapViewport{};
        first_row_ = 0;
        UpdateAccessibleDescription();
        InvalidateVisuals();
        update();
    }

    smd::MapViewport view() const {
        return view_;
    }
    int first_row() const {
        return first_row_;
    }
    int rows() const {
        return rows_;
    }
    smd::MapViewKind view_kind() const {
        return view_kind_;
    }
    int VisualCount() const {
        return static_cast<int>(Visuals().size());
    }
    const std::vector<smd::MapVisual>& Visuals() const {
        if (visuals_dirty_) {
            visuals_cache_ = BuildVisuals();
            visuals_dirty_ = false;
        }
        return visuals_cache_;
    }

    smd::MapGeometry Geometry() const {
        smd::MapGeometry g;
        g.left = smd::kDepthLabelWidth;
        g.top = smd::kInfoHeight;
        g.width = std::max(1, width() - smd::kDepthLabelWidth - smd::kPlotRight);
        const int stream_h = streams_.empty() || view_kind_ != smd::MapViewKind::Icicle ? 0 : smd::kStreamHeight;
        const int available = height() - smd::kInfoHeight - smd::kAxisHeight - stream_h - 4;
        g.rows = rows_;
        g.row_height = std::max(kMinRowHeight, std::min(34, available / std::max(1, rows_)));
        return g;
    }

    QRect PlotRect() const {
        const smd::MapGeometry g = Geometry();
        // -2 而不是 -8：底部两行「流字节分布」也要落在这个裁剪区里，
        // 否则最下面一行会被裁掉，看起来像只有一条流有数据。
        const int h = std::max(8, height() - smd::kInfoHeight - smd::kAxisHeight - 2);
        return QRect(g.left, g.top, g.width, h);
    }

    // 流带顶边。绘制与命中必须读同一份几何，别在两处各算一遍。
    int BandTop(const smd::MapGeometry& geom) const {
        const int natural = geom.top + geom.rows * geom.row_height + 4;
        return std::min(natural, std::max(geom.top, height() - smd::kAxisHeight - smd::kStreamHeight));
    }

    void SetView(smd::MapViewport view) {
        view_ = smd::ClampViewport(view);
        InvalidateVisuals();
        update();
    }
    void SetFirstRow(int row) {
        const int clamped = std::max(0, std::min(row, total_layers_ - rows_));
        if (clamped == first_row_)
            return;
        first_row_ = clamped;
        InvalidateVisuals();
        update();
    }
    void SetSelection(int index) {
        selected_ = index;
        UpdateAccessibleDescription();
        update();
    }
    // 只切换「是否绘制」，不重建节点 / 包带；开关联动时用。
    void SetDrawingEnabled(bool enabled) {
        if (enabled_ == enabled)
            return;
        enabled_ = enabled;
        if (!enabled_) {
            // 关闭绘制后画布只剩一行提示；残留的按压 / 悬停状态会让下面的
            // 命中逻辑继续按「不可见矩形」工作，必须一起复位。
            pressed_ = false;
            dragging_ = false;
            hovered_ = -1;
        }
        update();
    }
    void SetEmptyHint(const QString& hint) {
        if (empty_hint_ == hint)
            return;
        empty_hint_ = hint;
        update();
    }
    QString EmptyHint() const {
        return empty_hint_;
    }
    void SetHits(const QVector<int>& hits) {
        hits_ = hits;
        update();
    }
    void SetViewKind(smd::MapViewKind kind) {
        if (view_kind_ == kind)
            return;
        view_kind_ = kind;
        selected_bin_track_ = -1;
        selected_bin_index_ = -1;
        hovered_ = -1;
        selected_fact_ = -1;
        InvalidateVisuals();
        update();
    }
    void SetBinSelection(int track, int bin) {
        selected_bin_track_ = track;
        selected_bin_index_ = bin;
        if (track >= 0)
            selected_ = -1;
        update();
    }
    void SetFactSelection(int index) {
        selected_fact_ = index;
        update();
    }
    void SetStreamSelection(int row, int bin) {
        selected_stream_row_ = row;
        selected_stream_bin_ = bin;
        update();
    }

    // 信息栏文字只算一次：屏幕上绘制与 SVG 导出都读它，避免两边各写一套而漂移。
    std::pair<QString, QString> BuildInfoLines() const {
        QString line1;
        QString line2;
        switch (view_kind_) {
        case smd::MapViewKind::Treemap:
            line1 = tr("%1 · %2 · %3 个节点 · 字节树图（压缩字节权重）")
                        .arg(format_name_, file_span_ > 0 ? smd::FormatBytes(file_span_) : tr("大小未知"))
                        .arg(nodes_.size());
            line2 = tr("面积按压缩权重且小盒子保底（真实占比见节点详情）· 最深 %1 层 · 与结构图共用节点身份")
                        .arg(kTreemapMaxDepth);
            break;
        case smd::MapViewKind::PacketBands:
            if (bands_.axis == smd::MapBandAxis::ByteOffset) {
                line1 = tr("%1 · 字节分布带 · %2 · 跨度 %3")
                            .arg(format_name_, bands_.source, smd::FormatBytes(static_cast<quint64>(bands_.axis_max)));
                line2 = tr("%1 条轨 · %2 个字节桶 · %3 条块摘要 · %4")
                            .arg(bands_.tracks.size())
                            .arg(bands_.BinCount())
                            .arg(bands_.TotalCount())
                            .arg(bands_.sampled ? tr("抽样结果") : tr("已声明摘要全集"));
            } else {
                line1 = tr("%1 · 时间轴包带 · %2 · 时长 %3 s")
                            .arg(format_name_, bands_.source)
                            .arg(bands_.duration_seconds, 0, 'f', 2);
                line2 = tr("%1 条轨 · %2 个时间桶 · %3 条记录 · %4")
                            .arg(bands_.tracks.size())
                            .arg(bands_.BinCount())
                            .arg(bands_.TotalCount())
                            .arg(bands_.sampled ? tr("抽样结果") : tr("已声明样本全集"));
            }
            break;
        case smd::MapViewKind::FormatOverview:
            line1 = tr("%1 · 格式概览 · %2 项实测事实").arg(profile_.family_label).arg(profile_.facts.size());
            line2 = profile_.structure_note;
            if (!profile_.window_label.isEmpty())
                line2 += QStringLiteral(" · ") + profile_.window_label;
            break;
        case smd::MapViewKind::Icicle:
        default: {
            const QString mode = mode_ == smd::MapLayoutMode::Balanced ? tr("均衡布局") : tr("字节占比");
            const int shown_layers = std::min(rows_, total_layers_ - first_row_);
            line1 = tr("%1 · %2 · %3 个节点 · %4 · 视窗 %5%")
                        .arg(format_name_, file_span_ > 0 ? smd::FormatBytes(file_span_) : tr("大小未知"))
                        .arg(nodes_.size())
                        .arg(mode)
                        .arg(100.0 / view_.scale, 0, 'f', 1);
            line2 = tr("可见第 %1–%2 层 / 共 %3 层 · %4 条流 · %5 项元数据 · %6")
                        .arg(first_row_ + 1)
                        .arg(first_row_ + shown_layers)
                        .arg(total_layers_)
                        .arg(streams_.size())
                        .arg(metadata_.size())
                        .arg(!stream_rows_.available ? tr("底部不绘制流区间")
                             : stream_rows_.any_truncated ? tr("底部 = 样本分布（样本表截断，右侧为未展开区）")
                                                          : tr("底部 = 样本按当前布局的分布"));
            if (!summary_.isEmpty())
                line2 += QStringLiteral(" · ") + summary_;
            if (profile_.has_precise_window && !profile_.window_label.isEmpty())
                line2 += QStringLiteral(" · ") + profile_.window_label;
            break;
        }
        }
        if (truncated_)
            line1 += tr(" · 已裁剪");
        return {line1, line2};
    }

    // 屏幕与 SVG 导出共用同一份图例，避免"导出即所见"只对了一半。
    static std::vector<std::pair<QColor, QString>> LegendItems() {
        return {{QColor(QStringLiteral("#12263A")), QString::fromUtf8("元数据 / 关键帧")},
                {QColor(QStringLiteral("#21262D")), QString::fromUtf8("载荷")},
                {QColor(QStringLiteral("#3A2A12")), QString::fromUtf8("分片")},
                {QColor(QStringLiteral("#5A1E1E")), QString::fromUtf8("异常")}};
    }

    // 流带行标签与色块：导出要与屏幕一致，SVG 里也得能分清哪条带是哪条流。
    std::vector<std::pair<QColor, QString>> StreamRowLegend() const {
        std::vector<std::pair<QColor, QString>> rows;
        if (!stream_rows_.available)
            return rows;
        const int shown = std::min<int>(smd::kStreamMaxRows, static_cast<int>(stream_rows_.rows.size()));
        for (int r = 0; r < shown; ++r) {
            const smd::StreamByteRow& row = stream_rows_.rows[static_cast<size_t>(r)];
            rows.emplace_back(smd::StreamColor(row.type), QStringLiteral("#%1").arg(row.track_id));
        }
        return rows;
    }

    int StreamBandTop() const {
        return stream_rows_.available ? BandTop(Geometry()) : -1;
    }

    std::function<void(int)> on_select;          // node index（或 -1 取消选中）
    std::function<void(int, int)> on_step;       // Ctrl+方向键：dx = 父/子，dy = 同层前后
    std::function<void(int, int)> on_bin_select; // track / bin
    std::function<void(int)> on_fact_select;     // 格式概览里的事实卡片
    std::function<void(int, int)> on_stream_bin; // 流字节分布的行 / 桶
    std::function<void(int)> on_focus;           // 聚焦节点区间
    std::function<void(int)> on_jump;            // 跳到结构树页

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.fillRect(rect(), QColor(theme::color::kBg));
        painter.setRenderHint(QPainter::Antialiasing, false);
        QFont small = font();
        small.setPointSizeF(8.5);
        painter.setFont(small);

        if (!enabled_) {
            DrawCenteredHint(painter, tr("本页分析已关闭 —— 勾选右上角「启用分析」即可显示结构图谱"));
            return;
        }
        if (view_kind_ == smd::MapViewKind::PacketBands && !bands_.available) {
            DrawCenteredHint(painter, tr("%1\n%2").arg(bands_.source, bands_.coverage_note));
            return;
        }
        if (view_kind_ == smd::MapViewKind::FormatOverview && profile_.facts.empty()) {
            DrawCenteredHint(painter, tr("本格式没有可展示的容器事实卡片"));
            return;
        }
        if (view_kind_ != smd::MapViewKind::PacketBands && view_kind_ != smd::MapViewKind::FormatOverview &&
            nodes_.empty()) {
            // 空态由页面按状态给出：未分析 / 失败 / 解析成功但树为空，三种不能共用一句话。
            DrawCenteredHint(painter,
                             empty_hint_.isEmpty() ? tr("打开媒体文件并启用分析后将生成结构图谱") : empty_hint_);
            return;
        }

        const smd::MapGeometry geom = Geometry();
        DrawInfoBar(painter, geom);
        if (view_kind_ == smd::MapViewKind::Icicle)
            DrawDepthLabels(painter, geom);
        else if (view_kind_ == smd::MapViewKind::PacketBands)
            DrawBandLabels(painter);

        const std::vector<smd::MapVisual>& visuals = Visuals();
        painter.save();
        painter.setClipRect(PlotRect());
        for (size_t i = 0; i < visuals.size(); ++i) {
            const smd::MapVisual& visual = visuals[i];
            const QRect box = visual.rect;
            QRect fill_rect = box;
            if (visual.bar_height >= 0) {
                const int h = std::max(1, std::min(box.height(), visual.bar_height));
                fill_rect = QRect(box.left(), box.bottom() + 1 - h, box.width(), h);
            }
            if (visual.hatched)
                painter.fillRect(fill_rect, QBrush(visual.fill, Qt::BDiagPattern));
            else
                painter.fillRect(fill_rect, visual.fill);
            painter.setPen(visual.border);
            painter.drawRect(fill_rect.adjusted(0, 0, -1, -1));
            const bool hit = visual.node_index >= 0 && hits_.contains(visual.node_index);
            if (hit) {
                painter.fillRect(fill_rect, QColor(210, 153, 34, 46));
                painter.setPen(QPen(QColor(theme::color::kWarning), 1));
                painter.drawRect(fill_rect.adjusted(0, 0, -1, -1));
            }
            const bool hovered = static_cast<int>(i) == hovered_;
            const bool selected = (visual.node_index >= 0 && visual.node_index == selected_) ||
                                  (visual.track_index >= 0 && visual.track_index == selected_bin_track_ &&
                                   visual.bin_index == selected_bin_index_) ||
                                  (visual.fact_index >= 0 && visual.fact_index == selected_fact_) ||
                                  (visual.stream_row >= 0 && visual.stream_row == selected_stream_row_ &&
                                   visual.stream_bin == selected_stream_bin_);
            if (hovered || selected) {
                painter.setPen(QPen(QColor(hovered ? theme::color::kBorderLight : theme::color::kAccent), 2));
                painter.drawRect(fill_rect.adjusted(1, 1, -2, -2));
            }
            if (visual.label.isEmpty() || fill_rect.width() <= 30 || fill_rect.height() < 12)
                continue;
            const QString label =
                fill_rect.width() > 130 && visual.node_index >= 0
                    ? QStringLiteral("%1  %2").arg(visual.label, smd::FormatBytes(nodes_[visual.node_index].size))
                    : visual.label;
            painter.setPen(QColor(theme::color::kTextPrimary));
            painter.drawText(fill_rect.adjusted(4, 0, -4, 0), Qt::AlignTop | Qt::AlignLeft,
                             painter.fontMetrics().elidedText(label, Qt::ElideRight, fill_rect.width() - 8));
        }
        painter.restore();

        if (view_kind_ == smd::MapViewKind::Icicle)
            DrawStreamRowLabels(painter, geom, BandTop(geom));
        DrawAxis(painter, geom);
        DrawHoverCard(painter);
    }

    void resizeEvent(QResizeEvent* event) override {
        InvalidateVisuals();
        QWidget::resizeEvent(event);
    }

    void wheelEvent(QWheelEvent* event) override {
        if (!enabled_) {
            event->ignore();
            return;
        }
        const int delta = event->angleDelta().y();
        if (delta == 0) {
            event->ignore();
            return;
        }
        const smd::MapGeometry geom = Geometry();
        if ((event->modifiers() & Qt::ShiftModifier) && view_kind_ == smd::MapViewKind::Icicle) {
            SetFirstRow(first_row_ + (delta > 0 ? -1 : 1));
        } else if (view_kind_ == smd::MapViewKind::Icicle) {
            const double cursor_fraction = (event->position().x() - geom.left) / geom.width;
            const double anchor = view_.FromScreen(std::fmax(0.0, std::fmin(1.0, cursor_fraction)));
            SetView(smd::ZoomAt(view_, anchor, std::exp(delta / 120.0 * 0.35)));
        } else {
            event->ignore(); // treemap / 包带没有字节视窗，别把滚轮吞了
            return;
        }
        event->accept();
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (!enabled_ || event->button() != Qt::LeftButton) {
            QWidget::mousePressEvent(event);
            return;
        }
        // 点一下画布就把键盘焦点交过来，Ctrl+方向键 / 缩放不用先手动 Tab。
        setFocus(Qt::MouseFocusReason);
        pressed_ = true;
        dragging_ = false;
        press_pos_ = event->position().toPoint();
        last_pos_ = press_pos_;
        drag_y_accum_ = 0.0;
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (!enabled_) {
            event->ignore();
            return;
        }
        const QPoint pos = event->position().toPoint();
        if (pressed_) {
            const QPoint moved = pos - press_pos_;
            if (!dragging_ && (std::abs(moved.x()) > 4 || std::abs(moved.y()) > 4))
                dragging_ = true;
            if (dragging_) {
                const smd::MapGeometry geom = Geometry();
                // 只有冰柱图有「层级行」可以上下拖；树图 / 包带的行位置与 first_row 无关，
                // 拖拽在那里改 first_row 不会有任何视觉反馈。
                if (view_kind_ == smd::MapViewKind::Icicle) {
                    const double dx = static_cast<double>(pos.x() - last_pos_.x());
                    smd::MapViewport next = view_;
                    next.origin -= dx / (geom.width * next.scale);
                    SetView(next);
                    drag_y_accum_ += static_cast<double>(pos.y() - last_pos_.y());
                    while (drag_y_accum_ >= geom.row_height) {
                        SetFirstRow(first_row_ + 1);
                        drag_y_accum_ -= geom.row_height;
                    }
                    while (drag_y_accum_ <= -geom.row_height) {
                        SetFirstRow(first_row_ - 1);
                        drag_y_accum_ += geom.row_height;
                    }
                }
            }
            last_pos_ = pos;
            event->accept();
            return;
        }
        const int hit = HitAt(pos);
        if (hit != hovered_) {
            hovered_ = hit;
            update();
        }
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (!enabled_) {
            pressed_ = false;
            dragging_ = false;
            event->ignore();
            return;
        }
        if (pressed_ && !dragging_ && event->button() == Qt::LeftButton)
            DispatchSelection(event->position().toPoint());
        pressed_ = false;
        dragging_ = false;
        event->accept();
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override {
        if (!enabled_ || event->button() != Qt::LeftButton) {
            QWidget::mouseDoubleClickEvent(event);
            return;
        }
        const int vi = HitAt(event->position().toPoint());
        if (vi < 0) {
            if (on_focus)
                on_focus(-1);
        } else if (event->modifiers() & Qt::ShiftModifier) {
            if (on_focus)
                on_focus(Visuals()[vi].node_index);
        } else {
            const smd::MapVisual& visual = Visuals()[vi];
            if (visual.node_index >= 0) {
                if (on_jump)
                    on_jump(visual.node_index);
            } else {
                DispatchSelection(event->position().toPoint());
            }
        }
        event->accept();
    }

    void leaveEvent(QEvent* event) override {
        if (hovered_ != -1) {
            hovered_ = -1;
            update();
        }
        QWidget::leaveEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override {
        if (!enabled_) {
            QWidget::keyPressEvent(event);
            return;
        }
        // Ctrl+方向键在节点间移动：普通方向键保留平移，避免和既有操作冲突。
        if ((event->modifiers() & Qt::ControlModifier) &&
            (view_kind_ == smd::MapViewKind::Icicle || view_kind_ == smd::MapViewKind::Treemap)) {
            const int dx = event->key() == Qt::Key_Left ? -1 : (event->key() == Qt::Key_Right ? 1 : 0);
            const int dy = event->key() == Qt::Key_Up ? -1 : (event->key() == Qt::Key_Down ? 1 : 0);
            if ((dx != 0 || dy != 0) && on_step) {
                on_step(dx, dy);
                event->accept();
                return;
            }
        }
        // 缩放 / 平移只对层级带成立；树图与包带没有字节视窗，别按键有效果、画面没变化。
        if (view_kind_ != smd::MapViewKind::Icicle && event->key() != Qt::Key_Escape) {
            QWidget::keyPressEvent(event);
            return;
        }
        switch (event->key()) {
        case Qt::Key_Escape:
            view_ = smd::MapViewport{};
            SetFirstRow(0);
            if (on_select)
                on_select(-1);
            update();
            break;
        case Qt::Key_Plus:
        case Qt::Key_Equal:
            SetView(smd::ZoomAt(view_, view_.FromScreen(0.5), 1.4));
            break;
        case Qt::Key_Minus:
            SetView(smd::ZoomAt(view_, view_.FromScreen(0.5), 1.0 / 1.4));
            break;
        case Qt::Key_Left: {
            smd::MapViewport next = view_;
            next.origin -= 0.1 / next.scale;
            SetView(next);
            break;
        }
        case Qt::Key_Right: {
            smd::MapViewport next = view_;
            next.origin += 0.1 / next.scale;
            SetView(next);
            break;
        }
        case Qt::Key_Up:
            SetFirstRow(first_row_ - 1);
            break;
        case Qt::Key_Down:
            SetFirstRow(first_row_ + 1);
            break;
        default:
            QWidget::keyPressEvent(event);
            return;
        }
        event->accept();
    }

private:
    void InvalidateVisuals() {
        visuals_dirty_ = true;
    }

    std::vector<smd::MapVisual> BuildVisuals() const {
        switch (view_kind_) {
        case smd::MapViewKind::Treemap:
            return smd::BuildTreemapVisuals(nodes_, PlotRect(), smd::kMaxMapNodes);
        case smd::MapViewKind::PacketBands:
            return smd::BuildPacketVisuals(bands_, PlotRect());
        case smd::MapViewKind::FormatOverview:
            return smd::BuildFormatVisuals(profile_, PlotRect());
        case smd::MapViewKind::Icicle:
        default: {
            std::vector<smd::MapVisual> visuals = smd::BuildIcicleVisuals(nodes_, Geometry(), view_, first_row_);
            // 扫描窗口叠加放最前面：先画、且 decorative 不参与命中，
            // 节点矩形与 SVG 导出仍共用同一份 visuals。
            const std::vector<smd::MapVisual> overlay = smd::BuildWindowOverlay(profile_, Geometry(), view_);
            visuals.insert(visuals.begin(), overlay.begin(), overlay.end());
            // 底部流带也进同一份 visuals：绘制 / 命中 / 详情 / SVG 导出共用矩形。
            const smd::MapGeometry geom = Geometry();
            const QRect band(geom.left, BandTop(geom), geom.width, smd::kStreamHeight);
            const std::vector<smd::MapVisual> stream_visuals =
                smd::BuildStreamByteVisuals(stream_rows_, band, view_, smd::kStreamRowHeight);
            visuals.insert(visuals.end(), stream_visuals.begin(), stream_visuals.end());
            return visuals;
        }
        }
    }

    int HitAt(QPoint pos) const {
        return smd::VisualAt(Visuals(), pos);
    }

    void DispatchSelection(QPoint pos) {
        const int vi = HitAt(pos);
        if (vi < 0) {
            if (on_select)
                on_select(-1);
            if (on_bin_select)
                on_bin_select(-1, -1);
            if (on_stream_bin)
                on_stream_bin(-1, -1);
            return;
        }
        const smd::MapVisual& visual = Visuals()[vi];
        if (visual.node_index >= 0) {
            if (on_select)
                on_select(visual.node_index);
            if (on_bin_select)
                on_bin_select(-1, -1);
        } else if (visual.track_index >= 0) {
            if (on_select)
                on_select(-1);
            if (on_bin_select)
                on_bin_select(visual.track_index, visual.bin_index);
        } else if (visual.fact_index >= 0) {
            if (on_select)
                on_select(-1);
            if (on_bin_select)
                on_bin_select(-1, -1);
            if (on_fact_select)
                on_fact_select(visual.fact_index);
        } else if (visual.stream_row >= 0) {
            if (on_select)
                on_select(-1);
            if (on_bin_select)
                on_bin_select(-1, -1);
            if (on_stream_bin)
                on_stream_bin(visual.stream_row, visual.stream_bin);
        }
    }

    void DrawCenteredHint(QPainter& painter, const QString& text) {
        painter.setPen(QColor(theme::color::kTextSecondary));
        // 失败原因可能很长，允许换行，避免被画布左右边缘裁掉。
        painter.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, text);
    }

    void DrawInfoBar(QPainter& painter, const smd::MapGeometry& geom) {
        const std::pair<QString, QString> lines = BuildInfoLines();
        const QString& line1 = lines.first;
        const QString& line2 = lines.second;
        painter.setPen(QColor(theme::color::kTextPrimary));
        painter.drawText(geom.left, 14, painter.fontMetrics().elidedText(line1, Qt::ElideRight, geom.width));

        // 图例固定在右上角；第二行文字截到它左边，两行文字与色块不能抢同一块像素。
        const int legend_x = std::max(geom.left, width() - smd::kPlotRight - 320);
        painter.setPen(QColor(theme::color::kTextSecondary));
        const int line2_width = std::max(40, legend_x - geom.left - 12);
        painter.drawText(geom.left, 29, painter.fontMetrics().elidedText(line2, Qt::ElideRight, line2_width));
        int x = legend_x;
        for (const auto& item : LegendItems()) {
            painter.fillRect(x, 23, 8, 8, item.first);
            painter.setPen(QColor(theme::color::kTextMuted));
            painter.drawText(x + 11, 30, item.second);
            x += 11 + painter.fontMetrics().horizontalAdvance(item.second) + 12;
        }
    }

    void DrawDepthLabels(QPainter& painter, const smd::MapGeometry& geom) {
        painter.setPen(QColor(theme::color::kTextMuted));
        for (int row = 0; row < geom.rows; ++row) {
            const int layer = first_row_ + row;
            if (layer >= total_layers_)
                break;
            painter.drawText(4, geom.top + row * geom.row_height + geom.row_height - 7,
                             QStringLiteral("L%1").arg(layer));
        }
        if (total_layers_ > rows_ + first_row_)
            painter.drawText(4, height() - smd::kAxisHeight - 4, tr("↓ 更多"));
    }

    void DrawBandLabels(QPainter& painter) {
        if (bands_.tracks.empty())
            return;
        const QRect plot = PlotRect();
        const size_t shown = std::min<size_t>(bands_.tracks.size(), 8);
        const int row_h = std::max(20, plot.height() / static_cast<int>(shown));
        painter.setPen(QColor(theme::color::kTextSecondary));
        for (size_t i = 0; i < shown; ++i) {
            const QString label = painter.fontMetrics().elidedText(bands_.tracks[i].label, Qt::ElideRight, 34);
            painter.drawText(2, plot.top() + static_cast<int>(i) * row_h + 12, label);
        }
    }

    // ❗ 旧版把 N 条流按 geom.width / N 等分横铺，画在与上方结构盒共用的字节轴上 ——
    // 读起来就是「video 占前半文件、audio 占后半文件」。流是逻辑轨道，根本没有
    // offset/size；真实位置在 Mp4Sample::offset 里（交错存放于 mdat）。
    // 现在密度条由 BuildStreamByteVisuals 统一生成 MapVisual，这里只画行标签与口径。
    void DrawStreamRowLabels(QPainter& painter, const smd::MapGeometry& geom, int band_top) {
        if (!stream_rows_.available) {
            painter.setPen(QColor(theme::color::kTextMuted));
            const QString note = tr("%1 条流是逻辑轨道，不带字节区间 → 不绘制：%2")
                                     .arg(static_cast<int>(streams_.size()))
                                     .arg(stream_rows_.coverage_note);
            painter.drawText(geom.left, band_top + 13,
                             painter.fontMetrics().elidedText(note, Qt::ElideRight, geom.width));
            return;
        }
        const int shown = std::min<int>(smd::kStreamMaxRows, static_cast<int>(stream_rows_.rows.size()));
        for (int r = 0; r < shown; ++r) {
            const smd::StreamByteRow& row = stream_rows_.rows[static_cast<size_t>(r)];
            const int y = band_top + r * smd::kStreamRowHeight;
            painter.fillRect(2, y + 2, 4, smd::kStreamRowHeight - 5, smd::StreamColor(row.type));
            painter.setPen(QColor(theme::color::kTextSecondary));
            painter.drawText(9, y + smd::kStreamRowHeight - 3, QStringLiteral("#%1").arg(row.track_id));
        }
        painter.setPen(QColor(theme::color::kTextMuted));
        if (stream_rows_.rows.size() > static_cast<size_t>(shown))
            painter.drawText(geom.left + 4, band_top + smd::kStreamHeight - 3,
                             tr("另有 %1 条流未在字节轴展开").arg(static_cast<int>(stream_rows_.rows.size() - shown)));
        // 口径必须写清：横轴是字节位置不是时间；柱高按全轨共用峰值归一化（小轨天然矮）；
        // 斜纹区是未展开的样本，不是「这条流没有数据」。
        const QString note = stream_rows_.truncation_note.isEmpty()
                                 ? tr("横轴=字节位置(布局投影)，非时间轴 · 柱高=桶字节(全轨共用峰值)")
                                 : tr("斜纹=未展开(%1) · 横轴为字节位置，非时间轴").arg(stream_rows_.truncation_note);
        const QString elided = painter.fontMetrics().elidedText(note, Qt::ElideRight, geom.width - 8);
        painter.drawText(geom.left + geom.width - painter.fontMetrics().horizontalAdvance(elided) - 4,
                         band_top + smd::kStreamHeight - 3, elided);
    }

    void DrawAxis(QPainter& painter, const smd::MapGeometry& geom) {
        painter.setPen(QColor(theme::color::kTextMuted));
        const int axis_y = height() - 8;
        const bool byte_axis =
            view_kind_ == smd::MapViewKind::PacketBands && bands_.axis == smd::MapBandAxis::ByteOffset;
        const bool overview = view_kind_ == smd::MapViewKind::FormatOverview;
        // 树图没有字节横轴，也不支持滚轮 / 拖拽：再画字节刻度和操作提示就是假交互。
        const bool treemap = view_kind_ == smd::MapViewKind::Treemap;
        // 事实卡片 / 树图的盒子不由横轴位置决定，画刻度只会让人误以为它是一张图。
        for (int tick = 0; tick <= 4 && !overview && !treemap; ++tick) {
            const int x = geom.left + geom.width * tick / 4;
            QString label;
            if (byte_axis) {
                label = smd::FormatBytes(static_cast<quint64>(bands_.axis_max * tick / 4.0));
            } else if (view_kind_ == smd::MapViewKind::PacketBands) {
                label = tr("%1 s").arg(bands_.duration_seconds * tick / 4.0, 0, 'f', 1);
            } else {
                const double file_x = view_.FromScreen(tick / 4.0);
                label = file_span_ > 0 ? smd::FormatBytes(static_cast<quint64>(std::max(0.0, file_x * file_span_)))
                                       : QStringLiteral("%1%").arg(tick * 25);
            }
            painter.drawText(x + 2, axis_y, label);
        }
        const QString hint = overview ? tr("点击事实卡片查看口径 · 所有字段均来自解析结果")
                             : treemap ? tr("盒子面积按压缩权重绘制 · 点击盒子查看详情 · 双击跳树页")
                             : byte_axis ? tr("横轴 = 文件字节偏移（不是时间）· 点击字节桶查看详情")
                             : view_kind_ == smd::MapViewKind::PacketBands
                                 ? tr("点击时间桶查看详情 · 双击结构图节点跳树页")
                                 : tr("横轴 = 文件跨度（均衡布局已压缩）· 滚轮缩放 · 拖拽平移 · 双击跳树页");
        painter.drawText(width() - smd::kPlotRight - painter.fontMetrics().horizontalAdvance(hint), axis_y, hint);
    }

    void DrawHoverCard(QPainter& painter) {
        if (hovered_ < 0 || hovered_ >= static_cast<int>(Visuals().size()))
            return;
        const smd::MapVisual& visual = Visuals()[hovered_];
        QStringList lines;
        if (visual.node_index >= 0 && visual.node_index < static_cast<int>(nodes_.size())) {
            const smd::MapNode& node = nodes_[visual.node_index];
            const double pct = file_span_ > 0 ? 100.0 * node.size / file_span_ : 0.0;
            lines << node.name << tr("偏移 0x%1 · 大小 %2").arg(node.offset, 0, 16).arg(smd::FormatBytes(node.size))
                  << tr("L%1 · 占文件 %2%").arg(node.depth).arg(pct, 0, 'f', 2);
        } else if (visual.track_index >= 0 && visual.track_index < static_cast<int>(bands_.tracks.size())) {
            const smd::PacketBandTrack& track = bands_.tracks[visual.track_index];
            if (visual.bin_index >= 0 && visual.bin_index < static_cast<int>(track.bins.size())) {
                const smd::PacketBandBin& bin = track.bins[visual.bin_index];
                if (bands_.axis == smd::MapBandAxis::ByteOffset)
                    lines << tr("%1 – %2").arg(smd::FormatBytes(static_cast<quint64>(bin.t0)),
                                               smd::FormatBytes(static_cast<quint64>(bin.t1)));
                else
                    lines << tr("%1 – %2 s").arg(bin.t0, 0, 'f', 2).arg(bin.t1, 0, 'f', 2);
                lines << tr("%1 条 · %2").arg(bin.count).arg(smd::FormatBytes(bin.bytes))
                      << tr("关键帧 %1").arg(bin.keyframes);
            }
        } else if (visual.fact_index >= 0 && visual.fact_index < static_cast<int>(profile_.facts.size())) {
            const smd::FormatFact& fact = profile_.facts[static_cast<size_t>(visual.fact_index)];
            lines << fact.label << fact.value;
            if (!fact.note.isEmpty())
                lines << fact.note;
        } else if (visual.stream_row >= 0 && visual.stream_row < static_cast<int>(stream_rows_.rows.size())) {
            const smd::StreamByteRow& row = stream_rows_.rows[static_cast<size_t>(visual.stream_row)];
            lines << row.label << stream_rows_.source;
            if (row.unexpanded_samples > 0)
                lines << tr("声明 %1 个样本 / 已展开 %2 个，右侧 %3 个未展开")
                             .arg(row.declared_samples)
                             .arg(row.expanded_samples)
                             .arg(row.unexpanded_samples);
            if (visual.stream_bin >= 0 && visual.stream_bin < static_cast<int>(row.bins.size())) {
                const smd::StreamByteBin& bin = row.bins[static_cast<size_t>(visual.stream_bin)];
                lines << tr("%1 个样本 · %2 · 关键帧 %3")
                             .arg(bin.count)
                             .arg(smd::FormatBytes(bin.bytes))
                             .arg(bin.keyframes);
            }
        }
        if (lines.isEmpty())
            return;
        int text_w = 0;
        for (const QString& line : lines)
            text_w = std::max(text_w, painter.fontMetrics().horizontalAdvance(line));
        const int w = std::min(width() - 16, text_w + 16);
        const int h = 12 + lines.size() * 14;
        const QRect anchor = visual.rect;
        const int x = std::max(4, std::min(width() - w - 4, anchor.x() + 4));
        const int y = std::max(4, std::min(height() - h - 4, anchor.bottom() + 6));
        painter.fillRect(QRect(x, y, w, h), QColor(1, 6, 14, 238));
        painter.setPen(QColor(theme::color::kBorderLight));
        painter.drawRect(QRect(x, y, w, h).adjusted(0, 0, -1, -1));
        for (int i = 0; i < lines.size(); ++i) {
            painter.setPen(QColor(i == 0 ? theme::color::kTextPrimary : theme::color::kTextSecondary));
            painter.drawText(x + 8, y + 16 + i * 14,
                             painter.fontMetrics().elidedText(lines[i], Qt::ElideRight, w - 16));
        }
    }

    std::vector<smd::MapNode> nodes_;
    std::vector<model::ContainerStreamInfo> streams_;
    std::map<std::string, std::string> metadata_;
    smd::PacketBandData bands_;
    smd::StreamByteRows stream_rows_;
    smd::FormatProfile profile_;
    QString format_name_;
    QString summary_;
    QString empty_hint_;
    bool truncated_ = false;
    bool enabled_ = true;
    quint64 file_span_ = 0;
    smd::MapLayoutMode mode_ = smd::MapLayoutMode::Balanced;
    smd::MapViewKind view_kind_ = smd::MapViewKind::Icicle;
    smd::MapViewport view_;
    int rows_ = 1;
    int total_layers_ = 1;
    int first_row_ = 0;
    int selected_ = -1;
    int selected_bin_track_ = -1;
    int selected_bin_index_ = -1;
    int selected_fact_ = -1;
    int selected_stream_row_ = -1;
    int selected_stream_bin_ = -1;
    int hovered_ = -1;
    QVector<int> hits_;

    mutable std::vector<smd::MapVisual> visuals_cache_;
    mutable bool visuals_dirty_ = true;
    bool pressed_ = false;
    bool dragging_ = false;
    QPoint press_pos_;
    QPoint last_pos_;
    double drag_y_accum_ = 0.0;
};

// ---------------------------------------------------------------------------
// 页面
// ---------------------------------------------------------------------------
FileStructureMapPage::FileStructureMapPage(bool feature_checked, QWidget* parent) : QWidget(parent) {
    SetupUi();
    // 窗口尺寸变化（含页面从隐藏变为可见）后按新几何重算 LOD / 分桶。
    // 用防抖计时器：拖拽缩放时只在停稳后重建一次。
    relayout_timer_ = new QTimer(this);
    relayout_timer_->setSingleShot(true);
    relayout_timer_->setInterval(120);
    connect(relayout_timer_, &QTimer::timeout, this, [this]() {
        if (!result_.valid || !canvas_)
            return;
        const int cursor = hit_cursor_;
        RebuildNodes();
        // resize 不改变节点顺序，命中游标应保留，别让用户搜到一半被重置。
        hit_cursor_ = cursor < hits_.size() ? cursor : -1;
        UpdateHitLabel();
    });
    feature_toggle_->setChecked(feature_checked);
    Refresh();
}

void FileStructureMapPage::SetupUi() {
    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 0, 4, 4);
    layout->setSpacing(2);

    // 页头只有一行：[标题] … [启用分析] [导出]。所有画布参数都放第二行工具条，
    // 免得页头出现第二个分析入口，也免得挤窄标题。
    QWidget* title_row = new QWidget(this);
    QHBoxLayout* header = new QHBoxLayout(title_row);
    header->setContentsMargins(0, 0, 0, 0);
    title_label_ = new QLabel(tr("文件结构图谱"), title_row);
    title_label_->setObjectName(QStringLiteral("PageTitle"));
    title_label_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    header->addWidget(title_label_);
    header->addStretch();

    feature_toggle_ = new QCheckBox(tr("启用分析"), title_row);
    feature_toggle_->setObjectName(QStringLiteral("fileStructureMapFeatureToggle"));
    feature_toggle_->setToolTip(
        tr("与「文件结构」页的「启用分析」联动：开启后解析容器结构并绘制图谱；关闭只停止本页绘制，"
           "不会丢弃已收到的结果。"));
    connect(feature_toggle_, &QCheckBox::toggled, this, [this](bool checked) {
        if (canvas_)
            canvas_->SetDrawingEnabled(checked);
        emit FeatureToggled(checked);
    });
    header->addWidget(feature_toggle_);
    header->addWidget(
        MakeExportMenuButton(title_row, {{tr("结构节点 CSV…"), [this]() { OnExportCsv(); },
                                          tr("按结构树顺序导出全部节点的名称 / 类型 / 偏移 / 大小 / 层级")},
                                         {tr("结构数据 JSON…"), [this]() { OnExportJson(); },
                                          tr("导出结构树、流、元数据与完整性标记（分五维，不合成一个完成态）")},
                                         {tr("当前视图 SVG…"), [this]() { OnExportSvg(); },
                                          tr("把当前视图导出为矢量图：矩形 / 标签 / 信息栏 / 图例 / 流带与斜纹都一致"
                                             "（不含坐标轴刻度、悬停与选中高亮）")}}));
    layout->addWidget(title_row);

    status_label_ = new QLabel(tr("打开媒体文件并启用分析后将生成结构图谱"), this);
    status_label_->setObjectName(QStringLiteral("SectionLabel"));
    status_label_->setWordWrap(true);
    status_label_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    layout->addWidget(status_label_);

    // 完整性条：分析成功 / 结论完整 / 扫描窗口 / 抽样 / 裁剪 / 错误原因逐条分色展示。
    // 绝不显示"完成"两个字 —— 半份结果配上"完成"就是误导。
    coverage_label_ = new QLabel(this);
    coverage_label_->setObjectName(QStringLiteral("StructureMapCoverage"));
    coverage_label_->setWordWrap(true);
    coverage_label_->setTextFormat(Qt::RichText);
    coverage_label_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    layout->addWidget(coverage_label_);

    // 第二行工具条：这里不能出现第二个「启用分析」/「开始分析」，也不能出现第二个
    // QCheckBox（页头测试按控件形态数入口）。所以全部用下拉框 / 输入框 / 工具按钮。
    // 两行工具条：第一行是视图口径（视图 / 布局 / 层级 / 搜索），第二行是搜索命中
    // 与缩放、定位操作。以前挤在一行，最窄时整条工具条比应用最小视口还宽，页头的
    // 「启用分析 / 导出」被一起推出可视区（实机 1394x752 复现）。拆成两行后每行都
    // 能放进最小视口，页头也就不再需要横向滚动。
    QWidget* toolbar = new QWidget(this);
    toolbar->setObjectName(QStringLiteral("StructureMapToolbar"));
    QVBoxLayout* tool_rows = new QVBoxLayout(toolbar);
    tool_rows->setContentsMargins(2, 0, 2, 0);
    tool_rows->setSpacing(4);
    auto make_tool_row = [toolbar, tool_rows]() {
        QWidget* line = new QWidget(toolbar);
        QHBoxLayout* row = new QHBoxLayout(line);
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(4);
        tool_rows->addWidget(line);
        return row;
    };
    QHBoxLayout* tools = make_tool_row();

    view_combo_ = new QComboBox(toolbar);
    view_combo_->setObjectName(QStringLiteral("StructureMapViewKind"));
    view_combo_->addItem(tr("结构图（层级带）"));
    view_combo_->addItem(tr("字节树图（面积）"));
    view_combo_->addItem(tr("时间轴包带"));
    view_combo_->addItem(tr("格式概览（逐格式事实）"));
    view_combo_->setToolTip(tr("同一份结构结果换四种口径看：层级深度 / 面积 / 包带 / 逐格式事实；"
                               "不适用的视图会置灰，理由见「格式概览」"));
    connect(view_combo_, &QComboBox::currentIndexChanged, this,
            [this](int index) { SetViewKind(static_cast<smd::MapViewKind>(index)); });
    tools->addWidget(view_combo_);

    layout_combo_ = new QComboBox(toolbar);
    layout_combo_->setObjectName(QStringLiteral("StructureMapLayoutMode"));
    layout_combo_->addItem(tr("均衡布局"));
    layout_combo_->addItem(tr("字节占比"));
    layout_combo_->setToolTip(tr("均衡布局压缩字节占比让元数据盒子可见；字节占比按真实偏移与大小还原"));
    layout_combo_->setCurrentIndex(static_cast<int>(mode_));
    connect(layout_combo_, &QComboBox::currentIndexChanged, this,
            [this](int index) { SetLayoutMode(static_cast<smd::MapLayoutMode>(index)); });
    tools->addWidget(layout_combo_);

    depth_combo_ = new QComboBox(toolbar);
    depth_combo_->setObjectName(QStringLiteral("StructureMapDepth"));
    depth_combo_->addItem(tr("全部层级"));
    connect(depth_combo_, &QComboBox::currentIndexChanged, this,
            [this](int index) { SetVisibleLayers(index <= 0 ? 0 : index); });
    tools->addWidget(depth_combo_);

    search_edit_ = new QLineEdit(toolbar);
    search_edit_->setObjectName(QStringLiteral("StructureMapSearch"));
    search_edit_->setPlaceholderText(tr("搜索节点名称 / 类型 / 值"));
    search_edit_->setClearButtonEnabled(true);
    search_edit_->setMinimumWidth(150);
    connect(search_edit_, &QLineEdit::textChanged, this, [this](const QString& text) { SetSearchQuery(text); });
    tools->addWidget(search_edit_);
    tools->addStretch();

    // 第二行：搜索命中与缩放 / 定位操作
    QHBoxLayout* tools_actions = make_tool_row();

    hit_label_ = new QLabel(tr("输入关键字搜索节点"), toolbar);
    hit_label_->setObjectName(QStringLiteral("StructureMapHitCount"));
    hit_label_->setMinimumWidth(90);
    tools_actions->addWidget(hit_label_);

    // 同名节点（stsd / 多个 moof / 大量重复表项）只靠"上一个 / 下一个"很难定位，
    // 命中列表把路径和字节区间直接摊开，供用户按名字挑。
    hits_combo_ = new QComboBox(toolbar);
    hits_combo_->setObjectName(QStringLiteral("StructureMapHitList"));
    hits_combo_->setMinimumWidth(160);
    hits_combo_->setMaximumWidth(320);
    // 路径可能很长：按"最短字符数"定宽，避免下拉框把工具条撑爆；弹层里仍显示完整路径。
    hits_combo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    hits_combo_->setMinimumContentsLength(18);
    hits_combo_->setMaxVisibleItems(20);
    hits_combo_->setEnabled(false);
    hits_combo_->setAccessibleName(tr("结构图谱搜索命中列表"));
    connect(hits_combo_, &QComboBox::activated, this, [this](int row) {
        if (row < 0 || row >= hits_.size())
            return;
        hit_cursor_ = row;
        SelectNode(hits_[row]);
        FocusNode(hits_[row]);
        UpdateHitLabel();
    });
    tools_actions->addWidget(hits_combo_);

    auto add_tool = [&](const QString& text, const QString& tip, const std::function<void()>& action) {
        QToolButton* button = new QToolButton(toolbar);
        button->setText(text);
        button->setToolTip(tip);
        button->setAutoRaise(true);
        connect(button, &QToolButton::clicked, this, action);
        tools_actions->addWidget(button);
        return button;
    };
    add_tool(QStringLiteral("◀"), tr("上一个命中"), [this]() {
        if (hits_.isEmpty())
            return;
        hit_cursor_ = (hit_cursor_ < 0 ? 0 : (hit_cursor_ - 1 + hits_.size()) % hits_.size());
        SelectNode(hits_[hit_cursor_]);
        FocusNode(hits_[hit_cursor_]);
        UpdateHitLabel();
    });
    add_tool(QStringLiteral("▶"), tr("下一个命中"), [this]() {
        if (hits_.isEmpty())
            return;
        hit_cursor_ = (hit_cursor_ + 1) % hits_.size();
        SelectNode(hits_[hit_cursor_]);
        FocusNode(hits_[hit_cursor_]);
        UpdateHitLabel();
    });
    zoom_in_btn_ = add_tool(QStringLiteral("＋"), tr("放大当前字节区间"), [this]() {
        canvas_->SetView(smd::ZoomAt(canvas_->view(), canvas_->view().FromScreen(0.5), 1.4));
    });
    zoom_out_btn_ = add_tool(QStringLiteral("－"), tr("缩小当前字节区间"), [this]() {
        canvas_->SetView(smd::ZoomAt(canvas_->view(), canvas_->view().FromScreen(0.5), 1.0 / 1.4));
    });
    focus_btn_ = add_tool(tr("聚焦选中"), tr("把选中节点的字节区间铺满画布（Shift+双击同效）"),
                          [this]() { FocusNode(selected_); });
    add_tool(tr("定位结构树"), tr("切到「文件结构」页并选中同名节点（双击节点同效）"),
             [this]() { RequestJumpToTree(); });
    add_tool(tr("适应窗口"), tr("复位缩放、平移与垂直滚动"), [this]() { ResetView(); });
    tools_actions->addStretch();
    layout->addWidget(toolbar);

    QWidget* content = new QWidget(this);
    QHBoxLayout* content_layout = new QHBoxLayout(content);
    content_layout->setContentsMargins(0, 0, 0, 0);
    content_layout->setSpacing(4);
    canvas_ = new StructureMapCanvas(content);
    canvas_->setObjectName(QStringLiteral("StructureMapCanvas"));
    content_layout->addWidget(canvas_, 1);
    canvas_->on_select = [this](int index) { SelectNode(index); };
    canvas_->on_step = [this](int dx, int dy) { StepSelection(dx, dy); };
    canvas_->on_bin_select = [this](int track, int bin) {
        selected_bin_track_ = track;
        selected_bin_index_ = bin;
        canvas_->SetBinSelection(track, bin);
        UpdateDetail();
    };
    canvas_->on_fact_select = [this](int index) {
        selected_fact_ = index;
        canvas_->SetFactSelection(index);
        UpdateDetail();
    };
    canvas_->on_stream_bin = [this](int row, int bin) { SelectStreamBin(row, bin); };
    canvas_->on_focus = [this](int index) {
        if (index >= 0)
            FocusNode(index);
        else
            ResetView();
    };
    canvas_->on_jump = [this](int index) {
        SelectNode(index);
        RequestJumpToTree();
    };

    detail_label_ = new QLabel(content);
    detail_label_->setObjectName(QStringLiteral("StructureMapDetail"));
    detail_label_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    detail_label_->setWordWrap(true);
    detail_label_->setTextFormat(Qt::RichText);
    detail_label_->setFrameShape(QFrame::StyledPanel);
    detail_label_->setFixedWidth(250);
    detail_label_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
    content_layout->addWidget(detail_label_);
    layout->addWidget(content, 1);

    QLabel* boundary = new QLabel(
        tr("底部色带是样本真实偏移按当前布局投影后的位置：音视频样本交错存放于 mdat（在 ftyp / moov 之后），"
           "流本身不是字节区间，两份流也不各占半份文件。"
           "双击图中节点跳「文件结构」树页；Shift+双击聚焦该区间。包带来自已持久化的样本表 / 分片清单 / EBML 块摘要，"
           "逐包数据在 demux 时已释放；EBML 块只能按字节偏移分桶，不是时间轴。覆盖度以完整性条与「格式概览」为准。"),
        this);
    boundary->setObjectName(QStringLiteral("StructureMapBoundaryNote"));
    boundary->setWordWrap(true);
    boundary->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    layout->addWidget(boundary);
    UpdateDetail();
    UpdateCoverageUi();
}

void FileStructureMapPage::SetResult(const model::ContainerStructureResult& result) {
    has_attempt_ = true;
    result_ = result;
    bands_dirty_ = true;
    title_label_->setText(result_.valid ? QString::fromStdString(result_.format_name) + tr(" 结构图谱")
                                        : tr("文件结构图谱"));
    selected_ = -1;
    selected_bin_track_ = -1;
    selected_bin_index_ = -1;
    selected_fact_ = -1;
    selected_stream_row_ = -1;
    selected_stream_bin_ = -1;
    hit_cursor_ = -1;
    // 新文件 / 新结果从整幅视图开始，别把上一个文件的缩放与滚动带过来。
    ResetView();
    Refresh();
}

void FileStructureMapPage::SetError(const QString& message) {
    has_attempt_ = true;
    result_ = model::ContainerStructureResult{};
    bands_dirty_ = true;
    // 原因写进结果，完整性条与状态栏用同一份措辞。
    result_.error_message = message.toStdString();
    title_label_->setText(tr("文件结构图谱"));
    ResetView();
    Refresh();
}

void FileStructureMapPage::Clear() {
    has_attempt_ = false;
    result_ = model::ContainerStructureResult{};
    bands_dirty_ = true;
    title_label_->setText(tr("文件结构图谱"));
    SetSearchQuery(QString());
    selected_ = -1;
    selected_bin_track_ = -1;
    selected_bin_index_ = -1;
    selected_fact_ = -1;
    selected_stream_row_ = -1;
    selected_stream_bin_ = -1;
    hit_cursor_ = -1;
    ResetView();
    Refresh();
}

int FileStructureMapPage::NodeCount() const {
    return static_cast<int>(nodes_.size());
}

bool FileStructureMapPage::HasData() const {
    return result_.valid && !nodes_.empty();
}

bool FileStructureMapPage::DrawingEnabled() const {
    return feature_toggle_ != nullptr && feature_toggle_->isChecked();
}

QString FileStructureMapPage::StatusText() const {
    return status_label_->text();
}

QString FileStructureMapPage::CoverageText() const {
    return coverage_label_->text();
}

smd::MapCoverage FileStructureMapPage::Coverage() const {
    return coverage_;
}

smd::PacketBandData FileStructureMapPage::Bands() const {
    return bands_;
}

smd::FormatProfile FileStructureMapPage::Profile() const {
    return profile_;
}

int FileStructureMapPage::SelectedFact() const {
    return selected_fact_;
}

bool FileStructureMapPage::ViewSupported(smd::MapViewKind kind) const {
    return smd::ViewSupported(profile_, kind);
}

QString FileStructureMapPage::ViewUnsupportedNote() const {
    return smd::ViewUnsupportedReason(profile_, smd::MapViewKind::Treemap);
}

int FileStructureMapPage::VisualCount() const {
    return canvas_->VisualCount();
}

smd::StreamByteRows FileStructureMapPage::StreamRows() const {
    return stream_rows_;
}

double FileStructureMapPage::ViewScale() const {
    return canvas_->view().scale;
}

smd::MapLayoutMode FileStructureMapPage::LayoutMode() const {
    return mode_;
}

smd::MapViewKind FileStructureMapPage::ViewKind() const {
    return view_kind_;
}

int FileStructureMapPage::SelectedNode() const {
    return selected_;
}

int FileStructureMapPage::HitCount() const {
    return hits_.size();
}

int FileStructureMapPage::FirstVisibleRow() const {
    return canvas_ ? canvas_->first_row() : 0;
}

int FileStructureMapPage::VisibleRowCount() const {
    return canvas_ ? canvas_->rows() : 0;
}

QString FileStructureMapPage::DetailText() const {
    return detail_label_->text();
}

QString FileStructureMapPage::EmptyHintText() const {
    return canvas_ ? canvas_->EmptyHint() : QString();
}

QString FileStructureMapPage::SearchQuery() const {
    return search_edit_->text();
}

void FileStructureMapPage::RebuildNodes() {
    // 格式画像先算：它决定哪些视图 / 布局口径对本格式成立，也决定窗口叠加画在哪。
    profile_ = smd::BuildFormatProfile(result_);
    tree_depth_ = smd::TreeMaxDepth(result_);
    file_span_ = smd::FileSpan(result_);
    depth_truncated_ = tree_depth_ > smd::kMaxTreeDepth;

    const int plot_width = std::max(1, canvas_->width() - smd::kDepthLabelWidth - smd::kPlotRight);
    const smd::MapLod lod = smd::ComputeLod(plot_width, canvas_->height(), tree_depth_);
    int rows = 1;
    int total_layers = 1;
    ComputeRowBudget(plot_width, canvas_->height(), &rows, &total_layers);

    // 一次 DFS 拿到"多一个"，前半段就是正式节点。原来跑两遍 CollectNodes，
    // 大文件上等于白扫两次元素树。
    const std::vector<smd::MapNode> collected =
        smd::CollectNodes(result_, smd::kMaxTreeDepth, lod.max_nodes + 1, mode_);
    nodes_truncated_ = collected.size() > static_cast<size_t>(lod.max_nodes);
    const size_t keep = std::min<size_t>(collected.size(), static_cast<size_t>(lod.max_nodes));
    nodes_.assign(collected.begin(), collected.begin() + keep);
    // 换了布局 / 层级后节点集合可能变了，旧命中索引不能留着指到别的盒子上。
    hits_ = smd::MatchNodes(nodes_, SearchQuery());
    hit_cursor_ = -1;
    RebuildDepthCombo();
    UpdateHitLabel();

    // 包带桶数跟画布宽度走：窄窗口少画几个桶，但每桶仍覆盖同样长的时间窗。
    // 包带只由 result_ 与桶数决定，跟层级 / 布局无关：窗口缩放时不必重扫全部样本。
    const int bins = std::max(16, std::min(160, plot_width / 6));
    if (bands_dirty_ || bins != bands_bins_) {
        bands_ = smd::BuildPacketBands(result_, bins);
        bands_bins_ = bins;
        bands_dirty_ = false;
    }
    // 分桶用与上方结构盒相同的布局投影；没有样本偏移时一行都不画。
    // 切「字节占比 / 均衡布局」时 nodes_ 会重建，这里必须跟着重算，否则色带会停在旧口径。
    const smd::MapLayoutProjection projection = smd::BuildLayoutProjection(nodes_);
    stream_rows_ = smd::BuildStreamByteRows(result_, bins, projection);
    coverage_ = smd::BuildCoverage(result_, nodes_truncated_, depth_truncated_);
    ApplyViewAvailability();

    canvas_->SetData(
        nodes_, result_.streams, result_.valid ? QString::fromStdString(result_.format_name) : tr("文件结构图谱"),
        QString::fromStdString(result_.summary), result_.metadata, nodes_truncated_ || depth_truncated_, file_span_,
        DrawingEnabled(), mode_, view_kind_, bands_, rows, total_layers, profile_, stream_rows_);
    canvas_->SetSelection(selected_);
    canvas_->SetBinSelection(selected_bin_track_, selected_bin_index_);
    canvas_->SetFactSelection(selected_fact_);
    canvas_->SetStreamSelection(selected_stream_row_, selected_stream_bin_);
    canvas_->SetHits(hits_);
}

void FileStructureMapPage::ComputeRowBudget(int plot_width, int plot_height, int* rows, int* total_layers) const {
    const smd::MapLod lod = smd::ComputeLod(plot_width, plot_height, tree_depth_);
    int want_rows = lod.rows;
    int want_total = std::min(tree_depth_ + 1, smd::kMaxTreeDepth + 1);
    if (visible_layers_ > 0) {
        want_rows = std::min(visible_layers_, want_rows);
        want_total = std::min(visible_layers_, want_total);
    }
    *rows = std::max(1, want_rows);
    *total_layers = std::max(*rows, want_total);
}

void FileStructureMapPage::RevealNodeRow(int index) {
    if (!canvas_ || index < 0 || index >= static_cast<int>(nodes_.size()))
        return;
    const int depth = nodes_[index].depth;
    // 用户把层级收窄过，深层节点根本不在窗口里：定位前先放开到「全部层级」。
    if (visible_layers_ > 0 && depth >= visible_layers_) {
        visible_layers_ = 0;
        if (depth_combo_) {
            QSignalBlocker blocker(depth_combo_);
            depth_combo_->setCurrentIndex(0);
        }
    }
    int rows = 1;
    int total_layers = 1;
    const int plot_width = std::max(1, canvas_->width() - smd::kDepthLabelWidth - smd::kPlotRight);
    ComputeRowBudget(plot_width, canvas_->height(), &rows, &total_layers);
    canvas_->SetRows(rows, total_layers);
    const int first = canvas_->first_row();
    int target = first;
    if (depth < first)
        target = depth;
    else if (depth >= first + rows)
        target = depth - rows + 1;
    if (target != first)
        canvas_->SetFirstRow(target);
}

void FileStructureMapPage::ScheduleRelayout() {
    if (relayout_timer_)
        relayout_timer_->start();
}

void FileStructureMapPage::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (result_.valid)
        ScheduleRelayout();
}

void FileStructureMapPage::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    // 结果可能在页面隐藏时到达，当时算出的 LOD 用的是旧几何。
    if (result_.valid)
        ScheduleRelayout();
}

void FileStructureMapPage::RebuildDepthCombo() {
    if (!depth_combo_)
        return;
    const int layers = std::min(std::max(1, tree_depth_ + 1), 8);
    // 只更新项数与文案，不每次 SetResult 都毁掉重建 —— combo 在布局测试里也算可见控件。
    QSignalBlocker blocker(depth_combo_);
    while (depth_combo_->count() < layers + 1)
        depth_combo_->addItem(QString());
    while (depth_combo_->count() > layers + 1)
        depth_combo_->removeItem(depth_combo_->count() - 1);
    depth_combo_->setItemText(0, tr("全部层级"));
    for (int i = 1; i <= layers; ++i)
        depth_combo_->setItemText(i, tr("%1 层").arg(i));
    const int index = visible_layers_ > 0 ? std::min(visible_layers_, layers) : 0;
    depth_combo_->setCurrentIndex(std::min(index, depth_combo_->count() - 1));
}

void FileStructureMapPage::ApplyViewAvailability() {
    if (!view_combo_)
        return;
    // 不适用的视图直接置灰，而不是让用户在下拉里选到一张失真 / 空白的图。
    const bool treemap_ok = ViewSupported(smd::MapViewKind::Treemap);
    if (auto* model = qobject_cast<QStandardItemModel*>(view_combo_->model())) {
        if (QStandardItem* item = model->item(static_cast<int>(smd::MapViewKind::Treemap)))
            item->setEnabled(treemap_ok);
    }
    if (!treemap_ok && view_kind_ == smd::MapViewKind::Treemap)
        view_kind_ = smd::MapViewKind::Icicle;
    if (view_combo_->currentIndex() != static_cast<int>(view_kind_)) {
        QSignalBlocker blocker(view_combo_);
        view_combo_->setCurrentIndex(static_cast<int>(view_kind_));
    }

    // 没有可比较的 size 时「字节占比」也是假的（会退化成等宽，却挂着字节的名字）。
    if (layout_combo_) {
        const bool bytes_ok = profile_.has_byte_layout;
        if (auto* model = qobject_cast<QStandardItemModel*>(layout_combo_->model())) {
            if (QStandardItem* item = model->item(static_cast<int>(smd::MapLayoutMode::ByteProportional)))
                item->setEnabled(bytes_ok);
        }
        if (!bytes_ok && mode_ == smd::MapLayoutMode::ByteProportional) {
            mode_ = smd::MapLayoutMode::Balanced;
            QSignalBlocker blocker(layout_combo_);
            layout_combo_->setCurrentIndex(static_cast<int>(mode_));
        }
    }
}

void FileStructureMapPage::Refresh() {
    RebuildNodes();

    if (!result_.valid) {
        if (!has_attempt_) {
            // 「还没分析」不是失败：默认关闭的 feature、刚换文件都会走到这里。
            const QString hint = tr("打开媒体文件并启用分析后将生成结构图谱");
            status_label_->setText(hint);
            canvas_->SetEmptyHint(hint);
        } else {
            const QString reason =
                result_.error_message.empty() ? tr("无法分析该格式") : QString::fromStdString(result_.error_message);
            const QString hint = tr("结构分析失败：%1").arg(reason);
            status_label_->setText(hint);
            // 画布中央与状态栏用同一句原因，避免画布还停在"打开媒体文件"的假空态。
            canvas_->SetEmptyHint(hint);
        }
        UpdateDetail();
        UpdateCoverageUi();
        return;
    }
    if (nodes_.empty()) {
        const QString hint = tr("结构树为空：本次解析没有产出可绘制的节点");
        status_label_->setText(hint);
        canvas_->SetEmptyHint(hint);
        UpdateDetail();
        UpdateCoverageUi();
        return;
    }
    canvas_->SetEmptyHint(QString());
    QString status = tr("%1 · %2 个顶层元素 · %3 条流 · 图上 %4 个节点")
                         .arg(QString::fromStdString(result_.format_name))
                         .arg(result_.element_tree.size())
                         .arg(result_.streams.size())
                         .arg(nodes_.size());
    if (nodes_truncated_)
        status += tr(" · 已按预算裁剪");
    if (depth_truncated_)
        status += tr(" · 深度已裁剪");
    status += tr(" · 结构骨架（载荷 / 逐包不展开）");
    status_label_->setText(status);
    UpdateDetail();
    UpdateCoverageUi();
}

void FileStructureMapPage::UpdateCoverageUi() {
    if (!coverage_label_)
        return;
    if (!has_attempt_) {
        coverage_ = smd::MapCoverage{};
        coverage_label_->clear();
        coverage_label_->setVisible(false);
        return;
    }
    coverage_label_->setVisible(true);
    coverage_ = smd::BuildCoverage(result_, nodes_truncated_, depth_truncated_);
    if (coverage_.facts.isEmpty()) {
        coverage_label_->setText(QString());
        return;
    }
    QString html = QStringLiteral("<span style='color:%1'><b>完整性</b> </span>")
                       .arg(QString::fromLatin1(theme::color::kTextPrimary));
    for (int i = 0; i < coverage_.facts.size(); ++i) {
        const QString& fact = coverage_.facts[i];
        const bool bad = fact.contains(QStringLiteral("失败")) || fact.contains(QStringLiteral("错误"));
        const bool caution = fact.contains(QStringLiteral("裁剪")) || fact.contains(QStringLiteral("截断")) ||
                             fact.contains(QStringLiteral("窗口")) || fact.contains(QStringLiteral("抽查")) ||
                             fact.contains(QStringLiteral("无 size")) || fact.contains(QStringLiteral("抽样"));
        const QString color = bad       ? QString::fromLatin1(theme::color::kDanger)
                              : caution ? QString::fromLatin1(theme::color::kWarning)
                                        : QString::fromLatin1(theme::color::kTextSecondary);
        html += QStringLiteral("<span style='color:%1'>%2</span>").arg(color, HtmlEscape(fact));
        if (i + 1 < coverage_.facts.size())
            html +=
                QStringLiteral(" <span style='color:%1'>·</span> ").arg(QString::fromLatin1(theme::color::kTextMuted));
    }
    if (coverage_.conclusion_complete)
        html += QStringLiteral(" <span style='color:%1'>[结构骨架完整]</span>")
                    .arg(QString::fromLatin1(theme::color::kAccent));
    coverage_label_->setText(html);
}

void FileStructureMapPage::UpdateDetail() {
    if (!detail_label_)
        return;
    if (selected_fact_ >= 0 && view_kind_ == smd::MapViewKind::FormatOverview) {
        const QString text = smd::DescribeFormatFact(profile_, selected_fact_);
        if (!text.isEmpty()) {
            detail_label_->setText(text);
            return;
        }
    }
    if (selected_bin_track_ >= 0 && view_kind_ == smd::MapViewKind::PacketBands) {
        const QString text = smd::DescribeBandBin(bands_, selected_bin_track_, selected_bin_index_);
        if (!text.isEmpty()) {
            detail_label_->setText(text);
            return;
        }
    }
    if (selected_stream_row_ >= 0 && view_kind_ == smd::MapViewKind::Icicle) {
        const QString text = smd::DescribeStreamByteBin(stream_rows_, selected_stream_row_, selected_stream_bin_);
        if (!text.isEmpty()) {
            detail_label_->setText(text);
            return;
        }
    }
    if (selected_ >= 0 && selected_ < static_cast<int>(nodes_.size())) {
        const QString path = smd::BuildNodePath(nodes_, selected_);
        detail_label_->setText(tr("<div style='color:%1'><b>节点详情</b></div>"
                                  "<div style='color:%2;margin-bottom:6px'>路径：%3</div>")
                                   .arg(QString::fromLatin1(theme::color::kTextPrimary),
                                        QString::fromLatin1(theme::color::kTextSecondary), HtmlEscape(path)) +
                               smd::DescribeNode(nodes_[selected_], file_span_));
        return;
    }
    if (!result_.valid || nodes_.empty()) {
        detail_label_->setText(tr("<div style='color:%1'><b>节点详情</b></div><div style='color:%2'>"
                                  "尚无结构数据。打开文件后，单击图中任意节点可查看类型、偏移、大小与字节区间。</div>")
                                   .arg(QString::fromLatin1(theme::color::kTextPrimary),
                                        QString::fromLatin1(theme::color::kTextSecondary)));
        return;
    }
    QString meta_lines;
    int shown = 0;
    for (const auto& entry : result_.metadata) {
        if (shown++ >= 6)
            break;
        meta_lines +=
            tr("<div style='color:%1'>%2: %3</div>")
                .arg(QString::fromLatin1(theme::color::kTextSecondary), HtmlEscape(QString::fromStdString(entry.first)),
                     HtmlEscape(QString::fromStdString(entry.second)));
    }
    detail_label_->setText(tr("<div style='color:%1'><b>文件概览</b></div>"
                              "<div style='color:%2;margin-bottom:6px'>%3 · %4 个顶层元素 · %5 条流 · %6 层</div>"
                              "<div style='color:%2'>单击节点查看详情<br>双击跳结构树页<br>"
                              "Shift+双击聚焦区间<br>切到包带视图看时间轴密度</div>"
                              "<hr><div style='color:%1'><b>元数据</b></div>")
                               .arg(QString::fromLatin1(theme::color::kTextPrimary),
                                    QString::fromLatin1(theme::color::kTextSecondary),
                                    HtmlEscape(QString::fromStdString(result_.format_name)))
                               .arg(result_.element_tree.size())
                               .arg(result_.streams.size())
                               .arg(tree_depth_ + 1) +
                           meta_lines);
}

void FileStructureMapPage::UpdateHitLabel() {
    if (!hit_label_)
        return;
    const QString query = search_edit_ ? search_edit_->text().trimmed() : QString();
    if (query.isEmpty()) {
        hit_label_->setText(tr("输入关键字搜索节点"));
    } else if (hits_.isEmpty()) {
        hit_label_->setText(tr("0 个命中"));
    } else {
        hit_label_->setText(tr("%1 个命中 · 第 %2 个").arg(hits_.size()).arg(hit_cursor_ < 0 ? 1 : hit_cursor_ + 1));
    }
    RebuildHitCombo();
}

void FileStructureMapPage::RebuildHitCombo() {
    if (!hits_combo_)
        return;
    QSignalBlocker blocker(hits_combo_);
    hits_combo_->clear();
    const QString query = search_edit_ ? search_edit_->text().trimmed() : QString();
    const bool has_hits = !query.isEmpty() && !hits_.isEmpty();
    hits_combo_->setEnabled(has_hits);
    if (!has_hits) {
        hits_combo_->setCurrentIndex(-1);
        hits_combo_->setToolTip(QString());
        return;
    }

    constexpr int kMaxComboHits = 200;
    const int shown = std::min<int>(hits_.size(), kMaxComboHits);
    for (int i = 0; i < shown; ++i) {
        const int node_index = hits_[i];
        if (node_index < 0 || node_index >= static_cast<int>(nodes_.size()))
            continue;
        QStringList path;
        for (int cursor = node_index, guard = 0; cursor >= 0 && cursor < static_cast<int>(nodes_.size()) && guard < 32;
             ++guard) {
            const smd::MapNode& hop = nodes_[static_cast<size_t>(cursor)];
            path.prepend(hop.name);
            cursor = hop.parent;
        }
        const smd::MapNode& node = nodes_[static_cast<size_t>(node_index)];
        QString text = path.join(QStringLiteral("/"));
        if (node.size > 0)
            text += QStringLiteral(" · %1–%2 B").arg(node.offset).arg(node.offset + node.size);
        hits_combo_->addItem(text, node_index);
    }
    hits_combo_->setCurrentIndex(hit_cursor_ >= 0 && hit_cursor_ < hits_combo_->count() ? hit_cursor_ : -1);
    hits_combo_->setToolTip(tr("共 %1 个命中，列表最多显示前 %2 个").arg(hits_.size()).arg(kMaxComboHits));
}

void FileStructureMapPage::SetSearchQuery(const QString& query) {
    if (search_edit_ && search_edit_->text() != query) {
        QSignalBlocker blocker(search_edit_);
        search_edit_->setText(query);
    }
    hits_ = smd::MatchNodes(nodes_, query);
    hit_cursor_ = -1;
    if (canvas_)
        canvas_->SetHits(hits_);
    UpdateHitLabel();
}

void FileStructureMapPage::SelectNode(int index) {
    if (index >= static_cast<int>(nodes_.size()))
        index = -1;
    selected_ = index;
    if (index >= 0) {
        selected_bin_track_ = -1;
        selected_bin_index_ = -1;
        selected_fact_ = -1;
        selected_stream_row_ = -1;
        selected_stream_bin_ = -1;
    }
    if (canvas_) {
        canvas_->SetSelection(index);
        canvas_->SetBinSelection(selected_bin_track_, selected_bin_index_);
        canvas_->SetFactSelection(selected_fact_);
        canvas_->SetStreamSelection(selected_stream_row_, selected_stream_bin_);
    }
    // 搜索命中 / 跨页定位可能落在当前纵向窗口之外，选中后顺带把该层滚进视野。
    RevealNodeRow(index);
    UpdateDetail();
}

void FileStructureMapPage::StepSelection(int dx, int dy) {
    if (nodes_.empty())
        return;
    if (selected_ < 0 || selected_ >= static_cast<int>(nodes_.size())) {
        // 没有选中时先落到第一个顶层节点，保证键盘能进入图谱内部。
        for (int i = 0; i < static_cast<int>(nodes_.size()); ++i) {
            if (nodes_[static_cast<size_t>(i)].parent < 0) {
                SelectNode(i);
                FocusNode(i);
                return;
            }
        }
        return;
    }

    const int current = selected_;
    int target = -1;
    if (dx < 0) {
        target = nodes_[static_cast<size_t>(current)].parent;
    } else if (dx > 0) {
        for (int i = 0; i < static_cast<int>(nodes_.size()); ++i) {
            if (nodes_[static_cast<size_t>(i)].parent == current) {
                target = i;
                break;
            }
        }
    } else if (dy != 0) {
        const int parent = nodes_[static_cast<size_t>(current)].parent;
        QVector<int> siblings;
        for (int i = 0; i < static_cast<int>(nodes_.size()); ++i) {
            if (nodes_[static_cast<size_t>(i)].parent == parent)
                siblings.append(i);
        }
        const int pos = siblings.indexOf(current);
        const int next = pos + (dy < 0 ? -1 : 1);
        if (pos >= 0 && next >= 0 && next < siblings.size())
            target = siblings[next];
    }

    if (target < 0 || target == current)
        return;
    SelectNode(target);
    // 父/子跳转可能跨出横向视窗；同层跳转只保证纵向可见，避免每按一次都改变缩放。
    if (dx != 0)
        FocusNode(target);
}

void FileStructureMapPage::SelectStreamBin(int row, int bin) {
    if (!stream_rows_.available || row < 0 || row >= static_cast<int>(stream_rows_.rows.size()) || bin < 0 ||
        bin >= stream_rows_.bins) {
        row = -1;
        bin = -1;
    }
    selected_stream_row_ = row;
    selected_stream_bin_ = bin;
    if (row >= 0) {
        selected_ = -1;
        selected_bin_track_ = -1;
        selected_bin_index_ = -1;
        selected_fact_ = -1;
    }
    if (canvas_) {
        canvas_->SetSelection(selected_);
        canvas_->SetBinSelection(selected_bin_track_, selected_bin_index_);
        canvas_->SetFactSelection(selected_fact_);
        canvas_->SetStreamSelection(row, bin);
    }
    UpdateDetail();
}

void FileStructureMapPage::SelectFact(int index) {
    if (index >= static_cast<int>(profile_.facts.size()))
        index = -1;
    selected_fact_ = index;
    if (index >= 0) {
        selected_ = -1;
        selected_bin_track_ = -1;
        selected_bin_index_ = -1;
    }
    if (canvas_) {
        canvas_->SetSelection(selected_);
        canvas_->SetBinSelection(selected_bin_track_, selected_bin_index_);
        canvas_->SetFactSelection(index);
    }
    UpdateDetail();
}

void FileStructureMapPage::FocusNode(int index) {
    if (!canvas_ || index < 0 || index >= static_cast<int>(nodes_.size()))
        return;
    RevealNodeRow(index);
    canvas_->SetView(smd::FitInterval(canvas_->view(), nodes_[index].x0, nodes_[index].x1));
}

void FileStructureMapPage::ResetView() {
    if (!canvas_)
        return;
    canvas_->SetView(smd::MapViewport{});
    canvas_->SetFirstRow(0);
}

void FileStructureMapPage::SetLayoutMode(smd::MapLayoutMode mode) {
    mode_ = mode;
    if (layout_combo_ && layout_combo_->currentIndex() != static_cast<int>(mode)) {
        QSignalBlocker blocker(layout_combo_);
        layout_combo_->setCurrentIndex(static_cast<int>(mode));
    }
    RebuildNodes();
}

void FileStructureMapPage::SetViewKind(smd::MapViewKind kind) {
    // 页面接口也可能被工具条以外的地方调用（测试 / 快捷键）：不适用的视图静默回退，
    // 不弹模态框，也不留下一个「用户以为切了、其实画的是空图」的状态。
    if (!ViewSupported(kind))
        kind = smd::MapViewKind::Icicle;
    view_kind_ = kind;
    if (view_combo_ && view_combo_->currentIndex() != static_cast<int>(kind)) {
        QSignalBlocker blocker(view_combo_);
        view_combo_->setCurrentIndex(static_cast<int>(kind));
    }
    selected_bin_track_ = -1;
    selected_bin_index_ = -1;
    selected_fact_ = -1;
    selected_stream_row_ = -1;
    selected_stream_bin_ = -1;
    // 包带 / 格式总览没有节点矩形：留着 selected_ 会让详情区展示一个画面上找不到锚点的节点。
    if (kind == smd::MapViewKind::PacketBands || kind == smd::MapViewKind::FormatOverview) {
        selected_ = -1;
        if (canvas_)
            canvas_->SetSelection(-1);
    }
    // 「均衡 / 字节占比」「层级」「搜索」只对层级带视图有意义；其它两个视图置灰，
    // 免得用户调了半天发现图没变（这是自绘多视图最常见的假交互）。
    const bool icicle = kind == smd::MapViewKind::Icicle;
    if (layout_combo_)
        layout_combo_->setEnabled(icicle);
    if (depth_combo_)
        depth_combo_->setEnabled(icicle);
    if (search_edit_)
        search_edit_->setEnabled(icicle);
    if (zoom_in_btn_)
        zoom_in_btn_->setEnabled(icicle);
    if (zoom_out_btn_)
        zoom_out_btn_->setEnabled(icicle);
    if (focus_btn_)
        focus_btn_->setEnabled(icicle);
    if (canvas_) {
        canvas_->SetViewKind(kind);
        canvas_->SetBinSelection(-1, -1);
        canvas_->SetFactSelection(-1);
    }
    UpdateDetail();
    UpdateHitLabel();
}

void FileStructureMapPage::SetVisibleLayers(int layers) {
    visible_layers_ = std::max(0, layers);
    RebuildNodes();
}

void FileStructureMapPage::SetFeatureChecked(bool checked) {
    if (!feature_toggle_ || feature_toggle_->isChecked() == checked)
        return;
    QSignalBlocker blocker(feature_toggle_);
    feature_toggle_->setChecked(checked);
    if (canvas_)
        canvas_->SetDrawingEnabled(checked);
}

void FileStructureMapPage::RequestJumpToTree() {
    if (selected_ < 0 || selected_ >= static_cast<int>(nodes_.size()))
        return;
    const smd::MapNode& node = nodes_[selected_];
    emit StructureNodeJumpRequested(smd::BuildNodePath(nodes_, selected_), node.offset, node.size);
}

void FileStructureMapPage::OnExportCsv() {
    const QByteArray csv = ExportCsvBytes();
    if (csv.isEmpty()) {
        QMessageBox::information(this, tr("导出"),
                                 tr("尚无有效的结构节点，未导出文件。\n请先打开媒体文件，或等待容器结构分析完成。"));
        return;
    }
    const int rows = csv.count('\n') - 1;
    ExportCsvStream(
        this, tr("导出结构节点 CSV"), QStringLiteral("structure_nodes.csv"),
        [csv](QTextStream& stream) { stream << QString::fromUtf8(csv); }, rows);
}

void FileStructureMapPage::OnExportJson() {
    const QByteArray json = ExportJsonBytes();
    if (json.isEmpty()) {
        QMessageBox::information(this, tr("导出"),
                                 tr("尚无有效的结构节点，未导出文件。\n空 JSON 分不清「没问题」和「没分析」。"));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, tr("导出结构数据 JSON"), QStringLiteral("structure_map.json"), tr("JSON 文件 (*.json);;所有文件 (*)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QMessageBox::warning(this, tr("错误"), tr("无法写入文件: %1").arg(path));
        return;
    }
    file.write(json);
    file.close();
    QMessageBox::information(this, tr("成功"), tr("已导出结构数据与完整性标记到:\n%1").arg(path));
}

QByteArray FileStructureMapPage::ExportCsvBytes() const {
    if (!result_.valid)
        return {};
    return smd::BuildStructureCsv(result_);
}

QByteArray FileStructureMapPage::ExportJsonBytes() const {
    if (!result_.valid)
        return {};
    return smd::BuildStructureJson(result_, coverage_);
}

QByteArray FileStructureMapPage::ExportSvgBytes() const {
    if (!canvas_)
        return {};
    // 信息栏 / 图例 / 流带行标签都取自画布同一份状态：菜单写「导出即所见」，
    // 导出的 SVG 就得和屏幕上看到的是同一张图，而不是只有一堆没有标注的矩形。
    smd::MapSvgChrome chrome;
    const std::pair<QString, QString> lines = canvas_->BuildInfoLines();
    chrome.header << lines.first << lines.second;
    chrome.legend = StructureMapCanvas::LegendItems();
    if (view_kind_ == smd::MapViewKind::Icicle) {
        chrome.stream_rows = canvas_->StreamRowLegend();
        chrome.stream_band_top = canvas_->StreamBandTop();
        chrome.stream_row_height = smd::kStreamRowHeight;
    }
    return smd::BuildVisualsSvg(canvas_->Visuals(), canvas_->size(), view_kind_, nodes_truncated_, chrome);
}

void FileStructureMapPage::OnExportSvg() {
    const QByteArray svg = ExportSvgBytes();
    if (svg.isEmpty()) {
        QMessageBox::information(this, tr("导出"), tr("当前视图没有可导出的节点，未生成文件。"));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(this, tr("导出当前视图 SVG"), QStringLiteral("structure_map.svg"),
                                                      tr("SVG 矢量图 (*.svg);;所有文件 (*)"));
    if (path.isEmpty())
        return;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QMessageBox::warning(this, tr("错误"), tr("无法写入文件: %1").arg(path));
        return;
    }
    file.write(svg);
    file.close();
    QMessageBox::information(this, tr("成功"), tr("已导出当前视图到:\n%1").arg(path));
}

} // namespace ui
} // namespace videoeye
