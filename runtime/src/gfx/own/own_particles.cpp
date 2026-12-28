// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's particles part (nxrt/own_particles.h): fire, smoke, splashes, magic, weather. They are drawn after the fog, over the
// finished scene, in the game's order: pass by pass, effect by effect from the farthest to the nearest, emitter by emitter, and an emitter's particles
// as its settings say, mostly as they are. Neighbours in that order that have the same shape and states are one instanced draw, whatever their
// textures are.
//
// The CPU finds where each particle is, leaves out those that cannot be seen and puts the rest in order. Everything else follows from their age in
// shaders/particles.vert and particles.frag. What the GPU reads is written once, straight to where it reads it.
#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <optional>
#include <thread>
#include <utility>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_trace.h"
#include "own_orders.h"
#include "own_particle_motion.h"
#include "own_particle_way.h"
#include "own_pipelines.h"
#include "own_sky.h"
#include "own_smooth.h"
#include "own_textures.h"

namespace nxrt::own {
extern bool particles_beside_for_test;   // own_renderer.h

namespace {
constexpr const char* kTag = "own";
#include "shaders/spv/particles.frag.inc"
#include "shaders/spv/particles.vert.inc"
#include "shaders/spv/particles_floor.frag.inc"

// As shaders/particles.glsl has them.
struct GpuEmitter { float color[2][4], size[3]; uint32_t look; float fade, ends[2]; uint32_t facing; float place[3], share, near_by[3], went, moved[4]; };
struct GpuParticle { float place[3], age, way[3], life, random[4], size[3]; uint32_t emitter; float turn[3]; uint32_t axes; };
struct GpuAxes { struct { float axis[3]; uint32_t tint; } of[3]; };   // tint: a particle's own, red and green, blue and alpha, and in the third its depth
static_assert(sizeof(GpuEmitter) == 112 && sizeof(GpuParticle) == 80 && sizeof(GpuAxes) == 48 && sizeof(ParticleMesh::Vertex) == 40 && sizeof(BandPoint) == 64);
struct Push { float right[4], up[4], effect_color[4], to_scene[4], to_stored[3][4], focus[2], time; uint32_t people; };
static_assert(sizeof(Push) == 128);                    // all that every GPU has

constexpr float kMostSteps = 3;                        // of its own, too: a picture may come after several of them
constexpr float kRunsFrom = 1.0f / 32;                 // pixels from one picture to the next. What goes less than that counts as standing still
constexpr float kLongestStep = 8;                      // of an emitter's time from one picture to the next. More, or less than none: it is another emitter
constexpr uint32_t kSquare = 6;                        // its vertices, the first in the mesh buffer
constexpr uint64_t kWorthOther = 40'000;               // nanoseconds that placing took in the last frame, from which on another thread does it
// A mesh that takes light and has layers is drawn and cut in this many pieces, in the order of its triangles: one each, but for the largest and for crowds.
constexpr uint32_t kMostPieces = 64, kMostPiecesOfAll = 256;    // of a particle, of a picture
constexpr uint64_t kMeshAge = 600;                     // frames for which a mesh that is not drawn keeps its place
constexpr VkDeviceSize kMostMeshBytes = 64u << 20;
constexpr uint32_t kStages = 5, kSets = kStages + 1;   // that draw particles, each with a set of its own. The last one is for their motion
constexpr uint32_t kMostParticles = 1u << 17;          // far above what a reader gives
constexpr uint32_t kBandPiece = 0x80000000u, kAcross = 0x40000000u;   // as shaders/particles.vert has them

enum Pipe : uint32_t { kLay, kTake, kTimes, kFloor, kLayLate, kTakeLate, kTimesLate, kLayRuns, kPipes };   // over and add, subtract, multiply, and what cuts at 0 where one of them was
enum FramePart : uint32_t { kLooks, kEmitters, kParticles, kAllAxes, kInOrder, kBandPoints, kFrameParts };   // parts of a frame's buffer
uint64_t now_ns() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

// Two numbers of 16 bits, as unpackHalf2x16 takes them. The largest is 65504.
uint32_t halves(float a, float b) {
    const auto half = [](float v) {
        const float size = std::min(std::abs(v), 65504.0f);
        const uint32_t sign = std::signbit(v) ? 0x8000u : 0u;
        if (size < 0x1p-14f) return sign | static_cast<uint32_t>(size * 0x1p24f + 0.5f);
        return sign | (((std::bit_cast<uint32_t>(size) + 0x1000u) >> 13) - (112u << 10));
    };
    return half(a) | half(b) << 16;
}

__m128 mul_add(__m128 a, __m128 b, __m128 c) { return _mm_add_ps(_mm_mul_ps(a, b), c); }
template<int i> __m128 all_of(__m128 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(i, i, i, i)); }
// Columns that take a way or a place along an emitter's axes to the world, and to clip coordinates: x, y, w.
struct ToWorld {
    __m128 world[4], clip[4];
    ToWorld() = default;
    ToWorld(const ParticleAxes& m, const __m128 (&view)[4]) {
        for (int i = 0; i < 4; ++i) {
            world[i] = _mm_setr_ps(m[i], m[4 + i], m[8 + i], 0);
            clip[i] = mul_add(view[0], all_of<0>(world[i]), mul_add(view[1], all_of<1>(world[i]), _mm_mul_ps(view[2], all_of<2>(world[i]))));
        }
        clip[3] = _mm_add_ps(clip[3], view[3]);
    }
    static __m128 way(const __m128 (&m)[4], __m128 v) { return mul_add(m[0], all_of<0>(v), mul_add(m[1], all_of<1>(v), _mm_mul_ps(m[2], all_of<2>(v)))); }
    static __m128 place(const __m128 (&m)[4], __m128 v) { return _mm_add_ps(way(m, v), m[3]); }
};

// Where an emitter on the picture stands in the world: on a small plane close to the camera, which the picture's middle and edges lie on.
struct Screen {
    // The game sees them in a flat view that is not deep. What is before its beginning or beyond its end is not drawn, and that can be most of an effect.
    static constexpr float kBegins = 100, kDeep = 300;
    static float depth(float z) { return (kBegins - z) / kDeep; }
    float to[3][4] = {}, ahead[3] = {}, unit = 0;      // rows, a unit towards the eye, and how long one is
    Screen(const ViewRays& rays, const float (&eye)[4]) {
        const float away = 4 * rays.depth_scale;       // well behind the near plane
        const float *x = rays.right, *y = rays.up;
        const float back[3] = {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2], x[0] * y[1] - x[1] * y[0]};
        unit = std::hypot(y[0], y[1], y[2]) * away / 540;   // to both sides, also where the picture is wider than 16:9
        const float right = std::hypot(x[0], x[1], x[2]);
        for (int i = 0; i < 3; ++i) {
            to[i][0] = x[i] / right * unit;
            to[i][1] = y[i] * away / 540;
            to[i][2] = back[i] * away * 1e-6f;         // hardly deep, or it would be seen in perspective
            to[i][3] = eye[i] + rays.middle[i] * away;
            ahead[i] = back[i] / (right * std::hypot(y[0], y[1], y[2])) * unit;
        }
    }
    // deep: as deep as in the game. Not for what a particle's place comes from, but for its shape and its way: the shader takes their depth from there.
    ParticleAxes operator()(const ParticleAxes& m, bool deep = false) const {
        ParticleAxes out;
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 4; ++j) out[4 * i + j] = to[i][0] * m[j] + to[i][1] * m[4 + j] + (deep ? ahead[i] : to[i][2]) * m[8 + j] + (j == 3 ? to[i][3] : 0);
        return out;
    }
};

// The way back from FrameUniforms::working, as rows.
void from_working(const float (&m)[12], float (&to)[3][4]) {
    const auto at = [&](int row, int column) { return static_cast<double>(m[4 * (row % 3) + column % 3]); };
    double back[3][3], size = 0;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) back[i][j] = at(j + 1, i + 1) * at(j + 2, i + 2) - at(j + 1, i + 2) * at(j + 2, i + 1);
    for (int i = 0; i < 3; ++i) size += at(0, i) * back[i][0];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) to[i][j] = size != 0 ? static_cast<float>(back[i][j] / size) : i == j ? 1.0f : 0.0f;
}

// Null: its particles are in Particles::particles.
const MovedParticles* moved_of(const Particles& all, const ParticleEmitter& e) {
    return e.move < all.moves.size() && e.kind < all.kinds.size() && all.kinds[e.kind] && all.kinds[e.kind]->forces ? all.moves[e.move].particles.get() : nullptr;
}

float length(__m128 v) {
    alignas(16) float f[4];
    _mm_store_ps(f, _mm_mul_ps(v, v));
    return std::sqrt(f[0] + f[1] + f[2]);
}

