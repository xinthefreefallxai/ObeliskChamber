// SPDX-License-Identifier: GPL-3.0-or-later
// [prof] submit_timeline: see submit_timeline.h.
#include "submit_timeline.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"

namespace nxrt::gfx::timeline {
namespace {
constexpr const char* kTag = "gfx.timeline";
constexpr uint64_t kCalEvery = 60;        // presents between two calibration pairs
constexpr uint64_t kFlushEvery = 600;     // presents between two writes of the rows gathered

struct Row {
    char kind;          // 's' submission, 'c' present CPU, 'g' present GPU, 'k' calibration
    uint64_t v[12];
};

struct State {
    int64_t frames = 0, skip = 0;
    std::string path;
    bool qpc_domain = false;
    const Device* dev = nullptr;
    std::mutex mu;
    std::vector<Row> rows;
    uint64_t first = 0;     // presents counter at the window's start (0: not started)
    bool done = false;
    bool header = false;    // the file was created and its header written (later writes append)
    size_t written = 0;
};

State& st() {
    static State s;
    static const bool read = [] {
        s.frames = std::max<int64_t>(0, config_get_int("prof", "submit_timeline", 0));
        s.skip = std::max<int64_t>(0, config_get_int("prof", "submit_timeline_skip", 600));
        s.path = config_get_str("prof", "submit_timeline_file", "submit_timeline.csv");
        return true;
    }();
    (void)read;
    return s;
}

std::atomic<bool> g_rec{false};

void push(char kind, std::initializer_list<uint64_t> v) {
    Row r{kind, {}};
    size_t i = 0;
    for (uint64_t x : v)
        if (i < 12) r.v[i++] = x;
    State& s = st();
    std::lock_guard<std::mutex> lk(s.mu);
    s.rows.push_back(r);
}

void calibrate() {
    State& s = st();
    if (!s.qpc_domain || !s.dev || !vkGetCalibratedTimestampsEXT) return;
    VkCalibratedTimestampInfoEXT ci[2] = {{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT}, {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT}};
    ci[0].timeDomain = VK_TIME_DOMAIN_DEVICE_EXT;
    ci[1].timeDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT;
    uint64_t ts[2] = {}, dev_ns = 0;
    if (vkGetCalibratedTimestampsEXT(s.dev->device(), 2, ci, ts, &dev_ns) == VK_SUCCESS) push('k', {ts[0], ts[1], dev_ns});
}

// Writes the rows gathered so far: every kFlushEvery presents and at the window's end, so a run that ends early still leaves its rows.
void write_file(bool last) {
    State& s = st();
    std::vector<Row> rows;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        rows.swap(s.rows);
    }
    FILE* f = std::fopen(s.path.c_str(), s.header ? "a" : "w");
    if (!f) {
        NXLOG_E(kTag, "submit timeline: cannot write %s", s.path.c_str());
        return;
    }
    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    const double period = s.dev ? static_cast<double>(s.dev->timestamp_period_ns()) : 0.0;
    if (!s.header) {
        s.header = true;
        std::fprintf(f, "# submit timeline: CPU = QPC ticks, GPU = GPU ticks; columns by kind in runtime/docs/CONFIG_DEV.md ([prof] submit_timeline)\n");
        std::fprintf(f, "meta,qpf,%lld,gpu_period_ns,%.6f,calibrated,%d,first_present,%llu\n", static_cast<long long>(qpf.QuadPart), period,
                     s.qpc_domain ? 1 : 0, static_cast<unsigned long long>(s.first));
    }
    for (const Row& r : rows) {
        switch (r.kind) {
            case 'w':
            case 'i': {
                const bool wait = r.kind == 'w';
                std::fputs(wait ? "wait" : "idle", f);
                for (unsigned j = 0; j < (wait ? 12u : 4u); ++j)
                    std::fprintf(f, ",%llu", static_cast<unsigned long long>(r.v[j]));
                std::fputc('\n', f);
                break;
            }
            case 's':   // present,serial,t_enq,t_rec0,t_rec1,t_sub,gpu0,gpu1,inside_idle,parts
                std::fprintf(f, "sub,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)r.v[0], (unsigned long long)r.v[1],
                             (unsigned long long)r.v[2], (unsigned long long)r.v[3], (unsigned long long)r.v[4], (unsigned long long)r.v[5],
                             (unsigned long long)r.v[6], (unsigned long long)r.v[7], (unsigned long long)r.v[8], (unsigned long long)r.v[9]);
                break;
            case 'p':
                std::fprintf(f, "part,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                             (unsigned long long)r.v[0], (unsigned long long)r.v[1], (unsigned long long)r.v[2],
                             (unsigned long long)r.v[3], (unsigned long long)r.v[4], (unsigned long long)r.v[5],
                             (unsigned long long)r.v[6], (unsigned long long)r.v[7]);
                break;
            case 'c':   // present,frame,t_enter,t_limited,t_acquired,t_qsubmit,t_presented
                std::fprintf(f, "pcpu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)r.v[0], (unsigned long long)r.v[1],
                             (unsigned long long)r.v[2], (unsigned long long)r.v[3], (unsigned long long)r.v[4], (unsigned long long)r.v[5],
                             (unsigned long long)r.v[6]);
                break;
            case 'g':   // frame,gpu0,gpu1
                std::fprintf(f, "pgpu,%llu,%llu,%llu\n", (unsigned long long)r.v[0], (unsigned long long)r.v[1], (unsigned long long)r.v[2]);
                break;
            default:    // gpu,qpc,max_deviation_ns
                std::fprintf(f, "cal,%llu,%llu,%llu\n", (unsigned long long)r.v[0], (unsigned long long)r.v[1], (unsigned long long)r.v[2]);
                break;
        }
    }
    std::fclose(f);
    s.written += rows.size();
    if (!last) return;
    NXLOG_I(kTag, "submit timeline: %zu rows for presents %llu to %llu written to %s (%s)", s.written, static_cast<unsigned long long>(s.first),
            static_cast<unsigned long long>(s.first + static_cast<uint64_t>(s.frames)), s.path.c_str(),
            s.qpc_domain ? "GPU times calibrated to QPC" : "no calibrated timestamps: GPU and CPU times cannot be lined up");
}
}  // namespace

