# ============================================================
# ffmpegtools: 原生 ffmpeg 命令行工作台
# ============================================================
file(GLOB_RECURSE FFMPEGTOOL_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeFfmpegTools ${FFMPEGTOOL_SOURCES})
# Qt6::Core 挂 PUBLIC（2026-10-07 由 audit_link_visibility 定位后修正）: core/ffmpeg 的
# 公共头本身就用 Qt 类型 —— FfmpegToolLocator.h / FfmpegCommandCatalog.h /
# FfmpegCommandParser.h / FfmpegCommandExplainer.h 里是 QString / QStringList，
# FfmpegProcessRunner.h 还有 QObject / QProcess。挂 PRIVATE 只把依赖藏在库内部，
# 外部目标 include 这些头时拿不到 Qt 的 include 目录与编译定义。
target_link_libraries(VideoEyeFfmpegTools
    PUBLIC Qt6::Core
    PRIVATE VideoEyeInfrastructure
)
