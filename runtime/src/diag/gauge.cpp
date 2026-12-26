// SPDX-License-Identifier: GPL-3.0-or-later
// Gauges and the soak sampler (declared in nxrt/gauge.h).
// Linux: frame ticks are os::time_ticks (nanoseconds); the game thread's CPU time (the "cycles" of a hitch event) is its CLOCK_THREAD_CPUTIME
// in ns and the "TSC" it is divided by is the same monotonic clock, so the conversion to milliseconds stays right; the soak sampler's
// Windows-only fields (GDI / USER objects) are 0 and its handle count is the number of open file descriptors.
#include "nxrt/gauge.h"
#include "nxrt/memguard.h"

#ifdef _WIN32
#include <windows.h>
#include <intrin.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/log.h"
#include "nxrt/module.h"
#include "nxrt/runlog.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "nxrt/svc.h"

namespace nxrt {
namespace {

struct Registry {
    std::mutex m;
    std::map<std::string, std::function<int64_t()>> g;
};
Registry& reg() {
    static Registry* r = new Registry;     // never destroyed: counters in other statics may unregister at exit
    return *r;
}

// ---- frame times of the window -------------------------------------------------------------------------------------------
constexpr size_t kRing = 1 << 16;           // frames kept between two samples (enough for 6,500 fps at a 10 s window)
std::atomic<uint64_t> g_ring_n{0};
std::atomic<uint64_t> g_ring[kRing];        // QueryPerformanceCounter ticks of each presented frame

uint64_t qpc() { return os::time_ticks(); }   // QueryPerformanceCounter on Windows
double qpc_freq() {
    static double f = static_cast<double>(os::time_frequency());
    return f;
}
// The cycle counter the game thread's cycles are measured against: the TSC on Windows (QueryThreadCycleTime counts TSC-rate cycles), the
// monotonic clock on Linux (the thread's CPU time in ns, see the file comment).
// milliseconds on a monotonic clock (GetTickCount64 on Windows)
inline uint64_t tick_ms() { return os::time_ticks() / (os::time_frequency() / 1000); }
inline uint64_t tsc_now() {
#ifdef _WIN32
    return __rdtsc();
#else
    return os::time_ticks();
#endif
}

// ---- hitch log -------------------------------------------------------------------------------------------------------------
constexpr size_t kMaxSources = 64;   // 33 were registered by 2026-11-25 (with 32 the last was silently left out), 47 with [diag] fault_watch
struct Source {
    const char* label = nullptr;
    uint64_t (*counter)() = nullptr;     // cumulative; shown as growth during the frame
    int64_t (*level)() = nullptr;        // instantaneous; shown when non-zero
};
Source g_src[kMaxSources];
std::atomic<size_t> g_nsrc{0};
uint64_t g_prev_val[kMaxSources];                 // the sources at the previous frame; the presenting thread only
std::atomic<bool> g_hitch_on{false};
std::atomic<uint64_t> g_hitch_ticks{0};           // a frame longer than this is a hitch
std::atomic<uint64_t> g_t0_ticks{0};

// phase timers (HitchPhase): QPC ticks summed over all threads
std::atomic<uint64_t> g_phase[kHpCount];
uint64_t g_prev_phase[kHpCount];                  // at the previous frame; the presenting thread only
std::atomic<uint64_t> g_game_present_last{0};     // QPC of the game's latest present call
std::atomic<uint64_t> g_game_gap_max{0};          // longest gap between two game present calls since the last presented frame
// [diag] hitch_waits: the longest wait of the presenting game thread that ended since the last presented frame (written by that thread,
// taken by the presenting thread at each frame; a spin flag, as the two rarely meet)
struct GameWait { uint64_t t0 = 0, t1 = 0, site0 = 0, site1 = 0, what = 0, timeout = 0; uint32_t svc = 0; };
std::atomic_flag g_gw_lock = ATOMIC_FLAG_INIT;
void gw_lock() {   // held for a few stores; yields if the holder was preempted (guest threads share cores under the console core model)
    for (int n = 0; g_gw_lock.test_and_set(std::memory_order_acquire); ++n) {
        if (n < 64) os::cpu_relax();
        else std::this_thread::yield();
    }
}
GameWait g_gw;
thread_local bool t_render_thread = false;
thread_local bool t_game_present_thread = false;  // this thread has called hitch_note_game_present
// The game's presenting thread (a handle opened at its first present) and the TSC rate, for its CPU time inside a slow frame: a frame where
// the render thread idles and the game thread is "guest CPU" but was not on the CPU (page faults, preempted) shows it here.
#ifdef _WIN32
std::atomic<HANDLE> g_game_thread{nullptr};
#else
std::atomic<int> g_game_thread{-1};               // the CPU-time clock id of the thread (pthread_getcpuclockid), -1 until its first present
#endif
uint64_t g_prev_game_cycles = 0;                  // the presenting thread only
uint64_t g_prev_faults = 0;
uint64_t g_tsc0 = 0, g_qpc0 = 0;
uint64_t game_cycles() {
#ifdef _WIN32
    HANDLE h = g_game_thread.load(std::memory_order_acquire);
    ULONG64 c = 0;
    if (h) QueryThreadCycleTime(h, &c);
    return c;
#else
    const int clk = g_game_thread.load(std::memory_order_acquire);
    timespec ts{};
    if (clk < 0 || clock_gettime(static_cast<clockid_t>(clk), &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}
uint64_t process_faults() {
    os::MemUse mu{};
    return os::mem_use(&mu) ? mu.page_faults : 0;   // PageFaultCount on Windows
}

struct HitchEvent {
    double ms = 0;
    uint64_t frame = 0;
    double at_s = 0;                              // seconds since the monitor started
    int64_t val[kMaxSources] = {};
    uint64_t phase[kHpCount] = {};                // ticks of each phase inside the frame
    uint64_t game_gap = 0;                        // ticks: longest gap between the game's present calls
    double game_cpu_ms = -1;                      // CPU time of the game's presenting thread inside the frame (-1: unknown)
    uint64_t faults = 0;                          // page faults of the process inside the frame (soft and hard)
    GameWait wait;                                // [diag] hitch_waits: the presenting thread's longest wait that ended in the frame (svc 0: none)
    uint64_t frame_t0 = 0;                        // QPC of the previous frame (the start of this one)
};
std::mutex g_ev_mu;                               // taken by the presenting thread only for a frame over the limit
std::vector<HitchEvent> g_pending;

// Called for every presented frame at tick t (previous frame's tick prev_t, 0 for the first), frame number n.
void hitch_on_frame(uint64_t t, uint64_t prev_t, uint64_t n) {
    if (!g_hitch_on.load(std::memory_order_relaxed)) return;
    const size_t ns = g_nsrc.load(std::memory_order_acquire);
    uint64_t cur[kMaxSources];
    for (size_t i = 0; i < ns; i++) cur[i] = g_src[i].counter ? g_src[i].counter() : (uint64_t)g_src[i].level();
    uint64_t curp[kHpCount];
    for (int i = 0; i < kHpCount; i++) curp[i] = g_phase[i].load(std::memory_order_relaxed);
    const uint64_t gap = g_game_gap_max.exchange(0, std::memory_order_relaxed);
    GameWait gw;
    if (hitch_waits_on()) {
        gw_lock();
        gw = g_gw;
        g_gw = GameWait{};
        g_gw_lock.clear(std::memory_order_release);
    }
    const uint64_t thr = g_hitch_ticks.load(std::memory_order_relaxed);
    const uint64_t gc = game_cycles(), pf = process_faults();
    if (thr && prev_t && t > prev_t && t - prev_t > thr) {
        HitchEvent ev;
        ev.ms = (double)(t - prev_t) * 1000.0 / qpc_freq();
        ev.frame = n;
        ev.at_s = (double)(t - g_t0_ticks.load(std::memory_order_relaxed)) / qpc_freq();
        for (size_t i = 0; i < ns; i++) ev.val[i] = g_src[i].counter ? (int64_t)(cur[i] - g_prev_val[i]) : (int64_t)cur[i];
        for (int i = 0; i < kHpCount; i++) ev.phase[i] = curp[i] - g_prev_phase[i];
        ev.game_gap = gap;
        ev.wait = gw;
        ev.frame_t0 = prev_t;
        if (gc && g_prev_game_cycles && gc >= g_prev_game_cycles && g_tsc0) {   // cycles -> ms at the TSC rate measured since the monitor started
            const double qms = static_cast<double>(t - g_qpc0) * 1000.0 / qpc_freq();
            const double tsc_per_ms = qms > 100 ? static_cast<double>(tsc_now() - g_tsc0) / qms : 0;
            if (tsc_per_ms > 0) ev.game_cpu_ms = static_cast<double>(gc - g_prev_game_cycles) / tsc_per_ms;
        }
        ev.faults = pf >= g_prev_faults ? pf - g_prev_faults : 0;
        std::lock_guard<std::mutex> lk(g_ev_mu);
        if (g_pending.size() < 256) g_pending.push_back(ev);
    }
    for (size_t i = 0; i < ns; i++) g_prev_val[i] = cur[i];
    for (int i = 0; i < kHpCount; i++) g_prev_phase[i] = curp[i];
    g_prev_game_cycles = gc;
    g_prev_faults = pf;
}

struct FrameStats {
    size_t frames = 0;
    double span_s = 0, mean_fps = 0, low1_fps = 0, worst_ms = 0, median_ms = 0;
    size_t over2x = 0;
};
// dt: frame intervals in ms (sorted here).
FrameStats stats_of(std::vector<double>& dt) {
    FrameStats st;
    st.frames = dt.size();
    if (dt.empty()) return st;
    double sum = 0;
    for (double d : dt) sum += d;
    std::sort(dt.begin(), dt.end());
    st.span_s = sum / 1000.0;
    st.mean_fps = sum > 0 ? (double)dt.size() * 1000.0 / sum : 0;
    st.median_ms = dt[dt.size() / 2];
    const double p99 = dt[std::min(dt.size() - 1, (size_t)((double)dt.size() * 0.99))];
    st.low1_fps = p99 > 0 ? 1000.0 / p99 : 0;
    st.worst_ms = dt.back();
    for (double d : dt) if (d > 2.0 * st.median_ms) st.over2x++;
    return st;
}

std::string format_event(const HitchEvent& ev, size_t others) {
    char b[400];
    snprintf(b, sizeof b, "frame %llu took %.1f ms (t=%.1f s)", (unsigned long long)ev.frame, ev.ms, ev.at_s);
    std::string out = b;
    const size_t ns = g_nsrc.load(std::memory_order_acquire);
    bool any = false;
    for (size_t i = 0; i < ns; i++) {
        if (ev.val[i] == 0) continue;
        out += any ? ", " : "; during it: ";
        out += g_src[i].label;
        snprintf(b, sizeof b, " %s%lld", g_src[i].counter ? "+" : "=", (long long)ev.val[i]);
        out += b;
        any = true;
    }
    if (!any) out += "; nothing tracked (compiles, uploads, write faults) changed in it";
    // where the frame's time went (ms inside the frame). Render thread: idle + replay + present + other = the frame.
    auto ms = [&](int p) { return (double)ev.phase[p] * 1000.0 / qpc_freq(); };
    auto part = [&](std::string& s, const char* name, int p) {
        const double v = ms(p);
        if (v < 0.05) return;
        snprintf(b, sizeof b, "%s%s %.1f", s.empty() ? "" : ", ", name, v);
        s += b;
    };
    std::string rep, pre, game;
    part(rep, "gpu slot wait", kHpRenderGpuWait);
    part(rep, "submit", kHpRenderSubmit);
    part(rep, "uploads", kHpRenderUpload);
    {   // the uploads' parts: [take, prepare, staging]
        std::string up;
        part(up, "take", kHpRenderTexTake);
        part(up, "prepare", kHpRenderTexPrep);
        part(up, "staging", kHpRenderTexStaging);
        if (!up.empty()) rep += " [" + up + "]";
    }
    part(rep, "image creation", kHpRenderImage);
    part(rep, "pipeline creation", kHpRenderPipeline);
    part(rep, "lock waits", kHpRenderLockWait);
    part(pre, "limiter", kHpRenderLimiter);
    part(pre, "acquire", kHpRenderAcquire);
    part(pre, "end/queue present", kHpRenderPresentEnd);
    const double other = ev.ms - ms(kHpRenderIdle) - ms(kHpRenderReplay) - ms(kHpRenderPresent);
    snprintf(b, sizeof b, "; render thread ms: idle %.1f, replay %.1f%s%s%s, present %.1f%s%s%s, other %.1f", ms(kHpRenderIdle), ms(kHpRenderReplay),
             rep.empty() ? "" : " (", rep.c_str(), rep.empty() ? "" : ")", ms(kHpRenderPresent), pre.empty() ? "" : " (", pre.c_str(), pre.empty() ? "" : ")",
             other > 0 ? other : 0.0);
    out += b;
    snprintf(b, sizeof b, "; game ms: longest gap between presents %.1f", (double)ev.game_gap * 1000.0 / qpc_freq());
    game = b;
    part(game, "present back pressure", kHpGameBackpressure);
    part(game, "GPU sync waits (all threads)", kHpGameSyncWait);
    {   // the presenting game thread's system calls (IPC = services and file reads, waits); the rest of its gap is guest code on the CPU
        std::string sv;
        part(sv, "IPC", kHpGameIpc);
        part(sv, "waits", kHpGameWait);
        const double v = ms(kHpGameSvc);
        if (v >= 0.05) {
            snprintf(b, sizeof b, ", presenting thread in system calls %.1f%s%s%s", v, sv.empty() ? "" : " (", sv.c_str(), sv.empty() ? "" : ")");
            game += b;
        }
    }
    if (ev.game_cpu_ms >= 0) {
        snprintf(b, sizeof b, ", presenting thread on the CPU %.1f", ev.game_cpu_ms);
        game += b;
    }
    if (ev.faults) {
        snprintf(b, sizeof b, ", page faults +%llu", static_cast<unsigned long long>(ev.faults));
        game += b;
    }
    if (ev.wait.svc) {   // [diag] hitch_waits
        const double wms = (double)(ev.wait.t1 - ev.wait.t0) * 1000.0 / qpc_freq();
        const double before = ev.wait.t0 < ev.frame_t0 ? (double)(ev.frame_t0 - ev.wait.t0) * 1000.0 / qpc_freq() : 0.0;
        snprintf(b, sizeof b, ", longest wait %s %.1f ms (on 0x%llx", svc_name(ev.wait.svc), wms, static_cast<unsigned long long>(ev.wait.what));
        game += b;
        if (ev.wait.timeout == ~0ull || static_cast<int64_t>(ev.wait.timeout) < 0) game += ", no timeout";
        else {
            snprintf(b, sizeof b, ", timeout %.1f ms", static_cast<double>(ev.wait.timeout) / 1e6);
            game += b;
        }
        if (before > 0) {
            snprintf(b, sizeof b, ", began %.1f ms before the frame", before);
            game += b;
        }
        game += ")";
        if (ev.wait.site0) game += " at " + module_describe(ev.wait.site0);
        if (ev.wait.site1) game += " <- " + module_describe(ev.wait.site1);
    }
    out += game;
    std::string any_thr;
    part(any_thr, "write-fault handler", kHpFaults);
    part(any_thr, "write-watch arming", kHpWwArm);
    part(any_thr, "memory pool imports", kHpPoolImport);
    part(any_thr, "deferred destruction on the render thread", kHpRenderRetire);
    if (!any_thr.empty()) out += "; any thread ms: " + any_thr;
    if (others) {
        snprintf(b, sizeof b, " (+%zu more slow frames in the last second)", others);
        out += b;
    }
    return out;
}

struct Monitor {
    std::mutex ctl;
    std::thread th;
    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
};
Monitor& mon() {
    static Monitor* s = new Monitor;
    return *s;
}

void monitor_run(double summary_s) {
    Monitor& s = mon();
    log_set_thread_name("hitch");
    using Clock = std::chrono::steady_clock;
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(summary_s > 0 ? summary_s : 1e6));
    auto next_summary = Clock::now() + period;
    static const double session_s = config_get_double("diag", "session_s", 300.0);
    const auto session_period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(session_s > 0 ? session_s : 1e9));
    auto next_session = Clock::now() + session_period;
    auto last_line = Clock::now() - std::chrono::seconds(10);
    uint64_t last_n = g_ring_n.load(std::memory_order_acquire);
    bool seen_frames = last_n > 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(s.m);
            if (s.cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return s.stop; })) return;
        }
        const auto now = Clock::now();
        // at most one hitch line per second: the worst frame waiting, with the count of the others
        if (now - last_line >= std::chrono::seconds(1)) {
            HitchEvent worst;
            size_t cnt = 0;
            {
                std::lock_guard<std::mutex> lk(g_ev_mu);
                for (const auto& e : g_pending) if (cnt++ == 0 || e.ms > worst.ms) worst = e;
                g_pending.clear();
            }
            if (cnt) {
                const std::string text = format_event(worst, cnt - 1);
                NXLOG_W("hitch", "%s", text.c_str());
                if (runlog_on()) {
                    char f[160];
                    std::snprintf(f, sizeof f, "\"ms\":%.2f,\"frame\":%llu,\"others\":%zu,\"loading\":%s,\"text\":", worst.ms,
                                  static_cast<unsigned long long>(worst.frame), cnt - 1, load_info().loading ? "true" : "false");
                    runlog_event("hitch", f + runlog_str(text));
                }
                last_line = now;
            }
        }
        if (session_s > 0 && now >= next_session) {
            next_session = now + session_period;
            if (g_ring_n.load(std::memory_order_acquire) > 1) session_log("session so far");
        }
        if (summary_s > 0 && now >= next_summary) {
            next_summary = now + period;
            const uint64_t n = g_ring_n.load(std::memory_order_acquire);
            const uint64_t first = (n > last_n + kRing - 1) ? n - (kRing - 1) : last_n;
            std::vector<double> dt;
            uint64_t prev = first > 0 ? g_ring[(first - 1) % kRing].load(std::memory_order_relaxed) : 0;
            for (uint64_t i = first; i < n; i++) {
                const uint64_t t = g_ring[i % kRing].load(std::memory_order_relaxed);
                if (prev) dt.push_back((double)(t - prev) * 1000.0 / qpc_freq());
                prev = t;
            }
            const uint64_t window_frames = n - last_n;
            last_n = n;
            if (n > 0) seen_frames = true;
            if (!dt.empty()) {
                const FrameStats st = stats_of(dt);
                NXLOG_I("hitch", "%llu frames in %.1f s: mean %.1f fps, 1%% low %.1f fps, worst %.1f ms, %zu over 2x the median (%.1f ms)",
                        (unsigned long long)window_frames, st.span_s, st.mean_fps, st.low1_fps, st.worst_ms, st.over2x, st.median_ms);
                if (runlog_on()) {
                    char f[224];
                    std::snprintf(f, sizeof f, "\"frames\":%llu,\"span_s\":%.2f,\"fps\":%.2f,\"low1\":%.2f,\"worst_ms\":%.2f,\"median_ms\":%.3f,\"over2x\":%zu",
                                  (unsigned long long)window_frames, st.span_s, st.mean_fps, st.low1_fps, st.worst_ms, st.median_ms, st.over2x);
                    runlog_event("fps", f);
                }
            } else if (seen_frames) {
                NXLOG_W("hitch", "no frame presented in the last %.1f s", summary_s);
            }
            // #121: ini lines nothing read (a typo, a key in the wrong section), once, 20 s or more into presenting frames
            static double unread_s = 0;
            static bool unread_done = false;
            if (seen_frames && !unread_done && (unread_s += summary_s) >= 20.0) {
                unread_done = true;
                config_log_unread(unread_s);
            }
        }
    }
}

