#include "core/analysis/container/AudioStructureAnalyzer.h"

#include "core/analysis/detail/AnalysisTextUtil.h"
#include "core/analysis/detail/MpegAudioFrame.h"
#include "core/analysis/detail/SeqFileReader.h"
#include "infrastructure/concurrency/Cancellation.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace videoeye {
namespace {

// ===========================================================================
// 小工具：定长读取 / 文本清洗 / 时长格式化
// ===========================================================================

uint16_t U16LE(const std::string& d, size_t o) {
    if (o + 2 > d.size())
        return 0;
    return static_cast<uint16_t>(static_cast<uint8_t>(d[o]) | (static_cast<uint8_t>(d[o + 1]) << 8));
}
uint32_t U32LE(const std::string& d, size_t o) {
    if (o + 4 > d.size())
        return 0;
    return static_cast<uint32_t>(static_cast<uint8_t>(d[o])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 3])) << 24);
}
uint64_t U64LE(const std::string& d, size_t o) {
    if (o + 8 > d.size())
        return 0;
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
        v = (v << 8) | static_cast<uint8_t>(d[o + static_cast<size_t>(i)]);
    return v;
}
uint16_t U16BE(const std::string& d, size_t o) {
    if (o + 2 > d.size())
        return 0;
    return static_cast<uint16_t>((static_cast<uint8_t>(d[o]) << 8) | static_cast<uint8_t>(d[o + 1]));
}
uint32_t U32BE(const std::string& d, size_t o) {
    if (o + 4 > d.size())
        return 0;
    return (static_cast<uint32_t>(static_cast<uint8_t>(d[o])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d[o + 2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(d[o + 3]));
}
uint64_t U64BE(const std::string& d, size_t o) {
    if (o + 8 > d.size())
        return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v = (v << 8) | static_cast<uint8_t>(d[o + static_cast<size_t>(i)]);
    return v;
}
double F64BE(const std::string& d, size_t o) {
    const uint64_t bits = U64BE(d, o);
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

// ID3v2 的 syncsafe 32 位在 detail/MpegAudioFrame.h（SyncSafe32）。
//
// 80 位 IEEE 754 扩展精度（AIFF 采样率）。只取数值，不做异常值处理：
// 采样率是有限正常数，调用方只用来算时长与展示。
double Ieee80(const std::string& d, size_t o) {
    if (o + 10 > d.size())
        return 0.0;
    const uint16_t se = U16BE(d, o);
    const uint64_t mant = U64BE(d, o + 2);
    if ((se & 0x7FFF) == 0 && mant == 0)
        return 0.0;
    const int exp = static_cast<int>(se & 0x7FFF) - 16383 - 63;
    const double v = std::ldexp(static_cast<double>(mant), exp);
    return (se & 0x8000) != 0 ? -v : v;
}

std::string ReadAt(SeqFileReader& file, int64_t offset, int64_t length) {
    if (length <= 0)
        return std::string();
    file.Seek(offset);
    return file.Read(length);
}

// 去掉 C 风格的结尾 NUL 与首尾空白：WAV/AIFF 的文本块是定长空格补齐的。
std::string TextField(const std::string& raw) {
    const size_t nul = raw.find('\0');
    return TrimCopy(nul == std::string::npos ? raw : raw.substr(0, nul));
}

void PutMeta(std::map<std::string, std::string>& out, const std::string& key, const std::string& value) {
    if (key.empty() || value.empty())
        return;
    if (out.find(key) == out.end())
        out[key] = value;
}

std::string DurationText(double seconds) {
    if (!(seconds > 0.0) || seconds > 1e9)
        return std::string("-");
    const uint64_t total_ms = static_cast<uint64_t>(seconds * 1000.0 + 0.5);
    const uint64_t h = total_ms / 3600000;
    const uint64_t m = (total_ms / 60000) % 60;
    const uint64_t s = (total_ms / 1000) % 60;
    const uint64_t ms = total_ms % 1000;
    char buf[48];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%llu:%02llu:%02llu.%03llu", static_cast<unsigned long long>(h),
                      static_cast<unsigned long long>(m), static_cast<unsigned long long>(s),
                      static_cast<unsigned long long>(ms));
    } else {
        std::snprintf(buf, sizeof(buf), "%02llu:%02llu.%03llu", static_cast<unsigned long long>(m),
                      static_cast<unsigned long long>(s), static_cast<unsigned long long>(ms));
    }
    return std::string(buf);
}

bool Cancelled(const std::atomic<bool>* cancel, model::ContainerStructureResult& result) {
    if (infrastructure::Checkpoint(cancel)) {
        result.error_message = "已取消";
        return true;
    }
    return false;
}

// ===========================================================================
// MPEG 音频帧头（MP1/MP2/MP3）
//
// 帧头结构与帧长公式统一在 core/analysis/detail/MpegAudioFrame.h：
// FormatDetector 的魔数探测与这里的帧定界必须共用同一套判据，
// 否则会出现"探测器认、解析器不认"的两套口径。
// ===========================================================================

std::string MpegAudioCodecName(int version, int layer) {
    const std::string ver = version == 1 ? "MPEG-1" : (version == 2 ? "MPEG-2" : "MPEG-2.5");
    const std::string lay = layer == 1 ? "Layer I" : (layer == 2 ? "Layer II" : "Layer III");
    if (version == 1 && layer == 3)
        return "MPEG-1 Layer III (MP3)";
    return ver + " " + lay;
}

bool AllPrintable(const std::string& s) {
    for (const char c : s) {
        if (c < 0x20 || c > 0x7E)
            return false;
    }
    return true;
}

// Xing / Info / VBRI：只在第一帧里。返回 true 表示存在 VBR 头。
bool ParseMpegVbrHeader(const std::string& frame, const MpegAudioFrame& h, int& frame_count, int64_t& stream_bytes,
                        std::string& tag, std::string& encoder) {
    if (h.layer != 3)
        return false;
    const size_t off =
        4 + (h.crc_present ? 2u : 0u) + static_cast<size_t>(MpegSideInfoBytes(h.mpeg_version, h.channels));
    if (off + 8 <= frame.size()) {
        const bool xing = std::memcmp(frame.data() + off, "Xing", 4) == 0;
        const bool info = std::memcmp(frame.data() + off, "Info", 4) == 0;
        if (xing || info) {
            tag = xing ? "Xing" : "Info";
            const uint32_t flags = U32BE(frame, off + 4);
            size_t pos = off + 8;
            if ((flags & 0x01) != 0 && pos + 4 <= frame.size()) {
                frame_count = static_cast<int>(U32BE(frame, pos));
                pos += 4;
            }
            if ((flags & 0x02) != 0 && pos + 4 <= frame.size()) {
                stream_bytes = static_cast<int64_t>(U32BE(frame, pos));
                pos += 4;
            }
            if ((flags & 0x04) != 0)
                pos += 100; // TOC
            if ((flags & 0x08) != 0 && pos + 4 <= frame.size())
                pos += 4; // quality
            if (pos + 9 <= frame.size()) {
                const std::string enc = frame.substr(pos, 9);
                if (AllPrintable(enc))
                    encoder = TrimCopy(enc);
            }
            return true;
        }
    }
    const size_t vbri = 36;
    if (vbri + 18 <= frame.size() && std::memcmp(frame.data() + vbri, "VBRI", 4) == 0) {
        tag = "VBRI";
        stream_bytes = static_cast<int64_t>(U32BE(frame, vbri + 10));
        frame_count = static_cast<int>(U32BE(frame, vbri + 14));
        return true;
    }
    return false;
}

// ID3v2 文本帧 → UTF-8。只做交付审核需要的常见编码；
// 真正的标签编辑器语义（多值、压缩帧、加密帧）不在结构页范围内。
std::string DecodeId3Text(const std::string& d) {
    if (d.empty())
        return std::string();
    const unsigned char enc = static_cast<unsigned char>(d[0]);
    const char* p = d.data() + 1;
    const size_t n = d.size() - 1;
    if (enc == 0 || enc == 3) {
        std::string out;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            if (p[i] != '\0')
                out.push_back(p[i]);
        }
        return TrimCopy(out);
    }
    if (n >= 2) {
        bool be = (enc == 2);
        size_t off = 0;
        if (static_cast<unsigned char>(p[0]) == 0xFF && static_cast<unsigned char>(p[1]) == 0xFE) {
            be = false;
            off = 2;
        } else if (static_cast<unsigned char>(p[0]) == 0xFE && static_cast<unsigned char>(p[1]) == 0xFF) {
            be = true;
            off = 2;
        }
        std::string out;
        for (size_t i = off; i + 1 < n; i += 2) {
            const auto hi = static_cast<uint16_t>(static_cast<unsigned char>(p[i]));
            const auto lo = static_cast<uint16_t>(static_cast<unsigned char>(p[i + 1]));
            const uint16_t u = be ? static_cast<uint16_t>((hi << 8) | lo) : static_cast<uint16_t>((lo << 8) | hi);
            if (u == 0)
                continue;
            if (u < 0x80) {
                out.push_back(static_cast<char>(u));
            } else if (u < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (u >> 6)));
                out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (u >> 12)));
                out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
            }
        }
        return TrimCopy(out);
    }
    return std::string();
}

