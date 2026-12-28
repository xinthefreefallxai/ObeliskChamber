// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's effects part: the sky with its clouds (nxrt/own_effects.h), drawn after the solid things and only where none is. The
// fog is in the last step (own_final.cpp).
#include <algorithm>
#include <cmath>
#include <cstring>

#include "nxrt/log.h"
#include "own_pipelines.h"
#include "own_sky.h"
#include "own_sky_rim.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/sky.frag.inc"
#include "shaders/spv/sky.vert.inc"
#include "shaders/spv/sky_clouds.comp.inc"

constexpr uint32_t kRows = 256;
constexpr VkDeviceSize kGlowBytes = VkDeviceSize{SkyGlow::kSize} * SkyGlow::kSize * 6 * 4;
constexpr VkExtent2D kCloudsSize = {2048, 1024};   // as the pictures of clouds: their thin wisps are one or two points wide
constexpr uint64_t kCloudsAge = 120;      // frames after which the clouds' light is worked out again: their picture may have become sharper
struct SkyUniforms {                      // as shaders/sky.glsl has it
    float middle[4], right[4], up[4];
    float sun_direction[4], sun_color[4];
    float cloud_weights[4], cloud_light_direction[4], cloud_light_color[4], cloud_moon[4], cloud_cover[4], cloud_height[4], cloud_flow[4];
    float glow[4], glow_height[4];
    float moon_direction[4], moon_light[4], moon_color[4], moon_halo[4], halo[32];
    float ramp[kRows][4];
};

