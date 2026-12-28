// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's character part. Shared skeletons are uploaded once, equal skins draw as instances with their own palette and tint.
#include "own_orders.h"
#include "own_part.h"
#include "own_people_order.h"
#include "own_sky.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <tuple>

#include "nvn/nvn_format.h"
#include "nxrt/log.h"
#include "own_characters_motion.h"
#include "own_textures.h"
#include "own_lighting.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/characters.frag.inc"
#include "shaders/spv/characters_cloth.frag.inc"
#include "shaders/spv/characters_mask.frag.inc"
#include "shaders/spv/characters_veil.frag.inc"
#include "shaders/spv/characters_figures.frag.inc"
#include "shaders/spv/characters_pulse.frag.inc"
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/characters_lamp.vert.inc"
#include "shaders/spv/characters_lamp.frag.inc"
#include "shaders/spv/characters_lamp_cut.vert.inc"
#include "shaders/spv/characters_lamp_cut.frag.inc"
#include "shaders/spv/characters_surfaces.frag.inc"
#include "shaders/spv/characters.vert.inc"
#include "shaders/spv/characters_plain.frag.inc"
#include "shaders/spv/characters_plain_cloth.frag.inc"
#include "shaders/spv/characters_plain_surfaces.frag.inc"
#include "shaders/spv/characters_shadow.vert.inc"
#include "shaders/spv/characters_shadow_cut.vert.inc"
#include "shaders/spv/characters_shadow_cut.frag.inc"

// Shapes for shadows and masks: they are never in the picture themselves.
bool unseen(const CharacterMesh& m) { return m.stand_in() || m.mask_only || m.fine_only; }

// How much of somebody is left while they fade. The shapes for the sun have a share of their own, those for the lamps stay whole.
float left_of(const CharacterMesh& m, const Characters& data) {
    if (m.stand_in()) return shadow_left(m.dots);
    const float left = m.material_index < data.colors.size() ? data.colors[m.material_index].coverage : 1.0f;
    return std::isfinite(left) ? std::max(left, 0.0f) : 1.0f;
}

// Only cloth is drawn with holes, and the shadow of brows. The game's programs for the other parts have no such test, whatever the material says.
bool may_have_holes(const Characters& data, uint32_t material) {
    using Kind = CharacterColors::Kind;
    if (material >= data.colors.size()) return true;
    const Kind kind = data.colors[material].kind;
    return kind != Kind::Skin && kind != Kind::Face && kind != Kind::Hair && kind != Kind::Eye;
}

struct InstanceData {
    Pose pose;
    uint32_t material, mask, kind, flags;
    float tint[4], colors[3][4], outline[4], detail[4];
};
static_assert(sizeof(InstanceData) == 128);

// Rare material features are shared between the body, hull and shadow draws. Keep them
// out of the vertex bindings, which already use all 16 guaranteed attribute locations.
struct Extras {
    uint32_t volume, markings, eye, noise;
    float dyes[3][4];   // w: flash relative to normal, eye emission and rim pattern. Hair has its noise in xy of the first, woven cloth its range
    float dissolve[4], edge[4], sphere[4], pulse[4], head[4];
    uint32_t scar, scar_normal, tattoo, grain;
    float scar_color[4], tattoo_color[4];
};
static_assert(sizeof(Extras) == 192);
constexpr uint32_t kVolumes = 16;     // distinct costume ramps per view, from place 1 of the table on. Zero in Extras means absent: Textures::gap.
constexpr uint32_t kFlatRamp = 0x80000000u;   // in Extras: the ramp is a flat picture, and the rest its number in the table of all pictures

using Attributes = std::array<const Attribute*, 8>;
Attributes streams(const Skin& s) {
    const auto& g = s.geometry;
    return {&g.position, &g.normal, &s.joints, &s.weights, &g.uv, &g.uv2, &s.edge, &g.tangent};
}

// How many values a vertex format holds. Vulkan reads a missing fourth one as 1, which would be a full weight.
uint32_t components(uint32_t f) {
    const auto in = [f](VkFormat a, VkFormat b) { return f >= static_cast<uint32_t>(a) && f <= static_cast<uint32_t>(b); };
    if (in(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB) || in(VK_FORMAT_R16_UNORM, VK_FORMAT_R16_SFLOAT) || in(VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT)) return 1;
    if (in(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB) || in(VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SFLOAT) ||
        in(VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_SFLOAT)) return 2;
    if (in(VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_B8G8R8_SRGB) || in(VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16_SFLOAT) ||
        in(VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SFLOAT) || f == VK_FORMAT_B10G11R11_UFLOAT_PACK32) return 3;
    return 4;
}

constexpr uint32_t kKinds = static_cast<uint32_t>(CharacterColors::Kind::Brow);   // of parts of a person

struct PipelineKey {
    std::array<VkFormat, 8> formats;
    bool strip;
    VkFormat shadow = VK_FORMAT_UNDEFINED;
    bool clamp = false;
    bool lamp = false;       // with shadow: into a lamp's map (LampView)
    bool mask = false, veil = false;   // veil: with mask, where see-through people take the light of the sides away
    bool projected = false, surfaces = false, lamp_shadows = false;   // surfaces: only with projected or common. The last: with projected
    bool line = false;       // the lines round solid people have a program of their own. It is small, and without them so is the bodies'
    uint32_t common = 0;     // CharacterColors::Kind of bodies without the looks that few have: smaller still
    auto operator<=>(const PipelineKey&) const = default;
};

PipelineKey pipeline_key(const Skin& s) {
    const auto format = [](const Attribute& a, VkFormat fallback) { return a.address ? static_cast<VkFormat>(a.format) : fallback; };
    return {{static_cast<VkFormat>(s.geometry.position.format), format(s.geometry.normal, VK_FORMAT_R32G32B32_SFLOAT),
             format(s.joints, VK_FORMAT_R32G32B32A32_UINT), format(s.weights, VK_FORMAT_R32G32B32A32_SFLOAT),
             format(s.geometry.uv, VK_FORMAT_R32G32_SFLOAT), format(s.geometry.uv2, VK_FORMAT_R32G32B32A32_SFLOAT),
             format(s.edge, VK_FORMAT_R32G32B32A32_SFLOAT), format(s.geometry.tangent, VK_FORMAT_R32G32B32A32_SFLOAT)}, s.geometry.strip};
}

// Shadows read neither the second uv nor edges nor tangents, whose formats would only make the same pipeline again.
PipelineKey shadow_key(PipelineKey key, VkFormat depth, bool clamp) {
    static const auto none = pipeline_key({}).formats;
    std::copy(none.begin() + 5, none.end(), key.formats.begin() + 5);
    key.shadow = depth;
    key.clamp = clamp;
    return key;
}

PipelineKey drawn_key(PipelineKey key, const CharacterMesh& mesh) {
    key.line = mesh.outline && !mesh.blended;
    return key;
}

auto skin_key(const Skin& s) {
    const auto key = [](const Attribute& a) { return std::tie(a.address, a.bytes, a.stride, a.format); };
    const Geometry& g = s.geometry;
    return std::tuple(pipeline_key(s), key(g.position), key(g.normal), key(s.joints), key(s.weights), key(g.uv), key(g.uv2), key(s.edge), key(g.tangent),
                      g.index_address, g.index_count, g.index_size, g.base_vertex);
}

// What a batch of people is drawn with. All: of a key that has only one use, or in advance.
enum class Needs : uint32_t { All = 0, Solid = 1, Shaded = 2, Cloth = 4 };

struct Variants {
    std::optional<VkPipeline> marked[2][2]; // with marks, and with the shadows from lamps as well; without surfaces and with
    VkPipeline solid = VK_NULL_HANDLE, shaded = VK_NULL_HANDLE, depth = VK_NULL_HANDLE, blend = VK_NULL_HANDLE, line = VK_NULL_HANDLE;   // the last three: of see-through people
    VkPipeline cut = VK_NULL_HANDLE;        // shadow only
    bool again = false;                     // made once, and some of them could not be: look a second time
    uint64_t made = 0;                      // orders_made when it was looked at the last time. 0: never
    Urgency urgency = Urgency::Rare;        // and what for
    uint32_t needed = 0;                    // Needs that scenes have asked for, as bits
    enum : uint32_t { Solid = 1, Shaded = 2, Depth = 4, Line = 8, Blend = 16, Cut = 32, See = Depth | Line | Blend };
    uint32_t refused = 0;                   // these could not be made. They are not asked for again before try_again: each refusal could find another one open, without end
    uint32_t short_of = 0;                  // those of them that there was no memory for
    Refused all_of(uint32_t bits) const { return refused & ~short_of & bits ? kByDriver : kForMemory; }   // each of them is needed
    Refused one_of(uint32_t bits) const { return refused & short_of & bits ? kForMemory : kByDriver; }    // one of them would do
};

// Reflection reverses winding a second time. All parts of a pose use the same model basis.
bool mirrored(const Bone& b) {
    const auto& r = b.row;
    return r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) +
           r[0][1] * (r[1][2] * r[2][0] - r[1][0] * r[2][2]) +
           r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]) < 0;
}

