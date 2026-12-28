// SPDX-License-Identifier: GPL-3.0-or-later
// The pipelines of our own renderer and the file that keeps them (own_pipelines.h).
#include "own_pipelines.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <system_error>
#include <utility>
#include <vector>

#include "nvn/nvn_pipeline.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/own_reading.h"
#include "nxrt/runtime.h"
#include "own_orders.h"
#include "vk_gauges.h"

namespace nxrt::own {
VkResult (*pipeline_result_for_test)(const char* name) = nullptr;
void (*locked_cache_for_test)(const char* name) = nullptr;
bool slow_driver_for_test = false;
std::vector<char>* pipelines_between_devices_for_test = nullptr;
namespace {
constexpr const char* kTag = "own";
namespace be = nvn::be::gpu;

struct Cache {
    std::shared_mutex mutex;              // shared: pipelines are being made. Alone: the cache comes or goes, or an Intel driver reads it out (nvn_pipeline.h)
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::string file;                     // empty: not kept
    std::mutex writes;                    // one writes the file at a time. Taken before `mutex`
    uint64_t bytes = 0, sum = 0;          // what the file holds, as in its Head. For the one who has `writes`
    uint32_t failed = 0;                  // writes in a row
    std::chrono::steady_clock::time_point next{};   // no try before
    std::chrono::steady_clock::time_point pause_after{};   // no pause of our threads before
};
Cache g_cache;
std::atomic<bool> g_fresh{false};          // something is in the cache that its file does not have
std::atomic<bool> g_new{false};            // something was made that the cache did not have when it was opened
std::atomic<uint32_t> g_made{0}, g_kept{0}, g_slow{0}, g_unsaid{0};
std::atomic<uint64_t> g_ns{0};
std::atomic<bool> g_short{false}, g_stopped{false};
std::mutex g_last_mutex;
NotMadeLast g_last;                        // under it
thread_local bool t_short = false;
std::atomic<bool> g_pause{false};
std::atomic<bool> g_asks{false};          // ready_pipeline can ask the driver
std::atomic<bool> g_free_formats{false};  // formats_come_free
std::atomic<int> g_robust{0};             // [gfx] own_robust_reads: 0 off, 1, or 2 where the card has robustBufferAccess2
std::atomic<uint32_t> g_ready{0}, g_refused{0};
std::atomic<uint64_t> g_ready_ns{0};
std::atomic<uint32_t> g_answers{0}, g_late{0};   // to ready_pipeline, but for those out of our cache, and how many of them took longer than kAtOnce
constexpr uint64_t kAtOnce = 4000000;            // ns
thread_local bool t_kept = false;                // the last pipeline that this thread made was in our cache
std::atomic<int> g_making{0};             // right now

// For a stage. What it says of the vertices is what the pipeline says (PipelineDesc::robust_vertices): a driver may take all of it from the stage.
const void* robust_reads() {
    const auto make = [](VkPipelineRobustnessBufferBehavior b) {
        VkPipelineRobustnessCreateInfo r = {VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO};
        r.storageBuffers = r.uniformBuffers = b;
        r.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS;
        return r;
    };
    static const VkPipelineRobustnessCreateInfo one = make(VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS),
                                                two = make(VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_ROBUST_BUFFER_ACCESS_2);
    const int level = g_robust.load(std::memory_order_relaxed);
    return level == 2 ? &two : level == 1 ? &one : nullptr;
}

// In front of the driver's own data, which begins with the card and the driver build.
struct Head {
    char magic[8] = {'O', 'W', 'N', 'P', 'I', 'P', 'E', '1'};
    uint64_t build = 0;                   // of our program: with other shaders the old ones would only pile up
    uint64_t bytes = 0, sum = 0;          // of what follows
};
uint64_t hash(const char* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * 1099511628211ull;
        h ^= h >> 32;
    }
    for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<unsigned char>(p[i])) * 1099511628211ull;
    return h;
}
uint64_t build() { return hash(app_build(), std::strlen(app_build())); }

constexpr size_t kLargest = size_t{256} << 20;   // of a file that is read. Ours has some MB

