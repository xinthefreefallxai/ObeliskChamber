// SPDX-License-Identifier: GPL-3.0-or-later
// Drawing what moved by itself (own_motion.h).
#include "own_motion.h"

#include "own_orders.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "nxrt/log.h"
#include "own_smooth.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/motion.frag.inc"
}  // namespace

bool Movers::init(const Shared& shared, const uint32_t* vs, size_t bytes, std::span<const VkFormat> absent, uint32_t buffers, const uint32_t* fs, size_t fs_bytes,
                  const char* name, bool one_sided) {
    shared_ = &shared;
    name_ = name;
    one_sided_ = one_sided;
    absent_.assign(absent.begin(), absent.end());
    const VkDevice d = shared.dev->device();
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (uint32_t i = 0; i < buffers; ++i) bindings.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr});
    set_layout_ = make_set_layout(d, bindings);
    if (!shared.motion_layout || !set_layout_ || !sets_.init(d, set_layout_, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, buffers}}, kSlots)) return false;
    layout_ = make_pipeline_layout(d, {shared.motion_layout, set_layout_});
    vs_ = make_module(d, vs, bytes);
    fs_ = fs ? make_module(d, fs, fs_bytes) : make_module(d, kMotionFrag, sizeof kMotionFrag);
    if (!layout_ || !vs_ || !fs_) return false;
    if (shared.dev->create_buffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, gfx::MemoryUse::Upload, &zero_, "own zero attribute") != VK_SUCCESS || !zero_.mapped)
        return false;
    std::memset(zero_.mapped, 0, 64);
    shared.dev->flush_buffer(zero_);
    return true;
}

void Movers::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    const VkDevice d = dev.device();
    for (auto& [key, p] : pipelines_) drop(d, p);
    pipelines_.clear();
    drop(d, vs_);
    drop(d, fs_);
    drop(d, layout_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (gfx::Buffer& b : memory_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    if (zero_) dev.destroy_buffer(zero_);
    zero_ = {};
    shared_ = nullptr;
}

void* Movers::memory(const Context& c, VkDeviceSize bytes) {
    gfx::Buffer& b = memory_[c.slot];
    if (!b || !b.mapped || b.size < bytes) {
        shared_->retired->push(b, c.number);
        b = {};
        const VkDeviceSize size = std::max<VkDeviceSize>(bytes + bytes / 2, 64 * 1024);
        if (shared_->dev->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own movers") != VK_SUCCESS || !b.mapped) return nullptr;
    }
    return b.mapped;
}

void Movers::buffer(const Context& c, uint32_t binding, VkDeviceSize offset, VkDeviceSize bytes, const gfx::Buffer* other) {
    const VkDescriptorBufferInfo bi = {(other ? *other : memory_[c.slot]).buffer, offset, bytes};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
}

VkPipeline Movers::pipeline(const Key& key) {
    if (const auto it = pipelines_.find(key); it != pipelines_.end()) return it->second;
    const auto count = static_cast<uint32_t>(absent_.size());
    VkVertexInputBindingDescription bind[kStreams];
    VkVertexInputAttributeDescription attr[kStreams];
    bool usable = true;
    for (uint32_t i = 0; i < count; ++i) {
        const auto f = static_cast<VkFormat>(key.formats[i]);
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(shared_->dev->physical(), f, &fp);
        usable = usable && f != VK_FORMAT_UNDEFINED && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
        bind[i] = {i, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        attr[i] = {i, i, f, 0};
    }
    VkPipeline p = VK_NULL_HANDLE;
    bool later = false;
    if (usable) {
        PipelineDesc pd;
        pd.layout = layout_;
        pd.name = name_;
        pd.vs = vs_;
        pd.fs = fs_;
        pd.vertex.vertexBindingDescriptionCount = pd.vertex.vertexAttributeDescriptionCount = count;
        pd.vertex.pVertexBindingDescriptions = bind;
        pd.vertex.pVertexAttributeDescriptions = attr;
        pd.dynamic_stride = true;
        pd.dynamic_faces = one_sided_;
        pd.robust_vertices = shared_->dev->features().ubo_robustness > 0;
        pd.topology = key.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pd.color = kMotionFormat;
        p = make_pipeline(shared_->dev->device(), pd, later);
    }
    if (later) return p;
    if (!p) {
        std::string formats;
        for (uint32_t k = 0; k < count; ++k) formats += " " + std::to_string(key.formats[k]);
        NXLOG_W("own", "no motion pipeline for vertex formats%s: what uses it smears when it moves", formats.c_str());
    }
    pipelines_.emplace(key, p);   // a failure is kept too, so it is tried and logged once
    return p;
}

void Movers::ahead() {
    Key key;
    for (size_t i = 0; i < absent_.size(); ++i) key.formats[i] = absent_[i];
    (void)pipeline(key);
}

uint32_t Movers::draw(Context& c, VkDescriptorSet motion, std::span<const Item> items) {
    if (items.empty()) return 0;
    shared_->dev->flush_buffer(memory_[c.slot]);
    const VkDescriptorSet sets[2] = {motion, sets_[c.slot]};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, sets, 0, nullptr);
    const auto streams = static_cast<uint32_t>(absent_.size());
    VkPipeline bound = VK_NULL_HANDLE;
    Faces faces;
    uint32_t next = 0, drawn = 0;
    for (const Item& item : items) {
        const uint32_t first = item.first == kNext ? next : item.first;
        next = first + item.count;
        const Geometry& g = *item.geometry;
        Key key;
        key.strip = g.strip;
        VkBuffer buffers[kStreams];
        VkDeviceSize offsets[kStreams], strides[kStreams], sizes[kStreams];
        const Range ib = c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true);
        bool ok = ib.ok && ib.offset % g.index_size == 0;
        for (uint32_t k = 0; ok && k < streams; ++k) {
            const Attribute& a = *item.streams[k];
            key.formats[k] = a.address ? a.format : static_cast<uint32_t>(absent_[k]);
            const Range r = a.address ? c.resolve(a.address, a.bytes, false) : Range{zero_.buffer, 0, true};
            ok = r.ok;
            buffers[k] = r.buffer;
            offsets[k] = r.offset;
            strides[k] = a.address ? a.stride : 0;
            sizes[k] = a.address ? a.bytes : zero_.size;
        }
        const VkPipeline p = ok ? pipeline(key) : VK_NULL_HANDLE;
        if (!p) continue;                 // it keeps the camera's motion
        if (p != bound) vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
        if (one_sided_) faces.set(c.cb, item.cull, item.clockwise);
        vkCmdBindVertexBuffers2(c.cb, 0, streams, buffers, offsets, sizes, strides);
        vkCmdBindIndexBuffer(c.cb, ib.buffer, ib.offset, g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        vkCmdDrawIndexed(c.cb, g.index_count, item.count, 0, g.base_vertex, first);
        drawn += item.count;
    }
    return drawn;
}

}  // namespace nxrt::own
