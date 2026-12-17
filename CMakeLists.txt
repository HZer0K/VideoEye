cmake_minimum_required(VERSION 3.23)

# ============================================================
# 让 /showIncludes 的探测与解析说同一种语言（必须在 project() 之前）
#
# project() 里 CMake 会跑一次 cl /showIncludes 来**探测**前缀，并把它写进
# rules.ninja 的 `msvc_deps_prefix`；Ninja 之后就用这串去匹配每次编译的输出、
# 记录头文件依赖。探测用的子进程继承本进程环境，所以这里先把 VSLANG 钉成英文：
# 从 VS 中文 UI 启动时它会给 CMake 进程设 VSLANG=2052，cl 打印"注意: 包含文件:"，
# 而 build.bat / 裸 pwsh 构建时 cl 打英文 —— 两边对不上就一条依赖都记不到。
#
# 编译期那一半（`cmake -E env VSLANG=1033` 的 launcher）在下方 MSVC 分支里，
# 两处必须一致，完整成因与症状见那里的长注释。
#
# 用 WIN32 + Ninja 判断而不是 MSVC：project() 之前拿不到编译器 id。这不影响正确性
# —— 本工程在 Windows 上非 MSVC 会直接 FATAL_ERROR（见 project() 之后那段）。
# ============================================================
if(WIN32 AND "${CMAKE_GENERATOR}" MATCHES "Ninja")
    set(ENV{VSLANG} "1033")
endif()

project(VideoEye VERSION 2.3.0 LANGUAGES C CXX)

# Windows 下只能走 MSVC（vcpkg triplet 是 x64-windows）。
# 若 PATH 里混了 MSYS2/MinGW，CMake 会静默选中 c++.exe，之后链接 .lib 时才炸出
# 莫名其妙的错误 —— 这里提前拦住。
if(WIN32 AND NOT MSVC)
    message(FATAL_ERROR
        "检测到非 MSVC 编译器: ${CMAKE_CXX_COMPILER}\n"
        "VideoEye 在 Windows 上必须使用 MSVC。\n"
        "请从 \"x64 Native Tools Command Prompt for VS 2022\" 启动，"
        "或使用 cmake --preset release（已内置 cl.exe 路径）。\n"
        "若只是 PATH 里混入了 MSYS2/MinGW，请把它从 PATH 中移除后重新配置。")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(MSVC)
    add_compile_options(/permissive- /Zc:__cplusplus /utf-8)
endif()

# ============================================================
# 编译告警
#
# 此前只对 MSVC 设了 /permissive- /Zc:__cplusplus /utf-8，GCC/Clang 侧一条告警
# 开关都没有：未使用变量、隐式窄化、变量遮蔽、返回类型不一致、可疑的位运算这些
# 编译器本来就白送的问题，全靠人读代码。clang-tidy 硬门只覆盖改动文件的十几个
# 语义检查，补不上这一层的缺口。
#
# 分两步走，与 clang-tidy 的策略一致：
#   1) VIDEOEYE_COMPILER_WARNINGS（默认 ON）只负责"把告警打出来"，不拦构建；
#   2) VIDEOEYE_WARNINGS_AS_ERRORS（默认 OFF）供 CI / 本地自检把告警升级为错误。
#
# 为什么默认打开第一步: 告警不是错误，存量噪声只会让日志变长；而它一旦关着，
# 新代码写出的真问题就一直没人看见。
#
# 存量噪声的处理原则：只压制"确实改不了或故意为之"的类别，不整体 -w。
#   * unused-parameter / C4100: 回调签名、虚函数覆盖里的形参常常故意不用，
#     逐个加 (void)param 或改名会把重点淹没在噪声里。
# 新增 -Wno-xxx / /wdxxxx 请在提交说明里写清为什么。
# ============================================================
option(VIDEOEYE_COMPILER_WARNINGS "打开编译器告警（MSVC /W4；GCC/Clang -Wall -Wextra）" ON)
option(VIDEOEYE_WARNINGS_AS_ERRORS "把编译告警升级为错误（CI / 本地自检用）" OFF)

if(VIDEOEYE_COMPILER_WARNINGS)
    if(MSVC)
        add_compile_options(/W4 /wd4100)
    else()
        add_compile_options(-Wall -Wextra -Wno-unused-parameter)
    endif()
endif()

if(VIDEOEYE_WARNINGS_AS_ERRORS)
    if(MSVC)
        add_compile_options(/WX)
    else()
        add_compile_options(-Werror)
    endif()
endif()

# ============================================================
# 编译缓存 (ccache)
#
# 为什么加: CI 每次都是干净 runner，Linux 侧同一个 commit 的全量构建要从头编
# 一百多个 TU（实测 .ninja_log 合计约 9700s CPU / 16 核）。ccache 把跨次构建的
# 编译结果留下来，只改几个文件时后续构建基本只剩链接。
#
# 只在非 MSVC 下启用 —— Windows 侧的 CMAKE_CXX_COMPILER_LAUNCHER 被下面
# VSLANG=1033 那层占用了，要叠 ccache 必须做链式组合，不是 set 一次就完事。
#
# 关掉: -DVIDEOEYE_USE_CCACHE=OFF
# ============================================================
option(VIDEOEYE_USE_CCACHE "找到 ccache 时用它做编译缓存（仅 GCC/Clang）" ON)
if(VIDEOEYE_USE_CCACHE AND NOT MSVC AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(VIDEOEYE_CCACHE_PROGRAM ccache)
    if(VIDEOEYE_CCACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER "${VIDEOEYE_CCACHE_PROGRAM}"
            CACHE STRING "ccache" FORCE)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${VIDEOEYE_CCACHE_PROGRAM}"
            CACHE STRING "ccache" FORCE)
        message(STATUS "ccache 已启用: ${VIDEOEYE_CCACHE_PROGRAM}")
    endif()
endif()

