// SPDX-License-Identifier: GPL-3.0-or-later
// ObeliskChamber.exe (Linux: the ELF ObeliskChamber): Fire Emblem: Fortune's Weave (Switch 2, 04007EF01F8AE000, update 131072 or 1.2.0) as a native Windows process. A minimal pkp_main.cpp:
//   1. map the six NSOs (rtld, main, subsdk0 dlss, subsdk1 cuda, subsdk2 movie, sdk) at the bases the lifter baked into the generated code
//      (recomp/games/fefw/config.py; each library's NxModule carries its base),
//   2. register the lifted module tables with the runtime (each library carries the ABI version it was built with),
//   3. relocate: the game's own rtld does it ([boot] link = rtld, the default) or the runtime's linker ([boot] link = host),
//   4. turn the host main thread into the guest main thread,
//   5. enter rtld at offset 0 with x0 = 0, x1 = the main thread handle.
//
//   fefw [--exefs DIR] [--main FILE] [--romfs DIR] [--ini FILE] [--log FILE] [--max-seconds N] [--link rtld|host] [--no-nvn] [--headless|--window]
//        [--build-pipelines [--force] [--threads N] [--status FILE]]
// --build-pipelines (S1, [boot] build_pipelines): no game runs. The graphics device starts as for play (a hidden window), every pipeline of
// the player's own key file is built into the pipeline cache on most of the cores, the cache is written and the process ends (exit 0, 1 on
// an error, 5 when stopped). Progress on stdout and in a status file (fefw_build_pipelines.h); the launcher runs it before play.
// The dump is read where it is, nothing is copied: [fs] exefs (the update's ExeFS folder), [fs] main (main as an uncompressed NSO: the
// console's main is ZBIC-compressed, which the runtime's NSO loader cannot read), [fs] romfs (the extracted RomFS folder). Their defaults
// are set by the build (fefw_paths.h). The ini is --ini, else NXRT_INI, else ObeliskChamber.ini in the working directory when it exists, else nxrt.ini.
// The command line and the NXRT_FS_* variables win over the ini. [boot] keys as in pkp_main.cpp (docs/CONFIG.md).
// Linux (the ELF, game-build/fefw/CMakeLists.txt): no windows.h; the helper threads are nxrt::os threads, message boxes are stderr only.
//   Linux has no link-time stack size for the main thread, so main() runs everything on a thread with a 128 MiB stack (the /STACK of the
//   exe: lifted code nests deeply) whose stack is mapped below 0x60'0000'0000: host pointers that reach the guest (IPC descriptors) must
//   fit 39 bits, which /HIGHENTROPYVA:NO gives on Windows and -no-pie, a brk-heap malloc and this stack give here. The process ends through
//   process_terminate, not by returning from main (glibc's pthread_cond_destroy of the runtime's static condition variables would hang).
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS      // fopen and getenv are used as standard C intends
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <malloc.h>
#include <signal.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "nxrt/pgo.h"
#include "nxrt/boot_gpu.h"
#include "nxrt/config.h"
#include "nxrt/cpu_info.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/gfx.h"
#include "nxrt/hooks.h"
#include "nxrt/input_source.h"
#include "nxrt/kernel.h"
#include "nxrt/host_device.h"
#include "nxrt/log.h"
#include "nxrt/runlog.h"
#include "nxrt/memguard.h"
#include "nxrt/memory.h"
#include "nxrt/mod_swap.h"
#include "nxrt/module.h"
#include "nxrt/nvn.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/nxmodule.h"
#include "nxrt/os/os.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "nxrt/runtime.h"
#include "nxrt/services.h"

#include "ObeliskChamber/ObeliskChamber_game.h"   // the Fortune's Weave game module (runtime/games/ObeliskChamber)
#ifndef FEFW_RT_DLL
#include "fefw_hle_build.h"   // kMainBuild of the developer build (FEFW_BUILD_<id>: game-build/fefw/CMakeLists.txt)
#endif
#include "fefw_cpu.h"         // the CPU features the lifted code needs (per build: FMA3 + AVX or SSE4.2 + POPCNT; CX16), checked first
#include "fefw_paths.h"       // FEFW_EXEFS_DEFAULT, FEFW_MAIN_DEFAULT, FEFW_ROMFS_DEFAULT (game-build/fefw/CMakeLists.txt)
#include "fefw_build_id.h"    // FEFW_BUILD_ID: version and git describe (cmake/build_id.cmake)
#include "fefw_build_pipelines.h"   // --build-pipelines: its progress lines and status file
#ifdef __linux__
#include "fefw_save_lock.h"
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_messagebox.h>
#endif

// Two builds of this file (game-build/fefw/CMakeLists.txt):
//   ObeliskChamber.exe     (default): the lifted libraries are linked in, main() below names their module tables.
//   fefw_rt.dll  (FEFW_RT_DLL, the release package): the runtime alone, no game code. ObeliskChamber.exe is then linked on the player's PC from the
//                libraries lifted out of their own dump and src/fefw_stub.cpp, which hands the module tables to fefw_rt_main()
//                (src/fefw_rt_api.h). Errors also show in a message box there (the exe is a GUI program).
#ifdef FEFW_RT_DLL
#include "fefw_rt_api.h"
#else
extern "C" {
extern const NxModule nxmod_main, nxmod_sdk, nxmod_subsdk0, nxmod_subsdk1, nxmod_subsdk2, nxmod_rtld;
extern const uint32_t nxmod_main_abi, nxmod_sdk_abi, nxmod_subsdk0_abi, nxmod_subsdk1_abi, nxmod_subsdk2_abi, nxmod_rtld_abi;
#ifdef FEFW_MAIN_HOOKS
void FEFW_MAIN_HOOKS();
#endif
}
#endif

namespace {

struct GameModule {
    const char* file;            // name of the NSO in the ExeFS
    const NxModule* nx;          // nx->base: where the generated code expects the image
    const uint32_t* abi;
};

// Load order = the console loader's: rtld (the entry), main, subsdk0..2, sdk. Filled by the entry point of the build.
#ifdef _WIN32
const char* const kPathSep = "\\";
#else
const char* const kPathSep = "/";
#endif

GameModule kModules[6] = {{"rtld"}, {"main"}, {"subsdk0"}, {"subsdk1"}, {"subsdk2"}, {"sdk"}};

std::unique_ptr<nxrt::gfx::Device> g_gfx_device;
std::unique_ptr<nxrt::gfx::Renderer> g_gfx_renderer;

#ifdef __linux__
bool show_start_error() {
    auto set = [](const char* name) { const char* s = std::getenv(name); return s && *s; };
    if (!set("DISPLAY") && !set("WAYLAND_DISPLAY")) return false;
    // The test runner sets NXRT_TEST_OUT even for runs without an input script. A dialog would block the runner.
    return !nxrt::config_get_bool("gfx", "hidden") && !nxrt::config_get_bool("gfx", "headless") &&
           nxrt::config_get_str("boot", "gfx", "window") == "window" && nxrt::config_get_bool("boot", "nvn", true) &&
           !nxrt::config_get_bool("boot", "build_pipelines") && nxrt::config_get_int("boot", "max_seconds") <= 0 &&
           nxrt::config_get_str("test", "script").empty() && nxrt::config_get_str("test", "out").empty() && nxrt::config_profile().empty();
}
#endif

[[noreturn]] void die(const char* fmt, const char* a = "", const char* b = "") {
    NXLOG_E("boot", fmt, a, b);
    nxrt::log_flush();
    std::fprintf(stderr, "fefw: ");
    std::fprintf(stderr, fmt, a, b);
    std::fprintf(stderr, "\n");
#if defined(FEFW_RT_DLL) && defined(_WIN32)
    char msg[1024];
    std::snprintf(msg, sizeof msg, fmt, a, b);
    MessageBoxA(nullptr, msg, "fefw", MB_OK | MB_ICONERROR);
#elif defined(__linux__)
    if (FILE* f = std::fopen("ObeliskChamber_fatal.txt", "w")) {
        std::fprintf(f, "ObeliskChamber\n\n");
        std::fprintf(f, fmt, a, b);
        std::fputc('\n', f);
        std::fclose(f);
    }
    if (show_start_error()) {
        char msg[4096];
        std::snprintf(msg, sizeof msg, fmt, a, b);
        // Device creation can fail on the graphics worker. The window thread pumps events while waiting for it.
        SDL_RunOnMainThread([](void* text) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "ObeliskChamber", static_cast<const char*>(text), nullptr);
        }, msg, true);
    }
#endif
    nxrt::os::process_terminate(1);
}

