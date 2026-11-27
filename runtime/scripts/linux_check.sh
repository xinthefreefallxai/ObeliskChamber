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
#   CXX=clang++ JOBS=8 VERBOSE=1 scripts/linux_check.sh ...   (VERBOSE=1 prints the compiler errors of failing files)
#
# Exit status: 0 when every checked file compiles, 1 otherwise. Syntax only (-fsyntax-only): it needs no libraries and no ninja.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
rt="$(cd "$here/.." && pwd)"
cxx="${CXX:-clang++}"
jobs="${JOBS:-$(nproc)}"
mode=files
files=()
for a in "$@"; do
    case "$a" in
        --all) mode=all ;;
        --regen) mode=regen ;;
        --tests) mode=tests ;;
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

if [ "$mode" = tests ]; then
    mapfile -t files < <(cd "$rt" && { find src/testtools games -maxdepth 3 -name '*.cpp' -not -path 'games/*/tests/gfx/*' ; ls tests/*.cpp; \
                                       find tests/data tests/fixture tests/sites tests/tools games/*/tests -name '*.cpp' 2>/dev/null; } | sort -u)
elif [ "$mode" != files ]; then
    mapfile -t files < <(cd "$rt" && find src -name '*.cpp' -not -path 'src/gfx/*' -not -path 'src/os/win/*' | sort)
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
    echo "set(NXRT_LINUX_PENDING"
    grep '^FAIL' <<<"$results" | cut -d' ' -f2 | sort | sed 's/^/    /'
    echo ")"
fi
[ "$fail" -eq 0 ]
