# ============================================================
# ffmpeg_io: FFmpeg 阻塞 IO 的中断/超时（叶子模块）
#
# 只依赖 FFmpeg 公共头，不 include 任何 core/ 层 —— 因此 analysis / playback /
# exporter 三条链路都能安全地依赖它，不用把“取消能不能及时生效”各写一遍
# （以前它住在 analysis 里，导出层够不着，于是导出的取消在网络输入下完全失效）。
# ============================================================
file(GLOB_RECURSE FFMPEG_IO_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeFfmpegIo ${FFMPEG_IO_SOURCES})
target_link_libraries(VideoEyeFfmpegIo
    PUBLIC FFmpeg::avformat
           FFmpeg::avutil
)
