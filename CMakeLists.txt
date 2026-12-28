cmake_minimum_required(VERSION 3.16)

# ── Header dependency scanning for Makefile generators ─────────────────────
# Do NOT use cl.exe's /showIncludes here. On a non-English Windows the prefix
# is localized, cl emits it as UTF-8 (the project compiles with /utf-8), but
# CMake writes the NMake makefiles in the ANSI code page. The generated
# `cmake_cl_compile_depends --filter-prefix` therefore never matches, every
# .obj.d stays empty, and header edits silently leave stale objects behind
# (a stale HoverMenuBar layout crashed Pecia with 0xC0000005 on 2026-10-24).
#
# CMAKE_DEPENDS_USE_COMPILER=FALSE restores CMake's own include scanner for
# Makefile generators. It is encoding-independent and rebuilds only the TUs
# that actually include a changed header. (Ninja keeps compiler deps.)
if(CMAKE_GENERATOR MATCHES "Makefiles")
    set(CMAKE_DEPENDS_USE_COMPILER FALSE)
endif()

project(Pecia VERSION 1.3.6 LANGUAGES C CXX)

# ── Supported target is strictly Windows x64 (64-bit) only. ────────────────
# The project is deliberately single-platform / single-arch: it uses Windows
# named pipes, Win32 APIs, .rc resources and FLTK's Win32 backend, and 32-bit
# x86 support was retired. Hard-fail the configure if someone tries to target
# anything else so we never silently ship a 32-bit build.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR
        "Pecia supports only Windows x64 (64-bit). "
        "Configure with a 64-bit toolchain (e.g. Generator/Ninja -A x64). "
        "Current pointer size: ${CMAKE_SIZEOF_VOID_P} bytes.")
endif()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Output exe directly to the project root build/ folder (sibling of main/).
# Override both the default Per-Configuration directories so that --config
# Release doesn't create an extra build/Release subfolder.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/../build")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}/../build")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}/../build")

# MSVC: UTF-8 source, strict conformance, preprocessor conformance mode.
# /MD uses the dynamic CRT (matches FLTK build). The matching release CRT
# DLLs are copied next to Pecia below, so the portable package does not
# require a separately installed VC++ Redistributable.
#
# NOTE: /W4 is deliberately NOT global. Every target of ours opts into it
# explicitly (see target_compile_options below). If it were global, the
# third-party targets (pcre2 / litehtml / gumbo) would inherit it and their
# own /W1 down-grade would make cl.exe print one D9025
# ("overriding /W4 with /W1") per file -- ~100 lines of pure noise per build.
if(MSVC)
    add_compile_options(/utf-8 /permissive- /Zc:preprocessor /MD)
endif()

# FLTK is built out-of-tree under ../.thirdparty/fltk-1.4.5/build/.
# Point CMake at its installed FLTKConfig.cmake so find_package(FLTK) works.
list(APPEND CMAKE_PREFIX_PATH
    "${CMAKE_SOURCE_DIR}/../.thirdparty/fltk-1.4.5/build")
find_package(FLTK REQUIRED NO_MODULE)

# ----------------------------------------------------------------------------
# Lua 5.5 (embedded, statically linked)
# ----------------------------------------------------------------------------
# Sources live under ../.thirdparty/lua-5.5.1/src/ as a flat directory.
# We compile the same set of .c files that Lua's Makefile compiles for a
# static library, excluding the standalone interpreter (lua.c) and
# compiler (luac.c), the single-file amalgamation (onelua.c), and the
# debug test hooks (ltests.c, which requires LUA_DEBUG).
set(LUA_DIR "${CMAKE_SOURCE_DIR}/../.thirdparty/lua-5.5.1")
set(LUA_SRC_DIR "${LUA_DIR}/src")

add_library(lua_static STATIC
    "${LUA_SRC_DIR}/lapi.c"
    "${LUA_SRC_DIR}/lauxlib.c"
    "${LUA_SRC_DIR}/lbaselib.c"
    "${LUA_SRC_DIR}/lcode.c"
    "${LUA_SRC_DIR}/lcorolib.c"
    "${LUA_SRC_DIR}/lctype.c"
    "${LUA_SRC_DIR}/ldblib.c"
    "${LUA_SRC_DIR}/ldebug.c"
    "${LUA_SRC_DIR}/ldo.c"
    "${LUA_SRC_DIR}/ldump.c"
    "${LUA_SRC_DIR}/lfunc.c"
    "${LUA_SRC_DIR}/lgc.c"
    "${LUA_SRC_DIR}/linit.c"
    "${LUA_SRC_DIR}/liolib.c"
    "${LUA_SRC_DIR}/llex.c"
    "${LUA_SRC_DIR}/lmathlib.c"
    "${LUA_SRC_DIR}/lmem.c"
    "${LUA_SRC_DIR}/loadlib.c"
    "${LUA_SRC_DIR}/lobject.c"
    "${LUA_SRC_DIR}/lopcodes.c"
    "${LUA_SRC_DIR}/loslib.c"
    "${LUA_SRC_DIR}/lparser.c"
    "${LUA_SRC_DIR}/lstate.c"
    "${LUA_SRC_DIR}/lstring.c"
    "${LUA_SRC_DIR}/lstrlib.c"
    "${LUA_SRC_DIR}/ltable.c"
    "${LUA_SRC_DIR}/ltablib.c"
    "${LUA_SRC_DIR}/ltm.c"
    "${LUA_SRC_DIR}/lundump.c"
    "${LUA_SRC_DIR}/lutf8lib.c"
    "${LUA_SRC_DIR}/lvm.c"
    "${LUA_SRC_DIR}/lzio.c"
)
target_include_directories(lua_static PUBLIC "${LUA_SRC_DIR}")
if(MSVC)
    target_compile_options(lua_static PRIVATE /utf-8 /W1 /MD)
    # luaconf.h relies on classic CRT functions.
    target_compile_definitions(lua_static PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# ----------------------------------------------------------------------------
# PCRE2 (embedded, stripped) - regex engine for Lua rex.* API
# ----------------------------------------------------------------------------
# Sources live under ../.thirdparty/pcre2-10.49/. We build only the 8-bit
# static core: no JIT, no 16/32-bit, no pcre2grep/pcre2test, no tests.
# PCRE2 is linked statically into the main exe and Lua tool exe; the rex.*
# Lua API (registered in LuaEngine.cpp) uses it directly with no DLL.
set(PCRE2_DIR "${CMAKE_SOURCE_DIR}/../.thirdparty/pcre2-10.49")
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2_8 ON CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2_16 OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2_32 OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_PCRE2GREP OFF CACHE BOOL "" FORCE)
set(PCRE2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PCRE2_SHOW_REPORT OFF CACHE BOOL "" FORCE)
set(PCRE2_SUPPORT_JIT OFF CACHE BOOL "" FORCE)
add_subdirectory("${PCRE2_DIR}" "${CMAKE_BINARY_DIR}/pcre2" EXCLUDE_FROM_ALL)
# Third-party sources are not written against our project-wide /W4 (see the
# top-level add_compile_options). Appending a lower level here wins, because
# cl.exe honours the LAST /W option -- same trick as lua_static above.
if(MSVC)
    target_compile_options(pcre2-8-static PRIVATE /W1)
    target_compile_options(pcre2-posix-static PRIVATE /W1)
endif()

# ----------------------------------------------------------------------------
# Markdown preview deps: md4c (CRT /MT forced by its CMake - override to /MD
# to match the project-wide MSVCRT, appending wins with cl.exe) + litehtml.
# ----------------------------------------------------------------------------
set(MD4C_DIR "${CMAKE_SOURCE_DIR}/../.thirdparty/md4c-2026-10-19")
set(BUILD_MD2HTML_EXECUTABLE OFF CACHE BOOL "" FORCE)
add_subdirectory("${MD4C_DIR}" "${CMAKE_BINARY_DIR}/md4c")
# md4c 0.6.0 stores 64-bit offsets into its 32-bit MD_OFFSET (C4244). Upstream
# builds at /W4 there, so silence just that conversion instead of lowering the
# level, which would print D9025 for every file.
if(MSVC)
    target_compile_options(md4c PRIVATE /wd4244)
endif()
# md4c's CMakeLists rewrites the C flags to /MT; append /MD so the LAST
# runtime option wins and the whole project links against the same MSVCRT.
set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} /MDd")
set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} /MD")
set(CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO} /MD")
set(CMAKE_C_FLAGS_MINSIZEREL "${CMAKE_C_FLAGS_MINSIZEREL} /MD")

