#include "core/domain/model/SliceSeiInfo.h"

#include <cmath>

namespace videoeye {
namespace model {
namespace {

std::string Fixed(double v, int digits) {
    if (!(v == v))
        return "n/a"; // NaN
    char buf[32] = {0};
    std::snprintf(buf, sizeof(buf), "%.*f", digits, v);
    return std::string(buf);
}

} // namespace

std::string SeiSummary::Summary() const {
    if (!analyzed)
        return "未分析";
    std::string out = "SEI 消息 " + std::to_string(total_messages) + " 条";
    if (has_mastering_display) {
        out += " / MasteringDisplay(" + Fixed(max_display_mastering_luminance, 1) + " nits, min " +
               Fixed(min_display_mastering_luminance, 4) + ")";
    }
    if (has_content_light_level) {
        out += " / MaxCLL=" + std::to_string(max_content_light_level) +
               " MaxFALL=" + std::to_string(max_pic_average_light_level);
    }
    if (has_hdr10plus) {
        out += " / HDR10+ (" + std::to_string(hdr10plus_count) + " 条动态元数据)";
    }
    if (has_dolby_vision_rpu) {
        out += " / Dolby Vision RPU (" + std::to_string(dolby_vision_rpu_count) + " 个)";
    }
    if (has_film_grain) {
        out += " / FilmGrain(" + std::to_string(film_grain_count) + (film_grain_cancel_flag ? ", cancel)" : ")");
    }
    if (has_pic_timing) {
        out += " / pic_timing(" + std::to_string(pic_timing_count) + ")";
    }
    if (out.find('/') == std::string::npos) {
        out = "未检出 HDR 相关的 SEI（共 " + std::to_string(total_messages) + " 条消息）";
    }
    return out;
}

std::string SliceSummary::Summary() const {
    if (!analyzed)
        return "未分析";
    if (!supported) {
        return std::string("不支持：") + unsupported_reason;
    }
    std::string out = "slice " + std::to_string(slice_count) + " 个 (I=" + std::to_string(type_i) +
                      " P=" + std::to_string(type_p) + " B=" + std::to_string(type_b);
    if (type_other > 0)
        out += " other=" + std::to_string(type_other);
    out += ")";
    if (qp_valid) {
        out += " / QP=[" + std::to_string(qp_min) + ", " + std::to_string(qp_max) + "] avg=" + Fixed(qp_avg, 1);
        // ❗ 分母必须说出来。qp_min/max/avg 的分母是 qp_parsed_slices，而
        // slice_count 可能明显更大 —— VVC 的非 I slice 在 ref_pic_lists() /
        // pred_weight_table() 之后才轮到 sh_qp_delta，拿不到 QP 时只记类型。
        // 只报区间和均值，读到的人会以为这是全片逐帧曲线（而它可能只覆盖几个
        // IDR slice），这是"看着合理的假结论"，比没有更糟。
        if (qp_parsed_slices < slice_count) {
            out += "（覆盖 " + std::to_string(qp_parsed_slices) + "/" + std::to_string(slice_count) + " slice）";
        }
    } else {
        out += " / QP 不可用";
        if (!qp_unavailable_reason.empty()) {
            out += "（" + qp_unavailable_reason + "）";
        } else {
            out += "（缺少 PPS 的 pic_init_qp_minus26 基准）";
        }
    }
    return out;
}

std::string SliceSeiSummary::Summary() const {
    if (!analyzed)
        return "未分析";
    std::string out = slices.Summary() + " ; " + sei.Summary();
    if (truncated) {
        out += " [窗口截断，仅扫描前 " + std::to_string(packets_scanned) + " 个包]";
    }
    if (nal_length_mismatch_packets > 0) {
        out += " [NAL 长度前缀与配置不符：avcC/hvcC 声明 " + std::to_string(declared_nal_length_size) +
               " 字节，实际链在 " + std::to_string(detected_nal_length_size) + " 字节下自洽（" +
               std::to_string(nal_length_mismatch_packets) + " 个包）]";
    }
    return out;
}

} // namespace model
} // namespace videoeye
