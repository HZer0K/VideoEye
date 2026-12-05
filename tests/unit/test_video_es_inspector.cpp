#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "core/analysis/codec/VideoEsInspector.h"

// codec_id 直接就是 AVCodecID（与生产代码同一口径），所以测试也要看得见枚举。
// FFmpeg 头必须包在 extern "C" 里：本仓库的预编译包没有自带 extern "C"，
// 不包的话编译过、链接爆 LNK2019（见 BitstreamAnalyzer.cpp 里的同款注释）。
extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {

using videoeye::VideoEsInspector;
using videoeye::model::H264PpsInfo;
using videoeye::model::H264SpsInfo;

// ---- 逐位组装（MSB-first），测试数据不参考本项目 parser 的实现 ----
class BitWriter {
public:
    void Put(uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            const uint32_t bit = (value >> i) & 1u;
            if (bits_.size() % 8 == 0)
                bytes_.push_back(0);
            bytes_.back() |= static_cast<uint8_t>(bit << (7 - (bits_.size() % 8)));
            bits_.push_back(bit != 0);
        }
    }
    void PutBool(bool v) {
        Put(v ? 1u : 0u, 1);
    }
    void PutUE(uint32_t n) {
        const uint32_t x = n + 1;
        int bits = 0;
        for (uint32_t t = x; t > 0; t >>= 1)
            ++bits;
        Put(0, bits - 1);
        Put(x, bits);
    }
    void PutSE(int v) {
        if (v <= 0) {
            PutUE(static_cast<uint32_t>(-2 * v));
        } else {
            PutUE(static_cast<uint32_t>(2 * v - 1));
        }
    }
    void AlignByte() {
        while (bits_.size() % 8 != 0)
            Put(0, 1);
    }
    std::vector<uint8_t> bytes() const {
        return bytes_;
    }

private:
    std::vector<uint8_t> bytes_;
    std::vector<bool> bits_;
};

// RBSP 的防竞争转义：00 00 之后插一个 03（与真实码流一致；解析侧的
// UnescapeRbsp 会把它去掉，所以这里必须真的插）
std::vector<uint8_t> EscapeRbsp(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> out;
    int zeros = 0;
    for (uint8_t b : in) {
        if (zeros >= 2 && b <= 0x03) {
            out.push_back(0x03);
            zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0x00) ? zeros + 1 : 0;
    }
    return out;
}

