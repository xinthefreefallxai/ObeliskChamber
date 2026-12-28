// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: output and render size (notes/resolution.md). Offsets are in main of update 131072 (1.2.0's in ObeliskChamber_build.h).
//
// The game picks one of six render configs once at boot (0x1818350) and applies it once (0x64a660): DLSS output size, render size (half
// per side) and shadow-map size. The configs are built at 0xaa8f90 as std::shared_ptrs at 0x223e0b0 (16 bytes each); the data is the
// object + 0x18: output w/h (+0, +4), render w/h (+8, +0xc), shadow-map base size (+0x10), then quality factors and flags up to +0x7c.
// The selection calls nn::oe::GetCurrentGraphicsScale after the table is built and before it reads it, so the host's answer to that call
// rewrites the sizes first; the game then makes its targets, DLSS network, UI layers and jitter sequence (8 x ratio^2 phases) itself.
// The window textures are 3840x2160 (the graphics object's seed size, 0x18102a4), the cap for the output; the window crop is
// min(output, display size), so the vi answer must give 2160p for outputs above 1440p (the docked default does).
//
// [fefw] output = screen | console | 720p | 1080p | 1440p | 2160p | 4k | window | WxH     (console: each config keeps its own)
// [fefw] ultrawide = auto | off                                                   (auto: an output wider than 16:9 keeps its shape,
//                                                                                  ObeliskChamber_wide.cpp; a narrower one gets 16:9 inside it)
// [fefw] render_ratio = 0 (the config's own, 0.5) | 0.25..1.0 per side            (1.0: DLAA)
//                       handheld: 540 lines as the console's handheld mode, at least half per side (ObeliskChamber_presets.h)
// [fefw] render = WxH                                                              (wins over render_ratio)
// [fefw] shadow_size = 0 (the config's) | 512..8192                                (shadow-map base size)
// [fefw] quality = console | docked                                                (docked: config 0's quality fields in every config)
// [fefw] rt_pool_overflow_mb = 3072 | 0..3072                                       (room past the render-target pool, below)
// [fefw] portrait_pool_overflow_mb = 256 | 0..1024                                 (room past the talk-portrait pool, below)
//
// The render-target pool. Graphics init makes it at 0x646f88 (`mov w9, #0x3f000000`, flags 0xa1: CPU no access, GPU cached,
// compressible) as a pool object of 0x160 bytes (0x5d640): the NVNmemoryPool at +8 over 0x3f000000 bytes of the game's heap, and at +0x108
// an nn::mem::NumberLineAllocator in 256-byte units that is given the whole pool (AddRange(0, size / 256)). Every render target and the
// shadow maps are placed by it. 1008 MiB holds the console's sizes; 4096 or 8192 shadows (64 or 256 MiB each, five of them) or a 2160p
// output rendered above half per side do not fit: the allocator answers offset -1 and the targets get no storage (a black picture).
// The back end gives a texture placed past the end of a pool the CPU cannot access GPU memory of its own (nvnTextureInitialize, host-backed
// storage). So the host stands in front of that allocator (its SDK imports): when it finds no room, a room past the pool answers instead,
// rt_pool_overflow_mb from offset 1 GiB on (first fit; Free gives the place back). The allocator itself is left as it is: whatever fits in
// the pool is placed exactly where it was before. 0 = off: such targets get offset -1 (the back end still backs them, but texture objects over
// one of them cannot share its image), and above 1440p output the render is capped at half per side.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"
#include "ObeliskChamber_presets.h"

#include "nxrt/gfx_tuning.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <cstdlib>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"
#include "nxrt/platform.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw";
constexpr const char* kGetScale = "_ZN2nn2oe23GetCurrentGraphicsScaleEv";
const auto& kConfigs = g_build.res.kConfigs;   // 6 x std::shared_ptr<config>
constexpr int kConfigCount = 6;
// Configs 0 to 2 are the docked ones, 3 to 5 the handheld ones. The handheld ones differ from the docked in a few quality fields (a user's
// log: +0x10 shadow size 1536 for 2048, +0x30 0.75 for 1, +0x34 1 for 0, +0x58 0.7 for 1, +0x64 0.8 for 1, +0x78 1 for 0): what the console
// gives up in handheld mode. [fefw] quality = handheld puts config 3's fields in every config, for a PC that wants the frame rate.
constexpr int kHandheldConfig = 3;
constexpr uint64_t kConfigBytes = 0x80;
constexpr uint64_t kShadow = 0x10;
constexpr uint64_t kDepthPass = 0x74;           // a byte: the scene gets its early depth pass. Configs 2, 4 and 5 leave it out: besides the sizes nothing else tells them from 1 and 3
constexpr int kMaxW = 3840, kMaxH = 2160;
// Changing the render size while the game runs ([nvn] dynres). The game has its own path for it (a console is docked and undocked while it
// runs): each frame its task 0x1818600 (priority 324) looks at the operation and performance mode events and at a "settings changed"
// byte (0x22ab001, set at 0x1814210); when one of them is set it picks the config again and writes its sizes as the pending ones in the
// graphics object (render +0x3408/+0x340c, output +0x3410/+0x3414), and the next task, 0x64a660 (priority 326), sees pending != current
// (+0x33f8..+0x3404), waits for the GPU, frees and rebuilds the render targets and sets the upscaler up again (0x1913b40). So the host
// rewrites the configs' render size and sets that byte; the rest is the game's.
const auto& kSettingsChanged = g_build.res.kSettingsChanged;
const auto& kGraphicsGot = g_build.res.kGraphicsGot;   // -> the global that holds the graphics object (0x1813ff4)
constexpr uint64_t kCurRender = 0x33f8;         // in the graphics object: the render size in force (w, h)

