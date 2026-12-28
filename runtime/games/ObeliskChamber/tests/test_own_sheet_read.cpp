// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of the light behind swung weapons ([gfx] own_renderer, ObeliskChamber_own_sheet.cpp) on a made-up model: where its lines are, how bright it
// is, and that what is not like it is left alone.
#include <volk.h>

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_sheet_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::Addr;

namespace {
template<size_t kBytes> struct Object {
    alignas(16) std::array<uint8_t, kBytes> bytes = {};
    template<class T> void put(size_t offset, T v) { std::memcpy(bytes.data() + offset, &v, sizeof v); }
    void put(size_t offset, const void* p) { put(offset, reinterpret_cast<Addr>(p)); }
    Addr at() const { return reinterpret_cast<Addr>(bytes.data()); }
};
struct Vertex {
    float place[3];
    uint16_t weights[4];
    uint16_t uv[2];
    uint8_t joints[4];
};
static_assert(sizeof(Vertex) == 28);

constexpr uint32_t kLines = 5, kAcross = 9, kTimes = 2;
constexpr uint16_t kRoot = 65000, kTip = 300;

// 5 lines of 9 points, twice. Line k has the bones k, at its root, and 5 + k, at its tip.
struct Game {
    Object<64> node, texture;
    Object<64> number_nodes[2];
    Object<320> definition;
    Object<128> resource;
    Object<424> material;
    std::array<float, 5> numbers = {1, 0.5f, 0.25f, 0.75f, 3};   // the colour with its alpha, then how bright it is
    Object<16> textures, samplers;
    Object<96> shape;
    Object<64> data;
    Object<128> renderer;
    Object<16> streams, stream_states;
    Object<128> storage;
    Object<216> rings, transforms;
    Object<608> model;
    Object<48> bone_buffer, transform_buffer;
    std::array<uint32_t, 9> words = {};
    std::array<std::array<float, 12>, 2 * kLines> bones;
    alignas(16) std::array<uint8_t, 256> transform = {};
    std::vector<Vertex> vertices;

    Game() {
        definition.put(184, number_nodes[0].bytes.data());
        definition.put(192, uint64_t{2});
        number_nodes[0].put(0, number_nodes[1].bytes.data());
        number_nodes[0].put(8, uint64_t{0x58a078ccb3dc3456});
        number_nodes[0].put(44, int32_t{0});
        number_nodes[1].put(8, uint64_t{0x5210dbf4b73ac931});
        number_nodes[1].put(44, int32_t{4});
        definition.put(280, node.bytes.data());
        definition.put(288, uint64_t{1});
        node.put(16, uint32_t{0xee205ba5});
        texture.put(0, nvn::be::GuestHeader{reinterpret_cast<nvn::be::Obj*>(uint64_t{0x1000}), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)});
        textures.put(0, texture.bytes.data());
        textures.put(8, uint32_t{300});
        samplers.put(0, uint32_t{20});
        material.put(8, definition.bytes.data());
        material.put(16, resource.bytes.data());
        material.put(24, numbers.data());
        material.put(32, numbers.data() + numbers.size());
        material.put(80, textures.bytes.data());
        material.put(88, textures.bytes.data() + 16);
        material.put(104, samplers.bytes.data());
        material.put(112, samplers.bytes.data() + 8);
        // A made-up name with the hash of the game's.
        constexpr uint8_t kLook[] = {0x59, 0x7c, 0x5a, 0x02, 0x01, 0x09, 0x08, 0x05, 0x0f, 0x07, 0x00, 0xf8, 0x00, 0x07, 0x01, 0x00, 0x03, 0xfc, 0xff, 0x01, 0x3e};
        material.bytes[352] = 2 * sizeof kLook;
        std::memcpy(material.bytes.data() + 353, kLook, sizeof kLook);
        material.put(400, uint32_t{2});

        for (uint32_t time = 0; time < kTimes; ++time)
            for (uint32_t line = 0; line < kLines; ++line)
                for (uint32_t k = 0; k < kAcross; ++k) {
                    Vertex v = {{0.5f, 0, 0}, {}, {static_cast<uint16_t>(1000 + 2000 * line), static_cast<uint16_t>(kRoot + (int{kTip} - kRoot) * static_cast<int>(k) / 8)}, {}};
                    const uint8_t root = static_cast<uint8_t>(line), tip = static_cast<uint8_t>(kLines + line);
                    v.weights[0] = static_cast<uint16_t>(k == 0 || k == 8 ? 0xffff : 0xffff - 8191 * k);
                    v.weights[1] = static_cast<uint16_t>(0xffff - v.weights[0]);
                    v.joints[0] = k == 8 ? tip : root;
                    v.joints[1] = k == 8 ? root : tip;
                    vertices.push_back(v);
                }
        for (uint32_t b = 0; b < bones.size(); ++b) {
            const float line = static_cast<float>(b % kLines), up = b < kLines ? 1.0f : 3.0f;
            bones[b] = {1, 0, 0, line, 0, 1, 0, up, 0, 0, 1, -7};
        }
        const auto word = [](uint32_t format, uint32_t offset) { return format | offset << 14; };
        words[0] = word(NVN_FORMAT_RGB32F, 0);
        words[3] = word(NVN_FORMAT_RG16, 20);
        words[6] = word(NVN_FORMAT_RGBA8UI, 24);
        words[8] = word(NVN_FORMAT_RGBA16, 12);
        shape.put(8, data.bytes.data());
        shape.put(72, words.data());
        shape.put(80, stream_states.bytes.data());
        shape.put(88, uint16_t{9 << 8 | 1});
        shape.put(96, uint32_t{1});
        stream_states.put(0, uint32_t{sizeof(Vertex)});
        streams.put(0, vertices.data());
        streams.put(8, uint64_t{vertices.size() * sizeof(Vertex)});
        renderer.put(0, shape.bytes.data());
        renderer.put(16, material.bytes.data());
        renderer.put(32, storage.bytes.data());
        renderer.put(56, streams.bytes.data());
        renderer.put(64, streams.bytes.data() + 16);
        const auto buffer = [](Object<48>& b, const void* at, uint64_t bytes) { b.put(0, nvn::be::BufferData{reinterpret_cast<uint64_t>(at), bytes, 0, nvn::be::BufferData::kMagic}); };
        buffer(transform_buffer, transform.data(), transform.size());
        buffer(bone_buffer, bones.data(), sizeof bones);
        const uint32_t influences = 4;
        std::memcpy(transform.data() + 48, &influences, sizeof influences);
        data.put(32, transforms.bytes.data());
        transforms.put(72 + 8, transform_buffer.bytes.data());
        storage.put(8, uint16_t{1});
        storage.put(64, rings.bytes.data());
        storage.put(72, uint64_t{sizeof bones});
        rings.put(2 * 72 + 8, bone_buffer.bytes.data());
        model.put(600, uint32_t{2});
    }
    std::shared_ptr<own::LightSheet> read() const {
        own_read::own_materials_begin();
        own_read::Reader r;
        auto s = std::make_shared<own::LightSheet>();
        return own_read::own_light_sheet(r, {model.at(), renderer.at()}, *s) && r.ok ? s : nullptr;
    }
};
}  // namespace

