// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's materials (src/gfx/own/own_textures.h, shaders/material.glsl), headless: made-up textures of one colour a texel, drawn on
// squares and read back. Covers colour and its scale, holes, the ways to blend layers, textures that come late, go or change, a full table, bumps,
// how rough and metallic a surface is, glow, which side of a surface is drawn, terrain, the look of the ground, the wind, and what is seen
// through: fog in a mesh and water.
// Validation must report nothing for the whole group.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "extras/taau.h"
#include "nvn_present_pass.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_particles.h"
#include "own/own_card.h"
#include "own/own_mirror.h"
#include "own/own_orders.h"
#include "own/own_pipelines.h"
#include "own/own_renderer.h"
#include "own/own_sky.h"
#include "own/own_water_view.h"
#include "own/own_textures.h"
#include "own/own_vk.h"
#include "own/mark_pose.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_materials)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
constexpr uint32_t kW = 64, kH = 48;
constexpr uint64_t kBase = 0x5000000000ull;   // the made-up address of the test's geometry buffer

struct Vertex { float p[3]; float n[3]; float uv[2]; float uv2[4]; float t[4] = {1, 0, 0, 1}; float column[2] = {}; uint32_t pivot[2] = {}; };
// A unit square in x and y at z = 0, facing +z. uv2 is a second uv set, or the layers' shares: all of the second on the left, the third on the right.
struct Mesh {
    Vertex v[4] = {{{0, 0, 0}, {0, 0, 1}, {0, 0}, {0, 0, 0, 0}}, {{1, 0, 0}, {0, 0, 1}, {1, 0}, {1, 0, 0, 0}},
                   {{0, 1, 0}, {0, 0, 1}, {0, 1}, {0, 1, 0, 0}}, {{1, 1, 0}, {0, 0, 1}, {1, 1}, {1, 1, 0, 0}}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
};
Buffer g_mesh;
std::map<uint64_t, own::Picture> g_pictures;   // by handle
uint32_t g_asked = 0;

own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    if (address < kBase || address - kBase + bytes > sizeof(Mesh)) return {};
    return {g_mesh.buffer, address - kBase, true};
}
own::Picture texture(uint64_t handle) {
    ++g_asked;
    const auto it = g_pictures.find(handle);
    return it == g_pictures.end() ? own::Picture{} : it->second;
}

using Rgba = std::array<uint8_t, 4>;
constexpr Rgba kRed = {255, 0, 0, 255}, kGreen = {0, 255, 0, 255}, kBlue = {0, 0, 255, 255}, kNothing = {255, 255, 255, 0};

struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    nvn::be::PresentPass pass;
    own::Renderer own;
    std::vector<Image> images;
    VkSampler sampler = VK_NULL_HANDLE, by_level = VK_NULL_HANDLE;
    Image blank;
    std::shared_ptr<own::Light> light;
    std::shared_ptr<own::Characters> people;
    own::Smoothing smoothing;
    VkExtent2D extent = {kW, kH};
    VkImageView game = VK_NULL_HANDLE;                    // as Renderer::record has it: ours is only on the left then
    std::shared_ptr<own::Effects> effects;
    std::vector<double>* times = nullptr;

    bool make() {
        DeviceDesc dd;
        dd.validation = 1;
        dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return false; }
        CHECK(dev->validation_enabled());
        RendererDesc rd;
        rd.headless_width = kW;
        rd.headless_height = kH;
        rend = Renderer::create(*dev, rd, &err);
        if (!rend || !pass.init(*dev, rend->format()) || !own.init(*dev)) return false;
        Mesh m;
        for (int i = 0; i < 4; ++i) m.v[i].column[0] = (static_cast<float>(i) + 0.5f) / 4;
        if (dev->create_buffer(sizeof m, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_mesh, "own test mesh") != VK_SUCCESS)
            return false;
        std::memcpy(g_mesh.mapped, &m, sizeof m);
        dev->flush_buffer(g_mesh);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};   // nearest, repeating
        sampler = own::make_sampler(dev->device(), si);
        return sampler && image(kW, {kGreen}, &blank);
    }
    // A picture of texels.size() texels in one row, or of one colour all over. Colours are sRGB, other values are not.
    bool image(uint32_t width, const std::vector<Rgba>& texels, Image* out, bool color = true) {
        const uint32_t height = width == kW ? kH : 1;
        std::vector<Rgba> all(size_t{width} * height, texels[0]);
        if (texels.size() == width) all = texels;
        return upload(width, height, color ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, all.data(), all.size() * 4, out);
    }
    bool upload(uint32_t width, uint32_t height, VkFormat format, const void* data, size_t bytes, Image* out) {
        ImageDesc id;
        id.width = width;
        id.height = height;
        id.format = format;
        id.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        id.name = "own test texture";
        Buffer up;
        if (dev->create_image(id, out) != VK_SUCCESS || dev->create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &up, "own test upload") != VK_SUCCESS)
            return false;
        std::memcpy(up.mapped, data, bytes);
        dev->flush_buffer(up);
        const bool ok = dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, out->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy c = {};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {id.width, id.height, 1};
            vkCmdCopyBufferToImage(cb, up.buffer, out->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            own::image_barrier(cb, out->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        });
        dev->destroy_buffer(up);
        return ok;
    }
    // Gives `handle` a new picture.
    void put(uint64_t handle, const std::vector<Rgba>& texels, bool color = true) {
        Image i;
        CHECK(image(static_cast<uint32_t>(texels.size()), texels, &i, color));
        images.push_back(i);
        g_pictures[handle] = {i.view, sampler, images.size()};
    }
    // A square with all its levels, each of one colour. The sampler takes the nearest level.
    void put_levels(uint64_t handle, uint32_t size, const std::vector<Rgba>& levels) {
        ImageDesc id;
        id.width = id.height = size;
        id.mip_levels = static_cast<uint32_t>(levels.size());
        id.format = VK_FORMAT_R8G8B8A8_UNORM;
        id.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        id.name = "own test levels";
        Image i;
        REQUIRE(dev->create_image(id, &i) == VK_SUCCESS);
        images.push_back(i);
        CHECK(dev->submit_once([&](VkCommandBuffer cb) {
            const auto turn = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0, VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1) {
                VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.image = i.image;
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, id.mip_levels, 0, 1};
                b.oldLayout = from;
                b.newLayout = to;
                b.srcStageMask = s0;
                b.srcAccessMask = a0;
                b.dstStageMask = s1;
                b.dstAccessMask = a1;
                VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                info.imageMemoryBarrierCount = 1;
                info.pImageMemoryBarriers = &b;
                vkCmdPipelineBarrier2(cb, &info);
            };
            turn(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            for (uint32_t l = 0; l < id.mip_levels; ++l) {
                VkClearColorValue v = {};
                for (int k = 0; k < 4; ++k) v.float32[k] = levels[l][k] / 255.0f;
                const VkImageSubresourceRange one_level = {VK_IMAGE_ASPECT_COLOR_BIT, l, 1, 0, 1};
                vkCmdClearColorImage(cb, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &one_level);
            }
            turn(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }));
        if (!by_level) {
            VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            si.maxLod = VK_LOD_CLAMP_NONE;
            by_level = own::make_sampler(dev->device(), si);
        }
        g_pictures[handle] = {i.view, by_level, images.size()};
    }
    // One with numbers, four texels wide by default.
    void put_numbers(uint64_t handle, const std::vector<std::array<float, 4>>& texels, uint32_t width = 4) {
        Image i;
        CHECK(upload(width, static_cast<uint32_t>(texels.size() / width), VK_FORMAT_R32G32B32A32_SFLOAT, texels.data(), texels.size() * 16, &i));
        images.push_back(i);
        g_pictures[handle] = {i.view, sampler, images.size()};
    }
    ~Rig() {
        g_pictures.clear();
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        own.shutdown();
        extras::Taau::shutdown();
        for (Image& i : images) dev->destroy_image(i);
        if (blank) dev->destroy_image(blank);
        own::drop(dev->device(), sampler);
        own::drop(dev->device(), by_level);
        dev->destroy_buffer(g_mesh);
        g_mesh = {};
        rend.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
    // Draws the scene for `frames` frames and reads the last one.
    bool draw(const own::Scene& world, std::vector<uint8_t>* px, int frames = 6, bool top_first = false) {
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.characters = people;
        s.light = light;
        s.effects = effects;
        s.world = std::shared_ptr<const own::Scene>(std::shared_ptr<void>(), &world);   // not owned
        for (int i = 0; i < frames; ++i) {
            FrameInfo fi;
            if (!rend->begin_frame(&fi)) return false;
            if (i == frames - 1) rend->capture_next_frame(px, &w, &h);
            const VkImageView v = own.record(fi.cmd, fi.slot, s, extent, top_first, game, resolve, texture, {}, smoothing);
            pass.record(fi.cmd, fi.view, fi.extent, v ? v : blank.view, extent, nullptr, false);
            rend->end_frame();
            if (times) times->push_back(rend->stats().gpu_ms_last);
            if (!v) return false;
        }
        return w == kW && h == kH;
    }
};

own::Attribute attr(uint32_t offset, VkFormat f) { return {kBase + offset, sizeof(Vertex) * 4 - offset, sizeof(Vertex), static_cast<uint32_t>(f)}; }

// The whole picture is one square with this material.
own::Scene scene(const own::Material& m) {
    own::Scene s;
    for (int i = 0; i < 4; ++i) s.view_projection[i * 5] = 1.0f;   // world space is clip space
    own::Geometry g;
    g.index_address = kBase + offsetof(Mesh, list);
    g.index_count = 6;
    g.position = attr(offsetof(Vertex, p), VK_FORMAT_R32G32B32_SFLOAT);
    g.normal = attr(offsetof(Vertex, n), VK_FORMAT_R32G32B32_SFLOAT);
    g.uv = attr(offsetof(Vertex, uv), VK_FORMAT_R32G32_SFLOAT);
    g.uv2 = attr(offsetof(Vertex, uv2), VK_FORMAT_R32G32B32A32_SFLOAT);
    g.tangent = attr(offsetof(Vertex, t), VK_FORMAT_R32G32B32A32_SFLOAT);
    own::Instance o;
    o.world[0] = o.world[5] = 2;
    o.world[3] = o.world[7] = -1;
    o.world[10] = 1;
    o.world[11] = 0.5f;
    o.material = m.id;
    o.material_index = 0;
    s.materials.push_back(m);
    s.instances.push_back(o);
    s.draws.push_back({g, 0, 1});
    return s;
}

const uint8_t* at(const std::vector<uint8_t>& px, uint32_t x, uint32_t row) { return &px[(size_t{row} * kW + x) * 4]; }
// The channels that are clearly there, as in "rgb". The light and the final picture change the values, not which of them are zero.
std::string seen(const uint8_t* p) {
    std::string s;
    const int top = std::max({p[0], p[1], p[2]});
    for (int i = 0; i < 3; ++i)
        if (p[i] * 2 > top) s += "rgb"[i];
    return s;
}
std::string seen(const std::vector<uint8_t>& px, uint32_t x, uint32_t row) { return seen(at(px, x, row)); }
// The final picture is a rising curve of what the surfaces give, so two squares with the same value are equal and more is brighter.
int gray(const std::vector<uint8_t>& px, uint32_t x = 32, uint32_t row = 24) { return at(px, x, row)[0]; }
bool close(const uint8_t* a, const uint8_t* b, int by = 3) {
    for (int i = 0; i < 3; ++i)
        if (std::abs(a[i] - b[i]) > by) return false;
    return true;
}

own::Material one(uint64_t color) {
    own::Material m;
    m.id = 5;
    m.layers[0].color = color;
    return m;
}
}  // namespace

NXTEST(color_scale_and_holes) {
    Rig r;
    REQUIRE(r.make());
    r.put(10, {kRed, kBlue});
    std::vector<uint8_t> px;
    REQUIRE(r.draw(scene(one(10)), &px));
    CHECK_EQ(seen(px, 10, 24), "r");
    CHECK_EQ(seen(px, 54, 24), "b");
    CHECK_EQ(r.own.stats().textures, 1u);
    CHECK_EQ(r.own.stats().materials, 1u);
    // Twice as many repeats.
    own::Material m = one(10);
    m.layers[0].uv_scale[0] = 2;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 4, 24), "r");
    CHECK_EQ(seen(px, 24, 24), "b");
    CHECK_EQ(seen(px, 36, 24), "r");
    CHECK_EQ(seen(px, 60, 24), "b");
    // A hole shows what is behind it, also when that is drawn later. The same texture without cut_out has none.
    r.put(11, {kNothing, kRed});
    r.put(12, {kGreen});
    m = one(11);
    own::Scene s = scene(m);
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "rgb");
    s.materials[0].cut_out = true;
    s.materials.push_back(one(12));
    own::Instance back = s.instances[0];
    back.world[11] = 0.25f;
    back.material_index = 1;
    s.instances.push_back(back);
    s.draws.push_back({s.draws[0].geometry, 1, 1});
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(seen(px, 54, 24), "r");
    CHECK_EQ(r.own.stats().draws, 2u);
    // Two in the same place, both with holes: the last one is seen, and the other one in its holes.
    s.instances[1].world[11] = s.instances[0].world[11];
    s.materials[1].cut_out = true;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(seen(px, 54, 24), "g");
    std::swap(s.instances[0], s.instances[1]);
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(seen(px, 54, 24), "r");
    r.put(12, {kGreen, kNothing});                 // each has its hole where the other one is there
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(seen(px, 54, 24), "r");
    // The last one is the last of the draws, not of the list: what has two sides comes after what has one.
    r.put(12, {kGreen});
    s.materials[0].two_sided = false;
    for (int k = 0; k < 2; ++k) {
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(seen(px, 10, 24), "g");
        CHECK_EQ(seen(px, 54, 24), "g");
        std::swap(s.instances[0], s.instances[1]);
    }
    // A hole where there is no red, whatever the alpha is.
    r.put(12, {kGreen});
    r.put(13, {{255, 0, 0, 0}, kBlue});
    s.materials[0] = one(13);
    s.materials[0].cut_out = s.materials[0].cut_by_red = true;
    s.instances[0].world[11] = 0.5f;
    s.instances[1].world[11] = 0.25f;
    std::swap(s.instances[0].material_index, s.instances[1].material_index);
    s.materials[1].cut_out = false;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "r");
    CHECK_EQ(seen(px, 54, 24), "g");
    CHECK_EQ(r.own.stats().dropped, 0u);
    // Holes in a texture that is not there: no card at all, and it comes when its texture does.
    s.materials[0].layers[0].color = 14;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(r.own.stats().dropped, 1u);
    r.put(14, {{255, 0, 0, 0}, kBlue});
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "r");
    CHECK_EQ(seen(px, 54, 24), "g");
    CHECK_EQ(r.own.stats().dropped, 0u);
}

NXTEST(layers) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kGreen});
    r.put(3, {kBlue});
    std::vector<uint8_t> px;
    own::Material m = one(1);
    m.layers[1].color = 2;
    m.layers[2].color = 3;
    // By the vertices: the first layer in the lower left corner, the second in the lower right one, the third in the upper left one.
    m.blend = own::Blend::Vertex;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 2, 2), "r");
    CHECK_EQ(seen(px, 61, 2), "g");
    CHECK_EQ(seen(px, 2, 45), "b");
    CHECK_EQ(seen(px, 62, 46), "gb");
    // By a mask at the second uv.
    r.put(4, {kRed, kGreen, kBlue, {0, 0, 0, 255}});
    m.blend = own::Blend::Mask;
    m.mask = 4;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 8, 24), "r");
    CHECK_EQ(seen(px, 24, 24), "g");
    CHECK_EQ(seen(px, 40, 24), "b");
    CHECK(at(px, 56, 24)[0] == 0 && at(px, 56, 24)[1] == 0 && at(px, 56, 24)[2] == 0);
    // Detail: y is the light, z and w fade to the other layers, x adds a colour.
    r.put(5, {{0, 255, 0, 0}, {0, 255, 255, 0}, {0, 255, 255, 255}, {255, 255, 0, 0}});
    m.blend = own::Blend::Detail;
    m.mask = 5;
    m.added[2] = 1;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 8, 24), "r");
    CHECK_EQ(seen(px, 24, 24), "g");
    CHECK_EQ(seen(px, 40, 24), "b");
    CHECK_EQ(seen(px, 56, 24), "rb");
    // Without its mask the first layer is shown.
    m.mask = 99;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 40, 24), "r");
    CHECK_EQ(r.own.stats().textures_missing, 1u);
}

NXTEST(more_ways_to_blend) {
    Rig r;
    REQUIRE(r.make());
    const Rgba white = {255, 255, 255, 255};
    r.put(1, {kRed});
    r.put(2, {kGreen});
    r.put(3, {kBlue});
    r.put(4, {white});
    r.put(5, {kRed, kGreen, kBlue, {0, 0, 0, 255}}, false);
    std::vector<uint8_t> px;
    // Terrain: the mask's rest is a fourth layer. The uv come from the place in the mesh's space, so the whole square has one u here.
    own::Material m = one(1);
    for (int i = 1; i < 4; ++i) m.layers[i].color = 1 + i;
    m.blend = own::Blend::Terrain;
    m.mask = 5;
    m.mask_at_uv = true;
    m.extra[0] = m.extra[1] = 1;
    const char* const layer[] = {"r", "g", "b", "rgb"};
    for (int i = 0; i < 4; ++i) {
        m.extra[3] = -(static_cast<float>(i) + 0.5f) / 4;
        REQUIRE(r.draw(scene(m), &px));
        CHECK_EQ(seen(px, 20, 24), layer[i]);
    }
    m.layers[3].color = 99;                        // without one of its layers it is the first
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 20, 24), "r");
    CHECK_EQ(r.own.stats().textures_missing, 1u);
    // Two layers by the mask's z, and a tint by its x.
    r.put(6, {{0, 255, 0, 255}, {0, 255, 255, 255}}, false);
    m = one(1);
    m.layers[1].color = 2;
    m.blend = own::Blend::Pair;
    m.mask = 6;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 16, 24), "r");
    CHECK_EQ(seen(px, 48, 24), "g");
    m = one(4);
    m.blend = own::Blend::Tint;
    m.mask = 5;
    m.added[2] = 1;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 8, 24), "b");
    CHECK_EQ(seen(px, 24, 24), "rgb");
    m.mask = 0;                                    // without a mask the tint is for all of it, without its mask for none
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 8, 24), "b");
    CHECK_EQ(seen(px, 24, 24), "b");
    m.mask = 99;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 8, 24), "rgb");
    // The second layer lies on what faces us, or not.
    r.put(7, {{0, 255, 0, 0}}, false);
    m = one(1);
    m.layers[1].color = 2;
    m.layers[2].color = 3;
    m.blend = own::Blend::Slope;
    m.mask = 7;
    m.extra[2] = 1;
    m.extra[3] = 0.5f;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 20, 24), "g");
    m.extra[2] = -1;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 20, 24), "r");
}

// A layer without repeats has the same colours at other places. One of a single colour stays as it is.
NXTEST(hidden_repeats) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kRed, kBlue});
    std::vector<uint8_t> px, plain;
    own::Material m = one(1);
    REQUIRE(r.draw(scene(m), &plain));
    m.tiled = 1;
    m.tiling[0] = m.tiling[1] = 4;
    REQUIRE(r.draw(scene(m), &px));
    for (uint32_t x = 0; x < kW; x += 3) CHECK(close(at(px, x, 24), at(plain, x, 24)));
    m.layers[0].color = 2;
    m.layers[0].uv_scale[0] = m.layers[0].uv_scale[1] = 4;
    REQUIRE(r.draw(scene(m), &px));
    m.tiled = 0;
    REQUIRE(r.draw(scene(m), &plain));
    int red = 0, blue = 0, other = 0;
    for (uint32_t row = 0; row < kH; row += 2)
        for (uint32_t x = 0; x < kW; x += 2) {
            red += seen(px, x, row) == "r";
            blue += seen(px, x, row) == "b";
            other += seen(px, x, row) != seen(plain, x, row);
        }
    CHECK(red > 100 && blue > 100 && other > 100);
    m.tiled = 1;
    m.tiling[0] = 0;                               // a net that cannot be: as without one
    REQUIRE(r.draw(scene(m), &px));
    CHECK(px == plain);
}

// Its holes move with its colours, in the step that writes the depth and in the one after it: there is nothing where it would show its green parts.
NXTEST(hidden_repeats_with_holes) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed, {0, 255, 0, 0}});
    r.put(2, {{0, 255, 0, 0}});                    // nothing but a hole
    own::Material m = one(1);
    m.layers[0].uv_scale[0] = m.layers[0].uv_scale[1] = 4;
    m.tiled = 1;
    m.tiling[0] = m.tiling[1] = 4;
    std::vector<uint8_t> whole, px, behind;
    REQUIRE(r.draw(scene(m), &whole));
    m.cut_out = true;
    REQUIRE(r.draw(scene(m), &px));
    own::Material nothing = one(2);
    nothing.cut_out = true;
    REQUIRE(r.draw(scene(nothing), &behind));
    int there = 0, hole = 0, wrong = 0;
    for (uint32_t row = 0; row < kH; ++row)
        for (uint32_t x = 0; x < kW; ++x) {
            const std::string color = seen(whole, x, row);
            if (color != "r" && color != "g") continue;
            ++(color == "r" ? there : hole);
            wrong += !close(at(px, x, row), at(color == "r" ? whole : behind, x, row));
        }
    CHECK(there > 300 && hole > 300);
    CHECK_EQ(wrong, 0);
}

// Check the game's placement rule on a four-colour texture across zero and the 71-cell wrap.
// Keep FAST32 (Brian Sharpe) in single precision, including the rounding of the next column.
// The two products are large enough that a different order can move a stain by half a texture.
NXTEST(hidden_repeats_lie_where_the_game_has_them) {
    const auto fraction = [](float x) { return x - std::floor(x); };
    const auto quarter = [&](float u, float v, float x, float y, float share, std::array<float, 4>& color) {
        constexpr float step = 1.0f / 71;
        const float column = x * step;
        const float row = std::fma(fraction(y * step), 71.0f, 161.0f);
        const float factor = (row * row) * (1.0f / 951.135664f);
        const auto shift = [&](float c) {
            const float n = std::fma(fraction(c), 71.0f, 26.0f);
            return fraction((n * n) * factor);
        };
        const float a = fraction(u + shift(column)), b = fraction(v + shift(column + step));
        if (a < 0.5f) color[0] += share;
        if (b < 0.5f) color[1] += share;
    };
    // Paint a plain texture with the expected blends, then give it the same light and tone curve.
    std::vector<std::array<float, 4>> colors(kW * kH, {0, 0, 1, 1});
    int mixed = 0;
    for (uint32_t row = 0; row < kH; ++row)
        for (uint32_t col = 0; col < kW; ++col) {
            const float u = -4 + 8 * (col + 0.5f) / kW, v = 30 + 6 * (row + 0.5f) / kH;
            const float x = std::floor(2 * u), y = std::floor(2 * v);
            const float du = 2 * u - x, dv = 2 * v - y;
            // Barycentric weights on the four corners. Whichever triangle we're in, one is zero.
            double weights[] = {std::max(0.0f, 1 - du - dv), std::min(du, 1 - dv), std::min(1 - du, dv), std::max(0.0f, du + dv - 1)};
            double sum = 0, kept = 0;
            for (double& w : weights) {
                w = std::pow(w, 16);
                sum += w;
            }
            for (double& w : weights) {
                w = std::max(0.0, w / sum - 0.001);
                kept += w;
            }
            int count = 0;
            for (int i = 0; i < 4; ++i) {
                if (weights[i] == 0) continue;
                ++count;
                quarter(u, v, x + (i & 1), y + (i >> 1), static_cast<float>(weights[i] / kept), colors[row * kW + col]);
            }
            if (count > 1) ++mixed;
        }
    Rig r;
    REQUIRE(r.make());
    std::vector<std::array<float, 4>> quarters;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) quarters.push_back({x < 2 ? 1.0f : 0.0f, y < 2 ? 1.0f : 0.0f, 1, 1});
    r.put_numbers(1, quarters);
    r.put_numbers(2, colors, kW);
    std::vector<uint8_t> reference;
    REQUIRE(r.draw(scene(one(2)), &reference));
    for (Vertex& v : static_cast<Mesh*>(g_mesh.mapped)->v) v.uv[0] = -4 + 8 * v.uv[0], v.uv[1] = 30 + 6 * v.uv[1];
    r.dev->flush_buffer(g_mesh);
    own::Material m = one(1);
    m.tiled = 1;
    m.tiling[0] = m.tiling[1] = 1;
    std::vector<uint8_t> px;
    REQUIRE(r.draw(scene(m), &px));
    int wrong = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
            wrong += !close(at(px, x, y), at(reference, x, y), 1);
    std::printf("    %u checked, %d mixed, %d wrong\n", kW * kH, mixed, wrong);
    CHECK_EQ(wrong, 0);
    CHECK(mixed > 1000);
}

// Materials with one picture and nothing else have a program of their own. It has to give what the one for all materials gives: here the same material
// with a glow whose mask is black, which only the others can show.
NXTEST(one_layer_has_its_own_program) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{200, 90, 40, 255}, {40, 160, 220, 255}, {90, 200, 60, 0}, {180, 180, 180, 255}});
    r.put(2, {{0, 0, 0, 0}});
    r.put(3, {{90, 160, 0, 0}, {200, 128, 0, 0}, {128, 60, 0, 0}, {170, 170, 0, 0}}, false);   // bumps
    r.put(4, {{0, 200, 0, 0}, {255, 120, 0, 0}, {90, 255, 0, 0}, {0, 0, 0, 0}}, false);        // metallic and smooth
    r.light = std::make_shared<own::Light>();
    std::vector<uint8_t> own_program, all_program, last;
    for (int kind = 0; kind < 8; ++kind) {
        own::Material m = one(1);
        m.layers[0].uv_scale[0] = 1.5f;
        if (kind & 1) m.layers[0].normal = 3, m.layers[0].normal_scale = 0.8f;
        if (kind & 2) m.layers[0].surface = 4, m.surface_scale[0] = 2, m.reflectance = 0.5f;
        if (kind & 4) m.cut_out = true, m.casts = own::Casts::Leaves, m.through = 0.5f;
        REQUIRE(r.draw(scene(m), &own_program));
        CHECK_EQ(r.own.stats().one_layer_batches, 1u);
        m.glow[0] = m.glow[1] = m.glow[2] = 4;
        m.glow_mask = 2;
        REQUIRE(r.draw(scene(m), &all_program));
        CHECK_EQ(r.own.stats().one_layer_batches, 0u);
        CHECK(own_program == all_program);
        CHECK(own_program != last);                       // each kind shows
        last = own_program;
        m.glow_mask = 0;
        REQUIRE(r.draw(scene(m), &all_program));
        CHECK(own_program != all_program);                // the glow is one that is seen where its mask lets it
    }
    REQUIRE(r.draw(scene(one(1)), &last));
    CHECK_EQ(r.own.stats().one_layer_batches, 1u);
    r.light->local.emplace_back().kind = own::LocalKind::Rectangle;   // it does not know those
    REQUIRE(r.draw(scene(one(1)), &last));
    CHECK_EQ(r.own.stats().one_layer_batches, 0u);
}

// Layers and a glow of any kind have a program without the looks that few have. It gives what the one for all gives, which is also there for a rectangle
// that shines: here one without light. And whatever that program leaves out is drawn by the one for all.
NXTEST(common_materials_have_their_own_program) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{200, 90, 40, 255}, {40, 160, 220, 255}, {90, 200, 60, 0}, {180, 180, 180, 255}});
    r.put(2, {{20, 190, 90, 200}, {240, 60, 200, 40}});
    r.put(3, {{90, 160, 0, 0}, {200, 128, 0, 0}, {128, 60, 0, 0}, {170, 170, 0, 0}}, false);   // bumps
    r.put(4, {{0, 200, 0, 90}, {255, 120, 60, 0}, {90, 255, 0, 200}, {0, 0, 0, 0}}, false);    // metallic and smooth
    r.put(5, {{150, 60, 200, 0}, {30, 255, 90, 120}}, false);                                  // shares
    r.light = std::make_shared<own::Light>();
    auto shines = std::make_shared<own::Light>();
    shines->local.emplace_back().kind = own::LocalKind::Rectangle;
    const auto plain = r.light;
    std::vector<uint8_t> common, all, last;
    for (const own::Blend blend : {own::Blend::None, own::Blend::Vertex, own::Blend::Mask, own::Blend::Detail, own::Blend::Pair, own::Blend::Slope, own::Blend::Terrain, own::Blend::Tint})
        for (const bool holes : {false, true}) {
            own::Material m = one(1);
            m.blend = blend;
            for (int i = 0; i < own::kMaxLayers; ++i) {
                m.layers[i].color = 1 + i % 2;
                m.layers[i].normal = 3;
                m.layers[i].surface = 4;
                m.layers[i].uv_scale[0] = 1.5f + static_cast<float>(i);
            }
            m.mask = 5;
            m.detail_normal = 3;
            m.added[0] = 0.3f;
            m.glow[1] = 0.5f;
            m.glow_mask = 5;
            m.reflectance = 0.5f;
            m.cut_out = holes;
            r.light = plain;
            REQUIRE(r.draw(scene(m), &common));
            CHECK_EQ(r.own.stats().common_batches, 1u);
            CHECK_EQ(r.own.stats().one_layer_batches, 0u);
            r.light = shines;
            REQUIRE(r.draw(scene(m), &all));
            CHECK_EQ(r.own.stats().common_batches, 0u);
            CHECK(common == all);
            CHECK(common != last);                       // each kind shows
            last = common;
        }
    r.light = plain;
    // That it does leave them out, or it would only be as slow as the other: made to draw such a material it shows it without its look.
    const auto rare = [&](const char* what, const std::function<void(own::Material&)>& with) {
        own::Material m = one(1);
        m.blend = own::Blend::Vertex;
        for (int i = 0; i < 3; ++i) m.layers[i].color = 1, m.layers[i].surface = 4;
        m.glow[0] = 0.1f;
        REQUIRE(r.draw(scene(m), &last));
        CHECK_EQ(r.own.stats().common_batches, 1u);
        with(m);
        REQUIRE(r.draw(scene(m), &all));
        CHECK_MSG(r.own.stats().common_batches + r.own.stats().one_layer_batches == 0, what);
        CHECK_MSG(all != last, what);                    // it is one that shows
        own::all_common_for_test = true;
        const bool drawn = r.draw(scene(m), &all);
        own::all_common_for_test = false;
        REQUIRE(drawn);
        CHECK_MSG(r.own.stats().common_batches == 1, what);
        CHECK_MSG(all == last, what);
    };
    rare("no repeats", [](own::Material& m) { m.tiled = 1, m.tiling[0] = m.tiling[1] = 4; });
    rare("a thin film", [](own::Material& m) { m.thin_film = true, m.extra[0] = 1, m.extra[2] = 1, m.extra[3] = 1, m.extra[5] = m.extra[6] = m.extra[7] = 1; });
    rare("a pattern in the glow", [](own::Material& m) { m.pattern = 5, m.extra[3] = 1, m.extra[4] = m.extra[5] = 1; });
    rare("the look of the ground", [](own::Material& m) { m.ground.color = 2, m.ground.height = 5; });
    rare("real depth", [](own::Material& m) { m.deep = true, m.extra[0] = 0.4f, m.extra[2] = 16, m.extra[3] = 24; });
}

// Everything that stands on the ground takes its look near it. The ground's height is 0 here, the middle of the picture.
NXTEST(ground_look) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kGreen});
    r.put(3, {{0, 0, 0, 0}}, false);
    std::vector<uint8_t> px;
    own::Material m = one(1);
    m.ground.color = 2;
    m.ground.height = 3;
    m.ground.size[0] = m.ground.size[1] = 4;
    m.ground.rate[0] = 4;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 32, 10), "g");
    CHECK_EQ(seen(px, 32, 44), "r");
    m.ground.height = 99;                          // where the ground is not known
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 32, 10), "r");
    m.ground.height = 3;
    m.ground.size[1] = 0;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 32, 10), "r");
    // A tuft that is far above what the place says of the ground still has the ground's colour at its own foot.
    m.sway = own::Sway::Grass;
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    m.extra[15] = 0.01f;
    m.ground.size[1] = 4;
    m.ground.height = 99;
    m.ground.rate[0] = 2;                          // the tuft is a unit high
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 32, 44), "r");
    CHECK(at(px, 32, 1)[1] > at(px, 32, 1)[0]);
}

// White where the film's waves are at their top for all three colours, dark where they are at their foot. Without a share it is not there.
NXTEST(thin_film) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    std::vector<uint8_t> px;
    own::Material m = one(1);
    m.thin_film = true;
    m.extra[5] = 1;                                // red only
    const auto thick = [&](float share, float less) {
        m.extra[0] = share;
        m.extra[4] = less;
        return r.draw(scene(m), &px);
    };
    REQUIRE(thick(1, -0.0897598f));                // half a wave: 0.5 + 0.5 * 0.91
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK(gray(px) > 60);
    REQUIRE(thick(1, 0));                          // cos(0): 0.5 - 0.5
    CHECK(gray(px) < 5);
    REQUIRE(thick(0, -0.0897598f));
    CHECK(gray(px) < 5);
}

// The square covers the picture's left half, and its right edge hangs loose. The wind blows to the right.
NXTEST(wind) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    own::Material m = one(1);
    std::vector<uint8_t> still, px;
    const auto blow = [&](float strength, float time, std::vector<uint8_t>* out) {
        own::Scene s = scene(m);
        s.instances[0].world[0] = 1;
        s.draws[0].geometry.normal = {};           // cloth would also move along it
        s.wind[0] = 1;
        s.wind[3] = strength;
        s.time = time;
        return r.draw(s, out);
    };
    const auto covered = [&](const std::vector<uint8_t>& p, uint32_t x, uint32_t row) { return close(at(p, x, row), at(still, 16, 24), 6); };
    constexpr float kQuarter = 1.5707963f;
    REQUIRE(blow(1, kQuarter, &still));
    CHECK(!close(at(still, 16, 24), at(still, 48, 24), 6));
    m.sway = own::Sway::Cloth;
    m.extra[0] = m.extra[1] = m.extra[2] = 1;
    REQUIRE(blow(1, kQuarter, &px));               // all the way at a quarter of its beat
    CHECK(covered(px, 48, 24) && covered(px, 16, 24));
    REQUIRE(blow(1, 0, &px));
    CHECK(px == still);
    REQUIRE(blow(0, kQuarter, &px));               // no wind
    CHECK(px == still);
    m.sway = own::Sway::Leaf;                      // the higher, the farther. The foot stays
    std::fill_n(m.extra, 16, 0.0f);
    m.extra[3] = 10;
    m.extra[7] = 1;
    REQUIRE(blow(1, 0, &px));
    CHECK(px != still);
    REQUIRE(blow(0, 0, &px));
    CHECK(px == still);
    m.sway = own::Sway::Grass;                     // it leans, and gets no longer
    std::fill_n(m.extra, 16, 0.0f);
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    m.extra[4] = 10;
    m.extra[5] = 1;
    REQUIRE(blow(1, 0, &px));
    CHECK(covered(px, 41, 26) && !covered(still, 41, 26) && !covered(px, 60, 26));
    m.extra[0] = m.extra[1] = 0;                   // a gust in blue
    m.extra[9] = 1;
    REQUIRE(blow(1, 0, &px));
    CHECK(at(px, 10, 24)[2] > at(px, 10, 24)[0] + 20);
}

// How far the wind pushes a cloth along its normal goes by the object's size when it is even, and by one over the size along the normal when it is not.
NXTEST(wind_in_a_large_cloth) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    own::Material m = one(1);
    m.sway = own::Sway::Cloth;
    m.glow[0] = 8;
    m.extra[0] = 1;
    m.extra[1] = std::sqrt(0.3f);                  // it counts twice. Only along the normal, which points half to the right
    std::vector<uint8_t> px;
    using own::Sizes;
    const auto hang = [&](float size, float along, Sizes sizes = Sizes::Unknown, uint32_t dots = 0) {
        own::Scene s = scene(m);
        s.draws[0].sizes = sizes;
        s.draws[0].dots = dots;
        s.view_projection[10] = 0.1f;
        s.view_projection[11] = 0.5f;
        const float h = 0.70710678f;
        const float world[12] = {h * size, 0, h * along, -1, 0, size, 0, -0.5f, -h * size, 0, h * along, 0};
        std::copy_n(world, 12, s.instances[0].world);
        s.wind[3] = 1;                             // it blows nowhere, so that the whole right edge moves at once
        s.time = 1.5707963f;
        return r.draw(s, &px);
    };
    REQUIRE(hang(2, 2));                           // its right edge at -1 + 1.41 + 0.3 x 0.71 x 2 = 0.84
    CHECK_EQ(seen(px, 56, 24), "r");
    CHECK(seen(px, 61, 24) != "r");
    REQUIRE(hang(1, 0.5f));                        // at -1 + 0.71 + 0.3 x 0.71 / 0.5 = 0.13
    CHECK_EQ(seen(px, 34, 24), "r");
    CHECK(seen(px, 39, 24) != "r");
    REQUIRE(hang(1, 1));                           // at -0.08
    CHECK_EQ(seen(px, 27, 24), "r");
    CHECK(seen(px, 32, 24) != "r");
    // Another place of the same model is uneven, so this one counts as that too: at -1 + 1.41 + 0.3 x 0.71 / 2 = 0.52, and nothing else changes on it.
    REQUIRE(hang(2, 2, Sizes::Uneven));
    CHECK_EQ(seen(px, 46, 24), "r");
    CHECK(seen(px, 51, 24) != "r");
    REQUIRE(hang(1, 0.5f, Sizes::Even));           // the game's word counts, not the matrix: at -1 + 0.71 + 0.3 x 0.71 x 0.5 = -0.19
    CHECK_EQ(seen(px, 24, 24), "r");
    CHECK(seen(px, 28, 24) != "r");
    REQUIRE(hang(1, 1, Sizes::Unknown, own::dots(0.5f, true)));
    const std::vector<uint8_t> half = px;
    for (const Sizes s : {Sizes::Even, Sizes::Uneven}) {
        REQUIRE(hang(1, 1, s, own::dots(0.5f, true)));
        CHECK(px == half);
    }
    REQUIRE(hang(1, 1));
    CHECK(px != half);
    REQUIRE(hang(2, 0));                           // squashed flat: at -1 + 1.41 = 0.41, and not somewhere far away
    CHECK_EQ(seen(px, 43, 24), "r");
    CHECK(seen(px, 48, 24) != "r");
}

// The wind also turns a cloth's normal: it is looked for at two points beside each one, one of them as far away as the thing is large and the other as far as
// the square of that. By hand, for a wave with sin((x + y) pi / 2) and half of the size as the step: in the middle of the picture the slope along x and y is
// sin(pi/4) / 0.5 on a thing of size 1. At size 2 it is 2 along x and sin(pi) / 1 = 0 along y. A mirrored texture turns the normal to the other side.
NXTEST(normal_of_a_cloth_in_the_wind) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.light = std::make_shared<own::Light>();
    r.light->shadow_strength = r.light->sun_mirror = 0;
    std::fill_n(r.light->sun_color, 3, 4.0f);
    for (auto* c : {r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    own::Material m = one(1);
    m.sway = own::Sway::Cloth;
    m.back_turns = false;
    m.extra[0] = m.extra[1] = 1;
    m.extra[3] = 1.5707963f;
    m.extra[4] = 0.5f;
    std::vector<uint8_t> px;
    using own::Sizes;
    struct Case { float size, side; Sizes sizes; float normal[3], along[2][3]; };   // along: two ways in the surface
    const float s = std::sqrt(2.0f);
    for (const Case& c : {Case{1, 1, Sizes::Even, {-s, -s, 1}, {{1, -1, 0}, {1, 1, 2 * s}}}, Case{2, 1, Sizes::Even, {-2, 0, 1}, {{0, 1, 0}, {1, 0, 2}}},
                          Case{2, -1, Sizes::Even, {2, 0, -1}, {{0, 1, 0}, {1, 0, 2}}}, Case{2, 1, Sizes::Unknown, {-2, 0, 1}, {{0, 1, 0}, {1, 0, 2}}}}) {
        r.dev->wait_idle();
        for (int i = 0; i < 4; ++i) static_cast<Mesh*>(g_mesh.mapped)->v[i].t[3] = c.side;
        r.dev->flush_buffer(g_mesh);
        const auto unit = [](const float* v, int i) { return v[i] / std::sqrt(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]); };
        for (const auto& way : c.along) {
            for (const float over : {0.1f, -0.1f, 0.0f}) {   // the sun a little above the surface that is expected, a little below it, and on the other side of `way`
                for (int i = 0; i < 3; ++i) r.light->sun_direction[i] = over == 0 ? 0.1f * unit(c.normal, i) - unit(way, i) : over * unit(c.normal, i) + unit(way, i);
                const float length = std::sqrt(1.01f);
                for (int i = 0; i < 3; ++i) r.light->sun_direction[i] /= length;
                own::Scene world = scene(m);
                world.draws[0].sizes = c.sizes;
                world.draws[0].geometry.uv2 = attr(offsetof(Vertex, t), VK_FORMAT_R32G32B32A32_SFLOAT);   // 1 all over: it hangs loose everywhere
                world.view_projection[10] = 0.1f;
                world.view_projection[11] = 0.5f;
                float* w = world.instances[0].world;
                w[0] = w[5] = w[10] = c.size;
                w[3] = w[7] = -0.5f * c.size;
                w[11] = 0;
                world.wind[3] = 1;
                REQUIRE(r.draw(world, &px));
                if (over < 0) CHECK(gray(px) < 5);
                else CHECK(gray(px) > 20);
            }
        }
    }
}

// As in the game the second layer begins where the bumped normal faces far enough up.
// With even scaling the tilted normal contributes its y component. With inverse transpose
// it points straight out, but the tangent tilts down. In either case the cross product gives the bitangent.
NXTEST(bumps_on_a_stretched_thing) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kGreen});
    r.put(3, {{0, 255, 0, 0}}, false);
    r.put(4, {{128, 204, 0, 0}}, false);
    own::Material m = one(1);
    m.layers[1].color = 2;
    m.layers[2].color = 1;
    m.blend = own::Blend::Slope;
    m.mask = 3;
    m.detail_normal = 4;
    m.extra[1] = 1;
    struct Case { own::Sizes sizes; float strength; };
    for (const Case& c : {Case{own::Sizes::Even, 1}, Case{own::Sizes::Even, 0.5f}, Case{own::Sizes::Uneven, 1},
                          Case{own::Sizes::Uneven, 0.5f}, Case{own::Sizes::Unknown, 1}}) {
        const bool even = c.sizes == own::Sizes::Even;
        const float height = std::sqrt(0.5f), slope = 0.5f;
        const float ny = even ? slope : 0, by = even ? height : height / std::hypot(height, slope);
        const float x = 2 * 128.0f / 255 - 1, y = 2 * 204.0f / 255 - 1;
        const float up = ny * std::sqrt(1 - x * x - y * y) + by * y * c.strength;
        std::vector<uint8_t> px;
        m.detail_normal_scale = c.strength;
        const auto layer = [&](float over) {           // it lies there by 8 times what is above 1
            m.extra[3] = 1 + over - up;
            own::Scene s = scene(m);
            s.draws[0].sizes = c.sizes;
            float* w = s.instances[0].world;
            w[2] = w[6] = slope;
            w[10] = height;
            return r.draw(s, &px) ? seen(px, 32, 24) : std::string("nothing");
        };
        CHECK_EQ(layer(-0.01f), "r");
        CHECK_EQ(layer(0.135f), "g");
    }
}

// Somebody stands to the left of the square's foot and pushes it to the right: it tips over. It rises again when nobody is there.
NXTEST(pushed_plants) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    own::Material m = one(1);
    std::vector<uint8_t> still, px;
    const auto push = [&](float away, uint32_t count, std::vector<uint8_t>* out) {
        own::Scene s = scene(m);
        s.instances[0].world[0] = 1;
        s.draws[0].geometry.normal = {};
        const float* w = s.instances[0].world;
        s.pushes.count = count;
        s.pushes.points[0] = {w[3] - away, 0, w[11], 0.4f};
        s.pushes.corner[0] = s.pushes.corner[1] = -13;
        s.pushes.fades = 1;
        s.pushes.adds = 100;
        s.pushes.grass = s.pushes.leaves = 2;
        return r.draw(s, out);
    };
    m.sway = own::Sway::Grass;
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    REQUIRE(push(0.2f, 0, &still));
    REQUIRE(push(0.2f, 1, &px));
    CHECK(px != still);
    REQUIRE(push(0.2f, 0, &px));
    CHECK(px == still);
    REQUIRE(push(0.6f, 1, &px));                   // too far away
    CHECK(px == still);
    // The pushes of one frame of the game count once, and in another place nobody has been.
    uint32_t number = 0;
    uint64_t place = 1;
    double clock = 0;
    uint32_t emptied = 0;
    own::Scene s;
    const auto numbered = [&](float adds) {
        s = scene(m);
        s.instances[0].world[0] = 1;
        s.draws[0].geometry.normal = {};
        const float* w = s.instances[0].world;
        s.pushes = {adds > 0 ? 1u : 0u, {{{w[3] - 0.2f, 0, w[11], 0.4f}}}, {-13, -13}, 0, adds, 1, 1, place, number, 0.5f, clock, emptied};
        return r.draw(s, &px, 1);
    };
    number = 1;
    REQUIRE(numbered(0.4f));
    REQUIRE(numbered(0.4f));
    REQUIRE(numbered(0.4f));
    const std::vector<uint8_t> once = px;
    CHECK(once != still);
    number = 2;
    REQUIRE(numbered(0));                          // none fades, none comes
    CHECK(px == once);
    number = 3;
    REQUIRE(numbered(0.4f));
    CHECK(px != once);
    place = 2;
    REQUIRE(numbered(0));
    CHECK(px == still);
    number = 5;
    REQUIRE(numbered(0.4f));
    CHECK(px != still);
    emptied = 1;                                   // the game begins again, as at a cut to another kind of view
    number = 6;
    REQUIRE(numbered(0));
    CHECK(px == still);
    // The frame's first scene has no plants. The second one still gets the pushes.
    const own::Material grass = m;
    m = one(1);
    number = 4;
    clock = std::log2(1.25);                       // the share that goes is a half each time: this long gives a push of 0.4, as the first one had
    REQUIRE(numbered(0.4f));
    m = grass;
    REQUIRE(numbered(0.4f));
    CHECK(px == once);
    number = 60;                                   // many frames were not drawn: the footprints went in that time
    clock = 66;
    REQUIRE(numbered(0));
    CHECK(px == still);
    m.sway = own::Sway::Leaf;
    std::fill_n(m.extra, 16, 0.0f);
    m.extra[8] = 1;
    REQUIRE(push(0.2f, 0, &still));
    REQUIRE(push(0.2f, 1, &px));
    CHECK(px != still);
    m.extra[8] = 0;                                // a stiff plant
    REQUIRE(push(0.2f, 1, &px));
    CHECK(px == still);
}

// Grass does not tip over straight. The game adds a small upright part to the axis that it turns round, which counts where the push is weak. By hand: the push
// at the foot is the mean of four cells, 6/1024 and 4/1024, and turns by 0.98. So the top corner comes from 1, 2, 0 beside the foot to 1.29, 1.46, -1.10, and
// the lower one from 1, 0, 0 to 0.56, -0.36, -0.75. With a view that slants by a fifth of the depth the edge between them crosses the middle row at pixel 32.
// Without that part, or with it upside down, it does so at 44.
NXTEST(a_weak_push_turns_grass) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    own::Material m = one(1);
    m.glow[0] = 8;
    m.sway = own::Sway::Grass;
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    own::Scene s = scene(m);
    s.view_projection[2] = 0.2f;
    s.view_projection[10] = 0.1f;
    s.view_projection[11] = 0.5f;
    s.instances[0].world[0] = 1;
    s.pushes.count = 1;
    s.pushes.points[0] = {-1.2f, 0, 0.5f, 0.4f};
    s.pushes.corner[0] = s.pushes.corner[1] = -13;
    s.pushes.fades = 1;
    s.pushes.adds = 0.0103f;
    s.pushes.grass = 400;
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 29, 24), "r");
    CHECK(seen(px, 34, 24) != "r");
    s.pushes.count = 0;
    REQUIRE(r.draw(s, &px));                       // upright it reaches to 35
    CHECK_EQ(seen(px, 34, 24), "r");
}

// Far grass is a card that shows its face wherever it stands, and what is close to the camera is gone.
NXTEST(grass_cards) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    own::Material m = one(1);
    m.sway = own::Sway::Grass;
    m.cut_out = true;
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    std::vector<uint8_t> px;
    uint32_t dots = 0;
    const auto card = [&](float turns, float gone, float whole) {
        m.extra[13] = turns;
        m.extra[14] = gone;
        m.extra[15] = whole;
        own::Scene s = scene(m);
        float* w = s.instances[0].world;           // seen from its edge: its x axis goes into the picture
        w[0] = 0;
        w[2] = -1;
        w[8] = 2;
        w[10] = 0;
        s.draws[0].geometry.normal = {};
        s.draws[0].dots = dots;
        return r.draw(s, &px);
    };
    REQUIRE(card(0, 0, 0.01f));
    CHECK(seen(px, 20, 24) != "r");
    REQUIRE(card(1, 0, 0.01f));
    CHECK_EQ(seen(px, 20, 24), "r");
    CHECK_EQ(seen(px, 50, 10), "r");
    REQUIRE(card(1, 100, 200));
    CHECK_EQ(seen(px, 20, 24), "r");               // the game does not say that this patch is close
    dots = own::dots(1, false);
    REQUIRE(card(1, 100, 200));
    CHECK(seen(px, 20, 24) != "r");
    REQUIRE(card(1, 0, 0.01f));
    CHECK_EQ(seen(px, 20, 24), "r");
}

// What Intel's driver for Windows says of a UHD Graphics 750 and 770 (public reports of 2021 and 2022), and a card that has nothing more.
void few_samplers(VkPhysicalDeviceLimits& l, VkPhysicalDeviceVulkan12Features&) {
    l.maxPerStageDescriptorSamplers = 64;
    l.maxPerStageDescriptorSampledImages = l.maxPerStageResources = 200;
    l.maxDescriptorSetSamplers = 576;
    l.maxDescriptorSetSampledImages = 1800;
}
void nothing_more(VkPhysicalDeviceLimits& l, VkPhysicalDeviceVulkan12Features& can) {
    few_samplers(l, can);
    can.descriptorBindingSampledImageUpdateAfterBind = VK_FALSE;
}

void few(own::Card& c) { few_samplers(c.limits, c.can); }
void nothing(own::Card& c) { nothing_more(c.limits, c.can); }

NXTEST(size_of_the_table) {
    VkPhysicalDeviceLimits l = {};
    VkPhysicalDeviceVulkan12Properties after = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceVulkan12Features can = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    const auto is = [&](uint32_t textures, bool after_bind) {
        const own::TableSize s = own::table_size(l, after, can);
        return s.textures == textures && s.after_bind == after_bind;
    };
    l.maxPerStageDescriptorSamplers = l.maxPerStageDescriptorSampledImages = l.maxPerStageResources = l.maxDescriptorSetSamplers = l.maxDescriptorSetSampledImages = 1000000;
    after.maxPerStageDescriptorUpdateAfterBindSamplers = after.maxPerStageDescriptorUpdateAfterBindSampledImages = after.maxPerStageUpdateAfterBindResources =
        after.maxDescriptorSetUpdateAfterBindSamplers = after.maxDescriptorSetUpdateAfterBindSampledImages = after.maxUpdateAfterBindDescriptorsInAllPools = 1000000;
    CHECK(is(0, false));                           // no feature
    can.descriptorIndexing = can.shaderSampledImageArrayNonUniformIndexing = can.descriptorBindingPartiallyBound = can.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    CHECK(is(4096, false));                        // as on most cards
    l.maxPerStageDescriptorSamplers = 2064;
    CHECK(is(4096, true));
    after.maxPerStageUpdateAfterBindResources = 1500;
    CHECK(is(2000, false));                        // the larger one of both
    l.maxPerStageDescriptorSamplers = 1088;
    after.maxPerStageUpdateAfterBindResources = 1087;
    CHECK(is(1024, false));
    l.maxPerStageDescriptorSamplers = 1087;
    CHECK(is(0, false));                           // too small for a scene
    after.maxPerStageUpdateAfterBindResources = 1000000;
    few_samplers(l, can);
    CHECK(is(4096, true));
    after.maxUpdateAfterBindDescriptorsInAllPools = 32000;
    CHECK(is(2000 - 64, true));                    // of all, a quarter for the four sets together
    nothing_more(l, can);
    CHECK(is(0, false));
}

// What a shader's code says: how many storage buffers, storage images and colours a fragment shader has together, and how large a work group is.
struct Needs { uint32_t written = 0, group = 0; };
Needs needs_of(const uint32_t* code, size_t words) {
    Needs n;
    bool fragment = false;
    std::unordered_map<uint32_t, uint32_t> images, pointers;   // image types that are written, and pointers to a type
    std::unordered_map<uint32_t, uint32_t> places;             // Location by id
    std::vector<std::array<uint32_t, 3>> variables;            // type, id, storage class
    for (size_t at = 5; at < words;) {
        const uint32_t* const w = code + at;
        const uint32_t op = w[0] & 0xffff, size = w[0] >> 16;
        if (!size) break;
        if (op == 15) fragment = w[1] == 4;                                              // OpEntryPoint
        else if (op == 16 && w[2] == 17) n.group = std::max(n.group, w[3] * w[4] * w[5]);   // LocalSize
        else if (op == 71 && w[2] == 30) places[w[1]] = w[3];                            // Location
        else if (op == 25 && w[7] == 2) images[w[1]] = 1;                                // OpTypeImage without a sampler
        else if (op == 32) pointers[w[1]] = w[3];
        else if (op == 59) variables.push_back({w[1], w[2], w[3]});
        at += size;
    }
    if (!fragment) return n;
    std::set<uint32_t> colours;
    for (const auto& [type, id, where] : variables) {
        n.written += where == 12 || (where == 0 && images.contains(pointers[type]));
        if (where == 3 && places.contains(id)) colours.insert(places[id]);
    }
    n.written += static_cast<uint32_t>(colours.size());
    return n;
}

// The same picture through the other kind of set, and no renderer at all where the table is impossible.
NXTEST(cards_with_few_samplers) {
    struct Card { ~Card() { own::card_for_test = nullptr; } } const back;
    std::vector<uint8_t> px[2];
    for (const bool intel : {false, true}) {
        own::card_for_test = intel ? few : nullptr;
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed, kBlue});
        r.put(2, {kGreen});
        own::Scene s = scene(one(1));
        REQUIRE(r.draw(s, &px[intel]));
        CHECK_EQ(r.own.stats().textures_missing, 0u);
        r.put(1, {kGreen});                        // written while earlier frames may still run
        std::vector<uint8_t> next;
        REQUIRE(r.draw(s, &next, 1));
        CHECK_EQ(seen(next, 10, 24), "g");
    }
    CHECK(px[0] == px[1]);
    // The other sets of a pipeline have to do with what such a card allows: 64 samplers, of which some stay free.
    own::card_for_test = few;
    own::forget_most();
    static std::atomic<uint32_t> written, group;
    written = group = 0;
    own::module_for_test = [](const uint32_t* code, size_t bytes) {
        const Needs n = needs_of(code, bytes / 4);
        const auto most = [](std::atomic<uint32_t>& a, uint32_t v) { for (uint32_t old = a; old < v && !a.compare_exchange_weak(old, v);) {} };
        most(written, n.written);
        most(group, n.group);
    };
    {
        Rig all;
        REQUIRE(all.make());
    }
    own::module_for_test = nullptr;
    const own::StageUse most = own::most_in_a_stage();
    CHECK(most.samplers >= 40 && most.samplers <= own::kMostTextures);
    CHECK(most.textures >= 40 && most.textures <= own::kMostTextures);
    std::printf("    at most %u samplers and %u textures for a stage, without the table\n", most.samplers, most.textures);
    // And what own_card.cpp asks of a card is what they have. The others stay below what every card has.
    CHECK_EQ(most.sets, own::kMostSets);
    CHECK_EQ(most.buffers, own::kMostStorageBuffers);
    CHECK(most.images <= own::kMostStorageImages && most.uniforms <= own::kMostUniformBuffers);
    std::printf("    and %u storage buffers, %u storage images, %u uniform buffers, %u sets\n", most.buffers, most.images, most.uniforms, most.sets);
    std::printf("    %u storage buffers, storage images and colours for a fragment shader, work groups of %u\n", written.load(), group.load());
    CHECK_EQ(written.load(), own::kMostWritten);
    CHECK_EQ(group.load(), own::kMostInGroup);
    own::card_for_test = nothing;
    Rig r;
    CHECK(!r.make());
}

// All that a card can lack, one after the other. Each has its own name in the log, and what the card of this test has is enough.
NXTEST(what_a_card_can_lack) {
    Rig r;
    REQUIRE(r.make());
    const own::Card card = own::card_of(r.dev->physical());
    CHECK_EQ(own::card_lacks(card), "");
    const std::pair<const char*, void (*)(own::Card&)> kFaults[] = {
        {"runtimeDescriptorArray", [](own::Card& c) { c.can.runtimeDescriptorArray = VK_FALSE; }},
        {"descriptorIndexing", [](own::Card& c) { c.can.descriptorIndexing = VK_FALSE; }},
        {"1024 textures", [](own::Card& c) { nothing(c); }},
        {"shaderStorageImageExtendedFormats", [](own::Card& c) { c.has.shaderStorageImageExtendedFormats = VK_FALSE; }},
        {"maxBoundDescriptorSets", [](own::Card& c) { c.limits.maxBoundDescriptorSets = 4; }},
        {"maxPerStageDescriptorStorageBuffers", [](own::Card& c) { c.limits.maxPerStageDescriptorStorageBuffers = 4; }},
        {"maxPerStageDescriptorSampledImages", [](own::Card& c) { c.limits.maxPerStageDescriptorSampledImages = 32; }},
        {"maxPerStageDescriptorSamplers", [](own::Card& c) { c.limits.maxPerStageDescriptorSamplers = 32; }},
        {"maxFragmentCombinedOutputResources", [](own::Card& c) { c.limits.maxFragmentCombinedOutputResources = 8; }},
        {"maxComputeWorkGroupInvocations", [](own::Card& c) { c.limits.maxComputeWorkGroupInvocations = 128; }},
        {"D32_SFLOAT", [](own::Card& c) { c.depth &= ~VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT; }},
        {"D32_SFLOAT", [](own::Card& c) { c.depth &= ~VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT; }},
    };
    std::string all;
    own::Card none = card;
    for (const auto& [name, fault] : kFaults) {
        own::Card c = card;
        fault(c);
        fault(none);
        const std::string lacks = own::card_lacks(c);
        CHECK_MSG(lacks.find(name) != std::string::npos && lacks.find("; ") == std::string::npos, lacks.c_str());
    }
    all = own::card_lacks(none);
    CHECK_EQ(std::count(all.begin(), all.end(), ';'), 7);
    // Exactly what our layouts have is enough.
    own::Card least = card;
    least.limits.maxBoundDescriptorSets = own::kMostSets;
    least.limits.maxPerStageDescriptorStorageBuffers = own::kMostStorageBuffers;
    least.limits.maxComputeWorkGroupInvocations = own::kMostInGroup;
    least.limits.maxFragmentCombinedOutputResources = own::kMostWritten;
    CHECK_EQ(own::card_lacks(least), "");
}

// More textures than the table has room for: the others are left out, and the log says so once for each start. With both kinds of set.
// The plain one is as small as it may be. Where a stage cannot have that many samplers (64 on Intel's cards) there is none, and only the other kind is looked at.
NXTEST(a_table_that_is_full) {
    struct Hears {
        int full = 0;
        Hears() { log_set_sink([](LogLevel, const char* line, void* me) { static_cast<Hears*>(me)->full += std::strstr(line, "the table of textures is full") != nullptr; }, this); }
        ~Hears() { log_set_sink(nullptr, nullptr); own::card_for_test = nullptr; }
    } hears;
    static bool possible;
    int start = 0;
    for (const bool plain : {true, true, false, false}) {
        possible = true;
        own::card_for_test = few;
        if (plain) own::card_for_test = [](own::Card& c) {
            VkPhysicalDeviceLimits& l = c.limits;
            constexpr uint32_t kSmall = 1088;    // 1023 textures and place 0, and 64 for the other sets
            possible = std::min({l.maxPerStageDescriptorSamplers, l.maxPerStageDescriptorSampledImages, l.maxPerStageResources, l.maxDescriptorSetSamplers, l.maxDescriptorSetSampledImages}) >= kSmall;
            if (!possible) return;
            nothing(c);
            l.maxPerStageDescriptorSamplers = l.maxPerStageDescriptorSampledImages = l.maxPerStageResources = l.maxDescriptorSetSamplers = kSmall;
        };
        Rig r;
        REQUIRE(r.make());
        if (!possible) {
            std::printf("    a stage of this card cannot have a plain table\n");
            continue;
        }
        ++start;
        uint64_t room = 1024;                    // place 0 included
        if (!plain) {
            VkPhysicalDeviceVulkan12Properties after = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
            VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &after};
            VkPhysicalDeviceVulkan12Features can = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &can};
            vkGetPhysicalDeviceProperties2(r.dev->physical(), &p);
            vkGetPhysicalDeviceFeatures2(r.dev->physical(), &f);
            few_samplers(p.properties.limits, can);
            const own::TableSize size = own::table_size(p.properties.limits, after, can);
            CHECK(size.after_bind);
            room = size.textures;
        }
        r.put(1, {kRed});
        own::Scene s = scene(one(1));
        std::vector<uint8_t> px;
        for (uint64_t i = 2; i < room; ++i) {
            g_pictures[i] = g_pictures[1];
            s.materials.push_back(one(i));
        }
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(r.own.stats().textures_missing, 0u);
        CHECK_EQ(hears.full, start - 1);
        for (uint64_t i = room; i < room + 6; ++i) {
            g_pictures[i] = g_pictures[1];
            s.materials.push_back(one(i));
        }
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(r.own.stats().textures_missing, 6u);
        CHECK_EQ(hears.full, start);
        CHECK_EQ(seen(px, 10, 24), "r");
    }
}

NXTEST(textures_come_and_go) {
    Rig r;
    REQUIRE(r.make());
    std::vector<uint8_t> px;
    const own::Scene s = scene(one(7));
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 10, 24), "rgb");             // the quiet tint
    CHECK_EQ(r.own.stats().textures_missing, 1u);
    r.put(7, {kRed});
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 10, 24), "r");               // at once, while earlier frames may still run
    r.put(7, {kBlue});                             // another image behind the same handle
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 10, 24), "b");
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 10, 24), "b");
    g_pictures.erase(7);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 10, 24), "rgb");
    r.put(7, {kGreen});
    REQUIRE(r.draw(s, &px, 3));
    CHECK_EQ(seen(px, 10, 24), "g");
    // Many materials with one texture ask for it once a frame.
    own::Scene many = s;
    for (int i = 0; i < 100; ++i) many.materials.push_back(one(7));
    g_asked = 0;
    REQUIRE(r.draw(many, &px, 1));
    CHECK_EQ(g_asked, 1u);
}

NXTEST(full_table) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kGreen});
    std::vector<uint8_t> px;
    // More textures over time than the table holds: the ones not in use make room.
    for (int round = 0; round < 3; ++round) {
        own::Scene s = scene(one(2));
        for (uint64_t i = 0; i < 2000; ++i) {
            const uint64_t handle = 1000 + round * 2000 + i;
            g_pictures[handle] = g_pictures[1];
            s.materials.push_back(one(handle));
        }
        s.instances[0].material_index = 2000;
        REQUIRE(r.draw(s, &px, 2));
        CHECK_EQ(seen(px, 10, 24), "r");
        CHECK_EQ(r.own.stats().textures, 2001u);
        CHECK_EQ(r.own.stats().textures_missing, 0u);
    }
    // More in one frame than it holds: the rest is missing, and nothing breaks.
    own::Scene s = scene(one(2));
    for (uint64_t i = 0; i < 5000; ++i) {
        g_pictures[20000 + i] = g_pictures[1];
        s.materials.push_back(one(20000 + i));
    }
    REQUIRE(r.draw(s, &px, 5));
    CHECK_EQ(seen(px, 10, 24), "g");
    CHECK_EQ(r.own.stats().textures, 4095u);
    CHECK_EQ(r.own.stats().textures_missing, 906u);
}

// What is in the camera's way goes in dots, and what is behind it shows. A texture's alpha makes no holes then.
NXTEST(fading) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 0, 0, 0}});
    r.put(2, {kGreen});
    own::Scene s = scene(one(1));
    s.materials.push_back(one(2));
    own::Instance back = s.instances[0];
    back.world[11] = 0.25f;
    back.material_index = 1;
    s.instances.push_back(back);
    s.draws.push_back({s.draws[0].geometry, 1, 1});
    std::vector<uint8_t> px;
    const auto red = [&] {                         // of a hundred pixels
        CHECK(r.draw(s, &px));
        if (px.empty()) return -1;
        uint32_t n = 0;
        for (size_t i = 0; i < px.size(); i += 4) n += px[i] > px[i + 1];
        return static_cast<int>(n * 100 / (px.size() / 4));
    };
    own::Material& m = s.materials[0];
    CHECK_EQ(red(), 100);
    m.whole = 0.5f;                                // eight of the sixteen steps
    const int half = red();
    CHECK(half > 40 && half < 60);
    m.whole = 0;
    CHECK_EQ(red(), 0);
    m.whole = 1;
    m.fades_near = 1;                              // the view has no distances for it
    CHECK_EQ(red(), 100);
    s.near_fade[0] = 200;                          // the camera is nearer than that everywhere
    s.near_fade[1] = 100;
    CHECK_EQ(red(), 0);
    m.fades_near = 0.5f;
    const int less = red();
    CHECK(less > 40 && less < 60);
    s.draws[0].bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};   // known, and in reach
    CHECK_EQ(red(), less);
    s.near_fade[0] = 0.02f;
    s.near_fade[1] = 0.01f;
    CHECK_EQ(red(), 100);
    s.draws[0].bounds = {};
    CHECK_EQ(red(), 100);
    // A dot is two of the game's pixels wide, whatever the size of our picture is.
    m.fades_near = 0;
    m.whole = 0.5f;
    for (const uint32_t wide : {2u, 4u}) {
        s.width = kW * 2 / wide;
        CHECK_EQ(red(), half);
        uint32_t uneven = 0, changes = 0;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 1; x < kW; ++x) {
                const bool differs = (at(px, x, y)[0] > at(px, x, y)[1]) != (at(px, x - 1, y)[0] > at(px, x - 1, y)[1]);
                changes += differs;
                uneven += differs && x % wide;
            }
        CHECK(changes > 0 && uneven == 0);
    }
}

// A thing that changes its level of detail is there twice, each in the dots that the other leaves free: together they are whole at any time.
NXTEST(changing_detail) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 0, 0, 0}});
    r.put(2, {kGreen});
    own::Scene s = scene(one(1));                  // the old one, the new one, and nothing behind them
    s.materials.push_back(one(2));
    own::Instance after = s.instances[0];
    after.material_index = 1;
    s.instances.push_back(after);
    s.draws.push_back({s.draws[0].geometry, 1, 1});
    std::vector<uint8_t> px;
    int red = 0, green = 0, both = 0;
    const auto count = [&](float left) {           // in hundredths of the picture
        s.draws[0].dots = own::dots(left, false);
        s.draws[1].dots = own::dots(left, true);
        CHECK(r.draw(s, &px));
        const int all = static_cast<int>(px.size() / 4);
        red = green = both = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            const std::string c = seen(&px[i]);
            red += c == "r";
            green += c == "g";
            both += c == "r" || c == "g";
        }
        red = red * 100 / all;
        green = green * 100 / all;
        CHECK_EQ(both, all);
    };
    count(1);
    CHECK_EQ(red, 100);
    count(0.5f);
    CHECK(red > 40 && red < 60 && green > 40 && green < 60);
    count(0.25f);
    CHECK(red > 15 && red < 35);
    count(0);
    CHECK_EQ(green, 100);
    // In the camera's way as well: each gives way in its own share, so the background shows.
    s.materials[0].whole = s.materials[1].whole = 0;
    s.draws[0].dots = own::dots(0.5f, false);
    s.draws[1].dots = own::dots(0.5f, true);
    REQUIRE(r.draw(s, &px));
    CHECK(seen(px, 20, 24) != "r");
    CHECK(seen(px, 20, 24) != "g");
}

NXTEST(cut_out_shadow) {
    Rig r;
    REQUIRE(r.make());
    r.light = std::make_shared<own::Light>();
    r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
    r.light->sun_direction[1] = 0;
    r.light->shadow_radius[0] = 1.5f;
    r.put(1, {kRed});
    own::Scene s = scene(one(1));
    s.instances[0].world[11] = 0.2f;
    s.materials.push_back(one(2));
    s.materials[1].cut_out = true;
    own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
    square.material_index = 1;
    s.instances.push_back(square);
    s.draws.push_back({s.draws.front().geometry, 1, 1});
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px, 1));  // missing texture: it is not there, and its shadow neither
    CHECK_EQ(at(px, 16, 24)[0], at(px, 8, 24)[0]);
    CHECK_EQ(at(px, 24, 24)[0], at(px, 8, 24)[0]);
    r.put(2, {kGreen});          // no holes: solid
    REQUIRE(r.draw(s, &px, 1));
    const int dark = at(px, 16, 24)[0], lit = at(px, 8, 24)[0];
    CHECK(lit > dark + 40);
    r.put(2, {kNothing, kGreen});
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    CHECK_EQ(at(px, 16, 24)[0], lit);
    CHECK_EQ(at(px, 24, 24)[0], dark);
    r.put(2, {kGreen, kNothing});
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    CHECK_EQ(at(px, 16, 24)[0], dark);
    CHECK_EQ(at(px, 24, 24)[0], lit);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 0u);
    ++g_pictures[2].content;   // in-place write, same view and sampler
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    s.materials[1].layers[0].uv_scale[0] = 0.5f;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(at(px, 24, 24)[0], dark);
    s.materials[1].layers[0].uv_scale[0] = 1;
    r.put(2, {{255, 0, 0, 0}, kGreen});            // by its red
    s.materials[1].cut_by_red = true;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(at(px, 16, 24)[0], dark);
    CHECK_EQ(at(px, 24, 24)[0], lit);
    s.materials[1].cut_out = false;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    CHECK_EQ(at(px, 24, 24)[0], dark);
    // A changed cut-out caster renews both near maps on the same frame.
    s.materials[1].cut_out = true;
    s.shadow_draws = s.draws;
    REQUIRE(r.draw(s, &px, 1));
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 0u);
    s.materials[1].layers[0].uv_scale[0] = 0.5f;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    g_pictures.erase(2);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 0u);
    r.put(2, {{255, 0, 0, 0}, kGreen});
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    // Before the game has a texture object its number is 0.
    s.materials[1].layers[0].color = 0;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 0u);
    s.materials[1].layers[0].color = 2;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
    // One gets its texture in the same frame as another one loses its own.
    s.materials[1].id = 5;
    s.materials.push_back(s.materials[1]);
    s.materials[2].id = 6;
    s.materials[2].layers[0].color = 0;
    for (int k = 0; k < 2; ++k) REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 0u);
    std::swap(s.materials[1].layers[0].color, s.materials[2].layers[0].color);
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().shadow_maps, 2u);
}

// Things whose movement is stored in pictures: four columns, one for each corner of the square, and two moments.
struct Moved {
    using Texel = std::array<float, 4>;
    static std::vector<Texel> rows(const Texel& a, const Texel& b) { return {a, a, a, a, b, b, b, b}; }
    static own::Material material(own::Sway sway) {
        own::Material m = one(sway == own::Sway::Melted ? 0 : 1);
        m.sway = sway;
        m.layers[1].color = 2;            // places, turns
        m.layers[2].color = 3;
        m.extra[2] = 1;                   // the places as they are
        m.extra[3] = 1 / 255.0f;
        m.extra[4] = m.extra[5] = m.extra[6] = 1;
        m.extra[9] = 1;
        return m;
    }
    static void give(own::Geometry& g) {
        g.uv2 = attr(offsetof(Vertex, column), VK_FORMAT_R32G32_SFLOAT);
        g.pivot = attr(offsetof(Vertex, pivot), VK_FORMAT_R32G32_UINT);
    }
};

NXTEST(moved_by_pictures) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed, kBlue});
    std::vector<uint8_t> px;
    own::Scene s;
    const auto draw = [&](const own::Material& m) {
        s = scene(m);
        Moved::give(s.draws[0].geometry);
        REQUIRE(r.draw(s, &px));
    };
    // Soft: nothing in the first moment. In the second one it goes half a metre to the right, which is half of it, and in the picture the height is z.
    r.put_numbers(2, Moved::rows({0, 0, 0, 0}, {50, 0, 0, 0}));
    r.put_numbers(3, Moved::rows({0, 0.70710678f, 0.70710678f, 0}, {0, 0.70710678f, 0.70710678f, 0}));   // the normal along z
    own::Material m = Moved::material(own::Sway::Soft);
    draw(m);
    CHECK_EQ(seen(px, 10, 24), "r");
    CHECK_EQ(seen(px, 54, 24), "b");
    m.extra[0] = 0.5f;
    draw(m);
    CHECK(seen(px, 10, 24) != "r");
    CHECK_EQ(seen(px, 40, 24), "r");
    CHECK_EQ(seen(px, 60, 24), "r");
    r.put_numbers(2, Moved::rows({0, 0, 0, 0}, {50, 25, 25, 0}));
    m.extra[1] = -50;                     // the picture's 0 is half a metre away in all three, and its steps are twice as long
    m.extra[2] = 2;
    draw(m);
    CHECK_EQ(seen(px, 40, 24), "r");
    r.put_numbers(2, Moved::rows({0, 0, 0, 0}, {0, 0, 50, 0}));
    m = Moved::material(own::Sway::Soft);
    m.extra[0] = 0.5f;
    draw(m);
    CHECK((seen(px, 10, 6) == "r") != (seen(px, 10, 42) == "r"));   // half of it, upwards
    // The turn is the normal's: away from the sun it is dark. A colour of its own, and one for all.
    r.light = std::make_shared<own::Light>();
    std::copy_n(std::array<float, 3>{0, 0, 1}.begin(), 3, r.light->sun_direction);
    for (auto* c : {r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.02f);
    m = Moved::material(own::Sway::Soft);
    draw(m);
    const int lit = at(px, 54, 24)[2];
    r.put_numbers(3, Moved::rows({0, 0, 0, 1}, {0, 0, 0, 1}));              // the normal along y
    draw(m);
    CHECK(lit > at(px, 54, 24)[2] + 40);
    r.light.reset();
    r.put(1, {{255, 255, 255, 255}});
    r.put_numbers(4, Moved::rows({1, 1, 0, 1}, {1, 1, 0, 1}));
    m.layers[3].color = 4;
    m.extra[4] = 0;
    draw(m);
    CHECK_EQ(seen(px, 32, 24), "g");

    // Pieces: half a turn round the square's middle. The three ways to write the same point. The picture has the place where that point goes, not the
    // way from where it was: here the point stays.
    r.put(1, {kRed, kBlue});
    r.put_numbers(2, Moved::rows({50, 0, 50, 0.76f}, {50, 0, 50, 0.76f}));  // the turn's third part is the one that is left out
    r.put_numbers(3, Moved::rows({0, 0, 0, 0}, {0, 0, 0, 0}));
    m = Moved::material(own::Sway::Pieces);
    for (const std::array<uint32_t, 2>& halves : {std::array<uint32_t, 2>{0x00003800, 0x00003800}, {0x2fc03800, 0x00000000}, {0x2fce39a8, 0x40000000}}) {
        for (Vertex& v : static_cast<Mesh*>(g_mesh.mapped)->v) std::copy_n(halves.begin(), 2, v.pivot);
        r.dev->flush_buffer(g_mesh);
        draw(m);
        CHECK_EQ(seen(px, 10, 24), "b");
        CHECK_EQ(seen(px, 54, 24), "r");
    }

    // Melted: the places are nowhere but in the pictures, and a third one says where in them. No texture, a colour for all.
    r.put_numbers(2, {{100, 0, 100, 0}, {0, 0, 100, 0}, {100, 0, 0, 0}, {0, 0, 0, 0}});       // the corners from the last to the first
    r.put_numbers(3, {{0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}});
    r.put_numbers(5, {{0.75f, 31.875f, 0, 0}, {0.5f, 31.875f, 0, 0}, {0.25f, 31.875f, 0, 0}, {0, 31.875f, 0, 0}});   // and an eighth, in the finer half
    m = Moved::material(own::Sway::Melted);
    m.layers[1].normal = 5;
    m.extra[4] = m.extra[6] = 0;
    draw(m);
    CHECK_EQ(seen(px, 4, 4), "g");
    CHECK_EQ(seen(px, 60, 4), "g");
    CHECK_EQ(seen(px, 4, 44), "g");
    CHECK_EQ(seen(px, 60, 44), "g");
    g_pictures.erase(5);                                            // without a picture nothing is drawn
    draw(m);
    CHECK(seen(px, 32, 24) != "g");
}

// The shadow of such a thing goes where the pictures put it, and it is drawn anew with each picture. Nothing else is.
NXTEST(shadow_moved_by_pictures) {
    Rig r;
    REQUIRE(r.make());
    r.light = std::make_shared<own::Light>();
    r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
    r.light->sun_direction[1] = 0;
    r.light->shadow_radius[0] = 1.5f;
    r.put(1, {kRed});
    r.put_numbers(2, Moved::rows({0, 0, 0, 0}, {120, 0, 0, 0}));
    r.put_numbers(3, Moved::rows({0, 0.70710678f, 0.70710678f, 0}, {0, 0.70710678f, 0.70710678f, 0}));
    own::Scene s = scene(one(1));
    s.instances[0].world[11] = 0.2f;
    s.materials.push_back(Moved::material(own::Sway::Soft));
    own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
    square.material_index = 1;
    s.instances.push_back(square);
    s.draws.push_back({s.draws.front().geometry, 1, 1});
    Moved::give(s.draws[1].geometry);
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px, 1));
    const int dark = at(px, 24, 24)[0], lit = at(px, 8, 24)[0];
    CHECK(lit > dark + 40);
    s.materials[1].extra[0] = 0.5f;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(at(px, 24, 24)[0], lit);
    CHECK_EQ(at(px, 40, 24)[0], dark);
}

// The shadow of a thing with holes that fades: thinner where there is one, and none where the hole is.
NXTEST(cut_out_shadow_that_thins_out) {
    Rig r;
    REQUIRE(r.make());
    r.light = std::make_shared<own::Light>();
    r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
    r.light->sun_direction[1] = 0;
    r.light->shadow_radius[0] = 1.5f;
    r.put(1, {kRed});
    r.put(2, {kGreen, kNothing});
    own::Scene s = scene(one(1));
    s.instances[0].world[11] = 0.2f;
    s.materials.push_back(one(2));
    s.materials[1].cut_out = true;
    own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
    square.material_index = 1;
    s.instances.push_back(square);
    s.shadow_draws = {{s.draws.front().geometry, 1, 1}};
    std::vector<uint8_t> px;
    const auto sum = [&](int x) { int all = 0; for (int i = -2; i < 2; ++i) all += at(px, x + i, 24)[0]; return all; };
    REQUIRE(r.draw(s, &px, 1));
    const int dark = sum(16), lit = sum(24);
    CHECK(lit > dark + 160);
    s.shadow_draws[0].dots = own::shadow_dots(0.5f);
    REQUIRE(r.draw(s, &px, 1));
    std::printf("    half of it left: %d of %d to %d\n", sum(16), dark, lit);
    CHECK(sum(16) > dark + (lit - dark) / 4 && sum(16) < lit - (lit - dark) / 4);
    CHECK_EQ(sum(24), lit);
    s.shadow_draws[0].dots = 0;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(sum(16) == dark && sum(24) == lit);
}

// The shadow of a cloth goes with it. Its right edge hangs loose, and the wind blows it over to the left.
NXTEST(shadow_in_the_wind) {
    Rig r;
    REQUIRE(r.make());
    r.light = std::make_shared<own::Light>();
    r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
    r.light->sun_direction[1] = 0;
    r.light->shadow_radius[0] = 1.5f;
    r.put(1, {kRed});
    own::Scene s = scene(one(1));
    s.instances[0].world[11] = 0.2f;
    own::Material cloth = one(1);
    cloth.sway = own::Sway::Cloth;
    cloth.extra[0] = cloth.extra[1] = cloth.extra[2] = 1;
    s.materials.push_back(cloth);
    own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
    square.material_index = 1;
    s.instances.push_back(square);
    s.draws.push_back({s.draws.front().geometry, 1, 1});
    s.draws[1].geometry.normal = {};
    s.wind[0] = -1;
    s.time = 1.5707963f;                           // all the way at a quarter of its beat
    std::vector<uint8_t> px;
    const auto shadow = [&](int x) { return at(px, x, 24)[0]; };   // the cloth itself hangs in front of 32 to 48, in the wind of 16 to 32
    for (const bool cut_out : {false, true}) {     // two vertex shaders
        s.materials[1].cut_out = cut_out;
        s.wind[3] = 0;
        REQUIRE(r.draw(s, &px, 1));
        const int dark = shadow(14), lit = shadow(8);
        CHECK(lit > dark + 40);
        s.wind[3] = 1;                             // -0.6 to -0.1 before, -1.1 to -0.6 now
        REQUIRE(r.draw(s, &px, 1));
        CHECK(std::abs(shadow(8) - dark) <= 2);
        CHECK(shadow(14) > dark + 40);
        s.wind[3] = 0;                             // and back
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(shadow(8), lit);
        CHECK_EQ(shadow(14), dark);
    }
    CHECK_EQ(r.own.stats().shadow_dropped, 0u);
}

// So it does in the third of the sun's maps, which a tree 30 m away is in: its leaves must find their own shade where they are now. That map is drawn
// anew on its turn, one frame of three. A calm day asks for nothing, and neither do the two maps beyond.
NXTEST(far_shadow_in_the_wind) {
    for (const bool leaves : {false, true}) {
        Rig r;
        REQUIRE(r.make());
        r.light = std::make_shared<own::Light>();
        r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
        r.light->sun_direction[1] = 0;
        r.put(1, {kRed});
        own::Scene s = scene(one(1));
        s.instances[0].world[11] = 0.2f;
        own::Material loose = one(1);
        loose.sway = leaves ? own::Sway::Leaf : own::Sway::Cloth;
        if (leaves) {
            loose.extra[0] = -10;                  // all of it hangs 10 above the foot, give or take a quarter
            loose.extra[3] = 0.25f;
            loose.extra[7] = 0.1f;
        } else loose.extra[0] = loose.extra[1] = loose.extra[2] = 1;
        s.materials.push_back(loose);
        own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
        square.material_index = 1;
        s.instances.push_back(square);
        s.draws.push_back({s.draws.front().geometry, 1, 1});
        s.draws[1].geometry.normal = {};
        s.wind[0] = -1;
        s.time = leaves ? 0.0f : 1.5707963f;
        std::vector<uint8_t> px;
        for (const uint32_t map : {2u, 3u}) {
            s.sun = {};
            s.sun.count = 5;
            s.sun.inverse_fade = 4;
            for (uint32_t i = 0; i < 5; ++i) {
                float* m = s.sun.clip[i];
                m[0] = m[5] = m[10] = 0.5f;
                m[2] = -0.5f;
                m[11] = 0.25f;
                if (i > 3) continue;
                s.sun.sphere[i][2] = i < map ? -100.0f : 0.0f;
                s.sun.sphere[i][3] = i < map ? 1.0f : 50.0f;
                s.sun.texel[i] = 1.0f / 2048;
                s.sun.bias[i] = 0.002f;
            }
            s.wind[3] = 0;
            for (int k = 0; k < 4; ++k) REQUIRE(r.draw(s, &px, 1));
            const std::vector<uint8_t> calm = px;
            uint32_t maps = 0;
            for (int k = 0; k < 3; ++k) { REQUIRE(r.draw(s, &px, 1)); maps += r.own.stats().shadow_maps; }
            CHECK_EQ(maps, 0u);
            s.wind[3] = 1;
            for (int k = 0; k < 3; ++k) REQUIRE(r.draw(s, &px, 1));
            maps = 0;
            for (int k = 0; k < 3; ++k) { REQUIRE(r.draw(s, &px, 1)); maps += r.own.stats().shadow_maps; }
            CHECK_EQ(maps, 1u);                    // the third alone
            const auto row = [&](const std::vector<uint8_t>& p, int x) { return at(p, x, 24)[0]; };
            CHECK(row(calm, 8) > row(calm, 14) + 40);
            if (map == 2) CHECK(row(px, 14) > row(calm, 14) + 40);
            else CHECK_EQ(row(px, 14), row(calm, 14));
        }
        CHECK_EQ(r.own.stats().shadow_dropped, 0u);
    }
}

// The picture shows one property of the surfaces ([gfx] own_surface_view).
struct ViewOf {
    explicit ViewOf(const char* name) { config_set("gfx", "own_surface_view", name); }
    ~ViewOf() { config_set("gfx", "own_surface_view", ""); }
};

// A tuft on a slope is lit like one on flat ground: neither its normal nor its bumps turn with it. Other things turn.
NXTEST(grass_on_a_slope) {
    ViewOf view("normal");
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {{204, 128, 0, 0}}, false);          // a bump along the tangent: 0.6, 0, 0.8
    own::Material m = one(1);
    std::vector<uint8_t> flat, tilted, turned;
    const uint8_t* nothing = nullptr;
    const auto both = [&] {
        own::Scene s = scene(m);
        REQUIRE(r.draw(s, &flat));
        const own::Instance o = s.instances[0];
        const float c = std::cos(0.6f), n = std::sin(0.6f);
        const auto middle_stays = [&] {
            for (int k = 3; k < 12; k += 4) s.instances[0].world[k] = o.world[k] + 0.5f * (o.world[k - 3] + o.world[k - 2] - s.instances[0].world[k - 3] - s.instances[0].world[k - 2]);
        };
        for (int k = 0; k < 3; ++k) {             // 34 degrees back, round x
            s.instances[0].world[4 + k] = c * o.world[4 + k] - n * o.world[8 + k];
            s.instances[0].world[8 + k] = n * o.world[4 + k] + c * o.world[8 + k];
        }
        middle_stays();
        REQUIRE(r.draw(s, &tilted));
        for (int k = 0; k < 3; ++k) {             // and a quarter turn round z
            s.instances[0].world[k] = -o.world[4 + k];
            s.instances[0].world[4 + k] = o.world[k];
            s.instances[0].world[8 + k] = o.world[8 + k];
        }
        middle_stays();
        REQUIRE(r.draw(s, &turned));
        for (const auto* p : {&flat, &tilted, &turned}) CHECK(!close(at(*p, 32, 24), nothing, 20));
    };
    std::vector<uint8_t> px;
    own::Scene none = scene(m);                    // a small square in a corner: a scene of nothing gives no picture
    none.instances[0].world[0] = none.instances[0].world[5] = 0.2f;
    REQUIRE(r.draw(none, &px));
    const std::array<uint8_t, 3> background = {at(px, 32, 24)[0], at(px, 32, 24)[1], at(px, 32, 24)[2]};
    nothing = background.data();
    m.layers[0].normal = 2;
    both();
    CHECK(!close(at(tilted, 32, 24), at(flat, 32, 24), 20));
    CHECK(!close(at(turned, 32, 24), at(flat, 32, 24), 20));
    m.sway = own::Sway::Grass;
    m.extra[0] = m.extra[1] = m.extra[2] = m.extra[12] = 1;
    both();
    CHECK(close(at(tilted, 32, 24), at(flat, 32, 24), 2));
    CHECK(close(at(turned, 32, 24), at(flat, 32, 24), 2));
}

NXTEST(bumps) {
    ViewOf view("normal");
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {{255, 128, 0, 0}}, false);          // along the tangent
    r.put(3, {{128, 255, 0, 0}}, false);          // along the third axis
    r.put(4, {{204, 128, 0, 0}}, false);          // 0.6, 0, 0.8
    std::vector<uint8_t> px, flat;
    const auto picture = [&](const own::Material& m, std::vector<uint8_t>* out, const auto& change) {
        own::Scene s = scene(m);
        change(s);
        return r.draw(s, out);
    };
    const auto nothing = [](own::Scene&) {};
    own::Material m = one(1);
    REQUIRE(picture(m, &flat, nothing));
    CHECK_EQ(seen(flat, 32, 24), "rgb");
    CHECK(at(flat, 32, 24)[2] > at(flat, 32, 24)[0] + 20 && std::abs(at(flat, 32, 24)[0] - at(flat, 32, 24)[1]) <= 2);
    // Along x, along y, and with the tangent's w the other way.
    m.layers[0].normal = 2;
    REQUIRE(picture(m, &px, nothing));
    CHECK(at(px, 32, 24)[0] > at(px, 32, 24)[1] + 20);
    m.layers[0].normal = 3;
    REQUIRE(picture(m, &px, nothing));
    CHECK(at(px, 32, 24)[1] > at(px, 32, 24)[0] + 20);
    // An object that is mirrored in x: a bump along the tangent points the other way, one along the third axis (up in the texture) does not.
    const auto mirror = [](own::Scene& s) { s.instances[0].world[0] = -2; s.instances[0].world[3] = 1; };
    REQUIRE(picture(m, &px, mirror));
    CHECK(at(px, 32, 24)[1] > at(px, 32, 24)[0] + 20);
    m.layers[0].normal = 2;
    REQUIRE(picture(m, &px, mirror));
    CHECK(at(px, 32, 24)[0] + 20 < at(px, 32, 24)[1]);
    // The scale, a mesh without tangents, and a texture that is not there.
    m.layers[0].normal = 4;
    REQUIRE(picture(m, &px, nothing));
    const int full = at(px, 32, 24)[0];
    m.layers[0].normal_scale = 0.5f;
    REQUIRE(picture(m, &px, nothing));
    CHECK(at(px, 32, 24)[0] < full - 5 && at(px, 32, 24)[0] > at(flat, 32, 24)[0] + 5);
    m.layers[0].normal_scale = 0;
    REQUIRE(picture(m, &px, nothing));
    CHECK(close(at(px, 32, 24), at(flat, 32, 24)));
    m.layers[0].normal_scale = 1;
    REQUIRE(picture(m, &px, [](own::Scene& s) { s.draws[0].geometry.tangent = {}; }));
    CHECK(close(at(px, 32, 24), at(flat, 32, 24)));
    m.layers[0].normal = 98;
    REQUIRE(picture(m, &px, nothing));
    CHECK(close(at(px, 32, 24), at(flat, 32, 24)));
    // Layers: the first is flat, the second goes along x, the third along y. Then a detail bump on a flat surface.
    m.layers[0].normal = 0;
    m.layers[1] = {.color = 1, .normal = 2};
    m.layers[2] = {.color = 1, .normal = 3};
    m.blend = own::Blend::Vertex;
    REQUIRE(picture(m, &px, nothing));
    CHECK(close(at(px, 1, 1), at(flat, 32, 24), 12));
    CHECK(at(px, 62, 1)[0] > at(px, 62, 1)[1] + 20);
    CHECK(at(px, 1, 46)[1] > at(px, 1, 46)[0] + 20);
    r.put(5, {{0, 255, 0, 0}}, false);
    m.blend = own::Blend::Detail;
    m.mask = 5;
    REQUIRE(picture(m, &px, nothing));
    CHECK(close(at(px, 32, 24), at(flat, 32, 24)));
    m.detail_normal = 4;
    REQUIRE(picture(m, &px, nothing));
    CHECK(std::abs(at(px, 32, 24)[0] - full) <= 3);
}

// A detail adds to the colour, but nothing throws back more light than it gets: white with something added is still white.
NXTEST(detail_is_never_more_than_white) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.put(2, {{128, 128, 128, 255}});
    r.put(5, {{255, 255, 0, 0}}, false);                  // the detail everywhere, and no dark corners
    r.light = std::make_shared<own::Light>();
    r.light->shadow_strength = 0;
    for (auto* c : {r.light->sun_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    std::fill_n(r.light->sky_color, 3, 0.4f);
    std::vector<uint8_t> px;
    for (const uint64_t color : {1, 2}) {
        own::Material m = one(color);
        m.layers[1].color = m.layers[2].color = color;
        m.blend = own::Blend::Detail;
        m.mask = 5;
        REQUIRE(r.draw(scene(m), &px));
        const int plain = gray(px);
        std::fill_n(m.added, 3, 0.5f);
        REQUIRE(r.draw(scene(m), &px));
        CHECK(plain > 20 && plain < 220);
        if (color == 1) CHECK(std::abs(gray(px) - plain) <= 1);
        else CHECK(gray(px) > plain + 10);
    }
}

NXTEST(rough_and_metal) {
    std::vector<uint8_t> px;
    for (const bool metal : {false, true}) {
        ViewOf view(metal ? "metal" : "roughness");
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed});
        r.put(2, {{0, 0, 0, 0}, {128, 128, 0, 0}, {255, 255, 0, 0}, {255, 255, 0, 0}}, false);   // not to all: metallic and smooth
        own::Material m = one(1);
        REQUIRE(r.draw(scene(m), &px));
        const int none = gray(px);                // rough and not metallic
        CHECK(metal ? none < 5 : none > 150);
        m.layers[0].surface = 2;
        REQUIRE(r.draw(scene(m), &px));
        const int a = gray(px, 8), b = gray(px, 24), c = gray(px, 40);
        CHECK(std::abs(a - none) <= 2);
        CHECK(metal ? a + 20 < b && b + 20 < c : a > b + 20 && b > c + 20);
        CHECK(metal || c > 0);                    // never quite a mirror
        // Detail: one texture for all layers, with repeats of its own.
        r.put(5, {{0, 255, 0, 0}}, false);
        m.layers[1].color = m.layers[2].color = 1;
        m.blend = own::Blend::Detail;
        m.mask = 5;
        m.surface_scale[0] = 0.5f;
        REQUIRE(r.draw(scene(m), &px));
        CHECK(std::abs(gray(px, 24) - a) <= 2 && std::abs(gray(px, 48) - b) <= 2);
        // Layers by a mask: only the second one has it.
        r.put(6, {kRed, kGreen}, false);
        r.put(7, {{255, 255, 0, 0}}, false);
        m.blend = own::Blend::Mask;
        m.mask = 6;
        m.layers[0].surface = 0;
        m.layers[1].surface = 7;
        REQUIRE(r.draw(scene(m), &px));
        CHECK(std::abs(gray(px, 16) - none) <= 2 && std::abs(gray(px, 48) - c) <= 2);
    }
    // In the picture itself metal scatters no light. It mirrors what is around it in its own colour, and the sun.
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 40, 40, 255}});
    r.put(2, {{0, 0, 0, 0}, {255, 0, 0, 0}}, false);
    own::Material m = one(1);
    m.layers[0].surface = 2;
    r.light = std::make_shared<own::Light>();
    REQUIRE(r.draw(scene(m), &px));
    CHECK(gray(px, 16) > 100 && gray(px, 48) > 20);
    CHECK_EQ(seen(px, 48, 24), "r");
    for (auto* c : {r.light->sun_color, r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    REQUIRE(r.draw(scene(m), &px));
    CHECK(gray(px, 48) < 5);
    // It mirrors the light of land that has its own as it does the sun's.
    constexpr float kStops = 3;
    const float gain = 100.0f * 1.44f / own::kDomePi * std::exp2(-kStops);
    r.light->exposure = 1;
    r.light->sun_mirror = 1;
    std::fill_n(r.light->sun_color, 3, 3.0f);
    REQUIRE(r.draw(scene(m), &px));
    const auto lit = px;
    const uint8_t* sun = at(lit, 48, 24);
    CHECK(sun[0] > 40);
    std::fill_n(r.light->sun_color, 3, 0.0f);
    r.put(3, {{255, 255, 255, 255}}, false);
    r.light->land.mask = 3;
    std::copy_n(r.light->sun_direction, 3, r.light->land.way);
    std::fill_n(r.light->land.color, 3, 3.0f / gain);
    r.light->land.stops = kStops;
    REQUIRE(r.draw(scene(m), &px));
    CHECK(close(at(px, 48, 24), sun));
}

NXTEST(glow) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{0, 0, 0, 0}, {255, 0, 0, 0}}, false);
    r.put(3, {kRed});
    std::vector<uint8_t> px;
    own::Material m = one(1);
    REQUIRE(r.draw(scene(m), &px));
    CHECK(gray(px, 16) < 5 && gray(px, 48) < 5);
    m.glow[1] = 1;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 16, 24), "g");
    m.glow_mask = 2;
    REQUIRE(r.draw(scene(m), &px));
    CHECK(at(px, 16, 24)[1] < 5 && at(px, 48, 24)[1] > 100);
    m.layers[0].uv_scale[0] = 2;                   // it repeats as the colour does
    REQUIRE(r.draw(scene(m), &px));
    CHECK(at(px, 20, 24)[1] > 100 && at(px, 40, 24)[1] < 50);
    m.thin_film = true;                            // here it does not
    REQUIRE(r.draw(scene(m), &px));
    CHECK(at(px, 20, 24)[1] < 50 && at(px, 40, 24)[1] > 100);
    m.thin_film = false;
    m.layers[0].uv_scale[0] = 1;
    own::Scene turned = scene(m);                  // its first uv goes up and not to the right
    turned.draws[0].geometry.uv = attr(offsetof(Vertex, uv2) + 4, VK_FORMAT_R32G32_SFLOAT);
    REQUIRE(r.draw(turned, &px));
    CHECK(close(at(px, 16, 24), at(px, 48, 24)));
    turned.materials[0].blend = own::Blend::Tint;  // here the mask lies on the second one
    REQUIRE(r.draw(turned, &px));
    CHECK(at(px, 16, 24)[1] < 5 && at(px, 48, 24)[1] > 100);
    m.glow_mask = 99;                              // not there: it does not glow
    REQUIRE(r.draw(scene(m), &px));
    CHECK(at(px, 48, 24)[1] < 5);
    // Tinted by the surface: green light on red gives none.
    m = one(3);
    m.glow[1] = 4;
    REQUIRE(r.draw(scene(m), &px));
    CHECK(at(px, 32, 24)[1] > 100);
    m.glow_albedo = 1;
    REQUIRE(r.draw(scene(m), &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    // A pattern that mixes two colours of light and climbs with the clock: the square is turned so that its u goes up.
    r.put(4, {{255, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}, false);
    m = one(1);
    m.glow[1] = 1;
    m.pattern = 4;
    m.extra[2] = m.extra[3] = m.extra[4] = m.extra[5] = m.extra[6] = 1;
    const auto after = [&](float time) {
        own::Scene s = scene(m);
        const float turned[12] = {0, -2, 0, 1, 2, 0, 0, -1, 0, 0, 1, 0.5f};
        std::copy_n(turned, 12, s.instances[0].world);
        s.time = time;
        return r.draw(s, &px);
    };
    REQUIRE(after(0.5f));                          // it is half way up
    CHECK_EQ(seen(px, 32, 30), "g");
    CHECK_EQ(seen(px, 32, 38), "b");
    REQUIRE(after(100.5625f));
    CHECK_EQ(seen(px, 32, 25), "b");
    CHECK_EQ(seen(px, 32, 38), "g");
    m.pattern = 99;                                // not there: only the second colour
    REQUIRE(after(0.5f));
    CHECK_EQ(seen(px, 32, 30), "b");
}

NXTEST(sides) {
    ViewOf view("normal");
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    std::vector<uint8_t> px, front;
    const auto turned = [](own::Scene& s) { std::swap(s.instances[0].world[0], s.instances[0].world[1]); std::swap(s.instances[0].world[4], s.instances[0].world[5]); };
    for (const bool top_first : {false, true}) {   // the two ways up of a picture
        own::Material m = one(1);
        m.two_sided = false;
        own::Scene s = scene(m);
        REQUIRE(r.draw(s, &front, 6, top_first));
        CHECK(at(front, 32, 24)[2] > at(front, 32, 24)[0] + 20);   // it faces us, and is there
        // The same square in the other order round: x and y change places, which mirrors it. The normal still faces us.
        turned(s);
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(close(at(px, 32, 24), at(front, 32, 24)));
        // Its back: turned half round about x. Nothing of a one-sided material, and a two-sided one shows a normal towards us.
        s = scene(m);
        s.instances[0].world[5] = -2;
        s.instances[0].world[7] = 1;
        s.instances[0].world[10] = -1;
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(!close(at(px, 32, 24), at(front, 32, 24), 10));
        s.materials[0].two_sided = true;
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(close(at(px, 32, 24), at(front, 32, 24)));
        s.materials[0].back_turns_z = true;        // its z is all of this normal
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(close(at(px, 32, 24), at(front, 32, 24)));
        s.materials[0].back_turns = false;
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(at(px, 32, 24)[2] < 10);             // it stays: away from us
        // A mirrored and a plain object in one draw: both are there.
        s = scene(m);
        turned(s);
        own::Instance o = scene(m).instances[0];
        o.world[11] = 0.75f;
        s.instances[0].world[3] = 0;               // the mirrored one covers the right half only
        s.instances[0].world[1] = 1;
        o.world[0] = 1;
        s.instances.push_back(o);
        s.draws[0].instance_count = 2;
        REQUIRE(r.draw(s, &px, 6, top_first));
        CHECK(close(at(px, 16, 24), at(front, 32, 24)) && close(at(px, 48, 24), at(front, 32, 24)));
    }
}

namespace {
// A square on the ground's plane (z = 0) over the whole picture, seen from z = 2 with a real perspective. see_through adds more in front of it.
own::Scene ground(const own::Material& m) {
    own::Scene s = scene(m);
    const float rows[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::copy_n(rows, 16, s.view_projection);
    float* w = s.instances[0].world;
    w[0] = w[5] = 4;
    w[3] = w[7] = -2;
    w[11] = 0;
    return s;
}
void see_through(own::Scene& s, float z, const own::Material& m, own::ClearLook look) {
    own::Instance o = s.instances[0];
    o.world[11] = z;
    o.material_index = look.material = static_cast<uint32_t>(s.materials.size());
    s.materials.push_back(m);
    s.clear_looks.push_back(look);
    s.clear_draws.push_back({s.draws[0].geometry, static_cast<uint32_t>(s.instances.size()), 1});
    s.instances.push_back(o);
}
void set(float (&to)[4], std::array<float, 4> v) { std::copy_n(v.begin(), 4, to); }
own::ClearLook clear_water() {                            // bends what is behind it and adds nothing
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 1, 0});
    set(l.deep, {0, 0, 1, 0});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    return l;
}
}  // namespace

// A lamp is mirrored in a surface like a sun that stands in the same direction, also when it gives nothing else.
NXTEST(lamp_highlights) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{128, 128, 128, 255}});
    r.put(2, {{153, 128, 0, 0}}, false);                  // metal 0.6, roughness 0.5
    own::Material m = one(1);
    m.layers[0].surface = 2;
    r.light = std::make_shared<own::Light>();
    for (auto* c : {r.light->sun_color, r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    r.light->shadow_strength = 0;
    r.light->sun_mirror = 1;                              // the sun's own share. A lamp has its gain for that
    r.light->sun_direction[0] = r.light->sun_direction[1] = 0;
    r.light->sun_direction[2] = 1;
    std::vector<uint8_t> px;
    const auto row = [&](const own::Material& of) {
        CHECK(r.draw(ground(of), &px));
        std::vector<int> v;
        for (uint32_t x = 0; x < 64; x += 4) v.push_back(gray(px, x));
        return v;
    };
    const int off = row(m)[8];
    CHECK(off < 3);
    std::fill_n(r.light->sun_color, 3, 0.8f);
    const auto sun = row(m);
    std::fill_n(r.light->sun_color, 3, 0.0f);
    own::LocalLight& lamp = r.light->local.emplace_back();
    lamp.kind = own::LocalKind::Box;                      // its light comes straight down
    std::fill_n(lamp.color, 3, 0.8f);
    lamp.position[2] = 1;
    lamp.direction[2] = -1;
    lamp.radius = 6;
    lamp.half_width = lamp.half_height = 6;
    lamp.box[0] = lamp.box[5] = lamp.box[10] = 1;
    lamp.box[11] = -1;
    const auto box = row(m);
    for (size_t i = 0; i < sun.size(); ++i) CHECK(std::abs(box[i] - sun[i]) <= 1);
    CHECK(box[8] > box[0] + 10 && box[0] > 30);
    // Each half of it on its own.
    lamp.gains[2] = 0;
    const int highlight = row(m)[8];
    lamp.gains[2] = 1;
    lamp.gains[3] = 0;
    const int soft = row(m)[8];
    CHECK(highlight > 20 && soft > 20 && box[8] > highlight && box[8] > soft);
    // What mirrors nothing, and what gives the world nothing.
    lamp.gains[2] = 0;
    lamp.gains[3] = 1;
    const int plain = row(one(1))[8];
    CHECK_EQ(plain, off);
    lamp.gains[0] = 0;
    const int none = row(m)[8];
    CHECK_EQ(none, off);
    lamp.gains[0] = 1;
    for (const auto kind : {own::LocalKind::Point, own::LocalKind::Spot}) {
        lamp.kind = kind;
        CHECK(row(m)[8] > 20);
    }
    // A shining rectangle has no highlight, and no mark takes its soft light away.
    lamp.kind = own::LocalKind::Rectangle;
    lamp.right[0] = 1;
    const int window = row(m)[8];
    lamp.gains[2] = 1;
    lamp.gains[3] = 0;
    CHECK(window > 20);
    const int unmarked = row(m)[8];
    CHECK_EQ(unmarked, window);
    // The programs for one layer and for common materials do not know its light, so a thing with layers gets the one for all as well.
    lamp.gains[2] = 0;
    own::Material layered = m;
    layered.blend = own::Blend::Vertex;
    for (int i = 1; i < 3; ++i) layered.layers[i] = m.layers[0];
    const int in_layers = row(layered)[8];
    CHECK(std::abs(in_layers - window) <= 1);
    CHECK_EQ(r.own.stats().common_batches, 0u);
    own::all_common_for_test = true;                 // to them it is an ordinary lamp, which without its marks gives nothing
    const int unknown = row(layered)[8];
    own::all_common_for_test = false;
    CHECK_EQ(unknown, off);
    CHECK(r.own.stats().common_batches > 0);
    r.light->local.clear();
    const int without = row(layered)[8];
    CHECK_EQ(without, off);
    CHECK(r.own.stats().common_batches > 0);
}

namespace {
// What a shining rectangle gives a place, step by step as the game goes: the planes through the place and each side, the angles between them, a fade by
// the distance to the middle, and five cosines. right, up and out: its two sides and the way that it shines.
struct Window {
    std::array<double, 3> middle, right, up, out;
    double half_width, half_height, range;
    double at(std::array<double, 3> place, const std::array<double, 3>* normal) const {   // normal: null for people
        using V = std::array<double, 3>;
        const auto dot = [](const V& a, const V& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        const auto unit = [&](V a) { const double l = std::sqrt(dot(a, a)); for (double& v : a) v /= l; return a; };
        const auto cross = [](const V& a, const V& b) { return V{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
        V to{}, corner[4];
        for (size_t i = 0; i < 3; ++i) {
            to[i] = middle[i] - place[i];
            const double a = right[i] * half_width, b = up[i] * half_height;
            corner[0][i] = to[i] - a - b;
            corner[1][i] = to[i] + a - b;
            corner[2][i] = to[i] + a + b;
            corner[3][i] = to[i] - a + b;
        }
        if (dot(to, out) >= 0) return 0;
        double angle = -2 * 3.14159265358979, facing = 0;
        V side[4];
        for (int i = 0; i < 4; ++i) side[i] = unit(cross(corner[i], corner[(i + 1) % 4]));
        for (int i = 0; i < 4; ++i) angle += std::acos(std::clamp(-dot(side[i], side[(i + 1) % 4]), -1.0, 1.0));
        const double q = dot(to, to) / (range * range), fade = std::clamp(1 - q * q, 0.0, 1.0);
        if (!normal) return angle / 3.14159265358979 * fade * fade;
        for (const V& c : corner) facing += std::clamp(dot(*normal, unit(c)), 0.0, 1.0);
        facing += std::clamp(dot(*normal, unit(to)), 0.0, 1.0);
        return 0.2 * angle * facing * fade * fade;
    }
};
}  // namespace

// A window lights the ground by how large it is seen from there, and fades with the distance from its middle.
NXTEST(lamp_like_a_window) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.light = std::make_shared<own::Light>();
    for (auto* c : {r.light->sun_color, r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    r.light->shadow_strength = 0;
    own::LocalLight& lamp = r.light->local.emplace_back();
    std::vector<uint8_t> px;
    const auto lit = [&](float strength, uint32_t x) {
        std::fill_n(lamp.color, 3, strength);
        CHECK(r.draw(ground(one(1)), &px));
        return gray(px, x);
    };
    // As bright as this: a box lamp of a known strength straight above.
    lamp.kind = own::LocalKind::Box;
    lamp.position[2] = 1;
    lamp.direction[2] = -1;
    lamp.radius = 6;
    lamp.right[0] = 1;
    lamp.half_width = lamp.half_height = 6;
    lamp.box[0] = lamp.box[5] = lamp.box[10] = 1;
    lamp.box[11] = -1;
    const int known = lit(0.3f, 32), half = lit(0.15f, 32), none = lit(0, 32);
    CHECK(none < 3 && half > 30 && known > half + 20 && known < 230);
    lamp.kind = own::LocalKind::Rectangle;
    const std::array<double, 3> up{0, 0, 1};
    const auto same = [&](const Window& w) {
        for (size_t i = 0; i < 3; ++i) {
            lamp.position[i] = static_cast<float>(w.middle[i]);
            lamp.direction[i] = static_cast<float>(w.out[i]);
            lamp.right[i] = static_cast<float>(w.right[i]);
        }
        lamp.half_width = static_cast<float>(w.half_width);
        lamp.half_height = static_cast<float>(w.half_height);
        lamp.radius = static_cast<float>(w.range);
        for (const uint32_t x : {8u, 32u, 56u}) {
            const double give = w.at({(x + 0.5) / 16 - 2, 0.5 / 12, 0}, &up);   // the ground from -2 to 2 on 64 x 48 points
            if (give <= 0) {
                CHECK_EQ(lit(1000, x), none);
                continue;
            }
            const int got = lit(static_cast<float>(0.3 / give), x);
            if (std::abs(got - known) > 2) std::printf("      height %.2f, x %u: %d for %d\n", w.middle[2], x, got, known);
            CHECK(std::abs(got - known) <= 2);
        }
    };
    for (const double part : {0.1, 0.25, 0.5, 0.7, 0.9})      // of the range, straight above
        same({{0, 0, 4 * part}, {1, 0, 0}, {0, -1, 0}, {0, 0, -1}, 0.5, 0.3, 4});
    same({{-1, 0, 0.6}, {0, 1, 0}, {0, 0, 1}, {1, 0, 0}, 0.4, 0.5, 4});     // in a wall: only what lies before it, and a grazing angle
    same({{0, 0, 0.6}, {0, 1, 0}, {0.6, 0, 0.8}, {0.8, 0, -0.6}, 0.8, 0.3, 3});
    same({{0, 0, 0.05}, {1, 0, 0}, {0, -1, 0}, {0, 0, -1}, 3, 3, 4});       // close to a large pane the light stays finite
}

// A leaf whose normal points away from the camera mirrors neither the sky nor the sun. Everything else does, as if it were seen along its surface.
NXTEST(leaves_from_behind) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.put(2, {{255, 0, 0, 0}}, false);                    // rough metal: all of its light is mirrored
    own::Material m = one(1);
    m.layers[0].surface = 2;
    m.back_turns = false;
    r.light = std::make_shared<own::Light>();
    std::vector<uint8_t> px;
    r.light->shadow_strength = 0;
    r.light->sun_mirror = 1;
    std::fill_n(r.light->sun_color, 3, 0.0f);
    for (const bool sun : {false, true}) {                // only the sky, then only the sun
        if (sun) {
            for (auto* c : {r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
            std::fill_n(r.light->sun_color, 3, 4.0f);
        }
        int seen_as[2][2];
        for (const bool away : {false, true}) {
            for (const bool leaf : {false, true}) {
                m.casts = leaf ? own::Casts::Leaves : own::Casts::Nothing;
                own::Scene s = ground(m);
                if (away) s.instances[0].world[10] = -1;   // only its normal: the square is flat
                r.light->sun_direction[2] = std::copysign(r.light->sun_direction[2], away ? -1.0f : 1.0f);   // on the side of the normal
                REQUIRE(r.draw(s, &px));
                seen_as[away][leaf] = gray(px);
            }
        }
        CHECK(seen_as[0][0] > 20);
        CHECK_EQ(seen_as[0][1], seen_as[0][0]);
        CHECK(seen_as[1][0] > 20);
        CHECK(seen_as[1][1] < 3);
    }
}

// The nearer one is over the other, whichever comes first in the list. What is behind something solid is not seen.
NXTEST(see_through_in_order) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    std::vector<uint8_t> px, other;
    own::Scene s = ground(one(1));
    const auto pool = [](std::array<float, 4> color) {
        own::ClearLook l;
        set(l.shallow, color);
        set(l.deep, color);
        l.shore[0] = 1000;
        l.specular = l.sky_mirror = 0;
        return l;
    };
    see_through(s, 0.5f, one(0), pool({1, 0, 0, 1}));
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK_EQ(r.own.stats().see_through, 1u);
    see_through(s, 1.0f, one(0), pool({0, 0, 1, 1}));
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "b");
    std::swap(s.clear_draws[0], s.clear_draws[1]);
    REQUIRE(r.draw(s, &other));
    CHECK(px == other);
    s.instances[2].world[11] = -0.5f;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK_EQ(r.own.stats().dropped, 0u);
    // Without its material's look, or beyond the lists, a thing is left out.
    s.clear_looks.pop_back();
    s.clear_draws.push_back({s.draws[0].geometry, 7, 1});
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK_EQ(r.own.stats().dropped, 2u);
    // Nothing solid behind it (the square lies behind the camera), and then nothing to see through: neither is an error.
    s = ground(one(1));
    see_through(s, 0.5f, one(0), pool({1, 0, 0, 1}));
    s.instances[0].world[11] = 5;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    s.clear_draws.clear();
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(r.own.stats().see_through, 0u);
}

// A place with nothing solid in it still has its materials: see-through things read theirs from the same list.
NXTEST(only_see_through) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    std::vector<uint8_t> px;
    own::ClearLook l;
    set(l.shallow, {1, 0, 0, 1});
    set(l.deep, {1, 0, 0, 1});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    s.draws.clear();
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK_EQ(r.own.stats().see_through, 1u);
    CHECK_EQ(r.own.stats().materials, 2u);
    // The same with nothing but fog in a mesh, which is drawn last of all. One that cannot be drawn leaves nothing, and that is no picture.
    l.kind = own::ClearLook::Kind::Fog;
    l.fog[0] = 0.25f;
    s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    s.draws.clear();
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    CHECK_EQ(r.own.stats().see_through, 1u);
    s.clear_draws[0].geometry.index_address = 1;
    CHECK(!r.draw(s, &px));
}

// Sheets of fog go one over the other in the order of the list, whichever is nearer. Water does not: the nearer one covers the other.
NXTEST(sheets_of_fog_in_their_order) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    std::vector<uint8_t> px;
    own::ClearLook red, blue;
    red.kind = blue.kind = own::ClearLook::Kind::Fog;
    set(red.shallow, {1, 0, 0, 1});
    set(red.deep, {1, 0, 0, 1});
    set(blue.shallow, {0, 0, 1, 1});
    set(blue.deep, {0, 0, 1, 1});
    red.fog[0] = blue.fog[0] = 0.25f;
    for (const float first : {0.4f, 0.6f}) {
        own::Scene s = ground(one(1));
        see_through(s, first, one(0), red);
        see_through(s, 0.5f, one(0), blue);
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(r.own.stats().see_through, 2u);
        CHECK_EQ(seen(px, 32, 24), "b");
        std::swap(s.clear_draws[0], s.clear_draws[1]);
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(seen(px, 32, 24), "r");
    }
}

// The first picture of a view whose exposure is measured in the picture. Fog in a mesh is given as it is shown, and people's glow goes by the picture as
// it is shown: both take what was measured just before them, whatever the light's own estimate says, and are in it as in the pictures after it.
NXTEST(first_picture_of_a_view) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{186, 186, 186, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    own::Exposure& e = r.effects->exposure;
    e.by_light = false;
    e.low = 0;
    e.high = 1;
    e.min_ev = -30;
    e.max_ev = 30;
    e.brighter_speed = e.darker_speed = 1e6f;
    own::Scene misty = ground(one(1)), plain = ground(one(1));
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Fog;
    set(l.shallow, {0.08f, 0.08f, 0.08f, 1});               // darker than the ground is shown
    l.fog[0] = 0.25f;
    see_through(misty, 0.5f, one(0), l);
    const auto people = std::make_shared<own::Characters>();   // before the ground, all over the picture
    people->materials.push_back(one(1));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    auto& bone = people->bones.emplace_back();
    bone.row[0][0] = bone.row[1][1] = 4;
    bone.row[0][3] = bone.row[1][3] = -2;
    bone.row[2][2] = 1;
    bone.row[2][3] = 0.4f;
    auto& mesh = people->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = plain.draws.front().geometry;
    mesh.material_index = 0;
    const auto shown = [&](const own::Scene& s, float estimate, int frames) {
        std::vector<uint8_t> px;
        r.light = std::make_shared<own::Light>();
        r.light->exposure = estimate;
        ++r.effects->view;
        CHECK(r.draw(s, &px, frames));
        return px.empty() ? -1 : gray(px);
    };
    const int later = shown(misty, 1, 4), ground_only = shown(plain, 1, 1);
    CHECK(later > 20 && later < ground_only - 20);
    for (const float estimate : {1.0f / 4096, 1.0f, 4096.0f}) {
        const int first = shown(misty, estimate, 1);
        CHECK(std::abs(first - later) <= 2);
        if (std::abs(first - later) > 2) std::printf("      estimate %g: fog %d, later %d\n", estimate, first, later);
    }
    r.people = people;
    const int without = shown(plain, 1, 1);
    r.effects->people_glow = {0.5f, 1};
    const int glowing = shown(plain, 1, 1);
    CHECK(glowing > without + 10);
    // As much light as shown gives as much glow: the same with a hundredth of the light.
    r.effects->people_glow.amount = 0;
    const auto dim = [&](float amount) {
        std::vector<uint8_t> px;
        r.effects->people_glow.amount = amount;
        r.light = std::make_shared<own::Light>();
        for (auto* c : {r.light->sun_color, r.light->sky_color, r.light->ground_color})
            for (int i = 0; i < 3; ++i) c[i] *= 0.01f;
        r.light->exposure = 100;
        ++r.effects->view;
        CHECK(r.draw(plain, &px, 1));
        return px.empty() ? -1 : gray(px);
    };
    const int dark = dim(0), dark_glowing = dim(0.5f);
    CHECK(std::abs(dark - without) <= 8 && std::abs(dark_glowing - glowing) <= 8);
    if (std::abs(dark_glowing - glowing) > 8) std::printf("      glow %d on %d, in little light %d on %d\n", glowing, without, dark_glowing, dark);
}

// Looks on while commands are recorded: a pass that goes on with a picture has to wait for what an earlier one wrote into it. Validation says nothing of
// a missing wait between two passes that both draw into it. Make it after the device and before the pictures.
class Waits {
public:
    int loads = 0, missing = 0;            // passes that go on with a colour, and those of them that did not wait
    Waits() {
        me_ = this;
        view_ = std::exchange(vkCreateImageView, [](VkDevice d, const VkImageViewCreateInfo* i, const VkAllocationCallbacks* a, VkImageView* out) -> VkResult {
            const VkResult r = me_->view_(d, i, a, out);
            if (r == VK_SUCCESS) me_->image_[*out] = i->image;
            return r;
        });
        begin_ = std::exchange(vkCmdBeginRendering, [](VkCommandBuffer cb, const VkRenderingInfo* i) {
            for (uint32_t n = 0; n < i->colorAttachmentCount; ++n) me_->use(i->pColorAttachments[n]);
            me_->begin_(cb, i);
        });
        barrier_ = std::exchange(vkCmdPipelineBarrier2, [](VkCommandBuffer cb, const VkDependencyInfo* i) {
            for (uint32_t n = 0; n < i->memoryBarrierCount; ++n)
                for (auto& [image, state] : me_->state_) state = after(state, i->pMemoryBarriers[n]);
            for (uint32_t n = 0; n < i->imageMemoryBarrierCount; ++n) {
                State& state = me_->state_[i->pImageMemoryBarriers[n].image];
                state = after(state, i->pImageMemoryBarriers[n]);
            }
            me_->barrier_(cb, i);
        });
    }
    ~Waits() {
        vkCreateImageView = view_;
        vkCmdBeginRendering = begin_;
        vkCmdPipelineBarrier2 = barrier_;
    }

private:
    enum State { Seen, Written, OnItsWay };   // the next pass may go on with it; it was drawn into; something else has waited for that
    template<class B> static State after(State s, const B& b) {
        if (s == Written && !((b.srcStageMask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) && (b.srcAccessMask & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT))) return s;
        return b.dstAccessMask & VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT ? Seen : s == Seen ? Seen : OnItsWay;
    }
    void use(const VkRenderingAttachmentInfo& a) {
        State& s = state_[image_[a.imageView]];
        if (a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
            ++loads;
            missing += s != Seen;
        }
        s = Written;
    }
    static inline Waits* me_ = nullptr;
    PFN_vkCreateImageView view_;
    PFN_vkCmdBeginRendering begin_;
    PFN_vkCmdPipelineBarrier2 barrier_;
    std::map<VkImageView, VkImage> image_;
    std::map<VkImage, State> state_;
};

// Water is drawn in a pass of its own, over the solid things and the sky. That holds for water that bends what is behind it, for which the picture is
// copied in between, and for water that does not.
NXTEST(water_waits_for_the_sky) {
    Rig r;
    REQUIRE(r.make());
    Waits waits;                           // no picture of the renderer's is made before the first frame
    r.put(1, {kGreen});
    std::vector<uint8_t> px;
    for (const auto kind : {own::ClearLook::Kind::Water, own::ClearLook::Kind::BentWater}) {
        own::ClearLook l;
        l.kind = kind;
        set(l.shallow, {1, 0, 0, 1});
        set(l.deep, {1, 0, 0, 1});
        l.shore[0] = 1000;
        l.specular = l.sky_mirror = 0;
        own::Scene s = ground(one(1));
        see_through(s, 0.5f, one(0), l);
        waits.loads = waits.missing = 0;
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(r.own.stats().see_through, 1u);
        std::printf("    %s: %d passes go on with a picture, %d of them did not wait\n", kind == own::ClearLook::Kind::Water ? "plain" : "bent", waits.loads, waits.missing);
        CHECK(waits.loads >= 6);           // one in each frame at least
        CHECK_EQ(waits.missing, 0);
    }
}

// At another size every picture of ours is made anew, and the old ones are kept until no frame uses them. There is no memory for the list of those, at each
// of its places in turn: that frame is lost, and later ones are as ever, at the new size or back at the old one. Nothing is given up twice (Rig, validation).
NXTEST(no_memory_to_keep_what_is_replaced) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    own::Scene s = ground(one(1));
    s.instances[0].world[3] = 0;                        // the left half is sky: the light at its edge is seen
    see_through(s, 0.5f, one(0), clear_water());
    s.clear_looks.back().specular = 1;
    constexpr float kView[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 1};   // a camera with directions: a sky needs them
    std::copy_n(kView, 16, s.view_projection);
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->bloom.strength = 0.5f;
    e->soft_glow.amount = 0.5f;
    e->fog.ramp = {{0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}};
    e->fog.start = 0;
    e->fog.end = 4;
    e->sky.ramp = {{60, 60, 60}, {180, 180, 180}};      // the light at its edge comes with a sky only
    e->rim.amount = 1;
    e->rim.start = e->rim.end = 0;
    std::fill_n(e->rim.weights, 4, 0.25f);
    r.effects = e;
    constexpr VkExtent2D kSizes[2] = {{96, 72}, {128, 64}};   // the light at the edge of the sky needs 64 at least
    std::vector<uint8_t> as_ever[2], px;
    bool thrown = false;
    const auto frames = [&](VkExtent2D size, int n) {
        own::FrameScene f;
        f.effects = e;
        f.world = std::shared_ptr<const own::Scene>(std::shared_ptr<void>(), &s);
        VkImageView v = VK_NULL_HANDLE;
        for (int i = 0; i < n; ++i) {
            FrameInfo fi;
            uint32_t w = 0, h = 0;
            if (!r.rend->begin_frame(&fi)) return false;
            if (n > 1 && i == n - 1) r.rend->capture_next_frame(&px, &w, &h);
            v = VK_NULL_HANDLE;
            try {
                v = r.own.record(fi.cmd, fi.slot, f, size, false, VK_NULL_HANDLE, resolve, texture, {}, {});
            } catch (const std::bad_alloc&) {
                thrown = true;
                r.own.discard();
            }
            r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.blank.view, size, nullptr, false);
            r.rend->end_frame();
        }
        return v != VK_NULL_HANDLE;
    };
    for (int i : {1, 0}) {
        REQUIRE(frames(kSizes[i], 8));
        as_ever[i] = px;
    }
    CHECK(as_ever[0] != as_ever[1]);
    e->rim.amount = 0;
    REQUIRE(frames(kSizes[0], 8));
    CHECK(px != as_ever[0]);
    e->rim.amount = 1;
    REQUIRE(frames(kSizes[0], 8));
    CHECK(px == as_ever[0]);
    int size = 0;
    for (const bool back : {false, true}) {
        int n = 1;
        for (;; ++n) {
            const int next = 1 - size;
            thrown = false;
            own::retired_throws_for_test = n;
            const bool drawn = frames(kSizes[next], 1);
            own::retired_throws_for_test = 0;
            CHECK_EQ(drawn, !thrown);
            size = back && thrown ? size : next;
            REQUIRE(frames(kSizes[size], 8));
            CHECK(px == as_ever[size]);
            if (!thrown) break;
        }
        std::printf("    %d places, then %s\n", n - 1, back ? "back at the old size" : "at the new one");
        CHECK(n > 12);
    }
}

// Water that has faded away before the camera leaves no depth behind: the fog that lies between it and the ground is still seen.
NXTEST(faded_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    r.effects->fog.ramp.assign(2, {0, 0, 5000});
    r.effects->fog.start = 1.6f;                          // the camera is 1.5 away from the water and 2 from the ground
    r.effects->fog.end = 1.9f;
    std::vector<uint8_t> px;
    own::ClearLook l;
    set(l.shallow, {1, 0, 0, 1});
    set(l.deep, {1, 0, 0, 1});
    l.shore[0] = 1000;
    l.specular = 0;
    l.sky_mirror = 0;
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "r");
    s.clear_looks[0].whole = 0;
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 32, 24), "b");                      // the ground has its own fog, not that of the water's distance
}

// The driver refuses the water's pipeline: no picture of ours has a hole instead of it. Without water there is one.
NXTEST(water_without_a_pipeline) {
    struct Driver {
        Driver() { own::pipeline_result_for_test = [](const char* name) { return std::strcmp(name, "water") ? VK_SUCCESS : VK_ERROR_UNKNOWN; }; }
        ~Driver() { own::pipeline_result_for_test = nullptr; }
    } const driver;
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    std::vector<uint8_t> px;
    own::Scene s = ground(one(1));
    CHECK(r.draw(s, &px));
    own::ClearLook l;
    set(l.shallow, {1, 0, 0, 1});
    set(l.deep, {1, 0, 0, 1});
    l.shore[0] = 1000;
    see_through(s, 0.5f, one(0), l);
    CHECK(!r.draw(s, &px));
    CHECK(r.draw(ground(one(1)), &px));
}

// There is no memory for where the things stand: a picture without the ground, the water or the people is not shown. With memory it comes back.
NXTEST(places_without_memory) {
    static std::string_view none;
    static int asked;
    struct Hook {
        Hook() {
            allocation_result_for_test = [](const char* name) {
                if (none != name) return VK_SUCCESS;
                ++asked;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            };
        }
        ~Hook() { allocation_result_for_test = nullptr; }
    } const hook;
    own::ClearLook l;
    set(l.shallow, {1, 0, 0, 1});
    set(l.deep, {1, 0, 0, 1});
    l.shore[0] = 1000;
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    const auto people = std::make_shared<own::Characters>();
    people->materials.push_back(one(1));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    own::Instance o = s.instances[0];
    o.world[11] = 0.75f;
    std::copy_n(o.world, 12, &people->bones.emplace_back().row[0][0]);
    auto& mesh = people->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = s.draws[0].geometry;
    mesh.material_index = 0;
    struct Hears {
        int lines = 0;
        Hears() { log_set_sink([](LogLevel, const char* line, void* me) { static_cast<Hears*>(me)->lines += std::strstr(line, "no memory for ") && std::strstr(line, " bytes. "); }, this); }
        ~Hears() { log_set_sink(nullptr, nullptr); }
    } hears;
    for (const char* name : {"own instances", "own see-through instances", "own see-through looks", "own characters", "own materials", "own depth behind"}) {
        none = "-";
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kGreen});
        r.people = people;
        std::vector<uint8_t> px;
        none = name;
        asked = 0;
        hears.lines = 0;
        for (int i = 0; i < 3; ++i) CHECK_MSG(!r.draw(s, &px, 1), name);
        CHECK(asked > 0);
        const bool picture = none == "own depth behind";   // is not tried again in the very next frame, and tells it in its own words
        if (!picture) CHECK_MSG(hears.lines == 1, name + std::string(": ") + std::to_string(hears.lines));
        none = "-";
        for (int i = 0; picture && i < 8 && !r.draw(s, &px, 1); ++i) {}
        CHECK_MSG(r.draw(s, &px), name);
        CHECK_MSG(seen(px, 32, 24) == "g", name);         // whoever stands before the water
    }
    // Told once for each shortage, and again for the next.
    own::Shortage n;
    hears.lines = 0;
    CHECK(!n.note(false, "a buffer", 1) && !n.note(false, "a buffer", 1));
    CHECK_EQ(hears.lines, 1);
    CHECK(n.note(true, "a buffer", 1) && !n.note(false, "a buffer", 1));
    CHECK_EQ(hears.lines, 2);
}

// A battle with hidden ground gets our picture back after a frame without memory, also when the cover was up before.
NXTEST(hidden_ground_without_memory) {
    static std::string_view none;
    struct Hook {
        Hook() { allocation_result_for_test = [](const char* name) { return none == name ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; }; }
        ~Hook() { allocation_result_for_test = nullptr; }
    } const hook;
    own::Scene s = scene(one(1));
    const float projection[16] = {1, 0, 0, 0, 0, 0, 4.0f / 3, 0, 0, 0, 0, 0.1f, 0, -1, 0, 16};
    std::copy_n(projection, 16, s.view_projection);
    const float floor[12] = {32, 0, 0, -16, 0, 0, -1, 0, 0, 32, 0, -16};
    std::copy_n(floor, 12, s.instances.front().world);
    auto view = std::make_shared<own::Sight>();
    s.sight = view;
    view->owner = 1;
    view->pattern = 2;
    view->scale = 1.5f;
    view->colour[1] = 1;
    view->opacity = 0.8f;
    view->cell = 1;
    view->high = 8;
    view->weight = 0.75f;
    view->mask = true;
    for (const bool shown : {false, true}) {
        for (const char* name : {"own scene colour", "own instances", "own materials", "own normals and material", "own picture"}) {
            const std::string what = name + std::string(shown ? ", shown before" : "");
            view->battle = std::make_shared<own::SightBattle>();
            view->battle->shown = shown;
            none = "-";
            Rig r;
            REQUIRE(r.make());
            r.put(1, {{0, 0, 0, 255}});
            r.put(2, {{255, 255, 255, 255}}, false);
            std::vector<uint8_t> px;
            none = name;
            CHECK_MSG(!r.draw(s, &px, 1), what);
            CHECK_MSG(!view->battle->refused.load(), what);
            if (none == "own instances" || none == "own materials") CHECK_MSG(r.own.refused(), what);   // so ours comes back once it is steady
            none = "-";
            int waited = 0;
            while (waited < 2 * int{own::kPipelineRetry} && !r.draw(s, &px, 1)) ++waited;
            CHECK_MSG(waited <= int{own::kPipelineRetry} && r.own.stats().hidden_ground && view->battle->shown.load(), what + ": " + std::to_string(waited));
        }
    }
    // The picture gets another size in the middle of the battle.
    for (const char* name : {"own scene colour", "own normals and material", "own picture"}) {
        view->battle = std::make_shared<own::SightBattle>();
        none = "-";
        Rig r;
        REQUIRE(r.make());
        r.put(1, {{0, 0, 0, 255}});
        r.put(2, {{255, 255, 255, 255}}, false);
        std::vector<uint8_t> px;
        REQUIRE(r.draw(s, &px));
        CHECK_MSG(view->battle->shown.load(), name);
        r.extent = {2 * kW, 2 * kH};
        none = name;
        CHECK_MSG(!r.draw(s, &px, 1), name);
        CHECK_MSG(!view->battle->refused.load(), name);
        none = "-";
        int waited = 0;
        while (waited < 2 * int{own::kPipelineRetry} && !r.draw(s, &px, 1)) ++waited;
        CHECK_MSG(waited <= int{own::kPipelineRetry} && r.own.stats().hidden_ground, name + std::string(": ") + std::to_string(waited));
    }
    none = {};
}

// It lies over the screen, not over the mesh, and hides the ground but not what stands before it.
NXTEST(picture_behind_everything) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    r.put(2, {kRed, kBlue});
    std::vector<uint8_t> px;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Picture;
    l.picture = one(2).layers[0].color;
    l.level = 1000;
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 8, 24), "r");
    CHECK_EQ(seen(px, 56, 24), "b");
    s.instances[1].world[3] += 0.4f;                      // it moves, the picture stays
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 28, 24), "r");
    CHECK_EQ(seen(px, 36, 24), "b");
    s.instances[1].world[11] = -0.5f;                     // behind the ground
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 56, 24), "g");
    s.instances[1].world[11] = 0.5f;
    s.clear_looks[0].picture = 0;                         // without it the thing is left out
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(seen(px, 56, 24), "g");
}

// The camera turns and the picture stays where it is on the screen: it has no motion. What stands before it and what is beside it has the camera's.
NXTEST(picture_has_no_motion) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    r.put(2, {kRed, kBlue});
    std::vector<uint8_t> px;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Picture;
    l.picture = one(2).layers[0].color;
    l.level = 1000;
    own::Scene s = ground(one(1));
    own::Instance before = s.instances[0];                // before the picture, up to column 24 when the camera has turned
    before.world[0] = 1.375f;
    before.world[11] = 0.75f;
    before.material_index = 0;
    see_through(s, 0.5f, one(0), l);
    s.instances[1].world[0] = 2;                          // up to column 40 then
    s.draws.push_back({s.draws[0].geometry, static_cast<uint32_t>(s.instances.size()), 1});
    s.instances.push_back(before);
    r.smoothing.upscaler = render_status::Backend::Taau;
    r.smoothing.guides = true;
    struct { int before = -1, picture = -1, picture_y = -1, beside = -1; } motion;
    const auto turn = [&] {                               // the motion when the camera has turned
        REQUIRE(r.draw(s, &px, 1));
        own::Scene turned = s;
        std::memcpy(turned.previous_view_projection, s.view_projection, sizeof s.view_projection);
        turned.has_previous = true;
        for (int k = 0; k < 4; ++k) turned.view_projection[k] += 0.25f * s.view_projection[12 + k];   // everything goes an eighth of the screen to the right
        REQUIRE(r.draw(turned, &px, 1));
        const own::Guides* g = r.own.guides();
        REQUIRE(g && !g->fresh && g->size.width == kW && g->size.height == kH);
        Buffer back;
        REQUIRE(r.dev->create_buffer(size_t{kW} * kH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &back, "own test motion") == VK_SUCCESS);
        r.dev->wait_idle();
        CHECK(r.dev->submit_once([&](VkCommandBuffer cb) {
            VkBufferImageCopy c = {};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {kW, kH, 1};
            vkCmdCopyImageToBuffer(cb, g->motion, VK_IMAGE_LAYOUT_GENERAL, back.buffer, 1, &c);
        }));
        r.dev->invalidate_buffer(back);
        // Half floats: 0 is 0, and an eighth to the left is 0xb000.
        const auto* seen_there = static_cast<const uint16_t*>(back.mapped);
        const auto x_of = [&](uint32_t x) { return seen_there[2 * (24 * kW + x)] & 0xfff0; };   // the last bits are the rounding's
        motion = {x_of(12), x_of(32) & 0x7ff0, seen_there[2 * (24 * kW + 32) + 1] & 0x7ff0, x_of(50)};
        r.dev->destroy_buffer(back);
        std::printf("      motion: before the picture %04x, the picture %04x, beside it %04x\n", motion.before, motion.picture, motion.beside);
        CHECK(std::abs(motion.before - 0xb000) <= 0x10);
        CHECK(std::abs(motion.beside - 0xb000) <= 0x10);
    };
    turn();
    CHECK_EQ(motion.picture, 0);
    CHECK_EQ(motion.picture_y, 0);
    // One that is seen from one side only: from behind there is the ground, and it has its motion.
    s.materials[1].two_sided = false;
    int shown = 0;
    for (const bool turned : {false, true}) {             // halfway round, in the same place
        s.instances[1].world[0] = turned ? -2.0f : 2.0f;
        s.instances[1].world[3] = turned ? 0.0f : -2.0f;
        s.instances[1].world[10] = turned ? -1.0f : 1.0f;
        motion = {};
        turn();
        const bool there = seen(px, 28, 24) != "g";
        shown += there;
        CHECK(there ? motion.picture == 0 : std::abs(motion.picture - 0x3000) <= 0x10);
    }
    CHECK_EQ(shown, 1);
}

NXTEST(fog_in_a_mesh) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    std::vector<uint8_t> px;
    const auto with = [&](own::ClearLook::Kind kind, std::array<float, 4> fog, float z, float up = 0) {
        own::Scene s = ground(one(1));
        own::ClearLook l;
        l.kind = kind;
        set(l.fog, fog);
        see_through(s, z, one(0), l);
        s.instances[1].world[7] += up;
        REQUIRE(r.draw(s, &px));
    };
    using Kind = own::ClearLook::Kind;
    REQUIRE(r.draw(ground(one(1)), &px));
    const int bright = gray(px);
    with(Kind::Fog, {1, 1, 1, 1}, 0.5f);                  // half of the way that makes it dense
    const int half = gray(px);
    CHECK(half < bright - 20 && half > 20);
    with(Kind::Fog, {1, 3, 3, 1}, 0.5f);
    CHECK(gray(px) > half + 10 && gray(px) < bright);
    with(Kind::Fog, {0.25f, 1, 1, 1}, 0.5f);
    CHECK(gray(px) < 5);
    with(Kind::Fog, {0.25f, 1, 1, 1}, -0.5f);             // behind the ground
    CHECK_EQ(gray(px), bright);
    // In a box that stands on the ground's lower end and is as high as the ground: it starts there with nothing, and is half dense half way up.
    with(Kind::FogBox, {1, 1, 1, 1}, 0.5f);
    const int low = gray(px, 32, 2), high = gray(px, 32, 45), middle = gray(px);
    CHECK(std::abs(middle - half) < 8);
    CHECK(std::max(low, high) > bright - 25 && std::min(low, high) < half - 20);
    with(Kind::FogBox, {1, 8, 8, 1}, 0.5f);
    CHECK(gray(px) > bright - 5);
    // Raised by 1, so that one sees the ground below its bottom through its lowest part: none of it there, however small the power is.
    with(Kind::FogBox, {1, 0.05f, 0.05f, 1}, 0.5f, 1);
    const int most = std::max(gray(px, 32, 10), gray(px, 32, 38));
    CHECK_EQ(most, bright);
    CHECK(std::min(gray(px, 32, 10), gray(px, 32, 38)) < half - 20);
}

// At the shore water covers a part of the ground. The game has one water that is not blended there: the ground is then seen through its waves alone and not a
// second time, straight, beside that. That is so with and without the fog of the distance, and as the camera gets near.
NXTEST(water_that_is_not_blended) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed, kGreen});                             // bands, so that what is bent and what is straight differ
    r.put(10, {{255, 128, 255, 255}}, false);
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    r.effects->fog.ramp.assign(2, {0, 0, 1});
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 1, 0});                         // clear, and it covers half of the ground, or three quarters where the bent look counts for more
    set(l.deep, {0, 0, 1, 0});
    l.shore[0] = 1;
    l.specular = l.sky_mirror = 0;
    l.waves = 10;
    l.bump = 0.5f;
    l.refraction = 0.25f;                                 // an eighth of the picture to the right
    const auto draw = [&](bool replaces, float cover, std::vector<uint8_t>* to, bool mirror = false) {
        own::Scene s = ground(one(1));
        l.shore[0] = cover;
        l.replaces = replaces;
        see_through(s, 0.5f, one(0), l);
        if (mirror) {
            s.water_draws = s.clear_draws;
            s.surfaces.reflection.trace = 8;
            s.surfaces.reflection.intensity = 1;
            s.surfaces.reflection.length = 5;
        }
        return r.draw(s, to);
    };
    for (const bool foggy : {false, true}) {
        r.effects->fog.start = foggy ? 0.0f : 1000.0f;
        r.effects->fog.end = foggy ? 4.0f : 2000.0f;
        std::vector<uint8_t> bare, whole, half, alone;
        REQUIRE(r.draw(ground(one(1)), &bare));
        REQUIRE(draw(false, 1000, &whole));               // it covers all of the ground
        REQUIRE(draw(false, 1, &half));
        REQUIRE(draw(true, 1, &alone));
        std::vector<uint8_t> reflected;
        REQUIRE(draw(true, 1, &reflected, true));
        CHECK_EQ(r.own.stats().water_rays, 1u);
        CHECK(reflected == alone);   // the same replacement with the mirror shader and no specular light
        uint32_t mixed = 0, apart = 0;
        for (uint32_t x = 8; x < 40; ++x) {
            if (seen(bare, x, 24) == seen(whole, x, 24)) continue;
            ++apart;
            mixed += seen(half, x, 24) == "rg";
            CHECK_EQ(seen(alone, x, 24), seen(whole, x, 24));
            CHECK(seen(alone, x, 24) != "rg");
        }
        CHECK(apart > 4 && mixed == apart);
    }
    // The other kind lies over the picture: without blending nothing of that is left.
    l.kind = own::ClearLook::Kind::Water;
    l.waves = 0;
    set(l.shallow, {0, 0, 1, 1});
    set(l.deep, {0, 0, 1, 1});
    std::vector<uint8_t> px;
    REQUIRE(draw(false, 1, &px));
    CHECK(seen(px, 32, 24) != "b");
    REQUIRE(draw(true, 1, &px));
    CHECK_EQ(seen(px, 32, 24), "b");
}

// Mist gets thicker down to the solid ground, whatever water stands in between, and that with either way of the low fog. So a thin layer of it before the
// water is as dense as the ground behind it makes it, and one below the surface is not hidden by that.
NXTEST(fog_in_a_mesh_before_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    own::ClearLook mist, water;
    mist.kind = own::ClearLook::Kind::Fog;
    set(mist.shallow, {1, 0, 0, 1});
    set(mist.fog, {0.5f, 1, 1, 1});
    set(water.shallow, {0, 0, 1, 1});
    set(water.deep, {0, 0, 1, 1});
    water.shore[0] = 1000;
    water.specular = water.sky_mirror = 0;
    std::vector<uint8_t> px;
    for (const bool to_ground : {false, true}) {
        r.effects->height_fog.to_ground = to_ground;
        for (const auto kind : {own::ClearLook::Kind::Water, own::ClearLook::Kind::BentWater}) {
            water.kind = kind;
            for (const float z : {0.75f, 0.55f}) {        // 0.05 and 0.25 before the water, and more than its reach before the ground
                own::Scene s = ground(one(1));
                see_through(s, 0.5f, one(0), water);
                REQUIRE(r.draw(s, &px));
                CHECK_EQ(seen(px, 32, 24), "b");
                see_through(s, z, one(0), mist);
                REQUIRE(r.draw(s, &px));
                CHECK_EQ(seen(px, 32, 24), "r");
                s.instances[1].world[11] = 0.9f;          // the water before the mist
                REQUIRE(r.draw(s, &px));
                CHECK_EQ(seen(px, 32, 24), "r");
                s.instances[2].world[11] = -0.1f;         // and this below the ground
                REQUIRE(r.draw(s, &px));
                CHECK_EQ(seen(px, 32, 24), "b");
            }
        }
    }
}

// What bends is drawn by the characters' part. It melts into the ground and gives way to the camera as a stiff thing does, to the pixel.
NXTEST(bending_things_fade_too) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kGreen});
    r.put(2, {kRed});
    r.put(3, {{0, 0, 255, 255}});
    r.put(4, {{0, 0, 0, 0}}, false);                      // the ground's height
    own::Scene bare = ground(one(1)), stiff = bare;
    stiff.materials.push_back(one(2));
    own::Instance o = stiff.instances[0];
    o.world[11] = 0.5f;                                   // 1.5 m before the camera
    o.material_index = 1;
    stiff.instances.push_back(o);
    stiff.draws.push_back({stiff.draws[0].geometry, 1, 1});
    const auto bending = std::make_shared<own::Characters>();
    bending->materials.push_back(one(2));
    bending->colors.emplace_back();
    std::copy_n(o.world, 12, &bending->bones.emplace_back().row[0][0]);
    auto& mesh = bending->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = stiff.draws[0].geometry;
    mesh.scenery = true;
    mesh.material_index = 0;
    std::vector<uint8_t> a, b;
    const auto both = [&](const own::Material& m) {
        stiff.materials[1] = bending->materials[0] = m;
        r.people.reset();
        REQUIRE(r.draw(stiff, &a));
        r.people = bending;
        REQUIRE(r.draw(bare, &b));
        int most = 0;
        for (size_t i = 0; i < a.size(); ++i) most = std::max(most, std::abs(a[i] - b[i]));
        CHECK(most <= 2);
    };
    const auto left = [&] {                               // of the 16 steps, in the middle of the picture
        int n = 0;
        for (uint32_t y = 20; y < 28; ++y)
            for (uint32_t x = 28; x < 36; ++x) n += at(b, x, y)[0] > at(b, x, y)[1];
        return n / 4;
    };
    own::Material m = one(2);
    both(m);
    CHECK_EQ(left(), 16);
    m.whole = 0.5f;
    both(m);
    CHECK_EQ(left(), 8);
    m.whole = 1;
    m.fades_near = 1;                                     // half of the way from 1 m to 2 m: a quarter is left
    for (own::Scene* s : {&stiff, &bare}) s->near_fade[0] = 2, s->near_fade[1] = 1;
    both(m);
    CHECK_EQ(left(), 4);
    m.fades_near = 0;
    m.ground.color = 3;
    m.ground.height = 4;
    m.ground.size[0] = m.ground.size[1] = 8;
    m.ground.rate[0] = 1;
    both(m);
    CHECK_EQ(seen(b, 32, 22), "b");                       // at the ground
    CHECK_EQ(seen(b, 32, 45), seen(a, 32, 45));
    CHECK(seen(b, 32, 45) != seen(b, 32, 2));             // a metre above it, and below it
    std::fill_n(bending->colors[0].tint, 3, 1.0f);        // a person's cloth has neither
    mesh.scenery = false;
    m.whole = 0.5f;
    bending->materials[0] = m;
    REQUIRE(r.draw(bare, &b));
    CHECK_EQ(left(), 16);
}

// And it changes its level of detail in dots: the old one and the new one are both there, never in the same one, and together they are whole.
NXTEST(bending_things_change_in_dots) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 255, 255}});
    r.put(2, {kRed});
    r.put(3, {kGreen});
    own::Scene bare = ground(one(1)), stiff = bare;
    stiff.materials = {one(1), one(2), one(3)};
    own::Instance o = stiff.instances[0];
    o.world[11] = 0.5f;
    const auto bending = std::make_shared<own::Characters>();
    std::copy_n(o.world, 12, &bending->bones.emplace_back().row[0][0]);
    for (uint32_t i = 0; i < 2; ++i) {
        o.material_index = i + 1;
        stiff.instances.push_back(o);
        stiff.draws.push_back({stiff.draws[0].geometry, i + 1, 1});
        bending->materials.push_back(stiff.materials[i + 1]);
        bending->colors.emplace_back();
        auto& mesh = bending->meshes.emplace_back();
        mesh.pose = {0, 1, 0, i};
        mesh.skin.geometry = stiff.draws[0].geometry;
        mesh.scenery = true;
        mesh.material_index = i;
    }
    std::vector<uint8_t> a, b;
    const auto old_share = [&](float left, float whole) {  // of the 16 steps in the middle of the picture. What neither has shows the ground
        for (uint32_t i = 0; i < 2; ++i) {
            stiff.draws[i + 1].dots = bending->meshes[i].dots = own::dots(left, i == 1);
            stiff.materials[i + 1].whole = bending->materials[i].whole = whole;
        }
        r.people.reset();
        CHECK(r.draw(stiff, &a));
        r.people = bending;
        CHECK(r.draw(bare, &b));
        int most = 0, old_one = 0, new_one = 0;
        for (size_t i = 0; i < a.size(); ++i) most = std::max(most, std::abs(a[i] - b[i]));
        CHECK(most <= 2);
        for (uint32_t y = 20; y < 28; ++y)
            for (uint32_t x = 28; x < 36; ++x) {
                const std::string c = seen(b, x, y);
                old_one += c == "r";
                new_one += c == "g";
            }
        if (whole == 1) CHECK_EQ(old_one + new_one, 64);
        else CHECK(old_one + new_one < 64);
        return old_one / 4;
    };
    CHECK_EQ(old_share(1, 1), 16);
    CHECK_EQ(old_share(0.75f, 1), 12);
    CHECK_EQ(old_share(0.25f, 1), 4);
    CHECK_EQ(old_share(0, 1), 0);
    CHECK_EQ(old_share(0.5f, 0.5f), 4);                    // in the camera's way as well: half of its half
}

// A camera in the box sees its fog over the whole picture, by the height of what lies there, and no longer the box itself. The game asks for the camera's
// place in the box: x and z from -0.5 to 0.5, y from 0 to 1. The scene's fog by distance counts as far as the camera is itself.
NXTEST(camera_in_a_box_of_fog) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    std::vector<uint8_t> px;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::FogBox;
    set(l.shallow, {0, 0, 0, 1});
    set(l.fog, {1, 1, 1, 1});
    // 4 wide and high, 8 long, with the camera at the place x, y, z in it. Its mesh stands beside or behind the camera.
    const auto from = [&](float x, float y, float z, float side = 4, bool one_sided = false, bool top_first = false) {
        own::Scene s = ground(one(1));
        own::Material box = one(0);
        box.two_sided = !one_sided;
        see_through(s, 0, box, l);
        const float world[12] = {side, 0, 0, -side * x, 0, 4, 0, -4 * y, 0, 0, 8, 2 - 8 * z};
        std::copy_n(world, 12, s.instances[1].world);
        REQUIRE(r.draw(s, &px, 6, top_first));
    };
    REQUIRE(r.draw(ground(one(1)), &px));
    const int bright = gray(px);
    // A mirrored box too, and one that shows only its front, whichever way up the picture is.
    for (const auto& [side, one_sided, top_first] : std::initializer_list<std::tuple<float, bool, bool>>{{4.0f, false, false}, {-4.0f, false, false}, {4.0f, true, false}, {-4.0f, true, false}, {4.0f, true, true}, {-4.0f, true, true}}) {
        from(0, 0.5f, 0, side, one_sided, top_first);
        const int low = gray(px, 32, 2), high = gray(px, 32, 45), middle = gray(px);
        CHECK(middle < bright - 20 && middle > 20);
        CHECK(std::max(low, high) > bright - 25 && std::min(low, high) < middle - 20);
        CHECK(std::abs(gray(px, 2, 24) - middle) < 4 && std::abs(gray(px, 61, 24) - middle) < 4);   // from side to side
    }
    for (const auto& [x, y, z] : {std::array{0.49f, 0.5f, 0.49f}, std::array{-0.49f, 0.5f, -0.49f}, std::array{0.0f, 0.99f, 0.0f}}) {
        from(x, y, z);
        CHECK(gray(px) < bright - 20);
    }
    // Just outside: the mesh, the front of the box, is beside the picture or behind the camera.
    for (const auto& [x, y, z] : {std::array{0.51f, 0.5f, -0.1f}, std::array{0.0f, 1.01f, -0.1f}, std::array{0.0f, 0.5f, -0.51f}}) {
        from(x, y, z);
        CHECK_EQ(gray(px), bright);
    }
    // The scene's fog is blue and complete 1 m away, from the camera or from a place of its own 5 m beside it.
    l.far_fog = true;
    set(l.fog, {1, 0, 0, 1});                             // the whole box is dense
    auto& far = r.effects->fog;
    far.ramp.assign(2, {0, 0, 5000});
    far.start = 0;
    far.end = 1;
    from(0, 0.5f, 0);
    CHECK(at(px, 32, 24)[2] < 5);
    far.has_origin = true;
    far.origin[0] = 5;
    far.origin[2] = 2;
    from(0, 0.5f, 0);
    CHECK_EQ(seen(px, 32, 24), "b");
}

// It comes after the scene's fog by distance and before the one by height. Only some looks take the first, at their own distance, whatever gives
// it its colours: one colour, the sky's for each direction, or the light of the place.
NXTEST(fog_in_a_mesh_and_the_scenes_fog) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Fog;
    set(l.shallow, {0, 0, 0, 1});
    set(l.fog, {0.25f, 1, 1, 1});
    std::vector<uint8_t> px;
    const auto shown = [&] {
        own::Scene s = ground(one(1));
        see_through(s, 0.5f, one(0), l);
        CHECK(r.draw(s, &px));
        return seen(px, 32, 24);
    };
    r.effects->fog.ramp.assign(2, {0, 0, 5000});
    r.effects->fog.start = 0;
    r.effects->fog.end = 1;                               // the camera is 2 away from the ground and 1.5 from the mesh
    own::Scene bare = ground(one(1));
    REQUIRE(r.draw(bare, &px));
    CHECK_EQ(seen(px, 32, 24), "b");
    shown();
    CHECK(gray(px) < 5 && at(px, 32, 24)[2] < 5);         // the mesh is black, whatever the fog is before what lies behind it
    l.far_fog = true;
    CHECK_EQ(shown(), "b");
    r.effects->fog.ramp.assign(256, {0, 5000, 0});        // the sky's: green above the horizon and blue below
    std::fill(r.effects->fog.ramp.begin() + 128, r.effects->fog.ramp.end(), std::array<float, 3>{0, 0, 5000});
    shown();
    CHECK_EQ(seen(px, 32, 45), "g");
    CHECK_EQ(seen(px, 32, 2), "b");
    r.effects->fog.ramp.assign(2, {0, 0, 5000});
    r.effects->fog.start = 1.6f;                          // behind the mesh
    r.effects->fog.end = 1.9f;
    shown();
    CHECK(at(px, 32, 24)[2] < 5);
    l.far_fog = false;
    auto& low = r.effects->height_fog;
    low.ramp.assign(2, {5000, 0, 0});
    low.full = 100;
    low.none = 200;
    low.end = 1;
    low.curve.fill(1.0f);
    CHECK_EQ(shown(), "r");
}

// The light that comes through an opening is that of the opening with the sheet of fog before it, and lies over that sheet.
NXTEST(light_through_an_opening_with_a_sheet_of_fog) {
    Rig r;
    REQUIRE(r.make());
    r.extent = {4 * kW, 4 * kH};                          // a small picture has no such light
    r.put(1, {{255, 0, 0, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    auto& rim = r.effects->rim;
    rim.of_picture = true;
    rim.start = rim.end = 0;
    rim.gain = 4;
    rim.weights[0] = 1;
    rim.weights[1] = rim.weights[2] = rim.weights[3] = 0;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Fog;
    set(l.shallow, {0, 0, 0.05f, 1});
    set(l.fog, {0.25f, 1, 1, 1});
    const auto shown = [&](float amount, bool sheet, std::vector<uint8_t>* px) {
        rim.amount = amount;
        own::Scene s = ground(one(1));
        own::Instance mark = s.instances[0];              // the middle of the ground
        mark.world[0] = mark.world[5] = 1;
        mark.world[3] = mark.world[7] = -0.5f;
        mark.world[11] = 0.01f;
        if (sheet) see_through(s, 0.5f, one(0), l);
        s.openings.push_back({s.draws[0].geometry, static_cast<uint32_t>(s.instances.size()), 1});
        s.instances.push_back(mark);
        return r.draw(s, px);
    };
    std::vector<uint8_t> bare, lit, red;
    REQUIRE(shown(0, true, &bare) && shown(1, true, &lit) && shown(1, false, &red));
    int beside = 0;
    for (int x = 1; x < 63; ++x) {                        // from the opening to the border, over the sheet: more of its blue, and no red of the ground behind it
        CHECK(at(lit, x, 24)[0] <= at(bare, x, 24)[0] + 1);
        CHECK(at(lit, x, 24)[2] + 1 >= at(bare, x, 24)[2]);
        beside += at(lit, x, 24)[2] > at(bare, x, 24)[2] + 8;
    }
    CHECK(beside >= 4 && beside < 50);
    CHECK_EQ(at(lit, 32, 24)[2], at(bare, 32, 24)[2]);    // the opening itself gets none of it
    CHECK(at(red, 32, 24)[0] > 100 && at(red, 32, 24)[2] < 5);
    // Hot air bends the opening's edge. The light goes by the bent picture, whether it is laid on together with the rest or, for a sheet of fog, alone:
    // here one that is not seen.
    std::vector<uint8_t> cool, together, alone;
    set(l.shallow, {0, 0, 0, 0});
    REQUIRE(shown(1, false, &cool));
    r.effects->haze.amount = 0.1f;
    r.effects->haze.start = 0;
    r.effects->haze.range = 0.01f;
    REQUIRE(shown(1, false, &together) && shown(1, true, &alone));
    int bent = 0, other = 0;
    for (size_t i = 0; i < together.size(); i += 4) {
        bent += std::abs(together[i] - cool[i]) > 8;
        other += std::abs(together[i] - alone[i]) > 4;
    }
    CHECK(bent > 20);
    CHECK_EQ(other, 0);
}

// Fog's colour is the one that is shown, whatever the light is and however the exposure is found.
NXTEST(fog_as_it_is_shown) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    own::Scene s = ground(one(1));
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::Fog;
    set(l.shallow, {0.2f, 0.05f, 0.01f, 1});
    set(l.fog, {0.25f, 1, 1, 1});
    see_through(s, 0.5f, one(0), l);
    r.light = std::make_shared<own::Light>();
    r.light->exposure = 0.7f;                             // only an estimate, and a wrong one
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    std::vector<uint8_t> px, first;
    for (const float exposure : {1.0f, 0.001f, 30.0f, 0.0f}) {
        r.effects->exposure.automatic = exposure == 0;    // measured by the graphics card
        r.effects->exposure.fixed = exposure;
        REQUIRE(r.draw(s, &px));
        if (first.empty()) first = px;
        CHECK(close(at(px, 32, 24), at(first, 32, 24)));
        CHECK(gray(px) > 60 && gray(px) < 200);
    }
}

// A glow given as it is shown looks the same however the exposure is found, and is not there, instead of a flash, while nothing is known of it.
NXTEST(glow_as_it_is_shown) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    own::Material m = one(1);
    m.glow[1] = 0.25f / own::kGlowShown;
    m.glow_as_shown = true;
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    std::vector<uint8_t> px, first;
    r.effects->exposure.automatic = true;
    REQUIRE(r.draw(scene(m), &px));
    CHECK(gray(px, 16) < 5);
    for (const float exposure : {1.0f, 0.001f, 30.0f, 0.0f}) {
        r.effects->exposure.automatic = exposure == 0;    // measured by the graphics card
        r.effects->exposure.fixed = exposure;
        REQUIRE(r.draw(scene(m), &px));
        if (first.empty()) first = px;
        CHECK(close(at(px, 16, 24), at(first, 16, 24)));
        CHECK(at(px, 16, 24)[1] > 60 && at(px, 16, 24)[1] < 250 && at(px, 16, 24)[0] < at(px, 16, 24)[1]);
    }
    // Measured by the light at one place, before anything is drawn: it is there in the first picture, and right in the very picture in which the
    // light and with it the exposure is another.
    r.effects->exposure.automatic = r.effects->exposure.by_light = r.effects->exposure.spot = true;
    r.effects->exposure.brighter_speed = r.effects->exposure.darker_speed = 1e6f;
    r.light = std::make_shared<own::Light>();
    for (const float brightness : {1.0f, 30.0f, 0.1f}) {
        for (auto& v : r.light->sky_color) v = brightness;
        for (auto& v : r.light->sun_color) v = brightness;
        REQUIRE(r.draw(scene(m), &px, 1));
        CHECK(close(at(px, 16, 24), at(first, 16, 24)));
    }
}

// While the eye gets used to a brighter or a darker place, such a glow already has the light that is right for the end. So a lamp is as much too bright or
// too dark as the place is: where the light is four times as strong and the eye is not used to it at all, the lamp looks like one of four times the glow.
// On a thing of the world and on one with bones, with the exposure worked out here and measured by the graphics card.
NXTEST(glow_on_the_eyes_way) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    own::Exposure& e = r.effects->exposure;
    e.by_light = true;
    r.light = std::make_shared<own::Light>();
    own::Scene stiff = ground(one(1)), bare = stiff;
    const auto bending = std::make_shared<own::Characters>();
    bending->materials.push_back(one(1));
    bending->colors.emplace_back();
    std::copy_n(stiff.instances[0].world, 12, &bending->bones.emplace_back().row[0][0]);
    bending->bones[0].row[2][3] += 0.5f;                  // before the black ground
    auto& mesh = bending->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = stiff.draws[0].geometry;
    mesh.scenery = true;
    mesh.material_index = 0;
    std::vector<uint8_t> px;
    const auto green = [&](bool bones, float glow, float light) {
        own::Material m = one(1);
        m.glow[1] = glow / own::kGlowShown;
        m.glow_as_shown = true;
        if (bones) bending->materials[0] = m;
        else stiff.materials[0] = m;
        r.people = bones ? bending : nullptr;
        for (auto* c : {r.light->sky_color, r.light->ground_color, r.light->sun_color}) std::fill_n(c, 3, light);
        CHECK(r.draw(bones ? bare : stiff, &px));
        return px.empty() ? -1 : static_cast<int>(at(px, 32, 24)[1]);
    };
    for (const bool spot : {false, true}) {
        e.spot = spot;
        for (const bool bones : {false, true}) {
            for (const float change : {4.0f, 0.25f}) {
                e.brighter_speed = e.darker_speed = 1e6f;
                const int there = green(bones, 0.1f * change, 1), here = green(bones, 0.1f, 1);
                CHECK(std::abs(there - here) > 30);
                e.brighter_speed = e.darker_speed = 0;
                const int way = green(bones, 0.1f, change);
                CHECK(std::abs(way - there) <= 2);
                if (std::abs(way - there) > 2) std::printf("      spot %d, bones %d, light x %g: %d, not %d\n", spot, bones, change, way, there);
                e.brighter_speed = e.darker_speed = 1e6f;
                CHECK(std::abs(green(bones, 0.1f, change) - here) <= 1);
            }
        }
    }
}

// Measure the shift along each ramp. Trace the eye ray down through the made-up heights,
// using the game's full step count. The renderer approximates this with four longer steps.
NXTEST(ground_with_depth) {
    Rig r;
    REQUIRE(r.make());
    std::vector<Rgba> ramp(256);
    for (int i = 0; i < 256; ++i) ramp[i] = {0, static_cast<uint8_t>(i), 0, 255};
    r.put(1, ramp);
    Image up;
    REQUIRE(r.upload(1, 256, VK_FORMAT_R8G8B8A8_SRGB, ramp.data(), ramp.size() * 4, &up));
    r.images.push_back(up);
    g_pictures[2] = {up.view, r.sampler, r.images.size()};
    const std::vector<Rgba> level = {{128, 128, 128, 255}};
    const std::vector<Rgba> joints = {{128, 128, 204, 255}, {128, 128, 51, 255}, {128, 128, 204, 255}, {128, 128, 128, 255}};
    r.put(3, level, false);
    r.put(4, joints, false);
    r.put(5, {{255, 0, 0, 0}}, false);                    // all of the first layer
    r.put(6, {{0, 255, 0, 0}}, false);                    // all of the second one
    r.put(7, {{0, 0, 0, 255}});
    r.light = std::make_shared<own::Light>();
    for (auto* c : {r.light->sky_color, r.light->ground_color, r.light->sun_color}) std::fill_n(c, 3, 0.0f);
    own::Material m = one(1);
    m.blend = own::Blend::Mask;
    m.mask = 5;
    m.layers[1].color = m.layers[2].color = 7;            // black. Without all three it is not such a material
    m.glow[1] = 0.8f;                                     // only the colour, without any light
    m.glow_albedo = 1;
    m.extra[0] = 0.25f;
    m.extra[1] = 0.1f;
    m.extra[2] = 16;
    m.extra[3] = 24;
    std::vector<uint8_t> flat, px;
    const auto moved = [&](uint32_t x, uint32_t y, bool across) {
        const int length = across ? kW : kH, now = at(px, x, y)[1];
        const auto was = [&](int i) { return static_cast<int>(across ? at(flat, i, y)[1] : at(flat, x, i)[1]); };
        const int turn = was(length - 1) < was(0) ? -1 : 1;
        int i = 0;
        while (i < length - 2 && (was(i + 1) - now) * turn < 0) ++i;
        const float at_now = static_cast<float>(i) + static_cast<float>(now - was(i)) / static_cast<float>(was(i + 1) - was(i));
        return (at_now - static_cast<float>(across ? x : y)) / static_cast<float>(length);
    };
    const auto trace = [&](uint64_t height, float u, float v, bool across) {
        if (!height || m.mask != 5) return 0.0f;
        // The square spans four units at distance two. Its second texture axis runs the other way.
        const float x = 2 * u - 1, y = 2 * v - 1;
        const int steps = static_cast<int>(m.extra[3] - (m.extra[3] - m.extra[2]) / std::sqrt(1 + x * x + y * y));
        const float du = x * m.extra[0], dv = -y * m.extra[0];
        const auto& row = height == 3 ? level : joints;
        const auto gap = [&](float t) {
            const float at = u + t * du;
            const auto column = static_cast<size_t>((at - std::floor(at)) * row.size());
            return 1 - m.extra[1] - 1.0f / steps - t - row[column][2] / 255.0f;
        };
        float before = gap(0);
        for (int i = 1; i <= steps && before > 0; ++i) {
            const float after = gap(static_cast<float>(i) / steps);
            if (after <= 0) return (across ? du : dv) * (i - 1 + before / (before - after)) / steps;
            before = after;
        }
        return 0.0f;
    };
    const auto are = [&](uint64_t color, uint64_t height, bool across, std::initializer_list<uint32_t> all) {
        m.layers[0].color = color;
        m.layers[0].surface = height;
        m.deep = false;
        REQUIRE(r.draw(ground(m), &flat));
        m.deep = true;
        REQUIRE(r.draw(ground(m), &px));
        for (uint32_t i : all) {
            const uint32_t x = across ? i : 32, y = across ? 24 : i;
            const float got = moved(x, y, across), want = trace(height, (x + 0.5f) / kW, (y + 0.5f) / kH, across);
            CHECK(std::abs(got - want) < 0.006f);      // one level of the picture is 0.0043 there
            if (!(std::abs(got - want) < 0.006f)) std::printf("      height %d, %s %u: %.4f, not %.4f\n", static_cast<int>(height), across ? "across" : "up", i, got, want);
        }
    };
    are(1, 3, true, {12, 20, 44, 52});
    are(2, 3, false, {12, 36});
    are(1, 4, true, {12, 24, 28, 36, 52, 56});
    // The other layers stay in their place, and so does all of it when no picture has a height.
    m.layers[1].color = 1;
    m.mask = 6;
    are(7, 3, true, {12, 52});
    m.mask = 5;
    are(1, 0, true, {12, 52});
}

// The table of what is mirrored, against the plain sum over all directions the light can come from.
NXTEST(mirror_table) {
    const auto& table = own::kMirrorTable;
    const own::MirrorTable computed = own::compute_mirror_table();
    for (size_t i = 0; i < table.size(); ++i)
        for (const int half : {0, 16}) CHECK(std::abs(static_cast<int>(table[i] >> half & 0xffff) - static_cast<int>(computed[i] >> half & 0xffff)) <= 1);
    for (const int y : {11, 13, 15})
        for (const int x : {5, 10, 15}) {
            const double rough = y * y / 225.0, seen = x * x / 225.0, a2 = std::pow(rough, 4), side = std::sqrt(1 - seen * seen);
            double whole = 0, edge = 0;
            constexpr int kUp = 400, kAround = 400;
            for (int i = 0; i < kUp; ++i)
                for (int j = 0; j < kAround; ++j) {
                    const double nl = (i + 0.5) / kUp, flat = std::sqrt(1 - nl * nl), turn = 6.283185307179586 * (j + 0.5) / kAround;
                    const double lv = flat * std::cos(turn) * side + nl * seen, vh = std::sqrt((1 + lv) / 2), nh = (nl + seen) / (2 * vh);
                    const double d = nh * nh * (a2 - 1) + 1, shape = a2 / (3.141592653589793 * d * d);
                    const double part = shape * 0.5 / (nl * std::sqrt(seen * seen * (1 - a2) + a2) + seen * std::sqrt(nl * nl * (1 - a2) + a2)) *
                                        nl * 6.283185307179586 / (kUp * kAround);
                    whole += part;
                    edge += part * std::pow(1 - vh, 5);
                }
            const uint32_t t = table[y * own::kMirrorSteps + x];
            CHECK(std::abs((t & 0xffff) / 65535.0 - edge) < 0.004);
            CHECK(std::abs((t >> 16) / 65535.0 - whole) < 0.004);
        }
    CHECK((table[0] & 0xffff) > 58000 && (table[own::kMirrorSteps - 1] & 0xffff) < 100);   // smooth: from the side everything, straight on nothing more
}

// One colour stored in two ways, as BT.709 and as Display P3, looks the same on everything the world has: each is turned once,
// before the light.
NXTEST(stored_primaries) {
    Rig r;
    REQUIRE(r.make());
    const std::array<float, 3> stored[2] = {{0.8f, 0.1f, 0.05f}, {0.6757f, 0.1233f, 0.0665f}};
    r.put(1, {{0, 0, 0, 255}});
    for (int i = 0; i < 2; ++i) {
        Rgba c = {0, 0, 0, 255};
        for (int k = 0; k < 3; ++k) c[k] = static_cast<uint8_t>(std::lround(255 * (1.055f * std::pow(stored[i][k], 1 / 2.4f) - 0.055f)));
        r.put(2 + i, {c});
    }
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->exposure.fixed = 1;
    std::vector<uint8_t> px[2];
    for (const int what : {0, 1, 2, 3}) {                 // a surface, glow, fog, water
        for (int i = 0; i < 2; ++i) {
            const std::array<float, 3>& c = stored[i];
            own::Material m = one(what == 0 ? 2 + i : 1);
            if (what == 1) std::copy_n(c.begin(), 3, m.glow);
            own::Scene s = ground(m);
            own::ClearLook l;
            l.kind = what == 2 ? own::ClearLook::Kind::Fog : own::ClearLook::Kind::Water;
            set(l.shallow, {c[0], c[1], c[2], 1});
            set(l.deep, {c[0], c[1], c[2], 1});
            if (what == 2) l.fog[0] = 0.25f;
            l.shore[0] = 10;
            l.specular = l.sky_mirror = 0;
            if (what > 1) see_through(s, 0.5f, one(0), l);
            r.effects->tone.p3 = i == 1;
            REQUIRE(r.draw(s, &px[i]));
        }
        const uint8_t *a = at(px[0], 32, 24), *b = at(px[1], 32, 24);
        if (!close(a, b)) std::printf("      %d: %d %d %d, %d %d %d\n", what, a[0], a[1], a[2], b[0], b[1], b[2]);
        CHECK(close(a, b));
        CHECK(a[0] > 40 && a[0] > 2 * a[1]);
    }
}

// The two kinds of water differ in how they show the ground, not in how much of it.
NXTEST(water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    r.put(2, {kRed, kGreen});
    r.put(3, {{204, 128, 0, 0}}, false);                  // 0.6, 0, 0.8
    r.put(4, {{128, 128, 0, 0}}, false);
    std::vector<uint8_t> px, before;
    own::ClearLook l;
    set(l.shallow, {0, 0, 1, 1});
    set(l.deep, {0, 0, 1, 1});
    l.shore[0] = 10;
    l.specular = 0;
    l.sky_mirror = 0;
    const auto with = [&](uint64_t color, float z) {
        own::Scene s = ground(one(color));
        see_through(s, z, one(0), l);
        s.time = 12.5f;
        REQUIRE(r.draw(s, &px));
    };
    for (const auto kind : {own::ClearLook::Kind::Water, own::ClearLook::Kind::BentWater}) {
        l.kind = kind;
        l.shore[0] = 10;
        l.deep[3] = 1;
        with(1, 0.5f);                                    // water that lets nothing through
        CHECK_EQ(seen(px, 32, 24), "b");
        with(1, 0.0005f);                                 // so thin that it is the shore
        CHECK_EQ(seen(px, 32, 24), "r");
        // It changes with the thickness, here to clear water.
        l.shore[0] = 1000;
        l.deep[3] = 0;
        l.depth[0] = 1;
        with(1, 0.02f);
        CHECK_EQ(seen(px, 32, 24), "b");
        with(1, 1.0f);
        CHECK_EQ(seen(px, 32, 24), "r");
        // What gives way to the camera lets the ground through.
        l.shore[0] = 10;
        l.deep[3] = 1;
        l.whole = 0;
        with(1, 0.5f);
        CHECK_EQ(seen(px, 32, 24), "r");
        l.whole = 1;
        l.deep[3] = 0;
    }
    l.shore[0] = 1000;
    // The waves bend what is seen through it: all of them lean along x, so the ground's other half comes into view.
    l.shallow[3] = 0;
    with(2, 0.5f);
    CHECK_EQ(seen(px, 26, 24), "r");
    CHECK_EQ(seen(px, 38, 24), "g");
    l.waves = 3;
    l.current = 4;
    l.refraction = 0.25f;
    l.share[0] = 0.5f;
    l.share[1] = 0.5f;
    with(2, 0.5f);
    CHECK_EQ(seen(px, 26, 24), "g");
    CHECK_EQ(seen(px, 10, 24), "r");
    l.kind = own::ClearLook::Kind::Water;
    with(2, 0.5f);
    CHECK_EQ(seen(px, 26, 24), "r");
    // It mirrors the sky, more so where one looks along it. No texture is missing for that.
    l = {};
    set(l.shallow, {0, 0, 0, 1});
    set(l.deep, {0, 0, 0, 1});
    l.shore[0] = 10;
    l.sky_mirror = 0;
    with(1, 0.5f);
    CHECK(gray(px) < 5);
    l.sky_mirror = 8;
    with(1, 0.5f);
    CHECK(gray(px) > 20);
    CHECK_EQ(r.own.stats().dropped, 0u);
}

// Before an upscaler, solid things read finer levels of their textures, as many as it adds points. The game's water programs do not: its waves and its
// current stay as soft as the points that are drawn.
NXTEST(water_soft_under_upscaler) {
    Rig r;
    REQUIRE(r.make());
    const Rgba calm = {128, 128, 0, 0}, steep = {204, 128, 0, 0}, push = {0, 128, 0, 0};
    r.put(2, {kRed, kGreen});
    r.put_levels(3, 64, {kRed, kGreen, kGreen, kGreen, kGreen, kGreen, kGreen});
    r.put_levels(4, 64, {calm, calm, calm, steep, steep, steep, steep});
    r.put_levels(5, 64, {calm, push, push, push, push, push, push});
    r.put(6, {calm, calm, steep, steep}, false);
    std::vector<uint8_t> px;
    own::ClearLook waves = clear_water(), current = waves;
    waves.refraction = current.refraction = 0.25f;
    waves.waves = 4;
    waves.repeat[0][0] = 16 / 3.0f;                       // level 2 at the picture's size, 3 at half of it
    current.waves = 6;
    current.current = 5;                                  // level 0 and 1
    current.repeat[0][0] = current.repeat[0][1] = 0.01f;
    current.bend = 1.25f;
    // Left of the middle, where waves that lean show the ground's right half.
    const auto check = [&](uint64_t color, const own::ClearLook* water, bool half, const char* what) {
        own::Scene s = ground(one(color));
        if (water) see_through(s, 0.5f, one(0), *water);
        r.smoothing = half ? own::Smoothing{render_status::Backend::Taau, {kW / 2, kH / 2}} : own::Smoothing{};
        REQUIRE(r.draw(s, &px, 12));
        CHECK_EQ(r.own.stats().smoothed, half);
        CHECK_EQ(seen(px, 26, 24), what);
    };
    check(3, nullptr, false, "r");
    check(3, nullptr, true, "r");                         // solid things are as sharp as without it
    for (const own::ClearLook* water : {&waves, &current}) {
        check(2, water, false, "r");
        check(2, water, true, "g");
    }
}

// The way the waves bend the look through water, by the rule of the game's own water: the ground is read at the pixel's place plus the lean of the
// wave across, and up the picture for a wave that leans up. Up is up whichever row comes first, and also where the mesh is turned.
NXTEST(water_bends_up) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed, kGreen});
    r.put(2, {{128, 204, 0, 0}}, false);                  // leans up: 0, 0.6, 0.8
    r.put(3, {{128, 51, 0, 0}}, false);                   // and down
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 0, 0});                         // clear, so the ground is seen
    set(l.deep, {0, 0, 0, 0});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    l.refraction = 5 / 18.0f;                             // a sixth of the picture's height: 8 of 48 rows
    for (const bool top_first : {false, true}) {
        const auto rows = [&](uint64_t waves, bool turned) {
            own::Scene s = ground(one(1));
            const float quarter[8] = {0, -4, 0, 2, 4, 0, 0, -2}, half[8] = {-4, 0, 0, 2, 0, -4, 0, 2};
            l.waves = waves;
            see_through(s, 0.5f, one(0), l);
            std::copy_n(quarter, 8, s.instances[0].world);   // its two colours lie one above the other
            if (turned) std::copy_n(half, 8, s.instances.back().world);
            std::vector<uint8_t> px;
            std::string all;
            if (r.draw(s, &px, 6, top_first))
                for (uint32_t y = 0; y < 48; ++y) all += at(px, 32, y)[0] > at(px, 32, y)[1] ? 'r' : 'g';
            return all;
        };
        const std::string still = rows(0, false);
        REQUIRE(still.size() == 48u && still.front() != still.back());
        const int edge = static_cast<int>(still.find(still.back()));
        CHECK_EQ(edge, 24);
        for (const bool turned : {false, true})
            for (const uint64_t waves : {2, 3}) {
                const std::string bent = rows(waves, turned);
                REQUIRE(bent.size() == 48u);
                // Looking up brings what is above down.
                const int by = static_cast<int>(bent.find(still.back())) - edge, want = (waves == 2) == top_first ? 8 : -8;
                if (std::abs(by - want) > 1)
                    std::printf("    first row %s, waves %d%s: %d rows, not %d\n", top_first ? "top" : "bottom", static_cast<int>(waves), turned ? ", water turned" : "", by, want);
                CHECK(std::abs(by - want) <= 1);
            }
    }
}

// Real pipelines, including a cut-out wall on a plane, two character batches, a black emissive
// patch and a pool. The world faces the camera so inverse depth is exactly 0.05 on the ground.
NXTEST(people_edges_and_sky) {
    struct Order final : own::Part {
        int order = 0;
        bool copy = false;
        const char* name() const override { return "lines"; }
        bool init(const own::Shared&) override { return true; }
        void shutdown() override {}
        bool wants_edges(const own::Context&) const override { return true; }
        bool wants_behind() const override { return copy; }
        float reads_behind_color() const override { return copy ? 0.0f : -1.0f; }
        void draw_edges(own::Context& c) override {
            if (c.surface_image && c.shares_image && c.depth) order = 10 * order + 2;
        }
        void draw(own::Context& c, own::Stage stage) override {
            if (stage == own::Stage::Sky) order = 10 * order + 1;
            if (stage == own::Stage::Transparent && (!copy || c.behind_color)) order = 10 * order + 3;
        }
    };
    Rig r;
    auto part = std::make_unique<Order>();
    auto& lines = *part;
    r.own.add(std::move(part));
    REQUIRE(r.make());
    r.put(1, {kRed});
    own::Scene s = ground(one(1));
    std::vector<uint8_t> out;
    for (bool early : {false, true}) {
        s.early_edges = early;
        for (bool copy : {false, true}) {
            lines.order = 0;
            lines.copy = copy;
            s.surfaces.corners = {1, 0.05f, 1, copy ? 1.0f : 0.0f};
            REQUIRE(r.draw(s, &out, 1));
            CHECK_EQ(lines.order, early ? 213 : 123);
        }
    }
}

NXTEST(solid_shadow_pass) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{0, 0, 0, 255}});
    r.put(3, {kRed});
    own::Scene s = ground(one(1));
    s.instances[0].world[5] = 3.5f;   // open sky above
    auto patch = [&](own::Material m, float x, float y, float w, float h, float z) {
        auto o = s.instances.front();
        o.material_index = static_cast<uint32_t>(s.materials.size());
        o.world[0] = w;
        o.world[3] = x;
        o.world[5] = h;
        o.world[7] = y;
        o.world[11] = z;
        s.materials.push_back(m);
        s.draws.push_back({s.draws.front().geometry, static_cast<uint32_t>(s.instances.size()), 1});
        s.instances.push_back(o);
    };
    auto wall = one(1);
    wall.cut_out = true;
    patch(wall, 0, -1.6f, 1.6f, 2.8f, 0.4f);
    auto glow = one(2);
    glow.glow[1] = 0.5f;
    patch(glow, -0.55f, -1.0f, 0.55f, 0.55f, 0.01f);
    own::ClearLook water;
    water.kind = own::ClearLook::Kind::Water;
    water.shore[0] = 10;
    water.specular = water.sky_mirror = 0;
    set(water.shallow, {0, 0, 1, 1});
    set(water.deep, {0, 0, 1, 1});
    see_through(s, 0.5f, one(0), water);
    auto* pool = s.instances.back().world;
    pool[0] = pool[5] = 0.5f;
    pool[3] = 0.6f;
    pool[7] = -0.25f;
    auto& people = r.people = std::make_shared<own::Characters>();
    people->materials.push_back(one(3));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    for (unsigned i = 0; i < 2; ++i) {
        auto& bone = people->bones.emplace_back();
        bone.row[0][0] = bone.row[1][1] = 0.38f;
        bone.row[2][2] = 1;
        bone.row[0][3] = -0.43f;
        bone.row[1][3] = i ? 0.7f : 0.15f;
        bone.row[2][3] = 0.6f;
        auto& mesh = people->meshes.emplace_back();
        mesh.pose = {i, 1, 0, 0};
        mesh.skin.geometry = s.draws.front().geometry;
        mesh.material_index = 0;
        mesh.blended = i != 0;
    }
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> before, after, again;
    s.surfaces.corners = {1, 0.05f, 1, 1};
    REQUIRE(r.draw(s, &after, 1));
    CHECK_EQ(r.own.stats().dropped, 0u);
    CHECK_EQ(r.own.stats().see_through, 1u);
    s.surfaces.corners.strength = 0;
    REQUIRE(r.draw(s, &before, 1));
    s.surfaces.corners.strength = 1;
    REQUIRE(r.draw(s, &again, 1));
    CHECK(after == again);
    s.materials[0].no_corners = true;
    REQUIRE(r.draw(s, &again, 1));
    CHECK(close(at(again, 30, 22), at(before, 30, 22), 0));
    s.materials[0].no_corners = false;
    CHECK(gray(after, 30, 22) < gray(before, 30, 22));   // ground beside the wall
    // Integrating the wall hits of the samples around, by their weights, gives 0.268 loss at the even pixel and 0.236 at the odd one, which lies farther from
    // the wall. Compare in scene light, before the display curve.
    s.surfaces.corners.strength = 0;
    r.light->exposure = 1 - 0.268f;
    REQUIRE(r.draw(s, &again, 1));
    CHECK(close(at(after, 30, 22), at(again, 30, 22), 2));
    r.light->exposure = 1 - 0.236f;
    REQUIRE(r.draw(s, &again, 1));
    CHECK(close(at(after, 29, 21), at(again, 29, 21), 2));
    r.light->exposure = 1;
    s.surfaces.corners.strength = 1;
    CHECK_EQ(seen(after, 27, 15), "g");
    CHECK_EQ(seen(after, 27, 29), "r");
    CHECK_EQ(seen(after, 27, 38), "r");
    CHECK(close(at(after, 27, 15), at(before, 27, 15), 0));   // glow
    CHECK(close(at(after, 27, 29), at(before, 27, 29), 0));   // person
    CHECK(close(at(after, 27, 38), at(before, 27, 38), 0));   // blended person
    CHECK(close(at(after, 27, 46), at(before, 27, 46), 0));   // sky
    CHECK_EQ(seen(after, 49, 24), "b");
    // Contact alone. The same wall screens the sun only when it carries a leaf or grass material.
    s.surfaces.corners.strength = 0;
    r.light->shadow_strength = 0;   // the wall otherwise casts a map shadow at this same pixel
    s.surfaces.contact = {0.5f, 0.02f, 0.0001f, 0.5f, 0, 1, 1, 12};
    std::fill_n(r.light->sun_color, 3, 1.0f);
    r.light->sun_direction[0] = 0.8f;
    r.light->sun_direction[1] = 0;
    r.light->sun_direction[2] = 0.6f;
    REQUIRE(r.draw(s, &before, 1));
    s.materials[1].casts = own::Casts::Leaves;
    s.materials[1].no_corners = true;
    REQUIRE(r.draw(s, &after, 1));
    CHECK(gray(after, 30, 22) < gray(before, 30, 22));
    // At cosine 0.6, a terminator of 0.5 makes the unshadowed tint zero. Only contact
    // can bring it back. At half visibility it replaces 0.35 * 0.4 of the sun.
    r.light->shade_area = 0.5f;
    std::fill_n(r.light->shadow_tint, 3, 0.4f);
    REQUIRE(r.draw(s, &again, 1));
    CHECK(gray(again, 30, 22) > gray(after, 30, 22));
    CHECK(gray(again, 30, 22) < gray(before, 30, 22));
    std::fill_n(r.light->shadow_tint, 3, 0.0f);
    r.light->shade_area = 1;
    s.materials[1].casts = own::Casts::Grass;
    s.surfaces.contact.exclude_grass = true;
    REQUIRE(r.draw(s, &again, 1));
    CHECK(close(at(again, 30, 22), at(before, 30, 22), 0));
    s.surfaces.corners.strength = 1;
    r.effects = std::make_shared<own::Effects>();
    r.effects->fog.ramp = {{0, 0, 1}, {0, 0, 1}};
    r.effects->fog.end = 10;
    auto air = std::make_shared<own::Particles>();
    auto& emitter = air->emitters.emplace_back();
    air->kinds.push_back(std::make_shared<own::ParticleKind>());   // emitter.kind is 0
    emitter.count = 1;
    emitter.time = 5;
    air->particles.push_back({{0, 0, 1}, 10, {}, 0, {0.1f, 0.1f, 0.1f}, 1, {}, {}, own::kNoAxes});
    r.effects->particles = air;
    r.extent = {63, 47};
    r.smoothing = {render_status::Backend::Taau, {51, 39}};
    REQUIRE(r.draw(s, &again, 3, true));
    CHECK(r.own.stats().smoothed);
    CHECK_EQ(r.own.stats().dropped, 0u);
}

// The scene behind the water is copied only around where water is seen (own_seen_copy.h), and the picture is the same as when all of it is copied.
NXTEST(water_copied_where_seen) {
    using Behind = own::Stats::Behind;
    struct Off {
        ~Off() {
            config_set("gfx", "own_copy_where_seen", "true");
            own::seen_copy_test = {};
        }
    } off;
    own::ClearLook l;                                     // clear water that bends what is behind it, by nothing here: it shows only the copy
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 1, 0});
    set(l.deep, {0, 0, 1, 0});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    own::ClearLook picture;
    picture.kind = own::ClearLook::Kind::Picture;
    picture.picture = one(2).layers[0].color;
    picture.level = 1000;
    struct Case { const char* name; Behind behind; own::Scene scene; bool top_first = false; uint32_t pixels = 0; };
    std::vector<Case> cases;
    const auto add = [&](const char* name, Behind behind, std::initializer_list<float> heights) -> own::Scene& {
        cases.push_back({name, behind, ground(one(1))});
        for (const float z : heights) see_through(cases.back().scene, z, one(0), l);
        return cases.back().scene;
    };
    add("over the ground", Behind::Copied, {0.5f});
    add("the same the other way up", Behind::Copied, {0.5f});
    cases.back().top_first = true;
    add("under the ground", Behind::Hidden, {-0.5f});
    add("two under it", Behind::Hidden, {-0.5f, -0.7f});
    add("one under it and one over it", Behind::Copied, {-0.5f, 0.5f});
    own::Scene& strip = add("in a strip beside the ground", Behind::Copied, {-0.5f});
    strip.instances[0].world[0] = 3.9f;                   // two columns of the picture are free
    strip.instances[1].world[0] = strip.instances[1].world[5] = 8;
    strip.instances[1].world[3] = strip.instances[1].world[7] = -4;
    see_through(add("only a picture", Behind::Unknown, {}), 0.5f, one(0), picture);
    // Water of the other kind lies over the picture and reads no copy of it.
    for (auto& look : add("none that bends", Behind::Unknown, {0.5f}).clear_looks) {
        look.kind = own::ClearLook::Kind::Water;
        set(look.shallow, {0, 0, 1, 1});
        set(look.deep, {0, 0, 1, 1});
        look.shore[0] = 1000;
    }
    // A pool of 16 x 16 pixels whose edges are those of tiles, and waves that bend the view a fifth of the picture to each side.
    const auto pool = [&](const char* name, uint64_t waves) -> own::Scene& {
        own::Scene& s = add(name, Behind::Copied, {0.5f});
        float* w = s.instances[1].world;
        w[0] = 0.75f;
        w[5] = 1;
        w[3] = -0.375f;
        w[7] = -0.5f;
        s.clear_looks[0].waves = waves;
        s.clear_looks[0].bump = waves ? 0.5f : 0.0f;
        s.clear_looks[0].refraction = 0.4f;
        return s;
    };
    pool("a pool without waves", 0);
    cases.back().pixels = 24 * 24;                        // its 4 x 4 tiles and one more on every side
    pool("a pool that bends to the left", 10);
    pool("a pool that bends to the right", 11);
    pool("a pool that bends up", 12);
    pool("a pool that bends down", 13);
    pool("the same the other way up", 13);
    cases.back().top_first = true;
    std::vector<std::vector<uint8_t>> always(cases.size());
    for (const int tile : {0, 4, 64}) {                   // 0: all of it is copied
        const bool ask = tile > 0, small = tile == 4;
        config_set("gfx", "own_copy_where_seen", ask ? "true" : "false");
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed});
        r.put(2, {kBlue});
        const std::pair<uint64_t, Rgba> waves[] = {{10, {0, 128, 255, 255}}, {11, {255, 128, 255, 255}}, {12, {128, 0, 255, 255}}, {13, {128, 255, 255, 255}}};
        for (const auto& [handle, way] : waves) r.put(handle, {way}, false);
        const bool can = ask && r.dev->features().fragment_stores;
        if (ask && !can) std::printf("      fragment shaders cannot write here: only the plain copy was tested\n");
        for (size_t i = 0; i < cases.size(); ++i) {
            std::vector<uint8_t> px;
            own::seen_copy_test = {.clear = true, .small = small, .most = 2};   // what is wrongly left out is magenta, not an old picture
            REQUIRE(r.draw(cases[i].scene, &px, 6, cases[i].top_first));   // the last three say what became of the first three
            const Behind behind = r.own.stats().behind;
            if (behind != (can ? cases[i].behind : Behind::Unknown)) std::printf("      %s\n", cases[i].name);
            CHECK(behind == (can ? cases[i].behind : Behind::Unknown));
            if (can && small && cases[i].pixels && r.dev->features().occlusion_query_precise) CHECK_EQ(r.own.stats().behind_pixels, cases[i].pixels);
            if (!ask) always[i] = px;
            else if (px != always[i]) std::printf("      %s: another picture\n", cases[i].name);
            CHECK(px == always[i]);
            if (cases[i].behind != Behind::Unknown) CHECK_EQ(seen(px, 32, 24), "r");
            else CHECK_EQ(seen(px, 32, 24), "b");
        }
        if (!can) continue;
        // And the copy does go by the marks: without them water that is there shows the magenta.
        std::vector<uint8_t> px;
        own::seen_copy_test = {.clear = true, .nothing_seen = true, .small = small, .most = 2};
        REQUIRE(r.draw(cases[0].scene, &px));
        CHECK_EQ(seen(px, 32, 24), "rb");
        CHECK(r.own.stats().behind == Behind::Hidden);
    }
}

namespace {
struct CopySettings {
    ~CopySettings() {
        config_set("gfx", "own_copy_where_seen", "true");
        own::seen_copy_test = {};
    }
};
// Over the ground, a quarter of the picture wide and a third high.
own::Scene small_pool() {
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), clear_water());
    float* w = s.instances[1].world;
    w[0] = 0.75f;
    w[5] = 1;
    w[3] = -0.375f;
    w[7] = -0.5f;
    return s;
}
}  // namespace

// Every place that a pixel can read is in one of the tiles that the copy looks at, for any size of the picture.
NXTEST(tiles_around_water) {
    const uint32_t sizes[][2] = {{1, 1}, {64, 48}, {200, 136}, {1280, 720}, {1920, 1080}, {3840, 2160}, {5120, 1440}, {7680, 4320}, {16384, 16384}, {16384, 1}};
    for (const auto& size : sizes) {
        for (const float reach : {0.0f, 0.004f, 0.03f, 0.1f, 0.3f, 1.0f, 7.0f}) {
            for (const uint32_t least : {2u, 6u}) {
                const own::SeenTiles t(size[0], size[1], reach, least);
                CHECK(t.shift >= least && t.shift < 31);
                for (int i = 0; i < 2; ++i) {
                    const uint32_t tile = 1u << t.shift, far = static_cast<uint32_t>(std::ceil(std::min(reach, 1.0f) * float(size[i]) + 1));   // and the next pixel
                    CHECK(t.count[i] <= own::SeenTiles::kMost && t.around[i] <= own::SeenTiles::kAround);
                    CHECK(t.count[i] * tile >= size[i] && (t.count[i] - 1) * tile < size[i]);
                    CHECK(int((tile - 1 + far) >> t.shift) <= t.around[i]);
                }
            }
        }
    }
    const own::SeenTiles full(3840, 2160, 0.02f);
    CHECK(full.shift == 6 && full.count[0] == 60 && full.count[1] == 34);
}

// The tiles of the real size, in a picture that they do not divide, all of it shown or only its left half.
NXTEST(water_copied_in_large_tiles) {
    const CopySettings off;
    std::vector<std::vector<uint8_t>> always;
    for (const bool ask : {false, true}) {
        config_set("gfx", "own_copy_where_seen", ask ? "true" : "false");
        own::seen_copy_test = {.clear = true, .most = 2};
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed, kGreen, kBlue, {200, 200, 0, 255}, {0, 200, 200, 255}, {90, 90, 90, 255}, {200, 0, 200, 255}, {30, 60, 90, 255}});
        const std::pair<uint64_t, Rgba> waves[] = {{10, {0, 128, 255, 255}}, {11, {255, 128, 255, 255}}, {12, {128, 0, 255, 255}}, {13, {128, 255, 255, 255}}};
        for (const auto& [handle, way] : waves) r.put(handle, {way}, false);
        r.extent = {200, 136};
        Image game;
        const std::vector<Rgba> grey(200 * 136, Rgba{128, 128, 128, 255});
        REQUIRE(r.upload(200, 136, VK_FORMAT_R8G8B8A8_SRGB, grey.data(), grey.size() * 4, &game));
        r.images.push_back(game);
        const bool counts = ask && r.dev->features().fragment_stores && r.dev->features().occlusion_query_precise;
        size_t at = 0;
        for (const bool half : {false, true}) {
            r.game = half ? game.view : VK_NULL_HANDLE;
            for (const float far : {0.4f, 0.8f}) {
                for (uint64_t way = 9; way < 14; ++way) {
                    own::Scene s = small_pool();
                    s.clear_looks[0].waves = way > 9 ? way : 0;
                    s.clear_looks[0].bump = way > 9 ? 0.5f : 0.0f;
                    s.clear_looks[0].refraction = far;
                    std::vector<uint8_t> px;
                    REQUIRE(r.draw(s, &px));
                    if (!ask) always.push_back(px);
                    else {
                        int most = 0;
                        for (size_t i = 0; i < px.size(); ++i) most = std::max(most, std::abs(int{px[i]} - int{always[at][i]}));
                        CHECK_MSG(px == always[at], "half " + std::to_string(half) + ", bent " + std::to_string(way) + ", by " + std::to_string(most));
                    }
                    ++at;
                    const uint32_t pixels = r.own.stats().behind_pixels, all = (half ? 100 : 200) * 136;
                    if (counts) CHECK_MSG(pixels > 0 && pixels <= all && (half || way > 9 || pixels == 192 * 136), std::to_string(pixels));
                }
            }
        }
        if (ask) CHECK(always[0] != always[1]);
    }
}

// Where water fills most of the picture all of it is copied, and now and then a frame asks whether that is still so.
NXTEST(water_copied_whole) {
    const CopySettings off;
    using Behind = own::Stats::Behind;
    own::seen_copy_test = {.clear = true, .small = true};
    Rig r;
    REQUIRE(r.make());
    if (!r.dev->features().fragment_stores || !r.dev->features().occlusion_query_precise) {
        std::printf("      this graphics card always does the same here\n");
        return;
    }
    r.put(1, {kRed});
    own::Scene sea = ground(one(1));
    see_through(sea, 0.5f, one(0), clear_water());
    const own::Scene pool = small_pool();
    std::vector<uint8_t> px;
    int whole = 0, asked = 0;
    for (int i = 0; i < 100; ++i) {
        REQUIRE(r.draw(sea, &px, 1));
        CHECK_EQ(seen(px, 32, 24), "r");
        if (i < 10) continue;                             // until the first answer is there
        whole += r.own.stats().behind == Behind::Whole;
        asked += r.own.stats().behind == Behind::Copied;
        if (r.own.stats().behind == Behind::Copied) CHECK_EQ(r.own.stats().behind_pixels, uint32_t(kW * kH));
    }
    CHECK_EQ(whole + asked, 90);
    CHECK(asked == 3);
    int until = 0;
    while (until < 60 && r.own.stats().behind_pixels != 24 * 24) {
        REQUIRE(r.draw(pool, &px, 1));
        CHECK_EQ(seen(px, 32, 24), "r");
        ++until;
    }
    std::printf("    a smaller water is noticed after %d frames\n", until);
    CHECK(until <= 36);
    for (int i = 0; i < 12; ++i) {
        REQUIRE(r.draw(pool, &px, 1));
        if (i < 6) continue;                              // the last frames that did not ask
        CHECK(r.own.stats().behind == Behind::Copied);
        CHECK_EQ(r.own.stats().behind_pixels, 24u * 24);
    }
}

// Water can hide the people in it less than its ground, only where they are. It asks for the picture of their places itself.
NXTEST(people_in_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {kRed});
    own::Scene s = ground(one(1));
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    set(l.shallow, {0, 0, 1, 0.5f});
    set(l.deep, {0, 0, 1, 0.5f});
    see_through(s, 0.8f, one(0), l);
    auto& people = r.people = std::make_shared<own::Characters>();   // as red as the ground, on the left half
    people->materials.push_back(one(1));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    auto& bone = people->bones.emplace_back();
    bone.row[0][0] = 2;
    bone.row[0][3] = -2;
    bone.row[1][1] = 4;
    bone.row[1][3] = -2;
    bone.row[2][2] = 1;
    bone.row[2][3] = 0.4f;
    auto& mesh = people->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = s.draws.front().geometry;
    mesh.material_index = 0;
    std::vector<uint8_t> same, less, alone;
    s.surfaces.corners = {1, 0.05f, 1, 1};
    REQUIRE(r.draw(s, &same));
    CHECK_EQ(r.own.stats().see_through, 1u);
    CHECK_EQ(seen(same, 10, 24), "rb");
    CHECK_EQ(seen(same, 54, 24), "rb");
    s.clear_looks[0].people = 10;
    REQUIRE(r.draw(s, &less));
    CHECK_EQ(seen(less, 10, 24), "r");
    CHECK(close(at(less, 54, 24), at(same, 54, 24), 0));
    s.surfaces.corners.strength = 0;                      // nothing else needs it
    REQUIRE(r.draw(s, &alone));
    CHECK_EQ(seen(alone, 10, 24), "r");
    CHECK_EQ(seen(alone, 54, 24), "rb");
}

// Water that mirrors twice, the least light on its waves, and the light that it gathers on the ground.
NXTEST(water_light) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}});
    r.light = std::make_shared<own::Light>();
    std::vector<uint8_t> px;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 0, 1});
    set(l.deep, {0, 0, 0, 1});
    l.shore[0] = 1000;
    l.specular = 1;
    l.sky_mirror = 4;
    l.glint[0] = l.glint[1] = 0;                          // no sun in it
    const auto draw = [&] {
        own::Scene s = ground(one(1));
        see_through(s, 0.5f, one(0), l);
        REQUIRE(r.draw(s, &px));
    };
    // Covered ground: the second mirroring is a rough one, which gives less than the smooth one does here.
    draw();
    const int once = gray(px);
    l.sheen = true;
    draw();
    CHECK(gray(px) > 10 && gray(px) < once);
    // Waves turned away from the sun, which stands behind the ground here, so without shadows.
    l.sky_mirror = 0;
    r.light->shadow_strength = 0;
    set(l.shallow, {1, 1, 1, 1});
    set(l.deep, {1, 1, 1, 1});
    for (auto* c : {r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    std::copy_n(std::array<float, 3>{0, 0, -1}.begin(), 3, r.light->sun_direction);
    draw();
    CHECK(gray(px) < 5);
    l.least_day = 0.5f;
    draw();
    CHECK(gray(px) > 60);
    // Water that is pulled askew, with the sun along its square. The game's mark says whether its normal leans with it.
    l.least_day = 0;
    std::copy_n(std::array<float, 3>{1, 0, 0}.begin(), 3, r.light->sun_direction);
    for (const own::Sizes sizes : {own::Sizes::Even, own::Sizes::Uneven}) {
        own::Scene s = ground(one(1));
        see_through(s, 0.5f, one(0), l);
        s.clear_draws[0].sizes = sizes;
        float* w = s.instances[1].world;
        w[2] = w[6] = 0.5f;
        w[10] = 0.70710678f;
        REQUIRE(r.draw(s, &px));
        if (sizes == own::Sizes::Even) CHECK(gray(px) > 60);
        else CHECK(gray(px) < 5);
    }
    std::copy_n(std::array<float, 3>{0, 0, -1}.begin(), 3, r.light->sun_direction);
    l.least_day = 0.5f;
    // The patterns are where the ground lies lower than the surface: y is up, so in one half of this picture only. They are light, and not less of it.
    l.patterns[0] = 2;
    l.pattern = 3;
    l.pattern_from[1] = 1000;
    set(l.shallow, {0.05f, 0.05f, 0.05f, 1});
    set(l.deep, {0.05f, 0.05f, 0.05f, 1});
    draw();
    const int a = at(px, 32, 4)[1], b = at(px, 32, 43)[1];
    CHECK(std::max(a, b) > std::min(a, b) + 30);
    l.pattern_lost = 100;                                 // the water takes all of it
    draw();
    CHECK(std::abs(at(px, 32, 4)[1] - at(px, 32, 43)[1]) < 5);
}

// Light from the sky only, half of it for a surface that stands upright. On plain water it follows the waves; water with a sheen gets it on its smooth
// surface, whatever the waves do.
NXTEST(sky_on_the_waves) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{128, 204, 0, 0}}, false);                  // waves that lean 0.6 up, and as far down
    r.put(3, {{128, 51, 0, 0}}, false);
    r.light = std::make_shared<own::Light>();
    r.light->shadow_strength = 0;
    for (auto* c : {r.light->sun_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    std::fill_n(r.light->sky_color, 3, 0.5f);
    own::ClearLook l;
    set(l.shallow, {1, 1, 1, 1});
    set(l.deep, {1, 1, 1, 1});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    std::vector<uint8_t> px;
    for (const bool sheen : {false, true}) {
        l.sheen = sheen;
        int g[3];
        for (uint32_t i = 0; i < 3; ++i) {
            l.waves = i ? i + 1 : 0;
            own::Scene s = ground(one(1));
            see_through(s, 0.5f, one(0), l);
            REQUIRE(r.draw(s, &px));
            g[i] = gray(px);
        }
        CHECK(g[0] > 60 && g[0] < 220);
        if (sheen) CHECK(std::abs(g[1] - g[0]) < 3 && std::abs(g[2] - g[0]) < 3);
        else CHECK(g[1] > g[0] + 15 && g[2] < g[0] - 30);
    }
}

// Water is a surface for the scene's fog, but where its material keeps it out of the depth the fog finds the ground.
NXTEST(water_out_of_the_depth) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    r.effects->fog.ramp.assign(2, {0, 0, 5000});
    r.effects->fog.start = 1.6f;                          // the camera is 1.5 away from the water and 2 from the ground
    r.effects->fog.end = 1.9f;
    own::ClearLook l;
    set(l.shallow, {1, 0, 0, 1});
    set(l.deep, {1, 0, 0, 1});
    l.shore[0] = 1000;
    l.specular = 0;
    l.sky_mirror = 0;
    std::vector<uint8_t> px;
    for (const bool in_depth : {true, false, true}) {
        l.in_depth = in_depth;
        own::Scene s = ground(one(1));
        see_through(s, 0.5f, one(0), l);
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(seen(px, 32, 24), in_depth ? "r" : "b");
    }
}

// The game gives the water the fog of its own distance and the ground behind it that of the ground's. So water that can be seen through takes no fog away
// from what lies behind it, and what it covers by half lets half of the fogged ground through.
NXTEST(fog_behind_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.put(2, {{0, 0, 0, 255}});
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    auto& fog = r.effects->fog;
    std::vector<uint8_t> bare, half, px;
    for (const auto kind : {own::ClearLook::Kind::Water, own::ClearLook::Kind::BentWater}) {
        own::ClearLook l;
        l.kind = kind;
        l.shore[0] = 1000;
        l.specular = 0;
        l.sky_mirror = 0;
        set(l.shallow, {0, 0, 0, 0});
        set(l.deep, {0, 0, 0, 0});
        const auto water = [&](std::vector<uint8_t>* to) {
            own::Scene s = ground(one(1));
            see_through(s, 0.5f, one(0), l);
            return r.draw(s, to);
        };
        fog.ramp.assign(2, {0, 0, 50});
        // The camera is 1.5 away from the water and 2 from the ground: fog behind the water alone, and fog before both of them.
        for (const auto& [start, end] : {std::pair{1.6f, 1.9f}, std::pair{0.0f, 4.0f}, std::pair{1.0f, 2.5f}}) {
            fog.start = start;
            fog.end = end;
            own::Scene s = ground(one(1));
            REQUIRE(r.draw(s, &bare));
            REQUIRE(water(&px));
            const auto a = at(px, 32, 24), b = at(bare, 32, 24);
            CHECK(close(a, b, 2));
            if (!close(a, b, 2)) std::printf("      fog %g to %g: with water %d %d %d, without %d %d %d\n", start, end, a[0], a[1], a[2], b[0], b[1], b[2]);
        }
        // Black water that covers half, before ground that is all fog: as fog of half the light.
        fog.start = 1.6f;
        fog.end = 1.9f;
        set(l.shallow, {0, 0, 0, 0.5f});
        set(l.deep, {0, 0, 0, 0.5f});
        REQUIRE(water(&half));
        fog.ramp.assign(2, {0, 0, 25});
        own::Scene s = ground(one(1));
        REQUIRE(r.draw(s, &bare));
        const auto a = at(half, 32, 24), b = at(bare, 32, 24);
        CHECK(close(a, b, 3));
        if (!close(a, b, 3)) std::printf("      half: %d %d %d, wanted %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2]);
        CHECK(b[2] > 20 && b[2] < 250);                    // or the two would look alike whatever they are
        const auto same = [&](const char* name, const own::Scene& with, const own::Scene& want, float ramp, float want_ramp, int most) {
            fog.ramp.assign(2, {0, 0, ramp});
            REQUIRE(r.draw(with, &px));
            fog.ramp.assign(2, {0, 0, want_ramp});
            REQUIRE(r.draw(want, &bare));
            const auto have = at(px, 32, 24), is = at(bare, 32, 24);
            CHECK(close(have, is, most));
            CHECK(is[2] > 20 && is[2] < 250);
            if (!close(have, is, most)) std::printf("      %s: %d %d %d, wanted %d %d %d\n", name, have[0], have[1], have[2], is[0], is[1], is[2]);
        };
        const auto over = [&](own::Scene under) {
            see_through(under, 0.5f, one(0), l);
            return under;
        };
        // The same water before black ground, both in fog: .375 of it lies before the water and .5 before the ground.
        const own::Scene black = ground(one(2));
        fog.start = 0;
        fog.end = 4;
        same("half, both in fog", over(black), black, 50, 0.875f * 50, 3);
        // Ground so far behind the water that it counts as the sky: all of it has the fog of the water's distance.
        own::Scene open = over(black);
        float* w = open.instances[0].world;
        w[0] = w[5] = 4e5f;
        w[3] = w[7] = -2e5f;
        w[11] = -1e5f;
        same("no ground", open, black, 50, 0.75f * 50, 3);
        // Very thin water leaves the ground as it is, also where that has less fog than the water, as the fog counts from a point behind it ...
        set(l.shallow, {0, 0, 0, 1});
        set(l.deep, {0, 0, 0, 1});
        l.whole = 0.02f;
        fog.has_origin = true;
        fog.origin[2] = -1;
        fog.end = 2;
        same("thin, less fog behind", over(ground(one(1))), ground(one(1)), 10, 10, 4);
        fog.has_origin = false;
        // ... and where the fog makes brighter what it covers.
        fog.end = 15;
        fog.brightness = 4;
        same("thin, bright fog", over(ground(one(1))), ground(one(1)), 10, 10, 3);
        fog.brightness = 1;
    }
}

// Fog that takes kilometres still changes within a few metres where its curve is steep, or its power below 1: the ground behind water keeps its own there too.
// And what waves bend into view has the fog of the place that is seen, not of the ground straight behind the water.
NXTEST(fog_behind_water_far_and_bent) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.put(3, {{255, 128, 255, 255}}, false);               // all waves lean to the right
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    auto& fog = r.effects->fog;
    fog.ramp.assign(2, {0, 0, 50});
    own::ClearLook l;
    l.shore[0] = 1000;
    l.specular = 0;
    l.sky_mirror = 0;
    set(l.shallow, {0, 0, 0, 0});
    set(l.deep, {0, 0, 0, 0});
    std::vector<uint8_t> bare, px;
    const auto same = [&](const char* name, const own::Scene& scene, int x, int as) {
        own::Scene s = scene;
        REQUIRE(r.draw(s, &bare));
        see_through(s, 0.5f, one(0), l);
        s.instances.back().world[0] = s.instances.back().world[5] = 4;
        s.instances.back().world[3] = s.instances.back().world[7] = -2;
        REQUIRE(r.draw(s, &px));
        const auto a = at(px, x, 24), b = at(bare, as, 24);
        CHECK(close(a, b, 3));
        CHECK(b[0] > 20 && b[0] < 230);                    // there is fog, but not only fog
        if (!close(a, b, 3)) std::printf("      %s: %d %d %d, wanted %d %d %d\n", name, a[0], a[1], a[2], b[0], b[1], b[2]);
    };
    own::Scene far = ground(one(1));                       // 1000 away
    far.instances[0].world[0] = far.instances[0].world[5] = 4000;
    far.instances[0].world[3] = far.instances[0].world[7] = -2000;
    far.instances[0].world[11] = -998;
    fog.start = 0;
    fog.end = 5000;
    fog.curve.assign(65, {0.5f, 0, 0});
    fog.curve[0] = {0, 0, 0};
    same("one steep step", far, 32, 32);
    fog.curve.clear();
    fog.power = 0.5f;
    same("a low power", far, 32, 32);
    fog.power = 1;
    // The left half of the ground is 2 away and the right half 3. A pixel on the left sees the right half, as far beside the middle as it is itself.
    own::Scene step = ground(one(1));
    step.instances.push_back(step.instances[0]);
    step.instances[0].world[11] = -1;
    step.instances[1].world[0] = 2;
    step.draws.push_back({step.draws[0].geometry, 1, 1});
    fog.end = 4;
    l.kind = own::ClearLook::Kind::BentWater;
    l.waves = 3;
    l.bump = 0.5f;
    l.refraction = 0.4f;
    same("bent over a step", step, 25, 38);
}

// A shadow on water lies where the sun puts it. On solid things the place that is asked for is a step along the normal away, which moves its edge a little.
NXTEST(shadow_on_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{255, 255, 255, 255}});
    r.light = std::make_shared<own::Light>();
    r.light->sun_direction[0] = r.light->sun_direction[2] = 0.70710678f;
    r.light->sun_direction[1] = 0;
    r.light->shadow_radius[0] = 1.5f;
    own::ClearLook l;
    set(l.shallow, {1, 1, 1, 1});
    set(l.deep, {1, 1, 1, 1});
    l.shore[0] = 1000;
    l.specular = 0;
    l.sky_mirror = 0;
    const auto dark = [&](bool water, float step) {       // the pixels of the middle row that are in the shadow
        own::Scene s = ground(one(1));
        if (water) see_through(s, 0.2f, one(0), l);
        else s.instances[0].world[11] = 0.2f;
        own::Instance square = {{0.5f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}};
        s.instances.push_back(square);
        s.draws.push_back({s.draws.front().geometry, static_cast<uint32_t>(s.instances.size() - 1), 1});
        r.light->shadow_normal_bias = step;
        std::vector<uint8_t> px;
        CHECK(r.draw(s, &px, 1));
        uint64_t row = 0;
        for (int x = 0; x < 64; ++x) row |= uint64_t{at(px, x, 24)[0] + 40 < at(px, 2, 24)[0]} << x;
        return row;
    };
    const uint64_t solid = dark(false, 0), wet = dark(true, 0);
    CHECK(solid && wet);
    CHECK(dark(false, 200) != solid);
    CHECK_EQ(dark(true, 200), wet);
}

// Two layers above a plane. For the comparison put exactly the remaining fraction of the
// incoming light in the scene. This checks the blend before exposure independently of the curve.
NXTEST(overhead_darkness) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{160, 160, 160, 255}});
    r.put(2, {{51, 102, 0, 255}}, false);
    own::Scene s = ground(one(1));
    // The height must be identical at all four sample centres in the enlargement.
    const float camera[16] = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.1f, 0, -1, 0, 2};
    const float plane[12] = {4, 0, 0, -2, 0, 0, -1, 0, 0, 4, 0, -2};
    std::copy_n(camera, 16, s.view_projection);
    std::copy_n(plane, 12, s.instances.front().world);
    auto& b = s.surfaces.baked;
    b.power = 2;
    b.scale = 0.1f;
    b.uv[2] = b.uv[3] = 0.5f;
    b.rate[0] = 1;
    b.rate[1] = 1.5f;
    auto check = [&](float expected) {
        std::vector<uint8_t> actual, ref;
        r.light = std::make_shared<own::Light>();
        std::fill_n(r.light->sun_color, 3, 0.f);
        b.texture = 2;
        REQUIRE(r.draw(s, &actual, 1));
        b.texture = 0;
        for (auto& x : r.light->sky_color) x *= expected;
        for (auto& x : r.light->ground_color) x *= expected;
        REQUIRE(r.draw(s, &ref, 1));
        CHECK(close(at(actual, 32, 24), at(ref, 32, 24), 2));
    };
    check(0.16f);      // max(0.2, 0.4 * 1.5)
    b.uv[2] = -1;
    check(1.0f);       // no height outside the square
    b.uv[2] = 0;
    check(0.49f);      // exactly half the height at the edge of the one-texel image
    b.uv[2] = 0.5f;
    b.threshold[1] = 0.005f;
    check(0.49f);      // 0.05 world units below the upper layer, half of 0.6
    b.rate[1] = 4;
    check(0.04f);      // 0.4 * 4 * 0.5 = 0.8, not 0.5
    b.threshold[1] = 0.01f;
    check(0.64f);      // only the lower layer
    b.minimum = 0.82f;
    check(0.82f);
    b.threshold[0] = 1;
    check(1.0f);
    b.origin = -2;
    b.minimum = 0;
    b.threshold[0] = -1;
    b.rate[0] = 0.5f;
    check(0.25f);     // saturate the stored height minus the receiver before multiplying by 0.5

    // On the +Z square the centre of (48,24) is at X=1.03125, Z=0. A half-unit normal
    // shift should put it at (1/8,3/4), the first texel of the second row.
    s = ground(one(1));
    r.put_numbers(3, {{}, {}, {}, {}, {0.75f, 0, 0, 0}, {}, {}, {}});
    b.texture = 3;
    b.power = 1;
    b.scale = 0.0001f;
    b.shift = 0.5f;
    b.uv[0] = 0.5f;
    b.uv[1] = 1;
    b.uv[2] = -0.390625f;
    b.uv[3] = 0.25f;
    b.rate[0] = 1;
    std::vector<uint8_t> shifted, plain;
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.f);
    REQUIRE(r.draw(s, &shifted, 1));
    b.shift = 0;
    REQUIRE(r.draw(s, &plain, 1));
    CHECK(at(shifted, 48, 24)[0] + 10 < at(plain, 48, 24)[0]);
    CHECK(close(at(shifted, 32, 24), at(plain, 32, 24), 1));
}

// The square faces +Z, with clip W = 2. The capsule lies directly above one pixel, halfway through its fade.
NXTEST(body_shade) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{160, 160, 160, 255}});
    r.put(2, {{128, 0, 0, 255}}, false);
    own::Scene s = ground(one(1));
    s.materials[0].no_corners = true;  // a material can refuse corners and still receive body shade
    own::Capsule foot{};
    foot.center[0] = 4 * (16.5f / kW) - 2;
    foot.center[1] = 4 * (15.5f / kH) - 2;
    foot.center[2] = 0.25f;
    foot.radius = 0.125f;
    foot.falloff = 0.25f;
    foot.strength = 1;
    for (int j = 0; j < 3; ++j) {
        foot.local[j][j] = 1;
        foot.local[j][3] = -foot.center[j];
        foot.reach[j] = foot.radius + foot.falloff;
    }
    auto check = [&](float remaining, bool flip = false) {
        const auto y = flip ? kH - 16 : 15;
        r.light = std::make_shared<own::Light>();
        std::fill_n(r.light->sun_color, 3, 0.f);
        std::vector<uint8_t> actual, ref;
        REQUIRE(r.draw(s, &actual, 1, flip));
        own::Scene clear = s;
        clear.capsules.clear();
        clear.surfaces.baked = {};
        for (auto& x : r.light->sky_color) x *= remaining;
        for (auto& x : r.light->ground_color) x *= remaining;
        REQUIRE(r.draw(clear, &ref, 1, flip));
        CHECK(close(at(actual, 16, y), at(ref, 16, y), 2));
    };
    s.capsules = {foot};
    check(0.5f);
    check(0.5f, true);
    s.capsules.front().strength = 3;
    check(0.0f);
    // Cross into the second word. The other boxes sit behind the receiver.
    s.capsules.assign(32, foot);
    for (auto& box : s.capsules) box.center[2] *= -1;
    check(1.0f);
    s.capsules.push_back(foot);
    s.capsules.push_back(foot);
    check(0.25f);
    auto& map = s.surfaces.baked;
    map.texture = 2;
    map.power = 1;
    map.scale = 0.1f;
    map.origin = -foot.center[1] * map.scale;
    map.uv[2] = map.uv[3] = 0.5f;
    map.rate[0] = 1;
    check(0.25f * (127.0f / 255));
}

// A spot can lie across a vertical wall. Keep the stronger loss in the overlap.
NXTEST(ground_spots) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{64, 0, 0, 255}}, false);
    r.put(3, {{190, 0, 0, 255}}, false);
    auto s = ground(one(1));
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> before, one_spot, both, flipped;
    REQUIRE(r.draw(s, &before, 1));
    own::DarkSpot spot;
    spot.to_world[0] = spot.to_world[5] = 2;
    spot.to_world[7] = spot.to_world[10] = 1;
    spot.to_box[0] = spot.to_box[5] = 0.5f;
    spot.to_box[7] = -0.5f;
    spot.to_box[10] = 1;
    spot.picture = 2;
    s.spots.push_back(spot);
    REQUIRE(r.draw(s, &one_spot, 1));
    CHECK(gray(one_spot) < gray(before));
    CHECK_EQ(gray(one_spot, 4), gray(before, 4));
    s.materials[0].no_corners = true;
    REQUIRE(r.draw(s, &both, 1));
    CHECK_EQ(gray(both), gray(one_spot));   // a spot counts even on a receiver without corners
    s.materials[0].no_corners = false;
    spot.to_world[3] = 1;
    spot.to_box[3] = -0.5f;
    spot.picture = 3;
    s.spots.push_back(spot);
    REQUIRE(r.draw(s, &both, 1));
    CHECK_EQ(gray(both, 38), gray(one_spot, 38));
    CHECK(gray(both, 54) < gray(before, 54));
    CHECK(gray(both, 54) > gray(both, 38));
    REQUIRE(r.draw(s, &flipped, 1, true));
    CHECK_EQ(gray(flipped, 25), gray(one_spot, 25));
    CHECK_EQ(gray(flipped, 4), gray(before, 4));
    // In direct light alone the spot still takes away its configured share, with no corner search.
    for (auto* c : {r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    std::fill_n(r.light->sun_color, 3, 1.0f);
    std::copy_n(std::array<float, 3>{0, 0, 1}.begin(), 3, r.light->sun_direction);
    r.light->shadow_strength = 0;
    s.surfaces.corners.tint = 0;
    s.surfaces.corners.direct = 0.5f;
    s.spots.resize(1);
    REQUIRE(r.draw(s, &one_spot, 1));
    s.spots.clear();
    REQUIRE(r.draw(s, &before, 1));
    CHECK(gray(one_spot) < gray(before));
    std::fill_n(r.light->sun_color, 3, 1.0f - 0.5f * (1.0f - 64.0f / 255.0f));
    REQUIRE(r.draw(s, &both, 1));
    CHECK(close(at(one_spot, 32, 24), at(both, 32, 24), 2));
}

// The edge of a spot is as sharp as a pixel, wherever it lies, as in a picture of the full size: nothing lies between dark and not dark.
NXTEST(sharp_spot) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{64, 0, 0, 255}}, false);
    auto s = ground(one(1));
    Image game;
    const std::vector<Rgba> grey(size_t{kW} * kH, Rgba{128, 128, 128, 255});
    REQUIRE(r.upload(kW, kH, VK_FORMAT_R8G8B8A8_SRGB, grey.data(), grey.size() * 4, &game));
    r.images.push_back(game);
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> before, seen;
    own::DarkSpot spot;
    spot.to_world[5] = 2;
    spot.to_world[7] = spot.to_world[10] = 1;
    spot.to_box[5] = 0.5f;
    spot.to_box[7] = -0.5f;
    spot.to_box[10] = 1;
    spot.picture = 2;
    const auto reach = [&](float wide) {               // from -1. The view is four wide
        auto& b = s.spots[0];
        b.to_world[0] = wide;
        b.to_world[3] = wide / 2 - 1;
        b.to_box[0] = 1 / wide;
        b.to_box[3] = -b.to_world[3] / wide;
    };
    for (const bool half : {false, true}) {            // ours is only the left half then: the same view, cut off
        r.game = half ? game.view : VK_NULL_HANDLE;
        const int width = half ? kW / 2 : kW;
        s.spots.clear();
        REQUIRE(r.draw(s, &before, 1));
        s.spots.push_back(spot);
        int last = 0, steps = 0;
        for (int i = 0; i < 24; ++i) {                 // a little further each time
            const float wide = (half ? 0.6f : 0.9f) + 0.011f * static_cast<float>(i);
            reach(wide);
            REQUIRE(r.draw(s, &seen, 1));
            const int dark = gray(seen, 18);
            CHECK(dark < gray(before, 18));
            int n = 0;
            for (int x = 0; x < width; ++x) {
                const int v = gray(seen, x);
                n += v == dark;
                CHECK(v == dark || v == gray(before, x));
            }
            CHECK_MSG(std::abs(static_cast<float>(n) - wide * kW / 4) <= 1, std::to_string(n));   // where it is
            if (i) CHECK(n == last || n == last + 1);
            steps += i && n != last;
            last = n;
        }
        CHECK(steps >= 3);
    }
    // Drawn smaller, with odd sizes, and shown larger: the edge is smooth, and in the same place.
    r.game = VK_NULL_HANDLE;
    r.extent = {63, 47};
    r.smoothing = {render_status::Backend::Taau, {51, 39}};
    s.spots.clear();
    REQUIRE(r.draw(s, &before, 12));
    CHECK(r.own.stats().smoothed);
    s.spots.push_back(spot);
    for (const float wide : {0.6f, 0.97f, 1.4f}) {
        reach(wide);
        REQUIRE(r.draw(s, &seen, 40));
        const auto dark = static_cast<float>(gray(seen, 20));
        CHECK(dark < static_cast<float>(gray(before, 20)));
        float n = 0;
        for (int x = 0; x < static_cast<int>(kW); ++x) n += static_cast<float>(gray(before, x) - gray(seen, x)) / (static_cast<float>(gray(before, x)) - dark);
        CHECK_MSG(std::abs(n - wide * kW / 4) <= 1, std::to_string(n));
    }
}

// Without memory for the picture of the spots only they are missing. It is not asked for in every frame, and they come back.
NXTEST(spots_without_memory) {
    static bool refuse;
    static int asked;
    struct Hook {
        Hook() {
            refuse = true;
            asked = 0;
            allocation_result_for_test = [](const char* name) {
                return refuse && std::string_view(name) == "own dark spots" ? (++asked, VK_ERROR_OUT_OF_DEVICE_MEMORY) : VK_SUCCESS;
            };
        }
        ~Hook() { allocation_result_for_test = nullptr; }
    } const hook;
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{64, 0, 0, 255}}, false);
    auto s = ground(one(1));
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> bare, body, seen;
    REQUIRE(r.draw(s, &bare, 1));
    own::Capsule foot{};                               // somebody's shade, to the right of the spot
    foot.center[0] = 1;
    foot.center[2] = 0.25f;
    foot.radius = 0.125f;
    foot.falloff = 0.25f;
    foot.strength = 1;
    for (int j = 0; j < 3; ++j) {
        foot.local[j][j] = 1;
        foot.local[j][3] = -foot.center[j];
        foot.reach[j] = foot.radius + foot.falloff;
    }
    s.capsules = {foot};
    REQUIRE(r.draw(s, &body, 1));
    CHECK(gray(body, 48) < gray(bare, 48));
    own::DarkSpot spot;
    spot.to_world[0] = spot.to_box[0] = 1;             // from -1 to 0
    spot.to_world[3] = -0.5f;
    spot.to_box[3] = 0.5f;
    spot.to_world[5] = 2;
    spot.to_world[7] = spot.to_world[10] = 1;
    spot.to_box[5] = 0.5f;
    spot.to_box[7] = -0.5f;
    spot.to_box[10] = 1;
    spot.picture = 2;
    s.spots.push_back(spot);
    REQUIRE(r.draw(s, &seen, 20));
    CHECK(seen == body);
    CHECK_EQ(asked, 1);
    refuse = false;
    REQUIRE(r.draw(s, &seen, 1));
    CHECK(seen == body);                               // not yet
    REQUIRE(r.draw(s, &seen, 300));
    CHECK(gray(seen, 24) < gray(body, 24));
    CHECK_EQ(gray(seen, 48), gray(body, 48));
}

// Spots that come into view long after the start, go for a long time and come again. In between their picture is given back.
NXTEST(spots_come_late) {
    static int made;
    struct Hook {
        Hook() {
            made = 0;
            allocation_result_for_test = [](const char* name) { return made += std::string_view(name) == "own dark spots", VK_SUCCESS; };
        }
        ~Hook() { allocation_result_for_test = nullptr; }
    } const hook;
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{64, 0, 0, 255}}, false);
    const auto without = ground(one(1));
    auto with = without;
    own::DarkSpot spot;
    spot.to_world[0] = spot.to_world[5] = 2;
    spot.to_world[7] = spot.to_world[10] = 1;
    spot.to_box[0] = spot.to_box[5] = 0.5f;
    spot.to_box[7] = -0.5f;
    spot.to_box[10] = 1;
    spot.picture = 2;
    with.spots.push_back(spot);
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> bare, seen;
    for (int time = 1; time < 3; ++time) {
        REQUIRE(r.draw(without, &bare, 610));
        CHECK_EQ(made, time - 1);
        CHECK_EQ(gray(bare), gray(bare, 4));
        for (int i = 0; i < 3; ++i) {                  // in the first frame too
            REQUIRE(r.draw(with, &seen, 1));
            CHECK(gray(seen) < gray(bare));
            CHECK_EQ(gray(seen, 4), gray(bare, 4));
        }
        CHECK_EQ(made, time);                          // one for all three
    }
}

// Camera at (0, 0, 2), well inside the box. Without the back faces no fragment reaches the wall.
NXTEST(inside_spot) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{51, 0, 0, 255}}, false);
    auto s = ground(one(1));
    r.light = std::make_shared<own::Light>();
    std::fill_n(r.light->sun_color, 3, 0.0f);
    std::vector<uint8_t> before, shaded;
    REQUIRE(r.draw(s, &before, 1));
    auto& spot = s.spots.emplace_back();
    spot.picture = 2;
    spot.to_world[5] = spot.to_world[10] = 8;
    spot.to_world[7] = 4;
    spot.to_box[5] = spot.to_box[10] = 0.125f;
    spot.to_box[7] = -0.5f;
    std::vector<uint8_t> expected;
    for (bool mirror : {false, true}) {
        spot.mirrored = mirror;
        spot.to_world[0] = mirror ? -8 : 8;
        spot.to_box[0] = mirror ? -0.125f : 0.125f;
        for (bool top : {false, true}) {
            REQUIRE(r.draw(s, &shaded, 1, top));
            if (expected.empty()) expected = shaded;
            for (auto x : {8, 32, 56}) {
                CHECK(gray(shaded, x) < gray(before, x));
                CHECK_EQ(gray(shaded, x), gray(expected, x));
            }
        }
    }
}

// A rotated box is wider than the gap between the wall and the adjacent pier.
// The two plateaux in a synthetic mask should transmit 20% and about 97% of direct light.
NXTEST(arch_wall) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{51, 0, 0, 255}, {51, 0, 0, 255}, {247, 0, 0, 255}, {247, 0, 0, 255}}, false);
    auto s = ground(one(1));
    r.light = std::make_shared<own::Light>();
    for (auto* a : {r.light->sky_color, r.light->ground_color}) std::fill_n(a, 3, 0.0f);
    std::fill_n(r.light->sun_color, 3, 1.0f);
    std::copy_n(std::array<float, 3>{0, 0, 1}.begin(), 3, r.light->sun_direction);
    r.light->shadow_strength = 0;
    s.surfaces.corners.tint = 0;
    s.surfaces.corners.direct = 1;
    own::DarkSpot spot;
    // A square footprint turned by 45 degrees, viewed from outside the volume.
    spot.to_world[0] = spot.to_world[8] = spot.to_world[10] = 1.6f;
    spot.to_world[2] = -1.6f;
    spot.to_world[5] = 1;
    spot.to_world[7] = 0.5f;
    spot.to_box[0] = spot.to_box[2] = spot.to_box[10] = 0.3125f;
    spot.to_box[8] = -0.3125f;
    spot.to_box[5] = 1;
    spot.to_box[7] = -0.5f;
    spot.picture = 2;
    s.spots.push_back(spot);
    std::vector<uint8_t> seen, reference;
    REQUIRE(r.draw(s, &seen, 1));
    s.spots.clear();
    for (auto [x, red] : {std::pair{16, 51}, std::pair{48, 247}}) {
        std::fill_n(r.light->sun_color, 3, red / 255.0f);
        REQUIRE(r.draw(s, &reference, 1));
        CHECK(close(at(seen, x, 24), at(reference, x, 24), 2));
    }
    CHECK(gray(seen, 16) < gray(seen, 48));
}

// Straight down from y = 16. Each cell covers exactly two pixels in both directions. A black
// ground and white pattern isolate the veil's opacity in green, after the default display curve.
NXTEST(hidden_ground) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}}, false);
    own::Scene s = scene(one(1));
    const float projection[16] = {1, 0, 0, 0, 0, 0, 4.0f / 3, 0, 0, 0, 0, 0.1f, 0, -1, 0, 16};
    std::copy_n(projection, 16, s.view_projection);
    const float floor[12] = {32, 0, 0, -16, 0, 0, -1, 0, 0, 32, 0, -16};
    auto* w = s.instances.front().world;
    std::copy_n(floor, 12, w);
    auto view = std::make_shared<own::Sight>();
    s.sight = view;
    view->battle = std::make_shared<own::SightBattle>();
    view->owner = 1;
    view->pattern = 2;
    view->scale = 1.5f;
    view->colour[1] = 1;
    view->opacity = 0.8f;
    view->cell = 1;
    view->high = 8;
    view->weight = 0.75f;
    std::vector<uint8_t> px;
    const auto check = [&](int x, int y, float field, float height = 0.0f) {
        const auto ease = [](float v) { return v * v * (3 - 2 * v); };
        const float clear = 1 - ease(field), h = ease(height / 8);
        const float amount = view->opacity * (1 - clear * clear) * (1 - h * h * h * h);
        const int expected = static_cast<int>(std::lround(std::pow(amount, 1 / 2.2f) * 255));
        CHECK(std::abs(at(px, x, y)[1] - expected) <= 2);
    };
    REQUIRE(r.draw(s, &px, 1));
    CHECK(r.own.stats().hidden_ground);
    check(24, 42, 0);
    view->covered.fill(255);
    REQUIRE(r.draw(s, &px, 1));
    check(24, 42, 0.75f);
    // The camera jumps in the middle of a change. The game's runs a quarter of a second, 15 pictures, whatever the camera does.
    view->reset = true;
    view->covered.fill(0);
    REQUIRE(r.draw(s, &px, 1));
    check(24, 42, 0);
    view->reset = false;
    view->covered.fill(255);
    view->alternate = true;
    for (const int over : {5, 6, 7}) {
        view->weight = over / 15.0f;
        s.cut = over == 6;
        s.has_previous = over == 7;   // all zero: a new camera even without smoothing
        REQUIRE(r.draw(s, &px, 1));
        check(24, 42, over / 15.0f);
    }
    view->alternate = s.has_previous = false;
    view->weight = 0.75f;
    view->reset = true;   // from here on without a history
    REQUIRE(r.draw(s, &px, 1));
    check(24, 42, 1);
    view->covered[25 * 32 + 12] = 0;
    REQUIRE(r.draw(s, &px, 1));
    check(24, 42, 0);
    check(25, 43, 0);
    check(23, 42, 1);
    view->center[0] = 0.25f;   // pixel 24 is now halfway between a covered texel and an open one
    REQUIRE(r.draw(s, &px, 1));
    check(24, 42, 0.5f);
    view->center[0] = 0;
    check(50, 16, 1);    // not transposed
    REQUIRE(r.draw(s, &px, 1, true));
    check(24, 5, 0);
    view->covered.fill(255);
    w[7] = 4;
    REQUIRE(r.draw(s, &px, 1));
    check(32, 24, 1, 4);
    w[7] = 8;
    REQUIRE(r.draw(s, &px, 1));
    check(32, 24, 1, 8);
    w[7] = 0;
    w[0] = 16;               // the ground ends in the middle. Beyond it the veil lies on a place far below
    // There the colour that the picture begins with is behind it, not black.
    std::vector<uint8_t> bare;
    const auto beyond = [&](float field) {
        s.sight = nullptr;
        REQUIRE(r.draw(s, &bare, 1));
        s.sight = view;
        REQUIRE(r.draw(s, &px, 1));
        const float clear = 1 - field, amount = view->opacity * (1 - clear * clear), before = std::pow(at(bare, 48, 24)[1] / 255.0f, 2.2f);
        const int expected = static_cast<int>(std::lround(std::pow(before + (1 - before) * amount, 1 / 2.2f) * 255)), got = at(px, 48, 24)[1];
        if (std::abs(got - expected) > 2) std::printf("      field %.0f: %d, expected %d over %d\n", field, got, expected, at(bare, 48, 24)[1]);
        CHECK(std::abs(got - expected) <= 2);
    };
    beyond(1);
    check(16, 24, 1);
    view->covered.fill(0);
    beyond(0);
    view->covered.fill(255);
    s.view_projection[13] = 1;   // up into the sky
    s.view_projection[15] = -16;
    beyond(0);
    s.view_projection[13] = -1;
    s.view_projection[15] = 16;
    w[0] = 32;
    auto& people = r.people = std::make_shared<own::Characters>();
    people->materials.push_back(one(1));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    auto& bone = people->bones.emplace_back();
    std::memcpy(bone.row, floor, sizeof floor);
    bone.row[1][3] = 1;
    auto& mesh = people->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = s.draws.front().geometry;
    mesh.material_index = 0;
    view->mask = true;
    REQUIRE(r.draw(s, &px, 1));
    check(32, 24, 0);
    view->on_people = 1;
    REQUIRE(r.draw(s, &px, 1));
    check(32, 24, 1, 1);
    view->pattern = 33;
    CHECK(!r.draw(s, &px, 1));
    CHECK(view->battle->refused.load());
    view->pattern = 2;
    CHECK(!r.draw(s, &px, 1));    // same battle stays with the game
    view->battle = std::make_shared<own::SightBattle>();
    view->battle->placed = true; // live game has already recorded the Place mark
    view->frame = 1;
    view->pattern = 33;
    CHECK(!r.draw(s, &px, 1));    // still loading, never exposed an uncovered frame
    CHECK(!view->battle->refused.load());
    CHECK(!view->battle->shown.load());
    view->frame = 2;
    view->pattern = 2;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(view->battle->shown.load());
    own::Scene empty;
    empty.sight = view;
    // After a covered picture, an empty graph keeps the game's recording for
    // that frame alone. The next world must get its cover again.
    view->frame = 3;
    CHECK(!r.draw(empty, &px, 1));
    CHECK(!view->battle->refused.load());
    view->frame = 4;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(r.own.stats().hidden_ground);
    check(32, 24, 1, 1);
    // Before the first picture, empty graphs are ordinary loading frames.
    view->battle = std::make_shared<own::SightBattle>();
    CHECK(!r.draw(empty, &px, 1));
    CHECK(!view->battle->refused.load());
    CHECK(!view->battle->shown.load());
    REQUIRE(r.draw(s, &px, 1));
    CHECK(r.own.stats().hidden_ground);
    check(32, 24, 1, 1);
    // The queue refuses a part of a picture, or something else throws (0, at another size): that picture is lost, but not the cover of the battle.
    const VkExtent2D size = r.extent;
    for (const uint32_t part : {uint32_t{own::Renderer::Prepared}, uint32_t{own::Renderer::Solids}, 0u}) {
        own::FrameScene f;
        f.characters = r.people;
        f.world = std::shared_ptr<const own::Scene>(std::shared_ptr<void>(), &s);
        if (part) r.own.hand_over([]() -> VkCommandBuffer { throw std::runtime_error("refused"); }, part);
        else r.extent = {2 * size.width, 2 * size.height}, own::retired_throws_for_test = 1;
        FrameInfo fi;
        REQUIRE(r.rend->begin_frame(&fi));
        bool thrown = false;
        try {
            (void)r.own.record(fi.cmd, fi.slot, f, r.extent, false, r.game, resolve, texture, {}, r.smoothing);
        } catch (const std::exception&) {
            thrown = true;
        }
        own::retired_throws_for_test = 0;
        r.extent = size;
        r.own.hand_over(nullptr, 0);
        r.own.discard();
        r.pass.record(fi.cmd, fi.view, fi.extent, r.blank.view, r.extent, nullptr, false);
        r.rend->end_frame();
        CHECK(thrown);
        CHECK(!view->battle->refused.load());
        REQUIRE(r.draw(s, &px, 1));
        CHECK(r.own.stats().hidden_ground);
        check(32, 24, 1, 1);
    }
}

// The meter must see the same unlit wall both times. The bright veil on the right
// covers the centre of the image but must not dim the exposed strip at the left.
NXTEST(meter_before_cover) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{96, 96, 96, 255}});
    r.put(2, {{255, 255, 255, 255}}, false);
    auto s = ground(one(1));
    auto view = std::make_shared<own::Sight>();
    s.sight = view;
    view->battle = std::make_shared<own::SightBattle>();
    view->owner = 1;
    view->pattern = 2;
    view->scale = 1;
    std::fill_n(view->colour, 3, 4.0f);
    view->opacity = 1;
    view->cell = 0.125f;
    view->low = 3;
    view->high = 4;
    view->weight = 1;
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = true;
    r.effects->exposure.by_light = false;
    r.effects->exposure.brighter_speed = r.effects->exposure.darker_speed = 1e6f;
    std::vector<uint8_t> first, second;
    REQUIRE(r.draw(s, &first));
    for (size_t i = 0; i < view->covered.size(); ++i)
        if (i % 32 >= 8) view->covered[i] = 255;
    REQUIRE(r.draw(s, &second));
    CHECK(gray(second, 40) > gray(first, 40) + 10);
    CHECK(gray(first, 6) > 5 && gray(first, 6) < 250);
    CHECK(close(at(first, 6, 24), at(second, 6, 24), 2));
}

NXTEST(mark_bins) {
    const own::MarkBins off(4096, 2304, 0);
    CHECK_EQ(off.size(), 0ull);
    const own::MarkBins grid(97, 65, 1100);
    CHECK_EQ(grid.count, 1024u);
    CHECK_EQ(grid.columns, 4u);
    CHECK_EQ(grid.rows, 3u);
    CHECK_EQ(grid.stride, 33u);
    std::vector<uint32_t> words(grid.size());
    for (uint32_t i : {1024u, 1023u, 97u, 96u, 32u, 31u, 0u, 96u}) grid.add(words, {1, 0, 3, 2}, i);
    for (uint32_t tile = 0; tile < 12; ++tile) {
        const auto at = tile * grid.stride;
        if (tile != 1 && tile != 2 && tile != 5 && tile != 6) {
            CHECK_EQ(words[at], 0u);
            continue;
        }
        CHECK_EQ(words[at], 0x8000000bu);
        CHECK_EQ(words[at + 1], 0x80000001u);
        CHECK_EQ(words[at + 2], 1u);
        CHECK_EQ(words[at + 4], 3u);
        CHECK_EQ(words[at + 32], 0x80000000u);
    }
    const float clip[] = {1,0,0,0, 0,1,0,0, 0,0,0,0.1f, 0,0,-1,0};
    const float screen[] = {192,65};
    const float axes[3][3] = {{0.1f,0,0}, {0,0.1f,0}, {0,0,0.1f}};
    float center[] = {-0.5f, 0.5f, -1};
    const auto bounds = [&](float y) { return grid.bounds(clip, screen, y, 97, center, axes); };
    CHECK_EQ(bounds(1).y0, 1u);
    CHECK_EQ(bounds(-1).y0, 0u);
    center[0] = 0.5f;
    CHECK(bounds(1).empty());      // on the game's side of the split picture
    center[2] = 0;
    CHECK(bounds(1).empty());      // crossing the eye outside the view
    center[0] = center[1] = 0;
    CHECK_EQ(bounds(1).x1, 4u);   // crosses the eye inside the view
    center[2] = 1;
    CHECK(bounds(1).empty());
}

NXTEST(mark_order) {
    own::MarkBuffer buffer;
    own::GroundMark sample{};
    const auto one = own::MarkBins::Range{0, 0, 1, 1};
    const own::MarkBins none(97, 64, 0);
    std::vector<uint32_t> data(4, ~0u);
    CHECK_EQ(buffer.bytes(none), 16ull);
    REQUIRE(buffer.write(none, data));
    CHECK_EQ(data.back(), 0u);
    buffer.add(sample, {});
    for (uint32_t i = 0; i < 1031; ++i) {
        sample.image = 1 + (i * 33) % 71;
        sample.options = 0x1bu;
        buffer.add(sample, one);
    }
    buffer.finish_emitter(0, own::ParticleOrder::AsTheyAre);
    buffer.keep_last();
    CHECK_EQ(buffer.excess, 7ull);
    const own::MarkBins grid(97, 64, 1031);
    CHECK(!buffer.write(grid, data));
    data.resize(static_cast<size_t>(buffer.bytes(grid)) / 4);
    REQUIRE(buffer.write(grid, data));
    CHECK_EQ(data[3], 1024u);
    const auto at = 4 + 40 * data[3];
    CHECK_EQ(data[at], ~0u);
    uint32_t current = 0;
    for (uint32_t group = data[at]; group; group &= group - 1) {
        const auto first = std::countr_zero(group);
        for (uint32_t word = data[at + 1 + first]; word; word &= word - 1) {
            const auto i = 32 * first + std::countr_zero(word);
            CHECK_EQ(static_cast<uint32_t>(i), current);
            CHECK_EQ(data[4 + 40 * i + 28], 1 + ((current + 7) * 33) % 71);
            CHECK_EQ(data[4 + 40 * i + 31], 0x1bu);
            ++current;
        }
    }
    CHECK_EQ(current, 1024u);
    CHECK_EQ(data[at + 33], 0u);
    buffer.clear();
    CHECK_EQ(buffer.excess, 0ull);
    CHECK(buffer.visible.empty());
}


NXTEST(mark_order_overflow) {
    const own::MarkBins::Range tile{0, 0, 1, 1};
    own::MarkBuffer buffer;
    own::ParticleKind kind{};
    // The first in memory comes last in drawing order. Retain it even on overflow.
    kind.order = own::ParticleOrder::NewestFirst;
    for (uint32_t i = 0; i <= own::MarkBins::kLimit; ++i)
        buffer.add_particle({}, tile, kind, static_cast<float>(i), 1, i);
    buffer.finish_emitter(0, kind.order);
    buffer.keep_last();
    REQUIRE(buffer.visible.size() == own::MarkBins::kLimit);
    CHECK_EQ(buffer.visible.front().index, own::MarkBins::kLimit - 1u);
    CHECK_EQ(buffer.visible.back().index, 0u);
    CHECK_EQ(buffer.excess, 1ull);
}

NXTEST(mark_order_across_emitters) {
    own::MarkBuffer buffer;
    own::ParticleKind kind{};
    kind.order = own::ParticleOrder::NewestFirst;
    constexpr uint32_t per = 900, total = 3 * per;
    for (uint32_t emitter = 0; emitter < 3; ++emitter) {
        const auto first = buffer.visible.size();
        own::GroundMark mark{};
        mark.image = emitter;
        for (uint32_t i = 0; i < per; ++i)
            buffer.add_particle(mark, {0, 0, 1, 1}, kind, static_cast<float>(i), 1, i);
        buffer.finish_emitter(first, kind.order);
    }
    // The third emitter has taken us past twice the limit. The early trim
    // already kept the end of the second emitter and all of the third.
    REQUIRE(buffer.visible.size() == own::MarkBins::kLimit);
    buffer.keep_last();
    CHECK_EQ(buffer.excess, total - own::MarkBins::kLimit);
    for (uint32_t i = 0; i < buffer.visible.size(); ++i) {
        const uint32_t position = total - own::MarkBins::kLimit + i;
        CHECK_EQ(buffer.visible[i].box.image, position / per);
        CHECK_EQ(buffer.visible[i].index, per - 1 - position % per);
    }
}

NXTEST(mark_projection) {
    own::GroundMark mark{};
    own::MarkBox box;
    const float place[] = {17, -3, 50};
    float span[3][3] = {{2, 2, 0}, {0, 0, 4}, {2, -1, 0}};
    const float pivot[] = {1, -0.5f};
    for (float sign : {-1.0f, 1.0f}) {
        span[2][0] = 2 * sign;
        span[2][1] = -sign;
        REQUIRE(box.set(mark, place, span, pivot));
        CHECK_EQ(box.centre[0], 18);
        CHECK_EQ(box.centre[1], -2);
        CHECK_EQ(box.centre[2], 49);
        for (int i = 0; i < 8; ++i) {
            const float x = i & 1 ? 1.0f : -1.0f, y = i & 2 ? 1.0f : -1.0f, z = i & 4 ? 1.0f : -1.0f;
            const float p[] = {18 + x + sign * z, -2 + x - sign * z * 0.5f, 49 + y * 2};
            const auto get = [](const float* a, const float* v) { return a[0] * v[0] + a[1] * v[1] + a[2] * v[2] + a[3]; };
            const float q[] = {get(mark.local, p), get(mark.local + 4, p), get(mark.local + 8, p)};
            CHECK(std::abs(q[0] - x) + std::abs(q[1] - y) + std::abs(q[2] - z) < 1e-5f);
        }
    }
    span[2][1] = 2;
    CHECK(!box.set(mark, place, span, pivot));
}

NXTEST(mark_pose) {
    own::ParticleKind kind;
    kind.mark.bits = own::ParticleMark::kGlowAsShown;
    kind.mark.glow[1] = 1;
    kind.mark.glow_strength = 7;
    auto& l = kind.look;
    l.turn = own::ParticleTurn::Yzx;
    l.keys[4] = 2;
    l.size[0] = {0, 0, 0, 0};
    l.size[1] = {2, 2, 2, 1};
    l.centre[0] = 1;
    l.alpha_input[0] = own::ParticleInput::OtherInverse;
    own::ParticleEmitter e;
    e.time = 1;
    e.size[0] = 2;
    e.fade = 0.5f;
    e.axes[3] = 5;
    own::Particle p{};
    p.life = 2;
    p.turn[1] = 1.57079633f;
    p.size[0] = p.size[1] = p.size[2] = 1;
    own::MarkBox box;
    own::GroundMark row{};
    const float depth[] = {0, 0, -1, 0};
    float ahead = 0;
    const auto posed = [&] { return own::projected::pose(kind, e, p, e.axes, own::Way(kind.drag), depth, row, box, ahead); };
    REQUIRE(own::mark_inputs(row, kind, {1, 0, 0}, 1000));   // given as it is shown: whatever the light's units
    REQUIRE(posed());
    CHECK(std::abs(box.centre[0] - 5) + std::abs(box.centre[2] + 1) < 1e-6f);
    CHECK(std::abs(row.glow[1] - 1.28f) < 1e-6f);
    CHECK_EQ(row.fade, 0.5f);
    CHECK_EQ(row.alpha_input[0], 4u);
    // What it took of the one that set it free: on its first colour and alpha.
    REQUIRE(own::projected::pose(kind, e, p, e.axes, own::Way(kind.drag), depth, row, box, ahead, {2, 3, 5, 0.5f}));
    CHECK(row.colour[0] == 2 && row.colour[1] == 3 && row.colour[2] == 5 && row.colour[3] == 0.5f);
    CHECK(row.second[0] == 1 && row.second[1] == 1 && row.second[2] == 1 && row.second[3] == 1);
    CHECK(!own::projected::pose(kind, e, p, e.axes, own::Way(kind.drag), depth, row, box, ahead, {1, 1, 1, 0}));
    e.fade = 0;
    CHECK(!posed());
    e.fade = 1;
    p.place[0] = 1e15f;
    CHECK(!posed());
    p.place[0] = 0;
    p.place[1] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!posed());
    p.place[1] = 0;
    p.born = -1;
    CHECK(!posed());
}

// Which things need the marks in their shader. The places are worked out by hand.
NXTEST(marks_touch) {
    own::MarkBuffer marks;
    marks.clear();
    // Turned by 45 degrees round the height: it reaches 1.414 along x, but at x = z only 0.707.
    const auto put = [&](float x, float z) {
        own::MarkBox box;
        own::GroundMark row{};
        const float h = 1.41421356f, place[3] = {x, 0, z}, span[3][3] = {{h, 0, h}, {0, 2, 0}, {-h, 0, h}}, middle[2] = {};
        REQUIRE(box.set(row, place, span, middle));
        marks.surround(box);
        marks.add(row, {0, 0, 1, 1});
    };
    own::Bounds cube;
    std::fill_n(cube.extent, 3, 0.1f);
    const auto at = [&](float x, float y, float z, float size = 1) {
        const float world[12] = {size, 0, 0, x, 0, size, 0, y, 0, 0, size, z};
        return marks.touches(cube, world);
    };
    CHECK(!at(0, 0, 0));                 // no mark at all
    put(0, 0);
    CHECK(at(0, 0, 0));
    CHECK(at(1.45f, 0, 0));              // its corner: 1.35 to 1.55
    CHECK(!at(1.6f, 0, 0));
    CHECK(at(0.75f, 0, 0.75f));          // its side, 0.707 out: from 0.65
    CHECK(!at(0.9f, 0, 0.9f));           // inside the box around the mark, outside the mark
    CHECK(at(0.9f, 0, 0.9f, 3));         // the same thing three times as large
    CHECK(at(0, 1.05f, 0));
    CHECK(!at(0, 1.2f, 0));
    put(10, 0);
    CHECK(at(10, 0, 0));
    CHECK(!at(5, 0, 0));                 // between the two
    own::Bounds unknown;
    const float far_off[12] = {1, 0, 0, 1000, 0, 1, 0, 0, 0, 0, 1, 0};
    CHECK(marks.touches(unknown, far_off));
    CHECK(!marks.touches(cube, far_off));
    marks.compared = own::MarkBuffer::kMostCompared;
    CHECK(at(5, 0, 0));                  // enough looked at: better too much than a mark that is missing
    marks.clear();
    CHECK(!at(0, 0, 0));
}

// Two squares side by side under a mark that covers one of them.
NXTEST(marks_only_where_they_lie) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{255, 255, 255, 255}}, false);
    auto s = ground(one(1));
    auto& left = s.instances[0];
    left.world[0] = 2;
    s.instances.push_back(left);
    s.instances[1].world[3] = 0;
    s.draws[0].bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0.001f}};
    s.draws.push_back(s.draws[0]);
    s.draws[1].first_instance = 1;
    s.draws[1].geometry.uv2 = {};        // a batch of its own
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    r.effects->particles = fx;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.pictures = 1;
    kind->map[0] = 2;
    kind->mark.glow[1] = 1;
    kind->mark.glow_strength = 100 / own::light_scale(r.light);
    fx->kinds.push_back(kind);
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = p.size[1] = p.size[2] = 1;
    p.place[0] = -1;
    p.life = 1;
    fx->particles.push_back(p);
    std::vector<uint8_t> plain, narrow, wide;
    REQUIRE(r.draw(s, &plain, 1));
    fx->marks.emplace_back().count = 1;
    REQUIRE(r.draw(s, &narrow, 1));
    CHECK_EQ(r.own.stats().projected_marks, 1u);
    CHECK_EQ(r.own.stats().marked_batches, 1u);
    CHECK_EQ(r.own.stats().lamp_batches, 0u);         // nor do marks pay for what no lamp has here
    CHECK(narrow != plain);
    for (auto& d : s.draws) d.bounds = {};   // unknown: both are drawn with it
    REQUIRE(r.draw(s, &wide, 1));
    CHECK_EQ(r.own.stats().marked_batches, 2u);
    CHECK(narrow == wide);
    fx->particles[0].place[0] = 0;       // over the seam
    REQUIRE(r.draw(s, &wide, 1));
    for (auto& d : s.draws) d.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0.001f}};
    REQUIRE(r.draw(s, &narrow, 1));
    CHECK_EQ(r.own.stats().marked_batches, 2u);
    CHECK_EQ(r.own.stats().one_layer_batches, 2u);
    CHECK(narrow == wide);
    // The program for common materials has the marks too: here for a glow that a black picture takes away again.
    r.put(3, {{0, 0, 0, 0}}, false);
    s.materials[0].glow[0] = 1;
    s.materials[0].glow_mask = 3;
    REQUIRE(r.draw(s, &wide, 1));
    CHECK_EQ(r.own.stats().marked_batches, 2u);
    CHECK_EQ(r.own.stats().common_batches, 2u);
    CHECK(narrow == wide);
}

NXTEST(warm_mark_pipelines) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    auto s = ground(one(1));
    s.draws.resize(3, s.draws.front());
    s.draws[1].geometry.uv = {};
    s.draws[2].geometry.normal = {};
    std::vector<uint8_t> px;
    // Three layouts, for the active attachments and for the other set. Without threads that make them all come at once.
    for (uint32_t expected : {6u, 0u}) {
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(r.own.stats().mark_pipelines, expected);
        CHECK_EQ(r.own.stats().projected_marks, 0u);
    }
    s.surfaces.corners = {1, 0.05f, 1, 1};
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().mark_pipelines, 0u);
    s.surfaces.corners.strength = 0;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().mark_pipelines, 0u);
    // A new plain layout wakes up only its two variants.
    s.draws[2].geometry.uv = {};
    for (uint32_t expected : {2u, 0u}) {
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(r.own.stats().mark_pipelines, expected);
    }
}

std::atomic<bool> g_hold_marks{false};
VkResult hold_marks(const char* name) {
    while (g_hold_marks && std::strstr(name, "with marks")) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return VK_SUCCESS;
}

// What finds out where water is seen is not made yet, or cannot be: the scene is copied whole, and nothing waits for it.
NXTEST(water_before_it_is_marked) {
    static std::atomic<bool> held, broken;
    struct Hold {
        Hold() {
            held = true;
            broken = false;
            own::pipeline_result_for_test = [](const char* name) {
                if (std::strcmp(name, "where water is seen")) return VK_SUCCESS;
                while (held) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return broken ? VK_ERROR_UNKNOWN : VK_SUCCESS;
            };
        }
        ~Hold() {
            held = false;
            own::end_orders();
            own::pipeline_result_for_test = nullptr;
            own::seen_copy_test = {};
        }
    } const hold;
    own::ClearLook l;
    l.kind = own::ClearLook::Kind::BentWater;
    set(l.shallow, {0, 0, 1, 0});
    set(l.deep, {0, 0, 1, 0});
    l.shore[0] = 1000;
    l.specular = l.sky_mirror = 0;
    own::Scene s = ground(one(1));
    see_through(s, 0.5f, one(0), l);
    std::vector<uint8_t> px;
    for (const bool fails : {false, true}) {
        held = !fails;
        broken = fails;
        if (!fails) REQUIRE(own::start_orders(6));     // more than those that are held
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed});
        own::seen_copy_test = {.clear = true, .most = 2}; // what is not copied is magenta
        const auto until = [&](auto done) {
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
                if (r.draw(s, &px, 1)) {
                    if (done()) return true;
                } else if (!r.own.waits()) {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return false;
        };
        REQUIRE(until([] { return true; }));
        for (int i = 0; i < 6; ++i) REQUIRE(r.draw(s, &px, 1));
        CHECK(r.own.stats().behind == own::Stats::Behind::Unknown || (fails && r.own.stats().behind == own::Stats::Behind::Hidden));
        CHECK_EQ(r.own.stats().see_through, 1u);
        CHECK_EQ(seen(px, 32, 24), "r");
        if (fails || !r.dev->features().fragment_stores) continue;
        held = false;
        REQUIRE(until([&] { return r.own.stats().behind == own::Stats::Behind::Copied; }));
        CHECK_EQ(seen(px, 32, 24), "r");
        r.dev->wait_idle();
        own::end_orders();
    }
}

// The pipeline for the first mark on the ground is still being made: our picture stays up without the mark, and then the mark is there.
NXTEST(marks_come_later) {
    Rig r;
    struct Hold {
        Hold() { own::pipeline_result_for_test = hold_marks; g_hold_marks = true; }
        ~Hold() { g_hold_marks = false; own::end_orders(); own::pipeline_result_for_test = nullptr; }
    } const hold;
    REQUIRE(own::start_orders(2) && r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}}, false);
    auto s = scene(one(1));
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    std::vector<uint8_t> px, none;
    const auto until = [&](auto done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
            if (r.draw(s, &px, 1)) {
                if (done()) return true;
            } else if (!r.own.waits()) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    REQUIRE(until([] { return true; }));
    none = px;
    auto red = std::make_shared<own::ParticleKind>();
    red->map[0] = 2;
    red->look.pictures = 1;
    red->mark.glow[0] = 1;
    red->mark.glow_strength = 100 / own::light_scale(r.light);
    red->mark.slope = 0.5f;
    fx->kinds = {red};
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = p.size[1] = 2;
    p.size[2] = 1;
    p.place[2] = 0.5f;
    p.life = 1;
    fx->particles.push_back(p);
    auto& e = fx->marks.emplace_back();
    e.count = 1;
    for (auto& color : e.color) color[0] = color[1] = color[2] = 0;
    REQUIRE(until([] { return true; }));             // drawn, although that pipeline is held back
    CHECK_EQ(r.own.stats().projected_marks, 1u);
    CHECK(r.own.stats().without_marks);
    CHECK(close(at(px, 33, 24), at(none, 33, 24), 2));
    g_hold_marks = false;
    REQUIRE(until([&] { return at(px, 33, 24)[0] > at(none, 33, 24)[0] + 50; }));
    CHECK(!r.own.stats().without_marks);
}

// What comes over the finished picture fades before the water, not before the ground under it.
NXTEST(late_particles_fade_before_the_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{40, 40, 40, 255}});
    own::Scene s = ground(one(1));                         // the ground at 6 metres, the water at 1.5
    float* w = s.instances[0].world;
    w[0] = w[5] = 12;
    w[3] = w[7] = -6;
    w[11] = -4;
    own::ClearLook water;
    water.kind = own::ClearLook::Kind::Water;
    water.shore[0] = 10;
    water.specular = water.sky_mirror = 0;
    set(water.shallow, {0, 0, 1, 1});
    set(water.deep, {0, 0, 1, 1});
    own::Scene sea = s;
    see_through(sea, 0.5f, one(0), water);
    float* pool = sea.instances.back().world;
    pool[0] = pool[5] = 4;
    pool[3] = pool[7] = -2;
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    r.effects->particles = fx;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.soft = 1;
    fx->kinds.push_back(kind);
    auto& e = fx->emitters.emplace_back();
    e.count = 1;
    e.time = 5;
    e.pass = own::ParticlePass::Late;
    fx->sets.emplace_back();
    fx->particles.push_back({{0, 0, 0.75f}, 10, {}, 0, {1, 1, 1}, 1, {}, {}, own::kNoAxes});   // a quarter of a metre before the water
    std::vector<uint8_t> px[2][3];                         // without and with water: whole, a quarter of it, soft
    for (int wet = 0; wet < 2; ++wet)
        for (int how = 0; how < 3; ++how) {
            for (auto& c : e.color) c[0] = 0.5f, c[1] = c[2] = 0, c[3] = how == 1 ? 0.25f : 1;
            kind->look.flags = how == 2 ? own::ParticleLook::kSoft : 0;
            REQUIRE(r.draw(wet ? sea : s, &px[wet][how], 1));
            CHECK_EQ(r.own.stats().see_through, static_cast<uint32_t>(wet));
        }
    REQUIRE(!close(at(px[1][0], 32, 24), at(px[1][1], 32, 24), 16));
    CHECK(close(at(px[0][2], 32, 24), at(px[0][0], 32, 24), 2));
    CHECK(close(at(px[1][2], 32, 24), at(px[1][1], 32, 24), 3));
}

NXTEST(projected_marks) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0,0,0,255}});
    r.put(2, {{255,255,255,255}}, false);
    auto m = one(1);
    m.glow[2] = 1;
    auto s = scene(m);
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    // A single-colour input can light up more than one display channel.
    // Compare to the same glow on the wall, with a fixed exposure and no spread.
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    std::vector<uint8_t> px, baseline, red_wall, green_wall;
    REQUIRE(r.draw(s, &baseline, 1));
    m.glow[2] = 0;
    m.glow[0] = 1;
    REQUIRE(r.draw(scene(m), &red_wall, 1));
    m.glow[0] = 0;
    m.glow[1] = 1;
    REQUIRE(r.draw(scene(m), &green_wall, 1));
    REQUIRE(!close(at(red_wall, 48, 24), at(green_wall, 48, 24), 16));
    REQUIRE(!close(at(green_wall, 48, 24), at(baseline, 48, 24), 16));
    REQUIRE(!close(at(red_wall, 48, 24), at(baseline, 48, 24), 16));
    auto red = std::make_shared<own::ParticleKind>();
    red->map[0] = 2;
    red->look.pictures = 1;
    red->mark.glow[0] = 1;
    red->mark.glow_strength = 100 / own::light_scale(r.light);
    red->mark.slope = 0.5f;
    auto green = std::make_shared<own::ParticleKind>(*red);
    green->mark.glow[0] = 0;
    green->mark.glow[1] = 1;
    fx->kinds = {red, green};
    // The last of 33 boxes lies in the next mask word. It only covers part of its tile.
    for (uint32_t i = 0; i < 33; ++i) {
        own::Particle p{};
        p.axes = own::kNoAxes;
        p.size[0] = i == 32 ? 0.75f : 2;
        p.size[1] = 2;
        p.size[2] = 1;
        p.place[0] = i == 32 ? 0.5f : 0;
        p.place[2] = 0.5f;
        p.life = 1;
        fx->particles.push_back(p);
        auto& e = fx->marks.emplace_back();
        e.first = i;
        e.count = 1;
        e.kind = i == 32 ? 1 : 0;
        for (auto& color : e.color) color[0] = color[1] = color[2] = 0;
    }
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().projected_marks, 33u);   // first frame after an unmarked scene
    CHECK(close(at(px, 16, 24), at(red_wall, 16, 24), 2));
    CHECK(close(at(px, 33, 24), at(red_wall, 33, 24), 2));
    CHECK(close(at(px, 48, 24), at(green_wall, 48, 24), 2));
    for (auto& e : fx->marks) e.color[0][3] = 0;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().projected_marks, 0u);
    CHECK(px == baseline);
    for (auto& e : fx->marks) e.color[0][3] = 1;
    red->mark.bits = green->mark.bits = own::ParticleMark::kSlope;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(close(at(px, 48, 24), at(baseline, 48, 24), 2));   // wall faces +Z
    red->mark.bits = green->mark.bits = 0;
    green->look.alpha_input[0] = own::ParticleInput::OtherInverse;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(close(at(px, 48, 24), at(red_wall, 48, 24), 2));   // white texture, one minus red gives zero opacity
    green->look.alpha_input[0] = own::ParticleInput::Own;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(close(at(px, 48, 24), at(green_wall, 48, 24), 2));
    // The last in the list is on top, whatever the priority of its set is and however far away that is: marks do not change places when the camera turns.
    fx->sets.resize(2);
    fx->marks.back().set = 1;
    s.view_projection[14] = -0.1f;
    for (const uint8_t priority : {127, 128, 129})
        for (const float away : {-1.0f, 1.0f}) {
            fx->sets[1].priority = priority;
            fx->sets[1].place[2] = away;
            fx->sets[0].place[2] = -away;
            REQUIRE(r.draw(s, &px, 1));
            CHECK(close(at(px, 48, 24), at(green_wall, 48, 24), 2));
        }
    std::swap(fx->marks.front(), fx->marks.back());
    REQUIRE(r.draw(s, &px, 1));
    CHECK(close(at(px, 48, 24), at(red_wall, 48, 24), 2));
    std::swap(fx->marks.front(), fx->marks.back());
    s.view_projection[14] = 0;
    fx->sets.clear();
    s.materials[0].casts = own::Casts::Grass;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(close(at(px, 48, 24), at(baseline, 48, 24), 2));
    s.materials[0].casts = own::Casts::Nothing;
    fx->marks.clear();
    REQUIRE(r.draw(s, &px, own::kSlots + 1));
    CHECK(px == baseline);   // no old marks when the slot is reused
}

// The game's ring around a zone of defence glows with 2, which are 0.02 of its units of light. A white wall that the sun shines on straight gives
// back the sun's light divided by pi there, so it is as bright under a sun of 0.02 pi.
NXTEST(mark_as_bright_as_a_wall) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}});
    r.light = std::make_shared<own::Light>();
    for (auto* light : {r.light->sky_color, r.light->ground_color}) std::fill_n(light, 3, 0.0f);
    std::fill_n(r.light->sun_color, 3, 0.02f * 3.14159265f);
    std::copy_n(std::array<float, 3>{0, 0, 1}.begin(), 3, r.light->sun_direction);
    r.light->shadow_strength = 0;
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    r.effects->exposure.automatic = false;
    r.effects->exposure.fixed = 4;
    r.effects->bloom.strength = 0;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.pictures = 1;
    kind->map[0] = 2;
    std::fill_n(kind->mark.glow, 3, 1.0f);
    kind->mark.glow_strength = 2;
    fx->kinds.push_back(kind);
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = p.size[1] = p.size[2] = 8;
    p.life = 1;
    fx->particles.push_back(p);
    std::vector<uint8_t> wall, black, mark;
    REQUIRE(r.draw(ground(one(2)), &wall, 1));
    REQUIRE(r.draw(ground(one(1)), &black, 1));
    auto& e = fx->marks.emplace_back();
    e.count = 1;
    for (auto& c : e.color) c[0] = c[1] = c[2] = 0;
    REQUIRE(r.draw(ground(one(1)), &mark, 1));
    CHECK(gray(black) + 60 < gray(wall) && gray(wall) < 240);
    CHECK(std::abs(gray(mark) - gray(wall)) <= 6);
    if (std::abs(gray(mark) - gray(wall)) > 6) std::printf("      mark %d, wall %d, black %d\n", gray(mark), gray(wall), gray(black));
}

// A mark's colour is turned to the light's primaries twice in the game: by the mark, one channel after the other, and by the light with the rest of the
// surface. The game's orange of (1, 0.524, 0) is stored as (0.800, 0.537, 0.060), so it looks like a wall with that colour.
NXTEST(color_of_a_mark) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}});
    r.put(3, {{231, 193, 69, 255}});     // that colour as sRGB
    r.put(4, {{255, 191, 0, 255}});      // the orange as it is
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.pictures = 1;
    kind->map[0] = 2;
    fx->kinds.push_back(kind);
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = p.size[1] = p.size[2] = 8;
    p.life = 1;
    fx->particles.push_back(p);
    std::vector<uint8_t> wall, orange, mark;
    REQUIRE(r.draw(ground(one(3)), &wall, 1));
    REQUIRE(r.draw(ground(one(4)), &orange, 1));
    auto& e = fx->marks.emplace_back();
    e.count = 1;
    e.color[0][0] = 1;
    e.color[0][1] = 0.524f;
    e.color[0][2] = 0;
    REQUIRE(r.draw(ground(one(1)), &mark, 1));
    const auto a = at(mark, 32, 24), b = at(wall, 32, 24);
    CHECK(close(a, b, 3));
    CHECK(!close(b, at(orange, 32, 24), 8));     // turned once it would be this
    if (!close(a, b, 3)) std::printf("      mark %d %d %d, wall %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2]);
    // Surfaces store 1 at most, so a mark with more reflects no more than a white wall.
    e.color[0][0] = e.color[0][1] = e.color[0][2] = 3;
    REQUIRE(r.draw(ground(one(1)), &mark, 1));
    REQUIRE(r.draw(ground(one(2)), &wall, 1));
    CHECK(close(at(mark, 32, 24), at(wall, 32, 24), 3));
}

NXTEST(projected_normal) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{180, 180, 180, 255}});
    r.put(2, {{0, 0, 0, 255}}, false);
    const float signed_normal[] = {0.8f, 0};
    Image bump;
    REQUIRE(r.upload(1, 1, VK_FORMAT_R32G32_SFLOAT, signed_normal, sizeof signed_normal, &bump));
    r.images.push_back(bump);
    g_pictures[3] = {bump.view, r.sampler, r.images.size()};
    auto s = ground(one(1));
    r.light = std::make_shared<own::Light>();
    for (auto* light : {r.light->sky_color, r.light->ground_color}) std::fill_n(light, 3, 0.0f);
    std::fill_n(r.light->sun_color, 3, 1.0f);
    std::copy_n(std::array<float, 3>{0.8f, 0, 0.6f}.begin(), 3, r.light->sun_direction);
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    // The eye gets used to a new brightness as real time passes, so pictures taken a moment apart would differ.
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.pictures = 3;
    kind->map[0] = 2;
    kind->map[1] = 3;
    kind->mark.bits = own::ParticleMark::kNormalMap | own::ParticleMark::kColorStays;
    kind->mark.normal = 1;
    fx->kinds.push_back(kind);
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = p.size[1] = p.size[2] = 4;
    p.life = 1;
    fx->particles.push_back(p);
    std::vector<uint8_t> flat, toward, away;
    REQUIRE(r.draw(s, &flat, 1));
    fx->marks.emplace_back().count = 1;
    // The +Z wall keeps its grey base beneath the black mark. Its normal
    // turns toward the light in +X, then away when the texture is flipped.
    REQUIRE(r.draw(s, &toward, 1));
    fx->marks.front().axes[0] = -1;
    REQUIRE(r.draw(s, &away, 1));
    CHECK(gray(toward, 32) > gray(flat, 32) + 4);
    CHECK(gray(away, 32) + 4 < gray(flat, 32));
    CHECK(gray(toward, 32) < 250);

    // Two boxes from one emitter overlap. The older, nearer particle points
    // away from the sun. The newer, farther one points toward it.
    fx->particles.front().born = -0.25f;
    fx->axes.push_back(fx->marks.front().axes);
    fx->axes.front()[0] = 1;
    p.axes = 0;
    p.place[2] = -0.25f;
    fx->particles.push_back(p);
    fx->marks.front().count = 2;
    const auto check = [&](const char* name, own::ParticleOrder order, bool writes_depth, const std::vector<uint8_t>& last) {
        kind->order = order;
        kind->writes_depth = writes_depth;
        std::vector<uint8_t> both;
        REQUIRE(r.draw(s, &both, 1));
        CHECK_EQ(r.own.stats().projected_marks, 2u);
        const bool right = close(at(both, 32, 24), at(last, 32, 24), 1);
        CHECK(right);
        if (!right) std::printf("      %s: both %d, last %d (toward %d, away %d, flat %d)\n", name, gray(both), gray(last), gray(toward), gray(away), gray(flat));
    };
    check("newest first", own::ParticleOrder::NewestFirst, false, away);
    check("oldest first", own::ParticleOrder::OldestFirst, false, toward);
    check("farthest first", own::ParticleOrder::FarthestFirst, false, away);
    check("nearest first, writes depth", own::ParticleOrder::FarthestFirst, true, toward);
}

// Look straight down on a floor. The box straddles the silhouette of a person
// and the floor edge. Only the floor has a material the mark can change.
NXTEST(projected_floor) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0, 0, 0, 255}});
    r.put(2, {{255, 255, 255, 255}}, false);
    auto s = scene(one(1));
    const float projection[16] = {1, 0, 0, 0, 0, 0, 4.0f / 3, 0, 0, 0, 0, 0.1f, 0, -1, 0, 16};
    std::copy_n(projection, 16, s.view_projection);
    const float floor[12] = {24, 0, 0, -16, 0, 0, -1, 0, 0, 24, 0, -12};
    std::copy_n(floor, 12, s.instances[0].world);
    auto& people = r.people = std::make_shared<own::Characters>();
    people->materials.push_back(one(1));
    people->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    const float body[12] = {4, 0, 0, -2, 0, 0, -1, 1, 0, 4, 0, -2};
    auto& bone = people->bones.emplace_back();
    std::memcpy(bone.row, body, sizeof body);
    auto& mesh = people->meshes.emplace_back();
    mesh.pose = {0, 1, 0, 0};
    mesh.skin.geometry = s.draws.front().geometry;
    mesh.material_index = 0;
    auto fx = std::make_shared<own::Particles>();
    r.effects = std::make_shared<own::Effects>();
    r.effects->particles = fx;
    auto kind = std::make_shared<own::ParticleKind>();
    kind->look.pictures = 1;
    kind->map[0] = 2;
    kind->mark.glow[1] = 1;
    kind->mark.glow_strength = 100 / own::light_scale(r.light);
    fx->kinds.push_back(kind);
    own::Particle p{};
    p.axes = own::kNoAxes;
    p.size[0] = 24;
    p.size[1] = 4;
    p.size[2] = 8;
    p.life = 1;
    fx->particles.push_back(p);
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    std::vector<uint8_t> before, marked, glowing;
    REQUIRE(r.draw(s, &before, 1));
    s.materials[0].glow[1] = 1;
    REQUIRE(r.draw(s, &glowing, 1));
    s.materials[0].glow[1] = 0;
    REQUIRE(!close(at(glowing, 47, 24), at(before, 47, 24), 16));
    auto& e = fx->marks.emplace_back();
    e.count = 1;
    for (auto& c : e.color) c[0] = c[1] = c[2] = 0;
    REQUIRE(r.draw(s, &marked, 1));
    CHECK(close(at(marked, 47, 24), at(glowing, 47, 24), 2));
    CHECK(close(at(marked, 48, 24), at(before, 48, 24), 1)); // the floor ends at the ledge
    CHECK(close(at(marked, 32, 24), at(before, 32, 24), 1)); // the person stands inside the box
    CHECK(close(at(marked, 8, 24), at(glowing, 8, 24), 2));
    CHECK(close(at(marked, 7, 24), at(before, 7, 24), 1));   // outside the box
    fx->particles.front().place[1] = 30;
    REQUIRE(r.draw(s, &marked, 1));
    CHECK_EQ(r.own.stats().projected_marks, 0u);
    CHECK(marked == before);
}

namespace {
// The solid things of a view in one step and in two ([gfx] own_world_depth_first).
struct DepthFirst {
    explicit DepthFirst(bool on) { config_set("gfx", "own_world_depth_first", on ? "true" : "false"); }
    ~DepthFirst() { config_set("gfx", "own_world_depth_first", "true"); }
};
struct Case {
    std::string name;
    own::Scene scene;
    std::function<void(Rig&)> with = {};      // what else is there while it is drawn
    bool top_first = false;
};

// A blue square behind everything, one more thing between them that the first one cuts through, and the thing itself: its depth is another one at each point.
Case among_others(const char* name, own::Scene s) {
    float* w = s.instances[0].world;
    w[8] += 0.21f;
    w[9] += 0.13f;
    for (const float z : {0.125f, 0.59f}) {
        own::Instance o = scene(one(90)).instances[0];
        o.world[11] = z;
        o.world[8] = z > 0.5f ? -0.17f : 0;
        o.material_index = static_cast<uint32_t>(s.materials.size());
        s.materials.push_back(one(z > 0.5f ? 91 : 90));
        s.draws.push_back({scene(one(90)).draws[0].geometry, static_cast<uint32_t>(s.instances.size()), 1});
        s.instances.push_back(o);
    }
    return {name, std::move(s)};
}

// Draws all of them both ways: every pixel is the same, and the first thing is there. moves: in the wind, so steps of two moments do not fit together.
void both_ways(const std::vector<Case>& cases, const std::function<void(Rig&)>& pictures, bool moves = false) {
    std::vector<std::vector<uint8_t>> once;
    for (const bool twice : {false, true}) {
        const DepthFirst way(twice);
        Rig r;
        REQUIRE(r.make());
        r.light = std::make_shared<own::Light>();
        std::copy_n(std::array<float, 3>{0.3f, 0.4f, 0.866f}.begin(), 3, r.light->sun_direction);
        r.put(90, {kBlue});
        r.put(91, {kRed, kGreen, kRed, kGreen});
        pictures(r);
        for (size_t i = 0; i < cases.size(); ++i) {
            std::vector<uint8_t> px, other;
            r.effects = nullptr;
            r.smoothing = {};
            if (cases[i].with) cases[i].with(r);
            const int frames = cases[i].with ? 12 : 6;       // with smoothing: from the first picture on
            if (r.smoothing.upscaler != render_status::Backend::Unknown) r.own.discard();
            REQUIRE(r.draw(cases[i].scene, &px, frames, cases[i].top_first));
            CHECK_EQ(r.own.stats().dropped, 0u);
            if (r.effects && r.effects->particles) CHECK_EQ(r.own.stats().projected_marks, 1u);
            const auto differ = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                size_t n = 0;
                for (size_t k = 0; k < a.size(); k += 4) n += !std::equal(&a[k], &a[k] + 4, &b[k]);
                return n;
            };
            own::Scene without = cases[i].scene;
            without.draws.erase(without.draws.begin());
            REQUIRE(r.draw(without, &other, frames, cases[i].top_first));   // in both ways, so that each has the same pictures before it
            if (!twice) {
                if (differ(px, other) <= 200) std::printf("      %s: only %zu pixels of it are seen\n", cases[i].name.c_str(), differ(px, other));
                CHECK(differ(px, other) > 200);
                once.push_back(std::move(px));
                continue;
            }
            const size_t n = differ(once[i], px);
            if (n) std::printf("      %s: %zu pixels are not the same\n", cases[i].name.c_str(), n);
            CHECK_EQ(n, size_t{0});
            if (!moves) continue;
            own::world_steps_differ_for_test = true;
            const bool drawn = r.draw(cases[i].scene, &other);
            own::world_steps_differ_for_test = false;
            REQUIRE(drawn);
            if (differ(px, other) < 100) std::printf("      %s: steps of two moments change %zu pixels\n", cases[i].name.c_str(), differ(px, other));
            CHECK(differ(px, other) >= 100);
        }
    }
}
}  // namespace

// Which of the two steps a thing is in changes nothing where it is seen, however it gets its place.
NXTEST(depth_first_in_the_wind) {
    std::vector<Case> cases;
    const auto add = [&](const char* name, own::Sway sway, std::initializer_list<std::pair<int, float>> extra, bool holes = false) {
        own::Material m = one(1);
        m.sway = sway;
        m.cut_out = holes;
        for (const auto& [i, v] : extra) m.extra[i] = v;
        own::Scene s = scene(m);
        s.instances[0].world[0] = 1;
        s.wind[0] = 0.8f;
        s.wind[2] = 0.6f;
        s.wind[3] = 1;
        s.time = 0.7f;
        cases.push_back(among_others(name, std::move(s)));
    };
    add("cloth", own::Sway::Cloth, {{0, 1}, {1, 1}, {2, 1}});
    add("leaves", own::Sway::Leaf, {{3, 10}, {7, 1}});
    add("grass", own::Sway::Grass, {{0, 1}, {1, 1}, {2, 1}, {3, 5}, {4, 10}, {5, 1}, {12, 1}});
    add("grass with holes", own::Sway::Grass, {{0, 1}, {1, 1}, {2, 1}, {3, 5}, {4, 10}, {5, 1}, {12, 1}}, true);
    both_ways(cases, [](Rig& r) { r.put(1, {{255, 255, 255, 255}}); }, true);
}

NXTEST(depth_first_moved_by_pictures) {
    std::vector<Case> cases;
    for (const own::Sway sway : {own::Sway::Soft, own::Sway::Pieces, own::Sway::Melted}) {
        own::Material m = Moved::material(sway);
        if (sway == own::Sway::Soft) m.layers[1].color = 6;
        if (sway == own::Sway::Pieces) m.layers[1].color = 7, m.layers[2].color = 8;
        if (sway == own::Sway::Melted) m.layers[1].normal = 5;
        else m.extra[0] = 0.3f;                              // between two moments
        own::Scene s = scene(m);
        Moved::give(s.draws[0].geometry);
        cases.push_back(among_others(sway == own::Sway::Soft ? "soft" : sway == own::Sway::Pieces ? "pieces" : "melted", std::move(s)));
    }
    both_ways(cases, [](Rig& r) {
        r.put(1, {{255, 255, 255, 255}});
        r.put_numbers(2, {{100, 3, 97, 0}, {0, 7, 100, 0}, {93, 0, 0, 0}, {0, 0, 5, 0}});
        r.put_numbers(3, {{0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}, {0, 0.7f, 0.7f, 0}});
        r.put_numbers(6, Moved::rows({0, 0, 0, 0}, {50, 7, 25, 0}));
        r.put_numbers(7, Moved::rows({50, 0, 50, 0.76f}, {55, 3, 47, 0.76f}));
        r.put_numbers(8, Moved::rows({0, 0, 0, 0}, {0, 0, 0, 0}));
        for (Vertex& v : static_cast<Mesh*>(g_mesh.mapped)->v) v.pivot[0] = 0x2fce39a8, v.pivot[1] = 0x40000000;
        r.dev->flush_buffer(g_mesh);
        r.put_numbers(5, {{0.75f, 31.875f, 0, 0}, {0.5f, 31.875f, 0, 0}, {0.25f, 31.875f, 0, 0}, {0, 31.875f, 0, 0}});
    });
}

NXTEST(depth_first_sides) {
    std::vector<Case> cases;
    for (const bool two_sided : {false, true})
        for (const bool mirrored : {false, true})
            for (const bool back : {false, true}) {
                if (back && !two_sided) continue;            // nothing of it is seen
                own::Material m = one(1);
                m.two_sided = two_sided;
                own::Scene s = scene(m);
                float* w = s.instances[0].world;
                if (mirrored) std::swap(w[0], w[1]), std::swap(w[4], w[5]);
                if (back) {
                    for (int i = 4; i < 7; ++i) w[i] = -w[i];
                    w[7] = 1;
                }
                cases.push_back(among_others((std::string(two_sided ? "two sides" : "one side") + (mirrored ? ", mirrored" : "") + (back ? ", from behind" : "")).c_str(), std::move(s)));
            }
    both_ways(cases, [](Rig& r) { r.put(1, {{255, 255, 255, 255}}); });
}

// What most scenes have besides: the images for shadows of corners, a mark on the thing, a strip, the first row at the top, a jittered smaller picture that is put
// together from several, and a card of grass that turns to the camera.
NXTEST(depth_first_in_a_whole_scene) {
    std::vector<Case> cases;
    const auto corners = [](own::Scene s) {
        s.surfaces.corners = {1, 0.05f, 1, 1};
        return s;
    };
    const auto mark = [](Rig& r) {
        auto fx = std::make_shared<own::Particles>();
        auto red = std::make_shared<own::ParticleKind>();
        red->map[0] = 2;
        red->look.pictures = 1;
        red->mark.glow[0] = 1;
        red->mark.glow_strength = 100;
        red->mark.slope = 0.1f;
        fx->kinds = {red};
        own::Particle p{};
        p.axes = own::kNoAxes;
        p.size[0] = 0.8f;
        p.size[1] = p.size[2] = 2;
        p.place[2] = 0.5f;
        p.life = 1;
        fx->particles.push_back(p);
        fx->marks.emplace_back().count = 1;
        r.effects = std::make_shared<own::Effects>();
        r.effects->particles = fx;
        r.effects->exposure.automatic = false;
        r.effects->bloom.strength = 0;
    };
    const auto jitter = [](Rig& r) { r.smoothing = {render_status::Backend::Taau, {51, 39}}; };
    const own::Scene plain = scene(one(1));
    cases.push_back(among_others("corners", corners(plain)));
    cases.push_back(among_others("a mark", plain));
    cases.back().with = mark;
    cases.push_back(among_others("corners and a mark", corners(plain)));
    cases.back().with = mark;
    own::Scene strip = plain;
    strip.draws[0].geometry.strip = true;
    strip.materials[0].two_sided = true;
    cases.push_back(among_others("a strip", corners(strip)));
    cases.push_back(among_others("the first row at the top", corners(plain)));
    cases.back().top_first = true;
    cases.push_back(among_others("jitter", corners(plain)));
    cases.back().with = jitter;
    own::Scene card = plain;
    card.materials[0].sway = own::Sway::Grass;
    for (const auto& [i, v] : {std::pair{0, 1.0f}, {1, 1.0f}, {2, 1.0f}, {3, 5.0f}, {4, 10.0f}, {5, 1.0f}, {13, 1.0f}, {12, 1.0f}}) card.materials[0].extra[i] = v;
    card.wind[0] = 0.8f;
    card.wind[2] = 0.6f;
    card.wind[3] = 1;
    card.time = 0.7f;
    cases.push_back(among_others("a card", corners(card)));
    both_ways(cases, [](Rig& r) {
        r.put(1, {{255, 255, 255, 255}});
        r.put(2, {{255, 255, 255, 255}}, false);
    });
}

// The dots of a thing that changes its level of detail, and of one in the camera's way.
NXTEST(depth_first_dots) {
    std::vector<Case> cases;
    for (const float left : {1.0f, 0.6f}) {
        own::Scene s = scene(one(1));
        s.instances[0].world[8] = 0.21f;                     // as among_others tilts the first one
        s.instances[0].world[9] = 0.13f;
        own::Instance after = s.instances[0];
        s.instances[0].world[8] = s.instances[0].world[9] = 0;
        after.material_index = 1;
        s.materials.push_back(one(2));
        s.instances.push_back(after);
        s.draws.push_back({s.draws[0].geometry, 1, 1});
        s.draws[0].dots = own::dots(left, false);
        s.draws[1].dots = own::dots(left, true);
        cases.push_back(among_others(left < 1 ? "between two levels" : "one level", std::move(s)));
    }
    own::Scene s = scene(one(1));
    s.materials[0].whole = 0.5f;
    cases.push_back(among_others("in the camera's way", s));
    s.materials[0].whole = 1;
    s.materials[0].fades_near = 0.5f;
    s.near_fade[0] = 200;
    s.near_fade[1] = 100;
    cases.push_back(among_others("near the camera", s));
    both_ways(cases, [](Rig& r) { r.put(1, {{255, 255, 255, 255}}); r.put(2, {kGreen}); });
}

// Of two things in the same place the last one is seen, with holes or without, in one step and in two. One whose holes show a solid one hides none of it.
NXTEST(depth_first_same_place) {
    for (const bool twice : {false, true}) {
        const DepthFirst way(twice);
        Rig r;
        REQUIRE(r.make());
        r.put(1, {kRed});
        r.put(2, {kGreen});
        r.put(3, {kNothing, kBlue});
        own::Scene s = scene(one(1));
        s.materials.push_back(one(2));
        own::Instance o = s.instances[0];
        o.material_index = 1;
        s.instances.push_back(o);
        s.draws.push_back({s.draws[0].geometry, 1, 1});
        std::vector<uint8_t> px;
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(seen(px, 32, 24), "g");
        CHECK_EQ(r.own.stats().draws, 1u);                   // of the same shape: one command draws both
        s.materials[1] = one(3);
        s.materials[1].cut_out = true;
        REQUIRE(r.draw(s, &px));
        CHECK_EQ(seen(px, 10, 24), "r");
        CHECK_EQ(seen(px, 54, 24), "b");
        CHECK_EQ(r.own.stats().draws, 2u);
    }
}

NXTEST(water_bounds) {
    CHECK_EQ(own::water_dimension(3840, 2), 2880u);
    CHECK_EQ(own::water_dimension(2160, 2), 1620u);
    const float clip[16] = {1,0,0,0, 0,1,0,0, 0,0,0,0.1f, 0,0,-1,0};
    float instance[12] = {1,0,0,5, 0,1,0,0, 0,0,1,-2};
    own::Bounds box;
    const auto seen = [&](float right = 1) { return own::water_in_view(box, instance, clip, right); };
    CHECK(seen());        // unknown
    std::fill_n(box.extent, 3, 0.25f);
    CHECK(!seen());
    instance[3] = 1;
    CHECK(seen());
    CHECK(!seen(0));      // only in the right half
    instance[1] = -4;
    CHECK(seen(0));       // reaches across the split
    box.center[1] = -2;
    CHECK(!seen());
    box.center[1] = 0;
    instance[11] = 2;
    CHECK(!seen());       // behind the eye
    instance[11] = 0;
    CHECK(seen());
    instance[7] = -6;
    CHECK(!seen());
}

// Through a horizontal sheet of water in front of a glowing wall. In the lower half
// the ray reaches the wall above the waterline. Without a hit only the cube is left.
NXTEST(reflected_water) {
    Rig r;
    REQUIRE(r.make());
    r.put(1, {{0,0,0,255}});
    auto m = one(1);
    m.glow[0] = 3;
    auto s = ground(m);
    own::ClearLook look;
    look.kind = own::ClearLook::Kind::Water;
    set(look.deep, {0,0,0,1});
    set(look.shallow, {0,0,0,1});
    look.shore[0] = 10;
    look.specular = 2.5f;      // one at normal incidence
    see_through(s, 0, one(0), look);
    const float plane[12] = {4,0,0,-2, 0,0,1,-0.5f, 0,-1.8f,0,1.8f};
    std::copy_n(plane, 12, s.instances[1].world);
    s.view_id = 1;
    s.water_draws = s.clear_draws;
    auto& water = s.surfaces.reflection;
    water.length = 5;
    water.refine = 8;
    water.advanced = true;
    water.power = 2;
    water.intensity = 1;
    water.bias = 0.03f;
    water.history = 0.3f;
    water.speed = 0.002f;
    water.resolution = 2;
    std::vector<uint8_t> base, first, held, reset, fresh;
    for (bool top : {false, true}) {
        s.clear_looks[0].kind = top ? own::ClearLook::Kind::BentWater : own::ClearLook::Kind::Water;
        water.trace = 0;
        s.materials[0].glow[0] = 3;
        REQUIRE(r.draw(s, &base, 1, top));
        CHECK_EQ(r.own.stats().water_rays, 0u);
        water.trace = 32;
        REQUIRE(r.draw(s, &first, 1, top));
        CHECK_EQ(r.own.stats().water_rays, 1u);
        CHECK(!r.own.stats().water_history);
        const auto y = top ? 36 : 11;
        CHECK(gray(first, 32, y) > gray(base, 32, y) + 12);
        CHECK(close(at(first, 32, 47-y), at(base, 32, 47-y), 1));
        s.materials[0].glow[0] = 0;
        REQUIRE(r.draw(s, &held, 1, top));
        CHECK(r.own.stats().water_history);
        // The preceding wall is still bright in both the forward capture and the old mirror.
        CHECK(close(at(held, 32, y), at(first, 32, y), 2));
        s.cut = true;
        REQUIRE(r.draw(s, &reset, 1, top));
        CHECK(!r.own.stats().water_history);
        CHECK(gray(held, 32, y) > gray(reset, 32, y) + 12);
        s.cut = false;
        REQUIRE(r.draw(s, &fresh, 1, top));
        CHECK(r.own.stats().water_history);
        CHECK(close(at(fresh, 32, y), at(reset, 32, y), 1));
        ++s.view_id;
        REQUIRE(r.draw(s, &fresh, 1, top));
        CHECK(!r.own.stats().water_history);
    }
    REQUIRE(r.draw(s, &fresh, 2));
    CHECK(r.own.stats().water_history);
    r.extent = {63, 47};
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK(!r.own.stats().water_history);
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK(r.own.stats().water_history);
    // A second resize loses the old camera again.
    r.extent = {62, 46};
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK(!r.own.stats().water_history);
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK(r.own.stats().water_history);
    // A visible list alone cannot start the pass. The water must intersect the camera volume.
    auto& bounds = s.water_draws[0].bounds;
    std::fill_n(bounds.extent, 3, 1.0f);
    s.instances[1].world[3] = 80;
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK_EQ(r.own.stats().water_rays, 0u);
    s.instances[1].world[3] = -2;
    REQUIRE(r.draw(s, &fresh, 1));
    CHECK_EQ(r.own.stats().water_rays, 1u);
    CHECK(!r.own.stats().water_history);
}

// A red wall next to a green wall, two metres from the eye. The water at row 11
// is about one metre away, so it remains clear even when both walls disappear into fog.
own::Scene shore(Rig& r) {
    r.put(1, {{0,0,0,255}});
    auto red = one(1);
    red.glow[0] = 2;
    auto s = ground(red);
    s.instances[0].world[0] = 2;
    auto green = red;
    green.glow[0] = 0;
    green.glow[1] = 2;
    s.materials.push_back(green);
    auto right = s.instances[0];
    right.world[3] = 0;
    right.material_index = 1;
    s.instances.push_back(right);
    s.draws.push_back({s.draws[0].geometry, 1, 1});
    own::ClearLook lake;
    lake.kind = own::ClearLook::Kind::BentWater;
    lake.shore[0] = 10;
    lake.specular = 2.5f;
    see_through(s, 0, one(0), lake);
    const float plane[12] = {4,0,0,-2, 0,0,1,-0.5f, 0,-1.8f,0,1.8f};
    std::copy_n(plane, 12, s.instances[2].world);
    s.view_id = 1;
    s.water_draws = s.clear_draws;
    auto& w = s.surfaces.reflection;
    w.length = 5;
    w.refine = 8;
    w.advanced = true;
    w.power = 2;
    w.intensity = 1;
    w.bias = 0.03f;
    w.history = 0.3f;
    w.speed = 0.002f;
    w.resolution = 1;
    w.trace = 32;
    // Only the bank emits light. Sky and glint would colour the samples used to test the hits.
    r.light = std::make_shared<own::Light>();
    for (auto* c : {r.light->sun_color, r.light->sky_color, r.light->ground_color}) std::fill_n(c, 3, 0.0f);
    r.effects = std::make_shared<own::Effects>();
    r.effects->bloom.strength = 0;
    r.effects->exposure.automatic = false;
    r.effects->tone.wide = false;
    return s;
}

NXTEST(water_hit_and_visibility) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    const auto lake = s.clear_looks[0];
    std::vector<uint8_t> clear, moved, px;
    REQUIRE(r.draw(s, &clear, 1));
    CHECK_EQ(seen(clear, 24, 11), "r");
    CHECK_EQ(seen(clear, 40, 11), "g");
    CHECK_EQ(seen(clear, 2, 11), "r");
    CHECK(gray(clear, 24, 11) > gray(clear, 2, 11));    // longer path towards the edge
    CHECK_EQ(seen(clear, 28, 11), "r");
    s.view_projection[3] = -0.5f;                       // the seam moves eight pixels left
    REQUIRE(r.draw(s, &moved, 1));
    CHECK(r.own.stats().water_history);
    CHECK_EQ(seen(moved, 28, 11), "g");
    CHECK_EQ(seen(moved, 18, 11), "r");
    s.view_projection[3] = 0;
    s.cut = true;
    r.effects->fog.start = 1.4f;
    r.effects->fog.end = 1.8f;
    r.effects->fog.ramp.assign(2, {0,0,5000});
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 24, 11), "b");
    CHECK_EQ(seen(px, 40, 11), "b");
    r.effects->fog = {};
    see_through(s, 0, one(0), lake);
    const float lower[12] = {4,0,0,-2, 0,0,1,-0.9f, 0,-1.5f,0,1.8f};
    std::copy_n(lower, 12, s.instances[3].world);
    s.water_draws = s.clear_draws;
    // Large boxes can sort either way. Their bounds contain the same two sheets in both tests.
    for (auto& draw : s.clear_draws) std::fill_n(draw.bounds.extent, 3, 2.0f);
    s.clear_draws[0].bounds.center[1] = 0.5f;
    for (float middle : {0.0f, 1.0f}) {
        s.clear_draws[1].bounds.center[1] = middle;
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(r.own.stats().water_rays, 2u);
        CHECK(px == clear);
    }
    // Below the wall, drawn last, it must not erase a nearer reflection either.
    s.instances[3].world[11] = -0.25f;
    s.instances[3].world[7] = -1.2f;
    s.clear_draws[1].bounds.center[1] = -1.0f;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().water_rays, 2u);
    CHECK(px == clear);
    s.cut = false;
    r.smoothing = {render_status::Backend::Taau, {51, 39}};
    REQUIRE(r.draw(s, &px, 5));
    CHECK(r.own.stats().smoothed && r.own.stats().water_history);
    CHECK_EQ(seen(px, 24, 11), "r");
    CHECK_EQ(seen(px, 40, 11), "g");
}

// The same shore, for what only the edge of a picture, of a reflection or of a sheet shows.
NXTEST(water_reflection_edges) {
    Rig r;
    REQUIRE(r.make());
    const own::Scene plain = shore(r);
    std::vector<uint8_t> clear, px, other;
    const auto alone = [&](own::Scene& s, std::vector<uint8_t>* to, bool top = false) {   // without what an earlier picture left
        s.cut = true;
        const bool ok = r.draw(s, to, 1, top);
        s.cut = false;
        return ok && !r.own.stats().water_history;
    };

    // No reflection layer, no rays. Ordinary water remains visible.
    own::Scene s = plain;
    s.water_draws.clear();
    REQUIRE(alone(s, &px));
    CHECK_EQ(r.own.stats().water_rays, 0u);
    CHECK_EQ(r.own.stats().see_through, 1u);
    s = plain;
    REQUIRE(alone(s, &clear));
    CHECK_EQ(r.own.stats().water_rays, 1u);
    CHECK(px != clear);

    // A nearer sheet that has faded out hides nothing of the lake's reflection, whether it goes by the camera or is gone altogether.
    s.near_fade[0] = 100;
    s.near_fade[1] = 50;
    see_through(s, 0, one(0), plain.clear_looks[0]);
    const float upper[12] = {4,0,0,-2, 0,0,1,-0.3f, 0,-1.8f,0,1.8f};
    s.water_draws = s.clear_draws;
    std::copy_n(upper, 12, s.instances[3].world);
    REQUIRE(alone(s, &px));
    CHECK_EQ(r.own.stats().water_rays, 2u);
    CHECK(px != clear);
    s.clear_looks[1].fades_near = 1;
    REQUIRE(alone(s, &px));
    CHECK_EQ(r.own.stats().water_rays, 2u);
    CHECK(px == clear);
    s.clear_looks[1].fades_near = 0;
    s.clear_looks[1].whole = 0;
    REQUIRE(alone(s, &px));
    CHECK_EQ(r.own.stats().water_rays, 1u);
    CHECK(px == clear);

    // A sheet just behind the wall, beside the lake on the screen. Its rays would touch the wall from behind, and rough water would show them.
    s = plain;
    s.surfaces.reflection.bias = 0.5f;
    s.clear_looks[0].smoothness = 0;
    REQUIRE(alone(s, &other));
    see_through(s, 0, one(0), s.clear_looks[0]);
    const float hidden[12] = {4,0,0,-2, 0,0.15f,0.70710678f,-0.45f, 0,-0.15f,0.70710678f,-0.05f};
    s.water_draws = s.clear_draws;
    std::copy_n(hidden, 12, s.instances[3].world);
    REQUIRE(alone(s, &px));
    CHECK_EQ(r.own.stats().water_rays, 2u);
    CHECK(px == other);

    // The left half of a split picture shows the same as the whole one, with a history and without. The seam of the walls is in it.
    s = plain;
    s.view_projection[3] = -0.5f;
    REQUIRE(alone(s, &other));
    r.game = r.blank.view;
    REQUIRE(alone(s, &px));
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(seen(px, 18, 11), "r");
        CHECK_EQ(seen(px, 28, 11), "g");
        for (uint32_t x : {6u, 12u, 18u, 28u}) CHECK(close(at(px, x, 11), at(other, x, 11), 2));
        if (!i) REQUIRE(r.draw(s, &px, 1));
    }
    CHECK(r.own.stats().water_history);
    r.game = VK_NULL_HANDLE;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(!r.own.stats().water_history);

    // Both mirrors of this flat, completely reflective sheet see the same bank. If
    // only the wave mirror used the hit, adding the flat mirror would halve its light.
    s = plain;
    s.materials[0].glow[0] = 0.5f;
    REQUIRE(alone(s, &other));
    s.clear_looks[0].sheen = true;
    REQUIRE(alone(s, &px));
    CHECK(gray(other, 24, 11) > 30);
    CHECK(close(at(px, 24, 11), at(other, 24, 11), 2));

    // It fades at the picture's edge. With a narrower view the same place on the lake, and the same place on the wall, come to the edge.
    s = plain;
    s.materials[0].glow[0] = 0.5f;
    s.materials[1] = s.materials[0];
    s.surfaces.reflection.resolution = 3;
    REQUIRE(alone(s, &other));
    // With full-size rays the horizontal distances from the centre at pixel centres
    // are 31.5 and 17.5 at the edge, and 22.5 and 12.5 inside.
    s.view_projection[0] = 1.8f;
    REQUIRE(alone(s, &px));
    CHECK(std::abs(gray(px, 54, 11) - gray(other, 44, 11)) <= 1);
    CHECK(gray(px, 63, 11) + 2 <= gray(other, 49, 11));

    // The half-size mirror samples the waves one level softer. Only the coarser levels lean to the side.
    s = plain;
    const Rgba calm = {128, 128, 0, 0}, steep = {230, 128, 0, 0};
    r.put(6, {calm}, false);
    s.clear_looks[0].waves = 6;
    s.surfaces.reflection.resolution = 3;
    REQUIRE(alone(s, &other));
    r.put_levels(7, 64, {calm, calm, calm, steep, steep, steep, steep});
    s.clear_looks[0].waves = 7;
    std::fill_n(s.clear_looks[0].repeat[0], 2, 1.125f);
    REQUIRE(alone(s, &px));
    CHECK(close(at(px, 24, 11), at(other, 24, 11), 4));
    CHECK(close(at(px, 40, 11), at(other, 40, 11), 4));
    s.surfaces.reflection.resolution = 1;
    s.clear_looks[0].waves = 6;
    REQUIRE(alone(s, &other));
    s.clear_looks[0].waves = 7;
    REQUIRE(alone(s, &px));
    CHECK(!close(at(px, 24, 11), at(other, 24, 11), 12));

    // The reflection size is truncated on each axis. History cannot cross a change in resolution.
    s = plain;
    r.extent = {65, 49};
    for (uint32_t i = 0; i < 4; ++i) {
        s.surfaces.reflection.resolution = i;
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(r.own.stats().water_size.width, 65 * (i + 1) / 4);
        CHECK_EQ(r.own.stats().water_size.height, 49 * (i + 1) / 4);
        CHECK(!r.own.stats().water_history);
    }
    r.extent = {kW, kH};

    // Air of its own round the red wall only: the lake stands outside it and shows it.
    s = plain;
    auto& fog = r.effects->fog;
    fog.ramp.assign(2, {0,0,0});
    fog.start = 1000;
    fog.end = 2000;
    fog.box.on = true;
    const float middle[3] = {-1, 0.8f, 0}, half[3] = {1, 1.2f, 0.5f}, blue[3] = {0, 0, 5000};
    std::copy_n(middle, 3, fog.box.middle);
    std::copy_n(half, 3, fog.box.half);
    std::fill_n(fog.box.margin, 3, 0.01f);
    fog.box.end = 0.5f;
    std::copy_n(blue, 3, fog.box.color);
    for (bool top : {false, true}) {
        REQUIRE(alone(s, &px, top));
        CHECK_EQ(seen(px, 24, top ? 36 : 11), "b");
        CHECK_EQ(seen(px, 40, top ? 36 : 11), "g");
    }
    fog = {};

    // At a rough edge a miss contributes black to both the colour and the coverage.
    s = plain;
    s.materials[1].glow[1] = 0;
    s.clear_looks[0].smoothness = 0.5f;
    REQUIRE(alone(s, &other));
    s.instances[1].world[3] = 50;
    REQUIRE(alone(s, &px));
    CHECK(gray(px, 31, 11) + 3 < gray(other, 31, 11));

    // Without the later exposure pass the forward target is already scaled. Keep
    // the wall in scene units while the camera changes exposure between frames.
    s = plain;
    s.materials[0].glow[0] = 0.5f;
    r.effects.reset();
    r.light->exposure = 0.125f;
    REQUIRE(alone(s, &px));
    r.light->exposure = 1;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(r.own.stats().water_history);
    REQUIRE(alone(s, &other));
    CHECK(gray(other, 24, 11) > 30);
    CHECK(close(at(px, 24, 11), at(other, 24, 11), 2));
}

NXTEST(water_reprojection) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    std::vector<uint8_t> first, px, reset;
    // A green figure walks left across the red bank. Its old position is green. The old
    // reflection at the water point is red, even though the figure is moving.
    s.instances[1].object = 7;
    s.instances[1].mover = own::mover_name(0, 0);
    s.instances[1].world[0] = 0.65f;
    s.instances[1].world[7] = 0;
    s.instances[1].world[11] = 0.2f;
    s.instances[0].world[0] = 4;
    REQUIRE(r.draw(s, &first, 1));
    auto next = s;
    next.instances[1].world[3] = -0.65f;
    REQUIRE(r.draw(next, &px, 1));
    CHECK(r.own.stats().water_history);
    CHECK_EQ(seen(first, 26, 5), "r");
    CHECK(at(px, 26, 5)[1] > at(first, 26, 5)[1] + 10);
    CHECK(at(px, 26, 5)[0] > 30);
    next.cut = true;
    REQUIRE(r.draw(next, &reset, 1));
    CHECK_EQ(seen(reset, 26, 5), "g");
    CHECK(at(reset, 26, 5)[1] > at(px, 26, 5)[1] + 5);
    next.cut = false;
    next.surfaces.reflection.power = 40;
    REQUIRE(r.draw(next, &px, 1));
    CHECK(r.own.stats().water_history);
    CHECK(at(px, 26, 5)[1] + 30 < at(reset, 26, 5)[1]);  // no old coverage

    // An empty list breaks both histories. An off-screen ray or a very short one is a miss.
    next = s;
    next.water_draws.clear();
    REQUIRE(r.draw(next, &px, 1));
    CHECK_EQ(r.own.stats().water_rays, 0u);
    next.water_draws = s.water_draws;
    next.surfaces.reflection.length = 0.00001f;
    REQUIRE(r.draw(next, &reset, 1));
    CHECK(!r.own.stats().water_history);
    CHECK(px == reset);

    // The upscaler has the same solid depth and takes the early motion picture.
    r.smoothing = {render_status::Backend::Taau, {51, 39}};
    REQUIRE(r.draw(s, &px, 2));
    next = s;
    next.instances[1].world[3] = -0.4f;
    REQUIRE(r.draw(next, &px, 1));
    CHECK(r.own.stats().water_history && r.own.stats().movers > 0);
    CHECK(r.own.stats().water_motion_reused);
}

NXTEST(water_motion_can_wait) {
    Rig r;
    REQUIRE(r.make());
    auto still = shore(r);
    still.instances[1].object = 7;
    still.instances[1].mover = own::mover_name(0, 0);
    std::vector<uint8_t> px;
    REQUIRE(r.draw(still, &px, 1));   // colour pipelines are ready, the wall has not moved
    static std::atomic<bool> held, working;
    struct Orders {
        ~Orders() {
            held = false;
            own::end_orders();
            own::pipeline_result_for_test = nullptr;
        }
    } orders;
    held = true;
    working = false;
    own::pipeline_result_for_test = [](const char* name) {
        if (!std::strcmp(name, "motion of things")) {
            working = true;
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (held && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return VK_SUCCESS;
    };
    REQUIRE(own::start_orders(2));
    auto moving = still;
    moving.instances[1].world[3] = -0.25f;
    const auto requests = own::orders_asked();
    const bool shown = r.draw(moving, &px, 1);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!working && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(working.load());
    CHECK_EQ(own::orders_asked(), requests);
    CHECK(!r.own.waits());
    REQUIRE(shown);
    CHECK(r.own.stats().water_history && !r.own.stats().smoothed);
    CHECK_EQ(seen(px, 24, 11), "r");
}

NXTEST(water_previous_hits) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    std::vector<uint8_t> hit, px, plain;
    REQUIRE(r.draw(s, &hit, 1));
    CHECK_EQ(seen(hit, 24, 11), "r");
    // The red wall disappears. The bank revealed far behind it is out of reach.
    auto far = s;
    far.instances[0].world[11] = -20;
    REQUIRE(r.draw(far, &px, 1));
    CHECK(r.own.stats().water_history);
    far.surfaces.reflection.trace = 0;
    REQUIRE(r.draw(far, &plain, 1));
    CHECK(close(at(px, 24, 11), at(plain, 24, 11), 2));

    // A fresh contact after a miss mixes in the previous mirror's black.
    auto miss = s;
    miss.surfaces.reflection.length = 0.001f;
    REQUIRE(r.draw(miss, &plain, 1));
    REQUIRE(r.draw(s, &px, 1));
    CHECK(r.own.stats().water_history);
    CHECK(gray(px, 24, 11) > gray(plain, 24, 11));
    CHECK(gray(px, 24, 11) + 5 < gray(hit, 24, 11));

    // A pan brings the left strip into view. Hits there take the edge of the old bank.
    auto pan = s;
    pan.instances[0].world[0] = 4;
    pan.instances[0].world[3] = -4;
    for (int k = 0; k < 4; ++k) pan.view_projection[k] += 0.25f * s.view_projection[12 + k];
    REQUIRE(r.draw(pan, &px, 1));
    CHECK(r.own.stats().water_history);
    CHECK_EQ(seen(px, 4, 11), "r");
    // The mirror there goes on from the near edge of the old one, not from the green on the far side. After a miss that edge is black.
    pan.cut = true;
    REQUIRE(r.draw(pan, &hit, 1));
    CHECK_EQ(seen(hit, 4, 11), "r");
    CHECK(at(px, 4, 11)[1] <= at(hit, 4, 11)[1] + 2);
    pan.cut = false;
    REQUIRE(r.draw(miss, &plain, 1));
    REQUIRE(r.draw(pan, &px, 1));
    CHECK(r.own.stats().water_history);
    CHECK(gray(px, 4, 11) + 5 < gray(hit, 4, 11));
}

NXTEST(water_thin_post) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    // The ray takes a single step behind a narrow post. Only a close midpoint counts.
    s.instances[0].world[0] = 0.2f;
    s.instances[0].world[3] = -0.1f;
    s.instances[1].world[3] = 20;
    s.surfaces.reflection.resolution = 3;
    s.surfaces.reflection.trace = 1;
    s.surfaces.reflection.refine = 0;
    s.cut = true;
    std::vector<uint8_t> miss, px;
    REQUIRE(r.draw(s, &miss, 1));
    s.surfaces.reflection.refine = 12;
    s.surfaces.reflection.advanced = false;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(miss == px);
    s.surfaces.reflection.advanced = true;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(gray(px, 32, 11) > gray(miss, 32, 11) + 10);
    CHECK(close(at(px, 38, 11), at(miss, 38, 11), 1));
    s.surfaces.reflection.bias = 0;
    REQUIRE(r.draw(s, &px, 1));
    CHECK(miss == px);
}

NXTEST(water_without_ray_pipeline) {
    struct Reset {
        ~Reset() { own::pipeline_result_for_test = nullptr; }
    } reset;
    own::pipeline_result_for_test = [](const char* name) { return std::strcmp(name, "water reflection rays") ? VK_SUCCESS : VK_ERROR_UNKNOWN; };
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    std::vector<uint8_t> px, cubes;
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().water_rays, 0u);
    CHECK_EQ(r.own.stats().water_size.width, 0u);
    CHECK(!r.own.stats().water_full_copy);
    s.surfaces.reflection.trace = 0;
    REQUIRE(r.draw(s, &cubes, 1));
    CHECK(px == cubes);
}

NXTEST(water_sky_beside_bank) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    // A finite far plane. Along the red bank the linear read of the previous colour also sees open sky.
    s.view_projection[10] = 0.000005f;
    s.view_projection[11] = 0.09999f;
    s.surfaces.reflection.resolution = 2;
    s.instances[0].world[0] = 2.0625f;
    s.draws.resize(1);
    std::vector<uint8_t> clear, fog;
    REQUIRE(r.draw(s, &clear, 3));
    REQUIRE(r.own.stats().water_history);
    REQUIRE(seen(clear, 32, 11) == "r");
    r.effects->fog.start = 50;
    r.effects->fog.end = 100;
    r.effects->fog.ramp.assign(2, {0,0,5000});
    REQUIRE(r.draw(s, &fog, 3));
    REQUIRE(r.own.stats().water_history);
    CHECK(close(at(clear, 32, 11), at(fog, 32, 11), 2));
}

NXTEST(water_jittered_edges) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    s.surfaces.reflection.resolution = 2;
    s.instances[0].world[3] = -4;
    for (int i : {0, 1}) {
        s.instances[i].world[0] = 4;
        s.instances[i].world[5] = 8;
        s.instances[i].world[7] = -4;
    }
    r.smoothing = {render_status::Backend::Taau, {kW, kH}};
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px, 8, true));
    for (int i = 0; i < 16; ++i) {
        REQUIRE(r.draw(s, &px, 1, true));
        REQUIRE(r.own.stats().smoothed && r.own.stats().water_history);
        // The rim fades slightly. A missed ray also darkens the following frames through history.
        CHECK(at(px, 63, 36)[1] * 4 > at(px, 61, 36)[1] * 3);
        CHECK(gray(px, 24, 47) * 4 > gray(px, 24, 45) * 3);
        CHECK_EQ(seen(px, 63, 36), "g");
        CHECK_EQ(seen(px, 24, 47), "r");
    }
}

NXTEST(water_visibility) {
    Rig r;
    REQUIRE(r.make());
    auto visible = shore(r);
    std::vector<uint8_t> px;
    auto hidden = visible;
    for (int i : {0, 1}) hidden.instances[i].world[11] = 1.7f;   // wall between the eye and all visible water
    REQUIRE(r.draw(hidden, &px, own::kSlots + 2));
    CHECK_EQ(r.own.stats().water_size.width, 0u);
    CHECK_EQ(r.own.stats().water_rays, 0u);
    CHECK(!r.own.stats().water_full_copy);
    REQUIRE(r.draw(visible, &px, 1));    // the capture waits for the visible draw to finish
    REQUIRE(r.draw(visible, &px, r.dev->features().host_query_reset ? 1 : own::kSlots));
    CHECK_EQ(r.own.stats().water_rays, 1u);
    CHECK_EQ(seen(px, 24, 11), "r");
    REQUIRE(r.draw(visible, &px, 1));
    CHECK(r.own.stats().water_history);
    visible.clear_looks[0].kind = own::ClearLook::Kind::Water;
    REQUIRE(r.draw(visible, &px, 1));
    CHECK(r.own.stats().water_history && !r.own.stats().water_full_copy);
    visible.cut = true;
    REQUIRE(r.draw(visible, &px, 1));
    CHECK(!r.own.stats().water_history && r.own.stats().water_full_copy);
    visible.cut = false;
    // One bad buffer in the reflection list must leave the other sheet's picture intact.
    visible.water_draws.push_back(visible.water_draws[0]);
    visible.water_draws.back().geometry.index_address += 1000000;
    REQUIRE(r.draw(visible, &px, 2));
    CHECK(r.own.stats().water_history && r.own.stats().water_rays == 1);
}

NXTEST(water_pipelines_can_wait) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    std::vector<uint8_t> px, cubes;
    s.surfaces.reflection.trace = 0;
    REQUIRE(r.draw(s, &cubes, 1));
    static std::atomic<bool> held;
    static std::atomic<unsigned> pending;
    struct Orders {
        ~Orders() {
            held = false;
            own::end_orders();
            own::pipeline_result_for_test = nullptr;
        }
    } orders;
    held = true;
    pending = 0;
    own::pipeline_result_for_test = [](const char* name) {
        if (!std::strcmp(name, "water reflection rays") || !std::strcmp(name, "water reflection levels") ||
            !std::strcmp(name, "forward scene for water") || !std::strcmp(name, "water with reflections")) {
            ++pending;
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (held && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return VK_SUCCESS;
    };
    REQUIRE(own::start_orders(4));
    const auto requested = own::orders_asked();
    s.surfaces.reflection.trace = 32;
    auto outside = s;
    std::fill_n(outside.water_draws[0].bounds.extent, 3, 1.0f);
    outside.instances[2].world[3] = 80;
    REQUIRE(r.draw(outside, &px, 1));
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pending < 4 && std::chrono::steady_clock::now() < limit) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(pending.load(), 4u);
    CHECK_EQ(r.own.stats().water_size.width, 0u);
    REQUIRE(r.draw(s, &px, 1));    // now in view, with all four workers still held
    CHECK_EQ(own::orders_asked(), requested);
    CHECK_EQ(r.own.stats().water_size.width, 0u);
    CHECK(!r.own.stats().water_full_copy);
    CHECK(px == cubes);
    held = false;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!r.own.stats().water_rays && std::chrono::steady_clock::now() < end) REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(r.own.stats().water_rays, 1u);
    CHECK_EQ(seen(px, 24, 11), "r");
}

NXTEST(water_late_shortage) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    s.clear_looks[0].kind = own::ClearLook::Kind::Water;
    std::vector<uint8_t> px;
    auto dry = s;
    dry.clear_draws.clear();
    dry.water_draws.clear();
    REQUIRE(r.draw(dry, &px, 601));
    static unsigned rays;
    static bool depth_first;
    rays = 0;
    depth_first = false;
    struct Hook {
        ~Hook() { allocation_result_for_test = nullptr; }
    } hook;
    allocation_result_for_test = [](const char* name) {
        if (!std::strcmp(name, "own depth behind")) depth_first = !rays;
        if (!std::strcmp(name, "own water rays")) ++rays;
        return !std::strcmp(name, "own scene behind") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
    };
    REQUIRE(r.draw(s, &px, 10));
    CHECK(depth_first);
    CHECK_EQ(rays, 1u);
    CHECK_EQ(r.own.stats().water_size.width, 0u);
    CHECK_EQ(r.own.stats().see_through, 1u);
}

NXTEST(water_size_retry) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px, 1));
    static unsigned tries;
    static bool fail;
    struct Hook {
        ~Hook() { allocation_result_for_test = nullptr; }
    } hook;
    allocation_result_for_test = [](const char* name) {
        if (std::strcmp(name, "own water rays")) return VK_SUCCESS;
        ++tries;
        return fail ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
    };
    for (bool twice : {false, true}) {
        tries = 0;
        r.extent.width += 8;
        fail = true;
        REQUIRE(r.draw(s, &px, own::kSlots + 2));
        CHECK_EQ(tries, 1u);
        fail = twice;
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(tries, 2u);
        CHECK_EQ(r.own.stats().water_rays, twice ? 0u : 1u);
        fail = false;
        REQUIRE(r.draw(s, &px, own::kSlots + 2));
        CHECK_EQ(tries, 2u);
    }
}

NXTEST(water_optional_memory) {
    static std::string_view none;
    static int asked;
    struct Hook {
        ~Hook() { allocation_result_for_test = nullptr; }
    } hook;
    allocation_result_for_test = [](const char* name) {
        if (none.empty() || none != name) return VK_SUCCESS;
        ++asked;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    for (auto name : {"own scene behind", "own water rays"}) {
        Rig r;
        REQUIRE(r.make());
        auto s = shore(r);
        s.clear_looks[0].kind = own::ClearLook::Kind::Water;
        std::vector<uint8_t> px, cubes;
        none = name;
        asked = 0;
        REQUIRE(r.draw(s, &px, 1));
        CHECK(asked > 0);
        CHECK_EQ(r.own.stats().water_size.width, 0u);
        CHECK(!r.own.stats().water_full_copy);
        CHECK_EQ(r.own.stats().see_through, 1u);
        s.surfaces.reflection.trace = 0;
        REQUIRE(r.draw(s, &cubes, 1));
        CHECK(px == cubes);
        none = {};
    }
}

NXTEST(water_distant_bank) {
    Rig r;
    REQUIRE(r.make());
    auto s = shore(r);
    s.surfaces.reflection.resolution = 2;
    r.extent = {1920, 1080};
    std::vector<uint8_t> px;
    // A red and green bank several tiles above the water. Skipping the copy leaves magenta.
    struct Reset { ~Reset() { own::seen_copy_test = {}; } } reset;
    own::seen_copy_test = {.clear = true, .most = 2};
    REQUIRE(r.draw(s, &px, 1));
    CHECK_EQ(seen(px, 24, 5), "r");
    CHECK_EQ(seen(px, 40, 5), "g");
    CHECK_EQ(r.own.stats().water_size.width, 1440u);
    CHECK_EQ(r.own.stats().water_size.height, 810u);
    REQUIRE(r.draw(s, &px, 2));
    CHECK(r.own.stats().water_history);
    if (r.dev->features().fragment_stores) CHECK(!r.own.stats().water_full_copy);
    CHECK_EQ(seen(px, 24, 5), "r");
    own::seen_copy_test = {};
    if (!std::getenv("NXRT_GFX_TIME_WATER") || !r.dev->timestamps_supported()) return;
    if (std::strcmp(std::getenv("NXRT_GFX_TIME_WATER"), "4k") == 0) {
        r.extent = {3840, 2160};
        REQUIRE(r.draw(s, &px, 1));
        CHECK_EQ(seen(px, 24, 5), "r");
        CHECK_EQ(seen(px, 40, 5), "g");
        CHECK_EQ(r.own.stats().water_size.width, 2880u);
        CHECK_EQ(r.own.stats().water_size.height, 1620u);
    }
    // Compare complete frames with the same refraction and presentation. Read timestamps
    // from retired slots, leaving out the first frames of each batch and the readback.
    REQUIRE(r.draw(s, &px, 160));    // let the card leave its idle clock before the first pair
    std::vector<double> samples;
    r.times = &samples;
    const auto bank = s;
    for (std::string_view view : {"visible", "hidden", "outside"}) {
        s = bank;
        const bool visible = view == "visible";
        if (view == "outside") {
            std::fill_n(s.water_draws[0].bounds.extent, 3, 1.0f);
            s.instances[2].world[3] = 80;
        } else if (view == "hidden") {
            for (int i : {0, 1}) s.instances[i].world[11] = 1.7f;
        }
        for (int pair = 0; pair < 3; ++pair) {
            for (bool on : {false, true}) {
                s.surfaces.reflection.trace = on ? 32 : 0;
                samples.clear();
                REQUIRE(r.draw(s, &px, 40));
                CHECK_EQ(r.own.stats().water_rays, on && visible ? 1u : 0u);
                CHECK((r.own.stats().water_size.width != 0) == (on && visible));
                REQUIRE(samples.size() == 40);
                std::sort(samples.begin() + 16, samples.end());
                std::printf("    %s %ux%u, water %s, reflections %s, median of 24 frames %.4f ms GPU\n",
                            r.dev->properties().deviceName, r.extent.width, r.extent.height, view.data(),
                            on ? "on" : "off", (samples[27] + samples[28]) / 2);
            }
        }
    }
}
