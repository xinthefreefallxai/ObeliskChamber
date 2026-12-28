// SPDX-License-Identifier: GPL-3.0-or-later
// Every pipeline of our own renderer is made here: timed, named in the log when it took 1 ms or more, and answered from one cache for all parts. The
// cache is kept in a file between two runs ([gfx] own_pipeline_cache), so that a driver that threw its own away does not compile everything again.
#pragma once
#include <volk.h>

#include <cstdint>
#include <string>
#include <vector>

#include "nxrt/gfx.h"

namespace nxrt::own {

// The cache of this device. file empty: it is only kept in memory. A file that is damaged, of another driver, of another graphics card or of another
// build of ours is not used, and written anew. So is one that the driver refuses. The game's own file is never taken ([nvn] pipeline_cache). Without open_pipelines, or when it fails, pipelines are made without a cache.
void open_pipelines(gfx::Device& dev, const std::string& file);
bool pipelines_open();
bool pipelines_fresh();                   // save_pipelines has something to write
// Writes the file if there is something new to keep. Any thread, while others make pipelines. False: there was nothing, or it failed and is still to be
// written, or the driver can only give it while none is being made. Throws nothing. leaving: the process ends right after, so nothing is waited for: while
// one is being made, what was written before counts, but a write that has begun is waited for. When a write fails the log says so once, and the next tries
// come after 2 s, 30 s and then every 5 minutes.
bool save_pipelines(bool leaving = false);
bool pipelines_pause();                   // a driver that cannot do both wants to read the cache out: threads of ours begin no other pipeline until then
void close_pipelines();                                                  // saves first. Nobody makes a pipeline any more

// name: what it is for, a text that stays. Null on failure.
VkPipeline create_pipeline(VkDevice d, VkGraphicsPipelineCreateInfo info, const char* name);
VkPipeline create_pipeline(VkDevice d, VkPipelineLayout layout, VkShaderModule compute, const char* name);
// The same if the driver need not compile anything for it, as with one that differs from another only in its vertex formats (NVIDIA). Null: it would
// have to, it cannot tell, or it failed. For a thread that must not wait: a driver that often lets it
// wait is not asked again until open_pipelines.
VkPipeline ready_pipeline(VkDevice d, VkGraphicsPipelineCreateInfo info, const char* name);
// One that differs from another only in its vertex formats costs this driver next to nothing. Measured for NVIDIA; others may put the formats into the shader.
bool formats_come_free();

// A failure for lack of memory is not for good: kPipelineRetry frames later whoever kept it forgets it (Part::try_again) and it is made again.
// While there still is none the renderer waits twice as long each time, up to 9600 frames. Those that failed for another reason are asked for again too.
inline constexpr uint64_t kPipelineRetry = 300;   // a guess, a few seconds. Pictures that there was no memory for wait as long (NotMade in own_targets.h)
bool no_memory(VkResult r);               // notes it for pipelines_short if that is why something else that a start needs could not be made
bool no_memory(const std::exception& e);  // the same for one that was thrown: no memory or no thread
// The same for something that the driver was asked for. It logs what it was and the answer, and keeps both for last_not_made. Any thread.
// shader: it is one, or a pipeline. True: for want of memory.
bool not_made(const char* what, VkResult r, bool shader = false) noexcept;
void name_not_made(const char* what, VkResult r) noexcept;   // for last_not_made alone
struct NotMadeLast {                     // no string: it is asked for when there is no memory
    char text[160] = {};
    bool shader = false;                 // the driver refused it, a shader or a pipeline, and not for want of memory
    bool empty() const { return !text[0]; }
};
NotMadeLast last_not_made();             // since the last call of pipelines_again, "a sampler (VkResult -1)". Empty: nothing failed
// From stop on none is made any more: create_pipeline returns null at once, and that is no lack of memory. For a start that must end soon.
void stop_pipelines(bool stop);
bool pipelines_stopped();
bool pipelines_short();                   // one failed for lack of memory since the last call of pipelines_again
bool short_here();                        // the same for this thread alone, since its last call of this. Also when another thread made it for this one (order)
// Why something has no pipeline. The higher one counts where several things are missing: memory can be there again.
enum Refused : uint8_t { kNotRefused, kForMemory, kByDriver };
inline Refused refused_here() { return short_here() ? kForMemory : kByDriver; }   // of the one that this thread asked for just now, with short_here before it
void pipelines_again();

struct PipelineCounts {
    uint32_t made = 0, kept = 0, slow = 0;   // slow: 1 ms or more. kept: of those made, answered from our cache
    uint32_t unsaid = 0;                     // of those made: the driver does not say whether it had them
    double ms = 0;                           // of all of them together
    uint32_t ready = 0, refused = 0;         // ready_pipeline: made (they are in `made` too), and not
    double ready_ms = 0;                     // the longest of these calls
};
PipelineCounts pipeline_counts();         // since the process began

extern VkResult (*pipeline_result_for_test)(const char* name);           // null outside tests. Anything but VK_SUCCESS: it fails with that. "the file": save_pipelines.
                                                                         // "the kept pipelines": open_pipelines with those of the file
extern void (*locked_cache_for_test)(const char* name);                  // null outside tests. Else the cache cannot be read out while one is being made, and each calls it then
extern bool slow_driver_for_test;         // true: ready_pipeline does not know that NVIDIA's driver answers at once
// For test programs, null elsewhere: what a cache without a file held is put here by close_pipelines, and the next one without a file begins with it.
extern std::vector<char>* pipelines_between_devices_for_test;
}  // namespace nxrt::own