std::string frame_times_report() { return "\n" + frame_times_summary(30.0); }

struct Sampler {
    std::mutex ctl;
    std::thread th;
    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    FILE* f = nullptr;
};
Sampler& smp() {
    static Sampler* s = new Sampler;
    return *s;
}

#ifndef _WIN32
uint32_t thread_count() {
    uint32_t n = 0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(d)) n += e->d_name[0] != '.';
        closedir(d);
    }
    return n;
}
#else
uint32_t thread_count() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te;
    te.dwSize = sizeof te;
    uint32_t n = 0;
    const DWORD pid = GetCurrentProcessId();
    if (Thread32First(snap, &te)) do { if (te.th32OwnerProcessID == pid) n++; } while (Thread32Next(snap, &te));
    CloseHandle(snap);
    return n;
}
#endif

void run(double interval_s, double t0) {
    Sampler& s = smp();
    uint64_t last_n = 0;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(s.m);
            if (s.cv.wait_for(lk, std::chrono::duration<double>(interval_s), [&] { return s.stop; })) return;
        }
        const double now = (double)qpc() / qpc_freq();
        const uint64_t n = g_ring_n.load(std::memory_order_acquire);
        std::vector<double> dt;
        const uint64_t first = (n > last_n + kRing) ? n - kRing : last_n;
        uint64_t prev = first > 0 ? g_ring[(first - 1) % kRing].load(std::memory_order_relaxed) : 0;
        for (uint64_t i = first; i < n; i++) {
            const uint64_t t = g_ring[i % kRing].load(std::memory_order_relaxed);
            if (prev) dt.push_back((double)(t - prev) * 1000.0 / qpc_freq());
            prev = t;
        }
        const uint64_t window_frames = n - last_n;
        last_n = n;
        double p50 = 0, p99 = 0, mx = 0;
        if (!dt.empty()) {
            std::sort(dt.begin(), dt.end());
            p50 = dt[dt.size() / 2];
            p99 = dt[std::min(dt.size() - 1, (size_t)(dt.size() * 0.99))];
            mx = dt.back();
        }
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof pm;
        GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm);
        DWORD handles = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles);
        FILETIME c, e, k, u;
        GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        const double cpu_ms = (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 10000.0;
        const unsigned long long m_ws = pm.WorkingSetSize, m_private = memguard_commit_bytes(pm.PrivateUsage, pm.PagefileUsage),
                                 m_peak_ws = pm.PeakWorkingSetSize, m_pagefile = pm.PagefileUsage;
        const unsigned long m_handles = (unsigned long)handles, m_gdi = (unsigned long)GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS),
                           m_user = (unsigned long)GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
