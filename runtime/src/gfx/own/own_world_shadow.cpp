// SPDX-License-Identifier: GPL-3.0-or-later
// Depth-only batches for solid meshes. Only surfaces with holes need a UV stream, and only they and what fades a fragment shader.
#include "own_world_shadow.h"

#include "own_orders.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <cmath>
#include <utility>

#include "nxrt/log.h"
#include "own_textures.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/shadow.vert.inc"
#include "shaders/spv/shadow_baked.vert.inc"
#include "shaders/spv/shadow_cut.vert.inc"
#include "shaders/spv/shadow_cut.frag.inc"
#include "shaders/spv/shadow_fade.frag.inc"
#include "shaders/spv/shadow_fade_cut.frag.inc"
#include "shaders/spv/shadow_sway.vert.inc"
#include "shaders/spv/shadow_sway_cut.vert.inc"

// The share of the game's own square, without our margin, that a thing covers.
// Like the game, take the upright box in the world around the turned one.
float covers(const Bounds& b, const Instance& instance, const float* clip) {
    const auto* w = instance.world;
    float half[3], area = ShadowView::padding() * ShadowView::padding();
    for (int r = 0; r < 3; ++r)
        half[r] = std::abs(w[4*r]) * b.extent[0] + std::abs(w[4*r+1]) * b.extent[1] + std::abs(w[4*r+2]) * b.extent[2];
    for (int axis = 0; axis < 2; ++axis) {
        const auto* row = clip + 4 * axis;
        area *= std::abs(row[0]) * half[0] + std::abs(row[1]) * half[1] + std::abs(row[2]) * half[2];
    }
    return area;
}
static_assert(sizeof(WorldShadows::Push) == 80 && offsetof(WorldShadows::Push, left) == 56);
constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
}  // namespace

void WorldShadows::init(const Shared& shared, VkDescriptorSetLayout instances) {
    shared_ = &shared;
    const VkDevice d = shared.dev->device();
    const VkPushConstantRange push = {kStages, 0, sizeof(Push)};
    layout_ = make_pipeline_layout(d, {instances, shared.textures->layout()}, &push);
    vs_ = make_module(d, kShadowVert, sizeof kShadowVert);
    fs_fade_ = make_module(d, kShadowFadeFrag, sizeof kShadowFadeFrag);
    if (shared.textures->indexed()) {
        vs_cut_ = make_module(d, kShadowCutVert, sizeof kShadowCutVert);
        fs_cut_ = make_module(d, kShadowCutFrag, sizeof kShadowCutFrag);
        fs_fade_cut_ = make_module(d, kShadowFadeCutFrag, sizeof kShadowFadeCutFrag);
        vs_baked_ = make_module(d, kShadowBakedVert, sizeof kShadowBakedVert);
        vs_sway_ = make_module(d, kShadowSwayVert, sizeof kShadowSwayVert);
        vs_sway_cut_ = make_module(d, kShadowSwayCutVert, sizeof kShadowSwayCutVert);
        if (!vs_cut_ || !fs_cut_) NXLOG_W("own", "no shadow shader for things with holes: they throw no shadow in the sun");
    }
}

void WorldShadows::shutdown() {
    if (!shared_) return;
    const VkDevice d = shared_->dev->device();
    for (auto& [key, p] : pipelines_) drop(d, p);
    pipelines_.clear();
    drop(d, vs_);
    drop(d, vs_cut_);
    drop(d, vs_baked_);
    drop(d, vs_sway_);
    drop(d, vs_sway_cut_);
    drop(d, fs_cut_);
    drop(d, fs_fade_);
    drop(d, fs_fade_cut_);
    drop(d, layout_);
    shared_ = nullptr;
}

// Object and mover identify a rigid instance even when the upload ring changes sides.
// Keep it live for 24 quiet frames. A full bucket simply falls back to the static cache.
bool WorldShadows::moving(const Instance& instance, uint64_t frame) const {
    if (!instance.mover) return false;
    if (history_.empty()) history_.resize(16384);
    const uint64_t id = (uint64_t{instance.object} << 32) | instance.mover;
    const auto first = (id * 11400714819323198485ull) >> 50;
    for (unsigned j = 0; j < 8; ++j) {
        Motion& m = history_[(first + j) & 16383];
        if (m.id != id && m.seen && frame - m.seen <= 24) continue;
        if (m.id != id) m = {id};
        if (m.seen != frame) {
            const uint64_t place = place_hash(instance.world);
            if (m.seen && m.seen + 1 == frame && place != m.transform) m.until = frame + 24;
            m.seen = frame;
            m.transform = place;
        }
        return m.until > frame;
    }
    return false;
}

