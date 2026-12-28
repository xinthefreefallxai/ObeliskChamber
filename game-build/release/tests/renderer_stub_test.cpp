// SPDX-License-Identifier: GPL-3.0-or-later
// Link the real release stub to a stand-in for the runtime, without any game files.
#include "fefw_rt_api.h"
#include "fefw_hle_build.h"
#include <cassert>
#include <cstring>

struct NxModule { int unused; };
#define MODULE(name) extern "C" const NxModule nxmod_##name = {}; extern "C" const uint32_t nxmod_##name##_abi = 1
MODULE(main);
MODULE(rtld);
MODULE(sdk);
MODULE(subsdk0);
MODULE(subsdk1);
MODULE(subsdk2);

extern "C" int fefw_rt_main(int, char**, const FefwRtModules* m) {
    assert(fefw_rt_compatible(m));
    assert(std::strcmp(m->main_build, fefw_build::kMainBuild) == 0);
    auto short_stub = *m;
    short_stub.size = offsetof(FefwRtModules, renderer_hooks);
    assert(fefw_rt_compatible(&short_stub) && !fefw_rt_hooks(&short_stub));
    short_stub.size = 4;
    assert(!fefw_rt_compatible(&short_stub));
    auto foreign = *m;
    ++foreign.api;
    assert(!fefw_rt_compatible(&foreign) && !fefw_rt_hooks(&foreign));
    const auto* r = fefw_rt_hooks(m);
    assert(r && !fefw_hooks_problem(*r, m->main_build));
    auto bad = *r;
    --bad.count;
    assert(fefw_hooks_problem(bad, m->main_build));
    bad = *r;
    --bad.size;
    assert(fefw_hooks_problem(bad, m->main_build));
    bad = *r;
    bad.kind[4] = 0;
    assert(fefw_hooks_problem(bad, m->main_build));
    bad = *r;
    bad.pc[3] = bad.pc[2];
    assert(fefw_hooks_problem(bad, m->main_build));
    bad = *r;
    bad.build[0] = '!';
    assert(fefw_hooks_problem(bad, m->main_build));
    bad = *r;
    bad.count = 0;
    std::memcpy(bad.reason, "function changed", sizeof("function changed"));
    assert(std::strcmp(fefw_hooks_problem(bad, m->main_build), "function changed") == 0);
    return 0;
}