// 包成一个 AnnexB NAL：起始码(4B) + NAL header(1B) + 转义后的 RBSP
std::vector<uint8_t> MakeAnnexB(uint8_t nal_header, const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out{0x00, 0x00, 0x00, 0x01, nal_header};
    const std::vector<uint8_t> escaped = EscapeRbsp(rbsp);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

// SEI message：payloadType / payloadSize 都是 0xFF 累加段
void AppendSeiMessage(std::vector<uint8_t>& rbsp, int payload_type, const std::vector<uint8_t>& payload) {
    rbsp.push_back(static_cast<uint8_t>(payload_type));
    rbsp.push_back(static_cast<uint8_t>(payload.size()));
    rbsp.insert(rbsp.end(), payload.begin(), payload.end());
}

// 一个"什么都不带的"最小 slice header（按下面 MakeSps/MakePps 的参数集布局）
//
// ❗ 这里必须**完整**写出 slice_header()（H.264 7.3.3）在 slice_qp_delta 之前的
// 每个语法元素，包括 dec_ref_pic_marking()。旧版本省掉了那两位 —— 恰好就是
// 实现漏读的那两位，于是测试永远绿、真实码流的 QP 永远错。
//
// 参数集固定为：frame_mbs_only_flag=1、pic_order_cnt_type=0、
// weighted_pred_flag=0、weighted_bipred_idc=0、entropy_coding_mode_flag=0。
std::vector<uint8_t> MakeSliceHeader(int slice_type, int slice_qp_delta, bool idr, int nal_ref_idc = 3,
                                     int first_mb_in_slice = 0, int l0_mod_entries = 0, int l1_mod_entries = 0,
                                     int pps_id = 0) {
    const int t = slice_type % 5; // 0=P 1=B 2=I 3=SP 4=SI（5..9 是同一套的变体）
    BitWriter w;
    w.PutUE(static_cast<uint32_t>(first_mb_in_slice)); // first_mb_in_slice
    w.PutUE(static_cast<uint32_t>(slice_type));        // slice_type
    w.PutUE(static_cast<uint32_t>(pps_id));            // pic_parameter_set_id
    w.Put(0, 4);                                       // frame_num（log2_max_frame_num_minus4 = 0）
    if (idr)
        w.PutUE(0); // idr_pic_id
    w.Put(0, 4);    // pic_order_cnt_lsb（minus4 = 0）
    if (t == 1)
        w.PutBool(false); // direct_spatial_mv_pred_flag
    if (t == 0 || t == 1 || t == 3) {
        w.PutBool(false); // num_ref_idx_active_override_flag（用 PPS 默认值）
    }
    // ref_pic_list_modification()：每个 idc 后面**必须**再跟一个 ue(v) 操作数
    // （idc 0/1 = abs_diff_pic_num_minus1、idc 2 = long_term_pic_num、3 = 结束）。
    // 测试按规范逐位写全，才能钉住实现有没有漏读。
    //
    // ❗ 操作数刻意取 5..7（都 > 3）：只读 idc 的实现在这里会读到"idc = 5"，
    // 直接越界失败，而不是靠数值巧合把位对齐 —— 否则一两条修改项时新旧实现
    // 消耗的位数可能刚好相同，测试就成了永远绿的摆设。
    const auto put_modification = [&w](int entries) {
        for (int i = 0; i < entries; ++i) {
            w.PutUE(static_cast<uint32_t>(i % 3)); // 三种 idc 都覆盖一遍
            w.PutUE(static_cast<uint32_t>(5 + i)); // 对应的操作数
        }
        w.PutUE(3); // modification_of_pic_nums_idc = 3 收尾
    };
    if (t != 2 && t != 4) {
        if (l0_mod_entries > 0) {
            w.PutBool(true); // ref_pic_list_modification_flag_l0
            put_modification(l0_mod_entries);
        } else {
            w.PutBool(false); // ref_pic_list_modification_flag_l0
        }
    }
    if (t == 1) {
        if (l1_mod_entries > 0) {
            w.PutBool(true); // ref_pic_list_modification_flag_l1
            put_modification(l1_mod_entries);
        } else {
            w.PutBool(false); // ref_pic_list_modification_flag_l1
        }
    }
    // pred_weight_table()：weighted_pred_flag=0 且 weighted_bipred_idc=0 → 不存在
    if (nal_ref_idc != 0) { // dec_ref_pic_marking()
        if (idr) {
            w.PutBool(false); // no_output_of_prior_pics_flag
            w.PutBool(false); // long_term_reference_flag
        } else {
            w.PutBool(false); // adaptive_ref_pic_marking_mode_flag
        }
    }
    // cabac_init_idc：entropy_coding_mode_flag=0 → 不存在
    w.PutSE(slice_qp_delta);
    w.Put(1, 1); // rbsp_trailing_bits 的 stop bit
    w.AlignByte();
    return w.bytes();
}

// 与 MakeSliceHeader 的布局一一对应的参数集（直接填结构，不走字节解析）
H264SpsInfo MakeSps() {
    H264SpsInfo sps;
    sps.present = true;
    sps.profile_idc = 100;
    sps.chroma_format_idc = 1;
    sps.separate_colour_plane_flag = false;
    sps.log2_max_frame_num_minus4 = 0;
    sps.pic_order_cnt_type = 0;
    sps.log2_max_pic_order_cnt_lsb_minus4 = 0;
    sps.frame_mbs_only_flag = true;
    return sps;
}

H264PpsInfo MakePps(int init_qp_minus26, int pps_id = 0, int sps_id = 0) {
    H264PpsInfo pps;
    pps.present = true;
    pps.pic_parameter_set_id = pps_id;
    pps.seq_parameter_set_id = sps_id;
    pps.bottom_field_pic_order_in_frame_present_flag = false;
    pps.redundant_pic_cnt_present_flag = 0;
    pps.pic_init_qp_minus26 = init_qp_minus26;
    return pps;
}

// ---- 带内参数集字节（不走结构体，用来验证"包内 SPS/PPS 更新巡检参数"）----
//
// 刻意与 MakeSps()/MakePps() 的字段一一对应：profile_idc=66（Baseline）没有
// High 扩展字段，log2_max_frame_num_minus4 / pic_order_cnt 全取 0 —— 这样
// MakeSliceHeader() 写出的那条 slice 刚好能用这套参数解出来。
std::vector<uint8_t> MakeSpsRbsp(int sps_id = 0) {
    BitWriter w;
    w.Put(66, 8); // profile_idc = Baseline
    w.Put(0, 8);  // constraint_set0..5 + reserved_zero_2bits
    w.Put(30, 8); // level_idc = 3.0
    w.PutUE(static_cast<uint32_t>(sps_id));
    w.PutUE(0);  // log2_max_frame_num_minus4
    w.PutUE(0);  // pic_order_cnt_type
    w.PutUE(0);  // log2_max_pic_order_cnt_lsb_minus4
    w.PutUE(1);  // max_num_ref_frames
    w.Put(0, 1); // gaps_in_frame_num_value_allowed_flag
    w.PutUE(79); // pic_width_in_mbs_minus1 -> 1280
    w.PutUE(44); // pic_height_in_map_units_minus1 -> 720
    w.Put(1, 1); // frame_mbs_only_flag
    w.Put(1, 1); // direct_8x8_inference_flag
    w.Put(0, 1); // frame_cropping_flag
    w.Put(0, 1); // vui_parameters_present_flag
    w.Put(1, 1); // rbsp_stop_one_bit
    w.AlignByte();
    return w.bytes();
}

std::vector<uint8_t> MakePpsRbsp(int pps_id, int sps_id, int init_qp_minus26) {
    BitWriter w;
    w.PutUE(static_cast<uint32_t>(pps_id));
    w.PutUE(static_cast<uint32_t>(sps_id));
    w.Put(0, 1); // entropy_coding_mode_flag
    w.Put(0, 1); // bottom_field_pic_order_in_frame_present_flag
    w.PutUE(0);  // num_slice_groups_minus1
    w.PutUE(0);  // num_ref_idx_l0_default_active_minus1
    w.PutUE(0);  // num_ref_idx_l1_default_active_minus1
    w.Put(0, 1); // weighted_pred_flag
    w.Put(0, 2); // weighted_bipred_idc
    w.PutSE(init_qp_minus26);
    w.PutSE(0);  // pic_init_qs_minus26
    w.PutSE(0);  // chroma_qp_index_offset
    w.Put(0, 1); // deblocking_filter_control_present_flag
    w.Put(0, 1); // constrained_intra_pred_flag
    w.Put(0, 1); // redundant_pic_cnt_present_flag
    w.Put(1, 1); // rbsp_stop_one_bit
    w.AlignByte();
    return w.bytes();
}

// 一个总长恰好 size 字节的 IDR slice NAL（header + slice header + 填充）。
// 尾部的填充不进 slice header —— 解析在 slice_qp_delta 之后就收手了。
std::vector<uint8_t> MakeSizedSliceNal(int size, int pps_id = 0) {
    std::vector<uint8_t> nal{0x65}; // nal_ref_idc=3 / type=5 (IDR)
    const std::vector<uint8_t> rbsp = MakeSliceHeader(2, 0, /*idr=*/true, 3, 0, 0, 0, pps_id);
    nal.insert(nal.end(), rbsp.begin(), rbsp.end());
    while (static_cast<int>(nal.size()) < size)
        nal.push_back(0xA5);
    return nal;
}

// MDCV（payloadType 137）：primaries / white point 各 u(16)，luminance u(32)
std::vector<uint8_t> MakeMdcvPayload() {
    std::vector<uint8_t> p;
    auto u16 = [&](uint16_t v) {
        p.push_back(static_cast<uint8_t>(v >> 8));
        p.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    auto u32 = [&](uint32_t v) {
        p.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        p.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
        p.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        p.push_back(static_cast<uint8_t>(v & 0xFF));
    };
    // G(0.68, 0.32) B(0.265, 0.69) R(0.15, 0.06)，单位 0.00002
    u16(34000);
    u16(16000);
    u16(13250);
    u16(34500);
    u16(7500);
    u16(3000);
    u16(15635);
    u16(16450);    // white point D65
    u32(10000000); // max = 1000 nits（单位 0.0001）
    u32(50);       // min = 0.005 nits
    return p;
}

} // namespace

// ==========================================================================
// H.264：SEI（MDCV / CLL / film grain）+ slice QP
// ==========================================================================

TEST(VideoEsInspectorTests, H264SeiMasteringDisplayAndContentLight) {
    // NAL type 6 = SEI, nal_ref_idc = 0
    std::vector<uint8_t> sei_rbsp;
    AppendSeiMessage(sei_rbsp, 137, MakeMdcvPayload());
    AppendSeiMessage(sei_rbsp, 144, {0x03, 0xE8, 0x01, 0x90}); // MaxCLL=1000 MaxFALL=400
    const std::vector<uint8_t> sei_nal = MakeAnnexB(0x06, sei_rbsp);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    ASSERT_TRUE(inspector.enabled());
    ASSERT_TRUE(inspector.Feed(sei_nal.data(), sei_nal.size()));
    inspector.Finish();

    const auto& r = inspector.result();
    ASSERT_TRUE(r.analyzed);
    ASSERT_TRUE(r.sei.has_mastering_display);
    // 10000000 * 0.0001 = 1000 nits
    EXPECT_NEAR(r.sei.max_display_mastering_luminance, 1000.0, 0.01);
    EXPECT_NEAR(r.sei.min_display_mastering_luminance, 0.005, 0.0001);
    EXPECT_NEAR(r.sei.display_primaries_x[0], 0.68, 0.0001); // G
    EXPECT_NEAR(r.sei.white_point_x, 0.3127, 0.0001);

    ASSERT_TRUE(r.sei.has_content_light_level);
    EXPECT_EQ(r.sei.max_content_light_level, 1000u);
    EXPECT_EQ(r.sei.max_pic_average_light_level, 400u);
    EXPECT_EQ(r.sei.total_messages, 2);
}

TEST(VideoEsInspectorTests, H264SeiHdr10PlusViaT35) {
    // payloadType 4 = user_data_registered_itu_t_t35：
    // country_code=0xB5 (US) + terminal_provider_code=0x003B (SMPTE)
    // + provider_oriented_code=0x8000 (ST 2094-40) + 应用标识
    std::vector<uint8_t> t35{0xB5, 0x00, 0x3B, 0x80, 0x00, 0x04, 0x01, 0x00};
    std::vector<uint8_t> sei_rbsp;
    AppendSeiMessage(sei_rbsp, 4, t35);
    const std::vector<uint8_t> sei_nal = MakeAnnexB(0x06, sei_rbsp);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    ASSERT_TRUE(inspector.Feed(sei_nal.data(), sei_nal.size()));
    inspector.Finish();

    EXPECT_TRUE(inspector.result().sei.has_hdr10plus);
    EXPECT_EQ(inspector.result().sei.hdr10plus_count, 1);
}

TEST(VideoEsInspectorTests, H264SeiFilmGrain) {
    // payloadType 19 的 film_grain_characteristics：首 bit 是 cancel flag
    std::vector<uint8_t> sei_rbsp;
    AppendSeiMessage(sei_rbsp, 19, {0x80});
    const std::vector<uint8_t> sei_nal = MakeAnnexB(0x06, sei_rbsp);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    ASSERT_TRUE(inspector.Feed(sei_nal.data(), sei_nal.size()));
    inspector.Finish();

    const auto& sei = inspector.result().sei;
    EXPECT_TRUE(sei.has_film_grain);
    EXPECT_TRUE(sei.film_grain_cancel_flag);
    EXPECT_EQ(sei.film_grain_count, 1);
}

TEST(VideoEsInspectorTests, H264SliceQpNeedsPpsBaseline) {
    // 三条 I slice，delta 分别 0 / +5 / +10 → QP 26 / 31 / 36（PPS init_qp = 0）
    std::vector<uint8_t> data;
    for (int delta : {0, 5, 10}) {
        const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, delta, true));
        data.insert(data.end(), nal.begin(), nal.end());
    }

    // 先不给参数集：slice 位宽无解，QP 一律判无效（不给假数）
    {
        VideoEsInspector inspector;
        inspector.Reset(AV_CODEC_ID_H264);
        inspector.Feed(data.data(), data.size());
        inspector.Finish();
        EXPECT_FALSE(inspector.result().slices.analyzed);
        EXPECT_FALSE(inspector.result().slices.qp_valid);
    }

    // 给了参数集：QP 才是真的
    {
        VideoEsInspector inspector;
        inspector.Reset(AV_CODEC_ID_H264);
        inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
        inspector.Feed(data.data(), data.size());
        inspector.Finish();

        const auto& s = inspector.result().slices;
        ASSERT_TRUE(s.analyzed);
        EXPECT_TRUE(s.supported);
        EXPECT_EQ(s.slice_count, 3);
        EXPECT_EQ(s.type_i, 3);
        EXPECT_EQ(s.type_p, 0);
        EXPECT_EQ(s.type_b, 0);
        ASSERT_TRUE(s.qp_valid);
        EXPECT_EQ(s.qp_min, 26);
        EXPECT_EQ(s.qp_max, 36);
        EXPECT_NEAR(s.qp_avg, 31.0, 0.001);
        EXPECT_EQ(s.qp_curve.size(), 3u);
    }
}

