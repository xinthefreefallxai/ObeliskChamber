#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# The shader translator (tools/shaders/harness over tools/shaders/translate, our own translator; see tools/shaders/README.md) as a
# self-contained linux-x64 program: no .NET install is needed to run it. The same `dotnet publish` as make-release-linux.sh, into a folder
# of its own, started empty (no stale libraries of an older translator).
#   game-build/scripts/build_harness_linux.sh <out folder>        (stage_release_linux.sh puts it at tools/spirv_harness)
# Needs: the .NET 10 SDK. Output: <out>/spirv_harness and its libraries.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 <out folder>" >&2; exit 2; }
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
OUT=$(realpath -m "$1")

# MSBuild reads environment variables as properties: a VERSION variable from the calling shell becomes the projects' $(Version)
unset VERSION VersionPrefix VersionSuffix PackageVersion
rm -rf "$OUT"
dotnet publish "$ROOT/tools/shaders/harness/SpirvHarness.csproj" -c Release -r linux-x64 --self-contained true -o "$OUT" \
    -p:DebugType=none -p:DebugSymbols=false -p:Deterministic=true "-p:PathMap=$ROOT=." > "$OUT.log" 2>&1 || { tail -30 "$OUT.log" >&2; exit 1; }
rm -f "$OUT.log"
"$OUT/spirv_harness" --help >/dev/null 2>&1 || [ $? -le 2 ] || { echo "the shader translator does not start" >&2; exit 1; }
echo "harness: $OUT"
