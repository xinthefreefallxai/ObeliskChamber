// SPDX-License-Identifier: GPL-3.0-or-later
// The reader of the sky, the fog and the picture's settings ([gfx] own_renderer, ObeliskChamber_own_effects.cpp) on a made-up render graph: what a
// view gets, and that it does not get an earlier place's after a read that failed.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <memory>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/memory.h"
#include "nxrt/own_color.h"
#include "nxrt/own_takeover.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_effects_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::Addr;
using own_read::kMain;

namespace {
Addr addr(const void* p) { return reinterpret_cast<Addr>(p); }
struct Object {
    alignas(16) std::array<uint8_t, 2048> bytes = {};
    template<class T> void put(uint32_t offset, T v) { std::memcpy(bytes.data() + offset, &v, sizeof v); }
    void put(uint32_t offset, const Object& o) { put(offset, addr(o.bytes.data())); }
};
// A graph with the sky's pass, and the frame of the depth pass that comes after it.
struct Game {
    static constexpr uint32_t kTask = own_read::kTaskGraph;
    Object graph, node, owner, graphics, shared, environment, argument, frame, settings, light, view, task, inputs;
    std::array<Addr, 1> nodes = {addr(node.bytes.data())};
    ::Ctx c{};
    Game() {
        graph.put(48, addr(nodes.data()));
        graph.put(56, addr(nodes.data() + 1));
        node.put(0, kMain + 0x2008370);
        node.put(84, uint8_t{1});
        node.put(160 + 8, owner);
        owner.put(0, graphics);
        owner.put(8, shared);
        shared.put(288, environment);
        environment.put(376, 100.0f);
        environment.put(381, uint8_t{1});              // it knows its sky, which has no colours of its own
        argument.put(0, frame);
        argument.put(8, view);
        frame.put(8, settings);
        settings.put(8, light);
        task.put(0, graph);                            // before the task itself
        task.put(kTask + 56, inputs);
        task.put(kTask + 64, addr(inputs.bytes.data()) + 24);
        task.put(kTask + 80, argument);
        c.x[20] = addr(task.bytes.data()) + kTask;
        c.x[21] = addr(inputs.bytes.data());
    }
    void start() { own_read::own_read_effects(addr(graph.bytes.data()), addr(argument.bytes.data())); }
    std::shared_ptr<const own::Effects> effects() const { return own_read::own_given(c).effects; }
};
// A texture resource with a ramp of 8 rows of one colour, as far as the reader asks for it: its header lies right before the texture object.
struct Ramp {
    Object header, levels;
    alignas(16) std::array<uint8_t, 512> texels = {};
    explicit Ramp(uint8_t value) {
        header.put(0, uint32_t{0x49545242});
        header.put(0x1c, uint32_t{0xb06});
        header.put(0x24, uint32_t{1});
        header.put(0x28, uint32_t{8});
        header.put(0x50, uint32_t{512});
        header.put(0x70, levels);
        levels.put(0, addr(texels.data()));
        texels.fill(value);
    }
    Addr texture() const { return addr(header.bytes.data()) + 0xb0; }
};
}  // namespace

// The underworld's sky: one look for the whole day. The game says "one ramp" there, and "two" where the time lies between two looks.
NXTEST(a_sky_with_one_look) {
    auto g = std::make_unique<Game>();
    auto ramp = std::make_unique<Ramp>(uint8_t{255});
    auto whole = std::make_unique<Object>();
    whole->put(256 + 32, 1.0f);                        // all of the sky is seen
    g->settings.put(0, *whole);
    g->environment.put(157, uint8_t{1});
    for (const uint32_t at : {192u, 216u}) {           // the one look stands in both places
        g->environment.put(at, ramp->texture());
        g->environment.put(at + 16, uint8_t{1});
    }
    g->environment.put(348, 256.0f);
    g->environment.put(352, 256.0f);
    g->environment.put(336, uint32_t{1});
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr && e->sky.ramp.size() == 256);
    CHECK(std::abs(e->sky.ramp[0][0] - 256) < 0.1f);
    CHECK(std::abs(e->sky.ramp[255][2] - 256) < 0.1f);
    CHECK(!e->sky.unread);
    // A cave: its look was made for an exposure of 3, and the place fixes 5.
    auto base = std::make_unique<Object>(), fixed = std::make_unique<Object>();
    g->settings.put(80, *base);
    g->settings.put(88, *fixed);
    fixed->put(640 + 32, 5.0f);
    g->environment.put(184, 3.0f);
    g->environment.put(188, uint8_t{1});
    base->put(128, uint32_t{1});
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->sky.ramp.size() == 256);
    CHECK(std::abs(e->sky.ramp[0][0] - 1024) < 0.5f);
    base->put(128, uint32_t{5});                       // measured on the picture
    g->start();
    CHECK(std::abs(g->effects()->sky.ramp.at(0)[0] - 256) < 0.1f);
    g->environment.put(188, uint8_t{0});
    g->environment.put(344, 0.5f);                     // half of it would be a cube map, which is not read
    g->start();
    CHECK(g->effects()->sky.ramp.empty() && g->effects()->sky.unread);
    g->environment.put(336, uint32_t{2});
    g->start();
    CHECK(g->effects()->sky.ramp.size() == 256 && !g->effects()->sky.unread);
    g->environment.put(336, uint32_t{0});
    g->environment.put(344, 0.0f);
    g->start();
    CHECK(g->effects()->sky.ramp.empty());
}

