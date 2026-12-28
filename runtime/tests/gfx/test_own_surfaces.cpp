// SPDX-License-Identifier: GPL-3.0-or-later
// A step in depth, lit red from all around and blue by a source that cannot be occluded. Check the actual light after blending.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "own/own_surfaces.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_surfaces)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
#include "own/shaders/spv/surfaces.vert.inc"
#include "own/shaders/spv/surfaces_test.frag.inc"

struct Rig {
    std::unique_ptr<Device> dev;
    own::Retired retired;
    own::Shared shared;
    own::Surfaces surfaces;
    own::Context c;
    own::FrameUniforms u = {};
    own::FrameScene scene;
    own::SurfaceSettings settings;
    uint32_t caster = 0, sun_loss = 0;
    bool takes_corners = true, person = false, horizontal = false, ground = false, whole = false, bits = false;   // bits: small things at odd pixels and at the picture's end. ground: what the person hides is known. whole: there is nobody
    uint32_t capsule_loss = 0;
    unsigned slope = 0;
    float steepness = 0.008f;
    bool omit_one = false;
    bool mask = false, shadows = true;
    Buffer pixels;
    Image color, depth, behind;

    bool init() {
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string error;
        dev = Device::create(dd, &error);
        if (!dev) { std::printf("device: %s\n", error.c_str()); return false; }
        CHECK(dev->validation_enabled());
        shared.dev = dev.get();
        shared.retired = &retired;
        c.uniforms = &u;
        c.scene = &scene;
        u.clip[0] = u.clip[5] = 2;
        u.clip[11] = 0.1f;
        u.clip[14] = -1;
        u.jitter[3] = 1;
        return surfaces.init(shared) && dev->create_buffer(128 * 96 * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &pixels, "surface test") == VK_SUCCESS;
    }

