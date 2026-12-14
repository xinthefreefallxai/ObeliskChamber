// SPDX-License-Identifier: GPL-3.0-or-later
// [mods] interp_fallback: guest code with no lifted function runs in the guest interpreter (core/interp/interp.h) instead of
// stopping the game. dispatch_call asks interp_fallback() before it traps on an address that is not a known function.
//
// Only addresses inside a loaded module's image are run (a mod's code: a return point of a call it makes by hand, a routine of a
// table, code it placed in .data or after a module's text), as an emulator would run them. A target outside every module (address
// 0, a heap pointer) still traps as before; a garbage target inside a module (a freed object's vtable slot) now runs until the
// interpreter meets something it cannot run, and the crash report then names both the bad call and the interpreted guest pc. Each address the interpreter is entered at is logged once, so a mod's log shows which of its code was not lifted.
#include "core/interp/interp.h"

#include <mutex>
#include <unordered_set>

#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/module.h"

namespace nxrt {
namespace {

bool known(uint64_t addr) { return fn_lookup(addr) != nullptr || hle_is_thunk(addr); }

// The image span of the module this thread last ran guest code in: module_at takes the module lock and scans the list, too slow to
// ask for every instruction. Modules are not unloaded while the game runs.
thread_local uint64_t t_lo = 1, t_hi = 0;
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

}  // namespace

bool interp_fallback(::Ctx* c, uint64_t addr) {
    static const bool on = config_get_bool("mods", "interp_fallback", true);
    if (!on || !readable(addr)) return false;
    c->fn = addr;                             // crash reports name the entry of the guest code running (lifted or interpreted)
    nxi::run(c, addr, kHost);
    return true;
}

uint64_t interp_current_pc() { return nxi::t_pc; }

}  // namespace nxrt
