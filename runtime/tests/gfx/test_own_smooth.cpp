// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's smooth edges and upscaling (src/gfx/own/own_smooth.h), headless with the built-in upscaler. Made-up scenes are drawn
// at the picture's size and at half of it and compared with the same scene drawn four times as large and filtered: standing still, with
// things and people that move, with a moving camera and with fog. Then what must start the history anew, and that nothing of the old picture is
// left. Then the frame in two calls, with others' drawing in between. Validation must report nothing for the whole group.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <tuple>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "extras/framegen.h"
#include "extras/taau.h"
#include "extras/temporal.h"
#include "nvn_present_pass.h"
#include "nxrt/gfx.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"
#include "own/own_pipelines.h"
#include "own/own_renderer.h"
#include "own/own_sky.h"
#include "own/own_vk.h"
#include "own/shaders/spv/focus_soft.comp.inc"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_smooth)

using namespace nxrt;
using namespace nxrt::gfx;
using render_status::Backend;

namespace {
constexpr uint32_t kW = 128, kH = 96, kFine = 4;
constexpr uint64_t kBase = 0x5800000000ull;   // the made-up address of the test's geometry buffer
constexpr float kNear = 0.1f;

struct Vertex { float p[3]; float n[3]; uint8_t joint[4] = {0, 1}; float loose = 1, unused = 0, edge[4] = {0.4f, 0, 0, 0.5f}; };
struct Mesh {                                 // a unit square around 0 that faces the camera
    Vertex v[4] = {{{-0.5f, -0.5f, 0}, {0, 0, 1}}, {{0.5f, -0.5f, 0}, {0, 0, 1}}, {{-0.5f, 0.5f, 0}, {0, 0, 1}}, {{0.5f, 0.5f, 0}, {0, 0, 1}}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
};
Buffer g_mesh;
std::map<std::tuple<uint64_t, uint64_t, bool>, int> g_asked;   // how often for each piece of data
own::Range resolve(uint64_t address, uint64_t bytes, bool index) {
    ++g_asked[{address, bytes, index}];
    if (address < kBase || address - kBase + bytes > sizeof(Mesh)) return {};
    return {g_mesh.buffer, address - kBase, true};
}
own::Picture g_white;                         // every texture, for a test that has asked for one
own::Picture texture(uint64_t) { return g_white; }
own::Geometry square() {
    const auto attr = [](uint32_t offset) { return own::Attribute{kBase + offset, sizeof(Vertex) * 4 - offset, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT}; };
    own::Geometry g;
    g.index_address = kBase + offsetof(Mesh, list);
    g.index_count = 6;
    g.position = attr(offsetof(Vertex, p));
    g.normal = attr(offsetof(Vertex, n));
    return g;
}

using Pixels = std::vector<uint8_t>;
float half(uint16_t h) {                      // no infinities here
    const int e = h >> 10 & 31, m = h & 1023;
    const float v = e ? std::ldexp(static_cast<float>(m + 1024), e - 25) : std::ldexp(static_cast<float>(m), -24);
    return h & 0x8000 ? -v : v;
}
struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    nvn::be::PresentPass pass;
    own::Renderer own;
    VkExtent2D size;
    Image white;
    enum class Calls { One, Two, TwoBuffers } calls = Calls::One;   // Renderer::record, or scene and finish
    std::function<void(VkCommandBuffer, const own::Between&)> between;   // drawn in between

    bool make(uint32_t scale = 1) {
        size = {kW * scale, kH * scale};
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return false; }
        CHECK(dev->validation_enabled());
        RendererDesc rd;
        rd.headless_width = size.width;
        rd.headless_height = size.height;
        rend = Renderer::create(*dev, rd, &err);
        if (!rend || !pass.init(*dev, rend->format()) || !own.init(*dev)) return false;
        const Mesh m;
        if (dev->create_buffer(sizeof m, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_mesh, "smooth test mesh") != VK_SUCCESS)
            return false;
        std::memcpy(g_mesh.mapped, &m, sizeof m);
        dev->flush_buffer(g_mesh);
        return true;
    }
    // Without a texture a material is not looked at: this gives all of them a white one.
    bool textures(float alpha = 1) {
        ImageDesc d;
        d.width = d.height = 1;
        d.format = VK_FORMAT_R8G8B8A8_UNORM;
        d.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        d.name = "smooth test texture";
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        g_white.sampler = own::make_sampler(dev->device(), si);
        if (!g_white.sampler || dev->create_image(d, &white) != VK_SUCCESS) return false;
        g_white.view = white.view;
        g_white.stamp = 1;
        return dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, white.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const VkClearColorValue one = {{1, 1, 1, alpha}};
            const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cb, white.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &one, 1, &all);
            own::image_barrier(cb, white.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                               VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        });
    }
    ~Rig() {
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        own.shutdown();
        extras::Taau::shutdown();
        dev->destroy_buffer(g_mesh);
        g_mesh = {};
        dev->destroy_image(white);
        if (g_white.sampler) vkDestroySampler(dev->device(), g_white.sampler, nullptr);
        g_white = {};
        rend.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
    const own::Between* scene(VkCommandBuffer cb, uint32_t slot, const own::FrameScene& s, const own::Smoothing& how, VkExtent2D extent, bool top_first = true) {
        const own::Between* b = own.scene(cb, slot, s, extent, top_first, VK_NULL_HANDLE, resolve, g_white.view ? texture : nullptr, how);
        if (b && between) between(cb, *b);
        return b;
    }
    VkImageView draw(const FrameInfo& fi, const own::FrameScene& s, const own::Smoothing& how, VkExtent2D extent, bool top_first, const own::Output& out) {
        if (calls == Calls::One) return own.record(fi.cmd, fi.slot, s, extent, top_first, VK_NULL_HANDLE, resolve, g_white.view ? texture : nullptr, out, how);
        if (calls == Calls::Two) scene(fi.cmd, fi.slot, s, how, extent, top_first);
        else if (!dev->submit_once([&](VkCommandBuffer cb) { scene(cb, fi.slot, s, how, extent, top_first); })) return VK_NULL_HANDLE;
        return own.finish(fi.cmd, out);
    }
    // guides: rows of depth, motion x and y, as frame generation gets them.
    bool frame(const own::FrameScene& s, const own::Smoothing& how, Pixels* px = nullptr, VkExtent2D extent = {}, bool top_first = true, const own::Output& out = {},
               std::vector<std::array<float, 3>>* guides = nullptr) {
        if (!extent.width) extent = size;
        FrameInfo fi;
        if (!rend->begin_frame(&fi)) return false;
        uint32_t w = 0, h = 0;
        if (px) rend->capture_next_frame(px, &w, &h);
        const VkImageView v = draw(fi, s, how, extent, top_first, out);
        Buffer back;
        const own::Guides* g = v && guides ? own.guides() : nullptr;
        const size_t n = g ? size_t{g->size.width} * g->size.height : 0;
        if (g && dev->create_buffer(n * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &back, "smooth test guides") == VK_SUCCESS) {
            VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
            VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.memoryBarrierCount = 1;
            di.pMemoryBarriers = &b;
            vkCmdPipelineBarrier2(fi.cmd, &di);
            VkBufferImageCopy c = {};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {g->size.width, g->size.height, 1};
            vkCmdCopyImageToBuffer(fi.cmd, g->depth, VK_IMAGE_LAYOUT_GENERAL, back.buffer, 1, &c);
            c.bufferOffset = n * 4;
            vkCmdCopyImageToBuffer(fi.cmd, g->motion, VK_IMAGE_LAYOUT_GENERAL, back.buffer, 1, &c);
        }
        if (v) pass.record(fi.cmd, fi.view, fi.extent, v, extent, nullptr, false);
        rend->end_frame();
        if (guides) guides->clear();
        if (back) {
            dev->wait_idle();
            dev->invalidate_buffer(back);
            const auto* depth = static_cast<const float*>(back.mapped);
            const auto* motion = reinterpret_cast<const uint16_t*>(depth + n);
            for (size_t i = 0; i < n; ++i) guides->push_back({depth[i], half(motion[2 * i]), half(motion[2 * i + 1])});
            dev->destroy_buffer(back);
        }
        return v && (!px || (w == size.width && h == size.height));
    }
};

own::Smoothing taau(uint32_t part = 1) { return {Backend::Taau, {kW / part, kH / part}}; }

struct Thing {
    float x, y, z, w, h, angle;
    uint32_t material;
    float dx = 0, dy = 0;                     // it moves so much each frame
    int from = 0;                             // the frame it appears in. Then it is an object of its own
};
struct View { float x = 0, y = 0; };          // the camera looks along -z

// Plays the game's part: the scene of each frame, with a jitter of its own in the camera and the last frame's camera.
struct Game {
    std::vector<Thing> things;
    float pan[2] = {};                        // the camera's way each frame
    float turn = 0;                           // where it looks: so far to the side
    float zoom = 1;
    float shift[2] = {};                      // of the lens, in halves of the picture
    bool people = false, clear = false, first = false;   // the things that move are characters, see-through ones, in the depth
    bool outlined = false, stiff = false;     // characters with an outline, a tenth of their size wide. Stiff: just the shape again with its own copy of the matrix
    bool one_id = false;                      // the outline has its part's name and bones, and widths of its own that also set it back by half a metre
    float above = 0;                          // seen from above: all outlines are set back a little, those without widths of their own too
    float line = 1;                           // the width of its material's
    bool water = false;                       // the things that move are water
    own::Material hangs;                      // all things hang in a wind of `strength`, if its sway says so
    float strength = 1, tempo = 0;            // and the clock goes on by so much each frame
    int pushed = 0;                           // somebody pushes them from the left, less with each frame and no more from this one on
    bool group = false;                       // or one group of props
    enum Names { None, Own, Shared } names = Own;   // of what moves
    bool jitters = true;
    float away[3] = {};                       // all of it, the camera too, lies so far from the middle of the world
    std::shared_ptr<const own::Effects> effects;
    float last[16] = {};
    bool any = false;

    own::FrameScene at(int frame, bool cut = false) {
        auto s = std::make_shared<own::Scene>();
        auto who = std::make_shared<own::Characters>();
        const float t = static_cast<float>(frame), f = 2.0f * zoom, aspect = static_cast<float>(kW) / kH;
        who->acted_share = above;
        s->width = kW;
        s->height = kH;
        if (jitters) {
            s->jitter[0] = (0.3f - 0.17f * static_cast<float>(frame % 4)) * 2 / kW;
            s->jitter[1] = (0.2f - 0.21f * static_cast<float>(frame % 3)) * 2 / kH;
        }
        float m[16] = {f / aspect, 0, -s->jitter[0], -f / aspect * pan[0] * t, 0, f, -s->jitter[1], -f * pan[1] * t, 0, 0, 0, kNear, 0, 0, -1, 0};
        m[2] -= shift[0];
        m[6] -= shift[1];
        for (float* row = m; row < m + 16; row += 4) {
            const float x = row[0], z = row[2];
            row[0] = std::cos(turn) * x - std::sin(turn) * z;
            row[2] = std::sin(turn) * x + std::cos(turn) * z;
            row[3] -= row[0] * away[0] + row[1] * away[1] + row[2] * away[2];
        }
        std::memcpy(s->view_projection, m, sizeof m);
        s->cut = cut;
        s->time = tempo * t;
        s->wind[0] = 1;
        s->wind[3] = strength;
        if (frame < pushed) {
            s->pushes.count = 1;
            s->pushes.points[0] = {-1.1f, -1.4f, -3, 2};
            s->pushes.adds = 0.5f * static_cast<float>(pushed - frame);
        }
        s->pushes.corner[0] = s->pushes.corner[1] = -12.8f;
        s->pushes.fades = 1;                  // nothing is left of the last frame's
        s->pushes.grass = s->pushes.leaves = 2;
        s->has_previous = any;
        std::memcpy(s->previous_view_projection, last, sizeof last);
        std::memcpy(last, m, sizeof m);
        any = true;
        for (const Thing& i : things) {
            const float c = std::cos(i.angle), n = std::sin(i.angle);
            const float world[12] = {c * i.w, -n * i.h, 0, i.x + i.dx * t + away[0], n * i.w, c * i.h, 0, i.y + i.dy * t + away[1], 0, 0, 1, i.z + away[2]};
            const bool moves = i.dx != 0 || i.dy != 0;
            const auto number = static_cast<uint32_t>(&i - things.data()) + 1;
            if (frame < i.from) continue;
            if (moves && people) {
                own::CharacterMesh mesh;
                mesh.skin.geometry = square();
                mesh.skin.joints = {kBase + offsetof(Vertex, joint), sizeof(Vertex) * 4 - offsetof(Vertex, joint), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UINT};
                mesh.pose = {static_cast<uint32_t>(who->bones.size()), 1, 1, i.material};
                mesh.blended = clear;
                mesh.depth_first = first;
                mesh.id = names == None ? 0 : names == Own ? number : 1;
                if (line != 1) {
                    who->colors.resize(1);
                    who->colors[0].outline_width = line;
                    mesh.material_index = 0;
                }
                own::Bone b;
                static_assert(sizeof b == sizeof world);
                std::memcpy(&b, world, sizeof b);
                who->bones.push_back(b);
                who->meshes.push_back(mesh);
                if (stiff) {
                    mesh.outline = true;
                    mesh.pose.first = static_cast<uint32_t>(who->bones.size());
                    who->bones.push_back(b);
                    who->meshes.push_back(mesh);
                } else if (outlined) {        // the inside of the hull behind them: seen from its back
                    mesh.outline = true;
                    if (one_id) {             // its joint is the second of the two
                        who->meshes.back().pose.count = mesh.pose.count = 2;
                        ++mesh.skin.joints.address;
                        --mesh.skin.joints.bytes;
                        if (above == 0) mesh.skin.edge = {kBase + offsetof(Vertex, edge), sizeof(Vertex) * 4 - offsetof(Vertex, edge), sizeof(Vertex), VK_FORMAT_R32G32B32A32_SFLOAT};
                    } else {
                        mesh.pose.first = static_cast<uint32_t>(who->bones.size());
                        mesh.id += 1000;
                    }
                    for (int row = 0; row < 3; ++row) {
                        b.row[row][0] *= -1.2f;
                        b.row[row][1] *= 1.2f;
                        b.row[row][2] *= -1;
                    }
                    who->bones.push_back(b);
                    who->meshes.push_back(mesh);
                }
                continue;
            }
            own::Instance o;
            std::memcpy(o.world, world, sizeof world);
            o.material = i.material;
            o.object = i.from ? 5 + number : 5;
            o.mover = names == None ? 0 : names == Own || !moves ? number : 1000;
            if (hangs.sway != own::Sway::None || (water && moves)) {
                o.material_index = static_cast<uint32_t>(s->materials.size());
                s->materials.push_back(hangs);
                s->materials.back().id = i.material;
            }
            if (water && moves) {
                own::ClearLook look;
                look.material = o.material_index;
                s->clear_looks.push_back(look);
                s->clear_draws.push_back({square(), static_cast<uint32_t>(s->instances.size()), 1});
                s->instances.push_back(o);
                continue;
            }
            if (group && moves && !s->draws.empty() && s->instances[s->draws.back().first_instance].mover == 1) ++s->draws.back().instance_count;
            else s->draws.push_back({square(), static_cast<uint32_t>(s->instances.size()), 1});
            if (hangs.sway != own::Sway::None) {
                own::Attribute& loose = s->draws.back().geometry.uv2;
                loose = {kBase + offsetof(Vertex, loose), sizeof(Vertex) * 4 - offsetof(Vertex, loose), sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
            }
            s->instances.push_back(o);
        }
        return {std::move(s), people ? std::move(who) : nullptr, nullptr, effects};
    }
};

// A wall of slanted tiles, some way off, and slanted bars in front of it.
Game street() {
    Game g;
    for (int y = -3; y <= 3; ++y)
        for (int x = -4; x <= 4; ++x)
            g.things.push_back({static_cast<float>(x) * 2.3f, static_cast<float>(y) * 2.1f, -10, 1.6f, 1.5f, 0.2f, static_cast<uint32_t>(3 + (x + 4) * 7 + (y + 3) * 11)});
    for (int i = 0; i < 4; ++i) g.things.push_back({static_cast<float>(i) * 0.5f - 0.75f, 0, -5, 0.14f, 2.4f, 0.12f, static_cast<uint32_t>(200 + i * 13)});
    return g;
}

// One pixel of the picture at the wall's distance.
constexpr float kPixel = 2 * 10 / (1.5f * kW);
// The wall alone, moving by itself. After 24 frames it is where it is in street(). The last thing stands still out of sight: nothing is drawn
// for a scene without a world.
Game wall(float dx = 0, float dy = 0) {
    Game g = street();
    g.things.resize(g.things.size() - 4);
    for (Thing& t : g.things) {
        t.dx = dx;
        t.dy = dy;
        t.x -= dx * 24;
        t.y -= dy * 24;
    }
    g.things.push_back({0, 100, -10, 1, 1, 0, 1});
    return g;
}

double light(uint8_t v) { const double c = v / 255.0; return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
double code(double v) { return 255.0 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055); }

// What the built-in upscaler nears: the scene drawn kFine times as large without smoothing, then per pixel a Gaussian of half a pixel, on colours
// that are tone-mapped around the mean brightness (extras/taau.h). It does so where no lamp stands before black.
bool fine_picture(const own::FrameScene& s, Pixels& small) {
    Rig r;
    if (!r.make(kFine)) return false;
    constexpr int kReach = 6, kTaps = kFine + 2 * kReach, kWide = kW * kFine, kHigh = kH * kFine;
    double weight[kTaps], sum = 0;
    for (int i = 0; i < kTaps; ++i) {
        const double d = (i - kReach + 0.5) / kFine - 0.5;
        sum += weight[i] = std::exp(-2 * d * d);
    }
    Pixels big;
    small.assign(size_t{kW} * kH * 4, 255);
    if (!r.frame(s, {}, &big)) return false;
    std::vector<std::array<double, 3>> in(size_t{kWide} * kHigh), rows(size_t{kW} * kHigh);
    double mean = 0;
    for (size_t i = 0; i < in.size(); ++i)
        for (size_t c = 0; c < 3; ++c) mean += in[i][c] = light(big[i * 4 + c]);
    mean /= static_cast<double>(in.size() * 3);
    for (auto& p : in) {
        const double k = mean + std::max({p[0], p[1], p[2]});
        for (double& c : p) c /= k;
    }
    for (int y = 0; y < kHigh; ++y)
        for (int x = 0; x < static_cast<int>(kW); ++x)
            for (int i = 0; i < kTaps; ++i)
                for (size_t c = 0; c < 3; ++c)
                    rows[size_t(y) * kW + x][c] += weight[i] / sum * in[size_t(y) * kWide + std::clamp(x * static_cast<int>(kFine) + i - kReach, 0, kWide - 1)][c];
    for (int y = 0; y < static_cast<int>(kH); ++y)
        for (size_t x = 0; x < kW; ++x) {
            std::array<double, 3> p = {};
            for (int i = 0; i < kTaps; ++i)
                for (size_t c = 0; c < 3; ++c) p[c] += weight[i] / sum * rows[size_t(std::clamp(y * static_cast<int>(kFine) + i - kReach, 0, kHigh - 1)) * kW + x][c];
            const double left = std::max(1 - std::max({p[0], p[1], p[2]}), 1e-6);
            for (size_t c = 0; c < 3; ++c) small[(size_t(y) * kW + x) * 4 + c] = static_cast<uint8_t>(std::lround(std::min(255.0, code(mean * p[c] / left))));
        }
    return true;
}

struct Difference { double mean = 0; int most = 0; };
Difference difference(const Pixels& a, const Pixels& b) {
    Difference d;
    if (a.size() != b.size() || a.empty()) return {255, 255};
    size_t n = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        if (i % 4 == 3) continue;
        const int v = std::abs(a[i] - b[i]);
        d.mean += v;
        d.most = std::max(d.most, v);
        ++n;
    }
    d.mean /= static_cast<double>(std::max<size_t>(n, 1));
    return d;
}

// Plays `frames` frames and compares the last picture with the fine one of the same moment. alone is the same frame without a history, at the same size to draw at.
struct Result { Difference smooth, alone; own::Stats stats; bool ok = false; Pixels picture, fine; };
Result play(Game game, const own::Smoothing& how, int frames, bool top_first = true) {
    Result out;
    Game last = game;
    if (!fine_picture(last.at(frames - 1), out.fine)) return out;
    if (!top_first)                           // the present pass shows row 0 on top: the picture is then upside down
        for (size_t y = 0; y < kH / 2; ++y) std::swap_ranges(&out.fine[y * kW * 4], &out.fine[y * kW * 4] + kW * 4, &out.fine[(kH - 1 - y) * kW * 4]);
    Rig r;
    if (!r.make()) return out;
    for (int i = 0; i < frames; ++i)
        if (!r.frame(game.at(i), how, i == frames - 1 ? &out.picture : nullptr, {}, top_first)) return out;
    out.stats = r.own.stats();
    Pixels alone;
    if (!r.frame(game.at(frames - 1, true), how, &alone, {}, top_first)) return out;
    out.smooth = difference(out.picture, out.fine);
    out.alone = difference(alone, out.fine);
    out.ok = true;
    return out;
}
void tell(const char* what, const Result& r) {
    std::printf("      %s: off by %.3f (most %d), without a history %.3f (%d)\n", what, r.smooth.mean, r.smooth.most, r.alone.mean, r.alone.most);
}
}  // namespace

// The scene's colours change with the display mode: old ones must not mix with the new.
NXTEST(another_display_mode) {
    Rig r;
    REQUIRE(r.make());
    Game g = street();
    int i = 0;
    const auto run = [&](bool wide, bool p3) {
        auto effects = std::make_shared<own::Effects>();
        effects->tone.wide = wide;
        effects->tone.p3 = p3;
        g.effects = effects;
        for (int k = 0; k < 2; ++k) {
            if (!r.frame(g.at(i++), taau(2))) return false;
            if (!k) CHECK(i == 1 || r.own.stats().restart == own::Restart::Colors);
            else CHECK(!r.own.stats().fresh);
        }
        return true;
    };
    for (const auto& [wide, p3] : {std::pair{true, false}, {false, false}, {true, true}, {true, false}}) REQUIRE(run(wide, p3));
}

// What is behind the focus gets soft after the smoothing, and stands as still as without it.
NXTEST(focus_stands_still) {
    for (const uint32_t part : {1u, 2u}) {
        Game g = street();
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        const std::shared_ptr<const own::Effects> plain = effects;
        effects = std::make_shared<own::Effects>(*effects);
        effects->lens = {0.4f, 5};                // the bars are sharp, the wall is not
        Pixels before, now, at_98[2];
        // The most from one frame to the next, without and with it: of all points together, of one, how many change by more than 3 steps, and those changes'
        // squares together. A blur gives a point's change to several, so there can be more of them, but their squares never get more by that.
        double restless[2] = {}, squares[2] = {};
        int most[2] = {}, many[2] = {};
        for (const bool on : {false, true}) {
            Rig one;
            REQUIRE(one.make());
            for (int i = 0; i < 100; ++i) {
                g.effects = !on || i < 20 || i == 99 ? plain : effects;
                REQUIRE(one.frame(g.at(i), taau(part), i >= 85 ? &now : nullptr));
                CHECK(!i || !one.own.stats().fresh);    // turning it on and off costs the smoothing nothing
                if (i > 85 && i < 99) {
                    const Difference d = difference(before, now);
                    restless[on] = std::max(restless[on], d.mean);
                    most[on] = std::max(most[on], d.most);
                    int n = 0;
                    double all = 0;
                    for (size_t k = 0; k < now.size(); k += 4) {
                        const int by = std::max({std::abs(now[k] - before[k]), std::abs(now[k + 1] - before[k + 1]), std::abs(now[k + 2] - before[k + 2])});
                        if (by > 3) ++n, all += by * by;
                    }
                    many[on] = std::max(many[on], n);
                    squares[on] = std::max(squares[on], all);
                }
                if (i == 98) at_98[on] = now;
                before = now;
            }
        }
        const Difference d = difference(at_98[0], at_98[1]);   // the same frame without it
        std::printf("      the focus changes the picture by %.2f; from frame to frame %.3f (most %d, %d points, squares %.0f), without it %.3f (%d, %d, %.0f)\n", d.mean, restless[1], most[1],
                    many[1], squares[1], restless[0], most[0], many[0], squares[0]);
        CHECK(most[1] <= most[0] && squares[1] <= squares[0]);
        CHECK(restless[1] <= restless[0]);        // where the softness is not steadied, this grows
        CHECK(d.mean > 0.5);
        // A moving camera, and a cut.
        Rig r;
        REQUIRE(r.make());
        g.pan[0] = kPixel * 3;
        for (int i = 0; i < 12; ++i) {
            g.effects = effects;
            REQUIRE(r.frame(g.at(i, i == 6), taau(part)));
        }
    }
}

