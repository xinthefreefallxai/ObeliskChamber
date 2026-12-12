#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Compiles runtime sources on Linux with the flags of the nxrt target and reports pass/fail per file: the acceptance check of a Linux
# porting slice. A source that compiles cleanly leaves cmake/linux_pending.cmake; the file is the list of what does not compile yet.
#
#   scripts/linux_check.sh [files...]      check the given files (paths relative to the current directory or to runtime/);
#                                          default: every file of cmake/linux_pending.cmake
#   scripts/linux_check.sh --all           check every nxrt source (src/**/*.cpp except src/gfx and src/os/win)
#   scripts/linux_check.sh --tests         check src/testtools, games/*/*.cpp and tests/*.cpp (not tests/{gfx,launcher,lift,os}) and print a
#                                          fresh cmake/linux_pending_tests.cmake on stdout. With a configured gfx build (NXRT_GFX_BUILD_DIR,
#                                          default build/linux-gfx) the game module's graphics files are checked against its dependencies
#   scripts/linux_check.sh --regen         like --all, then print a fresh linux_pending.cmake on stdout (the file is not rewritten)
#   scripts/linux_check.sh --gfx [files...]   check graphics-shell sources (src/gfx) with the include paths and defines of nxrt_gfx: needs a
#                                          configured build with -DNXRT_BUILD_GFX=ON (dependency sources in <build>/_deps, NXRT_GFX_BUILD_DIR,
#                                          default build/linux-gfx). Default files: every src/gfx source except the vendor upscalers
#                                          (NXRT_VENDOR_UPSCALERS=1 in the environment checks those too) and the files of
#                                          cmake/linux_pending_gfx.cmake. With --all/--regen the gfx list is checked too.
#   scripts/linux_check.sh --nvn [--regen]    like --gfx, for the NVN front end (src/gfx/nvn/*.cpp); with --regen it prints a fresh
#                                          cmake/linux_pending_gfx.cmake (the NVN slice removes the files it ports from that list)
#   CXX=clang++ JOBS=8 VERBOSE=1 scripts/linux_check.sh ...   (VERBOSE=1 prints the compiler errors of failing files)
#
# Exit status: 0 when every checked file compiles, 1 otherwise. Syntax only (-fsyntax-only): it needs no libraries and no ninja.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
cxx="${CXX:-clang++}"
jobs="${JOBS:-$(nproc)}"
mode=files
gfx=0
nvn=0
files=()
for a in "$@"; do
    case "$a" in
        --all) mode=all ;;
        --regen) mode=regen ;;
        --tests) mode=tests ;;
        --gfx) gfx=1 ;;
        --nvn) gfx=1; nvn=1 ;;
        *) files+=("$a") ;;
    esac
done

# --tests: the game module's graphics files need the dependency headers of a configured gfx build; use them when there are some
if [ "$mode" = tests ] && [ -d "${NXRT_GFX_BUILD_DIR:-$rt/../build/linux-gfx}/_deps/sdl3-src/include" ]; then gfx=1; fi

# the generated ini-key list (src/diag/config.cpp) is written by a configured build; fall back to an empty list
gen="$(mktemp -d)"
trap 'rm -rf "$gen"' EXIT
if [ -f "${NXRT_BUILD_DIR:-$rt/../build/linux}/generated/config_keys.inc" ]; then
    cp "${NXRT_BUILD_DIR:-$rt/../build/linux}/generated/config_keys.inc" "$gen/config_keys.inc"
else
    : > "$gen/config_keys.inc"
fi

flags=(-std=c++20 -fsyntax-only -fPIC -pthread -Wall -Wno-unused-parameter -Wno-missing-field-initializers
       -Wno-cast-function-type-mismatch -Wno-cast-function-type-strict -Wno-language-extension-token
       -DNXRT_HAVE_LIBVPX=0 -DNXRT_HAVE_DAV1D=0 -DNXRT_DAV1D_ASM_BUILT=0
       -I"$rt/include" -I"$rt/../recomp/include" -I"$gen" -I"$rt/third_party/dav1d/include")

if [ "$gfx" = 1 ]; then
    gb="${NXRT_GFX_BUILD_DIR:-$rt/../build/linux-gfx}"
    deps="$gb/_deps"
    if [ ! -d "$deps/sdl3-src/include" ]; then
        echo "linux_check: --gfx needs a configured gfx build ($gb/_deps missing): cmake -S runtime -B build/linux-gfx -DNXRT_BUILD_GFX=ON ..." >&2
        exit 2
    fi
    tools="$rt/../tools"
    vendor="${NXRT_VENDOR_UPSCALERS:-0}"
    flags+=(-DNXRT_VENDOR_UPSCALERS="$vendor" -DVMA_STATIC_VULKAN_FUNCTIONS=0 -DVMA_DYNAMIC_VULKAN_FUNCTIONS=1 -DVK_NO_PROTOTYPES
            -DIMGUI_IMPL_VULKAN_USE_VOLK
            -I"$rt/src/gfx" -I"$rt/src/gfx/nvn" -I"$rt/src/gfx/nvn/third_party" -I"$tools/tiling/include" -I"$tools/textures/include"
            -isystem "$deps/volk-src" -isystem "$deps/vulkan_headers-src/include" -isystem "$deps/vma-src/include"
            -isystem "$deps/imgui-src" -isystem "$deps/imgui-src/backends" -isystem "$deps/sdl3-src/include" -isystem "$deps/zstd-src/lib")
fi

