// SPDX-License-Identifier: GPL-3.0-or-later
// The see-through things of the world (own_world_clear.h). There are few of them, so each is a draw of its own.
#include "own_world_clear.h"

#include "own_orders.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "nxrt/log.h"
#include "own_sky.h"
#include "own_textures.h"
#include "own_water_view.h"

namespace nxrt::own {
namespace {
#include "shaders/spv/clear_fog.frag.inc"
#include "shaders/spv/clear_picture.frag.inc"
#include "shaders/spv/motion_still.frag.inc"
#include "shaders/spv/motion_still.vert.inc"
#include "shaders/spv/clear_water.frag.inc"
#include "shaders/spv/water_ray.frag.inc"
#include "shaders/spv/water_reflected.frag.inc"
#include "shaders/spv/seen_mark.frag.inc"
#include "shaders/spv/world_clear.vert.inc"

constexpr const char* kTag = "own";
constexpr uint32_t kNoAttribute = VK_FORMAT_R32G32B32A32_SFLOAT;   // read from `zero` with stride 0
constexpr uint32_t kMaxStride = 2048;                              // every Vulkan device allows it
constexpr VkShaderStageFlags kPushStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr uint32_t kSkyRows = 16;

// The three below are as shaders/clear.glsl has them.
struct GpuLook {
    float shallow[4], deep[4];
    float repeat[3][2], way[2][2], share[2];
    float drift, bend, turns, bump, roughness, mirror, whole, fades_near;
    float depth[3], refraction;
    float shore[3], shore_more;
    float behind[2], glint[2];
    float sky_mirror;
    uint32_t waves, current, kind;
    float fog[4];
    float day[4], pattern[4], pattern_at[4];
    uint32_t patterns[2], sheen;
    float people;
};
static_assert(sizeof(GpuLook) == 256 && offsetof(GpuLook, depth) == 112);
struct Header {
    float sky[kSkyRows + 1][4];
    float depth[4], time[4], near_fade[4];
};
struct Push {
    uint32_t first_material, look, people, fog;
    float height[4];
};

// The height of a place in the box that `world` has put into the scene, as a factor for each coordinate and a sum: 0 at the bottom, 1 at the
// top. The box stands on its own origin: its height is not measured from its middle. False: the box is flat.
bool box_height(const float* m, float (&out)[4]) {
    // The second row of the inverse.
    const double c[3] = {double(m[6]) * m[8] - double(m[4]) * m[10], double(m[0]) * m[10] - double(m[2]) * m[8], double(m[2]) * m[4] - double(m[0]) * m[6]};
    const double size = m[1] * c[0] + m[5] * c[1] + m[9] * c[2];
    if (!(std::abs(size) > 1e-12)) return false;
    double sum = 0;
    for (int i = 0; i < 3; ++i) {
        out[i] = static_cast<float>(c[i] / size);
        sum -= c[i] / size * m[4 * i + 3];
    }
    out[3] = static_cast<float>(sum);
    return true;
}

// Whether a place is in that box: half of its size to both sides, and from its bottom to its top.
bool in_box(const float* m, const float (&height)[4], const float* at) {
    const double d[3] = {double(at[0]) - m[3], double(at[1]) - m[7], double(at[2]) - m[11]};
    const auto part = [&](int b, int c) {                  // along the axis that is neither b nor c, by Cramer's rule
        const int a = 3 - b - c;
        const double n[3] = {double(m[4 + b]) * m[8 + c] - double(m[8 + b]) * m[4 + c], double(m[8 + b]) * m[c] - double(m[b]) * m[8 + c],
                             double(m[b]) * m[4 + c] - double(m[4 + b]) * m[c]};
        return (d[0] * n[0] + d[1] * n[1] + d[2] * n[2]) / (m[a] * n[0] + m[4 + a] * n[1] + m[8 + a] * n[2]);
    };
    const double up = double(height[0]) * at[0] + double(height[1]) * at[1] + double(height[2]) * at[2] + height[3];
    return std::abs(part(1, 2)) < 0.5 && std::abs(part(0, 1)) < 0.5 && up > 0 && up < 1;
}

// In the order they are drawn.
WorldClear::Group group(ClearLook::Kind k) {
    return k == ClearLook::Kind::Picture ? WorldClear::Group::Picture : k >= ClearLook::Kind::Fog ? WorldClear::Group::Fog : WorldClear::Group::Water;
}

float share(float v) { return std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f); }
}  // namespace

