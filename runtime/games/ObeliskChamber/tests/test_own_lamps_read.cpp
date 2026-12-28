// SPDX-License-Identifier: GPL-3.0-or-later
// Which lamps throw shadows: only the pass of this view counts, and a spot's place is its light's, not that of the ball around its cone.
#include "ObeliskChamber_own_bone_boxes.h"
#include "ObeliskChamber_own_lamps.h"
#include "own/own_lamp_sides.h"
#include "test_framework.h"

#include <random>
#include <utility>
NXTEST_GROUP(gfx_own_lamps_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
Addr address(const void* p) { return reinterpret_cast<Addr>(p); }
struct Block {
    alignas(8) uint8_t bytes[1280] = {};
    template<class T> void set(unsigned offset, const T& value) { std::memcpy(bytes + offset, &value, sizeof value); }
    void link(unsigned offset, const void* to) { set(offset, address(to)); }
};
// The parts of the game's memory that lead from a list's task to the lamps.
struct Game {
    Block owner, graph, node, other, held, other_held, buffers, argument, view, holder, settings, camera, points[2], spots[8], row[10], list;
    Addr nodes[2] = {}, point_rows[8] = {}, spot_rows[8] = {};
    Addr lists[2][16] = {};

    Addr task() { return address(&owner) + kTaskGraph; }
    void pass(Block& n, Block& h, const void* seen) {
        n.set(0, kMain + 0x200c068);
        n.set(84, uint8_t{1});
        n.set(144, kMain + 0x200bfd8);
        n.link(152, &h);
        n.link(176, n.bytes + 144);
        h.link(0x28, seen);
        h.link(0x48, lists[0]);
        h.link(0x58, lists[1]);
        h.link(0x68, &buffers);
        h.set(0x90, 17u);
        h.set(0x94, 18u);
    }
    void lamp(Block& row_, Block& light, float x, float reach) {
        row_.link(8, &light);
        row_.set(16, std::array<float, 4>{-x, -x, -x, 2 * reach});   // a ball around it
        light.set(16, std::array<float, 3>{x, x + 1, x + 2});
        light.set(32, reach);
    }
    Game() {
        owner.link(0, &graph);
        owner.link(kTaskGraph + 80, &argument);
        argument.link(0, &view);
        view.link(8, &holder);
        holder.link(32, &settings);
        graph.link(48, nodes);
        graph.link(56, nodes + 2);
        nodes[0] = address(&other);
        nodes[1] = address(&node);
        pass(other, other_held, &list);       // another view's, with none of its own
        other_held.link(0x68, &list);
        pass(node, held, &camera);
        buffers.link(208, point_rows);
        buffers.link(264, spot_rows);
        buffers.set(180, 2u);
        buffers.set(232, 1u);
        for (int i = 0; i < 2; ++i) {
            lamp(row[i], points[i], 10.0f * float(i + 1), 4.0f + float(i));
            point_rows[i] = address(&row[i]);
        }
        for (int i = 0; i < 8; ++i) {
            lamp(row[2 + i], spots[i], 100.0f + float(i), 7);
            spot_rows[i] = address(&row[2 + i]);
        }
        for (auto& kind : lists)
            for (int i = 0; i < 8; ++i) kind[2 * i] = address(&list) + 16 * i + (&kind == lists ? 0 : 8);
        settings.set(984, uint8_t{1});
        settings.set(1064, 1u);
        settings.set(1144, 2.5f);
    }
};
}  // namespace

NXTEST(lamps_of_this_view) {
    auto g = std::make_unique<Game>();
    LampLists out;
    REQUIRE(read_lamp_lists(g->task(), address(&g->camera), out));
    REQUIRE(out.count == 3);
    CHECK(out.lamps[0].lamp == (own::LampShadow{{10, 11, 12}, 4, false}));
    CHECK(out.lamps[1].lamp == (own::LampShadow{{20, 21, 22}, 5, false}));
    CHECK(out.lamps[2].lamp == (own::LampShadow{{100, 101, 102}, 7, true}));
    CHECK_EQ(out.lamps[1].list, address(&g->list) + 16);
    CHECK_EQ(out.lamps[2].list, address(&g->list) + 8);
    CHECK_EQ(out.lamps[0].layer, 18u);
    CHECK_EQ(out.lamps[2].layer, 17u);

    g->node.set(84, uint8_t{0});              // the pass is off
    CHECK(read_lamp_lists(g->task(), address(&g->camera), out) && out.count == 0);
    g->node.set(84, uint8_t{1});
    CHECK(read_lamp_lists(g->task(), address(&g->settings), out) && out.count == 0);      // a view without it
    g->buffers.set(180, 0u);
    g->buffers.set(232, 0u);
    CHECK(read_lamp_lists(g->task(), address(&g->camera), out) && out.count == 0);
}

