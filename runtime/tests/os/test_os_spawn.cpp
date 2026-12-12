// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os child processes: arguments, environment, working directory, exit codes, timeouts, kill and captured output. The child is
// this test executable itself in `--child <mode>` form (os_test_main.cpp), so no external tool is needed.
#include <cstdio>
#include <cstring>

#include "nxrt/os/os.h"
#include "test_framework.h"
NXTEST_GROUP(os_spawn)

using namespace nxrt::os;

namespace {
SpawnDesc child(const char* mode) {
    SpawnDesc d;
    d.exe = exe_path();
    d.args = {"--child", mode};
    return d;
}
}  // namespace

NXTEST_CHILD(spawn_echo) {
    std::string v;
    const bool has = getenv_utf8("NXRT_OS_SPAWN_VAR", &v);
    std::printf("args=%d env=%s", argc, has ? v.c_str() : "-");
    return 7;
}
NXTEST_CHILD(spawn_sleep) {
    sleep_for_ms(60000);
    return 0;
}

NXTEST(spawn_exit_code_args_env_and_output) {
    SpawnDesc d = child("spawn_echo");
    d.args.push_back("a b");
    d.env = {{"NXRT_OS_SPAWN_VAR", "from parent"}};
    d.capture_stdout = true;
    Process* p = process_spawn(d);
    REQUIRE(p != nullptr);
    int code = -1;
    REQUIRE(process_wait(p, 20000, &code));
    CHECK_EQ(code, 7);
    const std::string out = process_read_output(p, 1000);
    CHECK(out == "args=1 env=from parent");
    process_close(p);
    std::string v;
    CHECK(!getenv_utf8("NXRT_OS_SPAWN_VAR", &v));         // the parent's environment is untouched
}

NXTEST(spawn_timeout_then_kill) {
    Process* p = process_spawn(child("spawn_sleep"));
    REQUIRE(p != nullptr);
    int code = 0;
    CHECK(!process_wait(p, 100, &code));
    process_kill(p);
    CHECK(process_wait(p, 5000, &code));
    CHECK(code != 0);
    process_close(p);
}

NXTEST(spawn_missing_exe_fails) {
    SpawnDesc d;
    d.exe = "/nonexistent/nxrt_no_such_binary";
    CHECK(process_spawn(d) == nullptr);
}

NXTEST(spawn_kill_with_parent_closes_child) {
    SpawnDesc d = child("spawn_sleep");
    d.kill_with_parent = true;
    Process* p = process_spawn(d);
    REQUIRE(p != nullptr);
    process_close(p);       // kills the running child; there is no handle left to check, the test only needs it to return
}
