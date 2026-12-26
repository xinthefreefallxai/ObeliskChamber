// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes on Linux: kill(pid, 0) for liveness, flock(2) on a file in the temp folder for the lock.
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#include "nxrt/os/proc.h"

namespace nxrt::os {

uint32_t process_id() { return static_cast<uint32_t>(getpid()); }

bool process_alive(uint32_t pid) {
    if (kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;   // exists, but belongs to someone else (Windows: ERROR_ACCESS_DENIED counts as alive too)
}

struct NamedLock {
    int fd;
};
// flock(2) on /tmp/nxrt_<name>.lock (or $TMPDIR): the kernel drops it when the process dies, as it does a Windows mutex.
NamedLock* named_lock_acquire(const std::string& name) {
    const char* tmp = std::getenv("TMPDIR");
    const std::string path = std::string(tmp && *tmp ? tmp : "/tmp") + "/nxrt_" + name + ".lock";
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return nullptr;
    while (flock(fd, LOCK_EX) != 0) {
        if (errno != EINTR) {
            close(fd);
            return nullptr;
        }
    }
    return new NamedLock{fd};
}
void named_lock_release(NamedLock* l) {
    if (!l) return;
    flock(l->fd, LOCK_UN);   // the lock file stays: removing it would let two processes lock two different files
    close(l->fd);
    delete l;
}

// ---- CPU topology and process-wide scheduling ----
namespace {
bool read_file(const std::string& path, std::string* out) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[512];
    out->clear();
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out->append(buf, n);
    std::fclose(f);
    while (!out->empty() && (out->back() == '\n' || out->back() == ' ')) out->pop_back();
    return true;
}
// "0-3,8,10-11" -> bit mask (CPUs below 64 only)
uint64_t parse_cpu_list(const std::string& s) {
    uint64_t m = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        const std::string tok = s.substr(i, j - i);
        const size_t dash = tok.find('-');
        const long lo = std::atol(tok.c_str());
        const long hi = dash == std::string::npos ? lo : std::atol(tok.c_str() + dash + 1);
        for (long k = lo; k <= hi; ++k)
            if (k >= 0 && k < 64) m |= 1ull << k;
        i = j + 1;
    }
    return m;
}
}  // namespace

std::vector<CpuCore> cpu_cores(int* other_groups) {
    if (other_groups) *other_groups = 0;
    std::vector<CpuCore> out;
    uint64_t seen = 0;
    std::string v;
    // hybrid Intel CPUs list their E-cores under cpu_atom; ARM big.LITTLE gives each CPU a capacity
    uint64_t atom = 0;
    if (read_file("/sys/devices/cpu_atom/cpus", &v)) atom = parse_cpu_list(v);
    const bool hybrid = atom != 0;
    const long ncpu = sysconf(_SC_NPROCESSORS_CONF);
    for (long c = 0; c < ncpu && c < 64; ++c) {
        if (seen >> c & 1) continue;
        const std::string base = "/sys/devices/system/cpu/cpu" + std::to_string(c) + "/";
        if (!read_file(base + "topology/thread_siblings_list", &v) && !read_file(base + "topology/core_cpus_list", &v)) {
            if (!read_file(base + "online", &v) && c != 0) continue;   // not present
            v = std::to_string(c);
        }
        uint64_t mask = parse_cpu_list(v);
        if (!mask) mask = 1ull << c;
        seen |= mask;
        int eff = 0;
        if (hybrid) eff = (mask & atom) ? 0 : 1;
        else if (read_file(base + "cpu_capacity", &v)) eff = std::atoi(v.c_str());
        out.push_back({mask, eff});
    }
    if (!hybrid && out.size() > 1) {   // capacities as ranks: 0 for the smallest class, 1 for the next ...
        int lo = out[0].efficiency;
        for (const CpuCore& c : out) lo = c.efficiency < lo ? c.efficiency : lo;
        for (CpuCore& c : out) c.efficiency = c.efficiency > lo ? 1 : 0;
    }
    return out;
}

uint64_t process_affinity() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) != 0) return 0;
    uint64_t m = 0;
    for (int i = 0; i < 64 && i < CPU_SETSIZE; i++)
        if (CPU_ISSET(i, &set)) m |= 1ull << i;
    return m;
}

bool process_set_affinity(uint64_t cpu_mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (cpu_mask >> i & 1) CPU_SET(i, &set);
    bool ok = sched_setaffinity(0, sizeof set, &set) == 0;   // the calling thread, and the threads it makes from now on
    if (DIR* d = opendir("/proc/self/task")) {               // the threads that exist already
        while (dirent* e = readdir(d)) {
            const long tid = std::strtol(e->d_name, nullptr, 10);
            if (tid > 0) sched_setaffinity(static_cast<pid_t>(tid), sizeof set, &set);
        }
        closedir(d);
    }
    return ok;
}

bool process_set_priority(ProcessPriority p) {
    const int nice = p == ProcessPriority::High ? -8 : p == ProcessPriority::AboveNormal ? -3 : 0;
    return setpriority(PRIO_PROCESS, 0, nice) == 0;
}

struct SlotLock {
    int fd;
};
int slot_lock_try_acquire(const char* name, void** handle) {
    std::string dir = "/tmp";
    if (const char* x = std::getenv("XDG_RUNTIME_DIR"); x && *x) dir = x;
    std::string leaf = name;
    for (char& ch : leaf)
        if (ch == '/' || ch == '\\') ch = '_';
    const std::string path = dir + "/nxrt-" + std::to_string(static_cast<unsigned>(getuid())) + "-" + leaf + ".lock";
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int e = errno;
        close(fd);
        return e == EWOULDBLOCK ? 0 : -1;
    }
    *handle = new SlotLock{fd};
    return 1;
}
void slot_lock_release(void* handle) {
    if (!handle) return;
    close(static_cast<SlotLock*>(handle)->fd);   // closing the descriptor drops the flock
    delete static_cast<SlotLock*>(handle);
}

Host host_kind() { return Host::Linux; }

uint64_t physical_memory_bytes() {
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? static_cast<uint64_t>(pages) * static_cast<uint64_t>(size) : 0;
}

}  // namespace nxrt::os
