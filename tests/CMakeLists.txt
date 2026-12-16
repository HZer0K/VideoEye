# ============================================================
# VideoEye 单元测试配置
#
# 启用方式（两者等价，preset 是推荐入口）:
#   cmake --preset win-test-debug      # Windows (vcpkg feature "tests" 会装上 gtest)
#   cmake --preset linux-test-debug    # Linux / macOS（用系统 gtest）
#   cmake -B build/test-debug -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug  # 手配
# 运行: ctest --preset <同名 preset>
#
# GoogleTest 默认要求本地已有（vcpkg 或系统包）。联网兜底必须显式开:
#   -DVIDEOEYE_FETCH_GTEST=ON
# 这么设计是为了让"本机装了 gtest / 没装 gtest"两种环境行为一致 —— 以前
# find_package(GTest QUIET) 失败就直接 FetchContent 下载，CI 离线时会变成
# 一个毫无征兆的漫长等待。
# ============================================================

# 守卫: unit/ 下没有测试源时跳过（避免 configure 因缺源文件失败）
file(GLOB TEST_UNIT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/unit/*.cpp")
if(NOT TEST_UNIT_SOURCES)
    message(STATUS "tests/unit/*.cpp 未找到, 跳过测试构建")
    return()
endif()

option(VIDEOEYE_FETCH_GTEST "本地找不到 GoogleTest 时联网下载 (FetchContent)" OFF)

find_package(GTest CONFIG QUIET)
if(NOT GTest_FOUND)
    if(VIDEOEYE_FETCH_GTEST)
        include(FetchContent)
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.15.2
        )
        # 禁止 GoogleTest 覆盖编译器标志（MSVC 下尤其重要）
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    else()
        message(FATAL_ERROR
            "未找到本地 GoogleTest，且未开启 VIDEOEYE_FETCH_GTEST。请任选其一:\n"
            "  * Windows: cmake --preset win-test-debug  (preset 自带 VCPKG_MANIFEST_FEATURES=tests)\n"
            "             或先跑 scripts/run-vcpkg-install.ps1 -Config debug -Feature tests\n"
            "  * Linux:   sudo apt install -y libgtest-dev\n"
            "  * macOS:   brew install googletest\n"
            "  * 离线兜底: cmake -DBUILD_TESTING=ON -DVIDEOEYE_FETCH_GTEST=ON ...\n")
    endif()
endif()

enable_testing()

# ============================================================
# Windows: 找到 gtest 运行时 DLL
#
# vcpkg 的 x64-windows gtest 是动态库，而 GTest::gtest_main 链接的是
# manual-link/ 下的 .lib —— CMake 不知道运行时还需要 gtest.dll / gtest_main.dll，
# 不会自动拷到测试可执行文件旁边。结果就是 ctest 一启动全部报
# 0xc0000135 (STATUS_DLL_NOT_FOUND)，一个和代码毫无关系的错。
# ============================================================
set(VIDEOEYE_GTEST_DLLS "")
if(WIN32)
    # 探测策略: 先看 imported target 有没有直接给出 DLL, 没有再从导入库
    # <root>/lib/gtest.lib 推出同级 bin/, 最后兜底扫 CMAKE_PREFIX_PATH。
    set(_gtest_dll_dirs "")
    set(_gtest_lib_file "")
    foreach(_mod gtest gtest_main)
        if(TARGET GTest::${_mod})
            get_target_property(_loc GTest::${_mod} IMPORTED_LOCATION)
            if(_loc)
                get_filename_component(_ext "${_loc}" EXT)
                if(_ext STREQUAL ".dll")
                    get_filename_component(_dir "${_loc}" DIRECTORY)
                    list(APPEND _gtest_dll_dirs "${_dir}")
                else()
                    set(_gtest_lib_file "${_loc}")
                endif()
            endif()
        endif()
    endforeach()

    if(_gtest_lib_file)
        get_filename_component(_lib_dir "${_gtest_lib_file}" DIRECTORY)
        get_filename_component(_root "${_lib_dir}" DIRECTORY)
        foreach(_candidate "${_root}/bin" "${_lib_dir}")
            if(EXISTS "${_candidate}/gtest.dll" OR EXISTS "${_candidate}/gtest_main.dll")
                list(APPEND _gtest_dll_dirs "${_candidate}")
                break()
            endif()
        endforeach()
    endif()
    if(NOT _gtest_dll_dirs)
        foreach(_prefix IN LISTS CMAKE_PREFIX_PATH)
            if(EXISTS "${_prefix}/bin/gtest.dll" OR EXISTS "${_prefix}/bin/gtest_main.dll")
                list(APPEND _gtest_dll_dirs "${_prefix}/bin")
            endif()
        endforeach()
    endif()
    list(REMOVE_DUPLICATES _gtest_dll_dirs)

    foreach(_dir IN LISTS _gtest_dll_dirs)
        foreach(_mod gtest gtest_main)
            if(EXISTS "${_dir}/${_mod}.dll")
                list(APPEND VIDEOEYE_GTEST_DLLS "${_dir}/${_mod}.dll")
            endif()
        endforeach()
    endforeach()
    if(VIDEOEYE_GTEST_DLLS)
        list(REMOVE_DUPLICATES VIDEOEYE_GTEST_DLLS)
        message(STATUS "gtest runtime: ${VIDEOEYE_GTEST_DLLS}")
    else()
        message(STATUS "未找到 gtest 运行时 DLL（若是静态版 gtest 则无需处理）")
    endif()
endif()

# ============================================================
# 架构规则本身也进 ctest
#
# 以前 check_layering.py 只挂在 pre-commit 和 CI 的 lint job 里 —— 本地 ctest 里
# 看不到；而它又有过「打印 [!] 却 return 0」的历史（那等于门是白装的，2026-10-05 修）。
# 放进 ctest 之后规则有了能被机器盯住的落点，两个用例都是秒级。
#
# 这两条不是 gtest 可执行文件，走不了 videoeye_add_test()（那个固定链 GTest::gtest_main），
# 所以直接 add_test 调 python。
find_program(VIDEOEYE_PYTHON_EXE NAMES python3 python py)
if(VIDEOEYE_PYTHON_EXE)
    # 这些脚本大多用「VIDEOEYE_ROOT 或者当前目录」当仓库根，而 add_test 的默认工作
    # 目录是二进制目录（build/test-release/tests）—— 不加 WORKING_DIRECTORY 的话
    # ROOT 会落在 build 里，os.walk 扫到一个不存在的 core/，于是「一个依赖都没查到」
    # 直接被当成「没有跨层反向依赖」放行。这是假绿，不是通过。
    # 改成把工作目录钉在源码根，与 pre-commit / CI 跑脚本时的目录一致。
    #
    # 用法：
    #     ctest -R LayeringRulesTests --preset <本机 test preset>
    # preset 名见 `cmake --list-presets`（本机文件可能叫 test-release，
    # 也可能叫 win-test-release-local，build.bat 会自动探测，别写死）。
    add_test(NAME LayeringRulesTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/check_layering.py)
    # 光看退出码不够：check_layering.py 有「打印了 [!] 却 return 0」的前科，
    # 再加一道输出断言，逼它必须真的打印放行文案才算过。
    set_tests_properties(LayeringRulesTests PROPERTIES
        PASS_REGULAR_EXPRESSION "没有跨层反向依赖")
    add_test(NAME LayeringSelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_check_layering.py)
    # analysis 层不许沾 Qt。查的是比 check_layering 更粗也更该管的一件事：
    # Qt 类型在 core/analysis 内部的使用（QString / QByteArray / QFile / QDataStream /
    # QMap ...）。check_layering 看不见它们，因为那层的 Qt include 全写成尖括号
    # #include <QString>（相对仓库根的引号形式检查会漏掉），而 audit_qt_domain_border
    # 只管"Qt 有没有落进 domain 的 std::string 字段"，是字段级、不是文件级。
    add_test(NAME QtAnalysisBorderTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/audit_qt_analysis_border.py)
    add_test(NAME QtAnalysisBorderSelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_audit_qt_analysis_border.py)
    # 命名空间跟不跟目录走（2026-10-05 清完 analyzer / utils 之后立的门）。
    # 三条规则：不许再声明 namespace analyzer / utils、不许写回 analyzer:: 或 utils::
    # 形式的引用、videoeye 下的具名子命名空间必须与所在文件路径的上级目录同名。
    # 最后一条会顺带抓出新冒出来的偏差 —— 只有登记进 KNOWN_DEVIATIONS 的才放行。
    add_test(NAME NamespaceLayoutTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/audit_namespace_layout.py)
    add_test(NAME NamespaceLayoutSelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_audit_namespace_layout.py)
    # 链接可见性（2026-10-07 立的门）: 公共头闭包需要的 Qt / FFmpeg 依赖必须由该
    # target 的 PUBLIC 链接闭包提供 —— 挂错成 PRIVATE 时模块内部照样编译（include
    # 目录是仓库根），只有外部目标 include 它才会炸（P2-8 的 Playback -> QtAdapters）。
    # 立门时顺带修掉了三处历史不一致（FfmpegTools / QtAdapters / ReportingPanel）。
    add_test(NAME LinkVisibilityTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/audit_link_visibility.py)
    add_test(NAME LinkVisibilitySelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_audit_link_visibility.py)
    # Qt 类型不许从生产侧直接落进 domain 的 std::string 字段（字段级污染）。
    # 与 check_layering（include 方向）、audit_qt_analysis_border（analysis 层整体
    # 不许沾 Qt）查的都不是同一件事。CI 的 layering job 一直在跑它，
    # 本地 ctest 以前看不见 —— 2026-10-07 补注册，消掉「CI 红、本地绿」的落差。
    add_test(NAME QtDomainBorderTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/audit_qt_domain_border.py)
    add_test(NAME QtDomainBorderSelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_audit_qt_domain_border.py)
    # 阶段 3.1: 异常语料与生成脚本的一致性校验。
    # tests/corpus/ 里的每个畸形样本都由 generate_corpus.py 逐字节构造（这样做是为了让
    # "改坏了哪个字段"在 review 里可读）。--check 逐文件对比磁盘字节与脚本产物，
    # 改了脚本忘了重新生成时这条直接红，避免语料悄悄与脚本脱节。
    # 脚本用自身路径定位 corpus 目录，不依赖 WORKING_DIRECTORY / VIDEOEYE_ROOT。
    add_test(NAME CorpusGeneratorCheck
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/corpus/generate_corpus.py --check)
    # MSVC /showIncludes 前缀守卫：构建目录里 CMake 探测到的前缀，必须与 cl.exe
    # 此刻实际吐的前缀一致，否则 ninja 剥 /showIncludes 静默失败 —— 改了头文件
    # 不重编，链接出陈旧对象（Windows 上表现为 0xc0000409 / 0xc0000374 这种
    # "看起来像代码写坏了"的崩溃，实际是构建产物串味）。钉语言的启动器见
    # CMakePresets.json 的 windows-base。非 MSVC 环境脚本自己 SKIP，不会误红。
    add_test(NAME MsvcShowIncludesPrefixTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/check_msvc_showincludes_prefix.py)
    add_test(NAME MsvcShowIncludesPrefixSelfTestTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_check_msvc_showincludes_prefix.py)
    # 真实封装样本（.ts/.m2ts/.avi/.ogg）的结构校验。与 CorpusGeneratorCheck 的分工：
    # 那边是逐字节比对的畸形样本，这边是 ffmpeg 产出的真实文件，只能做语义校验
    # （同步字节步长 / 容器魔数），因为 ffmpeg 输出不是字节可复现的。
    # 本机没生成过这些样本时脚本自己 SKIP，不阻塞没有 ffmpeg 的机器。
    add_test(NAME RealCorpusCheck
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/corpus/generate_real_corpus.py --check)
    add_test(NAME TestSummaryReadmeCheck
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/summarize_tests.py --check-readme)
    add_test(NAME TestSummarySelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_summarize_tests.py)
    # 编译告警 / 覆盖率两个棘轮门禁的判别力自测。
    # 它们都靠「比较方向」和「diff 区间」这类写反了也不会报错的逻辑（覆盖率涨了判红、
    # 新增行算成存量），所以和架构审计一样配一份自测把退出码钉死。
    # 真正的门禁在 CI 里跑（需要构建日志 / gcovr 结果），本地 ctest 只盯判据本身。
    add_test(NAME WarningGateSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_warning_gate.py)
    add_test(NAME CoverageRatchetSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_coverage_ratchet.py)
    # 结论语义门禁的判别力自测。真值采集（--update-golden）与全量语料 check 都在
    # 离线侧跑（要外部几 GB 语料树），这里只守「门禁坏了会不会自己发现」：
    # 单字段改坏 / 白名单无声膨胀 / 结果表缺行 / 字段全空 / INDEX 漂移 / 宽高互换
    # 都要能精确判红，恢复后复跑绿。不需要语料、不需要 ffprobe，PR 流程可跑。
    add_test(NAME CorpusSemanticGateSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_corpus_semantic_gate.py)
    # 负样本诊断门禁的判别力自测：缺列 / 空类别 / 守恒破坏 / 类别塌缩成一种 /
    # 白名单失效 / 分组覆盖缺失都要精确判红。同样不需要外部语料，PR 流程可跑。
    add_test(NAME CorpusDefectGateSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_corpus_defect_gate.py)
    # 格式探测真值门禁的判别力自测：硬组错判 / 软组跨大类 / 阈值空转 /
    # 真值列被抄错 / 白名单失效 / 宏观守护被逐行判红淹没，都要精确判红。
    add_test(NAME CorpusFormatGateSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_corpus_format_gate.py)
    # 视觉 QC 标定报表的判别力自测：硬判定 / 待复核不能混算、分母只算有视频流的样本、
    # 问题明细必须跟本次运行同名。最后一条是踩过的坑 —— 所有批次共用一个 CSV，跑第二次
    # 覆盖第一次，做"修复前 / 修复后"对照时把后一次的规则统计贴到前一次上，数字看不出异常。
    add_test(NAME VisualQcCalibrateSelfTests
             COMMAND ${VIDEOEYE_PYTHON_EXE} ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/test_visual_qc_calibrate.py)
    # ⚠️ 这几个脚本测试都靠「VIDEOEYE_ROOT 或当前目录」当仓库根（见各脚本顶部
    # ROOT = os.environ.get("VIDEOEYE_ROOT") or os.getcwd()）。WORKING_DIRECTORY 已经
    # 钉在源码根，但开发者 shell 里万一 export 了一个**过时**的 VIDEOEYE_ROOT（旧 checkout），
    # 脚本就会去扫那份旧树、报旧违规，于是 LayeringRulesTests 莫名其妙 FAIL，而自测
    # （test_check_layering.py 里显式 pop 掉 VIDEOEYE_ROOT）却一路绿——极难排查。
    # 这里把 VIDEOEYE_ROOT 强制钉到真实源码根，让测试与机器环境解耦，谁 export 歪了都不影响。
    #
    # ❗ PYTHONIOENCODING 必须钉成 utf-8: 这几个脚本的输出全是中文，而 Windows runner
    # 的控制台代码页是 cp1252(en-US)。python 往 ctest 的管道里写时会直接抛
    # UnicodeEncodeError 崩掉，ctest 只看到 "Required regular expression not found"
    # （真正的 traceback 在紧接着的下一行，很容易被当成"脚本没输出"而查错方向），
    # 于是整组脚本测试在 CI 的 Windows 侧一路红，而本机（GBK / UTF-8 控制台）永远绿。
    # 钉死 stdout/stderr 编码之后就与控制台代码页无关了。
    set_tests_properties(LayeringRulesTests LayeringSelfTestTests
                                            QtAnalysisBorderTests
                                            QtAnalysisBorderSelfTestTests
                                            NamespaceLayoutTests
                                            NamespaceLayoutSelfTestTests
                                            LinkVisibilityTests
                                            LinkVisibilitySelfTestTests
                                            QtDomainBorderTests
                                            QtDomainBorderSelfTestTests
                                            MsvcShowIncludesPrefixTests
                                            MsvcShowIncludesPrefixSelfTestTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        ENVIRONMENT "VIDEOEYE_ROOT=${CMAKE_SOURCE_DIR};PYTHONIOENCODING=utf-8;PYTHONUTF8=1")
    # 这几个同样会打印中文，但工作目录各管各的（CorpusGenerator 靠脚本自身路径定位
    # corpus），所以只补编码、不动 WORKING_DIRECTORY。
    set_tests_properties(CorpusGeneratorCheck RealCorpusCheck
                         TestSummaryReadmeCheck TestSummarySelfTests
                         CorpusSemanticGateSelfTests
                         CorpusDefectGateSelfTests
                         CorpusFormatGateSelfTests
                         VisualQcCalibrateSelfTests PROPERTIES
        ENVIRONMENT "PYTHONIOENCODING=utf-8;PYTHONUTF8=1")
else()
    message(STATUS "未找到 python，跳过分层规则测试（CI 与 pre-commit 仍会跑）")
endif()

# ============================================================
# 公共 include 目录 (与主项目一致)
# ============================================================
# 源码里的 #include 都写成"从仓库根算起"（"core/analysis/xxx.h"），所以只要根目录；
# 生成目录放 FfmpegToolConfig.h，给 FFmpeg 命令工作台那两个测试用。
set(TEST_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${VIDEOEYE_GENERATED_INCLUDE_DIR}
    ${FFMPEG_INCLUDE_DIRS}
)

# ============================================================
# AUTOMOC 按需开启
#
# 以前这里无条件 set_target_properties(... AUTOMOC ON)。125 个测试目标里
# 只有 9 个真的需要 moc，其余生成的 mocs_compilation.cpp 全是
# "No files found that require moc" 空壳 —— 空壳不做事，但每个都要跑一次
# cmake_autogen 扫描 + 一次 cl 调用，实测合计约占全量构建 CPU 的
# 12%(空壳编译) + 9%(autogen 扫描)。所以改成默认关、只有名单里的目标开。
#
# 判据: 目标源码（含手列进来的生产 .cpp）里有 Q_OBJECT / Q_GADGET /
# Q_NAMESPACE，或 #include "moc_xxx.cpp"。核对名单（在构建目录里跑）:
#   for f in tests/*_autogen/mocs_compilation.cpp; do grep -q moc_ "$f" && echo "${f%%_autogen*}"; done
#
# 漏登记的失败模式是安全的: 链接期会缺 vtable / metaObject，是显式报错而非
# 静默通过 —— 报了就把目标名补进下面这张表（或在调用处加 AUTOMOC 关键字）。
# 别为了"以防万一"多开: 每多一个就是一次白跑的 autogen + cl。
# ============================================================
set(VIDEOEYE_TESTS_NEEDING_AUTOMOC
    test_audio_viz_renderer
    test_cancel_and_robustness
    test_control_bar_widget
    test_export_coordinator
    test_ffmpeg_change_graph_view
    test_ffmpeg_command_editor
    test_ffmpeg_command_input_assist
    test_ffmpeg_dictionary_widget
    test_ffmpeg_output_widget
    test_format_support
    test_raw_image_sequence
    test_report_export
)

# ============================================================
# 公共配置函数: 创建测试可执行文件并套上统一设置
# 各测试自己的额外依赖（Qt6::Core / FFmpeg::*）仍用 target_link_libraries 追加。
#
# 可选关键字 AUTOMOC: 强制开启 AUTOMOC（不走名单，留给特殊场景）。
# ============================================================
function(videoeye_add_test name)
    cmake_parse_arguments(ARG "AUTOMOC" "" "" ${ARGN})
    add_executable(${name} ${ARG_UNPARSED_ARGUMENTS})
    target_include_directories(${name} PRIVATE ${TEST_INCLUDE_DIRS})
    target_link_libraries(${name} PRIVATE GTest::gtest_main)
    # 登记给 PCH 候选名单：真正的启用在顶层 CMakeLists 末尾统一处理，那时
    # 所有 target 的 LINK_LIBRARIES 才齐全（要据此判断它到底用不用 Qt）。
    videoeye_register_pch_candidate(${name})
    # "${name}" 必须带引号展开: 不加引号时 CMake 会把 name 当字符串常量，
    # 结果整个名单判定恒为假（实测过）
    if("${name}" IN_LIST VIDEOEYE_TESTS_NEEDING_AUTOMOC OR ARG_AUTOMOC)
        set_target_properties(${name} PROPERTIES AUTOMOC ON)
    else()
        # 显式关掉: 万一上层开了 CMAKE_AUTOMOC 兜底，这里也要压住
        set_target_properties(${name} PROPERTIES AUTOMOC OFF)
    endif()
    # 测试可执行文件与主程序在同一个输出目录:
    #   Windows  —— Qt / FFmpeg DLL 已经被主程序的 POST_BUILD 拷过去了；
    #               gtest.dll 没人管，这里单独补一步
    #   Linux/macOS —— 靠相对 rpath 找 build/lib 里的 FFmpeg 动态库
    # 测试可执行文件与主程序共用一个输出目录:
    #   Linux/macOS —— 靠相对 rpath 找 build/lib 里的 FFmpeg 动态库
    #   Windows     —— 由 videoeye-runtime 一次性铺好 DLL（见下面注释）
    videoeye_set_ffmpeg_rpath(${name})

    # Windows: 不再各做一份 POST_BUILD。18 个目标同时拷同一批 av*.dll 会
    # 互相撞文件锁 ("Permission denied")，所以统一登记到顶层的
    # videoeye-runtime，顺带把"只有测试才用得到"的 gtest 运行时交上去。
    videoeye_register_runtime_target(${name} ${VIDEOEYE_GTEST_DLLS})
endfunction()

# ============================================================
# 合成媒体工厂：多个测试共用，单独编一份
#
# 以前 4 个目标各自把 TestMediaFactory.cpp 编进 exe —— 它带 avcodec / avformat
# 的编码头，每份都要从头编一次。做成测试专用静态库后只编一遍，链接器按需取成员。
# ============================================================
add_library(videoeye_test_media_factory STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/support/TestMediaFactory.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/support/MediaSequenceFingerprint.cpp)
target_include_directories(videoeye_test_media_factory PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..
    ${FFMPEG_INCLUDE_DIRS})
target_link_libraries(videoeye_test_media_factory PUBLIC
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample)

# ============================================================
# 测试 1: FormatDetector (仅依赖 Qt)
# ============================================================
videoeye_add_test(test_format_detector
    unit/test_format_detector.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/orchestration/FormatDetector.cpp
)
target_link_libraries(test_format_detector PRIVATE Qt6::Core)
add_test(NAME FormatDetectorTests COMMAND test_format_detector)

# ============================================================
# 测试 1b: 「打开媒体文件」对话框的过滤器 (ui/main_window/media_file_filter.h)
#
# 回归点: 过滤器原来只从容器扩展名表派生，flac / aiff / ac3 / eac3 / dts / caf /
# wv / ape 这些走 FFmpeg 通用路径的纯音频不在那张表里 —— 用户在对话框里选不中
# 自己的文件，只能切「所有文件」，观感等同于"格式不支持"。
# 纯字符串比对，FormatDetector 只需 Qt6::Core，不必链 VideoEyeUi。
# ============================================================
videoeye_add_test(test_media_file_filter
    unit/test_media_file_filter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/orchestration/FormatDetector.cpp
)
target_link_libraries(test_media_file_filter PRIVATE Qt6::Core)
add_test(NAME MediaFileFilterTests COMMAND test_media_file_filter)

# ============================================================
# 测试 1c: 拖放打开媒体文件的判定口径 (ui/main_window/drop_open.h)
#
# 回归点: 拖放的判定全在 dragEnter / dropEvent 里，错了不会崩 —— 拖进去没反应、
# 打开了拖进来的网页链接或目录、多文件时挑错文件。扩展名判定必须与「打开媒体
# 文件」对话框同源（派生自 FormatDetector），另抄一份就会漂移。
# 只造 QMimeData / QUrl 数据、不建 QWidget，所以只链 Qt6::Core。
# ============================================================
videoeye_add_test(test_drop_open
    unit/test_drop_open.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/orchestration/FormatDetector.cpp
)
target_link_libraries(test_drop_open PRIVATE Qt6::Core)
add_test(NAME DropOpenTests COMMAND test_drop_open)

# ============================================================
# 测试 2: PerfMetrics (长期性能指标口径)
#
# 只链 infrastructure（纯 stdlib，不碰 Qt 业务逻辑），不整层拉 core ——
# 指标通道必须能被任何层（core / ui）直接引用，一旦拖上依赖就没人敢在热路径上埋点。
# ============================================================
videoeye_add_test(test_perf_metrics
    unit/test_perf_metrics.cpp
)
target_link_libraries(test_perf_metrics PRIVATE VideoEyeInfrastructure Qt6::Core)
add_test(NAME PerfMetricsTests COMMAND test_perf_metrics)

# ============================================================
# 需要 PerfMetrics / Logger 的测试一律链接 VideoEyeInfrastructure
#
# 以前这些目标各自手列 PerfMetrics.cpp + Logger.cpp（Logger 一度被 15 个 target
# 重复编译）。基础设施已经是静态库，链它即可 —— 链接器只取用到的成员，编译只发生一次。
# 别再把手列源码和链库混用：同一份 .cpp 进两个编译单元会撞 LNK2005 重复定义。
# ============================================================

# ============================================================
# 测试 2c: ChartDecimation (曲线抽稀统一口径)
#
# ChartSeries 用 owner=nullptr 构造（NotifyUpdate 判空），所以本测试不需要
# QApplication；曲线控件的实现与 moc 在 VideoEyeUiCharts 里，本目标链它即可。
# ============================================================
videoeye_add_test(test_chart_decimation
    unit/test_chart_decimation.cpp
)
target_link_libraries(test_chart_decimation PRIVATE
    VideoEyeInfrastructure
    VideoEyeUiCharts Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME ChartDecimationTests COMMAND test_chart_decimation)

# ============================================================
# 测试 2c-2: MetricChartWidget 交互（点击跳播 / 滚轮缩放 / 拖动不平移误触）
#
# 曲线控件的命中测试按"x 是否单调"选择二分或线性扫描；单击/缩放/平移
# 三条交互都直接影响分析页的跳播行为。用 offscreen 平台跑。
# ============================================================
videoeye_add_test(test_metric_chart_widget
    unit/test_metric_chart_widget.cpp
)
target_link_libraries(test_metric_chart_widget PRIVATE
    VideoEyeUiCharts Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME MetricChartWidgetTests COMMAND test_metric_chart_widget)
set_tests_properties(MetricChartWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# ============================================================
# 测试 2d: RecordTableModel (十万级明细表的 model/view 底座)
#
# 纯 Qt Core + Gui（QColor），不需要 QApplication。
# ============================================================
videoeye_add_test(test_record_table_model
    unit/test_record_table_model.cpp
)
target_link_libraries(test_record_table_model PRIVATE
    VideoEyeInfrastructure
    Qt6::Gui Qt6::Core)
add_test(NAME RecordTableModelTests COMMAND test_record_table_model)

# ============================================================
# 测试 3: StreamStatsExporter (流统计快照导出)
#
# 输入是 model::StreamStats(domain 的纯值对象), 所以只链 VideoEyeReporting 就够了 ——
# 不需要 FFmpeg。这一条以前是 ReportExporterTests, 那时的导出器签名带着
# analyzer::StreamStats, 被迫把整个 analysis 层拉进来。
#
# 注意: VideoEyeDomain 这一轮摘掉了 PUBLIC Qt6::Core（domain 现在零 Qt），
# 所以 Qt 的头文件不再从 VideoEyeReporting 透传过来。本测试用 QTemporaryDir /
# QString 建临时文件，必须自己显式链 Qt6::Core —— 别再指望透传。
# ============================================================
videoeye_add_test(test_stream_stats_exporter
    unit/test_stream_stats_exporter.cpp
)
target_link_libraries(test_stream_stats_exporter PRIVATE VideoEyeReporting)
target_link_libraries(test_stream_stats_exporter PRIVATE Qt6::Core)
add_test(NAME StreamStatsExporterTests COMMAND test_stream_stats_exporter)

# ============================================================
# 测试 4: StreamAnalyzer (依赖 FFmpeg)
# ============================================================
videoeye_add_test(test_stream_analyzer
    unit/test_stream_analyzer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/stream/StreamAnalyzer.cpp
)
target_link_libraries(test_stream_analyzer PRIVATE
    VideoEyeDomain
    VideoEyeInfrastructure
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample
)
add_test(NAME StreamAnalyzerTests COMMAND test_stream_analyzer)

# ============================================================
# 测试 4b: MediaInfoAnalyzer::FormatFromContext (依赖 FFmpeg)
# 说明: 打开链路与媒体信息页共用同一个文本组装入口（评审 P1：消除第四遍读文件）。
#       用合成的 AVFormatContext 验证空指针保护与文本骨架，不读真实媒体文件。
# ============================================================
videoeye_add_test(test_mediainfo_format
    unit/test_mediainfo_format.cpp
)
target_link_libraries(test_mediainfo_format PRIVATE VideoEyeAnalysis)
add_test(NAME MediaInfoFormatTests COMMAND test_mediainfo_format)

# 测试 4b-1b: 语料校验器的语义字段抽取（切片 2）
# 说明: tools/media_corpus_validate 默认不构建（要外部语料树），但它的文本抽取
#       与 mi_*/truth_* 列顺序必须有 PR 流程跑得起的单测。头文件是纯 std 的，
#       这里直接 include，不需要 FFmpeg / 语料树。
videoeye_add_test(test_media_info_fields
    unit/test_media_info_fields.cpp
)
add_test(NAME MediaInfoFieldsTests COMMAND test_media_info_fields)

# ============================================================
# 测试 4b-2: MediaInfoAnalyzer 清单入口 (P0 回归)
# 说明: 真实文件验证发现 dash/hls demuxer 会为清单子资源再开嵌套 AVIO,
#       外层取消/超时传不进去——本地 mpd 45 s 不返回、live 清单直接崩溃。
#       这条用例要求在 avformat_alloc_context 之前拒绝清单, 并保留
#       "普通媒体仍能打开" 的反向断言。2 秒上限是"有没有掉进子资源 IO"的分界。
# ============================================================
videoeye_add_test(test_mediainfo_manifest_guard
    unit/test_mediainfo_manifest_guard.cpp
)
target_compile_definitions(test_mediainfo_manifest_guard PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus")
target_link_libraries(test_mediainfo_manifest_guard PRIVATE
    VideoEyeAnalysis
    Qt6::Core
)
add_test(NAME MediaInfoManifestGuardTests COMMAND test_mediainfo_manifest_guard)
set_tests_properties(MediaInfoManifestGuardTests PROPERTIES TIMEOUT 120)

# ============================================================
# 测试 4b-3: 解析资源稳定性 (批量吞吐场景)
# 说明: 连续 open/close 200 次，断言句柄增量 ≤ 4、RSS 增长有界。
#       单次打开成功不代表批量不泄漏 —— 漏一个 FILE*/AVIO 只有跑到一定
#       文件数才会以"突然打不开"的形式暴露。阈值与理由见源文件开头。
# ============================================================
videoeye_add_test(test_analysis_resource_stability
    unit/test_analysis_resource_stability.cpp
)
target_compile_definitions(test_analysis_resource_stability PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus"
)
target_link_libraries(test_analysis_resource_stability PRIVATE
    VideoEyeAnalysis
    VideoEyeInfrastructure
)
add_test(NAME AnalysisResourceStabilityTests COMMAND test_analysis_resource_stability)
set_tests_properties(AnalysisResourceStabilityTests PROPERTIES TIMEOUT 300)

# ============================================================
# 测试 4b-2: 结构分析失败原因的语义守护（负样本诊断门禁的 C++ 侧）
#
# 以前 FFmpeg 回退把零字节 / 路径错 / 格式不支持全压成一句「FFmpeg 无法打开文件」，
# 离线门禁 scripts/corpus_defect_gate.py 无法区分。这里钉死结构化类别、文案、
# 守恒契约与稳定 ASCII 键名；Python 侧另有 20 项门禁判别力自测。
# ============================================================
videoeye_add_test(test_container_failure_kind
    unit/test_container_failure_kind.cpp
)
target_compile_definitions(test_container_failure_kind PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus"
)
target_link_libraries(test_container_failure_kind PRIVATE
    VideoEyeAnalysis
    VideoEyeInfrastructure
)
add_test(NAME ContainerFailureKindTests COMMAND test_container_failure_kind)

# ============================================================
# 格式探测真值守护（离线门禁 scripts/corpus_format_gate.py 的 PR 侧对应物）
#
# 合成字节钉死四类修复：ISOBMFF 64 位扩展尺寸首盒、无 ftyp 的老式 QuickTime、
# RIFF/AMV 变体、WAV/GIF/PNG 等强签名优先于 TS 弱魔数。每类都带反向守护，
# 并留一条「真 TS + PAT 仍被认出」防止修复把正常格式一起拒掉。
# ============================================================
videoeye_add_test(test_format_detector_truth
    unit/test_format_detector_truth.cpp
)
target_link_libraries(test_format_detector_truth PRIVATE VideoEyeAnalysis)
add_test(NAME FormatDetectorTruthTests COMMAND test_format_detector_truth)

# ============================================================
# 中文（UTF-8）路径的写入侧 / 遍历侧守护
#
# 读取侧已由 test_parser_review_regressions.cpp::UnicodeFiles 覆盖；这里补的是
# 写入与目录遍历：批量扫描、报告落盘（5 种格式）、批量导出路径、修复输入身份。
# MSVC 下 exists()/file_size() 直传 UTF-8 std::string 会**静默失败**（ec 为空），
# path().string() 对 emoji 名还会抛异常 —— 这三条都是用户可见故障，见文件头注释。
# ============================================================
videoeye_add_test(test_unicode_path_io
    unit/test_unicode_path_io.cpp
)
target_link_libraries(test_unicode_path_io PRIVATE
    VideoEyeQc
    VideoEyeReporting
    VideoEyeRepair
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
)
add_test(NAME UnicodePathIoTests COMMAND test_unicode_path_io)

# ============================================================
# 测试 4c: TaskManager (统一后台任务调度) —— 任务 ID / 取消 / 终态 / 过期丢弃
#
# TaskManager 本身只依赖 stdlib; 链 VideoEyeInfrastructure 而不是手写清单,
# 是因为 std::thread 在 Linux 需要显式链 pthread —— 自己写容易漏。
# ============================================================
videoeye_add_test(test_task_manager unit/test_task_manager.cpp)
target_link_libraries(test_task_manager PRIVATE VideoEyeInfrastructure)
add_test(NAME TaskManagerTests COMMAND test_task_manager)

# ============================================================
# 测试 4d: PlaybackSession (播放机械: 状态机 / 资源生命周期)
#
# 只覆盖"不需要真实媒体文件"的行为; 解码循环需要真实文件与音频设备, 不进 gtest。
# ============================================================
videoeye_add_test(test_playback_session unit/test_playback_session.cpp)
target_link_libraries(test_playback_session PRIVATE
    VideoEyePlayback
    # PlaybackSession.h 里有 QImage（抽帧结果要能直接上屏），需要 QtGui 的头文件。
    Qt6::Core Qt6::Gui
)
add_test(NAME PlaybackSessionTests COMMAND test_playback_session)

# ============================================================
# 测试 4d-2: 动图循环 / 重播 / 静图不循环
#
# 与上一条不同，这里**真的跑解码线程**：语料是现场用 gif/png 编码器生成的 3 帧动图，
# 图片没有音频轨，不碰声卡。覆盖 EOF 回起点、PlaybackFinished 次数、静图拒绝循环，
# 以及 RestartFromStart 的重播语义（动图容器时长常为 NOPTS，Seek(0) 走不通）。
# ============================================================
videoeye_add_test(test_animated_image_loop unit/test_animated_image_loop.cpp)
target_link_libraries(test_animated_image_loop PRIVATE
    VideoEyePlayback
    videoeye_test_media_factory
    Qt6::Core Qt6::Gui
)
add_test(NAME AnimatedImageLoopTests COMMAND test_animated_image_loop)

# =================================================
# 测试 4e：OpenController 封面图判定的边界（评审 P0-1）
# 说明: 旧实现先取 streams[video_index] 再判 video_index < 0，音频-only 文件里
#       video_index == -1，越界读可能直接崩溃。判定抽成 IsCoverArtStream() 后，
#       用内存合成的 AVFormatContext 覆盖 音频-only / 空上下文 / 越界 / 普通视频 /
#       带封面图 五种输入，不需要真实媒体样本。
# =================================================
videoeye_add_test(test_open_controller_cover_art unit/test_open_controller_cover_art.cpp)
target_link_libraries(test_open_controller_cover_art PRIVATE
    VideoEyePlayback
    Qt6::Core Qt6::Gui
)
add_test(NAME OpenControllerCoverArtTests COMMAND test_open_controller_cover_art)

# =================================================
# 测试 4e-2：OpenController::Commit 的信号顺序
#   说明: 带封面的纯音频要先发 MediaModeChanged(has_video=false)、再发 FrameReady(封面)。
#       反过来发时，封面会先画进视频区、随即被切模式那一手 Clear() 清掉 ——
#       用户既看不到可视化也看不到封面，而代码里没有任何地方报错。
#       只需一个已经准备好的 OpenResult，不需要真实媒体样本。
# =================================================
videoeye_add_test(test_open_controller_commit_order unit/test_open_controller_commit_order.cpp)
target_link_libraries(test_open_controller_commit_order PRIVATE
    VideoEyePlayback
    Qt6::Core Qt6::Gui
)
add_test(NAME OpenControllerCommitOrderTests COMMAND test_open_controller_commit_order)

# =================================================
# 测试 4c：S16Converter（源 S16 → 设备格式）
#   说明: Windows 共享模式只接受设备 mix format；设备拒绝源采样率/声道数时，
#       AudioOutput 出口必须把解码器产出的 S16 转换过去，否则 44.1 kHz 素材在
#       48 kHz 设备上变调、S16 字节喂 float32 设备变杂音/静音。
#       覆盖: 格式一致直通 / 升采样帧数与电平 / 声道增减 / S16→float32 量程 /
#       小输出缓冲不丢样本 / 非法配置 / Reset。纯计算，不需要声卡。
# =================================================
videoeye_add_test(test_s16_converter unit/test_s16_converter.cpp)
target_link_libraries(test_s16_converter PRIVATE
    VideoEyePlayback
)
add_test(NAME S16ConverterTests COMMAND test_s16_converter)

# =================================================
# 测试 4d：音频设备层长稳 / 格式回退（假后端，不需要声卡）
#   说明: 转换器单测只钉住「该喂多少帧」的算术，事故发生在 AudioOutput::PullConverted
#       这条真实链路上（每轮多喂 → swr 内部 FIFO 一路涨 → 声音越来越滞后）。
#       注入假后端后由用例主动发起声卡回调，覆盖: 设备 mix format 回退矩阵 /
#       2000 次连续回调的内部延迟上界与喂入-产出守恒 / 异步打开期不丢音 /
#       非法设备格式与空后端失败路径 / Stop 后重开。
# =================================================
videoeye_add_test(test_audio_output_stability unit/test_audio_output_stability.cpp)
target_link_libraries(test_audio_output_stability PRIVATE
    VideoEyePlayback
)
add_test(NAME AudioOutputStabilityTests COMMAND test_audio_output_stability)

# ============================================================
# 测试 4b: AnalysisSession (依赖 FFmpeg) —— 评审 Phase 3 抽取的分析会话类
# ============================================================
videoeye_add_test(test_analysis_session
    unit/test_analysis_session.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/stream/StreamAnalyzer.cpp
)
target_link_libraries(test_analysis_session PRIVATE
    VideoEyeDomain
    VideoEyeInfrastructure
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample
)
add_test(NAME AnalysisSessionTests COMMAND test_analysis_session)

# 扫描期间动态增流（MPEG-PS 多 program）必须补齐 result.streams，否则
# PacketScanLoop 会越界索引。dothack2.mpg 是实测样本（ASan 下稳定报 heap-buffer-overflow）。
videoeye_add_test(test_stream_digest_sync
    unit/test_stream_digest_sync.cpp
)
target_link_libraries(test_stream_digest_sync PRIVATE VideoEyeAnalysis)
add_test(NAME StreamDigestSyncTests COMMAND test_stream_digest_sync)

# ============================================================
# 测试 5: FrameData 模型 (依赖 FFmpeg)
# ============================================================
videoeye_add_test(test_frame_data
    unit/test_frame_data.cpp
    # 深拷贝要按 av_pix_fmt_desc_get 算色度平面行数，属 player 层（domain 禁 FFmpeg）
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/player/FrameDataCopy.cpp
)
target_link_libraries(test_frame_data PRIVATE
    VideoEyeDomain
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample
)
add_test(NAME FrameDataTests COMMAND test_frame_data)

# =================================================
# 测试 6：BitrateGopAnalyzer (不依赖 FFmpeg / Qt，喂合成样本)
# =================================================
videoeye_add_test(test_bitrate_gop_analyzer
    unit/test_bitrate_gop_analyzer.cpp
)
target_link_libraries(test_bitrate_gop_analyzer PRIVATE VideoEyeAnalysisQuality)
add_test(NAME BitrateGopAnalyzerTests COMMAND test_bitrate_gop_analyzer)

# =================================================
# 测试 6b：码率/GOP 全链路回归（真实媒体 + 完整分析）
# 说明: test_bitrate_gop_analyzer 喂合成样本钉分析器内部逻辑；这里用
#       TestMediaFactory 现场生成的确定性 H.264+AAC MP4 跑完整
#       AnalysisEngine::Run，decode_frame_types 开/关各一遍（解码路径 /
#       parser 路径），断言帧数、字节数、GOP 数与独立 demux 循环逐一对齐 ——
#       专防"一个语义帧被计两次"类回归（曾因解码循环内外各调一次 OnFrame）。
#       FFmpeg 的 include 与库从 VideoEyeAnalysis 的 PUBLIC 依赖传来。
# =================================================
videoeye_add_test(test_bitrate_gop_pipeline
    unit/test_bitrate_gop_pipeline.cpp
)
target_link_libraries(test_bitrate_gop_pipeline PRIVATE
    VideoEyeAnalysis
    videoeye_test_media_factory)
add_test(NAME BitrateGopPipelineRegressionTests COMMAND test_bitrate_gop_pipeline)

# =================================================
# 测试 7：QualityAnalyzer(依赖 FFmpeg + swscale)
# =================================================
videoeye_add_test(test_quality_analyzer
    # 这个文件在 tests/ 根目录（历史遗留），其余测试都在 unit/ 下
    ${CMAKE_CURRENT_SOURCE_DIR}/test_quality_analyzer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/quality/QualityAnalyzer.cpp
)
target_link_libraries(test_quality_analyzer PRIVATE
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil FFmpeg::swscale FFmpeg::swresample
)
add_test(NAME QualityAnalyzerTests COMMAND test_quality_analyzer)

# =================================================
# 测试 7b：ReferenceQualityAnalyzer（双视频对齐 + 逐帧 PSNR/SSIM，纯逻辑）
# =================================================
videoeye_add_test(test_reference_quality_analyzer
    unit/test_reference_quality_analyzer.cpp
)
target_link_libraries(test_reference_quality_analyzer PRIVATE VideoEyeAnalysis)
add_test(NAME ReferenceQualityAnalyzerTests COMMAND test_reference_quality_analyzer)

# =================================================
# 测试 7c：ReferenceQualityRunner（真实解码 + 双文件对齐，端到端）
# =================================================
videoeye_add_test(test_reference_quality_runner
    unit/test_reference_quality_runner.cpp
)
target_link_libraries(test_reference_quality_runner PRIVATE
    VideoEyeAnalysis
    videoeye_test_media_factory)
add_test(NAME ReferenceQualityRunnerTests COMMAND test_reference_quality_runner)

# =================================================
# 测试 7d：ReferenceQualityExporter（CSV / JSON 导出，不依赖 Qt / FFmpeg）
# 说明: 钉住四件事 —— UTF-8 BOM、NaN 不落 0、无损帧的 +inf（CSV 写
#       inf / JSON 用 lossless 补语义）、失败原因进元数据。导出器只吃
#       domain 结果类型，所以只链 VideoEyeReporting。
# =================================================
videoeye_add_test(test_reference_quality_exporter
    unit/test_reference_quality_exporter.cpp
)
target_link_libraries(test_reference_quality_exporter PRIVATE VideoEyeReporting)
add_test(NAME ReferenceQualityExporterTests COMMAND test_reference_quality_exporter)

# =================================================
# 测试 8：AudioQcAnalyzer (不依赖 FFmpeg / Qt，喂合成 PCM)
# =================================================
videoeye_add_test(test_audio_qc_analyzer
    unit/test_audio_qc_analyzer.cpp
)
target_link_libraries(test_audio_qc_analyzer PRIVATE VideoEyeAnalysisQuality)
add_test(NAME AudioQcAnalyzerTests COMMAND test_audio_qc_analyzer)

# =================================================
# 测试 9：音频 QC 规则 (AudioQcAnalyzer + QcRuleEngine，不依赖 FFmpeg)
# =================================================
# 说明: AudioQcAnalyzer 本身在 analysis 层；规则判定只需要链接 VideoEyeQcRules。
videoeye_add_test(test_audio_qc_rules
    unit/test_audio_qc_rules.cpp
)
target_link_libraries(test_audio_qc_rules PRIVATE VideoEyeAnalysis VideoEyeQcRules)
add_test(NAME AudioQcRulesTests COMMAND test_audio_qc_rules)

# =================================================
# 测试 9-B：音频位流头解析（ADTS / LOAS / AC-3 / E-AC-3 / Opus / AAC ASC）
# 说明: parser 是纯 C++17（不碰 FFmpeg / Qt），测试数据按规范字段顺序逐位拼出来。
# =================================================
videoeye_add_test(test_audio_bitstream_parser
    unit/test_audio_bitstream_parser.cpp
)
target_link_libraries(test_audio_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME AudioBitstreamParserTests COMMAND test_audio_bitstream_parser)

# =================================================
# 测试 9-B2：MP3 / FLAC / AAC-PCE 帧头解析（阶段 D2）
# 说明: 期望值全部来自规范（ISO/IEC 11172-3、RFC 9639、ISO/IEC 14496-3 表 4.5），
#       不由实现生成 —— 只与实现共享假设的合成数据测不出语义错误。
# =================================================
videoeye_add_test(test_audio_frame_parsers
    unit/test_audio_frame_parsers.cpp
)
target_link_libraries(test_audio_frame_parsers PRIVATE VideoEyeCodec)
add_test(NAME AudioFrameParsersTests COMMAND test_audio_frame_parsers)

# =================================================
# 测试 9-B4：AAC SBR/PS 同步扩展 + LATM numSubFrames 帧计数（阶段 D3）
# 说明: SBR/PS 走 ASC 末尾的 0x2B7/0x548 同步扩展（AOT 之外的显式信令路径）；
#       LATM 部分验证"一个 AudioMuxElement 含 numSubFrames+1 帧"的计数口径。
#       包字节均按 ECMA-391 / ISO-IEC 14496-3 §1.6.2.1 逐位拼出。
# =================================================
videoeye_add_test(test_latm_packet_accounting
    unit/test_latm_packet_accounting.cpp
)
target_link_libraries(test_latm_packet_accounting PRIVATE VideoEyeAnalysis)
add_test(NAME LatmPacketAccountingTests COMMAND test_latm_packet_accounting)

# =================================================
# 测试 9-B3：参数集全程追踪（阶段 1：配置时间线）
# 说明: 覆盖"同 id 替换 / 换 id 新增 / 重复发送不算变化 / 引用未传输 / 长度前缀封装 /
#       上限截断 / 幂等 Finish"七类，正反例成对出现。
# =================================================
videoeye_add_test(test_parameter_timeline
    unit/test_parameter_timeline.cpp
)
target_link_libraries(test_parameter_timeline PRIVATE VideoEyeAnalysis)
add_test(NAME ParameterTimelineTests COMMAND test_parameter_timeline)

# =================================================
# 测试 9-B5：帧级 POC 追踪（阶段：帧级码流结构）
# 说明: A 组用按 H.264 7.3.2.1.1 / 7.3.3 / 8.2.1 逐位拼出的样本覆盖正反例
#       （IBBP 重排 / IDR 重置不算重排 / 多 slice / type 2 与 frame_num 回绕 /
#        缺帧 / POC 重复 / 无 SPS / type 1 明确不支持 / extradata 路径 / 明文上限）；
#       B 组用 libx264 现场编码的真实 MP4，拿编码器自己写的 PTS 当参考输出，
#       验证"按 POC 排出来的显示顺序 == 真实显示顺序"。
# =================================================
videoeye_add_test(test_h264_poc_tracker
    unit/test_h264_poc_tracker.cpp
)
target_link_libraries(test_h264_poc_tracker PRIVATE
    VideoEyeAnalysis
    videoeye_test_media_factory)
# 真实码流语料（tests/corpus/codec/real_x264_bframes_gop.mp4）。
# 带 B 帧的真实样本是"POC = 显示顺序"这条结论唯一有区分度的参考 ——
# 没有 B 帧时解码顺序与显示顺序天然相同，怎么算都对。
# ❗ 必须是 ffmpeg 命令行 + libx264 预生成的入库语料：预编译 FFmpeg 没有
# libx264，TestMediaFactory 会降级到 libopenh264（不出 B 帧），现场生成
# 等于把这条用例悄悄变成空跑。
target_compile_definitions(test_h264_poc_tracker PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME H264PocTrackerTests COMMAND test_h264_poc_tracker)

# =================================================
# 测试 9-B3：帧级 POC 追踪（HEVC）
# 说明: 与 H.264 那条同一个问题、完全不同的三处语义 —— NAL 切分（2 字节 header）、
#       slice_segment_header 布局、POC 推导与复位点。A 组合成样本按 H.265
#       7.3.6.1 / 8.3.1 / 8.1.3 逐位构造，重点钉住四条最容易抄错的地方：
#         * slice_type 是 0=B / 1=P / 2=I（与 H.264 相反）；
#         * IDR(19/20) 没有 slice_pic_order_cnt_lsb 字段，POC 恒 0；
#         * 复位点只有 IRAP + NoRaslOutputFlag，中间的 CRA 不复位；
#         * CRA 之后的 RASL POC 更小，但那是 leading picture，不算重排。
#       B 组用 libx265 预生成的入库 MP4（repeat-headers=0，参数集只在 hvcC 里），
#       拿编码器自己写的 PTS 当参考输出对账。
# =================================================
videoeye_add_test(test_hevc_poc_tracker
    unit/test_hevc_poc_tracker.cpp
)
target_link_libraries(test_hevc_poc_tracker PRIVATE
    VideoEyeAnalysis)
target_compile_definitions(test_hevc_poc_tracker PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME HevcPocTrackerTests COMMAND test_hevc_poc_tracker)

# =================================================
# 测试 9-B3：VP9 帧级显示顺序
# 说明: VP9 没有 POC（头里没有 order_hint），显示顺序只能靠
#       show_frame / show_existing_frame 的事件序还原。重点测：
#         * 隐藏帧（alt-ref）先编码后显示 = 重排，重排深度 = lag
#         * superframe 必须拆开（真实语料里每个 ARF pair 就是一个 superframe）
#         * 帧间帧不区分 P/B（slice_type 留 -1），别照 H.264 的文案写
#       B 组用 libvpx 两遍编码的 webm，拿容器同步样本数对账。
# =================================================
videoeye_add_test(test_vp9_frame_order_tracker
    unit/test_vp9_frame_order_tracker.cpp
)
target_link_libraries(test_vp9_frame_order_tracker PRIVATE
    VideoEyeAnalysis)
target_compile_definitions(test_vp9_frame_order_tracker PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME Vp9FrameOrderTrackerTests COMMAND test_vp9_frame_order_tracker)

# =================================================
# 测试 9-B3b：AV1 帧级显示顺序（order_hint）
# 说明: AV1 与 VP9 的关键差别是**有** order_hint 这个真字段，所以顺序值是
#       从码流读出来的；只有 enable_order_hint == 0 或静图才退化成显示事件序。
#       重点测：
#         * order_hint 是模 2^bits 的环形量 —— 回绕（7→0）不是"回退 7 帧"
#         * showable_frame 只在 show_frame == 0 时存在（多读一位就整体错位）
#         * show_existing_frame 不是编码帧，不涨帧数，但同一画面出现两次算重复
#         * 序列头声明 decoder_model_info 时要明确报"不支持"，不能瞎猜
# =================================================
videoeye_add_test(test_av1_frame_order_tracker
    unit/test_av1_frame_order_tracker.cpp
)
target_link_libraries(test_av1_frame_order_tracker PRIVATE
    VideoEyeAnalysis)
target_compile_definitions(test_av1_frame_order_tracker PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME Av1FrameOrderTrackerTests COMMAND test_av1_frame_order_tracker)

# =================================================
# 测试 9-B4：证据与覆盖状态（阶段 5）
# 说明: 重点测 MarkConclusive 的口径边界 —— 这是全仓唯一能产生"假通过"的地方。
#       99% 覆盖率阈值、总量未知、失败计数三条边界都有正反例。
# =================================================
videoeye_add_test(test_dimension_status
    unit/test_dimension_status.cpp
)
target_link_libraries(test_dimension_status PRIVATE VideoEyeDomain)
add_test(NAME DimensionStatusTests COMMAND test_dimension_status)

# =================================================
# 测试 9-C：音频位流规则（audio.bitstream.* / audio.dialnorm.*）
# 说明: 直接构造 AudioBitstreamResult，验证"没跑过不报 / 结构化计数 / dialnorm 守卫"。
# =================================================
videoeye_add_test(test_audio_bitstream_qc
    unit/test_audio_bitstream_qc.cpp
)
target_link_libraries(test_audio_bitstream_qc PRIVATE VideoEyeQcRules VideoEyeAnalysis)
add_test(NAME AudioBitstreamRulesTests COMMAND test_audio_bitstream_qc)

# =================================================
# 测试 9-D：隐藏字幕解码（CEA-608 状态机 + CEA-708 DTVCC）
# 说明: 两个解码器都是纯 C++17（不碰 FFmpeg / Qt）。测试自己拼 cc_data 字节流，
#       重点验"上屏时机 / 通道与服务分离 / 丢包计数"，而不是字符串抽取。
# =================================================
videoeye_add_test(test_cea_caption_decoder
    unit/test_cea_caption_decoder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/diagnostics/Cea608Decoder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/diagnostics/Cea708Decoder.cpp
)
target_link_libraries(test_cea_caption_decoder PRIVATE VideoEyeDomain)
add_test(NAME CeaCaptionDecoderTests COMMAND test_cea_caption_decoder)

# =================================================
# 测试 10：色彩与 HDR 元数据（QcRuleEngine）
# 说明: BuildColorRows / BuildHdrRows 已下放 domain（ColorHdrResult.cpp），
#       规则判定本身就是纯模型层 —— 本目标只链规则库，不再需要分析层与 FFmpeg。
# =================================================
videoeye_add_test(test_color_hdr_rules
    unit/test_color_hdr_rules.cpp
)
target_link_libraries(test_color_hdr_rules PRIVATE VideoEyeQcRules)
add_test(NAME ColorHdrRulesTests COMMAND test_color_hdr_rules)

# =================================================
# 测试 10b：视觉画质 QC 规则（Info 不算缺陷、Warning/Error 分级）
# 说明: 规则层是纯模型层，直接构造 AnalysisResult 与缺陷段即可；
#       "维度没执行时不报"这条尤其重要 —— 默认关闭不能变成"没测 = 没问题"。
# =================================================
videoeye_add_test(test_visual_qc_rules
    unit/test_visual_qc_rules.cpp
)
target_link_libraries(test_visual_qc_rules PRIVATE VideoEyeQcRules)
add_test(NAME VisualQcRulesTests COMMAND test_visual_qc_rules)

# =================================================
# 测试 10c：总评的「必检项覆盖」口径
# 说明: 规则引擎跳过没执行的维度是对的，但快速模板把音频/画质 QC 关掉后照样
#       能出 100/100（通过）。这条门钉住"覆盖不全不能是验收通过"，并且
#       执行了且达标时不得凭空降级。用空规则集隔离覆盖判定本身。
# =================================================
videoeye_add_test(test_qc_coverage_verdict
    unit/test_qc_coverage_verdict.cpp
)
target_link_libraries(test_qc_coverage_verdict PRIVATE VideoEyeQcRules)
add_test(NAME QcCoverageVerdictTests COMMAND test_qc_coverage_verdict)

# =================================================
# 测试 11：MP4/fMP4 容器一致性 (Mp4SampleTableAnalyzer 的纯逻辑校验)
# 说明: 只测 Validate()——手工构造合成样本表，不需要 Qt 或真实文件。
#       解析路径走自研 core/media/container/IsobmffParser.h（纯 stdlib），无需任何第三方容器库。
# =================================================
videoeye_add_test(test_mp4_sample_table
    unit/test_mp4_sample_table.cpp
)
target_link_libraries(test_mp4_sample_table PRIVATE
    VideoEyeAnalysisPackage
    VideoEyeMedia
    VideoEyeInfrastructure)
add_test(NAME Mp4SampleTableTests COMMAND test_mp4_sample_table)

# =================================================
# 测试 12：ISOBMFF 真实解析路径 (utils::IsobmffParser)
# 说明: 内存里拼一个最小合法的 MP4 再落盘解析，覆盖 stts/ctts/stz2 的字节级读取。
#       与测试 11 互补 —— 那边只测 Validate() 的静态校验，看不见解析阶段的问题。
# =================================================
videoeye_add_test(test_isobmff_parser
    unit/test_isobmff_parser.cpp
)
target_link_libraries(test_isobmff_parser PRIVATE VideoEyeMedia)
add_test(NAME IsobmffParserTests COMMAND test_isobmff_parser)

# =================================================
# 测试 13：H.264 码流解析 (profile/level 名称 + SPS/PPS + extradata 格式识别)
# 说明: 纯 stdlib，不需要 Qt / FFmpeg。
# =================================================
videoeye_add_test(test_h264_bitstream_parser
    unit/test_h264_bitstream_parser.cpp
)
target_link_libraries(test_h264_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME H264BitstreamParserTests COMMAND test_h264_bitstream_parser)

# =================================================
# 测试 14：HEVC 码流解析 (profile/tier/level 名称 + VPS/SPS/PPS + hvcC 识别)
# =================================================
videoeye_add_test(test_hevc_bitstream_parser
    unit/test_hevc_bitstream_parser.cpp
)
target_link_libraries(test_hevc_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME HevcBitstreamParserTests COMMAND test_hevc_bitstream_parser)

# =================================================
# 测试 15：BitstreamAnalyzer（容器侧快照 + 容器/码流对比分级）
# 说明: 这是「参数集解析」页的数据来源。只需要 FFmpeg 头文件（AVCodecID 枚举），
#       不调用任何 avcodec 函数，因此不必链接 FFmpeg 库。
#       带内参数集（InBandParameterSets）也在这里测：它和 extradata 入口共用
#       同一套解析器，只是"数据从哪来"不同。
# =================================================
videoeye_add_test(test_bitstream_analyzer
    unit/test_bitstream_analyzer.cpp
)
target_link_libraries(test_bitstream_analyzer PRIVATE VideoEyeCodec)
target_compile_definitions(test_bitstream_analyzer PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME BitstreamAnalyzerTests COMMAND test_bitstream_analyzer)

# =================================================
# 测试 16：AV1 码流解析（序列头 OBU + av1C 配置记录）
# 说明: 与测试 13/14 同构，比特流由 _smoke/gen_av1_seqhdr.py 逐位生成。
# =================================================
videoeye_add_test(test_av1_bitstream_parser
    unit/test_av1_bitstream_parser.cpp
)
target_link_libraries(test_av1_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME Av1BitstreamParserTests COMMAND test_av1_bitstream_parser)

# =================================================
# 测试 17：VVC (H.266) 码流解析（VPS/SPS/PPS + vvcC 记录 + NAL header 位域）
# 说明: VVC 的 NAL type 在第 2 字节高 5 位，和 HEVC 完全不同 —— 这一条
#       单独有测试兜底，避免以后改 ExtradataParser 时静默读错类型。
# =================================================
# =================================================
# 测试 18：HLS / DASH 流媒体包解析与校验
# 说明: 纯 stdlib，不需要 Qt / FFmpeg。
#       SegmentQcAnalyzer 会链到 Mp4SampleTableAnalyzer（fMP4 分片探测走自研
#       IsobmffParser），那一支同样不含 Qt，只是多了 Logger。
#       临时文件用 std::filesystem 造在 TEMP 下。
# =================================================
videoeye_add_test(test_streaming_package
    unit/test_streaming_package.cpp
)
target_link_libraries(test_streaming_package PRIVATE
    VideoEyeAnalysisPackage
    VideoEyeMedia
    VideoEyeInfrastructure)
add_test(NAME StreamingPackageTests COMMAND test_streaming_package)

# =================================================
# 测试 18c：HLS / DASH 的业务语义标签（广告 / 墙钟 / 快进档 / DRM / 事件流）
# 说明: 与 test_streaming_package 分工 —— 那份守"分片与码率阶梯"，这份守
#       "时间轴与业务标记"（EXT-X-DATERANGE / PROGRAM-DATE-TIME / I-FRAME-STREAM-INF /
#       START / SKIP，以及 DASH 的 ContentProtection / UTCTiming / EventStream /
#       Role / EssentialProperty）。纯文本解析，不需要任何媒体文件。
# =================================================
videoeye_add_test(test_streaming_descriptors
    unit/test_streaming_descriptors.cpp
)
target_link_libraries(test_streaming_descriptors PRIVATE VideoEyeAnalysisPackage)
add_test(NAME StreamingDescriptorTests COMMAND test_streaming_descriptors)

# =================================================
# 测试 18b：AnalysisEngine 的失败终态一致性（复查 P2）
# 说明: 断言失败分支把 scan_status 改成 Failed —— 它的默认值是 Complete，
#       只发 on_failed 不动状态会让"回调说失败、结果对象说完成"同时成立。
#       失败分支不走 on_finished，所以结果对象只能靠 Run() 的 out_result 出参取。
#       清单分支（解析失败）不需要真实媒体文件；打开失败那条用"文件不存在"触发。
# =================================================
videoeye_add_test(test_streaming_scan_status
    unit/test_streaming_scan_status.cpp
)
target_link_libraries(test_streaming_scan_status PRIVATE VideoEyeAnalysis)
add_test(NAME StreamingManifestScanStatusTests COMMAND test_streaming_scan_status)

# =================================================
# 测试 19：流媒体包 QC 规则（QcRuleEngine 的 container.hls.* / container.dash.* /
#          container.streaming.* 三个前缀分支）
# 说明: 依赖清单与测试 10（色彩/HDR 规则）同构，再叠加三个清单分析器。
# =================================================
videoeye_add_test(test_streaming_qc_rules
    unit/test_streaming_qc_rules.cpp
)
target_link_libraries(test_streaming_qc_rules PRIVATE VideoEyeAnalysisPackage VideoEyeQcRules)
add_test(NAME StreamingQcRulesTests COMMAND test_streaming_qc_rules)

# =================================================
# 测试 19a：流媒体清单 → QC 报告 端到端回归（真实 AnalysisEngine 路径）
# 说明: 清单分支不经过 AnalysisResultAssembler，必须自己落 Streaming 维度，否则
#       DimensionExecuted(Streaming) 恒 false：流媒体问题进不了报告（①），合法清单
#       还被 container.missing_video/audio 误报扣分（②）。本测试用真实引擎跑临时
#       清单 + QcRuleEngine::Evaluate，把这条链整个钉住。需要引擎（VideoEyeAnalysis）
#       与规则（VideoEyeQcRules）同时在位，与 test_audio_qc_rules 同构。
# =================================================
videoeye_add_test(test_streaming_qc_report
    unit/test_streaming_qc_report.cpp
)
target_link_libraries(test_streaming_qc_report PRIVATE VideoEyeAnalysis VideoEyeQcRules)
add_test(NAME StreamingQcReportTests COMMAND test_streaming_qc_report)

# =================================================
# 测试 19a-real：真实 HLS / DASH fMP4 包的探测层回归
# 说明: 合成清单（test_streaming_qc_rules）的分片是空字节，测不到 fMP4 探测层 ——
#       ProbeFmp4Segment 读 tfdt 起点时间、读 trun/tfhd 的 sample_flags 实证关键帧
#       （KeyframeEvidence::SyncFlag，而非按 CMAF 约定假定的 Declared）。这里用
#       ffmpeg 真编出来的小包（tests/corpus/streaming/real_{hls,dash}_fmp4）把探测层
#       钉住。语料由 generate_real_corpus.py 生成（RealCorpusCheck 门禁守其结构），
#       缺失时测试自己 SKIP。分析器纯 C++（不碰 Qt/FFmpeg），只链 VideoEyeAnalysisPackage。
# =================================================
videoeye_add_test(test_streaming_real_package
    unit/test_streaming_real_package.cpp
)
target_compile_definitions(test_streaming_real_package PRIVATE
    VIDEOEYE_STREAMING_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/streaming")
target_link_libraries(test_streaming_real_package PRIVATE VideoEyeAnalysisPackage)
add_test(NAME StreamingRealPackageTests COMMAND test_streaming_real_package)

# =================================================
# 测试 19b：MPEG-TS 传输层 QC 规则（container.ts.* 前缀分支）
# 说明: 规则只读 AnalysisResult::ts_transport，样本全部手工构造 —— 不需要真实
#       TS 文件。「解析器算得对不对」在 test_container_structure_analyzers 里测，
#       这里只测「规则有没有把数字转成报告、级别与阈值对不对」。
# =================================================
videoeye_add_test(test_container_ts_qc_rules
    unit/test_container_ts_qc_rules.cpp
)
target_link_libraries(test_container_ts_qc_rules PRIVATE VideoEyeQcRules)
add_test(NAME ContainerTsQcRulesTests COMMAND test_container_ts_qc_rules)

# =================================================
# 测试 19d：MPEG-TS PES 载荷级（最长无 IDR / PID 断流）
# 说明: 只读 PES 头看不出"一路没有 IDR"和"某个 PID 中途断了"。样本是手工构造的
#       TS（PAT + PMT + 视频/音频 PES 序列），不需要真实媒体文件。
# =================================================
videoeye_add_test(test_ts_pes_payload
    unit/test_ts_pes_payload.cpp
)
target_link_libraries(test_ts_pes_payload PRIVATE VideoEyeAnalysisPackage)
add_test(NAME TsPesPayloadTests COMMAND test_ts_pes_payload)

# =================================================
# 测试 19c：AVI / FLV / ASF / OGG 容器级 QC 规则
# 说明: 规则只读 AnalysisResult::container_diagnostics，样本全部手工构造 ——
#       不需要真实媒体文件。「解析器算得对不对」在 test_container_structure_analyzers 里测。
# =================================================
videoeye_add_test(test_container_legacy_qc_rules
    unit/test_container_legacy_qc_rules.cpp
)
target_link_libraries(test_container_legacy_qc_rules PRIVATE VideoEyeQcRules)
add_test(NAME ContainerLegacyQcRulesTests COMMAND test_container_legacy_qc_rules)

# =================================================
# 测试 19c-2：纯音频容器 QC 规则（container.wav/flac/mpeg_audio/aiff/caf.*）
# 说明: 与 legacy 容器测试同构 —— 规则只读 AnalysisResult::container_diagnostics，
#       样本手工构造，不需要真实音频资产。
# =================================================
videoeye_add_test(test_container_audio_qc_rules
    unit/test_container_audio_qc_rules.cpp
)
target_link_libraries(test_container_audio_qc_rules PRIVATE VideoEyeQcRules)
add_test(NAME ContainerAudioQcRulesTests COMMAND test_container_audio_qc_rules)

# =================================================
# 测试 19d：扩展名与实际容器不符（container.extension_mismatch）
# 说明: 这条规则的判错方向是"对着正常文件报扩展名不符"，所以既要钉住别名表，
#       也要钉住「FormatDetector 的扩展名表里每一条都被本测试登记过」。
#       为此把 FormatDetector.cpp 直接编进来（它只依赖 Qt6::Core），
#       VideoEyeQcRules 本身仍然不带 Qt / FFmpeg 依赖。
# =================================================
videoeye_add_test(test_container_extension_mismatch
    unit/test_container_extension_mismatch.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/orchestration/FormatDetector.cpp
)
target_link_libraries(test_container_extension_mismatch PRIVATE VideoEyeQcRules Qt6::Core)
add_test(NAME ContainerExtensionMismatchTests COMMAND test_container_extension_mismatch)

# =================================================
# 测试 19d-2：图片解复用器白名单的可解码性守护
# 说明: core/domain/model/ImageDemuxer.h 的白名单靠一条人工约定活着 ——
#       「只登记既有 demuxer 又有 decoder 的格式」。没有守护时，换一版 FFmpeg
#       （裁掉 jxl / exr / qoi 解码器）的后果是：仍被判成图片输入、QC 豁免照旧，
#       但画面永远出不来，且没有任何测试会红。
#       这里遍历白名单逐个断言解复用器与代表性解码器齐备，并钉住
#       静图/动图判定（静图不能显示占位帧率）与渲染预算边界。
# =================================================
videoeye_add_test(test_image_demuxer_whitelist
    unit/test_image_demuxer_whitelist.cpp
)
target_link_libraries(test_image_demuxer_whitelist PRIVATE
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil)
add_test(NAME ImageDemuxerWhitelistTests COMMAND test_image_demuxer_whitelist)

# =================================================
# 测试 19d-2：图片方向元数据解析（JPEG / TIFF / PNG / WebP / HEIF）
# 说明: 只读元数据，样本在内存里手工构造。方向值错一位就是"竖拍照片横着显示"，
#       而这种错误在界面测试里几乎看不出来（像素是对的、朝向是错的）。
# =================================================
videoeye_add_test(test_image_orientation
    unit/test_image_orientation.cpp
)
target_link_libraries(test_image_orientation PRIVATE VideoEyeDomain)
add_test(NAME ImageOrientationTests COMMAND test_image_orientation)

# =================================================
# 测试 19d-3：EXIF 方向 → QTransform 的像素级换算
# 说明: 3x2 唯一色图，按 EXIF 定义逐像素核对"源点落到哪个目标点"。
#       5/7（转置/反转置）与 6/8 都交换宽高，只测尺寸区分不出来。
# =================================================
videoeye_add_test(test_image_orientation_transform
    unit/test_image_orientation_transform.cpp
)
target_link_libraries(test_image_orientation_transform PRIVATE
    VideoEyeDomain Qt6::Gui)
add_test(NAME ImageOrientationTransformTests COMMAND test_image_orientation_transform)

# =================================================
# 测试 19d-4：目录内同族图片枚举（图片翻页 / 图片序列的底座）
# 说明: 自然序、成员判定、UTF-8 文件名、整目录枚举。最后一条把
#       kImageFileExtensions 与 FormatDetector 的扩展名表钉在一起 ——
#       "序列里列出来、打开对话框里却选不中"这种错配只能在这里判红。
#       临时目录现场创建，不依赖仓库样本。
# =================================================
videoeye_add_test(test_image_folder_scan
    unit/test_image_folder_scan.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/analysis/orchestration/FormatDetector.cpp
)
target_link_libraries(test_image_folder_scan PRIVATE
    VideoEyeDomain Qt6::Core)
add_test(NAME ImageFolderScanTests COMMAND test_image_folder_scan)

# =================================================
# 测试 19d-5：画面缩放 / 1:1 / 平移（VideoWidget）
# 说明: 倍率是"相对适应窗口"的倍数，1:1 是反算出来的 1/适应比例。
#       锚点缩放、平移边界、真实绘制（放大后四边不许露背景）都在这里钉住。
#       需要 QApplication + 真实 QWidget 几何，用 offscreen 平台跑。
# =================================================
# AUTOMOC: 这里直接编 ui/main_window/VideoWidget.cpp，两个 Q_OBJECT 类的 moc 必须
# 由本目标自己生成（名单制不认新目标，不加这个关键字就会 LNK2019 staticMetaObject）。
videoeye_add_test(test_video_widget_zoom AUTOMOC
    unit/test_video_widget_zoom.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/VideoWidget.cpp
)
target_link_libraries(test_video_widget_zoom PRIVATE
    VideoEyePlayback
    VideoEyeInfrastructure
    Qt6::Widgets)
add_test(NAME VideoWidgetZoomTests COMMAND test_video_widget_zoom)
set_tests_properties(VideoWidgetZoomTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 19d-6：图片序列预览（一个目录的成品图片按帧率播放）
# 说明: 这条路径不走 FFmpeg（一帧一次 QImageReader + 方向变换），所以重点在
#       "什么时候拒绝打开 / 帧号边界 / 控制栏契约"，而不是解码正确性。
#       图片用 QImage::save 现场生成，不依赖样本与图片插件（png 是 Qt 内置）。
# =================================================
videoeye_add_test(test_image_sequence_player AUTOMOC
    unit/test_image_sequence_player.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/ImageSequencePlayer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/ControlBarWidget.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/VideoWidget.cpp
)
target_link_libraries(test_image_sequence_player PRIVATE
    VideoEyePlayback
    VideoEyeInfrastructure
    Qt6::Widgets)
add_test(NAME ImageSequencePlayerTests COMMAND test_image_sequence_player)
set_tests_properties(ImageSequencePlayerTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 19d-7：PlayerPanel 的「图片序列」接线
# 说明: 序列组件自己的边界已由 19d-6 覆盖；这里只验证协调层把它接上了 ——
#       打开后进入序列模式、停止后退出、点「下一帧」进度条真的走（跨组件端到端）。
#       被测对象是 PlayerPanel 本体，链 VideoEyeUi（moc 也只有那一份）。
# =================================================
videoeye_add_test(test_player_panel_image_mode unit/test_player_panel_image_mode.cpp)
target_link_libraries(test_player_panel_image_mode PRIVATE
    VideoEyeUi
    VideoEyeUiTheme
    VideoEyePlayback
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME PlayerPanelImageModeTests COMMAND test_player_panel_image_mode)
set_tests_properties(PlayerPanelImageModeTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 19e：MKV / WebM 容器级体检与 QC 规则（container.mkv.*）
# 说明: 两层。扫描器层造最小 MKV 字节流（临时文件），验证元素级顺序扫描的
#       Cluster 时间轴 / Cues / CodecPrivate / unknown-size 边界；
#       规则层手工构造 MkvDiagnostics，验证报告口径与门控。
#       只链 VideoEyeQcRules + VideoEyeAnalysisPackage —— 两者都不带 Qt / FFmpeg。
# =================================================
videoeye_add_test(test_container_mkv_qc_rules
    unit/test_container_mkv_qc_rules.cpp
)
target_link_libraries(test_container_mkv_qc_rules PRIVATE VideoEyeQcRules VideoEyeAnalysisPackage)
# 语料里那两个"专门造的坏样本"（unknown-size / 截断）用来验证扫描器在 ffmpeg 产出的
# 真实字节上成立 —— 合成样本与解析实现同源，光靠它们测不出两边一起错。
target_compile_definitions(test_container_mkv_qc_rules PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME ContainerMkvQcRulesTests COMMAND test_container_mkv_qc_rules)

# =================================================
# 测试 20b：MXF / MPEG-PS 容器级 QC（container.mxf.* / container.ps.*）
# 说明: MxfStructureAnalyzer 合成 KLV 字节流（分区 / Primer / Index / 片尾 RIP /
#       截断 / 重同步）；MpegPsStructureAnalyzer 合成 Pack Header + PSM + PES + End Code，
#       其中"B 帧 PTS 回退不算时间戳回退"是这组规则最容易写错的地方。
#       只链 VideoEyeQcRules + VideoEyeAnalysisPackage —— 两者都不带 Qt / FFmpeg。
# =================================================
videoeye_add_test(test_container_mxf_ps_qc_rules
    unit/test_container_mxf_ps_qc_rules.cpp
)
target_link_libraries(test_container_mxf_ps_qc_rules PRIVATE VideoEyeQcRules VideoEyeAnalysisPackage)
# 真实 muxer 产出的 MXF / VOB：合成字节与解析实现同源，只有真实样本能证明
# "有 Footer / 有 RIP / 时间戳单调"这些正面结论真的成立。
target_compile_definitions(test_container_mxf_ps_qc_rules PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME ContainerMxfPsQcRulesTests COMMAND test_container_mxf_ps_qc_rules)

# =================================================
# 测试 21：视觉缺陷检测（黑场 / 冻结 / 马赛克 / 模糊 / 闪烁 / 曝光 / 色偏 / 梳齿 / 黑边）
# 说明: VisualDefectAnalyzer 只吃 model::FrameSample 里的降采样像素，不依赖 FFmpeg（
#       AVFrame -> FrameSample 的缩放在 QualityAnalyzer::BuildSample），所以这里全部用
#       合成图，不需要任何真实媒体文件。
# =================================================
videoeye_add_test(test_visual_defect
    unit/test_visual_defect.cpp
)
target_link_libraries(test_visual_defect PRIVATE VideoEyeAnalysisQuality)
# StopWorker() 在"工作线程没按时响应停止"时会打一条 ERROR —— 那是这类问题唯一的可观测
# 出口: 它跑在析构路径上, 不适合抛异常, 调用方也普遍不查返回值。这条依赖由
# VideoEyeAnalysisQuality 的 PRIVATE 边（VideoEyeInfrastructure）传递过来。
add_test(NAME VisualDefectTests COMMAND test_visual_defect)

# =================================================
# 测试 22：字幕 / 时码 / SCTE-35 解析与校验（功能 9）
# 说明: SRT/ASS/WebVTT/tx3g 的文本解析、SMPTE 时码换算（含 drop-frame）、
#       SCTE-35 splice_info_section 位流解析全部是纯逻辑，用合成输入验证；
#       唯一需要 FFmpeg 的是 ParsePacketPayload 里的 codec id 分派，
#       所以这个目标要链 avcodec/avformat。
# =================================================
videoeye_add_test(test_subtitle_timecode_aux
    unit/test_subtitle_timecode_aux.cpp
)
target_link_libraries(test_subtitle_timecode_aux PRIVATE VideoEyeAnalysis)
add_test(NAME SubtitleTimecodeAuxTests COMMAND test_subtitle_timecode_aux)

# =================================================
# 测试 23：字幕 / 时码 / 章节 / SCTE-35 的 QC 规则（subtitle.* / timecode.* /
#          chapter.* / scte35.*）
# 说明: 测的是"分析器发现的问题有没有被规则引擎转成报告条目、级别对不对"。
#       规则表被人改了 id 或严重度时，只有这一层能发现。
# =================================================
videoeye_add_test(test_aux_qc_rules
    unit/test_aux_qc_rules.cpp
)
target_link_libraries(test_aux_qc_rules PRIVATE VideoEyeQcRules)
add_test(NAME AuxQcRulesTests COMMAND test_aux_qc_rules)

# =================================================
# 测试 20：VVC (H.266) 码流解析（VPS/SPS/PPS + vvcC 记录 + NAL header 位域）
# 说明: VVC 的 NAL type 在第 2 字节高 5 位，和 HEVC 完全不同 —— 这一条
#       单独有测试兜底，避免以后改 ExtradataParser 时静默读错类型。
# =================================================
videoeye_add_test(test_vvc_bitstream_parser
    unit/test_vvc_bitstream_parser.cpp
)
target_link_libraries(test_vvc_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME VvcBitstreamParserTests COMMAND test_vvc_bitstream_parser)

# =================================================
# 测试 20-B：VVC 帧级显示顺序（picture header 里的 POC）
# 说明: VVC 的 POC 不在 slice_header 里，而在 PH（NAL 19）里，或内联在
#       slice header 开头。合成样本按 H.266 7.3.2.8 / 7.3.2.9 / 8.3.1 /
#       8.1.3 逐位构造，重点钉住四件事：
#         * PH 开头两位无条件存在、pps_id 是 ue(v)；
#         * IDR 也有 ph_pic_order_cnt_lsb（与 HEVC 相反）；
#         * 中间的 CRA 不复位 POC；前导图像（RADL/RASL=2/3）不算重排；
#         * 地址宽度不可证为 0 时 slice_type 记未知，不猜。
#       畸形码流另有一组确定性语料（tests/corpus/codec/vvc_*.bin）。
# =================================================
videoeye_add_test(test_vvc_frame_order_tracker
    unit/test_vvc_frame_order_tracker.cpp
)
target_link_libraries(test_vvc_frame_order_tracker PRIVATE VideoEyeAnalysis)
add_test(NAME VvcFrameOrderTrackerTests COMMAND test_vvc_frame_order_tracker)

# =================================================
# 测试 20-C：VVC 帧级 slice（sh_slice_type / sh_qp_delta）
# 说明: 参数集直接以结构体注入，变量只剩 slice_header 的字段顺序与"哪些位真的
#       存在"——地址宽度（tile/subpic）、sh_extra_bit、IRAP 的 no_output 位、
#       定长的 ALF 段，以及 QP 应该被拒绝的四条边界（非 I / delta 在 PH /
#       LMCS / 显式缩放矩阵 / RPL 在 slice 里）。
# =================================================
videoeye_add_test(test_vvc_slice_header
    unit/test_vvc_slice_header.cpp
)
target_link_libraries(test_vvc_slice_header PRIVATE VideoEyeAnalysis)
add_test(NAME VvcSliceHeaderTests COMMAND test_vvc_slice_header)

# =================================================
# 测试 23-A2：slice/SEI 摘要文案（纯 model 层）
#
# QP 的 min/max/avg 只对「成功解出 QP 的那部分 slice」成立。把分母吞掉，
# QP=[22,34] avg=26.7 就会被读成全片逐帧曲线 —— 而 VVC 上"1 个 IDR 有 QP、
# 52 个 P/B 没有"是常态。这里守的就是这句分母、以及"QP 不可用"必须带上
# 具体原因（不是一律写"缺少 PPS 基准"）。
# =================================================
videoeye_add_test(test_slice_sei_summary
    unit/test_slice_sei_summary.cpp
)
target_link_libraries(test_slice_sei_summary PRIVATE VideoEyeDomain)
add_test(NAME SliceSeiSummaryTests COMMAND test_slice_sei_summary)

# =================================================
# 测试 23-B：VP9 码流解析（关键帧 uncompressed header）
# 说明: VP9 没有参数集，序列配置写在关键帧头部；测试数据由测试文件内的
#       逐位 BitWriter 按规范 6.2 生成，不参考 parser 实现。
# =================================================
videoeye_add_test(test_vp9_bitstream_parser
    unit/test_vp9_bitstream_parser.cpp
)
target_link_libraries(test_vp9_bitstream_parser PRIVATE VideoEyeCodec)
add_test(NAME Vp9BitstreamParserTests COMMAND test_vp9_bitstream_parser)

# =================================================
# 测试 23-C：码流能力门禁判据（Profile / 色度 / 位深）
# 说明: 判据抽成 header-only 就是为了能直接单测。C2 放宽 4:2:2 / 4:4:4
#       之后，贡献流（RExt 4:2:2 10bit）不再被一律判成 Partial。
# =================================================
videoeye_add_test(test_bitstream_capability_rules
    unit/test_bitstream_capability_rules.cpp
)
add_test(NAME BitstreamCapabilityRulesTests COMMAND test_bitstream_capability_rules)

# =================================================
# 测试 23-D：slice header / SEI 自研解析（C4：逐帧 QP + HDR10+/DV/MDCV/CLL/胶片颗粒）
# 说明: 以前这些全靠 FFmpeg 的 packet side data；本套用例从码流字节自己解一遍。
# =================================================
videoeye_add_test(test_video_es_inspector
    unit/test_video_es_inspector.cpp
)
target_link_libraries(test_video_es_inspector PRIVATE VideoEyeCodec)
# VideoEsInspector 内部按 AVCodecID 分支，需要 FFmpeg 的枚举与链接符号
target_link_libraries(test_video_es_inspector PRIVATE FFmpeg::avcodec FFmpeg::avutil)
add_test(NAME VideoEsInspectorTests COMMAND test_video_es_inspector)

# =================================================
# 测试 24：JSON 工具（极简读写，不依赖 Qt / FFmpeg）
# =================================================
videoeye_add_test(test_json
    unit/test_json.cpp
)
target_link_libraries(test_json PRIVATE VideoEyeInfrastructure)
add_test(NAME JsonTests COMMAND test_json)

# =================================================
# 测试 25：QC 模板（内置 5 套 / 序列化往返 / 覆盖项 / 未知规则检测）
# 说明: QcProfile 是纯模型层（只依赖 QcRule 与规则表），无需解码文件。
# =================================================
videoeye_add_test(test_qc_profile
    unit/test_qc_profile.cpp
)
target_link_libraries(test_qc_profile PRIVATE VideoEyeQcRules)
add_test(NAME QcProfileTests COMMAND test_qc_profile)

# =================================================
# 测试 26：批量 QC 扫描（目录发现 / 扩展名过滤 / 取消后无残留线程 / 并发上限）
# 说明: BatchQcRunner 只做调度，用假分析函数即可，不触碰任何媒体文件。
# =================================================
videoeye_add_test(test_batch_qc_runner
    unit/test_batch_qc_runner.cpp
)
target_link_libraries(test_batch_qc_runner PRIVATE VideoEyeQc)
add_test(NAME BatchQcRunnerTests COMMAND test_batch_qc_runner)

# =================================================
# 测试 26c：分析任务登记处（并发额度计数的并发契约）
# 说明: 登记处的全部价值就在"计数准不准" —— 准，派发侧的背压与 max_parallel 才成立；
#       不准（MarkExiting / Release 并发留下残账）则永久偏严。本目标只吃 std::，
#       不链 Qt / FFmpeg，用高频并发把状态转换与计数更新之间的窗口撞出来。
# =================================================
videoeye_add_test(test_analysis_task_registry
    unit/test_analysis_task_registry.cpp
)
target_link_libraries(test_analysis_task_registry PRIVATE VideoEyeQc)
add_test(NAME AnalysisTaskRegistryTests COMMAND test_analysis_task_registry)

# =================================================
# 测试 26b：QcRunner 单文件执行器（生命周期错误路径 / 预算内结算 / 判定放弃后 detach）
#          以及三项等待策略（允许跑多久 / IO 多久无响应 / 取消后等多久）各自的判定
# 说明: 用"垃圾内容 + .mp4 扩展名"的假文件触发引擎打开失败与超时, 不需要真实媒体样本;
#       超时用例返回后测试继续存活, 是 ASan 对"detach 后悬空访问引擎"的回归落点。
# 本目标只链 VideoEyeQc（不带 Qt）—— 同时也是"QC 模块零 Qt 依赖"的编译证据。
# =================================================
videoeye_add_test(test_qc_runner
    unit/test_qc_runner.cpp
)
target_link_libraries(test_qc_runner PRIVATE VideoEyeQc)
# 真实封装样本目录：端到端用例要用它验证 AnalysisEngine -> FillTsTransport
# 这条链路（容器解析器自己的正确性是另一回事，见 ContainerStructureAnalyzerTests）。
target_compile_definitions(test_qc_runner PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME QcRunnerTests COMMAND test_qc_runner)

# =================================================
# 测试 27：双文件对比（转码前后 / 同参数校验）
# 说明: CompareRuns 读 QcRunResult.report 字段即可产生对比行，无需完整 analysis。
# =================================================
videoeye_add_test(test_qc_comparator
    unit/test_qc_comparator.cpp
)
target_link_libraries(test_qc_comparator PRIVATE VideoEyeQcRules)
add_test(NAME QcComparatorTests COMMAND test_qc_comparator)

# =================================================
# 测试 28：报告导出（CSV / JSON / HTML / TXT / PDF 的产物矩阵 + 扩展名 + 批量汇总）
# 说明: 五种格式都不再只断言"文件写出来了" —— JSON 重新解析、CSV 数行与转义、
#       HTML/TXT 查关键字段、PDF 走 tests/support/PdfVerifier 校验对象关系与
#       xref。验证器是纯 std::string 实现，不引入 qpdf / poppler 之类的外部依赖。
# =================================================
videoeye_add_test(test_qc_report_exporter
    unit/test_qc_report_exporter.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../tests/support/PdfVerifier.cpp
)
target_link_libraries(test_qc_report_exporter PRIVATE VideoEyeReporting)
add_test(NAME QcReportExporterTests COMMAND test_qc_report_exporter)

# =================================================
# 测试 28b：报告五格式交叉一致性
# 说明: test_qc_report_exporter 的 5 个 TEST_P 实例各导出一种格式、按格式自查，
#       没有任何跨格式比较语句。这里让同一份 QcExportBundle 落到 5 种格式后
#       各自解析回结构化事实，逐项比对条目序列 / 级别 / 计数 / 五个完整性标志，
#       并专测「空报告的 6 种结论态能否两两区分」。
# =================================================
videoeye_add_test(test_report_format_consistency
    unit/test_report_format_consistency.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../tests/support/PdfVerifier.cpp
)
target_link_libraries(test_report_format_consistency PRIVATE VideoEyeReporting)
add_test(NAME ReportFormatConsistencyTests COMMAND test_report_format_consistency)

# =================================================
# 测试 28c：报告分派一致性（扩展名 ↔ 实际内容）
# 说明: Auto 系列曾把 .pdf 对比写成 TXT、把 .txt/.pdf 汇总写成 CSV/HTML，
#       认不出的扩展名还静默退回 JSON。这里让三个报告家族各导出 5 种扩展名，
#       用不依赖产品代码的识别器按 BOM / 魔数 / 结构标记判实际格式，
#       再校验本家族特征串，防止「格式对了但正文串到别的家族」。
#       另守 ExportReport 便捷入口的五个完整性维度不被压成一个。
# =================================================
videoeye_add_test(test_report_dispatch_consistency
    unit/test_report_dispatch_consistency.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../tests/support/PdfVerifier.cpp
)
target_link_libraries(test_report_dispatch_consistency PRIVATE VideoEyeReporting)
add_test(NAME ReportDispatchConsistencyTests COMMAND test_report_dispatch_consistency)

# =================================================
# 测试 30：诊断结果流转（评审 P0 契约）
# 锁定 AnalysisFacade::SetResult -> result() -> Evaluate 使用同一份结果,
# 防止 DiagnosticsPage 漏写结果导致报告/评分/问题表全部为空。
# =================================================
videoeye_add_test(test_diagnostics_result_flow
    unit/test_diagnostics_result_flow.cpp
)
target_link_libraries(test_diagnostics_result_flow PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeQtAdapters
    VideoEyeAnalysis
    VideoEyeDomain
    # 导出报告 E2E 用 QcReportExporter::ExportReport（诊断页导出按钮的同一条纯函数路径）
    VideoEyeReporting
    Qt6::Core)
# 取消路径用 BlockingTcpEndpoint.h 起本地监听端口，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_diagnostics_result_flow PRIVATE ws2_32)
endif()
add_test(NAME DiagnosticsResultFlowTests COMMAND test_diagnostics_result_flow)

# =================================================
# 测试 31：MediaExporter 错误传播 + 成功路径（评审 P1 / 阶段 1）
# 损坏输入必须上报 ExportError, 绝不误报 ExportFinished;
# 成功路径用 tests/support/TestMediaFactory 现场生成的 H.264+AAC 样本跑通
# remux / 转码 / 音频-only, 并把产物重新交给 FFmpeg 打开验证流数量与帧数。
# 工厂自己要用 avcodec/avformat/swresample 编码，FFmpeg 的 include 与库都从
# VideoEyeExporter 的 PUBLIC 依赖传过来，不必在这里重复列。
# =================================================
videoeye_add_test(test_media_exporter
    unit/test_media_exporter.cpp
)
target_link_libraries(test_media_exporter PRIVATE
    VideoEyeExporter
    videoeye_test_media_factory
    Qt6::Core)
add_test(NAME MediaExporterTests COMMAND test_media_exporter)

# =================================================
# 导出 round-trip：真实语料 + 序列级取证
#
# test_media_exporter 的 18 个用例全在合成小样本上，断言粒度到「帧数 ±1」。
# 这里用仓内 real_*.mp4 跑 remux / 区间裁剪，逐包载荷序列 + PTS/DTS 间隔 +
# 逐帧亮度哈希配对。VE_EXPORT_CORPUS_DIR 打开可选的外部语料批量抽样。
# =================================================
videoeye_add_test(test_export_roundtrip
    unit/test_export_roundtrip.cpp
)
target_link_libraries(test_export_roundtrip PRIVATE
    VideoEyeExporter
    videoeye_test_media_factory
    Qt6::Core)
target_compile_definitions(test_export_roundtrip PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME ExportRoundtripTests COMMAND test_export_roundtrip)

# =================================================
# 测试 38：QtAnalysisController 线程句柄回收（复查 P1-1）
# 说明: 上一轮分析结束的 WorkerExited 被消费后若没有 join，句柄会一直 joinable，
#       于是下一次 StartAnalysis 误判"旧线程还活着"而把请求排进 pending_ 永久等待。
#       用极小 HLS 清单做输入（纯 stdlib 清单解析，快且确定），完整穿过
#       "工作线程 -> 引擎 -> 回调 -> 排队投递" 这条链。不需要 QPA 平台插件。
# =================================================
videoeye_add_test(test_qt_analysis_controller
    unit/test_qt_analysis_controller.cpp
)
target_link_libraries(test_qt_analysis_controller PRIVATE
    VideoEyeQtAdapters
    VideoEyeAnalysis
    VideoEyeDomain
    Qt6::Core)
# 阻塞取消用例用 BlockingTcpEndpoint.h 起本地监听端口，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_qt_analysis_controller PRIVATE ws2_32)
endif()
add_test(NAME QtAnalysisControllerLifecycleTests COMMAND test_qt_analysis_controller)

# =================================================
# 测试 38b: QtAnalysisController 并发取消压力（第三批）
# 说明: 38 只覆盖「一次一个动作」的生命周期；这里压连点取消、取消排队请求、
#       快速开始/取消循环、飞行中析构宿主。共同断言是「终态只还一次」与
#       「收敛必须回到空闲」，对应界面停在“取消中”/关窗口卡住这两类现场。
# =================================================
videoeye_add_test(test_controller_cancel_stress
    unit/test_controller_cancel_stress.cpp
)
target_link_libraries(test_controller_cancel_stress PRIVATE
    VideoEyeQtAdapters
    VideoEyeAnalysis
    VideoEyeDomain
    Qt6::Core)
# 与 38 一样用 BlockingTcpEndpoint.h 起本地监听端口，Windows 需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_controller_cancel_stress PRIVATE ws2_32)
endif()
add_test(NAME ControllerCancelStressTests COMMAND test_controller_cancel_stress)
set_tests_properties(ControllerCancelStressTests PROPERTIES TIMEOUT 300)

# =================================================
# 测试 39：FFmpeg 阻塞 IO 的中断/超时工具（复查 P1-3）
# 说明: core/ffmpeg_io 是叶子模块, 只依赖 FFmpeg 公共头 —— 分析/播放/导出共用它
#       把阻塞中的 avformat_* 踢出来。这里锁定它的判定语义(取消/超时/关闭超时)。
# =================================================
videoeye_add_test(test_ffmpeg_interrupt
    unit/test_ffmpeg_interrupt.cpp
)
target_link_libraries(test_ffmpeg_interrupt PRIVATE VideoEyeFfmpegIo)
add_test(NAME FfmpegInterruptTests COMMAND test_ffmpeg_interrupt)

# =================================================
# 测试 40：换媒体必须终止进行中的导出（复查 P1-2）
# 说明: 用"只监听、从不回包"的本地端口做输入, 让旧导出稳定卡在阻塞 IO 里,
#       再 Open() 一个新文件 —— 要求旧任务被真正终止(新导出请求不会被永久排队),
#       且旧任务的终态信号不得串回新媒体上下文。需要事件循环, 不需要 QPA 平台插件。
# =================================================
videoeye_add_test(test_media_switch_export
    unit/test_media_switch_export.cpp
)
target_link_libraries(test_media_switch_export PRIVATE
    VideoEyePlayback
    Qt6::Core)
add_test(NAME MediaSwitchExportTests COMMAND test_media_switch_export)

# 上面两个用例用 BlockingTcpEndpoint.h 起本地监听端口做"可控阻塞输入"，
# 直接用 winsock，需要显式链 ws2_32（FFmpeg 的导入库不会替我们带进来）。
if(WIN32)
    target_link_libraries(test_media_exporter PRIVATE ws2_32)
    target_link_libraries(test_media_switch_export PRIVATE ws2_32)
endif()

# =================================================
# 测试 42：播放器的事务式异步打开（评审项 6）
#
# 说明: 打开/探测以前跑在 UI 线程上, 网络源/大文件会把界面整段冻住。现在拆成
#       Prepare(后台线程) -> Commit(UI 线程) 两阶段事务。这里锁定三条契约 ——
#       ① OpenResult 的采用/丢弃是原子的 ② OpenAsync 无论成败都恰好一个终态
#       ③ 被后续打开取代的旧结果必须丢弃(不发 OpenFinished)。
#       慢输入用 BlockingTcpEndpoint 造, 需要事件循环, 不需要 QPA 平台插件。
# =================================================
videoeye_add_test(test_player_open_async
    unit/test_player_open_async.cpp
)
target_link_libraries(test_player_open_async PRIVATE
    VideoEyePlayback
    VideoEyeAnalysis
    VideoEyeInfrastructure
    videoeye_test_media_factory
    Qt6::Core Qt6::Gui)
# 裸流总时长估算用例用真实 H.264 语料（无容器时长，正是需要扫描估算的输入）。
target_compile_definitions(test_player_open_async PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
# BlockingTcpEndpoint.h 走 winsock，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_player_open_async PRIVATE ws2_32)
endif()
add_test(NAME PlayerOpenAsyncTests COMMAND test_player_open_async)

# =================================================
# 测试 43：裸流播放时间轴（裸流播放能力审计的回归守护）
#
# 说明: Annex-B ES 的包 pts/dts 恒为 NOPTS，PlaybackClock 拿不到时间基准会全速
#       快放、进度条恒 0。这里用真实裸流语料钉住「能打开 + 确实缺时间戳 + 能
#       解码出帧」，并验证按 packet duration 合成的时间轴能换算成有限的单调秒值；
#       同时反向守护「有真实时间戳的流绝不被合成值污染」。
# =================================================
videoeye_add_test(test_raw_stream_timestamp
    unit/test_raw_stream_timestamp.cpp
)
target_link_libraries(test_raw_stream_timestamp PRIVATE
    FFmpeg::avcodec FFmpeg::avformat FFmpeg::avutil)
target_compile_definitions(test_raw_stream_timestamp PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec"
    VIDEOEYE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME RawStreamTimestampTests COMMAND test_raw_stream_timestamp)

# =================================================
# 测试 44：打开后的探测可信度复核
#
# 说明: 无容器头、又没按约定命名的裸音频会被 FFmpeg 猜成某个 pcm_*/adpcm_* 编码
#       （实测 adpcm_dtk），打开与播放都"成功"但出来是噪声 —— 界面无任何报错。
#       这里把"该不该提示"的判据钉成纯函数：正向覆盖误判场景，反向覆盖所有
#       本来正常的文件，避免一个误报废掉整条提示的可信度。
# =================================================
videoeye_add_test(test_probe_trust
    unit/test_probe_trust.cpp
)
add_test(NAME ProbeTrustTests COMMAND test_probe_trust)

# =================================================
# 测试 41：扫描失败必须复位所有共用页面（复查 P1-4）
#
# 说明: 码率/GOP、音频 QC、色彩/HDR 三页共用同一次扫描，它们的扫描态由面板转发
#       维护；而 DiagnosticsPage 失败时以前只重置自己、**不发任何终态信号** ——
#       于是失败后这三页永远停在"扫描中"（取消按钮亮着、"开始分析"永久禁用），
#       和诊断页显示的"失败"互相矛盾。这里跑一次真实的失败扫描（损坏输入），
#       断言三个页面都回到 Idle，并且一次扫描只产生一个终态事件。
#
# 为什么链 VideoEyeUi: 被测对象是 AnalysisPanel 本体。UI 已独立成静态库，
#   这里只编测试用例源文件并链库，不再把整层 ui/ 重复编进测试 exe —— 同一个
#   Q_OBJECT 类也只有 VideoEyeUi 里那一份 moc。用 offscreen 平台跑，不需要显示器。
# =================================================
videoeye_add_test(test_scan_terminal_state
    unit/test_scan_terminal_state.cpp
)
target_link_libraries(test_scan_terminal_state PRIVATE
    VideoEyeUi
    VideoEyeQtAdapters
    #ReportingPanel 独立成库；AnalysisPanel / MainWindow 都直接引用它，这里补链。
    VideoEyeReportingPanel
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeQc
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME ScanTerminalStateTests COMMAND test_scan_terminal_state)
# 取消路径用例用 BlockingTcpEndpoint.h 起本地监听端口，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_scan_terminal_state PRIVATE ws2_32)
endif()
set_tests_properties(ScanTerminalStateTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 32：EventTimelineView 三个开关的初始状态（评审 P1-4）
# 说明: 控件是在 AnalysisPanel 注入功能开关钩子之前建的，注入后必须回写，
#       否则界面显示「启用分析」而面板里其实是关的。用 offscreen 平台跑，
#       不需要显示器；只构造控件、不渲染，因此直接编 EventTimelineView 的源。
# =================================================
videoeye_add_test(test_event_timeline_view
    unit/test_event_timeline_view.cpp
)
target_link_libraries(test_event_timeline_view PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME EventTimelineViewToggleTests COMMAND test_event_timeline_view)
set_tests_properties(EventTimelineViewToggleTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 37：码流/宏块新组件（评审 P2-8）
# 说明: 与测试 32 同一类坑 —— 「启用分析」控件在组件构造时就建好了，而面板注入
#       feature 钩子发生在那之后，注入时必须把真实状态回写控件。另外守住
#       FramePacketView → StreamOverviewView 的 GOP 摘要桥接：这条链断了不会崩，
#       只会让「最大GOP大小」与 GOP 分布曲线永远停在上一次的值，最难在界面上发现。
#       用 offscreen 平台跑，不需要显示器；这里只编 FramePacketView /
#       StreamOverviewView，四个子页走 VideoEyeUiAnalysisWidgets 库。
# =================================================
videoeye_add_test(test_stream_views
    unit/test_stream_views.cpp
)
# FramePacketView.cpp 直接用 AV_PICTURE_TYPE_* / AV_PKT_FLAG_* / AVMEDIA_TYPE_*
# （FFmpeg 公共常量），这条依赖由 VideoEyeUiAnalysisPages 的 PRIVATE 边提供。
target_link_libraries(test_stream_views PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeInfrastructure
    VideoEyeReporting
    VideoEyeUiCharts
    VideoEyeUiAnalysisWidgets
    FFmpeg::avcodec
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME StreamViewsToggleTests COMMAND test_stream_views)
set_tests_properties(StreamViewsToggleTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 29：FFmpeg 命令工作台（命令行解析 / 指令字典 / 命令解释）
# 说明: 只测"文本 → 参数数组 → 解释"这条链，不启动任何子进程 ——
#       真跑 ffmpeg 依赖机器上有没有装，属于集成验收而不是单元测试。
#       FfmpegProcessRunner 用了 QProcess，所以额外链 Qt6::Core。
# =================================================
videoeye_add_test(test_ffmpeg_command
    unit/test_ffmpeg_command.cpp
)
target_link_libraries(test_ffmpeg_command PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_command PRIVATE Qt6::Core)
add_test(NAME FfmpegCommandTests COMMAND test_ffmpeg_command)

# =================================================
# 测试 30：FFmpeg 进程执行器（QProcess 生命周期）
#
# 说明: 覆盖面是"纯逻辑测试碰不到"的那一层 —— 启动失败怎么报、stdout/stderr
#       有没有分流、点停止时到底有没有往 stdin 写 q、停完会不会误杀下一次运行、
#       工作目录会不会残留。这些都只发生在真实子进程上，光看代码看不出来。
#
#       为什么手工 add_executable 而不是用 videoeye_add_test(): 这个测试文件
#       自己写 main()（子进程模式要在进 gtest 之前接管），而 videoeye_add_test()
#       固定链 GTest::gtest_main，两个 main 会直接冲突。所以这里链 GTest::gtest。
# =================================================
add_executable(test_ffmpeg_process
    unit/test_ffmpeg_process.cpp
)
target_include_directories(test_ffmpeg_process PRIVATE ${TEST_INCLUDE_DIRS})
target_link_libraries(test_ffmpeg_process PRIVATE
    GTest::gtest
    # FfmpegProcessRunner 就在 VideoEyeFfmpegTools 里，别再手列一份源码。
    VideoEyeFfmpegTools
    Qt6::Core)
set_target_properties(test_ffmpeg_process PROPERTIES AUTOMOC ON)
videoeye_set_ffmpeg_rpath(test_ffmpeg_process)
videoeye_register_runtime_target(test_ffmpeg_process ${VIDEOEYE_GTEST_DLLS})
add_test(NAME FfmpegProcessTests COMMAND test_ffmpeg_process)

# =================================================
# 测试 71：FFmpeg 失败诊断（stderr → 人话结论）
#
# 说明: 纯文本匹配，不启动子进程。用例里的原话都是从真实 ffmpeg 输出里抄的，
#       另外专门留了两条负向用例（只有 `Conversion failed!`、以及完全正常的
#       banner+进度行）—— 这一层最容易退化成"见谁都报故障"。
# =================================================
videoeye_add_test(test_ffmpeg_diagnostics
    unit/test_ffmpeg_diagnostics.cpp
)
target_link_libraries(test_ffmpeg_diagnostics PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_diagnostics PRIVATE Qt6::Core)
add_test(NAME FfmpegDiagnosticsTests COMMAND test_ffmpeg_diagnostics)

# =================================================
# 测试 72：FFmpeg 运行前路径预检
#
# 说明: 预检看的是磁盘现状，所以要在 QTemporaryDir 里真造文件；但仍然不启动 ffmpeg。
#       误报和漏报两个方向都有用例 —— 尤其是 `-f lavfi` 的虚拟输入、URL、管道，
#       它们本来就"不在磁盘上"，被拦下来就是纯误报。
# =================================================
videoeye_add_test(test_ffmpeg_preflight
    unit/test_ffmpeg_preflight.cpp
)
target_link_libraries(test_ffmpeg_preflight PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_preflight PRIVATE Qt6::Core)
add_test(NAME FfmpegPreflightTests COMMAND test_ffmpeg_preflight)

# =================================================
# 测试 73：FFmpeg 滤镜串拆解（-vf / -af / -filter_complex）
#
# 说明: 纯字符串解析，不启动 ffmpeg。重点在"切对"：参数里的逗号、标签、@实例名
#       都不能被当成滤镜；括号不配对时必须如实报错而不是尽力拆。
# =================================================
videoeye_add_test(test_ffmpeg_filter_graph
    unit/test_ffmpeg_filter_graph.cpp
)
target_link_libraries(test_ffmpeg_filter_graph PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_filter_graph PRIVATE Qt6::Core)
add_test(NAME FfmpegFilterGraphTests COMMAND test_ffmpeg_filter_graph)

# =================================================
# 测试 74：FFmpeg 场景模板（一键插入的一整条命令）
#
# 说明: 模板是数据，但错的模板会把用户带沟里。除了表结构自洽、占位符替换，
#       每个模板拼出来的行都必须能过本页自己的 ParseCommandLine +
#       AnalyzeCommandStructure（有输入、有输出、结构完整）—— 少一个引号就会翻车。
# =================================================
videoeye_add_test(test_ffmpeg_template
    unit/test_ffmpeg_template.cpp
)
target_link_libraries(test_ffmpeg_template PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_template PRIVATE Qt6::Core)
add_test(NAME FfmpegCommandTemplateTests COMMAND test_ffmpeg_template)

# =================================================
# 测试 75：FFmpeg 运行产出清单（序号模板展开 / 只认磁盘实证）
#
# 说明: 命令里写了输出名 ≠ 文件真的落盘（覆盖被拒、失败早退、-f null - 都不产出）。
#       序号模板 out_%03d.png 指向的是一族文件：既不能 exists，也不能拿去打开，
#       必须展开成第一张实际存在的帧。这一层就是"别骗人"。
# =================================================
videoeye_add_test(test_ffmpeg_run_outputs
    unit/test_ffmpeg_run_outputs.cpp
)
target_link_libraries(test_ffmpeg_run_outputs PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_run_outputs PRIVATE Qt6::Core)
add_test(NAME FfmpegRunOutputsTests COMMAND test_ffmpeg_run_outputs)

# =================================================
# 测试 76：命令文本的两种排版（单行 ↔ 多行）
#
# 说明: 「展开编辑」把长命令摊成多行看，运行前再压回一行。压行/折行一旦改动了
#       字符（丢了引号、压掉引号里的连续空格），命令就变成了另一条，而且不会报错。
#       核心不变量是"折行再压回来，交给解析器后参数数组逐个相同"。
# =================================================
videoeye_add_test(test_ffmpeg_command_text
    unit/test_ffmpeg_command_text.cpp
)
target_link_libraries(test_ffmpeg_command_text PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_command_text PRIVATE Qt6::Core)
add_test(NAME FfmpegCommandTextTests COMMAND test_ffmpeg_command_text)

# =================================================
# 测试 77：展开编辑对话框（折行显示 / 压行回填 / 结构提示 / 运行分支）
#
# 说明: 对话框站在命令输入与执行之间，只做"读改"，写错也不崩 —— 但会把命令
#       悄悄改掉。只编对话框源，解析链走 VideoEyeFfmpegTools。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_ffmpeg_command_editor
    unit/test_ffmpeg_command_editor.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegCommandEditorDialog.cpp
)
target_link_libraries(test_ffmpeg_command_editor PRIVATE
    VideoEyeUiTheme
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FfmpegCommandEditorDialogTests COMMAND test_ffmpeg_command_editor)
set_tests_properties(FfmpegCommandEditorDialogTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 命令框的实时解释与补全
#
# 说明: 边打命令边解释"光标处这个词是干什么的"，并给下一个词的可选补全。位置判断
#       全在 core/ffmpeg/FfmpegCommandInputHint（纯逻辑，不依赖 Widget）；UI 组件只
#       负责提示行、下拉与键盘。两层各测一份：判错位置会让补全把用户写的值换成
#       一条路径，而提示行写错则是纯粹的误导。
# =================================================
videoeye_add_test(test_ffmpeg_command_input_hint
    unit/test_ffmpeg_command_input_hint.cpp
)
target_link_libraries(test_ffmpeg_command_input_hint PRIVATE VideoEyeFfmpegTools Qt6::Core)
add_test(NAME FfmpegCommandInputHintTests COMMAND test_ffmpeg_command_input_hint)

videoeye_add_test(test_ffmpeg_command_input_assist
    unit/test_ffmpeg_command_input_assist.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegCommandInputAssist.cpp
)
target_link_libraries(test_ffmpeg_command_input_assist PRIVATE
    VideoEyeUiTheme
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FfmpegCommandInputAssistTests COMMAND test_ffmpeg_command_input_assist)
set_tests_properties(FfmpegCommandInputAssistTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 78：FFmpeg 媒体探测（`ffmpeg -i` 的 stderr → 流参数快照）
#
# 说明: 纯文本解析，不启动子进程。样本全是真实 ffmpeg 输出的原文，覆盖三层坑：
#       切段（像素格式括号里的逗号）、双层括号（(High) (avc1 / 0x..)）、
#       以及"读不到 ≠ 0"（N/A 时长、0.00 fps、N/A 码率）。
#       另有两条负向用例：流映射行不能算成流、封面图不能算成一路视频。
# =================================================
videoeye_add_test(test_ffmpeg_media_probe
    unit/test_ffmpeg_media_probe.cpp
)
target_link_libraries(test_ffmpeg_media_probe PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_media_probe PRIVATE Qt6::Core)
add_test(NAME FfmpegMediaProbeTests COMMAND test_ffmpeg_media_probe)

# =================================================
# 测试 79：FFmpeg 转换图谱（声明 + 实测 → 变化清单）
#
# 说明: 只测数据层，不画图、不启动 ffmpeg。重点全在"别悄悄说错"：
#       声明不能顶替实测（没探测输出时不许有字段对比）、配对不能想当然（没 -map 就
#       明说按类型顺序配）、被 -map 丢掉的流不能从图上消失。
# =================================================
videoeye_add_test(test_ffmpeg_change_graph
    unit/test_ffmpeg_change_graph.cpp
)
target_link_libraries(test_ffmpeg_change_graph PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_ffmpeg_change_graph PRIVATE Qt6::Core)
add_test(NAME FfmpegChangeGraphTests COMMAND test_ffmpeg_change_graph)

# =================================================
# 测试 80：转换图谱画布（几何 / 命中 / 导出）
#
# 说明: 只编画布源，不 new 主窗口、不启动 ffmpeg。断言全在 Visual 列表上，不比像素：
#       每个元素中心点必须命中它自己（画的和点的是一回事）、空图不产 SVG、
#       被丢弃的流不能画成空白输出节点。
# =================================================
videoeye_add_test(test_ffmpeg_change_graph_view
    unit/test_ffmpeg_change_graph_view.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegChangeGraphView.cpp
)
target_link_libraries(test_ffmpeg_change_graph_view PRIVATE
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FfmpegChangeGraphViewTests COMMAND test_ffmpeg_change_graph_view)
set_tests_properties(FfmpegChangeGraphViewTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 81：音视频格式转换的计划拼装（容器/编码/质量 → argv）
#
# 说明: 纯逻辑，不启动 ffmpeg、不建临时媒体。用例盯着三件事：
#       每个容器的默认编码与 faststart/滤镜该不该出现；不该成立的组合（webm+H.264、
#       输入输出同一路径、流复制配缩放）必须被拒且不留半条命令；
#       以及能力表与校验的一致性 —— 下拉里列出来的都能跑，没列出来的都跑不了。
# =================================================
videoeye_add_test(test_format_conversion
    unit/test_format_conversion.cpp
)
target_link_libraries(test_format_conversion PRIVATE VideoEyeFfmpegTools)
target_link_libraries(test_format_conversion PRIVATE Qt6::Core)
add_test(NAME FormatConversionTests COMMAND test_format_conversion)

# =================================================
# 测试 82：格式转换页的参数联动
#
# 说明: offscreen 构造页面，只断言控件状态与命令预览，不启动 ffmpeg（源探测在
#       editingFinished 才触发，setText 不会起进程）。盯的是"联动错了也看不出来"
#       的那几处：换容器要换扩展名、WebM 里不该有 H.264、纯音频容器锁视频、
#       流复制时缩放/帧率必须归位（-vf 与 -c:v copy 互斥）。
# =================================================
videoeye_add_test(test_conversion_panel
    unit/test_conversion_panel.cpp
)
target_link_libraries(test_conversion_panel PRIVATE
    VideoEyeUi
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ConversionPanelTests COMMAND test_conversion_panel)
set_tests_properties(ConversionPanelTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 31：报告页助手（导出路径唯一性 / 不可写目录导出失败 / 线程回收 / 扫描状态映射）
# 说明: ReportingPanel 的导出与线程逻辑抽到 ui/reporting_panel/{report_path,analysis_task}.h，
#       这里只测纯逻辑，不需要 Qt 事件循环或真实媒体文件。QcRuleEngine 的扫描状态映射
#       扫描状态映射读 QcRuleEngine 的规则表，所以链 VideoEyeReporting（它带 Qc）。
# =================================================
videoeye_add_test(test_reporting_helpers
    unit/test_reporting_helpers.cpp
)
target_link_libraries(test_reporting_helpers PRIVATE VideoEyeReporting
    VideoEyeQc)
target_link_libraries(test_reporting_helpers PRIVATE Qt6::Core)
add_test(NAME ReportingHelpersTests COMMAND test_reporting_helpers)

# =================================================
# 测试 33：报告页关闭时仍有阻塞任务（评审第 5 项）
# 说明: 面板的关停路径（取消 + alive=false + 带预算回收）过去零覆盖，而它是 ui/ 里
#       唯一带后台线程的一页 —— 卡在阻塞 IO 上关界面，历史上是"无限等待"级别的缺陷。
#       面板已从 ui/*.cpp 剔出成 VideoEyeReportingPanel（Q_OBJECT 类编两份 = ODR 违规），
#       测试才能把它链进来。跑这个用例要 offscreen 平台，见下面的 ENVIRONMENT。
# =================================================
videoeye_add_test(test_reporting_panel_lifecycle
    unit/test_reporting_panel_lifecycle.cpp
)
target_link_libraries(test_reporting_panel_lifecycle PRIVATE
    VideoEyeReportingPanel
    Qt6::Widgets
)
# BlockingTcpEndpoint.h 走 winsock，Windows 上需要显式 ws2_32（FFmpeg 的导入库不带它）。
if(WIN32)
    target_link_libraries(test_reporting_panel_lifecycle PRIVATE ws2_32)
endif()
add_test(NAME ReportingPanelLifecycleTests COMMAND test_reporting_panel_lifecycle)
set_tests_properties(ReportingPanelLifecycleTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 34：「报告与批量 QC」页的布局回归
# 说明: 上一轮给分析页 14 页补了逐 tab 的几何守卫（test_analysis_page_layout），
#       但这一页不在 AnalysisPageCatalog 里 —— 它由 MainWindow 直接 new，是全项目
#       控件最多、却零几何覆盖的一片。"控件建了但漏 addWidget → 停在 100x30@(0,0)
#       压在页头上叠字"那个手误在这一页完全没人守。
#
#       判据（重叠 / 默认几何 / 逐 tab）与阈值复用 tests/support/WidgetLayoutScan.h，
#       与分析页用例是同一份，不另抄一套。
#       面板自带后台任务协调器，但本用例只 new 面板 + 直接调 BatchScanView 的
#       BeginScan/AppendResult，不跑分析、不扫目录 —— 仍然是纯布局用例。
# =================================================
videoeye_add_test(test_reporting_panel_layout
    unit/test_reporting_panel_layout.cpp
)
target_link_libraries(test_reporting_panel_layout PRIVATE
    VideoEyeReportingPanel
    Qt6::Widgets
)
add_test(NAME ReportingPanelLayoutTests COMMAND test_reporting_panel_layout)
set_tests_properties(ReportingPanelLayoutTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 35：维度状态聚合（FinalizeDimensionStatus 到底把哪些算成"跑过"）
# 说明: test_dimension_status.cpp 测的是 DimensionStatus 结构自身的口径，
#       test_analysis_pipeline_edges.cpp 只验"dimensions 是权威口径"用音频位流一个维度。
#       "每个维度都被填进去了吗""某类事实算不算这个维度跑过"长期零覆盖。
#
#       立门时抓到的真问题：ContainerDiagnosticsInfo 有 7 个成员
#       （avi/flv/asf/ogg/mkv/mxf/mpeg_ps），枚举注释与 QcRuleEngine 注释也都写 7 种，
#       唯独聚合只看前 5 个 —— MXF / MPEG-PS 文件的 container.* 规则照常报缺陷，
#       报告里「容器体检」却写着"不是 AVI/FLV/ASF/OGG/MKV 容器，未执行"。
# =================================================
videoeye_add_test(test_dimension_aggregation
    unit/test_dimension_aggregation.cpp
)
target_link_libraries(test_dimension_aggregation PRIVATE VideoEyeAnalysis)
add_test(NAME DimensionAggregationTests COMMAND test_dimension_aggregation)



# =================================================
# 测试 32：七个容器结构分析器的参数化健壮性（评审第 10 项）
# 说明: Asf / Avi / Flv / Ogg / Ts / MpegPs / Mxf 的 Analyze() 签名完全一致，却长期零覆盖。
#       这里用 TEST_P 跑"七分析器 × 三种输入"：文件不存在 / 魔数对不上 /
#       最小合法文件。样本字节全部内存合成，不依赖任何真实媒体文件。
#
#       只链 VideoEyeAnalysisPackage（叶子库）而不是整个 VideoEyeAnalysis:
#       解析器只依赖 domain 的值类型与 infrastructure 的取消/日志，链整层会把 FFmpeg
#       和一众分析器拖进来；叶子库已把这份解析器源码只编一份，这里不必再手列 .cpp。
#       Ogg 不校验魔数（刻意的容错），单独一个用例把这个差异固化下来。
# =================================================
videoeye_add_test(test_container_structure_analyzers
    unit/test_container_structure_analyzers.cpp
)
target_link_libraries(test_container_structure_analyzers PRIVATE
    VideoEyeAnalysisPackage Qt6::Core VideoEyeDomain)
# 真实封装样本（tests/corpus/container/real_*.{ts,m2ts,avi,ogg}）的目录。
# 上面那批畸形样本只能证明"解析器不崩"，证明不了"真实文件上算出来的数是对的"。
target_compile_definitions(test_container_structure_analyzers PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container"
    VIDEOEYE_AUDIO_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/audio")
add_test(NAME ContainerStructureAnalyzerTests COMMAND test_container_structure_analyzers)
# =================================================
# 测试 34：ContainerStructureAnalyzer 四条分发路径的取消传播（复查 P2）
# 说明: EBML(MKV/WebM) 这一路以前没把取消令牌传给 ExtractEbmlStreamInfo, valid 在
#       它返回后立刻置位, 元素计数递归连一次检查都没有 —— 取消只有恰好落在
#       EbmlAnalyzer 自己的循环里才生效。这里把 MP4 / MKV / HLS / DASH 压成同一组
#       断言: 取消后不得产出 valid 结果、不得回退 FFmpeg、且取消必须发生在格式分派
#       之后(否则测到的只是入口守卫)。取消点由"不取消跑一遍"的耗时校准, 不靠固定
#       sleep —— 免得快机器/慢机器上落点漂移。
#       样本全部内存合成后落盘, 不依赖任何真实媒体文件。
# =================================================
videoeye_add_test(test_container_cancel_paths
    unit/test_container_cancel_paths.cpp
)
target_link_libraries(test_container_cancel_paths PRIVATE VideoEyeAnalysis Qt6::Core)
add_test(NAME ContainerCancelPathTests COMMAND test_container_cancel_paths)

# 这条用例是唯一跑不过 300s 兜底上限的：它按时间落位找取消点，4 条路径每条要
# 跑二十来次完整解析（50000 box 的 MP4 / 20000 元素的 MKV / 3000 段的 HLS /
# 20000 段的 MPD），一次 ctest 里合计约 88 次解析。实测（同一份代码）：
#   普通 ubuntu 单测      27.6s
#   TSan(Debug)          112.5s
#   ASan+UBSan(Debug)   3611s  ← 63 分钟，比 TSan 慢 32 倍
# ASan 那一路之所以塌方式变慢是它自己的分配器在几十万次小对象分配下的开销，不是用例
# 写错了。300s 的全局兜底（见文件末尾）一加上，它就必然超时 —— 之前能"绿"只是因为
# 没有上限。所以给它显式 TIMEOUT 兜真挂死，同时打上 slow 标签，由 CI 的 ASan 作业
# 用 -LE slow 排除（TSan 只要 112s，照旧全跑）。
set_tests_properties(ContainerCancelPathTests PROPERTIES
    TIMEOUT 4200
    LABELS "slow")

# =================================================
# 测试 33：取消 / 异常 / 畸形码流的回归（VVC QP 表无上界、容器解析器不传取消令牌、
#孤儿线程不计并发预算、Qt worker 异常逃逸）
# 说明: 这里刻意只链用到的几个 .cpp，不拉整层 VideoEyeAnalysis —— IsobmffParser 在
#       core/media、VvcBitstreamParser 在 core/analysis/codec，都不该为一次单测
#       把 FFmpeg 拖进来。TaskManager 与 Cancellation 是纯基础设施，单独链。
# =================================================
videoeye_add_test(test_cancel_and_robustness
    unit/test_cancel_and_robustness.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../core/qt/QtWorkerOwner.cpp
)
target_link_libraries(test_cancel_and_robustness PRIVATE
    VideoEyeCodec
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Core)
add_test(NAME CancelAndRobustnessTests COMMAND test_cancel_and_robustness)

# =================================================
# 测试 40：analysis 去 Qt 留下的三件过渡形态（AnalysisTextUtil / BytesOrder /
# SeqFileReader）
# 说明: 这三个头都是 analysis 层内部的 Qt 替身，写它们的初衷是"迁移期唯一允许的
# 过渡形态"（scripts/audit_qt_analysis_border.py 只放行它们）。替身自己也会漂 ——
# 尤其是 StrCat 的 %% 语义和 SeqFileReader "EOF 之后还能 seek 回去"这两处，
# 出了岔子都只在打开真实媒体文件时才看得见，所以钉成单测。
#
# 这里刻意**不链任何 VideoEye*/Qt 目标**：被测的三件东西全是 header-only，
# 这条用例因此也顺带成了"analysis 的过渡头不拖依赖"的证据。
# =================================================
videoeye_add_test(test_analysis_text_util
    unit/test_analysis_text_util.cpp
)
add_test(NAME AnalysisTextUtilTests COMMAND test_analysis_text_util)

# =================================================
# 测试 48：画面质量页（评审 P3「组件可单独测试只兑现了一部分」的补测）
# 说明: VisualDefectPage 是全面板唯一同时具备 ①UI<->options 双向往返 ②档位枚举->下拉
#       userData 一对一映射 ③只在 pending 上置脏、定时器到点才重绘 三条链的组件。
#       这三条断了都不崩，只会静默用错参数或界面停在旧值。
#       只编 VisualDefectPage 并链 VideoEyeUiCharts（header-only 的
#       AnalysisPageSupport 不用编），不整层拉 analysis —— 单测不该为一次界面检查
#       拖进 FFmpeg。控件加了 objectName（VisualDefectPreset / VisualDefectBlurThreshold /
#       VisualDefectFreezeThreshold / VisualDefectCaptureRgb / VisualDefectEnable），
#       测试才不必靠创建顺序猜 findChildren 的下标。
# =================================================
videoeye_add_test(test_visual_defect_page
    unit/test_visual_defect_page.cpp
)
target_link_libraries(test_visual_defect_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeInfrastructure
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME VisualDefectPageTests COMMAND test_visual_defect_page)
set_tests_properties(VisualDefectPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 49：文件结构页（容器结构 / MP4 样本表 / EBML 详情的页路由）
# 说明: 这个页同时接通用结构树、MP4 box 表、MP4 样本表、EBML 详情表四种数据源，
#       并按 format 在 QStackedWidget 上切到正确详情页。几条路由写错一个分支界面就
#       停在旧页/空表且不崩，属于最难手动点测发现的回归。直接编页面源并链
#       VideoEyeUiCharts（AnalysisPageSupport.h 的 TableBatch 在那里），不整层拉
#       analysis / FFmpeg。VE_PERF 走 infrastructure 的 Logger，所以补链
#       VideoEyeInfrastructure。用 offscreen 平台跑，不需要显示器。
# =================================================
videoeye_add_test(test_container_structure_page
    unit/test_container_structure_page.cpp
)
target_link_libraries(test_container_structure_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeInfrastructure
    VideoEyeReporting
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ContainerStructurePageTests COMMAND test_container_structure_page)
set_tests_properties(ContainerStructurePageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# ================================================================
# 测试 49b：文件结构图谱页（切片 1）
#
# 说明: 与「文件结构」页共用同一份 ContainerStructureResult，这里守的是
#       "错了也看不出来"的那一类：层级递归少走一层、字节区间塌成等宽、
#       绘制预算裁剪没标注、空 CSV 被当成"文件真没有节点"、换文件/失败后
#       旧图还留在页面上。纯构造 + 数据变换断言，链 VideoEyeUiAnalysisPages
#       即可（页面源在那里编一份，AUTOMOC 也只跑一次），offscreen 运行。
# ================================================================
videoeye_add_test(test_file_structure_map_page
    unit/test_file_structure_map_page.cpp
)
target_link_libraries(test_file_structure_map_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeInfrastructure
    VideoEyeReporting
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FileStructureMapPageTests COMMAND test_file_structure_map_page)
set_tests_properties(FileStructureMapPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 50：播放控制栏（音量/静音本地 handler + 控件初值）
# 说明: ControlBarWidget 从 PlayerPanel 抽出后只保留音量/静音两个纯本地 handler，
#       状态全压在组件内部（last_volume_）。一旦改错不会崩，只会让"静音后恢复"恢复成
#       错误音量、或提示文案与滑块值分家。本目标只编组件源；注入 MediaPlayer 的那条
#       用例要走到 SetVolume，所以链 VideoEyePlayback（它 PUBLIC 带出 domain/Qt/FFmpeg）。
#       用 offscreen 平台跑，不需要显示器。
# =================================================
videoeye_add_test(test_control_bar_widget
    unit/test_control_bar_widget.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/ControlBarWidget.cpp
)
target_link_libraries(test_control_bar_widget PRIVATE
    VideoEyePlayback
    Qt6::Widgets)
add_test(NAME ControlBarWidgetTests COMMAND test_control_bar_widget)
set_tests_properties(ControlBarWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 51：音频可视化渲染器（未注入目标的防护 + 音量/频谱/波形落到渲染目标）
# 说明: AudioVizRenderer 把音量/频谱/波形画到注入的 VideoWidget 上。渲染目标
#       VideoWidget 还没有独立静态库（属 UI_SOURCES），所以这里显式编它的源；
#       VideoWidget.cpp include 了 Logger 头，补链 VideoEyeInfrastructure；
#       渲染结果靠 QWidget::render() 取像素比较，需要 offscreen 平台。
# =================================================
videoeye_add_test(test_audio_viz_renderer
    unit/test_audio_viz_renderer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/AudioVizRenderer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/VideoWidget.cpp
)
target_link_libraries(test_audio_viz_renderer PRIVATE
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME AudioVizRendererTests COMMAND test_audio_viz_renderer)
set_tests_properties(AudioVizRendererTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 52：Raw 图像序列（扩展名守卫 / 分帧越界防护 / 导航状态回写）
# 说明: 裸流参数对话框（QInputDialog）必须人工输入，不进单测；这里覆盖的是它前后
#       的纯逻辑分支。UpdateRawNavigationState 要回写 ControlBarWidget，所以连它的源
#       一起编（ControlBarWidget.cpp 里的 SetVolume 调用链仍需 VideoEyePlayback 提供符号）。
#       用 offscreen 平台跑，不需要显示器。
# =================================================
videoeye_add_test(test_raw_image_sequence
    unit/test_raw_image_sequence.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/RawImageSequence.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/player/ControlBarWidget.cpp
    # RawImageSequence::ShowRawFrame 直接调 VideoWidget::SetFrame（非内联），
    # 渲染目标还没有独立静态库，所以把它的源一起编进来。
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/VideoWidget.cpp
)
target_link_libraries(test_raw_image_sequence PRIVATE
    VideoEyePlayback
    VideoEyeInfrastructure
    Qt6::Widgets)
add_test(NAME RawImageSequenceTests COMMAND test_raw_image_sequence)
set_tests_properties(RawImageSequenceTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 裸帧 → RGB888（core/player/RawFrameConverter）
# 说明: 四种 4:2:0 排布的平面顺序、limited range、BT.601/709、10bit 采样位布局，
#      写错都只会"静默偏色"。纯计算、无 Qt 界面、无需 offscreen。
# =================================================
videoeye_add_test(test_raw_frame_converter unit/test_raw_frame_converter.cpp)
target_link_libraries(test_raw_frame_converter PRIVATE
    VideoEyePlayback)
add_test(NAME RawFrameConverterTests COMMAND test_raw_frame_converter)

# =================================================
# 测试 53：音频帧表子页（脏标志 + 增量刷新 + 单元格 + 汇总聚合）
# 说明: 组件自身的记录缓存/脏标志/同步游标三者对不上时，只会静默少行或汇总错。
#       AnalysisPageSupport.h（header-only）里带 MetricChartWidget.h 的 Q_OBJECT，
#       moc 与实现都在 VideoEyeUiCharts 里，链库即可，不整层拉 analysis / FFmpeg。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_audio_frame_table_widget
    unit/test_audio_frame_table_widget.cpp
)
target_link_libraries(test_audio_frame_table_widget PRIVATE
    VideoEyeUiAnalysisWidgets
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME AudioFrameTableWidgetTests COMMAND test_audio_frame_table_widget)
set_tests_properties(AudioFrameTableWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 54：视频帧表子页（GOP 派生 + 双表刷新 + 帧类型筛选 + Reset 通知）
# 说明: GOP 分段是从帧记录 pict_type 推导的派生结果，段边界/计数错了界面不崩只停旧值。
#       组件在 VideoEyeUiAnalysisWidgets 里（它自己 include <libavcodec/avcodec.h>
#       取 AV_PICTURE_TYPE_* 常量，编译期，不链 FFmpeg 库）；曲线控件的实现与 moc
#       走 VideoEyeUiCharts。
# =================================================
videoeye_add_test(test_video_frame_table_widget
    unit/test_video_frame_table_widget.cpp
)
target_link_libraries(test_video_frame_table_widget PRIVATE
    VideoEyeUiAnalysisWidgets
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME VideoFrameTableWidgetTests COMMAND test_video_frame_table_widget)
set_tests_properties(VideoFrameTableWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 55：FFmpeg 指令字典（分类/搜索过滤 + 滤镜插入补 -vf/-af + 无匹配禁用）
# 说明: 词条来自静态表 FfmpegCommandCatalog（core/ffmpeg，纯 Qt），组件自己搜；插入
#       语义（滤镜补 -vf/-af、末尾空格）是唯一会静默写错命令的规则。只编组件源，
#       词典走 VideoEyeFfmpegTools 库，不启动任何子进程、不链 FFmpeg。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_ffmpeg_dictionary_widget
    unit/test_ffmpeg_dictionary_widget.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegDictionaryWidget.cpp
)
# 词条表 FfmpegCommandCatalog 在 VideoEyeFfmpegTools（纯 Qt，不含 FFmpeg），链库即可。
target_link_libraries(test_ffmpeg_dictionary_widget PRIVATE
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FfmpegDictionaryWidgetTests COMMAND test_ffmpeg_dictionary_widget)
set_tests_properties(FfmpegDictionaryWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 56：包表子页（增量刷新 + 筛选重建/增量同语义 + 单元格/汇总 + Reset）
# 说明: 包表是帧表↔包表 PTS 互跳的记录侧，切筛选的「全量重建」与常规「增量补差」
#       必须共用同一份筛选语义和同步游标，错位只会静默少行/错行。组件在
#       VideoEyeUiAnalysisWidgets 里（AV_PKT_FLAG_* / AVMEDIA_TYPE_* 是编译期常量）；
#       曲线控件的实现与 moc 走 VideoEyeUiCharts。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_packet_table_widget
    unit/test_packet_table_widget.cpp
)
target_link_libraries(test_packet_table_widget PRIVATE
    VideoEyeUiAnalysisWidgets
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME PacketTableWidgetTests COMMAND test_packet_table_widget)
set_tests_properties(PacketTableWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 57：FFmpeg 输出与解释区（状态行 + 命令解释页 + 双通道日志 + 终态文案）
# 说明: 这一区从 FfmpegPanel 抽出，把「命令一改就重算解释」「stderr 行加 [err] 前缀」
#       「失败切错误页」「优雅停止与被强杀分开报」四条规则压在组件内部，写错都不崩、
#       只静默显示旧值或错值。只编组件源；解释链（Parser / Explainer / Catalog）
#       与 AppTheme（组件用 monoFont）分别走 VideoEyeFfmpegTools / VideoEyeUiTheme 库，
#       不启动任何子进程、不链 FFmpeg。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_ffmpeg_output_widget
    unit/test_ffmpeg_output_widget.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegOutputWidget.cpp
    # 「转换图谱」页签的内容组件：输出区只负责把它放进去，行为归它自己
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/ffmpeg_panel/FfmpegChangeGraphView.cpp
)
# 解释链（Parser / Explainer / Catalog）在 VideoEyeFfmpegTools 里，链库即可。
target_link_libraries(test_ffmpeg_output_widget PRIVATE
    VideoEyeUiTheme
    VideoEyeFfmpegTools
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FfmpegOutputWidgetTests COMMAND test_ffmpeg_output_widget)
set_tests_properties(FfmpegOutputWidgetTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 58：MainWindow 导出职责（进度框三态 + 双通道量程 + 取消路由 + 提示文案）
# 说明: 导出三入口与十条播放器导出信号接线从 MainWindow 抽成 ExportCoordinator。
#       进度框「建 / 复用 / 收」、帧导出 vs 音视频导出的量程差异、取消按钮路由都用
#       invokeMethod 驱动私有槽验证（先例 test_reporting_panel_lifecycle）；信号本身
#       是 MediaPlayer 侧契约，不从这里发射。编组件源 + MediaExportDialog（入口引用
#       的对话框）+ 真实 MediaPlayer（空闲 Cancel 安全，仅作非空依赖，不打开媒体）。
#       弹模态框的分支（三个导出入口与 Canceled / Error 收尾）不进单测。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_export_coordinator
    unit/test_export_coordinator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/ExportCoordinator.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/dialogs/MediaExportDialog.cpp
)
target_link_libraries(test_export_coordinator PRIVATE
    VideoEyePlayback
    Qt6::Core Qt6::Gui Qt6::Widgets)
# VideoEyePlayback 的阻塞打开走 winsock，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_export_coordinator PRIVATE ws2_32)
endif()
add_test(NAME ExportCoordinatorTests COMMAND test_export_coordinator)
set_tests_properties(ExportCoordinatorTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 59：场景切换页（增量补表幂等 + 汇总聚合 + Reset 归零游标）
# 说明: AppendResult 与 FlushPending 之间隔着面板的批量节拍，同步游标
#       table_synced_count_ 算错（重复补行 / 漏行）或 Reset 忘归零都不会崩，
#       只会静默少行多行、换文件后第一批切换点永远不显示。断言表格增量行与
#       3 位小数汇总文案。编页面源并链 VideoEyeUiCharts（AnalysisPageSupport.h
#       经它引入 Q_OBJECT 头）+ VideoEyeUiTheme（formatTime 时间戳文案），
#       链 VideoEyeDomain。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_scene_change_page
    unit/test_scene_change_page.cpp
)
target_link_libraries(test_scene_change_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    VideoEyeUiTheme
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME SceneChangePageTests COMMAND test_scene_change_page)
set_tests_properties(SceneChangePageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 60：宏块分析页（MV 像素精度换算 + HEVC/CTU 术语 + 500 行上限）
# 说明: 运动矢量按 motion_scale 换算像素、scale=0 按 1 兜底、术语随编码切换
#       （HEVC→CTU、块大小表 14 行分区）、I 帧预览文案、行数上限 500 —— 写错都不崩，
#       只会静默显示假像素值 / 错误术语。组件在 VideoEyeUiAnalysisWidgets 里，
#       链它即可（图表控件走 VideoEyeUiCharts）。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_macroblock_view
    unit/test_macroblock_view.cpp
)
target_link_libraries(test_macroblock_view PRIVATE
    VideoEyeUiAnalysisWidgets
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME MacroblockViewTests COMMAND test_macroblock_view)
set_tests_properties(MacroblockViewTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 61：色彩与 HDR 页（缺失值高亮 + 异常表类别过滤 + 扫描态互斥）
# 说明: 「缺失 / 未标注」橙色加粗掉了只会变普通黑字；异常表收进非 ColorHdr 类别
#       会把视频 / 音频问题塞进色彩页；扫描态不同步会让页面卡在「扫描中」。三条
#       都是静默回归。三张表里的色彩 / HDR 表表头相同，测试经页内唯一 QTabWidget
#       按 tab 索引定位。编页面源并链 VideoEyeUiCharts（同测试 59 的曲线控件依赖），
#       链 VideoEyeDomain（BuildColorRows / BuildHdrRows 在 domain）。用 offscreen 跑。
# =================================================
videoeye_add_test(test_color_hdr_page
    unit/test_color_hdr_page.cpp
)
target_link_libraries(test_color_hdr_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ColorHdrPageTests COMMAND test_color_hdr_page)
set_tests_properties(ColorHdrPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 61b：参考帧质量对比页（汇总 / 逐帧表 / 空态 / 表格上限）
# 说明: 这一页自己起一次双视频后台任务（不共用全文件扫描），页面测试只喂
#       SetResult —— 解码与对齐由 test_reference_quality_runner 覆盖。
#       钉的是显示口径：无损帧的 +inf 要显示成「∞（无损）」而不是空白、
#       失败帧要显示错误原因、几千帧时表格有上限且报出总帧数、换文件即作废。
# =================================================
videoeye_add_test(test_reference_quality_page
    unit/test_reference_quality_page.cpp
)
target_link_libraries(test_reference_quality_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ReferenceQualityPageTests COMMAND test_reference_quality_page)
set_tests_properties(ReferenceQualityPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 62：音频 QC 页（削波/静音表填充 + 响度偏离分档 + 规则判定着色）
# 说明: 削波峰值 <=0 要回落 -120 dBFS、静音表 3/3/3/1 位小数、响度偏离按
#       1/3 LU 两档边界切换达标/偏离/超标、规则表的严重度→文案→颜色映射，
#       改错都是静默显示假值。页面内两张表表头「起始」相同，测试经页内唯一
#       QTabWidget 按 tab 索引 + 列数定位。编页面源并链 VideoEyeUiCharts
#       （AnalysisPageSupport.h 经它引入 Q_OBJECT 头），
#       链 VideoEyeDomain。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_audio_qc_page
    unit/test_audio_qc_page.cpp
)
target_link_libraries(test_audio_qc_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME AudioQcPageTests COMMAND test_audio_qc_page)
set_tests_properties(AudioQcPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 63：码率与 GOP 页（GOP 表高亮 + 异常表 2000 行上限 + 窗口联动汇总）
# 说明: 超长 GOP 的时长列橙色高亮、异常表上限 2000、帧类型未解析时汇总换
#       文案、目标峰值手动/自动（自动=均值×2）分支、窗口下拉联动汇总文案，
#       写错都不崩只静默出错。页面内两个无后缀 spin 用 decimals 区分（0=目标
#       峰值 / 1=GOP 秒上限）。编页面源并链 VideoEyeUiCharts（同测试 62 的
#       曲线控件依赖）+ VideoEyeUiTheme（formatTime 时间戳文案），链 VideoEyeDomain。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_bitrate_gop_page
    unit/test_bitrate_gop_page.cpp
)
target_link_libraries(test_bitrate_gop_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    VideoEyeUiTheme
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME BitrateGopPageTests COMMAND test_bitrate_gop_page)
set_tests_properties(BitrateGopPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 64：字幕/时码/辅助页（流过滤 + 时码信号 + SCTE-35 表 + 正阈值守卫）
# 说明: 字幕流过滤叠加（流 + 仅问题 cue）、时码就绪信号只在 has_primary 时
#       发射（drop-frame 文案差异）、SCTE-35 event_id 十六进制补零与 CRC 三态、
#       规则阈值只认正存储位（<=0 不覆盖默认），四处静默回归。页内四张表用
#       tab 索引区分同列表头。编页面源并链 VideoEyeUiCharts（同测试 62 的
#       曲线控件依赖），链 VideoEyeDomain。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_subtitle_aux_page
    unit/test_subtitle_aux_page.cpp
)
target_link_libraries(test_subtitle_aux_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    VideoEyeUiCharts
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME SubtitleAuxPageTests COMMAND test_subtitle_aux_page)
set_tests_properties(SubtitleAuxPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 65：诊断与报告页（扫描终态三值 + 规则表改写）
# 说明: 失败也是终态（不发 -> 共用同一扫描的几页永久停在扫描态）、silent 失败
#       不弹框、HLS 清单成功扫描后问题表与 qcReport 逐行一致、规则表勾选/阈值
#       改写落规则集且非法输入还原，都是静默回归。本页只保留「问题清单 / 规则与
#       阈值」两个子页 —— 实时时间轴的样本/曲线/导出已收敛到「事件与时间轴」页。
#       本页自己持有 AnalysisFacade（扫描真跑），所以编
#       AnalysisFacade.cpp + Logger（ScopedTimer/VE_PERF 走 LOG_INFO）；链
#       QtAdapters（分析协调器）/Analysis/Reporting（报告导出）/Infrastructure。
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_diagnostics_page
    unit/test_diagnostics_page.cpp
)
target_link_libraries(test_diagnostics_page PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeQtAdapters
    VideoEyeAnalysis
    VideoEyeQc
    VideoEyeReporting
    VideoEyeInfrastructure
    VideoEyeUiCharts
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
# 取消路径用例用 BlockingTcpEndpoint.h 起本地监听端口，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_diagnostics_page PRIVATE ws2_32)
endif()
add_test(NAME DiagnosticsPageTests COMMAND test_diagnostics_page)
set_tests_properties(DiagnosticsPageTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 66：CSV 导出助手（AnalysisPageSupport.h 的统一写入端）
# 说明: 这段写入端（UTF-8 BOM + 编码 + 关闭）以前在 20 来处各抄一份，BOM 有的
#       写有的没写 —— 漏的那一半用 Excel 打开中文列乱码，只有真导出一次才看得见。
#       收成纯函数后在这里钉住：BOM 必须在、同名文件必须截断、打不开必须返回
#       false。不建 QApplication、不弹对话框，只编 header-only 的助手本身。
# =================================================
videoeye_add_test(test_csv_export_helper
    unit/test_csv_export_helper.cpp
)
target_link_libraries(test_csv_export_helper PRIVATE
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME CsvExportHelperTests COMMAND test_csv_export_helper)

# =================================================
# 测试 67：异常语料回归（阶段 3.1/3.2 的确定性防线）
# 说明: tests/corpus/ 下的样本由 generate_corpus.py 逐字节生成（截断/空/极短/
#       错误长度字段/极大 ue(v)/负 DASH r/未知长度 EBML/深层嵌套/错误 largesize/
#       错误 FLV header/ASF 短对象/BOM+小写 HLS/不完整字幕 cue/错误 SCTE-35 CRC）。
#       伞形用例把每个样本喂给全部自研解析器：断言不崩溃、单样本 5 秒内终止、
#       产物列表有界；专项用例钉住各解析器的明确语义（含"错误状态不得产出
#       valid 结果"）。语料路径经 VIDEOEYE_CORPUS_DIR 注入，测试不依赖工作目录。
#       TIMEOUT 300 是兜底：万一某个解析器又失去循环上界，ctest 直接杀掉并报红，
#       而不是把整条流水线挂死。
# =================================================
videoeye_add_test(test_corpus_robustness
    unit/test_corpus_robustness.cpp
)
target_compile_definitions(test_corpus_robustness PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus")
target_link_libraries(test_corpus_robustness PRIVATE VideoEyeAnalysis)
add_test(NAME CorpusRobustnessTests COMMAND test_corpus_robustness)
set_tests_properties(CorpusRobustnessTests PROPERTIES TIMEOUT 300)

# =================================================
# 测试 68：支持的格式与编解码器（帮助菜单）
# 说明: 页面上每一行都必须由 av_*_iterate() 现场问出来 —— 换一份 FFmpeg 构建，
#       清单就该跟着变，写死的常量表只会骗人。这里钉住三件事：
#         1) 枚举结果来自本进程链接的库（h264/aac/file 都在，方向没错）；
#         2) 同名 demuxer/muxer、decoder/encoder 合成一行（avi 双向都置位），
#            而 mp4 这种"读挂别名表、写是独立注册"的按库原样分两行；
#         3) 搜索与过滤只动行隐藏 —— 「仅能解码」的可见行数必须正好等于
#            数据里的解码器条数（这条同时兜住"过滤后导出仍写全量"的错）。
#       只编两个新源文件（探针 + 对话框），不拉整个 ui/，用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_format_support
    unit/test_format_support.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/dialogs/FfmpegSupportProbe.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/dialogs/FormatSupportDialog.cpp
)
target_include_directories(test_format_support PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui)
# FFmpeg 的 include 目录与库都从 VideoEyePlayback 的 PUBLIC 依赖传过来，
# 不必在这里重复列（FfmpegSupportProbe.cpp 是唯一 include libav* 的 TU）。
target_link_libraries(test_format_support PRIVATE
    VideoEyePlayback
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME FormatSupportTests COMMAND test_format_support)
set_tests_properties(FormatSupportTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 69：日志落点（ui/app/LogDirectory.cpp）
# 说明: 日志目录从 exe 同目录迁到用户级数据目录，修的是"装到 Program Files 后
#       启动异常却拿不到日志"这个最需要日志的场景。这条路径跑在 main() 里、
#       QApplication 构造之后，没有 UI 测试覆盖，所以在这里钉住两件事：
#         1) 解析结果落在用户级目录而不是程序目录（且目录被真实创建出来）；
#         2) 超限才滚动、未超限一个字节都不动（滚动写反会每次启动都丢日志）。
#       只编 LogDirectory.cpp 一个源文件，不需要 GUI —— 但 QTemporaryDir 与
#       QStandardPaths 需要 Qt Core，按项目惯例用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_log_directory
    unit/test_log_directory.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/app/LogDirectory.cpp
)
target_link_libraries(test_log_directory PRIVATE Qt6::Core)
add_test(NAME LogDirectoryTests COMMAND test_log_directory)
set_tests_properties(LogDirectoryTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 70：线程体统一收口（core/domain/task/ThreadBody.h）
# 说明: 这是"所有线程入口用同一个异常捕获与收尾模板"这条约定的落点 ——
#       GuardBody / ResolveTerminal / ScopeExit 各有一条用例，外加一条真线程集成
#       （不套收口的话那条用例会直接把测试进程带走）。放在这里还有一个附带作用：
#       它编译一遍"Header 能被 ui 之外的所有层 include"这件事 —— core/qc、
#       core/qt、core/player 都按分层规则看不见 infrastructure/，所以协议与模板
#       必须一起住在 core/domain/task。
# 只依赖 stdlib + gtest；链 VideoEyeInfrastructure 是为了 Linux 上的 pthread。
# =================================================
videoeye_add_test(test_thread_body unit/test_thread_body.cpp)
target_link_libraries(test_thread_body PRIVATE VideoEyeInfrastructure)
add_test(NAME ThreadBodyTests COMMAND test_thread_body)

# =================================================
# 测试: 首页分析摘要的组装口径 (ui/main_window/overview_analysis.h)
#
# 从 MainWindow::RefreshOverviewAnalysis 抽出来的纯函数：什么算"扫描失败"、
# 「最重要的异常」按什么顺序取前几条。以前住在 UI 回调里测不到。
# header-only + QString/QVector，只需 VideoEyeDomain（QcReport::CountBySeverity
# 的实现）与 Qt6::Core，不需要 QApplication。
# =================================================
videoeye_add_test(test_overview_analysis unit/test_overview_analysis.cpp)
target_link_libraries(test_overview_analysis PRIVATE VideoEyeDomain Qt6::Core)
add_test(NAME OverviewAnalysisTests COMMAND test_overview_analysis)

# =================================================
# 测试: 打开会话的分派与待收尾登记口径 (ui/main_window/open_session.h)
#
# 从 MainWindow::OpenMedia / OnPlayerOpenFinished 抽出来的两条判定：一个 source 该走
# 哪条打开路径、异步回调是不是过期的。错了都不崩，只会静默走错分支。
# 只需 Qt6::Core（QString），不需要 QApplication。
# =================================================
videoeye_add_test(test_open_session unit/test_open_session.cpp)
target_link_libraries(test_open_session PRIVATE Qt6::Core)
add_test(NAME OpenSessionTests COMMAND test_open_session)

# =================================================
# 测试: 主窗口的两条尺寸/布局口径 (ui/main_window/window_layout.h)
#
# 从 UpdateMinimumWindowSize / showEvent 抽出来的纯口径：最小尺寸是「几条栏 +
# 两个内容区」的硬加总（漏一条就允许窗口比内容矮），小屏阈值决定起手用哪个布局
# 预设（判反的话 1366x768 上一打开就超出可用高度 —— 这条以前真出过）。
# 不碰 QWidget，只需要 QSize。
# =================================================
videoeye_add_test(test_window_layout unit/test_window_layout.cpp)
target_link_libraries(test_window_layout PRIVATE Qt6::Core)
add_test(NAME WindowLayoutTests COMMAND test_window_layout)

# =================================================
# 测试: 首页分组框真的进了布局 (ui/main_window/OverviewPage.cpp)
#
# 用户截图"分析状态文字重叠"的真因不是字体或布局压扁，而是 BuildUi 里漏了
# `root->addWidget(analysis_group_)`：控件不进布局就停在默认几何 100x30 @ (0,0)，
# 被画在页头上面，标题与自己的结论行/按钮叠写。数据链路是对的，纯逻辑测试
# （OverviewAnalysisTests）永远绿 —— 只有比对实际几何才抓得住，所以这里要
# QApplication + offscreen，并链 VideoEyeUi（OverviewPage 的 moc 与实现在里面）。
# =================================================
videoeye_add_test(test_overview_page_layout unit/test_overview_page_layout.cpp)
target_link_libraries(test_overview_page_layout PRIVATE
    VideoEyeUi
    # 用例 8 直接取主题 QSS 下 Qt 计算的指示器矩形（只挂在该控件上，不改全局）。
    VideoEyeUiTheme
    VideoEyeQtAdapters
    # ReportingPanel 独立成库；MainWindow 侧引用它，静库链接按需取成员。
    VideoEyeReportingPanel
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeQc
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME OverviewPageLayoutTests COMMAND test_overview_page_layout)
set_tests_properties(OverviewPageLayoutTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试: 14 个分析页的布局回归 (ui/analysis_panel/AnalysisPageFactory.cpp)
#
# OverviewPageLayoutTests 守的是总览页；分析页有 14 个，建页走同一套工厂 +
# 各页自己的 SetupUi，同一个"漏 addWidget"的手误在任何一页都可能重犯。
# 这里按 AnalysisPageCatalog 把所有页都建出来，逐页校验：
#   1) 同一父下可见兄弟不重叠；2) 没有停在默认几何 100x30 @(0,0) 的可见控件；
#   3) QScrollArea 里的内容高度不小于自身 minimumSizeHint（没被压扁）。
#
# ❗ 只喂空态：明细表在空态隐藏，所以对它们无覆盖。要让它守"有数据时"的叠字，
#    得先喂一份真实 AnalysisResult 再扫 —— 别误以为这条已经全覆盖。
# ❗ 不要手工 resize 页面来"加压测试"：压到小于 minimumSizeHint 时 QVBoxLayout
#    会把子控件挤重叠，那是测量方式造出来的假象（2026-10-30 踩过）。
# =================================================
videoeye_add_test(test_analysis_page_layout unit/test_analysis_page_layout.cpp)
target_link_libraries(test_analysis_page_layout PRIVATE
    VideoEyeUi
    VideoEyeQtAdapters
    VideoEyeReportingPanel
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeQc
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME AnalysisPageLayoutTests COMMAND test_analysis_page_layout)
set_tests_properties(AnalysisPageLayoutTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试: UI 缩放 / 放大压测 (真实主窗口)
#
# 与上面的单页布局用例分工：那个只建页面、固定两个尺寸；这里把真实 MainWindow
# 接起来，按用户动作压它 —— 低于最小尺寸 / 1366x768 / 4K / 最大化之间反复 resize，
# 每页每个 tab 都重新量几何与页头可达性；再用真实鼠标事件点侧栏行、页签、页头开关
# 与布局段按钮；最后把播放画面放大后反复改视口尺寸，验证不露底、1:1 仍成立。
#
# 判据复用 tests/support/WidgetLayoutScan.h（与分析页 / 报告页同一份），
# 不打开媒体（否则会变成 IO 集成用例），只喂一份容器结构 fixture。
# =================================================
videoeye_add_test(test_ui_resize_stress unit/test_ui_resize_stress.cpp)
target_link_libraries(test_ui_resize_stress PRIVATE
    VideoEyeUi
    VideoEyeQtAdapters
    VideoEyeReportingPanel
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeQc
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
add_test(NAME UiResizeStressTests COMMAND test_ui_resize_stress)
set_tests_properties(UiResizeStressTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    TIMEOUT 300)

# =================================================
# 测试: 侧栏导航的 Qt 侧机制 (ui/main_window/sidebar_navigation.{h,cpp})
#
# 这块原先住在 MainWindow.cpp 顶部的匿名命名空间里。它守的是三条「错了就是静默
# 错位」的不变量：页面项带 UserRole=stack 下标而分组标题不带（切换与徽标唯一的
# 寻址依据）、分组标题不可选中、铺条目全程静音。纯排布口径在 NavigationModelTests
# 里，这里只测 Qt 侧的读写。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_sidebar_navigation
    unit/test_sidebar_navigation.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../ui/main_window/sidebar_navigation.cpp
)
target_link_libraries(test_sidebar_navigation PRIVATE
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME SidebarNavigationTests COMMAND test_sidebar_navigation)
set_tests_properties(SidebarNavigationTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试: 批量 QC 结果的展示口径 (ui/reporting_panel/batch_result_model.h)
#
# 从 ReportingPanel 的 RunBatch 完成段 / ShowBatchDetail 抽出来的三条口径：整批终态
# （超时算没跑完）、汇总行十一个计数、表格行数值列必须存数值而不是字符串。
# 只需 Qt6::Core（QString）与 VideoEyeQc（BatchQcItemResult 的实现），无 QWidget。
# =================================================
videoeye_add_test(test_batch_result_model unit/test_batch_result_model.cpp)
target_link_libraries(test_batch_result_model PRIVATE VideoEyeQc Qt6::Core)
add_test(NAME BatchResultModelTests COMMAND test_batch_result_model)

# =================================================
# 报告导出口径 + ReportExportController。
# 控制器带 Q_OBJECT，所以把它的 .cpp 一并编进本测试（AUTOMOC 靠同名匹配生成 moc）。
# 不链 VideoEyeReportingPanel —— 那个库里已经有同一份 .cpp，链进来就是同一个类
# 两份实现（ODR），症状是随机的 0xc0000374。
# =================================================
videoeye_add_test(test_report_export
    unit/test_report_export.cpp
    ../ui/reporting_panel/ReportExportController.cpp
)
target_link_libraries(test_report_export PRIVATE
    VideoEyeReporting
    VideoEyeQc
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Core)
add_test(NAME ReportExportTests COMMAND test_report_export)

# =================================================
# 报告页任务协调器（启停 / 回收 / 终态归还 / 异常收尾）。
# 同样不链 VideoEyeReportingPanel（ODR），直接编 .cpp。QueuedConnection 要真投递，
# 所以链 Qt6::Core 并在测试里建一个 QCoreApplication（不需要 offscreen 平台）。
# =================================================
videoeye_add_test(test_reporting_task_coordinator
    unit/test_reporting_task_coordinator.cpp
    ../ui/reporting_panel/ReportingTaskCoordinator.cpp
)
target_link_libraries(test_reporting_task_coordinator PRIVATE
    VideoEyeInfrastructure
    VideoEyeDomain
    Qt6::Core)
add_test(NAME ReportingTaskCoordinatorTests COMMAND test_reporting_task_coordinator)

# =================================================
# 测试 62：播放器信号总线（导出 ExportBus / 容器 ContainerBus / 分析 AnalysisBus）
# 说明: 导出的十条、容器结构的两条、实时分析的 23 条信号从 MediaPlayer 门面
#       搬到各自的总线。
#       断言在元对象层面做（门面 indexOfSignal == -1、总线契约齐全），
#       并用"无媒体抽帧必经总线报 Error""打不开的文件必经总线报 Failed"
#       验证两个控制器的发射口都改对了 —— 发错地方不会崩，只会静默失效
#       （进度框永远不弹 / 结构页一直空着）。
#       不用 offscreen（不涉及控件），QCoreApplication 足够。
# =================================================
videoeye_add_test(test_player_signal_buses
    unit/test_player_signal_buses.cpp
)
target_link_libraries(test_player_signal_buses PRIVATE
    VideoEyePlayback
    Qt6::Core Qt6::Gui)
if(WIN32)
    target_link_libraries(test_player_signal_buses PRIVATE ws2_32)
endif()
add_test(NAME PlayerSignalBusTests COMMAND test_player_signal_buses)

# =================================================
# 测试 63：分析页目录的顺序契约 (ui/analysis_panel/AnalysisPageCatalog.h)
#
# 页面在外部 QStackedWidget 里的下标是硬契约 —— 有回归用例按 stack 下标取控件
# （tabs->widget(0/1/3)）。以前这个顺序只是 SetupUI 里十几个 SetupXxx() 调用次序的
# 副产品，调序一下标全错位却没人看得见；现在它是一张数据表，这里钉住顺序、
# id 唯一、以及 (分组, 组内序号) 不撞车。
# 目录是 header-only 且不碰页面组件，所以不需要 offscreen，只链 Qt6::Core。
# =================================================
videoeye_add_test(test_analysis_page_catalog unit/test_analysis_page_catalog.cpp)
target_link_libraries(test_analysis_page_catalog PRIVATE Qt6::Core)
add_test(NAME AnalysisPageCatalogTests COMMAND test_analysis_page_catalog)

# =================================================
# 测试 64：解析层回归（UTF-8 路径 / 主轨选择 / 时间轴降噪 / 封面图）
#
# TimelineAnalyzer.cpp 直接编进本目标，不链 VideoEyeAnalysis ——
# 它只依赖 core/domain，拉整层会让这批"纯解析"用例跟着 FFmpeg 一起编。
# =================================================
videoeye_add_test(test_parser_review_regressions
    unit/test_parser_review_regressions.cpp
    ../core/analysis/diagnostics/TimelineAnalyzer.cpp
)
target_link_libraries(test_parser_review_regressions PRIVATE VideoEyeMedia VideoEyeDomain)
add_test(NAME ParserReviewRegressionTests COMMAND test_parser_review_regressions)

# =================================================
# 测试 65：分析流水线边界（封面图 / 按流 GOP / 容器位深未知 / >8 声道）
#
# 这条用例要跑真实的 demux + 解码 + 重采样，所以链整个 VideoEyeAnalysis
# （FFmpeg 的 include 与库从它的 PUBLIC 依赖传来）。
# =================================================
videoeye_add_test(test_analysis_pipeline_edges unit/test_analysis_pipeline_edges.cpp)
# 真实 HDR 样本 golden 还要对端到端 result 跑色彩/HDR QC 规则（验证 DV 不误报、裸 PQ 正确告警）。
target_link_libraries(test_analysis_pipeline_edges PRIVATE VideoEyeAnalysis VideoEyeQcRules)
add_test(NAME AnalysisPipelineEdgeTests COMMAND test_analysis_pipeline_edges)

# =================================================
# 测试: 码流一致性（端到端，从 AnalysisPipeline 入口跑真实样本）
#
# 2026-10-24 码流审计（本地过程文档）第五节 Step 0 的遗留项。现有的解析器用例
# 多是「逐位拼出参数集，断言解出来的数等于拼进去的数」—— 生成器和解析器可能犯同一个
# 错（383×215 那个错值就这么活下来的）。这一层换两样东西：
#   * 输入是 ffmpeg/libx264 真编出来的文件（tests/corpus/codec/）；
#   * 期望值来自 ffprobe，硬编码在 test_codec_conformance.cpp 的 kSamples 里。
#
# 它还能回答单测回答不了的问题：巡检器到底被**启用**过没有 ——
# `analyzed==true` 只说明跑过解析，`packets_scanned>0` 才说明包真喂进去了。
# 语料缺失时 SKIP（没跑过 generate_real_corpus.py 的机器不该红）。
# =================================================
videoeye_add_test(test_codec_conformance unit/test_codec_conformance.cpp)
target_link_libraries(test_codec_conformance PRIVATE VideoEyeAnalysis)
target_compile_definitions(test_codec_conformance PRIVATE
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME CodecConformanceTests COMMAND test_codec_conformance)

videoeye_add_test(test_realtime_analysis_controller unit/test_realtime_analysis_controller.cpp)
target_link_libraries(test_realtime_analysis_controller PRIVATE VideoEyePlayback Qt6::Core Qt6::Gui)
if(WIN32)
    target_link_libraries(test_realtime_analysis_controller PRIVATE ws2_32)
endif()
add_test(NAME RealtimeAnalysisControllerTests COMMAND test_realtime_analysis_controller)

videoeye_add_test(test_macroblock_analyzer unit/test_macroblock_analyzer.cpp)
target_link_libraries(test_macroblock_analyzer PRIVATE VideoEyeAnalysis)
add_test(NAME MacroblockAnalyzerTests COMMAND test_macroblock_analyzer)

# =================================================
# 测试：场景切换检测器（首帧基准 / Reset 丢基准 / 最小间隔抑制）
#
# 检测器写错都不会崩：首帧忘了只建基准 -> 每个文件开头多一个幽灵切点；
# Reset 没丢基准 -> 定位落点首帧必然报切点；没有最小间隔 -> 同一次转场
# 在相邻帧各报一次，下游"切换处是否有关键帧"的统计随之翻倍。
# 这些只能靠断言钉住。
# =================================================
videoeye_add_test(test_scene_change_analyzer unit/test_scene_change_analyzer.cpp)
target_link_libraries(test_scene_change_analyzer PRIVATE VideoEyeAnalysis)
add_test(NAME SceneChangeAnalyzerTests COMMAND test_scene_change_analyzer)

# =================================================
# 测试：运动矢量叠加层坐标换算（块中心语义回归）
#
# 箭头起点 / 热力图矩形的偏移当年出过 bug（整体偏半个宏块），缩放下肉眼难发现。
# 这里直接钉住换算结果：箭头从块中心出发、块矩形以中心展开半个块、超长截断、
# motion_scale 缺失回退，以及非法帧尺寸返回零几何。
# =================================================
videoeye_add_test(test_motion_vector_geometry unit/test_motion_vector_geometry.cpp)
add_test(NAME MotionVectorGeometryTests COMMAND test_motion_vector_geometry)

# =================================================
# 测试 66：流媒体包面板（P2 拆分后的子视图契约）
#
# 说明: StreamingPanel 这一页原先 700 余行、且没有任何测试。拆分后四块展示内容
#       各自成为独立子视图（结构树 / 码率阶梯 / 分片时间轴 / 问题表），JSON
#       序列化也抽成自由函数。本测试钉住四块内容的填充口径：
#         - DASH 的 Period - AdaptationSet - Representation - Segment 层级、
#           HLS 的 variant / I-FRAME / rendition / 直播清单细节与 DATERANGE；
#         - 阶梯表的分辨率回退 "-"、kbps 取整、初始化段有无；
#         - 时间轴参考层粗体 + 偏差 > 0.05 s 的高亮与 tooltip；
#         - 问题表严重度倒序与整行着色、IssueCount == 行数；
#         - 导出 JSON 的 check_scope（抽样口径）与关键字段。
#       另测 Clear / 解析失败 / 扫描态三处复位。子视图源手工列出（不走
#       UI_SOURCES），链 VideoEyeDomain（ToString 与模型）与 Qt Widgets，
#       用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_streaming_panel
    unit/test_streaming_panel.cpp
)
target_link_libraries(test_streaming_panel PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME StreamingPanelTests COMMAND test_streaming_panel)
set_tests_properties(StreamingPanelTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试：扫描任务条（ui/main_window/ScanTaskBar）
#
# 说明: 全文件扫描的状态与控制原先分居两页 —— 扫描由「质量诊断」页编排，取消按钮
#       也在那一页，用户在首页看到"分析中…"却被指去另一页找按钮。这条常驻在应用栏
#       下方的任务条要守三条：扫描期间出现/结束即隐藏；取消是一次意图（发一次信号、
#       立刻进"取消中"并置灰按钮），不伪造终态；取消中不再被进度更新覆盖文案
#       （进度还在爬会让用户以为取消没被受理）。用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_scan_task_bar unit/test_scan_task_bar.cpp)
target_link_libraries(test_scan_task_bar PRIVATE
    VideoEyeUi
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ScanTaskBarTests COMMAND test_scan_task_bar)
set_tests_properties(ScanTaskBarTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试：「问题清单」子页（ui/analysis_panel/DiagnosticsIssueView）
#
# 说明: 三类"改错了不报错、只是用户看不懂"的口径 ——
#       1. 主表只有四列可扫读字段（严重度/问题/位置/类别），说明与建议留在右侧详情；
#          长文本回到表里就会把表格撑成横向滚动。
#       2. 首页「异常直达」按问题身份（rule_id + 起始秒 + 流）选中行；目标被当前
#          筛选挡住时必须先把筛选放开，否则"点了没反应"。
#       3. 定位动作只对带时间的问题可用：文件级问题按钮置灰、不发 seek
#          （对全局问题发 seek(0) 会让播放器跳到片头，看起来像跳错了位置）。
#       只建控件不渲染，用 offscreen 平台跑。
# =================================================
videoeye_add_test(test_diagnostics_issue_view unit/test_diagnostics_issue_view.cpp)
target_link_libraries(test_diagnostics_issue_view PRIVATE
    VideoEyeUiAnalysisPages
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME DiagnosticsIssueViewTests COMMAND test_diagnostics_issue_view)
set_tests_properties(DiagnosticsIssueViewTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试：应用栏的单行省略标签（ui/main_window/ElidedLabel）
#
# 说明: 媒体路径是任意长度的绝对路径，而 QLabel 非自动换行时的 minimumSizeHint
#       就是整段文本宽度，布局会把它当硬下限 —— 打开一个深层目录里的文件就能把
#       应用栏撑宽、把右侧「打开文件 / 打开 URL」挤出屏幕（1366x768 + 150% 缩放
#       只有约 910 逻辑像素宽，这条几乎必现）。这里钉住：长文本不许抬高下限、
#       窄宽度下省略中间但完整文本仍可取、宽度变化要重新省略。用 offscreen 跑。
# =================================================
videoeye_add_test(test_elided_label unit/test_elided_label.cpp)
target_link_libraries(test_elided_label PRIVATE
    VideoEyeUi
    VideoEyeDomain
    Qt6::Core Qt6::Gui Qt6::Widgets)
add_test(NAME ElidedLabelTests COMMAND test_elided_label)
set_tests_properties(ElidedLabelTests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# =================================================
# 测试 51：视频修复引擎（诊断 → 计划 → 重封装/尾部抢救 → V2 验证 → 报告）
# 说明: 全部样本由 videoeye_test_media_factory 现场生成，不把二进制放进仓库。
#       用例覆盖完整 MP4、尾部截断、moov 丢失、垃圾文件、源路径保护、取消与报告三件套。
# =================================================
videoeye_add_test(test_repair_engine
    unit/test_repair_engine.cpp
)
target_link_libraries(test_repair_engine PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory)
# 真实 ffmpeg 产物 + 由它派生的三种损伤（尾截断 / 缺 moov / 中段 chunk 越界）。
# 测试工厂生成的 MP4 与这些样本的 muxer 路径不同，只有真实样本能照出
# "只对测试工厂产物成立"的假设。
target_compile_definitions(test_repair_engine PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME RepairEngineTests COMMAND test_repair_engine)

# =================================================
# 测试 52：修复模块安全 / 结论可信度回归（R01-R13）
# 说明: 每个用例都对着修复前的具体错误行为写断言（.part 源文件别名、UINT32_MAX
#       样本计数、错误时基参考段、951/1000 丢包、发布期取消、V0 冒充可播放、
#       UI 线程异常终态、三格式报告不一致）。R12 用例需要 RepairController，
#       因此额外链 VideoEyeQtAdapters / Qt6::Core；测试文件自身没有 Q_OBJECT
#       子类，不需要加入 VIDEOEYE_TESTS_NEEDING_AUTOMOC。
# =================================================
videoeye_add_test(test_repair_safety
    unit/test_repair_safety.cpp
)
target_link_libraries(test_repair_safety PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    VideoEyeQtAdapters
    Qt6::Core
    videoeye_test_media_factory)
add_test(NAME RepairSafetyTests COMMAND test_repair_safety)

# =================================================
# 测试：统一样本恢复层（RecoveredSample + 分块扫描 + 有界账本）
#
# 覆盖「分块与整块逐字节一致」「预算在下一块就停」「明细双上限溢出如实记账」
# 「样本层到区间/轨/总量三层守恒，无样本时不得谎报有区间」。样本序列换序 /
# 改时间戳 / 少一个样本都必须让规范化摘要变化，作为上层守恒判据的判别力守护。
# =================================================
videoeye_add_test(test_repair_sample_scan
    unit/test_repair_sample_scan.cpp
)
target_link_libraries(test_repair_sample_scan PRIVATE
    VideoEyeRepair
    VideoEyeDomain
    VideoEyeInfrastructure)
add_test(NAME RepairSampleScanTests COMMAND test_repair_sample_scan)

# =================================================
# 切片 C：参考样片辅助 moov 重建
#
# 参考片自身自洽（stts/stsz/stsc 守恒、无 ctts、ASC 与采样率一致、时基冲突）
# + 损坏文件逐块字节守恒 + 逐轨序列/时间轴守恒 + 不同源/截断反向守护 +
# 不同分块大小产物二进制一致。
# =================================================
videoeye_add_test(test_repair_reference_moov
    unit/test_repair_reference_moov.cpp
)
target_link_libraries(test_repair_reference_moov PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory)
target_compile_definitions(test_repair_reference_moov PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container")
add_test(NAME RepairReferenceMoovTests COMMAND test_repair_reference_moov)

# =================================================
# 切片 D：码流级重同步
#
# 索引失效时直接在载荷窗口里按 4 字节 NAL 长度前缀找随机访问点。
# 判据只认「链自洽 + 出现 VCL」，因此需要正反两向守护：
#   * 真有 SPS/PPS/IDR 必须找到，且字节偏移精确；
#   * 只有 P 帧 / 纯垃圾 / 窗口被截断时必须报「没找到」，不能猜。
# HEVC 头是 2 字节 6-bit type，单独一条用例防两套语法串味。
# =================================================
videoeye_add_test(test_repair_bitstream_resync
    unit/test_repair_bitstream_resync.cpp
)
target_link_libraries(test_repair_bitstream_resync PRIVATE
    VideoEyeRepair
    VideoEyeDomain
    VideoEyeInfrastructure)
add_test(NAME RepairBitstreamResyncTests COMMAND test_repair_bitstream_resync)

# =================================================
# 切片 D：短窗口试解码
#
# 「AV_PKT_FLAG_KEY 只是容器声明」这句话必须有用例能证明它：破坏 IDR 载荷但
# 保持 stsz/stco 不动，容器层完全看不出异常，只有真解码才能判失败。
# =================================================
videoeye_add_test(test_repair_trial_decode
    unit/test_repair_trial_decode.cpp
)
target_link_libraries(test_repair_trial_decode PRIVATE
    VideoEyeRepair
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory)
add_test(NAME RepairTrialDecodeTests COMMAND test_repair_trial_decode)

# =================================================
# 测试：显示顺序证据层（切片 E）
#
# 推导部分用表驱动（手写 POC 序列 → 显示序 / ctts 偏移）；实测部分只认真实 B 帧
# 语料 —— 测试工厂用的预编译 FFmpeg 没有 libx264，现场生成不出 B 帧。
# =================================================
videoeye_add_test(test_repair_display_order
    unit/test_repair_display_order.cpp
)
target_link_libraries(test_repair_display_order PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil
    FFmpeg::swscale)
target_compile_definitions(test_repair_display_order PRIVATE
    VIDEOEYE_CONTAINER_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/container"
    VIDEOEYE_CODEC_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus/codec")
add_test(NAME RepairDisplayOrderTests COMMAND test_repair_display_order)

# =================================================
# 测试：时基依据（切片 F）
#
# 三条边界各一组：没有 VUI 且没给帧率必须拒绝；给了帧率必须用精确分数换算出
# timescale（1000/40、60000/2002），不许折成小数；码流声明 fixed_frame_rate_flag=0
# 时必须按名义帧率重建但不写 ctts。
# =================================================
videoeye_add_test(test_repair_timeline_basis
    unit/test_repair_timeline_basis.cpp
)
target_link_libraries(test_repair_timeline_basis PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil
    FFmpeg::swscale)
add_test(NAME RepairTimelineBasisTests COMMAND test_repair_timeline_basis)

# =================================================
# 测试：逐轨覆盖与音画共同区间（切片 G）
#
# 守住四件事：只有真的缺内容的那条轨才报缺口；判据带相对项（10 s 一帧的
# 延时摄影不算丢失）、有下限（丢 6 帧不算损失）；B 帧重排的 PTS 回退不被
# 当成缺口；明细截断时条数与总时长仍是全量精确值。
# =================================================
videoeye_add_test(test_repair_track_coverage
    unit/test_repair_track_coverage.cpp
)
target_link_libraries(test_repair_track_coverage PRIVATE
    VideoEyeRepair
    VideoEyeDomain
    VideoEyeInfrastructure)
add_test(NAME RepairTrackCoverageTests COMMAND test_repair_track_coverage)

# =================================================
# 测试：阶段 6 / 切片 J —— S08 重编码的源侧保真属性探测
#
# 纯内存构造 AVStream / AVFrame / AVCodecContext 逐项验证「位深 / 色彩 /
# 旋转 / HDR / 色度抽样」的判别力，另有两个反向守护：没有证据不得拿空表
# 冒充「已保留」、清单说继承但产物没写进编码器/帧时必须判红。端到端用例
# 确认字段真的进 RepairResult 与 JSON/TXT/HTML 三份报告。
# =================================================
videoeye_add_test(test_repair_transcode_fidelity
    unit/test_repair_transcode_fidelity.cpp
)
target_link_libraries(test_repair_transcode_fidelity PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil
    FFmpeg::swscale)
add_test(NAME RepairTranscodeFidelityTests COMMAND test_repair_transcode_fidelity)

# =================================================
# 测试：S08 的轨级决策（阶段 6 / 切片 T）
#
# 每条输入轨恰好一条决策（copy / transcode / drop + 稳定理由码），容器接受性由
# 内存试写头实测；第二视频轨 / 封面 / 字幕 / 数据轨必须显式列为未保留，
# 容器拒绝的音频轨不能拖着整份产物一起写头失败。
# =================================================
videoeye_add_test(test_repair_transcode_tracks
    unit/test_repair_transcode_tracks.cpp
)
target_link_libraries(test_repair_transcode_tracks PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil)
add_test(NAME RepairTranscodeTracksTests COMMAND test_repair_transcode_tracks)

# =================================================
# 测试：视频轨时间轴空洞的黑帧填补（阶段 6 / 切片 U）
#
# 探测与插帧分开（没启用也要报出空洞）；只有「间隔是帧时长整数倍」的跳变才
# 可填；大段缺失拒绝填补；合成帧不进样本账本、不进恢复率分子。
# =================================================
videoeye_add_test(test_repair_video_gap_fill
    unit/test_repair_video_gap_fill.cpp
)
target_link_libraries(test_repair_video_gap_fill PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil)
add_test(NAME RepairVideoGapFillTests COMMAND test_repair_video_gap_fill)

# =================================================
# 测试：音频轨转码成目标容器能收的编码（阶段 6 / 切片 V）
#
# 「容器拒绝 → 丢轨」补成第三条路：解码 → 重采样 → 重编码。目标不是查表：
# 编码器存在 + 参数能开 + 试写头接受，三条全过才选它；一条都过不了才 drop，
# 并逐条报出被拒原因。端到端靠容器接受性的测试注入跑通（本构建造不出
# 「源容器能装、目标容器不收」的真实语料 —— mov 写不进它自己拒绝的编码）。
# =================================================
videoeye_add_test(test_repair_audio_transcode
    unit/test_repair_audio_transcode.cpp
)
target_link_libraries(test_repair_audio_transcode PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
    FFmpeg::swresample
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil)
add_test(NAME RepairAudioTranscodeTests COMMAND test_repair_audio_transcode)

# =================================================
# 测试：音频轨时间轴空洞的探测与合成静音填补（阶段 6 / 切片 W）
#
# 旧行为：源音频中间缺一段时把位置直接跳过去，产物里留一段没有采样覆盖的空洞，
# 报告一字不提。补静音必须显式启用、逐处记账、不进样本账本与恢复率分子；
# 码流复制轨「做不到」和「用户关掉了」必须能区分。
# =================================================
videoeye_add_test(test_repair_silence_fill
    unit/test_repair_silence_fill.cpp
)
target_link_libraries(test_repair_silence_fill PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure
    videoeye_test_media_factory
    FFmpeg::avformat
    FFmpeg::avcodec
    FFmpeg::avutil)
add_test(NAME RepairSilenceFillTests COMMAND test_repair_silence_fill)

# =================================================
# 测试：修复结论层「本次明确未恢复项」（阶段 5 / 切片 L）
#
# 静态目录覆盖守护 + 结构化触发矩阵（含未探测 / 已补齐 / 预检早退等反向守护）
# + available=false / 零命中 / 有命中三态的 JSON/TXT/HTML 同源。
# =================================================
videoeye_add_test(test_repair_declared_exclusions
    unit/test_repair_declared_exclusions.cpp
)
target_link_libraries(test_repair_declared_exclusions PRIVATE
    VideoEyeRepair
    VideoEyeReporting
    VideoEyeDomain
    VideoEyeInfrastructure)
add_test(NAME RepairDeclaredExclusionsTests COMMAND test_repair_declared_exclusions)

# =================================================
# 测试：网络源与流媒体健壮性（第五批）
#
# 本地文件打开链路已有用例；HTTP 是另一条 IO 路径，过去的用例只到 TCP 层
# （BlockingTcpEndpoint 连协议头都不发）。这里用 HttpTestServer 起可控回环
# HTTP 服务，覆盖真实世界最常见的失败形态：404、body 截断、响应头回了但
# body 不来、HLS 分片 404。判据只认 MediaPlayer 的公开终态与预算收敛。
# 服务端支持 Range（206），避免"MP4 不可 seek"把服务端脚本问题算到被测代码头上。
# =================================================
videoeye_add_test(test_network_source_robustness unit/test_network_source_robustness.cpp)
target_link_libraries(test_network_source_robustness PRIVATE
    VideoEyePlayback
    VideoEyeAnalysis
    VideoEyeInfrastructure
    Qt6::Core Qt6::Gui)
target_compile_definitions(test_network_source_robustness PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus"
)
# HttpTestServer.h 走 winsock，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_network_source_robustness PRIVATE ws2_32)
endif()
add_test(NAME NetworkSourceRobustnessTests COMMAND test_network_source_robustness)

# =================================================
# 测试：主窗口端到端冒烟（第四批，Qt offscreen）
#
# 打开会话的异步链路在纯口径用例里已拆开测过，但没有任何用例把真实的 MainWindow
# 接起来跑一遍 —— "状态栏没从『就绪』切走""首页没登记文件""取消后扫描条停在『取消中』"
# 这类断点全发生在 QWidget 之间的事件流里，不崩不报错，只是界面看起来没反应。
#
# 用例：真实 MP4 → 已打开 / 首页摘要 / 媒体信息解析完成；
#       不存在的文件 → 「无法播放 (已进入分析模式)」+ 分析模式登记；
#       本地 HLS 清单 → 预算内收敛（不挂在 avformat 探测上）；
#       任务条「取消扫描」→ 真实接线取消后回到空闲、条隐藏、取消标记清除。
#
# 打开的真实样本来自 tests/corpus（VIDEOEYE_CORPUS_DIR）；offscreen 下不演奏、
# 不比对像素，只看公开可观察面。链 VideoEyeUi 的完整静态依赖（与
# test_analysis_page_layout 同款），否则 MainWindow 里的控件实现在链接期找不到。
# =================================================
videoeye_add_test(test_main_window_e2e unit/test_main_window_e2e.cpp)
target_compile_definitions(test_main_window_e2e PRIVATE
    VIDEOEYE_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/corpus"
)
target_link_libraries(test_main_window_e2e PRIVATE
    VideoEyeUi
    VideoEyeUiTheme
    VideoEyeQtAdapters
    VideoEyeReportingPanel
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeQc
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets Qt6::Gui Qt6::Core)
# 本轮新增的 URL 打开用例经 HttpTestServer（winsock），Windows 上需链接 ws2_32。
if(WIN32)
    target_link_libraries(test_main_window_e2e PRIVATE ws2_32)
endif()
add_test(NAME MainWindowE2ETests COMMAND test_main_window_e2e)
set_tests_properties(MainWindowE2ETests PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    TIMEOUT 300)

# =================================================
# 抽帧导出范围：全部帧（按间隔）/ 仅关键帧 / 指定帧序号
#
# 三种范围以前只有"每 N 帧导 1 张"一种。这里用 TestMediaFactory 现场生成的
# 128x72/25fps/40 帧 H.264 样本验证: 按间隔的文件数与帧序号不变、仅关键帧是
# 全量产物的真子集（逐字节相同）、指定帧序号只写请求的那几帧且内容与全量导出
# 的同序号帧一致、超出总帧数的序号被跳过但整体仍以 ExportFinished 收尾。
# 产物用 rgb（免 JPG 编码插件依赖）。链接 VideoEyePlayback 拿 VideoFrameExporter。
# =================================================
videoeye_add_test(test_video_frame_export
    unit/test_video_frame_export.cpp
)
target_link_libraries(test_video_frame_export PRIVATE
    VideoEyePlayback
    videoeye_test_media_factory
    Qt6::Core)
# VideoEyePlayback 的阻塞打开走 winsock，Windows 上需要显式 ws2_32。
if(WIN32)
    target_link_libraries(test_video_frame_export PRIVATE ws2_32)
endif()
add_test(NAME VideoFrameExportTests COMMAND test_video_frame_export)

# =================================================
# 全局兜底超时（必须留在本文件最末尾）
#
# 以前只有 CorpusRobustnessTests 显式设了 TIMEOUT 300（它的解析器历史上失去过
# 循环上界）。其余 138 个用例没有上限：任何一个挂死（等一个永远不来的信号、
# 死锁在 TaskManager 上）都会把本地 ctest 和 CI 作业一起拖到作业级超时
# （默认 6 小时）才失败，而且看不出到底卡在哪个用例。
#
# 实测基线（本机 -j4 跑完 139 个用例共 51.8s，最慢的单例约 10s），300s 留了
# 30 倍余量，只有真挂死才会撞上，正常用例不受影响。
#
# 只补"没有显式 TIMEOUT 的"用例：目录属性 TESTS 列出本目录全部用例，
# get_test_property 能读回上面对某个用例单独设置的值，避免这里把它们覆盖掉。
# 需要更长的用例请在上面显式设置 TIMEOUT（顺序无所谓，这里不会动它）。
# =================================================
get_property(_videoeye_all_tests DIRECTORY PROPERTY TESTS)
foreach(_videoeye_test IN LISTS _videoeye_all_tests)
    get_test_property(${_videoeye_test} TIMEOUT _videoeye_test_timeout)
    if(NOT _videoeye_test_timeout MATCHES "^[0-9]+$")
        set_tests_properties(${_videoeye_test} PROPERTIES TIMEOUT 300)
    endif()
endforeach()
