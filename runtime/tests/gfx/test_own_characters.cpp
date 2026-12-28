// SPDX-License-Identifier: GPL-3.0-or-later
// Headless skinning and instancing through our own renderer. Read back two poses of a shared mesh and check validation across slot reuse.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "extras/taau.h"
#include "nvn_present_pass.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/own_color.h"
#include "own/own_orders.h"
#include "own/own_people_order.h"
#include "own/own_pipelines.h"
#include "own/own_renderer.h"
#include "own/own_sky.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_renderer)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
#include "own/shaders/spv/figure_test.frag.inc"
#include "own/shaders/spv/surfaces.vert.inc"

constexpr uint32_t kSize = 64;
constexpr uint64_t kBase = 0x5400000000ull;

struct Vertex {
    float position[3];
    uint8_t joints[4] = {1, 0, 2, 3};
    float weights[4] = {0.5f, 0.25f, 0.125f, 0.125f};
    uint8_t pair[2] = {64, 191};
    uint8_t bend[4] = {};
    uint32_t up = 511u << 20;        // +z
    uint32_t normal = 511u << 10;    // +y
    int8_t along[4] = {127, 0, 0, 127};   // +x, the third axis on its left
};
struct Square {
    Vertex vertices[4] = {{{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}, {{1, 1, 0}}};
    uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
    uint16_t back[6] = {0, 2, 1, 2, 3, 1};   // for an outline: only the far side of its hull is drawn
    Square() {
        for (auto& v : vertices) v.bend[v.position[1] == 0 ? 2 : 0] = 255;
    }
};
struct Box {
    float vertices[8][3] = {{-1, -1, 0.8f}, {1, -1, 0.8f}, {-1, 1, 0.8f}, {1, 1, 0.8f},
                            {-1, -1, 0.2f}, {1, -1, 0.2f}, {-1, 1, 0.2f}, {1, 1, 0.2f}};
    uint16_t indices[36] = {0, 1, 2, 2, 1, 3, 4, 6, 5, 6, 7, 5, 0, 4, 1, 1, 4, 5, 2, 3, 6, 3, 7, 6, 0, 2, 4, 2, 6, 4, 1, 5, 3, 3, 5, 7};
};
static_assert(sizeof(Box) <= sizeof(Square));
Buffer square_buffer;
std::array<own::Picture, 9> pictures;
own::Picture texture(uint64_t handle) { return handle < pictures.size() ? pictures[handle] : own::Picture{}; }
std::array<Image, 2> probes;
VkImageView probe(uint64_t handle) { return handle && handle <= probes.size() ? probes[handle - 1].view : VK_NULL_HANDLE; }

own::Range resolve_skin(uint64_t at, uint64_t bytes, bool) {
    if (at < kBase || at - kBase >= sizeof(Square) || bytes > sizeof(Square) - (at - kBase)) return {};
    return {square_buffer.buffer, at - kBase, true};
}

own::Bone bone(float x, float y) { return {{{0.5f, 0, 0, x}, {0, 0.5f, 0, y}, {0, 0, 1, 0.5f}}}; }

struct CharacterRig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> renderer;
    nvn::be::PresentPass pass;
    own::Renderer own_renderer;

    Image images[9];
    VkSampler sampler = VK_NULL_HANDLE;

    bool paint(unsigned number, std::array<uint8_t, 8> texels, bool volume = false, bool upright = false) {
        if (!sampler) {
            VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            sampler = own::make_sampler(dev->device(), si);
        }
        auto& image = images[number];
        ImageDesc id;
        id.type = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        id.width = volume || upright ? 1 : 2;
        id.depth = volume ? 2 : 1;
        id.height = upright ? 2 : 1;
        id.format = VK_FORMAT_R8G8B8A8_UNORM;
        id.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        Buffer up;
        if (!sampler || dev->create_image(id, &image) != VK_SUCCESS ||
            dev->create_buffer(texels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &up, "skin pixels") != VK_SUCCESS) return false;
        std::memcpy(up.mapped, texels.data(), texels.size());
        dev->flush_buffer(up);
        const bool ok = dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy c = {};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {id.width, id.height, id.depth};
            vkCmdCopyBufferToImage(cb, up.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        });
        dev->destroy_buffer(up);
        pictures[number] = {volume ? VK_NULL_HANDLE : image.view, sampler, number, 0, volume ? image.view : VK_NULL_HANDLE};
        return ok;
    }

    bool init() {
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev || !dev->validation_enabled()) return false;
        RendererDesc rd;
        rd.headless_width = rd.headless_height = kSize;
        renderer = Renderer::create(*dev, rd, &err);
        if (!renderer || !pass.init(*dev, renderer->format()) || !own_renderer.init(*dev, probe)) return false;
        const Square square;
        constexpr auto usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        if (dev->create_buffer(sizeof square, usage, MemoryUse::Upload, &square_buffer, "own skin") != VK_SUCCESS) return false;
        std::memcpy(square_buffer.mapped, &square, sizeof square);
        dev->flush_buffer(square_buffer);
        return true;
    }

    ~CharacterRig() {
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        own_renderer.shutdown();
        extras::Taau::shutdown();
        pictures = {};
        for (auto& image : probes) if (image) dev->destroy_image(image);
        for (auto& image : images) if (image) dev->destroy_image(image);
        own::drop(dev->device(), sampler);
        if (square_buffer) dev->destroy_buffer(square_buffer);
        square_buffer = {};
        renderer.reset();
        const auto v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("    validation: %s\n", v.first_error.c_str());
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }

    // Others paint the scene black in between, before what is in the air. air: they ask for that themselves, otherwise finish draws it
    bool held(const own::FrameScene& scene, std::vector<uint8_t>& pixels, bool air) {
        FrameInfo fi;
        if (!renderer->begin_frame(&fi)) return false;
        uint32_t w = 0, h = 0;
        renderer->capture_next_frame(&pixels, &w, &h);
        VkImageView img = VK_NULL_HANDLE;
        if (const auto* open = own_renderer.scene(fi.cmd, fi.slot, scene, fi.extent, false, VK_NULL_HANDLE, resolve_skin, texture, {}, true)) {
            VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            color.imageView = open->color->view;
            color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = open->area;
            ri.layerCount = ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &color;
            constexpr auto write = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            own::image_barrier(fi.cmd, open->color->image, VK_IMAGE_ASPECT_COLOR_BIT, own::Between::kLayout, color.imageLayout,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, write, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            vkCmdBeginRendering(fi.cmd, &ri);
            vkCmdEndRendering(fi.cmd);
            own::image_barrier(fi.cmd, open->color->image, VK_IMAGE_ASPECT_COLOR_BIT, color.imageLayout, own::Between::kLayout,
                               write, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (air) own_renderer.air(fi.cmd);
            img = own_renderer.finish(fi.cmd);
        }
        if (img) pass.record(fi.cmd, fi.view, fi.extent, img, fi.extent, nullptr, false);
        renderer->end_frame();
        return img && w == kSize && h == kSize;
    }

    bool draw(const own::FrameScene& scene, std::vector<uint8_t>& pixels, bool top_first = false, const own::Smoothing& smoothing = {}, bool capture = true) {
        FrameInfo fi;
        if (!renderer->begin_frame(&fi)) return false;
        uint32_t w = kSize, h = kSize;
        if (capture) renderer->capture_next_frame(&pixels, &w, &h);      // it is waited for then, otherwise the next frame overlaps with this one
        const auto img = own_renderer.record(fi.cmd, fi.slot, scene, fi.extent, top_first, VK_NULL_HANDLE, resolve_skin, texture, {}, smoothing);
        if (img) pass.record(fi.cmd, fi.view, fi.extent, img, fi.extent, nullptr, false);
        renderer->end_frame();
        return img && w == kSize && h == kSize;
    }
};
// Three of the game's own maps for one sun, the nearest only round the middle. They have bounds of their depths, our two squares have none.
void three_sun_maps(own::Scene& world, const float* sun) {
    const float flat = std::hypot(sun[0], sun[2]), length = std::hypot(flat, sun[1]);
    auto& s = world.sun;
    s = {};
    s.count = 3;
    for (uint32_t i = 0; i < s.count; ++i) {
        const float scale = i ? 0.25f : 0.3f;
        const float rows[12] = {scale * sun[2] / flat, 0, -scale * sun[0] / flat, 0,
                                -scale * sun[1] * sun[0] / (flat * length), scale * flat / length, -scale * sun[1] * sun[2] / (flat * length), 0,
                                0.2f * sun[0] / length, 0.2f * sun[1] / length, 0.2f * sun[2] / length, 0.5f};
        std::copy_n(rows, 12, s.clip[i]);
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][3] = i ? 100 : 0.5f;
    }
}
}  // namespace

NXTEST(character_poses) {
    CharacterRig rig;
    REQUIRE(rig.init());
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    own::Geometry g;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    // The world supplies the camera. Its one square is off screen.
    world->draws.push_back({g});
    own::Instance instance;
    instance.world[0] = instance.world[5] = instance.world[10] = 1;
    instance.world[3] = 2;
    world->instances.push_back(instance);

    auto data = std::make_shared<own::Characters>();
    own::Skin skin;
    skin.geometry = g;
    skin.joints = {kBase + offsetof(Vertex, joints), sizeof(Square::vertices) - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UINT};
    skin.weights = {kBase + offsetof(Vertex, weights), sizeof(Square::vertices) - offsetof(Vertex, weights), sizeof(Vertex), VK_FORMAT_R32G32B32A32_SFLOAT};
    skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    data->bones = {bone(-0.75f, -0.75f), bone(-0.75f, 0.25f), bone(0.25f, -0.75f), bone(0.25f, 0.25f)};
    data->meshes = {{skin, {0, 2, 1, 7}}, {skin, {0, 4, 4, 3}}, {skin, {2, 2, 1, 8}}};
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto pixel = [&](int x, int y) { return pixels.data() + 4 * (y * kSize + x); };
    const auto filled = [&](int x, int y) { return std::memcmp(pixel(0, 0), pixel(x, y), 3) != 0; };
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().draws, 2u);
    CHECK_EQ(rig.own_renderer.stats().instances, 4u);
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
    // Joints 2 and 3 pull right with a total weight of 1/4. Joints 1 and 3 pull up with 5/8.
    CHECK(filled(16, 48) && filled(48, 48) && filled(24, 36));
    CHECK(filled(18, 30) && !filled(36, 36) && !filled(24, 26));
    CHECK(!filled(16, 16) && !filled(48, 16) && !filled(32, 48));
    CHECK(std::memcmp(pixel(16, 48), pixel(48, 48), 3) != 0);

    // A stored fourth position value (here the joints' bytes, next to 0) is not the position's w.
    data->meshes[0].skin.geometry.position.format = VK_FORMAT_R32G32B32A32_SFLOAT;
    data->meshes[0].pose = {0, 2, 1, 7};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(filled(16, 48));
    // A joint past the palette uses the last matrix of it. Four influences need four weights.
    data->meshes = {{skin, {0, 1, 1, 7}}, {skin, {0, 4, 4, 3}}};
    data->meshes[1].skin.weights.format = VK_FORMAT_R32G32B32_SFLOAT;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(filled(16, 16) && !filled(16, 48) && !filled(32, 32));
    CHECK_EQ(rig.own_renderer.stats().dropped, 1u);

    // Three influences, different per vertex. The bottom edge moves right and the top edge moves left.
    skin.weights = {kBase + offsetof(Vertex, bend), sizeof(Square::vertices) - offsetof(Vertex, bend), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UNORM};
    data->meshes = {{skin, {0, 3, 3, 2}}};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(filled(40, 20) && filled(20, 46) && filled(32, 32));
    CHECK(!filled(20, 20) && !filled(40, 46));

    // Two packed weights. Joint 1 pulls the lower left square up a quarter of the distance.
    skin.joints.format = VK_FORMAT_R8G8_UINT;
    skin.weights = {kBase + offsetof(Vertex, pair), sizeof(Square::vertices) - offsetof(Vertex, pair), sizeof(Vertex), VK_FORMAT_R8G8_UNORM};
    data->meshes = {{skin, {0, 2, 2, 3}}};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(filled(16, 24) && !filled(16, 12) && !filled(16, 36));

    // Single joint without weights and a rigid shape without joint data. Reject an invalid palette and a missing joint range.
    skin.joints.format = VK_FORMAT_R8_UINT;
    skin.weights = {};
    data->meshes = {{skin, {0, 2, 1, 7}}, {skin, {UINT32_MAX, 2, 1, 8}}};
    skin.joints.address = 1;
    data->meshes.push_back({skin, {2, 2, 1, 9}});
    skin.joints = {};
    data->meshes.push_back({skin, {2, 1, 0, 2}});
    skin.geometry.position.stride = UINT32_MAX;
    data->meshes.push_back({skin, {0, 1, 0, 0}});
    // Force the slot buffers to grow on the second visit.
    for (unsigned i = 0; i <= own::kSlots; ++i) {
        if (i == own::kSlots) data->bones.resize(6000);
        const bool up = i % 2 != 0;
        data->bones[1] = bone(-0.75f, up ? 0.25f : -0.75f);
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(rig.own_renderer.stats().dropped, 3u);
        CHECK_EQ(rig.own_renderer.stats().instances, 3u);
        CHECK(filled(16, 48) == up && filled(16, 16) != up);
        CHECK(filled(48, 16) && !filled(48, 48) && !filled(32, 32));
    }
}

// Some effects are not drawn over people. Where these are is known also when nothing but such an effect asks for it.
NXTEST(effects_beside_people) {
    CharacterRig rig;
    REQUIRE(rig.init());
    auto world = std::make_shared<own::Scene>();
    const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};    // at the origin, looks along -z
    std::copy_n(camera, 16, world->view_projection);
    own::Geometry g;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    world->draws.push_back({g});
    own::Instance instance;                                       // out of the picture
    instance.world[0] = instance.world[5] = instance.world[10] = 1;
    instance.world[3] = 50;
    instance.world[11] = -2;
    world->instances.push_back(instance);
    auto people = std::make_shared<own::Characters>();
    own::Skin skin;
    skin.geometry = g;
    skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    people->bones = {{{{2, 0, 0, -2}, {0, 2, 0, -1}, {0, 0, 1, -2}}}};   // one in the left half
    people->meshes = {{skin, {0, 1, 0, 0}}};
    own::FrameScene scene;
    scene.world = world;
    scene.characters = people;
    std::vector<uint8_t> pixels;
    const auto red = [&](uint32_t more, int x) {
        auto kind = std::make_shared<own::ParticleKind>();
        kind->look.more = more;
        auto particles = std::make_shared<own::Particles>();
        particles->kinds = {kind};
        particles->sets.emplace_back().place[2] = -1;
        own::ParticleEmitter& e = particles->emitters.emplace_back();
        const float color[4] = {1, 0, 0, 1};
        std::copy_n(color, 4, e.color[0]);
        e.count = 1;
        e.time = 5;
        particles->particles = {own::Particle{{0, 0, -1}, 10, {0, 0, 0}, 0, {8, 8, 8}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}};
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->particles = particles;
        scene.effects = effects;
        if (!rig.draw(scene, pixels)) return false;
        const uint8_t* p = pixels.data() + 4 * (32 * kSize + x);
        return p[0] > 150 && p[1] < 60;
    };
    CHECK(red(0, 16) && red(0, 48));
    CHECK(!red(own::ParticleLook::kNotPeople, 16) && red(own::ParticleLook::kNotPeople, 48));
    CHECK(red(0, 16));
}

// A view without a solid thing: people among stars, only the stars, only a sky. It gives the same picture as with a solid thing somewhere out of the view,
// with everything that works on the depth and from frame to frame, and also when solid things come and go.
NXTEST(view_without_solid_things) {
    own::Geometry g;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    enum class Way { Plain, Full, Measured };                     // Full: sun maps, corners, fogs, trails, the upscaler. Measured: exposure from the picture
    const auto world = [&](Way way, float solid) {                // solid: where one stands, 0: nowhere
        auto s = std::make_shared<own::Scene>();
        const float rows[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};    // at the origin, looks along -z
        std::copy_n(rows, 16, s->view_projection);
        std::copy_n(rows, 16, s->previous_view_projection);
        s->has_previous = true;
        s->view_id = 3;
        if (way == Way::Full) {
            three_sun_maps(*s, own::Light().sun_direction);
            s->surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
        }
        if (solid) {
            s->draws.push_back({g});
            own::Instance& i = s->instances.emplace_back();
            i.world[0] = i.world[5] = i.world[10] = 1;
            i.world[3] = solid;
            i.world[11] = -2;
        }
        return s;
    };
    const auto person = [&](float x) {
        auto people = std::make_shared<own::Characters>();
        own::Skin skin;
        skin.geometry = g;
        skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
        people->bones = {{{{2, 0, 0, x}, {0, 2, 0, -1}, {0, 0, 1, -2}}}};
        people->meshes = {{skin, {0, 1, 0, 0}}};
        return people;
    };
    const auto effects = [&](Way way, bool star, float sky) {
        auto e = std::make_shared<own::Effects>();
        e->exposure.automatic = way == Way::Measured;
        e->exposure.step = 1.0f / 60;         // of the game's clock: by ours no two runs are alike
        e->sky.ramp.assign(2, {sky, sky, sky});
        if (way == Way::Full) {
            e->fog.ramp.assign(2, {0.1f, 0.1f, 0.2f});
            e->fog.start = 1;
            e->fog.end = 20;
            e->height_fog.ramp.assign(2, {0.1f, 0.2f, 0.1f});
            e->height_fog.curve.fill(0.5f);
            e->shutter.open = 1.0f / 120;
            e->lens.size = 0.5f;
            e->lens.distance = 2;
        }
        if (star) {
            auto particles = std::make_shared<own::Particles>();
            particles->kinds = {std::make_shared<own::ParticleKind>()};
            particles->sets.emplace_back().place[2] = -1;
            own::ParticleEmitter& it = particles->emitters.emplace_back();
            const float color[4] = {1, 0, 0, 1};
            std::copy_n(color, 4, it.color[0]);
            it.count = 1;
            it.time = 5;
            particles->particles = {own::Particle{{0.5f, 0, -1}, 10, {0, 0, 0}, 0, {0.5f, 0.5f, 0.5f}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}};
            e->particles = particles;
        }
        return e;
    };
    const auto brightest = [](const std::vector<uint8_t>& p, int x, int y) { const uint8_t* q = p.data() + 4 * (y * kSize + x); return std::max({q[0], q[1], q[2]}); };
    for (const Way way : {Way::Plain, Way::Full, Way::Measured}) {
        const own::Smoothing smoothing = way == Way::Full ? own::Smoothing{render_status::Backend::Taau} : own::Smoothing{};
        constexpr int kFrames = 16;
        std::vector<std::vector<uint8_t>> all[2] = {std::vector<std::vector<uint8_t>>(kFrames), std::vector<std::vector<uint8_t>>(kFrames)};
        // First nothing solid, then something in the view, then nothing again. Meanwhile the person moves, and is away in the end, and the star last of all.
        const auto solid_in = [](int i) { return i >= 5 && i < 8; };
        const auto somebody_in = [](int i) { return i < 11; };
        const auto star_in = [](int i) { return i < 14; };
        for (int k = 0; k < 2; ++k) {                 // one after the other: the rigs share the memory of the shapes
            CharacterRig rig;
            REQUIRE(rig.init());
            for (int i = 0; i < kFrames; ++i) {
                const bool solid = solid_in(i), somebody = somebody_in(i), star = star_in(i);
                auto w = world(way, solid ? -0.5f : k ? 0.0f : 50.0f);
                own::FrameScene s;
                s.order = static_cast<uint64_t>(i) + 1;
                s.characters = somebody ? person(-2 + 0.05f * static_cast<float>(i)) : nullptr;
                s.effects = effects(way, star, star ? 0.0f : 0.5f);
                s.light = std::make_shared<own::Light>();
                w->open = !w->things() && own::open_view(*w, s.characters.get(), s.effects.get()) == own::OpenView::Whole;
                CHECK(w->shows());
                s.world = w;
                CHECK(rig.draw(s, all[k][static_cast<size_t>(i)], false, smoothing));
            }
            if (!k) continue;
            // What lies behind them is not known: not a picture of ours.
            own::FrameScene s;
            s.world = world(way, 0);
            s.characters = person(-2);
            std::vector<uint8_t> none;
            CHECK(!rig.draw(s, none, false, smoothing));
        }
        for (int i = 0; i < kFrames; ++i) {
            const bool solid = solid_in(i), somebody = somebody_in(i), star = star_in(i);
            const std::vector<uint8_t> pixels[2] = {all[0][static_cast<size_t>(i)], all[1][static_cast<size_t>(i)]};
            REQUIRE(!pixels[0].empty() && pixels[0].size() == pixels[1].size());
            size_t others = 0;
            int most = 0;
            for (size_t j = 0; j < pixels[0].size(); ++j) {
                const int d = std::abs(int{pixels[0][j]} - int{pixels[1][j]});
                others += d != 0;
                most = std::max(most, d);
            }
            if (others) std::printf("    way %d, frame %d: %zu values differ, by %d at most\n", static_cast<int>(way), i, others, most);
            CHECK_EQ(others, size_t{0});
            if (way != Way::Plain) continue;
            if (somebody && !solid) CHECK(brightest(pixels[1], 16, 32) > 20);
            if (star) CHECK(brightest(pixels[1], 48, 32) > 100 && brightest(pixels[1], 62, 2) < 5);   // the star, and the black between
            else CHECK(brightest(pixels[1], 62, 2) > 100);                                            // only the sky
        }
    }
    // Something cannot be drawn. It stays ours as long as something of what there is to see is left.
    CharacterRig rig;
    REQUIRE(rig.init());
    own::FrameScene s;
    s.light = std::make_shared<own::Light>();
    const auto shown = [&](std::shared_ptr<own::Scene> w, std::shared_ptr<own::Characters> people, bool star, float sky) {
        w->open = true;
        s.world = std::move(w);
        s.characters = std::move(people);
        s.effects = effects(Way::Plain, star, sky);
        ++s.order;
        std::vector<uint8_t> pixels;
        return rig.draw(s, pixels, false) && !pixels.empty();
    };
    // A tree behind the camera, of the sun's lists, without the picture of its leaves: it takes nothing from the view, whatever is in that.
    for (const bool somebody : {true, false}) {
        auto w = world(Way::Full, 50);
        w->shadow_draws = std::exchange(w->draws, {});
        w->sun_maps = {1};
        w->instances[0].material_index = 0;
        w->materials.resize(1);
        w->materials[0].cut_out = true;
        w->materials[0].layers[0].color = 99;
        CHECK(shown(w, somebody ? person(-2) : nullptr, false, 0));
        CHECK(rig.own_renderer.stats().dropped == 0 && rig.own_renderer.stats().shadow_dropped >= 1);
    }
    // Something was not read at all, and only the reader knows of it. What is left is ours; plain black is not.
    const auto lacking = [&](bool somebody, bool star, float sky) {
        auto w = world(Way::Plain, 0);
        w->lacking = true;
        return shown(w, somebody ? person(-2) : nullptr, star, sky);
    };
    CHECK(!lacking(false, false, 0));
    CHECK(lacking(true, false, 0));
    CHECK(lacking(false, true, 0));
    CHECK(lacking(false, false, 0.5f));
    // One of somebody's meshes is of a sort that is not known, or somebody's shadow is.
    const auto unknown = [&](size_t of, bool stand_in) {
        auto people = person(-2);
        people->meshes.push_back(people->meshes[0]);
        people->colors.resize(2);
        people->colors[1].kind = own::CharacterColors::Kind::Unknown;
        people->materials.resize(2);
        people->meshes[0].material_index = 0;
        people->meshes[1].material_index = 1;
        if (stand_in) {
            people->meshes[1].sun_maps = 1;
            people->meshes[1].skin.geometry.index_size = 3;
        }
        if (of == 1) people->meshes.erase(people->meshes.begin());
        return people;
    };
    CHECK(shown(world(Way::Plain, 0), unknown(2, false), false, 0));
    CHECK_EQ(rig.own_renderer.stats().dropped, 1u);
    CHECK(shown(world(Way::Plain, 0), unknown(1, false), true, 0));      // nobody is left, but the star
    CHECK(shown(world(Way::Plain, 0), unknown(1, false), false, 0.5f));  // or the sky
    CHECK(!shown(world(Way::Plain, 0), unknown(1, false), false, 0));    // nothing: the game's picture has somebody there
    CHECK(shown(world(Way::Plain, 0), unknown(1, true), false, 0));
    CHECK(rig.own_renderer.stats().dropped == 0 && rig.own_renderer.stats().shadow_dropped == 1);
    CHECK(shown(world(Way::Plain, 0), nullptr, false, 0));               // black, and nothing is missing
    // The stars' picture is not there: alone they would be plain black.
    const auto dark_star = [&](std::shared_ptr<own::Characters> people) {
        auto w = world(Way::Plain, 0);
        w->open = true;
        s.world = w;
        s.characters = std::move(people);
        auto e = effects(Way::Plain, true, 0);
        auto particles = std::make_shared<own::Particles>(*e->particles);
        auto kind = std::make_shared<own::ParticleKind>();
        kind->look.pictures = 1;
        kind->map[0] = 99;
        particles->kinds = {kind};
        e->particles = particles;
        s.effects = e;
        ++s.order;
        std::vector<uint8_t> pixels;
        return rig.draw(s, pixels, false);
    };
    CHECK(!dark_star(nullptr));
    CHECK(dark_star(person(-2)));
}

// Which view without a solid thing is a scene, which is a place that loads, and which stays the game's.
NXTEST(what_an_open_view_is) {
    using own::OpenView;
    own::Scene none;
    own::Characters nobody, people;
    people.meshes.resize(1);
    own::Effects unread, black, blue, stars;
    black.sky.ramp.assign(2, {0, 0, 0});
    blue.sky.ramp = {{0, 0, 0.5f}, {0, 0, 0}};
    stars.sky.ramp = black.sky.ramp;
    auto particles = std::make_shared<own::Particles>();
    stars.particles = particles;
    // While a place loads: black, and nobody.
    CHECK(own::open_view(none, &nobody, &black) == OpenView::Empty);
    CHECK(own::open_view(none, nullptr, nullptr) == OpenView::Empty);
    CHECK(own::open_view(none, nullptr, &unread) == OpenView::Empty);
    CHECK(own::open_view(none, nullptr, &stars) == OpenView::Empty);      // none that are lit
    // Nobody, and a sky that could not be read: there may be one.
    own::Effects lost;
    lost.sky.unread = true;
    CHECK(own::open_view(none, nullptr, &lost) == OpenView::Unknown);
    CHECK(own::open_view(none, &people, &lost) == OpenView::Unknown);
    particles->emitters.resize(1);
    CHECK(own::open_view(none, nullptr, &stars) == OpenView::Whole);
    particles->emitters.clear();
    particles->marks.resize(1);
    CHECK(own::open_view(none, nullptr, &stars) == OpenView::Whole);
    CHECK(own::open_view(none, &nobody, &blue) == OpenView::Whole);
    // One figure of a menu: only when it was read in full, and what is behind it.
    CHECK(own::open_view(none, &people, &black) == OpenView::Whole);
    CHECK(own::open_view(none, &people, &unread) == OpenView::Unknown);
    CHECK(own::open_view(none, &people, nullptr) == OpenView::Unknown);
    people.unsupported = 1;
    CHECK(own::open_view(none, &people, &black) == OpenView::Unsure);
    own::Scene crowd, sheets, spots;
    crowd.crowds.resize(1);
    sheets.sheets.resize(1);
    spots.spots.resize(1);
    for (const own::Scene* s : {&crowd, &sheets, &spots}) {
        CHECK(own::open_view(*s, nullptr, &black) == OpenView::Whole);
        CHECK(own::open_view(*s, nullptr, nullptr) == OpenView::Unknown);
    }
    for (uint32_t own::Scene::*left_out : {&own::Scene::unsupported, &own::Scene::invalid, &own::Scene::clear_unsupported, &own::Scene::unread}) {
        own::Scene s;
        s.*left_out = 1;
        CHECK(own::open_view(s, nullptr, &blue) == OpenView::Unsure);
        CHECK(own::open_view(s, nullptr, &unread) == OpenView::Unknown);
    }
    // What only casts shadows need not be in the view.
    own::Scene casters;
    casters.unsupported = 2;
    casters.invalid = 1;
    casters.in_sun_lists = 3;
    people.in_shadow_lists = people.unsupported;
    CHECK(own::open_view(casters, &people, &black) == OpenView::Whole);
    CHECK(own::open_view(casters, nullptr, &black) == OpenView::Empty);
    ++casters.invalid;
    CHECK(own::open_view(casters, &people, &black) == OpenView::Unsure);
    ++people.invalid;
    CHECK(own::open_view(none, &people, &black) == OpenView::Unsure);
    // Stars that were not read: people before plain black are not it. The same with half a sky.
    people.invalid = 0;
    particles->marks.clear();
    particles->left_out = 1;
    CHECK(own::open_view(none, &people, &stars) == OpenView::Unsure);
    CHECK(own::open_view(none, nullptr, &stars) == OpenView::Unsure);
    blue.sky.partly = true;
    CHECK(own::open_view(none, &people, &blue) == OpenView::Unsure);
}

// Ours begins only with a view that was read in full, and then stays: one row that cannot be read for a moment does not bring the game's picture back.
NXTEST(ours_stays_in_an_open_view) {
    using own::OpenView;
    const auto read = [](OpenView what, uint64_t view = 7, bool cut = false, bool anew = false, size_t things = 0) {
        own::Scene s;
        s.view_id = view;
        s.cut = cut;
        s.anew = anew;
        s.draws.resize(things);
        own::settle_open(s, what);
        CHECK(!s.open || !things);
        const bool open = s.open;
        CHECK_EQ(s.lacking, open && what != OpenView::Whole);
        own::settle_open(s, what);           // read again by another thread, only to compare: the same comes out
        CHECK(s.open == open && s.lacking == (open && what != OpenView::Whole));
        return s.shows();
    };
    const auto start = [&] { CHECK(!read(OpenView::Empty)); };
    start();
    CHECK(!read(OpenView::Unsure) && !read(OpenView::Unsure));
    CHECK(read(OpenView::Whole) && read(OpenView::Unsure) && read(OpenView::Whole) && read(OpenView::Unsure) && read(OpenView::Unsure));
    CHECK(!read(OpenView::Empty) && !read(OpenView::Unsure));
    // Nobody knows what is behind it: the game's picture for as long as that lasts, and ours goes on by itself. It does not begin like that.
    CHECK(!read(OpenView::Unknown) && !read(OpenView::Unsure));
    CHECK(read(OpenView::Whole) && !read(OpenView::Unknown) && !read(OpenView::Unknown) && read(OpenView::Unsure));
    CHECK(!read(OpenView::Unknown, 7, true) && !read(OpenView::Unsure));
    // The game's view was on for a while.
    CHECK(read(OpenView::Whole) && read(OpenView::Unsure));
    own::forget_open();
    CHECK(!read(OpenView::Unsure) && read(OpenView::Whole));
    start();
    // The same where solid things were in the view before.
    CHECK(read(OpenView::Unsure, 7, false, false, 1) && read(OpenView::Unsure));
    // A cut, a view that starts anew, another view, and one that nobody knows.
    CHECK(!read(OpenView::Unsure, 7, true) && !read(OpenView::Unsure));
    CHECK(read(OpenView::Whole, 7, true) && read(OpenView::Unsure));
    CHECK(!read(OpenView::Unsure, 7, false, true) && !read(OpenView::Unsure));
    CHECK(read(OpenView::Whole) && !read(OpenView::Unsure, 8) && !read(OpenView::Unsure));
    CHECK(read(OpenView::Whole, 0) && !read(OpenView::Unsure, 0));
    // The cut came with a scene that was lost.
    for (const bool cut : {false, true}) {
        CHECK(read(OpenView::Whole));
        own::FrameScene of_graph, *before = own::scene_of_graph(&of_graph);
        auto marks = std::make_shared<own::Scene>();
        marks->view_id = 7;
        marks->cut = cut;
        own::publish_lost(marks);
        own::scene_of_graph(before);
        own::marks_drawn([&] { own::FrameScene f; f.world = marks; f.order = of_graph.order; return f; }());
        CHECK_EQ(read(OpenView::Unsure), !cut);
    }
    // For long: a line in the log, and not one for each picture.
    start();
    CHECK(read(OpenView::Whole));
    int lines = 0;
    log_set_sink([](LogLevel, const char* line, void* user) { *static_cast<int*>(user) += std::strstr(line, "is ours although a part of it was not read") != nullptr; }, &lines);
    for (int i = 0; i < 400; ++i) CHECK(read(OpenView::Unsure));
    log_set_sink(nullptr, nullptr);
    CHECK_EQ(lines, 1);
    start();
}

NXTEST(character_colors) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 0, 255, 255, 255, 128}));
    REQUIRE(rig.paint(2, {255, 0, 0, 255, 0, 255, 0, 255}));
    // Hair reads metal, gloss and occlusion from RGB. Use nonmetallic,
    // unoccluded hair, once with coverage and once fully opaque.
    REQUIRE(rig.paint(3, {0, 0, 255, 0, 0, 0, 255, 128}));
    REQUIRE(rig.paint(4, {0, 0, 255, 255, 0, 0, 255, 255}));
    REQUIRE(rig.paint(5, {255, 255, 255, 255, 255, 255, 255, 255}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->materials.resize(1);  // character material zero starts after this
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.75f, -0.75f), bone(0.25f, -0.75f)};
    data->materials.resize(2);
    for (auto& m : data->materials) m.layers[0].color = 1;
    data->colors.resize(2);
    auto& cloth = data->colors[0];
    cloth.kind = own::CharacterColors::Kind::Cloth;
    cloth.mask = 2;
    cloth.colors[0][2] = cloth.colors[1][0] = 1;
    data->materials[1].layers[0].color = 3;
    auto& hair = data->colors[1];
    hair.kind = own::CharacterColors::Kind::Hair;
    hair.tint[0] = hair.tint[2] = 0;
    data->meshes = {{skin, {0, 1}, 0}, {skin, {1, 1}, 1}};
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto pixel = [&](int x) { return pixels.data() + 4 * (16 * kSize + x); };
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().draws, 2u);
    CHECK_EQ(rig.own_renderer.stats().materials, 3u);
    CHECK_EQ(rig.own_renderer.stats().textures, 3u);
    CHECK(pixel(12)[2] > pixel(12)[0] && pixel(20)[0] > pixel(20)[2]);
    CHECK(pixel(44)[1] > pixel(44)[0]);
    // The opaque hair's second texel is half shaded. Its alpha says how much, and never where there is none: hair has no holes, whatever its
    // material says. Cloth has.
    hair.ramp = 1;
    REQUIRE(rig.draw(scene, pixels));
    const auto shaded = pixel(52)[1];
    data->materials[1].cut_out = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(52)[1], shaded);
    CHECK(std::memcmp(pixel(44), pixel(0), 3) != 0);
    hair.ramp = 0;
    data->materials[0].cut_out = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::memcmp(pixel(12), pixel(0), 3) == 0 && std::memcmp(pixel(20), pixel(0), 3) != 0);
    data->materials[0].cut_out = false;

    // In the portrait part of the face atlas the green mask replaces the base, elsewhere the painted colour stays.
    auto& face = data->colors[0];
    face.kind = own::CharacterColors::Kind::Face;
    face.colors[1][3] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[0] > pixel(20)[1]);
    CHECK(pixels[4 * (22 * kSize + 20) + 1] > pixel(20)[1]);

    // A skin ramp modulates the lit surface. Here the up-facing square reads its green half.
    face.kind = own::CharacterColors::Kind::Skin;
    face.ramp = 2;
    auto light = std::make_shared<own::Light>();
    light->shadow_strength = 0;
    // Isolate the ramp from the dome, which bypasses it.
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0;
    scene.light = light;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[1] > pixel(20)[0] && pixel(20)[1] > pixel(20)[2]);
    const int before = pixel(20)[2];
    own::LocalLight lamp;
    lamp.position[1] = 0.5f;
    lamp.radius = 3;
    lamp.color[2] = 4;
    light->local.push_back(lamp);
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[2] > before + 50);   // even a green skin ramp receives blue light
    light->local[0].gains[1] = 0;  // the same lamp can light only the ground
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(20)[2], before);
    light->local[0].gains[0] = 0;
    light->local[0].gains[1] = 1;  // or the people alone
    light->local[0].gains[2] = 0;  // and this one is only for the world's soft light
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[2] > before + 50);

    // Relative lamps use the same exposure conversion for people as for the world.
    // The partial share leaves a visible difference between exposures.
    auto& local = light->local[0];
    int last_blue = 0;
    for (float exposure : {1.0f, 4.0f}) {
        light->exposure = exposure;
        local.relative = 0.1f;
        local.color[2] = 0.08f;
        REQUIRE(rig.draw(scene, pixels));
        const int blue = pixel(20)[2];
        CHECK(blue > last_blue);
        last_blue = blue;
        if (exposure == 4) {
            // No effect meter. The relative lamp and the surface it lights
            // must keep the same estimate throughout a brief missing list.
            const auto held = pixels;
            scene.light.reset();
            for (int i = 0; i < 4; ++i) {
                REQUIRE(rig.draw(scene, pixels));
                CHECK(pixels == held);
                CHECK(!scene.light);
            }
            REQUIRE(rig.draw(scene, pixels));
            CHECK(pixels != held);
            scene.light = light;
            REQUIRE(rig.draw(scene, pixels));
            CHECK(pixels == held);
            scene.light.reset();
            world->cut = true;
            REQUIRE(rig.draw(scene, pixels));
            CHECK(pixels != held);
            world->cut = false;
            scene.light = light;
        }
        // Compare against an ordinary lamp with the same effective strength.
        local.color[2] *= 1 + local.relative * (100.0f * 1.44f / (own::kDomePi * exposure) - 1);
        local.relative = 0;
        REQUIRE(rig.draw(scene, pixels));
        CHECK(std::abs(pixel(20)[2] - blue) <= 1);
        local.color[2] = 0;
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel(20)[2] < blue);
    }
    light->exposure = 1;
    // At normal incidence an unattenuated lamp of strength pi gives the
    // same diffuse light as a unit dome. Compare below display saturation.
    // White alpha suppresses the painted sheen. With a sheen the lamp
    // and dome drive different highlight terms, even at equal diffuse power.
    data->materials[0].layers[0].color = 5;
    local.position[0] = -0.36f;
    local.position[1] = 1.0f;
    local.position[2] = 0.5f;
    local.radius = 16.0f;
    local.distance_scale = 0;
    local.color[2] = 0.125f * own::kDomePi;
    REQUIRE(rig.draw(scene, pixels));
    const int direct_blue = pixel(20)[2];
    light->local.clear();
    light->sky_color[2] = 0.125f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(direct_blue > before && std::abs(direct_blue - pixel(20)[2]) <= 2);
    light->sky_color[2] = 0;
    data->materials[0].layers[0].color = 1;

    // The soft backlighting of a point should disappear on a box.
    // A rectangle below this upward-facing surface still presents its area.
    data->light.distance[2] = data->light.shade[3] = 1;
    data->light.lamps = {0.125f, 0, 0.48f, 0};
    auto& source = light->local.emplace_back();
    source.position[0] = -0.36f;
    source.position[1] = -1.0f;
    source.position[2] = 0.5f;
    source.radius = 4;
    source.color[2] = own::kDomePi;
    source.direction[1] = 1;
    source.right[0] = 1;
    source.half_width = source.half_height = 1;
    REQUIRE(rig.draw(scene, pixels));
    const int backlit = pixel(20)[2];
    CHECK(backlit > before);
    source.kind = own::LocalKind::Box;
    source.box[0] = source.box[5] = source.box[10] = 1;
    source.box[11] = -1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(20)[2], before);
    source.kind = own::LocalKind::Rectangle;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[2] > backlit);
    data->light = {};
    light->local.clear();
    scene.light.reset();
    face.kind = own::CharacterColors::Kind::Cloth;
    face.ramp = 0;

    // Two translucent layers at the same depth. The smaller sort key goes first, regardless of submission order.
    data->materials[1].cut_out = false;
    for (auto& m : data->meshes) {
        m.blended = true;
        m.pose.first = 0;
    }
    data->meshes[0].depth = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[0] > pixel(20)[1] && pixel(20)[1] > 0);
    data->meshes[1].depth = 2;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20)[1] > pixel(20)[0] && pixel(20)[0] > 0);

    // The foremost cut-out must leave a hole in the depth prepass as well as the colour pass.
    data->meshes[1].pose.first = 1;
    data->meshes[1].depth_first = true;
    data->bones[1] = data->bones[0];
    data->bones[1].row[2][3] = 0.7f;
    data->materials[1].cut_out = true;
    data->materials[0].layers[0].color = 4;
    face.kind = own::CharacterColors::Kind::Hair;
    data->colors[1].kind = own::CharacterColors::Kind::Cloth;     // the only kind with holes
    face.tint[1] = face.tint[2] = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12)[0] > pixel(12)[1] && pixel(20)[1] > pixel(20)[0]);
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
}