TEST(VideoEsInspectorTests, H264SliceQpUsesPpsInitQp) {
    // PPS 的 pic_init_qp_minus26 = -4 → 基准从 26 变成 22
    const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(-4));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    ASSERT_TRUE(inspector.result().slices.qp_valid);
    EXPECT_EQ(inspector.result().slices.qp_min, 22);
}

TEST(VideoEsInspectorTests, H264OutOfRangeQpIsRejected) {
    // delta 大到把 QP 顶出 [0,51]：错位不会报错，只能靠取值范围拦
    const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 100, true));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    EXPECT_FALSE(inspector.result().slices.analyzed);
}

TEST(VideoEsInspectorTests, H264IdrSliceQpMatchesSpec) {
    // 规范写法（含 dec_ref_pic_marking 两位）+ delta=+1 → QP = 26 + 0 + 1 = 27。
    // 旧实现漏读那两位，读出来的 QP 是 31 且 qp_valid=true —— 一个"看着合理"的错值。
    const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 1, /*idr=*/true));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 27);
    EXPECT_EQ(s.qp_max, 27);
}

TEST(VideoEsInspectorTests, H264SliceTypeVariantIsNormalized) {
    // x264 的全 I 帧写 slice_type=7（5..9 是 0..4 的"整帧同类型"变体）。
    // 不归一化的话既判不出 I slice，后面的语法分支也全走错 → 整条 slice 被丢弃。
    const std::vector<uint8_t> data = MakeAnnexB(0x65, MakeSliceHeader(7, 0, /*idr=*/true));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(data.data(), data.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed);
    EXPECT_EQ(s.slice_count, 1);
    EXPECT_EQ(s.type_i, 1);
    EXPECT_EQ(s.type_other, 0);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 26);
}

TEST(VideoEsInspectorTests, H264PSliceHasItsOwnSyntax) {
    // P slice 比 I 多 num_ref_idx_active_override_flag 与 ref_pic_list_modification，
    // 少 idr_pic_id。漏掉任何一项都会从那里开始错位。
    const std::vector<uint8_t> nal = MakeAnnexB(0x41, MakeSliceHeader(0, 2, /*idr=*/false));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed);
    EXPECT_EQ(s.type_p, 1);
    EXPECT_EQ(s.type_i, 0);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 28);
}

