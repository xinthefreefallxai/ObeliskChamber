// SPDX-License-Identifier: GPL-3.0-or-later
// Headless checks for directional, hemispherical and shadow lighting, including cache reuse and a moving caster.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <vector>

#include "extras/taau.h"
#include "nvn_present_pass.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "own/own_caster_box.h"
#include "own/own_renderer.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_lighting)

using namespace nxrt;
using namespace nxrt::gfx;
namespace {
constexpr uint32_t kSide = 64;
constexpr uint64_t kAddress = 0x6000000000ull;
struct Mesh {
    float vertex[4][6] = {{0,0,0, 0,0,1}, {1,0,0, 0,0,1}, {0,1,0, 0,0,1}, {1,1,0, 0,0,1}};
    uint16_t index[6] = {0,1,2,2,1,3};
};
Buffer mesh;
Image cube, mask;
std::map<uint64_t, Image> cubes;   // for the test of rooms, each of one colour
VkImageView probe(uint64_t handle) {
    if (const auto i = cubes.find(handle); i != cubes.end()) return i->second.view;
    return handle == 7 ? cube.view : VK_NULL_HANDLE;
}
Image land[2];             // four texels each: every channel at a level of its own, and dark on the left, bright on the right
VkSampler land_sampler = VK_NULL_HANDLE;
own::Picture cloud(uint64_t handle) {
    if (handle == 20 || handle == 21) return {land[handle - 20].view, land_sampler, handle};
    return {handle == 9 ? mask.view : VK_NULL_HANDLE};
}
own::Range resolve(uint64_t at, uint64_t bytes, bool) {
    if (at < kAddress || bytes > sizeof(Mesh) || at - kAddress > sizeof(Mesh) - bytes) return {};
    return {mesh.buffer, at - kAddress, true};
}

struct Test {
    Test() = default;
    explicit Test(own::Final::Clock clock) : renderer(clock) {}
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> output;
    nvn::be::PresentPass pass;
    own::Renderer renderer;
    std::shared_ptr<own::Scene> world = std::make_shared<own::Scene>();
    std::shared_ptr<own::Light> light = std::make_shared<own::Light>();
    std::shared_ptr<own::Effects> picture;
    std::vector<uint8_t> pixels;
    Buffer measured;                       // with ask_exposure: the nine numbers that the last draw measured
    bool ask_exposure = false;

    bool init() {
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string why;
        dev = Device::create(dd, &why);
        if (!dev || !dev->validation_enabled()) return false;
        RendererDesc rd;
        rd.headless_width = rd.headless_height = kSide;
        output = Renderer::create(*dev, rd, &why);
        if (!output || !pass.init(*dev, output->format()) || !renderer.init(*dev, probe)) return false;
        const Mesh data;
        if (dev->create_buffer(sizeof data, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                               MemoryUse::Upload, &mesh, "sun test") != VK_SUCCESS) return false;
        std::memcpy(mesh.mapped, &data, sizeof data);
        dev->flush_buffer(mesh);
        for (int i = 0; i < 4; ++i) world->view_projection[i * 5] = 1;
        own::Geometry g;
        g.position = {kAddress, sizeof data.vertex, 24, VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {kAddress + 12, sizeof data.vertex - 12, 24, VK_FORMAT_R32G32B32_SFLOAT};
        g.index_address = kAddress + offsetof(Mesh, index);
        g.index_count = 6;
        world->draws = {{g, 0, 1}, {g, 1, 1}};
        world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.2f}}, {{0.4f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}}};
        light->sun_direction[0] = light->sun_direction[2] = 0.70710678f;
        light->sun_direction[1] = 0;
        light->shadow_radius[0] = 1.5f;
        light->shadow_radius[1] = 4;
        for (int i = 0; i < 3; ++i) {
            light->sky_color[i] = 0.2f;
            light->ground_color[i] = 0;
            light->sun_color[i] = i == 0 ? 1.0f : 0;
        }
        return true;
    }
    ~Test() {
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        renderer.shutdown();
        extras::Taau::shutdown();
        if (mesh) dev->destroy_buffer(mesh);
        if (measured) dev->destroy_buffer(measured);
        if (cube) dev->destroy_image(cube);
        if (mask) dev->destroy_image(mask);
        for (Image& image : land) {
            if (image) dev->destroy_image(image);
            image = {};
        }
        own::drop(dev->device(), land_sampler);
        for (auto& [handle, image] : cubes) dev->destroy_image(image);
        cubes.clear();
        cube = mask = {};
        mesh = {};
        output.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("    %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
    void perspective(float x, float angle) {
        const float cs = std::cos(angle), sn = std::sin(angle);
        const float m[] = {cs,0,sn,-cs*x - 2*sn, 0,1,0,0, 0,0,0,0.1f, sn,0,-cs,2*cs - sn*x};
        std::memcpy(world->view_projection, m, sizeof m);
    }
    own::Smoothing smoothing{};
    bool draw(int frames = 1, bool effects = false) {
        uint32_t w = 0, h = 0;
        own::FrameScene scene;
        scene.world = world;
        scene.light = light;
        scene.effects = picture;
        if (effects) {
            auto e = std::make_shared<own::Effects>();
            e->exposure.automatic = false;
            e->bloom.strength = 0;
            scene.effects = e;
        }
        while (frames--) {
            FrameInfo fi;
            if (!output->begin_frame(&fi)) return false;
            if (!frames) output->capture_next_frame(&pixels, &w, &h);
            VkImageView v = VK_NULL_HANDLE;
            if (ask_exposure) {
                if (!measured && dev->create_buffer(36, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &measured, "exposure") != VK_SUCCESS) return false;
                const own::Between* between = renderer.scene(fi.cmd, fi.slot, scene, fi.extent, false, VK_NULL_HANDLE, resolve, cloud);
                if (!between || !between->exposure_buffer) return false;
                VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
                VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                d.memoryBarrierCount = 1;
                d.pMemoryBarriers = &b;
                vkCmdPipelineBarrier2(fi.cmd, &d);
                const VkBufferCopy all = {0, 0, 36};
                vkCmdCopyBuffer(fi.cmd, between->exposure_buffer, measured.buffer, 1, &all);
                b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
                vkCmdPipelineBarrier2(fi.cmd, &d);
                v = renderer.finish(fi.cmd);
            } else {
                v = renderer.record(fi.cmd, fi.slot, scene, fi.extent, false, VK_NULL_HANDLE, resolve, cloud, {}, smoothing);
            }
            if (v) pass.record(fi.cmd, fi.view, fi.extent, v, fi.extent, nullptr, false);
            output->end_frame();
            if (!v) return false;
        }
        return w == kSide && h == kSide;
    }
    int channel(int x, int i) const { return pixels[(32 * kSide + x) * 4 + i]; }
};
}  // namespace

NXTEST(thin_twisted_bar) {
    Test t;
    REQUIRE(t.init());
    // An opaque hexagonal bar turning twice in 1.6 metres. Project it
    // onto a flat receiver, halfway across a pixel, away from both ends.
    auto& w = *t.world;
    w.draws.resize(1);
    w.instances.resize(1);
    constexpr int rings = 64, sides = 6;
    constexpr float turn = 6.2831853f, radius = 0.031f, length = 1.6f / rings;
    for (int i = 0; i < rings; ++i) {
        const float dx = -0.2f + i * length;
        for (int j = 0; j < sides; ++j) {
            const float a = turn * (float(j) / sides + 2.0f * i / rings);
            const float b = a + turn / sides;
            const float y = radius * std::cos(a), z = radius * std::sin(a);
            const float dy = radius * std::cos(b) - y, dz = radius * std::sin(b) - z;
            w.instances.push_back({{length, 0, 0, dx, 0, dy, 0, y + 1.0f / kSide, 0, dz, 1, z + 0.8f}});
        }
    }
    w.shadow_draws = {{w.draws.front().geometry, 1, rings * sides}};
    auto& s = w.sun;
    s.count = 2;
    constexpr float half = 12.52f;
    s.sphere[0][3] = half;
    for (unsigned i = 0; i < 2; ++i) {
        auto& m = s.clip[i];
        m[0] = 0.70710678f / half;
        m[2] = -m[0];
        m[5] = 1 / half;
        m[8] = m[10] = 0.5f * m[0];
        m[11] = 0.5f;
        s.bias[i] = 0.002f;
        s.texel[i] = 1.0f / 2048;
    }
    REQUIRE(t.draw());
    const auto weakest = [&]() {
        int brightest = 0;
        for (int x = 13; x < 51; ++x) {
            int darkest = 255;
            for (int y = 30; y <= 33; ++y)
                darkest = std::min(darkest, int(t.pixels[(y * kSide + x) * 4]));
            brightest = std::max(brightest, darkest);
        }
        return brightest;
    };
    const int fine = weakest(), lit = t.pixels[4 * (12 * kSide + 32)];
    const auto still = t.pixels;
    REQUIRE(t.draw());
    CHECK(t.pixels == still);
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    CHECK(lit > fine + 65);
    // Dropping the map size must actually remove detail. A renderer
    // ignoring the view's requested size would give the same two images.
    s.texel[0] = s.texel[1] = 1.0f / 1024;
    REQUIRE(t.draw(4));  // let a smaller size settle
    CHECK(weakest() > fine + 12);
}

NXTEST(sun_shell) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 3;
    s.inverse_fade = 4;
    for (unsigned i = 0; i < 3; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[5] = 0.5f;
        m[10] = 0.5f;
        m[11] = 0.25f;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][2] = 0.2f;
        s.sphere[i][3] = 1;
    }
    // At x=-0.39 only the second projection sees the bar. Move the
    // exit of the first ball over this point, then let both maps see it.
    s.clip[0][3] = 3;
    int previous = 256;
    for (int j = 0; j <= 4; ++j) {
        s.sphere[0][0] = -0.39f + 0.75f + j * 0.0625f;
        REQUIRE(t.draw());
        const int red = t.channel(19, 0);
        CHECK(red + 5 < previous);
        previous = red;
    }
    s.clip[0][3] = 0;
    for (int j = 0; j <= 4; ++j) {
        s.sphere[0][0] = -0.39f + 0.75f + j * 0.0625f;
        REQUIRE(t.draw());
        CHECK_EQ(t.channel(19, 0), previous);
    }
}

NXTEST(third_sun_map) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 3;
    for (unsigned i = 0; i < 3; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[5] = 0.5f;
        m[10] = 0.5f;
        m[11] = 0.25f;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][2] = 0.2f;
        s.sphere[i][3] = 0.25f;
    }
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 3u);
    const int dark = t.channel(19, 0), lit = t.channel(54, 0);
    CHECK(lit > dark + 60);
    // Move the camera fits across their cache margin. The same receiver
    // must remain in shade both on the held and on the new map.
    for (float x : {0.08f, 0.22f}) {
        for (auto& m : s.clip) m[3] = x;
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, x < 0.1f ? 0u : 3u);
        CHECK_EQ(t.channel(19, 0), dark);
    }
    // The fade follows the fresh fit. Across this short walk no depth
    // changes, but the end of the shadow must move in every picture.
    int previous = dark;
    for (int j = 0; j < 4; ++j) {
        s.clip[2][3] = -0.67f - j * 0.01f;
        REQUIRE(t.draw());
        CHECK(t.channel(19, 0) > previous);
        if (j) CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
        previous = t.channel(19, 0);
    }
    // Only map 3 moves away. Both closer maps still contain the caster.
    s.clip[2][3] = -1.25f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), lit);
    s.clip[2][3] = 0;
    t.smoothing = {render_status::Backend::Taau, {kSide, kSide}};
    REQUIRE(t.draw(3));
    CHECK(t.renderer.stats().smoothed);
    CHECK(std::abs(t.channel(19, 0) - dark) < 12);
    s = {};
    s.count = 3;  // no block: fit the camera instead
    t.smoothing = {};
    t.perspective(0, 0);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 3u);
}

// The ground below upright covers, seen by the third map, a fifth of a map point to a pixel.
struct Edges : Test {
    // How much sun each column gets, from the shade at one side of the picture to full light, and how far a column is from even.
    std::vector<float> share;
    int uneven = 0;
    float height = 0.6f, lean = 0;           // how far the sides of a cover lean from the rows of the map
    bool ready(std::initializer_list<std::pair<float, float>> covers) {
        if (!init()) return false;
        auto& w = *world;
        const auto g = w.draws.front().geometry;
        w.draws.resize(1);
        w.instances = {{{40,0,0,-20, 0,40,0,-20, 0,0,1,0.2f}}};
        // The light falls at 45 degrees: a cover's shadow lies as far aside as the cover is above the ground.
        for (const auto& [from, to] : covers) w.instances.push_back({{to - from,10 * lean,0,from + height - 5 * lean, 0,10,0,-5, 0,0,1,0.2f + height}});
        w.shadow_draws = {{g, 0, uint32_t(w.instances.size())}};   // the ground too, as in the game: a gap shows it
        auto& s = w.sun;
        s.count = 3;
        for (unsigned i = 0; i < 3; ++i) {
            auto* m = s.clip[i];
            m[0] = 0.0125f;
            m[2] = -0.0125f;
            m[5] = 0.0125f;
            m[10] = 0.5f;
            m[11] = 0.25f;
            s.texel[i] = 1.0f / 1024;
            s.bias[i] = 0.002f;
            s.sphere[i][3] = 0.01f;  // round the eye, short of the ground: only the third map is read
        }
        return true;
    }
    static constexpr float kPoint = 2 / 1024.0f / 0.0125f;     // of the map, in the scene: five pixels
    bool look(int frames = 1) {
        if (!draw(frames)) return false;
        share.assign(kSide, 0);
        uneven = 0;
        for (uint32_t x = 0; x < kSide; ++x) {
            int low = 255, high = 0;
            for (uint32_t y = 12; y < 52; ++y) {
                const int v = pixels[(y * kSide + x) * 4];
                share[x] += v / 40.0f;
                low = std::min(low, v);
                high = std::max(high, v);
            }
            uneven = std::max(uneven, high - low);
        }
        return true;
    }
};

// The sun creeps on and the edge of a high cover's shadow creeps with it: no step that shows, and none back when the map follows.
NXTEST(edge_follows_the_sun) {
    Edges t;
    t.height = 40;
    t.lean = 0.125f;    // over the picture the edge crosses one whole map point, so that its mean does not go by whole points
    REQUIRE(t.ready({{0.0f, 10.0f}}));
    auto& s = t.world->sun;
    const auto turn = [&](float by) {
        const float half = 0.0125f * 1.41421356f, angle = 0.78539816f + by;
        for (auto& m : s.clip) {
            m[0] = half * std::cos(angle);
            m[2] = -half * std::sin(angle);
            m[10] = 0.01f;
            // As the game does: the middle of the picture in the middle of the map, by whole points. The grid shifts with every angle.
            m[3] = std::round(-m[0] * 7 * 512) / 512;
        }
    };
    const auto edge = [&] {                   // in pixels
        const float lit = t.share[2], dark = t.share[61];
        CHECK(lit > dark + 60);
        float sum = 0;
        for (const float v : t.share) sum += (v - dark) / (lit - dark);
        return sum;
    };
    turn(0);
    REQUIRE(t.look(2));
    const float first = edge();
    float before = first, least = 0, most = 0;
    unsigned drawn = 0;
    constexpr int kSeconds = 60;
    constexpr float kSecond = 0.0000575f, kPixels = 80 * kSecond * 32;    // the light turns, the edge of a cover at 40 moves by twice its height
    for (int i = 1; i <= kSeconds; ++i) {
        turn(kSecond * float(i));
        REQUIRE(t.look());
        drawn += t.renderer.stats().shadow_maps;
        const float now = edge(), step = std::abs(kPixels) * (now - before) / kPixels;
        least = std::min(least, step), most = std::max(most, step);
        before = now;
    }
    std::printf("    %d seconds of the sun: the edge went %.2f pixels, %.2f expected, by %.2f to %.2f at once; %u maps drawn\n", kSeconds, before - first, kPixels * kSeconds, least, most, drawn);
    CHECK(std::abs(std::abs(before - first) - kPixels * kSeconds) < 1);
    CHECK(most - least < 1.6f);               // four seconds and one stair of the slanted edge. A grid set anew would jump by up to 2.5 pixels
    CHECK(std::min(std::abs(least), std::abs(most)) < 0.1f);
}

