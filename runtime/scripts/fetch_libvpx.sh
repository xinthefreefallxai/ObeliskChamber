#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetches libvpx (BSD-3-Clause) at its pinned release into runtime/third_party/libvpx (git-ignored). The Linux build compiles it static from
# these sources (runtime/cmake/libvpx_linux.cmake) for the host VP9/VP8 decoders; Windows takes vcpkg's libvpx 1.16.0 instead.
#
#   runtime/scripts/fetch_libvpx.sh
#
# The clone is verified against the pinned commit: a tag that has moved fails the script instead of silently building other sources. An
# existing checkout is verified too, and is never modified when it already is at the pin.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
dir="$(cd "$here/.." && pwd)/third_party/libvpx"
url=https://github.com/webmproject/libvpx.git
tag=v1.16.0
commit=1024874c5919305883187e2953de8fcb4c3d7fa6   # the commit tag v1.16.0 points at

if [ ! -d "$dir/.git" ]; then
    if [ -e "$dir" ]; then
        echo "fetch_libvpx: $dir exists and is not a git checkout; remove it and run again" >&2
        exit 1
    fi
    git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$tag" "$url" "$dir"
fi
head="$(git -C "$dir" rev-parse HEAD)"
if [ "$head" != "$commit" ]; then
    git -C "$dir" -c advice.detachedHead=false checkout --quiet "$commit" 2>/dev/null || true
    head="$(git -C "$dir" rev-parse HEAD)"
fi
if [ "$head" != "$commit" ]; then
    echo "fetch_libvpx: libvpx is at $head, expected $commit ($tag)" >&2
    exit 1
fi
echo "libvpx $tag: $head"
