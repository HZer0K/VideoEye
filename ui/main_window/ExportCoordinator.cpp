#include "ui/main_window/ExportCoordinator.h"

#include "core/exporter/MediaExporter.h"
#include "core/player/ExportBus.h"
#include "core/player/MediaPlayer.h"
#include "ui/dialogs/MediaExportDialog.h"

#include <QFileDialog>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressDialog>

#include <algorithm>
#include <vector>

namespace videoeye {
namespace ui {

namespace {

// 解析「指定帧序号」输入: "0,4,9-19"（中文逗号、空格也认）-> 升序去重的帧序号。
// 序号从 0 开始，与实时「视频帧」页的 # 列同口径。
// 无效输入（非数字、范围写反、负数）一律返回 false，由调用方提示重输。
bool ParseFrameIndices(const QString& text, std::vector<int>& out) {
    // 一次导出的帧数上限: 上百万帧多半是输入错误（少个逗号把 10-20 写成一整段），
    // 真这么导也只会把磁盘写满。
    constexpr qint64 kMaxFrameIndices = 1000000;
    out.clear();
    QString cleaned = text;
    cleaned.replace(QChar(0xFF0C), QChar(',')); // 全角逗号
    cleaned.remove(QChar(' '));
    cleaned.remove(QChar('\t'));
    const QStringList parts = cleaned.split(QChar(','), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return false;
    for (const QString& part : parts) {
        const int dash = part.indexOf(QChar('-'));
        bool ok_first = false;
        bool ok_last = false;
        int first = 0;
        int last = 0;
        if (dash < 0) {
            first = part.toInt(&ok_first);
            last = first;
            ok_last = ok_first;
        } else {
            first = part.left(dash).toInt(&ok_first);
            last = part.mid(dash + 1).toInt(&ok_last);
        }
        if (!ok_first || !ok_last || first < 0 || last < first)
            return false;
        if (static_cast<qint64>(last) - first + 1 + static_cast<qint64>(out.size()) > kMaxFrameIndices)
            return false;
        for (int i = first; i <= last; ++i)
            out.push_back(i);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return !out.empty();
}

} // namespace

ExportCoordinator::ExportCoordinator(player::MediaPlayer* player, QWidget* dialog_parent, QObject* parent)
    : QObject(parent), player_(player), dialog_parent_(dialog_parent) {
    if (!player_) {
        return;
    }
    // 播放器导出信号自连 (原 MainWindow::SetupConnections 里的导出块整体迁来;
    // OpenFinished 等其余播放器信号仍归 MainWindow)。
    //
    // 连的是导出总线而不是门面本身：这十条信号与播放无关，门面不再替它们背书，
    // 见 core/player/ExportBus.h。信号名与参数不变，接线语义也不变。
    player::ExportBus& bus = player_->export_bus();
    connect(&bus, &player::ExportBus::VideoFrameExportStarted, this, &ExportCoordinator::OnVideoFrameExportStarted);
    connect(&bus, &player::ExportBus::VideoFrameExportProgress, this, &ExportCoordinator::OnVideoFrameExportProgress);
    connect(&bus, &player::ExportBus::VideoFrameExportFinished, this, &ExportCoordinator::OnVideoFrameExportFinished);
    connect(&bus, &player::ExportBus::VideoFrameExportCanceled, this, &ExportCoordinator::OnVideoFrameExportCanceled);
    connect(&bus, &player::ExportBus::VideoFrameExportError, this, &ExportCoordinator::OnVideoFrameExportError);
    connect(&bus, &player::ExportBus::MediaExportStarted, this, &ExportCoordinator::OnMediaExportStarted);
    connect(&bus, &player::ExportBus::MediaExportProgress, this, &ExportCoordinator::OnMediaExportProgress);
    connect(&bus, &player::ExportBus::MediaExportFinished, this, &ExportCoordinator::OnMediaExportFinished);
    connect(&bus, &player::ExportBus::MediaExportCanceled, this, &ExportCoordinator::OnMediaExportCanceled);
    connect(&bus, &player::ExportBus::MediaExportError, this, &ExportCoordinator::OnMediaExportError);
}

void ExportCoordinator::SetSourceQueries(SourceQuery source_query, RawImageQuery raw_image_query) {
    source_query_ = std::move(source_query);
    raw_image_query_ = std::move(raw_image_query);
}

void ExportCoordinator::HideProgress() {
    if (export_progress_dialog_) {
        export_progress_dialog_->reset();
        export_progress_dialog_->hide();
    }
}

void ExportCoordinator::ShowProgress(const QString& title, int maximum, const QString& label) {
    // 首次出现的导出类型决定进度框标题/取消按钮/量程; 复用已有框时只改量程 ——
    // 与拆分前两处 Started 的 if/else 语义一致 (两分支之后三行本就相同)。
    if (!export_progress_dialog_) {
        export_progress_dialog_ = new QProgressDialog(title, tr("终止"), 0, maximum, dialog_parent_);
        export_progress_dialog_->setWindowModality(Qt::ApplicationModal);
        export_progress_dialog_->setAutoClose(false);
        export_progress_dialog_->setAutoReset(false);
        connect(export_progress_dialog_, &QProgressDialog::canceled, this, &ExportCoordinator::OnProgressCanceled);
    } else {
        export_progress_dialog_->setMaximum(maximum);
    }
    export_progress_dialog_->setValue(0);
    export_progress_dialog_->setLabelText(label);
    export_progress_dialog_->show();
}

void ExportCoordinator::OnProgressCanceled() {
    if (!player_)
        return;
    emit StatusMessage(tr("正在终止导出..."));
    if (active_export_ == ActiveExport::Media)
        player_->CancelMediaExport();
    else
        player_->CancelVideoFrameExport();
}

// ===========================================================================
// 导出入口
// ===========================================================================

void ExportCoordinator::OnExportVideoFrames() {
    if (!player_) {
        return;
    }
    const QString source = source_query_ ? source_query_() : QString();
    if (source.isEmpty()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("请先打开一个视频文件"));
        return;
    }
    if (export_progress_dialog_ && export_progress_dialog_->isVisible()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("正在导出中，请先终止或等待完成"));
        return;
    }
    active_export_ = ActiveExport::Frames;

