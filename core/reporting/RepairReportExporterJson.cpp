#include "core/reporting/RepairReportExporter.h"

#include "core/reporting/RepairReportExporterInternal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/serialization/Json.h"

namespace videoeye {
namespace reporting {
namespace detail {

namespace {

using JsonValue = videoeye::JsonValue;

constexpr const char* kRepairSchemaVersion = "1.0";

JsonValue BuildTrackConservationArray(const std::vector<model::RepairTrackConservation>& records);
JsonValue BuildTrackVerificationArray(const std::vector<model::RepairTrackVerification>& tracks);
JsonValue BuildTrackSalvageArray(const std::vector<model::RepairTrackSalvageInfo>& tracks);
JsonValue BuildRecoveredSegments(const std::vector<model::RepairRecoveredSegment>& segments);
JsonValue BuildTimelineRepair(const model::RepairTimelineRepair& repair);

JsonValue JText(const std::string& value) {
    return JsonValue(value);
}

// 64 位整数统一写字符串：字节偏移 / 样本序号 / 包计数超过 2^53 时 JSON number 会丢精度。
JsonValue J64(uint64_t value) {
    return JsonValue(std::to_string(value));
}

JsonValue J64(int64_t value) {
    return JsonValue(std::to_string(value));
}

JsonValue JNum(double value) {
    if (!std::isfinite(value))
        return JsonValue();
    return JsonValue(value);
}

JsonValue JSeconds(const std::optional<double>& value) {
    return value.has_value() ? JNum(*value) : JsonValue();
}

JsonValue JOptString(const std::string& value) {
    return value.empty() ? JsonValue() : JsonValue(value);
}

JsonValue JOptInt(const std::optional<int>& value) {
    return value.has_value() ? JsonValue(static_cast<int>(*value)) : JsonValue();
}

JsonValue JOptU32(const std::optional<uint32_t>& value) {
    return value.has_value() ? JsonValue(static_cast<double>(*value)) : JsonValue();
}

JsonValue JOptU64(const std::optional<uint64_t>& value) {
    return value.has_value() ? J64(*value) : JsonValue();
}

JsonValue BuildByteExtent(const std::optional<model::RepairByteExtent>& extent) {
    if (!extent.has_value())
        return JsonValue();
    JsonValue object = JsonValue::MakeObject();
    object.Set("begin", J64(extent->begin));
    object.Set("end", extent->known_end ? J64(extent->end) : JsonValue());
    object.Set("known_end", JsonValue(extent->known_end));
    return object;
}

JsonValue BuildLocation(const model::DamageLocation& location) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("bytes", BuildByteExtent(location.bytes));
    object.Set("stream_index", JOptInt(location.stream_index));
    object.Set("track_id", JOptU32(location.track_id));
    object.Set("packet_ordinal", JOptU64(location.packet_ordinal));
    object.Set("sample_ordinal", JOptU64(location.sample_ordinal));
    object.Set("frame_ordinal", JOptU64(location.frame_ordinal));
    object.Set("item_count", JOptU64(location.item_count));
    object.Set("structure_path", JOptString(location.structure_path));
    object.Set("field", JOptString(location.field_name));
    object.Set("pts", location.pts.has_value() ? J64(*location.pts) : JsonValue());
    object.Set("dts", location.dts.has_value() ? J64(*location.dts) : JsonValue());
    if (location.time_base_num.has_value() && location.time_base_den.has_value())
        object.Set("time_base",
                   JsonValue(std::to_string(*location.time_base_num) + "/" + std::to_string(*location.time_base_den)));
    object.Set("source_seconds", JSeconds(location.source_seconds));
    object.Set("estimated_seconds", JSeconds(location.estimated_seconds));
    object.Set("output_seconds", JSeconds(location.output_seconds));
    object.Set("precision", JText(model::ToString(location.precision)));
    object.Set("provenance", JOptString(location.provenance));
    return object;
}

JsonValue BuildFinding(const model::DamageFinding& finding) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("code", JText(finding.code));
    object.Set("detector", JText(finding.detector));
    object.Set("layer", JText(model::ToString(finding.layer)));
    object.Set("severity", JText(model::ToString(finding.severity)));
    object.Set("confidence", JText(model::ToString(finding.confidence)));
    object.Set("location", BuildLocation(finding.location));
    object.Set("evidence", JText(finding.evidence));
    object.Set("hypothesis", JOptString(finding.hypothesis));
    object.Set("cause_issue_id", JOptString(finding.cause_issue_id));
    JsonValue actions = JsonValue::MakeArray();
    for (model::RepairAction action : finding.candidate_actions)
        actions.PushBack(JText(model::ToString(action)));
    object.Set("candidate_actions", actions);
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& item : finding.limitations)
        limitations.PushBack(JText(item));
    object.Set("limitations", limitations);
    return object;
}

JsonValue BuildFindings(const std::vector<model::DamageFinding>& findings) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& finding : findings)
        array.PushBack(BuildFinding(finding));
    return array;
}

JsonValue BuildCheck(const model::RepairCheck& check) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("name", JText(check.name));
    object.Set("layer", JText(model::ToString(check.layer)));
    object.Set("status", JText(model::ToString(check.status)));
    object.Set("detail", JText(check.detail));
    object.Set("cost_ms", J64(check.cost_ms));
    return object;
}

