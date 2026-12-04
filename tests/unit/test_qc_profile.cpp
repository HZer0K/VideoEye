#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/QcRule.h"
#include "core/qc/QcProfile.h"
#include "core/qc/QcProfileMapper.h"
#include "core/qc/QcRuleEngine.h"

using videoeye::model::ComputeQcScore;
using videoeye::qc::BuildRulesForProfile;
using videoeye::qc::BuiltinQcProfiles;
using videoeye::qc::FindBuiltinQcProfile;
using videoeye::qc::LoadQcProfileFromFile;
using videoeye::qc::OptionsForDepth;
using videoeye::qc::ParseQcProfileJson;
using videoeye::qc::QcAnalysisDepth;
using videoeye::qc::QcProfile;
using videoeye::qc::SaveQcProfileToFile;
using videoeye::qc::SerializeQcProfile;
using videoeye::qc::UnknownRuleIds;

namespace {
TEST(QcProfileTest, BuiltinsArePresent) {
    const auto profiles = BuiltinQcProfiles();
    // 12.4 要求的 5 个内置模板
    ASSERT_EQ(profiles.size(), 5u);

    std::vector<std::string> ids;
    for (const auto& p : profiles)
        ids.push_back(p.id);
    EXPECT_EQ(ids[0], "general");
    EXPECT_EQ(ids[1], "broadcast");
    EXPECT_EQ(ids[2], "hls-vod");
    EXPECT_EQ(ids[3], "short-video");
    EXPECT_EQ(ids[4], "archive-master");
}

TEST(QcProfileTest, BuiltinIdsResolve) {
    for (const auto& p : BuiltinQcProfiles()) {
        const QcProfile* found = FindBuiltinQcProfile(p.id);
        ASSERT_TRUE(found != nullptr) << p.id;
        EXPECT_EQ(found->name, p.name);
        EXPECT_FALSE(found->name.empty());
    }
    EXPECT_TRUE(FindBuiltinQcProfile("does-not-exist") == nullptr);

    // 非通用的内置模板必须带非空覆盖项（通用模板按设计是空覆盖项，沿用默认规则）
    const QcProfile* broadcast = FindBuiltinQcProfile("broadcast");
    ASSERT_TRUE(broadcast != nullptr);
    EXPECT_FALSE(broadcast->overrides.empty());
}

TEST(QcProfileTest, RoundTripSerialization) {
    QcProfile profile = BuiltinQcProfiles()[2]; // hls-vod
    const std::string json = SerializeQcProfile(profile, /*pretty=*/true);

    QcProfile reparsed;
    std::string err;
    ASSERT_TRUE(ParseQcProfileJson(json, reparsed, err)) << err;
    EXPECT_EQ(reparsed.id, profile.id);
    EXPECT_EQ(reparsed.name, profile.name);
    EXPECT_EQ(reparsed.depth, profile.depth);
    EXPECT_EQ(reparsed.overrides.size(), profile.overrides.size());
}

TEST(QcProfileTest, OverrideApplyChangesThreshold) {
    QcProfile profile = BuiltinQcProfiles()[1]; // broadcast：确实带 video.gop.max_seconds 覆盖项
    // 改一个 gop 规则的阈值，确认序列化后能区分"已覆盖"与"未覆盖"
    bool found = false;
    for (auto& o : profile.overrides) {
        if (o.id == "video.gop.max_seconds") {
            o.has_enabled = true;
            o.enabled = true;
            o.has_threshold = true;
            o.threshold = 12.0; // 与默认不同
            found = true;
            break;
        }
    }
    ASSERT_TRUE(found) << "内置模板应含 video.gop.max_seconds 规则";

    const std::string json = SerializeQcProfile(profile);
    QcProfile reparsed;
    std::string err;
    ASSERT_TRUE(ParseQcProfileJson(json, reparsed, err)) << err;
    bool ok = false;
    for (const auto& o : reparsed.overrides) {
        if (o.id == "video.gop.max_seconds") {
            EXPECT_TRUE(o.has_threshold);
            EXPECT_NEAR(o.threshold, 12.0, 1e-9);
            ok = true;
        }
    }
    EXPECT_TRUE(ok);
}

// 通用模板把"取决于分发用途"的判据降为只提示：响度目标 / 真峰值 / 是否需要音轨。
// 它们没有通用正确答案（广播 -23、短视频 -14、手机拍摄 -16 都合格），当扣分项会把
// 正常消费级素材整批判成不通过 —— 语料 150 个合法样本里这三项命中 129 条。
TEST(QcProfileTest, GeneralProfileMarksPurposeDependentRulesAsAdvisory) {
    const QcProfile* general = FindBuiltinQcProfile("general");
    ASSERT_NE(general, nullptr);
    const std::vector<videoeye::model::QcRule> rules = BuildRulesForProfile(*general);

    const char* const expected[] = {"audio.loudness.target_high", "audio.loudness.target_low", "audio.true_peak",
                                    "container.missing_audio", "container.missing_video"};
    for (const char* id : expected) {
        const videoeye::model::QcRule* rule = videoeye::model::FindQcRule(rules, id);
        ASSERT_NE(rule, nullptr) << id;
        EXPECT_TRUE(rule->advisory) << id;
        // 只提示不等于不检查：规则仍然启用，问题照旧进报告。
        EXPECT_TRUE(rule->enabled) << id;
    }
    // 不相关的规则不能被一起降级（否则通用模板就没脾气了）。
    const videoeye::model::QcRule* structural = videoeye::model::FindQcRule(rules, "video.gop.max_seconds");
    ASSERT_NE(structural, nullptr);
    EXPECT_FALSE(structural->advisory);
}

// 反过来钉住：广播模板不给这三项开口子 —— 交付口径是硬的。
TEST(QcProfileTest, BroadcastProfileKeepsLoudnessScored) {
    const QcProfile* broadcast = FindBuiltinQcProfile("broadcast");
    ASSERT_NE(broadcast, nullptr);
    const std::vector<videoeye::model::QcRule> rules = BuildRulesForProfile(*broadcast);
    for (const char* id : {"audio.loudness.target_high", "audio.loudness.target_low", "audio.true_peak"}) {
        const videoeye::model::QcRule* rule = videoeye::model::FindQcRule(rules, id);
        ASSERT_NE(rule, nullptr) << id;
        EXPECT_FALSE(rule->advisory) << id;
    }
}

TEST(QcProfileTest, AdvisoryFlagSurvivesSerialization) {
    QcProfile profile = *FindBuiltinQcProfile("general");
    const std::string json = SerializeQcProfile(profile);
    QcProfile reparsed;
    std::string err;
    ASSERT_TRUE(ParseQcProfileJson(json, reparsed, err)) << err;
    bool seen = false;
    for (const auto& item : reparsed.overrides) {
        if (item.id != "audio.true_peak")
            continue;
        EXPECT_TRUE(item.has_advisory);
        EXPECT_TRUE(item.advisory);
        seen = true;
    }
    EXPECT_TRUE(seen);
}

// 端到端：模板声明的 advisory 要真的让问题"进报告但不扣分"。
// 只验 model::QcRule::advisory 字段会被引擎读到、issue 会被打标、ComputeQcScore 会跳过，
// 三段都不能断 —— 中间任何一段断了，用户看到的就是"我选了通用模板还是被判不通过"。
TEST(QcProfileTest, AdvisoryIssuesAreListedButNotScoredUnderGeneralProfile) {
    videoeye::model::AnalysisResult result;
    result.file_path = "video_only.mp4";
    result.container_format = "mov,mp4,m4a,3gp,3g2,mj2";
    result.duration_seconds = 60.0;

    const videoeye::qc::QcRuleEngine general_engine(BuildRulesForProfile(*FindBuiltinQcProfile("general")));
    const videoeye::model::QcReport general_report = general_engine.Evaluate(result);

    const videoeye::qc::QcRuleEngine default_engine;
    const videoeye::model::QcReport default_report = default_engine.Evaluate(result);

    auto find_issue = [](const videoeye::model::QcReport& report,
                         const std::string& id) -> const videoeye::model::DiagnosticIssue* {
        for (const auto& issue : report.issues) {
            if (issue.rule_id == id)
                return &issue;
        }
        return nullptr;
    };

    const videoeye::model::DiagnosticIssue* general_issue = find_issue(general_report, "container.missing_audio");
    ASSERT_NE(general_issue, nullptr) << "通用模板仍要报出缺音频，只是不扣分";
    EXPECT_TRUE(general_issue->advisory);

    const videoeye::model::DiagnosticIssue* default_issue = find_issue(default_report, "container.missing_audio");
    ASSERT_NE(default_issue, nullptr);
    EXPECT_FALSE(default_issue->advisory) << "默认规则集不该被模板的豁免污染";

    EXPECT_GT(ComputeQcScore(general_report.issues), ComputeQcScore(default_report.issues));
}

// 离线 QC 入口必须真的开启视觉画质维度。这里钉住的是"装了要接电"：
//   * 快速档保持关闭（批量初筛的成本模型不能被画面解码拖垮）；
//   * 标准 / 深度档逐帧（OfflineFull），否则抽帧覆盖率永远 <99%，
//     维度会恒为 Partial，"没检出缺陷"就没法当通过用。
TEST(QcProfileTest, OptionsForDepthWiresVisualQcIntoOfflineTiers) {
    const auto fast = OptionsForDepth(QcAnalysisDepth::Fast);
    EXPECT_FALSE(fast.analyze_visual_qc);

    for (QcAnalysisDepth depth : {QcAnalysisDepth::Standard, QcAnalysisDepth::Deep}) {
        const auto options = OptionsForDepth(depth);
        EXPECT_TRUE(options.analyze_visual_qc);
        EXPECT_EQ(options.visual_qc_options.preset, videoeye::model::VisualSamplingPreset::OfflineFull);
    }
}

TEST(QcProfileTest, UnknownRuleIdsDetected) {
    QcProfile profile = BuiltinQcProfiles()[0];
    // 注入一个不存在的规则 id
    videoeye::qc::QcRuleOverride bad;
    bad.id = "totally.made.up.rule";
    bad.has_enabled = true;
    bad.enabled = false;
    profile.overrides.push_back(bad);

    const auto unknown = UnknownRuleIds(profile);
    ASSERT_EQ(unknown.size(), 1u);
    EXPECT_EQ(unknown[0], "totally.made.up.rule");
}

TEST(QcProfileTest, FileRoundTrip) {
    QcProfile profile = BuiltinQcProfiles()[3]; // short-video
    const std::string path = std::filesystem::temp_directory_path().string() + "/videoeye_qc_profile_test.json";
    ASSERT_TRUE(SaveQcProfileToFile(path, profile));

    QcProfile loaded;
    std::string err;
    ASSERT_TRUE(LoadQcProfileFromFile(path, loaded, err)) << err;
    EXPECT_EQ(loaded.id, profile.id);
    EXPECT_EQ(loaded.overrides.size(), profile.overrides.size());

    std::error_code ec;
    std::filesystem::remove(path, ec);
}
} // namespace
