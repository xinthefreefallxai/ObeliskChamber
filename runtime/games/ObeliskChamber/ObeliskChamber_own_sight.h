// SPDX-License-Identifier: GPL-3.0-or-later
// Current hidden-ground pass, update 131072. Its upload buffers can still belong to another view at the depth hook.
#pragma once
#include <algorithm>
#include <cmath>
#include <mutex>
#include <new>
#include <utility>
#include "nxrt/log.h"
#include "ObeliskChamber_own_reader.h"
#include "nxrt/own_sight.h"
#include "nxrt/own_takeover.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace sight {
enum class Result { Absent, Ready, Graph, Duplicate, Owner, Field, Pattern, Mask, Views, Unread };

// Distinguish an invalid value from memory that was not there to check.
template<class F> Result checked(F read) {
    Reader r;
    Result result = Result::Unread;
    try {
        if (guarded([&] { result = read(r); }) && r.ok) return result;
    } catch (const std::bad_alloc&) {}
    return Result::Unread;
}

inline Result field(Reader& r, Addr node, Addr task, own::Sight& view) {
    if (!node) return Result::Graph;
    if (!task) return Result::Owner;
    view.node = node;
    view.owner = task;
    if (!r.ptr(node, 96) || !r.ptr(node, 120) || !r.ptr(node, 1264) || !r.ptr(node, 1272)) return Result::Graph;
    view.mask = r.ptr(node, 112) != 0;
    view.center[0] = r.get<float>(node, 144);
    view.center[1] = r.get<float>(node, 152);
    for (unsigned i = 0; i < 3; ++i) view.colour[i] = r.get<float>(node, 160 + 4*i);
    view.opacity = r.get<float>(node, 176);
    view.low = r.get<float>(node, 180);
    view.high = r.get<float>(node, 184);
    view.cell = r.get<float>(node, 188);
    view.on_people = r.get<float>(node, 192);
    view.covered = r.get<decltype(view.covered)>(node, 196);
    view.scale = r.get<float>(node, 1220);
    view.speed = r.get<float>(node, 1224);
    view.alternate = r.get<uint8_t>(node, 1240) != 0;
    view.weight = view.alternate ? r.get<float>(node, 1244) : 0.75f;
    view.restore = r.get<uint8_t>(node, 1248) == 1;
    // The closure computes the reset byte later, on leaving the alternate field.
    view.reset = !view.alternate && r.get<uint8_t>(task, 561) == 1;
    const auto unit = [](float v) { return v >= 0 && v <= 1; };
    if (!r.ok || !std::ranges::all_of(view.center, [](float v){ return std::isfinite(v); }) ||
        !std::ranges::all_of(view.colour, [](float v){ return std::isfinite(v) && v >= 0; }) ||
        !(view.cell > 0 && std::isfinite(view.cell) && view.high > view.low && std::isfinite(view.high - view.low)) ||
        !unit(view.opacity) || !unit(view.on_people) || !unit(view.weight) || !std::isfinite(view.speed) || !std::isfinite(view.scale))
        return Result::Field;
    const Addr texture = r.ptr(task, 568);
    if (!texture) return Result::Pattern;
    const auto id = r.get<uint32_t>(task, 576);
    const auto h = r.get<nvn::be::GuestHeader>(texture, 0);
    if (!r.ok || !id || id >= (1u << 20) || h.magic != nvn::be::kGuestMagic ||
        h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return Result::Pattern;
    view.pattern = (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32) | id;
    if (own_texture_seen) own_texture_seen(view.pattern, texture);
    return Result::Ready;
}

// A null link is normal while loading. Only ask the reader for an object
// once that link has been published, so an unreadable address stays distinct.
inline Result task_field(Reader& r, Addr node, Addr owner, own::Sight& view) {
    if (!owner) return Result::Owner;
    const Addr task = r.ptr(owner, 144);
    if (!task) return Result::Owner;
    const Addr type = r.ptr(owner, 0);
    if (!type || r.ptr(task, 0) != type) return Result::Owner;
    return field(r, node, task, view);
}

inline Result inputs(Reader& r, Addr node, own::Sight& view) {
    if (!node) return Result::Graph;
    const Addr closure = r.ptr(node, 1376);
    if (!closure || closure != node + 1344 || r.ptr(node, 0) != kMain + own_addresses().kSightNode) return Result::Owner;
    const Addr type = r.ptr(closure, 0);
    if (type != kMain + own_addresses().kSightClosure || r.ptr(type, 48) != kMain + own_addresses().kSightBody) return Result::Owner;
    return task_field(r, node, r.ptr(closure, 8), view);
}

// A held picture has no new world. It cannot count as drawing a cover in this graph.
inline bool matches(Addr node, const own::FrameScene* scene) {
    if (!node || !scene || scene->held || !scene->world) return false;
    const auto& view = scene->world->sight;
    return view && view->node == node && view->battle && !view->battle->refused.load();
}

inline Result check_sources(unsigned views, Addr mask, Addr material, Addr person) {
    if (views != 1) return Result::Views;
    if (mask && mask != material && mask != person) return Result::Mask;
    return Result::Ready;
}

// Same list and enabled bit as the graph dispatcher. Never match by weather or the last battle.
inline Result read(Reader& r, Addr graph, own::Sight& view) {
    if (!graph) return Result::Graph;
    const Addr first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || !first || end < first || (end - first) % 8 || (end - first) / 8 > kMaxSceneDraws) return Result::Graph;
    Addr found = 0, material = 0, person = 0;
    unsigned views = 0;
    for (Addr at = first; at < end; at += 8) {
        const Addr node = r.ptr(at, 0);
        if (!node) return Result::Graph;
        const bool on = (r.get<uint8_t>(node, 84) & 1) != 0;
        if (!r.ok) return Result::Graph;
        if (!on) continue;
        const Addr table = r.ptr(node, 0);
        if (!table) return Result::Graph;
        const Addr method = r.ptr(table, 24);
        if (!r.ok || !method) return Result::Graph;
        if (method == kMain + own_addresses().pass[Own::TaskDepth]) ++views;
        if (!found && method == kMain + own_addresses().pass[Own::SetupPrePassInput]) material = r.ptr(node, 112);
        if (!found && method == kMain + own_addresses().pass[Own::TaskCharaMask]) person = r.ptr(node, 96);
        if (method != kMain + own_addresses().pass[Own::TaskSightMapRender]) continue;
        if (found) return Result::Duplicate;
        found = node;
    }
    if (!r.ok) return Result::Graph;
    if (!found) return Result::Absent;
    const auto result = inputs(r, found, view);
    if (result != Result::Ready) return result;
    const Addr mask = r.ptr(found, 112);
    return r.ok ? check_sources(views, mask, material, person) : Result::Mask;
}
// The node, its owner and its outgoing image may all be replaced during a battle. The situation
// object lasts for the battle. It identifies the refusal, never whether to draw the cover.
struct Battles {
    Addr key = 0;
    std::shared_ptr<own::SightBattle> active;

