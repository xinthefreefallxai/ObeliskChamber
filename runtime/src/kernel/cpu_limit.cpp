// SPDX-License-Identifier: GPL-3.0-or-later
// [sched] cpu_limit: the process held to N physical cores for performance tests (nxrt/cpu_limit.h).
#include "nxrt/cpu_limit.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/os/proc.h"

namespace nxrt {
namespace {

constexpr const char* kTag = "sched";

using Core = os::CpuCore;   // its hardware threads in processor group 0 (mask), EfficiencyClass: higher is faster (P-cores above E-cores)

std::atomic<bool> g_active{false};
std::atomic<unsigned> g_threads{0};
std::atomic<int> g_cores{0};

std::vector<Core> cores_of_group0(int* groups) { return os::cpu_cores(groups); }

int popcount64(uint64_t v) {
    int n = 0;
    for (; v; v &= v - 1) ++n;
    return n;
}

}  // namespace

void cpu_limit_apply() {
    const int64_t want = config_get_int("sched", "cpu_limit", 0);
    if (want <= 0) return;
    const bool smt = config_get_bool("sched", "cpu_limit_smt", true);
    std::string kind = config_get_str("sched", "cpu_limit_cores", "fast");
    for (char& c : kind) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool slow = kind == "slow";
    if (kind != "fast" && kind != "slow") NXLOG_W(kTag, "[sched] cpu_limit_cores = %s is not fast or slow: fast", kind.c_str());

    int other_groups = 0;
    std::vector<Core> cores = cores_of_group0(&other_groups);
    const uint64_t proc = os::process_affinity();
    for (Core& c : cores) c.mask &= proc;            // only processors the process may already use
    cores.erase(std::remove_if(cores.begin(), cores.end(), [](const Core& c) { return c.mask == 0; }), cores.end());
    if (cores.empty()) {
        NXLOG_W(kTag, "[sched] cpu_limit = %lld: the processor list is not available, no limit", static_cast<long long>(want));
        return;
    }
    // fastest (or slowest) first; within a class, the lower processor numbers first as Windows numbers them
    std::stable_sort(cores.begin(), cores.end(), [&](const Core& a, const Core& b) { return slow ? a.efficiency < b.efficiency : a.efficiency > b.efficiency; });
    const size_t n = std::min(cores.size(), static_cast<size_t>(want));
    uint64_t mask = 0;
    int kept_eff_min = cores[0].efficiency, kept_eff_max = cores[0].efficiency;
    for (size_t i = 0; i < n; ++i) {
        const uint64_t m = smt ? cores[i].mask : cores[i].mask & (~cores[i].mask + 1);   // one hardware thread: the core's first
        mask |= m;
        kept_eff_min = std::min(kept_eff_min, cores[i].efficiency);
        kept_eff_max = std::max(kept_eff_max, cores[i].efficiency);
    }
    if (!os::process_set_affinity(mask)) {
        NXLOG_W(kTag, "[sched] cpu_limit = %lld: setting the process affinity to %llx failed, no limit", static_cast<long long>(want),
                static_cast<unsigned long long>(mask));
        return;
    }
    g_threads.store(static_cast<unsigned>(popcount64(mask)));
    g_cores.store(static_cast<int>(n));
    g_active.store(true);
    NXLOG_I(kTag, "[sched] cpu_limit = %lld (potato mode): %zu of %zu physical cores (%s, efficiency class %d-%d), %d hardware threads, "
                  "processors %llx of %llx%s",
            static_cast<long long>(want), n, cores.size(), slow ? "slowest first" : "fastest first", kept_eff_min, kept_eff_max,
            popcount64(mask), static_cast<unsigned long long>(mask), static_cast<unsigned long long>(proc),
            other_groups ? " (processor group 0 only)" : "");
}

bool cpu_limit_active() { return g_active.load(std::memory_order_relaxed); }

unsigned host_threads() {
    if (g_active.load(std::memory_order_relaxed)) return std::max(1u, g_threads.load(std::memory_order_relaxed));
    return std::max(1u, std::thread::hardware_concurrency());
}

int host_cores() {
    if (g_active.load(std::memory_order_relaxed)) return g_cores.load(std::memory_order_relaxed);
    int groups = 0;
    const std::vector<Core> c = cores_of_group0(&groups);
    return static_cast<int>(c.size()) + groups;
}

}  // namespace nxrt
