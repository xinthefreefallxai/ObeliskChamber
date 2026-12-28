// SPDX-License-Identifier: GPL-3.0-or-later
// The picture of the effects that come after the focus blur (own_overlay.h).
#include "own_overlay.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "nxrt/log.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/overlay_depth.frag.inc"
#include "shaders/spv/overlay_lay.frag.inc"

constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kColor = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kDepth = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, kDraws = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                kTests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags2 kColorUse = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                         kDepthUse = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr float kHeight = 0.7f;           // of the finished picture's, as in the game. The softness it gives is a part of the look
constexpr uint64_t kFreeAfter = 600;      // frames
}  // namespace

bool Overlay::init(const Shared& shared) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT;
    set_layout_ = make_set_layout(d, {{0, kImage, 1, kFs, nullptr}, {1, kImage, 1, kFs, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kImage, 2}}, 2 * kSlots)) return false;
    const VkPushConstantRange push = {kFs, 0, 8 * sizeof(float)};
    layout_ = make_pipeline_layout(d, {set_layout_}, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    if (!layout_ || !sampler_) return false;
    VkShaderModule vs = make_module(d, kFinalVert, sizeof kFinalVert), depth = make_module(d, kOverlayDepthFrag, sizeof kOverlayDepthFrag),
                   lay = make_module(d, kOverlayLayFrag, sizeof kOverlayLayFrag);
    if (vs && depth && lay) {
        const VkPipelineColorBlendAttachmentState nothing = {};
        PipelineDesc pd;
        pd.name = "late effects, laid over";
        pd.layout = layout_;
        pd.vs = vs;
        pd.fs = lay;
        pd.color = kSceneFormat;
        lay_pipe_ = make_pipeline(d, pd);
        pd.name = "late effects, depth";
        pd.fs = depth;
        pd.depth = kDepthFormat;
        pd.depth_test = pd.depth_write = true;
        pd.compare = VK_COMPARE_OP_ALWAYS;
        pd.blend = &nothing;
        depth_pipe_ = make_pipeline(d, pd);
    }
    for (VkShaderModule* m : {&vs, &depth, &lay}) drop(d, *m);
    return lay_pipe_ && depth_pipe_;
}

void Overlay::shutdown() {
    if (!shared_) return;
    const VkDevice d = shared_->dev->device();
    drop(d, depth_pipe_);
    drop(d, lay_pipe_);
    drop(d, layout_);
    drop(d, sampler_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (gfx::Image* i : {&small_, &small_depth_, &out_}) {
        if (*i) shared_->dev->destroy_image(*i);
        *i = {};
    }
    none_ = {};
    shared_ = nullptr;
}

void Overlay::idle(uint64_t frame) {
    if (!shared_ || !out_ || frame - used_ < kFreeAfter) return;
    for (gfx::Image* i : {&small_, &small_depth_, &out_}) shared_->retired->push(*i, frame);
}

bool Overlay::image(gfx::Image& i, VkExtent2D size, VkFormat format, VkImageUsageFlags usage, const char* name, uint64_t frame) {
    if (i && i.extent.width == size.width && i.extent.height == size.height) return true;
    shared_->retired->push(i, frame);
    gfx::ImageDesc id;
    id.width = size.width;
    id.height = size.height;
    id.format = format;
    id.usage = usage;
    id.name = name;
    std::string why;
    if (shared_->dev->create_image(id, &i, &why) == VK_SUCCESS) return true;
    NXLOG_E("own", "%s, %ux%u: %s", name, size.width, size.height, why.c_str());
    i = {};
    return false;
}

void Overlay::full_screen(VkCommandBuffer cb, VkPipeline pipe, VkDescriptorSet set, VkImageView first, VkImageView second, const float (&push)[8]) {
    const VkDescriptorImageInfo images[2] = {{sampler_, first, kRead}, {sampler_, second, kRead}};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[0], nullptr, nullptr},
                               w2 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[1], nullptr, nullptr},
                               both[2] = {w, w2};
    vkUpdateDescriptorSets(shared_->dev->device(), 2, both, 0, nullptr);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, push);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

