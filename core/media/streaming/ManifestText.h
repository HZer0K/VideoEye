#pragma once

// 清单文本解析的公共小工具（HLS m3u8 与 DASH MPD 共用）
//
// 之所以存在这个文件：
//   HLS 的属性串（EXT-X-STREAM-INF 后那一串 KEY=VALUE）与 DASH 的 XML 属性，
//   语法不同但都要"按 KEY 取值、支持引号、把字符串转数字"。两边各写一遍必然走样，
//   统一放这里，header-only（inline），不额外产生编译单元。
//
// 依赖边界：只用 C++17 标准库 + core/domain 的路径转换，不碰 Qt / FFmpeg，纯逻辑可单测。

#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "core/domain/io/Utf8Path.h"

namespace videoeye {
namespace manifest {

inline std::string Trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

inline std::string ToLower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// 标签名归一化用（HLS 标签按 RFC 应大写，但只做质检的工具不该因为
// 小写标签就把整份清单判成"不是 HLS"——阶段 3 语料 hls_bom_lowercase.m3u8）。
inline std::string ToUpper(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

inline bool StartsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

inline bool Contains(const std::string& s, const std::string& sub) {
    return s.find(sub) != std::string::npos;
}

// 是否网络 URI。只看 "://" 是否出现在第一个 '/' 之前，避免把本地路径误判。
inline bool IsRemoteUri(const std::string& uri) {
    const size_t scheme = uri.find("://");
    if (scheme == std::string::npos)
        return false;
    const size_t slash = uri.find('/');
    return slash == std::string::npos || scheme < slash;
}

// 路径分隔符统一成 '/'，并返回所在目录（不带尾斜杠）。找不到分隔符时返回 "."。
inline std::string DirOf(const std::string& path) {
    std::string p = path;
    for (char& c : p) {
        if (c == '\\')
            c = '/';
    }
    const size_t slash = p.find_last_of('/');
    if (slash == std::string::npos)
        return ".";
    if (slash == 0)
        return "/";
    return p.substr(0, slash);
}

// 把 "a/b/../c" 归一化成 "a/c"（只处理 '.' 与 '..'，够清单里的相对路径用）
inline std::string NormalizePath(std::string path) {
    for (char& c : path) {
        if (c == '\\')
            c = '/';
    }
    const bool absolute = !path.empty() && path[0] == '/';
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < path.size()) {
        const size_t next = path.find('/', i);
        const std::string seg = (next == std::string::npos) ? path.substr(i) : path.substr(i, next - i);
        if (!seg.empty() && seg != ".") {
            if (seg == ".." && !parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else {
                parts.push_back(seg);
            }
        }
        if (next == std::string::npos)
            break;
        i = next + 1;
    }
    std::string out = absolute ? "/" : "";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k)
            out += "/";
        out += parts[k];
    }
    return out.empty() ? "." : out;
}

inline std::string JoinPath(const std::string& dir, const std::string& name) {
    if (name.empty())
        return dir;
    if (!name.empty() && (name[0] == '/' || name[0] == '\\'))
        return NormalizePath(name);
    std::string d = dir;
    for (char& c : d) {
        if (c == '\\')
            c = '/';
    }
    while (!d.empty() && d.back() == '/')
        d.pop_back();
    return NormalizePath(d.empty() ? name : d + "/" + name);
}

// 把清单里的 URI 解析成本地路径。
// 返回空串表示"不是本地文件"（网络 URI 或绝对路径不可用）——第一阶段只处理本地。
inline std::string ResolveLocalUri(const std::string& base_dir, const std::string& uri) {
    if (uri.empty() || IsRemoteUri(uri))
        return std::string();
    return JoinPath(base_dir, uri);
}

inline std::string ExtensionOf(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    const size_t q = path.find('?');
    size_t end = (q == std::string::npos) ? path.size() : q;
    const size_t dot = path.find_last_of('.', end == 0 ? std::string::npos : end - 1);
    if (dot == std::string::npos)
        return std::string();
    if (slash != std::string::npos && dot < slash)
        return std::string();
    return ToLower(path.substr(dot + 1, (end > dot + 1) ? (end - dot - 1) : std::string::npos));
}

// 取文件大小，同时兼作"是否存在"判定。路径按 UTF-8 接收，
// 由 ToNativePath 转成原生路径（Windows 上直接传 std::string 会按 ANSI 代码页解释，
// 中文目录下的清单文件会打不开）。
inline bool FileSizeOf(const std::string& path, int64_t& size_out) {
    size_out = 0;
    if (path.empty())
        return false;
    std::error_code ec;
    const auto size = std::filesystem::file_size(ToNativePath(path), ec);
    if (ec || size > static_cast<std::uintmax_t>(std::numeric_limits<int64_t>::max()))
        return false;
    size_out = static_cast<int64_t>(size);
    return true;
}

// 同一目录批量查分片时复用目录快照，避免逐路径 stat 的放大开销。
// 快照在"同一目录第 32 次查询"后才建立，所以零散查询仍是单次 stat；
// 快照不追踪解析期间的后续变化（一次解析里分片目录被视为静态）。
//
// 以前这里只有 Linux 走快照、其他平台逐路径 stat。Windows 上实测每 5000 个
// 合成分片（SegmentTemplate 展开上限）要多花 ~1.2 s —— 一份 430 字节的清单
// 就能让结构分析卡住 1.4 s，纯属白等（目录没变，查的还是同一批不存在的文件）。
// 快照逻辑本身是 std::filesystem 的可移植实现，因此所有平台统一走它。
class LocalFileSizeCache {
public:
    bool FileSizeOf(const std::string& path, int64_t& size_out, const std::atomic<bool>* cancel = nullptr) {
        size_out = 0;
        if (path.empty() || (cancel != nullptr && cancel->load()))
            return false;
        const auto native_path = ToNativePath(path);
        if (native_path.empty())
            return false;
        std::string dir = ToUtf8String(native_path.parent_path());
        if (dir.empty())
            dir = ".";
        const std::string key = std::move(dir);
        auto found = snapshots_.find(key);
        if (found == snapshots_.end()) {
            if (snapshots_.size() >= kMaxCachedDirectories || cached_files_ >= kMaxCachedFiles)
                return videoeye::manifest::FileSizeOf(path, size_out);
            found = snapshots_.emplace(key, Snapshot{}).first;
        }
        auto& snapshot = found->second;
        if (!snapshot.attempted && ++snapshot.queries < kSnapshotThreshold)
            return videoeye::manifest::FileSizeOf(path, size_out);
        if (!snapshot.loaded) {
            if (!snapshot.attempted) {
                LoadSnapshot(native_path.parent_path(), snapshot, kMaxCachedFiles - cached_files_, cancel);
                cached_files_ += snapshot.files.size();
            }
            return videoeye::manifest::FileSizeOf(path, size_out);
        }
        const std::string name = ToUtf8String(native_path.filename());
        const auto it = snapshot.files.find(name);
        if (it != snapshot.files.end()) {
            size_out = it->second;
            return true;
        }
        for (unsigned char c : name) {
            if (c >= 0x80)
                return videoeye::manifest::FileSizeOf(path, size_out);
        }
        if (snapshot.folded_names.find(AsciiLower(name)) != snapshot.folded_names.end())
            return videoeye::manifest::FileSizeOf(path, size_out);
        return false;
    }

private:
    static constexpr unsigned kSnapshotThreshold = 32;
    static constexpr size_t kMaxCachedDirectories = 64;
    static constexpr size_t kMaxCachedFiles = 100000;
    struct Snapshot {
        unsigned queries = 0;
        bool attempted = false;
        bool loaded = false;
        std::map<std::string, int64_t> files;
        std::map<std::string, std::string> folded_names;
    };

