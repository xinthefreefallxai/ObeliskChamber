// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory counters, CPU count, process id, environment.
#include <cstring>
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

NXTEST(unsetenv_tempdir_random) {
    std::string v;
    REQUIRE(setenv_utf8("NXRT_OS_TEST_VAR2", "x"));
    REQUIRE(unsetenv_utf8("NXRT_OS_TEST_VAR2"));
    CHECK(!getenv_utf8("NXRT_OS_TEST_VAR2", &v));
    CHECK(unsetenv_utf8("NXRT_OS_TEST_VAR2"));   // already gone
    const std::string t = temp_dir();
    REQUIRE(!t.empty());
    CHECK(t.back() == '/' || t.back() == '\\');
    uint8_t a[32] = {}, b[32] = {};
    random_bytes(a, sizeof a);
    random_bytes(b, sizeof b);
    CHECK(std::memcmp(a, b, sizeof a) != 0);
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

NXTEST(process_alive_and_named_lock) {
    CHECK(process_alive(process_id()));
    CHECK(!process_alive(0x7ffffff0u));   // no such process (above any pid limit)
    // Linux keeps the lock file in $TMPDIR: point it at a folder of its own so that the test leaves nothing behind
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("nxrt_os_lock_" + std::to_string(process_id()));
    std::filesystem::create_directories(dir);
    std::string old_tmp;
    const bool had_tmp = getenv_utf8("TMPDIR", &old_tmp);
    setenv_utf8("TMPDIR", dir.string().c_str());
    NamedLock* l = named_lock_acquire("os_test_lock");
    REQUIRE(l != nullptr);
    named_lock_release(l);
    l = named_lock_acquire("os_test_lock");   // free again
    REQUIRE(l != nullptr);
    named_lock_release(l);
    named_lock_release(nullptr);
    setenv_utf8("TMPDIR", had_tmp ? old_tmp.c_str() : "");
    std::filesystem::remove_all(dir);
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

NXTEST(slot_lock_excludes_a_second_holder) {
    void *a = nullptr, *b = nullptr;
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &a), 1);
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &b), 0);   // held (by this process, through another descriptor)
    slot_lock_release(a);
    CHECK_EQ(slot_lock_try_acquire("nxrt_test_lock_b1", &b), 1);
    slot_lock_release(b);
}
