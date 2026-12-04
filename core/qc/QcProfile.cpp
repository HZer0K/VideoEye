#include "core/qc/QcProfile.h"

#include <algorithm>
#include <fstream>

#include "core/domain/io/Utf8Path.h"
#include "core/qc/QcRuleDefaults.h"
#include "infrastructure/serialization/Json.h"

namespace videoeye {
namespace qc {
namespace {

QcRuleOverride MakeOverride(const char* id, double threshold) {
    QcRuleOverride item;
    item.id = id;
    item.has_threshold = true;
    item.threshold = threshold;
    return item;
}

QcRuleOverride MakeSeverity(const char* id, model::IssueSeverity severity) {
    QcRuleOverride item;
    item.id = id;
    item.has_severity = true;
    item.severity = severity;
    return item;
}

// 同一条规则既要改阈值又要改级别时用它，避免写两条互相打架的覆盖项
QcRuleOverride MakeBoth(const char* id, double threshold, model::IssueSeverity severity) {
    QcRuleOverride item = MakeOverride(id, threshold);
    item.has_severity = true;
    item.severity = severity;
    return item;
}

QcRuleOverride MakeDisabled(const char* id) {
    QcRuleOverride item;
    item.id = id;
    item.has_enabled = true;
    item.enabled = false;
    return item;
}

// 只提示不计分：判据取决于分发用途时用（响度目标、是否需要音轨）。
QcRuleOverride MakeAdvisory(const char* id) {
    QcRuleOverride item;
    item.id = id;
    item.has_advisory = true;
    item.advisory = true;
    return item;
}

QcRuleOverride MakeAdvisorySeverity(const char* id, model::IssueSeverity severity) {
    QcRuleOverride item = MakeAdvisory(id);
    item.has_severity = true;
    item.severity = severity;
    return item;
}

} // namespace

const char* ToString(QcAnalysisDepth depth) {
    switch (depth) {
    case QcAnalysisDepth::Fast:
        return "fast";
    case QcAnalysisDepth::Standard:
        return "standard";
    case QcAnalysisDepth::Deep:
        return "deep";
    }
    return "standard";
}

bool ParseQcAnalysisDepth(const std::string& text, QcAnalysisDepth& out) {
    if (text == "fast" || text == "快速") {
        out = QcAnalysisDepth::Fast;
        return true;
    }
    if (text == "standard" || text == "标准") {
        out = QcAnalysisDepth::Standard;
        return true;
    }
    if (text == "deep" || text == "深度") {
        out = QcAnalysisDepth::Deep;
        return true;
    }
    return false;
}

std::string ToStableString(model::IssueSeverity severity) {
    switch (severity) {
    case model::IssueSeverity::Critical:
        return "critical";
    case model::IssueSeverity::Error:
        return "error";
    case model::IssueSeverity::Warning:
        return "warning";
    case model::IssueSeverity::Info:
        return "info";
    }
    return "info";
}

bool ParseIssueSeverity(const std::string& text, model::IssueSeverity& out) {
    if (text == "critical" || text == "致命") {
        out = model::IssueSeverity::Critical;
        return true;
    }
    if (text == "error" || text == "错误") {
        out = model::IssueSeverity::Error;
        return true;
    }
    if (text == "warning" || text == "warn" || text == "警告") {
        out = model::IssueSeverity::Warning;
        return true;
    }
    if (text == "info" || text == "提示") {
        out = model::IssueSeverity::Info;
        return true;
    }
    return false;
}

bool QcProfile::IsBuiltin() const {
    return FindBuiltinQcProfile(id) != nullptr;
}

std::vector<QcProfile> BuiltinQcProfiles() {
    std::vector<QcProfile> profiles;

    // ---- 通用：默认规则集 + 把"取决于用途"的判据降为提示 ----
    {
        QcProfile profile;
        profile.id = "general";
        profile.name = "通用";
        profile.description = "按默认规则集全量检查。响度目标、真峰值上限、是否需要音轨这三项取决于分发用途"
                              "（广播 -23 LUFS / 短视频 -14 LUFS / 手机拍摄 -16 LUFS 都算合格），通用模板只提示不扣分；"
                              "要按交付口径判定请选对应模板。";
        profile.depth = QcAnalysisDepth::Standard;
        // 语料实测（150 个合法样本）：响度目标命中 58 + 47 条、中位数 -16.4 LUFS，比广播
        // 口径 -23 高 6.6 dB；真峰值 24 条，中位 +0.48 dBTP。把这些当扣分项会把正常消费级
        // 素材整批判成"不通过"，而这些数值本身没有任何通用正确答案可言。
        profile.overrides = {
            MakeAdvisory("audio.loudness.target_high"),
            MakeAdvisory("audio.loudness.target_low"),
            MakeAdvisory("audio.true_peak"),
            // 纯音频（播客/音乐）不需要视频轨，纯视频（屏幕录制/监控/Bink）不需要音轨，
            // 两者都谈不上缺陷，只提示。
            MakeAdvisory("container.missing_audio"),
            MakeAdvisory("container.missing_video"),
        };
        profiles.push_back(std::move(profile));
    }

    // ---- 广播：EBU R128 交付口径 ----
    {
        QcProfile profile;
        profile.id = "broadcast";
        profile.name = "广播交付 (EBU R128)";
        profile.description = "电视台/广电交付口径：积分响度 -23 ±1 LUFS、真峰值不超过 -1 dBTP、48 kHz 采样率、"
                              "色彩标注必须写全。响度与色彩两项按错误处理。";
        profile.depth = QcAnalysisDepth::Standard;
        profile.overrides = {
            MakeBoth("audio.loudness.target_high", -22.0, model::IssueSeverity::Error),
            MakeBoth("audio.loudness.target_low", -24.0, model::IssueSeverity::Error),
            MakeOverride("audio.sample_rate_low", 48000.0),
            MakeSeverity("video.color.unspecified", model::IssueSeverity::Error),
            MakeSeverity("video.resolution.odd", model::IssueSeverity::Error),
            MakeSeverity("container.missing_audio", model::IssueSeverity::Error),
            MakeOverride("video.gop.max_seconds", 2.0),
            MakeOverride("timing.dts_missing", 1.0),
            // 广播交付里"码流参数与容器声明不一致"没有商量余地：接收机按容器参数初始化，
            // 对不上就是播出事故（无声/爆音），所以帧头这一组一并按错误处理。
            MakeSeverity("audio.bitstream.container_mismatch", model::IssueSeverity::Error),
            MakeSeverity("audio.bitstream.param_change", model::IssueSeverity::Error),
        };
        profiles.push_back(std::move(profile));
    }

    // ---- HLS VOD ----
    {
        QcProfile profile;
        profile.id = "hls-vod";
        profile.name = "HLS VOD";
        profile.description = "点播 HLS 包：分片时长、码率阶梯、关键帧对齐、缺失分片一律按错误处理；"
                              "视频侧要求 6 秒以内一个 IDR，保证 ABR 切换点够密。";
        profile.depth = QcAnalysisDepth::Standard;
        profile.overrides = {
            MakeSeverity("container.hls.missing_target_duration", model::IssueSeverity::Error),
            MakeSeverity("container.hls.segment_duration_over_target", model::IssueSeverity::Error),
            MakeSeverity("container.hls.discontinuity_unpaired", model::IssueSeverity::Error),
            MakeSeverity("container.hls.missing_init_section", model::IssueSeverity::Error),
            MakeSeverity("container.hls.variant_bandwidth_mismatch", model::IssueSeverity::Error),
            MakeSeverity("container.hls.variant_resolution_mismatch", model::IssueSeverity::Error),
            MakeSeverity("container.hls.variant_codec_mismatch", model::IssueSeverity::Error),
            MakeSeverity("container.hls.variant_keyframe_misalign", model::IssueSeverity::Error),
            MakeSeverity("container.dash.missing_segment_info", model::IssueSeverity::Error),
            MakeSeverity("container.streaming.segment_missing_file", model::IssueSeverity::Error),
            MakeOverride("container.hls.segment_duration_jitter", 0.15),
            MakeOverride("video.gop.max_seconds", 6.0),
            MakeSeverity("container.moov_after_mdat", model::IssueSeverity::Warning),
            MakeSeverity("video.gop.sparse_keyframes", model::IssueSeverity::Error),
        };
        profiles.push_back(std::move(profile));
    }

    // ---- 短视频 / 社媒平台 ----
    {
        QcProfile profile;
        profile.id = "short-video";
        profile.name = "短视频 / 社媒";
        profile.description = "抖音/快手/YouTube Shorts 一类平台口径：响度目标 -14 ±1 LUFS（-1 dBTP 上限），"
                              "必须偶数分辨率与 faststart（否则首帧起播慢），长时间静音容忍度更低。";
        profile.depth = QcAnalysisDepth::Standard;
        profile.overrides = {
            MakeOverride("audio.loudness.target_high", -13.0),
            MakeOverride("audio.loudness.target_low", -15.0),
            MakeOverride("audio.silence.longest", 5.0),
            MakeOverride("audio.silence.ratio", 30.0),
            MakeOverride("video.gop.max_seconds", 5.0),
            MakeOverride("video.bitrate.peak_ratio", 2.5),
            MakeOverride("audio.sample_rate_low", 44100.0),
            MakeSeverity("video.resolution.odd", model::IssueSeverity::Error),
            MakeSeverity("container.moov_after_mdat", model::IssueSeverity::Warning),
            MakeSeverity("container.mp4.first_sample_not_sync", model::IssueSeverity::Warning),
        };
        profiles.push_back(std::move(profile));
    }

    // ---- 归档母版 ----
    {
        QcProfile profile;
        profile.id = "archive-master";
        profile.name = "归档母版";
        profile.description = "长期保存/再分发母版：色彩与 HDR 元数据必须完整（PQ 内容缺 mastering 直接判错）、"
                              "时码与声道布局缺失升级为警告，并使用深度模式逐帧核对帧类型。";
        profile.depth = QcAnalysisDepth::Deep;
        profile.overrides = {
            MakeSeverity("video.color.unspecified", model::IssueSeverity::Error),
            MakeSeverity("video.color.hdr_missing_mastering", model::IssueSeverity::Error),
            MakeSeverity("video.color.matrix_mismatch", model::IssueSeverity::Error),
            MakeSeverity("timecode.missing", model::IssueSeverity::Warning),
            MakeSeverity("timecode.drop_frame_mismatch", model::IssueSeverity::Error),
            MakeSeverity("audio.metadata.layout", model::IssueSeverity::Warning),
            MakeSeverity("audio.metadata.duration_mismatch", model::IssueSeverity::Error),
            MakeSeverity("container.moov_after_mdat", model::IssueSeverity::Warning),
            MakeOverride("video.gop.max_seconds", 5.0),
            MakeOverride("audio.loudness.range", 18.0),
            // 母版要长期保存，dialnorm 与实测响度对不上属于"元数据写错"，按错误收口。
            MakeSeverity("audio.dialnorm.mismatch", model::IssueSeverity::Error),
            // 默片/纯配乐母版本来就没有音轨，这里不把"缺少音频"当缺陷
            MakeDisabled("container.missing_audio"),
        };
        profiles.push_back(std::move(profile));
    }

    return profiles;
}

const QcProfile* FindBuiltinQcProfile(const std::string& id) {
    // 函数级静态缓存：BuiltinQcProfiles() 只构建一次，之后查找都走这份快照。
    static const std::vector<QcProfile> kProfiles = BuiltinQcProfiles();
    for (const auto& profile : kProfiles) {
        if (profile.id == id)
            return &profile;
    }
    return nullptr;
}

std::string SerializeQcProfile(const QcProfile& profile, bool pretty) {
    videoeye::JsonValue root = videoeye::JsonValue::MakeObject();
    root.Set("version", videoeye::JsonValue(profile.version));
    root.Set("id", videoeye::JsonValue(profile.id));
    root.Set("name", videoeye::JsonValue(profile.name));
    root.Set("description", videoeye::JsonValue(profile.description));
    root.Set("analysis_depth", videoeye::JsonValue(std::string(ToString(profile.depth))));

    videoeye::JsonValue rules = videoeye::JsonValue::MakeObject();
    for (const auto& item : profile.overrides) {
        videoeye::JsonValue entry = videoeye::JsonValue::MakeObject();
        if (item.has_enabled)
            entry.Set("enabled", videoeye::JsonValue(item.enabled));
        if (item.has_threshold)
            entry.Set("threshold", videoeye::JsonValue(item.threshold));
        if (item.has_severity) {
            entry.Set("severity", videoeye::JsonValue(ToStableString(item.severity)));
        }
        if (item.has_advisory) {
            entry.Set("advisory", videoeye::JsonValue(item.advisory));
        }
        rules.Set(item.id, entry);
    }
    root.Set("rules", rules);

    return pretty ? root.ToPrettyString(2) + "\n" : root.ToString();
}

bool ParseQcProfileJson(const std::string& json, QcProfile& out, std::string& error) {
    videoeye::JsonValue root;
    if (!videoeye::JsonParse(json, root, &error)) {
        error = "JSON 解析失败: " + error;
        return false;
    }
    if (!root.IsObject()) {
        error = "模板根节点必须是对象";
        return false;
    }

    QcProfile profile;
    const int version = root.Find("version") != nullptr ? root.Find("version")->IntValueOr(1) : 1;
    if (version != 1) {
        error = "不支持的模板版本: " + std::to_string(version);
        return false;
    }
    profile.version = version;
    profile.id = root.Find("id") != nullptr ? root.Find("id")->StringValueOr("") : "";
    profile.name = root.Find("name") != nullptr ? root.Find("name")->StringValueOr("") : "";
    profile.description = root.Find("description") != nullptr ? root.Find("description")->StringValueOr("") : "";

    if (const videoeye::JsonValue* depth = root.Find("analysis_depth")) {
        if (!ParseQcAnalysisDepth(depth->StringValueOr(""), profile.depth)) {
            error = "analysis_depth 只能取 fast / standard / deep，实际为 " + depth->StringValueOr("");
            return false;
        }
    }

    if (const videoeye::JsonValue* rules = root.Find("rules")) {
        if (!rules->IsObject()) {
            error = "rules 必须是对象";
            return false;
        }
        const auto& keys = rules->MemberKeys();
        const auto& values = rules->MemberValues();
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const videoeye::JsonValue& entry = values[i];
            if (!entry.IsObject()) {
                error = "规则 " + keys[i] + " 的覆盖项必须是对象";
                return false;
            }
            QcRuleOverride item;
            item.id = keys[i];
            if (const videoeye::JsonValue* enabled = entry.Find("enabled")) {
                item.has_enabled = enabled->IsBool();
                item.enabled = enabled->BoolValueOr(true);
            }
            if (const videoeye::JsonValue* threshold = entry.Find("threshold")) {
                item.has_threshold = threshold->IsNumber();
                item.threshold = threshold->NumberValueOr(0.0);
            }
            if (const videoeye::JsonValue* severity = entry.Find("severity")) {
                if (!ParseIssueSeverity(severity->StringValueOr(""), item.severity)) {
                    error = "规则 " + keys[i] + " 的 severity 无法识别: " + severity->StringValueOr("");
                    return false;
                }
                item.has_severity = true;
            }
            if (const videoeye::JsonValue* advisory = entry.Find("advisory")) {
                item.has_advisory = advisory->IsBool();
                item.advisory = advisory->BoolValueOr(true);
            }
            profile.overrides.push_back(item);
        }
    }

