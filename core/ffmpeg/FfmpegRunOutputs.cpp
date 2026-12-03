#include "core/ffmpeg/FfmpegRunOutputs.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

#include "core/ffmpeg/FfmpegCommandParser.h"

namespace videoeye {
namespace ffmpeg {
namespace {

/// 输出目标是"本地文件"吗。pipe:/stdout/网络地址都不是。
bool LooksLikeLocalFileTarget(const QString& target) {
    if (target.isEmpty() || target == QLatin1String("-")) {
        return false;
    }
    if (target.contains(QLatin1String("://"))) {
        return false; // rtmp:// http:// udp:// 之类
    }
    if (target.startsWith(QLatin1String("pipe:"), Qt::CaseInsensitive) ||
        target.startsWith(QLatin1String("concat:"), Qt::CaseInsensitive)) {
        return false;
    }
    return true;
}

/// 序号模板 → 文件名正则（捕获组 1 是帧号）。只看文件名，目录由调用方给。
QRegularExpression BuildSequenceRegex(const QString& file_name_pattern) {
    QString expression = QStringLiteral("^");
    bool has_capture = false;
    for (int i = 0; i < file_name_pattern.size(); ++i) {
        const QChar ch = file_name_pattern.at(i);
        if (ch != QLatin1Char('%')) {
            expression += QRegularExpression::escape(QString(ch));
            continue;
        }
        int j = i + 1;
        while (j < file_name_pattern.size() && file_name_pattern.at(j).isDigit()) {
            ++j;
        }
        if (j >= file_name_pattern.size() || file_name_pattern.at(j) != QLatin1Char('d')) {
            expression += QRegularExpression::escape(QString(ch));
            continue;
        }
        const QString digits = file_name_pattern.mid(i + 1, j - i - 1);
        const int width = digits.isEmpty() ? 1 : digits.toInt();
        expression += QStringLiteral("(\\d{%1,})").arg(width);
        has_capture = true;
        i = j; // 跳到 'd'，循环末尾 ++i 落到它后面
    }
    expression += QStringLiteral("$");
    if (!has_capture) {
        return QRegularExpression();
    }
    QRegularExpression regex(expression);
    return regex.isValid() ? regex : QRegularExpression();
}

/// 一个图片序列在磁盘上的现状（只扫模板所在目录，不递归）。
struct SequenceSnapshot {
    bool has_frame = false;
    int count = 0;
    qint64 latest_mtime_ms = -1;
    QString first_path; // index >= start 的最小帧
    qint64 first_size = -1;
    qint64 first_mtime_ms = -1;
};

SequenceSnapshot ScanSequence(const QString& pattern, int start_index) {
    SequenceSnapshot snapshot;
    const QFileInfo pattern_info(pattern);
    const QDir dir(pattern_info.absolutePath());
    if (!dir.exists()) {
        return snapshot;
    }
    const QRegularExpression regex = BuildSequenceRegex(pattern_info.fileName());
    if (!regex.isValid()) {
        return snapshot;
    }

    int first_index = -1;
    const QFileInfoList entries = dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::System);
    for (const QFileInfo& entry : entries) {
        const QRegularExpressionMatch match = regex.match(entry.fileName());
        if (!match.hasMatch()) {
            continue;
        }
        bool ok = false;
        const int index = match.captured(1).toInt(&ok);
        if (!ok) {
            continue;
        }
        ++snapshot.count;
        const qint64 mtime = entry.lastModified().toMSecsSinceEpoch();
        if (mtime > snapshot.latest_mtime_ms) {
            snapshot.latest_mtime_ms = mtime;
        }
        if (index >= start_index && (first_index < 0 || index < first_index)) {
            first_index = index;
            snapshot.first_path = entry.absoluteFilePath();
            snapshot.first_size = entry.size();
            snapshot.first_mtime_ms = mtime;
        }
    }
    snapshot.has_frame = (first_index >= 0);
    return snapshot;
}

const RunOutputBaseline::Item* FindBaselineItem(const RunOutputBaseline& baseline, const QString& target) {
    for (const RunOutputBaseline::Item& item : baseline.items) {
        if (item.target == target) {
            return &item;
        }
    }
    return nullptr;
}

} // namespace

bool HasSequenceFrameOnDisk(const QString& pattern, int start_index) {
    return ScanSequence(pattern, start_index).has_frame;
}

RunOutputBaseline CaptureRunOutputBaseline(const QStringList& arguments) {
    RunOutputBaseline baseline;
    const FfmpegCommandStructure structure = AnalyzeCommandStructure(arguments);
    if (!structure.complete) {
        // 结构不明 → 枚举不出可靠的输出集，收集时按"无法归属"处理。
        baseline.reliable = false;
        return baseline;
    }

    for (const FfmpegArgPlacement& placement : structure.args) {
        if (placement.role != FfmpegArgRole::OutputUrl) {
            continue;
        }
        const QString target = arguments.at(placement.index);
        if (!LooksLikeLocalFileTarget(target)) {
            continue;
        }

        RunOutputBaseline::Item item;
        item.target = target;
        item.sequence = HasSequencePattern(target);
        item.sequence_start = placement.sequence_start;

        if (item.sequence) {
            const SequenceSnapshot snapshot = ScanSequence(target, item.sequence_start);
            item.existed = snapshot.has_frame;
            item.sequence_count = snapshot.count;
            item.sequence_latest_mtime_ms = snapshot.latest_mtime_ms;
            item.sequence_first_path = snapshot.first_path;
            item.size = snapshot.first_size;
            item.mtime_ms = snapshot.first_mtime_ms;
        } else {
            const QFileInfo info(target);
            if (info.exists() && info.isFile()) {
                item.existed = true;
                item.size = info.size();
                item.mtime_ms = info.lastModified().toMSecsSinceEpoch();
            }
        }
        baseline.items.push_back(item);
    }
    return baseline;
}

FfmpegRunOutputs CollectRunOutputs(const QStringList& arguments, const RunOutputBaseline& baseline, bool interrupted) {
    FfmpegRunOutputs outputs;
    const FfmpegCommandStructure structure = AnalyzeCommandStructure(arguments);

    for (const FfmpegArgPlacement& placement : structure.args) {
        if (placement.role != FfmpegArgRole::OutputUrl || placement.index < 0 || placement.index >= arguments.size()) {
            continue;
        }
        const QString target = arguments.at(placement.index);
        if (!LooksLikeLocalFileTarget(target)) {
            continue;
        }

        RunOutputEntry entry;
        entry.declared = target;
        entry.sequence = HasSequencePattern(target);
        const RunOutputBaseline::Item* base = FindBaselineItem(baseline, target);

        if (entry.sequence) {
            outputs.has_sequence = true;
            const SequenceSnapshot snapshot = ScanSequence(target, placement.sequence_start);
            if (!snapshot.has_frame) {
                entry.path = target; // 报模板原文：用户要对照的是自己写的那个模式
                entry.state = RunOutputState::Missing;
            } else {
                entry.path = snapshot.first_path;
                if (base != nullptr && base->existed) {
                    const bool changed = snapshot.count != base->sequence_count ||
                                         snapshot.latest_mtime_ms != base->sequence_latest_mtime_ms ||
                                         snapshot.first_size != base->size || snapshot.first_mtime_ms != base->mtime_ms;
                    entry.state = changed ? RunOutputState::Updated : RunOutputState::Unchanged;
                } else {
                    // 有可靠基线却没有这只文件 → 本次新建；没有基线则不敢认领。
                    entry.state = baseline.reliable ? RunOutputState::New : RunOutputState::Unchanged;
                }
            }
        } else {
            const QFileInfo info(target);
            if (!info.exists() || !info.isFile()) {
                entry.path = target;
                entry.state = RunOutputState::Missing;
            } else {
                entry.path = target;
                if (base == nullptr || !base->existed) {
                    // 基线可信且运行前不存在 → 本次新建；基线不可信则不敢认领旧文件。
                    entry.state =
                        (base == nullptr && !baseline.reliable) ? RunOutputState::Unchanged : RunOutputState::New;
                } else {
                    const bool changed =
                        info.size() != base->size || info.lastModified().toMSecsSinceEpoch() != base->mtime_ms;
                    entry.state = changed ? RunOutputState::Updated : RunOutputState::Unchanged;
                }
            }
        }

        // 用户停止后留下的新建/更新文件多半不完整，单独标出来。
        if (interrupted && (entry.state == RunOutputState::New || entry.state == RunOutputState::Updated)) {
            entry.state = RunOutputState::LeftByCancel;
        }

        switch (entry.state) {
        case RunOutputState::New:
        case RunOutputState::Updated:
            outputs.files.append(entry.path);
            break;
        case RunOutputState::LeftByCancel:
            outputs.files.append(entry.path);
            outputs.left_by_cancel.append(entry.path);
            break;
        case RunOutputState::Unchanged:
            outputs.unchanged.append(entry.path);
            break;
        case RunOutputState::Missing:
            outputs.missing.append(entry.declared);
            break;
        }
        outputs.entries.push_back(entry);
    }
    return outputs;
}

QString RevealDirectory(const FfmpegRunOutputs& outputs) {
    const QStringList candidates[] = {outputs.files, outputs.unchanged, outputs.missing};
    for (const QStringList& list : candidates) {
        for (const QString& path : list) {
            const QDir dir = QFileInfo(path).absoluteDir();
            if (dir.exists()) {
                return dir.absolutePath();
            }
        }
    }
    return QString();
}

} // namespace ffmpeg
} // namespace videoeye
