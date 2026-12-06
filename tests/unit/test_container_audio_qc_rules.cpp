// 纯音频容器 QC 规则（container.wav.* / flac.* / mpeg_audio.* / aiff.* / caf.*）单元测试
//
// 与 test_container_legacy_qc_rules.cpp 同构：样本一律手工构造
// AnalysisResult::container_diagnostics，规则只读这份摘要，不读文件。
//
// 每个格式一组「健康 → 无问题」「缺陷 → 对应规则命中」「未分析 → 全静默」。

#include <gtest/gtest.h>

#include <string>

#include "core/domain/model/AnalysisResult.h"
#include "core/domain/model/QcReport.h"
#include "core/qc/QcRuleEngine.h"

namespace {

using namespace videoeye;
using videoeye::qc::QcRuleEngine;

bool HasIssue(const model::QcReport& report, const std::string& rule_id) {
    for (const auto& issue : report.issues) {
        if (issue.rule_id == rule_id)
            return true;
    }
    return false;
}

bool HasAnyAudioIssue(const model::QcReport& report) {
    static const char* kPrefixes[] = {"container.wav.", "container.flac.", "container.mpeg_audio.", "container.aiff.",
                                      "container.caf."};
    for (const auto& issue : report.issues) {
        for (const char* prefix : kPrefixes) {
            if (issue.rule_id.rfind(prefix, 0) == 0)
                return true;
        }
    }
    return false;
}

model::AnalysisResult MakeResult(const std::string& format, const std::string& ext) {
    model::AnalysisResult result;
    result.file_path = "clip." + ext;
    result.file_extension = ext;
    result.container_format = format;
    result.duration_seconds = 60.0;
    return result;
}

model::WavDiagnostics HealthyWav() {
    model::WavDiagnostics wav;
    wav.analyzed = true;
    wav.scan_complete = true;
    wav.file_size = 176444;
    wav.has_fmt = true;
    wav.has_data = true;
    wav.fmt_valid = true;
    wav.audio_format = 1;
    wav.channels = 1;
    wav.sample_rate = 44100;
    wav.bits_per_sample = 16;
    wav.block_align = 2;
    wav.data_bytes = 176400;
    return wav;
}

model::FlacDiagnostics HealthyFlac() {
    model::FlacDiagnostics flac;
    flac.analyzed = true;
    flac.scan_complete = true;
    flac.has_streaminfo = true;
    flac.sample_rate = 44100;
    flac.channels = 2;
    flac.bits_per_sample = 16;
    flac.min_block = 4096;
    flac.max_block = 4096;
    flac.total_samples = 44100;
    flac.streaminfo_md5_zero = false;
    return flac;
}

model::MpegAudioDiagnostics HealthyMpegAudio() {
    model::MpegAudioDiagnostics audio;
    audio.analyzed = true;
    audio.scan_complete = true;
    audio.frames = 100;
    audio.audio_bytes = 40000;
    audio.sample_rate = 44100;
    audio.channels = 2;
    audio.bitrate_kbps = 128;
    audio.mpeg_version = 1;
    audio.layer = 3;
    audio.vbr_header = true;
    audio.vbr_declared_frames = 100;
    return audio;
}

model::AiffDiagnostics HealthyAiff() {
    model::AiffDiagnostics aiff;
    aiff.analyzed = true;
    aiff.scan_complete = true;
    aiff.has_comm = true;
    aiff.has_ssnd = true;
    aiff.comm_valid = true;
    aiff.channels = 2;
    aiff.sample_frames = 44100;
    aiff.bits_per_sample = 16;
    aiff.sample_rate = 44100.0;
    aiff.sound_bytes = 176400;
    return aiff;
}

model::CafDiagnostics HealthyCaf() {
    model::CafDiagnostics caf;
    caf.analyzed = true;
    caf.scan_complete = true;
    caf.has_desc = true;
    caf.has_data = true;
    caf.desc_valid = true;
    caf.sample_rate = 44100.0;
    caf.channels = 2;
    caf.bits_per_channel = 16;
    caf.bytes_per_packet = 4;
    caf.frames_per_packet = 1;
    caf.data_bytes = 176400;
    return caf;
}

} // namespace

// ---------------- WAV ----------------

TEST(AudioContainerQcRulesTest, HealthyWavProducesNoIssues) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    result.container_diagnostics.wav = HealthyWav();
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}