bool WorldClear::init(const Shared& shared) {
    shared_ = &shared;
    if (!shared.textures->indexed()) return false;
    const VkDevice d = shared.dev->device();
    constexpr VkDescriptorType kData = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kPicture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               kNumbers = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    set_layout_ = make_set_layout(d, {{0, kData, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}, {1, kData, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {2, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {3, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {4, kData, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {5, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {6, kNumbers, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {7, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                      {8, kPicture, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}, {9, kData, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}},
                                  nullptr);
    if (!set_layout_ || !sets_.init(d, set_layout_, {{kData, 4}, {kPicture, 5}, {kNumbers, 1}}, 3 * kSlots)) return false;
    if (shared.dev->create_buffer(sizeof(FogNumbers), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &no_fog_, "own no fog") != VK_SUCCESS) return false;
    std::memset(no_fog_.mapped, 0, sizeof(FogNumbers));
    shared.dev->flush_buffer(no_fog_);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sharp_ = make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    smooth_ = make_sampler(d, si);
    const VkPushConstantRange push = {kPushStages, 0, sizeof(Push)};
    layout_ = part_layout(shared, set_layout_, &push);
    vs_ = make_module(d, kWorldClearVert, sizeof kWorldClearVert);
    water_ = make_module(d, kClearWaterFrag, sizeof kClearWaterFrag);
    fog_ = make_module(d, kClearFogFrag, sizeof kClearFogFrag);
    picture_ = make_module(d, kClearPictureFrag, sizeof kClearPictureFrag);
    constexpr VkFormat absent[] = {VK_FORMAT_R32G32B32A32_SFLOAT};
    has_still_ = shared.motion_layout && still_.init(shared, kMotionStillVert, sizeof kMotionStillVert, absent, 1, kMotionStillFrag, sizeof kMotionStillFrag,
                                                       "motion behind a room", true);
    if (shared.motion_layout && !has_still_) NXLOG_W(kTag, "no motion for the picture behind a room: it smears when the camera turns");
    // Its pixels go without atomic steps: all write the same whole word, and one that reads it too early only writes it once more. Atomic steps cost
    // .15 ms more where water fills the picture (RTX 3090 Ti, 4K, both by turns within one run).
    if (shared.dev->features().fragment_stores) mark_ = make_module(d, kSeenMarkFrag, sizeof kSeenMarkFrag);
    return sharp_ && smooth_ && layout_ && vs_ && water_ && fog_ && picture_;
}

// The extra layout, shaders and targets are needed only by views with a reflection layer.
bool WorldClear::start_rays() {
    auto d = shared_->dev->device();
    constexpr auto data = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, picture = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr auto frag = VK_SHADER_STAGE_FRAGMENT_BIT;
    ray_set_ = make_set_layout(d, {{0, data, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}, {1, data, 1, frag, nullptr},
                                   {2, picture, 1, frag, nullptr}, {3, picture, 1, frag, nullptr}, {5, picture, 1, frag, nullptr},
                                   {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, frag, nullptr}, {7, picture, 1, frag, nullptr},
                                   {8, picture, 1, frag, nullptr}, {9, data, 1, frag, nullptr}, {10, picture, 1, frag, nullptr}});
    const VkPushConstantRange push = {kPushStages, 0, sizeof(Push)};
    if (ray_set_ && ray_sets_.init(d, ray_set_, {{data, 3}, {picture, 6}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}}, 2 * kSlots))
        ray_layout_ = part_layout(*shared_, ray_set_, &push);
    if (ray_layout_ && history_.init(*shared_)) {
        ray_ = make_module(d, kWaterRayFrag, sizeof kWaterRayFrag);
        reflected_ = make_module(d, kWaterReflectedFrag, sizeof kWaterReflectedFrag);
        if (ray_ && reflected_) {
            VkQueryPoolCreateInfo q = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            q.queryType = VK_QUERY_TYPE_OCCLUSION;
            q.queryCount = kSlots;
            if (vkCreateQueryPool(d, &q, nullptr, &visibility_) != VK_SUCCESS) visibility_ = VK_NULL_HANDLE;
            return true;
        }
    }
    drop(d, ray_);
    drop(d, reflected_);
    history_.shutdown(*shared_->dev);
    drop(d, ray_layout_);
    ray_sets_.shutdown(d);
    drop(d, ray_set_);
    NXLOG_W(kTag, "cannot start water reflections, using only cubes");
    return false;
}

void WorldClear::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    const VkDevice d = dev.device();
    for (auto& [key, p] : pipelines_) drop(d, p);
    pipelines_.clear();
    if (visibility_) vkDestroyQueryPool(d, std::exchange(visibility_, VK_NULL_HANDLE), nullptr);
    std::fill_n(queried_, kSlots, 0);
    answer_ = 0;
    hidden_ = false;
    history_.shutdown(dev);
    drop(d, ray_);
    drop(d, reflected_);
    drop(d, ray_layout_);
    ray_sets_.shutdown(d);
    drop(d, ray_set_);
    retry_ = 0;
    still_.shutdown();
    has_still_ = false;
    refused_.clear();
    for (VkShaderModule* m : {&vs_, &water_, &fog_, &picture_, &mark_}) drop(d, *m);
    drop(d, layout_);
    drop(d, smooth_);
    drop(d, sharp_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    for (gfx::Buffer* list : {instances_, looks_}) {
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (list[i]) dev.destroy_buffer(list[i]);
            list[i] = {};
        }
    }
    if (no_fog_) dev.destroy_buffer(no_fog_);
    no_fog_ = {};
    items_.clear();
    first_water_ = first_fog_ = 0;
    shared_ = nullptr;
}

gfx::Buffer* WorldClear::memory(Context& c, gfx::Buffer (&buffers)[kSlots], Shortage& none, VkDeviceSize bytes, const char* name) {
    gfx::Buffer& b = buffers[c.slot];
    if (b && b.size >= bytes) return &b;
    shared_->retired->push(b, c.number);
    b = {};
    const VkDeviceSize size = std::max<VkDeviceSize>(2 * bytes, 16 * 1024);
    const bool made = shared_->dev->create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b, name) == VK_SUCCESS && b.mapped;
    return none.note(made, name, size) ? &b : nullptr;
}

void WorldClear::prepare(Context& c, uint32_t first_material) {
    items_.clear();
    first_water_ = first_fog_ = 0;
    first_ray_ = 0;
    traced_ = measure_ = false;
    if (ray_) history_.skip(*shared_, c);
    asks_for_people_ = false;
    reach_ = -1;
    first_material_ = first_material;
    if (!layout_) return;
    const Scene& scene = *c.scene->world;
    const float* w = c.uniforms->clip + 12;
    const auto gather = [&](const std::vector<Draw>& draws, bool rays) {
        for (const Draw& d : draws) {
            const Geometry& g = d.geometry;
            if (!g.index_count || !g.position.address || !g.index_address || (g.index_size != 2 && g.index_size != 4) || g.index_address % g.index_size ||
                std::max({g.position.stride, g.normal.stride, g.uv.stride, g.uv2.stride, g.tangent.stride}) > kMaxStride ||
                d.first_instance > scene.instances.size() || d.instance_count > scene.instances.size() - d.first_instance) {
                ++c.stats.dropped;
                continue;
            }
            for (uint32_t i = d.first_instance; i < d.first_instance + d.instance_count; ++i) {
                const Instance& o = scene.instances[i];
                const auto look = std::find_if(scene.clear_looks.begin(), scene.clear_looks.end(), [&](const ClearLook& l) { return l.material == o.material_index; });
                if (look == scene.clear_looks.end() || o.material_index >= scene.materials.size()) { ++c.stats.dropped; continue; }
                if (rays && (group(look->kind) != Group::Water || !(look->whole > 0))) continue;
                if (look->kind == ClearLook::Kind::Picture && !shared_->textures->texture(c, look->picture)) { ++c.stats.dropped; continue; }   // it hides what is behind it: not with nothing
                float far = w[3];                             // of the middle
                for (int r = 0; r < 3; ++r) {
                    float at = o.world[4 * r + 3];
                    if (d.bounds.extent[0] >= 0)
                        for (int k = 0; k < 3; ++k) at += o.world[4 * r + k] * d.bounds.center[k];
                    far += w[r] * at;
                }
                items_.push_back({&d, i, static_cast<uint32_t>(look - scene.clear_looks.begin()), far});
            }
        }
    };
    gather(scene.clear_draws, false);
    if (items_.empty()) return;
    const ViewRays rays = view_rays(*c.uniforms);
    const auto turn = [&](const Item& i) { return group(scene.clear_looks[i.look].kind); };
    if (!rays.ok) {                                       // a view without perspective: how far a thing is does not follow from its depth
        c.stats.dropped += static_cast<uint32_t>(items_.size());
        items_.clear();
        return;
    }
    // Fog goes over the water that stands in it, and its sheets one after the other as the game lists them, whichever is nearer. A picture hides what is
    // behind it, like a solid thing.
    std::stable_sort(items_.begin(), items_.end(),
                     [&](const Item& a, const Item& b) { return turn(a) != turn(b) ? turn(a) < turn(b) : turn(a) != Group::Fog && a.far > b.far; });

    const size_t plain = items_.size();
    if (shared_->surfaces && scene.surfaces.reflection.enabled() && !scene.water_draws.empty() && c.number >= retry_ &&
        std::any_of(items_.begin(), items_.end(), [&](const Item& i) { return turn(i) == Group::Water; })) {
        gather(scene.water_draws, true);
        if (items_.size() > plain && !ready_for_rays(c, plain)) items_.resize(plain);
    }
    gfx::Buffer* instances = memory(c, instances_, no_instances_, items_.size() * sizeof(Instance), "own see-through instances");
    if (!instances && items_.size() > plain) {
        items_.resize(plain);
        instances = memory(c, instances_, no_instances_, plain * sizeof(Instance), "own see-through instances");
    }
    gfx::Buffer* looks = memory(c, looks_, no_looks_, sizeof(Header) + scene.clear_looks.size() * sizeof(GpuLook), "own see-through looks");
    if (!instances || !looks) {
        c.no_memory = true;
        items_.clear();
        return;
    }
    first_ray_ = plain;
    auto* o = static_cast<Instance*>(instances->mapped);
    for (size_t n = 0; n < items_.size(); ++n) {
        const Item& i = items_[n];
        *o = scene.instances[i.instance];
        o++->object = static_cast<uint32_t>(i.draw->sizes) << 30;   // kEven, kUneven. Nobody asks here which object it is
        if (n >= first_ray_) continue;
        asks_for_people_ = asks_for_people_ || (turn(i) == Group::Water && scene.clear_looks[i.look].people != 1);
        if (const ClearLook& l = scene.clear_looks[i.look]; l.kind == ClearLook::Kind::BentWater) {
            const float far = std::abs(l.bump * l.refraction);   // the waves' normal has a length of 1 before `bump`
            reach_ = std::max(reach_, far <= 1 ? far : 1.0f);
        }
        first_water_ += turn(i) == Group::Picture;
        first_fog_ += turn(i) != Group::Fog;
    }
    shared_->dev->flush_buffer(*instances);

    Header h = {};
    if (const Effects* e = c.scene->effects.get(); e && e->sky.ramp.size() > 1) {
        const float scale = light_scale(c.scene->light);
        for (uint32_t r = 0; r <= kSkyRows; ++r) {
            const auto v = at(e->sky.ramp, 0.5f * static_cast<float>(r) / kSkyRows);
            for (int k = 0; k < 3; ++k) h.sky[r][k] = v[k] * scale;
        }
        h.sky[0][3] = 1;
    }
    h.depth[0] = rays.depth_scale;
    h.depth[1] = rays.depth_offset;
    h.depth[2] = (static_cast<float>(c.area.extent.width) - 0.5f) / static_cast<float>(c.extent.width);
    h.depth[3] = (static_cast<float>(c.area.extent.height) - 0.5f) / static_cast<float>(c.extent.height);
    h.time[0] = scene.time;
    std::copy_n(scene.near_fade, 2, h.near_fade);
    // Fog has its colour as it is shown, and the scene is in the light's units until the last step. That step's exposure may be known to the
    // graphics card only: then the shader takes it from what `draw` binds, and this estimate of the light's where that holds none.
    h.time[2] = surface_exposure(c);
    h.time[3] = !(c.exposure > 0);
    std::memcpy(looks->mapped, &h, sizeof h);
    auto* to = reinterpret_cast<GpuLook*>(static_cast<uint8_t*>(looks->mapped) + sizeof h);
    for (const ClearLook& l : scene.clear_looks) {
        GpuLook g = {};
        g.kind = static_cast<uint32_t>(l.kind);
        const Group what = group(l.kind);
        for (int k = 0; k < 4; ++k) {
            g.shallow[k] = k == 3 ? share(l.shallow[k]) : l.shallow[k];
            g.deep[k] = k == 3 ? share(l.deep[k]) : l.deep[k];
        }
        std::memcpy(g.fog, l.fog, sizeof g.fog);
        if (what == Group::Picture) {
            for (int k = 0; k < 3; ++k) g.shallow[k] = l.level * light_scale(c.scene->light);
            g.waves = shared_->textures->texture(c, l.picture);
        } else if (what == Group::Water) {
            constexpr float kTempo = 0.01f;               // of the game's speeds
            std::memcpy(g.repeat, l.repeat, sizeof g.repeat);
            for (int n = 0; n < 2; ++n) {
                for (int k = 0; k < 2; ++k) g.way[n][k] = l.way[n][k] * l.speed[n + 1] * kTempo;
                g.share[n] = share(l.share[n]);
            }
            g.drift = l.speed[0] * kTempo;
            g.bend = l.bend;
            g.turns = 2.0f * std::floor(0.5f * l.turns) + 1.0f;
            g.bump = l.bump;
            g.roughness = std::clamp(1.0f - l.smoothness, 0.045f, 1.0f);
            g.mirror = 0.16f * l.specular * l.specular;
            std::memcpy(g.depth, l.depth, sizeof g.depth);
            std::memcpy(g.shore, l.shore, sizeof g.shore);
            g.refraction = l.refraction;
            g.behind[0] = l.behind;
            g.behind[1] = l.indoors;
            g.whole = share(l.whole);
            g.fades_near = share(l.fades_near);
            g.shore_more = l.shore_more;
            std::memcpy(g.glint, l.glint, sizeof g.glint);
            g.sky_mirror = l.sky_mirror;
            g.waves = shared_->textures->texture(c, l.waves);
            g.current = shared_->textures->texture(c, l.current);
            const float day[4] = {l.least_sun, l.least_day, l.even_day, l.shore_fade}, pattern[4] = {l.pattern, l.pattern_lost, l.pattern_level, l.shore_glint};
            std::memcpy(g.day, day, sizeof day);
            std::memcpy(g.pattern, pattern, sizeof pattern);
            std::memcpy(g.pattern_at, l.pattern_from, sizeof l.pattern_from);
            std::memcpy(g.pattern_at + 2, l.pattern_repeat, sizeof l.pattern_repeat);
            if (l.pattern > 0.01f)                        // the game's own limit
                for (int k = 0; k < 2; ++k) g.patterns[k] = shared_->textures->texture(c, l.patterns[k]);
            g.sheen = l.sheen;
            g.people = l.people;
        }
        std::memcpy(to++, &g, sizeof g);
    }
    shared_->dev->flush_buffer(*looks);
}

WorldClear::Key WorldClear::key_for(const Geometry& g, Group group, bool in_depth, bool seen) {
    const Attribute* attrs[kAttributes] = {&g.position, &g.normal, &g.uv, &g.uv2, &g.tangent};
    Key key = {};
    for (int k = 0; k < kAttributes; ++k) key.formats[k] = attrs[k]->address ? attrs[k]->format : kNoAttribute;
    key.strip = g.strip;
    key.group = group;
    key.in_depth = in_depth && !seen;
    key.seen = seen;
    return key;
}

bool WorldClear::ready_for_rays(Context& c, size_t first) {
    // Only a scene asking for reflections orders these pipelines. Nothing waits for them.
    OrderAhead ahead(Urgency::Soon);
    const Scene& scene = *c.scene->world;
    // Start compiling as soon as the layer supplies its vertex formats, even before the camera reaches the water.
    // With no workers, wait for visible water before doing any work.
    const bool ahead_of_view = orders_on();
    const float right = 2.0f * c.area.extent.width * c.uniforms->screen[2] - 1.0f;
    size_t visible = first;
    for (size_t n = first; n < items_.size(); ++n) {
        const Item& item = items_[n];
        const bool inside = water_in_view(item.draw->bounds, scene.instances[item.instance].world, c.uniforms->clip, right);
        if (!inside && !ahead_of_view) continue;
        if (!ray_ && !start_rays()) {
            retry_ = c.number + kPipelineRetry;
            return false;
        }
        const auto& g = item.draw->geometry;
        const auto ray = pipeline(key_for(g, Group::Ray, true));
        const auto color = pipeline(key_for(g, Group::Reflected, scene.clear_looks[item.look].in_depth));
        if (inside && ray && color) items_[visible++] = item;
    }
    items_.resize(visible);
    if (!ray_ || !history_.pipelines(*shared_, ray_layout_) || visible == first) return false;
    // Count samples of the normal water draw, even while its reflection is asleep.
    if (visibility_) {
        if (!c.previous_camera || scene.view_id != view_ || since_ + 1 != c.number) {
            std::fill_n(queried_, kSlots, 0);
            hidden_ = false;
        }
        since_ = c.number;
        view_ = scene.view_id;
        const auto device = shared_->dev->device();
        // A reset recorded on the GPU can still be pending. Only the recycled slot is safe to read then.
        const bool host = shared_->dev->features().host_query_reset;
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (queried_[i] <= answer_ || (!host && i != c.slot)) continue;
            uint64_t pixels = 0;
            if (vkGetQueryPoolResults(device, visibility_, i, 1, sizeof pixels, &pixels, sizeof pixels, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                answer_ = queried_[i];
                hidden_ = !pixels;
            }
        }
        queried_[c.slot] = 0;
        if (host) vkResetQueryPool(device, visibility_, c.slot, 1);
        else vkCmdResetQueryPool(c.cb, visibility_, c.slot, 1);
        measure_ = true;
        if (hidden_) return false;
    }
    return true;
}

bool WorldClear::prepare_water(Context& c) {
    if (!reflects()) return false;
    if (history_.prepare(*shared_, c, c.scene->world->surfaces.reflection)) return true;
    if (++unavailable_ == 1 || unavailable_ % 300 == 0) NXLOG_W(kTag, "no room for water reflections, using only cubes");
    return false;
}

VkPipeline WorldClear::pipeline(const Key& key) {
    if (const auto it = pipelines_.find(key); it != pipelines_.end()) return it->second;
    VkVertexInputBindingDescription bind[kAttributes];
    VkVertexInputAttributeDescription attr[kAttributes];
    bool usable = true;
    for (uint32_t i = 0; i < kAttributes; ++i) {
        const auto format = static_cast<VkFormat>(key.formats[i]);
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(shared_->dev->physical(), format, &fp);
        usable = usable && format != VK_FORMAT_UNDEFINED && (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
        bind[i] = {i, 0, VK_VERTEX_INPUT_RATE_VERTEX};    // the stride is dynamic
        attr[i] = {i, i, format, 0};
    }
    VkPipeline p = VK_NULL_HANDLE;
    bool later = false;
    const bool ray = key.group == Group::Ray, reflected = key.group == Group::Reflected;
    if (usable) {
        PipelineDesc pd;
        pd.layout = ray ? ray_layout_ : layout_;
        pd.vs = vs_;
        pd.name = key.seen ? "where water is seen" : key.group == Group::Fog ? "fog in a mesh" : key.group == Group::Water ? key.in_depth ? "water" : "water, not in the depth" : "a see-through picture";
        pd.fs = key.seen ? mark_ : key.group == Group::Fog ? fog_ : key.group == Group::Water ? water_ : picture_;
        if (ray) {
            pd.name = "water reflection rays";
            pd.fs = ray_;
            pd.compare = VK_COMPARE_OP_GREATER_OR_EQUAL;
        } else if (reflected) {
            pd.name = "water with reflections";
            pd.fs = reflected_;
        }
        pd.vertex.vertexBindingDescriptionCount = pd.vertex.vertexAttributeDescriptionCount = kAttributes;
        pd.vertex.pVertexBindingDescriptions = bind;
        pd.vertex.pVertexAttributeDescriptions = attr;
        pd.dynamic_stride = pd.dynamic_faces = true;
        pd.robust_vertices = shared_->dev->features().ubo_robustness > 0;
        pd.topology = key.strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        pd.color = kSceneFormat;
        if (key.group != Group::Fog) {                     // that has no depth attachment, and its shader looks
            pd.depth = kDepthFormat;
            pd.depth_test = true;
        }
        // The distance fog takes water for a surface, and it hides what is in the air behind it. What goes by its ground has Context::ground_depth. A
        // picture has no depth: it is as far away as the sky. Water that is in the depth takes the fog of the ground behind it along
        // (clear_water.frag). Water that stays out of it gets the fog of its ground here, where the game goes by the water's own distance: too much
        // fog on such water if it is deep and far.
        pd.depth_write = key.in_depth;
        pd.no_color = key.seen;
        VkPipelineColorBlendAttachmentState over = {};
        over.blendEnable = VK_TRUE;
        over.srcColorBlendFactor = key.group == Group::Water || reflected ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;   // water multiplies its light itself
        over.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        over.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;     // it covers what runs behind it (shaders/running.glsl)
        over.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        over.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        if (!key.seen && !ray) pd.blend = &over;
        (void)short_here();
        p = make_pipeline(shared_->dev->device(), pd, later);
    }
    if (later) return p;
    if (!p && usable && !key.seen && !ray && !reflected) refused_.emplace(key, refused_here());
    if (!p && (ray || reflected)) NXLOG_W(kTag, "no pipeline for this water reflection, using only cubes");
    else if (!p && key.seen) NXLOG_W(kTag, "no pipeline to find out where water is seen: the whole scene is copied for it");
    else if (!p) NXLOG_W(kTag, "no see-through pipeline for position %u, normal %u, uv %u %u, tangent %u: %s", key.formats[0], key.formats[1],
                    key.formats[2], key.formats[3], key.formats[4], usable ? "it is missing, and the game's picture stays" : "its draws are left out");
    pipelines_.emplace(key, p);   // a failure is kept too, so it is tried and logged once
    return p;
}

void WorldClear::draw_motion(Context& c, VkDescriptorSet motion) {
    const Scene& scene = *c.scene->world;
    windows_.clear();
    window_places_.clear();
    for (const Item& i : items_) {                         // the pictures come first
        if (group(scene.clear_looks[i.look].kind) != Group::Picture) break;
        if (!i.drawn) continue;                            // what is seen there has a motion
        windows_.push_back({.geometry = &i.draw->geometry, .streams = {&i.draw->geometry.position}, .cull = i.cull, .clockwise = i.clockwise});
        window_places_.push_back(i.instance);
    }
    if (windows_.empty() || !has_still_) return;
    const VkDeviceSize bytes = windows_.size() * sizeof Instance::world;
    auto* to = static_cast<uint8_t*>(still_.memory(c, bytes));
    if (!to) return;
    for (size_t k = 0; k < windows_.size(); ++k) std::memcpy(to + k * sizeof Instance::world, scene.instances[window_places_[k]].world, sizeof Instance::world);
    still_.buffer(c, 0, 0, bytes);
    still_.draw(c, motion, windows_);
}

void WorldClear::ahead() {
    if (!shared_) return;                 // it could not be started
    for (const Group group : {Group::Water, Group::Fog, Group::Picture}) {
        Key key = {};
        std::fill(std::begin(key.formats), std::end(key.formats), kNoAttribute);
        key.group = group;
        key.in_depth = group == Group::Water;       // as nearly all water is; the rare other kind is made when it comes
        (void)pipeline(key);
        key.seen = group == Group::Water && mark_;
        key.in_depth = false;
        if (key.seen) (void)pipeline(key);
    }
    if (has_still_) still_.ahead();
}

void WorldClear::trace(Context& c, const gfx::Buffer& zero) {
    if (!reflects()) return;
    if (!history_.begin(*shared_, c, c.scene->world->surfaces.reflection)) {
        history_.shortage(*shared_, c);
        return;
    }
    draw(c, zero, Pass::Ray);
    traced_ = c.stats.water_rays != 0;
    history_.finish(*shared_, c);
}

void WorldClear::keep(Context& c, VkImageView color, VkImageView depth) {
    if (!traced_) return;
    auto set = ray_sets_[2 * c.slot + 1];
    constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    constexpr auto image = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorImageInfo images[] = {{sharp_, color, read}, {sharp_, c.behind_depth, read}, {sharp_, depth, read},
                                            {smooth_, c.fog_place ? c.fog_place : c.any_cube, read}};
    const VkDescriptorBufferInfo numbers = {c.fog_buffer ? c.fog_buffer : no_fog_.buffer, 0, sizeof(FogNumbers)}, camera = history_.data(c);
    const VkWriteDescriptorSet writes[] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 2, image, images},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, image, images + 2},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &numbers},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 1, image, images + 3},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &camera}};
    vkUpdateDescriptorSets(shared_->dev->device(), std::size(writes), writes, 0, nullptr);
    bind_shared(c, *shared_, ray_layout_);
    history_.capture(c, ray_layout_, set);
}

