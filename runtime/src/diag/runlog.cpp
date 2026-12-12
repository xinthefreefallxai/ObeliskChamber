// SPDX-License-Identifier: GPL-3.0-or-later
// Run record for tests (include/nxrt/runlog.h, docs/TESTING.md): the event file, the in-memory ring of the last events, the exit
// summary, machine telemetry, hitch stack captures and the per-frame CSV. Everything here is off unless a [diag] key (or
// `[dev] profile = test`) turns it on.
#include "nxrt/runlog.h"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/cpu_info.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/os/os.h"
#include "nxrt/runtime.h"

namespace nxrt {
namespace {

constexpr size_t kSlot = 256;             // bytes per ring line (longer events are cut there)
constexpr size_t kMaxRing = 4096;

std::atomic<bool> g_on{false};            // file or ring
std::atomic<bool> g_started{false};
std::atomic<bool> g_ended{false};
std::timed_mutex g_mu;                    // the file; never held while logging
FILE* g_file = nullptr;
char* g_ring = nullptr;                   // kSlot * g_ring_n bytes, allocated once and never freed
size_t g_ring_n = 0;
std::atomic<uint64_t> g_ring_head{0};     // events written to the ring so far
std::atomic<uint64_t> g_events{0};
std::atomic<uint64_t> g_hitch_events{0}, g_load_events{0};
std::atomic<bool> g_file_events{false};
std::mutex g_count_mu;
std::vector<std::pair<std::string, uint64_t>> g_counts;   // events by kind (few kinds: a vector)

// ---- watched values ([diag] watch) -------------------------------------------------------------------------------------------
struct Watch {
    std::string name;
    uint64_t addr = 0;
    std::vector<uint64_t> offs;   // each: read a pointer at the current address, add the offset
    int size = 4;
    char type = 'u';              // u unsigned, i signed, f float
    std::atomic<double> value{0};
    std::atomic<bool> valid{false};
    uint32_t events = 0;          // presenting thread only
};
std::vector<std::unique_ptr<Watch>> g_watches;   // fixed after runlog_start

bool read_bytes(uint64_t a, void* out, size_t n) {
    return a && os::vm_read_guarded(reinterpret_cast<const void*>(a), out, n);
}

bool read_watch(const Watch& w, double* v) {
    uint64_t a = w.addr;
    for (uint64_t off : w.offs) {
        uint64_t p = 0;
        if (!read_bytes(a, &p, 8) || !p) return false;
        a = p + off;
    }
    uint8_t b[8] = {};
    if (!read_bytes(a, b, static_cast<size_t>(w.size))) return false;
    if (w.type == 'f') {
        float f;
        std::memcpy(&f, b, 4);
        *v = f;
    } else if (w.type == 'i') {
        int32_t i;
        std::memcpy(&i, b, 4);
        *v = i;
    } else {
        uint64_t u = 0;
        std::memcpy(&u, b, static_cast<size_t>(w.size));
        *v = static_cast<double>(u);
    }
    return true;
}

// "name@0x7101234560>0x18>0x8:u32" -> Watch; false (with *err) when it cannot be read as one
bool parse_watch(const std::string& spec, Watch& w, std::string* err) {
    const size_t at = spec.find('@');
    if (at == std::string::npos || at == 0) return *err = "no name@address", false;
    w.name = spec.substr(0, at);
    std::string rest = spec.substr(at + 1), type = "u32";
    if (const size_t c = rest.find(':'); c != std::string::npos) type = rest.substr(c + 1), rest = rest.substr(0, c);
    size_t i = 0;
    bool first = true;
    while (i <= rest.size()) {
        const size_t gt = rest.find('>', i);
        const std::string tok = rest.substr(i, gt == std::string::npos ? std::string::npos : gt - i);
        char* end = nullptr;
        const uint64_t x = std::strtoull(tok.c_str(), &end, 16);
        if (tok.empty() || !end || *end) return *err = "'" + tok + "' is not a hex number", false;
        if (first) w.addr = x;
        else w.offs.push_back(x);
        first = false;
        if (gt == std::string::npos) break;
        i = gt + 1;
    }
    if (type == "u8") w.size = 1;
    else if (type == "u16") w.size = 2;
    else if (type == "u32") w.size = 4;
    else if (type == "u64") w.size = 8;
    else if (type == "i32") w.size = 4, w.type = 'i';
    else if (type == "f32") w.size = 4, w.type = 'f';
    else return *err = "unknown type '" + type + "' (u8 u16 u32 u64 i32 f32)", false;
    return true;
}

void check_watches() {
    for (auto& wp : g_watches) {
        Watch& w = *wp;
        double v = 0;
        const bool ok = read_watch(w, &v);
        const bool was = w.valid.load(std::memory_order_relaxed);
        const double old = w.value.load(std::memory_order_relaxed);
        if (ok == was && (!ok || v == old || (v != v && old != old))) continue;   // NaN: unchanged when both are
        w.value.store(v, std::memory_order_relaxed);
        w.valid.store(ok, std::memory_order_release);
        if (++w.events > 1000) continue;   // a value that changes all the time (a timer): the first 1000 changes only
        char b[160];
        char nv[40], no[40];   // JSON has no NaN or infinity: null
        if (std::isfinite(v)) std::snprintf(nv, sizeof nv, "%.17g", v);
        else std::snprintf(nv, sizeof nv, "null");
        if (std::isfinite(old)) std::snprintf(no, sizeof no, "%.17g", old);
        else std::snprintf(no, sizeof no, "null");
        if (ok && was) std::snprintf(b, sizeof b, ",\"v\":%s,\"old\":%s", nv, no);
        else if (ok) std::snprintf(b, sizeof b, ",\"v\":%s", nv);
        else std::snprintf(b, sizeof b, ",\"unreadable\":true");
        runlog_event("watch", "\"name\":" + runlog_str(w.name) + b + (w.events == 1000 ? ",\"last\":true" : ""));
    }
}

// ---- log lines by tag ([diag] log_events) ------------------------------------------------------------------------------------
std::vector<std::string> g_log_tags;   // fixed after runlog_start

uint64_t g_qpf = 0, g_qpc0 = 0;   // os::time_frequency / os::time_ticks at runlog_start (QPC on Windows, CLOCK_MONOTONIC on Linux)

double now_s() {
    if (const double u = log_uptime(); u > 0) return u;
    return g_qpf ? static_cast<double>(os::time_ticks() - g_qpc0) / static_cast<double>(g_qpf) : 0.0;
}

void appendf(std::string& out, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;
void appendf(std::string& out, const char* fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) out.append(b, std::min<size_t>(static_cast<size_t>(n), sizeof b - 1));
}

std::string line_of(const char* kind, const std::string& fields) {
    std::string l;
    l.reserve(64 + fields.size());
    appendf(l, "{\"t\":%.3f,\"f\":%llu,\"k\":", now_s(), static_cast<unsigned long long>(diag_frame_count()));
    l += runlog_str(kind ? kind : "?");
    if (!fields.empty()) {
        l += ',';
        l += fields;
    }
    l += "}\n";
    return l;
}

void ring_put(const std::string& line) {
    if (!g_ring || !g_ring_n) return;
    const uint64_t i = g_ring_head.fetch_add(1, std::memory_order_relaxed);
    char* slot = g_ring + (i % g_ring_n) * kSlot;
    size_t n = std::min(line.size(), kSlot - 1);
    if (n && line[n - 1] == '\n') n--;
    slot[0] = 0;                              // a reader that comes now sees an empty line, not half of two
    std::memcpy(slot + 1, line.data() + 1, n > 1 ? n - 1 : 0);
    slot[n] = 0;
    std::atomic_thread_fence(std::memory_order_release);
    slot[0] = n ? line[0] : 0;
}

// try_only: the crash path (the lock's owner may be the thread that crashed). Otherwise a bounded wait, so an event written from inside a
// crash or freeze report (the log's error hook) can never hang the process.
std::atomic<bool> g_closed{false};   // the exit summary is written: the file's last line stays the summary

void file_put(const std::string& line, bool try_only, bool last = false) {
    std::unique_lock<std::timed_mutex> lk(g_mu, std::defer_lock);
    if (try_only ? !lk.try_lock() : !lk.try_lock_for(std::chrono::milliseconds(200))) return;
    if (!g_file || g_closed.load(std::memory_order_relaxed)) return;
    if (last) g_closed.store(true, std::memory_order_relaxed);
    std::fwrite(line.data(), 1, line.size(), g_file);
    std::fflush(g_file);
}

// ---- manifest ---------------------------------------------------------------------------------------------------------------
std::string iso_time(bool utc) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    if (utc) gmtime_s(&tm, &t);
    else localtime_s(&tm, &t);
#else
    if (utc) gmtime_r(&t, &tm);
    else localtime_r(&t, &tm);
#endif
    char b[64];
    std::strftime(b, sizeof b, utc ? "%Y-%m-%dT%H:%M:%SZ" : "%Y-%m-%dT%H:%M:%S", &tm);
    std::string s = b;
    if (!utc) {   // the offset from UTC, so a report can show the local time of the PC (Eastern on both test PCs)
#ifdef _WIN32
        TIME_ZONE_INFORMATION tz{};
        const DWORD r = GetTimeZoneInformation(&tz);
        long bias = tz.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : r == TIME_ZONE_ID_STANDARD ? tz.StandardBias : 0);
        const long off = -bias;
#else
        const long off = tm.tm_gmtoff / 60;
#endif
        appendf(s, "%c%02ld:%02ld", off < 0 ? '-' : '+', std::labs(off) / 60, std::labs(off) % 60);
    }
    return s;
}

