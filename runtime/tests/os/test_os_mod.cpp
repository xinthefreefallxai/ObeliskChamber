// SPDX-License-Identifier: GPL-3.0-or-later
// Code mods on the nxrt::os layer: a shared object built with NXMOD_EXPORT (tests/os_fixtures/test_mod.cpp) is loaded by its absolute path with
// dynlib_open_module (what services/mods_dll.cpp load_one does), its exports are found and called with a NxModApi table, and a symbol it does
// not export stays hidden. The rest of load_one (hooks, frame callbacks, the RomFS edits) needs the whole runtime: phase C.
#include <cstring>
#include <string>

#include "nxrt/mod_api.h"
#include "nxrt/os/dynlib.h"
#include "test_framework.h"
NXTEST_GROUP(os_mod)

using namespace nxrt::os;

namespace {
std::string g_logged;
void test_log(const NxModApi*, int, const char* text) { g_logged = text; }
}  // namespace

NXTEST(load_mod_and_call_exports) {
    DynLib* l = dynlib_open_module(NXRT_TEST_MOD_PATH);
    REQUIRE(l != nullptr);
    auto init = reinterpret_cast<NxModInitFn>(dynlib_symbol(l, "nxmod_init"));
    auto early = reinterpret_cast<NxModEarlyFn>(dynlib_symbol(l, "nxmod_early"));
    REQUIRE(init != nullptr);
    REQUIRE(early != nullptr);
    CHECK(dynlib_symbol(l, "_ZN12_GLOBAL__N_116helper_not_exportedEi") == nullptr);   // hidden by -fvisibility=hidden
    NxModApi api;
    std::memset(&api, 0, sizeof api);
    api.version = NXMOD_API_VERSION;
    api.size = sizeof(NxModApi);
    api.log = &test_log;
    CHECK_EQ(early(&api, ""), 0);
    const std::string expect = std::to_string(NXMOD_API_VERSION);
    CHECK_EQ(init(&api, expect.c_str()), 0);   // returns version - atoi(mod_dir): 0 here
    CHECK(g_logged == "test mod started");
    NxModApi small = api;
    small.size = 4;
    CHECK_EQ(init(&small, "0"), 100);          // the entry point checks the table size
    dynlib_close(l);
}

NXTEST(module_that_is_not_there) {
    CHECK(dynlib_open_module("/nonexistent/nxrt_no_such_mod.so") == nullptr);
    CHECK(!dynlib_error().empty());
}
