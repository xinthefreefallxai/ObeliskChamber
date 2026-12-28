// SPDX-License-Identifier: GPL-3.0-or-later
// What moved in the world (own_world_motion.h): the transforms of the last frame's scene, found again by the scene's stable names. What the wind
// moves is bent once more as it was with the last frame's clock and wind. Its instances are on the graphics card already.
#include "own_world_motion.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "own_textures.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/motion_sway.vert.inc"
#include "shaders/spv/motion_world.vert.inc"
constexpr size_t kTransform = sizeof(Instance::world);
struct Mover {                             // as in shaders/motion_world.vert
    float now[12], before[12];
    uint32_t dots, pad[3];
};
static_assert(sizeof(Mover) == 112 && sizeof(Mover::now) == kTransform);
constexpr uint32_t kShared = UINT32_MAX;   // different things have this name
constexpr uint32_t kPlain = UINT32_MAX;    // Moved::place of what does not sway

struct Winds {                             // as in shaders/motion_sway.vert; the rows of `before` follow
    struct Air { float wind[4], eye[3], time; } now, before;
    uint32_t first_material, pad[3];
};
static_assert(sizeof(Winds) == 80);

// Many materials could sway and have nothing to sway with (shaders/sway.glsl). pushed: some plants are.
bool sways(const Material& m, bool pushed) {
    switch (m.sway) {
        case Sway::None: return false;
        case Sway::Cloth: return m.extra[0] != 0 && m.extra[1] != 0;
        case Sway::Leaf: return m.extra[7] != 0 || (pushed && m.extra[8] != 0);
        case Sway::Grass: return m.extra[4] != 0 || m.extra[12] != 1 || m.extra[13] > 0.5f || pushed;
        case Sway::Soft: case Sway::Pieces: case Sway::Melted: break;   // their draws are left out (Item::baked)
    }
    return false;
}
// Empty rows say that it was not there (was_there in shaders/motion_vertex.glsl).
void put_before(void* to, const float* rows) {
    if (rows) std::memcpy(to, rows, kTransform);
    else std::memset(to, 0, kTransform);
}
Winds::Air air_of(const Scene& s, const float* eye) {
    Winds::Air a;
    std::memcpy(a.wind, s.wind, sizeof a.wind);
    std::memcpy(a.eye, eye, sizeof a.eye);
    a.time = s.time;
    return a;
}
}  // namespace

bool WorldMotion::init(const Shared& shared) {
    shared_ = &shared;
    textures_ = shared.textures;
    constexpr VkFormat kNone = VK_FORMAT_R32G32B32A32_SFLOAT, absent[] = {kNone, kNone, kNone};
    const bool ok = movers_.init(shared, kMotionWorldVert, sizeof kMotionWorldVert, std::span(absent, 1), 1) &&
           swaying_.init(shared, kMotionSwayVert, sizeof kMotionSwayVert, absent, 5) &&
           shared.dev->create_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &none_, "own unpushed plants") == VK_SUCCESS && none_.mapped;
    if (!ok) return false;
    std::memset(none_.mapped, 0, 64);
    shared.dev->flush_buffer(none_);
    return true;
}

void WorldMotion::shutdown() {
    movers_.shutdown();
    swaying_.shutdown();
    if (none_) shared_->dev->destroy_buffer(none_);
    none_ = {};
}

