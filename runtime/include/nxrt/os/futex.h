// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os futex: wait on a 32-bit word until it changes (WaitOnAddress / FUTEX_WAIT_PRIVATE) and wake waiters. Spurious wake-ups are
// allowed: callers re-check their condition in a loop.
#pragma once
#include <atomic>
#include <cstdint>

namespace nxrt::os {

// Blocks while *addr == expected, up to timeout_ms (UINT32_MAX: forever). Returns false on timeout.
bool futex_wait(const std::atomic<uint32_t>* addr, uint32_t expected, uint32_t timeout_ms);
void futex_wake_one(const std::atomic<uint32_t>* addr);
void futex_wake_all(const std::atomic<uint32_t>* addr);

}  // namespace nxrt::os