// The view has the shares of the way that the eye goes with this picture. What the game's clock went on by makes speeds of them.
NXTEST(the_eye_goes_by_the_games_clock) {
    constexpr Addr kClock = kMain + 0x22a6130, kPage = kClock & ~Addr{0xffff};
    // Another test of this process may have the page already.
    void* const page = VirtualAlloc(reinterpret_cast<void*>(kPage), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    MEMORY_BASIC_INFORMATION is = {};
    REQUIRE(VirtualQuery(reinterpret_cast<void*>(kPage), &is, sizeof is) && is.State == MEM_COMMIT && is.Protect == PAGE_READWRITE);
    Addr& pointer = *reinterpret_cast<Addr*>(kClock);
    const Addr before = pointer;
    auto g = std::make_unique<Game>();
    auto clock = std::make_unique<Object>();
    const own::Exposure plain;
    const auto show = [&](float frames, float brighter, float darker) {
        clock->put(0xa0, frames);
        g->view.put(80, brighter);
        g->view.put(84, darker);
        g->start();
        const auto e = g->effects();
        return e ? e->exposure : own::Exposure{};
    };
    pointer = 0;                                       // no clock
    own::Exposure e = show(2, 0.02f, 0.03f);
    CHECK(e.step < 0 && e.brighter_speed == plain.brighter_speed && e.darker_speed == plain.darker_speed);
    pointer = addr(clock->bytes.data());
    for (const float frames : {1.0f, 2.0f, 4.0f}) {    // the same speeds, however long the picture took
        const float s = frames / 59.94f;
        e = show(frames, 1 - std::exp(-0.4f * s), 1 - std::exp(-0.8f * s));
        CHECK(std::abs(e.step - s) < 1e-6f && std::abs(e.brighter_speed - 0.4f) < 1e-3f && std::abs(e.darker_speed - 0.8f) < 1e-3f);
    }
    e = show(0, 0, 0);                                 // a pause
    CHECK(e.step == 0 && std::isfinite(e.brighter_speed) && std::isfinite(e.darker_speed));
    e = show(2, 1, 1);                                 // a cut
    CHECK(e.step > 0 && std::isfinite(e.brighter_speed) && std::isfinite(e.darker_speed));
    // The sum counts every picture of the view, whether anybody draws it or not.
    const own::Exposure from = show(1, 0.02f, 0.03f);
    for (int i = 0; i < 5; ++i) show(3, 0.02f, 0.03f);
    e = show(0, 0, 0);
    CHECK(from.clock > 0 && std::abs(e.clock - from.clock - 15 / 59.94) < 1e-5 && e.starts == from.starts);
    for (const float wrong : {-1.0f, 1e9f, std::numeric_limits<float>::quiet_NaN()}) {
        e = show(wrong, 0.02f, 0.03f);
        CHECK(e.step < 0 && e.clock < 0);
    }
    CHECK(std::abs(show(1, 0.02f, 0.03f).clock - from.clock - 16 / 59.94) < 1e-5);
    // Nothing is counted while the game's picture is wanted. A moment of it is nothing, after a longer time the eye starts anew, once.
    own_read::own_left_to_the_game(100'000'000);
    CHECK(show(1, 0.02f, 0.03f).starts == from.starts);
    own_read::own_left_to_the_game(2'000'000'000);
    own_read::own_left_to_the_game();                  // the first of its pictures counts
    e = show(1, 0.02f, 0.03f);
    CHECK(e.starts == from.starts + 1 && show(1, 0.02f, 0.03f).starts == e.starts);
    pointer = before;
    if (page) VirtualFree(page, 0, MEM_RELEASE);
}

// The width of our glows goes with every scene that is read, by the setting at start and as it is changed later.
NXTEST(glow_width) {
    struct Back { ~Back() { config_set("gfx", "own_glow_width", "console"); own::configure(); } } const back;
    auto g = std::make_unique<Game>();
    const auto drawn = [&] { g->start(); const auto e = g->effects(); return e ? static_cast<int>(e->glow_as_drawn) : -1; };
    config_set("gfx", "own_renderer", "true");
    for (const auto& [word, on] : {std::pair{"console", 0}, {"picture", 1}, {"wide", 0}}) {
        config_set("gfx", "own_glow_width", word);
        own::configure();
        CHECK_EQ(drawn(), on);
    }
    own::set_glow_as_drawn(true);
    CHECK_EQ(drawn(), 1);
    own::set_glow_as_drawn(false);
    CHECK_EQ(drawn(), 0);
}

// People have a second set of the exposure's numbers, and a ramp of their own.
// The curve's numbers lie in the game's own data, and its pictures lose colour twice before the curve and once after it.
NXTEST(tone_and_what_the_pictures_lose) {
    auto g = std::make_unique<Game>();
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->tone.cut_before == 0 && e->tone.cut_after == 0);   // nothing to read there
    const auto page = [](Addr at) { return VirtualAlloc(reinterpret_cast<void*>(at), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); };
    void* const shape = page(kMain + 0x1ab0000);
    void* const range = page(kMain + 0x21a0000);
    if (shape && range) {
        const std::array<float, 4> curve = {1.1f, 0.2f, 0.4f, 1.3f};
        const std::array<float, 3> nits = {100, 200, 1000};
        std::memcpy(static_cast<uint8_t*>(shape) + 0xca90, &curve, sizeof curve);
        std::memcpy(static_cast<uint8_t*>(range) + 0x75c0, &nits, sizeof nits);
        const auto large = std::make_unique<std::array<Object, 8>>();   // its mode, 0, stands far in
        g->owner.put(0, (*large)[0]);
        g->start();
        e = g->effects();
        CHECK(e && e->tone.contrast == 1.1f && e->tone.toe == 1.3f && e->tone.white == 2 && e->tone.peak == 10);
        CHECK(e && e->tone.cut_before == 2 && e->tone.cut_after == 1);
    }
    CHECK(shape && range);
    for (void* const p : {shape, range})
        if (p) VirtualFree(p, 0, MEM_RELEASE);
}

NXTEST(exposure_for_people) {
    auto g = std::make_unique<Game>();
    auto place = std::make_unique<Ramp>(uint8_t{255}), people = std::make_unique<Ramp>(uint8_t{0});
    for (Ramp* r : {place.get(), people.get()}) {
        r->header.put(0x1c, uint32_t{0x201});
        r->header.put(0x24, uint32_t{16});
        r->header.put(0x28, uint32_t{1});
    }
    Object& v = g->view;
    v.put(0, uint32_t{5});
    v.put(112, uint8_t{1});
    for (const uint32_t i : {0u, 4u}) {
        v.put(8 + i, 1.0f);
        v.put(32 + i, -11.0f);
        v.put(44 + i, 13.0f);
    }
    v.put(24, 0.25f);
    v.put(60, -0.5f);
    for (const uint32_t at : {89u, 100u}) v.put(at, uint8_t{1});
    v.put(92, -2.5f);
    v.put(96, 4.0f);
    v.put(104, -1.0f);
    v.put(108, 2.0f);
    v.put(128, place->texture());
    v.put(144, people->texture());
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr && e->exposure.lift.size() == 16 && e->exposure.people.on && e->exposure.people.lift.size() == 16);
    CHECK(e->exposure.spot && !e->exposure.alternate_probe);
    v.put(113, uint8_t{1});
    v.put(116, 0.0f);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->exposure.spot && e->exposure.alternate_probe);
    CHECK_EQ(e->exposure.visibility_floor, 0.0f);
    v.put(113, uint8_t{0});
    v.put(116, 0.25f);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->exposure.spot && !e->exposure.alternate_probe);
    CHECK_EQ(e->exposure.visibility_floor, 0.25f);
    CHECK_EQ(e->exposure.lift[3], 1.5f);
    CHECK_EQ(e->exposure.people.lift[3], -1.0f);
    CHECK(e->exposure.people.bias == 0.25f && e->exposure.people.offset == -0.5f && e->exposure.offset == 0);
    CHECK(e->exposure.people.min_ev == -11 && e->exposure.people.max_ev == 13);
    CHECK_EQ(e->exposure.bright_contrast, 1.0f);
    v.put(124, 0.5f);                                  // counts with its switch only
    g->start();
    CHECK_EQ(g->effects()->exposure.bright_contrast, 1.0f);
    v.put(120, uint32_t{1});
    g->start();
    CHECK_EQ(g->effects()->exposure.bright_contrast, 0.5f);
    const uint32_t starts = g->effects()->exposure.starts;   // the eye is to be used to it at once
    v.put(88, uint8_t{1});
    g->start();
    CHECK_EQ(g->effects()->exposure.starts, starts + 1);
    CHECK(!g->effects()->eye_began);                    // that is this picture
    v.put(88, uint8_t{0});
    v.put(56, 0.75f);                                  // later ones know with what it began, for whoever did not draw it
    for (int i = 0; i < 2; ++i) {
        g->start();
        e = g->effects();
        CHECK_EQ(e->exposure.starts, starts + 1);
        CHECK(e->exposure.offset == 0.75f && e->eye_began && e->eye_began->offset == 0 && e->eye_began->starts == starts + 1 && e->eye_began->lift.size() == 16);
    }
    v.put(56, 0.0f);
    g->start();
    v.put(100, uint8_t{0});                            // no ramp for them: middle grey
    g->start();
    e = g->effects();
    CHECK(e->exposure.people.on && e->exposure.people.lift.empty() && e->exposure.lift.size() == 16);
    v.put(24, std::numeric_limits<float>::quiet_NaN());   // not to be read: they are shown as the place is
    g->start();
    e = g->effects();
    CHECK(!e->exposure.people.on && e->exposure.lift.size() == 16 && e->exposure.slope == 1);
    v.put(24, -3.0f);
    v.put(0, uint32_t{1});                             // set for the place, and for them
    g->start();
    e = g->effects();
    CHECK(e->exposure.people.on && e->exposure.people.slope == 0 && e->exposure.people.bias == -3 && e->exposure.slope == 0);
}

