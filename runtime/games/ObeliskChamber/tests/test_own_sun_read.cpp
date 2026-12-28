// SPDX-License-Identifier: GPL-3.0-or-later
// A sun pass from a different camera and a stale capture must both be ignored.
#include "ObeliskChamber_own_places.h"
#include "ObeliskChamber_own_sun.h"
#include "ObeliskChamber_own_land.h"
#include "test_framework.h"
#include <cmath>
#include <cstring>
#include <limits>
NXTEST_GROUP(gfx_own_sun_read)

using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
Addr address(const void* p) { return reinterpret_cast<Addr>(p); }
struct Node {
    Addr words[47] = {};
    void set(unsigned offset, Addr value) { words[offset / 8] = value; }
    void sun(Addr owner) {
        set(0, kMain + 0x200bc30);
        set(80, Addr{1} << 32);
        set(168, 3);
        set(272, kMain + 0x200bba0);
        set(280, owner);
        set(304, address(this) + 272);
    }
};
}  // namespace

NXTEST(personal_fit) {
    nxrt::own::Scene s{};
    self_fit::View v;
    CHECK(!self_fit::camera(s, v));
    s.view_projection[0] = s.view_projection[5] = 1;
    s.view_projection[11] = 0.1f;
    s.view_projection[14] = 1;
    REQUIRE(self_fit::camera(s, v));
    nxrt::own::SelfShadow m{};
    m.clip[0] = m.clip[10] = 0.8f;
    m.clip[2] = -0.6f;
    m.clip[5] = 1;
    m.clip[8] = 0.6f;
    REQUIRE(self_fit::fit(v, {-1,-1,2}, {1,1,4}, m) == self_fit::Result::Visible);
    // At this distance the box ends halfway through, at z = 3.
    const auto x = [&](float a, float z) { return m.clip[0]*a + m.clip[2]*z + m.clip[3]; };
    CHECK(std::abs(x(-1,3)+1) < 1e-5f);
    CHECK(std::abs(x(1,2)-1) < 1e-5f);
    CHECK(x(-1,4) < -1);
    CHECK(std::abs(m.height - 0.5f) < 1e-5f);
    CHECK(self_fit::fit(v, {5,-1,2}, {6,1,4}, m) == self_fit::Result::Empty);
    CHECK(self_fit::fit(v, {1,-1,2}, {-1,1,4}, m) == self_fit::Result::Invalid);

    // A narrow lens cuts through the middle of every side of the
    // box. The back corners of the viewing volume lie on no box face.
    s.view_projection[0] = s.view_projection[5] = 5;
    REQUIRE(self_fit::camera(s, v));
    REQUIRE(self_fit::fit(v, {-.35f,-.4f,.5f}, {.35f,.4f,1.f}, m) == self_fit::Result::Visible);
    CHECK(std::abs(m.width - 1) < 1e-5f && std::abs(m.height - 1) < 1e-5f);
    CHECK(std::abs(x(-.16f,.8f)) <= 1.0001f);
    // The camera and the entire clipped volume now lie inside the box.
    REQUIRE(self_fit::fit(v, {-1,-1,-2}, {1,1,2}, m) == self_fit::Result::Visible);
    CHECK(std::abs(x(-.2f,1)) <= 1.0001f);
    CHECK(std::abs(x(.02f,.1f)) <= 1.0001f);
    REQUIRE(self_fit::fit(v, {-1,-.1f,3}, {1,.1f,4}, m) == self_fit::Result::Visible);
    CHECK(m.width > 0.99f && m.height < .2f);
}

NXTEST(shadow_primaries) {
    using namespace nxrt::own;
    const std::array<float, 3> red = {1, 0, 0};
    for (unsigned mode : {0u, 3u, 4u, 5u, 6u}) {
        const auto& m = mode == 0 ? kNoChange : mode < 5 ? kBt709ToBt2020 : kP3ToBt2020;
        const float mean = (m[0] + m[3] + m[6]) / 3;
        const auto wide = shade_tint(mode, red);
        const auto black = shade_tint(mode, {});
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(std::abs(wide[i] - m[3 * i] / mean) < 1e-6f);
            CHECK_EQ(black[i], 0.0f);
        }
    }
}

