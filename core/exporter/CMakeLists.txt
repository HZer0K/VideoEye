# ============================================================
# exporter: 转码 / remux 导出
# ============================================================
file(GLOB_RECURSE EXPORTER_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeExporter ${EXPORTER_SOURCES})
target_link_libraries(VideoEyeExporter
    PUBLIC VideoEyeDomain
           FFmpeg::avcodec
           FFmpeg::avformat
           FFmpeg::avutil
           FFmpeg::swscale
           FFmpeg::swresample
           Qt6::Core
    PRIVATE VideoEyeInfrastructure
            # 导出的取消必须能打断 avformat_open_input / av_read_frame（core/ffmpeg_io）
            VideoEyeFfmpegIo
)
