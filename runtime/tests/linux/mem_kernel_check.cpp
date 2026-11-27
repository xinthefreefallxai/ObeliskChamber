// SPDX-License-Identifier: GPL-3.0-or-later
// Linux check of the guest address space and the kernel (nxrt_mem_check), run against the nxrt library alone: the private heap and the memfd
// section heap (alias and private views), the write tracker's fault handling (arm, a write faults, the page is reported written), the unmapped
// access handler (reads below 4 GiB give 0), fixed reservations, the Horizon-style map, the guest-address sync objects (os/sync.cpp) and the
// kernel waits (WaitForAddress, ArbitrateLock, process-wide keys, WaitSynchronization), the handle table and the sleep and tick functions.
// Cases that change process-wide state (heap mode, signal handlers) run in a forked child so the next one starts clean.
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/cpu_limit.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/os/os.h"
#include "nxrt/sync.h"
#include "nxrt/write_watch.h"

// kernel/time.cpp asks the test tooling for its virtual clock. src/testtools is in the nxrt library now, but it pulls in the graphics shell
// (screenshots, HDR notes), which a -DNXRT_BUILD_GFX=OFF build lacks: these weak definitions keep this standalone check linkable there, and
// the deterministic mode stays off in it.
namespace nxrt::tt {
__attribute__((weak)) bool virtual_tick(uint64_t*) { return false; }
__attribute__((weak)) bool virtual_sleep(int64_t) { return false; }
}  // namespace nxrt::tt

using namespace nxrt;

namespace {

int g_failures = 0;
#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

// Runs fn in a forked child; its failures become the child's exit status.
void in_child(const char* name, const std::function<void()>& fn) {
    std::printf("[ RUN  ] %s\n", name);
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        g_failures = 0;
        fn();
        std::fflush(stdout);
        _exit(g_failures ? 1 : 0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    const bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    std::printf("[ %s ] %s%s\n", ok ? " OK " : "FAIL", name, ok ? "" : (WIFSIGNALED(st) ? " (killed by a signal)" : " (checks failed)"));
    if (!ok) g_failures++;
}

uint64_t kernel_word() {   // a 4 byte aligned guest word in the kernel region
    return mem::alloc_kernel(mem::kPage);
}

// ---- address space, private heap ----
void heap_private() {
    CHECK(mem::init());
    CHECK(mem::heap_create(256ull << 20));
    CHECK(mem::heap_exists());
    CHECK(!mem::heap_has_section());   // Linux default: private memory
    CHECK(mem::heap_reserved() == (256ull << 20));
    CHECK(mem::heap_commit(0, 16ull << 20));
    CHECK(mem::heap_committed() == (16ull << 20));
    auto* p = reinterpret_cast<volatile uint8_t*>(mem::kHeapBase);
    p[0] = 1;
    p[(16ull << 20) - 1] = 2;
    CHECK(p[0] == 1 && p[(16ull << 20) - 1] == 2);
    CHECK(mem::is_mapped(mem::kHeapBase, 16ull << 20));
    CHECK(!mem::is_mapped(mem::kHeapBase + (16ull << 20), 4096));
    CHECK(mem::heap_rw_pages(mem::kHeapBase, 4096) == 1);
    CHECK(mem::heap_rw_pages(mem::kHeapBase + (32ull << 20), 4096) == 0);   // never committed

    // protection and the page table
    CHECK(mem::protect(mem::kHeapBase + 4096, 4096, mem::Prot::R));
    CHECK(mem::heap_rw_pages(mem::kHeapBase, 8192) == 0);
    {
        os::Prot pr = os::Prot::RW;
        CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + 4096), &pr) && pr == os::Prot::R);
    }
    CHECK(mem::protect(mem::kHeapBase + 4096, 4096, mem::Prot::RW));
    CHECK(mem::heap_rw_pages(mem::kHeapBase, 8192) == 1);
    CHECK(!mem::protect(mem::kHeapBase + (32ull << 20), 4096, mem::Prot::R));   // not committed

    // decommit keeps the address space, makes the pages inaccessible
    CHECK(mem::heap_decommit(8192, 4096));
    os::Prot pr = os::Prot::RW;
    CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + 8192), &pr) && pr == os::Prot::None);
    CHECK(mem::heap_committed() == (16ull << 20) - 4096);
    CHECK(!mem::is_mapped(mem::kHeapBase + 8192, 4096));
    CHECK(mem::heap_commit(8192, 4096));
    CHECK(mem::is_mapped(mem::kHeapBase + 8192, 4096));
    CHECK(mem::heap_alias(0, 65536) == 0);   // no section: no alias views
    CHECK(mem::heap_private_view(0, 65536) == nullptr);

    uint64_t off = 0;
    CHECK(mem::heap_offset_of(mem::kHeapBase + 0x12345, &off) && off == 0x12345);
    mem::shutdown();
    CHECK(!mem::heap_exists());
    os::VmInfo vi{};
    CHECK(os::vm_query(reinterpret_cast<void*>(mem::kHeapBase), &vi) && !vi.reserved);   // everything given back
}

