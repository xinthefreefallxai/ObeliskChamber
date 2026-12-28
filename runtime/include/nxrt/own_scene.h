// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's scene: what the game wants drawn, as plain data. A game module fills it (ObeliskChamber_own_scene.cpp) and the
// Vulkan side draws it (src/gfx/own/own_renderer.h). Each part of the picture has a header of its own: own_materials.h, own_characters.h,
// own_light.h, own_effects.h. Neither NVN commands nor Vulkan handles appear here.
//
// Transforms and the camera are copied, so a scene stays valid while the game works on its next frame. Vertex and index data are given by
// address: they are large, and the game keeps them in place while a frame that uses them is on its way to the screen.
#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "nxrt/own_capsules.h"
#include "nxrt/own_characters.h"
#include "nxrt/own_crowd.h"
#include "nxrt/own_effects.h"
#include "nxrt/own_geometry.h"
#include "nxrt/own_light.h"
#include "nxrt/own_materials.h"
#include "nxrt/own_surfaces.h"
#include "nxrt/own_sight.h"

namespace nxrt::own {

// Rows of the object-to-world matrix. The layout is the storage buffer's (shaders/world.vert).
struct Instance {
    float world[12] = {};
    uint32_t material = 0;                // an id that is stable while the material lives, not an index
    uint32_t object = 0;
    uint32_t material_index = kNoMaterial;   // in Scene::materials
    uint32_t mover = 0;                   // 0: it never moves. Else it is the same thing in every frame that has this and `object` (mover_name)
    bool operator==(const Instance&) const = default;
};
static_assert(sizeof(Instance) == 64);

// An object can stand in many places, and each of its meshes is in all of them. 0: no name for it.
constexpr uint32_t kPlaces = 65536;
constexpr uint32_t mover_name(uint32_t mesh, uint32_t place) { return place < kPlaces && mesh < 0xffff ? mesh * kPlaces + place + 1 : 0; }
constexpr uint32_t place_of(uint32_t mover) { return (mover - 1) % kPlaces; }

// A thing that changes its level of detail is drawn twice for a short time, the old one and the new one, each in the dots of the picture that the other
// leaves free. left: how much of the old one there still is, 1 to 0. 0 stands for a thing that is whole.
inline uint32_t dots(float left, bool is_new) {
    return 1 + (static_cast<uint32_t>((left > 0 ? left < 1 ? left : 1.0f : 0.0f) * 65535.0f + 0.5f) << 1 | (is_new ? 1u : 0u));
}
// The dots go in sixteen steps of this share: a thing of which less is left is gone, and one of which sixteen are left has no hole.
// Draw::dots in a list of the sun: what is left of a thing whose shadow thins out with it.
constexpr float kDotStep = 0.06f;
inline uint32_t shadow_dots(float left) { return left < 16 * kDotStep ? dots(left, false) : 0; }
inline float shadow_left(uint32_t dots) { return dots ? static_cast<float>((dots - 1) >> 1) / 65535.0f : 1.0f; }

// What the game takes a thing's size for: the same along all its axes or not. Normals and tangents turn with its matrix as it is, or with that one's
// inverse. It goes by one mark for a mesh, or for all places of a model, single or in a list. Ground cover has one matrix a piece: Even.
enum class Sizes : uint8_t { Unknown, Even, Uneven };   // 1 and 2: kEven and kUneven in frame.glsl

struct Draw {
    Geometry geometry;
    uint32_t first_instance = 0;          // in Scene::instances
    uint32_t instance_count = 1;
    Bounds bounds;
    uint32_t dots = 0;                    // of all its instances. Grass only gives way to the camera where this is not 0
    Sizes sizes = Sizes::Unknown;         // Unknown: normals turn as for Uneven, and how far wind pushes a cloth goes by its matrix
    bool operator==(const Draw&) const = default;
};

// What the game says of a picture that does not simply follow its last one. It says each of them for one frame.
struct SceneMarks {
    bool cut = false;                     // another camera of the same view. The game leaves out the motion blur; we drop the old pictures too
    bool anew = false;                    // the view has no earlier pictures: a new place, another area, a new size
    bool unblurred = false;               // the game says "another camera" as it did in the picture before: it only wants no motion blur, and the camera goes on
    bool any() const { return cut || anew; }   // no last picture to go on from
};

// People who push grass and leaves aside, near the middle of the view.
struct PlantPushes {
    uint32_t count = 0;
    std::array<std::array<float, 4>, 16> points = {};   // where they stand, and how far it reaches, meters
    float corner[2] = {};                 // the lowest x and z of the square of ground, 25.6 m wide, where plants feel it
    float fades = 0, adds = 0;            // how much of the older pushes goes in this frame, 0 to 1, and how strong a new one is
    float grass = 0, leaves = 0;          // how far these bend, 1: 58 and 29 degrees for a push of 1
    uint64_t place = 0;                   // whose ground it is. In another place no footprint is left
    uint32_t number = 0;                  // of the game's frame that they belong to: they count once, however often it is drawn. 0: in each picture
    float share = 0;                      // of the older pushes that goes in 1/30 second
    double clock = 0;                     // how many of those have passed. Frames that were not drawn are made up for with it
    uint32_t emptied = 0;                 // how often the game has begun with an empty ground, as at a cut to another kind of view. Another number: once more

