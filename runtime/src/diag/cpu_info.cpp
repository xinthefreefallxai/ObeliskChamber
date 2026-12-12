// SPDX-License-Identifier: GPL-3.0-or-later
// The host processor: what it is and how busy the game keeps it (nxrt/cpu_info.h). For the F1 menu's Debug page and one log line at start.
// Linux: CPUID through <cpuid.h>; topology, caches and the base clock from /sys/devices/system/cpu (hybrid cores from cpu_core / cpu_atom);
// load from getrusage, /proc/stat and /proc/self/task/<tid>/stat; the "ideal processor" is the CPU a thread last ran on; power_line reads
// /sys/class/power_supply and the ACPI platform profile instead of the Windows power plan.
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <intrin.h>
#else
#include <cpuid.h>
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "nxrt/cpu_info.h"
#include "nxrt/memguard.h"
#include "nxrt/diag.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/time.h"

namespace nxrt::cpu {
namespace {

#ifdef _WIN32
uint64_t ft64(const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; }
uint64_t now_100ns() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return ft64(f);
}
#else
uint64_t now_100ns() { return os::time_ticks() / 100; }   // monotonic nanoseconds -> 100 ns units
#endif

// CPUID leaf `leaf`, sub-leaf `sub`, into b[0..3] = eax, ebx, ecx, edx
void cpuid(int* b, unsigned leaf, unsigned sub = 0) {
#ifdef _WIN32
    __cpuidex(b, static_cast<int>(leaf), static_cast<int>(sub));
#else
    unsigned a = 0, bb = 0, c = 0, d = 0;
    __cpuid_count(leaf, sub, a, bb, c, d);
    b[0] = static_cast<int>(a), b[1] = static_cast<int>(bb), b[2] = static_cast<int>(c), b[3] = static_cast<int>(d);
#endif
}

#ifdef _WIN32
int bits(uint64_t m) {
    int n = 0;
    for (; m; m &= m - 1) ++n;
    return n;
}
#endif

void read_cpuid(Static& s) {
    int b[4] = {};
    cpuid(b, 0);
    const int max_leaf = b[0];
    char vendor[13] = {};
    std::memcpy(vendor, &b[1], 4);
    std::memcpy(vendor + 4, &b[3], 4);
    std::memcpy(vendor + 8, &b[2], 4);
    s.vendor = vendor;
    cpuid(b, 0x80000000u);
    if (static_cast<unsigned>(b[0]) >= 0x80000004u) {
        char brand[49] = {};
        for (unsigned i = 0; i < 3; i++) cpuid(reinterpret_cast<int*>(brand) + 4 * i, 0x80000002u + i);
        std::string t = brand;
        const size_t a = t.find_first_not_of(' ');
        const size_t z = t.find_last_not_of(' ');
        s.brand = a == std::string::npos ? std::string() : t.substr(a, z - a + 1);
    }
    unsigned xcr0 = 0;
    if (max_leaf >= 1) {
        cpuid(b, 1);
        const unsigned ecx = static_cast<unsigned>(b[2]);
        s.sse42 = (ecx >> 20) & 1;
        s.popcnt = (ecx >> 23) & 1;
        s.cx16 = (ecx >> 13) & 1;
        if ((ecx >> 27) & 1) {   // OSXSAVE: the OS says which register state it saves
            unsigned hi = 0;
            __asm__ volatile("xgetbv" : "=a"(xcr0), "=d"(hi) : "c"(0));
        }
        const bool ymm = (xcr0 & 6) == 6;
        s.avx = ymm && ((ecx >> 28) & 1);
        s.fma = ymm && ((ecx >> 12) & 1);
    }
    if (max_leaf >= 7) {
        cpuid(b, 7, 0);
        const unsigned ebx = static_cast<unsigned>(b[1]);
        s.avx2 = s.avx && ((ebx >> 5) & 1);
        s.bmi2 = (ebx >> 8) & 1;
        s.avx512f = (xcr0 & 0xe6) == 0xe6 && ((ebx >> 16) & 1);   // and the OS saves the opmask and ZMM state
    }
}

#ifndef _WIN32
std::string read_text(const std::string& path) {
    std::ifstream f(path);
    std::string t((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    while (!t.empty() && (t.back() == '\n' || t.back() == ' ')) t.pop_back();
    return t;
}
// "0-3,8,10-11" -> the CPU numbers
std::vector<int> parse_cpu_list(const std::string& t) {
    std::vector<int> v;
    std::stringstream ss(t);
    std::string part;
    while (std::getline(ss, part, ',')) {
        if (part.empty()) continue;
        const size_t dash = part.find('-');
        const int a = std::atoi(part.c_str());
        const int b = dash == std::string::npos ? a : std::atoi(part.c_str() + dash + 1);
        for (int i = a; i <= b && v.size() < 4096; ++i) v.push_back(i);
    }
    return v;
}
// cache size text ("32K", "1280K", "30M") in KB
int cache_kb(const std::string& t) {
    const long n = std::atol(t.c_str());
    if (t.empty()) return 0;
    return t.back() == 'M' ? static_cast<int>(n * 1024) : t.back() == 'K' ? static_cast<int>(n) : static_cast<int>(n / 1024);
}

void read_topology(Static& s) {
    const std::string base = "/sys/devices/system/cpu/";
    std::set<std::string> core_groups;   // thread_siblings_list of each core, once
    std::set<std::string> cache_seen;    // level + shared_cpu_list of each cache, once
    std::set<int> perf, eff;
    for (int c : parse_cpu_list(read_text(base + "cpu_core/cpus"))) perf.insert(c);   // Intel hybrid (12th gen and newer)
    for (int c : parse_cpu_list(read_text(base + "cpu_atom/cpus"))) eff.insert(c);
    int logical = 0;
    for (int cpu : parse_cpu_list(read_text(base + "online"))) {
        const std::string d = base + "cpu" + std::to_string(cpu) + "/";
        ++logical;
        const std::string sib = read_text(d + "topology/thread_siblings_list");
        if (!sib.empty() && core_groups.insert(sib).second) {
            const int threads = static_cast<int>(parse_cpu_list(sib).size());
            s.cores++;
            if (!perf.empty() || !eff.empty()) {
                if (perf.count(cpu)) s.perf_cores++, s.perf_threads += threads;
                else if (eff.count(cpu)) s.eff_cores++, s.eff_threads += threads;
            }
        }
        for (int idx = 0; idx < 8; ++idx) {
            const std::string cd = d + "cache/index" + std::to_string(idx) + "/";
            const std::string level = read_text(cd + "level");
            if (level.empty()) break;
            const std::string type = read_text(cd + "type");
            if ((level != "2" && level != "3") || type == "Instruction") continue;
            if (!cache_seen.insert(level + ":" + read_text(cd + "shared_cpu_list")).second) continue;
            (level == "2" ? s.l2_kb : s.l3_kb) += cache_kb(read_text(cd + "size"));
        }
    }
    s.logical = logical;
    if (s.cores == 0) s.cores = logical;
}
#else
void read_topology(Static& s) {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    if (!len) return;
    std::vector<char> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) return;
    struct Core {
        int threads;
        int cls;
    };
    std::vector<Core> cores;
    int lo = 255, hi = 0;
    for (DWORD off = 0; off < len;) {
        const auto* e = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
            int t = 0;
            for (WORD g = 0; g < e->Processor.GroupCount; ++g) t += bits(static_cast<uint64_t>(e->Processor.GroupMask[g].Mask));
            const int cls = e->Processor.EfficiencyClass;
            cores.push_back({t, cls});
            lo = std::min(lo, cls);
            hi = std::max(hi, cls);
        } else if (e->Relationship == RelationCache) {
            if (e->Cache.Level == 2) s.l2_kb += static_cast<int>(e->Cache.CacheSize / 1024);
            if (e->Cache.Level == 3) s.l3_kb += static_cast<int>(e->Cache.CacheSize / 1024);
        }
        off += e->Size;
    }
    s.cores = static_cast<int>(cores.size());
    for (const Core& c : cores) {
        s.logical += c.threads;
        if (hi > lo) {   // hybrid: the highest class is the performance cores
            if (c.cls == hi) s.perf_cores++, s.perf_threads += c.threads;
            else s.eff_cores++, s.eff_threads += c.threads;
        }
    }
}
#endif

Static read_static() {
    Static s;
    read_cpuid(s);
    read_topology(s);
#ifdef _WIN32
    if (s.logical <= 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        s.logical = static_cast<int>(si.dwNumberOfProcessors);
    }
    DWORD mhz = 0, size = sizeof mhz;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", RRF_RT_REG_DWORD, nullptr, &mhz, &size) ==
        ERROR_SUCCESS)
        s.base_mhz = static_cast<int>(mhz);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) s.ram_total = ms.ullTotalPhys;
