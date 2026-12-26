// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os futex: wait with a mismatching value, timeout, wake one and wake all.
#include <atomic>

#include "nxrt/os/futex.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "test_framework.h"
NXTEST_GROUP(os_futex)

using namespace nxrt::os;

NXTEST(mismatch_returns_at_once) {
    std::atomic<uint32_t> w{1};
    uint64_t t0 = time_ticks();
    CHECK(futex_wait(&w, 0, 1000));   // the word is not 0: no wait
    CHECK(time_ticks() - t0 < time_frequency() / 2);
}

NXTEST(timeout) {
    std::atomic<uint32_t> w{0};
    uint64_t t0 = time_ticks();
    CHECK(!futex_wait(&w, 0, 100));
    uint64_t dt = time_ticks() - t0;
    CHECK(dt >= time_frequency() / 20);   // at least 50 ms: a Windows wait may end a timer tick early
    CHECK(dt < time_frequency() * 2);
}

namespace {
struct Shared {
    std::atomic<uint32_t> word{0};
    std::atomic<int> woke{0};
};
void waiter(void* p) {
    auto* s = static_cast<Shared*>(p);
    while (s->word.load() == 0) futex_wait(&s->word, 0, 5000);
    s->woke++;
}
}  // namespace

NXTEST(wake_one_and_all) {
    Shared s;
    Thread* t[3];
    for (auto& x : t) {
        x = thread_create({}, waiter, &s);
        REQUIRE(x != nullptr);
    }
    sleep_for_ms(30);
    CHECK_EQ(s.woke.load(), 0);
    s.word = 1;
    futex_wake_one(&s.word);
    for (int i = 0; i < 2000 && s.woke.load() < 1; i++) sleep_for_ms(1);
    CHECK(s.woke.load() >= 1);
    futex_wake_all(&s.word);
    for (auto& x : t) thread_join(x);
    CHECK_EQ(s.woke.load(), 3);
}