// Effects that come after the upscaler and the focus blur stay sharp and do not tremble with the scene's jitter.
NXTEST(late_effects) {
    for (const uint32_t part : {1u, 2u})
        for (const bool top_first : {true, false}) {
            auto effects = std::make_shared<own::Effects>();
            effects->exposure.automatic = false;
            effects->bloom.strength = 0;
            effects->tone.wide = false;           // red stays red
            effects->lens = {0.4f, 1};            // all of the scene is out of focus
            const std::shared_ptr<const own::Effects> without = effects;
            auto p = std::make_shared<own::Particles>();
            p->kinds.push_back(std::make_shared<own::ParticleKind>());
            own::ParticleEmitter& e = p->emitters.emplace_back();
            e.pass = own::ParticlePass::Late;
            e.count = 1;
            e.time = 1;
            const float red[4] = {1, 0, 0, 1};
            std::copy_n(red, 4, e.color[0]);
            p->particles.push_back({{0, 0, -0.5f}, 1000, {0, 0, 0}, 0, {1.0f / 3, 0.25f, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});   // half as wide and high as the picture
            effects = std::make_shared<own::Effects>(*effects);
            effects->particles = p;
            const auto last = [&](const std::shared_ptr<const own::Effects>& with, std::vector<Pixels>& out) {
                Rig r;
                if (!r.make()) return false;
                Game g = street();
                g.effects = with;
                for (int i = 0; i < 36; ++i) {
                    Pixels px;
                    if (!r.frame(g.at(i), taau(part), i >= 28 ? &px : nullptr, {}, top_first)) return false;
                    if (i >= 28) out.push_back(std::move(px));
                }
                return true;
            };
            std::vector<Pixels> with, plain;
            REQUIRE(last(effects, with) && last(without, plain));
            const auto red_at = [](const Pixels& px, uint32_t x, uint32_t y) { return int(px[(size_t{y} * kW + x) * 4]); };
            const auto moves = [&](const std::vector<Pixels>& of) {   // along the left edge of the square
                int most = 0;
                for (size_t i = 1; i < of.size(); ++i)
                    for (uint32_t y = 30; y < 66; ++y)
                        for (uint32_t x = 30; x < 34; ++x) most = std::max(most, std::abs(red_at(of[i], x, y) - red_at(of[i - 1], x, y)));
                return most;
            };
            std::printf("      a late square's edge moves by %d of 255, the scene there by %d\n", moves(with), moves(plain));
            CHECK(moves(with) <= moves(plain) + 10);
            CHECK(std::abs(red_at(with.back(), 35, 48) - red_at(with.back(), 64, 48)) <= 3);
            CHECK(std::abs(red_at(with.back(), 28, 48) - red_at(plain.back(), 28, 48)) <= 3);
            CHECK(std::abs(red_at(with.back(), 64, 27) - red_at(with.back(), 64, 48)) <= 3);
        }
}

// While time is turned back the late effects lose their colours with the world, and where there are none the picture is as without them.
NXTEST(late_effects_turned_back) {
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    effects->bloom.strength = 0;
    effects->tone.wide = false;
    effects->time_back.dark = {0.3f, 0.1f, 0.2f};
    effects->time_back.bright = {0.3f, 0.2f, 0.4f};
    for (const float progress : {1 / 1.8f, 1.0f}) {   // the first wave is through, and both
        effects->time_back.progress = progress;
        const std::shared_ptr<const own::Effects> without = std::make_shared<own::Effects>(*effects);
        auto p = std::make_shared<own::Particles>();
        p->kinds.push_back(std::make_shared<own::ParticleKind>());
        own::ParticleEmitter& e = p->emitters.emplace_back();
        e.pass = own::ParticlePass::Late;
        e.count = 1;
        e.time = 1;
        const float red[4] = {1, 0, 0, 1};
        std::copy_n(red, 4, e.color[0]);
        p->particles.push_back({{0, 0, -0.5f}, 1000, {0, 0, 0}, 0, {1.0f / 3, 0.25f, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});   // half as wide and high as the picture
        auto more = std::make_shared<own::Effects>(*effects);
        more->particles = p;
        auto usual = std::make_shared<own::Effects>(*more);
        usual->time_back.progress = 0;
        const auto last = [&](const std::shared_ptr<const own::Effects>& with, Pixels& px) {
            Rig r;
            if (!r.make()) return false;
            Game g = street();
            g.effects = with;
            for (int i = 0; i < 12; ++i)
                if (!r.frame(g.at(i), taau(2), i == 11 ? &px : nullptr)) return false;
            return true;
        };
        Pixels with, plain, red_as_ever;
        REQUIRE(last(more, with) && last(without, plain) && last(usual, red_as_ever));
        const auto at = [](const Pixels& px, uint32_t x, uint32_t y) { return &px[(size_t{y} * kW + x) * 4]; };
        const uint8_t *in = at(with, 48, 48), *was = at(red_as_ever, 48, 48);
        std::printf("      at %.2f a red square is %d %d %d, else %d %d %d\n", progress, in[0], in[1], in[2], was[0], was[1], was[2]);
        CHECK(was[0] > was[1] + 60 && was[0] > was[2] + 60);
        if (progress < 1) CHECK(in[2] > 60);                                          // the violet of the wash
        else CHECK(std::abs(in[0] - in[1]) <= 6 && std::abs(in[0] - in[2]) <= 6);     // grey, for a white tint
        int most = 0;
        for (uint32_t y = 0; y < 20; ++y)
            for (uint32_t x = 0; x < kW; ++x)
                for (int i = 0; i < 3; ++i) most = std::max(most, std::abs(at(with, x, y)[i] - at(plain, x, y)[i]));
        CHECK(most <= 1);
    }
}

// Trails come before the upscaler, and without one as well: they are there while something moves, not on a still picture and not across a cut.
Game swaying(own::Sway sway);
NXTEST(trails) {
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    const std::shared_ptr<const own::Effects> plain = effects;
    effects = std::make_shared<own::Effects>(*effects);
    effects->shutter.open = 1.0f / 60;
    enum Kind { Still, Camera, People, Things, Wind, Cut };   // of the solid world only the camera's way is seen, as in the game
    for (const own::Smoothing& how : {taau(1), taau(2), own::Smoothing{}})
        for (const Kind kind : {Still, Camera, People, Things, Wind, Cut}) {
            const auto last = [&](const std::shared_ptr<const own::Effects>& with) {
                Pixels px;
                Rig r;
                if (!r.make()) return px;
                Game g = kind == Wind ? swaying(own::Sway::Cloth) : street();
                if (kind == Wind) g.tempo *= 4;
                g.people = kind == People;
                if (kind == Camera || kind == Cut) g.pan[0] = kPixel * 6;
                if (kind == Things || kind == People)
                    for (Thing& t : g.things) t.dx = t.z == -5 ? kPixel * 3 : 0;   // the bars in front
                g.effects = with;
                for (int i = 0; i < 5; ++i)
                    if (!r.frame(g.at(i, kind == Cut && i == 4), how, i == 4 ? &px : nullptr)) return Pixels{};
                if (how.upscaler != Backend::Unknown) CHECK_EQ(r.own.stats().fresh, kind == Cut);
                if (how.upscaler != Backend::Unknown) CHECK(kind != Things || r.own.stats().movers == 4);        // the upscaler still knows them
                if (how.upscaler != Backend::Unknown) CHECK(kind != Wind || r.own.stats().swaying > 0);
                return px;
            };
            const Pixels without = last(plain), with = last(effects);
            REQUIRE(!with.empty() && with.size() == without.size());
            const Difference d = difference(without, with);
            std::printf("      trails change the picture by %.2f\n", d.mean);
            CHECK(kind == Camera || kind == People ? d.mean > 0.2 : d.most == 0);
        }
}

// The limits of a trail are ways in a frame, whatever time that took: a slow turn leaves none at a high frame rate.
NXTEST(trails_go_by_the_frame) {
    const auto last = [](float way, float frame, float open) {                // way: of the wall in a frame, as a share of the picture
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->shutter.frame = frame;
        effects->shutter.open = open;
        Pixels px;
        Rig r;
        if (!r.make()) return px;
        Game g = wall();
        g.pan[0] = kPixel * kW * way;
        g.effects = effects;
        for (int i = 0; i < 5; ++i)
            if (!r.frame(g.at(i), taau(1), i == 4 ? &px : nullptr)) return Pixels{};
        return px;
    };
    const auto apart = [](const Pixels& a, const Pixels& b) { return difference(a, b).most; };   // 255: there is no picture
    // Below the limit of 0.0021 and above it, and with a shutter that is open for so long that a trail would be seen: six frames.
    CHECK_EQ(apart(last(0.0015f, 1.0f / 120, 0.05f), last(0.0015f, 1.0f / 120, 0)), 0);
    CHECK(apart(last(0.003f, 1.0f / 120, 0.05f), last(0.003f, 1.0f / 120, 0)) > 2);
    // The same share of a frame, the same way in it: the same picture, also beyond the upper limit of 0.106.
    for (const float way : {0.0015f, 0.003f, 0.05f, 0.15f}) CHECK_EQ(apart(last(way, 1.0f / 120, 1.0f / 240), last(way, 1.0f / 60, 1.0f / 120)), 0);
}

// Time is turned back and the world has lost its colours: people keep theirs, also when nothing else asks who is a person, with neither dark corners
// nor contact shadows.
NXTEST(people_while_time_is_turned_back) {
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    effects->bloom.strength = 0;
    const std::shared_ptr<const own::Effects> plain = effects;
    effects = std::make_shared<own::Effects>(*effects);
    effects->time_back.progress = 1;
    effects->time_back.tint = {0.5f, 0.5f, 0.5f};   // half as bright as well: these people are nearly grey, without their colours alone they would look the same
    const auto last = [&](const std::shared_ptr<const own::Effects>& with, bool there) {
        Pixels px;
        Rig r;
        if (!r.make()) return px;
        Game g = street();
        g.people = true;
        for (Thing& t : g.things) t.dx = t.z == -5 ? 1e-6f : 0;   // the bars in front are people
        if (!there) g.things.resize(g.things.size() - 4);
        g.effects = with;
        for (int i = 0; i < 4; ++i)
            if (!r.frame(g.at(i), {}, i == 3 ? &px : nullptr)) return Pixels{};
        return px;
    };
    const Pixels wall = last(plain, false), before = last(plain, true), after = last(effects, true);
    REQUIRE(!wall.empty() && wall.size() == before.size() && wall.size() == after.size());
    const auto colorful = [](const uint8_t* c) { return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]}); };
    int people = 0, bright = 0, kept = 0, colored = 0, still = 0;   // points of people, those bright enough to show a loss; of the world: with a colour, and with one afterwards
    for (size_t i = 0; i < wall.size(); i += 4) {
        const bool person = std::memcmp(&wall[i], &before[i], 3) != 0;
        const int off = std::max({std::abs(after[i] - before[i]), std::abs(after[i + 1] - before[i + 1]), std::abs(after[i + 2] - before[i + 2])});
        people += person;
        bright += person && std::max({before[i], before[i + 1], before[i + 2]}) > 40;
        kept += person && off <= 2;
        colored += !person && colorful(&before[i]) > 20;
        still += !person && colorful(&before[i]) > 20 && colorful(&after[i]) > 10;
    }
    std::printf("      %d points of people, %d of them bright, %d keep their colour; the world: %d of %d colourful points still are\n", people, bright, kept, still, colored);
    CHECK(people > 200 && bright > 200 && colored > 1000);
    CHECK_EQ(kept, people);
    CHECK_EQ(still, 0);
}

// The steps after the scene hand on two pictures of each size, however many of them run, and all of it is given back when they stop: also the shutter's,
// whose step is not even asked while nothing moves.
NXTEST(steps_share_their_pictures) {
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    effects->bloom.strength = 0;
    const std::shared_ptr<const own::Effects> plain = effects;
    effects = std::make_shared<own::Effects>(*effects);
    effects->lens = {0.4f, 5};
    effects->shutter.open = 1.0f / 60;
    effects->streaks = {10, 10};
    effects->soften.radius = 1440.0f / kH;
    effects->time_back.progress = 0.5f;
    for (const uint32_t part : {1u, 2u}) {
        Rig r;
        REQUIRE(r.make());
        Game g = street();
        int i = 0;
        const auto run = [&](const std::shared_ptr<const own::Effects>& e, int n, float pan) {
            g.effects = e;
            g.pan[0] = pan;
            for (int k = 0; k < n; ++k) CHECK(r.frame(g.at(i++), taau(part)));
            return r.dev->memory_stats();
        };
        run(plain, 6, kPixel * 4);
        const auto before = run(plain, 6, 0), all = run(effects, 6, kPixel * 4);
        std::printf("      part %u: %llu images and buffers more with all of them\n", part, static_cast<unsigned long long>(all.allocations - before.allocations));
        // Time back asks the solid pass for the people mask. Its two images ("own normals and material"
        // and "own light shares") stay for 600 unused frames, longer than the blur targets.
        constexpr uint64_t people = 2;
        constexpr uint64_t squares = 2;       // the focus blur marks the soft squares and lists them
        CHECK_EQ(all.allocations - before.allocations, people + squares + (part == 1 ? 7ull : 9ull));
        constexpr int short_wait = static_cast<int>(own::Targets::kFreeAfter + own::kSlots + 2);
        const auto masks = run(plain, short_wait, 0);
        CHECK_EQ(masks.allocations, before.allocations + people);
        const auto after = run(plain, 600 + static_cast<int>(own::kSlots) + 2 - short_wait, 0);
        CHECK_EQ(after.allocations, before.allocations);
        CHECK_EQ(after.bytes, before.bytes);
        const auto again = run(effects, 6, kPixel * 4);
        CHECK_EQ(again.allocations, all.allocations);
    }
}

// Only what an upscaler made gets sharpened.
NXTEST(sharpened_after_the_upscaler) {
    const auto last = [](const own::Smoothing& how, float sharpness) {
        Pixels px;
        Rig r;
        if (!r.make()) return px;
        Game g = street();
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->sharpness = sharpness;
        g.effects = effects;
        for (int i = 0; i < 12; ++i)
            if (!r.frame(g.at(i), how, i == 11 ? &px : nullptr)) return Pixels{};
        return px;
    };
    for (const own::Smoothing& how : {taau(2), taau(1), own::Smoothing{}}) {
        const Pixels plain = last(how, 0), sharp = last(how, 1);
        REQUIRE(!plain.empty() && plain.size() == sharp.size());
        const Difference d = difference(plain, sharp);
        std::printf("      sharpening changes the picture by %.2f\n", d.mean);
        CHECK(how.upscaler == Backend::Unknown ? d.most == 0 : d.mean > 0.1);
    }
}

NXTEST(jitter_is_ours) {
    // Without smoothing the game's jitter does not reach the picture, and nothing asks for motion.
    Rig r;
    REQUIRE(r.make());
    Game moved = street(), still = street();
    still.jitters = false;
    Pixels a, b;
    for (int i = 0; i < 5; ++i) {
        REQUIRE(r.frame(still.at(i), {}, &a));
        REQUIRE(r.frame(moved.at(i), {}, &b));
        CHECK(difference(a, b).most <= 1);
        CHECK(!r.own.stats().smoothed);
    }
    // Ours stays inside a pixel and has its middle there.
    for (const uint32_t part : {1u, 2u, 3u}) {
        float sum[2] = {}, most = 0;
        const int n = 8 * static_cast<int>(part * part);
        for (int i = 0; i < n; ++i) {
            float px[2];
            own::Smooth::jitter(static_cast<uint64_t>(i), {kW / part, kH / part}, {kW, kH}, px);
            for (int k = 0; k < 2; ++k) {
                sum[k] += px[k];
                most = std::max(most, std::abs(px[k]));
            }
        }
        CHECK(most <= 0.5f);
        CHECK(std::abs(sum[0] / static_cast<float>(n)) < 0.1f && std::abs(sum[1] / static_cast<float>(n)) < 0.1f);
    }
}

NXTEST(still_picture) {
    for (const uint32_t part : {1u, 2u})
        for (const bool top_first : {true, false}) {
            const Result r = play(street(), taau(part), 80, top_first);
            REQUIRE(r.ok);
            tell(part == 1 ? "still, full size" : "still, half size", r);
            CHECK(r.stats.smoothed && !r.stats.fresh);
            CHECK_EQ(r.stats.movers, 0u);
            CHECK(r.smooth.mean < r.alone.mean * (part == 1 ? 0.5 : 0.6));
        }
    // It stands still.
    Rig r;
    REQUIRE(r.make());
    Game g = street();
    Pixels before, now;
    for (int i = 0; i < 80; ++i) {
        REQUIRE(r.frame(g.at(i), taau(2), i >= 70 ? &now : nullptr));
        if (i > 70) CHECK(difference(before, now).mean < 0.5);
        before = now;
    }
}

// Whole pixels a frame: the upscaler then reads its history without blurring it, so with the right motion the picture is about as good as a still one.
NXTEST(moving_camera) {
    for (const uint32_t part : {1u, 2u})
        for (const bool top_first : {true, false}) {
            Game g = wall();
            g.pan[0] = kPixel;
            g.pan[1] = -kPixel;
            const Result r = play(g, taau(part), 32, top_first);
            REQUIRE(r.ok);
            tell(part == 1 ? "camera, full size" : "camera, half size", r);
            CHECK(!r.stats.fresh);
            CHECK(r.smooth.mean < r.alone.mean * (part == 1 ? 0.5 : 0.6));
        }
}

// The same with a camera that stands still and tiles, or people, that all move.
NXTEST(things_that_move) {
    for (const bool people : {false, true})
        for (const uint32_t part : {1u, 2u}) {
            Game g = wall(-kPixel, kPixel);
            g.people = people;
            const Result with = play(g, taau(part), 32);
            g.names = Game::None;
            const Result without = play(g, taau(part), 32);
            // Several things of one name: none of them takes another one's place.
            g.names = Game::Shared;
            const Result shared = play(g, taau(part), 6);
            REQUIRE(with.ok && without.ok && shared.ok);
            tell(people ? "people, known" : "things, known", with);
            tell(people ? "people, unknown" : "things, unknown", without);
            CHECK_EQ(with.stats.movers, static_cast<uint32_t>(g.things.size() - 1));
            CHECK_EQ(without.stats.movers, 0u);
            CHECK(shared.stats.movers <= 1);
            CHECK(with.smooth.mean < with.alone.mean * (part == 1 ? 0.5 : 0.6));
            CHECK(without.smooth.mean > with.smooth.mean * 1.3);
        }
}

// The scene and the motion picture draw the same shapes, and each piece of their data is looked up once in a picture. In the next one it is looked up again.
NXTEST(looked_up_once) {
    for (const bool people : {false, true}) {
        Rig r;
        REQUIRE(r.make());
        Game g = wall(-kPixel, kPixel);
        g.people = people;
        for (int i = 0; i < 4; ++i) {
            g_asked.clear();
            REQUIRE(r.frame(g.at(i), taau()));
            CHECK(g_asked.size() >= 3);       // indices, places and normals
            for (const auto& [what, times] : g_asked) CHECK_EQ(times, 1);
        }
        CHECK(r.own.stats().movers > 0);
    }
}

// What others record between the scene and the end of our picture can change where a shape lies. The upscaler's motion of what is no person is drawn at the end
// when the motion blur has trails: it asks again, once.
NXTEST(looked_up_again_after_others) {
    auto effects = std::make_shared<own::Effects>();
    effects->shutter.open = 1.0f / 60;
    for (const auto calls : {Rig::Calls::Two, Rig::Calls::TwoBuffers}) {
        Rig r;
        REQUIRE(r.make());
        r.calls = calls;
        size_t before = 0;
        r.between = [&](VkCommandBuffer, const own::Between&) {
            before = g_asked.size();
            g_asked.clear();
        };
        Game g = wall(-kPixel, kPixel);
        g.effects = effects;
        for (int i = 0; i < 4; ++i) {
            g_asked.clear();
            REQUIRE(r.frame(g.at(i), taau()));
            CHECK(before >= 3);
            if (i) CHECK(!g_asked.empty());   // nothing has moved in the first
            for (const auto& [what, times] : g_asked) CHECK_EQ(times, 1);
        }
        CHECK(r.own.stats().movers > 0);
    }
}

namespace {
int g_calls = 0;
own::Range numbered(uint64_t address, uint64_t bytes, bool index) {   // each question has an answer of its own, and the one for address 7 fails
    ++g_calls;
    return {VK_NULL_HANDLE, address * 1000 + bytes * 2 + index, address != 7};
}
}  // namespace
NXTEST(lookups) {
    own::Lookups all;
    const own::Lookup find{numbered, &all};
    const auto right = [&] {
        for (uint64_t a = 100; a < 2100; ++a)   // more than there is room for at first
            for (const bool index : {false, true}) {
                const own::Range r = find(a, a % 5, index);
                if (!r.ok || r.offset != a * 1000 + a % 5 * 2 + index) return false;
            }
        return true;
    };
    for (int round = 0; round < 3; ++round) {
        all.begin();
        g_calls = 0;
        CHECK(right() && right());
        CHECK_EQ(g_calls, 4000);
    }
    g_calls = 0;
    CHECK(!find(7, 1, false).ok && !find(7, 1, false).ok);
    CHECK_EQ(g_calls, 2);                     // what failed is asked for again
    CHECK(find(100, 0, false).ok && find(100, 1, false).offset == 100002);   // as long as it was asked for
    CHECK_EQ(g_calls, 3);
}