#else
    if (s.logical <= 0) s.logical = static_cast<int>(os::cpu_count());
    // the rated clock: cpufreq's base_frequency (kHz), else the first "cpu MHz" of /proc/cpuinfo (the current clock, close enough to say)
    if (const long khz = std::atol(read_text("/sys/devices/system/cpu/cpu0/cpufreq/base_frequency").c_str()); khz > 0) {
        s.base_mhz = static_cast<int>(khz / 1000);
    } else {
        std::ifstream f("/proc/cpuinfo");
        std::string line;
        while (std::getline(f, line))
            if (line.compare(0, 7, "cpu MHz") == 0 && line.find(':') != std::string::npos) {
                s.base_mhz = static_cast<int>(std::atof(line.c_str() + line.find(':') + 1));
                break;
            }
    }
    os::SystemMem sm;
    if (os::system_memory(&sm)) s.ram_total = sm.ram_total;
#endif
    return s;
}

std::mutex g_mu;
uint64_t g_wall = 0, g_proc = 0, g_sys_idle = 0, g_sys_busy = 0;   // the previous sample (100 ns units)
uint64_t g_thread_wall = 0;
std::unordered_map<uint32_t, uint64_t> g_thread_prev;              // host tid -> kernel + user time at the previous call
std::atomic<const char*> g_game_build{nullptr};

}  // namespace

