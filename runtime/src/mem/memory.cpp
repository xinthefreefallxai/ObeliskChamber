// SPDX-License-Identifier: GPL-3.0-or-later
// Guest address space on the host (layout and contract: include/nxrt/memory.h).
//  - fixed reservations at exact addresses (images, stacks, the kernel region), committed on demand;
//  - the heap: one pagefile-backed section (SEC_RESERVE) with a primary view at kHeapBase and alias views of the same
//    section pages, so one physical page can be seen at two guest addresses;
//  - a Horizon-style vm map kept beside the real mappings for svcQueryMemory.
// Everything goes through nxrt::os (vm.h, fault.h). Linux differences:
//  - [memory] heap_section = auto means private memory on Linux (as under Wine): Linux GPU drivers import only anonymous memory for
//    VK_EXT_external_memory_host. heap_section = 1 gives a memfd section: the primary view is PROT_NONE until committed (mprotect), alias
//    and private views are MAP_SHARED views of the same memfd pages. Section pages cost nothing until touched, so the lazy first-use
//    commit ([memory] heap_lazy_commit) is a Windows feature only: here a commit is one mprotect over the range.
//  - the fault handlers (lazy commit, write tracker, unmapped zero-fill) are nxrt::os fault handlers (SIGSEGV / SIGBUS on Linux). The
//    heap's own handler keeps the Windows order: it runs after the write tracker's (priority 10 against the tracker's 20).
//  - a fixed range the guest made inaccessible reads back as "not committed" from the host's mapping table (POSIX has no such state), so
//    protect() accepts any reserved range on Linux instead of requiring committed pages; the guest's own memory map (vm_set) is what keeps
//    svcSetMemoryPermission from touching pages nobody mapped.
#include "nxrt/game.h"
#include "nxrt/memory.h"

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/os/os.h"
#include "nxrt/write_watch.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <functional>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace nxrt::mem {
namespace {

constexpr const char* kTag = "mem";
constexpr uint64_t kAddrLimit = 0x800000000000ull;  // user-mode address limit of x64 Windows (47 bits)
constexpr uint64_t kVmEnd = 0x8000000000ull;         // end of the address space reported by vm_query
constexpr int kAliasTries = 16;

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// Whole pages covering [addr, addr+size). False when the range leaves the user address space.
bool page_span(uint64_t addr, uint64_t size, uint64_t* start, uint64_t* end) {
    if (size > kAddrLimit || addr > kAddrLimit - size) return false;
    *start = addr & ~(kPage - 1);
    *end = align_up(addr + size, kPage);
    return true;
}

os::Prot os_prot(Prot p) {
    switch (p) {
        case Prot::R: return os::Prot::R;
        case Prot::RW: return os::Prot::RW;
        case Prot::RX: return os::Prot::RX;
        case Prot::RWX: return os::Prot::RWX;
        case Prot::None: break;
    }
    return os::Prot::None;
}

// ---- fixed reservations (guarded by g_fixed_mu) ----
struct Fixed {
    uint64_t size;
    std::string tag;
};
std::mutex g_fixed_mu;
std::map<uint64_t, Fixed> g_fixed;

// ---- module state ----
std::mutex g_state_mu;                    // init / shutdown
std::atomic<bool> g_inited{false};
std::atomic<uint64_t> g_default_heap{0};  // bytes, from Config or [memory] heap_gb

std::mutex g_kernel_mu;
uint64_t g_kernel_next = kKernelBase;     // guarded by g_kernel_mu

std::mutex g_vm_mu;
std::map<uint64_t, VmInfo> g_vm;          // start -> block, guarded by g_vm_mu

// ---- heap (guarded by g_heap_mu) ----
std::mutex g_heap_mu;
os::Section* g_section = nullptr;
uint64_t g_heap_size = 0;                 // 0 = no heap; otherwise the section size = size of the primary view
std::vector<uint64_t> g_commit_bits;      // one bit per 4 KiB page of the section, set by heap_commit
uint64_t g_committed = 0;                 // bytes of pages whose bit is set
// Per 4 KiB page of the section, what the host reports for it: 0 never committed, 1 committed but no-access (a decommitted page or one
// the guest made inaccessible), 2 committed and accessible but not writable, 3 committed read-write. VirtualQuery over the section view
// walks every page table entry of the run of identical pages (about 75 ms for a 3 GiB committed heap), so is_mapped, protect and the
// write tracker's arm (heap_rw_pages) answer heap ranges from this table.
std::vector<uint8_t> g_heap_cls;
// [memory] heap_lazy_commit: 4 = reserved for the guest heap by SetHeapSize but not committed yet. It answers as read-write (3) everywhere
// in this file; the pages are committed when first touched (lazy_fault, a vectored handler) or before anything that needs them committed
// (protect, heap_rw_pages, alias and private views, heap_touch), in runs inside their 2 MiB granule. On the console the game's heap gets
// pages as its allocator uses them; here SetHeapSize used to commit the whole 9 GiB at boot.
constexpr uint8_t kLazy = 4;
bool g_lazy = false;                      // set by heap_create
std::atomic<uint64_t> g_lazy_faults{0}, g_lazy_bytes{0};
std::atomic<uint64_t> g_lazy_raced{0};   // lazy faults whose page another thread committed first (retried)
std::atomic<uint64_t> g_heap_epoch{0};    // bumped by every change of the table, inside the change's OsWriteScope
struct Alias {
    uint64_t size;
    uint64_t offset;                      // section offset of the first byte of the view
};
std::map<uint64_t, Alias> g_aliases;      // view address -> record
// Alias region in use: start -> size for every live view and for every candidate address the kernel refused.
std::map<uint64_t, uint64_t> g_alias_used;
std::map<void*, uint64_t> g_private_views;   // heap_private_view: view -> size (the unmap needs it)

// ---- gauges (include/nxrt/gauge.h); each callback takes the lock of the state it reads ----
// Removes its gauge when this file's statics are torn down (declared after them, so it goes first).
struct GaugeHook {
    const char* name;
    GaugeHook(const char* n, std::function<int64_t()> f) : name(n) { nxrt::gauge_register(n, std::move(f)); }
    ~GaugeHook() { nxrt::gauge_unregister(name); }
};
GaugeHook gauge_heap_reserved("mem.heap_reserved", [] { return static_cast<int64_t>(heap_reserved()); });   // section size
GaugeHook gauge_heap_committed("mem.heap_committed", [] { return static_cast<int64_t>(heap_committed()); });   // committed through heap_commit
GaugeHook gauge_aliases("mem.aliases", [] {   // heap alias views live (g_heap_mu)
    std::lock_guard<std::mutex> lk(g_heap_mu);
    return static_cast<int64_t>(g_aliases.size());
});
GaugeHook gauge_alias_used("mem.alias_used", [] {   // alias-region ranges in use, plus addresses the kernel refused (never freed: only grows)
    std::lock_guard<std::mutex> lk(g_heap_mu);
    return static_cast<int64_t>(g_alias_used.size());
});
GaugeHook gauge_fixed("mem.fixed_regions", [] {   // fixed reservations of this module (images, stacks, kernel region)
    std::lock_guard<std::mutex> lk(g_fixed_mu);
    return static_cast<int64_t>(g_fixed.size());
});
GaugeHook gauge_fixed_bytes("mem.fixed_bytes", [] {
    std::lock_guard<std::mutex> lk(g_fixed_mu);
    uint64_t n = 0;
    for (const auto& kv : g_fixed) n += kv.second.size;
    return static_cast<int64_t>(n);
});
GaugeHook gauge_vm_blocks("mem.vm_blocks", [] {   // blocks of the Horizon-style vm map kept for QueryMemory
    std::lock_guard<std::mutex> lk(g_vm_mu);
    return static_cast<int64_t>(g_vm.size());
});

// [memory] fast_query = false: ask the host (VirtualQuery) instead of the page table above; for before/after measurements.
bool fast_query() {
    static const bool v = config_get_bool("memory", "fast_query", true);
    return v;
}

// True when [start, end) lies inside the heap primary view (g_heap_mu held).
bool in_heap_view(uint64_t start, uint64_t end) {
    return fast_query() && g_heap_size && !g_heap_cls.empty() && start >= kHeapBase && end <= kHeapBase + g_heap_size && start < end;
}

bool bit_test(uint64_t page) { return (g_commit_bits[page / 64] >> (page % 64)) & 1; }
void bit_set(uint64_t page) { g_commit_bits[page / 64] |= uint64_t{1} << (page % 64); }
void bit_clear(uint64_t page) { g_commit_bits[page / 64] &= ~(uint64_t{1} << (page % 64)); }

// Out of memory (after fefw-recomp #219): when Windows cannot commit the game's heap, the game answers with nn::os OutOfMemory and svcBreak,
// or the access that needed the page faults, and neither says why. The crash report then starts with this cause. g_heap_mu held for both.
constexpr const char* kOutOfMemoryHint =
    "Windows ran out of memory for the game (it could not commit the game's heap). Close other programs and try again; keep the page file "
    "on (system managed).";
constexpr const char* kOutOfMemoryHintLinux =
    "The system ran out of memory for the game (it could not commit the game's heap). Close other programs and try again; check swap and "
    "the vm.overcommit_memory setting.";
bool g_oom_hinted = false;          // the hint is ours to clear
void oom_failed_locked(uint32_t e) {
    if (!os::vm_error_is_out_of_memory(e)) return;
    crash_set_memory_hint(os::host_kind() == os::Host::Linux ? kOutOfMemoryHintLinux : kOutOfMemoryHint);
    g_oom_hinted = true;
}
void oom_ok_locked() {               // a later commit worked: whatever ends the run now has another cause
    if (!g_oom_hinted) return;
    crash_set_memory_hint("");
    g_oom_hinted = false;
}

// Commits the kLazy pages in [p0, p1) (page numbers of the section; g_heap_mu held). False if one could not be committed.
bool lazy_commit_locked(uint64_t p0, uint64_t p1) {
    if (!g_lazy) return true;
    p1 = std::min<uint64_t>(p1, g_heap_cls.size());
    for (uint64_t p = p0; p < p1;) {
        if (g_heap_cls[p] != kLazy) { ++p; continue; }
        uint64_t q = p;
        while (q < p1 && g_heap_cls[q] == kLazy) ++q;
        if (!os::vm_commit(reinterpret_cast<void*>(kHeapBase + p * kPage), static_cast<size_t>((q - p) * kPage), os::Prot::RW)) {
            const uint32_t e = os::vm_last_error();
            NXLOG_E(kTag, "lazy commit [%llx, +%llx): commit failed, error %lu", static_cast<unsigned long long>(p * kPage),
                    static_cast<unsigned long long>((q - p) * kPage), static_cast<unsigned long>(e));
            oom_failed_locked(e);
            return false;
        }
        oom_ok_locked();
        for (uint64_t r = p; r < q; ++r) {
            g_heap_cls[r] = 3;            // the same answer as kLazy: no epoch change
            if (!bit_test(r)) { bit_set(r); g_committed += kPage; }
        }
        g_lazy_bytes.fetch_add((q - p) * kPage, std::memory_order_relaxed);
        p = q;
    }
    return true;
}
// The whole 2 MiB granules around [p0, p1).
bool lazy_commit_granules_locked(uint64_t p0, uint64_t p1) {
    constexpr uint64_t kGranPages = (2ull << 20) / kPage;
    return lazy_commit_locked(p0 & ~(kGranPages - 1), (p1 + kGranPages - 1) & ~(kGranPages - 1));
}

// First touch of a kLazy page from any thread: commit its granule and run the access again. Nothing in this file touches guest memory
// while holding g_heap_mu, so taking it here cannot deadlock on this thread.
bool lazy_try(uint64_t a) {
    if (!g_lazy || a < kHeapBase || a - kHeapBase >= kHeapMax) return false;
    {   // the write tracker's faults come here first: a quick look without the lock (the table is sized once, at heap_create)
        const uint64_t p = (a - kHeapBase) / kPage;
        if (p >= g_heap_cls.size() || reinterpret_cast<const volatile uint8_t*>(g_heap_cls.data())[p] != kLazy) return false;
    }
    std::lock_guard lk(g_heap_mu);
    if (a - kHeapBase >= g_heap_size) return false;
    const uint64_t p = (a - kHeapBase) / kPage;
    // Another thread's first touch of the same granule committed it while this one waited for the lock: the access can run again. (Once
    // only: the retried access finds the page committed, and a fault on it after that is not a lazy one.)
    if (g_heap_cls[p] == 3 && bit_test(p)) {
        g_lazy_raced.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (g_heap_cls[p] != kLazy) return false;   // a real fault (or the write tracker's): not ours
    if (!lazy_commit_granules_locked(p, p + 1)) return false;
    g_lazy_faults.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// The vectored handler. Until the write tracker installs its own handler (the first pool copy or the texture heap's region; that one
// asks lazy_try first and then handles a page that became read-write meanwhile itself), this is the only one: a thread that faulted on a
// page another thread's first touch committed before this thread's quick look found the page no longer lazy, and the fault went on to the
// crash handler (seen once at boot on the laptop, 2026-11-23: a write by the game's allocator to a page that was read-write and committed
// in the crash report, no write-tracker owner). So a fault on a committed heap page whose protection now allows the access runs again.
os::FaultAction lazy_fault(const os::FaultInfo& fi, void*) {
    if (!g_lazy || nxrt::stack_walk_faulting()) return os::FaultAction::Continue;   // the guarded stack walk's own fault
    const uint64_t a = fi.address;
    if (lazy_try(a)) return os::FaultAction::Retry;
    // an instruction fetch is not a heap access: it goes on to the crash report (a plain read alone may retry on a read-only page)
    if (fi.is_exec || a < kHeapBase || a - kHeapBase >= kHeapMax) return os::FaultAction::Continue;
    {
        std::lock_guard lk(g_heap_mu);
        const uint64_t p = (a - kHeapBase) / kPage;
        if (a - kHeapBase >= g_heap_size || g_heap_cls[p] != 3 || !bit_test(p)) return os::FaultAction::Continue;
    }
    // Bounded per thread and page, as the write tracker's late-write retry: a fault that keeps coming back still reaches the crash handler.
    thread_local uint64_t t_page = 0;
    thread_local int t_count = 0;
    const uint64_t pg = a & ~(kPage - 1);
    if (pg != t_page) t_page = pg, t_count = 0;
    if (++t_count > 8) return os::FaultAction::Continue;
    os::Prot pr = os::Prot::None;
    if (!os::vm_prot_at(reinterpret_cast<void*>(a), &pr)) return os::FaultAction::Continue;
    const bool ok = pr == os::Prot::RW || pr == os::Prot::RWX || (!fi.is_write && (pr == os::Prot::R || pr == os::Prot::RX));
    if (ok) g_lazy_raced.fetch_add(1, std::memory_order_relaxed);
    return ok ? os::FaultAction::Retry : os::FaultAction::Continue;
}

// First address >= from at which `size` bytes are free in the alias region; 0 when there is none.
uint64_t find_free_alias(uint64_t from, uint64_t size) {
    const uint64_t limit = kAliasBase + kAliasSize;
    uint64_t cand = std::max(from, kAliasBase);
    for (;;) {
        if (cand >= limit || size > limit - cand) return 0;
        bool moved = false;
        auto it = g_alias_used.upper_bound(cand);
        if (it != g_alias_used.begin()) {
            auto p = std::prev(it);
            if (p->first + p->second > cand) {
                cand = align_up(p->first + p->second, kAllocGranularity);
                moved = true;
            }
        }
        if (!moved && it != g_alias_used.end() && it->first < cand + size) {
            cand = align_up(it->first + it->second, kAllocGranularity);
            moved = true;
        }
        if (!moved) return cand;
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// init / shutdown

bool init(const Config& cfg) {
    std::lock_guard lk(g_state_mu);
    if (g_inited.load()) return true;

    uint64_t heap = cfg.heap_reserve;
    if (heap == 0) {
        int64_t gb = nxrt::config_get_int("memory", "heap_gb", nxrt::game::info().platform == nxrt::game::Platform::Switch2 ? 12 : 6);
        if (gb < 1 || gb > 1024) {
            NXLOG_W(kTag, "[memory] heap_gb=%lld is out of range: using 6", static_cast<long long>(gb));
            gb = 6;
        }
        heap = static_cast<uint64_t>(gb) << 30;
    }
    g_default_heap.store(align_up(heap, kAllocGranularity));

    if (cfg.reserve_regions) {
        if (!reserve_fixed(kStackBase, kStackSize, "stack")) {
            NXLOG_E(kTag, "init failed: the stack region could not be reserved");
            return false;
        }
        if (!reserve_fixed(kKernelBase, kKernelSize, "kernel")) {
            NXLOG_E(kTag, "init failed: the kernel region could not be reserved");
            release_fixed(kStackBase);
            return false;
        }
    }
    {
        std::lock_guard kl(g_kernel_mu);
        g_kernel_next = kKernelBase;
    }
    g_inited.store(true);
    NXLOG_I(kTag, "init: stack %llx (+%llx), kernel %llx (+%llx), default heap %llu MiB, regions %s",
            static_cast<unsigned long long>(kStackBase), static_cast<unsigned long long>(kStackSize),
            static_cast<unsigned long long>(kKernelBase), static_cast<unsigned long long>(kKernelSize),
            static_cast<unsigned long long>(g_default_heap.load() >> 20), cfg.reserve_regions ? "reserved" : "skipped");
    return true;
}

void kernel_unpin_all();   // below, with the table

void shutdown() {
    std::lock_guard lk(g_state_mu);
    kernel_unpin_all();       // the kernel region is released below
    {
        std::lock_guard hl(g_heap_mu);
        for (auto& [view, rec] : g_aliases) {
            if (!os::section_unmap(reinterpret_cast<void*>(view), static_cast<size_t>(rec.size))) {
                const uint32_t e = os::vm_last_error();
                NXLOG_E(kTag, "shutdown: unmapping the alias view %llx failed, error %lu",
                        static_cast<unsigned long long>(view), static_cast<unsigned long>(e));
            }
        }
        g_aliases.clear();
        g_alias_used.clear();
        for (auto& [view, size] : g_private_views) os::section_unmap(view, static_cast<size_t>(size));
        g_private_views.clear();
        if (g_heap_size && !g_section) {
            os::vm_release(reinterpret_cast<void*>(kHeapBase), static_cast<size_t>(g_heap_size));   // the private heap (heap_create)
        } else if (g_heap_size) {
            if (!os::section_unmap(reinterpret_cast<void*>(kHeapBase), static_cast<size_t>(g_heap_size))) {
                const uint32_t e = os::vm_last_error();
                NXLOG_E(kTag, "shutdown: unmapping the heap view failed, error %lu", static_cast<unsigned long>(e));
            }
        }
        if (g_section) os::section_close(g_section);
        g_section = nullptr;
        g_heap_size = 0;
        g_commit_bits.clear();
        g_heap_cls.clear();
        g_committed = 0;
        g_lazy = false;
    }
    {
        std::lock_guard fl(g_fixed_mu);
        for (auto& [addr, f] : g_fixed) {
            if (!os::vm_release(reinterpret_cast<void*>(addr), static_cast<size_t>(f.size))) {
                const uint32_t e = os::vm_last_error();
                NXLOG_E(kTag, "shutdown: releasing %llx failed, error %lu", static_cast<unsigned long long>(addr),
                        static_cast<unsigned long>(e));
            }
        }
        g_fixed.clear();
    }
    {
        std::lock_guard vl(g_vm_mu);
        g_vm.clear();
    }
    {
        std::lock_guard kl(g_kernel_mu);
        g_kernel_next = kKernelBase;
    }
    g_default_heap.store(0);
    g_inited.store(false);
    NXLOG_I(kTag, "shutdown: all mappings of this module released");
}

bool initialised() { return g_inited.load(); }

// ---------------------------------------------------------------------------------------------------------------------
// fixed mappings

bool reserve_fixed(uint64_t addr, uint64_t size, const char* tag) {
    if (size == 0 || addr % kAllocGranularity != 0 || addr >= kAddrLimit || size > kAddrLimit - addr) {
        NXLOG_E(kTag, "reserve %llx (+%llx) %s: address must be 64 KiB aligned and inside the user address space",
                static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), tag ? tag : "");
        return false;
    }
    size = align_up(size, kPage);
    std::lock_guard lk(g_fixed_mu);
    unmapped_release(addr, size);   // zeroed granules mapped for unmapped guest accesses ([memory] unmapped_access)
    void* p = os::vm_reserve(static_cast<uintptr_t>(addr), static_cast<size_t>(size));
    if (!p) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "reserve %llx (+%llx) %s: the range could not be reserved, error %lu",
                static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), tag ? tag : "",
                static_cast<unsigned long>(e));
        return false;
    }
    if (reinterpret_cast<uint64_t>(p) != addr) {  // cannot happen with MEM_RESERVE at a fixed address; never accept it
        os::vm_release(p, static_cast<size_t>(size));
        NXLOG_E(kTag, "reserve %llx %s: got %p instead", static_cast<unsigned long long>(addr), tag ? tag : "", p);
        return false;
    }
    g_fixed[addr] = Fixed{size, tag ? tag : ""};
    NXLOG_D(kTag, "reserved %llx (+%llx) %s", static_cast<unsigned long long>(addr),
            static_cast<unsigned long long>(size), tag ? tag : "");
    return true;
}

namespace {
std::atomic<RestrictHook> g_restrict_hook{nullptr};
}
void set_restrict_hook(RestrictHook fn) { g_restrict_hook.store(fn, std::memory_order_release); }
bool prepare_host_restrict(uint64_t addr, uint64_t size) {
    const RestrictHook fn = g_restrict_hook.load(std::memory_order_acquire);
    return !fn || !size || fn(addr, size);
}

bool release_fixed(uint64_t addr) {
    std::lock_guard lk(g_fixed_mu);
    auto it = g_fixed.find(addr);
    if (it == g_fixed.end()) {
        NXLOG_W(kTag, "release %llx: no reservation of this module starts there", static_cast<unsigned long long>(addr));
        return false;
    }
    if (!os::vm_release(reinterpret_cast<void*>(addr), static_cast<size_t>(it->second.size))) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "release %llx: failed, error %lu", static_cast<unsigned long long>(addr),
                static_cast<unsigned long>(e));
        return false;
    }
    g_fixed.erase(it);
    return true;
}

