// SPDX-License-Identifier: GPL-3.0-or-later
// Our own light cubes (src/gfx/own/own_light_cubes.h) of made-up rooms, headless: the light of an open sky, of a wall in the sun at the right side, of the
// hours, of lamps and from above; and that a room is made anew only when something that enters it has changed, one a frame or all at once. Validation must
// report nothing.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/own_scene.h"
#include "own/own_light_cubes.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_light_cubes)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
constexpr uint32_t kEdge = own::RoomPictures::kEdge, kTexels = own::RoomPictures::kTexels;
using Color = std::array<float, 3>;

// A room of black walls that let nothing in, but for the one on `face`, which is white and looks at the middle of the room.
std::shared_ptr<own::RoomPictures> room_with(uint32_t face, uint32_t color = 0xffffffff, uint32_t sunlit = 0xffffffff) {
    static constexpr float kInwards[6][3] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, -1}};   // the fifth is the world's -z
    auto p = std::make_shared<own::RoomPictures>();
    p->texels.assign(size_t{3} * kTexels, 0);
    for (uint32_t t = 0; t < kTexels; ++t) {
        const uint32_t f = t / (kEdge * kEdge);
        uint32_t n = 0;
        for (int k = 0; k < 3; ++k) n |= static_cast<uint32_t>(std::lround((kInwards[f][k] + 1) * 511.5f)) << (10 * k);
        p->texels[t] = f == face ? color : 0xff000000;
        p->texels[kTexels + t] = n;
        p->texels[2 * kTexels + t] = sunlit;
    }
    return p;
}

struct Rig {
    std::unique_ptr<Device> dev;
    own::Retired retired;
    own::Shared shared;
    own::LightCubeMaker cubes;
    Image dome;
    own::FrameScene scene;
    std::shared_ptr<own::Light> light = std::make_shared<own::Light>();
    std::shared_ptr<own::LightCubes> from = std::make_shared<own::LightCubes>();
    uint64_t number = 0;
    float camera[16] = {};

    Rig() {
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return; }
        shared.dev = dev.get();
        shared.retired = &retired;
        ImageDesc id;
        id.format = VK_FORMAT_R8G8_UNORM;
        id.width = id.height = 4;
        id.array_layers = 6;
        id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        if (dev->create_image(id, &dome) != VK_SUCCESS) return;
        dev->submit_once([&](VkCommandBuffer cb) {     // half of the light from above reaches all sides, nothing of that from below
            turn(cb, dome, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue half = {{0.5f, 0, 0, 0}};
            const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
            vkCmdClearColorImage(cb, dome.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &half, 1, &all);
            turn(cb, dome, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        });
        config_set("gfx", "own_light_cubes", "true");
        if (cubes.init(shared)) ready = true;
        light->sun_direction[0] = light->sun_direction[2] = 0;
        light->sun_direction[1] = 1;
        for (float* c : {light->sky_color, light->ground_color}) c[0] = c[1] = c[2] = 0;
        light->dome = std::make_shared<own::Dome>();
        from->ramp.assign(256, {0, 0, 0});
        from->hour = 12;
    }
    ~Rig() {
        if (!dev) return;
        cubes.shutdown();
        retired.all(*dev);
        if (dome) dev->destroy_image(dome);
        config_set("gfx", "own_light_cubes", "false");
        const ValidationStats v = dev->validation_stats();
        CHECK_EQ(v.errors, 0u);
        if (v.errors) std::printf("    %s\n", v.first_error.c_str());
    }
    bool ready = false;
    static void turn(VkCommandBuffer cb, const Image& image, VkImageLayout a, VkImageLayout b) {
        VkImageMemoryBarrier2 m = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        m.image = image.image;
        m.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 6};
        m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        m.oldLayout = a;
        m.newLayout = b;
        m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        m.srcAccessMask = m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &m;
        vkCmdPipelineBarrier2(cb, &di);
    }
    own::CubeRoom& add(std::shared_ptr<const own::RoomPictures> pictures) {
        own::CubeRoom r;
        r.diffuse = 0x100 + 2 * from->rooms.size();
        r.mirrored = r.diffuse + 1;
        r.pictures = std::move(pictures);
        from->rooms.push_back(r);
        return from->rooms.back();
    }
    // One picture. How many rooms were made for it.
    uint32_t frame(bool goes_on = true) {
        light->cubes = std::make_shared<own::LightCubes>(*from);   // as a reader does it: new every time
        scene.light = std::make_shared<own::Light>(*light);
        const uint32_t before = cubes.counts.rooms;
        retired.collect(*dev, number, own::kSlots);
        dev->submit_once([&](VkCommandBuffer cb) {
            own::Context c;
            c.cb = cb;
            c.slot = static_cast<uint32_t>(number % own::kSlots);
            c.number = ++number;
            c.scene = &scene;
            c.previous_camera = goes_on ? camera : nullptr;
            cubes.prepare(c, own::kNoChange, dome.view);
        });
        return cubes.counts.rooms - before;
    }
    uint32_t settle() { uint32_t n = 0; while (n < 50 && frame()) ++n; return n; }
    // The middle of a face.
    Color middle(uint64_t handle, uint32_t face, uint32_t level = 0) {
        const Image* const image = cubes.image(handle);
        if (!image) return {-1, -1, -1};
        Buffer b;
        if (dev->create_buffer(8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &b, "test") != VK_SUCCESS) return {-1, -1, -1};
        const uint32_t edge = image->extent.width >> level;
        dev->submit_once([&](VkCommandBuffer cb) {
            turn(cb, *image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy copy = {};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, face, 1};
            copy.imageOffset = {static_cast<int32_t>(edge / 2), static_cast<int32_t>(edge / 2), 0};
            copy.imageExtent = {1, 1, 1};
            vkCmdCopyImageToBuffer(cb, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.buffer, 1, &copy);
            turn(cb, *image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        });
        dev->invalidate_buffer(b);
        uint16_t half[4];
        std::memcpy(half, b.mapped, sizeof half);
        dev->destroy_buffer(b);
        Color out;
        for (int k = 0; k < 3; ++k) out[k] = std::ldexp(static_cast<float>((half[k] & 1023) + (half[k] >> 10 ? 1024 : 0)), std::max(half[k] >> 10, 1) - 25);
        return out;
    }
};
bool near_to(float a, float b, float by) {
    if (std::abs(a - b) <= by) return true;
    std::printf("    %g instead of %g\n", a, b);
    return false;
}
}  // namespace