// A 64-pixel weave across a 16-pixel patch. Each mip has its own colour.
// The left patch is cloth, the right is scenery using the same material.
NXTEST(character_weave) {
    CharacterRig rig;
    REQUIRE(rig.init());
    auto& img = rig.images[1];
    ImageDesc desc;
    desc.width = desc.height = 64;
    desc.mip_levels = 4;
    REQUIRE(rig.dev->create_image(desc, &img) == VK_SUCCESS);
    VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.maxLod = 3;
    rig.sampler = own::make_sampler(rig.dev->device(), sampler);
    REQUIRE(rig.sampler);
    REQUIRE(rig.dev->submit_once([&](VkCommandBuffer cb) {
        const auto image = img.image;
        VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.image = image;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, 1};
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.imageMemoryBarrierCount = 1;
        info.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cb, &info);
        for (uint32_t level = 0; level < 4; ++level) {
            VkClearColorValue color = {};
            color.float32[level == 1 ? 0 : level == 2 ? 2 : 1] = 1;
            color.float32[3] = level == 2 ? 0.45f : 1;
            VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, level, 1, 0, 1};
            vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        }
        barrier.srcStageMask = barrier.dstStageMask;
        barrier.srcAccessMask = barrier.dstAccessMask;
        barrier.oldLayout = barrier.newLayout;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        vkCmdPipelineBarrier2(cb, &info);
    }));
    pictures[1] = {img.view, rig.sampler, 1};
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->materials.resize(1);  // character material zero starts after this
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.75f, -0.75f), bone(0.25f, -0.75f)};
    data->materials.resize(2);
    for (auto& m : data->materials) m.layers[0].color = 1;
    data->colors.resize(2);
    data->colors[0].kind = own::CharacterColors::Kind::Cloth;
    data->meshes = {{skin, {0, 1}, 0}, {skin, {1, 1}, 1}};
    data->meshes[1].scenery = true;
    own::FrameScene scene;
    world->cut = true;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    for (const auto& smoothing : {own::Smoothing{}, own::Smoothing{render_status::Backend::Bilinear},
                                  own::Smoothing{render_status::Backend::Taau},
                                  own::Smoothing{render_status::Backend::Taau, {32, 32}}}) {
        REQUIRE(rig.draw(scene, pixels, false, smoothing));
        const auto* left = pixels.data() + 4 * (16 * kSize + 16);
        const auto* right = left + 4 * 32;
        if (smoothing.upscaler != render_status::Backend::Taau)
            CHECK(left[2] > left[0] && left[2] > left[1]);
        else
            CHECK(left[0] > left[1] && left[0] > left[2]);
        CHECK(right[2] > right[0] && right[2] > right[1]);
    }
    // From afar a hole is where the picture's level that is read there has less than a half.
    data->materials[0].cut_out = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::memcmp(&pixels[4 * (16 * kSize + 16)], &pixels[0], 3) == 0);
}

NXTEST(character_details) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {128, 128, 0, 255, 255, 128, 0, 255}));
    REQUIRE(rig.paint(3, {255, 0, 0, 255, 255, 0, 0, 255}));
    REQUIRE(rig.paint(4, {0, 0, 255, 255, 0, 0, 255, 255}));
    REQUIRE(rig.paint(5, {0, 0, 0, 255, 255, 0, 0, 255}));
    REQUIRE(rig.paint(6, {0, 255, 0, 255, 255, 0, 0, 255}, true));
    REQUIRE(rig.paint(7, {128, 128, 0, 255, 128, 128, 255, 255}));   // a flat scar in one picture on the right side, and a deep one without a share
    REQUIRE(rig.paint(8, {128, 128, 0, 255, 128, 128, 0, 0}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    const auto axis = [](uint32_t off) {
        return own::Attribute{kBase + off, sizeof(Square::vertices) - off, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    };
    g.normal = axis(offsetof(Vertex, normal));
    g.tangent = axis(offsetof(Vertex, up));
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.75f, -0.75f)};
    data->meshes = {{skin, {0, 1}, 0}};
    auto& layer = data->materials.emplace_back().layers[0];
    layer.color = 1;
    auto& c = data->colors.emplace_back();
    using Kind = own::CharacterColors::Kind;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto pixel = [&](int x, int y) { return pixels.data() + 4 * (y * kSize + x); };

    // Fold the right half away from the sun, first as a world skin and then as clothing.
    layer.normal = 2;
    for (auto kind : {Kind::Plain, Kind::Cloth}) {
        c.kind = kind;
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel(12, 16)[0] > pixel(20, 16)[0]);
    }
    const auto matte = pixel(12, 16)[0];
    layer.normal = 0;
    layer.surface = 3;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] < matte);
    // A metal banner uses the same reflection as the world's rigid meshes.
    const int armour = pixel(12, 16)[0];
    c.kind = Kind::Plain;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] > 0 && armour > 0);
    c.kind = Kind::Cloth;
    // The main mirror starts green. The room mirror is blue in its first
    // two levels and red in the last two. At the same low roughness a
    // metal banner reads level zero, armour reads two levels farther.
    auto room_light = std::make_shared<own::Light>();
    for (auto& v : room_light->sun_color) v = 0;
    for (unsigned i = 0; i < probes.size(); ++i) {
        ImageDesc desc;
        desc.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        desc.width = desc.height = 8;
        desc.mip_levels = 4;
        desc.array_layers = 6;
        desc.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        REQUIRE(rig.dev->create_image(desc, &probes[i]) == VK_SUCCESS);
        REQUIRE(rig.dev->submit_once([&](VkCommandBuffer cb) {
            const auto image = probes[i].image;
            VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.image = image;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, 6};
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            info.imageMemoryBarrierCount = 1;
            info.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cb, &info);
            for (unsigned level : {0u, 2u}) {
                VkClearColorValue color = {};
                color.float32[level == 0 ? 2 - i : 0] = 0.2f;
                const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, level, 2, 0, 6};
                vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
            }
            barrier.srcStageMask = barrier.dstStageMask;
            barrier.srcAccessMask = barrier.dstAccessMask;
            barrier.oldLayout = barrier.newLayout;
            barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            vkCmdPipelineBarrier2(cb, &info);
        }));
    }
    room_light->irradiance = 1;
    room_light->surroundings.mirrored = 2;
    room_light->surroundings.count = 1;
    auto& box = room_light->surroundings.boxes[0];
    for (auto& h : box.half) h = 2;
    box.diffuse = 2;
    box.mirrored = 1;
    box.weight[0] = 0;
    layer.surface = 1;  // white has full metal and gloss, so roughness starts at its minimum
    scene.light = room_light;
    data->materials[0].indoors = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    data->materials[0].indoors = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] > pixel(12, 16)[2]);
    c.kind = Kind::Plain;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[2] > pixel(12, 16)[0]);
    c.kind = Kind::Cloth;
    scene.light = std::make_shared<own::Light>();
    data->materials[0].indoors = 0.5f;
    // The fully lit slice is green. The second slice is red.
    c.volume = 6;
    c.features = own::CharacterColors::VolumeRamp;
    layer.surface = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    // A flat picture in its place counts for every slice: red, then blue. The surroundings add some of every colour.
    for (const uint64_t flat : {3, 4}) {
        c.volume = flat;
        REQUIRE(rig.draw(scene, pixels));
        const int full = pixel(12, 16)[flat == 3 ? 0 : 2], rest = pixel(12, 16)[flat == 3 ? 2 : 0];
        std::printf("    flat ramp: %d, and %d of the other colour\n", full, rest);
        CHECK(full > rest + 40);
        CHECK_EQ(rig.own_renderer.stats().textures_missing, 0u);
    }
    c.volume = 98;      // neither: it is missing
    REQUIRE(rig.draw(scene, pixels));
    CHECK(rig.own_renderer.stats().textures_missing > 0);
    layer.surface = 0;

    c = {};
    c.kind = Kind::Skin;
    c.features = own::CharacterColors::BodyArt;
    c.markings = 5;
    c.dyes[0][0] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(20, 16)[1]);
    c = {};

    // Scars and tattoos, on the right side only.
    c.kind = Kind::Skin;
    REQUIRE(rig.draw(scene, pixels));
    const int bare = pixel(20, 16)[1];
    c.scar = 7;
    c.scar_color[0] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] == bare && pixel(20, 16)[1] < bare / 2 && pixel(20, 16)[0] > pixel(20, 16)[1]);
    c.scar = 8;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] == bare && pixel(20, 16)[1] < bare && pixel(20, 16)[0] == pixel(20, 16)[1]);
    c.scar = 5;                                    // share and depth in one picture, the normal in another
    c.scar_normal = 7;
    REQUIRE(rig.draw(scene, pixels));
    const int flat = pixel(20, 16)[0];
    CHECK(flat > pixel(20, 16)[1]);
    c.scar_normal = 2;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20, 16)[0] != flat);
    c.scar_normal = 99;                            // it is not there: no scar
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(20, 16)[1], bare);
    c.scar = c.scar_normal = 0;
    c.tattoo = 5;
    c.tattoo_color[2] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] == bare && pixel(20, 16)[2] > 2 * pixel(20, 16)[1]);
    c.kind = Kind::Face;                           // also where the face's features are painted
    c.ramp = c.feature_ramp = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20, 12)[2] > 2 * pixel(20, 12)[1] && pixel(20, 20)[2] > 2 * pixel(20, 20)[1]);
    c = {};

    // Only the brow region uses the second ramp.
    c.kind = Kind::Face;
    c.ramp = 3;
    c.feature_ramp = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 12)[0] > pixel(12, 12)[2]);
    CHECK(pixel(12, 20)[2] > pixel(12, 20)[0]);

    // Independent eye offsets select the same iris colour on both sides of the eye.
    layer.color = 4;
    data->meshes[0].skin.geometry.normal = g.tangent;
    c.kind = Kind::Eye;
    c.tint[1] = c.tint[2] = 0;
    c.colors[1][2] = c.colors[2][2] = c.colors[2][3] = 1;
    c.mask = 5;
    c.feature_ramp = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] > pixel(12, 16)[2] && pixel(20, 16)[2] > pixel(20, 16)[0]);
    c.detail[0] = -0.25f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20, 16)[0] > pixel(20, 16)[2]);

    const auto red = pixel(20, 16)[0];
    c.features = own::CharacterColors::ExtraEye;
    c.eye_detail = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(20, 16)[0] < red);
    // A black-to-red iris under uniform coverage moves with the gaze.
    // Its pigment stays put when only the glint clock advances.
    c.mask = 4;
    c.eye_detail = 5;
    REQUIRE(rig.draw(scene, pixels));
    const auto shifted = pixel(20, 16)[0];
    c.detail[0] = 0;
    REQUIRE(rig.draw(scene, pixels));
    const auto painted = pixel(20, 16)[0];
    CHECK(painted > shifted);
    data->time = 0.5f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(20, 16)[0], painted);
    data->time = 0;

    // With the sun and probe gone, only the blue hemisphere should colour the ramp.
    auto light = std::make_shared<own::Light>();
    scene.light = light;
    for (int i = 0; i < 3; ++i) light->sun_color[i] = light->sky_color[i] = light->ground_color[i] = 0;
    light->sky_color[2] = 1;
    data->meshes[0].skin.geometry.normal = g.normal;
    layer.color = 1;
    c = {};
    c.ramp = 1;
    for (auto kind : {Kind::Face, Kind::Skin, Kind::Brow, Kind::Hair}) {
        c.kind = kind;
        c.detail[0] = c.detail[1] = c.detail[2] = 1;
        layer.color = kind == Kind::Hair ? 4 : 1;  // no metal on hair
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel(12, 16)[2] > pixel(12, 16)[0]);
    }
    layer.color = 1;
    // Nails: where the vertices say so the skin takes on a second colour, as far as the material wants. Here they do so toward the lower edge.
    c = {};
    c.ramp = 1;
    c.kind = Kind::Skin;
    c.tint[2] = 0;
    c.colors[1][2] = 1;
    for (const float amount : {0.0f, 0.5f, 1.0f}) {
        c.colors[1][3] = amount;
        data->meshes[0].skin.edge = {};
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(pixel(12, 10)[2], 0);
        data->meshes[0].skin.edge = {kBase + offsetof(Vertex, bend), sizeof(Square::vertices) - offsetof(Vertex, bend), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UNORM};
        REQUIRE(rig.draw(scene, pixels));
        const int nail = pixel(12, 10)[2], wrist = pixel(12, 21)[2];
        std::printf("    nails of %.1f: %d, beside them %d\n", amount, nail, wrist);
        CHECK(amount > 0 ? nail > wrist + 40 : nail == 0);
    }
    data->meshes[0].skin.edge = {};
    c = {};
    // Even blue light isolates the height curve. The lower joint is
    // at the centre of row 12, the upper one 8 pixels above it.
    light->sky_color[2] = light->ground_color[2] = 0.25f;
    data->sun_weight = 0;
    c = {};
    c.detail[0] = -0.609375f;
    c.detail[1] = 1;
    c.detail[2] = 1;
    data->meshes[0].height_scale = 0.25f;
    for (auto kind : {Kind::Skin, Kind::Cloth}) {
        c.kind = kind;
        REQUIRE(rig.draw(scene, pixels));
        const int low = pixel(12, 12)[2], mid = pixel(12, 16)[2], high = pixel(12, 20)[2];
        CHECK(low > 0 && low < mid && mid < high);
        data->sun_weight = 1;
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(pixel(12, 12)[2], high);
        if (kind == Kind::Cloth) {
            data->meshes[0].blended = true;
            REQUIRE(rig.draw(scene, pixels));
            CHECK_EQ(pixel(12, 12)[2], low);
            data->meshes[0].blended = false;
        }
        data->sun_weight = 0;
    }
    c.kind = Kind::Face;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(12, 12)[2], pixel(12, 20)[2]);
    data->sun_weight = 1;
    data->meshes[0].height_scale = 1;
    c = {};
    c.kind = Kind::Hair;
    c.ramp = 1;
    light->sky_color[2] = light->ground_color[2] = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[2] == 0);

    // No world light remains. The character-only key and the follower
    // are independent, and a zero world key must not hide either one.
    c.kind = Kind::Skin;
    data->light.distance[2] = 1;
    data->light.shade[3] = 1;
    data->light.scales = {1, 1, 1, 1};
    data->light.key = {0, 1, 0, 1};
    data->light.key_color = {0, 0, 1, 2};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[2] > pixel(12, 16)[0]);
    data->light.key_color = {};
    data->light.actor = {1, 0, 0, 3};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] > pixel(12, 16)[2]);
    const auto follower = pixel(12, 16)[0];
    data->light.actor[3] = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(12, 16)[0], follower);
    // The ramp can arrive after the rest of the material. Both directional
    // modes still light the body while that texture is missing.
    c.ramp = 0;
    REQUIRE(rig.draw(scene, pixels));
    const auto plain = pixel(12, 16)[0];
    CHECK(plain > 0);
    data->light.actor[3] = 3;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(pixel(12, 16)[0], plain);
    c.ramp = 1;
    data->light.actor[3] = 4;
    // Hold the final exposure fixed across a cut. The CPU provides a
    // factor of one on the cut. The original picture meter leaves its
    // fourth float zero. Both must give exactly the same lit pigment.
    auto meter = std::make_shared<own::Effects>();
    meter->bloom.strength = 0;
    meter->exposure.automatic = true;
    meter->exposure.min_ev = meter->exposure.max_ev = 0;
    scene.effects = meter;
    world->cut = true;
    REQUIRE(rig.draw(scene, pixels));
    const auto on_cut = pixel(12, 16)[0];
    world->cut = false;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(on_cut > 0 && pixel(12, 16)[0] == on_cut);
    scene.effects.reset();
    data->light = {};
    c.kind = Kind::Hair;

    // With the scene black the skill flash still reaches paper white.
    data->light.offset[2] = 1;
    c.flash = 2;
    REQUIRE(rig.draw(scene, pixels));
    const auto flash_peak = pixel(12, 16)[0];
    CHECK(flash_peak > 0 && pixel(12, 16)[1] == flash_peak && pixel(12, 16)[2] == flash_peak);
    c.flash = 1.25f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] > 0 && pixel(12, 16)[0] < flash_peak);
    c.flash = 1;
    data->light = {};

    // Marked actors pulse in exposed units even without a light. A view-facing
    // surface, an inactive mask or an acted character receives no rim.
    data->rim_gain = 0.7f;
    c.rim[0] = 5;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[0] == 0);
    c.rim[1] = 1;
    data->time = 1.125f;  // quarter of the 4.5 second period
    REQUIRE(rig.draw(scene, pixels));
    const auto rim = pixel(12, 16)[1];
    CHECK(rim > 0 && pixel(12, 16)[2] > 0 && pixel(12, 16)[0] == 0);
    auto effects = std::make_shared<own::Effects>();
    scene.effects = effects;
    effects->bloom.strength = 0;
    effects->exposure.automatic = false;
    effects->exposure.fixed = 0.015625f;
    REQUIRE(rig.draw(scene, pixels));
    const int day = pixel(12, 16)[1];
    effects->exposure.fixed = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(day > 0 && std::abs(day - int(pixel(12, 16)[1])) <= 1);
    // Automatic metering starts with no GPU sample. The character must
    // still be marked on the cut and when the sample becomes available.
    effects->exposure.automatic = true;
    world->cut = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    world->cut = false;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    scene.effects.reset();
    data->time = 3.375f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] < rim);
    data->time = 0;
    c.rim[0] = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > 0 && pixel(12, 16)[0] == 0 && pixel(12, 16)[2] == 0);
    data->meshes[0].skin.geometry.normal = g.tangent;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_MSG(pixel(12, 16)[1] <= 2, std::to_string(pixel(12, 16)[1]));      // its normal is kept in 15 bits
    data->meshes[0].skin.geometry.normal = g.normal;
    c.rim[2] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] == 0);
    c = {};
    c.kind = Kind::Cloth;
    data->materials[0].glow[1] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[2]);

    scene.effects = effects;
    effects->exposure.automatic = false;
    effects->exposure.fixed = 0.015625f;
    REQUIRE(rig.draw(scene, pixels));
    const int glowing = pixel(12, 16)[1];
    effects->exposure.fixed = 4;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(glowing > 0 && std::abs(glowing - int(pixel(12, 16)[1])) <= 1);

    // A cloth banner has the same glow policy as a rigid sign. With no
    // measurement on the cut it stays dark. A fixed exposure is valid.
    c.kind = Kind::Plain;
    data->meshes[0].scenery = true;
    data->materials[0].glow_as_shown = true;
    effects->exposure.automatic = true;
    world->cut = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] == 0);
    world->cut = false;
    effects->exposure.automatic = false;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > 0);
    data->materials[0].glow_as_shown = false;
    data->meshes[0].scenery = false;
    c.kind = Kind::Cloth;
    scene.effects.reset();

    c.pulse[0] = 1;
    c.pulse[1] = -4;
    c.pulse[3] = 1;
    data->time = 0.25f;
    REQUIRE(rig.draw(scene, pixels));
    const auto peak = pixel(12, 16)[1];
    data->time = 0.75f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] < peak);
    c.pulse[0] = 0;

    // The left side of the noise field is below threshold, the right side keeps its glow.
    c.features = own::CharacterColors::Dissolve;
    c.dissolve[0] = 0.5f;
    c.dissolve[1] = c.dissolve[2] = 1;
    data->dissolve_noise = 5;
    data->meshes[0].skin.geometry.uv = {};  // projected on the unposed mesh
    c.edge[0] = 1;
    c.edge[3] = 0.1f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::memcmp(pixel(12, 16), pixel(0, 0), 3) == 0);
    CHECK(pixel(20, 16)[1] > pixel(20, 16)[2]);
    // The radial front has reached the right-hand pixel only. Edge colour
    // never adds red, even in a black pixel of the noise pattern.
    c.dissolve[0] = 1;
    c.radial = 1;
    c.dissolve[3] = 0.25f;
    c.sphere[0] = -0.375f;
    c.sphere[1] = -0.5f;
    c.sphere[2] = 0.5f;
    c.sphere[3] = 0.1f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    CHECK(std::memcmp(pixel(20, 16), pixel(0, 0), 3) == 0);
    // The radial switch is separate from the width. At zero width
    // only the inside disappears, even without a projection normal.
    c.dissolve[3] = 0;
    data->meshes[0].skin.geometry.normal = {};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel(12, 16)[1] > pixel(12, 16)[0]);
    CHECK(std::memcmp(pixel(20, 16), pixel(0, 0), 3) == 0);
    data->meshes[0].skin.geometry.normal = g.normal;
    data->meshes[0].skin.geometry.uv = g.uv;
    c.features = 0;
    data->dissolve_noise = 0;

    // A fading outfit covers half a dither cell. Unknown material kinds are skipped.
    c.coverage = 0.5f;
    REQUIRE(rig.draw(scene, pixels));
    unsigned lit = 0;
    for (int y = 12; y < 16; ++y)
        for (int x = 12; x < 16; ++x)
            if (std::memcmp(pixel(x, y), pixel(0, 0), 3) != 0) ++lit;
    CHECK_EQ(lit, 8u);
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
    // In a picture twice as large as the game's a dot is twice as large: four pixels.
    world->width = world->height = kSize / 2;
    REQUIRE(rig.draw(scene, pixels));
    for (int y = 12; y < 20; ++y)
        for (int x = 12; x < 20; ++x)
            CHECK((std::memcmp(pixel(x, y), pixel(0, 0), 3) != 0) == (x / 4 == y / 4));
    world->width = world->height = 0;
    // Missing colours have the same visible address tint as an unreadable material.
    scene.light.reset();
    c.features = own::CharacterColors::Missing;
    data->meshes[0].pose.material = 123;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
    lit = 0;
    for (int y = 12; y < 16; ++y)
        for (int x = 12; x < 16; ++x)
            if (std::memcmp(pixel(x, y), pixel(0, 0), 3) != 0) ++lit;
    CHECK_EQ(lit, 8u);
    c.coverage = 1.0f;
    REQUIRE(rig.draw(scene, pixels));
    std::array<uint8_t, 3> tint;
    std::memcpy(tint.data(), pixel(12, 16), tint.size());
    CHECK(std::memcmp(tint.data(), pixel(0, 0), tint.size()) != 0);
    data->meshes[0].material_index = own::kNoMaterial;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::memcmp(tint.data(), pixel(12, 16), tint.size()) == 0);
    data->meshes[0].material_index = 0;
    c.features = 0;
    c.kind = Kind::Unknown;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().dropped, 1u);
    CHECK(std::memcmp(pixel(12, 16), pixel(0, 0), 3) == 0);
    scene.characters.reset();
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
}

// Most people have none of the looks that few have, and get a program without these, one for each kind of part. It has to give what the one for all gives, which is also there for
// a rectangle that shines: here one without light. And whatever the small one leaves out is drawn by the one for all.
NXTEST(common_people_have_their_own_program) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {200, 90, 60, 255, 60, 140, 220, 255}));       // colour
    REQUIRE(rig.paint(2, {60, 200, 200, 255, 220, 90, 128, 255}));      // metal or shares, smooth, dark corners
    REQUIRE(rig.paint(3, {255, 40, 90, 128, 30, 200, 160, 255}));       // what is dyed or made up
    REQUIRE(rig.paint(4, {250, 200, 180, 255, 90, 40, 60, 255}));       // a ramp
    REQUIRE(rig.paint(5, {0, 0, 0, 255, 255, 255, 255, 255}));          // noise
    REQUIRE(rig.paint(6, {40, 200, 60, 255, 220, 60, 40, 255}, true));  // the ramp of cloth
    REQUIRE(rig.paint(7, {204, 128, 255, 255, 204, 128, 255, 255}));    // a scar
    Square square;
    for (auto& v : square.vertices) v.normal = 150u | 40u << 10 | (static_cast<uint32_t>(-480) & 1023u) << 20;   // aslant to the eye
    rig.dev->wait_idle();
    std::memcpy(square_buffer.mapped, &square, sizeof square);
    rig.dev->flush_buffer(square_buffer);
    own::Skin skin;
    auto& g = skin.geometry;
    const auto axis = [](uint32_t off, uint32_t format) { return own::Attribute{kBase + off, sizeof(Square::vertices) - off, sizeof(Vertex), format}; };
    g.position = axis(0, VK_FORMAT_R32G32B32_SFLOAT);
    g.uv = axis(0, VK_FORMAT_R32G32_SFLOAT);
    g.uv2 = axis(0, VK_FORMAT_R32G32_SFLOAT);
    g.normal = axis(offsetof(Vertex, normal), VK_FORMAT_A2B10G10R10_SNORM_PACK32);
    g.tangent = axis(offsetof(Vertex, along), VK_FORMAT_R8G8B8A8_SNORM);
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});    // aside: without any world there is no picture
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 1.2f, light->sun_color[i] = 3.2f + 0.8f * static_cast<float>(i);
    light->sun_direction[0] = 0.6f, light->sun_direction[1] = 0, light->sun_direction[2] = -0.8f;
    auto& lamp = light->local.emplace_back();
    lamp.position[2] = -1;
    lamp.radius = 4;
    lamp.color[1] = 0.3f;
    const own::LocalLight round = lamp;
    const auto ordinary = std::make_shared<own::Light>(*light);
    const auto rectangle = std::make_shared<own::Light>(*light);
    rectangle->local.emplace_back().kind = own::LocalKind::Rectangle;
    auto effects = std::make_shared<own::Effects>();
    effects->bloom.strength = 0;
    effects->exposure.automatic = false;
    effects->exposure.fixed = 1;
    effects->time_back.progress = 0.5f;          // it asks for the mask of people, and turns light and dark round on them
    effects->time_back.wash = 0;
    own::FrameScene scene;
    scene.world = world;
    scene.effects = effects;
    using Pixels = std::vector<uint8_t>;
    using Colors = own::CharacterColors;
    using Kind = Colors::Kind;
    std::shared_ptr<own::Characters> data;
    const auto person = [&](Kind kind, bool painted) {
        data = std::make_shared<own::Characters>();
        data->meshes = {{skin, {0, 1}, 0}};
        data->bones = {{{{1.5f, 0, 0, -0.75f}, {0, 1.5f, 0, -0.75f}, {0, 0, 1, 0.5f}}}};
        data->time = 0.4f;
        auto& m = data->materials.emplace_back();
        auto& c = data->colors.emplace_back();
        c.kind = kind;
        if (painted) {
            m.layers[0].color = 1;
            m.layers[0].surface = 2;
            m.layers[0].normal = 2;
            c.mask = 3;
            c.ramp = c.feature_ramp = 4;
            c.volume = 6;
            c.features = Colors::VolumeRamp | Colors::BodyArt | Colors::Woven;
            c.markings = 3;
            data->cloth_grain = 5;
            c.weave[0] = 0.5f, c.weave[1] = 1;
            c.threads[0] = 0.6f, c.threads[1] = 0.3f;
            c.eye_glow = 0.2f;
            if (kind == Kind::Face || kind == Kind::Hair) c.detail[0] = 0.4f, c.detail[1] = 0.8f, c.detail[2] = 0.6f;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) c.dyes[i][j] = i == j ? 0.8f : 0.2f, c.colors[i][j] = i == j ? 0.3f : 0.7f;
            for (auto& row : c.colors) row[3] = 0.5f;
            c.head[1] = 0.5f, c.head[3] = 1;
            if (kind != Kind::Cloth) m.glow[2] = 0.1f;
        }
        scene.characters = data;
    };
    const auto draw = [&](bool all, Pixels& pixels) {
        scene.light = all ? rectangle : ordinary;
        return rig.draw(scene, pixels) && rig.draw(scene, pixels);
    };
    const auto common = [&] { return rig.own_renderer.stats().common_people; };
    Pixels small, all, last;
    for (const bool painted : {false, true})
        for (const Kind kind : {Kind::Skin, Kind::Cloth, Kind::Face, Kind::Hair, Kind::Eye, Kind::Brow}) {
            person(kind, painted);
            REQUIRE(draw(false, small));
            CHECK_EQ(common(), 1u);
            REQUIRE(draw(true, all));
            CHECK_EQ(common(), 0u);
            int most = 0, shown = 0, dark = 0;
            for (size_t i = 0; i < small.size(); ++i) most = std::max(most, std::abs(small[i] - all[i])), shown += i % 4 != 3 && small[i] != small[i % 4], dark += i % 4 != 3 && small[i] != small[i % 4] && small[i] < 230;
            std::printf("    kind %u%s: %d values shown, %d of them not close to white, at most %d apart\n", static_cast<uint32_t>(kind), painted ? ", painted" : "", shown, dark, most);
            CHECK_EQ(most, 0);
            CHECK(shown > 1000 && dark > 1000);
            if (painted) CHECK(small != last);           // each kind shows
            last = small;
        }
    // Two parts with the same skin are drawn together. Of different kinds they need the program that knows all kinds. The second hides the right half of
    // the first, so each has a side where only it can be seen.
    const auto shows = [&](const Pixels& p, uint32_t x) { return !std::equal(p.begin(), p.begin() + 3, p.begin() + 4 * (kSize / 2 * kSize + x)); };
    for (const bool both : {false, true}) {
        person(Kind::Skin, true);
        data->materials.push_back(data->materials[0]);
        data->colors.push_back(data->colors[0]);
        if (both) data->colors[1].kind = Kind::Cloth;
        data->meshes.push_back({skin, {1, 1}, 1});
        data->bones.push_back({{{1.5f, 0, 0, 0}, {0, 1.5f, 0, -0.75f}, {0, 0, 1, 0.6f}}});
        REQUIRE(draw(false, small));
        CHECK_EQ(common(), both ? 0u : 1u);
        REQUIRE(draw(true, all));
        CHECK(small == all);
        CHECK(shows(small, kSize / 4) && shows(small, kSize * 3 / 4));
        if (both) CHECK(small != last);
        last = small;
    }
    // Every one of these can be seen, so nobody who has it may be drawn without it.
    const auto rare = [&](const char* what, Kind kind, const std::function<void(Colors&, own::Material&)>& with, uint32_t commons = 0) {
        person(kind, true);
        REQUIRE(draw(false, small));
        CHECK_MSG(common() == 1, what);
        with(data->colors[0], data->materials[0]);
        REQUIRE(draw(false, all));
        CHECK_MSG(common() == commons, what);
        CHECK_MSG(all != small, what);
    };
    for (const uint32_t special : {1u, 2u, 3u}) rare("a special figure", Kind::Cloth, [&](Colors& c, own::Material&) { c.special = special; });
    rare("red eyes", Kind::Eye, [](Colors& c, own::Material&) { c.special = 1; });
    rare("a flash", Kind::Skin, [](Colors& c, own::Material&) { c.flash = 1.5f; });
    rare("a dark flash", Kind::Skin, [](Colors& c, own::Material&) { c.flash = 0.5f; });
    rare("one that fades", Kind::Hair, [](Colors& c, own::Material&) { c.coverage = 0.5f; });
    rare("one that has acted", Kind::Cloth, [&](Colors& c, own::Material&) { c.rim[2] = 1, data->acted_share = 1; });
    rare("matted hair", Kind::Hair, [](Colors& c, own::Material&) { c.hair_noise[0] = 4, c.hair_noise[1] = 1; });
    rare("a scar", Kind::Skin, [](Colors& c, own::Material&) { c.scar = 7, c.scar_color[0] = 1; });
    rare("a tattoo", Kind::Face, [](Colors& c, own::Material&) { c.tattoo = 1, c.tattoo_color[1] = 1; });
    rare("one that dissolves", Kind::Cloth, [&](Colors& c, own::Material&) {
        c.features |= Colors::Dissolve;
        c.dissolve[0] = 0.5f, c.dissolve[1] = c.dissolve[2] = 1, c.edge[3] = 0.1f;
        data->dissolve_noise = 5;
    });
    rare("the colour of a side", Kind::Cloth, [&](Colors& c, own::Material&) { c.rim[0] = 5, c.rim[1] = 1, c.rim[3] = 1, data->rim_gain = 0.7f; }, 1);   // it is laid over the picture
    rare("a missing material", Kind::Skin, [](Colors& c, own::Material&) { c.features = Colors::Missing; });
    rare("no known part", Kind::Skin, [](Colors& c, own::Material&) { c.kind = Kind::Plain; });
    rare("cloth that glows", Kind::Cloth, [](Colors&, own::Material& m) { m.glow[0] = 0.5f; });
    rare("a glow that pulses", Kind::Skin, [](Colors& c, own::Material&) { c.pulse[0] = 1, c.pulse[1] = -4, c.pulse[3] = 1; });
    for (const Kind kind : {Kind::Cloth, Kind::Skin})
        rare("layers", kind, [](Colors&, own::Material& m) {
            m.blend = own::Blend::Vertex;
            for (int i = 1; i < 3; ++i) m.layers[i].color = 5;
        });
    rare("no repeats", Kind::Cloth, [](Colors&, own::Material& m) { m.tiled = 1, m.tiling[0] = m.tiling[1] = 4; });
    // Light that few places have.
    person(Kind::Cloth, true);
    REQUIRE(draw(false, small));
    auto& shines = rectangle->local.back();
    shines = round;
    shines.kind = own::LocalKind::Rectangle;
    shines.color[0] = 5;
    shines.right[0] = 1;
    shines.direction[2] = 1;
    shines.half_width = shines.half_height = 0.5f;
    REQUIRE(draw(true, all));
    CHECK_EQ(common(), 0u);
    CHECK(all != small);
    ordinary->land.mask = 1;
    ordinary->land.scale[0] = ordinary->land.scale[1] = 0.1f;
    ordinary->land.way[1] = 1;
    for (int i = 0; i < 4; ++i) ordinary->land.strength[i] = 0.25f;   // the picture is not dark everywhere
    for (int i = 0; i < 3; ++i) ordinary->land.color[i] = 2, ordinary->land.around[i] = 0.5f;
    REQUIRE(draw(false, all));
    CHECK_EQ(common(), 0u);
    CHECK(all != small);
}