// Project a conservative bound once, for the scissor of the composite.
// With nonnegative joint weights the posed vertices are inside the union's
// enclosing box. No data or a crossing of the eye plane means a full view.
}  // namespace
VkRect2D figure_rect(const Context& c, const CharacterMesh& mesh) {
    const auto& data = *c.scene->characters;
    const auto& box = mesh.bounds;
    for (float v : box.extent) if (!(v >= 0)) return c.area;
    float low[3] = {INFINITY, INFINITY, INFINITY}, high[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (uint32_t i = 0; i < mesh.pose.count; ++i) {
        const auto& m = data.bones[mesh.pose.first + i];
        for (int j = 0; j < 3; ++j) {
            const auto& row = m.row[j];
            float center = row[3], reach = 0;
            for (unsigned k = 0; k < 3; ++k) {
                center += row[k] * box.center[k];
                reach += std::abs(row[k]) * box.extent[k];
            }
            if (!std::isfinite(center + reach)) return c.area;
            low[j] = std::min(low[j], center - reach);
            high[j] = std::max(high[j], center + reach);
        }
    }
    const float* clip = c.uniforms->clip;
    float left = INFINITY, right = -INFINITY, top = INFINITY, bottom = -INFINITY;
    for (int i = 0; i < 8; ++i) {
        auto dot = [&](const float* row) {
            return row[0] * (i & 1 ? high[0] : low[0]) + row[1] * (i & 2 ? high[1] : low[1]) +
                   row[2] * (i & 4 ? high[2] : low[2]) + row[3];
        };
        float w = dot(clip + 12);
        if (!(w > 0)) return c.area;
        float x = c.viewport.x + c.viewport.width * (0.5f + 0.5f * dot(clip) / w);
        float y = c.viewport.y + c.viewport.height * (0.5f + 0.5f * dot(clip + 4) / w);
        if (!std::isfinite(x + y)) return c.area;
        left = std::min(left, x);
        top = std::min(top, y);
        right = std::max(right, x);
        bottom = std::max(bottom, y);
    }
    // Allow for the projection of the jittered sample at a raster edge.
    const float l = std::max(float(c.area.offset.x), std::floor(left) - 2);
    const float t = std::max(float(c.area.offset.y), std::floor(top) - 2);
    const float r = std::min(float(c.area.offset.x + c.area.extent.width), std::ceil(right) + 2);
    const float b = std::min(float(c.area.offset.y + c.area.extent.height), std::ceil(bottom) + 2);
    if (r <= l || b <= t) return {};
    return {{int32_t(l), int32_t(t)}, {uint32_t(r - l), uint32_t(b - t)}};
}

// Merge touching scissors before blending, or a pixel in two boxes would
// receive its tint twice. Distant units still leave the gap untouched.
void cover_figure(std::vector<VkRect2D>& areas, VkRect2D box) {
    if (!box.extent.width || !box.extent.height) return;
    auto x = box.offset.x, y = box.offset.y;
    auto r = x + int32_t(box.extent.width), b = y + int32_t(box.extent.height);
    for (size_t i = 0; i < areas.size();) {
        const auto& other = areas[i];
        const auto l = other.offset.x, t = other.offset.y;
        const auto end = l + int32_t(other.extent.width), bottom = t + int32_t(other.extent.height);
        if (end < x || bottom < y || l > r || t > b) { ++i; continue; }
        x = std::min(x, l);
        y = std::min(y, t);
        r = std::max(r, end);
        b = std::max(b, bottom);
        areas[i] = areas.back();
        areas.pop_back();
        i = 0;
    }
    areas.push_back({{x,y}, {uint32_t(r-x), uint32_t(b-y)}});
}
namespace {

struct Figures {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule mask_fs = VK_NULL_HANDLE, veil_fs = VK_NULL_HANDLE, whole_vs = VK_NULL_HANDLE, lines_fs = VK_NULL_HANDLE;
    VkPipeline tint = VK_NULL_HANDLE, paint = VK_NULL_HANDLE;
    bool asked = false;                   // for these two: they are there, or could not be made
    bool no_tint = false, no_paint = false;   // could not be made
    VkSampler nearest = VK_NULL_HANDLE;
    SlotSets sets;
    VkDescriptorSetLayout depth_layout = VK_NULL_HANDLE;
    VkPipelineLayout mask_layout = VK_NULL_HANDLE;
    SlotSets depths;
    gfx::Image mask;
    VkExtent2D size{};
    Retired old;
    std::vector<VkRect2D> areas;
    struct Row { uint32_t order, batch, instance; };
    std::vector<Row> rows;
    VkDescriptorBufferInfo style{}, exposure{};   // the exposure that is known before the scene is drawn
    uint64_t last = 0;
    Stage stage = Stage::Figures;
    bool ready = false;
    NotMade none;                                 // the mask
    bool failed = false;                          // init. Until CharactersPart::try_again there are none

    bool init(const Shared& shared, VkDescriptorSetLayout character) {
        VkDevice d = shared.dev->device();
        set_layout = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
        if (!set_layout || !sets.init(d, set_layout, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}}, kSlots)) return false;
        depth_layout = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
        if (!depth_layout || !depths.init(d, depth_layout, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}}, kSlots)) return false;
        mask_layout = make_pipeline_layout(d, {shared.frame_layout, shared.textures->layout(), depth_layout, character});
        if (!mask_layout) return false;
        const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        layout = make_pipeline_layout(d, {set_layout}, &push);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.addressModeU = si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearest = make_sampler(d, si);
        mask_fs = make_module(d, kCharactersMaskFrag, sizeof kCharactersMaskFrag);
        veil_fs = make_module(d, kCharactersVeilFrag, sizeof kCharactersVeilFrag);
        whole_vs = make_module(d, kFinalVert, sizeof kFinalVert);
        lines_fs = make_module(d, kCharactersFiguresFrag, sizeof kCharactersFiguresFrag);
        return layout && nearest && mask_fs && veil_fs && whole_vs && lines_fs;
    }

    // Both are there.
    bool pipelines(VkDevice d) {
        if (asked) return paint && tint;
        PipelineDesc p;
        p.layout = layout;
        p.name = "outlines behind things";
        p.color = kSceneFormat;
        p.vs = whole_vs;
        p.fs = lines_fs;
        bool waits = false;
        const auto make = [&](VkPipeline& to, bool& no) {
            if (to || no) return;
            bool later = false;
            to = make_pipeline(d, p, later);
            waits = waits || later;
            no = !to && !later;
        };
        VkPipelineColorBlendAttachmentState blend = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                                                     VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, 7};
        p.blend = &blend;
        make(paint, no_paint);
        blend.srcColorBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
        blend.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        make(tint, no_tint);
        asked = !waits;
        return paint && tint;
    }

    void shutdown(gfx::Device& dev) {
        VkDevice d = dev.device();
        drop(d, paint);
        drop(d, tint);
        asked = no_tint = no_paint = false;
        for (VkShaderModule* m : {&mask_fs, &veil_fs, &whole_vs, &lines_fs}) drop(d, *m);
        drop(d, layout);
        drop(d, mask_layout);
        depths.shutdown(d);
        drop(d, depth_layout);
        sets.shutdown(d);
        drop(d, set_layout);
        drop(d, nearest);
        if (mask) dev.destroy_image(mask);
        old.all(dev);
        size = {};
        none = {};
    }

    void retire(uint64_t frame) {
        old.push(mask, frame);
        mask = {};
        size = {};
    }

    bool images(gfx::Device& dev, const Context& c) {
        const VkExtent2D desired = c.extent;
        last = c.number;
        if (mask && desired.width == size.width && desired.height == size.height) return true;
        retire(c.number);
        if (none.waits(c.number, desired)) return false;
        gfx::ImageDesc image;
        image.width = desired.width;
        image.height = desired.height;
        image.format = VK_FORMAT_R8_UNORM;
        image.name = "own figure mask";
        image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!none.note(dev.create_image(image, &mask) == VK_SUCCESS, c.number, desired)) return false;
        size = desired;
        return true;
    }

    // For the mask and for the veils, once a frame.
    void read_depth(const Context& c, VkDevice d, VkImageView depth) {
        const VkDescriptorImageInfo read{nearest, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write_depth{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, depths[c.slot], 0, 0, 1,
                                                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &read, nullptr, nullptr};
        vkUpdateDescriptorSets(d, 1, &write_depth, 0, nullptr);
    }

    void begin(Context& c) {
        constexpr auto write = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto sample = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        image_barrier(c.cb, mask.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      write | sample, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, write, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color.imageView = mask.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
        pass.layerCount = pass.colorAttachmentCount = 1;
        pass.renderArea.extent = size;
        pass.pColorAttachments = &color;
        vkCmdBeginRendering(c.cb, &pass);
        vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
        vkCmdSetScissor(c.cb, 0, 1, &c.area);
    }

    void finish(Context& c) {
        vkCmdEndRendering(c.cb);
        image_barrier(c.cb, mask.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        ready = true;
    }

    void draw(Context& c, VkDevice d) {
        if (!ready || !c.surface_image) return;
        const VkDescriptorImageInfo sampled[] = {{nearest, mask.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                {nearest, c.surface_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        // After a cut only this picture's own measure is right. It is in
        // exposure_later by now, and the set of the solids cannot be changed any more.
        const VkBuffer measured = c.exposure_buffer ? c.exposure_buffer : c.exposure_later;
        const VkDescriptorBufferInfo level = measured ? VkDescriptorBufferInfo{measured, 0, exposure.range} : exposure;
        VkWriteDescriptorSet writes[4]{};
        for (unsigned i = 0; i < 4; ++i) {
            auto& w = writes[i];
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = sets[c.slot];
            w.dstBinding = i;
            w.descriptorCount = 1;
            w.descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (i < 2) w.pImageInfo = &sampled[i];
            else w.pBufferInfo = i == 2 ? &style : &level;
        }
        vkUpdateDescriptorSets(d, 4, writes, 0, nullptr);
        const VkDescriptorSet set = sets[c.slot];
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        for (uint32_t pass = c.scene->characters->figures.mode == 1 ? 1 : 0;; --pass) {
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pass ? tint : paint);
            const uint32_t push[] = {pass, c.area.extent.width};
            vkCmdPushConstants(c.cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
            for (const auto& rect : areas) {
                vkCmdSetScissor(c.cb, 0, 1, &rect);
                vkCmdDraw(c.cb, 3, 1, 0, 0);
                ++c.stats.draws;
            }
            if (!pass) break;
        }
        vkCmdSetScissor(c.cb, 0, 1, &c.area);
    }
};

// The light that marks a unit's side, laid over all that lies over people (characters_pulse.frag). Where it is not ready or refused, the people's own shader adds it.
struct Pulse {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkSampler nearest = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    SlotSets sets;
    std::vector<VkRect2D> areas;
    bool failed = false, on = false;      // on: this frame's people leave it to this
    uint64_t without = 0;                 // the last frame that had no picture of the surfaces, which this reads

    bool init(VkDevice d) {
        set_layout = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                         {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
        if (!set_layout || !sets.init(d, set_layout, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots)) return false;
        const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
        layout = make_pipeline_layout(d, {set_layout}, &push);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.addressModeU = si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearest = make_sampler(d, si);
        vs = make_module(d, kFinalVert, sizeof kFinalVert);
        fs = make_module(d, kCharactersPulseFrag, sizeof kCharactersPulseFrag);
        return layout && nearest && vs && fs;
    }

    // It can be drawn now.
    bool ready(VkDevice d) {
        if (pipeline || failed) return pipeline;
        if (!fs && !init(d)) {
            shutdown(d);
            failed = true;
            return false;
        }
        const VkPipelineColorBlendAttachmentState add = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                                         VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, 7};
        PipelineDesc p;
        p.layout = layout;
        p.name = "marks of units";
        p.color = kSceneFormat;
        p.vs = vs;
        p.fs = fs;
        p.blend = &add;
        bool later = false;
        std::optional<OrderAhead> ahead;        // no picture waits for it: until it is there the people's own shader adds the light
        if (!OrderAhead::on()) ahead.emplace(Urgency::Soon);
        pipeline = make_pipeline(d, p, later);
        failed = !pipeline && !later;
        return pipeline;
    }

    void shutdown(VkDevice d) {
        drop(d, pipeline);
        for (VkShaderModule* m : {&vs, &fs}) drop(d, *m);
        drop(d, layout);
        sets.shutdown(d);
        drop(d, set_layout);
        drop(d, nearest);
        failed = on = false;
        without = 0;
    }

    void draw(Context& c, VkDevice d, const VkDescriptorBufferInfo& exposure) {
        const VkDescriptorImageInfo surface = {nearest, c.surface_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkDescriptorImageInfo shares = {nearest, c.shares_image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkBuffer measured = c.exposure_buffer ? c.exposure_buffer : c.exposure_later;   // as Figures::draw
        const VkDescriptorBufferInfo level = measured ? VkDescriptorBufferInfo{measured, 0, exposure.range} : exposure;
        const VkDescriptorSet set = sets[c.slot];
        const VkWriteDescriptorSet writes[] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &surface, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &level, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &shares, nullptr, nullptr}};
        vkUpdateDescriptorSets(d, 3, writes, 0, nullptr);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        // As character_rim: the axis, or without one what stands on the picture's own two.
        const float* m = c.uniforms->clip;
        float push[4] = {m[12], m[13], m[14], 0};
        if (push[0] * push[0] + push[1] * push[1] + push[2] * push[2] < 1e-12f)
            for (int i = 0; i < 3; ++i) push[i] = m[(i + 1) % 3] * m[4 + (i + 2) % 3] - m[(i + 2) % 3] * m[4 + (i + 1) % 3];
        const float length = std::sqrt(std::max(push[0] * push[0] + push[1] * push[1] + push[2] * push[2], 1e-12f));
        for (int i = 0; i < 3; ++i) push[i] /= length;
        const Characters& data = *c.scene->characters;
        push[3] = (0.5f + 0.5f * std::sin(data.time * 1.3962634f)) * data.rim_gain;           // 80 degrees a second
        vkCmdPushConstants(c.cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
        for (const auto& rect : areas) {
            vkCmdSetScissor(c.cb, 0, 1, &rect);
            vkCmdDraw(c.cb, 3, 1, 0, 0);
            ++c.stats.draws;
        }
        vkCmdSetScissor(c.cb, 0, 1, &c.area);
    }
};

// 1 to 5: the colour of the light that marks a unit's side. 0: it has none. Above that: not known.
uint32_t side_of(const CharacterColors& x) {
    if (x.kind == CharacterColors::Kind::Plain || !(x.rim[1] > 0.5f) || !(x.rim[2] < 1.0f)) return 0;
    return x.rim[0] >= 0 && x.rim[0] < 16777216 ? static_cast<uint32_t>(x.rim[0]) & 7u : 7u;
}

class CharactersPart final : public Part {
public:
    const char* name() const override { return "characters"; }
    bool init(const Shared& shared) override;
    void shutdown() override;
    void ahead(Round round) override;
    void try_again() override;
    void prepare(Context& c) override;
    void after_scene(Context& c, VkImageView depth) override;
    bool wants(Stage stage, const Context& c) const override {
        if (stage == Stage::ClothDepth) return depth_first_ != 0;
        if (stage == Stage::Pulse) return pulse_.on && c.surfaces && !pulse_.areas.empty();
        if (stage == Stage::ClothLines) return visible_batches_ > solid_batches_ + blended_batches_;
        return stage == figures_.stage && c.surfaces && !figures_.areas.empty();
    }
    bool in_people(const Context&) const override { return solid_batches_ > scenery_batches_; }
    bool in_cloth(const Context&) const override { return visible_batches_ > solid_batches_; }
    bool wants_people(const Context&) const override { return !figures_.areas.empty() || !pulse_.areas.empty(); }
    void draw(Context& c, Stage stage) override;
    bool in_scene(Stage s) const override { return s == Stage::Solid || s == Stage::People || s == Stage::Transparent; }
    ShadowCasters shadow_casters(const Context&, const ShadowView&) const override;
    void draw_shadow(Context& c, const ShadowView& view) override;
    void lamp_casters(const Context&, uint32_t lamp, std::vector<WorldBox>& boxes) const override {
        for (const auto& [maps, box] : lamp_boxes_)
            if (maps >> lamp & 1) boxes.push_back(box);
    }
    void draw_lamp(Context& c, const LampView& view) override;
    void look_for_motion(Context& c) override { motion_.prepare(c, std::span(order_).first(visible_)); }
    void draw_motion(Context& c, VkDescriptorSet motion) override { motion_.draw(c, motion, frames_[c.slot]); }
    bool own_trails() const override { return true; }

private:
    Variants& variants(const PipelineKey& key, Needs needs = Needs::All);
    bool upload(Context& c, const Characters& data);
    void select(Context& c);

    // Keep short-lived effects and unknown types until the next periodic log.
    struct Note { const char* reason; uint64_t id; uint32_t count; };
    std::array<Note, 16> notes_{};
    uint32_t note_count_ = 0, overflow_ = 0;
    uint32_t plain_ = 0;
    void note(const char* reason, uint64_t id, bool priority = false);
    CharactersMotion motion_;
    Figures figures_;
    Pulse pulse_;

    struct Batch {
        uint32_t first, count, stream;
        uint32_t box;                     // of those for lamps: where their boxes begin in lamp_boxes_
        VkBuffer buffers[8];
        VkDeviceSize offsets[8], strides[8], sizes[8];
        Range ib;
        Variants* pipelines;
        Variants* common;                 // for the same things a faster one, or null. It may not be there yet
        VkCullModeFlags cull;
        bool cut, mirrored, depth_first;
        bool fades;                       // its shadow in the sun goes with it: the shader for holes
        bool thins;                       // the same for the fine map of a person
        mutable bool reaches = true;
    };
    void batches(Context& c, const Characters& data);
    uint32_t common(const Characters& data, const CharacterMesh& mesh) const;
    void submit(Context& c, uint32_t begin, uint32_t end, const ShadowView* view, bool depth_only = false, bool mask = false, bool veil = false);
    void draw_veils(Context& c);
    bool figure_shaders();
    void draw_cloth(Context& c, Stage stage);
    std::vector<Batch> batches_;
    struct PersonalDraw { uint32_t batch, first, count; };
    std::array<std::vector<PersonalDraw>, 16> personal_;
    std::vector<std::pair<uint8_t, WorldBox>> lamp_boxes_;   // of the shapes for lamps
    uint32_t stand_ins_ = 0;              // batches after the visible ones: those for the sun, of which there are casters_, then those only for lamps
    uint32_t casters_ = 0, solid_batches_ = 0, blended_batches_ = 0;
    uint32_t scenery_batches_ = 0;        // of the solid ones: scenery that bends, which comes first
    uint32_t depth_first_ = 0;            // how many see-through parts go into the depth first
    VkPipelineLayout shadow_layout_ = VK_NULL_HANDLE;
    VkShaderModule shadow_vs_ = VK_NULL_HANDLE, cut_vs_ = VK_NULL_HANDLE, cut_fs_ = VK_NULL_HANDLE;
    VkShaderModule lamp_vs_ = VK_NULL_HANDLE, lamp_fs_ = VK_NULL_HANDLE, lamp_cut_vs_ = VK_NULL_HANDLE, lamp_cut_fs_ = VK_NULL_HANDLE;   // made when first needed
    bool lamp_modules();
    bool lamp_failed_ = false;
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE, surfaces_ = VK_NULL_HANDLE;
    SlotSets sets_;
    // See-through people come after the fog and need it, with what is behind them. The solids' set cannot be changed once it is bound.
    VkDescriptorSetLayout cloth_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout cloth_layout_ = VK_NULL_HANDLE;
    VkShaderModule cloth_fs_ = VK_NULL_HANDLE;
    VkSampler cloth_nearest_ = VK_NULL_HANDLE, cloth_smooth_ = VK_NULL_HANDLE;
    gfx::Buffer no_fog_;
    SlotSets cloth_sets_;                 // two for each slot: the colours, and the lines, which have the ground's depth as attachment
    Shortage no_frame_;
    gfx::Buffer frames_[kSlots];    // matrices, then per-instance pose records, then a zero for absent vertex attributes
    std::map<PipelineKey, Variants> pipelines_;
    std::pair<const PipelineKey, Variants>* last_ = nullptr;   // the one asked for last
    using SortKey = decltype(skin_key(Skin{}));
    std::vector<SortKey> keys_;
    std::vector<const CharacterMesh*> order_;
    std::vector<PeopleOrder> sort_;       // these three only while order_ is sorted
    KeyRanks<PipelineKey> formats_;
    std::vector<uint32_t> kinds_;
    uint32_t first_material_ = 0;         // of the scene's materials in the frame's list
    uint32_t visible_ = 0, visible_batches_ = 0;
    bool named_absent_ = false, named_unreadable_ = false;
    uint32_t solid_ = 0, drawn_ = 0, draws_ = 0, cloth_instances_ = 0, blended_casters_ = 0;
    uint32_t volumes_ = 0, markings_ = 0, eyes_ = 0, dissolves_ = 0;
    void extras(Context& c, const Characters& data, Extras* dst);
};

bool CharactersPart::init(const Shared& shared) {
    shared_ = &shared;
    VkDevice d = shared.dev->device();
    const uint32_t volumes = shared.textures->indexed() ? kVolumes + 1 : 1u;
    const VkDescriptorBindingFlags flags[] = {0, 0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT, 0};
    const VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 4, flags};
    set_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
                                      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, volumes, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}},
                                  shared.textures->indexed() ? &fi : nullptr);
    if (!set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                                    {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, volumes}}, kSlots)) return false;
    const VkDescriptorImageInfo nothing = shared.textures->gap(true);
    for (uint32_t i = 0; i < kSlots; ++i) {
        const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &nothing};
        vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
    }
    layout_ = part_layout(shared, set_layout_);
    cloth_set_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!cloth_set_layout_ || !cloth_sets_.init(d, cloth_set_layout_, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}}, 2 * kSlots)) return false;
    vs_ = make_module(d, kCharactersVert, sizeof kCharactersVert);
    fs_ = shared.textures->indexed() ? make_module(d, kCharactersFrag, sizeof kCharactersFrag)
                                     : make_module(d, kCharactersPlainFrag, sizeof kCharactersPlainFrag);
    if (shared.surfaces) {
        surfaces_ = shared.textures->indexed() ? make_module(d, kCharactersSurfacesFrag, sizeof kCharactersSurfacesFrag)
                                               : make_module(d, kCharactersPlainSurfacesFrag, sizeof kCharactersPlainSurfacesFrag);
        if (!surfaces_) {
            NXLOG_E("own", "no character shader for surfaces: leaving out screen shadows");
            part_failed("surfaces");
        }
    }
    cloth_layout_ = make_pipeline_layout(d, {shared.frame_layout, shared.textures->layout(), shared.lighting->layout(), set_layout_, cloth_set_layout_});
    cloth_fs_ = shared.textures->indexed() ? make_module(d, kCharactersClothFrag, sizeof kCharactersClothFrag)
                                           : make_module(d, kCharactersPlainClothFrag, sizeof kCharactersPlainClothFrag);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    cloth_nearest_ = make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    cloth_smooth_ = make_sampler(d, si);
    if (!cloth_layout_ || !cloth_fs_ || !cloth_nearest_ || !cloth_smooth_ ||
        shared.dev->create_buffer(sizeof(FogNumbers), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &no_fog_, "own characters, no fog") != VK_SUCCESS || !no_fog_.mapped) return false;
    std::memset(no_fog_.mapped, 0, sizeof(FogNumbers));
    shared.dev->flush_buffer(no_fog_);
    const VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(LampView::rows) + sizeof(LampView::lamp)};   // the sun's takes 14 floats
    shadow_layout_ = make_pipeline_layout(d, {set_layout_, shared.textures->layout()}, &push);
    shadow_vs_ = make_module(d, kCharactersShadowVert, sizeof kCharactersShadowVert);
    if (shared.textures->indexed()) {
        cut_vs_ = make_module(d, kCharactersShadowCutVert, sizeof kCharactersShadowCutVert);
        cut_fs_ = make_module(d, kCharactersShadowCutFrag, sizeof kCharactersShadowCutFrag);
    }
    return layout_ && vs_ && fs_ && shadow_layout_ && shadow_vs_ && (!shared.textures->indexed() || (cut_vs_ && cut_fs_)) &&
           (!shared.motion_layout || motion_.init(shared));
}

