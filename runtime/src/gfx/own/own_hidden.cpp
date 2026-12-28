// SPDX-License-Identifier: GPL-3.0-or-later
// Hidden ground drawn independently of grid lines and cursors. A lost view must never leave an open map.
#include "own_hidden.h"
#include "own_sky.h"

#include <algorithm>
#include <cmath>

namespace nxrt::own {
namespace {
#include "shaders/spv/surfaces.vert.inc"
#include "shaders/spv/sight.frag.inc"
constexpr auto kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
constexpr auto kBuffer = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
constexpr auto kFragment = VK_SHADER_STAGE_FRAGMENT_BIT;
}

bool HiddenGround::create(const Shared& shared) {
    shared_ = &shared;
    const auto d = shared.dev->device();
    layout_ = make_set_layout(d, {{0,kImage,1,kFragment}, {1,kImage,1,kFragment}, {2,kImage,1,kFragment},
                                  {3,kBuffer,1,kFragment}, {4,kBuffer,1,kFragment}});
    if (!layout_ || !sets_.init(d, layout_, {{kImage,3}, {kBuffer,2}}, kSlots)) return false;
    pipeline_layout_ = make_pipeline_layout(d, {shared.frame_layout, layout_});
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    nearest_ = make_sampler(d, si);
    si.addressModeU = si.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    repeat_ = make_sampler(d, si);
    if (!pipeline_layout_ || !nearest_ || !repeat_) return false;
    for (auto& b : buffers_)
        if (shared.dev->create_buffer(sizeof(Data), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own hidden ground") != VK_SUCCESS || !b.mapped)
            return false;
    const VkPipelineColorBlendAttachmentState mix = {VK_TRUE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                                                    VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, 0xf};   // shaders/running.glsl
    PipelineDesc p;
    p.name = "hidden ground";
    p.color = kSceneFormat;
    p.layout = pipeline_layout_;
    p.blend = &mix;
    p.vs = make_module(d, kSurfacesVert, sizeof kSurfacesVert);
    p.fs = make_module(d, kSightFrag, sizeof kSightFrag);
    if (p.vs && p.fs) pipeline_ = make_pipeline(d, p);
    drop(d, p.vs);
    drop(d, p.fs);
    return pipeline_ != VK_NULL_HANDLE;
}

void HiddenGround::shutdown() {
    if (!shared_) return;
    const auto d = shared_->dev->device();
    drop(d, pipeline_);
    drop(d, pipeline_layout_);
    drop(d, nearest_);
    drop(d, repeat_);
    sets_.shutdown(d);
    drop(d, layout_);
    for (auto& b : buffers_) {
        if (b) shared_->dev->destroy_buffer(b);
        b = {};
    }
    history_.clear();
    shared_ = nullptr;
}

bool HiddenGround::fill(Data& data, const Context& c, const Sight& view) {
    const ViewRays rays = view_rays(*c.uniforms);
    if (!rays.ok || !(rays.depth_scale > 0)) return false;
    std::copy_n(rays.middle, 3, data.middle);
    std::copy_n(rays.right, 3, data.right);
    std::copy_n(rays.up, 3, data.up);
    data.middle[3] = rays.depth_scale;
    data.right[3] = rays.depth_offset;
    const auto& scene = *c.scene->world;
    const float inverse = 1.0f / (Sight::kSide * view.cell);
    data.grid[0] = view.center[0];
    data.grid[1] = view.center[1];
    data.grid[2] = inverse;
    data.grid[3] = view.scale;
    data.level[0] = view.low;
    data.level[1] = 1.0f / (view.high - view.low);
    const float move = inverse * scene.time * view.speed;
    data.level[2] = scene.wind[0] * move;
    data.level[3] = scene.wind[2] * move;
    if (!(inverse > 0) || !std::isfinite(inverse) || !std::isfinite(data.level[1]) ||
        !std::isfinite(data.level[2]) || !std::isfinite(data.level[3])) return false;
    std::copy_n(view.colour, 3, data.colour);
    data.colour[3] = view.opacity;
    data.control[0] = c.exposure;
    data.control[1] = view.mask ? view.on_people : 1;
    history_.update(view, c.number, data.field);
    return true;
}

void HiddenGround::prepare(Context& c) {
    pattern_ = VK_NULL_HANDLE;
    const auto& view = c.scene->world->sight;
    if (!view || !view->battle || view->battle->refused.load() || !view->pattern) return;
    const auto* shared = shared_;
    // Like the overhead heights this is a tagged texture number. The repeat sampler belongs to this pass.
    if (shared->flat) pattern_ = shared->flat(view->pattern);
    else if (c.texture) pattern_ = c.texture(view->pattern).view;
    c.waiting_for_pattern = !pattern_;
}

void HiddenGround::draw(Context& c, Stage stage) {
    if (!wants(stage, c)) return;
    const auto& view = *c.scene->world->sight;
    if (!pattern_ || !c.depth || (view.mask && !c.surface_image) || !(c.exposure > 0 || c.exposure_buffer) ||
        !view.battle || view.battle->refused.load()) return;
    const auto& shared = *shared_;
    auto& b = buffers_[c.slot];
    if (!fill(*static_cast<Data*>(b.mapped), c, view)) return;
    shared.dev->flush_buffer(b);
    const VkDescriptorSet sets[] = {c.frame_set, sets_[c.slot]};
    const VkDescriptorImageInfo images[] = {{nearest_, c.depth, kRead}, {nearest_, view.mask ? c.surface_image : c.depth, kRead}, {repeat_, pattern_, kRead}};
    const VkDescriptorBufferInfo buffers[] = {{b.buffer, 0, sizeof(Data)}, {c.exposure_buffer ? c.exposure_buffer : b.buffer, 0, sizeof(float)}};
    VkWriteDescriptorSet writes[5];
    for (uint32_t i = 0; i < 5; ++i)
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[1], i, 0, 1, i < 3 ? kImage : kBuffer,
                     i < 3 ? &images[i] : nullptr, i < 3 ? nullptr : &buffers[i - 3]};
    vkUpdateDescriptorSets(shared.dev->device(), 5, writes, 0, nullptr);
    const auto cb = c.cb;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0, 2, sets, 0, nullptr);
    vkCmdDraw(cb, 3, 1, 0, 0);
    c.stats.hidden_ground = true;
}

std::unique_ptr<Part> make_cover_part() { return std::make_unique<HiddenGround>(); }
}  // namespace nxrt::own
