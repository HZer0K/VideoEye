# ============================================================
# media: 容器与码流的字节级解析
# ============================================================
file(GLOB_RECURSE MEDIA_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeMedia ${MEDIA_SOURCES})
target_link_libraries(VideoEyeMedia
    PUBLIC VideoEyeDomain
    PRIVATE VideoEyeInfrastructure
)
