#include "core/analysis/orchestration/FormatDetector.h"
#include "core/analysis/detail/AnalysisTextUtil.h"
#include "core/analysis/detail/MpegAudioFrame.h"
#include "core/analysis/detail/SeqFileReader.h"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace videoeye {

namespace {

using model::ContainerFormat;

// ===========================================================================
// 扩展名表 —— 全项目唯一事实源
// ===========================================================================
//
// DetectByExtension() 直接查这张表，SupportedExtensions() / MediaExtensions() /
// ManifestExtensions() 也从它派生。新增格式只改这里，别在别处（尤其是 UI 的
// QFileDialog 过滤器）再抄一份 —— 曾经 UI 手写了只有 mp4/avi/mkv/flv/ts 的清单，
// 结果 mov / m2ts / wmv / ogg / mpg / vob / mxf 这些早就能解析的格式在对话框里
// 根本看不见，用户以为不支持。
//
// 顺带补齐了 matroska 家族的 mka / mk3d 与 mpegts 家族的 tts：QC 侧的扩展名
// 一致性表（QcRuleEngineCheckContainer 的 ExtensionAliasMap）早就把它们归到了
// matroska / mpegts，但解析层不认识 —— 同一个扩展名在两处得出不同结论。
struct ExtensionEntry {
    const char* ext; // 无点、小写
    ContainerFormat format;
};

const std::vector<ExtensionEntry>& ExtensionTable() {
    static const std::vector<ExtensionEntry> kTable = {
        // ISOBMFF 家族。f4v 同时能当 FLV 用，但实际内容是 fMP4，归 MP4 解析器。
        {"mp4", ContainerFormat::MP4},
        {"m4v", ContainerFormat::MP4},
        {"m4a", ContainerFormat::MP4},
        // 有声书 / DRM 标记的 AAC / iPhone 铃声都是 MP4 封装（ftyp + moov/trak），
        // 以前 m4b / m4p 被当成"没有容器层的纯音频"登记在 AudioExtensions，
        // 结果结构页只能看 FFmpeg 通用信息。它们和 m4a 走同一个解析器。
        {"m4b", ContainerFormat::MP4},
        {"m4p", ContainerFormat::MP4},
        {"m4r", ContainerFormat::MP4},
        // .mp4a 是 MPEG-4 Audio 的编解码器名当扩展名，实际文件是 ISOBMFF。
        {"mp4a", ContainerFormat::MP4},
        // 3GPP / 3GPP2 媒体文件同样是 ISOBMFF（major_brand 为 3gp*/3g2*），
        // 魔数本来就会落到 MP4，这里补扩展名兜底，让无 ftyp 的样本也能分发。
        {"3gp", ContainerFormat::MP4},
        {"3g2", ContainerFormat::MP4},
        {"f4v", ContainerFormat::MP4},
        {"mov", ContainerFormat::MOV},
        // Matroska 家族（mka 是纯音频 MKV，结构完全一致）
        {"mkv", ContainerFormat::MKV},
        {"mka", ContainerFormat::MKV},
        {"mk3d", ContainerFormat::MKV},
        {"webm", ContainerFormat::WebM},
        {"avi", ContainerFormat::AVI},
        {"flv", ContainerFormat::FLV},
        // MPEG-TS：192 字节包长的 m2ts/mts 与 188 的标准 TS 共用分析器
        {"ts", ContainerFormat::MPEG_TS},
        {"mts", ContainerFormat::MPEG_TS},
        {"m2ts", ContainerFormat::MPEG_TS},
        {"tts", ContainerFormat::MPEG_TS},
        {"asf", ContainerFormat::ASF},
        {"wmv", ContainerFormat::ASF},
        {"wma", ContainerFormat::ASF},
        {"ogg", ContainerFormat::OGG},
        {"oga", ContainerFormat::OGG},
        {"ogv", ContainerFormat::OGG},
        {"opus", ContainerFormat::OGG}, // .opus 就是 Ogg 封装的 Opus
        {"spx", ContainerFormat::OGG},  // Speex 语音同样是 Ogg 封装
        // 纯音频容器：这些格式已有专用结构解析器（AudioStructureAnalyzer），
        // 不再落在 AudioExtensions() 的 FFmpeg 通用路径里。
        {"wav", ContainerFormat::WAV},
        {"wave", ContainerFormat::WAV},
        {"flac", ContainerFormat::FLAC}, // 原生 fLaC；Ogg/MP4 封装另按各自容器解析
        {"mp3", ContainerFormat::MPEG_AUDIO},
        {"mp2", ContainerFormat::MPEG_AUDIO},
        {"mp1", ContainerFormat::MPEG_AUDIO},
        {"aif", ContainerFormat::AIFF},
        {"aiff", ContainerFormat::AIFF},
        {"aifc", ContainerFormat::AIFF},
        {"caf", ContainerFormat::CAF},
        // MPEG-PS：与 TS 同属 MPEG-2 System，但 pack header + PES 是另一套解析
        {"mpg", ContainerFormat::MPEG_PS},
        {"mpe", ContainerFormat::MPEG_PS},
        {"mpeg", ContainerFormat::MPEG_PS},
        {"m2p", ContainerFormat::MPEG_PS},
        {"vob", ContainerFormat::MPEG_PS},
        {"ps", ContainerFormat::MPEG_PS},
        {"m2v", ContainerFormat::MPEG_PS},
        {"mxf", ContainerFormat::MXF},
        // RealMedia：没有专用容器解析器，走 FFmpeg 通用分析；rmvb 与 rm 是同一种容器
        {"rm", ContainerFormat::FFmpeg_Generic},
        {"rmvb", ContainerFormat::FFmpeg_Generic},
        {"gif", ContainerFormat::FFmpeg_Generic},
        {"apng", ContainerFormat::FFmpeg_Generic},
        {"png", ContainerFormat::FFmpeg_Generic},
        {"jpg", ContainerFormat::FFmpeg_Generic},
        {"jpeg", ContainerFormat::FFmpeg_Generic},
        {"bmp", ContainerFormat::FFmpeg_Generic},
        {"webp", ContainerFormat::FFmpeg_Generic},
        {"tif", ContainerFormat::FFmpeg_Generic},
        {"tiff", ContainerFormat::FFmpeg_Generic},
        // 其余图片格式：均已在自带 FFmpeg 里实测"解复用器 + 解码器"齐备（AVIF 走
        // mov 家族，靠扩展名识别为静图）。.ico 有解复用器但没有 ico 解码器，
        // 登记进来只会得到黑屏，故不列。
        {"avif", ContainerFormat::FFmpeg_Generic},
        // HEIC / HEIF 同样落在 mov 家族（iformat 名字是 "mov,mp4,m4a,3gp,3g2,mj2"），
        // 实测 8 位 HEVC 单图能正常解出一帧（640x480 / yuvj420p）。不登记的话，
        // 打开对话框的过滤器（由本表派生）里根本看不到 iPhone 照片。
        {"heic", ContainerFormat::FFmpeg_Generic},
        {"heif", ContainerFormat::FFmpeg_Generic},
        {"jp2", ContainerFormat::FFmpeg_Generic},
        {"j2k", ContainerFormat::FFmpeg_Generic},
        {"j2c", ContainerFormat::FFmpeg_Generic},
        {"jxl", ContainerFormat::FFmpeg_Generic},
        {"tga", ContainerFormat::FFmpeg_Generic},
        {"qoi", ContainerFormat::FFmpeg_Generic},
        {"exr", ContainerFormat::FFmpeg_Generic},
        {"ppm", ContainerFormat::FFmpeg_Generic},
        {"pgm", ContainerFormat::FFmpeg_Generic},
        {"pbm", ContainerFormat::FFmpeg_Generic},
        {"pam", ContainerFormat::FFmpeg_Generic},
        {"pnm", ContainerFormat::FFmpeg_Generic},
        // 裸流：没有容器层，结构页走 FFmpeg 通用分析
        {"h264", ContainerFormat::RAW_ES},
        {"264", ContainerFormat::RAW_ES},
        {"avc", ContainerFormat::RAW_ES},
        {"h265", ContainerFormat::RAW_ES},
        {"265", ContainerFormat::RAW_ES},
        {"hevc", ContainerFormat::RAW_ES},
        {"hvc", ContainerFormat::RAW_ES},
        {"vvc", ContainerFormat::RAW_ES},
        {"266", ContainerFormat::RAW_ES},
        {"h266", ContainerFormat::RAW_ES},
        {"av1", ContainerFormat::RAW_ES},
        {"obu", ContainerFormat::RAW_ES},
        // 流媒体清单：纯文本，魔数嗅探之外还能靠这些扩展名兜底
        {"m3u8", ContainerFormat::HLS},
        {"m3u", ContainerFormat::HLS},
        {"mpd", ContainerFormat::DASH},
    };
    return kTable;
}

// ---- 魔数嗅探辅助 ----

unsigned char ByteAt(const std::string& data, size_t index) {
    return static_cast<unsigned char>(data[index]);
}

// 跳过 UTF-8 BOM 与行首空白，返回第一个"内容"字符的下标。
size_t SkipTextPreamble(const std::string& text) {
    size_t i = 0;
    if (text.size() >= 3 && ByteAt(text, 0) == 0xEF && ByteAt(text, 1) == 0xBB && ByteAt(text, 2) == 0xBF) {
        i = 3;
    }
    while (i < text.size()) {
        const char c = text[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            ++i;
        } else {
            break;
        }
    }
    return i;
}

// 文本清单嗅探的前置条件：读进来的这一段里不能有 NUL。
// 没有这道闸，"二进制文件里恰好出现 <MPD 四个字节"就会被判成 DASH。
bool LooksLikeText(const std::string& head) {
    return head.find('\0') == std::string::npos;
}

bool LooksLikeHlsManifest(const std::string& head) {
    const size_t start = SkipTextPreamble(head);
    // 规范要求首行就是 #EXTM3U（大小写敏感），允许前面有 BOM 与空行。
    return head.compare(start, 7, "#EXTM3U") == 0;
}

bool LooksLikeDashManifest(const std::string& head) {
    // MPD 是 XML，根元素前面可能有 <?xml ...?> / 注释 / DOCTYPE，因此不能要求
    // 首字符就是 '<'。只在前 1 KiB 里找根元素名；小写也收（个别工具输出小写，
    // 严格按 XML 是错的，但没必要为此拒识）。
    return head.find("<MPD") != std::string::npos || head.find("<mpd") != std::string::npos;
}

// 从 EBML 头部精确读出 DocType（元素 ID 0x4282）。
//
// 以前是在前 1 KiB 里裸搜子串 "webm" —— 一个 Matroska 文件只要标签或
// muxing_app 里出现 webm 四个字符（比如 "libwebm-0.2.1"），就会被判成 WebM。
// DocType 就在文件开头几十字节内，按元素读是免费的。
std::string ReadEbmlDocType(const std::string& head) {
    for (size_t i = 0; i + 3 < head.size(); ++i) {
        if (ByteAt(head, i) != 0x42 || ByteAt(head, i + 1) != 0x82) {
            continue;
        }
        // 紧跟一个 VINT 长度。DocType 的取值是 4~16 字节的短串，超过就别认了。
        const unsigned char length_byte = ByteAt(head, i + 2);
        int width = 0;
        for (int bit = 0; bit < 8; ++bit) {
            if ((length_byte & (0x80 >> bit)) != 0) {
                width = bit + 1;
                break;
            }
        }
        if (width < 1 || width > 4 || i + 2 + static_cast<size_t>(width) > head.size()) {
            continue;
        }
        uint64_t length = static_cast<uint64_t>(length_byte & (0xFF >> width));
        for (int k = 1; k < width; ++k) {
            length = (length << 8) | ByteAt(head, i + 2 + static_cast<size_t>(k));
        }
        const size_t value_at = i + 2 + static_cast<size_t>(width);
        if (length == 0 || length > 16 || value_at + static_cast<size_t>(length) > head.size()) {
            continue;
        }
        std::string value = head.substr(value_at, static_cast<size_t>(length));
        for (char& c : value) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (value == "webm" || value == "matroska") {
            return value;
        }
    }
    return std::string();
}

// 读大端 32 位（ISOBMFF box size）
uint32_t ReadU32Be(const std::string& data, size_t offset) {
    return (static_cast<uint32_t>(ByteAt(data, offset)) << 24) |
           (static_cast<uint32_t>(ByteAt(data, offset + 1)) << 16) |
           (static_cast<uint32_t>(ByteAt(data, offset + 2)) << 8) | static_cast<uint32_t>(ByteAt(data, offset + 3));
}

// ftyp 的 compatible_brands 里有没有指定 brand（4 字节）。
// compatible_brands 从偏移 16 开始、按 4 字节一项排到 box 末尾。
bool FtypDeclaresBrand(const std::string& head, const char* brand) {
    const uint32_t box_size = ReadU32Be(head, 0);
    // size 不合法（0=延伸到文件尾 / 1=64 位 largesize / 越界）时退回读入范围
    size_t limit = head.size();
    if (box_size >= 16 && static_cast<size_t>(box_size) <= head.size()) {
        limit = static_cast<size_t>(box_size);
    }
    for (size_t off = 16; off + 4 <= limit; off += 4) {
        if (head.compare(off, 4, brand) == 0) {
            return true;
        }
    }
    return false;
}

// ftyp 的 major_brand 与 compatible_brands 里有没有 QuickTime 标记。
// major_brand 在偏移 8，compatible_brands 从 16 开始、按 4 字节一项排到 box 末尾。
// 以前只看 major_brand，于是 major_brand=mp42 但 compatible 里带 "qt  " 的文件
// 会被判成 MP4；另外还留了一个 `brand == "mdat"` 的死分支（major_brand 不可能是
// mdat —— mdat 是普通 box 类型），一并清掉。
bool FtypDeclaresQuickTime(const std::string& head) {
    return FtypDeclaresBrand(head, "qt  ");
}

// AV1 低开销码流（low-overhead bitstream format）以 temporal delimiter OBU 起头：
// OBU header 的 forbidden=0 / type=2 / extension=0 / has_size=1 / reserved=0 → 0x12，
// 而这层 OBU 的载荷长度必为 0，所以下一个字节是 leb128 的 0x00。再往后应当还能看到
// 一个合法 OBU 头（sequence header=1 ... padding=8），据此排除"两个随机字节"。
//
// 以前只认 Annex-B，README 声称支持的 AV1 裸流实际只能靠扩展名兜底：文件改名或
// 从管道读进来就落到 Generic 页。
bool LooksLikeAv1ObuStream(const std::string& head) {
    if (head.size() < 4 || ByteAt(head, 0) != 0x12 || ByteAt(head, 1) != 0x00) {
        return false;
    }
    const unsigned char next = ByteAt(head, 2);
    if ((next & 0x80) != 0) { // forbidden_zero 必须为 0
        return false;
    }
    const int obu_type = (next >> 3) & 0x0F;
    return obu_type >= 1 && obu_type <= 8; // 1=sequence header ... 8=padding
}

// 「首盒没有 ftyp」时用来确认这确实是一份 ISOBMFF 文件。
//
// 只收可能出现在顶层的四字符盒类型，且四个字节都得是可打印 ASCII —— 裸 Annex-B
// 流恰好以 00 00 00 01 起头，offset 4 是 NAL 头（0x67 / 0x26 之类），过不了这道闸，
// 所以扩展尺寸盒的判据不会把真正的裸流抢走。
bool IsIsobmffTopLevelBox(const std::string& type) {
    if (type.size() != 4) {
        return false;
    }
    for (const char c : type) {
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    static const char* const kTypes[] = {"ftyp", "styp", "moof", "mdat", "moov", "free",
                                         "skip", "wide", "sidx", "pnot", "uuid", "mfra"};
    for (const char* candidate : kTypes) {
        if (type == candidate) {
            return true;
        }
    }
    return false;
}

// 无 ftyp 的 ISOBMFF 到底算 MP4 还是 QuickTime：按扩展名定，无扩展名归 MP4。
// .qt 不在扩展名表里（老式 QuickTime 专有后缀），所以魔数必须自己认出来。
ContainerFormat IsobmffFormatForPath(const std::string& path) {
    const std::string ext = FileExtension(path);
    return (ext == "mov" || ext == "qt") ? ContainerFormat::MOV : ContainerFormat::MP4;
}

// 属于别的容器/编码家族的强签名。
//
// TS 是全函数唯一的弱魔数（只靠 0x47 周期重复），而 FATE 语料里专门有一批
// 「把真实 TS 数据嵌进另一个文件」的样本：wav-not-mpegts（RIFF/WAVE 头）、
// tc217.gif（GIF89a 头）、mpegts-png-prefix（PNG 头）。它们的 0x47 链甚至带
// 完整 PAT/PMT，PID 序列与真 TS 一模一样 —— 提高同步点门槛或校验 PAT 都压不住，
// 反而会误伤真 TS。FFmpeg 与用户都按文件头的强签名归类，所以这里明确挡住：
// 返回 Unknown 交给扩展名兜底 / FFmpeg 通用回退，绝不谎报 MPEG-TS。
// AVI / AMV 已在前面判过，走到这里的 RIFF 只可能是 WAVE 等无专用解析器的变体。
bool HasForeignStrongSignature(const std::string& head) {
    if (head.size() < 8) {
        return false;
    }
    if (head.compare(0, 4, "RIFF") == 0 || head.compare(0, 4, "GIF8") == 0 || head.compare(0, 4, "%PDF") == 0 ||
        head.compare(0, 3, "ID3") == 0) {
        return true;
    }
    if (head.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0) {
        return true;
    }
    return ByteAt(head, 0) == 0xFF && ByteAt(head, 1) == 0xD8 && ByteAt(head, 2) == 0xFF; // JPEG
}

} // namespace

model::ContainerFormat FormatDetector::DetectByMagic(const std::string& file_path) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        return model::ContainerFormat::Unknown;
    }

    std::string header = file.Read(1024);
    // 盒大小是否合法得跟真实文件长度比，光看头部 1 KiB 会把"声明 4 GB 的 20 字节文件"
    // 也当成合法容器。Size() 是打开时缓存的，不产生额外 I/O。
    const int64_t file_size = file.Size();
    file.Close();

    if (header.size() < 4) {
        return model::ContainerFormat::Unknown;
    }

    // ---------------------------------------------------------------------
    // 判定顺序：强魔数在前，弱魔数在后。
    //
    // TS 只靠单字节 0x47 的周期重复来认，本质是弱魔数；它对 {188,192,204} 三种包长
    // 各试前 ps 个 offset（共约 584 个候选），判据是连续 3 个同步点（短文件才允许
    // 2 点），随机数据的误判概率 ~584 × (1/256)³ ≈ 0.003%。以前它排在
    // OGG / ASF / PS / MXF 前面且只看 2 点，一个 Ogg 或 WMV 文件有近 1% 的概率被 TS 抢走。
    // 所以：带多字节签名的格式一律先判，TS 留到最后。
    // ---------------------------------------------------------------------

    // RealMedia: 文件头以 ".RMF" 起头（后面跟 chunk 长度与版本）。
    // 先于 MP4/TS 判定：RM 文件的扩展名可能被改掉，甚至根本没有扩展名。
    if (header.compare(0, 4, ".RMF") == 0) {
        return model::ContainerFormat::FFmpeg_Generic;
    }

    // MP4/MOV: offset 4-7 = "ftyp"
    if (header.size() >= 8 && header.compare(4, 4, "ftyp") == 0) {
        // AVIF / AVIF 序列是 ftyp 家族里的"图片"，不是可解析的 MP4 视频：
        // 它们没有 moov/trak，丢进 MP4 Box 解析器会被判"结构无效/解析失败"。
        // 直接归到 FFmpeg 通用路径（播放走 mov 解复用器，QC 按静图规则处理）。
        const std::string major_brand = header.substr(8, 4);
        if (major_brand == "avif" || major_brand == "avis" || FtypDeclaresBrand(header, "avif")) {
            return model::ContainerFormat::FFmpeg_Generic;
        }
        // HEIC / HEIF 同理：没有 moov/trak，交给 MP4 Box 解析器只会报结构无效。
        // 只认 heic/heix（纯静图品牌）；mif1/msf1 是通用 HEIF 品牌，也可能出现在
        // 带轨道的图像序列里，不在这里一刀切成图片 —— 这类文件靠扩展名兜底。
        if (major_brand == "heic" || major_brand == "heix" || FtypDeclaresBrand(header, "heic")) {
            return model::ContainerFormat::FFmpeg_Generic;
        }
        // 区分 MP4 vs MOV: major_brand 或 compatible_brands 里带 "qt  "
        if (major_brand == "qt  " || FtypDeclaresQuickTime(header)) {
            return model::ContainerFormat::MOV;
        }
        return model::ContainerFormat::MP4;
    }

    // fMP4 媒体分片 (DASH/Smooth Streaming): 首盒为 styp，或直接以 moof 开头。
    // 属于 ISOBMFF 家族，交给 MP4 Box 解析器可直接展示 styp/moof/mdat 盒树；
    // 若按扩展名兜底 (如 .ts) 会误分发到 TS 分析器。
    if (header.size() >= 8) {
        const std::string first_box = header.substr(4, 4);
        if (first_box == "styp" || first_box == "moof") {
            return model::ContainerFormat::MP4;
        }
    }

    // 首盒没有 ftyp 的两种合法 ISOBMFF 形态，必须排在"裸流"之前：
    //
    //  a) 64 位扩展尺寸（size 字段 == 1，offset 8 起 8 字节才是真实大小）。
    //     extended_atom_size_probe 的首盒是 `00 00 00 01 mdat ...`，旧代码认不出盒
    //     结构，反而把它当成 Annex-B 四字节起始码，从 mdat 载荷里读到 00 00 01 B3
    //     就报 Raw ES —— 一份 MP4 被分发给裸流分析器。
    //  b) 老式 QuickTime 直接以 mdat / moov / wide 起头，压根没有 ftyp 盒。
    //     cass_schi.qt 因此落回扩展名兜底，而 .qt 不在扩展名表里 → Unknown。
    //
    // 两处都要求「盒类型是已知顶层四字符 + 声明大小与真实文件长度自洽」，
    // 否则随机字节里的 00 00 00 01 会被当成容器。
    if (header.size() >= 16) {
        const uint32_t size32 = ReadU32Be(header, 0);
        const std::string type = header.substr(4, 4);
        if (size32 == 1 && IsIsobmffTopLevelBox(type)) {
            const uint32_t large_hi = ReadU32Be(header, 8);
            const uint32_t large_lo = ReadU32Be(header, 12);
            if (large_hi == 0 && large_lo >= 16 && static_cast<int64_t>(large_lo) <= file_size) {
                return IsobmffFormatForPath(file_path);
            }
        }
        // size == 0（延伸到文件尾）不在这里判：没有长度可自证，交给扩展名兜底。
        if (size32 >= 8 && static_cast<int64_t>(size32) <= file_size &&
            (type == "mdat" || type == "moov" || type == "wide" || type == "free" || type == "skip" ||
             type == "pnot")) {
            return IsobmffFormatForPath(file_path);
        }
    }

    // EBML (MKV/WebM): \x1A\x45\xDF\xA3
    if (ByteAt(header, 0) == 0x1A && ByteAt(header, 1) == 0x45 && ByteAt(header, 2) == 0xDF &&
        ByteAt(header, 3) == 0xA3) {
        const std::string doc_type = ReadEbmlDocType(header);
        if (doc_type == "webm") {
            return model::ContainerFormat::WebM;
        }
        if (doc_type == "matroska") {
            return model::ContainerFormat::MKV;
        }
        // DocType 没读出来（截断/非常规头部）：保留旧的子串兜底，再退回 MKV。
        if (header.find("webm") != std::string::npos) {
            return model::ContainerFormat::WebM;
        }
        return model::ContainerFormat::MKV;
    }

    // AVI: "RIFF" + 4 bytes size + "AVI "。AMV 是同一套 RIFF/AVI 派生的变体，
    // 只把 form type 换成 "AMV "；以前漏了它，.amv 样本魔数 Unknown、扩展名表里
    // 也没有 .amv，于是明明是 AVI 家族却报不支持。
    if (header.size() >= 12 && header.compare(0, 4, "RIFF") == 0) {
        const std::string form = header.substr(8, 4);
        if (form == "AVI " || form == "AMV ") {
            return model::ContainerFormat::AVI;
        }
        // RIFF/WAVE（普通 WAV）。以前只判 AVI，WAV 落到 TS 之前的"他族强签名"
        // 检查里被挡成 Unknown，于是永远只能靠扩展名兜底、再走 FFmpeg 通用页。
        if (form == "WAVE") {
            return model::ContainerFormat::WAV;
        }
    }

    // RF64 / BW64：WAV 突破 4 GB 的两个变体，form type 仍是 "WAVE"。
    if (header.size() >= 12 && (header.compare(0, 4, "RF64") == 0 || header.compare(0, 4, "BW64") == 0) &&
        header.compare(8, 4, "WAVE") == 0) {
        return model::ContainerFormat::WAV;
    }

    // FLAC 原生流：文件头就是 "fLaC"（Ogg FLAC 以 OggS 起头，走 OGG 分支）。
    if (header.compare(0, 4, "fLaC") == 0) {
        return model::ContainerFormat::FLAC;
    }

    // AIFF / AIFC：IFF 的 "FORM" + size + form type。
    if (header.size() >= 12 && header.compare(0, 4, "FORM") == 0) {
        const std::string form = header.substr(8, 4);
        if (form == "AIFF" || form == "AIFC") {
            return model::ContainerFormat::AIFF;
        }
    }

    // CAF：Apple Core Audio Format 的 "caff" 魔数。
    if (header.compare(0, 4, "caff") == 0) {
        return model::ContainerFormat::CAF;
    }

    // MPEG 音频裸流（MP1/MP2/MP3）：ID3v2 标签之后的第一个帧头，或文件头就是帧头。
    // 只认 11 bit 同步 + 合法版本/层/码率/采样率组合，ADTS（layer 位为 0）会被排除。
    // 这条必须排在 HasForeignStrongSignature 之前：它把 ID3 当成"他族强签名"，
    // 否则带 ID3 标签的 MP3 会被挡到扩展名兜底，无扩展名的样本直接 Unknown。
    if (ProbeMpegAudioStream(header)) {
        return model::ContainerFormat::MPEG_AUDIO;
    }

    // FLV: "FLV"
    if (header.compare(0, 3, "FLV") == 0) {
        return model::ContainerFormat::FLV;
    }

    // ASF: Header Object GUID = 30 26 B2 75 8E 66 CF 11
    if (header.size() >= 8 && ByteAt(header, 0) == 0x30 && ByteAt(header, 1) == 0x26 && ByteAt(header, 2) == 0xB2 &&
        ByteAt(header, 3) == 0x75 && ByteAt(header, 4) == 0x8E && ByteAt(header, 5) == 0x66 &&
        ByteAt(header, 6) == 0xCF && ByteAt(header, 7) == 0x11) {
        return model::ContainerFormat::ASF;
    }

    // OGG: "OggS"
    if (header.compare(0, 4, "OggS") == 0) {
        return model::ContainerFormat::OGG;
    }

    // MPEG-PS: 以 pack header 起始码 00 00 01 BA 开头（.mpg/.vob/.m2p）。
    // 必须在"裸流"判断之前：PS 里同样全是 00 00 01 起始码。
    if (ByteAt(header, 0) == 0x00 && ByteAt(header, 1) == 0x00 && ByteAt(header, 2) == 0x01 &&
        ByteAt(header, 3) == 0xBA) {
        return model::ContainerFormat::MPEG_PS;
    }

    // MXF: SMPTE 通用键前缀 06 0E 2B 34（UL 的前 4 字节）。
    if (ByteAt(header, 0) == 0x06 && ByteAt(header, 1) == 0x0E && ByteAt(header, 2) == 0x2B &&
        ByteAt(header, 3) == 0x34) {
        return model::ContainerFormat::MXF;
    }

    // 流媒体清单：纯文本，没有魔数可认，只能嗅探内容。
    // 以前只靠扩展名，于是无扩展名的 playlist、CDN 常见的 index / playlist / 带
    // token 的路径全部落到 Generic 页 —— HLS 21 条 + DASH 24 条规则一条都不触发。
    if (LooksLikeText(header)) {
        if (LooksLikeHlsManifest(header)) {
            return model::ContainerFormat::HLS;
        }
        if (LooksLikeDashManifest(header)) {
            return model::ContainerFormat::DASH;
        }
    }

    // 裸流（Annex-B）：00 00 00 01 / 00 00 01 起始码 + 合理的 H.264/HEVC NAL 头。
    // 只认"头 4 字节 + 后面还能再看到一个起始码"的组合，避免被随机 0 字节骗到。
    if (header.size() >= 8) {
        size_t nal = std::string::npos;
        if (header.compare(0, 4, std::string("\x00\x00\x00\x01", 4)) == 0) {
            nal = 4;
        } else if (header.compare(0, 3, std::string("\x00\x00\x01", 3)) == 0) {
            nal = 3;
        }
        if (nal < header.size()) {
            const unsigned char b = ByteAt(header, nal);
            const bool forbidden_zero = (b & 0x80) == 0;
            const bool h264_type = ((b & 0x1F) >= 1 && (b & 0x1F) <= 23);
            const bool hevc_type = (((b >> 1) & 0x3F) <= 40);
            // NAL 头之后还应能找到下一个起始码，否则更像一段随机零字节
            const size_t next = header.find(std::string("\x00\x00\x01", 3), nal + 1);
            if (forbidden_zero && (h264_type || hevc_type) && next != std::string::npos) {
                return model::ContainerFormat::RAW_ES;
            }
        }
    }

    // AV1 裸流（OBU 流），不受 Annex-B 起始码约束。
    if (LooksLikeAv1ObuStream(header)) {
        return model::ContainerFormat::RAW_ES;
    }

    // MPEG-TS: sync byte 0x47 repeats at a fixed stride.
    //
    // 三种包长都要认，不能只试 188：
    //   188 = 标准 TS
    //   192 = M2TS / AVCHD，前面多 4 字节 TP_extra_header（同步字节落在偏移 4）
    //   204 = RS(204,188) 纠错包（同步字节仍在 0）
    // 以前只试 188，于是 .m2ts 的魔数判定必然失败、只能靠扩展名兜底；而扩展名兜底
    // 又会把它分给按 188 步长解析的 TS 分析器，最后报"未找到同步字节"。
    //
    // 这是全函数里唯一的弱魔数（判据只是单字节重复），必须排在所有多字节签名之后。
    // 连「没有专用解析器、只能回 Unknown」的强签名也要排在它前面：见
    // HasForeignStrongSignature 的说明，否则嵌了 TS 数据的 WAV/GIF/PNG 会被抢走。
    if (HasForeignStrongSignature(header)) {
        return model::ContainerFormat::Unknown;
    }
    {
        static const int kPacketSizes[] = {188, 192, 204};
        for (const int ps : kPacketSizes) {
            const int max_offset = std::min<int>(ps, static_cast<int>(header.size()));
            for (int offset = 0; offset < max_offset; ++offset) {
                int matches = 0;
                bool ran_out_of_header = false;
                for (int k = 0; k < 3; ++k) {
                    const int at = offset + k * ps;
                    if (at >= static_cast<int>(header.size())) {
                        ran_out_of_header = true;
                        break;
                    }
                    if (ByteAt(header, static_cast<size_t>(at)) != 0x47)
                        break;
                    ++matches;
                }
                // 三个同步点是正常文件的判据。只有"文件短到装不下第三个包"时
                // 才用两个点收尾 —— 否则 (1/256)^2 的巧合率乘以约 584 个候选位置
                // 会让近 1% 的普通文件被误判成 TS。
                if (matches >= 3 || (matches == 2 && ran_out_of_header)) {
                    return model::ContainerFormat::MPEG_TS;
                }
            }
        }
    }

    return model::ContainerFormat::Unknown;
}

