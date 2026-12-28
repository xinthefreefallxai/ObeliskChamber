// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of a place's surroundings ([gfx] own_renderer, ObeliskChamber_own_surroundings.cpp) on made-up objects: which boxes count, and that
// what is half there or nonsense is left out.
#include <array>
#include <cstring>
#include <limits>
#include <memory>

#include "ObeliskChamber_own_reader.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_surroundings_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::kMain;

namespace {
uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
constexpr uint32_t kSampler = 0x10200000;

struct Object {
    alignas(16) uint8_t bytes[0x400] = {};
    template<class T> void put(uint32_t offset, T v) { std::memcpy(bytes + offset, &v, sizeof v); }
    void put(uint32_t offset, const Object& o) { put(offset, addr(&o)); }
};

// A place with three pairs of cubes, numbers 0 to 2, and a graph with one pass that has the block.
struct Game {
    struct Pair {
        Object node, owner, picture[2];
        std::array<uint64_t, 2> registered[2];
        nvn::be::GuestHeader texture[2];
    };
    std::array<Pair, 3> pairs;
    Object environment, scene, view, inputs, stack, argument, graph, pass, second, holder, ring, block, seen, other;   // seen, other: scene blocks of two views
    std::array<uint64_t, 2> passes;
    nvn::be::GuestHeader whole;
    ::Ctx c{};
    static uint32_t id(uint32_t pair, uint32_t which) { return 0x100 * (pair + 1) + 0x20 * which; }
    static uint64_t host(uint32_t pair, uint32_t which) { return 0x10000 * (pair + 1) + 0x1000 * which; }
    Game() {
        const auto header = [](uint64_t h) {
            return nvn::be::GuestHeader{reinterpret_cast<nvn::be::Obj*>(h), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)};
        };
        for (uint32_t i = 0; i < 3; ++i) {
            Pair& p = pairs[i];
            p.node.put(32, i);
            p.node.put(40, p.owner);
            for (uint32_t k = 0; k < 2; ++k) {
                p.owner.put(0x328 + 8 * k, p.picture[k]);
                p.texture[k] = header(host(i, k));
                p.registered[k] = {addr(&p.texture[k]), id(i, k)};
                p.picture[k].put(0, kMain + 0x1f8fa08);
                p.picture[k].put(40, addr(&p.texture[k]));
                p.picture[k].put(96, addr(&p.registered[k]));
            }
        }
        pairs[1].node.put(0, pairs[0].node);
        pairs[1].node.put(8, pairs[2].node);
        environment.put(0x318, pairs[1].node);
        environment.put(0x320, uint64_t{3});
        scene.put(288, environment);
        view.put(8, scene);
        inputs.put(0, seen);
        inputs.put(96, view);
        whole = header(0x90000);
        argument.put(64, addr(&whole));
        argument.put(72, uint32_t{0x77});
        stack.put(0, graph);                              // the task lies 32 bytes behind it
        stack.put(32 + 56, inputs);
        stack.put(32 + 80, argument);
        passes = {addr(&pass), addr(&second)};
        graph.put(48, addr(passes.data()));
        graph.put(56, addr(passes.data() + 1));
        pass.put(0, kMain + 0x20088f8);
        pass.put(84, uint8_t{1});
        pass.put(88, seen);
        pass.put(264, holder);
        holder.put(0, kMain + 0x2008808);
        holder.put(40, ring);
        ring.put(16, uint32_t{1});
        ring.put(24 + 16, block);
        ring.put(32 + 16, uint64_t{0x380});
        c.x[20] = addr(&stack) + 32;
        c.x[21] = addr(&inputs);
    }
    void box(uint32_t at, uint32_t number, uint32_t diffuse, uint32_t mirrored) {
        block.put(16 * at, std::array<float, 4>{10.0f * number, 2, -3, static_cast<float>(number)});
        block.put(128 + 16 * at, std::array<float, 4>{4, 5, 6, 1});
        block.put(256 + 16 * at, std::array<float, 4>{0.5f, 1, 2, 0.75f});
        block.put(384 + 16 * at, std::array<float, 4>{0.25f, 1, 2, 0});
        block.put(768 + 8 * at, uint64_t{kSampler | mirrored});
        block.put(832 + 8 * at, uint64_t{kSampler | diffuse});
    }
    void box(uint32_t at, uint32_t number) { box(at, number, id(number, 0), id(number, 1)); }
    own::Surroundings read() const {
        own::Surroundings s;
        own_read::own_read_surroundings(c, s);
        return s;
    }
};
uint64_t handle(uint32_t id, uint64_t host) { return uint64_t{own::texture_tag(host)} << 32 | id; }
}  // namespace