    ~Rig() {
        if (!dev) return;
        dev->wait_idle();
        surfaces.shutdown();
        retired.all(*dev);
        dev->destroy_buffer(pixels);
        dev->destroy_image(color);
        dev->destroy_image(depth);
        dev->destroy_image(behind);
        const auto v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("validation: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }

    bool draw(uint32_t width, uint32_t visible, bool flipped, float share, float sun = 0) {
        dev->destroy_image(color);
        dev->destroy_image(depth);
        dev->destroy_image(behind);
        gfx::ImageDesc d;
        d.width = width;
        d.height = 95;
        d.format = own::kSceneFormat;
        d.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (dev->create_image(d, &color) != VK_SUCCESS) return false;
        d.format = own::kDepthFormat;
        d.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (dev->create_image(d, &depth) != VK_SUCCESS || dev->create_image(d, &behind) != VK_SUCCESS) return false;
        c.extent = {width, d.height};
        c.area.extent = {visible, d.height};
        c.viewport = {0, flipped ? 95.0f : 0.0f, static_cast<float>(width), flipped ? -95.0f : 95.0f, 0, 1};
        c.slot = static_cast<uint32_t>(++c.number % own::kSlots);
        bool used = false;
        const bool ok = dev->submit_once([&](VkCommandBuffer cb) {
            c.cb = cb;
            VkRenderingAttachmentInfo a[3] = {}, z = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            if (!(used = surfaces.prepare(c, settings, a + 1, mask, shadows))) return;
            a[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            a[0].imageView = color.view;
            a[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            a[0].storeOp = z.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a[0].loadOp = a[1].loadOp = a[2].loadOp = z.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            a[0].clearValue.color = {{1, 1, 1, 1}};
            a[1].clearValue.color = {{0.5f, 0.5f, static_cast<float>((caster << 6) | sun_loss) / 255, static_cast<float>(capsule_loss + (takes_corners ? 0 : 64)) / 255}};   // +z
            a[2].clearValue.color = {{share, 0.5f * share, 0, sun}};
            z.imageView = depth.view;
            z.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            z.clearValue.depthStencil.depth = 0.05f;   // two units away
            own::image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, a[0].imageLayout, 0, 0,
                               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            own::image_barrier(cb, depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, z.imageLayout, 0, 0,
                               VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea.extent = c.extent;
            ri.layerCount = 1;
            ri.colorAttachmentCount = 3;
            ri.pColorAttachments = a;
            ri.pDepthAttachment = &z;
            vkCmdBeginRendering(cb, &ri);
            VkClearAttachment step = {VK_IMAGE_ASPECT_DEPTH_BIT};
            step.clearValue.depthStencil.depth = person && ground ? 0.1f : 0.0625f;   // 1.6 away, and somebody before the step 1
            if (slope) {
                // A plane receding at over twelve camera heights at the centre. Give it a different
                // shading normal, as on a bump map, to get a measurable loss on every row or column.
                const bool rows = slope == 1;
                for (int i = 0; i < static_cast<int>(rows ? d.height : width); ++i) {
                    step.clearValue.depthStencil.depth = std::clamp(0.05f + (46 - i) * steepness, 0.005f, 0.3f);
                    const VkClearRect line = {{{rows ? 0 : i, rows ? i : 0}, {rows ? width : 1u, rows ? 1u : d.height}}, 0, 1};
                    vkCmdClearAttachments(cb, 1, &step, 1, &line);
                }
                if (omit_one) {
                    // One sample of those around the pixels 47 and 48 takes no shadow. How much each
                    // loses by it shows the weight of that sample.
                    VkClearAttachment mark = {VK_IMAGE_ASPECT_COLOR_BIT, 1, a[1].clearValue};
                    mark.clearValue.color.float32[3] = 64.0f / 255;
                    const VkClearRect one = {{{46, 46}, {1, 1}}, 0, 1};
                    vkCmdClearAttachments(cb, 1, &mark, 1, &one);
                }
            } else {
                const VkClearRect rect = horizontal ? VkClearRect{{{0, 48}, {width, d.height - 48}}, 0, 1}
                                                    : VkClearRect{{{48, 0}, {width - 48, d.height}}, 0, 1};
                vkCmdClearAttachments(cb, 1, &step, 1, &rect);
                if (person) {
                    VkClearAttachment mark = {VK_IMAGE_ASPECT_COLOR_BIT, 1, a[1].clearValue};
                    mark.clearValue.color.float32[3] = 159.0f / 255;   // person, part 31
                    vkCmdClearAttachments(cb, 1, &mark, 1, &rect);
                    mark.colorAttachment = 2;
                    mark.clearValue.color = {{31.0f / 255, 77.0f / 255, 159.0f / 255, 119.0f / 255}};
                    vkCmdClearAttachments(cb, 1, &mark, 1, &rect);
                }
            }
            const auto small = [&] {
                if (!bits) return;
                VkClearAttachment near = {VK_IMAGE_ASPECT_DEPTH_BIT};
                near.clearValue.depthStencil.depth = 0.08f;
                const VkClearRect rects[] = {{{{21, 31}, {1, 3}}, 0, 1}, {{{70, 57}, {3, 1}}, 0, 1}, {{{static_cast<int32_t>(visible) - 3, 90}, {3, 5}}, 0, 1}};
                vkCmdClearAttachments(cb, 1, &near, 3, rects);
            };
            small();
            vkCmdEndRendering(cb);
            if (ground) {                            // the step without the person
                ri.colorAttachmentCount = 0;
                z.imageView = behind.view;
                own::image_barrier(cb, behind.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, z.imageLayout, 0, 0,
                                   VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                vkCmdBeginRendering(cb, &ri);
                step.clearValue.depthStencil.depth = 0.0625f;
                const VkClearRect rect = {{{48, 0}, {width - 48, d.height}}, 0, 1};
                vkCmdClearAttachments(cb, 1, &step, 1, &rect);
                small();
                vkCmdEndRendering(cb);
            }
            surfaces.apply(c, color, depth, true, ground ? surfaces.ground(c, behind) : whole ? &depth : nullptr);
            own::image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, a[0].imageLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy copy = {};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = color.extent;
            vkCmdCopyImageToBuffer(cb, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pixels.buffer, 1, &copy);
        });
        dev->invalidate_buffer(pixels);
        return used && ok;
    }

    // Positive half floats compare in the same order as their bits. 0x3c00 is one.
    uint16_t at(uint32_t x, int channel = 0, uint32_t y = 46) const {
        return static_cast<const uint16_t*>(pixels.mapped)[4 * (y * c.extent.width + x) + channel];
    }
};
}  // namespace

NXTEST(corners) {
    Rig r;
    REQUIRE(r.init());
    CHECK(!r.draw(128, 128, false, 1));             // zero strength, no images needed
    CHECK(!r.c.warm_marks);                        // no texture table in this rig
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    REQUIRE(r.draw(128, 128, false, 1));
    const auto red = r.at(46);
    CHECK(red < r.at(46, 1));
    CHECK(r.at(46, 1) < 0x3c00);
    CHECK_EQ(r.at(46, 2), 0x3c00);                 // no loss from blue
    CHECK_EQ(r.at(46, 3), 0x3c00);
    CHECK_EQ(r.at(50), 0x3c00);                    // the closer surface receives no shadow across the edge
    CHECK_EQ(r.at(2), 0x3c00);
    r.settings.corners.strength = 0.5f;
    REQUIRE(r.draw(128, 128, true, 1));
    CHECK(red < r.at(46) && r.at(46) < 0x3c00);
    REQUIRE(r.draw(127, 47, true, 1));
    CHECK_EQ(r.at(46), 0x3c00);                    // the step is outside our half
    REQUIRE(r.draw(99, 99, false, 0));
    CHECK_EQ(r.at(46), 0x3c00);                    // no light from all around
    r.takes_corners = false;
    REQUIRE(r.draw(99, 99, false, 1));
    CHECK_EQ(r.at(46), 0x3c00);                    // leaf with occlusion switched off
    r.u.clip[14] = 0;
    CHECK(!r.draw(99, 99, false, 1));              // unknown camera
}

// The four ways to look are the game's, and three of them are nearly the same. So a level that comes nearer throws more shade upwards in the picture
// than downwards, whichever way its rows go, and more to the left than to the right. The numbers are what our rule gives here, worked out beside it: sums
// over seven rows, or columns. The game's, with a look for each pixel and its blurs, are .83, .56 and 1.34. With turned ways the first two are alike, and
// ways mirrored left to right give about .89 for the last.
NXTEST(corners_look_the_game_s_ways) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    r.horizontal = true;                           // nearer from row 48 on
    const auto shade = [&](uint32_t x, uint32_t y) {
        const uint32_t half = r.at(x, 0, y);       // 0.5 to 1
        CHECK(half >= 0x3800 && half <= 0x3c00);
        return 1 - static_cast<float>(1024 + (half & 1023)) * (half < 0x3c00 ? 1 / 2048.0f : 1 / 1024.0f);
    };
    float lost[2] = {};
    for (const bool down : {false, true}) {        // the picture's rows
        REQUIRE(r.draw(128, 128, down, 1));
        for (uint32_t y = 32; y < 39; ++y) lost[down] += shade(64, y);
    }
    std::printf("    lost upwards %.3f, downwards %.3f\n", lost[1], lost[0]);
    CHECK(std::abs(lost[1] - 0.88f) < 0.05f);
    CHECK(std::abs(lost[0] - 0.56f) < 0.05f);
    CHECK(lost[1] > 1.25f * lost[0]);
    r.horizontal = false;                          // nearer from column 48 on
    REQUIRE(r.draw(128, 128, true, 1));
    float beside = 0;
    for (uint32_t x = 32; x < 39; ++x) beside += shade(x, 46);
    std::printf("    lost to the left %.3f\n", beside);
    CHECK(std::abs(beside - 1.43f) < 0.08f);
}

// Independent projection of the test's depth field onto a +z receiver. Use the same three
// spokes as the game, one pair of draws from a default mt19937 for each of the four
// interleaved turns. Work out every pixel needed by the two full-resolution blurs.
static float corner_reference(int x, int y, float slope = 0) {
    const auto distance = [&](int col, int row) {
        if (slope == 0) return col < 48 ? 2.0 : 1.6;
        return 0.1 / (0.05 + (46 - std::clamp(row, 0, 94)) * slope);
    };
    const auto shade = [&](int col, int row) {
        const double z = distance(col, row), radius = 0.9, bias = 0.05;
        std::mt19937 random;
        random.discard(2 * ((col & 1) + 2 * (row & 1)));
        const double first = random() / 4294967296.0, offset = random() / 4294967296.0;
        double sum = 0;
        for (int spoke = 0; spoke < 3; ++spoke) {
            const double angle = (first + spoke) * (2 * std::acos(-1.0) / 3);
            for (int i = 0; i < 5; ++i) {
                const double step = (i + offset) * radius / (24 * z);
                const int u = col + 2 * static_cast<int>(std::round(std::cos(angle) * (1 + 128 * step)));
                const int v = row + 2 * static_cast<int>(std::round(std::sin(angle) * (1 + 95 * step)));
                // Only the depth lookup stops at the border. The ray continues past the last row.
                const double hit = distance(u, v);
                const double dx = ((u - 63.5) * hit - (col - 63.5) * z) / 128;
                const double dy = ((v - 47) * hit - (row - 47) * z) / 95;
                const double d = std::hypot(dx, dy, z - hit);
                if (d > 0 && d < radius) sum += std::max(0.0, (z - hit) / d - bias) * (1 - d * d / (radius * radius));
            }
        }
        return std::min(1.0, 2 * sum / (15 * (1 - bias)));
    };
    // Each half of a blur includes the centre. A change in depth costs more the farther out it lies.
    const auto blur = [&](int col, int row, int dx, int dy, const auto& sample) {
        const double z = distance(col, row);
        double sum = 0, total = 0;
        for (int k = -3; k <= 3; ++k) {
            const int u = std::clamp(col + k * dx, 0, 127), v = std::clamp(row + k * dy, 0, 94);
            const double gap = k * (distance(u, v) - z);
            const double weight = k == 0 ? 2 : std::exp2(-2 * gap * gap / 9);
            sum += weight * sample(u, v);
            total += weight;
        }
        return sum / total;
    };
    const auto across = [&](int col, int row) { return blur(col, row, 1, 0, shade); };
    return static_cast<float>(blur(x, y, 0, 1, across));
}

// On the step the shade must change smoothly even between the samples.
NXTEST(corners_have_no_steps) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    float reference[20];
    for (int i = 0; i < 20; ++i) reference[i] = corner_reference(24 + i, 46);
    REQUIRE(r.draw(128, 128, true, 1));
    float last = 0, off = 0, step = 0;
    for (uint32_t i = 0; i < std::size(reference); ++i) {
        const uint32_t half = r.at(24 + i);
        REQUIRE(half >= 0x3800 && half < 0x3c00);  // 0.5 to 1
        const float lost = 1 - static_cast<float>(1024 + (half & 1023)) / 2048.0f;
        off = std::max(off, std::abs(lost - reference[i]));
        if (i) step = std::max(step, std::abs(lost - last - (reference[i] - reference[i - 1])));
        if (i) CHECK(lost > last + 0.002f);
        last = lost;
    }
    std::printf("    off the CPU reference %.4f, its steps %.4f\n", off, step);
    CHECK(off < 0.035f);
    CHECK(step < 0.025f);
}

// As in the game a look beyond the picture keeps the last row's depth. Clamping the
// position as well would bring the occluder too close and darken bumps at the edge.
NXTEST(corners_at_the_picture_edge) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    r.slope = 1;
    r.steepness = -0.0004f;
    float reference[7];
    for (int i = 0; i < 7; ++i) reference[i] = corner_reference(64, 82 + 2 * i, r.steepness);
    REQUIRE(r.draw(128, 128, true, 1));
    float off = 0;
    for (uint32_t i = 0; i < std::size(reference); ++i) {
        const uint32_t half = r.at(64, 0, 82 + 2 * i);
        REQUIRE(half >= 0x3800 && half < 0x3c00);  // 0.5 to 1
        off = std::max(off, std::abs(1 - static_cast<float>(1024 + (half & 1023)) / 2048.0f - reference[i]));
    }
    std::printf("    off the CPU reference %.4f\n", off);
    CHECK(off < 0.03f);
}

NXTEST(contact) {
    Rig r;
    REQUIRE(r.init());
    r.settings.contact = {0.5f, 0.02f, 0.0001f, 0.5f, 0, 1, 1, 12};
    CHECK(!r.draw(128, 128, false, 0, 1));         // no light data
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = 1;
    light->sun_direction[1] = light->sun_direction[2] = 0;
    r.scene.light = light;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK_EQ(r.at(42), 0x3c00);                    // ordinary scenery cannot cast this kind of shadow
    r.caster = 1;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK(r.at(42) < 0x3c00);
    CHECK_EQ(r.at(2), 0x3c00);
    REQUIRE(r.draw(128, 128, true, 0, 0));
    CHECK_EQ(r.at(42), 0x3c00);                    // no sunlight in this pixel
    r.caster = 2;
    REQUIRE(r.draw(128, 128, true, 0, 1));
    CHECK(r.at(42) < 0x3c00);
    r.settings.contact.exclude_grass = true;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK_EQ(r.at(42), 0x3c00);
    r.settings.contact.exclude_grass = false;
    r.settings.contact.near_distance = 4;
    r.settings.contact.far_distance = 8;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK_EQ(r.at(42), 0x3c00);                    // grass casts only at a distance
    r.caster = 1;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK(r.at(42) < 0x3c00);                     // leaves keep casting
    light->sun_color[0] = light->sun_color[1] = light->sun_color[2] = 0;
    CHECK(!r.draw(128, 128, true, 0, 1));          // indoors
}

NXTEST(contact_casters) {
    own::FrameScene scene;
    auto world = std::make_shared<own::Scene>();
    scene.world = world;
    auto& material = world->materials.emplace_back();
    material.casts = own::Casts::Leaves;
    world->instances.emplace_back().material_index = 0;
    world->shadow_draws.emplace_back().instance_count = 1;
    CHECK(!own::Surfaces::has_caster(scene));
    world->draws = world->shadow_draws;
    CHECK(own::Surfaces::has_caster(scene));
    material.casts = own::Casts::Grass;
    CHECK(own::Surfaces::has_caster(scene));
    world->surfaces.contact.exclude_grass = true;
    CHECK(!own::Surfaces::has_caster(scene));
    auto bending = std::make_shared<own::Characters>();
    scene.characters = bending;
    bending->materials.emplace_back().casts = own::Casts::Leaves;
    bending->meshes.emplace_back().material_index = 0;
    CHECK(own::Surfaces::has_caster(scene));
    bending->meshes.front().blended = true;
    CHECK(!own::Surfaces::has_caster(scene));
}

NXTEST(tilted_plane) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {3, 0.01f, 1, 1};
    const auto light = [&](uint32_t x, uint32_t y) {
        const int half = r.at(x, 0, y);
        return std::ldexp(static_cast<float>(1024 + (half & 1023)), (half >> 10) - 25);
    };
    for (unsigned axis : {1u, 2u}) {
        r.slope = axis;
        for (float step : {0.008f, -0.006f}) {
            r.steepness = step;
            for (float focal : {2.0f, 1024.0f}) {    // also stress a narrow lens
                r.u.clip[11] = 0.100045f;   // both tap depths round by more than 8 / 48640 in half precision
                r.u.clip[0] = r.u.clip[5] = focal;
                r.omit_one = false;
                REQUIRE(r.draw(99, 99, false, 1));
                const float all[] = {light(47, 47), light(48, 47), light(47, 48), light(48, 48)};
                r.omit_one = true;
                REQUIRE(r.draw(99, 99, false, 1));
                const int odd = r.at(47, 0, 47);
                CHECK(light(47, 47) > all[0]);
                CHECK(odd < 0x3c00);
                if (focal > 2) {                         // the plane bends too much within a blended read: the four samples around, all alike
                    for (uint32_t y : {47u, 48u})
                        for (uint32_t x : {47u, 48u}) CHECK(std::abs(int(r.at(x, 0, y)) - odd) <= 2);
                    continue;
                }
                // What the sample without shade takes away falls with its distance: 11 of 32 to a side for an odd pixel, a quarter for an even one. The
                // blended reads lie a little off so steep a plane, so the shares are up to .76 and .55 in place of .73 and .53.
                constexpr float kShare[] = {1, 0.745f, 0.745f, 0.54f};
                const float most = light(47, 47) - all[0];
                CHECK(most > 0.01f);
                for (uint32_t i = 1; i < 4; ++i) {
                    const float gone = light(47 + (i & 1), 47 + (i >> 1)) - all[i];
                    if (std::abs(gone - kShare[i] * most) >= 0.03f * most + 0.001f) std::printf("    share %u: %.4f of %.4f\n", i, gone, most);
                    CHECK(std::abs(gone - kShare[i] * most) < 0.03f * most + 0.001f);
                }
            }
        }
    }
}

NXTEST(capsules_alone) {
    Rig r;
    REQUIRE(r.init());
    auto world = std::make_shared<own::Scene>();
    world->capsules.emplace_back();
    r.scene.world = world;
    r.capsule_loss = 32;
    r.u.clip[11] = 0;  // no valid distance and no need for it
    REQUIRE(r.draw(127, 127, false, 1));
    CHECK(r.at(47) >= 0x37dc && r.at(47) <= 0x37e4);
    r.person = true;
    REQUIRE(r.draw(127, 127, false, 1));
    CHECK_EQ(r.at(50), 0x3c00);
}

NXTEST(people_and_capsules) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {0.9f, 0.05f, 1, 0.25f};
    r.person = true;
    REQUIRE(r.draw(128, 128, false, 1));
    CHECK_EQ(r.at(46), 0x3c00);   // neither the body nor its feet cast corners
    CHECK_EQ(r.at(49), 0x3c00);
    r.person = false;
    REQUIRE(r.draw(128, 128, false, 1));
    const auto corner = r.at(46);
    CHECK(corner < 0x3c00);
    r.person = r.ground = true;
    REQUIRE(r.draw(128, 128, false, 1));
    CHECK_EQ(r.at(46), corner);   // but the step behind the body does
    CHECK_EQ(r.at(49), 0x3c00);
    r.person = r.ground = false;
    r.capsule_loss = 32;
    REQUIRE(r.draw(128, 128, false, 1));
    CHECK(r.at(46) >= 0x37dc && r.at(46) <= 0x37e4);   // 1 - 32/63 in half precision
    CHECK_EQ(r.at(46), r.at(4));   // larger loss wins, no second multiplication
    CHECK_EQ(r.at(46, 2), 0x3c00);
    r.capsule_loss = 0;
    r.horizontal = true;
    r.settings.corners.strength = 0;
    r.settings.contact = {0.5f, 0.02f, 0.0001f, 0.5f, 0, 1, 1, 12};
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = 0;
    light->sun_direction[1] = 1;
    r.scene.light = light;
    r.caster = 1;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK(r.at(46, 0, 42) < 0x3c00);
    r.sun_loss = 40;   // already darker than half in the shadow map
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK_EQ(r.at(46, 0, 42), 0x3c00);
    r.sun_loss = 0;
    r.person = true;
    REQUIRE(r.draw(128, 128, false, 0, 1));
    CHECK_EQ(r.at(46, 0, 42), 0x3c00);   // nor short shadows
}