    unsigned absent = 0;
    uint32_t last = 0;

    // A temporarily unreadable owner is common while loading. Three distinct graphs
    // without a battle or a cover end the old refusal even if its address is reused.
    std::shared_ptr<own::SightBattle> missing(uint32_t frame) {
        if (!absent || frame != last) ++absent;
        last = frame;
        if (absent >= 3) return find(0, false);
        return active;
    }

    std::shared_ptr<own::SightBattle> find(Addr situation, bool needed) {
        absent = 0;
        // Keep an unknown owner's refusal when the first known view is a hold or has no cover.
        if (!key && active && situation) key = situation;
        if (situation != key || (!situation && !needed)) {
            key = situation;
            active.reset();
        }
        if (!active && needed) active = std::make_shared<own::SightBattle>();
        return active;
    }
};

inline Battles battles;
inline std::mutex battle_mutex;

inline std::shared_ptr<own::SightBattle> current_battle() {
    const std::lock_guard lock(battle_mutex);
    return battles.active;
}

inline void forget_battle() {
    const std::lock_guard lock(battle_mutex);
    battles = {};
}

inline bool lost_read(const std::shared_ptr<own::SightBattle>& state);

inline std::shared_ptr<own::SightBattle> battle(bool needed, bool* ready = nullptr, bool with_world = false) {
    if (!needed && !current_battle()) return {};
    Reader r;
    Addr key = 0, owner = 0;
    const bool known = guarded([&] {
        owner = r.ptr(kMain + own_addresses().kBattleSlot, 0);
        if (owner) key = r.ptr(owner, 0);
    }) && r.ok;
    const std::lock_guard lock(battle_mutex);   // never hold a lock across a guest read
    const bool loading = !known || !key;
    if (ready) *ready = !loading;
    if (needed && loading) {
        // A not-yet-published situation in a covered graph is not a battle exit.
        battles.absent = 0;
        if (!battles.active) battles.active = std::make_shared<own::SightBattle>();
        if (!known) {
            if (!with_world) lost_read(battles.active);
            return battles.active;
        }
        if (!with_world) return battles.active;   // the graph can precede the first draw list by seconds
        auto& state = *battles.active;
        if (state.retry_loading(own::frame_number())) {
            if (!state.warned.exchange(true)) NXLOG_W("own", "hidden ground: waiting for the battle, keeping the game's picture");
        } else if (!state.refused.exchange(true)) {
            NXLOG_W("own", "hidden ground: no battle owner, keeping the game's picture for this battle");
        }
        return battles.active;
    }
    if (!known) return battles.missing(own::frame_number());
    return battles.find(key, needed);
}

