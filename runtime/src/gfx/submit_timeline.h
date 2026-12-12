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
uint64_t cpu_now();         // os::time_ticks: QueryPerformanceCounter ticks on Windows, CLOCK_MONOTONIC ns on Linux
void set_qpc_domain(bool ok);   // the device: VK_EXT_calibrated_timestamps with the host domain (kHostTimeDomain) is enabled
// The Vulkan time domain of cpu_now(): QPC on Windows, CLOCK_MONOTONIC on Linux (VkTimeDomainEXT values, so this header needs no Vulkan).
#ifdef _WIN32
constexpr int kHostTimeDomain = 3;   // VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT
#else
constexpr int kHostTimeDomain = 1;   // VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT
#endif
void attach(const Device* dev);   // the NVN back end's device, for calibration (nvn_gpu.cpp init)

// The window: called once per present (render thread) with the presents counter; starts after [prof] submit_timeline_skip presents and
// writes the file after [prof] submit_timeline presents.
void on_present(uint64_t present);

// One game submission, read back when its slot is reused (render thread). gpu0/gpu1: raw GPU ticks of its first and last stamp; inside_idle:
// GPU ticks between its split parts (0 without split_submit_ms). t_enq = 0 when it was made on the render thread itself.
void nvn_submission(uint64_t present, uint64_t serial, uint64_t t_enq, uint64_t t_rec0, uint64_t t_rec1, uint64_t t_sub, uint64_t gpu0,
                    uint64_t gpu1, uint64_t inside_idle, uint32_t parts);

// The present's CPU side, in two halves on the render thread: present_begin (nvn_present.cpp: entered the present, left the frame limiter,
// acquired the swapchain image) and present_end (vk_renderer.cpp end_frame: vkQueueSubmit2 called, vkQueuePresentKHR returned), which
// writes one row keyed by the presents counter and the renderer's frame number.
void present_begin(uint64_t present, uint64_t t_enter, uint64_t t_limited, uint64_t t_acquired);
void present_end(uint64_t frame, uint64_t t_qsubmit, uint64_t t_presented);
uint64_t last_present_submit();   // the stamp present_end got last (submit_batch = frame: the batch went in that vkQueueSubmit2)
// The present command buffer's GPU stamps, read back when the renderer's frame slot is reused.
void present_gpu(uint64_t frame, uint64_t gpu0, uint64_t gpu1);

}  // namespace nxrt::gfx::timeline