struct Res {
    uint64_t base = 0;
    uint64_t sdk_fn = 0;
    int out_w = 0, out_h = 0;      // 0: the config's own
    int render_w = 0, render_h = 0;
    double ratio = 0;              // 0: the config's own
    bool handheld_ratio = false;   // [fefw] render_ratio = handheld: from each config's output height
    int shadow = 0;
    bool docked_quality = false;
    bool handheld_quality = false; // [fefw] quality = handheld: the first handheld config's quality fields in every config
    struct Set { uint64_t off; uint32_t bits; uint32_t size; };
    std::vector<Set> sets;         // [fefw] config_set: quality fields written into every config
    bool depth_pass = false;       // res_keep_depth_pass
    bool refused = false;          // our renderer is off for good: all is as with the game's own. Main thread, and under mu for apply
    DynamicScale dyn;              // [nvn] dynres: the share of the configured render size in force
    std::atomic<bool> logged{false};
    // Changes while the game runs (res_live_apply): the configs as the game built them, so "the config's own" can come back, and a lock,
    // shared with the Console preview, which reads the saved profiles from the menu.
    std::mutex mu;
    bool have_orig = false;
    uint8_t orig[kConfigCount][kConfigBytes] = {};
    bool quality_written = false;  // the fields past the sizes were rewritten at least once
    bool nudge = false;            // the render height two rows short: makes the game rebuild its targets when the size did not change
    std::atomic<int> nudge_frames{0};
    // [nvn] dynres_host: the render size is cut a little under the output (set at start with [nvn] dynres on, or when the menu turns it
    // on); dynres_wait: turned on from the menu, dynamic resolution starts once the game renders at the cut size (res_frame)
    bool host_requested = false;   // saved preference, including a later live switch
    std::atomic<bool> host_cut{false};
    int dynres_wait = 0;           // main thread only
    ResolutionChanges changes;
};

// Scaling translated targets cannot resize Native's scene. Keep the game rebuild path for the entire session,
// including Game and split views, so switching views never needs a different set of targets.
bool host_wanted(bool native) {
    return config_get_bool("nvn", "dynres_host", true) && !native;
}

Res& rs() {
    static Res r;
    return r;
}

// ---- the render-target pool's allocator ------------------------------------------------------------------------------------------
constexpr uint64_t kRtPoolSize = 0x3f000000;   // main 0x646f88
constexpr int kPoolCpuNoAccess = 0x1;           // NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS
constexpr uint64_t kAllocatorAt = 0x108;        // in the pool object: the NumberLineAllocator ...
constexpr uint64_t kNvnPoolAt = 0x8;            // ... and the NVNmemoryPool it places into
constexpr uint64_t kUnit = 256;                 // the allocator's unit (0x5d8c0: size + 255 >> 8, the alignment >> 8)
constexpr int64_t kOverflowStart = (1ll << 30) / kUnit;   // the room past the pool starts at 1 GiB (16 MiB past the pool's end)
constexpr int64_t kOverflowMaxMb = 3072;        // up to 4 GiB of offsets in all
// The UI's talk-portrait capture pool (issue #313): the third pool the UI's graphics memory (made by 0xca0ae0 on HeapUiSys) makes, 64 MiB,
// flags 0xa1, of the same pool class (a NumberLineAllocator at +0x108 in 256-byte units). Each talk portrait's capture puts 4 textures in it
// (2 full, 2 half size, RGBA8) and big layout textures share it. [fefw] portrait_full widened the capture to the whole ultrawide margin, and
// at 32:9 a large portrait's 33 MiB capture found no room (offset -1) and was drawn wrong. It now widens by the portrait's own art (at most
// about 29 MiB), and the pool gets a room past its end as a safety net ([fefw] portrait_pool_overflow_mb): what fits stays where the game
// puts it.
constexpr uint64_t kPortraitPoolSize = 0x4000000;
constexpr int64_t kPortraitOverflowMaxMb = 1024;

// An SDK function the hooks below stand in front of. Its address is looked up at the first call: the modules are not loaded at install.
struct SdkFn {
    const char* sym;
    std::atomic<uint64_t> addr{0};
};
SdkFn g_add_range{"_ZN2nn3mem19NumberLineAllocator8AddRangeEii"};          // (this, int first, int count)
SdkFn g_alloc3{"_ZN2nn3mem19NumberLineAllocator8AllocateEPiii"};           // bool (this, int* out, int count, int align)
SdkFn g_alloc2{"_ZN2nn3mem19NumberLineAllocator8AllocateEPii"};            // bool (this, int* out, int count)
SdkFn g_free{"_ZN2nn3mem19NumberLineAllocator4FreeEi"};                    // (this, int first)
SdkFn g_finalize{"_ZN2nn3mem19NumberLineAllocator8FinalizeEv"};            // (this)

void call_sdk(::Ctx* c, SdkFn& f) {
    uint64_t a = f.addr.load(std::memory_order_acquire);
    if (!a) {
        a = module_find_symbol(f.sym);
        if (!a || hle_is_thunk(a)) trap("nn::mem::NumberLineAllocator: the SDK's own function is not found", a);
        f.addr.store(a, std::memory_order_release);
    }
    const uint64_t lr = c->x[30], fn = c->fn;
    dispatch_call(c, a);
    c->x[30] = lr;
    c->fn = fn;
}

// The room past one render-target pool, in the allocator's units: what the pool's allocator cannot place goes here (first fit).
struct Room {
    int64_t size = 0;                  // units
    int placed = 0;                    // allocations placed past the pool so far (logs)
    const char* name = "";             // for the logs
    std::map<int64_t, int64_t> free;   // start -> length
    std::map<int64_t, int64_t> used;   // start -> length
    int64_t in_use = 0;
};

struct RtPool {
    bool installed = false;
    int64_t room_units = 0;            // [fefw] rt_pool_overflow_mb in units (0: off)
    int64_t portrait_units = 0;        // [fefw] portrait_pool_overflow_mb in units (0: off)
    std::atomic<bool> portrait_extended{false};
    std::atomic<bool> extended{false};
    std::mutex mu;
    std::map<uint64_t, Room> rooms;    // the pool's NumberLineAllocator (guest address) -> its room
};

RtPool& rp() {
    static RtPool p;
    return p;
}

int64_t room_take(Room& r, int64_t count, int64_t align) {
    for (auto it = r.free.begin(); it != r.free.end(); ++it) {
        const int64_t at = (it->first + align - 1) / align * align, end = it->first + it->second;
        if (at + count > end) continue;
        const int64_t s0 = it->first;
        r.free.erase(it);
        if (at > s0) r.free.emplace(s0, at - s0);
        if (at + count < end) r.free.emplace(at + count, end - (at + count));
        r.used.emplace(at, count);
        r.in_use += count;
        return at;
    }
    return -1;
}

bool room_give(Room& r, int64_t at) {
    auto u = r.used.find(at);
    if (u == r.used.end()) return false;
    int64_t s0 = at, len = u->second;
    r.in_use -= len;
    r.used.erase(u);
    auto next = r.free.lower_bound(s0);
    if (next != r.free.end() && next->first == s0 + len) { len += next->second; next = r.free.erase(next); }
    if (next != r.free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == s0) { s0 = prev->first; len += prev->second; r.free.erase(prev); }
    }
    r.free.emplace(s0, len);
    return true;
}

