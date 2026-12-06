#pragma once

#include <QImage>
#include <QObject>
#include <QString>
#include <memory>
#include <string>
#include <vector>

#include "core/domain/model/AnalysisFeature.h"
#include "core/domain/model/FrameData.h" // model::PlayerState / model::StreamInfo
#include "core/domain/model/SeekMode.h"
#include "core/domain/model/StreamStats.h"         // GetCurrentStats() 的返回值
#include "core/domain/model/VisualDefectOptions.h" // Set/GetVisualDefectOptions() 的值类型

// 以下类型只以指针/引用出现在签名里，定义由用到它们的 .cpp 自己 include：
// 公共头不再把 libav*、播放会话、分析会话、导出控制器拖给所有下游。
//
// libav 的 AVInputFormat / AVDictionary 曾经也在这里前置声明：它们只服务于打开链路，
// 而打开链路（含 OpenRawPcm 的 demuxer 查找）已经整体搬进 Impl，公共头连这两个名字
// 都不再出现 —— 只 include 本头的翻译单元连 "libav 存在" 这件事都看不到。

namespace videoeye {

class StreamAnalyzer;

namespace exporter {
struct ExportOptions;
}

namespace player {

class AnalysisBus;
class ContainerBus;
class ExportBus;

// 媒体播放器类 - 使用Qt信号槽机制
class MediaPlayer : public QObject {
    Q_OBJECT

public:
    explicit MediaPlayer(QObject* parent = nullptr);
    ~MediaPlayer();

    // 播放控制
    //
    // Open(): 同步打开。在**调用线程**上完成"建上下文 + 探测 + 解码器"（事务的
    // Prepare + Commit 都在本线程）—— 兼容旧调用与测试；在 UI 线程上它会阻塞界面。
    bool Open(const QString& url);
    // OpenAsync(): 事务式异步打开。UI 线程只做"换媒体复位"，把耗时的打开/探测丢到
    // 后台线程（TaskKind::BlockingIo），完成后排回 UI 线程一次性提交进播放会话。
    // 结果经 OpenFinished(bool) 通知；过期结果（期间又开了新文件）会被丢弃且不发信号。
    void OpenAsync(const QString& url);
    // OpenRawPcm(): 同步打开裸 PCM（兼容旧调用与测试）。
    bool OpenRawPcm(const QString& url, const QString& demuxer_name, int sample_rate, int channels);
    // OpenRawPcmAsync(): 裸 PCM 的异步版本。参数在 UI 线程收集，耗时的
    // avformat 打开/探测与通用媒体一样走后台 Prepare；结果经 OpenFinished(bool) 通知。
    void OpenRawPcmAsync(const QString& url, const QString& demuxer_name, int sample_rate, int channels);
    void Play();
    void Pause();
    void Stop();
    void Seek(int position_ms, model::SeekMode mode = model::SeekMode::NearestKeyframe);
    // 逐帧步进（精确到帧）：direction < 0 → 上一帧；> 0 → 下一帧。
    // 播放中调用会先暂停；没有视频轨 / 没有媒体时不做任何事。
    void StepFrame(int direction);

    // 动图（GIF/APNG）循环：播到结尾回到起点继续，不发 PlaybackFinished。
    // 对静图无效果（单帧循环没有意义），由 PlaybackSession 按真实解复用器判定。
    void SetAnimatedImageLoop(bool enable);
    bool GetAnimatedImageLoop() const;
    // 从起点重播已打开的媒体（不重新探测）。动图重播走这条路：
    // 动图容器时长常为 NOPTS，Seek(0) 会被"不可定位"挡掉。
    bool RestartFromStart();

    // 定位方式 (进度条拖动策略)
    void SetSeekMode(model::SeekMode mode);
    model::SeekMode GetSeekMode() const;
    // 拖动进度条期间调用: 抑制音频输出, 避免关键帧预览时从多个位置传出杂音
    void SetSeekDragging(bool dragging);

    // 状态查询
    model::PlayerState GetState() const;
    model::StreamInfo GetStreamInfo() const;
    int GetDuration() const;
    int GetCurrentPosition() const;