void WorldMotion::prepare(const Context& c, std::span<const WorldShadows::Item> items, Instance* sorted, const gfx::Buffer& instances,
                          uint32_t first_material, const PushMaps& pushes) {
    moved_.clear();
    bent_.clear();
    sway_items_.clear();
    if (!c.motion) return;
    instances_ = &instances;
    first_material_ = first_material;
    pushes_ = pushes;
    const Scene& scene = *c.scene->world;
    const Scene* before = c.before && filled_ + 1 == c.number ? c.before->world.get() : nullptr;
    const ByKey<uint32_t>& last = places_[current_];
    current_ ^= 1;
    filled_ = c.number;
    ByKey<uint32_t>& places = places_[current_];
    size_t named = 0;
    for (const WorldShadows::Item& item : items) named += item.count;
    places.clear(named);
    bool gathered = false;
    const auto stood = [&](uint64_t key) {             // whichever mesh of the object was in that place
        const auto placed = [](uint64_t k) { return (k >> 32 << 32) | (place_of(static_cast<uint32_t>(k)) + 1); };
        if (!std::exchange(gathered, true)) {
            stood_.clear(last.size());
            last.each_key([&](uint64_t k) { stood_.add(placed(k)); });
        }
        return stood_.find(placed(key)) != nullptr;
    };
    // Returns whether it moved or is new. place: Moved::place. New is what has a name and stands where its object had nothing in the last frame. A level of
    // detail has no name of its own, and another mesh in a place that had one counts as standing still.
    const auto look = [&](uint32_t i, const Geometry& g, uint32_t place, uint32_t dots) {
        const Instance& now = scene.instances[i];
        if (!now.mover) return false;
        const uint64_t key = uint64_t{now.object} << 32 | now.mover;
        bool fresh = false;
        uint32_t* here = places.add(key, &fresh);
        if (!here) return false;
        if (fresh) *here = i;
        else if (*here == kShared || std::memcmp(scene.instances[*here].world, now.world, kTransform)) *here = kShared;
        const uint32_t* was = before ? last.find(key) : nullptr;
        if (!before || *here == kShared) return false;
        if (was ? *was == kShared || !std::memcmp(before->instances[*was].world, now.world, kTransform) : stood(key)) return false;
        (place == kPlain ? moved_ : bent_).push_back({key, &g, now.world, was ? before->instances[*was].world : nullptr, place, dots});
        return true;
    };
    // While the clock stands still, as in a pause, so does everything that hangs in the wind.
    Winds::Air airs[2] = {};
    if (before) {
        airs[0] = air_of(scene, c.uniforms->eye);
        airs[1] = air_of(*before, c.eye_before);
    }
    const bool blows = std::memcmp(&airs[0], &airs[1], sizeof airs[0]) != 0, pushed = pushes.now || pushes.before;
    for (const WorldShadows::Item& item : items) {
        if (item.baked) continue;             // its mesh is not where its picture is. The game leaves their own movement out too
        const Geometry& g = scene.draws[item.draw].geometry;
        const uint32_t material = scene.instances[item.first].material_index;    // one for all instances of a draw
        const bool sway = before && sorted && material < scene.materials.size() && sways(scene.materials[material], pushed);
        // A card turns with the camera, also when that stays in its place.
        bool drawn = blows || (sway && scene.materials[material].sway != Sway::Cloth && (pushed || scene.materials[material].extra[13] > 0.5f));
        for (uint32_t k = 0; k < item.count; ++k) {
            drawn = look(item.first + k, g, sway ? item.base + k : kPlain, scene.draws[item.draw].dots) || drawn;
            if (sway) sorted[item.base + k].mover = 0;
        }
        if (!sway || !drawn) continue;
        // The draws are sorted by geometry.
        if (!sway_items_.empty() && sway_items_.back().first + sway_items_.back().count == item.base && *sway_items_.back().geometry == g)
            sway_items_.back().count += item.count;
        else
            sway_items_.push_back({&g, {&g.position, &g.normal, &g.uv2}, item.count, item.base});
    }
    // A later thing can turn out to have the name of an earlier one.
    for (std::vector<Moved>* list : {&moved_, &bent_}) std::erase_if(*list, [&](const Moved& m) { return *places.find(m.key) == kShared; });
    for (uint32_t k = 0; k < bent_.size(); ++k) sorted[bent_[k].place].mover = k + 1;
}

void WorldMotion::draw(Context& c, VkDescriptorSet motion) {
    const Scene& scene = *c.scene->world;
    if (c.water_motion) {
        if (!items_.empty()) c.stats.movers += movers_.draw(c, motion, items_);
        if (!sway_items_.empty()) c.stats.swaying += swaying_.draw(c, motion, sway_items_);
        return;
    }
    items_.clear();
    const VkDeviceSize bytes = moved_.size() * sizeof(Mover);
    if (auto* to = moved_.empty() ? nullptr : static_cast<Mover*>(movers_.memory(c, bytes))) {
        for (const Moved& m : moved_) {
            std::memcpy(to->now, m.now, kTransform);
            put_before(to->before, m.before);
            to++->dots = m.dots;
            if (!items_.empty() && items_.back().geometry == m.geometry) ++items_.back().count;
            else items_.push_back({m.geometry, {&m.geometry->position}});
        }
        movers_.buffer(c, 0, 0, bytes);
        c.stats.movers += movers_.draw(c, motion, items_);
    }
    if (sway_items_.empty()) return;
    const VkDeviceSize size = sizeof(Winds) + std::max<size_t>(bent_.size(), 1) * kTransform;
    auto* to = static_cast<uint8_t*>(swaying_.memory(c, size));
    if (!to) { sway_items_.clear(); return; }
    const Winds winds = {air_of(scene, c.uniforms->eye), air_of(*c.before->world, c.eye_before), first_material_, {}};
    std::memcpy(to, &winds, sizeof winds);
    for (size_t k = 0; k < bent_.size(); ++k) put_before(to + sizeof winds + k * kTransform, bent_[k].before);
    swaying_.buffer(c, 0, 0, VK_WHOLE_SIZE, instances_);
    swaying_.buffer(c, 1, 0, VK_WHOLE_SIZE, &textures_->material_list(c));
    swaying_.buffer(c, 2, 0, size);
    swaying_.buffer(c, 3, 0, VK_WHOLE_SIZE, pushes_.now ? pushes_.now : &none_);
    swaying_.buffer(c, 4, 0, VK_WHOLE_SIZE, pushes_.before ? pushes_.before : &none_);
    c.stats.swaying += swaying_.draw(c, motion, sway_items_);
}

}  // namespace nxrt::own