    static std::string AsciiLower(std::string name) {
        for (char& c : name) {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
        return name;
    }

    static bool LoadSnapshot(const std::filesystem::path& dir, Snapshot& snapshot, size_t file_budget,
                             const std::atomic<bool>* cancel) {
        snapshot.attempted = true;
        if (file_budget == 0 || (cancel != nullptr && cancel->load()))
            return false;
        std::error_code dir_ec;
        const std::filesystem::path probe_dir = dir.empty() ? std::filesystem::path(".") : dir;
        // 目录本身不存在（不是"打不开"）：它下面不可能有文件。直接落一份空快照，
        // 后续查询命中"缺失"即可 —— 否则每个分片都要 stat 一次不存在的路径，
        // 5000 个合成分片就是上千次系统调用。
        if (!std::filesystem::is_directory(probe_dir, dir_ec) && !dir_ec) {
            snapshot.files.clear();
            snapshot.folded_names.clear();
            snapshot.loaded = true;
            return true;
        }
        std::error_code ec;
        std::filesystem::directory_iterator it(probe_dir, ec);
        const std::filesystem::directory_iterator end;
        size_t entries = 0;
        while (!ec && it != end) {
            if ((entries & 0xFFu) == 0 && cancel != nullptr && cancel->load()) {
                snapshot.files.clear();
                snapshot.folded_names.clear();
                return false;
            }
            if (++entries > file_budget) {
                snapshot.files.clear();
                snapshot.folded_names.clear();
                return false;
            }
            std::error_code status_ec;
            const bool regular = it->is_regular_file(status_ec);
            if (status_ec) {
                snapshot.files.clear();
                snapshot.folded_names.clear();
                return false;
            }
            if (regular) {
                std::error_code size_ec;
                const auto size = it->file_size(size_ec);
                if (size_ec || size > static_cast<std::uintmax_t>(std::numeric_limits<int64_t>::max())) {
                    snapshot.files.clear();
                    snapshot.folded_names.clear();
                    return false;
                }
                const std::string name = ToUtf8String(it->path().filename());
                const std::string folded = AsciiLower(name);
                snapshot.files.emplace(name, static_cast<int64_t>(size));
                snapshot.folded_names.emplace(std::move(folded), std::move(name));
            }
            it.increment(ec);
        }
        if (ec) {
            snapshot.files.clear();
            snapshot.folded_names.clear();
        }
        snapshot.loaded = !ec;
        return snapshot.loaded;
    }

    std::map<std::string, Snapshot> snapshots_;
    size_t cached_files_ = 0;
};

// 解析 KEY=VALUE 属性串（逗号分隔，值可用双引号包裹，引号内允许逗号）。
// HLS: BANDWIDTH=1280000,RESOLUTION=1920x1080,CODECS="avc1.64001f,mp4a.40.2"
// DASH XML: 同一套，只是分隔符是空白 —— 调用方先按空白切好再传进来。
inline std::map<std::string, std::string> ParseAttributes(const std::string& text, char separator) {
    std::map<std::string, std::string> out;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == separator || text[i] == ' ' || text[i] == '\t'))
            ++i;
        if (i >= text.size())
            break;

