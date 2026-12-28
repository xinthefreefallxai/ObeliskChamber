// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of the game's materials ([gfx] own_renderer, ObeliskChamber_own_materials.cpp) on a made-up material object: what it reads, and that
// a material it has read before never shows an old value, whichever part of it changes.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "gfx/out_of_memory.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_materials_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;

namespace {
uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
template <class T> void put(uint8_t* object, uint32_t offset, T v) { std::memcpy(object + offset, &v, sizeof v); }

constexpr int32_t kSunPass = 14;       // of a list of the sun's casters

// A definition's two tables, as linked nodes.
struct Definition {
    struct alignas(8) Node { uint8_t bytes[48] = {}; };
    alignas(8) uint8_t bytes[320] = {};
    std::array<Node, 32> numbers, textures;
    uint64_t number_count = 0, texture_count = 0;
    void number(uint64_t hash, int32_t index) {
        Node& n = numbers[number_count++];
        put(n.bytes, 0, uint64_t{0});
        put(n.bytes, 8, hash);
        put(n.bytes, 44, index);
        if (number_count > 1) put(numbers[number_count - 2].bytes, 0, addr(&n));
        put(bytes, 184, addr(&numbers[0]));
        put(bytes, 192, number_count);
    }
    void texture(uint32_t hash, uint32_t index) {
        Node& n = textures[texture_count++];
        put(n.bytes, 0, uint64_t{0});
        put(n.bytes, 16, hash);
        put(n.bytes, 24, index);
        if (texture_count > 1) put(textures[texture_count - 2].bytes, 0, addr(&n));
        put(bytes, 280, addr(&textures[0]));
        put(bytes, 288, texture_count);
    }
};

constexpr uint32_t kColor = 0xee205ba5, kNormal = 0x26296dd2;
constexpr uint64_t kScaleU = 0x93c08c16237e2e2d, kScaleV = 0xe7bfc02793e901e5, kGlow = 0x8ac03226e406f0a1, kGlowStops = 0xa71adb92b02e3440,
                   kGlowUnit = 0x5d012073b7ac52f6;

struct Game {
    struct Entry { uint64_t object; uint64_t id; };
    Definition definition;
    alignas(8) uint8_t resource[128] = {};
    alignas(8) uint8_t material[424] = {};
    std::array<float, 8> numbers = {2, 3, 1, 0.5f, 0.25f, 0, 1, 0};   // the uv scales, the glow's colour and strength, its stops
    std::array<Entry, 2> textures;
    std::array<uint64_t, 2> samplers = {7, 8};
    std::array<nvn::be::GuestHeader, 3> objects;
    Game() {
        definition.number(kScaleU, 0);
        definition.number(kScaleV, 1);
        definition.number(kGlow, 2);
        definition.number(kGlowStops, 6);
        definition.texture(kColor, 0);
        definition.texture(kNormal, 1);
        for (size_t i = 0; i < objects.size(); ++i)
            objects[i] = {reinterpret_cast<nvn::be::Obj*>(0x1000 * (i + 1)), nvn::be::kGuestMagic, static_cast<uint32_t>(nvn::be::Texture::kKind)};
        textures = {Entry{addr(&objects[0]), 100}, Entry{addr(&objects[1]), 101}};
        put(material, 8, addr(definition.bytes));
        range(24, numbers);
        range(80, textures);
        range(104, samplers);
        put(material, 404, uint32_t{2});
        put(material, 16, addr(resource));
    }
    template <class T> void range(uint32_t offset, const T& a) {
        put(material, offset, addr(a.data()));
        put(material, offset + 8, addr(a.data() + a.size()));
    }
};

uint64_t handle(uint32_t texture, uint32_t sampler, uint64_t host) { return nvn::be::make_texture_handle(texture, sampler) | uint64_t{own::texture_tag(host)} << 32; }

// Gives the material's look a name. The tests' names are made up so that they have the hashes of the game's.
void named(Game& g, const std::vector<uint8_t>& name) {
    std::array<uint8_t, 24> s = {static_cast<uint8_t>(2 * name.size())};
    std::copy(name.begin(), name.end(), s.begin() + 1);
    std::memcpy(g.material + 352, s.data(), s.size());
}

// One frame that wants this material.
own::Material frame(const Game& g) {
    std::vector<own::Material> list;
    own_read::own_materials_begin();
    CHECK_EQ(own_read::own_material(addr(g.material), list), 0u);
    CHECK_EQ(own_read::own_material(addr(g.material), list), 0u);
    CHECK_EQ(list.size(), size_t{1});
    return list.empty() ? own::Material{} : list[0];
}
own_read::CasterLook caster(const Game& g, int32_t pass = kSunPass) {
    own_read::Reader r;
    return own_read::own_caster_look(r, addr(g.material), pass);
}
}  // namespace

NXTEST(reads_and_keeps) {
    auto g = std::make_unique<Game>();
    own::Material m = frame(*g);
    CHECK_EQ(m.layers[0].color, handle(100, 7, 0x1000));
    CHECK_EQ(m.layers[0].normal, handle(101, 8, 0x2000));
    CHECK_EQ(m.layers[0].uv_scale[0], 2.0f);
    CHECK_EQ(m.layers[0].uv_scale[1], 3.0f);
    CHECK(m.blend == own::Blend::None && !m.two_sided && !m.cut_out);
    CHECK_EQ(m.glow[0], 0.0f);
    CHECK(frame(*g) == m);
    CHECK(frame(*g) == m);
}

NXTEST(every_change_shows) {
    auto g = std::make_unique<Game>();
    frame(*g);
    frame(*g);
    g->numbers[0] = 5;                                    // an animated number
    CHECK_EQ(frame(*g).layers[0].uv_scale[0], 5.0f);
    g->numbers[5] = 2;                                    // it starts to glow, and gets brighter
    CHECK_EQ(frame(*g).glow[1], 2.0f);
    g->numbers[6] = 3;
    CHECK_EQ(frame(*g).glow[1], 8.0f);
    g->textures[0].id = 200;                              // another texture
    CHECK_EQ(frame(*g).layers[0].color, handle(200, 7, 0x1000));
    g->textures[0].object = addr(&g->objects[2]);
    CHECK_EQ(frame(*g).layers[0].color, handle(200, 7, 0x3000));
    g->samplers[1] = 9;
    CHECK_EQ(frame(*g).layers[0].normal, handle(101, 9, 0x2000));
    g->objects[1].host = reinterpret_cast<nvn::be::Obj*>(0x9000);   // the same object, made anew
    CHECK_EQ(frame(*g).layers[0].normal, handle(101, 9, 0x9000));
    g->objects[1].magic = 0;                              // gone, and back
    CHECK_EQ(frame(*g).layers[0].normal, 0ull);
    CHECK_EQ(frame(*g).layers[0].normal, 0ull);
    g->objects[1].magic = nvn::be::kGuestMagic;
    CHECK_EQ(frame(*g).layers[0].normal, handle(101, 9, 0x9000));
    put(g->material, 404, uint32_t{0});
    CHECK(frame(*g).two_sided && !frame(*g).back_turns);
    g->material[408] = 1;
    CHECK(frame(*g).cut_out);
    std::array<float, 8> moved = g->numbers;              // the numbers move to other memory
    moved[1] = 11;
    g->range(24, moved);
    CHECK_EQ(frame(*g).layers[0].uv_scale[1], 11.0f);
    auto other = std::make_unique<Definition>();          // another definition: the scales change places
    other->number(kScaleU, 1);
    other->number(kScaleV, 0);
    other->texture(kColor, 1);
    put(g->material, 8, addr(other->bytes));
    own::Material m = frame(*g);
    CHECK_EQ(m.layers[0].uv_scale[0], 11.0f);
    CHECK_EQ(m.layers[0].uv_scale[1], 5.0f);
    CHECK_EQ(m.layers[0].color, handle(101, 9, 0x9000));
    CHECK_EQ(m.layers[0].normal, 0ull);
    other->texture(kNormal, 0);                           // the same definition grows
    CHECK_EQ(frame(*g).layers[0].normal, handle(200, 7, 0x3000));
}

// The game frees a definition and makes another one that lies at the same places: only what is in its entries differs.
NXTEST(another_definition_in_place) {
    auto g = std::make_unique<Game>();
    CHECK_EQ(frame(*g).layers[0].uv_scale[0], 2.0f);
    auto& numbers = g->definition.numbers;
    auto& textures = g->definition.textures;
    put(numbers[0].bytes, 44, int32_t{1});                // another place
    CHECK_EQ(frame(*g).layers[0].uv_scale[0], 3.0f);
    put(numbers[0].bytes, 8, kScaleV);                    // other names
    put(numbers[1].bytes, 8, kScaleU);
    put(numbers[1].bytes, 44, int32_t{3});
    own::Material m = frame(*g);
    CHECK_EQ(m.layers[0].uv_scale[0], 0.5f);
    CHECK_EQ(m.layers[0].uv_scale[1], 3.0f);
    put(textures[1].bytes, 24, int32_t{0});
    CHECK_EQ(frame(*g).layers[0].normal, handle(100, 7, 0x1000));
    put(textures[0].bytes, 16, uint32_t{1});              // it has no colour texture any more, then it has again
    CHECK_EQ(frame(*g).layers[0].color, 0ull);
    put(textures[0].bytes, 16, kColor);
    m = frame(*g);
    CHECK_EQ(m.layers[0].color, handle(100, 7, 0x1000));
    CHECK(frame(*g) == m);
    put(numbers[3].bytes, 0, addr(&numbers[4]));          // more entries than the table says: it is being made
    std::vector<own::Material> list;
    own_read::own_materials_begin();
    CHECK_EQ(own_read::own_material(addr(g->material), list), own::kNoMaterial);
    put(numbers[3].bytes, 0, uint64_t{0});
    CHECK(frame(*g) == m);
}

NXTEST(back_face_option) {
    // The option's name, made up so that it has the right hash.
    struct Option { std::array<uint8_t, 16> name = {0x0e, 0x08, 0xf8, 0x0f, 0x06, 0x09, 0x02, 0x17, 0x1a, 0x3f, 0x07, 0x00, 0x09, 0x3a, 0x0f, 0x04}; uint32_t value = 0; };
    static_assert(sizeof(Option) == 20);
    auto g = std::make_unique<Game>();
    Option own, kind;
    std::array<const Option*, 1> own_list = {&own}, kind_list = {&kind};
    const auto list = [](uint8_t* object, uint32_t at, const auto& a, size_t size) {
        put(object, at, addr(a.data()));
        put(object, at + 8, addr(a.data() + size));
    };
    list(g->definition.bytes, 80, kind_list, 1);
    put(g->material, 404, uint32_t{0});
    CHECK(!frame(*g).back_turns);
    kind.value = 1;                                       // nothing but the number in the definition's entry
    CHECK(frame(*g).back_turns);
    CHECK(frame(*g).back_turns);
    CHECK(!frame(*g).back_turns_z);
    kind.value = 2;
    CHECK(frame(*g).back_turns && frame(*g).back_turns_z);
    kind.value = 1;
    list(g->resource, 56, own_list, 1);                   // the material's own goes first
    CHECK(!frame(*g).back_turns);
    own.value = 1;
    CHECK(frame(*g).back_turns);
    own.name[0] ^= 1;                                     // it is another option now
    kind.value = 0;
    CHECK(!frame(*g).back_turns);
    kind.value = 1;
    CHECK(frame(*g).back_turns);
}