TEST(VideoEsInspectorTests, H264RefPicListModificationOperandsAreConsumed) {
    // ⚠️ 回归：ref_pic_list_modification() 里每个 modification_of_pic_nums_idc 后面
    // 都跟着一个 ue(v) 操作数（0/1 → abs_diff_pic_num_minus1、2 → long_term_pic_num）。
    // 旧实现只读 idc、不读操作数，于是 pred_weight_table / dec_ref_pic_marking /
    // slice_qp_delta 全部按错误偏移读 —— 实测同一条 QP=30 的 slice 给出 QP=28，
    // 而且 qp_valid 仍然是 true（错得很"有效"）。
    //
    // 下面三条 slice 的 QP 目标值完全一致（26 + delta 4 = 30），差别只在
    // 修改列表是否打开、有几个条目。只要实现漏读一位，QP 就会对不上。
    struct Case {
        int l0_entries;
        int l1_entries;
        int slice_type; // 0 = P, 1 = B
    };
    const Case cases[] = {{0, 0, 0}, {1, 0, 0}, {3, 0, 0}, {2, 2, 1}, {0, 0, 1}};
    for (const Case& c : cases) {
        const std::vector<uint8_t> nal =
            MakeAnnexB(0x41, MakeSliceHeader(c.slice_type, 4, /*idr=*/false, /*nal_ref_idc=*/3,
                                             /*first_mb_in_slice=*/0, c.l0_entries, c.l1_entries));

        VideoEsInspector inspector;
        inspector.Reset(AV_CODEC_ID_H264);
        inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
        inspector.Feed(nal.data(), nal.size());
        inspector.Finish();

        const auto& s = inspector.result().slices;
        ASSERT_TRUE(s.analyzed) << "slice_type=" << c.slice_type << " l0=" << c.l0_entries << " l1=" << c.l1_entries;
        ASSERT_TRUE(s.qp_valid) << "slice_type=" << c.slice_type << " l0=" << c.l0_entries << " l1=" << c.l1_entries;
        EXPECT_EQ(s.qp_min, 30) << "slice_type=" << c.slice_type << " l0=" << c.l0_entries << " l1=" << c.l1_entries;
    }
}

TEST(VideoEsInspectorTests, H264NonReferenceSliceSkipsDecRefPicMarking) {
    // nal_ref_idc == 0 → dec_ref_pic_marking() 整段不存在。
    // 无条件按"有"去读，非参考帧就会少读 1 位（IDR 分支则是多读 2 位）。
    const std::vector<uint8_t> nal = MakeAnnexB(0x01, MakeSliceHeader(0, 3, /*idr=*/false,
                                                                      /*nal_ref_idc=*/0));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 29);
}

TEST(VideoEsInspectorTests, H264FramesCountsPicturesNotSlices) {
    // 同一帧的两个 slice（first_mb_in_slice = 0 与 5）：slice_count=2，frames=1。
    // 旧实现 frames = slice_count，一帧多 slice 的流帧数会翻倍。
    std::vector<uint8_t> data;
    for (int first_mb : {0, 5}) {
        const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 0, /*idr=*/true, 3, first_mb));
        data.insert(data.end(), nal.begin(), nal.end());
    }

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(data.data(), data.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    EXPECT_EQ(s.slice_count, 2);
    EXPECT_EQ(s.frames, 1);
    EXPECT_EQ(s.qp_parsed_slices, 2);
}

TEST(VideoEsInspectorTests, H264LengthPrefixedPacketIsParsed) {
    // MP4/MOV 的媒体包是 `[4 字节长度][NAL]`，一个起始码都没有。
    // 只按 Annex B 抽的话结果是零个 NAL —— 外观上和"没有 slice"一模一样。
    const std::vector<uint8_t> rbsp = MakeSliceHeader(2, 0, /*idr=*/true);
    std::vector<uint8_t> nal{0x65};
    nal.insert(nal.end(), rbsp.begin(), rbsp.end());

    std::vector<uint8_t> packet;
    const uint32_t len = static_cast<uint32_t>(nal.size());
    packet.push_back(static_cast<uint8_t>((len >> 24) & 0xFF));
    packet.push_back(static_cast<uint8_t>((len >> 16) & 0xFF));
    packet.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(len & 0xFF));
    packet.insert(packet.end(), nal.begin(), nal.end());

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::LengthPrefixed, 4);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed);
    EXPECT_EQ(s.slice_count, 1);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 26);
}

TEST(VideoEsInspectorTests, H264AutoFramingDetectsLengthPrefix) {
    // 没显式告诉封装方式时（Auto）也必须能认出长度前缀包
    const std::vector<uint8_t> rbsp = MakeSliceHeader(2, 1, /*idr=*/true);
    std::vector<uint8_t> nal{0x65};
    nal.insert(nal.end(), rbsp.begin(), rbsp.end());

    std::vector<uint8_t> packet{0x00, 0x00, 0x00, static_cast<uint8_t>(nal.size())};
    packet.insert(packet.end(), nal.begin(), nal.end());

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    ASSERT_TRUE(inspector.result().slices.analyzed);
    EXPECT_EQ(inspector.result().slices.qp_min, 27);
}

// --------------------------------------------------------------------------
// R1：已知长度前缀不能被"看起来像起始码"抢走
//
// 4 字节长度 256..511 的包以 `00 00 01 xx` 开头，前三字节与三字节 Annex B
// 起始码完全一致。旧实现先看起始码，于是长度字段的末字节被当成 NAL header：
// 256（...01 00）→ type 0、511（...01 FF）→ type 31，整条 slice 静默漏检。
// --------------------------------------------------------------------------
TEST(VideoEsInspectorTests, H264KnownPrefixWinsOverStartCodeLookalikeLength) {
    for (int nal_size : {256, 257, 511}) {
        const std::vector<uint8_t> nal = MakeSizedSliceNal(nal_size);
        std::vector<uint8_t> packet;
        const uint32_t len = static_cast<uint32_t>(nal.size());
        for (int shift = 24; shift >= 0; shift -= 8)
            packet.push_back(static_cast<uint8_t>((len >> shift) & 0xFF));
        packet.insert(packet.end(), nal.begin(), nal.end());

        VideoEsInspector inspector;
        inspector.Reset(AV_CODEC_ID_H264);
        inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 4);
        inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
        inspector.Feed(packet.data(), packet.size());
        inspector.Finish();

        const auto& s = inspector.result().slices;
        EXPECT_TRUE(s.analyzed) << "NAL 长度 " << nal_size << " 被三字节起始码分支抢走了";
        EXPECT_EQ(s.slice_count, 1) << "NAL 长度 " << nal_size;
        ASSERT_TRUE(s.qp_valid) << "NAL 长度 " << nal_size;
        EXPECT_EQ(s.qp_min, 26) << "NAL 长度 " << nal_size;
    }
}

