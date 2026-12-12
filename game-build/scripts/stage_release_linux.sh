#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Lays out the tools of the native Linux build in a folder (what make-release.ps1 does for the Windows zip), so setup.py and fefw_build.py run
# here as they do for a player: tools/build (the sdk from build_fefw_rt.sh, the lifter, dump_hashes.json, nso_unpack.py,
# fefw_build.py, setup.py), tools/shaders (extract_corpus.py, lighting_edit.py), tools/spirv_harness (the translator, when a folder is given),
# fonts/ and locales/, and the licences as make-release.ps1 lays them out (LICENSE.txt and LEGAL.txt at the top; licenses/ with
# THIRD_PARTY_NOTICES.md, BUNDLED_TOOLS.txt, the Ryujinx and DejaVu licences and the texts of the third-party code compiled into
# libfefw_rt.a, which build_fefw_rt.sh puts in <sdk>/licenses). zig is not copied: setup.py takes FEFW_ZIG or the zig on PATH. Python is the repo's tools/.venv (or any 3.13 with
# recomp/requirements.txt).
#   game-build/scripts/stage_release_linux.sh <sdk folder> <out folder> [<harness folder>]
#   <out>/tools/.venv/bin/python is not made: run  tools/.venv/bin/python -I <out>/tools/build/setup.py --game <.nup or dump> --install <dir>
set -euo pipefail
[ $# -ge 2 ] || { echo "usage: $0 <sdk folder> <out folder> [<harness folder>]" >&2; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SDK=$(realpath "$1") OUT=$(realpath -m "$2")
[ -d "$SDK/licenses" ] || { echo "$SDK/licenses is missing: make the sdk again with build_fefw_rt.sh" >&2; exit 1; }
B=$OUT/tools/build
rm -rf "$B" "$OUT/tools/shaders" "$OUT/tools/spirv_harness" "$OUT/licenses"
mkdir -p "$B/recomp/games/fefw" "$B/recomp/include" "$OUT/tools/shaders" "$OUT/fonts" "$OUT/locales" "$OUT/licenses"
cp -r "$SDK" "$B/sdk"
mv "$B/sdk/licenses/"* "$OUT/licenses/"
rmdir "$B/sdk/licenses"
cp "$ROOT/LICENSE" "$OUT/LICENSE.txt"
cp "$ROOT/LEGAL.md" "$OUT/LEGAL.txt"
cp "$ROOT/runtime/THIRD_PARTY_NOTICES.md" "$OUT/licenses/THIRD_PARTY_NOTICES.md"
cp "$ROOT/game-build/release/BUNDLED_TOOLS-linux.txt" "$OUT/licenses/BUNDLED_TOOLS.txt"
cp "$ROOT/tools/shaders/licenses/LICENSE.Ryubing.MIT" "$OUT/licenses/LICENSE.Ryujinx.MIT.txt"
cp "$ROOT/runtime/assets/fonts/LICENSE-DejaVu.txt" "$OUT/licenses/LICENSE.DejaVu.txt"
cp "$ROOT/game-build/release/fefw_build.py" "$ROOT/game-build/release/setup.py" "$ROOT/game-build/release/dump_hashes.json" \
   "$ROOT/tools/nso/nso_unpack.py" "$B/"
cp "$ROOT/recomp/LICENSE" "$B/recomp/LICENSE"
rsync -a --exclude __pycache__ --exclude '*.pyc' "$ROOT/recomp/nxrecomp" "$B/recomp/"
rsync -a "$ROOT/recomp/include/nxrecomp" "$B/recomp/include/"
for f in CMakeLists.txt config.py main.sites hot.txt inline.txt; do cp "$ROOT/recomp/games/fefw/$f" "$B/recomp/games/fefw/$f"; done
cp "$ROOT/tools/shaders/ampere/extract_corpus.py" "$ROOT/tools/shaders/lighting_edit.py" "$OUT/tools/shaders/"
[ -f "$ROOT/runtime/assets/fonts/DejaVuSans.ttf" ] && cp "$ROOT/runtime/assets/fonts/DejaVuSans.ttf" "$OUT/fonts/" || true
cp "$ROOT"/locales/*.ini "$OUT/locales/" 2>/dev/null || true
if [ $# -ge 3 ]; then cp -a "$(realpath "$3")" "$OUT/tools/spirv_harness"; fi
echo "staged $OUT"
