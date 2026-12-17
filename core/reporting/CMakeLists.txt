# ============================================================
# reporting: 报告导出（JSON / CSV / HTML / PDF / TXT）
#
# 现在只吃纯结果类型：QC 报告走 QcExportBundle，流统计快照走
# model::StreamStats（已从 StreamAnalyzer.h 下放到 domain）。因此这一层不需要
# FFmpeg 的头文件 —— 上一次它挂 FFmpeg，是因为老的 ReportExporter 签名里带着
# analyzer::StreamStats，而 StreamAnalyzer.h 真的 include 了 libav*。
# ============================================================
file(GLOB_RECURSE REPORTING_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeReporting ${REPORTING_SOURCES})
target_link_libraries(VideoEyeReporting
    PUBLIC VideoEyeDomain
    # 只链规则层：导出器需要 BatchQcRun / 汇总计数，它们在 QcRules 里；
    # 执行器（VideoEyeQc）会经 VideoEyeAnalysis 把 FFmpeg 带进链接闭包。
    PRIVATE VideoEyeQcRules
            VideoEyeInfrastructure
)
