// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os dynamic libraries on Windows: LoadLibraryW (UTF-8 converted), GetProcAddress, FreeLibrary.
#include <windows.h>

#include "nxrt/os/dynlib.h"
#include "win_util.h"

namespace nxrt::os {
namespace {
thread_local DWORD t_err = 0;
}

DynLib* dynlib_open(const std::string& path) {
    std::wstring w = win::widen(path);
    HMODULE m = LoadLibraryW(w.c_str());
    t_err = m ? 0 : GetLastError();
    return reinterpret_cast<DynLib*>(m);
}
DynLib* dynlib_open_module(const std::string& path) {
    std::wstring w = win::widen(path);
    HMODULE m = LoadLibraryExW(w.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    t_err = m ? 0 : GetLastError();
    return reinterpret_cast<DynLib*>(m);
}
void* dynlib_symbol(DynLib* l, const char* name) {
    void* p = reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(l), name));
    t_err = p ? 0 : GetLastError();
    return p;
}
void dynlib_close(DynLib* l) {
    if (l) FreeLibrary(reinterpret_cast<HMODULE>(l));
}
std::string dynlib_error() {
    if (!t_err) return {};
    wchar_t buf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, t_err, 0, buf, 512, nullptr);
    while (n && (buf[n - 1] == L'\n' || buf[n - 1] == L'\r' || buf[n - 1] == L' ')) n--;
    return win::narrow(buf, n) + " (" + std::to_string(t_err) + ")";
}

}  // namespace nxrt::os