# ============================================================
# 头文件依赖追踪（Ninja + MSVC 的 /showIncludes 前缀）
#
# 症状：改了一个被几十个 TU 包含的头文件，增量构建却只重编几个文件；
# 跑测试出现 0xC0000374 / 0xC0000409（堆损坏 / 栈缓冲区），重跑一次有时又好了。
#
# 根因：Ninja 的 `deps = msvc` 靠**字符串匹配** cl 打印的
# "Note: including file: <路径>" 来记录依赖，那一串前缀写在 rules.ninja 的
# `msvc_deps_prefix` 里，而它是 configure 时从 cl 的实际输出里探测出来的。
# 一旦 configure 与 build 的 cl **消息语言**不一致（典型场景：在 VS 中文 UI 里
# configure，VS 会给 CMake 进程设 VSLANG=2052，cl 打印"注意: 包含文件:"；
# 之后用 build.bat 或裸 pwsh 构建，cl 又退回英文），前缀就永远匹配不上 ——
# 于是**一条头文件依赖都记不到**，改了头等于没改，链接出来的是新旧结构体混编的
# 二进制。这类问题不会报编译错误，只会表现为随机崩溃。
#
# 修法：两边都钉死成英文，且不依赖调用者的环境。
#   1. 探测侧：文件顶部在 project() 之前 `set(ENV{VSLANG} 1033)`，让 CMake 探测到的
#      前缀就是英文（那一行必须早于 project()，探测在 project() 里跑）；
#   2. 编译侧：编译命令前面加 `cmake -E env VSLANG=1033`，强制 cl 说英文
#      （即使从 VS 中文 UI 构建，父进程的 VSLANG=2052 也会被覆盖）。
#
# 只在 MSVC + Ninja 下生效；Linux/macOS（GCC/Clang + depfile）本来就是精确的。
# 回归验证：`touch core/domain/model/AnalysisResult.h && ninja -n` 应看到几十上百条
# 编译边，而不是个位数。
# ============================================================
if(MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    # ---- Windows 侧可选的 sccache ----
    #
    # Linux 那边由 VIDEOEYE_USE_CCACHE 兜住（直接挂在 launcher 上就行）；Windows
    # 不能直接套同一个写法，因为下面这层 launcher 是用来把 cl 的输出钉成英文的
    #（见文件顶部依赖追踪那段）—— 覆盖了它，头文件依赖追踪就废了。
    #
    # 正确做法是**串在 env 之后**（而不是替换）：
    #   cmake -E env VSLANG=1033  ->  sccache  ->  cl.exe
    # `cmake -E env` 先设好环境再 exec sccache，sccache 再原样 exec cl，
    # 环境变量一路继承下去，两条要求同时满足。
    option(VIDEOEYE_USE_SCCACHE "MSVC 下用 sccache 做编译缓存（需要 PATH 里有 sccache）" OFF)
    set(_ve_msvc_launcher "${CMAKE_COMMAND};-E;env;VSLANG=1033")
    if(VIDEOEYE_USE_SCCACHE)
        find_program(VIDEOEYE_SCCACHE_PROGRAM sccache)
        if(VIDEOEYE_SCCACHE_PROGRAM)
            list(APPEND _ve_msvc_launcher "${VIDEOEYE_SCCACHE_PROGRAM}")
            message(STATUS "sccache 已贯穿到 VSLANG launcher 之后: ${VIDEOEYE_SCCACHE_PROGRAM}")
        else()
            message(WARNING "VIDEOEYE_USE_SCCACHE=ON 但没找到 sccache，按未启用处理")
        endif()
    endif()

    # 不覆盖用户自己配的 launcher（ccache / sccache 等）：只有空着才填。
    if(NOT CMAKE_C_COMPILER_LAUNCHER)
        set(CMAKE_C_COMPILER_LAUNCHER "${_ve_msvc_launcher}"
            CACHE STRING "强制 cl 输出英文消息，见 CMakeLists 顶部依赖追踪说明" FORCE)
    endif()
    if(NOT CMAKE_CXX_COMPILER_LAUNCHER)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${_ve_msvc_launcher}"
            CACHE STRING "强制 cl 输出英文消息，见 CMakeLists 顶部依赖追踪说明" FORCE)
    endif()

    # ---- 守卫：前缀必须是英文，且与上面 launcher 强制出来的语言一致 ----
    #
    # 为什么需要它：探测结果被缓存进 CMakeFiles/<ver>/CMakeCXXCompiler.cmake，
    # 每次 configure 都会把当初探测到的值重新 set 回来。顶部那句 set(ENV{VSLANG})
    # 只对"下一次重新探测"有效，管不到已经在中文 UI 里配过的老树；而生成器在
    # project() 里就把值取走了，之后在 CMakeLists 里改也来不及（实测无效）。
    #
    # 与其让它在半年后表现为"改了头却像没改、测试随机 0xC0000374"，不如当场拦下来：
    # 删掉那份缓存的探测结果，重配一次就恢复。
    string(STRIP "${CMAKE_CXX_CL_SHOWINCLUDES_PREFIX}" _ve_showincludes_prefix)
    if(NOT _ve_showincludes_prefix STREQUAL "Note: including file:")
        message(FATAL_ERROR
            "头文件依赖追踪已失效：Ninja 记录的前缀是 \"${CMAKE_CXX_CL_SHOWINCLUDES_PREFIX}\"，"
            "而构建时 cl 会打印英文（由 launcher 里的 VSLANG=1033 强制）。\n"
            "两者对不上时一条头文件依赖都记不到 —— 改头文件不会触发重编，"
            "链接出来是不同结构体布局混编的二进制，表现为随机的 0xC0000374 / 0xC0000409。\n"
            "\n"
            "成因：本机曾在 MSVC 中文消息的进程里 configure 过一次（VS 中文 UI 会给 CMake\n"
            "设 VSLANG=2052），探测到的前缀被缓存进了 CMakeFiles/<版本>/CMakeCXXCompiler.cmake。\n"
            "\n"
            "修复（一次性）：删除缓存的编译器探测结果后重新 configure —— \n"
            "  ${CMAKE_BINARY_DIR}/CMakeFiles/${CMAKE_VERSION}/CMakeCXXCompiler.cmake\n"
            "  ${CMAKE_BINARY_DIR}/CMakeFiles/${CMAKE_VERSION}/CMakeCCompiler.cmake\n"
            "或直接删掉整个构建目录重配（CMakeLists 顶部已把 VSLANG 钉成 1033，重配即可自愈）。")
    endif()
