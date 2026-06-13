cmake_minimum_required(VERSION 3.25)

project(
    jtcli
    VERSION 1.0.0
    DESCRIPTION "Modern SSH/SFTP desktop client built on jtUI"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ============================================================
# Version metadata — 由 CMake 注入到生成的 src/app/version.hpp,
# 单一来源 (project VERSION) 驱动 about dialog / crash log / 未来线上
# 更新检测的版本字符串。
#
# 改版本号:改上面的 project(... VERSION x.y.z)。
# 改发布渠道:cmake -DJTCLI_CHANNEL=stable -B build/...
# ============================================================
set(JTCLI_CHANNEL "dev" CACHE STRING "Release channel (dev/beta/stable)")
set_property(CACHE JTCLI_CHANNEL PROPERTY STRINGS "dev" "beta" "stable")

# git short hash — configure 时刻拿一次。不在 git 仓库 / 没 commit 时
# 退化成 "unknown",不让 cmake 步骤失败。
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE JTCLI_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE JTCLI_GIT_RESULT
)
if(NOT JTCLI_GIT_RESULT EQUAL 0)
    set(JTCLI_GIT_COMMIT "unknown")
endif()

string(TIMESTAMP JTCLI_BUILD_DATE "%Y-%m-%d" UTC)

set(JTCLI_VERSION "${PROJECT_VERSION}")
set(JTCLI_VERSION_MAJOR ${PROJECT_VERSION_MAJOR})
set(JTCLI_VERSION_MINOR ${PROJECT_VERSION_MINOR})
set(JTCLI_VERSION_PATCH ${PROJECT_VERSION_PATCH})

set(JTCLI_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/version.hpp.in"
    "${JTCLI_GENERATED_DIR}/app/version.hpp"
    @ONLY
)

# MSVC defaults to the system code page (GBK on zh-CN Windows) when reading
# source files. jtUI headers contain UTF-8 Chinese comments, so without /utf-8
# MSVC garbles multi-byte sequences and the build dies with bogus syntax
# errors in color.hpp / geometry.hpp. Apply globally so jtUI subdir picks it up.
if(MSVC)
    add_compile_options(/utf-8)
endif()