// The farthest map is hundreds of metres wide, so its rows are short. It still waits until the sun has turned by its step.
NXTEST(farthest_map_waits_for_the_sun) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 5;
    s.inverse_fade = 4;
    const auto turn = [&](unsigned i, float by) {
        const float scale = i == 4 ? 0.0025f : 0.5f;    // 400 m to each side
        auto* m = s.clip[i];
        m[0] = scale;
        m[2] = -scale;
        m[5] = scale;
        m[6] = scale * by;
        m[10] = 0.5f;
        m[11] = 0.25f;
    };
    for (unsigned i = 0; i < 5; ++i) {
        turn(i, 0);
        if (i == 4) continue;
        s.sphere[i][2] = -1;
        s.sphere[i][3] = 1;
        s.texel[i] = 1.0f / 2048;
        s.bias[i] = 0.002f;
    }
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    unsigned drawn = 0;
    const auto pictures = [&](float by) {
        turn(4, by);
        drawn = 0;
        for (int i = 0; i < 4; ++i) {
            if (!t.draw()) return false;
            drawn += t.renderer.stats().shadow_maps;
        }
        return true;
    };
    REQUIRE(pictures(0));
    CHECK_EQ(drawn, 0u);
    REQUIRE(pictures(0.0006f));     // 0.0004 radians
    CHECK_EQ(drawn, 0u);
    REQUIRE(pictures(0.0014f));     // 0.001
    CHECK_EQ(drawn, 1u);
}

// The two closest maps lie where the game lays them, whatever came before: after some seconds of the sun the picture is that of a view that starts now.
NXTEST(close_maps_keep_the_games_grid) {
    const auto place = [](Edges& t, float second) {
        for (unsigned i = 0; i < 3; ++i) {
            auto* m = t.world->sun.clip[i];
            const float angle = 0.78539816f + 0.0014f * second;
            m[0] = 0.0125f * 1.41421356f * std::cos(angle);
            m[2] = -0.0125f * 1.41421356f * std::sin(angle);
            m[10] = 0.01f;
            m[3] = std::round(-m[0] * 7 * 512) / 512;
            t.world->sun.sphere[i][3] = 100;    // the first map is read
        }
    };
    // One renderer at a time. first: the second it starts at.
    const auto seen = [&](int first) {
        Edges t;
        t.height = 4;
        t.lean = 0.125f;
        if (!t.ready({{0.0f, 10.0f}})) return std::vector<float>{};
        place(t, float(first));
        if (!t.look(2)) return std::vector<float>{};
        for (int second = first + 1; second <= 7; ++second) {
            place(t, float(second));
            if (!t.look()) return std::vector<float>{};
            CHECK(t.renderer.stats().shadow_maps >= 2);
        }
        const auto share = t.share;
        // One second of the game's clock is enough for them.
        place(t, 7 + 0.00006f / 0.0014f);
        CHECK(t.look());
        CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
        // What is far less than that is none.
        place(t, 7 + 0.000075f / 0.0014f);
        CHECK(t.look(3));
        CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
        return share;
    };
    const auto kept = seen(0), fresh = seen(7);
    REQUIRE(!fresh.empty() && kept.size() == fresh.size());
    float most = 0, low = 255, high = 0;
    for (size_t x = 0; x < fresh.size(); ++x) {
        most = std::max(most, std::abs(kept[x] - fresh[x]));
        low = std::min(low, fresh[x]);
        high = std::max(high, fresh[x]);
    }
    std::printf("    at most %.1f of 255 from a view that starts now, shade %.0f, light %.0f\n", most, low, high);
    CHECK(high > low + 60);
    CHECK(most <= 1);
}

// The game compares after it has blended the depths of four map points. So light comes through a gap only where all four are free:
// never through one that is a single point wide. A comparison of each point by itself lets a quarter of the sun through there.
NXTEST(narrow_gap_in_a_cover) {
    const auto middle = [](float gap) {
        Edges t;
        if (!t.ready({{-10.0f, -0.5f * gap}, {0.5f * gap, 10.0f}}) || !t.look()) return std::pair(-1.0f, -1.0f);
        return std::pair(*std::max_element(t.share.begin(), t.share.end()), t.share[2]);
    };
    const auto [thin, shade] = middle(0.98f * Edges::kPoint);
    CHECK(shade >= 0);
    CHECK(std::abs(thin - shade) <= 1);
    const auto [wide, beside] = middle(8 * Edges::kPoint);
    CHECK(std::abs(beside - shade) <= 1);
    CHECK(wide > shade + 60);
    const auto [two, unused] = middle(2 * Edges::kPoint);
    std::printf("    light through a gap of two map points: %.2f of the sun\n", (two - shade) / (wide - shade));
    CHECK(two > shade + 0.15f * (wide - shade) && two < shade + 0.4f * (wide - shade));
}

// A rail that covers one row of map points has a shadow as soon as it is further from the ground than the allowance, as in the game. Its two neighbours in
// a blend are free, so the blends alone would show it from twice that height on. What lies within the allowance has none.
NXTEST(rail_close_above_the_ground) {
    constexpr float allowance = 0.008f;   // 0.002 of the depth range, for a map of half the points, where 1 of height is half the range
    const auto darkest = [](float height) {
        Edges t;
        t.height = height;
        if (!t.ready({{-0.5f * Edges::kPoint, 0.5f * Edges::kPoint}}) || !t.look()) return -1.0f;
        const auto [low, high] = std::minmax_element(t.share.begin(), t.share.end());
        CHECK(t.uneven <= 1);
        return *high > 60 ? 1 - *low / *high : -1.0f;
    };
    const float within = darkest(0.8f * allowance), near = darkest(1.5f * allowance), far = darkest(12 * allowance);
    std::printf("    darker below a rail: %.3f within the allowance, %.3f at 1.5 of it, %.3f at 12\n", within, near, far);
    CHECK(within >= 0 && within < 0.01f);
    CHECK(near > 0.06f && near < 0.6f * far);
    CHECK(far > 0.2f);
}

// Sloping ground without a caster stays lit up to the slope that the blends allow for: the single points add no shade of their own.
NXTEST(steep_ground_shades_nothing) {
    const auto look = [](float points, float strength) {
        Edges t;
        if (!t.ready({})) return std::vector<uint8_t>{};
        const float rise = 0.004f / points * 2 / Edges::kPoint;   // the depth changes by the allowance over so many map points
        t.world->instances[0].world[8] = 40 * rise;
        t.world->instances[0].world[11] = 0.2f - 20 * rise;
        t.light->shadow_strength = strength;
        if (!t.look()) return std::vector<uint8_t>{};
        return t.pixels;
    };
    const auto lit = look(3.1f, 0), flat = look(3.1f, 1), steep = look(1.2f, 1);
    REQUIRE(!lit.empty() && !flat.empty() && !steep.empty());
    CHECK(flat == lit);
    // Up to there it comes on slowly: the last half point of the farthest corners' way from lit to shaded.
    for (const float points : {2.6f, 2.1f}) {
        const auto before = look(points, 0), nearly = look(points, 1);
        REQUIRE(!before.empty() && !nearly.empty());
        int most = 0;
        for (size_t i = 0; i < before.size(); ++i) most = std::max(most, int(before[i]) - int(nearly[i]));
        std::printf("    shade on ground as steep as the allowance over %.1f map points: at most %d of 255\n", points, most);
        CHECK(most <= 4);
    }
    CHECK(steep != look(1.2f, 0));   // the allowance is what it takes to be: beyond it there is shade
}

// Places beyond the near or the far end of a map are lit: no caster that the map has lies between them and the sun.
NXTEST(beyond_both_ends_of_a_map) {
    const auto look = [](float moved, float strength, bool cover) {
        Edges t;
        if (!t.ready({})) return std::vector<uint8_t>{};
        if (cover) t.world->instances.push_back({{20, 0, 0, -10, 0, 20, 0, -10, 0, 0, 1, 0.8f}}), t.world->shadow_draws[0].instance_count = 2;
        for (auto& m : t.world->sun.clip) m[11] = moved;   // the ground lies 0.1 of the range above that
        t.light->shadow_strength = strength;
        if (!t.look()) return std::vector<uint8_t>{};
        return t.pixels;
    };
    for (const float end : {-0.3f, 1.0f}) {
        const auto lit = look(end, 0, false), seen = look(end, 1, false);
        REQUIRE(!lit.empty() && !seen.empty());
        CHECK(seen == lit);
    }
    // The cover hides the ground as long as both are inside. Beyond the near end both lie flat on it.
    const auto lit = look(0.25f, 0, true), dark = look(0.25f, 1, true);
    REQUIRE(!lit.empty() && !dark.empty());
    CHECK(dark != lit);
    const auto over = look(1.0f, 1, true), open = look(1.0f, 0, true);
    REQUIRE(!over.empty() && !open.empty());
    CHECK(over == open);
}

// Between two parallel planes: the lower one rises by `rise` along x, the upper one hangs so much of the map's depth above it, along the light. step: along
// the normal, in map points. bump: how far the normal leans from the surface, away from the light. How much of the sun each column gets, least and most.
constexpr float kDepth = 0.2f;                            // of the map, for one unit of the scene
struct Planes { float rise = 0, above = 0, allowed = 0, step = 0, bump = 0; bool thin = false; };
struct Seen { float least = 1, most = 0; bool drawn = false; };
Seen light_between(const Planes& p) {
    Edges t;
    Seen out;
    if (!t.ready({{-20.0f, 20.0f}})) return out;
    t.world->view_projection[10] = kDepth;                // room for steep planes
    t.world->view_projection[11] = 0.5f;
    for (auto& m : t.world->sun.clip) m[10] = kDepth, m[11] = 0.5f;
    auto& ground = t.world->instances[0].world;
    auto& cover = t.world->instances[1].world;
    const auto lay = [&](float above) {                   // the light falls at 45 degrees
        cover[3] = -20;
        cover[8] = ground[8] = 40 * p.rise;
        ground[11] = 0.2f - 20 * p.rise;
        cover[11] = ground[11] + above / kDepth * (1 - p.rise);
    };
    lay(p.above);
    const float angle = std::atan(p.rise) + p.bump, x = -std::sin(angle), z = std::cos(angle);
    Mesh data;
    for (auto& v : data.vertex) {                         // as the instance turns it back
        v[3] = 40 * x + 40 * p.rise * z;
        v[5] = z;
    }
    if (!p.thin) t.light->sun_color[0] = 0.5f / (0.70710678f * (x + z));   // as bright however the normal lies
    std::memcpy(mesh.mapped, &data, sizeof data);
    t.dev->flush_buffer(mesh);
    for (int i = 0; i < 3; ++i) {
        t.world->sun.bias[i] = p.allowed / 2;             // the renderer doubles both for a map half as fine as the game's
        t.world->sun.normal[i] = p.step * Edges::kPoint / 2;
    }
    if (p.thin) {                                         // only what comes through it: its light does not turn with the normal
        own::Material m;
        m.id = 5;
        m.through = 1;
        t.world->materials = {m};
        t.world->instances[0].material_index = 0;
        t.world->draws[0].geometry.uv2 = {kAddress, sizeof(Mesh::vertex), 24, VK_FORMAT_R32G32_SFLOAT};
        t.light->through_always = 1;
        t.light->through_turned = t.light->through_shade = 0;
    }
    if (!t.look()) return out;
    const auto seen = t.share;
    lay(0.25f);                                           // wholly in the shade: how each tenth of the sun looks on the screen
    std::array<std::vector<float>, 11> tenths;
    for (size_t i = 0; i < tenths.size(); ++i) {
        t.light->shadow_strength = 1 - 0.1f * float(i);
        if (!t.look()) return out;
        tenths[i] = t.share;
    }
    for (size_t x = 8; x < 56; ++x) {
        if (tenths[10][x] < tenths[0][x] + 40) return out;
        size_t i = 0;
        while (i < 9 && seen[x] > tenths[i + 1][x]) ++i;
        const float light = 0.1f * (float(i) + (seen[x] - tenths[i][x]) / (tenths[i + 1][x] - tenths[i][x]));
        out.least = std::min(out.least, light);
        out.most = std::max(out.most, light);
    }
    out.drawn = true;
    return out;
}
// Two sloping planes, one close above the other, such as the two sides of a cloth. The lower one gets the same light everywhere, however a map point
// lies under a pixel. At the allowance itself that is half of the sun, as for the game's points.
NXTEST(parallel_planes_have_no_stripes) {
    float before = 0;
    for (const float over : {-1.0f, 0.0f, 1.0f}) {        // how many map points of the slope the upper plane is nearer than the allowance
        const float slope = 0.002f / 1.5f, rise = slope / (slope + kDepth * Edges::kPoint);
        const Seen l = light_between({rise, 0.002f - over * slope, 0.002f});
        REQUIRE(l.drawn);
        std::printf("    light on the lower of two parallel planes, %+.0f map points over the allowance: %.2f to %.2f\n", over, l.least, l.most);
        CHECK(l.most - l.least < 0.075f);                 // steeper than that is rare in the light. Corners that jump leave 0.24
        CHECK(l.least > before + 0.15f);
        before = l.most;
        if (over == 0) CHECK(l.least > 0.45f && l.most < 0.55f);
    }
}

