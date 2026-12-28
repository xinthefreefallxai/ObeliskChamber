// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of the game's crowds ([gfx] own_renderer, ObeliskChamber_own_crowd.cpp) on a made-up one: what it reads, that it keeps it, and that damaged
// lists end well.
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_crowd_read)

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
using Person = std::array<float, 28>;                  // four columns, three colours

struct Game {
    Object<368> object;
    Object<384> board;
    Object<416> material;
    Object<48> textures, samplers;
    Object<32> picture[4];                            // the material's two, and two for the board
    std::array<float, 9> numbers = {4, 3, 0.5f, 0.25f, 2, 8, 32, 1, 0.1f};
    std::array<Object<96>, 3> groups;
    std::array<std::vector<Person>, 3> people;
    Game() {
        object.put(120, board.bytes.data());
        object.put(136, groups.data());
        object.put(144, groups.data() + groups.size());
        board.put(184, material.bytes.data());
        material.put(24, numbers.data());
        material.put(32, numbers.data() + numbers.size());
        material.put(80, textures.bytes.data());
        material.put(88, textures.bytes.data() + 32);
        material.put(104, samplers.bytes.data());
        material.put(112, samplers.bytes.data() + 16);
        for (uint32_t i = 0; i < 4; ++i)
            picture[i].put(0, nvn::be::GuestHeader{reinterpret_cast<nvn::be::Obj*>(uint64_t{0x1000} * (i + 1)), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)});
        for (uint32_t i = 0; i < 2; ++i) {
            textures.put(16 * i, picture[i].bytes.data());
            textures.put(16 * i + 8, 300 + i);
            samplers.put(8 * i, 20 + i);
        }
        for (uint32_t g = 0; g < groups.size(); ++g) {
            for (uint32_t i = 0; i < 10; ++i) {
                Person p = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, static_cast<float>(100 * g + i), 2, 3, 0};
                for (int k = 16; k < 28; ++k) p[k] = static_cast<float>(k);
                people[g].push_back(p);
            }
            groups[g].put(0, uint8_t{1});
            groups[g].put(52, 1.0f);
            groups[g].put(64, people[g].data());
            groups[g].put(72, people[g].data() + people[g].size());
        }
    }
    // Null: it could not be read, and nothing was added.
    std::shared_ptr<own::Crowd> read() const {
        own::Scene s;
        own_read::Reader r;
        const bool ok = own_read::own_crowd(r, object.at(), s) && r.ok;
        CHECK_EQ(s.crowds.size(), size_t{ok});
        return ok && s.crowds.size() == 1 ? std::make_shared<own::Crowd>(s.crowds[0]) : nullptr;
    }
    size_t count() const {
        const auto c = read();
        return c ? c->people->size() : 9999;
    }
};
}  // namespace

NXTEST(reads_a_crowd) {
    const auto g = std::make_unique<Game>();
    const auto c = g->read();
    REQUIRE(c && c->people && c->people->size() == 30);
    CHECK(c->size[0] == 4 && c->size[1] == 3 && c->pivot[0] == 0.5f && c->pivot[1] == 0.25f && c->rows == 2 && c->columns == 8 && c->pictures == 32 && c->first_picture == 1 && c->speed == 0.1f);
    CHECK((c->color & 0xfffff) == 300 && (c->normal & 0xfffff) == 301 && c->color >> 32 == own::texture_tag(0x1000) && c->normal >> 32 == own::texture_tag(0x2000));
    const own::CrowdPerson& p = (*c->people)[12];
    CHECK(p.world[0] == 1 && p.world[3] == 102 && p.world[7] == 2 && p.world[11] == 3 && p.world[1] == 0 && p.colors[0][0] == 16 && p.colors[2][3] == 27);
    // What the game multiplies all of them with.
    g->object.put(272, std::array<float, 16>{0, 0, -2, 0, 0, 1, 0, 0, 2, 0, 0, 0, 10, 20, 30, 1});   // columns
    CHECK((*g->read()->people)[12].world[3] == 102);   // not asked for
    g->object.put(336, uint8_t{1});
    const auto turned = g->read();
    REQUIRE(turned && turned->people->size() == 30);
    const own::CrowdPerson& q = (*turned->people)[12];
    CHECK(q.world[3] == 16 && q.world[7] == 22 && q.world[11] == 30 - 204 && q.world[2] == 2 && q.world[8] == -2 && q.world[5] == 1);
}

