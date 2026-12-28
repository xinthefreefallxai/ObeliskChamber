// SPDX-License-Identifier: GPL-3.0-or-later
#include "own_spots.h"

#include <algorithm>

#include "nxrt/log.h"
#include "own_textures.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/spots.vert.inc"
#include "shaders/spv/spots.frag.inc"
struct Box {
    float world[12], box[12], uv[4];
    uint32_t picture;
    float strength;
    uint32_t mirrored, padding;
};
static_assert(sizeof(Box) == 128);
struct Target {
    float dx[4], dy[4], origin[4], size[2];
};
constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr auto kTexture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
constexpr auto kBoxes = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}  // namespace

bool Spots::init(const Shared& shared, VkFormat target) {
    if (!shared.textures || !shared.textures->indexed()) return false;
    shared_ = &shared;
    const auto d = shared.dev->device();
    inputs_ = make_set_layout(d, {{0, kTexture, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, {1, kBoxes, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT}});
    if (!inputs_ || !sets_.init(d, inputs_, {{kTexture, 1}, {kBoxes, 1}}, kSlots)) return false;
    const VkPushConstantRange pc = {kStages, 0, sizeof(Target)};
    layout_ = make_pipeline_layout(d, {shared.frame_layout, shared.textures->layout(), inputs_}, &pc);
    if (!layout_) return false;
    const VkPipelineColorBlendAttachmentState darker = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX,
                                                        VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX, VK_COLOR_COMPONENT_R_BIT};
    PipelineDesc p;
    p.name = "dark spots on the ground";
    p.color = target;
    p.cull = VK_CULL_MODE_FRONT_BIT;
    p.front = VK_FRONT_FACE_CLOCKWISE;
    p.blend = &darker;
    p.layout = layout_;
    p.vs = make_module(d, kSpotsVert, sizeof kSpotsVert);
    p.fs = make_module(d, kSpotsFrag, sizeof kSpotsFrag);
    if (p.vs && p.fs) pipeline_ = make_pipeline(d, p);
    drop(d, p.vs);
    drop(d, p.fs);
    return pipeline_ != VK_NULL_HANDLE;
}

void Spots::shutdown() {
    if (!shared_) return;
    auto& dev = *shared_->dev;
    const auto d = dev.device();
    drop(d, pipeline_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, inputs_);
    for (auto& b : rows_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    shared_ = nullptr;
    count_ = 0;
}

bool Spots::prepare(Context& c) {
    count_ = 0;
    if (!pipeline_ || !c.scene || !c.scene->world || c.scene->world->spots.empty()) return false;
    const auto& shared = *shared_;
    const auto& list = c.scene->world->spots;
    auto& b = rows_[c.slot];
    const auto bytes = list.size() * sizeof(Box);
    if (!b || b.size < bytes) {
        gfx::Buffer next;
        shared.retired->room();
        // A turn of the camera can make several more boxes visible in the same room.
        const auto capacity = std::max<size_t>(64 * sizeof(Box), bytes * 2);
        if (shared.dev->create_buffer(capacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &next, "own ground spots") != VK_SUCCESS) {
            if (++misses_ == 1 || misses_ % 300 == 0) NXLOG_W("own", "no room for %zu ground spots", list.size());
            return false;
        }
        shared.retired->push(b, c.number);
        b = next;
    }
    if (!b.mapped) return false;
    uint32_t missing = 0;
    for (const auto& item : list) {
        if (!(item.strength > 0)) continue;
        const uint32_t picture = shared.textures->texture(c, item.picture);
        if (!picture) { ++missing; continue; }
        auto& row = static_cast<Box*>(b.mapped)[count_++];
        std::copy_n(item.to_world, 12, row.world);
        std::copy_n(item.to_box, 12, row.box);
        std::copy_n(item.uv, 4, row.uv);
        row.picture = picture;
        row.strength = item.strength;
        row.mirrored = item.mirrored;
        row.padding = 0;
    }
    if (missing && (++misses_ == 1 || misses_ % 300 == 0))
        NXLOG_W("own", "%u ground spots left out for missing textures", missing);
    if (count_) shared.dev->flush_buffer(b);
    return count_ != 0;
}

bool Spots::draw(const Context& c, VkExtent2D size, VkImageView depth, VkSampler nearest,
                 const float* dx, const float* dy, const float* origin) {
    if (!count_) return false;
    const VkDescriptorSet sets[] = {c.frame_set, shared_->textures->set(c), sets_[c.slot]};
    const VkDescriptorImageInfo image = {nearest, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo rows = {rows_[c.slot].buffer, 0, count_ * sizeof(Box)};
    const VkWriteDescriptorSet writes[] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 0, 0, 1, kTexture, &image},
                                          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[2], 1, 0, 1, kBoxes, nullptr, &rows}};
    vkUpdateDescriptorSets(shared_->dev->device(), 2, writes, 0, nullptr);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 3, sets, 0, nullptr);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    Target target;
    std::copy_n(dx, 4, target.dx);
    std::copy_n(dy, 4, target.dy);
    std::copy_n(origin, 4, target.origin);
    target.size[0] = static_cast<float>(size.width);
    target.size[1] = static_cast<float>(size.height);
    vkCmdPushConstants(c.cb, layout_, kStages, 0, sizeof target, &target);
    vkCmdDraw(c.cb, 36, count_, 0, 0);
    return true;
}
}  // namespace nxrt::own
