// 音频规则的两段：原表里排在字幕小节之前的两条基础项（采样率、声道），
// 以及文件末尾的响度 / 混音 / 音频位流参数。
//
// 从 QcRuleDefaults.cpp 按主题拆出；规则内容与排列顺序逐字未动。

#include "core/qc/QcRuleDefaults.h"
#include "core/qc/QcRuleDefaultsInternal.h"

namespace videoeye {
namespace qc {
namespace detail {

using namespace model;

void AppendAudioBasicRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 音频 ----
    add("audio.sample_rate_low", "音频采样率偏低", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::MinBelow,
        32000.0, "Hz", "音频采样率低于 32 kHz，音质受限。", "转码时指定 -ar 44100 或 -ar 48000。");

    add("audio.channel_missing", "声道信息缺失", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "",
        "音频流声道数未标注（0），下游混音可能异常。", "检查容器是否写入了正确的 channel layout。");
}

void AppendAudioQcRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 音频 QC（core/analysis/quality/AudioQcAnalyzer.h，需解码音频）----
    // 目标响度窗口写成"上限 / 下限"两条规则，便于在「规则与阈值」页直接改容差
    // 响度目标没有通用正确答案：广播 EBU R128 是 -23 ±1 LUFS，短视频平台 -14 ±1，手机直出
    // 常见 -16。所以通用模板把这条降为"只提示不扣分"（见 BuiltinQcProfiles 的 general），
    // 默认阈值仍按广播口径保留，供 broadcast 模板直接使用。
    add("audio.loudness.target_high", "响度高于目标", IssueCategory::Audio, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, -22.0, "LUFS",
        "积分响度高于目标上限（默认按广播 -23 ± 1 LUFS）。目标取决于分发用途：短视频 -14 ±1、"
        "手机直出常为 -16，按广播口径衡量都会命中，所以通用模板只提示不扣分。",
        "确认目标响度后整体衰减：ffmpeg -af loudnorm=I=-23:TP=-1:LRA=11 或 volume=-Xd。");

    add("audio.loudness.target_low", "响度低于目标", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::MinBelow,
        -24.0, "LUFS",
        "积分响度低于目标下限（默认按广播 -23 ± 1 LUFS）。同样取决于分发用途：按广播口径衡量，"
        "静音段多或内容本身轻的合法素材会大量命中，所以通用模板只提示不扣分。",
        "提升整体增益到目标响度，注意同时守住真峰值上限（如 -1 dBTP）。");

    add("audio.loudness.range", "响度动态范围过大", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        20.0, "LU", "LRA 偏大，移动端/电视外放场景下轻声段听不清、大声段过响。",
        "适度压缩动态：-af loudnorm=LRA=11 或加轻度限幅/压缩。");

    add("audio.true_peak", "真峰值超过上限", IssueCategory::Audio, IssueSeverity::Error, QcRuleOp::MaxExceeded, -1.0,
        "dBTP",
        "4× 过采样真峰值超过交付上限 -1 dBTP。这是**交付**上限：有损编码解码后峰值普遍上抬 0.3~1 dB，"
        "消费级母带落在 +0.5 dBTP 附近是常态，所以通用模板只提示不扣分；需要按交付验收请用广播/短视频模板。",
        "加真峰值限幅：-af loudnorm=TP=-1 或 alimiter/limiter，留 1 dB 余量。");

    add("audio.clipping", "存在削波", IssueCategory::Audio, IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "样本",
        "采样值达到满刻度（≥ -0.01 dBFS），波形已被削平，无法后期修复。",
        "回到源头降低增益重新混音；已削波的文件只能靠限幅掩盖。");

    add("audio.silence.longest", "存在过长静音", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        10.0, "s", "存在过长的静音段，可能是音轨缺失、封装错误或编码中断。",
        "确认该段确实无内容；否则检查音轨是否被静音/丢帧。");

    add("audio.qc.incomplete", "音频 QC 覆盖不完整", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "项",
        "解码失败或采样率/声道中途变化导致部分音频样本没进统计（重采样器不可用也会这样）。"
        "此时峰值/响度/LRA 只代表已覆盖的那一段，不能当成整条音轨的结论。",
        "确认解码器是否支持该编码（专有编码/缺少解码库最常见），并检查是否为拼接流"
        "（采样率/声道中途改变）；必要时按时间段拆开单独测。");

    add("audio.silence.ratio", "静音占比过高", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::MaxExceeded, 50.0,
        "%", "全片静音占比偏高，需确认是否为预期（如纯音乐视频的间隔）。",
        "确认音轨完整；必要时裁剪静音段或改用正确音轨。");

    add("audio.dc_offset", "直流偏移过大", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::MaxExceeded, 0.01,
        "", "存在直流分量，会浪费动态余量并让某些编码器/设备出现爆音。",
        "加高通去除直流：-af highpass=f=20 或 dcshift 修正。");

    add("audio.phase_correlation", "声道反相", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::MinBelow, -0.5,
        "", "声道间相关性为负，单声道下混时会互相抵消（人声被削弱甚至消失）。",
        "检查是否有声道接反/极性反转；用 -af 'pan' 或交换声道修正。");

    add("audio.metadata.layout", "声道布局未标注", IssueCategory::Metadata, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "", "多声道但容器未写明声道位置，响度加权与下混顺序只能靠猜测。",
        "封装时写入正确的 channel layout（如 5.1 的 FL FR FC LFE BL BR）。");

