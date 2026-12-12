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
bool unsetenv_utf8(const char* name) { return _wputenv_s(win::widen(name).c_str(), L"") == 0; }   // an empty value removes it
std::vector<std::string> environment() {
    std::vector<std::string> out;
    if (LPWCH env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) out.push_back(win::narrow(p, wcslen(p)));
        FreeEnvironmentStringsW(env);
    }
    return out;
}
std::string temp_dir() {
    std::wstring w(MAX_PATH + 1, L'\0');
    DWORD n = GetTempPathW(static_cast<DWORD>(w.size()), w.data());
    if (n >= w.size()) {
        w.resize(n + 1);
        n = GetTempPathW(static_cast<DWORD>(w.size()), w.data());
    }
    return n ? win::narrow(w.data(), n) : std::string();
}
void random_bytes(void* out, size_t n) {
    using Fn = BOOLEAN(WINAPI*)(PVOID, ULONG);   // RtlGenRandom
    static Fn fn = reinterpret_cast<Fn>(GetProcAddress(LoadLibraryA("advapi32.dll"), "SystemFunction036"));
    if (fn) {
        fn(out, static_cast<ULONG>(n));
    } else {
        uint8_t* b = static_cast<uint8_t*>(out);
        for (size_t i = 0; i < n; i++) b[i] = static_cast<uint8_t>(rand());
    }
}

bool process_alive(uint32_t pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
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


// ---- CPU topology and process-wide scheduling ----
std::vector<CpuCore> cpu_cores(int* other_groups) {
    std::vector<CpuCore> out;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return out;
    std::string buf(len, '\0');
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len))
        return out;
    int others = 0;
    for (DWORD off = 0; off < len;) {
        auto* e = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
        if (e->Size == 0) break;
        if (e->Relationship == RelationProcessorCore && e->Processor.GroupCount >= 1) {
            const GROUP_AFFINITY& g = e->Processor.GroupMask[0];
            if (g.Group == 0) out.push_back({static_cast<uint64_t>(g.Mask), static_cast<int>(e->Processor.EfficiencyClass)});
            else ++others;
        }
        off += e->Size;
    }
    if (other_groups) *other_groups = others;
    return out;
}
uint64_t process_affinity() {
    DWORD_PTR proc = 0, sys = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys)) return 0;
    return static_cast<uint64_t>(proc);
}
bool process_set_affinity(uint64_t cpu_mask) { return SetProcessAffinityMask(GetCurrentProcess(), static_cast<DWORD_PTR>(cpu_mask)) != 0; }
bool process_set_priority(ProcessPriority p) {
    const DWORD cls = p == ProcessPriority::High ? HIGH_PRIORITY_CLASS : p == ProcessPriority::AboveNormal ? ABOVE_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    return SetPriorityClass(GetCurrentProcess(), cls) != 0;
}
int slot_lock_try_acquire(const char* name, void** handle) {
    const std::string full = std::string("Local\\") + name;
    HANDLE m = CreateMutexA(nullptr, FALSE, full.c_str());
    if (!m) return -1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        return 0;
    }
    *handle = m;
    return 1;
}
void slot_lock_release(void* handle) {
    if (handle) CloseHandle(static_cast<HANDLE>(handle));
}

Host host_kind() {
    static const Host h = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") ? Host::Wine : Host::Windows;
    }();
    return h;
}
uint64_t physical_memory_bytes() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    return GlobalMemoryStatusEx(&ms) ? static_cast<uint64_t>(ms.ullTotalPhys) : uint64_t{0};
}

[[noreturn]] void exit_process(int code) {
    ExitProcess(static_cast<UINT>(code));
    for (;;) {}
}

}  // namespace nxrt::os
