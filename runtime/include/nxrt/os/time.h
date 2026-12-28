// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time: a monotonic tick counter (QueryPerformanceCounter / clock_gettime(CLOCK_MONOTONIC) in ns) and a plain sleep.
#pragma once
#include <cstdint>

namespace nxrt::os {

uint64_t time_ticks();            // monotonic, ticks of time_frequency() per second
uint64_t time_frequency();        // POSIX: 1'000'000'000
void sleep_for_ms(uint32_t ms);   // 0: gives the processor to another ready thread (Sleep(0), sched_yield)

}  // namespace nxrt::os
