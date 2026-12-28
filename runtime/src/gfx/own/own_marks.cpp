// SPDX-License-Identifier: GPL-3.0-or-later
// Our scene as a target for the game's markers (own_marks.h).
#include "own_marks.h"

#include <cstring>
#include <vector>

namespace nxrt::own {
namespace {
#include "shaders/spv/marks_off.frag.inc"
#include "shaders/spv/marks_on.frag.inc"
#include "shaders/spv/marks_people.frag.inc"
#include "shaders/spv/place.vert.inc"

constexpr uint32_t kPictures = 4;        // bindings 1 to 4: people, the scene, the marks, what was there before them
constexpr VkPipelineStageFlags2 kAll = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, kColor = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                kDepth = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags2 kColorUse = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                         kDepthUse = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr VkImageLayout kColorLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kDepthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
}  // namespace

bool no_small_marks_for_test = false;

VkFormat marks_format(VkPhysicalDevice card) {
    VkFormatProperties fp = {};
    vkGetPhysicalDeviceFormatProperties(card, kMarksFormat, &fp);
    constexpr VkFormatFeatureFlags kNeeds = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    return (fp.optimalTilingFeatures & kNeeds) == kNeeds && !no_small_marks_for_test ? kMarksFormat : kSceneFormat;
}

bool Marks::init(gfx::Device& dev, uint32_t slots) {
    dev_ = &dev;
    const VkDevice d = dev.device();
    std::vector<VkDescriptorSetLayoutBinding> b = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
    for (uint32_t i = 0; i < kPictures; ++i) b.push_back({1 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    set_layout_ = make_set_layout(d, b);
    if (!set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kPictures}}, slots)) return false;
    const VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    if (!(nearest_ = make_sampler(d, si))) return false;
    const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float[2])};   // the exposure, or the scale of marks_people.frag
    layout_ = make_pipeline_layout(d, {set_layout_}, &push);
    if (!layout_ || dev.create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &known_, "own exposure not measured") != VK_SUCCESS || !known_.mapped) return false;
    std::memset(known_.mapped, 0, 16);
    dev.flush_buffer(known_);
    PipelineDesc pd;
    pd.name = "marks of the game";
    pd.layout = layout_;
    pd.vs = make_module(d, kPlaceVert, sizeof kPlaceVert);
    pd.fs = make_module(d, kMarksOnFrag, sizeof kMarksOnFrag);
    pd.color = marks_format(dev.physical());
    pd.twice = true;
    bool ok = pd.vs && pd.fs && (on_ = make_pipeline(d, pd)) != VK_NULL_HANDLE;
    drop(d, pd.fs);
    pd.fs = ok ? make_module(d, kMarksOffFrag, sizeof kMarksOffFrag) : VK_NULL_HANDLE;
    VkPipelineColorBlendAttachmentState light = {};      // the scene's alpha stays
    light.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    pd.color = kSceneFormat;
    pd.twice = false;
    pd.blend = &light;
    ok = pd.fs && (off_ = make_pipeline(d, pd)) != VK_NULL_HANDLE;
    drop(d, pd.fs);
    pd.fs = ok ? make_module(d, kMarksPeopleFrag, sizeof kMarksPeopleFrag) : VK_NULL_HANDLE;
    pd.blend = nullptr;
    pd.color = kPeople;
    ok = pd.fs && (people_ = make_pipeline(d, pd)) != VK_NULL_HANDLE;
    drop(d, pd.vs);
    drop(d, pd.fs);
    return ok;
}