// Woven cloth has a grain of its own in its colour: soft on cloth, all of it on metal.
// Three kinds of figures that no other person looks like. Two have a glow at their edges in a colour as it is shown, one is made of light.
NXTEST(special_figures) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, normal);
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    // The camera is at zero and looks along +z.
    world->view_projection[0] = world->view_projection[5] = world->view_projection[14] = 1;
    world->view_projection[11] = 0.1f;
    world->draws.push_back({g});    // aside: without any world there is no picture
    world->instances.emplace_back().world[3] = 99;
    auto light = std::make_shared<own::Light>();
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{4, 0, 0, -2}, {0, 4, 0, -2}, {0, 0, 1, 4}}}};
    auto& material = data->materials.emplace_back();
    material.back_turns = 0;
    auto& c = data->colors.emplace_back();
    using Kind = own::CharacterColors::Kind;
    auto effects = std::make_shared<own::Effects>();
    effects->bloom.strength = 0;
    effects->exposure.automatic = false;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.effects = effects;
    scene.characters = data;
    using Pixels = std::vector<uint8_t>;
    // facing: the cosine between the normal and the way to the eye, in the middle of the picture.
    const auto face = [&](float facing) {
        const float side = std::sqrt(1 - facing * facing);
        const auto pack = [](float v) { return static_cast<uint32_t>(std::lround(v * 511)) & 1023u; };
        Square square;
        // The bone stretches the square four times sideways, which turns a normal towards the eye.
        const float x = 4 * side, length = std::hypot(x, facing);
        for (auto& v : square.vertices) v.normal = pack(x / length) | pack(-facing / length) << 20;
        rig.dev->wait_idle();
        std::memcpy(square_buffer.mapped, &square, sizeof square);
        rig.dev->flush_buffer(square_buffer);
        light->sun_direction[0] = side;
        light->sun_direction[1] = 0;
        light->sun_direction[2] = -facing;
    };
    const auto surroundings = [&](float sun, float sky, float exposure) {
        for (int i = 0; i < 3; ++i) light->sun_color[i] = sun, light->sky_color[i] = light->ground_color[i] = sky;
        effects->exposure.fixed = exposure;
    };
    const auto draw = [&](Kind kind, uint32_t special, float tint, std::array<float, 3> glow = {}) {
        c.kind = kind;
        c.special = special;
        for (float& t : c.tint) t = tint;
        for (int i = 0; i < 3; ++i) material.glow[i] = glow[i];
        material.layers[0].color = kind == Kind::Hair ? 0 : 1;   // for hair it would be metal and shine
        Pixels pixels;
        CHECK(rig.draw(scene, pixels));
        return pixels;
    };
    // The two columns beside the middle: each sees the surface from a little to its side.
    const auto middle = [](const Pixels& p) {
        const auto* at = p.data() + 4 * (32 * kSize + 31);
        return std::array<int, 3>{(at[0] + at[4] + 1) / 2, (at[1] + at[5] + 1) / 2, (at[2] + at[6] + 1) / 2};
    };
    const auto apart = [&](const Pixels& a, const Pixels& b) {
        int most = 0;
        for (int i = 0; i < 3; ++i) most = std::max(most, std::abs(middle(a)[i] - middle(b)[i]));
        return most;
    };
    // Black figures: all that is there is the glow, 0 where the surface looks at the eye, half and whole. A piece of cloth that glows by itself in
    // the same colour is the measure for it.
    struct { float facing, share; } steps[] = {{0.7f, 0}, {0.35f, 0.5f}, {0, 1}};
    const std::array<float, 3> violet = {0.2f, 0.1f, 0.8f}, pale = {0.4f, 0.5f, 0.8f};
    for (const auto& step : steps) {
        face(step.facing);
        for (const float exposure : {0.015625f, 4.0f}) {
            surroundings(3, 0.5f, exposure);
            for (const uint32_t special : {1u, 3u}) {
                auto glow = special == 1 ? violet : pale;
                for (float& v : glow) v *= step.share;
                const auto wanted = draw(Kind::Cloth, 0, 0, glow);
                for (const auto kind : {Kind::Cloth, Kind::Skin, Kind::Face, Kind::Hair, Kind::Brow}) {
                    const auto got = draw(kind, special, 0);
                    if (kind == Kind::Cloth)
                        std::printf("    %u at %.2f: %d %d %d, wanted %d %d %d\n", special, step.facing, middle(got)[0], middle(got)[1], middle(got)[2],
                                    middle(wanted)[0], middle(wanted)[1], middle(wanted)[2]);
                    CHECK(apart(got, wanted) <= 2);
                }
            }
            if (step.share > 0) CHECK(apart(draw(Kind::Cloth, 1, 0), draw(Kind::Cloth, 3, 0)) > 20);
        }
    }
    // Their light is that of anybody.
    face(0.7f);
    surroundings(1, 0.5f, 0.5f);
    CHECK(apart(draw(Kind::Skin, 1, 0.5f), draw(Kind::Skin, 0, 0.5f)) <= 1);

    // The first kind has eyes of its own, whatever colours its material names. They glow by four times their red, which is 0.2, then 0.008 in the
    // border of the iris, and 1 with a tenth of blue in the spot at its upper half. Where others have the white of the eye they are black. These are
    // colours of a picture, which the scene has in its own primaries. The glow of the cloth is in those already.
    rig.dev->wait_idle();
    REQUIRE(rig.paint(2, {77, 0, 0, 255, 77, 0, 0, 255}));       // 0.3: inside of the iris
    REQUIRE(rig.paint(3, {204, 0, 0, 255, 204, 0, 0, 255}));     // 0.8: its border
    REQUIRE(rig.paint(4, {128, 255, 255, 255, 128, 255, 255, 255}));
    face(1);
    c.feature_ramp = 1;
    c.eye_glow = 2;
    for (float& v : c.colors[0]) v = 1;
    for (float& v : c.colors[1]) v = 1;
    c.colors[2][2] = c.colors[2][3] = 1;
    struct { uint64_t iris; float gaze; bool painted; std::array<float, 3> glow; } eyes[] = {
        {2, -0.2f, false, {0.8f, 0, 0}}, {2, 0.2f, false, {4, 0, 0.4f}}, {3, -0.2f, false, {0.032f, 0, 0}}, {1, -0.2f, false, {}}, {2, -0.2f, true, {0.4016f, 0, 0}}};
    for (const auto& eye : eyes) {
        c.mask = eye.iris;
        c.colors[2][1] = eye.gaze;
        c.features = eye.painted ? own::CharacterColors::ExtraEye : 0;
        c.eye_detail = eye.painted ? 4 : 0;
        for (const float exposure : {0.015625f, 4.0f}) {
            surroundings(0, 0, exposure);
            const auto got = draw(Kind::Eye, 1, 0.5f), wanted = draw(Kind::Cloth, 0, 0, own::turned(own::to_working(effects->tone), eye.glow));
            std::printf("    eye %d at exposure %g: %d %d %d, wanted %d %d %d\n", static_cast<int>(&eye - eyes), exposure, middle(got)[0], middle(got)[1],
                        middle(got)[2], middle(wanted)[0], middle(wanted)[1], middle(wanted)[2]);
            CHECK(apart(got, wanted) <= 2);
        }
    }
    // No sun makes a glint in them. Seen from the side they have the violet of the whole figure.
    c.mask = 1;
    c.features = 0;
    surroundings(3, 0, 0.5f);
    CHECK(apart(draw(Kind::Eye, 1, 0.5f), draw(Kind::Cloth, 0, 0)) <= 1);
    face(0);
    CHECK(apart(draw(Kind::Eye, 1, 0.5f), draw(Kind::Cloth, 0, 0, violet)) <= 2);
    c = {};

    // The figure made of light: its colour times (3.2, 6.4, 16), at noon and at midnight.
    face(1);
    for (const float exposure : {0.015625f, 4.0f}) {
        surroundings(exposure < 1 ? 5 : 0.01f, 0.5f, exposure);
        const auto wanted = draw(Kind::Cloth, 0, 0, {0.64f, 1.28f, 3.2f});
        for (const auto kind : {Kind::Cloth, Kind::Skin, Kind::Face, Kind::Hair, Kind::Brow}) {
            const auto got = draw(kind, 2, 0.2f);
            std::printf("    2 at exposure %g: %d %d %d, wanted %d %d %d\n", exposure, middle(got)[0], middle(got)[1], middle(got)[2],
                        middle(wanted)[0], middle(wanted)[1], middle(wanted)[2]);
            CHECK(apart(got, wanted) <= 2);
        }
        CHECK(apart(draw(Kind::Cloth, 0, 0.2f), wanted) > 20);
    }
    // With the settings of people too nothing of the place reaches it: not its sun, nor the light from around, nor the one that follows the camera.
    data->light.shade[3] = 1;
    data->light.main = {0, 0, -1, 0};
    data->light.scales = {1, 1, 1, 1};
    data->light.distance = {0, 0, 1, 1};
    for (const auto kind : {Kind::Cloth, Kind::Skin, Kind::Hair}) {
        surroundings(0.01f, 0, 0.5f);
        data->light.actor = {};
        const auto night = draw(kind, 2, 0.05f);
        surroundings(5, 0.5f, 0.5f);
        data->light.actor = {1, 1, 1, 3};
        CHECK(apart(draw(kind, 2, 0.05f), night) <= 1);
        CHECK(apart(draw(kind, 0, 0.05f), night) > 20);
        CHECK(middle(night)[2] > middle(night)[0] + 20);
    }
    data->light.actor = {};
    // Its light comes from where that of anybody comes from: where the people of a place have a light of their own that counts, from there.
    const auto usual = draw(Kind::Cloth, 2, 0.05f);
    data->light.main = {0, 0, 1, 0};
    CHECK(apart(draw(Kind::Cloth, 2, 0.05f), usual) > 10);
    data->light.key = {0, 0, -1, 0};
    data->light.key_color = {0, 0, 0, 0.5f};
    data->light.offset[3] = 0;
    data->sun_weight = 0;                                     // inside, where the place's own does not arrive
    CHECK(apart(draw(Kind::Cloth, 2, 0.05f), usual) <= 1);
    data->sun_weight = 1;
    CHECK(apart(draw(Kind::Cloth, 2, 0.05f), usual) > 10);
    data->light.key[3] = 1;                                   // for all of them
    CHECK(apart(draw(Kind::Cloth, 2, 0.05f), usual) <= 1);
    data->light.key = data->light.key_color = {};
    data->light.main = {0, 0, -1, 0};

    data->light.shade[3] = 0;
    // Near the feet a black one shines by (0.24, 0.48, 1.2): 0.075 of its light. Inside, or anywhere if one sees through it.
    c.detail[0] = 100;
    c.detail[1] = c.detail[2] = 1;
    data->sun_weight = 0;
    const auto feet = draw(Kind::Cloth, 0, 0, {0.24f, 0.48f, 1.2f});
    for (const auto kind : {Kind::Cloth, Kind::Skin}) CHECK(apart(draw(kind, 2, 0), feet) <= 2);
    data->sun_weight = 1;
    for (const auto kind : {Kind::Cloth, Kind::Skin}) CHECK(middle(draw(kind, 2, 0))[2] < 40);
    for (float& v : c.detail) v = 0;

    // Where a scene makes its people darker their own light goes with them.
    const auto half = draw(Kind::Cloth, 0, 0, {0.32f, 0.64f, 1.6f});
    const auto full = draw(Kind::Cloth, 2, 0.2f);
    effects->exposure.people.on = true;
    effects->exposure.people.offset = 1;
    CHECK(apart(draw(Kind::Cloth, 2, 0.2f), half) <= 2 && apart(full, half) > 10);
    CHECK(apart(draw(Kind::Cloth, 0, 0, {0.64f, 1.28f, 3.2f}), half) <= 2);
    effects->exposure.people = {};

    // Of four by four of the game's pixels four are holes, in the line round it too. In the second and the fourth row the first and the third.
    const auto holes = [&](const Pixels& p, int size) {
        for (int y = 24; y < 40; ++y)
            for (int x = 24; x < 40; ++x) {
                const bool open = !std::memcmp(&p[4 * (y * kSize + x)], &p[0], 3);
                const int row = y / size % 4, column = x / size % 4;
                if (open != ((row == 1 || row == 3) && (column == 0 || column == 2))) return false;
            }
        return true;
    };
    for (const bool line : {false, true}) {
        data->meshes[0].outline = line;
        data->meshes[0].skin.geometry.index_address = kBase + (line ? offsetof(Square, back) : offsetof(Square, indices));
        for (const int size : {1, 2}) {
            world->width = world->height = size == 1 ? 0 : kSize / size;
            for (const auto kind : {Kind::Cloth, Kind::Face, Kind::Hair}) CHECK(holes(draw(kind, 2, 0.2f), size));
        }
        world->width = world->height = 0;
    }
    // The line keeps the light that travels with the camera.
    data->light.shade[3] = 1;
    const auto line = draw(Kind::Cloth, 2, 0.2f);
    data->light.actor = {200, 200, 200, 1};
    CHECK(middle(draw(Kind::Cloth, 2, 0.2f))[0] > middle(line)[0] + 5);
    data->light.actor = {};
    // The outlines of the two others are nothing special.
    data->meshes[0].outline = true;
    CHECK(draw(Kind::Cloth, 1, 0.5f) == draw(Kind::Cloth, 0, 0.5f) && draw(Kind::Cloth, 3, 0.5f) == draw(Kind::Cloth, 0, 0.5f));
}

NXTEST(woven_cloth) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {0, 0, 0, 255, 255, 255, 255, 255}));         // the grain: dark on the left
    REQUIRE(rig.paint(3, {255, 0, 255, 255, 255, 0, 255, 255}));       // all metal and quite rough
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, normal);
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});    // aside: without any world there is no picture
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();   // the same from every side
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0.5f, light->sun_color[i] = 0;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    const own::Bone middle = {{{1, 0, 0, -0.5f}, {0, 1, 0, -0.5f}, {0, 0, 1, 0.5f}}};
    data->bones = {middle};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    using Color = own::CharacterColors;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    using Pixels = std::vector<uint8_t>;
    const auto draw = [&](float low, float high, float tint = 1, uint32_t features = Color::Woven, uint64_t picture = 2) {
        c.features = features;
        c.weave[0] = low;
        c.weave[1] = high;
        for (float& t : c.tint) t = tint;
        data->cloth_grain = picture;
        Pixels pixels;
        CHECK(rig.draw(scene, pixels));
        return pixels;
    };
    // The square covers 32 x 32 pixels, from (16, 16) on. Its picture is one half dark, one half bright.
    const auto at = [](const Pixels& p, int x) { return static_cast<int>(p[4 * (32 * kSize + x) + 1]); };
    c.kind = Color::Kind::Cloth;
    const auto even = draw(0, 1, 1, 0), half = draw(0, 1, 0.5f, 0), woven = draw(0, 1);
    CHECK(at(even, 18) > 100 && at(half, 18) < at(even, 18));
    // Cloth keeps half of its colour at the darkest, all of it at the brightest.
    std::printf("    grain: %d and %d, without %d, at half %d\n", at(woven, 18), at(woven, 45), at(even, 18), at(half, 18));
    CHECK(std::abs(at(woven, 18) - at(half, 18)) <= 1);
    CHECK(std::abs(at(woven, 45) - at(even, 45)) <= 1);
    CHECK(draw(1, 1) == even);
    CHECK(draw(0, 1, 1, Color::Woven, 0) == even);          // without its picture
    const auto flat = draw(0.5f, 0.5f);                      // a range without a width
    CHECK(std::abs(at(flat, 18) - at(half, 18)) <= 1 && std::abs(at(flat, 45) - at(half, 45)) <= 1);
    // The skin has the same numbers at hand, and is not touched.
    c.kind = Color::Kind::Skin;
    CHECK(draw(0, 1) == draw(0, 1, 1, 0));
    // An outline keeps the plain colour.
    c.kind = Color::Kind::Cloth;
    data->bones = {bone(2, 0), middle};   // the body itself is out of the picture
    data->meshes = {{skin, {0, 1}, 0}};
    const auto empty = draw(0, 1);
    own::Skin far_side = skin;
    far_side.geometry.index_address = kBase + offsetof(Square, back);
    data->meshes.push_back({far_side, {1, 1}, 0, false, true});
    const auto line = draw(0, 1);
    std::printf("    outline: %d and %d, without it %d\n", at(line, 18), at(line, 45), at(empty, 18));
    CHECK(std::abs(at(line, 18) - at(empty, 18)) > 20 && std::abs(at(line, 45) - at(empty, 45)) > 20);
    CHECK(line == draw(0, 1, 1, 0));
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {middle};
    // Metal loses all of it at the darkest. Only what it mirrors is left, and here that is nothing.
    data->materials[0].layers[0].surface = 3;
    const auto metal = draw(0, 1), plain = draw(0, 1, 1, 0);
    std::printf("    metal: %d and %d, without %d\n", at(metal, 18), at(metal, 45), at(plain, 18));
    CHECK(at(plain, 18) > 100 && at(metal, 18) < 8 && std::abs(at(metal, 45) - at(plain, 45)) <= 1);
    // With the settings of people metal goes no further than their limit, and neither does its grain: .3 of the colour is left at .4.
    data->light.shade[3] = 1;
    data->light.scales = {1, 1, 1, 1};
    data->light.key = {0, 0.8f, 0.6f, 1};       // metal has no colour of its own in light from all sides
    data->light.key_color = {1, 1, 1, 2};
    data->light.distance = {0, 0, 1, 0.4f};
    const auto bound = draw(0, 1), dim = draw(0, 1, 0.3f, 0), full = draw(0, 1, 1, 0);
    std::printf("    limited metal: %d and %d, without %d, at .3 %d\n", at(bound, 18), at(bound, 45), at(full, 18), at(dim, 18));
    CHECK(at(full, 18) > at(dim, 18) + 20 && std::abs(at(bound, 18) - at(dim, 18)) <= 1 && std::abs(at(bound, 45) - at(full, 45)) <= 1);
}

// The highlight of the sun on cloth, and that of the light that follows the camera. The surface looks straight at the eye and is black where it is not
// metal, so there is nothing else to see. How bright each has to be is calculated beforehand from the model that the game uses for it, for a light of 1.
// A white surface with the sun behind the camera, which shows its light and a hundredth more, must look the same under a light that is weaker by as much.
NXTEST(cloth_shines) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {0, 102, 255, 0, 0, 102, 255, 0}));       // metal, gloss, occlusion
    REQUIRE(rig.paint(3, {255, 102, 255, 0, 255, 102, 255, 0}));
    REQUIRE(rig.paint(4, {255, 51, 255, 0, 255, 51, 255, 0}));
    REQUIRE(rig.paint(5, {0, 0, 255, 0, 0, 0, 255, 0}));
    REQUIRE(rig.paint(6, {255, 64, 64, 255, 255, 64, 64, 255}));
    REQUIRE(rig.paint(7, {0, 0, 0, 0, 0, 0, 0, 0}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up), along = offsetof(Vertex, along);   // +z and +x
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.tangent = {kBase + along, sizeof(Square::vertices) - along, sizeof(Vertex), VK_FORMAT_R8G8B8A8_SNORM};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};   // from (0, 0, 2) towards -z
    std::memcpy(world->view_projection, camera, sizeof camera);
    own::Geometry plate = g;
    plate.tangent = {};
    world->draws.push_back({plate});
    auto& other = world->instances.emplace_back();
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    auto& layer = data->materials.emplace_back().layers[0];
    auto& c = data->colors.emplace_back();
    c.kind = own::CharacterColors::Kind::Cloth;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    using Rgb = std::array<int, 3>;
    using Ray = std::array<float, 3>;
    const Ray straight = {0, 0, 1}, beside = {0.7660444f, 0, 0.6427876f}, above = {0, 0.7660444f, 0.6427876f};   // the last two 50 degrees away
    const auto shown = [&](uint64_t color, uint64_t control, Ray paint, Ray ray, float strength) {
        layer.color = color;
        layer.surface = control;
        std::copy(paint.begin(), paint.end(), c.tint);
        std::copy(ray.begin(), ray.end(), light->sun_direction);
        for (float& v : light->sun_color) v = strength;
        if (data->light.shade[3] > 0) data->light.actor = {strength, strength, strength, data->light.actor[3]};
        CHECK(rig.draw(scene, pixels));
        const uint8_t* p = &pixels[4 * (32 * kSize + 32)];
        return Rgb{p[0], p[1], p[2]};
    };
    const auto near = [](const Rgb& a, const Rgb& b, int far) { return std::abs(a[0] - b[0]) <= far && std::abs(a[1] - b[1]) <= far && std::abs(a[2] - b[2]) <= far; };
    const auto compare = [&](const char* name, const Rgb& a, const Rgb& b) {
        std::printf("    %s: %d %d %d, has to be %d %d %d\n", name, a[0], a[1], a[2], b[0], b[1], b[2]);
        CHECK(near(a, b, 2));
    };
    other.world[3] = 50;                // out of the picture and out of the light
    const Ray white = {1, 1, 1}, black = {0, 0, 0};
    const float level = 0.3f;
    const Rgb as_bright = shown(1, 5, white, straight, level / 1.0109f), dark = shown(1, 2, black, straight, 0);
    REQUIRE(as_bright[0] > dark[0] + 60);

    // Rough cloth, .6. Its threads run up, so a sun above goes along them: there the highlight reaches further.
    c.threads[1] = 0.9f;
    compare("sun beside", shown(1, 2, black, beside, level / 0.01266f), as_bright);
    compare("sun above", shown(1, 2, black, above, level / 0.01892f), as_bright);
    std::swap(c.threads[0], c.threads[1]);
    compare("sun beside, turned threads", shown(1, 2, black, beside, level / 0.01892f), as_bright);
    c.threads[0] = 0;
    compare("sun above, no threads", shown(1, 2, black, above, level / 0.01266f), as_bright);
    c.threads[1] = 0.9f;
    // An eighth of it stays in the shadow. What throws it stands beside the picture's middle.
    const float aside[12] = {0.6f, 0, 0, 0.85f, 0, 0.6f, 0, -0.3f, 0, 0, 1, 0.9641814f};
    std::memcpy(other.world, aside, sizeof aside);
    compare("in the shadow", shown(1, 2, black, beside, level / 0.00158f), as_bright);
    other.world[3] = 50;
    // Land with a light of its own: the threads are the same there.
    const auto lit = [&](const Ray& ray, bool land) {
        const float unit = 100.0f * 1.44f / own::kDomePi * std::exp2(-14.6f), key[] = {1736.60f * unit, 978.95f * unit, 928.71f * unit};
        light->land = {};
        std::copy(ray.begin(), ray.end(), light->sun_direction);
        for (int i = 0; i < 3; ++i) light->sun_color[i] = land ? 0 : key[i];
        if (land) {
            auto& l = light->land;
            l.mask = 7;
            l.scale[0] = l.scale[1] = 0.5f;
            l.shift[0] = l.shift[1] = 1;
            l.strength[0] = 1;
            std::copy(ray.begin(), ray.end(), l.way);
            std::fill_n(l.color, 3, 1.0f);
            l.stops = 14.6f;
        }
        CHECK(rig.draw(scene, pixels));
        const uint8_t* p = &pixels[4 * (32 * kSize + 32)];
        return Rgb{p[0], p[1], p[2]};
    };
    const Rgb land_beside = lit(beside, true), land_above = lit(above, true);
    CHECK(land_above[0] > land_beside[0] + 8);
    compare("light of the land beside", land_beside, lit(beside, false));
    compare("light of the land above", land_above, lit(above, false));

    // Metal in red: below its limit the highlight is not there at all, here in green and blue. A crowd's has no limit but a second, narrow highlight.
    compare("red metal", shown(6, 3, white, straight, level / 2.33954f), shown(1, 5, {1, 0, 0}, straight, level));
    compare("metal", shown(1, 4, white, straight, level / 1.0994f), as_bright);
    c.crowd = true;
    compare("a crowd's metal", shown(1, 4, white, straight, level / 5.7438f), as_bright);
    c.crowd = false;

    // The light that follows the camera, once with all of its light and once with only the highlight.
    data->light.shade[3] = 1;
    data->light.scales = {0, 1, 1, 1};     // no sun
    data->light.distance = {0, 0, 1, 0.4f};
    data->light.actor[3] = 3;
    const Rgb followed = shown(1, 5, white, straight, level / 1.01f);
    REQUIRE(followed[0] > dark[0] + 60);
    data->light.actor[3] = 4;
    compare("following light", shown(1, 2, black, straight, level / 0.07716f), followed);
}

// What a lamp shows of itself in clothes and hair. The surface is black, so there is nothing but the highlight, and it looks straight at the eye and
// the lamp. There the usual model has a simple value. A white surface under a lamp that is weaker by as much must look the same.
NXTEST(lamps_shine) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {0, 128, 255, 0, 0, 128, 255, 0}));       // metal, gloss, occlusion
    REQUIRE(rig.paint(3, {0, 255, 255, 0, 0, 255, 255, 0}));
    REQUIRE(rig.paint(4, {0, 0, 255, 0, 0, 0, 255, 0}));
    REQUIRE(rig.paint(5, {255, 0, 255, 0, 255, 0, 255, 0}));
    REQUIRE(rig.paint(6, {0, 128, 128, 0, 0, 128, 128, 0}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);   // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    // From (0, 0, 2) towards -z, with the axis through the middle of a pixel: a narrow highlight is smaller than the way to the next one.
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;                                // out of the picture
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = light->sun_color[i] = 0;
    auto& lamp = light->local.emplace_back();
    lamp.position[2] = 1;
    lamp.radius = 1000;
    lamp.distance_scale = 0;                       // as strong from anywhere
    lamp.direction[2] = -1;
    lamp.right[0] = 1;
    lamp.half_width = lamp.half_height = 1;
    lamp.box[0] = lamp.box[5] = lamp.box[10] = 1;
    lamp.box[11] = -1;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    using Kind = own::CharacterColors::Kind;
    std::vector<uint8_t> pixels;
    const auto shown = [&](Kind kind, uint64_t gloss, float paint, float strength, own::LocalKind lamp_kind = own::LocalKind::Point) {
        c.kind = kind;
        for (float& t : c.tint) t = paint;
        data->materials[0].layers[0].color = kind == Kind::Hair ? gloss : 1;
        data->materials[0].layers[0].surface = gloss;
        lamp.kind = lamp_kind;
        for (float& v : lamp.color) v = strength;
        CHECK(rig.draw(scene, pixels));
        int most = 0;      // of the four in the middle, one is on the axis
        for (int at : {31 * 64 + 31, 31 * 64 + 32, 32 * 64 + 31, 32 * 64 + 32}) most = std::max(most, int(pixels[4 * at + 1]));
        return most;
    };
    // Of a surface that mirrors 4 of 100 parts straight on. White: 1/pi as well.
    const auto peak = [](float rough) { return std::min(0.04f / (4 * own::kDomePi * rough * rough * rough * rough), 16.0f); };
    const int none = shown(Kind::Cloth, 2, 0, 0);
    for (auto [gloss, rough] : {std::pair(2, 1 - 128 / 255.0f), std::pair(3, 0.045f)}) {
        const float strength = 0.3f / peak(rough);
        const int cloth = shown(Kind::Cloth, gloss, 0, strength), hair = shown(Kind::Hair, gloss, 0, strength);
        const int box = shown(Kind::Cloth, gloss, 0, strength, own::LocalKind::Box);
        const int rectangle = shown(Kind::Cloth, gloss, 0, strength, own::LocalKind::Rectangle);
        const int white = shown(Kind::Cloth, 4, 1, 0.3f / (1 / own::kDomePi + peak(1)));
        std::printf("    roughness %.3f: cloth %d, hair %d, box %d, rectangle %d, a white one as bright %d, dark %d\n", rough, cloth, hair, box, rectangle, white, none);
        CHECK(white > none + 60);
        CHECK(std::abs(cloth - white) <= 2 && std::abs(hair - white) <= 2 && std::abs(box - white) <= 2);
        CHECK_EQ(rectangle, none);
    }
    // A shining rectangle lights a figure by how large it is seen from there and whatever the angle: solid angle / pi x the fade from its middle.
    {
        const auto keep = lamp;
        const float white = 0.3f / (1 / own::kDomePi + peak(1));
        const int known = shown(Kind::Cloth, 4, 1, white);
        const auto window = [&](float x, float z, std::array<float, 3> out, float size, float range) {
            lamp.position[0] = x;
            lamp.position[2] = z;
            std::copy_n(out.begin(), 3, lamp.direction);
            lamp.right[0] = 0;
            lamp.right[1] = 1;
            lamp.half_width = lamp.half_height = size;
            lamp.radius = range;
            // Of a square seen from a place straight before its middle, all four sides are alike: 4 acos(-n.n') - 2 pi of the planes through them.
            const double d = std::sqrt(x * x + z * z), s = size / d, n = s * s / (1 + s * s), angle = 4 * std::acos(-n) - 2 * 3.14159265358979;
            const double q = d * d / (range * range), fade = 1 - q * q;
            const int got = shown(Kind::Cloth, 4, 1, static_cast<float>(0.3 / (angle / 3.14159265358979 * fade * fade)),
                                  own::LocalKind::Rectangle);
            std::printf("    a window at %.1f %.1f: %d for %d\n", x, z, got, known);
            CHECK(std::abs(got - known) <= 2);
        };
        window(0, 1, {0, 0, -1}, 0.5f, 4);
        window(0, 1, {0, 0, -1}, 0.5f, 1.2f);
        window(1.5f, 0.02f, {-1, 0, 0}, 0.4f, 4);                  // from the side: a point would hardly light it. On this side the pixel on the axis is the nearest
        lamp = keep;
    }
    // Rough white metal. It mirrors all light, but of that only .3069 comes straight back (the usual model, seen straight on, summed over all ways).
    // The rest bounces on between the bumps and is given back too, so the highlight is that much stronger.
    const float white = 0.3f / (1 / own::kDomePi + peak(1)), rough_metal = 1 / (4 * own::kDomePi) / 0.3069f;
    const int plain = shown(Kind::Cloth, 4, 1, white), metal = shown(Kind::Cloth, 5, 1, 0.3f / rough_metal);
    std::printf("    rough metal %d, a white one as bright %d\n", metal, plain);
    CHECK(std::abs(metal - plain) <= 2);
    // Painted occlusion holds back the light of a point, and not of a box. It counts where a place has settings for people.
    data->light.shade[3] = 1;
    data->light.scales = {1, 1, 1, 1};
    data->light.lamps = {0, 0, 1, 20};
    const float wide = 0.3f / peak(1 - 128 / 255.0f);
    const int open = shown(Kind::Hair, 2, 0, wide), half_open = shown(Kind::Hair, 2, 0, wide * 128 / 255);
    const int corner = shown(Kind::Hair, 6, 0, wide), corner_box = shown(Kind::Hair, 6, 0, wide, own::LocalKind::Box);
    std::printf("    in a corner %d, open at half the light %d, with a box %d, open %d\n", corner, half_open, corner_box, open);
    CHECK(open > half_open + 20 && std::abs(corner - half_open) <= 2 && std::abs(corner_box - open) <= 2);
    // All lamps together go no further than a limit. A scene that makes its people darker or brighter does so after it, so that is seen in the light of
    // a strong lamp as well.
    auto effects = std::make_shared<own::Effects>();
    effects->bloom.strength = 0;
    auto& place = effects->exposure;
    place.slope = place.people.slope = 0;
    place.bias = place.people.bias = std::log2(own::kExposureAtZero / own::light_scale(light));   // it is 1
    place.people.on = true;
    scene.effects = effects;
    const auto strong = [&](float limit, float darker) {
        data->light.lamps[3] = limit;
        place.people.offset = darker;
        return shown(Kind::Cloth, 4, 1, 100);
    };
    for (const float darker : {1.3f, 0.5f, -1.0f}) {
        const int got = strong(-2, darker), wanted = strong(-2 - darker, 0), same = strong(-2, 0);
        std::printf("    a strong lamp on people %.1f stops darker: %d for %d, without it %d\n", darker, got, wanted, same);
        CHECK(std::abs(got - wanted) <= 1 && std::abs(got - same) > 10);
    }
    scene.effects.reset();
    data->light = {};
    // To the side of the way that it mirrors there is hardly any of a narrow one left.
    lamp.position[0] = 1;
    CHECK(shown(Kind::Cloth, 3, 0, 1 / peak(0.045f)) <= none + 1);
    lamp.position[0] = 0;
    // An outline has none.
    data->bones = {{{{2, 0, 0, 9}, {0, 2, 0, -1}, {0, 0, 1, 0}}}, {{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    own::Skin far_side = skin;
    far_side.geometry.index_address = kBase + offsetof(Square, back);
    data->meshes = {{skin, {0, 1}, 0}, {far_side, {1, 1}, 0, false, true}};
    c.outline[3] = 0;
    const int line = shown(Kind::Cloth, 4, 1, white), black = shown(Kind::Cloth, 2, 0, 1 / peak(0.5f));
    std::printf("    outline: white %d, black %d, dark %d\n", line, black, none);
    CHECK(line > none + 20);
    CHECK_EQ(black, shown(Kind::Cloth, 2, 0, 0));
}

// People on land that lies in a light of its own (own::LandLight). They have fixed numbers for it.
NXTEST(people_on_land) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {0, 128, 255, 0, 0, 128, 255, 0}));       // metal, gloss, occlusion
    REQUIRE(rig.paint(4, {0, 0, 255, 0, 0, 0, 255, 0}));
    REQUIRE(rig.paint(5, {0, 0, 0, 0, 0, 0, 0, 0}));               // that land everywhere
    REQUIRE(rig.paint(8, {0, 0, 255, 255, 0, 0, 255, 255}));       // of hair: the colours by detail count in full
    REQUIRE(rig.paint(6, {0, 0, 0, 0, 255, 255, 255, 255}));       // on the left
    REQUIRE(rig.paint(7, {77, 255, 255, 255, 77, 255, 255, 255})); // inside of an iris
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);   // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;                 // out of the picture
    auto light = std::make_shared<own::Light>();
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    using Kind = own::CharacterColors::Kind;
    std::vector<uint8_t> pixels;
    using Seen = std::array<int, 3>;
    const auto shown = [&](Kind kind, float paint, uint64_t gloss, int x = 32) {
        c.kind = kind;
        for (float& t : c.tint) t = paint;
        data->materials[0].layers[0].color = kind == Kind::Hair ? gloss : 1;
        data->materials[0].layers[0].surface = gloss;
        CHECK(rig.draw(scene, pixels));
        const uint8_t* at = pixels.data() + 4 * (32 * 64 + x);
        return Seen{at[0], at[1], at[2]};
    };
    const auto near = [](Seen a, Seen b, int by) {
        const bool ok = std::abs(a[0] - b[0]) <= by && std::abs(a[1] - b[1]) <= by && std::abs(a[2] - b[2]) <= by;
        if (!ok) std::printf("      %d %d %d, not %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2]);
        return ok;
    };
    const float unit = 100.0f * 1.44f / own::kDomePi * std::exp2(-14.6f);
    const float key[] = {1736.60f * unit, 978.95f * unit, 928.71f * unit}, around[] = {10.75f * unit, 18.25f * unit, 88.0f * unit};
    // An ordinary sun straight above a dull thing, as strong as `share` of the one and all of the other.
    const auto day = [&](float share, float rest, float times = 1) {
        *light = {};
        light->shadow_strength = 0;
        for (int i = 0; i < 3; ++i) {
            light->sky_color[i] = light->ground_color[i] = 0;
            light->sun_direction[i] = i == 2 ? 1.0f : 0;
            light->sun_color[i] = (share * key[i] + rest * own::kDomePi * around[i]) * times;
        }
    };
    own::LandLight l;
    l.mask = 5;
    l.scale[0] = l.scale[1] = 0.5f;
    l.shift[0] = l.shift[1] = 1;
    std::fill_n(l.strength, 4, 1.0f);
    l.way[2] = 1;
    std::fill_n(l.color, 3, 5.0f);                                 // people do not go by it
    l.stops = 14.6f;
    const auto on_land = [&](float sun, float exposure) {
        day(sun, 0);
        light->exposure = exposure;
        light->land = l;
    };
    day(1, 1);
    const Seen front = shown(Kind::Skin, 0.1f, 4);
    CHECK(front[0] > front[2] + 5 && front[2] > 40);
    on_land(0, 1);
    CHECK(near(shown(Kind::Skin, 0.1f, 4), front, 1) && near(shown(Kind::Hair, 0.1f, 4), front, 1));
    // The hour changes nothing, nor do the lamps.
    on_land(20, 0.1f);
    auto& lamp = light->local.emplace_back();
    lamp.position[2] = 1;
    lamp.radius = 1000;
    std::fill_n(lamp.color, 3, 5.0f);
    CHECK(near(shown(Kind::Skin, 0.1f, 4), front, 1));
    // The solid parts of a crowd keep the ordinary light there, whatever they are. What is see-through, and everybody else, does not.
    for (const Kind kind : {Kind::Skin, Kind::Face, Kind::Hair, Kind::Eye, Kind::Brow, Kind::Cloth}) {
        const auto at = [&](bool crowd, bool land) {
            c.crowd = crowd;
            day(0.3f, 0);
            if (land) light->land = l;
            return shown(kind, 0.1f, 4);
        };
        const Seen usual = at(false, false), there = at(false, true), usual_crowd = at(true, false);
        CHECK(at(true, true) == usual_crowd);
        CHECK_MSG(std::abs(there[2] - usual[2]) > 10, std::to_string(static_cast<int>(kind)));
        data->meshes[0].blended = true;
        const Seen clear = at(true, false);
        CHECK(kind != Kind::Cloth || at(true, true) != clear);
        data->meshes[0].blended = false;
    }
    c.crowd = false;
    // From the side, and from behind: blue.
    day(0.6f, 1);
    const Seen side = shown(Kind::Skin, 0.1f, 4);
    day(0, 1);
    const Seen back = shown(Kind::Skin, 0.1f, 4);
    CHECK(back[2] > back[0] + 20);
    l.way[0] = 0.8f, l.way[2] = 0.6f;
    on_land(1, 1);
    CHECK(near(shown(Kind::Skin, 0.1f, 4), side, 1));
    l.way[0] = 0, l.way[2] = -1;
    on_land(1, 1);
    CHECK(near(shown(Kind::Skin, 0.1f, 4), back, 1));
    l.way[2] = 1;
    // Under a black cloud: the same blue. In clothes an eighth of the highlight is left.
    REQUIRE(rig.paint(3, {0, 0, 0, 255, 0, 0, 0, 255}));
    const auto clouded = [&] {
        light->cloud_mask[0] = light->cloud_mask[1] = 3;
        light->cloud_period[0] = light->cloud_period[1] = 10;
        light->cloud_amount = 1;
    };
    on_land(1, 1);
    clouded();
    CHECK(near(shown(Kind::Skin, 0.1f, 4), back, 1));
    const float rough = 1 - 128 / 255.0f, peak = 0.04f / (4 * rough * rough * rough * rough);   // times pi, straight on
    for (const float share : {1.0f, 0.125f}) {
        day(share * peak, 0);
        const Seen glossy = shown(Kind::Skin, 1, 4);
        on_land(0, 1);
        if (share < 1) clouded();
        CHECK(glossy[0] > 30 && near(shown(Kind::Cloth, 0, 2), glossy, 3));
    }
    // With a painted ramp a part of it stays in the shadow, and as much of it at night.
    c.ramp = c.feature_ramp = 1;
    data->shadow_strength = 0.4f;
    data->sun_weight = 0;
    day(0.4f, 1);
    const Seen shaded = shown(Kind::Skin, 0.1f, 4);
    on_land(0, 1);
    clouded();
    CHECK(shaded[0] > back[0] + 20 && near(shown(Kind::Skin, 0.1f, 4), shaded, 1));
    // The colours of a detail are not in it, nor is the shade of the eyelids: this ramp is black where they are.
    for (const Kind kind : {Kind::Hair, Kind::Brow, Kind::Face}) {
        c.mask = kind == Kind::Hair ? 0 : kind == Kind::Brow ? 8 : 1;   // a brow's picture says metal first: 8 has none
        std::fill_n(c.detail, 3, kind == Kind::Face ? 0.5f : 1.0f);
        on_land(0, 1);
        const Seen even = shown(kind, 0.1f, 8);
        c.detail[0] = 0.1f, c.detail[1] = 0.25f;
        CHECK(near(shown(kind, 0.1f, 8), even, 0));
        day(1, 1);
        const int tinted = shown(kind, 0.1f, 8)[0];
        std::printf("    kind %d: %d without the colours of a detail, %d with them by day\n", int(kind), even[0], tinted);
        CHECK(even[0] > 40 && tinted < even[0] - 20);
    }
    std::fill_n(c.detail, 4, 0.0f);
    c.mask = 7;
    c.ramp = c.feature_ramp = 6;
    on_land(0, 1);
    CHECK(near(shown(Kind::Eye, 0.1f, 4), front, 1));
    day(1, 1);
    CHECK(!near(shown(Kind::Eye, 0.1f, 4), front, 9));
    c.mask = c.ramp = c.feature_ramp = 0;
    data->shadow_strength = 1;
    data->sun_weight = 1;
    // A unit that has acted is as grey there as anywhere.
    c.rim[2] = data->acted_share = 1;
    for (const Kind kind : {Kind::Skin, Kind::Hair}) {
        day(1, 1);
        const Seen grey = shown(kind, 0.3f, 4);
        on_land(0, 1);
        CHECK(grey[0] > 20 && grey[0] - grey[2] < 5 && near(shown(kind, 0.3f, 4), grey, 1));
    }
    c.rim[2] = data->acted_share = 0;
    // The line round them keeps its ordinary light.
    auto& body = data->meshes[0];
    const auto front_side = body.skin.geometry.index_address;
    body.outline = true;
    body.skin.geometry.index_address = kBase + offsetof(Square, back);
    c.outline[3] = 0;
    day(0.3f, 0);
    const Seen line = shown(Kind::Skin, 0.3f, 4);
    light->land = l;
    CHECK(line[0] > 30 && near(shown(Kind::Skin, 0.3f, 4), line, 0));
    body.outline = false;
    body.skin.geometry.index_address = front_side;
    const Seen inside = shown(Kind::Skin, 0.3f, 4);
    light->land = {};
    CHECK(!near(inside, shown(Kind::Skin, 0.3f, 4), 20));             // that light is there
    // The border goes through them.
    l.mask = 6;
    on_land(0, 1);
    const Seen left = shown(Kind::Skin, 0.1f, 4, 22), right = shown(Kind::Skin, 0.1f, 4, 42);
    CHECK(near(left, front, 1) && near(right, {0, 0, 0}, 0));
}