#else
        os::MemUse mu{};
        os::mem_use(&mu);
        struct rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        const double cpu_ms = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000.0 +
                              static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1000.0;
        unsigned long fds = 0;
        if (DIR* d = opendir("/proc/self/fd")) {
            while (const dirent* e = readdir(d)) fds += e->d_name[0] != '.';
            closedir(d);
        }
        const unsigned long long m_ws = mu.resident, m_private = os::private_bytes(), m_peak_ws = mu.peak_resident, m_pagefile = m_private;
        const unsigned long m_handles = fds, m_gdi = 0, m_user = 0;
#endif
        char buf[640];
        snprintf(buf, sizeof buf,
                 "{\"t\":%.1f,\"frame\":%llu,\"win_frames\":%llu,\"ft_p50\":%.3f,\"ft_p99\":%.3f,\"ft_max\":%.2f,\"ws\":%llu,\"private\":%llu,\"peak_ws\":%llu,"
                 "\"pagefile\":%llu,\"handles\":%lu,\"threads\":%u,\"gdi\":%lu,\"user\":%lu,\"cpu_ms\":%.0f",
                 now - t0, (unsigned long long)diag_frame_count(), (unsigned long long)window_frames, p50, p99, mx, m_ws, m_private, m_peak_ws, m_pagefile, m_handles,
                 thread_count(), m_gdi, m_user, cpu_ms);
        std::string line = buf;
        for (auto& kv : gauge_read_all()) {
            snprintf(buf, sizeof buf, ",\"%s\":%lld", kv.first.c_str(), (long long)kv.second);
            line += buf;
        }
        line += "}\n";
        fwrite(line.data(), 1, line.size(), s.f);
        fflush(s.f);
    }
}

}  // namespace

