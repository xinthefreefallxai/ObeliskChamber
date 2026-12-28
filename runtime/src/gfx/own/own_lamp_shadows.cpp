// SPDX-License-Identifier: GPL-3.0-or-later
#include "own_lamp_shadows.h"

#include <bit>
#include <cstring>
#include <utility>

#include "nxrt/log.h"
#include "own_textures.h"

namespace nxrt::own {
namespace {
constexpr auto kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kWrite = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
constexpr auto kTests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr auto kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr auto kDepthAccess = kDepthWrite | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

// LampShadows in lamp_shadow.glsl.
struct Uniforms {
    uint32_t none[4];
    float softness[4];
    uint32_t count, unused[3];
    uint8_t numbers[kMaxLocalLights];
    struct View { float cone[4], maps[4]; } views[kMaxLampShadows];
};
}  // namespace

bool LampShadows::Maps::create(uint32_t count) {
    gfx::ImageDesc desc;
    desc.name = "own lamps' shadows";
    desc.format = kLampFormat;
    desc.width = desc.height = kLampEdge;
    desc.array_layers = count;
    desc.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (dev.create_image(desc, &image) != VK_SUCCESS) return false;
    layers.assign(count, VK_NULL_HANDLE);
    VkImageViewCreateInfo v = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = image.image;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    v.format = kLampFormat;
    for (uint32_t i = 0; i < count; ++i) {
        v.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, i, 1};
        if (!make_view(dev.device(), v, &layers[i])) return false;
    }
    return true;
}

LampShadows::Maps::~Maps() {
    for (VkImageView v : layers)
        if (v) vkDestroyImageView(dev.device(), v, nullptr);
    if (image) dev.destroy_image(image);
}

bool LampShadows::init(const Shared& shared) {
    static_assert(sizeof(Uniforms) == kBytes);
    shared_ = &shared;
    gfx::Device& dev = *shared.dev;
    VkFormatProperties p{};
    vkGetPhysicalDeviceFormatProperties(dev.physical(), kLampFormat, &p);
    const bool blends = p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (!blends) NXLOG_I("own", "this card does not blend 16-bit depths: shadows from lamps have harder edges");
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.minFilter = si.magFilter = blends ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(dev.device(), si);
    // Two layers, so that its view is one of an array.
    gfx::ImageDesc nothing;
    nothing.name = "own, no lamp's shadow";
    nothing.format = kLampFormat;
    nothing.array_layers = 2;
    nothing.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!sampler_ || dev.create_image(nothing, &nothing_) != VK_SUCCESS) return false;
    const auto buffer = [&](gfx::Buffer& b) {
        return dev.create_buffer(kBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own lamps' shadows") == VK_SUCCESS && b.mapped;
    };
    for (auto& b : slots_)
        if (!buffer(b)) return false;
    if (!buffer(zero_)) return false;
    std::memset(zero_.mapped, 0, kBytes);
    dev.flush_buffer(zero_);
    return true;
}

void LampShadows::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    for (auto& h : held_) h.reset();
    maps_.reset();
    if (nothing_) dev.destroy_image(nothing_);
    nothing_ = {};
    drop(dev.device(), sampler_);
    for (auto* b : {&zero_, &slots_[0], &slots_[1], &slots_[2], &slots_[3]}) {
        if (*b) dev.destroy_buffer(*b);
        *b = {};
    }
    static_assert(kSlots == 4);
    ready_ = active_ = short_ = false;
    retry_at_ = 0;
    shared_ = nullptr;
}

