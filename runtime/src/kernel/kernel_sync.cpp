// SPDX-License-Identifier: GPL-3.0-or-later
// Kernel-level synchronisation with the semantics of the Horizon SVCs: ArbitrateLock/Unlock (guest mutex words),
// WaitProcessWideKeyAtomic/SignalProcessWideKey (condition variables), WaitForAddress/SignalToAddress, WaitSynchronization and
// CancelSynchronization. The recompiled SDK's nn::os mutexes and condition variables sit on these.
// Logic ported from SuperMarioWonderRecomp runtime/src/kernel.cpp (MIT, Copyright (c) 2026 BelmanteGu; see THIRD_PARTY_NOTICES.md),
// reworked: one SRWLOCK kernel lock (os::Mutex; std::mutex on Linux), a condition variable per thread, waiters woken in priority order, a pending
// CancelSynchronization is remembered until the next wait.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <vector>

#include "kernel_internal.h"
#include "nxrt/config.h"
#include "nxrt/cpu_limit.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/os/os.h"

namespace nxrt::kernel {
namespace detail {

os::Mutex g_k;

namespace {
std::vector<KThread*> g_sync_waiters;    // in WaitSynchronization: woken by any change of waitable state
std::vector<KThread*> g_mutex_waiters;   // waiting for a guest mutex word to be handed over
std::vector<KThread*> g_cv_waiters;      // waiting on a process-wide key
std::vector<KThread*> g_addr_waiters;    // WaitForAddress

std::atomic<uint64_t> g_sync_wakes{0};

// [kernel] lock_stats = <seconds> (env NXRT_KERNEL_LOCK_STATS, default 0 = off): per guest mutex word, how often ArbitrateLock was entered,
// how often it found the mutex free already (after lock_spin_us or the race), queued and for how long, how often an unlock handed it over to
// a sleeping waiter, how often a thread came for it while it was handed over and its new owner had not run yet (a convoy), and
// lock_spin_us polls (time, how many ended with the owner's release); the 10 words with the most
// time blocked plus polled and the guest call chains that take each, every <seconds>. Counted under g_k.
// Each word also keeps its most frequent guest call chains into ArbitrateLock: the first three return addresses in the game's own module
// (main) found from x30 and the frame-pointer chain, the way [diag] wait_sites names its wait sites (svc.cpp wait_site_record), so a hot
// word is named by the game code that takes it rather than by the SDK's lock function.
struct LockChain { uint64_t ra[3] = {}; uint64_t n = 0; };
struct LockStat {
    uint64_t calls = 0, free_at_entry = 0, blocked = 0, blocked_ticks = 0, main_blocked = 0, main_ticks = 0, handovers = 0, convoys = 0,
             spins = 0, spin_free = 0, spin_ticks = 0, main_spin_ticks = 0;
    LockChain chains[4];          // the first 4 distinct chains seen in the window, with their counts
    uint64_t other_chains = 0;    // calls from chains beyond those
};
// The calling guest thread's chain. Frames live just above sp on the thread's own stack, so a frame pointer outside [sp, sp + 256 KiB) or
// not above the last one ends the walk: no memory query per step (svc.cpp does the same). Zeros where fewer than three are found.
LockChain guest_chain() {
    LockChain c;
    const ::Ctx* ctx = current_ctx();
    static std::atomic<const Module*> s_main{nullptr};   // looked up until the game's module is loaded
    const Module* main_mod = s_main.load(std::memory_order_acquire);
    if (!main_mod && (main_mod = module_by_name("main"))) s_main.store(main_mod, std::memory_order_release);
    if (!ctx || !main_mod) return c;
    int k = 0;
    if (main_mod->contains(ctx->x[30])) c.ra[k++] = ctx->x[30];
    uint64_t fp = ctx->x[29];
    const uint64_t sp = ctx->x[31];
    for (int depth = 0; depth < 12 && k < 3 && fp && (fp & 7) == 0; ++depth) {
        if (fp < sp || fp - sp > (256u << 10)) break;
        uint64_t next, lr;
        std::memcpy(&next, reinterpret_cast<const void*>(fp), 8);
        std::memcpy(&lr, reinterpret_cast<const void*>(fp + 8), 8);
        if (main_mod->contains(lr) && (k == 0 || c.ra[k - 1] != lr)) c.ra[k++] = lr;
        if (next <= fp) break;
        fp = next;
    }
    return c;
}
void note_chain(LockStat& l, const LockChain& c) {
    for (LockChain& e : l.chains) {
        if (e.n && e.ra[0] == c.ra[0] && e.ra[1] == c.ra[1] && e.ra[2] == c.ra[2]) { e.n++; return; }
        if (!e.n) { e = c; e.n = 1; return; }
    }
    l.other_chains++;
}
std::atomic<std::unordered_map<uint64_t, LockStat>*> g_lock_stats{nullptr};
std::unordered_map<uint64_t, const KThread*> g_handed;   // word -> thread an unlock handed it to, until that thread runs (lock_stats only)
bool is_main(const KThread& t) { return t.occ_group == 1 || t.name == "main"; }

struct Guard {
    Guard() {
        if (!g_occ_on) g_k.lock();
        else if (!g_k.try_lock()) occ_lock_contended();   // [kernel] occupancy: counts g_k contention
    }
    ~Guard() { g_k.unlock(); }
};

void remove_from(std::vector<KThread*>& v, KThread* t) { v.erase(std::remove(v.begin(), v.end(), t), v.end()); }

uint32_t load32(uint64_t a) { return __atomic_load_n(reinterpret_cast<uint32_t*>(a), __ATOMIC_SEQ_CST); }
void store32(uint64_t a, uint32_t v) { __atomic_store_n(reinterpret_cast<uint32_t*>(a), v, __ATOMIC_SEQ_CST); }
bool cas32(uint64_t a, uint32_t expected, uint32_t v) {
    return __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(a), &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// The calling guest thread, or a per-host-thread stand-in (tests and host threads that call kernel functions directly).
KThread& self() {
    if (KThread* t = current_thread()) return *t;
    static thread_local KThread host;
    return host;
}

// Highest priority (lowest number) first, FIFO among equals: the order in which Horizon hands a mutex over or signals a key.
KThread* pick_best(std::vector<KThread*>& v, uint64_t KThread::*field, uint64_t value) {
    KThread* best = nullptr;
    for (KThread* t : v)
        if (t->*field == value && (!best || t->prio < best->prio)) best = t;
    return best;
}

// Hands the mutex word at addr to its best waiter (or clears it). g_k held.
void unlock_mutex(uint64_t addr) {
    KThread* next = pick_best(g_mutex_waiters, &KThread::wait_mutex, addr);
    if (!next) {
        store32(addr, 0);
        return;
    }
    int more = 0;
    for (KThread* t : g_mutex_waiters)
        if (t != next && t->wait_mutex == addr) more++;
    remove_from(g_mutex_waiters, next);
    auto* ls = g_lock_stats.load(std::memory_order_relaxed);
    store32(addr, next->wait_tag | (more ? kHandleWaitMask : 0));
    wake_thread(*next);
    if (ls) {
        (*ls)[addr].handovers++;
        g_handed[addr] = next;
    }
}

// Monotonic nanoseconds from the registered console's tick frequency, split so the multiplication cannot overflow.
int64_t now_ns() {
    const uint64_t t = system_tick();
    const uint64_t hz = tick_hz();
    return static_cast<int64_t>((t / hz) * 1000000000ull + (t % hz) * 1000000000ull / hz);
}

// set_blocked_hook: the host thread that runs a hook while it is blocked in a kernel wait, and the hook.
std::atomic<uint32_t> g_blocked_tid{0};
std::atomic<void (*)()> g_blocked_fn{nullptr};

int64_t qpc_now() { return static_cast<int64_t>(os::time_ticks()); }
uint32_t self_tid() {   // the calling thread's host id (a system call on Linux: cached per thread)
    static thread_local const uint32_t id = static_cast<uint32_t>(os::thread_current_id());
    return id;
}
constexpr uint32_t kInfiniteMs = os::kWaitForever;   // INFINITE

// [kernel] wait_stats = <seconds> (env NXRT_KERNEL_WAIT_STATS, default 0 = off): per guest thread, how often it blocked in WaitForAddress,
// ArbitrateLock and WaitProcessWideKeyAtomic, for how long, and the wake latency (wake_thread to the thread running again with the kernel
// lock: the host's wake-up plus the lock), logged every <seconds>. Counted under g_k.
struct WaitStats {
    std::string name;
    int prio = 0, ideal = 0;
    uint64_t mask = 0;
    uint64_t waits[3] = {}, blocked[3] = {};           // per kind: blocks, QPC ticks blocked
    uint64_t woken = 0, spun = 0, lat_sum = 0, lat_max = 0, hist[8] = {};
};
constexpr int64_t kLatBoundsUs[7] = {5, 10, 20, 50, 100, 200, 500};
std::atomic<std::unordered_map<const KThread*, WaitStats>*> g_stats{nullptr};
std::unordered_map<const KThread*, int64_t> g_woken_at;   // g_k held; only while wait_stats is on

// [kernel] spin_us (env NXRT_KERNEL_SPIN_US, default 0 = off): a thread about to sleep in one of those waits first polls its wake flag
// this long with g_k released, so a signal that comes within it reaches the thread without the host's sleep and wake-up.
// [kernel] spin_threads / lock_spin_threads (comma lists of game thread name prefixes, `main` = the main thread; empty = every thread): only
// those threads spin (spin_us) or poll a held mutex (lock_spin_us). spin_us for every thread was a loss in Dagsion (cpu-1 H: the job workers
// and the GFX workers spin each time they go idle, on the processors and SMT siblings the game and render threads need); the waits that the
// frame waits for are main's and the job workers' it waits on.
struct WaitTuning {
    int64_t hz = 1, spin = 0, stats_s = 0, lock_spin = 0;
    std::vector<std::string> spin_names, lock_names;      // empty: every thread
};
std::vector<std::string> name_list(const std::string& csv) {
    std::vector<std::string> v;
    size_t i = 0;
    while (i <= csv.size()) {
        size_t j = csv.find(',', i);
        if (j == std::string::npos) j = csv.size();
        std::string w = csv.substr(i, j - i);
        while (!w.empty() && w.front() == ' ') w.erase(w.begin());
        while (!w.empty() && w.back() == ' ') w.pop_back();
        if (!w.empty()) v.push_back(w);
        i = j + 1;
    }
    return v;
}
bool name_listed(const std::vector<std::string>& v, const char* name) {
    for (const std::string& w : v)
        if (!std::strncmp(name, w.c_str(), w.size())) return true;
    return false;
}
void stats_report_loop(int64_t seconds);
void lock_report_loop(int64_t seconds);
// [kernel] wait_spin (default auto): the measured spin set as the defaults of spin_us = 30, spin_threads = main,Basic_Worker,
// lock_spin_us = 30 and lock_spin_threads = main; each of those keys set in the ini or the environment still wins. Technique and numbers
// from EmblemWeave (metrist38, e5fc38d: 0.4-0.8 ms off main's frame work in the street, 10-35 % fewer frames over 20 ms on a Ryzen 3700X).
// A spinning thread keeps its core busy instead of sleeping, so auto first turned it on only with 8 or more physical cores (the six
// guest cores, the render thread and the driver keep a smaller CPU busy already). Measured since on 4 cores / 8 threads ([sched]
// cpu_limit = 4 on the laptop's i7-10870H, Dec 13 2026, two batches of 5 runs a side, forced on vs off): on was faster, area 3 +2.9 %
// and +1.7 % mean fps with the ranges apart (batch 1 also area 1 +2.7 % and area 5 +2.5 % apart), nothing worse beyond noise. So auto is
// on with 8 or more physical cores, or 4 or more with 8 or more hardware threads (SMT gives the thread that wakes a spinner a processor
// next to it; 4 cores without SMT, and fewer cores, are unmeasured and stay off; 6 cores with SMT are between measured points). Both
// counts are those the process may use (nxrt::host_cores / host_threads: the cores [sched] cpu_limit keeps). true / false force it.
bool wait_spin_on() {
    std::string v = config_get_str("kernel", "wait_spin", "auto");
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v.empty() || v == "auto") {
        const int cores = host_cores();
        const unsigned threads = host_threads();
        const bool r = cores >= 8 || (cores >= 4 && threads >= 8);
        NXLOG_I("kernel", "[kernel] wait_spin = auto: %s (%d physical cores, %u hardware threads)", r ? "on" : "off", cores, threads);
        return r;
    }
    return !(v == "false" || v == "0" || v == "off" || v == "no");
}
const WaitTuning& wait_tuning() {      // first called before g_k is taken (config reads log)
    static const WaitTuning w = [] {
        WaitTuning v;
        v.hz = static_cast<int64_t>(os::time_frequency());
        const bool spin_set = wait_spin_on();
        const int64_t us = config_get_int("kernel", "spin_us", spin_set ? 30 : 0);
        v.spin = us > 0 ? us * v.hz / 1000000 : 0;
        v.stats_s = config_get_int("kernel", "wait_stats", 0);
        // [kernel] lock_spin_us (experiment, notes/threads.md): ArbitrateLock first polls the mutex word this long without the kernel lock and
        // returns (the guest retries its compare-and-swap) when the owner has released it, before it queues as a waiter. A queued waiter is
        // handed the mutex and owns it until the host wakes it (5-10 us), so contended locks convoy; a spinner never makes that hand-over.
        const int64_t lus = config_get_int("kernel", "lock_spin_us", spin_set ? 30 : 0);
        v.lock_spin = lus > 0 ? lus * v.hz / 1000000 : 0;
        const std::string sl = config_get_str("kernel", "spin_threads", spin_set ? "main,Basic_Worker" : ""),
                          ll = config_get_str("kernel", "lock_spin_threads", spin_set ? "main" : "");
        v.spin_names = name_list(sl);
        v.lock_names = name_list(ll);
        if (v.lock_spin) NXLOG_I("kernel", "ArbitrateLock polls the mutex word %lld us before queueing ([kernel] lock_spin_us), threads: %s", static_cast<long long>(lus),
                                 ll.empty() ? "all" : ll.c_str());
        if (v.spin) NXLOG_I("kernel", "waits spin %lld us before sleeping ([kernel] spin_us), threads: %s", static_cast<long long>(us), sl.empty() ? "all" : sl.c_str());
        if (v.stats_s > 0) {
            g_stats.store(new std::unordered_map<const KThread*, WaitStats>, std::memory_order_release);
            std::thread(stats_report_loop, v.stats_s).detach();
        }
        if (const int64_t ls = config_get_int("kernel", "lock_stats", 0); ls > 0) {
            g_lock_stats.store(new std::unordered_map<uint64_t, LockStat>, std::memory_order_release);
            std::thread(lock_report_loop, ls).detach();
            NXLOG_I("kernel", "[kernel] lock_stats: per guest mutex counts every %lld s", static_cast<long long>(ls));
        }
        return v;
    }();
    return w;
}

void stats_report_loop(int64_t seconds) {
    const double us_per_tick = 1e6 / static_cast<double>(wait_tuning().hz);
    for (;;) {
        os::sleep_for_ms(static_cast<uint32_t>(seconds * 1000));
        std::unordered_map<const KThread*, WaitStats> snap;
        {
            std::lock_guard<os::Mutex> lk(g_k);
            snap.swap(*g_stats.load(std::memory_order_acquire));
        }
        std::vector<const WaitStats*> rows;
        for (auto& kv : snap) rows.push_back(&kv.second);
        std::sort(rows.begin(), rows.end(), [](const WaitStats* a, const WaitStats* b) {
            return a->blocked[0] + a->blocked[1] + a->blocked[2] > b->blocked[0] + b->blocked[1] + b->blocked[2];
        });
        for (const WaitStats* s : rows) {
            const uint64_t n = s->waits[0] + s->waits[1] + s->waits[2];
            if (!n) continue;
            char hist[160];
            int len = 0;
            for (int i = 0; i < 8 && s->woken; i++)
                len += std::snprintf(hist + len, sizeof hist - len, "%s%s%lld %.0f%%", i ? ", " : "", i < 7 ? "<" : ">=",
                                     static_cast<long long>(kLatBoundsUs[i < 7 ? i : 6]), 100.0 * s->hist[i] / s->woken);
            NXLOG_I("kernel", "waits in %llds: %s (prio %d, core %d of %llx) blocked %llu times %.1f ms (address %llu %.1f ms, mutex %llu %.1f ms, cv %llu %.1f ms), "
                    "spin caught %llu; woken %llu, wake latency mean %.1f us max %.0f us (us: %s)", static_cast<long long>(seconds), s->name.c_str(), s->prio,
                    s->ideal, static_cast<unsigned long long>(s->mask),
                    static_cast<unsigned long long>(n), (s->blocked[0] + s->blocked[1] + s->blocked[2]) * us_per_tick / 1000.0,
                    static_cast<unsigned long long>(s->waits[0]), s->blocked[0] * us_per_tick / 1000.0, static_cast<unsigned long long>(s->waits[1]),
                    s->blocked[1] * us_per_tick / 1000.0, static_cast<unsigned long long>(s->waits[2]), s->blocked[2] * us_per_tick / 1000.0,
                    static_cast<unsigned long long>(s->spun), static_cast<unsigned long long>(s->woken),
                    s->woken ? s->lat_sum * us_per_tick / static_cast<double>(s->woken) : 0.0, s->lat_max * us_per_tick, s->woken ? hist : "-");
        }
        // Waiters woken by event and session signals over the same window (the kernel.sync_wakes gauge, as a difference here)
        static uint64_t prev_w = 0;
        const uint64_t w = g_sync_wakes.load(std::memory_order_relaxed);
        NXLOG_I("kernel", "wakes in %llds: event and session signals woke %llu waiters", static_cast<long long>(seconds),
                static_cast<unsigned long long>(w - prev_w));
        prev_w = w;
    }
}

void lock_report_loop(int64_t seconds) {
    const double ms_per_tick = 1e3 / static_cast<double>(wait_tuning().hz);
    for (;;) {
        os::sleep_for_ms(static_cast<uint32_t>(seconds * 1000));
        std::unordered_map<uint64_t, LockStat> snap;
        {
            std::lock_guard<os::Mutex> lk(g_k);
            snap.swap(*g_lock_stats.load(std::memory_order_acquire));
            g_handed.clear();
        }
        std::vector<std::pair<uint64_t, const LockStat*>> rows;
        LockStat all;
        for (auto& kv : snap) {
            rows.emplace_back(kv.first, &kv.second);
            const LockStat& l = kv.second;
            all.calls += l.calls, all.free_at_entry += l.free_at_entry, all.blocked += l.blocked, all.blocked_ticks += l.blocked_ticks;
            all.main_blocked += l.main_blocked, all.main_ticks += l.main_ticks, all.handovers += l.handovers, all.convoys += l.convoys;
            all.spins += l.spins, all.spin_free += l.spin_free, all.spin_ticks += l.spin_ticks;
            all.main_spin_ticks += l.main_spin_ticks;
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {   // blocked plus polled: a lock main only polls for still ranks
            return a.second->blocked_ticks + a.second->spin_ticks > b.second->blocked_ticks + b.second->spin_ticks;
        });
        auto line = [&](const char* what, const LockStat& l) {
            NXLOG_I("kernel", "locks in %llds: %s: ArbitrateLock %llu (found free %llu), blocked %llu for %.2f ms (main %llu for %.2f ms), "
                    "handed to a sleeper %llu, convoys %llu; lock_spin_us polls %llu (owner released %llu) %.2f ms (main %.2f ms)",
                    static_cast<long long>(seconds), what,
                    static_cast<unsigned long long>(l.calls), static_cast<unsigned long long>(l.free_at_entry),
                    static_cast<unsigned long long>(l.blocked), l.blocked_ticks * ms_per_tick, static_cast<unsigned long long>(l.main_blocked),
                    l.main_ticks * ms_per_tick, static_cast<unsigned long long>(l.handovers), static_cast<unsigned long long>(l.convoys),
                    static_cast<unsigned long long>(l.spins), static_cast<unsigned long long>(l.spin_free),
                    l.spin_ticks * ms_per_tick, l.main_spin_ticks * ms_per_tick);
        };
        line("all mutexes", all);
        NXLOG_I("kernel", "locks in %llds: lock_spin_us polls %llu (the owner released during it %llu) for %.2f ms (main %.2f ms)",
                static_cast<long long>(seconds), static_cast<unsigned long long>(all.spins), static_cast<unsigned long long>(all.spin_free),
                all.spin_ticks * ms_per_tick, all.main_spin_ticks * ms_per_tick);
        for (size_t i = 0; i < rows.size() && i < 10; i++) {
            const LockStat& l = *rows[i].second;
            line(module_describe(rows[i].first).c_str(), l);
            for (const LockChain& c : l.chains)
                if (c.n)
                    NXLOG_I("kernel", "locks in %llds:   %llu calls from %s <- %s <- %s", static_cast<long long>(seconds), static_cast<unsigned long long>(c.n),
                            module_describe(c.ra[0]).c_str(), c.ra[1] ? module_describe(c.ra[1]).c_str() : "-", c.ra[2] ? module_describe(c.ra[2]).c_str() : "-");
            if (l.other_chains)
                NXLOG_I("kernel", "locks in %llds:   %llu calls from other chains", static_cast<long long>(seconds), static_cast<unsigned long long>(l.other_chains));
        }
    }
}

}  // namespace

#ifndef _WIN32
os::Cond* thread_cv(KThread& t) {
    std::atomic_ref<void*> slot(t.cv_storage[0]);
    void* cur = slot.load(std::memory_order_acquire);
    if (!cur) {   // made by whichever of the sleeper and its waker comes first
        auto* fresh = new os::Cond;
        if (slot.compare_exchange_strong(cur, fresh, std::memory_order_acq_rel)) return fresh;
        delete fresh;
    }
    return static_cast<os::Cond*>(cur);
}
#endif

// One sleep on t's condition variable (g_k held, released while sleeping). On the thread set_blocked_hook names it sleeps 10 ms at most, and
// when the hook last ran 10 ms or more ago it calls the hook, with g_k released, instead of sleeping. Calling it only when 10 ms ran out was
// not enough: notify_waitable_changed wakes every WaitSynchronization waiter, and other threads' events (the audio renderer signals one every
// 5 ms) can keep a sleep from ever lasting that long, so the keyboard applet's question would never be shown and the game would stand still.
// Found and fixed by Kefu Chai in EmblemWeave b37b5024 (GPL-3.0-or-later), which calls the hook after every wake-up; calling it before the
// sleep and spacing it are ours, so a wait that was just satisfied returns without running it. Every caller loops and re-checks its condition
// and deadline after this returns, so a wake that comes while the hook runs is not lost.
void sleep_locked(KThread& t, uint32_t ms) {
    void (*fn)() = g_blocked_fn.load(std::memory_order_acquire);
    if (fn && self_tid() == g_blocked_tid.load(std::memory_order_relaxed)) {
        static const int64_t slice = static_cast<int64_t>(os::time_frequency() / 100);
        static thread_local int64_t next_hook = 0;
        if (static_cast<int64_t>(os::time_ticks()) < next_hook) {
            if (!thread_cv(t)->wait_ms(g_k, std::min<uint32_t>(ms, 10))) next_hook = 0;   // may end a little early: due now
            return;
        }
        g_k.unlock();
        fn();
        next_hook = static_cast<int64_t>(os::time_ticks()) + slice;
        g_k.lock();
        return;
    }
    thread_cv(t)->wait_ms(g_k, ms);
}

// Waits (g_k held, released while sleeping) until t.wake or the timeout; false on timeout.
bool block_on_wake(KThread& t, int64_t timeout_ns, int kind) {
    const int64_t until = timeout_ns < 0 ? 0 : now_ns() + timeout_ns;
    if (t.wake) return true;
    const WaitTuning& wt = wait_tuning();
    auto* stats = g_stats.load(std::memory_order_relaxed);
    const bool spin_me = wt.spin && (wt.spin_names.empty() || t.spin_ok);
    const int64_t t0 = stats || spin_me ? qpc_now() : 0;
    bool spun = false, slept = false;
    if (g_occ_on) occ_block(t, kind);
    if (spin_me && timeout_ns != 0) {
        int64_t end = t0 + wt.spin;
        if (timeout_ns > 0 && timeout_ns < 1000000000) end = std::min(end, t0 + timeout_ns * wt.hz / 1000000000);
        g_k.unlock();
        while (!__atomic_load_n(&t.wake, __ATOMIC_ACQUIRE) && qpc_now() < end) os::cpu_relax();
        g_k.lock();
        spun = t.wake;
    }
    auto done = [&](bool ok) {
        if (g_occ_on) occ_unblock(t);
        if (stats) {
            const int64_t now = qpc_now();
            WaitStats& s = (*stats)[&t];
            if (s.name.empty() || (t.game_name[0] && s.name == t.name)) s.name = t.game_name[0] ? std::string(t.game_name) + " (" + t.name + ")" : t.name;
            s.prio = t.prio, s.ideal = t.ideal_core, s.mask = t.core_mask;
            s.waits[kind]++;
            s.blocked[kind] += static_cast<uint64_t>(now - t0);
            s.spun += spun;
            auto w = g_woken_at.find(&t);
            if (ok && slept && w != g_woken_at.end()) {
                const uint64_t lat = static_cast<uint64_t>(std::max<int64_t>(0, now - w->second));
                const double us = static_cast<double>(lat) * 1e6 / static_cast<double>(wt.hz);
                int b = 0;
                while (b < 7 && us >= static_cast<double>(kLatBoundsUs[b])) b++;
                s.woken++, s.lat_sum += lat, s.lat_max = std::max(s.lat_max, lat), s.hist[b]++;
            }
            if (w != g_woken_at.end()) g_woken_at.erase(w);
        }
        return ok;
    };
    while (!t.wake) {
        uint32_t ms = kInfiniteMs;
        if (timeout_ns >= 0) {
            int64_t rem = until - now_ns();
            if (rem <= 0) return done(false);
            int64_t m = (rem + 999999) / 1000000;
            ms = static_cast<uint32_t>(m > 0x7FFFFFFE ? 0x7FFFFFFE : m);
        }
        sleep_locked(t, ms);
        slept = true;
    }
    return done(true);
}

// Wakes t's condition variable. g_k held. (Deferring the wake until g_k is released, [kernel] wake_after_unlock, measured within 1% on a
// 13700K, 2026-11-20, and was removed.)
void wake_cv(KThread& t) { thread_cv(t)->notify_one(); }

void wake_thread(KThread& t, uint32_t result) {
    t.wait_result = result;                                // before the flag: a spinner reads the result once it sees the flag
    __atomic_store_n(&t.wake, true, __ATOMIC_RELEASE);     // read without g_k by a thread spinning in block_on_wake
    if (g_stats.load(std::memory_order_relaxed)) g_woken_at[&t] = qpc_now();
    if (g_occ_on && t.occ_group == 1) occ_main_woken();
    wake_cv(t);
}

void thread_mark_exited(KThread& t) {
    Guard g;
    t.exited = true;
    for (KThread* w : g_sync_waiters) wake_cv(*w);
}

void sync_reset() {
    Guard g;
    g_sync_waiters.clear();
    g_mutex_waiters.clear();
    g_cv_waiters.clear();
    g_addr_waiters.clear();
    g_handed.clear();
}

}  // namespace detail

using namespace detail;

std::string sync_wait_report() {
    // Called from the watchdog thread while the process may be frozen: never block on the kernel lock.
    std::unique_lock<os::Mutex> lk(g_k, std::try_to_lock);
    if (!lk.owns_lock()) return "kernel sync report: the kernel lock is held (a thread is inside a sync call)\n";
    std::string out = "kernel sync waiters:\n";
    char b[256];
    auto list = [&](const char* kind, const std::vector<KThread*>& v, uint64_t KThread::*field) {
        for (KThread* t : v) {
            const uint64_t a = t->*field;
            std::snprintf(b, sizeof b, "  %-18s %s (guest %llu) address 0x%llx value 0x%08x tag 0x%x wake %d\n", kind, t->name.c_str(),
                          static_cast<unsigned long long>(t->id), static_cast<unsigned long long>(a), a ? load32(a) : 0u, t->wait_tag, t->wake ? 1 : 0);
            out += b;
        }
    };
    list("WaitForAddress", g_addr_waiters, &KThread::wait_addr);
    list("process-wide key", g_cv_waiters, &KThread::wait_key);
    list("mutex hand-over", g_mutex_waiters, &KThread::wait_mutex);
    std::snprintf(b, sizeof b, "  WaitSynchronization waiters: %zu\n", g_sync_waiters.size());
    out += b;
    return out;
}

uint32_t arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    if (addr & 3) return kInvalidAddress;
    const WaitTuning& wt = wait_tuning();
    int64_t spin_t0 = 0, spin_t1 = 0;
    bool spun_free = false;
    if (wt.lock_spin && (wt.lock_names.empty() || self().lock_spin_ok)) {
        const int64_t start = qpc_now(), end = start + wt.lock_spin;
        for (uint32_t i = 0; load32(addr) == (owner | kHandleWaitMask); i++) {
            if ((i & 15) == 15 && qpc_now() >= end) break;
            os::cpu_relax();
        }
        if (g_lock_stats.load(std::memory_order_relaxed)) {        // [kernel] lock_stats: the poll's time, added under g_k below
            spin_t0 = start, spin_t1 = qpc_now();
            spun_free = load32(addr) != (owner | kHandleWaitMask);
        }
    }
    const LockChain chain = g_lock_stats.load(std::memory_order_relaxed) ? guest_chain() : LockChain{};
    Guard g;
    KThread& me = self();
    auto* ls = g_lock_stats.load(std::memory_order_relaxed);
    if (ls) {
        LockStat& l = (*ls)[addr];
        l.calls++;
        note_chain(l, chain);
        if (spin_t0) {
            l.spins++, l.spin_free += spun_free, l.spin_ticks += static_cast<uint64_t>(spin_t1 - spin_t0);
            if (is_main(me)) l.main_spin_ticks += static_cast<uint64_t>(spin_t1 - spin_t0);
        }
    }
    if (load32(addr) != (owner | kHandleWaitMask)) {                // the owner already released it: the caller retries in guest code
        if (ls) (*ls)[addr].free_at_entry++;
        return kOk;
    }
    if (ls) {
        auto h = g_handed.find(addr);
        if (h != g_handed.end() && h->second != &me) (*ls)[addr].convoys++;   // its owner was handed it and has not run yet
    }
    me.wake = false;
    me.wait_mutex = addr;
    me.wait_tag = tag;
    g_mutex_waiters.push_back(&me);
    const int64_t t0 = ls ? qpc_now() : 0;
    block_on_wake(me, -1, 1);
    if (auto* ls2 = g_lock_stats.load(std::memory_order_relaxed)) {   // g_k was released while asleep: the report may have swapped the map
        const uint64_t dt = t0 ? static_cast<uint64_t>(std::max<int64_t>(0, qpc_now() - t0)) : 0;
        LockStat& l = (*ls2)[addr];
        l.blocked++, l.blocked_ticks += dt;
        if (is_main(me)) l.main_blocked++, l.main_ticks += dt;
        auto h = g_handed.find(addr);
        if (h != g_handed.end() && h->second == &me) g_handed.erase(h);
    }
    return me.wait_result;
}

