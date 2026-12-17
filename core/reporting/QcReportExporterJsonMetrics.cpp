#include "core/reporting/QcReportExporter.h"

#include "core/reporting/QcReportExporterJsonInternal.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace videoeye {
namespace reporting {
namespace detail {

namespace {

// 码率/GOP 异常类型的稳定 code。中文文案另落 type_text —— 下游按 code 分支，
// 不要去解析中文（与 issue 的 severity/category + *_text 同一套规矩）。
const char* BitrateAnomalyCode(model::BitrateAnomalyType type) {
    switch (type) {
    case model::BitrateAnomalyType::LongGop:
        return "long_gop";
    case model::BitrateAnomalyType::IrregularKeyInterval:
        return "irregular_key_interval";
    case model::BitrateAnomalyType::PeakOvershoot:
        return "peak_overshoot";
    case model::BitrateAnomalyType::OversizedFrame:
        return "oversized_frame";
    case model::BitrateAnomalyType::OversizedIFrame:
        return "oversized_i_frame";
    case model::BitrateAnomalyType::SceneChangeWithoutKeyframe:
        return "scene_change_without_keyframe";
    case model::BitrateAnomalyType::SparseKeyframes:
        return "sparse_keyframes";
    }
    return "unknown";
}

} // namespace

JsonValue BuildMetricsObject(const model::AnalysisResult& result) {
    JsonValue metrics = JsonValue::MakeObject();

    if (const model::StreamDigest* video = result.FirstVideoStream()) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("codec_name", JText(video->codec_name));
        node.Set("profile_name", JText(video->profile_name));
        node.Set("width", JNumber(static_cast<double>(video->width)));
        node.Set("height", JNumber(static_cast<double>(video->height)));
        node.Set("fps", JNumber(video->avg_fps));
        node.Set("bitrate_bps", JNumber(static_cast<double>(video->bitrate_bps)));
        node.Set("frame_count", JNumber(static_cast<double>(video->frame_count)));
        node.Set("key_frame_count", JNumber(static_cast<double>(video->key_frame_count)));
        metrics.Set("video", node);
    }
    if (const model::StreamDigest* audio = result.FirstAudioStream()) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("codec_name", JText(audio->codec_name));
        node.Set("sample_rate", JNumber(static_cast<double>(audio->sample_rate)));
        node.Set("channels", JNumber(static_cast<double>(audio->channels)));
        node.Set("bitrate_bps", JNumber(static_cast<double>(audio->bitrate_bps)));
        node.Set("duration_seconds", JNumber(audio->duration_seconds));
        metrics.Set("audio", node);
    }

    JsonValue bitrate = JsonValue::MakeObject();
    bitrate.Set("avg_kbps", JNumber(result.bitrate_gop.avg_bitrate_kbps));
    bitrate.Set("peak_kbps", JNumber(result.bitrate_gop.peak_bitrate_kbps));
    bitrate.Set("min_kbps", JNumber(result.bitrate_gop.min_bitrate_kbps));
    bitrate.Set("p95_kbps", JNumber(result.bitrate_gop.p95_bitrate_kbps));
    bitrate.Set("median_kbps", JNumber(result.bitrate_gop.median_bitrate_kbps));
    bitrate.Set("peak_to_mean_ratio", JNumber(result.bitrate_gop.peak_to_mean_ratio));
    bitrate.Set("window_seconds", JNumber(result.bitrate_gop.window_seconds));
    // 深度分析的事实量：缺了它们，读者只看到"平均/峰值"，无法判断这次统计
    // 覆盖了多长时间、多少字节，也看不出曲线是不是抽稀后的近似。
    bitrate.Set("duration_seconds", JNumber(result.bitrate_gop.duration_seconds));
    bitrate.Set("total_frames", JNumber(static_cast<double>(result.bitrate_gop.total_frames)));
    bitrate.Set("total_bytes", JNumber(static_cast<double>(result.bitrate_gop.total_bytes)));
    bitrate.Set("target_peak_kbps", JNumber(result.bitrate_gop.target_peak_kbps));
    bitrate.Set("downsampled", JsonValue(result.bitrate_gop.downsampled));