JsonValue BuildChecks(const std::vector<model::RepairCheck>& checks) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& check : checks)
        array.PushBack(BuildCheck(check));
    return array;
}

JsonValue BuildStringArray(const std::vector<std::string>& items) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& item : items)
        array.PushBack(JText(item));
    return array;
}

JsonValue BuildCoverage(const model::RepairCoverage& coverage) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("bytes_scanned", J64(coverage.bytes_scanned));
    object.Set("packets_scanned", J64(coverage.packets_scanned));
    object.Set("frames_scanned", J64(coverage.frames_scanned));
    object.Set("time_scanned_seconds", JNum(coverage.time_scanned_seconds));
    object.Set("reached_eof", JsonValue(coverage.reached_eof));
    object.Set("truncated_by_budget", JsonValue(coverage.truncated_by_budget));
    object.Set("skipped_ranges", BuildStringArray(coverage.skipped_ranges));
    object.Set("unsupported_items", BuildStringArray(coverage.unsupported_items));
    object.Set("limitations", BuildStringArray(coverage.limitations));
    return object;
}

// 源侧样本数基线：让报告读者能自己核对"实际写入包数"有没有少。
JsonValue BuildExpectedTracks(const std::vector<model::RepairExpectedTrack>& tracks) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& track : tracks) {
        JsonValue object = JsonValue::MakeObject();
        object.Set("track_id", JsonValue(static_cast<int>(track.track_id)));
        object.Set("sample_count", J64(track.sample_count));
        object.Set("codec_hint", JOptString(track.codec_hint));
        object.Set("provenance", JText(track.provenance));
        array.PushBack(std::move(object));
    }
    return array;
}

JsonValue BuildInput(const model::RepairInputSnapshot& input) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("path", JText(input.path));
    object.Set("size_bytes", J64(input.size_bytes));
    object.Set("mtime_epoch_seconds", J64(input.mtime_epoch_seconds));
    object.Set("signature", JOptString(input.signature));
    object.Set("content_hash", JOptString(input.content_hash));
    object.Set("hash_method", JText(input.hash_method));
    object.Set("hashed_bytes", J64(input.hashed_bytes));
    return object;
}

JsonValue BuildCapabilityBoundaryArray(const std::vector<model::RepairCapabilityBoundary>& boundaries) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& boundary : boundaries) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("code", JText(boundary.code));
        node.Set("status", JText(boundary.status));
        node.Set("status_label", JText(boundary.status_label));
        node.Set("status_headline", JText(boundary.status_headline));
        node.Set("covered_scope", BuildStringArray(boundary.covered_scope));
        node.Set("not_covered_scope", BuildStringArray(boundary.not_covered_scope));
        node.Set("preconditions", BuildStringArray(boundary.preconditions));
        node.Set("unrecoverable_scope", BuildStringArray(boundary.unrecoverable_scope));
        node.Set("timeline_impact", JText(boundary.timeline_impact));
        node.Set("quality_risks", BuildStringArray(boundary.quality_risks));
        node.Set("evidence", JText(boundary.evidence));
        node.Set("trigger_findings", BuildStringArray(boundary.trigger_findings));
        array.PushBack(node);
    }
    return array;
}

JsonValue BuildDiagnosis(const model::RepairDiagnosis& diagnosis) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("diagnosis_id", JText(diagnosis.diagnosis_id));
    object.Set("openable", JsonValue(diagnosis.openable));
    object.Set("container_known", JsonValue(diagnosis.container_known));
    object.Set("moov_present", JsonValue(diagnosis.moov_present));
    object.Set("fragmented", JsonValue(diagnosis.fragmented));
    object.Set("summary", JText(diagnosis.summary));
    object.Set("blocking_reasons", BuildStringArray(diagnosis.blocking_reasons));
    object.Set("checks", BuildChecks(diagnosis.checks));
    object.Set("findings", BuildFindings(diagnosis.findings));
    object.Set("coverage", BuildCoverage(diagnosis.coverage));
    object.Set("expected_tracks", BuildExpectedTracks(diagnosis.expected_tracks));
    object.Set("track_salvage", BuildTrackSalvageArray(diagnosis.track_salvage));
    object.Set("capability_boundaries", BuildCapabilityBoundaryArray(diagnosis.capability_boundaries));
    JsonValue candidates = JsonValue::MakeArray();
    for (model::RepairAction action : diagnosis.candidate_actions)
        candidates.PushBack(JText(model::ToString(action)));
    object.Set("candidate_actions", candidates);
    return object;
}

