#pragma once

// 全文件分析的**参数**层。
//
// 为什么要有这个文件: 这些 Options 以前散落在各自的 Analyzer 头文件里, 于是任何想
// "传个参数"的模块(QcProfile / UI / 批处理)都得 include 一整排 Analyzer —— 编译
// 依赖面被撑到最大, 改一个分析器的注释都要重编译半个工程。
//
// 现在 Analyzer 反过来 include 本文件取自己的选项, 依赖方向变成:
//   analysis -> domain/AnalysisOptions.h -> (AnalysisTypes.h + 仅 stdlib)
// 本文件不 include 任何 Analyzer、不 include FFmpeg。
//
// 住在 domain 而不是 analysis（2026-10-25 下放）：这是纯输入参数值类型，
// QcRules / UI / 报告导出只想传参，不该为了拿一个 options 结构依赖分析层。
// 命名空间保持 videoeye（不并入 model）：它们是输入参数而非分析结果，
// 保持原名也让这次搬移不必改动全仓的 `videoeye::XxxOptions` 调用点。

#include <cstdint>
#include <string>
#include <vector>

// AnalysisStatus 已经挪到 AnalysisTypes.h（它是产出状态，不是输入参数）。
// 这里继续 include 是为了让既有调用点不受影响 —— 谁 include 本文件，谁就仍能
// 看见 AnalysisStatus，不必挨个补 include。新代码请直接 include AnalysisTypes.h。
#include "core/domain/model/AnalysisTypes.h"
// 视觉画质 QC 的检测参数（纯值对象，与分析器实现无关）
#include "core/domain/model/VisualDefectOptions.h"

namespace videoeye {

// 码率与 GOP 深度分析的配置项
//
// 所有阈值都集中在这里，便于 UI 暴露成可编辑项；分析器本身不内置魔法数字。
struct BitrateGopOptions {
    // 滑动窗口长度（秒）。第一项为默认窗口，UI 下拉框直接遍历此列表。
    // 0.5 / 1 / 2 / 5 秒是码率分析的常用档位。
    std::vector<double> windows_seconds = {1.0, 0.5, 2.0, 5.0};

    // 目标峰值码率（kbps）。<=0 时自动取 平均码率 * auto_peak_ratio。
    double target_peak_kbps = 0.0;
    double auto_peak_ratio = 2.0;

    // GOP 时长上限（秒）/ 帧数上限。任一超过即记为超长 GOP。
    double max_gop_seconds = 10.0;
    int max_gop_frames = 300;

    // 关键帧间隔（秒）标准差/均值上限，超过记为间隔不均匀
    double gop_irregular_ratio = 0.6;

    // 帧大小 > 全片平均帧大小 * large_frame_ratio → 异常大帧
    double large_frame_ratio = 8.0;

    // I 帧大小 > 平均 I 帧大小 * i_frame_oversize_ratio → I 帧过大
    double i_frame_oversize_ratio = 3.0;

    // 场景切换点前后多少秒内没有关键帧 → 判定"场景切换后缺少关键帧"
    double scene_key_tolerance_seconds = 0.5;
    // 低于该强度的切换点不参与关联（噪声过滤）
    double scene_score_threshold = 0.45;

    // 单类型异常的最大保留条数（防止长视频刷屏）
    int max_anomalies_per_type = 200;

    // 逐帧样本上限（0 = 不限制）。长文件（小时级）的 samples_ 会无界增长，
    // 超过上限即对样本做有界降采样：相邻样本**合并成时间桶**（字节相加），
    // 因此曲线精度下降但**总量不变**（窗口字节数、总字节、时长都不受影响）。
    // 默认给一个上限而不是 0：0 意味着整条分析链路没有内存上界，一个损坏的
    // 时长头就能让 samples_ 把内存吃光。
    int64_t max_samples = 1000000;

