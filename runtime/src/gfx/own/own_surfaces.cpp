// SPDX-License-Identifier: GPL-3.0-or-later
// Half-size visibility from this view's surfaces, then a depth-guided multiplication of the solid scene's light.
#include "own_surfaces.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

#include "nxrt/log.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/surfaces.vert.inc"
#include "shaders/spv/surfaces_apply.frag.inc"
#include "shaders/spv/surfaces_ground.frag.inc"
#include "shaders/spv/surfaces_sample.frag.inc"

constexpr auto kInput = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
constexpr auto kArea = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
constexpr auto kAttachment = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto kWrite = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kSample = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr auto kColorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kColorUse = kColorWrite | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
constexpr auto kDepth = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr auto kDepthUse = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr auto kFetch = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
constexpr VkFormat kSurface = VK_FORMAT_R8G8B8A8_UNORM, kShade = VK_FORMAT_R16G16B16A16_SFLOAT, kGround = VK_FORMAT_R32_SFLOAT, kSpots = VK_FORMAT_R8_UNORM;

void to_sample(VkCommandBuffer cb, const gfx::Image& i) {
    image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, kAttachment, kRead, kWrite, kColorWrite, kSample, kFetch);
}

VkRenderingAttachmentInfo attach(VkCommandBuffer cb, const gfx::Image& i, bool keep = false) {
    image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, keep ? kAttachment : VK_IMAGE_LAYOUT_UNDEFINED, kAttachment,
                  kSample | kWrite, kColorWrite, kWrite, kColorUse);
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = i.view;
    a.imageLayout = kAttachment;
    a.loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    return a;
}

VkExtent2D half(VkExtent2D size) { return {(size.width + 1) / 2, (size.height + 1) / 2}; }

float dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void cross(const float* a, const float* b, float* v) {
    v[0] = a[1] * b[2] - a[2] * b[1];
    v[1] = a[2] * b[0] - a[0] * b[2];
    v[2] = a[0] * b[1] - a[1] * b[0];
}
}  // namespace