JsonValue BuildPlan(const model::RepairPlan& plan) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("plan_id", JText(plan.plan_id));
    object.Set("diagnosis_id", JText(plan.diagnosis_id));
    object.Set("mode", JText(model::ToString(plan.mode)));
    object.Set("feasible", JsonValue(plan.feasible));
    object.Set("infeasible_reason", JOptString(plan.infeasible_reason));
    object.Set("expected_output_extension", JText(plan.expected_output_extension));
    object.Set("salvage_end_seconds", JSeconds(plan.salvage_end_seconds));
    object.Set("preconditions", BuildStringArray(plan.global_preconditions));

    JsonValue actions = JsonValue::MakeArray();
    for (const auto& action : plan.actions) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("action", JText(model::ToString(action.action)));
        node.Set("display_name", JText(model::DisplayName(action.action)));
        node.Set("description", JText(action.description));
        node.Set("available", JsonValue(action.available));
        node.Set("unavailable_reason", JOptString(action.unavailable_reason));
        node.Set("capability_boundary", JOptString(action.capability_boundary));
        node.Set("expected_effect", JText(action.expected_effect));
        node.Set("risk", JText(action.risk));
        JsonValue deps = JsonValue::MakeArray();
        for (model::RepairAction dependency : action.depends_on)
            deps.PushBack(JText(model::ToString(dependency)));
        node.Set("depends_on", deps);
        actions.PushBack(node);
    }
    object.Set("actions", actions);
    return object;
}

JsonValue BuildExecution(const model::RepairActionExecution& execution) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("action", JText(model::ToString(execution.action)));
    object.Set("attempted", JsonValue(execution.attempted));
    object.Set("succeeded", JsonValue(execution.succeeded));
    object.Set("detail", JText(execution.detail));
    object.Set("error", JOptString(execution.error));
    object.Set("packets_read", J64(execution.packets_read));
    object.Set("packets_written", J64(execution.packets_written));
    object.Set("bytes_written", J64(execution.bytes_written));
    object.Set("output_start_seconds", JSeconds(execution.output_start_seconds));
    object.Set("output_end_seconds", JSeconds(execution.output_end_seconds));
    object.Set("input_video_payload_hash", JOptU64(execution.input_video_payload_hash));
    object.Set("input_video_packet_count", J64(execution.input_video_packet_count));
    return object;
}

JsonValue BuildVerification(const model::RepairVerification& verification) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("level", JText(model::ToString(verification.level)));
    object.Set("status", JText(model::ToString(verification.status)));
    object.Set("checks", BuildChecks(verification.checks));
    object.Set("decoded_frames", J64(verification.decoded_frames));
    object.Set("decode_errors", J64(verification.decode_errors));
    object.Set("corrupt_packets", J64(verification.corrupt_packets));
    object.Set("corrupt_frames", J64(verification.corrupt_frames));
    object.Set("error_recovery_frames", J64(verification.error_recovery_frames));
    object.Set("valid_frames", J64(verification.valid_frames));
    object.Set("frame_marker_evidence", JText(verification.frame_marker_evidence));
    object.Set("marked_frames", J64(verification.marked_frames));
    object.Set("frame_marker_limitations", BuildStringArray(verification.frame_marker_limitations));
    object.Set("structure_only", JsonValue(verification.structure_only));
    object.Set("expected_duration_seconds", JNum(verification.expected_duration_seconds));
    object.Set("observed_duration_seconds", JNum(verification.observed_duration_seconds));
    object.Set("duration_delta_seconds", JNum(verification.duration_delta_seconds));
    object.Set("timeline_comparable", JsonValue(verification.timeline_comparable));
    object.Set("timeline_mismatch", JsonValue(verification.timeline_mismatch));
    object.Set("timeline_checks", BuildStringArray(verification.timeline_checks));
    object.Set("av_sync_checked", JsonValue(verification.av_sync_checked));
    object.Set("av_sync_start_delta_seconds", JNum(verification.av_sync_start_delta_seconds));
    object.Set("av_sync_end_delta_seconds", JNum(verification.av_sync_end_delta_seconds));
    object.Set("av_sync_drift_seconds", JNum(verification.av_sync_drift_seconds));
    object.Set("av_sync_status", JText(verification.av_sync_status));
    object.Set("per_track", BuildTrackVerificationArray(verification.per_track));
    object.Set("seek_checks", J64(verification.seek_checks));
    object.Set("seek_passes", J64(verification.seek_passes));
    object.Set("decode_scope", JText(verification.decode_scope));
    object.Set("residual_findings", BuildFindings(verification.residual_findings));
    object.Set("evidence", JText(verification.evidence));
    return object;
}