TEST(AudioContainerQcRulesTest, WavReportsStructuralDefects) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    model::WavDiagnostics wav = HealthyWav();
    wav.riff_size_exceeds_file = true;
    wav.fmt_valid = false;
    wav.block_align = 4;
    wav.data_bytes = 176402; // 不是 4 的倍数
    wav.truncated_chunks = 2;
    result.container_diagnostics.wav = wav;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.wav.riff_size_exceeds_file"));
    EXPECT_TRUE(HasIssue(report, "container.wav.invalid_fmt"));
    EXPECT_TRUE(HasIssue(report, "container.wav.data_not_block_aligned"));
    EXPECT_TRUE(HasIssue(report, "container.wav.truncated_chunks"));
}

TEST(AudioContainerQcRulesTest, WavMissingBlocksAreCritical) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    model::WavDiagnostics wav = HealthyWav();
    wav.has_fmt = false;
    wav.has_data = false;
    wav.data_bytes = 0;
    wav.fmt_valid = false;
    result.container_diagnostics.wav = wav;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.wav.missing_fmt"));
    EXPECT_TRUE(HasIssue(report, "container.wav.missing_data"));
}

TEST(AudioContainerQcRulesTest, WavRf64WithoutDs64) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    model::WavDiagnostics wav = HealthyWav();
    wav.is_rf64 = true;
    wav.has_ds64 = false;
    result.container_diagnostics.wav = wav;
    EXPECT_TRUE(HasIssue(QcRuleEngine().Evaluate(result), "container.wav.rf64_missing_ds64"));
}

TEST(AudioContainerQcRulesTest, WavScanIncompleteIsInfoOnly) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    model::WavDiagnostics wav = HealthyWav();
    wav.scan_complete = false;
    result.container_diagnostics.wav = wav;
    EXPECT_TRUE(HasIssue(QcRuleEngine().Evaluate(result), "container.wav.scan_incomplete"));
}

// ---------------- FLAC ----------------

TEST(AudioContainerQcRulesTest, HealthyFlacProducesNoIssues) {
    model::AnalysisResult result = MakeResult("flac", "flac");
    result.container_diagnostics.flac = HealthyFlac();
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}

TEST(AudioContainerQcRulesTest, FlacReportsMetadataDefects) {
    model::AnalysisResult result = MakeResult("flac", "flac");
    model::FlacDiagnostics flac = HealthyFlac();
    flac.truncated = true;
    flac.streaminfo_md5_zero = true;
    flac.min_block = 8192;
    flac.max_block = 4096; // min > max
    flac.total_samples = 0;
    flac.scan_complete = false;
    result.container_diagnostics.flac = flac;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.flac.metadata_truncated"));
    EXPECT_TRUE(HasIssue(report, "container.flac.md5_missing"));
    EXPECT_TRUE(HasIssue(report, "container.flac.block_size_invalid"));
    EXPECT_TRUE(HasIssue(report, "container.flac.total_samples_zero"));
    EXPECT_TRUE(HasIssue(report, "container.flac.scan_incomplete"));
}

// ---------------- MPEG Audio ----------------

TEST(AudioContainerQcRulesTest, HealthyMpegAudioProducesNoIssues) {
    model::AnalysisResult result = MakeResult("mp3", "mp3");
    result.container_diagnostics.mpeg_audio = HealthyMpegAudio();
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}

TEST(AudioContainerQcRulesTest, MpegAudioReportsFrameSequenceDefects) {
    model::AnalysisResult result = MakeResult("mp3", "mp3");
    model::MpegAudioDiagnostics audio = HealthyMpegAudio();
    audio.resyncs = 3;
    audio.truncated = true;
    audio.leading_bytes = 12;
    audio.frames = 90; // VBR 头声明 100
    audio.scan_complete = false;
    result.container_diagnostics.mpeg_audio = audio;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.mpeg_audio.resyncs"));
    EXPECT_TRUE(HasIssue(report, "container.mpeg_audio.truncated_frame"));
    EXPECT_TRUE(HasIssue(report, "container.mpeg_audio.leading_junk"));
    EXPECT_TRUE(HasIssue(report, "container.mpeg_audio.scan_incomplete"));
}