void set_game_build(const char* text) { g_game_build.store(text); }
const char* game_build() { return g_game_build.load(); }

const Static& info() {
    static const Static s = read_static();
    return s;
}

std::string features_text(const Static& s) {
    std::string t;
    auto add = [&](bool on, const char* name) {
        if (!on) return;
        if (!t.empty()) t += ", ";
        t += name;
    };
    add(s.sse42, "SSE4.2");
    add(s.popcnt, "POPCNT");
    add(s.avx, "AVX");
    add(s.avx2, "AVX2");
    add(s.fma, "FMA3");
    add(s.bmi2, "BMI2");
    add(s.avx512f, "AVX-512");
    return t.empty() ? std::string("baseline x86-64") : t;
}

std::string summary_line() {
    const Static& s = info();
    char buf[512];
    char split[64] = "";
    if (s.perf_cores || s.eff_cores) std::snprintf(split, sizeof split, " (%d performance, %d efficiency)", s.perf_cores, s.eff_cores);
    std::snprintf(buf, sizeof buf, "%s [%s]: %d cores%s, %d threads, L2 %.1f MB, L3 %.1f MB, base %.2f GHz, %s; RAM %.1f GB",
                  s.brand.empty() ? "unknown processor" : s.brand.c_str(), s.vendor.c_str(), s.cores, split, s.logical, s.l2_kb / 1024.0,
                  s.l3_kb / 1024.0, s.base_mhz / 1000.0, features_text(s).c_str(), static_cast<double>(s.ram_total) / (1024.0 * 1024.0 * 1024.0));
    return buf;
}

