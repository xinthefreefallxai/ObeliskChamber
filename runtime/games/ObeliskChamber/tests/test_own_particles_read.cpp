// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of the game's particles ([gfx] own_renderer, ObeliskChamber_own_particles.cpp) on a made-up effect system: what it reads, and that damaged
// lists, settings and meshes, and effects that are not loaded yet, end well.
#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"
#include "own/mark_pose.h"
#include "own/own_particle_motion.h"
#include "gfx/out_of_memory.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_particles_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::Addr;
using own_read::kMain;

namespace {
constexpr uint64_t kNoId = ~uint64_t{0};
constexpr Addr kManagerPointer = kMain + 0x22a6128;

// One of the game's structures.
template<size_t kBytes> struct Object {
    alignas(16) std::array<uint8_t, kBytes> bytes = {};
    template<class T> void put(size_t offset, T v) { std::memcpy(bytes.data() + offset, &v, sizeof v); }
    void put(size_t offset, const void* p) { put(offset, reinterpret_cast<Addr>(p)); }
    Addr at() const { return reinterpret_cast<Addr>(bytes.data()); }
};
using Four = std::array<float, 4>;

struct Texture {
    Object<0xb0 + 16> header;
    Texture(uint64_t id, uint64_t host) {
        header.put(0, uint32_t{0x49545242});
        header.put(0x90, id);
        header.put(0xb0, nvn::be::GuestHeader{reinterpret_cast<nvn::be::Obj*>(host), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)});
    }
};

// A mesh of one triangle: place and uv, 20 bytes for each vertex.
struct Mesh {
    Object<144> mesh, vertices;
    Object<64> shape;
    Object<16> sizes, strides;
    Object<128> data;                                  // vertices at 0, indices at 96
    explicit Mesh(float size, uint32_t buffer_bytes = 60, uint32_t stride = 20) {
        mesh.put(24, vertices.bytes.data());
        mesh.put(40, shape.bytes.data());
        mesh.put(48, data.bytes.data() + 96);
        for (uint32_t i = 0; i < 5; ++i) {
            mesh.put(64 + 4 * i, uint32_t{0x1805});
            mesh.put(84 + 4 * i, uint32_t{0});
            mesh.put(104 + 8 * i, uint64_t{0});
        }
        mesh.put(64 + 16, uint32_t{0x1705});
        mesh.put(104 + 32, uint64_t{12});
        vertices.put(0, uint32_t{0x58545646});
        vertices.put(48, sizes.bytes.data());
        vertices.put(56, strides.bytes.data());
        vertices.put(77, uint8_t{1});
        vertices.put(80, uint32_t{3});
        sizes.put(0, buffer_bytes);
        strides.put(0, stride);
        shape.put(32, uint32_t{96});
        shape.put(36, uint32_t{3});
        shape.put(40, uint32_t{1});
        shape.put(44, uint32_t{3});
        data.put(0, std::array<float, 15>{0, 0, 0, 0, 0, size, 0, 0, 1, 0, 0, size, 0, 0, 1});
        data.put(96, std::array<uint16_t, 3>{0, 1, 2});
    }
};

bool close_to(float a, float b) { return std::abs(a - b) < 1e-4f; }

struct Emitter {
    Object<0x840> emitter;
    Object<2700> block;
    Object<840> resource;
    Object<44> sampler;
    std::vector<Four> place, velocity, size, random, gone, turn, tint;
    explicit Emitter(uint32_t capacity)
        : place(capacity), velocity(capacity), size(capacity, Four{1, 1, 1, 1}), random(capacity), gone(capacity), turn(capacity, Four{1, 2, 3, 0}), tint(capacity, Four{1, 1, 1, 1}) {
        emitter.put(160, block.bytes.data());
        emitter.put(568, resource.bytes.data());
        emitter.put(2, uint8_t{1});
        emitter.put(64, ~uint32_t{0});                 // for all views
        emitter.put(68, 10.0f);                        // now
        emitter.put(112, 1.0f);
        emitter.put(116, 1.0f);
        for (int c = 0; c < 2; ++c)
            for (int i = 0; i < 4; ++i) {
                if (i < 3) emitter.put(1572 + 12 * c + 4 * i, 1.0f);
                emitter.put(1056 + 16 * c + 4 * i, 1.0f);
            }
        emitter.put(1620, 1.0f);
        emitter.put(1632, 1.0f);
        for (int i = 0; i < 4; ++i) emitter.put(832 + 20 * i, 1.0f);
        emitter.put(560, capacity);
        emitter.put(40, capacity);
        emitter.put(200, place.data());
        emitter.put(208, velocity.data());
        emitter.put(224, size.data());
        emitter.put(232, random.data());
        emitter.put(216, gone.data());
        emitter.put(240, turn.data());
        emitter.put(248, tint.data());
        static uint32_t number = 0;                    // its name. The memory can be that of an earlier test's
        block.put(16, std::array<char, 4>{'E', static_cast<char>('0' + ++number / 10), static_cast<char>('0' + number % 10)});
        block.put(1872, uint8_t{1});
        block.put(2200, uint8_t{1});
        block.put(2248, kNoId);
        block.put(2256, kNoId);
        resource.put(16, block.bytes.data());
        for (int i = 0; i < 3; ++i) {
            resource.put(72 + 8 * i, kNoId);
            resource.put(96 + 8 * i, sampler.bytes.data());
        }
    }
    void live(uint32_t i, float x, float life = 20, float born = 5) {
        place[i] = {x, 2, 3, life};
        velocity[i] = {0, 0, 0, born};
    }
};

struct Game {
    static inline uint8_t* page = nullptr;
    Object<400> manager;
    Object<512> system;
    Object<0x180> view;
    Object<136> argument;
    Object<280> settings;
    Object<400> values;
    Object<120> scene;
    Object<40> group;
    Object<64> list_ends, entries, shared, pictures;
    Object<200> resources;                             // the only one of the system
    Object<624> set;
    Object<32> name_owner;
    Object<96> name;
    Object<16> drawn_view;                             // of the system: its bits
    std::array<Addr, 1> groups = {}, resource_list = {};
    std::array<int32_t, 1> shown = {0};
    std::vector<Addr> textures;
    std::vector<std::unique_ptr<Emitter>> emitters;
    bool ok = false;

    Game() {
        const Addr start = kManagerPointer & ~Addr{0xffff};
        if (!page) page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(start), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!page) return;
        ok = true;
        const Addr m = manager.at();
        std::memcpy(page + (kManagerPointer - start), &m, sizeof m);
        manager.put(96, system.bytes.data());
        manager.put(296, list_ends.bytes.data() + 24);
        groups[0] = group.at();
        list_ends.put(0, groups.data());
        list_ends.put(8, groups.data() + 1);
        group.put(8, scene.bytes.data());
        group.put(24, shown.data());
        group.put(32, shown.data() + 1);
        scene.put(0, int32_t{1});
        scene.put(112, entries.bytes.data());
        entries.put(0, view.bytes.data());
        view.put(0, kMain + 0x1ffe5a8);
        view.put(0x168, uint64_t{1});
        argument.put(128, view.bytes.data());
        settings.put(264, values.bytes.data());
        system.put(0, kMain + 0x1fca4d0);
        system.put(8, int32_t{1});
        system.put(16, drawn_view.bytes.data());
        drawn_view.put(0, ~uint32_t{0});
        system.put(100, uint32_t{1});
        resource_list[0] = resources.at();
        system.put(152, resource_list.data());
        system.put(176, set.bytes.data());
        resources.put(168, pictures.bytes.data());
        set.put(11, uint8_t{1});
        set.put(12, uint8_t{1});
        set.put(72, ~uint32_t{0});                     // for all views
        set.put(560, uint32_t{0x2001f});                // the stages of its emitters
        set.put(380, int32_t{1});
        for (int i = 0; i < 3; ++i) set.put(320 + 4 * i, 1.0f);
        for (int i = 0; i < 4; ++i) set.put(256 + 4 * i, 1.0f);
        set.put(568, name_owner.bytes.data());
        name_owner.put(16, name.bytes.data());
        name.put(16, std::array<char, 8>{"Made_up"});
    }
    Emitter& add(uint32_t capacity) {
        emitters.push_back(std::make_unique<Emitter>(capacity));
        Emitter& e = *emitters.back();
        if (emitters.size() == 1) set.put(336, e.emitter.bytes.data());
        else emitters[emitters.size() - 2]->emitter.put(128, e.emitter.bytes.data());
        return e;
    }
    void loaded(const Texture& t) {
        textures.push_back(t.header.at());
        pictures.put(40, textures.data());
        resources.put(160, static_cast<uint32_t>(textures.size()));
    }
    std::shared_ptr<const own::Particles> read() const { return own_read::own_read_particles(argument.at(), settings.at()); }
    size_t drawn(int reads = 1) const {                // emitters in the last of so many reads
        size_t n = 0;
        while (reads--) {
            const auto p = read();
            n = p ? p->emitters.size() : 999;
        }
        return n;
    }
};
}  // namespace

NXTEST(reads_the_living) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(8);
    e.live(1, 1);
    e.live(2, 2, 4);                                   // it ended
    e.live(3, 3, 20, 11);                              // it is still to come
    e.live(4, 4, 1e30f);                               // it stays for good
    e.live(5, 5);
    e.velocity[5][1] = std::numeric_limits<float>::infinity();
    e.live(6, std::numeric_limits<float>::quiet_NaN());
    e.live(7, 7, 5.9f);                                // lives count in whole units
    for (int i = 0; i < 3; ++i) {                      // the lists are used again
        const auto p = g->read();
        REQUIRE(p && p->emitters.size() == 1 && p->kinds.size() == 1 && p->meshes.empty());
        const own::ParticleEmitter& to = p->emitters[0];
        REQUIRE(to.count == 2);
        CHECK_EQ(p->particles[to.first].place[0], 1.0f);
        CHECK_EQ(p->particles[to.first].born, 5.0f);
        CHECK_EQ(p->particles[to.first + 1].place[0], 4.0f);
        CHECK(to.mesh == own::kSquareParticle);
    }
    // Two frames that are kept have their own lists.
    const auto first = g->read();
    e.place[1][0] = 9;
    const auto second = g->read();
    CHECK(first->particles[0].place[0] == 1 && second->particles[0].place[0] == 9);
    // A change anywhere in the settings shows after some reads.
    e.block.put(2340, uint32_t{7000});                 // unknown: it is drawn as the usual one
    CHECK_EQ(g->drawn(12), size_t{1});
    Object<64> material;
    e.resource.put(768, material.bytes.data());
    e.block.put(2340, uint32_t{6});                    // it lies on the ground: in a list of its own
    CHECK_EQ(g->drawn(12), size_t{0});
    const auto marks = g->read();
    REQUIRE(marks && marks->marks.size() == 1 && marks->kinds.size() == 1);
    CHECK(marks->marks[0].kind == 0 && marks->marks[0].count == 2 && marks->particles[marks->marks[0].first].place[0] == 9);
    e.block.put(2340, uint32_t{0});
    CHECK_EQ(g->drawn(12), size_t{1});
    e.block.put(16 * 62, std::numeric_limits<float>::quiet_NaN());
    CHECK_EQ(g->drawn(12), size_t{1});                 // a colour that is not used
    e.block.put(16 * 114, std::numeric_limits<float>::infinity());
    CHECK_EQ(g->drawn(12), size_t{0});
}

NXTEST(lists_end) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    for (int i = 0; i < 3; ++i) g->add(4).live(0, 1);
    g->emitters[2]->emitter.put(128, g->emitters[1]->emitter.bytes.data());
    CHECK_EQ(g->drawn(), size_t{3});
    g->set.put(464, g->set.bytes.data());
    CHECK_EQ(g->drawn(), size_t{3});
    // More places than one read looks at.
    auto many = std::make_unique<Game>();
    for (int i = 0; i < 8; ++i) many->add(1u << 16).live(0, 1);
    CHECK_EQ(many->drawn(), size_t{4});
    // And more particles than are drawn.
    auto full = std::make_unique<Game>();
    for (int i = 0; i < 4; ++i) {
        Emitter& e = full->add(40000);
        for (uint32_t n = 0; n < 40000; ++n) e.live(n, 1);
    }
    const auto p = full->read();
    REQUIRE(p && p->emitters.size() == 4);
    CHECK(p->emitters[3].first + p->emitters[3].count == 1u << 17);
}

// The game gives a part of its memory back while it is read: what lies there is gone, the other sets are not.
NXTEST(one_set_that_goes_away) {
    auto g = std::make_unique<Game>(), other = std::make_unique<Game>(), last = std::make_unique<Game>();
    REQUIRE(g->ok);
    static void* const gone = VirtualAlloc(reinterpret_cast<void*>((kManagerPointer & ~Addr{0xffff}) + 0x200000), 65536, MEM_RESERVE, PAGE_NOACCESS);
    REQUIRE(gone);
    for (Game* one : {other.get(), last.get(), g.get()}) {   // the system is that of g, which was the last to say so
        one->add(4).live(0, 1);
        one->add(4).live(0, 2);
    }
    const Addr m = g->manager.at();
    std::memcpy(Game::page + (kManagerPointer & 0xffff), &m, sizeof m);
    g->set.put(464, other->set.bytes.data());
    other->set.put(464, last->set.bytes.data());
    CHECK_EQ(g->drawn(12), size_t{6});
    own_read::snapshot_span = [](Addr, uint64_t) { return true; };   // it was there when it was asked for
    other->emitters[1]->emitter.put(200, gone);
    const auto p = g->read();
    CHECK(p && p->emitters.size() == 4 && p->sets.size() == 2);
    for (size_t i = 0; p && i < p->emitters.size(); ++i) CHECK(p->emitters[i].set == i / 2 && p->emitters[i].count == 1);
    g->set.put(464, gone);                                 // a whole set, and with it the way to the next
    CHECK_EQ(g->drawn(), size_t{2});
    own_read::snapshot_span = nullptr;
    g->set.put(464, other->set.bytes.data());
    other->emitters[1]->emitter.put(200, other->emitters[1]->place.data());
    CHECK_EQ(g->drawn(), size_t{6});
}

NXTEST(keeps_so_many_kinds) {
    // Two places in turn, whose kinds are together more than are kept.
    std::unique_ptr<Game> places[2];
    for (auto& g : places) {
        g = std::make_unique<Game>();
        REQUIRE(g->ok);
        for (int i = 0; i < 1500; ++i) g->add(1).live(0, static_cast<float>(i));
    }
    for (int n = 0; n < 6; ++n) {
        Game& g = *places[n % 2];
        const Addr m = g.manager.at();
        std::memcpy(reinterpret_cast<void*>(kManagerPointer), &m, sizeof m);
        const auto p = g.read();
        REQUIRE(p && p->emitters.size() == 1500 && p->kinds.size() == 1500);
        bool right = true;                             // each with its own kind and particle
        for (uint32_t i = 0; i < 1500; ++i) right = right && p->emitters[i].kind == i && p->particles[p->emitters[i].first].place[0] == static_cast<float>(i);
        CHECK(right);
        CHECK(own_read::own_particle_kinds_kept() >= 1500 && own_read::own_particle_kinds_kept() <= 2048);
    }
    // One read that needs more than are kept: the first of them are drawn, and none of these is dropped for another.
    // The other place stays: an effect in its memory with the same name would count as one of its own, that is kept already, and come before new ones.
    Game& g = *places[1];
    for (int i = 1500; i < 2100; ++i) g.add(1).live(0, static_cast<float>(i));
    for (int n = 0; n < 3; ++n) {
        const auto p = g.read();
        REQUIRE(p && p->emitters.size() == 2048 && p->kinds.size() == 2048);
        CHECK_EQ(own_read::own_particle_kinds_kept(), size_t{2048});
        CHECK_EQ(p->particles[p->emitters[2047].first].place[0], 2047.0f);
    }
    for (int i = 0; i < 100; ++i) g.emitters[i]->emitter.put(2, uint8_t{0});   // these are not needed any more
    CHECK_EQ(g.drawn(), size_t{2000});
}

// A new kind for which there is no memory at one place or another: none is left half kept, which a later read would trip over.
NXTEST(kinds_without_memory) {
    std::vector<std::unique_ptr<Game>> games;              // all stay: a new one in the memory of an old one would be known
    int right = 0, failures = 0;
    for (int at = 0; right < 2 && at < 1000; ++at) {
        Game& g = *games.emplace_back(std::make_unique<Game>());
        REQUIRE(g.ok);
        g.add(1).live(0, 1);
        test::t_until_no_memory = at;
        try {
            (void)g.read();
        } catch (const std::bad_alloc&) {
            ++failures;
        }
        const bool failed = test::t_until_no_memory < 0;
        test::t_until_no_memory = -1;
        CHECK(own_read::own_particle_kinds_kept() != ~size_t{0});
        CHECK_EQ(g.drawn(), size_t{1});
        right = failed ? 0 : right + 1;
    }
    CHECK(right == 2 && failures > 0);
}