// 阶段 6 / 切片 J：transcode.inspected=false 时所有明细必须为空，
// 让「没探测过」在 JSON 里也能和「探测过且无损失」区分开。
JsonValue BuildTranscodeFidelity(const model::RepairTranscodeFidelity& transcode) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("inspected", JsonValue(transcode.inspected));
    object.Set("source_pixel_format", JText(transcode.source_pixel_format));
    object.Set("output_pixel_format", JText(transcode.output_pixel_format));
    object.Set("source_bit_depth", JsonValue(transcode.source_bit_depth));
    object.Set("output_bit_depth", JsonValue(transcode.output_bit_depth));
    object.Set("source_width", JsonValue(transcode.source_width));
    object.Set("source_height", JsonValue(transcode.source_height));
    object.Set("color_primaries", JText(transcode.color_primaries));
    object.Set("color_transfer", JText(transcode.color_transfer));
    object.Set("color_space", JText(transcode.color_space));
    object.Set("color_range", JText(transcode.color_range));
    object.Set("chroma_location", JText(transcode.chroma_location));
    object.Set("sample_aspect_ratio", JText(transcode.sample_aspect_ratio));
    object.Set("rotation_degrees", JNum(transcode.rotation_degrees));
    object.Set("has_display_matrix", JsonValue(transcode.has_display_matrix));
    object.Set("has_hdr_metadata", JsonValue(transcode.has_hdr_metadata));
    object.Set("resolution_changed_frames", J64(transcode.resolution_changed_frames));
    object.Set("all_properties_preserved", JsonValue(transcode.all_properties_preserved));
    // 切片 O：编码器事实是机读字段，不是文案。LLM / 脚本判断「这份产物到底是谁编的」
    // 不该去正则匹配 limitations 里的自由文本。
    object.Set("encoder_preferred", JText(transcode.encoder_preferred));
    object.Set("encoder_used", JText(transcode.encoder_used));
    object.Set("encoder_fallback", JsonValue(transcode.encoder_fallback));
    object.Set("source_profile", JText(transcode.source_profile));
    object.Set("output_profile", JText(transcode.output_profile));
    object.Set("encoder_note", JText(transcode.encoder_note));
    object.Set("profile_note", JText(transcode.profile_note));
    // 切片 P：音画起点差是实测值，缺证据时留 null，不能用 0 冒充「已对齐」。
    object.Set("av_start_offset_seconds", JSeconds(transcode.av_start_offset_seconds));
    object.Set("av_start_offset_preserved", JsonValue(transcode.av_start_offset_preserved));
    object.Set("av_sync_note", JText(transcode.av_sync_note));
    // 切片 Q：容器级 side data 的三段事实分开落 —— 拷贝动作 / 产物实测 / 结论。
    // 合成一个布尔会让「没查」和「查了没有」长得一样。
    object.Set("display_matrix_attached", JsonValue(transcode.display_matrix_attached));
    object.Set("output_has_display_matrix", JsonValue(transcode.output_has_display_matrix));
    object.Set("output_rotation_degrees", JNum(transcode.output_rotation_degrees));
    object.Set("hdr_metadata_attached", JsonValue(transcode.hdr_metadata_attached));
    object.Set("output_has_hdr_metadata", JsonValue(transcode.output_has_hdr_metadata));
    object.Set("hdr_inherit_blocked_by_bit_depth", JsonValue(transcode.hdr_inherit_blocked_by_bit_depth));
    object.Set("side_data_output_measured", JsonValue(transcode.side_data_output_measured));
    object.Set("display_matrix_note", JText(transcode.display_matrix_note));
    object.Set("hdr_metadata_note", JText(transcode.hdr_metadata_note));
    object.Set("unverified_properties", BuildStringArray(transcode.unverified_properties));
    object.Set("preserved_properties", BuildStringArray(transcode.preserved_properties));
    object.Set("lost_properties", BuildStringArray(transcode.lost_properties));
    // 切片 T：轨级决策。机读字段是 action / reason_code（稳定标识），text 只给人看。
    // 覆盖自证靠 decision_count 与 input_stream_count 两个数，缺一不可 ——
    // 只给决策数组的话，「少了一条」在 JSON 里根本看不出来。
    {
        JsonValue decisions = JsonValue::MakeArray();
        for (const auto& decision : transcode.track_decisions) {
            JsonValue node = JsonValue::MakeObject();
            node.Set("input_stream_index", JsonValue(decision.input_stream_index));
            node.Set("kind", JText(decision.kind));
            node.Set("source_codec", JText(decision.source_codec));
            node.Set("action", JText(decision.action));
            node.Set("reason_code", JText(decision.reason_code));
            node.Set("reason", JText(decision.reason));
            // 切片 V：只有重编码轨会填目标编码，其余为空字符串（不是缺字段 ——
            // 缺字段会让消费方分不清「这台机器没这功能」和「这条轨本来就是复制」）。
            node.Set("target_codec", JText(decision.target_codec));
            node.Set("text", JText(decision.text));
            decisions.PushBack(node);
        }
        object.Set("track_decisions", decisions);
    }
    object.Set("track_decision_input_streams", JsonValue(transcode.track_decision_input_streams));
    object.Set("track_decision_count", JsonValue(static_cast<int>(transcode.track_decisions.size())));
    object.Set("track_decision_summary", JText(transcode.track_decision_summary));
    object.Set("track_decision_note", JText(transcode.track_decision_note));
    return object;
}