// The driver's data of the file, or nothing.
std::vector<char> read(const std::string& file, const VkPhysicalDeviceProperties& device) {
    std::vector<char> data = be::pipeline_file_read(file, kLargest);
    if (data.empty()) return data;
    Head h;
    std::string why = "damaged";
    const Head want;
    bool good = data.size() > sizeof h;
    if (good) {
        std::memcpy(&h, data.data(), sizeof h);
        good = !std::memcmp(h.magic, want.magic, sizeof h.magic) && h.bytes == data.size() - sizeof h;
    }
    if (good && h.build != build()) good = false, why = "of another build";
    if (good) data.erase(data.begin(), data.begin() + sizeof h);
    if (good && h.sum != hash(data.data(), data.size())) good = false;
    if (good) good = be::pipeline_cache_check(data, device, &why) == be::PipelineCacheOrigin::loaded;
    if (good) return data;
    NXLOG_I(kTag, "the pipelines kept in %s are not used, they are made anew: %s", file.c_str(), why.c_str());
    return {};
}

bool same_file(const std::string& a, const std::string& b) {
    std::error_code ec, e2;
    if (std::filesystem::equivalent(a, b, ec) && !ec) return true;
    return std::filesystem::absolute(a, ec).lexically_normal() == std::filesystem::absolute(b, e2).lexically_normal() && !ec && !e2;
}

// It cannot be read out while a pipeline is being made.
bool cache_locked() { return locked_cache_for_test || be::pipeline_cache_locked(); }

