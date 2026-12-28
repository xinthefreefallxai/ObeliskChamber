// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: reads the world's solid objects from the game's own draw list, once per frame, and hands them to our
// renderer as plain data (nxrt/own_scene.h). The place is the start of the game's depth pass (update 131072): its list is final by then,
// with the camera and every object's transform written, and the solid world pass after it draws the same objects.
//
// The see-through things of the world are in the same list, in layers of their own.
//
// Nothing is changed in the game and no command is recorded. The structures were worked out for the native renderer's readers.
//
// The other parts of the picture have files of their own: _own_materials.cpp, _own_characters.cpp, _own_lighting.cpp, _own_effects.cpp.
// _own_passes.cpp decides where our picture goes in the game's frame.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_own_graph.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_ticket.h"
#include "ObeliskChamber_own_surfaces.h"
#include "ObeliskChamber_own_sight.h"
#include "ObeliskChamber_own_places.h"
#include "ObeliskChamber_own_sun.h"
#include "ObeliskChamber_own_where.h"
#include "ObeliskChamber_own_capsules.h"
#include "ObeliskChamber_own_pushes.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/guest_snapshot.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"

namespace nxrt::games::ObeliskChamber {
namespace {
constexpr const char* kTag = "own";
using namespace own_read;

constexpr uint32_t kSceneUniformBytes = 0x1d0, kClipRows = 112;   // rows 7 to 10 of the scene block: world to clip. Rows 0 to 2: world to view
constexpr uint32_t kProjectionRows = 48, kLastClipRows = 224;     // rows 3 to 6, and rows 14 to 17: world to clip in the game's last frame
// The view (gfxa's renderer of one picture) is found by the graph's argument for its passes, which is on the stack and has the address of a member of it.
constexpr uint32_t kViewMember = 16, kViewMemberAt = 0x528;
constexpr uint32_t kAnew = 120;                                   // of the argument: the view has no earlier pictures. Set for a new place, another area,
                                                                  // a new size, and DLSS switched on. The view's own byte is cleared after its passes
// A camera cut. Combat, talks, events, facility scenes and cutscenes ask the scene to forget the motion blur's last frame; the scene moves that into
// the view's data of one frame, where the motion blur finds it. Some say so in every frame: own_graph::CameraCuts.
constexpr uint32_t kViewFrame = 0x18, kFrameCut = 0x140;
constexpr uint32_t kViewTemporal = 0x288, kTemporalRing = 40, kTemporalJitter = 0x4c4;   // the scene block's owner. Its jitter: pixels, y down
constexpr uint32_t kMaxInstances = 1024, kInstanceBytes = 48;    // of one block of transforms
constexpr uint32_t kMaxProps = own::kPlaces;

enum class Outcome { Drawn, Unsupported, Invalid };

void copy_world(own::Instance& out, Addr rows) { std::memcpy(out.world, reinterpret_cast<const void*>(rows), sizeof out.world); }

// `first` before the thing's own matrix, both as three rows.
constexpr std::array<float, 12> kPlain = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
void put_first(own::Instance& o, const std::array<float, 12>& first) {
    for (int row = 0; row < 12; row += 4) {
        const std::array<float, 4> w = {o.world[row], o.world[row + 1], o.world[row + 2], o.world[row + 3]};
        for (int k = 0; k < 4; ++k) o.world[row + k] = w[0] * first[k] + w[1] * first[4 + k] + w[2] * first[8 + k] + (k == 3 ? w[3] : 0);
    }
}

struct WorldGeometry : own::Geometry {
    Addr renderer = 0;
    own::Bounds bounds;
};

// The resource pointers alone are not unique across scene loads. Include the live stream and index
// bindings and the layout of the shape. Only cache the common single-stream, single-range format.
struct MeshKey {
    Addr shape, asset, part, vertex, bytes, indices, range, state;
    std::array<uint32_t, 5> attributes;
    std::array<uint32_t, 4> mode;
    uint16_t counts;
    bool operator==(const MeshKey&) const = default;
};
struct CachedMesh {
    MeshKey key;
    WorldGeometry geometry;
    uint64_t frame = 0;
    int32_t part = -1;
};
struct Reading {
    std::vector<CachedMesh> meshes{4096};
    SunPlaces places;
    uint64_t frame = 0;
    bool shadow = false;
    CharacterSun people;
    uint32_t cascade = 0;
    int32_t caster_pass = 0;           // the game's pass for the world's casters
    bool gave_way = false;             // a caster is left out, for its thing has faded
    bool scenery = false;
    bool clear = false;
    bool openings = false;             // SkyRim::of_picture wants them
    uint32_t mirrors_missing = 0;
    bool row_lost = false;             // a row of the camera's list could not be read, so nobody knows what is missing

    // What the world part does with the rows of each layer in the camera's list.
    enum class Role : uint8_t { Other, Solid, Clear, Reflection, Effect, Opening, Spot, Unread };   // Effect: a model among the particles. Other: another part's, or the same things again for a pass that we do not have
    std::array<Role, 256> roles = {};
    bool clear_unknown = false;        // the row has a see-through thing that we do not know how to draw
    std::array<uint64_t, 64> named = {};                         // the kinds that name_left_out has logged
    uint32_t named_count = 0;