// The Windows power plan and power mode (FR7, as Fritchii logs them): "Power saver", a battery saver mode or a battery that is not charging
// lowers the processor's clocks, a common cause of low frame rates in player logs. powrprof.dll is loaded here, not linked.
#ifndef _WIN32
std::string power_line() {
    // /sys/class/power_supply: the mains adapter's "online" and the battery's capacity/status; /sys/firmware/acpi/platform_profile is the
    // closest thing to a Windows power mode ("performance", "balanced", "low-power").
    std::string out;
    const std::string profile = read_text("/sys/firmware/acpi/platform_profile");
    if (!profile.empty()) out = "power mode " + profile;
    bool mains_known = false, on_mains = false;
    std::string battery;
    if (DIR* d = opendir("/sys/class/power_supply")) {
        while (const dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            const std::string dir = std::string("/sys/class/power_supply/") + e->d_name + "/";
            const std::string type = read_text(dir + "type");
            if (type == "Mains" || type == "USB") {
                mains_known = true;
                if (read_text(dir + "online") == "1") on_mains = true;
            } else if (type == "Battery" && battery.empty()) {
                const std::string cap = read_text(dir + "capacity");
                if (!cap.empty()) battery = cap;
                mains_known = true;
            }
        }
        closedir(d);
    }
    if (mains_known) out += std::string(out.empty() ? "" : ", ") + (on_mains ? "on mains power" : "ON BATTERY");
    if (!battery.empty()) out += ", battery " + battery + "%";
    return out.empty() ? std::string("power plan unknown") : out;
}
#else
std::string power_line() {
    std::string out;
    HMODULE pp = LoadLibraryW(L"powrprof.dll");
    if (pp) {
        using GetActive = DWORD(WINAPI*)(HKEY, GUID**);
        using ReadName = DWORD(WINAPI*)(HKEY, const GUID*, const GUID*, const GUID*, UCHAR*, DWORD*);
        using GetOverlay = DWORD(WINAPI*)(GUID*);
        auto get_active = reinterpret_cast<GetActive>(GetProcAddress(pp, "PowerGetActiveScheme"));
        auto read_name = reinterpret_cast<ReadName>(GetProcAddress(pp, "PowerReadFriendlyName"));
        auto get_overlay = reinterpret_cast<GetOverlay>(GetProcAddress(pp, "PowerGetEffectiveOverlayScheme"));   // Windows 10 1809 and newer
        GUID* scheme = nullptr;
        if (get_active && get_active(nullptr, &scheme) == ERROR_SUCCESS && scheme) {
            static const struct { GUID g; const char* name; } kKnown[] = {
                {{0x381b4222, 0xf694, 0x41f0, {0x96, 0x85, 0xff, 0x5b, 0xb2, 0x60, 0xdf, 0x2e}}, "Balanced"},
                {{0x8c5e7fda, 0xe8bf, 0x4a96, {0x9a, 0x85, 0xa6, 0xe2, 0x3a, 0x8c, 0x63, 0x5c}}, "High performance"},
                {{0xa1841308, 0x3541, 0x4fab, {0xbc, 0x81, 0xf7, 0x15, 0x56, 0xf2, 0x0b, 0x4a}}, "Power saver"},
                {{0xe9a42b02, 0xd5df, 0x448d, {0xaa, 0x00, 0x03, 0xf1, 0x47, 0x49, 0xeb, 0x61}}, "Ultimate Performance"},
            };
            const char* known = nullptr;
            for (const auto& k : kKnown)
                if (IsEqualGUID(*scheme, k.g)) known = k.name;
            std::string name = known ? known : "";
            wchar_t wname[128] = {};
            DWORD sz = sizeof wname;
            if (!known && read_name && read_name(nullptr, scheme, nullptr, nullptr, reinterpret_cast<UCHAR*>(wname), &sz) == ERROR_SUCCESS) {
                char u8[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, wname, -1, u8, sizeof u8, nullptr, nullptr);
                name = std::string(u8) + " (a custom plan)";
            }
            out = "power plan " + (name.empty() ? std::string("unknown") : name);
            LocalFree(scheme);
        }
        GUID ov{};
        if (get_overlay && get_overlay(&ov) == ERROR_SUCCESS) {
            static const GUID kEfficiency = {0x961cc777, 0x2547, 0x4f9d, {0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a}};
            static const GUID kPerformance = {0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}};
            static const GUID kBetterBattery = {0x3af9b8d9, 0x7c97, 0x431d, {0xad, 0x78, 0x34, 0xa8, 0xbf, 0xea, 0x43, 0x9f}};
            const GUID kBalanced = {};
            const char* mode = IsEqualGUID(ov, kPerformance)      ? "best performance"
                               : IsEqualGUID(ov, kBalanced)       ? "balanced"
                               : IsEqualGUID(ov, kBetterBattery)  ? "better battery"
                               : IsEqualGUID(ov, kEfficiency)     ? "best power efficiency"
                                                                  : "other";
            out += std::string(out.empty() ? "" : ", ") + "power mode " + mode;
        }
        FreeLibrary(pp);
    }
    SYSTEM_POWER_STATUS ps{};
    if (GetSystemPowerStatus(&ps)) {
        const char* src = ps.ACLineStatus == 1 ? "on mains power" : ps.ACLineStatus == 0 ? "ON BATTERY" : "power source unknown";
        out += std::string(out.empty() ? "" : ", ") + src;
        if (ps.BatteryFlag != 128 && ps.BatteryFlag != 255 && ps.BatteryLifePercent <= 100) out += ", battery " + std::to_string(ps.BatteryLifePercent) + "%";
        if (ps.SystemStatusFlag & 1) out += ", BATTERY SAVER ON";
    }
    return out.empty() ? std::string("power plan unknown") : out;
}
#endif