bool commit(uint64_t addr, uint64_t size, Prot p) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);   // the write tracker keeps out of the range while it changes
    if (!os::vm_commit(reinterpret_cast<void*>(start), static_cast<size_t>(end - start), os_prot(p))) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "commit %llx (+%llx): failed, error %lu", static_cast<unsigned long long>(start),
                static_cast<unsigned long long>(end - start), static_cast<unsigned long>(e));
        return false;
    }
    return true;
}

bool decommit(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);
    if (!os::vm_decommit(reinterpret_cast<void*>(start), static_cast<size_t>(end - start))) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "decommit %llx (+%llx): failed, error %lu", static_cast<unsigned long long>(start),
                static_cast<unsigned long long>(end - start), static_cast<unsigned long>(e));
        return false;
    }
    return true;
}

bool protect(uint64_t addr, uint64_t size, Prot p) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const os::Prot np = os_prot(p);
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);   // pages the write tracker armed get this protection, not its own
    {   // heap: the page table says whether every page is committed, so one protect call does it (no query over the view)
        std::lock_guard hk(g_heap_mu);
        if (in_heap_view(start, end)) {
            const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
            bool all = true;
            for (uint64_t q = p0; q < p1 && all; ++q) all = g_heap_cls[q] != 0;
            if (!all && os::host_kind() == os::Host::Linux) {   // the mapping table cannot tell a committed page from a reserved one there
                NXLOG_E(kTag, "protect %llx: the range holds a page that is not committed", static_cast<unsigned long long>(start));
                return false;
            }
            if (all) all = lazy_commit_locked(p0, p1);   // an uncommitted page cannot be protected
            if (all && os::vm_protect(reinterpret_cast<void*>(start), static_cast<size_t>(end - start), np)) {
                std::fill(g_heap_cls.begin() + static_cast<std::ptrdiff_t>(p0), g_heap_cls.begin() + static_cast<std::ptrdiff_t>(p1),
                          np == os::Prot::None ? uint8_t{1} : np == os::Prot::RW ? uint8_t{3} : uint8_t{2});
                g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
                return true;
            }
        }
    }
    // Pass 1: every page must be committed (its commit state, not its protection: a no-access page is committed; Linux: reserved, see the
    // file comment), so a failure never leaves the range half changed.
    for (uint64_t cur = start; cur < end;) {
        os::VmInfo vi{};
        if (!os::vm_query(reinterpret_cast<void*>(cur), &vi) || vi.size == 0) {
            NXLOG_E(kTag, "protect %llx: query failed, error %lu", static_cast<unsigned long long>(cur),
                    static_cast<unsigned long>(os::vm_last_error()));
            return false;
        }
        if (!vi.state_committed) {
            NXLOG_E(kTag, "protect %llx: page is not committed", static_cast<unsigned long long>(cur));
            return false;
        }
        cur = std::min<uint64_t>(end, reinterpret_cast<uint64_t>(vi.base) + vi.size);
    }
    // Pass 2: region by region (a range can span several allocations, each has its own region).
    g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
    for (uint64_t cur = start; cur < end;) {
        os::VmInfo vi{};
        os::vm_query(reinterpret_cast<void*>(cur), &vi);
        const uint64_t chunk_end = std::min<uint64_t>(end, reinterpret_cast<uint64_t>(vi.base) + vi.size);
        if (!os::vm_protect(reinterpret_cast<void*>(cur), static_cast<size_t>(chunk_end - cur), np)) {
            NXLOG_E(kTag, "protect %llx (+%llx): failed, error %lu", static_cast<unsigned long long>(cur),
                    static_cast<unsigned long long>(chunk_end - cur), static_cast<unsigned long>(os::vm_last_error()));
            return false;
        }
        cur = chunk_end;
    }
    return true;
}