endif()

# ============================================================
# 预编译头（PCH）
#
# 背景：全量构建约 10100s CPU，其中编译占 8883s；ui 层单 TU 均值 11.8s、
# core 7.1s，成本大头是反复解析同一批 Qt / 标准库头文件。PCH 是这类成本唯一
# 能一次性摊薄的手段。
#
# 为什么默认**关闭**：收益依赖"每个目标有多少 TU"和"PCH 命中率"，两者都得实测。
# 显然不合算的一类已经排除 —— 给只有 1~3 个 TU 的目标单独生成一份 PCH 是净亏
# （129 个测试 exe 平均才 3.7 TU），所以下面按 VIDEOEYE_PCH_MIN_SOURCES 卡阈值，
# 只给大目标加。开启前应在 CI 里 A/B 一次：(a) 全量墙钟 (b) ccache/sccache 命中率。
#
# 源码不需要改一行：CMake 在 MSVC 下用 /FI 把 cmake_pch.hxx 强制注入每个 TU
# （实测确认），GCC/Clang 下用 -include，语义等价。
#
# 用哪个头由"该目标的依赖闭包里有没有 Qt6::Widgets / Qt6::Core"决定：
# 闭包扫描是必要的，因为 Qt 经常是间接依赖（例：VideoEyePlayback 经由
# VideoEyeQtAdapters 才碰到 Qt6::Core），只看 LINK_LIBRARIES 会漏判成"不用 Qt"，
# 于是白白丢掉大头收益。
# ============================================================
option(VIDEOEYE_USE_PCH "启用预编译头（默认关闭：收益需按目标实测，见上方注释）" OFF)
set(VIDEOEYE_PCH_MIN_SOURCES 6 CACHE STRING "少于该数量的编译单元的目标不生成 PCH（得不偿失）")
set(VIDEOEYE_PCH_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake/pch")

# 递归判断目标的依赖闭包里有没有某个 Qt 模块
function(_videoeye_closure_has_lib _result _target _needle)
    set(_queue "${_target}")
    set(_visited "")
    while(_queue)
        list(POP_FRONT _queue _cur)
        if(NOT TARGET "${_cur}")
            continue()
        endif()
        if("${_cur}" IN_LIST _visited)
            continue()
        endif()
        list(APPEND _visited "${_cur}")
        get_target_property(_libs "${_cur}" LINK_LIBRARIES)
        get_target_property(_ilibs "${_cur}" INTERFACE_LINK_LIBRARIES)
        foreach(_lib IN LISTS _libs _ilibs)
            if("${_lib}" STREQUAL "${_needle}" OR "${_lib}" MATCHES "^${_needle}::")
                set(${_result} TRUE PARENT_SCOPE)
                return()
            endif()
            list(APPEND _queue "${_lib}")
        endforeach()
    endwhile()
    set(${_result} FALSE PARENT_SCOPE)
endfunction()

# 登记候选目标：由 videoeye_add_module / videoeye_add_test 各自登记，
# 在所有目标都定义完之后统一处理 —— 那时 LINK_LIBRARIES 才齐全。
function(videoeye_register_pch_candidate name)
    set_property(GLOBAL APPEND PROPERTY VIDEOEYE_PCH_CANDIDATES "${name}")
endfunction()

# 统一开 PCH。必须在所有 add_subdirectory 之后调用。
function(videoeye_apply_pch)
    if(NOT VIDEOEYE_USE_PCH)
        return()
    endif()
    get_property(_candidates GLOBAL PROPERTY VIDEOEYE_PCH_CANDIDATES)
    list(REMOVE_DUPLICATES _candidates)
    list(LENGTH _candidates _candidates_count)
    set(_applied 0)
    foreach(_t IN LISTS _candidates)
        if(NOT TARGET "${_t}")
            continue()
        endif()
        get_target_property(_srcs "${_t}" SOURCES)
        set(_n 0)
        foreach(_s IN LISTS _srcs)
            if("${_s}" MATCHES "\\.(c|cc|cpp|cxx)$")
                math(EXPR _n "${_n} + 1")
            endif()
        endforeach()
        if(_n LESS VIDEOEYE_PCH_MIN_SOURCES)
            continue()
        endif()
        _videoeye_closure_has_lib(_has_widgets "${_t}" "Qt6::Widgets")
        _videoeye_closure_has_lib(_has_core "${_t}" "Qt6::Core")
        if(_has_widgets)
            set(_h "${VIDEOEYE_PCH_DIR}/videoeye_pch_qtwidgets.h")
        elseif(_has_core)
            set(_h "${VIDEOEYE_PCH_DIR}/videoeye_pch_qt.h")
        else()
            set(_h "${VIDEOEYE_PCH_DIR}/videoeye_pch_std.h")
        endif()
        target_precompile_headers(${_t} PRIVATE "${_h}")
        math(EXPR _applied "${_applied} + 1")
    endforeach()
    message(STATUS "PCH: ${_applied}/${_candidates_count} 个目标启用（阈值 ${VIDEOEYE_PCH_MIN_SOURCES} 个编译单元）")
endfunction()

# ============================================================
# Fuzz 入口开关（阶段 3.3）
#
# libFuzzer 运行时只随 clang 分发，且本项目只在 Linux 上跑 fuzz（CI 同款）。
# 打开后整个项目带 ASan/UBSan 插桩：库侧用 fuzzer-no-link（插桩但不接 fuzzer
# main），四个入口在 tests/fuzz/ 各自补 -fsanitize=fuzzer 拿到运行时与 main。
# 打开本开关的构建树**不用于发布**，只用于 fuzz 与 sanitizer 验证。
# ============================================================
option(VIDEOEYE_ENABLE_FUZZERS "构建 libFuzzer 入口（仅 Linux + clang）" OFF)
if(VIDEOEYE_ENABLE_FUZZERS)
    # 不满足条件时直接报错而不是静默跳过：否则会是"看起来开了、其实一个 fuzz
    # 目标都没建"的假绿。守卫必须放在最前，早于任何 target 定义。
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR
            "VIDEOEYE_ENABLE_FUZZERS 只支持 Linux: libFuzzer 运行时不提供 Windows 版。\n"
            "当前平台: ${CMAKE_SYSTEM_NAME}")
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR
            "VIDEOEYE_ENABLE_FUZZERS 需要 clang（-fsanitize=fuzzer 是 clang 专属）。\n"
            "当前编译器: ${CMAKE_CXX_COMPILER_ID}")
    endif()
    message(STATUS "Fuzz 入口已启用: 全项目 ASan/UBSan 插桩（fuzzer-no-link）")
    # -fno-sanitize-recover=undefined 不是可选项，是这套门禁成立的前提：
    # UBSan 默认是 recover 模式 —— 报一行 "runtime error: signed integer overflow"
    # 然后**继续跑**，进程照常退出 0。于是 job 全绿、日志里躺着十几条 UB：
    # 既没人会去翻 artifact（压根没生成），也就没人知道解析器在溢出。
    # 加上它之后 UB 直接 abort → libFuzzer 当崩溃处理 → 非 0 退出 + 落复现输入。
    # （ASan 本身就是不可恢复的，不需要单独开关。）
    add_compile_options(
        -fsanitize=fuzzer-no-link,address,undefined
        -fno-sanitize-recover=undefined
        -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# ============================================================
# 覆盖率采集（仅 GCC/Clang）
#
# 项目此前没有任何覆盖率采集: 147 组 ctest 全绿只能说明"跑过了", 说明不了
# "解析层/UI 层还有多少代码从没被任何用例执行过"。打开本开关后 CMake 在编译与
# 链接期加 --coverage, 产物落 .gcda; CI 的 coverage job 用 gcovr 汇总。
#
# 第一轮是**摸底**, 不设硬阈值 —— 先拿到基线, 再按模块逐步收紧。刻意不做成
# preset 默认开启: 插桩会显著拖慢测试, 日常 test job 不需要。
# MSVC 没有 --coverage, Windows 侧要用 OpenCppCoverage, 所以这里直接报错,
# 避免"开了开关却什么都没采集到"的假绿。
# ============================================================
option(VIDEOEYE_ENABLE_COVERAGE "生成 gcov 覆盖率数据（仅 GCC/Clang）" OFF)
if(VIDEOEYE_ENABLE_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR
            "VIDEOEYE_ENABLE_COVERAGE 只支持 GCC/Clang（--coverage）。\n"
            "Windows 请改用 OpenCppCoverage 或覆盖率 job 的 Linux 路径。")
    endif()
    message(STATUS "覆盖率已启用: --coverage 插桩（产物落 .gcda，配合 gcovr 汇总）")
    add_compile_options(--coverage)
    add_link_options(--coverage)
endif()

# ============================================================
# 依赖: 只有 Qt Widgets 与 FFmpeg（预编译）
# ============================================================
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# 不用 REQUIRED：找不到时官方只报一句 "Could not find FindQt6.cmake"，
# 看不出该跑哪条命令。背景：build/release、build/test-release 的 CMakeCache 里
# VCPKG_MANIFEST_INSTALL=OFF（依赖由 scripts/run-vcpkg-install.ps1 预装），
# 此时 configure 不会自动补装，只在 VCPKG_INSTALLED_DIR 里翻 Qt6Config.cmake。
find_package(Qt6 QUIET COMPONENTS Widgets)
if(NOT Qt6_FOUND)
    message(FATAL_ERROR
        "未找到 Qt6 —— vcpkg 依赖没装好。\n"
        "  安装树: ${VCPKG_INSTALLED_DIR}（应存在 share/Qt6/Qt6Config.cmake）\n"
        "  Windows 修法: powershell -File scripts/run-vcpkg-install.ps1 -Config release -Feature tests\n"
        "  或让 configure 自己装: cmake -DVCPKG_MANIFEST_INSTALL=ON -S . -B <build 目录>")
endif()
include(cmake/deps/FFmpegPrebuilt.cmake)
include(cmake/deps/FfmpegTool.cmake)
include(cmake/deps/RuntimeDeploy.cmake)

# 原生 ffmpeg 可执行程序: 生成的头文件里带着"配置期探测到的路径 / 是否随包分发",
# 「FFmpeg 命令工作台」页据此给出默认值，用户仍可在设置里覆盖。
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/config/FfmpegToolConfig.h.in"
    "${VIDEOEYE_GENERATED_INCLUDE_DIR}/videoeye/FfmpegToolConfig.h"
    @ONLY
)