    bool seen(Addr renderer, Addr transform, own::Scene& s) {
        return shadow && places.seen(renderer, transform, cascade, s.instances.size(), s.sun_maps);
    }
};
thread_local Reading reading;

bool world_geometry(Reader& r, Addr renderer, int32_t part, WorldGeometry& g) {
    if (part < 0) return false;
    const uint64_t hash = ((renderer >> 3) + static_cast<uint32_t>(part)) * 11400714819323198485ull;
    auto& slot = reading.meshes[hash >> 52];
    if (slot.frame == reading.frame && slot.geometry.renderer == renderer && slot.part == part) {
        g = slot.geometry;
        return true;
    }
    g.renderer = renderer;
    MeshKey k{};
    k.shape = r.ptr(renderer, 0);
    k.asset = r.ptr(r.ptr(k.shape, 8), 0);
    if (!r.ok || part >= r.get<uint8_t>(k.asset, 91)) return false;
    k.part = r.ptr(k.asset, 24) + static_cast<Addr>(part) * 56;
    // Check each contiguous record once instead of validating each word separately.
    struct Part { Addr ranges, reserved, index, unused; uint32_t offset; decltype(k.mode) mode; uint16_t count, pad; };
    static_assert(sizeof(Part) == 56 && offsetof(Part, mode) == 36);
    const auto p = r.get<Part>(k.part, 0);
    const auto streams = r.get<std::array<Addr, 2>>(renderer, 56);
    const auto layout = r.get<std::array<Addr, 3>>(k.shape, 72);
    k.counts = static_cast<uint16_t>(layout[2]);
    if (streams[1] != streams[0] + 16 || (k.counts & 255) != 1 || !(k.counts >> 8) ||
        p.count != 1) return r.ok && read_geometry(r, renderer, part, g);
    const auto stream = r.get<std::array<Addr, 2>>(streams[0], 0);
    k.vertex = stream[0];
    k.bytes = stream[1];
    const auto attr = layout[0];
    const auto bytes = std::min<size_t>(k.counts >> 8, k.attributes.size()) * 4;
    if (!r.span(attr, bytes)) return false;
    std::memcpy(k.attributes.data(), reinterpret_cast<const void*>(attr), bytes);
    k.state = r.ptr(layout[1], 0);
    k.mode = p.mode;
    const auto range = r.get<std::array<uint32_t, 2>>(p.ranges, 0);
    k.range = range[0] | (uint64_t{range[1]} << 32);
    if (!r.ok || k.mode[1] > 2) return false;
    k.indices = r.buffer(r.ptr(p.index, 8), range[0] + (uint64_t{range[1]} << k.mode[1]));
    if (!r.ok) return false;
    if (slot.geometry.renderer == renderer && slot.key == k) {
        slot.frame = reading.frame;
        g = slot.geometry;
        return true;
    }
    if (!read_geometry(r, renderer, part, g)) return false;
    Reader box;
    const auto b = box.get<own::Bounds>(box.ptr(k.asset, 56), 0);
    if (box.ok && b.extent[0] >= 0 && b.extent[1] >= 0 && b.extent[2] >= 0) g.bounds = b;
    slot = {k, g, reading.frame, part};
    return true;
}

// Something of the world is not in our picture. Each kind is logged once, with what it takes to find it in the game.
void name_left_out(const char* what, Addr table, Addr material) {
    const MaterialKind kind = material ? own_material_kind(material) : MaterialKind{};
    uint64_t key = std::hash<std::string_view>{}(what);
    for (const uint64_t v : {table, kind.look, kind.definition}) key = (key ^ v) * 0x9e3779b97f4a7c15;
    const auto end = reading.named.begin() + reading.named_count;
    if (end == reading.named.end() || std::find(reading.named.begin(), end, key) != end) return;
    reading.named[reading.named_count++] = key;
    NXLOG_W(kTag, "left out of the picture: %s, type main+0x%llx, material look 0x%016llx of 0x%016llx%s", what, static_cast<unsigned long long>(table - kMain),
            static_cast<unsigned long long>(kind.look), static_cast<unsigned long long>(kind.definition),
            reading.named_count == reading.named.size() ? " (more kinds are not logged)" : "");
}

// The material of a row's object, 0 for a type of object that we do not know.
Addr row_material(Addr callback) {
    Reader r;
    const Addr table = r.ptr(callback, 0);
    if (!r.ok || (table != kMain + own_addresses().kMeshTable && table != kMain + own_addresses().kPropsTable)) return 0;
    const bool props = table == kMain + own_addresses().kPropsTable;
    const Addr model = props ? r.ptr(r.ptr(callback, 8), 192) : r.ptr(callback, 8);
    const auto index = props ? r.get<int32_t>(r.ptr(callback, 16), 48) : r.get<int32_t>(callback, 16);
    const Addr material = r.ptr(mesh_renderer(r, model, index), 16);
    return r.ok ? material : 0;
}

// What the world's instances say about the mesh's look.
struct Look {
    uint32_t id = 0, index = own::kNoMaterial, dots = 0;
    Addr material = 0;
    own::Sizes sizes = own::Sizes::Unknown;
    float left = 1;                       // CasterLook, in the sun's lists
};
Look look_of_material(Reader& r, Addr material, own::Scene& s) {
    // A solid shadow has no fragment shader. Its textures and shading parameters cannot affect depth, unless pictures or the wind move the thing.
    // Its material still tells how far a change of its level of detail has come.
    const CasterLook caster = reading.shadow ? own_caster_look(r, material, reading.caster_pass) : CasterLook{};
    if (reading.shadow && !caster.shaped) return {.material = material, .left = caster.left};
    return {.id = short_id(material), .index = r.ok ? own_material(material, s.materials) : own::kNoMaterial, .material = material, .left = caster.left};
}
Look look_of(Reader& r, Addr renderer, own::Scene& s) { return look_of_material(r, r.ptr(renderer, 16), s); }

// The mesh of a thing that look_of has just given a material.
bool geometry_of(Reader& r, Addr renderer, int32_t part, const Look& look, const own::Scene& s, WorldGeometry& g) {
    if (!world_geometry(r, renderer, part, g)) return false;
    const own::Sway sway = look.index < s.materials.size() ? s.materials[look.index].sway : own::Sway::None;
    return !own::by_pictures(sway) || read_moved_geometry(r, renderer, sway, g);
}

// Garbage that looks like a list must not fill the memory.
bool room(Reader& r, const own::Scene& s, uint32_t count) {
    r.ok = r.ok && s.draws.size() < kMaxSceneDraws && count <= kMaxSceneInstances - s.instances.size();
    return r.ok;
}

// A see-through thing is about to be drawn with this: what it takes to do so, once for each material.
void add_clear_look(own::Scene& s, const Look& look) {
    if (!reading.clear || std::ranges::find(s.clear_looks, look.index, &own::ClearLook::material) != s.clear_looks.end()) return;
    own::ClearLook l;
    if (look.index == own::kNoMaterial || !own_clear_look(look.material, l)) { reading.clear_unknown = true; return; }
    l.material = look.index;
    s.clear_looks.push_back(l);
}

void add_one(Reader& r, own::Scene& s, const WorldGeometry& g, Addr transform, Look look, uint32_t object, uint32_t mover = 0) {
    if (!room(r, s, 1) || reading.seen(g.renderer, transform, s)) return;
    add_clear_look(s, look);
    own::Draw d;
    d.geometry = g;
    d.bounds = g.bounds;
    d.first_instance = static_cast<uint32_t>(s.instances.size());
    d.dots = look.dots;
    d.sizes = look.sizes;
    own::Instance& o = s.instances.emplace_back();
    copy_world(o, transform);
    o.material = look.id;
    o.material_index = look.index;
    o.object = reading.shadow ? short_id(g.renderer) : object;
    o.mover = mover;
    s.draws.push_back(d);
}

// mover: the name of the first (own::Instance), the others follow. 0: they never move.
void add_many(Reader& r, own::Scene& s, const WorldGeometry& g, Addr transforms, uint32_t count, Look look, uint32_t object, uint32_t first = 0, uint32_t mover = 0) {
    if (!room(r, s, count)) return;
    own::Draw d;
    d.geometry = g;
    d.bounds = g.bounds;
    d.first_instance = static_cast<uint32_t>(s.instances.size());
    d.instance_count = 0;
    d.dots = look.dots;
    d.sizes = look.sizes;
    for (uint32_t k = 0; k < count; ++k) {
        const Addr at = transforms + uint64_t{k} * kInstanceBytes;
        if (reading.seen(g.renderer, at, s)) continue;
        ++d.instance_count;
        own::Instance& o = s.instances.emplace_back();
        copy_world(o, at);
        o.material = look.id;
        o.material_index = look.index;
        o.object = reading.shadow ? short_id(g.renderer) : object;
        o.mover = reading.shadow ? first + k + 1 : mover ? mover + k : 0;
    }
    if (!d.instance_count) return;
    add_clear_look(s, look);
    s.draws.push_back(d);
}

// What to draw of a thing that has just been given a material by look_of. All the sun lists have the main view's level of detail. While it changes the
// game's shadows have the dots of both. Ours take the new one in the middle, and are not drawn anew in between. See-through things would be there twice.
std::array<Level, 2> levels(int32_t old_part, int32_t new_part, const Look& look) {
    if (reading.shadow) {
        if (look.left < own::kDotStep) { reading.gave_way = true; return {}; }
        const int32_t part = old_part == new_part ? old_part : shadow_level(old_part, new_part, own_material_left(look.material));
        return {{{part, own::shadow_dots(look.left)}, {}}};
    }
    const bool at_once = reading.clear || old_part == new_part;
    return own_levels(old_part, new_part, at_once ? -1.0f : own_material_left(look.material));
}

// The game's mark for a mesh of a single thing: a word of bits for each mesh of the model.
own::Sizes sizes_of(Reader& r, Addr model, uint32_t index) {
    const auto [marks, end] = r.get<std::array<Addr, 2>>(model, 360);
    if (!r.ok || !marks || end < marks || (end - marks) / 4 <= index) return own::Sizes::Unknown;
    return r.get<uint32_t>(marks, Addr{index} * 4) & 0x40 ? own::Sizes::Uneven : own::Sizes::Even;
}

Outcome mesh(Reader& r, Addr callback, own::Scene& s, own::Characters* characters) {
    const Addr model = r.ptr(callback, 8);
    const auto index = r.get<int32_t>(callback, 16);
    const auto parts = r.get<std::array<int32_t, 2>>(callback, 24);
    const Addr renderer = mesh_renderer(r, model, index);
    const Addr shape = r.ptr(renderer, 0), shape_data = r.ptr(shape, 8);
    // The levels of detail that it had and gets. They are the same when it does not change.
    const int32_t part = parts[0] >= 0 ? parts[0] : parts[1];
    const bool bent = bends(r, renderer);
    if (!r.ok || part < 0) return Outcome::Invalid;
    if (bent) {
        BendingMesh b{model, renderer, index, part};
        bool drawn = false;
        if (characters) {
            if (!reading.clear) b.part = parts[0] >= 0 ? parts[0] : kNoPart;
            const int32_t next = reading.clear ? part : parts[1] >= 0 ? parts[1] : kNoPart;
            drawn = !reading.shadow ? own_bending_mesh(r, b, next, *characters) : characters->sun_lists && own_bending_shadow(r, b, next, reading.cascade, reading.caster_pass, *characters);
        }
        return !r.ok ? Outcome::Invalid : drawn ? Outcome::Drawn : Outcome::Unsupported;
    }
    if (!(r.get<uint8_t>(shape_data, 8) & 1)) return Outcome::Unsupported;   // it has no transform of its own
    const Addr transform = shape_transform(r, r.ptr(shape_data, 32), r.get<uint32_t>(shape, 96));
    Look look = look_of(r, renderer, s);
    // Some uneven things do not carry the mark, and their normals lean with them in the game. The sun's lists have normals only for cloth.
    if (!reading.shadow || (look.index < s.materials.size() && s.materials[look.index].sway == own::Sway::Cloth)) look.sizes = sizes_of(r, model, static_cast<uint32_t>(index));
    for (const Level& level : levels(parts[0], parts[1], look)) {
        if (level.part == kNoPart) continue;
        WorldGeometry g;
        const bool drawable = geometry_of(r, renderer, level.part, look, s, g);
        if (!r.ok) return Outcome::Invalid;
        if (!drawable) return Outcome::Unsupported;
        look.dots = level.dots;
        add_one(r, s, g, transform, look, short_id(model), own::mover_name(static_cast<uint32_t>(index), 0));
    }
    return Outcome::Drawn;
}

// One model that stands in many places. Most of it is in groups: {first place, places, old part, new part}, with the transforms in
// blocks of 1024 a mesh. The places with a look of their own (and all of them when the model has no groups) are single objects.
Outcome props(Reader& r, Addr callback, own::Scene& s) {
    const Addr owner = r.ptr(callback, 8), view = r.ptr(callback, 16);
    const bool grouped = r.get<uint8_t>(callback, 28) & 1, own_looks = r.get<uint8_t>(callback, 29) & 1;
    const auto index = r.get<int32_t>(view, 48);
    const Addr model = r.ptr(owner, 192);
    const auto places = r.get<int32_t>(owner, 200), frame = r.get<int32_t>(owner, 208);
    const Addr renderer = mesh_renderer(r, model, index);
    const bool bent = bends(r, renderer);
    if (!r.ok || places < 0 || static_cast<uint32_t>(places) > kMaxProps || frame < 0 || frame > 1) return Outcome::Invalid;
    if (bent) return Outcome::Unsupported;
    Look material = look_of(r, renderer, s);
    material.sizes = r.get<uint8_t>(owner, 114) ? own::Sizes::Uneven : own::Sizes::Even;   // one of the places is, and then the normals of all go through the inverse, also in a list
    const uint32_t object = short_id(owner);
    // A place keeps its number, whichever group or detail level it is in. The owner's meshes have the same places.
    const auto name = [&](uint32_t place) {
        if (reading.shadow) return place + 1;
        return own::mover_name(static_cast<uint32_t>(index), place);
    };
    Outcome result = Outcome::Drawn;
    int32_t part = kNoPart;      // the part `g` was read for
    bool drawable = false;
    WorldGeometry g;
    const auto select = [&](int32_t p) {
        if (p != part) {
            g = {};
            drawable = geometry_of(r, renderer, part = p, material, s, g);
        }
        if (!drawable) result = Outcome::Unsupported;
        return drawable;
    };
    if (grouped) {
        const Addr first = r.ptr(view, 24), last = r.ptr(view, 32);
        const Addr ring = owner + 216 + static_cast<Addr>(frame) * 32;
        const Addr blocks = first == last ? 0 : r.ptr(ring, 0);
        const auto per_mesh = r.get<int32_t>(ring, 24);
        if (!r.ok || last < first || (last - first) % 16 || (last - first) / 16 > kMaxProps || per_mesh < 0) return Outcome::Invalid;
        for (Addr at = first; at < last; at += 16) {
            const auto group = r.get<std::array<int32_t, 4>>(at, 0);
            const auto parts = levels(group[2], group[3], material);
            if (!r.ok || group[0] < 0 || group[1] < 0) return Outcome::Invalid;
            if (!group[1] || (group[2] == kNoPart && group[3] == kNoPart)) continue;
            const uint32_t block = static_cast<uint32_t>(group[0]) / kMaxInstances, inside = static_cast<uint32_t>(group[0]) % kMaxInstances;
            const auto count = static_cast<uint32_t>(group[1]);
            const auto damaged = [](const Level& l) { return l.part < 0 && l.part != kNoPart; };
            if (damaged(parts[0]) || damaged(parts[1]) || block >= static_cast<uint32_t>(per_mesh) || count > kMaxInstances - inside) return Outcome::Invalid;
            const Addr entry = blocks + (uint64_t{static_cast<uint32_t>(per_mesh)} * static_cast<uint32_t>(index) + block) * 32;
            if (r.get<uint32_t>(entry, 8) != 0 || !r.ok || entry + 32 > r.ptr(ring, 8)) return Outcome::Invalid;   // one buffer each: two frames, two rings
            const auto range = r.get<std::array<uint64_t, 2>>(entry, 16);
            const uint64_t skip = uint64_t{inside} * kInstanceBytes, bytes = uint64_t{count} * kInstanceBytes;
            if (!r.ok || skip + bytes > range[1] || !r.span(range[0] + skip, bytes)) return Outcome::Invalid;
            for (const Level& level : parts) {
                if (level.part == kNoPart || !select(level.part)) continue;
                add_many(r, s, g, range[0] + skip, count, {material.id, material.index, level.dots, material.material, material.sizes}, object, static_cast<uint32_t>(group[0]), name(static_cast<uint32_t>(group[0])));
            }
            if (!r.ok) return Outcome::Invalid;
        }
        if (!own_looks) return result;
    }
    const Addr looks = r.ptr(owner, 368), looks_end = r.ptr(owner, 376), parts = r.ptr(view, 0);
    const Addr shapes = r.ptr(owner, 352);
    const auto shape_frame = r.get<uint32_t>(owner, 344);
    if (grouped && (!(r.get<uint8_t>(owner, 142) & 1) || looks == looks_end)) return r.ok ? result : Outcome::Invalid;
    for (int32_t i = 0; r.ok && i < places; ++i) {
        const auto pair = r.get<std::array<int8_t, 2>>(parts, static_cast<Addr>(i) * 2);
        if (!r.ok || (pair[0] == kNoPart && pair[1] == kNoPart)) continue;
        const int32_t look = own_looks || grouped ? r.get<int32_t>(looks, static_cast<Addr>(i) * 4) : -1;
        if (grouped && look < 0) continue;
        const Addr shape = shapes + (uint64_t{static_cast<uint32_t>(places)} * static_cast<uint32_t>(index) + static_cast<uint32_t>(i)) * 112;
        if (!(r.get<uint8_t>(shape, 8) & 1)) { result = Outcome::Unsupported; continue; }
        const Addr transform = shape_transform(r, r.ptr(shape, 32), shape_frame);
        if (!r.ok) return Outcome::Invalid;
        Look mine = material;
        if (look >= 0) mine.id += 1 + static_cast<uint32_t>(look);
        if (const Addr at = look >= 0 ? place_material(owner, look, r.get<int32_t>(view, 52)) : 0) mine = look_of_material(r, at, s);
        mine.sizes = material.sizes;
        for (const Level& level : levels(pair[0], pair[1], mine)) {
            if (level.part == kNoPart) continue;
            if (level.part < 0) return Outcome::Invalid;
            if (!select(level.part)) continue;
            mine.dots = level.dots;
            add_one(r, s, g, transform, mine, object, name(static_cast<uint32_t>(i)));
        }
    }
    return r.ok ? result : Outcome::Invalid;
}

// The game's own test before it draws ground cover: the model has this part (level of detail) of the mesh, and it is not hidden.
bool part_shown(Reader& r, Addr model, int32_t index, int32_t part) {
    const Addr shape = r.ptr(r.ptr(model, 176), static_cast<Addr>(index) * 112);
    if (part >= r.get<uint8_t>(shape, 91)) return false;
    const Addr hidden = r.ptr(model, 384), hidden_end = r.ptr(model, 392);
    if (!r.ok || hidden == hidden_end) return r.ok;
    const int32_t bit = std::min(part, r.get<int32_t>(model, 252) - 1);
    return bit >= 0 && bit < 64 && !((r.get<uint64_t>(hidden, static_cast<Addr>(index) * 8) >> bit) & 1);
}

// Ground cover: groups of transforms, each for one part (level of detail). A group with dots has patches that come, go or are close to the camera. Its
// pieces have two more numbers in a second list: how much there is of the old, and 1 for a piece that is new.
// The mesh has a matrix of its own in its model, which counts before the piece's: one common kind is pressed to 0.84 of its height with it.
Outcome grass(Reader& r, Addr row, bool dotted, own::Scene& s) {
    const Addr owner = r.ptr(row, 8);
    const auto index = r.get<int32_t>(row, 16);
    const Addr near_model = r.ptr(owner, 120), model = r.ptr(owner, dotted ? 136 : 120);
    const auto capacity = r.get<uint32_t>(owner, 112), active = r.get<uint32_t>(owner, 272);
    const auto first_part = r.get<int32_t>(owner, 276), last_part = r.get<int32_t>(owner, 280);
    const Addr rings = r.ptr(owner, 200), records = r.ptr(owner, 248), amounts = r.ptr(owner, 224);
    if (!r.ok || index < 0 || !capacity || capacity > 32 || active > capacity) return Outcome::Invalid;
    Outcome result = Outcome::Drawn;
    for (uint32_t i = 0; i < active; ++i) {
        const auto part = r.get<int32_t>(records, i * 12);
        const auto count = r.get<uint32_t>(records, i * 12 + 4);
        const bool has_dots = r.get<uint8_t>(records, i * 12 + 8) != 0;
        if (!r.ok) return Outcome::Invalid;
        if (!count || has_dots != dotted || part < first_part || part > last_part || part < 0) continue;
        if (!part_shown(r, near_model, index, part)) {   // asked of the model without dots for both
            if (!r.ok) return Outcome::Invalid;
            continue;
        }
        const Addr renderer = mesh_renderer(r, model, index);
        const auto written = [&](Addr ring, uint64_t bytes) -> Addr {   // the side of a ring that this frame's pieces are on
            const auto side = r.get<uint32_t>(ring, 16);
            const auto range = side < 2 ? r.get<std::array<uint64_t, 2>>(ring, 24 + side * 16) : std::array<uint64_t, 2>{};
            return r.ok && count <= kMaxInstances && count * bytes <= range[1] && r.span(range[0], count * bytes) ? range[0] : 0;
        };
        const Addr places = written(rings + i * 56, kInstanceBytes), left = dotted ? written(amounts + i * 56, 16) : 0;
        if (!places || (dotted && !left)) return Outcome::Invalid;
        WorldGeometry g;
        if (!world_geometry(r, renderer, part, g)) {
            if (!r.ok) return Outcome::Invalid;
            result = Outcome::Unsupported;
            continue;
        }
        const Addr shape = r.ptr(renderer, 0), shape_data = r.ptr(shape, 8);
        std::array<float, 12> in_model = kPlain;
        if (r.get<uint8_t>(shape_data, 8) & 1) in_model = r.get<std::array<float, 12>>(shape_transform(r, r.ptr(shape_data, 32), r.get<uint32_t>(shape, 96)), 0);
        if (!r.ok) return Outcome::Invalid;
        const size_t before = s.instances.size();
        Look look = look_of(r, renderer, s);
        for (uint32_t first = 0, end; first < count; first = end) {       // the pieces of a patch have the same numbers
            const auto of = [&](uint32_t k) { return r.get<std::array<float, 2>>(left, uint64_t{k} * 16); };
            const auto pair = dotted ? of(first) : std::array<float, 2>{};
            for (end = first + 1; end < count && (!dotted || of(end) == pair);) ++end;
            if (!r.ok) return Outcome::Invalid;
            if (reading.shadow && dotted && (pair[0] > 0.5f) == (pair[1] > 0)) continue;   // less than half of it is there
            look.dots = dotted && !reading.shadow ? own::dots(pair[0], pair[1] > 0) : 0;
            look.sizes = own::Sizes::Even;   // its programs have one matrix a piece
            add_many(r, s, g, places + uint64_t{first} * kInstanceBytes, end - first, look, short_id(owner));
        }
        if (in_model != kPlain)
            for (size_t k = before; k < s.instances.size(); ++k) put_first(s.instances[k], in_model);
    }
    return result;
}

// The layers have their numbers from the order in which the game names them.
void read_layers(uint32_t depth_layer, own::Scene& scene) {
    using Role = Reading::Role;
    constexpr std::pair<uint64_t, Role> kRoles[] = {
        {0x19fb80a63de70af0, Role::Solid},                                       // the pass that gives solid things their look. The depth pass before it
                                                                                 // can lack some of them and have others that nobody sees
        {0x9654363633237813, Role::Opening},                                     // marks for the sky's light in caves
        {0xa7df688e6b00d49e, Role::Solid},                                       // bodies that pictures move, like the spectators of an arena
        {0x779d92f40b8f4474, Role::Effect},
        // Things in front of the light's pass, 3D parts of menus (two), dark spots under things.
        {0x87844e8f9d7e1645, Role::Unread}, {0xe670f3016ae1d784, Role::Unread}, {0x4163c6b011d950af, Role::Unread}, {0x46e94bf228588b53, Role::Spot}};
    reading.roles.fill(Role::Other);
    bool solid = false;
    Reader r;
    const Addr first = r.ptr(kMain + own_addresses().kLayerNames, 0), end = r.ptr(kMain + own_addresses().kLayerNames, 8);
    if (r.ok && end >= first && (end - first) / 24 <= reading.roles.size()) {
        for (Addr at = first; at + 24 <= end && r.ok; at += 24) {
            const uint64_t name = string_hash(r.get<std::array<uint8_t, 24>>(at, 0));
            if (const auto* rows = surfaces::clear_layer(name, scene)) {
                reading.roles[(at - first) / 24] = rows == &scene.water_draws ? Role::Reflection : Role::Clear;
                continue;
            }
            const auto role = std::ranges::find(kRoles, name, &std::pair<uint64_t, Role>::first);
            if (!r.ok || role == std::end(kRoles)) continue;
            reading.roles[(at - first) / 24] = role->second;
            solid = solid || role->second == Role::Solid;
        }
    }
    if (solid) return;
    if (depth_layer < reading.roles.size()) reading.roles[depth_layer] = Role::Solid;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) NXLOG_W(kTag, "the layer of the solid world was not found by its name: its depth pass's layer %u is read", depth_layer);
}

// A see-through thing. It has the same kinds of objects as the solid ones, and its material says how it is drawn.
void clear_row(Addr callback, own::Scene& s, std::vector<own::Draw>& layer) {
    Reader r;
    const Addr table = r.ptr(callback, 0);
    const size_t draws = layer.size(), instances = s.instances.size(), looks = s.clear_looks.size();
    s.draws.swap(layer);
    reading.clear = true;
    reading.clear_unknown = false;
    Outcome o = Outcome::Unsupported;
    if (r.ok && table == kMain + own_addresses().kMeshTable) o = mesh(r, callback, s, nullptr);
    else if (r.ok && table == kMain + own_addresses().kPropsTable) o = props(r, callback, s);
    reading.clear = false;
    s.draws.swap(layer);
    if (r.ok && o == Outcome::Drawn && !reading.clear_unknown) return;
    const bool reflection = &layer == &s.water_draws;
    if (reflection) ++reading.mirrors_missing;
    else ++s.clear_unsupported;
    s.clear_looks.resize(looks);
    layer.resize(draws);
    s.instances.resize(instances);
    name_left_out(reflection ? "a water reflection" : "a see-through thing", table, row_material(callback));
}

// The light behind a weapon, the only thing of the effects' layer that we know. The others are cursors and bars, which the game draws itself over ours.
bool sheet_row(Addr callback, uint8_t flags, own::Scene& s) {
    constexpr uint8_t kSeeThrough = 4;
    constexpr uint64_t kShining = 0xa597c6f5b28354ae;
    const Addr material = row_material(callback);
    Reader r;
    if (r.ptr(callback, 0) != kMain + own_addresses().kMeshTable || !material || own_material_kind(material).look != kShining) return false;
    const Addr model = r.ptr(callback, 8), renderer = mesh_renderer(r, model, r.get<int32_t>(callback, 16));
    const char* why = nullptr;
    own::LightSheet sheet;
    if (!(flags & kSeeThrough)) why = "it is solid";
    else if (s.sheets.size() >= 64) why = "there are too many";
    else if (!r.ok || !bends(r, renderer)) why = "it has no bones";
    else if (!own_light_sheet(r, {model, renderer}, sheet, &why) || !r.ok) why = why ? why : "it could not be read";
    if (!why) {
        s.sheets.push_back(std::move(sheet));
        return true;
    }
    ++s.unread;
    static std::atomic<uint32_t> told{0};
    if (const uint32_t n = ++told; n <= 4 || n % 1000 == 0) NXLOG_W(kTag, "the light behind a weapon is left out (%u times): %s", n, why);
    return true;
}

// A mark on an opening. Without it the light over the edges of far things comes from the open sky alone.
void opening_row(Addr callback, own::Scene& s) {
    Reader r;
    const size_t openings = s.openings.size(), instances = s.instances.size();
    s.draws.swap(s.openings);
    const bool known = r.ptr(callback, 0) == kMain + own_addresses().kMeshTable && r.ok && mesh(r, callback, s, nullptr) == Outcome::Drawn && r.ok;
    s.draws.swap(s.openings);
    if (known) return;
    s.openings.resize(openings);
    s.instances.resize(instances);
    name_left_out("a mark on an opening", r.ptr(callback, 0), row_material(callback));
}

// layer: for a list of shadow casters. The camera's list goes by the layers' roles.
void row(Addr at, uint32_t layer, own::Scene& s, own::Characters* characters) {
    Reader r;
    struct Row { Addr head[4], callback; uint32_t data[5], layer; uint8_t flags, tail[15]; };
    static_assert(sizeof(Row) == kRowBytes && offsetof(Row, layer) == 60);
    const auto entry = r.get<Row>(at, 0);
    if (!r.ok) {
        ++s.invalid;
        reading.row_lost = reading.row_lost || !reading.shadow;
        return;
    }
    if (entry.flags & 0x10) return;
    if (reading.shadow) {
        if (characters && reading.cascade < reading.people.count && entry.layer == reading.people.layer) {
            own_sun_actor(entry.callback, reading.cascade, static_cast<int32_t>(reading.people.layer), *characters);
            return;
        }
        if (!reading.scenery || entry.layer != layer) return;
    } else {
        using Role = Reading::Role;
        const Role role = entry.layer < reading.roles.size() ? reading.roles[entry.layer] : Role::Other;
        if (role == Role::Other) return;
        if (role == Role::Clear) return clear_row(entry.callback, s, s.clear_draws);
        if (role == Role::Reflection) return clear_row(entry.callback, s, s.water_draws);
        if (role == Role::Opening) {
            if (reading.openings) opening_row(entry.callback, s);
            return;
        }
        if (role == Role::Effect && sheet_row(entry.callback, entry.flags, s)) return;
        if (role == Role::Spot && own::part_enabled("surfaces")) {
            own::DarkSpot spot;
            switch (surfaces::spot(r, entry.callback, spot)) {
            case surfaces::SpotResult::Ready: s.spots.push_back(spot); return;
            case surfaces::SpotResult::Waiting: return;
            case surfaces::SpotResult::Unknown: break;
            }
        }
        if (role == Role::Effect || role == Role::Unread || role == Role::Spot) {
            ++s.unread;
            // There can be many of them, and one look now and then is enough to name them.
            if (reading.frame % 16 == 1) name_left_out(role == Role::Spot ? "a ground spot" : "a layer that is not read", Reader{}.ptr(entry.callback, 0), row_material(entry.callback));
            return;
        }
    }
    ++s.objects;
    const Addr callback = entry.callback, table = r.ptr(callback, 0);
    reading.places.start_row();
    const size_t draws = s.draws.size(), instances = s.instances.size();
    Outcome o = Outcome::Unsupported;
    if (!r.ok) o = Outcome::Invalid;
    else if (table == kMain + own_addresses().kMeshTable) o = mesh(r, callback, s, characters);
    else if (table == kMain + own_addresses().kPropsTable) o = props(r, callback, s);
    else if (table == kMain + own_addresses().kGrassNear || table == kMain + own_addresses().kGrassFar) o = grass(r, callback, table == kMain + own_addresses().kGrassFar, s);
    else if (table == kMain + own_addresses().kCrowdTable) {
        // They throw no shadows.
        if (reading.shadow || !own::part_enabled("crowd")) return;
        const Addr object = r.ptr(callback, 8);
        const bool shown = r.get<uint8_t>(object, 32) == 1;
        o = !shown || own_crowd(r, object, s) ? Outcome::Drawn : Outcome::Invalid;
        static std::atomic<int> told{0};
        if (r.ok && !shown && told.fetch_add(1, std::memory_order_relaxed) < 4) NXLOG_I(kTag, "a crowd is not drawn: the game has it hidden");
    }
    if (!r.ok) o = Outcome::Invalid;
    if (o == Outcome::Invalid) {
        ++s.invalid;
        reading.places.undo_row(instances, s.sun_maps);
        s.draws.resize(draws);
        s.instances.resize(instances);
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
            NXLOG_W(kTag, "an object could not be read: type main+0x%llx, mesh %d, parts %d %d", static_cast<unsigned long long>(table - kMain),
                    mem::recording_readable(callback, 32) ? *reinterpret_cast<const int32_t*>(callback + 16) : -1,
                    mem::recording_readable(callback, 32) ? *reinterpret_cast<const int32_t*>(callback + 24) : -1,
                    mem::recording_readable(callback, 32) ? *reinterpret_cast<const int32_t*>(callback + 28) : -1);
    } else if (o == Outcome::Unsupported) {
        ++s.unsupported;
        name_left_out(reading.shadow ? "shadow of a solid thing" : "a solid thing, or a part of it", table, row_material(callback));
    }
}

bool read_list(Addr list, uint32_t layer, own::Scene& s, own::Characters* characters) {
    return each_row(list, [&](Addr at) { row(at, layer, s, characters); });
}

void read_casters(Addr task, Addr inputs, Addr camera, own::Scene& s, own::Characters* characters) {
    Reader r;
    // Without the lists the sun's shadows come from the camera's list: what stands outside the view casts none.
    const auto missing = [&](const char* why, Addr a, Addr b) {
        static std::atomic<uint32_t> misses{0};
        if (const auto n = ++misses; n <= 3 || n % 1000 == 0)
            NXLOG_W(kTag, "the sun lists could not be read (%u times): %s (0x%llx, 0x%llx)", n, why, static_cast<unsigned long long>(a),
                    static_cast<unsigned long long>(b));
    };
    const auto [owner, count, absent, people, deferred] = sun_view(task, inputs, camera);
    if (people && !read_self_shadows(people, s)) {
        static std::atomic<uint32_t> failures{};
        const uint32_t n = ++failures;
        if (n == 1 || n % 300 == 0) NXLOG_W(kTag, "unreadable personal shadows in %u views, omitting missing maps", n);
    }
    if (s.self_shadows && deferred) {
        // The shadow block also carries the per-frame rotation of the sampling pattern. Without that block we keep the pattern stationary.
        Reader phase;
        const Addr holder = phase.ptr(deferred, 208);
        if (phase.ptr(holder, 0) == kMain + own_addresses().kBufferHolder) {
            const Addr ring = phase.ptr(holder, 40);
            const uint32_t side = phase.get<uint32_t>(ring, 16);
            if (side <= 1) {
                const auto range = phase.get<std::array<Addr, 2>>(ring, 24 + 16 * side);
                if (range[1] == 0x1e0) {
                    const float value = phase.get<float>(range[0], 29 * 16);
                    if (phase.ok && std::isfinite(value)) s.self_turn = value;
                }
            }
        }
    }
    if (absent) {
        s.sun_shadows = false;
        return;
    }
    if (!owner) return missing("unreadable graph or invalid sun pass", task, camera);
    if (!read_sun_layout(task, deferred, count, s.sun)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W(kTag, "no usable sun layout, fitting %u maps to the camera", count);
        s.sun.count = count;
    }
    if (count > 3 && !read_rotation(task, s.sun)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W(kTag, "no shadow update settings, alternating distant maps");
    }
    if (!read_area_limits(owner, s.sun)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W(kTag, "no size limits of the sun's maps, using the usual ones");
    }
    if (!read_people_cast(task, s.people_cast)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W(kTag, "cannot read character shadow switch, keeping character casters");
    }
    reading.scenery = own::part_enabled("world");
    if (!reading.scenery && !characters) return;
    const Addr lists = r.ptr(owner, 56);
    const auto layer = r.get<uint32_t>(owner, 136);
    if (!r.ok || !r.span(lists, count * 16)) return missing("invalid cascade table", lists, count);

    const auto start = std::chrono::steady_clock::now();
    const auto objects = s.objects, invalid = s.invalid;
    const size_t instances = s.instances.size();
    reading.shadow = true;
    reading.caster_pass = static_cast<int32_t>(layer);
    reading.gave_way = false;
    reading.places.begin(reading.frame);
    reading.people = characters ? own_character_sun(task, owner, count, *characters) : CharacterSun{};
    if (!s.people_cast) reading.people.count = 0;
    if (characters) characters->actor_pass = reading.people.count != 0;
    s.draws.swap(s.shadow_draws);
    s.draws.reserve(768);
    for (Addr i = 0; i < count; ++i) {
        reading.cascade = static_cast<uint32_t>(i);
        if (!read_list(r.ptr(lists, i * 16), layer, s, characters)) {
            if (characters) {
                characters->sun_lists = false;
                characters->meshes.resize(characters->meshes.size() - characters->sun_shapes);
                characters->sun_shapes = 0;
                characters->actor_pass = false;
            }
            ++s.invalid;
            s.draws.clear();
            s.instances.resize(instances);
            s.sun_maps.clear();
            break;
        }
    }
    s.draws.swap(s.shadow_draws);
    reading.shadow = false;
    // Main shadow and character shadow consume different layers of the same lists.
    // In the character maker all lists are valid, with only character rows.
    if (s.shadow_draws.empty()) {
        if (s.invalid != invalid || (s.objects != objects && !reading.gave_way)) missing("no usable casters, using camera draws", lists, count);
        else {
            s.empty_sun_world = true;
            static std::atomic_flag logged{};
            if (!logged.test_and_set()) NXLOG_I(kTag, "sun lists have no world casters, keeping character shadows");
        }
    }
    static std::atomic<uint64_t> ns{0};
    static std::atomic<uint32_t> reads{0};
    caster_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ns += caster_ns;
    if (const auto n = ++reads; n == 1 || n % 300 == 0)
        NXLOG_I(kTag, "sun lists: %u rows, %zu draws, %zu places, mean %.3f ms", s.objects - objects, s.shadow_draws.size(),
                s.instances.size() - instances, static_cast<double>(ns.exchange(0)) * 1e-6 / (n == 1 ? 1 : n == 300 ? 299 : 300));
    s.objects = objects;
}

// An empty scene. The lists of one that nobody holds any more are used again: their memory is large enough and already there.
std::shared_ptr<own::Scene> new_scene() {
    thread_local std::array<std::shared_ptr<own::Scene>, 6> scenes;   // more than are ever on their way to the screen
    for (auto& s : scenes) {
        if (s && s.use_count() > 1) continue;
        if (!s) return s = std::make_shared<own::Scene>();
        std::atomic_thread_fence(std::memory_order_acquire);          // after the last holder's reads
        own::Scene fresh;
        fresh.draws.swap(s->draws);
        fresh.shadow_draws.swap(s->shadow_draws);
        fresh.sun_maps.swap(s->sun_maps);
        fresh.clear_draws.swap(s->clear_draws);
        fresh.water_draws.swap(s->water_draws);
        fresh.clear_looks.swap(s->clear_looks);
        fresh.openings.swap(s->openings);
        fresh.instances.swap(s->instances);
        fresh.spots.swap(s->spots);
        fresh.materials.swap(s->materials);
        fresh.draws.clear();
        fresh.shadow_draws.clear();
        fresh.sun_maps.clear();
        fresh.clear_draws.clear();
        fresh.water_draws.clear();
        fresh.clear_looks.clear();
        fresh.openings.clear();
        fresh.instances.clear();
        fresh.spots.clear();
        fresh.materials.clear();
        *s = std::move(fresh);
        return s;
    }
    // All are held: the oldest place is given up.
    thread_local uint32_t next = 0;
    return scenes[next++ % scenes.size()] = std::make_shared<own::Scene>();
}

// The clock of what moves by itself and the wind, in the view's block of light and time (ObeliskChamber_own_lighting.cpp reads the rest).
void read_air(Addr inputs, own::Scene& s) {
    Reader r;
    const Addr holder = r.ptr(inputs, 8);
    const Addr ring = r.ptr(holder, 0) == kMain + own_addresses().kBufferHolder ? r.ptr(holder, 40) : 0;
    const auto side = r.get<uint32_t>(ring, 16);
    const Addr block = side < 2 ? r.ptr(ring, 24 + 16 * side) : 0;
    const auto time = r.get<float>(block, 40);
    const auto wind = r.get<std::array<float, 4>>(block, 176);
    const bool usable = r.ok && std::isfinite(time) && std::ranges::all_of(wind, [](float v) { return std::isfinite(v); });
    static std::atomic<uint32_t> read{0}, failed{0};
    if (usable) {
        s.time = time;
        std::ranges::copy(wind, s.wind);
        if (const uint32_t n = ++read; n == 1 || n % 3000 == 0)
            NXLOG_I(kTag, "wind %.2f towards %.2f %.2f %.2f, clock %.1f s", wind[3], wind[0], wind[1], wind[2], time);
    } else if (const uint32_t n = ++failed; n == 1 || n % 10000 == 0) {
        NXLOG_W(kTag, "no clock and no wind for what moves by itself (%u times): it stands still", n);
    }
}

// task: the pass's arguments (width, height, the list, the layer). inputs: its graph node's resources, the scene block's ring first.
// characters (optional) gets the meshes that bend.
// Where things that are in the camera's way fade out, in the view's block of settings.
void read_near_fade(Addr inputs, own::Scene& s) {
    Reader r;
    const Addr holder = r.ptr(inputs, 16);
    const Addr ring = r.ptr(holder, 0) == kMain + own_addresses().kBufferHolder ? r.ptr(holder, 40) : 0;
    const auto side = r.get<uint32_t>(ring, 16);
    const Addr block = side < 2 ? r.ptr(ring, 24 + 16 * side) : 0;
    const auto begin = r.get<float>(block, 4), end = r.get<float>(block, 8);
    static std::atomic<uint32_t> read{0}, failed{0};
    if (r.ok && std::isfinite(begin) && end >= 0 && begin > end) {
        s.near_fade[0] = begin;
        s.near_fade[1] = end;
        if (++read == 1) NXLOG_I(kTag, "what is in the camera's way fades out from %.2f to %.2f m", begin, end);
    } else if (const uint32_t n = ++failed; n == 1 || n % 10000 == 0) {
        NXLOG_W(kTag, "no distances for what fades out near the camera (%u times): it does not", n);
    }
}

bool read_scene(Addr task, Addr inputs, const own::PlantPushes& pushes, own::Scene* s, own::Characters* characters) {
    Reader r;
    s->width = r.get<uint32_t>(task, 0);
    Reader flags;   // the order of the outlines is optional for an older snapshot
    s->early_edges = (flags.get<uint8_t>(flags.ptr(task, 80), 121) & 1) != 0;
    s->height = r.get<uint32_t>(task, 4);
    const Addr list = r.ptr(task, 8);
    const auto layer = r.get<uint32_t>(task, 16);
    const Addr ring = r.ptr(r.ptr(inputs, 0), 40);
    const auto side = r.get<uint32_t>(ring, 16);
    const auto block = side < 2 ? r.get<std::array<uint64_t, 2>>(ring, 24 + side * 16) : std::array<uint64_t, 2>{};
    if (!r.ok || block[1] != kSceneUniformBytes || !r.span(block[0], kSceneUniformBytes)) return false;
    std::memcpy(s->view_projection, reinterpret_cast<const void*>(block[0] + kClipRows), sizeof s->view_projection);
    std::memcpy(s->previous_view_projection, reinterpret_cast<const void*>(block[0] + kLastClipRows), sizeof s->previous_view_projection);
    s->has_previous = true;
    // The jitter goes into the third column of the projection's first two rows. What else is there is a lens that looks aside, and stays.
    const auto side_ways = r.get<std::array<std::array<float, 4>, 2>>(block[0], kProjectionRows);
    if (!r.ok || !s->width || !s->height) return false;
    Reader owner;
    auto jitter = owner.get<std::array<float, 2>>(ring - kTemporalRing, kTemporalJitter);
    if (!owner.ok || !(std::abs(jitter[0]) <= 1 && std::abs(jitter[1]) <= 1)) {
        static std::atomic<uint32_t> unknown{0};
        if (const uint32_t n = ++unknown; n == 1 || n % 1000 == 0) NXLOG_W(kTag, "the camera's jitter was not found: the picture trembles with it (%u times)", n);
        jitter = {};
    }
    s->jitter[0] = 2 * jitter[0] / static_cast<float>(s->width);
    s->jitter[1] = -2 * jitter[1] / static_cast<float>(s->height);
    static std::atomic<uint32_t> aside{0};
    const float lens[2] = {(side_ways[0][2] + s->jitter[0]) * static_cast<float>(s->width) / 2, (side_ways[1][2] + s->jitter[1]) * static_cast<float>(s->height) / 2};
    if (std::abs(lens[0]) > 0.02f || std::abs(lens[1]) > 0.02f)
        if (const uint32_t n = ++aside; n == 1 || n % 1000 == 0) NXLOG_I(kTag, "a lens that looks aside by %.2f, %.2f pixels (%u times)", lens[0], lens[1], n);

    read_air(inputs, *s);
    read_near_fade(inputs, *s);
    s->pushes = pushes;
    caster_ns = 0;
    ++reading.frame;
    reading.shadow = reading.clear = false;
    static std::atomic<uint32_t> last_draws{0}, last_instances{0}, last_materials{0};
    s->materials.reserve(last_materials.load(std::memory_order_relaxed) + 64);
    s->draws.reserve(last_draws.load(std::memory_order_relaxed) + 64);
    s->instances.reserve(last_instances.load(std::memory_order_relaxed) + 256);
    if (own_addresses().draws_water_reflections() && own::part_enabled("surfaces")) {
        static const auto limit = surfaces::water_limit(config_get_str("fefw", "reflections", "full"));
        surfaces::read_water(task, inputs, s->surfaces.reflection, limit, own_shot());
    }
    read_layers(layer, *s);
    if (!read_list(list, layer, *s, characters) || reading.row_lost) return false;
    if (own::part_enabled("lighting")) {
        const auto left_out = [](const auto& of) { return of.unsupported + of.invalid; };
        const uint32_t things = left_out(*s), people = characters ? left_out(*characters) : 0;
        read_casters(task, inputs, list, *s, characters);
        if (characters) own_lamp_shadows(task, list, *characters);
        s->in_sun_lists = left_out(*s) - things;
        if (characters) characters->in_shadow_lists = left_out(*characters) - people;
    }
    if (own::part_enabled("capsules") && own::part_enabled("world")) capsule::read(task, inputs, *s);
    if (characters) own_character_list(task, inputs, *characters, s->self_shadows != 0);
    last_draws.store(static_cast<uint32_t>(s->draws.size()), std::memory_order_relaxed);
    last_instances.store(static_cast<uint32_t>(s->instances.size()), std::memory_order_relaxed);
    last_materials.store(static_cast<uint32_t>(s->materials.size()), std::memory_order_relaxed);
    return true;
}

own_graph::CameraCuts camera_cuts;
std::atomic<uint32_t> cuts_unread{0};   // since the log's last line about the world

// The view that a graph's argument names, if it owns the camera in this ring: the one that we read the scene with.
Addr view_with(Reader& r, Addr argument, Addr ring) {
    const Addr view = r.ptr(argument, kViewMember) - kViewMemberAt;
    return r.ptr(view, kViewTemporal) == ring - kTemporalRing && r.ok ? view : 0;
}

// The camera of this frame. The game writes it before it runs the graph.
own_graph::CameraPose camera_pose(Addr ring) {
    Reader r;
    own_graph::CameraPose p;
    const auto side = r.get<uint32_t>(ring, 16);
    const auto block = side < 2 ? r.get<std::array<uint64_t, 2>>(ring, 24 + side * 16) : std::array<uint64_t, 2>{};
    if (!r.ok || block[1] != kSceneUniformBytes) return p;
    const auto rows = r.get<std::array<float, 12>>(block[0], 0);
    const auto lens = r.get<std::array<std::array<float, 4>, 2>>(block[0], kProjectionRows);
    std::ranges::copy(rows, p.rows);
    std::ranges::copy(std::array{lens[0][0], lens[1][1], lens[0][2], lens[1][2]}, p.lens);
    p.read = r.ok;
    return p;
}

// What the game says of a picture that does not follow its last one.
void read_marks(const ::Ctx& c, uint32_t frame, own::Scene& s) {
    Reader r;
    const Addr argument = r.ptr(c.x[31], kArgumentSlot), ring = r.ptr(r.ptr(c.x[21], 0), 40);
    const bool anew = r.get<uint8_t>(argument, kAnew) != 0;
    const Addr view = view_with(r, argument, ring);
    const bool found = view != 0;
    const bool said = found && r.get<uint8_t>(r.ptr(view, kViewFrame), kFrameCut) != 0;
    const bool known = found && r.ok;        // all of it was read. Else there may have been a cut, and nothing goes on from the picture before
    const auto is = known ? camera_cuts.note(view, said, frame, camera_pose(ring)) : own_graph::CameraCuts::Is::None;
    const bool cut = is == own_graph::CameraCuts::Is::Cut;
    static std::atomic<uint32_t> cuts{0}, news{0}, unknown{0};
    if (!known) {
        if (const uint32_t n = ++unknown; n == 1 || n % 1000 == 0) NXLOG_W(kTag, "the view that belongs to the camera was not found: its cuts are not seen (%u times)", n);
    }
    if (cut)
        if (const uint32_t n = ++cuts; n == 1 || n % 50 == 0) NXLOG_I(kTag, "the game cut to another camera (%u times)", n);
    if (anew)
        if (const uint32_t n = ++news; n == 1 || n % 50 == 0) NXLOG_I(kTag, "the game started a view anew (%u times)", n);
    if (!r.ok) ++cuts_unread;
    s.cut = cut || !known;
    s.anew = anew;
    s.unblurred = is == own_graph::CameraCuts::Is::Goes;
    s.view_id = known ? view : 0;
}

}  // namespace