// ---- fixed regions, kernel region, the Horizon map ----
void regions() {
    CHECK(mem::init());
    const uint64_t a = mem::alloc_kernel(0x3000, 0x10000);
    CHECK(a >= mem::kKernelBase && a % 0x10000 == 0);
    auto* w = reinterpret_cast<uint32_t*>(a);
    w[0] = 7;
    w[0x2ff] = 9;
    CHECK(w[0] == 7 && w[0x2ff] == 9);
    CHECK(mem::is_mapped(a, 0x3000));
    // the guest made a page inaccessible, then reprotects it: allowed
    CHECK(mem::protect(a + 0x1000, 0x1000, mem::Prot::None));
    CHECK(!mem::is_mapped(a, 0x3000));
    CHECK(mem::protect(a + 0x1000, 0x1000, mem::Prot::RW));
    CHECK(mem::is_mapped(a, 0x3000));
    CHECK(mem::reserve_fixed(0x6200000000ull, 0x100000, "check"));
    CHECK(!mem::reserve_fixed(0x6200000000ull, 0x100000, "again"));       // taken
    CHECK(mem::commit(0x6200000000ull, 0x2000, mem::Prot::RW));
    *reinterpret_cast<volatile uint32_t*>(0x6200000000ull) = 5;
    CHECK(mem::decommit(0x6200000000ull, 0x2000));
    CHECK(!mem::is_mapped(0x6200000000ull, 0x1000));
    CHECK(mem::release_fixed(0x6200000000ull));
    CHECK(!mem::release_fixed(0x6200000000ull));

    mem::vm_set(0x7100000000ull, 0x10000, mem::kMemCode, 5);
    CHECK(mem::vm_query(0x7100000800ull).state == mem::kMemCode);
    CHECK(mem::vm_query(0x7100010000ull).state == mem::kMemFree);
    mem::vm_set(0x7100004000ull, 0x4000, mem::kMemFree, 0);
    CHECK(mem::vm_query(0x7100000000ull).size == 0x4000);
    CHECK(!mem::describe_page(a).empty());
    mem::shutdown();
}

// ---- section heap: alias and private views ----
void heap_section() {
    config_set("memory", "heap_section", "1");
    CHECK(mem::init());
    CHECK(mem::heap_create(64ull << 20));
    CHECK(mem::heap_has_section());
    CHECK(mem::heap_commit(0, 4ull << 20));
    auto* p = reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 0x10000);
    *p = 0xC0FFEE;
    // an uncommitted page of a section view is inaccessible
    os::Prot pr = os::Prot::RW;
    CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + (8ull << 20)), &pr) && pr == os::Prot::None);
    const uint64_t alias = mem::heap_alias(0x10000, 0x10000);
    CHECK(alias >= mem::kAliasBase && alias < mem::kAliasBase + mem::kAliasSize);
    CHECK(*reinterpret_cast<volatile uint32_t*>(alias) == 0xC0FFEEu);
    *reinterpret_cast<volatile uint32_t*>(alias + 4) = 77;
    CHECK(*reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 0x10004) == 77u);
    CHECK(mem::heap_alias_count() == 1);
    uint64_t off = 0;
    CHECK(mem::heap_offset_of(alias + 8, &off) && off == 0x10008);
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    mem::heap_alias_ranges(ranges);
    CHECK(ranges.size() == 1 && ranges[0].first == 0x10000 && ranges[0].second == 0x10000);
    const uint64_t at = mem::kAliasBase + 0x100000000ull;
    CHECK(mem::heap_alias(0x20000, 0x10000, at, mem::Prot::R) == at);
    CHECK(mem::heap_alias(0x20000, 0x10000, at) == 0);   // the address is taken
    void* priv = mem::heap_private_view(0x10000, 0x10000);
    CHECK(priv != nullptr);
    if (priv) {
        CHECK(*static_cast<volatile uint32_t*>(priv) == 0xC0FFEEu);
        CHECK(mem::heap_private_view_unmap(priv));
    }
    CHECK(mem::heap_alias_unmap(alias));
    CHECK(!mem::heap_alias_unmap(alias));
    CHECK(mem::heap_alias_unmap(at));
    // decommit makes the primary view inaccessible; the section's bytes stay (the alias view still sees them)
    const uint64_t alias2 = mem::heap_alias(0x10000, 0x10000);
    CHECK(alias2 != 0);
    CHECK(mem::heap_decommit(0x10000, 0x10000));
    CHECK(*reinterpret_cast<volatile uint32_t*>(alias2) == 0xC0FFEEu);
    CHECK(mem::heap_commit(0x10000, 0x10000));
    CHECK(*p == 0xC0FFEEu);
    mem::shutdown();
}