    const QString dir = QFileDialog::getExistingDirectory(dialog_parent_, tr("选择导出目录"), "");
    if (dir.isEmpty()) {
        return;
    }

    bool ok = false;
    const QStringList items = {"jpg", "yuv", "rgb"};
    const QString format =
        QInputDialog::getItem(dialog_parent_, tr("导出格式"), tr("选择导出格式:"), items, 0, false, &ok);
    if (!ok || format.isEmpty()) {
        return;
    }

    int quality = 90;
    if (format == "jpg") {
        quality = QInputDialog::getInt(dialog_parent_, tr("JPG质量"), tr("JPG质量(1-100):"), 90, 1, 100, 1, &ok);
        if (!ok) {
            return;
        }
    }

    // 抽帧范围: 全部帧（按间隔）/ 仅关键帧 / 指定帧序号 —— 三种互斥。
    const QStringList ranges = {tr("全部帧（按间隔）"), tr("仅关键帧"), tr("指定帧序号")};
    const QString range =
        QInputDialog::getItem(dialog_parent_, tr("抽帧范围"), tr("选择抽帧范围:"), ranges, 0, false, &ok);
    if (!ok || range.isEmpty()) {
        return;
    }

    int interval = 1;
    bool keyframes_only = false;
    std::vector<int> frame_indices;
    if (range == ranges[0]) {
        interval =
            QInputDialog::getInt(dialog_parent_, tr("抽帧间隔"), tr("每 N 帧导出 1 帧 (N>=1):"), 1, 1, 1000000, 1, &ok);
        if (!ok) {
            return;
        }
    } else if (range == ranges[1]) {
        keyframes_only = true;
    } else {
        const QString text = QInputDialog::getText(
            dialog_parent_, tr("指定帧序号"), tr("要导出的帧序号（从 0 开始，与视频帧页 # 列一致；支持 0,4,9-19）:"),
            QLineEdit::Normal, QString(), &ok);
        if (!ok) {
            return;
        }
        if (!ParseFrameIndices(text, frame_indices)) {
            QMessageBox::warning(dialog_parent_, tr("提示"),
                                 tr("帧序号格式不正确，请用 0,4,9-19 这样的写法（从 0 开始）"));
            return;
        }
    }

    emit StatusMessage(tr("开始导出视频帧..."));
    player_->StartVideoFrameExport(dir, format, quality, interval, keyframes_only, frame_indices);
}

void ExportCoordinator::OnExportVideo() {
    const QString source = source_query_ ? source_query_() : QString();
    if (!player_ || source.isEmpty()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("请先打开一个视频文件"));
        return;
    }
    if (raw_image_query_ && raw_image_query_()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("当前为图像文件，无法导出视频"));
        return;
    }
    if (export_progress_dialog_ && export_progress_dialog_->isVisible()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("正在导出中，请先终止或等待完成"));
        return;
    }
    active_export_ = ActiveExport::Media;
    ui::MediaExportDialog dlg(dialog_parent_, exporter::ExportKind::Video, source, player_->GetDuration());
    if (dlg.exec() != QDialog::Accepted)
        return;
    emit StatusMessage(tr("开始导出视频..."));
    player_->StartMediaExport(dlg.GetOptions());
}