// Matted hair: grains that darken the colour, stay on their lock, and end in their mean where they are finer than a pixel.
NXTEST(matted_hair) {
    CharacterRig rig;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, normal);
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});    // aside: without any world there is no picture
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();   // the same from every side, so that only the grains differ
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0.5f, light->sun_color[i] = 0;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->materials.emplace_back();
    auto& c = data->colors.emplace_back();
    using Kind = own::CharacterColors::Kind;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    using Pixels = std::vector<uint8_t>;
    // The square covers 32 x 32 pixels, from (left, 16) on.
    const auto draw = [&](own::Bone at, float grains, float share, Kind kind = Kind::Hair) {
        data->bones = {at};
        c.kind = kind;
        c.hair_noise[0] = grains;
        c.hair_noise[1] = share;
        Pixels pixels;
        CHECK(rig.draw(scene, pixels));
        return pixels;
    };
    const auto value = [](const Pixels& p, int x, int y) { return static_cast<int>(p[4 * (y * kSize + x) + 1]); };
    const auto place = [](float x) { return own::Bone{{{1, 0, 0, x}, {0, 1, 0, -0.5f}, {0, 0, 1, 0.5f}}}; };
    const auto middle = place(-0.5f);
    const auto smooth = draw(middle, 0, 0), half = draw(middle, 4, 0.5f), full = draw(middle, 4, 1), finer = draw(middle, 8, 1);
    CHECK(value(smooth, 32, 32) > 100);
    CHECK(draw(middle, 4, 0) == smooth);
    int least = 255, most = 0, other = 0;
    for (int y = 17; y < 47; ++y)
        for (int x = 17; x < 47; ++x) {
            CHECK(value(full, x, y) <= value(half, x, y) && value(half, x, y) <= value(smooth, x, y));
            least = std::min(least, value(full, x, y));
            most = std::max(most, value(full, x, y));
            other += std::abs(value(full, x, y) - value(finer, x, y)) > 8;
        }
    std::printf("    grains: %d to %d of %d, %d of 900 pixels differ at twice as many\n", least, most, value(smooth, 32, 32), other);
    CHECK(most - least > 40 && other > 300);
    // Moved by eight pixels, and turned by a quarter.
    const auto moved = draw(place(-0.25f), 4, 1);
    const auto turned = draw({{{0, -1, 0, 0.5f}, {1, 0, 0, -0.5f}, {0, 0, 1, 0.5f}}}, 4, 1);
    int off = 0;
    for (int y = 17; y < 47; ++y)
        for (int x = 17; x < 47; ++x) {
            off = std::max(off, std::abs(value(full, x, y) - value(moved, x + 8, y)));
            off = std::max(off, std::abs(value(full, x, y) - value(turned, 63 - y, x)));
        }
    std::printf("    moved and turned: %d apart at most\n", off);
    CHECK(off <= 2);
    // Far too fine to see: even, as dark as the mean, and no longer dependent on the number of grains.
    const auto far = draw(middle, 4096, 1), farther = draw(middle, 65536, 1);
    for (int y = 17; y < 47; ++y)
        for (int x = 17; x < 47; ++x) CHECK_EQ(value(far, x, y), value(far, 32, 32));
    CHECK(far == farther && value(far, 32, 32) < value(smooth, 32, 32) && value(far, 32, 32) > least && value(far, 32, 32) < most);
    // Pressed to four rows only the coarsest layer is left, 16 pixels to a cell. It has no step where one cell meets the next: along none of
    // the mesh's three axes, neither near zero nor out where its numbers are as large as those of the finest layer.
    for (int axis = 0; axis < 3; ++axis)
        for (const float out : {0.0f, 8000.0f}) {
            Square far_off;
            const int along = axis, across = (axis + 1) % 3, depth = (axis + 2) % 3;
            for (auto& v : far_off.vertices) {
                const float x = v.position[0] + out, y = v.position[1] + out, z = v.position[2];
                v.position[along] = x;
                v.position[across] = y;
                v.position[depth] = z;
            }
            rig.dev->wait_idle();
            std::memcpy(square_buffer.mapped, &far_off, sizeof far_off);
            rig.dev->flush_buffer(square_buffer);
            own::Bone back = {};
            back.row[0][along] = 2, back.row[0][3] = -1 - 2 * out;
            back.row[1][across] = 0.125f, back.row[1][3] = -0.0625f - 0.125f * out;
            back.row[2][depth] = 1, back.row[2][3] = 0.5f;
            const auto pressed = draw(back, 4, 1);
            int bend = 0, lowest = 255, highest = 0;
            for (int y = 30; y < 34; ++y)
                for (int x = 1; x < 63; ++x) {
                    const int v = value(pressed, x, y);
                    bend = std::max(bend, std::abs(value(pressed, x - 1, y) - 2 * v + value(pressed, x + 1, y)));
                    lowest = std::min(lowest, v);
                    highest = std::max(highest, v);
                }
            std::printf("    one layer along %c, %.0f from zero: %d to %d, bends by %d at most\n", "xyz"[axis], out, lowest, highest, bend);
            CHECK(lowest > 0 && highest - lowest > 20 && bend <= 6);
        }
    const Square square;
    rig.dev->wait_idle();
    std::memcpy(square_buffer.mapped, &square, sizeof square);
    rig.dev->flush_buffer(square_buffer);
    for (auto kind : {Kind::Skin, Kind::Cloth, Kind::Brow}) CHECK(draw(middle, 4, 1, kind) == draw(middle, 0, 0, kind));
    // An outline keeps the plain colour.
    own::Skin far_side = skin;
    far_side.geometry.index_address = kBase + offsetof(Square, back);
    data->meshes = {{skin, {0, 1}, 0}, {far_side, {1, 1}, 0, false, true}};
    const auto hull = [&](float share) {
        data->bones = {bone(2, 0), middle};   // the body itself is out of the picture
        c.kind = Kind::Hair;
        c.hair_noise[0] = 4;
        c.hair_noise[1] = share;
        Pixels pixels;
        CHECK(rig.draw(scene, pixels));
        return pixels;
    };
    const auto line = hull(1);
    CHECK(line == hull(0));
    data->meshes.pop_back();
    const int empty = value(hull(0), 32, 32);
    std::printf("    outline: %d, without it %d\n", value(line, 32, 32), empty);
    CHECK(std::abs(value(line, 32, 32) - empty) > 20);
}

NXTEST(character_outline) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 128, 255, 255, 255, 128}));
    const Box box;
    std::memcpy(square_buffer.mapped, &box, sizeof box);
    rig.dev->flush_buffer(square_buffer);
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Box::vertices), 12, VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = kBase + offsetof(Box, indices);
    g.index_count = 36;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 2;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    data->materials[0].layers[0].color = 1;
    data->colors.resize(1);
    auto& color = data->colors.front();
    color.kind = own::CharacterColors::Kind::Skin;
    color.tint[1] = color.tint[2] = 0;
    color.outline[2] = color.outline[3] = 1;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto pixel = [&](int x) { return pixels.data() + 4 * (32 * kSize + x); };
    std::array<uint8_t, 3> solid_rim = {};
    for (bool top : {false, true}) for (bool blend : {false, true}) for (float sign : {1.f, -1.f}) {
        color.two_sided = sign > 0;  // also exercise back-face culling on the reflected body
        // The hull projects four pixels beyond the box. Move it slightly closer so drawing its front
        // instead of its back will always turn the middle blue, even with strict depth comparison.
        data->bones = {bone(0, 0), bone(0, 0)};
        data->bones[0].row[0][0] *= sign;
        data->bones[0].row[2][3] = 0;
        data->bones[1].row[0][0] = sign * 0.625f;
        data->bones[1].row[1][1] = 0.625f;
        data->bones[1].row[2][3] = 0.04f;
        data->meshes = {{skin, {0, 1}, 0, blend}, {skin, {1, 1}, 0, blend, true}};
        data->meshes[0].depth_first = blend;   // as most cloth with a line has it: that hides the back of the hull
        REQUIRE(rig.draw(scene, pixels, top));
        // Compare the red body with the blue rim over the same sky. In the blended
        // case half the sky still shows through the body, but none through the rim. That
        // half is bluer than the whole rim, so blue tells the two apart only without it.
        CHECK(pixel(32)[0] > pixel(14)[0]);
        if (!blend) {
            CHECK(pixel(32)[2] < pixel(14)[2]);
            std::memcpy(solid_rim.data(), pixel(14), solid_rim.size());
        } else {
            CHECK(std::memcmp(solid_rim.data(), pixel(14), solid_rim.size()) == 0);
            for (int k : {1, 2}) CHECK(pixel(32)[k] > 20 && pixel(32)[k] + 20 < pixel(0)[k]);
        }
        CHECK(std::memcmp(pixel(14), pixel(0), 3) != 0);
        CHECK(std::memcmp(pixel(32), pixel(0), 3) != 0);
        CHECK_EQ(rig.own_renderer.stats().draws, blend ? 4u : 3u);
        CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
        // A cloth hull retains its outward normal even when its material normally turns back faces.
        color.kind = own::CharacterColors::Kind::Cloth;
        REQUIRE(rig.draw(scene, pixels, top));
        std::array<uint8_t, 3> rim;
        std::memcpy(rim.data(), pixel(14), rim.size());
        // The white skill flash belongs to the body, never the outline.
        color.flash = 2;
        REQUIRE(rig.draw(scene, pixels, top));
        CHECK(std::memcmp(rim.data(), pixel(14), rim.size()) == 0);
        color.flash = 1;
        data->materials[0].back_turns = false;
        REQUIRE(rig.draw(scene, pixels, top));
        CHECK(std::memcmp(rim.data(), pixel(14), rim.size()) == 0);
        data->materials[0].back_turns = true;
        color.kind = own::CharacterColors::Kind::Skin;
        REQUIRE(rig.draw(scene, pixels, top));

        // Removing the back and sides must not change the middle, even for half opacity.
        std::array<uint8_t, 3> center;
        std::memcpy(center.data(), pixel(32), center.size());
        color.outline[3] = 0;
        REQUIRE(rig.draw(scene, pixels, top));
        CHECK(pixel(14)[0] < center[0]);  // even the untinted hull receives 39 percent of the light
        color.outline[3] = 1;
        data->meshes.resize(1);
        data->meshes.front().skin.geometry.index_count = 6;
        REQUIRE(rig.draw(scene, pixels, top));
        CHECK(std::memcmp(center.data(), pixel(32), center.size()) == 0);
    }
}

// Cloth that one can see through lies on the finished scene: it has the fog by its own distance, what is behind it keeps its own.
// The world's solid things get their colour after the people ([gfx] own_world_depth_first). Somebody who stands halfway through a wall is seen where he is
// before it, and the wall where it is before him, as with the wall drawn at once.
NXTEST(people_before_the_lit_world) {
    struct Way {
        explicit Way(bool twice) { config_set("gfx", "own_world_depth_first", twice ? "true" : "false"); }
        ~Way() { config_set("gfx", "own_world_depth_first", "true"); }
    };
    std::vector<std::vector<uint8_t>> once;
    for (const bool twice : {false, true}) {
        const Way way(twice);
        CharacterRig rig;
        REQUIRE(rig.init());
        REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
        own::Skin skin;
        auto& g = skin.geometry;
        g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
        g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
        g.index_address = kBase + offsetof(Square, indices);
        g.index_count = 6;
        auto world = std::make_shared<own::Scene>();
        const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, 1, 0};   // at the origin, along +z
        std::copy_n(camera, 16, world->view_projection);
        const float wall[12] = {26, 0, 0, -13, 0, 26, 0, -13, 0, 0, 1, 6};              // fills the view, 6 m away
        std::copy_n(wall, 12, world->instances.emplace_back().world);
        world->draws.push_back({g, 0, 1});
        auto data = std::make_shared<own::Characters>();
        data->bones.push_back({{{16, 0, 0, -8}, {0, 6, 0, -3}, {5, 0, 1, 3.5f}}});       // on the left before the wall, on the right behind it
        data->materials.emplace_back().layers[0].color = 1;
        auto& c = data->colors.emplace_back();
        c.kind = own::CharacterColors::Kind::Cloth;
        c.two_sided = true;
        c.tint[0] = 0.8f;
        c.tint[1] = c.tint[2] = 0;
        auto& m = data->meshes.emplace_back();
        m.skin = skin;
        m.pose = {0, 1};
        m.material_index = 0;
        own::FrameScene scene;
        scene.world = world;
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        effects->sky.ramp = {{0.1f, 0.1f, 0.1f}, {0.1f, 0.1f, 0.1f}};
        scene.effects = effects;
        const auto show = [&] {
            std::vector<uint8_t> pixels;
            CHECK(rig.draw(scene, pixels));
            CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
            return pixels;
        };
        const auto differ = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t from, uint32_t to) {
            size_t n = 0;
            for (uint32_t y = 0; y < kSize; ++y)
                for (uint32_t x = from; x < to; ++x) n += !std::equal(&a[4 * (y * kSize + x)], &a[4 * (y * kSize + x)] + 4, &b[4 * (y * kSize + x)]);
            return n;
        };
        size_t i = 0;
        for (const bool corners : {false, true}) {
            world->surfaces = {};
            if (corners) world->surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
            scene.characters = nullptr;
            const auto empty = show();
            scene.characters = data;
            auto px = show();
            REQUIRE(px.size() == empty.size() && !px.empty());
            const auto at = [&](const std::vector<uint8_t>& p, uint32_t x) { return &p[4 * (kSize / 2 * kSize + x)]; };
            CHECK_MSG(differ(px, empty, 0, kSize) > 100, std::to_string(differ(px, empty, 0, kSize)) + " points, wall " + std::to_string(at(empty, 20)[0]) + " " + std::to_string(at(empty, 20)[1]) +
                      ", with him " + std::to_string(at(px, 20)[0]) + " " + std::to_string(at(px, 20)[1]));
            CHECK(differ(px, empty, 0, kSize) < kSize * kSize / 2);   // the rest of him is in the wall
            if (!twice) once.push_back(std::move(px));
            else CHECK_EQ(differ(px, once[i], 0, kSize), size_t{0});
            ++i;
        }
    }
}

// The game lays the light that marks a unit over the finished fog. Black fog, which only takes light, must not change it. Without the step for that the figure's
// own shader adds it before the fog, brighter by what the fog takes at the figure's head.
void mark_over_fog(bool step) {
    struct Refuse {
        explicit Refuse(bool on) { if (on) own::pipeline_result_for_test = [](const char* name) { return std::strcmp(name, "marks of units") ? VK_SUCCESS : VK_ERROR_UNKNOWN; }; }
        ~Refuse() { own::pipeline_result_for_test = nullptr; }
    } refuse(!step);
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    auto world = std::make_shared<own::Scene>();
    const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, 1, 0};   // at the origin, along +z
    std::copy_n(camera, 16, world->view_projection);
    auto data = std::make_shared<own::Characters>();
    data->bones.push_back({{{20, 0, 0, -10}, {0, 20, 0, -10}, {0, 0, 1, 5}}});          // fills the view, 5 m away
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    c.kind = own::CharacterColors::Kind::Cloth;
    c.two_sided = true;
    c.rim[1] = 1;
    c.head[2] = 5;
    data->rim_gain = 0.3f;
    auto& m = data->meshes.emplace_back();
    m.skin.geometry.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    m.skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    m.skin.geometry.index_address = kBase + offsetof(Square, indices);
    m.skin.geometry.index_count = 6;
    m.pose = {0, 1};
    m.material_index = 0;
    world->draws.push_back({m.skin.geometry});           // the scene must have something, out of the view
    auto& off = world->instances.emplace_back().world;
    off[0] = off[5] = off[10] = 1;
    off[3] = 1000;
    off[11] = 5;

    own::Effects clear;
    clear.exposure.automatic = false;
    clear.bloom.strength = 0;
    std::vector<own::Effects> fogs(5, clear);
    const own::Ramp black = {{0, 0, 0}, {0, 0, 0}};
    for (const int i : {0, 2}) {                 // half of it by the way
        fogs[i].fog.ramp = black;
        fogs[i].fog.end = 10;
    }
    for (const int i : {1, 2}) {                 // low: complete at this height, but never more than .6, and it darkens what it covers
        auto& low = fogs[i].height_fog;
        low.ramp = black;
        low.full = 100;
        low.none = 101;
        low.end = 10;
        low.most = 0.6f;
        low.brightness = 0.7f;
        for (int k = 0; k < 32; ++k) low.curve[k] = static_cast<float>(k) / 31;
    }
    fogs[3].fog = fogs[0].fog;                   // in a box, whose air takes the place of the other
    fogs[3].fog.box.on = true;
    for (float& half : fogs[3].fog.box.half) half = 100;
    fogs[3].fog.box.end = 7;
    fogs[4].height_fog = fogs[1].height_fog;     // low, but the ground is above it
    fogs[4].height_fog.full = -3;
    fogs[4].height_fog.none = -2;
    auto night = std::make_shared<own::Light>();   // the figure itself is black
    for (int i = 0; i < 3; ++i) night->sun_color[i] = night->sky_color[i] = night->ground_color[i] = 0;
    const auto middle = [&](const own::Effects& e) {
        own::FrameScene scene;
        scene.light = night;
        scene.world = world;
        scene.characters = data;
        scene.effects = std::make_shared<own::Effects>(e);
        std::vector<uint8_t> pixels;
        CHECK(rig.draw(scene, pixels));
        const uint8_t* p = pixels.empty() ? nullptr : &pixels[4 * (kSize / 2 * kSize + kSize / 2)];
        return p ? std::array<int, 3>{p[0], p[1], p[2]} : std::array<int, 3>{};
    };
    for (const int pattern : {1, 2, 4}) {
        c.rim[0] = static_cast<float>(pattern);
        c.head[3] = 1;
        const auto bare = middle(clear);
        const int channel = pattern == 1 ? 2 : pattern == 2 ? 0 : 1;
        CHECK_MSG(bare[channel] > 60 && bare[channel] < 240, std::to_string(bare[channel]));
        for (size_t i = 0; i < fogs.size(); ++i) {
            const auto seen = middle(fogs[i]);
            for (int k = 0; k < 3; ++k) CHECK_MSG(std::abs(seen[k] - bare[k]) <= 1, "fog " + std::to_string(i) + ", mark " + std::to_string(pattern) + ": " + std::to_string(seen[k]) + ", not " + std::to_string(bare[k]));
        }
        c.head[3] = 0;                           // without a head only the step knows. Else the fog takes its part, and nothing else changes
        const auto lost = middle(fogs[0]);
        CHECK(step ? std::abs(lost[channel] - bare[channel]) <= 1 : lost[channel] > 0 && lost[channel] + 10 < bare[channel]);
        c.head[3] = 1;
        own::Effects whole = fogs[0];            // where nothing of the figure comes through there is nothing to make brighter
        whole.fog.end = 1;
        const int through = middle(whole)[channel];
        CHECK_MSG(step ? std::abs(through - bare[channel]) <= 1 : through == 0, std::to_string(through) + ", without fog " + std::to_string(bare[channel]));
    }
}
NXTEST(character_mark_over_fog) { mark_over_fog(true); }
NXTEST(character_mark_over_fog_without_its_step) { mark_over_fog(false); }

// A figure 5 m away in the middle of the view, black but for the light that marks its side, and water that can stand before its left half.
struct Wader {
    CharacterRig rig;
    std::shared_ptr<own::Scene> world = std::make_shared<own::Scene>();
    std::shared_ptr<own::Characters> data = std::make_shared<own::Characters>();
    std::shared_ptr<own::Effects> effects = std::make_shared<own::Effects>();
    std::shared_ptr<own::Light> night = std::make_shared<own::Light>();
    own::Draw water;
    static constexpr uint32_t kIn = kSize / 2 - 8, kOut = kSize / 2 + 8, kBeside = 3;    // in the water, out of it, and water with nobody
    static int at(const std::vector<uint8_t>& p, uint32_t x, int k) { return p[4 * (kSize / 2 * kSize + x) + k]; }

    bool make() {
        if (!rig.init() || !rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255})) return false;
        const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, 1, 0};   // at the origin, along +z
        std::copy_n(camera, 16, world->view_projection);
        data->bones.push_back({{{5, 0, 0, -2.5f}, {0, 5, 0, -2.5f}, {0, 0, 1, 5}}});
        data->materials.emplace_back().layers[0].color = 1;
        auto& c = data->colors.emplace_back();
        c.kind = own::CharacterColors::Kind::Cloth;
        c.two_sided = true;
        c.rim[1] = 1;
        data->rim_gain = 0.3f;
        auto& m = data->meshes.emplace_back();
        m.skin.geometry.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        m.skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
        m.skin.geometry.index_address = kBase + offsetof(Square, indices);
        m.skin.geometry.index_count = 6;
        m.pose = {0, 1};
        m.material_index = 0;
        m.bounds = {{0, 0, 5}, {2.5f, 2.5f, 0.01f}};
        world->draws.push_back({m.skin.geometry});           // the scene must have something, out of the view
        auto& off = world->instances.emplace_back().world;
        off[0] = off[5] = off[10] = 1;
        off[3] = 1000;
        off[11] = 5;
        // The water is 3 m away, and hardly anything is seen through it.
        world->materials.emplace_back();
        world->clear_looks.emplace_back().material = 0;
        auto& pond = world->instances.emplace_back();
        const float before[12] = {6, 0, 0, -6, 0, 12, 0, -6, 0, 0, 1, 3};
        std::copy_n(before, 12, pond.world);
        pond.material_index = 0;
        water = {m.skin.geometry, 1, 1};
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        for (int i = 0; i < 3; ++i) night->sun_color[i] = night->sky_color[i] = night->ground_color[i] = 0;
        return true;
    }
    bool draw(std::vector<uint8_t>& pixels) {
        own::FrameScene scene;
        scene.light = night;
        scene.world = world;
        scene.characters = data;
        scene.effects = effects;
        if (!rig.draw(scene, pixels)) return false;
        pixels.resize(4 * kSize * kSize);
        return true;
    }
};

// Nor do early effects take any of it, in a view with water or without: a black cloud before his right half, a particle of the game's, one that ours moves,
// or a band.
NXTEST(character_mark_over_early_smoke) {
    Wader wader;
    REQUIRE(wader.make());
    auto& c = wader.data->colors[0];
    const auto pond_look = wader.world->clear_looks[0];
    enum Early { Given, Moved, Band };
    for (const auto [water, early] : {std::pair{false, Given}, {true, Given}, {false, Moved}, {false, Band}}) {
        wader.world->clear_looks.clear();
        if (water) wader.world->clear_looks = {pond_look};
        std::vector<uint8_t> seen[2][3];                 // without and with the cloud, unmarked and marked in the dark, and by day
        for (const bool cloud : {false, true}) {
            wader.effects->particles = nullptr;
            if (cloud) {
                auto particles = std::make_shared<own::Particles>();
                particles->kinds = {std::make_shared<own::ParticleKind>()};
                auto& place = particles->sets.emplace_back().place;
                place[0] = 1, place[2] = 2;
                auto& e = particles->emitters.emplace_back();
                const float black[4] = {0, 0, 0, 0.7f};
                std::copy_n(black, 4, e.color[0]);
                e.count = 1;
                e.time = 5;
                e.pass = own::ParticlePass::Early;
                particles->particles = {own::Particle{{1, 0, 2}, 10, {0, 0, 0}, 0, {1, 1, 1}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}};
                if (early == Moved) {
                    auto& birth = particles->births.emplace_back();
                    birth.particle = particles->particles[0];
                    birth.from = 5;
                    birth.axes = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                    auto& move = particles->moves.emplace_back();
                    move.particles = std::make_shared<own::MovedParticles>();
                    move.time = 5;
                    move.born = move.count = 1;
                    particles->kinds[0] = [] {
                        own::ParticleKind kind;
                        kind.forces = std::make_shared<own::ParticleForces>();
                        return std::make_shared<own::ParticleKind>(kind);
                    }();
                    particles->particles.clear();
                    e.count = 0;
                    e.move = 0;
                } else if (early == Band) {
                    own::ParticleBand band;
                    band.count = 2;
                    band.axis[2] = 1;
                    particles->bands = {band};
                    for (const float t : {0.0f, 1.0f}) particles->band_points.push_back({{2 * t, 0, 2}, 1, {-1, 0, 0}, t, {0, 1, 0}, 0, {t, t, t}, 0});
                    e.count = 0;
                    e.bands = 1;
                }
                wader.effects->particles = particles;
            }
            for (int i = 0; i < 3; ++i) {
                c.rim[0] = i == 1 ? 2.0f : 0.0f;
                wader.night->sky_color[1] = wader.night->ground_color[1] = i == 2 ? 0.3f : 0.0f;
                REQUIRE(wader.draw(seen[cloud][i]));
            }
        }
        const auto share = [&](int cloud, uint32_t x) { return Wader::at(seen[cloud][1], x, 0) - Wader::at(seen[cloud][0], x, 0); };
        std::printf("    %s, %s: the mark adds %d, %d behind the cloud\n", water ? "water" : "dry", early == Given ? "a particle" : early == Moved ? "one that ours moves" : "a band", share(0, Wader::kOut), share(1, Wader::kOut));
        CHECK(share(0, Wader::kOut) > 60);
        CHECK(std::abs(share(1, Wader::kOut) - share(0, Wader::kOut)) <= 2);
        CHECK(Wader::at(seen[1][2], Wader::kOut, 1) + 20 < Wader::at(seen[0][2], Wader::kOut, 1));     // the cloud is there
    }
}

// Nor does a sheet of fog before him.
NXTEST(character_mark_over_a_sheet_of_fog) {
    Wader wader;
    REQUIRE(wader.make());
    auto& c = wader.data->colors[0];
    auto& look = wader.world->clear_looks[0];
    look.kind = own::ClearLook::Kind::Fog;
    const float black[4] = {0, 0, 0, 0.7f};
    std::copy_n(black, 4, look.shallow);
    look.fog[0] = 0.25f;
    std::vector<uint8_t> seen[2][3];                     // without and with the sheet, unmarked and marked in the dark, and by day
    for (const bool sheet : {false, true}) {
        wader.world->clear_draws.clear();
        if (sheet) wader.world->clear_draws = {wader.water};
        for (int i = 0; i < 3; ++i) {
            c.rim[0] = i == 1 ? 2.0f : 0.0f;
            wader.night->sky_color[1] = wader.night->ground_color[1] = i == 2 ? 0.3f : 0.0f;
            REQUIRE(wader.draw(seen[sheet][i]));
        }
    }
    const auto share = [&](int sheet) { return Wader::at(seen[sheet][1], Wader::kIn, 0) - Wader::at(seen[sheet][0], Wader::kIn, 0); };
    std::printf("    the mark adds %d, %d behind the sheet; the green there is %d and %d\n", share(0), share(1), Wader::at(seen[0][2], Wader::kIn, 1), Wader::at(seen[1][2], Wader::kIn, 1));
    CHECK(share(0) > 40);
    CHECK(std::abs(share(1) - share(0)) <= 2);
    CHECK(Wader::at(seen[1][2], Wader::kIn, 1) + 20 < Wader::at(seen[0][2], Wader::kIn, 1));           // the sheet is there
}

// See-through cloth takes that light from what is behind it, all of it, whatever its own side is and however little of the cloth is seen. The lines round it do
// too. Behind him, or beside him, it takes nothing.
NXTEST(character_mark_under_a_cape) {
    Wader wader;
    REQUIRE(wader.make());
    auto& data = *wader.data;
    REQUIRE(wader.rig.paint(3, {255, 255, 255, 128, 255, 255, 255, 128}));
    REQUIRE(wader.rig.paint(4, {255, 255, 255, 1, 255, 255, 255, 1}));
    data.bones.push_back({{{2.5f, 0, 0, 0}, {0, 5, 0, -2.5f}, {0, 0, 1, 4}}});        // before his right half, and beside the water
    data.materials.push_back(data.materials[0]);
    data.colors.push_back(data.colors[0]);
    data.meshes.push_back(data.meshes[0]);
    data.meshes[1].pose = {1, 1};
    data.meshes[1].material_index = 1;
    data.meshes[1].blended = true;
    const auto pond_look = wader.world->clear_looks[0];
    struct Case { const char* name; uint32_t texture; bool water, marked, line, behind, solid, takes, fine; };
    const Case cases[] = {{"half of it seen", 3, false, false, false, false, false, true, false},
                          {"hardly seen", 4, false, false, false, false, false, true, false},
                          {"in a view with water", 3, true, false, false, false, false, true, false},
                          {"itself marked", 3, false, true, false, false, false, true, false},
                          {"its line", 1, true, false, true, false, false, true, false},
                          {"behind him", 3, false, false, false, true, false, false, false},
                          {"full of fine holes", 4, false, false, false, false, false, true, true}};
    for (const Case& k : cases) {
        wader.world->clear_looks.clear();
        wader.world->clear_draws.clear();
        if (k.water) wader.world->clear_looks = {pond_look}, wader.world->clear_draws = {wader.water};
        data.materials[1].layers[0].color = k.texture;
        data.meshes[1].outline = k.line;
        data.meshes[1].skin.geometry.index_address = kBase + (k.line ? offsetof(Square, back) : offsetof(Square, indices));
        data.bones[1].row[2][3] = k.behind ? 6.0f : 4.0f;
        data.colors[1].special = k.fine ? 2 : 0;
        std::vector<uint8_t> seen[2];
        for (const bool marked : {false, true}) {
            data.colors[0].rim[0] = marked ? 2.0f : 0.0f;
            data.colors[1].rim[0] = k.marked ? 2.0f : 0.0f;
            REQUIRE(wader.draw(seen[marked]));
        }
        const auto share = [&](uint32_t x, uint32_t y) { return seen[1][4 * (y * kSize + x)] - seen[0][4 * (y * kSize + x)]; };
        const uint32_t y = kSize / 2 & ~1u, x = Wader::kOut & ~1u;                 // an even cell: in the odd row it has a hole
        std::printf("    %s: the mark adds %d beside it, %d and %d under it\n", k.name, share(Wader::kIn, y), share(x, y), share(x, y + 1));
        CHECK_MSG(share(Wader::kIn, y) > 60, k.name);
        CHECK_MSG(k.takes ? std::abs(share(x, y)) <= 1 : share(x, y) > 60, k.name);
        CHECK_MSG(k.takes && !k.fine ? std::abs(share(x, y + 1)) <= 1 : share(x, y + 1) > 60, k.name);
        CHECK_MSG(!k.fine || std::abs(share(x + 1, y + 1)) <= 1, k.name);
    }
}

// On the world map somebody of whom only an outline is shown takes it with the whole shape, but not where hair has its holes, and not from behind.
NXTEST(character_mark_behind_a_bare_outline) {
    Wader wader;
    REQUIRE(wader.make());
    auto& data = *wader.data;
    REQUIRE(wader.rig.paint(4, {255, 255, 255, 1, 255, 255, 255, 1}));
    data.bones.push_back({{{2.5f, 0, 0, 0}, {0, 5, 0, -2.5f}, {0, 0, 1, 4}}});
    data.materials.push_back(data.materials[0]);
    data.colors.push_back(data.colors[0]);
    data.meshes.push_back(data.meshes[0]);
    auto& m = data.meshes[1];
    m.pose = {1, 1};
    m.material_index = 1;
    m.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0.01f}};
    m.figure = 64 | 2;
    m.mask_only = true;
    m.figure_order = data.mask_rows = data.mask_shapes = 1;
    data.figures.mode = 2;
    data.figures.strength = 1;
    data.materials[1].cut_out = true;
    struct Case { const char* name; uint32_t texture; bool behind, takes; };
    for (const Case& k : {Case{"before him", 1, false, true}, Case{"behind him", 1, true, false}, Case{"a hole", 4, false, false}}) {
        data.materials[1].layers[0].color = k.texture;
        data.bones[1].row[2][3] = k.behind ? 6.0f : 4.0f;
        std::vector<uint8_t> seen[2];
        for (const bool marked : {false, true}) {
            data.colors[0].rim[0] = marked ? 2.0f : 0.0f;
            REQUIRE(wader.draw(seen[marked]));
        }
        const auto share = [&](uint32_t x) { return Wader::at(seen[1], x, 0) - Wader::at(seen[0], x, 0); };
        std::printf("    %s: the mark adds %d beside it, %d inside it\n", k.name, share(Wader::kIn), share(Wader::kOut));
        CHECK_MSG(share(Wader::kIn) > 60, k.name);
        CHECK_MSG(k.takes ? std::abs(share(Wader::kOut)) <= 1 : share(Wader::kOut) > 60, k.name);
    }
}

// The game lays this light over the finished water: legs in it shine as much as what stands out of it.
NXTEST(character_mark_over_water) {
    Wader wader;
    REQUIRE(wader.make());
    auto& [rig, world, data, effects, night, water] = wader;
    auto& c = data->colors[0];
    auto& m = data->meshes[0];
    const own::ClearLook pond_look = world->clear_looks[0];
    constexpr auto kIn = Wader::kIn, kOut = Wader::kOut, kBeside = Wader::kBeside;
    constexpr auto at = Wader::at;
    const auto show = [&] {
        std::vector<uint8_t> pixels;
        CHECK(wader.draw(pixels));
        pixels.resize(4 * kSize * kSize);
        return pixels;
    };
    const int channels[5][3] = {{0, 0, 1}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {0, 1, 1}};
    for (const bool fog : {false, true}) {
        if (fog) {                                      // half of it by the way
            effects->fog.ramp = {{0, 0, 0}, {0, 0, 0}};
            effects->fog.end = 10;
        }
        c.head[2] = 5;
        c.head[3] = 1;
        for (int pattern = 1; pattern <= 5; ++pattern) {
            world->clear_draws.clear();
            c.rim[0] = 0;
            const auto none = show();
            c.rim[0] = static_cast<float>(pattern);
            const auto dry = show();
            world->clear_draws = {water};
            const auto wet = show();
            c.rim[0] = 0;
            const auto dark = show();
            for (int k = 0; k < 3; ++k) {
                const std::string what = "pattern " + std::to_string(pattern) + ", colour " + std::to_string(k) + ": ";
                CHECK_MSG(channels[pattern - 1][k] ? at(dry, kIn, k) > at(none, kIn, k) + 60 : at(dry, kIn, k) <= at(none, kIn, k) + 1, what + std::to_string(at(dry, kIn, k)));
                CHECK_MSG(std::abs(at(wet, kIn, k) - at(dry, kIn, k)) <= 2, what + std::to_string(at(wet, kIn, k)) + " in the water, not " + std::to_string(at(dry, kIn, k)));
                CHECK_MSG(std::abs(at(wet, kOut, k) - at(dry, kOut, k)) <= 2, what + std::to_string(at(wet, kOut, k)) + " beside the water, not " + std::to_string(at(dry, kOut, k)));
                CHECK_EQ(at(wet, kBeside, k), at(dark, kBeside, k));
            }
        }
    }
    // Folds and plates that only the cloth's picture has show in this light, whether there is water in the view or not.
    effects->fog = {};
    m.skin.geometry.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    m.skin.geometry.tangent = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    REQUIRE(rig.paint(2, {230, 128, 255, 255, 230, 128, 255, 255}));    // leans by 0.8 of its length towards the camera or away from it
    c.rim[0] = 2;
    world->clear_draws = {water};
    const auto smooth = show();
    data->materials[0].layers[0].normal = 2;
    data->materials[0].layers[0].normal_scale = 1;
    const auto folded = show();
    world->clear_draws.clear();
    world->clear_looks.clear();
    const auto folded_dry = show();
    CHECK_MSG(at(folded, kOut, 0) + 20 < at(smooth, kOut, 0), std::to_string(at(folded, kOut, 0)) + " on a fold, " + std::to_string(at(smooth, kOut, 0)) + " beside it");
    for (const uint32_t x : {kIn, kOut})
        CHECK_MSG(std::abs(at(folded, x, 0) - at(folded_dry, x, 0)) <= 2, std::to_string(at(folded, x, 0)) + " with water in the view, not " + std::to_string(at(folded_dry, x, 0)));
    data->materials[0].layers[0].normal = 0;
    world->clear_looks.push_back(pond_look);
    world->clear_draws = {water};
    // The outline of somebody before its right half stays dark, whether there is water in the view or not.
    data->bones.push_back({{{2.5f, 0, 0, 0}, {0, 5, 0, -2.5f}, {0, 0, 1, 4.9f}}});
    data->meshes.push_back(data->meshes[0]);
    data->meshes[1].pose = {1, 1};
    data->meshes[1].outline = true;
    data->meshes[1].skin.geometry.index_address = kBase + offsetof(Square, back);
    data->meshes[1].bounds = {{1.25f, 0, 4.9f}, {1.25f, 2.5f, 0.01f}};
    for (const bool pond : {true, false}) {
        world->clear_looks.clear();
        world->clear_draws.clear();
        if (pond) world->clear_looks.push_back(pond_look), world->clear_draws = {water};
        c.rim[0] = 0;
        const auto without = show();
        c.rim[0] = 2;
        const auto with = show();
        CHECK_MSG(std::abs(at(with, kOut, 0) - at(without, kOut, 0)) <= 1, std::to_string(at(with, kOut, 0)) + " on an outline, not " + std::to_string(at(without, kOut, 0)));
        CHECK(at(with, kIn, 0) > at(without, kIn, 0) + 60);
    }
    data->meshes.pop_back();
    data->bones.pop_back();
    world->clear_looks = {pond_look};
    world->clear_draws = {water};
    // One that has acted has none, in the water too.
    c.rim[0] = 2;
    c.rim[2] = 1;
    const auto acted = show();
    CHECK(at(acted, kIn, 0) <= at(acted, kIn, 1) + 1);
}

