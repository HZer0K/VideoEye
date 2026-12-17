# ============================================================
# repair: 视频修复（诊断 / 规划 / 执行 / 验证）
#
# 只依赖 domain（值类型）、media（ISOBMFF 解析）、ffmpeg_io（打开/读取超时）与
# FFmpeg 动态库；报告由 core/reporting 单独导出，所以 repair 不链报告层。
# ============================================================
file(GLOB_RECURSE REPAIR_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeRepair ${REPAIR_SOURCES})
# 切片 J 之前公共头只出现 domain 值类型与 std::，FFmpeg 挂 PRIVATE 即可。
# 现在 `RepairTranscodeFidelity.h` 是 S08 的可测探测头，直接在头里 include
# libav* —— 静态库的 PRIVATE 依赖只传 link、不传 include 目录，外部目标
# （含测试）include 它会撞墙。因此 FFmpeg 三件套挂 PUBLIC（行为中性：现有
# 消费者本就自带这些运行库，只是补上头文件与编译定义）。
# media / ffmpeg_io / codec 仍挂 PRIVATE：公共头里没有它们的类型。
# 报告不在这一层生成 —— repair 不认识 reporting，由表现层单独调用导出器。
target_link_libraries(VideoEyeRepair
    PUBLIC VideoEyeDomain
           FFmpeg::avcodec
           FFmpeg::avformat
           FFmpeg::avutil
           # 切片 V：音频重编码链要用 swr_convert 把解码出的帧重采样到编码器
           # 要求的采样率 / 声道 / 样本格式。挂在 PUBLIC 是因为 repair 的调用方
           # 也会链到这个静态库，PRIVATE 会漏符号（实测 LNK2019 swr_init）。
           FFmpeg::swresample
    PRIVATE VideoEyeMedia
            VideoEyeInfrastructure
            VideoEyeFfmpegIo
            # 切片 E：显示顺序要逐帧实测 POC，复用 core/analysis/codec 的追踪器。
            # 只挂 PRIVATE —— 修复层公共头里没有任何 POC / codec 类型，
            # 调用方链 repair 不会被迫拿到 codec 的 include 目录。
            VideoEyeCodec
)