TEST(AudioContainerQcRulesTest, MpegAudioVbrMismatchNeedsCompleteScan) {
    {
        model::AnalysisResult result = MakeResult("mp3", "mp3");
        model::MpegAudioDiagnostics audio = HealthyMpegAudio();
        audio.frames = 90;
        result.container_diagnostics.mpeg_audio = audio;
        EXPECT_TRUE(HasIssue(QcRuleEngine().Evaluate(result), "container.mpeg_audio.vbr_frame_count_mismatch"));
    }
    {
        // 扫描不完整时不做对账（帧数只代表已扫描窗口）
        model::AnalysisResult result = MakeResult("mp3", "mp3");
        model::MpegAudioDiagnostics audio = HealthyMpegAudio();
        audio.frames = 90;
        audio.scan_complete = false;
        result.container_diagnostics.mpeg_audio = audio;
        EXPECT_FALSE(HasIssue(QcRuleEngine().Evaluate(result), "container.mpeg_audio.vbr_frame_count_mismatch"));
    }
    {
        // 差 1 帧属于编码器边界写法
        model::AnalysisResult result = MakeResult("mp3", "mp3");
        model::MpegAudioDiagnostics audio = HealthyMpegAudio();
        audio.frames = 99;
        result.container_diagnostics.mpeg_audio = audio;
        EXPECT_FALSE(HasIssue(QcRuleEngine().Evaluate(result), "container.mpeg_audio.vbr_frame_count_mismatch"));
    }
}

// ---------------- AIFF ----------------

TEST(AudioContainerQcRulesTest, HealthyAiffProducesNoIssues) {
    model::AnalysisResult result = MakeResult("aiff", "aiff");
    result.container_diagnostics.aiff = HealthyAiff();
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}

TEST(AudioContainerQcRulesTest, AiffReportsStructuralDefects) {
    model::AnalysisResult result = MakeResult("aiff", "aiff");
    model::AiffDiagnostics aiff = HealthyAiff();
    aiff.has_ssnd = false;
    aiff.comm_valid = false;
    aiff.truncated_chunks = 1;
    aiff.scan_complete = false;
    result.container_diagnostics.aiff = aiff;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.aiff.missing_ssnd"));
    EXPECT_TRUE(HasIssue(report, "container.aiff.invalid_comm"));
    EXPECT_TRUE(HasIssue(report, "container.aiff.truncated_chunks"));
    EXPECT_TRUE(HasIssue(report, "container.aiff.scan_incomplete"));
}

TEST(AudioContainerQcRulesTest, AiffMissingCommIsCritical) {
    model::AnalysisResult result = MakeResult("aiff", "aiff");
    model::AiffDiagnostics aiff = HealthyAiff();
    aiff.has_comm = false;
    aiff.comm_valid = false;
    result.container_diagnostics.aiff = aiff;
    EXPECT_TRUE(HasIssue(QcRuleEngine().Evaluate(result), "container.aiff.missing_comm"));
}

// ---------------- CAF ----------------

TEST(AudioContainerQcRulesTest, HealthyCafProducesNoIssues) {
    model::AnalysisResult result = MakeResult("caf", "caf");
    result.container_diagnostics.caf = HealthyCaf();
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}

TEST(AudioContainerQcRulesTest, CafReportsStructuralDefects) {
    model::AnalysisResult result = MakeResult("caf", "caf");
    model::CafDiagnostics caf = HealthyCaf();
    caf.has_data = false;
    caf.desc_valid = false;
    caf.bytes_per_packet = 4;
    caf.data_bytes = 176401; // 不是 4 的倍数
    caf.truncated_chunks = 2;
    caf.scan_complete = false;
    result.container_diagnostics.caf = caf;

    const model::QcReport report = QcRuleEngine().Evaluate(result);
    EXPECT_TRUE(HasIssue(report, "container.caf.missing_data"));
    EXPECT_TRUE(HasIssue(report, "container.caf.invalid_desc"));
    EXPECT_TRUE(HasIssue(report, "container.caf.truncated_chunks"));
    EXPECT_TRUE(HasIssue(report, "container.caf.scan_incomplete"));
}

TEST(AudioContainerQcRulesTest, CafMissingDescIsCritical) {
    model::AnalysisResult result = MakeResult("caf", "caf");
    model::CafDiagnostics caf = HealthyCaf();
    caf.has_desc = false;
    caf.desc_valid = false;
    result.container_diagnostics.caf = caf;
    EXPECT_TRUE(HasIssue(QcRuleEngine().Evaluate(result), "container.caf.missing_desc"));
}

// ---------------- 共同契约 ----------------

TEST(AudioContainerQcRulesTest, UnanalyzedAudioProducesNoIssues) {
    model::AnalysisResult result = MakeResult("wav", "wav");
    result.container_diagnostics.wav = model::WavDiagnostics{};
    result.container_diagnostics.flac = model::FlacDiagnostics{};
    result.container_diagnostics.mpeg_audio = model::MpegAudioDiagnostics{};
    result.container_diagnostics.aiff = model::AiffDiagnostics{};
    result.container_diagnostics.caf = model::CafDiagnostics{};
    EXPECT_FALSE(HasAnyAudioIssue(QcRuleEngine().Evaluate(result)));
}