#ifdef _WIN32
std::string windows_version() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (HMODULE nt = GetModuleHandleW(L"ntdll.dll"))
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion")))) fn(&v);
    char b[64];
    std::snprintf(b, sizeof b, "%lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    return b;
}
#else
std::string linux_version() {   // the kernel's release, as uname -r
    utsname u{};
    return uname(&u) == 0 ? std::string(u.release) : std::string();
}
#endif

std::string cwd() {
    std::error_code ec;
    const std::u8string u = std::filesystem::current_path(ec).u8string();
    return ec ? std::string() : std::string(u.begin(), u.end());
}

std::string command_line() {
#ifdef _WIN32
    return GetCommandLineA();
#else
    std::ifstream in("/proc/self/cmdline", std::ios::binary);   // the arguments, each ended by a NUL
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!s.empty() && s.back() == '\0') s.pop_back();
    std::replace(s.begin(), s.end(), '\0', ' ');
    return s;
#endif
}

unsigned logical_cpus() {
#ifdef _WIN32
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors;
#else
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<unsigned>(n) : 1u;
#endif
}

std::string manifest_fields() {
    std::string f;
    f += "\"schema\":1";
    f += ",\"build\":" + runlog_str(app_build());
    f += ",\"abi\":" + runlog_str(abi_source());
    f += ",\"exe\":" + runlog_str(os::exe_path());
    f += ",\"cwd\":" + runlog_str(cwd());
    f += ",\"cmdline\":" + runlog_str(command_line());
    f += ",\"pid\":" + std::to_string(os::process_id());
    f += ",\"time_local\":" + runlog_str(iso_time(false));
    f += ",\"time_utc\":" + runlog_str(iso_time(true));
#ifdef _WIN32
    f += ",\"windows\":" + runlog_str(windows_version());
#else
    f += ",\"linux\":" + runlog_str(linux_version());
#endif
    f += ",\"cpu\":" + runlog_str(cpu::summary_line());
    f += ",\"power\":" + runlog_str(cpu::power_line());
    if (const uint64_t ram = os::physical_memory_bytes()) appendf(f, ",\"ram_mb\":%llu", static_cast<unsigned long long>(ram >> 20));
    appendf(f, ",\"logical_cpus\":%u", logical_cpus());
    f += ",\"ini\":" + runlog_str(config_file_path());
    f += ",\"log\":" + runlog_str(log_path());
    f += ",\"profile\":" + runlog_str(config_profile());
    // every setting given (ini, environment, profile): what the run was, beside the defaults the code has
    f += ",\"settings\":[";
    bool first = true;
    for (const ConfigEntry& e : config_given()) {
        if (!first) f += ',';
        first = false;
        f += "{\"s\":" + runlog_str(e.section) + ",\"k\":" + runlog_str(e.key) + ",\"v\":" + runlog_str(e.value) + ",\"src\":" + runlog_str(e.source) + "}";
    }
    f += "]";
    return f;
}