const char* Id3FrameKey(const std::string& id) {
    if (id == "TIT2")
        return "TITLE";
    if (id == "TPE1")
        return "ARTIST";
    if (id == "TPE2")
        return "ALBUM_ARTIST";
    if (id == "TALB")
        return "ALBUM";
    if (id == "TDRC" || id == "TYER")
        return "YEAR";
    if (id == "TRCK")
        return "TRACK";
    if (id == "TCON")
        return "GENRE";
    if (id == "TENC")
        return "ENCODER";
    if (id == "TSSE")
        return "ENCODER_SETTINGS";
    if (id == "TPUB")
        return "PUBLISHER";
    if (id == "TCOM")
        return "COMPOSER";
    if (id == "COMM")
        return "COMMENT";
    return nullptr;
}

void ParseId3v2Frames(const std::string& body, int version, std::map<std::string, std::string>& out) {
    if (version != 3 && version != 4)
        return; // v2.2 的 3 字符帧标识不在这里展开
    size_t pos = 0;
    if (body.size() >= 4) {
        // v2.3：扩展头长度是普通 BE32（含自身 4 字节）；v2.4：syncsafe（不含自身）。
        const uint32_t ext = (version == 4) ? SyncSafe32(body, 0) : U32BE(body, 0);
        if (ext >= 6 && 4 + static_cast<size_t>(ext) <= body.size())
            pos = (version == 4) ? ext : 4 + static_cast<size_t>(ext);
    }
    int parsed = 0;
    while (pos + 10 <= body.size() && parsed < 64) {
        const std::string id = body.substr(pos, 4);
        if (id[0] == '\0')
            break;
        for (const char c : id) {
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                return;
        }
        const uint32_t size = (version == 4) ? SyncSafe32(body, pos + 4) : U32BE(body, pos + 4);
        const size_t payload = pos + 10;
        if (size == 0 || payload + size > body.size())
            break;
        const char* key = Id3FrameKey(id);
        if (key != nullptr) {
            const std::string data = body.substr(payload, size);
            PutMeta(out, key, DecodeId3Text(data));
        }
        pos = payload + size;
        ++parsed;
    }
}

void ParseId3v1(const std::string& tag, std::map<std::string, std::string>& out) {
    if (tag.size() < 128 || tag.compare(0, 3, "TAG") != 0)
        return;
    PutMeta(out, "TITLE", TextField(tag.substr(3, 30)));
    PutMeta(out, "ARTIST", TextField(tag.substr(33, 30)));
    PutMeta(out, "ALBUM", TextField(tag.substr(63, 30)));
    PutMeta(out, "YEAR", TextField(tag.substr(93, 4)));
    const std::string comment = tag.substr(97, 30);
    PutMeta(out, "COMMENT", TextField(comment.substr(0, 28)));
    if (static_cast<unsigned char>(comment[28]) == 0 && static_cast<unsigned char>(comment[29]) != 0) {
        PutMeta(out, "TRACK", std::to_string(static_cast<unsigned char>(comment[29])));
    }
}

// Vorbis Comment（FLAC 原生 / Ogg 共用格式）：小端长度前缀。
void ParseVorbisComments(const std::string& d, std::map<std::string, std::string>& out) {
    size_t pos = 0;
    if (pos + 4 > d.size())
        return;
    const uint32_t vendor_len = U32LE(d, pos);
    pos += 4;
    if (vendor_len > 0 && pos + vendor_len <= d.size()) {
        PutMeta(out, "vendor", TextField(d.substr(pos, vendor_len)));
        pos += vendor_len;
    } else {
        return;
    }
    if (pos + 4 > d.size())
        return;
    uint32_t count = U32LE(d, pos);
    pos += 4;
    if (count > 4096)
        count = 4096; // 防御畸形注释块
    for (uint32_t i = 0; i < count && pos + 4 <= d.size(); ++i) {
        const uint32_t len = U32LE(d, pos);
        pos += 4;
        if (len == 0 || pos + len > d.size())
            break;
        const std::string comment = d.substr(pos, len);
        pos += len;
        const size_t eq = comment.find('=');
        if (eq != std::string::npos && eq > 0) {
            std::string key = ToUpperCopy(comment.substr(0, eq));
            PutMeta(out, key, TextField(comment.substr(eq + 1)));
        }
    }
}

// ===========================================================================
// WAV / RIFF-WAVE
// ===========================================================================

std::string WaveFormatTagName(uint16_t tag) {
    switch (tag) {
    case 0x0001:
        return "PCM";
    case 0x0002:
        return "ADPCM";
    case 0x0003:
        return "IEEE Float";
    case 0x0006:
        return "A-law";
    case 0x0007:
        return "mu-law";
    case 0x0011:
        return "IMA ADPCM";
    case 0x0031:
    case 0x0032:
        return "GSM 6.10";
    case 0x0050:
        return "MPEG";
    case 0x0055:
        return "MP3";
    case 0x00FF:
        return "AAC";
    case 0x2000:
        return "AC-3";
    case 0x2001:
        return "DTS";
    case 0xF1AC:
        return "FLAC";
    case 0x674F:
    case 0x6750:
    case 0x6751:
        return "Ogg Vorbis";
    default:
        return HexFill(tag, 4);
    }
}

void ParseRiffInfo(const std::string& d, size_t pos, std::map<std::string, std::string>& out) {
    while (pos + 8 <= d.size()) {
        const std::string id = d.substr(pos, 4);
        uint32_t size = U32LE(d, pos + 4);
        pos += 8;
        if (pos + size > d.size())
            size = static_cast<uint32_t>(d.size() - pos);
        const std::string value = TextField(d.substr(pos, size));
        const char* key = nullptr;
        if (id == "INAM")
            key = "TITLE";
        else if (id == "IART")
            key = "ARTIST";
        else if (id == "IPRD" || id == "IALB")
            key = "ALBUM";
        else if (id == "ICMT")
            key = "COMMENT";
        else if (id == "ICRD")
            key = "DATE";
        else if (id == "ISFT")
            key = "ENCODER";
        else if (id == "IGNR")
            key = "GENRE";
        else if (id == "ITRK")
            key = "TRACK";
        else if (id == "ICOP")
            key = "COPYRIGHT";
        else if (id == "IENG")
            key = "ENGINEER";
        else if (id == "ISBJ")
            key = "SUBJECT";
        if (key != nullptr)
            PutMeta(out, key, value);
        pos += size + (size & 1);
    }
}