// What frame generation gets: where every pixel of the wall was, one pixel to the side and one up or down, whatever moves it.
NXTEST(depth_and_motion) {
    enum Kind { Camera, Heat, Things, Props, Water, WaterAndHeat, WaterAndCursor, People, ClearPeople, Veils, VeilLines, Outlined, Followed, Stiff, Thin, SetBack, FromAbove };
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau(2);
    uint32_t without = 0;                         // drawn without the effect
    for (const Kind kind : {Camera, Heat, Things, Props, Water, WaterAndHeat, WaterAndCursor, People, ClearPeople, Veils, VeilLines, Outlined, Followed, Stiff, Thin, SetBack, FromAbove})
        for (const bool top_first : {true, false}) {
            const bool still = kind <= Heat || (kind >= Water && kind <= WaterAndCursor);
            // The camera goes along with those it follows, ten pixels a frame. They stay where they are in the picture, with outlines that are set back.
            const float way = kind == Followed ? 10 : 1, stays = kind == Followed ? 0.0f : 1.0f;
            Game g = still ? wall() : wall(-way * kPixel, way * kPixel);
            if (kind == Followed) {
                g.pan[0] = -way * kPixel;
                g.pan[1] = way * kPixel;
                for (Thing& t : g.things) t.x += 24 * t.dx, t.y += 24 * t.dy;
            }
            // People who stand still while the camera goes by, with outlines that are set back: only the lines are drawn.
            const bool lines_only = kind == SetBack;
            if (lines_only)
                for (Thing& t : std::span(g.things).first(g.things.size() - 1)) t.x += 24 * t.dx + 0.01f, t.y += 24 * t.dy, t.dx = 1e-12f, t.dy = 0;
            if (still || lines_only) {
                g.pan[0] = kPixel;
                g.pan[1] = -kPixel;
            }
            // A sheet of water before the wall goes its own way. It is not there for those who ask: they get what lies behind it.
            if (kind >= Water && still) g.things.push_back({0, 0, -8, 3, 3, 0, 2, kPixel, kPixel});
            // Nor is an effect, before the water or without it, that shows the picture behind it from another place and writes its depth, or a cursor that writes its own.
            const bool heat = kind == Heat || kind == WaterAndHeat, effect = heat || kind == WaterAndCursor;
            if (effect) {
                auto p = std::make_shared<own::Particles>();
                auto look = std::make_shared<own::ParticleKind>();
                look->writes_depth = true;
                if (heat) look->look.flags = own::ParticleLook::kBend;
                p->kinds.push_back(look);
                own::ParticleEmitter& e = p->emitters.emplace_back();
                if (kind == WaterAndCursor) e.pass = own::ParticlePass::Cursor;
                e.count = 1;
                e.time = 1;
                p->particles.push_back({{0, 0, -5}, 1000, {0, 0, 0}, 0, {2, 2, 2}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                auto effects = std::make_shared<own::Effects>();
                effects->particles = p;
                g.effects = effects;
            }
            g.group = kind == Props;
            g.water = kind >= Water && still;
            g.people = kind >= People;
            // See-through people that are in the depth have their motion, others that of what is behind them: of the sky here. The lines around those have their own.
            g.clear = kind >= ClearPeople && kind <= VeilLines;
            g.first = kind == ClearPeople;
            g.outlined = (kind >= VeilLines && kind <= Followed) || lines_only || kind == FromAbove;
            g.one_id = kind == Followed || lines_only;
            g.above = kind == FromAbove ? 1.0f : 0.0f;
            g.stiff = kind == Stiff || kind == Thin;
            g.line = kind == Followed || lines_only ? 2.0f : kind == Thin ? 0.0f : 1.0f;
            std::vector<std::array<float, 3>> px;
            how.guides = false;
            REQUIRE(r.frame(g.at(20, true), how, nullptr, {}, top_first, {}, &px));
            CHECK(px.empty() && !r.own.guides());
            how.guides = true;
            REQUIRE(r.frame(g.at(21), how, nullptr, {}, top_first, {}, &px));
            REQUIRE(px.size() == size_t{kW / 2} * (kH / 2) && r.own.guides());
            CHECK(!r.own.guides()->fresh);
            if (kind == Camera || kind == Water) without = r.own.stats().instances;
            if (effect) CHECK_EQ(r.own.stats().instances, without + 1);
            CHECK(r.own.stats().movers == (still || kind == Veils ? 0 : (g.things.size() - 1) * ((kind >= Outlined && kind <= Stiff) || kind == FromAbove ? 2 : 1)));
            float off = 0, sky = 0;
            size_t wall_pixels = 0, outline_pixels = 0;
            for (const auto& [depth, x, y] : px) {
                if (depth == 0) {
                    sky = std::max({sky, std::abs(x), std::abs(y)});
                    continue;
                }
                ++wall_pixels;
                // An outline lies along its normal, which points away from the camera here: by its width over the lens' 1.5, times the way there.
                if (g.outlined && depth < kNear / 10.005f) ++outline_pixels;
                else CHECK(std::abs(depth - kNear / 10) < 1e-6f);
                off = std::max({off, std::abs(x * kW - stays), std::abs(y * kH - (top_first ? stays : -stays))});
            }
            if (off >= 0.01f) std::printf("      kind %d: off by %.3f pixels\n", kind, off);
            if (kind == Veils) CHECK_EQ(wall_pixels, size_t{0});
            else CHECK(wall_pixels > px.size() / 4);
            CHECK((outline_pixels > px.size() / 20) == g.outlined);
            CHECK(off < 0.01f);                   // pixels of the picture
            CHECK(sky * kW < 0.01f);
            REQUIRE(r.frame(g.at(22, true), how, nullptr, {}, top_first, {}, &px));
            CHECK(r.own.guides() && r.own.guides()->fresh);
        }
}

// Of effects only some tell how they move: with their emitter, wherever something of them is seen. The others have the motion of what is behind them.
NXTEST(effects_that_tell_their_motion) {
    using Test = own::ParticleTest;
    enum Special { Nothing, Stays, Silent, Nameless, Again, Unseen, UnseenWhole, Water, Trails };
    enum Moves { Wall, Camera, Own };             // what the piece's pixels have
    struct Case { Moves moves; float z; Test test; Special special; };
    const Case plain[] = {
        {Own, -5, Test::NearerOrSame, Nothing}, {Own, -5, Test::Nearer, Nothing}, {Own, -5, Test::Always, Nothing}, {Wall, -5, Test::Farther, Nothing},
        {Wall, -12.5f, Test::NearerOrSame, Nothing}, {Wall, -12.5f, Test::Nearer, Nothing}, {Own, -12.5f, Test::Always, Nothing}, {Own, -12.5f, Test::Farther, Nothing},
        {Camera, -5, Test::NearerOrSame, Stays}, {Wall, -5, Test::NearerOrSame, Silent}, {Camera, -5, Test::NearerOrSame, Nameless},
        {Camera, -5, Test::NearerOrSame, Again}, {Wall, -5, Test::NearerOrSame, Unseen}, {Wall, -5, Test::NearerOrSame, UnseenWhole},
        {Own, -5, Test::NearerOrSame, Water}, {Wall, -9, Test::NearerOrSame, Water}, {Own, -9, Test::Always, Water},   // before a sheet of water, and under it
        {Own, -5, Test::NearerOrSame, Trails}, {Wall, -12.5f, Test::NearerOrSame, Trails},   // before a wall that moves by itself, while the motion blur has trails
    };
    const Case shown[] = {{Own, -5, Test::NearerOrSame, Nothing}}, empty[] = {{Wall, -5, Test::NearerOrSame, Nothing}};
    for (const float texture : {-1.0f, 1.0f, 0.0f}) {   // the alpha of its picture. Less than nothing: it has none
        Rig r;
        REQUIRE(r.make() && (texture < 0 || r.textures(texture)));
        own::Smoothing how = taau(2);
        how.guides = true;
        for (const Case& k : texture < 0 ? std::span<const Case>(plain) : texture > 0 ? std::span<const Case>(shown) : std::span<const Case>(empty))
            for (const int way_drawn : {0, 1, 2, 3}) {
                const bool top_first = way_drawn & 1, trails = k.special == Trails;
                r.calls = way_drawn & 2 ? Rig::Calls::Two : Rig::Calls::One;
                Game g = trails ? wall(-kPixel, kPixel) : wall();   // it goes by one pixel, what is half as far away by two if that is the camera's doing
                if (!trails) {
                    g.pan[0] = kPixel;
                    g.pan[1] = -kPixel;
                }
                const float x = 21 * g.pan[0], y = 21 * g.pan[1];   // where the camera is by then
                if (k.special == Water) {
                    g.things.push_back({x - 21 * kPixel, y - 21 * kPixel, -8, 3, 3, 0, 2, kPixel, kPixel});
                    g.water = true;
                }
                const float dx = k.special == Stays ? 0 : 3 * kPixel, dy = k.special == Stays ? 0 : -2 * kPixel;
                std::vector<std::array<float, 3>> px;
                for (const int n : {20, 21}) {
                    auto p = std::make_shared<own::Particles>();
                    auto look = std::make_shared<own::ParticleKind>();
                    look->look.more = k.special == Silent ? 0 : own::ParticleLook::kTellsMotion;
                    look->look.test = k.test;
                    if (k.special == UnseenWhole) look->look.blend = own::ParticleBlend::Whole;   // it gives its colour whatever its alpha is
                    if (texture >= 0) {
                        look->map[0] = 7;
                        look->look.pictures = 1;
                    }
                    p->kinds.push_back(look);
                    if (n == 20) {                // another one like it came before it, and is gone
                        own::ParticleEmitter& other = p->emitters.emplace_back();
                        other.name = 8;
                        other.axes[3] = 1000;
                        other.count = 1;
                        other.time = 1;
                    }
                    own::ParticleEmitter& e = p->emitters.emplace_back();
                    e.name = k.special == Nameless ? 0 : 7;
                    e.count = 1;
                    e.time = k.special == Again && n == 21 ? 0.5f : 1;
                    e.axes[3] = static_cast<float>(n - 21) * dx;
                    e.axes[7] = static_cast<float>(n - 21) * dy;
                    e.color[0][3] = k.special == Unseen || k.special == UnseenWhole ? 0.0f : 0.25f;
                    p->particles.push_back({{x, y, k.z}, 1000, {0, 0, 0}, 0, {2, 2, 2}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                    auto effects = std::make_shared<own::Effects>();
                    effects->particles = p;
                    if (trails) effects->shutter.open = 1.0f / 60;
                    g.effects = effects;
                    REQUIRE(r.frame(g.at(n, n == 20), how, nullptr, {}, top_first, {}, &px));
                }
                REQUIRE(px.size() == size_t{kW / 2} * (kH / 2));
                const auto is = [&](uint32_t x, uint32_t y, float mx, float my) {
                    const auto& m = px[y * (kW / 2) + x];
                    const float is_x = m[1] * kW, is_y = m[2] * kH * (top_first ? 1.0f : -1.0f);
                    const bool good = std::abs(is_x - mx) < 0.02f && std::abs(is_y - my) < 0.02f;
                    if (!good) std::printf("      at %.1f, test %d, special %d, drawn %d, alpha %.0f: %.3f %.3f and not %.3f %.3f\n", k.z, static_cast<int>(k.test), k.special, way_drawn, texture, is_x, is_y, mx, my);
                    return good;
                };
                const float near = 10 / -k.z, camera = trails ? 0.0f : 1.0f;   // how much larger a way looks there than on the wall
                if (k.moves == Wall) CHECK(is(kW / 4, kH / 4, 1, 1));
                else if (k.moves == Camera) CHECK(is(kW / 4, kH / 4, camera * near, camera * near));
                else CHECK(is(kW / 4, kH / 4, (camera - 3) * near, (camera - 2) * near));
                CHECK(is(kW / 4, kH / 2 - 3, 1, 1));   // beside it
            }
    }
}

// Takes the place of DLSS, FSR 3 and XeSS and keeps what it is given. A step that says it could not run gets the built-in upscaler in its place.
struct StandIn : extras::TemporalBackend {
    Device& dev;
    Buffer back;
    extras::TemporalFrame f;
    int calls = 0;
    bool runs = true, depth = true;           // depth: it is kept. Of a scene with effects it is one that can only be sampled
    explicit StandIn(Device& d) : dev(d) {}
    ~StandIn() { dev.wait_idle(); if (back) dev.destroy_buffer(back); }
    const char* name() const override { return "stand-in"; }
    bool evaluate(VkCommandBuffer cb, const extras::TemporalFrame& frame) override {
        f = frame;
        ++calls;
        if (!runs) return false;
        const size_t n = size_t{f.render.width} * f.render.height;
        if (!back && dev.create_buffer(n * 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &back, "smooth test upscaler") != VK_SUCCESS) return false;
        VkBufferImageCopy c = {};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {f.render.width, f.render.height, 1};
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                              VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT};
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
        for (const extras::TemporalImage* i : {&f.color, &f.depth, &f.motion}) {
            if (i == &f.depth && !depth) {
                c.bufferOffset += n * 4;
                continue;
            }
            c.imageSubresource.aspectMask = i->format == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const auto change = [&](VkImageLayout from, VkImageLayout to) {   // the scene's own pictures are only there to be read
                if (from == to) return;
                own::image_barrier(cb, i->image, c.imageSubresource.aspectMask, from, to, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
            };
            change(i->layout, VK_IMAGE_LAYOUT_GENERAL);
            vkCmdCopyImageToBuffer(cb, i->image, VK_IMAGE_LAYOUT_GENERAL, back.buffer, 1, &c);
            change(VK_IMAGE_LAYOUT_GENERAL, i->layout);
            c.bufferOffset += n * (i == &f.color ? 8 : 4);
        }
        if (f.mask.image) vkCmdCopyImageToBuffer(cb, f.mask.image, f.mask.layout, back.buffer, 1, &c);   // the last four bytes of each pixel's 20
        const VkClearColorValue grey = {{0.25f, 0.25f, 0.25f, 1}};
        const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, f.output.image, f.output.layout, &grey, 1, &all);
        std::swap(b.srcStageMask, b.dstStageMask);
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier2(cb, &di);
        return true;
    }
};

// What DLSS, FSR 3 and XeSS are given for a plate before a free sky that goes three pixels to the right and two up in each frame. Where it is, is
// reckoned from the camera alone. They ask for the scene's colour and depth with the plate moved by the jitter (to the right, and down), a motion that
// leads back to where it was without either frame's jitter, a depth that is 1 at the camera, and to be told when nothing goes on.
NXTEST(what_the_upscalers_are_given) {
    Rig r;
    REQUIRE(r.make());
    StandIn sdk(*r.dev);
    const VkExtent2D in = {kW / 2, kH / 2};
    float seen[2] = {};                               // the largest jitter that there was, so that it cannot hide in the limit
    for (const Backend b : {Backend::Dlss, Backend::Fsr3, Backend::Xess}) {
        Game g;
        g.things = {{-16 * kPixel, -8 * kPixel, -10, 40 * kPixel, 36 * kPixel, 0.2f, 60, 3 * kPixel, 2 * kPixel}, {0, 100, -10, 1, 1, 0, 1}};
        own::Smoothing how = taau(2);
        how.upscaler = b;
        how.stand_in = &sdk;
        how.sharpness = 0.3f;
        for (int i = 0; i < 8; ++i) {
            const bool cut = i == 5;
            how.guides = i == 3 || i == 4;
            sdk.calls = 0;
            Pixels px;
            REQUIRE(r.frame(g.at(i, cut), how, i == 7 ? &px : nullptr));
            REQUIRE(sdk.calls == 1 && sdk.back);
            const extras::TemporalFrame& f = sdk.f;
            CHECK(f.render.width == in.width && f.render.height == in.height && f.out.width == kW && f.out.height == kH);
            CHECK(f.output.width == kW && f.output.height == kH && f.color.width >= in.width && f.color.height >= in.height);
            // Frame generation asks for copies, which they get as well. Else they read the scene's own depth and motion.
            CHECK(f.color.format == VK_FORMAT_R16G16B16A16_SFLOAT && f.depth.format == (how.guides ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_D32_SFLOAT) && f.motion.format == VK_FORMAT_R16G16_SFLOAT);
            CHECK(f.depth.layout == (how.guides ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) && f.motion.layout == f.depth.layout);
            CHECK_EQ(f.reset, i == 0 || cut);
            CHECK_EQ(f.mask.image != VK_NULL_HANDLE, b == Backend::Xess);   // no effects. XeSS has to have one, which is empty
            CHECK_EQ(f.sharpness, 0.3f);
            CHECK(f.frame_ms >= 1 && f.frame_ms <= 100);
            for (const float* m : {f.clip_to_prev_clip, f.prev_clip_to_clip})
                for (int k = 0; k < 16; ++k) CHECK_EQ(m[k], k % 5 ? 0.0f : 1.0f);   // the camera stands still
            r.dev->wait_idle();
            r.dev->invalidate_buffer(sdk.back);
            const size_t n = size_t{in.width} * in.height;
            const auto* color = static_cast<const uint16_t*>(sdk.back.mapped);
            const auto* depth = reinterpret_cast<const float*>(color + n * 4);
            const auto* motion = reinterpret_cast<const uint16_t*>(depth + n);
            double count[2] = {}, x[2] = {}, y[2] = {}, back[2] = {};
            int wrong_depth = 0;
            for (size_t p = 0; p < n; ++p) {
                const double at[2] = {static_cast<double>(p % in.width) + 0.5, static_cast<double>(p / in.width) + 0.5};
                const bool there = depth[p] > 0, bright = std::memcmp(color + p * 4, color, 6) != 0;   // the first one is sky
                wrong_depth += there && std::abs(depth[p] - kNear / 10) > 1e-6f;
                for (const int k : {0, 1})
                    if (k ? bright : there) count[k] += 1, x[k] += at[0], y[k] += at[1];
                if (there) back[0] += half(motion[2 * p]) * f.mv_scale[0], back[1] += half(motion[2 * p + 1]) * f.mv_scale[1];
            }
            CHECK_EQ(wrong_depth, 0);
            // The plate's middle, in the pixels of the scene: two of the picture's are one of them.
            const auto place = [](int frame) { return std::array{(kW / 2.0 - 16 + 3 * frame) / 2, (kH / 2.0 + 8 - 2 * frame) / 2}; };
            const auto now = place(i), before = place(i - 1);
            for (int k = 0; k < 2; ++k) {
                REQUIRE(count[k] > 300);
                const double dx = x[k] / count[k] - f.jitter_px[0] - now[0], dy = y[k] / count[k] - f.jitter_px[1] - now[1];
                if (std::hypot(dx, dy) > 0.15) std::printf("      frame %d, %s: off by %.3f %.3f, jitter %.3f %.3f\n", i, k ? "colour" : "depth", dx, dy, f.jitter_px[0], f.jitter_px[1]);
                CHECK(std::hypot(dx, dy) <= 0.15);    // of a pixel: the edges' own steps are up to 0.147 for a plate of this size and angle, wherever it is
            }
            for (int k = 0; k < 2; ++k) seen[k] = std::max(seen[k], std::abs(f.jitter_px[k]));
            if (!f.reset) {
                const double dx = back[0] / count[0] - (before[0] - now[0]), dy = back[1] / count[0] - (before[1] - now[1]);
                if (std::hypot(dx, dy) > 0.01) std::printf("      frame %d: the motion is off by %.3f %.3f\n", i, dx, dy);
                CHECK(std::hypot(dx, dy) <= 0.01);
            }
            CHECK(r.own.stats().smoothed);
            if (!px.empty()) CHECK(std::all_of(px.begin(), px.end(), [&](uint8_t v) { return v == 255 || v == px[0]; }) && px[0] != 255);   // its picture is the one that is shown
        }
        // It cannot run: the picture is there all the same, and it is told that nothing goes on when it comes back.
        sdk.runs = false;
        Pixels px;
        REQUIRE(r.frame(g.at(8), how, &px));
        CHECK(std::any_of(px.begin(), px.end(), [&](uint8_t v) { return v != 255 && v != px[0]; }));
        sdk.runs = true;
        REQUIRE(r.frame(g.at(9), how));
        CHECK(sdk.f.reset);
    }
    CHECK(seen[0] > 0.3f && seen[1] > 0.3f);
}

// They are told of the camera as it is without its jitter: its place and its axes, how much it sees, that its depth has no end, and a way to the last picture's
// clip space that leads each place on a wall to where its motion does. Panned, turned, nearer, with a shifted lens, far from the middle of the world, and either way up.
NXTEST(what_the_upscalers_are_told_of_the_camera) {
    Rig r;
    REQUIRE(r.make());
    StandIn sdk(*r.dev);
    const auto times = [](const float* m, std::array<double, 4> p) {          // a matrix as it is given: its columns, one after the other
        std::array<double, 4> o = {};
        for (int i = 0; i < 16; ++i) o[i % 4] += m[i] * p[i / 4];
        return o;
    };
    const auto pair = [&](const float* a, const float* b) {                   // one undoes the other
        double most = 0;
        for (int k = 0; k < 4; ++k) {
            std::array<double, 4> p = {};
            p[k] = 1;
            p = times(a, times(b, p));
            for (int i = 0; i < 4; ++i) most = std::max(most, std::abs(p[i] - (i == k)));
        }
        return most;
    };
    int compared = 0;
    for (const bool top_first : {true, false})
        for (int kind = 0; kind < 6; ++kind) {
            Game g;
            g.things = {{0, 0, -10, 60, 60, 0, 60}};
            if (kind > 0) g.pan[0] = 0.13f, g.pan[1] = -0.07f;
            if (kind == 2) g.turn = 0.2f;
            if (kind == 3) g.zoom = 2;
            if (kind == 4) g.shift[0] = 0.3f, g.shift[1] = -0.2f;
            if (kind == 5) g.away[0] = 300, g.away[1] = 20, g.away[2] = -200;
            own::Smoothing how = taau(2);
            how.upscaler = Backend::Dlss;
            how.stand_in = &sdk;
            for (int i = 0; i < 4; ++i) {
                const bool cut = i == 0 || i == 2;       // the first one follows another camera
                REQUIRE(r.frame(g.at(i, cut), how, nullptr, {}, top_first));
                const extras::TemporalFrame& f = sdk.f;
                const auto close = [](double a, double b, double by) { return std::abs(a - b) <= by; };
                CHECK(close(f.fov_y, 2 * std::atan(0.5 / g.zoom), 1e-5) && close(f.aspect, static_cast<double>(kW) / kH, 1e-5));
                CHECK(close(f.near_z, kNear, 1e-5) && f.infinite_far && f.far_z >= 1e9f);
                const double side = std::sin(g.turn), ahead = std::cos(g.turn), up = top_first ? 1 : -1;
                const double fwd[3] = {side, 0, -ahead}, right[3] = {ahead, 0, side}, place[3] = {g.pan[0] * i, g.pan[1] * i, 0};
                double off = 0, where = 0;
                for (int k = 0; k < 3; ++k) {
                    off = std::max({off, std::abs(f.cam_fwd[k] - fwd[k]), std::abs(f.cam_right[k] - right[k]), std::abs(f.cam_up[k] - (k == 1 ? up : 0))});
                    const double at = k == 0 ? place[0] * ahead : k == 1 ? place[1] : place[0] * side;   // it goes to its own side
                    where = std::max(where, std::abs(f.cam_pos[k] - at - g.away[k]));
                }
                CHECK(off < 1e-5);
                CHECK(where < 1e-3);
                CHECK(pair(f.view_to_clip, f.clip_to_view) < 1e-4);
                CHECK(pair(f.clip_to_prev_clip, f.prev_clip_to_clip) < 1e-4);
                const auto shifted = times(f.view_to_clip, {0, 0, -1, 0});       // straight ahead
                CHECK(close(shifted[0] / shifted[3], g.shift[0], 1e-5) && close(shifted[1] / shifted[3], g.shift[1] * up, 1e-5) && close(shifted[3], 1, 1e-5));
                CHECK_EQ(f.reset, cut);
                if (f.reset) {
                    for (int k = 0; k < 16; ++k) CHECK_EQ(f.clip_to_prev_clip[k], k % 5 ? 0.0f : 1.0f);
                    continue;
                }
                r.dev->wait_idle();
                r.dev->invalidate_buffer(sdk.back);
                const uint32_t w = f.render.width, h = f.render.height;
                const size_t n = size_t{w} * h;
                const auto* depth = reinterpret_cast<const float*>(static_cast<const uint16_t*>(sdk.back.mapped) + n * 4);
                const auto* motion = reinterpret_cast<const uint16_t*>(depth + n);
                double most = 0;
                for (const uint32_t y : {4u, h / 2, h - 5})
                    for (const uint32_t x : {4u, w / 2, w - 5}) {
                        const size_t p = size_t{y} * w + x;
                        if (!(depth[p] > 0)) continue;
                        ++compared;
                        // The place that is drawn there lies beside the pixel by the jitter.
                        const double at[2] = {(x + 0.5 - f.jitter_px[0]) / w, (y + 0.5 - f.jitter_px[1]) / h};
                        const auto was = times(f.clip_to_prev_clip, {at[0] * 2 - 1, 1 - at[1] * 2, depth[p], 1});
                        const double way[2] = {(was[0] / was[3] * 0.5 + 0.5 - at[0]) * w, (0.5 - was[1] / was[3] * 0.5 - at[1]) * h};
                        most = std::max({most, std::abs(way[0] - half(motion[2 * p]) * f.mv_scale[0]), std::abs(way[1] - half(motion[2 * p + 1]) * f.mv_scale[1])});
                    }
                if (most > 0.01) std::printf("      %s, camera %d, frame %d: off by %.4f pixels\n", top_first ? "top first" : "bottom first", kind, i, most);
                CHECK(most <= 0.01);
            }
        }
    CHECK(compared > 100);
}

// Frame generation is told of the same camera, whichever upscaler runs, in the orientation of the window, for which depth and motion may be turned upside down.
// Where the camera is not known, as for the game's own picture, it gets one that stands still.
NXTEST(what_frame_generation_is_told_of_the_camera) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau(2);
    how.guides = true;
    int compared = 0;
    for (const bool top_first : {true, false})
        for (const bool flip : {false, true})
            for (int kind = 0; kind < 3; ++kind) {
                Game g;
                g.things = {{0, 0, -10, 60, 60, 0, 60}};
                g.pan[0] = 0.13f, g.pan[1] = -0.07f;
                if (kind == 1) g.turn = 0.2f, g.zoom = 2;
                if (kind == 2) g.shift[0] = 0.3f, g.shift[1] = -0.2f;
                for (int i = 0; i < 3; ++i) {
                    std::vector<std::array<float, 3>> rows;
                    REQUIRE(r.frame(g.at(i, i == 0), how, nullptr, {}, top_first, {}, &rows));
                    const own::Guides* const told = r.own.guides();
                    REQUIRE(told && !rows.empty());
                    CHECK(told->camera.has_value());
                    extras::FramegenInputs in;
                    in.size = told->size;
                    in.flip_y = flip;
                    in.camera = told->camera;
                    const extras::TemporalCamera c = extras::framegen_camera(in);
                    const auto close = [](double a, double b, double by) { return std::abs(a - b) <= by; };
                    CHECK(close(c.fov_y, 2 * std::atan(0.5 / g.zoom), 1e-5) && close(c.aspect, static_cast<double>(kW) / kH, 1e-5) && close(c.near_z, kNear, 1e-5));
                    const double side = std::sin(g.turn), ahead = std::cos(g.turn), up = top_first != flip ? 1 : -1;
                    CHECK(close(c.cam_up[0], 0, 1e-5) && close(c.cam_up[1], up, 1e-5) && close(c.cam_up[2], 0, 1e-5));
                    CHECK(close(c.cam_fwd[0], side, 1e-5) && close(c.cam_fwd[2], -ahead, 1e-5) && close(c.cam_right[0], ahead, 1e-5) && close(c.cam_right[2], side, 1e-5));
                    CHECK(close(c.view_to_clip[9] / c.view_to_clip[11], g.shift[1] * up, 1e-5));   // where the middle of its lens lies
                    if (i == 0) {
                        for (int k = 0; k < 16; ++k) CHECK_EQ(c.clip_to_prev_clip[k], k % 5 ? 0.0f : 1.0f);
                        continue;
                    }
                    const uint32_t w = in.size.width, h = in.size.height;
                    const double turned = flip ? -1 : 1;
                    double most = 0;
                    for (const uint32_t y : {4u, h / 2, h - 5})
                        for (const uint32_t x : {4u, w / 2, w - 5}) {
                            const auto& [depth, right, down] = rows[size_t{flip ? h - 1 - y : y} * w + x];
                            if (!(depth > 0)) continue;
                            ++compared;
                            // As FSR 3 reckons the distance from near and far, without its flag for a depth that has no end.
                            CHECK(close(c.near_z * c.far_z / (c.far_z - c.near_z) / (depth + c.near_z / (c.far_z - c.near_z)) * depth / kNear, 1, 1e-4));
                            const double x0 = (x + 0.5 - told->jitter[0]) / w * 2 - 1, y0 = 1 - (y + 0.5 - told->jitter[1] * turned) / h * 2, at[4] = {x0, y0, depth, 1};
                            double was[4] = {};
                            for (int k = 0; k < 16; ++k) was[k % 4] += c.clip_to_prev_clip[k] * at[k / 4];
                            most = std::max({most, std::abs((was[0] / was[3] - x0) * 0.5 - right) * w, std::abs((y0 - was[1] / was[3]) * 0.5 - down * turned) * h});
                        }
                    if (most > 0.01) std::printf("      %s, %s, camera %d, frame %d: off by %.4f pixels\n", top_first ? "top first" : "bottom first", flip ? "turned over" : "as it is", kind, i, most);
                    CHECK(most <= 0.01);
                }
            }
    CHECK(compared > 100);

    extras::FramegenInputs game;
    game.size = {1600, 900};
    for (const bool flip : {false, true}) {
        game.flip_y = flip;
        const extras::TemporalCamera c = extras::framegen_camera(game);
        CHECK(c.near_z == 0.1f && c.far_z == 1000.0f && c.fov_y == 1.0f && c.aspect == 1600.0f / 900.0f);
        for (const float* m : {c.view_to_clip, c.clip_to_view, c.clip_to_prev_clip, c.prev_clip_to_clip})
            for (int k = 0; k < 16; ++k) CHECK_EQ(m[k], k % 5 ? 0.0f : 1.0f);
        for (int k = 0; k < 3; ++k) CHECK(c.cam_pos[k] == 0 && c.cam_right[k] == (k == 0) && c.cam_up[k] == (k == 1) && c.cam_fwd[k] == (k == 2));
    }
}

// The upscalers are told where light runs over the picture, in the frames that have any and in the one after: 1 where all light does, less where some of it does,
// and as much where it was in the last picture. A spark goes 8 pixels a frame before a wall; from the fifth picture on it is out. One that stands still is no such light.
// One far brighter than white runs as much as the others, though not all of its light is written down. A late one is laid over the finished picture: nothing of it is there yet.
NXTEST(the_upscalers_are_told_what_runs) {
    for (const Backend b : {Backend::Dlss, Backend::Fsr3, Backend::Xess})
        for (const auto& [light, late] : {std::pair{1.0f, false}, {200.0f, false}, {0.0f, false}, {1.0f, true}}) {
            const bool flies = light > 0;
            Rig r;
            REQUIRE(r.make() && r.textures());
            r.calls = Rig::Calls::TwoBuffers;
            StandIn sdk(*r.dev);
            sdk.depth = false;
            const auto glow = std::make_shared<own::ParticleKind>();
            glow->look.blend = own::ParticleBlend::Add;
            glow->look.pictures = 1;
            glow->map[0] = 1;
            glow->moves = true;
            const float pixel = kPixel * 0.5f, speed = flies ? 8 * pixel : 0;   // it is 5 away, half as far as the wall
            for (int i = 0; i < 7; ++i) {
                Game g = wall();
                g.jitters = false;
                auto effects = std::make_shared<own::Effects>();
                effects->exposure.automatic = false;
                auto p = std::make_shared<own::Particles>();
                p->kinds = {glow};
                p->particles.push_back({{-3 * speed, 0, -5}, 1000, {speed, 0, 0}, 0, {12 * pixel, 12 * pixel, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                own::ParticleEmitter& e = p->emitters.emplace_back();
                e.count = 1;
                if (late) e.pass = own::ParticlePass::Late;
                e.time = static_cast<float>(i);
                for (int k = 0; k < 3; ++k) e.color[0][k] = flies ? light : 1;
                e.color[0][3] = 1;
                if (i >= 5) p->emitters.clear();
                effects->particles = std::move(p);
                g.effects = std::move(effects);
                own::Smoothing how = taau(1);
                how.upscaler = b;
                how.stand_in = &sdk;
                REQUIRE(r.frame(g.at(i), how));
                REQUIRE(sdk.calls == i + 1 && sdk.back);
                const bool given = sdk.f.mask.image != VK_NULL_HANDLE, runs = flies && !late && i >= 1 && i <= 5;   // nothing is known of the way in the first
                if (b != Backend::Xess) CHECK_EQ(given, runs);
                else CHECK(given);
                if (!given) continue;
                r.dev->wait_idle();
                r.dev->invalidate_buffer(sdk.back);
                CHECK(sdk.f.mask.format == VK_FORMAT_R16G16_SFLOAT);        // Streamline leaves out what it does not know, as two channels of 8 bits, and DLSS never says so
                const auto* halves = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(sdk.back.mapped) + size_t{kW} * kH * 16);
                const auto mask = [&](size_t p) { return static_cast<int>(std::lround(255 * half(halves[2 * p]))); };
                // The most of it in a box of 6 pixels where the spark is in picture n, and in all of the image that is not within 12 of its places.
                const auto most = [&](int n) {
                    int top = 0;
                    const int x = static_cast<int>(kW) / 2 + (flies ? 8 * (n - 3) : 0);
                    for (int y = -3; y < 3; ++y)
                        for (int dx = -3; dx < 3; ++dx) top = std::max(top, mask((kH / 2 + y) * kW + x + dx));
                    return top;
                };
                int elsewhere = 0;
                for (uint32_t y = 0; y < kH; ++y)
                    for (uint32_t x = 0; x < kW; ++x) {
                        const int dy = static_cast<int>(y) - static_cast<int>(kH) / 2, dx = static_cast<int>(x) - static_cast<int>(kW) / 2 - (flies ? 8 * (i - 3) : 0);
                        if (std::abs(dy) > 9 || dx > 9 || dx < -17) elsewhere = std::max(elsewhere, mask(size_t{y} * kW + x));
                    }
                std::printf("      %s, picture %d: %d where it is, %d where it was, %d elsewhere\n", late ? "flies, late" : light > 1 ? "flies, very bright" : flies ? "flies" : "stands", i, i < 5 ? most(i) : 0, i ? most(i - 1) : 0, elsewhere);
                CHECK_EQ(elsewhere, 0);
                if (flies && runs && i < 5) CHECK(most(i) > 100);
                if (flies && !late && i >= 2 && i <= 5) CHECK(most(i - 1) > 100);
                if (!flies || !runs) CHECK(most(i) == 0);
            }
        }
}

// Where light ran in the last picture is looked for where that picture has it: its jitter was another one, of which the motion knows nothing. A thin spark before a wall
// while the camera pans, and then it is out.
NXTEST(where_light_ran_is_found_in_the_last_picture) {
    Rig r;
    REQUIRE(r.make() && r.textures());
    r.calls = Rig::Calls::TwoBuffers;
    StandIn sdk(*r.dev);
    sdk.depth = false;
    const auto glow = std::make_shared<own::ParticleKind>();
    glow->look.blend = own::ParticleBlend::Add;
    glow->look.pictures = 1;
    glow->map[0] = 1;
    Game g = wall();
    g.pan[0] = 0.21f * kPixel;
    g.pan[1] = -0.13f * kPixel;
    const uint32_t w = kW, h = kH;
    std::vector<float> ran(size_t{w} * h);                // the last picture's own share
    float last[2] = {};
    int found = 0, elsewhere = 0;                         // places with light only in the last picture, and those that the motion alone would have led past it
    double most = 0;
    for (int i = 0; i < 40; ++i) {
        auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        const float pixel = 0.5f * kPixel, speed = 5 * pixel;
        auto p = std::make_shared<own::Particles>();
        p->kinds.push_back(glow);
        p->particles.push_back({{speed * static_cast<float>(i % 8 - 3), 0, -5}, 1000, {speed, 0, 0}, 0, {1.2f * pixel, 1.2f * pixel, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
        own::ParticleEmitter& e = p->emitters.emplace_back();
        e.count = 1;
        e.time = 1;
        std::fill_n(e.color[0], 4, 1.0f);
        if (i % 8 >= 5) p->emitters.clear();
        effects->particles = std::move(p);
        g.effects = std::move(effects);
        own::Smoothing how = taau(1);
        how.upscaler = Backend::Dlss;
        how.stand_in = &sdk;
        REQUIRE(r.frame(g.at(i), how) && sdk.back);
        const extras::TemporalFrame& f = sdk.f;
        std::vector<float> now(ran.size());
        if (f.mask.image) {
            r.dev->wait_idle();
            r.dev->invalidate_buffer(sdk.back);
            const auto* bytes = static_cast<const uint8_t*>(sdk.back.mapped);
            const auto* motion = reinterpret_cast<const uint16_t*>(bytes + ran.size() * 12);
            const auto* mask = reinterpret_cast<const uint16_t*>(bytes + ran.size() * 16);
            const auto around = [&](double x, double y) {  // the most of the four pixels round a place
                float top = 0;
                const int left = static_cast<int>(std::floor(x - 0.5)), up = static_cast<int>(std::floor(y - 0.5));
                for (int k = 0; k < 4; ++k)
                    top = std::max(top, ran[static_cast<size_t>(std::clamp(up + k / 2, 0, static_cast<int>(h) - 1)) * w + std::clamp(left + k % 2, 0, static_cast<int>(w) - 1)]);
                return top;
            };
            for (uint32_t y = 2; y < h - 2; ++y)
                for (uint32_t x = 2; x < w - 2; ++x) {
                    const size_t k = size_t{y} * w + x;
                    now[k] = half(mask[2 * k + 1]);
                    const double to[2] = {x + 0.5 + half(motion[2 * k]) * w, y + 0.5 + half(motion[2 * k + 1]) * h};
                    const double at[2] = {to[0] + last[0] - f.jitter_px[0], to[1] + last[1] - f.jitter_px[1]};
                    const auto edge = [](double v) { v -= 0.5; return std::abs(v - std::round(v)) < 0.02; };   // which four it is hangs on the last digit
                    if (edge(at[0]) || edge(at[1])) continue;
                    const float want = around(at[0], at[1]);
                    if (want > 0.05f && now[k] == 0) ++found, elsewhere += around(to[0], to[1]) == 0;
                    most = std::max(most, std::abs(static_cast<double>(half(mask[2 * k])) - std::max(want, now[k])));
                }
        }
        ran = now;
        std::copy_n(f.jitter_px, 2, last);
    }
    std::printf("      %d places with light in the last picture alone, %d of them the motion alone leads past it; off by %.4f at most\n", found, elsewhere, most);
    CHECK(found > 40 && elsewhere > 5);
    CHECK(most < 0.002);
}

// Where light runs, the colour that the upscalers get is made in the pass that finds it. With copies for frame generation each has a pass of its own: both ways give the same
// numbers, in the pictures with such light, in the one after, across a cut, and where a colour is none or too large.
// Four squares of 8 pixels at the left edge of the scene: no number, that with light that runs, too large, and below zero.
void wrong_colors(VkCommandBuffer cb, const own::Between& b) {
    const float none = std::numeric_limits<float>::quiet_NaN(), endless = std::numeric_limits<float>::infinity();
    const float colors[4][4] = {{none, 0.5f, none, 1}, {none, none, none, 513}, {endless, 65504, 7, 1}, {-3, 2, -endless, 1}};
    own::image_barrier(cb, b.color->image, VK_IMAGE_ASPECT_COLOR_BIT, b.kLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = b.color->view;
    a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = b.area;
    ri.layerCount = ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    vkCmdBeginRendering(cb, &ri);
    for (int i = 0; i < 4; ++i) {
        VkClearAttachment c = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        std::copy_n(colors[i], 4, c.clearValue.color.float32);
        const VkClearRect rect = {{{0, 8 * i}, {8, 8}}, 0, 1};
        vkCmdClearAttachments(cb, 1, &c, 1, &rect);
    }
    vkCmdEndRendering(cb);
    own::image_barrier(cb, b.color->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, b.kLayout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
}
PFN_vkCmdDispatch g_dispatch = nullptr;
int g_dispatches = 0;
VKAPI_ATTR void VKAPI_CALL count_dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) { ++g_dispatches; g_dispatch(cb, x, y, z); }
NXTEST(one_pass_for_the_colour_and_what_runs) {
    struct Given { std::vector<uint8_t> color, mask; int dispatches = 0; };
    const auto glow = std::make_shared<own::ParticleKind>();
    glow->look.blend = own::ParticleBlend::Add;
    glow->look.pictures = 1;
    glow->map[0] = 1;
    glow->moves = true;
    for (const Backend b : {Backend::Dlss, Backend::Fsr3, Backend::Xess})
        for (const float light : {1.0f, 200.0f}) {
            std::vector<Given> ways[2];
            for (const bool copies : {false, true}) {
                Rig r;
                REQUIRE(r.make() && r.textures());
                r.calls = Rig::Calls::TwoBuffers;
                r.between = wrong_colors;
                StandIn sdk(*r.dev);
                sdk.depth = false;
                const float pixel = kPixel * 0.5f, speed = 8 * pixel;
                for (int i = 0; i < 8; ++i) {
                    Game g = wall();
                    g.jitters = false;
                    auto effects = std::make_shared<own::Effects>();
                    effects->exposure.automatic = false;
                    auto p = std::make_shared<own::Particles>();
                    p->kinds = {glow};
                    p->particles.push_back({{-3 * speed, 0, -5}, 1000, {speed, 0, 0}, 0, {12 * pixel, 12 * pixel, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                    own::ParticleEmitter& e = p->emitters.emplace_back();
                    e.count = 1;
                    e.time = static_cast<float>(i);
                    for (int k = 0; k < 3; ++k) e.color[0][k] = light;
                    e.color[0][3] = 1;
                    if (i >= 6) p->emitters.clear();
                    effects->particles = std::move(p);
                    g.effects = std::move(effects);
                    own::Smoothing how = taau(1);
                    how.upscaler = b;
                    how.stand_in = &sdk;
                    how.guides = copies;
                    g_dispatches = 0;
                    g_dispatch = std::exchange(vkCmdDispatch, count_dispatch);
                    const bool drawn = r.frame(g.at(i, i == 3), how);
                    vkCmdDispatch = g_dispatch;
                    REQUIRE(drawn && sdk.calls == i + 1 && sdk.back);
                    r.dev->wait_idle();
                    r.dev->invalidate_buffer(sdk.back);
                    const size_t n = size_t{kW} * kH;
                    const auto* bytes = static_cast<const uint8_t*>(sdk.back.mapped);
                    Given& now = ways[copies].emplace_back();
                    now.dispatches = g_dispatches;
                    now.color.assign(bytes, bytes + n * 8);
                    if (sdk.f.mask.image) now.mask.assign(bytes + n * 16, bytes + n * 20);
                }
            }
            int masks = 0;
            for (size_t i = 0; i < ways[0].size(); ++i) {
                const Given &one = ways[0][i], &two = ways[1][i];
                CHECK(one.color == two.color);
                CHECK(one.mask == two.mask);
                const bool runs = i >= 1 && i <= 6 && i != 3;
                if (b != Backend::Xess) CHECK_EQ(!one.mask.empty(), runs);
                CHECK_EQ(two.dispatches - one.dispatches, runs ? 1 : 0);
                masks += std::any_of(one.mask.begin(), one.mask.end(), [](uint8_t v) { return v != 0; });
                const auto* halves = reinterpret_cast<const uint16_t*>(one.color.data());
                const auto at = [&](int square, int k) { return half(halves[(size_t{4} + 8 * static_cast<size_t>(square)) * kW * 4 + 4 * 4 + static_cast<size_t>(k)]); };
                CHECK(at(0, 0) == 0 && at(0, 1) == 0.5f && at(0, 2) == 0 && at(1, 0) == 0 && at(1, 1) == 0 && at(1, 2) == 0);
                CHECK(at(2, 0) > 64900 && at(2, 0) <= 65000 && at(2, 1) == at(2, 0) && at(2, 2) == 7 && at(3, 0) == 0 && at(3, 1) == 2 && at(3, 2) == 0);
                for (int square = 0; square < 4; ++square) CHECK(at(square, 3) == 1);
            }
            CHECK_EQ(masks, 5);
        }
}

// The built-in upscaler reads the scene's own colour. With frame generation the depth and the motion are copied for it, but no colour, and no image is made for one.
PFN_vkCreateImageView g_create_view = nullptr;
int g_color_views = 0;
VKAPI_ATTR VkResult VKAPI_CALL count_color_views(VkDevice d, const VkImageViewCreateInfo* i, const VkAllocationCallbacks* a, VkImageView* v) {
    g_color_views += i->format == VK_FORMAT_R16G16B16A16_SFLOAT;
    return g_create_view(d, i, a, v);
}
NXTEST(frame_generation_needs_no_colour) {
    Rig r;
    REQUIRE(r.make() && r.textures());
    own::Smoothing how = taau(1);
    Game g = wall();
    for (int i = 0; i < 3; ++i) REQUIRE(r.frame(g.at(i), how));
    how.guides = true;
    std::vector<std::array<float, 3>> px;
    g_color_views = 0;
    g_create_view = std::exchange(vkCreateImageView, count_color_views);
    const bool drawn = r.frame(g.at(3), how, nullptr, {}, false, {}, &px);
    vkCreateImageView = g_create_view;
    REQUIRE(drawn && r.own.guides());
    CHECK_EQ(px.size(), size_t{kW} * kH);
    CHECK_EQ(g_color_views, 0);
}

// XeSS wants a mask in every frame, an empty one where nothing runs. It is made once. When the commands that did so are lost, it is made again.
NXTEST(an_empty_mask_is_not_lost) {
    Rig r;
    REQUIRE(r.make());
    StandIn sdk(*r.dev);
    own::Smoothing how = taau(1);
    how.upscaler = Backend::Xess;
    how.stand_in = &sdk;
    Game g = wall();
    const VkDevice d = r.dev->device();
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = r.dev->queue_family();
    VkCommandPool pool = VK_NULL_HANDLE;
    REQUIRE(vkCreateCommandPool(d, &pi, nullptr, &pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer lost = VK_NULL_HANDLE;
    CHECK(vkAllocateCommandBuffers(d, &ai, &lost) == VK_SUCCESS);
    const VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(lost, &bi) == VK_SUCCESS);
    CHECK(r.own.record(lost, 0, g.at(0), r.size, true, VK_NULL_HANDLE, resolve, nullptr, {}, how) != VK_NULL_HANDLE);
    CHECK(vkEndCommandBuffer(lost) == VK_SUCCESS);
    CHECK_EQ(sdk.calls, 1);
    r.own.discard();
    vkDestroyCommandPool(d, pool, nullptr);
    for (int i = 1; i < 4; ++i) {
        REQUIRE(r.frame(g.at(i), how));
        REQUIRE(sdk.calls == i + 1 && sdk.back && sdk.f.mask.image);
        r.dev->wait_idle();
        r.dev->invalidate_buffer(sdk.back);
        const auto* mask = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(sdk.back.mapped) + size_t{kW} * kH * 16);
        CHECK(std::all_of(mask, mask + size_t{kW} * kH * 2, [](uint16_t v) { return v == 0; }));
    }
}

// Copies for frame generation go back when it has been off for a while, and are made again when it comes back. The mask that XeSS gets in each frame stays.
NXTEST(unused_copies_go_back) {
    static int copies, masks;
    copies = masks = 0;
    struct Count {
        Count() {
            allocation_result_for_test = [](const char* name) {
                const std::string_view n = name ? name : "";
                copies += n == "own upscaler depth" || n == "own upscaler motion";
                masks += n == "own upscaler mask";
                return VK_SUCCESS;
            };
        }
        ~Count() { allocation_result_for_test = nullptr; }
    } const count;
    Rig r;
    REQUIRE(r.make());
    StandIn sdk(*r.dev);
    own::Smoothing how = taau(2);
    how.upscaler = Backend::Xess;
    how.stand_in = &sdk;
    Game g;
    g.things = {{0, 0, -10, 1, 1, 0, 1}};
    int i = 0;
    const auto run = [&](bool guides, int frames) {
        how.guides = guides;
        for (const int end = i + frames; i < end; ++i)
            if (!r.frame(g.at(i), how)) return false;
        return true;
    };
    REQUIRE(run(true, 3));
    CHECK_EQ(copies, 2);
    REQUIRE(run(false, 590) && run(true, 1));
    CHECK_EQ(copies, 2);                       // it was not off for long
    REQUIRE(run(false, 610) && run(true, 2));
    CHECK_EQ(copies, 4);
    CHECK_EQ(masks, 2);
}

// There is no memory for one of the pictures that the smoothing needs. Without the one that an SDK writes the built-in one takes over at once. Without that one's own
// the scene is shown as it is and stands still, and it is tried again after a while.
NXTEST(smoothing_without_memory) {
    static std::string_view none;
    struct Planted {
        Planted() {
            none = "-";
            allocation_result_for_test = [](const char* name) { return none == name ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; };
        }
        ~Planted() { allocation_result_for_test = nullptr; }
    } const planted;
    for (const char* name : {"own upscaled", "own upscaler colour", "own history", "own motion"}) {
        Rig r;
        REQUIRE(r.make());
        StandIn sdk(*r.dev);
        const bool falls_back = !std::strncmp(name, "own upscale", 11);
        own::Smoothing how = taau(2);
        if (falls_back) {
            how.upscaler = Backend::Dlss;
            how.stand_in = &sdk;
        }
        r.calls = Rig::Calls::Two;
        float jitter[2] = {};
        r.between = [&](VkCommandBuffer, const own::Between& b) { std::copy_n(b.jitter, 2, jitter); };
        Game g;
        g.things = {{0, 0, -10, 1, 1, 0, 1}};
        none = name;
        int at = 0;
        for (; at < 6; ++at) {
            REQUIRE(r.frame(g.at(at), how));
            CHECK_EQ(r.own.stats().smoothed, falls_back);
            CHECK_EQ(jitter[0] != 0 || jitter[1] != 0, falls_back || at == 0);   // that there is no memory shows in the first frame
        }
        CHECK_EQ(sdk.calls, 0);
        none = "-";
        for (; at < 6 + static_cast<int>(own::kPipelineRetry); ++at) REQUIRE(r.frame(g.at(at), how));
        CHECK(r.own.stats().smoothed && (jitter[0] != 0 || jitter[1] != 0));
        CHECK_EQ(sdk.calls > 0, falls_back);
    }
}

// The programs that all smoothing needs could not be made. That stays so until the device goes: the picture must not go on trembling with a jitter that nobody evens out.
NXTEST(smoothing_without_its_programs) {
    for (const bool stands_in : {false, true}) {
        Rig r;
        REQUIRE(r.make());
        StandIn sdk(*r.dev);
        extras::Taau::shutdown();
        const auto real = vkCreateComputePipelines;
        vkCreateComputePipelines = [](VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*) { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
        const bool none = !extras::Taau::get(*r.dev);
        vkCreateComputePipelines = real;
        REQUIRE(none);
        own::Smoothing how = taau(2);
        if (stands_in) {
            how.upscaler = Backend::Dlss;
            how.stand_in = &sdk;
        }
        r.calls = Rig::Calls::Two;
        float jitter[2] = {};
        r.between = [&](VkCommandBuffer, const own::Between& b) { std::copy_n(b.jitter, 2, jitter); };
        Game g;
        g.things = {{0, 0, -10, 40 * kPixel, 36 * kPixel, 0.2f, 1}};
        Pixels first, px;
        for (int i = 0; i < 4; ++i) {
            REQUIRE(r.frame(g.at(i), how, &px));
            CHECK(!r.own.stats().smoothed && jitter[0] == 0 && jitter[1] == 0);
            if (!i) first = px;
            CHECK(px == first);
        }
        CHECK_EQ(sdk.calls, 0);
    }
}

// No memory for the motion: a scene with fewer points is only enlarged, and its glow still lies round what glows. In a picture whose glow is made from all of its lines
// and in one with more lines than it takes. Where something is laid over the finished picture, that has all of its points again.
NXTEST(the_glow_of_a_small_scene_without_memory) {
    struct Planted {
        Planted() { allocation_result_for_test = [](const char* name) { return !std::strcmp(name, "own motion") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; }; }
        ~Planted() { allocation_result_for_test = nullptr; }
    } const planted;
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->exposure.min_ev = e->exposure.max_ev = std::log2(own::kExposureAtZero / own::light_scale(nullptr));   // it is 1
    e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = 1, .wide = false};             // a straight line
    e->bloom = {.strength = 0.5f, .threshold = 0.5f, .knee = 0.25f};
    const auto shine = [](own::FrameScene s) {                                                               // a black wall and a lamp
        auto w = std::make_shared<own::Scene>(*s.world);
        w->materials.resize(2);
        for (uint32_t i = 0; i < 2; ++i) {
            w->materials[i].id = i;
            w->materials[i].blend = own::Blend::Tint;                          // by black
            w->materials[i].layers[0].color = 1;
            for (int k = 0; k < 3; ++k) w->materials[i].glow[k] = i ? 4.0f : 0;
        }
        for (size_t i = 0; i < w->instances.size(); ++i) w->instances[i].material_index = static_cast<uint32_t>(i);
        s.world = std::move(w);
        return s;
    };
    for (const VkExtent2D big : {VkExtent2D{kW, kH}, VkExtent2D{24 * kW, 24 * kH}})
        for (const uint32_t part : {2u, 3u}) {
            Rig r;
            REQUIRE(r.make() && r.textures());
            Game g;
            g.effects = e;
            g.things = {{0, 0, -10, 40, 30, 0, 1}, {0, 0, -9.99f, 12 * kPixel, 12 * kPixel, 0, 2}};
            own::Smoothing how = taau();
            how.render = {big.width / part, big.height / part};
            for (int i = 0; i < 3; ++i) {
                Pixels px;
                REQUIRE(r.frame(shine(g.at(i)), how, &px, big));
                CHECK(!r.own.stats().smoothed);
                double all = 0, x = 0, y = 0;                                  // of the light round the lamp
                for (uint32_t k = 0; k < kW * kH; ++k) {
                    const double v = px[k * 4 + 1], at[2] = {k % kW + 0.5 - kW / 2.0, k / kW + 0.5 - kH / 2.0};
                    if (std::max(std::abs(at[0]), std::abs(at[1])) < 9) continue;
                    all += v, x += v * at[0], y += v * at[1];
                }
                std::printf("      %ux%u from a %u. of it, frame %d: light %.0f, its middle at %.2f %.2f\n", big.width, big.height, part, i, all, x / all, y / all);
                const auto light = [&](int dx, int dy) { return static_cast<int>(px[((kH / 2 + dy) * kW + kW / 2 + dx) * 4 + 1]); };
                std::printf("      left %d %d %d %d, right %d %d %d %d, up %d %d %d, down %d %d %d, middle %d\n", light(-10, 0), light(-20, 0), light(-40, 0), light(-63, 0), light(9, 0), light(19, 0),
                            light(39, 0), light(62, 0), light(0, -10), light(0, -20), light(0, -40), light(0, 9), light(0, 19), light(0, 39), light(0, 0));
                CHECK(all > 1000);
                CHECK(std::abs(x) < 0.5 * all && std::abs(y) < 0.5 * all);
            }
        }
}

// The wall changes its level of detail: the old one moves, the new one is where that is now and has always been there. Each gives its own motion to its dots.
NXTEST(motion_of_two_levels) {
    Rig r;
    REQUIRE(r.make());
    Game g = wall(-kPixel, kPixel), later = g;
    const std::shared_ptr<const own::Scene> still = later.at(21).world;
    const auto both = [&](own::FrameScene f) {
        auto s = std::make_shared<own::Scene>(*f.world);
        const size_t draws = s->draws.size();
        const auto first = static_cast<uint32_t>(s->instances.size());
        for (size_t i = 0; i < draws; ++i) {
            s->draws[i].dots = own::dots(0.5f, false);
            own::Draw d = s->draws[i];
            d.first_instance += first;
            d.dots = own::dots(0.5f, true);
            s->draws.push_back(d);
        }
        for (own::Instance o : still->instances) {
            o.mover += 1000;
            s->instances.push_back(o);
        }
        f.world = std::move(s);
        return f;
    };
    own::Smoothing how = taau(2);
    how.guides = true;
    std::vector<std::array<float, 3>> px;
    REQUIRE(r.frame(both(g.at(20, true)), how));
    REQUIRE(r.frame(both(g.at(21)), how, nullptr, {}, true, {}, &px));
    CHECK_EQ(r.own.stats().movers, static_cast<uint32_t>(g.things.size() - 1));
    size_t all = 0, moved = 0, stands = 0;
    for (const auto& [depth, x, y] : px) {
        if (depth == 0) continue;
        ++all;
        moved += std::abs(x * kW - 1) < 0.01f && std::abs(y * kH - 1) < 0.01f;
        stands += std::abs(x * kW) < 0.01f && std::abs(y * kH) < 0.01f;
    }
    CHECK(all > px.size() / 4);
    CHECK_EQ(moved + stands, all);
    CHECK(moved > all * 2 / 5 && moved < all * 3 / 5);
}

// A cloth that goes to the side with a slow wave: one pixel a frame, all of it alike.
own::Material cloth() {
    own::Material m;
    m.sway = own::Sway::Cloth;
    m.extra[0] = 1;                           // how much of the wind it takes
    m.extra[1] = 1e-3f;                       // how far, and along the mesh's normal: next to nothing
    m.extra[2] = 100 * kPixel / 1e-3f;        // and along the wind
    return m;
}
double cloth_at(float time) { return 100 * std::sin(static_cast<double>(time)); }   // in pixels of the picture

NXTEST(wind_and_motion) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau(2);
    how.guides = true;
    enum Kind { Hangs, HangsAndMoves, HangsUnderTheCamera };
    for (const Kind kind : {Hangs, HangsAndMoves, HangsUnderTheCamera}) {
        Game g = kind == HangsAndMoves ? wall(-kPixel, kPixel) : wall();
        g.things.pop_back();                  // the one that stands out of sight
        g.hangs = cloth();
        g.tempo = 0.01f;
        if (kind == HangsUnderTheCamera) {
            g.pan[0] = kPixel;
            g.pan[1] = -kPixel;
        }
        const auto tiles = static_cast<uint32_t>(g.things.size());
        std::vector<std::array<float, 3>> px;
        // x, y: where all of the wall was, in pixels.
        const auto moved = [&](double x, double y) {
            double off = 0;
            size_t seen = 0;
            for (const auto& [depth, mx, my] : px) {
                if (depth == 0) continue;
                ++seen;
                off = std::max({off, std::abs(mx * kW - x), std::abs(my * kH - y)});
            }
            if (off >= 0.02) std::printf("      kind %d: off by %.3f pixels\n", kind, off);
            return seen > px.size() / 4 && off < 0.02;
        };
        const double besides = kind == Hangs ? 0 : 1;
        REQUIRE(r.frame(g.at(20, true), how, nullptr, {}, true, {}, &px));
        CHECK(r.own.guides()->fresh && moved(0, 0));   // nothing came before it
        CHECK_EQ(r.own.stats().swaying, 0u);
        for (int i = 21; i < 24; ++i) {
            own::FrameScene s = g.at(i);
            if (i == 23) {                    // one of many places of which another one is unevenly scaled: it is there all the same
                auto world = std::make_shared<own::Scene>(*s.world);
                for (own::Draw& d : world->draws) d.sizes = own::Sizes::Uneven;
                s.world = world;
            }
            REQUIRE(r.frame(s, how, nullptr, {}, true, {}, &px));
            CHECK(!r.own.guides()->fresh);
            CHECK(moved(cloth_at(g.tempo * static_cast<float>(i - 1)) - cloth_at(g.tempo * static_cast<float>(i)) + besides, besides));
            CHECK_EQ(r.own.stats().swaying, tiles);
            CHECK_EQ(r.own.stats().movers, 0u);
        }
        // The wind dies down between two frames, and is there again.
        g.strength = 0;
        REQUIRE(r.frame(g.at(24), how, nullptr, {}, true, {}, &px));
        CHECK(moved(cloth_at(g.tempo * 23) + besides, besides));
        g.strength = 1;
        REQUIRE(r.frame(g.at(25), how, nullptr, {}, true, {}, &px));
        CHECK(moved(-cloth_at(g.tempo * 25) + besides, besides));
        // A cut: the clock may have jumped, and nothing is drawn for it.
        REQUIRE(r.frame(g.at(30, true), how, nullptr, {}, true, {}, &px));
        CHECK(r.own.guides()->fresh && moved(0, 0));
        CHECK_EQ(r.own.stats().swaying, 0u);
        if (kind == HangsUnderTheCamera) continue;
        // The clock stands still, as in a pause: what hangs in the wind does too, and costs nothing unless it moves besides.
        const float time = g.tempo * 30;
        for (int i = 31; i < 33; ++i) {
            own::FrameScene s = g.at(i);
            auto world = std::make_shared<own::Scene>(*s.world);
            world->time = time;
            s.world = world;
            REQUIRE(r.frame(s, how, nullptr, {}, true, {}, &px));
            CHECK(moved(besides, besides));
            CHECK_EQ(r.own.stats().swaying, kind == Hangs ? 0u : tiles);
        }
    }
}

// The wall in the wind.
Game swaying(own::Sway sway) {
    Game g = wall();
    g.hangs = cloth();
    g.tempo = 0.01f;
    if (sway != own::Sway::Cloth) {
        g.hangs = {};
        g.hangs.sway = sway;
        g.tempo = 0.05f;
    }
    if (sway == own::Sway::Leaf) {
        g.hangs.extra[0] = -0.8f;             // where it begins to bow, above the middle of each tile
        g.hangs.extra[2] = 1;                 // its beat
        g.hangs.extra[7] = 0.6f;
    } else if (sway == own::Sway::Grass) {
        g.hangs.extra[3] = 3;                 // its beat
        g.hangs.extra[4] = 8;                 // how far it leans
        g.hangs.extra[12] = 1;                // as large far away
    }
    return g;
}
const char* name_of(own::Sway sway) { return sway == own::Sway::Cloth ? "cloth" : sway == own::Sway::Leaf ? "leaves" : "grass"; }

// The motion of what sways against pictures without any smoothing: the last one, each point of a tile taken from where the motion says it was,
// is this one.
void against_pictures(Game g, const char* name) {
    Game again = g;
    Pixels before, now;
    REQUIRE(fine_picture(again.at(10), before) && fine_picture(again.at(11), now));
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    std::vector<std::array<float, 3>> px;
    for (int i = 0; i < 12; ++i) REQUIRE(r.frame(g.at(i), how, nullptr, {}, true, {}, i == 11 ? &px : nullptr));
    REQUIRE(px.size() == size_t{kW} * kH);
    const auto old = [&](double x, double y, size_t c) {
        x = std::clamp(x, 0.0, kW - 1.0);
        y = std::clamp(y, 0.0, kH - 1.0);
        const auto x0 = static_cast<size_t>(x), y0 = static_cast<size_t>(y), x1 = std::min<size_t>(x0 + 1, kW - 1), y1 = std::min<size_t>(y0 + 1, kH - 1);
        const double u = x - static_cast<double>(x0), v = y - static_cast<double>(y0);
        const auto p = [&](size_t a, size_t b) { return static_cast<double>(before[(b * kW + a) * 4 + c]); };
        return (p(x0, y0) * (1 - u) + p(x1, y0) * u) * (1 - v) + (p(x0, y1) * (1 - u) + p(x1, y1) * u) * v;
    };
    double followed = 0, still = 0, twice = 0, back = 0;
    size_t n = 0;
    for (size_t y = 0; y < kH; ++y)
        for (size_t x = 0; x < kW; ++x) {
            const auto& [depth, mx, my] = px[y * kW + x];
            if (depth == 0) continue;
            for (size_t c = 0; c < 3; ++c, ++n) {
                const double is = now[(y * kW + x) * 4 + c], fx = static_cast<double>(x), fy = static_cast<double>(y);
                followed += std::abs(old(fx + mx * kW, fy + my * kH, c) - is);
                still += std::abs(old(fx, fy, c) - is);
                twice += std::abs(old(fx + 2 * mx * kW, fy + 2 * my * kH, c) - is);
                back += std::abs(old(fx - mx * kW, fy - my * kH, c) - is);
            }
        }
    REQUIRE(n > 0);
    std::printf("      %s: the last picture is off by %.3f, along the motion by %.3f, twice as far by %.3f, the other way by %.3f\n", name, still / static_cast<double>(n),
                followed / static_cast<double>(n), twice / static_cast<double>(n), back / static_cast<double>(n));
    CHECK(still > static_cast<double>(n));
    CHECK(followed < std::min(twice, back) * 0.5);
    CHECK(followed < still * 0.5);
}
NXTEST(wind_against_pictures) {
    for (const own::Sway sway : {own::Sway::Cloth, own::Sway::Leaf, own::Sway::Grass}) {
        Game g = swaying(sway);
        g.tempo *= 4;                         // some pixels a frame
        against_pictures(g, name_of(sway));
        if (sway != own::Sway::Grass) continue;
        g.hangs.extra[5] = 0.5f;              // and more to one side than to the other
        against_pictures(g, "grass that leans");
    }
}

// The motion of a tile of leaves is known: its foot stays, its top goes with the beat, and what is between them goes by its height.
NXTEST(leaves_by_their_height) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    constexpr double kFoot = 0.8, kHalf = 1, kFar = 3;   // it begins to bow below its own foot, so that all of it goes
    Game g;
    g.things = {{0, 0, static_cast<float>(-kFar), 2 * kHalf, 2 * kHalf, 0, 9}};
    g.hangs = swaying(own::Sway::Leaf).hangs;
    g.hangs.extra[0] = static_cast<float>(-kFoot - kHalf);
    g.tempo = 0.05f;
    std::vector<std::array<float, 3>> px;
    for (int i = 0; i < 4; ++i) {
        REQUIRE(r.frame(g.at(i), how, nullptr, {}, true, {}, &px));
        if (!i) continue;
        // extra[7] times a fifth, for the beat twice, as nothing leans to one side and no height is late.
        const double pi = std::acos(-1.0), beat = std::cos((0.05 * (i - 1) - kFar * kFar * pi) * pi) - std::cos((0.05 * i - kFar * kFar * pi) * pi);
        double off = 0, most = 0, up = 0;
        size_t seen = 0;
        for (size_t y = 0; y < kH; ++y)
            for (size_t x = 0; x < kW; ++x) {
                const auto& [depth, mx, my] = px[y * kW + x];
                if (depth == 0) continue;
                ++seen;
                const double height = (1 - (static_cast<double>(y) + 0.5) / kH * 2) / 2 * kFar + kHalf + kFoot;
                const double way = height * 0.6 * 0.2 * 2 * beat / kFar * 2 / (static_cast<double>(kW) / kH) / 2 * kW;   // in pixels
                off = std::max(off, std::abs(mx * kW - way));
                most = std::max(most, std::abs(way));
                up = std::max(up, static_cast<double>(std::abs(my)) * kH);
            }
        std::printf("      frame %d: goes %.3f pixels at most, off by %.3f\n", i, most, off);
        CHECK(seen > 500);
        CHECK(off < 0.05 && up < 0.05);
        CHECK(most > 1);                      // so neither no motion, nor twice of it, nor the other way would pass
    }
}

// Grass that only leans to one side stands still in a steady wind, and costs nothing: the size of its waves is what makes it go.
NXTEST(grass_without_waves) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    for (const float waves : {0.0f, 8.0f}) {
        Game g = swaying(own::Sway::Grass);
        g.hangs.extra[4] = waves;
        g.hangs.extra[5] = 0.5f;
        std::vector<std::array<float, 3>> px;
        for (int i = 0; i < 4; ++i) REQUIRE(r.frame(g.at(i, i == 0), how, nullptr, {}, true, {}, &px));
        CHECK_EQ(r.own.stats().swaying, waves != 0 ? static_cast<uint32_t>(g.things.size()) : 0u);
        float most = 0;
        for (const auto& [depth, x, y] : px)
            if (depth != 0) most = std::max(most, std::abs(x * kW));
        CHECK(waves != 0 ? most > 0.1f : most < 0.02f);
    }
}

// Plants that a person pushed rise again. The air stands still. At first both pictures have a push, then only the last one had.
Game plants(own::Sway sway) {
    Game g;
    g.things = {{0, -0.7f, -3, 1.2f, 1.2f, 0, 9}, {0, 0.7f, -3, 1.2f, 1.2f, 0, 60}};
    if (sway == own::Sway::Leaf) {                // each corner goes by its own place, so small squares stay side by side, and a way that is too long
        g.things.clear();                         // ends on another colour
        for (int y = 0; y < 10; ++y)
            for (int x = 0; x < 6; ++x) g.things.push_back({static_cast<float>(x) * 0.24f - 0.6f, static_cast<float>(y) * 0.24f - 1.08f, -3, 0.24f, 0.24f, 0, (x + y) % 2 ? 9u : 60u});
    }
    g.hangs.sway = sway;
    g.hangs.extra[8] = g.hangs.extra[12] = 1;   // how easily leaves give way, and grass is as large far away
    g.strength = 0;
    return g;
}
NXTEST(pushes_against_pictures) {
    for (const own::Sway sway : {own::Sway::Leaf, own::Sway::Grass})
        for (const int until : {13, 11}) {
            Game g = plants(sway);
            g.pushed = until;
            against_pictures(g, name_of(sway));
        }
}

// Something that comes into the picture was nowhere in the last one. That is not the same as standing still: only what was there has a past.
NXTEST(things_that_appear) {
    enum Kind { Props, Leaves, People };
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    for (const Kind kind : {Props, Leaves, People})
        for (const bool among : {true, false}) {      // people: others are there already
            Game g;
            g.things = {{-0.8f, 0, -3, 1, 1, 0, 9}, {0.8f, 0, -3, 1, 1, 0, 60}, {0, 100, -3, 1, 1, 0, 1}};
            g.things[1].from = 3;
            if (kind == Leaves) g.hangs = swaying(own::Sway::Leaf).hangs;
            if (kind == People) {
                g.people = true;
                g.things[1].dx = 1e-4f;               // what moves is a person here
                g.things[0].dx = among ? 1e-4f : 0;
            }
            std::vector<std::array<float, 3>> px;
            for (int i = 0; i < 6; ++i) {
                REQUIRE(r.frame(g.at(i, i == 0), how, nullptr, {}, true, {}, &px));
                size_t old = 0, fresh = 0, wrong = 0;
                for (size_t y = 0; y < kH; ++y)
                    for (size_t x = 0; x < kW; ++x) {
                        const auto& [depth, mx, my] = px[y * kW + x];
                        if (depth == 0) continue;
                        const bool its = x >= kW / 2;
                        ++(its ? fresh : old);
                        wrong += (its && i == 3) != (mx >= 2 && my >= 2);
                    }
                CHECK(old > 200);
                CHECK(i < 3 ? fresh == 0 : fresh > 200);
                CHECK_EQ(wrong, size_t{0});
            }
        }
    // An object that was there. Another of its meshes in the same place has a past, a mesh in another place has none.
    for (const uint32_t name : {own::mover_name(1, 1), own::mover_name(0, 76), own::mover_name(1, 76)}) {
        Game g;
        g.things = {{-0.8f, 0, -3, 1, 1, 0, 9}, {0.8f, 0, -3, 1, 1, 0, 60}};
        std::vector<std::array<float, 3>> px;
        for (int i = 0; i < 5; ++i) {
            own::FrameScene s = g.at(i, i == 0);
            auto world = std::make_shared<own::Scene>(*s.world);
            CHECK_EQ(world->instances[1].mover, own::mover_name(0, 1));
            if (i >= 3) world->instances[1].mover = name;
            s.world = world;
            REQUIRE(r.frame(s, how, nullptr, {}, true, {}, &px));
            size_t wrong = 0, its = 0;
            for (size_t k = 0; k < px.size(); ++k) {
                const auto& [depth, x, y] = px[k];
                if (depth == 0) continue;
                const bool right = k % kW >= kW / 2;
                its += right;
                if (right && i == 3 && own::place_of(name) != 1) wrong += x < 2 || y < 2;
                else wrong += std::abs(x) + std::abs(y) >= 1e-3f;
            }
            CHECK(its > 200);
            CHECK_EQ(wrong, size_t{0});
        }
    }
}

// The next frame finds each frame's pushes again, whichever copy they are in, and nothing is drawn when neither had any.
NXTEST(pushes_come_and_go) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    Game g = plants(own::Sway::Grass);
    std::vector<std::array<float, 3>> px;
    const auto moves = [&](int i, int until) {
        g.pushed = until;
        CHECK(r.frame(g.at(i), how, nullptr, {}, true, {}, &px));
        float most = 0;
        for (const auto& [depth, x, y] : px)
            if (depth != 0) most = std::max({most, std::abs(x * kW), std::abs(y * kH)});
        return most;
    };
    CHECK(moves(0, 0) == 0);
    for (int i = 1; i < 30; ++i) {
        const bool here = i % 10 < 6, before = i % 10 != 0 && i % 10 < 7;   // pushed in this frame, in this one or the last
        const float most = moves(i, here ? i + 1 + i % 2 : 0);
        CHECK(before || here ? most > 0.5f : most < 0.02f);
        CHECK_EQ(r.own.stats().swaying, before || here ? 2u : 0u);
    }
}

// Far grass is a card that turns to the camera. While the camera looks around in its place, each point of a card keeps its height and its way from
// the card's middle, as the camera sees them.
NXTEST(cards_turn_with_the_camera) {
    Rig r;
    REQUIRE(r.make());
    own::Smoothing how = taau();
    how.guides = true;
    Game g;
    g.things = {{-0.7f, 0, -3, 1, 1.4f, 0, 9}, {0.7f, 0.2f, -3, 1, 1.4f, 0, 60}};
    g.hangs.sway = own::Sway::Grass;
    g.hangs.extra[12] = g.hangs.extra[13] = 1;
    g.strength = 0;
    std::vector<std::array<float, 3>> px;
    REQUIRE(r.frame(g.at(0), how));
    g.turn = 0.25f;
    REQUIRE(r.frame(g.at(1), how, nullptr, {}, true, {}, &px));
    CHECK(!r.own.guides()->fresh);
    CHECK_EQ(r.own.stats().swaying, 2u);
    const double c = std::cos(0.25), n = std::sin(0.25), f = 2, aspect = static_cast<double>(kW) / kH;
    double off = 0, fixed = 0;                // how far the motion is from that of a card, and of a thing that does not turn
    size_t seen = 0;
    for (size_t y = 0; y < kH; ++y)
        for (size_t x = 0; x < kW; ++x) {
            const auto& [depth, mx, my] = px[y * kW + x];
            if (depth == 0) continue;
            ++seen;
            const double sx = ((static_cast<double>(x) + 0.5) / kW * 2 - 1) * aspect / f, sy = (1 - (static_cast<double>(y) + 0.5) / kH * 2) / f;
            // The card's middle in the camera's space, now and before, and the point's way from it. Which of the two it is: the nearer one.
            double best = 1e9, other = 0;
            for (const Thing& t : g.things) {
                const double px0 = t.x, pz = t.z, now_x = c * px0 + n * pz, now_d = n * px0 - c * pz, a = sx * now_d - now_x;
                if (std::abs(a) > 0.55) continue;
                const double was = (px0 + a) / -pz, was_y = sy * now_d / -pz;
                const double error = std::hypot(((was - sx) * f / aspect / 2 - mx) * kW, (-(was_y - sy) * f / 2 - my) * kH);
                if (error >= best) continue;
                best = error;
                // A thing that stands still: the point of the world that is seen there.
                const double wx = px0 + a * c, wz = pz + a * n;
                other = std::hypot(((wx / -wz - sx) * f / aspect / 2 - mx) * kW, (-(sy * now_d / -wz - sy) * f / 2 - my) * kH);
            }
            off = std::max(off, best);
            fixed = std::max(fixed, other);
        }
    std::printf("      off by %.3f pixels, from a thing that stands still by %.3f\n", off, fixed);
    CHECK(seen > 500);
    CHECK(off < 0.15);
    CHECK(fixed > 0.5);
}

// The picture of what sways is about as good as that of what moves. Leaves bow from the middle of each tile up and grass turns round its
// foot: that changes their shape too, and an old picture helps less there. Things whose motion is not known are some three times worse than without a history (things_that_move).
NXTEST(things_in_the_wind) {
    for (const own::Sway sway : {own::Sway::Cloth, own::Sway::Leaf, own::Sway::Grass})
        for (const uint32_t part : {1u, 2u}) {
            Game g = swaying(sway);
            if (sway == own::Sway::Grass) g.hangs.extra[4] = 2;   // 15 degrees. With 8 it is up to 45, and each frame's shape is another one
            const Result r = play(g, taau(part), 32);
            REQUIRE(r.ok);
            tell(name_of(sway), r);
            CHECK_EQ(r.stats.swaying, static_cast<uint32_t>(g.things.size()));
            CHECK(r.smooth.mean < r.alone.mean * (sway != own::Sway::Cloth ? 0.85 : part == 1 ? 0.6 : 0.7));
        }
}

NXTEST(brighter_than_white) {
    // The linear picture of an HDR display, smoothed: what is above white stays there.
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->exposure.fixed = 12;
    e->bloom.strength = 0;
    own::Output out;
    out.encoding = own::Output::Encoding::Linear;
    out.peak = 4;
    out.gain = 0.25f;                         // so that the test's 8 bits can show it
    Game g;
    g.effects = e;
    g.things = {{0, 0, -10, 6, 5, 0, 9}};
    Rig r;
    REQUIRE(r.make());
    Pixels hard, smooth;
    REQUIRE(r.frame(g.at(0), {}, &hard, {}, true, out));
    for (int i = 1; i < 40; ++i) REQUIRE(r.frame(g.at(i), taau(2), i == 39 ? &smooth : nullptr, {}, true, out));
    int brightest = 0;
    for (const auto& [x, y] : {std::pair{kW / 2, kH / 2}, {kW / 2 + 10, kH / 2 - 8}, {2u, 2u}})
        for (size_t c = 0; c < 3; ++c) {
            const int a = hard[(size_t{y} * kW + x) * 4 + c], b = smooth[(size_t{y} * kW + x) * 4 + c];
            brightest = std::max(brightest, a);
            CHECK(std::abs(a - b) <= 1);
        }
    std::printf("      brightest %.2f times white\n", brightest / 255.0 / 0.25);
    CHECK(brightest > 255 / 4 * 3 / 2);
}

// A small lamp, as bright as white, on a black wall, as candles are at night: its light is still there after the smoothing. How much there is, is measured
// in the picture drawn kFine times as large. The curve and the rim take some: ours keeps 0.76, 0.86 and 0.93 of it for the three, and as much of a red one.
// Lamps of less than a drawn pixel are not here: in most frames no pixel finds them, and then the history of them goes. Without effects 1 is shown as white;
// the second time it is 4, and the lamp is as much brighter. Once the exposure is a measured one, which only the graphics card knows. It is 1 as well. The last ones
// stand on ground that is not quite black, with something lit close by, and before a lit wall, where a lamp keeps only what the pass of the game's own picture leaves it.
NXTEST(small_lights_keep_their_light) {
    float white = 1;
    bool red = false;
    float ground = 0;
    const auto shine = [&](own::FrameScene s, bool on) {
        auto w = std::make_shared<own::Scene>(*s.world);
        w->materials.resize(3);
        for (own::Material& m : w->materials) {
            m.blend = own::Blend::Tint;                                        // by black
            m.layers[0].color = 1;
        }
        for (uint32_t i = 0; i < 3; ++i) w->materials[i].id = i;
        for (int i = 0; i < 3; ++i) w->materials[0].glow[i] = white * ground, w->materials[2].glow[i] = white * 0.06f;
        for (int i = 0; on && i < 3; ++i) w->materials[1].glow[i] = white * (red ? i == 0 : 1 - 0.3f * static_cast<float>(i));
        for (size_t i = 0; i < w->instances.size(); ++i) w->instances[i].material_index = static_cast<uint32_t>(i);
        s.world = std::move(w);
        return s;
    };
    const auto sum = [](const Pixels& a, const Pixels& b, uint32_t scale) {
        double all = 0;
        for (size_t i = 0; i < a.size(); ++i) all += i % 4 == 3 ? 0 : light(a[i]) - light(b[i]);
        return all / (scale * scale);
    };
    for (const auto& [width, stays, shown_as_white, measured, is_red, on, beside] :
         {std::tuple{1.5f, 0.72, 1.0f, false, false, 0.0f, false}, {3.0f, 0.83, 1.0f, false, false, 0.0f, false}, {6.0f, 0.9, 1.0f, false, false, 0.0f, false}, {1.5f, 0.72, 4.0f, false, false, 0.0f, false},
          {3.0f, 0.83, 4.0f, false, false, 0.0f, false}, {1.5f, 0.72, 4.0f, true, false, 0.0f, false}, {1.5f, 0.72, 4.0f, false, true, 0.0f, false}, {3.0f, 0.83, 4.0f, false, true, 0.0f, false},
          {1.5f, 0.72, 4.0f, false, false, 0.006f, false}, {1.5f, 0.64, 4.0f, false, false, 0.006f, true}, {1.5f, 0.64, 4.0f, false, false, 0.015f, true}, {1.5f, 0.25, 4.0f, false, false, 0.04f, false}}) {   // drawn pixels, which are two of the picture's
        Game g;
        red = is_red;
        ground = on;
        white = shown_as_white;
        if (white != 1) {
            auto e = std::make_shared<own::Effects>();
            e->exposure.automatic = measured;
            e->exposure.min_ev = e->exposure.max_ev = std::log2(own::kExposureAtZero / own::light_scale(nullptr));   // so that it is 1, whatever is measured
            e->bloom.strength = 0;
            e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = white, .wide = false};   // a straight line up to white
            g.effects = e;
        }
        const float size = width * 2 * kPixel;
        g.things = {{0, 0, -10, 40, 30, 0, 1}, {0.3f * kPixel, 0.4f * kPixel, -9.99f, size, size, 0.2f, 2}};
        if (beside) g.things.push_back({0.3f * kPixel + 0.5f * size + 5 * kPixel, 0.4f * kPixel, -9.98f, 8 * kPixel, 8 * kPixel, 0.2f, 3});   // something lit
        Pixels with, without;
        {
            Rig fine;                                                          // one at a time: they share the mesh
            REQUIRE(fine.make(kFine) && fine.textures());
            REQUIRE(fine.frame(shine(g.at(0), true), {}, &with) && fine.frame(shine(g.at(0), false), {}, &without));
        }
        const double there = sum(with, without, kFine);
        REQUIRE(there > 0);
        Rig r;
        REQUIRE(r.make() && r.textures());
        double least = 1e9, most = 0, mean = 0;
        REQUIRE(r.frame(shine(g.at(0), false), taau(2), &without));
        for (int i = 1; i < 72; ++i) {
            REQUIRE(r.frame(shine(g.at(i), true), taau(2), i >= 40 ? &with : nullptr));
            if (i < 40) continue;
            const double now = sum(with, without, 1);
            least = std::min(least, now), most = std::max(most, now), mean += now / 32;
        }
        std::printf("      %.2f pixels wide, white is %.0f%s%s, on %.3f%s: %.2f of its light, from %.2f to %.2f\n", width, white, measured ? ", measured" : "", red ? ", red" : "", on, beside ? " beside something lit" : "", mean / there, least / there, most / there);
        CHECK(mean > stays * there && mean < there);
    }
}

// The same on an HDR display that shows four times as much as white: a lamp that bright keeps its light as well.
NXTEST(small_lights_on_an_hdr_display) {
    constexpr float kPeak = 4;
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->exposure.min_ev = e->exposure.max_ev = std::log2(own::kExposureAtZero / own::light_scale(nullptr));   // it is 1
    e->bloom.strength = 0;
    e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = 1, .wide = false};             // a straight line
    own::Output out;
    out.encoding = own::Output::Encoding::Linear;
    out.peak = kPeak;
    out.gain = 1 / kPeak;                                                                                    // so that the test's 8 bits can show it
    const auto shine = [&](own::FrameScene s, bool on) {
        auto w = std::make_shared<own::Scene>(*s.world);
        w->materials.resize(2);
        for (uint32_t i = 0; i < 2; ++i) {
            w->materials[i].id = i;
            w->materials[i].blend = own::Blend::Tint;                          // by black
            w->materials[i].layers[0].color = 1;
            for (int k = 0; k < 3; ++k) w->materials[i].glow[k] = i && on ? kPeak : 0;
        }
        for (size_t i = 0; i < w->instances.size(); ++i) w->instances[i].material_index = static_cast<uint32_t>(i);
        s.world = std::move(w);
        return s;
    };
    const auto sum = [](const Pixels& a, const Pixels& b, uint32_t scale) {
        double all = 0;
        for (size_t i = 0; i < a.size(); ++i) all += i % 4 == 3 ? 0 : a[i] - b[i];
        return all / (scale * scale);
    };
    for (const auto& [width, stays] : {std::pair{1.5f, 0.6}, {3.0f, 0.75}}) {   // drawn pixels
        Game g;
        g.effects = e;
        const float size = width * 2 * kPixel;
        g.things = {{0, 0, -10, 40, 30, 0, 1}, {0.3f * kPixel, 0.4f * kPixel, -9.99f, size, size, 0.2f, 2}};
        Pixels with, without;
        {
            Rig fine;
            REQUIRE(fine.make(kFine) && fine.textures());
            REQUIRE(fine.frame(shine(g.at(0), true), {}, &with, {}, true, out) && fine.frame(shine(g.at(0), false), {}, &without, {}, true, out));
        }
        const double there = sum(with, without, kFine);
        REQUIRE(there > 0);
        Rig r;
        REQUIRE(r.make() && r.textures());
        double mean = 0;
        REQUIRE(r.frame(shine(g.at(0), false), taau(2), &without, {}, true, out));
        for (int i = 1; i < 72; ++i) {
            REQUIRE(r.frame(shine(g.at(i), true), taau(2), i >= 40 ? &with : nullptr, {}, true, out));
            if (i >= 40) mean += sum(with, without, 1) / 32;
        }
        std::printf("      %.2f pixels wide, %.0f times white: %.2f of its light\n", width, kPeak, mean / there);
        CHECK(mean > stays * there && mean < there * 1.02);
    }
}

NXTEST(no_trail) {
    // A tile crosses a free sky, two pixels a frame. Behind it the sky is as if it had never been there.
    for (const bool people : {false, true})
        for (const uint32_t part : {1u, 2u}) {
            Game g;
            g.people = people;
            g.things = {{0, -5, -10, 30, 3, 0, 9}, {-4, 0, -10, 2, 2, 0.3f, 60, 2 * kPixel}};
            const Result r = play(g, taau(part), 32);
            REQUIRE(r.ok);
            int most = 0;
            bool there = false;
            for (size_t x = 0; x < kW; ++x) {
                const uint8_t *p = &r.picture[(size_t{kH / 2} * kW + x) * 4], *sky = &r.picture[(size_t{4} * kW + 4) * 4], *f = &r.fine[(size_t{kH / 2} * kW + x) * 4];
                const auto off = [&](const uint8_t* q) { return std::max({std::abs(q[0] - sky[0]), std::abs(q[1] - sky[1]), std::abs(q[2] - sky[2])}); };
                if (off(f) > 1) break;            // the tile's edge
                if (x + 4 < kW && off(f + 4 * 4) > 1) { there = true; break; }
                most = std::max(most, off(p));
            }
            CHECK(there);
            CHECK(most <= 1);
        }
}

PFN_vkCreatePipelineLayout g_layouts = nullptr;
int g_refused = 0;
VkResult VKAPI_PTR no_exposed(VkDevice d, const VkPipelineLayoutCreateInfo* i, const VkAllocationCallbacks* a, VkPipelineLayout* out) {
    if (i->pushConstantRangeCount == 1 && i->pPushConstantRanges[0].size == 116 && i->pPushConstantRanges[0].stageFlags == VK_SHADER_STAGE_COMPUTE_BIT) {
        ++g_refused;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return g_layouts(d, i, a, out);
}
struct Deny {                                 // a new device brings its own functions: only after Rig::make
    Deny() { g_refused = 0; }
    ~Deny() { now(false); }
    void now(bool on) {
        if (on && vkCreatePipelineLayout != no_exposed) g_layouts = std::exchange(vkCreatePipelineLayout, no_exposed);
        if (!on && vkCreatePipelineLayout == no_exposed) vkCreatePipelineLayout = g_layouts;
    }
};

// A column goes up fast before an uneven wall. It has one colour, so that only its way tells that it moves. The wall right beside it does not go along: it is
// clearly closer to what it is without the column than with the pass that gives it the column's way and keeps as much of the old picture as elsewhere.
NXTEST(ground_beside_stays) {
    constexpr int kRows = 48, kColumns = 5, kFrames = 40, kFrom = 32;
    constexpr float kTile = 4, kFast = 9;             // pixels
    Deny deny;
    for (const uint32_t part : {1u, 2u}) {
        double plain = 0;
        for (const bool exposed : {false, true}) {
            std::vector<Pixels> with, without;
            for (const bool there : {true, false}) {
                Game g;
                for (int i = 0; i < kRows * kColumns; ++i)
                    g.things.push_back({(static_cast<float>(i % kColumns) - 0.5f * (kColumns - 1)) * 12 * kPixel, (static_cast<float>(i / kColumns) - 0.5f * (kRows - 1)) * kTile * kPixel, -10,
                                        12 * kPixel, kTile * kPixel, 0, 1});
                g.things.push_back({there ? 0.0f : 100.0f, 0, -9.9f, 16 * kPixel, 2000 * kPixel, 0, 2, 0, kFast * kPixel});
                Rig r;
                REQUIRE(r.make() && r.textures());
                deny.now(!exposed);
                for (int i = 0; i < kFrames; ++i) {
                    own::FrameScene s = g.at(i);
                    auto w = std::make_shared<own::Scene>(*s.world);
                    w->materials.resize(6);
                    for (size_t m = 0; m < 6; ++m) {
                        w->materials[m].id = static_cast<uint32_t>(m);
                        w->materials[m].blend = own::Blend::Tint;                   // by black: they shine by themselves
                        w->materials[m].layers[0].color = 1;
                        for (float& c : w->materials[m].glow) c = m == 5 ? 0.02f : 0.1f + 0.15f * static_cast<float>(m);
                    }
                    for (size_t k = 0; k < w->instances.size(); ++k)
                        w->instances[k].material_index = k + 1 == w->instances.size() ? 5 : (static_cast<uint32_t>(k / kColumns) * 2654435761u >> 16) % 5;
                    s.world = std::move(w);
                    Pixels px;
                    REQUIRE(r.frame(s, taau(part), i >= kFrom ? &px : nullptr));
                    if (i >= kFrom) (there ? with : without).push_back(std::move(px));
                }
            }
            CHECK_EQ(g_refused, exposed ? 0 : 2);
            g_refused = 0;
            deny.now(false);
            double off = 0, uneven = 0, column = 0;
            for (size_t i = 0; i < with.size(); ++i)
                for (size_t y = 24; y < kH - 24; ++y) {
                    const auto at = [&](const std::vector<Pixels>& p, size_t x, size_t row) { return static_cast<double>(p[i][(row * kW + x) * 4 + 1]); };
                    for (size_t x : {size_t{kW / 2 - 8 - 1 - part}, size_t{kW / 2 + 8 + part}}) {
                        off += std::abs(at(with, x, y) - at(without, x, y));
                        uneven += std::abs(at(without, x, y) - at(without, x, y + 4));
                    }
                    column += std::abs(at(with, kW / 2, y) - at(without, kW / 2, y));
                }
            std::printf("      1 of %u, %s: off by %.0f %% of what the wall is uneven\n", part, exposed ? "ours" : "plain", 100 * off / uneven);
            CHECK(column > uneven / 4);                   // it is there
            if (exposed) CHECK(off < 0.85 * plain * uneven);
            else plain = off / uneven;
        }
    }
}

// Somebody leaves a dark wall that is not even, two pixels a frame. Where they were it is as soon as dark as with the pass that bends its curve around the
// wall itself. All of it lies close to black on a curve around white, so the history may not be judged by that. The second time one of ten tiles is 4 to 10 times
// as bright as the others and in another colour, as wet stones or leaves are, and still dark for the eye: there is no lamp there whose light would be kept.
NXTEST(no_trail_in_the_dark) {
    constexpr float kWhite = 30, kTile = 4;           // pixels
    constexpr int kFrames = 48, kFrom = 30, kRows = 10, kColumns = 30;
    constexpr int kLags[] = {1, 10, 20};              // frames since they left
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->bloom.strength = 0;
    e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = kWhite, .wide = false};
    Deny deny;
    for (const bool speckled : {false, true})
    for (const uint32_t part : {1u, 2u}) {
        double plain[std::size(kLags)] = {};
        for (const bool exposed : {false, true}) {
            std::vector<Pixels> with, without;
            for (const bool there : {true, false}) {
                Game g;
                g.effects = e;
                for (int i = 0; i < kRows * kColumns; ++i)
                    g.things.push_back({(static_cast<float>(i % kColumns) - 0.5f * (kColumns - 1)) * kTile * kPixel, (static_cast<float>(i / kColumns) - 0.5f * (kRows - 1)) * kTile * kPixel, -10,
                                        kTile * kPixel, kTile * kPixel, 0, 1});
                g.things.push_back({-48 * kPixel, there ? 0.0f : 100.0f, -9.9f, 12 * kPixel, 24 * kPixel, 0, 2, 2 * kPixel});
                Rig r;
                REQUIRE(r.make() && r.textures());
                deny.now(!exposed);
                for (int i = 0; i < kFrames; ++i) {
                    own::FrameScene s = g.at(i);
                    auto w = std::make_shared<own::Scene>(*s.world);
                    w->materials.resize(11);
                    for (size_t m = 0; m < 11; ++m) {
                        w->materials[m].id = static_cast<uint32_t>(m);
                        w->materials[m].blend = own::Blend::Tint;                   // by black: they shine by themselves
                        w->materials[m].layers[0].color = 1;
                        constexpr float kSpots[4][3] = {{0.3f, 0.2f, 0.12f}, {0.12f, 0.08f, 0.04f}, {0.05f, 0.12f, 0.03f}, {0.15f, 0.17f, 0.2f}};
                        for (int j = 0; j < 3; ++j)
                            w->materials[m].glow[j] = kWhite * (m >= 7 && speckled ? kSpots[m - 7][j] : m < 7 ? (speckled ? 0.014f : 0.024f) + 0.002f * static_cast<float>(m) : 0.1f);
                    }
                    for (size_t k = 0; k < w->instances.size(); ++k) {
                        const auto n = static_cast<uint32_t>(k);
                        w->instances[k].material_index = k + 1 == w->instances.size() ? 7 : speckled && (n * 2654435761u >> 16) % 10 == 0 ? 8 + n % 3 : (n * 5 + n / 7 * 3) % 7;
                    }
                    s.world = std::move(w);
                    Pixels px;
                    REQUIRE(r.frame(s, taau(part), i >= kFrom ? &px : nullptr));
                    if (i >= kFrom) (there ? with : without).push_back(std::move(px));
                }
            }
            CHECK_EQ(g_refused, exposed ? 0 : 2);
            g_refused = 0;
            deny.now(false);
            for (size_t n = 0; n < std::size(kLags); ++n) {
                const int lag = kLags[n];
                double a = 0, b = 0, before = 0;
                for (int i = kFrom; i < kFrames; ++i) {
                    const int edge = static_cast<int>(kW) / 2 - 48 - 6 + 2 * (i - lag);   // their left side then
                    for (int y = -8; y < 8; ++y)
                        for (int x = edge - 2; x < edge; ++x) {
                            const size_t p = (static_cast<size_t>(static_cast<int>(kH) / 2 + y) * kW + static_cast<size_t>(x)) * 4 + 1;
                            for (size_t j = p - 1; j < p + 2; ++j)
                                a += std::abs(light(with[static_cast<size_t>(i - kFrom)][j]) - light(without[static_cast<size_t>(i - kFrom)][j])) / 3;
                            b += light(without[static_cast<size_t>(i - kFrom)][p]);
                            before += light(with[static_cast<size_t>(i - kFrom)][p + 4 * size_t{8 + 2 * static_cast<size_t>(lag)}]);   // it is them
                        }
                }
                const double off = a / b;
                std::printf("      %s, 1 of %u, %s, %d frames after: off by %.1f %%, they are %.1f times as bright\n", speckled ? "with bright spots" : "uneven", part, exposed ? "ours" : "plain", lag, 100 * off, before / b);
                CHECK(before > 2.5 * b);
                if (exposed) CHECK(off < plain[n] + (speckled ? 0.03 : 0.01));
                else plain[n] = off;
            }
        }
    }
}

// By day: somebody leaves shade with flecks of sun on it, or leaves with the sky between them, two pixels a frame. What is as bright as white there is no lamp. Where
// they were it is as soon as it should be as with the pass that bends its curve around the neighbours' mean, whether they are darker than the shade or brighter. The same
// for a face between lamps at night. Not for somebody nearly as bright as a lamp there: the light that is kept beside a lamp can be theirs.
NXTEST(no_trail_by_day) {
    constexpr float kWhite = 30;
    constexpr int kFrames = 48, kFrom = 30;
    constexpr int kLags[] = {3, 10, 20};              // frames since they left
    struct Case { const char* what; uint32_t part, tile, share; float least, most, bright, who[3]; uint32_t black = 0; };   // tile: in pixels. One of `share` is as bright as that, and one of so many as good as black. The colours are parts of white
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->bloom.strength = 0;
    e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = kWhite, .wide = false};
    Deny deny;
    for (const Case& c : {Case{"flecks, somebody dark", 1, 1, 10, 0.03f, 0.05f, 1, {0.01f, 0.01f, 0.01f}}, {"flecks, somebody dark", 2, 2, 10, 0.03f, 0.05f, 1, {0.01f, 0.01f, 0.01f}},
                          {"flecks, a face", 2, 2, 10, 0.03f, 0.05f, 1, {0.35f, 0.22f, 0.15f}}, {"flecks, somebody bright", 2, 2, 10, 0.03f, 0.05f, 1, {0.8f, 0.8f, 0.8f}},
                          {"lamps at night, a face", 2, 2, 10, 0.004f, 0.012f, 1, {0.1f, 0.06f, 0.04f}},
                          {"half as bright, somebody bright", 2, 2, 10, 0.03f, 0.05f, 0.5f, {0.8f, 0.8f, 0.8f}}, {"leaves, somebody bright", 1, 3, 4, 0.03f, 0.08f, 1, {0.8f, 0.8f, 0.8f}},
                          {"leaves, somebody bright", 2, 3, 4, 0.03f, 0.08f, 1, {0.8f, 0.8f, 0.8f}}, {"uneven ground, somebody dark", 2, 2, 0, 0.35f, 0.55f, 1, {0.05f, 0.05f, 0.05f}},
                          {"flecks and black, somebody bright", 2, 2, 10, 0.03f, 0.05f, 1, {0.8f, 0.8f, 0.8f}, 8}, {"leaves and black, somebody bright", 2, 3, 4, 0.03f, 0.08f, 1, {0.8f, 0.8f, 0.8f}, 8}}) {
        double plain[std::size(kLags)] = {};
        for (const bool exposed : {false, true}) {
            std::vector<Pixels> with, without;
            for (const bool there : {true, false}) {
                const int columns = 114 / static_cast<int>(c.tile), rows = 30 / static_cast<int>(c.tile);
                const float tile = static_cast<float>(c.tile) * kPixel;
                Game g;
                g.effects = e;
                for (int i = 0; i < rows * columns; ++i)
                    g.things.push_back({(static_cast<float>(i % columns) - 0.5f * static_cast<float>(columns - 1)) * tile, (static_cast<float>(i / columns) - 0.5f * static_cast<float>(rows - 1)) * tile, -10, tile, tile, 0, 1});
                g.things.push_back({-48 * kPixel, there ? 0.0f : 100.0f, -9.9f, 12 * kPixel, 24 * kPixel, 0, 2, 2 * kPixel});
                Rig r;
                REQUIRE(r.make() && r.textures());
                deny.now(!exposed);
                for (int i = 0; i < kFrames; ++i) {
                    own::FrameScene s = g.at(i);
                    auto w = std::make_shared<own::Scene>(*s.world);
                    w->materials.resize(8);
                    for (size_t m = 0; m < 8; ++m) {
                        w->materials[m].id = static_cast<uint32_t>(m);
                        w->materials[m].blend = own::Blend::Tint;                   // by black: they shine by themselves
                        w->materials[m].layers[0].color = 1;
                        for (size_t j = 0; j < 3; ++j) w->materials[m].glow[j] = kWhite * (m == 7 ? 0.004f : m == 6 ? c.who[j] : m == 5 ? c.bright : c.least + (c.most - c.least) * 0.25f * static_cast<float>(m));
                    }
                    for (size_t k = 0; k < w->instances.size(); ++k) {
                        const uint32_t n = static_cast<uint32_t>(k) * 2654435761u >> 16;
                        w->instances[k].material_index = k + 1 == w->instances.size() ? 6 : c.share && n % c.share == 0 ? 5 : c.black && n / 128 % c.black == 0 ? 7 : n / 16 % 5;
                    }
                    s.world = std::move(w);
                    Pixels px;
                    REQUIRE(r.frame(s, taau(c.part), i >= kFrom ? &px : nullptr));
                    if (i >= kFrom) (there ? with : without).push_back(std::move(px));
                }
            }
            CHECK_EQ(g_refused, exposed ? 0 : 2);
            g_refused = 0;
            deny.now(false);
            for (size_t n = 0; n < std::size(kLags); ++n) {
                double off = 0;                       // of 255
                size_t points = 0;
                for (int i = kFrom; i < kFrames; ++i) {
                    const int edge = static_cast<int>(kW) / 2 - 48 - 6 + 2 * (i - kLags[n]);   // their left side then
                    if (edge < static_cast<int>(kW) / 2 - 54) continue;                        // the ground begins there
                    for (int y = -8; y < 8; ++y)
                        for (int x = edge - 2; x < edge; ++x) {
                            const size_t p = (static_cast<size_t>(static_cast<int>(kH) / 2 + y) * kW + static_cast<size_t>(x)) * 4;
                            for (size_t j = p; j < p + 3; ++j) off += std::abs(with[static_cast<size_t>(i - kFrom)][j] - without[static_cast<size_t>(i - kFrom)][j]) / 3.0;
                            ++points;
                        }
                }
                off /= static_cast<double>(points);
                std::printf("      %s, 1 of %u, %s, %d frames after: off by %.1f\n", c.what, c.part, exposed ? "ours" : "plain", kLags[n], off);
                if (exposed) CHECK(off < 1.1 * plain[n] + 0.7);
                else plain[n] = off;
            }
        }
    }
}

// Nothing moves and the camera stands still: the picture stays as calm as with the pass that bends its curve around the neighbours' mean. First dark ground with small
// hard points on it, two of the picture's pixels wide, 4 to 10 times as bright as the ground and still dark for the eye. Then small lamps on black, dim ones and red ones.
NXTEST(calm_while_nothing_moves) {
    constexpr float kWhite = 30, kTile = 2;           // pixels
    constexpr int kFrames = 97, kFrom = 64, kRows = 36, kColumns = 48;
    struct Case { const char* what; uint32_t part; float wide, color[3]; double mean, worst; };   // wide: of a lamp, in drawn pixels. 0: the ground. How much more than plain
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->bloom.strength = 0;
    e->tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = kWhite, .wide = false};
    Deny deny;
    for (const Case& c : {Case{"dark ground", 1, 0, {}, 0.05, 0.5}, {"dark ground", 2, 0, {}, 0.05, 0.5}, {"a red lamp, 0.6 of white", 2, 3, {0.6f, 0, 0}, 0.1, 1}, {"a red lamp", 2, 1.5f, {1, 0, 0}, 0, 0},
                          {"a dim lamp", 2, 3, {0.3f, 0.21f, 0.12f}, 0, 0}, {"a dim lamp", 2, 2, {0.3f, 0.21f, 0.12f}, 0, 0}, {"a lamp, 0.6 of white", 2, 3, {0.6f, 0.42f, 0.24f}, 0, 0}}) {
        double plain[2] = {};
        for (const bool exposed : {false, true}) {
            Game g;
            g.effects = e;
            if (c.wide == 0) {
                for (int i = 0; i < kRows * kColumns; ++i)
                    g.things.push_back({(static_cast<float>(i % kColumns) - 0.5f * (kColumns - 1)) * kTile * kPixel, (static_cast<float>(i / kColumns) - 0.5f * (kRows - 1)) * kTile * kPixel, -10,
                                        kTile * kPixel, kTile * kPixel, 0, 1});
            } else {
                g.things = {{0, 0, -10, 40, 30, 0, 1}, {0.3f * kPixel, 0.4f * kPixel, -9.99f, c.wide * 2 * kPixel, c.wide * 2 * kPixel, 0.2f, 2}};
            }
            Rig r;
            REQUIRE(r.make() && r.textures());
            deny.now(!exposed);
            Pixels px, before;
            std::vector<double> steps;                // of a pixel from one picture to the next, of 255
            for (int i = 0; i < kFrames; ++i) {
                own::FrameScene s = g.at(i);
                auto w = std::make_shared<own::Scene>(*s.world);
                w->materials.resize(5);
                for (size_t m = 0; m < 5; ++m) {
                    w->materials[m].id = static_cast<uint32_t>(m);
                    w->materials[m].blend = own::Blend::Tint;                       // by black: they shine by themselves
                    w->materials[m].layers[0].color = 1;
                    constexpr float kSpots[4][3] = {{0.01f, 0.01f, 0.01f}, {0.1f, 0.066f, 0.04f}, {0.04f, 0.1f, 0.03f}, {0.05f, 0.057f, 0.066f}};
                    for (size_t j = 0; j < 3; ++j) w->materials[m].glow[j] = kWhite * (m == 4 ? 0 : c.wide == 0 ? kSpots[m][j] : c.color[j]);
                }
                for (size_t k = 0; k < w->instances.size(); ++k) {
                    const auto n = static_cast<uint32_t>(k);
                    w->instances[k].material_index = c.wide != 0 ? (k ? 0 : 4) : (n * 2654435761u >> 16) % 10 == 0 ? 1 + n % 3 : 0;
                }
                s.world = std::move(w);
                std::swap(px, before);
                REQUIRE(r.frame(s, taau(c.part), i >= kFrom ? &px : nullptr));
                if (i <= kFrom) continue;
                const int half_w = c.wide == 0 ? kColumns - 4 : 8, half_h = c.wide == 0 ? kRows - 4 : 8;
                for (int y = static_cast<int>(kH) / 2 - half_h; y < static_cast<int>(kH) / 2 + half_h; ++y)
                    for (int x = static_cast<int>(kW) / 2 - half_w; x < static_cast<int>(kW) / 2 + half_w; ++x) {
                        const size_t p = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4;
                        int most = 0;
                        for (size_t j = p; j < p + 3; ++j) most = std::max(most, std::abs(px[j] - before[j]));
                        steps.push_back(most);
                    }
            }
            CHECK_EQ(g_refused, exposed ? 0 : 1);
            g_refused = 0;
            deny.now(false);
            std::ranges::sort(steps, std::greater());
            double mean = 0, worst = 0;               // of the hundredth part that changes most
            for (const double v : steps) mean += v / static_cast<double>(steps.size());
            for (size_t i = 0; i < steps.size() / 100; ++i) worst += steps[i] / static_cast<double>(steps.size() / 100);
            std::printf("      %s, %.1f wide, 1 of %u, %s: changes by %.2f, the worst hundredth by %.1f, one by %.0f\n", c.what, c.wide, c.part, exposed ? "ours" : "plain", mean, worst, steps[0]);
            if (exposed) CHECK(mean < plain[0] + c.mean && worst < plain[1] + c.worst);
            else plain[0] = mean, plain[1] = worst;
        }
    }
}

// The pass that is told the exposure is only for this renderer: the game's own way does without it, and here the plain one takes its place.
NXTEST(without_the_exposed_pass) {
    Deny deny;
    {
        Rig r;
        REQUIRE(r.make());
        deny.now(true);
        extras::Taau* t = extras::Taau::get(*r.dev);
        REQUIRE(t);
        CHECK_EQ(g_refused, 0);
        CHECK(!t->exposed() && !t->exposed());
        CHECK_EQ(g_refused, 1);
        deny.now(false);
    }
    Rig r;
    REQUIRE(r.make());
    Game g = street();
    Pixels px, alone;
    deny.now(true);
    for (int i = 0; i < 24; ++i) REQUIRE(r.frame(g.at(i), taau(2), i == 23 ? &px : nullptr));
    CHECK(r.own.stats().smoothed && !r.own.stats().fresh);
    CHECK_EQ(g_refused, 2);
    REQUIRE(r.frame(g.at(23, true), taau(2), &alone));
    CHECK(difference(px, alone).mean > 0.5);          // it has a history
}

// One that has come to rest or is held in its place faces the way it went, however small its emitter is, also when our smoothing asks how fast it goes.
NXTEST(small_emitters_keep_their_way) {
    for (const Backend by : {Backend::Taau, Backend::Bilinear})
        for (const float momentum : {1.0f, 0.0f})
            for (const float scale : {1.0f, 0.05f, 0.001f}) {
                Rig r;
                REQUIRE(r.make() && r.textures());
                const auto kind = std::make_shared<own::ParticleKind>();
                kind->look.blend = own::ParticleBlend::Add;
                kind->look.facing = own::ParticleFacing::Velocity;
                kind->look.pictures = 1;
                kind->map[0] = 1;
                kind->moves = true;
                kind->drag = 0;                       // once by its speed, then it rests
                Game g = wall();
                g.jitters = false;
                Pixels px, without;
                for (int i = 0; i < 5; ++i) {
                    auto effects = std::make_shared<own::Effects>();
                    effects->exposure.automatic = false;
                    effects->bloom.strength = 0;
                    auto p = std::make_shared<own::Particles>();
                    p->kinds = {kind};
                    p->particles.push_back({{-0.5f * momentum / scale, 0, -5 / scale}, 1000, {0.5f / scale, 0, 0}, 0, {0.5f, 2, 1}, momentum, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                    own::ParticleEmitter& e = p->emitters.emplace_back();
                    e.count = 1;
                    e.step = 1;
                    e.time = static_cast<float>(3 + i);
                    for (int k = 0; k < 3; ++k) e.axes[static_cast<size_t>(5 * k)] = scale;
                    const float colour[4] = {30, 30, 30, 1};
                    std::copy_n(colour, 4, e.color[0]);
                    if (i < 4) effects->particles = std::move(p);
                    g.effects = std::move(effects);
                    own::Smoothing how = taau();
                    how.upscaler = by;
                    REQUIRE(r.frame(g.at(0, i == 4), how, i == 3 ? &px : i == 4 ? &without : nullptr));
                }
                const auto bright = [&](uint32_t x, uint32_t y) { const size_t p = (size_t{y} * kW + x) * 4 + 1; return px[p] > 250 && px[p] >= without[p]; };
                int along = 0, up = 0;
                for (uint32_t d = 0; d < 13; ++d) {
                    along += bright(kW / 2 - 13 + 2 * d, kH / 2);
                    up += bright(kW / 2, kH / 2 - 13 + 2 * d);
                }
                std::printf("      momentum %.0f, scale %.3f: %d of 13 along its way, %d across\n", momentum, scale, along, up);
                CHECK(along == 13 && up < 6);
            }
}

NXTEST(fog_at_half_size) {
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = false;
    e->bloom.strength = 0;
    e->fog.ramp = {{100, 200, 400}, {100, 200, 400}};
    e->fog.start = 4;
    e->fog.end = 14;
    e->fog.curve = {{0, 0, 0}, {0.3f, 0, 0}, {0.6f, 0, 0}, {0.6f, 0, 0}};
    Game g = street();
    const Result clear = play(g, taau(2), 60);
    g.effects = e;
    const Result r = play(g, taau(2), 60);
    REQUIRE(r.ok && clear.ok);
    tell("fog", r);
    CHECK(difference(r.fine, clear.fine).mean > 5);
    CHECK(r.smooth.mean < r.alone.mean * 0.7);
}

// Where only the smoothing wants the fog early, the exposure is measured before the fog as well: black fog makes the picture darker, and the eye does not get
// used to it.
NXTEST(measured_before_the_fog) {
    auto clear = std::make_shared<own::Effects>();
    clear->exposure.brighter_speed = clear->exposure.darker_speed = 1e6f;   // no way to go: it is the frame's own
    clear->bloom.strength = 0;
    auto fog = std::make_shared<own::Effects>(*clear);
    fog->fog.ramp = {{0, 0, 0}, {0, 0, 0}};
    fog->fog.end = 1;
    fog->fog.curve = {{0.5f, 0, 0}, {0.5f, 0, 0}};         // half of everything
    double mean[2] = {};
    for (int k = 0; k < 2; ++k) {
        Rig r;
        REQUIRE(r.make());
        Game g = wall(-kPixel, kPixel);
        g.effects = k ? fog : clear;
        Pixels px;
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(g.at(i), taau(2), &px));
        CHECK(r.own.stats().smoothed);
        for (size_t i = 0; i < px.size(); i += 4) mean[k] += std::pow(px[i + 1] / 255.0, 2.2);
    }
    CHECK(mean[0] > 0);
    CHECK(mean[1] > mean[0] * 0.3 && mean[1] < mean[0] * 0.85);   // the curve for bright light keeps it from being half
}

NXTEST(starts_anew) {
    Rig r;
    REQUIRE(r.make());
    Game here = street(), empty;
    empty.things = {{0, -4, -10, 30, 4, 0, 9}};       // a floor under a free sky
    const auto fresh = [&] {                          // and it says why
        const own::Stats& s = r.own.stats();
        CHECK_EQ(s.fresh, s.restart != own::Restart::None);
        return s.smoothed && s.fresh;
    };
    const auto why = [&](own::Restart e) { return fresh() && r.own.stats().restart == e; };
    Pixels px, sky;
    int i = 0;
    const auto run = [&](Game& g, int n) {
        bool ok = true;
        for (int k = 0; k < n; ++k) ok = r.frame(g.at(i++), taau(2)) && ok;
        return ok;
    };
    REQUIRE(r.frame(empty.at(0), {}, &sky));
    REQUIRE(run(here, 1));
    CHECK(why(own::Restart::First));
    REQUIRE(run(here, 20));
    CHECK(!fresh());
    const auto top_is_sky = [&] {
        int most = 0;
        for (size_t k = 0; k < size_t{kW} * 4 * (kH / 3); ++k)
            if (k % 4 != 3) most = std::max(most, std::abs(px[k] - sky[k % 4]));
        return most <= 1;
    };
    // The game says so. Its last camera is the one we drew last, so nothing else tells.
    std::memcpy(empty.last, here.last, sizeof here.last);
    empty.any = true;
    REQUIRE(r.frame(empty.at(i++, true), taau(2), &px));
    CHECK(why(own::Restart::Cut));
    CHECK(top_is_sky());
    REQUIRE(run(empty, 1));
    CHECK(!fresh());
    // It has no earlier pictures of the view, or had none in a frame that was not shown.
    for (int kind = 0; kind < 2; ++kind) {
        own::FrameScene s = empty.at(i++);
        auto world = std::make_shared<own::Scene>(*s.world);
        world->anew = kind == 0;
        s.missed.anew = kind == 1;
        s.world = world;
        REQUIRE(r.frame(s, taau(2)));
        CHECK(why(own::Restart::Anew));
    }
    // Another view: its last camera is not the one we drew last.
    REQUIRE(run(here, 20));
    empty.pan[0] = 0.1f;
    empty.at(0);
    REQUIRE(r.frame(empty.at(1), taau(2), &px));
    CHECK(why(own::Restart::View));
    CHECK(top_is_sky());
    // A frame of the game that we did not draw, with a moving camera.
    here.pan[0] = 0.01f;
    REQUIRE(run(here, 3));
    CHECK(!fresh());
    here.at(i++);
    REQUIRE(run(here, 1));
    CHECK(fresh());
    REQUIRE(run(here, 1));
    CHECK(!fresh());
    // The commands of a frame never ran.
    r.own.discard();
    REQUIRE(run(here, 1));
    CHECK(why(own::Restart::Dropped));
    REQUIRE(run(here, 1));
    CHECK(!fresh());
    // A frame without smoothing, another size to draw at, another picture size, and another upscaler.
    REQUIRE(r.frame(here.at(i++), {}));
    CHECK(!r.own.stats().smoothed);
    REQUIRE(run(here, 1));
    CHECK(why(own::Restart::First));
    REQUIRE(run(here, 1));
    REQUIRE(r.frame(here.at(i++), taau(1)));
    CHECK(why(own::Restart::Size));
    REQUIRE(r.frame(here.at(i++), taau(1)));
    CHECK(!fresh());
    REQUIRE(r.frame(here.at(i++), taau(1), nullptr, {kW + 32, kH}));
    CHECK(why(own::Restart::Size));
    own::Smoothing plain = taau(2);
    plain.upscaler = Backend::Bilinear;
    for (int k = 0; k < 2; ++k) REQUIRE(r.frame(here.at(i++), plain));
    CHECK_EQ(static_cast<int>(r.own.upscaler()), static_cast<int>(Backend::Bilinear));
    REQUIRE(run(here, 1));
    CHECK(why(own::Restart::Upscaler));
    CHECK_EQ(static_cast<int>(r.own.upscaler()), static_cast<int>(Backend::Taau));
}

// Cameras elsewhere in the game: cuts nobody tells of, fast turns, zooms, two views in turn, and pictures of others in between.
NXTEST(cameras) {
    Rig r;
    REQUIRE(r.make());
    Game here = street();
    int i = 0;
    const auto run = [&](Game& g, const own::Smoothing& s = taau(2)) {
        CHECK(r.frame(g.at(i++), s));
        return r.own.stats().restart;
    };
    CHECK(run(here) == own::Restart::First);
    // It turns fast, but most of what it sees was there: the history stays.
    for (int k = 0; k < 4; ++k) {
        here.turn += 0.2f;
        CHECK(run(here) == own::Restart::None);
    }
    here.turn += 3;
    CHECK(run(here) == own::Restart::Away);
    CHECK(run(here) == own::Restart::None);
    here.turn = 0;
    CHECK(run(here) == own::Restart::Away);
    // A zoom can be followed like any other camera.
    for (const float zoom : {1.5f, 3.0f, 1.0f}) {
        here.zoom = zoom;
        CHECK(run(here) == own::Restart::None);
    }
    // A lens shifted so far that the camera's axis is outside of the picture: standing still, moving, turning, and jumping.
    here.shift[0] = 1.6f;
    here.shift[1] = -1.3f;
    here.at(i - 1);
    CHECK(run(here) == own::Restart::View);
    for (int k = 0; k < 3; ++k) CHECK(run(here) == own::Restart::None);
    for (int k = 0; k < 3; ++k) {
        here.turn += 0.1f;
        CHECK(run(here) == own::Restart::None);
    }
    here.turn += 3;
    CHECK(run(here) == own::Restart::Away);
    here.turn = 0;
    here.pan[0] = 0.01f;
    run(here);
    for (int k = 0; k < 3; ++k) CHECK(run(here) == own::Restart::None);
    here.pan[0] = here.shift[0] = here.shift[1] = 0;
    here.at(i - 1);
    run(here);
    // Its way shows in the numbers for the log.
    here.pan[0] = 0.5f;
    here.at(i - 1);
    CHECK(run(here) == own::Restart::View);
    CHECK(run(here) == own::Restart::None);
    CHECK(std::abs(r.own.stats().step - 0.5f) < 0.01f);
    // Others' pictures came in between. The camera stood still, so nothing else tells.
    here.pan[0] = 0;
    run(here);
    own::Smoothing late = taau(2);
    late.pause = true;
    CHECK(run(here, late) == own::Restart::Pause);
    CHECK(r.own.stats().fresh);
    CHECK(run(here) == own::Restart::None);
    // Two views in turn: neither ever gets the other's history.
    Game there = street();
    there.pan[0] = 0.02f;
    there.at(i);                              // its own last camera, nobody else's
    for (int k = 0; k < 6; ++k) CHECK(run(k & 1 ? here : there) == own::Restart::View);
}

// One camera of which the game says in every picture that it is another one, to leave out the motion blur: what is smoothed goes on, and nothing trails.
NXTEST(a_camera_that_always_says_it_is_another) {
    Rig r;
    REQUIRE(r.make());
    Game here = street();
    auto open = std::make_shared<own::Effects>();
    open->shutter.open = 1.0f / 60;
    here.effects = open;
    int i = 0;
    const auto run = [&](bool unblurred) {
        own::FrameScene s = here.at(i++);
        auto world = std::make_shared<own::Scene>(*s.world);
        world->unblurred = unblurred;
        s.world = world;
        CHECK_EQ(own::Blurs::trails(s), !unblurred);
        CHECK(r.frame(s, taau(2)));
        return r.own.stats().restart;
    };
    CHECK(run(true) == own::Restart::First);
    for (int k = 0; k < 5; ++k) CHECK(run(true) == own::Restart::None);
    for (int k = 0; k < 3; ++k) {
        here.turn += 0.1f;
        CHECK(run(true) == own::Restart::None);
    }
    for (int k = 0; k < 3; ++k) CHECK(run(false) == own::Restart::None);
}

// A frame in two calls (Renderer::scene, finish) is the frame that record makes, also from two command buffers.
NXTEST(two_calls) {
    auto fog = std::make_shared<own::Effects>();
    fog->exposure.automatic = false;
    fog->exposure.fixed = 1.5f;
    fog->fog.ramp = {{100, 200, 400}, {100, 200, 400}};
    fog->fog.start = 4;
    fog->fog.end = 14;
    fog->fog.curve = {{0, 0, 0}, {0.3f, 0, 0}, {0.6f, 0, 0}, {0.6f, 0, 0}};
    for (const bool top_first : {true, false})
        for (const bool foggy : {false, true})
            for (const own::Smoothing& how : {own::Smoothing{}, taau(2)}) {
                std::vector<Pixels> made[3];
                for (const Rig::Calls calls : {Rig::Calls::One, Rig::Calls::Two, Rig::Calls::TwoBuffers}) {
                    Rig r;
                    REQUIRE(r.make());
                    r.calls = calls;
                    Game g = wall(-kPixel, kPixel);
                    g.pan[0] = 0.5f * kPixel;
                    if (foggy) g.effects = fog;
                    for (int i = 0; i < 7; ++i) {
                        REQUIRE(r.frame(g.at(i), how, &made[static_cast<int>(calls)].emplace_back(), {}, top_first));
                        CHECK_EQ(r.own.stats().fresh, i == 0 && r.own.stats().smoothed);
                    }
                }
                for (const size_t two : {1u, 2u})
                    for (size_t i = 0; i < made[0].size(); ++i) {
                        // Without smoothing record puts the fog on in its last step, which rounds once less.
                        if (foggy && how.upscaler == Backend::Unknown) CHECK(difference(made[0][i], made[two][i]).most <= 1);
                        else CHECK(made[0][i] == made[two][i]);
                    }
            }
}

// Others draw a red box into the middle, on the colour and the depth.
void box(VkCommandBuffer cb, const own::Between& b, float red, bool near = true) {   // near: it is before all else
    const auto turn = [&](const Image& i, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 m = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
        m.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        m.oldLayout = from;
        m.newLayout = to;
        m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        m.image = i.image;
        m.subresourceRange = {aspect, 0, 1, 0, 1};
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &m;
        vkCmdPipelineBarrier2(cb, &di);
    };
    constexpr VkImageLayout kDraw = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
    turn(*b.color, VK_IMAGE_ASPECT_COLOR_BIT, b.kLayout, kDraw);
    turn(*b.depth, VK_IMAGE_ASPECT_DEPTH_BIT, b.kLayout, kDraw);
    VkRenderingAttachmentInfo a[2] = {{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
    a[0].imageView = b.color->view;
    a[1].imageView = b.depth->view;
    for (VkRenderingAttachmentInfo& i : a) {
        i.imageLayout = kDraw;
        i.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        i.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = b.area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a[0];
    ri.pDepthAttachment = &a[1];
    vkCmdBeginRendering(cb, &ri);
    VkClearAttachment c[2] = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}}, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}}};
    c[0].clearValue.color = {{red, 0, 0, 1}};
    c[1].clearValue.depthStencil = {kNear / 2, 0};
    const VkExtent2D e = b.area.extent;
    const VkClearRect rect = {{{static_cast<int32_t>(e.width / 4), static_cast<int32_t>(e.height / 4)}, {e.width / 2, e.height / 2}}, 0, 1};
    vkCmdClearAttachments(cb, near ? 2 : 1, c, 1, &rect);
    vkCmdEndRendering(cb);
    turn(*b.color, VK_IMAGE_ASPECT_COLOR_BIT, kDraw, b.kLayout);
    turn(*b.depth, VK_IMAGE_ASPECT_DEPTH_BIT, kDraw, b.kLayout);
}

void red_box(VkCommandBuffer cb, const own::Between& b) { box(cb, b, 1); }

NXTEST(drawn_in_between) {
    auto measured = std::make_shared<own::Effects>(), fixed = std::make_shared<own::Effects>();
    fixed->exposure.automatic = false;
    fixed->exposure.fixed = 2;
    fixed->tone.wide = false;                 // red stays red
    for (const bool top_first : {true, false})
        for (const uint32_t part : {1u, 2u}) {
            Rig r;
            REQUIRE(r.make());
            r.calls = Rig::Calls::TwoBuffers;
            own::Between seen;
            uint32_t drawn = part;
            own::Smoothing how = taau(part);
            how.guides = true;
            r.between = [&](VkCommandBuffer cb, const own::Between& b) {
                seen = b;
                CHECK(b.color->extent.width == kW / drawn && b.color->extent.height == kH / drawn && b.depth->extent.width == kW / drawn);
                red_box(cb, b);
            };
            Game g = street();
            g.effects = fixed;
            Pixels px;
            std::vector<std::array<float, 3>> guides;
            for (int i = 0; i < 6; ++i) {
                REQUIRE(r.frame(g.at(i), how, &px, {}, top_first, {}, &guides));
                CHECK_EQ(seen.exposure, 2.0f);
                CHECK(!seen.exposure_buffer);
                CHECK_EQ(seen.top_first, top_first);
                REQUIRE(r.own.guides());
                CHECK(seen.jitter[0] == r.own.guides()->jitter[0] && seen.jitter[1] == r.own.guides()->jitter[1]);
                CHECK(seen.jitter[0] != 0 || seen.jitter[1] != 0);
                CHECK(std::abs(seen.game_jitter[0] * part - (0.3f - 0.17f * static_cast<float>(i % 4))) < 1e-4f);
                CHECK(std::abs(seen.game_jitter[1] * part - (top_first ? -1 : 1) * (0.2f - 0.21f * static_cast<float>(i % 3))) < 1e-4f);
            }
            CHECK(!r.own.stats().fresh);
            const uint8_t* middle = &px[(size_t{kH / 2} * kW + kW / 2) * 4];
            CHECK(middle[0] > 200 && middle[1] < 10 && middle[2] < 10);
            const size_t w = kW / part, h = kH / part;                   // the depth goes on from theirs
            CHECK(std::abs(guides[h / 2 * w + w / 2][0] - kNear / 2) < 1e-6f);
            // Measured on the picture, before anything else is drawn on it.
            g.effects = measured;
            REQUIRE(r.frame(g.at(6, true), how, nullptr, {}, top_first));
            CHECK(seen.exposure == 0 && seen.exposure_buffer);
            REQUIRE(r.frame(g.at(7), how, nullptr, {}, top_first));
            CHECK(seen.exposure == 0 && seen.exposure_buffer);
            // Without smoothing the depth is there too, and nothing is moved.
            g.effects = nullptr;
            drawn = 1;
            REQUIRE(r.frame(g.at(8), {}, &px, {}, top_first));
            CHECK(seen.jitter[0] == 0 && seen.jitter[1] == 0);
            CHECK(px[(size_t{kH / 2} * kW + kW / 2) * 4 + 1] < 10);
        }
}

// The scene's alpha tells our own smoothing which light runs over what stands behind it (shaders/running.glsl). A standing camera and one that only turns
// give a standing glow nothing, a flying one and one whose texture slides give all of their light, and what is laid over them takes its part away.
NXTEST(light_that_runs) {
    struct Case {
        const char* name;
        float flies, slides, turn, over;      // pixels a frame, both; radians a frame; how much a standing one before it covers
        float least, most;                    // of its light that runs
        Backend chosen = Backend::Taau;
        float momentum = 1;                   // a factor for how far it flies
        float light = 0.5f;
        enum { Alone, Placed, Copied, OneEnded, Slanted, Shorter, Rests, Passed, Far, Cut, Tells, CoverTells, Hot } how = Alone;   // where the game puts it; made anew for each picture; one before it in the list ends; its shape;
                                              // its last step is a tenth of the ones before; it went once and is drawn as long as that; the camera goes past it; far
                                              // from the middle of the world, with the game's jitter in the camera; it is one that may take light, so it is cut at 0 after; it has a motion of its own; what covers it has;
                                              // it is drawn before hot air bends the scene
    };
    constexpr Case kCases[] = {{"stands", 0, 0, 0, 0, 0, 0},           {"stands, the camera turns", 0, 0, 0.03f, 0, 0, 0.02f}, {"flies", 3, 0, 0, 0, 0.97f, 1.03f},
                               {"slides", 0, 3, 0, 0, 0.97f, 1.03f},   {"flies, the camera turns", 3, 0, 0.03f, 0, 0.97f, 1.03f}, {"slides a little", 0, 0.05f, 0, 0, 0, 0.1f},
                               {"flies, half covered", 3, 0, 0, 0.5f, 0.97f, 1.03f}, {"flies, all covered", 3, 0, 0, 1, 0, 0.01f}, {"flies, for others", 3, 0, 0, 0, 0, 0, Backend::Bilinear},
                               {"flies, but is held", 3, 0, 0, 0, 0, 0, Backend::Taau, 0},     {"flies slowly, but is pushed", 0.1f, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 30},
                               {"flies, DLSS is chosen and cannot run", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Dlss},
                               {"flies, very bright", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 200},
                               {"flies, put there", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Placed}, {"put there, but is held", 3, 0, 0, 0, 0, 0, Backend::Taau, 0, 0.5f, Case::Placed},
                               {"flies slowly, put there, but is pushed", 0.1f, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 30, 0.5f, Case::Placed},
                               {"flies, a copy", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Copied},
                               {"slides a little, one like it ended", 0, 0.05f, 0, 0, 0, 0.1f, Backend::Taau, 1, 0.5f, Case::OneEnded},
                               {"slides, slanted", 0, 1.05f, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Slanted},
                               {"flies, its steps get short", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Shorter}, {"has come to rest, as long as its way", 3, 0, 0, 0, 0, 0, Backend::Taau, 1, 0.5f, Case::Rests},
                               {"stands, the camera goes past", 0, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Passed}, {"stands, half covered", 0, 0, 0, 0.5f, 0, 0},
                               {"stands, far away", 0, 0, 0, 0, 0, 0, Backend::Taau, 1, 0.5f, Case::Far},
                               {"creeps", 0.01f, 0, 0, 0, 0, 0},
                               {"flies, and is cut at 0", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Cut}, {"flies, is cut at 0, half covered", 3, 0, 0, 0.5f, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Cut},
                               {"stands, and is cut at 0", 0, 0, 0, 0, 0, 0, Backend::Taau, 1, 0.5f, Case::Cut},
                               {"flies, with a motion of its own", 3, 0, 0, 0, 0, 0, Backend::Taau, 1, 0.5f, Case::Tells}, {"slides, with a motion of its own", 0, 3, 0, 0, 0, 0, Backend::Taau, 1, 0.5f, Case::Tells},
                               {"flies, half covered by one with a motion of its own", 3, 0, 0, 0.5f, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::CoverTells},
                               {"flies in hot air", 3, 0, 0, 0, 0.97f, 1.03f, Backend::Taau, 1, 0.5f, Case::Hot}};
    constexpr float kMostRuns = 15;           // of light. More counts as so much
    struct Beside {
        Beside() { (void)own::start_reading([](own::Reading&) {}), own::finish_readings(false); }   // so that the thread is there
        ~Beside() { own::particles_beside_for_test = false, own::stop_readings(); }
    } beside;
    for (const uint32_t which : {1u, 2u, 3u})
        for (const Case& k : kCases) {
            own::particles_beside_for_test = which == 2;   // then the thread that reads places them
            const bool longer = which == 3;            // the shader for all looks, which draws those with two tones, here twice the same one
            const uint32_t part = longer ? 1 : which;
            if (longer && (std::max(k.flies, k.slides) != 3 || k.turn != 0 || k.chosen != Backend::Taau || k.momentum != 1 || k.light != 0.5f || (k.how != Case::Alone && k.how != Case::Cut))) continue;
            Rig r;
            REQUIRE(r.make() && r.textures());
            r.calls = Rig::Calls::TwoBuffers;
            StandIn broken(*r.dev);
            broken.runs = false;
            // The middle of the scene as it is before the smoothing.
            Buffer back;
            REQUIRE(r.dev->create_buffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &back, "smooth test point") == VK_SUCCESS);
            const uint32_t w = kW / part, h = kH / part;
            r.between = [&](VkCommandBuffer cb, const own::Between& b) {
                own::image_barrier(cb, b.color->image, VK_IMAGE_ASPECT_COLOR_BIT, own::Between::kLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                   VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                VkBufferImageCopy c[2] = {};
                for (VkBufferImageCopy& i : c) {
                    i.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    i.imageExtent = {1, 1, 1};
                }
                c[0].imageOffset = {static_cast<int32_t>(w / 2), static_cast<int32_t>(h / 2), 0};
                c[1].imageOffset = {1, 1, 0};              // nothing of the effect is there
                c[1].bufferOffset = 32;
                vkCmdCopyImageToBuffer(cb, b.color->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 2, c);
                own::image_barrier(cb, b.color->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, own::Between::kLayout, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            };
            // The wall is 10 away and the glow 5, so a pixel is half as wide there. It adds its light, the one before it covers.
            const float pixel = kPixel * 0.5f * static_cast<float>(part);
            uint32_t telling = 0, drawn = 0, plain = 0;   // draws of the last picture that say how much of their light runs, all, those by the short shader
            const auto light_at = [&](bool with, std::array<float, 8>& out) {
                Game g = wall();
                g.jitters = k.how == Case::Far;
                const float away[3] = {k.how == Case::Far ? 613.7f : 0, k.how == Case::Far ? 42.3f : 0, k.how == Case::Far ? -387.9f : 0};
                std::copy_n(away, 3, g.away);
                // The same two in every frame, as from a file. New ones would be another effect, and nobody knows its time before.
                const auto glow = std::make_shared<own::ParticleKind>(), cover = std::make_shared<own::ParticleKind>();
                if (longer)
                    for (const auto& kind : {glow, cover}) {
                        kind->look.flags |= own::ParticleLook::kTwoTone;
                        std::fill_n(kind->look.low, 3, 1.0f);
                        std::fill_n(kind->look.tint, 3, 1.0f);
                    }
                for (int i = 0; i < 4; ++i) {
                    g.turn = k.turn * static_cast<float>(i);
                    g.pan[0] = k.how == Case::Passed ? 3 * kPixel : 0;
                    auto effects = std::make_shared<own::Effects>();
                    effects->exposure.automatic = false;
                    if (k.how == Case::Hot) effects->haze.amount = 1e-6f, effects->haze.range = 1;   // too little to move the point that is read
                    auto p = std::make_shared<own::Particles>();
                    glow->look.blend = own::ParticleBlend::Add;
                    glow->look.pictures = 1;
                    glow->map[0] = 1;
                    glow->moves = k.how != Case::Placed;
                    if (k.how == Case::Cut) glow->look.more |= own::ParticleLook::kTakesLight;
                    if (k.how == Case::Tells) glow->look.more |= own::ParticleLook::kTellsMotion;
                    if (k.how == Case::CoverTells) cover->look.more |= own::ParticleLook::kTellsMotion;
                    if (k.how == Case::Slanted) glow->look.facing = own::ParticleFacing::PlaneXY;
                    if (k.how == Case::Rests) glow->look.facing = own::ParticleFacing::Velocity, glow->look.stretch = 1, glow->drag = 0;
                    glow->look.picture[0].shift_speed[0] = k.slides * pixel / 2;   // it is 2 wide
                    p->kinds = {glow, cover};
                    if (k.how == Case::Copied) {
                        auto copy = std::make_shared<own::ParticleKind>(*glow);
                        copy->copy_of = glow;
                        p->kinds[0] = std::move(copy);
                    }
                    const float at = 3.0f - static_cast<float>(i);                 // in the last frame it is in the middle
                    const float from = k.how == Case::Placed ? -at : k.how == Case::Rests ? -1.0f : -3.0f;
                    p->particles.push_back({{from * k.flies * k.momentum * pixel, 0, -5}, 1000, {k.flies * pixel, 0, 0}, 0, {2, 2, 1}, k.momentum, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                    for (int j = 0; j < 3; ++j) p->particles[0].place[j] += away[j];
                    p->particles.push_back({{0, 0, -4}, 1000, {0, 0, 0}, 0, {2, 2, 1}, 1, {0, 0, 0, 0}, {0, 0, 0}, own::kNoAxes});
                    if (k.how == Case::OneEnded && with && i < 3) {                // older by far, and dark
                        own::ParticleEmitter& e = p->emitters.emplace_back();
                        e.count = 1;
                        e.step = 0.5f;
                        std::fill_n(e.color[0], 3, 0.0f);
                    }
                    for (uint32_t n = 0; n < 2; ++n) {
                        if (n ? k.over == 0 : !with) continue;
                        own::ParticleEmitter& e = p->emitters.emplace_back();
                        e.kind = n;
                        e.first = n;
                        e.count = 1;
                        e.time = 3 - at;
                        if (k.how == Case::Shorter) e.time = 2.9f - at, e.step = i < 3 ? 1.0f : 0.1f;
                        if (k.how == Case::Rests) e.time = 3 + e.time, e.step = 1;
                        if (k.how == Case::OneEnded) e.step = 0.5f;
                        if (k.how == Case::Hot) e.pass = own::ParticlePass::Early;
                        if (k.how == Case::Slanted) e.axes[1] = 1;             // what is higher is farther to the right
                        const float colour[4] = {n ? 0.0f : k.light, n ? 0.0f : k.light, n ? 0.0f : k.light, n ? k.over : 1.0f};
                        std::copy_n(colour, 4, e.color[0]);
                    }
                    effects->particles = std::move(p);
                    g.effects = std::move(effects);
                    own::Smoothing how = taau(part);
                    how.upscaler = k.chosen;
                    how.stand_in = &broken;
                    if (!r.frame(g.at(i), how)) return false;
                }
                telling = r.own.stats().running_draws;
                drawn = r.own.stats().draws;
                plain = r.own.stats().plain_draws;
                CHECK_EQ(r.own.stats().beside, which == 2 ? 1u : 0u);
                r.dev->wait_idle();
                r.dev->invalidate_buffer(back);
                const auto* halves = static_cast<const uint16_t*>(back.mapped);
                for (int j = 0; j < 4; ++j) out[j] = half(halves[j]), out[4 + j] = half(halves[16 + j]);
                return true;
            };
            std::array<float, 8> with, without;
            REQUIRE(light_at(true, with));
            // What stands still, or nearly so, is drawn as without all this. What covers something that runs takes its part away.
            const bool runs = k.chosen != Backend::Bilinear && k.how != Case::OneEnded && k.how != Case::Tells && (k.how == Case::Passed || k.slides > 0 || (k.flies * k.momentum > 0.05f && k.how != Case::Rests));
            CHECK_EQ(telling, !runs ? 0u : k.over > 0 ? 2u : 1u);
            if (!longer) CHECK(plain > 0);
            else CHECK_EQ(plain, 0u);
            const uint32_t all_drawn = drawn;
            REQUIRE(light_at(false, without));
            if (k.how == Case::Cut) CHECK_EQ(all_drawn, drawn + 2);   // the glow, and the cut after it
            CHECK_EQ(telling, 0u);
            const auto grey = [](const float* c) { return 0.25f * c[0] + 0.5f * c[1] + 0.25f * c[2]; };
            const float all = std::min(grey(with.data()) - grey(without.data()), kMostRuns), running = (with[3] - 1) / 1024;
            std::printf("      %s, 1 of %u: %.4f of its light %.4f runs\n", k.name, part, running, all);
            if (k.over < 1) CHECK(all > 0.05f);
            CHECK(running >= k.least * all - 1e-4f && running <= k.most * std::max(all, 0.05f) + 1e-4f);
            CHECK_EQ(with[7], 1.0f);
            CHECK_EQ(without[3], 1.0f);
            r.dev->wait_idle();
            r.dev->destroy_buffer(back);
        }
}

// Marks over the scene come after the trails, and also when there are none. Asked for and left empty, the stage changes nothing.
struct Mark : own::Part {
    bool wanted, red;
    int* drawn;
    Mark(bool w, bool r, int* d) : wanted(w), red(r), drawn(d) {}
    const char* name() const override { return "test mark"; }
    bool init(const own::Shared&) override { return true; }
    void shutdown() override {}
    bool in_marks_over(const own::Context&) const override { return wanted; }
    void draw(own::Context& c, own::Stage stage) override {
        if (stage != own::Stage::MarksOver) return;
        ++*drawn;
        CHECK(c.depth != VK_NULL_HANDLE);
        if (!red) return;
        VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
        a.clearValue.color = {{1, 0, 0, 1}};
        const VkExtent2D e = c.area.extent;
        const VkClearRect rect = {{{static_cast<int32_t>(e.width / 4), static_cast<int32_t>(e.height / 4)}, {e.width / 2, e.height / 2}}, 0, 1};
        vkCmdClearAttachments(c.cb, 1, &a, 1, &rect);
    }
};
NXTEST(marks_over) {
    auto effects = std::make_shared<own::Effects>();
    effects->exposure.automatic = false;
    effects->tone.wide = false;               // red stays red
    const own::Smoothing ways[] = {taau(1), taau(2), own::Smoothing{}};
    for (int i = 0; i < 6; ++i) {
        const own::Smoothing& how = ways[i / 2];
        const bool trails = i % 2 == 0;
        effects->shutter.open = trails ? 1.0f / 60 : 0;
        const auto last = [&](bool wanted, bool red, bool early) {
            Pixels px;
            int drawn = 0;
            Rig r;
            r.own.add(std::make_unique<Mark>(wanted, red, &drawn));
            if (!r.make()) return px;
            r.calls = Rig::Calls::Two;
            if (early)                        // the same box before the trails, and as far away as what is there
                r.between = [](VkCommandBuffer cb, const own::Between& b) { box(cb, b, 1, false); };
            Game g = street();
            g.pan[0] = kPixel * 6;
            g.effects = effects;
            for (int i = 0; i < 5; ++i)
                if (!r.frame(g.at(i), how, i == 4 ? &px : nullptr)) return Pixels{};
            CHECK_EQ(drawn, wanted ? 5 : 0);
            return px;
        };
        const Pixels without = last(false, false, false);
        REQUIRE(!without.empty());
        CHECK(last(true, false, false) == without);
        if (how.upscaler != Backend::Unknown) continue;
        const auto smeared = [](const Pixels& px) {   // points of the box that are not all red
            int n = 0;
            for (uint32_t y = kH / 4; y < kH * 3 / 4; ++y)
                for (uint32_t x = kW / 4; x < kW * 3 / 4; ++x) n += px[(size_t{y} * kW + x) * 4 + 1] > 5;
            return n;
        };
        const Pixels late = last(true, true, false);
        REQUIRE(!late.empty());
        CHECK_EQ(smeared(late), 0);
        if (!trails) continue;
        const Pixels early = last(false, false, true);
        REQUIRE(!early.empty());
        std::printf("      smeared points of a box: %d over the scene, %d before the trails\n", smeared(late), smeared(early));
        CHECK(smeared(early) > 0);
    }
}

// A part that keeps a picture of its own finds the last picture's camera, or none when this one does not go on from it. Also without smoothing.
struct Watch : own::Part {
    std::vector<float>* camera;
    explicit Watch(std::vector<float>* c) : camera(c) {}
    const char* name() const override { return "test watch"; }
    bool init(const own::Shared&) override { return true; }
    void shutdown() override {}
    void prepare(own::Context& c) override {
        if (c.previous_camera) camera->assign(c.previous_camera, c.previous_camera + 16);
        else camera->clear();
    }
    void draw(own::Context&, own::Stage) override {}
};
NXTEST(previous_camera) {
    for (const own::Smoothing& how : {own::Smoothing{}, taau(1), taau(2)}) {
        std::vector<float> got;
        Rig r;
        r.own.add(std::make_unique<Watch>(&got));
        REQUIRE(r.make());
        Game g = street();
        g.jitters = false;                        // so that the game's camera is the one without jitter
        g.pan[0] = kPixel;
        std::vector<float> last;
        const auto play_one = [&](own::FrameScene s, const own::Smoothing& with) {
            last.assign(g.last, g.last + 16);
            return r.frame(s, with);
        };
        const auto goes_on = [&](int i, const own::Smoothing& with, bool cut = false) {
            const std::vector<float> before = last;
            return play_one(g.at(i, cut), with) && got.size() == 16 && got == before;
        };
        CHECK(!goes_on(0, how) && got.empty());
        CHECK(goes_on(1, how) && goes_on(2, how));
        CHECK(!goes_on(3, how, true) && got.empty());       // a cut
        CHECK(goes_on(4, how));
        g.at(5);                                            // a frame of the game that we did not draw
        CHECK(!goes_on(6, how) && got.empty());
        CHECK(goes_on(7, how));
        r.own.discard();
        CHECK(!goes_on(8, how) && got.empty());
        CHECK(goes_on(9, how));
        // The smoothing is switched on: it has nothing to go on from, the camera has. At another size to draw at neither has.
        CHECK(goes_on(10, {}) == (how.upscaler == Backend::Unknown || how.render.width == kW));
        CHECK(goes_on(11, taau(1)));
        CHECK(r.own.stats().restart == own::Restart::First);
    }
}

// The second call does not come, or the first comes twice: the next picture is the one of a cut, with nothing of what was left.
NXTEST(left_unfinished) {
    const own::Smoothing how = taau(2);
    Pixels expected;
    {
        Rig r;
        REQUIRE(r.make());
        Game g = street();
        for (int i = 0; i < 9; ++i) REQUIRE(r.frame(g.at(i, i == 8), how, i == 8 ? &expected : nullptr));
    }
    enum Left { Never, NeverTwice, Again, Dropped };
    for (const Left left : {Never, NeverTwice, Again, Dropped}) {
        Rig r;
        REQUIRE(r.make());
        CHECK(!r.own.finish(VK_NULL_HANDLE));                                // there is nothing to finish
        r.calls = Rig::Calls::Two;
        Game g = street();
        int i = 0;
        const int whole = left == NeverTwice ? 6 : 7;
        while (i < whole) REQUIRE(r.frame(g.at(i++), how));
        CHECK(!r.own.stats().fresh);
        const auto open = [&](const FrameInfo& fi, uint32_t slot, int frame) {
            r.between = red_box;
            CHECK(r.scene(fi.cmd, slot, g.at(frame), how, r.size) != nullptr);
            r.between = {};
        };
        FrameInfo fi;
        while (left != Again && i < 8) {
            REQUIRE(r.rend->begin_frame(&fi));
            open(fi, fi.slot, i++);
            r.rend->end_frame();
        }
        if (left == Dropped) {
            r.own.discard();
            CHECK(!r.own.finish(VK_NULL_HANDLE));
        }
        Pixels px;
        if (left == Again) {                                                 // twice in one frame
            uint32_t w = 0, h = 0;
            REQUIRE(r.rend->begin_frame(&fi));
            r.rend->capture_next_frame(&px, &w, &h);
            open(fi, own::kSlots - 1, 7);
            CHECK(r.scene(fi.cmd, fi.slot, g.at(8), how, r.size) != nullptr);
            const VkImageView v = r.own.finish(fi.cmd);
            CHECK(v && !r.own.finish(VK_NULL_HANDLE));
            if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, r.size, nullptr, false);
            r.rend->end_frame();
        } else {
            REQUIRE(r.frame(g.at(8), how, &px));
        }
        CHECK(r.own.stats().fresh);
        CHECK(r.own.stats().restart == (left == Dropped ? own::Restart::Dropped : own::Restart::Unfinished));
        CHECK(px == expected);
        REQUIRE(r.frame(g.at(9), how));
        CHECK(!r.own.stats().fresh);
        REQUIRE(r.rend->begin_frame(&fi));                                   // and the renderer goes away with one that is open
        open(fi, fi.slot, 10);
        r.rend->end_frame();
    }
}

// The exposure is measured before others draw: something very bright of theirs does not make the rest darker, and the picture without it is the one
// that record makes.
// A scene that is never finished leaves nothing of its exposure: the next picture goes on from the last one that was shown.
NXTEST(exposure_of_an_unfinished_scene) {
    for (const bool by_light : {false, true}) {                              // measured on the graphics card, or known
        const auto of = [&](float speed, float brightness, uint32_t starts = 0) {
            auto e = std::make_shared<own::Effects>();
            e->bloom.strength = 0;
            e->exposure.starts = starts;
            e->exposure.brighter_speed = e->exposure.darker_speed = speed;
            e->exposure.by_light = by_light;
            if (!by_light) e->exposure.target = 0.4f / brightness;
            return e;
        };
        const auto light = [&](float brightness) {
            auto l = std::make_shared<own::Light>();
            for (float& v : l->sky_color) v = brightness;
            return l;
        };
        const auto frame = [&](Game& g, int i, bool bright, bool anew) {
            // The first picture is measured anew and then nothing changes, but the bright one is there at once.
            g.effects = of(bright ? 1e6f : 0.0f, bright ? 16.0f : 1.0f, anew);
            own::FrameScene s = g.at(i);
            if (by_light) s.light = light(bright ? 16.0f : 1.0f);
            return s;
        };
        enum Left { None, Bright, Twice, Anew };
        Pixels px[4];
        for (const Left left : {None, Bright, Twice, Anew}) {
            Rig r;
            REQUIRE(r.make());
            r.calls = Rig::Calls::Two;
            Game g = street();
            g.jitters = false;
            for (int i = 0; i < 4; ++i) REQUIRE(r.frame(frame(g, i, false, false), {}));
            for (int i = 0; i < (left == None ? 0 : left == Twice ? 2 : 1); ++i) {
                FrameInfo fi;
                REQUIRE(r.rend->begin_frame(&fi));
                own::FrameScene s = frame(g, 4 + i, true, left == Anew);
                if (left == Anew) {
                    auto e = std::make_shared<own::Effects>(*g.effects);
                    e->exposure.starts = 1;                                  // the game's own mark: a cut of the camera alone does not change the eye
                    s.effects = e;
                }
                CHECK(r.scene(fi.cmd, fi.slot, s, {}, r.size) != nullptr);
                r.rend->end_frame();
            }
            if (left == Anew) {                                              // the game's sign still counts: what comes is measured anew
                own::FrameScene s = frame(g, 6, false, false);
                if (by_light) s.light = light(16.0f);
                auto e = by_light ? std::make_shared<own::Effects>(*g.effects) : of(0.0f, 16.0f);
                e->exposure.starts = 1;
                s.effects = e;
                REQUIRE(r.frame(s, {}, &px[left]));
            } else {
                REQUIRE(r.frame(frame(g, 6, false, false), {}, &px[left]));
            }
        }
        CHECK_EQ(difference(px[None], px[Bright]).most, 0);
        CHECK_EQ(difference(px[None], px[Twice]).most, 0);
        std::printf("      told to begin anew before it: %.1f away\n", difference(px[None], px[Anew]).mean);
        CHECK(by_light || difference(px[None], px[Anew]).mean > 5);
    }
}

NXTEST(exposure_before_others) {
    auto measured = std::make_shared<own::Effects>();
    measured->exposure.brighter_speed = measured->exposure.darker_speed = 1e6f;   // no way to go: it is the frame's own
    measured->bloom.strength = 0;
    Pixels px[3];                             // record, two calls, two calls with a very bright box
    for (int k = 0; k < 3; ++k) {
        Rig r;
        REQUIRE(r.make());
        r.calls = k ? Rig::Calls::Two : Rig::Calls::One;
        if (k == 2) r.between = [](VkCommandBuffer cb, const own::Between& b) { box(cb, b, 1000); };
        Game g = street();
        g.effects = measured;
        for (int i = 0; i < 4; ++i) REQUIRE(r.frame(g.at(i), {}, &px[k]));
    }
    int most[2] = {};
    for (size_t y = 0; y < kH; ++y)
        for (size_t x = 0; x < kW; ++x) {
            if (x >= kW / 4 && x < kW * 3 / 4 && y >= kH / 4 && y < kH * 3 / 4) continue;
            for (size_t c = 0; c < 3; ++c)
                for (int k : {0, 1}) most[k] = std::max(most[k], std::abs(px[k][(y * kW + x) * 4 + c] - px[k + 1][(y * kW + x) * 4 + c]));
        }
    CHECK_EQ(most[0], 0);
    CHECK_EQ(most[1], 0);
    CHECK(px[2][(size_t{kH / 2} * kW + kW / 2) * 4] > 200);
}

// The passes alone, with made-up inputs: of the texels around a point the nearest tells which way it came. Each has a way of its own here, so the result says which was taken.
uint16_t to_half(float f) {                   // of what a half can hold
    uint32_t u;
    std::memcpy(&u, &f, 4);
    const uint32_t sign = u >> 16 & 0x8000;
    const float a = std::abs(f);
    if (a < 6.104e-5f) return static_cast<uint16_t>(sign | static_cast<uint32_t>(std::lround(a * 16777216.0f)));
    u = (u & 0x7fffffff) - (112u << 23) + 0x1000;
    return static_cast<uint16_t>(sign | u >> 13);
}
struct Inputs {
    Device& dev;
    std::vector<Image> images;
    Buffer data;
    bool ok = true;
    explicit Inputs(Device& d) : dev(d) {}
    ~Inputs() {
        dev.wait_idle();
        for (Image& i : images) dev.destroy_image(i);
        if (data) dev.destroy_buffer(data);
    }
    // In GENERAL layout, with these texels.
    VkImageView add(VkExtent2D size, VkFormat format, const void* texels, size_t bytes) {
        ImageDesc d;
        d.width = size.width;
        d.height = size.height;
        d.format = format;
        d.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (texels ? 0 : VK_IMAGE_USAGE_STORAGE_BIT);
        d.name = "smooth test input";
        Image image;
        Buffer from;
        ok = ok && dev.create_image(d, &image) == VK_SUCCESS;
        if (!ok) return VK_NULL_HANDLE;
        images.push_back(image);
        if (texels) {
            ok = dev.create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &from, "smooth test input") == VK_SUCCESS;
            if (!ok) return VK_NULL_HANDLE;
            std::memcpy(from.mapped, texels, bytes);
            dev.flush_buffer(from);
        }
        ok = dev.submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            if (!texels) return;
            const VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {size.width, size.height, 1}};
            vkCmdCopyBufferToImage(cb, from.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
        });
        if (from) dev.destroy_buffer(from);
        return image.view;
    }
    VkImageView floats(VkExtent2D size, VkFormat format, const std::vector<float>& v) { return add(size, format, v.data(), v.size() * 4); }
    VkImageView halves(VkExtent2D size, VkFormat format, const std::vector<float>& v) {
        std::vector<uint16_t> h(v.size());
        for (size_t i = 0; i < v.size(); ++i) h[i] = to_half(v[i]);
        return add(size, format, h.data(), h.size() * 2);
    }
    // Runs the pass and gives the last image added, of `numbers` halves a texel.
    std::vector<float> run(VkExtent2D size, uint32_t numbers, const std::function<void(VkCommandBuffer)>& pass) {
        const size_t n = size_t{size.width} * size.height * numbers;
        ok = ok && dev.create_buffer(n * 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &data, "smooth test result") == VK_SUCCESS &&
             dev.submit_once([&](VkCommandBuffer cb) {
                 pass(cb);
                 const VkImage image = images.back().image;
                 own::image_barrier(cb, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                 const VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {size.width, size.height, 1}};
                 vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, data.buffer, 1, &c);
             });
        if (!ok) return {};
        dev.invalidate_buffer(data);
        std::vector<float> v(n);
        for (size_t i = 0; i < n; ++i) v[i] = half(static_cast<const uint16_t*>(data.mapped)[i]);
        return v;
    }
};
struct Dice {
    uint32_t at = 1;
    float operator()() {                      // 0 to 1
        at = at * 1664525u + 1013904223u;
        return static_cast<float>(at >> 8) / 16777216.0f;
    }
};

