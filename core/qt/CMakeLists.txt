# ============================================================
# qt adapters: 把不带 QObject 的执行引擎接进 Qt 信号/线程（core/qt/）
# ============================================================
file(GLOB_RECURSE QTADAPTER_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeQtAdapters ${QTADAPTER_SOURCES})
# Qt6::Core 挂 PUBLIC: core/qt 的公共头就是 Qt 类型（QtWorkerOwner.h 的 QObject /
# QThread、QtAnalysisController.h 的 QObject / QString、DomainMetatypes.h 的
# QMetaType），PRIVATE 会把这条边藏进静态库内部 —— P2-8 时外部目标
# （VideoEyePlayback）include 这些头拿不到 Qt 的 include 目录，与“公共头依赖必须
# 从 PUBLIC 边透出”是同一条规则（scripts/audit_link_visibility.py 守）。
target_link_libraries(VideoEyeQtAdapters
    PUBLIC VideoEyeDomain
           Qt6::Core
    PRIVATE VideoEyeAnalysis
            VideoEyeInfrastructure
            # RepairController 把 VideoEyeRepair 的引擎接进 TaskManager。
            VideoEyeRepair
)
