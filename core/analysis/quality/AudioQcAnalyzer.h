#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/domain/model/AnalysisOptions.h"
#include "core/domain/model/AudioQcResult.h"
#include "core/domain/model/LoudnessPoint.h"

namespace videoeye {

// 二阶 IIR（transposed direct form II，状态用 double 保精度）
// 放在类外是为了让 K 加权系数的构造函数可以访问它
struct BiquadFilter {
    double b0 = 1.0, b1 = 0.0, b2 = 0.0;
    double a1 = 0.0, a2 = 0.0;
    double z1 = 0.0, z2 = 0.0;

    void Reset() {
        z1 = 0.0;
        z2 = 0.0;
    }
    float Process(float x) {
        const double y = b0 * static_cast<double>(x) + z1;
        z1 = b1 * static_cast<double>(x) - a1 * y + z2;
        z2 = b2 * static_cast<double>(x) - a2 * y;
        return static_cast<float>(y);
    }
};

// 音频 QC 分析器
//
// 职责:
//   1) 接收解码后的 float planar PCM（调用方负责 decode + resample/format 转换）
//   2) 第一阶段指标: 峰值 / RMS / 削波 / 静音段 / 声道能量 / DC offset
//   3) 第二阶段指标: BS.1770-4 K 加权响度（M / S / I / LRA）与 4× 过采样真峰值
//   4) 声道相关性（Pearson）与反相检测
//   5) 元数据一致性: 声道布局 / 采样率 / 采样格式 / 位深 / 与视频时长差
//
// 刻意不依赖 FFmpeg / Qt: 只吃 float planar + 采样率 + 声道信息，
// 这样单测可以直接喂合成数据跑验收（见 tests/unit/test_audio_qc_analyzer.cpp）。
//
// 时间轴口径: 400 ms 块 + 75% 重叠（每 100 ms 出一个点），与 libebur128 / FFmpeg ebur128 一致。
class AudioQcAnalyzer {
public:
    void Reset(const AudioQcOptions& options = AudioQcOptions{});
    void SetOptions(const AudioQcOptions& options);
    const AudioQcOptions& options() const {
        return options_;
    }

    // ---- 元数据 ----
    // 必须在首次 OnSamples 之前调用（块长依赖采样率）
    void SetStreamInfo(int sample_rate, int channels, const std::string& sample_format = std::string(),
                       int bits_per_sample = 0);
    void SetChannelInfo(const std::vector<model::AudioChannelInfo>& channels);
    void SetDurations(double stream_seconds, double container_seconds, double video_seconds, bool has_video);

    // ---- 数据输入 ----
    // planar float，每个声道一段连续内存；frames = 每声道样本数。
    // timestamp_seconds < 0 表示"沿用内部时钟"（多帧连续喂时只需首帧给时间）。
    void OnSamples(const float* const* planar, int frames, double timestamp_seconds = -1.0);
    // interleaved float 便捷入口（内部转为 planar 处理）
    void OnSamplesInterleaved(const float* data, int frames, double timestamp_seconds = -1.0);

    // ---- 完整性记账 ----
    // 调用方在"解码/重采样失败而丢数据"时必须记账，否则结果只能看到
    // "analyzed=true"，看不出这条流的统计其实只覆盖了一小段。
    void NoteDecodeErrorPacket() {
        ++decode_error_packets_;
    }
    void NoteDecodeErrorFrame() {
        ++decode_error_frames_;
    }
    void NoteDroppedFrame(int64_t samples_per_channel);

    // ---- 结果 ----
    const model::AudioQcResult& Finish();
    const model::AudioQcResult& result() const {
        return result_;
    }
    bool finished() const {
        return finished_;
    }

    // ---- 静态工具 ----
    // 由声道数与角色推断布局名（"单声道 (1.0)" / "立体声 (2.0)" / "5.1" ...）
    static std::string DescribeLayout(int channels, const std::vector<model::AudioChannelRole>& roles);
    // BS.1770 声道加权: 前置 1.0 / 环绕 1.41 / LFE 0
    static double ChannelWeight(model::AudioChannelRole role);

private:
    struct ChannelState {
        BiquadFilter shelf; // K 加权 stage 1: 高频搁架
        BiquadFilter rlb;   // K 加权 stage 2: RLB 高通
        // 环形缓冲: raw 用于真峰值/相关性/RMS, kweighted 用于响度
        std::vector<float> raw_ring;
        std::vector<float> kw_ring;
        // 整轨累计
        double sum = 0.0;    // DC 累计
        double sum_sq = 0.0; // RMS 累计
        double peak = 0.0;
        int64_t samples = 0;
        int64_t clip_samples = 0;
        // 削波段归并状态
        bool clip_open = false;
        double clip_start = 0.0;
        double clip_last = 0.0;
        int64_t clip_count = 0;
        double clip_peak = 0.0;
        // 短促掉音状态
        int64_t dropout_samples = 0;
        double dropout_start = 0.0;
        bool dropout_has_signal_before = false;
        // 峰值包络（保持 + 缓慢释放）：正弦过零时瞬时样本接近 0，
        // 不能拿"上一个样本"判断掉音前有没有信号。
        double signal_envelope = 0.0;
        // 采样级脉冲去重（同一处尖峰只记一次）
        double last_click_seconds = -1.0;
    };

