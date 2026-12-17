// 字幕 / 时码 / 章节 / 辅助数据（含 SCTE-35 与隐藏字幕服务层）的 QC 规则。
//
// 从 QcRuleDefaults.cpp 按主题拆出；规则内容与排列顺序逐字未动。

#include "core/qc/QcRuleDefaults.h"
#include "core/qc/QcRuleDefaultsInternal.h"

namespace videoeye {
namespace qc {
namespace detail {

using namespace model;

void AppendSubtitleRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 字幕 / 时码 / 章节 / 辅助数据（功能 9，core/analysis/diagnostics/SubtitleAnalyzer.h 等）----
    // 这几类规则一律是"存在即报"（NonZero）：具体阈值（最短/最长停留、阅读速度）
    // 在 SubtitleOptions 里，规则只负责决定要不要进报告、按什么级别进。
    add("subtitle.cue_empty", "空字幕 cue", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0,
        "条", "存在没有任何可见文本的字幕 cue，播放时表现为「闪一条空白」。",
        "删掉空 cue，或补上文本；批量检查可用字幕编辑器的「移除空行」功能。");

    add("subtitle.cue_overlap", "字幕 cue 重叠", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "处", "相邻字幕的时间区间重叠，播放时会两行压在一起或互相顶掉。",
        "把前一条的结束时间改到后一条开始时间之前（留 1-2 帧间隔）。");

    add("subtitle.cue_too_short", "字幕停留过短", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.5, "s", "字幕停留时间短于下限，观众来不及读完。", "延长到至少 0.5-1 秒；一句话字幕建议 1.5 秒以上。");

    add("subtitle.cue_too_long", "字幕停留过长", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero,
        8.0, "s", "字幕停留时间长于上限，通常是忘记写结束时间或时间轴写错。", "补上正确的结束时间；长句建议拆成两条。");

    add("subtitle.cue_order", "字幕时间倒序", IssueCategory::Metadata, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "处", "字幕 cue 的开始时间早于上一条，播放器可能不显示或顺序错乱。",
        "按时间顺序重排 cue，检查是否串行号与时间轴对错位。");

    add("subtitle.cue_invalid_duration", "字幕时长非法", IssueCategory::Metadata, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "条", "cue 的结束时间不晚于开始时间，规范上非法。",
        "修正结束时间；SRT 里常见于小时位写错（00 写成 10）。");

    add("subtitle.cue_too_fast", "字幕阅读速度过快", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero,
        21.0, "字符/秒", "按字符数/停留时间算出的阅读速度超过上限；中日韩文字按单独的中文阈值判定（默认 16）。",
        "拆分长句或延长停留；中文建议 12-16 字符/秒，英文 16-21。");

    add("subtitle.cue_out_of_range", "字幕超出媒体时长", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条", "cue 的开始时间晚于媒体总时长，永远不会被显示。",
        "核对字幕时间轴是否按错的时间基准（如 25fps 字幕配到 30fps 片子）。");

    add("subtitle.missing_language", "字幕缺少语言 tag", IssueCategory::Metadata, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "条",
        "字幕流没有 language tag，或写的是 und / mul 这类未指定值，播放器无法按界面语言自动选轨。",
        "封装时写语言：-metadata:s:s:0 language=chi（-c copy 即可）。");

    add("subtitle.missing_handler", "字幕缺少 handler name", IssueCategory::Metadata, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "条", "MP4/MOV 的字幕轨没有 hdlr handler name，部分工具识别不出这是字幕轨。",
        "用支持写 hdlr 的 muxer 重新封装（FFmpeg 的 mov/mp4 muxer 默认会写）。");

    add("subtitle.text.no_cues", "文本字幕没有解析出内容", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "有文本字幕轨，但一条 cue 都没解析出来：常见于编码不匹配、时间轴语法畸形，"
        "或封装里的字幕轨其实是空轨。这类情况此前会被当成「没有问题」。",
        "用字幕编辑器或 ffmpeg -i 确认这条轨是否真的可读；必要时按正确编码重新导入字幕。");

    add("subtitle.text.unsupported_format", "字幕格式不支持解析", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条", "该字幕轨的格式既没有内置解析器，FFmpeg 也没有对应解码器，因此没有做文本级检查。",
        "确认字幕轨是否真的需要保留；如需检查，请先转成 SRT/ASS 等通用文本格式再重新封装。");

    add("subtitle.text.non_utf8", "字幕文本不是 UTF-8", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "字幕文本不是合法 UTF-8（多为 GBK/CP1251 等旧编码），字符统计与阅读速度判定会失真，"
        "部分播放器还会显示乱码。",
        "转成 UTF-8：iconv -f GBK -t UTF-8 in.srt > out.srt，或封装时用 -sub_charenc 指定源编码。");

    add("subtitle.timeline_offset", "字幕时间轴整体偏移", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "字幕 cue 的时间与承载包的 PTS 整体相差一个常量，通常是 MP4 的 elst 编辑列表或 HLS WebVTT 的 "
        "X-TIMESTAMP-MAP 没有生效，播放器上字幕会整体提前或延后。",
        "核对容器的编辑列表/时间戳映射；HLS 需要正确的 X-TIMESTAMP-MAP，MP4 需要检查 elst 偏移量。");

    add("subtitle.text.garbled", "字幕文本疑似乱码", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "条", "字幕文本里出现 U+FFFD 替换字符、私用区码点或控制字符，通常是编码转换错误或字体映射错位。",
        "确认源字幕编码并按 UTF-8 重新导入；私用区字符需要替换成标准码点。");