    // GOP 明细上限（0 = 不限制）。GOP 统计（时长均值/标准差、帧数、关键帧间隔、
    // 超长 GOP 计数）在收尾时**由累加器**算出，不依赖明细列表，所以截断只影响
    // 报告里逐条列出的 GOP 与异常定位，不影响统计数值。
    // 超过上限后不再追加明细，用 BitrateGopAnalysis::gops_truncated 标记。
    int max_gops = 20000;
};

// 音频 QC 分析配置
//
// 说明：这里只放"检测参数"（窗口、门限、阈值），不放"合格判定阈值"——
// 后者属于 QC 规则（core/domain/model/QcModels.cpp 的 audio.* 规则），用户可在「规则与阈值」页改。
struct AudioQcOptions {
    // ---- 阶段开关 ----
    bool enable_loudness = true;    // BS.1770 响度（Integrated / Short-term / Momentary / LRA）
    bool enable_true_peak = true;   // 4× 过采样真峰值（最耗时的一项）
    bool enable_correlation = true; // 声道相关性 / 反相检测

    // ---- 电平 ----
    // |x| >= clip_threshold 记一次削波。取 0.999（约 -0.009 dBFS）而不是 1.0，
    // 这样 16bit 满刻度（32767/32768 = 0.99997）也能被判为削波。
    double clip_threshold = 0.999;
    // 同一声道内两次削波间隔小于该秒数则归并为一段
    double clip_merge_gap_seconds = 0.05;

    // ---- 静音 ----
    double silence_threshold_dbfs = -60.0;
    double min_silence_seconds = 0.5;

    // ---- 短促掉音 ----
    // 逐样本判定：低于 dropout_threshold 持续 [min, max] 秒，且前后都有正常信号。
    // 长静音规则从 0.5 s 起，5~500 ms 的短洞以前完全看不见（丢帧/拼接最常见）。
    bool enable_dropout_detection = true;
    double dropout_threshold = 1e-4; // 线性幅度，约 -80 dBFS
    double dropout_min_seconds = 0.005;
    double dropout_max_seconds = 0.5;
    // 掉音前后必须真的有信号：恢复时的样本电平要达到该值（约 -40 dBFS），
    // 否则淡出尾巴/极弱段落会被误判成掉音。
    double dropout_resume_level = 0.01;

    // ---- 采样级脉冲（疑似爆音/咔嗒）----
    // 孤立尖峰：|x| >= click_absolute_floor，且比前后各 click_window_seconds
    // 邻域内的最大样本高出 click_neighbor_ratio 倍。
    bool enable_click_detection = true;
    double click_absolute_floor = 0.02; // 约 -34 dBFS
    double click_neighbor_ratio = 6.0;  // 约 15.6 dB
    double click_window_seconds = 0.002;

    // ---- 相关性 ----
    // 低于该值即认为存在反相（EBU 常用 -0.5 作为"明显反相"分界）
    double out_of_phase_threshold = -0.5;

    // ---- BS.1770 门限 ----
    double absolute_gate_lufs = -70.0;   // 绝对门限
    double relative_gate_lu = -10.0;     // 相对门限（低于无门限均值 10 LU 的块被剔除）
    double lra_relative_gate_lu = -20.0; // LRA 的相对门限（EBU Tech 3341）

    // ---- 容量上限（防止长视频把 UI 与导出刷爆）----
    int max_loudness_points = 20000;
    int max_clip_events = 500;
    int max_silence_ranges = 500;
    int max_dropout_events = 500;
    int max_click_events = 200;
};

// 音频位流参数分析（D1）
//
// 与 AudioQcOptions 分开：这一层**不解码**，只逐包读音频帧头（ADTS/LATM/
// AC-3/E-AC-3/Opus）。它负责回答"码流自己声明的参数是什么、与容器声明是否
// 一致、是不是 Atmos/JOC"，响度仍然由 AudioQcAnalyzer 解码后测量。
struct AudioBitstreamOptions {
    // 每条流最多解析多少个包；0 = 全部。帧头解析很便宜，默认全扫，
    // 这样中途变采样率/声道/码率也能被抓到。
    uint32_t max_packets_per_stream = 0;
    // 是否在 E-AC-3 BSI 里识别 Dolby Atmos/JOC 标记
    bool detect_atmos = true;
};

// 色彩与 HDR 元数据分析选项
struct ColorHdrOptions {
    // 容器/码流层面拿不到 HDR 元数据时，是否解码首帧读取 AVFrame side data。
    // 静态元数据（SMPTE ST 2086 / MaxCLL-MaxFALL）通常写在容器盒或 SEI 里，
    // 不需要解码；HDR10+/DV 的动态元数据则多数只在解码后的帧上出现。
    bool probe_decoded_frame = true;

