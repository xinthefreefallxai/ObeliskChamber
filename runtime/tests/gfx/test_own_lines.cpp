// SPDX-License-Identifier: GPL-3.0-or-later
// The lines inside clothes (own_lines.cpp) on planted pictures of a figure: every pixel against the same rule on the CPU, and what must get none.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "nxrt/own_characters.h"
#include "own/own_part.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_lines)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
uint32_t kW = 768, kH = 432;                // 0.4 pixels in 1/1080 of the height: the widest line reaches farther than the grid that finds it
constexpr float kNear = 0.1f, kFocal = 2.0f;
using V3 = std::array<float, 3>;

// What the people's shader leaves in a pixel. away: along the view, in metres.
struct Texel {
    bool person = false;
    float away = 20, width = 0;
    int part = 0;
    V3 normal = {0, 0, 1}, line = {0, 0, 0};
    // The hull round a figure. Beside: nobody is under it. Over: a body is, whose width and part these are. The colour is the hull's.
    enum { Body, Beside, Over } hull = Body;
};
using Figure = std::vector<Texel>;

float unpack_half(uint16_t h) {
    const int e = h >> 10 & 31;
    const float m = static_cast<float>(h & 1023) / 1024;
    return (h & 0x8000 ? -1.0f : 1.0f) * (e ? std::ldexp(1 + m, e - 15) : std::ldexp(m, -14));
}
uint32_t pack_color(const V3& c) {        // RGB9E5
    const float most = std::max({c[0], c[1], c[2]});
    const int e = most > 0 ? std::max(0, static_cast<int>(std::floor(std::log2(most))) + 16) : 0;
    uint32_t v = static_cast<uint32_t>(e) << 27;
    for (int i = 0; i < 3; ++i) v |= std::min(static_cast<uint32_t>(std::lround(std::ldexp(c[i], 24 - e))), 511u) << (9 * i);
    return v;
}
V3 stored(const V3& n) {                  // the camera looks along -z: the view's axes are the world's
    return {n[0] * 0.5f + 0.5f, n[1] * 0.5f + 0.5f, std::sqrt(std::max(0.0f, 1 - n[0] * n[0] - n[1] * n[1])) * 0.5f + 0.5f};
}

// The rule itself, on whole pixels. unit: pixels in 1/1080 of the height.
struct Line { float strength = 0; V3 color = {}; };
Line rule(const Figure& f, int x, int y, float unit, float fading) {
    const auto at = [&](int dx, int dy, float units) -> std::pair<int, int> {
        const int n = std::max(static_cast<int>(std::ceil(units * unit - 0.51f)), units > 0.5f ? 1 : 0);
        return {std::clamp(x + dx * n, 0, int(kW) - 1), std::clamp(y + dy * n, 0, int(kH) - 1)};
    };
    const auto texel = [&](std::pair<int, int> p) -> const Texel& { return f[size_t(p.second) * kW + p.first]; };
    const auto far = [&](std::pair<int, int> p) {
        const Texel& t = texel(p);
        const float vx = ((p.first + 0.5f) / kW * 2 - 1) / kFocal, vy = ((p.second + 0.5f) / kH * 2 - 1) / kFocal;
        return t.person && t.hull != Texel::Beside ? t.away * std::sqrt(1 + vx * vx + vy * vy) : 1000.0f;
    };
    const auto width = [&](std::pair<int, int> p) { return texel(p).person && texel(p).hull != Texel::Beside ? texel(p).width : 0.0f; };
    const auto part = [&](const Texel& t) { return t.person && t.hull != Texel::Beside ? t.part : 0; };
    const Texel& here = texel({x, y});
    if (!here.person) return {};
    float reach = here.width / 2;
    for (const float corner : {2.0f, 4.0f}) {
        if (reach > 0) break;
        float nearest = 9999;
        for (const auto [dx, dy] : {std::pair{-1, -1}, {1, -1}, {-1, 1}, {1, 1}})
            if (const auto p = at(dx, dy, corner); far(p) <= nearest) nearest = far(p), reach = width(p);
    }
    if (reach == 0) return {};
    float d[3][3], nearest = 9999, wide = 0, turn[3][3];
    int mx = 0, my = 0;
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i) {
            const auto p = i == 1 && j == 1 ? std::pair{x, y} : at(i - 1, j - 1, reach);
            d[j][i] = far(p);
            const V3 a = stored(here.normal), b = stored(texel(p).normal);
            turn[j][i] = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
            if (d[j][i] <= nearest) nearest = d[j][i], wide = width(p), mx = i - 1, my = j - 1;
        }
    const auto two = [](float v) { return std::clamp(v, -2.0f, 2.0f); };
    const float gx = d[0][2] + 2 * d[1][2] + d[2][2] - d[0][0] - 2 * d[1][0] - d[2][0], gy = d[0][0] + 2 * d[0][1] + d[0][2] - d[2][0] - 2 * d[2][1] - d[2][2];
    const float a = std::clamp(std::hypot(gx, gy) - 1, 0.0f, 1.0f);
    float s = d[1][1] - nearest > 0.01f ? a : 0;
    if (a < 0.5f) {
        const float tx = two(turn[0][2]) + two(2 * turn[1][2]) + two(turn[2][2]) - two(turn[0][0]) - two(2 * turn[1][0]) - two(turn[2][0]),
                    ty = two(turn[0][0]) + two(2 * turn[0][1]) + two(turn[0][2]) - two(turn[2][0]) - two(2 * turn[2][1]) - two(turn[2][2]);
        s += std::clamp(2 * std::min(std::hypot(tx, ty), 1.0f) - 1, 0.0f, 1.0f);
    }
    int begins = 0;
    for (int j = -1; j < 2 && wide > 0; ++j)
        for (int i = -1; i < 2; ++i)
            if (const Texel& t = texel(at(i, j, wide)); (i || j) && part(t) > (here.hull ? 0 : part(here))) ++begins;
    Line out;
    out.strength = std::clamp(s + std::min(begins / 4.0f, 1.0f), 0.0f, 1.0f) * (1 + fading * (std::clamp(wide / 2, 0.0f, 1.0f) - 1));
    auto q = at(mx, my, wide);
    if (!texel(q).person) q = mx || my ? at(mx, my, reach) : std::pair{x, y};
    out.color = texel(q).line;
    return out;
}

