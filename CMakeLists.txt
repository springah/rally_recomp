# rally - ReXGlue Recompiled Project (SEGA Rally Online Arcade, XBLA)
#
# SDK boilerplate (SDK discovery, generated sources, rexglue_setup_target) lives
# in generated/rexglue.cmake, which `rexglue codegen` emits. Run scripts/regen.sh
# to (re)generate it together with the recompiled sources under generated/.
#
# Same shape as daytona_recomp's CMakeLists.txt.

cmake_minimum_required(VERSION 3.25)
# The number of the next release, or of the last one (RELEASING.md).
project(rally VERSION 0.1.5 LANGUAGES C CXX)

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
# + rexgpu-plume.dll with the DLL C runtime. Same switch and shape as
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
    src/rl_plume_surface.cpp
    src/rl_settings.cpp
    src/rl_shader_build.cpp
    src/rl_frame_rate.cpp
    src/rl_aspect.cpp
    src/rl_hud.cpp
    # The true count for the game's own brightness measurement.
    src/rl_brightness.cpp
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
    src/rl_wheel.cpp
    # The pad's left stick as steering: dead zone, speed ([Controller] in rally.ini).
    src/rl_stick.cpp
    src/rl_commit.cpp
    # A file of the game that is missing or damaged: said before the start, not a crash.
    src/rl_game_files.cpp
    # --prepare: unpacks the player's XBLA package (extract_game.py's reader, in
    # C++), as daytona_recomp's dt_prepare.
    src/rl_prepare.cpp
    # Where everything the game writes goes: --data_root, a launcher's variable, or neither.
    src/rl_data_folder.cpp
    # The first thing a start does: no path of 260 bytes or more reaches the graphics driver.
    src/rl_exe_path.cpp
    # A PC without Direct3D 12: a sentence and an exit code, not a crash.
    src/rl_delay_load.cpp
    # The set-up window (daytona_recomp's): first-run install of the player's
    # own game files, inside rally.exe. Shown when the game data root holds no
    # default.xex.
    src/launcher/file_picker.cpp
    src/launcher/game_source.cpp
    src/launcher/launcher_dialog.cpp
    src/launcher/launcher_update_page.cpp
    src/launcher/tar_extract.cpp
    # The update check: the updater shared with the sibling ports (keep the
    # copies identical) and this port's side of it.
    src/update/self_update.cpp
    src/rl_updates.cpp
    # The game's achievements under the native renderer: the list as data, the
    # "unlocked" notice, the answer to the game's own menu entry.
    src/rl_achievements.cpp
    src/rl_menu.cpp
    src/rl_menu_keys.cpp
    src/rl_menu_wheel.cpp
    src/rl_menu_settings.cpp
    # [Display] startup_hint: the keys worth knowing, for the first ten seconds.
    src/rl_start_hint.cpp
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

# The native renderer (plume) draws the game. The SDK's emulated GPU
# (--gpu_plugin=xenos) is the reference it is checked against, and only in a build
# made for that: -DRALLY_EMULATED_GPU=ON. Without it the emulated GPU is neither built
# nor linked. scripts/stage_release.ps1 refuses a build that has it.
option(RALLY_EMULATED_GPU "Build the SDK's emulated GPU in too, for --gpu_plugin=xenos (developers only, never for a release)" OFF)
if(RALLY_EMULATED_GPU)
    rexglue_setup_target(rally GPU_PLUGINS xenos plume)
    # The SDK's own settings screen, which only the emulated renderer shows.
    target_sources(rally PRIVATE src/rl_settings_rows.cpp)
    # These two files only: a definition for the whole target would compile the game's code again.
    set_property(SOURCE src/main.cpp src/rl_settings.cpp APPEND PROPERTY COMPILE_DEFINITIONS RALLY_EMULATED_GPU)
    message(STATUS "rally: RALLY_EMULATED_GPU is on: not for a release")
else()
    rexglue_setup_target(rally GPU_PLUGINS plume)
    # The SDK has it as a target all the same: a build of everything passes it by.
    set_target_properties(rexgpu-xenos PROPERTIES EXCLUDE_FROM_ALL ON)
endif()
# The SDK's rex_app.cpp puts up a message box when a launch fails. Through
# ShowOrLogMessageBox (src/main.cpp) an unattended run gets it in its log instead
# (RECOMP_NO_BOXES).
set_source_files_properties("${REXGLUE_SHARE_DIR}/rex_app.cpp" PROPERTIES
    COMPILE_DEFINITIONS "ShowSimpleMessageBox=ShowOrLogMessageBox")

# ports_menu: the in-game settings menu shared by the recomp ports (Dear ImGui
# only, names no game), and its second part for games on this SDK
# (ports_menu_rexglue), built because the SDK's target is named here. It takes the
# include folders of the ImGui the SDK builds and links none of its own: the one
# in rexruntime is the only one.
set(RALLY_PORTS_MENU_DIR "${CMAKE_SOURCE_DIR}/thirdparty/ports_menu" CACHE PATH "Path to the ports_menu source tree")
if(NOT EXISTS "${RALLY_PORTS_MENU_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "The ports_menu library is not in ${RALLY_PORTS_MENU_DIR}.\n"
        "  It is a submodule: git submodule update --init --recursive\n"
        "  (or configure with -DRALLY_PORTS_MENU_DIR=<another checkout of it>)")