// The step along the normal brings a place off its surface: towards the light, or away from it where the light shines on the other side. Bumps turn the step
// and nothing else, since the maps hold the triangles. What has to come out is the share of a disc of two map points that lies below the allowance.
NXTEST(step_along_the_normal) {
    struct Case { const char* name; float rise, bump, room; bool thin; };
    // room: how many map points of the slope the upper plane is nearer than the place is off its surface. 9: there is none.
    const Case cases[] = {
        {"a wall in grazing light", 0.42f, 0, 9, false},
        {"the same with a bump away from the light", 0.42f, 0.2f, 9, false},
        {"steep ground below a close cover", 0.3f, 0, -1, false},
        {"the same with a bump away from the light", 0.3f, 0.3f, -1, false},
        {"the same with a bump towards the light", 0.3f, -0.4f, -1, false},
        {"the same with a bump and the cover at the allowance", 0.3f, 0.3f, 0, false},
        {"grazing light below a close cover", 0.42f, 0, -1, false},
        {"cloth with the light behind it", 1.6f, 0, 9, true},
        {"the same, less steep to the light", 2.2f, 0, 9, true},
    };
    for (const Case& c : cases) {
        const float slope = kDepth * Edges::kPoint * std::abs(c.rise / (1 - c.rise)), allowed = c.thin ? 0.06f : 0.003f, step = 0.8f;
        const float off = allowed + kDepth * step * Edges::kPoint * std::cos(c.bump) * std::sqrt(1 + c.rise * c.rise) / (1 - c.rise);
        const float over = c.room == 9 ? off / slope : c.room, m = std::clamp(over, -2.0f, 2.0f);
        const float share = 0.5f + (m * std::sqrt(4 - m * m) + 4 * std::asin(m / 2)) / (4 * 3.14159265f);
        const Seen l = light_between({c.rise, c.room == 9 ? -0.05f : off - c.room * slope, allowed, step, c.bump, c.thin});
        REQUIRE(l.drawn);
        std::printf("    %s: %.2f map points of allowance, light %.3f to %.3f, a disc has %.3f\n", c.name, over, l.least, l.most, share);
        CHECK(l.most - l.least < 0.055f);                 // a trace: corners that jump leave 0.08 on the bare wall and 0.24 below the cover
        CHECK(l.least > share - 0.06f && l.most < share + 0.06f);
    }
}

// Every pixel at the same distance from an upright edge gets the same light, in the first picture already: no grain, no stripes, whatever
// the smoothing. The edge is as soft as the game's, which asks points up to 2.6 map points away and blends half a point more.
NXTEST(soft_edge_with_smoothing) {
    Edges t;
    REQUIRE(t.ready({{0.0f, 10.0f}}));
    REQUIRE(t.look());
    const auto scaled = [&] {
        auto v = t.share;
        const float lit = v[4], dark = v[60];
        CHECK(lit > dark + 60);
        for (float& x : v) x = (x - dark) / (lit - dark);
        return v;
    };
    const auto still = scaled();
    CHECK(t.uneven <= 1);
    const auto partial = std::count_if(still.begin(), still.end(), [](float v) { return v > 0.02f && v < 0.98f; });
    std::printf("    soft edge: %d pixels wide\n", int(partial));
    CHECK(partial >= 16 && partial <= 24);
    for (int x = 5; x <= 60; ++x) CHECK(still[x] <= still[x - 1] + 0.01f);
    t.smoothing = {render_status::Backend::Taau, {kSide, kSide}};
    for (int frames : {1, 1, 14}) {
        REQUIRE(t.look(frames));
        CHECK(t.renderer.stats().smoothed);
        CHECK(t.uneven <= 1);
        const auto smooth = scaled();
        float worst = 0;
        for (int x = 4; x <= 60; ++x) worst = std::max(worst, std::abs(smooth[x] - still[x]));
        std::printf("    smoothed against still: at most %.3f of the sun, uneven by %d\n", worst, t.uneven);
        CHECK(worst < 0.07f);
    }
}

// The way out for places wholly lit or wholly in the shade must never change the picture. The same scene twice: with level ground, whose bounds
// are narrow, and with the whole world tipped over, sun and camera with it, where the bounds are wide and other places need all the reads.
// And they have to follow what moves: once more after two casters stood elsewhere in the picture before.
NXTEST(bounds_never_change_the_picture) {
    const auto look = [](bool level, bool moved = false) {
        Test t;
        std::vector<uint8_t> none, before;
        if (!t.init()) return none;
        // a: to the right, b: up in the picture, c: towards the eye, which is the height above the ground
        using V = std::array<float, 3>;
        const auto put = [&](float* to, V v) {
            const V w = level ? V{v[0], v[2], -v[1]} : v;
            std::copy(w.begin(), w.end(), to);
        };
        auto& w = *t.world;
        for (int i = 0; i < 3; ++i) t.light->ground_color[i] = t.light->sky_color[i];   // no way is up for the light from around
        for (int i = 0; i < 3; ++i) {
            V axis{};
            axis[i] = 1;
            put(w.view_projection + 4 * i, axis);
        }
        const auto g = w.draws.front().geometry;
        w.draws.resize(1);
        w.instances.clear();
        const auto slab = [&](float a, float b, float wide, float high, float turn, float height) {
            const float cs = std::cos(turn), sn = std::sin(turn);
            const float rows[3][4] = {{wide * cs, -high * sn, 0, a}, {wide * sn, high * cs, 0, b}, {0, 0, 1, height}};
            decltype(w.instances)::value_type one{};
            for (int k = 0; k < 4; ++k) {
                float column[3];
                put(column, {rows[0][k], rows[1][k], rows[2][k]});
                for (int r = 0; r < 3; ++r) one.world[4 * r + k] = column[r];
            }
            w.instances.push_back(one);
        };
        slab(-20, -20, 40, 40, 0, 0.1f);
        slab(-0.3f, 0.25f, 0.8f, 0.6f, 0.3f, 0.9f);           // its shade lies to the left and below
        slab(0.5f, 0.3f, 0.09f, 0.7f, -0.6f, 0.8f);
        for (int i = 0; i < 9; ++i) slab(-0.9f + 0.2f * i, -0.7f + 0.03f * i, 0.13f, 0.6f, 0.05f * i, 0.11f + 0.02f * i);   // close above the ground
        w.shadow_draws = {{g, 0, uint32_t(w.instances.size())}};
        const float sun[3] = {0.52f, 0.36f, 0.7746f}, flat = std::hypot(sun[0], sun[2]);
        put(t.light->sun_direction, {sun[0], sun[1], sun[2]});
        const V right = {sun[2] / flat, 0, -sun[0] / flat};
        const V up = {-sun[1] * sun[0] / flat, flat, -sun[1] * sun[2] / flat};
        auto& s = w.sun;
        s.count = 3;
        for (unsigned i = 0; i < 3; ++i) {
            constexpr float scale = 0.05f;
            put(s.clip[i], {right[0] * scale, right[1] * scale, right[2] * scale});
            put(s.clip[i] + 4, {up[0] * scale, up[1] * scale, up[2] * scale});
            put(s.clip[i] + 8, {sun[0] * scale / 2, sun[1] * scale / 2, sun[2] * scale / 2});
            s.clip[i][11] = 0.5f;
            s.texel[i] = 1.0f / 1024;
            s.bias[i] = 0.002f;
            s.sphere[i][3] = 100;
        }
        if (moved) {
            const auto there = w.instances;
            float way[3];
            put(way, {0.5f, -0.7f, 0});
            for (int i = 1; i < 3; ++i)
                for (int r = 0; r < 3; ++r) w.instances[i].world[4 * r + 3] += way[r];
            if (!t.draw()) return none;
            before = t.pixels;
            w.instances = there;
        }
        if (!t.draw()) return none;
        if (before == t.pixels) return none;
        return t.pixels;
    };
    const auto a = look(true), b = look(false), c = look(true, true);
    REQUIRE(a.size() == kSide * kSide * 4 && b.size() == a.size() && c.size() == a.size());
    int late = 0;
    for (size_t i = 0; i < kSide * kSide; ++i) late += std::abs(int(a[4 * i]) - int(c[4 * i])) > 1;
    std::printf("    after they moved: %d points are not as in a scene that never moved\n", late);
    CHECK_EQ(late, 0);
    int worst = 0, kinds[3] = {}, points[256] = {};
    const auto red = [&](size_t i) { return int(a[4 * i]); };
    int high = 0;
    for (size_t i = 0; i < kSide * kSide; ++i) {
        worst = std::max(worst, std::abs(red(i) - int(b[4 * i])));
        high = std::max(high, red(i));
        ++points[red(i)];
    }
    const int low = int(std::max_element(points, points + std::max(1, high - 30)) - points);     // the shade: most of the points that are not lit
    for (size_t i = 0; i < kSide * kSide; ++i) ++kinds[std::abs(red(i) - low) <= 2 ? 0 : red(i) >= high - 2 ? 2 : 1];
    std::printf("    level against tipped: at most %d apart. Points in the shade %d, between %d, lit %d. Shade %d, light %d\n", worst, kinds[0], kinds[1], kinds[2], low, high);
    CHECK(high > low + 60);
    CHECK(kinds[0] > 200 && kinds[1] > 200 && kinds[2] > 200);
    CHECK(worst <= 1);
}

// Two maps are always checked. With more than three in the view the third
// takes its turn: a changed caster reaches it once, within three frames.
NXTEST(third_map_takes_turns) {
    Test t;
    REQUIRE(t.init());
    for (auto& d : t.world->draws) d.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    auto& s = t.world->sun;
    s.count = 5;
    for (unsigned i = 0; i < 5; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[3] = i < 3 ? 0.0f : 9.0f;  // nothing stands in the longest ranges, so they are drawn once
        m[5] = 0.5f;
        m[10] = 0.5f;
        m[11] = 0.25f;
        if (i == 4) break;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][3] = 1;
    }
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    auto& count = t.world->draws.back().geometry.index_count;
    unsigned waited = 0;  // a bit for each number of frames that it waited
    for (int j = 0; j < 3; ++j) {
        count = count == 6 ? 3 : 6;
        unsigned maps = 0;
        for (int frame = 0; frame < 3; ++frame) {
            REQUIRE(t.draw());
            const unsigned now = t.renderer.stats().shadow_maps;
            maps += now;
            if (now == (frame ? 1u : 3u)) waited |= 1u << frame;
        }
        CHECK_EQ(maps, 3u);
        REQUIRE(t.draw());  // also moves the next change to another turn
        CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    }
    CHECK_EQ(waited, 7u);
    s.rotate_from = 5;  // the view asks for all of them in every frame
    for (int j = 0; j < 3; ++j) {
        count = count == 6 ? 3 : 6;
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, 3u);
    }
}

// The maps are only made anew for a smaller size when it lasts. The memory
// in use shows it. A slot gives its old maps back when its turn comes again.
NXTEST(map_size_in_views_without_sun) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 3;
    for (unsigned i = 0; i < 3; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[5] = 0.5f;
        m[10] = 0.5f;
        m[11] = 0.25f;
        s.texel[i] = 1.0f / 2048;
        s.bias[i] = 0.002f;
        s.sphere[i][3] = 1;
    }
    const auto sunny = s;
    const auto bytes = [&] { return t.dev->memory_stats().bytes; };
    REQUIRE(t.draw(130));
    const auto full = bytes();
    const int shade = t.channel(19, 0);
    const auto dark = [&] {
        t.world->sun_shadows = false;
        s = {};
    };
    const auto back = [&] {
        t.world->sun_shadows = true;
        s = sunny;
    };
    dark();
    for (int j = 0; j < 5; ++j) {
        REQUIRE(t.draw());
        CHECK_EQ(bytes(), full);
    }
    back();
    for (int j = 0; j < 5; ++j) {
        REQUIRE(t.draw());
        CHECK_EQ(bytes(), full);
    }
    CHECK_EQ(t.channel(19, 0), shade);
    dark();
    REQUIRE(t.draw(130));
    CHECK(bytes() < full);
    back();
    REQUIRE(t.draw(8));
    CHECK_EQ(bytes(), full);
    CHECK_EQ(t.channel(19, 0), shade);
    // Two smaller sizes, one right after the other. Each has to last four frames.
    for (float size : {1024.0f, 512.0f}) {
        for (float& texel : s.texel) texel = 1.0f / size;
        for (unsigned frame = 0; frame < 4; ++frame) {
            REQUIRE(t.draw());
            CHECK_EQ(t.renderer.stats().shadow_maps, frame == 3 ? 3u : 0u);
        }
        CHECK_EQ(t.channel(19, 0), shade);
    }
}

NXTEST(low_sun_on_flat_ground) {
    Test t;
    REQUIRE(t.init());
    t.world->draws.resize(1);
    auto& s = t.world->sun;
    s.count = 2;
    constexpr float h = 12.5f, x = 0.8660254f, z = 0.5f;
    t.light->sun_direction[0] = x;
    t.light->sun_direction[2] = z;
    s.sphere[0][3] = h;
    for (unsigned i = 0; i < 2; ++i) {
        auto* m = s.clip[i];
        m[0] = z / h;
        m[2] = -x / h;
        m[5] = 1 / h;
        m[8] = x / (2*h);
        m[10] = z / (2*h);
        m[11] = 0.5f;
        s.normal[i] = 0.01f;
        s.bias[i] = 0.002f;
    }
    t.light->shadow_strength = 0;
    REQUIRE(t.draw());
    const int lit = t.channel(32, 0);
    t.light->shadow_strength = 1;
    for (int size : {512, 1024, 2048}) {
        s.texel[0] = s.texel[1] = 1.0f / size;
        REQUIRE(t.draw(4));  // let a smaller size settle
        for (int column = 8; column < 56; ++column) CHECK(std::abs(t.channel(column, 0) - lit) <= 2);
    }
}

// A view with other maps than the last one, as at the cuts of a scene, makes
// nothing anew that it does not have to. The memory in use shows new images.
NXTEST(number_of_maps) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    for (unsigned i = 0; i < 5; ++i) {
        auto* m = s.clip[i];
        m[0] = m[5] = m[10] = 0.5f;
        m[2] = -0.5f;
        m[11] = 0.25f;
        if (i == 4) break;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][3] = 1;
    }
    const auto bytes = [&] { return t.dev->memory_stats().bytes; };
    // Draws so many frames with this many maps and counts the maps that were drawn.
    const auto maps = [&](uint32_t count, int frames) {
        s.count = count;
        unsigned drawn = 0;
        while (frames--) {
            if (!t.draw()) return ~0u;
            drawn += t.renderer.stats().shadow_maps;
        }
        return drawn;
    };
    CHECK_EQ(maps(3, 8), 3u);
    const auto three = bytes();
    CHECK_EQ(maps(5, 1), 3u);     // the two closest keep their pictures
    CHECK_EQ(maps(5, 7), 0u);
    const auto five = bytes();
    CHECK(five > three);
    CHECK_EQ(maps(4, 10), 0u);
    CHECK_EQ(bytes(), five);
    CHECK_EQ(maps(5, 1), 1u);     // only the fifth is out of date
    CHECK_EQ(bytes(), five);
    CHECK_EQ(maps(2, 130), 2u);   // the closest are drawn again after 120 frames
    CHECK_EQ(bytes(), five);
    t.world->sun_shadows = false;
    CHECK_EQ(maps(0, 130), 0u);
    CHECK(bytes() < three);       // without a sun they go
}