        const size_t eq = text.find('=', i);
        if (eq == std::string::npos)
            break;
        std::string key = Trim(text.substr(i, eq - i));
        i = eq + 1;
        if (i >= text.size())
            break;

        std::string value;
        if (text[i] == '"') {
            ++i;
            while (i < text.size() && text[i] != '"')
                value += text[i++];
            if (i < text.size())
                ++i; // 吃掉右引号
        } else {
            while (i < text.size() && text[i] != separator)
                value += text[i++];
            value = Trim(value);
        }
        if (!key.empty())
            out[key] = value;
        // 跳到下一个分隔符之后（引号串后面可能直接跟逗号）
        while (i < text.size() && text[i] != separator)
            ++i;
        if (i < text.size() && text[i] == separator)
            ++i;
    }
    return out;
}

inline std::map<std::string, std::string> ParseHlsAttributes(const std::string& text) {
    return ParseAttributes(text, ',');
}

// XML 标签的属性（空白分隔，值用单引号或双引号）
inline std::map<std::string, std::string> ParseXmlAttributes(const std::string& text) {
    std::map<std::string, std::string> out;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        if (i >= text.size())
            break;
        size_t start = i;
        while (i < text.size() && text[i] != '=' && !std::isspace(static_cast<unsigned char>(text[i])))
            ++i;
        if (i >= text.size() || text[i] != '=')
            continue;
        std::string key = text.substr(start, i - start);
        ++i;
        if (i >= text.size())
            break;
        const char quote = text[i];
        std::string value;
        if (quote == '"' || quote == '\'') {
            ++i;
            while (i < text.size() && text[i] != quote)
                value += text[i++];
            if (i < text.size())
                ++i;
        } else {
            while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])))
                value += text[i++];
        }
        if (!key.empty())
            out[key] = value;
    }
    return out;
}

inline std::string AttrString(const std::map<std::string, std::string>& attrs, const std::string& key) {
    auto it = attrs.find(key);
    return it == attrs.end() ? std::string() : it->second;
}

inline bool AttrBool(const std::map<std::string, std::string>& attrs, const std::string& key,
                     bool default_value = false) {
    auto it = attrs.find(key);
    if (it == attrs.end())
        return default_value;
    const std::string v = ToLower(Trim(it->second));
    return v == "true" || v == "1" || v == "yes";
}

