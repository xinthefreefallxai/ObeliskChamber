// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os virtual memory on Linux. A reservation is an anonymous PROT_NONE MAP_NORESERVE mapping placed with MAP_FIXED_NOREPLACE (never
// replaces a mapping); commit is mprotect (anonymous pages are zero-filled on first touch); decommit maps fresh PROT_NONE pages over the
// range (drops the contents, keeps the address space). Sections are memfd_create files mapped MAP_SHARED, so several views see the same
// pages. vm_query reads /proc/self/maps: one line is one run, adjacent lines with the same permissions are merged.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "nxrt/os/vm.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

namespace nxrt::os {
namespace {
int prot_flags(Prot p) {
    switch (p) {
        case Prot::None: return PROT_NONE;
        case Prot::R: return PROT_READ;
        case Prot::RW: return PROT_READ | PROT_WRITE;
        case Prot::RX: return PROT_READ | PROT_EXEC;
        case Prot::RWX: return PROT_READ | PROT_WRITE | PROT_EXEC;
    }
    return PROT_NONE;
}
Prot prot_of(bool r, bool w, bool x) {
    if (r && w && x) return Prot::RWX;
    if (r && x) return Prot::RX;
    if (r && w) return Prot::RW;
    if (r) return Prot::R;
    return Prot::None;
}
// Places a mapping at `addr` (0: anywhere) without replacing anything; the kernel may ignore MAP_FIXED_NOREPLACE (before 4.17) and
// return another address, which counts as "taken".
void* map_noreplace(uintptr_t addr, size_t size, int prot, int flags, int fd, off_t off) {
    void* want = reinterpret_cast<void*>(addr);
    void* p = mmap(want, size, prot, flags | (addr ? MAP_FIXED_NOREPLACE : 0), fd, off);
    if (p == MAP_FAILED) return nullptr;
    if (addr && p != want) {
        munmap(p, size);
        return nullptr;
    }
    return p;
}
}  // namespace

size_t page_size() { return static_cast<size_t>(sysconf(_SC_PAGESIZE)); }
size_t alloc_granularity() { return page_size(); }

void* vm_reserve(uintptr_t addr, size_t size) {
    return map_noreplace(addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
}
bool vm_commit(void* addr, size_t size, Prot prot) { return mprotect(addr, size, prot_flags(prot)) == 0; }
bool vm_decommit(void* addr, size_t size) {
    return mmap(addr, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != MAP_FAILED;
}
bool vm_protect(void* addr, size_t size, Prot prot, Prot* old) {
    if (old) {
        VmInfo vi;
        *old = vm_query(addr, &vi) ? vi.prot : Prot::None;
    }
    return mprotect(addr, size, prot_flags(prot)) == 0;
}
bool vm_release(void* base, size_t size) { return munmap(base, size) == 0; }

bool vm_query(const void* addr, VmInfo* out) {
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    uintptr_t run_lo = 0, run_hi = 0;
    char run_perm[5] = {};
    bool have_run = false, found = false;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        char perm[5];
        if (std::sscanf(line, "%lx-%lx %4s", &lo, &hi, perm) != 3) continue;
        if (have_run && run_hi == lo && std::strncmp(perm, run_perm, 3) == 0) {   // the run goes on
            run_hi = hi;
            continue;
        }
        if (have_run && a >= run_lo && a < run_hi) {   // the run holding the address is complete
            found = true;
            break;
        }
        run_lo = lo;
        run_hi = hi;
        std::memcpy(run_perm, perm, 5);
        have_run = true;
        if (a < lo) break;   // the address is in a hole before this mapping
    }
    std::fclose(f);
    if (!found && have_run && a >= run_lo && a < run_hi) found = true;
    if (!found) {   // unmapped address space
        out->base = const_cast<void*>(addr);
        out->size = page_size();
        out->reserved = out->committed = false;
        out->prot = Prot::None;
        return true;
    }
    out->base = reinterpret_cast<void*>(run_lo);
    out->size = run_hi - run_lo;
    out->reserved = true;
    out->prot = prot_of(run_perm[0] == 'r', run_perm[1] == 'w', run_perm[2] == 'x');
    out->committed = out->prot != Prot::None;
    return true;
}

struct Section {
    int fd;
    uint64_t size;
};
Section* section_create(uint64_t size) {
    int fd = memfd_create("nxrt_section", MFD_CLOEXEC);
    if (fd < 0) return nullptr;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return nullptr;
    }
    return new Section{fd, size};
}
void section_close(Section* s) {
    if (!s) return;
    close(s->fd);
    delete s;
}
void* section_map(Section* s, uint64_t offset, size_t size, uintptr_t addr, Prot prot) {
    return map_noreplace(addr, size, prot_flags(prot), MAP_SHARED, s->fd, static_cast<off_t>(offset));
}
bool section_unmap(void* view, size_t size) { return munmap(view, size) == 0; }

bool vm_read_guarded(const void* src, void* dst, size_t n) {
    iovec l{dst, n}, r{const_cast<void*>(src), n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(n);
}
bool vm_write_guarded(void* dst, const void* src, size_t n) {
    iovec l{const_cast<void*>(src), n}, r{dst, n};
    return process_vm_writev(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(n);
}

}  // namespace nxrt::os
