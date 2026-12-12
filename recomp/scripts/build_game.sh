#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Linux twin of build_game.cmd: configure and build the module libraries of one game (games/<id>) with the system clang and Ninja.
#   recomp/scripts/build_game.sh <id> [extra ninja args, e.g. -j 20 | -k 0 | <id>_sdk]
# Environment: NX_JOBS (default 8) = compile processes; NX_BUILD (default <root>/work/build/<id>); NX_EXTRA_FLAGS (docs/PGO.md);
# FEFW_EXEFS etc. are read by the game's CMakeLists. sccache is used when it is installed (unless NX_NO_SCCACHE is set).
set -euo pipefail
if [ $# -lt 1 ]; then echo "usage: build_game.sh <id> [ninja args]" >&2; exit 2; fi
GAME=$1; shift
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
[ -f "$HERE/../games/$GAME/CMakeLists.txt" ] || { echo "no game folder games/$GAME" >&2; exit 2; }
NX_BUILD=${NX_BUILD:-$ROOT/work/build/$GAME}
NX_JOBS=${NX_JOBS:-8}
launcher=()
if [ -z "${NX_NO_SCCACHE:-}" ] && command -v sccache >/dev/null; then
    export SCCACHE_DIR=${SCCACHE_DIR:-$ROOT/work/build/sccache}
    launcher=(-DCMAKE_C_COMPILER_LAUNCHER=sccache -DCMAKE_CXX_COMPILER_LAUNCHER=sccache)
fi
cmake -S "$HERE/../games/$GAME" -B "$NX_BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ "${launcher[@]}" \
    -DNX_ROOT="$ROOT" -DNX_OPT_GNU=-O2 "-DNX_EXTRA_FLAGS=${NX_EXTRA_FLAGS:-}" \
    ${FEFW_EXEFS:+-DFEFW_EXEFS="$FEFW_EXEFS"}
cmake --build "$NX_BUILD" --target "${GAME}_modules" -- -j "$NX_JOBS" "$@"
