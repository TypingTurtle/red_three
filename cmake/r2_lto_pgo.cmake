# Link-time and profile-guided optimization for the game: red_two (the runtime, red_three.exe)
# and r2game (the generated code). Off by default; with the options off nothing here changes a
# flag, so a default build is the same as without this file. Aurora, Dawn, SDL, rcheevos and the
# other libraries are built as before (no LTO, no PGO): the time is spent in the game's own
# code, and their builds are their own (Dawn's especially) and stay untouched.
#
# R2_LTO=ON: ThinLTO (clang / clang-cl with lld). The objects are LLVM bitcode, so the static
# library needs llvm-lib (clang-cl: CMake picks it next to clang-cl) or llvm-ar, and the
# link is lld-link / ld.lld, which runs the optimizer and code generation for every module in
# parallel: R2_LTO_JOBS of them at once (each holds one module in memory, the big generated
# files several GB each, as when compiling them: so as R2_GEN_JOBS). Cached native objects
# (<build>/lto-cache) let a relink redo only the modules that changed and those that import
# from them. cpu_check.cpp stays out (no LTO): it must run on any x86-64 before anything else.

option(R2_LTO "ThinLTO for the game: generated code + runtime (clang/clang-cl and lld)" OFF)
set(R2_LTO_JOBS "${R2_GEN_JOBS}" CACHE STRING "R2_LTO: ThinLTO back ends run at once when linking (memory)")
set(R2_LTO_CACHE_SIZE "8g" CACHE STRING "R2_LTO: size limit of the ThinLTO cache in the build folder (lld cache_size_bytes)")

