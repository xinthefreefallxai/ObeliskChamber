// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads: native threads with a chosen stack size, names, priorities and affinity (Windows CreateThread + SetThreadPriority,
// POSIX pthreads + nice values). Priorities are best effort: setting one never fails hard. POSIX caveat: lowering the nice value
// (raising priority) needs privilege, so a thread that lowered its priority generally cannot return to Normal; callers get `false`.
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxrt::os {

enum class Priority : int8_t { Idle = -15, Lowest = -2, BelowNormal = -1, Normal = 0, AboveNormal = 1, Highest = 2, TimeCritical = 15 };

// The limit the stacks of threads that hand host pointers to the guest are placed below (ThreadDesc::stack_below): IPC descriptors hold
// 39-bit addresses, and the guest's own ranges start at 0x71'0000'0000.
constexpr uint64_t kLowStackLimit = 0x60'0000'0000ull;

struct Thread;                       // opaque handle, owned by the creator until thread_join / thread_detach
using ThreadFn = void (*)(void* arg);
struct ThreadDesc {
    size_t stack_size = 0;           // 0: the platform default. A reservation: pages are committed as the stack grows
    const char* name = nullptr;      // thread name for debuggers and /proc (POSIX truncates to 15 characters)
    bool suspended = false;          // do not run until thread_start
    Priority priority = Priority::Normal;
    // POSIX: non-zero places the stack (stack_size must be set) wholly below this address, for threads whose stack buffers are described
    // by 39-bit IPC addresses (the test executables). Windows ignores it: with /HIGHENTROPYVA:NO every stack is below 2 GiB anyway.
    // A detached thread made this way keeps its stack mapping until it has ended: the layer reaps it (pthread_tryjoin_np, munmap) at the
    // next thread_create / thread_detach.
    uint64_t stack_below = 0;
};

Thread* thread_create(const ThreadDesc& desc, ThreadFn fn, void* arg);   // nullptr on failure
unsigned long thread_create_error();   // why the calling thread's last thread_create failed: GetLastError / errno
void thread_start(Thread*);          // for a thread created suspended
void thread_join(Thread*);           // waits for the thread to end and frees the handle
void thread_detach(Thread*);         // frees the handle; the thread runs on
#ifdef _WIN32
bool thread_wait_exit(Thread*, uint32_t timeout_ms);   // Windows: waits on the thread handle (WaitForSingleObject); true once it has ended
void* thread_native_handle(Thread*);                    // Windows: the thread's HANDLE (still owned by the Thread)
#endif
uint64_t thread_id(const Thread*);   // OS thread id (valid once the thread runs)
uint64_t thread_current_id();
void thread_set_name(const char* name);   // the calling thread
bool thread_set_priority(Priority p);                 // the calling thread
bool thread_set_priority(Thread*, Priority p);
bool thread_set_affinity(uint64_t cpu_mask);          // the calling thread; mask bit n = logical CPU n
bool thread_set_affinity(Thread*, uint64_t cpu_mask);
void thread_yield();
// Ends the calling thread at once, without running the destructors of the frames below (ExitThread). For a thread made by thread_create it
// also gives up the thread's share of its handle, as the entry function returning would. POSIX: jumps (longjmp) back to the thread's start
// routine and returns from it, so lifted code with no unwind tables can sit in between; on a thread thread_create did not make, pthread_exit.
[[noreturn]] void thread_exit_current();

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

// ---- scheduling support of the kernel's console core model (kernel/sched.cpp) ----
// A handle for the calling thread, which was not made by thread_create (the adopted guest main thread): priority, affinity, cpu time and
// the hints below work on it. Free it with thread_detach; thread_join on it is not allowed. (Windows: a duplicated thread handle.)
Thread* thread_adopt_current();
// false (POSIX): lowering the priority below Normal cannot be undone without privilege (nice values only go up for an unprivileged
// thread), so callers that change a thread's priority more than once must not go below Normal there. true: any change can be undone.
bool thread_priority_reversible();
// Preferred processor and the scheduler's dynamic priority boost. POSIX: no ideal processor and no boost exist, both return false.
bool thread_set_ideal_processor(Thread*, int cpu);   // logical CPU number (group 0 on Windows)
bool thread_set_dynamic_boost(Thread*, bool on);     // Windows: SetThreadPriorityBoost(!on)
// Logical CPU the calling thread runs on right now (GetCurrentProcessorNumberEx, -1 outside processor group 0 / sched_getcpu), -1 when unknown.
int thread_current_cpu();
// CPU time (user + kernel) the thread has used, in nanoseconds; null: the calling thread. 0 when it cannot be read.
uint64_t thread_cpu_time_ns(Thread*);
// The same for other host threads known only by their id (placement of the runtime's own threads, diagnostics). The ideal processor
// and priority queries return -1 / Priority::Normal when the system cannot say (POSIX: no ideal processor).
bool thread_set_affinity_by_id(uint64_t tid, uint64_t cpu_mask);
bool thread_set_ideal_processor_by_id(uint64_t tid, int cpu);
int thread_ideal_processor_by_id(uint64_t tid);
Priority thread_priority_by_id(uint64_t tid);
// A pause hint for spin loops (YieldProcessor / PAUSE).
inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

}  // namespace nxrt::os