// The search reads the depth itself where nobody is in the view, else every other pixel of it, kept before people came. Nobody may see which.
NXTEST(corners_with_and_without_people) {
    Rig r;
    REQUIRE(r.init());
    r.settings.corners = {0.9f, 0.05f, 1, 0.65f};
    r.bits = true;
    for (const uint32_t visible : {128u, 127u, 90u}) {
        for (const bool flipped : {false, true}) {
            std::vector<uint16_t> seen[2];
            for (const bool kept : {false, true}) {
                r.whole = !kept;
                r.ground = kept;
                REQUIRE(r.draw(128, visible, flipped, 1));
                for (uint32_t y = 0; y < 95; ++y)
                    for (uint32_t x = 0; x < visible; ++x) seen[kept].push_back(r.at(x, 0, y));
            }
            CHECK(seen[0] == seen[1]);
            CHECK(std::count_if(seen[0].begin(), seen[0].end(), [](uint16_t v) { return v < 0x3c00; }) > 95);
        }
    }
}

NXTEST(mask_only) {
    Rig r;
    REQUIRE(r.init());
    r.shadows = false;
    CHECK(!r.draw(127, 63, false, 1));
    r.mask = true;
    r.person = true;
    REQUIRE(r.draw(127, 63, false, 1));
    CHECK(r.c.surface_image != VK_NULL_HANDLE);
    CHECK(r.c.shares_image != VK_NULL_HANDLE);
    CHECK_EQ(r.at(46), 0x3c00);
    r.person = false;
    r.capsule_loss = 63;
    REQUIRE(r.draw(128, 128, true, 1));
    CHECK_EQ(r.at(46), 0x3c00);   // disabled even with a nonzero shadow value
    r.mask = false;
    CHECK(!r.draw(128, 128, true, 1));
    r.shadows = true;
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    REQUIRE(r.draw(128, 128, true, 1));
    CHECK_EQ(r.at(46), 0);
}