// AddRange(int first, int count): the SDK's. The render-target pool's allocator (the whole pool as its range, and the NVNmemoryPool 0x100
// bytes before it a live pool of that size the CPU cannot access) also gets a room past the pool.
void nla_add_range(::Ctx* c) {
    RtPool& p = rp();
    const uint64_t self = c->x[0];
    const int32_t first = static_cast<int32_t>(c->x[1]), count = static_cast<int32_t>(c->x[2]);
    call_sdk(c, g_add_range);
    if (first != 0 || count <= 0 || self < kAllocatorAt) return;
    const uint64_t want = static_cast<uint64_t>(count) * kUnit;
    const bool rt = want == kRtPoolSize && p.room_units, portrait = want == kPortraitPoolSize && p.portrait_units;
    if (!rt && !portrait) return;
    const uint64_t guest_pool = self - kAllocatorAt + kNvnPoolAt;
    uint64_t size = 0;
    int flags = 0;
    const bool ok = mem::is_mapped(guest_pool, 16) && nvn::memory_pool_info(reinterpret_cast<const void*>(guest_pool), &size, &flags) && size == want &&
                    (flags & kPoolCpuNoAccess);
    if (portrait) {   // a 64 MiB allocator that is not a pool's the CPU cannot access (another use of the class) is left alone, quietly
        if (!ok) return;
        {
            std::lock_guard<std::mutex> lk(p.mu);
            Room& r = p.rooms[self];
            r = Room();
            r.size = p.portrait_units;
            r.name = "portrait pool";
            r.free.emplace(kOverflowStart, p.portrait_units);
        }
        if (!p.portrait_extended.exchange(true))
            NXLOG_I(kTag, "portrait pool (64 MiB, flags 0x%x): what its allocator cannot place goes to offsets %llu to %llu MiB, with GPU memory of its own "
                          "([fefw] portrait_pool_overflow_mb = %lld)",
                    static_cast<unsigned>(flags), static_cast<unsigned long long>(kOverflowStart * kUnit >> 20),
                    static_cast<unsigned long long>((kOverflowStart + p.portrait_units) * kUnit >> 20), static_cast<long long>(p.portrait_units * kUnit >> 20));
        return;
    }
    if (!ok) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            NXLOG_W(kTag, "an allocator over 0x%llx bytes is not the render-target pool's (pool 0x%llx, size 0x%llx, flags 0x%x): no room past it",
                    static_cast<unsigned long long>(kRtPoolSize), static_cast<unsigned long long>(guest_pool), static_cast<unsigned long long>(size),
                    static_cast<unsigned>(flags));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(p.mu);
        Room& r = p.rooms[self];
        r = Room();
        r.size = p.room_units;
        r.name = "render-target pool";
        r.free.emplace(kOverflowStart, p.room_units);
    }
    if (!p.extended.exchange(true))
        NXLOG_I(kTag, "render-target pool (%llu MiB, flags 0x%x): what its allocator cannot place goes to offsets %llu to %llu MiB, with GPU memory of its "
                      "own ([fefw] rt_pool_overflow_mb = %lld)",
                static_cast<unsigned long long>(kRtPoolSize >> 20), static_cast<unsigned>(flags), static_cast<unsigned long long>(kOverflowStart * kUnit >> 20),
                static_cast<unsigned long long>((kOverflowStart + p.room_units) * kUnit >> 20), static_cast<long long>(p.room_units * kUnit >> 20));
}

// Allocate(int* out, int count[, int align]): the SDK's. When it finds no room in the render-target pool, the room past the pool answers.
void nla_allocate(::Ctx* c, SdkFn& f, bool aligned) {
    RtPool& p = rp();
    const uint64_t self = c->x[0], out = c->x[1];
    const int64_t count = static_cast<int32_t>(c->x[2]), align = aligned ? std::max<int64_t>(1, static_cast<int32_t>(c->x[3])) : 1;
    call_sdk(c, f);
    if ((c->x[0] & 1) || count <= 0 || !out) return;
    std::lock_guard<std::mutex> lk(p.mu);
    auto it = p.rooms.find(self);
    if (it == p.rooms.end()) return;
    const int64_t at = room_take(it->second, count, align);
    if (at < 0 || !mem::is_mapped(out, 4)) {
        if (at >= 0) room_give(it->second, at);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 2)
            NXLOG_W(kTag, "%s: %lld KiB do not fit in the pool or the room past it (%lld of %lld MiB in use): the game's allocator fails, "
                          "as it did before",
                    it->second.name, static_cast<long long>(count * kUnit >> 10), static_cast<long long>(it->second.in_use * kUnit >> 20),
                    static_cast<long long>(it->second.size * kUnit >> 20));
        return;
    }
    const int32_t v = static_cast<int32_t>(at);
    std::memcpy(reinterpret_cast<void*>(out), &v, 4);
    c->x[0] = 1;
    if (it->second.placed++ < 24)
        NXLOG_I(kTag, "%s full: %lld KiB placed past it at offset 0x%llx (%lld MiB past the pool in use)", it->second.name, static_cast<long long>(count * kUnit >> 10),
                static_cast<unsigned long long>(at * kUnit), static_cast<long long>(it->second.in_use * kUnit >> 20));
}
void nla_allocate3(::Ctx* c) { nla_allocate(c, g_alloc3, true); }
void nla_allocate2(::Ctx* c) { nla_allocate(c, g_alloc2, false); }

// Free(int first): a place in the room goes back to it; the rest to the SDK's.
void nla_free(::Ctx* c) {
    RtPool& p = rp();
    const uint64_t self = c->x[0];
    const int64_t at = static_cast<int32_t>(c->x[1]);
    if (at >= kOverflowStart) {
        std::lock_guard<std::mutex> lk(p.mu);
        auto it = p.rooms.find(self);
        if (it != p.rooms.end() && room_give(it->second, at)) return;
    }
    call_sdk(c, g_free);
}

void nla_finalize(::Ctx* c) {
    RtPool& p = rp();
    {
        std::lock_guard<std::mutex> lk(p.mu);
        p.rooms.erase(c->x[0]);
    }
    call_sdk(c, g_finalize);
}

