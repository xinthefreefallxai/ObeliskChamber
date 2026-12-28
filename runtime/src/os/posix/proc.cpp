// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes on Linux: kill(pid, 0) for liveness, flock(2) on a file in the temp folder for the lock.
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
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

}  // namespace nxrt::os
