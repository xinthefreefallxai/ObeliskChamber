// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: [fefw] real_step (#155, off by default). Offsets are in main of update 131072 (build DB93B012...; 1.2.0's
// are in ObeliskChamber_build.h); the sites are in recomp/games/fefw/builds/<build ID>/main.sites.
//
// Many of the game's systems step by "60 / target frame rate" per frame (graphics +0x1dc, ObeliskChamber_play.cpp), often times 1/59.94 for
// seconds: the same `ldr s, [gfx, #0x1dc]; mov w, #60.0; scvtf; fdiv` at every site, then a `fcmp #0.0 / fcsel` that keeps 1 for a zero
// target. That is the right step only when the game reaches its target. Below it (fps60 or fps120 not reached, a heavy scene, a slow PC)
// these systems slow down by fps / target while the game clock does not: units walking on the battle map, the map camera, telops, fades,
// talk waits. The map cursor's stick movement was the first one found (#40, [fefw] cursor_real_time, two sites of the same function).
//
// Each site below is the instruction after such an fdiv; the hook puts the time manager's step of this frame (+0x44, frames of 1/59.94 s:
// 60 / target when the frame was on time, the measured time when it was late, the smooth step with smooth_step) in place of 60 / target,
// kept within 4 steps so a load does not move anything across the screen. The sites were found by searching main for every read of the
// target frame rate (70 in 57 functions); left out here: the time manager itself (0x180eea0), the two cursor_real_time sites, the map timer
// (0xf3a958: it turns the step into a frame rate, [fefw] frame_fixes handles it), the cutscene quake block (0x11eb084: held to 30 Hz ticks by
// frame_fixes), CharacterBuilder's hold-frame counts (0x11e6324, 0x11e686c: frames, scaled by frame_fixes) and a frame count at 0x17885e8.
//
// [fefw] real_step = off (default) | all | a comma list of groups: move (the battle and world map: unit move / follow / translate, the cursor's
// other sites, the map camera, interpolators), ui (telops, fades, talk and wait timers, progress screens), demo (cutscene characters, combat
// skill effects). Read at start; the sites are hooked only for the groups asked for.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::games::ObeliskChamber {
namespace {

constexpr const char* kTag = "fefw";
const auto& kTimeManager = g_build.realstep.kTimeManager;   // [ptr] app::time::Manager
constexpr uint64_t kTmStep = 0x44;             // f32: the last step, frames of 1/59.94 s

enum Group : uint8_t { kMove, kUi, kDemo, kGroups };
constexpr const char* kGroupNames[kGroups] = {"move", "ui", "demo"};

// Each site is the instruction after `fdiv sN, s60, starget`: its offset is in the build table (g_build.realstep.kSiteOffs, in the order of
// kSites below, whose comments give the 131072 offset and function).
struct Site {
    uint8_t reg;     // N: the register holding 60 / target there
    Group group;
};

const auto& kSiteOffs = g_build.realstep.kSiteOffs;
constexpr Site kSites[] = {
    {1, kMove},  // 0x658bf4: map (unnamed) (fn 0x6585c0)
    {0, kMove},  // 0x735334: map cursor (fn 0x735020)
    {0, kMove},  // 0x7353f4: map cursor (fn 0x735020)
    {0, kMove},  // 0x735490: map cursor (fn 0x735020)
    {0, kMove},  // 0x735524: map cursor (fn 0x735020)
    {0, kMove},  // 0x7366f8: map cursor (fn 0x735020)
    {0, kMove},  // 0x7383f8: Interpolator (fn 0x7383d0)
    {2, kMove},  // 0x746974: map (unnamed) (fn 0x746900)
    {0, kMove},  // 0x770d70: ProcUnitMove (fn 0x770c40)
    {0, kMove},  // 0x7734b8: ProcUnitFollow (fn 0x7733e0)
    {0, kMove},  // 0x77606c: ProcUnitTranslate (fn 0x775ff0)
    {0, kMove},  // 0x7c37c8: map zoom camera (fn 0x7c3070)
    {1, kMove},  // 0x7c3910: map zoom camera (fn 0x7c3070)
    {1, kMove},  // 0x7c7a20: map seq camera (fn 0x7c6bb0)
    {2, kUi},  // 0x86fef8: ProcGameSkip (fn 0x86fdf0)
    {0, kMove},  // 0x87108c: map/hub seq (fn 0x870f40)
    {1, kUi},  // 0x87308c: ProcProgress (fn 0x872fb0)
    {0, kUi},  // 0x873578: ProcProgressAsync (fn 0x8734a0)
    {0, kUi},  // 0xf677a8: stock sequence (fn 0xf67730)
    {0, kUi},  // 0xf678b0: stock sequence (fn 0xf677d0)
    {0, kUi}, // 0x10073ec: map seq helper (fn 0x10071c0)
    {0, kUi}, // 0x1027018: HP recover sequence (fn 0x1026fa0)
    {0, kUi}, // 0x1027120: HP recover sequence (fn 0x1027040)
    {1, kDemo}, // 0x10f7c40: ActionPassiveSkill (fn 0x10f7b80)
    {1, kDemo}, // 0x11126a0: CharacterBuilder (callee) (fn 0x1112320)
    {1, kUi}, // 0x1153078: talk::Seq (fn 0x1153030)
    {0, kUi}, // 0x11579ec: talk::ProcWait (fn 0x1157960)
    {0, kUi}, // 0x1157be8: talk::ProcKeyWait (fn 0x1157b70)
    {0, kUi}, // 0x11b21c0: WaitProc (fn 0x11b2170)
    {0, kDemo}, // 0x11e7700: CharacterBuilder (fn 0x11e74a0)
    {0, kUi}, // 0x11f045c: movie fade in / out (fn 0x11f02c0)
    {1, kUi}, // 0x11f236c: caption (fn 0x11f19a0)
    {0, kUi}, // 0x11f2418: title logo (fn 0x11f23d0)
    {2, kUi}, // 0x139c780: telop (fn 0x139c5a0)
    {2, kUi}, // 0x139dc4c: telop::TelopSequence (fn 0x139dbd0)
    {2, kUi}, // 0x139de34: telop::TelopSequence (fn 0x139ddd0)
    {2, kUi}, // 0x13a19a0: telop::TelopFacilityOpen (fn 0x13a1930)
    {2, kUi}, // 0x13a6cb4: telop::TelopRelianceLvUp (fn 0x13a6c40)
    {2, kUi}, // 0x13a7694: telop::TelopRelianceKnow (fn 0x13a7620)
    {2, kUi}, // 0x13a9174: telop::TelopCausationUpdate (fn 0x13a9100)
    {2, kUi}, // 0x13aa5b0: telop::TelopHonorExp (fn 0x13aa530)
    {2, kUi}, // 0x13ab74c: telop::TelopHonorLvUP (fn 0x13ab6e0)
    {1, kUi}, // 0x16d48f4: menu ContinueMenuItem (fn 0x16d48a0)
    {1, kUi}, // 0x1773c3c: gameui::ProcInOutAnim (fn 0x1773c10)
    {0, kUi}, // 0x1775d8c: telop::MotivationCaller (fn 0x1775d30)
    {2, kUi}, // 0x17784f4: telop::TelopBattleExp (fn 0x1778470)
    {1, kUi}, // 0x1779168: telop::TelopBattleExp (fn 0x1779090)
    {1, kUi}, // 0x1780fc8: telop::TelopTitle (fn 0x1780e50)
    {2, kUi}, // 0x17aaefc: telop::TelopPerchPerfect (fn 0x17aae90)
    {0, kUi}, // 0x17b644c: telop::AreaNameTelop (fn 0x17b63d0)
    {0, kUi}, // 0x17f6518: telop helper (fn 0x17f62b0)
    {0, kUi}, // 0x17fe164: telop::SimpleTelopImpl (fn 0x17fe0e0)
    {0, kUi}, // 0x17fe2b0: telop::SimpleTelopImpl (fn 0x17fe0e0)
    {0, kUi}, // 0x17fe400: telop::SimpleTelopImpl (fn 0x17fe0e0)
    {1, kUi}, // 0x17fe534: telop::SimpleTelopImpl (fn 0x17fe0e0)
    {0, kUi}, // 0x17fed18: telop helper (fn 0x17fec20)
    {0, kDemo}, // 0x196c718: demo seq (fn 0x196c650)
    {0, kDemo}, // 0x196c778: demo seq (fn 0x196c650)
    {0, kUi}, // 0x19ef364: after-episode sequence (fn 0x19ef300)
    {0, kUi}, // 0x1a4194c: ProcFinSeq (fn 0x1a418e0)
};
static_assert(sizeof(kSites) / sizeof(kSites[0]) == sizeof(kSiteOffs) / sizeof(kSiteOffs[0]), "a site offset per site");

struct State {
    uint64_t base = 0x7100000000ull;
    uint32_t ids[sizeof(kSites) / sizeof(kSites[0])] = {};
    std::atomic<uint64_t> applied[kGroups] = {};
    std::atomic<uint64_t> late[kGroups] = {};   // the real step was over 60 / target (the frame came late)
};

State& st() {
    static State s;
    return s;
}

void hook_real_step(::Ctx* c, uint64_t, void* user) {
    const auto v = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(user));
    const unsigned reg = v & 0x1f;
    const auto g = static_cast<Group>(v >> 8);
    const float nominal = c->v[reg].f[0];
    State& s = st();
    uint64_t tm = 0;
    float step = 0;
    if (!(nominal > 0.0f) || !mem::is_mapped(s.base + kTimeManager, 8)) return;
    std::memcpy(&tm, reinterpret_cast<const void*>(s.base + kTimeManager), 8);
    if (!tm || !mem::is_mapped(tm + kTmStep, 4)) return;
    std::memcpy(&step, reinterpret_cast<const void*>(tm + kTmStep), 4);
    if (!(step > 0.0f)) return;
    const float used = std::min(step, 4.0f * nominal);
    c->v[reg].f[0] = used;
    if (used > nominal * 1.01f) s.late[g].fetch_add(1, std::memory_order_relaxed);
    const uint64_t n = s.applied[g].fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || n == 1000 || n == 100000 || n == 10000000)
        NXLOG_I(kTag, "real_step: %s sites ran %llu times, %llu of them on a late frame (this one %.2f frames for the game's 60 / target %.2f)",
                kGroupNames[g], static_cast<unsigned long long>(n), static_cast<unsigned long long>(s.late[g].load(std::memory_order_relaxed)),
                static_cast<double>(step), static_cast<double>(nominal));
}

}  // namespace