NXTEST(edges_after_shadows) {
    struct Lines final : own::Part {
        const char* name() const override { return "lines"; }
        bool init(const own::Shared&) override { return true; }
        void shutdown() override {}
        bool wants_edges(const own::Context&) const override { return true; }
        void draw_edges(own::Context& c) override {
            if (!c.depth || !c.surface_image || !c.shares_image || c.surface_image == c.shares_image) return;
            VkClearAttachment edge = {VK_IMAGE_ASPECT_COLOR_BIT};
            edge.clearValue.color = {{0.5f, 0, 0, 1}};
            const VkClearRect rect = {{{46, 46}, {1, 1}}, 0, 1};
            vkCmdClearAttachments(c.cb, 1, &edge, 1, &rect);
        }
    };
    Rig r;
    REQUIRE(r.init());
    std::unique_ptr<own::Part> parts[] = {std::make_unique<Lines>()};
    r.c.parts = parts;
    r.mask = true;
    r.capsule_loss = 63;
    r.settings.corners = {0.9f, 0.05f, 1, 1};
    for (const bool shadows : {false, true}) {
        r.shadows = shadows;
        REQUIRE(r.draw(127, 63, false, 1));
        CHECK_EQ(r.at(46), 0x3800);   // drawn last, at half intensity even under a full capsule
        CHECK_EQ(r.at(45), shadows ? 0 : 0x3c00);
        CHECK(!r.c.depth);
    }
}