// ---- telemetry ----------------------------------------------------------------------------------------------------------------
// NVML (NVIDIA Management Library) is part of NVIDIA's driver: loaded at run time, never linked, so other GPUs simply have no GPU figures.
// Only the documented C entry points are used. Types as in nvml.h.
struct Nvml {
    using Dev = void*;
    struct Util { unsigned gpu, memory; };
    struct Mem { unsigned long long total, free, used; };
    void* dll = nullptr;   // HMODULE on Windows, os::DynLib* on Linux
    int (*init)() = nullptr;
    int (*count)(unsigned*) = nullptr;
    int (*handle)(unsigned, Dev*) = nullptr;
    int (*name)(Dev, char*, unsigned) = nullptr;
    int (*clock)(Dev, int, unsigned*) = nullptr;
    int (*temp)(Dev, int, unsigned*) = nullptr;
    int (*power)(Dev, unsigned*) = nullptr;
    int (*util)(Dev, Util*) = nullptr;
    int (*mem)(Dev, Mem*) = nullptr;
    int (*throttle)(Dev, unsigned long long*) = nullptr;
    int (*pstate)(Dev, int*) = nullptr;
    int (*driver)(char*, unsigned) = nullptr;
    Dev dev = nullptr;
    std::string driver_version;

    template <class F> bool get(F& fn, const char* sym) {
#ifdef _WIN32
        fn = reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(dll), sym)));
#else
        fn = reinterpret_cast<F>(os::dynlib_symbol(static_cast<os::DynLib*>(dll), sym));
#endif
        return fn != nullptr;
    }
    // gpu_name: the Vulkan device's name, to pick the same GPU on a PC with two NVIDIA cards ("" = the first)
    bool open(const std::string& gpu_name) {
#ifdef _WIN32
        dll = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
        dll = os::dynlib_open("libnvidia-ml.so.1");
#endif
        if (!dll) return false;
        if (!get(init, "nvmlInit_v2") || !get(count, "nvmlDeviceGetCount_v2") || !get(handle, "nvmlDeviceGetHandleByIndex_v2") ||
            !get(clock, "nvmlDeviceGetClockInfo") || !get(temp, "nvmlDeviceGetTemperature") || !get(power, "nvmlDeviceGetPowerUsage") ||
            !get(util, "nvmlDeviceGetUtilizationRates"))
            return false;
        get(name, "nvmlDeviceGetName");
        get(mem, "nvmlDeviceGetMemoryInfo");
        get(throttle, "nvmlDeviceGetCurrentClocksEventReasons") || get(throttle, "nvmlDeviceGetCurrentClocksThrottleReasons");
        get(pstate, "nvmlDeviceGetPerformanceState");
        get(driver, "nvmlSystemGetDriverVersion");
        if (init() != 0) return false;
        unsigned n = 0;
        if (count(&n) != 0 || n == 0) return false;
        for (unsigned i = 0; i < n; i++) {
            Dev d = nullptr;
            if (handle(i, &d) != 0) continue;
            if (!dev) dev = d;
            char nm[96] = {};
            if (!gpu_name.empty() && name && name(d, nm, sizeof nm) == 0 && gpu_name.find(nm) != std::string::npos) {
                dev = d;
                break;
            }
        }
        if (driver) {
            char v[96] = {};
            if (driver(v, sizeof v) == 0) driver_version = v;
        }
        return dev != nullptr;
    }
};

