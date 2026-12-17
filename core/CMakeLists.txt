# ============================================================
# core 层：按依赖方向依次进入各子目录
#
# 顺序不是排版偏好：target_link_libraries 里引用的模块尽量先定义，
# 阅读时能顺着本文件从上到下还原整张依赖图。
#
#   domain → ffmpeg_io / media → analysis（含 codec / package / quality）
#          → exporter / repair / qt → player → qc → reporting / ffmpeg
#
# 与根文件的分工：全局配置（告警 / PCH / 依赖探测 / 部署 / 安装 / 打包）留在根，
# 这里只负责“这一层有哪些 target、按什么顺序装配”。
# ============================================================
add_subdirectory(domain)
add_subdirectory(ffmpeg_io)
add_subdirectory(media)
add_subdirectory(analysis)
add_subdirectory(exporter)
add_subdirectory(repair)
add_subdirectory(qt)
add_subdirectory(player)
add_subdirectory(qc)
add_subdirectory(reporting)
add_subdirectory(ffmpeg)