uint32_t arbitrate_unlock(uint64_t addr) {
    if (addr & 3) return kInvalidAddress;
    wait_tuning();          // reads the config (and logs) before g_k is taken
    Guard g;
    unlock_mutex(addr);
    return kOk;
}


uint32_t wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout_ns) {
    if (mutex & 3 || key & 3) return kInvalidAddress;
    wait_tuning();
    Guard g;
    KThread& me = self();
    // Like Horizon: the condition variable's "has waiters" word is written BEFORE the mutex is released. The SDK's Signal/Broadcast
    // read that word in guest code and skip the SVC when it is 0; the other order lost wake-ups (Wonder: a thread took the freed mutex,
    // posted, saw 0, and the waiter then slept forever).
    me.wake = false;
    me.wait_mutex = mutex;
    me.wait_key = key;
    me.wait_tag = tag;
    me.wait_result = 0;
    g_cv_waiters.push_back(&me);
    store32(key, 1);
    unlock_mutex(mutex);
    const bool woken = timeout_ns != 0 && block_on_wake(me, timeout_ns, 2);
    if (g_lock_stats.load(std::memory_order_relaxed)) {
        auto h = g_handed.find(mutex);
        if (h != g_handed.end() && h->second == &me) g_handed.erase(h);
    }
    if (!woken) {
        // Timed out (not handed the mutex): leave the condition variable or the mutex queue a signal moved us to, return without
        // the mutex (the SDK re-locks it itself: TimedWait -> InternalCriticalSection::Enter).
        remove_from(g_cv_waiters, &me);
        remove_from(g_mutex_waiters, &me);
        bool others = std::any_of(g_cv_waiters.begin(), g_cv_waiters.end(), [&](KThread* t) { return t->wait_key == key; });
        if (!others) store32(key, 0);
        return kTimedOut;
    }
    return me.wait_result;
}