NXTEST(soft_glow) {
    auto g = std::make_unique<Game>();
    auto soft = std::make_unique<Object>();
    g->settings.put(136, *soft);
    soft->put(176 + 32, 0.35f);
    soft->put(96, uint8_t{1});
    soft->put(96 - 4, 6.0f);
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->soft_glow.amount == 0.35f && e->soft_glow.contrast == 6);
    soft->put(176 + 32, -1.0f);
    g->start();
    CHECK(g->effects()->soft_glow.amount == 0);
    auto people = std::make_unique<Object>();          // the one over people alone has a block of its own
    g->settings.put(144, *people);
    people->put(176, uint8_t{1});
    people->put(176 - 4, 0.2f);
    people->put(96 + 32, 1.0f);
    g->start();
    e = g->effects();
    CHECK(e->people_glow.amount == 0.2f && e->people_glow.contrast == 1 && e->soft_glow.amount == 0);
}

// The motion blur, the streaks of a blow and the soft picture behind a menu. Each number is the scene's own where a byte says so, else that of the settings it is
// based on. Fewer than two points make no trails, and without a strength or a radius there is nothing.
NXTEST(motion_blur_streaks_and_a_soft_picture) {
    constexpr Addr kClock = kMain + 0x22a5d20, kPage = kClock & ~Addr{0xffff};
    void* const page = VirtualAlloc(reinterpret_cast<void*>(kPage), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    MEMORY_BASIC_INFORMATION is = {};
    REQUIRE(VirtualQuery(reinterpret_cast<void*>(kPage), &is, sizeof is) && is.State == MEM_COMMIT && is.Protect == PAGE_READWRITE);
    Addr& pointer = *reinterpret_cast<Addr*>(kClock);
    const Addr before = pointer;
    auto g = std::make_unique<Game>();
    auto clock = std::make_unique<Object>(), blur = std::make_unique<Object>(), pull = std::make_unique<Object>(), soft = std::make_unique<Object>();
    pointer = addr(clock->bytes.data());
    clock->put(8, int64_t{1'250'000});                 // ticks of 32 ns
    g->settings.put(320, *blur);
    g->settings.put(168, *pull);
    g->settings.put(304, *soft);
    // Both values of each number: the scene's own and the one below it.
    const auto number = [](Object& o, uint32_t flag, auto mine, auto base) { o.put(flag - 4, mine), o.put(flag + 32, base); };
    number(*blur, 96, int32_t{12}, int32_t{6});
    number(*blur, 176, 0.5f, 0.25f);
    number(*blur, 256, 60.0f, 30.0f);
    number(*pull, 96, 20.0f, 10.0f);
    number(*pull, 176, int32_t{16}, int32_t{5});
    number(*pull, 256, 0.25f, 0.5f);
    number(*pull, 336, 0.75f, 0.625f);
    number(*soft, 176, 3.0f, 1.5f);
    number(*soft, 96, int32_t{4}, int32_t{3});
    const auto flags = [&](bool on) {
        for (const uint32_t at : {96u, 176u, 256u}) blur->put(at, uint8_t{on});
        for (const uint32_t at : {96u, 176u, 256u, 336u}) pull->put(at, uint8_t{on});
        for (const uint32_t at : {96u, 176u}) soft->put(at, uint8_t{on});
    };
    const auto close = [](float a, float b) { return std::abs(a - b) < 1e-6f; };
    std::shared_ptr<const own::Effects> e;
    for (const bool on : {false, true, false}) {
        flags(on);
        g->start();
        e = g->effects();
        REQUIRE(e != nullptr);
        CHECK(close(e->shutter.open, on ? 0.5f / 60 : 0.25f / 30) && close(e->shutter.frame, 0.04f));
        CHECK_EQ(e->shutter.points, on ? 12u : 6u);
        CHECK_EQ(e->streaks.strength, on ? 20.0f : 10.0f);
        CHECK_EQ(e->streaks.points, on ? 16u : 5u);
        CHECK(e->streaks.center[0] == (on ? 0.25f : 0.5f) && e->streaks.center[1] == (on ? 0.75f : 0.625f));
        CHECK_EQ(e->soften.radius, on ? 3.0f : 1.5f);
        CHECK_EQ(e->soften.repeats, on ? 4u : 3u);
    }
    // One number of its own does not bring the others along.
    pull->put(176, uint8_t{1});
    soft->put(96, uint8_t{1});
    g->start();
    e = g->effects();
    CHECK(e->streaks.points == 16 && e->streaks.strength == 10 && e->streaks.center[0] == 0.5f);
    CHECK(e->soften.repeats == 4 && e->soften.radius == 1.5f);
    blur->put(128, int32_t{1});
    pull->put(172, int32_t{1});
    soft->put(208, 0.0f);
    g->start();
    e = g->effects();
    CHECK(e->shutter.open == 0 && e->streaks.points == 1 && e->soften.radius == 0);
    blur->put(128, int32_t{6});
    blur->put(208, 0.0f);
    pull->put(128, 0.0f);
    g->start();
    e = g->effects();
    CHECK(e->shutter.open == 0 && e->streaks.strength == 0);
    pointer = before;
    if (page) VirtualFree(page, 0, MEM_RELEASE);
}

// Hot air counts with its switch only, wherever a value stands.
NXTEST(hot_air) {
    auto g = std::make_unique<Game>();
    auto air = std::make_unique<Object>();
    g->settings.put(328, *air);
    air->put(168 + 32, 1.5f);
    air->put(248, uint8_t{1});
    air->put(248 - 4, 4.7f);
    air->put(328 + 32, 100.0f);
    air->put(408 + 32, 0.5f);
    air->put(488 + 32, 10.0f);
    air->put(568, uint8_t{1});
    air->put(568 - 4, 5.0f);
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK_EQ(e->haze.amount, 0.0f);
    air->put(120, uint8_t{1});
    g->start();
    e = g->effects();
    CHECK(e->haze.amount == 0.5f * 0.005f && e->haze.speed == 1.5f && e->haze.start == 4.7f && e->haze.range == 100);
    CHECK(e->haze.across == 10 && e->haze.down == 5);
    air->put(90, uint8_t{1});                          // switched off by a scene
    g->start();
    CHECK_EQ(g->effects()->haze.amount, 0.0f);
}

// The light on the clouds comes from the sun until that is below the horizon, then from the moon, also in a sky that shows neither. Its colour is that of
// the sun only where the sky shows it.
NXTEST(the_light_on_the_clouds) {
    auto g = std::make_unique<Game>();
    auto ramp = std::make_unique<Ramp>(uint8_t{255});
    auto whole = std::make_unique<Object>(), clouds = std::make_unique<Object>(), holder = std::make_unique<Object>(), picture = std::make_unique<Object>();
    auto sun = std::make_unique<Object>(), moon = std::make_unique<Object>();
    auto& env = g->environment;
    whole->put(256 + 32, 1.0f);
    whole->put(96 + 32, 1.0f);
    g->settings.put(0, *whole);
    g->settings.put(120, *clouds);
    env.put(157, uint8_t{1});
    for (const uint32_t at : {192u, 216u}) {
        env.put(at, ramp->texture());
        env.put(at + 16, uint8_t{1});
    }
    env.put(348, 256.0f);
    env.put(352, 256.0f);
    env.put(336, uint32_t{1});
    env.put(383, uint8_t{1});
    clouds->put(96 + 32, 1.0f);
    clouds->put(256 + 32, 1.0f);
    clouds->put(1104 + 48, std::array<float, 3>{1, 1, 1});
    clouds->put(736, std::array<float, 3>{1, 0, 0});
    nvn::be::GuestHeader h{};
    h.magic = nvn::be::kGuestMagic;
    h.kind = static_cast<uint32_t>(nvn::be::Texture::kKind);
    h.host = reinterpret_cast<decltype(h.host)>(uint64_t{0x1000});
    picture->put(0, h);
    env.put(528, *picture);
    env.put(536, uint32_t{21});
    g->owner.put(176, *holder);
    holder->put(128, uint32_t{3});
    // Their directions are the light's way, down when they are up. The moon's colour is not read as the sun's, nor the other way round.
    env.put(592 + 16, *sun);
    sun->put(0, *moon);
    sun->put(16, std::array<char, 5>{3 << 1, 'S', 'u', 'n', 0});
    moon->put(16, std::array<char, 5>{4 << 1, 'M', 'o', 'o', 'n'});
    const auto light = [](Object& o, std::array<float, 3> way, float color) {
        o.put(48, way);
        o.put(80, std::array<float, 3>{color, color, color});
    };
    light(*sun, {0.6f, -0.8f, 0}, 500);
    light(*moon, {0, -0.6f, 0.8f}, 7);
    const auto is = [&](float x, float y, float z, float color) {
        g->start();
        const auto e = g->effects();
        if (!e || !e->sky.clouds.map) return false;
        const auto& c = e->sky.clouds;
        return c.light_direction[0] == x && c.light_direction[1] == y && c.light_direction[2] == z && std::abs(c.light_color[0] - color * 0.01f) < 1e-4f;
    };
    CHECK(is(-0.6f, 0.8f, 0, 500));
    env.put(383, uint8_t{0});                          // a sky that shows neither
    CHECK(is(-0.6f, 0.8f, 0, 7));
    env.put(383, uint8_t{1});
    whole->put(96 + 32, 0.0f);
    CHECK(is(-0.6f, 0.8f, 0, 7));
    whole->put(96 + 32, 1.0f);
    light(*sun, {0.6f, -0.8f, 0}, 0);                  // without a disc
    light(*moon, {0, 1, 0}, 0);                        // and the moon deep below
    CHECK(is(-0.6f, 0.8f, 0, 0));
    env.put(512, uint8_t{1});                          // a colour of their own does not change where it comes from
    env.put(496, std::array<float, 3>{300, 300, 300});
    CHECK(is(-0.6f, 0.8f, 0, 300));
    env.put(512, uint8_t{0});
    light(*moon, {0, -0.6f, 0.8f}, 7);
    light(*sun, {0.6f, 0.8f, 0}, 500);                 // below the horizon, with light left
    CHECK(is(0, 0.6f, -0.8f, 500));
    sun->put(112, uint8_t{1});                         // the second direction tells the height, the first is the one that is used
    sun->put(96, std::array<float, 3>{0.6f, -0.8f, 0});
    CHECK(is(-0.6f, -0.8f, 0, 500));
    light(*sun, {1, 0, 0}, 500);
    sun->put(96, std::array<float, 3>{1, 0.001f, 0});
    CHECK(is(0, 0.6f, -0.8f, 500));
}

// The painting look: its settings, and the two pictures that its pass keeps.
NXTEST(painting) {
    auto g = std::make_unique<Game>();
    auto look = std::make_unique<Object>(), task = std::make_unique<Object>(), cracks = std::make_unique<Object>(), canvas = std::make_unique<Object>();
    g->settings.put(336, *look);
    for (const auto& [flag, v] : {std::pair{168u, 0.32f}, {248u, 0.05f}, {328u, 0.8f}, {480u, 0.4f}, {560u, 3.0f}, {640u, 0.5f}, {720u, 90.0f}, {800u, 15.0f}, {1016u, 0.4f}, {1096u, 0.7f}})
        look->put(flag + 32, v);
    look->put(912, uint8_t{1});
    look->put(912 - 16, std::array<float, 3>{0.5f, 0.4f, 0.3f});
    look->put(432, uint8_t{1});
    look->put(120, uint8_t{1});
    g->start();
    REQUIRE(g->effects() != nullptr);
    CHECK_EQ(g->effects()->painting.cracks, uint64_t{0});   // without the pass's pictures there is none
    g->owner.put(224, *task);
    const auto header = [](Object& o, uint64_t host) {
        nvn::be::GuestHeader h{};
        h.magic = nvn::be::kGuestMagic;
        h.kind = static_cast<uint32_t>(nvn::be::Texture::kKind);
        h.host = reinterpret_cast<decltype(h.host)>(host);
        o.put(0, h);
    };
    header(*cracks, 0x1000);
    header(*canvas, 0x2000);
    task->put(256, uint32_t{3});
    task->put(264, *cracks);
    task->put(272, uint32_t{21});
    task->put(280, *canvas);
    task->put(288, uint32_t{22});
    static std::map<uint64_t, uint64_t> seen;
    seen.clear();
    own_read::own_texture_seen = [](uint64_t handle, uint64_t object) { seen[handle] = object; };
    g->start();
    own_read::own_texture_seen = nullptr;
    const auto& p = g->effects()->painting;
    CHECK_EQ(static_cast<uint32_t>(p.cracks), static_cast<uint32_t>(nvn::be::make_texture_handle(21, 3)));
    CHECK_EQ(static_cast<uint32_t>(p.canvas), static_cast<uint32_t>(nvn::be::make_texture_handle(22, 3)));
    CHECK(seen[p.cracks] == reinterpret_cast<uint64_t>(cracks.get()) && seen[p.canvas] == reinterpret_cast<uint64_t>(canvas.get()));   // for pictures without the game
    CHECK(p.relief == 0.4f && p.ground[1] == 0.4f && p.crack_start == 0.7f && p.tilt == 15 && p.turn == 90);
    look->put(120, uint8_t{0});
    g->start();
    CHECK_EQ(g->effects()->painting.cracks, uint64_t{0});
}

// The old photograph's and the negative's settings, in both places a value can stand.
NXTEST(old_photograph_and_negative) {
    auto g = std::make_unique<Game>();
    auto photo = std::make_unique<Object>(), negative = std::make_unique<Object>();
    g->settings.put(280, *photo);
    g->settings.put(256, *negative);
    photo->put(168 + 32, -0.1f);
    photo->put(248, uint8_t{1});
    photo->put(248 - 4, 0.25f);
    photo->put(328 + 32, 0.8f);
    photo->put(536 + 32, 0.4f);
    photo->put(432 + 48, std::array<float, 3>{1, 0.5f, 0});
    negative->put(168 + 32, 5.0f);
    negative->put(248 + 32, 1.0f);
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(!e->old_photo.on && e->negative.amount == 0);
    photo->put(120, uint8_t{1});
    negative->put(90, uint8_t{1});
    negative->put(89, uint8_t{1});
    g->start();
    e = g->effects();
    CHECK(e->old_photo.on && e->old_photo.blue == -0.1f && e->old_photo.red == 0.25f && e->old_photo.amount == 0.8f && e->old_photo.tint_amount == 0.4f);
    CHECK(e->old_photo.tint[0] == 1 && e->old_photo.tint[1] == 0.5f && e->old_photo.tint[2] == 0);
    CHECK(e->negative.amount == 1 && e->negative.power == 5);
}

// Colour from one side counts only with an amount and a reach; the dark edges have a switch of their own.
NXTEST(colour_from_one_side_and_dark_edges) {
    auto g = std::make_unique<Game>();
    auto wash = std::make_unique<Object>(), edges = std::make_unique<Object>();
    g->settings.put(192, *wash);
    g->settings.put(184, *edges);
    for (const uint32_t at : {320u, 324u, 328u}) wash->put(at, 0.5f);
    wash->put(376 + 32, 0.75f);
    wash->put(456 + 32, 180.0f);
    wash->put(696 + 32, 0.86f);
    edges->put(296, uint8_t{1});
    edges->put(292, 0.52f);
    edges->put(376 + 32, 0.13f);
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->wash.amount == 0 && !e->edges.on);
    wash->put(90, uint8_t{1});
    wash->put(89, uint8_t{1});
    edges->put(120, uint8_t{1});
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->wash.amount == 0.75f && std::abs(e->wash.angle - 3.14159265f) < 1e-5f && e->wash.color[1] == 0.5f);
    CHECK(e->edges.on && e->edges.end == 0.52f && e->edges.width == 0.13f);
    // Their colours are BT.709's. They are turned once, here.
    wash->put(320, 1.0f);
    wash->put(328, 0.0f);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr);
    const std::array<float, 3> stored = {1.0f, 0.5f, 0.0f}, want = own::turned(own::kBt709ToBt2020, stored);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(e->wash.color[i] - want[i]) < 1e-6f);
    wash->put(696 + 32, 0.0f);
    g->start();
    CHECK(g->effects()->wash.amount == 0);
}

