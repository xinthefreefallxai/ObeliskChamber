// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: host stack capture without allocation (safe to call while another thread is suspended, or from a signal handler).
// Windows: RtlLookupFunctionEntry / RtlVirtualUnwind over the .pdata unwind tables of a CONTEXT.
// Linux: a frame-pointer walk from the registers os::thread_sample or a signal handler captured (the nxrt library is built with
// -fno-omit-frame-pointer; lifted code needs it too for a complete walk), or, on the faulting thread itself, _Unwind_Backtrace
// through .eh_frame (capture_stack_here), which does not depend on frame pointers.
#pragma once
#ifdef _WIN32
#include <windows.h>
#endif

#include <cstddef>
#include <cstdint>

namespace nxrt::detail {

#ifdef _WIN32
// Walks the host stack described by *ctx with RtlLookupFunctionEntry/RtlVirtualUnwind. Writes up to `max` return
// addresses (the first is ctx->Rip). Does not modify *ctx. Never allocates.
size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max);

// capture_stack for a context taken from another, suspended thread (`thread`, a handle with THREAD_QUERY_INFORMATION): such a thread
// can be stopped anywhere (mid prolog, on a stack it is switching), and RtlVirtualUnwind then reads through whatever its registers
// hold (laptop, Dec 6: the sampling profiler's walk read address 0x7 in ntdll and ended the run). The walk stays inside the thread's
// own stack (its TEB's bounds) with a rising stack pointer; a thread on another stack gives its instruction only. A fault the bounds
// can't rule out ends the walk: returns the frames read so far and sets *faulted.
size_t capture_stack_guarded(HANDLE thread, const CONTEXT* ctx, uint64_t* frames, size_t max, bool* faulted);
#else
// The registers a frame-pointer walk needs; the field names are the Windows CONTEXT's so shared report code reads the same.
struct HostContext {
    uint64_t Rip = 0;
    uint64_t Rsp = 0;
    uint64_t Rbp = 0;
};
// Frame-pointer walk: frames[0] = ctx->Rip, then the return addresses along the RBP chain. Every read goes through process_vm_readv, so a
// damaged chain ends the walk instead of faulting; the chain must rise up the stack. Never allocates.
size_t capture_stack(const HostContext* ctx, uint64_t* frames, size_t max);
// The calling thread's stack through the unwind tables (_Unwind_Backtrace). `from_pc` != 0: frames before the first one at `from_pc`
// (the signal handler's own frames and the trampoline) are dropped, so the list starts at the interrupted instruction. May allocate
// inside libgcc's unwinder on its first call: use it in crash reports, not in samplers.
size_t capture_stack_here(uint64_t from_pc, uint64_t* frames, size_t max);
// True when every byte of [addr, addr+n) can be read (checked with process_vm_readv: never faults).
bool readable_range(uint64_t addr, uint64_t n);
#endif

}  // namespace nxrt::detail