NXTEST(open_sky) {
    Rig t;
    REQUIRE(t.ready);
    for (uint32_t i = 0; i < 128; ++i) t.from->ramp[i] = {0.25f, 0.5f, 2};
    const uint64_t r = t.add(nullptr).diffuse;
    CHECK_EQ(t.cubes.view(r), VkImageView{});
    CHECK_EQ(t.frame(), 1u);
    CHECK(near_to(t.middle(r + 1, 2)[2], 2, 0.001f));
    CHECK(near_to(t.middle(r + 1, 2)[0], 0.25f, 0.001f));
    CHECK(near_to(t.middle(r + 1, 3)[2], 0, 0));
    CHECK(near_to(t.middle(r + 1, 2, 3)[2], 2, 0.04f));   // a step of its blue
    // What is rough gets all of it from above, half of it at the sides and nothing from below.
    CHECK(near_to(t.middle(r, 2)[2], 2, 0.04f));
    for (const uint32_t side : {0u, 1u, 4u, 5u}) CHECK(near_to(t.middle(r, side)[2], 1, 0.12f));
    CHECK(near_to(t.middle(r, 3)[2], 0, 0.04f));
    CHECK_EQ(t.cubes.view(r + 50), VkImageView{});
}

NXTEST(wall_in_the_sun) {
    Rig t;
    REQUIRE(t.ready);
    // On each side in turn, with the sun straight on it. Only that face shows it, and the rough cube is bright on that side and dark on the other.
    static constexpr float kFrom[6][3] = {{-1, 0, 0}, {1, 0, 0}, {0, -1, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, -1}};
    t.from->sun = {3.14159265f, 6.2831853f, 0};
    for (uint32_t face = 0; face < 6; ++face) {
        t.from->rooms.clear();
        const uint64_t r = t.add(room_with(face)).diffuse;
        std::copy_n(kFrom[face], 3, t.light->sun_direction);
        CHECK_EQ(t.frame(), 1u);
        for (uint32_t f = 0; f < 6; ++f) {
            const Color c = t.middle(r + 1, f);
            CHECK(near_to(c[0], f == face ? 1.0f : 0.0f, 0.01f));
            CHECK(near_to(c[1], f == face ? 2.0f : 0.0f, 0.02f));
            CHECK_EQ(c[2], 0.0f);
        }
        const float bright = t.middle(r, face)[0], away = t.middle(r, face ^ 1)[0];
        CHECK(bright > 0.5f);
        CHECK(near_to(away, 0, 0.001f));
        // The smoother levels keep it on its side, but for the little that comes from far around.
        CHECK(near_to(t.middle(r + 1, face, 1)[0], 1, 0.05f));
        CHECK(near_to(t.middle(r + 1, face ^ 1, 1)[0], 0, 0.01f));
    }
}