// As the world does.
void CharactersPart::ahead(Round round) {
    PipelineKey key = pipeline_key({});
    key.formats[0] = VK_FORMAT_R32G32B32_SFLOAT;
    if (round == Round::Rest) {
        key.surfaces = shared_->surfaces;
        for (key.common = 1; key.common <= kKinds; ++key.common) (void)variants(key);
        key.common = 0;
        key.surfaces = false;
        if (!shared_->surfaces || !shared_->textures->indexed() || !lamp_modules()) return;   // as LampShadows::init
        key.shadow = kLampFormat;
        key.lamp = true;
        (void)variants(key);
        return;
    }
    if (round == Round::Main) {
        (void)variants(key);
        key.line = true;
        (void)variants(key);
        key.line = false;
        if (shared_->surfaces && shared_->textures->indexed()) {
            key.projected = key.surfaces = true;
            (void)variants(key);
        }
        return;
    }
    if (shared_->motion_layout) motion_.ahead();
    (void)variants(shadow_key(key, kShadowFormat, shared_->dev->features().depth_clamp));
    // The outlines of those behind things can be wanted in any fight, and the light of the sides over all.
    if (shared_->surfaces && shared_->textures->indexed()) (void)pulse_.ready(shared_->dev->device());
    if (figures_.mask_fs || figures_.init(*shared_, set_layout_)) {
        (void)figures_.pipelines(shared_->dev->device());
        key.mask = true;
        (void)variants(key);
        key.veil = true;
        (void)variants(key);
    } else {
        figures_.shutdown(*shared_->dev);
    }
}

void CharactersPart::try_again() {
    lamp_failed_ = false;
    motion_.try_again();
    figures_.asked = figures_.no_tint = figures_.no_paint = false;
    figures_.failed = pulse_.failed = false;
    for (auto& [key, p] : pipelines_) {
        p.again = true;
        p.made = 0;
        p.refused = p.short_of = 0;
        for (auto& of : p.marked)
            for (auto& m : of)
                if (m && !*m) m.reset();
    }
}