uint64_t alloc_kernel(uint64_t size, uint64_t align) {
    if (!initialised() && !init()) return 0;
    if (align == 0) align = kPage;
    if (align & (align - 1)) {
        NXLOG_E(kTag, "alloc_kernel: alignment %llx is not a power of two", static_cast<unsigned long long>(align));
        return 0;
    }
    align = std::max(align, kPage);
    if (size == 0) size = 1;
    if (size > kKernelSize) return 0;
    size = align_up(size, kPage);

    std::lock_guard lk(g_kernel_mu);
    const uint64_t a = align_up(g_kernel_next, align);
    if (a < g_kernel_next || a > kKernelBase + kKernelSize || size > kKernelBase + kKernelSize - a) {
        NXLOG_E(kTag, "alloc_kernel: kernel region exhausted (%llx used of %llx)",
                static_cast<unsigned long long>(g_kernel_next - kKernelBase),
                static_cast<unsigned long long>(kKernelSize));
        return 0;
    }
    if (!commit(a, size, Prot::RW)) return 0;
    g_kernel_next = a + size;
    return a;
}

// Kernel-region blocks that stay committed read-write for the life of the process (fefw_hle.cpp's small-allocation slots, through
// nx_small_chunk): is_mapped answers them from this table instead of VirtualQuery. A mod that checks pointers with is_mapped (Appearance
// Studio, through the mod API) made a syscall for every small allocation it looked at, and stalled the main thread 170-410 ms about once a
// second (desktop, Dec 3 2026). One bit per 64 KiB.
namespace {
constexpr uint64_t kPinnedGran = 64ull << 10;
std::atomic<uint64_t> g_kernel_pinned[kKernelSize / kPinnedGran / 64];

bool kernel_pinned(uint64_t start, uint64_t end) {
    if (start < kKernelBase || end > kKernelBase + kKernelSize || start >= end) return false;
    for (uint64_t g = (start - kKernelBase) / kPinnedGran, g1 = (end - 1 - kKernelBase) / kPinnedGran; g <= g1; ++g)
        if (!(g_kernel_pinned[g / 64].load(std::memory_order_acquire) >> (g % 64) & 1)) return false;
    return true;
}

}  // namespace

