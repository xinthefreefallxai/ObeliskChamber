// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time on Windows: QueryPerformanceCounter ticks, and a sleep to a deadline on a per-thread high-resolution waitable timer
// (CreateWaitableTimerExW CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, relative due time in 100 ns units, as frame_limiter.cpp does).
#include <windows.h>
#include <timeapi.h>

#include "nxrt/os/time.h"

#pragma comment(lib, "winmm.lib")

namespace nxrt::os {
namespace {
struct TimerHolder {
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ~TimerHolder() {
        if (h) CloseHandle(h);
    }
};
}  // namespace

uint64_t time_frequency() {
    static const uint64_t f = [] {
        LARGE_INTEGER l;
        QueryPerformanceFrequency(&l);
        return static_cast<uint64_t>(l.QuadPart);
    }();
    return f;
}
uint64_t time_ticks() {
    LARGE_INTEGER l;
    QueryPerformanceCounter(&l);
    return static_cast<uint64_t>(l.QuadPart);
}
bool sleep_until(uint64_t deadline) {
    thread_local TimerHolder tl;
    if (!tl.h) return false;
    uint64_t now = time_ticks();
    if (now >= deadline) return true;
    uint64_t f = time_frequency();
    uint64_t d = deadline - now;
    uint64_t hns = d / f * 10000000ull + (d % f * 10000000ull + f - 1) / f;   // 100 ns units, rounded up: never early
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(hns);
    if (!SetWaitableTimerEx(tl.h, &due, 0, nullptr, nullptr, nullptr, 0)) return false;
    WaitForSingleObject(tl.h, INFINITE);
    return true;
}
void sleep_for_ms(uint32_t ms) { Sleep(ms); }
void timer_resolution_begin(uint32_t ms) { timeBeginPeriod(ms); }
void timer_resolution_end(uint32_t ms) { timeEndPeriod(ms); }

}  // namespace nxrt::os