#ifndef _WIN32
Load sample() {
    Load l;
    const uint64_t wall = now_100ns();
    struct rusage ru{};
    uint64_t proc = 0;
    if (getrusage(RUSAGE_SELF, &ru) == 0)
        proc = (static_cast<uint64_t>(ru.ru_utime.tv_sec) + static_cast<uint64_t>(ru.ru_stime.tv_sec)) * 10000000ull +
               (static_cast<uint64_t>(ru.ru_utime.tv_usec) + static_cast<uint64_t>(ru.ru_stime.tv_usec)) * 10;
    uint64_t idle = 0, busy = 0;   // /proc/stat "cpu" line: user nice system idle iowait irq softirq steal, in clock ticks
    {
        std::ifstream f("/proc/stat");
        std::string tag;
        uint64_t v[8] = {};
        if (f >> tag && tag == "cpu") {
            for (uint64_t& x : v) f >> x;
            const uint64_t unit = 10000000ull / static_cast<uint64_t>(std::max(1L, sysconf(_SC_CLK_TCK)));
            idle = (v[3] + v[4]) * unit;
            busy = (v[0] + v[1] + v[2] + v[5] + v[6] + v[7]) * unit + idle;   // Windows' "busy" includes the idle time: the ratio below uses the same shape
        }
    }
    os::MemUse mu{};
    if (os::mem_use(&mu)) l.working_set = mu.resident;
    l.committed = os::private_bytes();
    os::SystemMem sm;
    if (os::system_memory(&sm)) l.ram_avail = sm.ram_avail;
    if (DIR* d = opendir("/proc/self/fd")) {   // open file descriptors: the nearest thing to a handle count
        uint32_t n = 0;
        while (const dirent* e = readdir(d)) n += e->d_name[0] != '.';
        closedir(d);
        l.handles = n;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    const int n = std::max(1, info().logical);
    if (g_wall && wall > g_wall) {
        const double dw = static_cast<double>(wall - g_wall);
        l.process_threads = static_cast<double>(proc - g_proc) / dw;
        l.process_pct = 100.0 * l.process_threads / n;
        const double db = static_cast<double>(busy - g_sys_busy);
        if (db > 0) l.system_pct = std::clamp(100.0 * (1.0 - static_cast<double>(idle - g_sys_idle) / db), 0.0, 100.0);
        l.valid = true;
    }
    g_wall = wall, g_proc = proc, g_sys_idle = idle, g_sys_busy = busy;
    return l;
}

std::vector<ThreadLoad> thread_loads(size_t max) {
    std::vector<ThreadLoad> out;
    std::vector<ThreadRecord> recs = diag_threads();
    const uint64_t wall = now_100ns();
    std::lock_guard<std::mutex> lk(g_mu);
    const double dw = g_thread_wall && wall > g_thread_wall ? static_cast<double>(wall - g_thread_wall) : 0.0;
    const uint64_t unit = 10000000ull / static_cast<uint64_t>(std::max(1L, sysconf(_SC_CLK_TCK)));
    std::unordered_map<uint32_t, uint64_t> next;
    for (const ThreadRecord& r : recs) {
        // /proc/self/task/<tid>/stat: "tid (comm) state ..." (the comm may hold spaces and parentheses: parse after the last ')');
        // field 14 utime and 15 stime in clock ticks, field 39 the CPU the thread last ran on
        std::ifstream f("/proc/self/task/" + std::to_string(r.host_tid) + "/stat");
        std::string line;
        if (!std::getline(f, line)) continue;
        const size_t rp = line.rfind(')');
        if (rp == std::string::npos) continue;
        std::istringstream ss(line.substr(rp + 1));
        std::string field;
        uint64_t utime = 0, stime = 0;
        int cpu = -1;
        for (int i = 3; ss >> field; ++i) {   // the first field after ')' is field 3 (state)
            if (i == 14) utime = std::strtoull(field.c_str(), nullptr, 10);
            else if (i == 15) stime = std::strtoull(field.c_str(), nullptr, 10);
            else if (i == 39) { cpu = std::atoi(field.c_str()); break; }
        }
        const uint64_t t = (utime + stime) * unit;
        next[r.host_tid] = t;
        const auto it = g_thread_prev.find(r.host_tid);
        if (dw <= 0 || it == g_thread_prev.end() || t < it->second) continue;
        ThreadLoad tl;
        tl.name = r.name.empty() ? "(unnamed)" : r.name;
        tl.tid = r.host_tid;
        tl.pct = 100.0 * static_cast<double>(t - it->second) / dw;
        tl.ideal = cpu;
        out.push_back(std::move(tl));
    }
    g_thread_prev.swap(next);
    g_thread_wall = wall;
    std::sort(out.begin(), out.end(), [](const ThreadLoad& a, const ThreadLoad& b) { return a.pct > b.pct; });
    if (out.size() > max) out.resize(max);
    return out;
}
#else
Load sample() {
    Load l;
    const uint64_t wall = now_100ns();
    FILETIME c, e, k, u;
    uint64_t proc = 0;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) proc = ft64(k) + ft64(u);
    FILETIME si, sk, su;
    uint64_t idle = 0, busy = 0;
    if (GetSystemTimes(&si, &sk, &su)) {
        idle = ft64(si);
        busy = ft64(sk) + ft64(su);   // kernel time includes the idle time
    }
    PROCESS_MEMORY_COUNTERS_EX pm{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm)) {
        l.working_set = pm.WorkingSetSize;
        l.committed = memguard_commit_bytes(pm.PrivateUsage, pm.PagefileUsage);
    }
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms)) l.ram_avail = ms.ullAvailPhys;
    DWORD handles = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &handles)) l.handles = handles;
    std::lock_guard<std::mutex> lk(g_mu);
    const int n = std::max(1, info().logical);
    if (g_wall && wall > g_wall) {
        const double dw = static_cast<double>(wall - g_wall);
        l.process_threads = static_cast<double>(proc - g_proc) / dw;
        l.process_pct = 100.0 * l.process_threads / n;
        const double db = static_cast<double>(busy - g_sys_busy);
        if (db > 0) l.system_pct = std::clamp(100.0 * (1.0 - static_cast<double>(idle - g_sys_idle) / db), 0.0, 100.0);
        l.valid = true;
    }
    g_wall = wall, g_proc = proc, g_sys_idle = idle, g_sys_busy = busy;
    return l;
}