TEST(VideoEsInspectorTests, H264LengthPrefixWidthsAreHonoured) {
    // Auto + 已知宽度时 1/2/4 字节前缀都要认：宽度来自 avcC/hvcC 的 lengthSizeMinusOne。
    for (int width : {1, 2, 4}) {
        const std::vector<uint8_t> nal = MakeSizedSliceNal(64);
        std::vector<uint8_t> packet;
        for (int shift = (width - 1) * 8; shift >= 0; shift -= 8)
            packet.push_back(static_cast<uint8_t>((nal.size() >> shift) & 0xFF));
        packet.insert(packet.end(), nal.begin(), nal.end());

        VideoEsInspector inspector;
        inspector.Reset(AV_CODEC_ID_H264);
        inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, width);
        inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
        inspector.Feed(packet.data(), packet.size());
        inspector.Finish();

        const auto& s = inspector.result().slices;
        EXPECT_TRUE(s.analyzed) << "前缀宽度 " << width;
        EXPECT_EQ(s.slice_count, 1) << "前缀宽度 " << width;
        ASSERT_TRUE(s.qp_valid) << "前缀宽度 " << width;
        EXPECT_EQ(s.qp_min, 26) << "前缀宽度 " << width;
    }
}

TEST(VideoEsInspectorTests, H264TruncatedLengthPrefixedPacketIsFlagged) {
    // 长度字段声明 1000 字节，实际只有几十字节：链验证不过，切不出完整 NAL。
    // 必须留 truncated 标记 —— 否则"零个 slice"会被读成"没有 slice"。
    const std::vector<uint8_t> nal = MakeSizedSliceNal(20);
    std::vector<uint8_t> packet{0x00, 0x00, 0x03, 0xE8}; // 1000
    packet.insert(packet.end(), nal.begin(), nal.end());

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 4);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    EXPECT_TRUE(inspector.result().truncated);
    EXPECT_FALSE(inspector.result().slices.analyzed);
}

// --------------------------------------------------------------------------
// avcC/hvcC 声明的长度前缀宽度与实际码流不符
//
// 手法：把 lengthSizeMinusOne 改成 1/2（声明 2/3 字节），实际媒体包仍是 4 字节。
// 按声明宽度一个 NAL 都切不出来，外观上和"这条流没有 slice/SEI"完全一样。
// --------------------------------------------------------------------------

namespace {

std::vector<uint8_t> MakeFourBytePrefixedPacket(const std::vector<uint8_t>& nal) {
    std::vector<uint8_t> packet;
    const uint32_t len = static_cast<uint32_t>(nal.size());
    for (int shift = 24; shift >= 0; shift -= 8)
        packet.push_back(static_cast<uint8_t>((len >> shift) & 0xFF));
    packet.insert(packet.end(), nal.begin(), nal.end());
    return packet;
}

} // namespace

TEST(VideoEsInspectorTests, DeclaredNalLengthWidthMismatchIsRecordedAndRecovered) {
    const std::vector<uint8_t> nal = MakeSizedSliceNal(64);
    const std::vector<uint8_t> packet = MakeFourBytePrefixedPacket(nal);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    // 配置记录被改成 2 字节（lengthSizeMinusOne = 1），实际是 4 字节
    inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 2);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    const auto& result = inspector.result();
    EXPECT_EQ(result.declared_nal_length_size, 2);
    EXPECT_EQ(result.detected_nal_length_size, 4);
    EXPECT_EQ(result.nal_length_mismatch_packets, 1);
    // 不能只是"记下来了"：按实测宽度继续切，slice 照常产出。
    EXPECT_EQ(result.slices.slice_count, 1);
}

TEST(VideoEsInspectorTests, DeclaredThreeByteWidthIsAlsoFlagged) {
    // 3 不是合法的切分宽度（只接受 1/2/4），但它是配置里写的值，必须参与对账。
    const std::vector<uint8_t> nal = MakeSizedSliceNal(64);
    const std::vector<uint8_t> packet = MakeFourBytePrefixedPacket(nal);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 3);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    EXPECT_EQ(inspector.result().declared_nal_length_size, 3);
    EXPECT_EQ(inspector.result().detected_nal_length_size, 4);
    EXPECT_EQ(inspector.result().nal_length_mismatch_packets, 1);
    EXPECT_EQ(inspector.result().slices.slice_count, 1);
}

TEST(VideoEsInspectorTests, ConsistentNalLengthWidthHasNoMismatch) {
    const std::vector<uint8_t> nal = MakeSizedSliceNal(64);
    const std::vector<uint8_t> packet = MakeFourBytePrefixedPacket(nal);

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 4);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    EXPECT_EQ(inspector.result().declared_nal_length_size, 4);
    EXPECT_EQ(inspector.result().detected_nal_length_size, 0);
    EXPECT_EQ(inspector.result().nal_length_mismatch_packets, 0);
}

TEST(VideoEsInspectorTests, AnnexBPacketIsNotTreatedAsNalLengthMismatch) {
    // TS / 裸流用起始码封装，avcC 的宽度概念不适用：即使声明了 4 也不能算矛盾。
    const std::vector<uint8_t> packet = MakeAnnexB(0x65, MakeSliceHeader(2, 0, /*idr=*/true));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::Auto, 4);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    EXPECT_EQ(inspector.result().nal_length_mismatch_packets, 0);
    EXPECT_EQ(inspector.result().slices.slice_count, 1);
}

// --------------------------------------------------------------------------
// R4：slice 必须按 pic_parameter_set_id 选参数集
//
// 旧实现读掉 pps_id 就丢，永远用"最后见到的那份"。两条 slice 各自引用
// init_qp 不同的 PPS 时，第二条会拿到第一条的基准（26 而不是 36）。
// --------------------------------------------------------------------------
TEST(VideoEsInspectorTests, H264SliceSelectsPpsByPicParameterSetId) {
    std::vector<uint8_t> data;
    // pps_id=0 → pic_init_qp_minus26=0 → QP=26
    const std::vector<uint8_t> slice0 = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true, 3, 0, 0, 0, 0));
    // pps_id=1 → pic_init_qp_minus26=10 → QP=36
    const std::vector<uint8_t> slice1 = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true, 3, 0, 0, 0, 1));
    data.insert(data.end(), slice0.begin(), slice0.end());
    data.insert(data.end(), slice1.begin(), slice1.end());

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0, 0, 0));
    inspector.SetH264ParameterSets(MakeSps(), MakePps(10, 1, 0));
    inspector.Feed(data.data(), data.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed);
    EXPECT_EQ(s.slice_count, 2);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 26);
    EXPECT_EQ(s.qp_max, 36);
}

TEST(VideoEsInspectorTests, H264SliceWithUnknownPpsDoesNotClaimQp) {
    // slice 声明的 PPS 不在表里：位宽/基准都无从得知，宁可 qp_valid=false，
    // 也不要拿别的 PPS 算出一个"看着合理"的 QP。
    const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true, 3, 0, 0, 0, /*pps_id=*/1));

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0, /*pps_id=*/0, 0));
    inspector.Feed(nal.data(), nal.size());
    inspector.Finish();

    EXPECT_FALSE(inspector.result().slices.analyzed);
    EXPECT_FALSE(inspector.result().slices.qp_valid);
}