#ifdef _WIN32
std::wstring widen_utf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
bool file_exists(const std::string& p) {
    const DWORD a = GetFileAttributesW(widen_utf8(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool dir_exists(const std::string& p) {
    const DWORD a = GetFileAttributesW(widen_utf8(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
#else
bool file_exists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::path(p), ec);
}
bool dir_exists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::path(p), ec);
}
#endif

FILE* open_read_utf8(const std::string& path) {
#ifdef _WIN32
    return _wfopen(widen_utf8(path).c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

// Windows: Sleep / GetTickCount64; elsewhere the standard clock (ms).
void sleep_ms(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
uint64_t tick_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// [boot] gpu_thread (C1, a shorter start; on by default since 0.4.0, false brings back the old order). The Vulkan device (with Streamline and its DLSS checks when DLSS is chosen), the
// renderer and the NVN back end are made on their own thread while the main thread loads, registers and links the game's modules and the
// game starts. The game's first graphics call (nvnBootstrapLoader, nv::InitializeGraphics, the display HLEs: nxrt/boot_gpu.h) waits for
// them. Play mode starts on the main thread without graphics, and its graphics half (the F1 overlay and the rest, play::attach_graphics)
// is added on the main thread at its first wait: the window's events stay on that thread, as before. Desktop log (0.3.4): Streamline
// 1.33 s and the device 1.14 s ran before the game's modules loaded; the game then took about 1.9 s to its first graphics call.
struct GpuBoot {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;          // the worker has finished (device, renderer and back end made)
    bool attached = false;      // the main thread took on play::attach_graphics
    bool attached_done = false; // and it has returned
    bool gave_up = false;       // another thread stopped waiting for it once (later calls do not wait again)
    bool headless = false;
    nxrt::play::DisplayConfig disp;
    uint64_t main_tid = 0;      // os::thread_current_id() of the main thread
    double started = 0;
    std::unique_ptr<nxrt::gfx::Device> device;
    std::unique_ptr<nxrt::gfx::Renderer> renderer;
};
GpuBoot& g_gpu_boot = *new GpuBoot;   // never destroyed: the detached worker may outlive static destruction on an early exit

void gpu_boot_run() {
    GpuBoot& b = g_gpu_boot;
    nxrt::gfx::DeviceDesc dd;
    dd.headless = b.headless ? 1 : 0;
    std::string err;
    auto dev = nxrt::gfx::Device::create(dd, &err);
    if (!dev) die("graphics device: %s", err.c_str());
    nxrt::gfx::RendererDesc rd;
    rd.headless_width = static_cast<uint32_t>(nxrt::config_get_int("boot", "headless_width", 1280));
    rd.headless_height = static_cast<uint32_t>(nxrt::config_get_int("boot", "headless_height", 720));
    if (!b.headless) rd.present_mode = b.disp.present_mode;
    auto rend = nxrt::gfx::Renderer::create(*dev, rd, &err);
    if (!rend) die("renderer: %s", err.c_str());
    nxrt::nvn::BackendDesc bd;
    bd.device = dev.get();
    bd.renderer = rend.get();
    if (!b.headless) {
        bd.limiter = nxrt::play::limiter();
        bd.keep_aspect = b.disp.keep_aspect;
    }
    if (!nxrt::nvn::install_backend(bd)) die("NVN back end failed to start (see the log)");
    NXLOG_I("boot", "NVN back end running on %s (%s; made on its own thread in %.2f s, [boot] gpu_thread)", dev->gpu().name.c_str(),
            b.headless ? "headless" : "window", nxrt::log_uptime() - b.started);
    std::lock_guard<std::mutex> lk(b.mu);
    b.device = std::move(dev);
    b.renderer = std::move(rend);
    b.done = true;
    b.cv.notify_all();
}

// boot_gpu_wait's host half: blocks until the worker is done, then publishes the device and renderer; on the main thread it also adds play
// mode's graphics half and clears the wait, so later calls cost one atomic load.
void gpu_boot_wait() {
    GpuBoot& b = g_gpu_boot;
    std::unique_lock<std::mutex> lk(b.mu);
    const bool on_main = nxrt::os::thread_current_id() == b.main_tid;
    if (!b.done) {
        const double t0 = nxrt::log_uptime();
        // the main thread owns the window: it keeps answering its messages while the worker makes the surface and swapchain
        while (!b.cv.wait_for(lk, std::chrono::milliseconds(10), [&] { return b.done; }))
            if (on_main && !b.headless) {
                lk.unlock();
                nxrt::platform::pump_events();
                lk.lock();
            }
        NXLOG_I("boot", "gpu_thread: the game's first graphics call (thread %lu%s) waited %.2f s for the device", static_cast<unsigned long>(nxrt::os::thread_current_id()),
                on_main ? ", main" : "", nxrt::log_uptime() - t0);
    }
    if (b.device) {
        g_gfx_device = std::move(b.device);
        g_gfx_renderer = std::move(b.renderer);
    }
    if (!on_main) {
        // play mode's graphics half is added on the main thread; a first call from another thread waits for it (up to 2 s, in case the
        // main thread is itself waiting on this one) so frames are not presented while the overlay and the limiter hook go in
        if (b.gave_up) return;
        b.cv.wait_for(lk, std::chrono::seconds(2), [&] { return b.attached_done; });
        if (!b.attached_done && !b.gave_up) {
            b.gave_up = true;
            NXLOG_W("boot", "gpu_thread: thread %lu went on before the main thread attached play mode's graphics", static_cast<unsigned long>(nxrt::os::thread_current_id()));
        }
        return;
    }
    if (b.attached) return;
    b.attached = true;
    lk.unlock();
    nxrt::play::StartOptions po;
    po.device = g_gfx_device.get();
    po.renderer = g_gfx_renderer.get();
    po.window = !b.headless;
    po.overlay = !b.headless;
    nxrt::play::attach_graphics(po);
    nxrt::boot_gpu_set_wait(nullptr);
    {
        std::lock_guard<std::mutex> lk2(b.mu);
        b.attached_done = true;
    }
    b.cv.notify_all();
}

void show_romfs_error([[maybe_unused]] const std::string& msg) {
#ifdef _WIN32
    MessageBoxW(nullptr, widen_utf8(msg).c_str(), L"fefw: the game's files cannot be read", MB_OK | MB_ICONERROR);
#endif
}

// The game's own files cannot be read: says so (message box, stderr, the log and ObeliskChamber_fatal.txt, which the launcher shows) and ends with
// code 1, before the game's first fs call turns it into a guest abort and a bare "code 4" crash report (issue 142). Under Wine / Proton
// the usual cause is Steam's container (the Steam Linux Runtime), which sees only the home folder, /mnt, /media, /run/media and the
// Steam libraries: a dump elsewhere does not exist inside it.
[[noreturn]] void die_romfs(const std::string& romfs) {
    const bool wine = nxrt::host_is_wine();
    const auto msg = nxrt::services::romfs_error_message(romfs, wine);
    NXLOG_E("boot", "RomFS folder '%s' cannot be read (wine: %s)", romfs.c_str(), wine ? "yes" : "no");
    nxrt::log_flush();
    std::fprintf(stderr, "fefw: %s\n", msg.c_str());
    if (FILE* f = std::fopen("ObeliskChamber_fatal.txt", "w")) {
        std::fprintf(f, "fefw cannot find the game's files.\n\n%s\n", msg.c_str());
        std::fclose(f);
    }
    show_romfs_error(msg);
    nxrt::os::process_terminate(1);
}

// NSO header flags (0x0C): bits 0..2 LZ4 per segment, bit 7 ZBIC (Switch 2's patched zstd). 0xFFFFFFFF when unreadable.
uint32_t nso_flags(const std::string& path) {
    uint32_t flags = 0xFFFFFFFFu;
    if (FILE* f = open_read_utf8(path)) {
        uint8_t h[16] = {};
        if (std::fread(h, 1, sizeof h, f) == sizeof h && !std::memcmp(h, "NSO0", 4)) std::memcpy(&flags, h + 12, 4);
        std::fclose(f);
    }
    return flags;
}

// The supported builds of main (recomp/games/fefw/config.py BUILDS) and what differs between them here: the complete RomFS's file
// count ([fs] romfs_files: 131072's base and update merged; 1.2.0's is that plus the 400 files its update adds, counted on a dump) and
// the save folder (the newest update, 1.2.0, uses [fs] save_dir itself; an older one gets its own beside it: version_saves).
struct MainBuild {
    const char* id;            // 40 upper-case hex digits
    const char* version;
    const char* romfs_files;
    const char* romfs_bytes;   // the complete RomFS's size ([fs] romfs_bytes), "0" where it is not known
    const char* save_suffix;   // appended to [fs] save_dir ("" for the newest update)
    bool romfs_patch;          // an update a patch dump exists of: [fs] romfs_patch (its own files over the base RomFS) is used with it
};
constexpr MainBuild kMainBuilds[] = {
    {"DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", "131072", "252686", "29038319811", "-131072", false},
    {"BDE67CF40E0FE77113188F3AA9D01DD545C6B536", "1.2.0", "253086", "0", "", true},
};
const MainBuild* main_build_of(const std::string& id) {
    for (const MainBuild& b : kMainBuilds)
        if (id.compare(0, 40, b.id) == 0) return &b;
    return nullptr;
}

// main's build ID the game code was lifted from (fefw_rt_api.h main_build; the developer build: fefw_hle_build.h), "" when the stub is
// older than the field.
std::string g_lifted_build;
#ifdef FEFW_RT_DLL
const FefwRendererHooks* g_renderer_hooks = nullptr;

void publish_renderer_hooks(const std::string& main_bid) {
    if (!g_renderer_hooks) return;   // legacy stub
    const auto& r = *g_renderer_hooks;
    const char* problem = fefw_hooks_problem(r, g_lifted_build.c_str());
    if (main_bid.substr(0, 40) != g_lifted_build) problem = "wrong build ID";
    if (problem) {
        nxrt::set_emitted_hooks(g_lifted_build, {}, problem);
        return;
    }
    nxrt::EmittedHook sites[7];
    for (size_t i = 0; i < 7; ++i)
        sites[i] = {r.pc[i], r.kind[i] ? nxrt::HookKind::Mid : nxrt::HookKind::Inline};
    nxrt::set_emitted_hooks(g_lifted_build, sites);
}
#endif

// The build ID in an NSO's header (32 bytes at +0x40) as upper-case hex; "" when the file cannot be read or is not an NSO.
std::string nso_build_id(const std::string& path) {
    std::string id;
    if (FILE* f = open_read_utf8(path)) {
        uint8_t h[0x60] = {};
        if (std::fread(h, 1, sizeof h, f) == sizeof h && !std::memcmp(h, "NSO0", 4)) {
            static const char kHex[] = "0123456789ABCDEF";
            for (int i = 0x40; i < 0x60; i++) {
                id += kHex[h[i] >> 4];
                id += kHex[h[i] & 15];
            }
        }
        std::fclose(f);
    }
    return id;
}

// [boot] press = "A@12,A@20:500,PLUS@30,A#1500": scripted controller presses on player 1 (pkp_main.cpp has the same syntax).
struct ScriptedPress { uint64_t bit; double at; int hold_ms; bool by_frame = false; };
std::shared_ptr<nxrt::hid::ManualInputSource> g_pad;
std::vector<ScriptedPress> g_presses;
void press_thread(void*) {
    const uint64_t t0 = tick_ms();
    for (const ScriptedPress& p : g_presses) {
        if (p.by_frame) {
            while (!nxrt::nvn::backend_installed() || nxrt::nvn::backend_stats().presents < static_cast<uint64_t>(p.at)) sleep_ms(20);
        } else {
            const uint64_t due = t0 + static_cast<uint64_t>(p.at * 1000);
            for (uint64_t now = tick_ms(); now < due; now = tick_ms()) sleep_ms(static_cast<uint32_t>(due - now > 50 ? 50 : due - now));
        }
        NXLOG_I("boot", "scripted press at %.1f s", (tick_ms() - t0) / 1000.0);
        g_pad->press(0, p.bit);
        sleep_ms(static_cast<uint32_t>(p.hold_ms));
        g_pad->release(0, p.bit);
    }
}
void parse_presses(const std::string& spec) {
    using namespace nxrt::hid;
    static const struct { const char* n; NpadButtonBit b; } names[] = {{"A", kBtnA}, {"B", kBtnB}, {"X", kBtnX}, {"Y", kBtnY}, {"PLUS", kBtnPlus},
        {"MINUS", kBtnMinus}, {"UP", kBtnUp}, {"DOWN", kBtnDown}, {"LEFT", kBtnLeft}, {"RIGHT", kBtnRight}, {"L", kBtnL}, {"R", kBtnR}, {"ZL", kBtnZL}, {"ZR", kBtnZR}};
    size_t i = 0;
    while (i < spec.size()) {
        size_t j = spec.find(',', i);
        if (j == std::string::npos) j = spec.size();
        const std::string item = spec.substr(i, j - i);
        i = j + 1;
        size_t at = item.find('@');
        const bool by_frame = at == std::string::npos && item.find('#') != std::string::npos;
        if (by_frame) at = item.find('#');
        if (at == std::string::npos) continue;
        const std::string name = item.substr(0, at);
        const size_t colon = item.find(':', at);
        ScriptedPress sp{0, std::atof(item.c_str() + at + 1), colon == std::string::npos ? 300 : std::atoi(item.c_str() + colon + 1), by_frame};
        for (const auto& e : names) if (name == e.n) sp.bit = btn(e.b);
        if (sp.bit) g_presses.push_back(sp);
    }
}

// [boot] screenshot_at / screenshot_every: shot_<n>.png of the presented frame in the working directory.
void shot_thread(void*) {
    const int64_t first = nxrt::config_get_int("boot", "screenshot_at", 0), every = nxrt::config_get_int("boot", "screenshot_every", 0);
    int n = 0;
    sleep_ms(static_cast<uint32_t>(first * 1000));
    for (;;) {
        if (g_gfx_renderer) {
            char path[64];
            std::snprintf(path, sizeof path, "shot_%d.png", n++);
            g_gfx_renderer->request_screenshot(path);
            NXLOG_I("boot", "screenshot requested: %s", path);
        }
        if (every <= 0) break;
        sleep_ms(static_cast<uint32_t>(every * 1000));
    }
}

// [boot] max_seconds: log the state and end the process with exit code 124.
void deadline_thread(void* p) {
    sleep_ms(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p)));
    NXLOG_W("boot", "max_seconds reached: the guest is still running; ending the process");
    nxrt::log_flush();
    if (nxrt::nvn::backend_installed()) {
        const nxrt::nvn::BackendStats b = nxrt::nvn::backend_stats();
        NXLOG_I("boot", "nvn back end at the deadline: submits %llu lists %llu draws %llu (skipped %llu) presents %llu pipelines %llu textures %llu (failed %llu) unsupported %llu",
                (unsigned long long)b.submits, (unsigned long long)b.lists_replayed, (unsigned long long)b.draws, (unsigned long long)b.draws_skipped,
                (unsigned long long)b.presents, (unsigned long long)b.pipelines_created, (unsigned long long)b.textures_created,
                (unsigned long long)b.textures_failed, (unsigned long long)b.unsupported_ops);
        NXLOG_I("boot", "nvn unsupported operations: %s", nxrt::nvn::backend_unsupported_report().c_str());
    }
    NXLOG_I("boot", "state at the deadline:\n%s", nxrt::summary().c_str());
    nxrt::runlog_end("max_seconds", 124, true);
    nxrt::profile_flush();     // profile-guided builds: a timed run ([boot] max_seconds) keeps its counters
    nxrt::log_flush();
    nxrt::os::process_terminate(124);
}

// A detached helper thread (the default stack: it runs host code only).
void spawn_helper(nxrt::os::ThreadFn fn, void* arg, const char* name) {
    nxrt::os::ThreadDesc d;
    d.name = name;
    if (nxrt::os::Thread* t = nxrt::os::thread_create(d, fn, arg)) nxrt::os::thread_detach(t);
}

// Command line (or NXRT_FS_*), else the ini, else the build's default.
std::string fs_path(const char* key, const std::string& cli, const char* def) {
    if (!cli.empty()) nxrt::config_set("fs", key, cli.c_str());
    else if (!nxrt::config_has("fs", key)) nxrt::config_set("fs", key, def);
    return nxrt::config_get_str("fs", key, def);
}

int fefw_run(int argc, char** argv);

// The processor features the build of the game code needs (FEFW_CPU_*), logged at start-up.
uint32_t g_cpu_needs = FEFW_CPU_NEEDS_FMA_BUILD;

// Before the first lifted instruction: a CPU without what this build of the game code needs (`needs`: FMA3 / AVX for the default build,
// SSE4.2 / POPCNT for the compatible one, CX16 for both) would die on an illegal instruction in a blank window (issues 33, 5). Says which
// feature is missing in a message box, on stderr and in ObeliskChamber_fatal.txt (the launcher offers it), then ends with code 4.
void check_cpu_or_exit(uint32_t needs) {
    g_cpu_needs = needs;
    const fefw_cpu::Report r = fefw_cpu::probe();
    if (!r.missing(needs)) return;
    const std::string msg = fefw_cpu::message(r, needs);
    std::fprintf(stderr, "fefw: %s\n", msg.c_str());
    if (FILE* f = std::fopen("ObeliskChamber_fatal.txt", "w")) {
        auto yes = [&](uint32_t bit) { return (r.have & bit) ? "yes" : "NO"; };
        std::fprintf(f, "fefw cannot start on this processor.\n\n%s\n\nObeliskChamber.exe build: %s\nCPU features: FMA3 %s, AVX %s, SSE4.2 %s, POPCNT %s, CMPXCHG16B %s\n",
                     msg.c_str(), fefw_cpu::build_name(needs), yes(FEFW_CPU_FMA), yes(FEFW_CPU_AVX), yes(FEFW_CPU_SSE42), yes(FEFW_CPU_POPCNT),
                     yes(FEFW_CPU_CX16));
        std::fclose(f);
    }
#ifdef _WIN32
    MessageBoxA(nullptr, msg.c_str(), "fefw: this processor is too old", MB_OK | MB_ICONERROR);
#endif
    nxrt::os::process_terminate(4);
}

}  // namespace

#ifdef _WIN32
#define FEFW_RT_ENTRY_CALL(fn, argc, argv) fn(argc, argv)
#else
namespace {
struct MainArgs {
    int argc;
    char** argv;
    int rc;
    int (*start)(int, char**);
};
}  // namespace

// Linux: everything runs on a 128 MiB thread, see the file comment. Shared by main() (the developer ELF) and fefw_rt_main (the release runtime,
// which the stub's main() calls: the stub is compiled on the player's PC and stays free of this).
static int fefw_linux_run(int argc, char** argv, int (*start)(int, char**)) {
    // malloc stays on the brk heap (below 39 bits for a -no-pie exe): one arena, large blocks are still brk-backed up to 32 MiB
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 32 << 20);
    mallopt(M_TRIM_THRESHOLD, 256 << 20);
    signal(SIGPIPE, SIG_IGN);            // a warning written to a launcher's pipe after the launcher has gone must not end the game
    MainArgs a{argc, argv, 1, start};
    nxrt::os::fault_thread_init();       // the main thread too: a fault here must still reach the handlers
    nxrt::os::ThreadDesc d;
    d.stack_size = 128u << 20;           // /STACK:134217728 of the Windows exe
    d.stack_below = nxrt::os::kLowStackLimit;
    d.name = "fefw_main";
    nxrt::os::Thread* t = nxrt::os::thread_create(d, [](void* p) { auto* m = static_cast<MainArgs*>(p); m->rc = m->start(m->argc, m->argv); }, &a);
    if (!t) {
        std::fprintf(stderr, "fefw: cannot create the 128 MiB main thread\n");
        return 99;
    }
    nxrt::os::thread_join(t);
    nxrt::log_flush();
    std::fflush(nullptr);
    nxrt::os::process_terminate(a.rc);
}
#define FEFW_RT_ENTRY_CALL(fn, argc, argv) fefw_linux_run(argc, argv, fn)
#endif

#ifdef FEFW_RT_DLL
namespace {
const FefwRtModules* g_rt_mods;
int fefw_rt_start(int argc, char** argv) {
    const FefwRtModules* m = g_rt_mods;
    if (!fefw_rt_compatible(m)) {
#ifdef _WIN32
        MessageBoxA(nullptr, "ObeliskChamber.exe and fefw_rt.dll are from different releases: run Set up again in the launcher.", "fefw", MB_OK | MB_ICONERROR);
#else
        std::fprintf(stderr, "fefw: ObeliskChamber and libfefw_rt.a are from different releases: run Set up again in the launcher.\n");
#endif
        return 3;
    }
    // A stub from before cpu_needs (0.1.6 and older) was always the FMA3 build.
    const bool has_needs = m->size >= offsetof(FefwRtModules, cpu_needs) + sizeof(uint32_t);
    check_cpu_or_exit(has_needs ? m->cpu_needs : FEFW_CPU_NEEDS_FMA_BUILD);
    g_renderer_hooks = fefw_rt_hooks(m);
    const NxModule* nx[6] = {m->rtld, m->main, m->subsdk0, m->subsdk1, m->subsdk2, m->sdk};
    const uint32_t* abi[6] = {m->rtld_abi, m->main_abi, m->subsdk0_abi, m->subsdk1_abi, m->subsdk2_abi, m->sdk_abi};
    for (int i = 0; i < 6; i++) {
        kModules[i].nx = nx[i];
        kModules[i].abi = abi[i];
    }
    if (m->size >= offsetof(FefwRtModules, main_build) + sizeof(m->main_build) && m->main_build) g_lifted_build = m->main_build;
    return fefw_run(argc, argv);
}
}  // namespace

extern "C" int fefw_rt_main(int argc, char** argv, const FefwRtModules* m) {
    g_rt_mods = m;
    return FEFW_RT_ENTRY_CALL(fefw_rt_start, argc, argv);
}
#else
namespace {
int fefw_start(int argc, char** argv) {
    check_cpu_or_exit(FEFW_CPU_NEEDS_FMA_BUILD);     // the libraries of recomp/games/fefw are compiled with -mfma
    const NxModule* nx[6] = {&nxmod_rtld, &nxmod_main, &nxmod_subsdk0, &nxmod_subsdk1, &nxmod_subsdk2, &nxmod_sdk};
    const uint32_t* abi[6] = {&nxmod_rtld_abi, &nxmod_main_abi, &nxmod_subsdk0_abi, &nxmod_subsdk1_abi, &nxmod_subsdk2_abi, &nxmod_sdk_abi};
    for (int i = 0; i < 6; i++) {
        kModules[i].nx = nx[i];
        kModules[i].abi = abi[i];
    }
    g_lifted_build = fefw_build::kMainBuild;   // game-build/fefw/CMakeLists.txt: the build the libraries were lifted from
    return fefw_run(argc, argv);
}
}  // namespace

int main(int argc, char** argv) { return FEFW_RT_ENTRY_CALL(fefw_start, argc, argv); }
#endif

namespace {
// The settings file was fefw.ini before the project was renamed. A run folder that has only the old file gets a copy under the new name
// (its log path renamed with it), so the player's settings carry over; the old file is left where it is.
void adopt_old_ini(const char* new_name) {
    if (!new_name || !*new_name || file_exists(new_name) || !file_exists("fefw.ini")) return;
    FILE* in = std::fopen("fefw.ini", "rb");
    if (!in) return;
    std::string text;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, in)) > 0;) text.append(buf, n);
    std::fclose(in);
    for (size_t at = 0; (at = text.find("fefw.log", at)) != std::string::npos; at += 18) text.replace(at, 8, "ObeliskChamber.log");
    if (FILE* out = std::fopen(new_name, "wb")) {
        std::fwrite(text.data(), 1, text.size(), out);
        std::fclose(out);
    }
}

