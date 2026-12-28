// SPDX-License-Identifier: GPL-3.0-or-later
// Set 1 of our own renderer: the game's textures and the materials (own_textures.h).
#include "own_textures.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "own_card.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";

int layer_count(Blend b) { return b == Blend::None || b == Blend::Tint ? 1 : b == Blend::Pair ? 2 : b == Blend::Terrain ? 4 : 3; }
constexpr uint32_t kTable = 4096;         // textures at once, entry 0 included
constexpr uint32_t kLeast = 1024;         // with a smaller one most of a scene would be in plain colours
constexpr uint32_t kOthers = 64;          // descriptors left for the other sets when a GPU has a low limit
}  // namespace

bool all_common_for_test = false;

TableSize table_size(const VkPhysicalDeviceLimits& l, const VkPhysicalDeviceVulkan12Properties& after, const VkPhysicalDeviceVulkan12Features& can) {
    if (!can.descriptorIndexing || !can.shaderSampledImageArrayNonUniformIndexing || !can.descriptorBindingPartiallyBound) return {};
    const auto room = [](uint32_t most) { return most >= kLeast + kOthers ? std::min(kTable, most - kOthers) : 0; };
    const uint32_t plain = room(std::min({l.maxPerStageDescriptorSamplers, l.maxPerStageDescriptorSampledImages, l.maxPerStageResources, l.maxDescriptorSetSamplers,
                                          l.maxDescriptorSetSampledImages}));
    if (plain == kTable || !can.descriptorBindingSampledImageUpdateAfterBind) return {plain, false};
    // Of all such descriptors at once a pair of the game's own tables (nvn_pipeline.cpp) takes half, or 270336 where the limit is the lowest that Vulkan
    // allows, 500000. They are there before ours, which take a quarter at most and fit beside one pair on every GPU. Beside two they may not.
    const uint32_t more = room(std::min({after.maxPerStageDescriptorUpdateAfterBindSamplers, after.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                         after.maxPerStageUpdateAfterBindResources, after.maxDescriptorSetUpdateAfterBindSamplers,
                                         after.maxDescriptorSetUpdateAfterBindSampledImages, after.maxUpdateAfterBindDescriptorsInAllPools / (4 * kSlots)}));
    return more > plain ? TableSize{more, true} : TableSize{plain, false};
}

bool Textures::init(const Shared& shared) {
    dev_ = shared.dev;
    retired_ = shared.retired;
    VkDevice d = dev_->device();
    const Card card = card_of(dev_->physical());
    const TableSize size = table_size(card.limits, card.after, card.can);
    capacity_ = size.textures;
    if (!capacity_) {
        NXLOG_E(kTag, "this GPU cannot index a table of %u textures or more (%u samplers and %u textures for a stage)", kLeast, card.limits.maxPerStageDescriptorSamplers,
                card.limits.maxPerStageDescriptorSampledImages);
        return false;
    }
    if (size.after_bind || capacity_ < kTable) NXLOG_I(kTag, "%u textures at once%s", capacity_, size.after_bind ? ", in a set with the larger limits" : "");
    const VkDescriptorSetLayoutBinding bindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, capacity_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr}};
    // Only place 0 and the elements in use are written.
    const VkDescriptorBindingFlags flags[2] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | (size.after_bind ? VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT : 0u), 0};
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 2, flags};
    VkResult why = VK_SUCCESS;
    layout_ = make_set_layout(d, {bindings[0], bindings[1]}, &fi, size.after_bind ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0, &why);
    if (!layout_ || !sets_.init(d, layout_, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, capacity_}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, kSlots,
                                    size.after_bind ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0, &why)) {
        NXLOG_E(kTag, "no table of textures (VkResult %d): %u descriptors were wanted, %s; this GPU allows %u of those written after binding in all pools together",
                static_cast<int>(why), kSlots * (capacity_ + 1), size.after_bind ? "written after binding" : "none written after binding",
                card.after.maxUpdateAfterBindDescriptorsInAllPools);
        return false;
    }
    if (!make_gaps()) {
        NXLOG_E(kTag, "the texture that stands for none could not be made");
        return false;
    }
    const VkDescriptorImageInfo nothing = gap();
    for (uint32_t i = 0; i < kSlots; ++i) {       // for good: nothing else is ever written there
        const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &nothing};
        vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
    }
    entries_.assign(1, {});
    return true;
}

