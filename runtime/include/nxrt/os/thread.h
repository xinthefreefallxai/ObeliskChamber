// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads: native threads with a chosen stack size, names, priorities and affinity (Windows CreateThread + SetThreadPriority,
// POSIX pthreads + nice values). Priorities are best effort: setting one never fails hard. POSIX caveat: lowering the nice value
// (raising priority) needs privilege, so a thread that lowered its priority generally cannot return to Normal; callers get `false`.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxrt::os {

enum class Priority : int8_t { Idle = -15, Lowest = -2, BelowNormal = -1, Normal = 0, AboveNormal = 1, Highest = 2, TimeCritical = 15 };

struct Thread;                       // opaque handle, owned by the creator until thread_join / thread_detach
using ThreadFn = void (*)(void* arg);
struct ThreadDesc {
    size_t stack_size = 0;           // 0: the platform default. A reservation: pages are committed as the stack grows
    const char* name = nullptr;      // thread name for debuggers and /proc (POSIX truncates to 15 characters)
    bool suspended = false;          // do not run until thread_start
    Priority priority = Priority::Normal;
};

Thread* thread_create(const ThreadDesc& desc, ThreadFn fn, void* arg);   // nullptr on failure
void thread_start(Thread*);          // for a thread created suspended
void thread_join(Thread*);           // waits for the thread to end and frees the handle
void thread_detach(Thread*);         // frees the handle; the thread runs on
uint64_t thread_id(const Thread*);   // OS thread id (valid once the thread runs)
uint64_t thread_current_id();
void thread_set_name(const char* name);   // the calling thread
bool thread_set_priority(Priority p);                 // the calling thread
bool thread_set_priority(Thread*, Priority p);
bool thread_set_affinity(uint64_t cpu_mask);          // the calling thread; mask bit n = logical CPU n
bool thread_set_affinity(Thread*, uint64_t cpu_mask);
void thread_yield();

// Read another thread's position without keeping it stopped (samplers, watchdog). Windows: SuspendThread + GetThreadContext +
// ResumeThread. POSIX: a real-time signal (SIGRTMIN+1) sent to the thread whose handler copies RIP/RSP/RBP out of the interrupted
// ucontext (async-signal-safe: no allocation, no locks); the caller waits up to `timeout_ms` for it. A thread that blocks the signal or
// sits in an uninterruptible state times out and the call returns false. Requests are serialised, so concurrent callers queue.
// Do not call while holding a lock the target (or this thread's signal handler) could need; the target runs normally afterwards.
struct ThreadPos {
    uintptr_t pc = 0;
    uintptr_t sp = 0;
    uintptr_t bp = 0;   // frame pointer (RBP), for a frame-pointer walk of the target
};
bool thread_sample(uint64_t tid, ThreadPos* out, uint32_t timeout_ms = 200);   // by OS thread id (thread_current_id), any thread of the process
// Suspend/resume stay Windows-only: POSIX returns false (a sampler uses thread_sample, which needs no suspension).
bool thread_suspend(Thread*);
bool thread_resume(Thread*);
bool thread_get_pc_sp(Thread*, uintptr_t* pc, uintptr_t* sp);   // POSIX: thread_sample on the handle's tid

}  // namespace nxrt::os