// The board's own two textures take the place of the material's, each by itself, with the board's sampler for both.
NXTEST(a_boards_own_pictures) {
    const auto g = std::make_unique<Game>();
    for (uint32_t i = 0; i < 2; ++i) {
        g->board.put(200 + 24 * i, g->picture[2 + i].bytes.data());
        g->board.put(208 + 24 * i, 5000 + i);
    }
    g->board.put(368, 33);
    const auto pictures = [&] {
        const auto c = g->read();
        return c ? std::array{c->color, c->normal} : std::array<uint64_t, 2>{};
    };
    const auto handle = [](uint32_t id, uint32_t sampler, uint64_t host) { return nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(host)} << 32; };
    const uint64_t material[2] = {handle(300, 20, 0x1000), handle(301, 21, 0x2000)}, board[2] = {handle(5000, 33, 0x3000), handle(5001, 33, 0x4000)};
    CHECK(pictures() == (std::array{material[0], material[1]}));   // not set yet
    g->board.put(216, uint8_t{1});
    CHECK(pictures() == (std::array{board[0], material[1]}));
    g->board.put(240, uint8_t{1});
    CHECK(pictures() == (std::array{board[0], board[1]}));
    CHECK_EQ(g->count(), size_t{30});
    g->board.put(224, Addr{8});                                    // damaged
    CHECK(!g->read());
}

NXTEST(keeps_a_crowd) {
    const auto g = std::make_unique<Game>();
    const auto first = g->read(), again = g->read();
    REQUIRE(first && again);
    CHECK(first->people == again->people && first->stamp == again->stamp);
    // Somebody changes: seen when it is that group's turn.
    g->people[1][3][16] = 0.5f;
    std::shared_ptr<own::Crowd> now;
    for (int i = 0; i < 3; ++i) now = g->read();
    CHECK(now && now->stamp != first->stamp && (*now->people)[13].colors[0][0] == 0.5f && (*first->people)[13].colors[0][0] == 16);
    // Hidden groups, and a part of one.
    g->groups[0].put(48, uint8_t{1});
    CHECK_EQ(g->count(), size_t{20});
    g->groups[1].put(0, uint8_t{0});
    CHECK_EQ(g->count(), size_t{10});
    g->groups[2].put(52, 0.55f);
    CHECK_EQ(g->count(), size_t{5});
    g->groups[2].put(52, 0.0f);
    CHECK_EQ(g->count(), size_t{0});
    // The same people again are the same crowd.
    g->groups[0].put(48, uint8_t{0});
    g->groups[1].put(0, uint8_t{1});
    g->groups[2].put(52, 1.0f);
    g->people[1][3][16] = 16;
    CHECK(g->read() && g->read()->stamp == first->stamp);
}

// The groups are compared one after the other, however many crowds are read in a frame.
NXTEST(looks_at_every_group) {
    std::array<std::unique_ptr<Game>, 3> crowds;           // as many as one has groups
    for (auto& g : crowds) g = std::make_unique<Game>();
    const auto frame = [&] {
        const auto first = crowds[0]->read();
        for (size_t i = 1; i < crowds.size(); ++i) CHECK(crowds[i]->read() != nullptr);
        return first;
    };
    for (uint32_t group = 0; group < 3; ++group) {
        REQUIRE(frame());
        crowds[0]->people[group][3][16] = 0.5f;
        std::shared_ptr<own::Crowd> now;
        for (int i = 0; i < 3; ++i) now = frame();
        CHECK(now && (*now->people)[10 * group + 3].colors[0][0] == 0.5f);
    }
}

NXTEST(damaged_crowds) {
    const auto g = std::make_unique<Game>();
    const auto broken = [&](auto& where, size_t offset, auto value) {
        auto before = where.bytes;
        where.put(offset, value);
        const bool gone = g->read() == nullptr;
        where.bytes = before;
        return gone && g->count() == 30;
    };
    CHECK(broken(g->object, 120, Addr{0}) && broken(g->object, 136, Addr{0}) && broken(g->object, 144, g->groups[0].at() + 95) && broken(g->object, 144, Addr{0}));
    CHECK(broken(g->object, 144, g->groups[0].at() + 96 * 100000));
    CHECK(broken(g->board, 184, Addr{16}) && broken(g->material, 32, reinterpret_cast<Addr>(g->numbers.data() + 8)) && broken(g->material, 88, g->textures.at() + 16));
    CHECK(broken(g->textures, 0, Addr{8}) && broken(g->groups[1], 72, reinterpret_cast<Addr>(g->people[1].data()) + 100) && broken(g->groups[1], 72, Addr{0}));
    CHECK(broken(g->groups[1], 64, Addr{16}));
    for (const size_t i : {4, 5, 6}) {
        const float before = std::exchange(g->numbers[i], 0.0f);
        CHECK(!g->read());
        g->numbers[i] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!g->read());
        g->numbers[i] = before;
    }
    // A person without a place is left out, the others stay.
    g->people[2][4][13] = std::numeric_limits<float>::infinity();
    for (int i = 0; i < 3; ++i) g->read();
    CHECK_EQ(g->count(), size_t{29});
    // A texture that the runtime has not made yet: the crowd has no picture, which is not an error.
    g->picture[1].put(0, nvn::be::GuestHeader{});
    const auto c = g->read();
    CHECK(c && c->normal == 0 && c->color != 0);
}