endif()
set(PMENU_IMGUI_TARGET imgui CACHE STRING "The SDK's Dear ImGui" FORCE)
set(PMENU_BUILD_TESTHOST OFF CACHE BOOL "" FORCE)
set(PMENU_REXGLUE_TARGETS rex::runtime CACHE STRING "The SDK" FORCE)
set(PMENU_REXGLUE_WHEEL ON CACHE BOOL "" FORCE)   # the steering wheel pages
set(PMENU_REXGLUE_SETUP ON CACHE BOOL "" FORCE)   # the set-up window
add_subdirectory("${RALLY_PORTS_MENU_DIR}" "${CMAKE_BINARY_DIR}/ports_menu" EXCLUDE_FROM_ALL)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    # As for the other sources (see the path maps above), for a copy outside this tree.
    set(_menu_map "-ffile-prefix-map=${RALLY_PORTS_MENU_DIR}=./ports_menu")
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        set(_menu_map "/clang:${_menu_map}")
    endif()
    foreach(_part ports_menu ports_menu_rexglue)
        target_compile_options(${_part} PRIVATE "${_menu_map}")
    endforeach()
endif()

# The native renderer's own libraries, and the menu.
target_link_libraries(rally PRIVATE plume smolv ports_menu_rexglue ports_menu)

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
# dxcapi.h: the shader compiler's interface. The library itself (dxcompiler.dll, an older
# one with dxil.dll) is loaded at run time from beside the executable if it is there.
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
# -DRALLY_TEST_VERSION=9.9.9: a build that calls itself that, the "newer release" of scripts/update_check.py.
if(RALLY_TEST_VERSION)
    target_compile_definitions(rally PRIVATE RALLY_VERSION=${RALLY_TEST_VERSION})
else()
    target_compile_definitions(rally PRIVATE RALLY_VERSION=${PROJECT_VERSION})
endif()

# The commit the program is built from, looked up at every build: scripts/stage_release.ps1
# refuses a program that was not built from the commit it stages.
set(RALLY_COMMIT_DIR "${CMAKE_BINARY_DIR}/rally_commit")
add_custom_target(rally_commit
    COMMAND "${CMAKE_COMMAND}" "-DROOT=${CMAKE_CURRENT_SOURCE_DIR}" "-DOUT=${RALLY_COMMIT_DIR}/rally_commit_id.h"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/write_commit.cmake"
    BYPRODUCTS "${RALLY_COMMIT_DIR}/rally_commit_id.h"
    COMMENT "Looking up the commit" VERBATIM)
add_dependencies(rally rally_commit)
target_include_directories(rally PRIVATE "${RALLY_COMMIT_DIR}")

# For the scripted checks only: the switches that put a function of their own in front
# of the system's (src/rl_plume_surface.cpp). Never in a release: a virus scanner may
# take offence at such code, whether it runs or not. scripts/stage_release.ps1 refuses it.
option(RECOMP_TEST_HOOKS "Build the test switches that replace system functions (never for a release)" OFF)
if(RECOMP_TEST_HOOKS)
    set_source_files_properties(src/rl_plume.cpp src/rl_plume_surface.cpp PROPERTIES
        COMPILE_DEFINITIONS RECOMP_TEST_HOOKS)
    message(STATUS "rally: RECOMP_TEST_HOOKS is on: not for a release")
endif()

# The executable the recompiled code was made from, by its SHA-1: the program accepts only that one from the player (any
# other default.xex would run the wrong code and crash somewhere later). The hash is in the source, so a tree without
# assets/default.xex has the check too. Where the file is there, it must be that one.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/src/rl_game_files.h" RALLY_XEX_SHA1 REGEX "^inline constexpr char kGameSha1")
string(REGEX REPLACE ".*\"([0-9a-f]+)\".*" "\\1" RALLY_XEX_SHA1 "${RALLY_XEX_SHA1}")
if(NOT RALLY_XEX_SHA1 MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "rally: no kGameSha1 found in src/rl_game_files.h")
endif()
message(STATUS "rally: the program accepts default.xex ${RALLY_XEX_SHA1}")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/assets/default.xex")
    # Exchanged later, the next build configures again and so compares again. This goes by the file's date: a copy that
    # keeps an older date is not noticed.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/default.xex")
    file(SHA1 "${CMAKE_CURRENT_SOURCE_DIR}/assets/default.xex" RALLY_ASSETS_SHA1)
    if(NOT RALLY_ASSETS_SHA1 STREQUAL RALLY_XEX_SHA1)
        message(FATAL_ERROR "rally: assets/default.xex is another version of the game, or damaged (SHA-1 "
            "${RALLY_ASSETS_SHA1}). This port is made for ${RALLY_XEX_SHA1} only.")
    endif()
endif()

target_include_directories(rally PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
# src/update/self_update.cpp on Windows: WinHTTP for the download, BCrypt for its
# SHA-256 and the shell to open a page.
if(WIN32)
    # version: which release dxcompiler.dll is of (src/rl_shader_build.cpp).
    target_link_libraries(rally PRIVATE winhttp bcrypt shell32 version)
    # Loaded at their first use, not with the program: a graphics driver has crashed the PC in a program with a very long
    # path, and src/rl_exe_path.cpp has to be able to end such a start before anything of the graphics is loaded.
    target_link_libraries(rally PRIVATE d3d12 dxgi delayimp)
    target_link_options(rally PRIVATE "LINKER:/DELAYLOAD:d3d12.dll" "LINKER:/DELAYLOAD:dxgi.dll")
endif()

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
