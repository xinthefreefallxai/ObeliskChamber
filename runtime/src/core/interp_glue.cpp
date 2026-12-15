// SPDX-License-Identifier: GPL-3.0-or-later
// [mods] interp_fallback: guest code with no lifted function runs in the guest interpreter (core/interp/interp.h) instead of
// stopping the game. dispatch_call asks interp_fallback() before it traps on an address that is not a known function.
//
// Only addresses inside a loaded module's image are run (a mod's code: a return point of a call it makes by hand, a routine of a
// table, code it placed in .data or after a module's text), as an emulator would run them. A target outside every module (address
// 0, a heap pointer) still traps as before; a garbage target inside a module (a freed object's vtable slot) now runs until the
// interpreter meets something it cannot run, and the crash report then names both the bad call and the interpreted guest pc. Each address the interpreter is entered at is logged once, so a mod's log shows which of its code was not lifted.
#include "interp/interp.h"

#include <mutex>
#include <unordered_set>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/module.h"

namespace nxrt {
namespace {

bool known(uint64_t addr) { return fn_lookup(addr) != nullptr || hle_is_thunk(addr); }

// The image span of the module this thread last ran guest code in: module_at takes the module lock and scans the list, too slow to
// ask for every instruction. Modules are not unloaded while the game runs.
// Empty until the first module_at: lo == hi makes the span test false for every address. pc is 4-aligned (run() checks) and module
// spans are page multiples, so pc inside the span means the whole 4-byte fetch is.
thread_local uint64_t t_lo = 0, t_hi = 0;
bool readable(uint64_t addr) {
    if (addr - t_lo < t_hi - t_lo) return true;
    const Module* m = module_at(addr);
    if (!m) return false;
    t_lo = m->base();
    t_hi = m->base() + m->size();
    return true;
}

void fail(const char* what, uint64_t pc, uint32_t word) {
    if (word)
        NXLOG_E("interp", "%s: 0x%08x at 0x%llx", what, word, static_cast<unsigned long long>(pc));
    trap(what, pc);
}

void entered(uint64_t addr) {
    thread_local std::unordered_set<uint64_t> seen_here;   // this thread logged it or saw it logged: no lock
    if (seen_here.count(addr) || seen_here.size() >= 4096) return;
    seen_here.insert(addr);
    static std::mutex lock;
    static std::unordered_set<uint64_t> seen;
    std::lock_guard<std::mutex> lk(lock);
    if (seen.size() < 4096 && seen.insert(addr).second) {
        const Module* m = module_at(addr);
        NXLOG_W("interp", "running guest code at 0x%llx (%s+0x%llx) in the interpreter: no lifted function starts there",
                static_cast<unsigned long long>(addr), m ? m->name().c_str() : "?",
                static_cast<unsigned long long>(m ? addr - m->base() : 0));
    }
}

const nxi::Host kHost = {known, dispatch_call, readable, fail, entered};

// [mods] eden_layout (default on, read as Set up reads it): Eden loads the modules back to back in load order, each at the previous
// one's end (its image size: data + .bss, page-aligned, the span module.cpp maps), and a mod written for Eden may reach from one
// module into the next by a PC-relative offset. The lifter maps such targets onto our module bases (recomp/nxrecomp/program.py
// Env.pcrel, from the layout Set up writes for the same patched NSOs); the interpreter maps them the same way, so mod code computes
// the same addresses whether it runs lifted or interpreted. Unmodded code never reaches outside its own module, so mapping every
// out-of-module target, as here, changes nothing for it.
struct Span {
    uint64_t base, eden, size;
};
std::vector<Span> g_layout;               // modules() in load order, written once before the first interpreted instruction

uint64_t eden_pcrel(uint64_t pc, uint64_t target) {
    const Span* me = nullptr;
    for (const Span& s : g_layout)
        if (pc - s.base < s.size) me = &s;
    if (!me || target - me->base < me->size) return target;
    const uint64_t t = me->eden + (target - me->base);   // the target as an offset in Eden's layout (wraps as unsigned, like the lifter's ints)
    for (const Span& s : g_layout)
        if (t - s.eden < s.size) return s.base + (t - s.eden);
    return target;
}

void setup_layout() {
    if (!config_get_bool("mods", "eden_layout", true)) return;
    uint64_t off = 0;
    for (const Module* m : modules()) {
        g_layout.push_back({m->base(), off, m->size()});
        off += m->size();
    }
    if (g_layout.size() < 2) return;
    nxi::g_pcrel = eden_pcrel;
    NXLOG_I("interp", "PC-relative targets that leave their module follow Eden's module layout ([mods] eden_layout), %zu modules",
            g_layout.size());
}

}  // namespace

bool interp_fallback(::Ctx* c, uint64_t addr) {
    static const bool on = config_get_bool("mods", "interp_fallback", true);
    if (!on || !readable(addr)) return false;
    static std::once_flag layout_once;        // modules are all loaded and linked before guest code runs
    std::call_once(layout_once, setup_layout);
    c->fn = addr;                             // crash reports name the entry of the guest code running (lifted or interpreted)
    nxi::run(c, addr, kHost);
    return true;
}

uint64_t interp_current_pc() { return nxi::t_pc; }

}  // namespace nxrt
