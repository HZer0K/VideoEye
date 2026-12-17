#pragma once

// SubtitleAnalyzer 拆分后的跨编译单元共享声明。
//
// 拆分原因：SubtitleAnalyzer.cpp 原本 2266 行 / 99KB，纯文本解析、内嵌 CC 提取、
// 图形字幕段头解析与主分派全挤在一个 TU 里 —— 改一条 SRT 解析规则也要重编整份
// Finish。现在按职责拆成：
//   * SubtitleAnalyzer.cpp        流登记 / 逐包分派 / 收尾校验（主流程）
//   * SubtitleAnalyzerText.cpp    纯文本解析（SRT / ASS-SSA / WebVTT / MicroDVD）与 cue 校验
//   * SubtitleAnalyzerCaption.cpp 视频内嵌 A53 隐藏字幕提取（MPEG-2 user_data / SEI / AV1 T.35）
//   * SubtitleAnalyzerGraphic.cpp 图形字幕段头解析（PGS / DVB）
//
// 行为保持不变 —— 拆分只搬代码，不碰判定、时序与文案。
// 声明放在 detail 命名空间，只在本层四个 TU 之间可见，不进入对外 API。

#include <string>

#include "core/domain/model/SubtitleCueInfo.h"

struct AVCodecParameters;

namespace videoeye {
namespace diagnostics {
namespace detail {

// 文本展示与标签剥离：主流程（FFmpeg 解码器产出的 ASS 行 / 内嵌 CC）与纯文本解析
// 共用同一份实现，避免两条路径的"可见文本"口径分叉。
std::string Trim(const std::string& in);
std::string FlattenText(const std::string& in);
std::string StripAngleTags(const std::string& in);

// 有原生整包解析器、不依赖 FFmpeg 解码器的格式
bool IsNativelyParsedFormat(model::SubtitleFormat format);

// und / mul / zxx 等"没有确定的单一语言"的写法（与空串同样按缺失处理）
bool IsUnspecifiedLanguage(const std::string& language);

// MP4/MKV 的 AVC/HEVC 是长度前缀存储，前缀宽度写在 avcC / hvcC 的 lengthSizeMinusOne
int NalLengthPrefixBytes(const AVCodecParameters* par);

} // namespace detail
} // namespace diagnostics
} // namespace videoeye
