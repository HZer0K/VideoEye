# ============================================================
# playback: 播放会话 / 解码 / 抽帧 / 可视化
# ============================================================
file(GLOB_RECURSE PLAYBACK_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyePlayback ${PLAYBACK_SOURCES})
# MediaPlayer::StartMediaExport 直接用 exporter::MediaExporter，这条边一直存在，
# 只是以前大家都链 VideoEyeCore 所以看不出来。
# 同理：MediaPlayer.h / PlaybackSession.h 里有 AVFormatContext* 与 QImage。
target_link_libraries(VideoEyePlayback
    PUBLIC VideoEyeDomain
           FFmpeg::avcodec
           FFmpeg::avformat
           FFmpeg::avutil
           FFmpeg::swscale
           FFmpeg::swresample
           Qt6::Core
           Qt6::Gui
           # PUBLIC: MediaPlayer.h 里直接持有 ffmpeg_io::AvInterruptState 成员
           # （打开/探测阶段的中断状态，生命周期必须覆盖上下文 —— 见该成员注释）
           VideoEyeFfmpegIo
           # PUBLIC(不是 PRIVATE): VideoEyePlayback 的**公共头**直接 include 了
           # core/qt/QtWorkerOwner.h —— MediaPlayer.h / ExportController.h 都把它当作
           # 成员类型使用。任何 include 这两个头的目标都必须拿到 VideoEyeQtAdapters 的
           # include 目录与编译定义；PRIVATE 只会把这条边藏进静态库内部，外部目标要么
           # 编译不过、要么白拿 Qt 的 include/宏。评审 P2-8 点名的正是这条"声明成
           # PRIVATE 但公共头依赖它"的不一致。
           # （它是**头文件依赖**才必须 PUBLIC；Analysis/Exporter/Infrastructure 只出现在
           #   实现里，保持 PRIVATE，别顺手一起放大出去。）
           VideoEyeQtAdapters
    PRIVATE VideoEyeAnalysis
            VideoEyeExporter
            VideoEyeInfrastructure
            # OpenController.cpp 的 DiagnoseUnopenableFile 直接用 core/media/probe/FileProbe.h。
            # 以前靠 VideoEyeAnalysis 的 PUBLIC 边间接拿到，属于"能编过但没声明"的隐式依赖。
            VideoEyeMedia
)
if(WIN32)
    # WASAPI: CoCreateInstance 在 ole32
    # D3D11 视频转换(D3D11VideoConverter): 硬解帧在显存里直接 NV12 -> BGRA
    target_link_libraries(VideoEyePlayback PRIVATE ole32 d3d11 dxgi)
elseif(APPLE)
    find_library(AUDIOTOOLBOX_FRAMEWORK AudioToolbox)
    if(AUDIOTOOLBOX_FRAMEWORK)
        target_link_libraries(VideoEyePlayback PRIVATE ${AUDIOTOOLBOX_FRAMEWORK})
    endif()
else()
    # ALSA 走 dlopen，只需 libdl
    target_link_libraries(VideoEyePlayback PRIVATE ${CMAKE_DL_LIBS})
endif()