// On people red is the red of BT.709 in every picture mode with wide colours: 0.6274, 0.0691 and 0.0164 of BT.2020's, here over their mean.
NXTEST(shade_on_people) {
    for (unsigned mode : {3u, 4u, 5u, 6u}) {
        const auto red = figure_shade_tint(mode, {1, 0, 0});
        CHECK(std::abs(red[0] - 2.6400f) < 2e-3f && std::abs(red[1] - 0.2908f) < 2e-3f && std::abs(red[2] - 0.0690f) < 2e-3f);
    }
    const auto plain = figure_shade_tint(0, {1, 0, 0});   // CHECK_EQ keeps references, so not one into a temporary array
    CHECK_EQ(plain[0], 3.0f);
}

NXTEST(land_light) {
    using namespace nxrt;
    std::array<uint8_t, 0x70> block{};
    std::array<Addr, 8> argument{};
    nvn::be::GuestHeader picture{};
    picture.magic = nvn::be::kGuestMagic;
    picture.kind = static_cast<uint32_t>(nvn::be::Texture::kKind);
    int host = 0;
    picture.host = reinterpret_cast<decltype(picture.host)>(&host);
    const auto put = [&](unsigned at, auto v) { std::memcpy(block.data() + at, &v, sizeof v); };
    const auto fill = [&] {
        block = {};
        put(0, address(&picture));
        put(8, 0x54321u);
        put(16, std::array{0.01f, 0.02f, 7.0f, -5.0f});
        put(32, std::array{1.0f, 0.0f, 0.5f, 1.0f});
        put(48, std::array{0.0f, -2.0f, 0.0f});
        put(64, std::array{1000.0f, 0.0f, 0.0f});
        put(80, std::array{0.0f, 0.0f, 100.0f});
        put(96, 12.5f);
        put(100, uint8_t{1});
        put(104, 0.6f);
        put(108, 0.2f);
    };
    const float shade[] = {0.5f, 1, 1.5f}, black[3] = {};
    own::LandLight l;
    Addr texture = 0;
    CHECK(read_land(address(argument.data()), 3, 0x12, shade, l, texture));      // nothing there
    CHECK(l == own::LandLight{} && texture == 0);
    argument[5] = address(block.data());
    fill();
    REQUIRE(read_land(address(argument.data()), 3, 0x12, shade, l, texture));
    CHECK(texture == address(&picture) && (l.mask & 0xffffffff) == 0x1254321 && l.mask >> 32 == own::texture_tag(reinterpret_cast<uint64_t>(picture.host)));
    CHECK(l.scale[0] == 0.01f && l.scale[1] == 0.02f && l.shift[0] == 7 && l.shift[1] == -5);
    CHECK(l.strength[0] == 1 && l.strength[1] == 0 && l.strength[2] == 0.5f && l.strength[3] == 1);
    CHECK(l.way[0] == 0 && l.way[1] == 1 && l.way[2] == 0 && l.stops == 12.5f && l.tint_width == 0.6f && l.tint_strength == 0.2f);
    for (int i = 0; i < 3; ++i) {
        CHECK(std::abs(l.color[i] - 10 * own::kBt709ToBt2020[3 * i]) < 1e-4f && std::abs(l.around[i] - own::kBt709ToBt2020[3 * i + 2]) < 1e-5f);
        CHECK(l.tint[i] == shade[i]);
    }
    REQUIRE(read_land(address(argument.data()), 5, 0x12, black, l, texture));    // other colours, and no shade of its own: white
    CHECK(std::abs(l.color[0] - 10 * own::kP3ToBt2020[0]) < 1e-4f && l.tint[0] == 1 && l.tint[2] == 1);
    put(100, uint8_t{0});
    CHECK(read_land(address(argument.data()), 3, 0x12, shade, l, texture) && l.tint_strength == 0);
    // What cannot be right leaves the last answer alone.
    const own::LandLight good = l;
    const float none = std::numeric_limits<float>::quiet_NaN();
    for (unsigned at : {16u, 20u, 24u, 28u, 32u, 36u, 40u, 44u, 48u, 52u, 56u, 64u, 68u, 72u, 80u, 84u, 88u, 96u, 104u, 108u}) {
        fill();
        put(at, none);
        CHECK(!read_land(address(argument.data()), 3, 0x12, shade, l, texture) && l == good);
    }
    fill();
    put(52, 0.0f);                                                             // no way
    CHECK(!read_land(address(argument.data()), 3, 0x12, shade, l, texture));
    fill();
    put(8, 0x100000u);
    CHECK(!read_land(address(argument.data()), 3, 0x12, shade, l, texture));
    fill();
    picture.kind += 1;
    CHECK(!read_land(address(argument.data()), 3, 0x12, shade, l, texture) && l == good);
}