    // 最多往后解几帧去找动态元数据（通常 1 帧就够，动态元数据一般都有每帧副本）
    int max_probe_frames = 2;
};

struct Mp4SampleTableOptions {
    // 单个轨道最多展开多少个样本（大文件保护；超出只做表级校验）
    uint32_t max_samples_per_track = 20000;
    // 是否逐样本展开（关闭时只做各表计数与分片校验，开销极低）
    bool expand_samples = true;
    // 音视频首个样本呈现时间差的告警阈值（毫秒）
    double av_start_tolerance_ms = 40.0;
    // 首帧被 elst 跳过的告警阈值（毫秒）
    double elst_shift_tolerance_ms = 33.0;
    // 负合成时间的告警阈值（毫秒，绝对值超过才告警）
    double negative_cts_tolerance_ms = 0.0;
    // 分片解码时间允许的误差（媒体时基单位，防止舍入误报）
    uint32_t fragment_time_tolerance = 1;
};

// 见 HlsManifestOptions 的注释：带 NSDMI 的结构体必须在 namespace 作用域。
struct SegmentQcOptions {
    // 每条 playlist / representation 最多探测多少个分片（大包保护）
    uint32_t max_probe_segments = 8;
    bool probe_segments = true;
    // 关键帧时间对齐容差（秒）。比这更小的偏差视为同一时刻。
    double keyframe_align_tolerance_s = 0.05;
    // 实测峰值段码率相对声明 BANDWIDTH 的允许偏差（比例）
    double bandwidth_tolerance_ratio = 0.10;
    bool check_keyframe_alignment = true;
    bool check_variant_consistency = true;
    bool check_av_segment_count = true;
    // 跨分片时间轴连续性：用文件里的 tfdt + 段内实测时长比对相邻分片。
    // 与 DASH 的 SegmentTimeline 检查是两套数据源：那边看清单声明，
    // 这边看文件实际内容 —— 清单对但封装器写错 tfdt 的情况只有这里能抓到。
    bool check_segment_continuity = true;
    // 判定"首尾相接"的容差（秒）。分片边界处几十毫秒的差属于编码器
    // 帧对齐的正常抖动；超过它才算真的丢样本/重复样本。
    double segment_continuity_tolerance_s = 0.1;
};

struct Scte35Options {
    // 校验 section 末尾的 CRC_32（MPEG-2 多项式）。关闭后仍会解析字段。
    bool verify_crc = true;
    // 包载荷不是从 0xFC 开始时（前面有 pointer_field / 对齐字节），
    // 是否在前 16 字节内找 table_id 0xFC。
    bool scan_for_section_start = true;
};

struct SubtitleOptions {
    // 单条流最多解析多少条 cue（长片保护；超了只统计不入库）
    uint32_t max_cues_per_stream = 5000;

    // 停留时间窗口：短于下限来不及读，长于上限通常是忘记写结束时间
    double min_cue_duration_seconds = 0.5;
    double max_cue_duration_seconds = 8.0;

    // 阅读速度上限（字符/秒）。中文建议 12-16，英文 16-21。
    // 同样叫"字符/秒"，一个汉字的信息量远大于一个拉丁字母：用英文阈值卡中文
    // 会系统性漏报。语言 tag 或文本脚本判定为中日韩时改用下面的 CJK 阈值。
    double max_chars_per_second = 21.0;
    double max_chars_per_second_cjk = 16.0;
    // 关闭后一律用 max_chars_per_second（保持旧行为）
    bool language_aware_reading_speed = true;

    // 重叠容差：相邻 cue 首尾相接（差几毫秒）不算重叠
    double overlap_tolerance_seconds = 0.005;

    // 相邻字幕间隔：一条刚消失、下一条几乎立刻出现，观感是"闪"。首尾相接
    // （间隔 0，roll-up 的正常形态）不算，只有正间隔但小于下限才报。
    bool check_cue_gap = true;
    double min_cue_gap_seconds = 0.2;

