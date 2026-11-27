// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory counters, CPU count, process id, environment.
#include <vector>
#include <filesystem>
#include <string>

#include "nxrt/os/proc.h"
#include "test_framework.h"
NXTEST_GROUP(os_proc)

using namespace nxrt::os;

NXTEST(exe_path_names_this_binary) {
    std::string p = exe_path();
    CHECK(!p.empty());
    CHECK(std::filesystem::exists(std::filesystem::path(std::u8string(p.begin(), p.end()))));
    CHECK(p.find("nxrt_os_tests") != std::string::npos);
}

NXTEST(memory_use) {
    MemUse m{};
    REQUIRE(mem_use(&m));
    CHECK(m.resident > (1u << 20));
    CHECK(m.peak_resident >= m.resident / 2);
    CHECK(m.page_faults > 0);
}

NXTEST(cpus_and_pid) {
    CHECK(cpu_count() >= 1);
    CHECK(process_id() != 0);
}

NXTEST(environment) {
    std::string v;
    CHECK(!getenv_utf8("NXRT_OS_TEST_UNSET_VAR", &v));
    REQUIRE(setenv_utf8("NXRT_OS_TEST_VAR", "value 1"));
    REQUIRE(getenv_utf8("NXRT_OS_TEST_VAR", &v));
    CHECK(v == "value 1");
    REQUIRE(setenv_utf8("NXRT_OS_TEST_VAR", "value 2"));   // overwrites
    REQUIRE(getenv_utf8("NXRT_OS_TEST_VAR", &v));
    CHECK(v == "value 2");
}

[[gnu::noinline]] static int image_probe() { return 7; }
NXTEST(exe_image_base_precedes_the_code) {
    const uintptr_t base = exe_image_base();
    const uintptr_t fn = reinterpret_cast<uintptr_t>(&image_probe);
    CHECK(base != 0);
    CHECK(fn > base && fn - base < 0xFFFFFFFFull);   // the offset of a function from the image base fits dispatch.cpp's 32-bit table
    CHECK_EQ(image_probe(), 7);
}

NXTEST(private_and_system_memory) {
    const uint64_t before = private_bytes();
    CHECK(before > 0);
    std::vector<char> big(64u << 20, 1);   // touched: resident anonymous memory
    CHECK(private_bytes() >= before + (48u << 20));
    SystemMem sm;
    REQUIRE(system_memory(&sm));
    CHECK(sm.ram_total >= sm.ram_avail && sm.ram_avail > 0);
    CHECK(sm.commit_total >= sm.ram_total);
    CHECK(big[1000] == 1);
}
