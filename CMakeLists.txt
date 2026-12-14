cmake_minimum_required(VERSION 3.25)

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Windows")
    set(CMAKE_CXX_FLAGS_INIT "")
    set(CMAKE_C_FLAGS_INIT "")
    set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
    set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
    set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")
endif()

project(mcla VERSION 0.1.0 LANGUAGES C CXX)

# ===========================================================================
# GATE 1 - generated/ppc_xenon must hold EXACTLY 176 recomp translation units.
#
# This invariant used to live only in prose, so a recompiler regen that
# changed the TU count was silent in the dangerous direction.  The source
# list in the add_executable(mcla ...) block below is a hand-maintained
# ppc_recomp.0..175.cpp enumeration: a *stray extra* TU on disk (e.g.
# ppc_recomp.176.cpp) is never referenced, so it compiles and links fine and
# the emulator just silently loses whatever function landed in it.  A
# *missing* TU fails much later with an opaque "cannot open source file".
# Both directions now fail here, at configure time, with the reason.
#
# Invariant source of truth:
#   .qoder/skills/mcla-recompiler-regen/SKILL.md:57-58
#     "**TU count must stay 176** - `CMakeLists.txt` hardcodes
#      `ppc_recomp.0..175.cpp`.  A regen that changes the count breaks the
#      build."
#   plus the do-not list (LONG_TODO_MASTER.md section 4) and
#   SKILL.md:49 ("If a fresh regen is not byte-for-byte clean -> STOP").
#
# If a regen legitimately changes the count, that is an intentional
# migration: bump MCLA_EXPECTED_TU_COUNT, regenerate the source-list block
# from it, and re-run the reproducibility check (target check_regen_repro,
# at the bottom of this file).  Do not just append a line to the list.
# ===========================================================================
set(MCLA_EXPECTED_TU_COUNT 176)
set(MCLA_RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated/ppc_xenon" CACHE PATH "XenonRecomp output directory (176 TUs)")

# Expected TU names, derived from the count so the two can never drift.
set(MCLA_EXPECTED_RECOMP_TUS "")
math(EXPR _mcla_tu_last "${MCLA_EXPECTED_TU_COUNT} - 1")
foreach(_mcla_i RANGE 0 ${_mcla_tu_last})
    list(APPEND MCLA_EXPECTED_RECOMP_TUS "${MCLA_RECOMP_DIR}/ppc_recomp.${_mcla_i}.cpp")
endforeach()

# --- (a) every expected ppc_recomp.N.cpp exists ----------------------------
set(_mcla_missing_tus "")
foreach(_mcla_tu IN LISTS MCLA_EXPECTED_RECOMP_TUS)
    if(NOT EXISTS "${_mcla_tu}")
        list(APPEND _mcla_missing_tus "${_mcla_tu}")
    endif()
endforeach()
if(_mcla_missing_tus)
    list(LENGTH _mcla_missing_tus _mcla_missing_n)
    string(REPLACE ";" "\n    " _mcla_missing_list "${_mcla_missing_tus}")
    message(FATAL_ERROR
        "MCLA INVARIANT VIOLATED [generated TU count, missing]:\n"
        "  ${_mcla_missing_n} of ${MCLA_EXPECTED_TU_COUNT} expected ppc_recomp.N.cpp files are absent from\n"
        "  ${MCLA_RECOMP_DIR}\n"
        "    ${_mcla_missing_list}\n"
        "  A recompiler regen changed the translation-unit count. The count is an\n"
        "  invariant, not a stale number to be patched: .qoder/skills/mcla-recompiler-regen/SKILL.md:57-58\n"
        "  (\"TU count must stay 176 ... A regen that changes the count breaks the build\")\n"
        "  and SKILL.md:49 - a regen that is not byte-for-byte clean means STOP, fall back to Route A/C.\n"
        "  Do NOT fix this by deleting entries from the mcla source list.")
endif()

# --- (b) NO unexpected ppc_recomp.*.cpp on disk (the silent direction) -----
# This is the check that matters: the hand-written source list would ignore
# an extra TU, so this is the only thing standing between a regen and a
# silently-dropped guest function.
file(GLOB _mcla_actual_recomp_tus "${MCLA_RECOMP_DIR}/ppc_recomp.*.cpp")
set(_mcla_unexpected_tus "")
foreach(_mcla_tu IN LISTS _mcla_actual_recomp_tus)
    list(FIND MCLA_EXPECTED_RECOMP_TUS "${_mcla_tu}" _mcla_tu_idx)
    if(_mcla_tu_idx EQUAL -1)
        list(APPEND _mcla_unexpected_tus "${_mcla_tu}")
    endif()
endforeach()
if(_mcla_unexpected_tus)
    list(LENGTH _mcla_unexpected_tus _mcla_unexpected_n)
    list(LENGTH _mcla_actual_recomp_tus _mcla_actual_n)
    string(REPLACE ";" "\n    " _mcla_unexpected_list "${_mcla_unexpected_tus}")
    get_filename_component(_mcla_unexpected_names "${_mcla_unexpected_tus}" NAME)
    string(REPLACE ";" ", " _mcla_unexpected_names_csv "${_mcla_unexpected_names}")
    message(FATAL_ERROR
        "MCLA INVARIANT VIOLATED [generated TU count, UNEXPECTED EXTRA FILE]:\n"
        "  found ${_mcla_actual_n} ppc_recomp.*.cpp in ${MCLA_RECOMP_DIR} but only\n"
        "  ${MCLA_EXPECTED_TU_COUNT} are known; ${_mcla_unexpected_n} would be SILENTLY IGNORED:\n"
        "    ${_mcla_unexpected_list}\n"
        "  (${_mcla_unexpected_names_csv})\n"
        "  The mcla source list below enumerates ppc_recomp.0.cpp..ppc_recomp.${_mcla_tu_last}.cpp by hand,\n"
        "  so an extra file would compile, link and then never be called - the guest function it\n"
        "  holds would be silently dropped, with no build error at all.\n"
        "  Invariant: .qoder/skills/mcla-recompiler-regen/SKILL.md:57-58\n"
        "  (\"TU count must stay 176\"; the full skill is SKILL.md, the TU-count bullet is line 57).\n"
        "  Either delete the stray file (regen was pointed at the wrong out_directory_path, or a\n"
        "  partial regen left debris) or, if the count genuinely moved, bump MCLA_EXPECTED_TU_COUNT\n"
        "  and regenerate the source-list block to match - never just append to the list.")
endif()

# --- (c) the hand-written source list must still enumerate the same count --
# The add_executable(mcla ...) entries are the only 4-space-indented lines of
# this exact shape in the file, so this counts that block without parsing it.
# Catches the reverse drift the (a)/(b) pair cannot see: a TU dropped from
# the list while its file is still on disk compiles fine and is simply not
# linked into mcla.
# NOTE: CMAKE_CURRENT_LISTFILE is EMPTY on the cmake 4.4.0-rc3 this tree
# configures with (file(READ) then tries to open the working directory), so
# resolve this file's own path from CMAKE_CURRENT_LIST_DIR and fall back to the
# source dir - this gate lives in the top-level CMakeLists.txt by construction.
if(DEFINED CMAKE_CURRENT_LIST_DIR AND NOT CMAKE_CURRENT_LIST_DIR STREQUAL "")
    set(_mcla_this_file "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt")
else()
    set(_mcla_this_file "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt")
endif()
if(NOT EXISTS "${_mcla_this_file}")
    message(FATAL_ERROR
        "MCLA GATE [source-list drift]: cannot re-read '${_mcla_this_file}' to cross-check the\n"
        "  generated source list. Refusing to skip the check - this file must be the top-level\n"
        "  CMakeLists.txt for the check to mean anything.")
endif()
file(READ "${_mcla_this_file}" _mcla_cml_text)
string(REPLACE "\r\n" "\n" _mcla_cml_text "${_mcla_cml_text}")
string(REGEX MATCHALL "\n    generated/ppc_xenon/ppc_recomp\\.[0-9]+\\.cpp" _mcla_listed_tus "${_mcla_cml_text}")
list(LENGTH _mcla_listed_tus _mcla_listed_n)
if(NOT _mcla_listed_n EQUAL MCLA_EXPECTED_TU_COUNT)
    message(FATAL_ERROR
        "MCLA INVARIANT VIOLATED [source-list drift]:\n"
        "  the mcla source list enumerates ${_mcla_listed_n} generated/ppc_xenon/ppc_recomp.N.cpp\n"
        "  entries but MCLA_EXPECTED_TU_COUNT is ${MCLA_EXPECTED_TU_COUNT}.\n"
        "  The generated tree on disk passed checks (a) and (b), so the two have drifted apart and\n"
        "  some TU is either not compiled or not linked into mcla.exe.\n"
        "  Invariant: .qoder/skills/mcla-recompiler-regen/SKILL.md:57-58 (\"TU count must stay 176\").\n"
        "  Fix by regenerating the whole ppc_recomp.N.cpp block from MCLA_EXPECTED_TU_COUNT (entries\n"
        "  are counted only when indented with exactly 4 spaces, so keep that shape) - and if the\n"
        "  count really changed, update MCLA_EXPECTED_TU_COUNT at the same time.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

list(PREPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

find_package(SDL3 REQUIRED)
find_package(fmt REQUIRED)
find_package(spdlog REQUIRED)

find_path(DXC_INCLUDE_DIR dxc/dxcapi.h PATHS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dxc/inc" NO_DEFAULT_PATH)

# XenosRecomp shader cache generator
set(XENOS_RECOMP_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/XenosRecomp")
set(XENOS_RECOMP_THIRDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/thirdparty")

# Vendored zstd is left untouched. The shared target is unnecessary for the
# emulator (it links libzstd_static), so do not require it in the default build.
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "Build zstd shared library" FORCE)
add_subdirectory(${XENOS_RECOMP_THIRDPARTY_DIR}/zstd/build/cmake zstd_build)
add_subdirectory(${XENOS_RECOMP_THIRDPARTY_DIR}/xxHash/cmake_unofficial xxhash_build)
# Xenia's LGPL FFmpeg subset, XMA decoding only (third_party/ffmpeg/README.md).
add_subdirectory(third_party/ffmpeg)

add_library(smol-v STATIC
    ${XENOS_RECOMP_THIRDPARTY_DIR}/smol-v/source/smolv.cpp
)
target_include_directories(smol-v PUBLIC
    ${XENOS_RECOMP_THIRDPARTY_DIR}/smol-v/source
)
target_compile_definitions(smol-v PRIVATE _CRT_SECURE_NO_WARNINGS)

# EXCLUDE_FROM_ALL is load-bearing, not cosmetic. The XenosRecomp tool cannot
# be built with the toolchain this project pins: clang here is 19.1.7 and the
# MSVC STL that clang-cl actually resolves demands Clang >= 20, so every TU
# dies with `yvals_core.h(917): STL1000` (the `include_directories(AFTER
# SYSTEM ...)` block below pins the 14.44 toolset's own include dir *behind*
# the driver's default, and 14.44's copy of that same check only requires
# Clang >= 19). Documented at .qoder/skills/mcla-recompiler-regen/SKILL.md:11-19
# ("Current blocker (verified 2026-09-20) ... yvals_core.h(917): STL1000. Do
# not delete anything under .research/XenonRecomp/build-clang/ - the existing
# XenosRecomp.exe predates the VS upgrade and is the *only* binary carrying the
# landed JTS-TAILCALL patch").
#
# Before this flag a bare `ninja` built this target and failed, so "never run
# bare ninja" was tribal knowledge in the skill file. Now bare `ninja` is safe.
# CONSEQUENCE: the target no longer appears in `ninja` / `ninja all`. Anything
# that genuinely wants it must name it explicitly:
#     cmake --build build --target XenosRecomp
#     ninja -C build XenosRecomp
# and on this toolchain that command is EXPECTED TO FAIL with STL1000 - it is
# not a regression in mcla. Route A (a [[midasm_hook]] in the tracked
# config/mcla_xenonrecomp.toml, SKILL.md:21-26) is the supported path, and
# Route B is off the critical path as of 2026-09-20 (SKILL.md:18-19).
add_executable(XenosRecomp EXCLUDE_FROM_ALL
    ${XENOS_RECOMP_SOURCE_DIR}/main.cpp
    ${XENOS_RECOMP_SOURCE_DIR}/shader_recompiler.cpp
    ${XENOS_RECOMP_SOURCE_DIR}/dxc_compiler.cpp
)
target_include_directories(XenosRecomp PRIVATE
    ${XENOS_RECOMP_SOURCE_DIR}
    ${XENOS_RECOMP_THIRDPARTY_DIR}/fmt/include
    ${XENOS_RECOMP_THIRDPARTY_DIR}/smol-v/source
    ${XENOS_RECOMP_THIRDPARTY_DIR}/xxHash/lib
    ${XENOS_RECOMP_THIRDPARTY_DIR}/zstd/lib
    ${DXC_INCLUDE_DIR}
)
target_compile_definitions(XenosRecomp PRIVATE
    XENOS_RECOMP_DXIL
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
)
target_compile_options(XenosRecomp PRIVATE
    "/FI${CMAKE_CURRENT_BINARY_DIR}/xenos_recomp_include/force_include.h"
)
target_link_libraries(XenosRecomp PRIVATE
    fmt::fmt
    libzstd_static xxhash smol-v
    ${XENOS_RECOMP_THIRDPARTY_DIR}/dxc-bin/lib/x64/dxcompiler.lib
    user32.lib advapi32.lib
)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CXX_KNOWN_TARGETS mcla)
list(APPEND MCLA_GENERATED_SOURCES ${SHADER_CACHE_OUTPUT})

# MSVC toolset + Windows SDK paths
set(MSVC_TOOLSET_PATH "C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.44.35207")
set(MSVC_INCLUDE_PATH "${MSVC_TOOLSET_PATH}/include")
set(MSVC_LIB_PATH "${MSVC_TOOLSET_PATH}/lib/x64")

set(WINDOWS_SDK_PATH "C:/Program Files (x86)/Windows Kits/10")
set(WINDOWS_SDK_VERSION "10.0.26100.0")
set(WINDOWS_SDK_UM_LIB_PATH "${WINDOWS_SDK_PATH}/Lib/${WINDOWS_SDK_VERSION}/um/x64")
set(WINDOWS_SDK_UCRT_LIB_PATH "${WINDOWS_SDK_PATH}/Lib/${WINDOWS_SDK_VERSION}/ucrt/x64")

include_directories(AFTER SYSTEM
    "${MSVC_INCLUDE_PATH}"
    "${WINDOWS_SDK_PATH}/Include/${WINDOWS_SDK_VERSION}/ucrt"
    "${WINDOWS_SDK_PATH}/Include/${WINDOWS_SDK_VERSION}/shared"
    "${WINDOWS_SDK_PATH}/Include/${WINDOWS_SDK_VERSION}/um"
    "${WINDOWS_SDK_PATH}/Include/${WINDOWS_SDK_VERSION}/winrt"
)
link_directories(${MSVC_LIB_PATH} ${WINDOWS_SDK_UM_LIB_PATH} ${WINDOWS_SDK_UCRT_LIB_PATH})

add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
add_compile_definitions("$<$<CXX_COMPILER_ID:MSVC>:__builtin_isnan=_isnan>")

# Precompile the icon as a raw Windows resource with llvm-rc. Keeping it out of
# CMake's generated RC path avoids the rc.exe/line-marker failure entirely; no C
# or C++ translation unit is affected.
set(MCLA_RC_RES "${CMAKE_CURRENT_BINARY_DIR}/mcla.rc.res")
add_custom_command(
    OUTPUT "${MCLA_RC_RES}"
    COMMAND "${CMAKE_COMMAND}" -E env "PATH=C:/Program Files/LLVM/bin;$ENV{PATH}"
            "C:/Program Files/LLVM/bin/llvm-rc.exe" /fo "${MCLA_RC_RES}" "${CMAKE_CURRENT_SOURCE_DIR}/mcla.rc"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/mcla.rc" "${CMAKE_CURRENT_SOURCE_DIR}/icon.ico"
    COMMENT "Building Windows icon resource with llvm-rc"
    VERBATIM)
add_custom_target(mcla_rc_res DEPENDS "${MCLA_RC_RES}")

# Main executable
add_executable(mcla
    src/main.cpp
    ${MCLA_RC_RES}
    src/early_init.cpp
    src/app.cpp
    src/app.h
    src/race/race_course.cpp
    src/race/race_course.h
    src/race/race_runtime.cpp
    src/race/race_runtime.h
    src/race/race_overlay.cpp
    src/race/race_overlay.h
    src/patches.cpp
    src/hooks/hooks.h
    src/hooks/alloc_census.cpp
    src/hooks/config_dispatch.cpp
    src/hooks/stability_ports.cpp
    src/hooks/frame_timing_ports.cpp
    src/hooks/wave3_menu.cpp
    src/hooks/wave3_polish.cpp
    src/hooks/wave3_guards.cpp
    src/hooks/d3d_native_state.cpp
    src/cpu/vmx128_pack.cpp
    src/dispatch_guard.cpp
    src/patches.h
    src/gpu_mmio.cpp
    src/gpu_mmio.h
    src/gpu_cp.cpp
    src/gpu_cp.h
    src/gpu_device.cpp
    src/gpu_device.h
    src/gpu_native_hooks.cpp
    src/flow_census.cpp
    src/diag_threads.cpp
    src/task_dispatch_trace.cpp
    src/native_renderer.cpp
    src/native_renderer.h
    src/renderer_mode.cpp
    src/renderer_mode.h
    src/renderer_hook_dispatch.cpp
    src/renderer_hook_dispatch.h
    src/guest_memory.cpp
    src/guest_memory.h
    src/guest_mem_scan.cpp
    src/frame_trace.cpp
    src/frame_trace.h
    src/capture_hooks.cpp
    src/capture_hooks.h
    src/renderer/trace_types.h
    src/fs/vfs_rpf.cpp
    src/fs/vfs_rpf.h
    src/fs/rpf3_nested.cpp
    src/fs/rpf3_nested.h
    src/d3d12_backend.cpp
    src/d3d12_backend.h
    src/compat.cpp
    src/compat.h
    src/apu/audio.cpp
    src/apu/audio.h
    src/apu/xma_ffmpeg.cpp
    src/kernel/memory.cpp
    src/kernel/heap.cpp
    src/kernel/o1heap.c
    src/kernel/xdm.cpp
    src/kernel/guest_thread.cpp
    src/kernel/function.h
    src/kernel/imports.cpp
    src/kernel/xam.cpp
    src/kernel/xam.h
    # F-609 port batch. Hand-written ports of console kernel exports that used to
    # be empty GUEST_FUNCTION_STUB bodies in src/kernel/imports.cpp. These are
    # NOT generated recompiler output, so they are deliberately NOT of the form
    # "\n    generated/ppc_xenon/ppc_recomp.N.cpp" that the MCLA_EXPECTED_TU_COUNT
    # gate (c) counts -- adding them cannot move the 176-TU invariant, and
    # deliberately adding them in another shape would break it.
    src/kernel/port_net.cpp
    src/kernel/port_net.h
    src/kernel/port_xam_user.cpp
    src/kernel/port_xam_user.h
    src/kernel/port_kobj.cpp
    src/kernel/port_kobj.h
    src/kernel/port_voice_input.cpp
    src/kernel/port_voice_input.h
    .research/XenonRecomp/thirdparty/xxHash/xxhash.c
    src/boot_host.cpp
    src/boot_host.h
    src/boot_log.cpp
    src/common/logging.h
    src/common/cvar.h
    src/renderer/xenos_microcode.cpp
    src/renderer/xenos_microcode.h
    src/renderer/xenos_shader_ir.cpp
    src/renderer/xenos_shader_ir.h
    src/renderer/shader_translator.cpp
    src/renderer/shader_translator.h
    src/renderer/precompiled_shaders.cpp
    src/renderer/precompiled_shaders.h
    src/renderer/dxc_runtime.cpp
    src/renderer/dxc_runtime.h
    src/renderer/pipeline_cache.cpp
    src/renderer/pipeline_cache.h
    src/renderer/vertex_decode.cpp
    src/renderer/vertex_decode.h
    src/renderer/grc_fvf_decode.cpp
    src/renderer/grc_fvf_decode.h
    src/renderer/resource_cache.cpp
    src/renderer/resource_cache.h
    src/renderer/texture_decode.cpp
    src/renderer/texture_decode.h
    src/renderer/mod_textures.cpp
    src/renderer/mod_textures.h
    src/renderer/test_shaders.h
    src/render_queue.h
    src/render_thread.cpp
    src/render_thread.h
    generated/ppc_xenon/ppc_func_mapping.cpp
    generated/ppc_xenon/ppc_recomp.0.cpp
    generated/ppc_xenon/ppc_recomp.1.cpp
    generated/ppc_xenon/ppc_recomp.2.cpp
    generated/ppc_xenon/ppc_recomp.3.cpp
    generated/ppc_xenon/ppc_recomp.4.cpp
    generated/ppc_xenon/ppc_recomp.5.cpp
    generated/ppc_xenon/ppc_recomp.6.cpp
    generated/ppc_xenon/ppc_recomp.7.cpp
    generated/ppc_xenon/ppc_recomp.8.cpp
    generated/ppc_xenon/ppc_recomp.9.cpp
    generated/ppc_xenon/ppc_recomp.10.cpp
    generated/ppc_xenon/ppc_recomp.11.cpp
    generated/ppc_xenon/ppc_recomp.12.cpp
    generated/ppc_xenon/ppc_recomp.13.cpp
    generated/ppc_xenon/ppc_recomp.14.cpp
    generated/ppc_xenon/ppc_recomp.15.cpp
    generated/ppc_xenon/ppc_recomp.16.cpp
    generated/ppc_xenon/ppc_recomp.17.cpp
    generated/ppc_xenon/ppc_recomp.18.cpp
    generated/ppc_xenon/ppc_recomp.19.cpp
    generated/ppc_xenon/ppc_recomp.20.cpp
    generated/ppc_xenon/ppc_recomp.21.cpp
    generated/ppc_xenon/ppc_recomp.22.cpp
    generated/ppc_xenon/ppc_recomp.23.cpp
    generated/ppc_xenon/ppc_recomp.24.cpp
    generated/ppc_xenon/ppc_recomp.25.cpp
    generated/ppc_xenon/ppc_recomp.26.cpp
    generated/ppc_xenon/ppc_recomp.27.cpp
    generated/ppc_xenon/ppc_recomp.28.cpp
    generated/ppc_xenon/ppc_recomp.29.cpp
    generated/ppc_xenon/ppc_recomp.30.cpp
    generated/ppc_xenon/ppc_recomp.31.cpp
    generated/ppc_xenon/ppc_recomp.32.cpp
    generated/ppc_xenon/ppc_recomp.33.cpp
    generated/ppc_xenon/ppc_recomp.34.cpp
    generated/ppc_xenon/ppc_recomp.35.cpp
    generated/ppc_xenon/ppc_recomp.36.cpp
    generated/ppc_xenon/ppc_recomp.37.cpp
    generated/ppc_xenon/ppc_recomp.38.cpp
    generated/ppc_xenon/ppc_recomp.39.cpp
    generated/ppc_xenon/ppc_recomp.40.cpp
    generated/ppc_xenon/ppc_recomp.41.cpp
    generated/ppc_xenon/ppc_recomp.42.cpp
    generated/ppc_xenon/ppc_recomp.43.cpp
    generated/ppc_xenon/ppc_recomp.44.cpp
    generated/ppc_xenon/ppc_recomp.45.cpp
    generated/ppc_xenon/ppc_recomp.46.cpp
    generated/ppc_xenon/ppc_recomp.47.cpp
    generated/ppc_xenon/ppc_recomp.48.cpp
    generated/ppc_xenon/ppc_recomp.49.cpp
    generated/ppc_xenon/ppc_recomp.50.cpp
    generated/ppc_xenon/ppc_recomp.51.cpp
    generated/ppc_xenon/ppc_recomp.52.cpp
    generated/ppc_xenon/ppc_recomp.53.cpp
    generated/ppc_xenon/ppc_recomp.54.cpp
    generated/ppc_xenon/ppc_recomp.55.cpp
    generated/ppc_xenon/ppc_recomp.56.cpp
    generated/ppc_xenon/ppc_recomp.57.cpp
    generated/ppc_xenon/ppc_recomp.58.cpp
    generated/ppc_xenon/ppc_recomp.59.cpp
    generated/ppc_xenon/ppc_recomp.60.cpp
    generated/ppc_xenon/ppc_recomp.61.cpp
    generated/ppc_xenon/ppc_recomp.62.cpp
    generated/ppc_xenon/ppc_recomp.63.cpp
    generated/ppc_xenon/ppc_recomp.64.cpp
    generated/ppc_xenon/ppc_recomp.65.cpp
    generated/ppc_xenon/ppc_recomp.66.cpp
    generated/ppc_xenon/ppc_recomp.67.cpp
    generated/ppc_xenon/ppc_recomp.68.cpp
    generated/ppc_xenon/ppc_recomp.69.cpp
    generated/ppc_xenon/ppc_recomp.70.cpp
    generated/ppc_xenon/ppc_recomp.71.cpp
    generated/ppc_xenon/ppc_recomp.72.cpp
    generated/ppc_xenon/ppc_recomp.73.cpp
    generated/ppc_xenon/ppc_recomp.74.cpp
    generated/ppc_xenon/ppc_recomp.75.cpp
    generated/ppc_xenon/ppc_recomp.76.cpp
    generated/ppc_xenon/ppc_recomp.77.cpp
    generated/ppc_xenon/ppc_recomp.78.cpp
    generated/ppc_xenon/ppc_recomp.79.cpp
    generated/ppc_xenon/ppc_recomp.80.cpp
    generated/ppc_xenon/ppc_recomp.81.cpp
    generated/ppc_xenon/ppc_recomp.82.cpp
    generated/ppc_xenon/ppc_recomp.83.cpp
    generated/ppc_xenon/ppc_recomp.84.cpp
    generated/ppc_xenon/ppc_recomp.85.cpp
    generated/ppc_xenon/ppc_recomp.86.cpp
    generated/ppc_xenon/ppc_recomp.87.cpp
    generated/ppc_xenon/ppc_recomp.88.cpp
    generated/ppc_xenon/ppc_recomp.89.cpp
    generated/ppc_xenon/ppc_recomp.90.cpp
    generated/ppc_xenon/ppc_recomp.91.cpp
    generated/ppc_xenon/ppc_recomp.92.cpp
    generated/ppc_xenon/ppc_recomp.93.cpp
    generated/ppc_xenon/ppc_recomp.94.cpp
    generated/ppc_xenon/ppc_recomp.95.cpp
    generated/ppc_xenon/ppc_recomp.96.cpp
    generated/ppc_xenon/ppc_recomp.97.cpp
    generated/ppc_xenon/ppc_recomp.98.cpp
    generated/ppc_xenon/ppc_recomp.99.cpp
    generated/ppc_xenon/ppc_recomp.100.cpp
    generated/ppc_xenon/ppc_recomp.101.cpp
    generated/ppc_xenon/ppc_recomp.102.cpp
    generated/ppc_xenon/ppc_recomp.103.cpp
    generated/ppc_xenon/ppc_recomp.104.cpp
    generated/ppc_xenon/ppc_recomp.105.cpp
    generated/ppc_xenon/ppc_recomp.106.cpp
    generated/ppc_xenon/ppc_recomp.107.cpp
    generated/ppc_xenon/ppc_recomp.108.cpp
    generated/ppc_xenon/ppc_recomp.109.cpp
    generated/ppc_xenon/ppc_recomp.110.cpp
    generated/ppc_xenon/ppc_recomp.111.cpp
    generated/ppc_xenon/ppc_recomp.112.cpp
    generated/ppc_xenon/ppc_recomp.113.cpp
    generated/ppc_xenon/ppc_recomp.114.cpp
    generated/ppc_xenon/ppc_recomp.115.cpp
    generated/ppc_xenon/ppc_recomp.116.cpp
    generated/ppc_xenon/ppc_recomp.117.cpp
    generated/ppc_xenon/ppc_recomp.118.cpp
    generated/ppc_xenon/ppc_recomp.119.cpp
    generated/ppc_xenon/ppc_recomp.120.cpp
    generated/ppc_xenon/ppc_recomp.121.cpp
    generated/ppc_xenon/ppc_recomp.122.cpp
    generated/ppc_xenon/ppc_recomp.123.cpp
    generated/ppc_xenon/ppc_recomp.124.cpp
    generated/ppc_xenon/ppc_recomp.125.cpp
    generated/ppc_xenon/ppc_recomp.126.cpp
    generated/ppc_xenon/ppc_recomp.127.cpp
    generated/ppc_xenon/ppc_recomp.128.cpp
    generated/ppc_xenon/ppc_recomp.129.cpp
    generated/ppc_xenon/ppc_recomp.130.cpp
    generated/ppc_xenon/ppc_recomp.131.cpp
    generated/ppc_xenon/ppc_recomp.132.cpp
    generated/ppc_xenon/ppc_recomp.133.cpp
    generated/ppc_xenon/ppc_recomp.134.cpp
    generated/ppc_xenon/ppc_recomp.135.cpp
    generated/ppc_xenon/ppc_recomp.136.cpp
    generated/ppc_xenon/ppc_recomp.137.cpp
    generated/ppc_xenon/ppc_recomp.138.cpp
    generated/ppc_xenon/ppc_recomp.139.cpp
    generated/ppc_xenon/ppc_recomp.140.cpp
    generated/ppc_xenon/ppc_recomp.141.cpp
    generated/ppc_xenon/ppc_recomp.142.cpp
    generated/ppc_xenon/ppc_recomp.143.cpp
    generated/ppc_xenon/ppc_recomp.144.cpp
    generated/ppc_xenon/ppc_recomp.145.cpp
    generated/ppc_xenon/ppc_recomp.146.cpp
    generated/ppc_xenon/ppc_recomp.147.cpp
    generated/ppc_xenon/ppc_recomp.148.cpp
    generated/ppc_xenon/ppc_recomp.149.cpp
    generated/ppc_xenon/ppc_recomp.150.cpp
    generated/ppc_xenon/ppc_recomp.151.cpp
    generated/ppc_xenon/ppc_recomp.152.cpp
    generated/ppc_xenon/ppc_recomp.153.cpp
    generated/ppc_xenon/ppc_recomp.154.cpp
    generated/ppc_xenon/ppc_recomp.155.cpp
    generated/ppc_xenon/ppc_recomp.156.cpp
    generated/ppc_xenon/ppc_recomp.157.cpp
    generated/ppc_xenon/ppc_recomp.158.cpp
    generated/ppc_xenon/ppc_recomp.159.cpp
    generated/ppc_xenon/ppc_recomp.160.cpp
    generated/ppc_xenon/ppc_recomp.161.cpp
    generated/ppc_xenon/ppc_recomp.162.cpp
    generated/ppc_xenon/ppc_recomp.163.cpp
    generated/ppc_xenon/ppc_recomp.164.cpp
    generated/ppc_xenon/ppc_recomp.165.cpp
    generated/ppc_xenon/ppc_recomp.166.cpp
    generated/ppc_xenon/ppc_recomp.167.cpp
    generated/ppc_xenon/ppc_recomp.168.cpp
    generated/ppc_xenon/ppc_recomp.169.cpp
    generated/ppc_xenon/ppc_recomp.170.cpp
    generated/ppc_xenon/ppc_recomp.171.cpp
    generated/ppc_xenon/ppc_recomp.172.cpp
    generated/ppc_xenon/ppc_recomp.173.cpp
    generated/ppc_xenon/ppc_recomp.174.cpp
    generated/ppc_xenon/ppc_recomp.175.cpp
    .research/XenonRecomp/XenonUtils/xex.cpp
    .research/XenonRecomp/XenonUtils/image.cpp
    .research/XenonRecomp/XenonUtils/xex_patcher.cpp
    .research/XenonRecomp/XenonUtils/memory_mapped_file.cpp
    .research/XenonRecomp/thirdparty/libmspack/libmspack/mspack/lzxd.c
    .research/XenonRecomp/thirdparty/tiny-AES-c/aes.c
)

# XenonRecomp emitted these guest instructions as comments only (F-833 D2, F-921). generated/**
# stays untouched: the affected TUs compile from a patched copy under the build tree.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(MCLA_OVERLAY_TOOL "${CMAKE_CURRENT_SOURCE_DIR}/tools/emit_dropped_ops.py")
set(MCLA_STACK_MODE "raw" CACHE STRING "Guest stack accesses: off | verify (count slow-path stack accesses) | raw (direct base+addr)")
set(_mcla_overlay_extra "")
if(NOT MCLA_STACK_MODE STREQUAL "off")
    set(_mcla_overlay_extra "--stack")
endif()
# Direct guest calls to functions no src/ file names go to the strong __imp__ body (inlinable); main.cpp
# refuses to start if any of them is overridden after all (src/ changed without re-running configure).
option(MCLA_GUEST_DIRECT_CALLS "Call non-overridable guest functions directly via __imp__ (build-time overlay)" OFF)
if(MCLA_GUEST_DIRECT_CALLS)
    list(APPEND _mcla_overlay_extra "--direct")
endif()
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${MCLA_OVERLAY_TOOL}" "${MCLA_RECOMP_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/gen_overlay" ${_mcla_overlay_extra}
    OUTPUT_VARIABLE _mcla_overlay_tus
    RESULT_VARIABLE _mcla_overlay_rc)
if(NOT _mcla_overlay_rc EQUAL 0)
    message(FATAL_ERROR "tools/emit_dropped_ops.py failed (${_mcla_overlay_rc})")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MCLA_OVERLAY_TOOL}")
string(STRIP "${_mcla_overlay_tus}" _mcla_overlay_tus)
string(REPLACE "\n" ";" _mcla_overlay_tus "${_mcla_overlay_tus}")
get_target_property(_mcla_sources mcla SOURCES)
foreach(_mcla_tu IN LISTS _mcla_overlay_tus)
    list(TRANSFORM _mcla_sources REPLACE "^generated/ppc_xenon/ppc_recomp\\.${_mcla_tu}\\.cpp$"
         "${CMAKE_CURRENT_BINARY_DIR}/gen_overlay/ppc_recomp.${_mcla_tu}.cpp")
endforeach()
if(NOT MCLA_RECOMP_DIR STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}/generated/ppc_xenon")
    list(TRANSFORM _mcla_sources REPLACE "^generated/ppc_xenon/" "${MCLA_RECOMP_DIR}/")
endif()
set_target_properties(mcla PROPERTIES SOURCES "${_mcla_sources}")
if(MCLA_GUEST_DIRECT_CALLS)
    target_sources(mcla PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen_overlay/mcla_direct_calls.cpp")
    target_compile_definitions(mcla PRIVATE MCLA_GUEST_DIRECT_CALLS=1)
endif()

target_include_directories(mcla PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/generated/ppc_xenon
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/UnleashedRecomp/tools/XenonRecomp/XenonUtils
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/UnleashedRecomp/UnleashedRecomp
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/XenonUtils
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/tiny-AES-c
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/TinySHA1
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/libmspack/libmspack/mspack
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/xxHash
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/thirdparty/smol-v/source
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL3/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fmt
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/spdlog/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/toml++/include
    ${DXC_INCLUDE_DIR}
)

target_link_libraries(mcla PRIVATE
    SDL3::SDL3
    ffmpeg_xma
    fmt::fmt
    spdlog::spdlog_header_only
    kernel32.lib user32.lib gdi32.lib winmm.lib imm32.lib ole32.lib oleaut32.lib
    version.lib uuid.lib advapi32.lib setupapi.lib shell32.lib hid.lib dinput8.lib
    ws2_32.lib dbghelp.lib dxgi.lib dxguid.lib d3d12.lib synchronization.lib
)

# mcla.rc is compiled directly by Windows rc.exe. Do not add clang-only `-P`
# here: in this generator/layout it changes the .rc rule into a preprocessed
# output that rc.exe then rejects, which is worse than the failure this was
# meant to fix. Measured 2026-11-03. The path containing a space is handled by
# CMake quoting; icon resolution works from the source root.

target_link_directories(mcla PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL3/lib")

target_compile_definitions(mcla PRIVATE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
    _MT
    MCLA_STANDALONE
    _ALLOW_COMPILER_AND_STL_VERSION_MISMATCH
    _HAS_CXX23=0
)

# ---------------------------------------------------------------------------
# MCLA build profiles: release-lean vs mcla-debug (BOTH /O2, differ only in symbols)
#
# Two supported profiles, both keeping /O2, because the emulator's guest CPU is
# recompiled C++ that must stay optimized to be usable. The ONLY difference is
# whether PDB + linker /MAP (mcla.map) are kept for offline host debugging.
#
#   * release-lean (default for Release): /MT /O2, NO /Zi, link WITHOUT /DEBUG,
#     NO /MAP. Smallest exe, no offline host symbol resolution. For soaks/timing.
#   * mcla-debug (the Debug fork): SAME /O2 /MT /DNDEBUG as Release, PLUS /Zi,
#     link /DEBUG, AND /MAP (mcla.map). For README/offline debugging with
#     tools/host_rva_resolve.py (needs the map; see F-119 note below). Same
#     runtime speed as Release (symbols do not execute); larger disk/link cost.
#
# The historical true Debug (/Od /RTC1 /MTd) is deliberately NOT a profile. As
# of CMakeCache.txt measured 2026-11-09 (this tree, Ninja/ clang-cl):
#   CMAKE_CXX_FLAGS_DEBUG          = /Ob0 /Od /RTC1   (no inlining, no opt, RTC checks)
#   CMAKE_CXX_FLAGS_RELEASE        = /O2 /Ob2 /DNDEBUG
#   CMAKE_CXX_FLAGS_RELWITHDEBINFO = /O2 /Ob1 /DNDEBUG (CMakeLists.txt below)
#   CMAKE_EXE_LINKER_FLAGS_DEBUG          = /debug /INCREMENTAL
#   CMAKE_EXE_LINKER_FLAGS_RELEASE        = /INCREMENTAL:NO (no /debug)
#   CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO = /debug /INCREMENTAL
# plus CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" above
# (true Debug uses the debug CRT). configure.bat pins RelWithDebInfo, i.e. the
# mcla-debug fork is the status quo; this block only makes Release lean and names it.
#
# Why naive Debug (-O0 / /Od) would be unusably slow for Xenia CPU emulation
# (measurements, NOT estimates; all measured 2026-11-09 in this tree/build):
#   * Guest mass: generated/ppc_xenon holds 176 TUs, 130,207,263 B source
#     (124.2 MB); largest single TU ppc_recomp.119.cpp 2,468,422 B. This is the
#     bulk of the executable: one PPC guest instruction becomes dozens of host
#     C++ statements in ctx.r* register code, so the hot loop is entirely those
#     TUs. Without inlining/register allocation/scheduling (/Od disables all;
#     /Ob0 disables inlining; /RTC1 adds runtime checks), every guest step
#     spills to stack and checks: PREDICTION is 10-100x slower guest execution
#     (see falsifier F1 below; not yet measured -- no /Od build was produced here).
#   * Compile cost per TU at /O2 (from build/.ninja_log v7, this RelWithDebInfo
#     build: FLAGS "/MT /O2 /Ob1 /DNDEBUG ... -Zi /GS- /EHa" per build.ninja
#     for ppc_recomp.9): avg ~11.4 s per recompiler TU, max 41.1 s
#     (ppc_recomp.119.cpp.obj), min ~3.2 s. 176 TUs sequential ~= 33 min CPU
#     (176 x 11.4 s); on this 20-core host wall is minutes (ninja -j20), but a
#     clean reconfigure+build is still the 10-25 min class on 8-core CI. /Od
#     per-TU compile is typically FASTER (less optimizer work) -- the 20-minute
#     "Debug slower" claim is about RUNTIME, not compile (see F2).
#   * Object/exe mass at /O2 (this build, RelWithDebInfo): generated objs
#     225,535,789 B (215.1 MB) + src/ objs 201,453,197 B (192.1 MB, host
#     subsystems: kernel/GPU/FS) + thirdparty/research 72,764,043 B (69.4 MB)
#     ~= 476 MB objs; mcla.exe 64,401,408 B; mcla.pdb 169,963,520 B; mcla.map
#     22,141,169 B / 165,723 lines. Subsystem overhead notes: /subsystem:console
#     (build.ninja LINK_FLAGS "/subsystem:console") is constant across profiles;
#     host src/ is 192 MB objs (40% of compile/link load) -- profiles do not
#     shrink it, they only strip symbols. /Od would inflate objs further
#     (no dead-code elimination across the 176 TUs) + RTC runtime + debug CRT.
#   * Soak consequence: a 120 s soak (e.g. timeout 120 build/mcla.exe) cannot
#     reach the same boot gate under /Od: the guest spends its budget in
#     unoptimized dispatch instead of advancing markers (BOOTPATH/DISCCHK etc.
#     stay 0 while /O2 advances). That is the falsifiable meaning of "unusable"
#     (F1 below). The fork avoids this by keeping /O2.
#
# Copy-pasteable invocations (do NOT use raw Debug for emulation):
#   Release lean (no symbols):
#     cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release -DMCLA_KEEP_SYMBOLS=OFF
#     ninja -C build mcla.exe
#   mcla-debug fork (Release speed + PDB + MAP for offline resolution):
#     cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=RelWithDebInfo -DMCLA_KEEP_SYMBOLS=ON
#     ninja -C build mcla.exe   # same as configure.bat today
#   True single-step Debug (host code only; guest will crawl; opt-in only):
#     cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Debug -DMCLA_KEEP_SYMBOLS=ON -DMCLA_DEBUG_USE_O2=OFF
#     ninja -C build mcla.exe
#
# Bloat risks (measured above): mcla-debug adds ~192 MB disk (PDB 170 MB + MAP
# 22 MB) vs lean + larger link RAM (ld must write PDB). A SECOND executable
# target (e.g. add_executable mcla_debug enumerating the 176 TUs again) would
# DOUBLE this (~+476 MB objs + second 64 MB exe + second PDB) and BREAK GATE 1
# (the drift check counts 4-space-indented generated/ppc_xenon/ppc_recomp.N.cpp
# lines in THIS file and expects exactly MCLA_EXPECTED_TU_COUNT=176). This file
# therefore does NOT add a second add_executable: the fork is a profile on the
# single mcla target (selected at configure time), not a second exe. Do not add
# a second TU list. Additional validators (shader_pipeline_validator etc.)
# follow the same BUILD_TYPE; they are small vs the 176 TUs.
#
# Falsifier notes (what would disprove this design; all unmeasured, run AFTER
# this configure-only change -- no ninja/cmake/mcla.exe was run for this task):
#   F1 (runtime): build Release lean and mcla-debug from the same tree, run the
#       same 120 s soak to BOOTPATH/DISCCHK. Falsifier: /Od (true Debug,
#       MCLA_DEBUG_USE_O2=OFF) reaches the same marker count in the same wall
#       time as /O2 (i.e. <2x, not the predicted 10-100x). Then this comment's
#       "unusable" claim is wrong and true Debug becomes a usable default.
#   F2 (20-minute timing): time `ninja -C build mcla.exe` from `ninja clean`
#       (or fresh -B) for each profile on ONE machine (same -j). Falsifier:
#       Debug/O2-off clean build is NOT slower per-TU by >20% OR total wall
#       differs by <2 min between lean and debug (then the "Debug from zero
#       slower due to no optimization" framing is wrong for COMPILE time; slow-
#       ness is runtime-only). Record `Get-Item build/mcla.exe,Pdb,Map | Length`
#       + ninja wall in the soak log to close F1/F2 together.
#   F3 (symbols): after mcla-debug build, `tools/host_rva_resolve.py
#       build/mcla.map` must resolve a known host RIP to a function at +0x0
#       (controls in AGENTS.md tools table). Falsifier: map missing/different
#       base in RelWithDebInfo, or Release lean still emits mcla.map (then the
#       KEEP_SYMBOLS conditional below is broken / cache-stale).
# ---------------------------------------------------------------------------
set(CMAKE_CXX_FLAGS_RELEASE "/MT /O2 /Ob2 /DNDEBUG")
set(CMAKE_C_FLAGS_RELEASE "/MT /O2 /Ob2 /DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "/MT /O2 /Ob1 /DNDEBUG")
set(CMAKE_C_FLAGS_RELWITHDEBINFO "/MT /O2 /Ob1 /DNDEBUG")

# Release lean is the default only when the user asks for Release; every other
# BUILD_TYPE (RelWithDebInfo per configure.bat, empty, MinSizeRel) keeps symbols
# so existing trees do not silently lose mcla.map on reconfigure.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(_MCLA_KEEP_DEFAULT OFF)
else()
    set(_MCLA_KEEP_DEFAULT ON)
endif()
option(MCLA_KEEP_SYMBOLS "Keep PDB + linker /MAP (mcla.map) for offline host symbol resolution (OFF = release-lean; ON = mcla-debug fork)" ${_MCLA_KEEP_DEFAULT})
option(MCLA_DEBUG_USE_O2 "Force /O2 for CMAKE_BUILD_TYPE=Debug (emulation needs optimization; /Od is unusable) -- ON = mcla-debug fork, OFF = true single-step Debug (guest crawls)" ON)

# True Debug (/Od /RTC1 /MTd) is kept only when the user explicitly opts out
# (MCLA_DEBUG_USE_O2=OFF) to step host code; otherwise Debug is aliased to the
# fork (/O2, /MT) so a bare -DCMAKE_BUILD_TYPE=Debug cannot produce an
# unusable guest with no warning. Single-config Ninja only (guarded on
# CMAKE_BUILD_TYPE); multi-config generators ignore this block (use separate
# build dirs per profile, as Ninja requires anyway).
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND MCLA_DEBUG_USE_O2)
    message(WARNING "MCLA: CMAKE_BUILD_TYPE=Debug with MCLA_DEBUG_USE_O2=ON aliases to the mcla-debug fork (/O2 /MT + symbols). For true single-step Debug (guest unusably slow) reconfigure with -DMCLA_DEBUG_USE_O2=OFF.")
    set(CMAKE_CXX_FLAGS_DEBUG "/MT /O2 /Ob1 /DNDEBUG")
    set(CMAKE_C_FLAGS_DEBUG "/MT /O2 /Ob1 /DNDEBUG")
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

target_compile_options(mcla PRIVATE /GS- /EHa)
# Guest mftb -> true 49.875 MHz timebase (src/mcla_timebase_fi.h): generated TUs only, generated/** untouched.
set_source_files_properties(${MCLA_EXPECTED_RECOMP_TUS} PROPERTIES COMPILE_OPTIONS "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/mcla_timebase_fi.h")
# TIMEBASE-OVERLAY: the 39 TUs compiled from build/gen_overlay/ (dropped-ops patched copies, incl. 6,46,110,119,122,159,160 = 7 of the 31
# that contain __rdtsc) have different source paths, so the property above missed them and they read the RAW host TSC (~50x fast).
# Set MCLA_NO_OVERLAY_FI=1 at configure time to restore the old (broken) behaviour for A/B.
if(NOT "$ENV{MCLA_NO_OVERLAY_FI}" STREQUAL "1")
    foreach(_mcla_tu IN LISTS _mcla_overlay_tus)
        set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/gen_overlay/ppc_recomp.${_mcla_tu}.cpp" PROPERTIES COMPILE_OPTIONS "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/mcla_timebase_fi.h")
    endforeach()
endif()
# Guest-TU codegen variant (guest TUs ONLY: generated/ppc_xenon + gen_overlay). A=/Ob1 baseline, B=/Ob2,
# C=/Ob2 + x86-64-v3 (AVX2/FMA/BMI; main.cpp refuses to run on a CPU without AVX2), D=C + /Gw /Gy.
# UnleashedRecomp targets -march=sandybridge (.research/UnleashedRecomp/CMakeLists.txt:39) and /fp:strict (UnleashedRecompLib/CMakeLists.txt:8).
set(MCLA_GUEST_OPT "C" CACHE STRING "Guest TU codegen variant: A|B|C|D")
option(MCLA_GUEST_FP_CONTRACT_OFF "Add -ffp-contract=off to guest TUs (needed if FMA contraction changes FP results)" ON)
set(_mcla_guest_opts "")
if(NOT MCLA_GUEST_OPT STREQUAL "A")
    list(APPEND _mcla_guest_opts "/Ob2")
endif()
if(MCLA_GUEST_OPT STREQUAL "C" OR MCLA_GUEST_OPT STREQUAL "D")
    list(APPEND _mcla_guest_opts "-clang:-march=x86-64-v3")
    set_source_files_properties(src/main.cpp PROPERTIES COMPILE_DEFINITIONS "MCLA_REQUIRE_AVX2=1")
endif()
if(MCLA_GUEST_OPT STREQUAL "D")
    list(APPEND _mcla_guest_opts "/Gw" "/Gy")
endif()
if(MCLA_GUEST_FP_CONTRACT_OFF)
    list(APPEND _mcla_guest_opts "-clang:-ffp-contract=off")
endif()
option(MCLA_GUEST_SCALAR_SPLIT "Outline scalar memory fallback paths in recompiled guest translation units" OFF)
if(MCLA_GUEST_SCALAR_SPLIT)
    list(APPEND _mcla_guest_opts "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/mcla_guest_scalar_fi.h")
endif()
# clang-cl keeps -fasync-exceptions after /EHs-c- (the 'a' bit survives), so the guest flag must be /EHa-s-c-.
option(MCLA_GUEST_NO_EH "Compile guest translation units without C++/async exception handling (/EHa-s-c-)" OFF)
if(MCLA_GUEST_NO_EH)
    list(APPEND _mcla_guest_opts "/EHa-s-c-")
endif()
set(MCLA_GUEST_INLINE_THRESHOLD "" CACHE STRING "LLVM inline threshold for guest TUs (empty = clang default 225)")
if(MCLA_GUEST_INLINE_THRESHOLD)
    list(APPEND _mcla_guest_opts "-clang:-mllvm" "-clang:-inline-threshold=${MCLA_GUEST_INLINE_THRESHOLD}")
endif()
option(MCLA_BCTR_OUTLINE "Guest bctrl: census path outlined into one host call, hot path marked likely" OFF)
if(MCLA_BCTR_OUTLINE)
    target_compile_definitions(mcla PRIVATE MCLA_BCTR_OUTLINE=1)
endif()
set(MCLA_PGO "" CACHE STRING "Guest TU PGO: gen|use|empty")
set(MCLA_PGO_PROFDATA "" CACHE FILEPATH "Merged .profdata for MCLA_PGO=use")
if(MCLA_PGO STREQUAL "gen")
    list(APPEND _mcla_guest_opts "-clang:-fprofile-instr-generate")
    target_compile_definitions(mcla PRIVATE MCLA_PGO_GEN=1)
    file(GLOB _mcla_prof_rt "C:/Program Files/LLVM/lib/clang/*/lib/windows/clang_rt.profile-x86_64.lib")
    target_link_libraries(mcla PRIVATE ${_mcla_prof_rt})
elseif(MCLA_PGO STREQUAL "use" AND MCLA_PGO_PROFDATA)
    list(APPEND _mcla_guest_opts "-clang:-fprofile-instr-use=${MCLA_PGO_PROFDATA}" "-clang:-Wno-profile-instr-unprofiled" "-clang:-Wno-profile-instr-out-of-date" "-clang:-Wno-backend-plugin")
endif()
if(MCLA_STACK_MODE STREQUAL "verify")
    list(APPEND _mcla_guest_opts "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/mcla_stack_fi.h")
    target_compile_definitions(mcla PRIVATE MCLA_STACK_VERIFY=1)
elseif(MCLA_STACK_MODE STREQUAL "raw")
    list(APPEND _mcla_guest_opts "/FI${CMAKE_CURRENT_SOURCE_DIR}/src/mcla_stack_fi.h")
endif()
if(_mcla_guest_opts)
    set(_mcla_guest_srcs ${MCLA_EXPECTED_RECOMP_TUS})
    foreach(_mcla_tu IN LISTS _mcla_overlay_tus)
        list(APPEND _mcla_guest_srcs "${CMAKE_CURRENT_BINARY_DIR}/gen_overlay/ppc_recomp.${_mcla_tu}.cpp")
    endforeach()
    set_property(SOURCE ${_mcla_guest_srcs} APPEND PROPERTY COMPILE_OPTIONS ${_mcla_guest_opts})
endif()
message(STATUS "MCLA guest TU variant ${MCLA_GUEST_OPT}: ${_mcla_guest_opts}")
# Render hot path: full inlining (RelWithDebInfo uses /Ob1, which leaves std::atomic/lambda wrappers as calls; measured in the render-thread RIP sampler).
set_source_files_properties(src/render_thread.cpp src/d3d12_backend.cpp PROPERTIES COMPILE_OPTIONS "/Ob2")
# F-119 follow-up: the boot-thread sampler reports HOST rips, and with no PDB in
# this build they were unnameable (llvm-symbolizer -> '??'), which blocked every
# "where is the main thread parked" question. /MAP is link-time only (no recompile
# flags change) and emits build/mcla.map with symbol addresses, so an RVA from a
# log line resolves to a function offline.
# Lean vs fork is decided here (configure time, single-config Ninja):
#   KEEP_SYMBOLS=ON (mcla-debug): explicit /Zi + /MAP + /DEBUG. The explicit
#     flags make Release+ON equivalent to RelWithDebInfo (fork = Release +
#     symbols); in RelWithDebInfo they are duplicates of CMake's defaults
#     (harmless, keeps the intent visible if CMake defaults drift).
#   KEEP_SYMBOLS=OFF (release-lean): no /MAP (and no added /Zi//DEBUG). PDB
#     follows BUILD_TYPE via CMake defaults (Release has none; RelWithDebInfo
#     intrinsically keeps a PDB -- to get truly lean, use Release, not
#     RelWithDebInfo+OFF). Existing RelWithDebInfo trees keep symbols by default.
if(MCLA_KEEP_SYMBOLS)
    target_compile_options(mcla PRIVATE /Zi)
    target_link_options(mcla PRIVATE /OPT:NOREF /MAP /DEBUG)
else()
    target_link_options(mcla PRIVATE /OPT:NOREF)
endif()
target_compile_definitions(mcla PRIVATE $<$<NOT:$<CONFIG:Debug>>:NDEBUG>)
if(MCLA_KEEP_SYMBOLS)
    message(STATUS "MCLA profile: mcla-debug (O2 + PDB + MAP) -- BUILD_TYPE=${CMAKE_BUILD_TYPE} MCLA_KEEP_SYMBOLS=ON MCLA_DEBUG_USE_O2=${MCLA_DEBUG_USE_O2}")
else()
    message(STATUS "MCLA profile: release-lean (O2, no PDB/MAP) -- BUILD_TYPE=${CMAKE_BUILD_TYPE} MCLA_KEEP_SYMBOLS=OFF MCLA_DEBUG_USE_O2=${MCLA_DEBUG_USE_O2}")
endif()

# ---------------------------------------------------------------------------
# Pre-compiled guest shader cache (docs/SHADER_TRANSLATION_PLAN.md).
#
# tools/xenosrecomp writes build/mcla_shader_cache.h (entry table) and
# build/mcla_shader_cache.bin (DXIL payload). The header is only consumed when
# it exists, so a fresh checkout still configures and builds -- the runtime then
# reports "PRECOMP-SHADER-CACHE absent" instead of failing.
#
# Regenerate with:
#   tools\regen_shader_cache.bat
# (builds tools/xenosrecomp if needed, then recompiles every guest container).
# ---------------------------------------------------------------------------
set(MCLA_SHADER_CACHE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/mcla_shader_cache.h")
if(EXISTS "${MCLA_SHADER_CACHE_HEADER}")
    message(STATUS "pre-compiled shader cache: found ${MCLA_SHADER_CACHE_HEADER}")
    target_include_directories(mcla PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(mcla PRIVATE MCLA_HAVE_PRECOMPILED_SHADERS)
else()
    message(STATUS "pre-compiled shader cache: absent (runtime will report PRECOMP-SHADER-CACHE absent)")
endif()

# Offline validators
# `pipeline_cache.cpp` calls into grc_fvf_decode (BuildGrcFvfLayout /
# HashGrcFvfDeclaration) to build the D3D12 input layout from a FVF declaration, so
# that TU is a hard dependency of every target that compiles the IR set. It was not
# in this list, which is why shader_pipeline_validator and xenos_decode_validator
# stopped LINKING (undefined symbol, not a compile error) when the call was added.
set(RENDERER_IR_TUS
    src/renderer/xenos_microcode.cpp
    src/renderer/xenos_shader_ir.cpp
    src/renderer/shader_translator.cpp
    src/renderer/precompiled_shaders.cpp
    src/renderer/grc_fvf_decode.cpp
    tools/validators/shader_dxc_compile.cpp
    src/renderer/dxc_runtime.cpp
    src/renderer/pipeline_cache.cpp
    src/diag_threads.cpp
)

set(VALIDATOR_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/common
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/validators
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SDL3/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/fmt
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/spdlog/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/toml++/include
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/thirdparty/smol-v/source
    ${DXC_INCLUDE_DIR}
)
set(VALIDATOR_COMPILE_DEFS NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS MCLA_STANDALONE _ALLOW_COMPILER_AND_STL_VERSION_MISMATCH _HAS_CXX23=0)

add_executable(shader_pipeline_validator
    tools/validators/shader_pipeline_validator.cpp ${RENDERER_IR_TUS})
target_include_directories(shader_pipeline_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(shader_pipeline_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})
target_link_libraries(shader_pipeline_validator PRIVATE d3d12.lib dxgi.lib dxguid.lib)

add_executable(xenos_decode_validator
    tools/validators/xenos_decode_validator.cpp ${RENDERER_IR_TUS})
target_include_directories(xenos_decode_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(xenos_decode_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})
target_link_libraries(xenos_decode_validator PRIVATE d3d12.lib dxgi.lib dxguid.lib)

add_executable(phase3_validator
    tools/validators/phase3_validator.cpp ${RENDERER_IR_TUS}
    src/renderer/vertex_decode.cpp src/renderer/grc_fvf_decode.cpp src/renderer/resource_cache.cpp src/renderer/texture_decode.cpp)
target_include_directories(phase3_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(phase3_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})
target_link_libraries(phase3_validator PRIVATE d3d12.lib dxgi.lib dxguid.lib)

add_executable(texture_decode_test
    tools/validators/texture_decode_test.cpp
    src/renderer/texture_decode.cpp src/renderer/resource_cache.cpp)
target_include_directories(texture_decode_test PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(texture_decode_test PRIVATE ${VALIDATOR_COMPILE_DEFS})

add_executable(p0_audit_test tools/validators/p0_audit_test.cpp)
target_include_directories(p0_audit_test PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(p0_audit_test PRIVATE ${VALIDATOR_COMPILE_DEFS})
add_custom_target(check_p0_audit DEPENDS p0_audit_test
    COMMAND $<TARGET_FILE:p0_audit_test>
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMENT "P0-02 observation-only audit classifiers and fixtures")

add_executable(race_course_test tools/validators/race_course_test.cpp src/race/race_course.cpp)
target_include_directories(race_course_test PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(race_course_test PRIVATE ${VALIDATOR_COMPILE_DEFS})
add_custom_target(check_race_course DEPENDS race_course_test
    COMMAND $<TARGET_FILE:race_course_test>
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMENT "Race course swept-gate fixtures and course file roundtrip")

add_executable(capture_dump_validator
    tools/validators/capture_dump_validator.cpp src/frame_trace.cpp src/frame_trace.h
    src/renderer/vertex_decode.cpp)
target_include_directories(capture_dump_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(capture_dump_validator PRIVATE
    ${VALIDATOR_COMPILE_DEFS}
    FMT_HEADER_ONLY=1 SPDLOG_FMT_EXTERNAL SPDLOG_FWRITE_UNLOCKED)
# frame_trace.cpp -> logging.h uses try/catch (see phase0 note re bare -MT).
target_compile_options(capture_dump_validator PRIVATE /GS- /EHa)
target_link_libraries(capture_dump_validator PRIVATE
    fmt::fmt spdlog::spdlog_header_only)

add_executable(xtr_dump_validator tools/validators/xtr_dump_validator.cpp)
target_include_directories(xtr_dump_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(xtr_dump_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})

# Build-artifact check for the Path A host XMem/raw-LZX decoder (src/xmem_lzx.h).
# Decodes the 4 UI .xsf straight out of the RPF and byte-compares against
# build/xmem_golden/*.bin (written by tools/xmem_decode.py). Deliberately NOT part
# of mcla.exe and NOT a soak dependency - it never touches the guest VM, so a
# byte-exactness regression fails here at build time instead of surfacing as a
# silently corrupt container in a boot log. Run: ninja -C build check_xmem_lzx
add_executable(xmem_lzx_test tools/xmem_lzx_test.cpp)
target_compile_definitions(xmem_lzx_test PRIVATE
    ${VALIDATOR_COMPILE_DEFS}
    MCLA_XMEM_ARCHIVE="${CMAKE_BINARY_DIR}/game_data/xarchive_cache.rpf"
    MCLA_XMEM_GOLDEN_DIR="${CMAKE_BINARY_DIR}/xmem_golden")

add_custom_target(check_xmem_lzx DEPENDS xmem_lzx_test
    COMMAND $<TARGET_FILE:xmem_lzx_test>
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Path A host LZX byte-exactness vs build/xmem_golden")

# Compare a manually generated scratch tree with the production guest sources.
# ninja -C build check_regen_repro, or cmake -DMCLA_REGEN_NEW_DIR=<dir>
# -P build/check_regen_repro.cmake after the build tree has been configured.
set(MCLA_REGEN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/xr_baseline" CACHE PATH
    "Scratch XenonRecomp output for the check_regen_repro target")

set(_mcla_regen_script [==[cmake_minimum_required(VERSION 3.25)
if(NOT DEFINED MCLA_REGEN_NEW_DIR OR MCLA_REGEN_NEW_DIR STREQUAL "")
    message(FATAL_ERROR "Pass the scratch directory as -DMCLA_REGEN_NEW_DIR=<dir>")
endif()
if(NOT DEFINED MCLA_REGEN_REF_DIR OR MCLA_REGEN_REF_DIR STREQUAL "")
    set(MCLA_REGEN_REF_DIR "@MCLA_RECOMP_DIR@")
endif()
execute_process(
    COMMAND "@Python3_EXECUTABLE@" "@CMAKE_CURRENT_SOURCE_DIR@/tools/check_regen_repro.py"
        --reference "${MCLA_REGEN_REF_DIR}" --regen "${MCLA_REGEN_NEW_DIR}"
        --tu-count @MCLA_EXPECTED_TU_COUNT@
    COMMAND_ERROR_IS_FATAL ANY)
]==])
foreach(_mcla_regen_arg IN ITEMS MCLA_RECOMP_DIR Python3_EXECUTABLE CMAKE_CURRENT_SOURCE_DIR MCLA_EXPECTED_TU_COUNT)
    string(REPLACE "@${_mcla_regen_arg}@" "${${_mcla_regen_arg}}" _mcla_regen_script "${_mcla_regen_script}")
endforeach()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/check_regen_repro.cmake" "${_mcla_regen_script}")

add_custom_target(check_regen_repro
    COMMAND "${CMAKE_COMMAND}" "-DMCLA_REGEN_NEW_DIR=${MCLA_REGEN_OUTPUT_DIR}"
        -P "${CMAKE_CURRENT_BINARY_DIR}/check_regen_repro.cmake"
    VERBATIM
    COMMENT "Verify scratch XenonRecomp output against production")

add_executable(backend_validator
    tools/validators/backend_validator.cpp
    src/renderer/vertex_decode.cpp src/renderer/resource_cache.cpp src/renderer/texture_decode.cpp)
target_include_directories(backend_validator PRIVATE ${VALIDATOR_INCLUDE_DIRS})
target_compile_definitions(backend_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})
target_link_libraries(backend_validator PRIVATE d3d12.lib dxgi.lib dxguid.lib)

# External asset-import proof: links the REAL src/d3d12_backend.cpp (not a replica of
# its calls the way backend_validator section 9 is) so CreateDecodedTexture finally has
# a producer. Deliberately not part of mcla.exe - it opens its own window, presents to
# it, and cannot affect the boot path or any CP-DRAW/DRAW_INDEXED counter.
add_executable(texture_import_validator
    tools/validators/texture_import_validator.cpp
    tools/validators/texture_import_stubs.cpp
    src/d3d12_backend.cpp
    src/guest_memory.cpp
    src/renderer/mod_textures.cpp
    ${RENDERER_IR_TUS}
    src/renderer/vertex_decode.cpp
    src/renderer/grc_fvf_decode.cpp
    src/renderer/resource_cache.cpp
    src/renderer/texture_decode.cpp)
# The validator includes a GENERATED header (texture_quad_shaders_gen.h), which is
# produced by tools/validators/gen_texture_quad_shaders.py and is not committed.
# Without this rule the target fails at compile time on a fresh checkout; with it,
# ninja regenerates it first. DXC comes from the vendored .research tree, the same
# binary the generator itself hard-codes.
set(TEXTURE_QUAD_SHADERS_GEN "${CMAKE_CURRENT_SOURCE_DIR}/tools/validators/texture_quad_shaders_gen.h")
set(TEXTURE_QUAD_DXC "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/thirdparty/dxc-bin/bin/x64/dxc.exe")
# The project does not call find_package(Python). Resolve one interpreter here so
# the rule works without adding a configure-time requirement to every target.
find_program(MCLA_PYTHON NAMES python python3 py)
if(NOT MCLA_PYTHON)
    message(WARNING "no python interpreter found: texture_import_validator will fail to build "
                    "(it needs the generated tools/validators/texture_quad_shaders_gen.h)")
endif()
add_custom_command(
    OUTPUT "${TEXTURE_QUAD_SHADERS_GEN}"
    COMMAND "${CMAKE_COMMAND}" -E env "PATH=${CMAKE_CURRENT_SOURCE_DIR}/.research/XenosRecomp/thirdparty/dxc-bin/bin/x64;$ENV{PATH}"
            "${MCLA_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/validators/gen_texture_quad_shaders.py"
    DEPENDS tools/validators/gen_texture_quad_shaders.py
            tools/validators/shaders/texture_quad_vs.hlsl
            tools/validators/shaders/texture_quad_ps.hlsl
    COMMENT "Generating texture_quad_shaders_gen.h (vendored DXC)"
    VERBATIM)
add_custom_target(texture_quad_shaders_gen DEPENDS "${TEXTURE_QUAD_SHADERS_GEN}")
add_dependencies(texture_import_validator texture_quad_shaders_gen)
target_include_directories(texture_import_validator PRIVATE
    ${VALIDATOR_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/XenonUtils"
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty")
target_compile_definitions(texture_import_validator PRIVATE
    ${VALIDATOR_COMPILE_DEFS}
    FMT_HEADER_ONLY=1 SPDLOG_FMT_EXTERNAL SPDLOG_FWRITE_UNLOCKED)
# src/common/logging.h uses try/catch and the default flag set is bare -MT (same
# reason capture_dump_validator carries this - see the phase0 note there).
target_compile_options(texture_import_validator PRIVATE /GS- /EHa)
target_link_libraries(texture_import_validator PRIVATE
    d3d12.lib dxgi.lib dxguid.lib user32.lib gdi32.lib windowscodecs.lib
    fmt::fmt spdlog::spdlog_header_only)

add_executable(phase0_validator
    tools/validators/phase0_validator.cpp
    src/kernel/memory.cpp
    src/kernel/heap.cpp
    src/kernel/o1heap.c
    src/kernel/xdm.cpp
    src/kernel/guest_thread.cpp
    src/diag_threads.cpp
    src/kernel/function.h
    src/kernel/kernel_objects.h
    src/kernel/xbox.h)
target_include_directories(phase0_validator PRIVATE
    ${VALIDATOR_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel
    ${CMAKE_CURRENT_SOURCE_DIR}/generated/ppc_xenon
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/UnleashedRecomp/tools/XenonRecomp/XenonUtils"
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/UnleashedRecomp/UnleashedRecomp"
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/XenonUtils"
    ${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/tiny-AES-c"
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/TinySHA1"
    "${CMAKE_CURRENT_SOURCE_DIR}/.research/XenonRecomp/thirdparty/libmspack/libmspack/mspack")
target_compile_definitions(phase0_validator PRIVATE ${VALIDATOR_COMPILE_DEFS})
# heap.cpp -> logging.h uses try/catch; needs async EH like mcla itself.
# NOTE: keep the /GS- first: this toolchain emits a bare -MT that swallows
# the next token as its depfile target (mcla's /GS- absorbs it, sparing /EHa).
target_compile_options(phase0_validator PRIVATE /GS- /EHa)
target_link_libraries(phase0_validator PRIVATE fmt::fmt spdlog::spdlog_header_only dbghelp.lib synchronization.lib)

