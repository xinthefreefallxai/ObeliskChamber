// SPDX-License-Identifier: GPL-3.0-or-later
// Placement of the runtime's own busy host threads next to the console core model (notes/threads.md).
//
// The guest threads get ideal processors on the first hardware thread of six physical cores (sched.cpp: console core 0 = main on the
// highest, the job workers next, core 5 on the lowest), with the whole pool as affinity. The render thread (nvn-render, the busiest
// thread of the process) is a plain host thread: Windows gives it an ideal processor of its own choosing, which can be the SMT sibling
// of main's. [sched] render_place moves it:
//   off (default)  leave it to Windows;
//   core5          ideal processor = console core 5's processor (the system-side core: audio and other light threads), affinity the pool;
//   apart          as core5, and its affinity leaves out the physical core of console core 0 (main's), so the two busiest threads never
//                  share a core; main's own affinity is unchanged;
//   <hex mask>     affinity = that mask (ideal = its lowest processor).
// [sched] place_log = 1 logs every registered host thread's ideal processor once the game runs (diagnostic).
// Linux has no ideal processor: placement there sets the affinity only (render_place = core5 / apart / <mask> narrow where the thread may
// run; the ideal processor of the log lines reads -1).
// A placer thread looks for the named threads in the diag registry every 2 s for the first 120 s (the render thread starts with the
// first NVN device), applies the setting once to each, and exits.
#include <cctype>
#include <cstdlib>
#include <string>
#include <thread>
#include <unordered_set>

#include "kernel_internal.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/os/os.h"

namespace nxrt::kernel {
namespace {

// The physical-core mask (all SMT siblings) holding processor `p` of group 0; just that bit when the system cannot say.
uint64_t phys_core_of(int p) {
    for (const os::CpuCore& c : os::cpu_cores())
        if (c.mask >> p & 1) return c.mask;
    return 1ull << p;
}

int low_bit(uint64_t m) {
    for (int b = 0; b < 64; b++)
        if (m >> b & 1) return b;
    return 0;
}

void place(const ThreadRecord& r, const std::string& how, const SchedInfo& si) {
    const int before = os::thread_ideal_processor_by_id(r.host_tid);
    uint64_t aff = si.pool;
    int ideal = -1;
    if (how == "core5" || how == "apart") {
        const int last = si.cores >= 6 ? 5 : si.cores - 1;
        ideal = low_bit(si.host_masks[last]);
        if (how == "apart") aff &= ~phys_core_of(low_bit(si.host_masks[0]));
    } else {
        const uint64_t m = std::strtoull(how.c_str(), nullptr, 16);
        if (m) aff = m, ideal = low_bit(m);
    }
    if (!aff || ideal < 0) {
        NXLOG_W("sched", "render_place = %s: nothing to apply", how.c_str());
        return;
    }
    if (!os::thread_set_affinity_by_id(r.host_tid, aff)) {
        NXLOG_W("sched", "render_place: cannot place %s (tid %u)", r.name.c_str(), r.host_tid);
        return;
    }
    os::thread_set_ideal_processor_by_id(r.host_tid, ideal);
    NXLOG_I("sched", "render_place = %s: %s (tid %u) ideal processor %d -> %d, affinity %llx", how.c_str(), r.name.c_str(), r.host_tid, before,
            os::thread_ideal_processor_by_id(r.host_tid), (unsigned long long)aff);
}

void placer(std::string how, bool log) {
    std::unordered_set<uint32_t> done;
    bool logged = false;
    for (int i = 0; i < 60; i++) {
        os::sleep_for_ms(2000);
        const SchedInfo si = sched_info();
        if (!si.active) return;
        const std::vector<ThreadRecord> recs = diag_threads();
        if (how != "off")
            for (const ThreadRecord& r : recs)
                if (r.name == "nvn-render" && done.insert(r.host_tid).second) place(r, how, si);
        if (log && !logged && i >= 14) {        // ~30 s in: the game's threads and the runtime's pools exist
            logged = true;
            std::string line;
            for (const ThreadRecord& r : recs) {
                const os::Priority prio = os::thread_priority_by_id(r.host_tid);
                char b[96];
                snprintf(b, sizeof b, " %s=%d/%s", r.name.c_str(), os::thread_ideal_processor_by_id(r.host_tid),
                         prio == os::Priority::Normal ? "n" : std::to_string(static_cast<int>(prio)).c_str());
                line += b;
            }
            NXLOG_I("sched", "host threads (name=ideal processor/priority):%s", line.c_str());
        }
        if ((how == "off" || !done.empty()) && (!log || logged)) return;
    }
}

}  // namespace

void install_host_placement() {
    std::string how = config_get_str("sched", "render_place", "off");
    for (char& ch : how) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool log = config_get_bool("sched", "place_log", false);
    if (how == "off" && !log) return;
    std::thread(placer, how, log).detach();
}

}  // namespace nxrt::kernel