NXTEST(leaves_out_what_the_game_hides) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    for (int i = 0; i < 2; ++i) g->add(4).live(0, 1);
    Emitter& e = *g->emitters[0];
    CHECK_EQ(g->drawn(), size_t{2});
    const auto hidden = [&](auto& where, size_t offset, auto value, auto usual) {
        where.put(offset, value);
        const size_t n = g->drawn();
        const auto read = g->read();
        where.put(offset, usual);
        return n == 1 && read && read->left_out == 0 && g->drawn() == 2;   // hidden is not left out
    };
    CHECK(hidden(e.block, 1872, uint8_t{0}, uint8_t{1}));       // only its children or its lamp are wanted
    CHECK(hidden(e.emitter, 2, uint8_t{0}, uint8_t{1}));
    CHECK(hidden(e.emitter, 64, uint32_t{0}, ~uint32_t{0}));
    CHECK(hidden(e.emitter, 112, 0.0f, 1.0f));                  // it has faded, whatever that does to it
    CHECK(hidden(e.emitter, 40, uint32_t{0}, uint32_t{4}));     // it has made none yet
    e.emitter.put(116, 0.0f);                                   // its other fade does nothing
    CHECK_EQ(g->drawn(), size_t{2});
    e.block.put(1883, uint8_t{1});                              // it takes the alpha away
    CHECK_EQ(g->drawn(12), size_t{1});
    e.block.put(2206, uint8_t{3});                              // which this way of blending does not look at
    CHECK_EQ(g->drawn(12), size_t{2});
    e.block.put(1884, uint8_t{1});                              // it makes it small
    CHECK_EQ(g->drawn(12), size_t{1});
    e.emitter.put(116, 1.0f);
    e.block.put(2206, uint8_t{0});
    CHECK_EQ(g->drawn(12), size_t{2});
    g->set.put(268, 0.0f);                                      // the whole effect is hidden
    CHECK_EQ(g->drawn(), size_t{0});
    g->set.put(268, 1.0f);
    CHECK(hidden(e.emitter, 1024, uint32_t{16}, uint32_t{2}));  // it belongs to a menu
}

NXTEST(goes_with_what_it_hangs_on) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(2340, uint32_t{1});
    auto kid = std::make_unique<Emitter>(4);           // set free by its particles
    kid->live(0, 2);
    kid->block.put(2340, uint32_t{1});
    kid->emitter.put(0, uint8_t{1});
    e.emitter.put(4, uint8_t{1});
    e.emitter.put(1088, kid->emitter.bytes.data());
    e.resource.put(136, uint32_t{1});
    Object<464> owner;
    owner.put(432, uint8_t{1});
    owner.put(436, 0.5f);
    owner.put(440, 0.75f);
    owner.put(445, uint8_t{1});
    using Way = std::array<float, 4>;                  // fade and fades_near of both
    const auto way = [&] {
        g->drawn(12);                                  // settings show after some reads
        const auto p = g->read();
        if (!p || p->emitters.size() != 2) return Way{-1, -1, -1, -1};
        const auto &a = p->emitters[0], &b = p->emitters[1];
        return Way{a.fade, a.fades_near, b.fade, b.fades_near};
    };
    const Way usual = {1, 0, 1, 0}, goes = {0.5f, 0.75f, 1, 0};
    CHECK(way() == usual);                             // it hangs on nothing
    const auto one = g->read(), later = g->read();
    REQUIRE(one && later && one->emitters.size() == 2 && later->emitters.size() == 2);
    for (const int i : {0, 1}) CHECK(one->emitters[i].name && one->emitters[i].name == later->emitters[i].name);
    CHECK(one->emitters[0].name != one->emitters[1].name);
    g->set.put(448, owner.bytes.data());
    CHECK(way() == goes);
    owner.put(445, uint8_t{0});                        // left from an earlier frame
    CHECK(way() == usual);
    owner.put(445, uint8_t{1});
    owner.put(432, uint8_t{0});
    CHECK(way() == usual);
    owner.put(432, uint8_t{1});
    owner.put(440, 7.0f);
    CHECK(way() == usual);
    owner.put(440, 0.75f);
    e.block.put(2344, uint32_t{0x100});                // it never does
    CHECK(way() == usual);
    e.block.put(2344, uint32_t{0});
    CHECK(way() == goes);
    owner.put(436, 0.0f);                              // nothing is left of it
    CHECK_EQ(g->drawn(), size_t{1});
    e.block.put(2200, uint8_t{0});                     // also where nothing looks at its alpha
    CHECK_EQ(g->drawn(12), size_t{1});
    e.block.put(2200, uint8_t{1});
    CHECK_EQ(g->drawn(12), size_t{1});
    owner.put(436, 0.5f);
    g->set.put(448, uint64_t{8});                      // no such thing: it stays
    CHECK(way() == usual);
}

NXTEST(when_they_are_drawn) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    g->set.put(16, uint8_t{200});
    g->set.put(144, std::array<float, 3>{1, 2, 3});
    const auto first = g->read();
    REQUIRE(first && first->emitters.size() == 1 && first->sets.size() == 1 && first->emitters[0].set == 0);
    CHECK(first->sets[0].priority == 200 && first->sets[0].place[0] == 1 && first->sets[0].place[2] == 3);
    using Pass = own::ParticlePass;
    const std::pair<uint32_t, Pass> passes[] = {{0, Pass::Normal}, {1, Pass::Cursor}, {2, Pass::Early}, {4, Pass::Late}};
    for (const auto& [stage, pass] : passes) {
        e.emitter.put(1024, stage);
        const auto p = g->read();
        REQUIRE(p && p->emitters.size() == 1);
        CHECK(p->emitters[0].pass == pass);
    }
    // Settings show after some reads.
    const auto kind = [&](std::initializer_list<std::pair<size_t, int>> bytes) {
        for (const auto& [at, value] : bytes) e.block.put(at, static_cast<uint8_t>(value));
        g->drawn(12);
        const auto p = g->read();
        return p && p->kinds.size() == 1 ? *p->kinds[0] : own::ParticleKind{};
    };
    using Blend = own::ParticleBlend;
    const Blend blends[] = {Blend::Over, Blend::Add, Blend::Subtract, Blend::Multiply, Blend::Screen, Blend::Whole};
    for (int i = 0; i < 6; ++i) CHECK(kind({{2200, 1}, {2206, i}}).look.blend == blends[i]);
    const own::ParticleKind off = kind({{2200, 0}});    // it is not blended at all
    CHECK(off.look.blend == Blend::Over && (off.look.flags & own::ParticleLook::kSolid));
    CHECK(kind({{1873, 2}}).order == own::ParticleOrder::FarthestFirst && kind({{1873, 3}}).order == own::ParticleOrder::OldestFirst);
    CHECK(kind({{2201, 1}, {2202, 4}, {2203, 1}}).look.test == own::ParticleTest::Farther);
    CHECK(kind({{2230, 1}}).look.more == own::ParticleLook::kSeenFarther && !kind({{2230, 0}}).look.more);
    CHECK(kind({{2220, 0}, {2229, 1}}).look.more == own::ParticleLook::kOffsetBySize && !kind({{2220, 2}}).look.more && !kind({{2220, 0}, {2229, 0}}).look.more);
    CHECK(kind({}).writes_depth && !kind({{2201, 0}}).writes_depth);   // without the test it writes nothing
    CHECK(kind({}).look.test == own::ParticleTest::Always);
}

NXTEST(places_never_used) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(8);
    for (uint32_t i = 0; i < 8; ++i) e.live(i, 1);
    const auto count = [&](int32_t used) {
        e.emitter.put(40, used);
        const auto p = g->read();
        return !p ? 999u : p->emitters.empty() ? 0u : p->emitters[0].count;
    };
    CHECK(count(8) == 8 && count(5) == 5 && count(1) == 1 && count(0) == 0 && count(-1) == 0 && count(9) == 8);
}

NXTEST(lists_that_are_filled_in_turns) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(1, 1);
    std::vector<Four> place = e.place, velocity = e.velocity, size = e.size, random = e.random;
    place[1][0] = 7;
    const auto x = [&] {
        g->drawn(12);
        const auto p = g->read();
        return p && p->emitters.size() == 1 && p->emitters[0].count == 1 ? p->particles[p->emitters[0].first].place[0] : -1.0f;
    };
    for (const size_t set : {1, 2}) {
        const size_t at = 200 + 88 * set;
        e.emitter.put(at, place.data());
        e.emitter.put(at + 8, velocity.data());
        e.emitter.put(at + 24, size.data());
        e.emitter.put(at + 32, random.data());
        CHECK_EQ(x(), 1.0f);
        e.emitter.put(192, e.emitter.bytes.data() + at);
        CHECK_EQ(x(), 7.0f);
        e.emitter.put(192, e.emitter.bytes.data() + 200);
        CHECK_EQ(x(), 1.0f);
        e.emitter.put(192, e.emitter.bytes.data() + at + 4);   // nothing that we know
        CHECK_EQ(x(), 1.0f);
    }
}

// The lists of an emitter in one piece of memory are asked for at once. Where that is refused, each list is, and one that is missing takes only its emitter away.
NXTEST(lists_that_lie_together) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter &e = g->add(4), &apart = g->add(4);
    e.live(1, 1, 7.9f, 3.5f);
    e.live(2, 2, 7.9f, 2.5f);                          // its 7 whole units are over
    e.live(3, 3, 8388610.0f);                          // no part behind the point any more
    apart.live(0, 5);
    static std::vector<Four> all(24);
    static uint32_t whole, single, refuse;             // refuse: 1 the whole piece, 2 the second list too, 3 only what ends with the last one
    int n = 0;
    const std::pair<int, std::vector<Four>*> lists[] = {{200, &e.place}, {208, &e.velocity}, {216, &e.gone}, {224, &e.size}, {232, &e.random}, {240, &e.turn}};
    for (const auto& [offset, from] : lists) {
        std::copy(from->begin(), from->end(), all.begin() + 4 * n);
        e.emitter.put(offset, all.data() + 4 * n++);
    }
    const auto usual = std::exchange(own_read::snapshot_span, [](Addr at, uint64_t bytes) {
        const Addr first = reinterpret_cast<Addr>(all.data()), end = first + all.size() * sizeof(Four);
        if (at < first || at >= end) return at >= 0x10000;
        const bool one = bytes == 4 * sizeof(Four);
        ++(one ? single : whole);
        if (refuse == 3 && at + bytes > end - 4 * sizeof(Four)) return false;   // the last one, that of the turns
        return at + bytes <= end && (one ? refuse != 2 || at != first + 4 * sizeof(Four) : refuse != 1 && refuse != 2);
    });
    const auto look = [&](uint32_t refused, size_t emitters, uint32_t pieces, uint32_t lists) {
        refuse = refused;
        g->drawn(12);
        whole = single = 0;
        const auto p = g->read();
        CHECK(p && p->emitters.size() == emitters);
        CHECK_EQ(whole, pieces);
        CHECK_EQ(single, lists);
        if (!p || p->emitters.size() != 2) return;
        const own::ParticleEmitter& to = p->emitters[0];
        CHECK(to.count == 2 && p->particles[to.first].place[0] == 1 && p->particles[to.first].life == 7 && p->particles[to.first + 1].place[0] == 3 &&
              p->particles[to.first + 1].life == 8388610.0f);
        CHECK(p->emitters[1].count == 1 && p->particles[p->emitters[1].first].place[0] == 5);
    };
    look(0, 2, 1, 0);
    look(1, 2, 1, 4);
    look(2, 1, 1, 2);                                  // the first is there, the second is not
    look(3, 2, 1, 0);                                  // one that is not wanted is not asked for
    e.block.put(2219, uint8_t{1});                     // now they turn
    e.block.put(2225, uint8_t{1});
    look(0, 2, 1, 0);
    look(3, 1, 1, 5);
    own_read::snapshot_span = usual;
}

// A list that was there in one reading is gone in the next one. Only its emitter is missing then, and nothing is read there.
NXTEST(a_list_that_goes_away_between_two_readings) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok && !own_read::snapshot_span);
    Emitter &stays = g->add(4), &goes = g->add(4);
    stays.live(0, 1);
    goes.live(0, 2);
    void* const block = VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(block);
    std::memcpy(block, goes.place.data(), 4 * sizeof(Four));
    goes.emitter.put(200, block);
    CHECK_EQ(g->drawn(12), size_t{2});
    CHECK_EQ(g->drawn(), size_t{2});
    const uint64_t faults = own_read::faults();
    DWORD was = 0;
    REQUIRE(VirtualProtect(block, 65536, PAGE_NOACCESS, &was));
    CHECK_EQ(g->drawn(), size_t{1});
    CHECK_EQ(own_read::faults(), faults);
    REQUIRE(VirtualProtect(block, 65536, PAGE_READWRITE, &was));
    CHECK_EQ(g->drawn(), size_t{2});
    goes.emitter.put(200, goes.place.data());
    VirtualFree(block, 0, MEM_RELEASE);
}

NXTEST(born_in_this_step) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.emitter.put(76, 0.5f);                           // the clock is at 10 and was at 9.5
    e.live(0, 1, 20, std::nextafter(9.5f, 10.0f));
    e.live(1, 1, 20, 9.6f);
    const auto p = g->read();
    REQUIRE(p && p->emitters.size() == 1);
    CHECK(p->emitters[0].count == 1 && p->particles[p->emitters[0].first].born == p->emitters[0].time);
}

NXTEST(children_fade_with_what_made_them) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter &from = g->add(4), &e = g->add(4);
    e.live(0, 1);
    from.block.put(1877, uint8_t{1});
    from.emitter.put(112, 0.5f);
    from.emitter.put(116, 0.1f);                       // which its settings do not ask for
    from.emitter.put(1620, 0.25f);
    from.emitter.put(1632, 0.125f);
    e.emitter.put(0, uint8_t{1});
    e.emitter.put(1352, from.emitter.bytes.data());
    const auto is = [&](std::initializer_list<size_t> bytes, float first, float second, float fade) {
        for (const size_t at : {2014, 2015, 2018, 2019}) e.block.put(at, uint8_t{0});
        for (const size_t at : bytes) e.block.put(at, uint8_t{1});
        const auto p = g->read();
        if (!p || p->emitters.size() != 1) return false;
        const own::ParticleEmitter& to = p->emitters[0];
        return close_to(to.color[0][3], first) && close_to(to.color[1][3], second) && close_to(to.fade, fade);
    };
    CHECK(is({}, 1, 1, 1) && is({2014}, 1, 1, 1) && is({2014, 2019}, 1, 1, 1));
    CHECK(is({2014, 2018}, 0.25f, 1, 0.5f) && is({2015, 2019}, 1, 0.125f, 0.5f) && is({2014, 2015, 2018, 2019}, 0.25f, 0.125f, 0.5f));
    e.emitter.put(0, uint8_t{0});                      // not a child
    CHECK(is({2014, 2018}, 1, 1, 1));
}