# ============================================================
# 目标
# ============================================================
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# 源文件清单已随 target 定义拆到各目录的 CMakeLists.txt（见下面“模块目标”一节的
# add_subdirectory）。一个 glob 对应一个 target，目录归属就是依赖边界。

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Threads REQUIRED)

# ============================================================
# 模块目标
#
# 分层的大前提是**依赖方向单向**（箭头指向被依赖方，反向一律不允许）:
#
#     domain          纯结果/值类型 (无 FFmpeg, 无 analyzer)
#     infrastructure  配置 / 序列化 / 日志 / 线程
#     ffmpeg_io       FFmpeg 阻塞 IO 的中断/超时 (叶子模块: 分析/播放/导出共用)
#     media           容器字节级解析 + 码流参数集解析 (codec / container / probe / streaming)
#     analysis        分析器与编排
#     qc              规则 / 批处理 / 对比
#     reporting       报告导出
#     playback        播放会话 / 解码 / 抽帧
#     exporter        转码导出
#     ffmpegtools     命令行工作台的执行器与字典
#
# 之所以要让每一层都真成为一个 target（而不是只建目录）：目录只是命名习惯，编译器
# 不认识 —— 能被机器检查的只有 target_link_libraries 那条边，缺了它跨层调用会在链接期
# 报 undefined reference。
#
# 但要清楚这条约束**拦不住什么**：所有模块的 include 目录都是仓库根（见下面的
# videoeye_add_module），所以任何模块写 #include "core/xxx.h" 都能编译通过。链接期能
# 拦的只有"没声明这条边的调用"，而主程序 ui 显式链了全部模块 —— 对 ui 层来说约束力为零。
# 依赖**方向**的检查在 scripts/check_layering.py（CI 与 pre-commit 都跑），别指望 CMake。
#
# 由 CMake 能真正约束的一条，是 PUBLIC/PRIVATE 的选择：**公共头**里出现的类型与系统依赖，
# 其所属 target 必须挂在 PUBLIC 上（否则 include 这个头的外部目标拿不到它的 include 目录）。
# 反例见 VideoEyePlayback -> VideoEyeQtAdapters（P2-8）。这条不再"只能靠人读代码守"：
# scripts/audit_link_visibility.py 检查"公共头闭包需要的 Qt / FFmpeg 依赖有没有从 PUBLIC
# 边透出去"（CI / pre-commit / ctest 都跑）。
# ============================================================
function(videoeye_add_module name)
    add_library(${name} STATIC ${ARGN})
    # 所有模块的 include 都写成从仓库根算起（"core/analysis/xxx.h"），所以只需要根目录。
    target_include_directories(${name} PUBLIC
        ${PROJECT_SOURCE_DIR}
        ${VIDEOEYE_GENERATED_INCLUDE_DIR}
    )
    set_target_properties(${name} PROPERTIES AUTOMOC ON)
    videoeye_register_pch_candidate(${name})