NXTEST(shade_at_half_distance) {
    float a[3], b[3], rate_a, rate_b;
    shade_endpoint(0, {0, 0, 1}, 0.25f, 0.5f, a, rate_a);
    shade_endpoint(0, {1, 0, 0}, 1.0f, 0.25f, b, rate_b);
    // Halfway between (0,0,0.75) and (3,0,0), at the mean rate 0.375.
    // Combining the two scalar settings first would give equal red and blue.
    const auto halfway = [&](unsigned i) { return 0.5f * (a[i] + b[i]) * (0.5f * (rate_a + rate_b)); };
    CHECK_EQ(halfway(0), 0.5625f);
    CHECK_EQ(halfway(1), 0.0f);
    CHECK_EQ(halfway(2), 0.140625f);
}

NXTEST(character_cast_switch) {
    Node task, argument, view, settings;
    std::array<uint8_t, 1713> bytes{};
    task.set(80, address(&argument));
    argument.set(0, address(&view));
    view.set(8, address(&settings));
    settings.set(224, address(bytes.data()));
    bool enabled = false;
    bytes[1712] = 1;
    REQUIRE(read_people_cast(address(&task), enabled));
    CHECK(enabled);
    bytes[1682] = 1;
    REQUIRE(read_people_cast(address(&task), enabled));
    CHECK(!enabled);
    bytes[1681] = 1;
    REQUIRE(read_people_cast(address(&task), enabled));
    CHECK(enabled);
}

NXTEST(distant_updates) {
    Node task, argument, view, settings, base;
    std::array<uint8_t, 920> scene{};
    task.set(80, address(&argument));
    argument.set(0, address(&view));
    view.set(8, address(&settings));
    settings.set(24, address(&base));
    settings.set(32, address(scene.data()));
    base.set(200, 3);
    scene[912] = 1;
    nxrt::own::SunLayout sun;
    REQUIRE(read_rotation(address(&task), sun));
    CHECK_EQ(sun.rotate_from, 2u);
    scene[882] = 1;
    REQUIRE(read_rotation(address(&task), sun));
    CHECK_EQ(sun.rotate_from, 5u);
    scene[881] = 1;
    base.set(168, 1);
    base.set(160, 4ull << 32);
    REQUIRE(read_rotation(address(&task), sun));
    CHECK_EQ(sun.rotate_from, 3u);
    base.set(160, 0);
    CHECK(!read_rotation(address(&task), sun));
}

// Every map has a camera and a limit of its own. The first view is the picture's.
NXTEST(caster_area) {
    Node owner, scene, views, camera[3], test[3], link[3];
    owner.set(8, address(&scene));
    owner.set(24, address(&owner));
    scene.set(0, 4);
    scene.set(112, address(&views));
    scene.set(120, address(&views) + 4 * 48);
    views.set(0, address(&owner));
    for (unsigned j = 0; j < 3; ++j) {
        views.set((j + 1) * 48, address(&camera[j]));
        camera[j].set(0, kMain + 0x20059e8);
        camera[j].set(312, address(&link[j]));
        camera[j].set(320, address(&link[j]) + 24);
        link[j].set(0, kMain + 0x21567b8);
        link[j].set(16, address(&test[j]));
        test[j].set(0, kMain + 0x2156780);
        test[j].set(208, 1024ull | (2048ull << 32));
        test[j].set(216, 128 << j);
        test[j].set(8, 1);
    }
    nxrt::own::SunLayout sun;
    sun.count = 3;
    REQUIRE(read_area_limits(address(&owner), sun));
    for (unsigned j = 0; j < 3; ++j) CHECK_EQ(sun.area[j], float(128 << j) / (1024 * 2048));
    test[1].set(208, 0);
    CHECK(!read_area_limits(address(&owner), sun));
    CHECK_EQ(sun.area[1], 256.0f / (1024 * 2048));
    test[1].set(208, 1024ull | (2048ull << 32));
    test[1].set(8, 0);                   // a test that is switched off sets no limit
    REQUIRE(read_area_limits(address(&owner), sun));
    CHECK_EQ(sun.area[1], 0.0f);
    CHECK_EQ(sun.area[2], 512.0f / (1024 * 2048));
    camera[2].set(320, address(&link[2]));
    REQUIRE(read_area_limits(address(&owner), sun));
    CHECK_EQ(sun.area[2], 0.0f);
}

