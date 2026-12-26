// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time: a monotonic tick counter (QueryPerformanceCounter / clock_gettime(CLOCK_MONOTONIC) in ns), a precise sleep to a
// deadline (high-resolution waitable timer / clock_nanosleep with TIMER_ABSTIME) and a plain sleep.
#pragma once
#include <cstdint>

namespace nxrt::os {

uint64_t time_ticks();            // monotonic, ticks of time_frequency() per second
uint64_t time_frequency();        // POSIX: 1'000'000'000
// Sleeps until time_ticks() >= deadline using the most precise timer available. Returns true when it slept (or the deadline had passed),
// false when no precise timer exists and the caller should sleep another way. May wake slightly late, never early.
bool sleep_until(uint64_t deadline_ticks);
void sleep_for_ms(uint32_t ms);   // 0: gives the processor to another ready thread (Sleep(0), sched_yield)

}  // namespace nxrt::os