endfunction()

# ============================================================
# 模块目标：按目录装配
#
# 22 个 target 的定义（源清单 + 依赖边 + PUBLIC/PRIVATE 归属）已拆到各自目录：
#   infrastructure/CMakeLists.txt       VideoEyeInfrastructure
#   core/domain/CMakeLists.txt          VideoEyeDomain
#   core/ffmpeg_io/CMakeLists.txt       VideoEyeFfmpegIo
#   core/media/CMakeLists.txt           VideoEyeMedia
#   core/analysis/CMakeLists.txt        VideoEyeCodec / VideoEyeAnalysisPackage /
#                                       VideoEyeAnalysisQuality / VideoEyeAnalysis
#   core/player/CMakeLists.txt          VideoEyePlayback
#   core/exporter/CMakeLists.txt        VideoEyeExporter
#   core/repair/CMakeLists.txt          VideoEyeRepair
#   core/qt/CMakeLists.txt              VideoEyeQtAdapters
#   core/qc/CMakeLists.txt              VideoEyeQcRules / VideoEyeQc
#   core/reporting/CMakeLists.txt       VideoEyeReporting
#   core/ffmpeg/CMakeLists.txt          VideoEyeFfmpegTools
#   ui/CMakeLists.txt                   VideoEyeUiCharts / VideoEyeUiTheme /
#                                       VideoEyeReportingPanel / VideoEyeUiAnalysisWidgets /
#                                       VideoEyeUiAnalysisPages / VideoEyeUi
#
# 进入顺序 = 依赖方向（细节见 core/CMakeLists.txt）。target 名、依赖边与
# tests/CMakeLists.txt 里的测试注册都不变。
# ============================================================
add_subdirectory(infrastructure)
add_subdirectory(core)
add_subdirectory(ui)

# ============================================================
# 迁移期兼容层已删除
#
# VideoEyeCore 曾经是唯一的静态库(core/ + utils/ 塞在一起), 分层之后退化成一个
# "把十层全部 PUBLIC 出去"的 INTERFACE target。它让每个调用方都能编译, 代价是
# 依赖关系重新变得不可见 —— 上次正是因为它, Playback -> Exporter 这条边一直没暴露。
# 现在主程序与全部测试都显式链自己需要的模块, 这个 target 也就没有存在意义了。
# 如果哪天确实需要"全部模块", 请显式列出来, 别再引入聚合层。
# ============================================================

# 主题资源（复选框勾选图标等）：QSS 画不出勾选符号，用 qrc 把 PNG 编进可执行文件。
# 只给主程序 —— 测试不应用深色主题，链接时少一份资源无关紧要。
qt6_add_resources(VIDEOEYE_THEME_RESOURCES ui/theme/theme.qrc)

add_executable(${PROJECT_NAME}
    ui/app/main.cpp
    ${VIDEOEYE_THEME_RESOURCES}
)
# 入口只负责 QApplication + MainWindow，界面实现全部来自 VideoEyeUi。
# 模块依赖仍显式列出（VideoEyeUi 内部走 PRIVATE 边），让"界面到底依赖什么"保持可见。
target_link_libraries(${PROJECT_NAME} PRIVATE
    VideoEyeUi
    VideoEyePlayback
    VideoEyeExporter
    VideoEyeReporting
    VideoEyeRepair
    VideoEyeQc
    VideoEyeReportingPanel
    VideoEyeFfmpegTools
    VideoEyeAnalysis
    VideoEyeMedia
    VideoEyeDomain
    VideoEyeInfrastructure
    Qt6::Widgets
)
if(TARGET VideoEyeQtAdapters)
    target_link_libraries(${PROJECT_NAME} PRIVATE VideoEyeQtAdapters)
endif()

# Windows 可执行文件图标：资源管理器 / 任务栏 / Alt-Tab 取的是 exe 内嵌资源，
# 这一步只有 Windows 有（.rc 交给资源编译器）；Linux/macOS 的窗口图标走 qrc，
# 见 ui/app/main.cpp 的 setWindowIcon。图标产物由 scripts/gen_icon.py 从
# ui/theme/assets/app_icon.svg 生成，别手改 .ico / .png。
if(WIN32)
    target_sources(${PROJECT_NAME} PRIVATE ui/theme/assets/app.rc)
endif()

# FFmpeg 运行时部署 (Windows 拷 DLL / Linux、macOS 拷 .so、.dylib 并设 rpath)
videoeye_deploy_ffmpeg(${PROJECT_NAME})
# 原生 ffmpeg 可执行程序 (Windows 随包分发时拷到可执行文件旁)
videoeye_deploy_ffmpeg_tool(${PROJECT_NAME})