void own_read::own_thing(Addr callback, bool clear, own::Scene& s, int32_t caster_pass) {
    ++reading.frame;
    reading.clear = false;
    reading.shadow = caster_pass >= 0;
    reading.caster_pass = caster_pass;
    if (clear) return clear_row(callback, s, s.clear_draws);
    Reader r;
    const Addr table = r.ptr(callback, 0);
    if (table == kMain + own_addresses().kPropsTable) props(r, callback, s);
    else if (table == kMain + own_addresses().kGrassNear || table == kMain + own_addresses().kGrassFar) grass(r, callback, table == kMain + own_addresses().kGrassFar, s);
    else mesh(r, callback, s, nullptr);
    reading.shadow = false;
}

// The same as read_marks sees at the depth pass, but before the first pass runs.
own_read::ViewStart own_read::own_view_start(Addr argument, Addr inputs) {
    ViewStart start;
    guarded([&] {
        Reader r;
        const bool anew = r.get<uint8_t>(argument, kAnew) != 0;
        const Addr ring = r.ptr(r.ptr(inputs, 0), 40), view = view_with(r, argument, ring);
        const bool said = view && r.get<uint8_t>(r.ptr(view, kViewFrame), kFrameCut) != 0;
        if (r.ok && view) start = {view, anew || camera_cuts.ask(view, said, own::frame_number(), camera_pose(ring)) == own_graph::CameraCuts::Is::Cut};
    });
    static std::atomic<uint32_t> unknown{0};
    if (!start.view)
        if (const uint32_t n = ++unknown; n == 1 || n % 1000 == 0)
            NXLOG_W(kTag, "the view that belongs to the camera was not found at the start of its graph: the game's passes are called (%u times)", n);
    return start;
}