// 支持十进制与 HLS 常见的 0x 十六进制（如 EXT-X-MEDIA-SEQUENCE 不会用，但 KEY 的 IV 会）
inline bool AttrInt64(const std::map<std::string, std::string>& attrs, const std::string& key, int64_t& out) {
    auto it = attrs.find(key);
    if (it == attrs.end())
        return false;
    const std::string v = Trim(it->second);
    if (v.empty())
        return false;
    try {
        size_t pos = 0;
        int base = 10;
        std::string body = v;
        if (body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
            base = 16;
            body = body.substr(2);
        }
        const long long parsed = std::stoll(body, &pos, base);
        if (pos != body.size())
            return false;
        out = static_cast<int64_t>(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

inline int64_t AttrInt64Or(const std::map<std::string, std::string>& attrs, const std::string& key,
                           int64_t default_value) {
    int64_t v = 0;
    return AttrInt64(attrs, key, v) ? v : default_value;
}

inline bool AttrDouble(const std::map<std::string, std::string>& attrs, const std::string& key, double& out) {
    auto it = attrs.find(key);
    if (it == attrs.end())
        return false;
    const std::string v = Trim(it->second);
    if (v.empty())
        return false;
    try {
        size_t pos = 0;
        const double parsed = std::stod(v, &pos);
        if (pos != v.size())
            return false;
        out = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

inline double AttrDoubleOr(const std::map<std::string, std::string>& attrs, const std::string& key,
                           double default_value) {
    double v = 0.0;
    return AttrDouble(attrs, key, v) ? v : default_value;
}

// ISO 8601 时长 -> 秒。DASH 的 mediaPresentationDuration / Period@duration /
// SegmentTimeline 之外的时间都用这个格式：PnYnMnDTnHnMnS，常见形如 PT0H1M30.000S。
inline double ParseIso8601Duration(const std::string& text) {
    if (text.empty() || text[0] != 'P')
        return 0.0;
    double seconds = 0.0;
    size_t i = 1;
    bool in_time = false;
    // 单位倍率：年/月按常用近似（DASH 里几乎不会用）
    double value = 0.0;
    bool has_value = false;
    auto apply = [&](char unit) {
        switch (unit) {
        case 'Y':
            seconds += value * 365.0 * 24.0 * 3600.0;
            break;
        case 'M':
            seconds += value * (in_time ? 60.0 : 30.0 * 24.0 * 3600.0);
            break;
        case 'W':
            seconds += value * 7.0 * 24.0 * 3600.0;
            break;
        case 'D':
            seconds += value * 24.0 * 3600.0;
            break;
        case 'H':
            seconds += value * 3600.0;
            break;
        case 'S':
            seconds += value;
            break;
        default:
            break;
        }
        value = 0.0;
        has_value = false;
    };
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c == 'T') {
            in_time = true;
        } else if ((c >= '0' && c <= '9') || c == '.' || c == ',') {
            if (c == ',') {
                value += 0.0;
            } else {
                if (!has_value) {
                    value = 0.0;
                    has_value = true;
                }
                if (c == '.') {
                    // 小数部分单独累加
                    size_t j = i + 1;
                    double frac = 0.0;
                    double scale = 0.1;
                    while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
                        frac += (text[j] - '0') * scale;
                        scale *= 0.1;
                        ++j;
                    }
                    value += frac;
                    i = j - 1;
                } else {
                    value = value * 10.0 + (c - '0');
                }
            }
        } else {
            apply(c);
        }
    }
    return seconds;
}

// 从 CODECS 串里挑出视频/音频编码四字符码。
// HLS 的 CODECS 可能是 "avc1.64001f,mp4a.40.2"；DASH 的 codecs 可能是
// "avc1.640028" 或 "vp09.00.10.08" 或 "mp4a.40.2"。
inline void SplitCodecs(const std::string& codecs, std::string& video_codec, std::string& audio_codec) {
    video_codec.clear();
    audio_codec.clear();
    size_t i = 0;
    while (i <= codecs.size()) {
        size_t comma = codecs.find(',', i);
        std::string item = (comma == std::string::npos) ? codecs.substr(i) : codecs.substr(i, comma - i);
        item = Trim(item);
        if (!item.empty()) {
            // 去掉 ".profile" 之类的后缀，只留四字符码
            const size_t dot = item.find('.');
            const std::string fourcc = ToLower((dot == std::string::npos) ? item : item.substr(0, dot));
            const bool is_audio =
                StartsWith(fourcc, "mp4a") || StartsWith(fourcc, "ac-3") || StartsWith(fourcc, "ec-3") ||
                StartsWith(fourcc, "ac-4") || StartsWith(fourcc, "opus") || StartsWith(fourcc, "alac") ||
                StartsWith(fourcc, "flac") || StartsWith(fourcc, "dtsc") || StartsWith(fourcc, "mlpa");
            if (is_audio) {
                if (audio_codec.empty())
                    audio_codec = fourcc;
            } else if (video_codec.empty()) {
                video_codec = fourcc;
            }
        }
        if (comma == std::string::npos)
            break;
        i = comma + 1;
    }
}

} // namespace manifest
} // namespace videoeye