NXTEST(fixed_selection) {
    auto g = std::make_unique<Game>();
    Object visible, target, settings, holder, ring;
    g->argument.put(8, settings);
    g->argument.put(24, visible);
    g->argument.put(32, target);
    settings.put(112, uint8_t{1});
    settings.put(113, uint8_t{1});
    g->graph.put(56, addr(g->passes.data() + 2));
    g->second.put(0, kMain + 0x2008d30);
    g->second.put(84, uint8_t{1});
    g->second.put(128, g->seen);
    g->second.put(152, holder);
    g->second.put(168, g->holder);
    holder.put(0, kMain + 0x2008808);
    holder.put(40, ring);
    g->box(0, 2);
    Object fixed = g->block;
    ring.put(24, fixed);
    ring.put(32, uint64_t{0x380});
    g->box(0, 1);
    visible.put(32, 1u);
    target.put(32, 1u);
    auto s = g->read();
    REQUIRE(s.fixed_read && s.fixed_count == 1 && s.count == 1);
    CHECK_EQ(s.fixed[0].center[0], 20.0f);
    CHECK_EQ(s.boxes[0].center[0], 10.0f);
    visible.put(32, 0u);
    auto turned = g->read();
    CHECK_EQ(turned.count, 0u);
    CHECK(turned.fixed_count == 1 && turned.fixed[0] == s.fixed[0]);
    target.put(32, 0u);
    CHECK(g->read().fixed_read && g->read().fixed_count == 0);
    target.put(36, int32_t{-1});
    CHECK(!g->read().fixed_read);
    target.put(36, 0u);
    target.put(32, 9u);
    CHECK(!g->read().fixed_read);
    target.put(32, 1u);
    settings.put(113, uint8_t{0});
    CHECK(!g->read().fixed_read);
    settings.put(113, uint8_t{1});
    Object other = g->second;
    other.put(152, g->holder);
    std::array<uint64_t, 3> passes{addr(&g->pass), addr(&g->second), addr(&other)};
    g->graph.put(48, addr(passes.data()));
    g->graph.put(56, addr(passes.data() + passes.size()));
    CHECK(!g->read().fixed_read);  // two different blocks for this same view
    other.put(128, g->other);
    CHECK(g->read().fixed_read);
    fixed.put(768, uint64_t{});
    g->pairs[2].texture[1].magic = 0;
    CHECK(g->read().fixed_read);
    CHECK_EQ(g->read().fixed[0].diffuse, s.fixed[0].diffuse);
    fixed.put(832, uint64_t{});
    const auto loading = g->read();
    REQUIRE(loading.fixed_read && loading.fixed_count == 1);
    CHECK_EQ(loading.fixed[0].diffuse, 0u);
    CHECK_EQ(loading.fixed[0].center[0], 20.0f);
    fixed.put(832, uint64_t{999});
    CHECK(!g->read().fixed_read);
    fixed = g->block;
    g->second.put(128, g->environment); // same graph, another view
    CHECK(!g->read().fixed_read);
}

NXTEST(camera_selection) {
    auto g = std::make_unique<Game>();
    Object visible;
    g->argument.put(24, visible);
    g->box(0, 0);
    g->box(1, 1);  // still owned here, but no longer in the grid
    visible.put(32, 1u);
    auto s = g->read();
    REQUIRE(s.read);
    REQUIRE(s.count == 1);
    CHECK_EQ(s.boxes[0].center[0], 0.0f);
    visible.put(32, 0u);
    CHECK_EQ(g->read().count, 0u);
    visible.put(32, 2u);
    CHECK_EQ(g->read().count, 2u);
    visible.put(32, 9u);  // never step past the end of the block
    CHECK_EQ(g->read().count, 2u);
}

NXTEST(boxes_of_the_place) {
    auto g = std::make_unique<Game>();
    g->box(0, 2);
    g->box(3, 1);                                         // the ones between are empty
    const own::Surroundings s = g->read();
    CHECK(s.read);
    CHECK_EQ(s.count, 2u);
    CHECK_EQ(s.left_over, 0u);
    CHECK_EQ(s.mirrored, handle(0x77, 0x90000));
    CHECK_EQ(s.boxes[0].center[0], 20.0f);
    CHECK_EQ(s.boxes[0].half[2], 6.0f);
    CHECK_EQ(s.boxes[0].fade_below[0], 0.5f);
    CHECK_EQ(s.boxes[0].fade_above[0], 0.25f);
    CHECK(s.boxes[0].weight[0] == 1.0f && s.boxes[0].weight[1] == 0.75f);
    CHECK_EQ(s.boxes[0].diffuse, handle(Game::id(2, 0), Game::host(2, 0)));
    CHECK_EQ(s.boxes[1].mirrored, handle(Game::id(1, 1), Game::host(1, 1)));
}

// The block still has the boxes of the place before: a number that this place does not have, or has for other cubes.
NXTEST(left_over_boxes) {
    auto g = std::make_unique<Game>();
    g->box(0, 0);
    g->box(1, 5, 0x500, 0x520);
    g->box(2, 1, 0x600, Game::id(1, 1));
    g->box(3, 2, Game::id(2, 0), 0x620);
    const own::Surroundings s = g->read();
    CHECK_EQ(s.count, 1u);
    CHECK_EQ(s.left_over, 3u);
    CHECK_EQ(s.boxes[0].diffuse, handle(Game::id(0, 0), Game::host(0, 0)));
}

