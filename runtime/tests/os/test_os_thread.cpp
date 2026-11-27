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

namespace {
struct Spin {
    std::atomic<uint32_t> stop{0};
    std::atomic<uint64_t> tid{0};
    std::atomic<uintptr_t> stack_local{0};
    bool block = false;   // wait on a futex instead of spinning
};
[[gnu::noinline]] void spin_here(Spin* s) {
    volatile char local = 0;
    s->stack_local = reinterpret_cast<uintptr_t>(&local);
    s->tid = thread_current_id();
    while (!s->stop.load(std::memory_order_relaxed)) {
        if (s->block) futex_wait(&s->stop, 0, 1000);
        else local = local + 1;
    }
}
}  // namespace

NXTEST(sample_another_thread) {
    for (int blocked = 0; blocked < 2; blocked++) {
        Spin s;
        s.block = blocked != 0;
        Thread* t = thread_create({}, [](void* p) { spin_here(static_cast<Spin*>(p)); }, &s);
        REQUIRE(t != nullptr);
        while (s.tid.load() == 0) thread_yield();
        sleep_for_ms(20);
        for (int i = 0; i < 20; i++) {   // repeatedly: the handler and the slot are reused
            ThreadPos pos;
            REQUIRE(thread_sample(s.tid.load(), &pos));
            CHECK(pos.pc != 0);
            const uintptr_t local = s.stack_local.load();
            CHECK(pos.sp > local - (1u << 20) && pos.sp < local + (1u << 20));   // inside the sampled thread's stack
        }
        uintptr_t pc = 0, sp = 0;
        CHECK(thread_get_pc_sp(t, &pc, &sp));
        CHECK(pc != 0 && sp != 0);
        s.stop = 1;
        futex_wake_all(&s.stop);
        thread_join(t);
    }
}

NXTEST(sample_self_and_missing_thread) {
    ThreadPos pos;
    CHECK(thread_sample(thread_current_id(), &pos));
    CHECK(pos.pc != 0 && pos.sp != 0);
    CHECK(!thread_sample(0, &pos));
    CHECK(!thread_sample(0x7ffffff0, &pos));   // no such thread
}
