// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: camera shake strength ([fefw] camera_shake, 0 to 1, 1 = the game's own; accessibility, Recomp Options >
// Accessibility). Applies at once.
//
// Each of the game's camera shake systems makes an offset per frame and adds it to the camera. The hooks scale that finished offset, so
// every way to start a shake is covered, the shakes' own timing and state stay the game's, and nothing but the camera moves differently
// (controller rumble is started elsewhere and is left alone):
//   combat    the combat camera's shake step (hits, armour steps): v0 = the offset, just before it is stored and added to the camera
//   shared    the quake manager behind the scripts' Quake functions, Gambits and events: its three update functions add up the frame's
//             offset at +0xa0 of the camera controller (cleared every frame), and three controllers then add that to the camera's position
//             and target. The hook is at the instruction after the last update in each (the controller in x20, x19, x20)
//   cutscene  the cutscene camera's update: v1 = the shake's x and y offset, just loaded from +0xf0 to be added to position and target.
//             The offset kept in the object is not changed: one kind of shake feeds it back into the next frame
//
// The sites are in recomp/games/fefw/builds/<build>/main.sites and, per build, in ObeliskChamber_build.cpp. Play mode starts before the
// game's modules are mapped, so the code words around the sites are checked at the first hook call, when main is running; if one differs
// the hooks do nothing and a warning is logged. The sites come from a Set up with this version: on a game build from an older Set up the
// hooks are attached but never called. The check and the first shake of each kind are logged. The hooks read the factor each call, so a
// menu change applies at once.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::games::ObeliskChamber {
namespace {

constexpr const char* kTag = "fefw";
constexpr uint64_t kSharedOffset = 0xa0;   // the camera controller's shake offset of this frame (xyz, w = 0)

std::atomic<float> g_live{1.0f};   // read each call
std::atomic<bool> g_seen_combat{false}, g_seen_shared{false}, g_seen_demo{false};   // first shake of each kind logged

const auto& kCombat = g_build.shake.kCombat;    // `str q0, [x20, #0x30]`
const auto& kShared = g_build.shake.kShared;    // `ldr x8, [xN, #0x60]`, after the call of the last update
const auto& kDemo = g_build.shake.kDemo;        // after `ldr d1, [x19, #0xf0]`
uint32_t g_ids[5] = {};
uint64_t g_base = 0;
std::atomic<int> g_state{0};   // the code words: 0 not checked yet, 1 as expected, -1 other code

bool build_matches(uint64_t base);
bool ready() {
    const int s = g_state.load(std::memory_order_acquire);
    if (s) return s > 0;
    const bool ok = build_matches(g_base);
    int none = 0;
    if (g_state.compare_exchange_strong(none, ok ? 1 : -1, std::memory_order_acq_rel)) {
        if (ok) NXLOG_I(kTag, "camera shake: hooks running, %.0f%% of the game's", static_cast<double>(g_live.load(std::memory_order_relaxed)) * 100.0);
        else NXLOG_W(kTag, "camera shake: the game's code differs at the shake sites (%s): [fefw] camera_shake does nothing", g_build.version ? g_build.version : "unknown");
    }
    return ok;
}

// Scales n floats of a shake offset. A zero offset (no shake now) is left alone and not logged as a shake.
void scale(float* f, int n, std::atomic<bool>& seen, const char* what) {
    bool any = false;
    for (int i = 0; i < n; ++i) any = any || f[i] != 0.0f;
    if (!any) return;
    const float k = g_live.load(std::memory_order_relaxed);
    if (!seen.load(std::memory_order_relaxed) && !seen.exchange(true, std::memory_order_relaxed))
        NXLOG_I(kTag, "camera shake: first %s shake, scaled by %.2f", what, static_cast<double>(k));
    if (k == 1.0f) return;
    for (int i = 0; i < n; ++i) f[i] *= k;
}
void hook_combat(::Ctx* c, uint64_t, void*) { if (ready()) scale(c->v[0].f, 3, g_seen_combat, "combat"); }
void hook_demo(::Ctx* c, uint64_t, void*) { if (ready()) scale(c->v[1].f, 2, g_seen_demo, "cutscene"); }
void shared(uint64_t controller) {
    if (!ready()) return;
    float f[3];
    void* const at = reinterpret_cast<void*>(controller + kSharedOffset);   // the game's code reads it right after this
    std::memcpy(f, at, sizeof f);
    scale(f, 3, g_seen_shared, "script or event");
    std::memcpy(at, f, sizeof f);
}
void hook_shared_x20(::Ctx* c, uint64_t, void*) { shared(c->x[20]); }
void hook_shared_x19(::Ctx* c, uint64_t, void*) { shared(c->x[19]); }

bool build_matches(uint64_t base) {
    struct Word {
        uint64_t off;
        uint32_t word;
    };
    const Word kWords[] = {
        {kCombat, 0x3d800e80u}, {kCombat + 4, 0xd2804022u},   // str q0, [x20, #0x30]; mov x2, #0x201
        // mov x0, xN (bl); ldr x8, [xN, #0x60]; ... ldr q0, [x8, #0x20]; ldr q1, [xN, #0xa0]
        {kShared[0] - 8, 0xaa1403e0u}, {kShared[0], 0xf9403288u}, {kShared[0] + 12, 0x3dc00900u}, {kShared[0] + 16, 0x3dc02a81u},
        {kShared[1] - 8, 0xaa1303e0u}, {kShared[1], 0xf9403268u}, {kShared[1] + 12, 0x3dc00900u}, {kShared[1] + 16, 0x3dc02a61u},
        {kShared[2] - 8, 0xaa1403e0u}, {kShared[2], 0xf9403288u}, {kShared[2] + 12, 0x3dc00900u}, {kShared[2] + 16, 0x3dc02a81u},
        {kDemo - 4, 0xfd407a61u}, {kDemo, 0x4f819000u},       // ldr d1, [x19, #0xf0]; fmul v0.4s, v0.4s, v1.s[0]
    };
    for (const Word& w : kWords) {
        const uint64_t a = base + w.off;
        uint32_t have = 0;
        if (!mem::is_mapped(a, 4)) return false;
        std::memcpy(&have, reinterpret_cast<const void*>(a), 4);
        if (have != w.word) return false;
    }
    return true;
}

float setting() {
    const double v = config_get_double("fefw", "camera_shake", 1.0);
    return static_cast<float>(std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 1.0);
}

}  // namespace

