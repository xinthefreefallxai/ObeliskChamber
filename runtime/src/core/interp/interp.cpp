// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter: the run loop, instruction groups, branches and system instructions (interp.h).
// Semantics of branches and system instructions as the lifter's (recomp/nxrecomp/lift/a64.py Lifter.branch).
#include "interp.h"

#include <cstring>

namespace nxi {

bool exec_branch_sys(Ctx* c, uint32_t w, uint64_t pc, Step& s) {
    if (bits(w, 30, 26) == 5) {                                  // B / BL
        s.target = pcrel(pc, pc + (uint64_t)(sext(bits(w, 25, 0), 26) * 4));
        if (bits(w, 31, 31)) {
            c->x[30] = pc + 4;
            s.flow = Flow::Call;
        } else {
            s.flow = Flow::Jump;
        }
        return true;
    }
    if (bits(w, 31, 24) == 0x54) {                               // B.cond (bit 4 = 0; BC.cond is ARMv8.8)
        if (bits(w, 4, 4)) return false;
        if (cond(c, (int)bits(w, 3, 0))) {
            s.flow = Flow::Jump;
            s.target = pcrel(pc, pc + (uint64_t)(sext(bits(w, 23, 5), 19) * 4));
        }
        return true;
    }
    if (bits(w, 30, 25) == 0x1a) {                               // CBZ / CBNZ
        const uint64_t v = bits(w, 31, 31) ? xr(c, bits(w, 4, 0)) : wr(c, bits(w, 4, 0));
        if ((v != 0) == (bits(w, 24, 24) != 0)) {
            s.flow = Flow::Jump;
            s.target = pcrel(pc, pc + (uint64_t)(sext(bits(w, 23, 5), 19) * 4));
        }
        return true;
    }
    if (bits(w, 30, 25) == 0x1b) {                               // TBZ / TBNZ
        const unsigned bit = (bits(w, 31, 31) << 5) | bits(w, 23, 19);
        if (((xr(c, bits(w, 4, 0)) >> bit) & 1) == bits(w, 24, 24)) {
            s.flow = Flow::Jump;
            s.target = pcrel(pc, pc + (uint64_t)(sext(bits(w, 18, 5), 14) * 4));
        }
        return true;
    }
    if (bits(w, 31, 25) == 0x6b) {                               // BR / BLR / RET (register forms without pointer authentication)
        if (bits(w, 20, 10) != 0x7c0 || bits(w, 4, 0) != 0) return false;
        const unsigned opc = bits(w, 24, 21);
        const uint64_t t = xr(c, bits(w, 9, 5));
        if (opc == 0) { s.flow = Flow::Jump; s.target = t; s.indirect = true; return true; }
        if (opc == 1) { c->x[30] = pc + 4; s.flow = Flow::Call; s.target = t; return true; }
        if (opc == 2) { s.flow = Flow::Ret; s.target = t; s.indirect = true; return true; }
        return false;
    }
    if (w == 0xd503205f || w == 0xd503203f) {                    // wfe / yield
        nx_spin_hint(w == 0xd503205f ? 1 : 0);
        return true;
    }
    if ((w & 0xfffff01f) == 0xd503201f) return true;             // nop and the other hints (PAC hints included: no-ops on the A57)
    if ((w & 0xffe0001f) == 0xd4000001) { guest_svc(c, bits(w, 20, 5)); return true; }
    if ((w & 0xffe0001f) == 0xd4200000) { guest_trap("brk", pc); return true; }
    const unsigned rt = bits(w, 4, 0);
    switch (w & 0xffffffe0) {
    case 0xd53bd040: setx(c, rt, c->tpidr); return true;                     // mrs tpidr_el0
    case 0xd53bd060: setx(c, rt, c->tpidrro); return true;                   // mrs tpidrro_el0
    case 0xd51bd040: c->tpidr = xr(c, rt); return true;                      // msr tpidr_el0
    case 0xd53b00e0: setx(c, rt, 0x10); return true;                         // dczid_el0: DC ZVA prohibited
    case 0xd53b4400: setx(c, rt, c->fpcr); return true;
    case 0xd53b4420: setx(c, rt, c->fpsr); return true;
    case 0xd51b4400: c->fpcr = xr(c, rt) & 0x07f70000ull; return true;      // stored, not honoured (as lifted code)
    case 0xd51b4420: c->fpsr = xr(c, rt) & 0xf800009full; return true;
    case 0xd53b4200: setx(c, rt, get_nzcv(c)); return true;
    case 0xd51b4200: set_nzcv(c, (int)(xr(c, rt) >> 28)); return true;
    case 0xd53b0020: setx(c, rt, 0x8444c004ull); return true;                // ctr_el0: the Cortex-A57's
    default: break;
    }
    if ((w & 0xfffff0ff) == 0xd50330bf || (w & 0xfffff0ff) == 0xd503309f) {  // dmb / dsb
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return true;
    }
    if ((w & 0xfffff0ff) == 0xd503305f) { c->ex_addr = ~0ull; return true; } // clrex
    if ((w & 0xfffff0ff) == 0xd50330df) return true;                         // isb
    if ((w & 0xfff80000) == 0xd5080000) return true;                         // sys: dc / ic maintenance (host memory is coherent)
    if ((w & 0xfff00000) == 0xd5300000) { setx(c, rt, guest_mrs(c, bits(w, 20, 5))); return true; }
    if ((w & 0xfff00000) == 0xd5100000) { guest_msr(c, bits(w, 20, 5), xr(c, rt)); return true; }
    return false;
}

bool step(Ctx* c, uint32_t w, uint64_t pc, Step& s) {
    const unsigned op0 = bits(w, 28, 25);
    if ((op0 & 0xe) == 0xa) return exec_branch_sys(c, w, pc, s);             // 101x
    if ((op0 & 0xe) == 0x8) return exec_int(c, w, pc, s);                    // 100x data processing, immediate
    if ((op0 & 0x7) == 0x5) return exec_int(c, w, pc, s);                    // x101 data processing, register
    if ((op0 & 0x5) == 0x4) return exec_ldst(c, w, pc, s);                   // x1x0 loads and stores
    if ((op0 & 0x7) == 0x7) return exec_fp(c, w, pc, s) || exec_simd_a(c, w, pc, s) || exec_simd_b(c, w, pc, s);   // x111
    return false;                                                            // reserved, unallocated, SVE / SME
}

thread_local uint64_t t_pc = 0;
uint64_t (*g_pcrel)(uint64_t pc, uint64_t target) = nullptr;

void run(Ctx* c, uint64_t addr, const Host& h) {
    const uint64_t ret_to = c->x[30];
    if (addr == ret_to) return;               // `br x30` handed to the dispatcher as a jump: a return, nothing to run
    if (h.entered) h.entered(addr);
    const uint64_t entry_sp = c->x[31];
    const uint64_t outer_pc = t_pc;
    struct Restore { uint64_t v; ~Restore() { t_pc = v; } } restore{outer_pc};
    uint64_t pc = addr;
    for (;;) {
        t_pc = pc;
        if ((pc & 3) || !h.readable(pc)) { h.fail("interpreter: guest code outside the loaded modules", pc, 0); return; }
        uint32_t w;
        std::memcpy(&w, reinterpret_cast<const void*>(static_cast<uintptr_t>(pc)), 4);
        Step s;
        if (!step(c, w, pc, s)) { h.fail("interpreter: an instruction it does not run", pc, w); return; }
        if (s.flow == Flow::Next) {
            pc += 4;
            continue;
        }
        if (s.flow == Flow::Call) {           // x30 = pc + 4 is set; the callee returns here (a host call)
            t_pc = 0;                         // a crash in a lifted callee is not at this pc
            h.call(c, s.target);
            pc += 4;
            continue;
        }
        uint64_t t = s.target;                // Jump / Ret
        bool indirect = s.indirect;
        for (;;) {
            // back to whoever called this code: to its x30, or a return (to x30) out of the frame this code was entered in
            if (indirect && (t == ret_to || (t == c->x[30] && c->x[31] > entry_sp))) return;
            if (!h.known(t)) break;           // more guest code that is not lifted
            const uint64_t lr = c->x[30], sp = c->x[31];
            t_pc = 0;
            h.call(c, t);                     // lifted code: it returns (a host return) to lr
            // a tail call (x30 is still the caller's, or the frame was popped first: `ldp x29, x30, [sp], #16; br x16`), or a
            // return into lifted code (x30 is the target itself): that code returned for this one
            if (lr == ret_to || lr == t || sp > entry_sp) return;
            t = lr;                           // a call made by hand: go on where it returned, as a RET to lr
            indirect = true;
        }
        pc = t;
    }
}

}  // namespace nxi