void kernel_mark_pinned(uint64_t addr, uint64_t size) {
    if (addr < kKernelBase || size == 0 || size > kKernelBase + kKernelSize - addr || (addr | size) % kPinnedGran) return;   // whole granules only
    for (uint64_t g = (addr - kKernelBase) / kPinnedGran, g1 = (addr + size - kKernelBase) / kPinnedGran; g < g1; ++g)
        g_kernel_pinned[g / 64].fetch_or(1ull << (g % 64), std::memory_order_release);
}

void kernel_unpin_all() {
    for (auto& w : g_kernel_pinned) w.store(0, std::memory_order_relaxed);
}

bool is_mapped(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (kernel_pinned(start, end)) return true;
    {
        std::lock_guard hk(g_heap_mu);
        if (in_heap_view(start, end)) {
            const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
            for (uint64_t q = p0; q < p1; ++q)
                if (g_heap_cls[q] < 2) return false;
            return true;
        }
    }
    for (uint64_t cur = start; cur < end;) {
        os::VmInfo vi{};
        if (!os::vm_query(reinterpret_cast<void*>(cur), &vi) || vi.size == 0) return false;
        if (!vi.committed) return false;   // committed and accessible
        cur = std::min<uint64_t>(end, reinterpret_cast<uint64_t>(vi.base) + vi.size);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// heap section

bool heap_create(uint64_t reserve_bytes) {
    if (!initialised() && !init()) return false;
    std::lock_guard lk(g_heap_mu);
    if (g_heap_size) return true;  // a heap already exists: nothing to do

    const uint64_t want = reserve_bytes ? reserve_bytes : g_default_heap.load();
    if (want == 0) {
        NXLOG_E(kTag, "heap_create: no size given and no configured default");
        return false;
    }
    const uint64_t size = align_up(want, kAllocGranularity);
    if (size > kHeapMax) {
        NXLOG_E(kTag, "heap_create: %llu bytes exceed the heap region limit of %llu bytes",
                static_cast<unsigned long long>(size), static_cast<unsigned long long>(kHeapMax));
        return false;
    }
    // [memory] heap_section: auto (default) = a section on Windows, private memory under Wine and on Linux (memory.h), 1 = always,
    // 0 = never. true / on / yes and false / off / no work too (#157: "false" was taken as auto, so the test kept the section)
    std::string mode = nxrt::config_get_str("memory", "heap_section", "auto");
    for (char& ch : mode) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (mode == "false" || mode == "off" || mode == "no") mode = "0";
    if (mode == "true" || mode == "on" || mode == "yes") mode = "1";
    if (mode != "0" && mode != "1" && mode != "auto" && !mode.empty())
        NXLOG_W(kTag, "[memory] heap_section = %s is not auto, 0 or 1: auto is used", mode.c_str());
    const os::Host host = os::host_kind();
    const bool wine = host == os::Host::Wine;
    if (mode == "0" || (mode != "1" && host != os::Host::Windows)) {
        void* p = os::vm_reserve(static_cast<uintptr_t>(kHeapBase), static_cast<size_t>(size));
        if (reinterpret_cast<uint64_t>(p) != kHeapBase) {
            NXLOG_E(kTag, "heap_create: reserving %llu MiB at %llx failed, error %lu", static_cast<unsigned long long>(size >> 20),
                    static_cast<unsigned long long>(kHeapBase), static_cast<unsigned long>(os::vm_last_error()));
            if (p) os::vm_release(p, static_cast<size_t>(size));
            return false;
        }
        g_heap_size = size;
        g_commit_bits.assign((size / kPage + 63) / 64, 0);
        g_heap_cls.assign(static_cast<size_t>(size / kPage), 0);
        g_committed = 0;
        NXLOG_I(kTag, "heap: private memory of %llu MiB at %llx, no section (%s): no alias views, pools import at their own address",
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(kHeapBase),
                mode == "0" ? "[memory] heap_section = 0" : wine ? "Wine" : "Linux");
        return true;
    }
    os::Section* sec = os::section_create(size);
    if (!sec) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "heap_create: creating the %llu MiB section failed, error %lu",
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned long>(e));
        return false;
    }
    // Prot::None: no access until a page is committed (a SEC_RESERVE section's pages start uncommitted on Windows; here PROT_NONE)
    void* v = os::section_map(sec, 0, static_cast<size_t>(size), static_cast<uintptr_t>(kHeapBase), os::Prot::None);
    if (!v) {
        const uint32_t e = os::vm_last_error();
        NXLOG_E(kTag, "heap_create: mapping the primary view at %llx failed, error %lu",
                static_cast<unsigned long long>(kHeapBase), static_cast<unsigned long>(e));
        os::section_close(sec);
        return false;
    }
    if (reinterpret_cast<uint64_t>(v) != kHeapBase) {
        NXLOG_E(kTag, "heap_create: primary view landed at %p, not %llx", v, static_cast<unsigned long long>(kHeapBase));
        os::section_unmap(v, static_cast<size_t>(size));
        os::section_close(sec);
        return false;
    }
    g_section = sec;
    g_heap_size = size;
    // [memory] heap_lazy_commit (default on): SetHeapSize reserves its pages and they are committed at first use. Windows only (Wine's
    // handling of faults on uncommitted section pages is not tested; on Linux a commit is an mprotect and costs nothing), with the section.
    g_lazy = host == os::Host::Windows && config_get_bool("memory", "heap_lazy_commit", true);
    if (g_lazy) {
        static void* handler = os::fault_add_handler(10, lazy_fault);   // behind the write tracker's handler (priority 20)
        if (!handler) {
            g_lazy = false;
            NXLOG_W(kTag, "heap_lazy_commit: no fault handler: the heap is committed whole");
        } else {
            NXLOG_I(kTag, "heap: pages are committed at their first use ([memory] heap_lazy_commit)");
        }
    }
    g_commit_bits.assign((size / kPage + 63) / 64, 0);
    g_heap_cls.assign(static_cast<size_t>(size / kPage), 0);
    g_committed = 0;
    NXLOG_I(kTag, "heap: section of %llu MiB, primary view at %llx", static_cast<unsigned long long>(size >> 20),
            static_cast<unsigned long long>(kHeapBase));
    return true;
}

