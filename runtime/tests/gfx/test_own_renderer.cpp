// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer (src/gfx/own), headless: small scenes with known geometry are drawn and the picture is read back. Covers where things
// land (row 0 is the bottom), what is in front, transforms, the grouping of equal geometry into one draw, meshes without normals, data that
// cannot be found, a change of size, the split view and the choice of scene. Validation must report nothing for the whole group.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "nvn_present_pass.h"
#include "nxrt/config.h"
#include "nxrt/gfx.h"
#include "nxrt/own_scene.h"
#include "own/own_renderer.h"
#include "own/own_world_order.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_renderer)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
constexpr uint32_t kW = 64, kH = 48;
constexpr uint64_t kBase = 0x5000000000ull;   // the made-up address of the test's geometry buffer
constexpr uint8_t kSky[3] = {140, 173, 209};  // the clear colour in 8 bits

struct Vertex { float p[3]; float n[3]; float uv[2]; };
// A unit square in x and y at z = 0, facing +z, then its indices (16-bit), then the same square as a strip.
struct Mesh {
    Vertex v[4] = {{{0, 0, 0}, {0, 0, 1}, {0, 0}}, {{1, 0, 0}, {0, 0, 1}, {1, 0}}, {{0, 1, 0}, {0, 0, 1}, {0, 1}}, {{1, 1, 0}, {0, 0, 1}, {1, 1}}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
    uint16_t strip[4] = {0, 1, 2, 3};
};
Buffer g_mesh;

own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    if (address < kBase || address - kBase + bytes > sizeof(Mesh)) return {};
    return {g_mesh.buffer, address - kBase, true};
}

struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    nvn::be::PresentPass pass;
    own::Renderer own;
    Image game;   // a plain green picture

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
        const Mesh m;
        if (dev->create_buffer(sizeof m, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_mesh, "own test mesh") != VK_SUCCESS)
            return false;
        std::memcpy(g_mesh.mapped, &m, sizeof m);
        dev->flush_buffer(g_mesh);
        ImageDesc id;
        id.width = kW;
        id.height = kH;
        id.name = "own test game picture";
        if (dev->create_image(id, &game) != VK_SUCCESS) return false;
        return dev->submit_once([&](VkCommandBuffer cb) {
            VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = game.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cb, &di);
            const VkClearColorValue green = {{0, 1, 0, 1}};
            vkCmdClearColorImage(cb, game.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &b.subresourceRange);
            b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier2(cb, &di);
        });
    }
    ~Rig() {
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        own.shutdown();
        dev->destroy_image(game);
        dev->destroy_buffer(g_mesh);
        g_mesh = {};
        rend.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
    // Draws the scene for more frames than there are slots and reads the last one. False when the renderer drew nothing.
    bool draw(const own::Scene& world, std::vector<uint8_t>* px, bool split = false, VkExtent2D extent = {kW, kH}, bool top_first = false) {
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.world = std::shared_ptr<const own::Scene>(std::shared_ptr<void>(), &world);   // not owned
        for (int i = 0; i < 6; ++i) {
            FrameInfo fi;
            if (!rend->begin_frame(&fi)) return false;
            if (i == 5) rend->capture_next_frame(px, &w, &h);
            const VkImageView v = own.record(fi.cmd, fi.slot, s, extent, top_first, split ? game.view : VK_NULL_HANDLE, resolve);
            pass.record(fi.cmd, fi.view, fi.extent, v ? v : game.view, v ? extent : VkExtent2D{kW, kH}, nullptr, false);
            rend->end_frame();
            if (!v) return false;
        }
        return w == kW && h == kH;
    }
};

own::Attribute attr(uint32_t offset, VkFormat f) { return {kBase + offset, sizeof(Vertex) * 4 - offset, sizeof(Vertex), static_cast<uint32_t>(f)}; }