JsonValue BuildSyntheticFill(const model::RepairSyntheticFill& synthetic) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("inspected", JsonValue(synthetic.inspected));
    object.Set("requested", JsonValue(synthetic.requested));
    // 切片 Y：用户要的填补内容（black_frame / repeated_frame）。「要的」与逐处
    // `gaps[].synthetic_kind`（实际填的）分开落 —— 两者在退回黑帧时不一致。
    object.Set("content", JText(synthetic.content));
    object.Set("basis", JText(synthetic.basis));
    object.Set("gaps_detected", J64(synthetic.gaps_detected));
    object.Set("gaps_refused", J64(synthetic.gaps_refused));
    object.Set("frames_inserted", J64(synthetic.frames_inserted));
    object.Set("fallback_black_frames", J64(synthetic.fallback_black_frames));
    object.Set("seconds_inserted", JsonValue(synthetic.seconds_inserted));
    object.Set("frames_without_source_pts", J64(synthetic.frames_without_source_pts));
    object.Set("summary", JText(synthetic.summary));
    object.Set("note", JText(synthetic.note));
    JsonValue gaps = JsonValue::MakeArray();
    for (const auto& gap : synthetic.gaps) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("after_decoded_frames", J64(static_cast<std::int64_t>(gap.after_decoded_frames)));
        node.Set("source_position_seconds", JsonValue(gap.source_position_seconds));
        node.Set("gap_seconds", JsonValue(gap.gap_seconds));
        node.Set("missing_frames", J64(gap.missing_frames));
        node.Set("inserted_frames", J64(gap.inserted_frames));
        node.Set("action", JText(gap.action));
        node.Set("reason_code", JText(gap.reason_code));
        // 逐处自描述：这一处填的是黑帧还是重复画面。单条记录离开上下文也能读懂。
        node.Set("synthetic_kind", JText(gap.synthetic_kind));
        node.Set("text", JText(gap.text));
        gaps.PushBack(node);
    }
    object.Set("gaps", gaps);
    return object;
}

JsonValue BuildSyntheticAudioFill(const model::RepairSyntheticAudioFill& fill) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("input_stream_index", JsonValue(fill.input_stream_index));
    object.Set("codec", JText(fill.codec));
    object.Set("coding_mode", JText(fill.coding_mode));
    object.Set("inspected", JsonValue(fill.inspected));
    object.Set("requested", JsonValue(fill.requested));
    object.Set("basis", JText(fill.basis));
    object.Set("gaps_detected", J64(fill.gaps_detected));
    object.Set("gaps_refused", J64(fill.gaps_refused));
    object.Set("samples_inserted", J64(fill.samples_inserted));
    object.Set("seconds_inserted", JsonValue(fill.seconds_inserted));
    object.Set("packets_without_duration", J64(static_cast<std::int64_t>(fill.packets_without_duration)));
    object.Set("summary", JText(fill.summary));
    object.Set("note", JText(fill.note));
    JsonValue gaps = JsonValue::MakeArray();
    for (const auto& gap : fill.gaps) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("after_audio_frames", J64(static_cast<std::int64_t>(gap.after_audio_frames)));
        node.Set("source_position_seconds", JsonValue(gap.source_position_seconds));
        node.Set("gap_seconds", JsonValue(gap.gap_seconds));
        node.Set("missing_samples", J64(gap.missing_samples));
        node.Set("inserted_samples", J64(gap.inserted_samples));
        node.Set("action", JText(gap.action));
        node.Set("reason_code", JText(gap.reason_code));
        node.Set("text", JText(gap.text));
        gaps.PushBack(node);
    }
    object.Set("gaps", gaps);
    return object;
}

JsonValue BuildFidelity(const model::RepairFidelity& fidelity) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("video", JText(model::ToString(fidelity.video)));
    object.Set("audio", JText(model::ToString(fidelity.audio)));
    object.Set("video_reencoded", JsonValue(fidelity.video_reencoded));
    object.Set("audio_reencoded", JsonValue(fidelity.audio_reencoded));
    object.Set("synthetic_frames_inserted", JsonValue(fidelity.synthetic_frames_inserted));
    object.Set("synthetic_frame_count", J64(fidelity.synthetic_frame_count));
    object.Set("synthetic", BuildSyntheticFill(fidelity.synthetic));
    JsonValue synthetic_audio = JsonValue::MakeArray();
    for (const auto& fill : fidelity.synthetic_audio)
        synthetic_audio.PushBack(BuildSyntheticAudioFill(fill));
    object.Set("synthetic_audio", synthetic_audio);
    object.Set("timeline_modified", JsonValue(fidelity.timeline_modified));
    object.Set("timeline_status", JText(fidelity.timeline_status));
    object.Set("timeline_note", JText(fidelity.timeline_note));
    object.Set("content_completeness", JText(fidelity.content_completeness));
    object.Set("original_content_recovery_ratio", JSeconds(fidelity.original_content_recovery_ratio));
    object.Set("perceptual_fidelity", JText(fidelity.perceptual_fidelity));
    object.Set("reference_compatibility", JText(fidelity.reference_compatibility));
    object.Set("borrowed_parameters", BuildStringArray(fidelity.borrowed_parameters));
    object.Set("omitted_items", BuildStringArray(fidelity.omitted_items));
    object.Set("limitations", BuildStringArray(fidelity.limitations));
    object.Set("transcode", BuildTranscodeFidelity(fidelity.transcode));
    return object;
}

JsonValue BuildTrackSalvageArray(const std::vector<model::RepairTrackSalvageInfo>& tracks) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& track : tracks) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("track_id", JsonValue(static_cast<int>(track.track_id)));
        node.Set("input_stream_index", JsonValue(track.input_stream_index));
        node.Set("kind", JText(track.kind));
        node.Set("salvageable", JsonValue(track.salvageable));
        node.Set("evidence", JText(track.evidence));
        array.PushBack(node);
    }
    return array;
}