struct Threads {
    std::mutex m;
    std::condition_variable cv;
    bool stop = false;
};
Threads& threads() {
    static Threads* t = new Threads;   // never destroyed: detached threads read it
    return *t;
}
bool wait_stop(double s) {
    Threads& t = threads();
    std::unique_lock<std::mutex> lk(t.m);
    return t.cv.wait_for(lk, std::chrono::duration<double>(s), [&] { return t.stop; });
}

std::mutex g_gpu_mu;
std::string g_gpu_name;   // the Vulkan device's name, once known

// CPU time since boot, in one unit per platform (100 ns on Windows, clock ticks of /proc/stat on Linux): the whole machine's (idle
// included) and its idle part, and this process's (kernel + user). Only ratios of differences are used.
struct CpuTimes {
    uint64_t sys_total = 0, sys_idle = 0, proc = 0;
};
#ifdef _WIN32
uint64_t ft(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }
CpuTimes cpu_times() {
    CpuTimes t;
    FILETIME si{}, sk{}, su{}, pc{}, pe{}, pk{}, pu{};
    GetSystemTimes(&si, &sk, &su);
    GetProcessTimes(GetCurrentProcess(), &pc, &pe, &pk, &pu);
    t.sys_total = ft(sk) + ft(su);   // kernel includes idle
    t.sys_idle = ft(si);
    t.proc = ft(pk) + ft(pu);
    return t;
}
#else
CpuTimes cpu_times() {
    CpuTimes t;
    std::ifstream in("/proc/stat");
    std::string cpu;
    uint64_t v[8] = {};   // user nice system idle iowait irq softirq steal
    if (in >> cpu && cpu == "cpu") {
        for (uint64_t& x : v) in >> x;
        for (uint64_t x : v) t.sys_total += x;
        t.sys_idle = v[3] + v[4];
    }
    rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) == 0) {   // microseconds, to clock ticks
        static const double hz = static_cast<double>(sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100);
        const double us = static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1e6 + static_cast<double>(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec);
        t.proc = static_cast<uint64_t>(us * hz / 1e6);
    }
    return t;
}
// The cores' current and highest clocks from cpufreq (kHz in sysfs): false without cpufreq (a VM, some containers).
bool cpu_mhz(unsigned n, unsigned long* mx, unsigned long* mean, unsigned long* lim) {
    unsigned long sum = 0, got = 0;
    *mx = *lim = 0;
    for (unsigned i = 0; i < n; i++) {
        const std::string d = "/sys/devices/system/cpu/cpu" + std::to_string(i) + "/cpufreq/";
        unsigned long cur = 0, max = 0;
        std::ifstream c(d + "scaling_cur_freq"), m(d + "scaling_max_freq");
        if (!(c >> cur)) continue;
        if (m >> max) *lim = std::max(*lim, max / 1000);
        *mx = std::max(*mx, cur / 1000);
        sum += cur / 1000;
        got++;
    }
    *mean = got ? sum / got : 0;
    return got != 0;
}
#endif
// The highest private commit seen (os::private_bytes): Linux keeps no peak of its own (Windows: PeakPagefileUsage), so the
// telemetry samples and the end of the run update it.
std::atomic<uint64_t> g_private_peak{0};
uint64_t private_now() {
    const uint64_t b = os::private_bytes();
    uint64_t p = g_private_peak.load(std::memory_order_relaxed);
    while (b > p && !g_private_peak.compare_exchange_weak(p, b, std::memory_order_relaxed)) {}
    return b;
}