bool heap_exists() {
    std::lock_guard lk(g_heap_mu);
    return g_heap_size != 0;
}

bool heap_has_section() {
    std::lock_guard lk(g_heap_mu);
    return g_section != nullptr;
}

uint64_t heap_reserved() {
    std::lock_guard lk(g_heap_mu);
    return g_heap_size;
}

// Lock order (item 12 of the 11-23 review): the write tracker's scope is taken before g_heap_mu, as protect() does. An ImportFreeze holds its
// freeze slot while it reads the heap's page table (heap_rw_pages, under g_heap_mu); a commit that held g_heap_mu while its OsWriteScope
// waited for that freeze to end would never get it back. The commit-limit retries also sleep without the lock, so the lazy-commit faults
// of every other thread are not held up to 10 s behind them.
bool heap_commit(uint64_t offset, uint64_t size) {
    uint64_t start = 0, end = 0;
    {
        std::lock_guard lk(g_heap_mu);
        if (!g_heap_size) {
            NXLOG_W(kTag, "heap_commit: no heap");
            return false;
        }
        if (size == 0) return true;
        if (offset > g_heap_size || size > g_heap_size - offset) {
            NXLOG_E(kTag, "heap_commit: [%llx, +%llx) is outside the %llu MiB section",
                    static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size),
                    static_cast<unsigned long long>(g_heap_size >> 20));
            return false;
        }
        start = offset & ~(kPage - 1);
        end = align_up(offset + size, kPage);
        if (g_lazy) {
            // pages never committed become kLazy (committed at their first touch); any other page of the range is committed now, as before
            bool all_new = true;
            for (uint64_t p = start / kPage; p < end / kPage && all_new; ++p) all_new = g_heap_cls[p] == 0 || g_heap_cls[p] == kLazy;
            if (all_new) {
                for (uint64_t p = start / kPage; p < end / kPage; ++p) g_heap_cls[p] = kLazy;
                g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    NXLOG_I(kTag, "heap_commit [%llx, +%llx): pages committed at their first use ([memory] heap_lazy_commit)", static_cast<unsigned long long>(start),
                            static_cast<unsigned long long>(end - start));
                }
                return true;
            }
        }
    }
    const ww::OsWriteScope wws(reinterpret_cast<void*>(kHeapBase + start), end - start);   // MEM_COMMIT makes committed pages read-write again
    std::unique_lock lk(g_heap_mu);
    if (!g_heap_size || end > g_heap_size) return false;   // the heap went away meanwhile
    // The game sets a heap of about 11 GB at boot and all of it is committed here. When the system's commit charge is near its limit (just after
    // the launcher's setup, or with a small page file) this fails, the game turns the result into nn::os OutOfMemory (0x1003) and calls svcBreak.
    // Windows grows a system-managed page file after such a failure and other processes give memory back, so wait a little and try again.
    bool ok = os::vm_commit(reinterpret_cast<void*>(kHeapBase + start), static_cast<size_t>(end - start), os::Prot::RW);
    uint32_t e = ok ? 0 : os::vm_last_error();
    for (int attempt = 1; !ok && attempt <= 40; ++attempt) {
        if (!os::vm_error_is_out_of_memory(e)) break;
        if (attempt == 1)
            NXLOG_W(kTag, "heap_commit [%llx, +%llx): the system is out of commit (error %lu); waiting up to 10 s for the page file to grow",
                    static_cast<unsigned long long>(start), static_cast<unsigned long long>(end - start), static_cast<unsigned long>(e));
        lk.unlock();
        os::sleep_for_ms(250);
        lk.lock();
        if (!g_heap_size || end > g_heap_size) return false;
        ok = os::vm_commit(reinterpret_cast<void*>(kHeapBase + start), static_cast<size_t>(end - start), os::Prot::RW);
        e = ok ? 0 : os::vm_last_error();
        if (ok) NXLOG_I(kTag, "heap_commit: committed after %d retries", attempt);
    }
    if (!ok) {
        NXLOG_E(kTag, "heap_commit [%llx, +%llx): commit failed, error %lu",
                static_cast<unsigned long long>(start), static_cast<unsigned long long>(end - start),
                static_cast<unsigned long>(e));
        oom_failed_locked(e);
        return false;
    }
    oom_ok_locked();
    for (uint64_t p = start / kPage; p < end / kPage; p++) {
        if (!bit_test(p)) {
            bit_set(p);
            g_committed += kPage;
        }
        g_heap_cls[p] = 3;       // MEM_COMMIT with PAGE_READWRITE applies to pages that were committed already too
    }
    g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
    return true;
}