void ParseBext(const std::string& d, std::map<std::string, std::string>& out) {
    PutMeta(out, "BEXT.DESCRIPTION", TextField(d.substr(0, std::min<size_t>(256, d.size()))));
    if (d.size() >= 288)
        PutMeta(out, "BEXT.ORIGINATOR", TextField(d.substr(256, 32)));
    if (d.size() >= 330)
        PutMeta(out, "BEXT.DATE", TextField(d.substr(320, 10)));
}

// ===========================================================================
// FLAC
// ===========================================================================

const char* FlacBlockName(int type) {
    switch (type) {
    case 0:
        return "STREAMINFO";
    case 1:
        return "PADDING";
    case 2:
        return "APPLICATION";
    case 3:
        return "SEEKTABLE";
    case 4:
        return "VORBIS_COMMENT";
    case 5:
        return "CUESHEET";
    case 6:
        return "PICTURE";
    case 127:
        return "INVALID";
    default:
        return "RESERVED";
    }
}

bool ParseFlacStreamInfoBlock(const std::string& b, int& min_block, int& max_block, int& sample_rate, int& channels,
                              int& bits, uint64_t& total_samples) {
    if (b.size() < 34)
        return false;
    min_block = U16BE(b, 0);
    max_block = U16BE(b, 2);
    sample_rate = static_cast<int>((static_cast<uint32_t>(static_cast<uint8_t>(b[10])) << 12) |
                                   (static_cast<uint32_t>(static_cast<uint8_t>(b[11])) << 4) |
                                   (static_cast<uint32_t>(static_cast<uint8_t>(b[12])) >> 4));
    channels = ((static_cast<uint8_t>(b[12]) >> 1) & 0x07) + 1;
    bits = ((static_cast<uint8_t>(b[12]) & 0x01) << 4 | (static_cast<uint8_t>(b[13]) >> 4)) + 1;
    total_samples = ((static_cast<uint64_t>(static_cast<uint8_t>(b[13]) & 0x0F) << 32) | U32BE(b, 14));
    return sample_rate > 0;
}

std::string DescribeFlacPicture(const std::string& b) {
    const uint32_t mime_len = U32BE(b, 4);
    size_t pos = 8;
    std::string mime;
    if (pos + mime_len <= b.size()) {
        mime = b.substr(pos, mime_len);
        pos += mime_len;
    } else {
        return "PICTURE（长度字段越界）";
    }
    const uint32_t desc_len = U32BE(b, pos);
    pos += 4 + static_cast<size_t>(desc_len);
    if (pos + 16 > b.size())
        return mime.empty() ? "PICTURE" : mime;
    const uint32_t w = U32BE(b, pos);
    const uint32_t h = U32BE(b, pos + 4);
    const uint32_t depth = U32BE(b, pos + 8);
    const uint32_t colors = U32BE(b, pos + 12);
    std::string out = mime.empty() ? "PICTURE" : mime;
    if (w > 0 && h > 0)
        out += StrCat(" | %1x%2", w, h);
    if (depth > 0)
        out += StrCat(" | %1 bit", depth);
    if (colors > 0)
        out += StrCat(" | %1 色", colors);
    return out;
}

// ===========================================================================
// AIFF / AIFC
// ===========================================================================

std::string AiffCompressionName(const std::string& comp) {
    if (comp == "NONE" || comp == "twos")
        return "PCM (big-endian)";
    if (comp == "sowt")
        return "PCM (little-endian)";
    if (comp == "fl32" || comp == "FL32")
        return "IEEE Float 32";
    if (comp == "fl64" || comp == "FL64")
        return "IEEE Float 64";
    if (comp == "alaw" || comp == "ALAW")
        return "A-law";
    if (comp == "ulaw" || comp == "ULAW")
        return "mu-law";
    if (comp == "ima4")
        return "IMA ADPCM";
    if (comp == "MAC3")
        return "MACE 3:1";
    if (comp == "MAC6")
        return "MACE 6:1";
    if (comp == "GSM ")
        return "GSM 6.10";
    if (comp == "mp3 ")
        return "MP3";
    if (comp == "aac ")
        return "AAC";
    if (comp == "lpcm")
        return "PCM";
    return TextField(comp);
}

// ===========================================================================
// CAF
// ===========================================================================

std::string CafFormatName(const std::string& id, bool is_float) {
    if (id == "lpcm")
        return is_float ? "PCM (float)" : "PCM";
    if (id == "aac ")
        return "AAC";
    if (id == "alac")
        return "ALAC";
    if (id == "ima4")
        return "IMA ADPCM";
    if (id == "ulaw")
        return "mu-law";
    if (id == "alaw")
        return "A-law";
    if (id == "ac-3")
        return "AC-3";
    if (id == "opus")
        return "Opus";
    if (id == "flac")
        return "FLAC";
    if (id == "mp3 ")
        return "MP3";
    return TextField(id);
}

void ParseCafInfo(const std::string& b, std::map<std::string, std::string>& out) {
    if (b.size() < 4)
        return;
    uint32_t count = U32BE(b, 0);
    if (count > 256)
        count = 256;
    size_t pos = 4;
    for (uint32_t i = 0; i < count && pos + 8 <= b.size(); ++i) {
        const std::string key = b.substr(pos, 4);
        const uint32_t len = U32BE(b, pos + 4);
        pos += 8;
        if (pos + len > b.size())
            break;
        const std::string value = TextField(b.substr(pos, len));
        pos += len;
        std::string mapped;
        if (key == "titl")
            mapped = "TITLE";
        else if (key == "auth")
            mapped = "ARTIST";
        else if (key == "albm")
            mapped = "ALBUM";
        else if (key == "gnre")
            mapped = "GENRE";
        else if (key == "comr")
            mapped = "COMPOSER";
        else if (key == "cmnt")
            mapped = "COMMENT";
        else if (key == "cprt")
            mapped = "COPYRIGHT";
        else if (key == "yrrc")
            mapped = "YEAR";
        else if (key == "trak")
            mapped = "TRACK";
        else
            mapped = TextField(key);
        PutMeta(out, mapped, value);
    }
}

} // namespace

// ===========================================================================
// WAV
// ===========================================================================