    // Sets fades and adds for a time, in 1/30 seconds.
    void lasts(double time) {
        fades = time > 0 ? static_cast<float>(1 - std::pow(1 - static_cast<double>(share), time)) : 0;
        adds = share > 0 ? fades / share : static_cast<float>(time);
    }
    bool operator==(const PlantPushes&) const = default;
};

struct SelfShadow {
    float clip[12] = {};                 // final projection, including the fitted view and mirrored light
    uint64_t actor = 0;                  // only a key for size hysteresis, never dereferenced
    float depth = 0;                     // native depth in metres, before fitting in the corrected axes
    float width = 0, height = 0;         // fractions of the picture after clipping, 0 if unknown
    float fade = 0;                      // toward full visibility
    bool operator==(const SelfShadow&) const = default;
    uint32_t size = 0;                   // zero for an inactive slot
};

// Frame-local sun fits. The last map covers its whole square. Earlier
// maps blend over the outer shell of their receiver sphere.
struct SunLayout {
    bool operator==(const SunLayout&) const = default;
    uint32_t count = 0;
    float clip[5][12] = {};              // three rows per map, reversed Z
    float sphere[4][4] = {};             // xyz, radius
    float normal[4] = {}, bias[4] = {}, texel[4] = {}, character_bias[2] = {};
    float inverse_fade = 0, turn = 0;    // turn: where the pattern of the spots on people is in this frame
    uint32_t rotate_from = 2;           // first map that takes turns, or five to check all every frame
    // The share of a map that a thing must cover to cast there, unless the
    // game's own list names it. These hold where the view's could not be read.
    float area[5] = {0, 0, 256.f / (2048*2048), 576.f / (2048*2048), 1024.f / (2048*2048)};
};

// The solid world, and the camera of the frame.
// A sheet of light that a swung weapon draws behind itself: lines from its root to its tip, the newest first, and what is between them. It is added to the
// picture, as bright as the game shows it. The particles' part draws it.
struct LightSheet {
    struct Line {
        float root[3], tip[3], along;
        bool operator==(const Line&) const = default;
    };
    std::vector<Line> lines;              // along: where the texture is read, u
    float across[2] = {0, 1};             // and v, at the root and at the tip
    uint32_t times = 1;                   // that it lies on itself, 1 or 2
    uint64_t picture = 0;                 // a texture, as in own_materials.h
    float color[4] = {1, 1, 1, 1};
    bool operator==(const LightSheet&) const = default;
};

struct Scene : SceneMarks {
    uint64_t view_id = 0;                 // the same in every frame of one of the game's views. 0: not known
    uint32_t width = 0, height = 0;
    float view_projection[16] = {};       // rows; clip space y up, depth 1 at the camera to 0 far away
    float jitter[2] = {};                 // how far view_projection moves the picture for the game's upscaler, in clip space
    bool has_previous = false;            // the next one was read
    float previous_view_projection[16] = {};   // of this view in the game's last frame, with that frame's jitter
    std::vector<Draw> draws;
    bool empty_sun_world = false;        // successfully read every cascade and found no world rows
    bool people_cast = true;             // character casters added after the world's near maps
    SunLayout sun;
    bool sun_shadows = true;             // false when the game explicitly clears the sun's maps
    SelfShadow personal[16];             // actor slots can have holes
    uint32_t self_shadows = 0;           // visible people with an active shadow fit
    float self_turn = 0;                 // per-frame offset of the disk filter
    std::vector<Draw> shadow_draws;       // dedicated sun list, sharing instances and materials. Empty: use camera draws
    std::vector<uint8_t> sun_maps;        // for each of `instances`, a bit for every sun map whose list names it. Shorter: none does
    std::vector<Draw> water_draws;        // the reflection layer alone, sharing instances and materials
    std::vector<Draw> clear_draws;        // see-through things, sharing instances and materials: water in no order, fog in the order that it is drawn in
    std::vector<ClearLook> clear_looks;   // of the materials that they use
    std::vector<Draw> openings;           // not to be seen: they mark where light comes in from outside (SkyRim::of_picture). Sharing instances
    std::vector<Instance> instances;
    std::vector<Material> materials;
    std::vector<Crowd> crowds;
    std::vector<LightSheet> sheets;
    std::vector<Capsule> capsules;         // contact shadows on the world, independent of sun or lamp lists
    float time = 0;                       // the game's clock for what moves by itself in the world, seconds
    float wind[4] = {};                   // its way and its strength
    PlantPushes pushes;
    float near_fade[2] = {};              // Material::fades_near: meters from the camera where it begins and where nothing is left. 0: not at all
    uint32_t clear_unsupported = 0;       // see-through things that the reader does not know how to draw yet
    uint32_t unread = 0;                  // rows of the game's list in layers that no part reads yet
    uint32_t partly = 0;                  // of the materials: of a kind that we do not know, or drawn without a part of their look
    uint32_t objects = 0;                 // rows of the game's list that belong to this view
    uint32_t unsupported = 0;             // of those, the ones the reader does not know how to draw yet
    uint32_t invalid = 0;                 // of those, the ones with data that could not be read
    uint32_t in_sun_lists = 0;            // of these two: rows of the sun's lists. They cast shadows, and need not be in the view
    SurfaceSettings surfaces;
    std::vector<DarkSpot> spots;
    std::shared_ptr<const Sight> sight;   // required for this scene, including when the field could not be drawn
    bool early_edges = false;           // the view draws the lines around people before the sky