void LampShadows::prepare(Context& c, const Light& light, const uint16_t* order, uint32_t count) {
    const VkCommandBuffer cb = c.cb;
    const auto layout = [&](const gfx::Image& i, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 writes, VkPipelineStageFlags2 dst, VkAccessFlags2 access) {
        image_barrier(cb, i.image, VK_IMAGE_ASPECT_DEPTH_BIT, from, to, src, writes, dst, access, i.array_layers);
    };
    if (!ready_) {
        layout(nothing_, VK_IMAGE_LAYOUT_UNDEFINED, kRead, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        ready_ = true;
    }
    held_[c.slot].reset();                                    // its earlier commands have finished
    active_ = false;
    reach_.clear();
    if (maps_ && c.number - used_ > 600) maps_.reset();       // the slots that still read them hold them
    if (c.number % 300 == 0 && views_) {
        NXLOG_I("own", "shadows from lamps since last report: %u views, %u lamps, %u sides, %u draws, %u lamps with somebody all around them", views_, lamps_, sides_, draws_, everywhere_);
        views_ = lamps_ = sides_ = draws_ = everywhere_ = 0;
    }
    c.warm_lamps = shared_->surfaces && shared_->textures->indexed() && orders_on() &&
                   std::ranges::any_of(light.local, [](const LocalLight& l) { return l.kind == LocalKind::Point || l.kind == LocalKind::Spot; });
    const Characters* people = c.scene->characters.get();
    if (!people || people->lamps.empty() || !shared_->surfaces || !shared_->textures->indexed() || (!maps_ && c.number < retry_at_)) return;

    struct Seen {
        uint32_t lamp, first, maps, sides = 0;
        float rows[6][12];
        LampCone cone;
    };
    std::array<Seen, kMaxLampShadows> seen;
    Uniforms u = {};
    uint32_t used = 0, maps = 0;
    const float angle = lamp_filter_angle(people->lamp_filter);
    for (uint32_t i = 0; i < std::min<size_t>(people->lamps.size(), kMaxLampShadows); ++i) {
        const LampShadow& lamp = people->lamps[i];
        uint32_t number = 0;
        while (number < count) {
            if (is_lamp(light.local[order[number]], lamp) && !u.numbers[number]) break;
            ++number;
        }
        if (number == count) {                                // it lights nothing in this view
            if (!told_ && lamp_lost(light.local, lamp)) {
                told_ = true;
                NXLOG_W("own", "a %s that throws shadows is not among the %zu lamps read: its shadow is missing (at %.2f %.2f %.2f, reach %.2f; said once)",
                        lamp.spot ? "spot" : "point lamp", light.local.size(), lamp.position[0], lamp.position[1], lamp.position[2], lamp.reach);
            }
            continue;
        }
        const LocalLight& l = light.local[order[number]];
        std::vector<WorldBox> boxes;
        for (const auto& part : c.parts) part->lamp_casters(c, i, boxes);
        if (boxes.empty()) continue;
        std::vector<bool> seen_boxes(boxes.size());           // those that one of the kept sides has in its picture
        Seen& s = seen[used];
        s.lamp = i;
        s.first = maps;
        s.maps = lamp.spot ? 1 : 6;
        s.sides = 0;
        for (uint32_t k = 0; k < s.maps; ++k) {
            if (lamp.spot) lamp_ahead(l.box, s.rows[k]);
            else lamp_side(lamp.position, k, s.rows[k]);
            if (!lamp.spot && !lamp_side_in_view(lamp.position, lamp.reach, k, angle, c.uniforms->clip)) continue;
            for (size_t b = 0; b < boxes.size(); ++b) {
                if (boxes[b].any() && !lamp_sees(s.rows[k], boxes[b])) continue;
                s.sides |= 1u << k;
                seen_boxes[b] = true;
            }
        }
        if (!s.sides) continue;
        size_t left = 0;                                      // nobody in the picture has a shadow from the others
        for (size_t b = 0; b < boxes.size(); ++b)
            if (seen_boxes[b]) boxes[left++] = boxes[b];
        boxes.resize(left);
        s.cone.set(lamp, boxes, angle);
        auto& view = u.views[used];
        std::copy_n(s.cone.axis, 3, view.cone);
        view.cone[3] = s.cone.cosine;
        view.maps[0] = std::max(0.0f, s.cone.free / lamp.reach - 1e-4f);
        view.maps[1] = static_cast<float>(maps);
        u.numbers[number] = static_cast<uint8_t>(++used);
        maps += s.maps;
    }
    if (!used) return;
    if (!maps_ || maps_->image.array_layers < maps) {
        auto fresh = c.number < retry_at_ ? nullptr : std::make_shared<Maps>(*shared_->dev);
        if (fresh && fresh->create(std::max(2u, maps))) {
            NXLOG_I("own", "shadows from lamps: %u maps of %u", fresh->image.array_layers, kLampEdge);
            maps_ = std::move(fresh);                         // slots that still read the old ones hold them
            short_ = false;
        } else {
            if (fresh) {
                retry_at_ = c.number + 300;
                if (!std::exchange(short_, true)) NXLOG_W("own", "no memory for the shadows from %u lamps: %s", used, maps_ ? "some have none" : "there are none");
            }
            if (!maps_) return;
            // The game's list has the nearest lamps first, so the last ones go without.
            for (; used && seen[used - 1].first + seen[used - 1].maps > maps_->image.array_layers; --used) {
                std::replace(std::begin(u.numbers), std::end(u.numbers), static_cast<uint8_t>(used), uint8_t{0});
                u.views[used - 1] = {};
                maps = seen[used - 1].first;
            }
            if (!used) return;
        }
    }
    held_[c.slot] = maps_;
    used_ = c.number;

    // Earlier frames can still read them. All that is seen is cleared at once: a filter at the edge of a side reads the next one.
    const gfx::Image& image = maps_->image;
    layout(image, VK_IMAGE_LAYOUT_UNDEFINED, kWrite, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | kTests, kDepthWrite, kTests, kDepthAccess);
    VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = image.view;
    depth.imageLayout = kWrite;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil.depth = 1;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = {kLampEdge, kLampEdge};
    ri.layerCount = maps;
    ri.pDepthAttachment = &depth;
    vkCmdBeginRendering(cb, &ri);
    vkCmdEndRendering(cb);
    layout(image, kWrite, kWrite, kTests, kDepthWrite, kTests, kDepthAccess);
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ri.layerCount = 1;
    const VkViewport viewport = {0, 0, float(kLampEdge), float(kLampEdge), 0, 1};
    const uint32_t before = c.stats.lamp_draws;
    for (uint32_t i = 0; i < used; ++i) {
        const Seen& s = seen[i];
        const LampShadow& lamp = people->lamps[s.lamp];
        // Nothing is beyond the edge of a spot's picture.
        const VkRect2D inner = {{1, 1}, {kLampInner, kLampInner}};
        for (uint32_t k = 0; k < s.maps; ++k) {
            if (!(s.sides >> k & 1)) continue;
            LampView view = {{}, {lamp.position[0], lamp.position[1], lamp.position[2], 1 / lamp.reach}, s.lamp, kLampFormat, lamp_mirrored(s.rows[k])};
            std::memcpy(view.rows, s.rows[k], sizeof view.rows);
            depth.imageView = maps_->layers[s.first + k];
            vkCmdBeginRendering(cb, &ri);
            vkCmdSetViewport(cb, 0, 1, &viewport);
            vkCmdSetScissor(cb, 0, 1, lamp.spot ? &inner : &ri.renderArea);
            for (const auto& part : c.parts) part->draw_lamp(c, view);
            vkCmdEndRendering(cb);
            ++c.stats.lamp_sides;
        }
        reach_.add(s.cone);
        c.stats.lamps_everywhere += s.cone.cosine < -1;
    }
    layout(image, kWrite, kRead, kTests, kDepthWrite, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    u.count = used;
    const LampFilter& f = people->lamp_filter;
    u.softness[0] = f.turned ? static_cast<float>(f.points) : 0.0f;
    u.softness[1] = f.radius / kLampInner;
    u.softness[2] = static_cast<float>(c.number % 64) * 5.588238f;
    u.softness[3] = c.temporal ? 1.0f : 0.0f;
    std::memcpy(slots_[c.slot].mapped, &u, sizeof u);
    shared_->dev->flush_buffer(slots_[c.slot]);
    active_ = true;
    c.lamp_reach = &reach_;
    c.stats.lamps_with_shadows = used;
    ++views_;
    lamps_ += used;
    sides_ += c.stats.lamp_sides;
    everywhere_ += c.stats.lamps_everywhere;
    draws_ += c.stats.lamp_draws - before;
}

}  // namespace nxrt::own