// What a see-through surface has besides. The name of the material's look says which kind it is.
NXTEST(see_through) {
    const auto look = [](const Game& g, own::ClearLook& out) {
        std::vector<own::Material> list;
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(g.material), list), 0u);
        return own_read::own_clear_look(addr(g.material), out);
    };
    const std::vector<uint8_t> water = {0x00, 0x01, 0x03, 0x0e, 0x1e, 0xff, 0x0c, 0x04, 0x02, 0x01, 0x0f, 0x02, 0x05, 0x05, 0x02, 0x04},
                               bent = {0x06, 0x05, 0x04, 0x01, 0x03, 0x0b, 0x05, 0x02, 0x08, 0x02, 0x06, 0x06, 0x0e, 0x3c, 0x0c, 0x04},
                               fog = {0x01, 0x01, 0x09, 0x02, 0x75, 0x04, 0x03, 0x1f, 0x04, 0x07, 0x0b, 0x03, 0x00, 0x1d, 0x06, 0x03},
                               box = {0x3a, 0x07, 0x3c, 0x08, 0x1b, 0x00, 0x05, 0x07, 0x0e, 0x7a, 0x1d, 0x1a, 0x01, 0x14, 0x05, 0x0b};
    own::ClearLook l;
    auto g = std::make_unique<Game>();
    CHECK(!look(*g, l));                                  // a solid material
    named(*g, {1, 2, 3});
    CHECK(!look(*g, l));                                  // or one that we do not know
    named(*g, water);
    g->definition.number(0xb16513d3556d05b3, 1);          // water: how fast it drifts, the colour of the deep, its look at the shore
    g->definition.number(0x0d64d6ed198ac559, 2);
    g->definition.number(0x7a0849538850e053, 0);
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::Water);
    CHECK_EQ(l.speed[0], 3.0f);
    CHECK_EQ(l.deep[1], 0.5f);
    CHECK_EQ(l.shore[0], 0.0f);
    CHECK_EQ(l.shore[2], 3.0f);
    CHECK_EQ(l.waves, handle(101, 8, 0x2000));
    CHECK_EQ(l.repeat[0][1], 3.0f);
    CHECK_EQ(l.repeat[2][1], 1.0f);
    CHECK(l.replaces);                                    // blending is off, and then on
    put(g->material, 400, uint32_t{1});
    CHECK(look(*g, l) && !l.replaces);
    g->numbers[1] = 4;                                    // an animated number
    CHECK(look(*g, l) && l.speed[0] == 4.0f && l.shore[2] == 4.0f);
    named(*g, bent);
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::Water && l.speed[0] == 4.0f && l.sheen && l.sky_mirror == 1.0f);
    // It bends the ground where the model is marked as water: an option of the pass that draws it, the 11th. Each value has a mark that it is set, and the
    // number of one that was never set is whatever was there.
    const std::array<uint64_t, 4> options = {0x8411de3f9fbe4b79, 0, 0x4f2d0e7ffb47a559, 1};
    std::array<uint32_t, 4> set = {23830784, 0, 23830784, 0};
    alignas(8) uint8_t pass[240] = {};
    put(pass, 176, addr(set.data()));
    put(pass, 184, addr(set.data() + 4));
    put(pass, 224, addr(options.data()));
    put(pass, 232, addr(options.data() + 4));
    std::array<uint64_t, 6> slots = {0, 0, ~uint64_t{0}, addr(pass), 0, 11};
    g->range(264, slots);
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::Water && l.sheen);
    set[2] = set[3] = 1;
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::BentWater && l.sheen);
    slots[5] = 0;                                         // another pass says nothing about it
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::Water);
    slots[5] = 11;
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::BentWater && l.in_depth);
    // The pass for the depth is the 21st, with a byte of its own in the list: 0x0101 where a pass is on.
    slots = {addr(pass), 0, 11 | uint64_t{0x0101} << 32, addr(pass), 0, 21 | uint64_t{0x0101} << 32};
    CHECK(look(*g, l) && l.in_depth);
    slots[5] = 21 | uint64_t{0x0001} << 32;
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::BentWater && !l.in_depth);
    slots[5] = 21 | uint64_t{0x0101} << 32;
    // The game leaves it out of the depth where it has next to no colour of its own: everywhere, if it is clear at the shore and the depth changes nothing.
    const auto before = g->numbers;
    constexpr uint64_t kTint = 0x58a078ccb3dc3456, kRate = 0xd55fc9bf08dbb855;
    g->numbers = {0, 0, 0, 0, 0, 0, 1, 0};                // clear, and by the depth nothing
    g->definition.number(kTint, 1);
    g->definition.number(kRate, 5);
    CHECK(look(*g, l) && l.shallow[3] == 0 && l.depth[0] == 0 && !l.in_depth);
    g->numbers[5] = 0.5f;                                 // it gets its colour with the depth
    CHECK(look(*g, l) && l.in_depth);
    g->numbers[5] = 0;
    g->numbers[4] = 0.02f;                                // or has a little of it everywhere
    CHECK(look(*g, l) && l.in_depth);
    g->numbers = before;
    CHECK(look(*g, l));
    named(*g, {0x00, 0x0a, 0x05, 0x02, 0x06, 0x09, 0x1c, 0x16, 0x1f, 0x18, 0x03, 0x00, 0x1d, 0x0f, 0x00, 0x0b});
    CHECK(look(*g, l) && l.kind == own::ClearLook::Kind::Water && l.sheen);   // it mirrors twice and bends nothing
    // Only this kind reads how much it mirrors and the least light on its waves. Both have the least light in shadow.
    g->definition.number(0xf1b9cbced7654c01, 1);
    g->definition.number(0x9c6f6fc7f623b23b, 4);
    g->definition.number(0x2a7ef559af5cbaf3, 3);
    CHECK_EQ(l.people, 1.0f);
    g->definition.number(0x4e351b3052d00cc3, 4);
    CHECK(look(*g, l) && l.people == 0.25f);
    CHECK(look(*g, l) && l.sky_mirror == 4.0f && l.least_day == 0.25f && l.least_sun == 0.5f);
    named(*g, water);
    CHECK(look(*g, l) && !l.sheen && l.sky_mirror == 1.0f && l.least_day == 0.0f && l.least_sun == 0.5f);
    // Fog has one power or two, a thing of its look and not of the numbers that are there.
    auto f = std::make_unique<Game>();
    f->definition.number(0xbdc9995a7bab22e2, 1);
    f->definition.number(0x64ade7dfae7b3eda, 0);
    f->definition.number(0x4bfb8ab9790919d9, 3);
    f->definition.number(0xc69c68e875fc8354, 4);
    named(*f, fog);
    CHECK(look(*f, l) && l.kind == own::ClearLook::Kind::Fog);
    CHECK(l.fog[0] == 2.0f && l.fog[1] == 3.0f && l.fog[2] == 3.0f && l.fog[3] == 1.0f);
    named(*f, box);
    CHECK(look(*f, l) && l.kind == own::ClearLook::Kind::FogBox);
    CHECK(l.fog[1] == 3.0f && l.fog[2] == 0.5f && l.fog[3] == 0.25f);
    // A picture for the whole screen, with an exposure value: 3 is 8 times as much light as none.
    auto p = std::make_unique<Game>();
    p->definition.number(0xe2b1f4970a369feb, 1);
    named(*p, {0x3a, 0x1b, 0x7b, 0x3a, 0x0b, 0x3b, 0x08, 0x0b, 0x00, 0x09, 0x04, 0x7c, 0x18, 0x39, 0x29, 0x1d});
    CHECK(look(*p, l) && l.kind == own::ClearLook::Kind::Picture);
    CHECK_EQ(l.picture, frame(*p).layers[0].color);
    CHECK(l.picture && std::abs(l.level - 0.08f) < 1e-6f);
    const own_read::MaterialKind kind = own_read::own_material_kind(addr(f->material));
    CHECK(kind.look == 0xace66bf500a2b503 && kind.definition == 0);   // this definition has no name
}

// The kinds of solid things that few places have. Every number's value is its index, every texture's id is its place.
// Things that pictures move: the numbers, the row of the present moment, and a clock that is all that changes.
// The hashes are those of the game's own definitions, and what our log of unknown names printed, not values that we worked out from the names.
NXTEST(moved_by_pictures) {
    constexpr uint64_t kMoment = 0x58e2c72d70f1a8fb, kSpeed = 0x089e8298f2a89611, kMoments = 0x9fcb8301910cc752, kFrom = 0x4688dbf70f242380, kTo = 0x63ee4f8e402717a2,
                       kFine = 0xeab2f6082a8afffc, kMetal = 0x8f071ed20034f320, kSmooth = 0x70315d2dbaf8217b, kTint = 0x24d7d28718b9db18;
    const std::vector<uint8_t> soft = {0x0c, 0x0f, 0x0a, 0x06, 0x09, 0x2c, 0x02, 0x7f, 0x39, 0x1b, 0x0a, 0x3d, 0x10, 0x0e, 0x00, 0x04},
                               pieces = {0x00, 0x0d, 0x0c, 0x0f, 0x05, 0x0d, 0x3b, 0x05, 0x0f, 0x05, 0x1a, 0x17, 0x1d, 0x01, 0x00, 0x3c},
                               melted = {0x07, 0x07, 0x07, 0x04, 0x06, 0x28, 0x7e, 0x18, 0x17, 0x16, 0x0e, 0x05, 0x10, 0x2e, 0x13, 0x06};
    auto g = std::make_unique<Game>();
    auto kind = std::make_unique<Definition>();
    kind->number(kMoment, 0);
    kind->number(kSpeed, 1);
    kind->number(kMoments, 2);
    kind->number(kFrom, 3);
    kind->number(kTo, 4);
    kind->texture(0x7f3283a5, 0);
    kind->texture(0x540bd51c, 1);
    put(g->material, 8, addr(kind->bytes));
    g->numbers = {0, 0.5f, 8, -1, 3, 0.25f, 0.75f, 0};
    CHECK(!caster(*g).shaped);
    CHECK(frame(*g).sway == own::Sway::None);
    named(*g, soft);
    CHECK(caster(*g).shaped);
    own::Material m = frame(*g);
    CHECK(m.sway == own::Sway::Soft && m.layers[1].color == handle(100, 7, 0x1000) && m.layers[2].color == handle(101, 8, 0x2000) && !m.layers[3].color);
    CHECK(m.extra[0] == -0.125f && m.extra[1] == -1.0f && m.extra[2] == 4.0f && m.extra[3] == 1 / 255.0f && m.extra[4] == 1.0f);   // the last row
    // A row is there from just after its number up to the next one, at half the speed.
    for (const auto& [moment, row] : {std::pair{0.5f, 0}, {2.0f, 0}, {2.5f, 1}, {4.0f, 1}, {15.5f, 7}, {16.0f, -1}, {17.0f, 0}, {160.5f, 0}}) {
        g->numbers[0] = moment;
        CHECK_EQ(frame(*g).extra[0], static_cast<float>(row) * 0.125f);
    }
    g->numbers[1] = 1;                                    // another speed as well
    g->numbers[0] = 2.5f;
    CHECK_EQ(frame(*g).extra[0], 0.25f);
    m = frame(*g);
    g->numbers[0] = 3.5f;                                 // only the clock: all else stays as it was
    own::Material later = frame(*g);
    CHECK_EQ(later.extra[0], 0.375f);
    later.extra[0] = m.extra[0];
    CHECK(later == m);
    g->numbers[0] = std::numeric_limits<float>::infinity();
    CHECK_EQ(frame(*g).extra[0], -0.125f);
    g->numbers[0] = 1;
    CHECK_EQ(frame(*g).extra[0], 0.0f);
    named(*g, pieces);
    CHECK(frame(*g).sway == own::Sway::Pieces);
    // What has no textures has its smoothness in numbers, and a picture that says where in the others to look.
    named(*g, melted);
    kind = std::make_unique<Definition>();
    kind->number(kFine, 4);
    kind->number(kMetal, 5);
    kind->number(kSmooth, 6);
    kind->number(kTint, 1);
    kind->texture(0x98a3eb1d, 0);
    kind->texture(0xe2bd81f4, 1);
    put(g->material, 8, addr(kind->bytes));
    m = frame(*g);
    CHECK(m.sway == own::Sway::Melted && m.layers[1].normal == handle(100, 7, 0x1000) && m.layers[3].color == handle(101, 8, 0x2000) && !m.layers[0].color);
    CHECK(m.extra[3] == 1 / 2048.0f && m.extra[4] == 1.0f && m.extra[5] == 8.0f && m.extra[8] == 0.25f && m.extra[9] == 0.25f);
}