bool heap_decommit(uint64_t offset, uint64_t size) {
    {
        std::lock_guard lk(g_heap_mu);
        if (!g_heap_size) return false;
        if (size == 0) return true;
        if (offset > g_heap_size || size > g_heap_size - offset) {
            NXLOG_E(kTag, "heap_decommit: [%llx, +%llx) is outside the section", static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size));
            return false;
        }
    }
    // the write tracker's scope before g_heap_mu, as in heap_commit (lock order)
    const ww::OsWriteScope wws(reinterpret_cast<void*>(kHeapBase + (offset & ~(kPage - 1))), align_up(offset + size, kPage) - (offset & ~(kPage - 1)));
    std::lock_guard lk(g_heap_mu);
    if (!g_heap_size || offset > g_heap_size || size > g_heap_size - offset) return false;   // the heap changed meanwhile
    // MEM_DECOMMIT is refused on pages of a section view (ERROR_INVALID_PARAMETER), and unmapping the pages would drop the memfd's view
    // on Linux, so the pages are made inaccessible through the primary view instead: guest accesses fault, the host pages stay charged to the section
    // (as in smo-recomp's SetMemoryHeapSize), and the alias views still show the section's contents.
    const uint64_t start = offset & ~(kPage - 1);
    const uint64_t end = align_up(offset + size, kPage);
    for (uint64_t p = start / kPage; p < end / kPage;) {
        if (!bit_test(p)) {
            if (g_heap_cls[p] == kLazy) g_heap_cls[p] = 0;   // never committed: back to reserved
            p++;
            continue;
        }
        uint64_t run = p;
        while (run < end / kPage && bit_test(run)) run++;
        if (!os::vm_protect(reinterpret_cast<void*>(kHeapBase + p * kPage), static_cast<size_t>((run - p) * kPage), os::Prot::None)) {
            const uint32_t e = os::vm_last_error();
            NXLOG_E(kTag, "heap_decommit [%llx, +%llx): protect failed, error %lu",
                    static_cast<unsigned long long>(p * kPage), static_cast<unsigned long long>((run - p) * kPage),
                    static_cast<unsigned long>(e));
            return false;
        }
        for (uint64_t q = p; q < run; q++) {
            bit_clear(q);
            g_committed -= kPage;
            g_heap_cls[q] = 1;
        }
        g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
        p = run;
    }
    return true;
}

