cmake_minimum_required(VERSION 3.25)
project(red_two LANGUAGES C CXX)
if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(R2_DEFS _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
# R2_FAST_MEM: shorter guest memory accesses in the generated code (src/runtime/ctx.h): guest
# memory at a fixed address built into the code (start fails if it cannot be reserved there)
# and a VM page lookup of host-minus-guest deltas. Same game behavior; changes every generated file.
option(R2_FAST_MEM "faster guest memory access (fixed guest base, delta VM TLB)" ON)
# R2_NO_STORE_WATCH: guest stores skip the g_watch test; R2_WATCH, R2_WATCH_VALUE and
# R2_WATCH_PTR then report DMA/HLE writes only (a debugging aid lost; game behavior the same).
option(R2_NO_STORE_WATCH "guest stores do not test R2_WATCH (debug aid off)" ON)
if(R2_FAST_MEM)
    list(APPEND R2_DEFS R2_FAST_MEM=1)
endif()
if(R2_NO_STORE_WATCH)
    list(APPEND R2_DEFS R2_NO_STORE_WATCH=1)
endif()
# R2_VM_TEST_TWICE (test only, the host-MMU gain probe): every guest access does its VM range
# test and TLB load a second time, result discarded (src/runtime/ctx.h). Same game behavior; the
# slowdown against a normal build bounds what a host-MMU build could gain. Needs R2_FAST_MEM.
option(R2_VM_TEST_TWICE "test only: guest accesses test the VM twice (host-MMU gain probe)" OFF)
if(R2_VM_TEST_TWICE)
    if(NOT R2_FAST_MEM)
        message(FATAL_ERROR "R2_VM_TEST_TWICE needs R2_FAST_MEM=ON")
    endif()
    list(APPEND R2_DEFS R2_VM_TEST_TWICE=1)
endif()
# R2_FLAT_CALLS: indirect calls (bctrl/blrl) index the two main code ranges inline at each call
# site, the region walk only for the rest (src/runtime/ctx.h, cpu.cpp). Same game behavior;
# changes every generated file. Built in, R2_FLAT_CALLS=0 at run time turns it off and
# R2_FLAT_CALLS_CHECK=1 compares the two lookups on every call (logged).
option(R2_FLAT_CALLS "indirect calls: inline direct index of the main code ranges" ON)
if(R2_FLAT_CALLS)
    list(APPEND R2_DEFS R2_FLAT_CALLS=1)
endif()
# CMake's RelWithDebInfo for MSVC-style compilers inlines only functions marked inline (/Ob1):
# the bridge's small helpers (vertexSize, isPalette, cmdLength, ...) and Aurora's stayed calls
# on paths taken for every draw. Full inlining, as in Release.
string(REPLACE "/Ob1" "/Ob2" CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO}")
string(REPLACE "/Ob1" "/Ob2" CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")

# --- Aurora (renderer, window, input): extern/aurora, MIT ---------------------------------
# The game's own SDK code runs recompiled, so only Aurora's renderer and platform layer are
# used: no DVD (we read the disc), no THP, no memory card (EXI is ours).
set(AURORA_ENABLE_DVD OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_THP OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_CARD OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_RMLUI OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/aurora EXCLUDE_FROM_ALL)

# The game this build is for, by disc ID: GLRE64 (Star Wars: Rebel Strike, USA, the default),
# the European discs GLRP64 (Europe), GLRF64 (France), GLRD64 (Germany), or GWXJ13 (Japan). Red Three plays Rebel
# Strike only; Rogue Leader (GSWE64) is Red Two's. Each release is its own executable: R2_GAME
# picks the config the code is generated with (config/<ID>/), the addresses and generated
# function names the runtime uses (src/runtime/game_addr.h, game_fns.h: one column per release)
# and the disc it accepts. France and Germany carry Europe's main.dol byte for byte, so they build
# from config/GLRP64 and Europe's columns, with their own disc ID (disc check, save file
# <ID>_A.raw, messages). Japan (GWXJ13) builds from config/GWXJ13 and its own columns; it is
# NTSC software like the USA disc (no PAL boot, no language setting: its text comes from the disc).
set(R2_GAME "GLRE64" CACHE STRING "disc ID of the release to build: GLRE64 (USA), GLRP64 (Europe), GLRF64 (France), GLRD64 (Germany), GWXJ13 (Japan)")
set(R2_GAME_RELEASES GLRE64 GLRP64 GLRF64 GLRD64 GWXJ13)
set_property(CACHE R2_GAME PROPERTY STRINGS ${R2_GAME_RELEASES})
list(FIND R2_GAME_RELEASES "${R2_GAME}" _r2_game_known)
if(_r2_game_known EQUAL -1)
    message(FATAL_ERROR "R2_GAME=${R2_GAME}: Red Three builds Rebel Strike only (R2_GAME=GLRE64, GLRP64, GLRF64, GLRD64 or GWXJ13). "
        "For Rogue Leader (GSWE64) build Red Two (github.com/gminustwo/red_two).")
endif()
# R2_GAME_CONFIG: the folder under config/ the code is generated with (the release whose
# main.dol this is)
if(R2_GAME STREQUAL "GLRF64" OR R2_GAME STREQUAL "GLRD64")
    set(R2_GAME_CONFIG "GLRP64")
else()
    set(R2_GAME_CONFIG "${R2_GAME}")
endif()
if(NOT R2_GAME STREQUAL "GLRE64")
    foreach(_f symbols.txt hooks.txt layout.txt)
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}/${_f}")
            message(FATAL_ERROR "R2_GAME=${R2_GAME}: this release of Rebel Strike is not ported yet: "
                "config/${R2_GAME_CONFIG}/${_f} is missing. Its addresses have to be mapped from your own disc first: "
                "python tools/region_map.py <USA main.dol> <${R2_GAME} disc> --id ${R2_GAME} "
                "--functions <USA build>/gen/functions.txt --out <dir>, then follow docs/REGIONS.md. "
                "R2_GAME=GLRE64 (USA), GLRP64, GLRF64 and GLRD64 (the European discs) and GWXJ13 (Japan) build today.")
        endif()
    endforeach()
endif()
if(NOT EXISTS "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}")
    message(FATAL_ERROR "R2_GAME=${R2_GAME}: no config/${R2_GAME_CONFIG}")
endif()
if(NOT R2_GAME STREQUAL R2_GAME_CONFIG)
    message(STATUS "R2_GAME=${R2_GAME}: the code of config/${R2_GAME_CONFIG} (the same main.dol), this disc's ID")
endif()
string(TOLOWER "${R2_GAME}" _r2_game_lc)
set(R2_GAME_DEFS "R2_GAME_ID=\"${R2_GAME}\"" "R2_GAME_${R2_GAME}=1")

# RecompLauncher's profile for another release: recomplauncher.json (the repository's, shipped with
# the USA build) with this disc's ID and name and, for the European discs, the language row (not
# Japan's: its text language is the disc's);
# written to the build folder for packaging that release. Without "repo": RecompLauncher has no
# field for which file of a release a folder takes (its recomplauncher.json schema, at commit
# 41bdc987), and it ranks the USA zip first, so a folder of this release that it tracked as the
# project would be "updated" to the USA build, which refuses this disc. Without "repo" the
# launcher is never sure the folder is the project: the player decides, or keeps it untracked
# (no launcher updates). This build's own updater takes only its own file (update_asset.h).
if(NOT R2_GAME STREQUAL "GLRE64")
    set(_r2_release_GLRP64 "European release")
    set(_r2_release_GLRF64 "French release")
    set(_r2_release_GLRD64 "German release")
    set(_r2_release_GWXJ13 "Japanese release")
    file(READ "${CMAKE_SOURCE_DIR}/recomplauncher.json" _r2_rl)
    # This release's launcher file is made from these two at configure time: an edit to either
    # (a new launcher row, DitherStage added to this release's hooks.txt) must reach an existing
    # build folder's copy without a reconfigure by hand, since the release packaging takes that copy.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/recomplauncher.json"
                 "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}/hooks.txt")
    string(REPLACE "USA release (GLRE64)" "${_r2_release_${R2_GAME}} (${R2_GAME})" _r2_rl "${_r2_rl}")
    string(REPLACE "\"ids\": [\"GLRE64\"]" "\"ids\": [\"${R2_GAME}\"]" _r2_rl "${_r2_rl}")
    string(REPLACE "  \"repo\": \"TypingTurtle/red_three\",\n" "" _r2_rl "${_r2_rl}")
    string(FIND "${_r2_rl}" "\"repo\"" _r2_rl_repo)
    if(NOT _r2_rl_repo EQUAL -1)
        message(FATAL_ERROR "recomplauncher.json: the \"repo\" line was not removed from ${R2_GAME}'s copy (its text changed?)")
    endif()
    # this release's AppImage name (tools/make_appimage.sh, src/runtime/update_asset.h)
    string(REPLACE "\"RedThree-x86_64.AppImage\"" "\"RedThree-${R2_GAME}-linux.AppImage\"" _r2_rl "${_r2_rl}")
    if(R2_GAME_CONFIG STREQUAL "GLRP64")
        if(R2_GAME STREQUAL "GLRD64")
            set(_r2_voices "English and German")
        else()
            set(_r2_voices "English and French")
        endif()
        string(REPLACE "    {\n      \"id\": \"fast_disc\"" "    {
      \"id\": \"language\", \"label\": \"Language\", \"group\": \"Gameplay\",
      \"help\": \"The game's text: menus, briefings and subtitles. The voices are the disc's own: ${_r2_voices}.\",
      \"choices\": [
        { \"label\": \"English\", \"set\": { \"language\": \"english\" } },
        { \"label\": \"Fran\\u00e7ais\", \"set\": { \"language\": \"french\" } },
        { \"label\": \"Deutsch\", \"set\": { \"language\": \"german\" } },
        { \"label\": \"Espa\\u00f1ol\", \"set\": { \"language\": \"spanish\" } },
        { \"label\": \"Italiano\", \"set\": { \"language\": \"italian\" } }
      ],
      \"defaults\": { \"language\": \"english\" }
    },
    {
      \"id\": \"fast_disc\"" _r2_rl "${_r2_rl}")
    endif()
    # the sky's dither row only where game_dither does something: the release's hooks.txt has
    # DitherStage (hle_game_glre64.cpp builds hle_DitherStage only then; every release's config has it today).
    # The name must end there, so a later hook whose name starts the same is not taken for it.
    file(STRINGS "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}/hooks.txt" _r2_dither_hook REGEX "^hle[ \t]+DitherStage([ \t#]|$)")
    if(NOT _r2_dither_hook)
        string(FIND "${_r2_rl}" "    {\n      \"id\": \"dither\"" _r2_rl_d0)
        if(_r2_rl_d0 EQUAL -1)
            message(FATAL_ERROR "recomplauncher.json: no \"dither\" row to remove from ${R2_GAME}'s copy (its text changed?)")
        endif()
        string(SUBSTRING "${_r2_rl}" ${_r2_rl_d0} -1 _r2_rl_tail)
        string(FIND "${_r2_rl_tail}" "\n    },\n" _r2_rl_d1)  # (the row's own closing brace: rows are indented 4)
        if(_r2_rl_d1 EQUAL -1)
            message(FATAL_ERROR "recomplauncher.json: the \"dither\" row has no end in ${R2_GAME}'s copy (its text changed?)")
        endif()
        math(EXPR _r2_rl_d1 "${_r2_rl_d0} + ${_r2_rl_d1} + 8")
        string(SUBSTRING "${_r2_rl}" 0 ${_r2_rl_d0} _r2_rl_head)
        string(SUBSTRING "${_r2_rl}" ${_r2_rl_d1} -1 _r2_rl_tail)
        set(_r2_rl "${_r2_rl_head}${_r2_rl_tail}")
    endif()
    file(WRITE "${CMAKE_BINARY_DIR}/recomplauncher.json" "${_r2_rl}")
endif()

# The game's own main.dol, or the user's disc image (ISO/GCM/RVZ/WIA) it is read from; never
# committed. Defaults to the first that exists of the usual places.
set(_r2_dol_default "${CMAKE_SOURCE_DIR}/orig/${R2_GAME}/sys/main.dol")
foreach(_c orig/${R2_GAME}/sys/main.dol orig/${R2_GAME}.iso orig/${R2_GAME}.rvz)
    if(EXISTS "${CMAKE_SOURCE_DIR}/${_c}")
        set(_r2_dol_default "${CMAKE_SOURCE_DIR}/${_c}")
        break()
    endif()
endforeach()
set(R2_DOL "${_r2_dol_default}" CACHE FILEPATH "main.dol or disc image of the game (R2_GAME)")
set(R2_GEN_FILES 96 CACHE STRING "number of generated code files")
# Generated files are large: cap how many compile at once (memory).
set(R2_GEN_JOBS 12 CACHE STRING "parallel compiles of generated code")
set_property(GLOBAL APPEND PROPERTY JOB_POOLS r2gen=${R2_GEN_JOBS})

# Android: the program is a shared library (libmain.so) SDL's Java activity loads; everything
# in it position-independent. The recompiler has to run on the build machine: R2_HOST_RECOMP
# names one built there (tools/build_android.ps1 passes build/windows/r2recomp.exe).
if(ANDROID)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()
set(R2_HOST_RECOMP "" CACHE FILEPATH "a recompiler built for the build machine (cross builds: Android)")

# --- recompiler -------------------------------------------------------------------------
add_executable(r2recomp
    src/recompiler/main.cpp
    src/recompiler/analysis.cpp
    src/recompiler/emit.cpp
    src/recompiler/ppc.cpp
    src/common/disc_image.cpp)
target_compile_definitions(r2recomp PRIVATE ${R2_DEFS})
target_link_libraries(r2recomp PRIVATE zstd::libzstd ZLIB::ZLIB)
# Windows: the DLLs it links (zlib1.dll when zlib is built as one) next to r2recomp.exe, so it
# runs from any build step or shell (without them: 0xC0000135, a DLL not found), also when an
# Android build runs this build folder's r2recomp (R2_HOST_RECOMP). None: a note instead.
if(WIN32)
    set(_r2recomp_dlls "$<TARGET_RUNTIME_DLLS:r2recomp>")
    add_custom_command(TARGET r2recomp POST_BUILD
        COMMAND "$<IF:$<BOOL:${_r2recomp_dlls}>,${CMAKE_COMMAND};-E;copy_if_different;${_r2recomp_dlls};$<TARGET_FILE_DIR:r2recomp>,${CMAKE_COMMAND};-E;echo;r2recomp links no DLLs to copy>"
        COMMAND_EXPAND_LISTS VERBATIM)
endif()

# disc_compare <a> <b>: check the disc image reader (not built by default)
add_executable(disc_compare EXCLUDE_FROM_ALL src/common/disc_compare.cpp src/common/disc_image.cpp)
target_link_libraries(disc_compare PRIVATE zstd::libzstd)

# --- generated code ---------------------------------------------------------------------
set(GEN_DIR "${CMAKE_BINARY_DIR}/gen")
set(GEN_SOURCES "${GEN_DIR}/table.cpp" "${GEN_DIR}/extra.cpp")
math(EXPR _last "${R2_GEN_FILES} - 1")
foreach(i RANGE ${_last})
    string(LENGTH "${i}" _len)
    if(_len EQUAL 1)
        set(_n "00${i}")
    elseif(_len EQUAL 2)
        set(_n "0${i}")
    else()
        set(_n "${i}")
    endif()
    list(APPEND GEN_SOURCES "${GEN_DIR}/code_${_n}.cpp")
endforeach()
file(GLOB R2_CONFIG "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}/*.txt")
if(R2_HOST_RECOMP)
    set(_r2_recomp "${R2_HOST_RECOMP}")
    set(_r2_recomp_dep "${R2_HOST_RECOMP}")
elseif(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "cross build: set R2_HOST_RECOMP to an r2recomp built for this machine")
else()
    set(_r2_recomp r2recomp)
    set(_r2_recomp_dep r2recomp)
endif()
# R2_GEN_FROM: a folder of code already generated by r2recomp (built anywhere, from the same
# source, config and disc, with the same --files count) to use instead of running r2recomp here.
set(R2_GEN_FROM "" CACHE PATH "use code already generated by r2recomp from this folder instead of running it")
if(R2_GEN_FROM)
    file(GLOB _r2_gen_from "${R2_GEN_FROM}/*")
    # Only the files that changed are copied (CMake 3.26+), so their objects alone recompile:
    # a hook change touches 4 of 100 files, and code_049 alone takes over half an hour
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.26)
        set(_r2_gen_copy copy_directory_if_different)
    else()
        set(_r2_gen_copy copy_directory)
    endif()
    add_custom_command(
        OUTPUT ${GEN_SOURCES} "${GEN_DIR}/funcs.h"
        COMMAND ${CMAKE_COMMAND} -E ${_r2_gen_copy} "${R2_GEN_FROM}" "${GEN_DIR}"
        DEPENDS ${_r2_gen_from}
        COMMENT "Using generated code from ${R2_GEN_FROM}"
        VERBATIM)
else()
# R2_EXTRA_CODE: a folder from tools/extract_resource_code.py (rescode.bin, rescode.txt): code the
# game keeps in its resources, recompiled too (Rebel Strike's cinematics run it); empty: none.
set(R2_EXTRA_CODE "" CACHE PATH "folder made by tools/extract_resource_code.py (code from the game's resources)")
set(_r2_extra_args "")
set(_r2_extra_deps "")
if(R2_EXTRA_CODE)
    set(_r2_extra_args --extra "${R2_EXTRA_CODE}/rescode.bin@90000000" --extra-entries "${R2_EXTRA_CODE}/rescode.txt")
    set(_r2_extra_deps "${R2_EXTRA_CODE}/rescode.bin" "${R2_EXTRA_CODE}/rescode.txt")
endif()
add_custom_command(
    OUTPUT ${GEN_SOURCES} "${GEN_DIR}/funcs.h"
    COMMAND ${_r2_recomp} "${R2_DOL}" "${CMAKE_SOURCE_DIR}/config/${R2_GAME_CONFIG}" "${GEN_DIR}" --files ${R2_GEN_FILES} ${_r2_extra_args}
    DEPENDS ${_r2_recomp_dep} "${R2_DOL}" ${R2_CONFIG} ${_r2_extra_deps}
    COMMENT "Recompiling main.dol"
    VERBATIM)
endif()

add_library(r2game STATIC ${GEN_SOURCES})
set_target_properties(r2game PROPERTIES JOB_POOL_COMPILE r2gen)
target_compile_definitions(r2game PRIVATE ${R2_DEFS})  # (the generated code needs no R2_GAME_DEFS)
target_include_directories(r2game PUBLIC src/runtime "${GEN_DIR}")
if(MSVC)
    # clang-cl: generated code is huge and full of labels
    target_compile_options(r2game PRIVATE /O2 -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable
        -fno-strict-aliasing /GS-)
elseif(ANDROID)
    # Android (AArch64, position-independent): no stack protector either (as below)
    target_compile_options(r2game PRIVATE -O2 -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable
        -fno-strict-aliasing -fno-stack-protector)
else()
    # Linux (clang): as for Windows - no stack protector (save states keep host stacks, whose
    # canaries differ per process), no CET (rt_longjmp jumps without the shadow stack), not
    # position-independent (the exe sits at a fixed address)
    target_compile_options(r2game PRIVATE -O2 -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable
        -fno-strict-aliasing -fno-stack-protector -fcf-protection=none -fno-pie)
endif()
# R2_ARCH: the x86-64 level the game and runtime code are compiled for. x86-64-v3 (Haswell /
# Zen and later: AVX2, FMA, MOVBE, BMI2, LZCNT) makes the PowerPC's fused multiply-adds one
# instruction instead of a call into the C library and big-endian loads/stores one MOVBE.
# Floating-point contraction stays off: the game's separate multiplies and adds round as on
# the GameCube. Empty: the compiler's baseline (any x86-64; ARM builds: always the baseline).
# Android x86-64 (the emulator's system images): the baseline, as Android's x86-64 ABI defines it.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT ANDROID)
    set(R2_ARCH "x86-64-v3" CACHE STRING "x86-64 level for the game and runtime code (empty: baseline)")
else()
    set(R2_ARCH "" CACHE STRING "x86-64 level for the game and runtime code (empty: baseline)")
endif()
if(R2_ARCH)
    if(MSVC)
        set(_r2_arch "/clang:-march=${R2_ARCH}")
    else()
        set(_r2_arch "-march=${R2_ARCH}")
    endif()
endif()
# (clang-cl takes clang's own options behind /clang:; without it the option was ignored)
if(MSVC)
    set(_r2_fp "/clang:-ffp-contract=off")
else()
    set(_r2_fp "-ffp-contract=off")
endif()
target_compile_options(r2game PRIVATE ${_r2_arch} ${_r2_fp})
# R2_FAST_GEN_BUILD (default OFF): the huge run-once generated function in code_049 compiled
# without optimization, so that file takes a minute instead of 40: cmake/r2_fast_gen.cmake
include(cmake/r2_fast_gen.cmake)
r2_fast_gen_setup()

# --- rcheevos (RetroAchievements client): extern/rcheevos, MIT ------------------------------
file(GLOB R2_RCHEEVOS_SOURCES
    extern/rcheevos/src/rapi/*.c
    extern/rcheevos/src/rcheevos/*.c
    extern/rcheevos/src/rhash/*.c)
add_library(rcheevos STATIC ${R2_RCHEEVOS_SOURCES}
    extern/rcheevos/src/rc_client.c
    extern/rcheevos/src/rc_compat.c
    extern/rcheevos/src/rc_util.c
    extern/rcheevos/src/rc_version.c)
target_include_directories(rcheevos PUBLIC extern/rcheevos/include)
target_compile_definitions(rcheevos PUBLIC RC_CLIENT_SUPPORTS_HASH PRIVATE _CRT_SECURE_NO_WARNINGS)

# --- runtime ----------------------------------------------------------------------------
set(R2_RUNTIME_SOURCES
    src/runtime/main.cpp
    src/runtime/memory.cpp
    src/runtime/game_addr_check.cpp
    src/runtime/cpu.cpp
    src/runtime/events.cpp
    src/runtime/threads.cpp
    src/runtime/sjlj.cpp
    src/runtime/vm.cpp
    src/runtime/interp.cpp
    src/runtime/profiler.cpp
    src/runtime/audio.cpp
    src/runtime/hle_musyx.cpp
    src/common/disc_image.cpp
    src/runtime/hw/musyx_dsp.cpp
    src/runtime/hle_os.cpp
    src/runtime/hw/hw.cpp
    src/runtime/hw/gx_fifo.cpp
    src/runtime/gfx/gx_bridge.cpp
    src/runtime/gfx/tex_dump.cpp
    src/runtime/gfx/button_icons.cpp
    src/runtime/input.cpp
    src/runtime/gyro.cpp
    src/runtime/hotas.cpp
    src/runtime/settings.cpp
    src/runtime/hle_game_glre64.cpp  # (every release of Rebel Strike: game_addr.h / game_fns.h by R2_GAME)
    src/runtime/mods.cpp
    src/runtime/codes.cpp
    src/runtime/card_image.cpp
    src/runtime/dolphin_import.cpp
    src/runtime/gfx/menu.cpp
    src/runtime/gfx/touch.cpp
    src/runtime/savestate.cpp
    src/runtime/hotkeys.cpp
    src/runtime/achievements.cpp
    src/runtime/http.cpp
    src/runtime/update.cpp
    src/runtime/cpu_speed.cpp)
if(ANDROID)
    add_library(red_two SHARED ${R2_RUNTIME_SOURCES})
    set_target_properties(red_two PROPERTIES OUTPUT_NAME main)  # libmain.so, what SDLActivity loads
else()
    add_executable(red_two ${R2_RUNTIME_SOURCES})
    set_target_properties(red_two PROPERTIES OUTPUT_NAME red_three)  # Red Three
endif()
target_include_directories(red_two PRIVATE src/runtime "${GEN_DIR}" extern/aurora/lib)
# The version (VERSION: bumped for each release) and whether this is a release build (the
# downloads: -DR2_RELEASE=ON): only those replace themselves with a newer release (update.cpp).
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" R2_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")
option(R2_RELEASE "a release build: installs newer releases itself" OFF)
set(_r2_update_defs "R2_VERSION=\"${R2_VERSION}\"")
if(R2_RELEASE)
    list(APPEND _r2_update_defs R2_RELEASE_BUILD=1)
endif()
set_source_files_properties(src/runtime/update.cpp PROPERTIES COMPILE_DEFINITIONS "${_r2_update_defs}")
# Program icon: your own res/icon.ico (not in the repository) when it exists, else Red Three's
# own res/red_three.ico (no game artwork).
if(EXISTS "${CMAKE_SOURCE_DIR}/res/icon.ico")
    set(_r2_icon_default "${CMAKE_SOURCE_DIR}/res/icon.ico")
else()
    set(_r2_icon_default "${CMAKE_SOURCE_DIR}/res/red_three.ico")  # Red Three's (R3)
endif()
set(R2_ICON "${_r2_icon_default}" CACHE FILEPATH "program icon (.ico, Windows)")
# a build folder configured before Red Three had its own icon still has Red Two's cached
if(R2_ICON STREQUAL "${CMAKE_SOURCE_DIR}/res/red_two.ico")
    set(R2_ICON "${_r2_icon_default}" CACHE FILEPATH "program icon (.ico, Windows)" FORCE)
endif()
if(WIN32 AND R2_ICON)
    get_filename_component(_r2_icon "${R2_ICON}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(EXISTS "${_r2_icon}")
        configure_file(res/red_two.rc.in "${CMAKE_BINARY_DIR}/red_two.rc" @ONLY)
        target_sources(red_two PRIVATE "${CMAKE_BINARY_DIR}/red_two.rc")
        set_source_files_properties("${CMAKE_BINARY_DIR}/red_two.rc" PROPERTIES OBJECT_DEPENDS "${_r2_icon}")
        target_compile_definitions(red_two PRIVATE R2_HAS_ICON=1)
    endif()
endif()
target_compile_definitions(red_two PRIVATE ${R2_DEFS} ${R2_GAME_DEFS})
target_compile_options(red_two PRIVATE ${_r2_arch} ${_r2_fp})
target_link_libraries(red_two PRIVATE r2game aurora::core aurora::gx aurora::vi aurora::pad xxHash::xxhash zstd::libzstd
    rcheevos PNG::PNG nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(red_two PRIVATE winmm dbghelp winhttp ZLIB::ZLIB)
elseif(ANDROID)
    # Android: position-independent (save states then load only within a session: the system
    # puts the library anywhere), no stack protector (as the generated code), segments aligned
    # for devices with 16 KiB pages. The C++ runtime is linked in (ANDROID_STL=c++_static).
    target_compile_options(red_two PRIVATE -fno-strict-aliasing -fno-stack-protector)
    target_link_options(red_two PRIVATE -Wl,-z,max-page-size=16384 -Wl,--no-undefined)
    target_link_libraries(red_two PRIVATE android log dl)
else()
    # Not a position-independent executable (save states hold return addresses into it, as
    # /DYNAMICBASE:NO on Windows); names in the dynamic symbol table for crash call stacks; the
    # C++ runtime linked in (the Steam Deck's own libstdc++ may be older than the build's);
    # libraries found next to it (an AppImage's usr/lib, or the build tree's).
    target_compile_options(red_two PRIVATE -fno-strict-aliasing -fno-stack-protector -fcf-protection=none -fno-pie)
    target_link_options(red_two PRIVATE -no-pie -rdynamic -static-libstdc++ -static-libgcc)
    set_target_properties(red_two PROPERTIES INSTALL_RPATH "$ORIGIN/../lib" BUILD_RPATH_USE_ORIGIN ON)
    target_link_libraries(red_two PRIVATE dl pthread)
endif()
if(MSVC)
    # /GS-: save states keep the guest threads' host stacks, also into a later session, whose
    # stack cookies differ (the generated code is built without them too)
    target_compile_options(red_two PRIVATE -fno-strict-aliasing /GS-)
    # GUI subsystem (no console window), still entering through main(). No ASLR: those stacks
    # hold return addresses into the exe (savestate.h).
    target_link_options(red_two PRIVATE /STACK:16777216 /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /DYNAMICBASE:NO)
    # UTF-8 as the process code page (Windows 10 1903+): fopen and the A functions take the
    # UTF-8 paths SDL gives (the program's folder, which may be anywhere: portable user folder)
    target_sources(red_two PRIVATE res/red_two.manifest)
    # A CPU without R2_ARCH's instructions gets a message box instead of a silent crash: the check
    # is compiled for the baseline and runs before anything else (cpu_check.cpp)
    if(R2_ARCH AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        target_sources(red_two PRIVATE src/runtime/cpu_check.cpp)
        set_source_files_properties(src/runtime/cpu_check.cpp PROPERTIES
            COMPILE_OPTIONS "/clang:-march=x86-64" COMPILE_DEFINITIONS R2_CPU_CHECK=1)
        target_link_options(red_two PRIVATE /INCLUDE:r2CpuCheck)
    endif()
endif()

# R2_LTO (ThinLTO of the game), R2_PGO_GEN (instrumented for PGO) and R2_PGO_USE (optimized
# with a profile), default OFF; R2_PGO_AUTO (default ON): Windows release builds use pgo/'s
# profile of R2_GAME: cmake/r2_lto_pgo.cmake
include(cmake/r2_lto_pgo.cmake)
# Android: PGO with Android's own profiles (tools/build_android.ps1 -PgoGen / -PgoUse), never the
# Windows release's: those are made with LLVM 19, and the NDK's clang (r27: clang 18) cannot
# read them. The NDK's llvm-profdata merges the Android profiles.
r2_lto_setup()
r2_pgo_setup()

# Dawn and SDL3 are DLLs on Windows: copy them next to the executable.
if(WIN32)
    include(extern/aurora/cmake/AuroraCopyRuntimeDLLs.cmake)
    aurora_copy_runtime_dlls(red_two)
endif()