void CharactersPart::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    VkDevice d = dev.device();
    motion_.shutdown();
    figures_.shutdown(dev);
    pulse_.shutdown(d);
    for (auto& [key, p] : pipelines_) {
        drop(d, p.solid);
        drop(d, p.shaded);
        drop(d, p.blend);
        drop(d, p.depth);
        drop(d, p.line);
        drop(d, p.cut);
    }
    last_ = nullptr;
    pipelines_.clear();
    drop(d, shadow_vs_);
    drop(d, cut_vs_);
    drop(d, cut_fs_);
    for (auto* m : {&lamp_vs_, &lamp_fs_, &lamp_cut_vs_, &lamp_cut_fs_}) drop(d, *m);
    lamp_failed_ = false;
    drop(d, shadow_layout_);
    drop(d, vs_);
    drop(d, fs_);
    drop(d, surfaces_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    drop(d, cloth_fs_);
    drop(d, cloth_layout_);
    cloth_sets_.shutdown(d);
    drop(d, cloth_set_layout_);
    drop(d, cloth_nearest_);
    drop(d, cloth_smooth_);
    if (no_fog_) dev.destroy_buffer(no_fog_);
    no_fog_ = {};
    for (gfx::Buffer& b : frames_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    shared_ = nullptr;
}

// What the scene's two fogs (fog.glsl) leave of the light of something at a point. Their extra saturation is not in it.
float fog_leaves(const Effects& e, const Context& c, const float (&point)[3]) {
    const auto by_way = [](float far, float start, float end, float power) {
        return std::pow(std::clamp((far - start) / (end != start ? end - start : 1e-20f), 0.0f, 1.0f), power);
    };
    const auto away = [&](const float (&from)[3]) { return std::hypot(point[0] - from[0], point[1] - from[1], point[2] - from[2]); };
    const auto left = [](float share, float brightness) {
        share = std::clamp(share, 0.0f, 1.0f);
        return (1 - share) * (1 - share + share * brightness);
    };
    const auto& eye = c.uniforms->eye;
    const float from[3] = {eye[0], eye[1], eye[2]}, far = away(from);
    float light = 1;
    if (const Fog& f = e.fog; f.of_place ? c.fog_place != VK_NULL_HANDLE : !f.ramp.empty()) {
        const auto of = [&](float way) { return left(f.curve.empty() ? way : at(f.curve, way)[0], f.brightness); };
        light = of(by_way(f.has_origin ? away(f.origin) : far, f.start, f.end, f.power));
        if (const Fog::Box& b = f.box; b.on) {
            float inside = 1;
            for (int i = 0; i < 3; ++i) inside *= 1 - std::clamp((std::abs(point[i] - b.middle[i]) - b.half[i]) / std::max(b.margin[i], 1e-6f), 0.0f, 1.0f);
            light += (of(by_way(far, b.start, b.end, b.power)) - light) * inside;
        }
    }
    if (const HeightFog& h = e.height_fog; h.of_place ? c.fog_place != VK_NULL_HANDLE : !h.ramp.empty()) {
        const float near = 1 - std::clamp((far - h.start) / std::max(h.end - h.start, 0x1p-23f), 0.0f, 1.0f);
        const float x = by_way(-point[1], -h.none, -h.full, h.power) * 31;
        const int i = std::clamp(static_cast<int>(x), 0, 30);
        const float deep = std::clamp(h.curve[i] + (h.curve[i + 1] - h.curve[i]) * (x - static_cast<float>(i)), 0.0f, 1.0f);
        light *= left(std::min((1 - near * near) * deep, h.most), h.brightness);
    }
    return light;
}

void CharactersPart::extras(Context& c, const Characters& data, Extras* dst) {
    std::array<uint64_t, kVolumes> handles = {};
    std::array<VkDescriptorImageInfo, kVolumes> images = {};
    const auto noise = shared_->textures->texture(c, data.dissolve_noise);
    const auto tint = shared_->textures->texture(c, data.shade_tint);
    const auto grain = shared_->textures->texture(c, data.cloth_grain);
    if (data.shade_tint && !tint) note("missing-shade-tint", data.shade_tint);
    uint64_t missing_volume = 0;
    // Index zero also serves a material without a matching character record.
    dst[0] = {};
    for (size_t i = 0; i < data.colors.size(); ++i) {
        const auto& x = data.colors[i];
        Extras e = {};
        if ((x.features & CharacterColors::VolumeRamp) &&
            (i >= data.materials.size() || !shared_->textures->texture(c, data.materials[i].layers[0].surface))) {
            note("missing-multi", x.signature);
        } else if (x.features & CharacterColors::VolumeRamp) {
            uint32_t j = 0;
            while (j < volumes_ && handles[j] != x.volume) ++j;
            bool full = false;
            if (j == volumes_ && x.volume && x.volume != missing_volume && c.texture && shared_->textures->indexed()) {
                const auto p = c.texture(x.volume);
                if (p.volume && p.sampler) {
                    full = j == kVolumes;
                    if (!full) {
                        images[j] = {p.sampler, p.volume, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                        handles[j] = x.volume;
                        ++volumes_;
                    }
                } else if (const uint32_t flat = p.view ? shared_->textures->texture(c, x.volume) : 0) {
                    e.volume = flat | kFlatRamp;
                } else {
                    missing_volume = x.volume;
                    ++c.stats.textures_missing;
                }
            }
            if (j < volumes_) e.volume = j + 1;
            else if (!e.volume) note(full ? "volume-limit" : "missing-volume", x.signature);
        }
        if (x.features & CharacterColors::BodyArt) {
            e.markings = shared_->textures->texture(c, x.markings);
            if (e.markings) {
                ++markings_;
                for (int j = 0; j < 3; ++j) std::memcpy(e.dyes[j], x.dyes[j], sizeof x.dyes[j]);
            } else note("missing-markings", x.signature);
        }
        if (x.features & CharacterColors::ExtraEye) {
            e.eye = shared_->textures->texture(c, x.eye_detail);
            if (e.eye) ++eyes_;
            else note("missing-eye-detail", x.signature);
        }
        if (x.scar) {
            e.scar = shared_->textures->texture(c, x.scar);
            e.scar_normal = shared_->textures->texture(c, x.scar_normal);
            if (x.scar_normal && !e.scar_normal) e.scar = 0;
            if (!e.scar) note("missing-scar", x.signature);
            std::memcpy(e.scar_color, x.scar_color, sizeof x.scar_color);
        }
        if (x.tattoo) {
            e.tattoo = shared_->textures->texture(c, x.tattoo);
            if (!e.tattoo) note("missing-tattoo", x.signature);
            std::memcpy(e.tattoo_color, x.tattoo_color, sizeof x.tattoo_color);
        }
        if (x.kind == CharacterColors::Kind::Hair) std::copy_n(x.hair_noise, 2, e.dyes[0]);
        if (x.kind == CharacterColors::Kind::Cloth) {
            e.dyes[0][2] = x.crowd ? 1.0f : 0.0f;
            std::copy_n(x.threads, 2, e.dyes[1]);
            std::copy_n(x.denser, 2, e.dyes[2]);
            if (x.special == 2) e.dyes[2][1] = 0;   // this kind closes along the look only, whatever it mirrors
        }
        if (x.kind == CharacterColors::Kind::Cloth && (x.features & CharacterColors::Woven)) {
            e.grain = grain;
            if (grain) std::copy_n(x.weave, 2, e.dyes[0]);
            else note("missing-cloth-grain", x.signature);
        }
        if (x.kind != CharacterColors::Kind::Plain) {
            const float grey = std::clamp(x.rim[2], 0.0f, 1.0f) * data.acted_share;
            e.scar_color[3] = x.keeps_color ? -grey : grey;
        }
        // The zero record leaves an ordinary figure alone.
        e.dyes[0][3] = std::clamp(x.flash - 1.0f, -1.0f, 1.0f);
        e.dyes[1][3] = x.eye_glow;
        if (x.kind != CharacterColors::Kind::Plain) e.tattoo_color[3] = static_cast<float>(x.special);
        // The game packs the pattern into bits 0..2, two shade flags in 3..4
        // and enable in bit 5. Its rim shader only reads the pattern and enable.
        // A fully acted character clears the entire mask.
        if (const uint32_t pattern = side_of(x)) {
            if (pattern > 5) note("unknown-rim", (uint64_t{pattern} << 32) | x.signature, true);
            else if (!data.rim_gain) note("missing-rim-scene", x.signature);
            else if (!pulse_.on) {
                // The game lays this light over the finished fog, here the fog comes later. The fraction is what that takes of it at the head.
                const Effects* effects = c.scene->effects.get();
                const float point[3] = {x.head[0], x.head[1], x.head[2]};
                const float taken = effects && x.head[3] > 0 ? 1 - fog_leaves(*effects, c, point) : 0;
                e.dyes[2][3] = static_cast<float>(pattern) + (taken > 0 ? std::min(taken, 0.99f) : 0);
            }
        }
        std::memcpy(e.pulse, x.pulse, sizeof e.pulse);
        std::memcpy(e.head, x.head, sizeof e.head);
        if (x.features & CharacterColors::Dissolve) {
            e.noise = noise;
            if (noise) {
                ++dissolves_;
                std::memcpy(e.dissolve, x.dissolve, sizeof e.dissolve);
                std::memcpy(e.edge, x.edge, sizeof e.edge);
                std::memcpy(e.sphere, x.sphere, sizeof e.sphere);
            } else note("missing-dissolve-noise", x.signature);
        }
        e.edge[1] = static_cast<float>(tint);
        e.edge[2] = x.radial;
        e.edge[0] = x.rim_scale;   // w retains the edge range for dissolve coverage
        dst[i + 1] = e;
    }
    if (volumes_) {
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = sets_[c.slot];
        w.dstBinding = 2;
        w.dstArrayElement = 1;
        w.descriptorCount = volumes_;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = images.data();
        vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
    }
}

// own::dots in 16 bits, for the flags: the share has 14. characters.glsl makes it whole again. Both levels of a thing lose the same.
static uint32_t short_dots(uint32_t dots) { return dots ? 1 + ((dots - 1) >> 3 << 1 | ((dots - 1) & 1)) : 0; }

bool CharactersPart::upload(Context& c, const Characters& data) {
    gfx::Buffer& b = frames_[c.slot];
    const VkDeviceSize matrices = data.bones.size() * sizeof(Bone);
    const auto& limits = shared_->dev->properties().limits;
    const VkDeviceSize alignment = limits.minStorageBufferOffsetAlignment;
    const VkDeviceSize end = matrices + (order_.size() + 1) * sizeof(InstanceData);
    const VkDeviceSize offset = (end + alignment - 1) & ~(alignment - 1);
    const VkDeviceSize extra_bytes = 32 + sizeof(CharacterLight) + (data.colors.size() + 1) * sizeof(Extras);
    if (std::max(matrices, extra_bytes) > limits.maxStorageBufferRange) return no_frame_.note(false, "own characters, more than this card reads from one buffer", std::max(matrices, extra_bytes));
    const VkDeviceSize meter = (offset + extra_bytes + alignment - 1) & ~(alignment - 1);
    const VkDeviceSize style = (meter + 6 * sizeof(float) + alignment - 1) & ~(alignment - 1);
    const bool styled = data.figures.strength > 0;   // also with no row in the mask: a body in view is tinted without one
    const VkDeviceSize bytes = styled ? style + sizeof(FigureStyle) : meter + 6 * sizeof(float);
    if (!b || !b.mapped || b.size < bytes) {
        shared_->retired->push(b, c.number);
        b = {};
        constexpr auto usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        const VkDeviceSize size = std::max<VkDeviceSize>(bytes + bytes / 2, 256 * 1024);
        const bool made = shared_->dev->create_buffer(size, usage, gfx::MemoryUse::Upload, &b, "own characters") == VK_SUCCESS && b.mapped;
        if (!no_frame_.note(made, "own characters", size)) return false;
    }
    std::memcpy(b.mapped, data.bones.data(), matrices);
    const uint32_t first = first_material_;
    auto* poses = reinterpret_cast<InstanceData*>(static_cast<uint8_t*>(b.mapped) + matrices);
    const auto near = [&](int i) { return static_cast<uint32_t>(std::clamp(c.scene->world->near_fade[i], 0.0f, 255.0f) * 256.0f); };   // as WorldPart has it
    const uint32_t near_fade = c.scene->world ? near(0) | near(1) << 16 : 0;
    for (size_t i = 0; i < order_.size(); ++i) {
        const auto& mesh = *order_[i];
        const auto index = mesh.material_index;
        const bool has = index < data.materials.size() &&
                         (index >= data.colors.size() || !(data.colors[index].features & CharacterColors::Missing));
        if (!has) ++plain_;
        InstanceData instance = {};
        instance.pose = mesh.pose;
        if (has) instance.pose.material = index < data.colors.size() ? index + 1 : 0;
        instance.outline[3] = 0.8f;
        instance.material = has ? first + index : kNoMaterial;
        instance.flags = (has && data.materials[index].cut_out && may_have_holes(data, index) ? 1u : 0u) | (mesh.blended ? 2u : 0u) | (mesh.outline ? 4u : 0u) | (mesh.depth_first ? 32u : 0u);
        if (mesh.scenery) instance.flags |= 16u | (mesh.outline ? 0u : short_dots(mesh.dots) << 8);
        else if (mesh.stand_in()) instance.flags |= mesh.dots ? 4u : 0u;   // in the maps, where no lines are: the shadow of someone who takes it with them
        else if (c.temporal) instance.flags |= 64u;
        if (!mesh.scenery && !mesh.outline && !mesh.blended && index < data.colors.size() && data.colors[index].crowd) instance.flags |= 256u;   // of the others these bits are something else
        if (const float left = left_of(mesh, data); left < 1.0f) instance.flags |= static_cast<uint32_t>(255.0f * (1.0f - left) + 0.5f) << 24;
        if (has && index < data.colors.size()) {
            const auto& colors = data.colors[index];
            instance.kind = static_cast<uint32_t>(colors.kind);
            if (colors.kind != CharacterColors::Kind::Hair || mesh.skin.geometry.uv2.address)
                instance.mask = shared_->textures->texture(c, colors.mask);
            std::memcpy(instance.tint, colors.tint, sizeof colors.tint);
            std::memcpy(instance.detail, colors.detail, sizeof colors.detail);
            using Kind = CharacterColors::Kind;
            if (colors.kind == Kind::Hair && (instance.flags & 3u)) note("hair-alpha-coverage", colors.signature);
            const auto ramp = colors.kind == Kind::Eye ? colors.feature_ramp : colors.ramp;
            instance.tint[3] = static_cast<float>(shared_->textures->texture(c, ramp));
            if ((colors.kind == Kind::Skin || colors.kind == Kind::Cloth) && colors.detail[2] > 0) {
                const float range = colors.detail[1] * mesh.height_scale;
                if (range > 0 && std::isfinite(1.0f / range)) instance.detail[1] = 1.0f / range;
                else instance.detail[2] = 0;
            }
            if (colors.kind == Kind::Face) instance.detail[3] = static_cast<float>(shared_->textures->texture(c, colors.feature_ramp));
            if ((ramp && !instance.tint[3]) || (colors.kind == Kind::Face && colors.feature_ramp && !instance.detail[3]) ||
                (colors.mask && !instance.mask)) note("unavailable-map", colors.signature);
            std::memcpy(instance.colors, colors.colors, sizeof colors.colors);
            std::memcpy(instance.outline, colors.outline, sizeof colors.outline);
        }
        if (mesh.skin.edge.address) instance.flags |= 8u;
        if (mesh.scenery && !instance.kind) instance.mask = near_fade;
        if (mesh.outline) {
            // Keep the per-material width above the four flags without adding another instance attribute.
            const float width = index < data.colors.size() ? data.colors[index].outline_width : 1.0f;
            if (width > 0) instance.flags |= static_cast<uint32_t>(std::min(65535.0f, width * 4096.0f)) << 8;
        }
        if (mesh.figure && !mesh.outline && index < data.colors.size()) {
            instance.outline[0] = data.colors[index].root_y;
            instance.outline[1] = float(mesh.figure);
        }
        if (mesh.visible_side && !mesh.outline) {
            instance.flags |= 128u;
            instance.outline[2] = float(mesh.visible_side);
        } else if (const uint32_t side = pulse_.on && !mesh.outline && !mesh.blended && !mesh.stand_in() && !mesh.mask_only && !mesh.fine_only && index < data.colors.size() ? side_of(data.colors[index]) : 0; side && side <= 5) {
            instance.flags |= 128u;
            instance.outline[2] = float(side);
            cover_figure(pulse_.areas, figure_rect(c, mesh));
        }
        instance.kind |= uint32_t(mesh.receiver) << 8;
        if (mesh.outline) instance.kind |= static_cast<uint32_t>(data.outlines_back() * 1048576.0f) << 16;
        else if (mesh.line > 0) instance.kind |= static_cast<uint32_t>(std::min(65535.0f, mesh.line * 8192.0f)) << 16;
        poses[i] = instance;
    }
    poses[order_.size()] = {};
    auto* base = static_cast<uint8_t*>(b.mapped) + offset;
    const auto* effects = c.scene->effects.get();
    const float staged = effects && effects->exposure.people.on ? std::exp2(-effects->exposure.people.offset) : 1.0f;
    const float parameters[] = {data.shadow_strength, data.sun_weight, data.time, data.rim_gain, staged, 0, 0, 0};
    std::memcpy(base, parameters, sizeof parameters);
    // The limit of the lamps' light is meant for people before the scene makes them darker or brighter, and their exposure below has that in it.
    CharacterLight people = data.light;
    if (effects && effects->exposure.automatic && effects->exposure.people.on) people.lamps[3] -= effects->exposure.people.offset;
    std::memcpy(base + sizeof parameters, &people, sizeof people);
    extras(c, data, reinterpret_cast<Extras*>(base + sizeof parameters + sizeof data.light));
    // A fixed or CPU exposure and the GPU meter both supply the place and people's exposures.
    // On a cut the previous meter sample belongs to a different view.
    const float estimate = surface_exposure(c);
    const float levels[] = {estimate, 0, c.exposure > 0 ? 1.0f : 0.0f, c.people, 0,
                            c.exposure_aim > 0 ? 100 * kExposureAtZero / (c.exposure_aim * light_scale(c.scene->light)) : 0.0f};   // as the meter has it
    std::memcpy(static_cast<uint8_t*>(b.mapped) + meter, levels, sizeof levels);
    figures_.exposure = {b.buffer, meter, sizeof levels};
    if (styled) {
        static_assert(sizeof(FigureStyle) == 172);
        std::memcpy(static_cast<uint8_t*>(b.mapped) + style, &data.figures, sizeof data.figures);
        figures_.style = {b.buffer, style, sizeof data.figures};
    }
    shared_->dev->flush_buffer(b);
    const VkDescriptorBufferInfo bi = {b.buffer, 0, matrices};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sets_[c.slot];
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &bi;
    const VkDescriptorBufferInfo more = {b.buffer, offset, extra_bytes};
    const VkDescriptorBufferInfo exposure = c.exposure_buffer ? VkDescriptorBufferInfo{c.exposure_buffer, 0, sizeof levels}
                                                              : VkDescriptorBufferInfo{b.buffer, meter, sizeof levels};
    VkWriteDescriptorSet writes[] = {w, w, w};
    writes[1].dstBinding = 1;
    writes[1].pBufferInfo = &more;
    writes[2].dstBinding = 3;
    writes[2].pBufferInfo = &exposure;
    vkUpdateDescriptorSets(shared_->dev->device(), 3, writes, 0, nullptr);
    return true;
}

Variants& CharactersPart::variants(const PipelineKey& key, Needs needs) {
    // Neighbours in a list mostly have the same formats. What is finished stays as it is until try_again, so it needs no second search.
    if (last_ && !last_->second.again && last_->first == key) return last_->second;
    const auto [it, fresh] = pipelines_.try_emplace(key);
    last_ = &*it;                           // the others stay where they are when one is added
    Variants& p = it->second;
    // Those that this scene does not draw are made too, but no frame waits for them.
    const uint64_t made = orders_made() + 1;
    const uint32_t bits = p.needed | static_cast<uint32_t>(needs);
    if (!fresh && (!p.again || (p.made == made && bits == p.needed && OrderAhead::urgency() <= p.urgency))) return p;
    p.again = true;                         // until the end of this
    p.made = made;
    p.urgency = OrderAhead::urgency();
    p.needed = bits;
    const auto has = [&](Needs n) { return (bits & static_cast<uint32_t>(n)) != 0; };
    VkVertexInputBindingDescription bind[9];
    VkVertexInputAttributeDescription attr[16];
    bool usable = true, waits = false;
    for (uint32_t i = 0; i < 8; ++i) {
        const VkFormat f = key.formats[i];
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(shared_->dev->physical(), f, &fp);
        if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) || nvn::vk_format_is_integer(f) != (i == 2) ||
            nvn::vk_format_is_signed_int(f)) usable = false;
        bind[i] = {i, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        // Keep locations 7 and 8 (pose and material) common to the colour and shadow shaders.
        attr[i] = {i == 7 ? 14u : i, i, f, 0};
    }
    bind[8] = {8, 0, VK_VERTEX_INPUT_RATE_INSTANCE};
    for (uint32_t i = 0; i < 8; ++i)
        attr[8 + i] = {i == 7 ? 15u : 7 + i, 8, i < 2 ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT, i * 16};
    if (usable) {
        PipelineDesc pd;
        pd.layout = layout_;
        pd.vs = vs_;
        pd.fs = fs_;
        pd.vertex.vertexBindingDescriptionCount = std::size(bind);
        pd.vertex.vertexAttributeDescriptionCount = std::size(attr);
        pd.vertex.pVertexBindingDescriptions = bind;
        pd.vertex.pVertexAttributeDescriptions = attr;
        pd.dynamic_stride = true;
        pd.robust_vertices = shared_->dev->features().ubo_robustness > 0;
        pd.topology = key.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pd.color = kSceneFormat;
        pd.depth = kDepthFormat;
        pd.depth_test = pd.depth_write = true;
        // What is there already is kept: this comes a second time when some of them could not be made.
        const auto make = [&](VkPipeline& to, uint32_t bit, const char* name, bool needed = true) {
            if (to || p.refused & bit) return;
            pd.name = name;
            bool later = false;
            std::optional<OrderAhead> ahead;
            if (!needed && !OrderAhead::on()) ahead.emplace();
            (void)short_here();
            to = make_pipeline(shared_->dev->device(), pd, later);
            waits = waits || later;
            if (to || later) return;
            p.refused |= bit;
            if (short_here()) p.short_of |= bit;
        };
        if (key.mask) {
            pd.dynamic_faces = true;
            pd.layout = figures_.mask_layout;
            pd.depth = VK_FORMAT_UNDEFINED;
            pd.depth_write = pd.depth_test = false;
            pd.color = key.veil ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8_UNORM;
            pd.fs = key.veil ? figures_.veil_fs : figures_.mask_fs;
            make(p.solid, Variants::Solid, key.veil ? "people, mask, see-through" : "people, mask");
        } else if (key.shadow != VK_FORMAT_UNDEFINED) {
            pd.layout = shadow_layout_;
            pd.vs = key.lamp ? lamp_vs_ : shadow_vs_;
            pd.fs = key.lamp ? lamp_fs_ : VK_NULL_HANDLE;
            if (key.lamp) {
                pd.compare = VK_COMPARE_OP_LESS_OR_EQUAL;
                pd.dynamic_faces = true;
            }
            pd.color = VK_FORMAT_UNDEFINED;
            pd.depth = key.shadow;
            pd.depth_clamp = key.clamp;
            // Position, joints, weights and pose. Cut-outs also need UV and surface,
            // and the dissolve pattern is projected using the unposed normal.
            const VkVertexInputAttributeDescription shadow[] = {attr[0], attr[2], attr[3], attr[8], attr[4], attr[9], attr[1]};
            pd.vertex.pVertexAttributeDescriptions = shadow;
            pd.vertex.vertexAttributeDescriptionCount = 4;
            make(p.solid, Variants::Solid, key.lamp ? "people, a lamp's shadow" : "people, shadow");
            if (cut_vs_) {
                pd.vertex.vertexAttributeDescriptionCount = std::size(shadow);
                pd.vs = key.lamp ? lamp_cut_vs_ : cut_vs_;
                pd.fs = key.lamp ? lamp_cut_fs_ : cut_fs_;
                make(p.cut, Variants::Cut, key.lamp ? "people, a lamp's shadow with holes" : "people, shadow with holes");
            }
        } else if (key.projected) {
            pd.dynamic_faces = true;
            pd.compare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            pd.projected = true;
            pd.lamp_shadows = key.lamp_shadows;
            pd.surfaces = key.surfaces;
            if (key.surfaces) pd.fs = surfaces_;
            make(p.solid, Variants::Solid, key.lamp_shadows ? "bending scenery, with marks and shadows from lamps" : "bending scenery, with marks");
        } else if (key.common) {
            // Where it is missing the program for all people draws them.
            pd.dynamic_faces = true;
            pd.compare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            pd.figure = 2 + key.common;
            pd.surfaces = key.surfaces;
            if (pd.surfaces) make((pd.fs = surfaces_, p.shaded), Variants::Shaded, "people, common, with surfaces");
            else make(p.solid, Variants::Solid, "people, common");
        } else {
            // Dynamic winding and culling also serve the outline hull.
            pd.dynamic_faces = true;
            pd.compare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            pd.figure = key.line ? 2 : 1;
            bool plain = has(Needs::Solid);
            if (shared_->surfaces) {
                pd.surfaces = true;
                pd.over_surfaces = key.line && shared_->dev->features().independent_blend;   // without it the hull hides what is under it there
                pd.fs = surfaces_;
                make(p.shaded, Variants::Shaded, key.line ? "people, lines, with surfaces" : "people, with surfaces", has(Needs::Shaded));
                if (p.refused & Variants::Shaded) plain = plain || has(Needs::Shaded);   // then all go without surfaces
                pd.surfaces = pd.over_surfaces = false;
                pd.fs = fs_;
            }
            make(p.solid, Variants::Solid, key.line ? "people, lines" : "people", plain);
            if (!key.line) {
                const VkPipelineColorBlendAttachmentState masked = {};
                pd.blend = &masked;
                pd.figure = 0;
                make(p.depth, Variants::Depth, "people, depth", has(Needs::Cloth));
                pd.layout = cloth_layout_;
                pd.fs = cloth_fs_;
                pd.blend = nullptr;
                pd.figure = 2;
                make(p.line, Variants::Line, "people, see-through, lines", has(Needs::Cloth));
                const VkPipelineColorBlendAttachmentState alpha = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                                                                  VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, 0xf};
                pd.blend = &alpha;
                pd.depth_write = false;
                pd.figure = 1;
                make(p.blend, Variants::Blend, "people, see-through", has(Needs::Cloth));
            }
        }
    }
    if (waits) return p;
    if (key.projected) {
        if (!p.solid) NXLOG_W("own", "missing pipeline for marks on bending scenery");
    } else if (key.common) {
        if (!p.solid && !p.shaded) NXLOG_W("own", "no pipeline for common people of kind %u: the one for all draws them, which is slower", key.common);
    } else if (!p.solid || (!key.mask && !key.line && (key.shadow ? cut_vs_ && !p.cut : !p.blend || !p.depth || !p.line)))
        NXLOG_W("own", "no character pipeline%s for position %d, normal %d, joints %d, weights %d: %s", key.line ? " (lines)" : "", key.formats[0], key.formats[1],
                    key.formats[2], key.formats[3], !usable ? "its draws are left out" : key.shadow ? "its shadows are missing" : key.veil ? "the light of a side lies over its see-through cloth" : key.mask ? "its outline is missing" : "it is missing, and the game's picture stays");
    else if (!key.mask && !key.shadow && !key.projected)
        NXLOG_I("own", "people pipeline %zu%s: position %d, normal %d, joints %d, weights %d, uv %d %d, edge %d, tangent %d%s", pipelines_.size(), key.line ? " (lines)" : "", key.formats[0], key.formats[1],
                key.formats[2], key.formats[3], key.formats[4], key.formats[5], key.formats[6], key.formats[7], key.strip ? ", strip" : "");
    p.again = false;
    return p;
}

