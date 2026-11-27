// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts on Linux: /proc/self/exe, /proc/self/status (VmRSS, VmHWM) and getrusage for page faults, sched_getaffinity
// for the CPU count (honours taskset / cgroup cpusets), setenv/getenv.
#include <sched.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <unistd.h>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "nxrt/os/proc.h"

namespace nxrt::os {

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
std::string temp_dir() {
    const char* d = std::getenv("TMPDIR");
    std::string r = d && *d ? d : "/tmp";
    if (r.back() != '/') r += '/';
    return r;
}
void exit_now(int code) { _exit(code); }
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

}  // namespace nxrt::os
