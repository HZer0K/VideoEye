// 抽帧导出的三种范围：全部帧（按间隔）/ 仅关键帧 / 指定帧序号。
//
// 以前只有"每 N 帧导 1 张"，关键帧与指定帧都没法选。这里用
// tests/support/TestMediaFactory 现场生成的小样本（128x72 / 25fps / 40 帧）验:
//   1. 按间隔抽帧的行为保持不变（文件数 = ceil(总帧数 / N)）;
//   2. 仅关键帧只写关键帧（是全部帧产物的子集，且明显少于全部帧）;
//   3. 指定帧序号只写请求的那几帧（序号 0 基，与视频帧页 # 列一致），
//      产物与全量导出里同一帧逐字节一致;
//   4. 超出总帧数的序号被跳过，但整体仍以 ExportFinished 收尾（不能误报失败）。
//
// 产物统一用 rgb 格式: 免掉 JPG 编码插件的依赖，每帧文件大小 = 宽*高*3，
// 也方便用"文件内容与全量导出同帧相同"来证明选中的确实是那一帧。

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include "core/player/VideoFrameExporter.h"
#include "tests/support/TestMediaFactory.h"

namespace {

using namespace videoeye;

// 保证整个用例期间存在一个 QCoreApplication（信号投递与 Qt 内部单例需要它），
// 退出时只销毁自己建的那个，避免下一个用例再建第二个实例。
struct AppScope {
    QCoreApplication* app = nullptr;
    bool owned = false;

    AppScope() {
        static int argc = 1;
        static char arg0[] = "test_video_frame_export";
        static char* argv[] = {arg0, nullptr};
        app = QCoreApplication::instance();
        if (!app) {
            app = new QCoreApplication(argc, argv);
            owned = true;
        }
    }
    ~AppScope() {
        if (owned)
            delete app;
    }
    AppScope(const AppScope&) = delete;
    AppScope& operator=(const AppScope&) = delete;
};

struct RunResult {
    bool started = false;
    int total = -1;
    bool finished = false;
    bool canceled = false;
    bool error = false;
    QString error_msg;
    int last_progress = -1;
};

// VideoFrameExporter 与测试在同一线程，Export() 同步执行，信号直连即可。
RunResult RunFrameExport(const QString& url, const QString& out_dir, int interval,
                         const player::VideoFrameExporter::Selection& selection = {}) {
    RunResult run;
    player::VideoFrameExporter exporter;
    QObject::connect(&exporter, &player::VideoFrameExporter::ExportStarted, [&run](int total) {
        run.started = true;
        run.total = total;
    });
    QObject::connect(&exporter, &player::VideoFrameExporter::ExportProgress,
                     [&run](int exported) { run.last_progress = exported; });
    QObject::connect(&exporter, &player::VideoFrameExporter::ExportFinished,
                     [&run](const QString&) { run.finished = true; });
    QObject::connect(&exporter, &player::VideoFrameExporter::ExportCanceled,
                     [&run](int, const QString&) { run.canceled = true; });
    QObject::connect(&exporter, &player::VideoFrameExporter::ExportError, [&run](const QString& msg) {
        run.error = true;
        run.error_msg = msg;
    });
    exporter.Export(url, out_dir, QStringLiteral("rgb"), 90, interval, selection);
    EXPECT_FALSE(exporter.IsExporting()) << "Export() 返回后必须不再是导出中状态";
    return run;
}

QStringList RgbFiles(const QString& dir) {
    return QDir(dir).entryList({QStringLiteral("*.rgb")}, QDir::Files, QDir::Name);
}

QByteArray ReadAll(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

// 一次用例一份临时目录: 既方便数文件，也不会互相踩产物。
struct WorkDir {
    QTemporaryDir dir;
    bool valid() const {
        return dir.isValid();
    }
    QString path() const {
        return dir.path();
    }
    QString sub(const QString& name) const {
        const QString p = QDir(path()).filePath(name);
        QDir().mkpath(p);
        return p;
    }
};

// 共享一份极小样本: 编码一次，四个用例复用（每个用例只读它）。
class FrameExportTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        static AppScope app;
        static WorkDir media_dir;
        static videoeye_test::TestMedia media;
        if (!media.ok) {
            media = videoeye_test::CreateTestMedia(media_dir.path().toStdString(), "frame_export_src");
        }
        ASSERT_TRUE(media.ok) << media.error;
        media_path_ = QString::fromStdString(media.path);
        frame_count_ = media.frame_count;
    }

    static QString media_path_;
    static int frame_count_;
};

QString FrameExportTest::media_path_;
int FrameExportTest::frame_count_ = 0;

TEST_F(FrameExportTest, IntervalExportKeepsExistingBehaviour) {
    ASSERT_FALSE(media_path_.isEmpty()) << "合成样本生成失败";
    ASSERT_EQ(40, frame_count_) << "样本帧数变了, 下面按 40 帧算的期望值要同步改";

    WorkDir work;
    ASSERT_TRUE(work.valid());
    const QString out = work.sub("interval");
    const RunResult run = RunFrameExport(media_path_, out, 4);

    EXPECT_TRUE(run.finished) << run.error_msg.toStdString();
    EXPECT_FALSE(run.error);
    EXPECT_EQ(10, run.total); // 40 / 4
    EXPECT_EQ(10, RgbFiles(out).size());
    // 帧序号从 1 开始、按间隔取第 1/5/9… 帧
    const QStringList files = RgbFiles(out);
    ASSERT_TRUE(files.first().startsWith(QStringLiteral("frame_00000001")));
    EXPECT_TRUE(files[1].startsWith(QStringLiteral("frame_00000005")));
}

