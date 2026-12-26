// SPDX-License-Identifier: GPL-3.0-or-later
// Tests of the guest interpreter's run loop (runtime/src/core/interp/interp.cpp run()): how interpreted code returns, calls and
// tail-calls, with the control-transfer shapes mods use. Built and run by run_loop_test.sh (Linux / WSL).
#include "../../src/core/interp/interp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>

extern "C" {
void guest_svc(Ctx*, uint32_t) {}
uint64_t guest_mrs(Ctx*, uint32_t) { return 0; }
void guest_msr(Ctx*, uint32_t, uint64_t) {}
void guest_trap(const char*, uint64_t) {}
void guest_unimpl(uint64_t, uint32_t, const char*) {}
void stx_diag(Ctx*, uint64_t, uint64_t, uint64_t, uint64_t, int) {}
void call_indirect(Ctx*, uint64_t) {}
void host_import(Ctx*, uint32_t) {}
uint64_t nx_small_chunk(uint64_t) { return 0; }
}

static uint8_t* g_mem;
static const size_t kSize = 0x1000;
static uint64_t g_known;                  // the one "lifted function": adds 1000 to x0
static int g_known_calls, g_failures;
static nxi::Host g_host;

static bool known(uint64_t a) { return a == g_known; }
static bool readable(uint64_t a) { return a - (uint64_t)g_mem < kSize; }
static void fail(const char* what, uint64_t pc, uint32_t w) {
    std::printf("FAIL: interpreter stopped: %s at +0x%llx (%08x)\n", what, (unsigned long long)(pc - (uint64_t)g_mem), w);
    std::exit(1);
}
static void call(Ctx* c, uint64_t a) {
    if (a == g_known) {                   // a lifted function: returns with a host return, whatever x30 says
        g_known_calls++;
        c->x[0] += 1000;
        return;
    }
    nxi::run(c, a, g_host);               // not lifted: dispatch_call hands it to the interpreter again
}

// 13: a made-up Eden layout: "module A" is [B+0x400, B+0x500); in Eden's layout the next module starts right after it, here that module
// sits at B+0x600 (the mapping recomp/nxrecomp/program.py Env.pcrel and interp_glue.cpp map_cross_file_pcrel make)
static uint64_t test_pcrel(uint64_t pc, uint64_t t) {
    const uint64_t B = (uint64_t)g_mem;
    if (pc - (B + 0x400) < 0x100 && t - (B + 0x500) < 0x100) return t + 0x100;
    return t;
}

static void put(uint64_t off, std::initializer_list<uint32_t> words) {
    for (uint32_t w : words) { std::memcpy(g_mem + off, &w, 4); off += 4; }
}
static uint32_t b_(uint64_t from, uint64_t to, bool link) { return (link ? 0x94000000u : 0x14000000u) | (uint32_t)(((to - from) >> 2) & 0x3ffffff); }
static uint32_t adr(unsigned rd, int64_t imm) { return 0x10000000u | ((uint32_t)(imm & 3) << 29) | ((uint32_t)((imm >> 2) & 0x7ffff) << 5) | rd; }

static void check(const char* name, uint64_t got, uint64_t want) {
    if (got != want) { std::printf("FAIL %s: 0x%llx, want 0x%llx\n", name, (unsigned long long)got, (unsigned long long)want); g_failures++; }
    else std::printf("ok   %s\n", name);
}

