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

// The last three only come back from Windows (vm_query, vm_prot_at, vm_protect's old protection) for pages Windows mapped that way: execute
// only, and copy-on-write (PAGE_WRITECOPY / PAGE_EXECUTE_WRITECOPY), which callers do not treat as plain RW / RWX.
enum class Prot : uint8_t { None, R, RW, RX, RWX, X, WriteCopy, XWriteCopy };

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

// After code was written into executable pages: makes sure no stale instructions run (FlushInstructionCache; Linux __builtin___clear_cache,
// nothing on x86-64).
void vm_flush_code(void* addr, size_t size);

struct VmInfo {
    void* base;        // start of the run of pages around the queried address that share state and protection
    size_t size;       // length of that run
    bool reserved;     // address space is taken (reserved, committed or a section view)
    bool committed;    // pages are accessible (see the POSIX note above)
    Prot prot;         // meaningful when committed
    // The commit state, whatever the protection: Windows MEM_COMMIT (no-access and guard pages included); POSIX the same as reserved (a
    // page there has no commit state of its own: it is backed when touched).
    bool state_committed = false;
};
bool vm_query(const void* addr, VmInfo* out);

// Shared sections. A section's pages are allocated on first touch.
struct Section;
Section* section_create(uint64_t size);
void section_close(Section*);  // views stay mapped until unmapped
// Maps [offset, offset+size) of the section at `addr` (0: anywhere); fails when the range is taken. Returns the view base or nullptr.
// Prot::None maps the view without access (POSIX: PROT_NONE until vm_commit; Windows: the pages of a SEC_RESERVE section are uncommitted
// until vm_commit anyway, and the view itself gets full access): commit them to use them, as memory.cpp's heap does.
void* section_map(Section*, uint64_t offset, size_t size, uintptr_t addr, Prot prot);
bool section_unmap(void* view, size_t size);

// Views inside address space the caller already reserved with vm_reserve. section_map fails there (it never replaces a mapping).
// section_map_over maps [offset, offset+size) of the section over [addr, addr+size), a range inside the caller's *own* reservation
// (POSIX: one MAP_FIXED mmap over our own PROT_NONE pages: atomic, nothing else can take the range meanwhile; Windows: the whole
// reservation starting at addr is released and the view mapped there, as the placeholder-less code did before: not atomic, and addr
// must be the base of a reservation made by vm_reserve). Returns the view base (== addr) or nullptr, leaving the reservation as it was.
void* section_map_over(Section*, uint64_t offset, size_t size, void* addr, Prot prot);
// The reverse: a view made by section_map or section_map_over becomes a reservation again (POSIX: MAP_FIXED PROT_NONE anonymous over it;
// Windows: unmap then vm_reserve at the same address). The range is then free to be committed or mapped over again.
bool section_unmap_to_reserved(void* view, size_t size);

// The platform's error code of the last failed vm_* / section_* call on this thread (GetLastError / errno), for log lines, and whether
// it means the system has no memory left to commit (Windows: ERROR_COMMITMENT_LIMIT, ERROR_NOT_ENOUGH_MEMORY, ERROR_COMMITMENT_MINIMUM;
// POSIX: ENOMEM).
uint32_t vm_last_error();
bool vm_error_is_out_of_memory(uint32_t err);

// Async-signal-safe protection lookup for fault handlers (no allocation, no stdio, no locks): the protection of the page holding addr
// (Prot::None when it is not accessible or not mapped). POSIX: parses /proc/self/maps with raw system calls, so it costs a read of the
// whole table: use it on slow paths only. Windows: VirtualQuery (committed pages without PAGE_GUARD).
bool vm_prot_at(const void* addr, Prot* out);
// [p, p+n) can be read without a fault (IsBadReadPtr == 0 / process_vm_readv): for diagnostics that follow guest frame pointers.
bool vm_readable(const void* p, size_t n);

// Copies memory that may be unmapped or inaccessible without taking the fault in the caller (ReadProcessMemory on ourselves and a store
// under __try on Windows; process_vm_readv / process_vm_writev on ourselves on POSIX). True when all `n` bytes were copied. The write
// unprotects nothing: on POSIX a page that is not writable fails; on Windows a fault handler (write watch) may fix the page first.
bool vm_read_guarded(const void* src, void* dst, size_t n);
bool vm_write_guarded(void* dst, const void* src, size_t n);

}  // namespace nxrt::os
