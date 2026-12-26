// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os virtual memory on Windows: VirtualAlloc/VirtualFree/VirtualProtect/VirtualQuery and file-mapping sections, with the flags
// memory.cpp uses today (MEM_RESERVE + PAGE_NOACCESS, SEC_RESERVE sections, MapViewOfFileEx at a fixed address).
#include <windows.h>

#include <cstring>

#include "nxrt/os/vm.h"
#include "win_util.h"

namespace nxrt::os {

size_t page_size() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize;
}
size_t alloc_granularity() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwAllocationGranularity;
}

void* vm_reserve(uintptr_t addr, size_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size, MEM_RESERVE, PAGE_NOACCESS);   // fails when the range is taken
    if (p && addr && reinterpret_cast<uintptr_t>(p) != addr) {
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    return p;
}
bool vm_commit(void* addr, size_t size, Prot prot) { return VirtualAlloc(addr, size, MEM_COMMIT, win::page_protect(prot)) != nullptr; }
bool vm_decommit(void* addr, size_t size) { return VirtualFree(addr, size, MEM_DECOMMIT) != 0; }
bool vm_protect(void* addr, size_t size, Prot prot, Prot* old) {
    DWORD o = 0;
    if (!VirtualProtect(addr, size, win::page_protect(prot), &o)) return false;
    if (old) *old = win::prot_of(o);
    return true;
}
bool vm_release(void* base, size_t) { return VirtualFree(base, 0, MEM_RELEASE) != 0; }

bool vm_query(const void* addr, VmInfo* out) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    out->base = mbi.BaseAddress;
    out->size = mbi.RegionSize;
    out->reserved = mbi.State != MEM_FREE;
    out->state_committed = mbi.State == MEM_COMMIT;
    out->committed = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    out->prot = out->committed ? win::prot_of(mbi.Protect) : Prot::None;
    return true;
}

struct Section {
    HANDLE h;
};
Section* section_create(uint64_t size) {
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(size >> 32),
                                  static_cast<DWORD>(size & 0xFFFFFFFFu), nullptr);
    return h ? new Section{h} : nullptr;
}
void section_close(Section* s) {
    if (!s) return;
    CloseHandle(s->h);
    delete s;
}
void* section_map(Section* s, uint64_t offset, size_t size, uintptr_t addr, Prot prot) {
    DWORD access = prot == Prot::R ? FILE_MAP_READ : FILE_MAP_ALL_ACCESS;
    if (prot == Prot::RX || prot == Prot::RWX) access |= FILE_MAP_EXECUTE;
    return MapViewOfFileEx(s->h, access, static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset & 0xFFFFFFFFu), size,
                           reinterpret_cast<void*>(addr));
}
bool section_unmap(void* view, size_t) { return UnmapViewOfFile(view) != 0; }

void* section_map_over(Section* s, uint64_t offset, size_t size, void* addr, Prot prot) {
    // Windows cannot map a view over part of a reservation (no placeholders here): the reservation at addr goes, the view takes its place
    if (!VirtualFree(addr, 0, MEM_RELEASE)) return nullptr;
    void* v = section_map(s, offset, size, reinterpret_cast<uintptr_t>(addr), prot);
    if (!v) vm_reserve(reinterpret_cast<uintptr_t>(addr), size);   // put the reservation back
    return v;
}
bool section_unmap_to_reserved(void* view, size_t size) {
    if (!UnmapViewOfFile(view)) return false;
    return vm_reserve(reinterpret_cast<uintptr_t>(view), size) != nullptr;
}

bool vm_prot_at(const void* addr, Prot* out) {
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(addr, &mbi, sizeof mbi) != sizeof mbi) return false;
    const bool committed = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
    *out = committed ? win::prot_of(mbi.Protect) : Prot::None;
    return true;
}
bool vm_readable(const void* p, size_t n) { return !IsBadReadPtr(p, n); }

void vm_flush_code(void* addr, size_t size) { FlushInstructionCache(GetCurrentProcess(), addr, size); }

uint32_t vm_last_error() { return GetLastError(); }
bool vm_error_is_out_of_memory(uint32_t err) {
    return err == ERROR_COMMITMENT_LIMIT || err == ERROR_NOT_ENOUGH_MEMORY || err == ERROR_COMMITMENT_MINIMUM;
}

bool vm_read_guarded(const void* src, void* dst, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dst, n, &got) && got == n;
}
// clang's __try (synchronous SEH, no -fasync-exceptions) only covers calls that may throw, and it knows memcpy never does: with a
// direct memcpy the whole __try was dropped (no __C_specific_handler in the -O2 output), so a bad address crashed instead of returning
// false (Windows ctest, laptop Dec 15: os_vm guarded_copy_survives_bad_addresses SegFault). Calling it through a volatile pointer
// is a call clang cannot see into, so the handler stays and nothing is inlined into the __try body (also under ThinLTO).
static void* (*volatile g_guarded_copy)(void*, const void*, size_t) = std::memcpy;

bool vm_write_guarded(void* dst, const void* src, size_t n) {
    __try {          // a direct store: WriteProcessMemory costs tens of milliseconds for an address in the guest heap
        g_guarded_copy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace nxrt::os