void CharactersPart::note(const char* reason, uint64_t id, bool priority) {
    for (uint32_t i = 0; i < note_count_; ++i) {
        auto& n = notes_[i];
        if (n.id == id && std::strcmp(n.reason, reason) == 0) { ++n.count; return; }
    }
    // Optional maps can fail on many different materials while a scene loads.
    // Keep at least half the entries for unknown callbacks, kinds and absent base maps.
    if (note_count_ < (priority ? notes_.size() : notes_.size() / 2)) notes_[note_count_++] = {reason, id, 1};
    else ++overflow_;
}

void CharactersPart::prepare(Context& c) {
    // In the game the light that marks a unit comes after all that can lie over people, and after the lines inside them. Where that cannot be the figure's own
    // shader adds it: without the picture of the surfaces and while the step is still being made. Whether there is that picture is known only after this, so
    // when it cannot be made one frame has neither. The game has this light in battles seen from above and on the world map, never with the dungeon's sense:
    // the test for that only keeps the bits free that both use.
    const Characters* people = c.scene->characters.get();
    pulse_.areas.clear();
    pulse_.on = people && people->rim_gain && people->figures.mode != 1 && shared_->surfaces && shared_->textures->indexed() &&
                (!pulse_.without || c.number - pulse_.without > 600) &&
                std::any_of(people->colors.begin(), people->colors.end(), [](const auto& x) { return side_of(x) % 6 != 0; }) && pulse_.ready(shared_->dev->device());
    select(c);
    figures_.old.collect(*shared_->dev, c.number, kSlots);
    figures_.ready = false;
    figures_.areas.clear();
    figures_.stage = c.scene->characters && c.scene->characters->figures.mode == 2 ? Stage::FiguresLate : Stage::Figures;   // the map's lines lie over its marks
    figures_.rows.clear();
    if (c.scene->characters && c.scene->characters->figures.strength > 0 && shared_->textures->indexed() && !figures_.failed) {
        const Characters& data = *c.scene->characters;
        for (uint32_t j = 0; j < batches_.size(); ++j) {
            const auto& b = batches_[j];
            for (uint32_t k = b.first; k < b.first + b.count; ++k) {
                const auto& m = *order_[k];
                // The dungeon sense tints a body in view whether it has a row in the mask or not.
                const bool seen = data.figures.mode == 1 && m.visible_side && !m.mask_only;
                bool row = m.figure;
                if (m.outline || !(row || seen)) continue;
                // The shape of hair cards is in their texture. Without that they would be solid, and show so through a wall.
                if (row && m.material_index < data.materials.size() && data.materials[m.material_index].cut_out &&
                    !shared_->textures->has_color(first_material_ + m.material_index)) {
                    note("figure-texture", m.material_index < data.colors.size() ? data.colors[m.material_index].signature : 0, true);
                    row = false;
                    if (!seen) continue;
                }
                const auto rect = figure_rect(c, m);
                if (!rect.extent.width || !rect.extent.height) continue;
                cover_figure(figures_.areas, rect);
                if (row) figures_.rows.push_back({m.figure_order, j, k});
            }
        }
        std::sort(figures_.rows.begin(), figures_.rows.end(), [](auto a, auto b) { return a.order < b.order; });
        if (data.mask_rows && (c.number == 1 || c.number % 300 == 0))
            NXLOG_I("own", "silhouettes: %u rows, %zu on screen, mode %u", data.mask_rows, figures_.rows.size(), data.figures.mode);
    }
    if (figures_.areas.empty() && figures_.mask && c.number - figures_.last > 600) figures_.retire(c.number);
}