namespace {
// [gfx] own_snapshot: writes the game's memory once, at the own_snapshot_frame-th frame with own_snapshot_draws or more, for ObeliskChamber_own_offline.cpp.
void snapshot_once(const ::Ctx& c, Addr pc, size_t draws) {
    static const std::string file = config_get_str("gfx", "own_snapshot", "");
    static const int64_t frame = config_get_int("gfx", "own_snapshot_frame", 200);
    static const int64_t least = config_get_int("gfx", "own_snapshot_draws", 100);
    static std::atomic<int64_t> frames{0};
    if (file.empty() || static_cast<int64_t>(draws) < least || ++frames != frame) return;
    snapshot::Registers regs;
    std::memcpy(regs.x, c.x, sizeof regs.x);
    regs.pc = pc;
    std::string err;
    if (snapshot::write(file, regs, &err)) NXLOG_I(kTag, "the game's memory is in %s", file.c_str());
    else NXLOG_W(kTag, "no snapshot of the game's memory: %s", err.c_str());
}

int depth_list_ready(::Ctx* c, uint64_t, void*) noexcept {
    if (own::wanted()) own_read_depth(*c);
    // [gfx] own_renderer_uncalled: our scene is read, and nobody needs what the list draws. Only where no other hook waits for its turn here.
    if (!own_graph_leaves_depth() || hook_count_at(kMain + own_addresses().kDepthListReady, HookKind::Mid) != 1) return 0;
    bool left = false;
    guarded([&] { left = leave_depth_pass(*c); });
    static std::atomic<uint32_t> n{0}, not_known{0};
    if (!left) {
        if (not_known.fetch_add(1, std::memory_order_relaxed) == 0) own::say_quietly([] { NXLOG_W(kTag, "the depth pass's stack is not as it was read in its code: its list is drawn"); });
        return 0;
    }
    if (const uint32_t k = ++n; k == 1 || k % 10000 == 0) own::say_quietly([&] { NXLOG_I(kTag, "%u lists of the game's depth pass were not drawn", k); });
    return 1;
}

// Compares two readings of a scene, and tells the log of the first ones that differ.
void compare(const own::FrameScene& here, const own::FrameScene& apart) {
    std::string where;
    const uint32_t n = own::differences(here, apart, where);
    own::reading_compared(n);
    static std::atomic<uint32_t> told{0};
    if (n && told.fetch_add(1, std::memory_order_relaxed) < 50)
        NXLOG_W(kTag, "a scene read by the reading thread is not the same as read on the game's thread, in %u things: %s", n, where.c_str());
}

uint32_t g_hook = 0;
}  // namespace