NXTEST(places_in_several_lists) {
    SunPlaces places;
    std::vector<uint8_t> maps;
    size_t count = 5;   // the picture's own instances come first
    const auto fresh = [&](Addr renderer, Addr transform, uint32_t list) {
        if (places.seen(renderer, transform, list, count, maps)) return false;
        ++count;
        return true;
    };
    places.begin(7);
    places.start_row();
    CHECK(fresh(0x1000, 0x2000, 0));
    CHECK(!fresh(0x1000, 0x2000, 2));
    CHECK(!fresh(0x1000, 0x2000, 4));
    REQUIRE(maps.size() == 6);
    CHECK_EQ(int(maps[0]), 0);
    CHECK_EQ(int(maps[5]), 1 + 4 + 16);
    // Copies of one thing. Two lists share the third and fourth.
    places.start_row();
    for (Addr k = 0; k < 4; ++k) CHECK(fresh(0x5000, 0x8000 + 48 * k, 1));
    places.start_row();
    for (Addr k = 2; k < 6; ++k) CHECK_EQ(fresh(0x5000, 0x8000 + 48 * k, 3), k >= 4);
    REQUIRE(maps.size() == 12);
    const int expected[] = {2, 2, 2 + 8, 2 + 8, 8, 8};
    for (unsigned k = 0; k < 6; ++k) CHECK_EQ(int(maps[6 + k]), expected[k]);

    // One place more than there are slots for this number.
    places.begin(8);
    places.start_row();
    std::vector<Addr> same;
    const uint32_t home = SunPlaces::home(0x1000, 0x10000);
    for (Addr at = 0x10000; same.size() <= SunPlaces::kTries; at += 16)
        if (SunPlaces::home(0x1000, at) == home) same.push_back(at);
    const size_t first = count;
    for (Addr at : same) CHECK(fresh(0x1000, at, 0));
    for (Addr at : same) CHECK_EQ(fresh(0x1000, at, 1), at == same.back());
    REQUIRE(count == first + same.size() + 1);
    for (size_t k = 0; k + 1 < same.size(); ++k) CHECK_EQ(int(maps[first + k]), 1 + 2);
    CHECK_EQ(int(maps[count - 2]), 1);
    CHECK_EQ(int(maps[count - 1]), 2);

    // A row that fails takes its places back, and the next one gets their numbers.
    places.begin(9);
    places.start_row();
    const size_t start = count;
    CHECK(fresh(0x1000, 0x2000, 0));
    CHECK(fresh(0x1000, 0x3000, 0));
    count = start;
    places.undo_row(count, maps);
    places.start_row();
    CHECK(fresh(0x1000, 0x4000, 3));
    CHECK_EQ(int(maps[start]), 8);
    CHECK(fresh(0x1000, 0x2000, 4));
    REQUIRE(maps.size() == start + 2);
    CHECK_EQ(int(maps[start + 1]), 16);
}

