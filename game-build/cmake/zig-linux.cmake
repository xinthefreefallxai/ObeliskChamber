# SPDX-License-Identifier: GPL-3.0-or-later
# CMake toolchain: Zig (zig cc / zig c++, Clang front end, its own libc++ linked statically) for x86_64 Linux with a glibc 2.31 floor.
# Used for the release runtime (libfefw_rt.a, game-build/scripts/build_fefw_rt.sh) and for the runtime tests under Zig (build/linux-zig); the
# player-side compile in game-build/release/fefw_build.py uses the same target. Pass -DCMAKE_TOOLCHAIN_FILE=<this file>.
#   FEFW_ZIG        path of the zig executable (default: zig from PATH; the release pins 0.17.0, a system zig 0.15.2 works for development)
#   FEFW_ZIG_TARGET target triple (default x86_64-linux-gnu.2.31)
# Not set here: -mcpu. Zig's default for x86_64 is the baseline, which is what the runtime in a package must be.
# System headers of libraries SDL3 loads at run time (X11, Wayland, xkbcommon, PipeWire, Pulse, ALSA, ...) come from FEFW_SYS_HEADERS, a folder
# of symlinks made by build_fefw_rt.sh (never /usr/include itself: Zig brings its own glibc headers and the system's must not shadow them).
# The host is x86_64 Linux too, so this is not a cross build for CMake (no CMAKE_SYSTEM_NAME here): ctest and the generators that run on the
# host work as with the system compiler; only the compilers change.
if(NOT FEFW_ZIG)
    if(DEFINED ENV{FEFW_ZIG})
        set(FEFW_ZIG "$ENV{FEFW_ZIG}")
    else()
        find_program(FEFW_ZIG zig REQUIRED)
    endif()
endif()
set(ENV{ZIG} "${FEFW_ZIG}")
set(_zd "${CMAKE_CURRENT_LIST_DIR}/zig")
set(CMAKE_C_COMPILER "${_zd}/zig-cc")
set(CMAKE_CXX_COMPILER "${_zd}/zig-c++")
set(CMAKE_AR "${_zd}/zig-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_zd}/zig-ranlib" CACHE FILEPATH "")
set(CMAKE_ASM_COMPILER "${_zd}/zig-cc")
# zig cc makes __DATE__/__TIME__ an error (-Werror=date-time); the About page prints the build time as the Windows build does.
# zig cc also turns UBSan on below -O2 (the lifted code of the lift tests is compiled at -O1: its trapping/diagnostic instrumentation changes
# results and needs a runtime nothing links); no code of ours is built with it.
set(_fefw_flags "-Wno-date-time -fno-sanitize=undefined -g0")   # -g0: zig cc writes DWARF by default (a 260 MB archive), the release has none
if(FEFW_SYS_HEADERS)
    string(APPEND _fefw_flags " -idirafter ${FEFW_SYS_HEADERS}")
endif()
set(CMAKE_C_FLAGS_INIT "${_fefw_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_fefw_flags}")
# Zig 0.17's glibc headers declare posix_spawn_file_actions_addchdir (glibc 2.35) whatever the target version, so SDL's check finds it and
# the 2.31 floor breaks. The _np spelling (glibc 2.29) is the one that stays.
set(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR 0 CACHE INTERNAL "glibc 2.35 symbol: above the 2.31 floor")
# CMake 3.31+ asks the linker for --dependency-file when it is lld; zig's driver does not pass that on.
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
# The lifted code of the lift tests (tests/lift) is built as the release's default "fma" variant (fefw_build.py CPU_VARIANTS): SSE4.2, FMA3.
# Baseline x86-64 would call Zig's compiler_rt for fma/fmaf (not exact, see game-build/fefw/src/fefw_fma.c) and floor/ceil/trunc (which leave a
# signalling NaN's sign alone where the guest and roundss return the quiet NaN); the test machine needs FMA3.
set(FEFW_ZIG_LIFT_FLAGS -msse4.2 -mfma)