    // 字节的两套账：包级事实（曲线与平均码率以此为准）vs 帧级归属（GOP 大小、
    // 大帧判定以此为准）。两者不相等说明有字节没能关联到帧（解码延迟 / 丢帧 /
    // parser 收尾残留）—— 只有 total_bytes 的话，读者会误以为"帧字节之和 == 总字节"。
    bitrate.Set("frame_bytes", JNumber(static_cast<double>(result.bitrate_gop.frame_bytes)));
    bitrate.Set("unassociated_bytes", JNumber(static_cast<double>(result.bitrate_gop.unassociated_bytes)));
    bitrate.Set("frame_bytes_estimated", JsonValue(result.bitrate_gop.frame_bytes_estimated));

    // 滑动窗口曲线采样点：等步长抽稀到上限，保住形状又不会让 1 小时素材写出
    // 几十万个点。point_count 是**实际总点数**，points 只是其中被保留的部分，
    // 差异由 points_sampled 说明 —— 否则读的人会把抽稀曲线当逐点数据。
    constexpr std::size_t kMaxJsonBitratePoints = 2000;
    JsonValue points = JsonValue::MakeArray();
    const std::vector<model::BitratePoint>& all_points = result.bitrate_gop.bitrate_points;
    const std::size_t stride = all_points.size() > kMaxJsonBitratePoints
                                   ? (all_points.size() + kMaxJsonBitratePoints - 1) / kMaxJsonBitratePoints
                                   : 1;
    for (std::size_t i = 0; i < all_points.size(); i += stride) {
        const model::BitratePoint& point = all_points[i];
        JsonValue node = JsonValue::MakeObject();
        node.Set("t", JNumber(point.timestamp_seconds));
        node.Set("kbps", JNumber(point.bitrate_kbps));
        node.Set("overshoot", JsonValue(point.overshoot));
        points.PushBack(node);
    }
    bitrate.Set("point_count", JNumber(static_cast<double>(all_points.size())));
    if (stride > 1)
        bitrate.Set("points_sampled", JsonValue(true));
    bitrate.Set("points", points);