NXTEST(sun_layout) {
    Node task, argument, view, settings, pass, binding, ring;
    task.set(80, address(&argument));
    argument.set(0, address(&view));
    view.set(8, address(&settings));
    std::array<float, 200> group{};
    settings.set(24, address(group.data()));
    group[(608 + 72)/4] = 0.01f;
    group[(688 + 72)/4] = 0.04f;
    pass.set(208, address(&binding));
    binding.set(0, kMain + 0x2008808);
    binding.set(40, address(&ring));
    ring.set(16, 1);
    std::array<std::array<float, 4>, 30> data{};
    ring.set(40, address(data.data()));
    ring.set(48, sizeof data);
    for (unsigned i = 0; i < 5; ++i)
        for (int j = 0; j < 4; ++j) data[4*i+j][j] = 1;
    data[18][3] = 0.25f;
    data[20][0] = 0.5f;
    for (int i = 0; i < 4; ++i) {
        data[21][i] = 1.0f / 2048;
        data[22][i] = -0.002f;
        data[24+i][3] = float(10 << i);
    }
    nxrt::own::SunLayout fit;
    REQUIRE(read_sun_layout(address(&task), address(&pass), 5, fit));
    CHECK_EQ(fit.count, 5u);
    CHECK_EQ(fit.clip[4][10], -1.0f);
    CHECK_EQ(fit.clip[4][11], 0.75f);
    CHECK_EQ(fit.bias[3], 0.002f);
    CHECK_EQ(fit.character_bias[1], 0.04f);
    CHECK_EQ(fit.sphere[2][3], 40.0f);
    data[17][2] = NAN;
    CHECK(!read_sun_layout(address(&task), address(&pass), 5, fit));
    REQUIRE(read_sun_layout(address(&task), address(&pass), 4, fit));  // inactive row
    ring.set(16, 2);
    CHECK(!read_sun_layout(address(&task), address(&pass), 4, fit));
}

