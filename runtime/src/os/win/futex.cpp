// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os futex on Windows: WaitOnAddress / WakeByAddressSingle / WakeByAddressAll (synchronization.lib), 4-byte compare.
#include <windows.h>

#include "nxrt/os/futex.h"

#pragma comment(lib, "synchronization.lib")

namespace nxrt::os {

bool futex_wait(const std::atomic<uint32_t>* addr, uint32_t expected, uint32_t timeout_ms) {
    return WaitOnAddress(const_cast<std::atomic<uint32_t>*>(addr), &expected, sizeof expected, timeout_ms == UINT32_MAX ? INFINITE : timeout_ms) != 0 ||
           GetLastError() != ERROR_TIMEOUT;
}
void futex_wake_one(const std::atomic<uint32_t>* addr) { WakeByAddressSingle(const_cast<std::atomic<uint32_t>*>(addr)); }
void futex_wake_all(const std::atomic<uint32_t>* addr) { WakeByAddressAll(const_cast<std::atomic<uint32_t>*>(addr)); }

}  // namespace nxrt::os