// The view renews one distant map a frame and the others keep their fit. So a
// new fit, however small, shows whose turn it is, whatever we had counted.
NXTEST(turns_of_the_view) {
    Test t;
    REQUIRE(t.init());
    for (auto& d : t.world->draws) d.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    auto& s = t.world->sun;
    s.count = 5;
    for (unsigned i = 0; i < 5; ++i) {
        auto* m = s.clip[i];
        m[0] = m[5] = m[10] = 0.5f;
        m[2] = -0.5f;
        m[11] = 0.25f;
        if (i == 4) break;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
        s.sphere[i][3] = 1;
    }
    auto& count = t.world->draws.back().geometry.index_count;
    const auto change = [&] { count = count == 6 ? 3 : 6; };
    const auto drawn = [&] { return t.draw() ? t.renderer.stats().shadow_maps : ~0u; };
    for (unsigned only = 2; only < 5; ++only) {
        // Everything stands in this one map, so nothing else is drawn anew.
        for (unsigned i = 0; i < 5; ++i) s.clip[i][3] = i == only ? 0.0f : 9.0f;
        for (int phase = 0; phase < 3; ++phase) {
            REQUIRE(t.draw(4 + phase));
            CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
            change();
            s.clip[only][3] = phase % 2 ? 0.0f : 0.01f;
            CHECK_EQ(drawn(), 1u);
            // While nothing moves its next turn is three frames later.
            change();
            CHECK_EQ(drawn(), 0u);
            CHECK_EQ(drawn(), 0u);
            CHECK_EQ(drawn(), 1u);
        }
        // A sphere that moves alone is a new fit too. The last map has none.
        if (only == 4) continue;
        change();
        s.sphere[only][0] += 0.01f;
        CHECK_EQ(drawn(), 1u);
    }
}

NXTEST(distant_cascades) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 5;
    s.inverse_fade = 4;
    for (unsigned i = 0; i < 5; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[5] = 0.5f;
        m[10] = 0.5f;
        m[11] = 0.25f;
        if (i < 4) {
            s.sphere[i][2] = -1;
            s.sphere[i][3] = 1;
            s.texel[i] = 1.0f / 2048;
            s.bias[i] = 0.002f;
        }
    }
    // The fifth map alone covers the receiver. Test its pixels and its
    // lifetime through a live overlay, a change of fit and a camera cut.
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    const int shadow = t.channel(19, 0), lit = t.channel(54, 0);
    CHECK(lit > shadow + 60);
    REQUIRE(t.draw(6));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    CHECK_EQ(t.renderer.stats().shadow_copies, 0u);
    // The sun turns a little. The view gives each distant map its new
    // direction on that map's turn, so no frame renews more than three.
    const auto direction = [&](unsigned first, unsigned end, float turn) {
        for (unsigned i = first; i < end; ++i) s.clip[i][6] = turn;
    };
    for (unsigned i = 2; i < 5; ++i) {
        if (i == 2) direction(0, 2, 0.00085f);
        direction(i, i + 1, 0.00085f);
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, i == 2 ? 3u : 1u);
    }
    // A thousandth of a degree more does not show.
    direction(0, 5, 0.00086f);
    REQUIRE(t.draw(4));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    // The view turned all of them at once.
    direction(0, 5, 0.0f);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    REQUIRE(t.draw(3));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.world->anew = true;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    t.world->anew = false;
    // Keep the receiver, change only the caster list. Each distant
    // layer must notice within one rotation, including an empty list.
    const auto bar = t.world->draws.back();
    t.world->draws.pop_back();
    REQUIRE(t.draw(3));
    CHECK_EQ(t.channel(19, 0), lit);
    t.world->draws.push_back(bar);
    REQUIRE(t.draw(3));
    CHECK_EQ(t.channel(19, 0), shadow);
    // Changing the selected level changes the range of triangles.
    t.world->draws.back().geometry.index_count = 3;
    unsigned updated = 0;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(t.draw());
        updated += t.renderer.stats().shadow_maps;
    }
    CHECK_EQ(updated, 5u);
    t.world->draws.back() = bar;
    REQUIRE(t.draw(3));
    CHECK_EQ(t.channel(19, 0), shadow);

    // A shadow with known bounds is subject to the projected size cut.
    // At this scale the shadow is 0.20 by 0.25 in clip space (one
    // quarter of their product as a fraction of the whole map).
    auto& box = t.world->draws.back().bounds;
    box = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    t.world->cut = true;
    s.area[4] = 0.013f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), lit);
    s.area[4] = 0.012f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), shadow);
    // Below the limit it still casts where the game's own list names it.
    s.area[4] = 0.013f;
    t.world->sun_maps = {0, 1u << 3};
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), lit);
    t.world->sun_maps = {0, 1u << 4};
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), shadow);
    t.world->sun_maps.clear();
    // Turned by 22.5 degrees toward the light. The upright box around it covers
    // 0.0163 of the map, the bar itself only 0.0068.
    auto& place = t.world->instances[1];
    const auto straight = place;
    place.world[0] = 0.4f * 0.92388f;
    place.world[8] = 0.4f * 0.38268f;
    s.area[4] = 0.017f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(16, 0), lit);
    s.area[4] = 0.0155f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(16, 0), shadow);
    place = straight;
    box = {};
    s.area[4] = 0;
    t.world->cut = false;
    REQUIRE(t.draw(3));   // each distant map has its old list back
    CHECK_EQ(t.channel(19, 0), shadow);
    // Live resolution changes must reallocate all depths without ever
    // changing an older slot's bindings. A smaller size has to last four
    // frames first, a larger one counts at once. The same size stays cached.
    unsigned before = 2048;
    for (unsigned edge : {512u, 1536u, 1024u}) {
        for (float& texel : s.texel) texel = 1.0f / edge;
        for (int wait = edge < before ? 3 : 0; wait > 0; --wait) {
            REQUIRE(t.draw());
            CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
            CHECK_EQ(t.channel(19, 0), shadow);
        }
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
        CHECK_EQ(t.channel(19, 0), shadow);
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
        before = edge;
    }
    s.clip[4][3] = 0.04f;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    s.clip[4][3] = 0.22f;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 1u);
    CHECK_EQ(t.channel(19, 0), shadow);
    t.world->instances[1].mover = 1;
    t.world->instances[1].object = 1;
    REQUIRE(t.draw());
    t.world->instances[1].world[3] = 0.5f;
    REQUIRE(t.draw(3));
    CHECK_EQ(t.channel(19, 0), lit);
    CHECK_EQ(t.channel(35, 0), shadow);
    for (int i = 0; i < 3; ++i) {
        t.world->instances[1].world[3] = i % 2 ? 0.5f : 0.0f;
        // All three far maps get a turn without an additional live copy.
        REQUIRE(t.draw(3));
        CHECK_EQ(t.channel(35, 0), i % 2 ? shadow : lit);
    }
    s.rotate_from = 5;
    t.world->instances[1].world[3] = 0.5f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(35, 0), shadow);
    CHECK_EQ(t.renderer.stats().shadow_maps, 3u);
    s.rotate_from = 2;
    t.world->cut = true;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    t.world->cut = false;
    // The third map no longer holds the occluder. Across its shell
    // the receiver must see a blend with map four, then its full shadow.
    s.clip[2][3] = 3.0f;
    s.sphere[2][0] = 0.11f;
    s.sphere[2][2] = 0.2f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(35, 0), lit);
    s.sphere[2][0] -= 0.875f;
    REQUIRE(t.draw());
    CHECK(t.channel(35, 0) > shadow + 10);
    CHECK(t.channel(35, 0) < lit - 10);
    s.sphere[2][0] -= 0.25f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(35, 0), shadow);

    // Enter map three where the second sphere ended just short.
    // It still covers the receiver and the last two projections miss.
    s.clip[2][3] = 0;
    s.clip[3][3] = s.clip[4][3] = 3;
    s.sphere[2][0] = 0.11f;
    s.sphere[2][2] = 1.205f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(35, 0), shadow);

    // Approach the same shadow. First inside the entry shell and then
    // closer than the original sphere. The other fits miss the receiver.
    for (unsigned i = 1; i < 5; ++i) s.clip[i][3] = 3;
    s.sphere[0][0] = 0.11f;
    for (float center : {1.10f, 1.22f}) {
        s.sphere[0][2] = center;
        REQUIRE(t.draw());
        CHECK_EQ(t.channel(35, 0), shadow);
    }
}

// A cloth in the wind is drawn into the two nearest maps in each picture and into the third at its turn, once in three. The last two have it at rest and
// are kept, until it moves as a whole.
NXTEST(cloth_in_the_far_maps) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 5;
    s.inverse_fade = 4;
    for (unsigned i = 0; i < 5; ++i) {
        auto* m = s.clip[i];
        m[0] = m[5] = m[10] = 0.5f;
        m[2] = -0.5f;
        m[11] = 0.25f;
        if (i == 4) continue;                      // it alone covers what is looked at
        s.sphere[i][2] = -1;
        s.sphere[i][3] = 1;
        s.texel[i] = 1.0f / 2048;
        s.bias[i] = 0.002f;
    }
    own::Material cloth;
    cloth.id = 1;
    cloth.sway = own::Sway::Cloth;
    cloth.extra[0] = cloth.extra[1] = cloth.extra[2] = 0.01f;      // too little to be seen here
    t.world->materials = {{}, cloth};
    auto& hung = t.world->instances[1];
    hung.material_index = 1;
    hung.object = 42;
    hung.mover = 1;
    t.world->wind[0] = -1;
    t.world->wind[3] = 1;
    const auto draw = [&](int pictures) {
        for (; pictures > 0; --pictures) {
            t.world->time += 0.1f;
            if (!t.draw()) return false;
        }
        return true;
    };
    const auto drawn_in_three = [&] {
        uint32_t maps = 0;
        for (int i = 0; i < 3; ++i) {
            if (!draw(1)) return ~0u;
            CHECK_EQ(t.renderer.stats().shadow_copies, 2u);
            maps += t.renderer.stats().shadow_maps;
        }
        return maps;
    };
    REQUIRE(draw(1));
    CHECK_EQ(t.renderer.stats().shadow_maps, 5u);
    const int shadow = t.channel(19, 0), lit = t.channel(35, 0);
    CHECK(lit > shadow + 60);
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(drawn_in_three(), 1u);
        CHECK_EQ(t.channel(19, 0), shadow);
    }
    hung.world[3] = 0.5f;                          // each of the three has its turn
    REQUIRE(draw(3));
    CHECK(t.channel(19, 0) > shadow + 60);
    CHECK_EQ(t.channel(35, 0), shadow);
    REQUIRE(draw(30));                             // and is kept again once it has been still for a while
    CHECK_EQ(drawn_in_three(), 1u);
    CHECK_EQ(t.channel(35, 0), shadow);
}

// Whether a sun map holds a box is worked out four numbers at a time. Each answer is that of one at a time, also where they are not known or no numbers at all.
NXTEST(boxes_that_a_sun_map_holds) {
    const auto in = [](const own::Bounds& b, const float* w, const float* clip) {
        if (b.extent[0] < 0) return true;
        for (int axis = 0; axis < 2; ++axis) {
            const float* row = clip + 4 * axis;
            const auto component = [&](int i) { return row[0] * w[i] + row[1] * w[i + 4] + row[2] * w[i + 8]; };
            float center = row[3] + component(3), radius = 0;
            for (int j = 0; j < 3; ++j) {
                const float scale = component(j);
                center += scale * b.center[j];
                radius += std::abs(scale) * b.extent[j];
            }
            if (std::abs(center) > 1.01f + radius) return false;
        }
        return true;
    };
    std::mt19937 random(7);
    const auto any = [&](float most) { return std::uniform_real_distribution<float>(-most, most)(random); };
    constexpr float kOdd[] = {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 0.0f, -0.0f};
    uint32_t wrong = 0, held = 0, all = 0;
    struct Thing { own::Bounds b; float w[12]; };
    std::vector<Thing> things(2000);
    for (size_t i = 0; i < things.size(); ++i) {
        auto& [b, w] = things[i];
        for (float& v : w) v = any(1.5f);
        for (int r = 0; r < 3; ++r) w[4 * r + 3] = any(60);
        for (float& v : b.center) v = any(2);
        for (float& v : b.extent) v = std::abs(any(3));
        if (i % 11 == 1) b.extent[0] = b.extent[1] = b.extent[2] = -1;
        if (i % 13 == 2) w[random() % 12] = kOdd[random() % std::size(kOdd)];
        if (i % 17 == 3) b.extent[random() % 3] = kOdd[random() % std::size(kOdd)];
    }
    for (int map = 0; map < 40; ++map) {
        float clip[8];
        for (float& v : clip) v = any(0.05f);
        clip[3] = any(1), clip[7] = any(1);
        for (const Thing& t : things) {
            const bool one = in(t.b, t.w, clip);
            wrong += own::map_holds(t.b, t.w, clip) != one;
            held += one, ++all;
        }
    }
    CHECK_EQ(wrong, 0u);
    CHECK(held > all / 10 && held < all - all / 10);
    // Places that differ little, or in two numbers alike, are not taken for one.
    std::set<uint64_t> seen;
    float place[12] = {1, 0, 0, 5, 0, 1, 0, 6, 0, 0, 1, 7};
    size_t places = 0;
    const auto note = [&] { seen.insert(own::place_hash(place)), ++places; };
    note();
    for (int i = 0; i < 12; ++i) {
        const float was = place[i];
        for (const float v : {was + 0.001f, was + 1, -was - 3}) place[i] = v, note();
        for (int j = 0; j < i; ++j) {
            const float other = place[j];
            place[i] = was + 2, place[j] = other + 2, note();
            place[i] = -(was + 2), place[j] = -(other + 2), note();
            place[j] = other;
        }
        place[i] = was;
    }
    CHECK_EQ(seen.size(), places);
    std::printf("    %u of %u held, %zu places\n", held, all, places);
}

NXTEST(sun_and_caster) {
    Test t;
    REQUIRE(t.init());
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    REQUIRE(t.draw(5));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    // The raised square at x=0..0.4 blocks the light at x=-0.6..-0.2, away from its camera projection.
    const int shadow = t.channel(19, 0), lit = t.channel(54, 0);
    CHECK(lit > shadow + 60);
    CHECK(shadow > 20);
    CHECK_EQ(t.channel(19, 1), t.channel(54, 1));  // only red sunlight is blocked
    t.world->instances[1].world[3] = 0.5f;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    CHECK_EQ(t.channel(19, 0), lit);
    CHECK_EQ(t.channel(35, 0), shadow);
    t.light->shadow_radius[0] = 0.08f;             // use only the far map at the old shadow
    t.world->instances[1].world[3] = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    CHECK_EQ(t.channel(19, 0), shadow);
    t.light->shadow_strength = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), lit);
    t.light->exposure = 0.25f;
    REQUIRE(t.draw());
    CHECK(t.channel(19, 0) < lit - 40);
    // With settings for the picture its last step sets the exposure, and the light's own estimate is not applied as well.
    REQUIRE(t.draw(1, true));
    const int settings = t.channel(19, 0);
    t.light->exposure = 1;
    REQUIRE(t.draw(1, true));
    CHECK_EQ(t.channel(19, 0), settings);
    t.light->sun_direction[2] *= -1;
    REQUIRE(t.draw());
    CHECK(t.channel(19, 0) <= shadow);            // a sun from below adds nothing to the light of the sky
}