// The way that a particle faces along is never none: the game adds this little to it, so that one that never went anywhere points along the world's z. The same
// little decides which side is up where one that lies on its emitter's plane goes straight along that emitter's `upright`. It would be lost in rounding there, so
// it counts for more, still too little to be seen.
__m128 along_somewhere(__m128 way, __m128 upright) {
    alignas(16) float v[4], u[4];
    _mm_store_ps(v, way);
    _mm_store_ps(u, upright);
    v[2] += 1e-6f;
    const float x = v[1] * u[2] - v[2] * u[1], y = v[2] * u[0] - v[0] * u[2], z = v[0] * u[1] - v[1] * u[0];
    const float both = (v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) * (u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
    if (both > 0 && x * x + y * y + z * z < 1e-8f * both) v[2] += 2e-4f * std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    return _mm_load_ps(v);
}

// Whether nothing is left there of one that comes in between the two.
bool gone_at(float at, const float (&between)[2]) { return at <= between[0] && between[1] > between[0]; }

// Whether it only shines by itself: no light falls on it, it has no normals, bends nothing and picks nothing by the lens. The shader is far shorter for these.
bool is_plain(const ParticleLook& l) {
    constexpr uint32_t kFlags = ParticleLook::kLit | ParticleLook::kNormalMap | ParticleLook::kBend | ParticleLook::kLamp | ParticleLook::kTwoTone | ParticleLook::kFocusPick,
                       kMore = ParticleLook::kLevelPick | ParticleLook::kFlow | ParticleLook::kPatternFlow;
    return !(l.flags & kFlags) && !(l.more & kMore);
}

Pipe pipe_of(ParticleBlend b) { return b == ParticleBlend::Subtract ? kTake : b == ParticleBlend::Multiply ? kTimes : kLay; }

class ParticlesPart final : public Part {
public:
    const char* name() const override { return "particles"; }
    bool init(const Shared& shared) override;
    void shutdown() override;
    void prepare_beside(Context& c) override;
    void prepare(Context& c) override;
    bool in_air_early(const Context&) const override { return drawn(Stage::AirEarly); }
    bool in_air(const Context&) const override { return drawn(Stage::Air); }
    bool in_swung(const Context&) const override { return drawn(Stage::Swung); }
    bool in_marks_over(const Context&) const override { return drawn(Stage::MarksOver); }
    bool in_overlay(const Context&) const override { return drawn(Stage::Overlay); }
    bool wants_air_behind() const override { return bends_; }
    bool wants_people(const Context&) const override { return not_people_; }
    bool writes_depth(Stage stage) const override { return std::any_of(runs_.begin(), runs_.end(), [&](const Run& r) { return r.stage == stage && r.shape.writes; }); }
    void draw(Context& c, Stage stage) override;
    bool in_scene(Stage) const override { return false; }
    bool late_motion() const override {
        return tells_ && std::any_of(runs_.begin(), runs_.end(), [](const Run& r) { return r.shape.tells; });
    }
    void draw_motion(Context& c, VkDescriptorSet) override;
    void try_again() override {
        for (auto& p : in_lamp_shadow_)
            if (p && !*p) p.reset();
    }

private:
    struct Order { float key; uint32_t particle; };    // the smaller key first
    struct Shape {                                     // particles with the same can be one draw
        Pipe pipe;
        bool plain;
        // The game's picture holds nothing below 0, ours does. So what can leave less than nothing is drawn once more after it, as the cut at 0: what comes
        // later finds what it finds in the game. Several that only take light come to the same with one cut after them all, others need one after each,
        // and those of a mesh with layers after each of its triangles.
        enum class Cut : uint8_t { None, Once, Each, EachLayer } cut;
        bool tells;                                    // it has a motion of its own
        bool lamps;                                    // lit by lamps, in a scene where people throw shadows in their light
        ParticleTest test;
        bool writes, runs;                             // runs: some of its light may (shaders/running.glsl)
        uint32_t first_vertex, vertices;
        bool operator==(const Shape&) const = default;
    };
    struct Run { Shape shape; Stage stage; uint32_t first, count; bool covers, counts; };   // counts: by the pipeline that writes how much runs
    bool drawn(Stage stage) const { return std::any_of(runs_.begin(), runs_.end(), [&](const Run& r) { return r.stage == stage; }); }
    static Stage stage_of(ParticlePass p) { return p == ParticlePass::Early ? Stage::AirEarly : p == ParticlePass::Cursor ? Stage::MarksOver : p == ParticlePass::Late ? Stage::Overlay : Stage::Air; }
    struct Held {
        std::shared_ptr<const ParticleMesh> mesh;
        uint32_t first = 0;                            // in the mesh buffer
        uint64_t used = 0;
        uint64_t again = 0;                            // there was no room for it. The frame that looks for some again
        std::optional<bool> layers = {};               // one of its triangles can be behind another. Only asked for one that takes light
    };
    static constexpr uint32_t kNone = 0xffffffffu;

    struct Asked { uint32_t look, pictures; uint64_t map[3]; };   // a look whose textures are still to be asked for

    void place_all(Context& c);
    void place(Context& c);
    bool ask(Context& c);
    uint32_t look(Context& c, const ParticleKind* kind, ParticleLook* to);
    void hold_meshes(Context& c, const Particles& all);
    VkPipeline make(uint32_t i, VkShaderModule fs, bool plain, bool* later);
    VkPipeline pipeline(Context& c, uint32_t i, bool lamps);
    Held* held(const std::shared_ptr<const ParticleMesh>& m) {
        const auto it = std::find_if(held_.begin(), held_.end(), [&](const Held& h) { return h.mesh == m; });
        return it != held_.end() ? &*it : nullptr;
    }
    void bind(Context& c, uint32_t set, const VkDescriptorImageInfo& depth);
    bool room(Context& c, const VkDeviceSize (&bytes)[kFrameParts]);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipes_[2][kPipes] = {};                 // the second ones for those that only shine by themselves
    VkPipeline tells_ = VK_NULL_HANDLE;                // for the motion of some of those. Null: they have that of what is behind them
    std::optional<VkPipeline> in_lamp_shadow_[kPipes]; // made when the first are needed. Null: it failed
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE, smooth_ = VK_NULL_HANDLE;
    SlotSets sets_;
    uint64_t fits_[kSlots] = {};                       // the frame in which the slot's was last not far too large
    gfx::Buffer frames_[kSlots];                       // looks, emitters, particles, axes, the order and the bands' points, one after the other
    VkDescriptorBufferInfo parts_[kFrameParts] = {};    // where they are in this frame's
    gfx::Buffer meshes_, no_fog_;                      // no_fog_: bound where the scene has none
    uint32_t mesh_vertices_ = 0;                       // that are in it
    std::vector<Held> held_;
    bool gaps_ = false;                                // some that had a place in the buffer were forgotten
    bool full_ = false;                                // logged
    // This frame's.
    uint32_t looks_ = 0;                               // that are in its buffer
    std::vector<uint32_t> look_;                       // of each kind. kNone: a texture of it cannot be read now
    std::vector<uint32_t> held_of_;                    // of each mesh, the place in held_, or kNone
    std::vector<uint64_t> emitters_;                   // all, by when they are drawn: their numbers are in the bits of kEmitterIndex
    std::vector<BandPoint> band_;                      // of a sheet
    std::vector<Order> order_;                         // of one emitter's particles, where they are not as they are
    uint32_t particles_ = 0;                           // that are in the picture, a band is one
    uint32_t no_room_ = 0;                             // that are not, as there is no memory for them or for their mesh
    uint32_t layered_ = 0;                             // particles that are drawn and cut in pieces
    uint32_t pieces_ = 0;                              // squares to draw: one for each particle, and those that the bands are made of
    std::vector<Run> runs_;
    Push push_ = {};
    VkBuffer exposure_ = VK_NULL_HANDLE;
    bool bends_ = false;                               // something shows the picture behind it
    bool not_people_ = false;                          // something is not drawn over people
    std::vector<gfx::Buffer> old_;                     // no longer used, to be retired by the render thread
    bool may_beside_ = false;                          // [gfx] own_particles_beside
    bool beside_ = false;                              // this frame's are placed by another thread, which asks for no textures
    std::vector<Asked> asked_;
    uint64_t place_ns_ = 0;                            // the last frame's
    bool lacked_ = false;                              // a texture could not be read in the last frame
    uint32_t flowless_before_ = 0;                     // this frame
    uint32_t by_other_ = 0, again_ = 0;                // frames since the last line in the log: placed by that thread, and once more here as a texture was not there
    uint64_t draws_ = 0, prepare_ns_ = 0, move_ns_ = 0, draw_ns_ = 0;   // since the last line in the log. The first with the second
    uint32_t timed_ = 0;
    // Kinds that were left out since then, counted in each frame: a picture that their flow needs was not named, a texture could not be read.
    uint32_t flowless_ = 0, unread_ = 0;
};

bool ParticlesPart::init(const Shared& shared) {
    shared_ = &shared;
    may_beside_ = config_get_bool("gfx", "own_particles_beside", false);
    if (!shared.textures->indexed()) {
        NXLOG_W(kTag, "no particles: this GPU cannot index a table of textures");
        return false;
    }
    VkDevice d = shared.dev->device();
    constexpr VkShaderStageFlags kVs = VK_SHADER_STAGE_VERTEX_BIT, kFs = VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr VkDescriptorType kStorage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kPicture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    set_layout_ = make_set_layout(d, {{0, kStorage, 1, kVs | kFs, nullptr}, {1, kStorage, 1, kVs, nullptr}, {2, kStorage, 1, kVs, nullptr}, {3, kStorage, 1, kVs, nullptr},
                                      {4, kStorage, 1, kVs, nullptr}, {5, kPicture, 1, kVs | kFs, nullptr}, {6, kStorage, 1, kFs, nullptr}, {7, kStorage, 1, kVs, nullptr},
                                      {8, kPicture, 1, kFs, nullptr}, {9, kStorage, 1, kVs, nullptr}, {10, kPicture, 1, kFs, nullptr}, {11, kUniform, 1, kFs, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kStorage, 8}, {kPicture, 3}, {kUniform, 1}}, kSets * kSlots)) return false;
    const VkPushConstantRange push = {kVs | kFs, 0, sizeof(Push)};
    layout_ = part_layout(shared, set_layout_, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    smooth_ = make_sampler(d, si);
    if (!layout_ || !sampler_ || !smooth_) return false;
    if (shared.dev->create_buffer(sizeof(FogNumbers), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &no_fog_, "own particles, no fog") != VK_SUCCESS || !no_fog_.mapped) return false;
    std::memset(no_fog_.mapped, 0, sizeof(FogNumbers));
    shared.dev->flush_buffer(no_fog_);

    vs_ = make_module(d, kParticlesVert, sizeof kParticlesVert);
    fs_ = make_module(d, kParticlesFrag, sizeof kParticlesFrag);
    const LocalModule zero(d, kParticlesFloorFrag, sizeof kParticlesFloorFrag);
    bool ok = vs_ && fs_ && zero;
    for (uint32_t n = 0; n < 2 * kPipes && ok; ++n) {
        const uint32_t i = n % kPipes;
        const bool plain = n >= kPipes, runs = i == kLayRuns;
        if (plain && i != kLay && i != kLayLate && !runs) continue;   // hardly any others only shine, and each one makes the start longer
        if (runs && !shared.dev->features().dual_src_blend) {
            if (!plain) NXLOG_I(kTag, "our own smoothing blurs running drops and sparks: this GPU cannot blend with two colours");
            continue;
        }
        pipes_[plain][i] = make(i, i == kFloor ? VkShaderModule{zero} : fs_, plain, nullptr);
        ok = pipes_[plain][i] != VK_NULL_HANDLE;
        if (!ok && (runs || plain)) {                  // no reason to be without all of them. After a lack of memory the renderer starts again anyway, some times
            if (!pipelines_short()) NXLOG_W(kTag, plain ? "effects that only shine: their short shader could not be made, the long one draws them" : "our own smoothing blurs running drops and sparks: what tells it of them could not be made");
            ok = true;
        }
    }
    if (ok && shared.motion_layout) {
        PipelineDesc pd;
        pd.name = "particles, their motion";
        pd.layout = layout_;
        pd.vs = vs_;
        pd.fs = fs_;
        pd.color = kMotionFormat;
        pd.plain = true;                               // `tells` in particles.frag
        tells_ = make_pipeline(d, pd);                 // no reason to be without all of them
    }
    return ok;
}

// later: the one with people's shadows in the light of lamps. *later: it is not there yet.
VkPipeline ParticlesPart::make(uint32_t i, VkShaderModule fs, bool plain, bool* later) {
    const bool runs = i == kLayRuns, late = i > kFloor && !runs;   // its picture's alpha is what stays of the one behind
    const uint32_t way = late ? i - kLayLate : runs ? kLay : i;
    VkPipelineColorBlendAttachmentState b = {};
    b.blendEnable = VK_TRUE;
    b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | (late || runs ? VK_COLOR_COMPONENT_A_BIT : 0);
    b.srcColorBlendFactor = way == kTimes ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE;
    b.dstColorBlendFactor = way == kLay ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : way == kTimes ? VK_BLEND_FACTOR_SRC_COLOR : VK_BLEND_FACTOR_ONE;
    b.colorBlendOp = way == kTake ? VK_BLEND_OP_REVERSE_SUBTRACT : i == kFloor ? VK_BLEND_OP_MAX : VK_BLEND_OP_ADD;
    // What takes light away covers what is behind too, by the square of its alpha: the game blends both in the same way.
    if (way == kTake) b.alphaBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
    b.srcAlphaBlendFactor = way == kTake ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ZERO;
    b.dstAlphaBlendFactor = late && way == kLay ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
    if (runs) {                                        // shaders/running.glsl
        b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        b.dstColorBlendFactor = b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    }
    PipelineDesc pd;
    pd.projected = runs;                               // kRuns
    pd.name = later ? "particles, shadows from lamps" : i == kFloor ? "particles, floor" : runs ? "particles that run" : "particles";
    pd.layout = layout_;
    pd.vs = vs_;
    pd.fs = fs;
    pd.color = kSceneFormat;
    pd.depth = kDepthFormat;
    pd.dynamic_depth = true;
    pd.one_layer = plain;                              // `plain` in particles.frag
    pd.lamp_shadows = later != nullptr;
    pd.blend = &b;
    return later ? make_pipeline(shared_->dev->device(), pd, *later) : make_pipeline(shared_->dev->device(), pd);
}

// Those that lamps light have one with the shadows, made when somebody first throws one near them. Until it is there the usual one stands in for it, once a
// picture of ours was up.
VkPipeline ParticlesPart::pipeline(Context& c, uint32_t i, bool lamps) {
    if (lamps && c.lamp_reach) {
        auto& p = in_lamp_shadow_[i];
        if (!p) {
            std::optional<OrderAhead> ahead;
            if (c.may_lack_marks) ahead.emplace(Urgency::Soon);
            bool later = false;
            const VkPipeline made = make(i, fs_, false, &later);
            if (!later) p = made;
            else if (ahead) c.lacks_marks = true;
        }
        if (p && *p) return *p;
    }
    return pipes_[0][i];
}

void ParticlesPart::shutdown() {
    if (!shared_) return;
    VkDevice d = shared_->dev->device();
    for (auto& of : pipes_)
        for (VkPipeline& p : of) drop(d, p);
    drop(d, tells_);
    for (auto& p : in_lamp_shadow_) {
        if (p) drop(d, *p);
        p.reset();
    }
    drop(d, vs_);
    drop(d, fs_);
    drop(d, layout_);
    drop(d, sampler_);
    drop(d, smooth_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (gfx::Buffer& b : frames_) {
        if (b) shared_->dev->destroy_buffer(b);
        b = {};
    }
    for (gfx::Buffer& b : old_) shared_->dev->destroy_buffer(b);
    old_.clear();
    for (gfx::Buffer* b : {&meshes_, &no_fog_}) {
        if (*b) shared_->dev->destroy_buffer(*b);
        *b = {};
    }
    mesh_vertices_ = 0;
    gaps_ = false;
    held_.clear();
    runs_.clear();
    shared_ = nullptr;
}

// Writes a kind's look and gives its number. kNone: without one of its textures it would be a plain square. The shader reads both pictures of a flow
// without asking. The game has no way of its own to draw one without them: it would read what the draw before left behind.
uint32_t ParticlesPart::look(Context& c, const ParticleKind* kind, ParticleLook* to) {
    if (!kind) return kNone;
    if (kind->look.more & (ParticleLook::kFlow | ParticleLook::kPatternFlow) && (kind->look.pictures & 5) != 5) {
        ++flowless_;
        return kNone;
    }
    uint32_t number[3] = {};
    if (beside_) asked_.push_back({looks_, kind->look.pictures, {kind->map[0], kind->map[1], kind->map[2]}});
    for (uint32_t i = 0; i < 3 && !beside_; ++i)
        if (kind->look.pictures >> i & 1 && !(number[i] = shared_->textures->texture(c, kind->map[i]))) {
            ++unread_;
            return kNone;
        }
    ParticleLook l = kind->look;
    for (uint32_t i = 0; i < 3; ++i) l.picture[i].number = number[i];
    std::memcpy(to + looks_, &l, sizeof l);            // at once: what the GPU reads is slow to change in place
    return looks_++;
}

// No triangle covers another, from wherever it is seen: they lie side by side in one plane. Only as long as the mesh is not drawn out along its way.
bool one_layer(const ParticleMesh& m) {
    constexpr size_t kMostLooked = 3 * 1024;           // vertices. More are taken for layers
    const auto& t = m.triangles;
    if (t.size() > kMostLooked) return false;
    const float close = 1e-4f * m.radius;
    const auto from = [&](size_t i, const float* p) { return std::array<float, 3>{t[i].place[0] - p[0], t[i].place[1] - p[1], t[i].place[2] - p[2]}; };
    std::array<float, 3> up = {};
    float most = 0;                                    // of the largest triangle: a sliver's direction is only noise
    size_t in = 0;
    for (size_t i = 0; i + 2 < t.size(); i += 3) {
        const auto a = from(i + 1, t[i].place), b = from(i + 2, t[i].place);
        const std::array<float, 3> n = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        const float size = std::hypot(n[0], n[1], n[2]);
        if (size > most) up = {n[0] / size, n[1] / size, n[2] / size}, most = size, in = i;
    }
    if (!std::all_of(t.begin(), t.end(), [&](const ParticleMesh::Vertex& v) {
            return std::abs(up[0] * (v.place[0] - t[in].place[0]) + up[1] * (v.place[1] - t[in].place[1]) + up[2] * (v.place[2] - t[in].place[2])) <= close;
        })) return false;
    // As they lie along the two axes that the plane leans to most. Two are apart if one has an edge with all of the other beyond it.
    const int a = std::abs(up[0]) >= std::abs(up[1]) && std::abs(up[0]) >= std::abs(up[2]) ? 0 : std::abs(up[1]) >= std::abs(up[2]) ? 1 : 2, x = (a + 1) % 3, y = (a + 2) % 3;
    const auto beyond = [&](size_t i, size_t j) {      // how far the point j is to the left of the edge from i to the next corner, times its length
        const float *p = t[i].place, *q = t[i - i % 3 + (i + 1) % 3].place, *r = t[j].place;
        return std::pair{(q[x] - p[x]) * (r[y] - p[y]) - (q[y] - p[y]) * (r[x] - p[x]), std::hypot(q[x] - p[x], q[y] - p[y])};
    };
    const auto apart = [&](size_t i, size_t j) {
        const float inside = beyond(i, i + 2).first;
        if (std::abs(inside) <= close * close) return true;   // without an area it covers nothing
        for (size_t e = i; e < i + 3; ++e) {
            bool all = true;
            for (size_t v = j; v < j + 3; ++v) {
                const auto [far, length] = beyond(e, v);
                all = all && (inside > 0 ? far : -far) <= close * length;
            }
            if (all) return true;
        }
        return false;
    };
    // From left to right: only those are looked at closely whose boxes meet. A box is a little smaller than its triangle, as much as two may lie over each other.
    struct Box { float left, right, low, high; size_t first; };
    std::vector<Box> boxes;
    for (size_t i = 0; i + 2 < t.size(); i += 3) {
        const auto [left, right] = std::minmax({t[i].place[x], t[i + 1].place[x], t[i + 2].place[x]});
        const auto [low, high] = std::minmax({t[i].place[y], t[i + 1].place[y], t[i + 2].place[y]});
        boxes.push_back({left, right - close, low, high - close, i});
    }
    std::sort(boxes.begin(), boxes.end(), [](const Box& p, const Box& q) { return p.left < q.left; });
    for (size_t i = 0; i < boxes.size(); ++i)
        for (size_t j = i + 1; j < boxes.size() && boxes[j].left < boxes[i].right; ++j) {
            const Box &p = boxes[i], &q = boxes[j];
            if (p.low < q.high && q.low < p.high && !apart(p.first, q.first) && !apart(q.first, p.first)) return false;
        }
    return true;
}

// Puts the shapes of all emitters into one buffer. A frame in flight can still read what is there, so new ones go behind it, and a new buffer takes
// its place when it is full. The meshes that find no room are left out for a while, the others stay.
void ParticlesPart::hold_meshes(Context& c, const Particles& all) {
    // Its tangents point to its right and up, for those with a normal map.
    static constexpr ParticleMesh::Vertex kCorners[4] = {{{-0.5f, -0.5f, 0}, {0, 0, 1}, {0, 1}, {255, 255, 255, 255}, {127, 0, 0, 127}},
                                                         {{0.5f, -0.5f, 0}, {0, 0, 1}, {1, 1}, {255, 255, 255, 255}, {127, 0, 0, 127}},
                                                         {{0.5f, 0.5f, 0}, {0, 0, 1}, {1, 0}, {255, 255, 255, 255}, {127, 0, 0, 127}},
                                                         {{-0.5f, 0.5f, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}, {127, 0, 0, 127}}};
    static constexpr ParticleMesh::Vertex kSquareMesh[kSquare] = {kCorners[0], kCorners[1], kCorners[2], kCorners[0], kCorners[2], kCorners[3]};
    constexpr VkDeviceSize kSize = sizeof(ParticleMesh::Vertex);
    const auto bytes = [](const Held& h) { return (h.mesh ? h.mesh->triangles.size() : kSquare) * kSize; };
    const auto waits = [&](const Held& h) { return h.first == kNone && c.number >= h.again; };
    if (held_.empty()) held_.push_back({nullptr, kNone, 0});   // the square is always the first
    for (const auto& m : all.meshes) {
        if (!m || m->triangles.empty()) continue;
        if (Held* h = held(m)) h->used = c.number;
        else held_.push_back({m, kNone, c.number});
    }
    VkDeviceSize more = 0;
    for (const Held& h : held_) more += waits(h) ? bytes(h) : 0;
    if (more) mesh_vertices_ = after_those_read(mesh_vertices_, kSize);
    if (more && (!meshes_ || mesh_vertices_ * kSize + more > meshes_.size)) {
        VkDeviceSize total = 0;
        for (const Held& h : held_) total += !h.mesh || h.first != kNone || waits(h) ? bytes(h) : 0;
        const VkDeviceSize size = std::clamp<VkDeviceSize>(total * 3 / 2, 256 * 1024, kMostMeshBytes);
        const bool better = !meshes_ || size > meshes_.size || gaps_;
        gfx::Buffer b;
        if (better && shared_->dev->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own particle meshes") == VK_SUCCESS && b.mapped) {
            old_.push_back(meshes_);
            meshes_ = b;
            mesh_vertices_ = 0;
            gaps_ = false;
            for (Held& h : held_)                      // the square too when it waits: only the first vertices are taken for one
                if (h.first != kNone || !h.mesh) h = {h.mesh, kNone, h.used, 0, h.layers};
        } else if (b) {
            shared_->dev->destroy_buffer(b);           // those that have a place keep it
        }
    }
    bool written = false;
    for (Held& h : held_) {
        if (!waits(h)) continue;
        if (!meshes_ || mesh_vertices_ * kSize + bytes(h) > meshes_.size) {
            h.again = c.number + kMeshAge;
            if (!full_) NXLOG_W(kTag, "no room for all meshes of particles: some are left out");
            full_ = true;
            continue;
        }
        std::memcpy(static_cast<uint8_t*>(meshes_.mapped) + mesh_vertices_ * kSize, h.mesh ? h.mesh->triangles.data() : kSquareMesh, bytes(h));
        h.first = mesh_vertices_;
        mesh_vertices_ += static_cast<uint32_t>(bytes(h) / kSize);
        written = true;
    }
    if (written) shared_->dev->flush_buffer(meshes_);
    held_of_.clear();
    for (const auto& m : all.meshes) {
        const Held* h = m ? held(m) : nullptr;
        held_of_.push_back(h && h->first != kNone ? static_cast<uint32_t>(h - held_.data()) : kNone);
    }
}

void ParticlesPart::place(Context& c) {
    const uint64_t start = now_ns();
    place_all(c);
    place_ns_ = now_ns() - start;
}

// Few of them are placed sooner than another thread wakes up. Where a texture could not be read, it may not be there now either, and all would be placed twice.
void ParticlesPart::prepare_beside(Context& c) {
    beside_ = false;
    if (!c.beside || lacked_ || !(particles_beside_for_test || (may_beside_ && place_ns_ >= kWorthOther))) return;
    asked_.clear();
    flowless_before_ = flowless_;
    beside_ = true;                                    // before: the other thread looks at it
    if (!c.beside->give([this, &c] { place(c); })) beside_ = false;
    while (particles_beside_for_test && c.beside->waits()) std::this_thread::yield();   // surely by the other
}

// The textures of what another thread has placed, asked for as look() does it. False: one is not there, so a kind is to be left out.
bool ParticlesPart::ask(Context& c) {
    if (asked_.empty()) return true;
    auto* const to = reinterpret_cast<ParticleLook*>(static_cast<uint8_t*>(frames_[c.slot].mapped) + parts_[kLooks].offset);
    for (const Asked& a : asked_)
        for (uint32_t i = 0; i < 3; ++i) {
            if (!(a.pictures >> i & 1)) continue;
            const uint32_t number = shared_->textures->texture(c, a.map[i]);
            if (!number) return false;
            std::memcpy(&to[a.look].picture[i].number, &number, sizeof number);
        }
    shared_->dev->flush_buffer(frames_[c.slot]);
    return true;
}

void ParticlesPart::prepare(Context& c) {
    const uint64_t start = now_ns();
    const uint32_t unread = unread_;
    if (!beside_) {
        place(c);
    } else {
        const bool other = c.beside->finish();
        by_other_ += other;
        c.stats.beside += other;
        beside_ = false;
        if (!ask(c)) {
            ++again_;
            flowless_ = flowless_before_;
            place(c);
        }
    }
    c.has_running = c.has_running || (c.wants_running && pipes_[0][kLayRuns] && std::any_of(runs_.begin(), runs_.end(), [](const Run& r) { return r.counts; }));   // not the late ones, over the finished picture
    lacked_ = unread_ != unread;
    c.stats.seen += particles_;
    c.stats.dropped += unread_ - unread + no_room_;
    for (gfx::Buffer& b : old_) shared_->retired->push(b, c.number);
    old_.clear();
    prepare_ns_ += now_ns() - start;
    ++timed_;
    if (c.number != 1 && c.number % 300) return;
    const Particles* all = c.scene->effects ? c.scene->effects->particles.get() : nullptr;
    if (all && !all->emitters.empty())
        NXLOG_I(kTag, "particles: %u in the picture, %u kinds, %.0f draws on average; preparing %.3f ms (%.3f of it moving those of %zu emitters) and drawing %.3f ms on average; in these %u frames together %u kinds left out without a picture that their flow needs, %u as a texture could not be read; %u of them placed by the reading thread, %u of those once more for that",
                particles_, looks_, static_cast<double>(draws_) / timed_,
                static_cast<double>(prepare_ns_) * 1e-6 / timed_, static_cast<double>(move_ns_) * 1e-6 / timed_, all->moves.size(), static_cast<double>(draw_ns_) * 1e-6 / timed_, timed_, flowless_, unread_, by_other_, again_);
    draws_ = prepare_ns_ = move_ns_ = draw_ns_ = 0;
    timed_ = flowless_ = unread_ = by_other_ = again_ = 0;
}

// [gfx] own_effects_trace: what this picture has of its own, and the things that are drawn see-through but are not particles, sheets of fog among them.
void trace_picture(const Context& c, const Particles* all) {
    const Scene& s = *c.scene->world;
    char part[320];
    std::snprintf(part, sizeof part, "P,%llu,%llu,%p,%llu,%llx,%.6f,%u,%u,%d", static_cast<unsigned long long>(c.number), static_cast<unsigned long long>(trace_now()), static_cast<const void*>(all),
                  static_cast<unsigned long long>(c.scene->order), static_cast<unsigned long long>(s.view_id), s.time, static_cast<uint32_t>(s.draws.size()), static_cast<uint32_t>(s.clear_draws.size()),
                  static_cast<int>(c.stats.restart));
    std::string row = part;
    const auto add = [&](const float* v, int n) {
        for (int i = 0; i < n; ++i) {
            std::snprintf(part, sizeof part, ",%.7g", v[i]);
            row += part;
        }
    };
    add(s.jitter, 2);
    add(c.uniforms->jitter, 2);
    add(c.uniforms->eye, 3);
    add(c.uniforms->clip, 16);
    add(c.uniforms->previous, 16);
    trace_row(row);
    for (size_t i = 0; i < s.clear_draws.size() && i < 256; ++i) {
        const Draw& d = s.clear_draws[i];
        if (d.first_instance >= s.instances.size()) continue;
        const Instance& in = s.instances[d.first_instance];
        std::snprintf(part, sizeof part, "C,%llu,%u,%u,%u,%u", static_cast<unsigned long long>(c.number), in.material, in.object, in.mover, d.instance_count);
        row = part;
        add(in.world, 12);
        trace_row(row);
    }
}

void ParticlesPart::place_all(Context& c) {
    // In every frame, also in one without an effect: the reader gives a mesh back only when it is not held here, and has room for a certain size of them.
    std::erase_if(held_, [&](const Held& h) {
        const bool old = h.mesh && c.number - h.used > kMeshAge;
        gaps_ |= old && h.first != kNone;
        return old;
    });
    looks_ = 0;
    look_.clear();
    runs_.clear();
    particles_ = pieces_ = layered_ = no_room_ = 0;
    bends_ = not_people_ = false;
    static const Particles kNothing;
    const std::vector<LightSheet>& sheets = c.scene->world->sheets;
    const Particles* all = c.scene->effects ? c.scene->effects->particles.get() : nullptr;
    if (trace_open()) trace_picture(c, all);
    if (!all && c.scene->effects) all = &kNothing;     // not readable now
    if (!all || (all->emitters.empty() && sheets.empty())) return;
    exposure_ = c.exposure_buffer ? c.exposure_buffer : c.exposure_later;
    const ViewRays rays = view_rays(*c.uniforms);
    if (!rays.ok || !(c.exposure > 0 || exposure_)) return;
    const auto put = [](float (&to)[4], const float* v, float w) {
        const float size = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        for (int i = 0; i < 3; ++i) to[i] = v[i] / size;
        to[3] = w;
    };
    put(push_.right, rays.right, rays.depth_scale);
    put(push_.up, rays.up, rays.depth_offset);
    std::copy_n(all->effect_color, 3, push_.effect_color);
    push_.effect_color[3] = c.exposure > 0 ? c.exposure : 0.0f;
    from_working(c.uniforms->working, push_.to_stored);
    push_.focus[0] = c.scene->effects->lens.size;
    push_.focus[1] = c.scene->effects->lens.distance;
    push_.time = c.scene->world ? c.scene->world->time : 0;

    size_t most_particles = 0;
    bool own_axes = !all->axes.empty() || !all->tints.empty() || !all->moves.empty();   // some particles do not share their emitter's
    if (!all->moves.empty()) {
        const uint64_t start = now_ns();
        move_particles(*all);
        move_ns_ += now_ns() - start;
    }
    for (const ParticleEmitter& e : all->emitters) {
        const MovedParticles* moved = moved_of(*all, e);
        most_particles += moved ? moved->particles.size() : e.count;
        own_axes = own_axes || (e.on_screen && e.count);
    }
    most_particles = std::min<size_t>(most_particles, kMostParticles);
    size_t bands = sheets.size(), points = 0;
    for (const ParticleEmitter& e : all->emitters)     // two can have the same ones (kThroughWalls)
        for (size_t i = e.first_band, end = std::min<size_t>(i + e.bands, all->bands.size()); i < end; ++i, ++bands) points += all->bands[i].count;
    for (const LightSheet& s : sheets) points += s.lines.size();
    bands = std::min<size_t>(bands, kMostParticles);
    points = std::min<size_t>(points, kMostParticles);
    if (!(most_particles + bands)) return;
    if (!room(c, {(all->kinds.size() + sheets.size()) * sizeof(ParticleLook), (all->emitters.size() + bands) * sizeof(GpuEmitter), (most_particles + bands) * sizeof(GpuParticle),
                  (all->emitters.size() + (own_axes ? most_particles : 0)) * sizeof(GpuAxes), (most_particles + 2 * points) * sizeof(uint32_t), points * sizeof(BandPoint)})) {
        no_room_ = static_cast<uint32_t>(most_particles + bands);
        return;
    }
    uint8_t* const mapped = static_cast<uint8_t*>(frames_[c.slot].mapped);
    auto* const emitters = reinterpret_cast<GpuEmitter*>(mapped + parts_[kEmitters].offset);
    auto* const particles = reinterpret_cast<GpuParticle*>(mapped + parts_[kParticles].offset);
    auto* const all_axes = reinterpret_cast<GpuAxes*>(mapped + parts_[kAllAxes].offset);
    uint32_t emitter_count = 0, axes_count = 0, point_count = 0;
    auto* const numbers = reinterpret_cast<uint32_t*>(mapped + parts_[kInOrder].offset);
    for (const auto& k : all->kinds) look_.push_back(look(c, k.get(), reinterpret_cast<ParticleLook*>(mapped + parts_[kLooks].offset)));

    // Unit axes of a matrix, 0 where it has none.
    const auto add_axes = [&](const ParticleAxes& m, const ParticleTint& tint = {1, 1, 1, 1}, float depth = 0) {
        GpuAxes a;
        for (int i = 0; i < 3; ++i) {
            const float x = m[i], y = m[4 + i], z = m[8 + i], size = std::sqrt(x * x + y * y + z * z), by = size > 1e-9f && size < 1e9f ? 1 / size : 0.0f;
            a.of[i] = {{x * by, y * by, z * by}, i < 2 ? halves(tint[2 * i], tint[2 * i + 1]) : std::bit_cast<uint32_t>(depth)};
        }
        std::memcpy(all_axes + axes_count, &a, sizeof a);
        return axes_count++;
    };
    const float* clip = c.uniforms->clip;
    float reach[4];                                    // of a clip coordinate for a way of 1 in the world
    for (int i = 0; i < 4; ++i) reach[i] = std::hypot(clip[4 * i], clip[4 * i + 1], clip[4 * i + 2]);
    __m128 view[4];
    for (int i = 0; i < 4; ++i) view[i] = _mm_setr_ps(clip[i], clip[4 + i], clip[12 + i], 0);
    const __m128 letters = _mm_castsi128_ps(_mm_setr_epi32(0x7fffffff, 0x7fffffff, 0x7fffffff, 0));
    const auto sizes = [&](__m128 v, float& sum) {     // the largest of three without their signs, and their sum
        float f[4];
        _mm_storeu_ps(f, _mm_and_ps(v, letters));
        sum = f[0] + f[1] + f[2];
        return std::max({f[0], f[1], f[2]});
    };
    hold_meshes(c, *all);
    particle_order(*all, all->emitters, clip, emitters_);
    // Each has room of its own in the buffers: many particles leave that of the bands alone.
    size_t bands_made = 0, loose = 0;
    const float* const range = c.scene->world->near_fade;
    const auto near_by = [&](const ParticleEmitter& e, GpuEmitter& to) {
        if (!(e.fades_near > 0 && range[0] > range[1] && range[1] >= 0)) return;
        to.near_by[0] = std::min(e.fades_near, 1.0f);
        std::copy_n(range, 2, to.near_by + 1);
    };
    // How much of its time has gone by since the last picture. One that is new takes what the one before it has.
    const bool counts = c.wants_running && pipes_[0][kLayRuns];
    const Particles* last = counts && c.before && c.before->effects ? c.before->effects->particles.get() : nullptr;
    float went = 0;
    const auto since = [&](uint32_t i) {
        if (!last) return 0.0f;
        const ParticleEmitter& e = all->emitters[i];
        const auto made_of = [](const std::shared_ptr<const ParticleKind>& k) { return k->copy_of ? k->copy_of.get() : k.get(); };
        if (i < last->emitters.size() && made_of(last->kinds[last->emitters[i].kind]) == made_of(all->kinds[e.kind])) {
            // Far more than it goes on by: where that one was there is now another like it. Its time is that before its step, so what has gone by is the last one's.
            const float d = e.time - last->emitters[i].time, step = std::max(e.step, last->emitters[i].step);
            if (d >= 0 && d < kLongestStep && !(step > 0 && d > kMostSteps * step)) went = d;
        }
        return went;
    };
    // How far one has come in the world since the last picture. One that was not there has not moved.
    const Particles* const before = c.before && c.before->effects ? c.before->effects->particles.get() : nullptr;
    const auto moved_by = [&](const ParticleEmitter& e, float* to) {
        if (!before || !e.name || e.on_screen) return;
        const auto was = std::find_if(before->emitters.begin(), before->emitters.end(), [&](const ParticleEmitter& o) { return o.name == e.name; });
        if (was == before->emitters.end() || was->time > e.time) return;
        for (int j = 0; j < 3; ++j) to[j] = e.axes[4 * j + 3] - was->axes[4 * j + 3];
    };
    // A band is a particle with an emitter of its own, as its colour is its own, and pieces between its points.
    const auto add_band = [&](const ParticleKind& k, uint32_t look, const ParticleEmitter& e, const ParticleBand& band, const BandPoint* from) {
        if (band.count < 2 || bands_made == bands || point_count + band.count > points) return;
        GpuParticle g = {};
        GpuEmitter own = {};
        float colors = 0;
        for (int s = 0; s < 2; ++s)
            for (int j = 0; j < 4; ++j) colors += std::abs(own.color[s][j] = e.color[s][j] * band.color[s][j]);
        for (const float v : band.random) colors += std::abs(v);
        for (const float v : band.axis) colors += std::abs(v);
        if (!(colors + std::abs(band.age) + std::abs(band.life) < 1e12f)) return;   // also not a number
        // Written as it is looked at. What is out of the picture is written over by the next.
        const float widest = 0.5f * std::max(std::abs(k.band.width[0]), std::abs(k.band.width[1])), offset = std::abs(k.look.offset);
        auto* const to = reinterpret_cast<BandPoint*>(mapped + parts_[kBandPoints].offset) + point_count;
        uint32_t out = 15;                             // it is wholly beyond these edges of the picture
        bool behind = true, good = true;
        for (uint32_t n = 0; n < band.count; ++n) {
            const BandPoint& p = from[n];
            const float radius = std::abs(p.width) * widest + offset, sum_p = radius + std::abs(p.place[0]) + std::abs(p.place[1]) + std::abs(p.place[2]) + std::abs(p.way[0]) + std::abs(p.way[1]) +
                                                                      std::abs(p.way[2]) + std::abs(p.side[0]) + std::abs(p.side[1]) + std::abs(p.side[2]) + std::abs(p.number);
            good = good && sum_p < 1e9f;
            const auto at = [&](int row) { return clip[4 * row] * p.place[0] + clip[4 * row + 1] * p.place[1] + clip[4 * row + 2] * p.place[2] + clip[4 * row + 3]; };
            const float px = at(0), py = at(1), w = at(3) + radius * reach[3];
            behind = behind && w <= 0;
            out &= (px > w + radius * reach[0] ? 1u : 0u) | (px < -w - radius * reach[0] ? 2u : 0u) | (py > w + radius * reach[1] ? 4u : 0u) | (py < -w - radius * reach[1] ? 8u : 0u);
            BandPoint point = p;
            point.unused = std::bit_cast<float>(particles_);   // its band
            std::memcpy(to + n, &point, sizeof point);
        }
        if (!good || behind || out) return;
        for (int j = 0; j < 3; ++j) g.place[j] = e.axes[4 * j + 3];
        std::copy_n(band.axis, 3, g.way);
        g.age = band.age;
        g.life = band.life;
        std::copy_n(band.random, 4, g.random);
        g.emitter = emitter_count;
        std::memcpy(particles + particles_++, &g, sizeof g);
        ++bands_made;
        own.size[0] = static_cast<float>(band.count);
        std::copy_n(k.band.width, 2, own.size + 1);
        std::copy_n(k.band.alpha, 2, own.ends);
        own.look = look;
        own.fade = e.fade;
        near_by(e, own);
        own.went = went;
        own.facing = static_cast<uint32_t>(k.band.facing);
        std::memcpy(emitters + emitter_count++, &own, sizeof own);
        for (const uint32_t across : {0u, kAcross}) {
            if (across && !k.band.cross) break;
            for (uint32_t n = 0; n + 1 < band.count; ++n) numbers[pieces_++] = kBandPiece | across | (point_count + n);
        }
        point_count += band.count;
    };
    // How far the camera has gone, and how many pixels at most a way of 1 is at a distance of 1. The camera's turn moves an effect and what stands behind it alike.
    float eye_went = 0;
    for (int i = 0; counts && c.eye_before && i < 3; ++i) eye_went += std::abs(c.uniforms->eye[i] - c.eye_before[i]);
    // Its place comes from a matrix of 32 bits that the game's jitter was taken out of. Far from the middle of the world it is a little beside the last one while the camera stands.
    const float* const eye = c.uniforms->eye;
    if (eye_went < 5e-7f * (std::abs(eye[0]) + std::abs(eye[1]) + std::abs(eye[2])) + 1e-5f) eye_went = 0;
    const float* const screen_size = c.uniforms->screen;
    const float pixels = 0.5f * std::hypot(std::max(screen_size[0] * reach[0], screen_size[1] * reach[1]), screen_size[0] * reach[3], screen_size[1] * reach[3]);   // across, and at the corner straight on
    const bool people_before_lamps = c.scene->characters && !c.scene->characters->lamps.empty();
    // What was added since `before` is drawn with what comes before it, where that can be.
    const auto add_run = [&](const ParticleKind& k, Stage stage, uint32_t first_vertex, uint32_t vertices, bool layers, uint32_t before, bool runs) {
        const Pipe pipe = pipe_of(k.look.blend);
        const Shape::Cut cut = pipe != kTimes && k.look.more & ParticleLook::kTakesLight ? (layers ? Shape::Cut::EachLayer : Shape::Cut::Each) : pipe == kTake ? Shape::Cut::Once : Shape::Cut::None;
        const bool lamps = people_before_lamps && k.look.flags & ParticleLook::kLit && k.look.more & ParticleLook::kLamps && k.look.blend != ParticleBlend::Multiply;
        const Shape s = {pipe, pipe == kLay && is_plain(k.look), cut, (k.look.more & ParticleLook::kTellsMotion) != 0, lamps, k.look.test, k.writes_depth, runs && pipe == kLay, first_vertex, vertices};
        if (runs_.empty() || !(runs_.back().shape == s) || runs_.back().stage != stage) runs_.push_back({s, stage, before, 0, false, false});
        runs_.back().count += pieces_ - before;
        runs_.back().covers |= pipe == kLay && k.look.blend != ParticleBlend::Add;
        if (cut == Shape::Cut::EachLayer && stage != Stage::Overlay) layered_ += pieces_ - before;
    };
    // The light behind weapons is a band whose sides are given.
    const auto add_sheets = [&] {
        for (const LightSheet& sheet : sheets) {
            ParticleKind k;
            k.map[0] = sheet.picture;
            k.look.pictures = 1;
            k.look.flags = ParticleLook::kSceneColors;
            k.look.blend = ParticleBlend::Add;
            k.look.picture[0].turn = -std::numbers::pi_v<float> / 2;   // u goes along it
            k.look.picture[0].scale[1] = sheet.across[0] - sheet.across[1];
            k.look.picture[0].shift[1] = 0.5f * (1 + k.look.picture[0].scale[1]) - sheet.across[0];
            k.band = {BandFacing::Side, sheet.times > 1};
            const uint32_t before = pieces_, number = held_[0].first == kNone ? kNone : look(c, &k, reinterpret_cast<ParticleLook*>(mapped + parts_[kLooks].offset));
            no_room_ += held_[0].first == kNone;
            if (number == kNone) continue;
            ParticleEmitter e;
            std::copy_n(sheet.color, 4, e.color[0]);
            ParticleBand band;
            band.count = static_cast<uint32_t>(sheet.lines.size());
            band_.clear();
            for (const LightSheet::Line& l : sheet.lines) {
                BandPoint& p = band_.emplace_back();
                const LightSheet::Line& newer = sheet.lines[band_.size() > 1 ? band_.size() - 2 : 0];
                for (int j = 0; j < 3; ++j) {
                    p.place[j] = 0.5f * (l.root[j] + l.tip[j]);
                    p.side[j] = l.root[j] - l.tip[j];
                    p.way[j] = 0.5f * (newer.root[j] + newer.tip[j]) - p.place[j];
                    p.along[j] = l.along;
                }
                p.width = std::hypot(p.side[0], p.side[1], p.side[2]);
                p.number = static_cast<float>(band_.size() - 1);
            }
            add_band(k, number, e, band, band_.data());
            if (pieces_ != before) add_run(k, Stage::Swung, held_[0].first, kSquare, false, before, eye_went > 0);
        }
    };
    const Screen screen(rays, c.uniforms->eye);
    for (const uint64_t next : emitters_) {
        const ParticleEmitter& listed = all->emitters[next & kEmitterIndex];
        ParticleEmitter flat;
        if (listed.on_screen) {
            flat = listed;
            flat.axes = screen(listed.axes);
            for (float& v : flat.size) v *= screen.unit;
        }
        const ParticleEmitter& e = listed.on_screen ? flat : listed;
        since(static_cast<uint32_t>(next & kEmitterIndex));
        const MovedParticles* moved = moved_of(*all, e);
        const uint32_t count = moved ? static_cast<uint32_t>(moved->particles.size()) : e.count;
        if (e.kind >= look_.size() || look_[e.kind] == kNone || !(count || e.bands) || (!moved && size_t{e.first} + count > all->particles.size())) continue;
        if (e.mesh != kSquareParticle && (e.mesh >= held_of_.size() || held_of_[e.mesh] == kNone)) {
            no_room_ += count + e.bands;
            continue;
        }
        const ParticleKind& k = *all->kinds[e.kind];
        const ParticleMesh* mesh = e.mesh == kSquareParticle ? nullptr : all->meshes[e.mesh].get();
        Held& held = held_[mesh ? held_of_[e.mesh] : 0];
        if (held.first == kNone) {                     // no memory, not even for the square
            no_room_ += count + e.bands;
            continue;
        }
        float sum = 0;
        for (const auto& color : e.color)
            for (const float v : color) sum += std::abs(v);
        if (!(sum + std::abs(e.fade) < 1e12f)) continue;   // also not a number
        const float most = reach_of(k.look, e, mesh);  // for a particle of size 1
        const float offset = std::abs(k.look.offset);
        const bool moves_fades = k.look.offset != 0;   // they do not go by where it is: the shader has that
        const bool fades = k.look.flags & (ParticleLook::kNearFade | ParticleLook::kFarFade),
                   ignores_alpha = k.look.blend >= ParticleBlend::Screen || (k.look.flags & ParticleLook::kSolid && k.look.alpha_test == 7);
        if (!(e.fade > 0) && !ignores_alpha) continue;
        // Of its way since it was born: it is pulled down, and slower the thicker the air.
        const Way ways(k.drag);
        const bool faces_way = k.look.facing == ParticleFacing::Velocity || k.look.facing == ParticleFacing::VelocityPlane;
        const auto pull_by = [&](const ParticleAxes* own) {
            const auto v = pull_of(k, e, own);
            return _mm_setr_ps(v[0], v[1], v[2], 0);
        };
        const __m128 pull_together = pull_by(nullptr);
        const float stretch = std::abs(k.look.stretch), far_fade[2] = {-k.look.far_fade[1], -k.look.far_fade[0]};
        const ToWorld emitters_way(e.axes, view);
        ParticleAxes emitters_deep;                    // for those on the picture
        ToWorld deep_way;
        if (e.on_screen) deep_way = ToWorld(emitters_deep = screen(listed.axes, true), view);
        uint32_t axes = kNoAxes;
        const uint32_t before = pieces_;
        order_.clear();
        for (uint32_t i = 0; i < e.bands && size_t{e.first_band} + e.bands <= all->bands.size(); ++i) {
            const ParticleBand& band = all->bands[e.first_band + i];
            if (size_t{band.first} + band.count <= all->band_points.size()) add_band(k, look_[e.kind], e, band, all->band_points.data() + band.first);
        }
        const Particle* const those = moved ? moved->particles.data() : all->particles.data() + e.first;
        // Whether any of its light can run: by the camera's way or its own past what stands behind, or because a texture slides. Most of that costs a lot for each point.
        // What has a motion of its own does not run past it.
        const bool may_run = counts && !(k.look.more & ParticleLook::kTellsMotion);
        bool runs = may_run && e.bands && eye_went > 0;
        for (int i = 0; i < 3 && may_run && went > 0; ++i) runs |= (k.look.pictures >> i & 1) && (k.look.picture[i].shift_speed[0] != 0 || k.look.picture[i].shift_speed[1] != 0);
        // Where it may be seen before what is nearer, that goes farther than the effect does.
        const bool before_all = moves_fades || (k.look.test != ParticleTest::Nearer && k.look.test != ParticleTest::NearerOrSame);
        const bool by_way = moved && (k.look.stretch != 0 || faces_way || went > 0);   // a stretched one is as long as its last way
        bool bent = false;                             // drawn out along its way, a flat mesh does not stay flat
        for (uint32_t i = 0; i < count && loose < most_particles; ++i) {
            const Particle& p = those[i];
            const float age = e.time - p.born;
            if (!(age >= 0 && age < p.life)) continue;
            __m128 at = _mm_loadu_ps(p.place), way = _mm_loadu_ps(by_way ? moved->ways[i].data() : p.velocity);
            bool at_rest = false;                      // its way is only for its shape
            const bool own = moved ? !moved->axes.empty() : p.axes < all->axes.size();
            ToWorld own_way, own_deep;
            ParticleAxes theirs;
            float deep[4];                             // of those on the picture, what their depth comes from
            std::copy_n(&listed.axes[8], 4, deep);
            if (own) {
                theirs = moved ? moved->axes[i] : all->axes[p.axes];
                for (int j = 0; j < 3 && moved && k.forces->follow == ParticleForces::Follow::EmitterPlace; ++j) theirs[4 * j + 3] = listed.axes[4 * j + 3];
                if (e.on_screen) {
                    std::copy_n(&theirs[8], 4, deep);
                    own_way = ToWorld(screen(theirs), view);
                    own_deep = ToWorld(theirs = screen(theirs, true), view);
                } else {
                    own_way = ToWorld(theirs, view);
                }
            }
            const ToWorld &to = own ? own_way : emitters_way, &goes_by = !e.on_screen ? to : own ? own_deep : deep_way;
            const ParticleTint* const tint = moved ? (i < moved->tints.size() ? &moved->tints[i] : nullptr)
                                                   : e.first_tint != kNoTints && size_t{e.first_tint} + i < all->tints.size() ? &all->tints[e.first_tint + i] : nullptr;
            if (k.moves) {
                const __m128 pull = k.world_pull && !moved && p.axes < all->axes.size() ? pull_by(&all->axes[p.axes]) : pull_together;
                const auto gone = [&](Went w) { return mul_add(way, _mm_set1_ps(w.along), _mm_mul_ps(pull, _mm_set1_ps(w.down))); };
                const float t = age + e.step;
                const Went now = ways.after(t);
                const __m128 all_of_it = gone(now);
                at = mul_add(all_of_it, _mm_set1_ps(p.momentum), at);
                if (stretch > 0 || faces_way) {       // what it has gone in this step. A newborn has gone a little along its speed
                    const Went was = ways.after(age);
                    __m128 last = age < 0.001f ? _mm_mul_ps(way, _mm_set1_ps(0.001f / std::max(length(way), 1e-12f))) : gone({now.along - was.along, now.down - was.down});
                    // Less than a millimetre in the world. A newborn has gone just that far where nothing is stretched, and counts as one that rests: hence the
                    // small margin, or rounding would decide.
                    const bool rests = faces_way && length(e.on_screen ? last : ToWorld::way(to.world, last)) < 0.0010001f;
                    if (stretch > 0) {
                        if (e.step > 0) {
                            last = _mm_mul_ps(last, _mm_set1_ps(1 / e.step));
                        } else {                       // time stands still: as far as it would go in a unit of it
                            const Went next = ways.after(age + 1);
                            last = _mm_add_ps(last, gone({next.along - now.along, next.down - now.down}));
                        }
                    }
                    // One that hardly moves any more keeps the direction of all its way, and is drawn out as if it had gone that in this step: thunder bolts that
                    // go once by their speed are as long as that. While time stands still, only by what it still goes.
                    if (rests) last = stretch > 0 && e.step > 0 ? _mm_mul_ps(all_of_it, _mm_set1_ps(1 / e.step)) : stretch > 0 ? _mm_mul_ps(all_of_it, _mm_set1_ps(std::max(length(last), 1e-4f) / std::max(length(all_of_it), 1e-12f))) : all_of_it;
                    // Without a stretch its length says only how fast it goes. It is never 0: its direction is the way it faces.
                    if (went > 0 && stretch == 0 && !rests) last = _mm_mul_ps(last, _mm_set1_ps(std::max(std::abs(p.momentum), 1e-5f) / (e.step > 0 ? e.step : 1.0f)));
                    at_rest = rests;
                    way = last;
                } else if (went > 0) {
                    const Went was = ways.after(std::max(t - went, 0.0f));
                    way = _mm_mul_ps(gone({now.along - was.along, now.down - was.down}), _mm_set1_ps(p.momentum / went));
                }
            }
            // Where the game has put it: its speed is for its shape, and what it goes is that times its momentum.
            if (!k.moves && !moved && went > 0 && stretch == 0 && !faces_way) way = _mm_mul_ps(way, _mm_set1_ps(p.momentum));
            float seen[4], sizes_sum, way_sum;
            const __m128 size = _mm_loadu_ps(p.size);
            _mm_storeu_ps(seen, ToWorld::place(to.clip, at));
            float radius = most * sizes(size, sizes_sum);
            float grown = 1;
            if (k.look.flags & ParticleLook::kLargeFar) grown = std::max(1.0f, (std::abs(seen[2]) + std::abs(seen[0]) + std::abs(seen[1])) / std::max(k.look.size_at[1], 1e-6f));
            radius = radius * grown + offset;
            if (!(radius > 0 && radius + sizes_sum < 1e9f && std::abs(seen[0]) + std::abs(seen[1]) + std::abs(seen[2]) < 1e12f)) continue;   // also not a number
            way = ToWorld::way(goes_by.world, way);
            if (faces_way && !k.moves) way = along_somewhere(way, k.look.facing == ParticleFacing::VelocityPlane ? goes_by.world[1] : _mm_setzero_ps());
            sizes(way, way_sum);
            if (!(way_sum < 1e12f)) continue;
            // As small as its emitter may be: the shader takes a shorter one for none, and it would face another way. A hundredth of a millimetre is no speed.
            if (faces_way && way_sum < 1e-5f && way_sum > 1e-30f) way = _mm_mul_ps(way, _mm_set1_ps(1e-5f / way_sum));
            radius += way_sum * stretch * grown;           // what it is drawn out by grows with it
            if (k.look.more & ParticleLook::kLevelPick) radius += std::max(seen[2] + radius * reach[3], 1e-3f) / (24 * reach[0]);   // as soft as it can be
            const float w = seen[2] + radius * reach[3];
            if (w <= 0 || std::abs(seen[0]) > w + radius * reach[0] || std::abs(seen[1]) > w + radius * reach[1]) continue;
            if (fades && !moves_fades && ((k.look.flags & ParticleLook::kNearFade && gone_at(seen[2], k.look.near_fade)) ||
                          (k.look.flags & ParticleLook::kFarFade && gone_at(-seen[2], far_fade)))) continue;
            float depth = 0;
            if (e.on_screen) {
                float from[4];
                _mm_storeu_ps(from, at);
                depth = Screen::depth(deep[0] * from[0] + deep[1] * from[1] + deep[2] * from[2] + deep[3]);
                const float to_both = radius / (screen.unit * Screen::kDeep);
                if (!(k.look.more & ParticleLook::kOwnDepth) && !(depth + to_both >= 0 && depth - to_both <= 1)) continue;
            }
            if (may_run && !runs) {
                const float goes = eye_went + (at_rest ? 0.0f : way_sum * went);
                runs = goes > 0 && (before_all || !(goes * pixels < kRunsFrom * (seen[2] - radius * reach[3])));
            }
            GpuParticle g;
            _mm_storeu_ps(g.place, ToWorld::place(to.world, at));
            g.age = age;
            _mm_storeu_ps(g.way, way);
            g.life = at_rest ? -p.life : p.life;
            std::memcpy(g.random, p.random, sizeof g.random);
            _mm_storeu_ps(g.size, size);
            g.emitter = emitter_count;
            std::memcpy(g.turn, p.turn, sizeof g.turn);
            if (e.on_screen) g.axes = add_axes(own ? theirs : emitters_deep, tint ? *tint : ParticleTint{1, 1, 1, 1}, depth);
            else g.axes = tint ? add_axes(own ? theirs : e.axes, *tint) : own ? add_axes(theirs) : axes != kNoAxes ? axes : (axes = add_axes(e.axes));
            std::memcpy(particles + particles_, &g, sizeof g);
            if (k.order == ParticleOrder::AsTheyAre) numbers[pieces_] = particles_;
            else order_.push_back({k.order == ParticleOrder::NewestFirst ? -p.born : k.order == ParticleOrder::OldestFirst ? p.born : k.writes_depth ? seen[2] : -seen[2], particles_});
            bent = bent || way_sum * stretch > 1e-5f;
            ++particles_;
            ++pieces_;
            ++loose;
        }
        if (pieces_ == before) continue;
        if (!order_.empty()) {
            std::sort(order_.begin(), order_.end(), [](const Order& a, const Order& b) { return a.key != b.key ? a.key < b.key : a.particle < b.particle; });
            for (size_t i = 0; i < order_.size(); ++i) numbers[before + i] = order_[i].particle;
        }
        if (mesh && k.look.more & ParticleLook::kTakesLight && !bent && !held.layers) held.layers = !one_layer(*mesh);
        const bool layers = mesh && (bent || held.layers.value_or(false));
        add_run(k, stage_of(e.pass), held.first, mesh ? static_cast<uint32_t>(mesh->triangles.size()) : kSquare, layers, before, runs);
        bends_ = bends_ || (k.look.flags & ParticleLook::kBend && k.look.color_from != ParticleColor::First);
        not_people_ = not_people_ || k.look.more & ParticleLook::kNotPeople;
        if (!count) continue;                          // the bands have theirs
        GpuEmitter g = {};
        std::memcpy(g.color, e.color, sizeof g.color);
        std::copy_n(e.size, 3, g.size);
        g.look = look_[e.kind];
        g.fade = e.fade;
        near_by(e, g);
        g.went = went;
        if (k.look.more & ParticleLook::kTellsMotion) moved_by(e, g.moved);
        for (int j = 0; j < 3; ++j) g.place[j] = e.on_screen ? screen.to[j][3] : e.axes[4 * j + 3];
        if (e.on_screen) g.share = 1 / (screen.unit * Screen::kDeep);
        if (k.look.more & (ParticleLook::kSunFlare | ParticleLook::kMoonFlare)) {
            const bool moon = k.look.more & ParticleLook::kMoonFlare;
            const Sky& sky = c.scene->effects->sky;
            for (int j = 0; j < 3; ++j) g.place[j] = c.uniforms->eye[j] + 900 * (moon ? sky.moon.direction : sky.sun_direction)[j];
            g.share = all->flare_wide[moon];
            g.fade *= all->flare;
            if (!moon && !(sky.sun_size > 0)) g.fade = 0;
        }
        std::memcpy(emitters + emitter_count++, &g, sizeof g);
    }
    add_sheets();
    // What stands still is drawn as without all this, unless it covers something that runs: then it takes its part away.
    bool ran = false;
    for (const Stage stage : {Stage::AirEarly, Stage::Swung, Stage::Air, Stage::MarksOver})
        for (Run& r : runs_)
            if (r.stage == stage) {
                r.counts = r.shape.runs || (ran && r.covers);
                ran |= r.shape.runs;
            }
    if (particles_) shared_->dev->flush_buffer(frames_[c.slot]);
}

// Makes this frame's buffer large enough for so much of each part, and gives them their places in it.
bool ParticlesPart::room(Context& c, const VkDeviceSize (&bytes)[kFrameParts]) {
    const VkDeviceSize align = std::max<VkDeviceSize>(shared_->dev->properties().limits.minStorageBufferOffsetAlignment, 16);
    VkDeviceSize all = 0;
    for (uint32_t i = 0; i < kFrameParts; ++i) {
        parts_[i] = {VK_NULL_HANDLE, all, std::max<VkDeviceSize>(bytes[i], 16)};
        all += (parts_[i].range + align - 1) / align * align;
    }
    gfx::Buffer& b = frames_[c.slot];
    const VkDeviceSize size = std::max<VkDeviceSize>(all * 3 / 2, 256 * 1024);
    if (all * 4 > b.size || b.size <= 256 * 1024) fits_[c.slot] = c.number;
    if (!b || b.size < all || c.number - fits_[c.slot] > kMeshAge) {   // too small, or long far too large
        fits_[c.slot] = c.number;
        old_.push_back(b);
        b = {};
        if (shared_->dev->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own particles") != VK_SUCCESS ||
            !b.mapped) {
            if (b) shared_->dev->destroy_buffer(b);
            b = {};
            NXLOG_E(kTag, "no memory for %llu bytes of particles", static_cast<unsigned long long>(all));
            return false;
        }
    }
    for (auto& p : parts_) p.buffer = b.buffer;
    return true;
}

void ParticlesPart::bind(Context& c, uint32_t which, const VkDescriptorImageInfo& depth) {
    const VkDescriptorSet set = sets_[c.slot * kSets + which];
    const VkDescriptorBufferInfo mesh = {meshes_.buffer, 0, VK_WHOLE_SIZE}, exposure = {exposure_ ? exposure_ : meshes_.buffer, 0, VK_WHOLE_SIZE},
                                 fog = {c.fog_buffer ? c.fog_buffer : no_fog_.buffer, 0, sizeof(FogNumbers)};
    // Without a picture behind, which only happens when there was no memory for it, those that show it are left out.
    const VkDescriptorImageInfo behind = c.behind_color ? VkDescriptorImageInfo{smooth_, c.behind_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL} : depth,
                                people = c.surface_image ? VkDescriptorImageInfo{sampler_, c.surface_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL} : depth;
    push_.to_stored[0][3] = static_cast<float>(c.area.extent.width) / static_cast<float>(c.extent.width);
    push_.to_stored[1][3] = static_cast<float>(c.area.extent.height) / static_cast<float>(c.extent.height);
    push_.to_stored[2][3] = c.behind_color ? 1.0f : 0.0f;
    push_.people = c.surface_image ? 1 : 0;
    std::copy_n(c.to_scene, 4, push_.to_scene);
    VkWriteDescriptorSet w[12];
    for (uint32_t i = 0; i < 11; ++i) {
        const bool picture = i == 5 || i == 8 || i == 10;
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, picture ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                i == 5 ? &depth : i == 8 ? &behind : i == 10 ? &people : nullptr, picture ? nullptr : i < 4 ? &parts_[i] : i == 4 ? &mesh : i == 7 ? &parts_[kInOrder] : i == 9 ? &parts_[kBandPoints] : &exposure, nullptr};
    }
    w[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 11, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &fog, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 12, w, 0, nullptr);
    bind_shared(c, *shared_, layout_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push_, &push_);
}

void ParticlesPart::draw(Context& c, Stage stage) {
    if (!drawn(stage)) return;
    const uint64_t start = now_ns();
    const bool late = stage == Stage::Overlay;
    bind(c, late ? 3 : stage == Stage::Swung ? 4 : stage == Stage::MarksOver ? 2 : stage == Stage::Air ? 1 : 0, {sampler_, c.depth, c.depth_layout});
    // As ParticleTest has them. The depth is 1 at the camera and 0 far away.
    static constexpr VkCompareOp kTests[] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
                                             VK_COMPARE_OP_LESS, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    VkPipeline bound = VK_NULL_HANDLE;
    uint32_t tested = ~0u, written = ~0u;
    const auto one = [&](VkPipeline pipe, uint32_t test, uint32_t writes, uint32_t vertex, uint32_t vertices, uint32_t first, uint32_t count) {
        if (pipe != bound) vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        if (test != tested) vkCmdSetDepthCompareOp(c.cb, kTests[test & 7]);
        if (writes != written) vkCmdSetDepthWriteEnable(c.cb, writes);
        bound = pipe;
        tested = test;
        written = writes;
        ++c.stats.draws;
        ++draws_;
        vkCmdDraw(c.cb, vertices, count, vertex, first);
    };
    vkCmdSetDepthTestEnable(c.cb, VK_TRUE);
    for (const Run& r : runs_) {
        if (r.stage != stage) continue;
        const Shape& s = r.shape;
        const uint32_t n = r.counts ? kLayRuns : s.pipe + (late ? kLayLate : 0);
        const bool plain = s.plain && pipes_[1][n];
        const VkPipeline pipe = plain ? pipes_[1][n] : pipeline(c, n, s.lamps);
        const uint32_t test = static_cast<uint32_t>(s.test), writes = s.writes && c.depth_writes;
        const bool cut = s.cut != Shape::Cut::None && !late;   // the late picture may hold less than nothing: it is taken from the one behind
        const uint32_t at_once = cut && s.cut != Shape::Cut::Once ? 1 : r.count;
        uint32_t piece = s.vertices;
        if (cut && s.cut == Shape::Cut::EachLayer) {
            const uint32_t pieces = std::clamp(kMostPiecesOfAll / std::max(layered_, 1u), 1u, kMostPieces), triangles = s.vertices / 3;
            piece = 3 * std::max((triangles + pieces - 1) / pieces, 1u);
        }
        c.stats.running_draws += r.counts;
        c.stats.instances += r.count;
        for (uint32_t i = 0; i < r.count; i += at_once)
            for (uint32_t v = 0; v < s.vertices; v += piece) {
                const uint32_t vertices = std::min(piece, s.vertices - v);
                c.stats.plain_draws += plain;
                one(pipe, test, writes, s.first_vertex + v, vertices, r.first + i, at_once);
                if (cut)                               // it wrote its own depth there
                    one(pipes_[0][kFloor], writes ? test | static_cast<uint32_t>(ParticleTest::Same) : test, 0, s.first_vertex + v, vertices, r.first + i, at_once);
            }
    }
    draw_ns_ += now_ns() - start;
}

void ParticlesPart::draw_motion(Context& c, VkDescriptorSet) {
    if (!c.scene_depth || !late_motion()) return;
    c.to_scene[0] = 1 / static_cast<float>(c.extent.width);
    c.to_scene[1] = 1 / static_cast<float>(c.extent.height);
    c.to_scene[2] = c.to_scene[3] = 0;
    bind(c, kStages, {sampler_, c.scene_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, tells_);
    for (const Run& r : runs_) {
        if (!r.shape.tells || r.stage == Stage::Overlay) continue;   // those come after the smoothing
        const uint32_t people = push_.people | static_cast<uint32_t>(r.shape.test) << 1;
        vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, offsetof(Push, people), sizeof people, &people);
        vkCmdDraw(c.cb, r.shape.vertices, r.count, r.shape.first_vertex, r.first);
    }
}
}  // namespace

bool particles_beside_for_test = false;

std::unique_ptr<Part> make_particles_part() { return std::make_unique<ParticlesPart>(); }

}  // namespace nxrt::own