NXTEST(unfinished_and_nonsense) {
    auto g = std::make_unique<Game>();
    for (uint32_t i = 0; i < 3; ++i) g->box(i, i);
    CHECK_EQ(g->read().count, 3u);
    g->pairs[0].texture[1].magic = 0;                     // no cube there yet
    CHECK_EQ(g->read().count, 2u);
    g->pairs[2].node.put(40, uint64_t{0});                // no owner: the other ones still count
    CHECK_EQ(g->read().count, 1u);
    g->block.put(128 + 16, std::numeric_limits<float>::quiet_NaN());
    CHECK_EQ(g->read().count, 0u);
    g->box(1, 1);
    g->block.put(16 + 12, std::numeric_limits<float>::infinity());
    CHECK_EQ(g->read().count, 0u);
    g->box(1, 1);
    g->block.put(256 + 16 + 12, 0.0f);                    // the game gives it no weight
    g->block.put(128 + 16 + 12, 0.0f);
    CHECK_EQ(g->read().count, 0u);
    g->box(1, 1);
}

// The room's walls: two corners, and a number that says there are any.
NXTEST(walls) {
    auto g = std::make_unique<Game>();
    g->box(0, 1);
    g->block.put(512, std::array<float, 4>{-1, -2, -3, 0});
    g->block.put(640, std::array<float, 4>{4, 5, 6, 0});
    CHECK(!g->read().boxes[0].has_walls);
    g->block.put(512 + 12, 1.0f);
    const own::Surroundings::Box b = g->read().boxes[0];
    CHECK(b.has_walls);
    for (int i = 0; i < 3; ++i) CHECK(b.walls[0][i] == -1.0f - i && b.walls[1][i] == 4.0f + i);
    g->block.put(640 + 4, std::numeric_limits<float>::quiet_NaN());   // the room stays, without them
    CHECK_EQ(g->read().count, 1u);
    CHECK(!g->read().boxes[0].has_walls);
}

NXTEST(broken_lists) {
    auto g = std::make_unique<Game>();
    g->box(0, 1);
    g->pairs[0].node.put(0, g->pairs[1].node);            // the tree goes round in a circle
    g->pairs[2].node.put(8, g->pairs[1].node);
    CHECK(!g->read().read);
    CHECK_EQ(g->read().count, 0u);
    g = std::make_unique<Game>();
    g->box(0, 1);
    g->environment.put(0x320, uint64_t{2});               // it says two and has three
    CHECK(!g->read().read);
    g->environment.put(0x320, uint64_t{4});
    CHECK(!g->read().read);
    g->environment.put(0x320, uint64_t{1} << 40);
    CHECK(!g->read().read);
    g->environment.put(0x320, uint64_t{0});               // a place without cubes
    CHECK(!g->read().read);
    CHECK_EQ(g->read().mirrored, handle(0x77, 0x90000));
    g = std::make_unique<Game>();
    g->box(0, 1);
    CHECK_EQ(g->read().count, 1u);
    g->pass.put(84, uint8_t{0});                          // the pass is switched off
    CHECK(!g->read().read);
    g->pass.put(84, uint8_t{1});
    g->ring.put(32 + 16, uint64_t{0x130});                // another block
    CHECK(!g->read().read);
    g->ring.put(32 + 16, uint64_t{0x380});
    g->ring.put(16, uint32_t{7});
    CHECK(!g->read().read);
    g->scene.put(288, uint64_t{0});
    CHECK_EQ(g->read().count, 0u);
}

// A graph can shade several views, each with boxes of its own.
NXTEST(other_views) {
    auto g = std::make_unique<Game>();
    g->box(0, 2);
    Object holder, ring, block;
    g->graph.put(56, addr(g->passes.data() + 2));
    g->second.put(0, kMain + 0x200bac8);
    g->second.put(84, uint8_t{1});
    g->second.put(192, g->other);
    g->second.put(248, holder);
    holder.put(0, kMain + 0x2008808);
    holder.put(40, ring);
    ring.put(24, block);
    ring.put(32, uint64_t{0x380});
    CHECK_EQ(g->read().count, 1u);                        // the second pass shades another view
    std::swap(g->passes[0], g->passes[1]);
    CHECK_EQ(g->read().count, 1u);
    g->second.put(192, g->seen);                          // this view has two lists
    CHECK(!g->read().read);
    holder.put(40, g->ring);                              // both are the same one
    CHECK_EQ(g->read().count, 1u);
    g->second.put(192, g->other);
    g->pass.put(88, g->other);                            // no pass shades this view
    CHECK(!g->read().read);
    CHECK_EQ(g->read().count, 0u);
}