NXTEST(hours_lamps_and_above) {
    Rig t;
    REQUIRE(t.ready);
    t.from->sun = {3.14159265f, 3.14159265f, 3.14159265f};
    t.light->sun_direction[0] = -1;
    t.light->sun_direction[1] = 0;
    own::CubeRoom* room = &t.add(room_with(0, 0xffffffff, 0x000f0000));   // the sun reaches it in the fifth hour only
    const uint64_t r = room->diffuse + 1;
    t.from->hours[0] = 3;
    t.from->hours[1] = 4;
    t.from->hour_share = 0.25f;
    CHECK_EQ(t.frame(), 1u);
    CHECK(near_to(t.middle(r, 0)[0], 0.25f, 0.003f));
    t.from->hours[0] = 5;
    t.from->hours[1] = 6;
    t.from->hour = 18;
    CHECK_EQ(t.frame(), 1u);
    CHECK(near_to(t.middle(r, 0)[0], 0, 0));
    // A lamp's light that is the same from all sides, the first of the nine numbers.
    room->lamps[9] = 1 / 0.282095f;
    CHECK_EQ(t.frame(), 1u);
    CHECK(near_to(t.middle(r, 0)[1], 1, 0.01f));
    CHECK(near_to(t.middle(r, 0)[0], 0, 0));
    CHECK(near_to(t.middle(r, 1)[1], 0, 0));
    // Light from above: half of it arrives.
    room->lamps = {};
    t.light->sky_color[2] = own::kDomePi;
    CHECK_EQ(t.frame(), 1u);
    CHECK(near_to(t.middle(r, 0)[2], 0.5f, 0.01f));
    // The soft light of the sky comes through the openings only. The upper half is bright, and the wall looks to the side.
    t.light->sky_color[2] = 0;
    for (uint32_t i = 0; i < 128; ++i) t.from->ramp[i] = {1, 1, 1};
    std::fill_n(room->open, 6, 0.0f);
    t.frame(false);
    CHECK(near_to(t.middle(r, 0)[2], 0, 0));
    room->open[1] = 0.5f;                             // the wall on +x looks to -x
    t.frame(false);
    CHECK(near_to(t.middle(r, 0)[2], 0.25f, 0.04f));
}

// The light goes up by little steps, from just under a step of the cube's floats to just over it. What the cube holds has to follow, not only the count of
// what was made.
NXTEST(a_small_change_arrives) {
    Rig t;
    REQUIRE(t.ready);
    t.light->sun_direction[0] = -1;
    t.light->sun_direction[1] = 0;
    const uint64_t r = t.add(room_with(0)).diffuse + 1;
    const auto sun = [&](float by) { t.from->sun = {3.14159265f * by, 3.14159265f * by, 3.14159265f * by}; };
    sun(0.9995f);
    CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(float(t.middle(r, 0)[0]), 127 / 128.0f);
    sun(1.0002f);                                      // less than a thousandth more
    CHECK_EQ(t.frame(), 0u);
    CHECK_EQ(float(t.middle(r, 0)[0]), 127 / 128.0f);
    sun(1.0012f);
    CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(float(t.middle(r, 0)[0]), 1.0f);
}

