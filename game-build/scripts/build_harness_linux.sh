#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The shader translator (tools/shaders/harness, Ryujinx's translator, MIT) as a self-contained linux-x64 program: no .NET install is needed
# to run it. The Ryujinx sources are the pinned revision (the same as launcher/src-tauri/src/setup.rs and make-release-linux.sh): cloned into
# work/refs/ryubing on first use (or RYUBING_DIR), the three projects staged into tools/shaders/third_party/ryubing (what
# tools/shaders/scripts/setup_ryujinx.ps1 does), then `dotnet publish`.
#   game-build/scripts/build_harness_linux.sh <out folder>        (stage_release_linux.sh puts it at tools/spirv_harness)
# Needs: git (first use), the .NET 10 SDK. Output: <out>/spirv_harness and its libraries.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <out folder>" >&2; exit 2; }
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
OUT=$(realpath -m "$1")
RYUBING_GIT=https://git.ryujinx.app/ryubing/ryujinx.git
RYUBING_COMMIT=a82350bb774f70fcbd41c9987bf67a3775409963

RYU=${RYUBING_DIR:-$ROOT/work/refs/ryubing}
if [ ! -d "$RYU/src" ]; then
    mkdir -p "$(dirname "$RYU")"
    git clone -q --filter=blob:none --no-checkout "$RYUBING_GIT" "$RYU"
    git -C "$RYU" checkout -q "$RYUBING_COMMIT"
fi
[ "$(git -C "$RYU" rev-parse HEAD 2>/dev/null || echo ?)" = "$RYUBING_COMMIT" ] || echo "note: $RYU is not at the tested revision $RYUBING_COMMIT" >&2
dst=$ROOT/tools/shaders/third_party/ryubing
mkdir -p "$dst/src"
for p in Ryujinx.Common Spv.Generator Ryujinx.Graphics.Shader; do rsync -a --delete --exclude obj --exclude bin "$RYU/src/$p/" "$dst/src/$p/"; done
for f in Directory.Build.props Directory.Packages.props global.json nuget.config LICENSE.txt; do cp "$RYU/$f" "$dst/$f"; done
# MSBuild reads environment variables as properties: a VERSION variable from the calling shell becomes the projects' $(Version)
unset VERSION VersionPrefix VersionSuffix PackageVersion
rm -rf "$OUT"
dotnet publish "$ROOT/tools/shaders/harness/SpirvHarness.csproj" -c Release -r linux-x64 --self-contained true -o "$OUT" \
    -p:DebugType=none -p:DebugSymbols=false -p:Deterministic=true "-p:PathMap=$ROOT=." > "$OUT.log" 2>&1 || { tail -30 "$OUT.log" >&2; exit 1; }
rm -f "$OUT.log"
"$OUT/spirv_harness" --help >/dev/null 2>&1 || [ $? -le 2 ] || { echo "the shader translator does not start" >&2; exit 1; }
echo "harness: $OUT"