NXTEST(match_camera) {
    Node stack, graph, depth, other, sun, self_node, stale, a, b, deferred;
    const Addr camera = address(&stack) + 64;
    const Addr task = address(&stack) + 32, inputs = address(&depth) + 88;
    const Addr nodes[] = {address(&other), address(&sun), address(&depth), address(&self_node), address(&deferred)};
    stack.set(0, address(&graph));
    graph.set(48, address(nodes));
    graph.set(56, address(nodes + 5));
    deferred.set(0, kMain + 0x200bac8);
    deferred.set(80, Addr{1} << 32);
    deferred.set(200, address(&depth));
    deferred.set(320, kMain + 0x200ba38);
    deferred.set(328, address(&b));
    deferred.set(352, address(&deferred) + 320);
    depth.set(96, address(&depth));
    self_node.set(0, kMain + 0x200c338);  // an inactive node is valid, an untyped one is not
    depth.set(0, kMain + 0x2007fa0);
    depth.set(128, kMain + 0x2007e80);
    depth.set(144, address(&stale));
    depth.set(160, inputs + 40);
    stale.set(40, camera);
    a.set(40, camera + 8);
    b.set(40, camera);
    other.sun(address(&a));
    sun.sun(address(&b));
    const SunView view = sun_view(task, inputs, camera);
    CHECK_EQ(view.owner, address(&b));
    CHECK_EQ(view.count, 3u);
    CHECK_EQ(view.deferred, address(&deferred));
    deferred.set(328, address(&a));
    CHECK_EQ(sun_view(task, inputs, camera).deferred, 0ull);
    deferred.set(328, address(&b));
    depth.set(144, 0);
    CHECK_EQ(sun_view(task, inputs, camera).owner, address(&b));
    sun.set(80, 0);
    CHECK(!sun_view(task, inputs, camera).absent);  // a different camera proves nothing
    other.set(0, kMain + 0x200bf00);
    other.set(192, kMain + 0x200be70);
    other.set(224, address(&other) + 192);
    CHECK(sun_view(task, inputs, camera).absent);
    self_node.set(0, 0);
    CHECK(!sun_view(task, inputs, camera).absent);
    self_node.set(0, kMain + 0x200c338);
    other.set(224, 0);
    CHECK(!sun_view(task, inputs, camera).absent);
    other.set(224, address(&other) + 192);
    Node collection, person, matrix;
    self_node.set(80, Addr{1} << 32);
    self_node.set(336, kMain + 0x200c2a8);
    self_node.set(344, address(&b));
    self_node.set(352, address(&collection));
    self_node.set(368, address(&self_node) + 336);
    sun.set(80, Addr{1} << 32);
    auto both = sun_view(task, inputs, camera);
    CHECK_EQ(both.owner, address(&b));
    CHECK_EQ(both.people, address(&collection));
    sun.set(80, 0);
    auto cleared = sun_view(task, inputs, camera);
    CHECK_EQ(cleared.deferred, address(&deferred));
    REQUIRE(cleared.absent);
    REQUIRE(cleared.people == address(&collection));
    collection.set(8, address(&person));
    collection.set(16, address(&person) + 160);
    person.set(0, 1);
    person.set(128, 1);
    person.set(144, 2048ull | (2048ull << 32));
    person.set(88, address(&matrix));
    person.set(96, 0xfc);
    float projection[16] = {};
    projection[0] = projection[5] = projection[10] = projection[15] = 1;
    std::memcpy(matrix.words + 14, projection, sizeof projection);
    nxrt::own::Scene self;
    REQUIRE(read_self_shadows(cleared.people, self));
    CHECK_EQ(self.self_shadows, 1u);
    CHECK_EQ(self.personal[0].clip[10], -1.0f);
    CHECK_EQ(self.personal[0].clip[11], 1.0f);
    CHECK_EQ(self.personal[0].size, 2048u);
    CHECK_EQ(self.personal[0].depth, 1.0f);
    CHECK_EQ(self.personal[1].size, 0u);
    person.set(0, 1 | (2ull << 32));   // the first two slots need not be visible
    person.set(144, 1024ull | (1024ull << 32));
    person.set(152, 0x3f000000);
    REQUIRE(read_self_shadows(cleared.people, self));
    CHECK_EQ(self.personal[2].size, 1024u);
    CHECK_EQ(self.personal[2].fade, 0.5f);
    CHECK_EQ(self.personal[0].size, 0u);
    person.set(152, 0x7f800000);
    CHECK(!read_self_shadows(cleared.people, self));
    CHECK_EQ(self.self_shadows, 0u);
    CHECK_EQ(self.personal[2].size, 0u);
    // A bad row must leave that actor lit without discarding the others.
    std::memcpy(person.words + 20, person.words, 160);
    person.set(160, 1 | (15ull << 32));
    person.set(160 + 152, 0);
    collection.set(16, address(&person) + 320);
    CHECK(!read_self_shadows(cleared.people, self));
    CHECK_EQ(self.self_shadows, 1u);
    CHECK_EQ(self.personal[2].size, 0u);
    CHECK_EQ(self.personal[15].size, 1024u);
    // The pose list starts at the later slot. Only the first slot is
    // outside the picture. Keep the original slot and its own actor.
    Node away{}, near_pose{};
    person.set(152, 0);
    person.set(120, address(&away));
    person.set(160 + 120, address(&near_pose));
    collection.set(48, address(&near_pose));
    near_pose.set(0, address(&away));
    const auto pose = [](Node& n, float x) {
        n.set(16, address(&n));
        const float box[] = {x - 1, -1, 2, 0, x + 1, 1, 4, 0};
        std::memcpy(n.words + 8, box, sizeof box);
    };
    pose(near_pose, 0);
    pose(away, 9);
    self.view_projection[0] = self.view_projection[5] = self.view_projection[14] = 1;
    self.view_projection[11] = .1f;
    REQUIRE(read_self_shadows(cleared.people, self));
    CHECK_EQ(self.self_shadows, 1u);
    CHECK_EQ(self.personal[2].size, 0u);
    CHECK_EQ(self.personal[15].actor, address(&near_pose));
    CHECK_EQ(self.personal[15].width, .5f);
    CHECK_EQ(self.personal[15].height, .5f);

    collection.set(16, address(&person) + 160);
    person.set(0, 257);
    nxrt::own::Scene skipped;
    REQUIRE(read_self_shadows(cleared.people, skipped));
    CHECK_EQ(skipped.self_shadows, 0u);
    collection.set(16, address(&person) + 161);
    CHECK(!read_self_shadows(cleared.people, skipped));
    sun.set(80, Addr{1} << 32);
    sun.set(168, 0);
    CHECK_EQ(sun_view(task, inputs, camera).owner, 0ull);
    CHECK(!sun_view(task, inputs, camera).absent);
    sun.set(168, 1);
    CHECK_EQ(sun_view(task, inputs, camera).count, 1u);
    sun.set(168, 6);
    CHECK_EQ(sun_view(task, inputs, camera).owner, 0ull);
    CHECK(!sun_view(task, inputs, camera).absent);
    sun.set(168, 5);
    sun.set(280, 0);
    CHECK(!sun_view(task, inputs, camera).absent);
    sun.set(280, address(&b));
    sun.set(304, address(&other) + 272);
    CHECK(!sun_view(task, inputs, camera).absent);
    CHECK_EQ(sun_view(task, inputs, camera).owner, 0ull);
}

