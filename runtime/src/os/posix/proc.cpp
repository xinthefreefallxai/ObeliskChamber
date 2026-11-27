// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts on Linux: /proc/self/exe, /proc/self/status (VmRSS, VmHWM) and getrusage for page faults, sched_getaffinity
// for the CPU count (honours taskset / cgroup cpusets), setenv/getenv, kill(pid, 0) and flock for the save-data volumes.
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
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

bool process_alive(uint32_t pid) {
    if (kill(static_cast<pid_t>(pid), 0) == 0) return true;
    return errno == EPERM;   // exists, but belongs to someone else (Windows: ERROR_ACCESS_DENIED counts as alive too)
}

void terminate_process(int exit_code) { _exit(exit_code); }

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

}  // namespace nxrt::os