int heap_rw_pages(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return 0;
    std::lock_guard lk(g_heap_mu);
    if (!in_heap_view(start, end)) return -1;
    const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
    bool lazy = false;
    for (uint64_t q = p0; q < p1; ++q) {
        if (g_heap_cls[q] == kLazy) { lazy = true; continue; }
        if (g_heap_cls[q] != 3) return 0;
    }
    if (lazy && !lazy_commit_locked(p0, p1)) return 0;   // the callers import or protect the range: it must be committed
    return 1;
}

uint64_t heap_epoch() { return g_heap_epoch.load(std::memory_order_seq_cst); }

uint64_t limits_ram_bytes() {
    static const uint64_t r = [] {
        const int64_t test_gb = config_get_int("memory", "test_ram_gb", 0);
        if (test_gb > 0) return static_cast<uint64_t>(test_gb) << 30;
        return os::physical_memory_bytes();
    }();
    return r;
}

std::atomic<uint64_t> g_limits_video_heap{0};   // the largest device-local heap, from the graphics device (0 until it exists)

void limits_note_video_heap(uint64_t bytes) { g_limits_video_heap.store(bytes, std::memory_order_relaxed); }
uint64_t limits_video_heap_bytes() { return g_limits_video_heap.load(std::memory_order_relaxed); }

// [memory] scale_limits = auto (default) | true | false. auto: on for a PC with 20 GiB of RAM or less (the 8 and 16 GB classes) or a graphics
// card whose largest device-local heap is 8.5 GiB or less (8 GB cards report 7.8 to 8.0), the PCs of #126, #155, #162 and #169; off above
// both. Decided at the first call after the device exists (the RAM alone before it), and logged once with the reason.
bool limits_scaled() {
    static const std::string mode = [] {
        std::string v = config_get_str("memory", "scale_limits", "auto");
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return v;
    }();
    if (mode != "auto" && mode != "") {
        static const bool v = config_get_bool("memory", "scale_limits", false);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            NXLOG_I(kTag, "memory limits: %s ([memory] scale_limits = %s; RAM %.1f GiB)", v ? "scaled to this PC" : "the fixed defaults", mode.c_str(),
                    static_cast<double>(limits_ram_bytes()) / (1024.0 * 1024.0 * 1024.0));
        return v;
    }
    const uint64_t ram = limits_ram_bytes(), vram = limits_video_heap_bytes();
    const bool small_ram = ram && ram <= (20ull << 30);
    const bool small_card = vram && vram <= (17ull << 29);   // 8.5 GiB
    const bool v = small_ram || small_card;
    static std::atomic<int> logged{0};   // 1: logged before the device existed, 2: logged with it
    const int want = vram ? 2 : 1;
    if (logged.load(std::memory_order_relaxed) < want && logged.exchange(want) < want)
        NXLOG_I(kTag, "memory limits: %s ([memory] scale_limits = auto; RAM %.1f GiB%s, video memory %s)", v ? "scaled to this PC" : "the fixed defaults",
                static_cast<double>(ram) / (1024.0 * 1024.0 * 1024.0), small_ram ? " (20 GiB or less)" : "",
                vram ? (small_card ? "8.5 GiB or less" : "over 8.5 GiB") : "not known yet");
    return v;
}

int64_t limit_by_ram(int64_t over16, int64_t at16, int64_t at8) {
    if (!limits_scaled()) return over16;
    const uint64_t r = limits_ram_bytes();
    if (r && r <= (10ull << 30)) return at8;
    if (r && r <= (20ull << 30)) return at16;
    return over16;
}

bool heap_lazy_fault(uint64_t addr) { return lazy_try(addr); }

bool heap_touch(uint64_t addr, uint64_t size) {
    if (!g_lazy) return true;
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    std::lock_guard lk(g_heap_mu);
    if (!in_heap_view(start, end)) return true;
    return lazy_commit_locked((start - kHeapBase) / kPage, (end - kHeapBase) / kPage);
}

GaugeHook gauge_lazy_faults("mem.lazy_faults", [] { return static_cast<int64_t>(g_lazy_faults.load(std::memory_order_relaxed)); });
GaugeHook gauge_lazy_raced("mem.lazy_raced", [] { return static_cast<int64_t>(g_lazy_raced.load(std::memory_order_relaxed)); });
GaugeHook gauge_lazy_mb("mem.lazy_committed_mb", [] { return static_cast<int64_t>(g_lazy_bytes.load(std::memory_order_relaxed) >> 20); });

uint64_t heap_committed() {
    std::lock_guard lk(g_heap_mu);
    return g_committed;
}

uint64_t heap_alias(uint64_t offset, uint64_t size, uint64_t at, Prot p) {
    std::lock_guard lk(g_heap_mu);
    if (!g_heap_size || !g_section) {
        NXLOG_W(kTag, "heap_alias: %s", g_heap_size ? "the heap is private memory (no section): no alias views" : "no heap");
        return 0;
    }
    if (size == 0 || offset % kAllocGranularity || size % kAllocGranularity || offset > g_heap_size ||
        size > g_heap_size - offset) {
        NXLOG_W(kTag, "heap_alias: [%llx, +%llx) must be 64 KiB multiples inside the section",
                static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size));
        return 0;
    }
    if (at % kAllocGranularity) {
        NXLOG_W(kTag, "heap_alias: target %llx is not 64 KiB aligned", static_cast<unsigned long long>(at));
        return 0;
    }
    if (!lazy_commit_locked(offset / kPage, (offset + size) / kPage)) return 0;   // a view of uncommitted section pages would fault
    const os::Prot oprot = p == Prot::R ? os::Prot::R : os::Prot::RW;

    ww::ban_section(offset, size);   // before the view exists: writes through it would not fault in the primary view
    if (at != 0) {
        void* v = os::section_map(g_section, offset, static_cast<size_t>(size), static_cast<uintptr_t>(at), oprot);
        if (!v) {
            const uint32_t e = os::vm_last_error();
            NXLOG_E(kTag, "heap_alias at %llx (section %llx, +%llx): mapping the view failed, error %lu",
                    static_cast<unsigned long long>(at), static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size), static_cast<unsigned long>(e));
            return 0;
        }
        if (reinterpret_cast<uint64_t>(v) != at) {
            os::section_unmap(v, static_cast<size_t>(size));
            NXLOG_E(kTag, "heap_alias: view landed at %p, not %llx", v, static_cast<unsigned long long>(at));
            return 0;
        }
        g_aliases.emplace(at, Alias{size, offset});
        g_alias_used[at] = size;
        NXLOG_I(kTag, "heap alias: section %llx (+%llx) at %llx", static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(size), static_cast<unsigned long long>(at));
        return at;
    }

    uint64_t cand = kAliasBase;
    for (int tries = 0; tries < kAliasTries; tries++) {
        cand = find_free_alias(cand, size);
        if (!cand) break;
        void* v = os::section_map(g_section, offset, static_cast<size_t>(size), static_cast<uintptr_t>(cand), oprot);
        if (v && reinterpret_cast<uint64_t>(v) == cand) {
            g_aliases.emplace(cand, Alias{size, offset});
            g_alias_used[cand] = size;
            NXLOG_I(kTag, "heap alias: section %llx (+%llx) at %llx", static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size), static_cast<unsigned long long>(cand));
            return cand;
        }
        const uint32_t err = os::vm_last_error();
        if (v) os::section_unmap(v, static_cast<size_t>(size));
        NXLOG_W(kTag, "heap_alias: %llx is taken (error %lu): marking it unusable",
                static_cast<unsigned long long>(cand), static_cast<unsigned long>(err));
        g_alias_used[cand] = size;  // refused by the kernel: never offer it again
    }
    NXLOG_E(kTag, "heap_alias: no free range for %llx bytes in the alias region", static_cast<unsigned long long>(size));
    return 0;
}

