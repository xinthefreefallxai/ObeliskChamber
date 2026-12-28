// SPDX-License-Identifier: GPL-3.0-or-later
// Which see-through parts of people the draw lists put into the depth first, from lists made up here. No graphics device is needed.
#include <windows.h>

#include <memory>

#include "ObeliskChamber_own_streams.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_own_characters_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
enum Layer : uint32_t { kMapMask, kMask, kSolid, kCloth, kFirst };
constexpr uint32_t kSeeThrough = 4;          // in a row's flags

struct Row {
    Layer layer;
    uint32_t flags;
    int32_t part, alternate = 0;
    float depth = 0;
    int who = 0;                             // the person whose part it is
};

// A page of the program that the reader looks into, for as long as a test runs.
struct Page {
    uint8_t* at;
    explicit Page(Addr where) : at(static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(where & ~Addr{65535}), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {}
    ~Page() { if (at) VirtualFree(at, 0, MEM_RELEASE); }
};

struct Lists {
    alignas(16) std::array<uint8_t, 32768> bytes = {};
    size_t used = 0;
    std::vector<Addr> nodes;
    Addr models[2] = {}, scene = 0;
    own::Characters out;

    template <class T> Addr put(Addr at, uint32_t offset, const T& v) {
        std::memcpy(reinterpret_cast<void*>(at + offset), &v, sizeof v);
        return at;
    }
    Addr room(size_t n) { return reinterpret_cast<Addr>(bytes.data()) + std::exchange(used, used + (n + 15) / 16 * 16); }
    Addr buffer(Addr of, uint64_t size) { return put(room(sizeof(nvn::be::BufferData)), 0, nvn::be::BufferData{of, size, 0, nvn::be::BufferData::kMagic}); }
    Addr layers(Addr task, uint32_t offset, const std::vector<uint32_t>& ids) {
        const Addr first = room(4 * ids.size() + 4);
        for (size_t i = 0; i < ids.size(); ++i) put(first, static_cast<uint32_t>(4 * i), ids[i]);
        return put(task, offset, std::array<Addr, 2>{first, first + 4 * ids.size()});
    }