void ExportCoordinator::OnExportAudio() {
    const QString source = source_query_ ? source_query_() : QString();
    if (!player_ || source.isEmpty()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("请先打开一个视频文件"));
        return;
    }
    if (raw_image_query_ && raw_image_query_()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("当前为图像文件，无法导出音频"));
        return;
    }
    if (export_progress_dialog_ && export_progress_dialog_->isVisible()) {
        QMessageBox::information(dialog_parent_, tr("提示"), tr("正在导出中，请先终止或等待完成"));
        return;
    }
    active_export_ = ActiveExport::Media;
    ui::MediaExportDialog dlg(dialog_parent_, exporter::ExportKind::Audio, source, player_->GetDuration());
    if (dlg.exec() != QDialog::Accepted)
        return;
    emit StatusMessage(tr("开始导出音频..."));
    player_->StartMediaExport(dlg.GetOptions());
}

// ===========================================================================
// 视频帧导出
// ===========================================================================

void ExportCoordinator::OnVideoFrameExportStarted(int total_frames) {
    export_total_frames_ = total_frames;
    // 总数未知 (<=0) 时量程取 0, 进度框进入 busy 档。
    ShowProgress(tr("正在导出视频帧..."), total_frames > 0 ? total_frames : 0, tr("正在导出视频帧..."));
}

void ExportCoordinator::OnVideoFrameExportProgress(int exported_frames) {
    if (export_progress_dialog_) {
        if (export_total_frames_ > 0) {
            export_progress_dialog_->setMaximum(export_total_frames_);
            export_progress_dialog_->setValue(std::min(exported_frames, export_total_frames_));
        } else {
            export_progress_dialog_->setMaximum(0);
            export_progress_dialog_->setValue(0);
        }
        export_progress_dialog_->setLabelText(tr("已导出 %1 帧").arg(exported_frames));
    }
    emit StatusMessage(tr("已导出 %1 帧").arg(exported_frames));
}

void ExportCoordinator::OnVideoFrameExportFinished(const QString& output_dir) {
    HideProgress();
    emit StatusMessage(tr("导出完成: %1").arg(output_dir));
}

void ExportCoordinator::OnVideoFrameExportCanceled(int exported_frames, const QString& output_dir) {
    HideProgress();
    const QString msg = tr("已取消导出：已导出 %1 帧\n输出目录：%2").arg(exported_frames).arg(output_dir);
    emit StatusMessage(msg);
    QMessageBox::information(dialog_parent_, tr("导出已取消"), msg);
}

void ExportCoordinator::OnVideoFrameExportError(const QString& message) {
    HideProgress();
    emit StatusMessage(tr("导出失败: %1").arg(message));
    QMessageBox::warning(dialog_parent_, tr("导出失败"), message);
}

// ===========================================================================
// 音视频导出
// ===========================================================================

void ExportCoordinator::OnMediaExportStarted(qint64 duration_ms) {
    Q_UNUSED(duration_ms);
    ShowProgress(tr("正在导出..."), 100, tr("正在导出音视频..."));
}

void ExportCoordinator::OnMediaExportProgress(int percent) {
    // 音视频导出不刷状态栏 (帧号语义不适用), 只动进度框。
    if (export_progress_dialog_) {
        export_progress_dialog_->setMaximum(100);
        export_progress_dialog_->setValue(percent);
        export_progress_dialog_->setLabelText(tr("正在导出音视频... %1%").arg(percent));
    }
}

void ExportCoordinator::OnMediaExportFinished(const QString& output_path) {
    HideProgress();
    const QString msg = tr("导出完成: %1").arg(output_path);
    emit StatusMessage(msg);
    QMessageBox::information(dialog_parent_, tr("导出完成"), msg);
}

void ExportCoordinator::OnMediaExportCanceled(const QString& output_path) {
    HideProgress();
    const QString msg = tr("已取消导出：%1").arg(output_path);
    emit StatusMessage(msg);
    QMessageBox::information(dialog_parent_, tr("导出已取消"), msg);
}

void ExportCoordinator::OnMediaExportError(const QString& message) {
    HideProgress();
    emit StatusMessage(tr("导出失败: %1").arg(message));
    QMessageBox::warning(dialog_parent_, tr("导出失败"), message);
}

} // namespace ui
} // namespace videoeye