// A part that reads both surface pictures on a sunless map. Its shader checks all four bytes of the
// second picture. Even after a frame with shadows the request alone must work without a shadow pass.
NXTEST(sunless_people) {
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
            p.fs = own::make_module(dev, kSurfacesTestFrag, sizeof kSurfacesTestFrag);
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
    Rig r;
    REQUIRE(r.init());
    std::unique_ptr<own::Part> parts[] = {std::make_unique<Read>()};
    REQUIRE(parts[0]->init(r.shared));
    r.c.parts = parts;
    r.mask = parts[0]->wants_people(r.c);
    r.person = true;
    for (float strength : {0.0f, 1.0f, 0.0f}) {
        r.settings.corners = {0.9f, 0.05f, 1, strength};
        REQUIRE(r.draw(127, 63, false, 1));
        CHECK_EQ(r.at(46), 0x3c00);    // world
        CHECK_EQ(r.at(50), 0x3800);    // person, also checked for the line colour by the test shader
    }
    r.settings.corners.strength = 1;
    r.u.clip[14] = 0;    // no projection for screen shadows, but both attachments still readable
    REQUIRE(r.draw(127, 63, false, 1));
    CHECK(!r.surfaces.shadows());
    CHECK_EQ(r.at(46), 0x3c00);
    CHECK_EQ(r.at(50), 0x3800);
}