// The built-in upscaler looks at nine, and takes the middle one where others are as near. Depths of few steps, so that this happens often. A texel's way leads to a
// place in the last picture where the history weighs what no other place's does, and that comes out as the alpha.
// Where its way and the middle one's differ by more than a pixel, the history weighs less, from two pixels on 1 at most, and this picture's points count by a wider curve.
NXTEST(the_upscaler_follows_the_nearest) {
    Rig r;
    REQUIRE(r.make());
    extras::Taau* const taau = extras::Taau::get(*r.dev);
    REQUIRE(taau && taau->exposed());
    constexpr VkExtent2D kOut = {72, 48};
    struct Case { VkExtent2D in; float jitter[2]; float steps, reach; };   // reach: the ways differ by up to so many pixels
    for (const Case& c : {Case{kOut, {0, 0}, 4, 0.95f}, {kOut, {0.31f, -0.27f}, 4, 0.95f}, {{48, 32}, {-0.4f, 0.22f}, 5, 0.95f}, {{41, 29}, {0.13f, 0.45f}, 1000, 0.95f},
                          {kOut, {0, 0}, 4, 4}, {{48, 32}, {-0.4f, 0.22f}, 5, 4}, {{41, 29}, {0.13f, 0.45f}, 1000, 4}}) {
        const size_t n = size_t{c.in.width} * c.in.height;
        Dice dice;
        std::vector<float> depth(n), motion(n * 2), color(n * 4, 0.5f), last(size_t{kOut.width} * kOut.height * 4, 0.5f);
        for (size_t i = 0; i < n; ++i) {
            depth[i] = std::floor(dice() * c.steps) / c.steps;
            motion[2 * i] = c.reach * dice() / static_cast<float>(kOut.width);
        }
        const auto weight = [](float x) {            // up and down by one from pixel to pixel, eight times each. x: across, a share of the last picture
            const float at = std::fmod(x * static_cast<float>(kOut.width) - 0.5f, 16.0f);
            return 1.0f + std::min(at, 16.0f - at);
        };
        for (size_t i = 0; i < last.size() / 4; ++i) last[4 * i + 3] = weight((static_cast<float>(i % kOut.width) + 0.5f) / static_cast<float>(kOut.width));
        Inputs in(*r.dev);
        Buffer exposure;
        REQUIRE(r.dev->create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryUse::Upload, &exposure, "smooth test exposure") == VK_SUCCESS);
        std::memset(exposure.mapped, 0, 16);
        r.dev->flush_buffer(exposure);
        extras::TaauFrame f;
        f.color = in.halves(c.in, VK_FORMAT_R16G16B16A16_SFLOAT, color);
        f.depth = in.floats(c.in, VK_FORMAT_R32_SFLOAT, depth);
        f.motion = in.floats(c.in, VK_FORMAT_R32G32_SFLOAT, motion);
        f.history_in = in.halves(kOut, VK_FORMAT_R16G16B16A16_SFLOAT, last);
        f.history_out = in.add(kOut, VK_FORMAT_R16G16B16A16_SFLOAT, nullptr, 0);
        f.color_layout = f.depth_layout = f.motion_layout = VK_IMAGE_LAYOUT_GENERAL;
        f.out = kOut;
        f.in_size[0] = static_cast<float>(c.in.width);
        f.in_size[1] = static_cast<float>(c.in.height);
        std::copy_n(c.jitter, 2, f.jitter);
        f.mv_scale[0] = f.mv_scale[1] = 1;
        f.depth_inverted = true;
        f.exposure_buffer = exposure.buffer;
        own::SlotSets sets;
        REQUIRE(sets.init(r.dev->device(), taau->exposed_set_layout(), {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 5}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, 1));
        const std::vector<float> out = in.run(kOut, 4, [&](VkCommandBuffer cb) { taau->record(cb, sets[0], f); });
        sets.shutdown(r.dev->device());
        r.dev->destroy_buffer(exposure);
        REQUIRE(in.ok && !out.empty());
        int wrong = 0, told = 0;              // told: the middle one or the one to its right would have come out otherwise
        for (int y = 0; y < static_cast<int>(kOut.height); ++y)
            for (int x = 0; x < static_cast<int>(kOut.width); ++x) {
                const float u[2] = {(static_cast<float>(x) + 0.5f) / static_cast<float>(kOut.width), (static_cast<float>(y) + 0.5f) / static_cast<float>(kOut.height)};
                const float q[2] = {u[0] * f.in_size[0] + c.jitter[0], u[1] * f.in_size[1] + c.jitter[1]};
                const int mx = static_cast<int>(std::floor(q[0])), my = static_cast<int>(std::floor(q[1]));
                const auto texel = [&](int dx, int dy) {
                    return static_cast<size_t>(std::clamp(my + dy, 0, static_cast<int>(c.in.height) - 1)) * c.in.width + static_cast<size_t>(std::clamp(mx + dx, 0, static_cast<int>(c.in.width) - 1));
                };
                size_t best = texel(0, 0);
                float far[9][2];              // the nine points' ways from the middle, squared, in the finished picture's pixels
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (depth[texel(dx, dy)] > depth[best]) best = texel(dx, dy);
                        const float ax = (static_cast<float>(mx + dx) + 0.5f - q[0]) * static_cast<float>(kOut.width) / f.in_size[0],
                                    ay = (static_cast<float>(my + dy) + 0.5f - q[1]) * static_cast<float>(kOut.height) / f.in_size[1];
                        const int at = (dy + 1) * 3 + dx + 1;
                        far[at][0] = ax * ax;
                        far[at][1] = ay * ay;
                    }
                const auto comes = [&](size_t i) {   // the alpha when that texel tells the way; less than 0: it leads out of the picture, none is kept
                    const float from = u[0] + motion[2 * i];
                    const float apart = std::clamp(std::abs(motion[2 * i] - motion[2 * texel(0, 0)]) * static_cast<float>(kOut.width) - 1, 0.0f, 1.0f);
                    const float beside = apart * apart * (3 - 2 * apart);
                    float own = 0, narrow[2];     // the weight of this picture's points: the largest of the nine
                    for (int k = 0; k < 2; ++k) {
                        const float scale = static_cast<float>(k ? kOut.height : kOut.width) / f.in_size[k];
                        narrow[k] = 2 + (std::min(2.0f, 1 / (scale * scale)) - 2) * beside;
                    }
                    for (const auto& p : far) own = std::max(own, std::exp(-narrow[0] * p[0] - narrow[1] * p[1]));
                    return from < 0 || from > 1 ? own : std::min(weight(std::clamp(from, 0.5f / static_cast<float>(kOut.width), 1 - 0.5f / static_cast<float>(kOut.width))), f.max_weight + (1 - f.max_weight) * beside) + own;
                };
                const float is = out[(static_cast<size_t>(y) * kOut.width + static_cast<size_t>(x)) * 4 + 3];
                wrong += std::abs(is - comes(best)) > 0.03f;
                told += std::abs(comes(texel(0, 0)) - comes(best)) > 0.06f || std::abs(comes(texel(1, 0)) - comes(best)) > 0.06f;
            }
        std::printf("      %u x %u, up to %.2f pixels apart: %d of %u points follow another than the nearest, %d would show it\n", c.in.width, c.in.height, c.reach, wrong, kOut.width * kOut.height, told);
        CHECK_EQ(wrong, 0);
        CHECK(told > static_cast<int>(kOut.width * kOut.height / 2));
    }
}