NXTEST(lines_and_colour) {
    auto g = std::make_unique<Game>();
    auto s = g->read();
    REQUIRE(s && s->lines.size() == kLines);
    CHECK_EQ(s->times, 2u);
    CHECK(s->across[0] == kRoot / 65535.0f && s->across[1] == kTip / 65535.0f);
    for (uint32_t i = 0; i < kLines; ++i) {
        const own::LightSheet::Line& l = s->lines[i];
        const float x = static_cast<float>(i) + 0.5f;
        CHECK(l.root[0] == x && l.root[1] == 1 && l.root[2] == -7 && l.tip[0] == x && l.tip[1] == 3 && l.tip[2] == -7);
        CHECK(l.along == static_cast<float>(1000 + 2000 * i) / 65535.0f);
    }
    CHECK(s->color[0] == 8 && s->color[1] == 4 && s->color[2] == 2 && s->color[3] == 0.75f);
    CHECK_EQ(s->picture, nvn::be::make_texture_handle(300, 20) | uint64_t{own::texture_tag(0x1000)} << 32);
    // The game moves it and lets it fade.
    g->bones[0][3] = 10;
    g->numbers[3] = 0.5f;
    g->numbers[4] = 1;
    s = g->read();
    REQUIRE(s != nullptr);
    CHECK(s->lines[0].root[0] == 10.5f && s->lines[0].tip[0] == 0.5f && s->color[0] == 2 && s->color[3] == 0.5f);
}

// The game's own model has one end like that: a trace of the bone beside it, which comes first.
NXTEST(an_end_with_a_trace_of_another_bone) {
    const auto g = std::make_unique<Game>();
    const auto clean = g->read();
    Vertex& end = g->vertices[8];                          // the first line's tip
    REQUIRE(clean && end.weights[0] == 0xffff);
    end.joints[1] = end.joints[0];
    end.joints[0] = 1;
    end.weights[0] = 13;
    end.weights[1] = 65522;
    const auto s = g->read();
    REQUIRE(s != nullptr);
    CHECK_EQ(s->lines.size(), clean->lines.size());
    CHECK(s->lines[0].tip[0] == clean->lines[0].tip[0] && s->lines[0].tip[1] == clean->lines[0].tip[1] && s->lines[0].tip[2] == clean->lines[0].tip[2]);
}

NXTEST(what_is_not_one) {
    const auto left = [](const auto& change) {
        auto g = std::make_unique<Game>();
        change(*g);
        return g->read() == nullptr;
    };
    CHECK(!left([](Game&) {}));
    CHECK(left([](Game& g) { g.material.bytes[353] ^= 1; }));                       // another look
    CHECK(left([](Game& g) { g.material.put(400, uint32_t{1}); }));                 // it covers what is behind it
    CHECK(left([](Game& g) { g.numbers[4] = std::numeric_limits<float>::quiet_NaN(); }));
    CHECK(left([](Game& g) { g.numbers[4] = 100; }));
    CHECK(left([](Game& g) { g.words[8] = 0; }));                                   // it has no weights
    CHECK(left([](Game& g) { g.vertices[0].joints[0] = 10; }));                     // a bone that is not there
    CHECK(left([](Game& g) { g.vertices[0].uv[1] = 5; }));                          // an end that is somewhere else
    CHECK(left([](Game& g) { g.vertices[0].uv[0] = 5; }));
    CHECK(left([](Game& g) { g.vertices[0].weights[0] = 5; }));
    CHECK(left([](Game& g) { g.bones[3][7] = std::numeric_limits<float>::infinity(); }));
    CHECK(left([](Game& g) { g.model.put(600, uint32_t{3}); }));
    CHECK(left([](Game& g) { g.storage.put(72, uint64_t{47}); }));
    CHECK(left([](Game& g) { g.storage.put(72, uint64_t{48 * 20}); }));             // more than the buffer holds
    CHECK(left([](Game& g) { g.streams.put(8, uint64_t{20}); }));
}