void gauge_register(const char* name, std::function<int64_t()> fn) {
    Registry& r = reg();
    std::lock_guard<std::mutex> lk(r.m);
    r.g[name] = std::move(fn);
}

void gauge_unregister(const char* name) {
    Registry& r = reg();
    std::lock_guard<std::mutex> lk(r.m);
    r.g.erase(name);
}

std::vector<std::pair<std::string, int64_t>> gauge_read_all() {
    Registry& r = reg();
    std::lock_guard<std::mutex> lk(r.m);
    std::vector<std::pair<std::string, int64_t>> out;
    out.reserve(r.g.size());
    for (auto& kv : r.g) out.emplace_back(kv.first, kv.second());
    return out;
}

GaugeCounter::GaugeCounter(const char* name) : name_(name) {
    gauge_register(name, [this] { return get(); });
}
GaugeCounter::~GaugeCounter() { gauge_unregister(name_.c_str()); }

// ---- the session's frame times (session_summary) ---------------------------------------------------------------------------------------------
namespace {
constexpr int kSessionBins = 4000;                  // 0.25 ms each: 0 to 1000 ms
std::atomic<uint32_t> g_sess_bin[kSessionBins];
std::atomic<uint64_t> g_sess_long{0};               // frames of 1 s or more
std::atomic<uint64_t> g_sess_long_us_sum{0};        // their time, us
std::atomic<uint64_t> g_sess_max_us{0};
std::atomic<uint64_t> g_sess_us_sum{0};             // all frames' time, us

void session_note(uint64_t ticks) {
    const double ms = static_cast<double>(ticks) * 1000.0 / qpc_freq();
    const uint64_t us = static_cast<uint64_t>(ms * 1000.0);
    g_sess_us_sum.fetch_add(us, std::memory_order_relaxed);
    if (us > g_sess_max_us.load(std::memory_order_relaxed)) g_sess_max_us.store(us, std::memory_order_relaxed);   // one writer: the presenting thread
    const int bin = static_cast<int>(ms * 4.0);
    if (bin < kSessionBins) {
        g_sess_bin[bin].fetch_add(1, std::memory_order_relaxed);
    } else {
        g_sess_long.fetch_add(1, std::memory_order_relaxed);
        g_sess_long_us_sum.fetch_add(us, std::memory_order_relaxed);
    }
}
}  // namespace

std::string session_summary() {
    static uint32_t bins[kSessionBins];
    static std::mutex mu;                           // the copy above is shared by callers
    std::lock_guard<std::mutex> lk(mu);
    uint64_t n = 0, over100 = 0;
    for (int i = 0; i < kSessionBins; ++i) {
        bins[i] = g_sess_bin[i].load(std::memory_order_relaxed);
        n += bins[i];
        if (i >= 400) over100 += bins[i];
    }
    const uint64_t nlong = g_sess_long.load(std::memory_order_relaxed);
    n += nlong;
    over100 += nlong;
    if (!n) return "no frames presented";
    // the frame time below which a share q of the frames lie, at the top of its bin (a frame of 1 s or more: the longest frame)
    const double max_ms = static_cast<double>(g_sess_max_us.load(std::memory_order_relaxed)) / 1000.0;
    auto pct_ms = [&](double q) {
        const uint64_t want = static_cast<uint64_t>(std::ceil(q * static_cast<double>(n)));
        uint64_t acc = 0;
        for (int i = 0; i < kSessionBins; ++i) {
            acc += bins[i];
            if (acc >= want) return std::min(max_ms, (i + 1) * 0.25);
        }
        return max_ms;
    };
    const double secs = static_cast<double>(g_sess_us_sum.load(std::memory_order_relaxed)) / 1e6;
    const double p99 = pct_ms(0.99), p999 = pct_ms(0.999);
    char b[320];
    std::snprintf(b, sizeof b, "%llu frames in %.0f s: mean %.1f fps, 1%% low %.1f fps, 0.1%% low %.1f fps, longest %.1f ms, %llu over 100 ms",
                  static_cast<unsigned long long>(n), secs, secs > 0 ? static_cast<double>(n) / secs : 0.0, p99 > 0 ? 1000.0 / p99 : 0.0,
                  p999 > 0 ? 1000.0 / p999 : 0.0, max_ms, static_cast<unsigned long long>(over100));
    return b;
}

void session_log(const char* when) { NXLOG_I("session", "%s: %s", when ? when : "session", session_summary().c_str()); }

namespace {
void load_episode_tick();   // the load breakdown, below note_loading
}  // namespace

void soak_note_frame() {
    const uint64_t n = g_ring_n.load(std::memory_order_relaxed);
    const uint64_t t = qpc();
    const uint64_t prev_t = n > 0 ? g_ring[(n - 1) % kRing].load(std::memory_order_relaxed) : 0;
    if (prev_t && t > prev_t) session_note(t - prev_t);
    g_ring[n % kRing].store(t, std::memory_order_relaxed);
    g_ring_n.store(n + 1, std::memory_order_release);
    hitch_on_frame(t, prev_t, n + 1);
    load_episode_tick();
}

namespace {
struct Scene {
    std::mutex mu;
    bool open = false;
    std::string label;
    uint64_t first = 0;                 // frame index (g_ring_n) at the begin
    double phase0[kHpCount] = {};
};
Scene& scene() {
    static Scene* s = new Scene;
    return *s;
}
}  // namespace