NXTEST(character_see_through) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {255, 255, 255, 1, 255, 255, 255, 1}));
    REQUIRE(rig.paint(3, {255, 255, 255, 128, 255, 255, 255, 128}));
    REQUIRE(rig.paint(4, {255, 255, 255, 0, 255, 255, 255, 0}));
    REQUIRE(rig.paint(5, {255, 255, 255, 148, 255, 255, 255, 148}));
    REQUIRE(rig.paint(6, {0, 102, 255, 0, 0, 102, 255, 0}));      // metal, gloss, occlusion
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, 1, 0};   // at the origin, along +z
    std::copy_n(camera, 16, world->view_projection);
    world->draws.push_back({g});
    auto& off = world->instances.emplace_back().world;   // out of the view
    off[0] = off[5] = off[10] = 1;
    off[3] = 1000;
    off[11] = 5;
    using Kind = own::CharacterColors::Kind;
    own::Effects clear;
    clear.exposure.automatic = false;
    clear.bloom.strength = 0;
    clear.sky.ramp = {{0.1f, 0.1f, 0.1f}, {0.1f, 0.1f, 0.1f}};
    own::Effects by_way = clear, low = clear;
    by_way.fog.ramp = {{0, 0, 0.4f}, {0, 0, 0.4f}};
    by_way.fog.start = 0;
    by_way.fog.end = 10;
    low.height_fog.ramp = by_way.fog.ramp;
    low.height_fog.full = 100;            // all is far below that
    low.height_fog.none = 101;
    low.height_fog.end = 10;
    for (int i = 0; i < 32; ++i) low.height_fog.curve[i] = i / 31.0f;

    // Water that fills it too, 6.5 m away. What is behind it does not matter: the tests with it look at cloth that nothing shows through.
    world->materials.emplace_back();
    world->clear_looks.emplace_back().material = 0;
    auto& pond = world->instances.emplace_back();
    const float before[12] = {26, 0, 0, -13, 0, 26, 0, -13, 0, 0, 1, 6.5f};
    std::copy_n(before, 12, pond.world);
    pond.material_index = 0;
    const own::Draw water = {g, 1, 1};

    // A sheet that fills the view.
    struct Sheet { float away; uint64_t picture; float red, green; bool blended, first = false, line = false; float edge = 0, shine = 0; uint64_t surface = 0; uint8_t special = 0; };
    std::shared_ptr<own::Light> around;
    float above = 0;
    bool hull = false;      // small and with normals, which a line needs to be moved at all
    const auto show = [&](const own::Effects& e, std::vector<Sheet> sheets, bool top = false) {
        auto data = std::make_shared<own::Characters>();
        data->acted_share = above;
        for (const Sheet& s : sheets) {
            const uint32_t i = static_cast<uint32_t>(data->meshes.size());
            const float turned = s.line ? -1.0f : 1.0f;   // only the back of a line is drawn
            const float size = (hull ? 0.2f : 4.0f) * s.away;
            data->bones.push_back({{{turned * size, 0, 0, turned * -0.5f * size}, {0, size, 0, -0.5f * size}, {0, 0, turned, s.away}}});
            auto& layer = data->materials.emplace_back().layers[0];
            layer.color = s.picture;
            layer.surface = s.surface;
            auto& c = data->colors.emplace_back();
            c.kind = Kind::Cloth;
            c.two_sided = true;
            c.denser[0] = s.edge;
            c.denser[1] = s.shine;
            c.special = s.special;
            c.tint[0] = s.red;
            c.tint[1] = s.green;
            c.tint[2] = 0;
            c.outline[3] = 0;                             // a line in the colour of its cloth
            auto& m = data->meshes.emplace_back();
            m.skin = skin;
            if (hull) m.skin.geometry.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
            m.pose = {i, 1};
            m.material_index = i;
            m.blended = s.blended;
            m.depth_first = s.first;
            m.outline = s.line;
            m.depth = 1 / s.away;
        }
        own::FrameScene scene;
        scene.world = world;
        scene.light = around;
        scene.characters = data;
        scene.effects = std::make_shared<own::Effects>(e);
        std::vector<uint8_t> pixels;
        std::array<std::array<int, 3>, 2> seen = {};   // in the middle and near a corner
        const bool ok = rig.draw(scene, pixels, top);
        CHECK(ok);
        CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
        for (int i = 0; ok && i < 2; ++i) {
            const uint8_t* p = pixels.data() + 4 * (i ? 5 * kSize + 5 : kSize / 2 * kSize + kSize / 2);   // neither is a hole of special kind 2
            seen[i] = {p[0], p[1], p[2]};
        }
        return seen;
    };
    const auto same = [](const auto& a, const auto& b, int tolerance) {
        for (int i = 0; i < 2; ++i) for (int k = 0; k < 3; ++k) if (std::abs(a[i][k] - b[i][k]) > tolerance) {
            std::printf("      %d %d %d, not %d %d %d\n", a[i][0], a[i][1], a[i][2], b[i][0], b[i][1], b[i][2]);
            return false;
        }
        return true;
    };
    constexpr float kRed = 0.8f;
    for (const bool top : {false, true}) {
        // One that nothing shows through looks as solid cloth does, whose fog the last step lays.
        const auto solid = show(by_way, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, false}}, top), cloth = show(by_way, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}}, top);
        CHECK(same(cloth, solid, 1));
        CHECK(!same(cloth, show(clear, {{5, 1, kRed, 0, true}}, top), 10));
    }
    // In a place without a sky the fog has no light of its own over such cloth. Solid things keep the fog's colour.
    own::Effects bright = by_way;
    for (auto& row : bright.fog.ramp) row[2] *= 2300 / 3.14159265f;   // without a light the unit of the fog is that much smaller
    for (const float level : {0.0f, 0.5f}) {
        own::Effects dark = bright, dim = bright;
        dark.fog.over_cloth = level;
        for (auto& row : dim.fog.ramp) row[2] *= level;
        const auto cloth = show(dark, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}});
        CHECK(same(cloth, show(dim, {{5, 1, kRed, 0, false}}), 1));
        CHECK(cloth[0][2] + 10 < show(bright, {{5, 1, kRed, 0, true}})[0][2]);
        CHECK(same(show(dark, {{5, 1, kRed, 0, false}}), show(bright, {{5, 1, kRed, 0, false}}), 0));
    }
    // Some of it covers more where one looks along it. The game adds (1 - cover) (1 - the cosine's square) times a number of the material. Near the
    // corner the look is .83 to the side and .83 up for each step ahead, so that is .578, which is 148 of 255. In the middle it is nothing.
    const std::vector<Sheet> wall = {{8, 1, 0, 1, false}};
    const auto over = [&](Sheet s) { return show(clear, {wall[0], s}); };
    const auto bare = show(clear, wall), edge = over({5, 4, kRed, 0, true, false, false, 1});
    CHECK(same(std::array{edge[0], edge[0]}, std::array{bare[0], bare[0]}, 2));
    CHECK(same(std::array{edge[1], edge[1]}, std::array{over({5, 5, kRed, 0, true})[1], over({5, 5, kRed, 0, true})[1]}, 2));
    CHECK(!same(std::array{edge[1], edge[1]}, std::array{bare[1], bare[1]}, 20));
    CHECK(same(over({5, 1, kRed, 0, true, false, false, 1}), over({5, 1, kRed, 0, true}), 0));   // what covers all cannot cover more
    CHECK(same(over({5, 4, kRed, 0, true}), bare, 0));
    // And where it mirrors something bright: (1 - cover) .3 times the brightness of that times another number. A light of 1 from everywhere holds pi,
    // and cloth mirrors .04 of it: with 130.9 that covers half.
    around = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) around->sun_color[i] = 0, around->sky_color[i] = around->ground_color[i] = 1;
    const auto half = over({5, 3, kRed, 0, true, false, false, 0, 0, 6}), shine = over({5, 4, kRed, 0, true, false, false, 0, 130.9f, 6});
    CHECK(same(shine, half, 3));
    CHECK(!same(shine, over({5, 4, kRed, 0, true, false, false, 0, 0, 6}), 20));
    CHECK(same(over({5, 4, kRed, 0, true, false, false, 0, 1e6f, 6}), over({5, 1, kRed, 0, true, false, false, 0, 0, 6}), 1));   // never more than all
    // Special kind 2 lets the brightness out, but not the look along it.
    const auto dull = over({5, 3, kRed, 0, true, false, false, 0, 0, 6, 2}), slanted = over({5, 3, kRed, 0, true, false, false, 1, 0, 6, 2});
    CHECK(!same(dull, bare, 10));
    CHECK(same(over({5, 3, kRed, 0, true, false, false, 0, 130.9f, 6, 2}), dull, 0));
    CHECK(!same(over({5, 3, kRed, 0, true, false, false, 0, 130.9f, 6}), over({5, 3, kRed, 0, true, false, false, 0, 0, 6}), 10));
    CHECK(!same(std::array{slanted[1], slanted[1]}, std::array{dull[1], dull[1]}, 10));
    around = nullptr;
    // One that is hardly there changes nothing: the wall behind it keeps the fog of its own distance.
    CHECK(same(show(by_way, {{8, 1, 0, 1, false}, {1, 2, kRed, 0, true}}), show(by_way, {{8, 1, 0, 1, false}}), 2));
    CHECK(same(show(by_way, {{8, 1, 0, 1, false}, {1, 2, kRed, 0, true, true}}), show(by_way, {{8, 1, 0, 1, false}}), 2));
    // The low fog comes after it in the game: as thick as on the wall behind it, and none before the sky.
    CHECK(same(show(low, {{8, 1, 0, 1, false}, {1, 1, kRed, 0, true}}), show(low, {{8, 1, kRed, 0, false}}), 2));
    CHECK(same(show(low, {{1, 1, kRed, 0, true}}), show(clear, {{1, 1, kRed, 0, true}}), 1));
    // One that is in the depth has its own.
    CHECK(same(show(low, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true, true}}), show(low, {{5, 1, kRed, 0, false}}), 2));
    // Behind something solid there is none.
    CHECK(same(show(clear, {{3, 1, 0, 1, false}, {5, 1, kRed, 0, true}}), show(clear, {{3, 1, 0, 1, false}}), 0));

    // All layers show, far to near, whatever order they come in. Only what the game draws into the depth first hides those behind it.
    const auto front = show(clear, {{2, 3, kRed, 0, true}}), both = show(clear, {{2, 3, kRed, 0, true}, {3, 1, 0, 1, true}});
    CHECK(both[0][1] > front[0][1] + 20 && both[0][0] > 20);
    CHECK(same(show(clear, {{3, 1, 0, 1, true}, {2, 3, kRed, 0, true}}), both, 0));
    CHECK(same(show(clear, {{2, 3, kRed, 0, true, true}, {3, 1, 0, 1, true}}), front, 0));
    // It has no holes there, so what is behind them is missing.
    CHECK(same(show(clear, {{2, 4, kRed, 0, true, true}, {3, 1, 0, 1, true}}), show(clear, {}), 0));
    CHECK(same(show(clear, {{2, 4, kRed, 0, true}, {3, 1, 0, 1, true}}), show(clear, {{3, 1, 0, 1, true}}), 0));

    // Seen from above a line lies five centimetres farther away: it is hidden by what is closer behind it than that.
    hull = true;
    const Sheet line = {5, 1, kRed, 0, false, false, true};
    const auto alone = show(clear, {line});
    for (const float behind : {5.04f, 5.06f}) for (const float share : {0.0f, 1.0f}) {
        above = share;
        const Sheet body = {behind, 1, 0, 1, false};
        CHECK(same(show(clear, {body, line}), share == 1 && behind < 5.05f ? show(clear, {body}) : alone, 0));
    }
    above = 0;
    CHECK(!same(alone, show(clear, {{5.04f, 1, 0, 1, false}}), 10));
    hull = false;

    // A line is solid whatever its picture says. Its low fog goes by itself where that goes down to the ground, else by what is behind, whose depth it leaves alone.
    for (const bool ground : {false, true}) {
        low.height_fog.to_ground = ground;
        const auto line = show(low, {{8, 1, 0, 1, false}, {5, 4, kRed, 0, true, false, true}});
        const auto solid = [&](float away) { return show(low, {{away, 1, kRed, 0, false, false, true}}); };
        CHECK(same(line, solid(ground ? 5.0f : 8.0f), 2));
        CHECK(!same(line, solid(ground ? 8.0f : 5.0f), 4));
        CHECK(same(show(low, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}}), show(low, {{8, 1, kRed, 0, false}}), 2));
        // Water between the two: that fog ends at it or at the ground under it.
        world->clear_draws = {water};
        const auto over = show(low, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}});
        world->clear_draws.clear();
        const auto to_ground = show(low, {{8, 1, kRed, 0, false}}), to_water = show(low, {{6.5f, 1, kRed, 0, false}});
        CHECK(same(over, ground ? to_ground : to_water, 2));
        CHECK(!same(over, ground ? to_water : to_ground, 4));
    }
    low.height_fog.to_ground = true;
    // Where that fog hides the sky, it does so over what is in front of the sky too: as at the end of the sight. Upwards that is far above the fog.
    low.height_fog.over_sky = true;
    CHECK(same(show(low, {{5, 1, kRed, 0, true}}), show(low, {{19000, 1, kRed, 0, false}}), 2));
    CHECK(!same(show(low, {{5, 1, kRed, 0, true}}), show(clear, {{5, 1, kRed, 0, true}}), 10));
    low.height_fog.over_sky = false;

    // The fog of a box in the place is not over them in the game.
    own::Effects boxed = clear;
    boxed.fog.ramp = by_way.fog.ramp;      // there is no box without a fog by distance. This one starts far behind all
    boxed.fog.start = 1000;
    boxed.fog.end = 2000;
    boxed.fog.box.on = true;
    boxed.fog.box.half[0] = boxed.fog.box.half[1] = boxed.fog.box.half[2] = 100;
    boxed.fog.box.end = 10;
    boxed.fog.box.color[2] = 0.4f;
    CHECK(!same(show(boxed, {{5, 1, kRed, 0, false}}), show(clear, {{5, 1, kRed, 0, false}}), 10));
    CHECK(same(show(boxed, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}}), show(clear, {{5, 1, kRed, 0, true}}), 1));

    // A camera that looks from no place has no fog, over solid things or these.
    const float flat[16] = {0.1f, 0, 0, 0, 0, 0.1f, 0, 0, 0, 0, -0.1f, 1, 0, 0, 0, 1};
    std::copy_n(flat, 16, world->view_projection);
    const auto plain = show(clear, {{5, 1, kRed, 0, true}});
    CHECK(plain[0][0] > 20);
    CHECK(same(show(by_way, {{5, 1, kRed, 0, true}}), plain, 0));
    CHECK(same(show(low, {{8, 1, 0, 1, false}, {5, 1, kRed, 0, true}}), plain, 0));
}

namespace {
std::atomic<const char*> g_held{nullptr};    // no pipeline with a name that begins so is made while it is set
std::atomic<bool> g_held_whole{false};       // it is the whole name
std::atomic<int> g_seen{0};                  // how many of those were begun
std::atomic<const char*> g_denied[2]{};      // the driver refuses these, by their whole names
std::atomic<int> g_denials{0};               // every second one takes longer, by this:
std::atomic<int> g_denial_ms{30};
struct Holds {
    Holds() {
        own::pipeline_result_for_test = [](const char* name) {
            if (const char* h = g_held; h && !std::strncmp(name, h, std::strlen(h) + g_held_whole)) ++g_seen;
            for (const char* h; (h = g_held) && !std::strncmp(name, h, std::strlen(h) + g_held_whole) && !own::pipelines_stopped();) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            for (const char* no : {g_denied[0].load(), g_denied[1].load()}) {
                if (!no || std::strcmp(name, no)) continue;
                if (g_denials++ % 2) std::this_thread::sleep_for(std::chrono::milliseconds(g_denial_ms));
                return VK_ERROR_UNKNOWN;
            }
            return VK_SUCCESS;
        };
    }
    ~Holds() {
        g_denial_ms = 30;
        g_denied[0] = g_denied[1] = nullptr;
        g_held = nullptr;
        g_held_whole = false;
        own::pipeline_result_for_test = nullptr;
        own::end_orders();
    }
};
}  // namespace

// Water and a marked unit are in one scene for the first time while the step for it is still being made: our picture stays, with the light under the water.
NXTEST(character_mark_over_water_comes_later) {
    own::end_orders();
    Wader wader;
    const Holds holds;
    g_held = "marks of units";
    REQUIRE(own::start_orders(2) && wader.make());
    wader.data->colors[0].rim[0] = 2;
    wader.world->surfaces.corners.strength = 0.01f;       // as almost any place it has the picture of the surfaces, which the step reads
    std::vector<uint8_t> pixels;
    const auto t0 = std::chrono::steady_clock::now();
    const auto soon = [&] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); return std::chrono::steady_clock::now() - t0 < std::chrono::seconds(40); };
    while (!wader.draw(pixels) && wader.rig.own_renderer.waits() && soon()) {}
    wader.world->clear_draws = {wader.water};
    while (!wader.draw(pixels) && wader.rig.own_renderer.waits() && soon()) {}      // for the water itself
    for (int i = 0; i < 5; ++i) {
        REQUIRE(wader.draw(pixels));
        CHECK(Wader::at(pixels, Wader::kOut, 0) > Wader::at(pixels, Wader::kOut, 1) + 60);
        CHECK(Wader::at(pixels, Wader::kIn, 0) + 20 < Wader::at(pixels, Wader::kOut, 0));
    }
    g_held = nullptr;
    bool there = false;
    while (!there && soon()) {
        REQUIRE(wader.draw(pixels));
        there = std::abs(Wader::at(pixels, Wader::kIn, 0) - Wader::at(pixels, Wader::kOut, 0)) <= 2;
    }
    CHECK(there);
}

// What takes the light from under see-through cloth is asked for as soon as such cloth is there, before anybody is marked. No picture waits for it: until it is
// there the light lies over the cloth.
NXTEST(character_mark_under_a_cape_comes_later) {
    own::end_orders();
    Wader wader;
    const Holds holds;
    g_seen = 0;
    g_held = "people, mask, see-through";
    REQUIRE(own::start_orders(2) && wader.make());
    auto& data = *wader.data;
    REQUIRE(wader.rig.paint(3, {255, 255, 255, 128, 255, 255, 255, 128}));
    data.bones.push_back({{{2.5f, 0, 0, 0}, {0, 5, 0, -2.5f}, {0, 0, 1, 4}}});
    data.materials.push_back(data.materials[0]);
    data.materials[1].layers[0].color = 3;
    data.colors.push_back(data.colors[0]);
    data.meshes.push_back(data.meshes[0]);
    data.meshes[1].pose = {1, 1};
    data.meshes[1].material_index = 1;
    data.meshes[1].blended = true;
    wader.world->surfaces.corners.strength = 0.01f;
    std::vector<uint8_t> pixels;
    const auto t0 = std::chrono::steady_clock::now();
    const auto soon = [&] { std::this_thread::sleep_for(std::chrono::milliseconds(1)); return std::chrono::steady_clock::now() - t0 < std::chrono::seconds(40); };
    const auto light = [&](uint32_t x) { return Wader::at(pixels, x, 0) - Wader::at(pixels, x, 1); };
    while (!wader.draw(pixels) && wader.rig.own_renderer.waits() && soon()) {}
    while (!g_seen && soon()) REQUIRE(wader.draw(pixels));    // the threads can have others to make first
    CHECK(g_seen > 0);                       // nobody is marked yet
    data.colors[0].rim[0] = 2;
    bool there = false;
    while (!there && soon()) there = wader.draw(pixels) && light(Wader::kIn) > 60;
    REQUIRE(there);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(wader.draw(pixels));
        CHECK(light(Wader::kOut) > 20);
    }
    g_held = nullptr;
    there = false;
    while (!there && soon()) {
        REQUIRE(wader.draw(pixels));
        there = std::abs(light(Wader::kOut)) <= 1;
    }
    CHECK(there);
    CHECK(light(Wader::kIn) > 60);
}

namespace {
// At the origin, along +z. The surface images need a camera like this.
void perspective(own::Scene& world) {
    const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, 1, 0};
    std::copy_n(camera, 16, world.view_projection);
}
}  // namespace

// Pipelines of people that a scene does not draw with do not keep it from being shown. One that it does draw with does, and until it is there nobody is drawn
// with none, nor with the one of somebody else.
NXTEST(people_while_a_pipeline_is_missing) {
    const Square square;
    const auto person = [&](own::Characters& data, uint32_t normal, float x) {
        own::CharacterMesh& m = data.meshes.emplace_back();
        auto& g = m.skin.geometry;
        g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), normal};
        g.index_address = kBase + offsetof(Square, indices);
        g.index_count = 6;
        m.pose = {static_cast<uint32_t>(data.bones.size()), 1};
        data.bones.push_back(bone(x, -0.25f));
        m.material_index = 0;
    };
    const auto scene = [&](std::initializer_list<uint32_t> normals) {
        auto world = std::make_shared<own::Scene>();
        for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
        own::Geometry g;                     // out of the view: without anything solid ours is not shown
        g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.index_address = kBase + offsetof(Square, indices);
        g.index_count = 6;
        world->draws.push_back({g});
        world->instances = {{{1,0,0,2, 0,1,0,0, 0,0,1,0}}};
        auto data = std::make_shared<own::Characters>();
        data->materials.resize(1);
        data->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
        float x = -0.75f;
        for (const uint32_t n : normals) person(*data, n, x), x += 0.5f;
        own::FrameScene s;
        s.world = world;
        s.characters = data;
        return s;
    };
    const uint32_t usual = VK_FORMAT_A2B10G10R10_SNORM_PACK32, other = VK_FORMAT_R8G8B8A8_SNORM, third = VK_FORMAT_R8G8B8A8_UNORM;
    CharacterRig rig;
    const Holds holds;                       // after the rig: its end waits for the threads, and this lets them go
    REQUIRE(own::start_orders(2));
    REQUIRE(rig.init());
    std::vector<uint8_t> pixels;
    const auto shown = [&](const own::FrameScene& s, int seconds) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!rig.draw(s, pixels)) {
            if (!rig.own_renderer.waits() || std::chrono::steady_clock::now() - t0 > std::chrono::seconds(seconds)) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    };
    // Nothing of the earlier scenes is still being made. If it had a name that is held next, it would keep a thread, and two of them all there are.
    const auto settled = [&] {
        g_held = nullptr;
        const auto t0 = std::chrono::steady_clock::now();
        while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return own::order_counts().open == 0;
    };
    REQUIRE(shown(scene({usual}), 60));
    // Of the second kind only the one with surfaces is missing. Three of them, after somebody whose pipeline is there: the later ones find what was made since.
    g_held = "people, with surfaces";
    for (int i = 0; i < 40; ++i) {
        CHECK(!rig.draw(scene({usual, other, other, other}), pixels));
        CHECK(rig.own_renderer.waits());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    g_held = nullptr;
    REQUIRE(shown(scene({usual, other, other, other}), 60));
    CHECK(!own::part_unavailable("surfaces"));
    // Of another kind the one without surfaces takes its time. This view has surface images, so nobody waits for it.
    REQUIRE(settled());
    {
        own::FrameScene s = scene({usual, VK_FORMAT_R16G16B16A16_SNORM});
        auto world = std::make_shared<own::Scene>(*s.world);
        perspective(*world);
        world->surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
        s.world = world;
        g_held_whole = true;
        g_held = "people";
        CHECK(shown(s, 20));
        CHECK(own::order_counts().open > 0);
        g_held = nullptr;
        g_held_whole = false;
    }
    // The line round somebody comes from a pipeline of its own. While that is made both wait: a body without its line would be seen at once.
    {
        own::FrameScene s = scene({usual, VK_FORMAT_R16G16_SNORM});
        auto data = std::make_shared<own::Characters>(*s.characters);
        auto line = data->meshes.back();
        line.outline = true;
        data->meshes.push_back(line);
        s.characters = data;
        g_held = "people, lines";
        const auto t0 = std::chrono::steady_clock::now();
        while (own::order_counts().open > 2 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) {
            CHECK(!rig.draw(s, pixels));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (int i = 0; i < 40; ++i) {
            CHECK(!rig.draw(s, pixels));
            CHECK(rig.own_renderer.waits());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        g_held = nullptr;
        CHECK(shown(s, 60));
    }
    // Of the third kind those for see-through people take their time. Nobody here is.
    REQUIRE(settled());
    g_held_whole = true;                     // from here on only one is held at a time: with the one for their lines too, both threads could stand
    g_held = "people, see-through";
    CHECK(shown(scene({usual, third}), 20));
    CHECK(own::order_counts().open > 0);
    // The driver refuses one that somebody needs while others of the same kind are still being made: that is known at once, and nobody is missing in a picture of
    // ours. It is not asked for again and again either.
    struct Case { uint32_t normal; const char *one, *other, *open; bool images, clear; };
    for (const Case& now : {Case{VK_FORMAT_R16G16B16A16_UNORM, "people", "people, with surfaces", "people, see-through", true, false},
                            Case{VK_FORMAT_R16G16B16A16_SFLOAT, "people", nullptr, "people, see-through", false, false},
                            Case{VK_FORMAT_R32G32B32_SFLOAT, "people, see-through", nullptr, "people, with surfaces", true, true},
                            Case{VK_FORMAT_R32G32B32A32_SFLOAT, "people", "people, with surfaces", nullptr, true, false}}) {
        REQUIRE(settled());
        own::FrameScene s = scene({usual, now.normal});
        if (now.images) {
            auto world = std::make_shared<own::Scene>(*s.world);
            perspective(*world);
            world->surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
            s.world = world;
        }
        if (now.clear) {
            auto data = std::make_shared<own::Characters>(*s.characters);
            data->meshes.back().blended = true;
            s.characters = data;
        }
        g_denied[0] = now.one;
        g_denied[1] = now.other;
        g_denials = 0;
        g_held = now.open;
        const std::string what = std::string("without '") + now.one + "', open: " + (now.open ? now.open : "nothing");
        const auto t0 = std::chrono::steady_clock::now();
        do {
            CHECK_MSG(!rig.draw(s, pixels), what);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (rig.own_renderer.waits() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20));
        CHECK_MSG(!rig.own_renderer.waits(), what);
        if (now.open) CHECK_MSG(own::order_counts().open > 0, what);
        for (int i = 0; i < 40; ++i) CHECK_MSG(!rig.draw(s, pixels), what);
        CHECK_MSG(g_denials == (now.other ? 2 : 1), what + ", asked for " + std::to_string(g_denials) + " times");
        g_denied[0] = g_denied[1] = nullptr;
    }
}

// The outlines behind things with their pipelines made by threads: no scene is shown without them, and then it is the same picture.
NXTEST(silhouettes_from_the_background) {
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.8f}}};
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.25f, -0.25f)};
    data->materials.resize(1);
    auto& color = data->colors.emplace_back();
    color.kind = own::CharacterColors::Kind::Cloth;
    color.root_y = -1;
    auto& m = data->meshes.emplace_back();
    m.skin = skin;
    m.pose.count = 1;
    m.material_index = 0;
    m.figure = 2;
    m.figure_order = data->mask_rows = 1;
    data->figures.fill[1] = {1, 0, 0, 1};
    data->figures.line[1] = {0, 1, 0, 1};
    data->figures.scale = 15;
    data->figures.strength = 1;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> at_once;
    for (const unsigned threads : {0u, 2u}) {
        if (threads) REQUIRE(own::start_orders(threads));
        CharacterRig rig;
        REQUIRE(rig.init());
        std::vector<uint8_t> pixels;
        const auto t0 = std::chrono::steady_clock::now();
        bool drawn = false;
        while (!(drawn = rig.draw(scene, pixels)) && rig.own_renderer.waits() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        REQUIRE(drawn);
        const uint8_t* p = pixels.data() + 4 * (32 * kSize + 32);
        CHECK(p[0] > p[1]);
        if (threads) CHECK(pixels == at_once);
        at_once = pixels;
    }
    // The driver refuses both, one so much later than the other that a scene is tried in between: they are asked for once.
    own::end_orders();
    CharacterRig rig;
    const Holds holds;
    g_denied[0] = "outlines behind things";
    g_denial_ms = 1300;
    g_denials = 0;
    REQUIRE(own::start_orders(2));
    REQUIRE(rig.init());
    std::vector<uint8_t> pixels;
    const auto t0 = std::chrono::steady_clock::now();
    while (!rig.draw(scene, pixels) && rig.own_renderer.waits() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (int i = 0; i < 100; ++i) {
        CHECK(rig.draw(scene, pixels));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK_MSG(g_denials == 2, std::to_string(g_denials));
}

// The look of the silhouettes lies behind the bones and all else in the buffer of a frame, and is written whether or not anybody has a row in the mask.
// So a buffer that is used again is too small for it a few bones earlier than without silhouettes.
NXTEST(silhouettes_without_rows_have_room) {
    const auto too_many = [](bool styled) {       // bones: the first number for which a buffer of the smallest size is replaced
        CharacterRig rig;
        if (!rig.init()) return 0;
        auto world = std::make_shared<own::Scene>();
        for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
        auto data = std::make_shared<own::Characters>();
        data->materials.resize(1);
        data->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
        auto& m = data->meshes.emplace_back();
        auto& g = m.skin.geometry;
        g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
        g.index_address = kBase + offsetof(Square, indices);
        g.index_count = 6;
        m.pose.count = 1;
        m.material_index = 0;
        world->draws.push_back({g});
        world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.8f}}};
        data->mask_rows = 0;
        data->figures.mode = 2;
        data->figures.strength = styled ? 1.0f : 0.0f;
        own::FrameScene scene;
        scene.world = world;
        scene.characters = data;
        const int whole = static_cast<int>(256 * 1024 / sizeof(data->bones[0]));
        std::vector<uint8_t> pixels;
        data->bones.assign(1, bone(-0.25f, -0.25f));      // a new buffer gets room to grow, but never less than the smallest size
        for (int i = 0; i < 12; ++i)
            if (!rig.draw(scene, pixels)) return -1;
        data->bones.assign(whole - 200, bone(-0.25f, -0.25f));
        uint64_t last = rig.dev->memory_stats().bytes;
        while (static_cast<int>(data->bones.size()) < whole + 1) {
            data->bones.push_back(bone(-0.25f, -0.25f));
            if (!rig.draw(scene, pixels)) return -2;
            const uint64_t now = rig.dev->memory_stats().bytes;
            if (now > last) return static_cast<int>(data->bones.size());
            last = now;
        }
        return 0;
    };
    const int without = too_many(false), with = too_many(true);
    CHECK_MSG(without > 0 && with > 0, std::to_string(without) + " and " + std::to_string(with));
    CHECK_MSG((without - with) * sizeof(own::Characters{}.bones[0]) + sizeof(own::Characters{}.bones[0]) > sizeof(own::FigureStyle), std::to_string(without) + " and " + std::to_string(with));
}

NXTEST(character_silhouettes) {
    CharacterRig rig;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.8f}}};
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.25f, -0.25f)};
    data->materials.resize(1);
    auto& color = data->colors.emplace_back();
    color.kind = own::CharacterColors::Kind::Cloth;
    color.root_y = -1;
    auto& m = data->meshes.emplace_back();
    m.skin = skin;
    m.pose.count = 1;
    m.material_index = 0;
    auto& style = data->figures;
    style.fill[1] = {1, 0, 0, 1};
    style.line[1] = {0, 1, 0, 1};
    style.scale = 15;  // one output pixel in X at this resolution
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto at = [&](int x) { return pixels.data() + 4 * (32 * kSize + x); };
    REQUIRE(rig.draw(scene, pixels));
    const auto wall = pixels;
    const auto draws = rig.own_renderer.stats().draws;
    style.strength = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == wall);
    CHECK_EQ(rig.own_renderer.stats().draws, draws);

    // A high enough part, hidden by the wall. Red centre and green inner
    // edge. The pixel just outside the shape belongs entirely to the wall.
    m.figure = 2;
    m.figure_order = data->mask_rows = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(at(32)[0] > at(32)[1]);
    CHECK(at(24)[1] > at(24)[0]);
    CHECK(std::memcmp(at(23), &wall[4 * (32 * kSize + 23)], 3) == 0);

    // In a battle the shape is part of the scene: what others draw covers it.
    for (const bool air : {true, false}) {
        REQUIRE(rig.held(scene, pixels, air));
        for (const int x : {23, 24, 32}) CHECK(at(x)[0] == 0 && at(x)[1] == 0);
    }

    // Move the shape by one pixel, so that at each corner just one point of a
    // 2x2 block is inside and three are outside. The program also runs for those
    // three. They must stay the wall's, and nothing may be read for side 0.
    const auto home = data->bones[0];
    data->bones[0] = bone(-0.25f + 2.0f / kSize, -0.25f + 2.0f / kSize);
    for (uint32_t mode : {0u, 1u}) {
        style.mode = mode;
        REQUIRE(rig.draw(scene, pixels));
        const auto changed = [&](uint32_t x, uint32_t y) { return std::memcmp(&pixels[4 * (y * kSize + x)], &wall[4 * (y * kSize + x)], 3) != 0; };
        uint32_t count = 0, corners = 0;
        for (uint32_t y = 0; y < kSize; y += 2) {
            for (uint32_t x = 0; x < kSize; x += 2) {
                const uint32_t inside = changed(x, y) + changed(x + 1, y) + changed(x, y + 1) + changed(x + 1, y + 1);
                count += inside;
                corners += inside == 1;
            }
        }
        CHECK_EQ(count, 16u * 16u);
        CHECK_EQ(corners, 4u);
    }
    style.mode = 0;
    data->bones[0] = home;

    // A wall can suppress a battle silhouette. Dungeon sense ignores that
    // bit and paints the inside line even when the fill is nearly off.
    world->materials.emplace_back().no_shapes = true;
    world->instances[0].material_index = 0;
    REQUIRE(rig.draw(scene, pixels));
    const auto blocked = pixels;
    style.strength = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == blocked);
    style.mode = 1;
    style.strength = 0.1f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(at(24)[1] > at(24)[0]);
    style.mode = 0;
    style.strength = 1;
    world->instances[0].material_index = own::kNoMaterial;
    world->materials.clear();
    color.root_y = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == wall);
    color.root_y = -1;
    style.strength = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().draws, draws);
    CHECK(pixels == wall);

    // On the map the mask can be the only geometry for a unit.
    // It adds a line and leaves the entire inside empty.
    style.mode = 2;
    style.strength = 1;
    m.figure = 64 | 2;
    m.mask_only = true;
    data->mask_shapes = 1;
    data->bones[0].row[2][3] = 0.9f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().instances, 1u);
    CHECK(std::memcmp(at(32), &wall[4 * (32 * kSize + 32)], 3) == 0);
    CHECK(at(24)[1] > at(24)[0]);

    // The map's line lies over what others draw on the scene, whoever asks for the rest.
    for (const bool air : {true, false}) {
        REQUIRE(rig.held(scene, pixels, air));
        CHECK(at(24)[1] > 0 && at(24)[0] == 0);
        CHECK(at(32)[0] == 0 && at(32)[1] == 0 && at(23)[1] == 0);
    }
    REQUIRE(rig.draw(scene, pixels));
    CHECK(at(24)[1] > at(24)[0]);

    // Dungeon sense must use the *visible* side instead of the hidden
    // mask. Pattern 5 spans both bytes of the tag.
    m.mask_only = false;
    data->mask_shapes = 0;
    style.mode = 1;
    style.fill[4] = {0, 1, 0, 1};
    m.visible_side = 5;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(at(32)[1] > 0 && at(32)[0] == 0 && at(32)[2] == 0);

    // Its tint does not hang on the mask: none of its rows, or only one of
    // another body far from it, leaves the whole body as it was.
    const auto tinted = pixels;
    m.figure = 0;
    data->mask_rows = m.figure_order = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == tinted);
    auto other = m;
    other.visible_side = 0;
    other.figure = 2;
    other.figure_order = data->mask_rows = 1;
    other.bounds = {{0, 0, 0}, {0, 0, 0}};
    data->bones.push_back(bone(-0.9f, -0.9f));
    other.pose.first = 1;
    other.mask_only = true;
    data->mask_shapes = 1;
    data->meshes.push_back(other);
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::memcmp(at(32), &tinted[4 * (32 * kSize + 32)], 3) == 0);
    data->meshes.pop_back();
    data->bones.pop_back();
    data->mask_shapes = 0;
}

// What a silhouette needs of the picture and of its material: the exposure of a picture right after a cut, and the holes of hair.
NXTEST(silhouette_inputs) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.8f}}};
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.25f, -0.25f)};
    auto& material = data->materials.emplace_back();
    auto& color = data->colors.emplace_back();
    color.kind = own::CharacterColors::Kind::Cloth;
    color.root_y = -1;
    auto& m = data->meshes.emplace_back();
    m.skin = skin;
    m.pose.count = 1;
    m.material_index = 0;
    m.figure = 2;
    m.figure_order = data->mask_rows = 1;
    data->figures.fill[1] = {0.2f, 0, 0, 1};
    data->figures.scale = 15;
    auto effects = std::make_shared<own::Effects>();
    effects->bloom.strength = 0;
    effects->exposure.automatic = false;
    effects->exposure.fixed = 0.25f;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    scene.effects = effects;
    std::vector<uint8_t> pixels, wall;
    const auto at = [&](int x) { return pixels.data() + 4 * (32 * kSize + x); };
    REQUIRE(rig.draw(scene, wall));
    data->figures.strength = 1;
    REQUIRE(rig.draw(scene, pixels));
    const int red = at(32)[0];
    CHECK(red > 0 && red < 250 && at(32)[1] == 0);

    // Its colour is the picture's own, so no exposure may change it: neither the first one that is measured, nor the one after.
    effects->exposure.automatic = true;
    for (const bool cut : {true, false}) {
        world->cut = cut;
        REQUIRE(rig.draw(scene, pixels));
        CHECK(std::abs(red - int(at(32)[0])) <= 1);
    }
    effects->exposure.automatic = false;

    // A cut-out without its picture would be a solid card, so it shows nothing. With the picture it is there again.
    material.cut_out = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == wall);
    material.layers[0].color = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::abs(red - int(at(32)[0])) <= 1);
}

// A wall and a ledge before it, whose corner darkens the wall. Somebody stands before the ledge and hides all of it: the wall beside them stays as dark, or there
// would be a light rim round them. So for scenery that bends as well, which shares a list with people. Without memory for it there is a picture all the same.
NXTEST(corners_beside_people) {
    auto world = std::make_shared<own::Scene>();
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    perspective(*world);
    world->view_projection[14] = -1;                             // looks along -z, so the squares face it
    world->view_projection[0] = world->view_projection[5] = 8;   // a narrow view: a sample on the ledge says nothing about the wall, like one on somebody
    world->draws = {{g}, {g}};
    world->draws[1].first_instance = 1;
    world->instances = {{{26,0,0,-13, 0,26,0,-13, 0,0,1,-6}}, {{12,0,0,0.0352f, 0,24,0,-12, 0,0,1,-4.5f}}};   // both begin at the 34th of 64 points
    world->surfaces.corners = {3, 0.05f, 1, 1, 0, 1};
    static bool memory;
    static int copies;                                     // how often the depth without people was asked for
    allocation_result_for_test = [](const char* name) {
        if (std::string_view(name) != "own depth without people") return VK_SUCCESS;
        ++copies;
        return memory ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    };
    const auto wall = [&](CharacterRig& rig, bool bends, bool person, bool ledge = true) {
        auto data = std::make_shared<own::Characters>();
        data->bones = {{{{12,0,0,0.0352f}, {0,24,0,-12}, {0,0,1,-4.5f}}}, {{{12,0,0,0.0234f}, {0,24,0,-12}, {0,0,1,-3}}}};
        data->materials.resize(1);
        data->colors.resize(1);
        data->colors[0].kind = own::CharacterColors::Kind::Cloth;
        data->colors[0].two_sided = data->materials[0].two_sided = true;
        for (const uint32_t who : {1u, 0u}) {              // the person first in the list
            if (!(who ? person : bends)) continue;
            auto& m = data->meshes.emplace_back();
            m.skin = skin;
            m.pose = {who, 1};
            m.scenery = !who;
        }
        auto place = std::make_shared<own::Scene>(*world);
        if (bends || !ledge) place->draws.pop_back();
        own::FrameScene scene;
        scene.world = place;
        scene.characters = data;
        auto light = std::make_shared<own::Light>();
        std::fill_n(light->sun_color, 3, 0.0f);            // only light from all around
        scene.light = light;
        std::vector<uint8_t> pixels;
        CHECK(rig.draw(scene, pixels) && !pixels.empty());
        std::array<int, 34> row{};
        for (size_t x = 0; x < row.size() && !pixels.empty(); ++x) row[x] = pixels[4 * (32 * kSize + x) + 1];
        return row;
    };
    for (const bool enough : {true, false}) {
        CharacterRig rig;
        REQUIRE(rig.init());
        memory = enough;
        copies = 0;
        for (const bool bends : {false, true}) wall(rig, bends, false);
        CHECK_EQ(copies, 0);                               // nobody there: nothing is copied
        for (const bool bends : {false, true}) {
            const auto alone = wall(rig, bends, false), beside = wall(rig, bends, true);
            CHECK(alone[33] < wall(rig, false, false, false)[33] - 20);   // the corner
            for (size_t x = 0; x < alone.size(); ++x)
                CHECK_MSG(std::abs(alone[x] - beside[x]) <= 1 || (!enough && beside[x] > alone[x]), std::to_string(x) + ": " + std::to_string(alone[x]) + " " + std::to_string(beside[x]));
        }
        CHECK(copies > 0);
    }
    // Refused once, as at a new size whose memory still lies in the old pictures: asked for again when their frames are over. Refused then too: not for long.
    // The log tells once.
    for (const bool twice : {false, true}) {
        CharacterRig rig;
        REQUIRE(rig.init());
        const int alone = wall(rig, false, false)[33];
        int lines = 0;
        log_set_sink([](LogLevel, const char* line, void* user) { *static_cast<int*>(user) += std::strstr(line, "no memory for the depth without people") != nullptr; }, &lines);
        memory = false;
        copies = 0;
        const auto waits = [&](uint64_t pictures, int asked) {   // the one that asks in vain is the first of them
            bool light = true;
            for (uint64_t i = 0; i < pictures; ++i) light = wall(rig, false, true)[33] > alone + 10 && light;
            CHECK(light);
            CHECK_EQ(copies, asked);
        };
        waits(own::kSlots + 1, 1);
        if (twice) waits(own::kPipelineRetry, 2);
        memory = true;
        const int beside = wall(rig, false, true)[33];
        CHECK_EQ(copies, twice ? 3 : 2);
        CHECK_MSG(std::abs(beside - alone) <= 1, std::to_string(beside) + " " + std::to_string(alone));
        log_set_sink(nullptr, nullptr);
        CHECK_EQ(lines, 1);
    }
    allocation_result_for_test = nullptr;
}