    // 异常明细：这是"机器读 JSON 能直接拿到的问题清单"。此前码率/GOP 异常只以
    // 聚合条的形式出现在 issues 里，拿不到"哪一段、超了多少、怎么改"。
    // 数量受分析器 max_anomalies_per_type 约束，全量落盘不会爆。
    JsonValue anomalies = JsonValue::MakeArray();
    for (const model::BitrateAnomaly& anomaly : result.bitrate_gop.anomalies) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("type", JText(BitrateAnomalyCode(anomaly.type)));
        node.Set("type_text", JText(model::ToString(anomaly.type)));
        node.Set("start_seconds", JNumber(anomaly.start_seconds));
        node.Set("end_seconds", JNumber(anomaly.end_seconds));
        node.Set("value", JNumber(anomaly.value));
        node.Set("threshold", JNumber(anomaly.threshold));
        node.Set("unit", JText(anomaly.unit));
        if (anomaly.gop_index >= 0)
            node.Set("gop_index", JNumber(static_cast<double>(anomaly.gop_index)));
        node.Set("detail", JText(anomaly.detail));
        node.Set("suggestion", JText(anomaly.suggestion));
        anomalies.PushBack(node);
    }
    bitrate.Set("anomaly_count", JNumber(static_cast<double>(result.bitrate_gop.anomalies.size())));
    bitrate.Set("anomalies", anomalies);

    JsonValue suggestions = JsonValue::MakeArray();
    for (const std::string& suggestion : result.bitrate_gop.suggestions)
        suggestions.PushBack(JText(suggestion));
    bitrate.Set("suggestions", suggestions);
    metrics.Set("bitrate", bitrate);

    JsonValue gop = JsonValue::MakeObject();
    // count 是**实际观察到的 GOP 总数**，不是明细条数：明细受 max_gops 上限保留，
    // 截断时 gops_truncated=true，retained 才等于 gops.size()。
    gop.Set("count", JNumber(static_cast<double>(result.bitrate_gop.gop_count)));
    gop.Set("retained", JNumber(static_cast<double>(result.bitrate_gop.gops.size())));
    if (result.bitrate_gop.gops_truncated)
        gop.Set("gops_truncated", JsonValue(true));
    gop.Set("mean_seconds", JNumber(result.bitrate_gop.gop_duration_mean));
    gop.Set("max_seconds", JNumber(result.bitrate_gop.gop_duration_max));
    gop.Set("stddev_seconds", JNumber(result.bitrate_gop.gop_duration_stddev));
    gop.Set("min_frames", JNumber(static_cast<double>(result.bitrate_gop.gop_frames_min)));
    gop.Set("max_frames", JNumber(static_cast<double>(result.bitrate_gop.gop_frames_max)));
    gop.Set("key_interval_mean_seconds", JNumber(result.bitrate_gop.key_interval_mean));
    gop.Set("key_interval_irregularity", JNumber(result.bitrate_gop.key_interval_irregularity));
    gop.Set("long_gop_count", JNumber(static_cast<double>(result.bitrate_gop.long_gop_count)));
    gop.Set("frame_types_known", JsonValue(result.bitrate_gop.frame_types_known));
    gop.Set("i_frame_count", JNumber(static_cast<double>(result.bitrate_gop.i_frame_count)));
    gop.Set("p_frame_count", JNumber(static_cast<double>(result.bitrate_gop.p_frame_count)));
    gop.Set("b_frame_count", JNumber(static_cast<double>(result.bitrate_gop.b_frame_count)));
    gop.Set("frames_mean", JNumber(result.bitrate_gop.gop_frames_mean));
    gop.Set("key_interval_stddev_seconds", JNumber(result.bitrate_gop.key_interval_stddev));
    gop.Set("closed_gop_count", JNumber(static_cast<double>(result.bitrate_gop.closed_gop_count)));
    gop.Set("open_gop_count", JNumber(static_cast<double>(result.bitrate_gop.open_gop_count)));
    gop.Set("i_frame_bytes", JNumber(static_cast<double>(result.bitrate_gop.i_frame_bytes_)));
    gop.Set("i_frame_ratio", JNumber(result.bitrate_gop.IFrameRatio()));

    // GOP 明细（有界）。全量明细在 UI 的「导出 GOP 列表 CSV」里；JSON 保留前 N 条
    // 是让机器读取方不必再开一次扫描就能看到分段形状，但不该让长素材把报告写到
    // 几十 MB。items_total 是实际条数，items_truncated 说明 items 只是前缀。
    constexpr std::size_t kMaxJsonGopItems = 5000;
    const std::size_t item_count = std::min(result.bitrate_gop.gops.size(), kMaxJsonGopItems);
    JsonValue items = JsonValue::MakeArray();
    for (std::size_t i = 0; i < item_count; ++i) {
        const model::GopInfo& info = result.bitrate_gop.gops[i];
        JsonValue node = JsonValue::MakeObject();
        node.Set("index", JNumber(static_cast<double>(info.index)));
        node.Set("start_seconds", JNumber(info.start_seconds));
        node.Set("end_seconds", JNumber(info.end_seconds));
        node.Set("duration_seconds", JNumber(info.DurationSeconds()));
        node.Set("frame_count", JNumber(static_cast<double>(info.frame_count)));
        node.Set("byte_count", JNumber(static_cast<double>(info.byte_count)));
        node.Set("avg_bitrate_kbps", JNumber(info.AverageBitrateKbps()));
        node.Set("i_count", JNumber(static_cast<double>(info.i_count)));
        node.Set("p_count", JNumber(static_cast<double>(info.p_count)));
        node.Set("b_count", JNumber(static_cast<double>(info.b_count)));
        node.Set("unknown_count", JNumber(static_cast<double>(info.unknown_count)));
        node.Set("max_frame_bytes", JNumber(static_cast<double>(info.max_frame_bytes)));
        node.Set("closed_gop", JsonValue(info.closed_gop));
        node.Set("complete", JsonValue(info.complete));
        items.PushBack(node);
    }
    gop.Set("items_total", JNumber(static_cast<double>(result.bitrate_gop.gops.size())));
    if (result.bitrate_gop.gops.size() > item_count)
        gop.Set("items_truncated", JsonValue(true));
    gop.Set("items", items);
    metrics.Set("gop", gop);

    if (result.audio_qc.analyzed) {
        JsonValue loudness = JsonValue::MakeObject();
        loudness.Set("integrated_lufs", JNumber(result.audio_qc.integrated_lufs));
        loudness.Set("true_peak_dbtp", JNumber(result.audio_qc.true_peak_dbtp));
        loudness.Set("loudness_range_lu", JNumber(result.audio_qc.loudness_range_lu));
        loudness.Set("short_term_max_lufs", JNumber(result.audio_qc.short_term_max_lufs));
        loudness.Set("momentary_max_lufs", JNumber(result.audio_qc.momentary_max_lufs));
        loudness.Set("sample_peak_dbfs", JNumber(result.audio_qc.sample_peak_dbfs));
        loudness.Set("rms_dbfs", JNumber(result.audio_qc.rms_dbfs));
        loudness.Set("silence_ratio", JNumber(result.audio_qc.silence_ratio));
        loudness.Set("longest_silence_seconds", JNumber(result.audio_qc.longest_silence_seconds));
        loudness.Set("clipping_sample_count", JNumber(static_cast<double>(result.audio_qc.clipping_sample_count)));
        loudness.Set("channel_layout", JText(result.audio_qc.metadata.channel_layout));
        // 完整性：只报 analyzed 的话，"只覆盖前 30 秒"和"完整跑完"在 JSON 里长得一样。
        const char* completeness = "not_run";
        switch (result.audio_qc.completeness) {
        case model::AudioQcResult::Completeness::Complete:
            completeness = "complete";
            break;
        case model::AudioQcResult::Completeness::Partial:
            completeness = "partial";
            break;
        case model::AudioQcResult::Completeness::Unsupported:
            completeness = "unsupported";
            break;
        case model::AudioQcResult::Completeness::Failed:
            completeness = "failed";
            break;
        case model::AudioQcResult::Completeness::NotRun:
            completeness = "not_run";
            break;
        }
        loudness.Set("completeness", JText(completeness));
        loudness.Set("coverage_ratio", JNumber(result.audio_qc.coverage_ratio));
        loudness.Set("covered_seconds", JNumber(result.audio_qc.covered_seconds));
        loudness.Set("decode_error_packets", JNumber(static_cast<double>(result.audio_qc.decode_error_packets)));
        loudness.Set("decode_error_frames", JNumber(static_cast<double>(result.audio_qc.decode_error_frames)));
        loudness.Set("dropped_frames", JNumber(static_cast<double>(result.audio_qc.dropped_frames)));
        metrics.Set("loudness", loudness);
    }

    // 音频位流参数（D1）：与 loudness 并列 —— 一个来自解码后的 PCM，一个来自帧头。
    // 审核要对照的正是"声明 vs 实测"，分开放反而更好比对。
    if (result.DimensionExecuted(model::AnalysisDimension::AudioBitstream)) {
        JsonValue streams = JsonValue::MakeArray();
        for (const auto& stream : result.audio_bitstream.streams) {
            JsonValue node = JsonValue::MakeObject();
            node.Set("stream_index", JNumber(static_cast<double>(stream.stream_index)));
            node.Set("codec", JText(model::AudioBitstreamCodecCode(stream.codec)));
            node.Set("profile", JText(stream.profile));
            node.Set("sample_rate", JNumber(static_cast<double>(stream.sample_rate)));
            node.Set("channels", JNumber(static_cast<double>(stream.channels)));
            node.Set("container_sample_rate", JNumber(static_cast<double>(stream.container_sample_rate)));
            node.Set("container_channels", JNumber(static_cast<double>(stream.container_channels)));
            node.Set("bit_rate_kbps", JNumber(static_cast<double>(stream.bit_rate_kbps)));
            node.Set("frame_count", JNumber(static_cast<double>(stream.frame_count)));
            node.Set("parsed_packets", JNumber(static_cast<double>(stream.parsed_packets)));
            node.Set("invalid_packets", JNumber(static_cast<double>(stream.invalid_packets)));
            // 尚未接入逐帧解析的编码（PCM 等）：单独一栏，别和 invalid 混在一起
            // （MP3 / FLAC 已支持，旧注释里的说法不再适用）
            node.Set("unsupported_packets", JNumber(static_cast<double>(stream.unsupported_packets)));
            node.Set("has_dialnorm", JsonValue(stream.has_dialnorm));
            node.Set("dialnorm_dbfs", JNumber(static_cast<double>(stream.dialnorm_dbfs)));
            if (stream.dialnorm_delta_available) {
                node.Set("dialnorm_delta_lu", JNumber(stream.dialnorm_delta_lu));
            }
            node.Set("atmos_joc", JsonValue(stream.atmos_joc));
            if (stream.atmos_joc) {
                node.Set("atmos_source", JText(stream.atmos_source));
                // "heuristic" = 只是线索，调用方不得当确定结论用
                node.Set("atmos_confidence", JText(stream.atmos_heuristic ? "heuristic" : "parsed"));
            }
            node.Set("vbr", JsonValue(stream.vbr));
            node.Set("params_changed_midstream", JsonValue(stream.params_changed_midstream));
            node.Set("container_mismatch", JsonValue(stream.container_mismatch));
            // ---- 帧头结构深化（阶段 D2）：MP3 / FLAC / AAC PCE ----
            //
            // 这些字段只在对应编码下有意义，无条件落会造成"MP3 的 flac_streaminfo=false"
            // 这种把"不适用"读成"缺失"的假象，所以按 codec 分块。
            if (stream.codec == model::AudioBitstreamCodec::Mp3) {
                JsonValue mp3 = JsonValue::MakeObject();
                mp3.Set("mpeg_version", JNumber(static_cast<double>(stream.mpeg_version)));
                mp3.Set("layer", JNumber(static_cast<double>(stream.mp3_layer)));
                mp3.Set("channel_mode", JNumber(static_cast<double>(stream.channel_mode)));
                // 帧头保护位只报"存在"，CRC-16 覆盖范围有歧义故不校验（见 parser 注释）
                mp3.Set("crc_present", JsonValue(stream.crc_present));
                // free_format 时帧长不可定界，后续所有逐帧统计都不可信 —— 必须显式告知
                mp3.Set("free_format", JsonValue(stream.free_format));
                if (!stream.vbr_tag.empty()) {
                    mp3.Set("vbr_tag", JText(stream.vbr_tag));
                    // 声明值 vs 实测值分开落，对不上才是证据
                    mp3.Set("declared_frame_count", JNumber(static_cast<double>(stream.declared_frame_count)));
                    mp3.Set("measured_frame_count", JNumber(static_cast<double>(stream.frame_count)));
                    mp3.Set("declared_stream_bytes", JNumber(static_cast<double>(stream.declared_stream_bytes)));
                }
                if (stream.has_encoder_delay) {
                    mp3.Set("encoder_delay_samples", JNumber(static_cast<double>(stream.encoder_delay_samples)));
                    mp3.Set("encoder_padding_samples", JNumber(static_cast<double>(stream.encoder_padding_samples)));
                }
                if (!stream.encoder.empty())
                    mp3.Set("encoder", JText(stream.encoder));
                node.Set("mp3", mp3);
            }
            if (stream.codec == model::AudioBitstreamCodec::Flac) {
                JsonValue flac = JsonValue::MakeObject();
                flac.Set("streaminfo_present", JsonValue(stream.flac_streaminfo));
                flac.Set("min_block_size", JNumber(static_cast<double>(stream.streaminfo_min_block)));
                flac.Set("max_block_size", JNumber(static_cast<double>(stream.streaminfo_max_block)));
                flac.Set("declared_total_samples", JNumber(static_cast<double>(stream.declared_total_samples)));
                // STREAMINFO 声明了总样本数才有比对基准；0 = 未知，不是"0 个样本"
                flac.Set("total_samples_known", JsonValue(stream.declared_total_samples > 0));
                flac.Set("frame_crc_checked", JsonValue(stream.flac_frame_crc_checked));
                flac.Set("frame_crc_failures", JNumber(static_cast<double>(stream.flac_frame_crc_failures)));
                flac.Set("high_variance_block_sizes", JsonValue(stream.flac_high_variance_blocks));
                node.Set("flac", flac);
            }
            // AAC 的 PCE：有没有解出 PCE 决定"声道数"这一栏是一手证据还是容器抄来的。
            // SBR/PS：sbr_source 为空表示**没有显式信令**，不等于"确认没有 SBR"
            // —— implicit signaling 的 SBR 在 raw_data_block 的 ID_FIL 里，本工具不解析。
            // 报告必须能把这两种情况分开，否则读报告的人会把"未知"当成"没有"。
            if (stream.codec == model::AudioBitstreamCodec::AacAdts ||
                stream.codec == model::AudioBitstreamCodec::AacLatm ||
                stream.codec == model::AudioBitstreamCodec::AacRaw) {
                JsonValue aac = JsonValue::MakeObject();
                aac.Set("channel_source", JText(stream.aac_pce ? "pce" : "asc_or_container"));
                aac.Set("sbr", JsonValue(stream.aac_sbr));
                aac.Set("ps", JsonValue(stream.aac_ps));
                aac.Set("sbr_source",
                        JText(stream.aac_sbr_source.empty() ? std::string("not_signaled") : stream.aac_sbr_source));
                if (stream.aac_core_sample_rate > 0)
                    aac.Set("core_sample_rate", JNumber(static_cast<double>(stream.aac_core_sample_rate)));
                if (stream.aac_output_sample_rate > 0)
                    aac.Set("output_sample_rate", JNumber(static_cast<double>(stream.aac_output_sample_rate)));
                if (stream.latm_num_sub_frames >= 0)
                    aac.Set("latm_num_sub_frames", JNumber(static_cast<double>(stream.latm_num_sub_frames)));
                if (stream.aac_pce) {
                    aac.Set("object_type", JNumber(static_cast<double>(stream.pce_object_type)));
                    aac.Set("sample_rate", JNumber(static_cast<double>(stream.pce_sample_rate)));
                    aac.Set("channels", JNumber(static_cast<double>(stream.pce_channels)));
                    aac.Set("front", JNumber(static_cast<double>(stream.pce_front)));
                    aac.Set("side", JNumber(static_cast<double>(stream.pce_side)));
                    aac.Set("back", JNumber(static_cast<double>(stream.pce_back)));
                    aac.Set("lfe", JNumber(static_cast<double>(stream.pce_lfe)));
                    aac.Set("layout", JText(stream.pce_layout));
                }
                node.Set("aac", aac);
            }
            if (!stream.note.empty())
                node.Set("note", JText(stream.note));
            JsonValue inconsistencies = JsonValue::MakeArray();
            for (const std::string& text : stream.inconsistencies) {
                inconsistencies.PushBack(JsonValue(text));
            }
            node.Set("inconsistencies", inconsistencies);
            streams.PushBack(node);
        }
        metrics.Set("audio_bitstream", streams);
    }

    if (result.color_hdr.analyzed) {
        JsonValue color = JsonValue::MakeObject();
        const auto& info = result.color_hdr.color;
        color.Set("primaries", JText(info.primaries_name));
        color.Set("transfer", JText(info.transfer_name));
        color.Set("matrix", JText(info.matrix_name));
        color.Set("range", JText(info.range_name));
        color.Set("pixel_format", JText(info.pixel_format.name));
        color.Set("chroma_subsampling", JText(info.pixel_format.chroma_subsampling));
        color.Set("bit_depth", JNumber(static_cast<double>(info.pixel_format.bit_depth)));
        color.Set("level", JNumber(static_cast<double>(info.level)));
        color.Set("hdr_format", JText(result.color_hdr.hdr.format_name));
        color.Set("max_cll", JNumber(static_cast<double>(result.color_hdr.hdr.content_light.max_cll)));
        color.Set("max_fall", JNumber(static_cast<double>(result.color_hdr.hdr.content_light.max_fall)));
        color.Set("dolby_vision_profile", JNumber(static_cast<double>(result.color_hdr.hdr.dolby_vision.profile)));
        metrics.Set("color_hdr", color);
    }

    if (result.DimensionExecuted(model::AnalysisDimension::Streaming)) {
        const model::StreamingPackageResult& pkg = result.streaming_package;
        JsonValue streaming = JsonValue::MakeObject();
        // kind 用枚举名（hls/dash）。以前这里写死 "local"：既不是清单类型，也区分不出
        // HLS/DASH，报告被当引用时下游无从判断。
        streaming.Set("manifest_kind", JText(model::ToString(pkg.kind)));
        streaming.Set("valid", JsonValue(pkg.valid));
        streaming.Set("live", JsonValue(pkg.IsLive()));
        // 码率阶梯对 HLS/DASH 都成立；variant 只对 HLS 有意义，DASH 用 representation。
        // 以前只记 variants.size()，对任何 DASH 包都恒为 0，看起来像"没有码率层"。
        streaming.Set("ladder_count", JNumber(static_cast<double>(pkg.ladder.size())));
        streaming.Set("variant_count", JNumber(static_cast<double>(pkg.variants.size())));
        streaming.Set("representation_count", JNumber(static_cast<double>(pkg.representations.size())));
        // 抽查范围必须跟着数据走，否则下游把抽样结论当全量（与流媒体面板导出口径一致）。
        streaming.Set("segments_total", JNumber(static_cast<double>(pkg.TotalSegments())));
        streaming.Set("segments_probed", JNumber(static_cast<double>(pkg.ProbedSegments())));
        streaming.Set("segment_probe_complete", JsonValue(pkg.SegmentProbeComplete()));
        streaming.Set("output_truncated", JsonValue(pkg.truncated));
        metrics.Set("streaming", streaming);
    }

    // MPEG-TS 传输层体检的原始数字。
    //
    // 为什么必须整体落进报告（而不是只让规则带几个数）：规则只在**命中**时才有
    // detail，没命中就什么都不留。于是"这条 TS 的连续计数错误到底是 0 还是压根没扫"
    // 在报告里长得一模一样 —— 争议时无法回答"扫了没有"。这里无条件记下扫描范围
    // （扫了多少包 / 共约多少包 / 是否扫完）和各计数，读者自己就能判断
    // container.ts.* 的"未命中"是"没问题"还是"没证据"。
    //
    // 只在 applicable（本地文件 + iformat 是 mpegts）时落，非 TS 不该有这一节。
    // applicable=true 但 analyzed=false 表示"是 TS 但没扫出结论"，同样要落，
    // 并且带 error_message —— 这是最需要被看见的一种情况。
    if (result.ts_transport.applicable) {
        const model::TransportStreamInfo& ts = result.ts_transport;
        JsonValue node = JsonValue::MakeObject();
        node.Set("analyzed", JsonValue(ts.analyzed));
        node.Set("packet_size", JNumber(static_cast<double>(ts.packet_size)));
        node.Set("scanned_packets", JNumber(static_cast<double>(ts.scanned_packets)));
        node.Set("estimated_packets", JNumber(static_cast<double>(ts.estimated_packets)));
        node.Set("scan_complete", JsonValue(ts.scan_complete));
        node.Set("programs", JNumber(static_cast<double>(ts.programs)));
        node.Set("streams", JNumber(static_cast<double>(ts.streams)));
        node.Set("services", JNumber(static_cast<double>(ts.services)));
        node.Set("has_pat", JsonValue(ts.has_pat));
        node.Set("has_pmt", JsonValue(ts.has_pmt));
        node.Set("has_sdt", JsonValue(ts.has_sdt));
        node.Set("sync_loss", JNumber(static_cast<double>(ts.sync_loss)));
        node.Set("continuity_errors", JNumber(static_cast<double>(ts.continuity_errors)));
        node.Set("continuity_error_percent", JNumber(ts.ContinuityErrorPercent()));
        node.Set("scrambled_packets", JNumber(static_cast<double>(ts.scrambled_packets)));
        node.Set("pcr_max_gap_ms", JNumber(ts.pcr_max_gap_ms));
        // 载荷级（PES 内）的数字也要落：container.ts.no_idr / pid_stall 未命中时
        // 报告里只剩这两个数能说明"是真的没断流"还是"根本没扫载荷"。
        node.Set("pes_payload_scanned", JsonValue(ts.pes_payload_scanned));
        node.Set("pes_streams_checked", JNumber(static_cast<double>(ts.pes_streams_checked)));
        node.Set("idr_count", JNumber(static_cast<double>(ts.idr_count)));
        node.Set("max_no_idr_interval_ms", JNumber(ts.max_no_idr_interval_ms));
        node.Set("max_pid_gap_ms", JNumber(ts.max_pid_gap_ms));
        node.Set("video_pids_without_idr", JNumber(static_cast<double>(ts.video_pids_without_idr)));
        node.Set("stalled_pids", JNumber(static_cast<double>(ts.stalled_pids)));
        if (!ts.max_no_idr_pid.empty())
            node.Set("max_no_idr_pid", JText(ts.max_no_idr_pid));
        if (!ts.max_pid_gap_pid.empty())
            node.Set("max_pid_gap_pid", JText(ts.max_pid_gap_pid));
        if (!ts.error_message.empty())
            node.Set("error_message", JText(ts.error_message));
        metrics.Set("ts_transport", node);
    }

    return metrics;
}

} // namespace detail
} // namespace reporting
} // namespace videoeye
