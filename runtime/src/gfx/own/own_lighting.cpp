// SPDX-License-Identifier: GPL-3.0-or-later
// Set 2 of our own renderer: light, cached static depths and live maps with moving casters on top.
#include "own_lighting.h"
#include "own_mirror.h"
#include "own_pipelines.h"
#include "own_sky.h"
#include "shaders/spv/sun_bounds.comp.inc"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "nxrt/log.h"
#include "nxrt/own_capsules.h"
#include "nxrt/own_effects.h"

namespace nxrt::own {
namespace {
constexpr uint32_t kFallbackEdge = 1024;  // no active configuration available
constexpr auto kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr auto kWrite = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
constexpr auto kSample = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr auto kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr auto kTests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;

constexpr auto kCopy = VK_PIPELINE_STAGE_2_COPY_BIT;
constexpr auto kSource = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
constexpr auto kDest = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
constexpr auto kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
constexpr auto kDepthAccess = kDepthWrite | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;

struct LightingUniforms {
    float sun_direction[4], sun_color[4], sky_color[4], ground_color[4], scale[4];
    float tint[4], distant[4], eye[4], rotation[4], period[4], fade[4];
    struct Map { float clip[12], bias[4], slope[3][4]; } maps[5];
    float sphere[4][4], splits[4], people_bias[4];
    float mirror[4];
    struct Room { float center[4], half[4], below[4], above[4], walls[2][4]; } rooms[Surroundings::kMaxBoxes];
    float through[4], through_power[4];
    MirrorTable mirror_table;
    float fallback[2][4];
    float land_way[4], land_place[4], land_strength[4], land_key[4], land_around[4], land_tint[4];
    struct Person { float clip[12], tile[4], filter[4]; } personal[16];
    float level[5][4];
};
static_assert(sizeof(LightingUniforms) == 1008 + 80 + 80 * 16 + 1024 + 96 * Surroundings::kMaxBoxes);
constexpr uint32_t kRoomCubes = 2 * Surroundings::kMaxBoxes + 1;   // `rooms` in lighting.glsl

using Vec = std::array<float, 3>;
float dot(Vec a, Vec b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec cross(Vec a, Vec b) { return {a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0]}; }
Vec unit(Vec a) {
    const float length = std::sqrt(dot(a, a));
    if (!(length > 0.00001f)) return {};
    return {a[0] / length, a[1] / length, a[2] / length};
}

// A fixed-size square ahead of the eye. Only the W plane sets the view direction, so the jitter on X/Y never moves the fit.
// Snap in the sun's basis. Quantize Z too, with a wider step since it only shifts the depth range.
void fit(const FrameUniforms& frame, float radius, float depth, Vec sun, float* clip, uint32_t edge, float ahead = -1) {
    const Vec right = unit(cross(std::abs(sun[1]) < 0.98f ? Vec{0,1,0} : Vec{0,0,1}, sun));
    const Vec up = cross(sun, right);
    const Vec forward = unit({frame.clip[12], frame.clip[13], frame.clip[14]});
    Vec center;
    for (int i = 0; i < 3; ++i) center[i] = frame.eye[i] + forward[i] * (ahead >= 0 ? ahead : 0.42f * radius);
    const auto row = [&](float* out, Vec axis, float scale, float steps, float offset) {
        for (int i = 0; i < 3; ++i) out[i] = axis[i] * scale;
        out[3] = offset - std::round(dot(center, axis) * scale * steps) / steps;
    };
    row(clip, right, 1 / radius, edge * 0.5f, 0);
    row(clip + 4, up, 1 / radius, edge * 0.5f, 0);
    row(clip + 8, sun, 0.5f / depth, 64, 0.5f);
}

// What lighting.glsl and sun_bounds.comp need of a map: how its depth changes along a level plane, for each point, then the least value
// and the step of 16 bits that hold every depth between the planes through the map's corners. Any slope gives right bounds, this one narrow ones.
struct Level { float slope[2], low, unit; };
Level level_of(const float* clip, uint32_t edge) {
    Level out{};
    float up[3], scale[3];
    for (int i = 0; i < 3; ++i) {
        const float* r = clip + 4 * i;
        scale[i] = std::sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
        if (!(scale[i] > 0)) return {};
        up[i] = r[1] / scale[i];
    }
    if (std::abs(up[2]) > 0.1f)     // not with the sun at the horizon, where the plane is seen from its edge
        for (int i = 0; i < 2; ++i) out.slope[i] = -scale[2] * up[i] / (up[2] * scale[i]) * 2.0f / float(edge);
    out.low = -0.5f * float(edge) * (std::abs(out.slope[0]) + std::abs(out.slope[1]));
    out.unit = (1 - 2 * out.low) / 65535;
    return out;
}

// The usual split settings, used only when the view's light block was
// unavailable. Fit the two end rectangles of a centred perspective slice.
// Remove the forward component to keep projection jitter out of its size.
SunLayout fallback_layout(const FrameUniforms& frame, Vec sun, uint32_t count, uint32_t edge) {
    SunLayout out;
    out.count = count;
    out.inverse_fade = 0.5f;
    const Vec forward = unit({frame.clip[12], frame.clip[13], frame.clip[14]});
    float slope2 = 0;
    for (int j : {0, 4}) {
        Vec v = {frame.clip[j], frame.clip[j+1], frame.clip[j+2]};
        const float d = dot(v, forward);
        for (int a = 0; a < 3; ++a) v[a] -= d * forward[a];
        if (!(dot(v, v) > 0)) return {};
        slope2 += 1 / dot(v, v);
    }
    constexpr float start = 0.1f, end = 250, lambda = 0.75f;
    float a = start;
    for (uint32_t i = 0; i < count; ++i) {
        const float t = (i + 1) * 0.25f;
        const float b = i == 4 ? 500 : std::lerp(std::lerp(start, end, t), start * std::pow(end / start, t), lambda);
        const float center = std::min(b, (a + b) * (1 + slope2) * 0.5f);
        const float radius = std::sqrt((b - center)*(b - center) + slope2*b*b);
        fit(frame, radius, radius, sun, out.clip[i], edge, center);
        if (i < 4) {
            constexpr float normal[] = {0.01f, 0.02f, 0.04f, 0.06f};
            out.normal[i] = normal[i];
            out.bias[i] = 0.002f;
            out.texel[i] = 1.0f / edge;
            for (int j = 0; j < 3; ++j) out.sphere[i][j] = frame.eye[j] + forward[j] * center;
            out.sphere[i][3] = radius;
        }
        a = b;
    }
    out.character_bias[0] = out.character_bias[1] = 0.01f;
    return out;
}

// How far the light may turn before a map follows it, in radians. The game turns it by about 0.00006 for each second of its clock and draws the near maps
// anew in every picture. The two closest maps follow each of these steps. What a farther map shows is smaller in the picture.
// The limits lie below whole steps, so that a slower hour does not wait for one more.
constexpr float kSunSteps[] = {0.00003f, 0.00003f, 0.0002f, 0.0004f, 0.00087f};

// Let a map go on from the one that is kept. Its points stay on the same shapes: when the light has turned by `step`, the kept map turns about its own
// middle, by the shortest way, and it follows the view by whole points. A grid set anew at each step would move every edge by up to half a point.
// `anew`: from that turn on, and in another size, it takes the game's place all the same.
// In a close map a slow edge would go by whole points on a grid that turns with the light.
// On the game's grid, which is counted from the middle of the world, the points pass below it at each step and the edge glides, as it does in the
// game: evenly near that middle, in steps of part of a point far away from it.
// false: too far apart, or no map to go on from. Then `clip` stays as it was.
bool follow_sun(float* clip, const float* kept, uint32_t edge, float step, bool anew) {
    const auto row = [](const float* m, int i) { return Vec{m[4*i], m[4*i+1], m[4*i+2]}; };
    const auto middle = [&](const float* m) {
        // The rows need not be at right angles: solve for the point in the middle of the square and of the depths.
        const Vec a = row(m, 0), b = row(m, 1), c = row(m, 2), bc = cross(b, c), ca = cross(c, a), ab = cross(a, b);
        const float whole = dot(a, bc);
        Vec at;
        for (int k = 0; k < 3; ++k) at[k] = (-m[3] * bc[k] - m[7] * ca[k] + (0.5f - m[11]) * ab[k]) / whole;
        return at;
    };
    // The way of the light. The rows of a map hundreds of metres wide are short, and their product shorter than what `unit` takes for nothing.
    const auto way = [&](const float* m) { return unit(cross(unit(row(m, 0)), unit(row(m, 1)))); };
    const Vec from = way(kept), to = way(clip);
    const Vec axis = cross(from, to);
    const float sine = std::sqrt(dot(axis, axis)), cosine = dot(from, to);
    if (!(cosine > 0.9998f)) return false;    // about a degree
    // Nor does a close map of another size go on: it is drawn anew in any case, and the kept offset in its points would lie beside the game's grid.
    const auto resized = [&](int i) {
        const Vec old = row(kept, i), fresh = row(clip, i);
        return !(std::abs(dot(fresh, fresh) / dot(old, old) - 1) <= 2e-5f);    // from there on it counts as another map (`refit`)
    };
    if (anew && (sine >= step || resized(0) || resized(1))) return false;
    const Vec was = middle(kept), now = middle(clip);
    if (!std::isfinite(dot(was, was) + dot(now, now))) return false;
    for (int i = 0; i < 3; ++i) {
        const Vec old = row(kept, i), fresh = row(clip, i);
        const float scale = std::sqrt(dot(fresh, fresh) / dot(old, old));
        Vec turned = old;
        if (sine >= step) {
            const Vec aside = cross(axis, old);
            const float along = dot(axis, old) / (1 + cosine);
            for (int k = 0; k < 3; ++k) turned[k] = old[k] * cosine + aside[k] + axis[k] * along;
        }
        float moved = 0;
        for (int k = 0; k < 3; ++k) {
            turned[k] *= scale;
            moved += turned[k] * (now[k] - was[k]);
        }
        if (i < 2) moved = std::round(moved * (edge * 0.5f)) / (edge * 0.5f);
        std::memcpy(clip + 4*i, turned.data(), 3 * sizeof(float));
        clip[4*i + 3] = (i == 2 ? 0.5f : 0) - dot(turned, was) - moved;
    }
    return true;
}

// Intersect three 1D masks in the shader. Storage grows with the sum of the grid dimensions.
// One bit per light, so even 256 coincident lamps fit without overflowing a tile list.
constexpr int kColumns = 32, kRows = 18, kSlices = 32;
struct LocalGrid {
    LocalLight lights[kMaxLocalLights];
    uint32_t mask[kColumns + kRows + kSlices][8];
};
static_assert(sizeof(LocalLight) == 160 && offsetof(LocalLight, gains) == 144 && offsetof(LocalLight, kind) == 60 && kMaxLocalLights == 8 * 32);

// order: which of the light's lamps each one in the grid is.
uint32_t bin_lights(const FrameUniforms& frame, const Light& light, LocalGrid& grid, uint16_t* order) {
    // Upload memory can be write-combined. Accumulate in ordinary memory so no
    // read-modify-write goes across the bus, then stream the finished masks.
    decltype(grid.mask) mask{};
    uint32_t count = 0;
    const auto* w = frame.clip + 12;
    const auto norm = [](const float* a) { return std::sqrt(a[0]*a[0] + a[1]*a[1] + a[2]*a[2]); };
    const float lengths[] = {norm(frame.clip), norm(frame.clip + 4), norm(w)};
    for (uint16_t number = 0; number < std::min<size_t>(light.local.size(), 65535) && count < kMaxLocalLights; ++number) {
        const LocalLight l = light.local[number];
        const auto project = [&](const float* a) {
            return a[0]*l.position[0] + a[1]*l.position[1] + a[2]*l.position[2] + a[3];
        };
        // A box reaches beyond its range by half its size. The light of the others ends at their range from the middle.
        const float reach = l.radius + (l.kind != LocalKind::Box ? 0.0f : std::sqrt(l.half_width*l.half_width + l.half_height*l.half_height));
        const float depth = project(w), extent = lengths[2] * reach;
        const float front = depth - extent, back = depth + extent;
        if (!(l.radius > 0 && back > 0) || !std::isfinite(front) || !std::isfinite(back)) continue;
        // Bound numerator and W independently. When the sphere straddles the eye, the
        // conservative bound extends to the screen edge on the side facing the light.
        int low[3], high[3];
        const auto axis = [&](int j, int size) {
            const float mid = project(frame.clip + 4*j) * (j == 1 ? frame.jitter[3] : 1);
            const float radius = lengths[j] * reach;
            if (!std::isfinite(mid) || !std::isfinite(radius)) return false;
            const float near_w = std::max(front, 1e-8f);
            const float a = (mid - radius) / (mid < radius ? near_w : back);
            const float b = (mid + radius) / (mid > -radius ? near_w : back);
            if (a > 1 || b < -1) return false;
            const auto index = [&](float x) { return std::min(size - 1, int((std::clamp(x, -1.0f, 1.0f) + 1) * (0.5f * size))); };
            low[j] = index(a);
            high[j] = index(b);
            return true;
        };
        if (!axis(0, kColumns) || !axis(1, kRows)) continue;
        low[2] = int(std::clamp(front * 0.5f, 0.0f, float(kSlices - 1)));
        high[2] = int(std::min(back * 0.5f, float(kSlices - 1)));
        const int offsets[] = {0, kColumns, kColumns + kRows};
        for (int j = 0; j < 3; ++j)
            for (int i = low[j]; i <= high[j]; ++i)
                mask[offsets[j] + i][count / 32] |= 1u << (count % 32);
        order[count] = number;
        grid.lights[count++] = l;
    }
    std::memcpy(grid.mask, mask, sizeof mask);
    return count;
}

void write_buffer(VkDevice d, VkDescriptorSet set, VkDescriptorType type, const gfx::Buffer& buffer, uint32_t binding = 0) {
    const VkDescriptorBufferInfo bi = {buffer.buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = type;
    w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
}
}  // namespace

bool Lighting::init(const Shared& shared) {
    shared_ = &shared;
    gfx::Device& dev = *shared.dev;
    VkDevice d = dev.device();
    constexpr auto sample = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    constexpr auto uniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    constexpr auto meter = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT, sun = meter | VK_SHADER_STAGE_VERTEX_BIT;   // sun: also the corners of smoke. 3 and 10 only because one update fills 1 to 5, and one 10 and 11: these must have the same stages
    layout_ = make_set_layout(d, {{0, uniform, 1, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                  {1, sample, 1, sun, nullptr},
                                  {2, sample, 1, sun, nullptr},
                                  {3, sample, 1, sun, nullptr},
                                  {4, sample, 1, sun, nullptr},
                                  {5, sample, 1, sun, nullptr},
                                  {6, storage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {7, sample, kRoomCubes, meter, nullptr},
                                  {8, storage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {10, sample, 1, sun, nullptr},
                                  {11, sample, 1, sun, nullptr},
                                  {12, sample, 1, meter, nullptr},
                                  {13, storage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {14, sample, 1, sun, nullptr},
                                  {15, storage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {16, sample, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {17, storage, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    if (!layout_ || !sets_.init(d, layout_, {{uniform, 1}, {sample, 10 + kRoomCubes}, {storage, 5}}, 3 * kSlots)) return false;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.minFilter = si.magFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;   // rough surfaces mirror a cube's small levels
    si.maxLod = VK_LOD_CLAMP_NONE;
    probe_sampler_ = make_sampler(d, si);
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.maxLod = 0;
    gfx::ImageDesc cube;
    cube.name = "own empty probe";
    cube.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    cube.array_layers = 6;
    if (!probe_sampler_ || dev.create_image(cube, &empty_cube_) != VK_SUCCESS) return false;
    cube.name = "own dome weights";
    cube.width = cube.height = Dome::edge;
    cube.format = VK_FORMAT_R8G8_UNORM;
    cube.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (dev.create_image(cube, &dome_) != VK_SUCCESS) return false;
    gfx::ImageDesc mask;
    mask.name = "own empty cloud mask";
    if (dev.create_image(mask, &empty_mask_) != VK_SUCCESS) return false;
    VkSamplerCreateInfo plain = si;      // for depths that a shader compares by itself. It gathers them, which needs no filter
    plain.minFilter = plain.magFilter = VK_FILTER_NEAREST;
    depth_sampler_ = make_sampler(d, plain);
    if (!depth_sampler_) return false;
    constexpr auto image = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bounds_layout_ = make_set_layout(d, {{0, sample, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, {1, image, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}});
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Level) + 4};
    if (!bounds_layout_ || !bounds_sets_.init(d, bounds_layout_, {{sample, 1}, {image, 1}}, kSlots * kBounds)) return false;
    bounds_pipe_layout_ = make_pipeline_layout(d, {bounds_layout_}, &push);
    bounds_pipe_ = create_pipeline(d, bounds_pipe_layout_, LocalModule(d, kSunBoundsComp, sizeof kSunBoundsComp), "the bounds of the sun's maps");
    if (!bounds_pipe_) return false;
    if (!lamps_.init(shared)) return false;
    // Even when the first view has no sun, all sampled descriptors must be valid.
    maps_ = std::make_shared<SunMaps>(dev);
    far_ = std::make_shared<FarMaps>(dev);
    if (!maps_->create(1) || !far_->create(1, 0)) return false;
    for (uint32_t i = 0; i < kSlots; ++i) {
        if (dev.create_buffer(sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &uniforms_[i], "own light") != VK_SUCCESS ||
            !uniforms_[i].mapped) return false;
        write_buffer(d, sets_[i], uniform, uniforms_[i]);
        auto& b = meter_uniforms_[i];
        if (dev.create_buffer(sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "fixed meter light") != VK_SUCCESS ||
            !b.mapped) return false;
        write_buffer(d, sets_[2 * kSlots + i], uniform, b);
        if (dev.create_buffer(sizeof(LocalGrid), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &local_[i], "own local lights") != VK_SUCCESS ||
            !local_[i].mapped) return false;
        write_buffer(d, sets_[i], storage, local_[i], 6);
        if (dev.create_buffer(sizeof(CapsuleGrid), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &capsules_[i], "own capsule shadows") != VK_SUCCESS ||
            !capsules_[i].mapped) return false;
        write_buffer(d, sets_[i], storage, capsules_[i], 8);
        if (dev.create_buffer(sizeof(Dome::rg), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &dome_upload_[i],
                              "own dome weights") != VK_SUCCESS || !dome_upload_[i].mapped) return false;
        const VkDescriptorImageInfo info = {probe_sampler_, dome_.view, kRead};
        const VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[i], 10, 0, 1,
                                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info, nullptr, nullptr};
        vkUpdateDescriptorSets(d, 1, &write, 0, nullptr);
    }
    return true;
}

// The nearest maps separate the still world and the moving overlay.
bool Lighting::SunMaps::create(uint32_t size) {
    edge = size;
    gfx::ImageDesc id;
    id.format = kShadowFormat;
    id.width = id.height = size;
    for (unsigned j = 0; j < 2; ++j) {
        auto& cascade = cascades[j];
        std::string why;
        id.name = "own static sun shadow";
        id.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (dev.create_image(id, &cascade.still, &why) != VK_SUCCESS) {
            NXLOG_W("own", "static sun shadow: %s", why.c_str());
            return false;
        }
        id.name = "own live sun shadow";
        id.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (dev.create_image(id, &cascade.live, &why) != VK_SUCCESS) {
            NXLOG_W("own", "sun shadow: %s", why.c_str());
            return false;
        }
    }
    gfx::ImageDesc b;
    b.name = "own bounds of the sun shadows";
    b.format = VK_FORMAT_R32_UINT;
    b.width = b.height = (size + 7) / 8;
    b.array_layers = kBounds;
    b.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    std::string why;
    if (dev.create_image(b, &bounds, &why) != VK_SUCCESS) {
        NXLOG_W("own", "bounds of the sun shadows: %s", why.c_str());
        return false;
    }
    VkImageViewCreateInfo five = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    five.image = bounds.image;
    five.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    five.format = b.format;
    five.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 5};
    if (!make_view(dev.device(), five, &bounds_view)) return false;
    return true;
}

// Farther away draw the whole layer on its turn, including any people
// that passed that view's size test. A two-map view binds one empty texel.
bool Lighting::FarMaps::create(uint32_t size, uint32_t layers_wanted) {
    const VkDevice d = dev.device();
    edge = size;
    count = layers_wanted;
    gfx::ImageDesc id;
    id.format = kShadowFormat;
    id.width = id.height = size;
    id.name = "own distant sun shadows";
    id.array_layers = std::max(1u, count);
    id.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    std::string why;
    if (dev.create_image(id, &image, &why) != VK_SUCCESS) {
        NXLOG_W("own", "distant sun shadows: %s", why.c_str());
        return false;
    }
    VkImageViewCreateInfo v = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    v.image = image.image;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    v.format = kShadowFormat;
    v.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, id.array_layers};
    if (!make_view(d, v, &view)) return false;
    v.viewType = VK_IMAGE_VIEW_TYPE_2D;
    v.subresourceRange.layerCount = 1;
    for (uint32_t i = 0; i < count; ++i) {
        v.subresourceRange.baseArrayLayer = i;
        if (!make_view(d, v, &layers[i])) return false;
    }
    return true;
}

Lighting::FarMaps::~FarMaps() {
    const VkDevice d = dev.device();
    if (view) vkDestroyImageView(d, view, nullptr);
    for (auto& layer : layers) {
        if (layer) vkDestroyImageView(d, layer, nullptr);
    }
    if (image) dev.destroy_image(image);
}

Lighting::SunMaps::~SunMaps() {
    if (bounds_view) vkDestroyImageView(dev.device(), bounds_view, nullptr);
    if (bounds) dev.destroy_image(bounds);
    for (auto& cascade : cascades) {
        if (cascade.still) dev.destroy_image(cascade.still);
        if (cascade.live) dev.destroy_image(cascade.live);
        if (cascade.scenery) dev.destroy_image(cascade.scenery);
    }
}

// As many distant layers of this size as there is memory for. What is in
// use stays if that is all.
std::shared_ptr<Lighting::FarMaps> Lighting::far_maps(uint32_t size, uint32_t count) {
    for (;; --count) {
        if (far_->count == count && (!count || far_->edge == size)) return far_;
        auto fresh = std::make_shared<FarMaps>(*shared_->dev);
        if (fresh->create(count ? size : 1, count)) return fresh;
        if (!count) return {};
    }
}

// The camera's shadow constants contain the reciprocal of its configured
// size, after the game's own choice and any live shadow_size override.
void Lighting::select_maps(Context& c) {
    const auto& world = *c.scene->world;
    const float texel = world.sun.texel[0];
    const bool valid = texel >= 1.0f / 8192 && texel <= 1.0f / 512;
    uint32_t requested = valid ? static_cast<uint32_t>(std::round(1.0f / texel)) : kFallbackEdge;
    // Add whole texels on both sides of the cached square. Stretching
    // the inner image over that margin breaks shadows of ropes and rails.
    const uint32_t inner = requested;
    if (world.sun.count >= 2) requested += 2 * ((3 * requested + 31) / 32);
    if (!world.sun_shadows) requested = 1;
    uint32_t far_count = world.sun_shadows && world.sun.count > 2 && world.sun.count <= 5 ? world.sun.count - 2 : 0u;
    // The number of maps changes with the kind of view, often at every cut.
    // Spare layers stay for as long as the views have a sun.
    if (world.sun_shadows) far_count = std::max(far_count, requested_far_);
    // A missing layout or a cut to an indoor view can be very brief.
    // Keep enough storage for either view until the smaller request lasts.
    if (requested < requested_edge_ || far_count < requested_far_) {
        const unsigned grace = valid && world.sun_shadows ? 4 : 120;
        if (++smaller_frames_ < grace) {
            requested = std::max(requested, requested_edge_);
            far_count = std::max(far_count, requested_far_);
        }
    } else smaller_frames_ = 0;
    if (requested_edge_ != requested || requested_far_ != far_count || (retry_maps_ && c.number >= retry_maps_)) {
        retry_maps_ = smaller_frames_ = 0;
        requested_far_ = far_count;
        requested_edge_ = requested;
        // The longest ranges go before the size does. Another number of
        // distant layers leaves the closest maps and their pictures alone.
        for (uint32_t size = requested;; size = std::max(512u, size / 2)) {
            auto closest = maps_;
            if (closest->edge != size) {
                closest = std::make_shared<SunMaps>(*shared_->dev);
                if (!closest->create(size)) closest.reset();
            }
            auto distant = closest ? far_maps(size, far_count) : nullptr;
            if (distant && (distant->count || !far_count || size <= 512)) {
                maps_ = std::move(closest);
                far_ = std::move(distant);
                break;
            }
            if (size <= 512) break;
        }
        if (maps_->edge != requested || far_->count != far_count) {
            retry_maps_ = c.number + kPipelineRetry;
            NXLOG_W("own", "sun maps: requested %u with %u distant, allocation failed, using %u with %u (1 disables shadows)",
                    requested, far_count, maps_->edge, far_->count);
        } else if (requested > 1)
            NXLOG_I("own", "sun maps: %u per side, %u including the cache margin, %u distant%s", inner, requested, far_count,
                    valid ? "" : " (no active size, fallback)");
    }
    if (bound_far_[c.slot] != far_) {
        const VkDescriptorImageInfo far_image{depth_sampler_, far_->view, kRead};
        const VkWriteDescriptorSet shadow{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], 11, 0, 1,
                                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &far_image, nullptr, nullptr};
        vkUpdateDescriptorSets(shared_->dev->device(), 1, &shadow, 0, nullptr);
        bound_far_[c.slot] = far_;
    }
    if (bound_[c.slot] == maps_) return;
    bind_bounds(sets_[c.slot], maps_->bounds_view);
    for (uint32_t j = 0; j < 2; ++j) bind_map(c.slot, j, false);
    bound_[c.slot] = maps_;
}

void Lighting::bind_bounds(VkDescriptorSet set, VkImageView view) {
    const VkDescriptorImageInfo info{depth_sampler_, view, VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 14, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &info, nullptr, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
}

// Measures again the maps whose depths have changed since the last time. A map with moving things changes in every frame.
void Lighting::measure_bounds(Context& c, const std::array<Bounded, kBounds>& wanted, const float (*level)[4]) {
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    info.memoryBarrierCount = 1;
    info.pMemoryBarriers = &b;
    const uint32_t groups = (maps_->edge + 63) / 64;
    bool any = false;
    for (uint32_t i = 0; i < kBounds; ++i) {
        if (!wanted[i].from || wanted[i] == maps_->bounded[i]) continue;
        maps_->bounded[i] = wanted[i];
        if (!any) {                    // earlier frames read the image
            b.srcStageMask = kSample;
            b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            b.dstStageMask = kCompute;
            b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            vkCmdPipelineBarrier2(c.cb, &info);
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, bounds_pipe_);
            any = true;
        }
        const VkDescriptorSet set = bounds_sets_[c.slot * kBounds + i];
        const VkDescriptorImageInfo from{depth_sampler_, wanted[i].from, kRead}, to{VK_NULL_HANDLE, maps_->bounds.view, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet w[] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &to, nullptr, nullptr}};
        vkUpdateDescriptorSets(shared_->dev->device(), 2, w, 0, nullptr);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, bounds_pipe_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(c.cb, bounds_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Level), level[i < 5 ? i : i - 5]);
        vkCmdPushConstants(c.cb, bounds_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, sizeof(Level), 4, &i);
        vkCmdDispatch(c.cb, groups, groups, 1);
    }
    if (!any) return;
    b.srcStageMask = kCompute;
    b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    b.dstStageMask = kSample;
    b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    vkCmdPipelineBarrier2(c.cb, &info);
}

void Lighting::bind_map(uint32_t slot, uint32_t index, bool live) {
    auto& cascade = maps_->cascades[index];
    const VkDescriptorImageInfo image = {depth_sampler_, live ? cascade.live.view : cascade.still.view, kRead};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sets_[slot];
    w.dstBinding = index + 1;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &image;
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
    cascade.live_bound[slot] = live;
}

// The same layout and frame data for both receivers. Only the two near depths differ.
void Lighting::bind_people(Context& c, const std::array<VkImageView, 2>& maps) {
    c.people_light = sets_[kSlots + c.slot];
    constexpr struct { uint32_t binding, count; } bindings[] = {
        {0, 1}, {3, 3}, {6, 1}, {7, kRoomCubes}, {8, 1}, {10, 2}, {12, 1}, {13, 1}, {15, 1}, {16, 1}, {17, 1}
    };
    VkCopyDescriptorSet copies[std::size(bindings)]{};
    for (size_t i = 0; i < std::size(bindings); ++i) {
        const auto [binding, n] = bindings[i];
        auto& x = copies[i];
        x.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
        x.srcSet = sets_[c.slot];
        x.dstSet = c.people_light;
        x.srcBinding = x.dstBinding = binding;
        x.descriptorCount = n;
    }
    VkDescriptorImageInfo images[] = {{depth_sampler_, maps[0], kRead}, {depth_sampler_, maps[1], kRead}};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = c.people_light;
    w.dstBinding = 1;
    w.descriptorCount = 2;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = images;
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, static_cast<uint32_t>(std::size(copies)), copies);
    bind_bounds(c.people_light, maps_->bounds.view);
}

// Keep the same immutable cube for all readers. A slot only stages bytes on a
// change. A discarded recording must repeat its upload, even with the same source.
void Lighting::prepare_dome(Context& c, const Light& light) {
    if (dome_ready_ && dome_source_ == light.dome) return;
    auto& b = dome_upload_[c.slot];
    if (light.dome) std::memcpy(b.mapped, light.dome->rg.data(), light.dome->rg.size());
    else std::memset(b.mapped, 128, sizeof(Dome::rg));  // neutral binding, analytic hemisphere fallback in the shader
    shared_->dev->flush_buffer(b);
    image_barrier(c.cb, dome_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kDest,
                  kSample | kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6};
    copy.imageExtent = {Dome::edge, Dome::edge, 1};
    vkCmdCopyBufferToImage(c.cb, b.buffer, dome_.image, kDest, 1, &copy);
    image_barrier(c.cb, dome_.image, VK_IMAGE_ASPECT_COLOR_BIT, kDest, kRead,
                  kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
    dome_source_ = light.dome;
    dome_ready_ = true;
    ++dome_changes_;
}

VkImageView Lighting::dome(Context& c, const Light& light) {
    prepare_dome(c, light);
    return dome_.view;
}

void Lighting::discard() {
    lamps_.discard();
    if (!maps_) return;
    maps_->ready = false;
    maps_->bounded = {};
    far_->ready = false;
    dome_ready_ = false;
    cube_ready_ = false;
    for (uint32_t i = 0; i < kMaps; ++i) {
        auto& map = cascade_of(i);
        map.last_draw = map.retry_at = map.retry_delay = map.casters = 0;
        map.readable = false;
    }
}

void Lighting::shutdown(const Shared& shared) {
    gfx::Device& dev = *shared.dev;
    VkDevice d = dev.device();
    sets_.shutdown(d);
    lamps_.shutdown();
    far_maps_ = far_draws_ = 0;
    drop(d, layout_);
    drop(d, depth_sampler_);
    drop(d, probe_sampler_);
    bounds_sets_.shutdown(d);
    drop(d, bounds_pipe_);
    drop(d, bounds_pipe_layout_);
    drop(d, bounds_layout_);
    for (auto& b : dome_upload_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    if (dome_) dev.destroy_image(dome_);
    dome_ = {};
    dome_source_.reset();
    dome_ready_ = false;
    if (empty_cube_) dev.destroy_image(empty_cube_);
    empty_cube_ = {};
    if (empty_mask_) dev.destroy_image(empty_mask_);
    empty_mask_ = {};
    cube_ready_ = false;
    for (auto& maps : bound_) maps.reset();
    maps_.reset();
    for (auto& maps : bound_far_) maps.reset();
    far_.reset();
    last_fits_ = {};
    turn_ = 0;
    requested_edge_ = requested_far_ = smaller_frames_ = 0;
    retry_maps_ = 0;
    if (personal_) dev.destroy_image(personal_);
    personal_ = {};
    last_sizes_ = {};
    personal_retry_at_ = personal_delay_ = personal_failed_ = personal_waits_ = 0;
    self_maps_ = self_draws_ = 0;
    scenery_failed_ = scenery_waits_ = 0;
    for (auto& b : capsules_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    for (auto& b : local_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    for (auto& b : meter_uniforms_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    for (auto& b : uniforms_) {
        if (b) dev.destroy_buffer(b);
        b = {};
    }
    last_light_.reset();
    last_read_ = 0;
    shared_ = nullptr;
}

// A refreshed layer can be written while the other layers stay readable.
static void depth_layout(VkCommandBuffer cb, VkImage image, uint32_t layer, VkImageLayout from, VkImageLayout to,
                         VkPipelineStageFlags2 src, VkAccessFlags2 writes, VkPipelineStageFlags2 dst, VkAccessFlags2 access) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src;
    b.srcAccessMask = writes;
    b.dstStageMask = dst;
    b.dstAccessMask = access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1};
    VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &d);
}

void Lighting::render(Context& c, uint32_t index, bool moving, bool people, VkImageView target) {
    const uint32_t edge = maps_->edge;
    Cascade& cascade = cascade_of(index);
    const VkCommandBuffer cb = c.cb;
    const uint32_t layer = index >= 2 ? index - 2 : 0;
    const VkImage still = index >= 2 ? far_->image.image : cascade.still.image;
    // Earlier frames could have sampled the static image directly or copied it.
    if (!moving)
        depth_layout(cb, still, layer, VK_IMAGE_LAYOUT_UNDEFINED, kWrite,
                      kSample | kCopy | kTests, kDepthWrite, kTests, kDepthAccess);
    VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = moving ? target : index >= 2 ? far_->layers[layer] : cascade.still.view;
    depth.imageLayout = kWrite;
    depth.loadOp = moving ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = {edge, edge};
    ri.layerCount = 1;
    ri.pDepthAttachment = &depth;
    vkCmdBeginRendering(cb, &ri);
    const VkViewport viewport = {0, 0, float(edge), float(edge), 0, 1};
    ShadowView view{cascade.clip, kShadowFormat, index, edge, moving, shared_->dev->features().depth_clamp, people};
    for (size_t i = 0; i < parts_.size(); ++i) {
        const auto& p = parts_[i];
        const bool live = people ? p.people : p.moving;
        const bool base = moving ? live : p.still != 0;
        const bool scenery = index >= 2 && p.moving;
        const bool figures = index >= 2 && p.people && c.scene->world->people_cast;
        if (!base && !scenery && !figures) continue;
        vkCmdSetViewport(cb, 0, 1, &viewport);
        vkCmdSetScissor(cb, 0, 1, &ri.renderArea);
        if (base) c.parts[i]->draw_shadow(c, view);
        if (scenery || figures) {
            auto motion = view;
            motion.moving = true;
            if (scenery) c.parts[i]->draw_shadow(c, motion);
            motion.people = true;
            if (figures) c.parts[i]->draw_shadow(c, motion);
        }
    }
    vkCmdEndRendering(cb);
    if (!moving) {
        depth_layout(cb, still, layer, kWrite, kRead, kTests, kDepthWrite, kSample | kCopy,
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        cascade.readable = true;
        ++c.stats.shadow_maps;
    }
}

void Lighting::update_live(Context& c, uint32_t index, const gfx::Image& base, const gfx::Image& target, bool people) {
    const VkCommandBuffer cb = c.cb;
    const VkImage live = target.image;
    // The maps are shared across frames on the graphics queue. Wait for earlier sampling before discarding the live depths.
    depth_layout(cb, live, 0, VK_IMAGE_LAYOUT_UNDEFINED, kDest, kSample | kTests | kCopy,
                  kDepthWrite | VK_ACCESS_2_TRANSFER_WRITE_BIT, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    depth_layout(cb, base.image, 0, kRead, kSource, kSample | kTests | kCopy,
                  kDepthWrite | VK_ACCESS_2_TRANSFER_WRITE_BIT, kCopy, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkImageCopy copy = {};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    copy.extent = {maps_->edge, maps_->edge, 1};
    vkCmdCopyImage(cb, base.image, kSource, live, kDest, 1, &copy);
    depth_layout(cb, base.image, 0, kSource, kRead, kCopy, VK_ACCESS_2_TRANSFER_READ_BIT,
                  kSample | kCopy, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    depth_layout(cb, live, 0, kDest, kWrite, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kTests, kDepthAccess);
    render(c, index, true, people, target.view);
    depth_layout(cb, live, 0, kWrite, kRead, kCopy | kTests,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT | kDepthWrite, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    ++c.stats.shadow_copies;
}

// Select once on the renderer's copy. Even parts that prepare their surface
// parameters before the lighting descriptors need this frame's exposure.
void Lighting::select_light(FrameScene& scene, uint64_t number) {
    if (scene.light) {
        last_light_ = scene.light;
        last_read_ = number;
        return;
    }
    if (scene.marks().any() || number - last_read_ > 4) last_light_.reset();
    scene.light = last_light_;
    ++(scene.light ? reused_ : defaults_);
}

void Lighting::prepare(Context& c) {
    select_maps(c);
    const uint32_t edge = maps_->edge;
    const Light standard;
    const bool have_light = c.scene->light != nullptr;
    const Light& l = have_light ? *c.scene->light : standard;
    LightingUniforms u = {};
    if (l.dome) ++dome_frames_;
    else {
        for (int j = 0; j < 3; ++j)
            if (l.sky_color[j] > 0 || l.ground_color[j] > 0) { ++dome_missing_; break; }
    }
    prepare_dome(c, l);
    // With a buffer its numbers are valid by the first draw: the light at one place is measured before it, also in
    // the first picture and after a cut; by the picture it is the last picture's. Without one: the estimate.
    const bool relative = std::any_of(l.local.begin(), l.local.end(), [](const auto& v) { return v.relative > 0; });
    const bool measured = (relative || c.land_mask) && c.exposure_buffer;
    const float fixed = c.scene->effects && c.exposure_aim > 0 ? c.exposure_aim : surface_exposure(c);
    u.fallback[1][3] = measured ? -fixed : fixed;
    if (measured) {
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.memoryBarrierCount = 1;
        dep.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(c.cb, &dep);
    }
    // Even an unexecuted shader branch needs a valid binding. Without a
    // measurement bind a valid storage range which the shader never reads.
    const VkDescriptorBufferInfo info{measured ? c.exposure_buffer : local_[c.slot].buffer, 0, 6 * sizeof(float)};
    u.fallback[0][3] = l.dome ? 1.0f : 0.0f;
    std::memcpy(u.sun_direction, l.sun_direction, sizeof l.sun_direction);
    std::memcpy(u.sun_color, l.sun_color, sizeof l.sun_color);
    std::memcpy(u.sky_color, l.sky_color, sizeof l.sky_color);
    std::memcpy(u.ground_color, l.ground_color, sizeof l.ground_color);
    uint16_t order[kMaxLocalLights];
    uint32_t lit = 0;
    if (!l.local.empty()) {
        auto& buffer = local_[c.slot];
        lit = bin_lights(*c.uniforms, l, *static_cast<LocalGrid*>(buffer.mapped), order);
        u.sun_direction[3] = static_cast<float>((lit + 31) / 32);
        shared_->dev->flush_buffer(buffer);
    }
    lamps_.prepare(c, l, order, lit);
    // The scenery that has one of the two reads both lists, so an empty one stands in.
    const VkDescriptorBufferInfo marks = c.mark_buffer ? VkDescriptorBufferInfo{c.mark_buffer->buffer, 0, VK_WHOLE_SIZE} : lamps_.no_marks();
    const VkDescriptorBufferInfo lamps = lamps_.lamps(c);
    const VkDescriptorImageInfo lamp_maps = lamps_.maps();
    const auto write = [&](uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* image, const VkDescriptorBufferInfo* buffer) {
        return VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], binding, 0, 1, type, image, buffer, nullptr};
    };
    const VkWriteDescriptorSet writes[] = {write(13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &info), write(15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &marks),
                                           write(16, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lamp_maps, nullptr), write(17, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lamps)};
    vkUpdateDescriptorSets(shared_->dev->device(), static_cast<uint32_t>(std::size(writes)), writes, 0, nullptr);
    if (!c.scene->world->capsules.empty()) {
        auto& buffer = capsules_[c.slot];
        const auto count = bin_capsules(c.uniforms->clip, c.uniforms->jitter[3], c.scene->world->capsules, *static_cast<CapsuleGrid*>(buffer.mapped));
        u.mirror[1] = static_cast<float>(count);
        if (count) shared_->dev->flush_buffer(buffer);
    }
    const auto probe = shared_->cube(l.irradiance);
    if (!cube_ready_) {
        image_barrier(c.cb, empty_cube_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kRead,
                      kSample, 0, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
        image_barrier(c.cb, empty_mask_.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kRead,
                      kSample, 0, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        cube_ready_ = true;
    }
    VkDescriptorImageInfo images[3] = {{probe_sampler_, probe ? probe : empty_cube_.view, kRead}};
    bool clouds = c.texture && l.cloud_amount > 0;
    for (unsigned j = 0; j < 2; ++j) {
        const auto mask = clouds && l.cloud_mask[j] ? c.texture(l.cloud_mask[j]).view : VK_NULL_HANDLE;
        images[j + 1] = {probe_sampler_, mask ? mask : empty_mask_.view, kRead};
        clouds &= mask != VK_NULL_HANDLE;
    }
    // The three consecutive bindings have identical descriptor types and stages.
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = sets_[c.slot];
    w.dstBinding = 3;
    w.descriptorCount = 3;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = images;
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
    // The light of the rooms. The whole place's cube stands in for one of a room's two that is not there yet, and a room with neither is left out.
    std::array<VkDescriptorImageInfo, kRoomCubes> cubes;
    cubes.fill({probe_sampler_, empty_cube_.view, kRead});
    const auto put_room = [](LightingUniforms::Room& room, const Surroundings::Box& b) {
        std::copy_n(b.center, 3, room.center);
        std::copy_n(b.half, 3, room.half);
        std::copy_n(b.fade_below, 3, room.below);
        std::copy_n(b.fade_above, 3, room.above);
        room.center[3] = b.weight[0];
        room.half[3] = b.weight[1];
        for (int i = 0; i < 2; ++i) std::copy_n(b.walls[i], 3, room.walls[i]);
        room.walls[0][3] = b.has_walls;
    };
    if (probe) {
        const Surroundings& s = l.surroundings;
        const auto find = [&](uint64_t cube) { return shared_->cube(cube); };
        const VkImageView whole = find(s.mirrored);
        if (whole) cubes[kRoomCubes - 1].imageView = whole;
        uint32_t count = 0;
        for (uint32_t i = 0; i < std::min(s.count, Surroundings::kMaxBoxes); ++i) {
            const Surroundings::Box& b = s.boxes[i];
            const VkImageView diffuse = find(b.diffuse), mirrored = whole ? find(b.mirrored) : VK_NULL_HANDLE;
            if (!diffuse || (whole && !mirrored)) ++rooms_missing_;
            if (!diffuse && !mirrored) continue;
            cubes[count].imageView = diffuse ? diffuse : probe;
            if (whole) cubes[Surroundings::kMaxBoxes + count].imageView = mirrored ? mirrored : whole;
            auto& room = u.rooms[count++];
            put_room(room, b);
        }
        u.mirror[3] = static_cast<float>(count);
        u.mirror[2] = whole ? 1.0f : 0.0f;
        rooms_ += count;
        mirrored_ += whole != VK_NULL_HANDLE;
    }
    w.dstBinding = 7;
    w.descriptorCount = kRoomCubes;
    w.pImageInfo = cubes.data();
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 0, nullptr);
    if (clouds) {
        ++clouds_;
        std::copy_n(l.wind, 2, u.rotation);
        std::copy_n(l.cloud_rotation, 2, u.rotation + 2);
        std::copy_n(l.cloud_period, 2, u.period);
        u.period[2] = l.cloud_offset;
        u.period[3] = l.cloud_inverse_size;
        u.fade[0] = l.cloud_amount;
        u.fade[1] = l.cloud_start;
        u.fade[2] = l.cloud_inverse_range;
        u.fade[3] = l.cloud_power;
    } else if (l.cloud_amount > 0) ++c.stats.textures_missing;
    if (probe) ++probes_;
    else if (l.environment) {
        ++missing_;
        // Guest snapshots lack GPU-written probes. Approximate diffuse sky by integrating the actual
        // sky ramp with a cosine weight. One neutral bounce keeps shaded walls lit without a fixed tint.
        Vec sky{};
        if (c.scene->effects) {
            const auto& ramp = c.scene->effects->sky.ramp;
            for (size_t j = 0; j < ramp.size() / 2; ++j) {
                const float step = 2.0f / static_cast<float>(ramp.size());
                const float y = 1 - (static_cast<float>(j) + 0.5f) * step;
                for (int k = 0; k < 3; ++k) sky[k] += std::max(0.0f, ramp[j][k]) * (2 * y * step);
            }
        }
        for (int k = 0; k < 3; ++k) {
            const float bounced = l.diffuse_albedo * l.sun_color[k] * std::max(0.0f, l.sun_direction[1]);
            u.fallback[0][k] = bounced + 3.14159265f * sky[k] * l.open_sky;
            u.fallback[1][k] = l.diffuse_albedo * bounced;
        }
    }
    u.sun_color[3] = probe ? 3.14159265f : 0;  // probe radiance to the scene's irradiance units (own_sky.h)
    std::memcpy(u.tint, l.shadow_tint, sizeof l.shadow_tint);
    std::memcpy(u.distant, l.distant_tint, sizeof l.distant_tint);
    std::memcpy(u.eye, c.uniforms->eye, sizeof u.eye);
    u.sky_color[3] = l.shadow_gain;
    u.ground_color[3] = l.distant_gain;
    u.tint[3] = std::max(l.shade_area, 0.01f);
    u.distant[3] = l.shade_start;
    u.eye[3] = l.shade_inverse_range;
    u.scale[3] = l.shade_power;
    u.scale[0] = c.scene->effects ? 1.0f : l.exposure;
    u.scale[2] = l.shadow_filter_radius / edge;
    u.mirror[0] = l.sun_mirror;
    u.through[0] = l.through_turned;
    u.through[1] = l.through_always;
    u.through[2] = l.through_shade;
    u.through[3] = l.through_bend;
    u.through_power[0] = l.through_power;
    u.through_power[1] = kGlowShown;
    u.through_power[2] = light_scale(c.scene->light);
    u.mirror_table = kMirrorTable;
    if (c.land_mask) {
        const LandLight& land = l.land;
        const float unit = std::exp2(-land.stops);
        std::copy_n(land.way, 3, u.land_way);
        u.land_way[3] = static_cast<float>(c.land_mask);
        std::copy_n(land.scale, 2, u.land_place);
        std::copy_n(land.shift, 2, u.land_place + 2);
        std::copy_n(land.strength, 4, u.land_strength);
        for (int j = 0; j < 3; ++j) {
            u.land_key[j] = land.color[j] * unit;
            u.land_around[j] = land.around[j] * (kDomePi * unit);
            u.land_tint[j] = land.tint[j] * land.tint_strength;
        }
        u.land_key[3] = 1 / std::max(land.tint_width, 0.01f);
        u.land_tint[3] = land.tint_strength > 0 ? 1.0f : 0.0f;
    }
    const Vec sun = unit({l.sun_direction[0], l.sun_direction[1], l.sun_direction[2]});
    const auto finite = [](const auto& a) { return std::all_of(std::begin(a), std::end(a), [](float v) { return std::isfinite(v); }); };
    const auto& world = *c.scene->world;
    // Keep the actor slot for the receiver. Only the size decision follows an
    // actor across frames, and never by slot. A cut discards that history.
    uint32_t mask = 0;
    Part* characters = nullptr;
    if (world.self_shadows && finite(c.uniforms->clip) && finite(c.uniforms->eye)) {
        for (const auto& part : c.parts)
            if (std::strcmp(part->name(), "characters") == 0) characters = part.get();
        if (characters) for (uint32_t j = 0; j < 16; ++j) {
            const auto& map = world.personal[j];
            if (!map.size || !(map.fade >= 0 && map.fade < 1) || !finite(map.clip)) continue;
            const ShadowView view{map.clip, kShadowFormat, 0, map.size, true, shared_->dev->features().depth_clamp, true, j + 1};
            if (characters->shadow_casters(c, view).people) mask |= 1u << j;
        }
    }
    std::array<Tile, 16> next_sizes{};
    constexpr uint32_t block = 1024;
    if (mask && c.number < personal_retry_at_) {
        ++personal_waits_;
        mask = 0;
    }
    if (mask && !personal_) {
        gfx::ImageDesc id;
        id.width = 4 * block;
        id.height = 3 * block;
        id.format = kShadowFormat;
        id.name = "own character self shadows";
        id.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (shared_->dev->create_image(id, &personal_) != VK_SUCCESS) {
            if (!personal_delay_) NXLOG_W("own", "cannot allocate personal shadow image, omitting self shadows");
            ++personal_failed_;
            personal_delay_ = std::clamp(2u * personal_delay_, 8u, 120u);
            personal_retry_at_ = c.number + personal_delay_;
            mask = 0;
        } else {
            personal_delay_ = 0;
            personal_retry_at_ = 0;
        }
    }
    if (mask) {
        image_barrier(c.cb, personal_.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kWrite, kSample | kTests, kDepthWrite, kTests, kDepthAccess);
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        depth.imageView = personal_.view;
        depth.imageLayout = kWrite;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = {4 * block, 3 * block};
        ri.layerCount = 1;
        ri.pDepthAttachment = &depth;
        const auto start = c.stats.shadow_draws;
        vkCmdBeginRendering(c.cb, &ri);
        uint32_t packed = 0;
        for (uint32_t j = 0; j < 16; ++j) {
            if (!(mask & (1u << j))) continue;
            const auto& map = world.personal[j];
            // Choose resolution only after clipping. Keep actor slot j for the
            // palette and receiver, even if somebody closer was entirely offscreen.
            const uint32_t tile = packed++;
            const auto divisor = [](uint32_t k) { return k == 0 ? 1u : k <= 5 ? 2u : 4u; };
            const uint32_t limit = std::min(2 * block, std::min(map.size, 2 * block) * divisor(j)) / divisor(tile);
            uint32_t tile_edge = limit;
            if (map.height > 0 && map.height <= 1 && map.width >= 0 && map.width <= 1 && c.extent.height) {
                // Our estimates for resolution, step and hysteresis. Use the
                // longer dimension of the finished picture, also for a mount.
                const float extent = std::max(map.height * c.extent.height, map.width * c.extent.width);
                const float need = 1.5f * extent / std::exp2(c.uniforms->jitter[2]);
                tile_edge = std::min(limit, 128u * static_cast<uint32_t>(std::ceil(need / 128)));
                if (map.actor && !c.scene->marks().any()) {
                    for (auto previous : last_sizes_) {
                        if (previous.actor == map.actor && previous.size <= limit &&
                            need > previous.size - 160.0f && need <= previous.size + 32.0f) tile_edge = previous.size;
                    }
                }
            }
            next_sizes[j] = {map.actor, tile_edge};
            const ShadowView view{map.clip, kShadowFormat, 0, tile_edge, true, shared_->dev->features().depth_clamp, true, j + 1};
            const uint32_t x = tile == 0 || tile == 5 ? 0 : tile < 5 ? (2 + (tile-1)%2) * block : block + (tile-6)%6 * (block/2);
            const uint32_t y = tile == 0 ? 0 : tile < 5 ? ((tile-1)/2) * block : 2 * block + (tile <= 5 ? 0 : (tile-6)/6 * (block/2));
            const VkViewport viewport{float(x), float(y), float(tile_edge), float(tile_edge), 0, 1};
            const VkClearRect rect{{{int32_t(x), int32_t(y)}, {tile_edge, tile_edge}}, 0, 1};
            VkClearAttachment clear{};
            clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            vkCmdClearAttachments(c.cb, 1, &clear, 1, &rect);
            vkCmdSetViewport(c.cb, 0, 1, &viewport);
            vkCmdSetScissor(c.cb, 0, 1, &rect.rect);
            characters->draw_shadow(c, view);
            auto& m = u.personal[j];
            std::memcpy(m.clip, map.clip, sizeof m.clip);
            m.tile[0] = float(x);
            m.tile[1] = float(y);
            m.tile[2] = float(tile_edge);
            m.tile[3] = map.fade;
            ++c.stats.personal_maps;
            // Match the native disk in metres down to half a texel. Below
            // that it reaches farther than the native one: budget for this
            // on the coarser axis at slope 2.
            const float short_row = std::min(std::hypot(m.clip[0], m.clip[1], m.clip[2]), std::hypot(m.clip[4], m.clip[5], m.clip[6]));
            const float density = std::hypot(m.clip[8], m.clip[9], m.clip[10]);
            const float allowance = map.depth > 0 ? map.depth * density : 1;
            const float radius = 2.0f * tile_edge / limit;
            const float extra = 1.25f * std::max(0.0f, 0.5f - radius) / tile_edge;
            m.filter[0] = 0.004f * allowance + (short_row > 0 ? 4.0f * density / short_row * extra : 0);
            m.filter[1] = c.temporal ? world.self_turn : 0;
            m.filter[2] = std::max(0.5f, radius);
        }
        vkCmdEndRendering(c.cb);
        image_barrier(c.cb, personal_.image, VK_IMAGE_ASPECT_DEPTH_BIT, kWrite, kRead, kTests, kDepthWrite, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        c.stats.personal_draws = c.stats.shadow_draws - start;
        self_maps_ += c.stats.personal_maps;
        self_draws_ += c.stats.personal_draws;
    }
    last_sizes_ = next_sizes;
    const VkDescriptorImageInfo self_depth = {depth_sampler_, mask ? personal_.view : maps_->cascades[0].still.view, kRead};
    const VkWriteDescriptorSet self_set{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets_[c.slot], 12, 0, 1,
                                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &self_depth, nullptr, nullptr};
    vkUpdateDescriptorSets(shared_->dev->device(), 1, &self_set, 0, nullptr);
    const auto sun_start = c.stats.shadow_draws;
    bool shadows = edge > 1 && world.sun_shadows && have_light && finite(c.uniforms->clip) && finite(c.uniforms->eye) && finite(l.shadow_radius) && std::isfinite(l.shadow_depth) &&
                   finite(sun) && l.shadow_strength > 0 && l.shadow_depth > 0 &&
                   l.shadow_radius[0] > 0 && l.shadow_radius[1] > l.shadow_radius[0] && dot(sun, sun) > 0 &&
                   (c.land_mask || l.sun_color[0] > 0 || l.sun_color[1] > 0 || l.sun_color[2] > 0);   // land in a light of its own keeps the shadow
    if (!maps_->ready) {
        image_barrier(c.cb, maps_->bounds.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                      kSample, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kBounds);
        maps_->ready = true;
    }
    if (!far_->ready) {
        image_barrier(c.cb, far_->image.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kRead,
                      kSample | kTests | kCopy, kDepthWrite | VK_ACCESS_2_TRANSFER_WRITE_BIT, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, std::max(1u, far_->count));
        far_->ready = true;
    }
    const bool fitted = world.sun.count >= 2 && world.sun.count <= kMaps;
    const unsigned count = fitted ? std::min<uint32_t>(world.sun.count, far_->count + 2) : 2;
    SunLayout fallback;
    if (shadows && fitted && world.sun.texel[0] == 0) {
        fallback = fallback_layout(*c.uniforms, sun, count, uint32_t(std::round(edge / ShadowView::padding())));
        fallback.turn = float(c.number % 64) * 5.588238f;
        shadows = fallback.count == count;
    }
    const auto& layout = fallback.count ? fallback : world.sun;
    // The receiver spheres always follow the view. Only the maps have
    // extra margin. In views that skip the first split the first
    // sphere can use most of that margin at the camera.
    float first_scale = 1;
    if (shadows && fitted) {
        std::memcpy(u.sphere, layout.sphere, sizeof u.sphere);
        u.splits[0] = float(count);
        u.splits[1] = layout.inverse_fade;
        u.splits[2] = layout.turn;
        u.splits[3] = c.temporal ? 1.0f : 0.0f;
    }
    // The view renews one distant map per frame, unless it asks for all of
    // them. A waiting one keeps its fit, its sphere and its casters, so a
    // new fit shows whose turn it was. While nothing moves we go on in the
    // same order. After a skipped frame several can be new.
    std::array<bool, kMaps> due;
    due.fill(true);
    const uint32_t first_turn = std::max(2u, world.sun.rotate_from);
    const uint32_t turns = first_turn < layout.count ? layout.count - first_turn : 0;
    if (shadows && fitted && turns > 1) {
        turn_ = (turn_ + 1) % turns;
        if (last_fits_.count == layout.count && !c.scene->marks().any()) {
            uint32_t renewed = 0, last = 0;
            for (uint32_t i = first_turn; i < layout.count; ++i) {
                due[i] = !std::equal(layout.clip[i], layout.clip[i] + 12, last_fits_.clip[i]) ||
                         (i < 4 && !std::equal(layout.sphere[i], layout.sphere[i] + 4, last_fits_.sphere[i]));
                if (due[i]) { ++renewed; last = i; }
            }
            if (renewed == 1) turn_ = last - first_turn;
            if (!renewed) due[first_turn + turn_] = true;
        }
    }
    if (shadows && fitted) last_fits_ = layout;
    else last_fits_.count = 0;
    // Validate all fits before touching any cached map.
    for (size_t i = 0; shadows && i < count; ++i) {
        if (fitted) {
            auto& m = u.maps[i];
            // The first sphere can start ahead of the eye. Its back shell
            // then meets no other map, especially with a skipped split.
            // Enclose the eye as well, keeping the original far extremity.
            Vec shift{};
            float padding = ShadowView::padding();
            if (!i) {
                auto& ball = u.sphere[0];
                const Vec back{u.eye[0]-ball[0], u.eye[1]-ball[1], u.eye[2]-ball[2]};
                const float distance = std::sqrt(dot(back, back));
                if (distance > ball[3] && ball[3] > 0) {
                    const float extra = (distance - ball[3]) * 0.5f;
                    first_scale += extra / ball[3];
                    padding = std::max(padding, std::ceil((first_scale + 0.012f) * 16) / 16);
                    for (int a = 0; a < 3; ++a) {
                        shift[a] = back[a] * (extra / distance);
                        ball[a] += shift[a];
                    }
                    ball[3] += extra;
                }
            }
            for (int j = 0; j < 12; ++j) {
                const float center = j == 11 ? 0.5f : 0;
                const auto* row = &layout.clip[i][j - j % 4];
                const float offset = j % 4 == 3 ? dot({row[0], row[1], row[2]}, shift) : 0;
                m.clip[j] = center + (layout.clip[i][j] - center - offset) / padding;
                if (j == 3 || j == 7) m.clip[j] = std::round(m.clip[j] * (edge * 0.5f)) / (edge * 0.5f);
            }
            const auto j = std::min<size_t>(i, 3);
            // A distant map goes by its own fit, so the light reaches it on its turn and never renews all of them in one frame.
            if (const auto& kept = cascade_of(static_cast<uint32_t>(i)); kept.last_draw && !c.scene->marks().any())
                (void)follow_sun(m.clip, kept.clip, edge, kSunSteps[i], i < 2);
            // Wider texels need the same allowance across the filter in
            // texels, even when memory pressure forced a smaller image.
            const float coarse = std::max(1.0f, 2048.0f * padding / edge);
            m.bias[0] = layout.normal[j] * coarse;
            m.bias[1] = layout.bias[j] * coarse / padding;
            m.bias[3] = 2.0f / edge;
            // The people's allowance is a depth of the place's own and does
            // not follow the map size. It is wide enough for the square of four points.
            if (i == 2 || i == 3) u.people_bias[i - 2] = layout.character_bias[i - 2] / padding;
        } else fit(*c.uniforms, l.shadow_radius[i], l.shadow_depth, sun, u.maps[i].clip, edge);
        shadows = finite(u.maps[i].clip);
        if (!shadows) u.maps[i] = {};
    }
    bool any = false, different = false;
    std::array<VkImageView, 2> before{};
    c.people_light = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < kMaps; ++i) {
        auto& cascade = cascade_of(i);
        auto& m = u.maps[i];
        bool moving = false;
        const bool distant = i >= 2;
        if (distant && (!shadows || i >= count)) {
            cascade.last_draw = 0;
            continue;
        }
        if (!distant) before[i] = cascade.still.view;
        if (shadows) {
            const float radius = distant ? 0 : l.shadow_radius[i];
            bool refit = c.scene->marks().any();
            float motion = 0;
            for (unsigned j = 0; j < 12; ++j) {
                const float delta = std::abs(cascade.clip[j] - m.clip[j]);
                if (j % 4 == 3) motion = std::max(motion, delta * (fitted && j == 11 ? 2 : 1));
                else if (!(delta <= std::abs(m.clip[j]) * 0.00001f + 1e-8f)) refit = true;
            }
            // Leave room for the filter and snapping. For a continuous pan
            // use 70% of the spare margin ahead, keeping 30% for reversals.
            const float share = i ? 1.0f : first_scale;
            const float slack = fitted ? std::max(0.0f, 1 - share / ShadowView::padding() - 0.012f) : 0.11f;
            const bool moved = refit || !(motion <= slack);
            const float wanted_x = m.clip[3], wanted_y = m.clip[7];
            if (fitted && cascade.last_draw && !refit && moved && motion <= 2 * slack) {
                const float ahead = 0.7f * slack / motion;
                for (int j : {3, 7, 11}) {
                    const float more = ahead * (m.clip[j] - cascade.clip[j]);
                    m.clip[j] += j == 11 ? more : std::round(more * (edge * 0.5f)) / (edge * 0.5f);   // whole points of the same grid
                }
            }
            // Cull and hash in the exact footprint being reused, including the camera margin.
            if (cascade.last_draw && !moved) std::memcpy(m.clip, cascade.clip, sizeof m.clip);
            if (fitted && i + 1 == count) {
                // Fade at the current, unpadded square even when reusing
                // a cached map or taking a step ahead of the camera.
                u.people_bias[2] = m.clip[3] - wanted_x;
                u.people_bias[3] = m.clip[7] - wanted_y;
                m.bias[2] = ShadowView::padding();
            }
            // Its casters wait for the turn too, unless this square needs a new fit.
            if (cascade.last_draw && !moved && !due[i]) {
                any = true;
                continue;
            }
            const ShadowView view{m.clip, kShadowFormat, i, edge, false, shared_->dev->features().depth_clamp};
            uint64_t casters = 0;
            bool still = false, people = false;
            parts_.clear();
            for (const auto& part : c.parts) {
                const bool skip = world.empty_sun_world && std::strcmp(part->name(), "world") == 0;
                const auto p = skip ? ShadowCasters{} : part->shadow_casters(c, view);
                parts_.push_back(p);
                moving |= p.moving;
                people |= p.people && world.people_cast;
                still |= p.still != 0;
                casters = (casters ^ p.still) * 1099511628211ull;
            }
            const bool active = moving || still || people;
            any |= active;
            // Alpha textures have a write generation. In-place mesh edits have no cheap serial, refresh
            // within 120 frames. Never postpone a changed list on its turn.
            const uint64_t age = c.number - cascade.last_draw;
            const bool changed = casters != cascade.casters || (distant && (moving || people || cascade.overlay));
            const bool retry = cascade.retry_at && c.number >= cascade.retry_at;
            const bool dirty = !cascade.last_draw || moved || changed || age >= 120 || retry;
            if (!active) {
                cascade.last_draw = 0;
                m = {};
            } else if (dirty) {
                std::memcpy(cascade.clip, m.clip, sizeof m.clip);
                c.shadow_retry = false;
                const auto first_draw = c.stats.shadow_draws;
                render(c, i, false);
                if (distant) {
                    ++far_maps_;
                    far_draws_ += c.stats.shadow_draws - first_draw;
                }
                cascade.last_draw = c.number;
                cascade.retry_delay = c.shadow_retry ? (retry ? std::min(2u * cascade.retry_delay, 120u) : 8u) : 0;
                cascade.retry_at = c.shadow_retry ? c.number + cascade.retry_delay : 0;
                cascade.casters = casters;
            }
            if (distant) {
                cascade.overlay = moving || people;
                continue;
            }
            // People see the maps before any people cast. Usually that is the cached world.
            // A second copy is needed only for a moving world caster in this same square.
            if (people && moving && !cascade.scenery && c.number < cascade.scenery_retry_at) {
                ++scenery_waits_;
                people = false;
            }
            if (people && moving && !cascade.scenery) {
                gfx::ImageDesc desc;
                desc.format = kShadowFormat;
                desc.name = "own sun shadow with moving scenery";
                desc.width = desc.height = edge;
                desc.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                if (shared_->dev->create_image(desc, &cascade.scenery) != VK_SUCCESS) {
                    if (!cascade.scenery_delay) NXLOG_W("own", "cannot allocate moving scenery shadow, skipping people as casters on this map");
                    ++scenery_failed_;
                    cascade.scenery_delay = std::clamp(2u * cascade.scenery_delay, 8u, 120u);
                    cascade.scenery_retry_at = c.number + cascade.scenery_delay;
                    people = false;
                }
            }
            if (moving) {
                auto& target = people ? cascade.scenery : cascade.live;
                update_live(c, i, cascade.still, target, false);
                before[i] = target.view;
            }
            if (people) {
                update_live(c, i, moving ? cascade.scenery : cascade.still, cascade.live, true);
                moving = different = true;
            }
            if (active && !fitted) {
                m.bias[0] = l.shadow_normal_bias * (2 * radius / edge);
                m.bias[1] = l.shadow_depth_bias * radius / (edge * l.shadow_depth);
            }
        }
        if (!shadows) cascade.last_draw = 0;
        if (cascade.live_bound[c.slot] != moving) bind_map(c.slot, i, moving);
        // Statically used descriptors need a valid layout even when the shader skips the sample.
        if (!cascade.readable) {
            image_barrier(c.cb, cascade.still.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kRead,
                          kSample | kTests | kCopy, kDepthWrite, kSample, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            cascade.readable = true;
        }
    }
    if (different) bind_people(c, before);
    if (shadows && fitted) {
        std::array<Bounded, kBounds> wanted{};
        for (uint32_t i = 0; i < count; ++i) {
            if (u.maps[i].bias[3] <= 0) continue;
            const Level level = level_of(u.maps[i].clip, edge);
            std::memcpy(u.level[i], &level, sizeof level);
            auto& m = u.maps[i];
            const Vec right{m.clip[0], m.clip[1], m.clip[2]}, up{m.clip[4], m.clip[5], m.clip[6]}, away{m.clip[8], m.clip[9], m.clip[10]};
            const Vec rises[3] = {cross(up, away), cross(away, right), cross(right, up)};
            const float depth = dot(away, rises[2]), size = std::copysign(std::sqrt(dot(rises[2], rises[2])), depth);   // the third shows towards the light
            if (size != 0) {
                for (int k = 0; k < 3; ++k)
                    for (int a = 0; a < 3; ++a) m.slope[k][a] = rises[k][a] * (k < 2 ? m.bias[3] : 1.0f) / size;
                m.slope[2][3] = depth / size;
            }
            const auto& map = cascade_of(i);
            if (i >= 2) wanted[i] = {far_->layers[i - 2], map.last_draw};
            else {
                wanted[i] = map.live_bound[c.slot] ? Bounded{map.live.view, c.number} : Bounded{map.still.view, map.last_draw};
                if (different) wanted[5 + i] = {before[i], before[i] == map.still.view ? map.last_draw : c.number};
            }
        }
        measure_bounds(c, wanted, u.level);
    }
    dropped_ += c.stats.shadow_dropped;
    draws_ += c.stats.shadow_draws - sun_start;
    redraws_ += c.stats.shadow_maps;
    copies_ += c.stats.shadow_copies;
    if (any) u.scale[1] = l.shadow_strength;
    std::memcpy(uniforms_[c.slot].mapped, &u, sizeof u);
    shared_->dev->flush_buffer(uniforms_[c.slot]);
    // A fixed meter may see volumes that the camera has culled. Reuse the
    // surface program's room layout and weights but keep both lists independent.
    meter_rooms_[c.slot] = false;
    bool& incomplete = meter_incomplete_[c.slot];
    incomplete = false;
    if (c.scene->effects && c.scene->effects->exposure.alternate_probe) {
        const auto& s = l.surroundings;
        ++fixed_views_;
        fixed_rows_ += s.fixed_count;
        if (!s.fixed_read) {
            ++missing_lists_;
            incomplete = true;
        }
        if (!probe && (l.irradiance || s.fixed_count)) {
            ++missing_cubes_;
            incomplete = true;
        }
        if (probe && (s.fixed_count || u.mirror[3])) {
            cubes.fill({probe_sampler_, probe, kRead});
            uint32_t count = 0;
            for (uint32_t i = 0; s.fixed_read && i < std::min(s.fixed_count, Surroundings::kMaxBoxes); ++i) {
                const auto& box = s.fixed[i];
                const auto image = shared_->cube(box.diffuse);
                if (image) cubes[count].imageView = image;
                else {
                    // Keep the volume's weight. Its share uses the whole place until its cube arrives.
                    ++missing_cubes_;
                    incomplete = true;
                }
                put_room(u.rooms[count++], box);
            }
            u.mirror[3] = float(count);
            auto& buffer = meter_uniforms_[c.slot];
            std::memcpy(buffer.mapped, &u, sizeof u);
            shared_->dev->flush_buffer(buffer);
            meter_rooms_[c.slot] = true;
            w.dstSet = meter_set(c);
            // 1..5 include the global probe. 10 and 11 hold the dome weights and far shadows.
            const VkCopyDescriptorSet copies[] = {
                {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, set(c), 1, 0, w.dstSet, 1, 0, 5},
                {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, set(c), 10, 0, w.dstSet, 10, 0, 2},
                {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, set(c), 14, 0, w.dstSet, 14, 0, 1}};
            vkUpdateDescriptorSets(shared_->dev->device(), 1, &w, 3, copies);
        }
    }
    if (c.number == 1 || c.number % 300 == 0) {
        NXLOG_I("own", "sun shadows: %u map updates, %u live copies, %u draws, %u dropped since last report", redraws_, copies_, draws_, dropped_);
        NXLOG_I("own", "distant sun: %u maps, %u static updates, %u static draws since last report",
                fitted && shadows ? count - 2 : 0, far_maps_, far_draws_);
        far_maps_ = far_draws_ = 0;
        if (fixed_views_) NXLOG_I("own", "fixed meter: %u views, %u rooms, missing lists %u, missing cubes %u",
                                  fixed_views_, fixed_rows_, missing_lists_, missing_cubes_);
        fixed_views_ = fixed_rows_ = missing_lists_ = missing_cubes_ = 0;
        NXLOG_I("own", "character self shadows: %u tiles, %u draws since last report", self_maps_, self_draws_);
        self_maps_ = self_draws_ = 0;
        if (personal_failed_ || personal_waits_)
            NXLOG_W("own", "personal shadow image allocations failed %u, frames waiting %u", personal_failed_, personal_waits_);
        personal_failed_ = personal_waits_ = 0;
        if (scenery_failed_ || scenery_waits_)
            NXLOG_W("own", "moving scenery shadow allocations failed %u, map updates deferred %u", scenery_failed_, scenery_waits_);
        scenery_failed_ = scenery_waits_ = 0;
        NXLOG_I("own", "diffuse probe: %u sampled, %u unavailable, cloud masks %u", probes_, missing_, clouds_);
        NXLOG_I("own", "dome weights: %u sampled, %u missing (linear blend), %u uploads", dome_frames_, dome_missing_, dome_changes_);
        dome_frames_ = dome_missing_ = dome_changes_ = 0;
        if (reused_ || defaults_ || missing_) {
            NXLOG_I("own", "light fallback: missing block, reused last light %u, used defaults %u, no diffuse probe, used sky %u",
                    reused_, defaults_, missing_);
        }
        reused_ = defaults_ = 0;
        NXLOG_I("own", "light of rooms since last report: %u, %u without their cubes, frames with a mirrored cube of the whole place %u", rooms_, rooms_missing_, mirrored_);
        rooms_ = rooms_missing_ = mirrored_ = 0;
        clouds_ = probes_ = missing_ = 0;
        redraws_ = copies_ = draws_ = dropped_ = 0;
    }
}

}  // namespace nxrt::own