void rt_pool_install() {
    RtPool& p = rp();
    if (p.installed) return;
    p.installed = true;
    const int64_t mb = std::clamp<int64_t>(config_get_int("fefw", "rt_pool_overflow_mb", kOverflowMaxMb), 0, kOverflowMaxMb);
    // [fefw] portrait_pool_overflow_mb = 256 (0 = off): the room past the talk-portrait capture pool (above)
    const int64_t pmb = std::clamp<int64_t>(config_get_int("fefw", "portrait_pool_overflow_mb", 256), 0, kPortraitOverflowMaxMb);
    if (mb <= 0) NXLOG_I(kTag, "render-target pool: no room past it ([fefw] rt_pool_overflow_mb = 0)");
    if (pmb <= 0) NXLOG_I(kTag, "portrait pool: no room past it ([fefw] portrait_pool_overflow_mb = 0)");
    if (mb <= 0 && pmb <= 0) return;
    p.room_units = (mb << 20) / static_cast<int64_t>(kUnit);
    p.portrait_units = (pmb << 20) / static_cast<int64_t>(kUnit);
    const std::pair<SdkFn*, HleFn> hooks[] = {{&g_add_range, nla_add_range}, {&g_alloc3, nla_allocate3}, {&g_alloc2, nla_allocate2},
                                              {&g_free, nla_free}, {&g_finalize, nla_finalize}};
    for (const auto& h : hooks) {
        hle_register(h.first->sym, h.second);
        module_override_symbol(h.first->sym);
    }
}

bool parse_wxh(const std::string& v, int* w, int* h) {
    int a = 0, b = 0;
    if (std::sscanf(v.c_str(), "%dx%d", &a, &b) != 2 || a < 64 || b < 64) return false;
    *w = a;
    *h = b;
    return true;
}

// The window's client size at start, fitted to 16:9; with [fefw] ultrawide a wider window is taken as it is (ObeliskChamber_wide.cpp).
void window_output(int* w, int* h, bool wide) {
    int pw = 0, ph = 0;
    platform::pixel_size(&pw, &ph);
    if (pw <= 0 || ph <= 0) return;
    if (wide && wide_aspect(pw, ph)) {
        *w = pw & ~1;
        *h = ph & ~1;
        return;
    }
    int fw = std::min(pw, ph * 16 / 9);
    int fh = fw * 9 / 16;
    *w = fw & ~1;
    *h = fh & ~1;
}

// The size of the display the window is on, fitted the same way. Cut to multiples of 4, so half of it is even on every display (the SSAO
// pass works on 2x2 blocks). Unknown display: left alone (the console's size).
void screen_output(int* w, int* h, bool wide, bool log) {
    int pw = 0, ph = 0;
    if (!platform::desktop_pixel_size(&pw, &ph) || pw <= 0 || ph <= 0) {
        if (log) NXLOG_W(kTag, "[fefw] output = screen: the display's size is not known: console");
        return;
    }
    if (!(wide && wide_aspect(pw, ph))) {
        const int fw = std::min(pw, ph * 16 / 9);
        pw = fw;
        ph = fw * 9 / 16;
    }
    *w = pw & ~3;
    *h = ph & ~3;
}

// The options that can change while the game runs (res_live_apply): render size, shadow-map size and quality.
void read_live_options(Res& r) {
    double ratio = config_get_double("fefw", "render_ratio", 0.0);
    for (const double f : {1.0 / 3.0, 2.0 / 3.0})   // 0.33 / 0.67 mean thirds (1440p -> 1706x960, as the console's config 2)
        if (std::fabs(ratio - f) < 0.006) ratio = f;
    r.handheld_ratio = render_ratio_is_handheld(config_get_str("fefw", "render_ratio", "0"));
    r.ratio = !r.handheld_ratio && ratio > 0 ? std::clamp(ratio, 0.25, 1.0) : 0;
    r.render_w = r.render_h = 0;
    parse_wxh(config_get_str("fefw", "render", ""), &r.render_w, &r.render_h);
    const int64_t sh = config_get_int("fefw", "shadow_size", 0);
    r.shadow = sh > 0 ? static_cast<int>(std::clamp<int64_t>(sh, 512, 8192)) : 0;
    const std::string q = config_get_str("fefw", "quality", "console");
    r.docked_quality = q == "docked";
    r.handheld_quality = q == "handheld";
}

void read_output(Res& r, bool wide, bool log) {
    std::string o = config_get_str("fefw", "output", "console");
    for (char& ch : o) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (o == "720p") r.out_w = 1280, r.out_h = 720;
    else if (o == "1080p") r.out_w = 1920, r.out_h = 1080;
    else if (o == "1440p") r.out_w = 2560, r.out_h = 1440;
    else if (o == "2160p" || o == "4k") r.out_w = 3840, r.out_h = 2160;
    else if (o == "window") window_output(&r.out_w, &r.out_h, wide);
    else if (o == "screen") screen_output(&r.out_w, &r.out_h, wide, log);
    else if (o != "console" && !o.empty() && !parse_wxh(o, &r.out_w, &r.out_h) && log) NXLOG_W(kTag, "[fefw] output = %s is not known: console", o.c_str());
    if (wide && r.out_w > 0 && wide_aspect(r.out_w, r.out_h)) {
        // [fefw] ultrawide: the shape is kept within the 3840x2160 window textures (5120x1440 -> 3840x1080; the window scales it up)
        const double s = std::min({1.0, static_cast<double>(kMaxW) / r.out_w, static_cast<double>(kMaxH) / r.out_h});
        if (s < 1.0) {
            const int w0 = r.out_w, h0 = r.out_h;
            r.out_w = 2 * static_cast<int>(std::lround(w0 * s / 2));
            r.out_h = 2 * static_cast<int>(std::lround(h0 * s / 2));
            if (log) NXLOG_W(kTag, "[fefw] output %dx%d is above the game's %dx%d window textures: %dx%d, the same shape", w0, h0, kMaxW, kMaxH, r.out_w, r.out_h);
        }
    } else if (wide && r.out_w > 0 && static_cast<double>(r.out_w) * 9.0 * 1.01 < static_cast<double>(r.out_h) * 16.0) {
        // narrower than 16:9 (16:10, 4:3): the game's 16:9 picture inside it, letterboxed by the window
        const int h0 = r.out_h;
        r.out_h = (r.out_w * 9 / 16) & ~1;
        if (log) NXLOG_I(kTag, "[fefw] output %dx%d is narrower than 16:9: %dx%d, letterboxed ([fefw] ultrawide = auto)", r.out_w, h0, r.out_w, r.out_h);
    }
    if (r.out_w > kMaxW || r.out_h > kMaxH) {
        if (log) NXLOG_W(kTag, "[fefw] output %dx%d is above the game's 3840x2160 window textures: 3840x2160", r.out_w, r.out_h);
        r.out_w = std::min(r.out_w, kMaxW);
        r.out_h = std::min(r.out_h, kMaxH);
    }
}

