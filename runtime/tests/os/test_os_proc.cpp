// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes, time and thread id: the few calls the file services need.
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "test_framework.h"
NXTEST_GROUP(os_proc)

using namespace nxrt::os;

NXTEST(process_alive_knows_live_and_missing) {
    CHECK(process_id() != 0);
    CHECK(process_alive(process_id()));
    CHECK(!process_alive(0x7ffffff0u));   // no such process (above any pid limit)
}

// A second holder waits until the first lets go; another name is free meanwhile.
NXTEST(named_lock_excludes_and_releases) {
    const std::string name = "os_test_" + std::to_string(process_id());
    NamedLock* l = named_lock_acquire(name);
    REQUIRE(l != nullptr);
    NamedLock* other = named_lock_acquire(name + "_b");
    CHECK(other != nullptr);
    named_lock_release(other);
    std::atomic<bool> got{false};
    std::thread th([&] {
        NamedLock* m = named_lock_acquire(name);
        got = m != nullptr;
        named_lock_release(m);
    });
    sleep_for_ms(100);
    CHECK(!got.load());
    named_lock_release(l);
    th.join();
    CHECK(got.load());
    named_lock_release(nullptr);
}

NXTEST(ticks_follow_the_clock) {
    CHECK(time_frequency() > 0);
    const auto t0 = std::chrono::steady_clock::now();   // the outer pair: a pause between two lines only widens it
    const uint64_t a = time_ticks();
    sleep_for_ms(30);
    const uint64_t b = time_ticks();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(b > a);
    const double os_s = static_cast<double>(b - a) / static_cast<double>(time_frequency());
    CHECK(os_s > 0.010 && os_s <= s + 0.001);
}

NXTEST(thread_ids_differ) {
    const uint64_t mine = thread_current_id();
    uint64_t other = mine;
    std::thread([&] { other = thread_current_id(); }).join();
    CHECK(mine != 0 && other != 0 && mine != other);
    CHECK_EQ(thread_current_id(), mine);
}

NXTEST(cpu_topology_and_affinity) {
    int others = -1;
    std::vector<CpuCore> cores = cpu_cores(&others);
    CHECK(others >= 0);
    REQUIRE(!cores.empty());
    uint64_t all = 0;
    for (const CpuCore& c : cores) {
        CHECK(c.mask != 0);
        CHECK_EQ(all & c.mask, uint64_t(0));   // a logical CPU belongs to one core
        all |= c.mask;
    }
    const uint64_t proc = process_affinity();
    CHECK(proc != 0);
    CHECK((proc & all) != 0);
    // restricting to the current CPU set again changes nothing
    CHECK(process_set_affinity(proc));
    CHECK_EQ(process_affinity(), proc);
}

NXTEST(slot_lock_excludes_a_second_holder) {
    void *a = nullptr, *b = nullptr;
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &a), 1);
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &b), 0);   // held (by this process, through another descriptor)
    slot_lock_release(a);
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &b), 1);
    slot_lock_release(b);
}
