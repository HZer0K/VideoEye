# ============================================================
# analysis 层：码流 / 容器 / 流媒体 / 纯 C++ 分析器 / 编排
#
# 这一层拆成 4 个 target（顺序 = 依赖方向）：
#   codec            码流参数集 / slice / SEI 解析
#   analysis-package 容器 / 流媒体解析器（不含需要 FFmpeg 的分发器）
#   analysis-quality 三个不碰 FFmpeg 的分析器
#   analysis         其余分析器与 orchestration（含 ContainerStructureAnalyzer 分发器）
#
# 拆分的直接收益：解析器单测与纯分析器单测可以只链叶子库，不必为了一次单测
# 把整层 analysis 与 FFmpeg 拖进编译/链接闭包。
# ============================================================

file(GLOB_RECURSE ANALYSIS_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

# --- codec: 码流参数集 / slice / SEI 解析（analysis 的叶子层）---
# 与 media 的关系: media 解容器字节，codec 解容器里/裸流里的编码层语法。
file(GLOB_RECURSE CODEC_SOURCES CONFIGURE_DEPENDS "codec/*.cpp" "codec/*.h")
list(FILTER ANALYSIS_SOURCES EXCLUDE REGEX "codec/")

# --- analysis-package: 容器 / 流媒体解析器（analysis 的叶子层）---
# 这一层不 include 任何 FFmpeg 或 Qt 头：解析器只读文件字节、产出 domain 结果类型。
# ContainerStructureAnalyzer（分发器，自己 include libavformat）与 FormatDetector
# 仍留在 VideoEyeAnalysis：前者需要 FFmpeg，后者只有一份、不值得为它拆目录。
file(GLOB_RECURSE ANALYSIS_PACKAGE_SOURCES CONFIGURE_DEPENDS
    "container/*.cpp" "container/*.h"
    "streaming/*.cpp" "streaming/*.h")
list(FILTER ANALYSIS_PACKAGE_SOURCES EXCLUDE REGEX "ContainerStructureAnalyzer\\.")
list(FILTER ANALYSIS_SOURCES EXCLUDE REGEX "(container|streaming)/")

# --- analysis-quality: 三个不碰 FFmpeg 的分析器（analysis 的叶子层）---
# AudioQcAnalyzer / BitrateGopAnalyzer / VisualDefectAnalyzer 只 include domain 结果
# 类型、infrastructure 的 Logger 与 analysis 的 header-only 文本工具，没有任何 libav 调用。
file(GLOB_RECURSE ANALYSIS_QUALITY_SOURCES CONFIGURE_DEPENDS
    "quality/AudioQcAnalyzer.cpp" "quality/AudioQcAnalyzer.h"
    "quality/BitrateGopAnalyzer.cpp" "quality/BitrateGopAnalyzer.h"
    "quality/VisualDefectAnalyzer.cpp" "quality/VisualDefectAnalyzer.h")
list(FILTER ANALYSIS_SOURCES EXCLUDE
    REGEX "quality/(AudioQcAnalyzer|BitrateGopAnalyzer|VisualDefectAnalyzer)\\.")

# 分发器仍在 analysis 层：从上面那次目录级排除里单独取回来。
file(GLOB_RECURSE ANALYSIS_DISPATCH_SOURCES CONFIGURE_DEPENDS
    "container/ContainerStructureAnalyzer.cpp"
    "container/ContainerStructureAnalyzer.h")
list(APPEND ANALYSIS_SOURCES ${ANALYSIS_DISPATCH_SOURCES})

# --- codec target ---
# 这一层只用 FFmpeg 的 AVCodecID 枚举做分派（头文件级依赖），不调用任何 avcodec
# 函数 —— 所以 FFmpeg 只挂 PRIVATE，链它的测试不会被迫链接 FFmpeg 运行库。
videoeye_add_module(VideoEyeCodec ${CODEC_SOURCES})
target_link_libraries(VideoEyeCodec
    PUBLIC VideoEyeDomain
           VideoEyeMedia
    PRIVATE VideoEyeInfrastructure
            FFmpeg::avcodec
)

# --- analysis-package target ---
videoeye_add_module(VideoEyeAnalysisPackage ${ANALYSIS_PACKAGE_SOURCES})
target_link_libraries(VideoEyeAnalysisPackage
    PUBLIC VideoEyeDomain
           # EbmlAnalyzer.h 的公共接口带着 core/media/detail/ParserLimits.h。
           VideoEyeMedia
    PRIVATE VideoEyeInfrastructure
)

# --- analysis-quality target ---
videoeye_add_module(VideoEyeAnalysisQuality ${ANALYSIS_QUALITY_SOURCES})
target_link_libraries(VideoEyeAnalysisQuality
    PUBLIC VideoEyeDomain
    PRIVATE VideoEyeInfrastructure
)

# --- analysis: 各分析器与 orchestration ---
videoeye_add_module(VideoEyeAnalysis ${ANALYSIS_SOURCES})
# FFmpeg 与 Qt 挂 PUBLIC 而不是 PRIVATE: 这一层有多个公共头文件直接 include libav*
# （stream/StreamAnalyzer.h、container/ContainerStructureAnalyzer.h、
#   quality/QualityAnalyzer.h、quality/MacroblockAnalyzer.h），任何 include 它们的人
# 都必须拿到 FFmpeg 的 include 目录，而静态库的 PRIVATE 依赖只传 link、不传目录。
# 同理 VideoEyeMedia 也是 PUBLIC: codec/BitstreamAnalyzer.h 的公开接口带着
# utils::ExtradataFormat（AnalyzeWithFormat），成员也是 utils::NalUnit / ObuUnit，
# 头文件本身就要求调用方能看见 core/media/codec/ExtradataTypes.h。
# 想要降级成 PRIVATE，得先把这些 media 类型从该头文件里挪走（转 domain 或 pimpl）。
target_link_libraries(VideoEyeAnalysis
    PUBLIC VideoEyeDomain
           VideoEyeMedia
           # 分析编排的内部头（orchestration/detail/AnalysisPipeline.h）直接持有 codec 层的解析器
           # ParameterSetTracker / VideoEsInspector / InBandParameterSets），
           # 所以这条边必须是 PUBLIC。
           VideoEyeCodec
           FFmpeg::avcodec
           FFmpeg::avformat
           FFmpeg::avutil
           FFmpeg::swscale
           FFmpeg::swresample
        # 这里已经完全不挂 Qt 了（Gui 更早摘掉，Core 于 analysis 去 Qt 时摘掉）：
        # core/analysis 的公开头文件现在只吐 std::string / std::vector / 结果类型，
        # 一层 Qt 符号都不漏，所以谁链 VideoEyeAnalysis 都不该白拿 Qt 的 include 目录
        # 和编译期宏（UNICODE / _UNICODE 等）。
        #
        # 想要 Qt 的调用方必须自己显式链(Qt6::Core / Qt6::Widgets)—— 别再从 analysis
        # 白拿。这一条现在是 scripts/audit_qt_analysis_border.py 守着的：
        # core/analysis 里再出现任何 Qt 名字就算违规，审计与编译双重拦下。
    PRIVATE VideoEyeInfrastructure
            # 容器 / 流媒体解析器与 FormatDetector 已下沉到叶子库；analysis 的编排
            # 只在 .cpp 里调用它们（公共头不 include），所以这条边保持 PRIVATE。
            VideoEyeAnalysisPackage
            # 三个 FFmpeg-free 分析器（音频 QC / 码率 GOP / 视觉缺陷）
            VideoEyeAnalysisQuality
            # 分析器的打开/探测阶段装 FFmpeg 中断回调（core/ffmpeg_io）
            VideoEyeFfmpegIo
)