void read_options(Res& r) {
    read_output(r, wide_mode() != "off", true);
    read_live_options(r);
    // [fefw] config_set = 0x3c=f0.5, 0x38=b0, 0x78=i2 : a float, byte or 32-bit integer at an offset of every render config (0x10..0x7f;
    // the offsets and the game's values are in the "render config N quality fields" log lines). An experiment key.
    {
        const std::string spec = config_get_str("fefw", "config_set", "");
        size_t at = 0;
        while (at < spec.size()) {
            size_t end = spec.find(',', at);
            if (end == std::string::npos) end = spec.size();
            std::string item = spec.substr(at, end - at);
            at = end + 1;
            item.erase(std::remove(item.begin(), item.end(), ' '), item.end());
            const size_t eq = item.find('=');
            if (eq == std::string::npos || eq + 2 > item.size()) continue;
            Res::Set q{std::strtoull(item.substr(0, eq).c_str(), nullptr, 0), 0, 4};
            const char kind = item[eq + 1];
            const std::string val = item.substr(eq + 2);
            if (kind == 'f') { const float f = std::strtof(val.c_str(), nullptr); std::memcpy(&q.bits, &f, 4); }
            else if (kind == 'b') { q.bits = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 0)) & 0xff; q.size = 1; }
            else if (kind == 'i') q.bits = static_cast<uint32_t>(std::strtol(val.c_str(), nullptr, 0));
            else { NXLOG_W(kTag, "[fefw] config_set: '%s' is not offset=f<float>, b<byte> or i<int>", item.c_str()); continue; }
            r.sets.push_back(q);
            NXLOG_I(kTag, "[fefw] config_set: offset 0x%llx = %s (%u bytes) in every render config", static_cast<unsigned long long>(q.off), item.c_str() + eq + 1, q.size);
        }
    }
}

bool any_option(const Res& r) { return r.out_w > 0 || r.ratio > 0 || r.handheld_ratio || r.render_w > 0 || r.shadow > 0 || r.docked_quality || r.handheld_quality || !r.sets.empty(); }

uint64_t config_data(const Res& r, int i) {
    uint64_t p = 0;
    const uint64_t slot = r.base + kConfigs + 16ull * i;
    if (!mem::is_mapped(slot, 8)) return 0;
    std::memcpy(&p, reinterpret_cast<const void*>(slot), 8);
    return p && mem::is_mapped(p, kConfigBytes) ? p : 0;
}

// The menu uses the same sizes as the game. Only the first real config publishes the compensation for host scaling.
RenderSize render_size(const Res& r, const int32_t* v, bool extended, bool first, bool primary) {
    int32_t ow = r.out_w > 0 ? r.out_w : v[0], oh = r.out_h > 0 ? r.out_h : v[1];
    int32_t rw = v[2], rh = v[3];
    const double ratio = r.handheld_ratio ? handheld_render_ratio(oh) : r.ratio;
    if (r.render_w > 0) rw = r.render_w, rh = r.render_h;
    else if (ratio > 0)   // even sizes: the SSAO pass works on 2x2 blocks
        rw = 2 * static_cast<int32_t>(std::lround(ow * ratio / 2)), rh = 2 * static_cast<int32_t>(std::lround(oh * ratio / 2));
    else if (r.out_w > 0) rw = (ow + 1) / 2, rh = (oh + 1) / 2;
    rw = std::clamp(rw, 64, ow);
    rh = std::clamp(rh, 64, oh);
    // The game's render targets live in one 0x3f000000-byte memory pool. Above 1440p output it holds a render of at
    // most half the output per side: 3840x2160 from 2560x1440 runs out and the game's allocator gives the HUD and post targets
    // offset -1 (a black picture). 2560x1440 at full size fits. With room past the pool (rt_pool_install) the rest goes there.
    const bool capped = !extended && static_cast<int64_t>(ow) * oh > 2560 * 1440 && (rw > (ow + 1) / 2 || rh > (oh + 1) / 2);
    if (capped) {
        if (first)
            NXLOG_W(kTag, "render %dx%d for output %dx%d does not fit the game's render-target pool: %dx%d", rw, rh, ow, oh, (ow + 1) / 2,
                    (oh + 1) / 2);
        rw = (ow + 1) / 2;
        rh = (oh + 1) / 2;
    }
    if (const float dyn = r.dyn.current(); dyn < 1.0f) {
        rw = std::max(64, 2 * static_cast<int32_t>(std::lround(rw * static_cast<double>(dyn) / 2)));
        rh = std::max(64, 2 * static_cast<int32_t>(std::lround(rh * static_cast<double>(dyn) / 2)));
    }
    // [nvn] dynres_host: at the output size the game draws into its scene depth and G-buffer again after the upscaler, so the host could
    // not scale them; a little under it the game keeps its own output-size targets (inside DLSS's DLAA range).
    const bool host_dyn = r.host_cut.load(std::memory_order_relaxed);
    if (host_dyn && primary) nxrt::gfx::tuning().dynres_host_comp.store(1.0f, std::memory_order_relaxed);   // set again below when nudged
    if (host_dyn && r.out_w > 0 && rw == ow && rh == oh) {   // [nvn] dynres needs [fefw] output
        // 8 pixels under on each side keeps the sizes multiples of 8 when the output's are: the game's half- and quarter-size passes
        // need whole blocks (3840x2160 -> 3832x2152; 1/120, 3808x2142, gave an odd half height). Under 1080 lines 8 is more than
        // DLSS's DLAA range allows (about 1%): there the cut is the largest even number of pixels within 1/120 (720p: 6).
        const int32_t cut = oh >= 1080 ? 8 : std::max(2, (oh / 120) & ~1);
        rw -= cut, rh -= cut;
        if (primary)   // scales under 1 are of the output (the larger ratio: half scale stays at least half the output on both sides)
            nxrt::gfx::tuning().dynres_host_comp.store(std::max(static_cast<float>(ow) / static_cast<float>(rw), static_cast<float>(oh) / static_cast<float>(rh)),
                                                       std::memory_order_relaxed);
        if (first && primary) NXLOG_I(kTag, "[dynres] host: render %dx%d, a little under the output %dx%d (the scene's targets must differ from the output's)", rw, rh, ow, oh);
    }
    if (r.nudge && rh >= 128) rh -= 2;
    return {ow, oh, rw, rh, capped, !own::same_shape(rw, rh, ow, oh), host_dyn};
}

