// SPDX-License-Identifier: GPL-3.0-or-later
// The nearest water sheet, its filtered reflection and the preceding forward picture.
#include "own_water_history.h"
#include "nxrt/log.h"
#include "own_sky.h"
#include "own_water_view.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

namespace nxrt::own {
namespace {
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/water_keep.frag.inc"
#include "shaders/spv/water_reduce.frag.inc"
constexpr auto kSample = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
constexpr auto kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto kDraw = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr auto kFrom = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr auto kTo = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
constexpr auto kFrag = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr auto kBlit = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
constexpr auto kBlend = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
constexpr auto kStore = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
constexpr auto kGet = VK_ACCESS_2_TRANSFER_READ_BIT;
constexpr auto kPut = VK_ACCESS_2_TRANSFER_WRITE_BIT;

void level(VkCommandBuffer cb, VkImage image, uint32_t first, uint32_t count, VkImageLayout before, VkImageLayout after,
           VkPipelineStageFlags2 from, VkAccessFlags2 src, VkPipelineStageFlags2 to, VkAccessFlags2 dst) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.image = image;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first, count, 0, 1};
    b.oldLayout = before;
    b.newLayout = after;
    b.srcStageMask = from;
    b.srcAccessMask = src;
    b.dstStageMask = to;
    b.dstAccessMask = dst;
    VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    info.imageMemoryBarrierCount = 1;
    info.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &info);
}
void screen(VkCommandBuffer cb, VkExtent2D size, VkImageView color, VkImageView depth = VK_NULL_HANDLE, const VkRect2D* area = nullptr) {
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = color;
    a.imageLayout = kDraw;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingAttachmentInfo z = a;
    z.imageView = depth;
    z.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    if (depth) ri.pDepthAttachment = &z;
    ri.renderArea = area ? *area : VkRect2D{{0, 0}, size};
    vkCmdBeginRendering(cb, &ri);
    VkViewport v = {0, 0, float(size.width), float(size.height), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
}
}  // namespace

bool WaterHistory::init(const Shared& shared) {
    auto d = shared.dev->device();
    constexpr auto image = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    reduce_set_ = make_set_layout(d, {{0, image, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!reduce_set_ || !sets_.init(d, reduce_set_, {{image, 1}}, 4 * kSlots)) return false;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.maxLod = VK_LOD_CLAMP_NONE;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d, si);
    const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 2 * sizeof(float)};
    reduce_layout_ = make_pipeline_layout(d, {reduce_set_}, &push);
    if (!sampler_ || !reduce_layout_) return false;
    vertex_ = make_module(d, kFinalVert, sizeof kFinalVert);
    reduce_shader_ = make_module(d, kWaterReduceFrag, sizeof kWaterReduceFrag);
    keep_shader_ = make_module(d, kWaterKeepFrag, sizeof kWaterKeepFrag);
    return vertex_ && reduce_shader_ && keep_shader_;
}

bool WaterHistory::pipelines(const Shared& shared, VkPipelineLayout layout) {
    if (refused_) return false;
    if (reduce_ && capture_) return true;
    PipelineDesc pd;
    pd.vs = vertex_;
    pd.color = kSceneFormat;
    const auto ask = [&](VkPipeline& pipe) {
        if (pipe) return;
        bool later = false;
        pipe = make_pipeline(shared.dev->device(), pd, later);
        if (!later && !pipe) {
            NXLOG_W("own", "no pipeline for %s, using only cubes", pd.name);
            refused_ = true;
        }
    };
    pd.fs = reduce_shader_;
    pd.layout = reduce_layout_;
    pd.name = "water reflection levels";
    ask(reduce_);
    pd.fs = keep_shader_;
    pd.layout = layout;
    pd.depth = kDepthFormat;
    pd.depth_test = pd.depth_write = true;
    pd.compare = VK_COMPARE_OP_ALWAYS;
    pd.name = "forward scene for water";
    ask(capture_);
    return reduce_ && capture_;
}

void WaterHistory::Views::drop(VkDevice dev) {
    for (auto& v : mip) if (v) vkDestroyImageView(dev, std::exchange(v, VK_NULL_HANDLE), nullptr);
}

void WaterHistory::retire(const Shared& shared, uint64_t frame) {
    discard();
    for (auto* i : {&target_, &history_, &depth_, &forward_, &solid_}) shared.retired->push(*i, frame);
    if (views_.mip[0]) {
        views_.used = frame;
        retired_.push_back(views_);    // keep ownership until the list has room
        views_ = {};
    }
}