# ============================================================
# Windows 运行时部署 (Qt)
# ============================================================
if(WIN32)
    # Windows 没有 rpath，DLL 只能靠"与可执行文件同目录"。
    # 具体的部署步骤在 add_subdirectory(tests) 之后由
    # videoeye_finalize_windows_runtime() 统一组装 —— 这里只登记目标。
    videoeye_register_runtime_target(${PROJECT_NAME})

    # Qt 插件 (platforms/qwindows.dll 等) 只有主程序需要, 单元测试不跑 Qt 事件循环。
    # 搜索路径要覆盖 Qt 的三种常见布局: 官方安装包(Tools/Qt/bin)、vcpkg(<root>/tools/Qt6/bin)、
    # Linux/macOS(<root>/libexec 或 lib/qt6/libexec)。
    set(_windeployqt_hints "")
    if(Qt6_DIR)
        # <root>/lib/cmake/Qt6 -> <root>
        get_filename_component(_qt_root "${Qt6_DIR}/../../.." ABSOLUTE)
        list(APPEND _windeployqt_hints
            "${_qt_root}/tools/Qt6/bin" "${_qt_root}/bin"
            "${_qt_root}/libexec" "${_qt_root}/lib/qt6/libexec")
    endif()
    foreach(_prefix IN LISTS CMAKE_PREFIX_PATH)
        list(APPEND _windeployqt_hints
            "${_prefix}/tools/Qt6/bin" "${_prefix}/bin" "${_prefix}/libexec")
    endforeach()
    if(DEFINED ENV{QTDIR})
        list(APPEND _windeployqt_hints "$ENV{QTDIR}/bin")
    endif()

    find_program(WINDEPLOYQT windeployqt HINTS ${_windeployqt_hints})
    if(WINDEPLOYQT)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${WINDEPLOYQT}
                --no-opengl-sw --no-translations --no-system-d3d-compiler --no-compiler-runtime
                --dir "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
                "$<TARGET_FILE:${PROJECT_NAME}>"
            COMMENT "Deploy Qt plugins"
            VERBATIM
        )
    else()
        message(STATUS "未找到 windeployqt，跳过 Qt 插件部署（仅影响打包分发，不影响构建）")
    endif()

    # offscreen 平台插件补一份。
    #
    # windeployqt 只带"当前桌面需要的那个平台插件"（Windows 上就是 qwindows），于是
    # 无显示器环境（CI、远程会话、干净的构建机）里跑 QApplication 会在平台插件加载阶段
    # 直接 qFatal 崩掉，报错还看不出跟测试有什么关系。offscreen 是 Qt 官方的无头平台
    # 插件，显式补上之后 UI 单元测试用 QT_QPA_PLATFORM=offscreen 就能稳定跑。
    set(_qt_extra_platform_plugins "")
    list(APPEND _qt_plugin_root_candidates
        "${_qt_root}/plugins" "${_qt_root}/Qt6/plugins"
        "${Qt6_DIR}/../../plugins" "${Qt6_DIR}/../../Qt6/plugins")
    # 从 Qt6::Core 的导入库/库文件位置反推 kit 根：不同发行布局层级不同
    # （官方安装包 <Qt>/<ver>/<kit>/plugins；vcpkg <installed>/<triplet>/Qt6/plugins），
    # 硬算层级迟早会踩到另一种布局。
    if(TARGET Qt6::Core)
        get_target_property(_qt_core_loc Qt6::Core IMPORTED_IMPLIB_RELEASE)
        if(NOT _qt_core_loc)
            get_target_property(_qt_core_loc Qt6::Core IMPORTED_LOCATION_RELEASE)
        endif()
        if(_qt_core_loc)
            get_filename_component(_qt_lib_dir "${_qt_core_loc}" DIRECTORY)
            get_filename_component(_qt_kit_root "${_qt_lib_dir}" DIRECTORY)
            list(PREPEND _qt_plugin_root_candidates "${_qt_kit_root}/plugins")
        endif()
    endif()
    foreach(_plugin_root ${_qt_plugin_root_candidates})
        foreach(_platform_plugin qoffscreen qminimal)
            if(EXISTS "${_plugin_root}/platforms/${_platform_plugin}.dll")
                list(APPEND _qt_extra_platform_plugins "${_plugin_root}/platforms/${_platform_plugin}.dll")
            endif()
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES _qt_extra_platform_plugins)
    if(_qt_extra_platform_plugins)
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${PROJECT_NAME}>/platforms"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_qt_extra_platform_plugins}
                    "$<TARGET_FILE_DIR:${PROJECT_NAME}>/platforms"
            COMMENT "Deploy extra Qt platform plugins (offscreen/minimal)"
            VERBATIM
        )
    else()
        message(STATUS "未找到 offscreen/minimal 平台插件，UI 测试将使用默认平台")
    endif()
endif()

# ============================================================
# 安装
# ============================================================
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)
# FFmpeg 动态库: Windows 扁平布局进 bin/, Linux/macOS 进 lib/ (由 INSTALL_RPATH 指过去)
videoeye_install_ffmpeg()
# 原生 ffmpeg 可执行程序: 只装 Windows 随包的那份; Linux/macOS 用系统 ffmpeg, 不塞进安装树
videoeye_install_ffmpeg_tool()

# 第三方许可证文本与声明。
# MIT 只覆盖 VideoEye 自己的源码，不覆盖随包分发的 FFmpeg / Qt6 二进制 —— 安装树里
# 必须有这两家的许可证全文与一份 THIRD_PARTY_NOTICES，否则发出去的包不合规。
include(cmake/deps/ThirdPartyNotices.cmake)
videoeye_install_third_party_notices()