// The light around the sun is a cube of the resource, taken as fine as it is up to 256 points across. A smaller one is enlarged, and of a larger one it is the second level.
NXTEST(the_light_around_the_sun) {
    constexpr uint32_t kSide = own::SkyGlow::kSize;
    static_assert(kSide == 256);
    const auto color = [](uint32_t x, uint32_t y, uint32_t face) { return (x & 63) | (y & 63) << 11 | (x >> 6 | y >> 6 << 2) << 22 | (face & 1) << 26; };   // small numbers, each point its own
    for (const uint32_t side : {128u, 256u, 512u}) {
        auto g = std::make_unique<Game>();
        auto ramp = std::make_unique<Ramp>(uint8_t{255});
        auto whole = std::make_unique<Object>(), header = std::make_unique<Object>(), levels = std::make_unique<Object>();
        whole->put(256 + 32, 1.0f);
        g->settings.put(0, *whole);
        g->environment.put(157, uint8_t{1});
        const uint32_t first = side * side * 4, second = side > kSide ? first / 4 : 0, face = first + second, block = 8, wide = std::min(side, kSide);
        std::vector<uint64_t> memory(face / 8 * 6 + 2);
        uint8_t* base = reinterpret_cast<uint8_t*>(memory.data());
        for (uint32_t f = 0; f < 6; ++f)
            for (uint32_t y = 0; y < wide; ++y)
                for (uint32_t x = 0; x < wide; ++x) {
                    const uint32_t b = x * 4, gob = (y / (8 * block) * (wide * 4 / 64) + b / 64) * block + y % (8 * block) / 8, v = color(x, y, f);
                    std::memcpy(base + size_t{face} * f + (second ? first : 0) + size_t{gob} * 512 + ((b % 64 / 32) << 8 | (y % 8 / 4) << 7 | (b % 32 / 16) << 6 | (y % 4) << 4 | b % 16), &v, 4);
                }
        header->put(0, uint32_t{0x49545242});
        header->put(0x1c, uint32_t{0xf05});
        header->put(0x24, side);
        header->put(0x28, side);
        header->put(0x34, uint32_t{3});
        header->put(0x50, face * 6);
        header->put(0x70, *levels);
        levels->put(0, addr(base));
        levels->put(8, addr(base + first));
        for (const uint32_t at : {192u, 216u}) {
            g->environment.put(at, ramp->texture());
            g->environment.put(at + 16, uint8_t{1});
        }
        g->environment.put(240, addr(header->bytes.data()) + 0xb0);
        g->environment.put(240 + 16, uint8_t{1});
        g->environment.put(348, 256.0f);
        g->environment.put(352, 256.0f);
        g->environment.put(356, 1.0f);
        g->environment.put(336, uint32_t{1});
        g->start();
        const auto e = g->effects();
        REQUIRE(e != nullptr && e->sky.glow[0] && e->sky.glow_gain[0] > 0);
        const auto& texels = e->sky.glow[0]->texels;
        REQUIRE(texels.size() == size_t{kSide} * kSide * 6);
        size_t wrong = 0;
        for (uint32_t f = 0; f < 6; ++f)
            for (uint32_t y = 0; y < kSide; ++y)
                for (uint32_t x = 0; x < kSide; ++x) wrong += texels[(size_t{f} * kSide + y) * kSide + x] != color(x * wide / kSide, y * wide / kSide, f);
        CHECK_EQ(wrong, 0u);
        g->start();
        CHECK(g->effects()->sky.glow[0] == e->sky.glow[0]);          // it is copied once
        base[size_t{face} * 3 + (second ? first : 0) + 512 * 5] ^= 1;   // another picture at the same address
        g->start();
        CHECK(g->effects()->sky.glow[0] && g->effects()->sky.glow[0] != e->sky.glow[0]);
    }
}