model::ContainerFormat FormatDetector::DetectByExtension(const std::string& file_path) {
    const std::string ext = FileExtension(file_path);
    if (ext.empty()) {
        return model::ContainerFormat::Unknown;
    }
    for (const ExtensionEntry& entry : ExtensionTable()) {
        if (ext == entry.ext) {
            return entry.format;
        }
    }
    return model::ContainerFormat::Unknown;
}

model::ContainerFormat FormatDetector::Detect(const std::string& file_path) {
    // 优先用魔数检测
    auto fmt = DetectByMagic(file_path);
    if (fmt != model::ContainerFormat::Unknown) {
        return fmt;
    }
    // 回退到扩展名
    return DetectByExtension(file_path);
}

std::string FormatDetector::FormatName(model::ContainerFormat fmt) {
    switch (fmt) {
    case model::ContainerFormat::MP4:
        return "MP4";
    case model::ContainerFormat::MOV:
        return "MOV";
    case model::ContainerFormat::MKV:
        return "MKV";
    case model::ContainerFormat::WebM:
        return "WebM";
    case model::ContainerFormat::AVI:
        return "AVI";
    case model::ContainerFormat::FLV:
        return "FLV";
    case model::ContainerFormat::MPEG_TS:
        return "MPEG-TS";
    case model::ContainerFormat::ASF:
        return "ASF";
    case model::ContainerFormat::OGG:
        return "OGG";
    case model::ContainerFormat::WAV:
        return "WAV";
    case model::ContainerFormat::FLAC:
        return "FLAC";
    case model::ContainerFormat::MPEG_AUDIO:
        return "MPEG Audio";
    case model::ContainerFormat::AIFF:
        return "AIFF";
    case model::ContainerFormat::CAF:
        return "CAF";
    case model::ContainerFormat::MPEG_PS:
        return "MPEG-PS";
    case model::ContainerFormat::MXF:
        return "MXF";
    case model::ContainerFormat::RAW_ES:
        return "Raw ES";
    case model::ContainerFormat::HLS:
        return "HLS";
    case model::ContainerFormat::DASH:
        return "DASH";
    case model::ContainerFormat::FFmpeg_Generic:
        return "Generic";
    default:
        return "Unknown";
    }
}