// See-through people and the lines around them take the light of the sides from what is behind them, whatever their own side is and however much shows
// through, as in the game: they leave the mark of a hull, which has no such light. Only where that light goes. On the world map those who are only an outline
// do the same with their whole shape.
void CharactersPart::draw_veils(Context& c) {
    int32_t l = INT32_MAX, t = INT32_MAX, r = 0, b = 0;
    for (const VkRect2D& a : pulse_.areas) {
        l = std::min(l, a.offset.x);
        t = std::min(t, a.offset.y);
        r = std::max(r, a.offset.x + static_cast<int32_t>(a.extent.width));
        b = std::max(b, a.offset.y + static_cast<int32_t>(a.extent.height));
    }
    constexpr auto write = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    constexpr auto sample = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, target = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    image_barrier(c.cb, c.shares->image, VK_IMAGE_ASPECT_COLOR_BIT, read, target, sample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, write,
                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = c.shares->view;
    color.imageLayout = target;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo pass{VK_STRUCTURE_TYPE_RENDERING_INFO};
    pass.layerCount = pass.colorAttachmentCount = 1;
    pass.renderArea = {{l, t}, {static_cast<uint32_t>(r - l), static_cast<uint32_t>(b - t)}};
    pass.pColorAttachments = &color;
    vkCmdBeginRendering(c.cb, &pass);
    vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
    vkCmdSetScissor(c.cb, 0, 1, &pass.renderArea);
    const VkDescriptorSet sets[] = {c.frame_set, shared_->textures->set(c), figures_.depths[c.slot], sets_[c.slot]};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, figures_.mask_layout, 0, 4, sets, 0, nullptr);
    submit(c, solid_batches_, visible_batches_, nullptr, false, false, true);
    if (c.scene->characters->figures.mode == 2) submit(c, 0, static_cast<uint32_t>(figures_.rows.size()), nullptr, false, true, true);
    vkCmdEndRendering(c.cb);
    image_barrier(c.cb, c.shares->image, VK_IMAGE_ASPECT_COLOR_BIT, target, read, write, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, sample,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

bool CharactersPart::figure_shaders() {
    if (figures_.failed) return false;
    if (figures_.mask_fs || figures_.init(*shared_, set_layout_)) return true;
    figures_.shutdown(*shared_->dev);
    figures_.failed = true;
    note("figure-pipeline", 0, true);
    return false;
}

void CharactersPart::after_scene(Context& c, VkImageView depth) {
    const bool bare = c.scene->characters && c.scene->characters->figures.mode == 2 && !figures_.rows.empty();
    const bool veils = pulse_.on && !pulse_.areas.empty() && c.shares && (visible_batches_ > solid_batches_ || bare) && !figures_.failed;
    if (!depth || !c.surface_image || (figures_.areas.empty() && !veils)) return;
    auto& dev = *shared_->dev;
    if (!figure_shaders()) return;
    figures_.read_depth(c, dev.device(), depth);
    if (veils) draw_veils(c);
    if (figures_.areas.empty()) return;
    const bool complete = figures_.pipelines(dev.device());
    if (!complete && figures_.asked) { note("figure-pipeline", 0, true); return; }
    if (!figures_.images(dev, c)) { note("figure-images", 0, true); return; }
    figures_.begin(c);
    const VkDescriptorSet sets[] = {c.frame_set, shared_->textures->set(c), figures_.depths[c.slot], sets_[c.slot]};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, figures_.mask_layout, 0, 4, sets, 0, nullptr);
    submit(c, 0, static_cast<uint32_t>(figures_.rows.size()), nullptr, false, true);
    figures_.finish(c);
    figures_.ready = complete;            // else the scene is not shown, and the mask was drawn to ask for its pipelines too
}

void CharactersPart::select(Context& c) {
    order_.clear();
    visible_ = visible_batches_ = 0;
    keys_.clear();
    batches_.clear();
    for (auto& draws : personal_) draws.clear();
    lamp_boxes_.clear();
    stand_ins_ = casters_ = scenery_batches_ = solid_batches_ = blended_batches_ = cloth_instances_ = 0;
    depth_first_ = 0;
    solid_ = draws_ = drawn_ = 0;
    volumes_ = markings_ = eyes_ = dissolves_ = 0;
    if (!c.scene->characters) return;
    const Characters& data = *c.scene->characters;
    const auto max_stride = shared_->dev->properties().limits.maxVertexInputBindingStride;
    const auto bad_stream = [max_stride](const Attribute* a) {
        return a->address && (!a->format || !a->bytes || !a->stride || a->stride > max_stride || a->bytes > UINT64_MAX - a->address);
    };
    using Kind = CharacterColors::Kind;
    using Issue = Characters::LightIssue;
    switch (data.light_issue) {
    case Issue::None: break;
    case Issue::View: note("missing-light-view", 0, true); break;
    case Issue::Blocks: note("invalid-light-block", 0, true); break;
    case Issue::Values: note("invalid-light-values", 0, true); break;
    case Issue::ShadePower: note("invalid-shade-power", 0, true); break;
    case Issue::Modes:
        if (data.main_mode > 2) note("unknown-DirLightMode", data.main_mode, true);
        if (data.actor_mode > 4) note("unknown-ActorLightMode", data.actor_mode, true);
        break;
    }
    for (const auto type : data.unknown_types) note("callback", type, true);
    for (const auto& x : data.colors) {
        if (x.features & CharacterColors::Missing) note("missing-plain", x.signature, true);
    }
    if (data.sun_unreadable && !named_unreadable_) {
        NXLOG_W("own", "unreadable character sun pass or mismatched owner, using visible casters");
        named_unreadable_ = true;
    }
    first_material_ = shared_->textures->materials(c, data.materials);
    keys_.reserve(data.meshes.size());
    const auto drop = [&](const CharacterMesh& m) { ++(unseen(m) ? c.stats.shadow_dropped : c.stats.dropped); };
    for (const CharacterMesh& m : data.meshes) {
        keys_.push_back(skin_key(m.skin));
        if (m.material_index < data.colors.size()) {
            const auto& x = data.colors[m.material_index];
            // The game supplies depth-only stand-ins without any colour texture.
            if (!m.stand_in() && !m.fine_only && x.kind == Kind::Unknown) {
                note("unknown-skip", x.signature, true);
                drop(m);
                continue;
            }
        }
        // The shape of scenery with holes is in its texture. Without that it would be a solid card with a solid shadow.
        if (m.scenery && m.material_index < data.materials.size() && data.materials[m.material_index].cut_out &&
            !shared_->textures->has_color(first_material_ + m.material_index)) {
            drop(m);
            continue;
        }
        const Geometry& g = m.skin.geometry;
        const Pose& p = m.pose;
        const auto attrs = streams(m.skin);
        if (std::any_of(attrs.begin(), attrs.end(), bad_stream) ||
            !p.count || p.first > data.bones.size() || p.count > data.bones.size() - p.first || p.influences > 4 ||
            (p.influences && (!m.skin.joints.address || components(m.skin.joints.format) < p.influences)) ||
            (p.influences > 1 && (!m.skin.weights.address || components(m.skin.weights.format) < p.influences)) ||
            !g.position.address || !g.index_count || !g.index_address || (g.index_size != 2 && g.index_size != 4)) {
            drop(m);
            continue;
        }
        if (m.person && m.blended) ++blended_casters_;
        order_.push_back(&m);
        if (!m.stand_in() && !m.mask_only && !m.fine_only) {
            ++visible_;
            if (!m.blended) ++solid_;
        }
    }
    if (order_.empty()) return;
    formats_.clear();
    sort_.clear();
    for (const CharacterMesh* m : order_) kinds_.push_back(formats_.add(std::get<0>(keys_[m - data.meshes.data()])));
    formats_.settle();
    for (size_t i = 0; i < order_.size(); ++i) sort_.emplace_back(*order_[i], formats_.rank(kinds_[i]), static_cast<uint32_t>(order_[i] - data.meshes.data()));
    kinds_.clear();
    const auto skins = [&](uint32_t a, uint32_t b) { return keys_[a] < keys_[b]; };
    std::sort(sort_.begin(), sort_.end(), [&](const PeopleOrder& a, const PeopleOrder& b) { return a.before(b, skins); });
    for (size_t i = 0; i < sort_.size(); ++i) order_[i] = &data.meshes[sort_[i].index];
    if (!upload(c, data)) {
        c.no_memory = c.no_memory || visible_;
        for (const CharacterMesh* m : order_) drop(*m);
        order_.clear();
        visible_ = solid_ = 0;
        return;
    }
    batches(c, data);
}

// The kind of a part of a person that has none of what kCommon in shaders/characters.glsl leaves out, or 0.
uint32_t CharactersPart::common(const Characters& data, const CharacterMesh& mesh) const {
    using Colors = CharacterColors;
    const uint32_t m = mesh.material_index;
    if (mesh.scenery || m >= data.colors.size() || m >= data.materials.size()) return 0;
    const Colors& x = data.colors[m];
    if (x.kind == Colors::Kind::Plain || static_cast<uint32_t>(x.kind) > kKinds || (x.features & (Colors::Missing | Colors::Dissolve)) || x.scar || x.tattoo) return 0;
    if (x.special || x.flash != 1 || x.coverage < 1 || (x.rim[2] > 0 && data.acted_share != 0) || x.hair_noise[1] > 0 || (x.pulse[0] > 0 && x.pulse[3] > 0)) return 0;
    if (!pulse_.on && side_of(x)) return 0;     // then the light of its side is in the program for all
    const Textures& textures = *shared_->textures;
    return (x.kind == Colors::Kind::Cloth ? textures.one_layer(first_material_ + m) : textures.one_picture(first_material_ + m)) ? static_cast<uint32_t>(x.kind) : 0;
}

// Resolve each stream once for the colour pass and all live cascades. The same base instance selects
// the same pose and material in every pass, even in a batch of several people.
void CharactersPart::batches(Context& c, const Characters& data) {
    batches_.reserve(order_.size());
    const auto cull = [&](const CharacterMesh& m) {
        if (m.outline) return VK_CULL_MODE_FRONT_BIT;
        return m.material_index < data.colors.size() && !data.colors[m.material_index].two_sided ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    };
    const bool rare_light = has_rare_light(c.scene->light.get());
    const bool veils = shared_->surfaces && shared_->textures->indexed();      // where the light of the sides is laid over the picture
    Attributes previous{};
    const Range zero = {frames_[c.slot].buffer, data.bones.size() * sizeof(Bone) + order_.size() * sizeof(InstanceData), true};
    for (uint32_t i = 0; i < order_.size();) {
        const uint32_t first = i;
        const auto& mesh = *order_[i];
        const auto& s = mesh.skin;
        const auto& g = s.geometry;
        const auto faces = cull(mesh);
        const bool mirror = mirrored(data.bones[mesh.pose.first]);
        bool cut = false, fades = false, thins = false;
        do {
            const auto m = order_[i++]->material_index;
            cut |= m < data.materials.size() && data.materials[m].cut_out && may_have_holes(data, m);
            cut |= m < data.colors.size() && (data.colors[m].special == 2 || (data.colors[m].features & CharacterColors::Dissolve));
            thins |= left_of(*order_[i - 1], data) < 1.0f;
            fades |= (order_[i - 1]->scenery || order_[i - 1]->stand_in()) && left_of(*order_[i - 1], data) < 1.0f;
        } while (i < order_.size() && order_[i]->mask_only == mesh.mask_only && order_[i]->fine_only == mesh.fine_only && order_[i]->sun_maps == mesh.sun_maps && order_[i]->lamp_maps == mesh.lamp_maps && order_[i]->blended == mesh.blended && order_[i]->outline == mesh.outline && order_[i]->depth_first == mesh.depth_first && order_[i]->skin == s && order_[i]->scenery == mesh.scenery &&
                 cull(*order_[i]) == faces && mirror == mirrored(data.bones[order_[i]->pose.first]));
        const auto key = drawn_key(std::get<0>(keys_[&mesh - data.meshes.data()]), mesh);
        Batch b{};
        b.first = first;
        b.count = i - first;
        b.pipelines = mesh.stand_in() || mesh.mask_only || mesh.fine_only ? nullptr : &variants(key, mesh.blended ? Needs::Cloth : shared_->surfaces ? Needs::Shaded : Needs::Solid);
        const uint32_t kind = b.pipelines && !mesh.blended && !mesh.outline && !rare_light ? common(data, mesh) : 0;
        if (kind && std::all_of(order_.begin() + first + 1, order_.begin() + i, [&](const CharacterMesh* m) { return common(data, *m) == kind; })) {
            const OrderAhead ahead;         // it gives the same picture, so nothing waits for it
            auto less = key;
            less.common = kind;
            less.surfaces = shared_->surfaces;
            b.common = &variants(less);
        }
        // Whether this view has the surface images is not known yet (c.surfaces). submit looks again.
        if (b.pipelines && shared_->surfaces && !mesh.blended && !b.pipelines->shaded && b.pipelines->solid) c.surfaces_failed = true;
        b.cull = faces;
        b.mirrored = mirror;
        b.depth_first = mesh.depth_first;
        b.cut = cut && cut_vs_;
        b.fades = fades && cut_vs_;
        b.thins = thins && cut_vs_;
        b.ib = c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true);
        bool ok = b.ib.ok && b.ib.offset % g.index_size == 0;
        if (b.pipelines) {
            const bool made = mesh.blended ? b.pipelines->blend && b.pipelines->depth && b.pipelines->line : b.pipelines->solid || b.pipelines->shaded;
            const uint32_t no = b.pipelines->refused;   // whether others are still being made does not matter
            if (mesh.blended ? no & Variants::See : no & Variants::Solid && (!shared_->surfaces || no & Variants::Shaded))
                c.refused = std::max(c.refused, mesh.blended ? b.pipelines->all_of(Variants::See) : b.pipelines->one_of(shared_->surfaces ? Variants::Solid | Variants::Shaded : Variants::Solid));
            ok &= made;
        }
        const auto attrs = streams(s);
        const bool same = std::equal(attrs.begin(), attrs.end(), previous.begin(), [](auto* a, auto* b) { return b && *a == *b; });
        b.stream = same ? batches_.back().stream : static_cast<uint32_t>(batches_.size());
        for (size_t k = 0; !same && ok && k < attrs.size(); ++k) {
            const Attribute& a = *attrs[k];
            const Range r = a.address ? c.resolve(a.address, a.bytes, false) : zero;
            ok = r.ok;
            b.buffers[k] = r.buffer;
            b.offsets[k] = r.offset;
            b.strides[k] = a.address ? a.stride : 0;
            b.sizes[k] = a.address ? a.bytes : sizeof(InstanceData);
        }
        if (!ok) { (unseen(mesh) ? c.stats.shadow_dropped : c.stats.dropped) += b.count; continue; }
        previous = attrs;
        b.box = static_cast<uint32_t>(lamp_boxes_.size());
        batches_.push_back(b);
        // Asked for with whom it hides the light of a side, whether anybody has that yet or not: made only then, the light would lie over them for some frames.
        if (veils && (mesh.figure & 64u || (mesh.blended && b.pipelines && !mesh.scenery)) && figure_shaders()) {
            std::optional<OrderAhead> ahead;
            if (!OrderAhead::on()) ahead.emplace(Urgency::Soon);
            auto veil = std::get<0>(keys_[&mesh - data.meshes.data()]);
            veil.mask = veil.veil = true;
            (void)variants(veil);
        }
        if (mesh.mask_only) continue;
        if (mesh.stand_in()) {
            ++stand_ins_;
            if (mesh.sun_maps) ++casters_;
            for (uint32_t k = b.first; mesh.lamp_maps && k < b.first + b.count; ++k) lamp_boxes_.emplace_back(mesh.lamp_maps, world_box(*order_[k], data.bones));
            continue;
        }
        // Instances of the same skin can belong to several figures. Share
        // streams with the colour pass and split only the depth draws.
        for (uint32_t j = first; j < i;) {
            const auto person = order_[j]->person;
            const uint32_t start = j++;
            while (j < i && order_[j]->person == person) ++j;
            if (person && person <= personal_.size() && !mesh.scenery && !mesh.outline)
                personal_[person - 1].push_back({static_cast<uint32_t>(batches_.size() - 1), start, j - start});
        }
        if (mesh.fine_only) continue;
        ++visible_batches_;
        if (!mesh.outline) c.stats.seen += b.count;
        if (!mesh.blended) {
            ++solid_batches_;
            scenery_batches_ += mesh.scenery;
            if (!mesh.outline && !data.sun_lists) ++casters_;
        } else {
            cloth_instances_ += b.count;
            if (!mesh.outline) {
                ++blended_batches_;
                if (b.depth_first) depth_first_ += b.count;
            }
        }
    }
}