JsonValue BuildRecoveredSegments(const std::vector<model::RepairRecoveredSegment>& segments) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& segment : segments) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("index", JsonValue(static_cast<int>(segment.index)));
        node.Set("input_start_seconds", JNum(segment.input_start_seconds));
        node.Set("input_end_seconds", JNum(segment.input_end_seconds));
        node.Set("output_start_seconds", JNum(segment.output_start_seconds));
        node.Set("output_end_seconds", JNum(segment.output_end_seconds));
        node.Set("packets_written", J64(segment.packets_written));
        node.Set("resumed_after_damage", JsonValue(segment.resumed_after_damage));
        node.Set("skipped_before_seconds", JNum(segment.skipped_before_seconds));
        // 恢复点来源单独落机读码：TXT/HTML 的文案可以改，JSON 契约不能漂。
        node.Set("recovery_evidence", JText(model::ToString(segment.recovery_evidence)));
        node.Set("recovery_point", JOptString(segment.recovery_point));
        array.PushBack(node);
    }
    return array;
}

// 损失区间：与 recovered_segments 一一对应的「跳过段」视图。字节边界拿不到时不写
// 这两个键，绝不填 0 冒充起点。
JsonValue BuildLostRanges(const std::vector<model::RepairLostRange>& ranges) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& range : ranges) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("input_start_seconds", JNum(range.input_start_seconds));
        node.Set("input_end_seconds", JNum(range.input_end_seconds));
        node.Set("duration_seconds", JNum(range.DurationSeconds()));
        if (range.byte_start.has_value())
            node.Set("byte_start", J64(*range.byte_start));
        if (range.byte_end.has_value())
            node.Set("byte_end", J64(*range.byte_end));
        node.Set("reason", JText(range.reason));
        node.Set("evidence", JText(range.evidence));
        node.Set("recoverable", JsonValue(range.recoverable));
        array.PushBack(node);
    }
    return array;
}

// 样本层摘要：total_samples / total_bytes 是全量实测值，retained_detail 只是
// 明细缓存保留条数。available=false 表示本次执行没有接入账本，不能读成「零样本」。
JsonValue BuildSampleLedger(const model::RepairSampleLedgerSummary& ledger, const std::vector<std::string>& problems) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("available", JsonValue(ledger.available));
    object.Set("total_samples", J64(ledger.total_samples));
    object.Set("total_bytes", J64(ledger.total_bytes));
    object.Set("retained_detail", J64(ledger.retained_detail));
    object.Set("dropped_detail", J64(ledger.dropped_detail));
    object.Set("detail_truncated", JsonValue(ledger.detail_truncated));
    object.Set("by_track_count", J64(ledger.by_track_count));
    object.Set("by_segment_count", J64(ledger.by_segment_count));
    object.Set("verified_samples", J64(ledger.verified_samples));
    object.Set("inferred_samples", J64(ledger.inferred_samples));
    object.Set("decoded_ok_samples", J64(ledger.decoded_ok_samples));
    object.Set("damaged_samples", J64(ledger.damaged_samples));
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& text : ledger.limitations)
        limitations.PushBack(JText(text));
    object.Set("limitations", limitations);
    JsonValue issues = JsonValue::MakeArray();
    for (const auto& text : problems)
        issues.PushBack(JText(text));
    object.Set("conservation_problems", issues);
    return object;
}

// 切片 C：参考样片辅助重建的借用清单与核验结论。三格式必须同一结论，
// 不能只在 JSON 里说「借了参数」而 TXT/HTML 只报「已修复」。
JsonValue BuildReferenceAssist(const model::RepairReferenceAssist& assist) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("used", JsonValue(assist.used));
    object.Set("reference_name", JOptString(assist.reference_name));
    object.Set("compatibility", JOptString(assist.compatibility));
    object.Set("compatibility_reason", JOptString(assist.compatibility_reason));
    object.Set("layout_evidence", JOptString(assist.layout_evidence));
    object.Set("timescale_check", JOptString(assist.timescale_check));
    JsonValue borrowed = JsonValue::MakeArray();
    for (const auto& text : assist.borrowed_parameters)
        borrowed.PushBack(JText(text));
    object.Set("borrowed_parameters", borrowed);
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& text : assist.limitations)
        limitations.PushBack(JText(text));
    object.Set("limitations", limitations);
    return object;
}

JsonValue BuildTimelineRepair(const model::RepairTimelineRepair& repair) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("attempted", JsonValue(repair.attempted));
    object.Set("status", JText(repair.status));
    object.Set("gap_removed", JsonValue(repair.gap_removed));
    object.Set("removed_gap_seconds", JNum(repair.removed_gap_seconds));
    object.Set("timestamp_regressions", J64(repair.timestamp_regressions));
    object.Set("timestamp_duplicates", J64(repair.timestamp_duplicates));
    object.Set("missing_timestamps", J64(repair.missing_timestamps));
    object.Set("synthesized_timestamps", J64(repair.synthesized_timestamps));
    object.Set("rewritten_timestamps", J64(repair.rewritten_timestamps));
    object.Set("note", JText(repair.note));
    return object;
}