uint32_t signal_process_wide_key(uint64_t key, int32_t count) {
    if (key & 3) return kInvalidAddress;
    Guard g;
    int n = 0;
    while (count <= 0 || n < count) {
        KThread* t = pick_best(g_cv_waiters, &KThread::wait_key, key);
        if (!t) break;
        remove_from(g_cv_waiters, t);
        n++;
        // Try to give it the mutex right away.
        for (;;) {
            uint32_t v = load32(t->wait_mutex);
            if (v == 0) {
                if (!cas32(t->wait_mutex, 0, t->wait_tag)) continue;
                wake_thread(*t);
                break;
            }
            if (!(v & kHandleWaitMask) && !cas32(t->wait_mutex, v, v | kHandleWaitMask)) continue;
            g_mutex_waiters.push_back(t);
            break;
        }
    }
    bool others = std::any_of(g_cv_waiters.begin(), g_cv_waiters.end(), [&](KThread* t) { return t->wait_key == key; });
    if (!others) store32(key, 0);
    return kOk;
}

uint32_t wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout_ns) {
    if (addr & 3) return kInvalidAddress;
    if (type > 2) return kInvalidEnum;
    wait_tuning();
    Guard g;
    KThread& me = self();
    int32_t cur = static_cast<int32_t>(load32(addr));
    switch (type) {
        case 0:  // WaitIfLessThan
            if (!(cur < value)) return kInvalidState;
            break;
        case 1:  // DecrementAndWaitIfLessThan: one atomic step, as the kernel's exclusive load/store loop (guest threads change the word
                 // with their own atomics without the kernel lock; a plain load and store lost their updates)
            for (;;) {
                if (!(cur < value)) return kInvalidState;
                if (cas32(addr, static_cast<uint32_t>(cur), static_cast<uint32_t>(cur) - 1u)) break;
                cur = static_cast<int32_t>(load32(addr));
            }
            break;
        case 2:  // WaitIfEqual
            if (cur != value) return kInvalidState;
            break;
    }
    if (timeout_ns == 0) return kTimedOut;
    me.wake = false;
    me.wait_addr = addr;
    me.wait_result = 0;
    g_addr_waiters.push_back(&me);
    if (!block_on_wake(me, timeout_ns)) {
        remove_from(g_addr_waiters, &me);
        return kTimedOut;
    }
    return me.wait_result;
}

