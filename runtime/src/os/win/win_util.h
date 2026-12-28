// SPDX-License-Identifier: GPL-3.0-or-later
// Windows-only helpers of the nxrt::os implementation: UTF-8 to UTF-16.
#pragma once
#include <windows.h>

#include <string>

namespace nxrt::os::win {

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

}  // namespace nxrt::os::win
