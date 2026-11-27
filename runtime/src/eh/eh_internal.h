// SPDX-License-Identifier: GPL-3.0-or-later
// Internal to src/eh: the per-thread stack of catch frames shared by the unwinder (landing) and nx_catch_call (establishing).
//
// longjmp semantics. Windows x64 (clang-cl, MSVC CRT): longjmp unwinds the skipped frames through SEH, so destructors of C++ objects in
// them run. Linux (glibc): longjmp does NOT unwind: the skipped frames' destructors never run. The code between nx_catch_call's setjmp
// and the unwinder's longjmp (lifted functions, dispatch_call, the HLE thunk, unwind()/cleanup_phase()) is therefore kept free of
// objects with destructors at the point of the jump (unwind.cpp: `why` is scoped to end before cleanup_phase); an HLE handler that
// holds a lock guard or a std::string while it calls back into guest code that throws would leak/deadlock on Linux but not on Windows.
// Linux uses _setjmp/_longjmp (no signal-mask save or restore), which is what the Windows CRT's pair does as well.
#pragma once
#include <setjmp.h>

#include <cstdint>
#include <vector>

#include "nxrt/abi.h"

#ifdef _WIN32
#define NXRT_SETJMP(jb) setjmp(jb)
#define NXRT_LONGJMP(jb, v) longjmp(jb, v)
#else
#define NXRT_SETJMP(jb) _setjmp(jb)
#define NXRT_LONGJMP(jb, v) _longjmp(jb, v)
#endif

namespace nxrt::eh::detail {

// One nx_catch_call activation. The unwinder finds the one whose cfa equals the CFA of the frame it lands in, stores the landing pad
// and longjmps to jb; nx_catch_call then calls body(c, pad).
struct CatchRec {
    jmp_buf jb;
    uint64_t cfa = 0;              // guest SP at entry of the function = its CFA
    volatile uint64_t pad = 0;
    volatile bool landed = false;  // set by the unwinder right before the longjmp
};

std::vector<CatchRec*>& catch_stack();   // thread_local; the top is the innermost activation

}  // namespace nxrt::eh::detail
