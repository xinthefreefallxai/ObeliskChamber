// SPDX-License-Identifier: GPL-3.0-or-later
// Small portability helpers for the test sources: what a test used to call from windows.h (Sleep, GetCurrentThreadId, GetTempPath, ...)
// goes through nxrt::os here, so the same source builds on Windows and Linux. Tests whose subject is Windows-only (structured exceptions,
// Wine, Windows path forms) are guarded per case with NXTEST_WINDOWS_ONLY, which skips the case on Linux with a message.
#pragma once
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/os/os.h"
#include "test_framework.h"

namespace nxtest {

inline void sleep_ms(uint32_t ms) {   // Sleep(0) gives up the time slice
    if (ms) nxrt::os::sleep_for_ms(ms);
    else nxrt::os::thread_yield();
}
inline uint64_t thread_id() { return nxrt::os::thread_current_id(); }
inline uint32_t process_id() { return nxrt::os::process_id(); }
inline void yield_thread() { nxrt::os::thread_yield(); }
// temporary directory with a trailing separator (GetTempPath)
inline std::string temp_dir() { return nxrt::os::temp_dir(); }

// Joins every thread of `ts`, but no longer than `ms` overall: on timeout the whole test process ends with exit code 3, so a deadlock fails
// the run instead of hanging CTest (a watchdog thread; Windows used WaitForMultipleObjects on the thread handles).
void join_watched(const char* test, std::vector<std::thread>& ts, uint32_t ms = 20000);

// Pins the calling thread to host processor `cpu` and sets its priority (SetThreadAffinityMask + SetThreadPriority; the Windows priority boost
// is not touched on Linux, where priorities are nice values and best effort, thread.h).
inline void pin_current_thread(unsigned cpu, nxrt::os::Priority prio) {
    nxrt::os::thread_set_affinity(uint64_t(1) << cpu);
    nxrt::os::thread_set_priority(prio);
}

// the CPU's spin-wait hint (YieldProcessor / PAUSE)
inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#else
    std::this_thread::yield();
#endif
}

// a 16-byte aligned block (_aligned_malloc / _aligned_free)
inline void* aligned_alloc16(size_t n) { return ::operator new(n, std::align_val_t{16}); }
inline void aligned_free16(void* p) { ::operator delete(p, std::align_val_t{16}); }

// put an environment variable in the test process (SetEnvironmentVariableA / _putenv_s); a null or empty value removes it
inline void set_env(const char* name, const char* value) {
    if (value && *value) nxrt::os::setenv_utf8(name, value);
    else nxrt::os::unsetenv_utf8(name);
}

// Host memory the test owns (VirtualAlloc(MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) / mmap): `host_alloc` returns zeroed read-write pages anywhere
// in the address space, `host_free` takes the same size back. nullptr on failure.
inline void* host_alloc(size_t n) {
    void* p = nxrt::os::vm_reserve(0, n);
    if (p && !nxrt::os::vm_commit(p, n, nxrt::os::Prot::RW)) {
        nxrt::os::vm_release(p, n);
        return nullptr;
    }
    return p;
}
inline void host_free(void* p, size_t n) { nxrt::os::vm_release(p, n); }

// True when one byte at `addr` can be read (write = false) or written (write = true); false when the access raises an access violation
// (SIGSEGV / SIGBUS on Linux, a structured exception on Windows). The access runs in this thread, so the runtime's fault handlers (lazy commit,
// write watch, unmapped-page zero fill) see it as they see a guest access. A write stores `store` (0..255), or writes the old byte back when
// `store` is -1. Call fault_thread_init() on threads other than the test thread first.
bool probe_access(uint64_t addr, bool write, int store = -1);

#ifdef _WIN32
inline constexpr bool kWindowsHost = true;
#else
inline constexpr bool kWindowsHost = false;
#endif

}  // namespace nxtest

// A function that must not be inlined (the SEH probes need a call site); both compilers are clang.
#define NXTEST_NOINLINE __attribute__((noinline))

// First statement of a case whose subject is Windows-only (lld-link map format, MSVC name mangling, Windows module names): on Linux the case
// reports SKIP and returns. The rest of the case must still compile on Linux; use #ifdef _WIN32 around code that cannot (SEH, windows.h calls).
#define NXTEST_WINDOWS_ONLY(why)                                  \
    do {                                                          \
        if (!::nxtest::kWindowsHost) {                            \
            ::nxtest::skip("Windows only: " why);                 \
            return;                                               \
        }                                                         \
    } while (0)