// Rewrites the six configs from the game's own values (idempotent: every call with the same options gives the same values).
void apply(Res& r) {
    std::lock_guard<std::mutex> lk(r.mu);
    uint64_t cfg[kConfigCount];
    for (int i = 0; i < kConfigCount; ++i)
        if (!(cfg[i] = config_data(r, i))) return;   // not built yet
    const bool first = !r.logged.exchange(true), depth_pass = r.depth_pass && !r.refused;
    if (!r.have_orig) {
        for (int i = 0; i < kConfigCount; ++i) std::memcpy(r.orig[i], reinterpret_cast<const void*>(cfg[i]), kConfigBytes);
        r.have_orig = true;
    }
    if (r.docked_quality || r.handheld_quality || !r.sets.empty() || r.shadow > 0) r.quality_written = true;
    if (first) {   // the game's own quality fields, before anything is copied or set: what the handheld configs reduce
        for (int i = 0; i < kConfigCount; ++i) {
            std::string line;
            for (uint64_t off = kShadow; off < kConfigBytes; off += 4) {
                uint32_t w = 0;
                float f = 0;
                std::memcpy(&w, reinterpret_cast<const void*>(cfg[i] + off), 4);
                std::memcpy(&f, &w, 4);
                char b[48];
                if (w == 0) snprintf(b, sizeof b, " %02x:0", static_cast<unsigned>(off));
                else if (std::isfinite(f) && std::fabs(f) > 1e-4f && std::fabs(f) < 1e7f) snprintf(b, sizeof b, " %02x:%g", static_cast<unsigned>(off), static_cast<double>(f));
                else snprintf(b, sizeof b, " %02x:#%x", static_cast<unsigned>(off), w);
                line += b;
            }
            NXLOG_I(kTag, "render config %d quality fields (offset:value, #hex = an integer or bytes):%s", i, line.c_str());
        }
    }
    for (int i = 0; i < kConfigCount; ++i) {
        int32_t v[5];
        std::memcpy(v, r.orig[i], sizeof v);
        if (r.quality_written) {   // the game's own fields first: an option that went back to "the config's own" leaves nothing behind
            uint8_t fields[kConfigBytes - kShadow];
            std::memcpy(fields, r.orig[r.docked_quality ? 0 : r.handheld_quality ? kHandheldConfig : i] + kShadow, sizeof fields);
            if (depth_pass) fields[kDepthPass - kShadow] = 1;   // the game may read it at any time: never off in between
            std::memcpy(reinterpret_cast<void*>(cfg[i] + kShadow), fields, sizeof fields);
        }
        for (const Res::Set& q : r.sets) {   // [fefw] config_set
            if (q.off < kShadow || q.off + q.size > kConfigBytes) continue;
            std::memcpy(reinterpret_cast<void*>(cfg[i] + q.off), &q.bits, q.size);
        }
        if (depth_pass) {
            if (first && !r.orig[i][kDepthPass]) NXLOG_I(kTag, "render config %d leaves out the early depth pass: it is kept, our renderer reads the scene there", i);
            *reinterpret_cast<uint8_t*>(cfg[i] + kDepthPass) = 1;
        }
        const RenderSize size = render_size(r, v, rp().extended.load(), first, i == 0);
        const int ow = size.output_w, oh = size.output_h, rw = size.render_w, rh = size.render_h;
        if (first && i == 0 && r.render_w > 0 && own::enabled() && size.mismatch)
            NXLOG_W(kTag, "[fefw] render = %dx%d has another shape than the output %dx%d: our renderer cannot draw in it, and the game's picture is shown. %dx%d has the same shape", rw, rh, ow, oh,
                    2 * static_cast<int32_t>(std::lround(static_cast<double>(ow) * rh / oh / 2)), rh);
        const int32_t sizes[4] = {ow, oh, rw, rh};
        std::memcpy(reinterpret_cast<void*>(cfg[i]), sizes, sizeof sizes);
        if (r.shadow > 0) std::memcpy(reinterpret_cast<void*>(cfg[i] + kShadow), &r.shadow, 4);
        int32_t shadow = 0;
        std::memcpy(&shadow, reinterpret_cast<const void*>(cfg[i] + kShadow), 4);
        if (first)
            NXLOG_I(kTag, "render config %d: output %dx%d from %dx%d, shadow %d (was %dx%d from %dx%d, shadow %d)%s", i, ow, oh, rw, rh, shadow, v[0],
                    v[1], v[2], v[3], v[4], r.docked_quality && i != 0 ? ", config 0's quality" : r.handheld_quality && i != kHandheldConfig ? ", the handheld config's quality" : "");
    }
}

// The game reads and clears its settings flag in separate calls. Request the rebuild on the main thread
// outside that interval. Coalesce steps while it is busy, including a return to full size when switched off.
void dynres_apply(float scale) { rs().dyn.request(std::clamp(scale, 0.25f, 1.0f)); }

void apply_step(Res& r, float scale) {
    uint64_t got = 0, gfx = 0;
    int32_t cur[2] = {0, 0};
    if (mem::is_mapped(r.base + kGraphicsGot, 8)) std::memcpy(&got, reinterpret_cast<const void*>(r.base + kGraphicsGot), 8);
    if (got && mem::is_mapped(got, 8)) std::memcpy(&gfx, reinterpret_cast<const void*>(got), 8);
    if (gfx && mem::is_mapped(gfx + kCurRender, 8)) std::memcpy(cur, reinterpret_cast<const void*>(gfx + kCurRender), 8);
    apply(r);
    uint64_t c0 = config_data(r, 0);
    int32_t want[4] = {0, 0, 0, 0};
    if (c0) std::memcpy(want, reinterpret_cast<const void*>(c0), sizeof want);
    if (!mem::is_mapped(r.base + kSettingsChanged, 1)) {
        NXLOG_W(kTag, "[dynres] the game's settings-changed byte is not mapped: the render size stays");
        return;
    }
    *reinterpret_cast<volatile uint8_t*>(r.base + kSettingsChanged) = 1;
    NXLOG_I(kTag, "[dynres] asked the game for %dx%d (x%.2f) of output %dx%d; it rendered %dx%d", want[2], want[3], static_cast<double>(scale), want[0], want[1],
            cur[0], cur[1]);
}

bool ask_rebuild(Res& r) {
    if (!mem::is_mapped(r.base + kSettingsChanged, 1)) return false;
    *reinterpret_cast<volatile uint8_t*>(r.base + kSettingsChanged) = 1;
    return true;
}

