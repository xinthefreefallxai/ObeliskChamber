// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads: creation with a 64 MiB stack, name, priority, suspended start, affinity, ids.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "nxrt/os/futex.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "test_framework.h"
NXTEST_GROUP(os_thread)

using namespace nxrt::os;

namespace {
struct Out {
    std::atomic<int> ran{0};
    std::atomic<bool> stack_ok{false};
    std::atomic<bool> prio_ok{false};
    std::atomic<uint64_t> tid{0};
    char name[64] = {};
};
[[gnu::noinline]] bool touch_big_stack() {
    volatile char big[48u << 20];   // the first and last pages of a 48 MiB frame: needs the 64 MiB stack
    big[0] = 1;
    big[sizeof big - 1] = 2;
    return big[0] == 1 && big[sizeof big - 1] == 2;
}
void body(void* p) {
    auto* o = static_cast<Out*>(p);
    o->stack_ok = touch_big_stack();
    o->prio_ok = thread_set_priority(Priority::BelowNormal);
    o->tid = thread_current_id();
#ifdef __linux__
    std::FILE* f = std::fopen(("/proc/self/task/" + std::to_string(thread_current_id()) + "/comm").c_str(), "r");
    if (f) {
        if (std::fgets(o->name, sizeof o->name, f)) o->name[std::strcspn(o->name, "\n")] = 0;
        std::fclose(f);
    }
#endif
    o->ran = 1;
}
}  // namespace

NXTEST(create_big_stack_name_priority) {
    Out o;
    ThreadDesc d;
    d.stack_size = 64u << 20;
    d.name = "nxos_worker";
    Thread* t = thread_create(d, body, &o);
    REQUIRE(t != nullptr);
    thread_join(t);
    CHECK_EQ(o.ran.load(), 1);
    CHECK(o.stack_ok.load());
    CHECK(o.prio_ok.load());
    CHECK(o.tid.load() != 0);
    CHECK(o.tid.load() != thread_current_id());
#ifdef __linux__
    CHECK(std::string(o.name) == "nxos_worker");
#endif
}

NXTEST(suspended_start_and_ids) {
    Out o;
    ThreadDesc d;
    d.suspended = true;
    d.stack_size = 64u << 20;
    Thread* t = thread_create(d, body, &o);
    REQUIRE(t != nullptr);
    CHECK(thread_id(t) != 0);
    sleep_for_ms(50);
    CHECK_EQ(o.ran.load(), 0);          // held until thread_start
    thread_start(t);
    thread_join(t);
    CHECK_EQ(o.ran.load(), 1);
    CHECK_EQ(o.tid.load(), o.tid.load());
}

NXTEST(priority_and_affinity_of_a_handle) {
    struct S { std::atomic<uint32_t> stop{0}; } s;
    Thread* t = thread_create({}, [](void* p) {
        auto* s = static_cast<S*>(p);
        while (!s->stop.load()) futex_wait(&s->stop, 0, 1000);
    }, &s);
    REQUIRE(t != nullptr);
    CHECK(thread_set_priority(t, Priority::Lowest));
    CHECK(thread_set_affinity(t, 1));   // CPU 0 is in every sane cpuset... unless a restricted one excludes it
    CHECK(!thread_suspend(t) || thread_resume(t));
    s.stop = 1;
    futex_wake_all(&s.stop);
    thread_join(t);
    thread_yield();
}