inline bool refuse(const std::shared_ptr<own::SightBattle>& state, Result why) {
    if (why == Result::Views) return false;  // only this frame is ambiguous
    if (state && !state->refused.exchange(true))
        NXLOG_W("own", "hidden ground not available (reason %u), keeping the game's picture for this battle", static_cast<unsigned>(why));
    return false;
}

inline bool lost_read(const std::shared_ptr<own::SightBattle>& state) {
    if (!state->placed.load()) {
        if (!state->warned.exchange(true)) NXLOG_W("own", "hidden ground: waiting for a readable cover, keeping the game's picture");
        return false;
    }
    if (++state->consecutive_lost >= 3) return refuse(state, Result::Unread);
    return false;
}

// A node can be in the graph before its fields are ready. Only the depth reader
// knows there is a world to draw, so only it charges a loading attempt.
inline bool unavailable(const std::shared_ptr<own::SightBattle>& state, Result result, bool with_world) {
    if (result == Result::Unread) {
        // A failed capture publishes a lost scene. Place counts that one. A failed
        // graph check has no Place mark, so count it here instead.
        return with_world ? false : lost_read(state);
    }
    if (result == Result::Views) return false;
    if (!state->placed.load() && (!with_world || state->retry_loading(own::frame_number()))) {
        if (!state->warned.exchange(true)) NXLOG_W("own", "hidden ground: waiting for cover inputs, keeping the game's picture");
        return false;
    }
    return refuse(state, result);
}

// Only a world matching this very node can reach Place. Empty and held views are
// normal during a load. A failed read is different, but can also be transient.
inline bool place(Addr node, const own::FrameScene* scene, const std::shared_ptr<own::SightBattle>& state) {
    if (!state) return false;
    if (scene && scene->world && !scene->world->things()) scene = nullptr;
    if (matches(node, scene) && scene->world->sight->battle == state) {
        state->consecutive_lost = 0;
        state->placed = true;
        return true;
    }
    if (scene && scene->world && !scene->held) return refuse(state, Result::Graph);
    if (scene && scene->lost) return lost_read(state);
    state->consecutive_lost = 0;
    return false;
}

inline bool check_node(Addr node, const std::shared_ptr<own::SightBattle>& state) {
    own::Sight view;
    const auto result = checked([&](Reader& r) { return inputs(r, node, view); });
    return result == Result::Ready || unavailable(state, result, false);
}

inline bool covers(Addr node) try {
    if (!own::part_enabled("cover")) return false;
    bool ready;
    const auto state = battle(true, &ready);
    if (!ready || state->refused.load()) return false;
    return check_node(node, state);
} catch (const std::bad_alloc&) {
    if (const auto state = current_battle()) return lost_read(state);
    return false;
}

inline void diagnose(const own::Sight& s, const own::Characters* people) {
    if (!people || s.battle->reported.load() || s.battle->probes.load() >= 60) return;
    ++s.battle->probes;
    std::vector<std::pair<uint64_t, uint32_t>> roots;
    for (const auto& mesh : people->meshes) {
        if (mesh.scenery || !mesh.pose.count || mesh.pose.first >= people->bones.size()) continue;
        const auto& bone = people->bones[mesh.pose.first];
        if (s.hidden(bone.row[0][3], bone.row[2][3])) roots.emplace_back(mesh.id, mesh.pose.first);
    }
    if (roots.empty() || s.battle->reported.exchange(true)) return;
    std::sort(roots.begin(), roots.end());
    // Different meshes may carry separate palettes for one character. A missing ID can only be grouped by palette.
    roots.erase(std::unique(roots.begin(), roots.end(), [](auto a, auto b) {
        return a.first == b.first && (a.first || a.second == b.second);
    }), roots.end());
    const auto& first = people->bones[roots.front().second];
    NXLOG_I("own", "hidden ground: %zu character roots in covered cells, first id %llx at %.2f, %.2f, drawing the game's list",
            roots.size(), static_cast<unsigned long long>(roots.front().first), first.row[0][3], first.row[2][3]);
}

inline bool capture(Addr stack, own::Scene& scene, const own::Characters* people) try {
    own::Sight view;
    const auto result = checked([&](Reader& r) { return read(r, r.ptr(stack, 0x48), view); });
    if (result == Result::Unread) return false;
    if (result == Result::Absent) {
        const auto active = battle(false);
        return !active || !active->refused.load();
    }
    bool ready;
    view.battle = battle(true, &ready, true);
    view.frame = own::frame_number();
    if (!ready) return false;
    if (result != Result::Ready) return unavailable(view.battle, result, true);
    if (view.battle->refused.load()) return false;
    diagnose(view, people);
    scene.sight = std::make_shared<const own::Sight>(std::move(view));
    return true;
} catch (const std::bad_alloc&) {
    return false;   // the caller publishes the lost read for this graph
}

} // namespace sight
} // namespace nxrt::games::ObeliskChamber::own_read