// The driver refuses a pipeline that a person needs: no picture of ours is without them. Without the one for the surface images all is drawn without those. The one
// without them is needed only where there is no memory for the images. Where our picture is shown the person is in it.
NXTEST(people_without_a_pipeline) {
    auto world = std::make_shared<own::Scene>();
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    perspective(*world);
    world->draws.push_back({g});
    world->instances = {{{26,0,0,-13, 0,26,0,-13, 0,0,1,6}}};   // a wall 6 m away
    world->surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};        // so there are surface images
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{4,0,0,-2}, {0,4,0,-2}, {0,0,1,4}}},       // before it, in the middle
                   {{{5,0,0,-2.5f}, {0,5,0,-2.5f}, {0,0,1,4.01f}}}};   // the line round it, which has a pipeline of its own
    data->materials.resize(1);
    auto& cloth = data->colors.emplace_back();
    cloth.kind = own::CharacterColors::Kind::Cloth;
    cloth.tint[1] = cloth.tint[2] = 0;
    cloth.outline[0] = cloth.outline[1] = 0;
    cloth.outline[2] = cloth.outline[3] = 1;
    data->meshes.resize(2);
    auto &m = data->meshes[0], &line = data->meshes[1];
    m.skin = line.skin = skin;
    line.skin.geometry.index_address = kBase + offsetof(Square, back);
    m.pose.count = 1;
    line.pose = {1, 1};
    m.material_index = line.material_index = 0;
    line.outline = true;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    struct Case { std::string_view one, other; bool images, solid, clear; };   // refused, whether there is memory for the surface images, and who is not shown then
    static Case denied;
    allocation_result_for_test = [](const char* name) { return !denied.images && std::string_view(name) == "own light shares" ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; };
    for (const Case& now : {Case{"", "", true, false, false}, Case{"", "", false, false, false}, Case{"people", "", true, false, false},
                            Case{"people", "", false, true, false}, Case{"people, with surfaces", "", true, false, false}, Case{"people, with surfaces", "", false, false, false},
                            Case{"people", "people, with surfaces", true, true, false}, Case{"people, see-through", "", true, false, true},
                            Case{"people, lines", "", true, false, false}, Case{"people, lines", "", false, true, false}, Case{"people, lines, with surfaces", "", true, false, false},
                            Case{"people, lines", "people, lines, with surfaces", true, true, false}, Case{"people, see-through, lines", "", true, false, true}}) {
        CharacterRig rig;
        REQUIRE(rig.init());
        denied = now;
        own::pipeline_result_for_test = [](const char* asked) { return denied.one == asked || denied.other == asked ? VK_ERROR_UNKNOWN : VK_SUCCESS; };
        const std::string what = "without '" + std::string(now.one) + "' '" + std::string(now.other) + (now.images ? "'" : "' and surface images");
        std::vector<uint8_t> pixels;
        for (const bool clear : {false, true}) {
            m.blended = line.blended = m.depth_first = clear;   // the body stands in the depth before its line comes
            for (int i = 0; i < 3; ++i) {
                const bool shown = rig.draw(scene, pixels);
                CHECK_MSG(shown == !(clear ? now.clear : now.solid), what);
                if (!shown || pixels.empty()) continue;
                const uint8_t *p = &pixels[4 * (32 * kSize + 32)], *wall = &pixels[4 * (2 * kSize + 2)];
                CHECK_MSG(p[0] > p[1] + 30 && wall[0] < wall[1] + 30, what + (clear ? ", see-through: " : ": ") + std::to_string(p[0]) + " " + std::to_string(p[1]));
                const uint8_t* rim = &pixels[4 * (32 * kSize + 14)];        // blue: neither the wall nor the cloth
                CHECK_MSG(rim[2] > rim[0] + 10 && rim[2] > rim[1] + 10, what + ", line: " + std::to_string(rim[0]) + " " + std::to_string(rim[1]) + " " + std::to_string(rim[2]));
            }
        }
        own::pipeline_result_for_test = nullptr;
        own::set_failed_parts(0);
    }
    allocation_result_for_test = nullptr;
}

// Without the pipelines of the outlines the picture goes on without them. They are not asked for in every frame, and come back when it was the memory.
int g_outlines;
VkResult g_outlines_result;
NXTEST(silhouettes_come_back) {
    auto world = std::make_shared<own::Scene>();
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.8f}}};
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.25f, -0.25f)};
    data->materials.resize(1);
    data->colors.emplace_back().kind = own::CharacterColors::Kind::Cloth;
    auto& m = data->meshes.emplace_back();
    m.skin = skin;
    m.pose.count = 1;
    m.material_index = 0;
    m.figure = 2;
    m.figure_order = data->mask_rows = 1;
    data->figures.fill[1] = {1, 0, 0, 1};
    data->figures.scale = 15;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    for (const bool memory : {true, false}) {
        CharacterRig rig;
        REQUIRE(rig.init());
        std::vector<uint8_t> pixels, wall;
        data->figures.strength = 0;
        REQUIRE(rig.draw(scene, wall));
        data->figures.strength = 1;
        g_outlines = 0;
        g_outlines_result = memory ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_UNKNOWN;
        own::pipeline_result_for_test = [](const char* name) {
            if (std::string_view(name) != "outlines behind things") return VK_SUCCESS;
            ++g_outlines;
            return g_outlines_result;
        };
        for (int i = 0; i < 5; ++i) REQUIRE(rig.draw(scene, pixels));
        CHECK(pixels == wall);
        CHECK_EQ(g_outlines, 2);
        g_outlines_result = VK_SUCCESS;
        bool ok = true;
        for (uint64_t i = 0; i < own::kPipelineRetry + 2; ++i) ok = ok && rig.draw(scene, pixels);
        own::pipeline_result_for_test = nullptr;
        CHECK(ok);
        CHECK_EQ(g_outlines, memory ? 4 : 2);
        CHECK_EQ(pixels != wall, memory);
    }
}

// A joint that stretches a part turns its normals with the stretch, the game's vertex programs give them the weighted matrix itself. A part that hangs
// on a node keeps them upright on its surface. The normals that should come out are worked out by hand and drawn without any stretch.
NXTEST(stretched_joints) {
    CharacterRig rig;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    skin.joints = {kBase + offsetof(Vertex, joints), sizeof(Square::vertices) - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UINT};
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sun_color[i] = 0.5f, light->sky_color[i] = light->ground_color[i] = 0;
    light->sun_direction[0] = 1;
    light->sun_direction[1] = light->sun_direction[2] = 0;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const own::Bone even = {{{4, 0, 0, -2}, {0, 4, 0, -2}, {0, 0, 4, 0.5f}}}, wide = {{{4, 0, 0, -2}, {0, 1, 0, -0.5f}, {0, 0, 1, 0.5f}}};
    const auto shown = [&](const own::Bone& bone, uint32_t influences, float x, float z) {
        const auto pack = [](float v) { return static_cast<uint32_t>(std::lround(v * 511)) & 1023u; };
        Square square;
        for (auto& v : square.vertices) v.normal = pack(x) | pack(z) << 20;
        rig.dev->wait_idle();
        std::memcpy(square_buffer.mapped, &square, sizeof square);
        rig.dev->flush_buffer(square_buffer);
        data->bones.assign(4, bone);
        data->meshes = {{skin, {0, 4, influences}, 0}};
        CHECK(rig.draw(scene, pixels));
        return static_cast<int>(pixels[4 * (32 * kSize + 32)]);
    };
    using Kind = own::CharacterColors::Kind;
    for (const Kind kind : {Kind::Skin, Kind::Cloth, Kind::Hair}) {
        data->colors[0].kind = kind;
        const int joint = shown(wide, 1, 0.6f, -0.8f), node = shown(wide, 0, 0.6f, -0.8f);
        // 0.6 and 0.8 become 2.4 and 0.8 with the stretch, and 0.15 and 0.8 against it.
        const int with = shown(even, 1, 0.9487f, -0.3162f), against = shown(even, 0, 0.1843f, -0.9829f);
        std::printf("    kind %d: joint %d, should be %d. Node %d, should be %d\n", static_cast<int>(kind), joint, with, node, against);
        CHECK(std::abs(joint - with) <= 2);
        CHECK(std::abs(node - against) <= 2);
        CHECK(with > against + 30);
    }
}

// Where a scar only partly shows the game shortens the normal and leaves it so: with half a share of a normal that leans by 0.6 the part toward the sun
// is 0.9. Made as long as one again it would be 0.95.
NXTEST(half_a_scar) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {204, 128, 128, 255, 204, 128, 128, 255}));    // leans by 0.6, half a share, full depth
    REQUIRE(rig.paint(2, {128, 128, 128, 255, 128, 128, 128, 255}));    // the same without the lean
    own::Skin skin;
    auto& g = skin.geometry;
    const auto axis = [](uint32_t off) {
        return own::Attribute{kBase + off, sizeof(Square::vertices) - off, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    };
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = axis(offsetof(Vertex, normal));
    g.tangent = axis(offsetof(Vertex, up));
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    Square square;
    const auto pack = [](float x, float z) { return (static_cast<uint32_t>(std::lround(x * 511)) & 1023u) | (static_cast<uint32_t>(std::lround(z * 511)) & 1023u) << 20; };
    for (auto& v : square.vertices) v.normal = pack(0, -1), v.up = pack(1, 0) | 1u << 30;
    rig.dev->wait_idle();
    std::memcpy(square_buffer.mapped, &square, sizeof square);
    rig.dev->flush_buffer(square_buffer);
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0;
    light->sun_direction[0] = light->sun_direction[1] = 0;
    light->sun_direction[2] = -1;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    auto& c = data->colors.emplace_back();
    for (float& v : c.scar_color) v = 1;
    data->bones = {{{{4, 0, 0, -2}, {0, 4, 0, -2}, {0, 0, 4, 0.5f}}}};
    data->meshes = {{skin, {0, 1}, 0}};
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto shown = [&](uint64_t scar, float sun) {
        c.scar = scar;
        for (float& v : light->sun_color) v = sun;
        CHECK(rig.draw(scene, pixels));
        return static_cast<int>(pixels[4 * (32 * kSize + 32)]);
    };
    using Kind = own::CharacterColors::Kind;
    for (const Kind kind : {Kind::Skin, Kind::Face}) {
        c.kind = kind;
        const int scarred = shown(1, 0.5f), wanted = shown(2, 0.45f), longer = shown(2, 0.4743f);
        std::printf("    kind %d: %d, wanted %d. As long as one it would be %d\n", static_cast<int>(kind), scarred, wanted, longer);
        CHECK(std::abs(scarred - wanted) <= 1);
        CHECK(longer > wanted + 2);
    }
}

// A scene can keep the sun on people from getting too low, and still let their skin and cloth take it where it stands. In the game only the programs of
// these two can, those of faces, hair, eyes, brows and all outlines know one direction. Here the two are opposite, and only one of them lights the square.
NXTEST(low_sun_on_people) {
    CharacterRig rig;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);                                     // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_count = 6;
    g.index_address = kBase + offsetof(Square, indices);
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};   // from (0, 0, 2) towards -z
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0, light->sun_color[i] = 0.6f, light->sun_direction[i] = i == 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->materials.resize(1);
    data->light.shade[3] = 1;
    data->light.scales = {1, 1, 1, 1};
    data->light.distance = {0, 0, 1, 1};
    auto& c = data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    using Kind = own::CharacterColors::Kind;
    for (const bool line : {false, true})
        for (const Kind kind : {Kind::Skin, Kind::Cloth, Kind::Face, Kind::Hair, Kind::Brow, Kind::Eye}) {
            if (line && kind == Kind::Eye) continue;      // eyes have no outline
            c = {};
            c.kind = kind;
            c.outline[3] = 0;
            for (float& t : c.tint) t = 0.8f;
            auto shape = skin;
            if (line) shape.geometry.index_address = kBase + offsetof(Square, back);
            data->meshes = {{shape, {0, 1}, 0, false, line}};
            int seen[4];
            for (int i = 0; i < 4; ++i) {                 // the figures' own direction in front and behind, without and with the scene's wish
                data->light.main = {0, 0, i & 1 ? -1.0f : 1.0f, i & 2 ? 1.0f : 0.0f};
                REQUIRE(rig.draw(scene, pixels));
                seen[i] = pixels[4 * (32 * kSize + 32)];
            }
            std::printf("    kind %d%s: %d %d, with the scene's wish %d %d\n", static_cast<int>(kind), line ? ", outline" : "", seen[0], seen[1], seen[2], seen[3]);
            CHECK(seen[0] > seen[1] + 30);
            CHECK(std::abs(seen[2] - seen[0]) <= 2);
            const bool body = !line && (kind == Kind::Skin || kind == Kind::Cloth);
            CHECK(std::abs(seen[3] - (body ? seen[0] : seen[1])) <= 2);
        }
}

// The sun has a weight, for the hours between day and night. It dims it on skin, cloth, hair and every outline, but not on a face.
// And the light at the camera shines in what it lights by its roughness and its colour. How strongly was calculated beforehand from the
// model that the game uses, two metres straight before the eye, as shares of what a dull white cloth shows.
NXTEST(sun_weight_and_camera_light) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 0, 255, 255, 255, 0}));
    REQUIRE(rig.paint(2, {0, 102, 255, 0, 0, 102, 255, 0}));       // metal, gloss, occlusion
    REQUIRE(rig.paint(3, {255, 102, 255, 0, 255, 102, 255, 0}));
    REQUIRE(rig.paint(4, {0, 0, 255, 0, 0, 0, 255, 0}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);                                     // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_count = 6;
    g.index_address = kBase + offsetof(Square, indices);
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};   // from (0, 0, 2) towards -z
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0, light->sun_color[i] = 0.6f, light->sun_direction[i] = i == 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->materials.resize(1);
    auto& l = data->light;
    l.shade[3] = 1;
    l.main = {0, 0, 1, 0};
    l.scales = {1, 1, 1, 1};
    l.distance = {0, 0, 1, 1};
    l.lamps = {1, 0, 1, 5};
    auto& c = data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    using Kind = own::CharacterColors::Kind;
    std::vector<uint8_t> pixels;
    const auto draw = [&](Kind kind, float tint, bool line = false) {
        c.kind = kind;
        c.outline[3] = 0;
        for (float& t : c.tint) t = tint;
        auto shape = skin;
        if (line) shape.geometry.index_address = kBase + offsetof(Square, back);
        data->meshes = {{shape, {0, 1}, 0, false, line}};
        CHECK(rig.draw(scene, pixels));
        return static_cast<int>(pixels[4 * (32 * kSize + 32)]);
    };
    for (const bool line : {false, true})
        for (const Kind kind : {Kind::Skin, Kind::Cloth, Kind::Face, Kind::Hair, Kind::Brow}) {
            l.offset[3] = 1;
            const int whole = draw(kind, 0.8f, line), weaker = draw(kind, 0.4f, line);
            l.offset[3] = 0.5f;
            const int weighed = draw(kind, 0.8f, line);
            std::printf("    kind %d%s: %d, half a sun %d, half as bright %d\n", static_cast<int>(kind), line ? ", outline" : "", whole, weighed, weaker);
            CHECK(whole > weaker + 20);
            CHECK(std::abs(weighed - (kind == Kind::Face && !line ? whole : weaker)) <= 2);
        }

    for (float& v : light->sun_color) v = 0;
    struct { const char* name; Kind kind; uint64_t picture; float tint, share; } things[] = {
        {"black cloth", Kind::Cloth, 2, 0, 0.07685f},
        {"metal on cloth", Kind::Cloth, 3, 0.8f, 1.76662f},
        {"metal in hair", Kind::Hair, 3, 0.8f, 1.76662f},
        {"black hair", Kind::Hair, 2, 0, 0.07685f},
    };
    for (const auto& t : things) {
        auto& m = data->materials[0];
        const float power = 6 / t.share;       // the white cloth shows a middle grey then
        const auto lit = [&](float strength) { l.actor = {strength, strength, strength, 1}; };
        lit(power * t.share);
        m = {};
        m.layers[0].color = 1;
        m.layers[0].surface = 4;
        const int white = draw(Kind::Cloth, 1);
        lit(power);
        m = {};
        m.layers[0].color = t.kind == Kind::Hair ? t.picture : 1;
        if (t.kind == Kind::Cloth) m.layers[0].surface = t.picture;
        const int seen = draw(t.kind, t.tint);
        std::printf("    %s: %d, wanted %d\n", t.name, seen, white);
        CHECK(white > 60 && white < 220);
        CHECK(std::abs(seen - white) <= 2);
    }
}

// In a room the legs sink into the dark. What they get instead is the room's light, from the side that the game reads there: the cube is not turned
// round in z, as it is for all other light. Here it is red on that side and blue on the other, and the head is behind the figure.
NXTEST(feet_in_a_room) {
    CharacterRig rig;
    REQUIRE(rig.init());
    ImageDesc desc;
    desc.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    desc.width = desc.height = 4;
    desc.array_layers = 6;
    desc.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    REQUIRE(rig.dev->create_image(desc, &probes[0]) == VK_SUCCESS);
    REQUIRE(rig.dev->submit_once([&](VkCommandBuffer cb) {
        own::image_barrier(cb, probes[0].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
        for (uint32_t side = 0; side < 6; ++side) {
            VkClearColorValue color = {};
            if (side >= 4) color.float32[side == 4 ? 0 : 2] = 0.1f;      // +z and -z
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, side, 1};
            vkCmdClearColorImage(cb, probes[0].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        }
        own::image_barrier(cb, probes[0].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
    }));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 9;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sun_color[i] = light->sky_color[i] = light->ground_color[i] = 0;
    light->irradiance = 1;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{1, 0, 0, -0.5f}, {0, 1, 0, -0.5f}, {0, 0, 1, 0.5f}}}};
    data->materials.resize(1);
    data->sun_weight = 0;
    auto& c = data->colors.emplace_back();
    c.detail[0] = 2;                     // all of it is lower than the feet
    c.detail[1] = c.detail[2] = 1;
    c.head[3] = 1;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    for (const auto kind : {own::CharacterColors::Kind::Skin, own::CharacterColors::Kind::Cloth})
        for (const float head : {-9.0f, 9.0f}) {
            c.kind = kind;
            c.head[2] = head;
            REQUIRE(rig.draw(scene, pixels));
            const uint8_t* p = &pixels[4 * (32 * kSize + 32)];
            std::printf("    head at %.0f: %d %d %d\n", head, p[0], p[1], p[2]);
            CHECK(head < 0 ? p[0] > p[2] + 40 : p[2] > p[0] + 40);
        }
}

// Where the sun's shadow of the world ends on a person. The game looks at five uneven spots of its map there, up to two and a half texels away, and at
// none in the middle: the texels would show as squares. Check both axes of our five-point disk.
NXTEST(sun_shadow_edge_on_people) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    // A texel of the map is 8 cm wide. The board's corner is on one, and its shadow falls 0.6 to the left.
    constexpr float kTexel = 0.08f, kTurn = 0.70710678f, kHalf = 1024 * kTexel, kLeft = 0.8f - 7 * kTexel / kTurn;
    world->instances = {{{2, 0, 0, kLeft, 0, 2, 0, 0, 0, 0, 1, 0.8f}}};
    auto& s = world->sun;
    s.count = 2;
    s.sphere[0][3] = s.sphere[1][3] = kHalf;
    for (unsigned i = 0; i < 2; ++i) {
        auto& m = s.clip[i];
        m[0] = kTurn / kHalf;
        m[2] = -m[0];
        m[5] = 1 / kHalf;
        m[8] = m[10] = 0.5f * m[0];
        m[11] = 0.5f;
        s.bias[i] = 0.0005f;
        s.texel[i] = 1.0f / 2048;
    }
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = kTurn;
    light->sun_direction[1] = 0;
    light->shadow_strength = 1;
    skin.joints = {kBase + offsetof(Vertex, joints), sizeof(Square::vertices) - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8_UINT};
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0.2f}}}};
    data->materials.resize(1);
    data->materials[0].layers[0].color = 1;
    data->meshes = {{skin, {0, 1, 1}, 0}};
    data->meshes[0].blended = true;   // casts nothing itself
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    scene.light = light;
    std::vector<uint8_t> pixels;
    // What the pixel shows for each tenth of the sun, without anything in between
    const std::array<float, 3> full = {light->sun_color[0], light->sun_color[1], light->sun_color[2]};
    int shown[11];
    world->instances[0].world[3] = 50;
    for (int i = 0; i <= 10; ++i) {
        for (int c = 0; c < 3; ++c) light->sun_color[c] = full[c] * float(i) * 0.1f;
        REQUIRE(rig.draw(scene, pixels));
        shown[i] = pixels[4 * (32 * kSize + 24)];
    }
    std::printf("    shown %d to %d, %d\n", shown[0], shown[9], shown[10]);
    CHECK(shown[10] > shown[0] + 60 && shown[10] > shown[9]);
    world->instances[0].world[3] = kLeft;
    REQUIRE(rig.draw(scene, pixels));
    const auto first = pixels;
    const auto seen = [&](int x, int y) {
        const float v = pixels[4 * (y * kSize + x)];
        int i = 0;
        while (i < 9 && v > float(shown[i + 1])) ++i;
        return (float(i) + (v - float(shown[i])) / float(std::max(shown[i + 1] - shown[i], 1))) * 0.1f;
    };
    // Reconstruct the disk in texels from its polar coordinates. The angles in degrees
    // are the five draws of random.Random(173254).randrange(360) in lighting.glsl.
    // A spot is lit until all four texels around it have the board. Only then is the
    // blend as deep as the board. Without temporal smoothing subtract the centre.
    constexpr int degrees[] = {280, 12, 112, 188, 63}, sixteenths[] = {6, 14, 15, 16, 20};
    float disk[2][5], middle[2][5];
    for (int j = 0; j < 5; ++j) {
        const float angle = degrees[j] * std::acos(-1.0f) / 180, radius = sixteenths[j] / 8.0f;
        disk[0][j] = radius * std::cos(angle);
        disk[1][j] = -radius * std::sin(angle);
    }
    for (int a = 0; a < 2; ++a) {
        float mean = 0;
        for (float v : disk[a]) mean += v / 5;
        for (int j = 0; j < 5; ++j) middle[a][j] = disk[a][j] - mean;
    }
    const auto wanted = [](float into, const float (&spots)[5]) {
        float sum = 0;
        for (float spot : spots) sum += into + spot < 0.5f;
        return sum * 0.2f;
    };
    const auto close = [](float into, const float (&spots)[5]) { return std::any_of(spots, spots + 5, [&](float s) { return std::abs(into + s - 0.5f) < 0.03f; }); };
    int skipped = 0;
    float worst[2] = {};
    for (int x = 1; x < 30; ++x) {     // far from the board's other edge
        const float at = (float(x) + 0.5f) / (kSize / 2) - 1, into = (at - (kLeft - 0.6f)) * kTurn / kTexel;
        if (close(into, middle[0])) { ++skipped; continue; }
        const float want = wanted(into, middle[0]), is = seen(x, kSize * 3 / 4);
        std::printf("    across %d: %.3f, wanted %.3f\n", x, is, want);
        worst[0] = std::max(worst[0], std::abs(is - want));
    }
    for (int y = 18; y < 46; ++y) {
        const float at = (float(y) + 0.5f) / (kSize / 2) - 1, want = wanted(at / kTexel, middle[1]), is = seen(25, y);
        if (close(at / kTexel, middle[1])) { ++skipped; continue; }
        std::printf("    down %d: %.3f, wanted %.3f\n", y, is, want);
        worst[1] = std::max(worst[1], std::abs(is - want));
    }
    CHECK(worst[0] < 0.05f && worst[1] < 0.05f && skipped < 12);
    // A person reads one map, also where those of the world blend: here within a metre of the end of the first ball, whose map alone has the board.
    const auto fits = s;
    s.inverse_fade = 1;
    world->draws[0].bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    s.area[1] = 10;                   // the second map holds this place too, but nothing as small as the board
    for (const float beyond : {-0.25f, 0.25f}) {
        const float ball[4] = {-0.2f, 0.5f, 0.2f - 10 - beyond, 10};
        std::copy_n(ball, 4, s.sphere[0]);
        REQUIRE(rig.draw(scene, pixels));
        std::printf("    %.2f m past the first ball: %.2f of the sun\n", beyond, seen(25, kSize * 3 / 4));
        CHECK(std::abs(seen(25, kSize * 3 / 4) - (beyond < 0 ? 0.0f : 1.0f)) < 0.05f);
    }
    world->draws[0].bounds = {};
    // Outside of all balls it is the fourth map, however many there are.
    s.count = 5;
    for (unsigned i = 0; i < 5; ++i) {
        std::copy_n(fits.clip[0], 12, s.clip[i]);
        if (i != 3) s.clip[i][3] = 3;
        s.bias[i] = 0.0005f;
        s.texel[i] = 1.0f / 2048;
        if (i > 3) continue;
        const float ball[4] = {0, 0, -50, 1};
        std::copy_n(ball, 4, s.sphere[i]);
    }
    for (int i = 0; i < 4; ++i) REQUIRE(rig.draw(scene, pixels));   // each distant map has its turn
    std::printf("    outside of all balls: %.2f of the sun\n", seen(25, kSize * 3 / 4));
    CHECK(seen(25, kSize * 3 / 4) < 0.05f);
    s = fits;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == first);           // the closest map was of another size in between, and is back on the game's grid
    // Without smoothing over time nothing changes with the frame. With it the spots are not moved, and turn from pixel to pixel by the frame.
    const auto still = pixels;
    s.turn = 13.25f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == still);
    own::Smoothing taa{render_status::Backend::Taau};
    taa.guides = true;
    REQUIRE(rig.draw(scene, pixels, false, taa));
    const auto turned = pixels;
    const auto* guides = rig.own_renderer.guides();
    REQUIRE(guides && guides->fresh);
    const auto rotated = [&](int x, int y, float into) {
        const float t = (float(x) + s.turn) * 0.06711056f + (float(y) + s.turn) * 0.00583715f, u = 52.982918f * (t - std::floor(t));
        const float angle = 6.2831853f * (u - std::floor(u));
        float spots[5];
        for (int j = 0; j < 5; ++j) spots[j] = std::cos(angle) * disk[0][j] + std::sin(angle) * disk[1][j];
        return wanted(into, spots);
    };
    const auto distance = [&](float x) { return ((x + 0.5f) / (kSize / 2) - 1 - (kLeft - 0.6f)) * kTurn / kTexel; };
    float off = 0, pixel_error = 0;
    int checked = 0;
    for (int x = 1; x < 30; ++x) {
        const float into = distance(float(x));
        float want = 0, is = 0;
        for (int y = 42; y < 62; ++y) {     // the mean of a column, which the smoothing keeps
            const float actual = seen(x, y);
            want += rotated(x, y, into) / 20;
            is += actual / 20;
            // A wrong turn can give the right mean. Predict each pixel of the edge with the
            // first frame's half-pixel Gaussian, before any earlier turns have been gathered.
            float sum = 0, weight = 0;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) {
                    const float dx = i - guides->jitter[0], dy = j - guides->jitter[1];
                    const float w = std::exp(-2 * (dx * dx + dy * dy));
                    sum += w * rotated(x + i, y + j, distance(x + dx));
                    weight += w;
                }
            const float expected = sum / weight;
            if (expected > 0.1f && expected < 0.9f) {
                pixel_error += std::abs(actual - expected);
                ++checked;
            }
        }
        std::printf("    turned %d: %.3f, wanted %.3f\n", x, is, want);
        off = std::max(off, std::abs(is - want));
    }
    REQUIRE(checked > 100);
    std::printf("    %d edge pixels, mean absolute error %.4f, worst column %.4f\n", checked, pixel_error / checked, off);
    CHECK(pixel_error / checked < 0.03f);
    CHECK(off < 0.05f);
    s.turn = 9.52f;
    REQUIRE(rig.draw(scene, pixels, false, taa));
    CHECK(pixels != turned);
}

// The point that looks at the sun's maps is moved off the surface first: on clothes along their bumps, on skin along the smooth mesh.
NXTEST(shadow_step_on_bumps) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(2, {204, 128, 255, 255, 204, 128, 255, 255}));   // leans .6 to the right
    REQUIRE(rig.paint(3, {128, 128, 255, 255, 128, 128, 255, 255}));   // flat
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.tangent = {kBase + offsetof(Vertex, along), sizeof(Square::vertices) - offsetof(Vertex, along), sizeof(Vertex), VK_FORMAT_R8G8B8A8_SNORM};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    // The sun stands to the right. The board is .6 behind the figure and starts at .01, so the shadow of its edge falls .6 to the left of that, less the step.
    // Keep the shadow filter narrower than a screen pixel here. This test measures
    // the step along the normal. sun_shadow_edge_on_people checks the filter itself.
    constexpr float kTurn = 0.70710678f, kHalf = 4, kStep = 0.32f;
    world->instances = {{{2, 0, 0, 0.01f, 0, 2, 0, 0, 0, 0, 1, 0.8f}}};
    auto& s = world->sun;
    s.count = 2;
    s.sphere[0][3] = s.sphere[1][3] = kHalf;
    for (unsigned i = 0; i < 2; ++i) {
        auto& m = s.clip[i];
        m[0] = kTurn / kHalf;
        m[2] = -m[0];
        m[5] = 1 / kHalf;
        m[8] = m[10] = 0.5f * m[0];
        m[11] = 0.5f;
        s.bias[i] = 0.0005f;
        s.texel[i] = 1.0f / 2048;
        s.normal[i] = kStep;
    }
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = kTurn;
    light->sun_direction[1] = 0;
    light->shadow_strength = 1;
    skin.joints = {kBase + offsetof(Vertex, joints), sizeof(Square::vertices) - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8_UINT};
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0.2f}}}};
    auto& layer = data->materials.emplace_back().layers[0];
    layer.color = 1;
    auto& c = data->colors.emplace_back();
    data->meshes = {{skin, {0, 1, 1}, 0}};
    data->meshes[0].blended = true;   // casts nothing itself
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    scene.light = light;
    // Measure the shadow edge halfway between full sun and full shade.
    // Use the two plateaus on this material, both before the board itself enters the view.
    const auto lit = [&](own::CharacterColors::Kind kind, uint64_t bumps) {
        c.kind = kind;
        layer.normal = bumps;
        std::vector<uint8_t> pixels;
        const bool drawn = rig.draw(scene, pixels);
        CHECK(drawn);
        if (!drawn) return 0.0f;
        const auto at = [&](int x) { return float(pixels[4 * (kSize / 2 * kSize + x)]); };
        const float bright = at(1), dark = at(30), half = (bright + dark) / 2;
        CHECK(bright > dark + 40);
        for (int x = 2; x <= 30; ++x)
            if (at(x) <= half && at(x - 1) > half)
                return x - 0.5f + (at(x - 1) - half) / (at(x - 1) - at(x));
        return -1.0f;
    };
    using Kind = own::CharacterColors::Kind;
    const float smooth = lit(Kind::Cloth, 3), bumped = lit(Kind::Cloth, 2), skin_smooth = lit(Kind::Skin, 3), skin_bumped = lit(Kind::Skin, 2);
    std::printf("    lit: cloth %.2f, with bumps %.2f; skin %.2f, with bumps %.2f\n", smooth, bumped, skin_smooth, skin_bumped);
    // The flat step takes .32 off the .6. The bumped one is .192 to the right and .256 ahead, which leaves .536: .256 of half a picture more to the left.
    CHECK(std::abs(smooth - (1 + 0.01f - 0.6f + kStep) * kSize / 2) < 2);
    CHECK(std::abs(smooth - bumped - 0.256f * kSize / 2) < 1.5f);
    CHECK(std::abs(skin_smooth - skin_bumped) < 0.5f);
}