std::string FormatDetector::FormatTitle(model::ContainerFormat fmt) {
    switch (fmt) {
    case model::ContainerFormat::MP4:
        return "MP4 Box 结构";
    case model::ContainerFormat::MOV:
        return "MOV (QuickTime) 结构";
    case model::ContainerFormat::MKV:
        return "MKV (EBML) 结构";
    case model::ContainerFormat::WebM:
        return "WebM (EBML) 结构";
    case model::ContainerFormat::AVI:
        return "AVI (RIFF) 结构";
    case model::ContainerFormat::FLV:
        return "FLV 结构";
    case model::ContainerFormat::MPEG_TS:
        return "MPEG-TS 结构";
    case model::ContainerFormat::ASF:
        return "ASF/WMV 结构";
    case model::ContainerFormat::OGG:
        return "OGG 结构";
    case model::ContainerFormat::WAV:
        return "WAV (RIFF/WAVE) 结构";
    case model::ContainerFormat::FLAC:
        return "FLAC 元数据块结构";
    case model::ContainerFormat::MPEG_AUDIO:
        return "MPEG 音频帧结构";
    case model::ContainerFormat::AIFF:
        return "AIFF (IFF) 结构";
    case model::ContainerFormat::CAF:
        return "CAF (Core Audio) 结构";
    case model::ContainerFormat::MPEG_PS:
        return "MPEG-PS (Pack/PES) 结构";
    case model::ContainerFormat::MXF:
        return "MXF (KLV) 结构";
    case model::ContainerFormat::RAW_ES:
        return "裸流 (Annex-B) 结构";
    case model::ContainerFormat::HLS:
        return "HLS 清单结构";
    case model::ContainerFormat::DASH:
        return "DASH MPD 结构";
    case model::ContainerFormat::FFmpeg_Generic:
        return "FFmpeg 通用结构";
    default:
        return "文件结构";
    }
}