// save_pipelines, and it may throw. waits: it is not tried soon after a write that failed.
bool save(bool waits) {
    const std::lock_guard one(g_cache.writes);
    if (waits && std::chrono::steady_clock::now() < g_cache.next) return false;
    std::vector<char> data;
    std::string file;
    {
        std::shared_lock many(g_cache.mutex, std::defer_lock);
        std::unique_lock alone(g_cache.mutex, std::defer_lock);
        if (!cache_locked()) many.lock();
        else if (!alone.try_lock()) {     // to wait in the lock would leave those that draw without the cache meanwhile
            const auto now = std::chrono::steady_clock::now();
            if (!waits || now < g_cache.pause_after || !g_fresh || orders_waiting()) return false;
            struct Pause {
                Pause() { g_pause = true; }
                ~Pause() {
                    g_pause = false;
                    g_cache.pause_after = std::chrono::steady_clock::now() + std::chrono::seconds(20);   // also after one that was in vain
                }
            } const pause;                // the threads of ours have no gap between two pipelines, for a minute after a first start
            while (!alone.try_lock()) {
                if (!g_pause || pipelines_stopped() || orders_waiting() || std::chrono::steady_clock::now() - now > std::chrono::seconds(10)) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        if (!g_cache.cache || g_cache.file.empty() || !g_fresh.exchange(false)) return false;
        file = g_cache.file;
        size_t n = 0;
        VkResult r = pipeline_result_for_test ? pipeline_result_for_test("the file") : VK_SUCCESS;
        if (r == VK_SUCCESS) r = vkGetPipelineCacheData(g_cache.device, g_cache.cache, &n, nullptr);
        for (int i = 0; i < 4 && r == VK_SUCCESS; ++i) {
            n += n / 4 + 4096;            // what others add meanwhile
            data.resize(sizeof(Head) + n);
            r = vkGetPipelineCacheData(g_cache.device, g_cache.cache, &n, data.data() + sizeof(Head));
            if (r != VK_INCOMPLETE) break;
            r = VK_SUCCESS;
            data.clear();
        }
        if (r != VK_SUCCESS || data.empty()) {
            g_fresh = true;
            return false;
        }
        data.resize(sizeof(Head) + n);
    }
    Head h;
    h.build = build();
    h.bytes = data.size() - sizeof h;
    h.sum = hash(data.data() + sizeof h, h.bytes);
    std::memcpy(data.data(), &h, sizeof h);
    std::error_code ec;
    if (h.bytes == g_cache.bytes && h.sum == g_cache.sum && std::filesystem::exists(file, ec)) return true;   // a driver that does not say what it had
    if (be::pipeline_file_write(file, data)) {
        g_cache.bytes = h.bytes;
        g_cache.sum = h.sum;
        g_cache.failed = 0;
        return true;
    }
    constexpr std::chrono::seconds kPauses[] = {std::chrono::seconds(2), std::chrono::seconds(30), std::chrono::seconds(300)};
    if (!g_cache.failed) NXLOG_W(kTag, "our pipelines could not be written to %s (disk full, or no right to write there?): the next start may have to make them anew", file.c_str());
    g_cache.next = std::chrono::steady_clock::now() + kPauses[std::min<size_t>(g_cache.failed++, std::size(kPauses) - 1)];
    g_fresh = true;
    return false;
}

// Makes one pipeline by `create`, which gets the cache and the driver's feedback to fill in.
template<class F> VkPipeline make(VkDevice d, const char* name, F create) {
    t_kept = false;
    if (pipelines_stopped()) return VK_NULL_HANDLE;
    VkPipeline p = VK_NULL_HANDLE;
    VkPipelineCreationFeedback feedback = {};
    bool used = false;                    // the cache, and it has a file
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t ticks = hitch_ticks();
    struct Making {
        Making() { ++g_making; }
        ~Making() { --g_making; }
    } const making;
    VkResult r = pipeline_result_for_test ? pipeline_result_for_test(name) : VK_SUCCESS;
    if (r == VK_SUCCESS) {
        struct Compiling {
            Compiling() { be::compiles_in_flight().fetch_add(1, std::memory_order_relaxed); }
            ~Compiling() { be::compiles_in_flight().fetch_sub(1, std::memory_order_relaxed); }
        } const compiling;
        const std::shared_lock lk(g_cache.mutex, std::try_to_lock);      // while it is read out: without it, instead of waiting for that
        const VkPipelineCache cache = lk.owns_lock() && g_cache.device == d ? g_cache.cache : VK_NULL_HANDLE;
        used = cache && !g_cache.file.empty();
        const DiagAt at(name);
        r = create(cache, &feedback, &p);
        if (cache && locked_cache_for_test) locked_cache_for_test(name);
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (hitch_on_render_thread()) hitch_phase_add(kHpRenderPipeline, hitch_ticks() - ticks);
    if (r == VK_PIPELINE_COMPILE_REQUIRED) return VK_NULL_HANDLE;   // ready_pipeline
    if (r != VK_SUCCESS) {
        char what[128];
        std::snprintf(what, sizeof what, "the pipeline for %s", name);
        not_made(what, r, true);
        return VK_NULL_HANDLE;
    }
    vk_gauge_pipelines().add(1);
    const bool valid = feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
    const bool kept = valid && (feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
    t_kept = kept;
    if (!kept && used) g_fresh.store(true, std::memory_order_relaxed);
    if (!kept) g_new.store(true, std::memory_order_relaxed);
    ++g_made;
    g_kept += kept;
    g_unsaid += !valid;
    g_ns += static_cast<uint64_t>(ms * 1e6);
    if (ms >= 1) {
        ++g_slow;
        if (valid)
            NXLOG_I(kTag, "a pipeline took %.1f ms (the driver says %.1f ms, %s our cache): %s", ms, static_cast<double>(feedback.duration) * 1e-6, kept ? "out of" : "not in", name);
        else
            NXLOG_I(kTag, "a pipeline took %.1f ms (the driver does not say if it had it): %s", ms, name);
    }
    return p;
}
}  // namespace

void open_pipelines(gfx::Device& dev, const std::string& file) {
    close_pipelines();
    g_robust = 0;
    if (config_get_bool("gfx", "own_robust_reads", false)) {
        g_robust = dev.features().ubo_robustness;
        if (g_robust.load()) NXLOG_I(kTag, "our shaders read nothing beyond their buffers ([gfx] own_robust_reads)");
        else NXLOG_W(kTag, "[gfx] own_robust_reads does nothing: this driver cannot do it for single pipelines");
    }
    // A cold run neither uses what is kept nor adds to it.
    bool keeps = !file.empty() && config_get_str("gfx", "own_spirv_salt", "").empty();
    std::vector<char> data;
    try {
        if (keeps && same_file(file, config_get_str("nvn", "pipeline_cache", "pipeline_cache.bin"))) {
            NXLOG_W(kTag, "[gfx] own_pipeline_cache names the file of [nvn] pipeline_cache: our pipelines are not kept");
            keeps = false;
        }
        if (keeps) data = read(file, dev.properties());
        std::string why;
        if (file.empty() && pipelines_between_devices_for_test && be::pipeline_cache_check(*pipelines_between_devices_for_test, dev.properties(), &why) == be::PipelineCacheOrigin::loaded)
            data = *pipelines_between_devices_for_test;
    } catch (const std::exception& e) {
        data = {};
        NXLOG_W(kTag, "the pipelines kept in %s could not be read, they are made anew: %s", file.c_str(), e.what());
    }
    const std::lock_guard one(g_cache.writes);
    VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    const std::unique_lock lk(g_cache.mutex);
    VkResult r = pipeline_result_for_test && !data.empty() ? pipeline_result_for_test("the kept pipelines") : VK_SUCCESS;
    if (r == VK_SUCCESS) r = vkCreatePipelineCache(dev.device(), &ci, nullptr, &g_cache.cache);
    if (r != VK_SUCCESS && !data.empty()) {
        NXLOG_W(kTag, "the driver does not take the pipelines kept in %s (VkResult %d), they are made anew", file.c_str(), static_cast<int>(r));
        data.clear();
        ci.initialDataSize = 0;
        ci.pInitialData = nullptr;
        r = vkCreatePipelineCache(dev.device(), &ci, nullptr, &g_cache.cache);
    }
    if (r != VK_SUCCESS) {
        g_cache.cache = VK_NULL_HANDLE;
        NXLOG_W(kTag, "no cache for our pipelines");
        return;
    }
    g_cache.device = dev.device();
    g_asks = dev.features().pipeline_cache_control;
    g_answers = g_late = 0;
    g_free_formats = dev.properties().vendorID == 0x10DE;
    g_cache.file = keeps ? file : "";
    g_cache.bytes = data.size();
    g_cache.sum = data.empty() ? 0 : hash(data.data(), data.size());
    g_cache.failed = 0;
    g_cache.next = g_cache.pause_after = {};
    g_fresh = g_new = false;
    if (!g_cache.file.empty()) NXLOG_I(kTag, "pipelines kept from earlier runs: %zu KB in %s", data.size() / 1024, file.c_str());
}

bool pipelines_open() {
    const std::shared_lock lk(g_cache.mutex);
    return g_cache.cache != VK_NULL_HANDLE;
}

bool pipelines_fresh() { return g_fresh.load(std::memory_order_relaxed); }

static bool save_now(bool leaving, bool waits) {
    if (leaving) g_pause = false;         // one that waits for its turn gives up
    if (leaving && g_making.load()) return false;
    if (!pipelines_fresh()) {
        if (leaving) { const std::lock_guard one(g_cache.writes); }   // one that has begun ends first
        return false;
    }
    try {
        return save(waits);
    } catch (const std::exception& e) {   // no memory for the copy. The thread that saves and the end of the program have nobody who catches it
        g_fresh = true;
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) NXLOG_W(kTag, "our pipelines could not be kept, it is tried again: %s", e.what());
        return false;
    }
}

bool pipelines_pause() { return g_pause.load(std::memory_order_relaxed); }
bool save_pipelines(bool leaving) { return save_now(leaving, !leaving); }

void close_pipelines() {
    save_now(false, false);
    const std::unique_lock lk(g_cache.mutex);
    if (std::vector<char>* const next = pipelines_between_devices_for_test; next && g_cache.cache && g_cache.file.empty() && g_new) {
        size_t n = 0;
        std::vector<char> data;
        if (vkGetPipelineCacheData(g_cache.device, g_cache.cache, &n, nullptr) == VK_SUCCESS) data.resize(n);
        if (n && vkGetPipelineCacheData(g_cache.device, g_cache.cache, &n, data.data()) == VK_SUCCESS) {
            data.resize(n);
            *next = std::move(data);
        }
    }
    if (g_cache.cache) vkDestroyPipelineCache(g_cache.device, g_cache.cache, nullptr);
    g_cache.cache = VK_NULL_HANDLE;
    g_cache.device = VK_NULL_HANDLE;
    g_cache.file.clear();
    g_fresh = false;
}

VkPipeline create_pipeline(VkDevice d, VkGraphicsPipelineCreateInfo info, const char* name) {
    return make(d, name, [&](VkPipelineCache cache, VkPipelineCreationFeedback* f, VkPipeline* p) {
        VkPipelineCreationFeedbackCreateInfo fi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, info.pNext, f, 0, nullptr};
        info.pNext = &fi;
        VkPipelineShaderStageCreateInfo stages[2];
        if (const void* robust = robust_reads(); robust && info.stageCount <= std::size(stages)) {
            std::copy_n(info.pStages, info.stageCount, stages);
            for (uint32_t i = 0; i < info.stageCount; ++i)
                if (!stages[i].pNext) stages[i].pNext = robust;
            info.pStages = stages;
        }
        return vkCreateGraphicsPipelines(d, cache, 1, &info, nullptr, p);
    });
}

VkPipeline ready_pipeline(VkDevice d, VkGraphicsPipelineCreateInfo info, const char* name) {
    // Where the driver locks its cache while it compiles, even the question would wait for that.
    if (!g_asks.load(std::memory_order_relaxed) || pipeline_result_for_test || (g_making.load() && cache_locked())) return VK_NULL_HANDLE;
    info.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    const auto t0 = std::chrono::steady_clock::now();
    const VkPipeline p = create_pipeline(d, info, name);
    const auto ns = static_cast<uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - t0).count());
    ++(p ? g_ready : g_refused);
    if (!p && ns >= 1000000) NXLOG_I(kTag, "the driver took %.1f ms to say that a pipeline is not ready: %s", static_cast<double>(ns) * 1e-6, name);
    for (uint64_t was = g_ready_ns.load(); was < ns && !g_ready_ns.compare_exchange_weak(was, ns);) {}
    // Intel's driver compiles all the same, about 30 ms while somebody waits. Then it is not asked any more, and all are made on the threads for that.
    // One late answer can be the PC's, and a few among many too: it takes two, and a quarter of all. NVIDIA's answers at once: a late one there (17 ms once)
    // was a busy PC's.
    if (!t_kept && (!formats_come_free() || slow_driver_for_test)) {
        const uint32_t all = ++g_answers, late = ns > kAtOnce ? ++g_late : 0;
        if (late >= 2 && late * 4 >= all && g_asks.exchange(false))
            NXLOG_I(kTag, "this driver takes long to say whether a pipeline is ready (%.1f ms now): it is not asked any more", static_cast<double>(ns) * 1e-6);
    }
    return p;
}