    bool open = false;                  // without things: settle_open() said so. Else the game's picture of such a view is shown
    bool lacking = false;               // it is open, and a part of it was not read: with nothing left to be seen it is not that view

    size_t things() const { return draws.size() + clear_draws.size(); }
    bool shows() const { return things() || open; }     // there is something to draw, and what lies behind it is known
};

// All parts come from one view.
// A part other than the world is null when the game gave none for this frame.
struct FrameScene {
    std::shared_ptr<const Scene> world;   // never null, but for held and lost
    std::shared_ptr<const Characters> characters;
    std::shared_ptr<const Light> light;
    std::shared_ptr<const Effects> effects;
    uint64_t order = 0;                   // later scenes have a higher one
    SceneMarks missed;                    // of earlier frames of its view that ours was not drawn for
    SceneMarks marks() const { return {world->cut || missed.cut, world->anew || missed.anew}; }
    bool held = false;                    // the game draws no scene: it goes on showing its last picture of one, and so does ours. The rest is empty
    std::shared_ptr<const Scene> lost;    // no world, though there should be one: its reading failed. Only its view and marks are set (publish_lost)
    bool empty = false;                   // no world, because the game's scene was read and has nothing in it
    bool unsure = false;                  // no world: something is in the game's scene and nothing solid, and not all of it is known (open_view)
    bool again = false;                   // read a second time, only to compare: publish does not note its marks once more
};

// What the window shows: the game's own picture, ours, or the left half ours and the right half the game's.
enum class View : int { Game = 0, Split = 1, Own = 2 };

namespace detail {
extern std::atomic<int> g_view;           // -1: [gfx] own_renderer is off
}
inline bool enabled() { return detail::g_view.load(std::memory_order_relaxed) >= 0; }
inline View view() { const int v = detail::g_view.load(std::memory_order_relaxed); return v < 0 ? View::Game : static_cast<View>(v); }
// A scene is needed: the renderer is on and the window shows its picture.
inline bool wanted() { return detail::g_view.load(std::memory_order_relaxed) > 0; }

// [gfx] own_renderer_only: while our picture is the one shown, the game's own 3D scene is not drawn under it.
bool only();
// [gfx] own_glow_width = picture (Effects::glow_as_drawn), for the scenes that are read from now on. Any thread
bool glow_as_drawn();
void set_glow_as_drawn(bool on);
bool configured_glow_as_drawn();
// Play mode installs callbacks between these two calls, while the renderer is still off.
bool prepare_configuration();
void activate_configuration();
void disable();
void configure();                         // reads [gfx] own_renderer, own_renderer_view, own_renderer_parts and own_renderer_only. Call before the game starts
bool part_unavailable(std::string_view name);      // a part failed to initialise or to build its pipelines
bool part_enabled(std::string_view name); // [gfx] own_renderer_parts names it (or says all): world, characters, lighting, effects, particles, surfaces, smooth, capsules, crowd, cover (needs surfaces)
uint32_t failed_parts();                  // all of them, for set_failed_parts: a start that is tried again takes back what failed in it
void set_failed_parts(uint32_t bits);
void part_failed(std::string_view name);  // it could not start: part_enabled is false from now on, so nothing is read for it. Any thread
void set_view(View v);                    // no effect while the renderer is off
void cycle_view();                        // game, split, own, game ...
// Our renderer could not start: the view is the game's and nobody reads a scene for ours. false: it may start anew, and the chosen view is back. Any thread
enum class StartProblem { None, Version, Hooks, Device, Memory, Feature, Shader };   // Feature: own_card.h. Shader: the driver refused one. Device: anything else
void cannot_start(bool cannot, StartProblem problem = StartProblem::Device);
const char* start_problem();              // static text for the menus, null while there is no fallback
inline bool running() { return enabled() && !start_problem(); }
bool installation_failed();              // version or hook refusal, independent of a device retry
bool refused_for_good();                 // it is off until the program or the back end starts anew: there is a problem, and it is not the memory
void report_start_problem(StartProblem problem);   // memory shortages can clear on retry

// The render graph that the calling thread records from now on has a scene of its own: what this thread publishes goes there, and collect,
// forget_world and world_waiting mean that one. null: the scene that all threads share (no graph: offline, tests). Returns the one before.
FrameScene* scene_of_graph(FrameScene* scene);

// The game side: a finished scene with its characters, light and picture settings. The game can draw several views in a frame. The one with
// the most draws is shown.
void publish(std::shared_ptr<const Scene> scene, std::shared_ptr<const Characters> characters = nullptr,
             std::shared_ptr<const Light> light = nullptr, std::shared_ptr<const Effects> effects = nullptr);
// The same for a scene that should have been read and was not. marks: what the game said of its view, all that is known. If not even that could be read, it has a
// cut and no view. A world that is published for the same picture counts instead.
void publish_lost(std::shared_ptr<const Scene> marks);
// Of a view without a solid thing (Scene::things). Empty: nothing is in it, as while a place loads. Whole: people, a crowd, effects, marks or a sky are, as in a
// talk among stars, and all of it and what lies behind was read: a scene like any other. Unsure: not all of that is known.
// Unknown: something is in it, and not even the sky behind is known.
enum class OpenView : uint8_t { Empty, Unknown, Unsure, Whole };
OpenView open_view(const Scene& scene, const Characters* people, const Effects* effects);
// Sets Scene::open by it. Ours begins only with a view that is Whole, or has solid things. Then it stays, without what is not known, until the game cuts, begins
// another view or shows nothing: the two pictures do not take turns because of one thing that could not be read for a moment. Only while the sky is Unknown the
// game's is shown, since ours has nothing to put there. For each scene that is read, in order.
void settle_open(Scene& scene, OpenView what);
// The game's view is on, and nothing is read: a cut would go unseen.
void forget_open();
// The game's scene is finished and its menus come next: takes what was published since the last call (null when there was no world, as in a
// menu; without a world when one was lost). The thread that records the game's frame.
std::shared_ptr<const FrameScene> collect();
// What the game said of the scene's view up to this scene, and no picture of ours has followed yet: also of scenes that gave way to another one, had
// nothing to draw, or whose graph or picture came to nothing. It goes into FrameScene::missed. marks_drawn: a picture of this scene was made.
SceneMarks marks_waiting(const FrameScene& scene);
void marks_drawn(const FrameScene& scene);
// A new render graph starts: a world that no collect took is an old one.
void forget_world();
bool world_waiting();                     // a world was published and not taken yet

}  // namespace nxrt::own