// What a particle that sets others free looked like then goes on their first colour and alpha. Which bytes ask for that, and that the second list of the game
// never shows, comes from its own programs. The numbers are made up.
NXTEST(children_look_like_what_made_them) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter &from = g->add(4), &first = g->add(4), &e = g->add(4);
    for (Emitter* child : {&first, &e}) {
        child->emitter.put(0, uint8_t{1});
        child->emitter.put(1352, from.emitter.bytes.data());
        child->live(1, 1);
    }
    first.block.put(2014, uint8_t{1});
    first.tint[1] = {1, 1, 1, 0.25f};
    e.live(3, 3);
    e.tint = {{9, 9, 9, 9}, {2, 3, 5, 7}, {9, 9, 9, 9}, {0.5f, 0, 1, 0.75f}};
    std::vector<Four> second(4, Four{4, 4, 4, 4});
    e.emitter.put(256, second.data());
    const auto tints = [&](std::initializer_list<size_t> bytes) {
        for (const size_t at : {2012, 2013, 2014, 2015}) e.block.put(at, uint8_t{0});
        for (const size_t at : bytes) e.block.put(at, uint8_t{1});
        g->drawn(12);
        const auto p = g->read();
        std::vector<own::ParticleTint> all;
        if (!p || p->emitters.size() != 2 || p->emitters[0].first_tint != 0 || p->tints.empty() || p->tints[0] != own::ParticleTint{1, 1, 1, 0.25f}) return std::vector(9, own::ParticleTint{});
        const own::ParticleEmitter& to = p->emitters[1];
        CHECK_EQ(p->tints.size(), size_t{1} + (to.first_tint == own::kNoTints ? 0 : to.count));
        CHECK(to.color[0][0] == 1 && to.color[0][3] == 1 && to.color[1][0] == 1 && to.color[1][3] == 1);
        for (uint32_t i = 0; i < to.count && to.first_tint != own::kNoTints; ++i) all.push_back(p->tints[to.first_tint + i]);
        return all;
    };
    const std::vector<own::ParticleTint> both = {{2, 3, 5, 7}, {0.5f, 0, 1, 0.75f}};
    CHECK(tints({2012}) == both && tints({2014}) == both && tints({2012, 2013, 2014, 2015}) == both);
    CHECK(tints({}).empty() && tints({2013}).empty() && tints({2015}).empty());
    e.tint[1][3] = std::numeric_limits<float>::quiet_NaN();   // that one is left out, and the other keeps its own
    CHECK(tints({2012}) == std::vector<own::ParticleTint>{both[1]});
    e.tint[1] = {2, -3, 5, 7};                          // less than nothing takes light, whatever its own settings say, and only then
    CHECK(tints({2012}) == std::vector<own::ParticleTint>({{2, -3, 5, 7}, {0.5f, 0, 1, 0.75f}}));
    const auto dark = [&] {
        const auto p = g->read();
        return p && p->emitters.size() == 2 && !(p->kinds[p->emitters[0].kind]->look.more & own::ParticleLook::kTakesLight) && p->kinds[p->emitters[1].kind]->look.more & own::ParticleLook::kTakesLight;
    };
    CHECK(dark());
    e.tint[1] = {2, 3, 5, 7};
    CHECK(!dark());
    for (const uint8_t motion : {uint8_t{0}, uint8_t{1}}) {   // wherever they are moved
        e.block.put(1874, motion);
        CHECK(tints({2012}) == both);
    }
    e.emitter.put(248, uint64_t{0});                   // nothing says how they look
    e.block.put(2012, uint8_t{1});
    CHECK_EQ(g->drawn(2), size_t{1});
    e.emitter.put(0, uint8_t{0});                      // not a child: it has no list
    CHECK_EQ(g->drawn(2), size_t{2});
}

NXTEST(how_they_change_over_time) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(1, 1);
    e.velocity[1] = {3, 4, 0, 5};
    e.size[1][3] = 2;
    e.gone[1] = {0, 0, 0.5f, 0};
    g->set.put(256, std::array<float, 4>{0.5f, 1, 2, 0.25f});
    e.emitter.put(76, 0.5f);
    e.emitter.put(112, 0.5f);
    e.emitter.put(116, 0.4f);
    for (const size_t on : {1877, 1884}) e.block.put(on, uint8_t{1});
    const auto p = g->read();
    REQUIRE(p && p->emitters.size() == 1 && p->emitters[0].count == 1);
    const own::ParticleEmitter& to = p->emitters[0];
    CHECK(close_to(to.fade, 0.125f) && close_to(to.size[0], 0.4f) && close_to(to.color[0][0], 0.5f) && close_to(to.color[1][2], 2) && close_to(to.color[0][3], 1));
    CHECK(close_to(to.time, 9.5f) && close_to(to.step, 0.5f));   // its clock is one step ahead of what is shown
    CHECK(p->particles[to.first].velocity[0] == 3 && p->particles[to.first].turn[0] == 0);
    // It turns only when a byte says so, and stretches along its last way.
    const auto one = [&](std::initializer_list<std::pair<size_t, int>> bytes) {
        for (const auto& [at, value] : bytes) e.block.put(at, static_cast<uint8_t>(value));
        g->drawn(12);
        const auto now = g->read();
        const bool ok = now && now->emitters.size() == 1 && now->kinds.size() == 1 && now->emitters[0].count == 1;
        return std::pair{ok ? now->particles[now->emitters[0].first] : own::Particle{}, ok ? *now->kinds[0] : own::ParticleKind{}};
    };
    CHECK(one({{2219, 6}}).second.look.turn == own::ParticleTurn::None);
    const auto turns = one({{2225, 1}});
    CHECK(turns.first.turn[0] == 1 && turns.first.turn[2] == 3 && turns.second.look.turn == own::ParticleTurn::Zxy);
    e.block.put(1520, 7.0f);
    CHECK(one({}).second.look.stretch == 0);
    const auto still = one({{2522, 1}, {1874, 0}});    // moved by the game itself: a way for each unit of time
    CHECK(still.second.look.stretch == 7 && !still.second.moves && close_to(still.first.velocity[2], 1) && still.first.velocity[0] == 0 && still.first.born == 5);
    CHECK(still.first.momentum == 1);                  // it is in that way
    CHECK(close_to(one({{1874, 2}}).first.velocity[2], 0.5f));
    const auto moved = one({{1874, 1}});               // we move it
    CHECK(moved.second.moves && moved.first.velocity[0] == 3 && moved.first.velocity[2] == 0 && moved.first.momentum == 2);
    // One that faces along its way without a stretch takes the way too, not its speed, also where time stands still.
    for (const int facing : {5, 6})
        for (const float step : {0.5f, 0.0f}) {
            e.emitter.put(76, step);
            for (const int motion : {0, 2}) {
                const own::Particle faces = one({{2522, 0}, {2218, facing}, {1874, motion}}).first;
                CHECK(faces.velocity[0] == 0 && faces.velocity[1] == 0 && close_to(faces.velocity[2], motion == 0 && step > 0 ? 1.0f : 0.5f));
            }
            CHECK(one({{1874, 1}}).first.velocity[0] == 3);
        }
    CHECK(one({{2218, 0}, {1874, 0}}).first.velocity[0] == 3);
    one({{2522, 1}, {1874, 1}});
    e.emitter.put(76, 0.0f);                           // time stands still: the way it had, as fast as it was
    CHECK(close_to(one({{1874, 2}}).first.velocity[2], 5) && close_to(one({{1874, 0}}).first.velocity[2], 10));
    e.velocity[1] = {0, 0, 0, 5};                      // it was only carried along: no longer drawn out, but it faces where it did
    for (const int motion : {0, 2}) {
        const own::Particle faces = one({{2218, 5}, {1874, motion}}).first;
        CHECK(faces.velocity[0] == 0 && faces.velocity[1] == 0 && faces.velocity[2] > 5e-4f && faces.velocity[2] < 2e-3f);
        CHECK(one({{2218, 0}}).first.velocity[2] == 0);
    }
    e.velocity[1] = {3, 4, 0, 5};
    // The other switches.
    using L = own::ParticleLook;
    const L all = one({{2452, 1}, {2453, 1}, {2456, 1}, {2520, 1}, {2521, 1}, {2220, 3}, {2297, 4}}).second.look;
    const uint32_t flags = L::kCornerSoft | L::kCornerAngleFade | L::kFlat | L::kSmallNear | L::kLargeFar | L::kTowardsCamera | L::kSameSize;
    CHECK((all.flags & flags) == flags && !(all.flags & (L::kSoft | L::kAngleFade)) && all.alpha_from == own::ParticleAlpha::OverSharply);
    for (int i = 0; i < 8; ++i) e.block.put(224 + 4 * i, static_cast<float>(i + 1));
    const L even_wave = one({{2532, 1}, {2533, 1}}).second.look;    // the height swings as the width does
    CHECK((even_wave.flags & L::kWaveSize) && even_wave.wave_amount == 1 && even_wave.wave_period == 3);
    CHECK(even_wave.wave_high[0] == 1 && even_wave.wave_high[1] == 3 && even_wave.wave_high[2] == 7 && even_wave.wave_high[3] == 5);
    static int warned;                                 // about a size that swings to nothing: only one that is read from a wrong place does
    warned = 0;
    log_set_sink([](LogLevel, const char* line, void*) { warned += std::strstr(line, "swings to nothing") != nullptr; }, nullptr);
    e.block.put(80, 1);                                // a sine
    e.block.put(224, 0.3f);                            // the width's amount. The height's is all of it, and nobody asks for it
    one({});
    CHECK_EQ(warned, 0);
    one({{2534, 1}});
    CHECK_EQ(warned, 1);
    log_set_sink(nullptr, nullptr);
    e.block.put(80, 0);
    e.block.put(224, 1.0f);
    const L waves = one({{2534, 1}}).second.look;      // and by its own numbers
    CHECK((waves.flags & L::kWaveAlpha) && (waves.flags & L::kWaveSize));
    CHECK(waves.wave_amount == 1 && waves.wave_period == 3 && waves.wave_random == 5 && waves.wave_phase == 7);
    CHECK(waves.wave_high[0] == 2 && waves.wave_high[1] == 4 && waves.wave_high[2] == 8 && waves.wave_high[3] == 6);
    using P = own::ParticlePicture;
    const auto second = [&](std::initializer_list<std::pair<size_t, int>> bytes) { return one(bytes).second.look.picture[1]; };
    const auto alone = [&](std::initializer_list<uint32_t> bytes) {
        for (const uint32_t at : bytes) e.block.put(at, uint8_t{1});
        const L l = one({}).second.look;
        for (const uint32_t at : bytes) e.block.put(at, uint8_t{0});
        return l;
    };
    for (uint32_t k = 0; k < 3; ++k) {                 // each texture says for itself that it is laid on by what the surface mirrors
        const L mirrored = alone({2555 + 32 * k});
        for (uint32_t i = 0; i < 3; ++i) CHECK_EQ(static_cast<bool>(mirrored.picture[i].flags & P::kMirrored), i == k);
        // And that it goes with the particle's size, across or down, but only on a shape.
        CHECK(!(alone({2565 + 32 * k, 2566 + 32 * k}).picture[k].flags & (P::kBySizeX | P::kBySizeY)));
        e.block.put(2248, uint64_t{5});
        const L wide = alone({2565 + 32 * k}), high = alone({2566 + 32 * k});
        e.block.put(2248, ~uint64_t{0});
        for (uint32_t i = 0; i < 3; ++i) {
            CHECK_EQ(wide.picture[i].flags & (P::kBySizeX | P::kBySizeY), i == k ? uint32_t{P::kBySizeX} : 0u);
            CHECK_EQ(high.picture[i].flags & (P::kBySizeX | P::kBySizeY), i == k ? uint32_t{P::kBySizeY} : 0u);
        }
    }
    // What it lies on says which way it turns: a plain square, one that is cut to its picture, or a mesh, also as long as that is not there.
    CHECK(!(second({}).flags & P::kOnShape) && !(second({{2217, 1}}).flags & P::kOnShape));
    e.block.put(2256, uint64_t{5});
    CHECK(second({}).flags & P::kOnShape);
    e.block.put(2256, ~uint64_t{0});
    CHECK(!(second({}).flags & P::kOnShape));
    e.block.put(2248, uint64_t{5});
    CHECK(second({}).flags & P::kOnShape);
    // Each texture has a random cell of its own.
    const L random = one({}).second.look;
    CHECK(close_to(random.picture[0].spread, 7.34549f) && close_to(random.picture[1].spread, 1.23456f) && close_to(random.picture[2].spread, 5.83927f));
}

// A color or an alpha stays as it is, goes from key to key over the life, or is one of its keys, picked by the particle's first random number. The settings
// are made up. What comes out of them was worked out with the game's own programs, not with our formula.
NXTEST(what_their_colors_do) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(1, 1, 10);
    e.random[1] = {0.1f, 0.61f, 0.23f, 0.44f};
    constexpr float kEmitter[2][4] = {{2, 0.5f, 1, 0.5f}, {1, 3, 0.25f, 0.75f}};
    for (int c = 0; c < 2; ++c) e.emitter.put(1056 + 16 * c, std::array<float, 4>{kEmitter[c][0], kEmitter[c][1], kEmitter[c][2], kEmitter[c][3]});
    e.block.put(16 * 59, 4.0f);                        // how strong its colors are
    constexpr Four kFirst[8] = {{0.1f, 0.2f, 0.3f}, {0.5f, 0.25f, 0.75f}, {0.8f, 0.6f, 0.4f}, {0.2f, 0.9f, 0.7f}, {0.3f, 0.3f, 0.9f}, {0.6f, 0.1f, 0.2f}, {0.7f, 0.7f, 0.1f}, {0.9f, 0.4f, 0.5f}};
    constexpr Four kSecond[2] = {{0.15f, 0.35f, 0.55f}, {0.65f, 0.45f, 0.25f}};
    constexpr Four kAlphas[2][4] = {{{0.5f, 0, 0, 0}, {1, 0, 0, 0.25f}, {0.25f, 0, 0, 0.75f}, {0.8f, 0, 0, 1}}, {{0.4f, 0, 0, 0}, {0.9f, 0, 0, 0.5f}, {0.1f, 0, 0, 1}}};
    for (int i = 0; i < 8; ++i) e.block.put(16 * (60 + i), kFirst[i]);
    for (int i = 0; i < 2; ++i) e.block.put(16 * (76 + i), kSecond[i]);
    for (int i = 0; i < 4; ++i) e.block.put(16 * (68 + i), kAlphas[0][i]);
    for (int i = 0; i < 3; ++i) e.block.put(16 * (84 + i), kAlphas[1][i]);
    // kinds, counts: color 0, color 1, alpha 0, alpha 1.
    const auto look = [&](std::array<uint8_t, 4> kinds, std::array<uint32_t, 4> counts) {
        e.block.put(2460, kinds);
        e.block.put(16 * 6, std::array<uint32_t, 4>{counts[0], counts[2], counts[1], counts[3]});
        g->drawn(12);
        const auto p = g->read();
        CHECK(p && p->emitters.size() == 1 && p->kinds.size() == 1);
        return p && p->emitters.size() == 1 && p->kinds.size() == 1 ? std::pair{p->kinds[0]->look, p->emitters[0]} : std::pair{own::ParticleLook{}, own::ParticleEmitter{}};
    };
    using Seen = std::pair<own::ParticleLook, own::ParticleEmitter>;
    const auto color = [&](const Seen& s, int c, float x, float age, std::array<float, 3> game) {
        const auto v = own::projected::value_at(s.first, c, s.first.color[c], age, 10, x);
        for (int i = 0; i < 3; ++i) CHECK(close_to(v[i] * s.first.color_scale * s.second.color[c][i], game[i]));
    };
    const auto alpha = [&](const Seen& s, int c, float x, float age, float game) {
        CHECK(close_to(own::projected::value_at(s.first, 2 + c, s.first.alpha[c], age, 10, x)[0] * s.second.color[c][3], game));
    };
    constexpr std::array<float, 3> kOf[4] = {{0.8f, 0.4f, 1.2f}, {4, 0.5f, 3}, {6.4f, 1.2f, 1.6f}, {1.6f, 1.8f, 2.8f}};   // the first four keys, as they are seen
    // Picked by chance, for the whole life. The alpha does not change, though it is said to have two keys.
    Seen s = look({3, 0, 0, 0}, {4, 0, 2, 0});
    CHECK_EQ(s.first.by_chance, 1u);
    for (const float age : {1.0f, 9.0f}) {
        for (const auto& [x, key] : {std::pair{0.0f, 0}, {0.1f, 0}, {0.2499f, 0}, {0.25f, 1}, {0.6f, 2}, {0.9999f, 3}, {1.0f, 3}}) color(s, 0, x, age, kOf[key]);
        for (const float x : {0.0f, 0.6f}) alpha(s, 0, x, age, 0.25f);
    }
    s = look({3, 0, 0, 0}, {2, 0, 2, 0});
    for (const auto& [x, key] : {std::pair{0.1f, 0}, {0.4f, 0}, {0.7f, 1}, {0.95f, 1}}) color(s, 0, x, 4, kOf[key]);
    s = look({3, 0, 0, 0}, {3, 0, 2, 0});
    for (const auto& [x, key] : {std::pair{0.1f, 0}, {0.4f, 1}, {0.7f, 2}, {0.95f, 2}}) color(s, 0, x, 4, kOf[key]);
    s = look({3, 0, 0, 0}, {8, 0, 2, 0});
    color(s, 0, 0.1f, 4, kOf[0]);
    color(s, 0, 0.4f, 4, kOf[3]);
    color(s, 0, 0.7f, 4, {4.8f, 0.2f, 0.8f});
    color(s, 0, 0.95f, 4, {7.2f, 0.8f, 2});
    // Both colors, each by its own count.
    s = look({3, 3, 2, 0}, {4, 2, 2, 3});
    CHECK_EQ(s.first.by_chance, 3u);
    for (const float age : {2.5f, 8.75f}) {
        color(s, 1, 0.1f, age, {0.6f, 4.2f, 0.55f});
        color(s, 1, 0.6f, age, {2.6f, 5.4f, 0.25f});
        alpha(s, 1, 0.6f, age, 0.3f);
    }
    // Nothing changes.
    s = look({0, 0, 0, 0}, {0, 0, 3, 0});
    CHECK_EQ(s.first.by_chance, 0u);
    for (const float age : {1.0f, 5.0f, 9.0f}) {
        color(s, 0, 0.6f, age, kOf[0]);
        alpha(s, 0, 0.6f, age, 0.25f);
    }
    // One alpha over the life, the other as it is, and both over the life.
    const struct { std::array<uint8_t, 4> kinds; float at[3][2]; } alphas[] = {{{0, 0, 2, 0}, {{0.5f, 0.3f}, {0.3125f, 0.3f}, {0.2625f, 0.3f}}},
                                                                             {{0, 0, 0, 2}, {{0.25f, 0.4875f}, {0.25f, 0.675f}, {0.25f, 0.225f}}},
                                                                             {{0, 0, 2, 2}, {{0.5f, 0.4875f}, {0.3125f, 0.675f}, {0.2625f, 0.225f}}}};
    for (const auto& a : alphas) {
        s = look(a.kinds, {0, 0, 4, 3});
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 2; ++c) alpha(s, c, 0.6f, std::array{2.5f, 5.0f, 8.75f}[i], a.at[i][c]);
    }
    // One that starts again has its keys in that time, from anywhere in it. One that is picked does not look at the time.
    e.block.put(16 * 8, std::array<float, 2>{3, 4});
    e.block.put(16 * 9 + 8, 1.0f);
    s = look({3, 0, 2, 0}, {4, 0, 4, 0});
    color(s, 0, 0.6f, 5, kOf[2]);
    alpha(s, 0, 0.6f, 5, 0.5f * 0.47f);
    // Kinds that no effect has: it does not change.
    s = look({1, 0, 3, 0}, {4, 0, 4, 0});
    CHECK_EQ(s.first.by_chance, 0u);
    color(s, 0, 0.6f, 5, kOf[0]);
    alpha(s, 0, 0.6f, 5, 0.25f);
    // What can be less than nothing: a key that is used, and one color or texture less another.
    const auto takes = [&](uint8_t from, uint32_t keys, std::array<uint8_t, 3> mix) {
        e.block.put(2296, from);
        e.block.put(2298, mix);
        return (look({3, 3, 0, 0}, {keys, keys, 0, 0}).first.more & own::ParticleLook::kTakesLight) != 0;
    };
    CHECK(!takes(3, 2, {0, 0, 0}) && !takes(3, 2, {1, 1, 1}));
    CHECK(!takes(3, 2, {2, 2, 0}));                     // it has no second and third texture
    e.block.put(16 * 61 + 8, -0.5f);
    CHECK(takes(1, 2, {0, 0, 0}) && !takes(1, 1, {0, 0, 0}));
    e.block.put(16 * 61 + 8, 0.75f);
    e.block.put(16 * 77, -0.5f);
    CHECK(takes(3, 2, {0, 0, 0}) && takes(2, 2, {0, 0, 0}) && !takes(1, 2, {0, 0, 0}));
}

