// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os fault dispatch: lazy commit of a reserved page on first touch (read and write), handler priority order and chaining, the
// access kind (an instruction fetch is reported as such, not as a read).
#include <atomic>

#include "nxrt/os/fault.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/vm.h"
#include "test_framework.h"
NXTEST_GROUP(os_fault)

using namespace nxrt::os;

namespace {
struct Lazy {
    uintptr_t lo, hi;
    std::atomic<int> faults{0};
    std::atomic<int> writes{0};
    std::atomic<uintptr_t> last_addr{0};
    std::atomic<uintptr_t> last_pc{0};
};
FaultAction commit_on_touch(const FaultInfo& fi, void* user) {
    auto* l = static_cast<Lazy*>(user);
    if (fi.address < l->lo || fi.address >= l->hi) return FaultAction::Continue;
    l->faults++;
    if (fi.is_write) l->writes++;
    l->last_addr = fi.address;
    l->last_pc = fi.pc;
    uintptr_t page = fi.address & ~uintptr_t(page_size() - 1);
    return vm_commit(reinterpret_cast<void*>(page), page_size(), Prot::RW) ? FaultAction::Retry : FaultAction::Continue;
}
}  // namespace

NXTEST(lazy_commit_read_and_write) {
    fault_thread_init();
    const size_t ps = page_size();
    const uintptr_t base = 0x60'4000'0000ull;
    REQUIRE(vm_reserve(base, 8 * ps) != nullptr);
    Lazy lz;
    lz.lo = base;
    lz.hi = base + 8 * ps;
    void* tok = fault_add_handler(10, commit_on_touch, &lz);
    REQUIRE(tok != nullptr);

    volatile char* p = reinterpret_cast<volatile char*>(base);
    char v = p[ps + 5];                 // read fault on page 1
    CHECK_EQ(v, char(0));
    CHECK_EQ(lz.faults.load(), 1);
    CHECK_EQ(lz.writes.load(), 0);
    CHECK_EQ(lz.last_addr.load(), base + ps + 5);
    CHECK(lz.last_pc.load() != 0);

    p[3 * ps + 7] = 9;                  // write fault on page 3
    CHECK_EQ(lz.faults.load(), 2);
    CHECK_EQ(lz.writes.load(), 1);
    CHECK_EQ(p[3 * ps + 7], char(9));

    p[ps + 6] = 1;                      // page 1 is committed already: no fault
    CHECK_EQ(lz.faults.load(), 2);

    // a thread created by the layer faults the same way (its own alternate stack)
    struct Arg { volatile char* p; } arg{p + 6 * ps};
    Thread* t = thread_create({}, [](void* a) { *static_cast<Arg*>(a)->p = 5; }, &arg);
    REQUIRE(t != nullptr);
    thread_join(t);
    CHECK_EQ(lz.faults.load(), 3);
    CHECK_EQ(p[6 * ps], char(5));

    fault_remove_handler(tok);
    vm_release(reinterpret_cast<void*>(base), 8 * ps);
}

namespace {
struct Order {
    std::atomic<int> seq{0};
    std::atomic<int> hi_seen{0}, mid_seen{0};
};
FaultAction hi_handler(const FaultInfo& fi, void* user) {
    auto* o = static_cast<Order*>(user);
    o->hi_seen = ++o->seq;
    return FaultAction::Continue;   // not mine: fall through
}
FaultAction mid_handler(const FaultInfo& fi, void* user) {
    auto* o = static_cast<Order*>(user);
    o->mid_seen = ++o->seq;
    uintptr_t page = fi.address & ~uintptr_t(page_size() - 1);
    return vm_commit(reinterpret_cast<void*>(page), page_size(), Prot::RW) ? FaultAction::Retry : FaultAction::Continue;
}
FaultAction never_handler(const FaultInfo&, void* user) {
    static_cast<std::atomic<int>*>(user)->fetch_add(1);
    return FaultAction::Retry;
}
}  // namespace

NXTEST(priority_order_and_chaining) {
    fault_thread_init();
    const uintptr_t base = 0x60'4100'0000ull;
    REQUIRE(vm_reserve(base, page_size()) != nullptr);
    Order o;
    std::atomic<int> low_calls{0};
    // registered out of order on purpose: the priority decides, not the registration order
    void* t_low = fault_add_handler(-5, never_handler, &low_calls);
    void* t_mid = fault_add_handler(5, mid_handler, &o);
    void* t_hi = fault_add_handler(50, hi_handler, &o);
    REQUIRE(t_low && t_mid && t_hi);

    *reinterpret_cast<volatile char*>(base + 100) = 1;
    CHECK_EQ(o.hi_seen.load(), 1);    // the high handler ran first and passed the fault on
    CHECK_EQ(o.mid_seen.load(), 2);   // the next one fixed it
    CHECK_EQ(low_calls.load(), 0);    // and the chain stopped there

    fault_remove_handler(t_hi);
    fault_remove_handler(t_mid);
    fault_remove_handler(t_low);
    vm_release(reinterpret_cast<void*>(base), page_size());
}

