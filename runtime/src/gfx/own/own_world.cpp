// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's world part: the solid objects of an own::Scene. Draws are sorted by pipeline and geometry, equal geometry becomes one
// instanced draw, and the transforms go into one storage buffer per frame in flight. Materials with holes are drawn after the solid ones, by a
// pipeline of their own: only they need a texture before the depth of a pixel is known. Both are drawn in two steps, the
// solid ones in one without [gfx] own_world_depth_first.
// Back faces are left out unless the material is two-sided.
#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "own_lamp_sides.h"
#include "own_mark_buffer.h"
#include "own_orders.h"
#include "own_part.h"
#include "own_pushes.h"
#include "own_textures.h"
#include "own_world_clear.h"
#include "own_world_motion.h"
#include "own_world_order.h"
#include "own_world_shadow.h"

namespace nxrt::own {
bool world_steps_differ_for_test = false;
namespace {
constexpr const char* kTag = "own";
#include "shaders/spv/world.frag.inc"
#include "shaders/spv/world_surfaces.frag.inc"
#include "shaders/spv/world.vert.inc"
#include "shaders/spv/world_baked.vert.inc"
#include "shaders/spv/world_cut.frag.inc"
#include "shaders/spv/world_cut_depth.frag.inc"
#include "shaders/spv/world_cut_surfaces.frag.inc"
#include "shaders/spv/world_plain.frag.inc"
#include "shaders/spv/world_plain_surfaces.frag.inc"
#include "shaders/spv/world_view.frag.inc"

constexpr int kAttributes = 6;           // position, normal, uv, uv2, tangent, pivot: the locations of shaders/world.vert
using Attributes = std::array<const Attribute*, kAttributes>;
Attributes attributes(const Geometry& g) { return {&g.position, &g.normal, &g.uv, &g.uv2, &g.tangent, &g.pivot}; }

constexpr VkShaderStageFlags kPushStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

constexpr uint32_t kNoAttribute = VK_FORMAT_R32G32B32A32_SFLOAT;   // read from zero_ with stride 0

constexpr uint32_t kNoPivot = VK_FORMAT_R32G32_UINT;               // its shader reads whole numbers

constexpr uint32_t kMaxStride = 2048;                              // every Vulkan device allows it

// What sets a draw apart from its neighbours, besides its geometry. The faces are not part of the pipeline.
struct Look {
    bool cut_out = false, two_sided = true;   // cut_out: or it fades out in dots
    bool mirrored = false;                // its transform turns front faces into back ones
    bool baked = false;                   // pictures move it: a vertex shader of its own, and only it has the pivot
    auto operator<=>(const Look&) const = default;
};
uint32_t look_bits(const WorldShadows::Item& i) { return i.holes << 3 | i.two_sided << 2 | i.mirrored << 1 | uint32_t{i.baked}; }   // sorts as a Look
Look look_of(const WorldShadows::Item& i) { return {i.holes, i.two_sided, i.mirrored, i.baked}; }
int attribute_count(const Look& l) { return l.baked ? kAttributes : kAttributes - 1; }

bool mirrors(const Instance& i) {
    const float* m = i.world;
    return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]) < 0;
}

// Whether any part of it can be nearer to the camera than `meters`. A mesh without known bounds can.
bool within(const Bounds& b, const Instance& o, const float* eye, float meters) {
    if (b.extent[0] < 0) return true;
    const float* m = o.world;
    float away = 0, radius = 0;           // of the sphere around the box
    for (int r = 0; r < 3; ++r) {
        const float d = m[4 * r] * b.center[0] + m[4 * r + 1] * b.center[1] + m[4 * r + 2] * b.center[2] + m[4 * r + 3] - eye[r];
        const float e = std::abs(m[4 * r]) * b.extent[0] + std::abs(m[4 * r + 1]) * b.extent[1] + std::abs(m[4 * r + 2]) * b.extent[2];
        away += d * d;
        radius += e * e;
    }
    return !(std::sqrt(away) > std::sqrt(radius) + meters);   // also when it is not a number
}

// [gfx] own_surface_view: 0 is the picture, the others as in shaders/world_surface.glsl.
uint32_t surface_view() {
    static constexpr const char* names[] = {"", "color", "normal", "roughness", "metal", "glow"};
    const std::string v = config_get_str("gfx", "own_surface_view", "");
    for (uint32_t i = 0; i < std::size(names); ++i)
        if (v == names[i]) return i;
    NXLOG_W(kTag, "[gfx] own_surface_view = %s: not known", v.c_str());
    return 0;
}

