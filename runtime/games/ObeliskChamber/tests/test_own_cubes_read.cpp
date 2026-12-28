// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of what our own light cubes are made from ([gfx] own_light_cubes, ObeliskChamber_own_cubes.cpp) on made-up objects: the light of the hour, the
// rooms and their pictures, that the pictures are copied once, and that what is half there or nonsense gives none.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_cubes_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::Addr;
using own_read::kMain;

namespace {
struct Object {
    alignas(16) std::array<uint8_t, 1024> bytes = {};
    template<class T> void put(uint32_t offset, T v) { std::memcpy(bytes.data() + offset, &v, sizeof v); }
    void put(uint32_t offset, const Object& o) { put(offset, o.at()); }
    Addr at() const { return reinterpret_cast<Addr>(bytes.data()); }
};
// The value of one of the game's settings that is not its own: 32 bytes behind its flag.
void set(Object& o, uint32_t flag, float v) { o.put(flag + 32, v); }

struct Texture {
    Object header, levels;
    std::vector<uint32_t> texels;
    Texture(uint32_t format, uint32_t edge, uint32_t faces) : texels(std::max(size_t{edge} * edge, size_t{128}) * faces) {   // at least one of its blocks for a face
        header.put(0, uint32_t{0x49545242});
        header.put(0x1c, format);
        header.put(0x24, edge);
        header.put(0x28, edge);
        header.put(0x34, uint32_t{edge == 64 ? 3u : 0u});
        header.put(0x50, static_cast<uint32_t>(texels.size() * 4));
        header.put(0x70, levels);
        levels.put(0, reinterpret_cast<Addr>(texels.data()));
    }
    Addr texture() const { return header.at() + 0xb0; }
};

// A place with its own cubes, number 1, and two rooms, 0 and 2. The first has pictures, the others are open to the sky.
struct Game {
    struct Room {
        Object node, owner, picture[2], record_node, record;
        std::array<uint64_t, 2> registered[2];
        nvn::be::GuestHeader texture[2];
    };
    std::array<Room, 3> rooms;
    Texture ramp{0xb06, 16, 1}, open{0xb06, 8, 6}, color{0xb06, 64, 6}, normal{0xe01, 64, 6}, sunlit{0xb03, 64, 6};
    Object environment, scene, view, inputs, task, argument, frame, settings, seen, light, sun, moon, all, entry, inner, maker;
    std::array<float, 8> hours = {2, 5, 8, 11, 14, 17, 19.5f, 23};
    std::array<Addr, 1> tasks;
    own::Light l;
    ::Ctx c{};
    static uint64_t host(uint32_t room, uint32_t which) { return 0x10000 * (room + 1) + 0x1000 * which; }
    static uint64_t handle(uint32_t room, uint32_t which) { return uint64_t{own::texture_tag(host(room, which))} << 32 | (0x100 * (room + 1) + 0x20 * which); }
    Game() {
        static const bool mapped = VirtualAlloc(reinterpret_cast<void*>((kMain + 0x2206978) & ~Addr{0xffff}), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != nullptr;
        CHECK(mapped);
        for (uint32_t i = 0; i < 3; ++i) {
            Room& r = rooms[i];
            r.node.put(32, i);
            r.node.put(40, r.owner);
            r.record_node.put(32, i);
            r.record_node.put(40, r.record);
            for (uint32_t k = 0; k < 2; ++k) {
                r.owner.put(0x328 + 8 * k, r.picture[k]);
                r.texture[k] = {reinterpret_cast<nvn::be::Obj*>(host(i, k)), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)};
                r.registered[k] = {reinterpret_cast<Addr>(&r.texture[k]), 0x100 * (i + 1) + 0x20 * k};
                r.picture[k].put(0, kMain + 0x1f8fa08);
                r.picture[k].put(40, reinterpret_cast<Addr>(&r.texture[k]));
                r.picture[k].put(96, reinterpret_cast<Addr>(&r.registered[k]));
            }
            for (uint32_t k = 0; k < 6; ++k) r.record.put(88 + 4 * k, 0.1f * static_cast<float>(i * 10 + k));
            for (uint32_t k = 0; k < 27; ++k) r.record.put(160 + 4 * k, static_cast<float>(100 * i + k));
            r.record.put(112, i ? open.texture() : color.texture());
            r.record.put(128, i ? open.texture() : normal.texture());
            r.record.put(144, i ? open.texture() : sunlit.texture());
        }
        for (const uint32_t which : {0u, 1u}) {
            const auto node = [&](uint32_t i) -> Object& { return which ? rooms[i].record_node : rooms[i].node; };
            node(1).put(0, node(0));
            node(1).put(8, node(2));
            environment.put(which ? 0x2f8 : 0x318, node(1));
            environment.put(which ? 0x300 : 0x320, uint64_t{3});
        }
        for (uint32_t i = 0; i < 2; ++i) {             // the set that lights the place, not the one that is seen
            environment.put(8 + 24 * i, ramp.texture());
            environment.put(24 + 24 * i, uint8_t{1});
            environment.put(164 + 4 * i, 2.0f);
            environment.put(348 + 4 * i, 50.0f);
        }
        ramp.header.put(0x24, uint32_t{1});            // one texel wide, sixteen high
        for (uint32_t& t : ramp.texels) t = 0xffffffff;
        environment.put(152, uint32_t{2});
        environment.put(160, 0.5f);
        environment.put(180, 0.25f);
        environment.put(376, 50.0f);
        environment.put(592 + 16, sun);
        environment.put(736, reinterpret_cast<Addr>(hours.data()));
        sun.put(0, moon);
        sun.put(16, std::array<char, 5>{3 << 1, 'S', 'u', 'n', 0});
        moon.put(16, std::array<char, 5>{4 << 1, 'M', 'o', 'o', 'n'});
        sun.put(48, std::array<float, 3>{0, -1, 0});
        moon.put(48, std::array<float, 3>{0, -1, 0});
        sun.put(64, std::array<float, 3>{100, 200, 300});
        sun.put(80, std::array<float, 3>{7, 7, 7});    // as the sky shows it
        moon.put(64, std::array<float, 3>{1, 2, 3});
        set(seen, 96, 0.5f);
        set(seen, 176, 1);
        set(light, 520, 2);
        set(light, 680, 1);
        set(light, 760, 0.5f);
        settings.put(0, seen);
        settings.put(8, light);
        frame.put(8, settings);
        argument.put(0, frame);
        task.put(80, argument);
        inputs.put(96, view);
        view.put(8, scene);
        scene.put(288, environment);
        tasks = {entry.at()};
        all.put(24, reinterpret_cast<Addr>(tasks.data()));
        all.put(32, reinterpret_cast<Addr>(tasks.data() + 1));
        entry.put(40, inner);
        inner.put(168, maker);
        maker.put(0, kMain + 0x2002bd8);
        maker.put(32, scene);
        maker.put(520, 9.5f);
        const Addr root = all.at();
        std::memcpy(reinterpret_cast<void*>(kMain + 0x2206978), &root, sizeof root);
        c.x[20] = task.at();
        c.x[21] = inputs.at();
        l.irradiance = handle(1, 0);
        l.surroundings.mirrored = handle(1, 1);
        l.surroundings.count = 1;
        l.surroundings.boxes[0].diffuse = handle(0, 0);
        l.surroundings.boxes[0].mirrored = handle(0, 1);
    }
    std::shared_ptr<const own::LightCubes> read() const { return own_read::own_read_cubes(c, l); }
};
bool near_to(float a, float b) { return std::abs(a - b) <= 1e-4f * std::max(std::abs(b), 1.0f); }
}  // namespace