bool Textures::make_gaps() {
    const VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    gap_sampler_ = make_sampler(dev_->device(), si);
    gfx::ImageDesc id;                            // one texel
    id.name = "own no texture";
    if (!gap_sampler_ || dev_->create_image(id, &gaps_[0]) != VK_SUCCESS) return false;
    id.type = VK_IMAGE_TYPE_3D;
    if (dev_->create_image(id, &gaps_[1]) != VK_SUCCESS) return false;
    const VkClearColorValue color = {{1, config_get_bool("gfx", "own_loud_gaps", false) ? 0.0f : 1.0f, 1, 1}};
    return dev_->submit_once([&](VkCommandBuffer cb) {
        const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (const gfx::Image& i : gaps_) {
            image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdClearColorImage(cb, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &whole);
            image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
    });
}

void Textures::shutdown(const Shared& shared) {
    for (gfx::Buffer& b : buffers_) {
        if (b) shared.dev->destroy_buffer(b);
        b = {};
    }
    sets_.shutdown(shared.dev->device());
    for (gfx::Image& i : gaps_) {
        if (i) shared.dev->destroy_image(i);
        i = {};
    }
    drop(shared.dev->device(), gap_sampler_);
    drop(shared.dev->device(), layout_);
    entries_.clear();
    by_handle_.clear();
    capacity_ = 0;
    told_full_ = false;
}

bool LongMissing::tell(uint64_t handle, uint32_t now) {
    if (full()) return false;
    auto it = waiting_.find(handle);
    if (it == waiting_.end()) {
        if (waiting_.size() >= kWaiting) {
            if (cleaned_ == now) return false;
            cleaned_ = now;
            std::erase_if(waiting_, [&](const auto& w) { return !w.second.named && now - w.second.last > kPause; });
            if (waiting_.size() >= kWaiting) return false;
        }
        it = waiting_.emplace(handle, Wait{}).first;
    }
    Wait& w = it->second;
    if (w.named || (w.frames && w.last == now)) return false;
    w.frames = w.frames && now - w.last <= kPause ? w.frames + 1 : 1;     // else it was there in between, or nobody asked for it
    w.last = now;
    if (w.frames < kFrames) return false;
    ++named_;
    return w.named = true;
}

void Textures::prepare(Context&) {
    used_.clear();
    list_.clear();
    missing_.clear();
    full_ = false;
}

uint32_t Textures::room(uint64_t frame) {
    if (entries_.size() < capacity_) {
        entries_.emplace_back();
        return static_cast<uint32_t>(entries_.size() - 1);
    }
    if (full_) return 0;
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < entries_.size(); ++i)
        if (entries_[i].used < frame && (!oldest || entries_[i].used < entries_[oldest].used)) oldest = i;
    if (oldest) {
        by_handle_.erase(entries_[oldest].handle);
        return oldest;
    }
    full_ = true;
    if (!std::exchange(told_full_, true))
        NXLOG_W(kTag, "the table of textures is full: one picture uses more than %u, and the others are left out", capacity_ - 1);
    return 0;
}

uint32_t Textures::texture(Context& c, uint64_t handle) {
    if (!handle || !capacity_ || !c.texture) return 0;
    const auto it = by_handle_.find(handle);
    uint32_t n = it != by_handle_.end() ? it->second : 0;
    if (n && entries_[n].used == c.number) return entries_[n].picture.view ? n : 0;   // asked for before in this frame
    if (!n && missing_.contains(handle)) return 0;
    const Picture p = c.texture(handle);
    if (!n) {
        if (!p.view || !(n = room(c.number))) {
            missing_.insert(handle);
            ++c.stats.textures_missing;
            return 0;
        }
        by_handle_[handle] = n;
        entries_[n].handle = handle;
    }
    Entry& e = entries_[n];
    e.used = c.number;
    e.picture.content = p.content;
    if (e.picture.view != p.view || e.picture.sampler != p.sampler || e.picture.stamp != p.stamp) {
        e.picture = p;
        ++e.version;
    }
    if (!p.view) {
        ++c.stats.textures_missing;
        return 0;
    }
    used_.push_back(n);
    return n;
}

