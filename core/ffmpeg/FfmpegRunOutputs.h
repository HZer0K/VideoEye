#pragma once

// 运行结束后「这次到底产出了哪些文件」。
//
// 看起来只是读一遍参数，真正的难点有两个：
//   1. **序号模板**：抽帧的 `out_%03d.png` 指向的是一族文件，不是一条路径 ——
//      既不能直接 QFileInfo::exists，也不能拿它去打开。起始序号还可能被
//      `-start_number 42` 改过，所以必须按目标所在选项组去认，不能固定找第 1 张。
//   2. **归属**：命令里写了输出名不等于"这次生成的"。`-n` 拒绝覆盖、失败早退、
//      写入前就退出，都会让一个**旧文件**继续躺在那里。只按"路径是否存在"收集，
//      会把旧文件当成本次产物交给转换图谱和"打开产出"。
//
// 因此运行前后各拍一次磁盘状态（CaptureRunOutputBaseline → CollectRunOutputs），
// 把每个声明输出分成：新建 / 更新 / 未变化 / 缺失 / 停止后留下的半成品。
//
// 判断口径：
//   * 只认本地文件目标：URL（含 `://`）、`pipe:`、`-`（stdout）一律不算；
//   * 存在性用 QFileInfo 实测，不猜；
//   * 序列按 -start_number 扫描目录，取实际存在的最小帧；一帧都没有则落到 missing。

#include <QString>
#include <QStringList>

#include <vector>

namespace videoeye {
namespace ffmpeg {

/// 一个声明输出在这次运行里的归属。
enum class RunOutputState {
    New,          // 运行前不存在，运行后存在
    Updated,      // 运行前存在，运行后大小或修改时间变了
    Unchanged,    // 运行前存在，运行后没变（多为 -n 拒绝覆盖 / 没写入）
    Missing,      // 命令声明了，但磁盘上没有
    LeftByCancel, // 运行被用户停止，文件存在但可能不完整
};

struct RunOutputEntry {
    QString path;     // 实际路径（序列取实际存在的第一帧；缺失时保留模板原文）
    QString declared; // 命令里写的目标（序列为模板原文）
    RunOutputState state = RunOutputState::Missing;
    bool sequence = false;
};

/// 运行前的磁盘快照。按"声明目标"记录；序列记录目录里匹配的帧统计。
struct RunOutputBaseline {
    /// 快照是否可信。命令结构不明时无法枚举输出，只能记 false：
    /// 此时收集阶段不会把"本来就存在"的文件当成本次新建的产物。
    bool reliable = true;
    struct Item {
        QString target;
        bool sequence = false;
        int sequence_start = 1;
        bool existed = false;
        qint64 size = -1;
        qint64 mtime_ms = -1;
        int sequence_count = 0;
        qint64 sequence_latest_mtime_ms = -1;
        QString sequence_first_path; // 运行前实际存在的最小帧（没有则为空）
    };
    std::vector<Item> items;
};

struct FfmpegRunOutputs {
    std::vector<RunOutputEntry> entries; // 与命令里的输出顺序一致
    QStringList files;                   // 本次真正产出（新建/更新/停止残留）的、可打开的文件
    QStringList unchanged;               // 已存在且没变 —— 不是本次产物
    QStringList missing;                 // 声明了但磁盘上没有
    QStringList left_by_cancel;          // 停止后留下的文件
    bool has_sequence = false;           // 有输出是图片序列：打开时只能给第一帧
};

/// 运行前拍快照。结构不明时返回空（宁可不判断，也不猜路径）。
RunOutputBaseline CaptureRunOutputBaseline(const QStringList& arguments);

/// 按命令参数 + 运行前快照收集本次产出。顺序与命令里的输出顺序一致。
/// baseline 为空表示"没有运行前状态"，此时存在的文件一律按 New 处理。
/// interrupted=true 表示运行被用户停止 —— 新建/更新的文件会被标成 LeftByCancel。
FfmpegRunOutputs CollectRunOutputs(const QStringList& arguments, const RunOutputBaseline& baseline = {},
                                   bool interrupted = false);

/// 磁盘上是否存在符合该序号模板的帧（从 start_index 起，按目录匹配）。
bool HasSequenceFrameOnDisk(const QString& pattern, int start_index);

/// 「打开输出目录」该去哪个目录：先看真正产出的文件，再退回"声明过但没产出"的父目录。
/// 都没有（或都是 URL）返回空串 —— 调用方据此禁用按钮，而不是打开一个瞎猜的目录。
QString RevealDirectory(const FfmpegRunOutputs& outputs);

} // namespace ffmpeg
} // namespace videoeye