int main() {
    g_mem = (uint8_t*)mmap(nullptr, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    const uint64_t B = (uint64_t)g_mem, RET = 0xdead0000;
    g_known = B + 0x800;
    g_host = {known, call, readable, fail, nullptr};
    const uint32_t RETI = 0xd65f03c0, NOP = 0xd503201f;
    auto addi = [](unsigned imm) { return 0x91000000u | (imm << 10); };   // add x0, x0, #imm

    // 1. a call made by hand (Chore-Less Emu): adr x15, ret_point; b routine ... routine: br x15; the return point returns
    put(0x00, {adr(15, 8), b_(B + 0x04, B + 0x10, false), addi(1), RETI, addi(100), 0xd61f01e0 /* br x15 */});
    // 2. bl to a lifted function, x30 saved around it
    put(0x40, {0xaa1e03e9 /* mov x9, x30 */, b_(B + 0x44, g_known, true), 0xaa0903fe /* mov x30, x9 */, RETI});
    // 3. a tail call (b) into a lifted function: it returns for this code
    put(0x80, {addi(2), b_(B + 0x84, g_known, false)});
    // 4. bl to code that is not lifted (interpreted again, one host frame per guest frame), then a loop with b.ne
    put(0xc0, {0xaa1e03e9, b_(B + 0xc4, B + 0x100, true), 0xaa0903fe, 0xd2800061 /* mov x1, #3 */,
               addi(1), 0xf1000421 /* subs x1, x1, #1 */, 0x54ffffc1 /* b.ne -8 */, RETI});
    put(0x100, {addi(5), RETI});
    // 5. a table of routines reached by a computed br (adr x16, table; add x16, x16, x2, lsl #3; br x16): two words per row
    put(0x140, {adr(16, 0x20), 0x8b020e10 /* add x16, x16, x2, lsl #3 */, 0xd61f0200 /* br x16 */, NOP, NOP, NOP, NOP, NOP,
                addi(10), RETI, addi(20), RETI, addi(30), RETI});
    // 6. ret through another register into a return point (ret x13)
    put(0x200, {adr(13, 12), 0xd65f01a0 /* ret x13 */, NOP, addi(7), RETI});

    // 7. a call made by hand into a lifted function: adr x30, back; b K ... back: add #3; then the real return
    put(0x240, {0xaa1e03e9 /* mov x9, x30 */, adr(30, 8), b_(B + 0x248, g_known, false), addi(3), 0xaa0903fe /* mov x30, x9 */, RETI});
    // 8. entered inside a function after its prologue (a lifted function's computed jump): its epilogue pops the frame and returns
    //    to the original caller, whose address is not the stale x30 the interpreter was entered with
    put(0x280, {addi(4), 0xa8c17bfd /* ldp x29, x30, [sp], #16 */, RETI});
    // 9. a direct b to the address in x30 at entry is a jump, not a return
    put(0x2c0, {addi(1), RETI});

    Ctx c{};
    auto go = [&](uint64_t off, uint64_t x0, uint64_t x2 = 0) { c = Ctx{}; c.x[0] = x0; c.x[2] = x2; c.x[30] = RET; c.x[31] = B + 0xf00; nxi::run(&c, B + off, g_host); return c.x[0]; };
    check("hand-made call: routine then return point", go(0x00, 0), 101);
    g_known_calls = 0;
    check("bl to a lifted function", go(0x40, 0), 1000);
    check("  lifted function called once", g_known_calls, 1);
    check("b into a lifted function (tail call)", go(0x80, 0), 1002);
    check("bl to unlifted code, then a b.ne loop", go(0xc0, 0), 8);
    check("table of routines, row 0", go(0x140, 0, 0), 10);
    check("table of routines, row 2", go(0x140, 0, 2), 30);
    check("ret x13 to a return point", go(0x200, 0), 7);
    check("x30 kept", c.x[30], RET);
    check("hand-made call into a lifted function, then its return point", go(0x240, 0), 1003);
    check("  x30 back", c.x[30], RET);
    {   // 8: the guest frame below SP holds {x29, x30 = the real caller}; entered with x30 = a stale return address of an earlier BL
        c = Ctx{}; c.x[31] = B + 0xf00; c.x[30] = B + 0x2c0;
        const uint64_t frame[2] = {0, 0xcafe0000};
        std::memcpy(g_mem + 0xf00, frame, 16);
        nxi::run(&c, B + 0x280, g_host);
        check("entered mid-function: epilogue returns past the entry frame", c.x[0], 4);
        check("  x30 is the real caller", c.x[30], 0xcafe0000);
    }
    {   // 9: b to ret_to does not return: entered with x30 = B + 0x2c0, code at 0x300 is `b 0x2c0`; 0x2c0 adds 1 and returns to it
        put(0x300, {b_(B + 0x300, B + 0x2c0, false)});
        c = Ctx{}; c.x[31] = B + 0xf00; c.x[30] = B + 0x2c0;
        nxi::run(&c, B + 0x300, g_host);
        check("b to the entry x30 runs that code", c.x[0], 1);
    }
    {   // 11: entered mid-function, epilogue ends in an indirect tail call (`ldp x29, x30, [sp], #16; br x16` to a lifted function)
        put(0x340, {addi(4), 0xa8c17bfd, 0xd61f0200 /* br x16 */});
        c = Ctx{}; c.x[31] = B + 0xf00; c.x[30] = B + 0x2c0; c.x[16] = g_known; g_known_calls = 0;
        const uint64_t frame[2] = {0, 0xcafe0000};
        std::memcpy(g_mem + 0xf00, frame, 16);
        nxi::run(&c, B + 0x340, g_host);
        check("entered mid-function: epilogue tail call runs", c.x[0], 1004);
        check("  lifted function called once", g_known_calls, 1);
    }
    {   // 12: same epilogue, then b to an unlifted leaf without a frame that switches through br x16: not a return
        put(0x380, {addi(4), 0xa8c17bfd, b_(B + 0x388, B + 0x3c0, false)});
        put(0x3c0, {adr(16, 8), 0xd61f0200 /* br x16 */, addi(46), RETI});
        c = Ctx{}; c.x[31] = B + 0xf00; c.x[30] = B + 0x2c0;
        const uint64_t frame[2] = {0, 0xcafe0000};
        std::memcpy(g_mem + 0xf00, frame, 16);
        nxi::run(&c, B + 0x380, g_host);
        check("entered mid-function: unlifted leaf after the epilogue runs", c.x[0], 50);
    }
    {   // 13: PC-relative targets that leave the module follow the Eden layout: bl, adr and ldr (literal) from module A
        put(0x400, {0xaa1e03e9 /* mov x9, x30 */, b_(B + 0x404, B + 0x500, true), 0xaa0903fe /* mov x30, x9 */,
                    adr(1, 0x510 - 0x40c), 0x18000000u | ((uint32_t)((0x520 - 0x410) >> 2) << 5) | 2 /* ldr w2, =[0x520] */, RETI});
        put(0x600, {addi(9), RETI});
        put(0x620, {0x12345678});
        put(0x500, {addi(77), RETI});     // where the unmapped targets would land
        put(0x520, {0x0bad0bad});
        nxi::g_pcrel = test_pcrel;
        go(0x400, 0);
        nxi::g_pcrel = nullptr;
        check("Eden layout: bl to the next module", c.x[0], 9);
        check("Eden layout: adr", c.x[1], B + 0x610);
        check("Eden layout: ldr literal", c.x[2], 0x12345678);
        // b.eq, cbz and tbz out of module A: each lands at its mapped target (B+0x640 adds 5, B+0x540 would add 50)
        put(0x640, {addi(5), RETI});
        put(0x540, {addi(50), RETI});
        auto cond = [](uint64_t from, uint64_t to, uint32_t base) { return base | ((uint32_t)(((to - from) >> 2) & 0x7ffff) << 5); };
        auto tbz = [](uint64_t from, uint64_t to) { return 0x36000000u | ((uint32_t)(((to - from) >> 2) & 0x3fff) << 5) | 3; };   // tbz w3, #0
        put(0x440, {0xeb1f001f /* cmp x0, xzr */, cond(0x444, 0x540, 0x54000000u) /* b.eq */, RETI});
        put(0x460, {cond(0x460, 0x540, 0xb4000000u) | 0 /* cbz x0 */, RETI});
        put(0x480, {tbz(0x480, 0x540), RETI});
        nxi::g_pcrel = test_pcrel;
        check("Eden layout: b.eq", go(0x440, 0), 5);
        check("Eden layout: cbz", go(0x460, 0), 5);
        check("Eden layout: tbz", go(0x480, 0), 5);
        nxi::g_pcrel = nullptr;
    }
    {   // 10: br x30 handed over as a jump: nothing runs
        c = Ctx{}; c.x[30] = B + 0x2c0;
        nxi::run(&c, B + 0x2c0, g_host);
        check("entered at x30: a return", c.x[0], 0);
    }
    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
