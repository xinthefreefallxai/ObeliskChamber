// SPDX-License-Identifier: GPL-3.0-or-later
// handle_count() for the leak checks of the gfx tests: Windows kernel handles (GetProcessHandleCount), Linux open file descriptors
// (entries of /proc/self/fd). Only differences between two samples mean anything.
#pragma once
#ifdef _WIN32
#include <windows.h>
#else
#include <filesystem>
#include <system_error>
#endif
#include <cstdint>

namespace gfxtest {

inline uint32_t handle_count() {
#ifdef _WIN32
    DWORD n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return n;
#else
    std::error_code ec;
    uint32_t n = 0;
    for (auto it = std::filesystem::directory_iterator("/proc/self/fd", ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) ++n;
    return n;
#endif
}

}  // namespace gfxtest