// 显示顺序（切片 E）：analyzed / available / ctts_written 三个标志分开落，
// 因为"跑过测量"、"测量给了结论"、"产物里真写了 ctts" 是三件不同的事。
JsonValue BuildDisplayOrder(const model::RepairDisplayOrderSummary& order) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("analyzed", JsonValue(order.analyzed));
    object.Set("available", JsonValue(order.available));
    object.Set("unavailable_reason", JOptString(order.unavailable_reason));
    object.Set("codec", JOptString(order.codec));
    object.Set("order_source", JOptString(order.order_source));
    object.Set("basis", JOptString(order.basis));
    object.Set("confidence", JOptString(order.confidence));
    object.Set("duration_source", JText(order.duration_source));
    object.Set("timescale", JsonValue(static_cast<int>(order.timescale)));
    object.Set("sample_delta", JsonValue(static_cast<int>(order.sample_delta)));
    object.Set("frames", J64(order.frames));
    object.Set("frames_observed", J64(order.frames_observed));
    object.Set("truncated", JsonValue(order.truncated));
    object.Set("rap_segments", J64(order.rap_segments));
    object.Set("reordered_frames", J64(order.reordered_frames));
    object.Set("max_reorder", J64(order.max_reorder));
    object.Set("ctts_required", JsonValue(order.ctts_required));
    object.Set("ctts_written", JsonValue(order.ctts_written));
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& text : order.limitations)
        limitations.PushBack(JText(text));
    object.Set("limitations", limitations);
    return object;
}

JsonValue BuildTimelineBasis(const model::RepairTimelineBasis& basis) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("mode", JText(basis.mode));
    object.Set("frame_rate", JText(basis.frame_rate));
    object.Set("constant", JsonValue(basis.constant));
    object.Set("vfr_declared", JsonValue(basis.vfr_declared));
    object.Set("detail", JText(basis.detail));
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& text : basis.limitations)
        limitations.PushBack(JText(text));
    object.Set("limitations", limitations);
    return object;
}

JsonValue BuildTrackCoverage(const model::RepairTrackCoverageSummary& coverage) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("available", JsonValue(coverage.available));
    object.Set("complete", JsonValue(coverage.complete));
    object.Set("unavailable_reason", JOptString(coverage.unavailable_reason));
    object.Set("common_span_known", JsonValue(coverage.common_span_known));
    object.Set("common_start_seconds", JNum(coverage.common_start_seconds));
    object.Set("common_end_seconds", JNum(coverage.common_end_seconds));
    object.Set("common_span_note", JOptString(coverage.common_span_note));
    JsonValue tracks = JsonValue::MakeArray();
    for (const auto& track : coverage.tracks) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("output_stream_index", JsonValue(track.output_stream_index));
        node.Set("track_id", JsonValue(static_cast<int>(track.track_id)));
        node.Set("kind", JText(track.kind));
        node.Set("codec", JOptString(track.codec));
        node.Set("samples", J64(track.samples));
        node.Set("samples_without_timestamp", J64(track.samples_without_timestamp));
        node.Set("span_known", JsonValue(track.span_known));
        node.Set("first_seconds", JNum(track.first_seconds));
        node.Set("last_seconds", JNum(track.last_seconds));
        node.Set("typical_interval_seconds", JNum(track.typical_interval_seconds));
        node.Set("gap_count", J64(track.gap_count));
        node.Set("gap_seconds", JNum(track.gap_seconds));
        node.Set("gaps_truncated", JsonValue(track.gaps_truncated));
        JsonValue gaps = JsonValue::MakeArray();
        for (const auto& gap : track.gaps) {
            JsonValue item = JsonValue::MakeObject();
            item.Set("start_seconds", JNum(gap.start_seconds));
            item.Set("end_seconds", JNum(gap.end_seconds));
            item.Set("duration_seconds", JNum(gap.DurationSeconds()));
            gaps.PushBack(item);
        }
        node.Set("gaps", gaps);
        tracks.PushBack(node);
    }
    object.Set("tracks", tracks);
    JsonValue limitations = JsonValue::MakeArray();
    for (const auto& text : coverage.limitations)
        limitations.PushBack(JText(text));
    object.Set("limitations", limitations);
    return object;
}

JsonValue BuildTrackConservationArray(const std::vector<model::RepairTrackConservation>& records) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& record : records) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("track_id", JsonValue(static_cast<int>(record.track_id)));
        node.Set("input_stream_index", JsonValue(record.input_stream_index));
        node.Set("output_stream_index", JsonValue(record.output_stream_index));
        node.Set("kind", JText(record.kind));
        node.Set("expected_samples", J64(record.expected_samples));
        node.Set("packets_written", J64(record.packets_written));
        node.Set("status", JText(record.status));
        node.Set("relation", JText(record.relation));
        node.Set("note", JOptString(record.note));
        array.PushBack(node);
    }
    return array;
}