// ---- --build-pipelines (S1) -----------------------------------------------------------------------------------------------------
// The status file is written to a temporary name and renamed, so the launcher never reads half of it.
void write_build_status(const std::string& path, const fefw_build::Status& st) {
    if (path.empty()) return;
    const std::filesystem::path p = std::filesystem::u8path(path);
    std::filesystem::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << fefw_build::status_text(st);
        if (!f) return;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::filesystem::remove(p, ec);
        std::filesystem::rename(tmp, p, ec);
    }
}

void say_build(const std::string& line) {
    std::fprintf(stdout, "%s\n", line.c_str());
    std::fflush(stdout);
    NXLOG_I("boot", "%s", line.c_str());
}

// Exit codes of --build-pipelines (the launcher reads the status file; these are for a console). 3 and 4 are the memory guard's and the
// crash handler's, so "stopped" has a code of its own.
constexpr int kBuildOk = 0, kBuildError = 1, kBuildStopped = 5;

// [boot] build_pipelines: the graphics device as play makes it (a hidden window, so the same GPU is picked and the same device features are
// on; headless with [gfx] headless / [boot] gfx = headless, or when the windowed device cannot start), the NVN back end without the game's
// entry points, then nxrt::nvn::build_pipelines, then an orderly end. controls.ini is read first (play::load), as play reads it before the
// first pipeline: its display choices ([nvn] keys, HDR) shape some shader variants. Every way out tears down, runs nxrt::shutdown (the
// memory guard's and the watchdog's threads would otherwise end the process through std::terminate and a crash report) and ends the
// process with TerminateProcess, as play does.
[[noreturn]] void build_pipelines_mode() {
    const std::string status_path = nxrt::config_get_str("boot", "build_pipelines_status", "pipeline_build.txt");
    const std::filesystem::path stop_path = std::filesystem::u8path(status_path + ".stop");
    std::error_code ec;
    std::filesystem::remove(stop_path, ec);                     // a request left from an earlier run is not this run's
    fefw_build::Status st;
    write_build_status(status_path, st);
    bool window = false, backend = false;
    auto finish = [&](int code) {
        std::error_code e2;
        std::filesystem::remove(stop_path, e2);
        NXLOG_I("boot", "build-pipelines: peak memory %.0f MiB (private commit, memory guard)", static_cast<double>(nxrt::memguard_peak()) / (1024.0 * 1024.0));
        nxrt::log_flush();
        if (backend) nxrt::nvn::shutdown_backend();
        g_gfx_device.reset();
        if (window) nxrt::platform::destroy_window();
        nxrt::platform::shutdown();
        nxrt::shutdown();
        nxrt::log_flush();
        nxrt::os::process_terminate(code);
    };
    auto fail = [&](const std::string& why) {
        st.state = "error";
        st.message = why;
        write_build_status(status_path, st);
        say_build(fefw_build::end_line(st));
        finish(kBuildError);
    };
    if (!nxrt::config_get_bool("boot", "nvn", true)) fail("[boot] nvn is off: there is no graphics device to build pipelines with");
    const std::string gfxmode = nxrt::config_get_str("boot", "gfx", nxrt::config_get_bool("gfx", "headless", false) ? "headless" : "window");
    if (gfxmode == "none") fail("[boot] gfx is none: there is no graphics device to build pipelines with");
    if (nxrt::config_get_str("nvn", "pipeline_cache", "pipeline_cache.bin").empty())
        fail("[nvn] pipeline_cache is empty: there is no pipeline cache file to build into");
    nxrt::play::load();
    std::string err;
    if (gfxmode == "window") {
        nxrt::platform::init();
        nxrt::platform::WindowDesc wd;
        wd.title = nxrt::game::info().title;
        wd.width = 320;
        wd.height = 180;
        wd.hidden = true;
        window = nxrt::platform::create_window(wd);
        if (!window) NXLOG_W("boot", "build-pipelines: no window could be made: the device starts headless (on a PC with two GPUs it may pick another one)");
        else {
            nxrt::gfx::DeviceDesc dd;
            dd.headless = 0;
            g_gfx_device = nxrt::gfx::Device::create(dd, &err);
            if (!g_gfx_device) {
                NXLOG_W("boot", "build-pipelines: the windowed device did not start (%s): trying headless", err.c_str());
                nxrt::platform::destroy_window();
                window = false;
            }
        }
    }
    if (!g_gfx_device) {
        nxrt::gfx::DeviceDesc dd;
        dd.headless = 1;
        g_gfx_device = nxrt::gfx::Device::create(dd, &err);
        if (!g_gfx_device) fail("graphics device: " + err);
    }
    nxrt::nvn::BackendDesc bd;
    bd.device = g_gfx_device.get();
    bd.register_entry_points = false;
    if (!nxrt::nvn::install_backend(bd)) fail("the NVN back end failed to start (see the log)");
    backend = true;
    st.gpu = g_gfx_device->gpu().name;

    nxrt::nvn::PipelineBuildOptions o;
    o.threads = static_cast<int>(nxrt::config_get_int("boot", "build_pipelines_threads", 0));
    o.force = nxrt::config_get_bool("boot", "build_pipelines_force", false);
    auto last_line = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto last_stop_check = last_line;
    o.progress = [&](uint64_t done, uint64_t total) {
        const auto now = std::chrono::steady_clock::now();
        if (st.state == "running" && now - last_line >= std::chrono::milliseconds(250) && done != st.done) {
            last_line = now;
            st.done = done;
            st.total = total;
            write_build_status(status_path, st);
            std::fprintf(stdout, "%s\n", fefw_build::progress_line(done, total).c_str());
            std::fflush(stdout);
        }
        if (now - last_stop_check >= std::chrono::milliseconds(500)) {
            last_stop_check = now;
            std::error_code e2;
            if (std::filesystem::exists(stop_path, e2)) return false;   // the launcher's Skip: save what is built and end
        }
        return true;
    };
    o.started = [&](const nxrt::nvn::PipelineBuildResult& at) {
        st.state = "running";
        st.keys = at.keys;
        st.total = at.todo;
        st.threads = at.threads;
        st.identity = at.identity;
        write_build_status(status_path, st);
        say_build(fefw_build::start_line(st));
    };
    nxrt::nvn::PipelineBuildResult r;
    const bool ok = nxrt::nvn::build_pipelines(o, &r);
    st.keys = r.keys;
    st.threads = r.threads;
    st.identity = r.identity;
    if (!r.gpu.empty()) st.gpu = r.gpu;
    if (!ok) fail(r.error.empty() ? "the pipelines could not be built (see the log)" : r.error);
    st.done = r.built + r.failed;
    st.total = r.todo;
    st.built = r.built;
    st.failed = r.failed;
    st.seconds = r.seconds;
    st.median_ms = r.median_ms;
    st.state = r.already_ready ? "ready" : r.cancelled ? "stopped" : "done";
    st.message = r.already_ready ? (r.keys ? "every recorded pipeline is already built for this GPU and driver" : "no pipelines are recorded yet: play first")
                 : r.cancelled   ? "stopped: what was built is kept"
                 : r.failed      ? std::to_string(r.failed) + " pipelines could not be built (" + std::to_string(r.missing_shaders) +
                                  " without a usable shader in the cache); the game builds those when it needs them"
                                 : "";
    write_build_status(status_path, st);
    say_build(fefw_build::end_line(st));
    finish(r.cancelled ? kBuildStopped : kBuildOk);
    for (;;) sleep_ms(1000);                                    // finish ends the process
}