    // One rigid shape with three parts of one triangle each. Its material is not there.
    Lists() {
        const Addr indices = room(64), numbers = room(256), parts = room(3 * 56), asset = room(96), data = room(48), shape = room(112), renderer = room(80);
        for (uint32_t i = 0; i < 3; ++i) {
            put(parts, 56 * i, put(room(8), 0, std::array<uint32_t, 2>{0, 3}));
            put(parts, 56 * i + 16, put(room(16), 8, buffer(indices, 64)));
            put(parts, 56 * i + 40, uint32_t{1});          // two bytes an index
            put(parts, 56 * i + 48, static_cast<int32_t>(i));
            put(parts, 56 * i + 52, uint16_t{1});
        }
        put(asset, 24, parts);
        put(asset, 91, uint8_t{3});
        put(data, 0, asset);
        put(data, 8, uint8_t{1});
        put(data, 32, put(room(72), 8, buffer(numbers, 256)));
        put(shape, 8, data);
        put(shape, 72, put(room(4), 0, uint32_t{NVN_FORMAT_RGB32F}));
        put(shape, 80, put(room(8), 0, std::array<uint32_t, 2>{12, 0}));
        put(shape, 88, uint16_t{0x101});
        const Addr stream = put(room(16), 0, std::array<uint64_t, 2>{room(36), 36});
        put(renderer, 0, shape);
        put(renderer, 56, std::array<Addr, 2>{stream, stream + 16});
        for (Addr& model : models) model = put(room(592), 576, put(room(8), 0, renderer));
        scene = room(16);
    }
    // One camera's passes: what is solid, and what one can see through with its two lists of layers. Returns the second pass's lists.
    Addr view(const std::vector<Row>& rows) {
        const Addr list = room(80), extra = room(8 * rows.size()), owner = room(128), solid = room(48), clear = room(48);
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& r = rows[i];
            const Addr callback = put(put(room(32), 0, kMain + 0x1ffdda8), 8, models[r.who]), row = put(put(room(80), 32, callback), 52, r.depth);
            put(callback, 24, std::array<int32_t, 2>{r.part, r.alternate});
            put(row, 60, std::array<uint32_t, 2>{r.layer, r.flags});
            put(extra, static_cast<uint32_t>(8 * i), row);
        }
        put(list, 24, std::array<Addr, 2>{extra, extra + 8 * rows.size()});
        put(owner, 24, list);
        put(owner, 64, layers(solid, 8, {kSolid}));
        put(owner, 72, layers(layers(clear, 8, {kCloth}), 32, {kFirst}));
        for (const auto& [table, type] : {std::pair{0x2006420, 0x2006390}, std::pair{0x2006588, 0x20064f8}}) {
            const Addr node = put(put(put(room(296), 0, kMain + table), 84, uint8_t{1}), 88, scene), closure = node + 256;
            put(put(closure, 0, kMain + type), 8, owner);
            put(node, 288, closure);
            nodes.push_back(node);
        }
        return clear;
    }
    const own::Characters& read() {
        const Addr depth = put(room(240), 0, kMain + 0x2007fa0), inputs = put(depth + 88, 0, scene);
        nodes.push_back(depth);
        const Addr all = room(8 * nodes.size()), graph = room(64), task = room(160) + 32;
        std::memcpy(reinterpret_cast<void*>(all), nodes.data(), 8 * nodes.size());
        put(graph, 48, std::array<Addr, 2>{all, all + 8 * nodes.size()});
        put(task - 32, 0, graph);
        own_character_list(task, inputs, out);
        return out;
    }
    // What the parts that were read are, in their order: the part, then b for see-through, f for one that goes into the depth first.
    std::string parts() const {
        std::string s;
        for (const auto& m : out.meshes) s += std::to_string(m.skin.geometry.base_vertex) + (m.blended ? "b" : "") + (m.depth_first ? "f" : "") + ' ';
        return s;
    }
};
// The program's list of kinds of triangles.
struct Triangles : Page {
    Triangles() : Page(kMain + 0x1b6c59c) {
        const uint32_t kind = NVN_DRAW_PRIMITIVE_TRIANGLES;
        if (at) std::memcpy(reinterpret_cast<void*>(kMain + 0x1b6c59c), &kind, sizeof kind);
    }
};
}  // namespace

NXTEST(a_second_row_puts_a_part_into_the_depth) {
    const Triangles modes;
    REQUIRE(modes.at);
    const auto seen = [](const std::vector<Row>& rows) {
        const auto lists = std::make_unique<Lists>();
        lists->view(rows);
        CHECK_EQ(lists->read().invalid, 0u);
        CHECK_EQ(lists->out.unsupported, 0u);
        return lists->parts();
    };
    CHECK_EQ(seen({{kSolid, 0, 0}, {kCloth, kSeeThrough, 1}}), "0 1b ");
    // The row for the depth comes after the other, before it, or without one.
    CHECK_EQ(seen({{kCloth, kSeeThrough, 1}, {kFirst, kSeeThrough, 1}, {kCloth, kSeeThrough, 2}}), "1bf 2b ");
    CHECK_EQ(seen({{kFirst, kSeeThrough, 2}, {kCloth, kSeeThrough, 1}, {kCloth, kSeeThrough, 2}}), "1b 2bf ");
    CHECK_EQ(seen({{kFirst, kSeeThrough, 1}, {kSolid, 0, 0}}), "0 ");
    // The part is a number of its own or the one that stands in for it.
    CHECK_EQ(seen({{kFirst, kSeeThrough, -1, 2}, {kCloth, kSeeThrough, 1, 2}, {kCloth, kSeeThrough, 2, 1}}), "1b 2bf ");
    CHECK_EQ(seen({{kFirst, kSeeThrough, 1, 2}, {kCloth, kSeeThrough, -1, 1}, {kCloth, kSeeThrough, -1, 2}}), "1bf 2b ");
    // A part with two rows of colour.
    CHECK_EQ(seen({{kCloth, kSeeThrough, 1}, {kFirst, kSeeThrough, 1}, {kCloth, kSeeThrough, 1}}), "1bf 1bf ");
    // Of two people with the same parts, only the one with the row.
    CHECK_EQ(seen({{kFirst, kSeeThrough, 1}, {kCloth, kSeeThrough, 1}, {kCloth, kSeeThrough, 1, 0, 0, 1}}), "1bf 1b ");
    // What is solid is never one of them, also in that layer.
    CHECK_EQ(seen({{kSolid, 0, 1}, {kFirst, 0, 1}, {kFirst, kSeeThrough, 1}}), "1 ");
}

