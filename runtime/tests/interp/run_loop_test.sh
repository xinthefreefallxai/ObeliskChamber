#!/bin/sh
# Builds and runs run_loop_test.cpp (the guest interpreter's run loop). Linux / WSL, clang++ or g++.
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
out=${1:-$root/build/interp_difftest}
mkdir -p "$out"
${CXX:-clang++} -std=c++20 -O1 -g -mcx16 -fno-strict-aliasing -ffp-contract=off -Wall -Wno-unused-function -I"$root/recomp/include" \
    "$here/run_loop_test.cpp" "$root"/runtime/src/core/interp/interp*.cpp -o "$out/run_loop_test"
"$out/run_loop_test"