namespace {
std::atomic<SceneHookBegin> g_scene_hook_begin{nullptr};
std::atomic<SceneHookEnd> g_scene_hook_end{nullptr};
}  // namespace

void set_scene_hook(SceneHookBegin begin, SceneHookEnd end) {
    g_scene_hook_begin.store(begin, std::memory_order_release);
    g_scene_hook_end.store(end, std::memory_order_release);
}

void hitch_scene(const char* label, bool begin) {
    Scene& sc = scene();
    std::lock_guard<std::mutex> lk(sc.mu);
    const uint64_t n = g_ring_n.load(std::memory_order_acquire);
    if (begin) {
        sc.open = true;
        sc.label = label ? label : "";
        sc.first = n;
        for (int i = 0; i < kHpCount; i++) sc.phase0[i] = hitch_phase_total_ms(i);
        NXLOG_I("hitch", "scene '%s' begins at frame %llu", sc.label.c_str(), static_cast<unsigned long long>(n));
        if (runlog_on()) runlog_event("scene_begin", "\"name\":" + runlog_str(sc.label));
        if (SceneHookBegin h = g_scene_hook_begin.load(std::memory_order_acquire)) h();
        return;
    }
    if (!sc.open) {
        NXLOG_W("hitch", "scene '%s' ends without a begin: nothing measured", label ? label : "");
        return;
    }
    sc.open = false;
    // the intervals of the frames presented inside the window (the first one is measured from the frame before the begin)
    const uint64_t first = std::max<uint64_t>(sc.first, n > kRing - 1 ? n - (kRing - 1) : 0);
    std::vector<double> dt;
    dt.reserve(static_cast<size_t>(n - first));
    uint64_t prev = first > 0 ? g_ring[(first - 1) % kRing].load(std::memory_order_relaxed) : 0;
    for (uint64_t i = first; i < n; i++) {
        const uint64_t t = g_ring[i % kRing].load(std::memory_order_relaxed);
        if (prev && t > prev) dt.push_back(static_cast<double>(t - prev) * 1000.0 / qpc_freq());
        prev = t;
    }
    size_t over25 = 0, over50 = 0;
    for (double d : dt) {
        if (d > 25.0) over25++;
        if (d > 50.0) over50++;
    }
    const FrameStats st = stats_of(dt);
    // the ring keeps the last kRing - 1 frames: a longer scene (about 9 minutes at 120 fps) is measured on its tail only. The phase
    // totals cover the whole scene, so they are divided by all its frames, never by the truncated count (that read too high).
    const uint64_t scene_frames = n - sc.first;
    const uint64_t cut = scene_frames > st.frames ? scene_frames - st.frames : 0;
    const bool truncated = first > sc.first;
    const double frames = truncated ? static_cast<double>(scene_frames) : (st.frames ? static_cast<double>(st.frames) : 1.0);
    auto per_frame = [&](int ph) { return (hitch_phase_total_ms(ph) - sc.phase0[ph]) / frames; };
    if (truncated)
        NXLOG_W("hitch", "scene '%s' ran %llu frames, more than the %zu the gauge keeps: fps, 1%% low and hitch counts below cover only "
                         "the last %zu (%llu frames left out); render thread ms/frame covers all of them",
                sc.label.c_str(), static_cast<unsigned long long>(scene_frames), kRing - 1, st.frames, static_cast<unsigned long long>(cut));
    NXLOG_I("hitch", "scene '%s': %zu frames in %.1f s: mean %.1f fps, 1%% low %.1f fps, worst %.1f ms, %zu over 25 ms, %zu over 50 ms, "
                     "%zu over 2x the median (%.2f ms); render thread ms/frame: replay %.2f, present %.2f (limiter %.2f), idle %.2f",
            sc.label.c_str(), st.frames, st.span_s, st.mean_fps, st.low1_fps, st.worst_ms, over25, over50, st.over2x, st.median_ms,
            per_frame(kHpRenderReplay), per_frame(kHpRenderPresent), per_frame(kHpRenderLimiter), per_frame(kHpRenderIdle));
    if (runlog_on()) {
        char f[460];
        std::snprintf(f, sizeof f, ",\"frames\":%zu,\"span_s\":%.3f,\"fps\":%.3f,\"low1\":%.3f,\"worst_ms\":%.3f,\"over25\":%zu,\"over50\":%zu,"
                      "\"over2x\":%zu,\"median_ms\":%.4f,\"replay_ms\":%.4f,\"present_ms\":%.4f,\"limiter_ms\":%.4f,\"idle_ms\":%.4f,\"scene_frames\":%llu,\"truncated\":%d",
                      st.frames, st.span_s, st.mean_fps, st.low1_fps, st.worst_ms, over25, over50, st.over2x, st.median_ms, per_frame(kHpRenderReplay),
                      per_frame(kHpRenderPresent), per_frame(kHpRenderLimiter), per_frame(kHpRenderIdle),
                      static_cast<unsigned long long>(scene_frames), truncated ? 1 : 0);
        runlog_event("scene_end", "\"name\":" + runlog_str(sc.label) + f);
    }
    if (SceneHookEnd h = g_scene_hook_end.load(std::memory_order_acquire)) h(sc.label.c_str(), frames);
}

size_t frame_times_recent(float* ms, size_t n) {
    const uint64_t total = g_ring_n.load(std::memory_order_acquire);
    if (!ms || n == 0 || total < 2) return 0;
    const size_t k = static_cast<size_t>(std::min<uint64_t>({static_cast<uint64_t>(n), total - 1, kRing - 2}));
    const double to_ms = 1000.0 / qpc_freq();
    for (size_t i = 0; i < k; i++) {   // frame (total - k + i) minus the one before it
        const uint64_t idx = total - k + i;
        const uint64_t a = g_ring[(idx - 1) % kRing].load(std::memory_order_relaxed), b = g_ring[idx % kRing].load(std::memory_order_relaxed);
        ms[i] = b > a ? static_cast<float>(static_cast<double>(b - a) * to_ms) : 0.f;
    }
    return k;
}

double hitch_phase_total_ms(int phase) {
    if (phase < 0 || phase >= kHpCount) return 0;
    return static_cast<double>(g_phase[phase].load(std::memory_order_relaxed)) * 1000.0 / qpc_freq();
}

