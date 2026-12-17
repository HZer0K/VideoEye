// 码率、GOP、视觉画质、色彩与 HDR、视频基础项与时间戳的 QC 规则。
//
// 从 QcRuleDefaults.cpp 按主题拆出；规则内容与排列顺序逐字未动。

#include "core/qc/QcRuleDefaults.h"
#include "core/qc/QcRuleDefaultsInternal.h"

namespace videoeye {
namespace qc {
namespace detail {

using namespace model;

void AppendVideoRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 码率 ----
    add("video.bitrate.peak_ratio", "码率波动过大", IssueCategory::Bitrate, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 3.0, "倍", "峰值/均值码率比过高，直播/CDN 场景容易触发缓冲。",
        "改用 CBR 或收紧 VBV（maxrate/bufsize）。");

    add("video.bitrate.low_bpp", "编码码率偏低", IssueCategory::Bitrate, IssueSeverity::Info, QcRuleOp::MinBelow, 0.05,
        "bpp", "每像素每帧比特数偏低，高动态画面可能出现块效应。", "提高目标码率或降低分辨率/帧率。");

    // ---- GOP ----
    add("video.gop.max_seconds", "关键帧间隔过长", IssueCategory::Gop, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        10.0, "s", "相邻关键帧间隔过长，seek 慢且拖动卡顿。",
        "设置合理的 GOP：如 -g 50 -keyint_min 50 -sc_threshold 0。");

    add("video.gop.irregular", "关键帧间隔不均匀", IssueCategory::Gop, IssueSeverity::Info, QcRuleOp::MaxExceeded, 0.6,
        "", "关键帧间隔标准差/均值偏高，场景切换自适应插入导致。",
        "若不追求自适应关键帧，可关闭 sc_threshold 使用固定 GOP。");

    // ---- 码率与 GOP 深度分析（core/analysis/quality/BitrateGopAnalyzer.h）----
    add("video.gop.long_count", "存在超长 GOP", IssueCategory::Gop, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0,
        "个", "存在时长或帧数超过阈值的 GOP，seek 需解码大量帧。",
        "固定 GOP 长度：-g <帧数> -keyint_min <帧数>，或用 -force_key_frames 限制最大间隔。");

    add("video.gop.scene_without_keyframe", "场景切换后缺少关键帧", IssueCategory::Gop, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "处", "场景切换点附近没有关键帧，新镜头只能从前一场景预测，画质与 seek 精度受损。",
        "开启场景切换自适应关键帧（x264 默认开启），或用 -force_key_frames 在切换点插入 IDR。");

    add("video.gop.sparse_keyframes", "关键帧过于稀疏", IssueCategory::Gop, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "", "全片关键帧数量极少（不足 2 个），几乎无法随机访问。",
        "按目标 seek 粒度插入关键帧，例如每 2~5 秒一个 IDR。");

    add("video.bitrate.peak_overshoot", "瞬时码率超过目标峰值", IssueCategory::Bitrate, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "段", "存在滑动窗口码率持续超过目标峰值的区间，播放器/CDN 可能出现缓冲。",
        "收紧 VBV（-maxrate / -bufsize）或改用 CBR；确认缓冲区能吸收突发。");

    add("video.frame.oversized", "存在异常大帧", IssueCategory::Video, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "帧", "个别帧远大于全片平均帧大小，解码与网络抖动风险升高。",
        "检查是否为场景切换/高动态画面；必要时开启 VBV 限制单帧上限。");

    add("video.frame.oversized_i", "I 帧过大", IssueCategory::Video, IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "帧",
        "个别 I 帧远大于平均 I 帧，seek/首屏会产生瞬时带宽尖峰。",
        "降低 I 帧质量权重或调大 GOP；大 IDR 也可能导致首帧解码耗时偏高。");

    add("video.bitstream.nal_length_mismatch", "NAL 长度前缀宽度与配置不符", IssueCategory::Video,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "包",
        "avcC/hvcC 声明的 NAL 长度前缀宽度与实际媒体包不符（例如 lengthSizeMinusOne 被改成 1/2）。"
        "按声明宽度切不出任何 NAL 时，slice/SEI 巡检会静默给出「没有数据」；"
        "依赖该配置的播放器/封装工具则可能直接解码失败或只出前几秒。",
        "按实际码流重写 avcC/hvcC 的 lengthSizeMinusOne（通常为 3，即 4 字节前缀）；"
        "重新封装/重编码可让 muxer 生成一致的配置记录。");

    // ---- 视觉画质 QC（无参考全文件画面体检，core/analysis/quality/VisualDefectAnalyzer.h）----
    // 与上面几条只读元数据的规则不同，这两条的前提是「画质 QC」维度真的执行过
    // （需要完整解码视频，默认关闭）。规则只负责把缺陷条数翻译成问题，
    // 逐条缺陷的时间区间在 CheckVideoRules 里展开。
    add("visual.defects", "存在画面缺陷", IssueCategory::Video, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "段",
        "全片画面体检检出黑场/冻结/花屏/模糊/闪烁/曝光/色偏/隔行梳齿/黑边等可见缺陷。",
        "按诊断表里的时间区间定位问题片段：黑场/冻结检查片头片尾留白与转场，"
        "花屏/模糊回溯编码码率与 GOP，闪烁/曝光/色偏核对调色与色彩标注，"
        "梳齿确认素材是否为隔行且去隔行处理是否正确。");

