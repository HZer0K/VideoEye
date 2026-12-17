#include "core/reporting/QcReportExporter.h"

#include "core/reporting/QcReportExporterJsonInternal.h"

#include <cstddef>
#include <string>
#include <vector>

namespace videoeye {
namespace reporting {
namespace detail {

// 证据与覆盖状态表（阶段 5）。每个维度一行，报告读者据此判断
// "结论覆盖了多少内容 / 没跑是为啥"。
//
// 为什么必须整表落盘而不是只落"没通过的"：这表的用途是**证明没漏**。
// 只落异常项的话，"这张表里没有 XX 维度"与"XX 维度跑了且没问题"无法区分。
JsonValue BuildDimensionsArray(const model::AnalysisResult& result) {
    JsonValue array = JsonValue::MakeArray();
    for (const model::DimensionStatus& status : result.dimensions) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("dimension", JText(model::DimensionCode(status.dimension)));
        node.Set("name", JText(model::DimensionName(status.dimension)));
        node.Set("executed", JsonValue(status.executed));
        node.Set("capability", JText(model::CapabilityToString(status.capability)));
        // conclusive 是"本结论可当通过用"的唯一权威口径，下游不该自己用
        // capability 组合推断。
        node.Set("conclusive", JsonValue(status.conclusive));
        if (!status.scope_unit.empty())
            node.Set("scope_unit", JText(status.scope_unit));
        node.Set("units_scanned", JNumber(static_cast<double>(status.units_scanned)));
        node.Set("units_total", JNumber(static_cast<double>(status.units_total)));
        // has_coverage=false 时 coverage 字段必须缺省：落 0 会被读成"覆盖率为 0"，
        // 而实际语义是"总量未知"。
        if (status.has_coverage)
            node.Set("coverage_ratio", JNumber(status.coverage_ratio));
        node.Set("failures", JNumber(static_cast<double>(status.failures)));
        if (!status.failure_reason.empty())
            node.Set("failure_reason", JText(status.failure_reason));
        JsonValue streams = JsonValue::MakeArray();
        for (int index : status.stream_indices)
            streams.PushBack(JNumber(static_cast<double>(index)));
        node.Set("stream_indices", streams);
        JsonValue notes = JsonValue::MakeArray();
        for (const std::string& note : status.notes)
            notes.PushBack(JText(note));
        node.Set("notes", notes);
        node.Set("summary", JText(status.Summary()));
        array.PushBack(node);
    }
    return array;
}

// 参数集时间线（阶段 1）：把"首次配置"升级成"全程配置"。
JsonValue BuildParameterTimelinesArray(const model::AnalysisResult& result) {
    JsonValue array = JsonValue::MakeArray();
    for (const model::ParameterTimeline& timeline : result.parameter_timelines) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("stream_index", JNumber(static_cast<double>(timeline.stream_index)));
        node.Set("codec", JText(timeline.codec_name));
        node.Set("analyzed", JsonValue(timeline.analyzed));
        node.Set("packets_scanned", JNumber(static_cast<double>(timeline.packets_scanned)));
        node.Set("parameter_set_units", JNumber(static_cast<double>(timeline.parameter_set_units)));
        // 引用从未传输过的参数集 = 解码必然失败的硬证据，单独一栏顶到最前
        node.Set("missing_reference_count", JNumber(static_cast<double>(timeline.missing_reference_count)));
        node.Set("truncated", JsonValue(timeline.truncated));
        node.Set("summary", JText(timeline.Summary()));
        node.Set("active_config", JText(timeline.ActiveSummary()));

        JsonValue sets = JsonValue::MakeArray();
        for (const model::ParameterSetEntry& entry : timeline.parameter_sets) {
            JsonValue item = JsonValue::MakeObject();
            item.Set("kind", JText(model::ParameterSetKindCode(entry.kind)));
            item.Set("id", JNumber(static_cast<double>(entry.id)));
            item.Set("digest", JText(entry.digest));
            if (!entry.summary.empty())
                item.Set("config", JText(entry.summary));
            item.Set("occurrences", JNumber(static_cast<double>(entry.occurrences)));
            // replacements > 0 = 同 id 被换过内容，这是最危险的一类变化
            item.Set("replacements", JNumber(static_cast<double>(entry.replacements)));
            item.Set("first_packet_index", JNumber(static_cast<double>(entry.first_packet_index)));
            item.Set("first_file_offset", JNumber(static_cast<double>(entry.first_file_offset)));
            if (entry.has_time)
                item.Set("first_time_seconds", JNumber(entry.first_time_seconds));
            sets.PushBack(item);
        }
        node.Set("parameter_sets", sets);

        JsonValue changes = JsonValue::MakeArray();
        for (const model::ParameterChangeEvent& event : timeline.changes) {
            JsonValue item = JsonValue::MakeObject();
            item.Set("kind", JText(model::ParameterSetKindCode(event.kind)));
            item.Set("parameter_set_id", JNumber(static_cast<double>(event.parameter_set_id)));
            item.Set("source", JText(event.source));
            item.Set("replaced_same_id", JsonValue(event.replaced_same_id));
            if (event.has_time)
                item.Set("time_seconds", JNumber(event.time_seconds));
            item.Set("packet_index", JNumber(static_cast<double>(event.packet_index)));
            // 文件偏移让读者能直接跳到现场（-1 = 容器给不出）
            item.Set("file_offset", JNumber(static_cast<double>(event.file_offset)));
            if (!event.old_config.empty())
                item.Set("old_config", JText(event.old_config));
            if (!event.new_config.empty())
                item.Set("new_config", JText(event.new_config));
            if (!event.changes.empty())
                item.Set("changes", JText(event.changes));
            item.Set("text", JText(event.ToString()));
            changes.PushBack(item);
        }
        node.Set("changes", changes);

        JsonValue refs = JsonValue::MakeArray();
        for (const model::ParameterReferenceStat& stat : timeline.references) {
            JsonValue item = JsonValue::MakeObject();
            item.Set("kind", JText(model::ParameterSetKindCode(stat.kind)));
            item.Set("id", JNumber(static_cast<double>(stat.id)));
            item.Set("frame_count", JNumber(static_cast<double>(stat.frame_count)));
            item.Set("slice_count", JNumber(static_cast<double>(stat.slice_count)));
            item.Set("transmitted", JsonValue(stat.transmitted));
            item.Set("referenced_before_transmit", JsonValue(stat.referenced_before_transmit));
            item.Set("first_reference_packet", JNumber(static_cast<double>(stat.first_reference_packet)));
            if (stat.has_time)
                item.Set("first_reference_seconds", JNumber(stat.first_reference_time));
            refs.PushBack(item);
        }
        node.Set("references", refs);

        JsonValue notes = JsonValue::MakeArray();
        for (const std::string& note : timeline.notes)
            notes.PushBack(JText(note));
        node.Set("notes", notes);
        array.PushBack(node);
    }
    return array;
}

// 帧级显示顺序（POC 重建 / VP9 的显示事件序）。
//
// 与 parameter_timelines 的分工：那条记"配置怎么变"，这条记"帧怎么排"。
// 字段全部来自逐 slice / 帧头解析出的顺序值；解析不出来的流（H.264 的
// pic_order_cnt_type=1、启用 POC MSB cycle 的 VVC 等）走 available=false + reason，
// 不给推断不出的字段留 0 占位。
JsonValue BuildFrameOrdersArray(const model::AnalysisResult& result) {
    JsonValue array = JsonValue::MakeArray();
    for (const model::FrameOrderTimeline& timeline : result.frame_order_timelines) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("stream_index", JNumber(static_cast<double>(timeline.stream_index)));
        if (!timeline.codec.empty())
            node.Set("codec", JText(timeline.codec));
        node.Set("available", JsonValue(timeline.available));
        if (!timeline.available) {
            node.Set("reason", JText(timeline.unavailable_reason));
            array.PushBack(node);
            continue;
        }
        // 顺序值的来源：VP9 没有 POC，"poc" 字段指的是"第几次显示"。
        node.Set("order_source", JText(timeline.order_source.empty() ? std::string("poc") : timeline.order_source));
        node.Set("poc_type", JNumber(static_cast<double>(timeline.poc_type)));
        node.Set("field_coded", JsonValue(timeline.field_coded));
        node.Set("truncated", JsonValue(timeline.truncated));
        node.Set("frames_observed", JNumber(static_cast<double>(timeline.frames_observed)));
        node.Set("i_count", JNumber(static_cast<double>(timeline.i_count)));
        node.Set("p_count", JNumber(static_cast<double>(timeline.p_count)));
        node.Set("b_count", JNumber(static_cast<double>(timeline.b_count)));
        node.Set("idr_count", JNumber(static_cast<double>(timeline.idr_count)));
        // 随机接入点总数（HEVC 含 CRA）：GOP 段数按它分段，idr_count 只是
        // 其中"顺带把 POC 归零"的那些。开放 GOP 里两个数会差得很多。
        node.Set("irap_count", JNumber(static_cast<double>(timeline.irap_count)));
        // 显示顺序重排：解码顺序里 POC 回退的次数与最大幅度（POC 步长通常为 2，
        // 所以"回退 4"≈ 重排 2 帧）。这是 B 帧存在的直接证据，不是靠 slice_type 猜。
        node.Set("reorder_events", JNumber(static_cast<double>(timeline.reorder_events)));
        node.Set("reorder_depth", JNumber(static_cast<double>(timeline.reorder_depth)));
        node.Set("duplicate_poc_count", JNumber(static_cast<double>(timeline.duplicate_poc_count)));
        node.Set("poc_gap_slots", JNumber(static_cast<double>(timeline.poc_gap_slots)));
        node.Set("gop_count", JNumber(static_cast<double>(timeline.gop_count)));
        node.Set("min_gop_frames", JNumber(static_cast<double>(timeline.min_gop_frames)));
        node.Set("max_gop_frames", JNumber(static_cast<double>(timeline.max_gop_frames)));
        node.Set("avg_gop_frames", JNumber(timeline.avg_gop_frames));
        node.Set("summary", JText(timeline.Summary()));

        // 支持范围：把"哪些结论能下、哪些不能"写进报告，避免读者把缺失当通过。
        JsonValue scope = JsonValue::MakeObject();
        scope.Set("codecs", JText("H.264 / HEVC / VVC（POC）、VP9（显示事件序）与 AV1（order_hint，"
                                  "模 2^bits 的环形量已解环）"));
        scope.Set("poc_type", JText("H.264：pic_order_cnt_type 0 与 2 支持，1 不支持"
                                    "（需要 offset_for_ref_frame 表）；HEVC 只有一套公式，恒记 0；"
                                    "VP9 与 AV1 没有该概念，恒记 -1"));
        scope.Set("reference_lists", JText("不重建 DPB / 参考帧列表（H.264 无 MMCO、HEVC 无 RPL），只给 POC 序列"));
        scope.Set("gap_inference", JText("缺帧数按观测到的最小 POC 步长推断，只给总量不给具体帧号；"
                                         "H.264 隔行（field coding）时不推断，HEVC 只有帧编码，恒推断；"
                                         "VP9 的顺序值是显示序号（0,1,2… 连续分配），恒不推断；"
                                         "AV1 的 order_hint 由编码器按显示顺序分配，同样只在跳号时才推断"));
        node.Set("scope", scope);

        JsonValue frames = JsonValue::MakeArray();
        for (const model::FrameOrderEntry& entry : timeline.frames) {
            JsonValue item = JsonValue::MakeObject();
            // 解码顺序下标：等于它在 frames 数组里的位置，但显式写出来，
            // 免得读者拿"第几个"去对 POC 时对不上（数组下标与显示顺序无关）。
            item.Set("decode_index", JNumber(static_cast<double>(frames.Size())));
            item.Set("type", JText(std::string(1, entry.TypeChar())));
            item.Set("idr", JsonValue(entry.idr));
            // HEVC 存的是真实 NAL 类型（16..23 = IRAP，可区分 IDR/BLA/CRA）；
            // H.264 只有 1/5 两种取值；VP9 没有 NAL 概念，记 0=关键帧 / 1=帧间帧。
            // 判"是不是随机接入点"请看 idr，不要看数字。
            item.Set("nal_unit_type", JNumber(static_cast<double>(entry.nal_unit_type)));
            item.Set("frame_num", JNumber(static_cast<double>(entry.frame_num)));
            item.Set("poc", JNumber(static_cast<double>(entry.poc)));
            item.Set("packet_index", JNumber(static_cast<double>(entry.packet_index)));
            if (entry.has_time)
                item.Set("time_seconds", JNumber(entry.time_seconds));
            frames.PushBack(item);
        }
        node.Set("frames", frames);
        array.PushBack(node);
    }
    return array;
}