namespace {
std::atomic<bool> g_loading{false};
std::atomic<uint64_t> g_load_starts{0}, g_load_start_ms{0}, g_load_end_ms{0};
std::atomic<uint32_t> g_last_draws{0};
}  // namespace
void note_frame_draws(uint32_t draws) { g_last_draws.store(draws, std::memory_order_relaxed); }
namespace {
// ---- load breakdown ([diag] load_log): one line per load, from the first loading screen to the last of its burst ------------
// A load comes as a burst of loading screens (the area, then its pieces, sometimes a tip screen between them). An episode opens at
// the first loading screen and closes once none has shown for kLoadQuietMs; the line covers the first start to the last end, with
// what every thread spent in the hitch phases, the presenting game thread's CPU time and system calls, the process' page faults,
// and the growth of every hitch counter (uploads, transcodes, file reads, pipelines...), so the time a load takes can be split
// into the game's own work, file reads, waits for the GPU and our uploads.
constexpr uint64_t kLoadQuietMs = 2000;
struct LoadSnap {
    uint64_t qpc = 0;
    uint64_t phase[kHpCount] = {};
    uint64_t val[kMaxSources] = {};
    uint64_t faults = 0, game_cycles = 0, tsc = 0;
    size_t ns = 0;                // sources registered at the snapshot (one added later is left out of the growth)
};
struct LoadEpisode {
    bool open = false;
    uint32_t parts = 0;
    uint64_t number = 0;
    uint64_t end_ms = 0;          // GetTickCount64 at the last loading screen's end; 0 while one shows
    LoadSnap start, end;
};
std::mutex g_load_mu;
LoadEpisode g_load_ep;
std::atomic<bool> g_load_ep_open{false};
uint64_t g_load_ep_count = 0;   // episodes so far (under g_load_mu)
// note_loading(true) comes on the third low-draw frame of a stall, so the start is taken earlier: `g_load_prev` is the state at the
// previous frame (taken at every frame outside a load), copied to `g_load_cand` at the first frame of a low-draw run or at a stall in
// one; the stall before the first loading frame is then in the line. The end is the last stall (`g_load_last_stall`) when the load ends on a light
// screen that kept presenting (pacing comes back 1.5 s later), or the frame itself when an area frame ends it.
LoadSnap g_load_prev, g_load_prev2, g_load_cand, g_load_last_stall;   // prev2: one frame further back
bool g_load_cand_ok = false, g_load_cand_stall = false, g_load_stall_ok = false, g_load_prev_ok = false, g_load_prev2_ok = false;
bool g_load_low = false, g_load_prev_stalled = false;
bool load_log_on() {
    static const bool on = config_get_bool("diag", "load_log", true);
    return on;
}

void load_snap(LoadSnap& sn) {
    sn.qpc = qpc();
    for (int i = 0; i < kHpCount; i++) sn.phase[i] = g_phase[i].load(std::memory_order_relaxed);
    const size_t ns = g_nsrc.load(std::memory_order_acquire);
    sn.ns = ns;
    for (size_t i = 0; i < ns; i++) sn.val[i] = g_src[i].counter ? g_src[i].counter() : 0;
    sn.faults = process_faults();
    sn.game_cycles = game_cycles();
    sn.tsc = tsc_now();
}

std::string load_line(const LoadEpisode& ep) {
    const LoadSnap& a = ep.start;
    const LoadSnap& b = ep.end;
    const double total_s = static_cast<double>(b.qpc - a.qpc) / qpc_freq();
    auto sec = [&](int p) { return static_cast<double>(b.phase[p] - a.phase[p]) / qpc_freq(); };
    char t[512];
    std::string out;
    snprintf(t, sizeof t, "load %llu: %.2f s in %u loading screen%s", static_cast<unsigned long long>(ep.number), total_s, ep.parts,
             ep.parts == 1 ? "" : "s");
    out += t;
    // the game's presenting thread: on the CPU (guest code, its file decompression included), in system calls (IPC: services and
    // file reads; waits), and everything waiting for the GPU
    double cpu_s = -1;
    if (a.game_cycles && b.game_cycles >= a.game_cycles && b.tsc > a.tsc && b.qpc > a.qpc) {
        const double tsc_per_s = static_cast<double>(b.tsc - a.tsc) / total_s;
        if (tsc_per_s > 0) cpu_s = static_cast<double>(b.game_cycles - a.game_cycles) / tsc_per_s;
    }
    if (cpu_s >= 0) snprintf(t, sizeof t, "; game presenting thread: on the CPU %.2f s", cpu_s);
    else snprintf(t, sizeof t, "; game presenting thread: on the CPU (unknown)");
    out += t;
    snprintf(t, sizeof t, ", in system calls %.2f s (IPC and file reads %.2f, waits %.2f; the CPU part of system calls is in both)", sec(kHpGameSvc), sec(kHpGameIpc),
             sec(kHpGameWait));
    out += t;
    snprintf(t, sizeof t, "; GPU sync waits (summed over the game's threads) %.2f s, present back pressure %.2f s", sec(kHpGameSyncWait),
             sec(kHpGameBackpressure));
    out += t;
    snprintf(t, sizeof t, "; render thread: replay %.2f s (uploads %.2f [take %.2f, prepare %.2f, staging %.2f], image creation %.2f, "
             "pipeline creation %.2f, GPU slot waits %.2f, lock waits %.2f), present %.2f s (limiter %.2f), idle %.2f s",
             sec(kHpRenderReplay), sec(kHpRenderUpload), sec(kHpRenderTexTake), sec(kHpRenderTexPrep), sec(kHpRenderTexStaging),
             sec(kHpRenderImage), sec(kHpRenderPipeline), sec(kHpRenderGpuWait), sec(kHpRenderLockWait), sec(kHpRenderPresent),
             sec(kHpRenderLimiter), sec(kHpRenderIdle));
    out += t;
    snprintf(t, sizeof t, "; summed over all threads: write-fault handler %.2f s, write-watch arming %.2f s, memory pool imports %.2f s; "
             "page faults +%u", sec(kHpFaults), sec(kHpWwArm), sec(kHpPoolImport), static_cast<uint32_t>(b.faults - a.faults));
    out += t;
    const size_t ns = std::min(a.ns, b.ns);
    bool any = false;
    for (size_t i = 0; i < ns; i++) {
        if (!g_src[i].counter || b.val[i] <= a.val[i]) continue;
        out += any ? ", " : "; during it (counters, all threads): ";
        out += g_src[i].label;
        snprintf(t, sizeof t, " +%llu", static_cast<unsigned long long>(b.val[i] - a.val[i]));
        out += t;
        any = true;
    }
    return out;
}

// The run record's fields of a load (number, seconds, loading screens, page faults); "" when the run record is off.
void load_event_fields(const LoadEpisode& ep, std::string& out) {
    if (!runlog_on()) return;
    char t[192];
    snprintf(t, sizeof t, "\"n\":%llu,\"s\":%.3f,\"parts\":%u,\"faults\":%llu", static_cast<unsigned long long>(ep.number),
             static_cast<double>(ep.end.qpc - ep.start.qpc) / qpc_freq(), ep.parts, static_cast<unsigned long long>(ep.end.faults - ep.start.faults));
    out = t;
}

// From the presenting thread at every frame: logs and closes an episode whose last loading screen ended kLoadQuietMs ago.
void load_episode_tick() {
    if (!g_load_ep_open.load(std::memory_order_relaxed)) return;
    std::string line, ev;
    {
        std::lock_guard<std::mutex> lk(g_load_mu);
        if (!g_load_ep.open || !g_load_ep.end_ms || tick_ms() - g_load_ep.end_ms < kLoadQuietMs) return;
        line = load_line(g_load_ep);
        load_event_fields(g_load_ep, ev);
        g_load_ep.open = false;
        g_load_prev_ok = g_load_prev2_ok = false;  // the next frames take fresh ones
        g_load_cand_ok = false;
        g_load_ep_open.store(false, std::memory_order_relaxed);
    }
    NXLOG_I("load", "%s", line.c_str());
    if (!ev.empty()) runlog_event("load", ev + ",\"text\":" + runlog_str(line));
}
}  // namespace

