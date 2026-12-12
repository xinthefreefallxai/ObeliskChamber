#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Linux twin of build_fefw.ps1: configure + build the ELF ObeliskChamber into game-build/fefw/build/linux-release (runtime sources are
# compiled in; the six lifted libraries are imported from work/build/fefw, made by recomp/scripts/build_game.sh fefw).
#   game-build/scripts/build_fefw.sh [--clean] [--target <t>] [--build-dir <dir>] [--config Release|Debug] [-- extra cmake args]
# Environment: FEFW_LIB_DIR (the libraries), NX_JOBS (default 10), NX_RT_FLAGS (extra compiler flags of the runtime, docs/PGO.md).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
SRC=$ROOT/fefw
CONFIG=Release TARGET=fefw CLEAN=0 BD=""
EXTRA=()
while [ $# -gt 0 ]; do
    case $1 in
        --clean) CLEAN=1 ;;
        --target) TARGET=$2; shift ;;
        --build-dir) BD=$2; shift ;;
        --config) CONFIG=$2; shift ;;
        --) shift; EXTRA=("$@"); break ;;
        *) echo "unknown argument $1" >&2; exit 2 ;;
    esac
    shift
done
if [ -z "$BD" ]; then BD=$SRC/build/linux-$(echo "$CONFIG" | tr 'A-Z' 'a-z'); fi
case $BD in /*) ;; *) BD=$SRC/$BD ;; esac
[ "$CLEAN" = 1 ] && rm -rf "$BD"
LIBDIR=${FEFW_LIB_DIR:-$ROOT/../work/build/fefw}
launcher=()
if command -v sccache >/dev/null && [ -z "${NX_NO_SCCACHE:-}" ]; then
    export SCCACHE_DIR=${SCCACHE_DIR:-$ROOT/../work/build/sccache}
    launcher=(-DCMAKE_C_COMPILER_LAUNCHER=sccache -DCMAKE_CXX_COMPILER_LAUNCHER=sccache)
fi
cmake -S "$SRC" -B "$BD" -G Ninja -DCMAKE_BUILD_TYPE="$CONFIG" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ "${launcher[@]}" \
    -DFEFW_LIB_DIR="$LIBDIR" -DFEFW_RT_FLAGS="${NX_RT_FLAGS:-}" "${EXTRA[@]}"
cmake --build "$BD" --target "$TARGET" -j "${NX_JOBS:-10}"
# the site list the libraries were lifted with goes next to the ELF as ObeliskChamber.sites
if [ "$TARGET" = fefw ] && [ -f "$LIBDIR/main.sites" ]; then cp -f "$LIBDIR/main.sites" "$BD/ObeliskChamber.sites"; fi