// What pulls the particles can point down in the world, however their emitter or they themselves are turned. The numbers are made up. Where the particles end
// was worked out with the game's own programs, not with our formula: turned, stretched, mirrored and flat axes.
NXTEST(pulled_down_in_the_world) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    std::vector<Four> rows[3];
    for (int i = 0; i < 3; ++i) {
        rows[i].resize(4);
        e.emitter.put(264 + 8 * i, rows[i].data());
    }
    e.block.put(1874, uint8_t{1});
    e.live(1, 1, 100);
    e.velocity[1] = {0.5f, 1, -0.25f, 2};
    e.size[1][3] = 0.8f;
    e.emitter.put(68, 7.0f);
    e.emitter.put(76, 1.0f);
    using Matrix = std::array<float, 12>;
    using Place = std::array<float, 3>;
    const auto put = [&](uint32_t at, const Matrix& m) {   // in columns
        for (int row = 0; row < 3; ++row)
            for (int column = 0; column < 4; ++column) e.emitter.put(at + 16 * column + 4 * row, m[4 * row + column]);
    };
    struct Case {
        uint8_t follow;
        Matrix first, second, birth;
        Place pull;
        Place game;
        float drag = 0.9f;
        uint8_t world = 1;
    };
    constexpr Matrix kOne = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, kTilt = {1, 0, 0, 0, 0, 0, -1, 0, 0, 1, 0, 0}, kTiltLong = {2, 0, 0, 10, 0, 0, -0.5f, 20, 0, 1, 0, 30},
                     kTurn = {0.8660254f, -0.5f, 0, 0, 0.5f, 0.8660254f, 0, 0, 0, 0, 1, 0}, kTurnLong = {0.8660254f, -0.5f, 0, 0, 1, 1.7320508f, 0, 0, 0, 0, 1, 0},
                     kAway = {0.8660254f, -0.5f, 0, -5, 0.5f, 0.8660254f, 0, 0, 0, 0, 1, 7}, kFlat = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0}, kFlatLong = {2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0},
                     kFold = {1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0}, kMirror = {1, 0, 0, 0, 0, 0, -1, 0, 0, -1, 0, 0};
    constexpr Place kDown = {0, -1, 0}, kAcross = {1, -2, 3}, kBack = {0, 0, -1};
    const Case cases[] = {
        {0, kTiltLong, kTilt, kOne, kDown, {15.27608f, 18.46421f, 35.27608f}},
        {0, kOne, kTilt, kOne, kDown, {2.63804f, 5.27608f, 3.07158f}},
        {0, kTiltLong, kTilt, kOne, kDown, {16, 18.5f, 36}, 1},
        {0, kTiltLong, kTilt, kOne, kDown, {15.27608f, 18.90951f, 34.38548f}, 0.9f, 0},   // not in the world: along its axes
        {1, kAway, kTurn, kTiltLong, kDown, {15.27608f, 18.46421f, 35.27608f}},           // by its own axes, wherever its emitter is now
        {2, kAway, kTurn, kTiltLong, kDown, {0.27608f, -1.53579f, 12.27608f}},
        {0, kTurnLong, kTurn, kOne, kDown, {-0.35343f, 9.99528f, 2.18098f}},              // stretched above the turn: the emitter's two matrices differ
        {1, kOne, kOne, kTurnLong, kDown, {-0.50863f, 9.62120f, 2.18098f}},
        {1, kOne, kOne, kFlatLong, kAcross, {7.05728f, 3.49488f, 0}},
        {1, kOne, kOne, kFold, kAcross, {3.52864f, 0, 7.94788f}},
        {0, kOne, kFlat, kOne, kAcross, {3.52864f, 3.49488f, 2.18098f}},
        {0, kOne, kFold, kOne, kAcross, {3.52864f, 5.27608f, 2.18098f}},
        {0, kMirror, kTilt, kOne, kBack, {2.63804f, -2.18098f, -4.38548f}},
        {1, kOne, kOne, kMirror, kBack, {2.63804f, -2.18098f, -6.16668f}},
    };
    for (const Case& c : cases) {
        e.block.put(1875, c.follow);
        e.block.put(2033, c.world);
        e.block.put(16 * 11, std::array<float, 4>{c.pull[0], c.pull[1], c.pull[2], 0.1f});
        e.block.put(16 * 12, c.drag);
        put(832, c.first);
        put(896, c.second);
        for (int row = 0; row < 3; ++row) std::copy_n(c.birth.data() + 4 * row, 4, rows[row][1].data());
        g->drawn(12);
        const auto p = g->read();
        REQUIRE(p && p->emitters.size() == 1 && p->kinds.size() == 1 && p->emitters[0].count == 1);
        const own::ParticleKind& kind = *p->kinds[0];
        const own::ParticleEmitter& to = p->emitters[0];
        const own::Particle& one = p->particles[to.first];
        REQUIRE((one.axes != own::kNoAxes) == (c.follow != 0) && (!c.follow || one.axes < p->axes.size()));
        const own::ParticleAxes* born = c.follow ? &p->axes[one.axes] : nullptr;
        const own::ParticleAxes& m = born ? *born : to.axes;
        float at[3];
        REQUIRE(own::place_of(kind, to, one, born, own::Way(kind.drag), at));
        for (int i = 0; i < 3; ++i) {
            const float is = m[4 * i] * at[0] + m[4 * i + 1] * at[1] + m[4 * i + 2] * at[2] + m[4 * i + 3];
            CHECK(std::abs(is - c.game[i]) < 1e-4f * std::max(1.0f, std::abs(c.game[i])));
        }
    }
    // The other ways of moving have it from elsewhere.
    e.block.put(1874, uint8_t{0});
    g->drawn(12);
    const auto still = g->read();
    REQUIRE(still && still->kinds.size() == 1);
    CHECK(!still->kinds[0]->world_pull);
    // A turn that is no number is not read.
    e.block.put(1874, uint8_t{1});
    e.block.put(1875, uint8_t{0});
    CHECK_EQ(g->drawn(12), size_t{1});
    e.emitter.put(896, std::numeric_limits<float>::quiet_NaN());
    const auto bad = g->read();
    CHECK(!bad || bad->emitters.empty());
}

NXTEST(only_for_the_view_that_is_drawn) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    for (int i = 0; i < 2; ++i) g->add(4).live(0, 1);
    Emitter& e = *g->emitters[0];
    Emitter kid(4);
    kid.live(0, 10);
    e.emitter.put(4, uint8_t{1});
    e.emitter.put(1088, kid.emitter.bytes.data());
    e.resource.put(136, uint32_t{1});
    CHECK_EQ(g->drawn(), size_t{3});
    g->drawn_view.put(0, uint32_t{1});
    CHECK_EQ(g->drawn(), size_t{3});
    e.emitter.put(64, uint32_t{2});                    // a parent for another view. What it sets free has its own
    CHECK_EQ(g->drawn(), size_t{2});
    kid.emitter.put(64, uint32_t{2});
    CHECK_EQ(g->drawn(), size_t{1});
    g->drawn_view.put(0, uint32_t{2});                 // now the other view is drawn: both, and the second emitter, which is for all
    CHECK_EQ(g->drawn(), size_t{3});
    g->set.put(72, uint32_t{1});                       // the whole set is for the first
    CHECK_EQ(g->drawn(), size_t{0});
    g->set.put(72, uint32_t{3});
    CHECK_EQ(g->drawn(), size_t{3});
    // Each emitter is drawn in the pass of its own stage. 3 are the marks, up to 4 is the scene.
    for (const uint32_t stage : {5u, 15u, 16u, 31u, 32u, ~0u}) {
        kid.emitter.put(1024, stage);
        CHECK_EQ(g->drawn(), size_t{2});
    }
    kid.emitter.put(1024, uint32_t{4});
    CHECK_EQ(g->drawn(), size_t{3});
    g->set.put(560, uint32_t{1u << 16});               // a set of the menus
    CHECK_EQ(g->drawn(), size_t{0});
    g->set.put(560, uint32_t{0x2001f});
    g->manager.put(313, uint8_t{1});                   // no effects at all
    CHECK_EQ(g->drawn(), size_t{0});
    g->manager.put(313, uint8_t{0});
    g->system.put(8, int32_t{0});                      // no view
    CHECK_EQ(g->drawn(), size_t{0});
    g->system.put(8, int32_t{1});
    // Which groups the view shows cannot be read: that is told. It is not when there are none.
    const auto left_out = [&] {
        const auto p = g->read();
        CHECK(p && p->emitters.empty());
        return p ? p->left_out : 999;
    };
    constexpr Addr kNowhere = 0x40;
    g->group.put(8, kNowhere);
    CHECK_EQ(left_out(), 1u);
    g->group.put(8, Addr{0});
    CHECK_EQ(left_out(), 0u);
    g->group.put(8, g->scene.bytes.data());
    g->groups[0] = 0;
    CHECK_EQ(left_out(), 0u);
    g->groups[0] = kNowhere;
    CHECK_EQ(left_out(), 1u);
    g->groups[0] = g->group.at();
    g->manager.put(296, kNowhere);
    CHECK_EQ(left_out(), 1u);
    g->manager.put(296, g->list_ends.bytes.data() + 24);
    g->list_ends.put(0, kNowhere);                     // the list itself
    g->list_ends.put(8, kNowhere + 8);
    CHECK_EQ(left_out(), 1u);
    g->list_ends.put(0, g->groups.data());
    g->list_ends.put(8, g->groups.data() + 1);
    g->argument.put(128, kNowhere);
    CHECK_EQ(left_out(), 1u);
    g->argument.put(128, Addr{0});
    CHECK_EQ(left_out(), 0u);
    g->argument.put(128, g->view.bytes.data());
    CHECK(g->drawn() == 3 && g->read()->left_out == 0);
}

NXTEST(what_particles_set_free) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    std::vector<std::unique_ptr<Emitter>> kids;
    for (int i = 0; i < 4; ++i) {
        kids.push_back(std::make_unique<Emitter>(4));
        kids[i]->live(0, 10.0f + i);
    }
    // Two of one kind, one of a kind that is drawn first, and one that belongs to a child.
    e.emitter.put(1088, kids[0]->emitter.bytes.data());
    kids[0]->emitter.put(128, kids[1]->emitter.bytes.data());
    e.emitter.put(1096, kids[2]->emitter.bytes.data());
    kids[2]->block.put(2017, uint8_t{1});
    kids[0]->emitter.put(4, uint8_t{1});
    kids[0]->emitter.put(1088, kids[3]->emitter.bytes.data());
    kids[0]->resource.put(136, uint32_t{1});
    e.resource.put(136, uint32_t{2});
    CHECK_EQ(g->drawn(), size_t{1});                   // the parent says that there are none
    e.emitter.put(4, uint8_t{1});
    const auto places = [&] {
        std::vector<float> to;
        if (const auto p = g->read())
            for (const auto& one : p->emitters) to.push_back(p->particles[one.first].place[0]);
        return to;
    };
    CHECK(places() == std::vector<float>({12, 1, 10, 11}));
    e.block.put(1872, uint8_t{0});                     // a hidden parent still shows them
    CHECK(places() == std::vector<float>({12, 10, 11}));
    kids[1]->emitter.put(2, uint8_t{0});
    CHECK(places() == std::vector<float>({12, 10}));
    e.resource.put(136, uint32_t{1});
    CHECK(places() == std::vector<float>({10}));
    kids[1]->emitter.put(128, e.emitter.bytes.data()); // a list that leads back
    CHECK(places() == std::vector<float>({10}));
    e.emitter.put(1088, uint64_t{8});
    CHECK_EQ(g->drawn(), size_t{0});
}

NXTEST(waits_for_what_is_loading) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.resource.put(72, uint64_t{100});
    CHECK_EQ(g->drawn(2), size_t{0});
    const Texture t(100, 0x1000);
    g->loaded(t);
    CHECK_EQ(g->drawn(16), size_t{1});
    const auto p = g->read();
    CHECK(p->kinds[0]->map[0] == (nvn::be::make_texture_handle(100, 0) | uint64_t{own::texture_tag(0x1000)} << 32));
    // It is looked for less and less often, but another one at the same place starts from the beginning: one that asks for another texture, or comes after a while.
    const auto waits_long = [&] {
        e.resource.put(72, uint64_t{101});
        CHECK_EQ(g->drawn(110), size_t{0});            // looked for after 15, 30 and 60 reads, next after 120
    };
    waits_long();
    e.resource.put(72, uint64_t{102});
    CHECK_EQ(g->drawn(), size_t{0});
    const Texture second(102, 0x2000), third(101, 0x3000);
    g->loaded(second);
    CHECK_EQ(g->drawn(16), size_t{1});
    waits_long();
    g->set.put(336, uint64_t{0});
    CHECK_EQ(g->drawn(2), size_t{0});
    g->set.put(336, e.emitter.bytes.data());
    CHECK_EQ(g->drawn(), size_t{0});
    g->loaded(third);
    CHECK_EQ(g->drawn(16), size_t{1});
    // One that says it has bands but not what they are like is not drawn as single particles.
    Emitter& trail = g->add(4);
    trail.live(0, 1);
    trail.resource.put(816, int32_t{2});
    CHECK_EQ(g->drawn(), size_t{1});
}