void realstep_install(uint64_t base) {
    State& s = st();
    s.base = base;
    std::string v = config_get_str("fefw", "real_step", "move");
    for (char& ch : v) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    uint32_t mask = 0;
    if (v == "all" || v == "on" || v == "1" || v == "true") {
        mask = (1u << kGroups) - 1;
    } else if (!(v.empty() || v == "off" || v == "0" || v == "false")) {
        size_t p = 0;
        while (p <= v.size()) {
            size_t q = v.find(',', p);
            if (q == std::string::npos) q = v.size();
            std::string w = v.substr(p, q - p);
            w.erase(0, w.find_first_not_of(" \t"));
            w.erase(w.find_last_not_of(" \t") + 1);
            bool known = false;
            for (int g = 0; g < kGroups; g++)
                if (w == kGroupNames[g]) mask |= 1u << g, known = true;
            if (!known && !w.empty()) NXLOG_W(kTag, "real_step: unknown group '%s' (move, ui, demo, all)", w.c_str());
            p = q + 1;
        }
    }
    if (!mask) return;
    int n = 0;
    for (size_t i = 0; i < sizeof(kSites) / sizeof(kSites[0]); i++) {
        const Site& t = kSites[i];
        if (!(mask >> t.group & 1u)) continue;
        void* user = reinterpret_cast<void*>(static_cast<uintptr_t>(t.reg | static_cast<uint32_t>(t.group) << 8));
        s.ids[i] = hook_add_inline(base + kSiteOffs[i], &hook_real_step, user);
        n += s.ids[i] ? 1 : 0;
    }
    NXLOG_I(kTag, "real_step: %d sites step by the frame's real time instead of 60 / target (groups:%s%s%s)", n, mask & 1 ? " move" : "",
            mask & 2 ? " ui" : "", mask & 4 ? " demo" : "");
}

void realstep_remove() {
    State& s = st();
    for (uint32_t& id : s.ids) {
        if (id) hook_remove(id);
        id = 0;
    }
}

}  // namespace nxrt::games::ObeliskChamber