NXTEST(solid_kinds) {
    std::array<float, 64> values;
    for (size_t i = 0; i < values.size(); ++i) values[i] = static_cast<float>(i);
    std::array<Game::Entry, 12> textures;
    std::array<uint64_t, 12> samplers = {};
    auto g = std::make_unique<Game>();
    for (size_t i = 0; i < textures.size(); ++i) textures[i] = {addr(&g->objects[0]), i + 1};
    g->range(24, values);
    g->range(80, textures);
    g->range(104, samplers);
    const auto id = [](uint32_t place) { return handle(place + 1, 0, 0x1000); };
    using Names = std::vector<std::pair<uint64_t, int32_t>>;
    std::unique_ptr<Definition> kind;
    const auto is = [&](const Names& numbers, const Names& pictures) {
        kind = std::make_unique<Definition>();
        for (const auto& [hash, index] : numbers) kind->number(hash, index);
        for (const auto& [hash, index] : pictures) kind->texture(static_cast<uint32_t>(hash), index);
        put(g->material, 8, addr(kind->bytes));
        return frame(*g);
    };
    constexpr uint64_t kColor1 = 0x258e988b, kColor2 = 0xbc87c931, kMask = 0xead4a4b0, kBlendMask = 0xe8f2e52c;

    // A tint for all of it, which only one look has. Another one is black and has holes by the red of its picture.
    const Names plain = {{kScaleU, 5}, {kScaleV, 6}, {0x24d7d28718b9db18, 7}};
    own::Material whole = is(plain, {{kColor, 0}});
    CHECK(whole.blend == own::Blend::None && !whole.cut_out && whole.reflectance == 0.5f);
    named(*g, {0x0e, 0x0e, 0x09, 0x04, 0x08, 0x31, 0x1e, 0x1e, 0x02, 0x0a, 0x0c, 0x0a, 0x2b, 0x03, 0x0b, 0x04});
    whole = is(plain, {{kColor, 0}});
    CHECK(whole.blend == own::Blend::Tint && !whole.mask && !whole.cut_out && whole.reflectance == 0.5f);
    CHECK(whole.added[0] == 7.0f && whole.added[1] == 8.0f && whole.added[2] == 9.0f && whole.surface_scale[0] == 5.0f && whole.surface_scale[1] == 6.0f);
    named(*g, {0x38, 0x07, 0x01, 0x1b, 0x05, 0x1a, 0x07, 0x07, 0x0d, 0x1b, 0x0e, 0x1d, 0x04, 0x19, 0x01, 0x3d});
    whole = is(plain, {{kColor, 0}});
    CHECK(whole.blend == own::Blend::Tint && !whole.mask && whole.cut_out && whole.cut_by_red && whole.reflectance == 0 && whole.layers[0].uv_scale[1] == 6.0f);
    CHECK(whole.added[0] == 0 && whole.added[1] == 0 && whole.added[2] == 0);
    named(*g, {1, 2, 3});

    // Three layers, the first with real depth, if there is a picture that has its height.
    const Names depth = {{kScaleU, 5}, {kScaleV, 6}, {0x2c01c023af93936b, 7}, {0x79c8828d1f3db6fa, 8}, {0x7c4eba38358269ef, 9}, {0xcff4ad287ff58ae9, 10}};
    own::Material ground = is(depth, {{kColor, 0}, {kColor1, 1}, {kColor2, 2}, {kBlendMask, 3}, {0x04506c01, 4}});
    CHECK(ground.blend == own::Blend::Mask && ground.mask == id(3) && ground.layers[0].surface == id(4) && ground.deep);
    CHECK(ground.extra[0] == 7.0f && ground.extra[1] == 8.0f && ground.extra[2] == 9.0f && ground.extra[3] == 10.0f);
    CHECK(!is(depth, {{kColor, 0}, {kColor1, 1}, {kColor2, 2}, {kBlendMask, 3}}).deep);
    CHECK(!is(plain, {{kColor, 0}, {kColor1, 1}, {kColor2, 2}, {kBlendMask, 3}, {0x04506c01, 4}}).deep);

    // Terrain: four layers, and its place.
    const Names terrain = {{kScaleU, 5}, {kScaleV, 6}, {0x3a9ee2d33d41e19b, 7}, {0x87065a733ab3bb3a, 10}, {0x988ca0462da8a124, 20}, {0xffbc48584c9901e2, 0}, {0x5a4917860d996ff6, 9}};
    const Names four = {{kColor, 0}, {kColor1, 1}, {kColor2, 2}, {0xcb80f9a7, 3}, {0xe8f2e52c, 4}, {0x0529140e, 5}};
    own::Material m = is(terrain, four);
    CHECK(m.blend == own::Blend::Terrain && m.mask == id(4) && m.mask_at_uv && !m.tiled);
    CHECK(m.layers[3].color == id(3) && m.layers[3].normal == id(5) && m.layers[3].uv_scale[0] == 7.0f && m.layers[1].color == id(1));
    CHECK(m.extra[0] == 10.0f && m.extra[1] == 12.0f && m.extra[2] == 20.0f && m.extra[3] == 22.0f);
    named(*g, {0x0a, 0x2e, 0x19, 0x04, 0x0d, 0x74, 0x1f, 0x09, 0x04, 0x15, 0x03, 0x03, 0x15, 0xf8, 0x00, 0x3e});   // without repeats
    m = is(terrain, four);
    CHECK_EQ(m.tiled, 14u);                               // the first number is 0: not this layer
    CHECK(m.tiling[0] == 5.0f && m.tiling[1] == 6.0f);
    Names own_net = terrain;
    own_net.push_back({0x3c8c7a15cc264849, 1});
    CHECK_EQ(is(own_net, four).tiling[1], 9.0f);

    // The uses of a detail mask go by the look: two layers, a layer on what faces one way, a tint.
    const Names detail = {{0x6b63d465d6bbcbbc, 1}, {0xad13947967d4aa2a, 0}, {0xba2c69680a888231, 0}, {0xbff2ace3c4609192, 2}, {0xd27f451670c3c44b, 8}};
    const Names layers = {{kColor, 0}, {kColor1, 1}, {0x34aef3a7, 2}, {kMask, 3}, {0xc9d091ef, 4}};
    named(*g, {1, 2, 3});
    m = is(detail, layers);
    CHECK(m.blend == own::Blend::Detail && m.layers[2].color == id(2) && !m.mask_at_uv && m.surface_scale[0] == 8.0f);
    named(*g, {0x3b, 0x06, 0x03, 0x03, 0x0e, 0x38, 0x00, 0x06, 0x04, 0x00, 0x0c, 0x3d, 0x0a, 0x0c, 0x02, 0x0a});
    m = is(detail, layers);
    CHECK(m.blend == own::Blend::Pair && m.layers[1].color == id(1) && !m.layers[2].color && m.detail_normal == id(4));
    named(*g, {0x08, 0x0c, 0x05, 0x1d, 0x06, 0x01, 0x00, 0x03, 0x09, 0x0f, 0x09, 0x1f, 0x1c, 0x00, 0x0a, 0x04});
    m = is(detail, layers);
    CHECK(m.blend == own::Blend::Slope && m.extra[0] == 1.0f && m.extra[1] == 0.0f && m.extra[2] == 0.0f && m.extra[3] == 1.0f);
    named(*g, {0x06, 0xf8, 0x1d, 0x04, 0x01, 0x0c, 0x03, 0x03, 0x00, 0x08, 0x02, 0x1d, 0x19, 0x0c, 0x01, 0x00});
    m = is(detail, layers);
    CHECK(m.blend == own::Blend::Tint && !m.mask_at_uv && m.added[0] == 2.0f && m.added[2] == 4.0f);
    m = is({{0x24d7d28718b9db18, 3}, {kScaleU, 2}}, {{kColor, 0}, {kMask, 1}});   // cloth: no second layer at all
    CHECK(m.blend == own::Blend::Tint && m.mask_at_uv && m.added[0] == 3.0f && m.surface_scale[0] == 2.0f);

    // Two colours of light and a pattern. A strength of 0 stops the pattern, not the light.
    named(*g, {1, 2, 3});
    const Names glow = {{kGlow, 1}, {kGlowStops, 0}, {0x003096cb533455a5, 8}, {0xd4c5834cffc7e63a, 12}, {0xbb8e50e65e9c7afd, 13}};
    m = is(glow, {{kColor, 0}, {0x09543ea2, 1}, {0x32de4709, 2}});
    CHECK(m.pattern == id(2) && m.glow_mask == id(1) && m.glow[0] == 1.0f && m.extra[0] == 8.0f && m.extra[3] == 4.0f && m.extra[4] == 13.0f && m.extra[6] == 12.0f);
    values[4] = 0;
    m = is(glow, {{kColor, 0}, {0x09543ea2, 1}, {0x32de4709, 2}});
    CHECK(m.glow[0] == 1.0f && m.extra[3] == 0.0f);
    values[4] = 4;
    Names repeated = glow;                                // its first repeat counts twice, and once for the pattern
    repeated.push_back({kScaleU, 2});
    m = is(repeated, {{kColor, 0}, {0x09543ea2, 1}, {0x32de4709, 2}});
    CHECK(m.layers[0].uv_scale[0] == 4.0f && m.layers[0].uv_scale[1] == 1.0f && m.extra[4] == 26.0f);
    // In stops it is given as it is shown, unless its fourth number is 0. In the other unit it is light.
    CHECK(!m.glow_as_shown);                              // no unit
    CHECK(is({{kGlow, 1}, {kGlowStops, 1}, {kGlowUnit, 0}}, {{kColor, 0}}).glow_as_shown);
    CHECK(!is({{kGlow, 1}, {kGlowStops, 1}, {kGlowUnit, 1}}, {{kColor, 0}}).glow_as_shown);
    // Of an amount the game adds a hundredth to what a white surface gives back, 1/pi of the light that falls on it. In ours that surface gives back all.
    m = is({{kGlow, 1}, {kGlowStops, 1}, {kGlowUnit, 1}, {0x5210dbf4b73ac931, 6}}, {{kColor, 0}});
    CHECK(std::abs(m.glow[1] - 2 * 4 * 0.06f / 0.31830989f) < 1e-4f);
    values[4] = 0;
    CHECK(!is({{kGlow, 1}, {kGlowStops, 1}, {kGlowUnit, 0}}, {{kColor, 0}}).glow_as_shown);
    values[4] = 4;

    // The wind, by the numbers that are there.
    CHECK(is({{0xc0cf4e495a37ead9, 1}, {0x95536583fa90c276, 2}, {0x56e256343f18f60c, 5}}, {{kColor, 0}}).sway == own::Sway::Cloth);
    CHECK(frame(*g).extra[3] == 4.0f && frame(*g).extra[4] == 5.0f);
    m = is({{0xc0cf4e495a37ead9, 1}, {0x1c05c24223b46e88, 2}, {0xa38c6d5fdddc37d5, 3}}, {{kColor, 0}});
    CHECK(m.sway == own::Sway::Leaf && m.extra[0] == 2.0f && m.extra[6] == 4.0f && m.extra[7] == 1.0f && m.extra[8] == 1.0f);
    CHECK_EQ(is({{0xc0cf4e495a37ead9, 1}, {0x1c05c24223b46e88, 2}, {0x4c4484f02172a432, 3}}, {{kColor, 0}}).extra[8], 3.0f);
    const Names grass = {{0xaeb88873b6c3397a, 1}, {0x95536583fa90c276, 7}, {0x8429c0704d925857, 9}, {0x3329387530a687f8, 0}, {0x3419a55d3b6d4aef, 2}};
    m = is({{0xaeb88873b6c3397a, 1}, {0x95536583fa90c276, 7}, {0x8429c0704d925857, 9}}, {{kColor, 0}});
    CHECK(m.extra[13] == 0.0f && m.extra[14] == 0.5f && m.extra[15] == 1.5f);   // it goes close to the camera also without numbers of its own
    named(*g, {0x07, 0x1a, 0x06, 0x0c, 0x07, 0x0f, 0x1f, 0x0d, 0x02, 0x13, 0x01, 0x01, 0x0a, 0x0c, 0x0c, 0x11});
    m = is(grass, {{kColor, 0}});
    CHECK(m.extra[13] == 1.0f && m.extra[14] == values[0] + 0.5f && m.extra[15] == values[2] + 0.5f);   // the far version: a card
    named(*g, {1, 2, 3});
    CHECK(m.sway == own::Sway::Grass && m.extra[2] == 3.0f && m.extra[4] == 7.0f && m.extra[12] == 9.0f);
    CHECK(m.casts == own::Casts::Grass && !m.no_corners && m.no_shapes);
    CHECK(m.cut_out);
    m = is({}, {{kColor, 0}});
    CHECK(m.sway == own::Sway::None && !m.cut_out);

    // What the sun comes through, and that a shadow darkens neither leaves nor a cloth with a tint for all of it there.
    constexpr uint64_t kThrough = 0x9d9c3511fb0fefa6;
    values[3] = 0.5f;
    values[4] = 0.25f;
    m = is({{kThrough, 3}}, {{kColor, 0}});   // 0.5
    CHECK(m.through == 0.5f && m.through_shaded);
    m = is({{kThrough, 4}, {0x24d7d28718b9db18, 3}}, {{kColor, 0}, {kMask, 1}});
    CHECK(m.through == 0.25f && !m.through_shaded);
    m = is({{kThrough, 3}, {0x7e6e5e7d56f3a2c9, 4}}, {{kColor, 0}});
    CHECK(m.through == 0.5f && !m.through_shaded && m.casts == own::Casts::Leaves);
    CHECK_EQ(is({}, {{kColor, 0}}).through, 0.0f);

    // Only leaves have the number that keeps the darkness of corners away, and they cast short shadows whatever it says.
    constexpr uint64_t kCorners = 0x7e6e5e7d56f3a2c9;
    m = is({}, {{kColor, 0}});
    CHECK(m.casts == own::Casts::Nothing && !m.no_corners);
    m = is({{kCorners, 4}}, {{kColor, 0}});   // 0.25
    CHECK(m.casts == own::Casts::Leaves && m.no_corners);
    m = is({{kCorners, 3}}, {{kColor, 0}});   // 0.5
    CHECK(m.casts == own::Casts::Leaves && !m.no_corners && !m.no_shapes);
    // Whether people behind it show as coloured shapes: not when it says so, and not while less than all of it is there.
    CHECK(!is({{0x013c4626a3f24897, 3}}, {{kColor, 0}}).no_shapes);   // 0.5
    CHECK(is({{0x013c4626a3f24897, 1}}, {{kColor, 0}}).no_shapes);    // 1
    CHECK(is({{0x3ff758cbecc8897a, 4}}, {{kColor, 0}}).no_shapes);    // 0.25
    CHECK(!is({{0x3ff758cbecc8897a, 1}}, {{kColor, 0}}).no_shapes);   // 1
    values[3] = 3;
    values[4] = 4;

    // A thin film, with its noise. One that is not there at all is none.
    const Names film = {{0x48c8ad650e1f1793, 1}, {0x3b5b0877272145ac, 2}, {0x4f6a8807474ed05a, 3}, {0x02cf6fc83fbfe39b, 4}};
    m = is(film, {{kColor, 0}, {0x3c68b92d, 1}});
    CHECK(m.thin_film && m.pattern == id(1) && m.extra[0] == 1.0f && m.extra[3] == 2.0f && m.extra[4] == 3.0f && m.extra[12] == 4.0f);
    values[1] = 0;
    CHECK(!frame(*g).thin_film);
    values[1] = 1;

    // One that has no textures of the ground does without its look.
    // The game turns it on, in the pass that gives the look.
    const std::array<uint64_t, 2> option = {0xd0b0340a9a22b57b, 0};
    std::array<uint32_t, 2> value = {0, 1};
    alignas(8) uint8_t pass[240] = {};
    put(pass, 176, addr(value.data()));
    put(pass, 184, addr(value.data() + 2));
    put(pass, 224, addr(option.data()));
    put(pass, 232, addr(option.data() + 2));
    const std::array<uint64_t, 3> slot = {addr(pass), 0, 0};
    const Names on_ground = {{0x83212e7e3bd78310, 3}, {0xa391f86a60063df5, 10}, {0x78d4884c15fb22ba, 12}};
    const Names baked = {{kColor, 0}, {0x2d40d346, 1}, {0xf2e1e039, 2}, {0xf13939d2, 3}};
    CHECK_EQ(is(on_ground, baked).ground.color, 0ull);
    g->range(264, slot);
    CHECK_EQ(frame(*g).ground.color, 0ull);
    value[0] = 1;                                         // nothing but the option's number
    m = frame(*g);
    CHECK(m.ground.color == id(1) && m.ground.height == id(2) && m.ground.normal == id(3) && m.ground.rate[0] == 3.0f && m.ground.size[1] == 11.0f && m.ground.middle[0] == 12.0f);
    values[11] = 0;                                       // a ground without a size is none
    CHECK_EQ(frame(*g).ground.color, 0ull);
    values[11] = 11;
    CHECK_EQ(frame(*g).ground.color, id(1));
    textures[1].object = 0;
    CHECK_EQ(frame(*g).ground.color, 0ull);

    // The colour can have another name. With none that we know there is no colour, and nothing else fails.
    CHECK_EQ(is({}, {{0x3db95839, 2}}).layers[0].color, id(2));
    CHECK_EQ(is({}, {{0x12345678, 2}}).layers[0].color, 0ull);
}