// 逐轨音频 QC（阶段 4）。原来只有主轨一份 loudness，多语言/评论轨完全不可见。
JsonValue BuildAudioQcStreamsArray(const model::AnalysisResult& result) {
    JsonValue array = JsonValue::MakeArray();
    for (size_t i = 0; i < result.audio_qc_streams.size(); ++i) {
        const model::AudioQcResult& qc = result.audio_qc_streams[i];
        JsonValue node = JsonValue::MakeObject();
        // 流号要从并行的索引表取：AudioQcResult 自己不记 stream_index
        const int stream_index = (i < result.audio_qc_stream_indices.size()) ? result.audio_qc_stream_indices[i] : -1;
        node.Set("stream_index", JNumber(static_cast<double>(stream_index)));
        node.Set("analyzed", JsonValue(qc.analyzed));
        node.Set("integrated_lufs", JNumber(qc.integrated_lufs));
        node.Set("true_peak_dbtp", JNumber(qc.true_peak_dbtp));
        node.Set("loudness_range_lu", JNumber(qc.loudness_range_lu));
        node.Set("sample_peak_dbfs", JNumber(qc.sample_peak_dbfs));
        node.Set("rms_dbfs", JNumber(qc.rms_dbfs));
        node.Set("silence_ratio", JNumber(qc.silence_ratio));
        node.Set("longest_silence_seconds", JNumber(qc.longest_silence_seconds));
        node.Set("channel_layout", JText(qc.metadata.channel_layout));
        node.Set("channels", JNumber(static_cast<double>(qc.metadata.channels)));
        node.Set("sample_rate", JNumber(static_cast<double>(qc.metadata.sample_rate)));
        // 逐轨覆盖率是这块的核心价值：总轨数对上了不代表每条轨都跑满了
        node.Set("coverage_ratio", JNumber(qc.coverage_ratio));
        node.Set("covered_seconds", JNumber(qc.covered_seconds));
        node.Set("correlation_available", JsonValue(qc.correlation_available));
        if (qc.correlation_available) {
            node.Set("correlation_mean", JNumber(qc.correlation_mean));
            node.Set("correlation_min", JNumber(qc.correlation_min));
            node.Set("out_of_phase_ratio", JNumber(qc.out_of_phase_ratio));
        }
        node.Set("decode_error_packets", JNumber(static_cast<double>(qc.decode_error_packets)));
        node.Set("decode_error_frames", JNumber(static_cast<double>(qc.decode_error_frames)));
        node.Set("dropped_frames", JNumber(static_cast<double>(qc.dropped_frames)));
        JsonValue notes = JsonValue::MakeArray();
        for (const std::string& note : qc.notes)
            notes.PushBack(JText(note));
        node.Set("notes", notes);
        array.PushBack(node);
    }
    return array;
}

