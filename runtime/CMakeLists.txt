# SPDX-License-Identifier: GPL-3.0-or-later
# nxrt: game-independent runtime skeleton (OS/HLE layer) for the Metroid Prime Remastered static recompilation.
# Build: scripts\build.ps1   (clang-cl + Ninja, Release)   Test: ctest --test-dir build\release
cmake_minimum_required(VERSION 3.25)
# Static MSVC runtime (/MT): players need no Visual C++ Redistributable. Set before project() so every target below, third-party code
# included, uses it; the libraries this one links must agree (a mismatch is a link error).
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY AND WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
project(nxrt C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

# Windows x64 (clang-cl) and Linux x86_64 (system clang, ELF). The Linux port is in progress: sources that do not compile there yet are
# listed in cmake/linux_pending.cmake and left out of the Linux build (check them with scripts/linux_check.sh).
if(WIN32)
    set(NXRT_LINUX OFF)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    set(NXRT_LINUX ON)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "nxrt on Linux is built with clang (CMAKE_CXX_COMPILER_ID=${CMAKE_CXX_COMPILER_ID})")
    endif()
else()
    message(FATAL_ERROR "nxrt targets Windows x64 and Linux x86_64 only")
endif()

option(NXRT_BUILD_TESTS "Build the nxrt_tests executable and register its CTest entries" ON)