bool WorldClear::draw(Context& c, const gfx::Buffer& zero, Pass pass) {
    const bool ray = pass == Pass::Ray, mist = pass == Pass::Mist, water = pass != Pass::Mist && (pass == Pass::Seen || c.behind_depth);   // without memory for the copies this picture is not shown (Context::no_memory)
    const uint32_t first = static_cast<uint32_t>(ray ? first_ray_ : mist ? first_fog_ : pass == Pass::Seen ? first_water_ : 0),
                   end = static_cast<uint32_t>(ray ? items_.size() : mist ? first_ray_ : water ? first_fog_ : first_water_);
    if (first >= end || (mist && !c.depth)) return true;
    if (pass == Pass::Seen && !mark_) return false;
    bool whole = true;
    const Scene& scene = *c.scene->world;
    const VkCommandBuffer cb = c.cb;
    auto layout = ray ? ray_layout_ : layout_;
    const VkDescriptorSet set = ray ? ray_sets_[2 * c.slot] : sets_[3 * c.slot + static_cast<uint32_t>(pass)];
    // By stage: in the first frame of a view that is measured the exposure is there for the mist, and not yet for what comes before it.
    const VkDescriptorBufferInfo data[3] = {{instances_[c.slot].buffer, 0, VK_WHOLE_SIZE}, {looks_[c.slot].buffer, 0, VK_WHOLE_SIZE},
                                            {c.exposure_buffer ? c.exposure_buffer : no_fog_.buffer, 0, VK_WHOLE_SIZE}};
    const VkDescriptorBufferInfo numbers = {c.fog_buffer ? c.fog_buffer : no_fog_.buffer, 0, sizeof(FogNumbers)};
    // What is not there is not read: the colour when no water bends it, and the people's places when they were not made (Push::people). The depth is bound instead.
    const VkDescriptorImageInfo pictures[3] = {{c.behind_color ? smooth_ : sharp_, c.behind_color ? c.behind_color : c.behind_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                               {sharp_, c.behind_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                               {sharp_, c.surface_image ? c.surface_image : c.behind_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    // Fog in a mesh ends at the solid ground, also where water stands before that: the game asks the depth from before the water. The low fog comes after it
    // in the game and goes by the water, or by the ground there where the place wants that.
    const Effects* e = c.scene->effects.get();
    const bool to_ground = e && e->height_fog.to_ground && c.ground_depth;
    const VkDescriptorImageInfo fog_pictures[3] = {{sharp_, c.ground_depth ? c.ground_depth : c.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                   {smooth_, c.fog_place ? c.fog_place : c.any_cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                   {sharp_, to_ground ? c.ground_depth : c.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    // On a return to ordinary water, replace the previous mirror in this slot before its view can retire.
    const VkDescriptorImageInfo hit = traced_ ? VkDescriptorImageInfo{history_.sampler(), history_.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL} : pictures[1];
    const VkWriteDescriptorSet writes[8] = {       // the first two belong to different shaders, so one write cannot have both. The last five are only for water
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &data[0], nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &data[1], nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &data[2], nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pictures, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &pictures[2], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &numbers, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fog_pictures[1], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 8, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &hit, nullptr, nullptr}};
    const VkWriteDescriptorSet fog_writes[6] = {
        writes[0], writes[1], writes[2],
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fog_pictures[0], nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &numbers, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &fog_pictures[1], nullptr, nullptr}};
    const VkWriteDescriptorSet seen_writes[2] = {writes[0], {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &c.seen_marks, nullptr}};
    if (ray) {
        constexpr auto image = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkDescriptorImageInfo inputs[] = {{smooth_, history_.source(c), read}, pictures[1],
            {sharp_, c.water_motion ? c.water_motion : c.behind_depth, read},
            {smooth_, c.stats.water_history ? history_.view() : c.behind_color, read}, {sharp_, history_.prior_depth(c), read}};
        const auto settings = history_.data(c);
        const VkWriteDescriptorSet rays[] = {writes[0], writes[1], writes[5], writes[6],
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 2, image, inputs},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, image, inputs + 2},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 8, 0, 1, image, inputs + 3},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &settings},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 10, 0, 1, image, inputs + 4}};
        vkUpdateDescriptorSets(shared_->dev->device(), std::size(rays), rays, 0, nullptr);
    } else if (pass == Pass::Seen) vkUpdateDescriptorSets(shared_->dev->device(), 2, seen_writes, 0, nullptr);
    else vkUpdateDescriptorSets(shared_->dev->device(), mist ? 6 : water ? 8 : 3, mist ? fog_writes : writes, 0, nullptr);
    const uint32_t low_fog = c.fog_buffer && e && e->height_fog.on() ? 2 : 0, far_fog = c.fog_buffer && e && e->fog.on() ? 1 : 0;
    // Water stands for the whole pixel in the last step's fog by distance. Where that changes within a few metres, the ground behind it is to have its own.
    bool own_fog = far_fog && water && !e->fog.box.on;
    if (own_fog) {
        const float length = e->fog.end - e->fog.start, power = e->fog.power;
        const Ramp& curve = e->fog.curve;
        float steepest = curve.size() < 2 ? 1.0f : 0.0f;
        for (size_t k = 1; k < curve.size(); ++k) steepest = std::max(steepest, std::abs(curve[k][0] - curve[k - 1][0]) * static_cast<float>(curve.size() - 1));
        own_fog = !(length > 0) || std::pow(std::min(4.0f / length, 1.0f), std::min(power, 1.0f)) * std::max(power, 1.0f) * steepest > 0.001f;
    }
    bind_shared(c, *shared_, layout);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 3, 1, &set, 0, nullptr);

    VkPipeline bound = VK_NULL_HANDLE;
    Faces faces;
    const bool query = measure_ && pass == Pass::Water && first_water_ < end;
    for (uint32_t n = first; n < end; ++n) {
        if (query && n == first_water_) vkCmdBeginQuery(cb, visibility_, c.slot, 0);
        Item& i = items_[n];
        const Geometry& g = i.draw->geometry;
        const Instance& o = scene.instances[i.instance];
        const ClearLook& look = scene.clear_looks[i.look];
        const bool bends = look.kind == ClearLook::Kind::BentWater;
        if (pass == Pass::Seen && !bends) continue;
        const float* m = o.world;
        const bool mirrored = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]) < 0;
        const Attribute* attrs[kAttributes] = {&g.position, &g.normal, &g.uv, &g.uv2, &g.tangent};   // world.vert's order
        const auto kind = group(look.kind);
        Key key = key_for(g, kind, kind == Group::Water && look.in_depth, pass == Pass::Seen);
        Push push = {first_material_, i.look, c.surface_image ? 1u : 0u, mist ? low_fog | (look.far_fog ? far_fog : 0) : (own_fog && key.in_depth ? 1u : 0u) | (look.replaces ? 2u : 0u), {}};
        if (ray) {
            key.group = Group::Ray;
            key.in_depth = true;
            push.fog = far_fog;
        } else if (traced_ && key.group == Group::Water) {
            key.group = Group::Reflected;
            push.height[0] = static_cast<float>(c.extent.width) / c.area.extent.width;
            push.height[1] = static_cast<float>(c.extent.height) / c.area.extent.height;
        }
        VkBuffer buffers[kAttributes];
        VkDeviceSize offsets[kAttributes], strides[kAttributes], sizes[kAttributes];
        std::optional<OrderAhead> ahead;      // until that one is there everything is copied
        if (key.seen || ray || key.group == Group::Reflected) ahead.emplace(Urgency::Soon);
        VkPipeline p = pipeline(key);
        ahead.reset();
        if (!p && key.group == Group::Reflected) {
            key.group = Group::Water;
            p = pipeline(key);
        }
        if (const auto no = p ? refused_.end() : refused_.find(key); no != refused_.end()) c.refused = std::max(c.refused, no->second);
        bool ok = p && (look.kind != ClearLook::Kind::FogBox || box_height(m, push.height));
        const bool within = ok && look.kind == ClearLook::Kind::FogBox && in_box(m, push.height, c.uniforms->eye);
        if (within) {
            push.fog |= mirrored ? 12 : 4;
            if (const uint32_t times = ++within_; times == 1 || times % 300 == 0) NXLOG_I(kTag, "the camera is in a box of fog (%u times)", times);
        }
        for (int k = 0; k < kAttributes && ok; ++k) {
            const bool has = attrs[k]->address != 0;
            const Range r = has ? c.resolve(attrs[k]->address, attrs[k]->bytes, false) : Range{zero.buffer, 0, true};
            ok = r.ok;
            buffers[k] = r.buffer;
            offsets[k] = r.offset;
            strides[k] = has ? attrs[k]->stride : 0;
            sizes[k] = has ? attrs[k]->bytes : zero.size;
        }
        const Range ib = ok ? c.resolve(g.index_address, uint64_t{g.index_count} * g.index_size, true) : Range{};
        if (!ib.ok) {
            whole = false;
            c.stats.dropped += pass != Pass::Seen && !ray;        // it is counted when its turn comes
            continue;
        }
        if (p != bound) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
        i.cull = scene.materials[o.material_index].two_sided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
        i.clockwise = (c.viewport.height > 0) != mirrored;
        i.drawn = true;
        faces.set(cb, i.cull, i.clockwise);
        vkCmdPushConstants(cb, layout, kPushStages, 0, sizeof push, &push);
        vkCmdBindVertexBuffers2(cb, 0, kAttributes, buffers, offsets, sizes, strides);
        vkCmdBindIndexBuffer(cb, ib.buffer, ib.offset, g.index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        if (within) vkCmdDraw(cb, 3, 1, 0, n);             // one triangle over the picture, whatever the mesh is
        else vkCmdDrawIndexed(cb, g.index_count, 1, 0, g.base_vertex, n);
        ++c.stats.draws;
        c.stats.water_rays += ray;
        c.stats.see_through += pass != Pass::Seen && !ray;
        c.stats.bent += bends && pass == Pass::Water;
        ++c.stats.instances;
        ++c.stats.vertex_binds;
    }
    if (query) {
        vkCmdEndQuery(cb, visibility_, c.slot);
        queried_[c.slot] = c.number;
    }
    return whole;
}

}  // namespace nxrt::own