class EffectsPart final : public Part {
public:
    const char* name() const override { return "effects"; }
    bool init(const Shared& shared) override {
        shared_ = &shared;
        VkDevice d = shared.dev->device();
        constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT, kCs = VK_SHADER_STAGE_COMPUTE_BIT;
        constexpr VkDescriptorType kPicture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        set_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | kFs | kCs, nullptr},
                                          {1, kPicture, 1, kFs, nullptr}, {2, kPicture, 1, kCs, nullptr}, {3, kStorage, 1, kCs, nullptr},
                                          {4, kPicture, 2, kFs, nullptr}, {5, kPicture, 1, kFs, nullptr}});
        if (!set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {kPicture, 5}, {kStorage, 1}}, kSlots)) return false;
        gfx::ImageDesc id;
        id.width = kCloudsSize.width;
        id.height = kCloudsSize.height;
        id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        id.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        id.name = "own clouds";
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};   // around the sky, and from its top to the horizon
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;                       // for the moon's picture, the others have one level
        si.maxLod = VK_LOD_CLAMP_NONE;
        sampler_ = make_sampler(d, si);
        if (!sampler_ || shared.dev->create_image(id, &clouds_) != VK_SUCCESS) return false;
        id.width = id.height = SkyGlow::kSize;
        id.array_layers = 6;
        id.format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        id.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        id.name = "own sky glow";
        for (gfx::Image& i : glow_)
            if (shared.dev->create_image(id, &i) != VK_SUCCESS) return false;
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (shared.dev->create_buffer(kGlowBytes * 2, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &glow_upload_[i], "own sky glow") != VK_SUCCESS ||
                !glow_upload_[i].mapped)
                return false;
            if (shared.dev->create_buffer(sizeof(SkyUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &uniforms_[i], "own sky") != VK_SUCCESS ||
                !uniforms_[i].mapped)
                return false;
            const VkDescriptorBufferInfo bi = {uniforms_[i].buffer, 0, sizeof(SkyUniforms)};
            const VkDescriptorImageInfo read = {sampler_, clouds_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, written = {VK_NULL_HANDLE, clouds_.view, VK_IMAGE_LAYOUT_GENERAL};
            const VkDescriptorImageInfo glow[2] = {{sampler_, glow_[0].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {sampler_, glow_[1].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
            const VkWriteDescriptorSet w[4] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 4, 0, 2, kPicture, glow, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 1, 0, 1, kPicture, &read, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 3, 0, 1, kStorage, &written, nullptr, nullptr}};
            vkUpdateDescriptorSets(d, 4, w, 0, nullptr);
        }
        layout_ = part_layout(shared, set_layout_);
        PipelineDesc pd;
        pd.layout = layout_;
        pd.name = "sky";
        pd.vs = make_module(d, kSkyVert, sizeof kSkyVert);
        pd.fs = make_module(d, kSkyFrag, sizeof kSkyFrag);
        pd.color = kSceneFormat;
        pd.depth = kDepthFormat;
        pd.depth_test = true;
        pd.compare = VK_COMPARE_OP_EQUAL;     // where the depth is still 0
        if (layout_ && pd.vs && pd.fs) pipeline_ = make_pipeline(d, pd);
        drop(d, pd.vs);
        drop(d, pd.fs);
        bake_ = create_pipeline(d, layout_, LocalModule(d, kSkyCloudsComp, sizeof kSkyCloudsComp), "the clouds");
        return pipeline_ && bake_ && rim_.init(shared, set_layout_);
    }
    void try_again() override { rim_.try_again(); }
    void ahead(Round round) override { if (round == Round::Small) rim_.ahead(*shared_); }
    void shutdown() override {
        if (!shared_) return;
        VkDevice d = shared_->dev->device();
        rim_.shutdown(*shared_);
        drop(d, pipeline_);
        drop(d, bake_);
        drop(d, layout_);
        drop(d, sampler_);
        if (clouds_) shared_->dev->destroy_image(clouds_);
        clouds_ = {};
        clouds_ready_ = false;
        baked_ = {};
        for (int i = 0; i < 2; ++i) {
            if (glow_[i]) shared_->dev->destroy_image(glow_[i]);
            glow_[i] = {};
            glow_held_[i] = nullptr;
            glow_ready_[i] = false;
        }
        for (gfx::Buffer& b : glow_upload_) {
            if (b) shared_->dev->destroy_buffer(b);
            b = {};
        }
        sets_.shutdown(d);
        drop(d, set_layout_);
        for (gfx::Buffer& b : uniforms_) {
            if (b) shared_->dev->destroy_buffer(b);
            b = {};
        }
        shared_ = nullptr;
    }
    void prepare(Context& c) override {
        rim_.rest(c, *shared_);
        const Effects* e = c.scene->effects.get();
        const ViewRays rays = view_rays(*c.uniforms);
        draw_ = e && e->sky.ramp.size() > 1 && rays.ok;
        if (!draw_) return;
        const Sky& s = e->sky;
        c.stats.seen += shows(s);
        const float scale = light_scale(c.scene->light);
        SkyUniforms u = {};
        for (int i = 0; i < 3; ++i) {
            u.middle[i] = rays.middle[i];
            u.right[i] = rays.right[i];
            u.up[i] = rays.up[i];
            u.sun_direction[i] = s.sun_direction[i];
            u.sun_color[i] = s.sun_color[i] * scale;
        }
        u.sun_direction[3] = s.sun_size > 0 ? std::cos(s.sun_size) : 2.0f;   // 2: nowhere
        for (uint32_t r = 0; r < kRows; ++r) {
            const std::array<float, 3> v = s.ramp.size() == kRows ? s.ramp[r] : at(s.ramp, (static_cast<float>(r) + 0.5f) / kRows);
            for (int i = 0; i < 3; ++i) u.ramp[r][i] = v[i] * scale;
        }
        glow(c, s, scale, u);
        moon(c, s.moon, scale, u);
        const bool bake = clouds(c, s.clouds, scale, u);
        std::memcpy(uniforms_[c.slot].mapped, &u, sizeof u);
        shared_->dev->flush_buffer(uniforms_[c.slot]);
        constexpr VkPipelineStageFlags2 kFs = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kCs = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        if (bake) {
            // A frame in flight may still read what is there.
            image_barrier(c.cb, clouds_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, kFs, 0, kCs, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            const VkDescriptorSet set = sets_[c.slot];
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, bake_);
            vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 3, 1, &set, 0, nullptr);
            vkCmdDispatch(c.cb, kCloudsSize.width / 8, kCloudsSize.height / 8, 1);
            image_barrier(c.cb, clouds_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCs,
                          VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kFs, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        } else if (!clouds_ready_) {                         // not looked at, but bound
            image_barrier(c.cb, clouds_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kFs, 0, kFs,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        clouds_ready_ = true;
    }
    void after_scene(Context& c, VkImageView depth) override {
        const Effects* e = c.scene->effects.get();
        if (e && e->rim.amount > 0 && (draw_ || e->rim.of_picture) && !(e->rim.of_picture && c.mist)) rim_.record(c, *shared_, sets_[c.slot], depth);
    }
    // Sheets of fog hang in the mouths of caves. The light that comes through is that of the opening with the sheet before it.
    void after_mist(Context& c, VkImageView depth) override {
        const Effects* e = c.scene->effects.get();
        if (e && e->rim.amount > 0 && e->rim.of_picture) rim_.record(c, *shared_, sets_[c.slot], depth, true);
    }
    void discard() override {
        clouds_ready_ = glow_ready_[0] = glow_ready_[1] = false;
        baked_ = {};
    }
    bool in_scene(Stage s) const override { return s == Stage::Sky; }
    void draw(Context& c, Stage stage) override {
        if (stage != Stage::Sky || !draw_) return;
        const VkDescriptorSet set = sets_[c.slot];
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        bind_shared(c, *shared_, layout_);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 3, 1, &set, 0, nullptr);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
        ++c.stats.draws;
    }

private:
    // What the clouds' light depends on.
    struct Baked {
        uint64_t map = 0;                 // 0: nothing was worked out yet
        uint64_t stamp = 0, content = 0;
        VkImageView view = VK_NULL_HANDLE;
        float weights[4] = {}, direction[3] = {};
    };
    // The light around the sun: brings maps that are not in our images yet there, and fills in the settings.
    void glow(Context& c, const Sky& s, float scale, SkyUniforms& u) {
        constexpr VkPipelineStageFlags2 kFs = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kCopy = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        for (uint32_t i = 0; i < 2; ++i) {
            const auto& g = s.glow[i];
            const bool use = g && g->texels.size() * 4 == kGlowBytes && s.glow_gain[i] > 0;
            if (use) u.glow[i] = s.glow_gain[i] * scale;
            if (glow_ready_[i] && (!use || g == glow_held_[i])) continue;
            image_barrier(c.cb, glow_[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kFs, 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
            if (use) {
                const gfx::Buffer& b = glow_upload_[c.slot];
                std::memcpy(static_cast<char*>(b.mapped) + kGlowBytes * i, g->texels.data(), kGlowBytes);
                shared_->dev->flush_buffer(b);
                VkBufferImageCopy r = {};
                r.bufferOffset = kGlowBytes * i;
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6};
                r.imageExtent = {SkyGlow::kSize, SkyGlow::kSize, 1};
                vkCmdCopyBufferToImage(c.cb, b.buffer, glow_[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            }                                                // else it is not looked at, but bound
            glow_held_[i] = use ? g : nullptr;
            image_barrier(c.cb, glow_[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          kFs, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
            glow_ready_[i] = true;
        }
        u.glow[2] = s.glow_stops[0];
        u.glow[3] = s.glow_stops[1] - s.glow_stops[0];
        u.glow_height[0] = s.glow_height[0];
        u.glow_height[2] = s.saturation;
        u.glow_height[1] = 1.0f / std::max(s.glow_height[1] - s.glow_height[0], 1e-4f);
    }
    void moon(Context& c, const Moon& m, float scale, SkyUniforms& u) {
        const Picture p = m.map && m.size > 0 && c.texture ? c.texture(m.map) : Picture{};
        c.stats.textures_missing += m.map && m.size > 0 && !p.view;
        const VkDescriptorImageInfo ii = {sampler_, p.view ? p.view : clouds_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
        vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
        const float size = std::clamp(m.size, 0.0f, 1.0f), cosine = std::cos(size);
        for (int i = 0; i < 3; ++i) {
            u.moon_direction[i] = m.direction[i];
            u.moon_light[i] = -m.light_direction[i];
            u.moon_color[i] = m.color[i] * scale;
            u.moon_halo[i] = m.halo_color[i] * scale;
        }
        u.moon_direction[3] = p.view ? cosine * cosine : 2.0f;
        u.moon_light[3] = 1.0f / std::max(std::sin(size), 1e-6f);
        u.moon_halo[3] = m.halo_cosine < 1.0f ? 1.0f / std::max(1.0f - m.halo_cosine, 1e-6f) : 0.0f;
        std::copy(m.halo.begin(), m.halo.end(), u.halo);
        u.cloud_moon[3] = m.halo_grain;
    }
    // Fills in the clouds' settings, when there are clouds to see. True: their light has to be worked out first.
    bool clouds(Context& c, const Clouds& k, float scale, SkyUniforms& u) {
        if (!k.map || !(k.amount > 0)) return false;
        const Picture p = c.texture ? c.texture(k.map) : Picture{};
        Baked now = {k.map, p.stamp, p.content, p.view, {}, {}};
        std::copy_n(k.weights, 4, now.weights);
        std::copy_n(k.light_direction, 3, now.direction);
        const auto same = [&] { return std::equal(now.weights, now.weights + 4, baked_.weights) && std::equal(now.direction, now.direction + 3, baked_.direction); };
        bool bake = false;
        if (p.view) {
            bake = baked_.map != k.map || baked_.view != p.view || baked_.stamp != p.stamp || baked_.content != p.content || !same() || c.number - baked_at_ >= kCloudsAge;
        } else {
            ++c.stats.textures_missing;
            if (baked_.map != k.map) return false;           // else what is there still fits
        }
        if (bake) {
            baked_ = now;
            baked_at_ = c.number;
            const VkDescriptorImageInfo ii = {sampler_, p.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr};
            vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
        }
        std::copy_n(k.weights, 4, u.cloud_weights);
        for (int i = 0; i < 3; ++i) {
            u.cloud_light_direction[i] = k.light_direction[i];
            u.cloud_light_color[i] = k.light_color[i] * scale;
            u.cloud_moon[i] = k.moon_color[i] * scale;
        }
        u.cloud_light_direction[3] = k.amount;
        u.cloud_light_color[3] = k.sky_behind;
        u.cloud_cover[0] = k.density;
        u.cloud_cover[1] = k.below;
        u.cloud_cover[2] = k.above - k.below;
        u.cloud_height[0] = k.low;
        u.cloud_height[1] = 1.0f / std::max(k.high - k.low, 1e-4f);
        // By the game's clock, as its own: they drift with what the wind moves, and stand still with it.
        const double t = (c.scene->world ? static_cast<double>(c.scene->world->time) : 0.0) * k.speed;
        u.cloud_flow[0] = k.flow[0];
        u.cloud_flow[1] = k.flow[1];
        u.cloud_flow[2] = static_cast<float>(t - std::floor(t));
        u.cloud_flow[3] = static_cast<float>(t + 0.5 - std::floor(t + 0.5));
        return bake;
    }

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    SlotSets sets_;
    RimPictures rim_;
    gfx::Buffer uniforms_[kSlots];
    bool draw_ = false;
    VkPipeline bake_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    gfx::Image clouds_;                   // their light and density (sky_clouds.comp)
    bool clouds_ready_ = false;           // it is in the layout it is read in
    Baked baked_;
    gfx::Image glow_[2];
    gfx::Buffer glow_upload_[kSlots];
    std::shared_ptr<const SkyGlow> glow_held_[2];   // what the images have
    bool glow_ready_[2] = {};
    uint64_t baked_at_ = 0;
};

}  // namespace

std::unique_ptr<Part> make_effects_part() { return std::make_unique<EffectsPart>(); }

}  // namespace nxrt::own