bool AudioStructureAnalyzer::AnalyzeWave(const std::string& file_path, model::ContainerStructureResult& result,
                                         const std::atomic<bool>* cancel) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        result.error_message = "无法打开文件";
        return false;
    }
    if (Cancelled(cancel, result))
        return false;

    const int64_t file_size = file.Size();
    const std::string header = file.Read(12);
    const std::string riff = header.size() >= 4 ? header.substr(0, 4) : std::string();
    const bool is_rf64 = (riff == "RF64" || riff == "BW64");
    if (header.size() < 12 || (riff != "RIFF" && !is_rf64) || header.compare(8, 4, "WAVE") != 0) {
        result.error_message = "不是有效的 RIFF/WAVE 文件";
        return false;
    }

    result.format = model::ContainerFormat::WAV;
    result.format_name = "WAV";
    result.file_path = file_path;

    const uint32_t declared = U32LE(header, 4);
    model::ContainerElement root;
    root.name = riff + " WAVE";
    root.type = "RIFF";
    root.size = (declared >= 8 && static_cast<int64_t>(declared) + 8 <= file_size) ? static_cast<uint64_t>(declared) + 8
                                                                                   : static_cast<uint64_t>(file_size);
    root.offset = 0;
    root.depth = 0;

    int fmt_tag = -1;
    int channels = 0;
    int sample_rate = 0;
    int bits = 0;
    int block_align = 0;
    bool fmt_ok = false;
    bool got_fmt = false;
    bool got_data = false;
    bool has_ds64 = false;
    uint64_t data_bytes = 0;
    uint64_t fact_samples = 0;
    uint64_t ds64_data_bytes = 0;
    uint64_t truncated_chunks = 0;
    bool truncated = false;

    int64_t pos = 12;
    int chunk_count = 0;
    int tree_nodes = 0;
    constexpr int kMaxChunks = 100000;
    constexpr int kMaxTreeChildren = 256;

    while (pos + 8 <= file_size && chunk_count < kMaxChunks) {
        if (Cancelled(cancel, result))
            return false;
        file.Seek(pos);
        const std::string ch = file.Read(8);
        if (ch.size() < 8)
            break;
        const std::string id = ch.substr(0, 4);
        const uint32_t size32 = U32LE(ch, 4);
        const int64_t payload = pos + 8;
        int64_t size = size32;
        bool size_known = true;
        if (is_rf64 && size32 == 0xFFFFFFFFu) {
            // RF64/BW64：真实长度只在 ds64 里，且只有 data 块能对得上。
            if (id == "data" && ds64_data_bytes > 0)
                size = static_cast<int64_t>(ds64_data_bytes);
            else
                size_known = false;
        }
        if (size_known && (size < 0 || payload + size > file_size)) {
            size = file_size - payload;
            truncated = true;
            ++truncated_chunks;
        }
        if (size < 0) {
            size = 0;
            size_known = false;
        }

        std::string value;
        if (id == "fmt " && size >= 16) {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 64));
            if (b.size() >= 16) {
                got_fmt = true;
                fmt_tag = U16LE(b, 0);
                channels = U16LE(b, 2);
                sample_rate = static_cast<int>(U32LE(b, 4));
                block_align = U16LE(b, 12);
                bits = U16LE(b, 14);
                // WAVE_FORMAT_EXTENSIBLE：真实格式在 SubFormat GUID 的前 2 字节
                if (fmt_tag == 0xFFFE && b.size() >= 26)
                    fmt_tag = U16LE(b, 24);
                fmt_ok = channels > 0 && sample_rate > 0;
                value = StrCat("%1 | %2 Hz | %3 ch | %4 bit", WaveFormatTagName(static_cast<uint16_t>(fmt_tag)),
                               sample_rate, channels, bits);
            }
        } else if (id == "data") {
            got_data = true;
            data_bytes = static_cast<uint64_t>(std::max<int64_t>(size, 0));
            value = StrCat("%1 字节音频数据", data_bytes);
        } else if (id == "ds64" && size >= 24) {
            const std::string b = ReadAt(file, payload, 24);
            if (b.size() >= 24) {
                has_ds64 = true;
                const uint64_t riff64 = U64LE(b, 0);
                ds64_data_bytes = U64LE(b, 8);
                const uint64_t samples64 = U64LE(b, 16);
                if (samples64 > 0)
                    fact_samples = samples64;
                if (riff64 >= 8)
                    root.size = riff64 + 8;
                value = StrCat("RIFF %1 B | data %2 B | 样本 %3", riff64, ds64_data_bytes, samples64);
            }
        } else if (id == "fact" && size >= 4) {
            const std::string b = ReadAt(file, payload, 4);
            if (b.size() >= 4)
                fact_samples = U32LE(b, 0);
            value = StrCat("%1 个采样点", fact_samples);
        } else if (id == "LIST" && size >= 4) {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 64 * 1024));
            if (b.size() >= 4) {
                const std::string list_type = b.substr(0, 4);
                value = (list_type == "INFO") ? "INFO 元数据" : (list_type + " 列表");
                if (list_type == "INFO")
                    ParseRiffInfo(b, 4, result.metadata);
            }
        } else if (id == "bext") {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 602));
            ParseBext(b, result.metadata);
            value = "广播扩展 (BWF)";
        } else {
            value = StrCat("%1 字节", size);
        }

        if (tree_nodes < kMaxTreeChildren) {
            model::ContainerElement node;
            node.name = id;
            node.type = "Chunk";
            node.size = static_cast<uint64_t>(std::max<int64_t>(size, 0));
            node.offset = static_cast<uint64_t>(pos);
            node.depth = 1;
            node.value = value;
            root.children.push_back(std::move(node));
            ++tree_nodes;
        }
        ++chunk_count;

        if (!size_known)
            break;
        pos = payload + size + (size & 1); // 块按偶数字节对齐
    }

    if (chunk_count > tree_nodes) {
        model::ContainerElement tail;
        tail.name = "…";
        tail.type = "Chunk";
        tail.depth = 1;
        tail.value = StrCat("其余 %1 个块已省略", chunk_count - tree_nodes);
        root.children.push_back(std::move(tail));
    }

    if (fmt_ok) {
        model::ContainerStreamInfo stream;
        stream.index = 0;
        stream.type = "audio";
        stream.codec = WaveFormatTagName(static_cast<uint16_t>(fmt_tag));
        stream.details = StrCat("%1 Hz, %2 ch, %3 bit", sample_rate, channels, bits);
        result.streams.push_back(std::move(stream));
    }

    uint64_t samples = fact_samples;
    if (samples == 0 && block_align > 0 && data_bytes > 0)
        samples = data_bytes / static_cast<uint64_t>(block_align);
    const double seconds = (sample_rate > 0 && samples > 0) ? static_cast<double>(samples) / sample_rate : 0.0;

    result.summary = StrCat("%1 | %2 个块", root.name, chunk_count);
    if (fmt_ok) {
        result.summary +=
            StrCat(" | %1 %2 Hz %3 ch", WaveFormatTagName(static_cast<uint16_t>(fmt_tag)), sample_rate, channels);
    }
    if (seconds > 0.0)
        result.summary += " | 时长 " + DurationText(seconds);
    if (truncated)
        result.summary += " | 文件被截断";

    // QC 与结构页共用同一组事实（见 ContainerDiagnosticsInfo.h）。
    model::WavDiagnostics& diag = result.diagnostics.wav;
    diag.analyzed = true;
    diag.scan_complete = chunk_count < kMaxChunks;
    diag.truncated = truncated;
    diag.file_size = static_cast<uint64_t>(file_size);
    diag.is_rf64 = is_rf64;
    diag.has_ds64 = has_ds64;
    // RF64/BW64 的顶级长度字段恒为 0xFFFFFFFF，真实长度在 ds64 里；
    // 用 32 位字段判"超过文件大小"只会误报，交给 rf64_missing_ds64 规则。
    diag.riff_size_exceeds_file = !is_rf64 && declared >= 8 && static_cast<int64_t>(declared) + 8 > file_size;
    diag.truncated_chunks = truncated_chunks;
    diag.has_fmt = got_fmt;
    diag.has_data = got_data;
    diag.audio_format = fmt_tag > 0 ? static_cast<uint16_t>(fmt_tag) : 0;
    diag.channels = static_cast<uint32_t>(std::max(channels, 0));
    diag.sample_rate = static_cast<uint32_t>(std::max(sample_rate, 0));
    diag.bits_per_sample = static_cast<uint32_t>(std::max(bits, 0));
    diag.block_align = static_cast<uint32_t>(std::max(block_align, 0));
    diag.data_bytes = data_bytes;
    diag.fact_samples = fact_samples;
    diag.fmt_valid = got_fmt && fmt_ok && diag.audio_format != 0 && diag.audio_format != 0xFFFF;

    result.element_tree.push_back(std::move(root));
    result.valid = true;
    return true;
}

// ===========================================================================
// FLAC
// ===========================================================================