// Red sun through a thin surface, which is thicker up the picture: as much as the mesh and the material say, less in a shadow but not below the
// light's least, and most of it where the surface looks away from the sun.
NXTEST(light_through) {
    Test t;
    REQUIRE(t.init());
    own::Material m;
    m.id = 5;
    t.world->materials = {m};
    for (auto& i : t.world->instances) i.material_index = 0;
    for (auto& d : t.world->draws) d.geometry.uv2 = {kAddress, sizeof(Mesh::vertex), 24, VK_FORMAT_R32G32_SFLOAT};
    const auto red = [&](int x) { CHECK(t.draw()); return t.channel(x, 0); };
    const int shadow = red(19), lit = red(54);
    t.light->through_always = 0.6f;
    t.light->through_shade = 0;
    CHECK_EQ(red(54), lit);                        // not a thin material
    t.world->materials[0].through = 1;
    CHECK(red(54) > lit + 5);
    CHECK_EQ(t.channel(19, 0), shadow);
    CHECK_EQ(t.channel(54, 1), t.channel(19, 1));  // only the sun's red
    t.light->through_shade = 0.5f;
    const int some = red(19);
    CHECK(some > shadow + 5);
    t.world->materials[0].through_shaded = false;
    const int all = red(19);
    CHECK(all > some + 5);
    t.world->materials[0].through = 0.5f;
    CHECK(red(19) < all - 5);
    // The sun behind it: the share that turns with the surface is there now, and was not with the sun in front.
    t.world->materials[0].through = 1;
    t.light->through_always = 0;
    t.light->through_turned = 1;
    t.light->through_power = 2;
    t.light->shadow_strength = 0;
    const int front = red(54);
    t.light->sun_direction[2] *= -1;
    const int behind = red(54);
    t.light->through_turned = 0;
    const int none = red(54);
    CHECK(behind > none + 20);
    // In the two plain maps it does not lie in its own shadow.
    t.light->through_turned = 1;
    t.light->shadow_strength = 1;
    t.light->through_shade = 0;
    t.world->materials[0].through_shaded = true;
    CHECK_EQ(red(54), behind);
    t.light->through_turned = 0;
    t.light->sun_direction[2] *= -1;
    CHECK(front >= red(54));
}

// Thin cloth seen from its side without sun, and something that hangs behind it on the sunny one, in maps as the game has them: a step of 0.04 along the
// normal, 0.1 allowed along the light. The step leads away from the sun, so what hangs 0.06 or more behind the cloth shades it.
NXTEST(light_through_step) {
    Test t;
    REQUIRE(t.init());
    own::Material m;
    m.id = 5;
    m.through = 1;
    t.world->materials = {m};
    for (auto& i : t.world->instances) i.material_index = 0;
    for (auto& d : t.world->draws) d.geometry.uv2 = {kAddress, sizeof(Mesh::vertex), 24, VK_FORMAT_R32G32_SFLOAT};
    t.light->sun_direction[0] = t.light->sun_direction[1] = 0;
    t.light->sun_direction[2] = -1;
    t.light->through_always = 1;
    t.light->through_turned = t.light->through_shade = 0;
    auto& s = t.world->sun;
    s.count = 2;
    s.inverse_fade = 4;
    for (unsigned i = 0; i < 2; ++i) {
        auto* c = s.clip[i];
        c[0] = c[5] = 0.5f;
        c[10] = -0.5f;                             // depth 0.5 for 1 along the light, more towards the sun
        c[11] = 0.75f;
        s.texel[i] = 1.0f / 2048;
        s.normal[i] = 0.04f;
        s.bias[i] = 0.05f;
        s.sphere[i][2] = 0.2f;
        s.sphere[i][3] = 2;
    }
    const auto red = [&](float behind, int x) { t.world->instances[1].world[11] = 0.2f - behind; CHECK(t.draw()); return t.channel(x, 0); };
    const int open = red(0.03f, 54);
    CHECK_EQ(red(0.03f, 38), open);                // too near to count
    const int shaded = red(0.1f, 38);
    CHECK(shaded < open - 20);
    CHECK_EQ(red(0.1f, 54), open);                 // beside it: its own sheet does not count
    CHECK_EQ(red(0.17f, 38), shaded);
}

// Walk towards the raised square. Its shadow must survive the change from the far map to
// the near map and the loss of the square from the camera's own draw list.
NXTEST(approach_offscreen_caster) {
    Test t;
    REQUIRE(t.init());
    t.world->shadow_draws = t.world->draws;
    t.light->shadow_radius[0] = 0.6f;
    t.light->shadow_radius[1] = 8;
    for (float distance : {5.0f, 2.0f, 1.0f, 0.5f}) {
        t.perspective(-0.4f, 0);
        t.world->view_projection[15] = 0.2f + distance;
        if (distance <= 1) t.world->draws.resize(1);
        REQUIRE(t.draw());
        CHECK(t.channel(32, 0) + 60 < t.channel(32 + int(0.35f * kSide / (2 * distance)), 0));
    }
}

// A real split can start ahead of the eye. Its entrance has no
// overlap with the next map. Even the back of the first sphere must
// stay dark when walking up to the shadow of an off-screen object.
NXTEST(approach_first_split) {
    Test t;
    REQUIRE(t.init());
    auto& s = t.world->sun;
    s.count = 2;
    s.inverse_fade = 4.0f;
    s.sphere[0][0] = -0.4f;
    s.sphere[0][2] = -2.6f;
    s.sphere[0][3] = 2;
    for (unsigned i = 0; i < 2; ++i) {
        auto* m = s.clip[i];
        m[0] = 0.5f;
        m[2] = -0.5f;
        m[3] = i ? 10.0f : -1.1f;  // second square cannot cover the eye
        m[5] = 0.5f;
        m[10] = 0.05f;
        m[11] = 0.5f;
        s.texel[i] = 1.0f / 1024;
        s.bias[i] = 0.002f;
    }
    t.world->shadow_draws = t.world->draws;
    t.world->draws.resize(1);
    for (float distance : {2.0f, 1.0f, 0.5f, 0.25f}) {
        t.perspective(-0.4f, 0);
        t.world->view_projection[15] = 0.2f + distance;
        REQUIRE(t.draw());
        CHECK(t.channel(32, 0) + 60 < t.channel(32 + int(0.23f * kSide / (2 * distance)), 0));
    }
}

NXTEST(beyond_shadow_near_plane) {
    Test t;
    REQUIRE(t.init());
    if (!t.dev->features().depth_clamp) return;
    REQUIRE(t.draw());
    const int shadow = t.channel(19, 0);
    t.light->shadow_depth = 0.4f;   // the receiver stays inside, the raised square is entirely beyond the near plane
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), shadow);
}

NXTEST(perspective_cache) {
    Test t;
    REQUIRE(t.init());
    const auto check = [&](float x, float yaw, uint32_t maps) {
        t.perspective(x, yaw);
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, maps);
    };
    check(0, 0, 2);
    check(0.01f, 0, 0);
    check(0.3f, 0, 1);
    check(1, 0, 2);
    check(1, 0.01f, 0);
    check(1, 0.65f, 2);
    check(std::numeric_limits<float>::quiet_NaN(), 0, 0);
    check(0, 0, 2);
    t.light->shadow_radius[1] = std::numeric_limits<float>::infinity();
    check(2, 0, 0);
    t.light->shadow_radius[1] = 4;
    check(2, 0, 2);
}

NXTEST(caster_retries) {
    Test t;
    REQUIRE(t.init());
    auto bad = t.world->draws[0];
    ++bad.geometry.index_address;  // permanent misalignment
    t.world->draws.push_back(bad);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    --t.world->draws.back().geometry.index_address;
    t.world->draws.back().geometry.position.address += sizeof(Mesh);  // resolve fails
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    REQUIRE(t.draw(7));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    REQUIRE(t.draw(8));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    REQUIRE(t.draw(8));
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
}

NXTEST(missing_light) {
    Test t;
    REQUIRE(t.init());
    REQUIRE(t.draw());
    const auto pixels = t.pixels;
    const auto light = t.light;
    t.light.reset();
    REQUIRE(t.draw());
    CHECK(t.pixels == pixels);
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.light = light;
    REQUIRE(t.draw());
    CHECK(t.pixels == pixels);
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.light.reset();
    REQUIRE(t.draw(5));
    CHECK(t.pixels != pixels);
    t.light = light;
    REQUIRE(t.draw());
    CHECK(t.pixels == pixels);
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
}

NXTEST(part_shadow) {
    struct Caster : own::Part {
        const char* label = "caster";
        const char* name() const override { return label; }
        bool init(const own::Shared&) override { return true; }
        void shutdown() override {}
        own::ShadowCasters casters;
        own::ShadowCasters shadow_casters(const own::Context&) const override { return casters; }
        unsigned still[2] = {}, moving[2] = {};
        uint32_t tile[16] = {};
        bool clamp = false;
        void draw_shadow(own::Context& c, const own::ShadowView& v) override {
            if (v.person) tile[v.person - 1] = v.size;
            ++(v.moving ? moving : still)[v.cascade];
            clamp = v.depth_clamp;
            VkClearAttachment a = {};
            a.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            a.clearValue.depthStencil.depth = 0.9f;
            VkClearRect rect = {{{0, 0}, {v.size / 4, v.size / 4}}, 0, 1};
            vkCmdClearAttachments(c.cb, 1, &a, 1, &rect);
        }
    };
    Test t;
    REQUIRE(t.init());
    own::Shared shared;
    shared.dev = t.dev.get();
    own::Lighting lights;
    REQUIRE(lights.init(shared));
    std::unique_ptr<own::Part> parts[] = {std::make_unique<Caster>()};
    auto& caster = static_cast<Caster&>(*parts[0]);
    own::FrameScene scene;
    scene.world = t.world;
    scene.light = t.light;
    own::FrameUniforms u{};
    own::Context c;
    c.scene = &scene;
    c.parts = parts;
    c.uniforms = &u;
    const auto frame = [&] {
        ++c.number;
        c.stats = {};
        CHECK(t.dev->submit_once([&](VkCommandBuffer cb) {
            c.cb = cb;
            lights.prepare(c);
        }));
    };
    frame();  // no world part running
    CHECK_EQ(c.stats.shadow_maps, 0u);
    caster.casters = {37, true};
    for (unsigned i = 0; i < 6; ++i) {
        frame();
        CHECK_EQ(c.stats.shadow_maps, i ? 0u : 2u);
        CHECK_EQ(c.stats.shadow_copies, 2u);
        for (int j = 0; j < 2; ++j) {
            CHECK_EQ(caster.still[j], 1u);
            CHECK_EQ(caster.moving[j], i + 1);
        }
    }
    CHECK(caster.clamp == t.dev->features().depth_clamp);
    caster.casters.moving = false;
    frame();
    CHECK_EQ(c.stats.shadow_maps, 0u);
    CHECK_EQ(c.stats.shadow_copies, 0u);  // switch straight back to the static depth
    frame();
    CHECK_EQ(c.stats.shadow_copies, 0u);
    caster.casters.still++;
    frame();
    CHECK_EQ(c.stats.shadow_maps, 2u);
    // A cleared sun plus the character pass: ignore other parts, even with moving casters.
    t.world->sun_shadows = false;
    t.world->self_shadows = 1;
    auto& map = t.world->personal[0];
    map.size = 2048;
    map.clip[0] = map.clip[5] = map.clip[10] = 1;
    caster.casters = {0, false, true};
    for (auto& x : t.light->sun_color) x = 0;
    frame();
    CHECK_EQ(c.stats.shadow_maps, 0u);
    caster.label = "characters";
    frame();
    CHECK_EQ(c.stats.shadow_maps, 0u);    // only a personal tile, no shared map
    CHECK_EQ(c.stats.shadow_copies, 0u);
    CHECK_EQ(caster.moving[0], 7u);
    CHECK_EQ(caster.moving[1], 6u);
    CHECK_EQ(caster.tile[0], 2048u);
    map.fade = 1;
    frame();
    CHECK_EQ(caster.moving[0], 7u);
    c.extent.height = 1000;
    map.fade = 0;
    map.actor = 7;
    map.height = 0.20f;
    frame();
    CHECK_EQ(caster.tile[0], 384u);
    map.height = 0.26f;
    frame();
    CHECK_EQ(caster.tile[0], 384u);   // near the 384 / 512 boundary
    ++map.actor;
    frame();
    CHECK_EQ(caster.tile[0], 512u);   // a different actor in the same slot starts fresh
    map.height = 0.20f;
    frame();
    CHECK_EQ(caster.tile[0], 384u);
    map.height = 0.26f;
    t.world->cut = true;
    frame();
    CHECK_EQ(caster.tile[0], 512u);
    t.world->cut = false;
    // A broadside mount spans more pixels horizontally than vertically.
    // At half resolution size it by the full picture on both axes.
    c.extent = {1280, 720};
    c.area.extent = {640, 720};    // the split view draws half of it, at the same scale
    map.width = .4f;
    map.height = .125f;
    frame();
    CHECK_EQ(caster.tile[0], 768u);
    u.jitter[2] = -1;
    frame();
    CHECK_EQ(caster.tile[0], 1536u);
    u.jitter[2] = 0;
    map.width = 0;
    c.extent = {0, 1000};
    c.area.extent = {};
    t.world->self_shadows = 16;
    for (uint32_t j = 0; j < 16; ++j) {
        auto& m = t.world->personal[j];
        m = map;
        m.actor = j + 100;
        m.height = 1;
        m.size = j == 0 ? 2048 : j <= 5 ? 1024 : 512;
    }
    frame();
    CHECK_EQ(c.stats.personal_maps, 16u);
    for (uint32_t j = 0; j < 16; ++j)
        CHECK_EQ(caster.tile[j], j == 0 ? 1536u : j <= 5 ? 1024u : 512u);
    t.world->self_shadows = 0;
    frame();
    CHECK_EQ(c.stats.shadow_maps, 0u);
    lights.shutdown(shared);
}

NXTEST(reordered_casters) {
    Test t;
    REQUIRE(t.init());
    t.perspective(0, 0);
    t.world->draws.back().geometry.index_count = 3;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    for (int i = 1; i <= 8; ++i) {
        std::swap(t.world->draws[0], t.world->draws[1]);
        t.perspective(0, 0.005f * i);
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
        CHECK_EQ(t.renderer.stats().shadow_copies, 0u);
    }
    t.world->draws.back().geometry.index_count = 6;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    t.world->draws.resize(1);
    t.world->draws.front().instance_count = 2;
    std::swap(t.world->instances[0], t.world->instances[1]);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.perspective(0, 0.65f);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
}

NXTEST(shadow_only) {
    Test t;
    REQUIRE(t.init());
    auto& s = *t.world;
    auto caster = s.draws.back();
    s.draws.pop_back();
    REQUIRE(t.draw());
    const int lit = t.channel(19, 0);
    const int background = t.channel(35, 0);
    caster.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    s.shadow_draws.push_back(caster);
    REQUIRE(t.draw());
    CHECK(t.channel(19, 0) + 60 < lit);
    CHECK_EQ(t.channel(35, 0), background);
    CHECK_EQ(t.renderer.stats().draws, 1u);
    auto far = s.instances.back();
    far.world[3] = 50;
    s.instances.push_back(far);
    caster.first_instance = 2;
    s.shadow_draws.push_back(caster);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    s.instances.back().world[3] = 4;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 1u);   // first frame inside the second square
    REQUIRE(t.draw(9));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    std::swap(s.shadow_draws[0], s.shadow_draws[1]);
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.perspective(0, 0);
    REQUIRE(t.draw());
    for (unsigned i = 1; i <= 10; ++i) {
        t.perspective(0, 0.005f * i);
        if (i & 1) s.draws.push_back(caster);
        else s.draws.pop_back();
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    }
}

