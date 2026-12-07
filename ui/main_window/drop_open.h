#pragma once

// 「把媒体文件拖进窗口就播放」的判定口径（纯函数 + 纯结构，不依赖 QWidget）。
//
// 为什么抽出来：dragEnter / dropEvent 是 UI 回调，出错不会崩，只会表现为
// "拖进去没反应"或"拖进去打开了不该打开的东西" —— 这类回归只能在 QWidget
// 事件流里才看得到，用纯函数把三条判定钉住才好测：
//   1. 拖放数据里哪些算"本地文件"（非本地 URL、目录、重复项必须挡掉）；
//   2. 扩展名是否落在「打开媒体文件」对话框能选中的范围内；
//   3. 拖进来多个文件时打开哪一个（一次只打开一个）。
//
// 扩展名一律从 FormatDetector 派生，与 media_file_filter.h 同一份事实源；
// 这里额外补上原始像素 / 裸 PCM 后缀 —— 播放器按宽高直读，只有 UI 侧知道它们。

#include <QFileInfo>
#include <QMimeData>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <string>
#include <vector>

#include "core/analysis/orchestration/FormatDetector.h"

namespace videoeye {
namespace ui {

/// 拖放数据里的本地文件路径（保持拖放顺序，去重）。
///
/// 过滤口径：
///   * 只认本地文件 —— 拖网页链接进来的处理入口是「文件 > 打开URL」，
///     拖放只承诺"文件"，把 http/rtmp 混进来会让判定随浏览器实现漂移；
///   * 目录丢掉 —— 目录是「打开图片序列」的输入，不是单个媒体文件；
///   * 同一文件被重复拖入（有的文件管理器会带 URI + 路径两条）只留一次。
inline QStringList LocalFilePathsFromDrop(const QMimeData& mime) {
    QStringList paths;
    if (!mime.hasUrls()) {
        return paths;
    }
    const QList<QUrl> urls = mime.urls();
    for (const QUrl& url : urls) {
        if (!url.isLocalFile()) {
            continue;
        }
        const QString path = url.toLocalFile();
        if (path.isEmpty() || paths.contains(path)) {
            continue;
        }
        if (!QFileInfo(path).isFile()) {
            continue;
        }
        paths << path;
    }
    return paths;
}

/// 扩展名是否属于能打开的类型（大小写不敏感）。
///
/// 与「打开媒体文件」对话框的「媒体文件」段同源：容器 / 纯音频 / 纯字幕 /
/// 流媒体清单四张表 + UI 侧独有的原始像素序列后缀。
inline bool IsSupportedMediaSuffix(const QString& path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix.isEmpty()) {
        return false;
    }
    // 静态只构建一次：拖放是高频交互（拖入过程中 dragMove 会反复问），
    // 每次重建四张表的字符串列表没必要。
    static const QSet<QString> kSupported = [] {
        QSet<QString> set;
        const auto add = [&set](const std::vector<std::string>& extensions) {
            for (const std::string& ext : extensions) {
                set.insert(QString::fromStdString(ext));
            }
        };
        add(FormatDetector::MediaExtensions());
        add(FormatDetector::AudioExtensions());
        add(FormatDetector::SubtitleExtensions());
        add(FormatDetector::ManifestExtensions());
        // 原始像素序列（按宽高直读）与裸 PCM：不在容器扩展名表里，只在 UI 侧登记。
        for (const char* ext :
             {"pcm", "yuv", "nv12", "nv21", "yv12", "p010", "yuv420p10", "yuy2", "uyvy", "gray", "rgb", "bgr", "raw"}) {
            set.insert(QString::fromLatin1(ext));
        }
        return set;
    }();
    return kSupported.contains(suffix);
}

/// 一次拖放要打开的结论。
struct DropOpenPlan {
    QString source;             // 要打开的本地文件；空 = 这次拖放不处理
    int dropped_file_count = 0; // 拖放里有效的本地文件数（提示"只打开了一个"用）
};

/// 从拖放数据里挑出要打开的文件。
///
/// 口径：
///   * 优先第一个受支持的扩展名 —— 用户同时拖了说明文本和素材时，打开素材；
///   * 全都不受支持但只拖了一个文件时，仍然交给它 —— 与对话框里的
///     「所有文件 (*)」等价，能不能解由 FFmpeg 探测说了算，而不是被扩展名表
///     一口否决（有些素材导出来就是奇怪后缀）；
///   * 多个文件且都不受支持：不猜，返回空让调用方忽略这次拖放。
inline DropOpenPlan PlanDropOpen(const QMimeData& mime) {
    DropOpenPlan plan;
    const QStringList paths = LocalFilePathsFromDrop(mime);
    plan.dropped_file_count = paths.size();
    for (const QString& path : paths) {
        if (IsSupportedMediaSuffix(path)) {
            plan.source = path;
            return plan;
        }
    }
    if (paths.size() == 1) {
        plan.source = paths.first();
    }
    return plan;
}

} // namespace ui
} // namespace videoeye