TEST(VideoEsInspectorTests, H264InBandParameterSetsUpdateInspector) {
    // 没有任何外部注入：参数集只在包内出现（TS / 裸流 / fMP4 分片都是这样）。
    // 巡检器必须边扫边更新参数表，同包后面的 slice 才解得出来。
    std::vector<uint8_t> packet;
    const std::vector<uint8_t> sps = MakeAnnexB(0x67, MakeSpsRbsp(0));
    const std::vector<uint8_t> pps = MakeAnnexB(0x68, MakePpsRbsp(0, 0, 0));
    const std::vector<uint8_t> slice = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true));
    packet.insert(packet.end(), sps.begin(), sps.end());
    packet.insert(packet.end(), pps.begin(), pps.end());
    packet.insert(packet.end(), slice.begin(), slice.end());

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264);
    inspector.Feed(packet.data(), packet.size());
    inspector.Finish();

    const auto& s = inspector.result().slices;
    ASSERT_TRUE(s.analyzed) << "包内 SPS/PPS 没有进入参数表";
    EXPECT_EQ(s.slice_count, 1);
    ASSERT_TRUE(s.qp_valid);
    EXPECT_EQ(s.qp_min, 26);
}

// ==========================================================================
// HEVC：DV RPU 识别；slice QP 明确不支持
// ==========================================================================

TEST(VideoEsInspectorTests, HevcDolbyVisionRpuNal62) {
    // HEVC NAL type 62（unspecified）里的 RPU payload 首字节恒为 0x19。
    //
    // ❗ HEVC 的 NAL header 是 **2 字节**，且 nal_unit_type 取 byte0 的 bit6..1
    // （(byte0 >> 1) & 0x3F）—— 不是 H.264 那种「低 5 位就是 type」。
    // 把 type 写进第二个字节（或写成 62 << 3）在这里都解不出 62。
    std::vector<uint8_t> hevc_nal{0x00,
                                  0x00,
                                  0x00,
                                  0x01,
                                  static_cast<uint8_t>(62 << 1), // nal_unit_type = 62
                                  0x01,                          // nuh_temporal_id_plus1 = 1
                                  0x19,
                                  0x01,
                                  0x02,
                                  0x03};

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_HEVC);
    ASSERT_TRUE(inspector.enabled());
    inspector.Feed(hevc_nal.data(), hevc_nal.size());
    inspector.Finish();

    EXPECT_TRUE(inspector.result().sei.has_dolby_vision_rpu);
    EXPECT_EQ(inspector.result().sei.dolby_vision_rpu_count, 1);
}

TEST(VideoEsInspectorTests, HevcSliceQpIsNotClaimed) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_HEVC);
    inspector.Finish();
    // 不支持要明说，而不是给一张全是 0 的表
    EXPECT_FALSE(inspector.result().slices.supported);
    EXPECT_FALSE(inspector.result().slices.unsupported_reason.empty());
}

TEST(VideoEsInspectorTests, UnsupportedCodecIsDisabled) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_MPEG2VIDEO);
    EXPECT_FALSE(inspector.enabled());
    const std::vector<uint8_t> some{0x00, 0x01, 0x02};
    EXPECT_FALSE(inspector.Feed(some.data(), some.size()));
}

TEST(VideoEsInspectorTests, PacketBudgetStopsTheScan) {
    VideoEsInspector::Options options;
    options.max_packets = 2;
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_H264, options);
    inspector.SetH264ParameterSets(MakeSps(), MakePps(0));

    const std::vector<uint8_t> nal = MakeAnnexB(0x65, MakeSliceHeader(2, 0, true));
    EXPECT_TRUE(inspector.Feed(nal.data(), nal.size()));
    EXPECT_TRUE(inspector.Feed(nal.data(), nal.size()));
    // 第三次已经到上限：返回 false 且标记截断
    EXPECT_FALSE(inspector.Feed(nal.data(), nal.size()));
    inspector.Finish();
    EXPECT_TRUE(inspector.result().truncated);
    EXPECT_EQ(inspector.result().packets_scanned, 2);
}

// ==========================================================================
// VVC：帧级 slice（类型分布 + 有条件 QP）与 SEI
//
// VVC 的 NAL header 是 **2 字节**：byte0 = forbidden(1) | reserved(1) | layer_id(6)，
// byte1 = nal_unit_type(5) | temporal_id_plus1(3)。写成 H.264 那种单字节 header，
// 15 号 SPS 会被当成 VCL 去解 slice header —— 反过来也成立（HEVC 的 SPS=33）。
// 所以这里的封装单独一个 helper。
// ==========================================================================

std::vector<uint8_t> MakeVvcAnnexB(uint8_t type, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out{0x00, 0x00, 0x00, 0x01, 0x00, static_cast<uint8_t>((type << 3) | 1)};
    const std::vector<uint8_t> escaped = EscapeRbsp(payload);
    out.insert(out.end(), escaped.begin(), escaped.end());
    return out;
}

// PH（NAL 19）只写巡检器会读的前缀：前两位无条件、pps_id 是 ue(v)。
std::vector<uint8_t> MakeVvcPhPayload(bool inter_allowed, uint32_t pps_id) {
    BitWriter w;
    w.PutBool(true);  // ph_gdr_or_irap_pic_flag
    w.PutBool(false); // ph_non_ref_pic_flag
    w.PutBool(false); // ph_gdr_pic_flag
    w.PutBool(inter_allowed);
    if (inter_allowed)
        w.PutBool(true); // ph_intra_slice_allowed_flag
    w.PutUE(pps_id);
    return w.bytes();
}

videoeye::model::VvcSpsInfo MakeVvcSps() {
    videoeye::model::VvcSpsInfo sps;
    sps.present = true;
    sps.sps_seq_parameter_set_id = 0;
    sps.sps_chroma_format_idc = 1;
    sps.sps_bitdepth_minus8 = 0;
    sps.sps_subpic_info_present_flag = false;
    sps.sps_num_subpics_minus1 = 0;
    sps.sps_num_extra_sh_bytes = 0;
    sps.sps_alf_enabled_flag = false;
    sps.sps_lmcs_enabled_flag = false;
    sps.sps_explicit_scaling_list_enabled_flag = false;
    sps.sps_idr_rpl_present_flag = false;
    return sps;
}

videoeye::model::VvcPpsInfo MakeVvcPps() {
    videoeye::model::VvcPpsInfo pps;
    pps.present = true;
    pps.pps_pic_parameter_set_id = 0;
    pps.pps_seq_parameter_set_id = 0;
    pps.pps_no_pic_partition_flag = true;
    pps.pps_rect_slice_flag = true;
    pps.pps_single_slice_per_subpic_flag = true;
    pps.pps_num_tiles_in_pic = 1;
    pps.pps_pic_init_qp_minus26 = 4; // SliceQpY 基准 = 30
    return pps;
}

