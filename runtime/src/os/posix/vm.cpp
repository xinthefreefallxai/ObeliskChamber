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
        case Prot::X: return PROT_EXEC;
        case Prot::WriteCopy: return PROT_READ | PROT_WRITE;               // Windows only; never asked for here
        case Prot::XWriteCopy: return PROT_READ | PROT_WRITE | PROT_EXEC;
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
void vm_flush_code(void* addr, size_t size) {
    __builtin___clear_cache(static_cast<char*>(addr), static_cast<char*>(addr) + size);
}
bool vm_release(void* base, size_t size) { return munmap(base, size) == 0; }

bool vm_query(const void* addr, VmInfo* out) {
    FILE* f = std::fopen("/proc/self/maps", "r");
    if (!f) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    uintptr_t run_lo = 0, run_hi = 0, prev_hi = 0;   // prev_hi: end of the run before the current one (the hole starts there)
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
        prev_hi = have_run ? run_hi : 0;
        run_lo = lo;
        run_hi = hi;
        std::memcpy(run_perm, perm, 5);
        have_run = true;
        if (a < lo) break;   // the address is in a hole before this mapping
    }
    std::fclose(f);
    if (!found && have_run && a >= run_lo && a < run_hi) found = true;
    if (!found) {   // unmapped address space: the whole hole around the address, as VirtualQuery reports a free region
        constexpr uintptr_t kUserEnd = 0x800000000000ull;
        const uintptr_t hole_lo = have_run && a >= run_hi ? run_hi : prev_hi;
        const uintptr_t hole_hi = have_run && a < run_lo ? run_lo : kUserEnd;
        out->base = reinterpret_cast<void*>(hole_lo);
        out->size = hole_hi > hole_lo ? hole_hi - hole_lo : page_size();
        out->reserved = out->committed = out->state_committed = false;
        out->prot = Prot::None;
        return true;
    }
    out->base = reinterpret_cast<void*>(run_lo);
    out->size = run_hi - run_lo;
    out->reserved = out->state_committed = true;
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

void* section_map_over(Section* s, uint64_t offset, size_t size, void* addr, Prot prot) {
    // MAP_FIXED over our own PROT_NONE reservation: one atomic replacement, no window in which the range is free
    void* p = mmap(addr, size, prot_flags(prot), MAP_SHARED | MAP_FIXED, s->fd, static_cast<off_t>(offset));
    return p == MAP_FAILED ? nullptr : p;
}
bool section_unmap_to_reserved(void* view, size_t size) {
    return mmap(view, size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) != MAP_FAILED;
}

// /proc/self/maps with open/read/close only (async-signal-safe), parsed as a stream so no line has to fit a buffer.
bool vm_prot_at(const void* addr, Prot* out) {
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    enum { Lo, Hi, Perm, Rest } st = Lo;
    uintptr_t lo = 0, hi = 0;
    char perm[4] = {};
    int np = 0;
    bool found = false, done = false;
    char buf[1024];
    while (!done) {
        const ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n && !done; i++) {
            const char c = buf[i];
            switch (st) {
                case Lo:
                    if (c == '-') { st = Hi; hi = 0; }
                    else lo = lo * 16 + static_cast<uintptr_t>(c <= '9' ? c - '0' : c - 'a' + 10);
                    break;
                case Hi:
                    if (c == ' ') { st = Perm; np = 0; }
                    else hi = hi * 16 + static_cast<uintptr_t>(c <= '9' ? c - '0' : c - 'a' + 10);
                    break;
                case Perm:
                    if (np < 4) perm[np++] = c;
                    if (np == 4) {
                        if (a >= lo && a < hi) { found = true; done = true; }
                        st = Rest;
                    }
                    break;
                case Rest:
                    if (c == '\n') { st = Lo; lo = 0; }
                    break;
            }
        }
    }
    close(fd);
    if (!found) {
        *out = Prot::None;
        return true;
    }
    *out = prot_of(perm[0] == 'r', perm[1] == 'w', perm[2] == 'x');
    return true;
}

bool vm_readable(const void* p, size_t n) {
    char tmp[256];
    const char* src = static_cast<const char*>(p);
    while (n) {
        const size_t k = n < sizeof tmp ? n : sizeof tmp;
        iovec local{tmp, k}, remote{const_cast<char*>(src), k};
        const ssize_t r = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        if (r < 0) {
            if (errno == EFAULT) return false;
            Prot pr;   // the call is unavailable (seccomp, old kernel): ask the mapping table about the first page
            return vm_prot_at(p, &pr) && pr != Prot::None;
        }
        if (static_cast<size_t>(r) != k) return false;
        src += k;
        n -= k;
    }
    return true;
}

uint32_t vm_last_error() { return static_cast<uint32_t>(errno); }
bool vm_error_is_out_of_memory(uint32_t err) { return err == ENOMEM; }

bool vm_read_guarded(const void* src, void* dst, size_t n) {
    iovec l{dst, n}, r{const_cast<void*>(src), n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(n);
}
bool vm_write_guarded(void* dst, const void* src, size_t n) {
    iovec l{const_cast<void*>(src), n}, r{dst, n};
    return process_vm_writev(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(n);
}

}  // namespace nxrt::os
