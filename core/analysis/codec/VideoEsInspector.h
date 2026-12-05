#pragma once

// ==========================================================================
// 带内基本码流（Elementary Stream）巡检器：slice header + SEI —— C4
//
// 输入是一段**视频包头数据**（FFmpeg 的一个 AVPacket.data），不是 extradata。
// 逐包喂进来，累积 slice QP / slice type / SEI 元数据，到 Finish() 汇总。
//
// 为什么不放在 BitstreamAnalyzer 里：
//   BitstreamAnalyzer 的输入是 extradata（参数集），读一次就够；slice/SEI 只在
//   码流包里，必须逐包推进、还要有扫描上限。两者的输入、生命周期、失败语义都
//   不一样，塞一起只会互相污染（最典型的坑：把"extradata 里没这东西"当成
//   "这条流没有 SEI"）。
//
// ⚠️ 覆盖范围要说清楚：
//   * SEI     —— H.264 / HEVC / VVC 都能解（同一张 payloadType 表），主要盯
//                MDCV(137) / CLL(144) / HDR10+(T.35 4) / DV RPU(HEVC NAL 62)
//                / pic timing(1) / film grain(19)
//   * slice   —— H.264 全量（类型分布 + 逐 slice QP）；VVC 见下；HEVC 未做。
//                HEVC 的 slice_qp_delta 前面压着一整套 st_ref_pic_set() 与
//                NumPocTotalCurr 的推导，只做一半就会得到错位的 QP —— 那种数比
//                没有更糟，所以宁可不产出（supported=false + unsupported_reason
//                写明原因），也不要给一个看着合理的假值。
//   * VVC     —— 帧级 slice_type + **有条件**的 QP（见 VvcSliceHeader.h 的边界表）。
//                QP 只在"从 sh_slice_type 到 sh_qp_delta 位宽可证固定"时产出；
//                不满足时照样给类型分布，并把具体原因写进
//                SliceSummary::qp_unavailable_reason，而不是让 QP 一栏空着没人知道为什么。
//   * AV1     —— metadata OBU（CLL / MDCV / HDR10+ T.35），无 slice QP。
// ==========================================================================

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/analysis/codec/VvcSliceHeader.h"
#include "core/domain/model/BitstreamInfo.h"
#include "core/domain/model/SliceSeiInfo.h"
#include "core/media/codec/ExtradataTypes.h"

#include <functional>

namespace videoeye {

class VideoEsInspector {
public:
    struct Options {
        // 最多看多少个包。取前两三百个就够拿到稳定的 QP 分布与 SEI 密度，
        // 全文件扫一遍是纯粹的浪费（QP 曲线的细节在进入完整 GOP 后就重复了）。
        int max_packets = 300;
        // QP 曲线抽稀后的点数上限
        int max_curve_points = 600;
    };

    void Reset(int codec_id);
    void Reset(int codec_id, const Options& options);

    // NAL 的封装方式。
    //
    // ❗ 这个必须显式告诉巡检器：MP4/MOV/fMP4 的媒体包是 `[4 字节长度][NAL]`，
    // 一条起始码都没有。只按 Annex B 抽的话结果是**零个 NAL** —— 而零个 NAL
    // 在外部看来和"这段码流没有 slice/SEI"完全一样，是一整条功能的静默失效。
    enum class NalFraming {
        // 逐包判定，但**已知宽度优先**：给了 prefix_bytes 时先验证长度前缀链，
        // 链自洽就用它（封装配置比"头几个字节像起始码"更权威），否则再看起始码。
        // 宽度未知时先看起始码，再按 4 -> 2 -> 1 验证长度前缀链。
        Auto = 0,
        AnnexB,         // 强制按起始码切
        LengthPrefixed, // 强制按 prefix_bytes 宽度的长度前缀切
    };

    // prefix_bytes: 0 = 未知（Auto 时按 4 → 2 → 1 依次试）。
    // 宽度来自 avcC/hvcC 的 lengthSizeMinusOne + 1，调用方已解析过就直接给。
    void SetNalFraming(NalFraming framing, int prefix_bytes = 0);

    // 参数集已解出的情况下配置它们：slice QP 需要 PPS 的 init_qp 作基准，
    // slice header 的位偏移需要 SPS 的几个开关。拿不到也能跑，只是 QP 判为无效。
    //
    // ❗ 这里保存的是**一张按 ID 索引的表**，不是"最后见到的那一份"：
    // slice header 里的 pic_parameter_set_id 决定它到底该用哪套参数
    // （PPS -> seq_parameter_set_id -> SPS）。只留单份快照时，多 PPS 或中途
    // 切换参数集的码流会拿错基准算出一个"看着完全合理"的 QP —— 位宽/开关
    // 一旦不同还会让整条 slice header 从那儿开始错位。
    void SetH264ParameterSets(const model::H264SpsInfo& sps, const model::H264PpsInfo& pps);
    void SetHevcParameterSets(const model::HevcSpsInfo& sps, const model::HevcPpsInfo& pps);
    // VVC 的参数集必须**同时**给 SPS 与 PPS：slice_header 的地址宽度来自 PPS
    // （tile/subpic 划分），而 QP 基准 pps_pic_init_qp_minus26 也在 PPS，
    // 位宽/开关在 SPS。缺一份就只能给类型、给不了 QP。
    void SetVvcParameterSets(const model::VvcSpsInfo& sps, const model::VvcPpsInfo& pps);