const std::vector<std::string>& FormatDetector::SupportedExtensions() {
    static const std::vector<std::string> kAll = [] {
        std::vector<std::string> out;
        for (const ExtensionEntry& entry : ExtensionTable()) {
            const std::string ext(entry.ext);
            if (std::find(out.begin(), out.end(), ext) == out.end()) {
                out.push_back(ext);
            }
        }
        return out;
    }();
    return kAll;
}

const std::vector<std::string>& FormatDetector::MediaExtensions() {
    static const std::vector<std::string> kMedia = [] {
        std::vector<std::string> out;
        for (const ExtensionEntry& entry : ExtensionTable()) {
            // 清单文本不是媒体容器：混进"媒体文件"过滤器会让用户以为 .m3u8 是素材
            if (entry.format == model::ContainerFormat::HLS || entry.format == model::ContainerFormat::DASH) {
                continue;
            }
            const std::string ext(entry.ext);
            if (std::find(out.begin(), out.end(), ext) == out.end()) {
                out.push_back(ext);
            }
        }
        return out;
    }();
    return kMedia;
}

const std::vector<std::string>& FormatDetector::ManifestExtensions() {
    static const std::vector<std::string> kManifest = [] {
        std::vector<std::string> out;
        for (const ExtensionEntry& entry : ExtensionTable()) {
            if (entry.format != model::ContainerFormat::HLS && entry.format != model::ContainerFormat::DASH) {
                continue;
            }
            const std::string ext(entry.ext);
            if (std::find(out.begin(), out.end(), ext) == out.end()) {
                out.push_back(ext);
            }
        }
        return out;
    }();
    return kManifest;
}