uint32_t Textures::materials(Context& c, const std::vector<Material>& list) {
    const auto first = static_cast<uint32_t>(list_.size());
    list_.reserve(list_.size() + list.size());
    for (const Material& m : list) {
        GpuMaterial& g = list_.emplace_back();
        const int layers = layer_count(m.blend);
        bool whole = true;
        for (int i = 0; i < kMaxLayers; ++i) {
            g.color[i] = i < layers ? texture(c, m.layers[i].color) : 0;
            whole = whole && (i >= layers || g.color[i]);
            std::memcpy(g.uv_scale[i], m.layers[i].uv_scale, sizeof g.uv_scale[i]);
            g.normal_scale[i] = m.layers[i].normal_scale;
        }
        const bool masked = m.blend != Blend::None && m.blend != Blend::Vertex && !(m.blend == Blend::Tint && !m.mask);
        g.mask = masked ? texture(c, m.mask) : 0;
        // Without its mask or a layer's colour a surface shows its first layer.
        whole = whole && (g.mask || !masked);
        g.blend = static_cast<uint32_t>(whole ? m.blend : Blend::None);
        g.id = m.id;
        std::memcpy(g.added, m.added, sizeof g.added);
        g.occlusion_power = m.occlusion_power;
        // Without one of these a surface is flat, rough or dark: the colour is still right.
        const bool detail = whole && (m.blend == Blend::Detail || m.blend == Blend::Pair || m.blend == Blend::Slope);
        for (int i = 0; i < kMaxLayers; ++i) {
            const bool layer = i == 0 || (whole && i < layers);
            g.normal[i] = layer ? texture(c, m.layers[i].normal) : 0;
            if (i < 3) g.surface[i] = layer && (i == 0 || !detail) ? texture(c, m.layers[i].surface) : 0;
        }
        if (by_pictures(m.sway)) {        // the layers that it does not have hold its movement (shaders/baked.glsl)
            for (int i = 1; i < 4; ++i) g.color[i] = texture(c, m.layers[i].color);
            g.normal[1] = texture(c, m.layers[1].normal);
            if (!g.color[2] || (m.sway == Sway::Melted && !g.normal[1])) g.color[1] = 0;   // it is not drawn
        }
        g.detail_normal = detail ? texture(c, m.detail_normal) : 0;
        g.detail_normal_scale = m.detail_normal_scale;
        const bool own_scale = m.blend == Blend::Detail || m.blend == Blend::Slope || m.blend == Blend::Tint;
        for (int i = 0; i < 2; ++i) g.surface_scale[i] = own_scale ? m.surface_scale[i] : m.layers[0].uv_scale[i];
        g.glow_mask = texture(c, m.glow_mask);
        const bool glows = g.glow_mask || !m.glow_mask;
        for (int i = 0; i < 3; ++i) g.glow[i] = glows ? m.glow[i] : 0;
        g.glow_albedo = m.glow_albedo;
        g.cut_out = !m.cut_out ? 0 : m.cut_by_red ? 2 : 1;
        g.back_turns = !m.back_turns ? 0 : m.back_turns_z ? 2 : 1;
        const bool net = m.tiling[0] != 0 && m.tiling[1] != 0;
        g.tiled = net ? m.tiled : 0;
        std::memcpy(g.tiling, m.tiling, sizeof g.tiling);
        g.flags = (m.no_corners ? 1u : 0u) | static_cast<uint32_t>(m.casts) << 1 | (m.mask_at_uv ? 8u : 0u) | (m.blend == Blend::Terrain ? 16u : 0u) |
                  (m.thin_film ? 32u : 0u) | (m.through_shaded ? 64u : 0u) | (m.glow_as_shown ? 128u : 0u) | (m.indoors_in_mesh ? 256u : 0u) | (m.no_shapes ? 512u : 0u) |
                  (m.blend == Blend::None && !m.thin_film ? 1024u : 0u) |     // its glow mask repeats as its colour does
                  (m.deep && g.surface[0] ? 2048u : 0u) |
                  static_cast<uint32_t>(std::clamp(m.through, 0.0f, 1.0f) * 65535.0f + 0.5f) << 16;
        g.pattern = texture(c, m.pattern);
        if (m.pattern && !g.pattern && !m.thin_film) std::memcpy(g.glow, m.extra, sizeof g.glow);   // without its pattern only the second colour is left
        g.reflectance = m.reflectance;
        g.indoors = m.indoors;
        g.whole = m.whole;
        g.fades_near = m.fades_near;
        g.sway = static_cast<uint32_t>(m.sway);
        std::memcpy(g.extra, m.extra, sizeof g.extra);
        g.ground_color = g.ground_height = g.ground_normal = 0;
        if (m.ground.color && m.ground.size[0] != 0 && m.ground.size[1] != 0) {
            const bool grass = m.sway == Sway::Grass;      // it has its height in its mesh, and keeps its normals
            g.ground_height = grass ? 0 : texture(c, m.ground.height);
            g.ground_color = grass || g.ground_height ? texture(c, m.ground.color) : 0;
            g.ground_normal = g.ground_color && !grass ? texture(c, m.ground.normal) : 0;
        }
        for (int i = 0; i < 2; ++i) {
            g.ground_rate[i] = m.ground.rate[i];
            g.ground_place[i] = m.ground.size[i];
            g.ground_place[i + 2] = m.ground.middle[i];
        }
    }
    return first;
}