void load_log_flush() {
    if (!g_load_ep_open.load(std::memory_order_relaxed)) return;
    std::string line, ev;
    {
        std::lock_guard<std::mutex> lk(g_load_mu);
        if (!g_load_ep.open) return;
        if (!g_load_ep.end_ms) load_snap(g_load_ep.end);      // still on a loading screen: up to now
        line = load_line(g_load_ep) + " (logged at exit)";
        load_event_fields(g_load_ep, ev);
        g_load_ep.open = false;
        g_load_ep_open.store(false, std::memory_order_relaxed);
    }
    NXLOG_I("load", "%s", line.c_str());
    if (!ev.empty()) runlog_event("load", ev + ",\"at_exit\":true,\"text\":" + runlog_str(line));
}

void note_load_frame(bool low, bool stalled) {
    if (!load_log_on()) return;
    std::lock_guard<std::mutex> lk(g_load_mu);
    if (g_load_ep.open) {
        if (stalled) {
            load_snap(g_load_last_stall);
            g_load_stall_ok = true;
        }
    } else {
        // The start of a possible load: the frame before the first frame of a low-draw run (two frames back when the frame before it
        // stalled on a full frame: the game froze on the area's last frame), or before a stall inside one (a menu that then loads).
        // A candidate with no stall in it is replaced by a stall, and one over 1.5 s old that led to no load by the next.
        if (!low) {
            g_load_cand_ok = false;
        } else if (!g_load_low) {
            const bool back2 = g_load_prev_stalled && g_load_prev2_ok;
            if (back2 || g_load_prev_ok) {
                g_load_cand = back2 ? g_load_prev2 : g_load_prev;
                g_load_cand_ok = true;
                g_load_cand_stall = back2 || stalled;
            }
        } else if (stalled && g_load_prev_ok &&
                   (!g_load_cand_ok || !g_load_cand_stall || static_cast<double>(qpc() - g_load_cand.qpc) / qpc_freq() > 1.5)) {
            g_load_cand = g_load_prev;
            g_load_cand_ok = true;
            g_load_cand_stall = true;
        }
        g_load_prev2 = g_load_prev;
        g_load_prev2_ok = g_load_prev_ok;
        load_snap(g_load_prev);
        g_load_prev_ok = true;
        if (stalled) {                     // the stall that starts a load comes before it opens: the end may be this one
            g_load_last_stall = g_load_prev;
            g_load_stall_ok = true;
        }
    }
    g_load_prev_stalled = stalled;
    g_load_low = low;
}

void note_loading(bool loading) {
    if (load_log_on()) {
        std::lock_guard<std::mutex> lk(g_load_mu);
        LoadEpisode& ep = g_load_ep;
        if (loading) {
            if (!ep.open) {
                ep = LoadEpisode{};
                ep.open = true;
                ep.number = ++g_load_ep_count;
                if (g_load_cand_ok) ep.start = g_load_cand;
                else load_snap(ep.start);
                g_load_cand_ok = false;
                g_load_stall_ok = g_load_stall_ok && g_load_last_stall.qpc >= ep.start.qpc;
                g_load_ep_open.store(true, std::memory_order_relaxed);
            }
            ep.parts++;
            ep.end_ms = 0;
        } else if (ep.open) {
            if (g_load_low && g_load_stall_ok) ep.end = g_load_last_stall;   // ended on a light screen: the load ended at its last stall
            else load_snap(ep.end);
            ep.end_ms = tick_ms();
        }
    }
    const uint64_t now = tick_ms();
    if (loading) {
        g_load_start_ms.store(now, std::memory_order_relaxed);
        g_load_starts.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_load_end_ms.store(now, std::memory_order_relaxed);
    }
    if (g_loading.exchange(loading, std::memory_order_acq_rel) != loading && runlog_on())
        runlog_event(loading ? "loading_on" : "loading_off", std::string("\"draws\":") + std::to_string(g_last_draws.load(std::memory_order_relaxed)));
}
LoadInfo load_info() {
    LoadInfo li;
    li.loading = g_loading.load(std::memory_order_acquire);
    li.starts = g_load_starts.load(std::memory_order_relaxed);
    li.last_start_ms = g_load_start_ms.load(std::memory_order_relaxed);
    li.last_end_ms = g_load_end_ms.load(std::memory_order_relaxed);
    li.last_draws = g_last_draws.load(std::memory_order_relaxed);
    return li;
}

bool hitch_frame_age(uint64_t* frames, double* age_ms) {
    const uint64_t n = g_ring_n.load(std::memory_order_acquire);
    if (n == 0) return false;
    const uint64_t t = g_ring[(n - 1) % kRing].load(std::memory_order_relaxed);
    const uint64_t now = qpc();
    if (frames) *frames = n;
    if (age_ms) *age_ms = now > t ? static_cast<double>(now - t) * 1000.0 / qpc_freq() : 0.0;
    return true;
}

uint64_t hitch_ticks() { return qpc(); }
void hitch_phase_add(int phase, uint64_t ticks) {
    if (phase >= 0 && phase < kHpCount) g_phase[phase].fetch_add(ticks, std::memory_order_relaxed);
}
void hitch_set_render_thread() { t_render_thread = true; }
bool hitch_on_render_thread() { return t_render_thread; }
bool hitch_on_game_present_thread() { return t_game_present_thread; }
bool hitch_waits_on() {
    static const bool on = [] {
        const bool v = config_get_bool("diag", "hitch_waits", false);
        if (v) NXLOG_I("diag", "[diag] hitch_waits on: a slow frame's hitch line names the presenting game thread's longest wait (1 ms or more) and its call site");
        return v;
    }();
    return on;
}
void hitch_note_game_wait(uint32_t svc, uint64_t t0, uint64_t t1, uint64_t site0, uint64_t site1, uint64_t what, uint64_t timeout_ns) {
    gw_lock();
    if (t1 - t0 > g_gw.t1 - g_gw.t0) {
        g_gw.t0 = t0;
        g_gw.t1 = t1;
        g_gw.site0 = site0;
        g_gw.site1 = site1;
        g_gw.what = what;
        g_gw.timeout = timeout_ns;
        g_gw.svc = svc;
    }
    g_gw_lock.clear(std::memory_order_release);
}
void hitch_note_game_present() {
#ifdef _WIN32
    const bool game_thread_unset = !g_game_thread.load(std::memory_order_relaxed);
#else
    const bool game_thread_unset = g_game_thread.load(std::memory_order_relaxed) < 0;
#endif
    if (!t_game_present_thread && game_thread_unset) {
#ifdef _WIN32
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
        HANDLE expected = nullptr;
        if (h && !g_game_thread.compare_exchange_strong(expected, h)) CloseHandle(h);
#else
        clockid_t clk = 0;
        int expected = -1;
        if (pthread_getcpuclockid(pthread_self(), &clk) == 0) g_game_thread.compare_exchange_strong(expected, static_cast<int>(clk));
#endif
    }
    t_game_present_thread = true;
    const uint64_t t = qpc();
    const uint64_t prev = g_game_present_last.exchange(t, std::memory_order_relaxed);
    if (!prev || t <= prev) return;
    const uint64_t d = t - prev;
    uint64_t m = g_game_gap_max.load(std::memory_order_relaxed);
    while (d > m && !g_game_gap_max.compare_exchange_weak(m, d, std::memory_order_relaxed)) {}
}