bool AudioStructureAnalyzer::AnalyzeFlac(const std::string& file_path, model::ContainerStructureResult& result,
                                         const std::atomic<bool>* cancel) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        result.error_message = "无法打开文件";
        return false;
    }
    if (Cancelled(cancel, result))
        return false;
    const int64_t file_size = file.Size();
    const std::string magic = file.Read(4);
    if (magic.size() < 4 || magic != "fLaC") {
        result.error_message = "不是原生 FLAC 流（缺少 fLaC 魔数）";
        return false;
    }

    result.format = model::ContainerFormat::FLAC;
    result.format_name = "FLAC";
    result.file_path = file_path;

    model::ContainerElement root;
    root.name = "FLAC Stream";
    root.type = "FLAC";
    root.size = static_cast<uint64_t>(file_size);
    root.offset = 0;
    root.depth = 0;

    int sample_rate = 0;
    int channels = 0;
    int bits = 0;
    int min_block = 0;
    int max_block = 0;
    uint64_t total_samples = 0;
    bool got_streaminfo = false;
    bool md5_zero = false;
    bool truncated = false;

    int64_t pos = 4;
    int block_count = 0;
    int tree_nodes = 0;
    constexpr int kMaxBlocks = 128;
    constexpr int kMaxTreeChildren = 128;

    while (pos + 4 <= file_size && block_count < kMaxBlocks) {
        if (Cancelled(cancel, result))
            return false;
        file.Seek(pos);
        const std::string bh = file.Read(4);
        if (bh.size() < 4)
            break;
        const uint8_t b0 = static_cast<uint8_t>(bh[0]);
        const bool last = (b0 & 0x80) != 0;
        const int type = b0 & 0x7F;
        int64_t len = (static_cast<int64_t>(static_cast<uint8_t>(bh[1])) << 16) |
                      (static_cast<int64_t>(static_cast<uint8_t>(bh[2])) << 8) |
                      static_cast<int64_t>(static_cast<uint8_t>(bh[3]));
        const int64_t payload = pos + 4;
        if (payload + len > file_size) {
            len = std::max<int64_t>(file_size - payload, 0);
            truncated = true;
        }

        std::string value;
        if (type == 0) {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(len, 34));
            if (ParseFlacStreamInfoBlock(b, min_block, max_block, sample_rate, channels, bits, total_samples)) {
                got_streaminfo = true;
                md5_zero = true;
                for (size_t i = 18; i < 34 && i < b.size(); ++i) {
                    if (static_cast<uint8_t>(b[i]) != 0) {
                        md5_zero = false;
                        break;
                    }
                }
                value = StrCat("%1 Hz | %2 ch | %3 bit | %4 样本", sample_rate, channels, bits, total_samples);
            } else {
                value = "STREAMINFO 不完整";
            }
        } else if (type == 4) {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(len, 1 << 20));
            ParseVorbisComments(b, result.metadata);
            const auto vendor = result.metadata.find("vendor");
            value = StrCat("%1 字节注释", len);
            if (vendor != result.metadata.end())
                value += " | vendor=" + vendor->second;
        } else if (type == 6) {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(len, 256 * 1024));
            value = DescribeFlacPicture(b);
        } else if (type == 1) {
            value = StrCat("%1 字节填充", len);
        } else if (type == 3) {
            value = StrCat("%1 个定位点", len / 18);
        } else if (type == 2) {
            const std::string b = ReadAt(file, payload, 4);
            value = StrCat("应用 ID %1", TextField(b));
        } else {
            value = StrCat("%1 字节", len);
        }

        if (tree_nodes < kMaxTreeChildren) {
            model::ContainerElement node;
            node.name = StrCat("%1 #%2", FlacBlockName(type), block_count + 1);
            node.type = "Metadata Block";
            node.size = static_cast<uint64_t>(std::max<int64_t>(len, 0));
            node.offset = static_cast<uint64_t>(pos);
            node.depth = 1;
            node.value = value + (last ? " | 最后一块" : "");
            root.children.push_back(std::move(node));
            ++tree_nodes;
        }
        ++block_count;

        if (last || truncated)
            break;
        pos = payload + len;
    }

    if (!got_streaminfo) {
        result.error_message = "FLAC 缺少 STREAMINFO 元数据块";
        return false;
    }

    model::ContainerStreamInfo stream;
    stream.index = 0;
    stream.type = "audio";
    stream.codec = "FLAC";
    stream.details = StrCat("%1 Hz, %2 ch, %3 bit", sample_rate, channels, bits);
    result.streams.push_back(std::move(stream));

    const double seconds = total_samples > 0 ? static_cast<double>(total_samples) / sample_rate : 0.0;
    result.summary = StrCat("FLAC | %1 Hz | %2 ch | %3 bit | %4 个元数据块", sample_rate, channels, bits, block_count);
    if (min_block > 0 && max_block > 0)
        result.summary += StrCat(" | 块大小 %1–%2", min_block, max_block);
    if (seconds > 0.0)
        result.summary += " | 时长 " + DurationText(seconds);
    if (truncated)
        result.summary += " | 文件被截断";

    model::FlacDiagnostics& diag = result.diagnostics.flac;
    diag.analyzed = true;
    diag.scan_complete = !truncated && block_count < kMaxBlocks;
    diag.truncated = truncated;
    diag.file_size = static_cast<uint64_t>(file_size);
    diag.block_count = static_cast<uint64_t>(block_count);
    diag.has_streaminfo = got_streaminfo;
    diag.sample_rate = static_cast<uint32_t>(std::max(sample_rate, 0));
    diag.channels = static_cast<uint32_t>(std::max(channels, 0));
    diag.bits_per_sample = static_cast<uint32_t>(std::max(bits, 0));
    diag.min_block = static_cast<uint32_t>(std::max(min_block, 0));
    diag.max_block = static_cast<uint32_t>(std::max(max_block, 0));
    diag.total_samples = total_samples;
    diag.streaminfo_md5_zero = md5_zero;

    result.element_tree.push_back(std::move(root));
    result.valid = true;
    return true;
}

namespace {

// 在 [start, min(start+max_scan, file_size)) 里找下一个合法帧头。
// 找到后要求「下一帧也合法」，避免把载荷里的 0xFF 当同步字。
int64_t FindMpegAudioSync(SeqFileReader& file, int64_t start, int64_t file_size, int64_t max_scan) {
    const int64_t want = std::min(max_scan, file_size - start);
    if (want < 4)
        return -1;
    const std::string buf = ReadAt(file, start, want);
    for (size_t i = 0; i + 4 <= buf.size(); ++i) {
        if (static_cast<uint8_t>(buf[i]) != 0xFF)
            continue;
        MpegAudioFrame h;
        if (!ParseMpegAudioFrameHeader(buf.data() + i, buf.size() - i, h))
            continue;
        const size_t next = i + static_cast<size_t>(h.frame_bytes);
        if (next + 4 <= buf.size()) {
            MpegAudioFrame h2;
            if (!ParseMpegAudioFrameHeader(buf.data() + next, buf.size() - next, h2))
                continue;
        }
        return start + static_cast<int64_t>(i);
    }
    return -1;
}

} // namespace