class WorldPart final : public Part {
public:
    const char* name() const override { return "world"; }
    bool init(const Shared& shared) override;
    void shutdown() override;
    void ahead(Round round) override;
    void try_again() override {
        for (auto& [key, p] : pipelines_) {   // they stay where they are: others point at them
            p.again = !p.handle;
            if (p.again) p.asked = 0;
            p.refused = kNotRefused;
            for (auto& m : p.marked)
                if (m && !*m) m.reset();
        }
        shadows_.try_again();
        motion_.try_again();
        clear_.try_again();
    }
    void prepare(Context& c) override;
    ShadowCasters shadow_casters(const Context& c, const ShadowView& view) const override {
        return shadows_.casters(c, view, c.scene->world->shadow_draws.empty() ? order_ : casters_, push_.first_material);
    }
    void draw_shadow(Context& c, const ShadowView& view) override {
        shadows_.draw(c, view, c.scene->world->shadow_draws.empty() ? order_ : casters_, sets_[c.slot], zero_,
                      {{}, push_.first_material, push_.time, 1, 0, {push_.wind[0], push_.wind[1], push_.wind[2], push_.wind[3]}});
    }
    void draw(Context& c, Stage stage) override;
    bool in_scene(Stage s) const override { return s == Stage::Solid || s == Stage::SolidLit || s == Stage::Transparent; }
    bool wants_behind() const override { return clear_.wants_behind(); }
    float reads_behind_color() const override { return clear_.reads_behind_color(); }
    bool prepare_water(Context& c) override { return clear_.prepare_water(c); }
    void water_shortage(const Context& c) override { clear_.water_shortage(c); }
    void trace_water(Context& c) override { clear_.trace(c, zero_); }
    void keep_water(Context& c, VkImageView color, VkImageView depth) override { clear_.keep(c, color, depth); }
    bool draw_seen(Context& c) override { return clear_.draw(c, zero_, WorldClear::Pass::Seen); }
    bool wants_people(const Context& c) const override { return clear_.wants_people() && c.scene->characters && !c.scene->characters->meshes.empty(); }
    bool wants(Stage s, const Context&) const override { return s == Stage::Mist && clear_.has_mist(); }
    void look_for_motion(Context& c) override;
    bool late_motion() const override { return clear_.has_pictures(); }
    void draw_motion(Context& c, VkDescriptorSet motion) override {
        if (!c.reuse_water_motion) motion_.draw(c, motion);
        clear_.draw_motion(c, motion);
    }

private:
    // Things with holes can be drawn twice: first where they are, by a small shader, then the colour of only the points that are seen. The graphics card
    // cannot know before a shader has run whether such a thing hides what is behind it, and grass hides a lot of grass. The second step colours
    // where the depth is equal, as the game does: of two things in the same place the last one is seen, in all pictures that are drawn. It still
    // looks for the holes, because the depth at a hole can be that of the other thing. Where it writes no depth, that costs no early test.
    // Solid things hide each other as well, and the light of a point costs much more than its place: with depth_first_ all of them go first, without
    // any fragment shader, and only what is seen is lit. Both steps use the same vertex shader, whose place is invariant.
    enum class Step : uint8_t { Whole, Depth, Color };
    struct PipelineKey {
        std::array<uint32_t, kAttributes> formats;
        Step step = Step::Whole;
        bool strip = false, cut_out = false, baked = false, surfaces = false, projected = false;   // cut_out and baked: as in Look
        bool one_layer = false, common = false, lamp_shadows = false;   // as in PipelineDesc
        auto operator<=>(const PipelineKey&) const = default;
    };
    using Item = WorldShadows::Item;
    WorldShadows shadows_;
    WorldMotion motion_;
    WorldClear clear_;
    void select(Context& c);
    struct Streams {
        std::array<VkBuffer, kAttributes> buffers;
        std::array<VkDeviceSize, kAttributes> offsets, strides, sizes;
        bool operator==(const Streams&) const = default;
    };
    struct Batch {                        // neighbours in order_ that one command draws
        VkPipeline depth, color;          // depth: null for what is drawn in one step
        VkCullModeFlags cull;
        bool clockwise;                   // front faces are, as seen on the target
        bool dynamic_rate;                // only for color
        Streams streams;
        Range indices;
        VkIndexType type;
        uint32_t attributes, count, first, instances;
        int32_t base;
    };
    void batches(Context& c);
    // Alpha tests, LOD transitions and fading near the camera need an independent coverage decision per pixel.
    bool dynamic_rate(bool cut_out) const { return !cut_out && shared_->dev->features().fragment_shading_rate; }
    void record(Context& c, std::span<const Batch> list, bool depth_only);
    struct Push {                         // as in shaders/world_push.glsl
        uint32_t first_material = 0;      // of the scene's materials in the frame's list
        uint32_t view = 0;
        float time = 0;
        uint32_t near_fade = 0;
        float wind[4] = {};
        float exposure = 0;
    };
    struct Pipeline {
        VkPipeline handle = VK_NULL_HANDLE;
        Pipeline* other = nullptr;   // plain pipeline with the other attachment set
        std::optional<VkPipeline> marked[2];   // with marks, and with the shadows from lamps as well
        bool again = false;          // it is not there yet, or could not be made: look a second time
        Refused refused = kNotRefused;
        uint64_t asked = 0;          // orders_made and one more when it was asked for the last time, and what for. 0: never
        Urgency urgency = Urgency::Rare;
    };
    Pipeline& pipeline(const PipelineKey& key);
    VkPipeline make(const PipelineKey& key, bool& later, Refused& refused);   // later: ask again
    bool instance_buffer(Context& c, VkDeviceSize bytes);
    void advance_pushes(const PlantPushes& now);
    void push_plants(Context& c);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, vs_baked_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE, fs_cut_ = VK_NULL_HANDLE, fs_cut_depth_ = VK_NULL_HANDLE;
    VkShaderModule surfaces_ = VK_NULL_HANDLE, surfaces_cut_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer instances_[kSlots];
    Shortage no_instances_;
    AllocationRetry no_push_;
    struct PushHead { float corner[2], grass, leaves; };   // Pushes in shaders/sway.glsl begins with it, the cells follow
    PushMap push_map_;
    // The map as the graphics card has it. A frame reads its own and the last one's, so one is free again when both frames are through. Made when
    // somebody pushes a plant.
    struct PushCopy {
        gfx::Buffer buffer;
        PushMap::Filled filled;
        uint32_t slots = 0;               // a bit for each slot whose commands may still read it
    };
    PushCopy pushes_[2 * kSlots];
    uint64_t push_place_ = 0;             // PlantPushes' of the last picture
    uint32_t push_number_ = 0, push_emptied_ = 0;
    double push_clock_ = 0;
    PushCopy *push_now_ = nullptr, *push_before_ = nullptr;   // of this frame and the last one. Null: nothing was pushed
    gfx::Buffer zero_;                    // the value of an attribute a mesh does not have
    bool depth_first_ = true;             // [gfx] own_world_depth_first
    std::map<PipelineKey, Pipeline> pipelines_;
    bool later_ = false;                  // pipeline has said that one is not ready, so this frame is not shown
    std::vector<Item> casters_;
    std::vector<Item> order_;             // this frame's usable draws
    GeometryNumbers geometries_;
    std::vector<uint32_t> draw_guesses_, caster_guesses_;
    std::vector<uint64_t> sort_keys_, sort_keys_other_;   // these are only there to keep their memory
    std::vector<Item> sorted_;
    std::vector<Batch> batches_;          // of the view that is drawn
    Push push_;
};