// IDR（NAL 7）的一个 I slice：外部 PH + 类型 + no_output 位 + sh_qp_delta。
std::vector<uint8_t> MakeVvcIdrSlicePayload(int qp_delta) {
    BitWriter w;
    w.PutBool(false); // sh_picture_header_in_slice_header_flag
    w.PutUE(2);       // sh_slice_type = I
    w.PutBool(false); // sh_no_output_of_prior_pics_flag
    w.PutSE(qp_delta);
    return w.bytes();
}

TEST(VideoEsInspectorTests, VvcIdrSliceYieldsTypeAndQp) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_VVC);
    ASSERT_TRUE(inspector.enabled());
    inspector.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    inspector.SetVvcParameterSets(MakeVvcSps(), MakeVvcPps());

    std::vector<uint8_t> packet = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    const std::vector<uint8_t> slice = MakeVvcAnnexB(7, MakeVvcIdrSlicePayload(-2));
    packet.insert(packet.end(), slice.begin(), slice.end());

    ASSERT_TRUE(inspector.Feed(packet.data(), packet.size()));
    inspector.Finish();

    const auto& s = inspector.result().slices;
    EXPECT_TRUE(s.supported);
    EXPECT_TRUE(s.analyzed);
    EXPECT_EQ(s.slice_count, 1);
    EXPECT_EQ(s.frames, 1) << "sh_slice_address == 0 才是一幅新图像";
    EXPECT_EQ(s.type_i, 1);
    ASSERT_TRUE(s.qp_valid) << s.qp_unavailable_reason;
    EXPECT_EQ(s.qp_min, 28); // 26 + 4 - 2
    EXPECT_EQ(s.qp_max, 28);
    EXPECT_EQ(s.qp_parsed_slices, 1);
}

// 非 I slice 且 RPL 数据不全：类型照给，QP 拒绝，并写清"为什么"。
TEST(VideoEsInspectorTests, VvcPSliceKeepsTypeButNotQp) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_VVC);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    inspector.SetVvcParameterSets(MakeVvcSps(), MakeVvcPps());

    std::vector<uint8_t> packet = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    BitWriter w;
    w.PutBool(false);
    w.PutUE(1);                                                     // P
    const std::vector<uint8_t> slice = MakeVvcAnnexB(0, w.bytes()); // TRAIL_NUT
    packet.insert(packet.end(), slice.begin(), slice.end());

    ASSERT_TRUE(inspector.Feed(packet.data(), packet.size()));
    inspector.Finish();

    const auto& s = inspector.result().slices;
    EXPECT_TRUE(s.supported);
    EXPECT_EQ(s.slice_count, 1);
    EXPECT_EQ(s.type_p, 1);
    EXPECT_EQ(s.frames, 1);
    EXPECT_FALSE(s.qp_valid);
    // 具体原因必须露出来：与 H.264 的"没有 PPS 基准"完全不是一回事。
    EXPECT_NE(s.qp_unavailable_reason.find("ref_pic_lists()"), std::string::npos) << s.qp_unavailable_reason;
}

// P slice 带完整 RPL 数据时应当真的给出 QP —— 与上面那个用例是一对：
// 一个证明"缺数据会拒绝"，一个证明"数据齐了会给"，避免把"永远不给"当成设计。
TEST(VideoEsInspectorTests, VvcPSliceWithRplYieldsQp) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_VVC);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);

    videoeye::model::VvcSpsInfo sps = MakeVvcSps();
    sps.sps_num_ref_pic_lists[0] = 1;
    sps.sps_num_ref_pic_lists[1] = 0;
    sps.rpl_recorded = true;
    auto& list = sps.sps_ref_pic_lists[0][0];
    list.recorded = true;
    list.num_ref_entries = 1;
    list.ltrp_in_header_flag = false;
    list.inter_layer_ref_pic_flag = {0};
    list.st_ref_pic_flag = {1}; // 短期参考 ⇒ 没有 ltrp 段
    inspector.SetVvcParameterSets(sps, MakeVvcPps());

    std::vector<uint8_t> packet = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    BitWriter w;
    w.PutBool(false);
    w.PutUE(1);      // P
    w.PutBool(true); // rpl_sps_flag[0] = 1（用 SPS 里那一条，num_ref_pic_lists==1 ⇒ 不读 rpl_idx）
    w.PutUE(0);      // list 1 内联：num_ref_entries = 0
    // num_entries[0] == 1 ⇒ sh_num_ref_idx_active_override_flag 不存在
    w.PutSE(2); // sh_qp_delta
    const std::vector<uint8_t> slice = MakeVvcAnnexB(0, w.bytes());
    packet.insert(packet.end(), slice.begin(), slice.end());

    ASSERT_TRUE(inspector.Feed(packet.data(), packet.size()));
    inspector.Finish();

    const auto& s = inspector.result().slices;
    EXPECT_TRUE(s.supported);
    ASSERT_EQ(s.slice_count, 1);
    EXPECT_EQ(s.type_p, 1);
    EXPECT_TRUE(s.qp_valid) << s.qp_unavailable_reason;
    EXPECT_EQ(s.qp_parsed_slices, 1);
    EXPECT_EQ(s.qp_min, 26 + 4 + 2);
}

// 一幅图像两个 slice（4 个 tile 的非矩形布局）：slice 数 2，帧数 1。
// 帧数按 sh_slice_address == 0 数，不按 slice 数 —— 否则多 slice 图像会被数成多帧。
TEST(VideoEsInspectorTests, VvcMultiSlicePictureCountsOneFrame) {
    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_VVC);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    videoeye::model::VvcPpsInfo pps = MakeVvcPps();
    pps.pps_no_pic_partition_flag = false;
    pps.pps_rect_slice_flag = false;
    pps.pps_num_tiles_in_pic = 4;
    inspector.SetVvcParameterSets(MakeVvcSps(), pps);

    std::vector<uint8_t> packet = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    for (uint32_t address = 0; address < 2; ++address) {
        BitWriter w;
        w.PutBool(false);  // 外部 PH
        w.Put(address, 2); // sh_slice_address（ceil(log2(4)) = 2 位）
        w.PutUE(0);        // sh_num_tiles_in_slice_minus1
        w.PutUE(2);        // I
        w.PutBool(false);  // no_output（IDR）
        w.PutSE(0);        // sh_qp_delta
        const std::vector<uint8_t> slice = MakeVvcAnnexB(7, w.bytes());
        packet.insert(packet.end(), slice.begin(), slice.end());
    }

    ASSERT_TRUE(inspector.Feed(packet.data(), packet.size()));
    inspector.Finish();

    const auto& s = inspector.result().slices;
    EXPECT_EQ(s.slice_count, 2);
    EXPECT_EQ(s.frames, 1);
    EXPECT_EQ(s.type_i, 2);
    ASSERT_TRUE(s.qp_valid) << s.qp_unavailable_reason;
    EXPECT_EQ(s.qp_parsed_slices, 2);
}