// The sky's light over far things: there when its pass is, and left out where chosen meshes shine too.
NXTEST(the_skys_light_over_far_things) {
    auto g = std::make_unique<Game>();
    auto rim = std::make_unique<Object>(), pass = std::make_unique<Object>();
    auto base = std::make_unique<Object>();
    g->settings.put(0, *base);
    base->put(208, 1.0f);
    base->put(256 + 32, 1.0f);
    g->settings.put(296, *rim);
    pass->put(0, kMain + 0x20095a0);
    pass->put(84, uint8_t{1});
    pass->put(272 + 8, g->owner);
    rim->put(96, uint8_t{1});                          // a value of its own
    rim->put(96 - 4, 0.5f);
    rim->put(96 + 32, 0.9f);
    rim->put(176 + 32, 1.0f);
    rim->put(256 + 32, 20.0f);
    rim->put(336 + 32, 500.0f);
    rim->put(416 + 32, 1.0f);
    rim->put(656 + 32, 3.0f);
    g->start();
    CHECK(g->effects()->rim.amount == 0);
    std::array<Addr, 2> nodes = {addr(g->node.bytes.data()), addr(pass->bytes.data())};
    g->graph.put(48, addr(nodes.data()));
    g->graph.put(56, addr(nodes.data() + 2));
    g->start();
    const own::SkyRim s = g->effects()->rim;
    CHECK(!s.of_picture && s.amount == 0.5f && s.gain == 2 && s.start == 20 && s.end == 500);
    CHECK(s.weights[0] == 0.25f && s.weights[1] == 0 && s.weights[2] == 0 && s.weights[3] == 0.75f);
    base->put(208, 0.0f);                              // there is no sky here, even if one is drawn: far edges get dark
    g->start();
    CHECK(g->effects()->rim.amount == 0.5f && g->effects()->rim.gain == 0);
    rim->put(760, uint8_t{1});                         // in a cave
    g->start();
    CHECK(g->effects()->rim.of_picture && g->effects()->rim.amount == 0.5f && g->effects()->rim.gain == 2);
    rim->put(760, uint8_t{0});
    rim->put(336 + 32, std::nanf(""));
    g->start();
    CHECK(g->effects()->rim.amount == 0);
}