    add("subtitle.text.duplicate", "相邻字幕重复", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "条", "相邻两条 cue 的文本完全相同，常见于字幕机重复触发或时间轴复制粘贴。",
        "在字幕编辑器里合并重复事件，保留一条正确的时间范围。");

    add("subtitle.text.line_too_long", "字幕单行过长", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero,
        0.0, "条", "单行字符数超过建议上限，播放器会自动折行或缩小字号，影响阅读体验。",
        "按语义拆成两行，中文每行建议不超过 20 字，英文不超过 42 字符。");

    add("subtitle.cue_gap", "相邻字幕间隔过短", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.2,
        "s", "上一条刚消失、下一条几乎立刻出现（正间隔但小于下限），连续播放时观感是闪烁。",
        "留出至少 2 帧（约 0.08 秒）的空白；如果本来就是连续两句，可合并成一条或延长间隔。");

    add("subtitle.graphic.empty", "图形字幕没有内容", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "PGS/DVB 图形字幕有上屏记录，但全部是清屏（0 窗口/区域），整条轨从未真正显示过内容。",
        "确认母版字幕是否为空轨；从母版重新导出该轨，或删除无用的空轨。");

    add("subtitle.graphic.window_out_of_bounds", "图形字幕超出画面", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "图形字幕的窗口/区域坐标加尺寸超出画面，播放时字幕会被裁掉一部分。",
        "在字幕制作工具里把窗口拖回安全区，或按母版画幅重新排版。");

    add("subtitle.graphic.zero_duration", "图形字幕零时长上屏", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "有内容的图形字幕上屏后一帧内就被替换或清掉，观众实际看不到，表现为「闪一下」。",
        "检查该时间点的 PCS/ODS 是否重复或顺序错乱；从母版重新导出该段字幕。");

    // ---- 隐藏字幕服务层（CEA-608 通道 / CEA-708 服务，见 CeaCaptionDecoder.h）----
    add("subtitle.cc.no_text", "隐藏字幕流没有解出文本", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "有隐藏字幕轨，但按 608/708 状态机解不出任何上屏文本：可能是 cc_data 与视频"
        "解复用错位、DTVCC 包被截断，或整条轨只有 XDS/填充数据。",
        "核对 cc_data 是否与视频帧对齐（重封装/重抓取），确认母版确实带 CC 数据。");

    add("subtitle.cc.dtvcc_loss", "DTVCC 包序号跳变（字幕丢包）", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "CEA-708 的 DTVCC 包序号不连续，说明传输/切片环节丢了包，成片里会缺句。",
        "检查抓取或切片环节是否截断；用 -c copy 重新封装通常无法补回，需从母版重新提取。");

    add("timecode.missing", "缺少时码", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "",
        "既没有 tmcd 时码轨，也没有 metadata 里的 timecode tag，交付规范可能不满足。",
        "母版写入时码：ffmpeg -i in.mov -timecode 00:59:58:00 -c copy out.mov。");

    add("timecode.drop_frame_mismatch", "时码 drop-frame 与帧率不符", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "29.97/59.94 素材配 non-drop 时码（或反过来），长片会累积约 3.6 秒/小时的偏差。",
        "统一成 drop-frame 时码（00:00:00;00 写法），或把素材规整到整数帧率。");

    add("timecode.invalid_frame", "时码帧号非法", IssueCategory::Metadata, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "", "首帧时码的帧号越界，或落在 drop-frame 跳过的帧上。",
        "按 SMPTE 12M 重算起始时码，检查是否是手工填写时写错。");

    add("chapter.overlap", "章节重叠", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "处",
        "相邻章节的时间区间重叠，跳转时落在哪一段不确定。", "让章节首尾相接（后一章起点 = 前一章终点）。");

    add("chapter.out_of_range", "章节越界", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0,
        "处", "章节终点超出媒体时长，播放器跳转到该章节会失败。", "把最后一个章节的终点改到媒体时长以内。");

    add("chapter.non_monotonic", "章节倒序", IssueCategory::Metadata, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "处", "章节起点早于上一章节起点，章节列表与播放顺序不一致。", "按时间顺序重排章节列表。");

    add("chapter.zero_duration", "章节零时长", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "处", "存在时长为 0 的章节，通常是导出章节时首尾写成了同一个时间。", "补上章节终点时间。");

    add("chapter.missing_title", "章节无标题", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "处", "章节没有标题，播放器章节菜单会显示成空白。",
        "写章节 metadata：ffmpeg -i in.mp4 -i chapters.txt -map_metadata 1 -c copy out.mp4。");

    add("scte35.parse_error", "SCTE-35 解析失败", IssueCategory::Metadata, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "个", "有 SCTE-35 载荷解析不出来（table_id / section_length / 命令体异常）。",
        "核对 cue 生成的字节序与描述符长度；抓包确认 TS 里的 SCTE-35 PID 没被截断。");

    add("scte35.crc_invalid", "SCTE-35 CRC 校验失败", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "SCTE-35 section 的 CRC_32 不通过，cue 可能在传输或拼接环节被改坏。",
        "让上游重新计算 CRC_32（MPEG-2 多项式），不要手工改 cue 字节。");

    add("scte35.duration_missing", "SCTE-35 缺少 duration", IssueCategory::Metadata, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "条", "splice_insert cue 没给 break_duration，下游不知道广告要插多长。",
        "生成 cue 时带上 break_duration 或 segmentation_duration。");
}

} // namespace detail
} // namespace qc
} // namespace videoeye
