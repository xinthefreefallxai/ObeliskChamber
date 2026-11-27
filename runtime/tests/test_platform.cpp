// SPDX-License-Identifier: GPL-3.0-or-later
// Test portability helpers that need code, not just inline calls (test_platform.h).
// probe_access: Windows catches the access violation with __try (the access sits in a non-inlined callee: clang-cl's SEH only models faults at
// call sites). Linux runs the access under sigsetjmp and leaves through siglongjmp from a fault handler registered with nxrt::os at a priority
// below every runtime handler, so a lazily committed or write-watched page is fixed first and only a real fault ends the probe.
#include "test_platform.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <setjmp.h>
#endif

namespace nxtest {

void join_watched(const char* test, std::vector<std::thread>& ts, uint32_t ms) {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    std::thread dog([&] {
        std::unique_lock<std::mutex> lk(mu);
        if (!cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return done; })) {
            std::printf("    WATCHDOG: %s did not finish within %u s; aborting the test run\n", test, ms / 1000);
            std::fflush(stdout);
            std::_Exit(3);
        }
    });
    for (auto& t : ts) t.join();
    {
        std::lock_guard<std::mutex> lk(mu);
        done = true;
    }
    cv.notify_all();
    dog.join();
}

#ifdef _WIN32

namespace {
NXTEST_NOINLINE void access_byte(uint64_t addr, bool write, int store) {
    volatile uint8_t* p = reinterpret_cast<volatile uint8_t*>(addr);
    if (write) {
        const uint8_t v = store < 0 ? *p : static_cast<uint8_t>(store);
        *p = v;
    } else {
        volatile uint8_t v = *p;
        (void)v;
    }
}
}  // namespace

NXTEST_NOINLINE bool probe_access(uint64_t addr, bool write, int store) {
    int ok = 1;
    __try {
        access_byte(addr, write, store);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = 0;
    }
    return ok != 0;
}

#else

namespace {
thread_local sigjmp_buf* t_jmp = nullptr;

nxrt::os::FaultAction leave_probe(const nxrt::os::FaultInfo&, void*) {
    if (t_jmp) siglongjmp(*t_jmp, 1);
    return nxrt::os::FaultAction::Continue;
}
void install() {
    static void* token = nxrt::os::fault_add_handler(-1000000, &leave_probe);
    (void)token;
}
NXTEST_NOINLINE void access_byte(uint64_t addr, bool write, int store) {
    volatile uint8_t* p = reinterpret_cast<volatile uint8_t*>(addr);
    if (write) {
        const uint8_t v = store < 0 ? *p : static_cast<uint8_t>(store);
        *p = v;
    } else {
        volatile uint8_t v = *p;
        (void)v;
    }
}
}  // namespace

NXTEST_NOINLINE bool probe_access(uint64_t addr, bool write, int store) {
    install();
    nxrt::os::fault_thread_init();
    sigjmp_buf jb;
    sigjmp_buf* const prev = t_jmp;
    if (sigsetjmp(jb, 1) != 0) {
        t_jmp = prev;
        return false;
    }
    t_jmp = &jb;
    access_byte(addr, write, store);
    t_jmp = prev;
    return true;
}

#endif

}  // namespace nxtest