// The shadow of a thing that fades and takes it along: thinner with each step, gone with the last one, and whole again as before.
NXTEST(shadow_that_thins_out) {
    Test t;
    REQUIRE(t.init());
    auto& s = *t.world;
    auto caster = s.draws.back();
    s.draws.pop_back();
    caster.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    REQUIRE(t.draw());
    const auto shade = [&] {
        int sum = 0;
        for (int x = 16; x < 24; ++x) sum += t.channel(x, 0);
        return sum;
    };
    const int lit = shade();
    s.shadow_draws = {caster};
    REQUIRE(t.draw());
    const int whole = shade();
    CHECK(whole + 8 * 60 < lit);
    int before = whole;
    for (const float left : {0.8f, 0.5f, 0.2f}) {
        s.shadow_draws[0].dots = own::shadow_dots(left);
        REQUIRE(t.draw());
        const int now = shade();
        std::printf("    %.1f left: %d, whole %d, lit %d\n", left, now, whole, lit);
        CHECK(now > before + (lit - whole) / 8 && now < lit);
        before = now;
    }
    s.shadow_draws[0].dots = own::shadow_dots(0.01f);
    REQUIRE(t.draw());
    CHECK_EQ(shade(), lit);
    s.shadow_draws[0].dots = own::shadow_dots(1);
    REQUIRE(t.draw());
    CHECK_EQ(shade(), whole);
    CHECK_EQ(t.renderer.stats().shadow_dropped, 0u);
    // In the camera's own list, which stands in where there is none of the sun, the dots are those of a change of detail.
    s.draws.push_back(caster);
    s.shadow_draws.clear();
    REQUIRE(t.draw());
    const int from_camera = shade();
    s.draws.back().dots = own::dots(0.01f, false);
    REQUIRE(t.draw());
    CHECK_EQ(shade(), from_camera);
}

// A card that cannot read the vertices of a mesh: its shadow is left out, the log says so once, and the other shadows stay.
NXTEST(shadow_of_an_unknown_format) {
    struct Hears {
        int said = 0;
        Hears() { log_set_sink([](LogLevel, const char* line, void* me) { static_cast<Hears*>(me)->said += std::strstr(line, "cannot read vertices of format") != nullptr; }, this); }
        ~Hears() { log_set_sink(nullptr, nullptr); }
    } hears;
    Test t;
    REQUIRE(t.init());
    auto& s = *t.world;
    auto caster = s.draws.back();
    s.draws.pop_back();
    caster.bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    auto odd = caster;
    odd.geometry.position.format = VK_FORMAT_BC7_UNORM_BLOCK;      // no card reads vertices of it
    REQUIRE(t.draw());
    const int lit = t.channel(19, 0);
    s.shadow_draws = {odd};
    REQUIRE(t.draw() && t.draw());
    CHECK_EQ(t.channel(19, 0), lit);
    CHECK_EQ(hears.said, 1);
    s.shadow_draws = {odd, caster};
    REQUIRE(t.draw() && t.draw());
    CHECK(t.channel(19, 0) + 60 < lit);
    CHECK_EQ(hears.said, 1);
}

NXTEST(rigid_layer) {
    Test t;
    REQUIRE(t.init());
    auto& s = *t.world;
    s.shadow_draws = {s.draws.back()};
    s.draws.pop_back();
    auto& o = s.instances[1];
    o.object = 42;
    o.mover = 1;
    REQUIRE(t.draw());
    const int shadow = t.channel(19, 0), lit = t.channel(35, 0);
    CHECK(lit > shadow + 60);
    for (int i = 0; i < 7; ++i) {
        o.world[3] = (i & 1) ? 0 : 0.5f;
        REQUIRE(t.draw());
        CHECK_EQ(t.renderer.stats().shadow_maps, i ? 0u : 2u);
        CHECK_EQ(t.renderer.stats().shadow_copies, 2u);
        CHECK_EQ(t.channel(19, 0), i & 1 ? shadow : lit);
        CHECK_EQ(t.channel(35, 0), i & 1 ? lit : shadow);
    }
    REQUIRE(t.draw(24));
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    CHECK_EQ(t.renderer.stats().shadow_copies, 0u);
    CHECK_EQ(t.channel(35, 0), shadow);
    t.renderer.discard();
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    s.shadow_draws.clear();
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(35, 0), lit);
}

NXTEST(dome_weights) {
    Test t;
    REQUIRE(t.init());
    for (unsigned i = 0; i < 3; ++i) {
        t.light->sun_color[i] = 0;
        t.light->sky_color[i] = i == 0 ? 0.6f : 0;
        t.light->ground_color[i] = i == 2 ? 0.6f : 0;
    }
    REQUIRE(t.draw());
    const int red = t.channel(19, 0), blue = t.channel(19, 2);
    auto dome = std::make_shared<own::Dome>();
    for (size_t i = 0; i < dome->rg.size(); i += 2) dome->rg[i] = 255;
    t.light->dome = dome;
    REQUIRE(t.draw(6));
    CHECK(t.channel(19, 0) > red + 15);
    CHECK(t.channel(19, 2) + 15 < blue);
    // The channels are independent. This cube gives full light from both.
    auto both = std::make_shared<own::Dome>();
    both->rg.fill(255);
    t.light->dome = both;
    REQUIRE(t.draw());
    CHECK(t.channel(19, 0) > red + 15);
    CHECK(t.channel(19, 2) > blue + 15);
    t.light->dome.reset();
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 0), red);
    CHECK_EQ(t.channel(19, 2), blue);
}

NXTEST(ambient_probe_and_weather) {
    Test t;
    REQUIRE(t.init());
    ImageDesc desc;
    REQUIRE(t.dev->create_image(desc, &mask) == VK_SUCCESS);
    desc.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    desc.array_layers = 6;
    REQUIRE(t.dev->create_image(desc, &cube) == VK_SUCCESS);
    REQUIRE(t.dev->submit_once([&](VkCommandBuffer cb) {
        const auto clear = [&](Image& image, unsigned layers) {
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, layers);
            const VkClearColorValue color = {{0, 0, 0.2f, 1}};
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            vkCmdClearColorImage(cb, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, layers);
        };
        clear(mask, 1);
        clear(cube, 6);
    }));
    REQUIRE(t.draw());
    const int blue = t.channel(19, 2), red = t.channel(19, 0), lit = t.channel(54, 0);
    t.light->irradiance = 7;
    REQUIRE(t.draw());
    CHECK(t.channel(19, 2) > blue + 40);
    CHECK(t.channel(19, 0) >= red && t.channel(19, 0) <= red + 2);   // no light from all around is below a thousandth
    t.light->irradiance = 8;  // unavailable
    t.light->shadow_tint[0] = 0.25f;
    t.light->shade_area = 0.4f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 2), blue);
    CHECK(t.channel(19, 0) > red + 20);
    CHECK_EQ(t.channel(54, 0), lit);
    t.light->cloud_mask[0] = t.light->cloud_mask[1] = 9;
    t.light->cloud_period[0] = t.light->cloud_period[1] = 10;
    t.light->cloud_amount = 1;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 0), t.channel(19, 0));
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    t.light->cloud_mask[1] = 10;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 0), lit);

    // The cube is pure blue. Adding it changes the red channel only through the meter, once the sky gives less by the least light of a cube.
    // A stopped adaptation holds exposure until the eye starts anew.
    t.picture = std::make_shared<own::Effects>();
    t.picture->bloom.strength = 0;
    t.picture->tone.wide = false;   // keep the blue probe out of red through the tone curve
    auto& e = t.picture->exposure;
    e.spot = e.by_light = true;
    e.brighter_speed = e.darker_speed = 0;
    t.light->cloud_amount = 0;
    t.light->sun_color[0] = 0.03f;
    for (auto& v : t.light->sky_color) v = 0.02f;
    REQUIRE(t.draw());
    const int open = t.channel(54, 0);
    t.light->irradiance = 7;
    t.light->sky_color[0] -= 2 * 3.14159265f * 1e-3f;   // half of the sky is seen from here
    REQUIRE(t.draw());
    CHECK(std::abs(t.channel(54, 0) - open) <= 1);
    t.world->cut = true;            // another camera is not enough
    REQUIRE(t.draw());
    CHECK(std::abs(t.channel(54, 0) - open) <= 1);
    t.world->cut = false;
    e.starts = 1;
    REQUIRE(t.draw());
    e.brighter_speed = e.darker_speed = 1e6f;
    CHECK(t.channel(54, 0) + 10 < open);
    const int with_probe = t.channel(54, 0);
    e.lift = {1, 1};
    REQUIRE(t.draw());
    CHECK(t.channel(54, 0) > with_probe + 10);
    // People have a curve of their own at the same place, and leave the picture as it is.
    const auto pixels = t.pixels;
    const auto people = [&] {
        t.dev->wait_idle();
        return static_cast<const float*>(t.measured.mapped)[3];
    };
    t.ask_exposure = true;
    REQUIRE(t.draw());
    CHECK(std::abs(people() - 1) < 1e-4f);
    e.people.on = true;
    e.people.lift = {3, 3, 3};
    REQUIRE(t.draw());
    CHECK(std::abs(people() - 4) < 1e-3f);
    CHECK(t.pixels == pixels);
    e.people.lift.clear();
    e.people.offset = 2;
    REQUIRE(t.draw());
    CHECK(std::abs(people() - 0.125f) < 1e-4f);
    e.people = {};
    t.ask_exposure = false;
    e.lift.clear();
    e.visibility_floor = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 0), with_probe);
    t.light->irradiance = 0;
    for (auto& v : t.light->sky_color) v = 0;
    REQUIRE(t.draw());
    CHECK(t.channel(54, 0) > with_probe);      // no light at the place: the eye opens

    // Aim the meter behind the large plane. All rays meet it before reaching the sun.
    // The meter sees the plane's shadow only when the minimum visibility allows it.
    t.light->sun_direction[0] = 0;
    t.light->sun_direction[1] = t.light->sun_direction[2] = 0.70710678f;
    t.light->sun_color[1] = t.light->sun_color[2] = 0.3f;
    for (auto& v : t.light->sky_color) v = 0.05f;
    e.position[1] = -0.55f;
    e.position[2] = -0.35f;
    e.visibility_floor = 1;
    REQUIRE(t.draw());
    const int in_sun = t.channel(54, 0);
    e.visibility_floor = 0;
    REQUIRE(t.draw());
    CHECK(t.channel(54, 0) > in_sun + 10);

    // No light at all there, after a bright place: the eye opens as far as the curves and limits let it, and people's too. It does not stay.
    t.ask_exposure = true;
    const auto now = [&](int i) {
        t.dev->wait_idle();
        t.dev->invalidate_buffer(t.measured);
        return static_cast<const float*>(t.measured.mapped)[i];
    };
    e.visibility_floor = 1;
    // The game's eye began in a picture that ours did not draw, with other curves: the same as if ours had drawn it.
    {
        const auto kept = e;
        const auto first = [&] { e.lift = {1.5f, 1.5f}; e.people.on = true; e.people.lift = {1, 1}; e.clock = 20; ++e.starts; };
        e.brighter_speed = 0.4f;
        e.darker_speed = 0.8f;
        for (const double went : {0.0, 0.2}) {
            first();
            REQUIRE(t.draw());
            const auto began = std::make_shared<own::Exposure>(e);
            const float start = now(0);
            e.lift = {1.05f, 1.05f};
            e.clock += went;
            REQUIRE(t.draw());
            const float right[] = {now(0), now(3)};
            CHECK(went > 0 ? right[0] < 0.99f * start : right[0] == start);
            ++e.starts;
            REQUIRE(t.draw());
            CHECK(std::abs(now(0) / start - std::exp2(-0.45f)) < 1e-3f);     // without knowing it: at once at the new goal
            t.picture->eye_began = began;
            ++e.starts;
            REQUIRE(t.draw());
            CHECK(std::abs(now(0) / right[0] - 1) < 1e-4f && std::abs(now(3) / right[1] - 1) < 1e-4f);
            t.picture->eye_began = nullptr;
        }
        const uint32_t starts = e.starts;
        e = kept;
        e.starts = starts + 1;
    }
    // The sun of a new shot comes a picture after the cut: the eye goes there from the light of the cut's picture, at its own speed.
    {
        const auto kept = e;
        const auto sun = [&](float part) { for (float& v : t.light->sun_color) v *= part; };
        const auto show = [&](uint32_t starts, double clock) {
            e.starts = starts;
            e.clock = clock;
            const bool drawn = t.draw();
            return drawn ? std::log2(now(0)) : -1000.0f;
        };
        e.brighter_speed = 7.2f;
        e.darker_speed = 8;
        const float new_shot = show(kept.starts + 1, 30);
        CHECK(std::abs(show(kept.starts + 1, 30.1) - new_shot) < 1e-3f);
        sun(0.5f);
        const float old_shot = show(kept.starts + 2, 30);
        CHECK(old_shot > new_shot + 0.5f);
        sun(2);
        for (int i = 1; i < 6; ++i) {
            const float left = std::exp(-7.2f / 30 * static_cast<float>(i));
            CHECK(std::abs(show(kept.starts + 2, 30 + i / 30.0) - (new_shot + (old_shot - new_shot) * left)) < 3e-3f);
        }
        e = kept;
        e.starts = kept.starts + 3;
    }
    REQUIRE(t.draw());
    const float before = now(0);
    // A tenth of the points is left out at each end: the thin edge of a shadow on the square changes nothing, a soft one
    // a step at most (the mean is cut down to one), half of the square more.
    {
        const float lit = now(8), at = e.position[2], step = (e.lift_to - e.lift_from) / 254;
        int edges = 0, halves = 0;
        e.visibility_floor = 0;
        for (int i = 0; i <= 60; ++i) {
            e.position[2] = at + 0.05f * static_cast<float>(i - 30);
            REQUIRE(t.draw());
            const float sun = now(6);
            if (sun > 0.94f && sun < 0.995f) { edges += now(8) == lit; CHECK(now(8) > lit - 1.5f * step); }
            if (sun > 0.3f && sun < 0.7f) { ++halves; CHECK(now(8) < lit - 1.5f * step); }
        }
        CHECK(edges > 0 && halves > 0);
        e.position[2] = at;
    }
    // At a fixed target +116 is exact, even outside every map. The normal
    // meter sees full sun there regardless of the minimum.
    e.position[0] = 10000;
    e.visibility_floor = 0;
    REQUIRE(t.draw());
    CHECK_EQ(now(6), 1.0f);
    e.alternate_probe = true;
    t.light->surroundings.fixed_read = true;
    REQUIRE(t.draw());
    CHECK_EQ(now(6), 0.0f);
    const float shaded = now(0);
    e.visibility_floor = 0.25f;
    REQUIRE(t.draw());
    CHECK_EQ(now(6), 0.25f);
    CHECK(now(0) > before && now(0) < shaded);
    e.visibility_floor = 1;
    REQUIRE(t.draw());
    CHECK_EQ(now(6), 1.0f);
    CHECK_EQ(now(0), before);
    e.alternate_probe = false;
    e.position[0] = 0;
    e.visibility_floor = 0;
    for (auto& v : t.light->sky_color) v = 0;
    for (auto& v : t.light->ground_color) v = 0;
    e.people.on = true;
    e.people.lift = {-2, 0};
    REQUIRE(t.draw());
    CHECK(std::abs(now(1) - e.lift_from) < 0.06f);
    CHECK(std::abs(now(4) - (e.lift_from + 2)) < 0.06f);
    CHECK(now(0) > before * 8);
}

