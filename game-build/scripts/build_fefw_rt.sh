#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Linux twin of the fefw_rt.dll part of make-release.ps1: builds the release runtime as ONE static archive libfefw_rt.a with Zig
# (x86_64-linux-gnu.2.31, glibc floor 2.31) and lays out the sdk folder tools/build/fefw_build.py links against on the player's PC.
#   game-build/scripts/build_fefw_rt.sh [--clean] [--build-dir <dir>] [--sdk <dir>] [-- extra cmake args]
# Environment: FEFW_ZIG (the zig executable; default zig from PATH. The release pins 0.17.0, 0.15.2 works for development),
#              NX_JOBS (default 10), NX_RT_FLAGS (extra compiler flags: a profile and LTO are fine, an instruction set is not).
# Output: <sdk>/libfefw_rt.a, libfefw_rt.syslibs (the system libraries the final link adds: libc/libm/libdl/libpthread of the 2.31 floor),
#         fefw_rt_api.h, fefw_stub.cpp, fefw_hle.cpp, fefw_fma.c, zstd/  (what the Windows package has under tools/build/sdk),
#         licenses/ (the licence texts of the third-party code compiled into libfefw_rt.a; stage_release_linux.sh moves them to the
#         package's licenses/ folder).
# SDL3 loads X11, Wayland, PipeWire, Pulse, ALSA, D-Bus and udev with dlopen at run time; only their headers are needed here, taken from the
# system through a folder of symlinks (game-build/cmake/zig/sys-headers.sh) so that Zig keeps using its own glibc headers.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
GB=$ROOT/game-build
BD=$GB/fefw/build/linux-rt SDK="" CLEAN=0
EXTRA=()
while [ $# -gt 0 ]; do
    case $1 in
        --clean) CLEAN=1 ;;
        --build-dir) BD=$2; shift ;;
        --sdk) SDK=$2; shift ;;
        --) shift; EXTRA=("$@"); break ;;
        *) echo "unknown argument $1" >&2; exit 2 ;;
    esac
    shift
done
case $BD in /*) ;; *) BD=$PWD/$BD ;; esac
[ -n "$SDK" ] || SDK=$BD/sdk
case $SDK in /*) ;; *) SDK=$PWD/$SDK ;; esac
[ "$CLEAN" = 1 ] && rm -rf "$BD"
mkdir -p "$BD"
ZIG=${FEFW_ZIG:-$(command -v zig || true)}
[ -x "$ZIG" ] || { echo "zig not found: set FEFW_ZIG" >&2; exit 1; }
export FEFW_ZIG=$ZIG
echo "zig $("$ZIG" version) ($ZIG)"

"$GB/cmake/zig/sys-headers.sh" "$BD/sys-headers"
cmake -S "$GB/fefw" -B "$BD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$GB/cmake/zig-linux.cmake" \
    -DFEFW_SYS_HEADERS="$BD/sys-headers" -DFEFW_RT_STATIC=ON -DNXRT_DAV1D_ASM=ON -DNXRT_FFMPEG=ON \
    -DFEFW_RT_FLAGS="${NX_RT_FLAGS:-}" "${EXTRA[@]}"
cmake --build "$BD" --target fefw_rt -j "${NX_JOBS:-10}"

rm -rf "$SDK"
mkdir -p "$SDK"
cp "$BD/libfefw_rt.a" "$BD/libfefw_rt.syslibs" "$SDK/"
for f in fefw_rt_api.h fefw_stub.cpp fefw_fma.c fefw_hle.cpp; do cp "$GB/fefw/src/$f" "$SDK/$f"; done
cp -r "$GB/fefw/third_party/zstd" "$SDK/zstd"
# Licence texts of the third-party code in libfefw_rt.a. The FetchContent sources are under the build's FETCHCONTENT_BASE_DIR, libvpx, dav1d
# and the FSR 1 / NIS shader headers under runtime/third_party, astcenc and bc7enc_rdo (the ASTC transcoder, built from source on Linux)
# under tools/textures/third_party. A missing one stops the build: a package must not go out without it. libvpx and the ASTC transcoder are
# optional (without their sources the runtime builds without them): their texts are copied when their sources are there, i.e. when built in.
DEPS=$(sed -n 's/^FETCHCONTENT_BASE_DIR:PATH=//p' "$BD/CMakeCache.txt")
RTP=$ROOT/runtime/third_party TXP=$ROOT/tools/textures/third_party
mkdir -p "$SDK/licenses"
lic() {
    [ -f "$1" ] || { echo "licence file missing: $1" >&2; exit 1; }
    cp "$1" "$SDK/licenses/$2"
}
lic "$DEPS/sdl3-src/LICENSE.txt" LICENSE.SDL3.zlib.txt
lic "$DEPS/volk-src/LICENSE.md" LICENSE.volk.MIT.txt
lic "$DEPS/vma-src/LICENSE.txt" LICENSE.VulkanMemoryAllocator.MIT.txt
lic "$DEPS/imgui-src/LICENSE.txt" LICENSE.DearImGui.MIT.txt
lic "$DEPS/vulkan_headers-src/LICENSES/MIT.txt" LICENSE.Vulkan-Headers.MIT.txt
lic "$DEPS/zstd-src/LICENSE" LICENSE.zstd.BSD-3-Clause.txt
lic "$RTP/dav1d/COPYING" LICENSE.dav1d.BSD-2-Clause.txt
lic "$RTP/ffx_fsr1/LICENSE.txt" LICENSE.FidelityFX-FSR1.MIT.txt
lic "$RTP/nvidia_nis/LICENSE.txt" LICENSE.NVIDIA-NIS.MIT.txt
if [ -d "$RTP/libvpx" ]; then
    lic "$RTP/libvpx/LICENSE" LICENSE.libvpx.BSD-3-Clause.txt
    lic "$RTP/libvpx/PATENTS" PATENTS.libvpx.txt
    lic "$RTP/libvpx/third_party/x86inc/LICENSE" LICENSE.libvpx-x86inc.ISC.txt
else
    echo "note: runtime/third_party/libvpx absent: built without libvpx, no libvpx licence copied" >&2
fi
if [ -d "$TXP/astc-encoder" ] || [ -d "$TXP/bc7enc_rdo" ]; then
    lic "$TXP/astc-encoder/LICENSE.txt" LICENSE.astc-encoder.Apache-2.0.txt
    lic "$TXP/bc7enc_rdo/LICENSE" LICENSE.bc7enc_rdo.txt
else
    echo "note: tools/textures/third_party absent: built without the ASTC transcoder, no astc-encoder / bc7enc_rdo licence copied" >&2
fi
echo "sdk: $SDK"; ls -la "$SDK"