uint32_t signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    if (addr & 3) return kInvalidAddress;
    if (type > 2) return kInvalidEnum;
    Guard g;
    int waiters = static_cast<int>(std::count_if(g_addr_waiters.begin(), g_addr_waiters.end(), [&](KThread* t) { return t->wait_addr == addr; }));
    switch (type) {
        case 0:  // Signal
            break;
        case 1:  // SignalAndIncrementIfEqual
            if (!cas32(addr, static_cast<uint32_t>(value), static_cast<uint32_t>(value + 1))) return kInvalidState;
            break;
        case 2: {  // SignalAndModifyByWaitingCountIfEqual
            int32_t updated;
            if (count <= 0)
                updated = waiters ? value - 2 : value + 1;
            else if (waiters)
                updated = waiters <= count ? value - 1 : value;
            else
                updated = value + 1;
            if (!cas32(addr, static_cast<uint32_t>(value), static_cast<uint32_t>(updated))) return kInvalidState;
            break;
        }
    }
    int n = 0;
    while (count <= 0 || n < count) {
        KThread* t = pick_best(g_addr_waiters, &KThread::wait_addr, addr);
        if (!t) break;
        remove_from(g_addr_waiters, t);
        wake_thread(*t);
        n++;
    }
    return kOk;
}