own::Geometry square(bool strip = false) {
    own::Geometry g;
    g.index_address = kBase + (strip ? offsetof(Mesh, strip) : offsetof(Mesh, list));
    g.index_count = strip ? 4 : 6;
    g.strip = strip;
    g.position = attr(offsetof(Vertex, p), VK_FORMAT_R32G32B32_SFLOAT);
    g.normal = attr(offsetof(Vertex, n), VK_FORMAT_R32G32B32_SFLOAT);
    g.uv = attr(offsetof(Vertex, uv), VK_FORMAT_R32G32_SFLOAT);
    return g;
}

own::Scene empty_scene() {
    own::Scene s;
    for (int i = 0; i < 4; ++i) s.view_projection[i * 5] = 1.0f;   // world space is clip space
    return s;
}

void add(own::Scene& s, const own::Geometry& g, float x, float y, float z, float w, float h, uint32_t material) {
    own::Instance o;
    o.world[0] = w; o.world[3] = x;
    o.world[5] = h; o.world[7] = y;
    o.world[10] = 1; o.world[11] = z;
    o.material = material;
    s.draws.push_back({g, static_cast<uint32_t>(s.instances.size()), 1});
    s.instances.push_back(o);
}

const uint8_t* at(const std::vector<uint8_t>& px, uint32_t x, uint32_t row) { return &px[(size_t{row} * kW + x) * 4]; }
bool is(const uint8_t* p, const uint8_t (&c)[3]) { return std::abs(p[0] - c[0]) <= 1 && std::abs(p[1] - c[1]) <= 1 && std::abs(p[2] - c[2]) <= 1; }
bool same(const uint8_t* a, const uint8_t* b) { return std::memcmp(a, b, 3) == 0; }
constexpr uint8_t kGreen[3] = {0, 255, 0};
}  // namespace

NXTEST(places_and_depth) {
    Rig r;
    REQUIRE(r.make());
    own::Scene s = empty_scene();
    add(s, square(), -1, -1, 0.5f, 1, 1, 7);        // the lower left quarter
    add(s, square(true), 0, 0, 0.5f, 1, 1, 7);      // the upper right quarter, as a strip
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px));
    // Row 0 is the bottom.
    CHECK(!is(at(px, 16, 12), kSky));
    CHECK(!is(at(px, 48, 36), kSky));
    CHECK(is(at(px, 48, 12), kSky));
    CHECK(is(at(px, 16, 36), kSky));
    CHECK(same(at(px, 16, 12), at(px, 48, 36)));    // the same material and normal
    // The left and right halves of the square meet its neighbour exactly on the edge.
    CHECK(!is(at(px, 31, 23), kSky));
    CHECK(is(at(px, 32, 23), kSky));

    // The same picture with its top in the first row.
    std::vector<uint8_t> top;
    REQUIRE(r.draw(s, &top, false, {kW, kH}, true));
    CHECK(!is(at(top, 16, 36), kSky) && !is(at(top, 48, 12), kSky));
    CHECK(is(at(top, 16, 12), kSky) && is(at(top, 48, 36), kSky));

    // The nearer one wins, in either order. Depth is 1 at the camera.
    std::vector<uint8_t> near_only, a, b;
    own::Scene n = empty_scene(), ab = empty_scene(), ba = empty_scene();
    add(n, square(), -1, -1, 0.75f, 2, 2, 1);
    add(ab, square(), -1, -1, 0.75f, 2, 2, 1);
    add(ab, square(true), -1, -1, 0.25f, 2, 2, 2);
    add(ba, square(true), -1, -1, 0.75f, 2, 2, 1);
    add(ba, square(), -1, -1, 0.25f, 2, 2, 2);
    REQUIRE(r.draw(n, &near_only) && r.draw(ab, &a) && r.draw(ba, &b));
    CHECK(a == near_only);
    CHECK(b == near_only);
}