void WaterHistory::shutdown(gfx::Device& dev) {
    for (auto& b : settings_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    auto d = dev.device();
    views_.drop(d);
    for (auto& v : retired_) v.drop(d);
    retired_.clear();
    for (auto* i : {&target_, &history_, &depth_, &forward_, &solid_}) if (*i) dev.destroy_image(*i);
    drop(d, capture_);
    drop(d, reduce_);
    drop(d, vertex_);
    drop(d, reduce_shader_);
    drop(d, keep_shader_);
    refused_ = false;
    drop(d, reduce_layout_);
    sets_.shutdown(d);
    drop(d, reduce_set_);
    drop(d, sampler_);
    retry_ = 0;
    discard();
}

void WaterHistory::skip(const Shared& shared, const Context& c) {
    std::erase_if(retired_, [&](Views& v) {
        if (c.number - v.used <= kSlots) return false;
        v.drop(shared.dev->device());
        return true;
    });
    if (target_ && c.number - used_ > 600) retire(shared, c.number);
}

void WaterHistory::shortage(const Shared& shared, const Context& c) {
    if (!target_) return;
    failed_ = {target_.extent.width, target_.extent.height};
    retry_ = c.number + kPipelineRetry;
    retire(shared, c.number);
}

bool WaterHistory::images(const Shared& shared, const Context& c, VkExtent2D size) {
    if (target_ && target_.extent.width == size.width && target_.extent.height == size.height &&
        forward_.extent.width == c.extent.width && forward_.extent.height == c.extent.height) return true;
    const bool again = retry_ && failed_.width == size.width && failed_.height == size.height;
    if (again && c.number < retry_) return false;
    failed_ = size;
    // After a resize the old images can still be in flight. Give them time to retire before the longer wait.
    retry_ = c.number + (again ? kPipelineRetry : kSlots + 2);
    retire(shared, c.number);
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(shared.dev->physical(), kSceneFormat, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) return false;
    const auto make = [&](gfx::Image& image, VkExtent2D extent, VkFormat format, VkImageUsageFlags usage, const char* name, uint32_t levels = 1) {
        gfx::ImageDesc d;
        d.width = extent.width;
        d.height = extent.height;
        d.mip_levels = levels;
        d.format = format;
        d.usage = usage;
        d.name = name;
        return shared.dev->create_image(d, &image) == VK_SUCCESS;
    };
    constexpr auto color = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, depth = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, sample = VK_IMAGE_USAGE_SAMPLED_BIT;
    const uint32_t count = std::min(5u, static_cast<unsigned>(std::bit_width(std::max(size.width, size.height))));
    bool ok = make(target_, size, kSceneFormat, color | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, "own water rays") &&
              make(depth_, size, kDepthFormat, depth, "own nearest water") &&
              make(history_, size, kSceneFormat, color | sample | VK_IMAGE_USAGE_TRANSFER_DST_BIT, "own reflected light", count) &&
              make(forward_, c.extent, kSceneFormat, color | sample, "own forward scene for water") &&
              make(solid_, c.extent, kDepthFormat, depth | sample, "own solid depth for water");
    for (uint32_t i = 0; ok && i < count; ++i) {
        VkImageViewCreateInfo v = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        v.image = history_.image;
        v.viewType = VK_IMAGE_VIEW_TYPE_2D;
        v.format = kSceneFormat;
        v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1};
        ok = make_view(shared.dev->device(), v, &views_.mip[i]);
    }
    if (!ok) {
        views_.drop(shared.dev->device());
        for (auto* i : {&target_, &history_, &depth_, &forward_, &solid_}) if (*i) shared.dev->destroy_image(*i);
        return false;
    }
    retry_ = 0;
    return true;
}

bool WaterHistory::prepare(const Shared& shared, Context& c, const WaterReflection& w) {
    const auto area = c.area.extent;
    if (!area.width || !area.height || !w.enabled()) return false;
    const ViewRays rays = view_rays(*c.uniforms);
    if (!rays.ok || !(rays.depth_scale > 0)) return false;
    auto& buf = settings_[c.slot];
    if (!buf && shared.dev->create_buffer(sizeof(Parameters), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload,
                                         &buf, "own water ray settings") != VK_SUCCESS) return false;
    const VkExtent2D size = {water_dimension(area.width, w.resolution), water_dimension(area.height, w.resolution)};
    if (!buf.mapped || !images(shared, c, size)) return false;
    used_ = c.number;   // another part can still prevent the draw
    ready_ = ready_ && last_ + 1 == c.number && c.previous_camera && view_ && !c.scene->marks().any() &&
             view_ == c.scene->world->view_id && resolution_ == w.resolution;
    view_ = c.scene->world->view_id;
    resolution_ = w.resolution;
    c.water_follows = ready_;
    return true;
}