NXTEST(lists_and_failures) {
    auto a = std::make_unique<Game>(), b = std::make_unique<Game>();
    b->numbers[0] = 4;
    std::vector<own::Material> world, people;
    for (int i = 0; i < 3; ++i) {
        world.clear();
        people.clear();
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(a->material), world), 0u);
        CHECK_EQ(own_read::own_material(addr(b->material), people), 0u);
        CHECK_EQ(own_read::own_material(addr(b->material), world), 1u);
        CHECK_EQ(own_read::own_material(addr(a->material), people), 1u);
        CHECK_EQ(own_read::own_material(addr(b->material), people), 0u);
        REQUIRE(world.size() == 2 && people.size() == 2);
        CHECK(world[1] == people[0] && world[0] == people[1]);
        CHECK_EQ(people[0].layers[0].uv_scale[0], 4.0f);
    }
    // Memory that is not there: this one is left out, the others are not, and it comes back.
    const auto good = addr(a->numbers.data());
    for (const uint64_t at : {uint64_t{0x10}, good}) {
        put(a->material, 24, at);
        put(a->material, 32, at + 32);
        world.clear();
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(a->material), world), at == good ? 0u : own::kNoMaterial);
        CHECK_EQ(own_read::own_material(0x20, world), own::kNoMaterial);
        CHECK_EQ(own_read::own_material(0, world), own::kNoMaterial);
        CHECK_EQ(own_read::own_material(addr(b->material), world), at == good ? 1u : 0u);
    }
    // More than are kept, over many frames.
    std::vector<std::unique_ptr<Game>> many;
    for (int i = 0; i < 60; ++i) many.push_back(std::make_unique<Game>());
    std::vector<uint8_t> copies(424 * 6000);
    for (int i = 0; i < 6000; ++i) std::memcpy(copies.data() + i * 424, many[i % 60]->material, 424);
    for (int round = 0; round < 4; ++round) {
        world.clear();
        own_read::own_materials_begin();
        many[7]->numbers[0] = 100.0f + round;
        own_read::own_materials_begin();
        for (int i = round * 1500; i < (round + 1) * 1500; ++i) CHECK_EQ(own_read::own_material(addr(copies.data() + i * 424), world), static_cast<uint32_t>(i - round * 1500));
        CHECK_EQ(world[7].layers[0].uv_scale[0], 100.0f + round);
        CHECK(world[8].layers[0].uv_scale[0] == 2.0f);
    }
}

// People: their colours come along at the same index, are kept and refreshed with the material, and do not reach the world's list.
NXTEST(people) {
    constexpr uint32_t kRamp = 0x8903ddf4, kHair = 0x2f489702, kMulti = 0x04506c01;
    constexpr uint64_t kTint = 0x58a078ccb3dc3456, kShade = 0x3e301c42b9899682, kFlash = 0x6421383d99debbe2;
    auto g = std::make_unique<Game>(), plain = std::make_unique<Game>();
    auto hair = std::make_unique<Definition>();
    hair->number(kTint, 0);
    hair->texture(kRamp, 0);
    hair->texture(kHair, 0);
    hair->texture(kMulti, 1);
    put(g->material, 8, addr(hair->bytes));
    for (int i = 0; i < 3; ++i) {
        g->numbers[1] = 3.0f + i;                         // the tint's green
        std::vector<own::Material> world, people;
        std::vector<own::CharacterColors> colors;
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(0x20, people, &colors), own::kNoMaterial);
        CHECK_EQ(own_read::own_material(addr(plain->material), people, &colors), 0u);
        CHECK_EQ(own_read::own_material(addr(g->material), people, &colors), 1u);
        CHECK_EQ(own_read::own_material(addr(g->material), world), 0u);
        REQUIRE(people.size() == 2 && colors.size() == 2 && world.size() == 1);
        CHECK(colors[0].kind == own::CharacterColors::Kind::Plain && colors[1].kind == own::CharacterColors::Kind::Hair);
        CHECK_EQ(colors[1].tint[0], 2.0f);
        CHECK_EQ(colors[1].tint[1], 3.0f + i);
        CHECK_EQ(people[1].layers[0].color, handle(101, 8, 0x2000));
        CHECK_EQ(people[1].layers[0].surface, handle(101, 8, 0x2000));
        CHECK_EQ(world[0].layers[0].color, 0ull);
    }

    // A crowd's hair turns grey with the others when its unit has acted. Its brows do not.
    char crowd[] = "Made-up_Mob", person[] = "Made-up";
    auto brow = std::make_unique<Definition>();
    brow->number(kTint, 0);
    brow->number(kShade, 0);
    for (Definition* d : {hair.get(), brow.get()}) d->number(kFlash, 0);   // every kind of person has it, and only then is the name looked at again
    brow->texture(kRamp, 0);
    brow->texture(kMulti, 1);
    for (const bool mob : {true, false}) {
        for (Definition* d : {hair.get(), brow.get()}) {
            put(d->bytes, 0, addr(mob ? crowd : person));
            put(g->material, 8, addr(d->bytes));
            std::vector<own::Material> people;
            std::vector<own::CharacterColors> colors;
            own_read::own_materials_begin();
            REQUIRE(own_read::own_material(addr(g->material), people, &colors) == 0u && colors.size() == 1);
            CHECK(colors[0].kind == (d == brow.get() ? own::CharacterColors::Kind::Brow : own::CharacterColors::Kind::Hair));
            CHECK_EQ(colors[0].keeps_color, mob && d == brow.get());
            CHECK_EQ(colors[0].crowd, mob);
        }
    }
}

// Plain hair has the numbers of the grains too, but only the matted kind shows them. The kinds differ in their name alone.
NXTEST(matted_hair) {
    auto g = std::make_unique<Game>();
    auto hair = std::make_unique<Definition>();
    hair->number(0x58a078ccb3dc3456, 0);   // tint
    hair->number(0x6421383d99debbe2, 0);   // the flash, which every kind of person has
    hair->number(0x75215dcc41d844e8, 1);   // grains, in powers of two
    hair->number(0x5e89b6b1cf0a84a5, 2);   // their share
    hair->texture(0x8903ddf4, 0);
    hair->texture(0x2f489702, 0);
    hair->texture(0x04506c01, 1);
    put(g->material, 8, addr(hair->bytes));
    // Made up, with the hash of the game's name for the matted kind.
    const char plain[] = "Made-up", matted[] = "\x0d\x0c\x06\x05\x01\x0b\x02\x06\x03\x31\x08\x0d\x1d\x04\x02\x0d";
    const auto noise = [&](const char* name, float size, float share) {
        put(hair->bytes, 0, addr(name));
        g->numbers[1] = size;
        g->numbers[2] = share;
        std::vector<own::Material> people;
        std::vector<own::CharacterColors> colors;
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(g->material), people, &colors), 0u);
        CHECK(colors.size() == 1 && colors[0].kind == own::CharacterColors::Kind::Hair);
        return colors.empty() ? std::pair{-1.0f, -1.0f} : std::pair{colors[0].hair_noise[0], colors[0].hair_noise[1]};
    };
    CHECK(noise(plain, 1, 0.5f) == std::pair(0.0f, 0.0f));
    CHECK(noise(matted, 1, 0.5f) == std::pair(200.0f, 0.5f));
    CHECK(noise(matted, -1, 0.25f) == std::pair(50.0f, 0.25f));
    CHECK(noise(matted, 1, 0) == std::pair(0.0f, 0.0f));
    CHECK(noise(matted, 1, 3) == std::pair(200.0f, 1.0f));
    CHECK(noise(matted, 1000, 0.5f) == std::pair(0.0f, 0.0f));
    CHECK(noise(plain, 1, 0.5f) == std::pair(0.0f, 0.0f));
}

// Every kind of person has a glow's colour and amount among its numbers. Only cloth shows them, and not a crowd's: hair with an amount left in its
// material was flat white.
NXTEST(only_cloth_glows) {
    using Kind = own::CharacterColors::Kind;
    constexpr uint32_t kRamp = 0x8903ddf4, kMulti = 0x04506c01;
    struct Case { Kind kind; uint64_t number; uint32_t textures[2]; };
    const Case cases[] = {{Kind::Hair, 0, {0x2f489702, 0}}, {Kind::Eye, 0, {0xe7e483ed, 0xf2296e50}}, {Kind::Face, 0, {0x72ccb7cd, 0}},
                          {Kind::Skin, 0x4c531929198fbb2c, {}}, {Kind::Brow, 0x3e301c42b9899682, {}}, {Kind::Cloth, 0x461f6a2ccc9636aa, {0xb1c155ee, 0}}};
    auto g = std::make_unique<Game>();
    g->numbers = {2, 3, 1, 1, 1, 0.753f, 6, 0};         // the glow is white where nothing else is said
    for (const Case& x : cases) {
        auto d = std::make_unique<Definition>();
        d->number(0x58a078ccb3dc3456, 0);               // tint
        d->number(0x6421383d99debbe2, 0);               // the flash, which every kind of person has
        d->number(kGlow, 2);
        d->number(0x5210dbf4b73ac931, 6);               // stops, of which cloth takes three off
        if (x.number) d->number(x.number, 7);
        d->texture(kRamp, 0);
        d->texture(kColor, 0);
        d->texture(kMulti, 1);
        for (const uint32_t t : x.textures)
            if (t) d->texture(t, 1);
        put(g->material, 8, addr(d->bytes));
        for (const char* name : {"Made-up", "Made-up_Mob"}) {
            put(d->bytes, 0, addr(name));
            std::vector<own::Material> people;
            std::vector<own::CharacterColors> colors;
            own_read::own_materials_begin();
            REQUIRE(own_read::own_material(addr(g->material), people, &colors) == 0u && colors.size() == 1);
            CHECK(colors[0].kind == x.kind);
            const bool shows = x.kind == Kind::Cloth && !colors[0].crowd;
            for (const float v : people[0].glow) CHECK(std::abs(v - (shows ? 0.753f * 8 : 0.0f)) < 1e-5f);
        }
    }
}

NXTEST(woven_cloth) {
    auto g = std::make_unique<Game>();
    auto cloth = std::make_unique<Definition>();
    cloth->number(0x58a078ccb3dc3456, 0);   // tint
    cloth->number(0x6421383d99debbe2, 0);   // the flash, which every kind of person has
    cloth->number(0x461f6a2ccc9636aa, 5);   // the dissolve, which cloth has
    cloth->number(0xbc79721717fa5692, 1);   // the least of the grain
    cloth->number(0xd8d34f4f2f1b79db, 2);   // and the most
    cloth->number(0xab78efc59ea584b7, 3);   // how far its threads are turned
    cloth->number(0xcea152d967cdd123, 4);      // width of the lines inside it
    cloth->number(0x7ca5a7fc5c271dea, 0);      // how much denser it is toward its edge
    cloth->number(0x902910007b4836f3, 1);      // and where it mirrors: here the number that is the least of its grain too
    cloth->texture(0x8903ddf4, 0);
    cloth->texture(0xee205ba5, 0);
    put(g->material, 8, addr(cloth->bytes));
    const auto read = [&](const char* name, float low, float high, float turned = 90) {
        put(cloth->bytes, 0, addr(name));
        g->numbers[1] = low;
        g->numbers[2] = high;
        g->numbers[3] = turned;
        std::vector<own::Material> people;
        std::vector<own::CharacterColors> colors;
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(g->material), people, &colors), 0u);
        CHECK(colors.size() == 1 && colors[0].kind == own::CharacterColors::Kind::Cloth);
        return colors.empty() ? own::CharacterColors{} : colors[0];
    };
    for (int i = 0; i < 2; ++i) {   // the same tables, now of the one and now of the other
        const auto named = read("Made-up", 0.25f, 0.75f), crowd = read("Made-up_Mob", 0.25f, 0.75f);
        CHECK(named.features & own::CharacterColors::Woven);
        CHECK(named.weave[0] == 0.25f && named.weave[1] == 0.75f);
        CHECK(named.denser[0] == 2 && named.denser[1] == 0.25f && crowd.denser[1] == 0.25f);
        CHECK(!(crowd.features & own::CharacterColors::Woven));
        CHECK(crowd.weave[0] == 0 && crowd.weave[1] == 0);
    }
    CHECK_EQ(read("Made-up", 0, 1).weave[1], 1.0f);
    // Its highlight is laid nine tenths across the threads, a crowd's too, but that is another one.
    const auto up = read("Made-up", 0, 1), side = read("Made-up_Mob", 0, 1, 0);
    CHECK(std::abs(up.threads[0]) < 1e-6f && std::abs(up.threads[1] - 0.9f) < 1e-6f && !up.crowd);
    CHECK(side.threads[0] == 0.9f && side.threads[1] == 0 && side.crowd);
    // The lines inside it, as wide as the game wants them now. The rest of the factor is what its programs multiply by.
    const float was = std::exchange(g->numbers[4], 0.786f);
    CHECK(std::abs(read("Made-up", 0, 1).line - 1.7292f) < 1e-4f);
    g->numbers[4] = 0;
    CHECK_EQ(read("Made-up", 0, 1).line, 0.0f);
    g->numbers[4] = was;
}