std::shared_ptr<own::Reading> own_read::own_read_apart(const ::Ctx& c, const Given& given, std::shared_ptr<const own::FrameScene> same) noexcept try {
    auto ticket = std::make_shared<Ticket>();
    bool filled = false;
    const kernel::KThread* t = kernel::current_thread();
    if (!guarded([&] { filled = ticket->fill(c, t ? t->stack_top : 0); }) || !filled) return nullptr;
    ticket->given = given;
    std::function<void(const own::FrameScene&)> after;
    if (same) after = [same = std::move(same)](const own::FrameScene& read) { compare(*same, read); };
    return own::start_reading([ticket](own::Reading& r) { own_read_frame(ticket->c, ticket->given, &r.at); }, std::move(after));
} catch (...) {                              // no memory: start_reading itself says so, and what comes before it is as small
    return nullptr;
}

void own_read::own_read_depth(const ::Ctx& c) noexcept {
    // Without memory for a scene there is none for this picture. In a check the scene that was read first stays: it was given to the graph as a whole.
    try {
        const Given given = own_given(c);
        switch (own::reading_mode()) {
            case own::ReadingMode::Off: own_read_frame(c, given); break;
            case own::ReadingMode::Thread: own_graph_read([&] { return own_read_apart(c, given); }, [&] { own_read_frame(c, given); }); break;
            case own::ReadingMode::Check: {
                const bool ours = own_graph_is_ours();
                own_read_frame(c, given);
                if (ours && !own_read_apart(c, given, std::make_shared<const own::FrameScene>(own_graph_scene()))) own::reading_not_given();
                break;
            }
        }
    } catch (const std::exception& e) {
        static std::atomic<uint32_t> failed{0};
        const uint32_t n = ++failed;
        if (n == 1 || n % 1000 == 0) own::say_quietly([&] { NXLOG_W(kTag, "a scene could not be read (%u times): %s", n, e.what()); });
    }
}