gfx_default() {
    local pending=""
    [ -f "$rt/cmake/linux_pending_gfx.cmake" ] && pending="$(sed -n 's/^[[:space:]]*"\{0,1\}\(src\/[^"[:space:]]*\.cpp\)"\{0,1\}[[:space:]]*$/\1/p' "$rt/cmake/linux_pending_gfx.cmake")"
    (cd "$rt" && find src/gfx -name '*.cpp' -not -path 'src/gfx/nvn/*' | sort) | while read -r f; do
        case "$f" in
            src/gfx/extras/win_display.cpp) continue ;;   # DXGI twin: Windows only (win_display_sdl.cpp here)
            src/gfx/extras/nvn_gpu_stub.cpp) continue ;;
        esac
        if [ "${NXRT_VENDOR_UPSCALERS:-0}" = 1 ]; then
            [ "$f" = src/gfx/extras/vendor_stubs.cpp ] && continue
        else
            case "$f" in src/gfx/extras/temporal_ffx.cpp|src/gfx/extras/framegen_ffx.cpp|src/gfx/extras/ffx_files.cpp|src/gfx/extras/temporal_xess.cpp|src/gfx/extras/temporal_dlss.cpp) continue ;; esac
        fi
        grep -qxF "$f" <<<"$pending" || echo "$f"
    done
}

# FFmpeg headers for src/media/movie_ffmpeg*.cpp (Fedora keeps them under /usr/include/ffmpeg): from pkg-config when it knows them
if ffcf="$(pkg-config --cflags libavformat libavcodec libavutil libswresample libswscale 2>/dev/null)" && [ -n "$ffcf" ]; then
    read -r -a ffflags <<<"$ffcf"
    flags+=("${ffflags[@]}")
fi

if [ "$mode" = tests ]; then
    mapfile -t files < <(cd "$rt" && { find src/testtools games -maxdepth 3 -name '*.cpp' -not -path 'games/*/tests/gfx/*' ; ls tests/*.cpp; \
                                       find tests/data tests/fixture tests/sites tests/tools games/*/tests -name '*.cpp' 2>/dev/null; } | sort -u)
elif [ "$nvn" = 1 ] && [ ${#files[@]} -eq 0 ]; then
    mapfile -t files < <(cd "$rt" && find src/gfx/nvn -name '*.cpp' -not -name nvn_gpu_stub.cpp | sort)
elif [ "$gfx" = 1 ] && [ "$mode" = files ] && [ ${#files[@]} -eq 0 ]; then
    mapfile -t files < <(gfx_default)
elif [ "$mode" != files ]; then
    mapfile -t files < <(cd "$rt" && find src -name '*.cpp' -not -path 'src/gfx/*' -not -path 'src/os/win/*' -not -name movie_mf.cpp | sort)
    [ "$gfx" = 1 ] && mapfile -t -O "${#files[@]}" files < <(gfx_default)
elif [ ${#files[@]} -eq 0 ]; then
    mapfile -t files < <(sed -n 's/^[[:space:]]*"\{0,1\}\(src\/[^"[:space:]]*\.cpp\)"\{0,1\}[[:space:]]*$/\1/p' "$rt/cmake/linux_pending.cmake")
fi
if [ ${#files[@]} -eq 0 ]; then
    echo "linux_check: no files to check"
    exit 0
fi

# normalise to paths relative to runtime/
norm() {
    local f="$1"
    [ -f "$f" ] && f="$(realpath "$f")" || f="$(realpath -m "$rt/$f")"
    echo "${f#"$rt"/}"
}
rel=()
for f in "${files[@]}"; do rel+=("$(norm "$f")"); done

out="$(mktemp -d)"
trap 'rm -rf "$gen" "$out"' EXIT
export cxx rt out
export flags_str="${flags[*]}"   # arrays do not cross xargs: the flag string is re-split (no flag contains a space)
check_one() {
    local f="$1" log="$out/$(echo "$1" | tr '/' '_').log" extra=""
    # test and game sources get the include directories and definitions their CMake targets add
    case "$f" in
        tests/*) extra="-I$rt/tests -DNXRT_TEST_DATA_DIR=\"$rt/tests/data\"" ;;
        games/*) extra="-I$rt/games -I$rt/games/ObeliskChamber -I$rt/src/gfx -I$rt/src/gfx/play" ;;
    esac
    # shellcheck disable=SC2086
    if (cd "$rt" && "$cxx" $flags_str $extra "$f" -o /dev/null) >"$log" 2>&1; then
        echo "PASS $f"
    else
        echo "FAIL $f"
    fi
}
export -f check_one
results="$(printf '%s\n' "${rel[@]}" | xargs -P "$jobs" -I{} bash -c 'check_one {}' | sort -k2)"
echo "$results"
pass=$(grep -c '^PASS' <<<"$results" || true)
fail=$(grep -c '^FAIL' <<<"$results" || true)
echo "linux_check: $pass passed, $fail failed (of ${#rel[@]})"
if [ "${VERBOSE:-0}" = 1 ]; then
    for f in $(grep '^FAIL' <<<"$results" | cut -d' ' -f2); do
        echo "--- $f"
        grep -E 'error' "$out/$(echo "$f" | tr '/' '_').log" | head -3
    done
fi
if [ "$mode" = tests ]; then
    echo
    echo "# SPDX-License-Identifier: GPL-3.0-or-later"
    echo "set(NXRT_LINUX_TESTS_PENDING"
    grep '^FAIL' <<<"$results" | cut -d' ' -f2 | sort | sed 's/^/    /'
    echo ")"
fi
if [ "$mode" = regen ]; then
    echo
    echo "# SPDX-License-Identifier: GPL-3.0-or-later"
    if [ "$nvn" = 1 ]; then echo "set(NXRT_LINUX_GFX_PENDING"; else echo "set(NXRT_LINUX_PENDING"; fi
    grep '^FAIL' <<<"$results" | cut -d' ' -f2 | sort | sed 's/^/    /'
    echo ")"
fi
[ "$fail" -eq 0 ]