// A save folder for each update of main: the newest (1.2.0) uses [fs] save_dir as it is; an older one uses it with its version after it
// (save -> save-131072, %APPDATA%\...\save -> save-131072 beside it), so the two never write each other's files. The layout before
// (0.4.x and PR 414 test builds: the folder itself held 131072's saves, 1.2.0 had save-1.2.0) is changed once here (flip_layout; the
// launcher's layout.rs does the same, with the same rules, for the save, save-backups and mods folders), which then writes the marker
// file <folder>.layout beside the folder. The first start of 1.2.0 whose folder is missing or empty copies the 131072 folder into it,
// every slot (never moves it, and never copies back): the files are copied to <folder>.copying and renamed when all are there, so a
// copy cut short starts over on the next start.
std::filesystem::path utf8_path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

constexpr const char* kLayoutMarker = ".layout";            // beside the folder: save.layout (layout.rs MARKER_SUFFIX)
constexpr const char* kNewest = "1.2.0";
constexpr const char* kOldSuffix = "-131072";
constexpr const char* kTestSuffix = "-1.2.0";               // PR 414's name for 1.2.0's folder

// A regular file below `d`.
bool has_save_files(const std::string& d) {
    namespace fsys = std::filesystem;
    std::error_code e;
    fsys::recursive_directory_iterator it(utf8_path(d), e), end;
    if (e == std::errc::no_such_file_or_directory) return false;
    while (!e && it != end) {
        if (it->is_regular_file(e)) return true;
        if (!e) it.increment(e);
    }
    // An inaccessible save is not an empty save. Starting the game here
    // could populate the destination and prevent migration on the next run.
    if (e) die("Cannot check save folder %s (%s). Check access and start the game again.", d.c_str(), e.message().c_str());
    return false;
}

