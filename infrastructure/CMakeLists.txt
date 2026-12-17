# ============================================================
# infrastructure: 配置 / JSON / 日志 / 后台任务
#
# 由根 CMakeLists.txt 的 add_subdirectory(infrastructure) 进入。
# 本文件只维护这一个 target —— 源清单、依赖边与 PUBLIC/PRIVATE 归属与原根文件一致。
# ============================================================
file(GLOB_RECURSE INFRA_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeInfrastructure ${INFRA_SOURCES})
target_link_libraries(VideoEyeInfrastructure PUBLIC Threads::Threads)
