// SPDX-License-Identifier: GPL-3.0-or-later
// What our own renderer's readers on the game's side share ([gfx] own_renderer, update 131072): checked reads and the structures of a mesh.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "ObeliskChamber_build.h"
#include "nvn/nvn_core.h"
#include "nxrt/hooks.h"
#include "nxrt/memory.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"
#include "nxrt/write_watch.h"

namespace nxrt::games::ObeliskChamber {
namespace own_read {
using Addr = uint64_t;
inline constexpr Addr kMain = mem::kMainBase;
inline constexpr uint32_t kMaxSceneDraws = 1u << 16, kMaxSceneInstances = 1u << 18;   // far above any scene. More is misread data

// Attribute locations of the game's vertex shaders for the world.
enum : unsigned { kPosition = 0, kNormal = 1, kTangent = 2, kUv = 3, kUv2 = 4 };

// Only the immutable mappings in own_offline may cache permission checks.
inline bool (*snapshot_span)(Addr, uint64_t) = nullptr;

inline std::atomic<uint64_t> graph_start_ns{0};   // reading at the start of the graphs since the last line of the log about the world
inline std::atomic<uint32_t> graph_starts{0};     // ... and how many graphs that was
inline thread_local uint64_t caster_ns = 0;   // last read on this thread, for the offline measurement

// Which blocks of memory may be read whole, for a short reading that asks for many things in few blocks. Where the graphics card has written near by, each
// question goes through all memory that is watched for that. An answer is good for one reading (start() forgets all), and until the game gives heap memory
// back or the card has written something new (changes(), a number that only grows). It can still be too late for a change that is just going on, and it does
// not see all others: so each use lies in a guarded(), for memory that is gone, and the watch brings back what the card has written.
class Asked {
public:
    static constexpr uint64_t kBlock = 64 * 1024;      // as the watch counts them (mem::kAllocGranularity)
    static uint64_t changes() { return mem::heap_epoch() + mem::ww::guard_epoch(); }
    void start() { ++reading_; }
    // True: all of it lies in blocks that ask(address, bytes) said yes to. False says nothing: the block as a whole may not, but a part of it may.
    // now: changes(), taken before.
    template<class F> bool holds(Addr at, uint64_t bytes, uint64_t now, F ask) {
        if (!at || !bytes || bytes > kBlock || at > UINT64_MAX - bytes) return false;
        if (std::exchange(changes_, now) != now) start();
        for (Addr block = at / kBlock; block <= (at + bytes - 1) / kBlock; ++block) {
            Entry& e = entries_[block % kSize];
            if (e.block != block || e.reading != reading_) e = {block, reading_, ask(block * kBlock, kBlock)};
            if (!e.good) return false;
        }
        return true;
    }
private:
    static constexpr size_t kSize = 512;               // a reading of a full street needs 90
    struct Entry { Addr block = 0; uint64_t reading = 0; bool good = false; };
    std::array<Entry, kSize> entries_;
    uint64_t reading_ = 1, changes_ = 0;
};

// Reads through checked spans. A failed check leaves the reader failed, so one test at the end of a group is enough.
class Reader {
public:
    bool ok = true;
    bool span(Addr at, uint64_t bytes) {
        ok = ok && at && bytes && at <= UINT64_MAX - bytes && (snapshot_span ? snapshot_span(at, bytes) : mem::recording_readable(at, bytes));
        return ok;
    }
    template<class T> T get(Addr base, uint64_t offset) {
        T v{};
        const Addr at = base + offset;
        if (base && at >= base && at % alignof(T) == 0 && span(at, sizeof(T))) std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(T));
        else ok = false;
        return v;
    }
    Addr ptr(Addr base, uint64_t offset) { return get<Addr>(base, offset); }
    // The GPU address of an NVNbuffer, which is a host address (nvn_core.h, MemoryPool::gpu_base).
    Addr buffer(Addr object, uint64_t bytes) {
        const auto d = get<nvn::be::BufferData>(object, 0);
        ok = ok && d.magic == nvn::be::BufferData::kMagic && d.address && bytes <= d.size;
        return ok ? d.address : 0;
    }
};

// Runs a hook's whole reading. span() checks memory but does not hold it: the game can give it back before it is read. Such a read ends f, and
// what f had made is lost (its destructors do not run: f must hold no lock while it reads, and what is large is made outside). False then, and it is logged.
bool guarded(void (*f)(void*), void* arg);
template<class F> bool guarded(F f) {
    return guarded([](void* p) { (*static_cast<F*>(p))(); }, &f);
}
// How often guarded has ended a read on this thread. A thing that we do not know is left out of the scene; a read that was cut short makes all of the scene
// doubtful, so who puts one together compares this from before and after.
uint32_t faults();

// The FNV-1a hash of one of the game's strings (the standard library's, 24 bytes). 0: over 22 letters, those are kept elsewhere.
inline uint64_t string_hash(const std::array<uint8_t, 24>& s) {
    if ((s[0] & 1) || s[0] > 44) return 0;
    uint64_t hash = 0xcbf29ce484222325;
    for (int i = 1; i <= s[0] / 2; ++i) hash = (hash ^ s[i]) * 0x100000001b3;
    return hash;
}

// A level of detail of a mesh, and how it is drawn (own::Draw::dots).
constexpr int kNoPart = -2;                            // one that is not drawn
struct Level { int32_t part = kNoPart; uint32_t dots = 0; };
// What to draw of a thing that has one level and gets another. left: how much of the old one there still is, below 0 when nothing changes softly.
inline std::array<Level, 2> own_levels(int32_t old_part, int32_t new_part, float left) {
    if (old_part == new_part || left < 0) return {{{old_part == kNoPart ? new_part : old_part, 0}, {}}};
    return {{{left > 0 ? old_part : kNoPart, own::dots(left, false)}, {left < 1 ? new_part : kNoPart, own::dots(left, true)}}};
}

// A shadow has one level at a time, without dots: the one that there is more of.
inline int32_t shadow_level(int32_t old_part, int32_t new_part, float left) { return left > 0.5f ? old_part : new_part; }

// Calls f with the address of each row of one of the game's lists of things to draw, 80 bytes each: those in its pages, then the single ones.
// False: the list is not as we know it, and some may have come before that was seen.
constexpr uint32_t kMaxRows = 65536, kRowsPerPage = 256, kRowBytes = 80;
template<class F> bool each_row(Addr list, F f) {
    Reader r;
    const auto paged = r.get<uint32_t>(list, 72);
    const Addr extra = r.ptr(list, 24), extra_end = r.ptr(list, 32);
    if (!r.ok || paged > kMaxRows || extra_end < extra || (extra_end - extra) % 8 || (extra_end - extra) / 8 > kMaxRows - paged) return false;
    if (paged) {
        const Addr pages = r.ptr(r.ptr(list, 0), 0);
        for (uint32_t i = 0; i < paged; i += kRowsPerPage) {
            const Addr page = r.ptr(pages, 24 * (i / kRowsPerPage));
            if (!r.ok || !page) return false;
            for (uint32_t j = 0; j < std::min(kRowsPerPage, paged - i); ++j) f(page + kRowBytes * j);
        }
    }
    for (Addr at = extra; at + 8 <= extra_end; at += 8) {
        const Addr element = r.ptr(at, 0);
        if (!r.ok) return false;
        f(element);
    }
    return true;
}

// An id that is stable while the object lives.
inline uint32_t short_id(Addr a) { return static_cast<uint32_t>((a >> 4) ^ (a >> 36)); }

// One attribute of a geometry object as the draw reads it. Empty: the mesh does not have it.
own::Attribute read_attribute(Reader& r, Addr geometry, Addr streams, uint32_t stream_count, unsigned location);
// The mesh `part` (a level of detail) of a model part's renderer object. False: a kind of mesh we do not draw yet, or r failed.
bool read_geometry(Reader& r, Addr renderer, int32_t part, own::Geometry& g);
// For a mesh that pictures move (own::by_pictures), after read_geometry: the second uv, the pivot and what else has another place in it. False: it cannot be drawn.
bool read_moved_geometry(Reader& r, Addr renderer, own::Sway sway, own::Geometry& g);
// The renderer object of a model's mesh.
Addr mesh_renderer(Reader& r, Addr model, int32_t index);
Addr place_material(Addr owner, int32_t look, int32_t number);   // owner: of a model that stands in many places
// A mesh with a skeleton buffer bends with its bones.
bool bends(Reader& r, Addr renderer);
// The world matrix of a shape's own uniform block. rings: one 72-byte entry per frame in flight. 0: not readable.
Addr shape_transform(Reader& r, Addr rings, uint32_t frame);

constexpr uint32_t kTaskGraph = 32;                    // the graph's address lies so far before the depth pass's task

// The hook at the depth pass: reads the frame's scene from its registers and publishes it. Also run offline (ObeliskChamber_own_offline.cpp).
// given: what was read at the graph's start, all of it at the start of this very graph and none of it from another one.
// Where a read of any part is cut short, there or here, the whole scene is lost and the last good picture stays, whichever thread reads. at: gets the part it is at (own::Reading::at).
struct Given {
    own::PlantPushes pushes;                           // who pushes plants aside
    std::shared_ptr<const own::Effects> effects;       // the settings of its view, the default ones when they are of a kind that is not read. Null: that part is off, or cut_short
    uint32_t frame = 0;                                // own::frame_number() then
    bool cut_short = false;                            // a read of any of them was, here or at the graph's start. Or nobody saw that start
};
Given own_given(const ::Ctx& c);                       // at the depth pass, on the thread that records the graph (_own_effects.cpp)
void own_read_frame(const ::Ctx& c, const Given& given, std::atomic<const char*>* at = nullptr, bool snapshot = false);
uint32_t own_shot();                                   // another number after each cut and new view that own_read_frame saw, also when it read nothing else
// The hook itself: reads as [gfx] own_reading_thread says. Never throws: without memory for a scene there is none.
void own_read_depth(const ::Ctx& c) noexcept;
// [gfx] own_reading_thread: the same, but by the thread of nxrt/own_reading.h. What lies on the stack is copied before this returns; the rest stays as it is up to
// the end of the game's frame. Null: the stack is not as expected or there is no memory, nothing was started. same: this scene as it was read here. Both are compared then, for the log.
std::shared_ptr<own::Reading> own_read_apart(const ::Ctx& c, const Given& given, std::shared_ptr<const own::FrameScene> same = nullptr) noexcept;
bool own_read_light(const ::Ctx& c, own::Light& l);
// _own_surroundings.cpp: the boxes of a place that have light of their own from all around. Nothing is set when they cannot be read.
void own_read_surroundings(const ::Ctx& c, own::Surroundings& s);
// The light cubes of a place and its rooms by number, as Surroundings names them. The game has them in a tree of the standard library's: left, right, parent,
// colour, then the number and the cubes' owner.
inline constexpr uint32_t kMaxCubePlaces = 64;
struct CubePlace {
    uint32_t number = 0;
    uint64_t diffuse = 0, mirrored = 0;
};
struct CubePlaces {
    std::array<CubePlace, kMaxCubePlaces> list;
    uint32_t count = 0, pairs = 0;         // identified rooms, and the ones with both cubes ready
    uint64_t size = 0;                     // what the place says that it has
    bool whole = false;                    // every one of them was looked at
};
void read_cube_places(Addr environment, CubePlaces& out);
// _own_cubes.cpp: what our own light cubes of these surroundings are made from ([gfx] own_light_cubes). After the two above, and not inside a guarded().
// Null: it could not be read, and the game's cubes are taken. A room that could not be read is not in it.
std::shared_ptr<const own::LightCubes> own_read_cubes(const ::Ctx& c, const own::Light& l);
bool own_read_cube_light(Addr environment, Addr settings, own::LightCubes& out);   // _own_effects.cpp: all of it but the hour and the rooms

// ---- The other parts ---------------------------------------------------------------------------------------------------------
// _own_materials.cpp: the look of a mesh, from its material object. Adds it to `out` on first use in a frame and returns its index there.
// colors: for a list of characters, gets their colours at the same index.
uint32_t own_material(Addr material, std::vector<own::Material>& out, std::vector<own::CharacterColors>* colors = nullptr);
// Before a frame's first own_material, on the same thread: starts new lists and checks the last frame's materials for changes.
void own_materials_begin();
// How much is left of the old level of detail while a thing with this material changes it, 1 to 0. For a material that own_material gave a number in
// this frame. 1 as well for one that cannot change softly.
float own_material_left(Addr material);
// What a list of shadow casters needs of a material. pass: the number of the game's pass for that list. A material that cannot be read leaves r failed.
struct CasterLook {
    bool shaped = false;                  // its shape is not only in its mesh: it has holes, or pictures or the wind move it
    float left = 1;                       // how much of the shadow there is while the thing fades
};
CasterLook own_caster_look(Reader& r, Addr material, int32_t pass);
// How a see-through surface with a material that own_material gave a number in this frame is drawn. False: not known.
bool own_clear_look(Addr material, own::ClearLook& out);
// For the log, so that a material we do not know can be found: the hashes of the names of its look and of its definition, 0 if not readable.
struct MaterialKind { uint64_t look = 0, definition = 0; };
MaterialKind own_material_kind(Addr material);
uint32_t own_materials_partly();   // this frame's materials of the solid world that are not drawn as in the game: unknown, or without a part of their look
uint32_t own_materials_unmet();    // textures and numbers of the game's materials that we have never met, since the start. The log has their names
uint64_t own_materials_ns();   // the time that reading and checking took since the last call
// Null in the game. own_offline sets it to learn which NVNtexture object is behind a handle that own_material reads.
extern void (*own_texture_seen)(uint64_t handle, Addr texture);
// The same for how a particle's texture goes on beyond its edge, which the handle's sampler does in the game. 0: mirrored, 1: again, 2: its edge.
extern void (*own_wrap_seen)(uint64_t handle, uint8_t across, uint8_t down);

// _own_characters.cpp. Before a scene's first mesh that bends, on the same thread. anew: own::SceneMarks.
void own_characters_begin(bool anew);
// _own_characters.cpp: a mesh that bends, met in the world's draw list. False: it is not drawn and `out` has no more meshes. A failed read leaves r failed.
struct BendingMesh {
    Addr model = 0, renderer = 0;
    int32_t index = 0, part = 0;
};
// next: the part (level of detail) that it gets, mesh.part when it keeps that. Either can be kNoPart.
bool own_bending_mesh(Reader& r, const BendingMesh& mesh, int32_t next, own::Characters& out);
// The same for a map of the sun, where it has one level at a time (shadow_level). True as well when that is none.
bool own_bending_shadow(Reader& r, const BendingMesh& mesh, int32_t next, uint32_t cascade, int32_t pass, own::Characters& out);

// The character shadow pass visits a different layer in the same lists as the world.
struct CharacterSun {
    uint32_t layer = UINT32_MAX, count = 0;
};
CharacterSun own_character_sun(Addr task, Addr owner, uint32_t count, own::Characters& out);
// pass: as for own_caster_look.
void own_sun_actor(Addr callback, uint32_t cascade, int32_t pass, own::Characters& out);
bool own_sun_shape(Reader& r, const BendingMesh& mesh, uint32_t cascade, int32_t pass, bool scenery, own::Characters& out);
// After the sun's: who throws a shadow from the lamps that the game picked. Without the lists there are none, and the lamps shine as ever.
void own_lamp_shadows(Addr task, Addr camera, own::Characters& out);

// Other meshes from the character pass of this same view, reached from the world's depth task.
bool own_receives_self(Addr material);
void own_character_list(Addr task, Addr inputs, own::Characters& out, bool self_shadows = false);

// _own_sheet.cpp: the light behind a swung weapon, a mesh in the effects' layer. False: it is something else, or not as we know it, and why, a fixed text.
struct LightSheetMesh { Addr model = 0, renderer = 0; };
bool own_light_sheet(Reader& r, const LightSheetMesh& mesh, own::LightSheet& to, const char** why = nullptr);
// _own_materials.cpp: its texture and colour. False: it is not the material of such a sheet.
bool own_light_sheet_look(Addr material, own::LightSheet& to);

// _own_crowd.cpp: the flat people that one object of the game's holds. False: they could not be read.
bool own_crowd(Reader& r, Addr object, own::Scene& s);

// _own_effects.cpp reads picture settings at its own hook.
struct Registrations {
    decltype(&hook_add_inline) add_inline = hook_add_inline;
    decltype(&hook_add_mid) add_mid = hook_add_mid;
    void (*keep_depth)() = nullptr;
};
void install(Addr base, const Registrations& hooks);
bool own_steps_install(const Registrations& hooks);
void own_steps_remove();
bool own_effects_install(const Registrations& hooks = {});
void own_effects_remove();
uint32_t own_effects_hook();

// The hook at the start of a render graph's execution: reads the picture's settings when the graph draws the 3D scene, and keeps them for its
// depth pass. Also run offline. Reads nothing when the part is off. When a read of any of them is cut short (the sky's light and the particles too), all of this graph's scene is lost.
void own_read_effects(Addr graph, Addr argument);
void own_left_to_the_game(int64_t ago = 0);            // instead of it while the game's own picture is wanted: since `ago` ns
void own_keep_pushes(Addr graph, const own::PlantPushes& p);   // after it, for the same graph: who pushes plants aside in it
void own_graph_over(Addr graph);                       // it ended or was given up, on its own thread: what was read at its start goes
// _own_particles.cpp: the particles that the graph's view shows. argument: the graph's, settings: the frame's. Null: they cannot be read.
std::shared_ptr<const own::Particles> own_read_particles(Addr argument, Addr settings);
size_t own_particle_kinds_kept();                      // for the tests. All bits set: their order does not hold as many
// _own_moves.cpp: the particles that the game moves on the GPU, once ours moves them instead. All but install and remove: one thread at a time.
// Before a frame's first own_move: whether ours does it in this frame.
bool own_moves_begin();
// What moves an emitter's particles, from its resource, and with the table that some need. Null: ours cannot do it.
std::shared_ptr<const own::ParticleForces> own_forces(Reader& r, Addr resource, uint8_t follow, bool world_pull);
std::shared_ptr<const own::ParticleForces> own_forces_with_table(std::shared_ptr<const own::ParticleForces> forces);
// Adds an emitter to Particles::moves. The game leaves its own step out from then on. move: its number there, or kNoMove: it has no particles.
// capacity: as many places as the caller has counted for it. False: it could not be read, or has more of them by now.
bool own_move(Addr emitter, uint32_t capacity, uint32_t kind, const own::ParticleAxes& axes, own::Particles& out, uint32_t& move, bool* dark = nullptr);
bool own_by_way(const uint8_t* block);   // whether an emitter's settings stretch its particles or face them along their way (_own_particles.cpp)
// Whether its particles took some of the colour or the alpha of what set them free.
bool own_tinted(const uint8_t* emitter, const uint8_t* block);
void own_move_starts(Addr emitter);   // it has no particles yet, perhaps once more
size_t own_moves_end();        // after the last. How many emitters ours has
uint64_t own_moves_left_out();   // steps of the game since the last call
extern bool own_moves_forced;  // for tests: ours moves them whatever the settings say
bool own_moves_install(const Registrations& hooks);
void own_moves_remove();

// Hidden ground (Own::TaskSightMapRender): a battle in which the game covers what the player's units do not see is the game's picture, whole. The part that
// covers it in ours lifts that by putting its function here. It is called on the game's thread before the graph runs, with the node of that pass, and its
// true is a promise for this frame: all of the cover was read and is in the scene that own::collect gives for this graph, and where drawing it fails the
// whole of ours fails (Renderer::record gives nothing). False, whatever the reason: this frame is the game's.
inline std::atomic<bool (*)(Addr node)> covers_hidden_ground{nullptr};

// _own_passes.cpp, for the depth pass's hook. Whether the graph that is recorded now may have our picture, and has no Reading yet: then its scene may be read apart.
bool own_graph_is_ours();
bool own_graph_may_hide_ground();
// Reads the scene of the depth pass that is being recorded. here: at once. apart: on the reading thread; null: it cannot. Only the first depth pass of a graph goes
// there. When another one comes, the first is waited for and counts as read here, so that the one with more in it wins as always.
void own_graph_read(const std::function<std::shared_ptr<own::Reading>()>& apart, const std::function<void()>& here);
own::FrameScene own_graph_scene();                               // what was published for that graph and not taken yet
struct ViewStart { Addr view = 0; bool anew = false; };           // anew: a cut (own_graph::CameraCuts), or it has no earlier pictures. view 0: it could not be read
// _own_scene.cpp. argument: the graph's for its passes. inputs: where the depth pass's node has its inputs. Good from the graph's start on. The log counts those that
// cannot be read, or whose view does not own the camera of that pass.
ViewStart own_view_start(Addr argument, Addr inputs);
// _own_scene.cpp. One thing of the camera's list alone, a solid or a see-through one. For the tests.
void own_thing(Addr callback, bool clear, own::Scene& s, int32_t caster_pass = -1);   // caster_pass: as in a list of the sun
bool own_graph_leaves_depth();                                   // the depth pass that is being recorded need not draw: its graph leaves out the passes that only draw, and the render thread knows

// _own_passes.cpp: marks where our picture goes in the game's frame. False: a hook could not be set, and none is.
bool own_passes_install(const Registrations& hooks = {});
void own_passes_remove();
uint32_t own_steps_hook();                       // _own_steps.cpp: the hook for [gfx] own_step_log
}  // namespace own_read
void own_scene_remove();
}  // namespace nxrt::games::ObeliskChamber