NXTEST(rooms) {
    static std::chrono::steady_clock::time_point current;
    current = {};
    Test t([] { return current += std::chrono::milliseconds(100); });
    REQUIRE(t.init());
    const auto gray = [&](uint64_t handle, float value, float first_side = -1) {
        ImageDesc desc;
        desc.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        desc.array_layers = 6;
        desc.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        Image& image = cubes[handle];
        return t.dev->create_image(desc, &image) == VK_SUCCESS && t.dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
            const VkClearColorValue color = {{value, value, value, 1}};
            const float first = first_side < 0 ? value : first_side;
            const VkClearColorValue other = {{first, first, first, 1}};
            const VkImageSubresourceRange side = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 1, 5};
            vkCmdClearColorImage(cb, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &other, 1, &side);
            vkCmdClearColorImage(cb, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
        });
    };
    REQUIRE(gray(20, 0.02f) && gray(21, 0.08f) && gray(22, 0.04f) && gray(23, 0.001f) && gray(24, 0.5f));
    t.world->draws.pop_back();
    t.world->instances[0].material_index = 0;
    t.world->materials.resize(1);
    own::Material& m = t.world->materials[0];
    own::Light& l = *t.light;
    for (int i = 0; i < 3; ++i) l.sky_color[i] = l.sun_color[i] = 0;
    // The whole place's light alone, at each of three strengths.
    int level[3];
    for (int i = 0; i < 3; ++i) {
        l.irradiance = 20 + i;
        REQUIRE(t.draw());
        level[i] = t.channel(54, 1);
        CHECK_EQ(t.channel(19, 1), level[i]);
    }
    CHECK(level[0] + 10 < level[2] && level[2] + 10 < level[1]);
    // A brighter room round one of the pixels. A quarter to its left it counts as much as the place, and their light is mixed by its logarithm.
    l.irradiance = 20;
    own::Surroundings::Box& b = l.surroundings.boxes[0];
    l.surroundings.count = 1;
    b.center[0] = 0.703125f;
    for (int i = 0; i < 3; ++i) {
        b.half[i] = i ? 10.0f : 0.15f;
        b.fade_below[i] = 5;
        b.fade_above[i] = 100;
    }
    b.diffuse = 21;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(19, 1), level[0]);
    CHECK_EQ(t.channel(54, 1), level[1]);
    CHECK(std::abs(t.channel(46, 1) - level[2]) <= 1);
    CHECK_EQ(t.channel(62, 1), level[0]);                 // the other side ends at once
    // Its light does not count for what is marked as indoors.
    b.weight[1] = 0;
    m.indoors = 1;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[0]);
    m.indoors = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[1]);
    // The mesh can say it. Here it says 0 at first, and then its place, 0.7.
    std::swap(b.weight[0], b.weight[1]);
    m.indoors = 0.5f;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[1]);
    m.indoors_in_mesh = true;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[0]);
    for (auto& d : t.world->draws) d.geometry.uv2 = {kAddress, sizeof(Mesh::vertex), 24, VK_FORMAT_R32G32B32_SFLOAT};
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[1]);
    std::swap(b.weight[0], b.weight[1]);
    m.indoors_in_mesh = false;
    m.indoors = 0;
    // What it mirrors. The room has a bright picture and the place a dark one.
    b.mirrored = 24;
    l.surroundings.mirrored = 23;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[1]);
    m.reflectance = 1;
    REQUIRE(t.draw());
    CHECK(t.channel(54, 1) > level[1] + 10);
    CHECK(std::abs(t.channel(19, 1) - level[0]) <= 2);
    // A room with walls. Straight ahead its picture is dark. The middle of the room lies far to the left, so the wall ahead is on the right from there,
    // where the picture is bright.
    REQUIRE(gray(26, 0.001f, 0.5f));
    b.mirrored = 26;
    const auto kept = b;
    b.center[0] = -4;
    b.half[0] = 10;
    for (int i = 0; i < 3; ++i) {
        b.walls[0][i] = i == 2 ? 1.0f : 10.0f;
        b.walls[1][i] = -b.walls[0][i];
    }
    REQUIRE(t.draw());
    const int ahead = t.channel(54, 1);
    b.has_walls = true;
    REQUIRE(t.draw());
    const int bent = t.channel(54, 1);
    CHECK(bent > ahead + 10);
    std::swap(b.walls[0], b.walls[1]);                    // either corner may come first
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), bent);
    b = kept;
    // While its picture is on the way it mirrors the whole place's, and keeps its own light.
    b.mirrored = 99;
    REQUIRE(t.draw());
    CHECK(std::abs(t.channel(54, 1) - level[1]) <= 2);
    // And the other way round.
    b.mirrored = 24;
    b.diffuse = 99;
    REQUIRE(t.draw());
    CHECK(t.channel(54, 1) > level[0] + 10);
    m.reflectance = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[0]);
    // The light never goes below a thousandth, in a room and outside: no step where a black room begins.
    REQUIRE(gray(25, 0));
    l.irradiance = 23;
    REQUIRE(t.draw());
    const int least = t.channel(54, 1);
    l.irradiance = 25;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), least);
    CHECK_EQ(t.channel(19, 1), least);
    l.irradiance = 20;
    // A room without its cubes has the place's light.
    b.mirrored = 99;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 1), level[0]);

    // The receiver stays in the yard. Meter the yard, the room and across the doorway.
    t.picture = std::make_shared<own::Effects>();
    t.picture->bloom.strength = 0;
    auto& e = t.picture->exposure;
    e.spot = e.by_light = true;
    // The eye gets used to a new brightness, also across a cut of the camera. It starts anew where the game asks for it, here at each draw.
    const auto anew = [&] { ++e.starts; return t.draw(); };
    b.diffuse = 21;
    b.center[0] = 5;
    b.half[0] = 1;
    REQUIRE(anew());
    const int yard = t.channel(19, 1);
    e.position[0] = 5;
    REQUIRE(anew());
    const int room = t.channel(19, 1);
    e.position[0] = 6;
    REQUIRE(anew());
    CHECK(room < t.channel(19, 1) && t.channel(19, 1) < yard);
    e.indoors = 1;  // this room only lights outdoor surfaces
    REQUIRE(anew());
    CHECK_EQ(t.channel(19, 1), yard);

    // The fixed meter uses its own rows. Change the camera list and
    // read the actual light at the target, including the 256-lane reduction.
    t.ask_exposure = true;
    e.alternate_probe = true;
    e.visibility_floor = 0.25f;
    e.indoors = 0;
    e.position[0] = 47.5f;
    e.position[1] = 65;
    e.position[2] = -0.74f;
    auto& rooms = l.surroundings;
    rooms.fixed_read = true;
    rooms.fixed_count = 1;
    auto& fixed = rooms.fixed[0] = b;
    std::copy_n(e.position, 3, fixed.center);
    const auto measured = [&](unsigned index) {
        t.dev->wait_idle();
        t.dev->invalidate_buffer(t.measured);
        return static_cast<const float*>(t.measured.mapped)[index];
    };
    REQUIRE(anew());
    const float around = measured(7), light = measured(0);
    CHECK(around > 0.07f);
    CHECK_EQ(measured(6), 0.25f);
    rooms.count = 0;
    REQUIRE(anew());
    CHECK_EQ(measured(7), around);
    CHECK_EQ(measured(0), light);
    // Two equally weighted volumes at the target blend in log space.
    rooms.fixed[1] = fixed;
    rooms.fixed[1].diffuse = 22;
    rooms.fixed_count = 2;
    REQUIRE(anew());
    const float both = measured(7);
    CHECK(std::abs(both - std::sqrt(0.08f * 0.04f)) < 0.001f);
    rooms.count = 1;
    b = fixed;
    REQUIRE(anew());
    CHECK_EQ(measured(7), both);
    rooms.fixed_count = 0;
    REQUIRE(anew());
    const float outside = measured(7);
    CHECK(outside < around);
    // A valid empty selection and an unreadable one both ignore the camera's bright room.
    // In the latter case the first complete result must replace the estimate in one step.
    rooms.fixed_read = false;
    rooms.fixed_count = 1;
    e.brighter_speed = e.darker_speed = 0;
    REQUIRE(anew());
    CHECK_EQ(measured(7), outside);
    CHECK(measured(0) != light);
    const float first = measured(0);
    // Two loading hitches. Refresh the estimate despite zero adaptation speed,
    // and start from the actual room as soon as its light arrives.
    current += std::chrono::milliseconds(650);
    l.irradiance = 22;
    REQUIRE(t.draw());
    CHECK(measured(0) != first);
    current += std::chrono::milliseconds(650);
    l.irradiance = 20;
    rooms.fixed_read = true;
    REQUIRE(t.draw());
    CHECK_EQ(measured(7), around);
    CHECK_EQ(measured(0), light);
    const float at_rest = measured(5) * measured(0);
    // Hold the eye, not the settings. The second room still takes its
    // share with the whole-place cube while the exposure offset changes.
    const float eye = measured(1);
    rooms.fixed_count = 2;
    rooms.fixed[1].diffuse = 99;
    e.brighter_speed = e.darker_speed = 100;
    e.offset += 1;
    REQUIRE(t.draw());
    CHECK_EQ(measured(1), eye);
    CHECK(std::abs(measured(0) * 2 - light) < 1e-4f);
    CHECK(std::abs(measured(5) * measured(0) / at_rest - 1) < 1e-3f);   // what it goes to is held too: glow and fog that are given as they are shown go by it
    CHECK(std::abs(measured(7) - std::sqrt(0.08f * 0.02f)) < 0.001f);
    e.offset -= 1;
    current += std::chrono::milliseconds(650);
    REQUIRE(t.draw(4));
    CHECK_EQ(measured(1), eye);
    REQUIRE(t.draw());
    CHECK(measured(0) > light);
    const float resumed = measured(0);
    e.brighter_speed = e.darker_speed = 0;
    rooms.fixed[1].diffuse = 21;
    REQUIRE(t.draw());
    CHECK_EQ(measured(0), resumed); // a late cube arrives without a jump
    rooms.fixed[1].diffuse = 0;
    REQUIRE(anew());
    CHECK(std::abs(measured(7) - std::sqrt(0.08f * 0.02f)) < 0.001f);
    rooms.fixed[1].diffuse = 22;
    REQUIRE(t.draw());
    CHECK_EQ(measured(7), both);
    rooms.fixed_read = false;
    const float held = measured(0);
    REQUIRE(t.draw());
    CHECK_EQ(measured(7), outside);
    CHECK_EQ(measured(0), held);
    e.alternate_probe = false;
    REQUIRE(anew());
    CHECK_EQ(measured(7), around);
    // With neither a spot dispatch nor any known light at a fixed point,
    // exposure comes from the picture, just as when explicitly asked for it.
    t.ask_exposure = false;
    e.alternate_probe = true;
    e.visibility_floor = 0;
    e.spot = false;
    for (auto& v : l.ground_color) v = 0;
    REQUIRE(anew());
    const auto picture = t.pixels;
    e.by_light = false;
    REQUIRE(anew());
    CHECK(t.pixels == picture);
    // The spot program exists but the whole-place texture has yet to arrive.
    // With no sunlight or dome the black fallback carries no information.
    l.irradiance = 99;
    for (auto& v : l.sky_color) v = 1e-10f;
    REQUIRE(anew());
    const auto without_cube = t.pixels;
    e.by_light = e.spot = true;
    rooms.fixed_read = true;
    rooms.fixed_count = 1;
    REQUIRE(anew());
    CHECK(t.pixels == without_cube);
    l.irradiance = 20;
    t.ask_exposure = true;
    REQUIRE(t.draw());
    CHECK_EQ(measured(0), light);
    CHECK_EQ(measured(7), around);

    // The probe disappears after a valid reading. Use the picture only
    // when the hold expires. Do not reset the eye when the probe returns.
    l.irradiance = 99;
    e.by_light = false;
    REQUIRE(anew());
    const float picture_eye = measured(1);
    CHECK(picture_eye != eye);
    l.irradiance = 20;
    e.by_light = true;
    REQUIRE(anew());
    CHECK_EQ(measured(1), eye);
    l.irradiance = 99;
    e.brighter_speed = e.darker_speed = 1000;
    REQUIRE(t.draw());
    current += std::chrono::milliseconds(650);
    REQUIRE(t.draw(4));
    CHECK_EQ(measured(1), eye);
    REQUIRE(t.draw());
    CHECK(std::abs(measured(1) - picture_eye) < 1e-4f);
    const float adapted = measured(1);
    e.brighter_speed = e.darker_speed = 0;
    l.irradiance = 20;
    REQUIRE(t.draw());
    CHECK_EQ(measured(1), adapted);
    CHECK_EQ(measured(7), around);
}

NXTEST(sun_without_shadow_pass) {
    Test t;
    REQUIRE(t.init());
    REQUIRE(t.draw());
    const int shade = t.channel(19, 0);
    t.world->empty_sun_world = true;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_draws, 0u);
    CHECK(t.channel(19, 0) > shade + 20);
    t.world->empty_sun_world = false;
    t.world->sun_shadows = false;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    CHECK_EQ(t.renderer.stats().shadow_draws, 0u);
    CHECK(t.channel(19, 0) > shade + 20);
    t.world->sun_shadows = true;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 2u);
    CHECK_EQ(t.channel(19, 0), shade);
}

NXTEST(night_and_indoor_cut) {
    Test t;
    REQUIRE(t.init());
    t.light->sun_color[0] = 0;
    t.light->sun_color[2] = 0.45f;
    REQUIRE(t.draw());
    const int night = t.channel(54, 2);
    CHECK(t.channel(19, 2) + 20 < night);
    t.light->sun_color[2] = 0;
    REQUIRE(t.draw());
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
    const int inside = t.channel(54, 2);
    CHECK(inside < night);
    CHECK_EQ(inside, t.channel(19, 2));
    t.light.reset();
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(54, 2), inside);
    t.world->cut = true;
    REQUIRE(t.draw());
    CHECK(t.channel(54, 2) > inside);
    CHECK_EQ(t.renderer.stats().shadow_maps, 0u);
}

NXTEST(relative_lamp) {
    Test t;
    REQUIRE(t.init());
    t.world->draws.resize(1);
    t.light->shadow_strength = 0;
    auto& lamp = t.light->local.emplace_back();
    lamp.position[0] = -0.5f;
    lamp.position[2] = 0.45f;
    lamp.radius = 0.7f;
    const float gain = 100.0f * 1.44f / own::kDomePi;
    for (float relative : {0.0f, 0.25f, 1.0f}) {
        lamp.color[2] = 0.015f;
        lamp.relative = relative;
        REQUIRE(t.draw());
        const int measured = t.channel(16, 2);
        lamp.color[2] *= 1 + relative * (gain - 1);
        lamp.relative = 0;
        REQUIRE(t.draw());
        CHECK(std::abs(t.channel(16, 2) - measured) <= 1);
    }
}

