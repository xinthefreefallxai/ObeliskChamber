// SPDX-License-Identifier: GPL-3.0-or-later
// Our picture into the game's image (own_place.h).
#include "own_place.h"

#include "nxrt/log.h"
#include "own_orders.h"
#include "own_pipelines.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/place.frag.inc"
#include "shaders/spv/place.vert.inc"

struct Push {
    float gain;
    uint32_t encoded, bt2020, linear, wide;
};

// The target keeps what is written as it is, and the present takes that for sRGB. Every other format gets linear values: a float one keeps
// them, an sRGB one encodes them itself.
bool keeps_encoded(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return true;
        default: return false;
    }
}
}  // namespace

bool Place::holds_highlights(VkFormat f) {
    return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT;
}

bool Place::init(VkDevice d, uint32_t slots) {
    d_ = d;
    set_layout_ = make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}}, slots)) return false;
    const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    layout_ = make_pipeline_layout(d, {set_layout_}, &push);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    return layout_ && sampler_;
}

void Place::shutdown() {
    if (!d_) return;
    for (Made& made : pipelines_) drop(d_, made.pipeline);
    pipelines_.clear();
    again_ = 0;
    no_memory_ = false;
    drop(d_, layout_);
    drop(d_, sampler_);
    sets_.shutdown(d_);
    drop(d_, set_layout_);
    d_ = VK_NULL_HANDLE;
}

void Place::ahead() {
    const OrderAhead all;
    for (const VkFormat f : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT}) (void)pipeline(f);
}

VkPipeline Place::pipeline(VkFormat format) {
    if (again_ && !--again_) std::erase_if(pipelines_, [](const Made& made) { return made.no_memory; });
    for (const Made& made : pipelines_)
        if (made.format == format) {
            no_memory_ = made.no_memory;
            return made.pipeline;
        }
    no_memory_ = false;
    bool later = false;
    (void)short_here();
    const VkPipeline p = order(d_, "place " + std::to_string(format), [d = d_, layout = layout_, format] {
        PipelineDesc pd;
        pd.name = "our picture under the menus";
        pd.layout = layout;
        pd.vs = make_module(d, kPlaceVert, sizeof kPlaceVert);
        pd.fs = make_module(d, kPlaceFrag, sizeof kPlaceFrag);
        pd.color = format;
        const VkPipeline made = pd.vs && pd.fs ? make_pipeline(d, pd) : VK_NULL_HANDLE;
        drop(d, pd.vs);
        drop(d, pd.fs);
        return made;
    }, later);
    if (later) return p;
    if (!p) NXLOG_E("own", "no pipeline to put our picture into VkFormat %d", static_cast<int>(format));
    no_memory_ = !p && short_here();
    if (no_memory_) again_ = kPipelineRetry;   // not for good
    pipelines_.push_back({format, p, no_memory_});
    return p;
}

bool Place::record(VkCommandBuffer cb, uint32_t slot, VkImageView picture, const Target& target, bool same) {
    if (!d_ || !picture || !target.view || !target.width || target.width > target.extent.width) return false;
    const VkPipeline p = pipeline(target.format);
    if (!p) return false;
    const VkDescriptorImageInfo info = {sampler_, picture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorSet set = sets_[slot];
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &info;
    if (!same) vkUpdateDescriptorSets(d_, 1, &w, 0, nullptr);

    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = target.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = target.width == target.extent.width ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = target.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    const VkViewport whole = {0, 0, static_cast<float>(target.extent.width), static_cast<float>(target.extent.height), 0, 1};
    const VkRect2D part = {{0, 0}, {target.width, target.extent.height}};
    vkCmdSetViewport(cb, 0, 1, &whole);
    vkCmdSetScissor(cb, 0, 1, &part);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    const Push push = {target.gain, keeps_encoded(target.format), target.bt2020, target.linear, target.wide};
    vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    return true;
}

bool Place::clear(VkCommandBuffer cb, const Target& target) {
    if (!target.view) return false;
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = target.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ca.clearValue.color = {{0, 0, 0, 1}};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = target.extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    vkCmdEndRendering(cb);
    return true;
}

}  // namespace nxrt::own
