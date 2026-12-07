// 「拖放媒体文件打开」判定口径 (ui/main_window/drop_open.h) 的守护测试。
//
// 回归点: 拖放的三个判定全在 UI 事件回调里，错了不会崩 ——
//   * 把非本地 URL 当文件打开 → 会去请求一个拖进来的网页链接；
//   * 把目录当文件 → 打开链路拿到目录路径，报一个看不懂的失败；
//   * 多文件时随机挑一个 → 用户拖了三张素材，播放的却是旁边的说明文本；
//   * 扩展名判定另抄一份清单 → 和「打开媒体文件」对话框的过滤器漂移，
//     对话框里能选中的格式拖进去却被拒。
// 这里只用 QMimeData / QUrl 造数据，不建 QWidget，所以只链 Qt6::Core。

#include <QDir>
#include <QFile>
#include <QMimeData>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <gtest/gtest.h>

#include "ui/main_window/drop_open.h"

namespace {

using namespace videoeye::ui;

// 拖放判定要求路径真实存在（目录必须被挡掉），所以造几个占位文件。
QString MakeFile(const QTemporaryDir& dir, const QString& name) {
    const QString path = dir.filePath(name);
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write("x");
        file.close();
    }
    return path;
}

// QMimeData 不可拷贝（QObject 派生），所以就地填充而不是返回。
void FillUrls(QMimeData& mime, const QList<QUrl>& urls) {
    mime.setUrls(urls);
}

} // namespace

TEST(DropOpen, LocalFilePathsKeepOnlyExistingLocalFilesInOrder) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString first = MakeFile(dir, QStringLiteral("a.mp4"));
    const QString second = MakeFile(dir, QStringLiteral("b.flac"));
    ASSERT_TRUE(QDir(dir.path()).mkdir(QStringLiteral("sub")));

    QMimeData mime;
    FillUrls(mime, {
                       QUrl::fromLocalFile(first),
                       QUrl(QStringLiteral("https://example.com/clip.mp4")),     // 非本地 URL 必须挡掉
                       QUrl::fromLocalFile(dir.filePath(QStringLiteral("sub"))), // 目录必须挡掉
                       QUrl::fromLocalFile(second),
                       QUrl::fromLocalFile(first), // 重复项只留一次
                   });

    const QStringList paths = LocalFilePathsFromDrop(mime);
    ASSERT_EQ(2, paths.size()) << paths.join(QStringLiteral(", ")).toStdString();
    EXPECT_EQ(first, paths.at(0));
    EXPECT_EQ(second, paths.at(1));
}

TEST(DropOpen, EmptyOrUrlOnlyMimeYieldsNothing) {
    EXPECT_TRUE(LocalFilePathsFromDrop(QMimeData()).isEmpty());
    QMimeData remote;
    FillUrls(remote, {QUrl(QStringLiteral("rtmp://example.com/live"))});
    EXPECT_TRUE(LocalFilePathsFromDrop(remote).isEmpty());
}

// 扩展名判定必须覆盖四张表（容器 / 纯音频 / 纯字幕 / 清单）与 UI 侧独有的原始像素、
// 裸 PCM 后缀。这条用例同时守着"派生而不是手写"：任一表漏掉都会在这里红。
TEST(DropOpen, SupportedSuffixesCoverDetectorTables) {
    const auto expect_supported = [](const QString& name) {
        EXPECT_TRUE(IsSupportedMediaSuffix(name)) << name.toStdString();
    };
    expect_supported(QStringLiteral("clip.mp4"));
    expect_supported(QStringLiteral("clip.mkv"));
    expect_supported(QStringLiteral("clip.MOV"));     // 大小写不敏感
    expect_supported(QStringLiteral("music.flac"));   // 纯音频表
    expect_supported(QStringLiteral("subtitle.srt")); // 纯字幕表
    expect_supported(QStringLiteral("live.m3u8"));    // 清单表
    expect_supported(QStringLiteral("frame.yuv"));    // 原始像素（UI 侧独有）
    expect_supported(QStringLiteral("audio.pcm"));

    EXPECT_FALSE(IsSupportedMediaSuffix(QStringLiteral("notes.txt")));
    EXPECT_FALSE(IsSupportedMediaSuffix(QStringLiteral("archive.zip")));
    EXPECT_FALSE(IsSupportedMediaSuffix(QStringLiteral("no_extension")));
}

TEST(DropOpen, PlanPrefersFirstSupportedFile) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString notes = MakeFile(dir, QStringLiteral("notes.txt"));
    const QString clip = MakeFile(dir, QStringLiteral("clip.mp4"));

    QMimeData mime;
    FillUrls(mime, {QUrl::fromLocalFile(notes), QUrl::fromLocalFile(clip)});

    const DropOpenPlan plan = PlanDropOpen(mime);
    EXPECT_EQ(clip, plan.source);
    EXPECT_EQ(2, plan.dropped_file_count);
}

// 只拖了一个文件时，即使后缀不认识也交给 FFmpeg 探测 —— 与对话框里
// 「所有文件 (*)」等价；直接否决会让导出的怪后缀素材永远拖不进来。
TEST(DropOpen, PlanPassesSingleUnknownFileThrough) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString clip = MakeFile(dir, QStringLiteral("clip.bin"));

    QMimeData mime;
    FillUrls(mime, {QUrl::fromLocalFile(clip)});

    const DropOpenPlan plan = PlanDropOpen(mime);
    EXPECT_EQ(clip, plan.source);
    EXPECT_EQ(1, plan.dropped_file_count);
}

// 多个文件且都不认识：不猜。猜错等于"拖进去播了个莫名其妙的东西"。
TEST(DropOpen, PlanRejectsMultipleUnknownFiles) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString first = MakeFile(dir, QStringLiteral("a.txt"));
    const QString second = MakeFile(dir, QStringLiteral("b.log"));

    QMimeData mime;
    FillUrls(mime, {QUrl::fromLocalFile(first), QUrl::fromLocalFile(second)});

    const DropOpenPlan plan = PlanDropOpen(mime);
    EXPECT_TRUE(plan.source.isEmpty());
    EXPECT_EQ(2, plan.dropped_file_count);
}

TEST(DropOpen, PlanIgnoresNonFileDrops) {
    const DropOpenPlan plan = PlanDropOpen(QMimeData()); // 纯文本拖放
    EXPECT_TRUE(plan.source.isEmpty());
    EXPECT_EQ(0, plan.dropped_file_count);
}
