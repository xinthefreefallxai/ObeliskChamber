// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: camera shake strength ([fefw] camera_shake, 0 to 1, 1 = the game's own; accessibility, Recomp Options >
// Accessibility). Battle shake applies at the next start; script and cutscene shake at once.
//
// Battle hit shake: the combat camera reads its shake from GameData/Combat/CombatSettings.bprop, a property file of hashed keys. Its key
// table holds (value offset, key hash) pairs of 32-bit words; the key hash is FNV-1 (32-bit) of the property's name, and a value lies at
// 0x20 + its offset. CameraShake_t.Magnitude (1.2 in the game's file) is scaled by camera_shake as the game's file system is set up
// (services/mods_dll.cpp add_runtime_edit, like ObeliskChamber_detail.cpp); 0 leaves no battle shake. The file keeps its size and
// layout. A file where the key is not found once, at a 4-byte aligned place, with a float value between 0 and 100, is left as it is.
//
// Event and map shake: the game's scripts shake the camera through three script functions (QuakeOnce: s0 power, s1 seconds; QuakeFade:
// s0 seconds, s1 power, s2 noise speed; QuakeLoopStart: s0 power, s1 noise). Entry hooks (recomp/games/fefw/main.sites) scale the power
// and let the function run. Cutscene shake: the cutscene camera's shake step loads its fade weight (s4, [x19 + 0xd0]) and multiplies the
// shake's x and y offsets by it; an inline hook right after that load scales s4. Each site's code word is checked first; on another
// build of the game nothing is hooked and a warning is logged. The sites come from a Set up with this version: on a game build from an
// older Set up the hooks are attached but never called (only battle shake changes); the first call of each kind is logged. These two parts read the factor each call, so a menu change applies at
// once. Not covered: a shake the game starts by other means (none found in the battle, script or cutscene code read for this).
#include "ObeliskChamber_game.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/mod_api.h"
#include "nxrt/services_api.h"