NXTEST(lamps_not_as_known) {
    LampLists out;
    const auto fails = [&](auto&& change) {
        auto g = std::make_unique<Game>();
        change(*g);
        return !read_lamp_lists(g->task(), address(&g->camera), out) && out.count == 0;
    };
    CHECK(!fails([](Game&) {}));
    CHECK(fails([](Game& g) { g.node.link(176, &g.other); }));                    // the closure of something else
    CHECK(fails([](Game& g) { g.node.set(144, kMain + 0x200bba0); }));
    CHECK(fails([](Game& g) { g.buffers.set(180, 9u); }));
    CHECK(fails([](Game& g) { g.buffers.set(232, 8u); }));                        // 2 + 8, and only eight can be
    CHECK(!fails([](Game& g) { g.buffers.set(232, 6u); }));
    CHECK_EQ(out.count, 8u);
    CHECK(fails([](Game& g) { g.graph.link(56, g.nodes); }));
}

// One lamp among good ones that has faded, reaches very far or cannot be right costs the others nothing: each of them keeps its own list.
NXTEST(one_lamp_costs_only_itself) {
    constexpr float kNone = std::numeric_limits<float>::quiet_NaN(), kEndless = std::numeric_limits<float>::infinity();
    auto g = std::make_unique<Game>();
    LampLists out;
    const auto without_first = [&](uint32_t odd) {
        if (!read_lamp_lists(g->task(), address(&g->camera), out) || out.count != 2 || out.odd != odd) return false;
        return out.lamps[0].lamp == own::LampShadow{{20, 21, 22}, 5, false} && out.lamps[0].list == address(&g->list) + 16 && out.lamps[0].layer == 18 &&
               out.lamps[1].lamp == own::LampShadow{{100, 101, 102}, 7, true} && out.lamps[1].list == address(&g->list) + 8 && out.lamps[1].layer == 17;
    };
    for (const float reach : {0.0f, 0.004f, 0.01f}) {                             // faded: there is nothing to throw a shadow in
        g->points[0].set(32, reach);
        CHECK(without_first(0));
    }
    for (const float reach : {kNone, kEndless, 1e9f}) {
        g->points[0].set(32, reach);
        CHECK(without_first(1));
    }
    for (const float reach : {0.02f, 99999.0f, 100000.0f, 1000000.0f}) {          // a scene can let a lamp reach 100 km, and it throws shadows as before
        g->points[0].set(32, reach);
        CHECK(read_lamp_lists(g->task(), address(&g->camera), out) && out.count == 3 && !out.odd);
        CHECK(out.lamps[0].lamp == (own::LampShadow{{10, 11, 12}, reach, false}));
        CHECK_EQ(out.lamps[0].list, address(&g->list));
    }
    g->points[0].set(20, kNone);
    CHECK(without_first(1));
    g->points[0].set(20, 11.0f);
    g->lists[0][0] = 0;
    CHECK(without_first(1));
    g->lists[0][0] = address(&g->list);
    g->point_rows[0] = 0;
    CHECK(without_first(1));
    g->point_rows[0] = address(&g->row[0]);
    g->spots[0].set(32, 0.0f);                                                    // the last one, and of the other kind
    CHECK(read_lamp_lists(g->task(), address(&g->camera), out) && out.count == 2 && !out.odd && !out.lamps[1].lamp.spot);
}

NXTEST(lamp_edge_settings) {
    auto g = std::make_unique<Game>();
    LampLists out;
    REQUIRE(read_lamp_lists(g->task(), address(&g->camera), out));
    CHECK(out.soft && out.quality == 1 && out.radius == 2.5f);
    g->settings.set(953, uint8_t{0});
    g->settings.set(1028, 0u);
    g->settings.set(1108, 6.0f);
    REQUIRE(read_lamp_lists(g->task(), address(&g->camera), out));
    CHECK(out.soft && out.quality == 1 && out.radius == 2.5f);                    // the view's own count only where they are meant to
    for (unsigned at : {954u, 1032u, 1112u}) g->settings.set(at, uint8_t{1});
    REQUIRE(read_lamp_lists(g->task(), address(&g->camera), out));
    CHECK(!out.soft && out.quality == 0 && out.radius == 6);
    LampLists plain;
    g->settings.set(1108, std::numeric_limits<float>::infinity());                // not a width: the lamps stay, with plain edges
    REQUIRE(read_lamp_lists(g->task(), address(&g->camera), plain));
    CHECK(plain.count == 3 && !plain.soft && plain.radius == 3);
}