    // 最近一次打开失败的详细原因 (成功打开后清空)。用于"打开异常文件仍进入分析模式"的
    // 场景: MainWindow 据此在状态栏/分析模块展示失败原因, 而不是弹模态框阻断。
    QString GetLastError() const;
    // 播放器 Open 失败后手动触发容器结构分析 (后台线程, 结果经 ContainerStructureReady 发出)。
    // 正常 Open 成功路径内部已自动触发, 无需调用此方法。
    void RequestContainerStructureAnalysis(const QString& url);

    // 导出信号的对外出口（抽帧 5 条 + 音视频 5 条，见 core/player/ExportBus.h）。
    //
    // 这十条信号此前挂在门面身上，门面因此要替它们背十条"同名转发"连接。现在由
    // ExportController 直接在总线上发射，UI（ExportCoordinator）连这根总线：
    // 信号名与参数一个字节没变，门面少一层无意义的转发。
    // 返回引用而非指针: 总线与播放器同生灭，不存在"取不到"的情况。
    ExportBus& export_bus();

    // 容器结构分析信号的对外出口（成功 / 失败二选一，见 core/player/ContainerBus.h）。
    // 与导出同理: 由 ContainerInspectionController 直接在总线上发射，门面不再转发。
    ContainerBus& container_bus();

    // 播放期实时分析信号的对外出口（24 条，见 core/player/AnalysisBus.h）。
    // 这是原先挂在门面上最大的一块（占了一半以上的信号声明与转发连接），现在由
    // RealtimeAnalysisController 直接在总线上发射。
    AnalysisBus& analysis_bus();

    // 音量控制 (0-100)
    void SetVolume(int volume);
    int GetVolume() const;

    // 分析控制
    void EnableAnalysis(bool enable);
    bool IsAnalysisEnabled() const;
    // 播放期分析功能的统一开关。UI 侧只走这一个入口。
    //
    // 以前每个维度一个 SetXxxAnalysisEnabled()，新增一个播放期分析维度要同时改三处：
    // domain 的 AnalysisFeature、MediaPlayer 的 setter、MainWindow 里那个把枚举翻译
    // 成 setter 调用的 switch。现在 MediaPlayer 直接认 model::AnalysisFeature，UI 只做
    // 转发，新增维度只需在枚举里加一项 + 在本函数的实现里加一行。
    //
    // 语义上要留意两点：
    //   * Master 与 StreamStats 都映射到 EnableAnalysis()（总开关）；
    //   * Diagnostics（全文件扫描 + QC）不在播放会话里，这里对它不做任何事 ——
    //     扫描由面板侧的 DiagnosticsPage 单独驱动。
    void SetAnalysisFeature(model::AnalysisFeature feature, bool enable);

    // 画面质量 / 视觉缺陷（黑场 / 冻结 / 马赛克 / 模糊 / 闪烁 / 曝光 / 色偏 / 梳齿 / 黑边）。
    // 开关会顺带启停分析用的工作线程；换采样档位用 SetVisualDefectOptions()。
    // 开关请经 SetAnalysisFeature(AnalysisFeature::VisualDefect, ...) 调用。
    bool IsVisualDefectAnalysisEnabled() const;
    void SetVisualDefectOptions(const model::VisualDefectOptions& options);
    // 线程安全地取视觉缺陷采样选项副本: 解码线程逐帧读取, UI 线程写入,
    // 普通值类型直接跨线程访问存在数据竞争, 故加锁后返回副本。
    model::VisualDefectOptions GetVisualDefectOptions() const;
    // 播完 / 停止时把还开着的缺陷段闭合（否则最后一段要等下一次播放才显示）
    void FlushVisualDefectSegments(double end_timestamp_seconds);

    // 硬件解码
    void SetHardwareDecodingEnabled(bool enable);
    bool IsHardwareDecoding() const;
    std::string GetHwDeviceName() const;

    // 视频帧导出
    //
    // 若上一次抽帧的线程还没退出来，本次请求**排队**而不是立即启动：两次任务写的是
    // 同一个输出目录、同一帧的产物文件名又相同（帧序号 + pts/毫秒时间戳后缀），
    // 并行跑会互相覆盖产物。排队请求会在旧线程真正结束的 finished 回调里自动续跑
    // （用户不必再点一次）。
    // 抽帧范围: 默认每 frame_interval 帧导 1 帧; keyframes_only 改为「仅关键帧」,
    // frame_indices 非空则只导这些帧序号（从 0 开始，与视频帧页 # 列一致）。
    // 排队语义见 core/player/ExportController.h。
    void StartVideoFrameExport(const QString& output_dir, const QString& format, int jpg_quality = 90,
                               int frame_interval = 1, bool keyframes_only = false,
                               const std::vector<int>& frame_indices = {});
    // 只置取消标志并请求线程退出，**不等待**：调用方在 UI 线程，绝不能被卡住。
    void CancelVideoFrameExport();