NXTEST(character_maps) {
    using Color = own::CharacterColors;
    auto g = std::make_unique<Game>();
    auto& d = g->definition;
    d.number(0x58a078ccb3dc3456, 0);       // tint
    d.texture(0x8903ddf4, 1);              // ramp
    const auto read = [&] {
        own_read::own_materials_begin();
        std::vector<own::Material> materials;
        std::vector<Color> colors;
        CHECK_EQ(own_read::own_material(addr(g->material), materials, &colors), 0u);
        return colors.empty() ? Color{} : colors[0];
    };
    d.number(0x461f6a2ccc9636aa, 3);       // dissolve
    d.number(0x760b12ffd5bcd9c7, 0);       // noise tiling
    auto c = read();
    CHECK(c.kind == Color::Kind::Cloth && (c.features & Color::Dissolve));
    CHECK_EQ(c.volume, handle(101, 8, 0x2000));
    CHECK_EQ(c.dissolve[0], 0.5f);
    CHECK_EQ(c.dissolve[2], 3.0f);
    g->numbers[3] = 0;
    CHECK(!(read().features & Color::Dissolve));

    // The same definition storage now describes skin with a colour mask.
    d = {};
    d.number(0x58a078ccb3dc3456, 0);
    d.number(0xe5e92ed5fe58ee2a, 0);
    d.number(0x4c531929198fbb2c, 7);
    d.number(0x8eab6f66c87130ad, 1);
    d.texture(kColor, 0);
    d.texture(0x8903ddf4, 1);
    d.texture(0xc06202d8, 0);
    c = read();
    CHECK(c.kind == Color::Kind::Skin && (c.features & Color::BodyArt));
    CHECK_EQ(c.markings, handle(100, 7, 0x1000));
    CHECK_EQ(c.dyes[0][0], 3.0f);
    CHECK_EQ(c.colors[1][3], 0.0f);

    // Its nails, and how much of someone is there. A change of the level of detail takes nothing away.
    d.number(0x107d5de690e6878a, 1);
    d.number(0x876c1cc1819bbba7, 5);
    d.number(0x0a2e40d08bd0d2c8, 5);
    d.number(0x459fa7660ce1f10c, 6);
    const float five = std::exchange(g->numbers[5], 0.25f), six = std::exchange(g->numbers[6], 0.5f);
    c = read();
    CHECK(c.colors[1][0] == 3.0f && c.colors[1][3] == 0.25f);
    CHECK_EQ(c.coverage, 0.25f);
    g->numbers[5] = five;
    g->numbers[6] = six;

    // Scars and tattoos: the kind of skin with an option has them while that is on. Only the shader program tells that it has changed.
    d.texture(0xba76a176, 0);
    d.texture(0x241a450a, 1);
    d.texture(0x34895ef0, 1);
    d.number(0x8c1a55731eeac5cb, 0);
    d.number(0x5fd8a1fe2debe44c, 1);
    CHECK(!read().scar);
    struct Option { uint64_t name; int64_t number; };
    struct Value { uint32_t value, set; };
    const std::array<Option, 1> options = {{{0x238d19b154bcf1ce, 0}}};
    std::array<Value, 1> values = {{{0, 1}}};
    alignas(8) uint8_t pass[240] = {};
    put(pass, 136, uint64_t{0x1000});
    put(pass, 176, addr(values.data()));
    put(pass, 184, addr(values.data() + 1));
    put(pass, 224, addr(options.data()));
    put(pass, 232, addr(options.data() + 1));
    struct Slot { uint64_t pass, unused; int64_t number; };
    std::array<Slot, 1> slots = {{{addr(pass), 0, 3}}};
    g->range(264, slots);
    c = read();
    CHECK(!c.scar && !c.scar_normal && !c.tattoo);
    values[0].value = 1;
    put(pass, 136, uint64_t{0x2000});
    c = read();
    CHECK_EQ(c.scar, handle(100, 7, 0x1000));
    CHECK_EQ(c.scar_normal, handle(101, 8, 0x2000));
    CHECK_EQ(c.tattoo, handle(101, 8, 0x2000));
    CHECK(c.scar_color[0] == 2.0f && c.scar_color[1] == 3.0f && c.tattoo_color[0] == 3.0f && c.tattoo_color[1] == 1.0f);
    slots[0].number = 0;                                  // not a pass of people
    put(pass, 136, uint64_t{0x3000});
    CHECK(!read().tattoo);
    slots[0].number = 3;
    CHECK(read().tattoo != 0);
    values[0].value = 0;
    put(pass, 136, uint64_t{0x1000});
    CHECK(!read().tattoo);
    // The same pass says which special figure the person is, by a number.
    const std::array<Option, 2> two = {{{0x238d19b154bcf1ce, 1}, {0x1512dd3d8b77140d, 0}}};
    put(pass, 224, addr(two.data()));
    put(pass, 232, addr(two.data() + 2));
    for (const uint32_t number : {1u, 2u, 3u, 4u, 0u}) {
        values[0].value = number;
        put(pass, 136, uint64_t{0x5000 + number});
        CHECK_EQ(read().special, number > 3 ? 0u : number);
    }
    put(pass, 224, addr(options.data()));
    put(pass, 232, addr(options.data() + 1));
    values[0].value = 1;                                  // an option of another name
    put(pass, 136, uint64_t{0x5001});
    CHECK_EQ(read().special, 0u);
    values[0].value = 0;
    put(pass, 136, uint64_t{0x1000});
    CHECK(!read().tattoo);
    // Two kinds always have them, with one picture for a scar. The same names without such a kind are not read.
    d.texture(0xca536159, 1);
    d.texture(0x25ddef06, 0);
    CHECK(!read().scar);
    named(*g, {0x15, 0x32, 0x1e, 0x0a, 0x03, 0x0b, 0x09, 0x02, 0x0c, 0x3f, 0x03, 0x0b, 0x27, 0x1b, 0x1d, 0x06});
    c = read();
    CHECK(c.scar == handle(101, 8, 0x2000) && !c.scar_normal && c.tattoo == handle(100, 7, 0x1000));
    named(*g, {0x36, 0x13, 0x01, 0x38, 0x3b, 0x00, 0x17, 0x05, 0x3c, 0x12, 0x09, 0x0e, 0x19, 0x01, 0x10, 0x16});
    CHECK(read().scar != 0);

    d.texture(0xe7e483ed, 0);
    d.texture(0xf2296e50, 1);
    d.texture(0x699deac6, 0);
    c = read();
    CHECK(c.kind == Color::Kind::Eye && (c.features & Color::ExtraEye));
    CHECK_EQ(c.eye_detail, handle(100, 7, 0x1000));
}

// What a surface mirrors, and whether it takes the light of rooms as something indoors. Grass has neither number and is outdoors.
// The reader looks for a person's pass where it was the last time. Whatever the game does with the list meanwhile shows in the next frame.
NXTEST(passes_that_move) {
    struct Option { uint64_t name; int64_t number; };
    struct Value { uint32_t value, set; };
    struct Slot { uint64_t pass, unused; int64_t number; };
    struct Pass {
        alignas(8) uint8_t bytes[240] = {};
        std::array<Option, 2> options = {{{1, 1}, {0x238d19b154bcf1ce, 0}}};
        std::array<Value, 2> values = {{{0, 1}, {0, 1}}};
        Pass(uint64_t program, bool scar) {
            values[0].value = scar;
            put(bytes, 136, program);
            put(bytes, 176, addr(values.data()));
            put(bytes, 184, addr(values.data() + 2));
            put(bytes, 224, addr(options.data()));
            put(bytes, 232, addr(options.data() + 2));
        }
    };
    auto g = std::make_unique<Game>();
    auto& d = g->definition;
    d.number(0x58a078ccb3dc3456, 0);
    d.number(0xe5e92ed5fe58ee2a, 0);
    d.number(0x8c1a55731eeac5cb, 0);
    d.number(0x5fd8a1fe2debe44c, 1);
    d.texture(0x8903ddf4, 1);
    d.texture(0xba76a176, 0);
    d.texture(0x241a450a, 1);
    d.texture(0x34895ef0, 1);
    const auto scar = [&] {
        std::vector<own::Material> materials;
        std::vector<own::CharacterColors> colors;
        own_read::own_materials_begin();
        CHECK_EQ(own_read::own_material(addr(g->material), materials, &colors), 0u);
        return colors.size() == 1 && colors[0].scar != 0;
    };
    const auto off = std::make_unique<Pass>(0x1000, false), on = std::make_unique<Pass>(0x2000, true), other = std::make_unique<Pass>(0x3000, true);
    std::array<Slot, 3> list = {{{addr(other->bytes), 0, 1}, {addr(other->bytes), 0, 2}, {addr(off->bytes), 0, 3}}};
    g->range(264, list);
    CHECK(!scar());
    CHECK(!scar());

    off->values[0].value = 1;                             // another program in the same pass
    put(off->bytes, 136, uint64_t{0x1001});
    CHECK(scar());
    off->values[0].value = 0;
    put(off->bytes, 136, uint64_t{0x1000});
    CHECK(!scar());
    list[2].pass = addr(on->bytes);                       // another pass in the same entry
    CHECK(scar());
    list[2].pass = 0;
    CHECK(!scar());
    list[2].pass = addr(on->bytes);
    CHECK(scar());
    std::swap(list[0], list[2]);                          // the same list in another order
    CHECK(scar());
    list[0].pass = addr(off->bytes);
    CHECK(!scar());

    std::array<Slot, 2> moved = {{{addr(other->bytes), 0, 1}, {addr(on->bytes), 0, 3}}};
    g->range(264, moved);                                 // another list, and the old one says what it said
    CHECK(scar());
    moved[1].pass = addr(off->bytes);
    CHECK(!scar());
    moved[1].pass = addr(on->bytes);
    CHECK(scar());
    put(g->material, 272, addr(moved.data() + 1));        // it ends before the place where the pass was
    CHECK(!scar());
    g->range(264, moved);
    CHECK(scar());

    std::swap(on->options[0], on->options[1]);            // the option is at another place in its list
    put(on->bytes, 136, uint64_t{0x2001});
    CHECK(scar());
    on->options[0].number = 1;                            // and has another value, which is 0
    put(on->bytes, 136, uint64_t{0x2002});
    CHECK(!scar());
    on->options[0].number = 0;
    put(on->bytes, 136, uint64_t{0x2003});
    CHECK(scar());

    // The memory of the pass goes away and comes back, then that of the list.
    auto* const page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    REQUIRE(page);
    const auto back = [&](const void* what, size_t bytes) {
        REQUIRE(VirtualAlloc(page, 65536, MEM_COMMIT, PAGE_READWRITE) == page);
        std::memcpy(page, what, bytes);
    };
    back(on->bytes, sizeof on->bytes);
    moved[1].pass = addr(page);
    CHECK(scar());
    VirtualFree(page, 65536, MEM_DECOMMIT);
    CHECK(!scar());
    CHECK(!scar());
    back(on->bytes, sizeof on->bytes);
    CHECK(scar());
    moved[1].pass = addr(on->bytes);
    back(moved.data(), sizeof moved);
    put(g->material, 264, addr(page));
    put(g->material, 272, addr(page) + sizeof moved);
    CHECK(scar());
    VirtualFree(page, 65536, MEM_DECOMMIT);
    CHECK(!scar());
    back(moved.data(), sizeof moved);
    CHECK(scar());
    VirtualFree(page, 0, MEM_RELEASE);
}