uint32_t wait_synchronization(const uint32_t* handles, int32_t count, int64_t timeout_ns, int32_t* index_out) {
    if (count < 0 || count > 0x40) return kOutOfRange;
    std::vector<std::shared_ptr<KObject>> objs;
    for (int i = 0; i < count; i++) {
        auto o = handle_get(handles[i]);
        if (!o) {
            if (index_out) *index_out = -1;
            return kInvalidHandle;
        }
        objs.push_back(std::move(o));
    }
    auto ready = [&]() -> int {
        for (int i = 0; i < count; i++)
            if (objs[i]->signaled()) return i;
        return -1;
    };
    const int64_t until = timeout_ns <= 0 ? 0 : now_ns() + timeout_ns;
    Guard g;
    KThread& me = self();
    g_sync_waiters.push_back(&me);
    struct Leave {
        KThread* t;
        ~Leave() { remove_from(g_sync_waiters, t); }
    } leave{&me};
    for (;;) {
        if (me.cancel_sync) {
            me.cancel_sync = false;
            return kCancelled;
        }
        int i = ready();
        if (i >= 0) {
            if (index_out) *index_out = i;
            objs[i]->consume();
            return kOk;
        }
        if (timeout_ns == 0) return kTimedOut;
        uint32_t ms = kInfiniteMs;
        if (timeout_ns > 0) {
            int64_t rem = until - now_ns();
            if (rem <= 0) return kTimedOut;
            int64_t m = (rem + 999999) / 1000000;
            ms = static_cast<uint32_t>(m > 0x7FFFFFFE ? 0x7FFFFFFE : m);
        }
        sleep_locked(me, ms);
    }
}