bool Overlay::begin(const Context& f, VkImageView depth, VkImageView seen, const float (&shake)[2], Context& to) {
    if (!f.area.extent.width || !f.area.extent.height || none_.waits(f.number, f.extent)) return false;
    VkExtent2D size;
    size.height = std::max((static_cast<uint32_t>(kHeight * static_cast<float>(f.extent.height)) + 1) & ~1u, 2u);
    size.width = std::max(static_cast<uint32_t>(static_cast<uint64_t>(size.height) * f.extent.width / f.extent.height), 2u);
    if (!image(small_, size, kSceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "own late effects", f.number) ||
        !image(small_depth_, size, kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, "own late effects' depth", f.number) ||
        !image(out_, f.extent, kSceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "own picture with late effects", f.number)) {
        for (gfx::Image* i : {&small_, &small_depth_, &out_}) shared_->retired->push(*i, f.number);   // one without the others is of no use
        return none_.note(false, f.number, f.extent);
    }
    none_ = {};
    used_ = f.number;
    part_ = {std::max(static_cast<uint32_t>(static_cast<uint64_t>(size.width) * f.area.extent.width / f.extent.width), 1u), size.height};
    image_barrier(f.cb, small_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kColor, kReaders, 0, kDraws, kColorUse);
    image_barrier(f.cb, small_depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kDepth, kTests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, kTests, kDepthUse);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = small_.view;
    ca.imageLayout = kColor;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = {{0, 0, 0, 1}};
    da.imageView = small_depth_.view;
    da.imageLayout = kDepth;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = size;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    ri.pDepthAttachment = &da;
    vkCmdBeginRendering(f.cb, &ri);
    const float w = static_cast<float>(size.width), h = static_cast<float>(size.height);
    to = f;
    to.extent = size;
    to.area = {{0, 0}, part_};
    to.to_scene[0] = 1 / w;
    to.to_scene[1] = 1 / h;
    to.to_scene[2] = shake[0];
    to.to_scene[3] = shake[1];
    to.depth = seen ? seen : depth;
    to.depth_layout = kRead;
    to.depth_writes = true;
    const VkViewport all = {0, 0, w, h, 0, 1};
    vkCmdSetViewport(f.cb, 0, 1, &all);
    vkCmdSetScissor(f.cb, 0, 1, &to.area);
    const float push[8] = {to.to_scene[0], to.to_scene[1], shake[0], shake[1], static_cast<float>(part_.width) / w, 1};
    full_screen(f.cb, depth_pipe_, sets_[2 * f.slot], depth, depth, push);
    // The camera that the parts draw with is the scene's. Moving the picture back takes its shake out.
    const float down = f.viewport.height < 0 ? h : 0;
    to.viewport = {-shake[0] * w, down - shake[1] * h, w, down > 0 ? -h : h, 0, 1};
    return true;
}

const gfx::Image* Overlay::end(const Context& f) {
    vkCmdEndRendering(f.cb);
    image_barrier(f.cb, small_.image, VK_IMAGE_ASPECT_COLOR_BIT, kColor, kRead, kDraws, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return &small_;
}

VkImageView Overlay::lay(const Context& f, const gfx::Image& late, VkImageView picture) {
    image_barrier(f.cb, out_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kColor, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, kDraws, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = out_.view;
    ca.imageLayout = kColor;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = f.area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(f.cb, &ri);
    const float w = static_cast<float>(f.extent.width), h = static_cast<float>(f.extent.height), sw = static_cast<float>(late.extent.width), sh = static_cast<float>(late.extent.height);
    const VkViewport all = {0, 0, w, h, 0, 1};
    vkCmdSetViewport(f.cb, 0, 1, &all);
    vkCmdSetScissor(f.cb, 0, 1, &f.area);
    const float push[8] = {1 / w, 1 / h, 0, 0, (static_cast<float>(f.area.extent.width) - 0.5f) / w, (static_cast<float>(f.area.extent.height) - 0.5f) / h,
                           (static_cast<float>(part_.width) - 0.5f) / sw, (static_cast<float>(part_.height) - 0.5f) / sh};
    full_screen(f.cb, lay_pipe_, sets_[2 * f.slot + 1], late.view, picture, push);
    vkCmdEndRendering(f.cb);
    image_barrier(f.cb, out_.image, VK_IMAGE_ASPECT_COLOR_BIT, kColor, kRead, kDraws, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return out_.view;
}

}  // namespace nxrt::own