bool AudioStructureAnalyzer::AnalyzeMpegAudio(const std::string& file_path, model::ContainerStructureResult& result,
                                              const std::atomic<bool>* cancel) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        result.error_message = "无法打开文件";
        return false;
    }
    if (Cancelled(cancel, result))
        return false;
    const int64_t file_size = file.Size();

    result.format = model::ContainerFormat::MPEG_AUDIO;
    result.format_name = "MPEG Audio";
    result.file_path = file_path;

    model::ContainerElement root;
    root.name = "MPEG Audio Stream";
    root.type = "MPEG Audio";
    root.size = static_cast<uint64_t>(file_size);
    root.offset = 0;
    root.depth = 0;

    // ---- ID3v2 标签（可能连续多个）----
    int64_t pos = 0;
    int tag_count = 0;
    while (pos + 10 <= file_size && tag_count < 4) {
        if (Cancelled(cancel, result))
            return false;
        file.Seek(pos);
        const std::string h = file.Read(10);
        if (h.size() < 10 || h.compare(0, 3, "ID3") != 0)
            break;
        const int version = static_cast<uint8_t>(h[3]);
        const uint8_t flags = static_cast<uint8_t>(h[5]);
        const uint32_t tag_size = SyncSafe32(h, 6);
        if (tag_size == 0 || pos + 10 + static_cast<int64_t>(tag_size) > file_size)
            break;
        const std::string body = ReadAt(file, pos + 10, std::min<int64_t>(tag_size, 1 << 20));
        if ((flags & 0x80) == 0) // 未同步化时才按固定偏移解析帧
            ParseId3v2Frames(body, version, result.metadata);

        model::ContainerElement node;
        node.name = StrCat("ID3v2.%1 标签", version);
        node.type = "ID3 Tag";
        node.size = static_cast<uint64_t>(10) + tag_size;
        node.offset = static_cast<uint64_t>(pos);
        node.depth = 1;
        node.value = StrCat("%1 字节 | flags=0x%2", tag_size, HexFill(flags, 2));
        root.children.push_back(std::move(node));

        pos += 10 + static_cast<int64_t>(tag_size);
        if ((flags & 0x10) != 0) // v2.4 footer
            pos += 10;
        ++tag_count;
    }

    // ---- ID3v1（文件尾 128 字节）----
    bool has_id3v1 = false;
    if (file_size >= 128) {
        const std::string v1 = ReadAt(file, file_size - 128, 128);
        if (v1.size() == 128 && v1.compare(0, 3, "TAG") == 0) {
            has_id3v1 = true;
            ParseId3v1(v1, result.metadata);
        }
    }

    // ---- 连续帧扫描 ----
    const int64_t audio_start = pos;
    int frames = 0;
    int resyncs = 0;
    int tree_frames = 0;
    bool truncated = false;
    bool budget_hit = false;
    bool stopped_early = false;
    int64_t first_frame_offset = -1;
    uint64_t audio_bytes = 0;

    MpegAudioFrame first;
    bool got_first = false;
    int vbr_frames = 0;
    int64_t vbr_bytes = 0;
    std::string vbr_tag;
    std::string vbr_encoder;

    constexpr int kMaxFrames = 100000;
    constexpr int kMaxTreeFrames = 100;
    constexpr int64_t kMaxScanBytes = 64LL * 1024 * 1024;
    constexpr int64_t kResyncWindow = 64 * 1024;

    int64_t scan = audio_start;
    while (scan + 4 <= file_size) {
        if (Cancelled(cancel, result))
            return false;
        if (frames >= kMaxFrames || scan - audio_start >= kMaxScanBytes) {
            budget_hit = true;
            break;
        }
        file.Seek(scan);
        const std::string hb = file.Read(4);
        if (hb.size() < 4)
            break;
        MpegAudioFrame h;
        if (!ParseMpegAudioFrameHeader(hb.data(), hb.size(), h)) {
            const int64_t next = FindMpegAudioSync(file, scan + 1, file_size, kResyncWindow);
            if (next < 0) {
                stopped_early = scan + 4 <= file_size;
                break;
            }
            // 首帧之前的字节是"标签后填充/垃圾"，记 leading_bytes；
            // 已经找到帧之后再失步才是真正的重同步（丢帧/中间损坏）。
            if (frames > 0)
                ++resyncs;
            scan = next;
            continue;
        }
        if (scan + h.frame_bytes > file_size) {
            truncated = true;
            break;
        }
        if (!got_first) {
            got_first = true;
            first_frame_offset = scan;
            first = h;
            const std::string frame_data = ReadAt(file, scan, std::min<int64_t>(h.frame_bytes, 8192));
            ParseMpegVbrHeader(frame_data, h, vbr_frames, vbr_bytes, vbr_tag, vbr_encoder);
        }
        ++frames;
        audio_bytes += static_cast<uint64_t>(h.frame_bytes);
        if (tree_frames < kMaxTreeFrames) {
            model::ContainerElement node;
            node.name = StrCat("Frame #%1", frames);
            node.type = "MPEG Frame";
            node.size = static_cast<uint64_t>(h.frame_bytes);
            node.offset = static_cast<uint64_t>(scan);
            node.depth = 1;
            node.value = StrCat("%1 | %2 kbps | %3 Hz | %4 ch", MpegAudioCodecName(h.mpeg_version, h.layer),
                                h.bitrate_kbps, h.sample_rate, h.channels);
            root.children.push_back(std::move(node));
            ++tree_frames;
        }
        scan += h.frame_bytes;
    }

    if (frames == 0) {
        result.error_message = "未找到 MPEG 音频帧";
        return false;
    }

    if (has_id3v1) {
        model::ContainerElement node;
        node.name = "ID3v1 标签";
        node.type = "ID3 Tag";
        node.size = 128;
        node.offset = static_cast<uint64_t>(file_size - 128);
        node.depth = 1;
        node.value = "128 字节";
        root.children.push_back(std::move(node));
    }
    if (frames > tree_frames) {
        model::ContainerElement tail;
        tail.name = "…";
        tail.type = "MPEG Frame";
        tail.depth = 1;
        tail.value = StrCat("其余 %1 帧已省略", frames - tree_frames);
        root.children.push_back(std::move(tail));
    }

    const int total_frames = (vbr_frames > 0) ? vbr_frames : frames;
    const uint64_t total_samples = static_cast<uint64_t>(total_frames) * static_cast<uint64_t>(first.samples_per_frame);
    const double seconds = first.sample_rate > 0 ? static_cast<double>(total_samples) / first.sample_rate : 0.0;
    // VBR 头给出的整段字节数比"扫描窗口内累计字节"更接近真实平均码率。
    const uint64_t bitrate_bytes = vbr_bytes > 0 ? static_cast<uint64_t>(vbr_bytes) : audio_bytes;
    const double avg_kbps = seconds > 0.0 ? static_cast<double>(bitrate_bytes) * 8.0 / seconds / 1000.0
                                          : static_cast<double>(first.bitrate_kbps);

    model::ContainerStreamInfo stream;
    stream.index = 0;
    stream.type = "audio";
    stream.codec = MpegAudioCodecName(first.mpeg_version, first.layer);
    stream.details = StrCat("%1 kbps, %2 Hz, %3 ch", Fixed(avg_kbps, 0), first.sample_rate, first.channels);
    result.streams.push_back(std::move(stream));

    result.summary = StrCat("%1 | %2 帧 | %3", result.streams.front().codec, frames, result.streams.front().details);
    if (!vbr_tag.empty())
        result.summary += StrCat(" | %1 VBR 头", vbr_tag);
    if (!vbr_encoder.empty())
        result.summary += " | 编码器 " + vbr_encoder;
    if (seconds > 0.0)
        result.summary += " | 时长 " + DurationText(seconds);
    if (resyncs > 0)
        result.summary += StrCat(" | 重同步 %1 次", resyncs);
    if (truncated)
        result.summary += " | 文件被截断";
    if (budget_hit)
        result.summary += StrCat(" | 仅扫描前 %1 MiB", (scan - audio_start) / (1024 * 1024));

    model::MpegAudioDiagnostics& diag = result.diagnostics.mpeg_audio;
    diag.analyzed = true;
    diag.scan_complete = !budget_hit && !stopped_early;
    diag.truncated = truncated;
    diag.file_size = static_cast<uint64_t>(file_size);
    diag.id3v2_tags = static_cast<uint64_t>(tag_count);
    diag.id3v1_present = has_id3v1;
    diag.leading_bytes = first_frame_offset > audio_start ? static_cast<uint64_t>(first_frame_offset - audio_start) : 0;
    diag.frames = static_cast<uint64_t>(frames);
    diag.resyncs = static_cast<uint64_t>(resyncs);
    diag.audio_bytes = audio_bytes;
    diag.sample_rate = static_cast<uint32_t>(std::max(first.sample_rate, 0));
    diag.channels = static_cast<uint32_t>(std::max(first.channels, 0));
    diag.bitrate_kbps = static_cast<uint32_t>(std::max(first.bitrate_kbps, 0));
    diag.mpeg_version = first.mpeg_version;
    diag.layer = first.layer;
    diag.vbr_header = !vbr_tag.empty();
    diag.vbr_declared_frames = static_cast<uint32_t>(std::max(vbr_frames, 0));

    result.element_tree.push_back(std::move(root));
    result.valid = true;
    return true;
}