namespace detail {
void (*blocked_hook_here())() {
    void (*fn)() = g_blocked_fn.load(std::memory_order_acquire);
    return fn && self_tid() == g_blocked_tid.load(std::memory_order_relaxed) ? fn : nullptr;
}
}  // namespace detail

void set_blocked_hook(uint32_t host_tid, void (*fn)()) {
    g_blocked_tid.store(host_tid, std::memory_order_relaxed);
    g_blocked_fn.store(fn, std::memory_order_release);
}

uint32_t cancel_synchronization(uint32_t thread_handle) {
    auto t = handle_as<KThread>(thread_handle);
    if (!t) return kInvalidHandle;
    Guard g;
    t->cancel_sync = true;
    if (std::find(g_sync_waiters.begin(), g_sync_waiters.end(), t.get()) != g_sync_waiters.end()) wake_cv(*t);
    return kOk;
}


void notify_waitable_changed() {
    Guard g;
    for (KThread* t : g_sync_waiters) {
        g_sync_wakes.fetch_add(1, std::memory_order_relaxed);
        wake_cv(*t);
    }
}

bool kernel_names_wanted() {
    const WaitTuning& wt = wait_tuning();
    return wt.stats_s > 0 || !wt.spin_names.empty() || !wt.lock_names.empty();
}