// How far they are is in their row, and layers of cloth are drawn by it.
NXTEST(cloth_knows_how_far_it_is) {
    const Triangles modes;
    REQUIRE(modes.at);
    const auto lists = std::make_unique<Lists>();
    lists->view({{kSolid, 0, 0, 0, 0.9f}, {kCloth, kSeeThrough, 1, 0, 0.25f}, {kFirst, kSeeThrough, 2, 0, 0.5f}, {kCloth, kSeeThrough, 2, 0, 0.75f}});
    CHECK_EQ(lists->read().invalid, 0u);
    CHECK_EQ(lists->parts(), "0 1b 2bf ");
    REQUIRE(lists->out.meshes.size() == 3);
    CHECK_EQ(lists->out.meshes[1].depth, 0.25f);
    CHECK_EQ(lists->out.meshes[2].depth, 0.75f);
}

NXTEST(each_view_has_its_own) {
    const Triangles modes;
    REQUIRE(modes.at);
    const auto lists = std::make_unique<Lists>();
    lists->view({{kFirst, kSeeThrough, 1}, {kCloth, kSeeThrough, 1}});
    lists->view({{kCloth, kSeeThrough, 1}, {kFirst, kSeeThrough, 2}, {kCloth, kSeeThrough, 2}});
    CHECK_EQ(lists->read().invalid, 0u);
    CHECK_EQ(lists->parts(), "1bf 1b 2bf ");
}

// The list of the layers for the depth is damaged: the parts stay, as most of them are.
NXTEST(a_damaged_list_of_layers) {
    const Triangles modes;
    REQUIRE(modes.at);
    for (const int damage : {0, 1, 2, 3}) {
        const auto lists = std::make_unique<Lists>();
        const Addr clear = lists->view({{kFirst, kSeeThrough, 1}, {kCloth, kSeeThrough, 1}});
        if (damage == 0) lists->put(clear, 32, std::array<Addr, 2>{});                          // none is not damage
        if (damage == 1) lists->put(clear, 40, Addr{16});                                       // it ends before it begins
        if (damage == 2) lists->layers(clear, 32, std::vector<uint32_t>(257, kCloth));          // longer than there are layers
        if (damage == 3) lists->layers(clear, 32, {256});                                       // no such layer
        CHECK_EQ(lists->read().invalid, damage ? 1u : 0u);
        CHECK_EQ(lists->parts(), "1b ");
    }
}