namespace {
// For the log at level debug: whether the mark that the eye starts anew and a change of the sun come in the same picture. Three scenes before such a
// change and three after it, else nothing.
void tell_eye(const own::Light* light, const own::Effects* effects) {
    if (!log_enabled(LogLevel::Debug) || !light || !effects) return;
    struct Seen {
        uint64_t scene = 0, view = 0;
        uint32_t starts = 0;
        std::array<float, 3> sun = {}, target = {};
        float shift = 0;
        double step = 0;
    };
    constexpr uint64_t kAround = 3;
    static std::mutex mu;
    static std::array<Seen, kAround> last;             // by scene number
    static uint64_t scenes = 0, until = 0;
    const auto tell = [](const Seen& s, const char* what) {
        NXLOG_D(kTag, "eye, read in scene %llu: %s; view %llx, starts %u, sun %.2f %.2f %.2f, looks at %.2f %.2f %.2f, shift %.2f, step %.4f s",
                static_cast<unsigned long long>(s.scene), what, static_cast<unsigned long long>(s.view), s.starts, s.sun[0], s.sun[1], s.sun[2],
                s.target[0], s.target[1], s.target[2], s.shift, s.step);
    };
    // By more than 1 %. The day alone moves it a little every few pictures, and the log would leave out the lines that count.
    const auto jumps = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        for (size_t i = 0; i < a.size(); ++i)
            if (std::abs(a[i] - b[i]) > 0.01f * std::max(std::abs(a[i]), std::abs(b[i]))) return true;
        return false;
    };
    const own::Exposure& e = effects->exposure;
    Seen now;
    now.view = effects->view;
    now.starts = e.starts;
    std::copy_n(light->sun_color, 3, now.sun.begin());
    std::copy_n(e.position, 3, now.target.begin());
    now.shift = e.offset;
    now.step = e.step;
    const std::lock_guard<std::mutex> lk(mu);
    const Seen before = last[scenes % kAround];
    now.scene = ++scenes;
    const bool other = before.view != now.view, mark = !other && before.starts != now.starts, sun = jumps(before.sun, now.sun);
    if (before.scene && (other || mark || sun)) {
        for (uint64_t n = scenes > kAround ? scenes - kAround : 1; n < scenes; ++n)
            if (n > until) tell(last[n % kAround], "before");
        until = scenes + kAround;
        tell(now, other ? "another view" : mark && sun ? "the game's mark, and the sun changed" : mark ? "the game's mark" : "the sun changed");
    } else if (scenes <= until) {
        tell(now, "after");
    }
    last[scenes % kAround] = now;
}
}  // namespace