void telemetry_loop(double period_s) {
    log_set_thread_name("telemetry");
    Nvml nv;
    bool nv_tried = false, nv_ok = false;
    CpuTimes t0 = cpu_times();
    const double ncpu = logical_cpus() ? logical_cpus() : 1;
#ifdef _WIN32
    // CPU clock: CallNtPowerInformation(ProcessorInformation) from powrprof.dll, loaded here (as cpu_info.cpp does)
    struct PPI { ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState; };
    using CNPI = LONG(WINAPI*)(int, void*, ULONG, void*, ULONG);
    HMODULE pp = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CNPI cnpi = pp ? reinterpret_cast<CNPI>(reinterpret_cast<void*>(GetProcAddress(pp, "CallNtPowerInformation"))) : nullptr;
    std::vector<PPI> ppi(static_cast<size_t>(ncpu));
#endif
    while (!wait_stop(period_s)) {
        // the GPU's name is known only after the device is made: try NVML once it is (or after 30 s without one)
        if (!nv_tried) {
            std::string gpu;
            {
                std::lock_guard<std::mutex> lk(g_gpu_mu);
                gpu = g_gpu_name;
            }
            if (!gpu.empty() || now_s() > 30) {
                nv_tried = true;
                nv_ok = nv.open(gpu);
                runlog_event("tel_gpu", std::string("\"nvml\":") + (nv_ok ? "true" : "false") + ",\"driver\":" + runlog_str(nv.driver_version) +
                                            (nv_ok ? "" : ",\"note\":\"no NVML (not an NVIDIA GPU, or no driver library): GPU figures not available\""));
            }
        }
        std::string f;
        const CpuTimes t1 = cpu_times();
        const double sys_total = static_cast<double>(t1.sys_total - t0.sys_total);
        const double sys_idle = static_cast<double>(t1.sys_idle - t0.sys_idle);
        const double proc = static_cast<double>(t1.proc - t0.proc);
        if (sys_total > 0) {
            const double busy = (sys_total - sys_idle) / sys_total * 100.0;
            const double ours = proc / sys_total * 100.0;
            // in "CPUs": 1.0 = one logical processor kept busy
            appendf(f, "\"cpu_sys\":%.1f,\"cpu_proc\":%.1f,\"cpu_other\":%.1f,\"cpu_other_cpus\":%.2f", busy, ours, std::max(0.0, busy - ours),
                    std::max(0.0, busy - ours) / 100.0 * ncpu);
        }
        t0 = t1;
#ifdef _WIN32
        if (cnpi && cnpi(11 /* ProcessorInformation */, nullptr, 0, ppi.data(), static_cast<ULONG>(ppi.size() * sizeof(PPI))) == 0) {
            ULONG mx = 0, sum = 0, lim = 0;
            for (const PPI& p : ppi) mx = std::max(mx, p.CurrentMhz), sum += p.CurrentMhz, lim = std::max(lim, p.MhzLimit);
            appendf(f, ",\"cpu_mhz_max\":%lu,\"cpu_mhz_mean\":%lu,\"cpu_mhz_limit\":%lu", mx, ppi.empty() ? 0 : sum / static_cast<ULONG>(ppi.size()), lim);
        }
#else
        if (unsigned long mx = 0, mean = 0, lim = 0; cpu_mhz(static_cast<unsigned>(ncpu), &mx, &mean, &lim))
            appendf(f, ",\"cpu_mhz_max\":%lu,\"cpu_mhz_mean\":%lu,\"cpu_mhz_limit\":%lu", mx, mean, lim);
#endif
        if (os::SystemMem sm{}; os::system_memory(&sm)) appendf(f, ",\"ram_free_mb\":%llu", static_cast<unsigned long long>(sm.ram_avail >> 20));
        if (os::MemUse mu{}; os::mem_use(&mu))
            appendf(f, ",\"ws_mb\":%llu,\"private_mb\":%llu", static_cast<unsigned long long>(mu.resident >> 20),
                    static_cast<unsigned long long>(private_now() >> 20));
        if (nv_ok) {
            unsigned gclk = 0, mclk = 0, t = 0, mw = 0;
            Nvml::Util u{};
            if (nv.clock(nv.dev, 0, &gclk) == 0) appendf(f, ",\"gpu_mhz\":%u", gclk);
            if (nv.clock(nv.dev, 2, &mclk) == 0) appendf(f, ",\"gpu_mem_mhz\":%u", mclk);
            if (nv.temp(nv.dev, 0, &t) == 0) appendf(f, ",\"gpu_c\":%u", t);
            if (nv.power(nv.dev, &mw) == 0) appendf(f, ",\"gpu_w\":%.1f", mw / 1000.0);
            if (nv.util(nv.dev, &u) == 0) appendf(f, ",\"gpu_use\":%u,\"gpu_mem_use\":%u", u.gpu, u.memory);
            Nvml::Mem m{};
            if (nv.mem && nv.mem(nv.dev, &m) == 0) appendf(f, ",\"vram_used_mb\":%llu", m.used >> 20);
            unsigned long long tr = 0;
            if (nv.throttle && nv.throttle(nv.dev, &tr) == 0) appendf(f, ",\"gpu_throttle\":\"0x%llx\"", tr);
            int ps = -1;
            if (nv.pstate && nv.pstate(nv.dev, &ps) == 0) appendf(f, ",\"gpu_pstate\":%d", ps);
        }
        // the draws of the last frame: a run that sat on the title screen (or a loading screen) shows far fewer than one in play
        appendf(f, ",\"draws\":%u", load_info().last_draws);
        runlog_event("tel", f);
    }
}