namespace {
// Registration happens during other files' static initialization too, so this is a constant-initialized spinlock: a namespace-scope
// std::mutex may not be constructed yet then (and MSVC's constexpr mutex crashes with an older msvcp140.dll).
std::atomic_flag g_src_lock = ATOMIC_FLAG_INIT;
struct SrcLock {
    SrcLock() { while (g_src_lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield(); }
    ~SrcLock() { g_src_lock.clear(std::memory_order_release); }
};
void src_overflow(const char* label) {
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) NXLOG_W("hitch", "hitch line: more than %zu counters, '%s' and any later ones are left out", kMaxSources, label ? label : "?");
}
}  // namespace
void hitch_add_counter(const char* label, uint64_t (*fn)()) {
    SrcLock lk;                                   // sources also register lazily, from any thread
    const size_t i = g_nsrc.load();
    if (!fn) return;
    if (i >= kMaxSources) { src_overflow(label); return; }
    g_src[i] = {label, fn, nullptr};
    g_nsrc.store(i + 1, std::memory_order_release);
}

void hitch_add_level(const char* label, int64_t (*fn)()) {
    SrcLock lk;                                   // sources also register lazily, from any thread
    const size_t i = g_nsrc.load();
    if (!fn) return;
    if (i >= kMaxSources) { src_overflow(label); return; }
    g_src[i] = {label, nullptr, fn};
    g_nsrc.store(i + 1, std::memory_order_release);
}

void hitch_start() {
    if (!config_get_bool("diag", "hitch_log", true)) return;
    Monitor& s = mon();
    std::lock_guard<std::mutex> g(s.ctl);
    if (s.th.joinable()) return;
    const double summary_s = config_get_double("diag", "hitch_summary_s", 10.0);
    const double hitch_ms = config_get_double("diag", "hitch_ms", 50.0);
    g_t0_ticks.store(qpc());
    gw_lock();
    g_gw = GameWait{};   // [diag] hitch_waits: nothing from before the monitor started
    g_gw_lock.clear(std::memory_order_release);
    g_qpc0 = qpc();
    g_tsc0 = tsc_now();
    g_hitch_ticks.store(hitch_ms > 0 ? (uint64_t)(hitch_ms / 1000.0 * qpc_freq()) : 0);
    {
        std::lock_guard<std::mutex> lk(g_ev_mu);
        g_pending.clear();
    }
    {
        const size_t ns = g_nsrc.load(std::memory_order_acquire);
        for (size_t i = 0; i < ns; i++) g_prev_val[i] = g_src[i].counter ? g_src[i].counter() : (uint64_t)g_src[i].level();
        for (int i = 0; i < kHpCount; i++) g_prev_phase[i] = g_phase[i].load(std::memory_order_relaxed);
    }
    g_hitch_on.store(true);
    s.stop = false;
    s.th = std::thread(monitor_run, summary_s);
    static const bool report_registered = (diag_add_report(frame_times_report), true);   // the freeze dump shows the last 30 s of frame times
    (void)report_registered;
    NXLOG_I("diag", "hitch log: frame summary every %.0f s, frames over %.0f ms logged (at most one line per second)", summary_s, hitch_ms);
}

void hitch_stop() {
    Monitor& s = mon();
    std::lock_guard<std::mutex> g(s.ctl);
    g_hitch_on.store(false);
    if (!s.th.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(s.m);
        s.stop = true;
    }
    s.cv.notify_all();
    s.th.join();
}

std::string frame_times_summary(double window_s) {
    if (!(window_s > 0)) window_s = 30.0;
    const uint64_t now = qpc();
    const uint64_t n = g_ring_n.load(std::memory_order_acquire);
    if (n == 0) return "frame times: no frame was presented yet\n";
    std::vector<uint64_t> ts;       // ticks of the frames inside the window, newest first
    const uint64_t win_ticks = (uint64_t)(window_s * qpc_freq());
    for (uint64_t k = 0; k < n && k < kRing - 1; k++) {
        const uint64_t t = g_ring[(n - 1 - k) % kRing].load(std::memory_order_relaxed);
        if (t > now || now - t > win_ticks) break;
        ts.push_back(t);
    }
    char b[256];
    const double last_age = (double)(now - g_ring[(n - 1) % kRing].load(std::memory_order_relaxed)) / qpc_freq();
    if (ts.size() < 2) {
        snprintf(b, sizeof b, "frame times, last %.0f s: %zu frame(s); the last frame was presented %.1f s ago (%llu frames in all)\n", window_s, ts.size(), last_age, (unsigned long long)n);
        return b;
    }
    std::reverse(ts.begin(), ts.end());     // oldest first
    const size_t nb = (size_t)std::ceil(window_s);
    std::vector<unsigned> fps(nb, 0);
    std::vector<double> bworst(nb, 0.0);
    std::vector<double> dt;
    struct W { double ms, ago; };
    std::vector<W> frames;
    for (size_t i = 1; i < ts.size(); i++) {
        const double d = (double)(ts[i] - ts[i - 1]) * 1000.0 / qpc_freq();
        const double ago = (double)(now - ts[i]) / qpc_freq();
        dt.push_back(d);
        frames.push_back({d, ago});
        const size_t bi = std::min(nb - 1, (size_t)ago);
        fps[bi]++;
        bworst[bi] = std::max(bworst[bi], d);
    }
    const FrameStats st = stats_of(dt);
    std::string out;
    snprintf(b, sizeof b, "frame times, last %.0f s (%llu frames in all; the last one was presented %.1f s ago):\n", window_s, (unsigned long long)n, last_age);
    out += b;
    snprintf(b, sizeof b, "  %zu frames: mean %.1f fps, 1%% low %.1f fps, worst %.1f ms, %zu over 2x the median (%.1f ms)\n", st.frames, st.mean_fps, st.low1_fps, st.worst_ms, st.over2x, st.median_ms);
    out += b;
    out += "  fps per second (oldest first):";
    for (size_t i = nb; i-- > 0;) { snprintf(b, sizeof b, " %u", fps[i]); out += b; }
    out += "\n  worst frame ms per second (oldest first):";
    for (size_t i = nb; i-- > 0;) { snprintf(b, sizeof b, " %.0f", bworst[i]); out += b; }
    out += "\n";
    std::sort(frames.begin(), frames.end(), [](const W& a, const W& c) { return a.ms > c.ms; });
    out += "  slowest frames (ms@seconds before the end):";
    for (size_t i = 0; i < frames.size() && i < 6; i++) { snprintf(b, sizeof b, " %.1f@-%.1f", frames[i].ms, frames[i].ago); out += b; }
    out += "\n";
    return out;
}

void soak_start() {
    const std::string path = config_get_str("diag", "soak_csv", "");
    if (path.empty()) return;
    Sampler& s = smp();
    std::lock_guard<std::mutex> g(s.ctl);
    if (s.th.joinable()) return;
    s.f = fopen(path.c_str(), "ab");
    if (!s.f) {
        NXLOG_W("diag", "soak: cannot open %s", path.c_str());
        return;
    }
    const double iv = std::max(0.5, config_get_double("diag", "soak_interval_s", 10.0));
    s.stop = false;
    const double t0 = (double)qpc() / qpc_freq();
    s.th = std::thread(run, iv, t0);
    NXLOG_I("diag", "soak sampler: %s every %.1f s", path.c_str(), iv);
}

void soak_stop() {
    Sampler& s = smp();
    std::lock_guard<std::mutex> g(s.ctl);
    if (!s.th.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(s.m);
        s.stop = true;
    }
    s.cv.notify_all();
    s.th.join();
    if (s.f) { fclose(s.f); s.f = nullptr; }
}

}  // namespace nxrt