// An emitter with bands of five points at most, in two buffers.
struct Bands {
    static constexpr uint32_t kRoom = 10, kPlaces = 3;
    Emitter& e;
    Object<32 + 132> settings;
    Object<64> made;
    Object<160> band[kPlaces];
    std::array<std::array<Addr, 4>, kPlaces> rows = {};
    std::vector<std::array<float, 20>> vertices[2];
    int kind;
    Bands(Emitter& emitter, int k) : e(emitter), kind(k) {
        settings.put(0, std::array<char, 4>{'E', 'P', '0', static_cast<char>('0' + k)});
        const size_t alpha = 32 + (k == 1 ? 24 : k == 2 ? 28 : 32);
        settings.put(alpha, std::array<float, 2>{1, 0.25f});
        settings.put(32 + 92, std::array<float, 2>{0.5f, 2});
        settings.put(32 + 8, int32_t{1});
        e.resource.put(816, int32_t{k});
        e.resource.put(824, settings.bytes.data() + 32);
        e.emitter.put(1048, made.bytes.data());
        e.emitter.put(176, rows.data());
        e.emitter.put(560, kPlaces);
        for (uint32_t i = 0; i < kPlaces; ++i) rows[i][3] = band[i].at();
        for (int b = 0; b < 2; ++b) {
            vertices[b].resize(kRoom * kPlaces);
            e.emitter.put(1960 + 0x50 + 8 * b, vertices[b].data());
            for (size_t v = 0; v < vertices[b].size(); ++v) {
                auto& f = vertices[b][v];
                for (size_t i = 0; i < 20; ++i) f[i] = static_cast<float>(1000 * b + 20 * (v / 2) + i);
                f[3] = v % 2 ? -3.0f : 3.0f;           // the width
            }
        }
        made.put(k == 1 ? 32 : 16, uint8_t{1});
        made.put(k == 1 ? 40 : 56, uint32_t{1});       // the second buffer
        if (k == 1) {
            made.put(36, uint32_t{6});
            made.put(16, std::array<float, 4>{0.1f, 0.2f, 0.3f, 0.4f});
        }
        if (k == 1) made.put(32, uint8_t{1});
        else {
            made.put(32, kRoom);
            made.put(40, kPlaces);
        }
    }
    void live(uint32_t i, uint32_t count, uint32_t place, bool used = true) {
        band[i].put(0, std::array<float, 8>{1, 2, 3, 0.5f, 4, 5, 6, 0.75f});
        band[i].put(112, int32_t{3});
        band[i].put(120, count);
        band[i].put(kind == 3 ? 124 : 116, place);
        band[i].put(kind == 3 ? 128 : 124, std::array<float, 2>{7, 9});
        band[i].put(kind == 3 ? 144 : 132, uint8_t{used});
    }
};

NXTEST(reads_bands) {
    using F = own::BandFacing;
    for (const int kind : {2, 3}) {
        auto g = std::make_unique<Game>();
        REQUIRE(g->ok);
        auto b = std::make_unique<Bands>(g->add(4), kind);
        b->live(0, 6, 2);
        b->live(1, 2, 1);                              // too short
        CHECK_EQ(g->drawn(), size_t{1});               // though it has no particle
        auto p = g->read();
        REQUIRE(p && p->bands.size() == 1 && p->band_points.size() == 3 && p->emitters[0].bands == 1 && p->emitters[0].count == 0);
        const own::ParticleBand& band = p->bands[0];
        CHECK(band.count == 3 && band.color[0][3] == 0.5f && band.color[1][0] == 4 && band.age == 7 && band.life == 9);
        const own::BandPoint& at = p->band_points[1];  // point 11 of the second buffer: 1220 and what follows
        CHECK(at.place[0] == 1220 && at.width == 3 && at.way[0] == 1224 && at.side[0] == 1228);
        CHECK(at.number == (kind == 3 ? 1227 : 1231) && at.along[1] == (kind == 3 ? 1233 : 1227));
        CHECK_EQ(band.axis[0], kind == 3 ? 1216.0f : 1208.0f);
        const own::BandLook& l = p->kinds[0]->band;
        CHECK(l.facing == (kind == 3 ? F::Eye : F::Picture) && l.cross && l.alpha[1] == 0.25f && l.width[1] == (kind == 3 ? 2 : 1));
        // One whose particle is gone is in a list of its own, and its row is free.
        b->live(1, 4, 0, false);
        CHECK_EQ(g->read()->bands.size(), size_t{1});
        b->made.put(24, b->band[1].bytes.data());
        CHECK_EQ(g->read()->bands.size(), size_t{2});
        b->band[1].put(104, b->band[1].bytes.data());  // a list that leads back
        CHECK_EQ(g->drawn(), size_t{0});
        b->band[1].put(104, uint64_t{0});
        // Numbers that lead out of the buffer, and a place that is none.
        b->live(0, 12, 0);
        CHECK_EQ(g->drawn(), size_t{0});
        b->live(0, 6, 3);
        CHECK_EQ(g->drawn(), size_t{0});
        b->live(0, 6, 2);
        // What the game does not write for this kind of band is left from something else.
        for (auto& f : b->vertices[1])
            for (const int i : kind == 3 ? std::vector<int>{11, 15} : std::vector<int>{12, 13, 14, 15}) f[i] = i % 2 ? std::numeric_limits<float>::quiet_NaN() : 3e38f;
        p = g->read();
        REQUIRE(p && p->bands.size() == 2 && p->band_points.size() == 5);
        CHECK(p->band_points[1].place[0] == 1220 && p->band_points[1].number == (kind == 3 ? 1227 : 1231) && p->band_points[1].along[1] == (kind == 3 ? 1233 : 1227));
        b->vertices[1][22][4] = std::numeric_limits<float>::quiet_NaN();
        p = g->read();
        CHECK(p && p->bands.size() == 1 && p->band_points.size() == 2);
        b->made.put(56, uint32_t{3});
        CHECK_EQ(g->drawn(), size_t{0});
        b->made.put(16, uint8_t{0});                   // no vertices yet
        CHECK_EQ(g->drawn(), size_t{0});
        g = std::make_unique<Game>();                  // no way to face that we know
        b = std::make_unique<Bands>(g->add(4), kind);
        b->live(0, 6, 2);
        b->settings.put(32, uint32_t{9});
        CHECK_EQ(g->drawn(), size_t{0});
        b->settings.put(32, uint32_t{0});              // it comes later
        CHECK_EQ(g->drawn(16), size_t{1});
    }
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    auto b = std::make_unique<Bands>(g->add(4), 1);
    b->e.live(0, 1);
    b->e.block.put(2232, int32_t{30});
    const auto p = g->read();
    REQUIRE(p && p->bands.size() == 1 && p->emitters[0].count == 0);
    CHECK(p->bands[0].count == 3 && p->bands[0].age == 10 && p->bands[0].life == 30 && p->bands[0].random[2] == 0.3f && p->bands[0].color[0][0] == 1);
}

NXTEST(what_marks_do) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    constexpr float kBad = std::numeric_limits<float>::quiet_NaN();
    Object<64> material;
    e.resource.put(768, material.bytes.data());
    e.block.put(2340, uint32_t{6});
    using Mark = own::ParticleMark;
    // A kind is read again after a change of its settings.
    const auto read = [&](uint32_t bits, std::array<float, 11> numbers) -> std::optional<Mark> {
        material.put(0, numbers);
        e.block.put(2340, uint32_t{0});
        g->drawn(12);
        e.block.put(2340, uint32_t{6});
        e.block.put(2344, bits);
        g->drawn(12);
        const auto p = g->read();
        if (!p || p->marks.size() != 1 || p->kinds.size() != 1 || !p->kinds[0]) return {};
        return p->kinds[0]->mark;
    };
    const auto all = read(0x1b, {1, 0.5f, 0.25f, 7, 0.2f, 0.125f, 0.75f, 0.9f, 0.02f, 16, 1});
    REQUIRE(all.has_value());
    CHECK_EQ(all->bits, uint32_t{Mark::kNormalMap | Mark::kSlope | Mark::kNormalAdds | Mark::kRelief});
    CHECK(all->glow[0] == 1 && all->glow[1] == 0.5f && all->glow[2] == 0.25f && all->glow_strength == 7);
    CHECK(all->slope == 0.2f && all->metal == 0.125f && all->smoothness == 0.75f && all->normal == 0.9f);
    CHECK(all->relief == 0.02f && all->relief_steps[0] == 16 && all->relief_steps[1] == 1);
    // What no bit asks for can be anything, and what one asks for has to be a number.
    const auto plain = read(Mark::kGlowAsShown, {0, 0, 0, -1, kBad, 0, 0, kBad, kBad, kBad, kBad});
    CHECK(plain && plain->bits == Mark::kGlowAsShown && plain->glow_strength == -1 && plain->slope == 0 && plain->normal == 0 && plain->relief == 0 && plain->relief_steps[1] == 0);
    CHECK(!read(Mark::kSlope, {0, 0, 0, 0, kBad, 0, 0, 0, 0, 0, 0}) && !read(Mark::kNormalMap, {0, 0, 0, 0, 0, 0, 0, kBad, 0, 0, 0}));
    CHECK(!read(Mark::kRelief, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, kBad}) && !read(0, {kBad, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}));
    // Others have none.
    e.block.put(2340, uint32_t{0});
    g->drawn(12);
    const auto p = g->read();
    CHECK(p && p->kinds.size() == 1 && p->kinds[0]->mark.bits == 0);
}

// The numbers of a mark can change while all of its settings stay, and the next read has the new ones.
NXTEST(marks_whose_numbers_change) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    Object<64> material, other;
    e.resource.put(768, material.bytes.data());
    e.block.put(2340, uint32_t{6});
    e.block.put(2344, uint32_t{own::ParticleMark::kSlope});
    const auto kind = [&]() -> std::shared_ptr<const own::ParticleKind> {
        const auto p = g->read();
        return p && p->marks.size() == 1 && p->kinds.size() == 1 ? p->kinds[0] : nullptr;
    };
    material.put(0, std::array<float, 6>{1, 0, 0, 2, 0.25f, 0.5f});
    const auto first = kind();
    REQUIRE(first != nullptr);
    CHECK(first->mark.glow[0] == 1 && first->mark.glow_strength == 2 && first->mark.slope == 0.25f && first->mark.metal == 0.5f);
    CHECK(kind() == first);                            // nothing changed: the same one
    material.put(28, 9.0f);                            // what no bit asks for does not count
    CHECK(kind() == first);
    // Other numbers at their place, one after another.
    material.put(12, 3.0f);
    const auto second = kind();
    REQUIRE(second != nullptr);
    CHECK(second->mark.glow_strength == 3 && second->mark.slope == 0.25f && first->mark.glow_strength == 2);
    material.put(16, 0.75f);
    const auto third = kind();
    REQUIRE(third != nullptr);
    CHECK(third->mark.slope == 0.75f);
    // Others at another place. The first ones stay as they are.
    other.put(0, std::array<float, 6>{0, 1, 0, 5, -0.5f, 0});
    e.resource.put(768, other.bytes.data());
    const auto fourth = kind();
    REQUIRE(fourth != nullptr);
    CHECK(fourth->mark.glow[0] == 0 && fourth->mark.glow[1] == 1 && fourth->mark.glow_strength == 5 && fourth->mark.slope == -0.5f);
    // The same numbers at another place are no change.
    material = other;
    e.resource.put(768, material.bytes.data());
    CHECK(kind() == fourth);
    e.resource.put(768, other.bytes.data());
    // One that is no number any more leaves it out, until it is one again.
    other.put(16, std::numeric_limits<float>::quiet_NaN());
    CHECK(!kind());
    other.put(16, 0.5f);
    const auto fifth = kind();
    CHECK(fifth && fifth->mark.slope == 0.5f);
}

// The same for the other looks that have numbers of their own: the next read shows a new one. One that the look does not ask for makes no new kind.
NXTEST(looks_whose_numbers_change) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    const Texture t[3] = {{100, 0x1000}, {101, 0x2000}, {102, 0x3000}};
    for (uint32_t i = 0; i < 3; ++i) {
        g->loaded(t[i]);
        e.resource.put(72 + 8 * i, uint64_t{100} + i);
    }
    e.block.put(2296, uint8_t{0});
    Object<64> material;
    e.resource.put(768, material.bytes.data());
    using Look = own::ParticleLook;
    const auto kind = [&]() -> std::shared_ptr<const own::ParticleKind> {
        const auto p = g->read();
        return p && p->kinds.size() == 1 ? p->kinds[0] : nullptr;
    };
    // Each number that a look asks for, where it is seen, and one that the look does not ask for.
    struct Case { uint32_t custom, bits, number; float (*seen)(const Look&); uint32_t unasked; };
    const Case cases[] = {
        {3, 0, 0, [](const Look& l) { return l.tint[0]; }, 8},          {3, 0, 2, [](const Look& l) { return l.tint[2]; }, 9},
        {3, 0, 3, [](const Look& l) { return l.metal; }, 12},           {3, 0, 4, [](const Look& l) { return 1 - l.roughness; }, 14},
        {3, 0, 5, [](const Look& l) { return l.through; }, 8},          {3, 0, 7, [](const Look& l) { return l.through_bend; }, 8},
        {3, 16, 8, [](const Look& l) { return l.shadow; }, 9},          {3, 0x400, 14, [](const Look& l) { return l.near_side; }, 8},
        {3, 0x400, 13, [](const Look& l) { return l.near_from; }, 8},   {1, 0x80, 9, [](const Look& l) { return l.near_from; }, 0},
        {3, 64, 9, [](const Look& l) { return l.flow_speed; }, 8},      {3, 64, 12, [](const Look& l) { return l.flow_shape; }, 14},
        {2, 0, 4, [](const Look& l) { return l.flow; }, 5},             {2, 271, 5, [](const Look& l) { return l.metal; }, 0},
        {2, 271, 9, [](const Look& l) { return l.through_bend; }, 10},  {1, 4, 0, [](const Look& l) { return l.tint[0]; }, 9},
        {1, 4, 5, [](const Look& l) { return l.low[2]; }, 6},           {1, 0x80, 9, [](const Look& l) { return l.near_side; }, 0},
    };
    for (const Case& c : cases) {
        std::array<float, 15> numbers;
        numbers.fill(0.25f);
        material.put(0, numbers);
        e.block.put(2340, c.custom);
        e.block.put(2344, c.bits);
        for (int i = 0; i < 12; ++i) g->read();                         // the settings are compared in parts
        const auto first = kind();
        REQUIRE(first != nullptr);
        CHECK(c.seen(first->look) == 0.25f);
        material.put(4 * c.unasked, std::numeric_limits<float>::quiet_NaN());
        CHECK(kind() == first);
        material.put(4 * c.number, 0.5f);
        const auto second = kind();
        REQUIRE(second != nullptr);
        CHECK(c.seen(second->look) == 0.5f && c.seen(first->look) == 0.25f);
        CHECK(kind() == second);
        // Others at another place, and one that is no number.
        Object<64> other = material;
        other.put(4 * c.number, 0.75f);
        e.resource.put(768, other.bytes.data());
        const auto third = kind();
        CHECK(third && c.seen(third->look) == 0.75f);
        other.put(4 * c.number, std::numeric_limits<float>::infinity());
        CHECK(!kind());
        e.resource.put(768, material.bytes.data());
        const auto last = kind();
        CHECK(last && c.seen(last->look) == 0.5f);
    }
    // One that has none makes no new kind, whatever is there.
    for (const uint32_t custom : {0u, 1u}) {
        e.block.put(2340, custom);
        e.block.put(2344, uint32_t{0});
        for (int i = 0; i < 12; ++i) g->read();
        const auto plain = kind();
        material.put(0, std::numeric_limits<float>::quiet_NaN());
        CHECK(plain && kind() == plain);
    }
}

// The formula for the way gives no number for a drag below 0. Where a step moves them it does.
NXTEST(slowed_by_less_than_nothing) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(1874, uint8_t{1});
    for (const float drag : {1.0f, 0.0f, 0.9f, 1.56f}) {
        e.block.put(192, drag);
        CHECK_EQ(g->drawn(12), size_t{1});
        const auto p = g->read();
        CHECK(p && p->kinds.size() == 1 && p->kinds[0]->drag == drag);
    }
    for (const float drag : {-1.0f, -0.5f}) {
        e.block.put(192, drag);
        CHECK_EQ(g->drawn(12), size_t{0});
    }
    e.block.put(1874, uint8_t{0});
    CHECK_EQ(g->drawn(12), size_t{1});
}