void kernel_thread_named(KThread& t, const char* game_name) {
    if (!game_name) return;
    const WaitTuning& wt = wait_tuning();
    Guard g;
    std::snprintf(t.game_name, sizeof t.game_name, "%s", game_name);
    t.spin_ok = wt.spin && name_listed(wt.spin_names, game_name);
    t.lock_spin_ok = wt.lock_spin && name_listed(wt.lock_names, game_name);
}

// ---- gauges (include/nxrt/gauge.h): wait-queue lengths ----
namespace {
// Removes its gauge when the file's statics are torn down (declared after the wait queues, so it goes first).
struct GaugeHook {
    const char* name;
    GaugeHook(const char* n, std::function<int64_t()> f) : name(n) { nxrt::gauge_register(n, std::move(f)); }
    ~GaugeHook() { nxrt::gauge_unregister(name); }
};

// Length of one wait queue under the kernel lock. The sampler never waits for the kernel lock: -1 while a thread holds it.
int64_t queue_len(const std::vector<KThread*>& v) {
    std::unique_lock<os::Mutex> lk(g_k, std::try_to_lock);
    if (!lk.owns_lock()) return -1;
    return static_cast<int64_t>(v.size());
}

GaugeHook gauge_wait_sync("kernel.waiters_sync", [] { return queue_len(g_sync_waiters); });
GaugeHook gauge_wait_mutex("kernel.waiters_mutex", [] { return queue_len(g_mutex_waiters); });
GaugeHook gauge_wait_cv("kernel.waiters_cv", [] { return queue_len(g_cv_waiters); });
GaugeHook gauge_wait_addr("kernel.waiters_addr", [] { return queue_len(g_addr_waiters); });
GaugeHook gauge_sync_wakes("kernel.sync_wakes", [] { return static_cast<int64_t>(g_sync_wakes.load(std::memory_order_relaxed)); });
}  // namespace

}  // namespace nxrt::kernel