    if (profile.id.empty()) {
        error = "模板缺少 id";
        return false;
    }

    out = std::move(profile);
    return true;
}

bool SaveQcProfileToFile(const std::string& path, const QcProfile& profile) {
    std::ofstream file(ToNativePath(path), std::ios::binary);
    if (!file.is_open())
        return false;
    file << SerializeQcProfile(profile, true);
    return file.good();
}

bool LoadQcProfileFromFile(const std::string& path, QcProfile& out, std::string& error) {
    std::ifstream file(ToNativePath(path), std::ios::binary);
    if (!file.is_open()) {
        error = "无法打开模板文件: " + path;
        return false;
    }
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return ParseQcProfileJson(json, out, error);
}

std::vector<model::QcRule> BuildRulesForProfile(const QcProfile& profile) {
    std::vector<model::QcRule> rules = DefaultQcRules();
    ApplyProfileOverrides(profile, rules);
    return rules;
}

void ApplyProfileOverrides(const QcProfile& profile, std::vector<model::QcRule>& rules) {
    for (const auto& item : profile.overrides) {
        model::QcRule* rule = model::FindQcRule(rules, item.id);
        if (rule == nullptr)
            continue; // 未知 id 由 UnknownRuleIds 单独报告
        if (item.has_enabled)
            rule->enabled = item.enabled;
        if (item.has_threshold)
            rule->threshold = item.threshold;
        if (item.has_severity)
            rule->severity = item.severity;
        if (item.has_advisory)
            rule->advisory = item.advisory;
    }
}

std::vector<std::string> UnknownRuleIds(const QcProfile& profile) {
    const std::vector<model::QcRule> defaults = DefaultQcRules();
    std::vector<std::string> unknown;
    for (const auto& item : profile.overrides) {
        if (model::FindQcRule(defaults, item.id) == nullptr)
            unknown.push_back(item.id);
    }
    return unknown;
}

} // namespace qc
} // namespace videoeye
