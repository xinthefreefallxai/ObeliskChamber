// SPDX-License-Identifier: GPL-3.0-or-later
// Windows-only helpers of the nxrt::os implementation: UTF-8 to UTF-16, page protections.
#pragma once
#include <windows.h>

#include <string>

#include "nxrt/os/vm.h"

namespace nxrt::os::win {

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
inline DWORD page_protect(Prot p) {
    switch (p) {
        case Prot::None: return PAGE_NOACCESS;
        case Prot::R: return PAGE_READONLY;
        case Prot::RW: return PAGE_READWRITE;
        case Prot::RX: return PAGE_EXECUTE_READ;
        case Prot::RWX: return PAGE_EXECUTE_READWRITE;
        case Prot::X: return PAGE_EXECUTE;
        case Prot::WriteCopy: return PAGE_WRITECOPY;
        case Prot::XWriteCopy: return PAGE_EXECUTE_WRITECOPY;
    }
    return PAGE_NOACCESS;
}
inline Prot prot_of(DWORD protect) {
    switch (protect & 0xFF) {
        case PAGE_READONLY: return Prot::R;
        case PAGE_READWRITE: return Prot::RW;
        case PAGE_WRITECOPY: return Prot::WriteCopy;
        case PAGE_EXECUTE: return Prot::X;
        case PAGE_EXECUTE_READ: return Prot::RX;
        case PAGE_EXECUTE_READWRITE: return Prot::RWX;
        case PAGE_EXECUTE_WRITECOPY: return Prot::XWriteCopy;
        default: return Prot::None;
    }
}

}  // namespace nxrt::os::win
