// SPDX-License-Identifier: GPL-3.0-or-later
// Test build of the guest interpreter (runtime/src/core/interp) as a shared library for interp_difftest.py: the runtime functions
// the instruction groups call are stubs that record what was asked.
#include "../../src/core/interp/interp.h"

#include <cstddef>

// A group left out of this build (build.sh NXI_GROUPS=...) decodes nothing; the group's own file overrides these.
namespace nxi {
#define NXI_WEAK(g) __attribute__((weak)) bool exec_##g(Ctx*, uint32_t, uint64_t, Step&) { return false; }
NXI_WEAK(int) NXI_WEAK(ldst) NXI_WEAK(fp) NXI_WEAK(simd_a) NXI_WEAK(simd_b)
}

static uint32_t g_svc = ~0u, g_trapped = 0;

extern "C" {
void guest_svc(Ctx*, uint32_t n) { g_svc = n; }
uint64_t guest_mrs(Ctx*, uint32_t) { return 0; }
void guest_msr(Ctx*, uint32_t, uint64_t) {}
void guest_trap(const char*, uint64_t) { g_trapped = 1; }
void guest_unimpl(uint64_t, uint32_t, const char*) { g_trapped = 1; }
void stx_diag(Ctx*, uint64_t, uint64_t, uint64_t, uint64_t, int) {}
void call_indirect(Ctx*, uint64_t) {}
void host_import(Ctx*, uint32_t) {}
uint64_t nx_small_chunk(uint64_t) { return 0; }

size_t nxi_ctx_size() { return sizeof(Ctx); }
size_t nxi_ctx_off_n() { return offsetof(Ctx, N); }
size_t nxi_ctx_off_fpcr() { return offsetof(Ctx, fpcr); }
// One instruction: 1 decoded, 0 not decoded. flow: 0 next, 1 jump, 2 call, 3 ret; trapped: guest_trap / guest_unimpl was called.
int nxi_step(Ctx* c, uint32_t w, uint64_t pc, int* flow, uint64_t* target, int* trapped, uint32_t* svc) {
    g_svc = ~0u;
    g_trapped = 0;
    nxi::Step s;
    const bool ok = nxi::step(c, w, pc, s);
    *flow = (int)s.flow;
    *target = s.target;
    *trapped = (int)g_trapped;
    *svc = g_svc;
    return ok ? 1 : 0;
}
}
