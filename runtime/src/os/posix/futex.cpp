// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os futex on Linux: the futex(2) syscall with FUTEX_WAIT_PRIVATE / FUTEX_WAKE_PRIVATE on the 32-bit word (relative timeout).
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <climits>

#include "nxrt/os/futex.h"

namespace nxrt::os {

bool futex_wait(const std::atomic<uint32_t>* addr, uint32_t expected, uint32_t timeout_ms) {
    timespec ts{};
    timespec* pts = nullptr;
    if (timeout_ms != UINT32_MAX) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = static_cast<long>(timeout_ms % 1000) * 1000000L;
        pts = &ts;
    }
    long r = syscall(SYS_futex, reinterpret_cast<const uint32_t*>(addr), FUTEX_WAIT_PRIVATE, expected, pts, nullptr, 0);
    return !(r == -1 && errno == ETIMEDOUT);
}
void futex_wake_one(const std::atomic<uint32_t>* addr) {
    syscall(SYS_futex, reinterpret_cast<const uint32_t*>(addr), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
void futex_wake_all(const std::atomic<uint32_t>* addr) {
    syscall(SYS_futex, reinterpret_cast<const uint32_t*>(addr), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

}  // namespace nxrt::os