// While the eye gets used to a place such a lamp already has the light that is right for the end: where the light is four times as strong and the eye is
// not used to it at all, it looks like one with four times the light. The place's own light is red only and the lamp blue. With the exposure worked out
// here, and measured by the graphics card.
NXTEST(relative_lamp_on_the_eyes_way) {
    Test t;
    REQUIRE(t.init());
    t.world->draws.resize(1);
    t.light->shadow_strength = 0;
    t.picture = std::make_shared<own::Effects>();
    t.picture->bloom.strength = 0;
    t.picture->tone.wide = false;                         // keeps the red out of the blue
    auto& e = t.picture->exposure;
    e.by_light = true;
    auto& lamp = t.light->local.emplace_back();
    lamp.position[0] = -0.5f;
    lamp.position[2] = 0.45f;
    lamp.radius = 0.7f;
    lamp.relative = 1;
    const auto blue = [&](float color, float light) {
        lamp.color[2] = color;
        for (int i = 0; i < 3; ++i) t.light->sun_color[i] = t.light->ground_color[i] = 0, t.light->sky_color[i] = i ? 0 : light;
        CHECK(t.draw(2));
        return t.pixels.empty() ? -1 : t.channel(16, 2);
    };
    constexpr float kLamp = 0.004f;
    for (const bool spot : {false, true}) {
        e.spot = spot;
        for (const float change : {4.0f, 0.25f}) {
            e.brighter_speed = e.darker_speed = 1e6f;
            const int there = blue(kLamp * change, 0.2f), here = blue(kLamp, 0.2f);
            CHECK(std::abs(there - here) > 30);
            e.brighter_speed = e.darker_speed = 0;
            const int way = blue(kLamp, 0.2f * change);
            CHECK(std::abs(way - there) <= 2);
            if (std::abs(way - there) > 2) std::printf("      spot %d, light x %g: %d, not %d (at rest %d)\n", spot, change, way, there, here);
            e.brighter_speed = e.darker_speed = 1e6f;
            CHECK(std::abs(blue(kLamp, 0.2f * change) - here) <= 1);
        }
    }
}

// Land in a light of its own. The same picture with an ordinary light that amounts to the same is what to expect.
NXTEST(land_light) {
    Test t;
    REQUIRE(t.init());
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};   // it repeats
    si.minFilter = si.magFilter = VK_FILTER_LINEAR;
    land_sampler = own::make_sampler(t.dev->device(), si);
    REQUIRE(land_sampler != VK_NULL_HANDLE);
    const uint8_t texels[2][16] = {{51, 102, 153, 204, 51, 102, 153, 204, 51, 102, 153, 204, 51, 102, 153, 204},
                                   {0, 0, 0, 0, 0, 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255}};
    for (int i = 0; i < 2; ++i) {
        ImageDesc desc;
        desc.width = 4;
        desc.height = 1;
        desc.format = VK_FORMAT_R8G8B8A8_UNORM;
        desc.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        REQUIRE(t.dev->create_image(desc, &land[i]) == VK_SUCCESS);
        Buffer up;
        REQUIRE(t.dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &up, "land") == VK_SUCCESS);
        std::memcpy(up.mapped, texels[i], 16);
        t.dev->flush_buffer(up);
        CHECK(t.dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, land[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy c = {};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {4, 1, 1};
            vkCmdCopyBufferToImage(cb, up.buffer, land[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            own::image_barrier(cb, land[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }));
        t.dev->destroy_buffer(up);
    }
    constexpr float kStops = 3;
    const float gain = 100.0f * 1.44f / own::kDomePi * std::exp2(-kStops);
    const auto near = [](int a, int b, int by) { return std::abs(a - b) <= by; };
    const own::Light before = *t.light;
    const auto day = [&](float sun, float sky, float exposure) {
        *t.light = before;
        for (int i = 0; i < 3; ++i) t.light->sun_color[i] = sun, t.light->sky_color[i] = t.light->ground_color[i] = sky;
        t.light->exposure = exposure;
    };
    REQUIRE(t.draw());
    const auto plain = t.pixels;

    own::LandLight l;
    l.mask = 20;
    l.scale[0] = l.scale[1] = 0.5f;
    l.shift[0] = l.shift[1] = 1;
    std::copy_n(before.sun_direction, 3, l.way);
    l.color[0] = 0.9f / gain, l.color[1] = 0.5f / gain, l.color[2] = 0.3f / gain;
    l.stops = kStops;
    l.tint[0] = 0.5f, l.tint[1] = 1, l.tint[2] = 2.5f;
    l.tint_width = 0.7f;
    l.tint_strength = 0.4f;

    // All of it, in the sun, in its shadow, and with what it mirrors.
    day(0, 0, 1);
    for (int i = 0; i < 3; ++i) t.light->sun_color[i] = l.color[i] * gain, t.light->shadow_tint[i] = l.tint[i] * l.tint_strength;
    t.light->shade_area = 0.7f;
    t.light->sun_mirror = 1;
    REQUIRE(t.draw());
    const auto wanted = t.pixels;
    const auto as_wanted = [&](int by) {
        bool ok = true;
        for (int x : {19, 54}) for (int i = 0; i < 3; ++i) ok &= near(t.channel(x, i), wanted[(32 * kSide + x) * 4 + i], by);
        if (!ok) std::printf("      %d %d %d and %d %d %d\n", t.channel(19, 0), t.channel(19, 1), t.channel(19, 2), t.channel(54, 0), t.channel(54, 1), t.channel(54, 2));
        return ok;
    };
    CHECK(wanted[(32 * kSide + 54) * 4] > wanted[(32 * kSide + 19) * 4] + 40 && wanted[(32 * kSide + 19) * 4 + 2] > wanted[(32 * kSide + 19) * 4]);
    // At noon, at night with no sun at all, and under another exposure alike.
    for (const auto& [sun, sky, exposure] : {std::array{1.0f, 0.4f, 1.0f}, std::array{0.0f, 0.001f, 1.0f}, std::array{30.0f, 9.0f, 0.02f}}) {
        day(sun, sky, exposure);
        t.light->land = l;
        REQUIRE(t.draw());
        CHECK(as_wanted(1));
    }
    // The light from all around, without a shadow of it.
    day(0, 0, 1);
    for (int i = 0; i < 3; ++i) t.light->sky_color[i] = t.light->ground_color[i] = 0.2f + 0.1f * i;
    REQUIRE(t.draw());
    const int ground[] = {t.channel(19, 0), t.channel(19, 1), t.channel(19, 2)};
    day(1, 0.4f, 1);
    t.light->land = l;
    for (int i = 0; i < 3; ++i) t.light->land.color[i] = 0, t.light->land.around[i] = (0.2f + 0.1f * i) / (own::kDomePi * gain);
    REQUIRE(t.draw());
    for (int i = 0; i < 3; ++i) CHECK(near(t.channel(19, i), ground[i], 8) && near(t.channel(54, i), ground[i], 8));   // the ordinary sky is mirrored a little

    // Each channel of the picture by its own strength: what is left between a black light there and the ordinary one.
    day(0, 0.6f, 1);
    t.light->land = l;
    std::fill_n(t.light->land.color, 3, 0.0f);
    for (int k = 0; k < 4; ++k) {
        std::fill_n(t.light->land.strength, 4, 0.0f);
        t.light->land.strength[k] = 1;
        REQUIRE(t.draw());
        const int seen = t.channel(54, 1);
        own::LandLight none;
        std::swap(none, t.light->land);
        const float exposure = 0.2f * (k + 1);
        t.light->exposure = exposure;
        REQUIRE(t.draw());
        if (!near(seen, t.channel(54, 1), 1)) std::printf("      channel %d: %d, not %d\n", k, seen, t.channel(54, 1));
        CHECK(near(seen, t.channel(54, 1), 1));
        std::swap(none, t.light->land);
        t.light->exposure = 1;
    }
    // The strongest counts, not their sum. Half as strong leaves more of that light.
    const auto left = [&](std::array<float, 4> strength) {
        std::copy_n(strength.data(), 4, t.light->land.strength);
        CHECK(t.draw());
        return t.channel(54, 1);
    };
    const int third = left({0, 0, 1, 0});
    CHECK(near(left({1, 1, 1, 0}), third, 0) && left({0, 0, 0.5f, 0}) < third - 20 && left({0, 0, 0, 0}) == 0);

    // The border: that light on one side, the ordinary one on the other, and in between it goes over without a step. Beyond the picture its edge goes on.
    t.light->land.mask = 21;
    std::fill_n(t.light->land.strength, 4, 1.0f);
    REQUIRE(t.draw());
    const int bright = t.channel(62, 1);
    CHECK(t.channel(2, 1) == 0 && bright > 100);
    CHECK(t.channel(28, 1) > 5 && t.channel(28, 1) < t.channel(32, 1) && t.channel(32, 1) < t.channel(36, 1) && t.channel(36, 1) < bright);
    t.light->land.shift[0] = 1.4f;
    REQUIRE(t.draw());
    CHECK(t.channel(62, 1) == bright && t.channel(2, 1) == 0);
    t.light->land.shift[0] = 0.6f;
    REQUIRE(t.draw());
    CHECK(t.channel(2, 1) == 0 && t.channel(12, 1) == 0);

    // No number, and a picture that is not there: the ordinary light, to the last bit.
    *t.light = before;
    t.light->land = l;
    std::fill_n(t.light->land.strength, 4, std::numeric_limits<float>::quiet_NaN());
    REQUIRE(t.draw());
    CHECK(t.pixels == plain);
    t.light->land = l;
    t.light->land.mask = 22;
    REQUIRE(t.draw());
    CHECK(t.pixels == plain && t.renderer.stats().textures_missing == 1);
    t.light->land = {};
    REQUIRE(t.draw());
    CHECK(t.pixels == plain && t.renderer.stats().textures_missing == 0);

    // Most things have a material with one layer, and others only layers or a glow. The programs of their own know no such land, so they must get the one
    // for all where there is some. (Without a colour texture nothing of the glow is seen.)
    t.world->materials.emplace_back();
    for (own::Instance& i : t.world->instances) i.material_index = 0;
    for (const bool glows : {true, false}) {
        *t.light = before;
        t.world->materials[0].glow[0] = glows ? 1.0f : 0.0f;
        REQUIRE(t.draw());
        const auto ordinary = t.pixels;
        day(0, 0, 1);
        for (int i = 0; i < 3; ++i) t.light->sun_color[i] = l.color[i] * gain, t.light->shadow_tint[i] = l.tint[i] * l.tint_strength;
        t.light->shade_area = 0.7f;
        t.light->sun_mirror = 1;
        REQUIRE(t.draw());
        const auto such = t.pixels;
        *t.light = before;
        t.light->land = l;
        REQUIRE(t.draw());
        for (int x : {19, 54}) for (int i = 0; i < 3; ++i) CHECK(near(t.channel(x, i), such[(32 * kSide + x) * 4 + i], 1));
        CHECK_EQ(t.renderer.stats().one_layer_batches + t.renderer.stats().common_batches, 0u);
        t.light->land = {};
        REQUIRE(t.draw());
        CHECK(t.pixels == ordinary && ordinary != such);
        CHECK((glows ? t.renderer.stats().common_batches : t.renderer.stats().one_layer_batches) > 0);
    }

    // What a thing gives off itself goes with the ordinary light: nothing of it is left where that land is whole, and at its border the rest.
    for (const bool shown : {false, true}) {
        own::Material& m = t.world->materials[0];
        m.layers[0].color = 20;                                         // any: a material without one is a plain surface, and does not glow
        m.glow_as_shown = shown;
        const auto glow = [&](float share) { std::fill_n(m.glow, 3, (shown ? 2.0f : 0.4f) * share); };
        day(0, 0, 1);
        t.light->land = l;
        std::fill_n(t.light->land.color, 3, 0.0f);
        glow(1);
        REQUIRE(t.draw());
        CHECK(t.renderer.stats().textures_missing == 0);
        CHECK(t.channel(19, 1) == 0 && t.channel(54, 1) == 0);
        t.light->land.strength[3] = 1;                                  // a fifth of it is that land
        REQUIRE(t.draw());
        const int left_over = t.channel(19, 1);
        t.light->land = {};
        glow(0.8f);
        REQUIRE(t.draw());
        CHECK(near(left_over, t.channel(19, 1), 1) && left_over > 40);
        if (!near(left_over, t.channel(19, 1), 1) || left_over <= 40) std::printf("      glow %s: %d, not %d\n", shown ? "as shown" : "of light", left_over, t.channel(19, 1));
    }
}

NXTEST(point_spot_grid) {
    Test t;
    REQUIRE(t.init());
    t.world->draws.resize(1);
    t.light->shadow_strength = 0;
    REQUIRE(t.draw());
    const int base = t.channel(16, 2);
    own::LocalLight lamp;
    lamp.position[0] = -0.5f;
    lamp.position[2] = 0.45f;
    lamp.radius = 0.7f;
    lamp.color[2] = 2;
    // Last bit of the eighth word. Every lamp touches the same cell.
    t.light->local.resize(own::kMaxLocalLights, lamp);
    for (auto& l : t.light->local) l.color[2] = 0;
    auto& spot = t.light->local.back();
    spot.color[2] = 2;
    REQUIRE(t.draw());
    const int center = t.channel(16, 2), edge = t.channel(27, 2);
    CHECK(center > base + 80 && edge > base + 25 && center > edge);
    CHECK_EQ(t.channel(48, 2), base);
    spot.kind = own::LocalKind::Spot;
    spot.direction[2] = -1;
    spot.cone_scale = 10;
    spot.cone_offset = -8;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(16, 2), center);
    CHECK_EQ(t.channel(27, 2), base);
    spot.direction[2] = 1;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(16, 2), base);
    spot.kind = own::LocalKind::Rectangle;
    spot.direction[2] = -1;
    spot.right[0] = 1;
    spot.half_width = spot.half_height = 0.2f;
    REQUIRE(t.draw());
    CHECK(t.channel(16, 2) > base + 40);
    spot.kind = own::LocalKind::Box;
    spot.box[0] = spot.box[5] = spot.box[10] = 1;
    spot.box[3] = 0.5f;
    spot.box[11] = -0.45f;
    REQUIRE(t.draw());
    CHECK(t.channel(16, 2) > base + 40);
    CHECK_EQ(t.channel(27, 2), base);
    t.light->local.clear();
    REQUIRE(t.draw(5));
    CHECK_EQ(t.channel(16, 2), base);

    // The receiver has clip W = 1.8. This lamp crosses the near face of the first depth slice.
    t.perspective(0, 0);
    lamp.position[0] = 0;
    lamp.position[2] = 0.9f;
    lamp.radius = 1.5f;
    t.light->local.push_back(lamp);
    REQUIRE(t.draw());
    CHECK(t.channel(32, 2) > base + 40);
    t.light->local[0].position[2] = 10;
    REQUIRE(t.draw());
    CHECK_EQ(t.channel(32, 2), base);
}
