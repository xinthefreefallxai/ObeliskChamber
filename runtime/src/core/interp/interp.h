// SPDX-License-Identifier: GPL-3.0-or-later
// Guest interpreter: runs AArch64 code that Set up did not lift ([mods] interp_fallback). An emulator runs any address a mod
// jumps to; ObeliskChamber runs lifted functions only, so a jump into mod code Set up could not predict (a hand-made call's
// return point, a table of routines, code a mod placed in .data) used to stop the game with "indirect call to an address that is
// not a known function". dispatch_call hands such an address to run() instead, which interprets the guest instructions until
// the code returns or reaches a lifted function.
//
// The instruction semantics follow the lifter's (recomp/nxrecomp/lift, recomp/include/nxrecomp/*.h): the same helpers where they
// exist, so interpreted and lifted code compute the same results; runtime/tests/interp checks every A64 shape of the lifter's
// difftest corpus against Unicorn. This file and the exec_* groups use only nxrecomp's headers (no runtime headers), so the
// test harness builds them on any host.
#pragma once

#include <cstdint>

#include <nxrecomp/ctx.h>

namespace nxi {

enum class Flow : uint8_t {
    Next,     // fall through to pc + 4
    Jump,     // B, B.cond / CBZ / TBZ taken, BR: continue at target
    Call,     // BL / BLR: x30 already holds pc + 4; call target, then continue at pc + 4
    Ret,      // RET: continue at target (x30 or the named register)
};

struct Step {
    Flow flow = Flow::Next;
    uint64_t target = 0;
    bool indirect = false;    // BR / RET (through a register): the only transfers that can return to the caller
};

// The guest instruction this thread's innermost run() is at (0 outside the interpreter), for crash reports.
extern thread_local uint64_t t_pc;

// PC-relative targets (B, BL, B.cond, CBZ / CBNZ, TBZ / TBNZ, ADR, ADRP page, LDR literal) of the instruction at pc, mapped the way
// the lifter maps them ([mods] cross_file_jumps, recomp/nxrecomp/program.py Env.pcrel): a target that leaves pc's module lands where it
// would in Eden's back-to-back module layout. Set once by the host before the first run() (null: targets stay as they are).
extern uint64_t (*g_pcrel)(uint64_t pc, uint64_t target);
inline uint64_t pcrel(uint64_t pc, uint64_t target) { return g_pcrel ? g_pcrel(pc, target) : target; }

// The host's services: the runtime's (interp_glue.cpp) or the test harness's.
struct Host {
    bool (*known)(uint64_t addr);                 // a lifted function or an HLE thunk starts at addr
    void (*call)(Ctx* c, uint64_t addr);          // call_indirect (lifted function, HLE thunk, or back into run())
    bool (*readable)(uint64_t addr);              // guest code may be fetched at addr (inside a loaded module's image)
    void (*fail)(const char* what, uint64_t pc, uint32_t word);   // stops the game with a report; must not return
    void (*entered)(uint64_t addr);               // run() was entered at addr (the runtime logs each address once); may be null
};

// Each group decodes and executes `w` at `pc` when the word belongs to it and returns true; false when it does not (step() then
// asks the next group). A group sets s.flow / s.target only for control transfers (exec_branch_sys).
bool exec_branch_sys(Ctx* c, uint32_t w, uint64_t pc, Step& s);   // interp.cpp: branches, exceptions, hints, barriers, MRS / MSR
bool exec_int(Ctx* c, uint32_t w, uint64_t pc, Step& s);          // interp_int.cpp: data processing, immediate and register
bool exec_ldst(Ctx* c, uint32_t w, uint64_t pc, Step& s);         // interp_ldst.cpp: loads and stores (GPR, FP / SIMD, exclusives, LSE)
bool exec_fp(Ctx* c, uint32_t w, uint64_t pc, Step& s);           // interp_fp.cpp: scalar floating point and FP <-> integer / fixed
                                                                  // point (bit 30 = 0, bits 28..24 = 11110 or 11111)
// Advanced SIMD, split by encoding so each group owns disjoint words (op0 = x111, not exec_fp's):
bool exec_simd_a(Ctx* c, uint32_t w, uint64_t pc, Step& s);       // interp_simd_a.cpp: vector forms with bits 28..24 = 01110 (three
                                                                  // same / different, two-register misc, across lanes, copy, permute,
                                                                  // extract, table lookup), except AES
bool exec_simd_b(Ctx* c, uint32_t w, uint64_t pc, Step& s);       // interp_simd_b.cpp: vector forms with bits 28..24 = 01111 (modified
                                                                  // immediate, shift by immediate, by element), every scalar AdvSIMD
                                                                  // form (bit 30 = 1, bits 28..25 = 1111), and crypto (AES, SHA)

// One instruction. False when no group decodes the word (an instruction the interpreter lacks, or not an instruction).
bool step(Ctx* c, uint32_t w, uint64_t pc, Step& s);

// Runs guest code from `addr` as a function called with the current x30 (ret_to). Returns when the code
//   - returns: BR / RET to ret_to, or BR / RET to x30 with SP above its value at entry (the code was entered inside a function,
//     through a lifted function's computed jump, and has now left that function's frame: the host frames below return for it);
//   - tail-calls a lifted function: B / BR to a known address while x30 is still ret_to, or after popping the entry frame (the
//     callee returns there itself); or jumps into lifted code at the address in x30 (a return into a lifted return point).
// A jump to a known address with another x30 is a call made by hand (`adr x30, back; b f`): f runs as a host call, then the
// interpreter goes on at that x30. A call (BL / BLR) is a host call through h.call, so a callee that is not lifted comes back
// here, one host frame per guest frame. `addr` equal to x30 is a return handed over as a jump (`br x30`): nothing runs.
void run(Ctx* c, uint64_t addr, const Host& h);

// ---- shared decoding helpers -------------------------------------------------------------------------------------------------
inline uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((hi - lo == 31) ? 0xffffffffu : ((1u << (hi - lo + 1)) - 1)); }
inline int64_t sext(uint64_t v, int n) { return (int64_t)(v << (64 - n)) >> (64 - n); }
// Register 31 is XZR in most operand positions and SP in a few (base registers, ADD / SUB immediate, ...): the group picks.
inline uint64_t xr(const Ctx* c, unsigned r) { return r == 31 ? 0 : c->x[r]; }
inline uint32_t wr(const Ctx* c, unsigned r) { return r == 31 ? 0 : (uint32_t)c->x[r]; }
inline uint64_t xsp(const Ctx* c, unsigned r) { return c->x[r]; }   // x[31] is SP
inline void setx(Ctx* c, unsigned r, uint64_t v) { if (r != 31) c->x[r] = v; }
inline void setw(Ctx* c, unsigned r, uint32_t v) { if (r != 31) c->x[r] = v; }   // a W write clears the upper half
inline void setxsp(Ctx* c, unsigned r, uint64_t v) { c->x[r] = v; }

}  // namespace nxi