bool wanted() { return st().frames > 0; }
bool recording() { return g_rec.load(std::memory_order_relaxed); }

void serial_wait(uint64_t serial, unsigned age, uint64_t recorded, uint64_t flushed, uint64_t start,
                 uint64_t driver_return, uint64_t end, bool render_thread, bool success) {
    if (!recording()) return;
    const auto* site = SyncSite::current;
    if (site && site->serial != serial) site = nullptr;
    push('w', {serial, age, recorded, flushed, start, driver_return, end, GetCurrentThreadId(), render_thread,
               success, site ? site->lr : 0, site ? site->timeout : 0});
}
void queue_idle(uint64_t start, uint64_t end, uint64_t reserved, bool job) {
    if (recording()) push('i', {start, end, reserved, job});
}

uint64_t cpu_now() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart);
}

void set_qpc_domain(bool ok) { st().qpc_domain = ok; }
void attach(const Device* dev) { st().dev = dev; }

void on_present(uint64_t present) {
    State& s = st();
    if (s.frames <= 0 || s.done) return;
    if (!s.first) {
        if (present < static_cast<uint64_t>(s.skip) + 1) return;
        s.first = present;
        NXLOG_I(kTag, "submit timeline on: recording presents %llu to %llu (%s)", static_cast<unsigned long long>(present),
                static_cast<unsigned long long>(present + static_cast<uint64_t>(s.frames)),
                s.qpc_domain ? "VK_EXT_calibrated_timestamps, QPC domain" : "no calibrated timestamps");
        calibrate();
        g_rec.store(true, std::memory_order_relaxed);
        return;
    }
    const uint64_t n = present - s.first;
    if (n % kCalEvery == 0) calibrate();
    if (n % kFlushEvery == 0) write_file(false);
    // a few presents past the window so the last submissions and present stamps are read back (slots are reused a few frames later)
    if (n >= static_cast<uint64_t>(s.frames)) g_rec.store(false, std::memory_order_relaxed);
    // submissions are read back when their slot is reused (36 slots: up to ~36 presents later in a quiet scene)
    if (n >= static_cast<uint64_t>(s.frames) + 64) {
        calibrate();
        s.done = true;
        write_file(true);
    }
}

void split_part(uint64_t serial, uint32_t index, uint64_t ready, uint64_t submit, uint64_t returned,
                uint64_t gpu_end, uint64_t gpu_next, bool truncated) {
    push('p', {serial, index, ready, submit, returned, gpu_end, gpu_next, uint64_t(truncated)});
}

void nvn_submission(uint64_t present, uint64_t serial, uint64_t t_enq, uint64_t t_rec0, uint64_t t_rec1, uint64_t t_sub, uint64_t gpu0,
                    uint64_t gpu1, uint64_t inside_idle, uint32_t parts) {
    if (!t_rec0) return;   // recorded outside the window (its stamps were not taken)
    push('s', {present, serial, t_enq, t_rec0, t_rec1, t_sub, gpu0, gpu1, inside_idle, parts});
}

namespace {
struct PendingPresent { uint64_t present = 0, t_enter = 0, t_limited = 0, t_acquired = 0; };
PendingPresent g_pending;   // render thread only
uint64_t g_last_qsubmit = 0;   // the last present's vkQueueSubmit2 stamp (render thread)
}  // namespace

uint64_t last_present_submit() { return g_last_qsubmit; }

void present_begin(uint64_t present, uint64_t t_enter, uint64_t t_limited, uint64_t t_acquired) {
    g_pending = PendingPresent{present, t_enter, t_limited, t_acquired};
}

void present_end(uint64_t frame, uint64_t t_qsubmit, uint64_t t_presented) {
    const PendingPresent p = g_pending;
    g_pending = PendingPresent{};
    g_last_qsubmit = t_qsubmit;
    if (!p.present) return;   // a present begun before the window opened (or not through nvn_present): no CPU half to pair
    push('c', {p.present, frame, p.t_enter, p.t_limited, p.t_acquired, t_qsubmit, t_presented});
}

void present_gpu(uint64_t frame, uint64_t gpu0, uint64_t gpu1) { push('g', {frame, gpu0, gpu1}); }

}  // namespace nxrt::gfx::timeline