// Removes `d` and the folders in it, but never a file: a folder that still holds one stays (std::filesystem::remove fails on it).
void remove_empty_tree(const std::string& d) {
    namespace fsys = std::filesystem;
    std::error_code e;
    std::vector<fsys::path> dirs;
    for (fsys::recursive_directory_iterator it(utf8_path(d), e), end; !e && it != end; it.increment(e))
        if (it->is_directory(e) && !it->is_symlink(e)) dirs.push_back(it->path());
    std::sort(dirs.begin(), dirs.end(), [](const fsys::path& a, const fsys::path& b) { return a.native().size() > b.native().size(); });
    for (const auto& x : dirs) fsys::remove(x, e);
    fsys::remove(utf8_path(d), e);
}

// The folder layout before: `base` held 131072's saves, `base`-1.2.0 1.2.0's. Moves `base` to `base`-131072 unless that exists already
// (then `base` is the newest update's, from a change that stopped before its marker), and `base`-1.2.0 to `base` when that is free;
// deletes nothing. True once the marker is there; false when a move failed (logged; no marker, so the next start tries again).
bool flip_layout(const std::string& base) {
    namespace fsys = std::filesystem;
    std::error_code ec;
    const std::string marker = base + kLayoutMarker, old = base + kOldSuffix, test = base + kTestSuffix;
    if (fsys::exists(utf8_path(marker), ec)) return true;
    if (fsys::exists(utf8_path(base), ec) && !fsys::exists(utf8_path(old), ec)) {
        fsys::rename(utf8_path(base), utf8_path(old), ec);
        if (ec) {
            NXLOG_E("boot", "saves: moving the update 131072 saves from %s to %s failed (%s)", base.c_str(), old.c_str(), ec.message().c_str());
            return false;
        }
        NXLOG_I("boot", "saves: the update 131072 saves moved from %s to %s (the newest update uses %s)", base.c_str(), old.c_str(), base.c_str());
    }
    if (fsys::is_directory(utf8_path(test), ec)) {
        if (fsys::exists(utf8_path(base), ec)) {
            NXLOG_W("boot", "saves: %s was left as it is: %s is the newest update's folder already", test.c_str(), base.c_str());
        } else {
            fsys::rename(utf8_path(test), utf8_path(base), ec);
            if (ec) {
                NXLOG_E("boot", "saves: moving the update 1.2.0 saves from %s to %s failed (%s)", test.c_str(), base.c_str(), ec.message().c_str());
                return false;
            }
            NXLOG_I("boot", "saves: the update 1.2.0 saves moved from %s to %s", test.c_str(), base.c_str());
        }
    }
    fsys::create_directories(utf8_path(marker).parent_path(), ec);
    const std::string name = utf8_path(base).filename().string();
#ifdef _WIN32
    FILE* const f = _wfopen(utf8_path(marker).wstring().c_str(), L"wb");
#else
    FILE* const f = std::fopen(marker.c_str(), "wb");
#endif
    if (f) {
        std::fprintf(f, "%s = update %s, %s%s = update 131072\n", name.c_str(), kNewest, name.c_str(), kOldSuffix);
        std::fclose(f);
    } else {
        NXLOG_W("boot", "saves: could not write %s (the folders are checked again at the next start)", marker.c_str());
    }
    return true;
}