bool Textures::finish(Context& c) {
    c.stats.materials = static_cast<uint32_t>(list_.size());
    c.stats.textures = static_cast<uint32_t>(used_.size());
    const VkDescriptorSet set = sets_[c.slot];
    images_.clear();
    writes_.clear();
    images_.reserve(used_.size());
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    // The list. One is always there, so the set is complete. It comes first: without memory for it no texture may count
    // as written.
    gfx::Buffer& b = buffers_[c.slot];
    const VkDeviceSize bytes = std::max<size_t>(list_.size(), 1) * sizeof(GpuMaterial);
    VkDescriptorBufferInfo bi = {};
    if (!b || !b.mapped || b.size < bytes) {
        retired_->push(b, c.number);
        b = {};
        const VkDeviceSize size = std::max<VkDeviceSize>(bytes + bytes / 2, 64 * 1024);
        const bool made = dev_->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own materials") == VK_SUCCESS && b.mapped;
        if (!no_list_.note(made, "own materials", size)) {
            c.no_memory = true;
            return false;
        }
        bi = {b.buffer, 0, VK_WHOLE_SIZE};
        w.dstBinding = 1;
        w.dstArrayElement = 0;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pImageInfo = nullptr;
        w.pBufferInfo = &bi;
        writes_.push_back(w);
    }
    w.dstBinding = 0;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pBufferInfo = nullptr;
    for (const uint32_t n : used_) {
        Entry& e = entries_[n];
        if (e.written[c.slot] == e.version) continue;
        e.written[c.slot] = e.version;
        w.dstArrayElement = n;
        w.pImageInfo = &images_.emplace_back(VkDescriptorImageInfo{e.picture.sampler, e.picture.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        writes_.push_back(w);
    }
    if (!writes_.empty()) vkUpdateDescriptorSets(dev_->device(), static_cast<uint32_t>(writes_.size()), writes_.data(), 0, nullptr);
    if (b.mapped && !list_.empty()) {
        std::memcpy(b.mapped, list_.data(), list_.size() * sizeof(GpuMaterial));
        dev_->flush_buffer(b);
    }
    return true;
}

}  // namespace nxrt::own
