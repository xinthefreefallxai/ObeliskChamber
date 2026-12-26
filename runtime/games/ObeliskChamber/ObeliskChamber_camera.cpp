// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: how fast the camera turns, on top of the game's own Camera Speed settings ([fefw] camera_speed_pad and
// [fefw] camera_speed_mouse in ObeliskChamber.ini, 1 = the game's own; the F1 menu's Display page and Recomp Options > Display write them
// and apply them at once). The Camera Speed 1.0 code mod (CameraSpeed/source/camera_speed.c), made for this project, built in.
//
// The camera's turn speed comes from one function, 0xd3f5a0, that every user of the turn speed calls. It reads setting 4 of the game's
// config (CameraRotateSpeedPad, 0-100) or, when the mouse is in use, setting 5 (CameraRotateSpeedMouse), maps it (0-50: 0.5x to 1x,
// 50-100: 1x to 1.5x for the stick, 1x to 2.5x for the mouse) and returns the multiplier in s0. Three inline sites (main.sites):
//   0xd3f5b4  `mov w0, #4`             about to read the stick setting: this call is the stick's
//   0xd3f6b8  `mov w0, #5`             the mouse is in use, about to read the mouse setting instead: this call is the mouse's
//   0xd3f76c  `ldr x19, [sp, #0x18]`   s0 = the multiplier, just before the return: times the factor of the device this call read
// The hooks touch only s0 and a flag of the calling thread; a call reads one setting before the return on the same thread.
// No hook is installed while both factors are 1 (the game runs as it is); the first factor other than 1 installs them, at start or when a
// menu changes it, and they stay until the game ends (a factor back at 1 multiplies by nothing). The hook sites' words are checked at the
// first hook call: at start the game's main is not mapped yet. On another build of the game the hooks do nothing.
// With the Camera Speed mod also installed both apply (the factors multiply): the log says so once.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw";
const auto& kSpeedFn = g_build.camera.kSpeedFn;   // the camera rotate speed function: `pacibsp`
const auto& kAtPad = g_build.camera.kAtPad;   // `mov w0, #4`
const auto& kAtMouse = g_build.camera.kAtMouse;   // `mov w0, #5`
const auto& kAtReturn = g_build.camera.kAtReturn;   // `ldr x19, [sp, #0x18]`
const auto& kMouseTop = g_build.camera.kMouseTop;   // `fmov s0, #1.5`: part of the mouse mapping, checked with the sites

struct Word {
    uint64_t off;
    uint32_t word;
};

std::atomic<float> g_pad{1.0f}, g_mouse{1.0f};
std::atomic<uint64_t> g_calls{0};
std::mutex g_mu;                 // install / remove
uint64_t g_base = 0;
std::atomic<int> g_state{0};     // the sites' words: 0 not checked yet, 1 as expected, -1 other code
uint32_t g_ids[3] = {};
thread_local bool t_mouse = false;

void at_pad(::Ctx*, uint64_t, void*) { t_mouse = false; }
void at_mouse(::Ctx*, uint64_t, void*) { t_mouse = true; }
bool ready();
void at_return(::Ctx* c, uint64_t addr, void*) {
    const bool mouse = t_mouse;
    t_mouse = false;
    if (!ready()) return;
    const float k = (mouse ? g_mouse : g_pad).load(std::memory_order_relaxed);
    if (k != 1.0f) c->v[0].f[0] *= k;
    if (g_calls.fetch_add(1, std::memory_order_relaxed) == 0) {
        NXLOG_I(kTag, "camera speed: first turn (%s), the game's x%.2f times ours x%.2f", mouse ? "mouse" : "stick",
                static_cast<double>(c->v[0].f[0] / (k != 0.0f ? k : 1.0f)), static_cast<double>(k));
        if (hook_count_at(addr, HookKind::Mid) > 0)
            NXLOG_W(kTag, "camera speed: the Camera Speed mod is installed too; its factors and these multiply (set one of them to 1)");
    }
}

float clamp_factor(double v) {
    if (!(v > 0.0)) return 1.0f;                     // 0, negative or not a number: the game's own
    const double c = std::clamp(v, 0.1, 5.0);
    return std::fabs(c - 1.0) < 1e-6 ? 1.0f : static_cast<float>(c);
}

bool build_matches(uint64_t base) {
    const Word kWords[] = {{kSpeedFn, 0xd503237fu}, {kAtPad, 0x52800080u}, {kAtMouse, 0x528000a0u}, {kAtReturn, 0xf9400ff3u}, {kMouseTop, 0x1e2f1000u}};
    for (const Word& w : kWords) {
        const uint64_t a = base + w.off;
        uint32_t have = 0;
        if (!mem::is_mapped(a, 4)) return false;
        std::memcpy(&have, reinterpret_cast<const void*>(a), 4);
        if (have != w.word) return false;
    }
    return true;
}

// Called from a hook, so the game's main is mapped and running.
bool ready() {
    const int s = g_state.load(std::memory_order_acquire);
    if (s) return s > 0;
    const bool ok = build_matches(g_base);
    int none = 0;
    if (g_state.compare_exchange_strong(none, ok ? 1 : -1, std::memory_order_acq_rel) && !ok)
        NXLOG_W(kTag, "camera speed: this build of the game has other code at the camera's speed function: the setting does nothing");
    return ok;
}

// The hooks, once a factor is not 1 (g_mu held).
void ensure_hooks() {
    if (g_ids[0] || !g_base) return;
    if (g_pad.load() == 1.0f && g_mouse.load() == 1.0f) return;
    if (!kSpeedFn || !kAtPad || !kAtMouse || !kAtReturn) return;   // not mapped for this version of the game
    g_ids[0] = hook_add_inline(g_base + kAtPad, &at_pad);
    g_ids[1] = hook_add_inline(g_base + kAtMouse, &at_mouse);
    g_ids[2] = hook_add_inline(g_base + kAtReturn, &at_return);
}

void log_state(const char* when) {
    NXLOG_I(kTag, "camera speed %s: stick x%.2f, mouse x%.2f on top of the game's Camera Speed settings%s", when,
            static_cast<double>(g_pad.load()), static_cast<double>(g_mouse.load()), g_state.load() < 0 ? " (no effect: other code in this build of the game)" : g_ids[0] ? "" : " (nothing hooked)");
}

}  // namespace

void camera_install(uint64_t base) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_base = base;
    g_pad.store(clamp_factor(config_get_double("fefw", "camera_speed_pad", 1.0)));
    g_mouse.store(clamp_factor(config_get_double("fefw", "camera_speed_mouse", 1.0)));
    ensure_hooks();
    if (g_ids[0]) log_state("at start");
}

void camera_set_speed(double pad, double mouse) {
    std::lock_guard<std::mutex> lk(g_mu);
    const float p = clamp_factor(pad), m = clamp_factor(mouse);
    if (p == g_pad.load() && m == g_mouse.load()) return;
    g_pad.store(p);
    g_mouse.store(m);
    ensure_hooks();
    log_state("now");
}

void camera_live() { camera_set_speed(config_get_double("fefw", "camera_speed_pad", 1.0), config_get_double("fefw", "camera_speed_mouse", 1.0)); }

void camera_remove() {
    std::lock_guard<std::mutex> lk(g_mu);
    for (uint32_t& id : g_ids) {
        if (id) hook_remove(id);
        id = 0;
    }
    g_base = 0;
    g_state.store(0);
}

}  // namespace nxrt::games::ObeliskChamber
