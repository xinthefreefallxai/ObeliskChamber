// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory counters, CPU count, process id, environment.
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