void Marks::shutdown() {
    if (!dev_) return;
    const VkDevice d = dev_->device();
    for (VkPipeline* p : {&on_, &off_, &people_}) drop(d, *p);
    drop(d, nearest_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    if (known_) dev_->destroy_buffer(known_);
    known_ = {};
    dev_ = nullptr;
}

void Marks::draw(VkCommandBuffer cb, uint32_t slot, const Between& scene, VkPipeline pipe, std::initializer_list<const gfx::Image*> to, VkAttachmentLoadOp load) {
    VkRenderingAttachmentInfo ca[2] = {};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    for (const gfx::Image* i : to) {
        VkRenderingAttachmentInfo& a = ca[ri.colorAttachmentCount++];
        a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        a.imageView = i->view;
        a.imageLayout = kColorLayout;
        a.loadOp = load;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    ri.renderArea = scene.area;
    ri.layerCount = 1;
    ri.pColorAttachments = ca;
    vkCmdBeginRendering(cb, &ri);
    const VkViewport whole = {0, 0, static_cast<float>(scene.color->extent.width), static_cast<float>(scene.color->extent.height), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &whole);
    vkCmdSetScissor(cb, 0, 1, &scene.area);
    const VkDescriptorSet set = sets_[slot];
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof scene.exposure, &scene.exposure);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

void Marks::on(VkCommandBuffer cb, uint32_t slot, const Between& scene) {
    for (const gfx::Image* i : {scene.marks, scene.before_marks})
        image_barrier(cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kColorLayout, kColor | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kColorUse, kColor, kColorUse);
    draw(cb, slot, scene, on_, {scene.marks, scene.before_marks}, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    image_barrier(cb, scene.marks->image, VK_IMAGE_ASPECT_COLOR_BIT, kColorLayout, kColorLayout, kColor, kColorUse, kColor, kColorUse);
    image_barrier(cb, scene.depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, Between::kLayout, kDepthLayout, kAll, VK_ACCESS_2_MEMORY_WRITE_BIT, kDepth, kDepthUse);
    for (const gfx::Image* i : {scene.motion, scene.numbers})
        if (i) image_barrier(cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, Between::kLayout, kColorLayout, kAll, VK_ACCESS_2_MEMORY_WRITE_BIT, kColor, kColorUse);
}

void Marks::off(VkCommandBuffer cb, uint32_t slot, const Between& scene) {
    for (const gfx::Image* i : {scene.marks, scene.before_marks})
        image_barrier(cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, kColorLayout, Between::kLayout, kColor, kColorUse, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    image_barrier(cb, scene.color->image, VK_IMAGE_ASPECT_COLOR_BIT, Between::kLayout, kColorLayout, kAll, VK_ACCESS_2_MEMORY_WRITE_BIT, kColor, kColorUse);
    draw(cb, slot, scene, off_, {scene.color}, VK_ATTACHMENT_LOAD_OP_LOAD);
    image_barrier(cb, scene.color->image, VK_IMAGE_ASPECT_COLOR_BIT, kColorLayout, Between::kLayout, kColor, kColorUse, kAll, VK_ACCESS_2_MEMORY_READ_BIT);
    image_barrier(cb, scene.depth->image, VK_IMAGE_ASPECT_DEPTH_BIT, kDepthLayout, Between::kLayout, kDepth, kDepthUse, kAll, VK_ACCESS_2_MEMORY_READ_BIT);
    for (const gfx::Image* i : {scene.motion, scene.numbers})
        if (i) image_barrier(cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, kColorLayout, Between::kLayout, kColor, kColorUse, kAll, VK_ACCESS_2_MEMORY_READ_BIT);
}

void Marks::use(uint32_t slot, const Between& scene) {
    const VkDescriptorBufferInfo info = {scene.exposure_buffer ? scene.exposure_buffer : known_.buffer, 0, 16};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sets_[slot];
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &info;
    vkUpdateDescriptorSets(dev_->device(), 1, &w, 0, nullptr);
    const gfx::Image* const pictures[kPictures] = {scene.people, scene.color, scene.marks, scene.before_marks};
    for (uint32_t i = 0; i < kPictures; ++i) {
        if (!pictures[i]) continue;
        const VkDescriptorImageInfo image = {nearest_, pictures[i]->view, Between::kLayout};
        w.dstBinding = 1 + i;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pBufferInfo = nullptr;
        w.pImageInfo = &image;
        vkUpdateDescriptorSets(dev_->device(), 1, &w, 0, nullptr);
    }
}

void Marks::people(VkCommandBuffer cb, uint32_t slot, const Between& scene, VkImageView to, VkExtent2D extent) {
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = to;
    ca.imageLayout = kColorLayout;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = extent;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    const VkViewport whole = {0, 0, static_cast<float>(extent.width), static_cast<float>(extent.height), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &whole);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    const VkDescriptorSet set = sets_[slot];
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set, 0, nullptr);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, people_);
    const float scale[2] = {static_cast<float>(scene.color->extent.width) / whole.width, static_cast<float>(scene.color->extent.height) / whole.height};
    vkCmdPushConstants(cb, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof scale, scale);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

}  // namespace nxrt::own