    // 音视频导出 (remux / transcode)。排队语义同 StartVideoFrameExport。
    void StartMediaExport(const exporter::ExportOptions& opt);
    // 同 CancelVideoFrameExport: 请求停止但不等待。
    void CancelMediaExport();

    // 取消**全部**导出（抽帧 + 音视频），并作废各自的排队请求与代际号。
    //
    // 谁该调它: 任何"媒体上下文要换了"的时刻 —— 打开新文件（OpenInternal 会自己调）、
    // 关闭/析构。以前这件事散在 UI 里做（MainWindow::OpenMedia 只调了抽帧那一半），
    // 于是"媒体导出进行中打开新文件"会留下一个仍在跑、且终态信号还能串回界面的旧任务。
    // 生命周期保证必须住在播放器里，UI 只负责重置自己的进度框。
    // 代际号一并推进: 旧任务迟到的进度/完成/错误信号会被代际校验丢弃，
    // 不会覆盖新媒体的界面状态。
    void CancelAllExports();

    // 渲染抑制: 播放区被隐藏时跳过画面输出 (sws_scale + FrameReady),
    // 解码线程、实时分析与音频照常运行; 重新展开播放区即恢复画面。
    void SetRenderingSuppressed(bool suppressed);
    bool IsRenderingSuppressed() const;

    // 获取分析器
    //
    // 不再对外暴露可变的 StreamAnalyzer&: 它的内部状态由解码线程更新,
    // 外部拿可变引用等于开了一条绕锁的读写通道(历史曲线接口尤其明显)。
    // 需要统计就用 GetCurrentStats()/下面这些快照。
    const videoeye::StreamAnalyzer& stream_analyzer() const;
    model::StreamStats GetCurrentStats() const;

signals:
    void StateChanged(model::PlayerState state);
    void FrameReady(const QImage& frame);
    void PositionChanged(int position_ms, int duration_ms);
    void Error(const QString& message);
    // 打开阶段失败 (avformat_open_input / find_stream_info / 无可播放流 / 解码器初始化失败)。
    // 与 Error 的区别: 不弹模态框, 只在状态栏提示, 文件仍会加载到分析模块。
    void OpenFailed(const QString& message);
    // OpenAsync() 完成时发出: ok=true 表示已提交进播放会话, false 表示打开失败
    // （失败原因见 GetLastError()）。过期结果（期间又开了新文件）不会发这条信号。
    void OpenFinished(bool ok);
    // 媒体信息文本: 打开链路在后台探测时顺带格式化（不再二次探测），提交成功后发出。
    // 空文本不发；顺序上先于 OpenFinished（收尾逻辑能拿到文本再决定回退）。
    void MediaInfoTextReady(const QString& text);
    void PlaybackFinished();
    void MediaModeChanged(bool has_video);

    // 实时分析的 24 条信号不在门面上了 —— 走 analysis_bus()
    // （见 core/player/AnalysisBus.h），UI 连总线而不是连门面。
    // 容器结构分析的两条信号同理走 container_bus()；导出的十条走 export_bus()。
    // 门面现在只背"播放 + 打开"这两件真正属于它的契约。

private:
    // 实现体：播放信息 + 播放会话 + 分析会话 + 实时分析 + 任务调度 + 三类控制器，
    // 以及打开链路的全部细节（换媒体复位、Prepare/Commit、取消、分析开关分派）。
    //
    // 为什么指针化：这些成员的类型会把 libav*、分析器与导出编排全部拉进
    // MediaPlayer.h 的 include 闭包 —— 任何 include 本头的 UI 文件都被迫重编一遍
    // FFmpeg 与整个分析层。Impl 的完整定义只在 MediaPlayer.cpp 里，公共头只剩一个
    // 不完整类型；因此本类的 private 区只有这一行成员，没有任何私有成员函数 ——
    // 改实现（含新增分析维度、调整打开事务）都只动 .cpp，不再牵动下游重编。
    //
    // 析构必须留在 .cpp（unique_ptr 的惯例）。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
} // namespace videoeye
