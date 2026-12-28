// SPDX-License-Identifier: GPL-3.0-or-later
// A submission that the queue refuses for want of memory is handed over a second time, once, after earlier work has finished and given memory back.
// Vulkan allows it: such a refusal leaves the command buffers, all they name, and the semaphores as they were (specification, vkQueueSubmit2; if the
// driver cannot keep to that it has to answer VK_ERROR_DEVICE_LOST). So nothing is waited for or signalled twice. The fence is not named there; the
// present's empty stand-in has always handed the same one over after a refusal. A lost device gets no second try.
#pragma once
#include <chrono>
#include <cstdint>
#include <mutex>

#include "nxrt/gfx.h"
#include "nxrt/log.h"

namespace nxrt::gfx {

// For what is logged about a submission: a line needs memory too, and throws where there is none. That must not reach the caller, who would take work that
// the queue has for work that it never got.
template <class F>
void log_if_possible(F say) noexcept {
    try { say(); } catch (...) {}
}

constexpr uint64_t kSubmitAgainWaitNs = 1'000'000'000;   // the longest wait before the second try

// lock: holds the queue's mutex, on return as well. It is free during the wait: what is waited for may need the queue.
// earlier_work(ns) waits at most that long for what the queue got before; its result only matters if the device is lost.
template <class Wait>
VkResult submit_or_again(VkQueue queue, const VkSubmitInfo2& submit, VkFence fence, std::unique_lock<std::mutex>& lock, const char* what, Wait&& earlier_work) {
    const VkResult first = vkQueueSubmit2(queue, 1, &submit, fence);
    if (first != VK_ERROR_OUT_OF_HOST_MEMORY && first != VK_ERROR_OUT_OF_DEVICE_MEMORY) return first;
    lock.unlock();
    const auto t0 = std::chrono::steady_clock::now();
    const VkResult waited = earlier_work(kSubmitAgainWaitNs);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    lock.lock();
    const VkResult r = waited == VK_ERROR_DEVICE_LOST ? waited : vkQueueSubmit2(queue, 1, &submit, fence);
    log_if_possible([&] {
        NXLOG_W("gfx", "%s: the queue refused it for want of memory (%d); after %.0f ms of waiting for earlier work: %s (%d)", what, static_cast<int>(first), ms,
                r == VK_SUCCESS ? "taken at the second try" : waited == VK_ERROR_DEVICE_LOST ? "the device is lost, no second try" : "refused again", static_cast<int>(r));
    });
    return r;
}

}  // namespace nxrt::gfx
