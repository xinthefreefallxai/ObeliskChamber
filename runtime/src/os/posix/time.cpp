// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time on Linux: clock_gettime(CLOCK_MONOTONIC) in nanoseconds and nanosleep.
#include <sched.h>
#include <time.h>

#include <cerrno>

#include "nxrt/os/time.h"

namespace nxrt::os {

uint64_t time_ticks() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
uint64_t time_frequency() { return 1000000000ull; }
void sleep_for_ms(uint32_t ms) {
    if (ms == 0) {   // Sleep(0): give the processor to another ready thread
        sched_yield();
        return;
    }
    timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

}  // namespace nxrt::os
