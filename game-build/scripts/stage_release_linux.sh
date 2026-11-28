#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Lays out tools/build of the Linux player package in a folder (what make-release.ps1 does for the Windows zip), so fefw_build.py can be
# run here as the player's PC runs it: sdk/ from build_fefw_rt.sh, the lifter, dump_hashes.json, nso_unpack.py. zig is not copied: set
# FEFW_ZIG (a system Zig for development); python is the repo's tools/.venv.
#   game-build/scripts/stage_release_linux.sh <sdk folder> <out folder>
set -euo pipefail
[ $# -eq 2 ] || { echo "usage: $0 <sdk folder> <out folder>" >&2; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SDK=$(realpath "$1") OUT=$(realpath -m "$2")
B=$OUT/tools/build
rm -rf "$B"
mkdir -p "$B/recomp/games/fefw" "$B/recomp/include"
cp -r "$SDK" "$B/sdk"
cp "$ROOT/game-build/release/fefw_build.py" "$ROOT/game-build/release/dump_hashes.json" "$ROOT/tools/nso/nso_unpack.py" "$B/"
cp "$ROOT/recomp/LICENSE" "$B/recomp/LICENSE"
rsync -a --exclude __pycache__ --exclude '*.pyc' "$ROOT/recomp/nxrecomp" "$B/recomp/"
rsync -a "$ROOT/recomp/include/nxrecomp" "$B/recomp/include/"
for f in CMakeLists.txt config.py main.sites hot.txt inline.txt; do cp "$ROOT/recomp/games/fefw/$f" "$B/recomp/games/fefw/$f"; done
echo "staged $B"
