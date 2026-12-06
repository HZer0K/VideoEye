#pragma once

#include "core/domain/model/ContainerStructureInfo.h"
#include <string>
#include <vector>

namespace videoeye {

/// 容器格式检测器
/// 通过文件魔数 (magic bytes) 和扩展名检测容器格式
class FormatDetector {
public:
    /// 通过读取文件头部魔数检测容器格式
    static model::ContainerFormat DetectByMagic(const std::string& file_path);

    /// 通过文件扩展名推断容器格式 (回退方案)
    static model::ContainerFormat DetectByExtension(const std::string& file_path);

    /// 综合检测: 先魔数, 后扩展名
    static model::ContainerFormat Detect(const std::string& file_path);

    /// 获取格式的可读名称
    static std::string FormatName(model::ContainerFormat fmt);

    /// 获取格式的标签页标题
    static std::string FormatTitle(model::ContainerFormat fmt);

    // ---- 扩展名清单（单一事实源）----
    //
    // 这三张表都从 FormatDetector.cpp 里那张 `扩展名 -> 格式` 表派生，和
    // DetectByExtension 用的是同一份数据。以前 UI 的「打开文件」过滤器另抄了一份
    // 手写清单（只有 mp4/avi/mkv/flv/ts），于是 mov / m2ts / wmv / ogg / mpg / mxf
    // 这些早就能解析的格式在对话框里根本看不见 —— 功能做了但用户以为不支持。
    // 新增格式请只改那张表，别在 UI 里再写一份。

    /// 已登记的媒体与清单扩展名，含走 FFmpeg 通用解析的格式（无点、小写、无重复）
    static const std::vector<std::string>& SupportedExtensions();

    /// 音视频、图片与裸流扩展名（不含 HLS/DASH 清单）
    static const std::vector<std::string>& MediaExtensions();

    /// 流媒体清单扩展名（m3u8/m3u/mpd）
    static const std::vector<std::string>& ManifestExtensions();

    /// 纯音频编码扩展名（无点、小写）。
    ///
    /// 只列**没有专用容器解析器**的格式：它们在解析层走 FFmpeg 通用路径，
    /// 所以不进 `扩展名 -> 容器格式` 表；但用户显然认为它们是"媒体文件"，
    /// 「打开媒体文件」对话框的过滤器不能漏（否则得切到"所有文件"才能选，
    /// 效果等同于"不支持"）。
    ///
    /// 反例：wav / flac / mp3 / aiff / caf 已有 AudioStructureAnalyzer 结构解析，
    /// 登记在 ExtensionTable() 里，走 MediaExtensions() —— 不要再抄进这里。
    static const std::vector<std::string>& AudioExtensions();

    /// 纯文本字幕文件扩展名（无点、小写）。
    ///
    /// 与 AudioExtensions() 同一类：没有专用容器解析器（走 FFmpeg 通用解复用 +
    /// SubtitleAnalyzer 的整文件重解析），所以不进 `扩展名 -> 容器格式` 表 ——
    /// 进了会让 container.extension_mismatch 这类按容器名对账的规则对字幕文件
    /// 误报。但「打开媒体文件」对话框必须能看见它们，否则等同不支持。
    static const std::vector<std::string>& SubtitleExtensions();
};

} // namespace videoeye
