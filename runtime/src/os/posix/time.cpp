// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time on Linux: CLOCK_MONOTONIC in nanoseconds (frequency 1e9) and clock_nanosleep(TIMER_ABSTIME) for deadline sleeps.
// The kernel timer slack (50 us by default) bounds the wake-up lateness; no resolution hint is needed.
#include <sched.h>
#include <time.h>

#include <cerrno>

#include "nxrt/os/time.h"

namespace nxrt::os {

uint64_t time_frequency() { return 1000000000ull; }
uint64_t time_ticks() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
bool sleep_until(uint64_t deadline) {
    timespec ts;
    ts.tv_sec = static_cast<time_t>(deadline / 1000000000ull);
    ts.tv_nsec = static_cast<long>(deadline % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
    return true;
}
void sleep_for_ms(uint32_t ms) {
    if (ms == 0) {   // Sleep(0): give the processor to another ready thread
        sched_yield();
        return;
    }
    timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}
void timer_resolution_begin(uint32_t) {}
void timer_resolution_end(uint32_t) {}

}  // namespace nxrt::os