    add("visual.defects_severe", "存在严重画面缺陷", IssueCategory::Video, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "段",
        "画面体检中存在 Error/Critical 级缺陷（长时间冻结、大面积花屏、严重过曝欠曝等），"
        "这类片段通常无法通过人工验收。",
        "优先修复严重片段：冻结/黑场检查编码器与封装丢帧，花屏回溯解码错误与码率，"
        "曝光/色偏重新调色后再交付。");

    // 无参考的启发式画面异常：列出来给人复核，但不扣分、不改结论。
    //
    // 这些判定的阈值目前是常数，没有按编码器/交付链路标定过，在正常素材上的误报率
    // 高到不能当验收依据（2026-12-02 实测 150 个合法样本：模糊命中 53/90、
    // 冻结 53/90、色偏 23/90、欠曝 19/90；直接计入总评会让 94% 的合法素材变成
    // "警告/不通过"）。所以它们单独成一条 Info 级规则，只出现在"待复核"清单里。
    //
    // 想让它们进扣分，需要先按自家素材把阈值标定一遍，再打开
    // VisualDefectOptions::confirm_heuristic_defects。
    add("visual.review", "画面异常待复核", IssueCategory::Video, IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "段",
        "画面体检检出模糊/曝光/色偏/花屏/闪烁等启发式异常。这类判定依赖无参考阈值，"
        "在正常素材上也有较高误报率，需人工抽帧复核后才可计入交付结论，因此不参与评分。",
        "按时间区间抽帧复核：模糊先排除柔焦、景深与低码率；曝光先排除夜景、暗场与风格化调色；"
        "色偏先排除创作意图；花屏回溯码率、丢包与解码错误。");

    // ---- 色彩与 HDR（core/analysis/quality/ColorHdrAnalyzer.h）----
    add("video.color.hdr_missing_mastering", "PQ 缺少母版显示信息", IssueCategory::ColorHdr, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "传递函数为 PQ(SMPTE ST 2084)，但没有 SMPTE ST 2086 母版显示信息"
        "（mastering display metadata）。播放器只能按默认色彩体量做色调映射，"
        "在不同显示器上亮度与饱和度会明显不一致。",
        "补充母版显示信息后重封装/重编码：x265 用 -x265-params "
        "master-display=G(x,y)B(x,y)R(x,y)WP(x,y)L(max,min)；x264/ffmpeg 可用 "
        "libx265 的 master-display 或 mp4box --hdr。"
        "MaxCLL/MaxFALL 一并写入更稳妥。");

    add("video.color.hdr_missing_light_level", "PQ 缺少 MaxCLL/MaxFALL", IssueCategory::ColorHdr,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "传递函数为 PQ，但缺少 MaxCLL / MaxFALL（CTA-861.3 内容光level）。"
        "缺少该值时接收端无法预判内容亮度，容易整体过曝或压暗。",
        "写入内容光level：x265 用 -x265-params max-cll=1000,400；"
        "MP4 封装对应 clli 盒，Matroska 对应 MaxCLL/MaxFALL 元素。");

    add("video.color.hdr_low_bitdepth", "HDR 位深不足", IssueCategory::ColorHdr, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "bit",
        "PQ/HLG 内容使用了不足 10 bit 的像素格式。PQ/HLG 需要 10 bit 以上位深，"
        "8 bit 承载 HDR 会出现明显色带（尤其暗部渐变）。",
        "重新编码为 10 bit：-pix_fmt yuv420p10le（HDR10 常规选择）；"
        "若确实只有 8 bit 源，应改用 SDR 分发（transfer=BT.709）。");

    add("video.color.wide_gamut_sdr_transfer", "广色域搭配 SDR 传递函数", IssueCategory::ColorHdr,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "色彩原色为 BT.2020 / P3 这类广色域，但传递函数仍是传统 SDR gamma。"
        "广色域通常需要搭配 PQ/HLG 才能表达高亮度范围，否则要么被当作 SDR BT.2020 "
        "做窄范围映射（颜色发灰），要么说明整套色彩标注是误标的。",
        "确认内容本色：是 HDR 就把 transfer 改成 PQ/HLG 并补齐静态元数据；"
        "是 SDR 就把 primaries/matrix 改回 BT.709。"
        "（仅在有意分发 SDR BT.2020 时可忽略本条。）");

