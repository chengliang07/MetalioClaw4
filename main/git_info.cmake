# 在"编译时"生成 app_git_info.h（而不是 CMake 配置阶段）。
#
# 背景：原先 main/CMakeLists.txt 用 execute_process 在配置阶段取 git 提交号，
# 增量编译不会刷新它，导致设备启动日志长期显示旧提交号；为了修这个问题改成
# 每轮都 idf.py reconfigure，结果配置一变就大面积重编，编译从 1 分钟涨到 5~11 分钟。
#
# 现在改为编译期生成：每次 build 都会跑这个脚本，内容变化才改写文件，
# 因此只有 git 提交真的变了才会重编 main.cc —— 几十秒，而不是十分钟。
#
# 用法（由 CMake 调用）：
#   cmake -DREPO_DIR=<repo> -DOUT_FILE=<header path> -P git_info.cmake

if(NOT DEFINED REPO_DIR OR NOT DEFINED OUT_FILE)
    message(FATAL_ERROR "git_info.cmake: REPO_DIR and OUT_FILE are required")
endif()

execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${REPO_DIR}
    OUTPUT_VARIABLE GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)

execute_process(
    COMMAND git status --porcelain --untracked-files=no
    WORKING_DIRECTORY ${REPO_DIR}
    OUTPUT_VARIABLE GIT_STATUS
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)

if(NOT GIT_COMMIT)
    set(GIT_COMMIT "unknown")
endif()

if(GIT_STATUS)
    set(GIT_DIRTY 1)
else()
    set(GIT_DIRTY 0)
endif()

set(GEN_CONTENT "// 自动生成，请勿手工编辑：编译时写入真实 git 信息
#undef APP_GIT_COMMIT
#undef APP_GIT_DIRTY
#define APP_GIT_COMMIT \"${GIT_COMMIT}\"
#define APP_GIT_DIRTY ${GIT_DIRTY}
")

get_filename_component(OUT_DIR ${OUT_FILE} DIRECTORY)
file(MAKE_DIRECTORY ${OUT_DIR})

set(OLD_CONTENT "")
if(EXISTS ${OUT_FILE})
    file(READ ${OUT_FILE} OLD_CONTENT)
endif()

if(NOT OLD_CONTENT STREQUAL GEN_CONTENT)
    file(WRITE ${OUT_FILE} "${GEN_CONTENT}")
    message(STATUS "Firmware provenance: ${GIT_COMMIT} dirty=${GIT_DIRTY}")
endif()