// The focus blur's softness of the last picture: sixteen are looked at, and the first of those as near tells the way. The whole step is worked out here as well.
NXTEST(the_softness_follows_the_nearest) {
    Rig r;
    REQUIRE(r.make());
    const VkDevice d = r.dev->device();
    constexpr VkExtent2D kSize = {43, 30};
    constexpr VkShaderStageFlags kC = VK_SHADER_STAGE_COMPUTE_BIT;
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    struct Push { float size, distance, scale, offset, shake[2], part[2], keep, apart; uint32_t across; };   // focus_soft.comp's
    VkDescriptorSetLayout set_layout = own::make_set_layout(d, {{0, kImage, 1, kC, nullptr}, {1, kImage, 1, kC, nullptr}, {2, kImage, 1, kC, nullptr},
                                                                {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, kC, nullptr}, {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, kC, nullptr}});
    const VkPushConstantRange range = {kC, 0, sizeof(Push)};
    VkPipelineLayout layout = own::make_pipeline_layout(d, {set_layout}, &range);
    VkShaderModule code = own::make_module(d, kFocusSoftComp, sizeof kFocusSoftComp);
    VkPipeline pipe = own::create_pipeline(d, layout, code, "smooth test: softness");
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler nearest = own::make_sampler(d, si);
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    VkSampler linear = own::make_sampler(d, si);
    CHECK(pipe && nearest && linear);
    struct Case { float shake[2], part[2], steps; };
    for (const Case& c : {Case{{0, 0}, {1, 1}, 6}, Case{{0.4f, -0.3f}, {1, 1}, 1000}, Case{{-0.25f, 0.45f}, {0.75f, 0.7f}, 6}}) {
        if (!pipe || !nearest || !linear) break;
        const int w = static_cast<int>(kSize.width), h = static_cast<int>(kSize.height), dw = static_cast<int>(static_cast<float>(w) * c.part[0]), dh = static_cast<int>(static_cast<float>(h) * c.part[1]);
        const size_t n = size_t{kSize.width} * kSize.height;
        Dice dice;
        std::vector<float> depth(n), motion(n * 2), last(n);
        for (size_t i = 0; i < n; ++i) {
            depth[i] = std::floor(dice() * c.steps) / c.steps;
            const float x = (static_cast<float>(i % kSize.width) + 0.5f) / static_cast<float>(w);
            motion[2 * i] = (0.05f + 0.9f * dice()) * c.part[0] - x;
            last[i] = 2.0f * x / c.part[0] - 1.0f;
        }
        const Push p = {1.0f, 0.5f, 4.0f, 0.0f, {c.shake[0] / static_cast<float>(w), c.shake[1] / static_cast<float>(h)}, {c.part[0], c.part[1]}, 1.0f, 0.02f, 8};
        Inputs in(*r.dev);
        Buffer marks;
        REQUIRE(r.dev->create_buffer(1024, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryUse::GpuOnly, &marks, "smooth test marks") == VK_SUCCESS);
        const VkImageView views[4] = {in.floats(kSize, VK_FORMAT_R32_SFLOAT, depth), in.floats(kSize, VK_FORMAT_R32G32_SFLOAT, motion), in.halves(kSize, VK_FORMAT_R16_SFLOAT, last),
                                      in.add(kSize, VK_FORMAT_R16_SFLOAT, nullptr, 0)};
        own::SlotSets sets;
        REQUIRE(sets.init(d, set_layout, {{kImage, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, 1));
        const VkDescriptorSet set = sets[0];
        const VkDescriptorImageInfo ii[4] = {{nearest, views[0], VK_IMAGE_LAYOUT_GENERAL}, {nearest, views[1], VK_IMAGE_LAYOUT_GENERAL}, {linear, views[2], VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, views[3], VK_IMAGE_LAYOUT_GENERAL}};
        const VkDescriptorBufferInfo bi = {marks.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet to[5];
        for (uint32_t i = 0; i < 5; ++i)
            to[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, i < 3 ? kImage : i == 3 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                     i < 4 ? &ii[i] : nullptr, i == 4 ? &bi : nullptr, nullptr};
        vkUpdateDescriptorSets(d, 5, to, 0, nullptr);
        const std::vector<float> out = in.run(kSize, 1, [&](VkCommandBuffer cb) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
            vkCmdPushConstants(cb, layout, kC, 0, sizeof p, &p);
            vkCmdDispatch(cb, (kSize.width + 7) / 8, (kSize.height + 7) / 8, 1);
        });
        sets.shutdown(d);
        r.dev->destroy_buffer(marks);
        CHECK(in.ok && !out.empty());
        if (out.empty()) break;
        int wrong = 0, told = 0;              // told: the point's own texel or the second nearest would have come out otherwise
        const int sx = static_cast<int>(std::floor(c.shake[0])), sy = static_cast<int>(std::floor(c.shake[1]));
        const float bx = c.shake[0] - static_cast<float>(sx), by = c.shake[1] - static_cast<float>(sy);
        const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                size_t at[4][4], best = 0, second = 0;
                float soft[4][4], z = -1, z2 = -1;
                for (int j = 0; j < 4; ++j)
                    for (int i = 0; i < 4; ++i) {
                        const size_t t = at[j][i] = static_cast<size_t>(std::clamp(y + sy + j - 1, 0, dh - 1)) * kSize.width + static_cast<size_t>(std::clamp(x + sx + i - 1, 0, dw - 1));
                        soft[j][i] = std::clamp(p.size * (1 - p.distance * depth[t] * p.scale), -1.0f, 1.0f);
                        if (depth[t] > z) {
                            second = best;
                            z2 = z;
                            z = depth[best = t];
                        } else if (depth[t] > z2 && t != best) {
                            z2 = depth[second = t];
                        }
                    }
                const auto point = [&](int i, int j) { return mix(mix(soft[j][i], soft[j + 1][i], by), mix(soft[j][i + 1], soft[j + 1][i + 1], by), bx); };
                const float one = point(1, 1), low = std::min({one, point(0, 1), point(2, 1), point(1, 0), point(1, 2)}), high = std::max({one, point(0, 1), point(2, 1), point(1, 0), point(1, 2)});
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(w);
                const auto comes = [&](size_t i) {
                    const float from = u + motion[2 * i], edge = static_cast<float>(dw) / static_cast<float>(w);
                    if (!(high - low > p.apart) || from < 0 || from > edge) return one;
                    const float l = std::clamp(2.0f * std::clamp(from, 0.5f / static_cast<float>(w), (static_cast<float>(dw) - 0.5f) / static_cast<float>(w)) / c.part[0] - 1.0f, low, high);
                    const float far = std::min(std::abs(l - one), 1.0f), fast = std::min(std::abs(motion[2 * i]) / 0.001f, 1.0f);
                    return mix(one, l, std::min(mix(0.9f, 0.3f, far * far), mix(0.9f, 0.2f, fast * fast)));
                };
                const float is = out[static_cast<size_t>(y) * kSize.width + static_cast<size_t>(x)];
                wrong += std::abs(is - comes(best)) > 0.004f;
                told += std::abs(comes(at[1][1]) - comes(best)) > 0.008f || std::abs(comes(second) - comes(best)) > 0.008f;
            }
        std::printf("      shake %.2f, %.2f: %d of %d points follow another than the nearest, %d would show it\n", c.shake[0], c.shake[1], wrong, dw * dh, told);
        CHECK_EQ(wrong, 0);
        CHECK(told > dw * dh / 2);
    }
    own::drop(d, pipe);
    own::drop(d, code);
    own::drop(d, layout);
    own::drop(d, set_layout);
    own::drop(d, nearest);
    own::drop(d, linear);
}