function(r2_lto_setup)
    if(NOT R2_LTO)
        return()
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "R2_LTO needs clang or clang-cl (this is ${CMAKE_CXX_COMPILER_ID})")
    endif()
    set(_cache "${CMAKE_BINARY_DIR}/lto-cache")
    set(_lto "$<$<COMPILE_LANGUAGE:C,CXX>:-flto=thin>")  # (not to the resource compiler)
    target_compile_options(r2game PRIVATE ${_lto})
    target_compile_options(red_two PRIVATE ${_lto})
    if(MSVC)
        # bitcode objects: lib.exe and link.exe cannot read them
        get_filename_component(_ar "${CMAKE_AR}" NAME_WE)
        get_filename_component(_ld "${CMAKE_LINKER}" NAME_WE)
        if(NOT _ar MATCHES "^(llvm-lib|lld-link)$" OR NOT _ld STREQUAL "lld-link")
            message(FATAL_ERROR "R2_LTO needs llvm-lib and lld-link (CMAKE_AR=${CMAKE_AR}, "
                "CMAKE_LINKER=${CMAKE_LINKER}): configure with -DCMAKE_LINKER=<LLVM bin>/lld-link.exe "
                "-DCMAKE_AR=<LLVM bin>/llvm-lib.exe")
        endif()
        target_link_options(red_two PRIVATE "/opt:lldltojobs=${R2_LTO_JOBS}" "/lldltocache:${_cache}"
            "/lldltocachepolicy:cache_size_bytes=${R2_LTO_CACHE_SIZE}:prune_after=168h")
    else()
        target_link_options(red_two PRIVATE -fuse-ld=lld "-Wl,--thinlto-jobs=${R2_LTO_JOBS}"
            "-Wl,--thinlto-cache-dir=${_cache}"
            "-Wl,--thinlto-cache-policy=cache_size_bytes=${R2_LTO_CACHE_SIZE}:prune_after=168h")
    endif()
    get_target_property(_srcs red_two SOURCES)
    foreach(_s IN LISTS _srcs)
        if(_s MATCHES "cpu_check\\.cpp$")
            set_property(SOURCE "${_s}" APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
        endif()
    endforeach()
    message(STATUS "R2_LTO: ThinLTO for r2game and red_two, ${R2_LTO_JOBS} link jobs, cache ${_cache}")
endfunction()

# Profile-guided optimization (clang's instrumentation profiles), for the same two targets.
# Off by default; neither option adds a flag when off.
#
# R2_PGO_GEN=ON: the instrumented game (-fprofile-instr-generate): counters in every function
# and branch region (generated code + runtime), and the indirect calls' targets. It plays as
# usual, only slower, and writes red_three-<pid>.profraw in its working folder every 30 s and
# at R2_PGO_QUIT_AT=<retrace>, then quits (src/runtime/pgo.cpp: quit() skips the profile
# runtime's own write at exit). Links clang_rt.profile from clang's resource folder
# (clang-cl: lib/windows/clang_rt.profile-x86_64.lib). sjlj.cpp is not instrumented: its naked
# setjmp/longjmp would get a counter increment before their own instructions.
# Making the profile (llvm-profdata of the same LLVM version as the compiler: clang 19 reads
# only the indexed formats LLVM 19 writes):
#   llvm-profdata merge -o red_three.profdata red_three-*.profraw
#
# R2_PGO_USE=<path to .profdata>: the game optimized with that profile (-fprofile-instr-use):
# hot paths laid out straight and inlined, cold ones moved aside, the hot indirect call targets
# called directly. Functions changed since the profile was made (another generated code, a
# runtime change) are compiled as without it: that is not reported (no warnings for
# out-of-date or unprofiled functions); make a new profile after such changes. A new
# .profdata at the same path recompiles everything that uses it (the objects depend on the
# file, and configure reruns and prints its SHA-256).
#
# R2_PGO_AUTO=ON (default): a Windows release build (R2_RELEASE=ON, clang-cl/clang, R2_PGO_GEN
# off, R2_PGO_USE empty) takes the checked-in profile of its release from pgo/ (pgo/README.md):
# GLRE64 red_three.profdata; GLRP64, GLRF64, GLRD64 red_three_eu.profdata; GWXJ13
# red_three_jp.profdata. Only if that file is there, and only if clang's major version is
# R2_PGO_PROFILE_LLVM (the LLVM the profiles were made with: another one cannot read them):
# otherwise a WARNING and the build goes on without a profile. Never on Linux, the Deck, macOS
# or Android (other compilers; unchanged). An explicit R2_PGO_USE always wins. The pick is a
# normal variable, not written to the cache: a build folder that is not (or no longer) a
# release build gets no profile, and R2_PGO_USE stays empty.
#
# R2_PGO_REPORT=ON (with R2_PGO_USE): it is reported instead, one warning per compiled file that
# has such functions (clang counts the function bodies it compiled in that file):
#   profile data may be out of date: of N functions, M have mismatched data that will be ignored
#     (the function is in the profile, but its code differs: changed since, or another
#     architecture's #if branch)
#   profile data may be incomplete: of N functions, K have no data   (not in the profile at all)
#   no profile data available for file "x.cpp"   (none of the file's functions is in it)
# A file without a warning matched entirely. Functions the training never ran are in the
# profile with zero counts: they match (and are optimized as cold). tools/build_android.ps1
# -PgoUse turns this on and adds the counts up after the build.
#
# Android (tools/build_android.ps1 -PgoGen / -PgoUse): the same, with the NDK's clang. The
# instrumented libmain.so links the NDK's profile runtime (the clang driver adds it) and writes
# its profile into the app's folder in shared storage (pgo.cpp); the NDK's llvm-profdata
# (toolchains/llvm/prebuilt/windows-x86_64/bin) merges it (tools/pgo_android.ps1). R2_PGO_AUTO
# never picks a profile there (pgo/ holds the Windows profiles, LLVM 19); build_android.ps1
# -PgoUse auto passes R2_PGO_USE with pgo/android's.
option(R2_PGO_GEN "PGO: the instrumented game (writes red_three-<pid>.profraw)" OFF)
set(R2_PGO_USE "" CACHE FILEPATH "PGO: optimize the game with this profile (.profdata, llvm-profdata merge)")
option(R2_PGO_REPORT "PGO: with R2_PGO_USE, warn per file how many functions the profile does not cover" OFF)
option(R2_PGO_AUTO "PGO: Windows release builds use the checked-in profile of R2_GAME from pgo/" ON)
set(R2_PGO_PROFILE_LLVM 19)  # major LLVM version of llvm-profdata that made pgo/*.profdata (pgo/README.md)

# The checked-in profile for this build, or "" (with the reason as a STATUS or WARNING).
function(r2_pgo_auto_profile _out)
    set(${_out} "" PARENT_SCOPE)
    if(NOT R2_PGO_AUTO OR NOT R2_RELEASE OR R2_PGO_GEN OR R2_PGO_USE)
        return()
    endif()
    if(NOT WIN32 OR ANDROID OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        return()
    endif()
    if(R2_GAME STREQUAL "GLRE64")
        set(_f red_three.profdata)
    elseif(R2_GAME MATCHES "^(GLRP64|GLRF64|GLRD64)$")
        set(_f red_three_eu.profdata)
    elseif(R2_GAME STREQUAL "GWXJ13")
        set(_f red_three_jp.profdata)
    else()
        message(STATUS "R2_PGO_AUTO: no checked-in profile for R2_GAME=${R2_GAME}: built without PGO")
        return()
    endif()
    set(_prof "${CMAKE_SOURCE_DIR}/pgo/${_f}")
    if(NOT EXISTS "${_prof}")
        message(STATUS "R2_PGO_AUTO: no pgo/${_f}: built without PGO")
        return()
    endif()
    string(REGEX MATCH "^[0-9]+" _major "${CMAKE_CXX_COMPILER_VERSION}")
    if(NOT _major STREQUAL R2_PGO_PROFILE_LLVM)
        message(WARNING "R2_PGO_AUTO: pgo/${_f} was made with LLVM ${R2_PGO_PROFILE_LLVM}, this is clang "
            "${CMAKE_CXX_COMPILER_VERSION}: built without PGO (use clang ${R2_PGO_PROFILE_LLVM}, or pass "
            "-DR2_PGO_USE=<a profile of this version>, or -DR2_PGO_AUTO=OFF)")
        return()
    endif()
    message(STATUS "R2_PGO_AUTO: release ${R2_GAME}: the checked-in profile pgo/${_f} "
        "(-DR2_PGO_AUTO=OFF for none, -DR2_PGO_USE=<path> for another)")
    set(${_out} "${_prof}" PARENT_SCOPE)
endfunction()

function(r2_pgo_setup)
    if(R2_PGO_GEN AND R2_PGO_USE)
        message(FATAL_ERROR "R2_PGO_GEN and R2_PGO_USE: one or the other (a build to profile, or one using a profile)")
    endif()
    # R2_PGO_APPLIED (internal cache entry, for tools/make_release_win.ps1): the profile this build uses, or empty
    set(_applied "")
    if(R2_PGO_USE)
        r2_pgo_use("${R2_PGO_USE}")
        set(_applied "${R2_PGO_USE}")
    else()
        r2_pgo_auto_profile(_auto)
        if(_auto)
            r2_pgo_use("${_auto}")
            set(_applied "${_auto}")
        endif()
    endif()
    set(R2_PGO_APPLIED "${_applied}" CACHE INTERNAL "the PGO profile this build uses (empty: none)" FORCE)
    if(NOT R2_PGO_GEN)
        return()
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "R2_PGO_GEN needs clang or clang-cl (this is ${CMAKE_CXX_COMPILER_ID})")
    endif()
    set(_gen "$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-instr-generate>")
    target_compile_options(r2game PRIVATE ${_gen})
    target_compile_options(red_two PRIVATE ${_gen})
    target_sources(red_two PRIVATE src/runtime/pgo.cpp)
    set_property(SOURCE src/runtime/sjlj.cpp APPEND PROPERTY COMPILE_OPTIONS -fno-profile-instr-generate)
    get_filename_component(_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    if(MSVC)
        # The objects ask for the profile runtime by name (/DEFAULTLIB:clang_rt.profile-x86_64.lib):
        # give lld-link its folder
        execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
            OUTPUT_VARIABLE _res OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        find_file(R2_PGO_PROFILE_RT NAMES clang_rt.profile-x86_64.lib clang_rt.profile.lib
            PATHS "${_res}/lib/windows" "${_res}/lib/x86_64-pc-windows-msvc" NO_DEFAULT_PATH)
        if(NOT R2_PGO_PROFILE_RT)
            message(FATAL_ERROR "R2_PGO_GEN: no clang_rt.profile-x86_64.lib under ${_res}/lib: this LLVM "
                "has no profile runtime (install the LLVM release of the same version and use its clang-cl)")
        endif()
        get_filename_component(_rtdir "${R2_PGO_PROFILE_RT}" DIRECTORY)
        target_link_options(red_two PRIVATE "/LIBPATH:${_rtdir}")
    else()
        target_link_options(red_two PRIVATE -fprofile-instr-generate)  # (the driver adds the runtime)
        set(R2_PGO_PROFILE_RT "(clang driver)")
    endif()
    find_program(R2_LLVM_PROFDATA NAMES llvm-profdata HINTS "${_bin}" NO_DEFAULT_PATH)
    if(NOT R2_LLVM_PROFDATA)
        find_program(R2_LLVM_PROFDATA NAMES llvm-profdata)
    endif()
    message(STATUS "R2_PGO_GEN: instrumented r2game and red_two (profile runtime ${R2_PGO_PROFILE_RT})")
    if(R2_LLVM_PROFDATA)
        message(STATUS "R2_PGO_GEN: merge with: \"${R2_LLVM_PROFDATA}\" merge -o red_three.profdata red_three-*.profraw")
    else()
        message(STATUS "R2_PGO_GEN: no llvm-profdata next to the compiler: take it from the LLVM release "
            "of the same version (${CMAKE_CXX_COMPILER_VERSION})")
    endif()
endfunction()

# _path: R2_PGO_USE, or the profile r2_pgo_auto_profile picked
function(r2_pgo_use _path)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "R2_PGO_USE needs clang or clang-cl (this is ${CMAKE_CXX_COMPILER_ID})")
    endif()
    get_filename_component(_prof "${_path}" ABSOLUTE BASE_DIR "${CMAKE_BINARY_DIR}")
    if(NOT EXISTS "${_prof}" OR IS_DIRECTORY "${_prof}")
        message(FATAL_ERROR "R2_PGO_USE: no profile ${_prof} (llvm-profdata merge -o <it> *.profraw)")
    endif()
    set(_r2_pgo_report_note "")
    if(R2_PGO_REPORT)
        set(_r2_pgo_report_note " (R2_PGO_REPORT: per-file warnings for functions it does not cover)")
        set(_warn "-Wprofile-instr-unprofiled;-Wprofile-instr-out-of-date;-Wprofile-instr-missing")
    else()
        set(_warn "-Wno-profile-instr-unprofiled;-Wno-profile-instr-out-of-date")
    endif()
    set(_use "$<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-instr-use=${_prof};${_warn}>")
    foreach(_t r2game red_two)
        target_compile_options(${_t} PRIVATE "${_use}")
        get_target_property(_srcs ${_t} SOURCES)
        set_property(SOURCE ${_srcs} APPEND PROPERTY OBJECT_DEPENDS "${_prof}")
    endforeach()
    # configure reruns when the profile changes (its hash in the log); the objects recompile
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_prof}")
    file(SHA256 "${_prof}" _hash)
    message(STATUS "R2_PGO_USE: r2game and red_two optimized with ${_prof} (sha256 ${_hash})${_r2_pgo_report_note}")
endfunction()