// Always attached on a supported build, so the menu can change the strength at any time.
void shake_install(uint64_t base) {
    if (g_ids[0]) return;
    g_live.store(setting(), std::memory_order_relaxed);
    if (!kCombat || !kShared[0] || !kShared[1] || !kShared[2] || !kDemo) {
        NXLOG_W(kTag, "camera shake: not mapped for this version of the game (%s): [fefw] camera_shake does nothing", g_build.version ? g_build.version : "unknown");
        return;
    }
    g_base = base;
    g_state.store(0);
    g_ids[0] = hook_add_inline(base + kCombat, &hook_combat);
    g_ids[1] = hook_add_inline(base + kShared[0], &hook_shared_x20);
    g_ids[2] = hook_add_inline(base + kShared[1], &hook_shared_x19);
    g_ids[3] = hook_add_inline(base + kShared[2], &hook_shared_x20);
    g_ids[4] = hook_add_inline(base + kDemo, &hook_demo);
}

void shake_live() {
    const float k = setting();
    if (k == g_live.exchange(k, std::memory_order_relaxed) || !g_ids[0] || g_state.load() < 0) return;
    NXLOG_I(kTag, "camera shake now %.0f%%%s", static_cast<double>(k) * 100.0, g_state.load() ? "" : " (no shake hook has run yet; if none ever does, run Set up again)");
}

void shake_remove() {
    for (uint32_t& id : g_ids) {
        if (id) hook_remove(id);
        id = 0;
    }
}

}  // namespace nxrt::games::ObeliskChamber