void* heap_private_view(uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_heap_mu);
    if (!g_section || size == 0 || offset % kAllocGranularity || offset > g_heap_size || size > g_heap_size - offset) return nullptr;
    if (!lazy_commit_locked(offset / kPage, (offset + size) / kPage)) return nullptr;
    void* v = os::section_map(g_section, offset, static_cast<size_t>(size), 0, os::Prot::RW);
    if (v) g_private_views[v] = size;
    return v;
}

bool heap_private_view_unmap(void* view) {
    if (!view) return false;
    uint64_t size = 0;
    {
        std::lock_guard lk(g_heap_mu);
        auto it = g_private_views.find(view);
        if (it == g_private_views.end()) return false;
        size = it->second;
        g_private_views.erase(it);
    }
    return os::section_unmap(view, static_cast<size_t>(size));   // outside the lock: tens of MiB, and first-use faults need the lock
}

bool heap_alias_unmap(uint64_t view_addr) {
    std::lock_guard lk(g_heap_mu);
    auto it = g_aliases.find(view_addr);
    if (it == g_aliases.end()) {
        NXLOG_W(kTag, "heap_alias_unmap: %llx is not an alias view", static_cast<unsigned long long>(view_addr));
        return false;
    }
    if (!os::section_unmap(reinterpret_cast<void*>(view_addr), static_cast<size_t>(it->second.size))) {
        NXLOG_E(kTag, "heap_alias_unmap %llx: unmapping failed, error %lu",
                static_cast<unsigned long long>(view_addr), static_cast<unsigned long>(os::vm_last_error()));
        return false;
    }
    g_alias_used.erase(view_addr);
    g_aliases.erase(it);
    return true;
}

void heap_alias_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) {
    std::lock_guard lk(g_heap_mu);
    for (const auto& a : g_aliases) out.emplace_back(a.second.offset, a.second.size);
}

size_t heap_alias_count() {
    std::lock_guard lk(g_heap_mu);
    return g_aliases.size();
}

bool heap_offset_of(uint64_t addr, uint64_t* offset) {
    if (!offset) return false;
    std::lock_guard lk(g_heap_mu);
    if (g_heap_size && addr >= kHeapBase && addr - kHeapBase < g_heap_size) {
        *offset = addr - kHeapBase;
        return true;
    }
    auto it = g_aliases.upper_bound(addr);
    if (it == g_aliases.begin()) return false;
    --it;
    if (addr - it->first < it->second.size) {
        *offset = it->second.offset + (addr - it->first);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------------
// vm map (svcQueryMemory)

std::string describe_page(uint64_t addr) {
    std::string out;
    char line[256];
    {
        std::unique_lock lk(g_heap_mu, std::try_to_lock);
        if (!lk.owns_lock()) out += "  heap metadata: busy\n";
        else if (addr >= kHeapBase && addr - kHeapBase < g_heap_size) {
            const uint64_t pg = (addr - kHeapBase) / kPage;
            std::snprintf(line, sizeof line, "  heap metadata: page=%llu committed=%d class=%u epoch=%llu (class: 0=reserved 1=noaccess 2=readonly 3=readwrite)\n",
                (unsigned long long)pg, bit_test(pg), (unsigned)g_heap_cls[pg], (unsigned long long)g_heap_epoch.load());
            out += line;
        } else out += "  heap metadata: outside primary heap\n";
    }
    {
        std::unique_lock lk(g_vm_mu, std::try_to_lock);
        if (!lk.owns_lock()) out += "  guest VM metadata: busy\n";
        else {
            auto it = g_vm.upper_bound(addr);
            if (it != g_vm.begin() && addr - std::prev(it)->second.addr < std::prev(it)->second.size) {
                const auto& v = std::prev(it)->second;
                std::snprintf(line, sizeof line, "  guest VM: base=0x%llx size=0x%llx state=0x%x perm=0x%x\n",
                    (unsigned long long)v.addr, (unsigned long long)v.size, v.state, v.perm);
                out += line;
            } else out += "  guest VM: free\n";
        }
    }
    return out;
}

void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    if (size == 0 || addr + size < addr) return;
    const uint64_t end = addr + size;
    std::lock_guard lk(g_vm_mu);
    // Cut every block that overlaps [addr, end); the parts outside the new range stay.
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (p->second.addr + p->second.size > addr) it = p;
    }
    while (it != g_vm.end() && it->second.addr < end) {
        VmInfo b = it->second;
        it = g_vm.erase(it);
        if (b.addr < addr) g_vm.emplace(b.addr, VmInfo{b.addr, addr - b.addr, b.state, b.perm});
        if (b.addr + b.size > end) g_vm.emplace(end, VmInfo{end, b.addr + b.size - end, b.state, b.perm});
    }
    if (state != kMemFree) g_vm.emplace(addr, VmInfo{addr, size, state, perm});
}

VmInfo vm_query(uint64_t addr) {
    std::lock_guard lk(g_vm_mu);
    auto it = g_vm.upper_bound(addr);  // first block that starts after addr
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (addr < p->second.addr + p->second.size) return p->second;
        const uint64_t gap_start = p->second.addr + p->second.size;
        const uint64_t gap_end = it == g_vm.end() ? kVmEnd : it->first;
        return VmInfo{gap_start, gap_end - gap_start, kMemFree, 0};
    }
    const uint64_t gap_end = it == g_vm.end() ? kVmEnd : it->first;
    return VmInfo{0, gap_end, kMemFree, 0};
}

}  // namespace nxrt::mem