# Don't pull in jtUI's gallery example or test suite when consuming as a subproject.
set(HUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(jtUI-v1.0-rc)

set(JTCLI_SOURCES
    src/main.cpp
    src/app/main_window.cpp
    src/app/clipboard.cpp
    src/app/connection_store.cpp
    src/app/crash_handler.cpp
    src/app/auto_upload.cpp
    src/app/default_open_mode.cpp
    src/app/dialogs/new_connection_dialog.cpp
    src/app/i18n.cpp
    src/app/log.cpp
    src/app/native/cursor.cpp
    src/app/native/file_icons.cpp
    src/app/native/file_picker.cpp
    src/app/native/file_watcher.cpp
    src/app/opened_sessions.cpp
    src/app/paths.cpp
    src/app/proxy_store.cpp
    src/app/proxy_edit_dialog_state.cpp
    src/app/widgets/proxy_edit_dialog.cpp
    src/app/remote_monitor.cpp
    src/app/session.cpp
    src/app/settings.cpp
    src/app/confirm_dialog_state.cpp
    src/app/context_menu_state.cpp
    src/app/name_conflict_dialog_state.cpp
    src/app/ole/drag_source.cpp
    src/app/ole/remote_drag_session.cpp
    src/app/about_dialog_state.cpp
    src/app/settings_dialog_state.cpp
    src/app/deploy_state.cpp
    src/app/deploy_catalog_state.cpp
    src/app/widgets/deploy_wizard.cpp
    src/app/editor_state.cpp
    src/app/host_key_dialog_state.cpp
    src/app/icon_resource.cpp
    src/app/tray_icon.cpp
    src/app/deploy/os_probe.cpp
    src/app/deploy/recipe.cpp
    src/app/deploy/orchestrator.cpp
    src/app/deploy/recipes/sqlite.cpp
    src/app/deploy/recipes/nodejs.cpp
    src/app/deploy/recipes/python311.cpp
    src/app/deploy/recipes/mysql.cpp
    src/app/deploy/recipes/postgresql.cpp
    src/app/deploy/recipes/openclaw.cpp
    src/app/deploy/recipes/hermes_agent.cpp
    src/app/permission_dialog_state.cpp
    src/app/prompt_dialog_state.cpp
    src/app/transfer_state.cpp
    src/app/toast_state.cpp
    src/app/terminal_find_state.cpp
    src/app/ssh/known_hosts.cpp
    src/app/ssh/proxy_connect.cpp
    src/app/ssh/session.cpp
    src/app/system_monitor.cpp
    src/app/terminal/terminal_state.cpp
    src/app/terminal/vt_parser.cpp
)

if(WIN32)
    # Win32 resource script. Embeds:
    #   - jtcli.ico  -> 多尺寸 ICON,Explorer / 任务栏自动用第一个 ICON 资源
    #   - icon.png   -> RCDATA APPICON_PNG,运行时 GDI+ 解码后画到 TitleBar /
    #                   About 对话框上(自定义自绘窗口拿不到 Win32 系统图标)。
    set(JTCLI_RESOURCES src/resources/jtcli.rc)
    add_executable(jtcli WIN32 ${JTCLI_SOURCES} ${JTCLI_RESOURCES})
    if(MINGW)
        target_compile_options(jtcli PRIVATE -municode)
        target_link_options(jtcli PRIVATE -municode)
    endif()
    # comdlg32 for GetOpenFileNameW (file picker), should already be in
    # default-linked libs but be explicit so MinGW also picks it up.
    # gdiplus for runtime PNG decoding of the embedded APPICON_PNG resource.
    # gdi32 for GetDIBits / GetObjectW / DeleteObject in the Win32 file-icon
    # extractor (native/file_icons.cpp): SHGetFileInfoW gives us an HICON,
    # we then GetIconInfo + GetDIBits to read it as BGRA pixels for D2D.
    # dbghelp 给 crash handler 用:CaptureStackBackTrace + SymFromAddr + MiniDumpWriteDump,
    # abort()/uncaught exception/CRT 非法参数 触发时 dump 出 .dmp + 符号化栈到日志,
    # 让 Debug build "Debug Error! abort() has been called" 之类不再两眼一抹黑。
    target_link_libraries(jtcli PRIVATE comdlg32 shell32 gdiplus gdi32 dbghelp)
else()
    add_executable(jtcli ${JTCLI_SOURCES})
endif()

target_include_directories(jtcli PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${JTCLI_GENERATED_DIR}      # 让 #include "app/version.hpp" 找到生成产物
)
target_link_libraries(jtcli PRIVATE jtui::api)

# Optional 单元测试 — 默认 ON。设 -DJTCLI_BUILD_TESTS=OFF 跳过(发布
# 包打包不需要)。
option(JTCLI_BUILD_TESTS "Build jtcli unit tests" ON)
if(JTCLI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Optional: libssh2 (added via vcpkg.json on Windows MSVC builds; not present
# in the Linux mingw-cross dev sanity build). When found, enables the real
# SSH transport in src/app/ssh; when missing the SshSession falls back to a
# stub that simulates connect for UI flow testing.
find_package(Libssh2 CONFIG QUIET)
if(Libssh2_FOUND)
    target_link_libraries(jtcli PRIVATE Libssh2::libssh2)
    target_compile_definitions(jtcli PRIVATE JTCLI_HAVE_LIBSSH2=1)
    if(WIN32)
        target_link_libraries(jtcli PRIVATE ws2_32)
    endif()
    message(STATUS "jtcli: libssh2 found — real SSH transport enabled.")
else()
    message(STATUS "jtcli: libssh2 NOT found — SshSession will use stub (UI flow testing only).")
endif()
