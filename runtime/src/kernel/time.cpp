// SPDX-License-Identifier: GPL-3.0-or-later
// System tick and high-resolution sleep. Pattern from smo-recomp runtime/os/os_threads.c sleep_ns and SuperMarioWonderRecomp kernel.cpp system_tick.
#include "nxrt/kernel.h"
#include "nxrt/game.h"
#include "nxrt/os/time.h"
#include "nxrt/tt.h"
#include "kernel_internal.h"

namespace nxrt::kernel {

uint64_t tick_hz() {
    static const uint64_t hz = game::info().platform == game::Platform::Switch2 ? kTickHzSwitch2 : kTickHzSwitch1;
    return hz;
}

uint64_t system_tick() {
    if (uint64_t vt; tt::virtual_tick(&vt)) return vt;      // deterministic mode: the virtual clock (test tooling)
    static const uint64_t freq = os::time_frequency();
    const uint64_t v = os::time_ticks();
    const uint64_t hz = tick_hz();
    return (v / freq) * hz + (v % freq) * hz / freq;     // split so the multiplication cannot overflow
}

// SleepThread takes nanoseconds and the console timer is good to a few microseconds. Sleep() counts whole milliseconds on a
// 1 ms or 15.6 ms grid, so the wait runs on a high-resolution timer (os::sleep_until: a waitable timer with 100 ns units on Windows,
// clock_nanosleep on Linux); a plain sleep in milliseconds is only the fallback. A zero or negative span yields, as on the console.
namespace {
void sleep_once(int64_t ns) {
    if (ns <= 0) {
        yield_host();
        return;
    }
    // Short sleeps (polls such as Pokopia's GPU-fence wait, 100 us a round) overshoot to about half a millisecond on the timer: yield until the
    // deadline instead. Longer ones keep the timer (no busy waiting while a thread idles).
    const uint64_t f = os::time_frequency();
    if (ns <= 200000) {
        const uint64_t s = os::time_ticks();
        const uint64_t ticks = static_cast<uint64_t>(ns) * f / 1000000000;
        do {
            yield_host();
        } while (os::time_ticks() - s < ticks);
        return;
    }
    const uint64_t deadline = os::time_ticks() + (static_cast<uint64_t>(ns) / 1000000000) * f + ((static_cast<uint64_t>(ns) % 1000000000) * f + 999999999) / 1000000000;   // rounded up: never early
    if (!os::sleep_until(deadline)) os::sleep_for_ms(static_cast<uint32_t>((ns + 999999) / 1000000));
}
}  // namespace

// On the thread set_blocked_hook names, a sleep longer than 10 ms is cut into 10 ms slices with the hook run between them, as in the kernel
// waits: Pokopia's main thread sleeps in SleepThread while the software keyboard applet is open (the freeze report's main stack).
void sleep_ns(int64_t ns) {
    if (tt::virtual_sleep(ns)) return;                      // deterministic mode: time advances, the thread only yields
    constexpr int64_t kSlice = 10000000;
    void (*fn)() = ns > kSlice ? detail::blocked_hook_here() : nullptr;
    if (!fn) return sleep_once(ns);
    const auto qpc_ns = [] {
        const uint64_t f = os::time_frequency(), c = os::time_ticks();
        return static_cast<int64_t>(c / f * 1000000000 + c % f * 1000000000 / f);
    };
    const int64_t until = qpc_ns() + ns;
    for (int64_t rem = ns; rem > 0; rem = until - qpc_ns()) {
        if (rem <= kSlice) return sleep_once(rem);
        sleep_once(kSlice);
        fn();
    }
}

}  // namespace nxrt::kernel