// nn::oe::GetCurrentGraphicsScale(): the SDK's own answer, after the configs are rewritten.
void get_current_graphics_scale(::Ctx* c) {
    Res& r = rs();
    apply(r);
    if (!r.sdk_fn) {
        const int64_t v = config_get_int("am", "graphics_scale", 10);
        c->x[0] = v == 20 ? 1 : v == 30 ? 2 : 0;
        return;
    }
    const uint64_t lr = c->x[30], fn = c->fn;
    dispatch_call(c, r.sdk_fn);
    c->x[30] = lr;
    c->fn = fn;
}

// The game asks for its scale after it has built the configs and before it reads them: they are rewritten then.
void answer_scale(Res& r) {
    if (r.sdk_fn) return;
    r.sdk_fn = module_find_symbol(kGetScale);
    hle_register(kGetScale, get_current_graphics_scale);
    module_override_symbol(kGetScale);
}

}  // namespace

bool res_host_scaling() { return rs().host_requested && (!own::enabled() || own::refused_for_good()); }
bool res_rebuild_steps() { return rs().base && rs().out_w > 0 && !res_host_scaling(); }

bool res_rt_pool_extended() { return rp().extended.load(); }

// The graphics object keeps the output directly after the current render size. Accept only a size
// from the game's original profiles. Until a profile is active, use the largest Console output.
static void console_profile(int32_t* profile) {
    profile[0] = 2560;
    profile[1] = 1440;
    Res& live = rs();
    std::lock_guard<std::mutex> lk(live.mu);
    if (live.out_w || !live.have_orig) return;
    uint64_t got = 0, gfx = 0;
    if (mem::is_mapped(live.base + kGraphicsGot, 8)) std::memcpy(&got, reinterpret_cast<const void*>(live.base + kGraphicsGot), 8);
    if (got && mem::is_mapped(got, 8)) std::memcpy(&gfx, reinterpret_cast<const void*>(got), 8);
    int32_t out[2] = {};
    const uint64_t address = gfx + kCurRender + sizeof out;
    if (!gfx || !mem::is_mapped(address, sizeof out)) return;
    std::memcpy(out, reinterpret_cast<const void*>(address), sizeof out);
    if (out[0] < 64 || out[1] < 64) return;
    for (const auto& saved : live.orig) {
        if (std::memcmp(saved, out, sizeof out)) continue;
        std::memcpy(profile, out, sizeof out);
        return;
    }
}

RenderSize res_preview(bool extended) {
    Res r;
    std::string wide = config_get_str("fefw", "ultrawide", "auto");
    for (char& ch : wide) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    read_output(r, wide != "off" && wide != "false" && wide != "no" && wide != "0", false);
    read_live_options(r);
    if (r.out_w < 64 || r.out_h < 64) {
        if (!r.render_w) return {};
        int32_t profile[4] = {};
        console_profile(profile);
        auto fixed = render_size(r, profile, extended, false, false);
        fixed.output_w = fixed.output_h = 0;   // the game chooses its profile again at startup
        return fixed;
    }
    const bool native = config_get_bool("gfx", "own_renderer", false) && !own::refused_for_good();
    r.host_cut.store(config_get_bool("nvn", "dynres", false) && host_wanted(native));
    const int32_t original[4] = {};
    return render_size(r, original, extended, false, false);
}

void res_live_apply(bool force) {
    if (rs().base) rs().changes.request(force);
}

bool res_dynres_live(bool on) {
    Res& r = rs();
    if (on && r.out_w <= 0) {
        NXLOG_W(kTag, "[live] dynamic resolution needs an Output Size other than the console's: off until one is set and the game restarted");
        return false;
    }
    if (r.base) r.changes.toggle(on);
    return true;
}

// The menu changed [fefw] render_ratio, shadow_size or quality (main thread): the configs are rewritten and the game is asked to pick its
// config again, as dynres does. The game only rebuilds when the render size changed, so for shadows and quality (`force`) the height goes two
// rows short now and back a few frames later (res_frame): two rebuilds, each a short hitch.
static void apply_menu(Res& r, bool force) {
    {
        std::lock_guard<std::mutex> lk(r.mu);
        read_live_options(r);
        r.nudge = force;
    }
    apply(r);
    uint64_t c0 = config_data(r, 0);
    int32_t want[5] = {};
    if (c0) std::memcpy(want, reinterpret_cast<const void*>(c0), sizeof want);
    const bool asked = c0 && ask_rebuild(r);
    if (force) r.nudge_frames.store(asked ? 6 : 0);
    if (!asked) {
        std::lock_guard<std::mutex> lk(r.mu);
        r.nudge = false;
    }
    NXLOG_I(kTag, "[live] render %dx%d of output %dx%d, shadow %d, %s quality%s%s", want[2], want[3], want[0], want[1], want[4],
            r.docked_quality ? "docked" : r.handheld_quality ? "handheld" : "console", force ? " (a rebuild forced: the height is two rows short for a few frames)" : "",
            asked ? "" : ": the game's render configs are not there yet, nothing changed");
}

bool render_size_landed(Res& r);
static void apply_toggle(Res& r, bool on);

// Our renderer's start can be refused after the game has begun (no such feature, the driver refuses a shader). From then on nothing of what was set for it
// may stay: the early depth pass is what the game's configs say, and dynamic resolution runs as it does with the game's renderer. A renderer that only waits
// for memory comes back, so for that nothing changes.
static void follow_refusal(Res& r) {
    const bool refused = own::refused_for_good();
    if (refused == r.refused) return;
    {
        std::lock_guard<std::mutex> lk(r.mu);
        r.refused = refused;
        r.quality_written |= r.depth_pass;   // the configs' own value comes back
    }
    if (r.depth_pass) apply(r);
    if (!refused || !r.host_requested || r.out_w <= 0 || !config_get_bool("nvn", "dynres", false)) return;
    apply_toggle(r, false);
    r.changes.toggle(true);                  // in the next frame, the way that fits now
    NXLOG_I(kTag, "[dynres] our renderer is off: dynamic resolution starts anew, the way it works with the game's");
}
void res_frame() {
    Res& r = rs();
    if (r.dyn.begin_frame()) apply_step(r, r.dyn.current());
    // [test] dynres_toggle_s: dynamic resolution switched on and off every N seconds through the menu's own path (testing the live switch)
    static const int64_t toggle_s = config_get_int("test", "dynres_toggle_s", 0);
    if (toggle_s > 0) {
        static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(toggle_s);
        if (std::chrono::steady_clock::now() >= next) {
            next += std::chrono::seconds(toggle_s);
            const bool on = !config_get_bool("nvn", "dynres", false);
            config_set("nvn", "dynres", on ? "1" : "0");
            NXLOG_I(kTag, "[test] dynres_toggle_s: dynamic resolution %s", on ? "on" : "off");
            res_dynres_live(on);
        }
    }
    const auto edit = r.changes.take_edit();
    if (edit != ResolutionChanges::None) apply_menu(r, edit == ResolutionChanges::Force);
    if (const int toggle = r.changes.take_toggle(); toggle >= 0) apply_toggle(r, toggle != 0);
    follow_refusal(r);
    if (const int w = r.dynres_wait; w > 0) {
        if (render_size_landed(r)) {
            r.dynres_wait = 0;
            nxrt::nvn::backend_dynres_on(true);   // first: the render thread takes both over together
            nxrt::nvn::backend_dynres_enable(&dynres_apply, true);
            NXLOG_I(kTag, "[live] dynamic resolution on: the game renders at the cut size (after %d frames)", w);
        } else if (++r.dynres_wait % 600 == 0) {
            apply(r);
            const bool asked = ask_rebuild(r);
            NXLOG_W(kTag, "[live] dynamic resolution still waits for the game to render at the cut size (%d frames): %s", r.dynres_wait,
                    asked ? "the rebuild asked again" : "the game's render configs are not there yet");
        }
    }
    if (r.nudge_frames.load(std::memory_order_relaxed) <= 0 || r.nudge_frames.fetch_sub(1) != 1) return;
    {
        std::lock_guard<std::mutex> lk(r.mu);
        r.nudge = false;
    }
    apply(r);
    ask_rebuild(r);
    NXLOG_I(kTag, "[live] the render height is back: the second rebuild");
}