NXTEST(scene_shading_rate_changes_only_opaque_scenery_and_resets_live) {
    Rig r;
    REQUIRE(r.make());
    // Interpolate normals so neighbouring pixels have different lighting. The right square fades in dots,
    // which need an independent coverage decision for every pixel.
    Mesh mesh;
    for (auto& v : mesh.v) v.n[1] = v.p[0] * 2 - 1;
    std::memcpy(g_mesh.mapped, &mesh, sizeof mesh);
    r.dev->flush_buffer(g_mesh);
    own::Scene s = empty_scene();
    add(s, square(), -1, -1, 0.5f, 1, 2, 7);
    add(s, square(), 0, -1, 0.5f, 1, 2, 7);
    s.materials.emplace_back().whole = 0.5f;
    s.instances.back().material_index = 0;
    std::vector<uint8_t> full, coarse, restored;
    REQUIRE(r.draw(s, &full));
    r.own.set_scene_shading_rate({2, 2});
    REQUIRE(r.draw(s, &coarse));
    r.own.set_scene_shading_rate({1, 1});
    REQUIRE(r.draw(s, &restored));
    CHECK(restored == full);
    bool solid_changed = false, fading_changed = false;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
            if (!same(at(full, x, y), at(coarse, x, y))) {
                if (x < kW / 2) solid_changed = true;
                else fading_changed = true;
            }
    CHECK(solid_changed == r.dev->features().fragment_shading_rate);
    CHECK(!fading_changed);
}

NXTEST(groups_and_missing_data) {
    Rig r;
    REQUIRE(r.make());
    own::Scene s = empty_scene();
    std::vector<uint8_t> px;
    for (int i = 0; i < 40; ++i) add(s, square(), -1 + 0.05f * i, -1, 0.5f, 0.04f, 2, i);
    add(s, square(true), 0, 0, 0.9f, 1, 1, 1);
    REQUIRE(r.draw(s, &px));
    CHECK_EQ(r.own.stats().draws, 2u);
    CHECK_EQ(r.own.stats().instances, 41u);
    CHECK_EQ(r.own.stats().dropped, 0u);

    // Without normals the surface's own direction is used: the same square, the same light on it.
    own::Scene with = empty_scene(), without = empty_scene();
    own::Geometry bare = square();
    bare.normal = {};
    bare.uv = {};
    add(with, square(), -1, -1, 0.5f, 2, 2, 3);
    add(without, bare, -1, -1, 0.5f, 2, 2, 3);
    std::vector<uint8_t> a, b;
    REQUIRE(r.draw(with, &a) && r.draw(without, &b));
    CHECK(!is(at(a, 5, 5), kSky));
    CHECK(!is(at(b, 5, 5), kSky));

    // Data at an unknown address, an unusable format and an instance outside the scene are left out. The rest is drawn.
    own::Geometry lost = square(), odd = square();
    lost.position.address = 0x1000;
    odd.position.format = VK_FORMAT_BC7_UNORM_BLOCK;
    add(with, lost, -1, -1, 0.9f, 2, 2, 4);
    add(with, odd, -1, -1, 0.9f, 2, 2, 5);
    with.draws.push_back({square(), 100, 1});
    std::vector<uint8_t> c;
    REQUIRE(r.draw(with, &c));
    CHECK_EQ(r.own.stats().dropped, 3u);
    CHECK(c == a);
    CHECK(!r.draw(empty_scene(), &c));
}

NXTEST(split_and_size) {
    Rig r;
    REQUIRE(r.make());
    own::Scene s = empty_scene();
    add(s, square(), -1, -1, 0.5f, 2, 2, 7);
    std::vector<uint8_t> px;
    REQUIRE(r.draw(s, &px, true));
    CHECK(!is(at(px, 31, 20), kGreen) && !is(at(px, 31, 20), kSky));
    CHECK(is(at(px, 32, 20), kGreen));
    CHECK(is(at(px, 63, 47), kGreen));
    // A new size while earlier frames are still in flight.
    REQUIRE(r.draw(s, &px, false, {128, 96}) && r.draw(s, &px, false, {32, 24}) && r.draw(s, &px));
    CHECK(!is(at(px, 32, 20), kGreen) && !is(at(px, 32, 20), kSky));
}