// No sun or probe. Only the execution closure identifies the camera's active local-light ring.
NXTEST(indoor_lamps) {
    Node task, depth, owner, list, holder, ring, block;
    ::Ctx ctx{};
    ctx.x[20] = address(&task);
    ctx.x[21] = address(&depth);
    const Addr camera = address(&task) + 64;
    task.set(8, camera);
    depth.set(8, address(&holder));
    depth.set(88, kMain + 0x2007f10);
    depth.set(96, address(&owner));
    depth.set(120, address(&depth) + 88);
    holder.set(0, kMain + 0x2008808);
    holder.set(40, address(&ring));
    ring.set(24, address(&block));
    ring.set(32, 0x130);
    owner.set(0, address(&task));
    owner.set(40, camera);
    owner.set(72, address(&list));
    list.set(0, address(&task));
    struct Row { float v[36]; uint32_t type, reserved[3]; };
    static_assert(sizeof(Row) == 160);
    Row rows[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        auto& row = rows[i];
        row.type = i + 1;
        row.v[0] = 10;
        row.v[3] = 4;
        row.v[10] = -1;
        row.v[11] = row.v[12] = row.v[15] = 1;
        row.v[16] = 2;
        row.v[17] = 3;
        row.v[18] = 0.25f;
        row.v[19] = 0;
    }
    list.set(24, 1);
    list.set(48, address(rows));
    list.set(56, sizeof rows);
    list.set(176, 5);
    // The sun through cloth: a power in the sixth row, then turned away, always, what a shadow leaves, bend.
    for (const auto& [at, v] : {std::pair{92, 2.0f}, {96, 0.25f}, {100, 0.125f}, {104, 0.5f}, {108, 0.75f}}) std::memcpy(reinterpret_cast<char*>(&block) + at, &v, 4);
    nxrt::own::Light indoor;
    REQUIRE(own_read_light(ctx, indoor));
    CHECK_EQ(indoor.sun_color[0], 0.0f);
    CHECK(indoor.through_power == 2.0f && indoor.through_turned == 0.25f && indoor.through_always == 0.125f);
    CHECK(indoor.through_shade == 0.5f && indoor.through_bend == 0.75f);
    CHECK_EQ(indoor.irradiance, 0ull);
    REQUIRE(indoor.local.size() == 4);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK_EQ(static_cast<unsigned>(indoor.local[i].kind), i + 1);
        CHECK_EQ(indoor.local[i].color[0], 10.0f);
        const float gains[4] = {2, 3, 0.25f, 0};
        CHECK(!std::memcmp(indoor.local[i].gains, gains, sizeof gains));
    }
    for (const float reach : {100000.0f, 1000000.0f}) {           // as far as some scenes let a lamp reach
        rows[0].v[3] = reach;
        nxrt::own::Light far;
        REQUIRE(own_read_light(ctx, far));
        REQUIRE(far.local.size() == 4);
        CHECK_EQ(far.local[0].radius, reach);
    }
    rows[0].v[3] = 4;
    // A pane whose front leans towards its side by 30 degrees: it looks the way that its corners do, and is lower by the cosine.
    const Row straight = rows[2];
    rows[2].v[8] = 0.5f;
    rows[2].v[10] = -0.8660254f;
    rows[2].v[11] = 3;
    rows[2].v[15] = 2;
    nxrt::own::Light leaning;
    REQUIRE(own_read_light(ctx, leaning));
    REQUIRE(leaning.local.size() == 4);
    const auto& pane = leaning.local[2];
    CHECK(std::abs(pane.direction[0]) < 1e-6f && pane.direction[1] == 0 && std::abs(pane.direction[2] + 1) < 1e-6f);
    CHECK(pane.right[0] == 1 && std::abs(pane.half_width - 3) < 1e-6f && std::abs(pane.half_height - 1.7320508f) < 1e-6f);
    rows[2] = straight;
    // The sky and ground rows carry radiance. Direct light is already irradiance.
    const float sky[4] = {0.5f, 0, 0, 0}, ground[4] = {0, 0.25f, 0, 0};
    std::memcpy(block.words + 6, sky, sizeof sky);
    std::memcpy(block.words + 8, ground, sizeof ground);
    nxrt::own::Light dome;
    REQUIRE(own_read_light(ctx, dome));
    CHECK(std::abs(dome.sky_color[0] - 1.57079633f) < 1e-6f);
    CHECK(std::abs(dome.ground_color[1] - 0.78539816f) < 1e-6f);
    CHECK_EQ(dome.local[0].color[0], indoor.local[0].color[0]);

    // Fabricated block-linear cube. Check a half-row crossing, the second group,
    // all faces, a replacement at the same address and mismatched handles.
    Node scene;
    std::array<Addr, 128> env{};
    Node header;
    std::array<uint8_t, 6 * 1024> pixels{};
    const Addr levels[] = {address(pixels.data())};
    owner.set(8, address(&scene));
    scene.set(288, address(env.data()));
    env[126] = address(&header) + 0xb0;
    env[127] = 43;
    block.set(256, 43);
    header.set(0, 0x49545242);
    header.set(24, Addr{0x901} << 32);
    header.set(32, Addr{16} << 32);
    header.set(40, 16);
    header.set(48, (Addr{1} << 32) | 6);
    header.set(80, pixels.size());
    header.set(112, address(levels));
    for (unsigned i = 0; i < 6; ++i) {
        pixels[1024 * i] = static_cast<uint8_t>(30 + i);
        pixels[1024 * i + 512 + 64 + 1] = static_cast<uint8_t>(90 + i);
    }
    nxrt::own::Light first;
    REQUIRE(own_read_light(ctx, first));
    REQUIRE(first.dome);
    for (unsigned i = 0; i < 6; ++i) {
        CHECK_EQ(first.dome->rg[i * 512], 30u + i);
        CHECK_EQ(first.dome->rg[i * 512 + (8 * 16 + 8) * 2 + 1], 90u + i);
    }
    CHECK(std::abs(first.up_weights[1] - 92.0f / (4 * 255)) < 1e-6f);
    pixels[0] = 7;
    nxrt::own::Light second;
    REQUIRE(own_read_light(ctx, second));
    REQUIRE(second.dome);
    CHECK_EQ(first.dome->rg[0], 30u);
    CHECK_EQ(second.dome->rg[0], 7u);
    env[127] = 44;
    nxrt::own::Light mismatch;
    REQUIRE(own_read_light(ctx, mismatch));
    CHECK(!mismatch.dome);
    owner.set(8, 0);
    // Two different unknown kinds, one repeated. A rejected range does not erase either kind.
    rows[0].type = 99;
    rows[1].type = 42;
    rows[2].type = 99;
    rows[4].type = 1;
    rows[4].v[3] = -1;
    nxrt::own::Light mixed;
    REQUIRE(own_read_light(ctx, mixed));
    CHECK_EQ(mixed.local.size(), 1u);
    list.set(176, 1);
    rows[0] = rows[4];
    nxrt::own::Light invalid;
    REQUIRE(own_read_light(ctx, invalid));
    CHECK(invalid.local.empty());
    CHECK(lamp_scratch().unknown.contains(42));
    CHECK(lamp_scratch().unknown.contains(99));
    for (unsigned kind = 100; kind < 140; ++kind) {
        rows[0].type = kind;
        REQUIRE(own_read_light(ctx, invalid));
    }
    CHECK_EQ(lamp_scratch().unknown.size(), 32u);
    owner.set(40, camera + 8);
    nxrt::own::Light other;
    REQUIRE(own_read_light(ctx, other));
    CHECK(other.local.empty());
}