static void apply_toggle(Res& r, bool on) {
    if (!on) {
        r.dynres_wait = 0;
        nxrt::nvn::backend_dynres_on(false);
        NXLOG_I(kTag, "[live] dynamic resolution off: the render size goes back to the configured one");
        return;
    }
    // [nvn] dynres_host: the render size is cut first (one game rebuild); dynamic resolution starts in res_frame once the game renders at
    // it, so the host never sees the scene's targets at the output size (they would be taken for output-side ones) and DLSS never gets a
    // size outside its range.
    // The cut stays for the rest of the session (as when dynres was on at start).
    const bool host = res_host_scaling();
    if (host) {
        if (!r.host_cut.exchange(true)) {
            apply(r);
            const bool asked = ask_rebuild(r);
            NXLOG_I(kTag, "[live] dynamic resolution on: the render size is cut a little under the output first%s",
                    asked ? " (a rebuild when the size changed)" : ": the game's render configs are not there yet");
        }
        if (!render_size_landed(r)) {   // also when it was turned off and on again before the rebuild landed
            r.dynres_wait = 1;
            return;
        }
        r.dynres_wait = 0;
    }
    nxrt::nvn::backend_dynres_on(true);
    nxrt::nvn::backend_dynres_enable(&dynres_apply, host);
    NXLOG_I(kTag, "[live] dynamic resolution on");
}

// The game renders at the size its configs ask for (w, h of config 0): a rebuild asked for has landed.
bool render_size_landed(Res& r) {
    uint64_t got = 0, gfx = 0;
    int32_t cur[2] = {0, 0}, want[4] = {0, 0, 0, 0};
    if (mem::is_mapped(r.base + kGraphicsGot, 8)) std::memcpy(&got, reinterpret_cast<const void*>(r.base + kGraphicsGot), 8);
    if (got && mem::is_mapped(got, 8)) std::memcpy(&gfx, reinterpret_cast<const void*>(got), 8);
    if (!gfx || !mem::is_mapped(gfx + kCurRender, 8)) return false;
    std::memcpy(cur, reinterpret_cast<const void*>(gfx + kCurRender), 8);
    {
        std::lock_guard<std::mutex> lk(r.mu);   // apply rewrites the configs
        const uint64_t c0 = config_data(r, 0);
        if (!c0) return false;
        std::memcpy(want, reinterpret_cast<const void*>(c0), sizeof want);
    }
    return cur[0] == want[2] && cur[1] == want[3];
}

void res_install(uint64_t base) {
    Res& r = rs();
    if (r.base) return;
    r.base = base;
    rt_pool_install();
    read_options(r);
    if (wide_mode() != "off") wide_install(base, r.out_w, r.out_h);   // only an output wider than 16:9 installs anything
    portrait_install(base);                                              // [fefw] portrait_full (on with ultrawide)
    if (!any_option(r)) return;
    answer_scale(r);
    NXLOG_I(kTag, "render size: output %s, render %s, shadow %s%s", r.out_w > 0 ? (std::to_string(r.out_w) + "x" + std::to_string(r.out_h)).c_str() : "console",
            r.render_w > 0 ? (std::to_string(r.render_w) + "x" + std::to_string(r.render_h)).c_str()
            : r.handheld_ratio ? "handheld (540 lines, at least half)"
            : r.ratio > 0  ? ("x" + std::to_string(r.ratio)).c_str()
                           : "console (half)",
            r.shadow > 0 ? std::to_string(r.shadow).c_str() : "console", r.docked_quality ? ", docked quality" : r.handheld_quality ? ", handheld quality" : "");
}

void res_dynres_install() {
    Res& r = rs();
    r.host_requested = config_get_bool("nvn", "dynres_host", true);
    r.refused = own::refused_for_good();
    if (config_get_bool("nvn", "dynres", false)) {
        if (r.out_w > 0) {
            // Older builds register lifted functions after installation. Wait for own_scene_check on the
            // first frame before committing the backend to rebuilds. A missing hook takes the live host path.
            if (own::enabled()) {
                r.changes.toggle(true);
            } else {
                const bool host = res_host_scaling();
                r.host_cut.store(host);   // Game can start at the cut size without a rebuild
                nxrt::nvn::backend_dynres_enable(&dynres_apply, host);
            }
        } else NXLOG_W(kTag, "[nvn] dynres needs [fefw] output (the six render configs then share one size): off");
    }
}

void res_session_for_test(uint64_t base, bool depth_pass) {
    Res& r = rs();
    r.base = base;
    r.out_w = r.out_h = 0;
    if (base) read_options(r);
    r.logged.store(false);
    r.have_orig = r.quality_written = r.nudge = r.refused = false;
    r.depth_pass = depth_pass;
    r.host_cut.store(false);
    r.nudge_frames.store(0);
    r.dynres_wait = 0;
    (void)r.changes.take_edit();
    (void)r.changes.take_toggle();
}

void res_keep_depth_pass() {
    Res& r = rs();
    if (!r.base) return;
    r.depth_pass = true;
    answer_scale(r);
}

}  // namespace nxrt::games::ObeliskChamber
