# 视觉 QC 阈值标定探针（离线），只在 VIDEOEYE_BUILD_VISUAL_QC_PROBE=ON 时构建。
#
# 与 media_corpus_validate / analysis_benchmark 同一定位：需要外部语料树与大量机器时间。
# 这里只链 VideoEyeQc（PUBLIC 带出 QcRules / Domain，PRIVATE 带出 Analysis / FFmpeg），
# 不链 Qt —— core/qc 本身没有 Qt 符号。
add_executable(visual_qc_probe main.cpp)

target_link_libraries(visual_qc_probe
    PRIVATE VideoEyeQc
)

# Windows 的 FFmpeg DLL 只按"与可执行文件同目录"查找，统一落到 bin。
set_target_properties(visual_qc_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