NXTEST(cover_needs_both_parts) {
    config_set("gfx", "own_renderer", "true");
    const auto select = [](const char* parts) {
        config_set("gfx", "own_renderer_parts", parts);
        own::configure();
    };
    select("surfaces");
    CHECK(own::part_enabled("surfaces"));
    CHECK(!own::part_enabled("cover"));
    select("cover");
    CHECK(!own::part_enabled("cover"));
    select("cover, surfaces");
    CHECK(own::part_enabled("cover"));
    own::part_failed("cover");
    CHECK(!own::part_enabled("cover"));
    CHECK(own::part_enabled("surfaces"));
    select("all");
    CHECK(own::part_enabled("cover"));
    own::part_failed("surfaces");
    CHECK(!own::part_enabled("cover"));
    select("all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

NXTEST(scene_hand_over) {
    CHECK(own::collect() == nullptr);
    auto small = std::make_shared<own::Scene>(empty_scene()), big = std::make_shared<own::Scene>(empty_scene());
    add(*small, square(), 0, 0, 0, 1, 1, 0);
    add(*big, square(), 0, 0, 0, 1, 1, 0);
    add(*big, square(), 0, 0, 0, 1, 1, 0);
    own::publish(small);
    auto light = std::make_shared<own::Light>();
    auto effects = std::make_shared<own::Effects>();
    own::publish(big, nullptr, light, effects);
    own::publish(small, nullptr, std::make_shared<own::Light>(), std::make_shared<own::Effects>());
    own::publish(std::make_shared<own::Scene>());   // nothing to draw: not a scene
    const auto frame = own::collect();
    REQUIRE(frame != nullptr);
    CHECK(frame->world == big);                     // the fuller view of the frame
    CHECK(frame->light == light && !frame->characters && frame->effects == effects);
    CHECK(own::collect() == nullptr);               // and only once
    const auto alone = std::make_shared<own::Scene>(empty_scene()), fewer = std::make_shared<own::Scene>(empty_scene());
    alone->open = true;                             // a view without a solid thing, of which all is known
    own::publish(fewer);
    own::publish(alone);
    own::publish(fewer);
    const auto people = own::collect();
    REQUIRE(people != nullptr);
    CHECK(people->world == alone && !people->empty && !people->unsure);
    own::publish(alone);
    own::publish(small);                            // but any view with a solid thing comes before them
    own::publish(alone);
    const auto solid = own::collect();
    REQUIRE(solid != nullptr);
    CHECK(solid->world == small);
    own::publish(nullptr, nullptr, light);   // a part without a world is no frame
    CHECK(own::collect() == nullptr);
    CHECK(own::part_enabled("world") && own::part_enabled("characters"));   // all by default
    // The switch is off in the tests: no view can be chosen.
    own::cycle_view();
    CHECK(!own::enabled() && !own::wanted());
}

// What the game says for one frame only waits for the next picture of that view that is really drawn.
NXTEST(marks_wait_for_a_picture) {
    const auto world = [](uint64_t view, int draws, bool cut, bool anew) {
        auto s = std::make_shared<own::Scene>(empty_scene());
        for (int i = 0; i < draws; ++i) add(*s, square(), 0, 0, 0, 1, 1, 0);
        s->view_id = view;
        s->cut = cut;
        s->anew = anew;
        return s;
    };
    const auto waits = [](const std::shared_ptr<const own::FrameScene>& f, bool cut, bool anew) {
        if (!f) return false;
        const own::SceneMarks m = own::marks_waiting(*f);
        return m.cut == cut && m.anew == anew;
    };
    const auto next = [&](uint64_t view) { own::publish(world(view, 1, false, false)); return own::collect(); };
    // Of a scene with nothing to draw, one that was forgotten with its graph, and one that gave way to a fuller one of its view.
    own::publish(world(1, 0, false, true));
    CHECK(own::collect() == nullptr);
    own::publish(world(1, 1, true, false));
    own::forget_world();
    auto f = next(1);
    CHECK(waits(f, true, true));
    CHECK(waits(f, true, true) && waits(next(1), true, true));   // that picture was not drawn, so the next one has them too
    own::marks_drawn(*f);
    CHECK(waits(f, false, false) && waits(next(1), false, false));
    own::publish(world(1, 2, false, false));
    own::publish(world(1, 1, true, false));
    f = own::collect();
    CHECK(waits(f, false, false));                      // it came after the one that is shown
    if (f) own::marks_drawn(*f);
    f = next(1);
    CHECK(waits(f, true, false));
    // Another view neither takes them nor has them.
    auto other = next(2);
    CHECK(waits(other, false, false));
    if (other) own::marks_drawn(*other);
    CHECK(waits(f, true, false));
    // Nor does a picture that was on its way before they were said.
    own::publish(world(1, 1, false, true));
    const auto later = own::collect();
    if (f) own::marks_drawn(*f);
    CHECK(waits(f, false, false) && waits(later, false, true));
    if (later) own::marks_drawn(*later);
    // Said without a known view they count for the next picture of any.
    own::publish(world(0, 0, true, false));
    other = next(2);
    CHECK(waits(other, true, false));
    if (other) own::marks_drawn(*other);
    // A picture whose view is not known has no other view's marks and leaves them alone, also when the two take turns.
    for (int i = 0; i < 3; ++i) {
        own::publish(world(1, 0, i == 0, i == 1));
        const auto unknown = next(0);
        CHECK(waits(unknown, false, false));
        if (unknown) own::marks_drawn(*unknown);
    }
    f = next(1);
    CHECK(waits(f, true, true));
    if (f) own::marks_drawn(*f);
    CHECK(waits(next(1), false, false));
    // However many come after a mark, the first picture has it. That one leaves what was said later.
    own::publish(world(1, 1, true, false));
    const auto first = own::collect();
    const auto second = next(1);
    for (int i = 0; i < 10; ++i) own::publish(world(1, 0, i != 4, i == 4));
    CHECK(waits(first, true, false) && waits(second, true, false));
    if (second) own::marks_drawn(*second);
    CHECK(waits(second, false, false));
    f = next(1);
    CHECK(waits(f, true, true));
    if (f) own::marks_drawn(*f);
    // A view that is never drawn keeps few, and all of what they said, and takes no other's place.
    own::publish(world(3, 0, true, false));
    own::publish(world(4, 0, true, false));
    for (int i = 0; i < 200; ++i) own::publish(world(3, 0, false, true));
    CHECK(waits(next(4), true, false));
    f = next(3);
    CHECK(waits(f, true, true));
    if (f) own::marks_drawn(*f);
    other = next(4);
    if (other) own::marks_drawn(*other);
    CHECK(waits(next(3), false, false) && waits(next(4), false, false));
    // Too many views: nothing that was said is lost.
    own::publish(world(5, 0, false, true));
    for (uint64_t v = 100; v < 164; ++v) own::publish(world(v, 0, true, false));
    f = next(5);
    CHECK(waits(f, false, true));
    if (f) own::marks_drawn(*f);
    for (uint64_t v = 100; v < 164; ++v) {
        f = next(v);
        CHECK(waits(f, true, false));
        if (f) own::marks_drawn(*f);
    }
    CHECK(waits(next(5), false, false) && waits(next(0), false, false));
}

// The numbers that WorldPart sorts by put geometry in the same order as comparing all of it: over many frames, with things that come and go, and
// after most of what was known is forgotten.
NXTEST(numbers_sort_as_geometry_does) {
    std::mt19937 random(7);
    const auto any = [&](uint32_t below) { return static_cast<uint32_t>(random() % below); };
    const auto made = [&](uint32_t place) {
        own::Geometry g;                          // few values each, so that many differ in one field only
        g.index_address = 0x1000 * (1 + any(9)) + (uint64_t{place} << 32);
        g.index_count = 3 * (1 + any(3));
        g.index_size = any(8) ? 2 : 4;
        g.base_vertex = static_cast<int32_t>(any(3)) - 1;
        g.strip = !any(6);
        for (own::Attribute* a : {&g.position, &g.normal, &g.uv, &g.uv2, &g.tangent, &g.pivot})
            if (a == &g.position || any(2)) *a = {0x100000ull * (1 + any(2)), 64ull * (1 + any(2)), 12 + 4 * any(2), 100 + any(2)};
        return g;
    };
    own::GeometryNumbers numbers;
    std::vector<uint32_t> guesses[2];
    std::vector<own::Geometry> list;
    size_t most = 0;
    uint32_t forgot = 0;
    bool same_order = true, same_equal = true, same_sorted = true;
    std::vector<uint64_t> other;
    for (uint32_t frame = 0; frame < 60; ++frame) {
        const uint32_t place = frame / 12;        // a new place now and then
        if (frame % 12 == 0) list.clear();
        while (list.size() < (place == 1 ? 6000u : 400u)) list.push_back(!list.empty() && !any(3) ? list[any(static_cast<uint32_t>(list.size()))] : made(place));
        for (int i = 0; i < 20; ++i) list[any(static_cast<uint32_t>(list.size()))] = made(place);
        if (frame % 3 == 0) std::shuffle(list.begin(), list.end(), random);
        const size_t before = numbers.size();
        numbers.begin();
        forgot += numbers.size() < before;
        // Two lists share the numbers, as what the camera sees and what throws shadows do. The second has some that the first has not.
        std::vector<own::Geometry> second(list.begin(), list.begin() + static_cast<std::ptrdiff_t>(list.size() / 2));
        for (int i = 0; i < 30; ++i) second[any(static_cast<uint32_t>(second.size()))] = made(place);
        for (const auto* l : {&list, &second}) {
            guesses[l == &second].resize(l->size());
            std::vector<uint32_t> n(l->size()), look(l->size()), want(l->size());
            std::vector<uint64_t> keys(l->size());
            for (uint32_t i = 0; i < l->size(); ++i) n[i] = numbers.number((*l)[i], guesses[l == &second][i]), look[i] = any(16), want[i] = i;
            numbers.settle();
            most = std::max(most, numbers.size());
            for (uint32_t i = 0; i < l->size(); ++i) keys[i] = own::order_key(look[i], numbers.rank(n[i]), i);
            std::vector<uint64_t> compared = keys;
            own::sort_order(keys, other, numbers.size());
            std::sort(compared.begin(), compared.end());
            same_sorted &= keys == compared;
            std::sort(want.begin(), want.end(), [&](uint32_t a, uint32_t b) {
                if (look[a] != look[b]) return look[a] < look[b];
                const auto x = own::geometry_key((*l)[a]), y = own::geometry_key((*l)[b]);
                return x != y ? x < y : a < b;
            });
            for (size_t i = 0; i < want.size(); ++i) same_order &= static_cast<uint32_t>(keys[i]) == want[i];
            for (size_t i = 1; i < want.size(); ++i) same_equal &= ((*l)[want[i]] == (*l)[want[i - 1]]) == (n[want[i]] == n[want[i - 1]]);
        }
    }
    CHECK(same_order);
    CHECK(same_equal);
    CHECK(same_sorted);
    // From one rank to more than the digits hold, and nothing to sort.
    for (const uint32_t ranks : {1u, 2u, 3u, 2047u, 2048u, 4096u, (1u << 18) - 1, 1u << 18, 1u << 20, (1u << 28) - 1})
        for (const uint32_t count : {0u, 1u, 2u, 700u}) {
            std::vector<uint64_t> keys;
            for (uint32_t i = 0; i < count; ++i) keys.push_back(own::order_key(any(16), i == 1 ? ranks - 1 : any(ranks), i));
            std::vector<uint64_t> want = keys;
            std::sort(want.begin(), want.end());
            own::sort_order(keys, other, ranks);
            CHECK(keys == want);
        }
    CHECK_EQ(forgot, 1u);                        // once the large place is left, not while it is in use
    CHECK(own::order_key(1, 0, 0) > own::order_key(0, (1u << 28) - 1, ~0u));
    std::printf("    at most %zu known\n", most);
}
