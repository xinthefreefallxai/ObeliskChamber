#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Makes a folder of symlinks to the system headers SDL3 needs to build its X11 / Wayland / PipeWire / Pulse / ALSA / D-Bus / udev / libdecor
# back ends (all of them are loaded with dlopen at run time, only the headers are used here). Zig compiles against its own glibc headers, so
# /usr/include as a whole must not be on the include path (it would shadow them): this folder holds just the library headers, and the
# toolchain file puts it behind Zig's own with -idirafter.
#   sys-headers.sh <folder>
set -euo pipefail
OUT=$1
rm -rf "$OUT"; mkdir -p "$OUT"
INC=${FEFW_SYS_INCLUDE:-/usr/include}
LIB=${FEFW_SYS_LIBDIR:-/usr/lib64}
link() { [ -e "$1" ] && ln -sfn "$1" "$OUT/$(basename "$2")" || echo "sys-headers: missing $1" >&2; }
for n in X11 xcb xkbcommon libdecor-0 alsa pulse drm libdrm EGL GL KHR libusb-1.0 wayland-protocols libudev.h; do
    [ -e "$INC/$n" ] && ln -sfn "$INC/$n" "$OUT/$n" || true
done
for f in "$INC"/wayland-*.h; do ln -sfn "$f" "$OUT/$(basename "$f")"; done
# PipeWire and SPA keep their headers in versioned folders (<pipewire/pipewire.h>, <spa/...>)
for v in pipewire-0.3 spa-0.2; do
    for d in "$INC/$v"/*; do [ -e "$d" ] && ln -sfn "$d" "$OUT/$(basename "$d")"; done
done
# D-Bus: <dbus/dbus.h> lives in dbus-1.0/dbus, the arch header in <libdir>/dbus-1.0/include/dbus
mkdir -p "$OUT/dbus"
for d in "$INC/dbus-1.0/dbus" "$LIB/dbus-1.0/include/dbus"; do
    for f in "$d"/*.h; do [ -e "$f" ] && ln -sfn "$f" "$OUT/dbus/$(basename "$f")"; done
done
