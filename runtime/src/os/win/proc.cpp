// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts on Windows: GetModuleFileNameW, GetProcessMemoryInfo (psapi), GetActiveProcessorCount, the wide environment.
#include <windows.h>
#include <psapi.h>
#include <stdlib.h>

#include "nxrt/os/proc.h"
#include "win_util.h"

namespace nxrt::os {

uintptr_t exe_image_base() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

std::string exe_path() {
    std::wstring w(1024, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, w.data(), static_cast<DWORD>(w.size()));
        if (n == 0) return {};
        if (n < w.size()) return win::narrow(w.data(), n);
        w.resize(w.size() * 2);
    }
}
bool mem_use(MemUse* out) {
    PROCESS_MEMORY_COUNTERS pm{};
    pm.cb = sizeof pm;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm)) return false;
    out->resident = pm.WorkingSetSize;
    out->peak_resident = pm.PeakWorkingSetSize;
    out->page_faults = pm.PageFaultCount;
    return true;
}
uint64_t private_bytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof pmc;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc)) return 0;
    return pmc.PrivateUsage ? pmc.PrivateUsage : pmc.PagefileUsage;   // memguard_commit_bytes
}
bool system_memory(SystemMem* out) {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (!GlobalMemoryStatusEx(&ms)) return false;
    out->ram_total = ms.ullTotalPhys;
    out->ram_avail = ms.ullAvailPhys;
    out->commit_total = ms.ullTotalPageFile;
    out->commit_avail = ms.ullAvailPageFile;
    return true;
}
[[noreturn]] void process_terminate(int code) {
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    for (;;) Sleep(1000);
}
uint32_t cpu_count() { return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); }
uint32_t process_id() { return GetCurrentProcessId(); }
bool getenv_utf8(const char* name, std::string* out) {
    std::wstring wn = win::widen(name);
    DWORD n = GetEnvironmentVariableW(wn.c_str(), nullptr, 0);
    if (n == 0) return false;
    std::wstring v(n, L'\0');
    n = GetEnvironmentVariableW(wn.c_str(), v.data(), n);
    *out = win::narrow(v.data(), n);
    return true;
}
bool setenv_utf8(const char* name, const char* value) {
    // _putenv_s updates both the process environment block and the CRT's copy; SetEnvironmentVariableW alone leaves getenv() stale.
    std::wstring wn = win::widen(name), wv = win::widen(value);
    return _wputenv_s(wn.c_str(), wv.c_str()) == 0;
}

bool process_alive(uint32_t pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

void terminate_process(int exit_code) {
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
    for (;;) Sleep(INFINITE);   // not reached: TerminateProcess on the own process does not return
}

struct NamedLock {
    HANDLE m;
};
// A named mutex "nxrt_<name>" shared by every process that asks for the same name.
NamedLock* named_lock_acquire(const std::string& name) {
    const std::wstring w = win::widen("nxrt_" + name);
    HANDLE m = CreateMutexW(nullptr, FALSE, w.c_str());
    if (!m) return nullptr;
    WaitForSingleObject(m, INFINITE);
    return new NamedLock{m};
}
void named_lock_release(NamedLock* l) {
    if (!l) return;
    ReleaseMutex(l->m);
    CloseHandle(l->m);
    delete l;
}

}  // namespace nxrt::os