bool WorldPart::init(const Shared& shared) {
    shared_ = &shared;
    VkDevice d = shared.dev->device();
    set_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
                                      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}}, kSlots)) return false;
    const VkPushConstantRange push = {kPushStages, 0, sizeof push_};
    layout_ = part_layout(shared, set_layout_, &push);
    vs_ = make_module(d, kWorldVert, sizeof kWorldVert);
    const bool textures = shared.textures->indexed();
    push_.view = textures ? surface_view() : 0;
    depth_first_ = config_get_bool("gfx", "own_world_depth_first", true);
    fs_ = push_.view ? make_module(d, kWorldViewFrag, sizeof kWorldViewFrag)
          : textures ? make_module(d, kWorldFrag, sizeof kWorldFrag)
                     : make_module(d, kWorldPlainFrag, sizeof kWorldPlainFrag);
    if (textures && !push_.view && (!(fs_cut_ = make_module(d, kWorldCutFrag, sizeof kWorldCutFrag)) ||
                                    !(fs_cut_depth_ = make_module(d, kWorldCutDepthFrag, sizeof kWorldCutDepthFrag)))) return false;
    if (!layout_ || !vs_ || !fs_) return false;
    if (textures && !(vs_baked_ = make_module(d, kWorldBakedVert, sizeof kWorldBakedVert))) return false;
    if (shared.surfaces) {
        surfaces_ = textures ? make_module(d, kWorldSurfacesFrag, sizeof kWorldSurfacesFrag)
                             : make_module(d, kWorldPlainSurfacesFrag, sizeof kWorldPlainSurfacesFrag);
        if (textures) surfaces_cut_ = make_module(d, kWorldCutSurfacesFrag, sizeof kWorldCutSurfacesFrag);
        if (!surfaces_ || (textures && !surfaces_cut_)) {
            NXLOG_E(kTag, "no world shader for surfaces: leaving out screen shadows");
            part_failed("surfaces");
        }
    }
    if (shared.dev->create_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &zero_, "own zero attribute") != VK_SUCCESS || !zero_.mapped)
        return false;
    std::memset(zero_.mapped, 0, 64);
    shared.dev->flush_buffer(zero_);
    shadows_.init(shared, set_layout_);
    if (shared.motion_layout && !motion_.init(shared)) return false;
    return clear_.init(shared);
}

// One for each fragment shader and what it is specialized for: that is what takes the driver its time. With another vertex layout it has them again at once.
void WorldPart::ahead(Round round) {
    if (round == Round::Small) {
        clear_.ahead();
        if (shared_->motion_layout) motion_.ahead();
        return;
    }
    const bool rare = round == Round::Rest;
    PipelineKey plain;
    plain.formats = {VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_A2B10G10R10_SNORM_PACK32, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_A2B10G10R10_SNORM_PACK32, 0};
    plain.surfaces = shared_->surfaces;   // ^ the most usual one: not every driver has the shaders at once with another
    std::vector<PipelineKey> keys;
    for (const bool holes : {false, true}) {
        const bool twice = holes ? fs_cut_depth_ != VK_NULL_HANDLE : depth_first_;
        if (!twice && holes) continue;
        plain.cut_out = holes;
        plain.step = twice ? Step::Color : Step::Whole;
        keys.push_back(plain);
        plain.step = Step::Depth;
        if (twice) keys.push_back(plain);
    }
    if (rare && vs_baked_)                    // moved by pictures. No such material has holes
        for (size_t i = 0, n = keys.size(); i < n; ++i) {
            if (keys[i].cut_out) continue;
            keys.push_back(keys[i]);
            keys.back().baked = true;
            keys.back().formats.fill(kNoAttribute);
            keys.back().formats.back() = kNoPivot;
        }
    const size_t kinds = keys.size();
    if (shared_->surfaces && shared_->textures->indexed())
        for (size_t i = 0; i < kinds; ++i)
            if (keys[i].step != Step::Depth) {
                keys.push_back(keys[i]);
                keys.back().projected = true;
            }
    if (rare && shared_->surfaces)            // and for a view without surface images
        for (size_t i = 0; i < kinds; ++i) {
            keys.push_back(keys[i]);
            keys.back().surfaces = false;
        }
    if (rare)                                 // and for materials with one layer or without rare looks, which have the others until these are there
        for (size_t i = 0, n = keys.size(); i < n; ++i)
            if (keys[i].step != Step::Depth && !keys[i].baked && keys[i].surfaces == shared_->surfaces) {
                keys.push_back(keys[i]);
                keys.back().one_layer = true;
                keys.push_back(keys[i]);
                keys.back().common = true;
            }
    for (const PipelineKey& key : keys) (void)pipeline(key);   // what the first round had is asked for again, and that is all
}