NXTEST(mirrors_and_rooms) {
    auto g = std::make_unique<Game>();
    CHECK_EQ(frame(*g).reflectance, 0.5f);
    CHECK_EQ(frame(*g).indoors, 0.5f);
    g->definition.number(0xed5ac032cfec6f17, 4);
    g->definition.number(0x0ef0e0679f10a1f0, 3);
    g->numbers[3] = 0.75f;
    CHECK_EQ(frame(*g).reflectance, 0.25f);
    CHECK_EQ(frame(*g).indoors, 0.75f);
    g->numbers[3] = std::numeric_limits<float>::quiet_NaN();   // what is no number counts as not there
    g->numbers[4] = std::numeric_limits<float>::infinity();
    CHECK_EQ(frame(*g).reflectance, 0.5f);
    CHECK_EQ(frame(*g).indoors, 0.5f);
    CHECK(!frame(*g).indoors_in_mesh);
    named(*g, {0x0a, 0x06, 0x01, 0x01, 0x03, 0x07, 0x1a, 0x03, 0x7d, 0x2b, 0x1c, 0x34, 0x29, 0x07, 0x0c, 0x05});   // walls in one piece
    CHECK(frame(*g).indoors_in_mesh);
    g->numbers[3] = 0.75f;
    CHECK(!frame(*g).indoors_in_mesh);
    auto grass = std::make_unique<Game>();
    grass->definition.number(0xaeb88873b6c3397a, 0);
    CHECK(frame(*grass).sway == own::Sway::Grass);
    CHECK_EQ(frame(*grass).indoors, 0.0f);
    // A person outside the huts of a camp takes nothing from the light of rooms there, one inside takes theirs alone.
    auto person = std::make_unique<Game>();
    person->definition.number(0x4b7ca09e930d5bb7, 5);
    for (const float place : {0.0f, 1.0f, 0.5f}) {
        person->numbers[5] = place;
        CHECK_EQ(frame(*person).indoors, place);
    }
}

// The passes of a thing's material for the picture and for a list of the sun's casters, each with the option for the dots as the game sets it.
struct DotPasses {
    struct Option { uint64_t name; int64_t number; };
    struct Value { uint32_t value, set; };
    struct Slot { uint64_t pass, unused; int64_t number; };
    std::array<Option, 2> options = {{{1, 0}, {0x175fb2bc61032a8f, 1}}};
    std::array<std::array<Value, 2>, 2> values = {{{{{1, 1}, {0, 1}}}, {{{1, 1}, {0, 1}}}}};
    alignas(8) uint8_t passes[2][240] = {};
    std::array<Slot, 3> slots = {{{addr(passes[0]), 0, 0}, {0, 0, -1}, {addr(passes[1]), 0, kSunPass}}};
    explicit DotPasses(Game& g) {
        for (int i = 0; i < 2; ++i) {
            put(passes[i], 176, addr(values[i].data()));
            put(passes[i], 184, addr(values[i].data() + 2));
            put(passes[i], 224, addr(options.data()));
            put(passes[i], 232, addr(options.data() + 2));
        }
        g.range(264, slots);
    }
    DotPasses(const DotPasses&) = delete;
    void set(uint32_t picture, uint32_t sun) { values[0][1].value = picture; values[1][1].value = sun; }
};

// What stands in the camera's way fades out: the game changes two numbers of its material from frame to frame, and turns an option of its passes on.
NXTEST(fading) {
    auto g = std::make_unique<Game>();
    CHECK_EQ(frame(*g).whole, 1.0f);
    CHECK_EQ(frame(*g).fades_near, 0.0f);
    g->definition.number(0x3ff758cbecc8897a, 4);
    g->definition.number(0x38d1c773bf594b4c, 3);
    g->numbers[3] = 0.25f;
    g->numbers[4] = 0.75f;
    CHECK_EQ(frame(*g).fades_near, 0.0f);                 // numbers without the option
    CHECK_EQ(frame(*g).whole, 1.0f);
    struct Option { uint64_t name; int64_t number; };
    struct Value { uint32_t value, set; };
    const std::array<Option, 2> options = {{{1, 0}, {0x175fb2bc61032a8f, 1}}};
    std::array<Value, 2> values = {{{1, 1}, {0, 1}}};
    alignas(8) uint8_t pass[240] = {};
    put(pass, 176, addr(values.data()));
    put(pass, 184, addr(values.data() + 2));
    put(pass, 224, addr(options.data()));
    put(pass, 232, addr(options.data() + 2));
    struct Slot { uint64_t pass, unused; int64_t number; };
    std::array<Slot, 3> slots = {{{0, 0, -1}, {addr(pass), 0, 0}, {addr(pass), 0, 14}}};
    g->range(264, slots);
    CHECK_EQ(frame(*g).fades_near, 0.0f);                 // it is off
    values[1].value = 1;                                  // and nothing else changes
    CHECK_EQ(frame(*g).fades_near, 0.25f);
    CHECK_EQ(frame(*g).whole, 0.75f);
    put(pass, 224, ~uint64_t{0} - 31);                    // options up to the last address there is: an end, and no endless search
    put(pass, 232, ~uint64_t{0});
    CHECK_EQ(frame(*g).whole, 1.0f);
    put(pass, 224, addr(options.data()));
    put(pass, 232, addr(options.data() + 2));
    CHECK_EQ(frame(*g).whole, 0.75f);
    put(pass, 184, addr(values.data() + 1));              // a list that is too short
    CHECK_EQ(frame(*g).whole, 1.0f);
    put(pass, 184, addr(values.data() + 2));
    CHECK_EQ(frame(*g).whole, 0.75f);
    g->numbers[3] = 7;
    g->numbers[4] = -1;
    CHECK_EQ(frame(*g).fades_near, 1.0f);
    CHECK_EQ(frame(*g).whole, 0.0f);
}

// A thing that changes its level of detail has both for a while, and its material says how much is left of the old one.
NXTEST(changing_detail) {
    auto g = std::make_unique<Game>();
    CHECK_EQ(frame(*g).whole, 1.0f);
    CHECK_EQ(own_read::own_material_left(addr(g->material)), 1.0f);
    g->definition.number(0x459fa7660ce1f10c, 4);
    g->numbers[4] = 0.25f;
    CHECK_EQ(frame(*g).whole, 1.0f);                      // it is not in the camera's way
    CHECK_EQ(own_read::own_material_left(addr(g->material)), 0.25f);
    g->numbers[4] = -3;
    frame(*g);
    CHECK_EQ(own_read::own_material_left(addr(g->material)), 0.0f);
    g->numbers[4] = 0.75f;
    own_read::own_materials_begin();                      // only a shadow has it in this frame
    CHECK_EQ(own_read::own_material_left(addr(g->material)), 0.75f);
    CHECK_EQ(own_read::own_material_left(0), 1.0f);

    auto l = own_read::own_levels(2, 2, 0.5f);            // nothing changes
    CHECK(l[0].part == 2 && !l[0].dots && l[1].part == own_read::kNoPart);
    l = own_read::own_levels(2, 1, 0.5f);
    CHECK(l[0].part == 2 && l[0].dots == own::dots(0.5f, false) && l[1].part == 1 && l[1].dots == own::dots(0.5f, true));
    l = own_read::own_levels(2, 1, 1);                    // it begins
    CHECK(l[0].part == 2 && l[1].part == own_read::kNoPart);
    l = own_read::own_levels(2, 1, 0);                    // it ends
    CHECK(l[0].part == own_read::kNoPart && l[1].part == 1);
    l = own_read::own_levels(own_read::kNoPart, 1, 0.5f); // it had none, so it comes out of nothing
    CHECK(l[0].part == own_read::kNoPart && l[1].part == 1 && l[1].dots);
    l = own_read::own_levels(own_read::kNoPart, 1, -1);
    CHECK(l[0].part == 1 && !l[0].dots && l[1].part == own_read::kNoPart);
    CHECK_EQ(own_read::shadow_level(2, 1, 1), 2);         // it begins, or changes at once at the end
    CHECK_EQ(own_read::shadow_level(2, 1, 0.75f), 2);
    CHECK_EQ(own_read::shadow_level(2, 1, 0.25f), 1);
    CHECK_EQ(own_read::shadow_level(2, own_read::kNoPart, 0.25f), own_read::kNoPart);
    CHECK_EQ(own_read::shadow_level(own_read::kNoPart, 1, 0.75f), own_read::kNoPart);
    const float bad = std::numeric_limits<float>::quiet_NaN();
    CHECK(own::dots(bad, false) == own::dots(0, false) && own::dots(7, true) == own::dots(1, true) && own::dots(0, false) != 0);
}

// A texture or a number that our tables do not have is counted and named, once for each definition.
NXTEST(names_never_met) {
    auto g = std::make_unique<Game>();
    auto& d = g->definition;
    char name[] = "made-up kind";
    put(d.bytes, 0, addr(name));
    frame(*g);
    const uint32_t before = own_read::own_materials_unmet();
    d.number(0x9d9c3511fb0fefa6, 7);                      // known and not drawn yet, and one without a look
    d.number(0xa066dca17baa9243, 7);
    frame(*g);
    CHECK_EQ(own_read::own_materials_unmet(), before);
    d.number(0x1234567890abcdef, 7);
    d.texture(0x12345678, 1);
    CHECK_EQ(frame(*g).layers[0].color, handle(100, 7, 0x1000));   // the rest is drawn as before
    CHECK_EQ(own_read::own_materials_unmet(), before + 2);
    frame(*g);
    own_read::own_materials_begin();
    d.number(0x1234567890abcdee, 7);                      // a third, with the two in tables that are read anew
    frame(*g);
    CHECK_EQ(own_read::own_materials_unmet(), before + 3);
    name[0] = 'M';                                        // another kind has the same ones
    d.number(0x93c08c16237e2e2e, 7);
    frame(*g);
    CHECK_EQ(own_read::own_materials_unmet(), before + 7);
    // More than one line of the log holds, and as many as a table can have here.
    const uint32_t more = static_cast<uint32_t>(d.numbers.size() - d.number_count);
    while (d.number_count < d.numbers.size()) d.number(0xabc0000000000000 + d.number_count, 7);
    frame(*g);
    CHECK_EQ(own_read::own_materials_unmet(), before + 7 + more);
    // A long play-through: past what the log keeps apart, each one still counts.
    const uint64_t changed = d.numbers.size() - 8;
    for (uint64_t round = 1; round <= 60; ++round) {
        const uint32_t last = own_read::own_materials_unmet();
        for (uint64_t i = 8; i < d.numbers.size(); ++i) put(d.numbers[i].bytes, 8, 0xdef0000000000000 + round * 256 + i);
        frame(*g);
        CHECK_EQ(own_read::own_materials_unmet(), last + static_cast<uint32_t>(changed));
    }
}

// The game gives memory back in the middle of a read (own_read::guarded): nothing half read is ever used afterwards.
NXTEST(cut_short) {
    auto g = std::make_unique<Game>();
    frame(*g);
    g->numbers[0] = 6;
    g->textures[1].id = 300;
    static int calls;
    static uint64_t gone;                                 // an address of the game's with nothing there
    MEMORY_BASIC_INFORMATION info = {};
    for (gone = mem::kAliasBase; VirtualQuery(reinterpret_cast<const void*>(gone), &info, sizeof info) && info.State != MEM_FREE;)
        gone = addr(info.BaseAddress) + info.RegionSize;
    REQUIRE(info.State == MEM_FREE && gone < mem::kKernelBase);
    for (const int at : {1, 2}) {                         // the first and the second texture
        calls = at;
        own_read::own_texture_seen = [](uint64_t, uint64_t) {
            if (!--calls) (void)*reinterpret_cast<const volatile uint8_t*>(gone);
        };
        std::vector<own::Material> list;
        const bool whole = own_read::guarded([&] {
            own_read::own_materials_begin();
            own_read::own_material(addr(g->material), list);
        });
        own_read::own_texture_seen = nullptr;
        CHECK(!whole && list.empty());
    }
    const own::Material m = frame(*g);
    CHECK_EQ(m.layers[0].uv_scale[0], 6.0f);
    CHECK_EQ(m.layers[0].normal, handle(300, 8, 0x2000));
    CHECK(frame(*g) == m);
}

// The game gave a material of the last frame back, with its memory. A scene that does not use it does not look at it either.
NXTEST(given_back) {
    uint8_t* page = nullptr;                 // where the game's memory lies
    for (uint64_t at = mem::kAliasBase; !page && at < mem::kAliasBase + 0x10000000; at += 65536)
        page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    REQUIRE(page);
    const auto usual = std::exchange(own_read::snapshot_span, [](uint64_t at, uint64_t) { return at >= 0x10000; });
    const auto stays = std::make_unique<Game>(), goes = std::make_unique<Game>();
    std::memcpy(page, goes->numbers.data(), sizeof goes->numbers);
    put(goes->material, 24, addr(page));
    put(goes->material, 32, addr(page) + sizeof goes->numbers);
    const auto read = [](const Game& g) {
        std::vector<own::Material> list;
        const uint32_t n = own_read::faults();
        const bool whole = own_read::guarded([&] {
            own_read::own_materials_begin();
            own_read::own_material(addr(g.material), list);
        });
        CHECK_EQ(own_read::faults() - n, uint32_t{!whole});
        return whole && list.size() == 1;
    };
    CHECK(read(*stays));
    CHECK(read(*goes));
    VirtualFree(page, 65536, MEM_DECOMMIT);
    CHECK(read(*stays));                     // the last frame had the other one
    CHECK(!read(*goes));
    CHECK(read(*stays));
    own_read::snapshot_span = usual;
    VirtualFree(page, 0, MEM_RELEASE);
}