NXTEST(light_of_the_hour) {
    auto g = std::make_unique<Game>();
    auto s = g->read();
    REQUIRE(s != nullptr);
    CHECK_EQ(s->hour, 9.5f);
    CHECK(s->hours[0] == 2 && s->hours[1] == 3 && near_to(s->hour_share, 0.5f));
    for (int k = 0; k < 3; ++k) CHECK(near_to(s->sun[k], 2.0f * static_cast<float>(k + 1)));   // 0.01 * 0.5 * 2^2 of its light in the world
    CHECK(near_to(s->sky, 0.5f * 2.7182818f));
    CHECK(near_to(s->sky_saturation, 1.5f));
    CHECK(near_to(s->saturation, 0.75f));
    REQUIRE(s->ramp.size() == 256);
    CHECK(near_to(s->ramp[0][0], 2) && near_to(s->ramp[255][2], 2));
    // Around midnight.
    g->maker.put(520, 23.75f);
    s = g->read();
    REQUIRE(s != nullptr);
    CHECK(s->hours[0] == 7 && s->hours[1] == 0 && near_to(s->hour_share, 0.25f));
    g->maker.put(520, 0.5f);
    s = g->read();
    REQUIRE(s != nullptr);
    CHECK(s->hours[0] == 7 && s->hours[1] == 0 && near_to(s->hour_share, 0.5f));
    // The sun is below the horizon: the moon's light.
    g->sun.put(48, std::array<float, 3>{0, 1, 0});
    s = g->read();
    REQUIRE(s != nullptr);
    CHECK(near_to(s->sun[2], 0.06f));
    // Another scene's hour is not taken, nor a light or an hour that is none.
    g->maker.put(32, g->view);
    CHECK(g->read() == nullptr);
    g->maker.put(32, g->scene);
    CHECK(g->read() != nullptr);
    g->maker.put(520, std::numeric_limits<float>::quiet_NaN());
    CHECK(g->read() == nullptr);
    g->maker.put(520, 12.0f);
    g->environment.put(376, std::numeric_limits<float>::infinity());
    CHECK(g->read() == nullptr);
    g->environment.put(376, 50.0f);
    g->environment.put(24, uint8_t{0});                // a moment without its colours
    CHECK(g->read() == nullptr);
}