JsonValue BuildTrackVerificationArray(const std::vector<model::RepairTrackVerification>& tracks) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& track : tracks) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("track_id", JsonValue(static_cast<int>(track.track_id)));
        node.Set("output_stream_index", JsonValue(track.output_stream_index));
        node.Set("kind", JText(track.kind));
        node.Set("status", JText(model::ToString(track.status)));
        node.Set("verified", JsonValue(track.verified));
        node.Set("packets", J64(track.packets));
        node.Set("frames", J64(track.frames));
        node.Set("errors", J64(track.errors));
        node.Set("corrupt_packets", J64(track.corrupt_packets));
        node.Set("corrupt_frames", J64(track.corrupt_frames));
        node.Set("error_recovery_frames", J64(track.error_recovery_frames));
        node.Set("valid_frames", J64(track.valid_frames));
        node.Set("duration_seconds", JNum(track.duration_seconds));
        node.Set("scope", JOptString(track.scope));
        node.Set("detail", JOptString(track.detail));
        array.PushBack(node);
    }
    return array;
}

JsonValue BuildArtifacts(const std::vector<model::RepairArtifact>& artifacts) {
    JsonValue array = JsonValue::MakeArray();
    for (const auto& artifact : artifacts) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("role", JText(artifact.role));
        node.Set("path", JText(artifact.path));
        node.Set("mime", JText(artifact.mime));
        node.Set("stored_range", JOptString(artifact.stored_range));
        array.PushBack(node);
    }
    return array;
}

// 切片 L：本次明确未恢复项。JSON 与 TXT/HTML 走同一份 items，
// available=false / items 为空都要显式落字段，不许静默省略。
JsonValue BuildDeclaredExclusionsJson(const model::RepairDeclaredExclusions& declared) {
    JsonValue object = JsonValue::MakeObject();
    object.Set("available", JsonValue(declared.available));
    object.Set("unavailable_reason", JOptString(declared.unavailable_reason));
    JsonValue items = JsonValue::MakeArray();
    for (const auto& item : declared.items) {
        JsonValue node = JsonValue::MakeObject();
        node.Set("code", JText(item.code));
        node.Set("title", JText(item.title));
        node.Set("scope", JText(item.scope));
        node.Set("status", JText(item.status));
        node.Set("applies_to", JText(item.applies_to));
        node.Set("trigger_facts", BuildStringArray(item.trigger_facts));
        node.Set("consequence", JText(item.consequence));
        node.Set("evidence", JText(item.evidence));
        items.PushBack(node);
    }
    object.Set("items", items);
    object.Set("limitations", BuildStringArray(declared.limitations));
    return object;
}

} // namespace

JsonValue BuildResultJson(const model::RepairResult& result) {
    JsonValue root = JsonValue::MakeObject();
    root.Set("schema_version", JText(kRepairSchemaVersion));
    root.Set("generator", JText("VideoEye repair"));
    root.Set("result_id", JText(result.result_id));
    root.Set("request_id", JText(result.request_id));
    root.Set("plan_id", JOptString(result.plan_id));
    root.Set("diagnosis_id", JOptString(result.diagnosis_id));
    root.Set("created_at", JText(result.created_at_iso8601));
    root.Set("status", JText(model::ToString(result.status)));
    root.Set("status_text", JText(model::DisplayName(result.status)));
    root.Set("summary", JText(result.summary));
    root.Set("error", JOptString(result.error));
    root.Set("ffmpeg_version", JOptString(result.ffmpeg_version));

    JsonValue output = JsonValue::MakeObject();
    output.Set("path", JOptString(result.output_path));
    output.Set("published", JsonValue(result.output_published));
    output.Set("container", JOptString(result.output_container));
    root.Set("output", output);

    root.Set("input", BuildInput(result.input));
    root.Set("reference_input", BuildInput(result.reference_input));
    root.Set("reference_snapshot_valid", JsonValue(result.reference_snapshot_valid));
    root.Set("input_check_method", JText(result.input_check_method));
    root.Set("diagnosis", BuildDiagnosis(result.diagnosis));
    root.Set("plan", BuildPlan(result.plan));

    JsonValue executions = JsonValue::MakeArray();
    for (const auto& execution : result.executions)
        executions.PushBack(BuildExecution(execution));
    root.Set("executions", executions);

    root.Set("verification", BuildVerification(result.verification));
    root.Set("fidelity", BuildFidelity(result.fidelity));
    root.Set("track_conservation", BuildTrackConservationArray(result.track_conservation));
    root.Set("sample_ledger", BuildSampleLedger(result.sample_ledger, result.sample_conservation_problems));
    root.Set("recovered_segments", BuildRecoveredSegments(result.recovered_segments));
    root.Set("lost_ranges", BuildLostRanges(result.lost_ranges));
    root.Set("track_coverage", BuildTrackCoverage(result.track_coverage));
    root.Set("reference_assist", BuildReferenceAssist(result.reference_assist));
    root.Set("timeline_repair", BuildTimelineRepair(result.timeline_repair));
    root.Set("display_order", BuildDisplayOrder(result.display_order));
    root.Set("timeline_basis", BuildTimelineBasis(result.timeline_basis));
    root.Set("declared_exclusions", BuildDeclaredExclusionsJson(result.declared_exclusions));
    root.Set("artifacts", BuildArtifacts(result.artifacts));
    root.Set("residual_findings", BuildFindings(result.residual_findings));
    return root;
}

} // namespace detail
} // namespace reporting
} // namespace videoeye