// 视觉画质 QC（无参考全文件画面体检）。默认不跑，analyzed=false 时数组为空。
JsonValue BuildVisualQcObject(const model::AnalysisResult& result) {
    const model::VisualDefectReport& qc = result.visual_qc;
    JsonValue node = JsonValue::MakeObject();
    node.Set("analyzed", JsonValue(qc.analyzed));
    node.Set("analyzed_frames", JNumber(static_cast<double>(qc.analyzed_frames)));
    node.Set("total_frames", JNumber(static_cast<double>(qc.total_frames)));
    node.Set("dropped_frames", JNumber(static_cast<double>(qc.dropped_frames)));
    node.Set("duration_seconds", JNumber(qc.duration_seconds));
    node.Set("defect_count", JNumber(static_cast<double>(qc.defects.size())));
    node.Set("samples_truncated", JsonValue(qc.samples_truncated));
    node.Set("defects_truncated", JsonValue(qc.defects_truncated));

    if (qc.effective_area.valid) {
        JsonValue area = JsonValue::MakeObject();
        // x/y/width/height 用源分辨率坐标（与报告展示、用户认知一致）；
        // 采样坐标另外给出，便于与逐帧指标对照。
        area.Set("x", JNumber(static_cast<double>(qc.effective_area.SourceX())));
        area.Set("y", JNumber(static_cast<double>(qc.effective_area.SourceY())));
        area.Set("width", JNumber(static_cast<double>(qc.effective_area.SourceWidth())));
        area.Set("height", JNumber(static_cast<double>(qc.effective_area.SourceHeight())));
        area.Set("sample_x", JNumber(static_cast<double>(qc.effective_area.x)));
        area.Set("sample_y", JNumber(static_cast<double>(qc.effective_area.y)));
        area.Set("sample_width", JNumber(static_cast<double>(qc.effective_area.width)));
        area.Set("sample_height", JNumber(static_cast<double>(qc.effective_area.height)));
        if (qc.effective_area.HasSourceSize()) {
            area.Set("frame_width", JNumber(static_cast<double>(qc.effective_area.source_width)));
            area.Set("frame_height", JNumber(static_cast<double>(qc.effective_area.source_height)));
        }
        area.Set("active_ratio", JNumber(qc.effective_area.active_ratio));
        area.Set("letterbox", JsonValue(qc.effective_area.letterbox));
        area.Set("pillarbox", JsonValue(qc.effective_area.pillarbox));
        area.Set("top_bar_ratio", JNumber(qc.effective_area.top_bar_ratio));
        area.Set("bottom_bar_ratio", JNumber(qc.effective_area.bottom_bar_ratio));
        area.Set("left_bar_ratio", JNumber(qc.effective_area.left_bar_ratio));
        area.Set("right_bar_ratio", JNumber(qc.effective_area.right_bar_ratio));
        node.Set("effective_area", area);
    }

    JsonValue defects = JsonValue::MakeArray();
    for (const model::VisualDefect& defect : qc.defects) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("id", JNumber(static_cast<double>(defect.id)));
        item.Set("type", JText(model::DefectTypeCode(defect.type)));
        item.Set("type_text", JText(model::ToString(defect.type)));
        item.Set("severity", JNumber(static_cast<double>(static_cast<int>(defect.severity))));
        item.Set("severity_text", JText(model::ToString(defect.severity)));
        item.Set("start_seconds", JNumber(defect.start_seconds));
        item.Set("end_seconds", JNumber(defect.end_seconds));
        item.Set("duration_seconds", JNumber(defect.DurationSeconds()));
        item.Set("start_frame", JNumber(static_cast<double>(defect.start_frame)));
        item.Set("end_frame", JNumber(static_cast<double>(defect.end_frame)));
        // score / threshold 的"未计算"是 NaN：Json 会把非有限值写成 null，
        // 这里只在真的有值时才落，读起来是"缺字段"而不是"值为 null"。
        if (model::QualityValueValid(defect.score))
            item.Set("score", JNumber(defect.score));
        if (model::QualityValueValid(defect.threshold))
            item.Set("threshold", JNumber(defect.threshold));
        if (!defect.description.empty())
            item.Set("description", JText(defect.description));
        // 证据图二进制不进 JSON（单条 27KB、上千条会撑爆体积），只报"有没有、多大"。
        // 需要看图时用 HTML 报告（内嵌 PNG）；这条元数据让消费方能区分
        // "没采样到证据" 与 "有证据但没导出"。
        JsonValue evidence = JsonValue::MakeObject();
        evidence.Set("available", JsonValue(defect.evidence.valid()));
        if (defect.evidence.valid()) {
            evidence.Set("width", JNumber(static_cast<double>(defect.evidence.width)));
            evidence.Set("height", JNumber(static_cast<double>(defect.evidence.height)));
        }
        item.Set("evidence", evidence);
        defects.PushBack(item);
    }
    node.Set("defects", defects);

    // 按类型的计数（图表/表格用）。显式列全部类型：为 0 也要出现，
    // 这样"这项没检出问题"与"这项没检测"在消费方不会混在一起。
    JsonValue counts = JsonValue::MakeObject();
    const model::VisualDefectType all_types[] = {
        model::VisualDefectType::BlackFrame,       model::VisualDefectType::FreezeFrame,
        model::VisualDefectType::Blockiness,       model::VisualDefectType::Blur,
        model::VisualDefectType::Flicker,          model::VisualDefectType::OverExposure,
        model::VisualDefectType::UnderExposure,    model::VisualDefectType::ColorCast,
        model::VisualDefectType::InterlaceCombing, model::VisualDefectType::Letterbox,
        model::VisualDefectType::Pillarbox,
    };
    for (const model::VisualDefectType type : all_types)
        counts.Set(model::DefectTypeCode(type), JNumber(static_cast<double>(qc.CountByType(type))));
    node.Set("defect_counts", counts);
    return node;
}

