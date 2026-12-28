// SPDX-License-Identifier: GPL-3.0-or-later
// The capsule task's transform, list filtering and conservative screen bounds.
#include "ObeliskChamber_own_capsules.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_renderer)

using namespace nxrt;
namespace cap = games::ObeliskChamber::own_read::capsule;

NXTEST(capsule_pose) {
    cap::Box b{};
    b.origin[0] = 11;
    b.origin[1] = -4;
    b.origin[2] = 8;
    b.axes[0][1] = 2;
    b.axes[1][0] = 1;
    b.axes[2][2] = 4;
    b.high[0] = 3;
    b.high[1] = b.high[2] = 1;
    for (int i = 0; i < 3; ++i) b.low[i] = -b.high[i];
    b.strength = 0.75f;
    b.range = 2;
    own::Capsule c{};
    REQUIRE(cap::convert(b, c));
    CHECK(c.radius == 1 && c.falloff == 2 && c.strength == b.strength);
    CHECK(c.core[0] == 2 && c.core[1] == 0 && c.core[2] == 0);
    CHECK(c.reach[0] == 3 && c.reach[1] == 10 && c.reach[2] == 12);
    for (int j = 0; j < 3; ++j) {
        CHECK(c.center[j] == b.origin[j]);
        const auto* r = c.local[j];
        CHECK(r[0] * 11 - r[1] * 4 + r[2] * 8 + r[3] == 0);
    }
    CHECK(c.local[0][1] == 0.5f && c.local[1][0] == 1 && c.local[2][2] == 0.25f);
    b.axes[1][0] = 0;
    CHECK(!cap::convert(b, c));
    b.axes[1][0] = 1;
    b.low[0] = 4;
    CHECK(!cap::convert(b, c));
}

NXTEST(capsule_grid) {
    float clip[16]{};
    clip[0] = clip[5] = clip[14] = 1;  // forward +z
    own::CapsuleGrid grid{};
    std::vector<own::Capsule> objects;
    CHECK_EQ(own::bin_capsules(clip, 1, objects, grid), 0u);
    own::Capsule c{};
    c.center[1] = 2;
    c.center[2] = 4;
    c.reach[0] = c.reach[1] = c.reach[2] = 0.1f;
    objects.assign(own::kMaxCapsules, c);
    CHECK_EQ(own::bin_capsules(clip, 1, objects, grid), 256u);
    CHECK_EQ(grid.mask[16][7], ~0u);
    CHECK_EQ(grid.words[32 + 13], 255u);
    CHECK_EQ(grid.words[32 + 4], 0u);
    CHECK_EQ(grid.words[50 + 1], 255u);
    CHECK_EQ(grid.words[50 + 2], 255u);
    objects.resize(1);
    c.center[2] = -1;
    objects.push_back(c);
    c.center[2] = 4;
    c.center[0] = 12;
    objects.push_back(c);
    CHECK_EQ(own::bin_capsules(clip, -1, objects, grid), 1u);
    CHECK_EQ(grid.words[32 + 4], 1u);
    CHECK_EQ(grid.words[32 + 13], 0u);
    CHECK_EQ(grid.mask[16][7], 0u);
    c.center[0] = c.center[1] = c.center[2] = 0;
    CHECK_EQ(own::bin_capsules(clip, 1, {c}, grid), 1u);
    CHECK_EQ(grid.words[0], 1u);
    CHECK_EQ(grid.words[31], 1u);
}

NXTEST(capsule_lists) {
    using namespace games::ObeliskChamber::own_read;
    const auto addr = [](const void* p) { return reinterpret_cast<Addr>(p); };
    alignas(8) uint8_t node[256]{}, owner[128]{}, source[128]{};
    std::array<Addr, 3> list{};
    std::vector<std::array<Addr, 10>> entries(257);
    cap::Box b{};
    for (int i = 0; i < 3; ++i) {
        b.axes[i][i] = 1;
        b.low[i] = -1;
        b.high[i] = 1;
    }
    b.strength = b.range = 1;
    std::memcpy(source + 16, &b, sizeof b);
    for (auto& e : entries) e[0] = addr(source);
    const auto at = [](uint8_t* p, Addr a) { std::memcpy(p, &a, sizeof a); };
    list = {addr(entries.data()), addr(entries.data() + entries.size()), addr(entries.data() + entries.size())};
    at(owner + 120, addr(list.data()));
    at(node + 112, 1);
    at(node + 208, kMain + 0x200b8d0);
    at(node + 216, addr(owner));
    at(node + 240, addr(node + 208));
    std::vector<own::Capsule> objects;
    cap::Counts counts;
    struct Reset {
        decltype(snapshot_span) saved = snapshot_span;
        ~Reset() { snapshot_span = saved; }
    } reset;
    snapshot_span = [](Addr a, uint64_t) { return a > 4096; };
    REQUIRE(cap::read_node(addr(node), 1, objects, counts)); // disabled
    node[84] = 1;
    REQUIRE(cap::read_node(addr(node), 2, objects, counts)); // the other view
    CHECK(objects.empty());
    REQUIRE(cap::read_node(addr(node), 1, objects, counts));
    CHECK_EQ(counts.overflow, 1u);
    CHECK_EQ(objects.size(), 256u);
    objects.clear();
    list[1] = list[0];
    REQUIRE(cap::read_node(addr(node), 1, objects, counts));
    CHECK(objects.empty());
    list[1] += 160;
    entries[0][0] = 0;
    REQUIRE(cap::read_node(addr(node), 1, objects, counts));
    CHECK_EQ(counts.invalid, 1u);
    CHECK_EQ(objects.size(), 1u);
    at(node + 208, 0x1234);
    CHECK(!cap::read_node(addr(node), 1, objects, counts));
    CHECK_EQ(counts.unknown, 0x1234u);
}
