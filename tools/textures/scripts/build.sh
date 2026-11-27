#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Configure + build astc2bc7 (library and CLI) with CMake + Ninja + clang: the POSIX twin of build.ps1.
#   tools/textures/scripts/build.sh [--clean] [--ispc] [--build-dir DIR] [--jobs N]
# Default: bc7e translated to C++ (src/bc7e_cpp.cpp), astcenc's decoder linked in (no ISPC, no shared libraries). The runtime builds the same
# from source when no ISPC build exists, so this script is for the CLI and for checking the sources. --ispc: bc7e.ispc through an ISPC compiler
# found on PATH (or -DA2B_ISPC via CMAKE_ARGS) plus the astcenc decoder as libastcdec-*-shared.so (untested on Linux; roughly 3 to 4 times faster).
# Needs third_party/ (scripts/fetch_third_party.sh). Output: tools/textures/build/release unless --build-dir.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/.." && pwd)"
build="$root/build/release"
bc7e=cpp
clean=0
jobs="${NX_JOBS:-$(nproc)}"
while [ $# -gt 0 ]; do
    case "$1" in
        --clean) clean=1 ;;
        --ispc) bc7e=ispc ;;
        --build-dir) build="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"; shift ;;
        --jobs) jobs="$2"; shift ;;
        *) echo "build.sh: unknown argument $1" >&2; exit 2 ;;
    esac
    shift
done
[ "$clean" = 1 ] && rm -rf "$build"
# shellcheck disable=SC2086
cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DA2B_BC7E="$bc7e" ${CMAKE_ARGS:-}
cmake --build "$build" -j "$jobs"
echo "built: $build/astc2bc7 ($bc7e)"
