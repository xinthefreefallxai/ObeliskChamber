#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetches the pinned third-party sources of the ASTC -> BC7 transcoder into tools/textures/third_party (git-ignored): the POSIX twin of
# fetch_third_party.ps1, with the same pins (versions and licences: THIRD_PARTY.md).
#
#   tools/textures/scripts/fetch_third_party.sh
#
# Each repository is cloned when absent, then its HEAD is checked out at the pinned commit and verified: a tag or branch that has moved
# fails the script instead of silently building other sources. An existing checkout is verified too (and is never modified when it
# already is at the pin). The ISPC compiler of the .ps1 is not fetched: the default build (A2B_BC7E=cpp) needs no ISPC; for the ispc
# build install it from the distribution or from https://github.com/ispc/ispc/releases and pass -DA2B_ISPC=/path/to/ispc.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tp="$(cd "$here/.." && pwd)/third_party"
mkdir -p "$tp"

# fetch_pinned <name> <url> <commit> [<ref for the first clone>]
fetch_pinned() {
    local name="$1" url="$2" commit="$3" ref="${4:-}"
    local dir="$tp/$name"
    if [ ! -d "$dir/.git" ]; then
        if [ -e "$dir" ]; then
            echo "fetch_third_party: $dir exists and is not a git checkout; remove it and run again" >&2
            exit 1
        fi
        git clone --quiet "$url" "$dir"
    fi
    local head
    head="$(git -C "$dir" rev-parse HEAD)"
    if [ "$head" != "$commit" ]; then
        git -C "$dir" -c advice.detachedHead=false checkout --quiet "${ref:-$commit}"
        head="$(git -C "$dir" rev-parse HEAD)"
    fi
    if [ "$head" != "$commit" ]; then
        echo "fetch_third_party: $name is at $head, expected $commit" >&2
        exit 1
    fi
    echo "$name: $head"
}

fetch_pinned astc-encoder https://github.com/ARM-software/astc-encoder.git 0affb51aaf0e0de3a8b038fa32487d59754a1eed 5.7.1
fetch_pinned bc7enc_rdo https://github.com/richgel999/bc7enc_rdo.git b9438627eef73a1157e84201b6fa6eb2ffd6d9f0

echo "third_party ready in $tp"