    // 这个编码有没有可做的巡检（slice 或 SEI 至少占一样）
    bool enabled() const {
        return enabled_;
    }
    bool done() const {
        return done_;
    }

    // 喂一个视频包。返回 false 表示已经不作为（未启用 / 收工 / 见过够了）。
    bool Feed(const uint8_t* data, size_t size);

    // 收尾：算出 QP 的均值/最值与抽稀曲线
    void Finish();

    const model::SliceSeiSummary& result() const {
        return result_;
    }
    model::SliceSeiSummary& mutable_result() {
        return result_;
    }

private:
    // 记下"声明宽度与实际码流不符"（只在真正找到可用宽度时调用）
    void NoteNalLengthMismatch(int detected_prefix_bytes);

    void InspectH264(const uint8_t* data, size_t size);
    void InspectHevc(const uint8_t* data, size_t size);
    void InspectVvc(const uint8_t* data, size_t size);
    void InspectAv1(const uint8_t* data, size_t size);

    // 按当前 framing 逐 NAL 遍历（**零拷贝**：回调拿到的是指向本包内存的视图）。
    //
    // 为什么不是"先切出 std::vector<NalUnit> 再遍历"：NalUnit 会为每个 NAL
    // 复制一份载荷，4K 包一次几百 KB。逐包巡检只需要读 NAL 头 + slice header
    // 前几十字节，复制纯属白花 —— 这里改成沿用 AV1 的 ObuView 同一套思路。
    void ForEachNalUnit(const uint8_t* data, size_t size, NalSyntax syntax,
                        const std::function<void(const NalView&)>& fn);

    // H.264 / HEVC 的 SEI payload 结构完全相同：都会进这里
    void ParseSeiRbsp(const uint8_t* data, size_t size, bool is_hevc);
    void HandleSeiPayload(int payload_type, const uint8_t* p, size_t n);

    // H.264 slice_header()：走到 slice_qp_delta 为止
    bool ParseH264SliceHeader(const uint8_t* data, size_t size, bool is_idr, int nal_ref_idc, int& slice_type,
                              int& slice_qp, bool& first_slice_of_picture);

    // ---- H.264 参数集表（按 ID 索引）----
    //
    // 容量足够覆盖任何真实码流（规范允许 32 个 PPS / 32 个 SPS，这里按 32 上限
    // 淘汰最旧的一份）。包内遇到 SPS/PPS 时会就地更新 —— TS / 裸流 / 中途重启
    // 编码器都只能靠这条通路拿到当前参数。
    void StoreH264Sps(const model::H264SpsInfo& sps);
    void StoreH264Pps(const model::H264PpsInfo& pps);
    const model::H264SpsInfo* FindH264Sps(int id) const;
    const model::H264PpsInfo* FindH264Pps(int id) const;

    // ---- VVC 参数集表（按 ID 索引，理由同上）----
    void StoreVvcSps(const model::VvcSpsInfo& sps);
    void StoreVvcPps(const model::VvcPpsInfo& pps);
    const model::VvcSpsInfo* FindVvcSps(int id) const;
    const model::VvcPpsInfo* FindVvcPps(int id) const;
    // 记下"为什么没给出 QP"（只记第一条）
    void NoteQpStop(const std::string& reason);

    int codec_id_ = 0;
    Options options_;
    bool enabled_ = false;
    bool done_ = false;
    int packets_ = 0;
    NalFraming framing_ = NalFraming::Auto;
    int prefix_bytes_ = 0;
    // 配置记录（avcC/hvcC）声明的原始宽度，1..4 都保留：
    // 3 不是合法的 prefix_bytes_（切分只接受 1/2/4），但它仍是"容器说了什么"的证据，
    // 用于和实际宽度对账。
    int declared_prefix_bytes_ = 0;

    std::vector<model::H264SpsInfo> h264_sps_list_;
    std::vector<model::H264PpsInfo> h264_pps_list_;
    model::HevcSpsInfo hevc_sps_;
    model::HevcPpsInfo hevc_pps_;
    std::vector<model::VvcSpsInfo> vvc_sps_list_;
    std::vector<model::VvcPpsInfo> vvc_pps_list_;
    // 最近一个 PH 的前缀。VVC 的 slice 不带"我用哪套 PPS"以外的类型信息 ——
    // slice_type 是否存在取决于 PH 的 ph_inter_slice_allowed_flag，PPS 又由 PH 指定。
    // 内联 PH 的流在这里是 invalid，解析器会明确拒绝并给原因。
    VvcPhPrefix vvc_pending_ph_;

    // 累积态（Finish() 时汇总进 result_）
    std::vector<int> slice_types_; // 已归一化到 0..4（H.264 的 slice_type % 5）
    std::vector<int> slice_qps_;
    int first_slice_count_ = 0; // first_mb_in_slice == 0 / sh_slice_address == 0 的 slice 数（≈ 帧数）
    // 第一条"为什么没给出 QP"（只记第一条：后面的帧往往是同一个原因，
    // 让最后一条覆盖会把最有信息量的那条冲掉）。
    std::string first_qp_stop_reason_;

    model::SliceSeiSummary result_;
};

} // namespace videoeye