// ===========================================================================
// AIFF / AIFC
// ===========================================================================

bool AudioStructureAnalyzer::AnalyzeAiff(const std::string& file_path, model::ContainerStructureResult& result,
                                         const std::atomic<bool>* cancel) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        result.error_message = "无法打开文件";
        return false;
    }
    if (Cancelled(cancel, result))
        return false;
    const int64_t file_size = file.Size();
    const std::string header = file.Read(12);
    if (header.size() < 12 || header.compare(0, 4, "FORM") != 0) {
        result.error_message = "不是有效的 AIFF/IFF 文件";
        return false;
    }
    const std::string form = header.substr(8, 4);
    if (form != "AIFF" && form != "AIFC") {
        result.error_message = "IFF FORM 类型不是 AIFF/AIFC";
        return false;
    }
    const bool is_aifc = form == "AIFC";

    result.format = model::ContainerFormat::AIFF;
    result.format_name = "AIFF";
    result.file_path = file_path;

    const uint32_t declared = U32BE(header, 4);
    model::ContainerElement root;
    root.name = "FORM '" + form + "'";
    root.type = "IFF";
    root.size = (declared >= 4 && static_cast<int64_t>(declared) + 8 <= file_size) ? static_cast<uint64_t>(declared) + 8
                                                                                   : static_cast<uint64_t>(file_size);
    root.offset = 0;
    root.depth = 0;

    int channels = 0;
    uint32_t sample_frames = 0;
    int bits = 0;
    double sample_rate = 0.0;
    std::string compression;
    uint64_t sound_bytes = 0;
    bool comm_ok = false;
    bool got_comm = false;
    bool got_ssnd = false;
    uint64_t truncated_chunks = 0;
    bool truncated = false;

    int64_t pos = 12;
    int chunk_count = 0;
    int tree_nodes = 0;
    constexpr int kMaxChunks = 100000;
    constexpr int kMaxTreeChildren = 256;

    while (pos + 8 <= file_size && chunk_count < kMaxChunks) {
        if (Cancelled(cancel, result))
            return false;
        file.Seek(pos);
        const std::string ch = file.Read(8);
        if (ch.size() < 8)
            break;
        const std::string id = ch.substr(0, 4);
        int64_t size = U32BE(ch, 4);
        const int64_t payload = pos + 8;
        if (payload + size > file_size) {
            size = std::max<int64_t>(file_size - payload, 0);
            truncated = true;
            ++truncated_chunks;
        }

        std::string value;
        if (id == "COMM") {
            got_comm = true;
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 64));
            if (b.size() >= 18) {
                channels = U16BE(b, 0);
                sample_frames = U32BE(b, 2);
                bits = U16BE(b, 6);
                sample_rate = Ieee80(b, 8);
                if (is_aifc && b.size() >= 22)
                    compression = TextField(b.substr(18, 4));
                comm_ok = channels > 0 && sample_rate > 0.5;
                value =
                    StrCat("%1 ch | %2 样本 | %3 bit | %4 Hz", channels, sample_frames, bits, Fixed(sample_rate, 0));
                if (!compression.empty())
                    value += " | " + AiffCompressionName(compression);
            }
        } else if (id == "SSND") {
            got_ssnd = true;
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 8));
            const uint32_t offset = U32BE(b, 0);
            sound_bytes = static_cast<uint64_t>(std::max<int64_t>(size - 8 - static_cast<int64_t>(offset), 0));
            value = StrCat("%1 字节音频数据 | 偏移 %2", sound_bytes, offset);
        } else if (id == "NAME") {
            PutMeta(result.metadata, "TITLE", TextField(ReadAt(file, payload, std::min<int64_t>(size, 4096))));
            value = "名称";
        } else if (id == "AUTH") {
            PutMeta(result.metadata, "ARTIST", TextField(ReadAt(file, payload, std::min<int64_t>(size, 4096))));
            value = "作者";
        } else if (id == "(c) ") {
            PutMeta(result.metadata, "COPYRIGHT", TextField(ReadAt(file, payload, std::min<int64_t>(size, 4096))));
            value = "版权";
        } else if (id == "ANNO") {
            PutMeta(result.metadata, "COMMENT", TextField(ReadAt(file, payload, std::min<int64_t>(size, 4096))));
            value = "注释";
        } else if (id == "FVER") {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 4));
            value = StrCat("AIFC 版本 0x%1", HexFill(U32BE(b, 0), 8));
        } else if (id == "ID3 ") {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 1 << 20));
            if (b.size() >= 10 && b.compare(0, 3, "ID3") == 0)
                ParseId3v2Frames(b.substr(10), static_cast<uint8_t>(b[3]), result.metadata);
            value = StrCat("%1 字节 ID3 标签", size);
        } else {
            value = StrCat("%1 字节", size);
        }

        if (tree_nodes < kMaxTreeChildren) {
            model::ContainerElement node;
            node.name = id;
            node.type = "Chunk";
            node.size = static_cast<uint64_t>(std::max<int64_t>(size, 0));
            node.offset = static_cast<uint64_t>(pos);
            node.depth = 1;
            node.value = value;
            root.children.push_back(std::move(node));
            ++tree_nodes;
        }
        ++chunk_count;
        pos = payload + size + (size & 1);
    }

    if (chunk_count > tree_nodes) {
        model::ContainerElement tail;
        tail.name = "…";
        tail.type = "Chunk";
        tail.depth = 1;
        tail.value = StrCat("其余 %1 个块已省略", chunk_count - tree_nodes);
        root.children.push_back(std::move(tail));
    }

    if (comm_ok) {
        model::ContainerStreamInfo stream;
        stream.index = 0;
        stream.type = "audio";
        stream.codec = compression.empty() ? "PCM (big-endian)" : AiffCompressionName(compression);
        stream.details = StrCat("%1 Hz, %2 ch, %3 bit", Fixed(sample_rate, 0), channels, bits);
        result.streams.push_back(std::move(stream));
    }

    const double seconds = (comm_ok && sample_rate > 0.0) ? static_cast<double>(sample_frames) / sample_rate : 0.0;
    result.summary = StrCat("%1 | %2 个块", root.name, chunk_count);
    if (comm_ok) {
        result.summary += StrCat(" | %1 %2 Hz %3 ch", compression.empty() ? "PCM" : AiffCompressionName(compression),
                                 Fixed(sample_rate, 0), channels);
    }
    if (sound_bytes > 0)
        result.summary += StrCat(" | 音频数据 %1 B", sound_bytes);
    if (seconds > 0.0)
        result.summary += " | 时长 " + DurationText(seconds);
    if (truncated)
        result.summary += " | 文件被截断";

    model::AiffDiagnostics& diag = result.diagnostics.aiff;
    diag.analyzed = true;
    diag.scan_complete = chunk_count < kMaxChunks;
    diag.truncated = truncated;
    diag.file_size = static_cast<uint64_t>(file_size);
    diag.chunks = static_cast<uint64_t>(chunk_count);
    diag.truncated_chunks = truncated_chunks;
    diag.has_comm = got_comm;
    diag.has_ssnd = got_ssnd;
    diag.comm_valid = got_comm && comm_ok && std::isfinite(sample_rate) && sample_rate > 0.0;
    diag.channels = static_cast<uint32_t>(std::max(channels, 0));
    diag.sample_frames = sample_frames;
    diag.bits_per_sample = static_cast<uint32_t>(std::max(bits, 0));
    diag.sample_rate = sample_rate;
    diag.sound_bytes = sound_bytes;

    result.element_tree.push_back(std::move(root));
    result.valid = true;
    return true;
}