// There is no memory at one place or another while new materials are met: what is kept then is right, and the next frame has all of them.
NXTEST(no_memory) {
    std::vector<std::unique_ptr<Game>> kept;              // so that no address comes a second time: all are new to the reader
    int cut = 0;
    for (int at = 0, whole = 0; whole < 3; ++at) {        // until nothing is missing any more
        REQUIRE(at < 1000);
        const int before = cut;
        std::vector<Game*> all;
        for (int i = 0; i < 3; ++i) {
            all.push_back(kept.emplace_back(std::make_unique<Game>()).get());
            all.back()->numbers[0] = static_cast<float>(100 * at + i);
        }
        {
            std::vector<own::Material> list;
            test::t_until_no_memory = at;
            try {
                own_read::own_materials_begin();
                for (const Game* g : all) own_read::own_material(addr(g->material), list);
            } catch (const std::bad_alloc&) {
                ++cut;
            }
            test::t_until_no_memory = -1;
        }
        whole = cut == before ? whole + 1 : 0;
        for (int frames = 0; frames < 2; ++frames) {
            std::vector<own::Material> list;
            own_read::own_materials_begin();
            for (const Game* g : all) {
                const uint32_t n = own_read::own_material(addr(g->material), list);
                CHECK(n < list.size() && list[n].layers[0].uv_scale[0] == g->numbers[0]);
            }
        }
    }
    CHECK(cut > 10);
}

// One model in many places: a place that fades has copies of the materials, found by its look and the mesh's number.
NXTEST(material_of_a_place) {
    const auto at = [](const auto& v) { return reinterpret_cast<uint64_t>(&v); };
    std::array<uint64_t, 4> few = {0x1000, 0, 0x1010, 0}, one = {0x2000, 0, 0, 0};    // a material and its holder each
    std::array<uint64_t, 6> lists = {at(few), at(few) + 32, at(few) + 32, at(one), at(one) + 16, at(one) + 16};
    std::array<uint64_t, 64> owner = {};
    owner[49] = at(lists);
    owner[50] = at(lists) + sizeof lists;
    CHECK_EQ(own_read::place_material(at(owner), 0, 1), 0x1010u);
    CHECK_EQ(own_read::place_material(at(owner), 1, 0), 0x2000u);
    CHECK_EQ(own_read::place_material(at(owner), 1, 1), 0u);      // past the end of its list, and of the lists
    CHECK_EQ(own_read::place_material(at(owner), 2, 0), 0u);
    CHECK_EQ(own_read::place_material(at(owner), 0, -1), 0u);
    owner[49] = owner[50] = 0;
    CHECK_EQ(own_read::place_material(at(owner), 0, 0), 0u);
}