NXTEST(character_live_shadow) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 0, 255, 255, 255, 255}));
    REQUIRE(rig.paint(5, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(6, {0, 0, 0, 0, 0, 0, 0, 0}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.2f}}};
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = 0.70710678f;
    light->sun_direction[1] = 0;
    light->shadow_radius[0] = 1.5f;
    light->shadow_radius[1] = 4;
    skin.joints = {kBase + offsetof(Vertex, joints), sizeof(Square::vertices) - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8_UINT};
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-2, 0), bone(0, -0.25f)};
    data->bones[1].row[2][3] = 0.8f;
    data->materials.resize(1);
    data->materials[0].layers[0].color = 1;
    data->meshes = {{skin, {0, 2, 1}, 0}};
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    scene.light = light;
    std::vector<uint8_t> pixels;
    const auto red = [&](int x) { return pixels[4 * (32 * kSize + x)]; };
    REQUIRE(rig.draw(scene, pixels));
    // The joint lifts the square 0.6 above the receiver. Its shadow is to the left, at pixels 13..28.
    const int lit = red(5), shade = red(24);
    CHECK(lit > shade + 30 && red(16) == shade);
    CHECK_EQ(rig.own_renderer.stats().shadow_maps, 2u);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 4u);
    // The shadow does not read a figure's edge, so another format of it makes another body and no other shadow.
    static std::atomic<int> bodies, shadows;
    bodies = shadows = 0;
    own::pipeline_result_for_test = [](const char* name) {
        bodies += std::string_view(name) == "people";
        shadows += std::string_view(name) == "people, shadow";
        return VK_SUCCESS;
    };
    data->meshes[0].skin.edge = {kBase + offsetof(Vertex, bend), sizeof(Square::vertices) - offsetof(Vertex, bend), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UNORM};
    const bool drawn = rig.draw(scene, pixels);
    own::pipeline_result_for_test = nullptr;
    data->meshes[0].skin.edge = {};
    CHECK(drawn && red(24) == shade);
    CHECK_EQ(bodies.load(), 1);
    CHECK_EQ(shadows.load(), 0);
    // A figure made of light lets a quarter of the light through, in fine holes.
    data->colors.resize(1);
    data->colors[0].kind = own::CharacterColors::Kind::Skin;
    const auto across = [&] {
        CHECK(rig.draw(scene, pixels));
        int sum = 0;
        for (int y = 24; y < 40; ++y)
            for (int x = 16; x < 24; ++x) sum += pixels[4 * (y * kSize + x)];
        return sum / 128;
    };
    const int whole = across();
    data->colors[0].coverage = 0.5f;
    CHECK_EQ(across(), whole);            // of someone who fades the shadow stays
    data->colors[0].coverage = 1;
    data->colors[0].special = 2;
    const int pierced = across();
    std::printf("    shadow of a body %d, of light %d, lit %d\n", whole, pierced, lit);
    CHECK(std::abs(whole - shade) <= 1 && pierced > shade + (lit - shade) / 8 && pierced < shade + (lit - shade) / 2);
    data->materials[0].cut_out = true;    // and it has the holes of its cloth too. Skin has none
    data->colors[0].kind = own::CharacterColors::Kind::Cloth;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(16) == lit && red(24) < lit);
    data->colors.clear();
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(16) == lit && red(24) == shade);
    CHECK_EQ(rig.own_renderer.stats().shadow_maps, 0u);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 2u);
    // Scenery whose texture with the holes is not there: neither a card nor its shadow.
    data->meshes[0].scenery = true;
    data->materials[0].layers[0].color = 99;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().dropped, 1u);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
    CHECK(red(24) == lit);
    data->meshes[0].scenery = false;
    data->materials[0].layers[0].color = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(24) == shade);
    // Move the joint by 16 pixels. The hole moves with it and the old shadow disappears.
    data->bones[1].row[0][3] = 0.5f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(24) == lit && red(32) == lit && red(40) == shade);
    CHECK_EQ(rig.own_renderer.stats().shadow_copies, 2u);
    CHECK_EQ(rig.own_renderer.stats().shadow_dropped, 0u);
    data->meshes[0].blended = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
    CHECK(red(40) == lit);

    // Exercise the personal maps on their own, with a hole before the last
    // slot, then the full-size tile and a switch back to sun maps.
    world->sun_shadows = false;
    world->self_shadows = 1;
    data->meshes[0].blended = false;
    for (unsigned slot : {15u, 0u}) {
        auto& map = world->personal[slot];
        map.size = slot ? 512 : 2048;
        map.clip[0] = map.clip[5] = map.clip[10] = 1;
        data->meshes[0].person = slot + 1;
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(rig.own_renderer.stats().shadow_maps, 0u);
        CHECK_EQ(rig.own_renderer.stats().shadow_draws, 1u);
        CHECK_EQ(rig.own_renderer.stats().shadow_dropped, 0u);
        CHECK_EQ(rig.own_renderer.stats().personal_maps, 1u);
        CHECK_EQ(rig.own_renderer.stats().personal_draws, 1u);
        CHECK(red(24) == lit);    // the personal map must never reach the ground
        map = {};
    }
    // A hidden substitute above the right half of the body belongs to
    // the last slot. Changing only the receiver reveals the same pixels.
    auto& personal = world->personal[15];
    personal.size = 512;
    personal.clip[0] = personal.clip[5] = personal.clip[10] = 1;
    data->meshes[0].person = 0;
    data->meshes[0].receiver = 16;
    data->materials[0].cut_out = false;
    data->colors.emplace_back().kind = own::CharacterColors::Kind::Skin;
    data->bones.push_back(data->bones[0]);
    auto fine_proxy = data->meshes[0];
    fine_proxy.pose.first = 2;
    fine_proxy.person = 16;
    fine_proxy.receiver = 0;
    fine_proxy.fine_only = true;
    data->bones.push_back(data->bones[1]);
    data->bones[3].row[2][3] = 0.95f;
    data->bones[3].row[0][3] = 0.75f;
    data->meshes.push_back(fine_proxy);
    data->fine_shapes = 1;
    REQUIRE(rig.draw(scene, pixels));
    const int shadowed = red(60), open = red(52);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 1u);
    CHECK(open > shadowed + 20);
    // Of someone who fades this shadow thins out with them, whole as it is in the sun's maps. The body that it falls on does not fade here.
    data->materials.push_back(data->materials[0]);
    data->colors.push_back(data->colors[0]);
    data->meshes.back().material_index = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(red(60), shadowed);
    // Coverage punches holes in the map. A single pixel can miss every remaining texel
    // after the disk turns. Compare the same patch inside the shadow at each coverage.
    const auto fine = [&] {
        int sum = 0;
        for (int y = 24; y < 40; ++y)
            for (int x = 58; x < 62; ++x) sum += pixels[4 * (y * kSize + x)];
        return sum / 64.0f;
    };
    float last = fine();
    CHECK(std::abs(last - shadowed) <= 2);
    for (const float left : {0.6f, 0.3f}) {
        data->colors[1].coverage = left;
        REQUIRE(rig.draw(scene, pixels));
        const float now = fine();
        std::printf("    a fine shadow with %.1f left: %.2f, whole %d, none %d\n", left, now, shadowed, open);
        CHECK(now > last + 3 && now < open);
        last = now;
    }
    data->colors[1].coverage = 0;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(std::abs(fine() - open) <= 2);
    data->meshes.back().material_index = 0;
    data->materials.pop_back();
    data->colors.pop_back();
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(red(60), shadowed);
    // On land with a light of its own the fine shadow works by the ramp alone: with one that is the same everywhere there is none. The light is
    // slanted, as the ordinary one takes more away there.
    {
        auto& c = data->colors[0];
        auto& l = light->land;
        c.ramp = 5;
        for (float& t : c.tint) t = 0.1f;
        REQUIRE(rig.draw(scene, pixels));
        std::printf("    in the sun: %d in the fine shadow, %d beside it\n", red(60), red(52));
        CHECK(red(52) >= red(60) + 3);           // 0.7 + 0.3 * 0.707 of the light: about four steps here
        l.mask = 6;
        l.scale[0] = l.scale[1] = 0.5f;
        l.shift[0] = l.shift[1] = 1;
        l.strength[0] = 1;
        l.way[0] = 0.8f, l.way[2] = 0.6f;
        std::fill_n(l.color, 3, 1.0f);
        l.stops = 14.6f;
        REQUIRE(rig.draw(scene, pixels));
        std::printf("    on that land: %d in the fine shadow, %d beside it\n", red(60), red(52));
        CHECK(red(52) > 40 && red(52) < 250);
        CHECK_EQ(red(60), red(52));
        l = {};
        c = {};
        c.kind = own::CharacterColors::Kind::Skin;
    }
    // The proxy is still inside the depth range, the receiver is
    // beyond its far end. Sideways misses must still be lit.
    personal.clip[11] = -.875f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(red(60), shadowed);
    CHECK_EQ(red(52), open);
    personal.clip[11] = 0;
    data->meshes[0].receiver = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(60) > shadowed + 20);
    CHECK_EQ(red(52), open);
    const auto reference = pixels;
    // Tilt a tall, narrow map through the receiving triangle. Even
    // on the smallest tile the surface must never shade itself.
    data->meshes[0].receiver = 16;
    data->bones[3] = data->bones[1];
    personal.size = 1024;
    personal.clip[0] = 2 / .7f;
    personal.clip[3] = -.75f * personal.clip[0];
    personal.clip[5] = 2 / 1.7f;
    personal.clip[9] = 1.73205f / 1.8f;
    personal.clip[10] = 1 / 1.8f;
    personal.depth = 1.8f;
    personal.height = .7f;
    personal.width = .3f;
    for (int i = 0; i < 8; ++i) {
        personal.clip[7] = float(i) / 512;
        REQUIRE(rig.draw(scene, pixels));
        for (int x = 50; x < 63; ++x) CHECK_EQ(red(x), reference[4 * (32 * kSize + x)]);
    }
    // Steeper, on the largest tile: across three of its points the surface gets deeper by just the allowance. The spots of the disc lie
    // 2.5 points away at most, so a blend of four depths stays below it. One of the four alone can lie a point farther, above it.
    personal.size = 512;
    personal.height = personal.width = 0;
    personal.clip[0] = 1;
    personal.clip[3] = 0;
    personal.clip[5] = .25f;
    personal.clip[9] = .341f;
    personal.clip[10] = .5f;
    personal.clip[11] = .25f;
    personal.depth = 1 / .605f;
    for (int i = 0; i < 8; ++i) {
        personal.clip[7] = float(i) / 8192;
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(rig.own_renderer.stats().personal_draws, 1u);
        for (int y = 20; y < 44; ++y)
            for (int x = 50; x < 63; ++x) CHECK_EQ(int(pixels[4 * (y * kSize + x)]), int(reference[4 * (y * kSize + x)]));
    }
    // The same along the map's other axis.
    personal.clip[0] = .25f;
    personal.clip[5] = 1;
    personal.clip[7] = personal.clip[9] = 0;
    personal.clip[8] = .341f;
    personal.clip[11] = 0;
    for (int i = 0; i < 8; ++i) {
        personal.clip[3] = float(i) / 8192;
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(rig.own_renderer.stats().personal_draws, 1u);
        for (int y = 20; y < 44; ++y)
            for (int x = 50; x < 63; ++x) CHECK_EQ(int(pixels[4 * (y * kSize + x)]), int(reference[4 * (y * kSize + x)]));
    }
    personal.fade = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
    CHECK(red(60) > shadowed + 20);
    data->meshes[0].receiver = 0;
    data->fine_shapes = 0;
    data->meshes.resize(1);
    data->bones.resize(2);
    data->colors.clear();
    data->materials[0].cut_out = true;
    world->self_shadows = 0;
    world->sun_shadows = true;
    data->meshes[0].person = 0;
    REQUIRE(rig.draw(scene, pixels));
    // When the map has its own list an ordinary body without a proxy casts nothing.
    data->meshes[0].blended = false;
    data->sun_lists = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
    CHECK(red(40) == lit);
    // A depth-only shape in the game's third list reaches both of our
    // boxes here. It shares the pose and adds no colour or motion draw.
    auto proxy = data->meshes[0];
    proxy.sun_maps = 4;
    proxy.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    data->colors.resize(2);
    data->colors[1].kind = own::CharacterColors::Kind::Unknown;
    data->materials.resize(2);
    proxy.material_index = 1;
    data->meshes.push_back(proxy);
    data->sun_shapes = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 2u);
    CHECK_EQ(rig.own_renderer.stats().instances, 2u);
    CHECK_EQ(rig.own_renderer.stats().dropped, 0u);
    CHECK(red(40) == shade);
    // Raise both joints past the near box (1.5), then the far box (4).
    // The game's bit does not change as our boxes move relative to it.
    const auto pose = data->bones;
    for (auto& joint : data->bones) joint.row[1][3] = 2;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 1u);
    for (auto& joint : data->bones) joint.row[1][3] = 6;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
    CHECK(red(40) == lit);
    data->bones = pose;
    data->materials.resize(1);
    data->colors.clear();
    data->meshes.pop_back();
    data->sun_shapes = 0;
    data->sun_lists = false;

    // A second character under the first should see only the scenery shadow.
    auto& caster = data->meshes.front();
    caster.blended = false;
    data->materials[0].cut_out = false;
    data->bones[1].row[0][3] = 0;
    data->bones.push_back(bone(-2, 0));
    data->bones.push_back(bone(-0.5f, -0.25f));
    data->bones.back().row[2][3] = 0.3f;
    auto receiver = caster;
    receiver.pose.first = 2;
    data->meshes.push_back(receiver);
    REQUIRE(rig.draw(scene, pixels));
    const int face = red(24);
    CHECK_EQ(rig.own_renderer.stats().shadow_maps, 0u);
    CHECK_EQ(rig.own_renderer.stats().shadow_copies, 2u);
    // The same with the game's maps. The bounds that people read hold no people, and all bounds follow what moves.
    {
        const auto pose = data->bones;
        three_sun_maps(*world, light->sun_direction);
        world->people_cast = false;
        REQUIRE(rig.draw(scene, pixels));
        const int alone = red(24);
        world->people_cast = true;
        REQUIRE(rig.draw(scene, pixels));
        CHECK_EQ(red(24), alone);
        const auto before = pixels;
        data->bones[0].row[0][3] += 0.6f;
        data->bones[1].row[0][3] += 0.6f;
        REQUIRE(rig.draw(scene, pixels));
        const auto moved = pixels;
        CHECK(moved != before);
        rig.own_renderer.discard();               // measures everything anew
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixels == moved);
        world->sun = {};
        data->bones = pose;
        REQUIRE(rig.draw(scene, pixels));
    }
    world->people_cast = false;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(24) == face);
    CHECK_EQ(rig.own_renderer.stats().shadow_copies, 0u);
    world->people_cast = true;
    data->meshes[1].scenery = true;   // a flag at the same place does see the cast
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(24) + 30 < face);
    CHECK_EQ(rig.own_renderer.stats().shadow_copies, 4u);
    data->meshes[0].scenery = true;
    data->meshes[1].scenery = false;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(red(24) + 30 < face);       // moving flag casts on a person
    CHECK_EQ(rig.own_renderer.stats().shadow_maps, 0u);
    // All joints of both meshes are now outside both maps. No live layers.
    for (auto& m : data->meshes) m.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    for (auto& b : data->bones) b.row[0][3] += 20.0f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().shadow_copies, 0u);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, 0u);
}

// What only the sun, only the mask or only a person's own map gets lies in one list with the bodies, in any order.
// Each must change its own part of the picture and nothing else, however the others are sorted and batched.
// One rule has no case here: a person's own map leaves out nobody for lying outside the sun's area (`!range` in CharactersPart::submit). Today the
// own maps are drawn before the sun marks whom it reaches, and those marks start anew in every frame. The rule matters once that order changes.
NXTEST(shapes_of_single_passes) {
    CharacterRig rig;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, up), sizeof(Square::vertices) - offsetof(Vertex, up), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.2f}}};
    world->self_shadows = 2;
    for (const int slot : {2, 15}) {
        auto& map = world->personal[slot];
        map.size = 512;
        map.clip[0] = map.clip[5] = map.clip[10] = 1;
    }
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = 0.70710678f;
    light->sun_direction[1] = 0;
    light->shadow_radius[0] = 1.5f;
    light->shadow_radius[1] = 4;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    auto& color = data->colors.emplace_back();
    color.kind = own::CharacterColors::Kind::Skin;
    color.root_y = -1;
    data->figures.fill[1] = {1, 0, 0, 1};
    data->figures.line[1] = {0, 1, 0, 1};
    data->figures.scale = 15;
    data->figures.strength = 1;
    data->sun_lists = true;
    const auto place = [&](float x, float z) {
        own::CharacterMesh m;
        m.skin = skin;
        m.pose.first = static_cast<uint32_t>(data->bones.size());
        m.pose.count = 1;
        m.material_index = 0;
        m.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
        data->bones.push_back(bone(x, -0.25f));
        data->bones.back().row[2][3] = z;
        return m;
    };
    auto body = place(0.5f, 0.8f), mask = place(-0.25f, 0.1f), sun = place(-0.4f, 0.8f), far = place(500, 0.8f);
    auto own = place(0.75f, 0.95f), foreign = place(0.25f, 0.95f);
    body.receiver = 16;
    mask.mask_only = true;
    mask.figure = 2;
    mask.figure_order = 1;
    sun.sun_maps = far.sun_maps = 4;
    own.fine_only = foreign.fine_only = true;
    own.person = 16;
    foreign.person = 3;    // over the left half of the body, which takes nothing from this slot

    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    scene.light = light;
    const auto draw = [&](std::vector<own::CharacterMesh> meshes, std::vector<uint8_t>& pixels) {
        data->mask_rows = data->mask_shapes = data->sun_shapes = data->fine_shapes = 0;
        for (const auto& m : meshes) {
            data->mask_rows = data->mask_shapes += m.mask_only;
            data->sun_shapes += m.sun_maps != 0;
            data->fine_shapes += m.fine_only;
        }
        data->meshes = std::move(meshes);
        return rig.draw(scene, pixels);
    };
    std::vector<uint8_t> base, pixels;
    REQUIRE(draw({body}, base));
    const uint32_t draws = rig.own_renderer.stats().draws + 2;   // the mask's row, and laying it over the picture. What is only for the sun or for a fine shadow adds none
    // Whether the sun reaches a shape is asked of that shape, not of the body, which stands before it in the list.
    REQUIRE(draw({body, far}, pixels));
    CHECK(pixels == base);
    CHECK_EQ(rig.own_renderer.stats().shadow_draws, rig.own_renderer.stats().shadow_maps);
    auto expected = base;
    // By itself: the columns it may touch, from the first to behind the last.
    const auto alone = [&](std::vector<own::CharacterMesh> meshes, uint32_t from, uint32_t to) {
        if (!draw(std::move(meshes), pixels)) return false;
        uint32_t inside = 0, outside = 0;
        for (uint32_t i = 0; i < kSize * kSize; ++i) {
            if (std::memcmp(&pixels[4 * i], &base[4 * i], 4) == 0) continue;
            ++(i % kSize >= from && i % kSize < to ? inside : outside);
            std::memcpy(&expected[4 * i], &pixels[4 * i], 4);
        }
        CHECK(inside > 50);
        CHECK_EQ(outside, 0u);
        return true;
    };
    REQUIRE(alone({body, sun}, 0, 18));
    REQUIRE(alone({body, mask}, 24, 40));
    REQUIRE(alone({body, own, foreign}, 54, 64));

    const std::array<const own::CharacterMesh*, 5> shapes = {&body, &mask, &sun, &own, &foreign};
    std::array<int, 5> order = {0, 1, 2, 3, 4};
    uint32_t wrong = 0;
    // The still world, one draw for each map, is drawn again now and then.
    do {
        std::vector<own::CharacterMesh> meshes;
        for (const int i : order) meshes.push_back(*shapes[i]);
        REQUIRE(draw(std::move(meshes), pixels));
        const auto& s = rig.own_renderer.stats();
        const bool same = pixels == expected && s.shadow_draws == 4 + s.shadow_maps && s.personal_draws == 2 && s.instances == 2 && s.draws == draws &&
                          !s.dropped && !s.shadow_dropped;
        if (!same && !wrong++)
            std::printf("    first at %d%d%d%d%d: the picture is %s, %u shadow draws, %u of them personal, %u instances, %u draws for %u, %u and %u dropped\n",
                        order[0], order[1], order[2], order[3], order[4], pixels == expected ? "right" : "wrong", s.shadow_draws, s.personal_draws, s.instances,
                        s.draws, draws, s.dropped, s.shadow_dropped);
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK_EQ(wrong, 0u);
}

// Seen from above a unit that has acted is a grey, dark figure. Close up it keeps its colours, and so do some solid parts of a crowd.
NXTEST(units_that_have_acted) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 64, 64, 255, 255, 64, 64, 255}));
    // The same as it has to look after its turn: .27 of its largest channel and .03 of its own colour.
    REQUIRE(rig.paint(2, {77, 71, 71, 255, 77, 71, 71, 255}));
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {kBase + offsetof(Vertex, normal), sizeof(Square::vertices) - offsetof(Vertex, normal), sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 2;
    auto data = std::make_shared<own::Characters>();
    data->bones = {bone(-0.75f, -0.75f)};
    data->meshes = {{skin, {0, 1}, 0}};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    using Kind = own::CharacterColors::Kind;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto pixel = [&] { return std::to_array<int>({pixels[4 * (16 * kSize + 16)], pixels[4 * (16 * kSize + 16) + 1], pixels[4 * (16 * kSize + 16) + 2]}); };
    const auto spread = [](const auto& p) { return std::max({p[0], p[1], p[2]}) - std::min({p[0], p[1], p[2]}); };
    for (const Kind kind : {Kind::Cloth, Kind::Skin, Kind::Plain}) {
        c = {};
        c.kind = kind;
        data->meshes[0].blended = false;
        data->acted_share = 1;
        REQUIRE(rig.draw(scene, pixels));
        const auto fresh = pixel();
        REQUIRE(spread(fresh) > 30);
        c.rim[2] = 1;
        REQUIRE(rig.draw(scene, pixels));
        const auto acted = pixel();
        if (kind == Kind::Plain) {
            CHECK(acted == fresh);
            continue;
        }
        CHECK(acted[0] < fresh[0] && acted[0] > 0 && acted[0] >= acted[1]);
        CHECK(spread(acted) * 4 < spread(fresh));
        c.rim[2] = 0;
        data->materials[0].layers[0].color = 2;
        REQUIRE(rig.draw(scene, pixels));
        const auto painted = pixel();
        std::printf("    fresh %d %d %d, acted %d %d %d, painted so %d %d %d\n", fresh[0], fresh[1], fresh[2], acted[0], acted[1], acted[2], painted[0], painted[1],
                    painted[2]);
        for (int i = 0; i < 3; ++i) CHECK(std::abs(acted[i] - painted[i]) <= 1);
        c.rim[2] = 1;
        data->materials[0].layers[0].color = 1;
        data->acted_share = 0;                  // close up
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel() == fresh);
        data->acted_share = 1;
        c.keeps_color = true;                   // of a crowd: solid it stays, see-through it does not
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel() == fresh);
        data->meshes[0].blended = true;
        REQUIRE(rig.draw(scene, pixels));
        CHECK(pixel() == acted);
    }

    // The glow of a garment turns grey with it: a tenth of the colour's strength is left.
    c = {};
    c.kind = Kind::Cloth;
    data->meshes[0].blended = false;
    data->materials[0].glow[0] = 0.5f;
    REQUIRE(rig.draw(scene, pixels));
    const auto glowing = pixel();
    c.rim[2] = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixel()[0] < glowing[0] && spread(pixel()) * 4 < spread(glowing));
}

// What a line inside a figure is made of, bit by bit: the direction of its shape and not of its cloth, how wide the line is and which part this
// is. The widths were worked out by hand from 1.1 x 2 x the painted red x the material's number x the alpha of its picture.
NXTEST(lines_in_figures) {
    struct Read final : own::Part {
        VkDevice dev = VK_NULL_HANDLE;
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        VkPipelineLayout program = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        own::SlotSets sets;
        const char* name() const override { return "read"; }
        bool init(const own::Shared& shared) override {
            dev = shared.dev->device();
            constexpr auto kind = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            constexpr auto stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            layout = own::make_set_layout(dev, {{0, kind, 1, stage}, {1, kind, 1, stage}});
            if (!layout || !sets.init(dev, layout, {{kind, 2}}, own::kSlots)) return false;
            sampler = own::make_sampler(dev, {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO});
            program = own::make_pipeline_layout(dev, {layout});
            if (!program || !sampler) return false;
            own::PipelineDesc p;
            p.color = own::kSceneFormat;
            p.layout = program;
            p.vs = own::make_module(dev, kSurfacesVert, sizeof kSurfacesVert);
            p.fs = own::make_module(dev, kFigureTestFrag, sizeof kFigureTestFrag);
            if (p.vs && p.fs) pipeline = own::make_pipeline(dev, p);
            own::drop(dev, p.vs);
            own::drop(dev, p.fs);
            return pipeline != VK_NULL_HANDLE;
        }
        ~Read() override { shutdown(); }
        void shutdown() override {
            own::drop(dev, pipeline);
            own::drop(dev, program);
            own::drop(dev, sampler);
            sets.shutdown(dev);
            own::drop(dev, layout);
        }
        bool wants_people(const own::Context&) const override { return true; }
        bool wants_edges(const own::Context&) const override { return true; }
        void draw_edges(own::Context& c) override {
            if (!c.surface_image || !c.shares_image) return;
            const auto set = sets[c.slot];
            constexpr auto read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            constexpr auto type = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            constexpr auto kind = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            const VkDescriptorImageInfo images[] = {{sampler, c.surface_image, read}, {sampler, c.shares_image, read}};
            const VkWriteDescriptorSet writes[] = {{type, nullptr, set, 0, 0, 1, kind, &images[0]}, {type, nullptr, set, 1, 0, 1, kind, &images[1]}};
            vkUpdateDescriptorSets(dev, 2, writes, 0, nullptr);
            vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program, 0, 1, &set, 0, nullptr);
            vkCmdDraw(c.cb, 3, 1, 0, 0);
        }
    };
    CharacterRig rig;
    rig.own_renderer.add(std::make_unique<Read>());
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {200, 120, 60, 200, 200, 120, 60, 200}));
    REQUIRE(rig.paint(2, {200, 120, 60, 255, 200, 120, 60, 255}));
    REQUIRE(rig.paint(3, {230, 128, 180, 255, 230, 128, 180, 255}));       // a bump that leans over
    Square square;
    const auto paint = [&](uint8_t red, uint8_t part) {
        for (auto& v : square.vertices) v.bend[0] = red, v.bend[1] = part;
        std::memcpy(square_buffer.mapped, &square, sizeof square);
        rig.dev->flush_buffer(square_buffer);
    };
    own::Skin skin;
    auto& g = skin.geometry;
    const auto attribute = [](size_t at, VkFormat format) { return own::Attribute{kBase + at, sizeof(Square::vertices) - at, sizeof(Vertex), static_cast<uint32_t>(format)}; };
    g.position = attribute(0, VK_FORMAT_R32G32B32_SFLOAT);
    g.normal = attribute(offsetof(Vertex, normal), VK_FORMAT_A2B10G10R10_SNORM_PACK32);
    g.tangent = attribute(offsetof(Vertex, along), VK_FORMAT_R8G8B8A8_SNORM);
    g.uv = attribute(offsetof(Vertex, pair), VK_FORMAT_R8G8_UNORM);
    skin.edge = attribute(offsetof(Vertex, bend), VK_FORMAT_R8G8B8A8_UNORM);
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    for (int i = 0; i < 4; ++i) world->view_projection[5 * i] = 1;
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 9;
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{1, 0, 0, -0.75f}, {0, 1, 0, -0.5f}, {0, 0, 1, 0.5f}}}};
    data->meshes = {{skin, {0, 1}, 0}};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    c.kind = own::CharacterColors::Kind::Cloth;
    c.outline[3] = 0.8f;
    own::FrameScene scene;
    scene.world = world;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    struct Bytes {
        uint8_t surface[4], line[4];
        std::array<float, 3> color() const {
            const uint32_t v = line[0] | line[1] << 8 | line[2] << 16 | uint32_t(line[3]) << 24;
            const float unit = std::ldexp(1.0f, int(v >> 27) - 24);
            return {(v & 511) * unit, (v >> 9 & 511) * unit, (v >> 18 & 511) * unit};
        }
    };
    const auto read = [&](const char* what) {
        Bytes r = {};
        if (!rig.draw(scene, pixels)) return r;
        auto* to = reinterpret_cast<uint8_t*>(&r);
        for (int bit = 0; bit < 64; ++bit) to[bit / 8] |= uint8_t(pixels[4 * (32 * kSize + bit)] > 127) << (bit % 8);
        const auto l = r.color();
        std::printf("    %s: %d %d %d %d, line %.5f %.5f %.5f\n", what, r.surface[0], r.surface[1], r.surface[2], r.surface[3], l[0], l[1], l[2]);
        return r;
    };
    auto& m = data->meshes[0];
    paint(128, 37);
    m.line = 1.7292f;
    const auto body = read("cloth");
    CHECK(body.surface[1] == 255 && body.surface[0] >= 126 && body.surface[0] <= 128);     // the shape looks straight up
    CHECK_EQ(body.surface[2], 11);                                                          // 0.6808 of a unit
    CHECK_EQ(body.surface[3], 129 + 9);
    // Parts that people have. The whole range of a byte is in use, and which of two is the larger number must still be known.
    int last = -1;
    for (const int part : {0, 3, 13, 26, 38, 51, 56, 77, 89, 102, 115, 121, 127, 153, 156, 179, 204, 230, 242, 255}) {
        paint(128, static_cast<uint8_t>(part));
        const int got = read("part").surface[3];
        CHECK(got > last && got > 128 && got < 192);
        last = got;
    }
    paint(128, 37);
    data->materials[0].layers[0].normal = 3;
    data->materials[0].layers[0].normal_scale = 1;
    const auto bump = read("with a bump");    // the normal leans with it, as the game keeps it for these lines and for the light on marked units
    CHECK(std::abs(bump.surface[0] - body.surface[0]) + std::abs(bump.surface[1] - body.surface[1]) > 20);
    CHECK(!std::memcmp(bump.surface + 2, body.surface + 2, 2));
    data->materials[0].layers[0].normal = 0;

    // The line has a fifth of the colour of what it begins at, all of it where the material does not darken it.
    c.outline[3] = 0;
    const auto whole = read("whole").color(), fifth = body.color();
    CHECK(whole[0] > whole[1] && whole[1] > whole[2] && whole[2] > 0);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(fifth[i] - 0.2f * whole[i]) < 0.004f * whole[0]);
    c.outline[3] = 0.8f;

    data->materials[0].layers[0].color = 2;
    paint(255, 5);
    m.line = 3.388f;                                       // the widest that there is
    const auto wide = read("near");
    CHECK_EQ(wide.surface[2], 54);
    CHECK_EQ(wide.surface[3], 129 + 1);
    m.line = 0.0022f;
    CHECK_EQ(read("hardly any").surface[2], 1);
    m.line = 0;
    const auto none = read("none");
    CHECK_EQ(none.surface[2], 0);
    CHECK_EQ(none.surface[3], 129 + 1);

    // Hair is no part, whatever its vertices say there: it is how much of a second colour it has.
    c.kind = own::CharacterColors::Kind::Hair;
    paint(255, 200);
    const auto hair = read("hair");
    CHECK_EQ(hair.surface[2], 0);
    CHECK_EQ(hair.surface[3], 129);
    c.kind = own::CharacterColors::Kind::Cloth;

    // The hull round it counts as no part and has no line, but a line beside it takes on its colour as it is.
    m.line = 3.388f;
    m.outline = true;
    m.skin.geometry.index_address = kBase + offsetof(Square, back);
    for (auto& v : square.vertices) v.bend[3] = 255;       // not set back
    paint(255, 5);
    const auto hull = read("hull");
    CHECK_EQ(hull.surface[2], 0);
    CHECK_EQ(hull.surface[3], 128);
    CHECK_EQ(hull.line[0] & 1, 1);
    CHECK_EQ(body.line[0] & 1, 0);
    CHECK(hull.color()[0] > 0);
    // Over a body it leaves that body's normal, width and part as they are.
    data->meshes.push_back(m);
    auto& under = data->meshes[1];
    under.outline = false;
    under.skin.geometry.index_address = kBase + offsetof(Square, indices);
    under.pose.first = 1;
    data->bones.push_back(data->bones[0]);
    data->bones[1].row[2][3] = 0.4f;                     // behind it
    const auto over = read("hull over a body");
    CHECK_EQ(over.surface[2], 54);
    CHECK_EQ(over.surface[3], 129 + 1);
    CHECK(!std::memcmp(over.surface, wide.surface, 2) && !std::memcmp(over.line, hull.line, 4));
    data->meshes.pop_back();
    data->bones.pop_back();
    // Its own light is dark by the same number already. Darkened once more here it would be a twenty-fifth of the whole.
    c.outline[3] = 0;
    const auto bare = read("hull, whole").color();
    CHECK(bare[0] > 0);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(hull.color()[i] - 0.2f * bare[i]) < 0.02f * bare[0]);
}

// The whole way to a line in the picture: two parts of a coat side by side. The one with the smaller number gets it, where the other begins.
NXTEST(line_where_a_part_begins) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 255, 255, 255, 255, 255}));
    Square square;
    own::Skin skin;
    auto& g = skin.geometry;
    const auto attribute = [](size_t at, VkFormat format) { return own::Attribute{kBase + at, sizeof(Square::vertices) - at, sizeof(Vertex), static_cast<uint32_t>(format)}; };
    g.position = attribute(0, VK_FORMAT_R32G32B32_SFLOAT);
    g.normal = attribute(offsetof(Vertex, up), VK_FORMAT_A2B10G10R10_SNORM_PACK32);
    skin.edge = attribute(offsetof(Vertex, bend), VK_FORMAT_R8G8B8A8_UNORM);
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    own::Skin other = skin;
    other.edge = attribute(offsetof(Vertex, along), VK_FORMAT_R8G8B8A8_UNORM);
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};   // from (0, 0, 2) towards -z
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;
    auto effects = std::make_shared<own::Effects>();
    effects->bloom.strength = 0;
    effects->exposure.automatic = false;
    auto data = std::make_shared<own::Characters>();
    data->bones = {{{{1, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}, {{{1, 0, 0, 0}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->meshes = {{skin, {0, 1}, 0}, {other, {1, 1}, 0}};
    data->materials.emplace_back().layers[0].color = 1;
    auto& c = data->colors.emplace_back();
    c.kind = own::CharacterColors::Kind::Cloth;
    c.outline[3] = 0.8f;
    own::FrameScene scene;
    scene.world = world;
    scene.effects = effects;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto show = [&](uint8_t left, uint8_t right, float line) {
        for (auto& v : square.vertices) {
            v.bend[0] = v.bend[3] = 255;
            v.bend[1] = left;
            v.along[0] = v.along[3] = -1;                    // 255
            v.along[1] = static_cast<int8_t>(right);
        }
        rig.dev->wait_idle();
        std::memcpy(square_buffer.mapped, &square, sizeof square);
        rig.dev->flush_buffer(square_buffer);
        for (auto& m : data->meshes) m.line = line;
        CHECK(rig.draw(scene, pixels));
        const auto at = [&](int x) { return int(pixels[4 * (32 * kSize + x)]); };
        std::printf("    parts %d and %d: %d %d | %d %d\n", left, right, at(20), at(31), at(32), at(43));
        return std::array<int, 4>{at(20), at(31), at(32), at(43)};
    };
    for (const auto& [low, high] : {std::pair<uint8_t, uint8_t>{77, 102}, {3, 13}, {230, 255}}) {   // numbers that people's parts have
        const auto a = show(low, high, 2.2f), b = show(high, low, 2.2f);
        CHECK(a[1] < a[0] - 30 && std::abs(a[2] - a[3]) <= 3);
        CHECK(b[2] < b[3] - 30 && std::abs(b[1] - b[0]) <= 3);
    }
    const auto same = show(77, 77, 2.2f), none = show(77, 102, 0);
    CHECK(std::abs(same[1] - same[2]) <= 1 && std::abs(none[1] - none[2]) <= 1);
    // Three of the eight places around begin another part, a quarter each, and the line has a fifth of the colour: 0.4 is left.
    const auto drawn = show(77, 102, 2.2f);
    for (float& t : c.tint) t = 0.4f;
    const auto dim = show(77, 77, 0);
    CHECK(std::abs(drawn[1] - dim[1]) <= 6);
}

// The hull round a figure has a simpler light: 0.392292 of its colour times one look at the ramp. Whatever else the figure has does not reach it.
NXTEST(light_of_outlines) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {64, 64, 64, 255, 255, 255, 255, 255}));                    // a ramp from dark to bright
    REQUIRE(rig.paint(2, {255, 255, 255, 255, 40, 40, 40, 255}, false, true));       // one for bright and for dark skin
    REQUIRE(rig.paint(3, {255, 255, 255, 255, 255, 255, 255, 255}));
    REQUIRE(rig.paint(4, {255, 255, 255, 255, 255, 255, 255, 255}, true));
    REQUIRE(rig.paint(5, {0, 0, 255, 0, 0, 0, 255, 0}));                             // of cloth: no metal, not dark in its folds
    REQUIRE(rig.paint(6, {0, 0, 0, 255, 0, 0, 0, 255}));                             // a cloud
    REQUIRE(rig.paint(7, {255, 255, 255, 255, 40, 40, 40, 255}, true));              // cloth that is dark in the shade
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);                                     // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};   // from (0, 0, 2) towards -z
    std::memcpy(world->view_projection, camera, sizeof camera);
    g.index_address = kBase + offsetof(Square, indices);
    world->draws.push_back({g});
    world->instances.emplace_back().world[3] = 50;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = 0, light->sun_color[i] = 0.6f;
    auto data = std::make_shared<own::Characters>();
    data->meshes = {{skin, {0, 1}, 0}};
    data->bones = {{{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0}}}};
    data->materials.emplace_back().layers[0].color = 3;
    auto& c = data->colors.emplace_back();
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    using Kind = own::CharacterColors::Kind;
    using Rgb = std::array<int, 3>;
    const std::array<float, 3> straight = {0, 0, 1}, beside = {0.7660444f, 0, 0.6427876f}, behind = {0.7660444f, 0, -0.6427876f};
    const auto shown = [&](bool line, float share, const std::array<float, 3>& ray) {
        auto& m = data->meshes[0];
        m.outline = line;
        m.skin.geometry.index_address = kBase + (line ? offsetof(Square, back) : offsetof(Square, indices));
        const float paint[3] = {0.8f, 0.5f, 0.3f};
        for (int i = 0; i < 3; ++i) c.tint[i] = paint[i] * share;
        std::copy(ray.begin(), ray.end(), light->sun_direction);
        std::copy(ray.begin(), ray.end(), data->light.main.begin());
        CHECK(rig.draw(scene, pixels));
        const uint8_t* p = &pixels[4 * (32 * kSize + 32)];
        return Rgb{p[0], p[1], p[2]};
    };
    const auto apart = [](const Rgb& a, const Rgb& b) { return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])}); };
    const auto compare = [&](const char* name, const Rgb& a, const Rgb& b) {
        std::printf("    %s: %d %d %d, has to be %d %d %d\n", name, a[0], a[1], a[2], b[0], b[1], b[2]);
        CHECK(apart(a, b) <= 2);
    };
    const auto plain = [&](Kind kind) {
        c = {};
        c.kind = kind;
        c.outline[3] = 0;
        if (kind == Kind::Cloth) {
            c.features = own::CharacterColors::VolumeRamp;
            c.volume = 4;
            data->materials[0].layers[0].surface = 5;
        } else {
            c.ramp = 3;
            data->materials[0].layers[0].surface = 0;
        }
    };
    constexpr float kLine = 0.392292f;
    for (const Kind kind : {Kind::Skin, Kind::Face, Kind::Brow, Kind::Cloth}) {
        plain(kind);
        const auto wanted = shown(false, kLine, straight);
        REQUIRE(wanted[0] > 40);
        compare("facing the sun", shown(true, 1, straight), wanted);
        compare("aslant", shown(true, 1, beside), wanted);                    // the ramp alone says how bright, no second fall-off
        if (kind == Kind::Cloth) {
            CHECK(apart(shown(false, 1, beside), shown(false, 1, straight)) > 5);     // the body has one
            continue;
        }
        c.ramp = 1;
        const auto turned = shown(true, 1, behind);
        c.ramp = 3;
        compare("turned away", turned, shown(false, kLine * 64 / 255, straight));
    }

    // A costume whose ramp is a flat picture: the same as with a ramp that has it in every slice, for the body and its line.
    // From the side, as white looks like no ramp at all in light from the front.
    plain(Kind::Cloth);
    for (const bool line : {false, true}) {
        c.volume = 4;
        const auto wanted = shown(line, 1, beside);
        c.volume = 3;
        compare("with a flat ramp", shown(line, 1, beside), wanted);
        c.volume = 99;
        CHECK(apart(shown(line, 1, beside), wanted) > 2);
    }

    // The hull has the shadows of the place, not the one that the figure throws on itself.
    plain(Kind::Skin);
    c.ramp = 1;
    const auto free_body = shown(false, 1, straight);
    auto& own_map = world->personal[15];
    own_map.size = 512;
    own_map.clip[0] = own_map.clip[5] = own_map.clip[10] = 1;
    world->self_shadows = 1;
    data->bones.push_back({{{2, 0, 0, -1}, {0, 2, 0, -1}, {0, 0, 1, 0.5f}}});
    auto cover = data->meshes[0];
    cover.outline = false;
    cover.skin.geometry.index_address = kBase + offsetof(Square, indices);
    cover.pose.first = 1;
    cover.person = 16;
    cover.fine_only = true;
    data->meshes.push_back(cover);
    data->fine_shapes = 1;
    data->meshes[0].receiver = 16;
    const auto covered_body = shown(false, 1, straight);
    std::printf("    under its own shadow: %d, without %d\n", covered_body[0], free_body[0]);
    CHECK(covered_body[0] + 20 < free_body[0]);
    CHECK_EQ(rig.own_renderer.stats().personal_maps, 1u);
    c.ramp = 2;    // dark in its lower row, where the line looks in the shade
    const auto covered_line = shown(true, 1, straight);
    data->meshes[0].receiver = 0;
    compare("line under its own shadow", covered_line, shown(true, 1, straight));
    data->meshes.pop_back();
    data->bones.pop_back();
    data->meshes[0].receiver = 0;
    data->fine_shapes = 0;
    own_map = {};
    world->self_shadows = 0;

    // Nor the shadow of a cloud, which would pick another row of the ramp.
    for (const Kind kind : {Kind::Skin, Kind::Cloth}) {
        plain(kind);
        if (kind == Kind::Cloth) c.volume = 7; else c.ramp = 2;
        const auto clear_body = shown(false, 1, straight), clear_line = shown(true, 1, straight);
        light->cloud_mask[0] = light->cloud_mask[1] = 6;
        light->cloud_period[0] = light->cloud_period[1] = 10;
        for (const float amount : {0.5f, 1.0f}) {
            light->cloud_amount = amount;
            if (kind == Kind::Cloth) CHECK(shown(false, 1, straight)[0] + 10 < clear_body[0]);     // there is one
            compare("line under a cloud", shown(true, 1, straight), clear_line);
        }
        light->cloud_mask[0] = light->cloud_mask[1] = 0;
        light->cloud_amount = 0;
    }

    // The light on edges is there where a normal is at right angles to the sight, and also where bumps or a coarse shape turn it farther away.
    Square square;
    const auto light_before = data->light;
    data->light.rim = {0.1f, 0.3f, 1, 0.1f};                                         // strength, range, front share, offset
    data->light.scales = {1, 1, 1, 1};
    data->light.shade[3] = 1;
    const std::array<float, 3> opposite = {0, 0, -1};
    for (const Kind kind : {Kind::Skin, Kind::Cloth}) {
        plain(kind);
        std::array<Rgb, 3> with, without;
        const std::array<uint32_t, 3> normals = {307u << 10 | 409u << 20, 511u << 10, 307u << 10 | (1024u - 409u) << 20};   // (0, .6, .8), (0, 1, 0), (0, .6, -.8)
        for (size_t i = 0; i < normals.size(); ++i) {
            for (auto& v : square.vertices) std::memcpy(&v.up, &normals[i], sizeof normals[i]);
            std::memcpy(square_buffer.mapped, &square, sizeof square);
            rig.dev->flush_buffer(square_buffer);
            c.rim_scale = 1;
            with[i] = shown(false, 0.2f, opposite);
            c.rim_scale = 0;
            without[i] = shown(false, 0.2f, opposite);
        }
        CHECK_EQ(apart(with[0], without[0]), 0);
        CHECK(apart(with[1], without[1]) > 10);
        CHECK(apart(with[2], without[2]) > 10);
    }
    square = {};
    std::memcpy(square_buffer.mapped, &square, sizeof square);
    rig.dev->flush_buffer(square_buffer);
    data->light = light_before;

    // Everybody's skin has the same line.
    plain(Kind::Skin);
    c.ramp = 2;
    const auto pale = shown(true, 1, straight), body = shown(false, 1, straight);
    c.colors[2][3] = 7;
    CHECK(apart(shown(false, 1, straight), body) > 40);
    compare("dark skin", shown(true, 1, straight), pale);
    // Painted cheeks and the like are not on it, nor is the light that follows the camera, nor the colour that the dark never falls below.
    plain(Kind::Face);
    const auto bare = shown(true, 1, straight), cheeks = shown(false, 1, straight);
    c.mask = 3;
    c.colors[0][3] = 1;                   // black
    CHECK(apart(shown(false, 1, straight), cheeks) > 40);
    compare("painted face", shown(true, 1, straight), bare);
    plain(Kind::Skin);
    data->light.shade = {0.7f, 0.4f, 1, 1};
    data->light.near_color = data->light.far_color = {0, 0, 4, 0.2f};
    data->light.scales = {1, 1, 1, 1};
    data->light.distance = {0, 0, 1, 1};
    c.ramp = 1;
    const auto before = shown(true, 1, behind), dark = shown(false, 1, behind);
    data->light.actor = {1, 1, 1, 3};
    CHECK(apart(shown(false, 1, behind), dark) > 40);
    compare("with a light that follows", shown(true, 1, behind), before);
    data->light.actor = {};
    data->light.shade[2] = 0;
    CHECK(apart(shown(false, 1, behind), dark) > 10);
    compare("without the colour of the dark", shown(true, 1, behind), before);
}