bool Surfaces::init(const Shared& shared) {
    shared_ = &shared;
    VkDevice d = shared.dev->device();
    inputs_ = make_set_layout(d, {{0, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, {1, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
                                  {2, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, {3, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
                                  {4, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, {5, kArea, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, {6, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
                                  {7, kInput, 1, VK_SHADER_STAGE_FRAGMENT_BIT}});
    if (!inputs_ || !sets_.init(d, inputs_, {{kInput, 7}, {kArea, 1}}, 2 * kSlots)) return false;
    static_assert(sizeof(Push) == 128);
    const VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    layout_ = make_pipeline_layout(d, {inputs_}, &pc);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    if (!layout_ || !sampler_) return false;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    // Outside the overhead map there is no roof. Filtering fades to zero across its border.
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    linear_ = make_sampler(d, si);
    if (!linear_) return false;
    for (auto& buf : areas_)
        if (shared.dev->create_buffer(sizeof(Area), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &buf, "own overhead heights") != VK_SUCCESS ||
            !buf.mapped) return false;

    PipelineDesc pd;
    pd.layout = layout_;
    pd.name = "dark corners";
    pd.vs = make_module(d, kSurfacesVert, sizeof kSurfacesVert);
    pd.color = kShade;
    pd.fs = make_module(d, kSurfacesSampleFrag, sizeof kSurfacesSampleFrag);
    if (pd.vs && pd.fs) sample_ = make_pipeline(d, pd);
    drop(d, pd.fs);
    pd.name = "depth without people";
    pd.color = kGround;
    pd.fs = make_module(d, kSurfacesGroundFrag, sizeof kSurfacesGroundFrag);
    if (pd.vs && pd.fs) ground_pipe_ = make_pipeline(d, pd);
    drop(d, pd.fs);
    const VkPipelineColorBlendAttachmentState multiply = {VK_TRUE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_OP_ADD,
                                                         VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, 0xf};
    pd.name = "dark corners, applied";
    pd.blend = &multiply;
    pd.color = kSceneFormat;
    pd.fs = make_module(d, kSurfacesApplyFrag, sizeof kSurfacesApplyFrag);
    if (pd.vs && pd.fs) apply_ = make_pipeline(d, pd);
    drop(d, pd.fs);
    drop(d, pd.vs);
    if (sample_ && apply_ && part_enabled("surfaces") && !spots_.init(shared, kSpots))
        NXLOG_W("own", "ground spots unavailable, keeping other screen shadows");
    return sample_ && ground_pipe_ && apply_;
}

void Surfaces::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    VkDevice d = dev.device();
    drop(d, sample_);
    drop(d, ground_pipe_);
    spots_.shutdown();
    marks_.shutdown(dev);
    drop(d, apply_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, inputs_);
    drop(d, sampler_);
    drop(d, linear_);
    for (auto& buf : areas_) {
        if (buf) dev.destroy_buffer(buf);
        buf = {};
    }
    for (auto* i : {&surface_, &shares_, &shade_, &dark_, &ground_}) {
        if (*i) dev.destroy_image(*i);
        *i = {};
    }
    used_ = retry_ = dark_used_ = ground_used_ = 0;
    no_dark_ = no_ground_ = {};
    shared_ = nullptr;
}

bool Surfaces::target(const Context& c, gfx::Image& image, VkExtent2D size, VkFormat format, const char* name) {
    if (image && image.extent.width == size.width && image.extent.height == size.height) return true;
    shared_->retired->push(image, c.number);
    image = {};
    gfx::ImageDesc id;
    id.width = size.width;
    id.height = size.height;
    id.format = format;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    id.name = name;
    return shared_->dev->create_image(id, &image) == VK_SUCCESS;
}

// Invert the three rows taking a world direction to clip x,y,w. The scene uses infinite reversed perspective.
// Work relative to the eye: subtracting world coordinates would lose precision for close-ups far from the origin.
bool rays_of(const Context& c, Rays& p) {
    const float *x = c.uniforms->clip, *y = x + 4, *z = x + 8, *w = x + 12;
    p = {};
    cross(y, w, p.dx);
    cross(w, x, p.dy);
    cross(x, y, p.origin);
    const float det = dot(x, p.dx);
    if (!(std::abs(det) > 1e-8f && std::isfinite(det) && dot(z, z) == 0 && z[3] > 0 && std::isfinite(z[3]))) return false;
    const float width = c.viewport.width, height = c.viewport.height;
    for (int i = 0; i < 3; ++i) {
        p.dx[i] *= 2 / (width * det);
        p.dy[i] *= 2 / (height * det);
        p.origin[i] = p.origin[i] / det + (0.5f - width / 2) * p.dx[i] + (0.5f - std::abs(height) / 2) * p.dy[i];
    }
    p.dx[3] = 1 / std::sqrt(dot(p.dx, p.dx));
    p.dy[3] = 1 / std::sqrt(dot(p.dy, p.dy));
    p.origin[3] = z[3];
    return true;
}

bool Surfaces::camera(const Context& c, const SurfaceSettings& settings) {
    auto& p = push_;
    p = {};
    Rays rays;
    if (!rays_of(c, rays)) return false;
    std::copy_n(rays.dx, 4, p.dx);
    std::copy_n(rays.dy, 4, p.dy);
    std::copy_n(rays.origin, 4, p.origin);
    const auto size = c.area.extent;
    p.area[0] = static_cast<float>(size.width - 1);
    p.area[1] = static_cast<float>(size.height - 1);
    const auto& ao = settings.corners;
    p.corners[0] = ao.radius;
    p.corners[1] = ao.bias;
    p.corners[2] = ao.power;
    p.corners[3] = ao.strength;
    const auto& cs = settings.contact;
    if (cs.opacity > 0 && cs.steps && c.scene->light) {
        const auto* sun = c.scene->light->sun_direction;
        const auto* color = c.scene->light->sun_color;
        if (dot(color, color) > 0 && dot(sun, sun) > 0) {
            const float angle = cs.min_angle * (std::numbers::pi_v<float> / 180);
            p.area[2] = std::cos(angle);
            p.area[3] = std::sin(angle);
            std::copy_n(sun, 3, p.light);
            p.light[3] = static_cast<float>(cs.steps);
            p.contact[0] = cs.length;
            p.contact[1] = cs.thickness;
            p.contact[2] = cs.bias;
            p.contact[3] = cs.opacity;
            p.fade[0] = cs.near_distance;
            p.fade[1] = 1 / std::max(cs.far_distance - cs.near_distance, std::numeric_limits<float>::epsilon());
            p.fade[2] = cs.power;
            p.fade[3] = cs.exclude_grass ? 1.0f : 0.0f;
        }
    }
    return true;
}

void Surfaces::retire(const Context& c) {
    for (auto* image : {&surface_, &shares_, &shade_, &dark_, &ground_}) {
        shared_->retired->push(*image, c.number);
        *image = {};
    }
}

// Only the camera's solid draws are in this depth. In particular a tree from the sun's list alone cannot cast.
bool Surfaces::has_caster(const FrameScene& scene) {
    const auto& world = *scene.world;
    const auto casts = [&](const auto& materials, uint32_t index) {
        if (index >= materials.size()) return false;
        const auto kind = materials[index].casts;
        return kind == Casts::Leaves || (kind == Casts::Grass && !world.surfaces.contact.exclude_grass);
    };
    for (const auto& draw : world.draws)
        if (draw.instance_count && draw.first_instance < world.instances.size() &&
            casts(world.materials, world.instances[draw.first_instance].material_index)) return true;
    // Scenery that bends shares the skinned list with people.
    if (scene.characters)
        for (const auto& mesh : scene.characters->meshes)
            if (!mesh.blended && casts(scene.characters->materials, mesh.material_index)) return true;
    return false;
}

bool Surfaces::prepare(Context& c, const SurfaceSettings& settings, VkRenderingAttachmentInfo* extra, bool mask, bool shadows) {
    if (shared_ && shadows) marks_.prepare(*shared_, c);
    if (shared_ && c.number - used_ > 600 && (surface_ || shares_ || shade_)) retire(c);
    if (c.number < retry_ && failed_.width == c.extent.width && failed_.height == c.extent.height) return false;
    const bool capsules = c.scene && c.scene->world && !c.scene->world->capsules.empty();
    if (!shared_ || !c.area.extent.width || !c.area.extent.height) return false;
    const bool spots = shadows && spots_.prepare(c);
    const auto& b = settings.baked;
    const bool heights = shadows && b.texture && b.minimum < 1;
    // The live field contains a texture number only. Our border sampler replaces the game's sampler.
    // Offline scenes resolve both kinds of handles through the snapshot texture table.
    overhead_ = VK_NULL_HANDLE;
    if (heights) {
        if (shared_->flat) overhead_ = shared_->flat(b.texture);
        else if (c.texture) overhead_ = c.texture(b.texture).view;
    }
    if (heights && !overhead_ && (++missing_ == 1 || missing_ % 300 == 0))
        NXLOG_W("own", "overhead heights unavailable in %u views", missing_);
    const bool project = shadows && (spots || overhead_ || settings.corners.strength > 0 || settings.contact.opacity > 0);
    if (!project) push_ = {};
    else if (!camera(c, settings)) {
        if (++skipped_ == 1 || skipped_ % 300 == 0)
            NXLOG_W("own", "screen shadows skipped %u times: unsupported projection", skipped_);
        overhead_ = VK_NULL_HANDLE;
        push_ = {};
    }
    has_spots_ = spots && push_.origin[3] > 0 && !no_dark_.waits(c.number, c.area.extent);
    if (has_spots_) {
        has_spots_ = no_dark_.note(target(c, dark_, c.area.extent, kSpots, "own dark spots"), c.number, c.area.extent);
        dark_used_ = c.number;
        if (!has_spots_) NXLOG_W("own", "no memory for the dark spots on the ground: left out");   // everything else here goes on
    } else if (dark_ && c.number - dark_used_ > 600) {  // most places have none
        shared_->retired->push(dark_, c.number);
        dark_ = {};
    }
    if (ground_ && c.number - ground_used_ > 600) {
        shared_->retired->push(ground_, c.number);
        ground_ = {};
    }
    const bool search = push_.corners[3] > 0 || push_.contact[3] > 0;
    shadows_ = shadows && (capsules || overhead_ || search || has_spots_);
    if (!mask && !shadows_) return false;
    if (!target(c, surface_, c.extent, kSurface, "own normals and material") ||
        !target(c, shares_, c.extent, kSurface, "own light shares") || (search && !target(c, shade_, half(c.area.extent), kShade, "own visibility"))) {
        failed_ = c.extent;
        retry_ = c.number + kPipelineRetry;
        if (++skipped_ == 1 || skipped_ % 300 == 0)
            NXLOG_W("own", "screen shadows and people mask skipped %u times: no image", skipped_);
        return false;
    }
    used_ = c.number;
    retry_ = 0;
    if (shadows_) {
        auto& buf = areas_[c.slot];
        auto& area = *static_cast<Area*>(buf.mapped);
        area = {};
        if (overhead_) {
            std::copy_n(c.uniforms->eye, 3, area.eye);
            area.eye[3] = b.minimum;
            std::copy_n(b.uv, 4, area.uv);
            area.height[0] = b.scale;
            area.height[1] = b.origin;
            area.height[2] = b.shift;
            area.height[3] = b.power;
            std::copy_n(b.rate, 2, area.layers);
            std::copy_n(b.threshold, 2, area.layers + 2);
        }
        area.more[0] = has_spots_;
        shared_->dev->flush_buffer(buf);
    }
    extra[0] = attach(c.cb, surface_);
    extra[1] = attach(c.cb, shares_);
    extra[0].loadOp = extra[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;   // neither people nor light shares in the sky
    return true;
}

const gfx::Image* Surfaces::ground(Context& c, const gfx::Image& depth) {
    const VkExtent2D size = half(c.area.extent);
    if (no_ground_.waits(c.number, size)) return nullptr;
    ground_used_ = c.number;
    const bool before = no_ground_.at && no_ground_.size.width == size.width && no_ground_.size.height == size.height;
    if (!no_ground_.note(target(c, ground_, size, kGround, "own depth without people"), c.number, size)) {
        // At a new size the memory of the old pictures comes back a few frames later. That is waited for, then longer.
        if (!before) no_ground_.frames = kSlots + 1;
        if (!before) NXLOG_W("own", "no memory for the depth without people, %ux%u: corners that they hide are not dark beside them until there is", size.width, size.height);
        return nullptr;
    }
    VkCommandBuffer cb = c.cb;
    const VkDescriptorSet set = sets_[c.slot + kSlots];
    const VkDescriptorImageInfo from = {sampler_, depth.view, kRead};
    const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, kInput, &from};
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &write, 0, nullptr);
    image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kRead, kDepth, kDepthUse, kSample, kFetch);
    const auto a = attach(cb, ground_);
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    ri.renderArea.extent = size;
    const VkViewport viewport = {0, 0, static_cast<float>(size.width), static_cast<float>(size.height), 0, 1};
    vkCmdBeginRendering(cb, &ri);
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ground_pipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    to_sample(cb, ground_);
    image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kSample, kFetch, kDepth, kDepthUse);
    return &ground_;
}

void Surfaces::apply(Context& c, const gfx::Image& color, const gfx::Image& depth, bool early_edges, const gfx::Image* ground) {
    VkCommandBuffer cb = c.cb;
    to_sample(cb, surface_);
    to_sample(cb, shares_);
    c.surface_image = surface_.view;
    c.shares_image = shares_.view;
    c.shares = &shares_;
    const bool edges = early_edges && std::any_of(c.parts.begin(), c.parts.end(), [&](const auto& part) { return part->wants_edges(c); });
    paint(c, color, depth, shadows_, edges, ground);
}

void Surfaces::late_edges(Context& c, const gfx::Image& color, const gfx::Image& depth) {
    paint(c, color, depth, false, true);
}

void Surfaces::paint(Context& c, const gfx::Image& color, const gfx::Image& depth, bool shadows, bool edges, const gfx::Image* ground) {
    VkCommandBuffer cb = c.cb;
    if (!shadows && !edges) {
        image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, kAttachment, kAttachment, kWrite, kColorWrite, kWrite, kColorUse);
        image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                      VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kDepth, kDepthUse, kDepth, kDepthUse);
        return;
    }
    auto draw = [&](VkPipeline pipeline, const gfx::Image& image, VkExtent2D size, bool keep, bool spots = false) {
        auto a = attach(cb, image, keep);
        if (spots) a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.layerCount = ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &a;
        ri.renderArea.extent = size;
        const VkViewport viewport = {0, 0, static_cast<float>(size.width), static_cast<float>(size.height), 0, 1};
        vkCmdBeginRendering(cb, &ri);
        vkCmdSetViewport(cb, 0, 1, &viewport);
        vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
        if (pipeline) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdDraw(cb, 3, 1, 0, 0);
        }
        if (spots) spots_.draw(c, size, depth.view, sampler_, push_.dx, push_.dy, push_.origin);
        if (keep && edges) {
            c.depth = depth.view;
            for (const auto& part : c.parts)
                if (part->wants_edges(c)) part->draw_edges(c);
            c.depth = VK_NULL_HANDLE;
        }
        vkCmdEndRendering(cb);
    };
    image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kRead, kDepth, kDepthUse, kSample, kFetch);
    if (shadows) {
        if (has_spots_) {
            draw(VK_NULL_HANDLE, dark_, c.area.extent, false, true);
            to_sample(cb, dark_);
        }
        const VkDescriptorSet set = sets_[c.slot];
        const bool search = push_.corners[3] > 0 || push_.contact[3] > 0;
        const gfx::Image* images[] = {&depth, &surface_, &shares_, search ? &shade_ : &surface_};
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet writes[8];
        for (uint32_t i = 0; i < 4; ++i) {
            ii[i] = {i == 3 ? linear_ : sampler_, images[i]->view, kRead};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, kInput, &ii[i]};
        }
        const VkDescriptorImageInfo map = {linear_, overhead_ ? overhead_ : surface_.view, kRead};
        const VkDescriptorBufferInfo area = {areas_[c.slot].buffer, 0, sizeof(Area)};
        writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 1, kInput, &map};
        writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, kArea, nullptr, &area};
        const VkDescriptorImageInfo dark = {sampler_, has_spots_ ? dark_.view : surface_.view, kRead};
        writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1, kInput, &dark};
        const VkDescriptorImageInfo hidden = {sampler_, ground ? ground->view : depth.view, kRead};
        writes[7] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 1, kInput, &hidden};
        static_cast<Area*>(areas_[c.slot].mapped)->more[1] = !ground ? 0.0f : ground == &depth ? 1.0f : 2.0f;
        shared_->dev->flush_buffer(areas_[c.slot]);
        vkUpdateDescriptorSets(shared_->dev->device(), 8, writes, 0, nullptr);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push_, &push_);
        if (search) {
            draw(sample_, shade_, half(c.area.extent), false);
            to_sample(cb, shade_);
        }
    }
    draw(shadows ? apply_ : VK_NULL_HANDLE, color, c.area.extent, true);
    image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, kAttachment, kAttachment, kWrite, kColorWrite, kWrite, kColorUse);
    image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, kRead, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, kSample, kFetch, kDepth, kDepthUse);
}

}  // namespace nxrt::own