// The sun goes within seconds while the hour runs on: some rooms a frame, the oldest first, and each has the light of its own frame. A light that is switched
// on at the same hour reaches all of them at once.
NXTEST(the_hour_takes_the_sun) {
    Rig t;
    REQUIRE(t.ready);
    t.light->sun_direction[0] = -1;
    t.light->sun_direction[1] = 0;
    for (int i = 0; i < 6; ++i) t.add(room_with(0));
    const auto sun = [&](float by) { t.from->sun = {3.14159265f * by, 3.14159265f * by, 3.14159265f * by}; };
    const auto has = [&](int room, float by) { return near_to(t.middle(t.from->rooms[room].mirrored, 0)[0], by, 0.01f); };
    sun(1);
    CHECK_EQ(t.frame(), 6u);
    sun(0.5f);
    t.from->hour += 0.0003f;
    CHECK_EQ(t.frame(), 4u);
    for (int i = 0; i < 6; ++i) CHECK(has(i, i < 4 ? 0.5f : 1));
    CHECK_EQ(t.frame(), 2u);                           // the hour stands still again, and nobody is forgotten
    for (int i = 0; i < 6; ++i) CHECK(has(i, 0.5f));
    CHECK_EQ(t.frame(), 0u);
    // It goes on in every frame: they take turns, and nobody is more than one step behind.
    for (int f = 1; f <= 3; ++f) {
        sun(0.5f - 0.1f * f);
        t.from->hour += 0.0003f;
        CHECK_EQ(t.frame(), 4u);
        int now = 0, before = 0;
        for (int i = 0; i < 6; ++i) (has(i, 0.5f - 0.1f * f) ? now : before) += has(i, 0.5f - 0.1f * f) || has(i, 0.6f - 0.1f * f);
        CHECK_EQ(now, 4);
        CHECK_EQ(before, 2);
    }
    CHECK_EQ(t.settle(), 1u);
    sun(1);
    CHECK_EQ(t.frame(), 6u);
    sun(0.5f);
    t.from->hour += 0.0003f;
    CHECK_EQ(t.frame(false), 6u);                      // and after a cut
}

// Only the sky changes, by more than a drift, while the hour runs on: four rooms a frame until all have it, though the jump itself is over after one frame.
NXTEST(the_sky_jumps_alone) {
    Rig t;
    REQUIRE(t.ready);
    for (int i = 0; i < 17; ++i) {
        own::CubeRoom& room = t.add(room_with(0));
        std::fill_n(room.open, 6, 0.0f);
        room.open[1] = 0.5f;                           // the wall on +x looks to -x
    }
    const auto lit = [&] {
        int n = 0;
        for (const own::CubeRoom& r : t.from->rooms) n += near_to(t.middle(r.mirrored, 0)[2], 0.25f, 0.04f);
        return n;
    };
    CHECK_EQ(t.frame(), 17u);
    CHECK_EQ(lit(), 0);
    for (uint32_t i = 0; i < 128; ++i) t.from->ramp[i] = {1, 1, 1};
    for (int f = 0; f < 5; ++f) {
        t.from->hour += 0.0003f;
        CHECK_EQ(t.frame(), f < 4 ? 4u : 1u);
    }
    CHECK_EQ(lit(), 17);
    CHECK_EQ(t.frame(), 0u);
    // It goes on by little steps after the jump: nobody is forgotten for that, and then one a frame has its turn again.
    for (uint32_t i = 0; i < 128; ++i) t.from->ramp[i] = {0, 0, 0};
    for (int f = 0; f < 6; ++f) {
        t.from->hour += 0.0003f;
        t.from->ramp[200][0] += 0.002f;
        CHECK_EQ(t.frame(), f < 4 ? 4u : 1u);
        if (f == 4) CHECK_EQ(lit(), 0);
    }
}

// A room whose pictures can not be brought asks for its turn in every frame. The others have theirs all the same.
NXTEST(a_room_that_can_not_be_made) {
    Rig t;
    REQUIRE(t.ready);
    t.light->sun_direction[0] = -1;
    t.light->sun_direction[1] = 0;
    for (int i = 0; i < 5; ++i) t.add(room_with(0));
    auto cut_off = std::make_shared<own::RoomPictures>();
    cut_off->texels.assign(kTexels, 0);                // one picture of the three
    const uint64_t bad = t.add(cut_off).diffuse;
    const auto sun = [&](float by) { t.from->sun = {3.14159265f * by, 3.14159265f * by, 3.14159265f * by}; };
    const auto have = [&](float by) {
        int n = 0;
        for (int i = 0; i < 5; ++i) n += near_to(t.middle(t.from->rooms[i].mirrored, 0)[0], by, 0.01f);
        return n;
    };
    sun(0.5f);
    CHECK_EQ(t.frame(), 5u);
    CHECK_EQ(t.frame(), 0u);
    sun(0.52f);                                        // a drift: one a frame
    for (int i = 0; i < 5; ++i) {
        t.from->hour += 0.0003f;
        CHECK_EQ(t.frame(), 1u);
    }
    CHECK_EQ(have(0.52f), 5);
    CHECK_EQ(t.frame(), 0u);
    sun(1);                                            // more than that, while the hour runs on: four
    t.from->hour += 0.0003f;
    CHECK_EQ(t.frame(), 4u);
    CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(have(1), 5);
    CHECK_EQ(t.frame(), 0u);
    CHECK_EQ(t.cubes.view(bad), VkImageView{});
    CHECK_EQ(t.cubes.counts.missing, 11u);             // once in each of them
}