// ---- hitch stacks -----------------------------------------------------------------------------------------------------------
void hitch_stacks_loop(double ms, double gap_s, int max_n) {
    log_set_thread_name("hitchcap");
    int taken = 0;
    uint64_t done_for = ~0ull;     // the frame number (frames presented) a capture was taken in
    double last = -1e9;
    while (!wait_stop(0.005) && taken < max_n) {
        uint64_t frames = 0;
        double age = 0;
        if (!hitch_frame_age(&frames, &age)) continue;
        if (age < ms || frames == done_for) continue;
        const double now = now_s();
        if (now - last < gap_s) continue;
        LoadInfo li = load_info();
        done_for = frames;
        last = now;
        taken++;
        const double t0 = now_s();
        std::string dump = diag_thread_dump();
        const double took = (now_s() - t0) * 1000.0;
        std::string f;
        appendf(f, "\"frame\":%llu,\"age_ms\":%.1f,\"capture_ms\":%.1f,\"loading\":%s,\"n\":%d,", static_cast<unsigned long long>(frames + 1), age, took,
                li.loading ? "true" : "false", taken);
        f += "\"stacks\":" + runlog_str(dump);
        runlog_event("hitch_stacks", f);
    }
}

// ---- log errors and warnings ------------------------------------------------------------------------------------------------
// The first 200 of each, then one "log_limit" event; the exit summary has the full counts.
std::atomic<int> g_log_e{0}, g_log_w{0};
void log_event(LogLevel l, const char* tag, const char* msg) {
    if (l > LogLevel::Warn) {   // an Info line of a tag in [diag] log_events
        for (const std::string& t : g_log_tags)
            if (t == tag) {
                runlog_event("logline", "\"tag\":" + runlog_str(tag) + ",\"msg\":" + runlog_str(msg));
                break;
            }
        return;
    }
    std::atomic<int>& n = l == LogLevel::Error ? g_log_e : g_log_w;
    const int k = n.fetch_add(1, std::memory_order_relaxed);
    const char* kind = l == LogLevel::Error ? "log_error" : "log_warn";
    if (k < 200) runlog_event(kind, "\"tag\":" + runlog_str(tag) + ",\"msg\":" + runlog_str(msg));
    else if (k == 200) runlog_event("log_limit", std::string("\"level\":\"") + (l == LogLevel::Error ? "error" : "warn") + "\",\"after\":200");
}

// ---- frame CSV ----------------------------------------------------------------------------------------------------------------
FILE* g_csv = nullptr;
std::atomic_flag g_csv_busy = ATOMIC_FLAG_INIT;
uint64_t g_csv_prev_qpc = 0, g_csv_n = 0;
double g_csv_prev[5] = {};

}  // namespace

std::string runlog_str(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 2);
    o += '"';
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    std::snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    o += '"';
    return o;
}

bool runlog_on() { return g_on.load(std::memory_order_relaxed); }
bool runlog_file_events() { return g_file_events.load(std::memory_order_relaxed); }

void runlog_event(const char* kind, const std::string& fields) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const std::string line = line_of(kind, fields);
    g_events.fetch_add(1, std::memory_order_relaxed);
    // A crash inside the count update (a fault in emplace_back on a corrupt heap) reaches here again on the same thread through the crash
    // report's log lines: that call skips the count instead of locking g_count_mu a second time.
    static thread_local bool t_counting = false;
    if (!t_counting) {
        t_counting = true;
        std::lock_guard<std::mutex> lk(g_count_mu);
        const char* k = kind ? kind : "?";
        auto it = std::find_if(g_counts.begin(), g_counts.end(), [&](const auto& p) { return p.first == k; });
        if (it == g_counts.end()) g_counts.emplace_back(k, 1);
        else it->second++;
        t_counting = false;
    }
    if (kind && !std::strcmp(kind, "hitch")) g_hitch_events.fetch_add(1, std::memory_order_relaxed);
    if (kind && !std::strcmp(kind, "load")) g_load_events.fetch_add(1, std::memory_order_relaxed);
    ring_put(line);
    file_put(line, false);
}

uint64_t runlog_event_count(const std::string& kind) {
    std::lock_guard<std::mutex> lk(g_count_mu);
    for (const auto& p : g_counts)
        if (p.first == kind) return p.second;
    return 0;
}

bool runlog_watch_value(const std::string& name, double* v) {
    for (const auto& w : g_watches)
        if (w->name == name) {
            if (!w->valid.load(std::memory_order_acquire)) return false;
            *v = w->value.load(std::memory_order_relaxed);
            return true;
        }
    return false;
}

std::string runlog_ring_text() {
    if (!g_ring || !g_ring_n) return std::string();
    const uint64_t head = g_ring_head.load(std::memory_order_acquire);
    const uint64_t n = std::min<uint64_t>(head, g_ring_n);
    std::string out;
    appendf(out, "last events (oldest first, %llu of %llu, [diag] event_ring):\n", static_cast<unsigned long long>(n), static_cast<unsigned long long>(head));
    for (uint64_t i = head - n; i < head; i++) {
        const char* slot = g_ring + (i % g_ring_n) * kSlot;
        char copy[kSlot];
        std::memcpy(copy, slot, kSlot);
        copy[kSlot - 1] = 0;
        if (!copy[0]) continue;
        out += "  ";
        out += copy;
        out += '\n';
    }
    return out;
}