// The first person comes near a lamp while a pipeline for their shadow is still being made: our picture stays, without it, and then it is there.
enum class Dark { Ground, GroundWithMark, Smoke, LateSmoke };
void lamp_shadow_comes_later(const char* waits_for, Dark on) {
    static std::atomic<bool> held;
    static const char* what;
    struct Hold {
        explicit Hold(const char* name) {
            what = name;
            held = true;
            own::pipeline_result_for_test = [](const char* name) {
                while (held && std::strstr(name, what)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return VK_SUCCESS;
            };
        }
        ~Hold() {
            held = false;
            own::end_orders();
            own::pipeline_result_for_test = nullptr;
        }
    } const hold(waits_for);
    CharacterRig rig;
    REQUIRE(own::start_orders(6) && rig.init());    // more than those that are held
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float camera[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances = {{{5, 0, 0, -2.5f, 0, 5, 0, -2.5f, 0, 0, 1, 0}}};
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = light->sun_color[i] = 0;
    auto& lamp = light->local.emplace_back();
    lamp.position[2] = 1.5f;
    lamp.radius = 4;
    lamp.distance_scale = 0;
    for (float& v : lamp.color) v = 0.6f;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    data->colors.resize(1);
    data->colors[0].kind = own::CharacterColors::Kind::Unknown;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    const bool marked = on == Dark::GroundWithMark, smoke = on == Dark::Smoke || on == Dark::LateSmoke;
    auto air = std::make_shared<own::Particles>();
    if (marked || smoke) {
        REQUIRE(rig.paint(2, {255, 255, 255, 255, 255, 255, 255, 255}));
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        effects->particles = air;
        scene.effects = effects;
    }
    if (smoke) {                              // it lies where the ground was
        world->instances[0].world[11] = -9;
        auto puff = std::make_shared<own::ParticleKind>();
        puff->look.facing = own::ParticleFacing::PlaneXY;
        puff->look.flags = own::ParticleLook::kLit;
        puff->look.more = own::ParticleLook::kLamps;
        auto sheet = std::make_shared<own::ParticleMesh>();
        sheet->radius = 0.7072f;
        for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}}) {
            own::ParticleMesh::Vertex v = {{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}};
            v.tangent[0] = v.tangent[3] = 127;
            sheet->triangles.push_back(v);
        }
        air->kinds = {puff};
        air->meshes = {sheet};
        air->sets.emplace_back();
        own::ParticleEmitter& e = air->emitters.emplace_back();
        if (on == Dark::LateSmoke) e.pass = own::ParticlePass::Late;
        e.mesh = 0;
        e.count = 1;
        e.time = 5;
        air->particles = {own::Particle{{0, 0, 0}, 10, {0, 0, 0}, 0, {5, 5, 5}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}};
    }
    std::vector<uint8_t> none, pixels;
    const auto until = [&](auto done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
            if (rig.draw(scene, pixels)) {
                if (done()) return true;
            } else if (!rig.own_renderer.waits()) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    REQUIRE(until([] { return true; }));
    none = pixels;
    size_t spot = 0;                          // a pixel in the middle of the mark
    if (marked) {                             // beside where the shadow will be
        auto red = std::make_shared<own::ParticleKind>();
        red->map[0] = 2;
        red->look.pictures = 1;
        red->mark.glow[0] = 1;
        red->mark.glow_strength = 100 / own::light_scale(light);
        red->mark.slope = 0.5f;
        air->kinds = {red};
        own::Particle p{};
        p.axes = own::kNoAxes;
        p.size[0] = p.size[1] = 0.6f;
        p.size[2] = 1;
        p.place[0] = -1.3f;
        p.life = 1;
        air->particles.push_back(p);
        auto& e = air->marks.emplace_back();
        e.count = 1;
        for (auto& color : e.color) color[0] = color[1] = color[2] = 0;
        spot = 4 * (kSize / 2 * kSize + static_cast<size_t>((-1.3f / 2 + 1) / 2 * kSize));
        REQUIRE(until([&] { return pixels[spot] > none[spot] + 50 && !rig.own_renderer.stats().without_marks; }));
        none = pixels;
    }
    own::CharacterMesh m{skin, {0, 1}, 0};
    m.lamp_maps = 1;
    data->bones.push_back({{{0.8f, 0, 0, -0.4f}, {0, 0.8f, 0, -0.4f}, {0, 0, 1, 0.75f}}});   // twice as large on the ground
    data->meshes.push_back(m);
    data->lamps = {{{0, 0, 1.5f}, 4}};
    if (on == Dark::Ground) {
        REQUIRE(until([&] { return rig.own_renderer.stats().lamps_with_shadows == 1; }));
        CHECK_EQ(rig.own_renderer.stats().lamp_draws, 0u);
    } else {                                  // the maps are there, but not yet what reads them
        REQUIRE(until([&] { return rig.own_renderer.stats().lamp_draws > 0; }));
        CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 1u);
        CHECK_EQ(rig.own_renderer.stats().lamp_batches, 0u);
    }
    CHECK(rig.own_renderer.stats().without_marks);
    if (marked) CHECK_EQ(rig.own_renderer.stats().marked_batches, 1u);
    CHECK_EQ(rig.own_renderer.stats().shadow_dropped, 0u);
    CHECK(pixels == none);
    held = false;
    REQUIRE(until([&] { return pixels != none && !rig.own_renderer.stats().without_marks; }));
    const size_t middle = 4 * (kSize / 2 * kSize + kSize / 2), edge = 4 * (3 * kSize + 3);
    CHECK(pixels[middle] + 40 < none[middle]);
    CHECK(std::abs(pixels[edge] - none[edge]) <= 1);    // another pipeline draws it now
    if (marked) CHECK(std::abs(pixels[spot] - none[spot]) <= 1);
}

NXTEST(lamp_shadows_come_later) { lamp_shadow_comes_later("a lamp's shadow", Dark::Ground); }
NXTEST(lamp_shadows_come_to_marked_ground_later) { lamp_shadow_comes_later("and shadows from lamps", Dark::GroundWithMark); }
NXTEST(lamp_shadows_come_to_smoke_later) {
    for (const Dark on : {Dark::Smoke, Dark::LateSmoke}) lamp_shadow_comes_later("shadows from lamps", on);   // those of the ground too: it counts as a reader
}

// Somebody between a lamp and the ground hides from the ground exactly what the lamp then does not see, on whatever side of it they stand.
NXTEST(lamp_shadows) {
    CharacterRig rig;
    REQUIRE(rig.init());
    REQUIRE(rig.paint(1, {255, 255, 255, 0, 255, 255, 255, 255}));     // a hole in the left half
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    g.uv = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);   // +z
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    const own::Bounds square = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0.001f}};
    auto world = std::make_shared<own::Scene>();
    // From (0, 0, 2) towards -z. The ground is at z = 0, where the picture is 4 wide.
    const float half = 1.0f / kSize, camera[] = {1, 0, -half, 2 * half, 0, 1, -half, 2 * half, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->draws[0].bounds = square;
    world->instances = {{{5, 0, 0, -2.5f, 0, 5, 0, -2.5f, 0, 0, 1, 0}}};
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = light->sun_color[i] = 0;
    light->local.resize(2);
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(2);
    data->materials[1].layers[0].color = 1;
    data->colors.resize(2);
    data->colors[1].kind = own::CharacterColors::Kind::Unknown;
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;

    struct Lamp { float place[3], reach; };
    struct Wall {
        float at[3], u[3], v[3];
        uint8_t lamps;
        bool turned = false, cut = false;     // its picture turned over, as in a mirror
    };
    const auto put = [&](const std::vector<Lamp>& lamps, const std::vector<Wall>& walls) {
        data->meshes.clear();
        data->bones.clear();
        data->lamps.clear();
        for (size_t i = 0; i < lamps.size(); ++i) {
            auto& l = light->local[i];
            std::copy_n(lamps[i].place, 3, l.position);
            l.radius = lamps[i].reach;
            l.distance_scale = 0;             // as strong from anywhere
        }
        for (const auto& w : walls) {
            own::Bone b{};
            for (int i = 0; i < 3; ++i) {
                const int j = (i + 1) % 3, k = (i + 2) % 3;
                b.row[i][0] = w.u[i];
                b.row[i][1] = w.v[i];
                b.row[i][2] = (w.u[j] * w.v[k] - w.u[k] * w.v[j]) * (w.turned ? -1.0f : 1.0f);
                b.row[i][3] = w.at[i];
            }
            own::CharacterMesh m{skin, {static_cast<uint32_t>(data->bones.size()), 1}, 1};
            m.bounds = square;
            m.lamp_maps = w.lamps;
            data->bones.push_back(b);
            data->meshes.push_back(m);
            data->materials[1].cut_out = w.cut;
        }
    };
    // Whether the way from the lamp to p goes through the wall; near: whether that is so for only a part of what lies around p.
    const auto behind = [&](const Lamp& l, const Wall& w, const float* p) {
        float d[3], n[3], far = 0, up_ = 0, down = 0;
        for (int i = 0; i < 3; ++i) {
            const int j = (i + 1) % 3, k = (i + 2) % 3;
            n[i] = w.u[j] * w.v[k] - w.u[k] * w.v[j];
            d[i] = p[i] - l.place[i];
            far += d[i] * d[i];
            up_ += n[i] * (w.at[i] - l.place[i]);
            down += n[i] * d[i];
        }
        const float t = up_ / down;
        float s = 0, r = 0, uu = 0, vv = 0;
        for (int i = 0; i < 3; ++i) {
            const float q = l.place[i] + t * d[i] - w.at[i];
            s += q * w.u[i];
            r += q * w.v[i];
            uu += w.u[i] * w.u[i];
            vv += w.v[i] * w.v[i];
        }
        s /= uu;
        r /= vv;
        // -1: so close to it that the ground could just as well be the wall
        if (t < 0 || t > 1 || r < 0 || r > 1 || s < (w.cut ? 0.5f : 0.0f) || s > 1) return 0;
        return (1 - t) * std::sqrt(far) < 0.08f ? -1 : 1;
    };
    std::vector<uint8_t> pixels, first, second, both, none;
    float y_sign = 1;                         // -1: the picture's rows go against y
    const auto lit = [&](float a, float b, std::vector<uint8_t>& out) {
        for (float& v : light->local[0].color) v = a;
        for (float& v : light->local[1].color) v = b;
        return rig.draw(scene, out);
    };
    // Every pixel that is not at an edge has the light of just the lamps that see it.
    const auto check = [&](const char* name, const std::vector<Lamp>& lamps, const std::vector<Wall>& walls, float limit = 1e9f) {
        put(lamps, walls);
        const float two = lamps.size() > 1 ? 0.35f : 0.0f;
        if (lamps.size() < 2) light->local[1].radius = 0.01f;
        CHECK(lit(0.6f, two, both) && lit(0.6f, 0, first) && lit(0, two, second) && lit(0, 0, none));
        CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 0u);
        const bool spot = light->local[0].kind == own::LocalKind::Spot;
        for (const auto& l : lamps) data->lamps.push_back({{l.place[0], l.place[1], l.place[2]}, l.reach, spot});
        CHECK(lit(0.6f, two, pixels));
        int wrong = 0, dark = 0, edge = 0;
        for (int y = 1; y < kSize - 1; ++y) {
            for (int x = 1; x < kSize - 1; ++x) {
                bool hidden[2] = {}, skip = false;
                for (size_t i = 0; i < lamps.size(); ++i) {
                    int seen = 0, count = 0;
                    for (int k = 0; k < 9; ++k) {
                        const float p[3] = {4 * (x + 0.5f) / kSize - 2 - 2 * half + 0.05f * float(k % 3 - 1),
                                            y_sign * (4 * (y + 0.5f) / kSize - 2 - 2 * half + 0.05f * float(k / 3 - 1)), 0};
                        bool any = false;
                        for (const auto& w : walls) {
                            if (!(w.lamps >> i & 1)) continue;
                            const int b = behind(lamps[i], w, p);
                            skip |= b < 0;
                            any |= b > 0 && std::max(std::abs(p[0]), std::abs(p[1])) < limit;
                        }
                        seen += any;
                        ++count;
                    }
                    skip |= seen && seen != count;
                    hidden[i] = seen == count;
                }
                if (skip) { ++edge; continue; }
                const auto& want = hidden[0] ? hidden[1] ? none : second : hidden[1] ? first : both;
                const size_t at = 4 * (size_t(y) * kSize + size_t(x));
                dark += hidden[0] || hidden[1];
                wrong += std::abs(pixels[at] - want[at]) > 1 || std::abs(pixels[at + 1] - want[at + 1]) > 1;
            }
        }
        const auto& s = rig.own_renderer.stats();
        std::printf("    %s: %d dark, %d at edges, %d wrong, lamps %u, draws %u\n", name, dark, edge, wrong, s.lamps_with_shadows, s.lamp_draws);
        CHECK(dark > 40);
        CHECK_EQ(wrong, 0);
        CHECK_EQ(s.lamps_with_shadows, uint32_t(lamps.size()));
        CHECK_EQ(s.marked_batches, 1u);
        CHECK_EQ(s.lamp_batches, 1u);
        CHECK_EQ(s.shadow_draws, 0u);
    };
    const Lamp above = {{0, 0, 1.5f}, 4};
    const Wall over = {{0.25f, -0.1f, 0.75f}, {0.5f, 0, 0}, {0, 0.35f, 0}, 1};
    check("below", {above}, {over});
    REQUIRE(first != none);
    const auto whole = pixels;
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 2u);    // it ends where the next side begins, and each side sees one texel more
    // A shape that nobody knows the size of takes more reads and gives the same picture.
    data->meshes[0].bounds.extent[0] = -1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == whole);
    data->meshes[0].bounds = square;
    // One that the sun has as well.
    data->meshes[0].sun_maps = 1;
    data->sun_lists = true;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == whole);
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 2u);
    std::copy_n(std::array{0.0f, 0.6f, 0.8f}.data(), 3, light->sun_direction);
    std::fill_n(light->sun_color, 3, 0.2f);
    three_sun_maps(*world, light->sun_direction);
    data->meshes[0].sun_maps = 7;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(rig.own_renderer.stats().shadow_draws > 0);
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 2u);
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 1u);
    // Of someone who fades both shadows stay, unless the shape for the sun says otherwise. That one alone thins out then.
    const auto both_whole = pixels;
    data->colors[1].coverage = 0.3f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == both_whole);
    data->meshes[0].dots = own::shadow_dots(0.3f);
    REQUIRE(rig.draw(scene, pixels));
    int brighter = 0, darker = 0;
    for (size_t i = 0; i < pixels.size(); i += 4) {
        brighter += pixels[i] > both_whole[i] + 2;
        darker += pixels[i] + 2 < both_whole[i];
    }
    std::printf("    a shadow with a third left: %d brighter, %d darker\n", brighter, darker);
    CHECK(brighter > 8 && darker == 0);
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 2u);
    data->meshes[0].dots = 0;
    data->colors[1].coverage = 1;
    std::fill_n(light->sun_color, 3, 0.0f);
    world->sun = {};
    data->sun_lists = false;
    data->meshes[0].sun_maps = 0;
    // Someone who fades keeps a whole shadow. So does a figure made of light: its fine holes are for the sun.
    data->colors[1].coverage = 0.3f;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == whole);
    data->colors[1].coverage = 1;
    data->colors[1].special = 2;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == whole);
    data->colors[1].special = 0;
    // So does someone who dissolves, whatever the picture shows of them.
    data->colors[1].features = own::CharacterColors::Dissolve;
    data->colors[1].dissolve[0] = 2;
    data->colors[1].dissolve[1] = data->colors[1].dissolve[2] = 1;
    data->dissolve_noise = 1;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == whole);
    data->colors[1].features = 0;
    data->dissolve_noise = 0;
    // One that looks away from the lamp is not drawn, one that a mirror turned over is.
    Wall other = over;
    other.turned = true;
    std::swap(other.u, other.v);
    check("turned over", {above}, {other});
    std::copy_n(over.u, 3, other.u);
    std::copy_n(over.v, 3, other.v);
    put({above}, {other});
    data->lamps = {{{0, 0, 1.5f}, 4}};
    REQUIRE(lit(0.6f, 0, pixels));
    CHECK(pixels == first);
    Wall holes = over;
    holes.cut = true;
    check("with a hole", {above}, {holes});
    // Around the lamp: walls on the ground that look at it.
    for (int side = 0; side < 4; ++side) {
        const float x = side == 0 ? 1.0f : side == 1 ? -1.0f : 0.0f, y = side == 2 ? 1.0f : side == 3 ? -1.0f : 0.0f;
        const Lamp low = {{-1.5f * x + 0.1f, -1.5f * y + 0.1f, 0.5f}, 6};
        // u goes up and v to its side, so that u x v looks back at the lamp.
        const float side_x = -0.5f * y, side_y = 0.5f * x;
        const Wall wall = {{-x - 0.5f * side_x + 0.1f, -y - 0.5f * side_y + 0.1f, 0.02f}, {0, 0, 0.33f}, {side_x, side_y, 0}, 1};
        const char* names[] = {"+x", "-x", "+y", "-y"};
        check(names[side], {low}, {wall});
    }
    // Above the lamp: all of the first one turned over, so that the ground is a ceiling, seen from below.
    const own::Instance ground = world->instances[0];
    const float from_below[] = {1, 0, half, 2 * half, 0, -1, half, 2 * half, 0, 0, 0, 0.1f, 0, 0, 1, 2};
    std::memcpy(world->view_projection, from_below, sizeof from_below);
    world->instances[0] = {{5, 0, 0, -2.5f, 0, -5, 0, 2.5f, 0, 0, -1, 0}};
    y_sign = -1;
    check("above", {{{0, 0, -1.5f}, 4}}, {{{0.25f, 0.1f, -0.75f}, {0.5f, 0, 0}, {0, -0.35f, 0}, 1}});
    CHECK(first != none);                     // the lamp does light it
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->instances[0] = ground;
    y_sign = 1;
    // Two lamps, each with its own. The game's list has them in another order than the light's.
    const Lamp left = {{-1, 0.5f, 1.2f}, 4};
    const Wall under = {{-0.8f, -0.1f, 0.5f}, {0.4f, 0, 0}, {0, 0.4f, 0}, 2};
    check("two", {above, left}, {over, under});
    std::swap(data->lamps[0], data->lamps[1]);
    for (auto& m : data->meshes) m.lamp_maps ^= 3;
    const auto two = pixels;
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == two);
    Wall common = over;
    common.lamps = 3;
    check("the same for two", {above, left}, {common});
    // Softer edges, where they are and nowhere else.
    for (uint32_t points : {8u, 16u}) {
        data->lamp_filter = {true, points, 6};
        check("soft", {above}, {over});
        CHECK(pixels != whole);
    }
    data->lamp_filter = {};

    // The same shadow on scenery with a texture that can have holes, and on scenery that bends.
    check("below", {above}, {over});
    const auto covered = [&] {                            // where the lamp's light goes away
        std::vector<uint8_t> with;
        const auto lamps = data->lamps;
        CHECK(rig.draw(scene, with));
        data->lamps.clear();
        CHECK(rig.draw(scene, both));
        data->lamps = lamps;
        std::vector<uint8_t> where(kSize * kSize);
        for (size_t i = 0; i < where.size(); ++i) where[i] = 5 * with[4 * i] < 4 * both[4 * i];
        return where;
    };
    const auto same = [&](const char* name, const std::vector<uint8_t>& want) {
        const auto where = covered();
        int all = 0, other = 0;
        for (size_t i = 0; i < want.size(); ++i) {
            all += where[i];
            other += where[i] != want[i];
        }
        std::printf("    %s: %d in the shadow, %d otherwise\n", name, all, other);
        CHECK(all > 40 && other <= 4);
    };
    const auto there = covered();
    same("solid", there);
    REQUIRE(rig.paint(2, {255, 255, 255, 255, 255, 255, 255, 255}));
    world->materials.resize(1);
    world->materials[0].layers[0].color = 2;
    world->materials[0].cut_out = true;
    const auto plain = world->instances[0];
    world->instances[0].material_index = 0;
    same("with a texture", there);
    // Nor does the small program for materials of one layer lack it, and it has none of it where no lamp has a shadow.
    world->materials[0].cut_out = false;
    same("of one layer", there);
    CHECK_EQ(rig.own_renderer.stats().one_layer_batches, 1u);
    CHECK_EQ(rig.own_renderer.stats().marked_batches, 0u);       // same() ends without the lamp
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().one_layer_batches, 1u);
    CHECK_EQ(rig.own_renderer.stats().lamp_batches, 1u);
    // Nor the one for common materials, here with a glow that a black picture takes away again.
    REQUIRE(rig.paint(3, {}));
    world->materials[0].glow[0] = 1;
    world->materials[0].glow_mask = 3;
    same("of a common material", there);
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().common_batches, 1u);
    CHECK_EQ(rig.own_renderer.stats().lamp_batches, 1u);
    world->materials.clear();
    world->instances[0] = plain;
    world->instances[0].world[11] = -9;
    own::CharacterMesh cloth{skin, {static_cast<uint32_t>(data->bones.size()), 1}, 0};
    cloth.scenery = true;
    cloth.bounds = square;
    data->bones.push_back({{{5, 0, 0, -2.5f}, {0, 5, 0, -2.5f}, {0, 0, 1, 0}}});
    data->meshes.push_back(cloth);
    same("bending", there);
    data->meshes.pop_back();
    data->bones.pop_back();
    // The same in smoke that lies where the ground was, with the plain filter also where the scenery has the soft one.
    auto puff = std::make_shared<own::ParticleKind>();
    puff->look.facing = own::ParticleFacing::PlaneXY;
    puff->look.flags = own::ParticleLook::kLit;
    puff->look.more = own::ParticleLook::kLamps;
    auto sheet = std::make_shared<own::ParticleMesh>();
    sheet->radius = 0.7072f;
    for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}}) {
        own::ParticleMesh::Vertex v = {{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}};
        v.tangent[0] = v.tangent[3] = 127;
        sheet->triangles.push_back(v);
    }
    auto smoke = std::make_shared<own::Particles>();
    smoke->kinds = {puff};
    smoke->meshes = {sheet};
    smoke->sets.emplace_back();
    own::ParticleEmitter& e = smoke->emitters.emplace_back();
    e.mesh = 0;
    e.count = 1;
    e.time = 5;
    smoke->particles = {own::Particle{{0, 0, 0}, 10, {0, 0, 0}, 0, {5, 5, 5}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}};
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    effects->bloom.strength = 0;
    effects->particles = smoke;
    scene.effects = effects;
    same("smoke", there);
    data->lamp_filter = {true, 16, 6};
    same("smoke, soft elsewhere", there);
    data->lamp_filter = {};
    // What shines through it from below has no shadow.
    put({{{0, 0, -1.5f}, 4}}, {{{0.25f, 0.1f, -0.75f}, {0.5f, 0, 0}, {0, -0.35f, 0}, 1}});
    const float power = std::exchange(light->through_power, 1.0f);
    REQUIRE(lit(0.6f, 0, none));
    puff->look.through = 1;
    REQUIRE(rig.draw(scene, both));
    data->lamps = {{{0, 0, -1.5f}, 4}};
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 1u);
    CHECK(rig.own_renderer.stats().lamp_draws > 0);
    CHECK_EQ(both.size(), pixels.size());
    // Another pipeline drew it, whose light can be rounded otherwise.
    CHECK(std::equal(pixels.begin(), pixels.end(), both.begin(), both.end(), [](int a, int b) { return std::abs(a - b) <= 1; }));
    CHECK(both[4 * (kSize / 2 * kSize + kSize / 2)] > none[4 * (kSize / 2 * kSize + kSize / 2)] + 20);
    light->through_power = power;
    scene.effects = nullptr;
    world->instances[0] = plain;

    // Only the ground: somebody in the shadow keeps the lamp's light.
    check("below", {above}, {over});
    auto body = data->meshes[0];
    body.lamp_maps = 0;
    body.material_index = 0;
    body.pose.first = 1;
    data->meshes.push_back(body);
    data->bones.push_back({{{0.4f, 0, 0, 0.8f}, {0, 0.3f, 0, -0.1f}, {0, 0, 1, 0.1f}}});
    data->colors[0].kind = own::CharacterColors::Kind::Cloth;
    for (float& t : data->colors[0].tint) t = 1;
    REQUIRE(rig.draw(scene, pixels));
    const auto lamps = data->lamps;
    data->lamps.clear();
    REQUIRE(rig.draw(scene, both));
    REQUIRE(lit(0, 0, none));
    const size_t inside = 4 * (33 * kSize + 48);
    CHECK_EQ(pixels[inside], both[inside]);
    CHECK(both[inside] > none[inside] + 20);
    CHECK(pixels != both);
    data->meshes.pop_back();
    data->bones.pop_back();

    // Above the lamp: nothing down here is read for it.
    put({{{0, 0, 0.5f}, 4}}, {{{-0.2f, -0.2f, 1.2f}, {0, 0.4f, 0}, {0.4f, 0, 0}, 1}});
    REQUIRE(lit(0.6f, 0, first));
    data->lamps = {{{0, 0, 0.5f}, 4}};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == first);
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 1u);
    CHECK_EQ(rig.own_renderer.stats().marked_batches, 0u);
    // A lamp that the light does not have, and one with nobody near it.
    data->lamps[0].reach = 3;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 0u);
    data->lamps[0].reach = 4;
    data->meshes[0].lamp_maps = 2;
    REQUIRE(rig.draw(scene, pixels));
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 0u);
    CHECK(pixels == first);

    // Two on opposite sides of a lamp, the second one turned over so that they are not drawn together: each is drawn only into the side that sees it.
    const Lamp between = {{0.1f, 0.1f, 0.9f}, 4};
    Wall right = {{0.7f, -0.1f, 0.4f}, {0, 0, 0.2f}, {0, 0.4f, 0}, 1}, over_there = {{-0.5f, -0.1f, 0.4f}, {0, 0, 0.2f}, {0, 0.4f, 0}, 1};
    over_there.turned = true;
    check("one on each side", {between}, {right, over_there});
    CHECK_EQ(rig.own_renderer.stats().lamp_sides, 2u);
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 2u);
    // A lamp beside the picture. What it sees beyond is not drawn, and with nobody else near it the lamp costs nothing.
    const Lamp beside = {{2.2f, 0, 1.2f}, 4};
    const Wall further = {{3.2f, -0.3f, 0.3f}, {0, 0, 0.6f}, {0, 0.6f, 0}, 1}, before = {{1.2f, 0.3f, 0.3f}, {0, 0, 0.6f}, {0, -0.6f, 0}, 1};
    check("beside the picture", {beside}, {before, further});
    CHECK_EQ(rig.own_renderer.stats().lamp_sides, 1u);
    CHECK_EQ(rig.own_renderer.stats().lamp_draws, 1u);
    CHECK_EQ(rig.own_renderer.stats().lamps_everywhere, 0u);
    put({beside}, {further});
    REQUIRE(lit(0.6f, 0, first));
    data->lamps = {{{2.2f, 0, 1.2f}, 4}};
    REQUIRE(rig.draw(scene, pixels));
    CHECK(pixels == first);
    CHECK_EQ(rig.own_renderer.stats().lamps_with_shadows, 0u);
    CHECK_EQ(rig.own_renderer.stats().marked_batches, 0u);

    // A spot sees what its rows say, and nothing is hidden beyond them.
    auto& spot = light->local[0];
    spot.kind = own::LocalKind::Spot;
    spot.direction[2] = -1;
    spot.cone_scale = 0;
    spot.cone_offset = 1;
    for (float wide : {0.9f, 1.2f}) {
        const float rows[12] = {wide, 0, 0, 0, 0, wide, 0, 0, 0, 0, -1, 1.5f};
        std::copy_n(rows, 12, spot.box);
        check("spot", {above}, {over}, 1.5f / wide);
        CHECK_EQ(rig.own_renderer.stats().lamp_draws, 1u);
    }
}

// The maps for lamps grow with the lamps, go when nobody needs them, and are not lost when there is no memory for larger ones.
NXTEST(lamp_maps_come_and_go) {
    static bool refuse;
    struct Hook {
        Hook() {
            refuse = false;
            allocation_result_for_test = [](const char* name) { return refuse && std::string_view(name) == "own lamps' shadows" ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; };
        }
        ~Hook() { allocation_result_for_test = nullptr; }
    } const hook;
    auto first = std::make_unique<CharacterRig>();
    CharacterRig& rig = *first;
    REQUIRE(rig.init());
    own::Skin skin;
    auto& g = skin.geometry;
    g.position = {kBase, sizeof(Square::vertices), sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
    constexpr uint32_t up = offsetof(Vertex, up);
    g.normal = {kBase + up, sizeof(Square::vertices) - up, sizeof(Vertex), VK_FORMAT_A2B10G10R10_SNORM_PACK32};
    g.index_address = kBase + offsetof(Square, indices);
    g.index_count = 6;
    auto world = std::make_shared<own::Scene>();
    const float camera[] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 2};
    std::memcpy(world->view_projection, camera, sizeof camera);
    world->draws.push_back({g});
    world->instances = {{{5, 0, 0, -2.5f, 0, 5, 0, -2.5f, 0, 0, 1, 0}}};
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sky_color[i] = light->ground_color[i] = light->sun_color[i] = 0;
    auto data = std::make_shared<own::Characters>();
    data->materials.resize(1);
    data->colors.resize(1);
    data->colors[0].kind = own::CharacterColors::Kind::Unknown;
    std::vector<own::LampShadow> lamps;
    for (int i = 0; i < 3; ++i) {                         // each with somebody below it
        const float x = float(i) - 1;
        auto& lamp = light->local.emplace_back();
        lamp.position[0] = x;
        lamp.position[2] = 1.5f;
        lamp.radius = 4;
        lamp.distance_scale = 0;
        for (float& v : lamp.color) v = 0.2f;
        lamps.push_back({{x, 0, 1.5f}, 4});
        own::CharacterMesh m{skin, {static_cast<uint32_t>(i), 1}, 0};
        m.lamp_maps = static_cast<uint8_t>(1 << i);
        data->bones.push_back({{{0.4f, 0, 0, x - 0.2f}, {0, 0.4f, 0, -0.2f}, {0, 0, 1, 0.75f}}});
        data->meshes.push_back(m);
    }
    own::FrameScene scene;
    scene.world = world;
    scene.light = light;
    scene.characters = data;
    std::vector<uint8_t> pixels;
    const auto& s = rig.own_renderer.stats();
    const auto draw = [&](size_t count, int frames = 1) {
        data->lamps.assign(lamps.begin(), lamps.begin() + count);
        while (--frames > 0)
            if (!rig.draw(scene, pixels, false, {}, false)) return false;
        return rig.draw(scene, pixels);
    };
    std::vector<uint8_t> want[4];
    for (size_t n = 0; n < 4; ++n) {                      // each time larger maps
        REQUIRE(draw(n));
        CHECK_EQ(s.lamps_with_shadows, uint32_t(n));
        want[n] = pixels;
        if (n) CHECK(want[n] != want[n - 1]);
    }
    REQUIRE(draw(1) && pixels == want[1] && draw(3) && pixels == want[3]);
    // A lamp that reaches far has the same shadow while the steps of its map (reach / 65535) are finer than the scene: 15 cm at 10 km.
    // At 100 km they are a metre and a half, as long as the scene, and a card's rounding may take the shadow's edge. It still has one.
    const auto darker = [&](const std::vector<uint8_t>& with, const std::vector<uint8_t>& none, size_t i) { return with[i] < none[i]; };
    for (const float reach : {10000.0f, 100000.0f}) {
        light->local[0].radius = lamps[0].reach = reach;
        REQUIRE(draw(0));
        const auto far_none = pixels;
        REQUIRE(draw(1));
        CHECK_EQ(s.lamps_with_shadows, 1u);
        int both = 0, near_only = 0, far_only = 0;
        for (size_t i = 0; i < pixels.size(); ++i) {
            const bool near = darker(want[1], want[0], i), far = darker(pixels, far_none, i);
            both += near && far;
            near_only += near && !far;
            far_only += far && !near;
        }
        std::printf("    at %.0f m: dark at both reaches %d, only near %d, only far %d\n", reach, both, near_only, far_only);
        CHECK(both > 100 && far_only * 20 < both);
        if (reach < 100000) CHECK(near_only * 5 < both);
    }
    light->local[0].radius = lamps[0].reach = 4;
    // From frame to frame others, without waiting for any.
    for (int round = 0; round < 12; ++round) {
        for (const size_t n : {1u, 0u, 3u, 2u, 0u, 2u}) {
            data->lamps.assign(lamps.begin(), lamps.begin() + n);
            REQUIRE(rig.draw(scene, pixels, false, {}, false));
        }
    }
    REQUIRE(draw(2) && pixels == want[2]);
    const auto with = rig.dev->memory_stats().allocations;
    // Nobody is near a lamp for long: the maps are given back.
    REQUIRE(draw(0, 620));
    CHECK(pixels == want[0]);
    const auto without = rig.dev->memory_stats().allocations;
    CHECK_EQ(without + 1, with);
    // No memory at all, then for one lamp, and then no more.
    refuse = true;
    REQUIRE(draw(2, 5));
    CHECK(pixels == want[0]);
    CHECK_EQ(s.lamps_with_shadows, 0u);
    refuse = false;
    REQUIRE(draw(1, 300));
    CHECK(pixels == want[1]);
    refuse = true;
    REQUIRE(draw(3, 8));                                  // the first one keeps its shadow
    CHECK(pixels == want[1]);
    CHECK_EQ(s.lamps_with_shadows, 1u);
    REQUIRE(draw(3, 300));
    CHECK(pixels == want[1]);
    refuse = false;                                       // larger ones while earlier frames still read the smaller ones
    REQUIRE(draw(3, 301));
    CHECK(pixels == want[3]);
    CHECK_EQ(s.lamps_with_shadows, 3u);
    CHECK_EQ(rig.dev->memory_stats().allocations, with);
    // Commands that never ran leave nothing behind that the next ones build on.
    first.reset();
    CharacterRig fresh;
    REQUIRE(fresh.init());
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = fresh.dev->queue_family();
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    VkCommandBuffer lost = VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkCreateCommandPool(fresh.dev->device(), &pi, nullptr, &pool) == VK_SUCCESS);
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    CHECK(vkAllocateCommandBuffers(fresh.dev->device(), &ai, &lost) == VK_SUCCESS && vkBeginCommandBuffer(lost, &bi) == VK_SUCCESS);
    CHECK(fresh.own_renderer.record(lost, 0, scene, {kSize, kSize}, false, VK_NULL_HANDLE, resolve_skin, texture, {}, {}));
    CHECK(vkEndCommandBuffer(lost) == VK_SUCCESS);
    fresh.own_renderer.discard();
    vkDestroyCommandPool(fresh.dev->device(), pool, nullptr);
    data->lamps.clear();
    REQUIRE(fresh.draw(scene, pixels));
    CHECK(pixels == want[0]);
    data->lamps = lamps;
    REQUIRE(fresh.draw(scene, pixels));
    CHECK(pixels == want[3]);
}

// The two numbers of each mesh sort as comparing every field and the whole skin does.
NXTEST(order_of_people) {
    std::mt19937 random(11);
    const auto one_in = [&](uint32_t n) { return random() % n == 0; };
    std::vector<own::CharacterMesh> meshes(3000);
    std::vector<uint32_t> formats;
    for (auto& m : meshes) {
        m.fine_only = one_in(9);
        m.mask_only = one_in(9);
        m.sun_maps = one_in(3) ? static_cast<uint8_t>(random()) : 0;
        m.lamp_maps = one_in(3) ? static_cast<uint8_t>(random()) : 0;
        m.blended = one_in(3);
        m.outline = one_in(3);
        m.scenery = one_in(3);
        constexpr float kDepths[] = {0, -0.0f, 1e-30f, 0.25f, 0.5f, 1, -1, -0.5f};
        m.depth = kDepths[random() % std::size(kDepths)];
        m.skin.geometry.position.address = (uint64_t{random() % 3} << 40) + random() % 3;
        m.skin.geometry.index_address = random() % 3;
        constexpr uint32_t kFormats[] = {106, 7, 4000000000u, 65};     // told apart and put in order, not numbers that could be used as they are
        formats.push_back(kFormats[random() % std::size(kFormats)]);
    }
    own::KeyRanks<uint32_t> ranks;
    std::vector<uint32_t> kinds;
    for (int again = 0; again < 2; ++again) {              // the next picture begins anew
        ranks.clear();
        kinds.clear();
        for (const uint32_t& f : formats) kinds.push_back(ranks.add(f));
        ranks.settle();
    }
    for (size_t i = 0; i < formats.size(); ++i) CHECK_EQ(ranks.rank(kinds[i]), formats[i] == 7 ? 0u : formats[i] == 65 ? 1u : formats[i] == 106 ? 2u : 3u);
    const auto skins = [&](uint32_t a, uint32_t b) {
        const auto key = [&](uint32_t i) { return std::tuple(formats[i], meshes[i].skin.geometry.position.address, meshes[i].skin.geometry.index_address); };
        return key(a) < key(b);
    };
    const auto field_by_field = [&](uint32_t x, uint32_t y) {
        const auto &a = meshes[x], &b = meshes[y];
        const auto group = [](const own::CharacterMesh& m) { return m.sun_maps ? 1 : m.lamp_maps ? 2 : 0; };
        if (a.fine_only != b.fine_only) return b.fine_only;
        if (a.mask_only != b.mask_only) return b.mask_only;
        if (group(a) != group(b)) return group(a) < group(b);
        if (a.sun_maps != b.sun_maps) return a.sun_maps < b.sun_maps;
        if (a.lamp_maps != b.lamp_maps) return a.lamp_maps < b.lamp_maps;
        if (a.blended != b.blended) return b.blended;
        if (!a.blended && a.scenery != b.scenery) return a.scenery;      // what bends comes before the people who may hide it
        if (a.outline != b.outline) return b.outline;
        if (a.blended) return a.depth == b.depth ? x < y : a.depth < b.depth;
        return skins(x, y);
    };
    std::vector<uint32_t> want(meshes.size());
    std::vector<own::PeopleOrder> got;
    for (uint32_t i = 0; i < meshes.size(); ++i) want[i] = i, got.emplace_back(meshes[i], ranks.rank(kinds[i]), i);
    std::stable_sort(want.begin(), want.end(), field_by_field);
    std::shuffle(got.begin(), got.end(), random);
    std::sort(got.begin(), got.end(), [&](const auto& a, const auto& b) { return a.before(b, skins); });
    size_t other = 0;
    for (size_t i = 0; i < want.size(); ++i) other += got[i].index != want[i];
    CHECK_EQ(other, size_t{0});
}