// See-through cloth is part of a silhouette, but not on the world map.
NXTEST(silhouettes_of_cloth_but_not_on_the_map) {
    const Triangles modes;
    const Page first_name(kMain + 0x1b27089), second_name(kMain + 0x1b328eb), registry(kMain + 0x223e138);
    REQUIRE(modes.at && first_name.at && second_name.at && registry.at);
    std::memset(reinterpret_cast<void*>(kMain + 0x1b27089), 'm', 20);
    std::memset(reinterpret_cast<void*>(kMain + 0x1b328eb), 's', 9);
    for (const bool map : {false, true}) {
        const auto lists = std::make_unique<Lists>();
        const Addr names = lists->room(48);  // in the order of Layer
        lists->put(names, 0, uint8_t{40});
        lists->put(names, 24, uint8_t{18});
        std::memset(reinterpret_cast<void*>(names + 1), 'm', 20);
        std::memset(reinterpret_cast<void*>(names + 25), 's', 9);
        lists->put(kMain + 0x223e138, 0, std::array<Addr, 2>{names, names + 48});
        lists->out.figures.strength = 1;
        lists->out.figures.mode = map ? 2 : 0;
        const Layer mine = map ? kMapMask : kMask, other = map ? kMask : kMapMask;
        lists->view({{kCloth, kSeeThrough, 1}, {mine, kSeeThrough, 1}, {mine, 0, 2}, {other, kSeeThrough, 1}, {other, 0, 2}});
        CHECK_EQ(lists->read().invalid, 0u);
        // The rows for a silhouette: that of the cloth only in a battle, one of something solid always.
        CHECK_EQ(lists->out.objects, map ? 2u : 3u);
        CHECK_EQ(lists->out.mask_rows, map ? 1u : 0u);   // without a colour of its side only the map draws one
        REQUIRE(lists->out.meshes.size() == (map ? 2u : 1u));
        CHECK_EQ(lists->out.meshes[0].figure, 0);
        if (map) CHECK_EQ(lists->out.meshes[1].figure, 64);
    }
}

