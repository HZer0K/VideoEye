// 扫描期间动态增流的流摘要同步（SyncStreamDigests）单元测试
//
// 为什么单独一份：
//   MPEG-PS / TS 这类容器允许 demuxer 在逐包扫描**中途** avformat_new_stream ——
//   读到新的 program 或 stream id 就建一条 AVStream。流摘要却只在打开阶段建过一次，
//   于是 pkt->stream_index 会超出 result.streams 的长度。
//
//   这不是理论风险：dothack2.mpg（多 program 的 MPEG-PS，3 条流起步、扫描中长到 8 条）
//   在 ASan 下稳定报 heap-buffer-overflow（PacketScanLoop::AccountPacket 读
//   result_.streams[3..7]），Windows 上表现为概率性崩溃、落点漂移 —— 因为越界读到的
//   是相邻对象的内存，踩到谁崩谁。
//
//   修复后这里钉三件事：补齐条目、不动主轨结论、空上下文不炸。

#include <gtest/gtest.h>

extern "C" {
#include <libavformat/avformat.h>
}

#include "core/analysis/orchestration/detail/AnalysisInputSession.h"
#include "core/domain/model/AnalysisResult.h"

namespace {

using namespace videoeye;

class FormatGuard {
public:
    FormatGuard() : context_(avformat_alloc_context()) {
    }
    ~FormatGuard() {
        if (context_ != nullptr)
            avformat_free_context(context_);
    }
    FormatGuard(const FormatGuard&) = delete;
    FormatGuard& operator=(const FormatGuard&) = delete;

    AVFormatContext* get() const {
        return context_;
    }

private:
    AVFormatContext* context_;
};

AVStream* AddStream(AVFormatContext* fmt, AVMediaType type) {
    AVStream* stream = avformat_new_stream(fmt, nullptr);
    if (stream != nullptr && stream->codecpar != nullptr)
        stream->codecpar->codec_type = type;
    return stream;
}

// 模拟"打开阶段已经建好 N 条流摘要"的状态。
model::AnalysisResult ResultWithDigests(int count) {
    model::AnalysisResult result;
    result.duration_seconds = 12.0;
    result.primary_video_stream_index = 0;
    result.primary_audio_stream_index = count > 1 ? 1 : -1;
    for (int i = 0; i < count; ++i) {
        model::StreamDigest digest;
        digest.index = i;
        result.streams.push_back(std::move(digest));
    }
    return result;
}

TEST(StreamDigestSyncTest, AppendsStreamsDiscoveredDuringScan) {
    FormatGuard format;
    ASSERT_NE(format.get(), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_VIDEO), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_AUDIO), nullptr);

    model::AnalysisResult result = ResultWithDigests(2);
    // 扫描中 demuxer 又发现三条（多 program 的 MPEG-PS 就是这样）
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_VIDEO), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_AUDIO), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_DATA), nullptr);

    SyncStreamDigests(format.get(), result);

    ASSERT_EQ(result.streams.size(), 5u);
    // 补齐的条目要能按 stream_index 直接索引 —— 这正是崩溃点的访问方式。
    for (std::size_t i = 0; i < result.streams.size(); ++i) {
        EXPECT_EQ(result.streams[i].index, static_cast<int>(i));
    }
    EXPECT_EQ(result.streams[4].media_type, static_cast<int>(AVMEDIA_TYPE_DATA));
    // 开放阶段的时长结论要沿用，不能因为补建条目变回 0。
    EXPECT_DOUBLE_EQ(result.streams[4].duration_seconds, 12.0);
}

TEST(StreamDigestSyncTest, KeepsPrimaryStreamSelectionUntouched) {
    FormatGuard format;
    ASSERT_NE(format.get(), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_VIDEO), nullptr);
    model::AnalysisResult result = ResultWithDigests(1);
    result.primary_video_stream_index = 0;
    result.primary_audio_stream_index = -1;

    // 新发现的第一个流恰好是音频：主轨是打开阶段的结论，不能被扫描中途改掉。
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_AUDIO), nullptr);
    SyncStreamDigests(format.get(), result);

    ASSERT_EQ(result.streams.size(), 2u);
    EXPECT_EQ(result.primary_video_stream_index, 0);
    EXPECT_EQ(result.primary_audio_stream_index, -1);
}

TEST(StreamDigestSyncTest, NoOpWhenContainerDidNotGrow) {
    FormatGuard format;
    ASSERT_NE(format.get(), nullptr);
    ASSERT_NE(AddStream(format.get(), AVMEDIA_TYPE_VIDEO), nullptr);
    model::AnalysisResult result = ResultWithDigests(1);

    SyncStreamDigests(format.get(), result);
    EXPECT_EQ(result.streams.size(), 1u);
}

// 打开失败时 fmt 可能是 nullptr，扫描循环仍会走到这里。
TEST(StreamDigestSyncTest, NullContextIsSafe) {
    model::AnalysisResult result = ResultWithDigests(1);
    SyncStreamDigests(nullptr, result);
    EXPECT_EQ(result.streams.size(), 1u);
}

} // namespace