// What a square is cut to: four corners of 64 bytes, in any order. All of the square where the game has none, not yet or nothing that we know.
NXTEST(what_a_square_is_cut_to) {
    using Cut = std::array<float, 4>;
    const Cut whole = {-0.5f, -0.5f, 0.5f, 0.5f}, small = {-0.25f, -0.5f, 0.5f, 0.125f};
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    Object<152> shape;
    Object<256> corners;
    const auto lies = [&](uint32_t i, float x, float y) { corners.put(64 * i, std::array<float, 4>{x, y, 0, 1}); };
    shape.put(12, uint32_t{4});                        // kinds of value
    shape.put(16, uint32_t{4});                        // corners
    shape.put(32, uint64_t{64});
    shape.put(56, corners.bytes.data());
    lies(0, -0.25f, -0.5f);
    lies(1, -0.25f, 0.125f);
    lies(2, 0.5f, 0.125f);
    lies(3, 0.5f, -0.5f);
    const auto now = [&] {
        const auto p = g->read();
        Cut cut = {};
        if (p && p->kinds.size() == 1 && p->emitters.size() == 1 && p->emitters[0].mesh == own::kSquareParticle && p->meshes.empty()) std::copy_n(p->kinds[0]->look.cut, 4, cut.begin());
        return cut;
    };
    CHECK(now() == whole);
    e.block.put(2256, uint64_t{5});
    CHECK(now() == whole);                             // not there yet
    e.resource.put(120, shape.bytes.data());
    CHECK(now() == small);
    e.resource.put(120, uint64_t{0});
    CHECK(now() == whole);                             // and it goes again
    const auto again = [&] {                           // the same shape is not read twice, so it goes in between
        e.resource.put(120, uint64_t{0});
        now();
        e.resource.put(120, shape.bytes.data());
        return now();
    };
    CHECK(again() == small);
    shape.put(16, uint32_t{5});
    CHECK(again() == whole);
    shape.put(16, uint32_t{4});
    shape.put(32, uint64_t{48});
    CHECK(again() == whole);
    shape.put(32, uint64_t{64});
    for (const float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), 1e9f}) {
        lies(2, bad, 0.125f);
        CHECK(again() == whole);
    }
    lies(2, -0.25f, 0.125f);
    lies(3, -0.25f, -0.5f);
    CHECK(again() == whole);                           // without a width
    lies(2, 0.5f, 0.125f);
    lies(3, 0.5f, -0.5f);
    CHECK(again() == small);
    e.block.put(2256, kNoId);
    CHECK(now() == whole);                             // it asks for none, whatever is there
}

// What a texture lies on can change under the same addresses, and the next read knows it.
NXTEST(what_a_texture_lies_on) {
    using P = own::ParticlePicture;
    for (const int kind : {1, 2, 3}) {
        auto g = std::make_unique<Game>();
        REQUIRE(g->ok);
        Emitter& e = g->add(4);
        e.live(0, 1);
        e.block.put(2232, int32_t{30});
        e.block.put(80, 1u << 4 | 1u << 25);           // its cells fit its life. The other bit is for those that go round
        e.block.put(272, std::array<float, 2>{4, 7});
        e.block.put(704, std::array<float, 4>{0.25f, 0.5f, 3, 4});
        const auto now = [&] {
            const auto p = g->read();
            return p && p->kinds.size() == 1 ? p->kinds[0]->look.picture[0] : P{};
        };
        P one = now();
        CHECK(one.flags == (P::kFit | P::kRandomStart) && one.period == 7 && one.shift_speed[0] == 0.25f);
        for (const size_t at : {2248, 2256}) {
            e.block.put(at, uint64_t{5});
            CHECK(now().flags & P::kOnShape);
            e.block.put(at, kNoId);
            CHECK(!(now().flags & P::kOnShape));
        }
        for (const bool shape : {false, true}) {       // a band is none, whatever else its settings name
            e.block.put(2256, shape ? uint64_t{5} : kNoId);
            CHECK_EQ(static_cast<bool>(now().flags & P::kOnShape), shape);
            auto b = std::make_unique<Bands>(e, kind);
            if (kind != 1) b->live(0, 6, 2);
            one = now();
            CHECK(one.flags == P::kLoop && one.patterns == 4 && one.period == 25);
            CHECK(one.shift_speed[0] == -0.25f && one.shift_speed[1] == 0.5f && one.shift[0] == 3 && one.shift[1] == 4);
            e.resource.put(816, int32_t{0});
            CHECK(now().flags == (P::kFit | P::kRandomStart | (shape ? P::kOnShape : 0)));
        }
    }
}

NXTEST(how_they_reflect_light) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    Object<64> material;
    material.put(0, std::array<float, 8>{1, 0.5f, 0.25f, 0.5f, 0, 0.8f, 2, 0.75f});
    e.resource.put(768, material.bytes.data());
    e.block.put(2344, uint32_t{1});
    auto p = g->read();
    REQUIRE(p && p->kinds.size() == 1);
    CHECK_EQ(p->kinds[0]->look.flags & (own::ParticleLook::kLit | own::ParticleLook::kNormalMap), 0u);   // it shines by itself
    e.block.put(2340, uint32_t{3});
    for (int i = 0; i < 12; ++i) p = g->read();
    REQUIRE(p && p->kinds.size() == 1);
    const own::ParticleLook& l = p->kinds[0]->look;
    CHECK((l.flags & own::ParticleLook::kLit) && (l.flags & own::ParticleLook::kNormalMap));
    CHECK(l.tint[0] == 1 && l.tint[1] == 0.5f && l.tint[2] == 0.25f && l.metal == 0.5f && l.roughness == 1 && l.shadow == 1);
    using Look = own::ParticleLook;
    CHECK_EQ(l.more, uint32_t{Look::kMirrorsSun | Look::kMirrorsAround});
    CHECK(l.through == 0.8f && l.through_power == 2 && l.through_bend == 0.75f);
    CHECK(!(l.flags & own::ParticleLook::kNearSide));
    // Which light it takes.
    const auto light = [&](uint32_t bits) {
        e.block.put(2344, bits);
        for (int i = 0; i < 12; ++i) p = g->read();
        CHECK(p && p->kinds.size() == 1);
        return p && p->kinds.size() == 1 ? p->kinds[0]->look : Look{};
    };
    material.put(16, 0.75f);
    material.put(32, 0.5f);
    CHECK_EQ(light(2).more, uint32_t{Look::kMirrorsAround});
    CHECK_EQ(light(4).more, uint32_t{Look::kMirrorsSun});
    CHECK_EQ(light(6 | 8).more, 0u);                                  // nothing without 16
    CHECK_EQ(light(6 | 24).more, uint32_t{Look::kSunShadow | Look::kShadowTwice});
    CHECK_EQ(light(6 | 32).more, uint32_t{Look::kRooms});
    CHECK_EQ(light(6 | 128).more, uint32_t{Look::kLamps});
    // An even sun: nothing else but what is around, whatever else is asked for.
    const own::ParticleLook even = light(0x200 | 0x80 | 0x20 | 0x10 | 8);
    CHECK_EQ(even.more, uint32_t{Look::kEvenSun | Look::kRooms});
    CHECK(even.through == 0 && (even.flags & Look::kLit));
    CHECK_EQ(light(0x200).more, uint32_t{Look::kEvenSun});
    CHECK_EQ(light(6 | 0x100).more, uint32_t{Look::kFog});
    CHECK_EQ(light(6 | 0x800).more, uint32_t{Look::kOnLand});
    CHECK_EQ(light(0x300).more, uint32_t{Look::kEvenSun | Look::kFog});
    CHECK(light(6 | 16).shadow == 0.5f && light(6).shadow == 1 && light(6).roughness == 0.25f);
    // Where the first texture moves the second, the last one has the normals.
    e.block.put(2312, uint8_t{2});
    constexpr uint32_t kThree = Look::kLit | Look::kNormalMap | Look::kDistort;
    CHECK_EQ(light(1).flags & kThree, kThree);
    CHECK_EQ(light(6).flags & kThree, uint32_t{Look::kLit | Look::kDistort});
    e.block.put(2312, uint8_t{0});
    material.put(16, 1.0f);
    CHECK(light(6 | 32).roughness == 0.045f);
    material.put(52, 30.0f);
    material.put(56, 1.5f);
    e.block.put(2344, uint32_t{0x401});
    for (int i = 0; i < 12; ++i) p = g->read();
    REQUIRE(p && p->kinds.size() == 1);
    CHECK((p->kinds[0]->look.flags & own::ParticleLook::kNearSide) && p->kinds[0]->look.near_side == 1.5f && p->kinds[0]->look.near_from == 30);
    e.block.put(2340, uint32_t{0});
    CHECK_EQ(g->drawn(12), size_t{1});
    material.put(4, std::numeric_limits<float>::quiet_NaN());
    e.block.put(2340, uint32_t{3});
    CHECK_EQ(g->drawn(12), size_t{0});
}

NXTEST(shaded_though_they_glow) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    Object<64> material;
    material.put(0, std::array<float, 8>{1, 0.5f, 0.25f, 0.6f, 0.4f, 0.2f, -1, std::numeric_limits<float>::quiet_NaN()});
    e.resource.put(768, material.bytes.data());
    using Look = own::ParticleLook;
    const auto look = [&](uint32_t kind, uint32_t bits, uint8_t shader) {
        e.block.put(2340, kind);
        e.block.put(2344, bits);
        e.block.put(2312, shader);
        std::shared_ptr<const own::Particles> p;
        for (int i = 0; i < 12; ++i) p = g->read();
        CHECK(p && p->kinds.size() == 1);
        return p && p->kinds.size() == 1 ? p->kinds[0]->look : Look{};
    };
    const auto flags = [&](uint32_t kind, uint32_t bits, uint8_t shader) {
        return look(kind, bits, shader).flags & (Look::kLamp | Look::kLampFixed | Look::kTwoTone | Look::kFocusPick | Look::kNormalMap | Look::kLit);
    };
    CHECK_EQ(flags(1, 0, 0), 0u);
    CHECK_EQ(flags(1, 2, 0), uint32_t{Look::kLamp | Look::kNormalMap});
    CHECK_EQ(flags(1, 2, 1), uint32_t{Look::kLamp | Look::kNormalMap});
    CHECK_EQ(flags(1, 2, 2), uint32_t{Look::kLamp});                  // texture 1 is its colour too
    CHECK_EQ(flags(1, 16, 0), 0u);                                    // nothing without the lamp
    CHECK_EQ(flags(1, 18, 0), uint32_t{Look::kLamp | Look::kLampFixed | Look::kNormalMap});
    CHECK_EQ(flags(1, 32, 0), uint32_t{Look::kFocusPick});
    CHECK_EQ(flags(0, 2 | 4 | 32, 0), 0u);                            // these bits are for one kind only
    const Look two = look(1, 4, 0);
    CHECK((two.flags & Look::kTwoTone) && two.tint[1] == 0.5f && two.low[0] == 0.6f && two.low[2] == 0.2f);
    // Which side of its emitter it is on. Each of the two kinds has its own bit and number for it.
    material.put(36, 0.8f);
    material.put(52, 30.0f);
    material.put(56, 1.5f);
    const Look round = look(1, 0x80, 0);
    CHECK((round.flags & Look::kNearSide) && round.near_side == 0.8f && round.near_from == 0.8f);
    CHECK(!(look(1, 0x400, 0).flags & Look::kNearSide) && !(look(0, 0x480, 0).flags & Look::kNearSide));
    CHECK(look(1, 0x800, 0).more == Look::kTellsMotion && look(0, 0x800, 0).more == 0);
    const Look one = look(1, 2, 0);
    CHECK(one.tint[1] == 1 && one.low[0] == 1 && one.more == 0);
    CHECK_EQ(look(5, 0, 0).more, uint32_t{Look::kSunFlare});
    CHECK(look(0, 1, 0).more == 0 && look(1, 1, 0).more == Look::kRound);
    material.put(4, std::numeric_limits<float>::quiet_NaN());
    e.block.put(2344, uint32_t{4});
    CHECK_EQ(g->drawn(12), size_t{0});
}

NXTEST(those_on_the_picture) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.emitter.put(1024, uint32_t{17});
    e.block.put(1892, uint32_t{17});
    e.block.put(2201, std::array<uint8_t, 3>{1, 3, 1});
    e.block.put(2218, uint8_t{1});
    e.block.put(2340, uint32_t{4});
    e.block.put(2452, uint8_t{2});
    const auto p = g->read();
    REQUIRE(p && p->emitters.size() == 1 && p->kinds.size() == 1);
    CHECK(p->emitters[0].on_screen && p->emitters[0].pass == own::ParticlePass::Normal);
    const own::ParticleKind& k = *p->kinds[0];
    CHECK(k.look.test == own::ParticleTest::Always && !k.writes_depth && k.look.facing == own::ParticleFacing::Camera);
    CHECK_EQ(k.look.flags & (own::ParticleLook::kSoft | own::ParticleLook::kSceneColors), uint32_t{own::ParticleLook::kSceneColors});
    CHECK(!(k.look.more & own::ParticleLook::kOwnDepth));
    e.emitter.put(1024, uint32_t{18});
    CHECK_EQ(g->drawn(), size_t{0});
    Object<64> material;
    e.resource.put(768, material.bytes.data());
    // One bit gives it a depth of its own, and then its own test counts.
    e.emitter.put(1024, uint32_t{17});
    material.put(24, 0.25f);
    e.block.put(2344, uint32_t{0x20});
    CHECK_EQ(g->drawn(12), size_t{1});
    const auto deep = g->read();
    REQUIRE(deep && deep->kinds.size() == 1);
    const own::ParticleKind& last = *deep->kinds[0];
    CHECK(last.look.more == own::ParticleLook::kOwnDepth && last.look.depth == 0.25f && last.look.test == own::ParticleTest::NearerOrSame && !last.writes_depth);
    e.block.put(2344, uint32_t{0});
    material.put(24, 0.0f);
    // Two looks have the scene's colours already, wherever they are drawn. The others are turned into them.
    e.block.put(2312, uint8_t{1});                     // look 2 is only read for one that moves its picture
    for (const uint32_t stage : {0u, 1u, 2u, 3u, 4u, 17u})
        for (const uint32_t look : {0u, 1u, 2u, 3u, 4u, 5u}) {
            e.emitter.put(1024, stage);
            e.block.put(1892, stage);
            e.block.put(2340, look);
            CHECK_EQ(g->drawn(12), size_t{1});
            const auto now = g->read();
            REQUIRE(now && now->kinds.size() == 1);
            CHECK_EQ((now->kinds[0]->look.flags & own::ParticleLook::kSceneColors) != 0, look == 0 || look == 4);
        }
}

NXTEST(the_moons_light_in_the_lens) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(2340, uint32_t{5});
    g->name.put(16, std::array<char, 8>{"My_Moon"});
    const auto p = g->read();
    REQUIRE(p && p->kinds.size() == 1);
    CHECK_EQ(p->kinds[0]->look.more, uint32_t{own::ParticleLook::kMoonFlare});
    CHECK(p->flare == 1 && p->flare_wide[0] == 24.0f / 1600 && p->flare_wide[1] == 84.0f / 1600);   // no settings
    Object<448> lens;
    Object<136> place;
    lens.put(360, int32_t{16});
    lens.put(440, int32_t{50});
    lens.put(408, uint8_t{1});
    lens.put(404, int32_t{80});
    place.put(128, 1.0f);
    place.put(96, uint8_t{1});
    place.put(92, 0.0f);                               // a cave
    g->settings.put(0, place.bytes.data());
    g->settings.put(272, lens.bytes.data());
    const auto q = g->read();
    REQUIRE(q != nullptr);
    CHECK(q->flare == 0 && q->flare_wide[0] == 0.01f && q->flare_wide[1] == 0.05f);
    lens.put(360, int32_t{-1});
    CHECK_EQ(g->read()->flare_wide[0], 24.0f / 1600);
}

NXTEST(a_light_in_the_lens_without_a_name) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(2340, uint32_t{5});
    g->name.put(16, char{0});
    CHECK_EQ(g->drawn(), size_t{0});
    g->name.put(16, std::array<char, 8>{"My_Moon"});   // it is there later
    const auto p = g->read();
    REQUIRE(p && p->kinds.size() == 1);
    CHECK_EQ(p->kinds[0]->look.more, uint32_t{own::ParticleLook::kMoonFlare});
}

NXTEST(stars_go_by_day) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    g->values.put(96, uint8_t{1});
    g->values.put(92, 0.25f);
    const auto shows = [&] {
        std::shared_ptr<const own::Particles> p;
        for (int i = 0; i < 12; ++i) p = g->read();
        return p && p->emitters.size() == 1 ? p->emitters[0].color[0][3] : -1.0f;
    };
    CHECK_EQ(shows(), 1.0f);
    e.block.put(2352, uint32_t{2});
    CHECK_EQ(shows(), 0.25f);
    g->values.put(92, 0.0f);
    CHECK_EQ(shows(), -1.0f);
}