void runlog_gpu(const std::string& name, uint32_t vendor_id, uint32_t device_id, const std::string& driver_name, const std::string& driver_info,
                uint32_t driver_version, uint32_t api_version, uint64_t vram_bytes) {
    {
        std::lock_guard<std::mutex> lk(g_gpu_mu);
        g_gpu_name = name;
    }
    if (!runlog_on()) return;
    std::string f;
    f += "\"name\":" + runlog_str(name);
    appendf(f, ",\"vendor\":\"0x%04x\",\"device\":\"0x%04x\"", vendor_id, device_id);
    f += ",\"driver_name\":" + runlog_str(driver_name) + ",\"driver\":" + runlog_str(driver_info);
    appendf(f, ",\"driver_version_raw\":\"0x%08x\",\"vulkan\":\"%u.%u.%u\",\"vram_mb\":%llu", driver_version, (api_version >> 22) & 0x7f,
            (api_version >> 12) & 0x3ff, api_version & 0xfff, static_cast<unsigned long long>(vram_bytes >> 20));
    runlog_event("gpu", f);
}

void runlog_start() {
    if (g_started.exchange(true)) return;
    g_qpf = os::time_frequency();
    g_qpc0 = os::time_ticks();
    const std::string path = config_get_str("diag", "run_events", "");
    const int64_t ring = std::clamp<int64_t>(config_get_int("diag", "event_ring", 0), 0, static_cast<int64_t>(kMaxRing));
    const double tel_s = config_get_double("diag", "telemetry_s", 0.0);
    const double stacks_ms = config_get_double("diag", "hitch_stacks_ms", 0.0);
    const std::string csv = config_get_str("diag", "frame_csv", "");
    if (ring > 0) {
        g_ring = new char[static_cast<size_t>(ring) * kSlot]();
        g_ring_n = static_cast<size_t>(ring);
        diag_add_report([] { return std::string("\n") + runlog_ring_text(); });   // freeze dump and GPU-fault report
    }
    if (!path.empty()) {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) NXLOG_W("runlog", "[diag] run_events: cannot write %s", path.c_str());
        std::lock_guard<std::timed_mutex> lk(g_mu);
        g_file = f;
    }
    g_on.store(g_file != nullptr || g_ring_n > 0, std::memory_order_release);
    g_file_events.store(g_file != nullptr && config_get_bool("diag", "file_events", false), std::memory_order_relaxed);
    if (g_on.load()) {
        const std::string tags = config_get_str("diag", "log_events", "");
        for (size_t i = 0; i < tags.size();) {
            size_t c = tags.find(',', i);
            if (c == std::string::npos) c = tags.size();
            std::string t = tags.substr(i, c - i);
            while (!t.empty() && t.front() == ' ') t.erase(t.begin());
            while (!t.empty() && t.back() == ' ') t.pop_back();
            if (!t.empty()) g_log_tags.push_back(t);
            i = c + 1;
        }
        const std::string watch = config_get_str("diag", "watch", "");
        for (size_t i = 0; i < watch.size() && g_watches.size() < 32;) {
            size_t c = watch.find(';', i);
            if (c == std::string::npos) c = watch.size();
            std::string spec = watch.substr(i, c - i);
            spec.erase(std::remove(spec.begin(), spec.end(), ' '), spec.end());
            i = c + 1;
            if (spec.empty()) continue;
            auto w = std::make_unique<Watch>();
            std::string err;
            if (parse_watch(spec, *w, &err)) g_watches.push_back(std::move(w));
            else NXLOG_W("runlog", "[diag] watch: '%s' left out: %s", spec.c_str(), err.c_str());
        }
    }
    if (!csv.empty()) {
        g_csv = std::fopen(csv.c_str(), "wb");
        if (g_csv) {
            std::setvbuf(g_csv, nullptr, _IOFBF, 1 << 16);
            std::fputs("frame,t_s,frame_ms,draws,replay_ms,idle_ms,present_ms,limiter_ms,gpu_sync_wait_ms\n", g_csv);
        } else {
            NXLOG_W("runlog", "[diag] frame_csv: cannot write %s", csv.c_str());
        }
    }
    if (g_on.load()) {
        runlog_event("manifest", manifest_fields());
        log_set_event_hook(&log_event);
        NXLOG_I("runlog", "run record on: events %s, ring %zu, telemetry every %.1f s, hitch stacks at %.0f ms, frame CSV %s ([diag] run_events, "
                          "event_ring, telemetry_s, hitch_stacks_ms, frame_csv)",
                g_file ? path.c_str() : "(no file)", g_ring_n, tel_s, stacks_ms, g_csv ? csv.c_str() : "(off)");
    }
    if (tel_s > 0 && g_on.load()) std::thread(telemetry_loop, std::max(0.1, tel_s)).detach();
    if (stacks_ms > 0 && g_on.load())
        std::thread(hitch_stacks_loop, stacks_ms, config_get_double("diag", "hitch_stacks_gap_s", 2.0),
                    static_cast<int>(config_get_int("diag", "hitch_stacks_max", 200))).detach();
}