struct Rig {
    std::unique_ptr<Device> dev;
    own::Retired retired;
    own::Shared shared;
    std::unique_ptr<own::Part> part = own::make_lines_part();
    own::Context c;
    own::FrameUniforms u = {};
    own::FrameScene scene;
    std::shared_ptr<own::Characters> people = std::make_shared<own::Characters>();
    Buffer in, out;
    Image color, depth, surface, shares;
    bool started = false;

    bool make() {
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
        c.extent = c.area.extent = {kW, kH};
        u.clip[0] = u.clip[5] = kFocal;
        u.clip[11] = kNear;
        u.clip[14] = -1;
        scene.characters = people;
        people->bones.push_back({{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}});
        own::CharacterMesh& m = people->meshes.emplace_back();
        m.pose = {0, 1};
        m.line = 1;
        m.bounds = {{0, 0, -5}, {4, 4, 1}};
        const auto image = [&](VkFormat format, VkImageUsageFlags usage, Image& i) {
            gfx::ImageDesc d;
            d.width = kW;
            d.height = kH;
            d.format = format;
            d.usage = usage;
            return dev->create_image(d, &i) == VK_SUCCESS;
        };
        constexpr VkImageUsageFlags kIn = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        started = part->init(shared);
        return started && image(own::kSceneFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, color) &&
               image(own::kDepthFormat, kIn | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, depth) && image(VK_FORMAT_R8G8B8A8_UNORM, kIn, surface) &&
               image(VK_FORMAT_R8G8B8A8_UNORM, kIn, shares) &&
               dev->create_buffer(kW * kH * 12, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &in, "lines test, in") == VK_SUCCESS &&
               dev->create_buffer(kW * kH * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &out, "lines test, out") == VK_SUCCESS;
    }
    ~Rig() {
        if (!dev) return;
        dev->wait_idle();
        part->shutdown();
        retired.all(*dev);
        for (Buffer* b : {&in, &out}) if (*b) dev->destroy_buffer(*b);
        for (Image* i : {&color, &depth, &surface, &shares}) if (*i) dev->destroy_image(*i);
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("validation: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }

    // The picture was white everywhere. up: its first row is the lowest. False: the part asked for nothing.
    bool draw(const Figure& f, bool up = false) {
        c.viewport = {0, up ? 0.0f : float(kH), float(kW), up ? float(kH) : -float(kH), 0, 1};
        u.jitter[3] = up ? 1.0f : -1.0f;
        c.slot = static_cast<uint32_t>(++c.number % own::kSlots);
        part->prepare(c);
        if (!part->wants_edges(c)) return false;
        auto* d = static_cast<float*>(in.mapped);
        auto* s = static_cast<uint8_t*>(in.mapped) + kW * kH * 4;
        auto* l = reinterpret_cast<uint32_t*>(s + kW * kH * 4);
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                const size_t to = size_t{up ? kH - 1 - y : y} * kW + x;
                const Texel& t = f[size_t{y} * kW + x];
                d[to] = kNear / t.away;
                V3 n = t.normal;
                const float whole = std::abs(n[0]) + std::abs(n[1]) + std::abs(n[2]);
                s[4 * to] = static_cast<uint8_t>(2 * std::lround((n[0] / whole * 0.5f + 0.5f) * 127) + 1);   // the lowest bit says something else
                s[4 * to + 1] = static_cast<uint8_t>(std::lround((n[1] / whole * 0.5f + 0.5f) * 255));
                const uint32_t side = (x / 8 + y / 8) & 7;            // the other bits on people: for another part, and no lines come from them
                s[4 * to + 2] = static_cast<uint8_t>(t.person && t.hull != Texel::Beside ? static_cast<uint32_t>(std::lround(t.width * 16)) | (side & 3) << 6 : 40u);   // a shadow on the wall
                s[4 * to + 3] = static_cast<uint8_t>(t.hull == Texel::Beside ? 128u : t.person ? 128u + static_cast<uint32_t>(t.part) + (side >> 2) * 64 : 63u);
                l[to] = t.person ? (pack_color(t.line) & ~1u) | (t.hull != Texel::Body) : 0x12345678u;
            }
        dev->flush_buffer(in);
        const bool ok = dev->submit_once([&](VkCommandBuffer cb) {
            c.cb = cb;
            constexpr VkImageLayout kTo = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_COPY_BIT;
            VkDeviceSize from = 0;
            for (const Image* i : {&depth, &surface, &shares}) {
                const VkImageAspectFlags aspect = i == &depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                own::image_barrier(cb, i->image, aspect, VK_IMAGE_LAYOUT_UNDEFINED, kTo, 0, 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkBufferImageCopy copy = {};
                copy.bufferOffset = std::exchange(from, from + kW * kH * 4);
                copy.imageSubresource = {aspect, 0, 0, 1};
                copy.imageExtent = {kW, kH, 1};
                vkCmdCopyBufferToImage(cb, in.buffer, i->image, kTo, 1, &copy);
                own::image_barrier(cb, i->image, aspect, kTo, kRead, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            constexpr VkImageLayout kDraw = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kFrom = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            constexpr VkPipelineStageFlags2 kColor = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            own::image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, kDraw, 0, 0, kColor, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            a.imageView = color.view;
            a.imageLayout = kDraw;
            a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a.clearValue.color = {{1, 1, 1, 0.25f}};
            VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea.extent = c.extent;
            ri.layerCount = ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &a;
            vkCmdBeginRendering(cb, &ri);
            const VkViewport whole = {0, 0, float(kW), float(kH), 0, 1};
            vkCmdSetViewport(cb, 0, 1, &whole);
            vkCmdSetScissor(cb, 0, 1, &c.area);
            c.surface_image = surface.view;
            c.shares_image = shares.view;
            c.depth = depth.view;
            part->draw_edges(c);
            vkCmdEndRendering(cb);
            own::image_barrier(cb, color.image, VK_IMAGE_ASPECT_COLOR_BIT, kDraw, kFrom, kColor, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kCopy, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy copy = {};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {kW, kH, 1};
            vkCmdCopyImageToBuffer(cb, color.image, kFrom, out.buffer, 1, &copy);
        });
        dev->invalidate_buffer(out);
        return ok;
    }
    float at(int x, int y, int channel, bool up = false) const {
        return unpack_half(static_cast<const uint16_t*>(out.mapped)[4 * (size_t(up ? int(kH) - 1 - y : y) * kW + x) + channel]);
    }
};

// A coat 5 m away with a sleeve before it, a fold, a belt that is another part, and a bare hand that lies half before the coat and half before the wall.
Figure dressed(float width, bool coat = true) {
    Figure f(size_t{kW} * kH);
    const auto fill = [&](int x0, int y0, int x1, int y1, const Texel& t) {
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) f[size_t(y) * kW + x] = t;
    };
    if (coat) {
        fill(160, 80, 480, 360, {true, 5, width, 3, {0, 0, 1}, {0.1f, 0.05f, 0.02f}});
        for (int x = 336; x < 480; ++x)       // the cloth turns to the left and then to the right in a fold
            for (int y = 80; y < 360; ++y) f[size_t(y) * kW + x].normal = {x < 360 ? -0.9f : 0.9f, 0, std::sqrt(1 - 0.81f)};
        fill(200, 120, 280, 320, {true, 4.6f, width, 3, {0, 0, 1}, {0.02f, 0.1f, 0.05f}});
        fill(296, 240, 352, 264, {true, 5, width, 9, {0, 0, 1}, {0.05f, 0.02f, 0.1f}});
        fill(478, 80, 482, 160, {true, 5.05f, 0, 0, {0, 0, 1}, {0.01f, 0.01f, 0.01f}, Texel::Beside});
        fill(280, 120, 283, 320, {true, 4.65f, width, 3, {0, 0, 1}, {0.01f, 0.01f, 0.01f}, Texel::Over});
    }
    fill(400, 160, 600, 208, {true, 4.8f, 0, 3, {0, 0, 1}, {0.2f, 0.1f, 0.05f}});
    return f;
}
}  // namespace

// Lines of several widths, near and from above, and a picture that is stored from the bottom up.
NXTEST(lines_by_the_rule) {
    Rig r;
    REQUIRE(r.make());
    for (const float width : {1.75f, 3.9375f})
        for (const float fading : {1.0f, 0.0f})
            for (const bool up : {false, true}) {
                r.people->fading_lines = fading;
                const Figure f = dressed(width);
                REQUIRE(r.draw(f, up));
                float most = 0;
                int lines = 0, wrong = 0;
                for (int y = 0; y < int(kH); ++y)
                    for (int x = 0; x < int(kW); ++x) {
                        const Line l = rule(f, x, y, kH / 1080.0f, fading);
                        lines += l.strength > 0.02f;
                        for (int i = 0; i < 3; ++i) {
                            const float off = std::abs(r.at(x, y, i, up) - (1 + (l.color[i] - 1) * l.strength));
                            most = std::max(most, off);
                            wrong += off > 0.03f;
                        }
                        if (r.at(x, y, 3, up) != 0.25f) ++wrong;      // the scene's alpha says something else
                    }
                std::printf("      %.2f units wide, fading %.0f, rows go %s: %d points of lines, off by %.4f at most\n", width, fading, up ? "up" : "down", lines, most);
                CHECK(lines > 500);
                CHECK_EQ(wrong, 0);
            }
}

// Which places get one, and whose colour it has.
NXTEST(where_lines_are) {
    Rig r;
    REQUIRE(r.make());
    REQUIRE(r.draw(dressed(1.75f)));
    const auto dark = [&](int x, int y) { return r.at(x, y, 1) < 0.7f; };
    CHECK(dark(199, 200) && r.at(199, 200, 1) > r.at(199, 200, 0));   // beside the sleeve, on the coat behind it, in the sleeve's green
    CHECK(!dark(200, 200) && !dark(240, 200));                  // not on the sleeve
    CHECK(dark(320, 239));                                      // over the belt
    CHECK(dark(360, 120));                                      // the fold
    CHECK(!dark(120, 200) && !dark(159, 200) && !dark(160, 200));     // the coat's rim belongs to the other kind of line
    CHECK(!dark(560, 184) && !dark(599, 184));                  // the hand before the wall
    // A bare arm alone has none, whatever its mesh asks for.
    REQUIRE(r.draw(dressed(1.75f, false)));
    float least = 1;
    for (int y = 0; y < int(kH); ++y)
        for (int x = 0; x < int(kW); ++x) least = std::min(least, r.at(x, y, 1));
    CHECK_EQ(least, 1.0f);
}

// Where the game's outline is pale or thin: its hull is nobody's to this step, a thousand metres away, so beside clothes it gets the tone of the cloth
// next to it. And what lies less than half a pixel away is the pixel itself. The numbers are the game's: the picture is as wide as 4K, a unit is two pixels.
NXTEST(the_hull_beside_clothes) {
    const uint32_t w = kW, h = kH;
    kW = 3840, kH = 2160;
    {
        Rig r;
        REQUIRE(r.make());
        const V3 cloth = {0.16f, 0.12f, 0.08f}, hull = {0.01f, 0.01f, 0.01f}, bright = {0.18f, 0.18f, 0.18f};
        Figure f(size_t{kW} * kH);
        const auto fill = [&](int x0, int y0, int x1, int y1, const Texel& t) {
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) f[size_t(y) * kW + x] = t;
        };
        const auto shell = [&](int x0, int y0, int x1, int y1, int wide, const Texel& t) {   // with its hull, which lies five centimetres farther away
            fill(x0 - wide, y0 - wide, x1 + wide, y1 + wide, {true, t.away + 0.05f, 0, 0, {1, 0, 0}, hull, Texel::Beside});
            fill(x0, y0, x1, y1, t);
        };
        // A sole and a blade near by: two units wide, the hull is three pixels. Both are thinner than the reach of the line.
        shell(400, 400, 900, 412, 3, {true, 3, 2, 20, {0, 0, 1}, cloth});
        shell(400, 700, 406, 1200, 3, {true, 3, 2, 30, {0, 0, 1}, bright});
        // A feather's tip from above: half a unit wide, with a hull of one pixel.
        shell(1600, 400, 1604, 420, 1, {true, 20, 0.5f, 12, {0, 0, 1}, bright});
        // A horse's back with a bright rim, half a unit too. Another part of it lies ten centimetres before it.
        shell(1600, 800, 1900, 900, 1, {true, 20, 0.5f, 12, {0, 0, 1}, cloth});
        fill(1700, 830, 1800, 860, {true, 18.5f, 0.5f, 12, {0, 0, 1}, cloth});
        // Bare skin has no such line: its hull stays as it is.
        shell(2400, 400, 2500, 500, 3, {true, 3, 0, 5, {0, 0, 1}, cloth});
        r.people->fading_lines = 0;
        REQUIRE(r.draw(f));
        const auto is = [&](const char* what, int x, int y, const V3& c) {
            const V3 got = {r.at(x, y, 0), r.at(x, y, 1), r.at(x, y, 2)};
            const bool same = std::abs(got[0] - c[0]) < 0.01f && std::abs(got[1] - c[1]) < 0.01f && std::abs(got[2] - c[2]) < 0.01f;
            if (!same) std::printf("      %s: %.3f %.3f %.3f, not %.3f %.3f %.3f\n", what, got[0], got[1], got[2], c[0], c[1], c[2]);
            CHECK(same);
        };
        const V3 white = {1, 1, 1};                 // the picture, where no line is laid over it
        for (const int out : {1, 2, 3}) {
            is("under the sole", 600, 411 + out, cloth);
            is("beside the blade", 405 + out, 900, bright);
            is("on its other side", 400 - out, 900, bright);
            is("round bare skin", 2499 + out, 450, white);
        }
        is("the sole itself", 600, 411, white);
        is("the blade itself", 402, 900, white);
        is("beside the tip", 1604, 410, bright);
        is("below the tip", 1602, 420, white);                  // the four that are looked at lie four pixels to its left and right, and the tip is between them
        for (const int x : {1600, 1601, 1602, 1603}) is("the tip itself", x, 410, white);
        is("the rim of the back", 1750, 800, white);
        is("beside what lies before it", 1750, 829, white);     // half a pixel away is this pixel
        int wrong = 0;
        for (int y = 380; y < 1220; ++y)
            for (int x = 380; x < 2520; ++x) {
                const Line l = rule(f, x, y, 2, 0);
                for (int i = 0; i < 3; ++i) wrong += std::abs(r.at(x, y, i) - (1 + (l.color[i] - 1) * l.strength)) > 0.03f;
            }
        CHECK_EQ(wrong, 0);
    }
    kW = w, kH = h;
}

// Nothing is asked for without a mesh that has lines and can be seen, and nothing beyond the box of one that has.
NXTEST(only_where_cloth_is) {
    Rig r;
    REQUIRE(r.make());
    own::CharacterMesh& m = r.people->meshes[0];
    const own::CharacterMesh whole = m;
    const Figure f = dressed(1.75f);
    m.bounds = {{-0.94f, -0.05f, -5}, {0.28f, 1.16f, 0.1f}};              // about the sleeve
    REQUIRE(r.draw(f));
    CHECK(r.at(199, 200, 1) < 0.7f);
    CHECK_EQ(r.at(320, 239, 1), 1.0f);                          // the belt is outside
    m = whole;
    m.line = 0;
    CHECK(!r.draw(f));
    m = whole;
    m.blended = true;
    CHECK(!r.draw(f));
    m = whole;
    m.bounds.center[0] = 50;                                    // beside the picture
    CHECK(!r.draw(f));
    m = whole;
    r.scene.characters = nullptr;
    CHECK(!r.draw(f));
    r.scene.characters = r.people;
    CHECK(r.draw(f));
}