void CharactersPart::submit(Context& c, uint32_t begin, uint32_t end, const ShadowView* view, bool depth_only, bool mask, bool veil) {
    if (begin == end) return;
    const VkCommandBuffer cb = c.cb;
    const VkDeviceSize poses = c.scene->characters->bones.size() * sizeof(Bone), stride = sizeof(InstanceData);
    vkCmdBindVertexBuffers2(cb, 8, 1, &frames_[c.slot].buffer, &poses, nullptr, &stride);
    VkPipeline bound = VK_NULL_HANDLE;
    VkDescriptorSet light = VK_NULL_HANDLE;
    uint32_t stream = UINT32_MAX;
    VkCullModeFlags cull = UINT32_MAX;
    VkFrontFace front = VK_FRONT_FACE_MAX_ENUM;
    const auto* personal = view && view->person ? &personal_[view->person - 1] : nullptr;
    for (uint32_t i = begin; i < end; ++i) {
        const auto* range = personal ? &(*personal)[i] : nullptr;
        const auto& b = batches_[mask ? figures_.rows[i].batch : range ? range->batch : i];
        const auto& mesh = *order_[mask ? figures_.rows[i].instance : b.first];
        if (depth_only && !b.depth_first) continue;
        if (veil && mesh.scenery) continue;
        if (view) {
            if (!range && (view->people == mesh.scenery || !b.reaches)) continue;
        } else if (!mask && !veil && c.people_light && !depth_only) {
            const auto next = mesh.scenery ? shared_->lighting->set(c) : c.people_light;
            if (light != next) {
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 2, 1, &next, 0, nullptr);
                light = next;
            }
        }
        const auto& skin = mesh.skin;
        const auto& g = skin.geometry;
        VkPipeline p = view || mask || veil ? VK_NULL_HANDLE : depth_only ? b.pipelines->depth : mesh.blended ? (mesh.outline ? b.pipelines->line : b.pipelines->blend) :
                       c.surfaces ? b.pipelines->shaded : b.pipelines->solid;
        if (p && b.common && !depth_only)
            if (const VkPipeline common = c.surfaces ? b.common->shaded : b.common->solid) p = common, ++c.stats.common_people;
        if (p && mesh.scenery && !mesh.blended && !depth_only && shared_->surfaces) {
            const auto special = [&](bool lamps, bool now) -> VkPipeline {
                auto& marked = b.pipelines->marked[lamps];
                if (!now && marked[0] && marked[1]) return VK_NULL_HANDLE;
                return c.mark_pipeline(marked[c.surfaces], marked[!c.surfaces], now, lamps ? Urgency::Rare : Urgency::Usual, [&](bool surfaces) -> std::optional<VkPipeline> {
                    auto key = std::get<0>(keys_[&mesh - c.scene->characters->meshes.data()]);
                    key.projected = true;
                    key.lamp_shadows = lamps;
                    key.surfaces = surfaces;
                    const Variants& made = variants(key);
                    return made.again ? std::nullopt : std::optional(made.solid);
                });
            };
            VkPipeline m = VK_NULL_HANDLE;
            if (c.lamp_reach || c.warm_lamps) m = special(true, c.lamp_reach);
            if (!m && (c.mark_buffer || c.warm_marks)) m = special(false, c.mark_buffer);
            if (m) p = m;
        }
        if (mask || veil) {
            auto key = std::get<0>(keys_[&mesh - c.scene->characters->meshes.data()]);
            key.mask = true;
            key.veil = veil;
            std::optional<OrderAhead> ahead;   // no picture waits for a veil: until it is there the light lies over that cloth
            if (veil && !OrderAhead::on()) ahead.emplace(Urgency::Soon);
            p = variants(key).solid;
            if (!p && veil) continue;
            if (!p) { note("figure-mask", 0, true); continue; }
        }
        if (view) {
            const auto& pair = variants(shadow_key(std::get<0>(keys_[&mesh - c.scene->characters->meshes.data()]), view->depth, view->depth_clamp));
            p = b.cut || b.fades || (b.thins && view->person) ? pair.cut : pair.solid;
            if (!p && !b.cut) p = pair.solid;   // whole until that one is made
            if (!p) { c.stats.shadow_dropped += range ? range->count : b.count; continue; }
        }
        if (!p && !view && !mask && !veil && !mesh.blended && !depth_only) {   // surfaces came or went after the batches were made
            const auto& now = variants(drawn_key(std::get<0>(keys_[&mesh - c.scene->characters->meshes.data()]), mesh), c.surfaces ? Needs::Shaded : Needs::Solid);
            p = c.surfaces ? now.shaded : now.solid;
            const bool no = c.surfaces ? now.refused & Variants::Shaded : now.refused & Variants::Solid;
            if (!p && no) {                // nobody may be missing without a word
                if (c.surfaces && !(now.refused & Variants::Solid)) c.surfaces_failed = true;
                else c.refused = std::max(c.refused, now.one_of(c.surfaces ? Variants::Solid | Variants::Shaded : Variants::Solid));
            }
        }
        if (!p) { c.stats.dropped += b.count; continue; }   // drawn again without surfaces, or this scene is not shown
        if (bound != p) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
        if (!view) {
            const VkCullModeFlags faces = mask ? VK_CULL_MODE_BACK_BIT : b.cull;
            if (cull != faces) vkCmdSetCullMode(cb, cull = faces);
            const bool clockwise = (c.viewport.height > 0) != b.mirrored;
            const VkFrontFace winding = clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
            if (front != winding) vkCmdSetFrontFace(cb, front = winding);
        }
        if (stream != b.stream) {
            stream = b.stream;
            const auto& v = batches_[stream];
            vkCmdBindVertexBuffers2(cb, 0, 8, v.buffers, v.offsets, v.sizes, v.strides);
            if (!view) ++c.stats.vertex_binds;
        }
        vkCmdBindIndexBuffer(cb, b.ib.buffer, b.ib.offset, g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        if (mask) {
            vkCmdDrawIndexed(cb, g.index_count, 1, 0, g.base_vertex, figures_.rows[i].instance);
            ++c.stats.draws;
            continue;
        }
        vkCmdDrawIndexed(cb, g.index_count, range ? range->count : b.count, 0, g.base_vertex, range ? range->first : b.first);
        if (view) ++c.stats.shadow_draws;
        else {
            ++c.stats.draws;
            if (!depth_only && !veil) c.stats.instances += b.count;
        }
    }
}