void runlog_note_frame() {
    static std::atomic<bool> first{false};
    if (!first.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed) && !first.exchange(true)) runlog_event("first_frame");   // start-up time
    if (!g_watches.empty() && !g_ended.load(std::memory_order_relaxed)) check_watches();   // presenting thread
    if (!g_csv) return;
    if (g_csv_busy.test_and_set(std::memory_order_acquire)) return;   // another thread is writing a frame (never expected)
    const uint64_t now = os::time_ticks();
    const double cur[5] = {hitch_phase_total_ms(kHpRenderReplay), hitch_phase_total_ms(kHpRenderIdle), hitch_phase_total_ms(kHpRenderPresent),
                           hitch_phase_total_ms(kHpRenderLimiter), hitch_phase_total_ms(kHpGameSyncWait)};
    if (g_csv_prev_qpc) {
        const double fms = static_cast<double>(now - g_csv_prev_qpc) * 1000.0 / static_cast<double>(g_qpf ? g_qpf : 1);
        std::fprintf(g_csv, "%llu,%.4f,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f\n", static_cast<unsigned long long>(g_csv_n), now_s(), fms, load_info().last_draws,
                     cur[0] - g_csv_prev[0], cur[1] - g_csv_prev[1], cur[2] - g_csv_prev[2], cur[3] - g_csv_prev[3], cur[4] - g_csv_prev[4]);
        if (g_csv_n % 60 == 0) std::fflush(g_csv);   // about once a second: a crash (no flush at the end) loses at most that much
    }
    g_csv_n++;
    g_csv_prev_qpc = now;
    for (int i = 0; i < 5; i++) g_csv_prev[i] = cur[i];
    g_csv_busy.clear(std::memory_order_release);
}

void runlog_end(const char* reason, int exit_code, bool safe, const std::string& detail) {
    if (g_csv && safe) std::fflush(g_csv);
    if (!g_on.load(std::memory_order_relaxed) || g_ended.exchange(true)) return;
    std::string f;
    f += "\"reason\":" + runlog_str(reason ? reason : "");
    if (!detail.empty()) f += ",\"detail\":" + runlog_str(detail);
    appendf(f, ",\"exit_code\":%d,\"uptime_s\":%.3f,\"frames\":%llu,\"events\":%llu,\"loads\":%llu,\"hitch_lines\":%llu", exit_code, now_s(),
            static_cast<unsigned long long>(diag_frame_count()), static_cast<unsigned long long>(g_events.load()),
            static_cast<unsigned long long>(g_load_events.load()), static_cast<unsigned long long>(g_hitch_events.load()));
    appendf(f, ",\"log_errors\":%llu,\"log_warnings\":%llu,\"watchdog_fires\":%u,\"crash_reports\":%u",
            static_cast<unsigned long long>(log_count(LogLevel::Error)), static_cast<unsigned long long>(log_count(LogLevel::Warn)), watchdog_fire_count(),
            crash_exceptions_reported());
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        appendf(f, ",\"peak_ws_mb\":%llu,\"peak_commit_mb\":%llu,\"ws_mb\":%llu,\"page_faults\":%lu", static_cast<unsigned long long>(pmc.PeakWorkingSetSize >> 20),
                static_cast<unsigned long long>(pmc.PeakPagefileUsage >> 20), static_cast<unsigned long long>(pmc.WorkingSetSize >> 20), pmc.PageFaultCount);
#else
    private_now();   // peak commit: the highest os::private_bytes of the telemetry samples and now (VmHWM is the peak resident set)
    if (os::MemUse mu{}; os::mem_use(&mu))
        appendf(f, ",\"peak_ws_mb\":%llu,\"peak_commit_mb\":%llu,\"ws_mb\":%llu,\"page_faults\":%llu", static_cast<unsigned long long>(mu.peak_resident >> 20),
                static_cast<unsigned long long>(g_private_peak.load() >> 20), static_cast<unsigned long long>(mu.resident >> 20),
                static_cast<unsigned long long>(mu.page_faults));
#endif
    if (safe) {
        f += ",\"session\":" + runlog_str(session_summary());
        f += ",\"gauges\":{";
        bool first = true;
        for (const auto& g : gauge_read_all()) {
            if (!first) f += ',';
            first = false;
            f += runlog_str(g.first);
            appendf(f, ":%lld", static_cast<long long>(g.second));
        }
        f += "}";
    }
    const std::string line = line_of("end", f);
    ring_put(line);
    file_put(line, !safe, true);
    // the telemetry and hitch-stack threads stop (on the crash path only when the lock is free: they are gone with the process anyway)
    Threads& t = threads();
    std::unique_lock<std::mutex> lk(t.m, std::defer_lock);
    if (safe ? (lk.lock(), true) : lk.try_lock()) {
        t.stop = true;
        lk.unlock();
        t.cv.notify_all();
    }
}

}  // namespace nxrt