// Fog in the sky's colours. Where a look has no colours for the fog, as in rain, the fog takes those of the sky itself.
NXTEST(fog_without_colours_of_its_own) {
    auto g = std::make_unique<Game>();
    auto sky = std::make_unique<Ramp>(uint8_t{255}), haze = std::make_unique<Ramp>(uint8_t{0}), curve = std::make_unique<Ramp>(uint8_t{255});
    curve->header.put(0x1c, uint32_t{0x201});
    auto whole = std::make_unique<Object>(), distance = std::make_unique<Object>();
    std::array<uint8_t, 2304> fog = {};                // its settings are longer than an Object
    const auto put = [&](uint32_t offset, auto v) { std::memcpy(fog.data() + offset, &v, sizeof v); };
    whole->put(256 + 32, 1.0f);
    g->settings.put(0, *whole);
    std::array<uint8_t, 2048> lights = {};
    g->settings.put(8, addr(lights.data()));
    g->settings.put(104, addr(fog.data()));
    put(800, uint32_t{2});
    put(248 + 32, 750.0f);
    put(328 + 32, 2.0f);
    distance->put(0, kMain + 0x2009168);
    distance->put(84, uint8_t{1});
    distance->put(192 + 8, g->owner);
    std::array<Addr, 2> nodes = {addr(g->node.bytes.data()), addr(distance->bytes.data())};
    g->graph.put(48, addr(nodes.data()));
    g->graph.put(56, addr(nodes.data() + 2));
    g->environment.put(157, uint8_t{1});
    for (const uint32_t at : {192u, 216u}) {
        g->environment.put(at, sky->texture());
        g->environment.put(at + 16, uint8_t{1});
    }
    g->environment.put(336, uint32_t{2});
    g->environment.put(344, 0.5f);
    g->environment.put(348, 100.0f);
    g->environment.put(352, 100.0f);
    g->environment.put(560, curve->texture());
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr && e->fog.ramp.size() == 256);
    CHECK(std::abs(e->fog.ramp[0][1] - 100) < 0.1f && e->fog.end == 750 && e->fog.own_saturation == 1);
    // Its own saturation, from the light's settings or its own. The colours stay as they are: it ends at a pure colour only after the extra one.
    for (size_t i = 0; i < sky->texels.size(); i += 4) sky->texels[i + 2] = 128;
    g->start();
    const own::Ramp stored = g->effects()->fog.ramp;
    const float more = 2, most = 4;
    std::memcpy(lights.data() + 920 + 32, &more, sizeof more);
    g->start();
    CHECK(g->effects()->fog.own_saturation == 3 && g->effects()->fog.ramp == stored && stored[0][2] < stored[0][1] * 0.5f);
    put(844, most);
    put(848, uint8_t{1});
    g->start();
    CHECK(g->effects()->fog.own_saturation == 5 && g->effects()->fog.ramp == stored);
    put(848, uint8_t{0});
    std::memset(lights.data() + 920 + 32, 0, sizeof more);
    sky->texels.fill(255);
    // Over see-through cloth its colours have a level: none where the place is not lit by its sky, though the sky is drawn.
    CHECK(e->fog.over_cloth == 0);
    whole->put(176 + 32, 1.0f);
    g->start();
    CHECK(g->effects()->fog.over_cloth == 1);
    {
        auto base = std::make_unique<Object>(), fixed = std::make_unique<Object>();
        g->settings.put(80, *base);                    // a cave made for an exposure of 3, where the place fixes 5
        g->settings.put(88, *fixed);
        fixed->put(640 + 32, 5.0f);
        base->put(128, uint32_t{1});
        g->environment.put(184, 3.0f);
        g->environment.put(188, uint8_t{1});
        g->environment.put(376, 50.0f);
        whole->put(176, uint8_t{1});
        whole->put(176 - 4, 0.25f);
        const float stops = 1;                         // the drawn sky's own, which do not count here
        std::memcpy(lights.data() + 840 + 32, &stops, sizeof stops);
        g->start();
        CHECK(g->effects()->fog.over_cloth == 0.5f);   // 0.25 x 50 / 100 x 2^(5 - 3)
        base->put(128, uint32_t{5});                   // measured on the picture
        g->start();
        CHECK(g->effects()->fog.over_cloth == 0.125f);
        whole->put(176 - 4, -1.0f);                    // makes no sense: the fog stays as it is
        g->start();
        CHECK(g->effects()->fog.over_cloth == 1 && g->effects()->fog.ramp.size() == 256);
        std::memset(lights.data() + 840 + 32, 0, sizeof stops);
        g->environment.put(188, uint8_t{0});
        g->environment.put(376, 100.0f);
        whole->put(176 - 4, 0.0f);
    }
    g->environment.put(288, haze->texture());          // the first look has fog colours, black ones, the second has none
    g->environment.put(288 + 16, uint8_t{1});
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->fog.ramp.size() == 256);
    CHECK(std::abs(e->fog.ramp[0][1] - 50) < 0.1f);
    put(1442 + 30, uint8_t{1});                        // a second layer inside a box that makes no sense does not cost the first one
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->fog.ramp.size() == 256 && !e->fog.box.on);
    put(1552 + 48, std::array<float, 3>{0, 5, 15});    // values of the settings' defaults and of the place, by turns
    put(1680, uint8_t{1});
    put(1680 - 16, std::array<float, 3>{200, 40, 18});
    put(1808 + 48, std::array<float, 3>{20, 1, 10});
    put(1912 + 32, 2.0f);
    put(1992, uint8_t{1});
    put(1992 - 4, 100.0f);
    put(2072 + 32, 0.5f);
    put(432 + 48, std::array<float, 4>{1, 0.5f, 0.25f, 1});
    put(536 + 32, 3.0f);                               // 1 / 100
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->fog.ramp.size() == 256 && e->fog.box.on);
    const own::Fog::Box& b = e->fog.box;
    CHECK(b.middle[1] == 5 && b.middle[2] == 15 && b.half[0] == 100 && b.half[1] == 20 && b.half[2] == 9 && b.margin[0] == 20 && b.margin[1] == 1 && b.margin[2] == 10);
    CHECK(b.start == 2 && b.end == 100 && b.power == 0.5f);
    const std::array<float, 3> light = {0.01f, 0.005f, 0.0025f}, want = own::turned(own::kBt709ToBt2020, light);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(b.color[i] - want[i]) < 1e-5f);
    CHECK(!b.as_shown && !e->fog.as_shown);
    // One colour for both, as it is shown, a stop brighter: the box's is not divided by the view's first exposure.
    put(640, uint8_t{1});
    put(688 + 32, 1.0f);
    put(800, uint32_t{1});
    g->view.put(4, 1.44f);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->fog.ramp.size() == 2 && e->fog.box.on);
    CHECK(e->fog.as_shown && e->fog.box.as_shown);
    for (int i = 0; i < 3; ++i) CHECK(std::abs(e->fog.box.color[i] - 200 * want[i]) < 1e-3f && std::abs(e->fog.ramp[0][i] - 200 / 1.44f * want[i]) < 1e-3f);
    put(800, uint32_t{0});                             // it has the colours of the light around the place
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->fog.on());
    CHECK(e->fog.of_place && e->fog.ramp.empty() && e->fog.end == 750 && !e->fog.curve.empty() && e->fog.over_cloth == 1);
    put(800, uint32_t{3});                             // there is no such kind
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(!e->fog.on());
}