// Project the local box through the palette. Joint blends stay inside the convex hull
// of those boxes. A batch with no reliable bounds stays in, even behind the camera.
bool reaches_sun(const CharacterMesh& m, const Characters& data, const float* clip) {
    const auto& b = m.bounds;
    if (b.extent[0] < 0) return true;
    for (unsigned axis = 0; axis < 2; ++axis) {
        const float* row = clip + 4 * axis;
        bool left = true, right = true;
        for (uint32_t i = 0; i < m.pose.count && (left || right); ++i) {
            const auto& bone = data.bones[m.pose.first + i].row;
            const auto dot = [&](int j) { return row[0]*bone[0][j] + row[1]*bone[1][j] + row[2]*bone[2][j]; };
            float center = row[3] + dot(3), radius = 0;
            for (int j = 0; j < 3; ++j) {
                const float x = dot(j);
                center += x * b.center[j];
                radius += std::abs(x) * b.extent[j];
            }
            left &= center + radius < -1;
            right &= center - radius > 1;
        }
        if (left || right) return false;
    }
    return true;
}

ShadowCasters CharactersPart::shadow_casters(const Context& c, const ShadowView& view) const {
    ShadowCasters result;
    if (view.person) {
        result.people = view.person <= personal_.size() && !personal_[view.person - 1].empty();
        return result;
    }
    const bool listed = c.scene->characters && c.scene->characters->sun_lists;
    // Use each fitted slice's own caster list. The two fallback squares
    // have different extents and must use the union of those lists.
    const uint32_t base = listed ? visible_batches_ : 0;
    for (uint32_t i = base; i < base + casters_; ++i) {
        const auto& b = batches_[i];
        const auto first = order_.begin() + b.first;
        if (listed && c.scene->world->sun.count >= 2 && c.scene->world->sun.texel[0] > 0 && !((*first)->sun_maps & (1u << view.cascade))) {
            b.reaches = false;
            continue;
        }
        b.reaches = std::any_of(first, first + b.count, [&](const auto* m) {
            return reaches_sun(*m, *c.scene->characters, view.clip);
        });
        if (!b.reaches) continue;
        if ((*first)->scenery) result.moving = true;
        else result.people = true;
    }
    return result;
}

void CharactersPart::draw_shadow(Context& c, const ShadowView& view) {
    if (!view.moving || view.person > personal_.size()) return;
    const uint32_t count = view.person ? static_cast<uint32_t>(personal_[view.person - 1].size()) : casters_;
    if (!count) return;
    const VkDescriptorSet sets[] = {sets_[c.slot], shared_->textures->set(c)};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, shadow_layout_, 0, 2, sets, 0, nullptr);
    // The sun clips the same strands as the colour pass.
    float push[14];
    std::memcpy(push, view.clip, 12 * sizeof(float));
    push[12] = c.uniforms->jitter[2] - (c.temporal ? 1.0f : 0.0f);
    push[13] = view.person ? 1.0f : 0.0f;
    vkCmdPushConstants(c.cb, shadow_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
    const uint32_t first = !view.person && c.scene->characters->sun_lists ? visible_batches_ : 0;
    submit(c, first, first + count, &view);
}

bool CharactersPart::lamp_modules() {
    if (lamp_vs_ || lamp_failed_) return !lamp_failed_;
    const VkDevice d = shared_->dev->device();
    lamp_vs_ = make_module(d, kCharactersLampVert, sizeof kCharactersLampVert);
    lamp_fs_ = make_module(d, kCharactersLampFrag, sizeof kCharactersLampFrag);
    bool ok = lamp_vs_ && lamp_fs_;
    if (cut_vs_) {
        lamp_cut_vs_ = make_module(d, kCharactersLampCutVert, sizeof kCharactersLampCutVert);
        lamp_cut_fs_ = make_module(d, kCharactersLampCutFrag, sizeof kCharactersLampCutFrag);
        ok = ok && lamp_cut_vs_ && lamp_cut_fs_;
    }
    if (!ok) {
        NXLOG_W("own", "no shaders for people's shadows from lamps: there are none");
        for (auto* m : {&lamp_vs_, &lamp_fs_, &lamp_cut_vs_, &lamp_cut_fs_}) drop(d, *m);
    }
    lamp_failed_ = !ok;
    return ok;
}

void CharactersPart::draw_lamp(Context& c, const LampView& view) {
    if (!stand_ins_ || !lamp_modules()) return;
    const VkCommandBuffer cb = c.cb;
    const VkDescriptorSet sets[] = {sets_[c.slot], shared_->textures->set(c)};
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, shadow_layout_, 0, 2, sets, 0, nullptr);
    float push[16];
    std::memcpy(push, view.rows, sizeof view.rows);
    std::memcpy(push + 12, view.lamp, sizeof view.lamp);
    vkCmdPushConstants(cb, shadow_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
    const Characters& data = *c.scene->characters;
    const VkDeviceSize poses = data.bones.size() * sizeof(Bone), stride = sizeof(InstanceData);
    vkCmdBindVertexBuffers2(cb, 8, 1, &frames_[c.slot].buffer, &poses, nullptr, &stride);
    vkCmdSetCullMode(cb, VK_CULL_MODE_BACK_BIT);
    VkPipeline bound = VK_NULL_HANDLE;
    for (uint32_t i = visible_batches_; i < visible_batches_ + stand_ins_; ++i) {
        const Batch& b = batches_[i];
        const CharacterMesh& mesh = *order_[b.first];
        if (!(mesh.lamp_maps >> view.number & 1)) continue;
        const auto boxes = std::span(lamp_boxes_).subspan(b.box, b.count);
        if (std::ranges::none_of(boxes, [&](const auto& i) { return !i.second.any() || lamp_sees(view.rows, i.second); })) continue;
        auto key = shadow_key(std::get<0>(keys_[&mesh - data.meshes.data()]), view.depth, false);
        key.lamp = true;
        std::optional<OrderAhead> ahead;      // like marks, their shadow can stay out for a moment
        if (c.may_lack_marks) ahead.emplace(Urgency::Soon);
        const auto& pair = variants(key);
        ahead.reset();
        const VkPipeline p = b.cut ? pair.cut : pair.solid;
        if (!p) {
            if (pair.again) c.lacks_marks = c.lacks_marks || c.may_lack_marks;
            else c.stats.shadow_dropped += b.count;
            continue;
        }
        if (bound != p) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
        vkCmdSetFrontFace(cb, b.mirrored != view.mirrored ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
        const Batch& v = batches_[b.stream];
        vkCmdBindVertexBuffers2(cb, 0, 8, v.buffers, v.offsets, v.sizes, v.strides);
        const Geometry& g = mesh.skin.geometry;
        vkCmdBindIndexBuffer(cb, b.ib.buffer, b.ib.offset, g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(cb, g.index_count, b.count, 0, g.base_vertex, b.first);
        ++c.stats.lamp_draws;
    }
}

// See-through people, on the finished scene. All layers of their cloth show, far to near, but for the few parts that the game draws into the depth first.
// Whatever comes later goes by what is behind them: only those parts and the lines are in a depth, and the lines only in the ground's.
void CharactersPart::draw_cloth(Context& c, Stage stage) {
    const uint32_t lines = solid_batches_ + blended_batches_;
    const Stats before = c.stats;
    bind_shared(c, *shared_, layout_);
    const VkDescriptorSet people = sets_[c.slot];
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &people, 0, nullptr);
    if (stage == Stage::ClothDepth) {
        submit(c, solid_batches_, lines, nullptr, true);
    } else {
        // The low fog comes after them in the game and goes by what is behind, or by the ground there, where the place wants that.
        const Effects* e = c.scene->effects.get();
        const VkImageView low = e && e->height_fog.to_ground && c.ground_depth ? c.ground_depth : c.depth;
        const VkDescriptorSet set = cloth_sets_[2 * c.slot + (stage == Stage::ClothLines)];
        const VkDescriptorBufferInfo fog = {c.fog_buffer ? c.fog_buffer : no_fog_.buffer, 0, sizeof(FogNumbers)};
        const VkDescriptorImageInfo pictures[2] = {{cloth_smooth_, c.fog_place ? c.fog_place : c.any_cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                   {cloth_nearest_, low, low == c.depth ? c.depth_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        const VkWriteDescriptorSet writes[2] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &fog, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pictures, nullptr, nullptr}};
        vkUpdateDescriptorSets(shared_->dev->device(), 2, writes, 0, nullptr);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cloth_layout_, 4, 1, &set, 0, nullptr);
        if (stage == Stage::Cloth) submit(c, solid_batches_, lines, nullptr);
        else submit(c, lines, visible_batches_, nullptr);
    }
    drawn_ += c.stats.instances - before.instances;
    draws_ += c.stats.draws - before.draws;
}

void CharactersPart::draw(Context& c, Stage stage) {
    if (stage == Stage::ClothDepth || stage == Stage::Cloth || stage == Stage::ClothLines) return draw_cloth(c, stage);
    if (stage == Stage::Pulse) return pulse_.draw(c, shared_->dev->device(), figures_.exposure);
    if (stage == Stage::Figures || stage == Stage::FiguresLate) {
        figures_.draw(c, shared_->dev->device());
        return;
    }
    if ((stage != Stage::Solid && stage != Stage::People && stage != Stage::Transparent) || !c.scene->characters) return;
    const bool done = stage == Stage::Transparent;   // the solids, all that is drawn before the fog
    // A failed surface pass restarts the solids and restores the shared
    // statistics. Discard the same attempt from our per-part totals.
    if (stage == Stage::Solid) draws_ = drawn_ = 0;
    if (!done && pulse_.on && !pulse_.areas.empty() && !c.surfaces) pulse_.without = c.number;
    const Characters& data = *c.scene->characters;
    const Stats before = c.stats;
    const uint32_t from = stage == Stage::People ? scenery_batches_ : 0, to = stage == Stage::People ? solid_batches_ : scenery_batches_;
    if (!done && to > from) {
        bind_shared(c, *shared_, layout_);
        const VkDescriptorSet set = sets_[c.slot];
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &set, 0, nullptr);
        submit(c, from, to, nullptr);
    }
    if (data.without_shape && !named_absent_) {
        NXLOG_I("own", "a model with no shape in the sun lists casts nothing, e.g. model %08x", data.missing_example);
        named_absent_ = true;
    }
    drawn_ += c.stats.instances - before.instances;
    draws_ += c.stats.draws - before.draws;
    if (done && (c.number == 1 || c.number % 300 == 0)) {   // the see-through parts are counted here and drawn later
        NXLOG_I("own", "blended meshes tagged for personal shadows since last report: %u", blended_casters_);
        blended_casters_ = 0;
        if (data.sun_lists) NXLOG_I("own", "character sun rows %u/%u/%u/%u/%u, %u shapes including scenery, %u models without a row",
                                    data.sun_rows[0], data.sun_rows[1], data.sun_rows[2], data.sun_rows[3], data.sun_rows[4],
                                    data.sun_shapes, data.without_shape);
        char details[1024] = {};
        size_t at = 0;
        for (uint32_t i = 0; i < note_count_ && sizeof(details) - at > 56; ++i) {
            const auto& n = notes_[i];
            const int size = std::snprintf(details + at, sizeof(details) - at, " %s=%llx(%u)", n.reason,
                                           static_cast<unsigned long long>(n.id), n.count);
            if (size <= 0 || static_cast<size_t>(size) >= sizeof(details) - at) break;
            at += size;
        }
        uint32_t kinds[static_cast<size_t>(CharacterColors::Kind::Unknown) + 1] = {};
        for (const auto& x : data.colors) ++kinds[static_cast<size_t>(x.kind)];
        NXLOG_I("own", "characters: %u rows, unsupported %u, invalid %u, %zu meshes, %zu palettes, %zu bones, %zu materials, %zu blended (%u into the depth), "
                       "%u caster batches, %u draws, %u instances, %zu dropped, plain/skin/cloth/face/hair/eye/brow/unknown "
                       "%u/%u/%u/%u/%u/%u/%u/%u, volume/markings/extra-eye/dissolve %u/%u/%u/%u, shadow %s %.3f sun %.3f rim %.2f, material fallback %u, overflow %u%s",
                data.objects, data.unsupported, data.invalid, data.meshes.size(), data.palettes.size(), data.bones.size(),
                data.materials.size(), size_t{visible_ - solid_},
                depth_first_, casters_, draws_ + visible_batches_ - solid_batches_, drawn_ + cloth_instances_,
                data.meshes.size() - data.sun_shapes - data.lamp_shapes - data.mask_shapes - data.fine_shapes - drawn_ - cloth_instances_,
                kinds[0], kinds[1], kinds[2], kinds[3], kinds[4], kinds[5], kinds[6], kinds[7],
                volumes_, markings_, eyes_, dissolves_, data.light.shade[3] ? "scene" : data.has_settings ? "missing-character-light" : "fallback", data.shadow_strength, data.sun_weight, data.rim_gain, plain_, overflow_, details);
        plain_ = note_count_ = overflow_ = 0;
    }
}

}  // namespace

std::unique_ptr<Part> make_characters_part() { return std::make_unique<CharactersPart>(); }

}  // namespace nxrt::own