    add("audio.metadata.duration_mismatch", "音视频时长不一致", IssueCategory::Metadata, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "音频流时长与容器/视频时长相差明显，可能导致结尾音画不同步。",
        "检查是否丢帧/尾帧被截断，重新封装或补齐音频尾部。");

    // ---- 动态范围 / 混音配置 / 短促异常（AudioQcAnalyzer 的解码后实测）----
    add("audio.dynamic_range.low", "动态范围过小（疑似过度压缩）", IssueCategory::Audio, IssueSeverity::Info,
        QcRuleOp::MinBelow, 6.0, "dB",
        "TT DR 值低于 6 dB：峰值与平均电平几乎贴在一起，通常意味着重度限幅/压缩（响度战争），"
        "瞬态与动态细节被压平。DR 需要至少 15 秒音频才能计算；电子乐/短视频本身 DR 偏低属常见形态，"
        "所以默认只提示不扣分。",
        "需要保留动态时回到母版降低限幅强度；已经压平的素材无法通过后期恢复。");

    add("audio.dual_mono", "双单声道（假立体声）", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "",
        "左右声道逐块几乎完全相同（差信号比信号本身低 40 dB 以上），实际是单声道复制成两条。"
        "听感没有立体声像，部分平台还会按立体声分配码率造成浪费。",
        "确认源素材是否本来只有单声道；需要立体声效果应重新混音，而不是复制声道。");

    add("audio.channel.center_silent", "中置声道无信号", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::NonZero,
        0.0, "",
        "多声道素材有中置声道但整轨没有信号，而对白/主唱通常应落在中置；可能是混音配置错误，"
        "也可能是上混时没有写中置。纯音乐素材本来就可能不用中置，所以只提示不扣分。",
        "检查混音工程的中置输出，确认是否误把对白放到了左右声道。");

    add("audio.channel.lfe_silent", "LFE 声道无信号", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "",
        "声道布局包含 LFE，但整轨没有低频效果信号。合法素材可能本来就没有低频效果，"
        "但标注了 5.1 却完全没有 LFE 内容，常见于错误的上混或声道映射。",
        "确认源素材是否真有多声道内容；必要时改标为 5.0 或重新混音。");

    add("audio.dropout", "存在短促掉音", IssueCategory::Audio, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "处",
        "检测到 5~500 ms 的短促掉音（近似数字静音，且前后都有正常信号）。这类短洞不会被"
        "「过长静音」规则覆盖，常见于丢帧、拼接、编码中断或音频修复不完整。",
        "按报告给出的时间点回听，确认是源素材问题还是转码/拼接造成；必要时重新导出该段。");

    add("audio.click", "存在采样级脉冲（疑似爆音）", IssueCategory::Audio, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "处",
        "检测到孤立的采样级尖峰：单个样本比前后 2 ms 邻域高出 6 倍以上（≥15.6 dB），"
        "听感上是「咔哒/爆音」。真实瞬态（鼓点、拍手）会持续数毫秒，不会被这条规则命中；"
        "极端电子音效仍可能误报，因此只提示不扣分。",
        "回听定位；若是编码/拼接造成，重新导出该段；源素材爆音只能用 declick 类工具修补。");

    // ---- 音频位流参数（core/analysis/quality/AudioBitstreamAnalyzer.h，只读帧头）----
    // 这一组与上面的 audio.* 不共用数据源：上面要解码 PCM，这里只读 ADTS/LATM/
    // AC-3/E-AC-3/Opus 的头。所以解码器打不开时这组仍然有结论。
    add("audio.bitstream.container_mismatch", "位流参数与容器声明不一致", IssueCategory::Audio, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "项",
        "音频帧头里声明的采样率/声道数与容器声明不同。播放器按容器参数初始化解码器，"
        "实际码流却不同——轻则重采样错、声道映射错，重则解码失败或只出前几秒声音。",
        "以位流头为准重新封装（ffmpeg -c copy 会沿用码流参数），或核对转码参数是否写错。");

    add("audio.bitstream.header_invalid", "音频帧头解析失败比例过高", IssueCategory::Audio, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 5.0, "%",
        "大量音频包连帧头都解析不出来，说明同步字丢失/包被截断/码流被加密，"
        "这类文件在播放器里常表现为断续、爆音或整段无声。",
        "检查抓包/切片环节是否截断了音频帧；确认是否 DRM 加密。");

    add("audio.bitstream.param_change", "位流参数中途改变", IssueCategory::Audio, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条",
        "同一条音频流在扫描中采样率/声道数/码率发生变化，通常是两段素材直接拼接"
        "或中途转码。播放器在这里容易出现跳音、音画不同步甚至卡死。",
        "在拼接点统一重采样/重编码为同一参数，而不是直接 concat。");

    add("audio.dialnorm.missing", "AC-3/E-AC-3 缺少 dialnorm", IssueCategory::Metadata, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "条",
        "dialnorm（对白归一化电平）缺失或为 0，接收端无法按声明做音量归一，"
        "与其它节目并排播出时音量会明显不一致。",
        "编码时写入实测对白电平作为 dialnorm（如 -27 dBFS），或用 loudnorm 重编码。");

    add("audio.dialnorm.mismatch", "dialnorm 与实测响度偏差过大", IssueCategory::Audio, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 3.0, "LU",
        "码流声明的 dialnorm 与解码后实测的积分响度相差较大，说明声明是转码前留下的旧值。"
        "播放端按 dialnorm 做音量归一，结果会比预期响或轻 3 LU 以上。",
        "重编码时按实测响度重新写 dialnorm，或改用 loudnorm 一次性修正。");
}

} // namespace detail
} // namespace qc
} // namespace videoeye