std::vector<ThreadLoad> thread_loads(size_t max) {
    std::vector<ThreadLoad> out;
    std::vector<ThreadRecord> recs = diag_threads_dup();
    const uint64_t wall = now_100ns();
    std::lock_guard<std::mutex> lk(g_mu);
    const double dw = g_thread_wall && wall > g_thread_wall ? static_cast<double>(wall - g_thread_wall) : 0.0;
    std::unordered_map<uint32_t, uint64_t> next;
    for (const ThreadRecord& r : recs) {
        if (!r.host_handle) continue;
        FILETIME c, e, k, u;
        if (!GetThreadTimes(static_cast<HANDLE>(r.host_handle), &c, &e, &k, &u)) continue;
        const uint64_t t = ft64(k) + ft64(u);
        next[r.host_tid] = t;
        const auto it = g_thread_prev.find(r.host_tid);
        if (dw <= 0 || it == g_thread_prev.end() || t < it->second) continue;
        ThreadLoad tl;
        tl.name = r.name.empty() ? "(unnamed)" : r.name;
        tl.tid = r.host_tid;
        tl.pct = 100.0 * static_cast<double>(t - it->second) / dw;
        PROCESSOR_NUMBER pn{};
        if (GetThreadIdealProcessorEx(static_cast<HANDLE>(r.host_handle), &pn)) tl.ideal = pn.Group * 64 + pn.Number;
        out.push_back(std::move(tl));
    }
    g_thread_prev.swap(next);
    g_thread_wall = wall;
    diag_threads_release(recs);
    std::sort(out.begin(), out.end(), [](const ThreadLoad& a, const ThreadLoad& b) { return a.pct > b.pct; });
    if (out.size() > max) out.resize(max);
    return out;
}
#endif

}  // namespace nxrt::cpu