// VVC 的 SEI 与 HEVC 共用同一张 payloadType 表（都由 H.274 定义）：
// CLL(144) 在 VVC 前缀 SEI（NAL 23）里同样要能取出来。
TEST(VideoEsInspectorTests, VvcSeiContentLightLevelIsParsed) {
    std::vector<uint8_t> sei_rbsp;
    AppendSeiMessage(sei_rbsp, 144, {0x03, 0xE8, 0x01, 0x90}); // MaxCLL=1000, MaxFALL=400

    VideoEsInspector inspector;
    inspector.Reset(AV_CODEC_ID_VVC);
    inspector.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    const std::vector<uint8_t> nal = MakeVvcAnnexB(23, sei_rbsp); // PREFIX_SEI_NUT
    ASSERT_TRUE(inspector.Feed(nal.data(), nal.size()));
    inspector.Finish();

    const auto& sei = inspector.result().sei;
    EXPECT_TRUE(sei.has_content_light_level);
    EXPECT_EQ(sei.max_content_light_level, 1000u);
    EXPECT_EQ(sei.max_pic_average_light_level, 400u);
}

// ==========================================================================
// VVC 带内参数集（TS / 裸流：extradata 里没有 SPS/PPS，只能从包里捡）
//
// 这份 SPS 是 libvvenc 的真实产物（1080p / 10bit / 4:2:0，无 subpic、
// 无 extra_sh_bit），与 tests/unit/test_vvc_frame_order_tracker.cpp 里用的是
// 同一串字节。带内路径没法用"程序化参数集"验证 —— 那样就绕过了被测的
// SPS/PPS 解析这一环。
// ==========================================================================

const std::vector<uint8_t> kRealVvcSps = {
    0x01, 0x0B, 0x02, 0x33, 0x80, 0x00, 0x00, 0x0F, 0x02, 0x00, 0x43, 0x91, 0x88, 0x04, 0xBA, 0xD5, 0x7B,
    0xFF, 0xFC, 0x6F, 0x6B, 0xFB, 0xFF, 0xB9, 0x89, 0x80, 0x88, 0x05, 0x09, 0x10, 0x09, 0x00, 0x40,
};

// PPS RBSP：no_pic_partition_flag = 1（整幅一个 tile / 一个 slice ⇒ 没有地址字段），
// 后面按 7.3.2.4 补齐解析器会读的 QP 段。
std::vector<uint8_t> MakeVvcPpsPayload(int pic_init_qp_minus26) {
    BitWriter w;
    w.Put(0, 6);                  // pps_pic_parameter_set_id
    w.Put(0, 4);                  // pps_seq_parameter_set_id
    w.PutBool(false);             // pps_mixed_nalu_types_in_pic_flag
    w.PutUE(1920);                // pps_pic_width_in_luma_samples
    w.PutUE(1080);                // pps_pic_height_in_luma_samples
    w.PutBool(false);             // pps_conformance_window_flag
    w.PutBool(false);             // pps_scaling_window_explicit_signalling_flag
    w.PutBool(false);             // pps_output_flag_present_flag
    w.PutBool(true);              // pps_no_pic_partition_flag = 1
    w.PutBool(false);             // pps_subpic_id_mapping_present_flag
    w.PutBool(false);             // pps_cabac_init_present_flag
    w.PutUE(0);                   // pps_num_ref_idx_default_active_minus1[0]
    w.PutUE(0);                   // pps_num_ref_idx_default_active_minus1[1]
    w.PutBool(false);             // pps_rpl1_idx_present_flag
    w.PutBool(false);             // pps_weighted_pred_flag
    w.PutBool(false);             // pps_weighted_bipred_flag
    w.PutBool(false);             // pps_ref_wraparound_enabled_flag
    w.PutSE(pic_init_qp_minus26); // pps_pic_init_qp_minus26
    w.PutBool(false);             // pps_cu_qp_delta_enabled_flag
    w.PutBool(false);             // pps_chroma_tool_offsets_present_flag
    w.PutBool(false);             // pps_deblocking_filter_control_present_flag
    // no_pic_partition_flag = 1 ⇒ 这里**没有** pps_*_info_in_ph_flag 段
    w.PutBool(false); // pps_picture_header_extension_present_flag
    w.PutBool(false); // pps_slice_header_extension_present_flag
    w.PutBool(false); // pps_extension_flag
    w.PutBool(true);  // rbsp trailing bits
    return w.bytes();
}

TEST(VideoEsInspectorTests, VvcInBandParameterSetsEnableSliceParsing) {
    // 一个完整的带内包：SPS + PPS + PH + 一个 I slice。extradata 通过
    // SetVvcParameterSets 一份都不给，参数集只能靠 InspectVvc 自己捡。
    std::vector<uint8_t> packet = MakeVvcAnnexB(15, kRealVvcSps);                 // SPS
    const std::vector<uint8_t> pps_nal = MakeVvcAnnexB(16, MakeVvcPpsPayload(4)); // PPS
    packet.insert(packet.end(), pps_nal.begin(), pps_nal.end());
    const std::vector<uint8_t> ph = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    packet.insert(packet.end(), ph.begin(), ph.end());

    BitWriter slice_bits;
    slice_bits.PutBool(false); // 外部 PH
    slice_bits.PutUE(2);       // I
    slice_bits.PutBool(false); // no_output（IDR）
    slice_bits.PutSE(0);       // sh_qp_delta
    const std::vector<uint8_t> slice = MakeVvcAnnexB(7, slice_bits.bytes());
    packet.insert(packet.end(), slice.begin(), slice.end());

    VideoEsInspector with_sets;
    with_sets.Reset(AV_CODEC_ID_VVC);
    with_sets.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    ASSERT_TRUE(with_sets.Feed(packet.data(), packet.size()));
    with_sets.Finish();
    // 参数集真的被用上了：能解出类型 ⇒ SPS 与 PPS 都解析成功
    EXPECT_EQ(with_sets.result().slices.slice_count, 1);
    EXPECT_TRUE(with_sets.result().slices.analyzed);

    // 对照组：同一个包里把 SPS/PPS 去掉，slice 就无从解析（类型不计入）。
    // 这一条用来证明上面的 1 是"参数集被捡到"换来的，而不是碰巧数到一条。
    std::vector<uint8_t> bare = MakeVvcAnnexB(19, MakeVvcPhPayload(true, 0));
    bare.insert(bare.end(), slice.begin(), slice.end());
    VideoEsInspector without_sets;
    without_sets.Reset(AV_CODEC_ID_VVC);
    without_sets.SetNalFraming(VideoEsInspector::NalFraming::AnnexB);
    ASSERT_TRUE(without_sets.Feed(bare.data(), bare.size()));
    without_sets.Finish();
    EXPECT_EQ(without_sets.result().slices.slice_count, 0);
    EXPECT_FALSE(without_sets.result().slices.qp_unavailable_reason.empty())
        << "拿不到参数集时要说明原因，而不是静默给 0";
}
