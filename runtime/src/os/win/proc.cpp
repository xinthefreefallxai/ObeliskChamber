// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes on Windows: OpenProcess for liveness, a named mutex for the lock.
#include <windows.h>

#include "nxrt/os/proc.h"
#include "win_util.h"

namespace nxrt::os {

uint32_t process_id() { return GetCurrentProcessId(); }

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

}  // namespace nxrt::os