static std::atomic<uint32_t> shots{0};
uint32_t own_read::own_shot() { return shots; }

void own_read::own_read_frame(const ::Ctx& c, const Given& given, std::atomic<const char*>* at, bool snapshot) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto now_at = [&](const char* part) { if (at) at->store(part, std::memory_order_relaxed); };
    const uint32_t faults_before = faults();
    // Made out here: what is made inside a guarded read is lost when the read fails.
    auto characters = own::part_enabled("characters") ? std::make_shared<own::Characters>() : nullptr;
    auto s = new_scene();
    auto light = own::part_enabled("lighting") ? std::make_shared<own::Light>() : nullptr;
    reading.mirrors_missing = 0;
    reading.row_lost = false;
    reading.openings = given.effects && given.effects->rim.of_picture && given.effects->rim.amount > 0;
    if (light) (void)lamp_scratch();
    bool read = false, lit = false;
    // First and by themselves: they count also when nothing else can be read.
    const auto marks = std::make_shared<own::Scene>();
    now_at("the marks of its view");
    const bool marked = guarded([&] { read_marks(c, given.frame, *marks); });
    own_characters_begin(marks->anew || !marked);      // also when the rest is not read
    if (marked) {
        static_cast<own::SceneMarks&>(*s) = *marks;
        s->view_id = marks->view_id;
    } else {
        marks->cut = true;                   // nobody knows whether there was one, so the next picture of any view does not go on from the one before
        marks->anew = marks->unblurred = false;
        marks->view_id = 0;
    }
    if (marks->cut || marks->anew) ++shots;
    if (given.cut_short) return own::publish_lost(marks);   // already
    guarded([&] {
        now_at("the world");
        own_materials_begin();
        read = read_scene(c.x[20], c.x[21], given.pushes, s.get(), characters.get());
        s->partly = own_materials_partly();
        now_at("the light");
        if (read && light) lit = own_read_light(c, *light);
        if (lit) own_read_surroundings(c, light->surroundings);
    });
    static const bool own_cubes = config_get_bool("gfx", "own_light_cubes", true);
    if (lit && own_cubes) light->cubes = own_read_cubes(c, *light);
    now_at("the surfaces");
    if (read && own::part_enabled("surfaces")) {
        const auto reflection = s->surfaces.reflection;
        own_read_surfaces(c.x[20], c.x[21], s->surfaces, own_shot());
        surfaces::keep_water(*s, reflection);
        if (s->surfaces.reflection.enabled()) {
            static std::atomic<bool> logged{};
            if (!logged.exchange(true)) NXLOG_I(kTag, "water reflections: %zu rows, %u steps, %u/4 of each side",
                                                s->water_draws.size(), reflection.trace, reflection.resolution + 1);
        }
    }
    // A depth task by itself has no graph on its stack. A snapshot includes the graph
    // but has no dispatcher to check it. A worker only reads views without a cover.
    if (read && s->things() && !at && (snapshot || own_graph_may_hide_ground()) && !sight::capture(c.x[31], *s, characters.get()))
        return own::publish_lost(marks);
    if (faults() != faults_before) return own::publish_lost(marks);
    now_at("its end");
    if (read) {
        own::OpenView what = own::open_view(*s, characters.get(), given.effects.get());
        if (light && !lit && what == own::OpenView::Whole) what = own::OpenView::Unsure;
        // Not where a battle hides its ground: a cover needs the ground.
        own::settle_open(*s, !s->things() && own_graph_may_hide_ground() ? own::OpenView::Empty : what);
    }
    static std::atomic<uint32_t> reads{0}, failed{0}, no_sun{0}, people_only{0}, groups{0};
    static std::atomic<uint64_t> ns{0}, material_ns{0};
    material_ns += own_materials_ns();
    if (!read) {
        if (const uint32_t n = ++failed; n == 1 || n % 1000 == 0) NXLOG_W(kTag, "%s could not be read (%u times)", reading.row_lost ? "a row of the world's draw list" : "the world's draw list", n);
        return own::publish_lost(marks);
    }
    ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    if (!s->sun_shadows) ++no_sun;
    if (!s->sun_shadows && s->self_shadows) ++people_only;
    if (!s->sun_shadows && s->self_shadows > 1) ++groups;
    if (const uint32_t n = ++reads; n == 1 || n % 300 == 0) {
        const double per_frame = 1e-6 / (n == 1 ? 1 : n == 300 ? 299 : 300);
        const double before = static_cast<double>(graph_start_ns.exchange(0)) * 1e-6 / std::max(graph_starts.exchange(0), 1u);   // a graph
        NXLOG_I(kTag, "read %u objects of the %ux%u view: %zu draws, %zu instances, unsupported %u, invalid %u, see-through %zu (%u unsupported), water reflections %zu (%u unsupported), "
                "%u rows of layers that are not read, mean %.3f ms, of it %zu materials (%u drawn in part, %td fading, %u unknown names since the start) %.3f ms, settings and particles %.3f ms; "
                "views without sun shadows %u, character shadows only %u (groups %u); cuts that could not be read %u", s->objects,
                s->width, s->height, s->draws.size(), s->instances.size(), s->unsupported, s->invalid, s->clear_draws.size(), s->clear_unsupported,
                s->water_draws.size(), reading.mirrors_missing, s->unread,
                static_cast<double>(ns.exchange(0)) * per_frame + before,
                s->materials.size(), s->partly,
                std::ranges::count_if(s->materials, [](const own::Material& m) { return m.whole < 1 || m.fades_near > 0; }), own_materials_unmet(),
                static_cast<double>(material_ns.exchange(0)) * per_frame, before,
                no_sun.exchange(0), people_only.exchange(0), groups.exchange(0), cuts_unread.exchange(0));
    }
    if (!lit) light = nullptr;
    snapshot_once(c, kMain + own_addresses().kDepthListReady, s->draws.size());
    tell_eye(light.get(), given.effects.get());
    own::publish(std::move(s), std::move(characters), std::move(light), given.effects);
}

