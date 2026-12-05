#include "core/domain/model/ImageDemuxer.h"
#include "core/qc/QcRuleEngineInternal.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <string>
#include <vector>

namespace videoeye {
namespace qc {
namespace detail {

namespace {

double MeanOf(const std::vector<double>& values) {
    if (values.empty())
        return 0.0;
    return std::accumulate(values.begin(), values.end(), 0.0) / static_cast<double>(values.size());
}

double StdDevOf(const std::vector<double>& values) {
    if (values.size() < 2)
        return 0.0;
    const double mean = MeanOf(values);
    double acc = 0.0;
    for (const double v : values) {
        const double d = v - mean;
        acc += d * d;
    }
    return std::sqrt(acc / static_cast<double>(values.size() - 1));
}

// 缺陷严重度 -> 问题严重度。逐级对应，不允许"统一压成规则模板里的那一档"：
// Critical 是致命缺陷（文件基本不可用），压成 Error 就再也触发不了"直接不通过"。
model::IssueSeverity MapDefectSeverity(model::VisualDefectSeverity severity) {
    switch (severity) {
    case model::VisualDefectSeverity::Critical:
        return model::IssueSeverity::Critical;
    case model::VisualDefectSeverity::Error:
        return model::IssueSeverity::Error;
    case model::VisualDefectSeverity::Warning:
        return model::IssueSeverity::Warning;
    case model::VisualDefectSeverity::Info:
        return model::IssueSeverity::Info;
    }
    return model::IssueSeverity::Info;
}

// 常见显示宽高比。DAR 判定只回答"这个比例是否离谱"，所以列表要覆盖电影/电视/
// 竖屏的主要交付比例；离最近一项的差值才是指标（见 video.aspect.dar_unusual）。
struct CommonDar {
    double value;
    const char* label;
};
constexpr CommonDar kCommonDars[] = {
    {1.0, "1:1"},         {3.0 / 4.0, "3:4"}, {4.0 / 5.0, "4:5"}, {9.0 / 16.0, "9:16"},
    {4.0 / 3.0, "4:3"},   {5.0 / 4.0, "5:4"}, {3.0 / 2.0, "3:2"}, {16.0 / 10.0, "16:10"},
    {16.0 / 9.0, "16:9"}, {1.85, "1.85:1"},   {1.9, "1.90:1"},    {2.0, "2:1"},
    {2.35, "2.35:1"},     {2.39, "2.39:1"},   {2.76, "2.76:1"},   {21.0 / 9.0, "21:9"},
};

} // namespace

// 视频与时间戳规则（video.* / timing.dts_missing）。调用方（CheckRule 前缀路由）
// 保证 rule.id 属于本类。
std::vector<model::DiagnosticIssue> CheckVideoRules(const model::QcRule& rule, const model::AnalysisResult& result,
                                                    const IssueFactory& make_issue) {
    std::vector<model::DiagnosticIssue> issues;

    // 图片没有真实帧率/时间轴：以 fps 为分母、或假定"连续帧"的规则（低 bpp、
    // 奇数分辨率要求）对静图天然不成立，按图片语义直接跳过。
    const bool image_input = model::IsImageInput(result.container_format, result.file_extension);

    // ---------- 视频解码覆盖（画质 QC 维度）----------
    //
    // 与 audio.qc.incomplete 同构：解码失败 / 应解帧数远多于实解帧数时，画面结论
    // 只能代表已解码的那一段。维度没执行（快速档把画质 QC 关掉、没有视频轨）时
    // 直接跳过 —— 不能把"没测"读成"没问题"，也不能凭空报不完整。
    if (rule.id == "video.qc.incomplete") {
        const model::DimensionStatus* dimension = result.FindDimension(model::AnalysisDimension::VisualQuality);
        if (!result.DimensionExecuted(model::AnalysisDimension::VisualQuality))
            return issues;

        const model::VisualDefectReport& visual = result.visual_qc;
        double weight = 0.0;
        std::string detail;
        if (visual.decode.packets_failed > 0 || visual.decode.frames_failed > 0) {
            weight += static_cast<double>(visual.decode.packets_failed + visual.decode.frames_failed);
            detail = "解码失败 " + std::to_string(visual.decode.packets_failed) + " 包 / " +
                     std::to_string(visual.decode.frames_failed) + " 帧取样失败";
            if (visual.decode.first_failure_seconds >= 0.0) {
                detail += "（首个在 " + FormatValue(visual.decode.first_failure_seconds, 2) + " s，最后在 " +
                          FormatValue(visual.decode.last_failure_seconds, 2) + " s）";
            }
        }

        if (dimension != nullptr && dimension->capability == model::AnalysisCapability::Failed) {
            if (weight <= 0.0)
                weight = 1.0;
            detail = dimension->failure_reason.empty() ? "视频解码没有产出可用帧" : dimension->failure_reason;
        } else if (dimension != nullptr && dimension->has_coverage && dimension->units_total > 0) {
            const int64_t decoded = visual.total_frames;
            const double decoded_ratio = static_cast<double>(decoded) / static_cast<double>(dimension->units_total);
            // 与 AnalysisResultAssembler 的 kUnexplainedDeficit 同一口径：一成以内的
            // 缺口可以用「容器时长比视频轨长 / 标称帧率取整」解释，超过就不是估算误差。
            constexpr double kUnexplainedDeficit = 0.10;
            if (decoded_ratio < 1.0 - kUnexplainedDeficit) {
                weight += 1.0;
                if (!detail.empty())
                    detail += "；";
                detail += "按视频时长与帧率应解 " + std::to_string(dimension->units_total) + " 帧，实际解出 " +
                          std::to_string(decoded) + " 帧（缺口 " + FormatValue((1.0 - decoded_ratio) * 100.0, 1) +
                          "%）";
            }
        }

        if (Triggered(rule, weight)) {
            issues.push_back(make_issue(weight, detail + "。画面结论只代表已解码的时间段。", model::TimeRange::Global(),
                                        result.primary_video_stream_index));
        }
        return issues;
    }

    // ---------- 码流封装自洽（avcC/hvcC 的 NAL 长度前缀宽度）----------
    if (rule.id == "video.bitstream.nal_length_mismatch") {
        const model::SliceSeiSummary& slice = result.bitstream_analysis.slice_sei;
        if (!slice.analyzed || slice.nal_length_mismatch_packets <= 0)
            return issues;
        std::string detail = "avcC/hvcC 声明的 NAL 长度前缀为 " + std::to_string(slice.declared_nal_length_size) +
                             " 字节，但有 " + std::to_string(slice.nal_length_mismatch_packets) +
                             " 个媒体包按该宽度切不出 NAL";
        if (slice.detected_nal_length_size > 0) {
            detail += "（实际链在 " + std::to_string(slice.detected_nal_length_size) + " 字节宽度下自洽）";
        }
        issues.push_back(make_issue(static_cast<double>(slice.nal_length_mismatch_packets), detail + "。",
                                    model::TimeRange::Global(), result.primary_video_stream_index));
        return issues;
    }

    // ---------- 显示宽高比（SAR / DAR）----------
    if (rule.id == "video.aspect.sar_unusual" || rule.id == "video.aspect.dar_unusual") {
        const model::StreamDigest* video = result.FirstVideoStream();
        // 图片的 SAR 没有容器语义；SAR 未标注（0/0）时没有判定依据，不猜。
        if (image_input || video == nullptr || video->width <= 0 || video->height <= 0 ||
            video->sample_aspect_ratio_num <= 0 || video->sample_aspect_ratio_den <= 0)
            return issues;
        const double sar =
            static_cast<double>(video->sample_aspect_ratio_num) / static_cast<double>(video->sample_aspect_ratio_den);
        if (rule.id == "video.aspect.sar_unusual") {
            const double factor = std::max(sar, 1.0 / sar);
            if (Triggered(rule, factor)) {
                issues.push_back(make_issue(factor,
                                            "像素宽高比为 " + std::to_string(video->sample_aspect_ratio_num) + ":" +
                                                std::to_string(video->sample_aspect_ratio_den) + "（偏离方形的倍数 " +
                                                FormatValue(factor, 2) + "，阈值 " + ThresholdText(rule) + "）。",
                                            model::TimeRange::Global(), video->index));
            }
            return issues;
        }

        // DAR = 宽 / 高 × SAR。方形像素下的特殊画面比例（如 1920x800 的 2.4:1）
        // 是创作选择，不是元数据错误 —— 只有 SAR 明确非方形时才判定 DAR 是否离谱。
        if (std::fabs(sar - 1.0) < 1e-6)
            return issues;
        const double dar = sar * static_cast<double>(video->width) / static_cast<double>(video->height);
        const CommonDar* nearest = nullptr;
        double deviation = 1e30;
        for (const CommonDar& candidate : kCommonDars) {
            const double d = std::fabs(dar - candidate.value);
            if (d < deviation) {
                deviation = d;
                nearest = &candidate;
            }
        }
        if (nearest != nullptr && Triggered(rule, deviation)) {
            issues.push_back(make_issue(
                deviation,
                "显示宽高比为 " + FormatValue(dar, 3) + "（" + std::to_string(video->width) + "x" +
                    std::to_string(video->height) + "，SAR " + std::to_string(video->sample_aspect_ratio_num) + ":" +
                    std::to_string(video->sample_aspect_ratio_den) + "），最接近的常见比例是 " + nearest->label +
                    "，偏差 " + FormatValue(deviation, 3) + "（阈值 " + ThresholdText(rule) + "）。",
                model::TimeRange::Global(), video->index));
        }
        return issues;
    }

    // ---------- 码率 ----------
    if (rule.id == "video.bitrate.peak_ratio") {
        const auto& series =
            result.video_bitrate_kbps.IsEmpty() ? result.total_bitrate_kbps : result.video_bitrate_kbps;
        if (series.Size() >= 2) {
            const double ratio = series.PeakToMeanRatio();
            if (Triggered(rule, ratio)) {
                issues.push_back(make_issue(ratio, "峰值/均值码率比为 " + FormatValue(ratio) + "（峰值 " +
                                                       FormatValue(series.Max(), 0) + " kbps，均值 " +
                                                       FormatValue(series.Mean(), 0) + " kbps，阈值 " +
                                                       ThresholdText(rule) + "）。"));
            }
        }
        return issues;
    }
    if (rule.id == "video.bitrate.low_bpp") {
        const model::StreamDigest* video = result.FirstVideoStream();
        // 静图的 fps 是解复用器填的占位值（常见 25），bpp 算出来必然极低 ——
        // 那是"图片只有一帧"的必然结果，不是码率缺陷。
        if (!image_input && video && video->width > 0 && video->height > 0) {
            double fps = video->avg_fps;
            if (fps <= 0.0)
                fps = result.video_fps.Mean();
            if (fps > 0.0) {
                const double bpp = static_cast<double>(video->bitrate_bps) /
                                   (static_cast<double>(video->width) * static_cast<double>(video->height) * fps);
                if (Triggered(rule, bpp)) {
                    issues.push_back(make_issue(bpp,
                                                "每像素每帧比特数为 " + FormatValue(bpp, 4) + "（码率 " +
                                                    FormatValue(video->bitrate_bps / 1000.0, 0) + " kbps，" +
                                                    std::to_string(video->width) + "x" + std::to_string(video->height) +
                                                    "@" + FormatValue(fps, 2) + "fps，阈值 " + ThresholdText(rule) +
                                                    "）。",
                                                model::TimeRange::Global(), video->index));
                }
            }
        }
        return issues;
    }

    // ---------- GOP ----------
    if (rule.id == "video.gop.max_seconds") {
        if (result.max_gop_interval_seconds > 0.0 && Triggered(rule, result.max_gop_interval_seconds)) {
            issues.push_back(make_issue(result.max_gop_interval_seconds,
                                        "最长关键帧间隔 " + FormatValue(result.max_gop_interval_seconds, 2) + " 秒（" +
                                            std::to_string(result.max_gop_frames) + " 帧，阈值 " + ThresholdText(rule) +
                                            "）。"));
        }
        return issues;
    }
    if (rule.id == "video.gop.irregular") {
        if (result.gop_intervals_seconds.size() >= 3) {
            const double mean = MeanOf(result.gop_intervals_seconds);
            const double stddev = StdDevOf(result.gop_intervals_seconds);
            const double ratio = (mean > 0.0) ? (stddev / mean) : 0.0;
            if (Triggered(rule, ratio)) {
                issues.push_back(make_issue(ratio, "关键帧间隔标准差/均值为 " + FormatValue(ratio) + "（均值 " +
                                                       FormatValue(mean, 2) + " 秒，标准差 " + FormatValue(stddev, 2) +
                                                       " 秒，阈值 " + ThresholdText(rule) + "）。"));
            }
        }
        return issues;
    }

    // ---------- 码率与 GOP 深度分析（BitrateGopAnalyzer）----------
    // 这些规则逐条展开 anomalies，让诊断表能直接给出时间区间并支持"跳转"。
    if (rule.id == "video.gop.long_count" || rule.id == "video.gop.scene_without_keyframe" ||
        rule.id == "video.gop.sparse_keyframes" || rule.id == "video.bitrate.peak_overshoot" ||
        rule.id == "video.frame.oversized" || rule.id == "video.frame.oversized_i") {
        using AnomalyType = model::BitrateAnomalyType;
        const AnomalyType type = (rule.id == "video.gop.long_count") ? AnomalyType::LongGop
                                 : (rule.id == "video.gop.scene_without_keyframe")
                                     ? AnomalyType::SceneChangeWithoutKeyframe
                                 : (rule.id == "video.gop.sparse_keyframes")   ? AnomalyType::SparseKeyframes
                                 : (rule.id == "video.bitrate.peak_overshoot") ? AnomalyType::PeakOvershoot
                                 : (rule.id == "video.frame.oversized")        ? AnomalyType::OversizedFrame
                                                                               : AnomalyType::OversizedIFrame;

        auto anomalies = result.bitrate_gop.AnomaliesOf(type);
        if (!anomalies.empty()) {
            // 单条规则最多展开 50 条，避免长视频把诊断表刷爆
            constexpr size_t kMaxExpanded = 50;
            const size_t count = std::min(anomalies.size(), kMaxExpanded);
            for (size_t i = 0; i < count; ++i) {
                const model::BitrateAnomaly& a = *anomalies[i];
                issues.push_back(
                    make_issue(a.value, a.detail, model::TimeRange::Between(a.start_seconds, a.end_seconds), -1, 1));
            }
            if (anomalies.size() > count) {
                issues.push_back(make_issue(static_cast<double>(anomalies.size()),
                                            "另有 " + std::to_string(anomalies.size() - count) + " 条「" + rule.name +
                                                "」未展开，完整列表见「码率与 GOP」页。"));
            }
        }
        return issues;
    }

    // ---------- 视频 ----------
    if (rule.id == "video.fps.unstable") {
        if (result.video_fps.Size() >= 3) {
            const double stddev = result.video_fps.StdDev();
            if (Triggered(rule, stddev)) {
                issues.push_back(make_issue(stddev, "逐秒视频包率标准差为 " + FormatValue(stddev, 2) +
                                                        " pkt/s（按主视频轨的包数估算，均值 " +
                                                        FormatValue(result.video_fps.Mean(), 2) + " pkt/s，最低 " +
                                                        FormatValue(result.video_fps.Min(), 2) + " pkt/s，阈值 " +
                                                        ThresholdText(rule) + "）。"));
            }
        }
        return issues;
    }
    if (rule.id == "video.resolution.odd") {
        const model::StreamDigest* video = result.FirstVideoStream();
        // "偶数边"是编码器/播放链路的兼容性要求，图片没有这层约束：
        // 321x241 的截图是合法输入，不该被扣分。
        if (!image_input && video && (video->width % 2 != 0 || video->height % 2 != 0)) {
            issues.push_back(make_issue(1.0,
                                        "分辨率为 " + std::to_string(video->width) + "x" +
                                            std::to_string(video->height) + "，存在奇数边。",
                                        model::TimeRange::Global(), video->index));
        }
        return issues;
    }

    // ---------- 时间戳（PTS 非单调 / 时间戳跳变已由 TimelineAnalyzer 统一产出，并入诊断报告） ----------
    if (rule.id == "timing.dts_missing") {
        if (result.total_packets > 0) {
            const double ratio =
                100.0 * static_cast<double>(result.packets_missing_dts) / static_cast<double>(result.total_packets);
            if (Triggered(rule, ratio)) {
                issues.push_back(make_issue(ratio, "缺失 DTS 的包占比 " + FormatValue(ratio, 2) + "%（" +
                                                       std::to_string(result.packets_missing_dts) + "/" +
                                                       std::to_string(result.total_packets) + "，阈值 " +
                                                       ThresholdText(rule) + "）。"));
            }
        }
        return issues;
    }
    // 时间戳跳变（gap）已由 TimelineAnalyzer 统一产出，不再重复规则。

    // ---------- 视觉画质 QC（无参考全文件画面体检）----------
    //
    // 前提是**维度真的执行过**：画质 QC 默认关闭，没跑时 result.visual_qc 是一份空报告。
    // 那种情况下返回空问题是对的（不能凭空报缺陷），但也不能因此把"没测"读成"没问题"
    // —— 这件事由 dimensions 表里的 executed=false 说明，规则不负责。
    if (rule.id == "visual.review") {
        if (!result.DimensionExecuted(model::AnalysisDimension::VisualQuality))
            return issues;
        // 只汇总"够得上 Warning 的待复核项"：Info 一级（黑边、短暂模糊）是正常呈现，
        // 列进待复核只会制造噪音。
        std::vector<const model::VisualDefect*> review;
        for (const model::VisualDefect& defect : result.visual_qc.defects) {
            if (defect.review_only &&
                static_cast<int>(defect.severity) >= static_cast<int>(model::VisualDefectSeverity::Warning))
                review.push_back(&defect);
        }
        if (review.empty())
            return issues;
        constexpr std::size_t kMaxExpanded = 50;
        const std::size_t count = std::min(review.size(), kMaxExpanded);
        for (std::size_t i = 0; i < count; ++i) {
            const model::VisualDefect& defect = *review[i];
            model::DiagnosticIssue issue =
                make_issue(1.0,
                           std::string(model::ToString(defect.type)) + "（待复核）：" +
                               (defect.description.empty() ? std::string("未提供说明") : defect.description) + "（" +
                               FormatValue(defect.start_seconds, 2) + "–" + FormatValue(defect.end_seconds, 2) + " s）",
                           model::TimeRange::Between(defect.start_seconds, defect.end_seconds),
                           result.primary_video_stream_index, 1);
            // 不计分：待复核不能靠"每条 1 分"把合法素材压成警告。
            issue.advisory = true;
            issues.push_back(std::move(issue));
        }
        return issues;
    }

    if (rule.id == "visual.defects" || rule.id == "visual.defects_severe") {
        if (!result.DimensionExecuted(model::AnalysisDimension::VisualQuality))
            return issues;
        const bool severe_only = (rule.id == "visual.defects_severe");
        // 两条规则按严重度**互斥**分段，不是包含关系：
        //   visual.defects        <- Warning（可见但不影响可用性）
        //   visual.defects_severe <- Error / Critical（无法通过人工验收）
        // 以前是 >=Warning / >=Error 的包含关系，同一段缺陷会同时生成 Warning 与
        // Error 两条问题（一段 Critical 直接扣 5+12=17 分），切段多少直接决定扣分，
        // 而原始 Critical 还被压成 Error，永远触发不了"致命项直接不通过"。
        //
        // Info 一级两条都不收：letterbox/pillarbox（每部宽银幕影片都有）和静音时段
        // 的冻结（片尾静帧/停格）都是正常呈现，算进来会让默认模板在几乎每个宽银幕
        // 文件上凭空报一条 Warning。
        //
        // review_only 同样不收：那是"待复核"线索（模糊/曝光/色偏/块效应等），
        // 实测误报率 17%~59%，收进来等于把所有素材都判成有问题；由 visual.review
        // 单独汇总，扣分与结论只看黑场与逐像素一致的重复帧。
        std::vector<const model::VisualDefect*> matched;
        for (const model::VisualDefect& defect : result.visual_qc.defects) {
            if (defect.review_only)
                continue;
            const bool hit =
                severe_only ? static_cast<int>(defect.severity) >= static_cast<int>(model::VisualDefectSeverity::Error)
                            : defect.severity == model::VisualDefectSeverity::Warning;
            if (hit)
                matched.push_back(&defect);
        }
        if (matched.empty())
            return issues;

        // 与上面几条逐条展开的规则同一口径：最多 50 条，余下的合并成一条汇总。
        constexpr std::size_t kMaxExpanded = 50;
        const std::size_t count = std::min(matched.size(), kMaxExpanded);
        for (std::size_t i = 0; i < count; ++i) {
            const model::VisualDefect& defect = *matched[i];
            std::string detail = std::string(model::ToString(defect.type)) + "：" +
                                 (defect.description.empty() ? std::string("未提供说明") : defect.description) + "（" +
                                 FormatValue(defect.start_seconds, 2) + "–" + FormatValue(defect.end_seconds, 2) +
                                 " s，持续 " + FormatValue(defect.DurationSeconds(), 2) + " s）";
            issues.push_back(
                make_issue.WithSeverity(MapDefectSeverity(defect.severity), 1.0, detail,
                                        model::TimeRange::Between(defect.start_seconds, defect.end_seconds),
                                        result.primary_video_stream_index, 1));
        }
        if (matched.size() > count) {
            issues.push_back(make_issue(static_cast<double>(matched.size()),
                                        "另有 " + std::to_string(matched.size() - count) + " 条「" + rule.name +
                                            "」未展开，完整列表见「画质 QC」页。"));
        }
        return issues;
    }

    return issues;
}

} // namespace detail
} // namespace qc
} // namespace videoeye