TEST_F(FrameExportTest, KeyframesOnlyExportsSubsetOfAllFrames) {
    ASSERT_FALSE(media_path_.isEmpty()) << "合成样本生成失败";

    WorkDir work;
    ASSERT_TRUE(work.valid());
    const QString all_dir = work.sub("all");
    const QString key_dir = work.sub("key");
    const RunResult all = RunFrameExport(media_path_, all_dir, 1);
    ASSERT_TRUE(all.finished) << all.error_msg.toStdString();

    player::VideoFrameExporter::Selection selection;
    selection.keyframes_only = true;
    const RunResult key = RunFrameExport(media_path_, key_dir, 1, selection);

    EXPECT_TRUE(key.finished) << key.error_msg.toStdString();
    EXPECT_FALSE(key.error);
    // 关键帧总数只有解码完才知道: 量程给 0, 进度框走 busy 档
    EXPECT_EQ(0, key.total);

    const QStringList all_files = RgbFiles(all_dir);
    const QStringList key_files = RgbFiles(key_dir);
    // 编码器可能在尾部丢 1 帧（实测 libopenh264 40 -> 39），这里留 1 帧容差
    EXPECT_GE(static_cast<int>(all_files.size()), frame_count_ - 1);
    EXPECT_LE(static_cast<int>(all_files.size()), frame_count_);
    ASSERT_FALSE(key_files.isEmpty());
    // 样本 gop_size = fps = 25, 40 帧里至少首帧与第 26 帧是关键帧;
    // 这里只断言"确实做了筛选"（少于一帧不筛的全量）与"首帧在其中"。
    EXPECT_LT(key_files.size(), all_files.size()) << "仅关键帧却导出了全部帧";
    EXPECT_TRUE(key_files.first().startsWith(QStringLiteral("frame_00000001")));
    // 关键帧产物必须与全量导出里的同一帧逐字节一致
    EXPECT_EQ(ReadAll(QDir(all_dir).filePath(key_files.first())), ReadAll(QDir(key_dir).filePath(key_files.first())));
}

TEST_F(FrameExportTest, SelectedFramesExportExactlyRequestedIndices) {
    ASSERT_FALSE(media_path_.isEmpty()) << "合成样本生成失败";

    WorkDir work;
    ASSERT_TRUE(work.valid());
    const QString all_dir = work.sub("all");
    const QString pick_dir = work.sub("pick");
    const RunResult all = RunFrameExport(media_path_, all_dir, 1);
    ASSERT_TRUE(all.finished) << all.error_msg.toStdString();

    player::VideoFrameExporter::Selection selection;
    selection.frame_indices = {2, 5, 10};
    const RunResult pick = RunFrameExport(media_path_, pick_dir, 1, selection);

    EXPECT_TRUE(pick.finished) << pick.error_msg.toStdString();
    EXPECT_FALSE(pick.error);
    EXPECT_EQ(3, pick.total);

    const QStringList pick_files = RgbFiles(pick_dir);
    ASSERT_EQ(3U, pick_files.size());
    // 序号是 0 基（视频帧页 # 列的口径）: 2/5/10 -> 文件名里的 3/6/11
    ASSERT_TRUE(pick_files[0].startsWith(QStringLiteral("frame_00000003")));
    ASSERT_TRUE(pick_files[1].startsWith(QStringLiteral("frame_00000006")));
    ASSERT_TRUE(pick_files[2].startsWith(QStringLiteral("frame_00000011")));
    // 选中的就是全量导出里的那一帧, 不是"第 2/5/10 个导出产物"
    for (const QString& name : pick_files) {
        EXPECT_EQ(ReadAll(QDir(all_dir).filePath(name)), ReadAll(QDir(pick_dir).filePath(name))) << name.toStdString();
    }
}

TEST_F(FrameExportTest, SelectedFramesBeyondEndAreSkippedNotFailed) {
    ASSERT_FALSE(media_path_.isEmpty()) << "合成样本生成失败";

    WorkDir work;
    ASSERT_TRUE(work.valid());
    const QString out = work.sub("beyond");

    player::VideoFrameExporter::Selection selection;
    selection.frame_indices = {5, 5000};
    const RunResult run = RunFrameExport(media_path_, out, 1, selection);

    EXPECT_TRUE(run.finished) << "越界序号只是没导出, 不该把整体判成失败: " << run.error_msg.toStdString();
    EXPECT_FALSE(run.error);
    EXPECT_FALSE(run.canceled);
    const QStringList files = RgbFiles(out);
    ASSERT_EQ(1U, files.size());
    EXPECT_TRUE(files.first().startsWith(QStringLiteral("frame_00000006")));
}

} // namespace
