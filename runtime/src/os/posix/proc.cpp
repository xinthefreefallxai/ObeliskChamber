// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts on Linux: /proc/self/exe, /proc/self/status (VmRSS, VmHWM) and getrusage for page faults, sched_getaffinity
// for the CPU count (honours taskset / cgroup cpusets), setenv/getenv, kill(pid, 0) and flock for the save-data volumes.
#include <dirent.h>
#include <fcntl.h>
#include <link.h>
#include <sched.h>
#include <sys/random.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <string>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "nxrt/os/proc.h"

extern char** environ;

namespace nxrt::os {

uintptr_t exe_image_base() {
    static const uintptr_t base = [] {
        uintptr_t r = 0;
        dl_iterate_phdr(
            [](dl_phdr_info* i, size_t, void* user) {
                uint64_t lo = ~0ull;
                for (int k = 0; k < i->dlpi_phnum; ++k)
                    if (i->dlpi_phdr[k].p_type == PT_LOAD && i->dlpi_phdr[k].p_vaddr < lo) lo = i->dlpi_phdr[k].p_vaddr;
                *static_cast<uintptr_t*>(user) = static_cast<uintptr_t>(i->dlpi_addr + (lo == ~0ull ? 0 : lo));
                return 1;   // the first entry is the main program
            },
            &r);
        return r;
    }();
    return base;
}

std::string exe_path() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}
bool mem_use(MemUse* out) {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return false;
    uint64_t rss = 0, hwm = 0;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (std::sscanf(line, "VmRSS: %llu kB", &kb) == 1) rss = kb * 1024;
        else if (std::sscanf(line, "VmHWM: %llu kB", &kb) == 1) hwm = kb * 1024;
    }
    std::fclose(f);
    struct rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    out->resident = rss;
    out->peak_resident = hwm;
    out->page_faults = static_cast<uint64_t>(ru.ru_minflt + ru.ru_majflt);
    return rss != 0;
}
uint64_t private_bytes() {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return 0;
    uint64_t kb_total = 0;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (std::sscanf(line, "RssAnon: %llu kB", &kb) == 1 || std::sscanf(line, "RssShmem: %llu kB", &kb) == 1) kb_total += kb;
    }
    std::fclose(f);
    return kb_total * 1024;
}
bool system_memory(SystemMem* out) {
    FILE* f = std::fopen("/proc/meminfo", "r");
    if (!f) return false;
    uint64_t total = 0, avail = 0, swap_total = 0, swap_free = 0;
    bool have_avail = false;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (std::sscanf(line, "MemTotal: %llu kB", &kb) == 1) total = kb * 1024;
        else if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) avail = kb * 1024, have_avail = true;
        else if (std::sscanf(line, "SwapTotal: %llu kB", &kb) == 1) swap_total = kb * 1024;
        else if (std::sscanf(line, "SwapFree: %llu kB", &kb) == 1) swap_free = kb * 1024;
    }
    std::fclose(f);
    if (!total || !have_avail) return false;
    out->ram_total = total;
    out->ram_avail = avail;
    out->commit_total = total + swap_total;
    out->commit_avail = avail + swap_free;
    return true;
}
[[noreturn]] void process_terminate(int code) { _exit(code); }
uint32_t cpu_count() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        int n = CPU_COUNT(&set);
        if (n > 0) return static_cast<uint32_t>(n);
    }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<uint32_t>(n) : 1;
}
uint32_t process_id() { return static_cast<uint32_t>(getpid()); }
bool getenv_utf8(const char* name, std::string* out) {
    const char* v = std::getenv(name);
    if (!v) return false;
    *out = v;
    return true;
}
bool setenv_utf8(const char* name, const char* value) { return setenv(name, value, 1) == 0; }

bool unsetenv_utf8(const char* name) { return ::unsetenv(name) == 0; }
std::vector<std::string> environment() {
    std::vector<std::string> out;
    for (char** e = environ; e && *e; ++e) out.emplace_back(*e);
    return out;
}
std::string temp_dir() {
    const char* d = std::getenv("TMPDIR");
    std::string r = d && *d ? d : "/tmp";
    if (r.back() != '/') r += '/';
    return r;
}
void random_bytes(void* out, size_t n) {
    uint8_t* b = static_cast<uint8_t*>(out);
    while (n) {
        ssize_t got = getrandom(b, n, 0);
        if (got <= 0) {
            for (size_t i = 0; i < n; i++) b[i] = static_cast<uint8_t>(rand());   // no entropy source: unreachable in practice
            return;
        }
        b += got;
        n -= static_cast<size_t>(got);
    }
}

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
    std::string path = std::string(tmp && *tmp ? tmp : "/tmp") + "/nxrt_" + name + ".lock";
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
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

[[noreturn]] void exit_process(int code) { _exit(code); }

}  // namespace nxrt::os