if(WIN32)
    # 安装树同样要跑一遍依赖闭包 —— 打包出去的东西比 build 目录更容易漏文件,
    # 而且漏了之后只有目标机器上才会暴露。
    videoeye_windows_runtime_search_dirs(_install_search_dirs)

    # 安装期要扫的可执行文件（GUI，以及 Windows 下随包分发的 ffmpeg.exe）
    #
    # 注意 \${CMAKE_INSTALL_PREFIX}: 必须让它在安装时才求值。写成 ${CMAKE_INSTALL_PREFIX}
    # 的话, 这里烤进去的是配置期的默认值(C:/Program Files (x86)/VideoEye), 于是
    # `cmake --install build/release --prefix <别的目录>` 会去扫一个并不存在的路径,
    # 报 "输入文件不存在" —— 安装到默认前缀时恰好对得上, 所以这个坑一直没暴露。
    set(_install_inputs "\${CMAKE_INSTALL_PREFIX}/bin/$<TARGET_FILE_NAME:${PROJECT_NAME}>")
    # 随包分发的 ffmpeg.exe 也要扫: 它可能不是我们预编译包里的那份(用户显式指定),
    # 那样它依赖的 DLL 未必在 FFMPEG_WINDOWS_DLLS 里。
    if(VIDEOEYE_FFMPEG_TOOL_BUNDLE AND VIDEOEYE_FFMPEG_TOOL_NAME)
        string(APPEND _install_inputs
            ";\${CMAKE_INSTALL_PREFIX}/bin/${VIDEOEYE_FFMPEG_TOOL_NAME}")
    endif()

    # Qt 插件这一步必须在配置期就决定好。
    # install(CODE) 里的脚本是安装时才执行的，那时 WINDEPLOYQT 这个变量并不存在，
    # 写成 if(WINDEPLOYQT) 会被静默判成 false —— 结果就是装出来的程序
    # 起不来（缺 platforms/qwindows.dll），而 install 本身还报成功。
    set(_install_qt_plugins_step "")
    if(WINDEPLOYQT)
        set(_install_qt_plugins_step "
        execute_process(
            COMMAND \"${WINDEPLOYQT}\"
                    --no-opengl-sw --no-translations --no-system-d3d-compiler --no-compiler-runtime
                    --dir \"\${CMAKE_INSTALL_PREFIX}/bin\"
                    \"\${CMAKE_INSTALL_PREFIX}/bin/$<TARGET_FILE_NAME:${PROJECT_NAME}>\"
            RESULT_VARIABLE _res2
            OUTPUT_VARIABLE _out2
            ERROR_VARIABLE _err2)
        message(STATUS \"\${_out2}\")
        if(NOT _res2 EQUAL 0)
            message(FATAL_ERROR \"Qt 插件部署失败: \${_err2}\")
        endif()
        ")
    endif()

    install(CODE "
        execute_process(
            COMMAND \"\${CMAKE_COMMAND}\"
                    \"-DVE_INPUTS=${_install_inputs}\"
                    \"-DVE_DEST=\${CMAKE_INSTALL_PREFIX}/bin\"
                    \"-DVE_SEARCH_DIRS=${_install_search_dirs}\"
                    -P \"${VIDEOEYE_RUNTIME_DEPS_SCAN_SCRIPT}\"
            RESULT_VARIABLE _res
            OUTPUT_VARIABLE _out
            ERROR_VARIABLE _err)
        message(STATUS \"\${_out}\")
        if(NOT _res EQUAL 0)
            message(FATAL_ERROR \"运行时依赖部署失败: \${_err}\")
        endif()
        ${_install_qt_plugins_step}
    ")
endif()

# ============================================================
# 测试
# ============================================================
option(BUILD_TESTING "Build unit tests" OFF)
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()

# ============================================================
# 真实语料校验工具（离线 / nightly）
#
# 这条链路不是单测: 它要一棵外部语料树（几十 GB、数千文件），在 PR 流程里跑不起来。
# 打开开关后构建 tools/media_corpus_validate，由 scripts/validate_corpus.py 驱动，
# 与语料自带的 INDEX.tsv 比对并执行阈值门禁。默认 OFF，不拖慢日常构建。
# ============================================================
option(VIDEOEYE_BUILD_CORPUS_VALIDATOR "构建真实语料校验工具（需要外部语料树）" OFF)
if(VIDEOEYE_BUILD_CORPUS_VALIDATOR)
    add_subdirectory(tools/media_corpus_validate)
endif()

# ============================================================
# 解析性能与规模基准工具（离线 / nightly）
#
# 与语料校验同一定位: 需要额外样本（1 h / 4 h 长视频、>4 GB 截断文件）与较多
# 机器时间，PR 流程不跑。打开开关后由 scripts/benchmark_analysis.py 驱动，
# 采集耗时 / 峰值 RSS / 句柄数并与基线 JSON 做阈值比对。默认 OFF。
# ============================================================
option(VIDEOEYE_BUILD_ANALYSIS_BENCHMARK "构建解析性能与规模基准工具" OFF)
if(VIDEOEYE_BUILD_ANALYSIS_BENCHMARK)
    add_subdirectory(tools/analysis_benchmark)
endif()

# ============================================================
# 视觉 QC 阈值标定探针（离线 / 人工跑）
#
# 视觉缺陷（模糊 / 曝光 / 色偏 / 冻结）的阈值是常数，要拿真实素材的指标分布
# 校对才有依据。探针逐帧落盘指标与缺陷明细，由 scripts/visual_qc_calibrate.py
# 统计"正常素材的误报率"与"触发值相对阈值的余量"。需要外部语料树与整段解码
# 时间，PR 流程不跑。默认 OFF。
# ============================================================
option(VIDEOEYE_BUILD_VISUAL_QC_PROBE "构建视觉 QC 阈值标定探针（需要外部语料树）" OFF)
if(VIDEOEYE_BUILD_VISUAL_QC_PROBE)
    add_subdirectory(tools/visual_qc_probe)
endif()

# ============================================================
# fuzz 入口（阶段 3.3）
#
# 独立于 BUILD_TESTING：libFuzzer 不需要 GTest，也不该被"跑不跑单测"这一个
# 开关绑住。源码在 tests/fuzz/，只链接分析/媒体层（无 Qt，headless 可跑）；
# 平台守卫与 ASan/UBSan 插桩见文件开头的 VIDEOEYE_ENABLE_FUZZERS 块。
# ============================================================
if(VIDEOEYE_ENABLE_FUZZERS)
    add_subdirectory(tests/fuzz)
endif()

# PCH 统一在这里发：此刻所有 add_subdirectory 都跑完了，每个 target 的
# LINK_LIBRARIES 已齐全，才能按"闭包里有没有 Qt"挑对应的头。
videoeye_apply_pch()

# Windows 运行时部署要等所有可执行文件都登记完才能组装。
# 但 add_custom_target 必须在所有目标存在之后 —— 放这里是最后一步。
if(WIN32)
    videoeye_finalize_windows_runtime("$<TARGET_FILE_DIR:${PROJECT_NAME}>")
endif()

# ============================================================
# 打包（CPack）
# ============================================================
# 一个前提：打包的输入必须是 install 出来的树，不能是 build/ 目录。
# build/ 里的可执行文件在 Windows 上靠同目录的 DLL、在 Linux 上靠 rpath 指到
# build/../lib 才能跑起来；只有 install 规则铺出来的那棵树才是"换台机器也能跑"的
# （Qt 插件、依赖闭包、lib/ 都在这一步完成）。所以 release.yml 一律先 install 再 cpack。
#
# 具体用哪个生成器由 CI 决定（cpack -G ...），这里只给出默认值与平台无关的那些
# 字段 —— 默认给的是"一定能成"的归档格式，安装器（NSIS / DEB）需要额外工具，
# 由 workflow 检测工具存在后再追加。
set(CPACK_PACKAGE_NAME "VideoEye")
set(CPACK_PACKAGE_VENDOR "VideoEye contributors")
# Debian 包必须有 maintainer：CPack 在缺 CPACK_PACKAGE_CONTACT 时会 FATAL_ERROR，
# 而 TGZ 那一步照常成功 —— 表现就是「打包到 .deb 才炸」。格式按 Debian 约定写。
set(CPACK_PACKAGE_CONTACT "VideoEye contributors <HZer0K@users.noreply.github.com>")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
set(CPACK_PACKAGE_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
set(CPACK_PACKAGE_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "视频码流分析工具：参数集解析 / 容器结构 / QC 体检 / 逐帧导出")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "VideoEye")
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/HZer0K/VideoEye")
set(CPACK_VERBATIM_VARIABLES YES)
set(CPACK_PACKAGE_CHECKSUM "SHA256")
set(CPACK_THREADS 0)

# 文件名里的平台段要规范: 不直接拿 CMAKE_SYSTEM_PROCESSOR —— 它在 MSVC 下是
# 大写 AMD64、在 M1 上是 arm64，拼进文件名既难看又不一致。
set(VIDEOEYE_PKG_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
string(TOLOWER "${VIDEOEYE_PKG_ARCH}" VIDEOEYE_PKG_ARCH)
if(VIDEOEYE_PKG_ARCH MATCHES "^(amd64|x86_64)$")
    set(VIDEOEYE_PKG_ARCH "x86_64")
elseif(VIDEOEYE_PKG_ARCH MATCHES "^(arm64|aarch64)$")
    set(VIDEOEYE_PKG_ARCH "arm64")
endif()
if(WIN32)
    set(VIDEOEYE_PKG_OS "windows")
elseif(APPLE)
    set(VIDEOEYE_PKG_OS "macos")
else()
    set(VIDEOEYE_PKG_OS "linux")
endif()
set(VIDEOEYE_PKG_PLATFORM "${VIDEOEYE_PKG_OS}-${VIDEOEYE_PKG_ARCH}")
set(CPACK_PACKAGE_FILE_NAME "VideoEye-${PROJECT_VERSION}-${VIDEOEYE_PKG_PLATFORM}")

# NSIS 只接受 .txt / .rtf 的许可证文件，仓库里的 LICENSE 没有扩展名 ——
# 拷一份带扩展名的出来，避免换生成器时才炸。
configure_file("${CMAKE_SOURCE_DIR}/LICENSE"
               "${CMAKE_BINARY_DIR}/VideoEye-LICENSE.txt" COPYONLY)
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_BINARY_DIR}/VideoEye-LICENSE.txt")
set(CPACK_RESOURCE_FILE_README "${CMAKE_SOURCE_DIR}/README.md")

if(WIN32)
    # 默认只出 ZIP（免安装版），NSIS 需要 makensis，由 release.yml 检测后追加
    set(CPACK_GENERATOR "ZIP")
    set(CPACK_NSIS_MANIFEST_DPI_AWARE ON)
    set(CPACK_NSIS_HELP_LINK "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_NSIS_URL_INFO_ABOUT "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_NSIS_CONTACT "${CPACK_PACKAGE_HOMEPAGE_URL}/issues")
    set(CPACK_NSIS_ENABLE_UNINSTALL_BEFORE_INSTALL ON)
    set(CPACK_CREATE_DESKTOP_LINKS "VideoEye")
    set(CPACK_PACKAGE_EXECUTABLES "VideoEye;VideoEye")
elseif(APPLE)
    # macOS 目前产出的是可执行程序 + lib/ 的目录树，不是 .app bundle
    # （主程序没有设 MACOSX_BUNDLE），所以这里只出归档，不发 .dmg。
    set(CPACK_GENERATOR "TGZ")
else()
    set(CPACK_GENERATOR "TGZ")
    # 依赖交给 dpkg-shlibdeps 自动算：写死 libavcodec60 这种名字在 Ubuntu 22.04/24.04
    # 上就是错的（那里是 58 / 60 之外的版本号），而自动推导永远跟着实际链接走。
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    # 与 ZIP/TGZ 统一成 VideoEye-<版本>-<平台>.deb：发布流程、Release 说明和
    # 用户下载页都按这个名字找，DEB-DEFAULT 会生成 videoeye_<版本>_amd64.deb，
    # 与其余产物不一致。
    set(CPACK_DEBIAN_FILE_NAME "VideoEye-${PROJECT_VERSION}-${VIDEOEYE_PKG_PLATFORM}.deb")
    set(CPACK_DEBIAN_PACKAGE_SECTION "video")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "${CPACK_PACKAGE_HOMEPAGE_URL}")
endif()

include(CPack)

# ============================================================
# 摘要
# ============================================================
message(STATUS "")
message(STATUS "VideoEye ${PROJECT_VERSION}  ${CMAKE_BUILD_TYPE}")
message(STATUS "  Qt6:    ${Qt6_VERSION} (Widgets only)")
if(FFMPEG_SOURCE STREQUAL "pkg-config")
    message(STATUS "  FFmpeg: system ${FFMPEG_VERSION} (pkg-config)")
else()
    message(STATUS "  FFmpeg: prebuilt ${FFMPEG_LOCAL_DIR}")
endif()
message(STATUS "  Bundle: VIDEOEYE_BUNDLE_FFMPEG=${VIDEOEYE_BUNDLE_FFMPEG}")
message(STATUS "")