NXTEST(those_seen_through_walls) {
    using L = own::ParticleLook;
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter &e = g->add(4), &other = g->add(4);
    for (Emitter* one : {&e, &other}) {
        one->live(0, 1);
        one->block.put(2340, uint32_t{1});
        one->block.put(2344, uint32_t{0x400});
    }
    Object<16> who, nobody;
    who.put(0, uint8_t{2});
    nobody.put(0, uint8_t{1});
    e.resource.put(792, who.bytes.data());
    other.resource.put(792, nobody.bytes.data());
    // Each emitter's look and alpha, the last is always the other one's.
    struct Seen { uint32_t more; float fade; bool behind; bool operator==(const Seen&) const = default; };
    const auto seen = [&] {
        std::vector<Seen> all;
        if (const auto p = g->read())
            for (const own::ParticleEmitter& to : p->emitters)
                if (to.kind < p->kinds.size()) all.push_back({p->kinds[to.kind]->look.more, to.fade, p->kinds[to.kind]->look.test == own::ParticleTest::FartherOrSame});
        return all;
    };
    using All = std::vector<Seen>;
    const Seen plain = {0, 1, false}, flat = {L::kSecondColor, 1, false};
    CHECK(seen() == All({plain, plain}));              // no such settings
    Object<2400> outlines;
    g->settings.put(232, outlines.bytes.data());
    CHECK(seen() == All({plain, plain}));
    outlines.put(2216, 0.5f);
    CHECK(seen() == All({{L::kThroughWalls | L::kSecondColor | L::kNotPeople, 0.5f, true}, plain, plain}));
    outlines.put(2376, uint32_t{1});
    CHECK(seen() == All({{L::kThroughWalls | L::kSecondColor, 0.5f, true}, flat, flat}));
    outlines.put(2344, uint8_t{1});                    // a mode of its own
    outlines.put(2340, uint32_t{2});
    CHECK(seen() == All({{L::kThroughWalls, 1, true}, plain, plain}));
    outlines.put(2184, uint8_t{1});                    // and an alpha
    CHECK(seen() == All({plain, plain}));
    outlines.put(2184, uint8_t{0});
    e.emitter.put(0, uint8_t{1});                      // it takes a colour below nothing from what made it: both take light
    e.emitter.put(1352, other.emitter.bytes.data());
    e.block.put(2012, uint8_t{1});
    e.tint[0] = {1, -1, 1, 1};
    g->drawn(12);
    CHECK(seen() == All({{L::kThroughWalls | L::kTakesLight, 1, true}, {L::kTakesLight, 1, false}, plain}));
}

NXTEST(those_whose_pictures_flow) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    const Texture t[3] = {{100, 0x1000}, {101, 0x2000}, {102, 0x3000}};
    for (uint32_t i = 0; i < 3; ++i) {
        g->loaded(t[i]);
        e.resource.put(72 + 8 * i, uint64_t{100} + i);
    }
    Object<64> material;
    const std::array<float, 15> numbers = {1, 1, 1, 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 70, -2, 3, 1.8f, 0, 1};
    material.put(0, numbers);
    e.resource.put(768, material.bytes.data());
    using Look = own::ParticleLook;
    const auto look = [&](uint32_t kind, uint32_t bits) {
        e.block.put(2340, kind);
        e.block.put(2344, bits);
        std::shared_ptr<const own::Particles> p;
        for (int i = 0; i < 12; ++i) p = g->read();
        CHECK(p && p->kinds.size() == 1);
        return p && p->kinds.size() == 1 ? p->kinds[0]->look : Look{};
    };
    e.block.put(2296, uint8_t{0});
    const Look water = look(3, 6 | 64);
    CHECK(water.more == Look::kFlow && water.flow_speed == 70 && water.flow == -2 && water.flow_normal == 3 && water.flow_shape == 1.8f);
    CHECK(water.color_from == own::ParticleColor::Texture && look(3, 6).color_from == own::ParticleColor::First);
    CHECK_EQ(look(1, 64).more, uint32_t{Look::kLevelPick});
    const Look fire = look(2, 0), foam = look(2, 271);
    CHECK(fire.more == Look::kPatternFlow && fire.flow == 0.2f && !(fire.flags & (Look::kLit | Look::kNormalMap)));
    CHECK(foam.more == (Look::kPatternFlow | Look::kSunShadow | Look::kMirrorsAround) && (foam.flags & Look::kLit) && (foam.flags & Look::kNormalMap));
    CHECK(foam.metal == 0.3f && foam.roughness == 0.6f && foam.through == 0.5f && foam.through_power == 0.6f && foam.through_bend == 70 && foam.shadow == 1);
    // Without the picture that it flows along, or without the one that flows, it would be a plain sheet: left out. With both it is back.
    const auto left_out = [&](uint32_t kind, uint32_t bits) {
        e.block.put(2340, kind);
        e.block.put(2344, bits);
        return g->drawn(12) == 0;
    };
    for (const uint32_t i : {2u, 0u}) {
        e.resource.put(72 + 8 * i, kNoId);
        CHECK(left_out(2, 0) && left_out(2, 271) && left_out(3, 6 | 64));
        CHECK_EQ(look(3, 6).more, 0u);                                 // one that does not flow needs neither
        e.resource.put(72 + 8 * i, uint64_t{100} + i);
        CHECK_EQ(look(3, 6 | 64).more, uint32_t{Look::kFlow});
        // The same when nothing changes but the picture's name: one that comes after the first read, or goes.
        e.resource.put(72 + 8 * i, kNoId);
        CHECK_EQ(g->drawn(), size_t{0});
        CHECK_EQ(g->drawn(100), size_t{0});
        e.resource.put(72 + 8 * i, uint64_t{100} + i);
        CHECK_EQ(g->drawn(), size_t{1});
    }
    look(3, 6);
    e.resource.put(80, kNoId);                         // and of one that is drawn without it
    auto fewer = g->read();
    CHECK(fewer && fewer->kinds.size() == 1 && fewer->kinds[0]->look.pictures == 5);
    e.resource.put(80, uint64_t{101});
    fewer = g->read();
    CHECK(fewer && fewer->kinds.size() == 1 && fewer->kinds[0]->look.pictures == 7 && fewer->left_out == 0);
    material.put(40, std::numeric_limits<float>::infinity());
    e.block.put(2344, uint32_t{2 | 64});
    CHECK_EQ(g->drawn(12), size_t{0});
    fewer = g->read();
    CHECK(fewer && fewer->left_out == 1);              // told, so that a view of nothing else is not taken for an empty one
    // But not when it shows nothing: none of it lives, it is hidden, or it has faded away.
    const auto told = [&] {
        const auto p = g->read();
        return p && p->emitters.empty() ? p->left_out : 999;
    };
    const auto born = e.velocity;
    for (auto& v : e.velocity) v[3] = 1000;            // all are still to come
    CHECK_EQ(told(), 0u);
    e.velocity = born;
    CHECK_EQ(told(), 1u);
    e.emitter.put(40, uint32_t{0});
    CHECK_EQ(told(), 0u);
    e.emitter.put(40, uint32_t{4});
    e.emitter.put(2, uint8_t{0});
    CHECK_EQ(told(), 0u);
    e.emitter.put(2, uint8_t{1});
    CHECK_EQ(told(), 1u);
    e.emitter.put(112, 0.0f);
    CHECK_EQ(told(), 0u);
    e.emitter.put(112, 1.0f);
    CHECK_EQ(told(), 1u);
}

NXTEST(those_that_bend_the_picture) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(16 * 16, std::array<float, 2>{0.1f, 0.2f});
    using Look = own::ParticleLook;
    const auto flags = [&] {
        std::shared_ptr<const own::Particles> p;
        for (int i = 0; i < 12; ++i) p = g->read();
        CHECK(p && p->kinds.size() == 1 && p->kinds[0]->look.distort[1] == 0.2f);
        return p && p->kinds.size() == 1 ? p->kinds[0]->look.flags & (Look::kBend | Look::kBendAll | Look::kBendScreen | Look::kDistort) : ~0u;
    };
    CHECK_EQ(flags(), 0u);
    e.block.put(2313, std::array<uint8_t, 2>{1, 1});   // they only count for those that bend it
    CHECK_EQ(flags(), 0u);
    e.block.put(2312, uint8_t{1});
    CHECK_EQ(flags(), uint32_t{Look::kBend | Look::kBendAll | Look::kBendScreen});
    e.block.put(2313, std::array<uint8_t, 2>{0, 0});
    CHECK_EQ(flags(), uint32_t{Look::kBend});
    e.block.put(2312, uint8_t{2});
    CHECK_EQ(flags(), uint32_t{Look::kDistort});
    // With one texture and nothing to move by it, that one is shown from -1 to 1.
    const auto takes = [&] {
        std::shared_ptr<const own::Particles> p;
        for (int i = 0; i < 12; ++i) p = g->read();
        return p && p->kinds.size() == 1 && (p->kinds[0]->look.more & Look::kTakesLight);
    };
    const Texture t[2] = {{100, 0x1000}, {101, 0x2000}};
    for (const Texture& one : t) g->loaded(one);
    CHECK(!takes());
    e.resource.put(72, uint64_t{100});
    CHECK(!takes());                                    // it shows its first color alone
    e.block.put(2296, uint8_t{1});
    CHECK(takes());
    e.block.put(2298, uint8_t{2});
    e.resource.put(80, uint64_t{101});
    CHECK(takes());                                     // the first less the second
    e.block.put(2298, uint8_t{1});
    CHECK(!takes());
    e.block.put(2296, uint8_t{2});                      // from one color to the other, and further
    CHECK(takes());
    e.block.put(2296, uint8_t{0});                      // the color alone, whatever the textures are
    CHECK(!takes());
    e.block.put(2298, uint8_t{2});
    CHECK(!takes());
    e.block.put(2298, uint8_t{0});
    e.block.put(2296, uint8_t{2});
    CHECK(!takes());
    e.block.put(2312, uint8_t{1});                      // from one color to the other by the picture behind, which can be brighter than 1
    CHECK(takes());
    e.block.put(2296, uint8_t{1});
    CHECK(!takes());
    e.block.put(2312, uint8_t{2});
    e.block.put(2298, std::array<uint8_t, 2>{0, 2});
    CHECK(!takes());                                    // there is no third
    g->loaded({102, 0x3000});
    e.resource.put(88, uint64_t{102});
    CHECK(takes());
    e.block.put(2299, uint8_t{0});
    CHECK(!takes());
    e.block.put(2312, uint8_t{3});
    CHECK_EQ(g->drawn(12), size_t{0});
}

NXTEST(meshes) {
    const auto shown = [](const Mesh& m) {
        static uint64_t id = 100;                      // the memory of the last one can be used again, which shows after some reads
        auto g = std::make_unique<Game>();
        Emitter& e = g->add(4);
        e.live(0, 1);
        e.block.put(2248, ++id);
        e.resource.put(120, m.mesh.bytes.data());
        g->drawn(12);
        const auto p = g->read();
        return p && p->meshes.size() == 1 ? p->meshes[0]->radius : 0.0f;
    };
    REQUIRE(std::make_unique<Game>()->ok);
    CHECK_EQ(shown(Mesh(2)), 2.0f);
    CHECK_EQ(shown(Mesh(2, 59)), 0.0f);                // the last vertex is not whole
    CHECK_EQ(shown(Mesh(2, 60, 0)), 0.0f);
    CHECK_EQ(shown(Mesh(2, 60, 16)), 0.0f);            // a vertex is longer than the way to the next
    Mesh wraps(2);
    wraps.mesh.put(104 + 32, ~uint64_t{0} - 3);
    CHECK_EQ(shown(wraps), 0.0f);
    Mesh wrong(2);
    wrong.data.put(20, std::numeric_limits<float>::quiet_NaN());
    CHECK_EQ(shown(wrong), 0.0f);

    // What a mesh's own colour gives, in the game's order. One without colours is white, and the same is done with that.
    using I = own::ParticleInput;
    const auto inputs = [](bool colored, int color, int alpha) -> std::pair<own::ParticleInput, own::ParticleInput> {
        Mesh m(2);
        if (colored) {
            m.mesh.put(64 + 12, uint32_t{0xb01});
            m.mesh.put(104 + 24, uint64_t{16});
        }
        auto g = std::make_unique<Game>();
        Emitter& e = g->add(4);
        e.live(0, 1);
        e.block.put(2248, colored ? uint64_t{51} : uint64_t{52});
        e.block.put(2310, static_cast<uint8_t>(color));
        e.block.put(2311, static_cast<uint8_t>(alpha));
        e.block.put(2300, uint8_t{2});                 // taken off
        e.resource.put(120, m.mesh.bytes.data());
        g->drawn(12);
        const auto p = g->read();
        CHECK(p && p->kinds.size() == 1);
        if (!p || p->kinds.size() != 1) return {I::OtherInverse, I::OtherInverse};
        const own::ParticleLook& l = p->kinds[0]->look;
        CHECK(l.color_input[2] == own::ParticleInput::Own && l.alpha_input[2] == own::ParticleInput::Own);
        CHECK(l.color_mix[2] == own::ParticleMix::Subtract && l.more & own::ParticleLook::kTakesLight);
        return {l.shape_color, l.shape_alpha};
    };
    constexpr I kColors[6] = {I::Own, I::One, I::Inverse, I::Other, I::OtherInverse, I::Own}, kAlphas[6] = {I::Own, I::Other, I::One, I::Inverse, I::OtherInverse, I::Own};
    for (int i = 0; i < 6; ++i) {                      // the last is no number of the game's
        CHECK(inputs(true, i, 0) == std::pair(kColors[i], I::Own));
        CHECK(inputs(true, 0, i) == std::pair(I::Own, kAlphas[i]));
        CHECK(inputs(false, i, i) == std::pair(kColors[i], kAlphas[i]));
    }

    // Colours in a buffer of their own. It begins where the first one's size, rounded up to what the mesh asks for, ends: 8 when it asks for nothing.
    const auto second = [](uint16_t asked) {
        Mesh m(2);
        Object<272> data;
        Object<32> sizes, strides;
        std::copy(m.data.bytes.begin(), m.data.bytes.end(), data.bytes.begin());
        data.put(64, std::array<uint32_t, 3>{0x01010101, 0x02020202, 0x03030303});
        data.put(256, std::array<uint32_t, 3>{0x11111111, 0x12121212, 0x13131313});
        sizes.put(0, uint32_t{60});
        sizes.put(16, uint32_t{12});
        strides.put(0, uint32_t{20});
        strides.put(16, uint32_t{4});
        m.mesh.put(48, data.bytes.data() + 96);
        m.mesh.put(64 + 12, uint32_t{0xb01});
        m.mesh.put(84 + 12, uint32_t{1});
        m.vertices.put(48, sizes.bytes.data());
        m.vertices.put(56, strides.bytes.data());
        m.vertices.put(77, uint8_t{2});
        m.vertices.put(86, asked);
        auto g = std::make_unique<Game>();
        Emitter& e = g->add(4);
        e.live(0, 1);
        e.block.put(2248, uint64_t{60} + asked);
        e.resource.put(120, m.mesh.bytes.data());
        g->drawn(12);
        const auto p = g->read();
        std::vector<int> colors;
        if (p && p->meshes.size() == 1)
            for (const auto& v : p->meshes[0]->triangles) colors.insert(colors.end(), {v.color[0], v.color[3]});
        return colors;
    };
    CHECK(second(256) == std::vector<int>({17, 17, 18, 18, 19, 19}));
    CHECK(second(8) == std::vector<int>({1, 1, 2, 2, 3, 3}));
    CHECK(second(0) == std::vector<int>({1, 1, 2, 2, 3, 3}));

    // A tangent of three numbers and its side in 32 bits. The mesh above has none.
    const auto tangents = [](const Mesh& m) {
        auto g = std::make_unique<Game>();
        Emitter& e = g->add(4);
        e.live(0, 1);
        e.block.put(2248, uint64_t{50});
        e.resource.put(120, m.mesh.bytes.data());
        g->drawn(12);
        const auto p = g->read();
        std::vector<int> all;
        if (p && p->meshes.size() == 1)
            for (const auto& v : p->meshes[0]->triangles) all.insert(all.end(), v.tangent, v.tangent + 4);
        return all;
    };
    CHECK(tangents(Mesh(2)) == std::vector<int>(12, 0));
    Mesh packed(2);
    packed.mesh.put(64 + 8, uint32_t{0xe02});
    packed.mesh.put(104 + 16, uint64_t{12});
    packed.mesh.put(104 + 32, uint64_t{0});
    packed.data.put(12, uint32_t{1u << 30 | 511});                 // right, 1
    packed.data.put(32, uint32_t{3u << 30 | 511u << 10});          // up, -1
    packed.data.put(52, uint32_t{1u << 30 | 513u << 20});          // away, 1
    CHECK(tangents(packed) == (std::vector<int>{127, 0, 0, 127, 0, 127, 0, -127, 0, 0, -127, 127}));

    // Another mesh in the same memory.
    auto g = std::make_unique<Game>();
    Emitter& e = g->add(4);
    e.live(0, 1);
    e.block.put(2248, uint64_t{5});
    Mesh m(2);
    e.resource.put(120, m.mesh.bytes.data());
    auto p = g->read();
    REQUIRE(p && p->meshes.size() == 1);
    CHECK_EQ(p->meshes[0]->radius, 2.0f);
    m.data.put(20, 3.0f);
    e.block.put(2248, uint64_t{6});
    for (int i = 0; i < 12; ++i) p = g->read();
    REQUIRE(p && p->meshes.size() == 1);
    CHECK_EQ(p->meshes[0]->radius, 3.0f);

    // One that is not there yet, and then is: until then a square, as the game draws it.
    auto late = std::make_unique<Game>();
    Emitter& waits = late->add(4);
    waits.live(0, 1);
    waits.block.put(2248, uint64_t{7});
    p = late->read();
    REQUIRE(p && p->emitters.size() == 1);
    CHECK(p->meshes.empty() && p->emitters[0].mesh == own::kSquareParticle);
    const auto all_of_it = [](const own::ParticleKind& k) { return std::ranges::equal(k.look.cut, own::ParticleLook{}.cut); };
    CHECK(p->kinds.size() == 1 && all_of_it(*p->kinds[0]));
    late->drawn(12);
    waits.resource.put(120, m.mesh.bytes.data());
    p = late->read();
    REQUIRE(p && p->emitters.size() == 1 && p->meshes.size() == 1);
    CHECK(p->emitters[0].mesh == 0);
    waits.resource.put(120, uint64_t{0});              // and it goes again
    p = late->read();
    REQUIRE(p && p->emitters.size() == 1);
    CHECK(p->meshes.empty() && p->kinds.size() == 1 && all_of_it(*p->kinds[0]));
    // One that asks for none is a square whatever is there.
    waits.block.put(2248, kNoId);
    waits.resource.put(120, m.mesh.bytes.data());
    CHECK_EQ(late->drawn(12), size_t{1});
    CHECK(late->read()->meshes.empty());
}