// The asset's box of a mesh that bends is in the space of a joint: a head's lies round the ground. Shadows and outlines are cut to where the bones take the
// box of the mesh, so it must hold the vertices, which lie in the model's space.
NXTEST(the_box_of_a_mesh_that_bends) {
    struct Vertex { float at[3]; uint8_t joints[4]; };
    const Triangles modes;
    REQUIRE(modes.at);
    const auto lists = std::make_unique<Lists>();
    auto& l = *lists;
    const Addr renderer = *reinterpret_cast<const Addr*>(*reinterpret_cast<const Addr*>(l.models[0] + 576));
    const Addr shape = *reinterpret_cast<const Addr*>(renderer), data = *reinterpret_cast<const Addr*>(shape + 8), asset = *reinterpret_cast<const Addr*>(data);
    Vertex head[] = {{{-0.1f, 1.6f, -0.12f}, {0}}, {{0.1f, 1.7f, 0}, {1}}, {{0, 1.85f, 0.12f}, {1}}, {{0.05f, 1.75f, 0.02f}, {0}}, {{0, 1.7f, 0}, {1}}};
    own::Bone bones[2] = {{{{1, 0, 0, 40}, {0, 1, 0, 0}, {0, 0, 1, -7}}}, {{{0, -1, 0, 41.5f}, {1, 0, 0, 0.2f}, {0, 0, 1, -7}}}};   // the second lies down
    l.put(asset, 56, l.put(l.room(24), 0, own::Bounds{{0, 0.045f, 0}, {0.1f, 0.125f, 0.12f}}));
    const Addr own_block = l.put(l.room(64), 48, uint32_t{1});     // how many joints a vertex has
    l.put(data, 32, l.put(l.room(72), 8, l.buffer(own_block, 256)));
    std::array<uint32_t, 5> places = {};
    places[0] = NVN_FORMAT_RGB32F;
    places[4] = NVN_FORMAT_RGBA8UI | 12u << 14;
    l.put(shape, 72, l.put(l.room(sizeof places), 0, places));
    l.put(shape, 80, l.put(l.room(8), 0, std::array<uint32_t, 2>{sizeof(Vertex), 0}));
    l.put(shape, 88, uint16_t{0x501});
    const Addr stream = l.put(l.room(16), 0, std::array<uint64_t, 2>{reinterpret_cast<Addr>(head), sizeof head});
    l.put(renderer, 56, std::array<Addr, 2>{stream, stream + 16});
    const Addr storage = l.put(l.room(80), 8, uint16_t{1});
    l.put(storage, 64, std::array<Addr, 2>{l.put(l.room(72), 8, l.buffer(reinterpret_cast<Addr>(bones), sizeof bones)), sizeof bones});
    l.put(renderer, 32, storage);
    const Addr model = l.put(l.room(608), 576, *reinterpret_cast<const Addr*>(l.models[0] + 576));
    const auto read = [&] {
        own::Characters out;
        Reader r;
        CHECK(own_bending_mesh(r, {model, renderer, 0, 0}, 0, out));
        CHECK(out.meshes.size() == 1 && out.bones.size() == 2);
        return out;
    };
    const auto inside = [&](const own::Characters& out) {          // every vertex at its joint, within what the bones make of the box
        if (out.meshes.size() != 1 || out.bones.size() != 2) return false;
        const own::Bounds& b = out.meshes[0].bounds;
        if (!(b.extent[0] >= 0)) return false;
        for (int axis = 0; axis < 3; ++axis) {
            float low = INFINITY, high = -INFINITY;
            const auto put = [&](const own::Bone& bone, const float* at, const float* extent) {
                const float* row = bone.row[axis];
                const float middle = row[0] * at[0] + row[1] * at[1] + row[2] * at[2] + row[3];
                const float reach = extent ? std::abs(row[0]) * extent[0] + std::abs(row[1]) * extent[1] + std::abs(row[2]) * extent[2] : 0;
                return std::pair{middle - reach, middle + reach};
            };
            for (const own::Bone& bone : out.bones) {
                const auto [from, to] = put(bone, b.center, b.extent);
                low = std::min(low, from);
                high = std::max(high, to);
            }
            for (const Vertex& v : head) {
                const float at = put(out.bones[v.joints[0]], v.at, nullptr).first;
                if (at < low - 1e-4f || at > high + 1e-4f) return false;
            }
        }
        return true;
    };
    own_characters_begin(true);
    const auto first = read();
    CHECK(inside(first));
    CHECK(first.meshes[0].bounds.extent[1] < 0.13f);               // and no larger than they are
    // The vertices are read once. Another mesh in the same memory counts from the next view on.
    head[3].at[1] = 2.5f;
    own_characters_begin(false);
    CHECK(!inside(read()));
    own_characters_begin(true);
    CHECK(inside(read()));
    // A body that only throws a shadow: its vertices have a place, joints and weights and nothing else. The game's vertex shader for it takes the joints
    // at location 2 and the weights at 3, where others have the tangent and the uv.
    struct Bare { float at[3]; uint16_t weights[2]; uint8_t joints[4]; };
    Bare bare[5];
    for (size_t i = 0; i < std::size(bare); ++i) bare[i] = {{head[i].at[0], head[i].at[1], head[i].at[2]}, {65535, 0}, {head[i].joints[0], 0}};
    std::array<uint32_t, 4> few = {NVN_FORMAT_RGB32F, 0, NVN_FORMAT_RG8UI | 16u << 14, NVN_FORMAT_RG16 | 12u << 14};
    l.put(shape, 72, l.put(l.room(sizeof few), 0, few));
    l.put(shape, 80, l.put(l.room(8), 0, std::array<uint32_t, 2>{sizeof(Bare), 0}));
    l.put(shape, 88, uint16_t{0x401});
    const Addr bare_stream = l.put(l.room(16), 0, std::array<uint64_t, 2>{reinterpret_cast<Addr>(bare), sizeof bare});
    l.put(renderer, 56, std::array<Addr, 2>{bare_stream, bare_stream + 16});
    const auto forget = [] {                                       // the shapes that the sun's lists had
        own::Characters none;
        own_character_sun(0, 0, 0, none);
    };
    for (const uint32_t influences : {1u, 2u}) {
        l.put(own_block, 48, influences);
        forget();
        own::Characters out;
        out.sun_lists = true;
        Reader r;
        own_characters_begin(true);
        CHECK(own_bending_shadow(r, {model, renderer, 0, 0}, 0, 1, 14, out));
        REQUIRE(out.meshes.size() == 1);
        const auto& m = out.meshes[0];
        CHECK(m.sun_maps == 2 && m.scenery && m.pose.influences == influences);
        CHECK(m.skin.joints.address == reinterpret_cast<Addr>(bare) + offsetof(Bare, joints));
        CHECK((m.skin.weights.address != 0) == (influences == 2));
        CHECK(influences == 1 || m.skin.weights.address == reinterpret_cast<Addr>(bare) + offsetof(Bare, weights));
        CHECK(!m.skin.geometry.normal.address && !m.skin.geometry.tangent.address && !m.skin.geometry.uv.address && !m.skin.geometry.uv2.address);
        CHECK(inside(out));
    }
    forget();
    l.put(own_block, 48, uint32_t{1});
    l.put(shape, 80, l.put(l.room(8), 0, std::array<uint32_t, 2>{sizeof(Vertex), 0}));
    l.put(shape, 88, uint16_t{0x501});
    l.put(renderer, 56, std::array<Addr, 2>{stream, stream + 16});
    // Vertices of a kind that is not known: no box, and all that asks for one takes everything.
    places[0] = NVN_FORMAT_RGBA8;
    l.put(shape, 72, l.put(l.room(sizeof places), 0, places));
    const auto unknown = read();
    CHECK(unknown.meshes.size() == 1 && unknown.meshes[0].bounds.extent[0] < 0);
}