namespace nxrt::games::ObeliskChamber {
namespace {

constexpr const char* kTag = "fefw";
constexpr uint32_t kValueBase = 0x20;   // a bprop value offset counts from here

uint32_t fnv1(const char* s) {
    uint32_t h = 0x811c9dc5u;
    for (; *s; ++s) h = (h * 0x01000193u) ^ static_cast<uint8_t>(*s);
    return h;
}

double g_scale = 1.0;              // at start: the battle edit's factor
std::atomic<float> g_live{1.0f};   // script and cutscene hooks: read each call
std::atomic<bool> g_seen_script{false}, g_seen_demo{false};   // first call of each kind logged

// Hook sites (offsets from the main module) and the code word each holds in the supported game build.
constexpr uint64_t kQuakeOnce = 0xe2b0b0, kQuakeFade = 0xe2b190, kQuakeLoop = 0xe2b280;   // script functions: `pacibsp`
constexpr uint64_t kDemoFade = 0x11eb018;                                                 // cutscene shake: after `ldr s4, [x19, #0xd0]`
struct Word {
    uint64_t off;
    uint32_t word;
};
constexpr Word kWords[] = {{kQuakeOnce, 0xd503237fu},     {kQuakeOnce + 4, 0x6dbd23e9u}, {kQuakeFade, 0xd503237fu},
                           {kQuakeFade + 4, 0xfc1d0feau}, {kQuakeLoop, 0xd503237fu},     {kQuakeLoop + 4, 0x6dbd23e9u},
                           {kDemoFade - 4, 0xbd40d264u},  {kDemoFade, 0xbd012a62u}};
uint32_t g_ids[4] = {};

float live() { return g_live.load(std::memory_order_relaxed); }
void first_call(std::atomic<bool>& seen, const char* what) {
    if (!seen.exchange(true, std::memory_order_relaxed)) NXLOG_I(kTag, "camera shake: first %s shake, scaled by %.2f", what, static_cast<double>(live()));
}
int scale_s0(::Ctx* c, uint64_t, void*) {
    first_call(g_seen_script, "script");
    const float k = live();
    if (k != 1.0f) c->v[0].f[0] *= k;
    return 0;   // the game's function goes on with the scaled power
}
int scale_s1(::Ctx* c, uint64_t, void*) {
    first_call(g_seen_script, "script");
    const float k = live();
    if (k != 1.0f) c->v[1].f[0] *= k;
    return 0;
}
void scale_s4(::Ctx* c, uint64_t, void*) {
    first_call(g_seen_demo, "cutscene");
    const float k = live();
    if (k != 1.0f) c->v[4].f[0] *= k;
}

bool build_matches(uint64_t base) {
    for (const Word& w : kWords) {
        const uint64_t a = base + w.off;
        uint32_t have = 0;
        if (!mem::is_mapped(a, 4)) return false;
        std::memcpy(&have, reinterpret_cast<const void*>(a), 4);
        if (have != w.word) return false;
    }
    return true;
}

float clamp_scale(double v) { return static_cast<float>(std::isfinite(v) ? std::clamp(v, 0.0, 1.0) : 1.0); }

uint32_t rd32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

// The value offset of a key: the one aligned (offset, hash) pair whose value is a plausible float. ~0u when not found or not unique.
uint32_t find_value(const std::vector<uint8_t>& b, uint32_t hash) {
    uint32_t found = ~0u;
    int hits = 0;
    for (size_t at = 4; at + 4 <= b.size(); at += 4) {
        if (rd32(b, at) != hash) continue;
        const uint32_t off = rd32(b, at - 4);
        const size_t v = static_cast<size_t>(kValueBase) + off;
        if ((v & 3) != 0 || v + 4 > b.size()) continue;
        float f;
        std::memcpy(&f, b.data() + v, 4);
        if (!(f > 0.0f && f < 100.0f)) continue;
        found = static_cast<uint32_t>(v);
        ++hits;
    }
    return hits == 1 ? found : ~0u;
}

bool match_combat(const std::string& key) { return key == "/gamedata/combat/combatsettings.bprop"; }

void edit_combat(const NxModFile* file, void*) {
    std::vector<uint8_t> b(file->data, file->data + file->size);
    const uint32_t at = find_value(b, fnv1("CameraShake_t.Magnitude"));
    if (at == ~0u) {
        NXLOG_W(kTag, "camera shake: CameraShake_t.Magnitude not found in %s: battle shake left as it is", file->path);
        return;
    }
    float f;
    std::memcpy(&f, b.data() + at, 4);
    const float scaled = static_cast<float>(f * g_scale);
    std::memcpy(b.data() + at, &scaled, 4);
    NXLOG_I(kTag, "camera shake: battle shake magnitude %.3g -> %.3g", static_cast<double>(f), static_cast<double>(scaled));
    file->replace(file, b.data(), b.size());
}

}  // namespace

void shake_install() {
    g_scale = clamp_scale(config_get_double("fefw", "camera_shake", 1.0));
    g_live.store(static_cast<float>(g_scale));
    if (!(g_scale < 1.0)) return;
    const bool ok = services::modapi::add_runtime_edit("camera shake", &match_combat, &edit_combat, nullptr);
    NXLOG_I(kTag, "camera shake: %.0f%% of the game's%s", g_scale * 100.0,
            ok ? " (battle shake edited as the combat settings file loads)" : ": too late to edit the combat settings file, applies at the next start");
}

// The script and cutscene hooks, always attached on the supported build (they only multiply by the live factor).
void shake_hooks(uint64_t base) {
    if (g_ids[0]) return;
    if (!build_matches(base)) {
        NXLOG_W(kTag, "camera shake: this build of the game has other code at the script and cutscene shake: only battle shake follows the setting");
        return;
    }
    g_ids[0] = hook_add_entry(base + kQuakeOnce, &scale_s0);
    g_ids[1] = hook_add_entry(base + kQuakeFade, &scale_s1);
    g_ids[2] = hook_add_entry(base + kQuakeLoop, &scale_s0);
    g_ids[3] = hook_add_inline(base + kDemoFade, &scale_s4);
}

void shake_live() {
    const float k = clamp_scale(config_get_double("fefw", "camera_shake", 1.0));
    if (k == g_live.exchange(k)) return;
    NXLOG_I(kTag, "camera shake now %.0f%% for script and cutscene shake (battle shake at the next start)", static_cast<double>(k) * 100.0);
}

void shake_remove() {
    for (uint32_t& id : g_ids) {
        if (id) hook_remove(id);
        id = 0;
    }
}

}  // namespace nxrt::games::ObeliskChamber