// Sum the mixed hashes of individual (mesh, transform, silhouette) tuples. Reordering the draws or
// regrouping instances keeps the sum. Swapping the transforms of different meshes changes it.
ShadowCasters WorldShadows::casters(const Context& c, const ShadowView& view, std::span<const Item> items, uint32_t first_material) const {
    if (!layout_ || !vs_ || items.empty()) return {};
    const Scene& scene = *c.scene->world;
    const auto& draws = scene.shadow_draws.empty() ? scene.draws : scene.shadow_draws;
    const float least = view.cascade < std::size(scene.sun.area) ? scene.sun.area[view.cascade] : 0;
    // The game bends cloth and leaves in all its maps. From the fourth on a point is so wide that a crown has the same shade on itself without.
    const bool near = view.cascade < 3;
    const size_t end = size_t{items.back().base} + items.back().count;
    if (known_in_ != c.number || known_of_ != items.data() || known_.size() != end) {
        known_in_ = c.number;
        known_of_ = items.data();
        known_.assign(end, 0);
        sums_.resize(end);
    }
    layers_.assign(end, 0);
    bool live = false;
    uint64_t sum = 0;
    const auto shape = [&](const Item& item) {
        const Geometry& g = draws[item.draw].geometry;
        uint64_t h = 14695981039346656037ull;
        const auto add = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        const auto attribute = [&](const Attribute& a) { add(a.address); add(a.bytes); add(a.stride); add(a.format); };
        attribute(g.position);
        add(g.strip);
        add(g.index_address);
        add(g.index_size);
        add(g.index_count);
        add(static_cast<uint32_t>(g.base_vertex));
        if (!item.cut_out) return h;
        attribute(g.uv);
        const auto m = scene.instances[item.first].material_index;
        const auto& layer = scene.materials[m].layers[0];
        add(layer.color);
        add(shared_->textures->alpha_version(first_material + m));
        for (float v : layer.uv_scale) add(std::bit_cast<uint32_t>(v));
        return h;
    };
    for (const Item& item : items) {
        const Bounds& bounds = draws[item.draw].bounds;
        const bool always = item.baked || (item.sways && near) || (&draws == &scene.shadow_draws && draws[item.draw].dots);
        uint64_t mesh = 0;                    // of the first place whose sum is new
        for (uint32_t j = 0; j < item.count; ++j) {
            const Instance& instance = scene.instances[item.first + j];
            const size_t at = item.base + j;
            uint8_t& known = known_[at];
            // Asked of all that have a name, wherever they are: that is how their history goes on.
            if (!always && !(known & kAsked)) known |= moving(instance, c.number) ? kAsked | kMoves : kAsked;
            if (!map_holds(bounds, instance.world, view.clip)) continue;
            // The game measures whole things, most of them of several meshes.
            // What its list for this map names casts, however small one mesh is.
            // Our own test adds what our margin holds beyond that list.
            if (least > 0 && bounds.extent[0] >= 0) {
                const size_t i = size_t{item.first} + j;
                const bool named = i < scene.sun_maps.size() && (scene.sun_maps[i] >> view.cascade & 1);
                if (!named && covers(bounds, instance, view.clip) < least) continue;
            }
            if (always || (known & kMoves)) { layers_[at] = 2; live = true; continue; }
            layers_[at] = 1;
            if (!(known & kSummed)) {
                if (!mesh) mesh = shape(item);
                uint64_t h = (mesh ^ place_hash(instance.world)) * 1099511628211ull;
                h = (h ^ (h >> 33)) * 0xff51afd7ed558ccdull;
                sums_[at] = h ^ (h >> 33);
                known |= kSummed;
            }
            sum += sums_[at];
        }
    }
    return {sum ? sum : 1, live};
}