set(LITEHTML_DIR "${CMAKE_SOURCE_DIR}/../.thirdparty/litehtml-0.10")
set(LITEHTML_BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory("${LITEHTML_DIR}" "${CMAKE_BINARY_DIR}/litehtml")
# Same warning down-grade as pcre2 above (litehtml + its bundled gumbo parser).
if(MSVC)
    # NOTE: do NOT lower litehtml's warning level here. Its own CMakeLists sets
    # /W4, so a /W1 would make cl.exe print D9025 "overriding /W4 with /W1"
    # for each of its ~60 files. Instead silence what it actually emits:
    # /wd4244 - a std::vector<...pixel_t> instantiation inside the MSVC STL
    # headers, which force level 4 internally (_STL_WARNING_LEVEL) and therefore
    # survive any /W setting. Benign int -> pixel_t narrowing in a template.
    target_compile_options(litehtml PRIVATE /wd4244)
    target_compile_options(gumbo PRIVATE /W1)
endif()

# ----------------------------------------------------------------------------
# Windows VERSIONINFO resources (exe 属性 -> 详细信息 显示的版本/产品名)
# ----------------------------------------------------------------------------
# 由 PROJECT_VERSION 生成，作为"单一数据源"的一部分：版本号只在
# project(Pecia VERSION x.y.z ...) 这一行改一次，唯一 exe 的文件属性自动跟随，
# 不会出现第二处手工维护点。ProductName / FileDescription / OriginalFilename
# 用变量区分，共用同一份模板 build/version_info.rc.in。
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/gen")
set(PECIA_VMAJOR "${PROJECT_VERSION_MAJOR}")
set(PECIA_VMINOR "${PROJECT_VERSION_MINOR}")
set(PECIA_VPATCH "${PROJECT_VERSION_PATCH}")
set(PECIA_VERSION "${PROJECT_VERSION}")

set(PECIA_PRODUCT   "Pecia")
set(PECIA_FILEDESC  "Pecia Text Editor")
set(PECIA_INTERNAL  "Pecia")
set(PECIA_ORIGNAME  "Pecia.exe")
configure_file("${CMAKE_SOURCE_DIR}/tools/build/version_info.rc.in"
               "${CMAKE_BINARY_DIR}/gen/version_pecia.rc" @ONLY)

# ----------------------------------------------------------------------------
# Pecia main exe
# ----------------------------------------------------------------------------
add_executable(Pecia WIN32
    main.cpp
    src/core/Config.cpp
    src/core/DraftStore.cpp
    src/core/CrashReport.cpp
    src/core/I18n.cpp
    src/core/Theme.cpp
    src/core/UiBridge.cpp
src/core/SearchCore.cpp
src/core/EncodingCore.cpp
src/core/TextStatistics.cpp
src/core/OpLog.cpp
src/core/ShortcutCore.cpp
    src/editor/Document.cpp
    src/editor/FontUtils.cpp
    src/editor/Editor.cpp
    src/editor/ImageAttach.cpp
    src/script/LuaEngine.cpp
    src/core/HostOps.cpp
    src/script/LuaParamParser.cpp
    src/script/ScriptManager.cpp
    src/ui/MainWindow.cpp
    src/ui/MainWindow_ops.cpp
    src/agent/McpJson.cpp
    src/agent/McpServer.cpp
 src/ui/MainWindow_toolbar.cpp
src/ui/MainWindow_view.cpp
src/ui/MainWindow_lua.cpp
src/ui/MainWindow_lang.cpp
src/ui/MainWindow_tabs.cpp
src/ui/MainWindow_files.cpp
src/ui/MainWindow_frame.cpp
src/ui/MainWindow_settings.cpp
src/ui/MainWindow_callbacks.cpp
    src/ui/MainWindow_timers.cpp
    src/ui/MainWindow_preview.cpp
    src/ui/MainWindow_sidepanel.cpp
    src/ui/SidePanel.cpp
    src/ui/OutlineRows.cpp
    src/ui/MenuTable.cpp
    src/ui/Layout.cpp
    src/ui/FindReplace.cpp
src/ui/MatchHighlight.cpp
    src/ui/GoTo.cpp
    src/ui/SettingsDialog.cpp
    src/ui/SettingsNav.cpp
    src/ui/ShortcutDialog.cpp
    src/ui/InfoWindow.cpp
    src/ui/AboutDialog.cpp
    src/ui/UpdateDialog.cpp
    src/ui/TitleBar.cpp
    src/ui/WindowFrame.cpp
    src/ui/WindowShadow.cpp
    src/ui/ConfirmDialog.cpp
    src/ui/ParamDialog.cpp
    src/ui/FontDialog.cpp
    src/ui/DialogBase.cpp
    src/ui/WidgetRegistry.cpp
    src/ui/ScriptDialogs.cpp
    src/ui/ImeInPlace.cpp
    src/ui/ToolChrome.cpp
    src/ui/UiBridge.cpp
    src/AIChat/AIChatPane.cpp
    src/core/AiApiClient.cpp
    src/core/Updater.cpp
    src/mdview/preprocess.cpp
    src/mdview/image_export.cpp
    src/mdview/block_layout.cpp
    src/mdview/selection.cpp
    src/mdview/container.cpp
    src/mdview/preview_panel.cpp
    tools/build/pecia.rc
    "${CMAKE_BINARY_DIR}/gen/version_pecia.rc"
)

# rc.exe only tells the generator about the .rc itself, so swapping image/pecia.ico
# alone relinks nothing and silently ships the previous icon. Track what the .rc reads.
set_property(SOURCE tools/build/pecia.rc PROPERTY OBJECT_DEPENDS
    ${CMAKE_SOURCE_DIR}/tools/build/pecia.manifest
    ${CMAKE_SOURCE_DIR}/assets/image/pecia.ico
    ${CMAKE_SOURCE_DIR}/assets/image/WeChatPay.svg
    ${CMAKE_SOURCE_DIR}/assets/image/ALiPay.svg)

if(MSVC)
    # Zero-warning policy (2026-10-23): every FIRST-PARTY target（三个 exe + 全部
    # 测试）都带 /W4 /WX —— 警告即构建失败。全量重编 264 个 TU 为 0 警告，所以
    # /WX 不是在掩盖历史欠账，只是不允许新的欠账落地。
    #
    # 第三方目标（lua_static / pcre2-* / litehtml / gumbo）**故意**保留 /W1 或定点
    # /wd：那些警告不是我们该修的，给它们加 /WX 只会让上游头文件一改就断构建。
    target_compile_options(Pecia PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
endif()

target_include_directories(Pecia PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/editor
    ${CMAKE_SOURCE_DIR}/src/script
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/tools/build
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${CMAKE_SOURCE_DIR}/../.thirdparty/litehtml-0.10/include
    # mdview/block_layout.cpp 直接用 gumbo 的源码位置信息切分大文档（切点必须
    # 落在 <body> 顶层元素之间）。litehtml 自带的 gumbo 是内部依赖，这里显式
    # 暴露它的头目录 —— 换 litehtml 版本时要确认这个路径仍然存在。
    ${CMAKE_SOURCE_DIR}/../.thirdparty/litehtml-0.10/src/gumbo/include
    ${CMAKE_SOURCE_DIR}/../.thirdparty/stb-2026-12-11
    ${PCRE2_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)

target_compile_definitions(Pecia PRIVATE UNICODE _UNICODE NOMINMAX)

# Expose the CMake project version to C++ so the updater can compare against it.
target_compile_definitions(Pecia PRIVATE "PECIA_VERSION=\"${PROJECT_VERSION}\"")

# MSVC deprecates standard C functions (getenv, localtime, ...) in favor of
# its own _s variants.  The uses in Pecia are all correctly null-checked
# and single-threaded, so suppress the noise.
if(MSVC)
    target_compile_definitions(Pecia PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# pecia.rc embeds pecia.manifest, so disable the linker's auto-generated
# manifest to avoid a duplicate MANIFEST resource (CVTRES CVT1100).
if(MSVC)
    # /FORCE:MULTIPLE: 两个 Rust staticlib（mermaid_ffi/ratex_ffi）在 LTO 后
    # 各含一份完全相同的 std 运行时符号（同版本，Cargo.lock 锁定），LTO 使
    # COMDAT 去重失效导致 LNK2005。符号内容逐字节相同，忽略第二个定义无害。
    # Keep ASLR (/DYNAMICBASE is the x64 default) and generate a full PDB plus
    # MAP for release-symbol archival. Crash dumps contain the loaded module
    # bases, so fixed image bases are no longer needed for offline resolution.
    # /FORCE:MULTIPLE remains narrowly scoped to this target for the two Rust
    # staticlibs' duplicate std symbols; inspect LNK4006 in every release log.
    set_target_properties(Pecia PROPERTIES LINK_FLAGS
        "/MANIFEST:NO /DEBUG:FULL /FORCE:MULTIPLE")
    target_link_options(Pecia PRIVATE
        "SHELL:/MAP:\"${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Pecia.map\""
        "SHELL:/PDB:\"${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Pecia.pdb\"")
endif()

target_link_libraries(Pecia PRIVATE
    ${FLTK_LIBRARIES}
    lua_static
    pcre2-8-static
    md4c
    md4c-html
    litehtml
    ${CMAKE_SOURCE_DIR}/../.thirdparty/mermaid-rs-renderer-0.3.1/mmdr-ffi/target/release/mermaid_ffi.lib
    ${CMAKE_SOURCE_DIR}/../.thirdparty/RaTeX-0.1.16/ratex-ffi/target/release/ratex_ffi.lib
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    userenv
    ntdll
    bcrypt
    gdiplus
)

# LTO (Link-Time Optimization): 链接期跨文件优化，减小体积（约 1-2MB）
# 并略提运行速度。仅对 Pecia 主目标开启（Lua/AIChat/测试目标保持常规编译，
# 避免链接时间无谓增加）。Rust 侧的 fat LTO 已在两个 FFI crate 的
# Cargo.toml 配置（profile.release.lto = true）。
include(CheckIPOSupported)
check_ipo_supported(RESULT _pecia_ipo_supported)
if(_pecia_ipo_supported)
    set_property(TARGET Pecia PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# ----------------------------------------------------------------------------
# Runtime data deployment
# ----------------------------------------------------------------------------
# ALL entry points / tests read the same lang/ files next to the exe. Rather
# than issuing a per-target POST_BUILD "copy_directory" (which, under Ninja's
# -j parallelism, races on the SAME build/lang destination and intermittently
# fails with "No such file or directory" - see the "copy_directory" concurrent
# write race), the language folder is copied EXACTLY ONCE by a dedicated
# custom target, and every consumer depends on it so ordering is guaranteed.

# Copy runtime data (language files) next to the executable so the
# I18n loader finds them when the app is launched from build/.
add_custom_target(pecia_copy_lang ALL
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}/assets/lang"
        "-DDEST_DIR=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/lang"
        "-DMANIFEST_NAME=.pecia_tracked_files.txt"
        -P "${CMAKE_SOURCE_DIR}/tools/build/copy_tracked_resources.cmake"
    COMMENT "Syncing language files to output directory"
    VERBATIM
)
add_dependencies(Pecia pecia_copy_lang)

# Copy the theme palette files (like lang/ ) so Theme reads them from the
# exe-adjacent theme/ folder at runtime (settings.ini only records theme.name).
add_custom_target(pecia_copy_theme ALL
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}/assets/theme"
        "-DDEST_DIR=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/theme"
        "-DMANIFEST_NAME=.pecia_tracked_files.txt"
        -P "${CMAKE_SOURCE_DIR}/tools/build/copy_tracked_resources.cmake"
    COMMENT "Syncing theme files to output directory"
    VERBATIM
)
add_dependencies(Pecia pecia_copy_theme)

# Copy the default Lua scripts (built-in script/ folder shipped in main/)
# next to the executable. This is an always-run target rather than a Pecia
# POST_BUILD command: editing only a .lua file must refresh the output even
# when Pecia.exe itself does not relink. The helper tracks previously copied
# built-ins in a manifest, so upstream deletions are removed while unrelated
# user files in build/script are preserved.
add_custom_target(pecia_copy_scripts ALL
    COMMAND ${CMAKE_COMMAND}
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}/src/script/scripts"
        "-DDEST_DIR=${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/script"
        -P "${CMAKE_SOURCE_DIR}/tools/build/copy_builtin_scripts.cmake"
    COMMENT "Syncing default Lua scripts"
    VERBATIM
)
add_dependencies(Pecia pecia_copy_scripts)

# ----------------------------------------------------------------------------
# MSVC release runtime: copy the redistributable x64 CRT next to Pecia.
# ----------------------------------------------------------------------------
if(MSVC)
    get_filename_component(_pecia_msvc_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    # <VC>/Tools/MSVC/<version>/bin/Hostx64/x64 -> six levels up to <VC>.
    get_filename_component(_pecia_vc_root "${_pecia_msvc_bin_dir}/../../../../../.." ABSOLUTE)
    file(GLOB _pecia_crt_dirs
        "${_pecia_vc_root}/Redist/MSVC/*/x64/Microsoft.VC${MSVC_TOOLSET_VERSION}.CRT")
    if(_pecia_crt_dirs)
        list(SORT _pecia_crt_dirs)
        list(GET _pecia_crt_dirs -1 _pecia_crt_dir)
        file(GLOB _pecia_crt_dlls "${_pecia_crt_dir}/*.dll")
        add_custom_target(pecia_copy_crt ALL
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_pecia_crt_dlls} "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
            COMMENT "Copying MSVC release CRT DLLs"
            VERBATIM
        )
        add_dependencies(Pecia pecia_copy_crt)
    else()
        message(WARNING "MSVC release CRT directory not found under ${_pecia_vc_root}/Redist/MSVC; "
                        "the release package must document/install the VC++ Redistributable.")
    endif()
endif()

# Copy the license / third-party notices next to the executable so build/ is
# directly distributable (AGENTS.md: build/ must match the release/ package
# contents). THIRD-PARTY-NOTICES.md documents a build/licenses/ folder holding
# the verbatim license text of every directly linked C/C++ library, so those are
# harvested from .thirdparty/ here as well.
#
# Uses a dedicated ALL target rather than a Pecia POST_BUILD command so it runs
# even when nothing else needs relinking, and copy_if_different keeps it
# idempotent. Every copy is guarded: a missing source file only warns, so a
# partially populated .thirdparty/ never breaks the build.
set(PECIA_THIRDPARTY "${CMAKE_SOURCE_DIR}/../.thirdparty")
set(PECIA_LICENSE_DIR "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/licenses")

add_custom_target(pecia_copy_licenses ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PECIA_LICENSE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/LICENSE"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/LICENSE"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/THIRD-PARTY-NOTICES.md"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/THIRD-PARTY-NOTICES.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/assets/licenses/RUST-THIRD-PARTY-NOTICES.txt"
        "${PECIA_LICENSE_DIR}/RUST-THIRD-PARTY-NOTICES.txt"
    # V-46: verbatim SIL OFL-1.1 text, copyright and Reserved Font Names for
    # the KaTeX TTF binaries embedded by ratex-katex-fonts (crate metadata MIT).
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/assets/licenses/KATEX-FONTS-OFL-1.1.txt"
        "${PECIA_LICENSE_DIR}/KATEX-FONTS-OFL-1.1.txt"
    # Verbatim license texts of the directly linked C/C++ libraries.
    # Note the upstream filenames differ per project (FLTK ships COPYING, Lua
    # keeps its MIT text inside doc/readme.html), so each is named explicitly.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/fltk-1.4.5/COPYING"
        "${PECIA_LICENSE_DIR}/FLTK-COPYING.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/litehtml-0.10/LICENSE"
        "${PECIA_LICENSE_DIR}/litehtml-LICENSE.txt"
    # V-47: litehtml bundles gumbo under Apache-2.0 (Copyright 2010 Google Inc.).
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/litehtml-0.10/src/gumbo/LICENSE"
        "${PECIA_LICENSE_DIR}/gumbo-LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/lua-5.5.1/doc/readme.html"
        "${PECIA_LICENSE_DIR}/lua-LICENSE.html"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/md4c-2026-10-19/LICENSE.md"
        "${PECIA_LICENSE_DIR}/md4c-LICENSE.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/pcre2-10.49/LICENCE.md"
        "${PECIA_LICENSE_DIR}/pcre2-LICENCE.md"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/pcre2-10.49/COPYING"
        "${PECIA_LICENSE_DIR}/pcre2-COPYING.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PECIA_THIRDPARTY}/stb-2026-12-11/LICENSE"
        "${PECIA_LICENSE_DIR}/stb-LICENSE.txt"
    COMMENT "Copying LICENSE, THIRD-PARTY-NOTICES.md and licenses/ to output directory"
)
add_dependencies(Pecia pecia_copy_licenses)

# Ship the user/AI-facing docs (help manual + MCP onboarding) next to the
# executable, mirroring the release package layout (build/docs/). The manual
# ships per language (使用说明.zh-CN.html / 使用说明.en.html, r042 item 5):
# the 帮助 > 使用说明 menu picks the edition by UI language and falls back to
# English. A dedicated ALL target, not a Pecia POST_BUILD: it must run even
# when Pecia.exe does not relink. test_docs lints this rule's existence - it
# was once lost in a CMakeLists rebuild and no gate noticed.
set(PECIA_DOCS_DIR "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/docs")
add_custom_target(pecia_copy_docs ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PECIA_DOCS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/docs/使用说明.zh-CN.html"
        "${PECIA_DOCS_DIR}/使用说明.zh-CN.html"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/docs/使用说明.en.html"
        "${PECIA_DOCS_DIR}/使用说明.en.html"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/docs/MCP接入.md"
        "${PECIA_DOCS_DIR}/MCP接入.md"
    COMMENT "Copying docs (help manual zh/en, MCP onboarding) to output directory"
)
add_dependencies(Pecia pecia_copy_docs)

# ----------------------------------------------------------------------------
# Unit tests: pure logic only (no FLTK, no GUI). Each test links just the
# sources it exercises and runs via CTest.
# ----------------------------------------------------------------------------
enable_testing()

# HostOps registry: pure logic (shape validation, perm gate, projection
# order, stats) - no FLTK widgets, no MainWindow (m020 single-source core).
add_executable(test_host_ops
    test/test_host_ops.cpp
    test/test_stubs.cpp
    src/core/HostOps.cpp
    src/core/OpLog.cpp
)
target_include_directories(test_host_ops PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_host_ops PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_host_ops PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_host_ops PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME host_ops COMMAND test_host_ops)

# MCP protocol rounds run INSIDE the shipping exe (被测单元=出货单元):
# mcp_selftest is the windowless scripted handshake; mcp_stdio drives the
# PowerShell gate over the real stdio endpoint (LABEL=gui: needs a window).
add_test(NAME mcp_selftest COMMAND Pecia --mcp-selftest)
add_test(NAME mcp_stdio COMMAND powershell -NoProfile -ExecutionPolicy Bypass
    -File "${CMAKE_SOURCE_DIR}/test/mcp_gate/stdio_handshake.ps1" $<TARGET_FILE:Pecia>)
add_dependencies(Pecia pecia_copy_scripts)
set_tests_properties(mcp_stdio PROPERTIES LABELS "gui")
# A gate that skipped itself must not masquerade as a passing release check.
# 标记必须是专用词：SKIP_REGULAR_EXPRESSION 命中即判 Skipped，连真失败也
# 吞——用泛词 "SKIP" 时任何带该词的失败输出都会被误标为跳过。
set_tests_properties(mcp_stdio PROPERTIES SKIP_REGULAR_EXPRESSION "PECIA-GATE-SKIP")


add_executable(test_search_core
    test/test_search_core.cpp
    src/core/SearchCore.cpp
)
target_include_directories(test_search_core PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(test_search_core PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_search_core PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME search_core COMMAND test_search_core)

add_executable(test_encoding_core
    test/test_encoding_core.cpp
    src/core/EncodingCore.cpp
    src/core/TextStatistics.cpp
)
target_include_directories(test_encoding_core PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(test_encoding_core PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_encoding_core PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME encoding_core COMMAND test_encoding_core)
# Same binary, forced "CP54936 not usable": locks the contract that GB18030
# then vanishes from the save-as list instead of showing an unusable entry.
add_test(NAME encoding_core_no_gb18030 COMMAND test_encoding_core)
set_tests_properties(encoding_core_no_gb18030 PROPERTIES ENVIRONMENT "PECIA_FORCE_NO_GB18030=1")

add_executable(test_document
    test/test_document.cpp
    test/test_stubs.cpp
    src/editor/Document.cpp
    src/core/EncodingCore.cpp
    src/core/UiBridge.cpp
    src/core/I18n.cpp
)
target_include_directories(test_document PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_document PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_document PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_document PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME document COMMAND test_document)

# 预览的"内容变没变"判据 + 旧的 4 MB 静默拦截已移除（2026-10-05，#8）。
# 判据必须是 O(1) 的（文档指针 + Document::contentRev()），不能再存一份
# 全文做逐字节比较 —— 那才是当初对大文档直接跳过预览的真实原因。
add_executable(test_preview_gate
    test/test_preview_gate.cpp
    test/test_stubs.cpp
    src/editor/Document.cpp
    src/core/EncodingCore.cpp
    src/core/UiBridge.cpp
    src/core/I18n.cpp
)
target_include_directories(test_preview_gate PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_preview_gate PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_preview_gate PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_preview_gate PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME preview_gate COMMAND test_preview_gate)

# --- preview chain sanity ---------------------------------------------------
# Kept after #8 removed the 4 MB limit. It runs the real chain
# md_to_html -> createFromString -> render on SMALL generated documents and
# asserts the amplification relationships hold, so a converter regression
# (HTML inflating) or a litehtml upgrade that changes per-node cost shows up
# here instead of in a bug report.
#
# NOTE (2026-10-05): the standalone diagnostic tool md_mem_probe.exe was
# removed on purpose -- large-document preview performance is explicitly out
# of scope, so there is nothing to profile for. See plan_分级.md.
# The gate: runs the real chain on small generated documents and asserts the
# amplification relationships hold. Kept deliberately small (8 KB + 64 KB) so
# it stays a fast gate -- large documents are out of scope entirely.
add_executable(test_preview_mem
    test/test_preview_mem.cpp
    src/mdview/preprocess.cpp
)
target_include_directories(test_preview_mem PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${PECIA_THIRDPARTY}/stb-2026-12-11
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_preview_mem PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_preview_mem PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    set_target_properties(test_preview_mem PROPERTIES LINK_FLAGS "/FORCE:MULTIPLE")
endif()
target_link_libraries(test_preview_mem PRIVATE
    ${FLTK_LIBRARIES}
    lua_static
    pcre2-8-static
    md4c
    md4c-html
    litehtml
    ${CMAKE_SOURCE_DIR}/../.thirdparty/mermaid-rs-renderer-0.3.1/mmdr-ffi/target/release/mermaid_ffi.lib
    ${CMAKE_SOURCE_DIR}/../.thirdparty/RaTeX-0.1.16/ratex-ffi/target/release/ratex_ffi.lib
    comctl32 shell32 user32 imm32 gdi32 kernel32 winspool ole32 oleaut32
    uuid comdlg32 advapi32 winhttp
    ws2_32 userenv ntdll bcrypt gdiplus psapi
)
# TIMEOUT is load-bearing, not decoration. The first version of this gate
# checked its memory budget only AFTER building the DOM; since DOM build time is
# super-linear, an injected regression hung the test for 20+ minutes instead of
# failing. The gate now predicts the cost and bails before the work, but the
# timeout stays so that any future runaway fails the suite in 60 s rather than
# stalling the whole build.
add_test(NAME preview_mem COMMAND test_preview_mem)
set_tests_properties(preview_mem PROPERTIES TIMEOUT 60)

# --- block layout / virtualization (P3 of 预览内存优化方案) -------------------
# Splitting one document into viewport-sized blocks is what makes preview memory
# independent of document length. Every way it can go wrong is silent: a cut
# through a <pre>, a void element losing its offset, a window that never
# releases, or a measured height reused at a different width. None of those
# crash -- the page just quietly renders less than it should. Asserted here on
# the chain's contract (element coverage, bounded live set, advancing geometry),
# not on the byte budget or px-per-KB constants, which are tuning knobs.
add_executable(test_block_layout
    test/test_block_layout.cpp
    src/mdview/block_layout.cpp
)
target_include_directories(test_block_layout PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${PECIA_THIRDPARTY}/litehtml-0.10/include
    ${PECIA_THIRDPARTY}/litehtml-0.10/src/gumbo/include
)
if(MSVC)
    target_compile_options(test_block_layout PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_block_layout PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_block_layout PRIVATE
    litehtml
    user32 gdi32
)
add_test(NAME block_layout COMMAND test_block_layout)
set_tests_properties(block_layout PROPERTIES TIMEOUT 60)

# --- preview text selection (P2) ---------------------------------------------
# 选区不会崩，出错只会"看起来还行"：高亮和字形错位、复制出来的文字少一个词
# 或多一个空格、两行被粘在一起。这些都属于用户在复制之后才发现的问题，
# 所以按索引契约断言：文档序 run、按字符计的命中偏移、严格/宽松两级命中、
# 矩形几何与复制文本。桩容器按 8px/字节量宽，期望的几何是精确值而非近似。
add_executable(test_preview_selection
    test/test_preview_selection.cpp
    src/mdview/selection.cpp
    src/core/SearchCore.cpp # 预览内查找复用编辑区的搜索语义（rawSearchForward 等）
)
target_include_directories(test_preview_selection PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${PECIA_THIRDPARTY}/litehtml-0.10/include
)
if(MSVC)
    target_compile_options(test_preview_selection PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_preview_selection PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_preview_selection PRIVATE
    litehtml
    user32 gdi32
)
add_test(NAME preview_selection COMMAND test_preview_selection)
set_tests_properties(preview_selection PROPERTIES TIMEOUT 60)


# --- css_properties sharing pool (P0 of 预览内存优化方案) --------------------
# Sharing computed styles cuts ~37 MB off a mid-size document, but it can fail
# silently in two ways: operator== missing a field merges DIFFERENT styles, and
# ignoring the parent lets inherited properties merge across differently styled
# parents. Neither crashes - text simply renders in the wrong style - so both
# are asserted here rather than left to eyeballing screenshots. See the header
# comment of the test itself for the reasoning.
add_executable(test_litehtml_css_pool
    test/test_litehtml_css_pool.cpp
)
target_include_directories(test_litehtml_css_pool PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${PECIA_THIRDPARTY}/litehtml-0.10/include
)
if(MSVC)
    target_compile_options(test_litehtml_css_pool PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_litehtml_css_pool PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_litehtml_css_pool PRIVATE
    litehtml
    user32 gdi32
)
add_test(NAME litehtml_css_pool COMMAND test_litehtml_css_pool)
set_tests_properties(litehtml_css_pool PROPERTIES TIMEOUT 60)

# --- text width cache (P2 of 预览内存优化方案) --------------------------------
# 这个缓存出错的唯一表现是「排版宽度错了」——不崩溃、不报警，只是文字按
# 错误的宽度折行。最容易漏的是键少一维：只按文本做键，换字号后整篇仍按旧
# 字号折行。测试逐个维度破坏相等。纯标准库，不链 FLTK/litehtml。
add_executable(test_text_width_cache
    test/test_text_width_cache.cpp
)
target_include_directories(test_text_width_cache PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_text_width_cache PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_text_width_cache PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME text_width_cache COMMAND test_text_width_cache)
set_tests_properties(text_width_cache PROPERTIES TIMEOUT 30)

# --- space-symbol layout (visible display rows only) -------------------------
# 旧实现每个可见空格调一次 position_to_xy()，未折行的超长物理行上每次都
# 从行首重测前缀，一行 S 个空格、长度 L 即 O(S*L)。这里用纯标准库假测量
# 钉住「只测可见字节、右移视口至多对数级测量」并覆盖样式/制表符/UTF-8。
add_executable(test_space_symbol_layout
    test/test_space_symbol_layout.cpp
)
target_include_directories(test_space_symbol_layout PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_space_symbol_layout PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_space_symbol_layout PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME space_symbol_layout COMMAND test_space_symbol_layout)
set_tests_properties(space_symbol_layout PROPERTIES TIMEOUT 30)

# --- FLTK scroll hot-path caches (Pecia P0/P1/P3, 2026-12-20) ---------------
# Headless white-box test against patched FLTK: row-width cache and
# invalidation, ASCII monospace fast path, wrap line-count caching, and
# differential checks for the physical/display-row sparse indexes across edits.
# It is not a GUI smoke test and does not exercise the product window startup.
add_executable(test_fltk_scroll_cache
    test/test_fltk_scroll_cache.cpp
    test/test_stubs.cpp
)
target_include_directories(test_fltk_scroll_cache PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_fltk_scroll_cache PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_fltk_scroll_cache PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_fltk_scroll_cache PRIVATE
    ${FLTK_LIBRARIES}
    comctl32 shell32 user32 imm32 gdi32 kernel32 winspool ole32 oleaut32 uuid comdlg32 advapi32 ws2_32 gdiplus
)
add_test(NAME fltk_scroll_cache COMMAND test_fltk_scroll_cache)
set_tests_properties(fltk_scroll_cache PROPERTIES TIMEOUT 30)

# --- preview scrollbar geometry (64-bit, no int32 overflow on huge docs) -----
# 自绘滚动条 draw()/命中/拖动三处共用 mdview/scroll_geom.h。6.29 MB 文档总高
# 可达 414 万像素，修复前 m_scroll_y*(vis-thumb) 超 INT_MAX 回绕：滑块消失、
# 拖动方向翻转。纯标准库，不链 FLTK/litehtml。
add_executable(test_scroll_geom
    test/test_scroll_geom.cpp
)
target_include_directories(test_scroll_geom PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_scroll_geom PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_scroll_geom PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME scroll_geom COMMAND test_scroll_geom)
set_tests_properties(scroll_geom PROPERTIES TIMEOUT 30)

# --- deep-nesting stack safety ----------------------------------------------
# litehtml recurses per nesting level with no bound (css_parser's
# consume_function<->consume_component_value, and document::create_node for the
# DOM). Past roughly 2000 nested <div>s the MSVC stack overflows and the
# process dies with 0xC00000FD - uncatchable, so the editor takes the user's
# unsaved work with it. The bound lives in litehtml; this test is the proof
# that it holds. See the header comment of the test for the full reasoning.
add_executable(test_nest_depth
    test/test_nest_depth.cpp
)
target_include_directories(test_nest_depth PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${PECIA_THIRDPARTY}/litehtml-0.10/include
    # gumbo.h, for the diagnostic that parses without building a litehtml tree
    ${PECIA_THIRDPARTY}/litehtml-0.10/src/gumbo/include
)
if(MSVC)
    target_compile_options(test_nest_depth PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_nest_depth PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_nest_depth PRIVATE
    litehtml
    user32 gdi32
)
add_test(NAME nest_depth COMMAND test_nest_depth)
set_tests_properties(nest_depth PROPERTIES TIMEOUT 120)

# 图片导出（远程图片落盘/命名）单测。只链 image_export.cpp，不碰
# md4c/litehtml/两个 Rust FFI，链接面最小。
add_executable(test_md_export
    test/test_md_export.cpp
    src/mdview/image_export.cpp
)
target_include_directories(test_md_export PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_md_export PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_md_export PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

# winhttp: image_export.cpp 的缺省取图实现（default_remote_fetch）用它做
# 带重试的同步 GET；单测注入假 fetch，但符号仍需链接得上。
target_link_libraries(test_md_export PRIVATE kernel32 winhttp)
add_test(NAME md_export COMMAND test_md_export)
set_tests_properties(md_export PROPERTIES TIMEOUT 30)

# 滚动条滑块几何门禁：绘制的滑块矩形必须与 FLTK 命中矩形重合。
# 两者一旦错开，Fl_Slider::handle() 会把 offcenter 钳到 S，拖到轨道底时
# 取到的 v < maximum —— 即"垂直滑块滑不到底，总是有一点小间隙"。
# 只测 ui/ThemeWidgets.h 里的 scrollbarThumbGeometry()（inline，无 .cpp），
# 因此链接面最小：仅需 FLTK + 主题头（Theme.h 是纯头）。
add_executable(test_vscroll_geom
    test/test_vscroll_geom.cpp
)
target_include_directories(test_vscroll_geom PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/test
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_vscroll_geom PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_vscroll_geom PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_vscroll_geom PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
    dwmapi
    dbghelp
)
add_test(NAME vscroll_geom COMMAND test_vscroll_geom)

# 门禁：拖到最底时滑块必须真的到底 + 末行之后留空白。
# 与 vscroll_geom 互补 —— 后者守"绘制==命中"，本条守"到底==到底"
# （FLTK 的 scroll_ 上限与 scrollvalue 的bounds 上限差 1 行那类缺陷）。
add_executable(test_vscroll_reach
    test/test_vscroll_reach.cpp
)
target_include_directories(test_vscroll_reach PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/test
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_vscroll_reach PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_vscroll_reach PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_vscroll_reach PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    gdi32
    ole32
    oleaut32
    uuid
    advapi32
    comdlg32
    winmm
    gdiplus
    dwmapi
    dbghelp
)
add_test(NAME vscroll_reach COMMAND test_vscroll_reach)
set_tests_properties(vscroll_reach PROPERTIES LABELS "gui")

# 端到端："Markdown > 导出 HTML"整条链路的产物质量。
# test_md_export 只单测 image_export.cpp（不碰 md4c/litehtml/FFI，链接面最小），
# 因此"md_to_html() 擅自本地化远程图片"这个回归当时无人拦截——而它一发作就让
# 预览里所有在线图片断链。这里直接跑 md_to_html() 做端到端校验，把它钉死。
# 需要链 preprocess.cpp，故要带上 md4c/litehtml/两个 Rust FFI；用 /FORCE:MULTIPLE
# 忽略两个 staticlib 在 LTO 后的重复 std 符号（理由同 Pecia 目标）。
add_executable(test_export_e2e
    test/test_export_e2e.cpp
    src/mdview/preprocess.cpp
    src/mdview/image_export.cpp
)
target_include_directories(test_export_e2e PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/mdview
    # preprocess.cpp 要 stb_image_write.h（公式/图表落盘），路径复用主目标的
    # 变量，不写死版本化目录名。
    ${PECIA_THIRDPARTY}/stb-2026-12-11
)
if(MSVC)
    target_compile_options(test_export_e2e PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_export_e2e PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
    set_target_properties(test_export_e2e PROPERTIES LINK_FLAGS "/FORCE:MULTIPLE")
endif()
target_link_libraries(test_export_e2e PRIVATE
    ${FLTK_LIBRARIES}
    lua_static
    pcre2-8-static
    md4c
    md4c-html
    litehtml
    ${CMAKE_SOURCE_DIR}/../.thirdparty/mermaid-rs-renderer-0.3.1/mmdr-ffi/target/release/mermaid_ffi.lib
    ${CMAKE_SOURCE_DIR}/../.thirdparty/RaTeX-0.1.16/ratex-ffi/target/release/ratex_ffi.lib
    comctl32 shell32 user32 imm32 gdi32 kernel32 winspool ole32 oleaut32
    uuid comdlg32 advapi32 winhttp
    # Rust FFI（mermaid/ratex 的 std）在 Windows 上要 ntdll 的 NtReadFile /
    # NtWriteFile，要 ws2_32/userenv/bcrypt/gdiplus；缺任何一个都会 LNK2019。
    # 这里与 Pecia 目标保持同一组，别只补报错的那一个。
    ws2_32 userenv ntdll bcrypt gdiplus
)
# 它要读 example/ex1.markdown/ex1.md 并往 temp/exp_out 落产物，属于会写盘的
# 集成测试：串在 md_export 之后跑，避免与其它用例争 temp/。
add_test(NAME export_e2e COMMAND test_export_e2e)
set_tests_properties(export_e2e PROPERTIES
    SKIP_RETURN_CODE 77
    SKIP_REGULAR_EXPRESSION "PECIA-(EXPORT|GATE)-SKIP")
# 该用例在 localize_remote_images() 里走真实网络下载（默认 WinHTTP GET，
# 内置 3 次重试），离线/弱网下可能长时间挂起。ctest 超时是兜底：到点直接
# 杀进程判失败，而不是让整轮测试卡死。
set_tests_properties(export_e2e PROPERTIES RUN_SERIAL TRUE TIMEOUT 120)

add_executable(test_match_highlight
    test/test_match_highlight.cpp
    test/test_stubs.cpp
    test/test_mainwindow_stubs.cpp
    src/ui/MatchHighlight.cpp
    src/editor/FontUtils.cpp
    src/editor/Editor.cpp
    src/editor/ImageAttach.cpp
    src/ui/ImeInPlace.cpp
    src/core/Config.cpp
    src/core/UiBridge.cpp
    src/core/OpLog.cpp
    src/core/I18n.cpp
)
target_include_directories(test_match_highlight PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_match_highlight PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_match_highlight PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_match_highlight PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME match_highlight COMMAND test_match_highlight)

# Paste-media end-to-end over the REAL clipboard (r042e): file/bitmap land a
# copy + link, text is handed back to normal paste, and unsaved/read-only
# documents report their skip reason through Editor::setPasteNotice. Same TU
# set as test_match_highlight plus Document (the feature walks the doc path).
add_executable(test_paste_media
    test/test_paste_media.cpp
    test/test_stubs.cpp
    test/test_mainwindow_stubs.cpp
    src/ui/MatchHighlight.cpp
    src/editor/FontUtils.cpp
    src/editor/Editor.cpp
    src/editor/ImageAttach.cpp
    src/editor/Document.cpp
    src/ui/ImeInPlace.cpp
    src/core/Config.cpp
    src/core/EncodingCore.cpp
    src/core/UiBridge.cpp
    src/core/OpLog.cpp
    src/core/I18n.cpp
)
target_include_directories(test_paste_media PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_paste_media PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_paste_media PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_paste_media PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME paste_media COMMAND test_paste_media)
# Real-clipboard test: opt-in via PECIA_PASTE_MEDIA_GATE=1, returns 77 when
# disabled so CTest reports Skipped (never a false Passed). See V-52.
set_tests_properties(paste_media PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_config
    test/test_config.cpp
    test/test_stubs.cpp
    src/core/Config.cpp
    src/core/OpLog.cpp
)
target_include_directories(test_config PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_config PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_config PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_config PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
    dbghelp
)
add_test(NAME config COMMAND test_config)

add_executable(test_i18n
    test/test_i18n.cpp
    test/test_stubs.cpp
    src/core/I18n.cpp
)
target_include_directories(test_i18n PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src ${FLTK_INCLUDE_DIRS})
if(MSVC)
    target_compile_options(test_i18n PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_i18n PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
target_link_libraries(test_i18n PRIVATE ${FLTK_LIBRARIES} shell32 user32 gdi32 advapi32)
add_test(NAME i18n COMMAND test_i18n)
add_dependencies(test_i18n pecia_copy_lang)

add_executable(test_ai_api_client
    test/test_ai_api_client.cpp
    src/core/AiApiClient.cpp
)
target_include_directories(test_ai_api_client PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(test_ai_api_client PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_ai_api_client PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_ai_api_client PRIVATE winhttp ws2_32)
add_test(NAME ai_api_client COMMAND test_ai_api_client)

add_executable(test_update_url test/test_update_url.cpp)
target_include_directories(test_update_url PRIVATE ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(test_update_url PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_update_url PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME update_url COMMAND test_update_url)

# Update-page changelog now uses the full md4c -> litehtml chain (same as the
# editor preview). The former Markdown-subset renderer and its test were
# removed 2026-12-15; a backup lives in ../temp/removed_dead_modules/.

add_executable(test_draft_store
    test/test_draft_store.cpp
    src/core/DraftStore.cpp
    src/core/EncodingCore.cpp
)
target_include_directories(test_draft_store PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_draft_store PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_draft_store PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_draft_store PRIVATE kernel32)
add_test(NAME draft_store COMMAND test_draft_store)

add_executable(test_param_parser
    test/test_param_parser.cpp
    src/script/LuaParamParser.cpp
)
target_include_directories(test_param_parser PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_param_parser PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_param_parser PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME param_parser COMMAND test_param_parser)

add_executable(test_docs
    test/test_docs.cpp
)
target_include_directories(test_docs PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_docs PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_docs PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME docs COMMAND test_docs)

add_executable(test_lua_engine
test/test_lua_engine.cpp
test/test_stubs.cpp
src/script/LuaEngine.cpp
src/core/HostOps.cpp
src/core/OpLog.cpp
src/core/UiBridge.cpp
src/core/I18n.cpp
)
target_include_directories(test_lua_engine PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${LUA_DIR}
    ${PCRE2_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_lua_engine PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_lua_engine PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_lua_engine PRIVATE
    lua_static
    pcre2-8-static
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME lua_engine COMMAND test_lua_engine)
add_dependencies(test_lua_engine pecia_copy_scripts)

add_executable(test_undo_guard
    test/test_undo_guard.cpp
    test/test_stubs.cpp
    src/core/OpLog.cpp
)
target_include_directories(test_undo_guard PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_undo_guard PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_undo_guard PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_undo_guard PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
)
add_test(NAME undo_guard COMMAND test_undo_guard)
set_tests_properties(undo_guard PROPERTIES TIMEOUT 30)

add_executable(test_script_manager
    test/test_script_manager.cpp
    test/test_stubs.cpp
    src/script/ScriptManager.cpp
    src/core/I18n.cpp
)
target_include_directories(test_script_manager PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_script_manager PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_script_manager PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_script_manager PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    winhttp
    gdiplus
)
add_test(NAME script_manager COMMAND test_script_manager)

# The script-manager test loads the real lang file for the i18n display-
# name checks, so it needs the same lang/ copy next to its binary. It
# depends on the shared pecia_copy_lang target (which copies lang/ exactly
# once) instead of issuing its own concurrent POST_BUILD copy - that races
# on the same build/lang destination and intermittently fails the build.
add_dependencies(test_script_manager pecia_copy_lang)

# ---------------------------------------------------------------------------
# Built-in script gate - parses every shipped Lua script with the real
# Lua 5.5.1 parser and checks the pairing scripts' output.
#
# Why: script/scripts/ (92 files) had NO coverage at all. The engine
# (test_lua_engine) and the folder scanner (test_script_manager) were
# both tested, but the script FILES were never parsed - so a syntax
# error shipped silently (02.Pair/02_doublequote.lua was broken from
# 1.0.0 and only surfaced when a user clicked that menu entry).
#
# It reads the SOURCE tree (main/script/scripts), not the build copy,
# because the source tree is what gets shipped.
# ---------------------------------------------------------------------------
add_executable(test_builtin_scripts
    test/test_builtin_scripts.cpp
)
target_include_directories(test_builtin_scripts PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${LUA_DIR}
)
if(MSVC)
    target_compile_options(test_builtin_scripts PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_builtin_scripts PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_builtin_scripts PRIVATE
    lua_static
)
add_test(NAME builtin_scripts COMMAND test_builtin_scripts)

# ---------------------------------------------------------------------------
# UI smoke test - constructs/opens every dialog via its real code path (with
# a smoke-mode flag that skips the blocking modal loop) so "open a window and
# it crashes" regressions (e.g. the ShortcutDialog child(0) crash, ParamDialog
# close-button overflow) fail the build instead of only crashing in QA.
# ---------------------------------------------------------------------------
add_executable(test_ui_smoke
    test/test_ui_smoke.cpp
    src/ui/SettingsDialog.cpp
    src/ui/SettingsNav.cpp
    src/ui/AboutDialog.cpp
    src/ui/ConfirmDialog.cpp
    src/ui/ParamDialog.cpp
    src/ui/FontDialog.cpp
    src/editor/FontUtils.cpp
    src/ui/ShortcutDialog.cpp
    src/ui/InfoWindow.cpp
    src/ui/DialogBase.cpp
    src/ui/WidgetRegistry.cpp
    src/ui/ScriptDialogs.cpp
    src/ui/ImeInPlace.cpp
    src/ui/TitleBar.cpp
    src/ui/WindowFrame.cpp
    src/ui/WindowShadow.cpp
    src/ui/ToolChrome.cpp
    src/ui/Layout.cpp
    src/core/Config.cpp
    src/core/Theme.cpp
    src/core/I18n.cpp
    src/core/OpLog.cpp
    src/core/ShortcutCore.cpp
    src/script/LuaParamParser.cpp
)
target_include_directories(test_ui_smoke PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/tools/build
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_ui_smoke PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_ui_smoke PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
target_link_libraries(test_ui_smoke PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
    dwmapi
    dbghelp
)
add_test(NAME ui_smoke COMMAND test_ui_smoke)
set_tests_properties(ui_smoke PROPERTIES LABELS "gui")
set_tests_properties(ui_smoke PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# Rounded-corner state machine - the "started maximized -> restore stays
# square" regression (fixed 2026-10-31). The old code stored the EFFECTIVE
# state in the window property, so maximizing overwrote the user preference
# and every later refresh re-applied "square". Only the pure rule and the
# property encoding are testable headlessly; the maximized sequence itself
# stays on manual verification.
add_executable(test_rounded_corners
    test/test_rounded_corners.cpp
    test/test_stubs.cpp
    src/ui/WindowFrame.cpp
)
target_include_directories(test_rounded_corners PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/ui
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_rounded_corners PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_rounded_corners PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
target_link_libraries(test_rounded_corners PRIVATE
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    gdiplus
    dwmapi
)
add_test(NAME rounded_corners COMMAND test_rounded_corners)
set_tests_properties(rounded_corners PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# 大纲折叠的可见行计算 - "折一处全折光"回归（2026-10-31 用户实测）。
# 折叠 key 只取祖先链（不含自身标题文本）时，同一父节点下的兄弟标题 key
# 全部相同，折叠任一兄弟都会连带折掉整层。ui/OutlineRows.cpp 是纯函数，
# 因此这里不需要窗口、FLTK 运行时或 I18n。
add_executable(test_outline_collapse
    test/test_outline_collapse.cpp
    src/ui/OutlineRows.cpp
)
target_include_directories(test_outline_collapse PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/ui
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_outline_collapse PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_outline_collapse PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
add_test(NAME outline_collapse COMMAND test_outline_collapse)
set_tests_properties(outline_collapse PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# "空文档"判据 - 空文档不允许进入"仅预览"回归（2026-10-31 用户报的产品问题：
# 仅预览中新建文件 → 编辑区隐藏、预览空白，用户以为窗口卡死）。
# ui/PreviewMode.h 是纯头文件，不建窗口、不链接 FLTK。
# ---------------------------------------------------------------------------
add_executable(test_preview_mode
    test/test_preview_mode.cpp
)
target_include_directories(test_preview_mode PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_preview_mode PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_preview_mode PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
add_test(NAME preview_mode COMMAND test_preview_mode)
set_tests_properties(preview_mode PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# AI 对话历史落盘格式 - serialize/parse 往返契约（AIChat/AiChatLog.h，纯头文件）。
# 历史文件（ai_chat.txt）坏一块不能毁掉整份：容错解析写成契约。
# ---------------------------------------------------------------------------
add_executable(test_ai_chat_log
    test/test_ai_chat_log.cpp
)
target_include_directories(test_ai_chat_log PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_ai_chat_log PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_ai_chat_log PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
add_test(NAME ai_chat_log COMMAND test_ai_chat_log)
set_tests_properties(ai_chat_log PROPERTIES TIMEOUT 60)

# Cross-process stress of the AI chat log lock/claim primitives. Single-process
# unit tests cannot exercise LockFileEx/RequestClaim contention, so this exe
# spawns several copies of itself against one shared log (see the .cpp). Kept
# small (4 rounds x 6 procs x 120 turns) so it stays a few seconds in CI.
add_executable(test_ai_log_concurrency
    test/test_ai_log_concurrency.cpp
)
target_include_directories(test_ai_log_concurrency PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_ai_log_concurrency PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_ai_log_concurrency PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
target_link_libraries(test_ai_log_concurrency PRIVATE shell32)
add_test(NAME ai_log_concurrency COMMAND test_ai_log_concurrency)
set_tests_properties(ai_log_concurrency PROPERTIES TIMEOUT 60)

# ---------------------------------------------------------------------------
# 粘贴图片/文件 → 素材落盘 + Markdown 链接（editor/ImageAttach.h）。
# 守的是纯逻辑：目录名消毒（空格/括号会截断 Markdown 链接）、默认目录名跟
# 文档名、DIB→BGRA（翻转 / 24bpp 行对齐 / alpha 全 0 陷阱）、链接形态。
# 剪贴板读写依赖真实系统状态，不在门禁内。
# ---------------------------------------------------------------------------
add_executable(test_image_attach
    test/test_image_attach.cpp
    src/editor/ImageAttach.cpp
)
target_include_directories(test_image_attach PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)
if(MSVC)
    target_compile_options(test_image_attach PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_image_attach PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
add_test(NAME image_attach COMMAND test_image_attach)
set_tests_properties(image_attach PROPERTIES TIMEOUT 60)

# The smoke test needs lang/ + the resource header next to its binary.
add_dependencies(test_ui_smoke pecia_copy_lang)
add_dependencies(test_ui_smoke pecia_copy_theme)

# ---------------------------------------------------------------------------
# Tool-window smoke test - constructs the AI chat tool window through its
# real code path. (The Lua console tool window was removed in m037.) Same
# idea as test_ui_smoke but for the tool window (skips its detached threads /
# blocking modal loops via ui::g_smokeMode).
# ---------------------------------------------------------------------------
add_executable(test_ui_tool_smoke
    test/test_ui_tool_smoke.cpp
    src/AIChat/AIChatPane.cpp
    src/core/HostOps.cpp
    src/core/AiApiClient.cpp
    src/core/OpLog.cpp
    src/core/CrashReport.cpp
    src/core/Config.cpp
    src/core/Theme.cpp
    src/core/I18n.cpp
    src/core/ShortcutCore.cpp
    src/core/UiBridge.cpp
    src/script/LuaEngine.cpp
    src/script/LuaParamParser.cpp
    src/ui/ParamDialog.cpp
    src/ui/InfoWindow.cpp
    src/ui/DialogBase.cpp
    src/ui/WidgetRegistry.cpp
    src/ui/ScriptDialogs.cpp
    src/ui/ImeInPlace.cpp
    src/ui/TitleBar.cpp
    src/ui/WindowFrame.cpp
    src/ui/WindowShadow.cpp
    src/ui/ToolChrome.cpp
    src/ui/Layout.cpp
)
target_include_directories(test_ui_tool_smoke PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/AIChat
    ${CMAKE_SOURCE_DIR}/src/script
    ${CMAKE_SOURCE_DIR}/tools/build
    ${LUA_DIR}
    ${PCRE2_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_ui_tool_smoke PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_ui_tool_smoke PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()
target_link_libraries(test_ui_tool_smoke PRIVATE
    lua_static
    pcre2-8-static
    ${FLTK_LIBRARIES}
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    winhttp
    gdiplus
    dwmapi
)
add_test(NAME ui_tool_smoke COMMAND test_ui_tool_smoke)
set_tests_properties(ui_tool_smoke PROPERTIES TIMEOUT 60)
add_dependencies(test_ui_tool_smoke pecia_copy_lang)
add_dependencies(test_ui_tool_smoke pecia_copy_theme)

# ---------------------------------------------------------------------------
# Main-window assembly smoke test.
#
# Links the product UI source set (minus main.cpp / the .rc files and the
# src/agent/Mcp*.cpp protocol files), so the window it builds is the product
# window: custom frame + native subclass chain + shadow + title bar + menu
# table + tab bar + side panel + preview pane + status bar. Before this target
# existed, all eleven ui/MainWindow_*.cpp, ui/MenuTable.cpp and
# ui/SidePanel.cpp were compiled by no test at all (see 开发指南 十节 §7).
#
# Deliberately NOT an *_stubs.cpp job: needing stubs would mean the layering is
# wrong. If this fails to link, fix the dependency direction, do not stub.
# ---------------------------------------------------------------------------
add_executable(test_mainwindow_smoke
    test/test_mainwindow_smoke.cpp
    src/ui/MainWindow.cpp
    src/AIChat/AIChatPane.cpp
    src/core/Config.cpp
    src/core/CrashReport.cpp
    src/core/DraftStore.cpp
    src/core/I18n.cpp
    src/core/Theme.cpp
    src/core/UiBridge.cpp
    src/core/SearchCore.cpp
    src/core/EncodingCore.cpp
    src/core/TextStatistics.cpp
    src/core/OpLog.cpp
    src/core/ShortcutCore.cpp
    src/core/AiApiClient.cpp
    src/core/Updater.cpp
    src/core/HostOps.cpp
    src/editor/Document.cpp
    src/editor/FontUtils.cpp
    src/editor/Editor.cpp
    src/editor/ImageAttach.cpp
    src/script/LuaEngine.cpp
    src/script/LuaParamParser.cpp
    src/script/ScriptManager.cpp
    src/ui/MainWindow_ops.cpp
    src/ui/MainWindow_toolbar.cpp
    src/ui/MainWindow_view.cpp
    src/ui/MainWindow_lua.cpp
    src/ui/MainWindow_lang.cpp
    src/ui/MainWindow_tabs.cpp
    src/ui/MainWindow_files.cpp
    src/ui/MainWindow_frame.cpp
    src/ui/MainWindow_settings.cpp
    src/ui/MainWindow_callbacks.cpp
    src/ui/MainWindow_timers.cpp
    src/ui/MainWindow_preview.cpp
    src/ui/MainWindow_sidepanel.cpp
    src/ui/SidePanel.cpp
    src/ui/OutlineRows.cpp
    src/ui/MenuTable.cpp
    src/ui/Layout.cpp
    src/ui/FindReplace.cpp
    src/ui/MatchHighlight.cpp
    src/ui/GoTo.cpp
    src/ui/SettingsDialog.cpp
    src/ui/SettingsNav.cpp
    src/ui/ShortcutDialog.cpp
    src/ui/InfoWindow.cpp
    src/ui/AboutDialog.cpp
    src/ui/UpdateDialog.cpp
    src/ui/TitleBar.cpp
    src/ui/WindowFrame.cpp
    src/ui/WindowShadow.cpp
    src/ui/ConfirmDialog.cpp
    src/ui/ParamDialog.cpp
    src/ui/FontDialog.cpp
    src/ui/DialogBase.cpp
    src/ui/WidgetRegistry.cpp
    src/ui/ScriptDialogs.cpp
    src/ui/ImeInPlace.cpp
    src/ui/ToolChrome.cpp
    src/ui/UiBridge.cpp
    src/mdview/preprocess.cpp
    src/mdview/image_export.cpp
    src/mdview/block_layout.cpp
    src/mdview/selection.cpp
    src/mdview/container.cpp
    src/mdview/preview_panel.cpp
)
target_include_directories(test_mainwindow_smoke PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/core
    ${CMAKE_SOURCE_DIR}/src/editor
    ${CMAKE_SOURCE_DIR}/src/script
    ${CMAKE_SOURCE_DIR}/src/ui
    ${CMAKE_SOURCE_DIR}/tools/build
    ${CMAKE_SOURCE_DIR}/src/mdview
    ${CMAKE_SOURCE_DIR}/../.thirdparty/litehtml-0.10/include
    ${CMAKE_SOURCE_DIR}/../.thirdparty/litehtml-0.10/src/gumbo/include
    ${CMAKE_SOURCE_DIR}/../.thirdparty/stb-2026-12-11
    ${PCRE2_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_mainwindow_smoke PRIVATE /utf-8 /permissive- /Zc:preprocessor /W4 /WX /MD)
    target_compile_definitions(test_mainwindow_smoke PRIVATE
        UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS
        "PECIA_VERSION=\"${PROJECT_VERSION}\"")
endif()
target_link_libraries(test_mainwindow_smoke PRIVATE
    ${FLTK_LIBRARIES}
    lua_static
    pcre2-8-static
    md4c
    md4c-html
    litehtml
    ${CMAKE_SOURCE_DIR}/../.thirdparty/mermaid-rs-renderer-0.3.1/mmdr-ffi/target/release/mermaid_ffi.lib
    ${CMAKE_SOURCE_DIR}/../.thirdparty/RaTeX-0.1.16/ratex-ffi/target/release/ratex_ffi.lib
    comctl32
    shell32
    user32
    imm32
    gdi32
    kernel32
    winspool
    ole32
    oleaut32
    uuid
    comdlg32
    advapi32
    ws2_32
    userenv
    ntdll
    bcrypt
    gdiplus
    dwmapi
)
# Same two Rust staticlibs as the product: LTO leaves duplicate std runtime
# symbols in each, and their contents are byte-identical (see the Pecia target).
if(MSVC)
    set_target_properties(test_mainwindow_smoke PROPERTIES
        LINK_FLAGS "/FORCE:MULTIPLE")
endif()
add_test(NAME mainwindow_smoke COMMAND test_mainwindow_smoke)
set_tests_properties(mainwindow_smoke PROPERTIES LABELS "gui")
# 2026-12-01 实测完整链路约 76-82 秒；150 秒给慢盘/杀软留余量，
# 同时仍能挡住挂死（旧 90 秒只剩约 8 秒缓冲，会形成偶发假红）。
set_tests_properties(mainwindow_smoke PROPERTIES TIMEOUT 150)
add_dependencies(test_mainwindow_smoke pecia_copy_lang)
add_dependencies(test_mainwindow_smoke pecia_copy_theme)
add_dependencies(test_mainwindow_smoke pecia_copy_scripts)

# Shortcut core: locks the canonical combo text format (parse/serialize),
# validation rules and the conflict-checking registry used by the
# Shortcuts dialog and the per-window shortcut dispatch.
add_executable(test_shortcut_core
    test/test_shortcut_core.cpp
    test/test_stubs.cpp
    src/core/ShortcutCore.cpp
    src/core/Config.cpp
    src/core/OpLog.cpp
)
target_include_directories(test_shortcut_core PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${FLTK_INCLUDE_DIRS}
)
if(MSVC)
    target_compile_options(test_shortcut_core PRIVATE /utf-8 /permissive- /W4 /WX /MD)
    target_compile_definitions(test_shortcut_core PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
target_link_libraries(test_shortcut_core PRIVATE ${FLTK_LIBRARIES} kernel32)
add_test(NAME shortcut_core COMMAND test_shortcut_core)
set_tests_properties(shortcut_core PROPERTIES TIMEOUT 30)

# ---------------------------------------------------------------------------
# Default timeout for every test that has no explicit TIMEOUT above.
# Without this, a hung test blocks the whole gate forever (ctest's built-in
# default is 1500 s, far too long to notice a deadlock). The value is
# deliberately generous so a slow disk or an aggressive antivirus cannot
# cause a false red; the precise per-test TIMEOUTs set above win over it.
# Keep this list in sync with add_test(NAME ...) - a missing name simply keeps
# the old no-timeout behaviour, a stale name is a harmless no-op.
# ---------------------------------------------------------------------------
set(PECIA_ALL_TESTS
    host_ops mcp_selftest mcp_stdio search_core encoding_core
    encoding_core_no_gb18030 document preview_gate preview_mem block_layout
    preview_selection litehtml_css_pool text_width_cache space_symbol_layout
    fltk_scroll_cache scroll_geom nest_depth md_export vscroll_geom vscroll_reach export_e2e match_highlight paste_media config
    i18n ai_api_client update_url draft_store param_parser docs lua_engine
    undo_guard script_manager builtin_scripts ui_smoke rounded_corners
    outline_collapse preview_mode ai_chat_log ai_log_concurrency image_attach
    ui_tool_smoke mainwindow_smoke shortcut_core)
set(PECIA_TESTS_WITH_TIMEOUT
    preview_mem block_layout preview_selection litehtml_css_pool
    text_width_cache space_symbol_layout fltk_scroll_cache scroll_geom nest_depth md_export export_e2e undo_guard ui_smoke
    rounded_corners outline_collapse preview_mode ai_chat_log ai_log_concurrency
    image_attach ui_tool_smoke mainwindow_smoke shortcut_core)
foreach(t IN LISTS PECIA_ALL_TESTS)
    if(NOT t IN_LIST PECIA_TESTS_WITH_TIMEOUT)
        set_tests_properties(${t} PROPERTIES TIMEOUT 180)
    endif()
endforeach()