// Fog by height goes over the sky unless the game's setting masks the sky.
NXTEST(fog_by_height_and_the_sky) {
    auto g = std::make_unique<Game>();
    auto curve = std::make_unique<Ramp>(uint8_t{255});
    curve->header.put(0x1c, uint32_t{0x201});
    auto fog = std::make_unique<Object>();
    std::array<Addr, 2> nodes = {addr(g->node.bytes.data()), addr(fog->bytes.data())};
    g->graph.put(48, addr(nodes.data()));
    g->graph.put(56, addr(nodes.data() + 2));
    fog->put(0, kMain + 0x20092d0);
    fog->put(84, uint8_t{1});
    fog->put(336 + 8, g->owner);                        // every pass knows its owner
    fog->put(96 + 80, 3000.0f);                        // complete up to there
    fog->put(96 + 84, 4000.0f);
    fog->put(96 + 88, 1.0f);
    fog->put(96 + 132, 1.0f);
    fog->put(96 + 136, uint32_t{1});                   // it has one colour
    fog->put(96 + 160, curve->texture());
    auto group = std::make_unique<Object>();
    g->settings.put(112, *group);
    group->put(1264, uint8_t{1});                      // to the ground under water
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr && !e->height_fog.ramp.empty());
    CHECK(e->height_fog.over_sky && e->height_fog.full == 3000 && e->height_fog.to_ground);
    group->put(1234, uint8_t{1});                      // the other place of the value says no
    fog->put(96 + 140, uint8_t{1});
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && !e->height_fog.ramp.empty());
    CHECK(!e->height_fog.over_sky && !e->height_fog.to_ground && !e->height_fog.as_shown);
    fog->put(96 + 141, uint8_t{1});                    // as it is shown, two stops brighter, and 1 / the view's first exposure
    fog->put(96 + 64, std::array<float, 3>{1, 0.5f, 0});
    fog->put(96 + 124, 2.0f);
    fog->put(96 + 128, 0.5f);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && !e->height_fog.ramp.empty());
    CHECK(e->height_fog.as_shown && std::abs(e->height_fog.ramp[0][0] - 2) < 1e-5f && std::abs(e->height_fog.ramp[0][1] - 1) < 1e-5f);
    curve->header.put(0x24, uint32_t{64});             // a curve that rises faster and faster: our points lie between its texels
    const auto rise = [](uint32_t x) { return static_cast<uint8_t>(x * x / 16); };
    for (uint32_t x = 0; x < 64; ++x) curve->texels[(x / 32) << 8 | (x % 32 / 16) << 6 | x % 16] = rise(x);
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && !e->height_fog.ramp.empty());
    for (uint32_t i = 0; i < 32; ++i) {
        const float x = static_cast<float>(i) * 63 / 31, part = x - std::floor(x);
        const uint32_t from = static_cast<uint32_t>(x);
        CHECK(std::abs(255 * e->height_fog.curve[i] - (rise(from) * (1 - part) + rise(std::min(from + 1, 63u)) * part)) < 0.01f);
    }
    fog->put(96 + 100, 0.25f);                         // its saturation, which counts for the place's colours too
    fog->put(96 + 136, uint32_t{0});                   // it has the colours of the light around the place
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr && e->height_fog.on());
    CHECK(e->height_fog.of_place && e->height_fog.ramp.empty() && e->height_fog.full == 3000 && e->height_fog.own_saturation == 0.25f);
}

NXTEST(a_failed_read_brings_nothing_back) {
    auto g = std::make_unique<Game>();
    g->start();
    auto e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->view == addr(g->view.bytes.data()));
    CHECK(e->sky.ramp == own::Ramp(2, {0, 0, 0}));     // such a sky is black
    g->argument.put(0, Addr{0});                       // the scene's graph, without settings
    g->start();
    e = g->effects();
    REQUIRE(e != nullptr);
    CHECK(e->view == 0 && e->sky.ramp.empty() && e->sky.unread);
    g->argument.put(0, g->frame);
    g->start();
    CHECK(g->effects()->view == addr(g->view.bytes.data()));
    g->node.put(0, kMain);                             // a graph without the scene's passes, for the same view: it has the defaults, not the settings of the last one
    g->start();
    REQUIRE(g->effects() != nullptr);
    CHECK(g->effects()->view == 0);
}

namespace {
bool outside(Addr at) { return at < mem::kAliasBase || at >= mem::kKernelBase; }   // of the game's memory: this test's own
Addr nothing_there() {                       // where the game's memory could be, and is not. 0: there is no such place
    MEMORY_BASIC_INFORMATION info = {};
    Addr gone = mem::kAliasBase;
    while (VirtualQuery(reinterpret_cast<const void*>(gone), &info, sizeof info) && info.State != MEM_FREE) gone = addr(info.BaseAddress) + info.RegionSize;
    return info.State == MEM_FREE && gone < mem::kKernelBase ? gone : 0;
}
}  // namespace

// The game gives memory back while the settings are read: there are none then, which is not the same as settings of a kind that we do not know.
NXTEST(settings_that_are_cut_short) {
    const Addr gone = nothing_there();
    REQUIRE(gone);
    auto g = std::make_unique<Game>();
    const auto start = [&] {
        own_read::snapshot_span = [](Addr at, uint64_t) { return at >= 0x10000; };
        g->start();
        own_read::snapshot_span = nullptr;
    };
    g->start();
    CHECK(g->effects() != nullptr);
    CHECK(own::frame_number() && own_read::own_given(g->c).frame == own::frame_number());
    g->settings.put(8, gone);                // in the middle of the settings
    start();
    CHECK(!g->effects());
    g->settings.put(8, g->light);
    g->start();
    CHECK(g->effects() != nullptr);
    g->argument.put(0, gone);                // before them
    start();
    CHECK(!g->effects());
    g->argument.put(0, Addr{0});             // not readable, and nothing was cut short
    g->start();
    REQUIRE(g->effects() != nullptr);
    CHECK(g->effects()->view == 0);
    g->argument.put(0, g->frame);
    g->start();
    CHECK(g->effects()->view == addr(g->view.bytes.data()));
    g->c.x[20] = gone + own_read::kTaskGraph;              // which graph it is, at the depth pass
    own_read::snapshot_span = [](Addr at, uint64_t) { return at >= 0x10000; };
    CHECK(!g->effects() && own_read::own_given(g->c).cut_short);
    own_read::snapshot_span = nullptr;
    // The first read ever of a view: nothing was kept of it that could say so.
    g = std::make_unique<Game>();
    g->settings.put(8, gone);
    start();
    CHECK(!g->effects());
    auto other = std::make_unique<Game>();   // another graph's scene is not lost with it
    other->start();
    CHECK(other->effects() != nullptr);
    CHECK(!g->effects());
    g->settings.put(8, g->light);
    g->start();
    CHECK(g->effects() != nullptr);
    // The particles have a guarded read of their own. The settings are all there, and the scene is lost all the same.
    constexpr Addr kParticles = kMain + 0x22a6128;
    own_read::snapshot_span = [](Addr at, uint64_t bytes) { return at == kParticles || (outside(at) && mem::recording_readable(at, bytes)); };
    uint32_t n = own_read::faults();
    g->start();
    CHECK_EQ(own_read::faults() - n, 1u);
    CHECK(!g->effects());
    own_read::snapshot_span = [](Addr at, uint64_t bytes) { return outside(at) && mem::recording_readable(at, bytes); };
    n = own_read::faults();
    g->start();
    CHECK_EQ(own_read::faults(), n);
    CHECK(g->effects() != nullptr);
    own_read::snapshot_span = nullptr;
}