    add("video.color.matrix_mismatch", "矩阵系数与原色不匹配", IssueCategory::ColorHdr, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "矩阵系数与色彩原色不属于同一代标准（如 BT.2020 原色配 BT.709 矩阵）。"
        "YUV→RGB 会按错误矩阵还原，画面整体偏色（通常表现为肤色发青/发紫）。",
        "让矩阵跟原色对齐：BT.709 原色配 BT.709 矩阵，BT.2020 原色配 BT.2020 NCL 矩阵。"
        "ffmpeg 可用 -colorspace bt2020nc -color_primaries bt2020 -color_trc smpte2084。");

    add("video.color.range_conflict", "量化范围标注冲突", IssueCategory::ColorHdr, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "像素格式隐含的量化范围与容器标注不一致（如 yuvj420p 隐含 full range 却被标成 "
        "Limited，或 RGB 数据被标成 Limited）。灰阶会被整体抬高/压低，"
        "表现为画面发灰或黑位丢 detail。",
        "统一两者：either 用 yuv420p 等不带隐含范围的像素格式，"
        "either 把 AVColorRange 改成实际值（-color_range pc / tv）。");

    add("video.color.unspecified", "色彩元数据缺失", IssueCategory::ColorHdr, IssueSeverity::Info, QcRuleOp::NonZero,
        0.0, "项",
        "primaries / transfer / matrix / range 中有未标注项。缺失时播放器只能猜"
        "（通常按分辨率猜 BT.601 或 BT.709），广色域与 HDR 内容几乎必然颜色错误。",
        "填全 VUI/容器色彩标注：ffmpeg 加 -color_primaries bt709 -color_trc bt709 "
        "-colorspace bt709 -color_range tv（-c copy 即可，无需重编码）。");

    add("video.color.dv_no_compatibility", "Dolby Vision 无兼容层", IssueCategory::ColorHdr, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "",
        "Dolby Vision 流的 bl_signal_compatibility_id 为 0（如 Profile 5），"
        "没有 HDR10/SDR 兼容层。非 Dolby Vision 设备回放时颜色与亮度会明显错误。",
        "外发需求覆盖多终端时改用带兼容层的 Profile 8.1（HDR10 基线）或 Profile 8.4（HLG 基线）；"
        "仅 DV 端到端场景可保留 Profile 5。");

    // ---- 视频 ----
    add("video.fps.unstable", "帧率不稳定", IssueCategory::Video, IssueSeverity::Warning, QcRuleOp::MaxExceeded, 2.5,
        "fps", "逐秒帧率标准差偏大，播放可能出现抖动/丢帧。",
        "检查源是否为可变帧率(VFR)，必要时用 -vsync cfr / fps filter 规整。");

    add("video.resolution.odd", "分辨率非偶数", IssueCategory::Video, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0,
        "", "宽或高为奇数，4:2:0 采样下多数编码器要求偶数。",
        "缩放至偶数分辨率：-vf scale=trunc(iw/2)*2:trunc(ih/2)*2。");

    add("video.aspect.sar_unusual", "像素宽高比异常", IssueCategory::Video, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 2.0, "倍",
        "容器标注的像素宽高比（SAR）远离 1:1，超过阈值倍数。常见的变形宽银幕 SAR "
        "（如 64:45 = 1.42、40:33 = 1.21）远低于该值；数倍于方形的 SAR 通常是元数据被改坏，"
        "播放器会把画面横向拉伸或压扁。",
        "按实际像素比例改写 SAR（方形像素写 1:1）：ffmpeg -vf setsar=1 或 -aspect 修正后重封装。");

    add("video.aspect.dar_unusual", "显示宽高比异常", IssueCategory::Video, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.05, "",
        "按「分辨率 × SAR」算出的显示宽高比（DAR）偏离常见比例（1:1、4:3、16:9、16:10、"
        "5:4、3:2、2.35:1、2.39:1、21:9、9:16 等）。像素宽高比被改坏时，最终画面会被拉伸。",
        "核对 SAR 与分辨率：方形像素直接 setsar=1；变形素材按 DAR 反推 SAR 后写回容器。");

    add("video.qc.incomplete", "视频解码覆盖不完整", IssueCategory::Video, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "项",
        "画质 QC 解码视频时有包/帧失败，或实际解出的帧数明显少于按「时长 × 帧率」应解出的数量。"
        "此时黑场/冻结/花屏等画面结论只代表已解码的那一段，不能当成整条视频的结论。",
        "确认解码器是否支持该编码与像素格式；若文件本身只在前几秒可解码，按封装/截断问题修复源文件。");
}

void AppendTimingRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 时间戳（PTS 非单调 / 时间戳跳变等同步类问题统一由 TimelineAnalyzer 产出，
    //        以 category=Timing 的 DiagnosticIssue 并入诊断报告，此处不再重复规则） ----
    add("timing.dts_missing", "DTS 大量缺失", IssueCategory::Timing, IssueSeverity::Warning, QcRuleOp::MaxExceeded, 5.0,
        "%", "缺失 DTS 的包占比过高，含 B 帧时排序依赖播放器猜测。",
        "确保封装器写出 DTS（多数 muxer 默认会写，检查是否走了裸流）。");
}

} // namespace detail
} // namespace qc
} // namespace videoeye