NXTEST(only_what_changed) {
    Rig t;
    REQUIRE(t.ready);
    t.from->sun = {1, 1, 1};
    for (uint32_t i = 0; i < 3; ++i) t.add(room_with(i));
    CHECK_EQ(t.frame(), 3u);                           // the first picture: all of them
    CHECK_EQ(t.cubes.counts.skies, 1u);
    for (int i = 0; i < 5; ++i) CHECK_EQ(t.frame(), 0u);
    CHECK_EQ(t.frame(false), 0u);                      // a cut to the same light
    CHECK_EQ(t.cubes.counts.skies, 1u);
    CHECK_EQ(t.cubes.counts.uploads, 3u);
    // One room's own numbers.
    t.from->rooms[1].lamps[0] = 1;
    CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(t.frame(), 0u);
    // The light drifts: one a frame, until all have it.
    t.from->sun[0] = 1.01f;
    for (int i = 0; i < 3; ++i) CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(t.frame(), 0u);
    CHECK_EQ(t.cubes.counts.skies, 1u);
    // The sky too, with one sky for all.
    t.from->ramp.assign(256, {1, 1, 1});
    CHECK_EQ(t.frame(), 3u);
    t.from->ramp.assign(256, {1.01f, 1, 1});
    CHECK_EQ(t.settle(), 3u);
    CHECK_EQ(t.cubes.counts.skies, 3u);
    // It drifts in every frame: they take turns.
    for (int i = 0; i < 6; ++i) {
        t.from->sun[0] += 0.002f;
        CHECK_EQ(t.frame(), 1u);
    }
    CHECK_EQ(t.settle(), 2u);
    // By less than can be seen: nothing is made, until it has become more.
    const uint32_t skies = t.cubes.counts.skies;
    for (int i = 0; i < 4; ++i) {
        t.from->sun[0] += 0.0002f;
        t.from->ramp[7][1] += 0.0002f;
        t.light->sun_direction[0] += 0.0002f;
        t.from->hour += 0.04f;
        CHECK_EQ(t.frame(), 0u);
    }
    CHECK_EQ(t.frame(false), 0u);
    for (int i = 0; i < 2; ++i) t.from->sun[0] += 0.0002f;
    CHECK_EQ(t.settle(), 3u);
    CHECK_EQ(t.cubes.counts.skies, skies);
    t.from->ramp[7][1] += 0.0004f;
    CHECK_EQ(t.settle(), 3u);
    CHECK_EQ(t.cubes.counts.skies, skies + 1);
    // A jump of the light or of the hour, and a cut while it drifts: all at once.
    t.from->sun[0] = 2;
    CHECK_EQ(t.frame(), 3u);
    t.from->hour = 15;
    t.from->hour_share = 0.5f;
    CHECK_EQ(t.frame(), 3u);
    t.from->sun[0] = 2.01f;
    CHECK_EQ(t.frame(false), 3u);
    // Other pictures of a room, and a room that comes into view.
    t.from->rooms[2].pictures = room_with(4);
    CHECK_EQ(t.frame(), 1u);
    CHECK_EQ(t.cubes.counts.uploads, 4u);
    t.add(room_with(5));
    CHECK_EQ(t.frame(), 1u);
    // A dropped command buffer made nothing.
    t.cubes.discard();
    CHECK_EQ(t.frame(), 4u);
    // Without our numbers there are none of ours.
    const uint64_t r = t.from->rooms[0].diffuse;
    CHECK(t.cubes.view(r) != VkImageView{});
    t.from->ramp.clear();
    t.frame();
    CHECK_EQ(t.cubes.view(r), VkImageView{});
}
