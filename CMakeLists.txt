# rally - ReXGlue Recompiled Project (SEGA Rally Online Arcade, XBLA)
#
# SDK boilerplate (SDK discovery, generated sources, rexglue_setup_target) lives
# in generated/rexglue.cmake, which `rexglue codegen` emits. Run scripts/regen.sh
# to (re)generate it together with the recompiled sources under generated/.
#
# Same shape as daytona_recomp's CMakeLists.txt, without that port's native
# renderer: this one draws through the SDK's emulated GPU (rexgpu-xenos) for now.

cmake_minimum_required(VERSION 3.25)
# 0.0.x: scaffold. The game on the SDK's emulated renderer, kept as a reference
# for a native renderer. Nothing is released from this line.
project(rally VERSION 0.0.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# SDK resolution: default to the pinned submodule when REXSDK_DIR isn't set
# (the presets pass $env{REXSDK_DIR}, which lands here as "" when unset).
# Point REXSDK_DIR elsewhere to build against a live SDK checkout instead.
if(NOT REXSDK_DIR AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk/CMakeLists.txt")
    set(REXSDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/rexglue-sdk"
        CACHE PATH "Path to rexglue-sdk source tree" FORCE)
endif()

# Keep the build machine's directory names out of the binaries. Assertions, log
# calls and debug info record source paths; map the tree's root to "." so they
# read "./src/main.cpp" rather than the full path of whoever built it. This has
# to come before the SDK is added below, so that its targets get the flag too.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set(_path_maps "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.")
    cmake_path(IS_PREFIX CMAKE_SOURCE_DIR "${REXSDK_DIR}" NORMALIZE _sdk_in_tree)
    if(REXSDK_DIR AND NOT _sdk_in_tree)
        list(APPEND _path_maps "-ffile-prefix-map=${REXSDK_DIR}=./rexglue-sdk")
    endif()
    foreach(_map IN LISTS _path_maps)
        if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            set(_map "/clang:${_map}")  # clang-cl spelling
        endif()
        add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:${_map}>")
    endforeach()
endif()

# One exe, no DLLs (Windows): the SDK's runtime and the GPU plugin are built as
# static libraries and linked WHOLE into rally.exe, with the static C runtime
# (/MT) and Tracy off. All of this has to be decided before the SDK is added
# (generated/rexglue.cmake). Turn the option off for rally.exe + rexruntime.dll
# + rexgpu-xenos.dll with the DLL C runtime. Same switch and shape as
# daytona_recomp's DAYTONA_STATIC_RUNTIME. Linux keeps the shared libraries.
if(WIN32)
    option(RALLY_STATIC_RUNTIME "Link the SDK runtime and GPU plugin statically into rally.exe (one exe, no DLLs)" ON)
else()
    set(RALLY_STATIC_RUNTIME OFF)
endif()
if(RALLY_STATIC_RUNTIME)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    set(REXGLUE_STATIC_RUNTIME ON CACHE BOOL "Static SDK runtime (see RALLY_STATIC_RUNTIME)" FORCE)
    set(REXGLUE_ENABLE_TRACY OFF CACHE BOOL "Tracy off: it would be a separate DLL" FORCE)
else()
    set(REXGLUE_STATIC_RUNTIME OFF CACHE BOOL "Static SDK runtime (see RALLY_STATIC_RUNTIME)" FORCE)
endif()

# generated/ is derived and gitignored, so a fresh clone configures against a
# tree that does not have it yet. Name the command instead of failing on the
# include below.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/rexglue.cmake")
    message(FATAL_ERROR
        "generated/rexglue.cmake not found -- the recompiled sources have not "
        "been generated yet.\n"
        "  Run:  scripts/regen.sh\n"
        "(it needs the rexglue CLI built from thirdparty/rexglue-sdk; see BUILDING.md)")
endif()

include(generated/rexglue.cmake)

# Hand-written host sources (the SDK app main + recompiled guest code are added
# by rexglue_setup_target below).
set(RALLY_SOURCES
    src/main.cpp
    # RL_TRACE_D3D9=1 / RL_DUMP_SHADERS=1: counts the game's D3D9 calls and
    # collects the shaders it creates (pass-through hooks, off by default).
    src/rl_d3d9_trace.cpp
    # RL_DUMP_FRAME=<n>: the per-draw state record the native renderer will be
    # built on, written out for one frame (rl_frames/frame_<n>.txt).
    src/rl_shadow.cpp
    # The native renderer (the default, --gpu_plugin=plume); see
    # docs/NOTES_native_renderer_plan.md.
    src/rl_imgui_blobs.cpp
    src/rl_plume.cpp
    src/rl_settings.cpp
    src/rl_settings_rows.cpp
    src/rl_shader_build.cpp
    src/rl_frame_rate.cpp
    src/rl_aspect.cpp
    src/rl_profile.cpp
    src/rl_guest_mem.cpp
    # Sound that goes on in silence when no playback device opens (RL_NOAUDIO=1:
    # silent from the start).
    src/rl_null_audio.cpp
    # RL_PACING_LOG=1: the sleeps and timers the game asks for, and what it gets.
    src/rl_timing_probe.cpp
    # RL_TEST_PAUSE=<start s>,<length s>: the game paused for a while (a trial
    # of the pause hook the shared options menu needs).
    src/rl_pause.cpp
    # RL_AUTOPILOT_SCRIPT="25:Start 30:A ...": scripted pad presses for an
    # unattended test run (off by default).
    src/rl_autopilot.cpp
    # --prepare: unpacks the player's XBLA package (extract_game.py's reader, in
    # C++), as daytona_recomp's dt_prepare.
    src/rl_prepare.cpp
    # The set-up window (daytona_recomp's): first-run install of the player's
    # own game files, inside rally.exe. Shown when the game data root holds no
    # default.xex.
    src/launcher/file_picker.cpp
    src/launcher/game_source.cpp
    src/launcher/launcher_dialog.cpp
    src/launcher/tar_extract.cpp
)

set(RALLY_MANIFEST_ABS "${CMAKE_CURRENT_SOURCE_DIR}/src/rally.manifest")
# The exe's icon: src/rally.ico when it is there (made from the game's
# gameicon.PNG by scripts/make_icon.ps1; see src/rally.rc.in).
# The absolute path goes into the generated .rc so the resource compiler finds
# it whatever its working folder. Reconfigure after adding or removing the file.
set(RALLY_ICON_ABS "${CMAKE_CURRENT_SOURCE_DIR}/src/rally.ico")
if(EXISTS "${RALLY_ICON_ABS}")
    set(RALLY_ICON_LINE "1 ICON \"${RALLY_ICON_ABS}\"")
    message(STATUS "rally: icon ${RALLY_ICON_ABS}")
else()
    set(RALLY_ICON_LINE "// no icon: src/rally.ico is not there")
endif()
if(WIN32)
    enable_language(RC)
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/src/rally.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/rally.rc"
        @ONLY)
    add_executable(rally WIN32 ${RALLY_SOURCES} "${CMAKE_CURRENT_BINARY_DIR}/rally.rc"
        "${RALLY_MANIFEST_ABS}")
else()
    add_executable(rally ${RALLY_SOURCES})
endif()

# plume: the graphics layer the native renderer draws through (D3D12, Vulkan,
# Metal). A submodule with its own dependencies; the same fork and commit as
# daytona_recomp's.
set(PLUME_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(thirdparty/plume EXCLUDE_FROM_ALL)

# smol-v: the SPIR-V decompressor (two files, MIT / public domain). XenosRecomp
# writes its SPIR-V smol-v encoded, so the Vulkan path needs it.
add_library(smolv STATIC thirdparty/smol-v/source/smolv.cpp)
target_include_directories(smolv PUBLIC thirdparty/smol-v/source)

# The native renderer's GPU plugin (--gpu_plugin=plume): keeps the game running
# with no emulated GPU (vblank, the register window, the command ring) and draws
# nothing. A library of its own, as the emulated plugin is.
if(RALLY_STATIC_RUNTIME)
    add_library(rexgpu-plume STATIC src/gpu_plume/plugin.cpp)
else()
    add_library(rexgpu-plume SHARED src/gpu_plume/plugin.cpp)
endif()
set_target_properties(rexgpu-plume PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_link_libraries(rexgpu-plume PRIVATE rexruntime)

# The native renderer (plume) is the default; the emulated one (--gpu_plugin=xenos)
# stays in as the reference it is checked against.
rexglue_setup_target(rally GPU_PLUGINS xenos plume)

# The native renderer's own libraries.
target_link_libraries(rally PRIVATE plume smolv)

# XenosRecomp's shader translator (MIT, thirdparty/xenosrecomp/README.md), built
# in so the game's shaders can be translated on the player's machine
# (src/rl_shader_build.cpp). Its sources expect a precompiled header.
add_library(xenosrecomp STATIC thirdparty/xenosrecomp/shader_recompiler.cpp)
target_include_directories(xenosrecomp PUBLIC thirdparty/xenosrecomp)
target_precompile_headers(xenosrecomp PRIVATE thirdparty/xenosrecomp/pch.h)
target_link_libraries(xenosrecomp PUBLIC fmt::fmt)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(xenosrecomp PRIVATE -Wno-switch -Wno-unused-variable -Wno-null-arithmetic -fms-extensions)
endif()
# The text every translated shader starts with, as a string for the game.
file(READ thirdparty/xenosrecomp/shader_common.h RL_SHADER_COMMON_TEXT)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/rl_shader_common_text.inc"
     CONTENT "R\"RLSC(${RL_SHADER_COMMON_TEXT})RLSC\"\n" @ONLY)
# dxcapi.h: the shader compiler's interface. The library itself (dxcompiler.dll
# with dxil.dll) is loaded at run time from beside the executable if it is there.
target_include_directories(rally PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated" thirdparty/dxc/inc)
target_link_libraries(rally PRIVATE xenosrecomp)
if(UNIX AND NOT APPLE)
    # plume's Vulkan backend calls into X11 without declaring it.
    find_package(X11 REQUIRED)
    target_link_libraries(rally PRIVATE X11::X11)
    # SDL3's headers, for finding the SDK's window (src/rl_plume.cpp) and the
    # display's rate. Stated here rather than taken through the SDK's targets.
    if(TARGET SDL3::SDL3)
        target_link_libraries(rally PRIVATE SDL3::SDL3)
    endif()
    # The shader compiler is loaded with dlopen (src/rl_shader_build.cpp).
    target_link_libraries(rally PRIVATE ${CMAKE_DL_LIBS})
endif()
if(RALLY_STATIC_RUNTIME)
    target_link_libraries(rally PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,rexruntime>")
endif()

if(UNIX AND NOT APPLE)
    foreach(_lib rexruntime rexgpu-xenos rexgpu-plume)
        if(TARGET ${_lib})
            set_target_properties(${_lib} PROPERTIES
                BUILD_WITH_INSTALL_RPATH ON
                INSTALL_RPATH "$ORIGIN"
                INSTALL_RPATH_USE_LINK_PATH OFF)
        endif()
    endforeach()
endif()

# Passed unquoted and stringized in the source: the clang++ (GNU) driver strips
# the quotes of a quoted definition.
target_compile_definitions(rally PRIVATE RALLY_VERSION=${PROJECT_VERSION})

# The executable the recompiled code was made from, by its SHA-1: the set-up
# window and --prepare install only that one (any other default.xex would run
# the wrong code and crash somewhere later). A hash, never the file; a tree
# configured without assets/default.xex gets no check.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/default.xex")
    file(SHA1 "${CMAKE_CURRENT_SOURCE_DIR}/assets/default.xex" RALLY_XEX_SHA1)
    target_compile_definitions(rally PRIVATE RALLY_XEX_SHA1="${RALLY_XEX_SHA1}")
    message(STATUS "rally: the set-up window accepts default.xex ${RALLY_XEX_SHA1}")
endif()

target_include_directories(rally PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

# A link map beside the executable (rally.map): with no debug information in a
# release build, it is how a crash address is turned into a function name.
if(WIN32)
    target_link_options(rally PRIVATE "LINKER:/MAP")
endif()

# What the recompiled PowerPC code needs to mean the same thing on the host.
target_compile_options(rally PRIVATE
    -fno-strict-aliasing
    -ffp-model=strict
    -fno-char8_t
)
