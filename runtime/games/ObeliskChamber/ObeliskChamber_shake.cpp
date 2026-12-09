// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: camera shake strength ([fefw] camera_shake, 0 to 1, 1 = the game's own; accessibility, Recomp Options >
// Accessibility). Applies at the next start.
//
// Battle hit shake: the combat camera reads its shake from GameData/Combat/CombatSettings.bprop, a property file of hashed keys. Its key
// table holds (value offset, key hash) pairs of 32-bit words; the key hash is FNV-1 (32-bit) of the property's name, and a value lies at
// 0x20 + its offset. CameraShake_t.Magnitude (1.2 in the game's file) is scaled by camera_shake as the game's file system is set up
// (services/mods_dll.cpp add_runtime_edit, like ObeliskChamber_detail.cpp); 0 leaves no battle shake. The file keeps its size and
// layout. A file where the key is not found once, at a 4-byte aligned place, with a float value between 0 and 100, is left as it is.
#include "ObeliskChamber_game.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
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

double g_scale = 1.0;
int g_battle_edits = 0;   // values scaled (0 or 1)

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
    g_battle_edits = 1;
    NXLOG_I(kTag, "camera shake: battle shake magnitude %.3g -> %.3g", static_cast<double>(f), static_cast<double>(scaled));
    file->replace(file, b.data(), b.size());
}

}  // namespace

double shake_scale() { return g_scale; }

void shake_install() {
    g_scale = std::clamp(config_get_double("fefw", "camera_shake", 1.0), 0.0, 1.0);
    if (!(g_scale < 1.0)) return;
    const bool ok = services::modapi::add_runtime_edit("camera shake", &match_combat, &edit_combat, nullptr);
    NXLOG_I(kTag, "camera shake: %.0f%% of the game's%s", g_scale * 100.0,
            ok ? " (battle shake edited as the combat settings file loads)" : ": too late to edit the combat settings file, applies at the next start");
}

}  // namespace nxrt::games::ObeliskChamber