# The generated-code ABI header (Ctx, call_indirect, ...) lives in the recompiler (recomp/include/nxrecomp/).
# Found next to the checkout (../recomp) or, for a git worktree under runtime-wt/<name>, two levels up (../../recomp).
set(NXRT_RECOMP_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../recomp/include" CACHE PATH "Directory that holds nxrecomp/")
if(NOT EXISTS "${NXRT_RECOMP_INCLUDE}/nxrecomp/ctx.h" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include/nxrecomp/ctx.h")
    get_filename_component(_nxrt_ri "${CMAKE_CURRENT_SOURCE_DIR}/../../recomp/include" ABSOLUTE)
    set(NXRT_RECOMP_INCLUDE "${_nxrt_ri}" CACHE PATH "Directory that holds nxrecomp/" FORCE)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(WIN32)
        add_compile_options(/W3)
    else()
        # -fno-omit-frame-pointer: the Linux samplers, the freeze watchdog and the crash report walk other threads' stacks along RBP (diag/stackwalk.h)
        add_compile_options(-Wall -fPIC -pthread -fno-omit-frame-pointer)   # -Wall is the nearest to clang-cl's /W3
        add_link_options(-pthread)
    endif()
    add_compile_options(-Wno-unused-parameter -Wno-missing-field-initializers -Wno-cast-function-type-mismatch
                        -Wno-cast-function-type-strict -Wno-language-extension-token)
endif()
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
endif()

option(NXRT_BUILD_GFX "Build the graphics shell (SDL3 + Vulkan + NVN front end, src/gfx, cmake/gfx.cmake)" ON)
# Game modules (games/<id>/, docs/GAME_BOUNDARY.md): the title-specific code a game exe links. The test executables register one of them, so
# the tests of the base run against that game's tables (title facts, sites, probes, hooks) as the game exe does.
option(NXRT_BUILD_GAMES "Build the game modules in games/" ON)
set(NXRT_GAMES "ObeliskChamber" CACHE STRING "ids of the game modules to build (games/<id>/), a list")
set(NXRT_TEST_GAME "ObeliskChamber" CACHE STRING "id of the game module the test executables register (empty: none)")
# The module was called fefw before the project was renamed: a build folder or script that still passes the old id gets the same module.
foreach(_v NXRT_GAMES NXRT_TEST_GAME NXRT_LAUNCHER_GAME)
    if(DEFINED ${_v})
        list(TRANSFORM ${_v} REPLACE "^fefw$" "ObeliskChamber")
    endif()
endforeach()
if(NOT NXRT_BUILD_GAMES OR NOT NXRT_TEST_GAME IN_LIST NXRT_GAMES)
    set(NXRT_TEST_GAME "")      # the test game must be one of the modules built
endif()

# CMPXCHG16B for the whole runtime. MSVC's <atomic> marks its functions target("cx16") under clang on x64; without the flag clang may not
# inline them into code that lacks it, and every std::atomic load, store or add is a call. The game code needs the instruction anyway
# (recomp/cmake/NxRecomp.cmake). From fefw-recomp 039751df (metrist38), who measured +1.4 to +1.9 % mean fps with it.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-mcx16>)
endif()

file(GLOB_RECURSE NXRT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/gfx/")   # the graphics shell is its own library (cmake/gfx.cmake)
# nxrt::os: one implementation per platform (include/nxrt/os, src/os/win, src/os/posix)
if(NXRT_LINUX)
    set(NXRT_OS_IMPL_DIR posix)
    list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/os/win/")
    list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/services/audio_(xaudio2|spatial)[.]cpp$")   # XAudio2 and spatial audio are Windows-only: Linux plays through SDL3 (audio_sdl.cpp)
    include(cmake/linux_pending.cmake)   # NXRT_LINUX_PENDING: sources not yet ported
    foreach(_p ${NXRT_LINUX_PENDING})
        list(REMOVE_ITEM NXRT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/${_p}")
    endforeach()
else()
    set(NXRT_OS_IMPL_DIR win)
    list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/os/posix/")
endif()
# The movie player's backend: Media Foundation on Windows (movie_mf.cpp), FFmpeg on Linux (movie_ffmpeg.cpp over movie_ffmpeg_decode.cpp, loaded
# with dlopen: cmake/media_deps.cmake), or movie_none.cpp (Linux, NXRT_FFMPEG=OFF). All export the same entry points (include/nxrt/movie.h),
# so exactly one protocol file is built.
if(NXRT_LINUX)
    set(_nxrt_ffmpeg_default ON)
else()
    set(_nxrt_ffmpeg_default OFF)
endif()
option(NXRT_FFMPEG "Build the FFmpeg movie backend (src/media/movie_ffmpeg*.cpp, FFmpeg loaded at run time)" ${_nxrt_ffmpeg_default})
list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/media/ffmpeg_dl\\.cpp$")
if(NXRT_LINUX)
    list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/media/movie_mf\\.cpp$")
    if(NXRT_FFMPEG)
        list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/media/movie_none\\.cpp$")
        list(APPEND NXRT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/media/ffmpeg_dl.cpp")
    else()
        list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/media/movie_ffmpeg[a-z_]*\\.cpp$")
    endif()
else()
    list(FILTER NXRT_SOURCES EXCLUDE REGEX "/src/media/movie_(ffmpeg[a-z_]*|none)\\.cpp$")
endif()
add_library(nxrt STATIC ${NXRT_SOURCES})
# The guest interpreter ([mods] interp_fallback) computes as the lifted code does, so it is built with the lifted code's options
# (recomp/cmake/NxRecomp.cmake): no fused multiply-adds the guest did not ask for, 128-bit exclusives as cmpxchg16b.
file(GLOB NXRT_INTERP_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/core/interp/*.cpp")
if(MSVC)
    set_source_files_properties(${NXRT_INTERP_SOURCES} PROPERTIES COMPILE_OPTIONS "-mcx16;-fno-strict-aliasing;/clang:-ffp-contract=off")
else()
    set_source_files_properties(${NXRT_INTERP_SOURCES} PROPERTIES COMPILE_OPTIONS "-mcx16;-fno-strict-aliasing;-ffp-contract=off")
endif()
target_include_directories(nxrt PUBLIC include)
if(EXISTS "${NXRT_RECOMP_INCLUDE}")
    target_include_directories(nxrt PUBLIC "${NXRT_RECOMP_INCLUDE}")
endif()
if(WIN32)
    target_link_libraries(nxrt PUBLIC psapi)
    # Media Foundation (src/media/movie_mf.cpp) is loaded only when a movie asks for it: Windows N editions ship without it, and a load-time
    # import kept the game from starting there at all (0xC0000135). After fefw-recomp #221.
    target_link_libraries(nxrt PUBLIC delayimp)
    target_link_options(nxrt PUBLIC /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
else()
    target_link_libraries(nxrt PUBLIC dl pthread)
endif()
# The settings docs: the CONFIG.md index, its topic files in docs/config/ (every .md there, so a new topic file needs no change here) and
# CONFIG_DEV.md. NXRT_CONFIG_DOC_ARG is the same list with escaped separators, so a custom command keeps it as one argument.
file(GLOB NXRT_CONFIG_DOCS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/docs/config/*.md")
list(SORT NXRT_CONFIG_DOCS)
list(PREPEND NXRT_CONFIG_DOCS "${CMAKE_CURRENT_SOURCE_DIR}/docs/CONFIG.md")
list(APPEND NXRT_CONFIG_DOCS "${CMAKE_CURRENT_SOURCE_DIR}/docs/CONFIG_DEV.md")
string(REPLACE ";" "\\;" NXRT_CONFIG_DOC_ARG "${NXRT_CONFIG_DOCS}")
# The known ini keys for config_log_unread (src/diag/config.cpp): regenerated when a source file or a settings doc changes.
set(NXRT_CONFIG_KEYS "${CMAKE_CURRENT_BINARY_DIR}/generated/config_keys.inc")
file(GLOB_RECURSE NXRT_CONFIG_KEY_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
     "${CMAKE_CURRENT_SOURCE_DIR}/games/*.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/../game-build/fefw/src/*.cpp")
add_custom_command(OUTPUT "${NXRT_CONFIG_KEYS}"
    COMMAND "${CMAKE_COMMAND}" "-DROOTS=${CMAKE_CURRENT_SOURCE_DIR}/src\;${CMAKE_CURRENT_SOURCE_DIR}/games\;${CMAKE_CURRENT_SOURCE_DIR}/../game-build/fefw/src"
            "-DDOC=${NXRT_CONFIG_DOC_ARG}" "-DOUT=${NXRT_CONFIG_KEYS}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/config_keys.cmake"
    DEPENDS ${NXRT_CONFIG_KEY_SOURCES} ${NXRT_CONFIG_DOCS}
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/config_keys.cmake"
    COMMENT "Listing the known ini keys" VERBATIM)
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/diag/config.cpp" PROPERTIES OBJECT_DEPENDS "${NXRT_CONFIG_KEYS}")
target_sources(nxrt PRIVATE "${NXRT_CONFIG_KEYS}")
# The experimental features (src/diag/experimental.cpp, the F1 menu's Experimental tab) from docs/experimental.json, which the launcher
# imports too; the step also stops the build when that list and the settings docs' Kind "Experimental" rows differ.
set(NXRT_EXPERIMENTAL_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/experimental.inc")
add_custom_command(OUTPUT "${NXRT_EXPERIMENTAL_INC}"
    COMMAND "${CMAKE_COMMAND}" "-DJSON=${CMAKE_CURRENT_SOURCE_DIR}/docs/experimental.json" "-DDOC=${NXRT_CONFIG_DOC_ARG}"
            "-DOUT=${NXRT_EXPERIMENTAL_INC}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/experimental.cmake"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/docs/experimental.json" ${NXRT_CONFIG_DOCS}
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/experimental.cmake"
    COMMENT "Listing the experimental features" VERBATIM)
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/diag/experimental.cpp" PROPERTIES OBJECT_DEPENDS "${NXRT_EXPERIMENTAL_INC}")
target_sources(nxrt PRIVATE "${NXRT_EXPERIMENTAL_INC}")
target_include_directories(nxrt PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
include(cmake/media_deps.cmake)   # FFmpeg (Linux movies), libvpx and dav1d for the Switch 2 video decoders

# nxrt::os tests (tests/os): a standalone executable that needs only the os layer, so it builds on Linux while the rest of the runtime
# is ported. Always built on Linux; on Windows it comes with NXRT_BUILD_TESTS.
if(NXRT_LINUX OR NXRT_BUILD_TESTS)
    enable_testing()
    file(GLOB NXRT_OS_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/os/*.cpp")
    add_executable(nxrt_os_tests ${NXRT_OS_TEST_SOURCES})
    target_include_directories(nxrt_os_tests PRIVATE tests include)
    # the os layer alone, not the whole runtime: its sources are the nxrt ones under src/os/<platform>
    file(GLOB NXRT_OS_IMPL CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/os/${NXRT_OS_IMPL_DIR}/*.cpp")
    target_sources(nxrt_os_tests PRIVATE ${NXRT_OS_IMPL})
    target_link_libraries(nxrt_os_tests PRIVATE $<$<BOOL:${NXRT_LINUX}>:dl pthread>)
    # tests/os/test_os_tz.cpp: the host time zone rule (services/timezone.cpp needs only the standard library)
    target_sources(nxrt_os_tests PRIVATE src/services/timezone.cpp)
    target_include_directories(nxrt_os_tests PRIVATE src/services)
    # tests/os/test_os_mod.cpp loads this code mod (a shared object with the NXMOD_EXPORT entry points, symbols hidden otherwise)
    add_library(nxrt_test_mod MODULE tests/os_fixtures/test_mod.cpp)
    set_target_properties(nxrt_test_mod PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
    target_include_directories(nxrt_test_mod PRIVATE include "${NXRT_RECOMP_INCLUDE}")
    target_include_directories(nxrt_os_tests PRIVATE "${NXRT_RECOMP_INCLUDE}")
    add_dependencies(nxrt_os_tests nxrt_test_mod)
    target_compile_definitions(nxrt_os_tests PRIVATE NXRT_TEST_MOD_PATH="$<TARGET_FILE:nxrt_test_mod>")
    set(NXRT_OS_GROUPS "")
    foreach(src ${NXRT_OS_TEST_SOURCES})
        file(STRINGS "${src}" lines REGEX "^NXTEST_GROUP\\(")
        foreach(l ${lines})
            string(REGEX REPLACE "^NXTEST_GROUP\\(([a-z0-9_]+)\\).*$" "\\1" g "${l}")
            list(APPEND NXRT_OS_GROUPS ${g})
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES NXRT_OS_GROUPS)
    foreach(g ${NXRT_OS_GROUPS})
        add_test(NAME ${g} COMMAND nxrt_os_tests ${g} WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(${g} PROPERTIES TIMEOUT 60)
    endforeach()
    message(STATUS "nxrt os test groups: ${NXRT_OS_GROUPS}")
endif()

# Media tests (tests/media): the FFmpeg decode layer and dav1d, standalone like the os tests. Their fixtures come from the system `ffmpeg`
# command at test time; a case skips when it cannot encode the codec. Linux only (Windows plays movies through Media Foundation).
if(NXRT_LINUX AND NXRT_FFMPEG)
    enable_testing()
    file(GLOB NXRT_MEDIA_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/media/*.cpp")
    if(NOT NXRT_LIBVPX_FOUND)
        list(FILTER NXRT_MEDIA_TEST_SOURCES EXCLUDE REGEX "test_media_libvpx")
    endif()
    # Like the player, the tests load FFmpeg with dlopen (src/media/ffmpeg_dl.cpp over the posix dynlib), so they exercise that path too.
    add_executable(nxrt_media_tests ${NXRT_MEDIA_TEST_SOURCES} tests/os/os_test_main.cpp src/media/movie_ffmpeg_decode.cpp src/media/ffmpeg_dl.cpp
                   src/os/posix/dynlib.cpp)
    target_include_directories(nxrt_media_tests PRIVATE tests include)
    target_include_directories(nxrt_media_tests SYSTEM PRIVATE ${NXRT_FFMPEG_LIBS_INCLUDE_DIRS})
    target_link_libraries(nxrt_media_tests PRIVATE ${CMAKE_DL_LIBS} pthread)
    if(NXRT_DAV1D)
        target_link_libraries(nxrt_media_tests PRIVATE nxrt_dav1d)
        target_compile_definitions(nxrt_media_tests PRIVATE NXRT_DAV1D_ASM_BUILT=$<BOOL:${NXRT_DAV1D_ASM}>)
    endif()
    set(NXRT_MEDIA_GROUPS media_ffmpeg)
    if(NXRT_LIBVPX_FOUND)
        target_link_libraries(nxrt_media_tests PRIVATE nxrt_libvpx)
        list(APPEND NXRT_MEDIA_GROUPS media_libvpx)
    endif()
    if(NXRT_DAV1D)
        list(APPEND NXRT_MEDIA_GROUPS media_dav1d)
    else()
        list(FILTER NXRT_MEDIA_TEST_SOURCES EXCLUDE REGEX "test_media_dav1d")
    endif()
    foreach(g ${NXRT_MEDIA_GROUPS})
        add_test(NAME ${g} COMMAND nxrt_media_tests ${g} WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(${g} PROPERTIES TIMEOUT 120)
    endforeach()
    message(STATUS "nxrt media test groups: ${NXRT_MEDIA_GROUPS}")
endif()

# Linux crash-path check: a forked child fails on purpose and the crash handler's report is read back (tests/linux/crash_check.cpp). It links
# the nxrt library only, so it runs before the rest of the runtime (and nxrt_tests) is ported.
if(NXRT_LINUX)
    add_executable(nxrt_crash_check tests/linux/crash_check.cpp)
    target_link_libraries(nxrt_crash_check PRIVATE nxrt)
    add_test(NAME crash_linux COMMAND nxrt_crash_check WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(crash_linux PROPERTIES TIMEOUT 120)

    # Guest address space and kernel check (tests/linux/mem_kernel_check.cpp): heap modes, write tracker faults, unmapped accesses, sync
    # objects and kernel waits against the nxrt library alone.
    add_executable(nxrt_mem_check tests/linux/mem_kernel_check.cpp)
    target_link_libraries(nxrt_mem_check PRIVATE nxrt)
    add_test(NAME mem_kernel_linux COMMAND nxrt_mem_check WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(mem_kernel_linux PROPERTIES TIMEOUT 180)
endif()

if(NXRT_BUILD_TESTS)
    enable_testing()
    file(GLOB NXRT_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp")
    if(NXRT_LINUX)
        include(cmake/linux_pending_tests.cmake)   # NXRT_LINUX_TESTS_PENDING: test sources that wait for another slice's headers
        foreach(_p ${NXRT_LINUX_TESTS_PENDING})
            list(REMOVE_ITEM NXRT_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/${_p}")
        endforeach()
    endif()
    # The tests of the test game's own runtime-side code (games/<id>/tests/core) run in the same executable.
    if(NXRT_TEST_GAME)
        file(GLOB NXRT_GAME_CORE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/games/${NXRT_TEST_GAME}/tests/core/*.cpp")
        list(APPEND NXRT_TEST_SOURCES ${NXRT_GAME_CORE_TEST_SOURCES})
    endif()
    add_executable(nxrt_tests ${NXRT_TEST_SOURCES})
    target_include_directories(nxrt_tests PRIVATE tests)
    # nxrt calls into the graphics shell (switch2.cpp: HDR metadata, tt_core.cpp: screenshot writes), so the tests link it when it is built
    target_link_libraries(nxrt_tests PRIVATE nxrt $<TARGET_NAME_IF_EXISTS:nxrt_gfx>)
    target_compile_definitions(nxrt_tests PRIVATE NXRT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    # A linker map next to the exe: the crash handler and the watchdog name host code from it. Keep host allocations low
    # (HIGHENTROPYVA:NO) so the guest ranges at 0x71_0000_0000 and up are free; a 64 MiB main stack.
    if(WIN32)
        target_link_options(nxrt_tests PRIVATE /MAP /STACK:67108864 /HIGHENTROPYVA:NO /DEBUG)
    else()
        # Linux: the 64 MiB stack is the test thread's (tests/test_main.cpp creates it), so no stack option; the guest ranges at 0x71_0000_0000
        # and up are free in a Linux process without a high-entropy switch. --export-dynamic keeps the executable's symbols in the dynamic
        # table, so dladdr (the crash handler, the watchdog dump) names host code the way the linker map does on Windows.
        # -no-pie: the static data and the brk heap stay below 39 bits, where the tests' IPC buffer descriptors can reach them (test_main.cpp).
        target_link_options(nxrt_tests PRIVATE -rdynamic -no-pie)
    endif()

    # One CTest entry per test group; the group names are listed by `nxrt_tests --list`. The list is read at configure
    # time from the NXTEST_GROUP lines of the test sources so that CMake needs no edit when a group is added.
    set(NXRT_GROUPS "")
    foreach(src ${NXRT_TEST_SOURCES})
        file(STRINGS "${src}" lines REGEX "^NXTEST_GROUP\\(")
        foreach(l ${lines})
            string(REGEX REPLACE "^NXTEST_GROUP\\(([a-z0-9_]+)\\).*$" "\\1" g "${l}")
            list(APPEND NXRT_GROUPS ${g})
        endforeach()
    endforeach()
    list(REMOVE_DUPLICATES NXRT_GROUPS)
    foreach(g ${NXRT_GROUPS})
        add_test(NAME ${g} COMMAND nxrt_tests ${g} WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(${g} PROPERTIES TIMEOUT 120)
    endforeach()
    message(STATUS "nxrt test groups: ${NXRT_GROUPS}")

    # Lifted-code integration tests (tests/lift): need the recompiler, its Python environment and the AArch64 clang.
    option(NXRT_BUILD_LIFT_TESTS "Lift test programs with nxrecomp and run them on the runtime (CTest entries lift_*)" ON)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tools/.venv/Scripts/python.exe" OR EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../tools/.venv/bin/python")
        set(_nxrt_have_venv ON)
    else()
        set(_nxrt_have_venv OFF)
    endif()
    if(NXRT_BUILD_LIFT_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../recomp/cmake/NxRecomp.cmake" AND _nxrt_have_venv)
        add_subdirectory(tests/lift)
    else()
        message(STATUS "nxrt: lifted-code integration tests (tests/lift) are off: ../recomp or ../tools/.venv not found")
    endif()
endif()

if(NXRT_BUILD_GFX)
    include(cmake/gfx.cmake)
    if(NXRT_LINUX)
        # the SDL3 audio sink (src/services/audio_sdl.cpp, audio_devices.cpp) uses the SDL3 the graphics shell builds; without the shell
        # (NXRT_BUILD_GFX=OFF) the sink reports itself unavailable and the null sink plays
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_SDL_AUDIO=1)
        target_link_libraries(nxrt PRIVATE SDL3::SDL3-static)
    endif()
endif()

if(NXRT_BUILD_GAMES)
    foreach(_game ${NXRT_GAMES})
        add_subdirectory(games/${_game})
    endforeach()
endif()
# The launcher's branding and factory settings: the data part of one game module and its launcher.rc (version info, manifest). Without that
# module the launcher builds unbranded, with no resources.
if(TARGET mpr_launcher AND TARGET nxrt_game_${NXRT_LAUNCHER_GAME}_data)
    target_sources(mpr_launcher PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/games/${NXRT_LAUNCHER_GAME}/launcher.rc")
    target_link_libraries(mpr_launcher PRIVATE nxrt_game_${NXRT_LAUNCHER_GAME}_data)
    target_compile_definitions(mpr_launcher PRIVATE NXRT_LAUNCHER_GAME_REGISTER=nxrt_register_game_${NXRT_LAUNCHER_GAME}_data)
    target_link_options(mpr_launcher PRIVATE /MANIFEST:NO)   # launcher.rc carries the manifest
endif()
# Each test executable registers the most of the test game it links: the data part (launcher tests), the core part (runtime tests), the whole
# module (graphics tests). tests/test_main.cpp calls NXRT_TEST_GAME_REGISTER before the first test.
if(NXRT_BUILD_TESTS AND NXRT_TEST_GAME)
    set(_g "${NXRT_TEST_GAME}")
    foreach(pair "nxrt_tests;nxrt_game_${_g}_core;nxrt_register_game_${_g}_core" "nxrt_gfx_tests;nxrt_game_${_g};nxrt_register_game_${_g}"
                 "mpr_launcher_tests;nxrt_game_${_g}_data;nxrt_register_game_${_g}_data")
        list(GET pair 0 exe)
        list(GET pair 1 lib)
        list(GET pair 2 fn)
        if(TARGET ${exe} AND TARGET ${lib})
            target_link_libraries(${exe} PRIVATE ${lib})
            target_compile_definitions(${exe} PRIVATE NXRT_TEST_GAME_REGISTER=${fn})
        endif()
    endforeach()
endif()