// 字幕与辅助数据（功能 9）。
//
// 字幕问题的**规则结论**已经按规则 id 进了 issues；这里落的是被检查对象本身：
// 每条字幕流的格式 / 语言 / 解析状态、cue 级问题的时间点、时码与章节、SCTE-35。
// 下游（交付审核 / 回归比对）需要能区分"字幕没解析出来"和"解析了但没 cue"，
// 所以 parsed / truncated / cues_truncated 必须显式落盘，不能只靠 cue_count 推断。
JsonValue BuildSubtitleAuxObject(const model::AnalysisResult& result) {
    JsonValue node = JsonValue::MakeObject();
    node.Set("subtitle_executed", JsonValue(result.DimensionExecuted(model::AnalysisDimension::Subtitle)));
    node.Set("timecode_executed", JsonValue(result.DimensionExecuted(model::AnalysisDimension::Timecode)));
    node.Set("auxiliary_data_executed", JsonValue(result.DimensionExecuted(model::AnalysisDimension::AuxiliaryData)));

    const model::SubtitleAnalysisResult& sub = result.subtitle;
    node.Set("text_stream_count", JNumber(sub.text_stream_count));
    node.Set("bitmap_stream_count", JNumber(sub.bitmap_stream_count));
    node.Set("cue_count", JNumber(static_cast<double>(sub.cues.size())));
    node.Set("cues_truncated", JsonValue(sub.cues_truncated));

    JsonValue streams = JsonValue::MakeArray();
    for (const model::SubtitleStreamInfo& stream : sub.streams) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("stream_index", JNumber(stream.stream_index));
        item.Set("codec_name", JText(stream.codec_name));
        item.Set("format", JText(model::ToString(stream.format)));
        item.Set("kind", JText(model::ToString(stream.kind)));
        item.Set("language", JText(stream.language));
        item.Set("handler_name", JText(stream.handler_name));
        item.Set("default", JsonValue(stream.default_disposition));
        item.Set("forced", JsonValue(stream.forced));
        item.Set("hearing_impaired", JsonValue(stream.hearing_impaired));
        item.Set("embedded", JsonValue(stream.embedded));
        item.Set("cue_count", JNumber(stream.cue_count));
        item.Set("packet_count", JNumber(static_cast<double>(stream.packet_count)));
        item.Set("parsed", JsonValue(stream.parsed));
        item.Set("truncated", JsonValue(stream.truncated));
        item.Set("note", JText(stream.note));
        streams.PushBack(item);
    }
    node.Set("streams", streams);

    JsonValue issues = JsonValue::MakeArray();
    for (const model::SubtitleIssue& issue : sub.issues) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("type", JText(model::SubtitleIssueCode(issue.type)));
        item.Set("name", JText(model::ToString(issue.type)));
        item.Set("severity", JText(model::ToString(issue.severity)));
        item.Set("stream_index", JNumber(issue.stream_index));
        item.Set("scope", JText(issue.IsStreamLevel() ? "stream" : "cue"));
        if (!issue.IsStreamLevel()) {
            item.Set("cue_index", JNumber(issue.cue_index));
            item.Set("start_seconds", JNumber(issue.start_seconds));
            item.Set("end_seconds", JNumber(issue.end_seconds));
        }
        item.Set("detail", JText(issue.detail));
        issues.PushBack(item);
    }
    node.Set("issues", issues);

    const model::TimecodeAnalysisResult& tc = result.timecode;
    JsonValue timecode = JsonValue::MakeObject();
    timecode.Set("has_primary", JsonValue(tc.has_primary));
    if (tc.has_primary) {
        timecode.Set("primary", JText(tc.primary.ToString()));
        timecode.Set("frame_rate", JNumber(tc.primary_frame_rate));
        timecode.Set("drop_frame", JsonValue(tc.primary_drop_frame));
    }
    timecode.Set("chapter_count", JNumber(static_cast<double>(tc.chapters.size())));
    timecode.Set("chapter_issue_count", JNumber(static_cast<double>(tc.chapter_issues.size())));
    JsonValue chapters = JsonValue::MakeArray();
    for (const model::ChapterInfo& chapter : tc.chapters) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("index", JNumber(chapter.index));
        item.Set("start_seconds", JNumber(chapter.start_seconds));
        item.Set("end_seconds", JNumber(chapter.end_seconds));
        item.Set("duration_seconds", JNumber(chapter.Duration()));
        item.Set("title", JText(chapter.title));
        item.Set("language", JText(chapter.language));
        chapters.PushBack(item);
    }
    timecode.Set("chapters", chapters);
    JsonValue chapter_issues = JsonValue::MakeArray();
    for (const model::ChapterIssue& issue : tc.chapter_issues) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("type", JText(model::ChapterIssueCode(issue.type)));
        item.Set("name", JText(model::ToString(issue.type)));
        item.Set("severity", JText(model::ToString(issue.severity)));
        item.Set("chapter_index", JNumber(issue.chapter_index));
        item.Set("start_seconds", JNumber(issue.start_seconds));
        item.Set("end_seconds", JNumber(issue.end_seconds));
        item.Set("detail", JText(issue.detail));
        chapter_issues.PushBack(item);
    }
    timecode.Set("chapter_issues", chapter_issues);
    node.Set("timecode", timecode);

    const model::AuxiliaryDataResult& aux = result.aux_data;
    JsonValue auxiliary = JsonValue::MakeObject();
    auxiliary.Set("scte35_cue_count", JNumber(aux.scte35_cue_count));
    auxiliary.Set("scte35_out_count", JNumber(aux.scte35_out_count));
    auxiliary.Set("scte35_in_count", JNumber(aux.scte35_in_count));
    auxiliary.Set("metadata_count", JNumber(static_cast<double>(aux.metadata.size())));
    JsonValue aux_streams = JsonValue::MakeArray();
    for (const model::AuxDataStream& stream : aux.streams) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("stream_index", JNumber(stream.stream_index));
        item.Set("kind", JText(model::ToString(stream.kind)));
        item.Set("codec_name", JText(stream.codec_name));
        item.Set("language", JText(stream.language));
        item.Set("packet_count", JNumber(static_cast<double>(stream.packet_count)));
        item.Set("byte_count", JNumber(static_cast<double>(stream.byte_count)));
        item.Set("note", JText(stream.note));
        aux_streams.PushBack(item);
    }
    auxiliary.Set("streams", aux_streams);
    JsonValue scte35_cues = JsonValue::MakeArray();
    for (const model::Scte35Cue& cue : aux.cues) {
        JsonValue item = JsonValue::MakeObject();
        item.Set("index", JNumber(cue.index));
        item.Set("stream_index", JNumber(cue.stream_index));
        item.Set("command", JText(model::Scte35CommandCode(cue.command)));
        item.Set("out_of_network", JsonValue(cue.out_of_network));
        item.Set("has_splice_time", JsonValue(cue.has_splice_time));
        if (cue.has_splice_time)
            item.Set("splice_time_seconds", JNumber(cue.splice_time_seconds));
        if (cue.has_duration)
            item.Set("break_duration_seconds", JNumber(cue.break_duration_seconds));
        item.Set("valid", JsonValue(cue.valid));
        if (!cue.parse_error.empty())
            item.Set("parse_error", JText(cue.parse_error));
        scte35_cues.PushBack(item);
    }
    auxiliary.Set("scte35_cues", scte35_cues);
    node.Set("auxiliary_data", auxiliary);

    return node;
}

} // namespace detail
} // namespace reporting
} // namespace videoeye
