# ============================================================
# domain: 结果类型 / 值对象，谁都能用，自己不依赖任何人
# ============================================================
file(GLOB_RECURSE DOMAIN_SOURCES CONFIGURE_DEPENDS "*.cpp" "*.h")

videoeye_add_module(VideoEyeDomain ${DOMAIN_SOURCES})
# domain 层零 Qt、零 FFmpeg：全部模型字段都是 std:: 容器（vector/map/string/optional），
# 编译期不拉 Qt6::Core，任何上层想只依赖 domain 就能编译（测试、命令行工具等）。
# Qt 类型与 domain 之间的转换统一收在 core/qt/ 与各生产侧的显式 toStdString() / fromStdString()。
# Q_DECLARE_METATYPE 之类的 Qt 反射需求集中在 core/qt/DomainMetatypes.h。