VkPipeline WorldShadows::pipeline(const Key& key, const ShadowView& view) {
    auto [it, fresh] = pipelines_.try_emplace(key);
    if (!fresh) return it->second;
    struct { uint32_t location, format; } formats[4] = {{0, key.position}};   // in the order of Batch::buffers
    uint32_t count = 1;
    if (key.pictures) { formats[count++] = {1, key.pictures}; formats[count++] = {2, VK_FORMAT_R32G32_UINT}; }
    if (key.uv) formats[count++] = {1, key.uv};
    if (key.loose) { formats[count++] = {3, key.loose}; formats[count++] = {4, key.normal}; }
    VkVertexInputBindingDescription binding[4];
    VkVertexInputAttributeDescription attr[4];
    for (uint32_t i = 0; i < count; ++i) {
        const auto format = static_cast<VkFormat>(formats[i].format);
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(shared_->dev->physical(), format, &props);
        if (!(props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            // Once for each kind of mesh, and again after a lack of memory. 0: a format of the game that is not known.
            NXLOG_W("own", "this card cannot read vertices of format %u: the shadows of the world's meshes that have it are left out", formats[i].format);
            return VK_NULL_HANDLE;
        }
        binding[i] = {i, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        attr[i] = {formats[i].location, i, format, 0};
    }
    PipelineDesc pd;
    pd.name = key.pictures ? "the world's shadows, moved by pictures" : key.loose ? (key.uv ? "the world's shadows, in the wind, holes" : "the world's shadows, in the wind") : key.uv ? "the world's shadows, holes" : "the world's shadows";
    pd.layout = layout_;
    pd.vs = key.pictures ? vs_baked_ : key.loose ? (key.uv ? vs_sway_cut_ : vs_sway_) : key.uv ? vs_cut_ : vs_;
    pd.fs = key.fades ? (key.uv ? fs_fade_cut_ : fs_fade_) : key.uv ? fs_cut_ : VK_NULL_HANDLE;
    pd.vertex.vertexBindingDescriptionCount = pd.vertex.vertexAttributeDescriptionCount = count;
    pd.vertex.pVertexBindingDescriptions = binding;
    pd.vertex.pVertexAttributeDescriptions = attr;
    pd.dynamic_stride = true;
    pd.robust_vertices = shared_->dev->features().ubo_robustness > 0;
    pd.depth_clamp = view.depth_clamp;
    pd.topology = key.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    pd.depth = view.depth;
    pd.depth_test = pd.depth_write = true;
    bool later = false;
    const VkPipeline made = make_pipeline(shared_->dev->device(), pd, later);
    if (later) pipelines_.erase(it);
    else it->second = made;
    if (!made && !later) NXLOG_W("own", "no pipeline for %s, position %u: they are missing", pd.name, key.position);
    return made;
}

void WorldShadows::batches(Context& c, const ShadowView& view, std::span<const Item> items, const gfx::Buffer& zero) {
    const Scene& scene = *c.scene->world;
    const auto& draws = scene.shadow_draws.empty() ? scene.draws : scene.shadow_draws;
    batches_.clear();
    retry_ = false;
    // Things with holes, in the wind and moved by pictures come into view one after the other. Only here is it known what the maps are like.
    if (!std::exchange(ahead_, true) && orders_on()) {
        constexpr uint32_t kPlace = VK_FORMAT_R32G32B32_SFLOAT, kUv = VK_FORMAT_R32G32_SFLOAT;
        const OrderAhead all;
        (void)pipeline({kPlace, 0, 0, 0, 0, false}, view);
        (void)pipeline({kPlace, 0, 0, 0, 0, false, true}, view);
        if (vs_cut_) (void)pipeline({kPlace, kUv, 0, 0, 0, false}, view);
        if (vs_sway_) (void)pipeline({kPlace, 0, 0, kUv, kPlace, false}, view);
        if (vs_sway_cut_) (void)pipeline({kPlace, kUv, 0, kUv, kPlace, false}, view);
        if (vs_baked_) (void)pipeline({kPlace, 0, kUv, 0, 0, false}, view);
    }
    const auto dots = [&](const Item& item) { return &draws == &scene.shadow_draws ? draws[item.draw].dots : 0; };   // the camera's list has other ones
    for (size_t i = 0; i < items.size();) {
        const size_t first = i++;
        const Geometry& g = draws[items[first].draw].geometry;
        const bool baked = items[first].baked;        // no such material of the game has holes
        const bool cut = !baked && items[first].cut_out;
        const bool sways = view.moving && !baked && items[first].sways && vs_sway_ && (!cut || vs_sway_cut_);
        while (i < items.size() && items[i].cut_out == items[first].cut_out && items[i].baked == baked && items[i].sways == items[first].sways && dots(items[i]) == dots(items[first])) {
            const Geometry& next = draws[items[i].draw].geometry;
            if (g.position != next.position || g.strip != next.strip || g.index_address != next.index_address ||
                g.index_count != next.index_count || g.index_size != next.index_size || g.base_vertex != next.base_vertex ||
                (cut && g.uv != next.uv) || (sways && (g.uv2 != next.uv2 || g.normal != next.normal)) || (baked && (g.uv2 != next.uv2 || g.pivot != next.pivot))) break;
            ++i;
        }
        const auto end = items[i - 1].base + items[i - 1].count;
        const uint8_t layer = view.moving ? 2 : 1;
        auto at = items[first].base;
        while (at < end && layers_[at] != layer) ++at;
        if (at == end) continue;
        const auto drop_batch = [&] { c.stats.shadow_dropped += static_cast<uint32_t>(i - first); };
        const uint32_t uv = g.uv.address ? g.uv.format : VK_FORMAT_R32G32_SFLOAT;
        if (!g.position.bytes || (baked && (!vs_baked_ || !g.uv2.address)) || (cut && (!vs_cut_ || !fs_cut_ || !uv || (g.uv.address && !g.uv.bytes)))) { drop_batch(); continue; }
        Batch b{};
        const auto format = [&](bool used, const Attribute& a) { return !used ? 0u : a.address ? static_cast<uint32_t>(a.format) : static_cast<uint32_t>(VK_FORMAT_R32G32_SFLOAT); };
        Key key = {g.position.format, cut ? uv : 0u, baked ? g.uv2.format : 0u, format(sways, g.uv2), format(sways, g.normal), g.strip, dots(items[first]) != 0};
        b.left = shadow_left(dots(items[first]));
        b.pipeline = pipeline(key, view);
        if (!b.pipeline && std::exchange(key.fades, false)) b.pipeline = pipeline(key, view);   // whole until the other one is made
        if (!b.pipeline) { drop_batch(); continue; }
        b.indices = c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true);
        if (b.indices.ok && b.indices.offset % g.index_size) { drop_batch(); continue; }
        const Attribute* used[4] = {&g.position};
        b.bindings = 1;
        if (baked) { used[b.bindings++] = &g.uv2; used[b.bindings++] = &g.pivot; }
        if (cut) used[b.bindings++] = &g.uv;
        if (sways) { used[b.bindings++] = &g.uv2; used[b.bindings++] = &g.normal; }
        bool ok = b.indices.ok;
        for (uint32_t j = 0; ok && j < b.bindings; ++j) {
            const Attribute& a = *used[j];
            const Range r = a.address ? c.resolve(a.address, a.bytes, false) : Range{zero.buffer, 0, true};
            ok = r.ok;
            b.buffers[j] = r.buffer;
            b.offsets[j] = r.offset;
            b.strides[j] = a.address ? a.stride : 0;
            b.sizes[j] = a.address ? a.bytes : zero.size;
        }
        if (!ok) { retry_ = true; drop_batch(); continue; }
        b.count = g.index_count;
        b.base = g.base_vertex;
        b.type = g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        while (at < end) {
            b.first = at;
            while (at < end && layers_[at] == layer) ++at;
            b.instances = at - b.first;
            batches_.push_back(b);
            while (at < end && layers_[at] != layer) ++at;
        }
    }
}

void WorldShadows::draw(Context& c, const ShadowView& view, std::span<const Item> items, VkDescriptorSet instances,
                        const gfx::Buffer& zero, Push push) {
    batches(c, view, items, zero);
    c.shadow_retry |= retry_;
    const VkDescriptorSet sets[] = {instances, shared_->textures->set(c)};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 2, sets, 0, nullptr);
    std::memcpy(push.clip, view.clip, sizeof push.clip);
    push.left = 1;
    vkCmdPushConstants(c.cb, layout_, kStages, 0, sizeof push, &push);
    VkPipeline bound = VK_NULL_HANDLE;
    for (const auto& b : batches_) {
        if (b.pipeline != bound) vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = b.pipeline);
        if (b.left != push.left) {
            push.left = b.left;
            vkCmdPushConstants(c.cb, layout_, kStages, offsetof(Push, left), sizeof push.left, &push.left);
        }
        vkCmdBindVertexBuffers2(c.cb, 0, b.bindings, b.buffers, b.offsets, b.sizes, b.strides);
        vkCmdBindIndexBuffer(c.cb, b.indices.buffer, b.indices.offset, b.type);
        vkCmdDrawIndexed(c.cb, b.count, b.instances, 0, b.base, b.first);
        c.stats.world_shadow_triangles += uint64_t{b.count / 3} * b.instances;
    }
    c.stats.shadow_draws += static_cast<uint32_t>(batches_.size());
}

}  // namespace nxrt::own