// Two graphs that show the same view, the second started before the first one's depth pass: each scene gets what was read for its own graph.
NXTEST(two_graphs_of_one_view) {
    const auto a = std::make_unique<Game>(), b = std::make_unique<Game>();
    b->argument.put(8, a->view);
    const auto pushes = [](Game& g, uint32_t number) {
        own::PlantPushes p;
        p.number = number;
        own_read::own_keep_pushes(addr(g.graph.bytes.data()), p);
    };
    a->start();
    pushes(*a, 1001);
    const own_read::Given first = own_read::own_given(a->c);
    REQUIRE(first.effects && !first.cut_short);
    CHECK_EQ(first.pushes.number, 1001u);
    b->start();
    pushes(*b, 1002);
    const own_read::Given again = own_read::own_given(a->c), second = own_read::own_given(b->c);
    CHECK(again.effects == first.effects);
    CHECK_EQ(again.pushes.number, 1001u);
    CHECK(second.effects && second.effects != first.effects);
    CHECK_EQ(second.pushes.number, 1002u);
    // The next graph at the same place in memory has nothing of the last one, before its pushes were read either.
    a->start();
    const own_read::Given next = own_read::own_given(a->c);
    CHECK(next.effects && next.effects != first.effects && next.effects != second.effects);
    CHECK(next.pushes.number != 1001);
    CHECK(own_read::own_given(b->c).effects == second.effects);
}

// The hooks are taken out, and are not there any more or could not be put in again: a scene has the defaults then, nothing of an earlier graph and not no picture for
// good. As soon as a start is heard, it is asked for again.
NXTEST(the_hooks_come_and_go) {
    const auto a = std::make_unique<Game>(), b = std::make_unique<Game>();
    const auto plain = [](const Game& g) {
        const own_read::Given given = own_read::own_given(g.c);
        return !given.cut_short && given.effects && given.effects->view == 0;
    };
    own_read::own_graph_over(addr(b->graph.bytes.data()));   // of an earlier test, at the same address
    a->start();
    CHECK(a->effects() && a->effects()->view == addr(a->view.bytes.data()));
    CHECK(own_read::own_given(b->c).cut_short);
    own_read::own_effects_remove();
    CHECK(plain(*a) && plain(*b));
    b->start();                                        // as the offline reader does, without a hook
    CHECK(b->effects() && b->effects()->view == addr(b->view.bytes.data()));
    CHECK(own_read::own_given(a->c).cut_short);
    own_read::own_effects_remove();
    own_read::own_effects_install();
    REQUIRE(own_read::own_effects_hook());
    CHECK(own_read::own_given(a->c).cut_short && own_read::own_given(b->c).cut_short);   // it will be heard
    own_read::own_effects_remove();
    CHECK(plain(*a) && plain(*b));
}

// The hooks are taken out while the start of a graph is being read: what that call still notes is of the time before, so the scene has the defaults like all others.
NXTEST(the_hooks_go_while_a_graph_starts) {
    config_set("gfx", "own_renderer", "true");
    own::configure();
    REQUIRE(own::wanted());
    const auto a = std::make_unique<Game>();
    auto c = std::make_unique<::Ctx>();
    c->x[0] = addr(a->graph.bytes.data());
    c->x[3] = addr(a->argument.bytes.data());
    static int left;                                   // reads until they go. Negative: they stay
    const auto usual = std::exchange(own_read::snapshot_span, [](Addr at, uint64_t bytes) {
        if (left >= 0 && left-- == 0) own_read::own_effects_remove();
        return mem::recording_readable(at, bytes);
    });
    for (const int reads : {-1, 0, 3, 10, -1}) {
        own_read::own_effects_remove();
        own_read::own_effects_install();
        REQUIRE(own_read::own_effects_hook());
        left = reads;
        nx_site_inline(c.get(), kMain + 0xb49340);
        CHECK_EQ(own_read::own_effects_hook() != 0, reads < 0);
        const own_read::Given given = own_read::own_given(a->c);
        REQUIRE(given.effects && !given.cut_short);
        CHECK_EQ(given.effects->view, reads < 0 ? addr(a->view.bytes.data()) : 0);
        CHECK_EQ(given.pushes.number != 0, reads < 0);
    }
    own_read::own_effects_remove();
    own_read::snapshot_span = usual;
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

// Many graphs start before the depth pass of one that started again at its old address: it still has what was read for it, that it was cut short too. The one
// that started before all others is forgotten: its scene is left out, with nothing of anybody else's, though another graph shows the same view.
NXTEST(many_graphs_start_before_a_depth_pass) {
    const auto pushes = [](Game& g, uint32_t number) {
        own::PlantPushes p;
        p.number = number;
        own_read::own_keep_pushes(addr(g.graph.bytes.data()), p);
    };
    const Addr gone = nothing_there();
    REQUIRE(gone);
    for (size_t again = 0; again < 8; ++again) {
        for (const bool cut : {false, true}) {
            std::vector<std::unique_ptr<Game>> g;
            for (uint32_t i = 0; i < 9; ++i) {
                g.push_back(std::make_unique<Game>());
                g[i]->argument.put(8, g[0]->view);
                own_read::own_graph_over(addr(g[i]->graph.bytes.data()));   // of an earlier round, at the same address
            }
            for (uint32_t i = 0; i < 8; ++i) {
                g[i]->start();
                pushes(*g[i], 2000 + i);
            }
            if (cut) {                                 // as when the game gives memory back meanwhile
                own_read::snapshot_span = [](Addr at, uint64_t) { return at >= 0x10000; };
                g[again]->settings.put(8, gone);
            }
            g[again]->start();
            own_read::snapshot_span = nullptr;
            pushes(*g[again], 3000);
            const own_read::Given before = own_read::own_given(g[again]->c);
            CHECK_EQ(before.cut_short, cut);
            g[8]->start();
            const own_read::Given given = own_read::own_given(g[again]->c);
            CHECK_EQ(given.cut_short, cut);
            CHECK(given.effects == before.effects && (cut || given.effects));
            if (!cut) CHECK_EQ(given.pushes.number, 3000u);
            const own_read::Given first = own_read::own_given(g[again ? 0 : 1]->c);
            CHECK(first.cut_short && !first.effects);
            CHECK_EQ(first.pushes.number, 0u);
            own_read::own_graph_over(addr(g[8]->graph.bytes.data()));   // it is over: nothing of it stays
            CHECK(own_read::own_given(g[8]->c).cut_short);
            CHECK(own_read::own_given(g[again]->c).effects == given.effects);
        }
    }
}