// Where the bones put a shape's vertices is inside of its box, whatever the vertices' format is, and the box is much smaller than one that takes every
// bone to move all of the shape.
NXTEST(boxes_of_bones) {
    CHECK_EQ(bone_boxes::half(0x3c00), 1.0f);
    CHECK_EQ(bone_boxes::half(0xc500), -5.0f);
    CHECK_EQ(bone_boxes::half(0x7bff), 65504.0f);
    CHECK_EQ(bone_boxes::half(0x0001), std::ldexp(1.0f, -24));
    CHECK_EQ(bone_boxes::half(0x0400), std::ldexp(1.0f, -14));
    CHECK_EQ(bone_boxes::half(0x8000), 0.0f);
    CHECK(std::isnan(bone_boxes::half(0x7c00)));
    constexpr uint32_t kVertices = 600, kBones = 12, kUsed = 10;
    struct Small { std::array<uint16_t, 4> place; std::array<uint8_t, 4> joints, weights; };
    struct Large { std::array<float, 3> place; std::array<uint16_t, 4> joints; std::array<float, 4> weights; };
    static std::array<Small, kVertices> small;
    static std::array<Large, kVertices> large;
    std::mt19937 rng(2);
    std::uniform_real_distribution<float> any(-1, 1), part(0, 1);
    const auto to_half = [](float v) {                    // of multiples of 1/256 below 4
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        return v == 0 ? uint16_t{0} : static_cast<uint16_t>((bits >> 16 & 0x8000) | ((bits & 0x7fffffff) - (112u << 23)) >> 13);
    };
    for (uint32_t influences = 1; influences <= 4; ++influences) {
        for (uint32_t i = 0; i < kVertices; ++i) {
            // A chain of bones along x. The last two move nothing.
            const uint32_t bone = i % kUsed;
            const float place[3] = {std::round((0.2f * float(bone) + 0.1f * any(rng)) * 256) / 256, std::round(25 * any(rng)) / 256, std::round(25 * any(rng)) / 256};
            uint32_t left = 255;
            for (uint32_t k = 0; k < 4; ++k) {
                small[i].place[k] = k < 3 ? to_half(place[k]) : 0;
                if (k < 3) large[i].place[k] = place[k];
                const uint32_t weight = k + 1 < influences ? static_cast<uint32_t>(part(rng) * float(left)) : k < influences ? left : 0;
                left -= weight;
                const uint32_t joint = k >= influences || !weight ? kBones - 1 : std::min(bone + k, kUsed - 1);   // one that has no weight does not count
                small[i].joints[k] = static_cast<uint8_t>(joint);
                small[i].weights[k] = static_cast<uint8_t>(weight);
                large[i].joints[k] = static_cast<uint16_t>(joint);
                large[i].weights[k] = float(weight) / 255;
            }
            if (influences == 1) small[i].joints[0] = static_cast<uint8_t>(large[i].joints[0] = static_cast<uint16_t>(bone));
        }
        std::vector<own::Bone> bones(kBones);
        for (uint32_t b = 0; b < kBones; ++b) {
            const float turn = 0.3f * float(b), c = std::cos(turn), s = std::sin(turn), away = b < kUsed ? 0.0f : 100.0f;
            bones[b] = {{{c, -s, 0, 3 + 0.1f * float(b) + away}, {s, c, 0, -0.05f * float(b)}, {0, 0, 1, 0.2f}}};
        }
        for (const bool wide : {false, true}) {
            own::CharacterMesh m;
            const auto stream = [&](auto& all, const auto& member, VkFormat f) {
                const Addr at = address(&member);
                return own::Attribute{at, address(&all) + sizeof all - at, sizeof all[0], static_cast<uint32_t>(f)};
            };
            m.skin.geometry.position = wide ? stream(large, large[0].place, VK_FORMAT_R32G32B32_SFLOAT) : stream(small, small[0].place, VK_FORMAT_R16G16B16A16_SFLOAT);
            m.skin.joints = wide ? stream(large, large[0].joints, VK_FORMAT_R16G16B16A16_UINT) : stream(small, small[0].joints, VK_FORMAT_R8G8B8A8_UINT);
            m.skin.weights = wide ? stream(large, large[0].weights, VK_FORMAT_R32G32B32A32_SFLOAT) : stream(small, small[0].weights, VK_FORMAT_R8G8B8A8_UNORM);
            m.pose = {0, kBones, influences};
            m.bounds = {{0.9f, 0, 0}, {1.1f, 0.1f, 0.1f}};
            const auto plain = own::world_box(m, bones);
            Reader r;
            m.bone_boxes.list = make_bone_boxes(r, m.skin, influences, kBones);
            REQUIRE(m.bone_boxes.list != nullptr);
            CHECK_EQ(m.bone_boxes.list->size(), kUsed);
            const auto box = own::world_box(m, bones);
            REQUIRE(box.any());
            float slack[6];
            std::fill_n(slack, 6, 1e9f);
            for (const auto& v : large) {
                float p[3] = {};
                for (uint32_t k = 0; k < influences; ++k)
                    for (int a = 0; a < 3; ++a) {
                        const float* row = bones[v.joints[k]].row[a];
                        p[a] += (influences == 1 ? 1 : v.weights[k]) * (row[0] * v.place[0] + row[1] * v.place[1] + row[2] * v.place[2] + row[3]);
                    }
                for (int a = 0; a < 3; ++a) {
                    slack[a] = std::min(slack[a], p[a] - box.low[a]);
                    slack[3 + a] = std::min(slack[3 + a], box.high[a] - p[a]);
                }
            }
            for (float v : slack) CHECK(v > -1e-6f && v < 0.25f);
            CHECK(box.high[0] < 10 && plain.high[0] > 90);
        }
    }
}