bool WaterHistory::begin(const Shared& shared, Context& c, const WaterReflection& w) {
    ready_ = ready_ && c.water_motion;
    if (!c.behind_depth || (!ready_ && !c.behind_color)) return false;
    const auto area = c.area.extent;
    const VkExtent2D size = {target_.extent.width, target_.extent.height};
    const ViewRays rays = view_rays(*c.uniforms);
    auto& buf = settings_[c.slot];
    c.stats.water_size = size;
    c.stats.water_history = ready_;
    Parameters p{};
    std::copy_n(rays.middle, 3, p.middle);
    p.right[3] = rays.depth_scale;
    p.up[3] = rays.depth_offset;
    const auto& u = *c.uniforms;
    p.size[0] = (area.width - 0.5f) * u.screen[2];
    p.size[1] = (area.height - 0.5f) * u.screen[3];
    p.size[2] = area.width * u.screen[2];
    p.size[3] = area.height * u.screen[3];
    // One ray pixel covers more of the scene at reduced resolution.
    p.shift[2] = size.width / p.size[2];
    p.shift[3] = size.height / p.size[3];
    p.shape[0] = w.length;
    p.shape[1] = w.bias;
    p.shape[2] = w.normal;
    p.shape[3] = w.power;
    p.history[0] = w.history;
    p.history[1] = w.speed;
    p.history[2] = w.intensity;
    p.history[3] = ready_ ? 1.0f : 0.0f;
    std::copy_n(jitter_, 2, p.shift);
    jitter_[0] = u.jitter[0] * 0.5f;
    jitter_[1] = u.jitter[1] * 0.5f * u.jitter[3];
    std::copy_n(rays.right, 3, p.right);
    std::copy_n(rays.up, 3, p.up);
    p.steps[0] = w.trace;
    p.steps[1] = w.refine;
    p.steps[2] = w.fill;
    p.steps[3] = w.unseen;
    p.search[0] = w.advanced;
    p.search[1] = w.jitter;
    std::memcpy(buf.mapped, &p, sizeof p);
    shared.dev->flush_buffer(buf);
    const auto cb = c.cb;
    level(cb, target_.image, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, kDraw, kBlit, kGet, kBlend, kStore);
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = target_.view;
    a.imageLayout = kDraw;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto write = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    image_barrier(cb, depth_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                  tests, write, tests, write | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = depth_.view;
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.pDepthAttachment = &depth;
    ri.layerCount = ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    ri.renderArea.extent = size;
    vkCmdBeginRendering(cb, &ri);
    const float height = static_cast<float>(size.height);
    VkViewport v = {0, u.jitter[3] < 0 ? height : 0, static_cast<float>(size.width) / p.size[2], height * u.jitter[3], 0, 1};
    vkCmdSetViewport(cb, 0, 1, &v);
    vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
    return true;
}

void WaterHistory::finish(const Shared& shared, const Context& c) {
    const auto cb = c.cb;
    vkCmdEndRendering(cb);
    level(cb, target_.image, 0, 1, kDraw, kFrom, kBlend, kStore, kBlit, kGet);
    const auto image = history_.image;
    level(cb, image, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, kTo, kFrag | kBlit, kSample | kPut, kBlit, kPut);
    VkImageCopy copy = {};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = history_.extent;
    vkCmdCopyImage(cb, target_.image, kFrom, image, kTo, 1, &copy);
    level(cb, image, 0, 1, kTo, kRead, kBlit, kPut, kFrag, kSample);
    if (levels() > 1) {
        level(cb, image, 1, levels() - 1, VK_IMAGE_LAYOUT_UNDEFINED, kDraw, kFrag | kBlend, kSample | kStore, kBlend, kStore);
        drawn_on_again(cb);
    }
    VkExtent2D size = {copy.extent.width, copy.extent.height};
    for (uint32_t i = 1; i < levels(); ++i) {
        size = {std::max(1u, size.width / 2), std::max(1u, size.height / 2)};
        const float step[2] = {1.0f / size.width, 1.0f / size.height};
        const auto set = sets_[4 * c.slot + i - 1];
        const VkDescriptorImageInfo src = {sampler_, views_.mip[i - 1], kRead};
        const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src};
        vkUpdateDescriptorSets(shared.dev->device(), 1, &write, 0, nullptr);
        screen(cb, size, views_.mip[i]);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reduce_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, reduce_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cb, reduce_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof step, step);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRendering(cb);
        level(cb, image, i, 1, kDraw, kRead, kBlend, kStore, kFrag, kSample);
    }
    discard();   // Only a completed forward picture can supply the next frame.
}

void WaterHistory::capture(const Context& c, VkPipelineLayout layout, VkDescriptorSet set) {
    constexpr auto depth = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto write = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    auto cb = c.cb;
    image_barrier(cb, forward_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kDraw, kFrag | kBlend, kSample | kStore, kBlend, kStore);
    image_barrier(cb, solid_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, depth, kFrag | tests, kSample | write, tests, write);
    drawn_on_again(cb);
    screen(cb, c.extent, forward_.view, solid_.view, &c.area);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, capture_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 3, 1, &set, 0, nullptr);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    image_barrier(cb, forward_.image, VK_IMAGE_ASPECT_COLOR_BIT, kDraw, kRead, kBlend, kStore, kFrag, kSample);
    image_barrier(cb, solid_.image, VK_IMAGE_ASPECT_DEPTH_BIT, depth, kRead, tests, write, kFrag, kSample);
    last_ = c.number;
    ready_ = true;
}
}  // namespace nxrt::own
