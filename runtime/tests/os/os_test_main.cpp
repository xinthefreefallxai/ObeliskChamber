// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone driver of nxrt_os_tests: the same case registry and report format as tests/test_main.cpp, without the runtime, the game
// module or the environment the full suite sets up, so the nxrt::os layer can be tested before the rest of the runtime is ported.
#include <cstdio>
#include <cstring>
#include <set>

#include "test_framework.h"

namespace nxtest {
std::vector<Case>& cases() {
    static std::vector<Case> v;
    return v;
}
std::vector<Child>& children() {
    static std::vector<Child> v;
    return v;
}
static thread_local int t_failures = 0;
static thread_local bool t_skipped = false;
void fail(const char* file, int line, const char* expr, const std::string& detail) {
    std::printf("    FAILED %s:%d: %s %s\n", file, line, expr, detail.c_str());
    std::fflush(stdout);
    t_failures++;
}
void skip(const char* why) {
    std::printf("    SKIP: %s\n", why);
    t_skipped = true;
}
}  // namespace nxtest

int main(int argc, char** argv) {
    using namespace nxtest;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2 && !std::strcmp(argv[1], "--list")) {
        std::set<std::string> groups;
        for (auto& c : cases()) groups.insert(c.group);
        for (auto& g : groups) std::printf("%s\n", g.c_str());
        return 0;
    }
    if (argc >= 3 && !std::strcmp(argv[1], "--child")) {
        for (auto& c : children())
            if (!std::strcmp(c.name, argv[2])) return c.fn(argc - 3, argv + 3);
        std::fprintf(stderr, "no child mode %s\n", argv[2]);
        return 90;
    }
    const char* want = argc >= 2 ? argv[1] : "--all";
    const bool all = !std::strcmp(want, "--all");
    int passed = 0, failed = 0, skipped = 0, ran = 0;
    for (auto& c : cases()) {
        std::string full = std::string(c.group) + "." + c.name;
        if (!all && full != want && std::strcmp(c.group, want) != 0) continue;
        ran++;
        t_failures = 0;
        t_skipped = false;
        std::printf("[ RUN  ] %s\n", full.c_str());
        c.fn();
        if (t_failures) {
            failed++;
            std::printf("[ FAIL ] %s (%d check(s) failed)\n", full.c_str(), t_failures);
        } else if (t_skipped) {
            skipped++;
            std::printf("[ SKIP ] %s\n", full.c_str());
        } else {
            passed++;
            std::printf("[  OK  ] %s\n", full.c_str());
        }
    }
    if (!ran) {
        std::printf("no test matches '%s'\n", want);
        return 2;
    }
    std::printf("SUMMARY %s: %d passed, %d failed, %d skipped (of %d)\n", want, passed, failed, skipped, ran);
    return failed ? 1 : 0;
}