// An emitter whose particles the game's GPU work would move. Its processor makes new ones in a ring and nobody else writes there.
struct Ring {
    Game& g;
    Emitter& e;
    std::vector<std::array<uint32_t, 8>> record;
    uint32_t born = 0, room;
    float clock = 0;
    Ring(Game& game, uint32_t places, uint32_t number = 1) : g(game), e(game.add(places)), record(places), room(places) {
        e.block.put(1874, uint8_t{2});
        e.block.put(16 * 12, 1.0f);                    // nothing slows them
        e.emitter.put(120, g.set.bytes.data());
        e.emitter.put(20, number);
        e.emitter.put(176, record.data());
        for (int i = 0; i < 3; ++i) e.emitter.put(896 + 20 * i, 1.0f);
        g.set.put(44, uint32_t{77});
        restart();
    }
    void restart() {
        born = 0;
        clock = 0;
        put();
    }
    void put() {
        e.emitter.put(28, born);
        e.emitter.put(40, std::min(born, room));
        e.emitter.put(564, born % room);
        e.emitter.put(68, clock);
    }
    // A step of the game: its clock goes on, and so many are born at its beginning. They go one unit along z in each unit of time. x is their number.
    void step(uint32_t births, float by = 1) {
        for (uint32_t n = 0; n < births; ++n, ++born) {
            const uint32_t i = born % room;
            e.live(i, static_cast<float>(born), 1000, clock);
            e.velocity[i][2] = 1;
            e.gone[i] = {0, 0, 1, 0};                  // as at every birth
            record[i][2] = std::bit_cast<uint32_t>(clock);
            record[i][3] = std::bit_cast<uint32_t>(1000.0f);
        }
        clock += by;
        put();
        e.emitter.put(76, by);
        e.emitter.put(80, by);
    }
};
struct Forced {                                        // as if the game's scene were not needed for long
    Forced() { own_read::own_moves_forced = true; }
    ~Forced() {
        own_read::own_moves_forced = false;
        own_read::own_moves_begin();                   // forgets them
    }
};
const own::ParticleMove* only_move(const std::shared_ptr<const own::Particles>& p) {
    return p && p->moves.size() == 1 && p->emitters.size() == 1 && p->emitters[0].move == 0 ? &p->moves[0] : nullptr;
}

NXTEST(ours_moves_them) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 8);
    const Forced forced;
    r.step(3);
    g->drawn(2);                                       // its kind is new: the first read finds out what moves it
    auto p = g->read();
    const own::ParticleMove* m = only_move(p);
    REQUIRE(m && m->count == 3 && m->born == 3 && p->emitters[0].count == 0);
    CHECK(m->time == 0 && m->step == 1 && p->kinds[m->kind]->forces && p->kinds[m->kind]->forces->which == 0);
    const auto memory = std::pair{r.e.place, r.e.velocity};
    own::move_particles(*p);
    const auto moved = m->particles;
    REQUIRE(moved->particles.size() == 3);
    CHECK(moved->particles[2].place[0] == 2 && moved->particles[2].place[2] == 4);
    CHECK(memory == (std::pair{r.e.place, r.e.velocity}));   // nothing is written there
    // Only those that are new come, over the ring's end too. Two reads before one is drawn: the second has them all.
    r.step(2);
    p = g->read();
    CHECK(only_move(p) && only_move(p)->count == 2 && only_move(p)->particles == moved);
    r.step(4);
    p = g->read();
    REQUIRE(only_move(p) && only_move(p)->count == 6);
    own::move_particles(*p);
    REQUIRE(moved->particles.size() == 8 && moved->taken == 9);
    CHECK(moved->particles[0].place[0] == 8 && moved->particles[0].place[2] == 4);   // its place was used again
    CHECK(moved->particles[1].place[0] == 1 && moved->particles[1].place[2] == 6 && moved->particles[3].place[2] == 5 && moved->particles[7].place[2] == 4);
    // Paused: its clock stands.
    p = g->read();
    REQUIRE(only_move(p));
    own::move_particles(*p);
    CHECK(moved->particles[1].place[2] == 6);
    CHECK(moved->tints.empty());
    // It has more places than were counted when it was looked at: not now.
    own::Particles out;
    uint32_t move = 0;
    CHECK(!own_read::own_move(r.e.emitter.at(), 7, 0, own::ParticleAxes{}, out, move) && out.moves.empty() && out.births.empty() && move == own::kNoMove);
    CHECK(own_read::own_move(r.e.emitter.at(), 8, 0, own::ParticleAxes{}, out, move) && out.moves.size() == 1);
}

NXTEST(ours_keep_what_they_were_born_with) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 4);
    r.e.emitter.put(0, uint8_t{1});
    r.e.emitter.put(1352, r.e.emitter.bytes.data());
    r.e.block.put(2012, uint8_t{1});
    const Forced forced;
    r.e.tint = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}, {1, 1, 0, 0.5f}};
    r.step(3);
    g->drawn(2);
    auto p = g->read();
    REQUIRE(only_move(p) && only_move(p)->tinted && only_move(p)->count == 3);
    own::move_particles(*p);
    const auto moved = only_move(p)->particles;
    CHECK(moved->tints == std::vector<own::ParticleTint>(r.e.tint.begin(), r.e.tint.begin() + 3));
    r.step(2);                                         // the second takes the place of the oldest
    r.e.tint[0] = {0, 1, 1, 0.25f};
    p = g->read();
    REQUIRE(only_move(p) && only_move(p)->count == 2);
    own::move_particles(*p);
    CHECK(moved->tints == std::vector<own::ParticleTint>(r.e.tint.begin(), r.e.tint.end()));
    // One that is born with less than nothing takes light, also after the read that brought it, and the others do not.
    const auto dark = [&] {
        const auto now = g->read();
        const own::ParticleMove* m = only_move(now);
        return m && now->emitters.size() == 1 && now->kinds[now->emitters[0].kind]->look.more & own::ParticleLook::kTakesLight;
    };
    CHECK(!dark());
    r.step(1);
    r.e.tint[1] = {1, -2, 1, 1};
    CHECK(dark());
    own::move_particles(*g->read());
    CHECK(dark());
    r.step(1);                                         // a bright one comes after it
    CHECK(dark());
    own::move_particles(*g->read());
    CHECK(dark());
}

NXTEST(births_that_the_ring_has_lost) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 8);
    const Forced forced;
    r.step(2);
    g->drawn(2);
    auto p = g->read();
    REQUIRE(only_move(p));
    own::move_particles(*p);
    const auto moved = only_move(p)->particles;
    // Nobody sees it for minutes, and it goes on: three times round its ring and a bit.
    for (int i = 0; i < 27; ++i) r.step(1, 100);
    p = g->read();
    const own::ParticleMove* m = only_move(p);
    REQUIRE(m && m->particles == moved && m->born == 29);
    CHECK_EQ(m->count, 8u);                            // those that are there: 21 to 28
    for (uint32_t i = 0; i < m->count; ++i) CHECK(p->births[m->first + i].number == 21 + i && p->births[m->first + i].particle.place[0] == 21.0f + i);
    own::move_particles(*p);
    REQUIRE(moved->particles.size() == 8);
    for (uint32_t i = 0; i < 8; ++i) {                 // each where it would be by now
        const own::Particle& one = moved->particles[i];
        CHECK(one.place[0] == (i < 5 ? 24.0f : 16.0f) + i && std::abs(one.place[2] - (3 + r.clock - one.born)) < 0.01f);
    }
    // Those that have died before anybody saw them are not given.
    for (int i = 0; i < 8; ++i) r.step(1, 200);
    p = g->read();
    CHECK(only_move(p) && only_move(p)->count == 6);
}

// A clock that is taken back by a step can come out a little before the birth.
NXTEST(births_at_an_odd_time) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 8);
    const Forced forced;
    r.step(0, 0.7f);
    r.step(0, 0.7f);
    const float born = r.clock;
    r.step(1, 0.7f);
    REQUIRE(r.clock - 0.7f < born);
    g->drawn(2);
    const auto p = g->read();
    REQUIRE(only_move(p) && only_move(p)->count == 1);
    own::move_particles(*p);
    const own::Particle& one = only_move(p)->particles->particles[0];
    CHECK(one.place[2] == 3.7f && one.born <= p->emitters[0].time);
}

NXTEST(emitters_that_start_again) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 8);
    const Forced forced;
    const auto next = [&] {
        const auto p = g->read();
        if (!only_move(p)) return std::shared_ptr<own::MovedParticles>();
        own::move_particles(*p);
        return only_move(p)->particles;
    };
    for (int i = 0; i < 3; ++i) r.step(1);
    g->drawn(2);
    const auto first = next();
    REQUIRE(first && first->particles.size() == 3);
    r.step(1);
    CHECK(next() == first);
    r.restart();                                       // its clock goes back
    r.step(1);
    const auto second = next();
    REQUIRE(second && second != first && second->particles.size() == 1);
    CHECK(second->particles[0].place[2] == 4);
    for (int i = 0; i < 3; ++i) r.step(1);
    REQUIRE(next() == second);
    const float clock = r.clock;                       // nobody looks until its clock is as far again, with fewer births
    r.restart();
    r.step(1, clock + 5);
    const auto later = next();
    REQUIRE(later && later != second && later->particles.size() == 1);
    // Or somebody looks before its first birth.
    r.step(1);
    REQUIRE(next() == later);
    r.restart();
    REQUIRE(g->read());
    for (int i = 0; i < 9; ++i) r.step(1, clock + 5);
    CHECK(next() != later);
    r.e.emitter.put(20, uint32_t{2});                  // another emitter in the same memory
    r.step(1);
    const auto third = next();
    CHECK(third && third != second && third != later);
    g->set.put(44, uint32_t{78});                      // or in another set
    r.step(1);
    const auto fourth = next();
    CHECK(fourth && fourth != third);
    // One that the game let run ahead: its processor has moved them up to now.
    r.e.emitter.put(20, uint32_t{3});
    r.step(1);
    r.e.emitter.put(80, 5.0f);
    const auto ahead = next();
    REQUIRE(ahead && ahead != fourth && !ahead->particles.empty());
    CHECK(ahead->particles[0].place[2] == 3);
    r.step(1);
    CHECK(next() == ahead && ahead->particles[0].place[2] == 4);
    // The last way comes with them where they are drawn along it: until ours has made a step it is the only one there is.
    r.e.gone[0] = {3, 0, 0, 0};
    const struct { int stretch, facing; float x; } ways[] = {{0, 0, 0}, {0, 5, 3}, {1, 0, 3}};
    for (const auto& [stretch, facing, x] : ways) {
        r.e.block.put(2522, static_cast<uint8_t>(stretch));
        r.e.block.put(2218, static_cast<uint8_t>(facing));
        g->drawn(12);
        r.e.emitter.put(20, uint32_t{4} + static_cast<uint32_t>(facing + stretch));
        r.e.emitter.put(80, 5.0f);
        const auto now = next();
        REQUIRE(now && now != ahead && !now->ways.empty());
        CHECK(now->ways[0][0] == x && now->ways[0][2] == (x ? 0.0f : 1.0f));
    }
}

NXTEST(left_to_the_games_step) {
    auto g = std::make_unique<Game>();
    REQUIRE(g->ok);
    Ring r(*g, 8);
    r.step(3);
    CHECK(g->drawn(3) == 1 && g->read()->moves.empty());   // its scene is drawn: the places are the game's
    const Forced forced;
    CHECK(only_move(g->read()));
    Object<64> material;
    r.e.resource.put(768, material.bytes.data());
    r.e.block.put(2340, uint32_t{6});                  // a mark on the ground
    g->drawn(12);
    auto p = g->read();
    CHECK(p && p->moves.empty() && p->marks.size() == 1);
    r.e.block.put(2340, uint32_t{0});
    g->drawn(12);
    CHECK(only_move(g->read()));
    r.e.emitter.put(1024, uint32_t{17});               // on the screen
    p = g->read();
    CHECK(p && p->moves.empty());
    r.e.emitter.put(1024, uint32_t{0});
    // Damaged numbers of the ring.
    for (const auto& [at, value] : {std::pair{564, 8u}, {40, 9u}, {560, 1u << 20}}) {
        const auto was = *reinterpret_cast<const uint32_t*>(r.e.emitter.bytes.data() + at);
        r.e.emitter.put(at, value);
        p = g->read();
        CHECK(p && p->moves.empty() && p->births.empty());
        r.e.emitter.put(at, was);
    }
    r.e.place[1][0] = std::numeric_limits<float>::quiet_NaN();
    r.e.emitter.put(20, uint32_t{9});
    p = g->read();
    CHECK(only_move(p) && only_move(p)->count == 2);
    r.e.emitter.put(208, uint64_t{16});                // a list that is not there
    p = g->read();
    CHECK(p && p->moves.empty() && p->births.empty());
}

NXTEST(what_moves_them) {
    using F = own::ParticleForces;
    Object<840> resource;
    Object<80> f;
    f.put(0, std::array<uint32_t, 20>{});
    const auto of = [&](size_t offset, uint8_t follow = 0) {
        resource.put(offset, f.bytes.data());
        own_read::Reader r;
        const auto to = own_read::own_forces(r, resource.at(), follow, true);
        resource.put(offset, uint64_t{0});
        return to ? *to : F{};
    };
    for (size_t i = 0; i < 20; ++i) f.put(4 * i, static_cast<float>(i));
    const std::pair<size_t, uint32_t> forces[] = {{584, F::kSway}, {592, F::kKicks}, {632, F::kDrift}, {600, F::kMagnet}, {624, F::kDraw}, {640, F::kSwirl}, {616, F::kGround}};
    for (const auto& [offset, which] : forces) CHECK_EQ(of(offset).which, which);
    CHECK(of(608).which == 0);                         // around an axis that is none
    f.put(4, uint32_t{2});
    CHECK(of(608).spin.axis == 2 && of(608).spin.outwards == 2);
    CHECK(of(648).which == 0 && of(592, 3).which == 0 && of(592, 2).follow == F::Follow::EmitterPlace && of(592).world_pull);
    f.put(16, int32_t{600});
    CHECK(of(584).sway.period == 600 && of(584).sway.part[0] == 4);
    f.put(0, std::array<uint8_t, 2>{1, 1});
    CHECK(of(584).sway.together && of(584).sway.part[1] == 8 && of(584).sway.length[1] == 12);
    f.put(8, std::numeric_limits<float>::quiet_NaN());
    for (const size_t offset : {584, 592, 632, 600, 624, 640, 616, 608}) CHECK(of(offset).which == 0 && !of(offset).world_pull);
}
