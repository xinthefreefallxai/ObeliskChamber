// SPDX-License-Identifier: GPL-3.0-or-later
// [prof] submit_timeline (measurement only, off by default): a per-submission timeline of a window of presents, written to a CSV file, to
// find where the GPU is idle at 4K (between submissions, at the frame boundary, around the present) and whether it waited for the CPU
// (a submission handed over after the GPU ran dry) or for something else (a semaphore: the swapchain acquire, the async queue).
// Each game submission: when main queued it, when the render thread began and ended recording it, when it went to vkQueueSubmit2, and its
// GPU start and end. Each present: when the render thread entered the present, left the frame limiter, acquired the swapchain image, and
// submitted and presented, and the present command buffer's GPU start and end. CPU times are QueryPerformanceCounter ticks; GPU times are
// GPU ticks, related to QPC ticks by VK_EXT_calibrated_timestamps pairs ("cal" rows; the extension is enabled only when this is on).
// tools/perf/submit_timeline.py reads the file. Keys and columns: runtime/docs/CONFIG_DEV.md.
#pragma once

#include <cstdint>

namespace nxrt::gfx {
class Device;
}

namespace nxrt::gfx::timeline {

bool wanted();              // [prof] submit_timeline > 0 (read once): the device asks for VK_EXT_calibrated_timestamps
bool recording();           // inside the window: callers take their CPU stamps only then
uint64_t cpu_now();         // QueryPerformanceCounter ticks
// Valid only during one guest SyncWait. Even a poll that returns immediately
// must not attribute the next unrelated wait on this thread to the guest.
struct SyncSite {
    inline static thread_local const SyncSite* current = nullptr;
    const SyncSite* previous = current;
    uint64_t serial, lr, timeout;
    SyncSite(uint64_t s, uint64_t address, uint64_t ns) : serial(s), lr(address), timeout(ns) { current = this; }
    ~SyncSite() { current = previous; }
    SyncSite(const SyncSite&) = delete;
    SyncSite& operator=(const SyncSite&) = delete;
};
void serial_wait(uint64_t serial, unsigned age, uint64_t recorded, uint64_t flushed, uint64_t start,
                 uint64_t driver_return, uint64_t end, bool render_thread, bool success);
void queue_idle(uint64_t start, uint64_t end, uint64_t reserved, bool job);
void set_qpc_domain(bool ok);   // the device: VK_EXT_calibrated_timestamps with the QPC domain is enabled
void attach(const Device* dev);   // the NVN back end's device, for calibration (nvn_gpu.cpp init)

// The window: called once per present (render thread) with the presents counter; starts after [prof] submit_timeline_skip presents and
// writes the file after [prof] submit_timeline presents.
void on_present(uint64_t present);

// One game submission, read back when its slot is reused (render thread). gpu0/gpu1: raw GPU ticks of its first and last stamp; inside_idle:
// GPU ticks between its split parts (0 without split_submit_ms). t_enq = 0 when it was made on the render thread itself.
void nvn_submission(uint64_t present, uint64_t serial, uint64_t t_enq, uint64_t t_rec0, uint64_t t_rec1, uint64_t t_sub, uint64_t gpu0,
                    uint64_t gpu1, uint64_t inside_idle, uint32_t parts);

void split_part(uint64_t serial, uint32_t index, uint64_t ready, uint64_t submit, uint64_t returned,
                uint64_t gpu_end, uint64_t gpu_next, bool truncated);

// The present's CPU side, in two halves on the render thread: present_begin (nvn_present.cpp: entered the present, left the frame limiter,
// acquired the swapchain image) and present_end (vk_renderer.cpp end_frame: vkQueueSubmit2 called, vkQueuePresentKHR returned), which
// writes one row keyed by the presents counter and the renderer's frame number.
void present_begin(uint64_t present, uint64_t t_enter, uint64_t t_limited, uint64_t t_acquired);
void present_end(uint64_t frame, uint64_t t_qsubmit, uint64_t t_presented);
uint64_t last_present_submit();   // the stamp present_end got last (submit_batch = frame: the batch went in that vkQueueSubmit2)
// The present command buffer's GPU stamps, read back when the renderer's frame slot is reused.
void present_gpu(uint64_t frame, uint64_t gpu0, uint64_t gpu1);

}  // namespace nxrt::gfx::timeline