const std::vector<std::string>& FormatDetector::AudioExtensions() {
    // 与 m4a / wma / ogg / opus / mka 这一类"有容器解析器"的音频格式互补:
    // 那些已经在 ExtensionTable() 里，这里只列走 FFmpeg 通用路径的纯音频格式。
    // 视频类通用格式（如 rm/rmvb）不在这里，而是以 FFmpeg_Generic 登记进
    // ExtensionTable()，这样扩展名识别与「打开媒体文件」过滤器都不会漏。
    // 顺序大致按使用频度排，方便对话框里靠前显示。
    static const std::vector<std::string> kAudio = {
        "aac",          // 裸 ADTS AAC
        "ac3", "eac3",  // Dolby Digital / Digital Plus 裸流
        "dts", "dtshd", // DTS 裸流
        "wv",           // WavPack
        "ape",          // Monkey's Audio
        "tta", "tak",   // TTA / TAK 无损
        "amr", "awb",   // AMR-NB / AMR-WB
        "au",  "snd",   // Sun/NeXT AU
        "w64",          // Sony Wave64
        "dsf", "dff",   // DSD (DSD Stream File / DSDIFF)
    };
    return kAudio;
}

const std::vector<std::string>& FormatDetector::SubtitleExtensions() {
    // 只列 SubtitleAnalyzer 有专门整文件解析器的格式（SRT / WebVTT / ASS-SSA）。
    // .sub 不收：它既可能是 MicroDVD 文本，也可能是 VobSub 的二进制图形字幕
    // （通常还配一个 .idx），按文本字幕打开会得到乱码而不是内容。
    static const std::vector<std::string> kSubtitle = {
        "srt",
        "vtt",
        "ass",
        "ssa",
    };
    return kSubtitle;
}

} // namespace videoeye
