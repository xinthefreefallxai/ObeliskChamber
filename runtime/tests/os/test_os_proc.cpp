// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory counters, CPU count, process id, environment.
#include <filesystem>
#include <string>
#include <vector>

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

NXTEST(cpu_topology_and_affinity) {
    int others = -1;
    std::vector<CpuCore> cores = cpu_cores(&others);
    CHECK(others >= 0);
    REQUIRE(!cores.empty());
    uint64_t all = 0;
    for (const CpuCore& c : cores) {
        CHECK(c.mask != 0);
        CHECK_EQ(all & c.mask, uint64_t(0));   // a logical CPU belongs to one core
        all |= c.mask;
    }
    const uint64_t proc = process_affinity();
    CHECK(proc != 0);
    CHECK((proc & all) != 0);
    // restricting to the current CPU set again changes nothing
    CHECK(process_set_affinity(proc));
    CHECK_EQ(process_affinity(), proc);
}

NXTEST(named_lock_excludes_a_second_holder) {
    void *a = nullptr, *b = nullptr;
    CHECK_EQ(named_lock_acquire("nxrt_test_lock_b1", &a), 1);
    CHECK_EQ(named_lock_acquire("nxrt_test_lock_b1", &b), 0);   // held (by this process, through another descriptor)
    named_lock_release(a);
    CHECK_EQ(named_lock_acquire("nxrt_test_lock_b1", &b), 1);
    named_lock_release(b);
}