// A shape's boxes are kept for as long as its vertices stay, and not more than a few new ones are worked out in a frame.
NXTEST(boxes_are_kept) {
    struct Vertex { std::array<float, 3> place; std::array<uint8_t, 4> joints; };
    static std::array<std::array<Vertex, 8>, 9> shapes;
    std::vector<own::CharacterMesh> meshes;
    for (auto& shape : shapes) {
        for (int i = 0; i < 8; ++i) shape[i] = {{float(i & 1), float(i >> 1 & 1), float(i >> 2)}, {uint8_t(i % 2), 0, 0, 0}};
        auto& m = meshes.emplace_back();
        m.skin.geometry.position = {address(&shape[0].place), sizeof shape, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        m.skin.joints = {address(&shape[0].joints), sizeof shape - offsetof(Vertex, joints), sizeof(Vertex), VK_FORMAT_R8G8B8A8_UINT};
        m.pose = {0, 2, 1};
    }
    struct Most {
        const uint32_t before = std::exchange(KnownBoneBoxes::most, 6 * 8 - 1);      // the sixth one goes over it
        ~Most() { KnownBoneBoxes::most = before; }
    } const most;
    KnownBoneBoxes known;
    known.next_frame();
    std::vector<std::shared_ptr<const std::vector<own::BoneBox>>> first;
    for (const auto& m : meshes) first.push_back(known.of(m));
    for (uint32_t i = 0; i < first.size(); ++i) CHECK_EQ(first[i] != nullptr, i < 6);
    CHECK_EQ(known.of(meshes[0]).get(), first[0].get());
    known.next_frame();
    for (const auto& m : meshes) CHECK(known.of(m) != nullptr);
    CHECK_EQ(known.of(meshes[0]).get(), first[0].get());
    // The same vertices on another skeleton have boxes of their own, and neither pushes the other out.
    known.next_frame();
    auto twin = meshes[0];
    twin.pose.count = 7;
    const auto its = known.of(twin);
    CHECK(its != nullptr && its != first[0]);
    CHECK_EQ(known.of(meshes[0]).get(), first[0].get());
    CHECK_EQ(known.of(twin).get(), its.get());
    known.next_frame();
    shapes[0][7].place[2] = 5;                                   // another shape in the same place
    const auto other = known.of(meshes[0]);
    REQUIRE(other != nullptr);
    CHECK(other != first[0]);
    CHECK((*other)[1].bounds.center[2] + (*other)[1].bounds.extent[2] >= 5);
    // What cannot be used is not known, and that is kept as well.
    shapes[1][7].joints[0] = 2;
    CHECK(known.of(meshes[1]) == nullptr);
    CHECK(known.of(meshes[1]) == nullptr);
    shapes[2][7].place[2] = std::numeric_limits<float>::quiet_NaN();
    CHECK(known.of(meshes[2]) == nullptr);
    auto strange = meshes[3];
    strange.skin.geometry.position.format = VK_FORMAT_R8G8B8A8_SNORM;
    CHECK(known.of(strange) == nullptr);
    strange = meshes[3];
    strange.skin.joints.address = 0;
    CHECK(known.of(strange) == nullptr);
    CHECK(known.of(meshes[4]) != nullptr);
}
