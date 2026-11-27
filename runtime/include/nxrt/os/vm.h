// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os virtual memory: the host side of the guest address space (memory.h: guest pointers are host pointers).
// Design: a *reservation* is address space with no access (VirtualAlloc MEM_RESERVE / mmap PROT_NONE); *commit* makes pages of it
// accessible and zero-filled; *decommit* returns them to reserved. A *section* is shared pageable memory that can be mapped several
// times (CreateFileMapping + MapViewOfFileEx / memfd + MAP_SHARED): the heap views of memory.cpp. No platform types in this header.
// POSIX notes: "committed" is "has any access" (a committed page the guest made inaccessible reads back as reserved); decommit is for
// private memory only (on a section view make the pages Prot::None instead, as memory.cpp heap_decommit does on Windows too).
#pragma once
#include <cstddef>
#include <cstdint>

namespace nxrt::os {

enum class Prot : uint8_t { None, R, RW, RX, RWX };

size_t page_size();          // commit / protect granularity (4 KiB)
size_t alloc_granularity();  // reserve / view granularity (64 KiB on Windows, the page size on Linux)

// Reserves [addr, addr+size) with no access, failing when any of it is taken (never replaces a mapping). addr == 0: anywhere.
// Returns the base, or nullptr.
void* vm_reserve(uintptr_t addr, size_t size);
// Commits pages inside a reservation (zero-filled) with `prot`. Already committed pages keep their contents.
bool vm_commit(void* addr, size_t size, Prot prot);
// Returns committed pages to the reserved state and discards their contents.
bool vm_decommit(void* addr, size_t size);
// Changes the protection of committed pages; `old` (optional) receives the protection of the first page.
bool vm_protect(void* addr, size_t size, Prot prot, Prot* old = nullptr);
// Releases a whole reservation made by vm_reserve (base and size as returned/passed there).
bool vm_release(void* base, size_t size);

struct VmInfo {
    void* base;        // start of the run of pages around the queried address that share state and protection
    size_t size;       // length of that run
    bool reserved;     // address space is taken (reserved, committed or a section view)
    bool committed;    // pages are accessible (see the POSIX note above)
    Prot prot;         // meaningful when committed
};
bool vm_query(const void* addr, VmInfo* out);

// Shared sections. A section's pages are allocated on first touch.
struct Section;
Section* section_create(uint64_t size);
void section_close(Section*);  // views stay mapped until unmapped
// Maps [offset, offset+size) of the section at `addr` (0: anywhere); fails when the range is taken. Returns the view base or nullptr.
void* section_map(Section*, uint64_t offset, size_t size, uintptr_t addr, Prot prot);
bool section_unmap(void* view, size_t size);


// Copies memory that may be unmapped or inaccessible without taking the fault in the caller (ReadProcessMemory on ourselves and a store
// under __try on Windows; process_vm_readv / process_vm_writev on ourselves on POSIX). True when all `n` bytes were copied. The write
// unprotects nothing: on POSIX a page that is not writable fails; on Windows a fault handler (write watch) may fix the page first.
bool vm_read_guarded(const void* src, void* dst, size_t n);
bool vm_write_guarded(void* dst, const void* src, size_t n);

}  // namespace nxrt::os
