// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time: tick monotonicity and frequency, deadline sleeps (never early; how late is only bounded loosely, for a loaded CI machine).
#include "nxrt/os/time.h"
#include "test_framework.h"
NXTEST_GROUP(os_time)

using namespace nxrt::os;

NXTEST(ticks_are_monotonic) {
    CHECK(time_frequency() >= 1000000u);
    uint64_t a = time_ticks();
    uint64_t b = time_ticks();
    CHECK(b >= a);
}

NXTEST(sleep_until_is_never_early) {
    const uint64_t f = time_frequency();
    for (int i = 0; i < 3; i++) {
        uint64_t t0 = time_ticks();
        uint64_t deadline = t0 + f / 200;   // 5 ms
        REQUIRE(sleep_until(deadline));
        uint64_t t1 = time_ticks();
        CHECK(t1 >= deadline);              // never early
        CHECK(t1 < deadline + f);           // under a second late, however busy the machine is
    }
    uint64_t past = time_ticks() - f;
    CHECK(sleep_until(past));               // a deadline in the past returns at once
}

NXTEST(sleep_for_and_resolution_hint) {
    timer_resolution_begin(1);
    uint64_t t0 = time_ticks();
    sleep_for_ms(10);
    uint64_t dt = time_ticks() - t0;
    timer_resolution_end(1);
    CHECK(dt >= time_frequency() / 1000);   // Sleep may end up to one timer tick early on Windows
    CHECK(dt < time_frequency());
}