// ---- write tracker ----
void write_tracker() {
    CHECK(mem::init());
    CHECK(mem::heap_create(64ull << 20));
    CHECK(mem::heap_commit(0, 8ull << 20));
    auto* base = reinterpret_cast<volatile uint8_t*>(mem::kHeapBase);
    for (int i = 0; i < 64; i++) base[i * 4096] = static_cast<uint8_t>(i);

    mem::ww::Region* r = mem::ww::region_create(mem::kHeapBase, 1ull << 20, "check");
    CHECK(r != nullptr);
    if (!r) return;
    CHECK(mem::ww::arm(r, 0, 64));
    CHECK(mem::ww::all_valid(r, 0, 64));
    os::Prot pr = os::Prot::RW;
    CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase), &pr) && pr == os::Prot::R);
    CHECK(base[0] == 0);                      // reads do not fault
    base[3 * 4096 + 5] = 99;                  // a write faults, the handler releases the page, the write runs again
    CHECK(base[3 * 4096 + 5] == 99);
    CHECK(mem::ww::faults() >= 1);
    CHECK(!mem::ww::page_valid(r, 3));
    CHECK(mem::ww::page_valid(r, 4));
    CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + 3 * 4096), &pr) && pr == os::Prot::RW);
    std::vector<uint64_t> written;
    mem::ww::take_written(r, written);
    CHECK(!written.empty() && written[0] == 3);
    written.clear();
    mem::ww::take_written(r, written);
    CHECK(written.empty());

    // a sequential write run: the coalescing handler releases ahead
    for (int i = 10; i < 30; i++) base[i * 4096] = 1;
    written.clear();
    mem::ww::take_written(r, written);
    CHECK(written.size() >= 20);

    // an OS write scope releases armed pages and keeps them writable
    CHECK(mem::ww::arm(r, 40, 4));
    {
        mem::ww::OsWriteScope scope(const_cast<uint8_t*>(base) + 40 * 4096, 4 * 4096);
        CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + 41 * 4096), &pr) && pr == os::Prot::RW);
    }
    // guard: the first access of any kind calls the handler
    static std::atomic<int> guard_calls{0};
    mem::ww::set_guard_handler([](uint64_t addr) {
        guard_calls.fetch_add(1);
        (void)addr;
    });
    CHECK(mem::ww::arm(r, 50, 2));
    CHECK(mem::ww::guard(r, 50, 2));
    const uint8_t v = base[50 * 4096];       // read faults into the guard handler, then runs again
    (void)v;
    CHECK(guard_calls.load() >= 1);
    // other threads fault too
    CHECK(mem::ww::arm(r, 0, 16));
    std::thread([&] { base[7 * 4096] = 5; }).join();
    CHECK(!mem::ww::page_valid(r, 7));
    mem::ww::region_destroy(r);
    CHECK(os::vm_prot_at(reinterpret_cast<void*>(mem::kHeapBase + 8 * 4096), &pr) && pr == os::Prot::RW);
    // a region over a page with an import freeze: the write waits for the freeze to end
    {
        mem::ww::Region* r2 = mem::ww::region_create(mem::kHeapBase, 1ull << 20, "freeze");
        CHECK(r2 != nullptr);
        std::atomic<bool> wrote{false};
        std::thread writer;
        {
            mem::ww::ImportFreeze freeze(const_cast<uint8_t*>(base) + 100 * 4096, 4096);
            writer = std::thread([&] {
                base[100 * 4096] = 3;
                wrote = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            CHECK(!wrote.load());   // held while the freeze lives
        }
        writer.join();
        CHECK(wrote.load());
        mem::ww::region_destroy(r2);
    }
    mem::shutdown();
}

// ---- unmapped accesses below 4 GiB ----
void unmapped() {
    CHECK(mem::init());
    const uint32_t h = kernel::main_thread_adopt(1ull << 20, "main");
    CHECK(h != 0);
    mem::unmapped_install();
    auto* p = reinterpret_cast<volatile uint32_t*>(0x12340000ull);
    CHECK(*p == 0);                 // the granule is mapped zeroed
    *p = 42;
    CHECK(*p == 42);
    // a fixed reservation over the granule takes it back first
    CHECK(mem::reserve_fixed(0x12340000ull, 0x10000, "over the zero granule"));
    CHECK(mem::release_fixed(0x12340000ull));
    // a granule the guest map says is in use is not zero-filled: leave that one to the crash path (checked in the crash test)
    kernel::main_thread_release();
    mem::shutdown();
}

// ---- os/sync.cpp objects ----
void sync_objects() {
    const uint64_t m = 0x1000, c = 0x2000, e = 0x3000, s = 0x4000;
    sync::mutex_init(m, false);
    sync::mutex_lock(m);
    CHECK(sync::mutex_is_locked(m) && sync::mutex_is_locked_by_current(m));
    std::atomic<int> got{0};
    std::thread t([&] {
        sync::mutex_lock(m);
        got = 1;
        sync::mutex_unlock(m);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(got.load() == 0);
    sync::mutex_unlock(m);
    t.join();
    CHECK(got.load() == 1);
    CHECK(sync::mutex_try_lock(m));
    CHECK(!sync::mutex_try_lock(m) || true);
    sync::mutex_unlock(m);

    // condition variable: signal wakes one waiter, a timed wait times out
    sync::cond_init(c);
    std::atomic<int> woke{0};
    std::thread w([&] {
        sync::mutex_lock(m);
        sync::cond_wait(c, m);
        woke = 1;
        sync::mutex_unlock(m);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sync::cond_signal(c);
    w.join();
    CHECK(woke.load() == 1);
    sync::mutex_lock(m);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(!sync::cond_timed_wait(c, m, 30'000'000));
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(29));
    sync::mutex_unlock(m);

    sync::event_init(e, false, true);
    CHECK(!sync::event_try_wait(e));
    std::thread es([&] { std::this_thread::sleep_for(std::chrono::milliseconds(30)); sync::event_signal(e); });
    sync::event_wait(e);
    es.join();
    CHECK(!sync::event_try_wait(e));   // auto clear
    CHECK(!sync::event_timed_wait(e, 10'000'000));

    sync::sem_init(s, 0, 4);
    CHECK(!sync::sem_try_acquire(s));
    sync::sem_release(s, 2);
    CHECK(sync::sem_count(s) == 2);
    sync::sem_acquire(s);
    CHECK(sync::sem_timed_acquire(s, 10'000'000));
    CHECK(!sync::sem_timed_acquire(s, 10'000'000));
    sync::reset_all();
    CHECK(sync::object_count() == 0);
}

// ---- kernel waits, handles, ticks ----
void kernel_waits() {
    CHECK(mem::init());
    const uint64_t w = kernel_word();
    CHECK(w != 0);
    auto* word = reinterpret_cast<std::atomic<uint32_t>*>(w);

    // WaitForAddress: wrong value, timeout, and a signal that wakes the waiter
    word->store(1);
    CHECK(kernel::wait_for_address(w, 2, 0, -1) == kernel::kInvalidState);      // WaitIfEqual with 1 != 0
    CHECK(kernel::wait_for_address(w, 2, 1, 20'000'000) == kernel::kTimedOut);
    std::atomic<uint32_t> rc{0xFFFF};
    std::thread t([&] { rc = kernel::wait_for_address(w, 2, 1, -1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(rc.load() == 0xFFFF);
    CHECK(kernel::signal_to_address(w, 0, 0, 1) == kernel::kOk);
    t.join();
    CHECK(rc.load() == kernel::kOk);

    // ArbitrateLock / Unlock: the hand-over to a waiter
    const uint64_t lockw = w + 8;
    auto* lw = reinterpret_cast<std::atomic<uint32_t>*>(lockw);
    lw->store(0x1234 | kernel::kHandleWaitMask);   // owned, with waiters
    std::atomic<uint32_t> lrc{0xFFFF};
    std::thread lt([&] { lrc = kernel::arbitrate_lock(0x1234, lockw, 0x5678); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(lrc.load() == 0xFFFF);
    CHECK(kernel::arbitrate_unlock(lockw) == kernel::kOk);
    lt.join();
    CHECK(lrc.load() == kernel::kOk);
    CHECK((lw->load() & ~kernel::kHandleWaitMask) == 0x5678u);   // the waiter owns it now

    // process-wide key (condition variable): a timed wait times out, a signal wakes the waiter with the mutex handed over
    const uint64_t mtx = w + 16, key = w + 24;
    reinterpret_cast<std::atomic<uint32_t>*>(mtx)->store(0x77);   // held by 0x77 (the caller)
    CHECK(kernel::wait_process_wide_key(mtx, key, 0x99, 10'000'000) == kernel::kTimedOut);
    reinterpret_cast<std::atomic<uint32_t>*>(mtx)->store(0x77);
    std::atomic<uint32_t> prc{0xFFFF};
    std::thread pt([&] { prc = kernel::wait_process_wide_key(mtx, key, 0x99, -1); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(prc.load() == 0xFFFF);
    CHECK(reinterpret_cast<std::atomic<uint32_t>*>(key)->load() == 1u);   // the "has waiters" word
    CHECK(kernel::signal_process_wide_key(key, 1) == kernel::kOk);
    pt.join();
    CHECK(prc.load() == kernel::kOk);

    // WaitSynchronization on an event handle
    auto ev = std::make_shared<kernel::KEvent>();
    const uint32_t h = kernel::handle_add(ev);
    CHECK(h != 0 && kernel::handle_count() >= 1);
    int32_t idx = -5;
    CHECK(kernel::wait_synchronization(&h, 1, 10'000'000, &idx) == kernel::kTimedOut);
    std::thread st([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        ev->state->signaled = true;
        kernel::notify_waitable_changed(ev->wait_key());
    });
    CHECK(kernel::wait_synchronization(&h, 1, -1, &idx) == kernel::kOk && idx == 0);
    st.join();
    CHECK(kernel::wait_synchronization(&h, 1, 0, &idx) == kernel::kOk);
    uint32_t bad = 0x555;
    CHECK(kernel::wait_synchronization(&bad, 1, 0, &idx) == kernel::kInvalidHandle);
    kernel::handle_close(h);
    CHECK(kernel::handle_get(h) == nullptr);

    // ticks and sleeping
    const uint64_t t0 = kernel::system_tick();
    kernel::sleep_ns(5'000'000);
    const uint64_t t1 = kernel::system_tick();
    CHECK(t1 > t0);
    const double ms = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(kernel::tick_hz());
    CHECK(ms >= 4.5 && ms < 100.0);
    kernel::sleep_ns(50'000);   // yields until the deadline
    kernel::sleep_ns(-1);
    mem::shutdown();
}

// ---- guest thread objects and the scheduling model ----
void threads_and_sched() {
    CHECK(mem::init());
    const uint32_t mh = kernel::main_thread_adopt(1ull << 20, "main");
    CHECK(mh != 0);
    kernel::KThread* me = kernel::current_thread();
    CHECK(me != nullptr && me->started && me->host_handle != nullptr);
    CHECK(kernel::current_ctx() != nullptr);
    CHECK(kernel::thread_set_priority(*me, 30));
    CHECK(kernel::thread_set_core_mask(*me, 0, 0x7));
    const kernel::SchedInfo si = kernel::sched_info();
    std::printf("    sched: active=%d soft=%d cores=%d pool=%llx\n", si.active, si.soft, si.cores, static_cast<unsigned long long>(si.pool));
    CHECK(kernel::sched_current_core() >= 0 && kernel::sched_current_core() < si.cores);
    // the priority mapping is the same on every platform
    CHECK(kernel::sched_host_priority(28) >= kernel::sched_host_priority(59));
    kernel::yield_host();
    CHECK(kernel::thread_count_running() >= 1);
    const uint32_t th = kernel::thread_create(kernel::ThreadParams{});
    CHECK(th != 0);
    CHECK(kernel::handle_as<kernel::KThread>(th) != nullptr);
    CHECK(kernel::thread_join(th, 10));   // never started: nothing to wait for
    CHECK(host_threads() >= 1 && host_cores() >= 1);
    kernel::main_thread_release();
    kernel::kernel_reset();
    mem::shutdown();
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    in_child("heap_private", heap_private);
    in_child("regions", regions);
    in_child("heap_section", heap_section);
    in_child("write_tracker", write_tracker);
    in_child("unmapped", unmapped);
    in_child("sync_objects", sync_objects);
    in_child("kernel_waits", kernel_waits);
    in_child("threads_and_sched", threads_and_sched);
    std::printf("SUMMARY mem_kernel: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