bool formats_come_free() { return g_free_formats.load(std::memory_order_relaxed); }

VkPipeline create_pipeline(VkDevice d, VkPipelineLayout layout, VkShaderModule compute, const char* name) {
    if (!layout || !compute) return VK_NULL_HANDLE;
    return make(d, name, [&](VkPipelineCache cache, VkPipelineCreationFeedback* f, VkPipeline* p) {
        const VkPipelineCreationFeedbackCreateInfo fi = {VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, nullptr, f, 0, nullptr};
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, &fi};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, robust_reads(), 0, VK_SHADER_STAGE_COMPUTE_BIT, compute, "main", nullptr};
        ci.layout = layout;
        return vkCreateComputePipelines(d, cache, 1, &ci, nullptr, p);
    });
}

void stop_pipelines(bool stop) { g_stopped.store(stop, std::memory_order_relaxed); }
bool pipelines_stopped() { return g_stopped.load(std::memory_order_relaxed); }
bool no_memory(VkResult r) {
    if (r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY) return false;
    g_short.store(true, std::memory_order_relaxed);
    t_short = true;
    return true;
}
bool no_memory(const std::exception& e) {
    const auto* const system = dynamic_cast<const std::system_error*>(&e);
    const bool memory = dynamic_cast<const std::bad_alloc*>(&e) || (system && (system->code() == std::errc::resource_unavailable_try_again || system->code() == std::errc::not_enough_memory));
    return memory && no_memory(VK_ERROR_OUT_OF_HOST_MEMORY);
}
static void name_last(const char* what, VkResult r, bool shader) noexcept {
    const std::lock_guard lk(g_last_mutex);
    std::snprintf(g_last.text, sizeof g_last.text, "%s (VkResult %d)", what, static_cast<int>(r));
    g_last.shader = shader;
}
void name_not_made(const char* what, VkResult r) noexcept { name_last(what, r, false); }
bool not_made(const char* what, VkResult r, bool shader) noexcept {
    const bool memory = no_memory(r);
    name_last(what, r, shader && !memory);
    say_quietly([&] { NXLOG_W(kTag, "%s could not be made (VkResult %d)%s", what, static_cast<int>(r), memory ? ": no memory, it is tried again" : ""); });
    return memory;
}
NotMadeLast last_not_made() {
    const std::lock_guard lk(g_last_mutex);
    return g_last;
}
bool pipelines_short() { return g_short.load(std::memory_order_relaxed); }
bool short_here() { return std::exchange(t_short, false); }
void pipelines_again() {
    g_short.store(false, std::memory_order_relaxed);
    const std::lock_guard lk(g_last_mutex);
    g_last = {};
}
PipelineCounts pipeline_counts() { return {g_made, g_kept, g_slow, g_unsaid, static_cast<double>(g_ns) * 1e-6, g_ready, g_refused, static_cast<double>(g_ready_ns) * 1e-6}; }
}  // namespace nxrt::own