    bool parse_text_cues = true;
    bool check_overlap = true;
    bool check_empty = true;
    bool check_duration = true;
    bool check_order = true;
    bool check_reading_speed = true;
    bool check_language = true;

    // 时间轴整体偏移：把 cue 文本里解析出的时间与承载该 cue 的包 PTS 对比，
    // 两者差一个常量就说明容器偏移（MP4 elst / HLS WebVTT 的 X-TIMESTAMP-MAP）
    // 没有生效，播放器上字幕会整体提前或延后。正常文件两者相差在毫秒级。
    bool check_timeline_offset = true;
    double timeline_offset_tolerance_seconds = 1.0;

    // 文本质量：替换字符/私用区/控制字符乱码、相邻 cue 重复、单行过长。
    // 全半角混排不在此列 —— 中英混排本身合法，按规则拦会大面积误报。
    bool check_text_quality = true;
    // 单行可见字符数上限。中文一行通常 <= 20 字，英文 <= 42 字符，60 是"明显排版失控"的界线。
    uint32_t max_line_chars = 60;

    // MicroDVD 的 {起始帧}{结束帧} 只有帧号，没有时间；纯字幕文件里拿不到视频帧率，
    // 只能按约定帧率换算（与 FFmpeg 的 -subfps 默认口径一致）。
    double microdvd_frame_rate = 25.0;
};

struct TimecodeOptions {
    // 读 metadata 里的 timecode tag
    bool read_metadata = true;
    // 读 MOV/MP4 tmcd 时码轨的首包
    bool read_timecode_track = true;
    // 检查章节越界 / 重叠 / 倒序
    bool check_chapters = true;
    // 检查 drop-frame 与帧率是否匹配
    bool check_drop_frame = true;
    // 29.97 / 59.94 且时码本身没有 drop-frame 标记时，按 NTSC 惯例假定 drop frame
    bool assume_drop_frame_on_ntsc = true;
    // 帧率提示（0 = 从第一条视频流推断）
    double fps_hint = 0.0;
};

struct AuxDataOptions {
    // 采集 metadata（容器 / 流 / 章节）
    bool collect_metadata = true;
    // 解析 data 流里的 SCTE-35 cue
    bool analyze_scte35 = true;
    // 单条流最多记录多少条 cue（大文件直播流保护）
    uint32_t max_cues = 4096;
    uint32_t max_metadata_entries = 400;
    Scte35Options scte35_options;
};

// 全文件分析的可选项
struct AnalysisOptions {
    double sample_interval_seconds = 1.0; // 码率/帧率序列的采样粒度
    int64_t max_packets = 0;              // 0 表示不限制（超长文件可设上限做抽样）
    // 逐包扫描阶段的 IO 空闲超时（毫秒）。0 = 默认策略：网络源取
    // ffmpeg_io::kNetworkScanIdleTimeoutUs，本地文件不设超时。
    // QC 的 io_idle_timeout_ms 会透传到这里：外层只能"放弃等待"，真正把卡在
    // av_read_frame 里的读操作踢出来要靠引擎自己的中断截止时间。
    int io_idle_timeout_ms = 0;
    bool detect_container_layout = true; // MP4 家族是否检测 moov/mdat 顺序

    // 码率与 GOP 深度分析（滑动窗口码率 / I-P-B / GOP 列表 / 异常识别）
    bool analyze_bitrate_gop = true;
    BitrateGopOptions bitrate_gop_options;

    // 是否解码视频帧以获取精确帧类型（I/P/B）。
    // 关闭时改用 codec parser（几乎零成本）；解析器无法判定时帧类型记为"未知"。
    // 开启后结果最准确，但要完整解码一遍视频，长文件会明显变慢。
    bool decode_frame_types = false;

    // 音频 QC（响度 / 真峰值 / 削波 / 静音 / 声道相位 / metadata 一致性）。
    // 需要把第一条音频流完整解码一遍（音频解码开销远小于视频），与码率/GOP 扫描同一次 demux。
    bool analyze_audio_qc = true;
    AudioQcOptions audio_qc_options;