void version_saves(const MainBuild& b) {
    namespace fsys = std::filesystem;
    std::string base = nxrt::services::save_dir();
    while (base.size() > 3 && (base.back() == '\\' || base.back() == '/')) base.pop_back();
    if (std::filesystem::path(base).relative_path().empty()) {   // a drive root: no folder beside it to put the other update's saves in
        NXLOG_E("boot", "update %s: [fs] save_dir = %s is a drive root; its saves stay there (set a folder to keep each update's apart)",
                b.version, base.c_str());
        return;
    }
    const auto use = [](const std::string& dir) {
        // the environment wins over the ini (diag/config.cpp lookup): with NXRT_FS_SAVE_DIR set, that is what has to change. Other threads
        // run by now; on Linux that is safe only because the variable exists: glibc then changes its entry in place and frees nothing.
        if (const char* e = std::getenv("NXRT_FS_SAVE_DIR"); e && *e) nxrt::os::setenv_utf8("NXRT_FS_SAVE_DIR", dir.c_str());
        else nxrt::config_set("fs", "save_dir", dir.c_str());
    };
    std::error_code ec;
    const bool flipped = flip_layout(base);
    const std::string mine = base + b.save_suffix, old = base + kOldSuffix, test = base + kTestSuffix;
    if (!flipped) {
        // a move failed (logged): this start keeps the layout before (launcher layout.rs folder_for), so neither update writes the
        // other's files: 131072 the plain folder (or -131072 once the plain one has moved), the newest the -1.2.0 folder; nothing copied
        const bool moved = !fsys::exists(utf8_path(base), ec) && fsys::exists(utf8_path(old), ec);
        const std::string dir = *b.save_suffix ? (moved ? old : base) : test;
        if (dir != base) use(dir);
        NXLOG_W("boot", "update %s: save data in %s this time (the folders were not changed, see above)", b.version, dir.c_str());
        return;
    }
    if (*b.save_suffix) {
        use(mine);
        NXLOG_I("boot", "update %s: save data in %s (its own folder)", b.version, mine.c_str());
        return;
    }
    if (has_save_files(mine) || !has_save_files(old)) {
        NXLOG_I("boot", "update %s: save data in %s%s", b.version, mine.c_str(), has_save_files(mine) ? "" : " (new; no update 131072 saves to copy)");
        return;
    }
    const fsys::path tmp = utf8_path(mine + ".copying");
    fsys::remove_all(tmp, ec);
    if (!ec) fsys::copy(utf8_path(old), tmp, fsys::copy_options::recursive, ec);
    if (!ec) {
        remove_empty_tree(mine);   // no files in it (has_save_files above); one that still holds a file makes the rename fail
        for (int attempt = 0; attempt <= 20; ++attempt) {
            if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            fsys::rename(tmp, utf8_path(mine), ec);
            if (ec != std::errc::permission_denied && ec != std::errc::device_or_resource_busy) break;
        }
    }
    if (ec) {
        const std::string message = "Could not copy update 131072 saves to " + mine + " (" + ec.message() +
                                    "). Your originals are in " + old + ". Check free space and file access, then restart to retry.";
        fsys::remove_all(tmp, ec);
#ifdef _WIN32
        std::ofstream("ObeliskChamber_fatal.txt") << message << '\n';
#endif
        die("%s", message.c_str());
    }
    size_t n = 0;
    for (fsys::recursive_directory_iterator it(utf8_path(mine), ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file(ec) ? 1 : 0;
    NXLOG_I("boot", "update %s: first start, the update 131072 saves were copied from %s to %s (%zu files; the 131072 folder is unchanged "
            "and nothing is copied back)", b.version, old.c_str(), mine.c_str(), n);
}

// The add-on contents in the [aoc] folder, by title ID, with main's update: which add-ons need which update is not checked.
void log_dlc(const MainBuild* b) {
    namespace fsys = std::filesystem;
    const std::string dir = nxrt::config_get_str("aoc", "dir", "game/dlc");
    std::string ids;
    std::error_code ec;
    for (fsys::directory_iterator it(utf8_path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (n.size() == 16 && std::all_of(n.begin(), n.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }))
            ids += (ids.empty() ? "" : " ") + n;
    }
    NXLOG_I("boot", "add-on content for update %s in %s: %s", b ? b->version : "(unknown)", dir.c_str(), ids.empty() ? "none" : ids.c_str());
}

int fefw_run(int argc, char** argv) {
    nxrt_register_game_ObeliskChamber();           // before anything reads it (nxrt::init, the services): docs/GAME_BOUNDARY.md
    std::string exefs_arg, main_arg, romfs_arg;
    const char* ini = nullptr;
    const char* logp = nullptr;
    std::vector<std::pair<std::string, std::string>> boot_opts;   // [boot] keys from the command line, applied after nxrt::init() loads the ini
    for (int i = 1; i < argc; i++) {
        auto arg = [&](const char* n) { return !std::strcmp(argv[i], n) && i + 1 < argc; };
        if (arg("--exefs")) exefs_arg = argv[++i];
        else if (arg("--main")) main_arg = argv[++i];
        else if (arg("--romfs")) romfs_arg = argv[++i];
        else if (arg("--ini")) ini = argv[++i];
        else if (arg("--log")) logp = argv[++i];
        else if (arg("--max-seconds")) boot_opts.emplace_back("max_seconds", argv[++i]);
        else if (arg("--link")) boot_opts.emplace_back("link", argv[++i]);
        else if (!std::strcmp(argv[i], "--no-nvn")) boot_opts.emplace_back("nvn", "0");
        else if (!std::strcmp(argv[i], "--headless")) boot_opts.emplace_back("gfx", "headless");
        else if (!std::strcmp(argv[i], "--window")) boot_opts.emplace_back("gfx", "window");
        else if (!std::strcmp(argv[i], "--build-pipelines")) boot_opts.emplace_back("build_pipelines", "1");
        else if (!std::strcmp(argv[i], "--force")) boot_opts.emplace_back("build_pipelines_force", "1");
        else if (arg("--threads")) boot_opts.emplace_back("build_pipelines_threads", argv[++i]);
        else if (arg("--status")) boot_opts.emplace_back("build_pipelines_status", argv[++i]);
        else { std::fprintf(stderr, "fefw: unknown argument %s\n", argv[i]); return 2; }
    }
    // --build-pipelines logs to its own file (--log, else pipeline_build.log), so ObeliskChamber.log keeps the last play session: the
    // ini's [log] path would win over --log, the environment wins over both
    for (const auto& kv : boot_opts)
        if (kv.first == "build_pipelines" && !std::getenv("NXRT_LOG")) nxrt::os::setenv_utf8("NXRT_LOG", logp ? logp : "pipeline_build.log");
#ifndef _WIN32
    // Linux: the install folder holds the ini, the log, save/ and the caches. Started from another folder (a shortcut, Steam), with no ini
    // there and none named, go to the folder of the executable when the ini is beside it.
    if (!ini && !std::getenv("NXRT_INI") && !file_exists(nxrt::game::info().game_ini)) {
        std::error_code ec;
        const std::filesystem::path home = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
        if (!ec && file_exists((home / nxrt::game::info().game_ini).string())) std::filesystem::current_path(home, ec);
    }
#endif
    if (!ini && !std::getenv("NXRT_INI")) adopt_old_ini(nxrt::game::info().game_ini);
    if (!ini && !std::getenv("NXRT_INI") && file_exists(nxrt::game::info().game_ini)) ini = nxrt::game::info().game_ini;

    nxrt::InitOptions opt;
    opt.ini_path = ini;
    // No --log and no [log] path in the ini: ObeliskChamber.log, the name the launcher's reports and the F1 page look for. Before, only an
    // ini the launcher created had [log] path set, so a run folder with an older or hand-made ini wrote the runtime's nxrt.log.
    opt.log_path = logp ? logp : "ObeliskChamber.log";
    opt.app_build = FEFW_BUILD_ID;   // the log's first line and the crash reports name the build
    if (!nxrt::init(opt)) {
#ifdef __linux__
        // Honour --headless and timed runs even when the runtime itself failed to start.
        for (const auto& kv : boot_opts) nxrt::config_set("boot", kv.first.c_str(), kv.second.c_str());
#endif
        die("runtime start-up failed (address-space layout)");
    }
    for (const auto& kv : boot_opts) nxrt::config_set("boot", kv.first.c_str(), kv.second.c_str());
    const std::string exefs = fs_path("exefs", exefs_arg, FEFW_EXEFS_DEFAULT);
    const std::string main_nso = fs_path("main", main_arg, FEFW_MAIN_DEFAULT);
    const std::string romfs = fs_path("romfs", romfs_arg, FEFW_ROMFS_DEFAULT);
    nxrt::config_set("process", "program_id", "0x04007EF01F8AE000");     // GetInfo(ProgramId); an ini value or the environment still wins
    if (nxrt::config_get_bool("boot", "build_pipelines", false)) build_pipelines_mode();   // no game: the pipelines, then the end (does not return)
    // main's build ID before play mode starts: the game module takes that build's addresses (runtime/games/ObeliskChamber/ObeliskChamber_build.cpp)
    const std::string main_bid = nso_build_id(main_nso.empty() ? exefs + kPathSep + "main" : main_nso);
    nxrt::game::set_main_build_id(main_bid);
    const MainBuild* mb = main_build_of(main_bid);
    // ObeliskChamber.exe's game code is one build's: another main would run that build's code with the other's addresses and data
    if (!g_lifted_build.empty() && !main_bid.empty() && main_bid.compare(0, 40, g_lifted_build) != 0) {
        const MainBuild* lb = main_build_of(g_lifted_build);
        const std::string msg = std::string("ObeliskChamber.exe was built from the game code of update ") + (lb ? lb->version : g_lifted_build.c_str()) +
                                ", but the game files it is pointed at are update " + (mb ? mb->version : "(unknown)") + " (main build ID " +
                                main_bid + ").\n\nRun Set up again in the launcher: it builds ObeliskChamber.exe for the game files you picked.";
        die("%s", msg.c_str());
    }
#ifdef FEFW_RT_DLL
    publish_renderer_hooks(main_bid);
#elif defined(FEFW_MAIN_HOOKS)
    if (main_bid.substr(0, 40) == g_lifted_build) FEFW_MAIN_HOOKS();
#endif
    // the complete RomFS (base and update merged): 252,686 files in update 131072. Dumps well short of it crash at boot (#64: 157,847 is
    // the base game's RomFS, 221,339 a partial copy); services/fs.cpp names the cause in the crash report. 0 turns the check off.
    if (!nxrt::config_has("fs", "romfs_files")) nxrt::config_set("fs", "romfs_files", mb ? mb->romfs_files : "252686");
    if (mb && !nxrt::config_has("fs", "romfs_bytes")) nxrt::config_set("fs", "romfs_bytes", mb->romfs_bytes);
#ifdef __linux__
    if (!lock_linux_saves(nxrt::services::save_dir())) {
        constexpr auto message = "Another copy is using these saves. Close it before starting the game.";
        NXLOG_E("boot", "%s", message);
        nxrt::log_flush();
        std::fprintf(stderr, "%s\n", message);
        return 73;
    }
#endif
    if (mb) version_saves(*mb);
    // GetDisplayVersion: the title profile's default version is the default build's (game::info().version, 131072). Another update's main
    // gets its own (an ini or environment [title] display_version still wins); profile_reload() loads the profile with it, before any game
    // service call reads it. 131072 is unchanged (nothing set, the profile still loads on first use).
    if (mb && !nxrt::config_has("title", "display_version") && std::strcmp(mb->version, nxrt::game::info().version) != 0) {
        nxrt::config_set("title", "display_version", mb->version);
        nxrt::services::profile_reload();
    }
    // [fs] romfs_patch is an update's files: left over in the ini, or set with another main, it would lay them over the wrong version
    if ((!mb || !mb->romfs_patch) && !nxrt::services::romfs_patch_dir().empty()) {
        NXLOG_W("boot", "[fs] romfs_patch = %s is not used: main is update %s, which has no update RomFS", nxrt::services::romfs_patch_dir().c_str(),
                mb ? mb->version : "(unknown)");
#ifdef _WIN32
        if (const char* e = std::getenv("NXRT_FS_ROMFS_PATCH"); e && *e) nxrt::os::unsetenv_utf8("NXRT_FS_ROMFS_PATCH");
#else
        // empty counts as not set (diag/config.cpp lookup); removing it would shift the other entries under a thread that is in getenv
        if (const char* e = std::getenv("NXRT_FS_ROMFS_PATCH"); e && *e) nxrt::os::setenv_utf8("NXRT_FS_ROMFS_PATCH", "");
#endif
        nxrt::config_set("fs", "romfs_patch", "");
    }
    log_dlc(mb);
    NXLOG_I("boot", "ObeliskChamber.exe build: %s", fefw_cpu::build_name(g_cpu_needs));
    nxrt::cpu::set_game_build(fefw_cpu::build_name(g_cpu_needs));   // the F1 menu's Debug page shows it
    NXLOG_I("boot", "CPU: %s", nxrt::cpu::summary_line().c_str());
    {   // the native replacements' environment switches (fefw_hle.cpp reads them itself and announces only on stderr), so a run's log
        // shows which were set
        static const char* const kHleSwitches[] = {"FEFW_HLE_CULL", "FEFW_HLE_CULL_SCREEN", "FEFW_HLE_CULL_LOOPS", "FEFW_HLE_OBJECT_PASSES",
                                                   "FEFW_HLE_PHYSX_RAYCAST", "FEFW_HLE_PHYSX_SWEEP", "FEFW_HLE_G3D_BONES", "FEFW_HLE_SMALL_ALLOC",
                                                   "FEFW_HLE_SMALL_ALLOC_MB", "FEFW_HLE_ZSTD", "FEFW_HLE_JOB_GROUPS", "FEFW_HLE_JOB_STATS",
                                                   "FEFW_HLE_LOD_PICK", "FEFW_HLE_G3D_EULER"};
        std::string set;
        for (const char* name : kHleSwitches)
            if (const char* v = std::getenv(name)) set += std::string(set.empty() ? "" : " ") + name + "=" + v;
        NXLOG_I("boot", "native replacement switches set: %s", set.empty() ? "none (each at its default: runtime/docs/CONFIG.md)" : set.c_str());
    }
    NXLOG_I("boot", "power: %s", nxrt::cpu::power_line().c_str());
    NXLOG_I("boot", "%s (update %s): exefs '%s', main '%s', romfs '%s'", nxrt::game::info().title, mb ? mb->version : nxrt::game::info().version, exefs.c_str(),
            main_nso.c_str(), romfs.c_str());
    NXLOG_I("boot", "main build ID: %s (%s)%s%s", main_bid.empty() ? "(cannot be read)" : main_bid.c_str(), mb ? mb->version : "not a supported update",
            g_lifted_build.empty() ? "" : "; the game code is built for ", g_lifted_build.empty() ? "" : g_lifted_build.c_str());
    if (nxrt::config_get_bool("gfx", "own_renderer", false) || nxrt::config_get_bool("gfx", "own_step_log", false)) {
        if (!nxrt::emitted_hooks_supplied())
            NXLOG_I("boot", "No Native hook record in this build");
        else if (const auto count = nxrt::emitted_hooks_count())
            NXLOG_I("boot", "Native renderer hooks verified: %zu", count);
        else
            NXLOG_I("boot", "Native renderer hooks unavailable: %s", nxrt::emitted_hooks_reason().c_str());
    }
    // a folder, or a .nup package served as the RomFS image; without either the game aborts in its first fs call (issue 142)
    if (!dir_exists(romfs) && !file_exists(romfs)) die_romfs(romfs);
    nxrt::services::start_romfs_prescan();   // [fs] prescan: the folder trees are read while the window and the Vulkan device are made

    const bool nvn = nxrt::config_get_bool("boot", "nvn", true);
    // [boot] gfx = window (default) | headless (an offscreen image ring; also the default when [gfx] headless is set) | none (logging stubs only)
    const std::string gfxmode = nvn ? nxrt::config_get_str("boot", "gfx", nxrt::config_get_bool("gfx", "headless", false) ? "headless" : "window") : "none";
    if (mb && mb->romfs_patch) {
        const auto patch = nxrt::services::romfs_patch_dir();
        if (!patch.empty()) nxrt::services::check_romfs_update(patch, !dir_exists(patch), gfxmode == "window" ? show_romfs_error : nullptr);
    }

    bool play_started = false;
    if (nvn) {
        nxrt::nvn::install();   // nvnBootstrapLoader and the NVN entry points (logging stubs for what no back end implements)
        if (gfxmode != "none") {
            const bool headless = gfxmode != "window";
            nxrt::play::DisplayConfig disp;
            if (!headless) {
                disp = nxrt::play::display();       // controls.ini: window size, present mode, frame cap
                nxrt::platform::init();
                nxrt::platform::WindowDesc wd;
                wd.title = nxrt::game::info().title;
                wd.width = disp.width;
                wd.height = disp.height;
                if (!nxrt::platform::create_window(wd)) die("cannot create the game window (Vulkan 1.3 driver needed; the reason is in the log)");
            }
            bool gpu_thread = nxrt::config_get_bool("boot", "gpu_thread", true);
            if (gpu_thread && !headless && (disp.window_mode != "windowed" || disp.monitor > 0)) {
                // [fefw] output = window takes the game's output size from the window at play start. With gpu_thread the switch to
                // borderless or exclusive and the move to another display only happen once the device exists (play::attach_graphics),
                // so that size would be the windowed one: keep the old order there. output = screen only minds the move to another display.
                std::string out = nxrt::config_get_str("fefw", "output", "console");
                for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (out == "window" || (out == "screen" && disp.monitor > 0)) {
                    gpu_thread = false;
                    NXLOG_I("boot", "gpu_thread: off for this start ([fefw] output = %s with a %s window%s: the output size needs the placed window)",
                            out.c_str(), disp.window_mode.c_str(), disp.monitor > 0 ? " on another display" : "");
                }
            }
            if (gpu_thread) {
                GpuBoot& b = g_gpu_boot;
                b.headless = headless;
                b.disp = disp;
                b.main_tid = nxrt::os::thread_current_id();
                b.started = nxrt::log_uptime();
                nxrt::boot_gpu_set_wait(&gpu_boot_wait);
                std::thread(&gpu_boot_run).detach();   // done is signalled under the mutex; nothing joins it (an early exit must not)
                NXLOG_I("boot", "gpu_thread: the graphics device is made on its own thread while the game's modules load ([boot] gpu_thread)");
                nxrt::play::StartOptions po;   // graphics half later (gpu_boot_wait, on this thread)
                po.window = !headless;
                po.overlay = !headless;
                nxrt::play::start(po);
                play_started = true;
            } else {
                nxrt::gfx::DeviceDesc dd;
                dd.headless = headless ? 1 : 0;
                std::string err;
                g_gfx_device = nxrt::gfx::Device::create(dd, &err);
                if (!g_gfx_device) die("graphics device: %s", err.c_str());
                nxrt::gfx::RendererDesc rd;
                rd.headless_width = static_cast<uint32_t>(nxrt::config_get_int("boot", "headless_width", 1280));
                rd.headless_height = static_cast<uint32_t>(nxrt::config_get_int("boot", "headless_height", 720));
                if (!headless) rd.present_mode = disp.present_mode;
                g_gfx_renderer = nxrt::gfx::Renderer::create(*g_gfx_device, rd, &err);
                if (!g_gfx_renderer) die("renderer: %s", err.c_str());
                nxrt::nvn::BackendDesc bd;
                bd.device = g_gfx_device.get();
                bd.renderer = g_gfx_renderer.get();
                if (!headless) {
                    bd.limiter = nxrt::play::limiter();
                    bd.keep_aspect = disp.keep_aspect;
                }
                if (!nxrt::nvn::install_backend(bd)) die("NVN back end failed to start (see the log)");
                NXLOG_I("boot", "NVN back end running on %s (%s)", g_gfx_device->gpu().name.c_str(), headless ? "headless" : "window");
                nxrt::play::StartOptions po;
                po.device = g_gfx_device.get();
                po.renderer = g_gfx_renderer.get();
                po.window = !headless;
                po.overlay = !headless;
                nxrt::play::start(po);
                play_started = true;
            }
        }
    }
    if (!play_started) {
        nxrt::play::StartOptions po;           // no graphics: play mode still turns scripted keys into pad input
        po.overlay = false;
        nxrt::play::start(po);
    }

    // 1. map, 2. register
    for (const GameModule& g : kModules) {
        const bool is_main = !std::strcmp(g.file, "main");
        const std::string path = is_main && !main_nso.empty() ? main_nso : exefs + kPathSep + g.file;
        if (!file_exists(path)) die("module file %s not found (set [fs] exefs, and [fs] main for the uncompressed main)", path.c_str());
        const uint32_t flags = nso_flags(path);
        if (flags != 0xFFFFFFFFu && (flags & 0x80u))
            die("%s is ZBIC-compressed, which the NSO loader cannot read: set [fs] main to the uncompressed NSO", path.c_str());
        nxrt::LoadOptions lo;
        lo.name = g.file;
        lo.base = g.nx->base;
        std::string err;
        nxrt::Module* m = nxrt::module_load_nso_file(path.c_str(), lo, &err);
        if (!m) die("cannot load %s: %s", path.c_str(), err.c_str());
        if (m->base() != g.nx->base) die("module %s is mapped at a base different from the one the library was lifted for", g.file);
        const nxrt::RegResult r = nxrt::nxmodule_register(m, g.nx, *g.abi);
        if (!r.ok()) die("lifted module %s refused: %s", g.file, r.message.c_str());
        NXLOG_I("boot", "module %s at 0x%llx (%s)", g.file, static_cast<unsigned long long>(m->base()), path.c_str());
    }

    // The functions the installed mods change, from the DLL Set up built for them (nxrt/mod_swap.h); nothing without one. The patched
    // main is mapped by now, so the game can't go on without its code.
    if (std::string why; !nxrt::mod_swap_load(exefs, &why))
        die("The code of the installed mods can't be used: %s.\n\nPress Set up in the launcher to build it again. If that doesn't help, an antivirus "
            "may be holding the file back, or set \"mod_swap\" to false in build_options.json and press Set up: the mods are then built into the game.", why.c_str());

    // The game reaches NVN only through `nvnBootstrapLoader` (an import the sdk defines): forced to the runtime's NVN front end, and the
    // sdk's own definition replaced in the call table for indirect calls (pkp_main.cpp, debug note 120).
    if (nxrt::config_get_bool("boot", "nvn", true)) {
        nxrt::module_override_symbol("nvnBootstrapLoader");
        if (const uint64_t def = nxrt::nxmodule_find_export("nvnBootstrapLoader"))
            if (nxrt::HleFn fn = nxrt::hle_lookup("nvnBootstrapLoader")) nxrt::fn_register(def, fn);
    }

    // 3. link: [boot] link = rtld (default: the host maps and protects, the lifted rtld relocates every module) | host (the runtime's linker)
    const std::string link = nxrt::config_get_str("boot", "link", "rtld");
    if (link == "host") {
        if (!nxrt::module_link_all()) die("linking the modules failed (see the log)");
    } else {
        nxrt::module_protect_all();
    }

    if (const std::string spec = nxrt::config_get_str("boot", "press", ""); !spec.empty()) {
        parse_presses(spec);
        g_pad = std::make_shared<nxrt::hid::ManualInputSource>();
        g_pad->connect(0, nxrt::hid::NpadStyle::FullKey);
        nxrt::hid::set_input_source(g_pad);
        spawn_helper(press_thread, nullptr, "fefw_press");
    }
    if (nxrt::config_get_int("boot", "screenshot_at", 0) > 0) spawn_helper(shot_thread, nullptr, "fefw_shot");
    if (const int64_t s = nxrt::config_get_int("boot", "max_seconds", 0); s > 0)
        spawn_helper(deadline_thread, reinterpret_cast<void*>(static_cast<uintptr_t>(s * 1000)), "fefw_deadline");

    // 4. the main thread: main.npdm says 1 MiB of stack, priority 44, core 0 (runtime/games/ObeliskChamber/ObeliskChamber_core.cpp)
    const uint64_t stack = static_cast<uint64_t>(nxrt::config_get_int("boot", "main_stack_kb", 1024)) << 10;
    const uint32_t h = nxrt::kernel::main_thread_adopt(stack, "main");
    if (!h) die("cannot create the main thread");
    ::Ctx* ctx = nxrt::kernel::current_ctx();

    const uint64_t entry = kModules[0].nx->base;
    if (!nxrt::fn_lookup(entry)) die("the lifted rtld has no function at its entry: rebuild the game libraries (config.py extra_entries)");

    // 5. the first instruction: rtld offset 0. x0 = 0 (the exception entry would be non-zero), x1 = the main thread's handle.
    ctx->x[0] = 0;
    ctx->x[1] = h;
    ctx->x[30] = 0;
    NXLOG_I("boot", "entering rtld at 0x%llx (x1 = main thread handle 0x%x)", static_cast<unsigned long long>(entry), h);
    nxrt::dispatch_call(ctx, entry);

    NXLOG_I("boot", "the entry function returned (x0 = 0x%llx): ending the process", static_cast<unsigned long long>(ctx->x[0]));
    nxrt::play::stop();
    nxrt::kernel::main_thread_release();
    nxrt::shutdown();
    return static_cast<int>(ctx->x[0] & 0xff);
}
}  // namespace