// A model with one mesh of one triangle in two levels of detail, which begin at vertex 0 and 1. It has one matrix and no skeleton.
struct OneMesh {
    static constexpr uint64_t kModes = own_read::kMain + 0x1b6c59c;   // the game's primitives
    struct Part { uint64_t ranges, reserved, index, unused; uint32_t offset, primitive, shift, more; int32_t base; uint16_t count, pad; };
    void* const page = VirtualAlloc(reinterpret_cast<void*>(kModes & ~uint64_t{0xffff}), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    alignas(16) std::array<uint8_t, 256> bytes = {};
    nvn::be::BufferData buffer = {at(bytes), sizeof bytes, 0, nvn::be::BufferData::kMagic};
    std::array<uint32_t, 2> range = {0, 3}, state = {12, 0};
    std::array<uint64_t, 2> index = {0, at(buffer)}, stream = {at(bytes), sizeof bytes}, renderers = {};
    uint32_t position = NVN_FORMAT_RGB32F;
    std::array<Part, 2> parts = {};
    alignas(8) uint8_t asset[96] = {}, data[48] = {}, ring[72] = {}, shape[112] = {}, renderer[80] = {}, model[608] = {};

    explicit OneMesh(const Game& g) {
        if (page) *reinterpret_cast<uint32_t*>(kModes) = NVN_DRAW_PRIMITIVE_TRIANGLES;
        for (int32_t i = 0; i < 2; ++i) parts[i] = {at(range), 0, at(index), 0, 0, 0, 1, 0, i, 1, 0};
        put(asset, 24, at(parts));
        put(asset, 91, uint8_t{2});
        put(ring, 8, at(buffer));
        put(data, 0, addr(asset));
        put(data, 8, uint8_t{1});
        put(data, 32, addr(ring));
        put(shape, 8, addr(data));
        put(shape, 72, at(position));
        put(shape, 80, at(state));
        put(shape, 88, uint16_t{0x101});
        put(renderer, 0, addr(shape));
        put(renderer, 16, addr(g.material));
        put(renderer, 56, at(stream));
        put(renderer, 64, at(stream) + sizeof stream);
        renderers.fill(addr(renderer));
        put(model, 576, at(renderers));
    }
    OneMesh(const OneMesh&) = delete;
    ~OneMesh() { if (page) VirtualFree(page, 0, MEM_RELEASE); }
    template <class T> static uint64_t at(const T& v) { return reinterpret_cast<uint64_t>(&v); }
};

// A thing that bends has both levels as well while it changes, with the same bones. Without a share of the change it keeps the old one to the end.
NXTEST(bending_thing_with_two_levels) {
    const auto g = std::make_unique<Game>();
    g->definition.number(0x459fa7660ce1f10c, 4);          // how much of the old level there is
    OneMesh one(*g);
    REQUIRE(one.page);
    const own_read::BendingMesh thing = {addr(one.model), addr(one.renderer), 0, 0};
    const auto begin = [&](int32_t old_part, float left) {
        g->numbers[4] = left;
        own_read::own_materials_begin();
        own_read::BendingMesh b = thing;
        b.part = old_part;
        return b;
    };

    own::Characters out;
    const auto levels = [&](int32_t old_part, int32_t new_part, float left) {   // of each mesh the part and its dots
        const auto b = begin(old_part, left);
        out = {};
        own_read::Reader r;
        CHECK(own_read::own_bending_mesh(r, b, new_part, out) && r.ok);
        std::vector<std::pair<int32_t, uint32_t>> all;
        for (const auto& m : out.meshes) {
            CHECK(m.scenery && m.id == out.meshes[0].id && m.material_index == 0);
            CHECK(!std::memcmp(&out.bones[m.pose.first], &out.bones[out.meshes[0].pose.first], sizeof(own::Bone)));   // one stiff matrix is copied, a skeleton is shared
            all.emplace_back(m.skin.geometry.base_vertex, m.dots);
        }
        return all;
    };
    using All = std::vector<std::pair<int32_t, uint32_t>>;
    CHECK(levels(1, 0, 0.75f) == All({{1, own::dots(0.75f, false)}, {0, own::dots(0.75f, true)}}));
    CHECK(levels(1, 0, 0) == All({{0, own::dots(0, true)}}));
    CHECK(levels(1, 1, 0.75f) == All({{1, 0}}));
    CHECK(levels(own_read::kNoPart, 0, 0.25f) == All({{0, own::dots(0.25f, true)}}));
    CHECK(levels(1, own_read::kNoPart, 0.25f) == All({{1, own::dots(0.25f, false)}}));
    out = {};                                             // the new level is damaged: neither is there, not one with holes
    own_read::Reader r;
    CHECK(!own_read::own_bending_mesh(r, begin(1, 0.5f), 2, out));
    CHECK(out.meshes.empty());

    // Its shadow has one of them, that of which there is more, as those of stiff things have. Each case is a map of the sun of its own here.
    out = {};
    own_read::own_character_sun(0, 0, 0, out);            // begins their lists
    const auto cast = [&](uint32_t map, int32_t old_part, int32_t new_part, float left) {   // the part, -1 when nothing is cast
        const auto b = begin(old_part, left);
        own_read::Reader shadows;
        CHECK(own_read::own_bending_shadow(shadows, b, new_part, map, kSunPass, out) && shadows.ok);   // none is no fault either
        int32_t part = -1;
        for (const auto& m : out.meshes) {
            if (!(m.sun_maps >> map & 1)) continue;
            CHECK(part < 0 && m.scenery);
            part = m.skin.geometry.base_vertex;
        }
        return part;
    };
    CHECK_EQ(cast(0, 1, 0, 0.75f), 1);
    CHECK_EQ(cast(1, 1, 0, 0.25f), 0);
    CHECK_EQ(cast(2, own_read::kNoPart, 0, 0.75f), -1);
    CHECK_EQ(cast(2, own_read::kNoPart, 0, 0.25f), 0);
    CHECK_EQ(cast(3, 1, own_read::kNoPart, 0.25f), -1);
    CHECK_EQ(cast(3, 1, own_read::kNoPart, 0.75f), 1);
    put(one.renderer, 16, uint64_t{0});                   // nothing says how far it is: the picture keeps the old level, and so does the shadow
    CHECK_EQ(cast(4, 1, 0, 0.25f), 1);
}

// A thing that gives way to the camera: whether its shadow goes with it is an option of the sun's own pass, whatever the picture's says.
NXTEST(shadow_of_what_fades) {
    const auto g = std::make_unique<Game>();
    g->definition.number(0x3ff758cbecc8897a, 4);          // how much of it is left
    g->definition.number(0x38d1c773bf594b4c, 3);          // how much it goes near the camera
    g->numbers[3] = 1;
    DotPasses passes(*g);
    OneMesh one(*g);
    REQUIRE(one.page);
    alignas(8) uint8_t callback[32] = {};
    put(callback, 0, own_read::kMain + 0x1ffdda8);        // the type of a single thing
    put(callback, 8, addr(one.model));
    // The dots of its shadow, -1: it has none. The same for a thing that bends.
    const auto shadow = [&](float left) {
        g->numbers[4] = left;
        own_read::own_materials_begin();
        own::Scene s;
        own_read::own_thing(addr(callback), false, s, kSunPass);
        CHECK(s.draws.size() <= 1 && s.materials.empty());   // it is solid, so its material is not asked for
        const int64_t stiff = s.draws.empty() ? -1 : int64_t{s.draws[0].dots};
        own::Characters out;
        own_read::own_character_sun(0, 0, 0, out);        // begins their lists
        own_read::Reader r;
        for (const uint32_t map : {0u, 2u}) CHECK(own_read::own_bending_shadow(r, {addr(one.model), addr(one.renderer), 0, 0}, 0, map, kSunPass, out) && r.ok);
        CHECK(out.meshes.size() <= 1 && (out.meshes.empty() || (out.meshes[0].scenery && out.meshes[0].sun_maps == 5)));
        CHECK_EQ(out.meshes.empty() ? -1 : int64_t{out.meshes[0].dots}, stiff);
        return stiff;
    };
    const auto half = int64_t{own::dots(0.5f, false)};
    CHECK_EQ(shadow(0.5f), 0);                            // the numbers alone say nothing
    passes.set(1, 2);                                     // a thing of the place, and somebody who walks
    CHECK_EQ(shadow(0.5f), 0);
    CHECK_EQ(shadow(0), 0);
    passes.set(1, 0);                                     // the same for a program that knows no more
    CHECK_EQ(shadow(0), 0);
    passes.set(0, 1);                                     // it goes by the sun's pass and not by the picture's
    CHECK_EQ(shadow(0.5f), half);
    passes.set(1, 1);
    CHECK_EQ(shadow(0.5f), half);
    CHECK_EQ(shadow(0.07f), int64_t{own::dots(0.07f, false)});
    CHECK_EQ(shadow(0.05f), -1);                          // the first of the sixteen steps
    CHECK_EQ(shadow(0), -1);
    CHECK_EQ(shadow(-1), -1);
    CHECK_EQ(shadow(0.97f), 0);                           // past the last one
    CHECK_EQ(shadow(1), 0);                               // close to the camera: that is for the picture only
    CHECK_EQ(shadow(std::numeric_limits<float>::quiet_NaN()), 0);
    // The picture goes by its own.
    g->numbers[4] = 0.5f;
    passes.set(0, 1);
    CHECK_EQ(frame(*g).whole, 1.0f);
    // People have another number for it.
    const auto somebody = std::make_unique<Game>();
    somebody->definition.number(0x0a2e40d08bd0d2c8, 4);
    somebody->numbers[4] = 0.25f;
    DotPasses theirs(*somebody);
    const auto left = [&] { own_read::own_materials_begin(); return caster(*somebody).left; };
    CHECK_EQ(left(), 1.0f);
    theirs.set(1, 1);
    CHECK_EQ(left(), 0.25f);
    CHECK_EQ(caster(*somebody, kSunPass + 1).left, 1.0f);   // no such pass
    own_read::Reader none, bad;
    CHECK(own_read::own_caster_look(none, 0, kSunPass).left == 1.0f && none.ok);
    CHECK(own_read::own_caster_look(bad, 16, kSunPass).left == 1.0f && !bad.ok);   // nothing can be read there
}

// Whether a thing counts as unevenly scaled: the game has a word of bits for each mesh of a model. Where it has none the matrix must say.
static void uneven_by_the_games_mark(bool cloth) {
    const auto g = std::make_unique<Game>();
    if (cloth) {
        g->definition.number(0xc0cf4e495a37ead9, 1);
        g->definition.number(0x95536583fa90c276, 2);
        g->definition.number(0x56e256343f18f60c, 5);
    }
    OneMesh one(*g);
    REQUIRE(one.page);
    alignas(8) uint8_t callback[32] = {};
    put(callback, 0, own_read::kMain + 0x1ffdda8);        // the type of a single thing
    put(callback, 8, addr(one.model));
    put(callback, 16, int32_t{1});                        // its second mesh
    std::array<uint32_t, 2> marks = {};
    const auto read = [&](std::array<uint32_t, 2> now, size_t count) {
        marks = now;
        put(one.model, 360, count ? OneMesh::at(marks) : 0);
        put(one.model, 368, count ? OneMesh::at(marks) + 4 * count : 0);
        own::Scene s;
        own_read::own_materials_begin();
        own_read::own_thing(addr(callback), false, s);
        const bool there = s.draws.size() == 1 && s.materials.size() == 1 && (s.materials[0].sway == own::Sway::Cloth) == cloth;
        CHECK(there);
        return there ? static_cast<int>(s.draws[0].sizes) : -1;
    };
    CHECK_EQ(read({0, 0x40}, 2), static_cast<int>(own::Sizes::Uneven));
    CHECK_EQ(read({0x40, ~0x40u}, 2), static_cast<int>(own::Sizes::Even));
    CHECK_EQ(read({0x40, 0x40}, 1), static_cast<int>(own::Sizes::Unknown));   // the list ends before it
    CHECK_EQ(read({0x40, 0x40}, 0), static_cast<int>(own::Sizes::Unknown));
}
NXTEST(uneven_cloth_by_the_games_mark) { uneven_by_the_games_mark(true); }
NXTEST(uneven_thing_by_the_games_mark) { uneven_by_the_games_mark(false); }

// Two places of one model that change their level of detail in the same picture. One fades and has a copy of the material, the other has the model's own.
// Each goes by its own material, whichever comes first, and among see-through things each material has its look.
NXTEST(places_side_by_side) {
    constexpr uint64_t kModes = own_read::kMain + 0x1b6c59c, kProps = own_read::kMain + 0x215b4e8;   // the game's primitives, the type of such a thing
    void* const page = VirtualAlloc(reinterpret_cast<void*>(kModes & ~uint64_t{0xffff}), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    REQUIRE(page);
    *reinterpret_cast<uint32_t*>(kModes) = NVN_DRAW_PRIMITIVE_TRIANGLES;
    const auto at = [](const auto& v) { return reinterpret_cast<uint64_t>(&v); };
    const auto shared = std::make_unique<Game>(), copy = std::make_unique<Game>();
    for (Game* g : {shared.get(), copy.get()}) g->definition.number(0x459fa7660ce1f10c, 4);   // how much of the old level there is
    shared->numbers[4] = 0.25f;
    copy->numbers[4] = 0.75f;

    // A mesh of one triangle with two levels, in two places.
    std::array<uint8_t, 256> bytes = {};
    const nvn::be::BufferData buffer = {at(bytes), sizeof bytes, 0, nvn::be::BufferData::kMagic};
    struct Part { uint64_t ranges, reserved, index, unused; uint32_t offset, primitive, shift, more; int32_t base; uint16_t count, pad; };
    static_assert(sizeof(Part) == 56);
    const std::array<uint32_t, 2> range = {0, 3}, state = {12, 0};
    const std::array<uint64_t, 2> index = {0, at(buffer)}, stream = {at(bytes), sizeof bytes};
    const uint32_t position = NVN_FORMAT_RGB32F;
    std::array<Part, 2> parts = {};
    for (Part& p : parts) p = {at(range), 0, at(index), 0, 0, 0, 1, 0, 0, 1, 0};
    alignas(8) uint8_t asset[96] = {}, shape[96] = {}, renderer[80] = {}, model[584] = {}, owner[408] = {}, view[56] = {}, callback[32] = {};
    put(asset, 24, at(parts));
    put(asset, 91, uint8_t{2});
    const uint64_t shape_data = addr(asset), renderers = addr(renderer);
    put(shape, 8, at(shape_data));
    put(shape, 72, at(position));
    put(shape, 80, at(state));
    put(shape, 88, uint16_t{0x101});
    put(renderer, 0, addr(shape));
    put(renderer, 16, addr(shared->material));
    put(renderer, 56, at(stream));
    put(renderer, 64, at(stream) + sizeof stream);
    put(model, 576, at(renderers));
    alignas(8) uint8_t ring[72] = {};
    put(ring, 8, at(buffer));
    std::array<std::array<uint8_t, 112>, 2> shapes = {};
    for (auto& s : shapes) {
        put(s.data(), 8, uint8_t{1});
        put(s.data(), 32, addr(ring));
    }
    const std::array<uint64_t, 2> copies = {addr(copy->material), 0};
    const std::array<uint64_t, 3> lists = {at(copies), at(copies) + sizeof copies, at(copies) + sizeof copies};
    const std::array<std::array<int8_t, 2>, 2> levels = {{{1, 0}, {1, 0}}};
    std::array<int32_t, 2> looks = {};
    put(owner, 192, addr(model));
    put(owner, 200, int32_t{2});
    put(owner, 352, at(shapes));
    put(owner, 368, at(looks));
    put(owner, 376, at(looks) + sizeof looks);
    put(owner, 392, at(lists));
    put(owner, 400, at(lists) + sizeof lists);
    put(view, 0, at(levels));
    put(callback, 0, kProps);
    put(callback, 8, addr(owner));
    put(callback, 16, addr(view));
    put(callback, 29, uint8_t{1});

    for (const int fading : {0, 1}) {
        looks = {-1, -1};
        looks[fading] = 0;
        put(owner, 114, static_cast<uint8_t>(fading));    // the second time one of the places is unevenly scaled
        own::Scene s;
        own_read::own_materials_begin();
        own_read::own_thing(addr(callback), false, s);
        REQUIRE(s.draws.size() == 4 && s.instances.size() == 4);
        for (int i = 0; i < 4; ++i) {                     // the old level and the new one, of each place
            const float left = i / 2 == fading ? 0.75f : 0.25f;
            CHECK_EQ(s.draws[i].dots, own::dots(left, i % 2 != 0));
            CHECK(s.draws[i].sizes == (fading ? own::Sizes::Uneven : own::Sizes::Even));
            CHECK_EQ(s.instances[i].material_index == s.instances[2 * size_t(fading)].material_index, i / 2 == fading);
        }
    }
    {                                                     // the same two places as a list: its programs get the normals' matrices apart, made by the same mark
        const std::array<std::array<float, 12>, 2> spots = {};
        const std::array<int32_t, 4> group = {0, 2, 0, 0};
        alignas(8) uint8_t block[32] = {};
        put(block, 16, at(spots));
        put(block, 24, uint64_t{sizeof spots});
        put(owner, 216, addr(block));
        put(owner, 224, addr(block) + sizeof block);
        put(owner, 240, int32_t{1});
        put(view, 24, at(group));
        put(view, 32, at(group) + sizeof group);
        put(callback, 28, uint8_t{1});
        put(callback, 29, uint8_t{0});
        for (const uint8_t uneven : {1, 0}) {
            put(owner, 114, uneven);
            own::Scene s;
            own_read::own_materials_begin();
            own_read::own_thing(addr(callback), false, s);
            REQUIRE(s.draws.size() == 1 && s.instances.size() == 2);
            CHECK(s.draws[0].sizes == (uneven ? own::Sizes::Uneven : own::Sizes::Even));
        }
        put(callback, 28, uint8_t{0});
        put(callback, 29, uint8_t{1});
    }

    for (Game* g : {shared.get(), copy.get()})            // fog
        named(*g, {0x01, 0x01, 0x09, 0x02, 0x75, 0x04, 0x03, 0x1f, 0x04, 0x07, 0x0b, 0x03, 0x00, 0x1d, 0x06, 0x03});
    for (const int fading : {0, 1}) {
        looks = {-1, -1};
        looks[fading] = 0;
        own::Scene s;
        own_read::own_materials_begin();
        own_read::own_thing(addr(callback), true, s);
        REQUIRE(s.clear_draws.size() == 2 && s.instances.size() == 2);
        CHECK(s.instances[0].material_index != s.instances[1].material_index);
        for (const own::Instance& i : s.instances)
            CHECK_EQ(std::ranges::count(s.clear_looks, i.material_index, &own::ClearLook::material), 1);
    }
    // One that cannot be drawn takes the whole thing away, with its looks.
    named(*copy, {1, 2, 3});
    own::Scene s;
    own_read::own_materials_begin();
    own_read::own_thing(addr(callback), true, s);
    CHECK(s.clear_draws.empty() && s.instances.empty() && s.clear_looks.empty());
    CHECK_EQ(s.clear_unsupported, 1u);
    VirtualFree(page, 0, MEM_RELEASE);
}

// Ground cover: many pieces of one mesh. The mesh stands in its model with a matrix of its own, which counts before the piece's. One common tuft of the
// game is pressed to 0.844 of its height so: the piece keeps its place, its width and its turn, and only its own height is less.
NXTEST(ground_cover_in_its_model) {
    const auto g = std::make_unique<Game>();
    OneMesh one(*g);
    REQUIRE(one.page);
    alignas(8) uint8_t owner[288] = {}, callback[32] = {}, ring[56] = {}, amounts[56] = {}, shapes[2 * 112] = {};
    // A piece that lies on its side and is twice as large, and one that stands uneven somewhere else.
    std::array<std::array<float, 12>, 2> pieces = {{{0, -2, 0, 10, 2, 0, 0, 20, 0, 0, 2, 30}, {1, 0, 0, -4, 0, 3, 0, -5, 0, 0, 1, -6}}};
    const std::array<std::array<float, 4>, 2> left = {{{1, 0, 0, 0}, {1, 0, 0, 0}}};
    struct Record { int32_t part; uint32_t count; uint8_t dots, pad[3]; };
    std::array<Record, 1> records = {{{0, 2, 0, {}}}};
    const auto side = [](uint8_t* to, uint64_t first, uint64_t bytes) { put(to, 16, uint32_t{1}); put(to, 40, first); put(to, 48, bytes); };
    side(ring, OneMesh::at(pieces), sizeof pieces);
    side(amounts, OneMesh::at(left), sizeof left);
    put(shapes, 112, addr(one.asset));
    put(one.model, 176, addr(shapes));
    put(owner, 112, uint32_t{1});
    put(owner, 120, addr(one.model));
    put(owner, 136, addr(one.model));
    put(owner, 200, addr(ring));
    put(owner, 224, addr(amounts));
    put(owner, 248, OneMesh::at(records));
    put(owner, 272, uint32_t{1});
    put(callback, 8, addr(owner));
    put(callback, 16, int32_t{1});
    const auto world = [&](bool dotted, const std::array<float, 12>& in_model) {
        std::memcpy(one.bytes.data(), in_model.data(), sizeof in_model);
        records[0].dots = dotted;
        put(callback, 0, own_read::kMain + (dotted ? 0x2010930 : 0x20108b0));   // the two types of ground cover
        own::Scene s;
        own_read::own_materials_begin();
        own_read::own_thing(addr(callback), false, s);
        CHECK(s.draws.size() == 1 && s.instances.size() == 2);
        for (const own::Draw& d : s.draws) CHECK(d.sizes == own::Sizes::Even);
        std::array<std::array<float, 12>, 2> all = {};
        for (size_t i = 0; i < std::min<size_t>(s.instances.size(), 2); ++i) std::copy_n(s.instances[i].world, 12, all[i].begin());
        return all;
    };
    const auto same = [](const std::array<float, 12>& a, const std::array<float, 12>& b) {
        return std::equal(a.begin(), a.end(), b.begin(), [](float x, float y) { return std::abs(x - y) < 1e-5f; });
    };
    for (const bool dotted : {false, true}) {
        CHECK(world(dotted, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}) == pieces);   // to the bit
        const auto pressed = world(dotted, {1, 0, 0, 0, 0, 0.844f, 0, 0, 0, 0, 1, 0});
        CHECK(same(pressed[0], {0, -1.688f, 0, 10, 2, 0, 0, 20, 0, 0, 2, 30}));
        CHECK(same(pressed[1], {1, 0, 0, -4, 0, 2.532f, 0, -5, 0, 0, 1, -6}));
        const auto moved = world(dotted, {0, 0, 1, 0.5f, 0, 1, 0, 1, -1, 0, 0, 0}); // a quarter turn, and beside its place
        CHECK(same(moved[0], {0, -2, 0, 8, 0, 0, 2, 21, -2, 0, 0, 30}));
        CHECK(same(moved[1], {0, 0, 1, -3.5f, 0, 3, 0, -2, -1, 0, 0, -6}));
    }
    // A patch that is on its way has dots in the picture. In the sun's lists it is there whole or not at all.
    for (const int32_t pass : {-1, kSunPass}) {
        own::Scene s;
        own_read::own_materials_begin();
        own_read::own_thing(addr(callback), false, s, pass);
        CHECK(s.draws.size() == 1 && (s.draws[0].dots != 0) == (pass < 0));
    }
    put(one.data, 8, uint8_t{0});                // a mesh without a matrix of its own stands as the pieces do
    CHECK(world(false, {5, 0, 0, 0, 0, 5, 0, 0, 0, 0, 5, 0}) == pieces);
}
