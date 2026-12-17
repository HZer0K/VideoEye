// 容器类 QC 规则：容器基础项、MPEG-TS 传输层与 PES 载荷、
// AVI / FLV / ASF / OGG 老式容器、纯音频容器、MP4/fMP4、HLS / DASH 与直播语义。
//
// 从 QcRuleDefaults.cpp 按主题拆出；规则内容与排列顺序逐字未动。

#include "core/qc/QcRuleDefaults.h"
#include "core/qc/QcRuleDefaultsInternal.h"

namespace videoeye {
namespace qc {
namespace detail {

using namespace model;

void AppendContainerRules(std::vector<QcRule>& rules) {
    RuleSink add(rules);

    // ---- 容器 ----
    add("container.duration_invalid", "时长异常", IssueCategory::Container, IssueSeverity::Critical, QcRuleOp::MinBelow,
        0.01, "s", "容器时长缺失或接近 0，多数播放器无法正确 seek。",
        "重新封装时用 -movflags +faststart 或写回正确的 duration/mvhd。");

    add("container.unseekable", "不可随机访问", IssueCategory::Container, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "", "底层 IO 不支持 seek（管道/网络流），只能线性播放。",
        "确认输入为本地文件；网络场景请使用支持 Range 请求的协议。");

    add("container.moov_after_mdat", "moov 位于 mdat 之后", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "MP4 索引在媒体数据之后（未 faststart），点播需下载完整个文件才能起播。",
        "重封装时加 -movflags +faststart，或用 qt-faststart 前置 moov。");

    add("container.missing_video", "缺少视频流", IssueCategory::Container, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "",
        "文件中没有视频流。纯音频（播客/音乐）本来就不需要视频轨，所以通用模板只提示不扣分；"
        "交付场景请用广播/短视频模板检查。",
        "确认转码参数是否误用了 -vn。");

    add("container.missing_audio", "缺少音频流", IssueCategory::Container, IssueSeverity::Warning, QcRuleOp::NonZero,
        0.0, "",
        "文件中没有音频流。是否需要音轨取决于用途：屏幕录制、监控、Bink/G2M 一类视频格式本来就没有"
        "音轨，所以通用模板只提示不扣分；交付场景请用广播/短视频模板按错误处理。",
        "确认转码参数是否误用了 -an。");

    add("container.extension_mismatch", "扩展名与实际容器不符", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "文件扩展名与实际封装格式不一致。FFmpeg 等按内容探测的工具可正常打开，"
        "但按扩展名选择解析器的播放器/剪辑工具/上传平台会打开失败或识别错误。",
        "方案一：按实际容器重命名扩展名（如 xxx.ts 实为 MOV 则改为 xxx.mov）；"
        "方案二：转封装为扩展名对应的容器，流不重编码："
        "ffmpeg -i 输入.ts -c copy 输出.mp4。");

    // ---- MPEG-TS 传输层 ----
    //
    // 这一组读的是 AnalysisResult::ts_transport，由 AnalysisEngine 按字节再扫一遍
    // TS 包头得出（avformat 的 demux 看不到包头）。所有计数只覆盖扫描窗口，
    // 每条规则的说明里都会带出"扫了多少 / 共多少"。
    add("container.ts.missing_pat", "缺少 PAT", IssueCategory::Container, IssueSeverity::Critical, QcRuleOp::NonZero,
        0.0, "",
        "传输流里没有 PAT（节目关联表），无法得知节目与 PMT PID。"
        "多数机顶盒/播放器会直接判定为无效流。",
        "确认切片/录制时保留了 PSI；从裸流重封装时用 -mpegts_flags +resend_headers。");

    add("container.ts.missing_pmt", "PMT 缺失", IssueCategory::Container, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "",
        "PAT 声明了节目但没解析到 PMT（节目映射表），流表不完整 —— "
        "播放器知道有节目，却不知道里面有什么。",
        "检查 PMT PID 是否被过滤、PMT 周期是否过长；重封装时确保 PAT 与 PMT 同周期重复。");

    add("container.ts.sync_loss", "传输流失步", IssueCategory::Container, IssueSeverity::Error, QcRuleOp::NonZero, 0.0,
        "", "同步字节 0x47 丢失后重新对齐过。常见于录制中断、切片拼接、传输损伤。",
        "确认源是否被截断/拼接；线性收录场景下检查接收端信号质量。");

    add("container.ts.continuity_error", "连续计数错误", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.01, "%",
        "同一 PID 的 continuity_counter 不连续（丢包 / 乱序 / 拼接点）。"
        "比例过高说明传输链路或封装有问题。",
        "先看错误集中在哪些 PID 与时间点；偶发几条通常只影响该处画面，持续高位需排查链路。");

    add("container.ts.pcr_gap", "PCR 间隔过大", IssueCategory::Container, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        100.0, "ms", "PCR 稀疏会让解码端的缓冲与时钟恢复失控（DVB 要求远小于该值）。",
        "检查复用器是否按规范写 PCR（通常每个视频 PID 每 40 ms 一次）；"
        "转码/重封装时不要丢弃 PCR。");

    add("container.ts.scrambled", "加扰流", IssueCategory::Container, IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "",
        "传输流被加扰。解复用本身不受影响，但 ES 载荷不可读，"
        "编码参数与码流类结论不可信。",
        "对加密内容先解密再分析；QC 结论里应注明这是加密流，参数类结论仅供参考。");

    add("container.ts.scan_incomplete", "TS 只扫描了窗口", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "传输层体检只扫描了文件前一部分。失步 / 连续计数 / PCR 结论只代表扫描窗口。",
        "需要整条流结论时把 AnalysisOptions::ts_transport_max_packets 设为 0（扫完整个文件）。");

    // ---- MPEG-TS PES 载荷级 ----
    //
    // 只看包头看不出这两件事：视频一路没有随机接入点（画面正常，但 seek 与
    // 起播都要从头解码）、某个 PID 中途断了（后半段直接冻住/静音）。
    // 度量单位都是毫秒，与 pcr_gap 同口径。
    add("container.ts.no_idr", "长时间没有 IDR", IssueCategory::Gop, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        10000.0, "ms",
        "视频流最长的一段没有 IDR/CRA（随机接入点）：播放器无法在此处起播或 seek，"
        "只能退回到上一个关键帧从头解码。",
        "缩短关键帧间隔（如 -g 50 配合 -keyint_min 50 -sc_threshold 0），"
        "并确认转码/拼接环节没有把 IDR 全部吃掉。");

    add("container.ts.pid_stall", "PID 断流", IssueCategory::Container, IssueSeverity::Warning, QcRuleOp::MaxExceeded,
        5000.0, "ms",
        "同一 PID 相邻 PES 的时间间隔过大（含某个 PID 比同节目其它流提前停止），"
        "表现为画面冻住、声音中断，或整段内容后半部分缺失。",
        "检查复用器是否掉流、录制是否中断；单条 ES 提前结束时确认是内容本身如此还是封装丢了数据。");

    // ---- 老式容器 AVI / FLV / ASF / OGG ----
    //
    // 这四种格式以前只有结构树、没有 QC 规则（"能看不能判"）。这一组的共同前提是
    // AnalysisResult::container_diagnostics 里对应 analyzed=true —— 只有输入确实是
    // 该容器、且是本地文件时才会填充（网络源不重扫），否则一律不报。
    //
    // 判定依据是解析器在遍历 RIFF 块 / FLV tag / ASF 对象 / Ogg 页时顺手记下的
    // 结构事实，与 FFmpeg demux 相互独立：FFmpeg 能打开不代表"索引/时序/收尾"是好的。

    // AVI：索引（idx1 / indx / dmlh）与截断。>1 GB 的文件问题主要出在这里。
    add("container.avi.riff_size_exceeds_file", "RIFF 声明长度超过文件大小", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "",
        "顶级 RIFF 声明的长度超过文件实际大小，文件被截断（录制中断 / 下载不全）。",
        "确认源文件完整性；只修末尾时重新封装即可。");

    add("container.avi.missing_index", "AVI 缺少索引", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "既没有传统 idx1 索引，也没有 OpenDML indx 索引。只能顺序读取，"
        "拖动进度条需要从头扫描；超过 4 GB 的文件 seek 会明显不准。",
        "完整文件应带索引；用 ffmpeg -c copy 重新封装会重建索引。");

    add("container.avi.index_bad_offsets", "AVI 索引偏移越界", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "个", "idx1 中存在偏移 + 长度越过文件末尾的条目，seek 到这些帧会读到越界数据。",
        "文件被截断或索引写坏；重新封装重建索引。");

    add("container.avi.indx_truncated", "OpenDML 索引被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "indx 头声明的条目数超出该块实际长度，按索引长跳转会落到错误偏移。",
        "确认文件完整；重新封装让 muxer 重写 OpenDML 索引。");

    add("container.avi.no_opendml", "OpenDML 头缺失", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "存在 OpenDML 扩展 RIFF（'AVIX'）但没有 dmlh 头，"
        "跨 4 GB 边界的 seek 会失真。",
        "确认文件完整；重新封装补上 dmlh。");

    add("container.avi.truncated_chunks", "AVI 块被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "有 RIFF 块声明的长度越过文件末尾，数据不完整（通常影响末尾）。",
        "确认文件来源完整；有问题就重新封装。");

    add("container.avi.zero_length_streams", "AVI 存在零长度流", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "音视频流的 strh.dwLength 为 0，时长/帧数只能靠扫描推算，进度条与 seek 会失效。",
        "常见于录制中断；重新封装让 muxer 回填正确长度。");

    // FLV：时序、序列头、完整性。
    add("container.flv.missing_metadata", "FLV 缺失 onMetaData", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "没有 onMetaData 脚本标记，播放器拿不到时长/分辨率，需要扫完整文件才能出进度条。",
        "用 ffmpeg -c copy 重新封装写入元数据。");

    add("container.flv.missing_avc_sequence_header", "FLV 缺少序列头", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "H.264/HEVC/AV1 视频全程没有 Sequence Start 包头，缺少 SPS/PPS，解码器无法初始化。",
        "拼接文件时保证每个分段都带序列头，或转码重新生成完整文件。");

    add("container.flv.timestamp_backwards", "FLV 时间戳回退", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "次", "同一类型 tag 内时间戳出现回退，时序错乱会导致卡顿、音画不同步。",
        "拼接错误的 FLV 常见；转码修复时间轴。");

    add("container.flv.truncated_tags", "FLV tag 被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "tag 的完整数据越过文件末尾，文件被截断，末尾数据缺失。",
        "确认下载/录制完整；重新转封装修复。");

    add("container.flv.tag_size_mismatch", "FLV PreviousTagSize 不匹配", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "处", "PreviousTagSize 声明值与实际 tag 长度不符，严格校验的播放器会拒绝后续 tag。",
        "通常由拼接脚本引入；重新封装。");

    // ASF/WMV/WMA：头完整性、数据对象、时长。
    add("container.asf.missing_data_object", "ASF 缺少数据对象", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "遍历整个文件没有找到 ASF Data Object，只有头/元数据，没有可播放的媒体数据。",
        "确认源文件完整；补上媒体数据后重新封装。");

    add("container.asf.header_object_size_invalid", "ASF 对象大小无效", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "个",
        "对象 size 小于对象头（24 字节）或越过文件末尾，该对象及其后的解析不可信。",
        "ASF 头至少 24 字节；文件被截断时重新获取源文件。");

    add("container.asf.header_size_exceeds_file", "ASF 头被截断", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "Header Object 声明长度超过文件实际大小，文件头被截断，元数据与流属性可能不完整。",
        "重新下载/复制源文件。");

    add("container.asf.duration_invalid", "ASF 时长无效", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "File Properties 解析出的时长为 0 或负值，进度条 seek 不可用。",
        "常见于未正常收尾的录制文件；重新封装回填时长。");

    // OGG：页序号、BOS/EOS、截断、重同步。
    add("container.ogg.page_sequence_gap", "OGG 页序号不连续", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "逻辑流的 page_seq 出现缺口（丢页）或回退（拼接错位），对应位置数据缺失。",
        "检查录制/拼接链路；转码修复时间轴。");

    add("container.ogg.missing_bos", "OGG 缺少起始页", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "个", "逻辑流的第一个页面不是 BOS，文件开头被截断，缺少 codec 标识头。",
        "文件开头丢失，无法初始化解码器；重新获取完整文件。");

    add("container.ogg.missing_eos", "OGG 缺少结束页", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "逻辑流扫描到文件末尾仍未出现 EOS，文件没有正常收尾（截断 / 录制中断）。",
        "确认文件完整性；需要可分发时重新封装。");

    add("container.ogg.truncated_pages", "OGG 页被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "页", "页的 header/segment table/数据越过文件末尾，页数据不完整。",
        "通常只影响最后一页；确认文件来源完整。");

    add("container.ogg.resyncs", "OGG 重新同步", IssueCategory::Container, IssueSeverity::Info, QcRuleOp::NonZero, 0.0,
        "次", "解析时找不到 \"OggS\" 同步码并重新对齐，说明前面字节不对齐或中间损坏。",
        "偶发一次通常是文件中间被改写；持续出现说明容器损坏，需要重新获取。");

    // MKV / WebM：索引、Cluster 时间轴、CodecPrivate、截断。
    // 事实来自 MkvContainerScanner 的元素级顺序扫描（只读元素头，不建树），
    // 因此这些结论覆盖整份文件，不受结构页元素树上限的影响。
    add("container.mkv.missing_cues", "MKV 缺少 Cues 索引", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "文件里没有 Cues 索引，播放器/剪辑软件只能线性扫到目标位置，拖动进度条与帧级定位会非常慢甚至失效。",
        "重新封装让 muxer 写索引：ffmpeg -i 输入.mkv -c copy 输出.mkv"
        "（录制/直播用 -live 1 写出的文件通常没有 Cues）。");

    add("container.mkv.cluster_timestamp_backwards", "MKV Cluster 时间戳回退", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::MaxExceeded, 0.0, "次",
        "相邻 Cluster 的时间戳出现回退，时间轴非单调，播放会卡顿、音画不同步，seek 落点也会错乱。",
        "多半是分段拼接时没重排时间戳；用 ffmpeg 重封装或重新转码修复时间轴。");

    add("container.mkv.missing_codec_private", "MKV 轨道缺少 CodecPrivate", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::MaxExceeded, 0.0, "条",
        "H.264/HEVC/AAC/Vorbis 轨道的 CodecPrivate（avcC / hvcC / AudioSpecificConfig / Vorbis 头）缺失，"
        "解码器无法初始化，表现为能识别轨道但黑屏或无声。",
        "重新封装/转码生成完整参数集；不要用 --no-private 之类的裁剪选项。");

    add("container.mkv.unknown_size_element", "MKV 存在未知长度元素", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::MaxExceeded, 0.0, "个",
        "有元素用「长度未知」写法（size 全 1），通常是流式写出的文件：Segment/Cluster 的结束位置靠后续元素推断，"
        "元数据里常常连带缺少 Duration 与 Cues。",
        "点播分发前用 -c copy 重新封装，让 muxer 回填长度与索引。");

    add("container.mkv.truncated", "MKV 元素越过文件末尾", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "元素头或载荷长度越过 Segment / 文件末尾，文件被截断，末尾数据缺失。",
        "确认拷贝/录制完整；源文件不完整时重新获取。");

    add("container.mkv.scan_incomplete", "MKV 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "元素级体检撞到元素预算上限提前结束，Cues / 时间戳回退等结论只代表已扫描的部分。",
        "文件极大或高度畸形时才出现；需要完整结论时用正常封装的文件复核。");

    // MXF（SMPTE 377M / KLV）：分区结构、索引、收尾完整性与 KLV 损伤。
    // 事实来自 MxfStructureAnalyzer 的顺序 KLV 扫描 + 文件尾反向 RIP 探测。
    add("container.mxf.missing_footer_partition", "MXF 缺少 Footer 分区", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "文件有 Header/Body 分区却没有 Footer 分区，说明写入被中途打断（掉电、进程被杀、存储写满），"
        "文件没有正常收尾。部分摄录设备与后期系统会拒绝导入，或只能按破损素材做只读抢救。",
        "重新录制或重新导出；已损坏的文件可用 ffmpeg -i 输入.mxf -c copy 输出.mxf 重新封装成完整文件。");

    add("container.mxf.missing_rip", "MXF 缺少片尾 RIP 索引", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "",
        "文件尾没有 Random Index Pack（RIP）。RIP 记录每个分区在文件中的位置，缺了它播放器与后期系统"
        "必须从文件头线性扫描才能定位分区，打开与随机访问都会明显变慢。",
        "用支持 RIP 的复用器重新封装（例如 ffmpeg -i 输入.mxf -c copy 输出.mxf）；不要手工截断原始录制文件。");

    add("container.mxf.missing_index", "MXF 缺少 Index Table", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "扫完整个文件都没有发现 Index Table Segment。MXF 的精确定位依赖索引表，缺了它只能按近似帧率估算位置，"
        "拖动进度条容易落到非关键帧，逐帧预览明显变慢。",
        "重新封装让复用器写入索引；录制类设备确认已开启索引写入。");

    add("container.mxf.missing_primer", "MXF 缺少 Primer Pack", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "",
        "Header 分区里没有 Primer Pack。Primer 是「动态 UL → 标签」的映射表，缺了它描述符里的动态标签无法解析，"
        "部分后期系统读不到编码、分辨率、帧率等基本信息。",
        "用标准复用器重新导出；不要使用手工拼装的 MXF。");

    add("container.mxf.truncated_klv", "MXF KLV 越过文件末尾", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.0, "处", "有 KLV 声明的长度越过文件末尾，末尾数据缺失（拷贝、传输或录制中断）。",
        "校验文件完整性并重新获取；截断的文件不要用作母版。");

    add("container.mxf.resync", "MXF 结构重新同步", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.0, "次",
        "解析时多次出现键前缀失配（本该是 06 0E 2B 34 的 SMPTE 键位置不是），说明字节流里混入垃圾或结构被破坏。",
        "重新导出或重新获取；仍可播放时用 ffmpeg -c copy 重新封装以重建结构。");

    add("container.mxf.scan_incomplete", "MXF 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "",
        "体检在扫到文件尾之前就结束了（扫描窗口或 KLV 对象预算用尽），Footer / Index Table 等结论只覆盖已扫描的部分。",
        "文件极大或高度畸形时才出现；需要完整结论时用正常封装的素材复核。");

    // MPEG-PS（.mpg/.vob/.m2p）：截断、时间戳单调性与 PSM 对账。
    add("container.ps.truncated_start_code", "PS 起始码越过文件末尾", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.0, "处", "有起始码声明的包长度越过文件末尾，文件被截断。", "校验完整性后重新获取。");

    add("container.ps.timestamp_backwards", "PS 解码时间回退", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::MaxExceeded, 0.0, "次",
        "同一流内 DTS 出现回退。PS 按解码序排列，DTS 必须单调非降；回退意味着时间轴错乱，"
        "播放会卡顿、音画不同步，多段拼接的文件尤其常见。",
        "重新封装重排时间戳：ffmpeg -fflags +genpts -i 输入.mpg -c copy 输出.mpg，或直接重新转码。");

    add("container.ps.stream_without_timestamp", "PS 流缺少时间戳", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.0, "条",
        "有视频/音频流一个时间戳都没有。没有 PTS/DTS，播放器只能按帧率推算位置，"
        "起播偏移与音画同步都会逐渐漂移。",
        "用 -fflags +genpts 重新封装生成时间戳，或从正常录制的源重新导出。");

    add("container.ps.stream_map_mismatch", "PS 流映射与实际不符", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::MaxExceeded, 0.0, "条",
        "PSM（Program Stream Map）声明的基本流与实际 PES 对不上：有流没被声明，或有声明却没有任何数据。"
        "播放器只能按 stream_id 猜编码，猜错时会解不出画面或声音。",
        "重新封装让复用器重写 PSM；不要手工裁剪或拼接 PS 流。");

    add("container.ps.scan_incomplete", "PS 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "只扫描了文件的前一部分，End Code / 时间戳回退等结论只代表已扫描的部分。",
        "文件极大时才出现；需要完整结论时用正常封装的素材复核。");

    // ---- 纯音频容器 WAV / FLAC / MPEG Audio / AIFF / CAF ----
    //
    // 这一组的前提同样是 container_diagnostics 里对应 analyzed=true。事实来自
    // AudioStructureAnalyzer 的块/帧级扫描，与 FFmpeg demux 独立：纯音频容器的
    // 结构约束很弱（尤其 MP3 没有索引），"能播"并不能说明"结构完整"。

    // WAV：fmt / data 的必需性、块对齐、RF64 扩展。
    add("container.wav.riff_size_exceeds_file", "WAV RIFF 声明长度超过文件大小", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "",
        "顶级 RIFF 声明的长度超过文件实际大小，文件被截断（录制中断 / 下载不全）。",
        "确认源文件完整性；只缺末尾时重新封装即可。");

    add("container.wav.missing_fmt", "WAV 缺少 fmt 块", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 fmt 块（或长度不足 16 字节），无法从容器得到编码、声道、采样率与位深。",
        "重新封装写入标准 fmt 块；确认源文件不是被手工裁剪的。");

    add("container.wav.missing_data", "WAV 缺少音频数据", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 data 块或 data 块长度为 0，文件里没有可播放的音频采样。",
        "确认源文件完整；录制中断的文件需要重新获取。");

    add("container.wav.invalid_fmt", "WAV fmt 参数无效", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "fmt 块存在，但格式标签/声道/采样率不可用，解码器无法建立正确的音频参数。",
        "重新封装或转码；核对写文件工具是否按 WAVEFORMATEX 正确填写。");

    add("container.wav.data_not_block_aligned", "WAV 数据长度未按 blockAlign 对齐", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "字节",
        "data 块长度不是 blockAlign 的整数倍，末尾多出零头。通常是文件被裁剪，或复用器按错误的对齐写出。",
        "确认文件完整；需要交付时重新封装。");

    add("container.wav.rf64_missing_ds64", "RF64 缺少 ds64 块", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "",
        "RF64/BW64 是超过 4 GB 的 WAV 变体，真实长度与采样数写在 ds64 块里；缺少它时按 32 位长度读取会截断音频。",
        "用支持 RF64 的复用器重新写出：ffmpeg -i 输入.wav -c copy 输出.wav");

    add("container.wav.truncated_chunks", "WAV 块被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "有 RIFF 块声明的长度越过文件末尾，块数据不完整（通常影响末尾的 data）。",
        "确认文件来源完整；重新封装修复。");

    add("container.wav.scan_incomplete", "WAV 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "块数达到防御性上限，体检提前结束；结论只代表已扫描的块。",
        "文件极大或高度畸形时才出现；用正常封装的素材复核。");

    // FLAC：元数据块链与 STREAMINFO 的必填字段。
    add("container.flac.metadata_truncated", "FLAC 元数据块被截断", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "有元数据块声明的长度越过文件末尾，文件被截断或块长度写坏。",
        "确认文件完整；用 flac/ffmpeg 重新封装。");

    add("container.flac.md5_missing", "FLAC 缺少音频 MD5", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "",
        "STREAMINFO 的 16 字节 MD5 全为 0：编码器没有写入音频校验和，无法校验解码后的采样是否与编码时一致。",
        "用 flac 重新编码（默认写 MD5）；若源头是流式输出，转成文件后再校验。");

    add("container.flac.block_size_invalid", "FLAC 块大小字段无效", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "STREAMINFO 的 min/max block size 为 0 或 min > max，解码器行为不可预期。",
        "重新编码；确认写 STREAMINFO 的工具符合规范。");

    add("container.flac.total_samples_zero", "FLAC 总样本数为 0", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "STREAMINFO 没有回填总样本数，时长未知，进度条与 seek 只能靠扫描估算。",
        "把流式输出落成完整文件；或用 flac 重新封装回填长度。");

    add("container.flac.scan_incomplete", "FLAC 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "元数据块达到上限或中途被截断，体检提前结束。",
        "文件极大或畸形时才出现；用正常封装的素材复核。");

    // MPEG Audio（MP1/MP2/MP3）：无索引，靠帧序列与 VBR 头对账。
    add("container.mpeg_audio.resyncs", "MPEG 音频重新同步", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "次", "找到音频帧之后又失去同步并重新对齐，说明中间有丢帧、拼接错位或垃圾字节混入。",
        "检查录制/拼接链路；需要可分发时重新编码或重新封装。");

    add("container.mpeg_audio.truncated_frame", "MPEG 音频帧被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "最后一帧的长度越过文件末尾，文件被截断（下载不全 / 录制中断），末尾采样缺失。",
        "确认源文件完整；重新获取或转码。");

    add("container.mpeg_audio.leading_junk", "MPEG 音频首帧前有非帧数据", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "字节",
        "标签结束到第一个音频帧之间有多余字节。播放器通常能跳过，但严格校验的工具会当成损坏。",
        "重新封装/重新写标签；确认拼接脚本没有残留旧标签。");

    add("container.mpeg_audio.vbr_frame_count_mismatch", "MPEG 音频 VBR 帧数不符", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "帧",
        "VBR 头（Xing/Info/VBRI）声明的帧数与实际扫描到的帧数相差超过 1。头部按完整文件写，"
        "对不上说明文件在写入后被裁剪或拼接。",
        "确认文件完整；重新转码或重新封装让头部按实际帧数重写。");

    add("container.mpeg_audio.scan_incomplete", "MPEG 音频体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "",
        "只扫描了文件的一部分（帧数/字节预算或中途失去同步），帧数与 VBR 对账只代表已扫描窗口。",
        "文件很大时才出现；用完整扫描复核。");

    // AIFF / AIFC：COMM 与 SSND 是仅有的两个必需块。
    add("container.aiff.missing_comm", "AIFF 缺少 COMM 块", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 COMM 块，无法得到声道、采样率、位深与采样帧数。",
        "重新封装写入 COMM；确认文件不是被手工裁剪的。");

    add("container.aiff.missing_ssnd", "AIFF 缺少 SSND 音频数据", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 SSND 块，文件里没有可播放的音频采样。",
        "确认源文件完整；录制中断的文件需要重新获取。");

    add("container.aiff.invalid_comm", "AIFF COMM 参数无效", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "COMM 存在但声道/采样率不可用（采样率是 80 位扩展精度浮点）。",
        "重新封装或转码；核对写 AIFF 的工具。");

    add("container.aiff.truncated_chunks", "AIFF 块被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "有 IFF 块声明的长度越过文件末尾，块数据不完整（通常影响 SSND）。",
        "确认文件来源完整；重新封装修复。");

    add("container.aiff.scan_incomplete", "AIFF 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "块数达到防御性上限，体检提前结束；结论只代表已扫描的块。",
        "文件极大或畸形时才出现；用正常封装的素材复核。");

    // CAF：desc / data 必需，data 按 bytesPerPacket 分包。
    add("container.caf.missing_desc", "CAF 缺少 desc 块", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 desc 块，无法得到格式、声道、采样率与位深。",
        "重新封装写入 desc；确认文件不是被手工裁剪的。");

    add("container.caf.missing_data", "CAF 缺少音频数据", IssueCategory::Container, IssueSeverity::Critical,
        QcRuleOp::NonZero, 0.0, "", "没有 data 块或 data 块长度为 0，文件里没有可播放的音频采样。",
        "确认源文件完整；录制中断的文件需要重新获取。");

    add("container.caf.invalid_desc", "CAF desc 参数无效", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "desc 存在但声道/采样率不可用（采样率是 64 位浮点）。",
        "重新封装或转码；核对写 CAF 的工具。");

    add("container.caf.data_not_packet_aligned", "CAF 数据长度未按包对齐", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "字节",
        "data 块长度不是 bytesPerPacket 的整数倍，末尾多出零头。通常是文件被裁剪，或包表与实际数据不一致。",
        "确认文件完整；需要交付时重新封装。");

    add("container.caf.truncated_chunks", "CAF chunk 被截断", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "有 CAF chunk 声明的长度越过文件末尾，chunk 数据不完整。",
        "确认文件来源完整；重新封装修复。");

    add("container.caf.scan_incomplete", "CAF 体检未扫完", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "", "chunk 数达到防御性上限，体检提前结束；结论只代表已扫描的块。",
        "文件极大或畸形时才出现；用正常封装的素材复核。");

    // ---- MP4/fMP4 容器一致性（core/analysis/container/Mp4SampleTableAnalyzer.h，走自研 IsobmffParser）----
    // 这些规则只决定"是否上报 / 以什么级别上报"，问题本身（含具体样本号、偏移、分片号）
    // 由分析器给出；级别取「规则级别」与「分析器级别」中更严重的一侧，
    // 因此把规则调到 Error 可以抬高，调到 Info 也不会把 Error 级发现降没。
    add("container.mp4.sample_count_mismatch", "样本表样本数不一致", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "stts / ctts / stss / stsz / stco 等表的样本数不一致，或缺少 chunk offset 表。",
        "重新封装（-c copy）让 muxer 重写全部 sample table。");

    add("container.mp4.chunk_offset_out_of_range", "样本偏移越过文件末尾", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "个",
        "chunk offset + sample size 超出文件大小，通常是文件被截断或偏移表写坏。",
        "重新下载 / 重新封装；-c copy 重封装会按实际数据重建偏移表。");

    add("container.mp4.dts_not_monotonic", "解码时间回退", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "处", "DTS 出现回退，含 B 帧时解码顺序被打乱，表现为花屏或 seek 卡死。",
        "重新封装让 muxer 重算 stts；检查是否误用了 VFR 输入。");

    add("container.mp4.negative_cts", "合成时间为负", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "ctts 负偏移导致 PTS < 0，部分播放器会出现起播黑帧、首帧被丢或音画不同步。",
        "用 elst 平移代替负 ctts：重新封装时加 -avoid_negative_ts make_zero。");

    add("container.mp4.sample_offset_gap", "chunk 内样本偏移不连续", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "stsz 与 stco/stsc 不自洽，同一 chunk 内样本偏移不等于上一帧结束位置。",
        "重新封装（-c copy）重建 sample table。");

    add("container.mp4.sample_duration_anomaly", "样本时长异常", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个",
        "stts 中某个样本的时长接近整轨时长，或全部样本时长之和与 mdhd.duration 明显不符。"
        "各表样本数可以完全自洽，但时长统计/播放器会误以为整段都有内容，实际可能只有开头一小段可解码。",
        "重新封装并让 muxer 重写 stts/mdhd.duration（ffmpeg -c copy）；"
        "若为工具刻意改写时长，按原始帧率重建时间轴。");

    add("container.mp4.first_sample_not_sync", "首个样本不是关键帧", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "起播必须先解码到下一个 IDR，首屏变慢甚至短时花屏。",
        "重新编码时在起点插入 IDR，或把剪辑点挪到关键帧上。");

    add("container.mp4.elst_first_frame_shift", "elst 造成首帧偏移", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 33.0, "ms", "edit list 把媒体起点推后，开头一段内容不会呈现（首帧被隐藏）。",
        "确认是否为刻意的音视频对齐；否则删除 elst 后重新封装。");

    add("container.mp4.av_start_mismatch", "音视频起点不一致", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 40.0, "ms", "视频与音频首个样本的呈现时间相差过大，表现为开头音画不同步。",
        "统一两侧 elst（-c copy -avoid_negative_ts make_zero），或用 -itsoffset 对齐。");

    add("container.mp4.fragment_sequence_gap", "分片序号不连续", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "moof 的 sequence_number 跳号、重复或回退，播放器无法判断分片顺序。",
        "检查分片拼接脚本，保证序号单调递增且唯一。");

    add("container.mp4.fragment_time_gap", "分片解码时间不连续", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "处", "tfdt 与上一分片的结束时间对不上（时间空洞或回退），分段处会停顿、时长统计偏大。",
        "重新生成分片；拼接多段时要做时间轴平移。");

    add("container.mp4.fragment_data_offset", "分片样本数据位置缺失", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "个",
        "tfhd.base_data_offset / default-base-is-moof / trun.data_offset 三者全无，"
        "播放器无法算出样本数据的文件偏移。",
        "重新封装；CMAF 要求前两者至少有一个。");

    add("container.mp4.multiple_sample_entries", "轨道含多个样本描述", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "个",
        "stsd 声明了多个 sample entry；本项目 track.codec 只取第一个，"
        "其余描述对应的样本可能被误判编码。",
        "确认是否为刻意的多描述（如 Dolby Vision 双层）；否则重新封装只保留一个 entry。");

    // ---- HLS 流媒体包（core/analysis/streaming/HlsManifestAnalyzer.h）----
    // 与 MP4 那一组同样的套路：问题由分析器产出，规则决定要不要报、以什么级别报。
    add("container.hls.missing_target_duration", "缺少目标分片时长", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "媒体播放列表缺少 EXT-X-TARGETDURATION。",
        "补上 #EXT-X-TARGETDURATION:<n>，其值不小于任一 EXTINF 的整数值。");

    add("container.hls.segment_duration_over_target", "分片时长超过目标时长", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "个",
        "存在时长超过 EXT-X-TARGETDURATION 的分片，播放器按 target 预取不足会卡顿。",
        "调大 EXT-X-TARGETDURATION，或重新切片让分片时长稳定。");

    add("container.hls.segment_duration_jitter", "分片时长抖动过大", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::MaxExceeded, 0.25, "", "分片时长忽长忽短，ABR 切换点与 GOP 边界对不齐。",
        "按固定 GOP 切片，让码率 ladder 使用相同的切片点。");

    add("container.hls.discontinuity_unpaired", "discontinuity 未配对", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "处",
        "EXT-X-DISCONTINUITY 没有与之配对的序号、后面没有分片，或音视频两侧位置不一致。",
        "补 EXT-X-DISCONTINUITY-SEQUENCE，并让同一内容的所有 variant / 音轨在同一时间点打标记。");

    add("container.hls.missing_init_section", "缺少初始化段", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "", "fMP4/CMAF 分片没有 EXT-X-MAP 声明初始化段。",
        "用 #EXT-X-MAP:URI=\"init.mp4\" 给出含 moov 的初始化段。");

    add("container.hls.encryption_key", "分片已加密", IssueCategory::Container, IssueSeverity::Info, QcRuleOp::NonZero,
        0.0, "", "清单声明了 EXT-X-KEY，播放依赖密钥服务。",
        "确认密钥服务在目标网络可达；SAMPLE-AES 与 fMP4 组合需确认播放器支持。");

    add("container.hls.partial_segment", "启用 LL-HLS 部分分片", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "个", "清单使用了 EXT-X-PART（Low-Latency HLS）。",
        "确认服务端支持阻塞式播放列表重载，且 CDN 不会缓存部分分片。");

    add("container.hls.variant_bandwidth_mismatch", "实测码率高于声明带宽", IssueCategory::Bitrate,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "条", "实测峰值段码率明显高于 EXT-X-STREAM-INF 的 BANDWIDTH。",
        "按实测峰值更新 BANDWIDTH，或加 VBV/maxrate 让分片码率更平。");

    add("container.hls.variant_resolution_mismatch", "码率阶梯分辨率异常", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "", "ladder 里有流未声明 RESOLUTION，或分辨率与码率顺序矛盾。",
        "给每条 EXT-X-STREAM-INF 补 RESOLUTION，并保证分辨率随码率单调不减。");

    add("container.hls.variant_codec_mismatch", "码率阶梯编码不一致", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "种", "同一条 ladder 混用了不同的视频编码，ABR 切换时解码器要重建。",
        "同一 ladder 使用同一种编码（含 profile/level 兼容）。");

    add("container.hls.variant_keyframe_misalign", "多码率关键帧不对齐", IssueCategory::Gop, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条", "各码率的分片起点（关键帧）时间轴不一致，ABR 无法在切换点无缝切换。",
        "让所有码率层使用相同的 GOP 长度与切片起点。");

    add("container.hls.av_segment_count_mismatch", "音视频分片数量/时长对不上", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "", "视频轨与音轨的分片数量不同，且总时长差超过一个分片。",
        "让音视频使用相同的分片时长并对齐起点。");

    // ---- HLS 业务时间轴（EXT-X-DATERANGE / PROGRAM-DATE-TIME / START / SKIP / I-FRAME）----
    // 这一组不是"分片坏了"，而是"时间轴与业务标记对不上"：广告插播、DVR 回看、
    // 快进档都建立在这些标签上，缺一项就有一类功能静默失效。
    add("container.hls.date_range_open_ended", "广告/章节标记定位不了结束点", IssueCategory::Container,
        // 分析器会在"带 SCTE-35 的开口"上把级别抬到 Warning（finding 与 rule 取更重的一侧），
        // 所以规则表这里按普通章节标记的 Info 登记 —— 否则每条无 SCTE 的章节标记都会变成告警。
        IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "条",
        "EXT-X-DATERANGE 既没有 END-DATE/DURATION，也不是 END-ON-NEXT + CLASS，"
        "广告时段或章节的结束点无从判定（带 SCTE-35 的标记尤其严重）。",
        "补 END-DATE 或 DURATION；结束点由下一段决定时写 END-ON-NEXT=YES 并同时给出 CLASS。");

    add("container.hls.date_range_invalid_date", "EXT-X-DATERANGE 的 START-DATE 不合法", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "条",
        "START-DATE 缺失或不是合法的 ISO 8601 时间，广告位无法换算到时间轴上的位置。",
        "START-DATE 是必填属性，格式同 EXT-X-PROGRAM-DATE-TIME（带 Z 或 ±hh:mm 时区）。");

    add("container.hls.program_date_time_invalid", "EXT-X-PROGRAM-DATE-TIME 无法解析", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "墙钟时间不是合法的 ISO 8601 串。播放器不会校验它，只会在错的时间点插广告或按错的时间 seek。",
        "按 ISO 8601 重写：2026-01-01T00:00:00.000Z 或 2026-01-01T08:00:00+08:00。");

    add("container.hls.program_date_time_drift", "墙钟与媒体时间轴不一致", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::MaxExceeded, 1.0, "s",
        "相邻两处 EXT-X-PROGRAM-DATE-TIME 的差值，与它们之间 EXTINF 之和不等（discontinuity 处不计）。",
        "同一段内容只在一处写 PDT，其余由 EXTINF 推算；拼接后要在 discontinuity 处重设墙钟。");

    add("container.hls.iframe_variant_incomplete", "EXT-X-I-FRAME-STREAM-INF 信息不完整", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "条",
        "快进档缺少 URI 或 BANDWIDTH，客户端无法构造请求，拖动退化成整段 GOP 解码。",
        "EXT-X-I-FRAME-STREAM-INF 必须同时给出 URI 与 BANDWIDTH，URI 指向只含 I 帧分片的播放列表。");

    add("container.hls.start_offset_out_of_range", "EXT-X-START 的起点超出台长", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "s",
        "TIME-OFFSET 的绝对值大于清单覆盖的总时长，播放器会忽略这个推荐起点。",
        "把 TIME-OFFSET 调进 [-总时长, +总时长]；直播常用几秒的负偏移从边缘后退起播。");

    add("container.hls.delta_update_without_sequence", "delta update 缺少序号基准", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "个",
        "用了 EXT-X-SKIP 却没有 EXT-X-MEDIA-SEQUENCE，被跳过的分片无法定位到绝对序号。",
        "delta update 必须同时给 EXT-X-MEDIA-SEQUENCE（当前首片的绝对序号）。");

    // ---- DASH 流媒体包（core/analysis/streaming/DashManifestAnalyzer.h）----
    add("container.dash.segment_timeline_gap", "SegmentTimeline 存在时间缺口", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "处",
        "SegmentTimeline 的相邻 <S> 之间存在时间空洞，播放器会缓冲失败或跳播。",
        "补齐缺失的分片，或用 <S t=...> 显式声明每个区段的起点。");

    add("container.dash.segment_timeline_overlap", "SegmentTimeline 存在时间重叠", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "处",
        "SegmentTimeline 的相邻 <S> 时间倒退，会导致重复播放与音画错位。", "修正 <S> 的 t / d / r，让各区段首尾相接。");

    add("container.dash.missing_segment_info", "缺少分片定位信息", IssueCategory::Container, IssueSeverity::Error,
        QcRuleOp::NonZero, 0.0, "", "Representation 既没有 SegmentTemplate，也没有 SegmentList / SegmentBase。",
        "补 SegmentTemplate（推荐），或至少给 SegmentBase + indexRange。");

    add("container.dash.representation_bandwidth_mismatch", "实测码率高于声明带宽", IssueCategory::Bitrate,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "条", "实测峰值段码率明显高于 Representation@bandwidth。",
        "按实测峰值更新 bandwidth，或加 VBV/maxrate 让分片码率更平。");

    add("container.dash.representation_resolution_mismatch", "码率阶梯分辨率异常", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "ladder 里有 Representation 未声明 width/height，或分辨率与码率顺序矛盾。",
        "给每个 Representation 补 width / height，并保证分辨率随码率单调不减。");

    add("container.dash.representation_codec_mismatch", "码率阶梯编码不一致", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "种",
        "同一条 ladder 混用了不同的视频编码，ABR 切换时解码器要重建。",
        "同一 ladder 使用同一种编码（含 profile/level 兼容）。");

    add("container.dash.variant_keyframe_misalign", "多码率关键帧不对齐", IssueCategory::Gop, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条", "各 Representation 的分片起点（关键帧）时间轴不一致。",
        "让所有码率层使用相同的 GOP 长度与切片起点。");

    add("container.dash.av_segment_count_mismatch", "音视频分片数量/时长对不上", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "", "同一 Period 内视频轨与音轨的总时长差超过一个分片。",
        "让音视频使用相同的分片时长并对齐起点。");

    // ---- DASH 描述符（DRM / 事件流 / 角色 / 强制扩展 / 对时）----
    // 这几样过去在 DashManifestAnalyzer 里零匹配，加密流只能看到一个"看起来正常"的空壳。
    add("container.dash.content_protection", "DASH 流已加密", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "个",
        "Representation 声明了 ContentProtection（Widevine / PlayReady / CENC ...）。"
        "加密本身不是缺陷，但分片载荷不可读，码流类结论仅供参考。",
        "确认 License 服务器在目标网络可达，并核对 default_KID 与内容实际使用的密钥一致。");

    add("container.dash.content_protection_missing_key_id", "加密声明缺少 default_KID", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "个",
        "声明了 mp4protection（CENC）却没有 cenc:default_KID，客户端不知道用哪一把钥匙。",
        "在 mp4protection 的 ContentProtection 上补 cenc:default_KID=\"<UUID>\"，与封装时的 KID 一致。");

    add("container.dash.content_protection_unknown_scheme", "无法识别的加密方案", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "种",
        "ContentProtection 的 schemeIdUri 不在已知 DRM 系统里（Widevine / PlayReady / ClearKey / FairPlay ...）。",
        "确认 schemeIdUri 是否拼错；自研 DRM 需要在播放器里注册对应的解密模块。");

    add("container.dash.live_missing_utc_timing", "直播 MPD 没有 UTCTiming", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "dynamic MPD 未声明取时方式，客户端只能信本地时钟，机顶盒时间偏差会直接导致起播慢或卡在旧画面。",
        "在 <MPD> 下加 <UTCTiming schemeIdUri=\"urn:mpeg:dash:utc:http-head:2014\" value=\"<取时 URL>\"/>。");

    add("container.dash.utc_timing_invalid", "UTCTiming 声明不完整", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "条", "UTCTiming 缺少 schemeIdUri 或 value，等同于没声明。",
        "schemeIdUri 说明取时方式（direct / http-head / ntp），value 是时间串或取时 URL，两者都必填。");

    add("container.dash.event_stream", "含事件流（广告/章节标记）", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "个", "MPD 里有 EventStream（SCTE-35 over DASH、章节、业务事件都走这条）。",
        "确认播放器认识对应的 schemeIdUri，否则这些标记会被静默忽略。");

    add("container.dash.event_stream_invalid", "EventStream 声明不完整", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "处",
        "EventStream@timescale 为 0，或有 <Event> 缺少 presentationTime，事件时间无法定位。",
        "timescale 用正整数，每个 <Event> 给 presentationTime（单位同 timescale）。");

    add("container.dash.missing_role", "多条同类型流缺少 Role 标注", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "条",
        "一个 Period 里有多条同类型 AdaptationSet，其中部分没有 <Role>，客户端无法判定主轨。",
        "主轨加 <Role schemeIdUri=\"urn:mpeg:dash:role:2011\" value=\"main\"/>，备轨用 alternate / dub。");

    add("container.dash.essential_property", "声明了强制扩展属性", IssueCategory::Container, IssueSeverity::Info,
        QcRuleOp::NonZero, 0.0, "种", "清单里的 EssentialProperty 是客户端必须理解的扩展，不认识就应当拒绝播放该表示。",
        "确认目标播放器支持这些 scheme；不支持时考虑把该表示从 MPD 里去掉。");

    add("container.dash.essential_property_unknown", "EssentialProperty 缺少 schemeIdUri", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "条",
        "EssentialProperty 没有 schemeIdUri，无法判断客户端能不能处理；若其实可忽略应改用 SupplementalProperty。",
        "补上 schemeIdUri，或改用 SupplementalProperty。");

    // ---- HLS / DASH 通用（core/analysis/streaming/SegmentQcAnalyzer.h）----
    add("container.streaming.segment_missing_file", "分片文件不存在", IssueCategory::Container, IssueSeverity::Warning,
        QcRuleOp::NonZero, 0.0, "个", "清单声明的本地分片在磁盘上找不到。", "补齐分片文件，或修正清单里的相对路径。");

    add("container.streaming.segment_container_invalid", "分片容器解析失败", IssueCategory::Container,
        IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "个", "分片文件存在，但用已有的容器分析器解析失败。",
        "单独打开该分片看具体报错；常见原因是分片被截断或缺少初始化段。");

    // ---- HLS / DASH 直播（live）语义 ----
    // 直播包不是"格式不同"，而是"这份清单只是某一时刻的快照"。下面几条只在
    // type="dynamic" 的 MPD 或没有 EXT-X-ENDLIST 的播放列表上产出，与点播规则互不干扰。
    add("container.dash.live_missing_availability_start_time", "直播 MPD 缺少 availabilityStartTime",
        IssueCategory::Container, IssueSeverity::Error, QcRuleOp::NonZero, 0.0, "",
        "dynamic MPD 未给出 availabilityStartTime，客户端无法由分片起点算出该分片此刻是否可用。",
        "在 <MPD> 上补 availabilityStartTime=\"<UTC 时间>\"（如 2026-01-01T00:00:00Z）；规范对 dynamic MPD 强制要求。");

    add("container.dash.live_missing_minimum_update_period", "直播 MPD 缺少 minimumUpdatePeriod",
        IssueCategory::Container, IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "直播 MPD 未声明该隔多久重载一次清单，客户端只能自行猜测（不同实现行为不一）。",
        "在 <MPD> 上补 minimumUpdatePeriod=\"PT2S\"，典型取值为一个分片时长。");

    add("container.dash.live_update_period_too_long", "清单重载间隔过长", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::MaxExceeded, 0.0, "s",
        "minimumUpdatePeriod 大于一个分片的时长，两次重载之间新产出的分片对客户端不可见。",
        "把 minimumUpdatePeriod 调到不大于 SegmentTemplate@duration；LL-DASH 通常两者等值。");

    add("container.dash.live_missing_time_shift_buffer_depth", "直播 MPD 未声明时移缓冲区", IssueCategory::Container,
        IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "",
        "未声明 timeShiftBufferDepth，按规范意味着服务端需无限期保留全部历史分片，且离线快照无从估计窗口长度。",
        "按业务需要的可回退时长显式声明 timeShiftBufferDepth（如 PT30S）。");

    add("container.dash.live_segment_count_unknown", "直播包分片数无法推算", IssueCategory::Container,
        IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "",
        "这份 dynamic MPD 既无可用的 Period@duration / mediaPresentationDuration，也没有 timeShiftBufferDepth，"
        "因此枚举不出具体有哪些分片（不是清单缺陷，是离线单张快照的边界）。",
        "补齐 timeShiftBufferDepth 后即可按窗口枚举；也可改用 SegmentTimeline 显式给出每个分片的起点。");

    add("container.hls.live_missing_media_sequence", "直播播放列表缺少序号基准", IssueCategory::Container,
        IssueSeverity::Warning, QcRuleOp::NonZero, 0.0, "",
        "滑窗直播每次重载都会淘汰头部旧分片，却没有 EXT-X-MEDIA-SEQUENCE 说明剩下的分片从第几号开始。",
        "补 #EXT-X-MEDIA-SEQUENCE:<当前首片的绝对序号>；若内容为录制下来的活动直播，"
        "加 #EXT-X-PLAYLIST-TYPE:EVENT 同样可以消除。");

    add("container.streaming.segment_evicted_live_window", "旧分片已随直播窗口滚动删除", IssueCategory::Container,
        IssueSeverity::Info, QcRuleOp::NonZero, 0.0, "个",
        "清单头部的若干分片已不在磁盘上，与滑窗直播的淘汰行为一致，不是缺陷。",
        "无需处理；若要完整体检该时段内容，请在它仍处于时移窗口内时导出整包，或直接分析录制归档件。");
}

} // namespace detail
} // namespace qc
} // namespace videoeye