// ===========================================================================
// CAF
// ===========================================================================

bool AudioStructureAnalyzer::AnalyzeCaf(const std::string& file_path, model::ContainerStructureResult& result,
                                        const std::atomic<bool>* cancel) {
    SeqFileReader file(file_path);
    if (!file.IsOpen()) {
        result.error_message = "无法打开文件";
        return false;
    }
    if (Cancelled(cancel, result))
        return false;
    const int64_t file_size = file.Size();
    const std::string header = file.Read(8);
    if (header.size() < 8 || header.compare(0, 4, "caff") != 0) {
        result.error_message = "不是有效的 CAF 文件";
        return false;
    }

    result.format = model::ContainerFormat::CAF;
    result.format_name = "CAF";
    result.file_path = file_path;

    model::ContainerElement root;
    root.name = "caff (Core Audio Format)";
    root.type = "CAF";
    root.size = static_cast<uint64_t>(file_size);
    root.offset = 0;
    root.depth = 0;
    root.value = StrCat("版本 %1 | flags=0x%2", U16BE(header, 4), HexFill(U16BE(header, 6), 4));

    double sample_rate = 0.0;
    uint32_t format_flags = 0;
    uint32_t bytes_per_packet = 0;
    uint32_t frames_per_packet = 0;
    uint32_t channels = 0;
    uint32_t bits = 0;
    std::string format_id;
    uint64_t data_bytes = 0;
    uint64_t valid_frames = 0;
    bool desc_ok = false;
    bool got_desc = false;
    bool got_data = false;
    uint64_t truncated_chunks = 0;
    bool truncated = false;

    int64_t pos = 8;
    int chunk_count = 0;
    int tree_nodes = 0;
    constexpr int kMaxChunks = 100000;
    constexpr int kMaxTreeChildren = 256;

    while (pos + 12 <= file_size && chunk_count < kMaxChunks) {
        if (Cancelled(cancel, result))
            return false;
        file.Seek(pos);
        const std::string ch = file.Read(12);
        if (ch.size() < 12)
            break;
        const std::string id = ch.substr(0, 4);
        int64_t size = static_cast<int64_t>(U64BE(ch, 4));
        const int64_t payload = pos + 12;
        bool size_known = true;
        if (size == -1) {
            // 规范里的 "到文件尾" 哨兵
            size = file_size - payload;
        } else if (size < 0) {
            size = 0;
            size_known = false;
        }
        if (payload + size > file_size) {
            size = std::max<int64_t>(file_size - payload, 0);
            truncated = true;
            ++truncated_chunks;
        }

        std::string value;
        if (id == "desc" && size >= 32) {
            const std::string b = ReadAt(file, payload, 32);
            if (b.size() >= 32) {
                got_desc = true;
                sample_rate = F64BE(b, 0);
                format_id = TextField(b.substr(8, 4));
                format_flags = U32BE(b, 12);
                bytes_per_packet = U32BE(b, 16);
                frames_per_packet = U32BE(b, 20);
                channels = U32BE(b, 24);
                bits = U32BE(b, 28);
                desc_ok = sample_rate > 0.5 && channels > 0;
                const bool is_float = (format_flags & 0x01) != 0;
                const bool big_endian = (format_flags & 0x02) != 0;
                value = StrCat("%1 | %2 Hz | %3 ch | %4 bit | %5", CafFormatName(format_id, is_float),
                               Fixed(sample_rate, 0), channels, bits, big_endian ? "大端" : "小端");
            }
        } else if (id == "data") {
            got_data = true;
            data_bytes = static_cast<uint64_t>(std::max<int64_t>(size - 4, 0));
            value = StrCat("%1 字节音频数据", data_bytes);
        } else if (id == "info") {
            const std::string b = ReadAt(file, payload, std::min<int64_t>(size, 1 << 20));
            ParseCafInfo(b, result.metadata);
            value = StrCat("%1 字节信息块", size);
        } else if (id == "pakt" && size >= 24) {
            const std::string b = ReadAt(file, payload, 24);
            const uint64_t packets = U64BE(b, 0);
            valid_frames = U64BE(b, 8);
            const uint32_t priming = U32BE(b, 16);
            const uint32_t remainder = U32BE(b, 20);
            value = StrCat("%1 包 | %2 有效帧 | priming %3 | remainder %4", packets, valid_frames, priming, remainder);
        } else if (id == "chan") {
            value = "声道布局";
        } else if (id == "kuki") {
            value = StrCat("%1 字节编解码器 Magic Cookie", size);
        } else {
            value = StrCat("%1 字节", size);
        }

        if (tree_nodes < kMaxTreeChildren) {
            model::ContainerElement node;
            node.name = id;
            node.type = "Chunk";
            node.size = static_cast<uint64_t>(std::max<int64_t>(size, 0));
            node.offset = static_cast<uint64_t>(pos);
            node.depth = 1;
            node.value = value;
            root.children.push_back(std::move(node));
            ++tree_nodes;
        }
        ++chunk_count;

        if (!size_known)
            break;
        pos = payload + size;
    }

    if (chunk_count > tree_nodes) {
        model::ContainerElement tail;
        tail.name = "…";
        tail.type = "Chunk";
        tail.depth = 1;
        tail.value = StrCat("其余 %1 个块已省略", chunk_count - tree_nodes);
        root.children.push_back(std::move(tail));
    }

    if (desc_ok) {
        const bool is_float = (format_flags & 0x01) != 0;
        model::ContainerStreamInfo stream;
        stream.index = 0;
        stream.type = "audio";
        stream.codec = CafFormatName(format_id, is_float);
        stream.details = StrCat("%1 Hz, %2 ch, %3 bit", Fixed(sample_rate, 0), channels, bits);
        result.streams.push_back(std::move(stream));
    }

    uint64_t total_frames = valid_frames;
    if (total_frames == 0 && data_bytes > 0) {
        if (bytes_per_packet > 0 && frames_per_packet > 0)
            total_frames = (data_bytes / bytes_per_packet) * frames_per_packet;
        else if (channels > 0 && bits > 0)
            total_frames = data_bytes / (static_cast<uint64_t>(channels) * ((bits + 7) / 8));
    }
    const double seconds =
        (sample_rate > 0.0 && total_frames > 0) ? static_cast<double>(total_frames) / sample_rate : 0.0;

    result.summary = StrCat("%1 | %2 个块", root.name, chunk_count);
    if (desc_ok) {
        result.summary += StrCat(" | %1 %2 Hz %3 ch", CafFormatName(format_id, (format_flags & 0x01) != 0),
                                 Fixed(sample_rate, 0), channels);
    }
    if (seconds > 0.0)
        result.summary += " | 时长 " + DurationText(seconds);
    if (truncated)
        result.summary += " | 文件被截断";

    model::CafDiagnostics& diag = result.diagnostics.caf;
    diag.analyzed = true;
    diag.scan_complete = chunk_count < kMaxChunks;
    diag.truncated = truncated;
    diag.file_size = static_cast<uint64_t>(file_size);
    diag.chunks = static_cast<uint64_t>(chunk_count);
    diag.truncated_chunks = truncated_chunks;
    diag.has_desc = got_desc;
    diag.has_data = got_data;
    diag.desc_valid = got_desc && desc_ok && std::isfinite(sample_rate);
    diag.sample_rate = sample_rate;
    diag.channels = channels;
    diag.bits_per_channel = bits;
    diag.bytes_per_packet = bytes_per_packet;
    diag.frames_per_packet = frames_per_packet;
    diag.data_bytes = data_bytes;
    diag.valid_frames = valid_frames;

    result.element_tree.push_back(std::move(root));
    result.valid = true;
    return true;
}

} // namespace videoeye