NXTEST(guarded_call_survives_an_unhandled_fault) {
    fault_thread_init();
    const uintptr_t base = 0x60'4200'0000ull;
    REQUIRE(vm_reserve(base, 2 * page_size()) != nullptr);   // reserved, no access
    volatile char* p = reinterpret_cast<volatile char*>(base);
    struct Arg { volatile char* p; int out; } a{p, 0};
    // nothing handles the fault: the guarded call ends and reports it
    CHECK(!fault_guarded([](void* x) { auto* g = static_cast<Arg*>(x); g->out = *g->p; }, &a));
    // a call that does not fault finishes
    CHECK(fault_guarded([](void* x) { static_cast<Arg*>(x)->out = 7; }, &a));
    CHECK_EQ(a.out, 7);
    // nesting: the inner guard takes its own fault, the outer call goes on
    struct Nest { Arg* a; bool inner_ok; } n{&a, true};
    CHECK(fault_guarded([](void* x) {
        auto* nn = static_cast<Nest*>(x);
        nn->inner_ok = fault_guarded([](void* y) { auto* g = static_cast<Arg*>(y); g->out = *g->p; }, nn->a);
    }, &n));
    CHECK(!n.inner_ok);
    // a registered handler that fixes the fault wins over the guard
    Lazy lz;
    lz.lo = base;
    lz.hi = base + 2 * page_size();
    void* tok = fault_add_handler(10, commit_on_touch, &lz);
    REQUIRE(tok != nullptr);
    CHECK(fault_guarded([](void* x) { auto* g = static_cast<Arg*>(x); g->out = *g->p + 3; }, &a));
    CHECK_EQ(a.out, 3);
    CHECK_EQ(lz.faults.load(), 1);
    fault_remove_handler(tok);
    vm_release(reinterpret_cast<void*>(base), 2 * page_size());
}

namespace {
struct ExecProbe {
    uintptr_t code, data;   // a read-only page holding a ret, and a reserved page
    std::atomic<int> exec_faults{0}, read_faults{0}, other{0};
};
FaultAction exec_probe(const FaultInfo& fi, void* user) {
    auto* e = static_cast<ExecProbe*>(user);
    const uintptr_t page = fi.address & ~uintptr_t(page_size() - 1);
    if (page == e->code) {
        if (fi.is_exec && !fi.is_write) e->exec_faults++;
        else e->other++;
        return vm_protect(reinterpret_cast<void*>(page), page_size(), Prot::RX) ? FaultAction::Retry : FaultAction::Continue;
    }
    if (page == e->data) {
        if (!fi.is_exec && !fi.is_write) e->read_faults++;
        else e->other++;
        return vm_commit(reinterpret_cast<void*>(page), page_size(), Prot::RW) ? FaultAction::Retry : FaultAction::Continue;
    }
    return FaultAction::Continue;
}
}  // namespace

// Running code on a read-only page faults as an instruction fetch (Windows: a DEP fault, kind 8): handlers that retry plain reads on a
// readable page (lazy commit, write tracking) must not take it, or it would run again forever. A read of a reserved page is not one.
NXTEST(exec_fault_is_not_a_read) {
    fault_thread_init();
    const size_t ps = page_size();
    const uintptr_t base = 0x60'5000'0000ull;
    REQUIRE(vm_reserve(base, 2 * ps) != nullptr);
    REQUIRE(vm_commit(reinterpret_cast<void*>(base), ps, Prot::RW));
    *reinterpret_cast<volatile unsigned char*>(base) = 0xC3;   // ret
    REQUIRE(vm_protect(reinterpret_cast<void*>(base), ps, Prot::R));
    ExecProbe e;
    e.code = base;
    e.data = base + ps;
    void* tok = fault_add_handler(10, exec_probe, &e);
    REQUIRE(tok != nullptr);

    auto fn = reinterpret_cast<void (*)()>(base);
    fn();                                                   // execute fault, then the ret runs on the RX page
    CHECK_EQ(e.exec_faults.load(), 1);
    char v = reinterpret_cast<volatile char*>(base + ps)[3];   // read fault on the reserved page
    CHECK_EQ(v, char(0));
    CHECK_EQ(e.read_faults.load(), 1);
    CHECK_EQ(e.other.load(), 0);

    fault_remove_handler(tok);
    vm_release(reinterpret_cast<void*>(base), 2 * ps);
}

// A handler that itself faults inside a guarded call: every such call returns false, however many there were before.
NXTEST(guarded_call_survives_faulting_handlers) {
    const size_t ps = page_size();
    void* base = vm_reserve(0, 2 * ps);   // never committed: any access faults
    REQUIRE(base != nullptr);
    void* tok = fault_add_handler(5, [](const FaultInfo& fi, void* p) {
        // on the first page: faults on the second one, whose own fault nobody fixes
        if (fi.address - reinterpret_cast<uintptr_t>(p) < page_size()) static_cast<volatile char*>(p)[page_size()] = 1;
        return FaultAction::Continue;
    }, base);
    REQUIRE(tok != nullptr);
    for (int i = 0; i < 6; i++) CHECK(!fault_guarded([](void* p) { *static_cast<volatile char*>(p) = 1; }, base));
    fault_remove_handler(tok);
    vm_release(base, 2 * ps);
}