void WorldPart::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    VkDevice d = dev.device();
    shadows_.shutdown();
    motion_.shutdown();
    clear_.shutdown();
    for (auto& [key, p] : pipelines_) drop(d, p.handle);
    pipelines_.clear();
    drop(d, vs_);
    drop(d, vs_baked_);
    drop(d, fs_);
    drop(d, fs_cut_);
    drop(d, fs_cut_depth_);
    drop(d, surfaces_);
    drop(d, surfaces_cut_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (gfx::Buffer& b : instances_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    for (PushCopy& p : pushes_) {
        if (p.buffer) dev.destroy_buffer(p.buffer);
        p = {};
    }
    push_now_ = push_before_ = nullptr;
    push_map_ = {};
    if (zero_) dev.destroy_buffer(zero_);
    zero_ = {};
    shared_ = nullptr;
}

// For every scene, also one without plants or without anything: another one of the same frame can have them, and footprints fade all the time.
void WorldPart::advance_pushes(const PlantPushes& now) {
    PlantPushes p = now;
    if (p.place != push_place_ || p.emptied != push_emptied_) {
        push_map_ = {};
        push_before_ = nullptr;           // or what bends in this picture would seem to have come from there
    } else if (p.number && p.number == push_number_) {
        return;
    } else if (p.number && push_number_ && p.clock > push_clock_) {
        p.lasts(p.clock - push_clock_);   // with the frames that were not drawn, as if who pushes now had stood there since
    }
    if (p.count || push_map_.any()) push_map_.step(p);
    push_place_ = p.place;
    push_emptied_ = p.emptied;
    push_number_ = p.number;
    push_clock_ = p.clock;
}

// Before instance_buffer, which binds it.
void WorldPart::push_plants(Context& c) {
    const Scene& scene = *c.scene->world;
    const PlantPushes& p = scene.pushes;
    if (!push_map_.any() || std::ranges::none_of(scene.materials, [](const Material& m) { return m.sway == Sway::Leaf || m.sway == Sway::Grass; })) return;
    PushCopy* copy = nullptr;
    for (PushCopy& one : pushes_)         // one that is there already, if there is
        if (!one.slots && &one != push_before_ && (!copy || (!copy->buffer && one.buffer))) copy = &one;
    if (!copy) return;
    gfx::Buffer& b = copy->buffer;
    if (!b) {
        if (no_push_.waits(c.number)) return;
        const VkDeviceSize bytes = sizeof(PushHead) + sizeof(PushMap::Packed) * PushMap::kEdge * PushMap::kEdge;
        if (shared_->dev->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own pushed plants") != VK_SUCCESS || !b.mapped) {
            no_push_.note(false, c.number);
            if (b) shared_->dev->destroy_buffer(b);
            b = {};
            return;
        }
        std::memset(b.mapped, 0, static_cast<size_t>(bytes));
        no_push_ = {};
        copy->filled = {};
    }
    const PushHead head = {{p.corner[0], p.corner[1]}, p.grass, p.leaves};
    std::memcpy(b.mapped, &head, sizeof head);
    push_map_.write(reinterpret_cast<PushMap::Packed*>(static_cast<char*>(b.mapped) + sizeof head), copy->filled);
    shared_->dev->flush_buffer(b);
    push_now_ = copy;
}

bool WorldPart::instance_buffer(Context& c, VkDeviceSize bytes) {
    gfx::Buffer& b = instances_[c.slot];
    if (!b || !b.mapped || b.size < bytes) {
        if (no_instances_.waits(c.number)) return false;
        shared_->retired->push(b, c.number);
        b = {};
        const VkDeviceSize size = std::max<VkDeviceSize>(bytes + bytes / 2, 256 * 1024);
        const bool made = shared_->dev->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own instances") == VK_SUCCESS && b.mapped;
        if (!no_instances_.note(made, "own instances", size, c.number)) return false;
    }
    const VkDescriptorBufferInfo bi[] = {{b.buffer, 0, VK_WHOLE_SIZE}, {c.exposure_buffer ? c.exposure_buffer : zero_.buffer, 0, 6 * sizeof(float)},
                                         {push_now_ ? push_now_->buffer.buffer : zero_.buffer, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[std::size(bi)];   // one each: other shader stages read them
    for (uint32_t i = 0; i < std::size(bi); ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = sets_[c.slot];
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets(shared_->dev->device(), static_cast<uint32_t>(std::size(w)), w, 0, nullptr);
    return true;
}

WorldPart::Pipeline& WorldPart::pipeline(const PipelineKey& key) {
    const auto [it, fresh] = pipelines_.try_emplace(key);
    Pipeline& result = it->second;
    if (fresh || result.again) {
        const uint64_t made = orders_made() + 1;
        // No other one was finished since it was asked for: the answer is the same.
        bool later = !fresh && result.asked == made && result.urgency >= OrderAhead::urgency();
        if (!later) {
            result.urgency = result.asked ? std::max(result.urgency, OrderAhead::urgency()) : OrderAhead::urgency();
            result.asked = made;
            result.again = true;            // until it is there or has failed
            result.handle = make(key, later, result.refused);
            result.again = later;           // a failure is kept too, so it is tried and logged once
        }
        later_ = later_ || (later && !OrderAhead::on());
    }
    if (shared_->surfaces && !key.projected && (!result.other || !(result.again || result.other->asked || OrderAhead::on()))) {
        auto other = key;
        other.surfaces = !key.surfaces;
        if (!result.other) {                // also when the surfaces came back later than this was made
            const auto [twin, missing] = pipelines_.try_emplace(other);
            if (missing) twin->second.again = true;
            result.other = &twin->second;
            twin->second.other = &result;
        }
        if (!result.again && !result.other->asked && !OrderAhead::on()) {   // no frame waits for that one
            const OrderAhead ahead;
            (void)pipeline(other);
        }
    }
    return result;
}

VkPipeline WorldPart::make(const PipelineKey& key, bool& later, Refused& refused) {
    const auto& formats = key.formats;
    const auto count = static_cast<uint32_t>(key.baked ? kAttributes : kAttributes - 1);
    VkVertexInputBindingDescription bind[kAttributes];
    VkVertexInputAttributeDescription attr[kAttributes];
    bool usable = !key.baked || vs_baked_;
    for (uint32_t i = 0; i < count; ++i) {
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(shared_->dev->physical(), static_cast<VkFormat>(formats[i]), &fp);
        usable = usable && formats[i] != VK_FORMAT_UNDEFINED && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
        bind[i] = {i, 0, VK_VERTEX_INPUT_RATE_VERTEX};   // the stride is dynamic
        attr[i] = {i, i, static_cast<VkFormat>(formats[i]), 0};
    }
    VkPipeline p = VK_NULL_HANDLE;
    if (usable) {
        PipelineDesc pd;
        pd.name = key.projected ? "the world, with marks" : key.surfaces ? (key.cut_out ? "the world, holes, with surfaces" : "the world, with surfaces") : key.cut_out ? "the world, holes" : "the world";
        pd.layout = layout_;
        pd.vs = key.baked ? vs_baked_ : vs_;
        const bool holes = key.cut_out && fs_cut_;
        // The depth of a solid without holes needs no fragment shader: that is what the first step is quick by.
        pd.fs = key.step == Step::Depth ? (key.cut_out ? fs_cut_depth_ : VK_NULL_HANDLE) : key.surfaces ? (holes ? surfaces_cut_ : surfaces_) : holes ? fs_cut_ : fs_;
        if (key.step == Step::Depth) pd.name = pd.fs ? "the world, depth, holes" : "the world, depth";
        else if (key.step == Step::Color && !key.cut_out && !key.projected) pd.name = key.surfaces ? "the world, after its depth, with surfaces" : "the world, after its depth";
        if (key.one_layer) pd.name = key.projected ? "the world, one layer, with marks" : "the world, one layer";
        if (key.lamp_shadows) pd.name = key.one_layer ? "the world, one layer, with marks and shadows from lamps" : "the world, with marks and shadows from lamps";
        pd.surfaces = key.surfaces;
        pd.projected = key.projected;
        if (key.common) pd.name = key.lamp_shadows ? "the world, common, with marks and shadows from lamps" : key.projected ? "the world, common, with marks" : "the world, common";
        pd.one_layer = key.one_layer;
        pd.common = key.common;
        pd.lamp_shadows = key.lamp_shadows;
        pd.no_color = key.step == Step::Depth;
        pd.dynamic_rate = !pd.no_color && dynamic_rate(key.cut_out);
        pd.vertex.vertexBindingDescriptionCount = pd.vertex.vertexAttributeDescriptionCount = count;
        pd.vertex.pVertexBindingDescriptions = bind;
        pd.vertex.pVertexAttributeDescriptions = attr;
        pd.dynamic_stride = pd.dynamic_faces = true;
        pd.robust_vertices = shared_->dev->features().ubo_robustness > 0;
        pd.topology = key.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pd.color = kSceneFormat;
        pd.depth = kDepthFormat;
        pd.depth_test = pd.depth_write = true;
        if (key.step == Step::Color) { pd.depth_write = false; pd.compare = VK_COMPARE_OP_EQUAL; }
        else if (key.step == Step::Whole) pd.compare = VK_COMPARE_OP_GREATER_OR_EQUAL;   // the last one of a place, as in two steps and in the game
        (void)short_here();
        p = make_pipeline(shared_->dev->device(), pd, later);
    }
    if (later) return p;
    refused = p || !usable ? kNotRefused : refused_here();
    if (p) NXLOG_I(kTag, "world pipeline %zu: position %u, normal %u, uv %u %u, tangent %u%s%s%s", pipelines_.size(), formats[0], formats[1], formats[2], formats[3],
                   formats[4], key.strip ? ", strip" : "", key.cut_out ? ", cut-out" : "",
                   key.one_layer ? ", one layer" : key.common ? ", common" : key.baked ? ", moved by pictures" : key.step == Step::Depth ? ", depth" : key.step == Step::Color ? ", colour" : "");
    else if (key.one_layer || key.common) NXLOG_W(kTag, "no pipeline for things of %s on position %u, normal %u, uv %u %u, tangent %u: the one for all materials draws them, which is slower",
                                      key.one_layer ? "one layer" : "common materials", formats[0], formats[1], formats[2], formats[3], formats[4]);
    else if (key.projected) NXLOG_W(kTag, "no pipeline for projected marks on position %u, normal %u, uv %u %u, tangent %u: drawing plain scenery",
                                      formats[0], formats[1], formats[2], formats[3], formats[4]);
    else NXLOG_W(kTag, "no world pipeline for position %u, normal %u, uv %u %u, tangent %u: its draws are %s", formats[0], formats[1], formats[2], formats[3],
                   formats[4], key.step != Step::Whole ? "not made in two steps" : usable ? "missing, and the game's picture stays" : "left out");
    return p;
}

void WorldPart::prepare(Context& c) {
    const uint32_t mine = 1u << c.slot;
    for (PushCopy& p : pushes_) p.slots &= ~mine;   // the slot's earlier commands have finished
    push_before_ = push_now_;
    push_now_ = nullptr;
    select(c);
    for (PushCopy* p : {push_now_, push_before_})
        if (p) p->slots |= mine;
    clear_.prepare(c, push_.first_material);
    if (!order_.empty() || !casters_.empty()) shared_->dev->flush_buffer(instances_[c.slot]);
}

// The card may be drawing with these instances already. What is written into them here is the number that only the step for the motion reads.
void WorldPart::look_for_motion(Context& c) {
    const gfx::Buffer& sorted = instances_[c.slot];
    motion_.prepare(c, order_, order_.empty() ? nullptr : static_cast<Instance*>(sorted.mapped), sorted, push_.first_material,
                    {push_now_ ? &push_now_->buffer : nullptr, push_before_ ? &push_before_->buffer : nullptr});
    if (!order_.empty()) shared_->dev->flush_buffer(sorted);
}

// Chooses and sorts the draws, and makes room for their instances.
void WorldPart::select(Context& c) {
    const Scene& scene = *c.scene->world;
    push_.first_material = shared_->textures->materials(c, scene.materials);   // the see-through things need them too, also where nothing solid is
    size_t instances = 0;
    geometries_.begin();
    auto prepare_list = [&](const std::vector<Draw>& draws, std::vector<Item>& order, std::vector<uint32_t>& guesses, uint32_t& dropped) {
        order.clear();
        guesses.resize(draws.size(), 0);
        for (uint32_t i = 0; i < draws.size(); ++i) {
            const Draw& w = draws[i];
            const Geometry& g = w.geometry;
            if (!w.instance_count || !g.index_count || !g.position.address || !g.index_address || (g.index_size != 2 && g.index_size != 4) ||
                g.index_address % g.index_size || std::max({g.position.stride, g.normal.stride, g.uv.stride, g.uv2.stride, g.tangent.stride, g.pivot.stride}) > kMaxStride ||
                w.first_instance > scene.instances.size() || w.instance_count > scene.instances.size() - w.first_instance) {
                ++dropped;
                continue;
            }
            const uint32_t material = scene.instances[w.first_instance].material_index;   // one for all instances of a draw
            Look look;
            bool cut_out = false, sways = false;
            if (material < scene.materials.size()) {
                const Material& m = scene.materials[material];
                look.two_sided = m.two_sided;
                look.baked = by_pictures(m.sway);
                sways = (m.sway == Sway::Cloth || m.sway == Sway::Leaf) && (scene.wind[3] > 0 || scene.pushes.leaves > 0);
                cut_out = m.cut_out;
                // Its shape is in the texture. Without that it would be a solid card.
                if (cut_out && !shared_->textures->has_color(push_.first_material + material)) { ++dropped; continue; }
                // What fades near the camera needs the shader with holes only there. Wind can move a thing out of its bounds: by a metre at most, a guess.
                const auto fades = [&] {
                    for (uint32_t k = 0; k < w.instance_count; ++k)
                        if (look.baked || within(w.bounds, scene.instances[w.first_instance + k], c.uniforms->eye, scene.near_fade[0] + 1.0f)) return true;
                    return false;
                };
                look.cut_out = cut_out || w.dots || m.whole < 1 || (m.fades_near > 0 && scene.near_fade[0] > 0 && fades());
            }
            const uint32_t shape = geometries_.number(g, guesses[i]);
            for (uint32_t k = w.first_instance, end = k + w.instance_count; k < end;) {
                const uint32_t first = k;
                look.mirrored = mirrors(scene.instances[k]);
                while (++k < end && mirrors(scene.instances[k]) == look.mirrored) {}
                order.push_back({i, cut_out, 0, first, k - first, look.two_sided, look.mirrored, look.cut_out, look.baked, sways, shape});
            }
            instances += w.instance_count;
        }
        // Of two leaves in the same place the last one here is seen. The game promises no order between two things (its own sort keeps none once a
        // list is long), so ours only has to be the same in each frame: by look, then by mesh, then as the scene lists them.
        geometries_.settle();
        sort_keys_.clear();
        for (const Item& item : order)
            sort_keys_.push_back(order_key(look_bits(item), geometries_.rank(item.shape), static_cast<uint32_t>(sort_keys_.size())));
        sort_order(sort_keys_, sort_keys_other_, geometries_.size());
        sorted_.clear();
        for (const uint64_t key : sort_keys_) sorted_.push_back(order[static_cast<uint32_t>(key)]);
        order.swap(sorted_);
    };
    prepare_list(scene.draws, order_, draw_guesses_, c.stats.dropped);
    prepare_list(scene.shadow_draws, casters_, caster_guesses_, c.stats.shadow_dropped);
    advance_pushes(scene.pushes);
    if (!instances) return;
    push_plants(c);
    if (!instance_buffer(c, instances * sizeof(Instance))) {
        c.no_memory = c.no_memory || !order_.empty();
        order_.clear();
        casters_.clear();
        return;
    }
    push_.time = scene.time;
    push_.exposure = c.exposure_aim;
    const auto near = [&](int i) { return static_cast<uint32_t>(std::clamp(scene.near_fade[i], 0.0f, 255.0f) * 256.0f); };
    push_.near_fade = near(0) | near(1) << 16;
    std::memcpy(push_.wind, scene.wind, sizeof push_.wind);
    // The shadow and colour passes read the same sorted instance stream.
    auto* out = static_cast<Instance*>(instances_[c.slot].mapped);
    uint32_t written = 0;
    for (std::vector<Item>* order : {&order_, &casters_}) {
        const std::vector<Draw>& draws = order == &order_ ? scene.draws : scene.shadow_draws;
        for (Item& item : *order) {
            item.base = written;
            for (uint32_t k = item.first, end = k + item.count; k < end; ++k) {
                Instance o = scene.instances[k];
                o.object = draws[item.draw].dots | static_cast<uint32_t>(draws[item.draw].sizes) << 30;   // kEven, kUneven. Only the CPU asks which object it is
                out[written++] = o;
            }
        }
    }
}

void WorldPart::draw(Context& c, Stage stage) {
    if (stage == Stage::Transparent || stage == Stage::Mist) clear_.draw(c, zero_, stage == Stage::Mist ? WorldClear::Pass::Mist : WorldClear::Pass::Water);
    if ((stage != Stage::Solid && stage != Stage::SolidLit) || order_.empty()) return;
    // Sorted: what is drawn in one step comes first, then of the others where they are. Their colour waits for the people and the crowd, whose depth is
    // there by then: what they hide is not lit.
    const auto whole = [&] { return static_cast<size_t>(std::ranges::find_if(batches_, [](const Batch& b) { return b.depth != VK_NULL_HANDLE; }) - batches_.begin()); };
    if (stage == Stage::SolidLit && whole() == batches_.size()) return;
    bind_shared(c, *shared_, layout_);
    const VkDescriptorSet set = sets_[c.slot];
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, layout_, kPushStages, 0, sizeof push_, &push_);
    if (stage == Stage::SolidLit) return record(c, std::span<const Batch>(batches_).subspan(whole()), false);
    batches(c);
    const std::span<const Batch> all = batches_;
    record(c, all.first(whole()), false);
    if (world_steps_differ_for_test) {
        Push later = push_;
        later.time += 1;
        later.wind[3] *= 0.5f;
        vkCmdPushConstants(c.cb, layout_, kPushStages, 0, sizeof later, &later);
    }
    record(c, all.subspan(whole()), true);
}

// Finds everything that a batch needs before any of it is drawn. Its two steps belong together: the depth without its colour is a black thing that
// hides what is behind it, and the colour alone finds only the depth of others.
void WorldPart::batches(Context& c) {
    const Scene& scene = *c.scene->world;
    batches_.clear();
    const Geometry* before = nullptr;       // of the last batch
    const auto* light = c.scene->light.get();
    const bool rare_light = has_rare_light(light) && !all_common_for_test;
    for (size_t i = 0; i < order_.size();) {
        const Geometry& g = scene.draws[order_[i].draw].geometry;
        const Look look = look_of(order_[i]);
        const size_t first = i++;
        while (i < order_.size() && look_of(order_[i]) == look && order_[i].shape == order_[first].shape) ++i;
        const auto leave_out = [&] { c.stats.dropped += static_cast<uint32_t>(i - first); };
        const auto format = [](const Attribute& a) { return a.address ? a.format : kNoAttribute; };
        const Attributes attrs = attributes(g);
        Batch b{};
        b.attributes = static_cast<uint32_t>(attribute_count(look));
        PipelineKey key;
        key.formats.fill(0);
        for (uint32_t k = 0; k < b.attributes; ++k) key.formats[k] = format(*attrs[k]);
        if (look.baked && !attrs[5]->address) key.formats[5] = kNoPivot;
        key.strip = g.strip;
        key.cut_out = look.cut_out;
        b.dynamic_rate = dynamic_rate(key.cut_out);
        key.baked = look.baked;
        b.cull = look.two_sided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
        b.clockwise = (c.viewport.height > 0) != look.mirrored;   // above 0: the picture's first row is its bottom
        key.surfaces = c.surfaces;
        const auto receives = [&](const Item& item) {
            const uint32_t m = scene.instances[item.first].material_index;
            return m >= scene.materials.size() || scene.materials[m].casts != Casts::Grass;
        };
        // Most things have one picture and nothing else, and most others only layers or a glow. They get programs without the rest, which take the card
        // less room for each point. These do not know what few places have either: rectangles that shine, and land in a light of its own.
        const auto all = [&](bool (Textures::*is)(uint32_t) const) {
            return std::all_of(order_.begin() + first, order_.begin() + i, [&](const Item& item) {
                const uint32_t m = scene.instances[item.first].material_index;
                return m < scene.materials.size() && (shared_->textures->*is)(push_.first_material + m);
            });
        };
        // Reading the marks and the shadows from lamps costs every pixel of a draw, so only things that one can lie on do. What moves in the shader
        // leaves its bounds.
        enum : uint32_t { kMarks = 1, kLamps = 2 };
        const auto lies_on = [&](const Item& item, uint32_t asked) {
            const uint32_t can = receives(item) ? asked : asked & ~kMarks;
            if (item.baked || item.sways) return can;
            uint32_t found = 0;
            const auto& bounds = scene.draws[item.draw].bounds;
            for (uint32_t k = item.first; k < item.first + item.count && found != can; ++k) {
                if (can & ~found & kMarks && c.mark_boxes && c.mark_boxes->touches(bounds, scene.instances[k].world)) found |= kMarks;
                if (can & ~found & kLamps && c.lamp_reach->touches(bounds, scene.instances[k].world)) found |= kLamps;
            }
            return found;
        };
        const auto colour = [&] {
            auto& plain = pipeline(key);
            if (!plain.handle) return plain.handle;
            // It gives the same picture, so nothing waits for it: until it is there, or where it cannot be made, the one for all materials draws them.
            // Where each vertex format costs as much as a new program they come after those with marks, which are missed.
            PipelineKey less = key;
            Pipeline* one = nullptr;
            const Urgency small_ones = formats_come_free() ? Urgency::Usual : Urgency::Rare;
            if (!rare_light && all(&Textures::common)) {
                const OrderAhead ahead(small_ones);
                less.one_layer = all(&Textures::one_layer);
                less.common = !less.one_layer;
                one = &pipeline(less);
                if (!one->handle) one = nullptr;
            }
            const auto make = [this](PipelineKey variant, bool lamps, bool surfaces) -> std::optional<VkPipeline> {
                variant.projected = true;
                variant.lamp_shadows = lamps;
                variant.surfaces = surfaces;
                const Pipeline& made = pipeline(variant);
                return made.again ? std::nullopt : std::optional(made.handle);
            };
            const auto special = [&](bool lamps, bool now) -> VkPipeline {
                auto &mine = plain.marked[lamps], &others = plain.other->marked[lamps];
                if (!now && mine && others) return VK_NULL_HANDLE;
                const VkPipeline p = c.mark_pipeline(mine, others, now, lamps ? Urgency::Rare : Urgency::Usual, [&](bool surfaces) { return make(key, lamps, surfaces); });
                if (!p) return p;
                ++c.stats.marked_batches;
                c.stats.lamp_batches += lamps;
                if (!one) return p;
                auto& small = one->marked[lamps];
                if (!small) {
                    const OrderAhead ahead(small_ones);
                    small = make(less, lamps, c.surfaces);
                }
                if (!small.value_or(VK_NULL_HANDLE)) return p;
                ++(less.common ? c.stats.common_batches : c.stats.one_layer_batches);
                return *small;
            };
            if (shared_->surfaces && plain.other && (c.mark_buffer || c.lamp_reach || c.warm_marks || c.warm_lamps)) {
                const std::span<const Item> items(order_.data() + first, i - first);
                // It ends with the last question that is answered: what is compared costs time, and a view has a limit for it.
                const uint32_t want = (c.mark_buffer ? kMarks : 0) | (c.lamp_reach ? kLamps : 0);
                uint32_t found = 0;
                for (size_t k = 0; k < items.size() && found != want; ++k) found |= lies_on(items[k], want & ~found);
                VkPipeline p = VK_NULL_HANDLE;
                if (c.lamp_reach ? found & kLamps : c.warm_lamps) p = special(true, c.lamp_reach);
                // While that one is made its marks are there. A batch made entirely of grass cannot receive any.
                if (!p && (c.mark_buffer ? found & kMarks : c.warm_marks && std::ranges::any_of(items, receives))) p = special(false, c.mark_buffer);
                if (p) return p;
            }
            if (!one) return plain.handle;
            ++(less.common ? c.stats.common_batches : c.stats.one_layer_batches);
            return one->handle;
        };
        later_ = false;
        const bool twice = order_[first].holes ? fs_cut_depth_ != VK_NULL_HANDLE : depth_first_;
        if (twice) {
            key.step = Step::Depth;
            b.depth = pipeline(key).handle;
            key.step = Step::Color;
            if (b.depth || later_) b.color = colour();
        }
        if (!b.color && !later_) {
            b.depth = VK_NULL_HANDLE;
            key.step = Step::Whole;
            b.color = colour();
        }
        if (!b.color || later_) {
            if (key.surfaces && !later_) {
                key.surfaces = false;       // with what they are drawn then
                if (twice) key.step = Step::Color;
                bool without = pipeline(key).handle != VK_NULL_HANDLE;
                if (!without && !later_ && twice) {
                    key.step = Step::Whole;
                    without = pipeline(key).handle != VK_NULL_HANDLE;
                }
                if (without) c.surfaces_failed = true;
            }
            c.refused = std::max(c.refused, pipeline(key).refused);   // the plain one, the last that was tried
            leave_out();
            continue;
        }

        const Attributes old = before ? attributes(*before) : Attributes{};
        bool same = before && b.attributes <= batches_.back().attributes, ok = true;
        for (uint32_t k = 0; k < b.attributes; ++k) same = same && *old[k] == *attrs[k];
        if (same) {
            b.streams = batches_.back().streams;
        } else {
            b.streams = {};
            for (uint32_t k = 0; k < b.attributes && ok; ++k) {
                Range r{zero_.buffer, 0, true};
                if (attrs[k]->address) r = c.resolve(attrs[k]->address, attrs[k]->bytes, false);
                ok = r.ok;
                b.streams.buffers[k] = r.buffer;
                b.streams.offsets[k] = r.offset;
                b.streams.strides[k] = attrs[k]->address ? attrs[k]->stride : 0;
                b.streams.sizes[k] = attrs[k]->address ? attrs[k]->bytes : zero_.size;
            }
        }
        const bool index_same = before && before->index_address == g.index_address && before->index_count == g.index_count && before->index_size == g.index_size;
        if (ok) b.indices = index_same ? batches_.back().indices : c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true);
        if (!ok || !b.indices.ok) { leave_out(); continue; }
        b.type = g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        b.count = g.index_count;
        b.base = g.base_vertex;
        b.first = order_[first].base;
        b.instances = order_[i - 1].base + order_[i - 1].count - b.first;
        batches_.push_back(b);
        before = &g;
    }
}

// depth_only: the first step of those that have two. Otherwise the last one of all of them.
void WorldPart::record(Context& c, std::span<const Batch> list, bool depth_only) {
    const VkCommandBuffer cb = c.cb;
    VkPipeline bound = VK_NULL_HANDLE;
    bool rate_set = false;
    Faces faces;
    const Batch* last = nullptr;
    for (const Batch& b : list) {
        const VkPipeline p = depth_only ? b.depth : b.color;
        if (!p) continue;
        if (p != bound) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
            if (depth_only || !b.dynamic_rate) {
                rate_set = false;          // binding a static pipeline invalidates the dynamic state
            } else if (!rate_set) {
                constexpr VkFragmentShadingRateCombinerOpKHR keep[] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
                vkCmdSetFragmentShadingRateKHR(cb, &shared_->scene_shading_rate, keep);
                rate_set = true;
            }
        }
        faces.set(cb, b.cull, b.clockwise);
        if (!last || b.attributes > last->attributes || b.streams != last->streams) {
            const Streams& s = b.streams;
            vkCmdBindVertexBuffers2(cb, 0, b.attributes, s.buffers.data(), s.offsets.data(), s.sizes.data(), s.strides.data());
            if (!depth_only) ++c.stats.vertex_binds;
        }
        if (!last || b.indices.buffer != last->indices.buffer || b.indices.offset != last->indices.offset || b.type != last->type)
            vkCmdBindIndexBuffer(cb, b.indices.buffer, b.indices.offset, b.type);
        last = &b;
        vkCmdDrawIndexed(cb, b.count, b.instances, 0, b.base, b.first);
        if (depth_only) continue;             // counted with its colour
        ++c.stats.draws;
        c.stats.instances += b.instances;
    }
}

}  // namespace

std::unique_ptr<Part> make_world_part() { return std::make_unique<WorldPart>(); }

}  // namespace nxrt::own