NXTEST(boxes_of_vertices) {
    const auto box = [](const auto& list, uint32_t format, size_t bytes = 0) {
        return box_of({reinterpret_cast<Addr>(&list[0]), bytes ? bytes : sizeof list, sizeof list[0], format});
    };
    const float whole[][4] = {{1, -2, 3, 900}, {-1, 4, 3.5f, 900}, {0, 0, 9, 900}};
    const own::Bounds first = box(whole, VK_FORMAT_R32G32B32_SFLOAT, 2 * sizeof whole[0]);
    CHECK(first == (own::Bounds{{0, 1, 3.25f}, {1, 3, 0.25f}}));
    CHECK(box(whole, VK_FORMAT_R32G32B32A32_SFLOAT, 2 * sizeof whole[0] + 12) == (own::Bounds{{0, 1, 6}, {1, 3, 3}}));   // the last vertex ends before its stride does
    const uint16_t half[][4] = {{0x3c00, 0xc000, 0x0001, 0x7c00}, {0xbc00, 0x4400, 0x8001, 0x7c00}};   // 1 -2 and the smallest; -1 4 and the same below 0
    CHECK(box(half, VK_FORMAT_R16G16B16A16_SFLOAT) == (own::Bounds{{0, 1, 0}, {1, 3, std::ldexp(1.0f, -24)}}));
    CHECK(box(half, VK_FORMAT_R16G16B16A16_SNORM).extent[0] < 0);
    const uint16_t endless[][4] = {{0x7c00, 0, 0, 0}};
    CHECK(box(endless, VK_FORMAT_R16G16B16A16_SFLOAT).extent[0] < 0);
    CHECK(box_of({}).extent[0] < 0);
}

// What could not be read is asked for again. An answer is not.
NXTEST(only_answers_are_kept) {
    Kept<int, int> kept;
    int asked = 0;
    const auto use = [&](std::optional<int> answer) { return kept.of(1, [&] { ++asked; return answer; }); };
    CHECK_EQ(use({}), 0);
    CHECK_EQ(use(5), 5);
    CHECK_EQ(use({}), 5);
    CHECK_EQ(asked, 2);
    kept.begin(true);
    CHECK_EQ(use(6), 6);
}