    void EnsureReady();
    void PrepareFilters();
    void PushSample(int ch, float sample, double seconds);
    void ProcessBlock(double end_seconds);
    void CloseClipEvent(int ch, double seconds);
    void UpdateSilence(const model::LoudnessPoint& point);
    void DecimatePointsIfNeeded();
    void CloseDropout(int ch, double seconds, double resume_amplitude);
    void DetectClick(int ch, double seconds);
    void UpdateDynamicRange(double block_peak, double block_mean_square);
    void UpdateDualMono(int64_t base, int frames);
    void FinalizeDynamicRange();
    void FinalizeMixConfiguration();
    void FinalizeIntegrated();
    void FinalizeLoudnessRange();
    void FinalizeMetadata();
    void AddNote(const std::string& note);

    // 真峰值: 对 raw_ring 中"最近一个块"做 4× 过采样取最大 |y|
    double ComputeTruePeak(int ch) const;

    AudioQcOptions options_;
    model::AudioQcResult result_;
    std::vector<ChannelState> channels_;
    std::vector<model::AudioChannelInfo> channel_info_;

    // 完整性计数：Finish() 时写进 result_
    int64_t decode_error_packets_ = 0;
    int64_t decode_error_frames_ = 0;
    int64_t dropped_frames_ = 0;
    int64_t dropped_samples_ = 0;

    // 4× 过采样 FIR（零值内插 + Hann 窗 sinc，与 libebur128 同一设计）
    std::vector<double> interp_coeffs_;
    std::vector<double> interp_phase_[4]; // 多相分解: phase p 的抽头 h[4m+p]
    double interp_abs_sum_ = 4.0;         // Σ|h|，用于跳过"不可能刷新真峰值"的块
    int interp_margin_ = 0;               // 每个相位需要的历史样本数

    int sample_rate_ = 0;
    int channel_count_ = 0;
    int block_samples_ = 0;    // 400 ms
    int hop_samples_ = 0;      // 100 ms
    int ring_size_ = 0;        // block + 真峰值所需的历史余量
    int ring_write_ = 0;       // 环形写指针
    int64_t sample_index_ = 0; // 每声道已写入的样本数
    double clock_seconds_ = 0.0;

    // 400 ms 块功率（用于积分响度 + 短期响度窗口）
    // 全部块都必须保留：BS.1770 第二遍要按"绝对门限后的均值"回看每一个块，
    // 抽稀/截断会改变门限结果。float 存储把常驻内存减半（10 块/秒 ≈ 40 B/s，
    // 即约 144 KB/小时），功率到 LUFS 的精度损失可忽略（相对误差 ~1e-7）。
    std::vector<float> block_powers_;
    std::vector<double> short_term_window_; // 最近 30 个块（3 s）
    size_t short_term_pos_ = 0;
    double short_term_sum_ = 0.0;
    std::vector<float> short_term_values_; // 短期响度序列（LRA 用），同样必须全留

    double running_sample_peak_ = 0.0;
    double running_true_peak_ = 0.0;
    double correlation_sum_ = 0.0;
    double correlation_min_ = 1.0;
    int64_t correlation_blocks_ = 0;
    int64_t out_of_phase_blocks_ = 0;

    // 曲线累计量（不受抽稀影响）
    int64_t blocks_emitted_ = 0;
    int point_stride_ = 1;
    double momentary_max_ = model::kSilenceLufs;
    double short_term_max_ = model::kSilenceLufs;
    double short_term_min_ = model::kSilenceLufs;

    // 积分响度的增量近似累加器（精确值在 Finish() 里做两遍门限）
    double abs_gated_sum_ = 0.0;
    int64_t abs_gated_count_ = 0;
    double rel_gated_sum_ = 0.0;
    int64_t rel_gated_count_ = 0;

    // 真峰值插值用的线性暂存区
    std::vector<float> scratch_;

    // 静音段归并状态
    bool silence_open_ = false;
    double silence_start_ = 0.0;
    double silence_acc_dbfs_ = 0.0;
    int silence_acc_blocks_ = 0;

    // ---- 动态范围（TT DR：3 s 块聚合）----
    std::vector<double> dr_peak_dbfs_;
    std::vector<double> dr_rms_dbfs_;
    double dr_window_peak_ = 0.0;
    double dr_window_power_sum_ = 0.0;
    int dr_window_blocks_ = 0;

    // ---- 双单声道（仅 2 声道）----
    double dual_mono_diff_sq_ = 0.0;
    double dual_mono_sig_sq_ = 0.0;
    int64_t dual_mono_blocks_ = 0;
    int64_t dual_mono_match_blocks_ = 0;

    // 采样级脉冲的延迟：判定第 n 个样本需要看到 n+delay 的样本
    int click_delay_samples_ = 0;

    bool stream_info_set_ = false;
    bool filters_ready_ = false;
    bool finished_ = false;
};

} // namespace videoeye