    // 多音轨 QC：对**每条**音频流各跑一次 PCM QC（多语言、评论轨、不同混音版本）。
    //
    // 默认打开：交付审核里"只测了主轨"是很常见的漏检来源（国配轨爆音、评论轨反相
    // 都不会在主轨上体现）。代价是每条轨多一次完整解码 —— 音频解码开销远小于视频，
    // 但要给上限兜底：轨道数超过 audio_qc_max_tracks 时只分析前若干条，
    // 并在 DimensionStatus 里明确写出"覆盖 N/M 条"，绝不静默少测。
    bool audio_qc_all_tracks = true;
    int audio_qc_max_tracks = 4;

    // 音频位流参数（D1）：逐包解析 ADTS/LATM/AC-3/E-AC-3/Opus 帧头，与容器
    // 声明比对，并识别 E-AC-3 的 Atmos/JOC。只读头，不解码，开销可忽略。
    bool analyze_audio_bitstream = true;
    AudioBitstreamOptions audio_bitstream_options;

    // 色彩与 HDR 元数据分析（primaries / transfer / matrix / range / bit depth /
    // chroma subsampling / mastering display / MaxCLL-MaxFALL / Dolby Vision）。
    // 本身几乎零成本：主要读 AVCodecParameters 与 coded_side_data；
    // 只有在 HDR 静态元数据不全时才会额外解码首帧去读 AVFrame side data。
    bool analyze_color_hdr = true;
    ColorHdrOptions color_hdr_options;

    // 视觉画质 QC（无参考全文件画面体检：黑场 / 冻结 / 花屏 / 模糊 / 闪烁 /
    // 曝光 / 色偏 / 隔行梳齿 / 黑边，见 core/analysis/quality/VisualDefectAnalyzer.h）。
    //
    // ❗ 结构体默认关闭：它要把主视频流**完整解码一遍**，开销远大于其它维度（音频 QC
    // 只解音频，码流/色彩维度几乎只看头）。离线 QC 入口（qc::OptionsForDepth）会按档位
    // 显式打开：标准/深度档逐帧（OfflineFull），快速档保持关闭。
    // 打开后按 visual_qc_options 的 sample_fps 抽帧（默认 2 fps）；设
    // sample_fps=0 / preset=OfflineFull 才逐帧分析。
    bool analyze_visual_qc = false;
    model::VisualDefectOptions visual_qc_options;

    // 编码码流解析（从 AVCodecParameters::extradata 解析 SPS/VPS/Sequence Header，
    // 与容器层宽高/位深/色彩做一致性对比，见 core/analysis/codec/BitstreamAnalyzer.h）。
    // 不解码、只读 KB 级 extradata，成本可忽略；目前支持 H.264 / HEVC / VP9 / AV1 / VVC
    // （VVC 的参数集与帧级 slice 已能解；QP 仍受 slice 侧可变段限制，见 VvcSliceHeader.h
    //  的边界表 —— 那里写的是"哪一类流拿不到 QP 以及原因"，不是"整体不可用"）。
    //
    // extradata 为空的封装（MPEG-TS / 裸流 / fMP4 媒体分片）改走"带内参数集"：
    // 扫前若干个视频包、从码流里抽 SPS/VPS/序列头（见 core/analysis/codec/
    // InBandParameterSets.h）。上限 8 MiB / 4000 包，命中即停，未命中会记日志。
    bool analyze_bitstream = true;

    // 参数集全程变化追踪（见 core/analysis/codec/ParameterSetTracker.h）。
    //
    // 与 analyze_bitstream 的关系：那个只解**第一次**出现的参数集（快照），
    // 这个逐包看参数集有没有变（时间线）。本项成本是"每包一次 NAL 扫描"，
    // 只有真正含 SPS/PPS 的包才会多做一次解析，可以全程开着。
    bool analyze_parameter_timeline = true;
    // 帧级显示/解码顺序。顺序值按编码各自的语义取：H.264 / HEVC / VVC 用 POC，
    // VP9 没有 POC 这个概念（顺序值来自显示事件序），AV1 用 order_hint（模 2^bits
    // 的环形量要做解环，否则小 POC 会被算成大了 2^bits）。
    // 覆盖 H.264 / HEVC / VVC / VP9 / AV1；不支持的流（如 H.264 poc_type=1、
    // 启用 POC MSB cycle 的 VVC）不产出结果，维度标为不可用，不给空壳。
    bool analyze_frame_order = true;