std::vector<std::string> where_now() {
    std::vector<std::string> places;
    if (!own_read::guarded([&] { places = own_read::places_in_use(Reader().ptr(kMain, g_build.play.kGraphics)); })) places.clear();
    return places;
}

void own_scene_install(uint64_t base) {
    own_read::install(base, {.keep_depth = res_keep_depth_pass});
}

void own_read::install(Addr base, const Registrations& hooks) {
    if (g_hook || own_steps_hook()) return;
    const bool renderer = own::prepare_configuration();
    const bool steps = config_get_bool("gfx", "own_step_log", false);
    if (!renderer && !steps) return;

    // prepare_configuration cleared the previous session. Remove any new hooks before reporting the refusal.
    const auto refuse = [&](own::StartProblem problem) {
        own_scene_remove();
        if (renderer) own::report_start_problem(problem);
    };
    const auto& id = game::main_build_id();
    if (!g_build.own || !g_build.build_id || own_table(id, base) != g_build.own) {
        NXLOG_W(kTag, "build %s: unknown renderer addresses or wrong main base, renderer and step log off", id.empty() ? "(not read)" : id.c_str());
        return refuse(own::StartProblem::Version);
    }
    // The standalone logger needs only the entry. A renderer requires the complete linked inventory,
    // including sites that the current choice of parts may leave unused.
    const auto& t = own_addresses();
    struct Site { uint32_t offset; HookKind kind; const char* role; };
    const Site sites[] = {
        {t.kEnter, HookKind::Inline, "graph entry"}, {t.kBefore, HookKind::Inline, "before pass"},
        {t.kAfter, HookKind::Inline, "after pass"}, {t.kLeave, HookKind::Inline, "graph return"},
        {t.kDepthListReady, HookKind::Mid, "depth"}, {t.kListReady, HookKind::Mid, "plants"}, {t.kEmitter, HookKind::Inline, "emitter"},
    };
    for (const Site& site : sites) {
        if (!renderer && site.offset != t.kEnter) break;
        if (hook_emitted(g_build.build_id, base + site.offset, site.kind)) continue;
        const auto reason = emitted_hooks_reason();
        NXLOG_W(kTag, "build %s: unverified %s %s at main+%x (%s), renderer and step log off", g_build.build_id, site.role,
                site.kind == HookKind::Mid ? "midhook" : "inline hook", site.offset,
                !emitted_hooks_supplied() ? "this program has no hook record, run Set up again" : reason.empty() ? "hook record does not match" : reason.c_str());
        return refuse(own::StartProblem::Hooks);
    }

    if (renderer) {
        g_hook = hooks.add_mid(base + t.kDepthListReady, depth_list_ready, nullptr);
        if (!g_hook) {
            NXLOG_W(kTag, "build %s: cannot register depth midhook at main+%x", g_build.build_id, t.kDepthListReady);
            return refuse(own::StartProblem::Hooks);
        }
        if (!own_passes_install(hooks) || (own::part_enabled("effects") && !own_effects_install(hooks))) return refuse(own::StartProblem::Hooks);
    }
    if (steps && !own_steps_install(hooks)) return refuse(own::StartProblem::Hooks);
    if (!renderer) return;
    if (hooks.keep_depth) hooks.keep_depth();
    own::where.store(where_now, std::memory_order_release);
    if (own::part_enabled("cover")) covers_hidden_ground.store(sight::covers, std::memory_order_release);
    own::activate_configuration();
}

// Registering a midhook succeeds even on an older lift without the corresponding function.
void own_scene_check() {
    if (!g_build.own || !fn_lookup(own_read::kMain + own_addresses().kDepthListReady)) {
        NXLOG_W(kTag, "the depth pass hook is missing from the build");
        own::cannot_start(true, own::StartProblem::Hooks);
    }
}

void own_scene_remove() {
    own_steps_remove();
    if (!g_hook) return;
    own::where.store(nullptr, std::memory_order_release);
    own_read::covers_hidden_ground.store(nullptr, std::memory_order_release);
    own_effects_remove();
    own_passes_remove();
    hook_remove(g_hook);
    g_hook = 0;
    own::stop_readings();   // queued frames can still read the configuration until the render thread stops
}

}  // namespace nxrt::games::ObeliskChamber