NXTEST(rooms_and_pictures) {
    auto g = std::make_unique<Game>();
    // Where these texels lie in the game's order of memory, worked out by hand: 16 bytes lie side by side, rows of four, then blocks of 512 bytes, eight of
    // them one below the other.
    constexpr uint32_t kFace = 64 * 64;
    g->color.texels[0] = 1;
    g->color.texels[(16 + 4) / 4] = 2;                 // x 1, y 1
    g->color.texels[(64 + 8) / 4] = 3;                 // x 6, y 0
    g->color.texels[128 / 4] = 4;                      // x 0, y 4
    g->color.texels[256 / 4] = 5;                      // x 8, y 0
    g->color.texels[512 / 4] = 6;                      // x 0, y 8
    g->color.texels[4096 / 4] = 7;                     // x 16, y 0
    g->color.texels[5 * kFace] = 8;
    g->normal.texels[2 * kFace] = 9;
    g->sunlit.texels[6 * kFace - 1] = 10;
    auto s = g->read();
    REQUIRE(s != nullptr && s->rooms.size() == 2);
    const own::CubeRoom &whole = s->rooms[0], &room = s->rooms[1];
    CHECK(whole.diffuse == Game::handle(1, 0) && whole.mirrored == Game::handle(1, 1));
    CHECK(room.diffuse == Game::handle(0, 0) && room.mirrored == Game::handle(0, 1));
    CHECK(whole.pictures == nullptr);
    CHECK(near_to(whole.open[0], 1) && near_to(whole.open[5], 1.5f) && near_to(room.open[5], 0.5f));
    CHECK(whole.lamps[26] == 126 && room.lamps[26] == 26);
    REQUIRE(room.pictures != nullptr && room.pictures->texels.size() == 3 * own::RoomPictures::kTexels);
    const auto& t = room.pictures->texels;
    CHECK_EQ(t[0], 1u);
    CHECK_EQ(t[64 + 1], 2u);
    CHECK_EQ(t[6], 3u);
    CHECK_EQ(t[4 * 64], 4u);
    CHECK_EQ(t[8], 5u);
    CHECK_EQ(t[8 * 64], 6u);
    CHECK_EQ(t[16], 7u);
    CHECK_EQ(t[5 * kFace], 8u);
    CHECK_EQ(t[own::RoomPictures::kTexels + 2 * kFace], 9u);
    CHECK_EQ(t[3 * own::RoomPictures::kTexels - 1], 10u);
    // The same pictures are not copied again, others at the same place are.
    auto again = g->read();
    REQUIRE(again != nullptr && again->rooms.size() == 2);
    CHECK(again->rooms[1].pictures == room.pictures);
    CHECK(*again == *s);
    g->color.texels[0] = 11;
    again = g->read();
    REQUIRE(again != nullptr && again->rooms.size() == 2);
    CHECK(again->rooms[1].pictures != room.pictures && again->rooms[1].pictures->texels[0] == 11);
    CHECK(!own::same_cubes(*again, *s));
    // The few texels that are looked at do not tell everything. After a load all of them are read again.
    const auto before = again->rooms[1].pictures;
    g->color.texels[8] = 12;
    again = g->read();
    REQUIRE(again != nullptr && again->rooms.size() == 2);
    CHECK(again->rooms[1].pictures == before);
    g->environment.put(780, uint32_t{1});
    again = g->read();
    REQUIRE(again != nullptr && again->rooms.size() == 2);
    CHECK(again->rooms[1].pictures != before && again->rooms[1].pictures->texels != before->texels);
    // The same room for the fixed exposure is listed once. Another one is added.
    g->l.surroundings.fixed_read = true;
    g->l.surroundings.fixed_count = 2;
    g->l.surroundings.fixed[0] = g->l.surroundings.boxes[0];
    g->l.surroundings.fixed[1].diffuse = Game::handle(2, 0);
    g->l.surroundings.fixed[1].mirrored = Game::handle(2, 1);
    s = g->read();
    REQUIRE(s != nullptr);
    CHECK(s->rooms.size() == 3 && s->rooms[2].lamps[0] == 200);
    // One that cannot be read is left out, and the others stay: pictures of another kind or size, a number that is none, a small one that is not open.
    const auto left = [&] { const auto r = g->read(); return r ? r->rooms.size() : 0; };
    g->normal.header.put(0x1c, uint32_t{0xb06});
    CHECK_EQ(left(), 2u);
    g->normal.header.put(0x1c, uint32_t{0xe01});
    g->normal.header.put(0x50, uint32_t{5 * kFace * 4});
    CHECK_EQ(left(), 2u);
    g->normal.header.put(0x50, uint32_t{6 * kFace * 4});
    CHECK_EQ(left(), 3u);
    g->rooms[0].record.put(160, std::numeric_limits<float>::quiet_NaN());
    CHECK_EQ(left(), 2u);
    g->open.texels[5 * 128 + 3] = 0xff000000;          // on its last face
    CHECK_EQ(left(), 0u);
}