    // MP4/fMP4 容器一致性校验（sample table / elst / moof-traf-trun / faststart）。
    // 走自研 core/media/container/IsobmffParser.h 的 IsobmffParser 直接读 stbl 与 moof，与 FFmpeg demux
    // 是两套独立解析： 只在容器属于 MP4 家族时才真正执行，其它格式直接跳过。
    bool analyze_mp4_sample_table = true;
    Mp4SampleTableOptions mp4_sample_table_options;

    // HLS / DASH 流媒体包（manifest + segment + 多码率 ladder）。
    // 只在输入是本地 .m3u8 / .mpd 时执行，此时 QtAnalysisController 会跳过 FFmpeg demux ——
    // avformat 会把清单当播放列表去发网络请求，离线 QC 场景既不可控也无法单测。
    // 全文件扫描只负责产出 QC 结果，UI 的「流媒体包」页读的是
    // ContainerStructureResult::streaming_package（打开文件时由 ContainerStructureAnalyzer 填）。
    bool analyze_streaming_package = true;
    SegmentQcOptions streaming_package_options;

    // 字幕轨（SRT / ASS-SSA / WebVTT / tx3g 的 cue 解析与校验；图形字幕与 CEA-708
    // 第一阶段只输出流 metadata 与包时间线）。只在存在字幕流时才有工作量。
    bool analyze_subtitle = true;
    SubtitleOptions subtitle_options;

    // 时码与章节（MOV/MP4 tmcd 轨首帧时码、metadata timecode tag、章节时间线）。
    // 只读 metadata 与 tmcd 首包，几乎零成本。
    bool analyze_timecode = true;
    TimecodeOptions timecode_options;

    // 辅助数据轨（data stream 枚举 + SCTE-35 cue 解析 + metadata key-value 采集）
    bool analyze_aux_data = true;
    AuxDataOptions aux_data_options;

    // MPEG-TS 传输层体检（失步 / 连续计数错误 / PCR 间隔 / 加扰 / 节目表完整性）。
    //
    // 为什么需要单独一趟：这些是**传输层事实**（TS 包头与 PSI 里），而 avformat 的
    // demux 把包结构藏起来了 —— 逐包扫描只能拿到 PES/AVPacket，看不到 TS 包头。
    // 所以对 TS 输入会按字节再扫一遍文件头，结果进 AnalysisResult::ts_transport，
    // 由 container.ts.* 规则消费。
    //
    // 只对本地文件生效：网络源不重扫（URL 读两遍既不必要也不可靠）。
    bool analyze_ts_transport = true;
    // 这一趟的包数上限。与容器结构页的 TsStructureOptions 分开配置：QC 场景是批量跑，
    // 20 万包（≈37 MB）足够暴露失步/CC/PCR 问题，又不至于让扫 20 GB 文件变成分钟级。
    // <=0 表示扫完整个文件。
    int ts_transport_max_packets = 200000;

    // 容器体检（AVI / FLV / ASF / OGG / MKV）：索引（idx1 / indx / dmlh / Cues）、
    // FLV 时间戳与序列头、ASF 对象完整性、Ogg 页序号与 BOS/EOS、MKV Cluster 时间轴与
    // CodecPrivate 完整性。
    //
    // 和 TS 那趟一样，这些是 avformat demux 看不到的**容器层事实**，
    // 由 core/analysis/container 下的专用解析器再扫一遍本地文件得出，
    // 结果进 AnalysisResult::container_diagnostics，由 container.avi/flv/asf/ogg/mkv.* 规则消费。
    // QC 模式只取事实、不建结构树，也不逐块遍历 movi 媒体数据（否则大文件会慢一个量级）。
    bool analyze_legacy_container = true;

    // 时间轴诊断里"逐包 delta 曲线"的点数上限（每个视频/音频包一个采样点）。
    // 默认 20 万点 ≈ 3 MB；0 = 不限制（长视频 / 高码率文件会按包数线性吃内存，
    // 只应在明确要全量曲线时开启）。上限只影响曲线精度，不影响问题检出与汇总指标。
    int64_t timeline_max_curve_points = 200000;
};

} // namespace videoeye
