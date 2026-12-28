// SPDX-License-Identifier: GPL-3.0-or-later
// What a failed case says about exceptions (test_framework.h, throws): the stack of the throw, also when something has caught it since.
#include "test_framework.h"

#include <windows.h>

#include <cstring>
#include <stdexcept>
#include <thread>

NXTEST_GROUP(throws)

namespace {
__declspec(noinline) void thrower() { throw std::length_error("a test"); }
void caught() {
    try {
        thrower();
    } catch (const std::exception&) {
    }
}
// Is one of the frames inside thrower()?
bool names_thrower(const std::string& s) {
    const auto at = reinterpret_cast<uintptr_t>(&thrower) - reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    for (uintptr_t i = 1; i < 256; ++i) {
        char b[32];
        std::snprintf(b, sizeof b, ".exe+0x%llx", static_cast<unsigned long long>(at + i));
        const size_t p = s.find(b), e = p + std::strlen(b);
        if (p != std::string::npos && (s[e] == ' ' || s[e] == '\n')) return true;
    }
    return false;
}
}  // namespace

NXTEST(where_a_caught_one_came_from) {
    CHECK(nxtest::throws().empty());
    caught();
    const std::string s = nxtest::throws();
    CHECK_MSG(s.find("thrown (1 of 1, thread " + std::to_string(GetCurrentThreadId()) + ")") != std::string::npos, s);
    CHECK_MSG(names_thrower(s), s);
}

NXTEST(on_another_thread) {
    unsigned long id = 0;
    std::thread([&] { id = GetCurrentThreadId(), caught(); }).join();
    const std::string s = nxtest::throws();
    CHECK_MSG(s.find("thread " + std::to_string(id) + ")") != std::string::npos && names_thrower(s), s);
}

NXTEST(only_the_last_few) {
    CHECK(nxtest::throws().empty());       // those of the case before are gone
    for (int i = 0; i < 6; ++i) caught();
    const std::string s = nxtest::throws();
    CHECK_MSG(s.find("(2 of 6") == std::string::npos && s.find("(3 of 6") != std::string::npos && s.find("(6 of 6") != std::string::npos, s);
}
